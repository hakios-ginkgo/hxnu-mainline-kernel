/*
 * FocalTech FT3658U / FT8719 touch screen on SPI.
 * Written from: OKX sm8350-kernel-OKX 08bbb0c150ea, renoir-sm7350.dtsi, shima-qupv3.dtsi,
 * pinctrl-shima.c, gcc-shima.c, and Xiaomi C3J ft8719_spi_c3j (focaltech_spi.c, focaltech_flash.c).
 * FT3658U uses SPI mode 0 with single-transfer framing; FT8719 uses SPI mode 1 with
 * 0x05/0xC0/0x3F status/command/data framing and PRAM firmware upload into RAM at boot.
 * The way to it (pins, supplies, clocks, SPI) is bsd/dev/board/input/touch_spi_bus.h.
 * Only with touchscreen=1 on a board that lists "touch-ft3658u"; which serial engine, clocks, pins
 * and supplies is the board file's touch { } (the numbers named in comments are the first phone's).
 * touchscreen=-1 only looks: the clocks' and pins' state as the firmware left them, in the log, and
 * nothing powered, configured or sent.
 * No firmware flashing or bootloader
 * commands; the chip must boot its installed application firmware (0x5652).
 * Polling replaces Linux IRQ delivery; Linux IRQ283 is not a GIC interrupt ID.
 * The panel's size is the board's touch { } coordinates, 1080 x 2400 (the first phone's) where it says none.
 *
 * When bring-up fails, when the polling gives up, and at the run's end (and on a panic's way out) the controller is
 * powered off as far as this driver powered it: held in reset, the votes for its analog and then its I/O supply
 * withdrawn, the clock votes this driver added (only those) dropped, and its pins configured as bring-up found them.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/drivers.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#define TOUCH_BUS_NAME          "fts"
#include "firmware.h"
#include "touch_spi_bus.h"          /* the pins, the supplies, the engine's clocks, a transfer, all of it off again */

/* ---- FT3658U / FT8719 application protocol ------------------------------------------------------ */
#include "fts_protocol.h"
#include "focaltech_fw.h"

static uint8_t fts_tx[2064], fts_rx[2064];
static uint32_t flip, spi_hz = 12000000, trace;
static uint32_t panel_x = FTS_MAX_X, panel_y = FTS_MAX_Y;      /* the largest coordinates: the board's, or the first phone's */
static struct { bool down; uint32_t x, y; } contact[FTS_CONTACTS];
static struct { uint32_t polls, reports, bad, transfers_failed, positions; } seen;
static uint16_t fts_crc_init = 0xffff;
static bool fts_crc_locked;
static bool fts_is_ft8719;

static uint16_t
fts_crc_with(const uint8_t *data, uint32_t length, uint16_t seed)
{
    if (seed == 0xffff) {
        return fts_crc(data, length);
    }
    uint16_t crc = seed;

    for (uint32_t i = 0; i < length; i++) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ ((crc & 1) ? 0x8408 : 0);
        }
    }
    return crc;
}

/* Four header bytes, three dummy bytes, data and a two-byte LE CRC.
 * CS must remain asserted for the whole packet and high for >=150 us between attempts.
 */
static bool
fts_read(uint8_t address, uint8_t *data, uint32_t length)
{
    if (length == 0 || length > FTS_MAX_DATA) {
        return false;
    }
    memset(fts_tx, 0, sizeof(fts_tx));
    fts_tx[0] = address;
    fts_tx[1] = 0xa0;
    fts_tx[2] = (uint8_t)(length >> 8);
    fts_tx[3] = (uint8_t)length;
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
            return false;               /* (the run's end has the bus) */
        }
        memset(fts_rx, 0, sizeof(fts_rx));
        __atomic_store_n(&in_transfer, true, __ATOMIC_SEQ_CST);
        bool transferred = spi_transfer(fts_tx, fts_rx, FTS_READ_PREFIX + length + 2);
        __atomic_store_n(&in_transfer, false, __ATOMIC_SEQ_CST);
        sleep_us(150);
        if (!transferred || (fts_rx[3] & 0xa0)) {
            continue;
        }
        const uint8_t *payload = fts_rx + FTS_READ_PREFIX;
        uint16_t crc = (uint16_t)(payload[length] | payload[length + 1] << 8);
        if (fts_crc_with(payload, length, fts_crc_init) != crc) {
            if (!fts_crc_locked && fts_crc_with(payload, length, fts_crc_init ^ 0xffff) == crc) {
                fts_crc_init ^= 0xffff;
                fts_crc_locked = true;
            } else {
                continue;
            }
        } else {
            fts_crc_locked = true;
        }
        memcpy(data, payload, length);
        return true;
    }
    seen.transfers_failed++;
    return false;
}

static bool
fts_write(uint8_t address, const uint8_t *data, uint32_t length)
{
    uint32_t transfer_length = length == 0 ? 4 : FTS_READ_PREFIX + length;

    if (transfer_length > sizeof(fts_tx)) {
        return false;
    }
    memset(fts_tx, 0, transfer_length);
    fts_tx[0] = address;
    fts_tx[1] = 0x00;
    fts_tx[2] = (uint8_t)(length >> 8);
    fts_tx[3] = (uint8_t)length;
    if (data != NULL && length > 0) {
        memcpy(fts_tx + FTS_READ_PREFIX, data, length);
    }
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
            return false;
        }
        memset(fts_rx, 0, transfer_length);
        __atomic_store_n(&in_transfer, true, __ATOMIC_SEQ_CST);
        bool transferred = spi_transfer(fts_tx, fts_rx, transfer_length);
        __atomic_store_n(&in_transfer, false, __ATOMIC_SEQ_CST);
        sleep_us(150);
        if (transferred && !(fts_rx[3] & 0xa0)) {
            return true;
        }
    }
    return false;
}

static void
fts_report(const struct fts_frame *frame)
{
    for (uint32_t id = 0; id < FTS_CONTACTS; id++) {
        if (!(frame->active & (1u << id))) {
            if (contact[id].down) {
                darwin_touch_post(DARWIN_TOUCH_UP, id, contact[id].x, contact[id].y);
                contact[id].down = false;
            }
            continue;
        }
        uint32_t x = (uint32_t)frame->x[id] * 65535 / panel_x;
        uint32_t y = (uint32_t)frame->y[id] * 65535 / panel_y;
        if (flip & 1) { x = 65535 - x; }
        if (flip & 2) { y = 65535 - y; }
        if (!contact[id].down) {
            if (trace && seen.positions < 40) {
                printf("fts: finger %u DOWN at %u,%u\n", id, frame->x[id], frame->y[id]);
            }
            darwin_touch_post(DARWIN_TOUCH_DOWN, id, x, y);
        } else if (contact[id].x != x || contact[id].y != y) {
            darwin_touch_post(DARWIN_TOUCH_MOVE, id, x, y);
        }
        contact[id].down = true;
        contact[id].x = x;
        contact[id].y = y;
        seen.positions++;
    }
}

static void
fts_release(void)
{
    const struct fts_frame empty = { 0 };
    fts_report(&empty);
}

static unsigned fts_bb_in, fts_bb_out, fts_bb_clk, fts_bb_cs;

static void
fts_bb_mode1_init(unsigned in, unsigned out, unsigned clk, unsigned cs)
{
    fts_bb_in = in;
    fts_bb_out = out;
    fts_bb_clk = clk;
    fts_bb_cs = cs;
    gpio_output(fts_bb_cs, true, PULL_NONE, 6);
    gpio_output(fts_bb_clk, false, PULL_NONE, 6);
    gpio_output(fts_bb_out, false, PULL_NONE, 6);
    gpio_configure(fts_bb_in, 0, PULL_NONE, 6, false);
}

static uint64_t fts_bb_half_ticks;

static inline void
fts_bb_wait(uint64_t ticks)
{
    uint64_t start = mach_absolute_time();
    while (mach_absolute_time() - start < ticks) {}
}

static bool
fts_bb_mode1_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
    if (fts_bb_half_ticks == 0) {
        nanoseconds_to_absolutetime(5000, &fts_bb_half_ticks);
    }
    gpio_set(fts_bb_cs, false);
    (void)rd(GPIO_IO(fts_bb_cs));
    fts_bb_wait(fts_bb_half_ticks);
    for (uint32_t i = 0; i < length; i++) {
        uint8_t out = tx ? tx[i] : 0, in = 0;
        for (int bit = 7; bit >= 0; bit--) {
            gpio_set(fts_bb_clk, true);
            gpio_set(fts_bb_out, (out >> bit) & 1);
            (void)rd(GPIO_IO(fts_bb_out));
            fts_bb_wait(fts_bb_half_ticks);
            gpio_set(fts_bb_clk, false);
            (void)rd(GPIO_IO(fts_bb_clk));
            fts_bb_wait(fts_bb_half_ticks);
            in = (uint8_t)((in << 1) | gpio_get(fts_bb_in));
        }
        if (rx) { rx[i] = in; }
        if (i == 0 && length > 1) {
            sleep_us(80);
        }
    }
    fts_bb_wait(fts_bb_half_ticks);
    gpio_set(fts_bb_cs, true);
    (void)rd(GPIO_IO(fts_bb_cs));
    fts_bb_wait(fts_bb_half_ticks);
    return true;
}

static void
fts_set_cpha(bool cpha)
{
    if (spi_transfer == geni_transfer && se != 0) {
        wr(SPI_CPHA, cpha ? 1u : 0u);
    }
}

static uint8_t fts8719_last_status = 0xff;

static bool
fts8719_wait_idle(bool fw_running)
{
    uint8_t status = 0xff;
    for (unsigned i = 0; i < 100; i++) {
        uint8_t tx[2] = { 0x05, 0xff }, rx[2] = { 0, 0 };
        if (spi_transfer(tx, rx, sizeof(tx))) {
            status = rx[1];
            if ((fw_running && (status & 0x81) == 0x01) || (!fw_running && (status & 0x81) == 0x00)) {
                fts8719_last_status = status;
                return true;
            }
        }
        sleep_us(150);
    }
    fts8719_last_status = status;
    return false;
}

static bool
fts8719_cmdpkg(uint8_t ctrl, const uint8_t *cmd, uint32_t cmdlen)
{
    uint8_t tx[2 + 16], rx[2 + 16];
    if (cmdlen == 0 || cmdlen > 14) {
        return false;
    }
    tx[0] = 0xc0;
    tx[1] = ctrl | (uint8_t)(cmdlen & 0x0f);
    memcpy(tx + 2, cmd, cmdlen);
    bool ok = spi_transfer(tx, rx, 2 + cmdlen);
    sleep_us(30);
    return ok;
}

static bool
fts8719_read(const uint8_t *cmd, uint32_t cmdlen, uint8_t *data, uint32_t datalen, bool fw_running)
{
    if (cmd != NULL && cmdlen > 0) {
        uint8_t tmp[16];
        if (cmdlen > 12 || !fts8719_wait_idle(fw_running)) {
            return false;
        }
        memcpy(tmp, cmd, cmdlen);
        if (fw_running && datalen > 0) {
            tmp[cmdlen++] = (uint8_t)(datalen >> 8);
            tmp[cmdlen++] = (uint8_t)datalen;
        }
        if (!fts8719_cmdpkg(0xa0, tmp, cmdlen) || !fts8719_wait_idle(fw_running)) {
            return false;
        }
    }
    if (data != NULL && datalen > 0) {
        uint32_t txlen = 1 + datalen + 2;
        if (txlen > sizeof(fts_tx)) {
            return false;
        }
        fts_tx[0] = 0x3f;
        memset(fts_tx + 1, 0xff, datalen + 2);
        memset(fts_rx, 0, txlen);
        __atomic_store_n(&in_transfer, true, __ATOMIC_SEQ_CST);
        bool ok = spi_transfer(fts_tx, fts_rx, txlen);
        __atomic_store_n(&in_transfer, false, __ATOMIC_SEQ_CST);
        if (!ok) {
            seen.transfers_failed++;
            return false;
        }
        uint16_t crc = (uint16_t)(fts_rx[1 + datalen] | (fts_rx[2 + datalen] << 8));
        if (fts_crc_with(fts_rx + 1, datalen, 0xffff) != crc) {
            seen.transfers_failed++;
            return false;
        }
        memcpy(data, fts_rx + 1, datalen);
    }
    return true;
}

static bool
fts8719_write(const uint8_t *cmd, uint32_t cmdlen, const uint8_t *data, uint32_t datalen, bool fw_running)
{
    uint8_t tmp[16];
    if (cmd == NULL || cmdlen == 0 || cmdlen > 12 || 1 + datalen > sizeof(fts_tx)) {
        return false;
    }
    if (!fts8719_wait_idle(fw_running)) {
        return false;
    }
    memcpy(tmp, cmd, cmdlen);
    if (fw_running && data != NULL && datalen > 0) {
        tmp[cmdlen++] = (uint8_t)(datalen >> 8);
        tmp[cmdlen++] = (uint8_t)datalen;
    }
    if (!fts8719_cmdpkg(0x00, tmp, cmdlen)) {
        return false;
    }
    if (data != NULL && datalen > 0) {
        if (!fts8719_wait_idle(fw_running)) {
            return false;
        }
        fts_tx[0] = 0x3f;
        memcpy(fts_tx + 1, data, datalen);
        memset(fts_rx, 0, 1 + datalen);
        __atomic_store_n(&in_transfer, true, __ATOMIC_SEQ_CST);
        bool ok = spi_transfer(fts_tx, fts_rx, 1 + datalen);
        __atomic_store_n(&in_transfer, false, __ATOMIC_SEQ_CST);
        if (!ok) {
            return false;
        }
    }
    return true;
}

static uint16_t
fts8719_ecc_host(const uint8_t *data, uint32_t length)
{
    uint16_t ecc = 0;
    const uint16_t coef = (1u << 15) | (1u << 10) | (1u << 3);
    for (uint32_t i = 0; i + 1 < length; i += 2) {
        ecc ^= (uint16_t)((data[i] << 8) | data[i + 1]);
        for (int j = 0; j < 16; j++) {
            ecc = (ecc & 1) ? (uint16_t)((ecc >> 1) ^ coef) : (uint16_t)(ecc >> 1);
        }
    }
    return ecc;
}

static bool
fts8719_try_boot_once(uint8_t *id)
{
    uint8_t c55 = 0x55, caa = 0xaa, c90 = 0x90;
    gpio_set(PIN_RESET, false);
    touch_sleep_ms(5);
    gpio_set(PIN_RESET, true);
    touch_sleep_ms(8);
    if (!fts8719_write(&c55, 1, &caa, 1, false)) {
        return false;
    }
    touch_sleep_ms(10);
    return fts8719_read(&c90, 1, id, 2, false) &&
        id[0] == 0x87 && (id[1] == 0x19 || id[1] == 0xa9 || id[1] == 0xb9);
}

static bool
fts8719_probe(void)
{
    const uint8_t *firmware = focaltech_fw;
    uint64_t firmware_length = FOCALTECH_FW_LENGTH, found = 0;
    const uint8_t *phone = darwin_image_file("fw", "focaltech_ts_fw*", &found, NULL);
    uint8_t id[2] = { 0 };
    bool got_boot = false;
    if (spi_transfer != geni_transfer && spi_transfer != fts_bb_mode1_transfer) {
        return false;
    }
    for (int mode = 0; mode < 2 && !got_boot; mode++) {
        if (mode == 0) {
            if (se == 0) { continue; }
            spi_transfer = geni_transfer;
            wr(SPI_DEMUX_OUTPUT_INV, 0u);
            wr(SPI_CPHA, 1u);
        } else {
            fts_bb_mode1_init(PIN_DATA0, PIN_DATA1, PIN_CLK, PIN_CS);
            spi_transfer = fts_bb_mode1_transfer;
        }
        for (int cnt = 0; cnt < 2; cnt++) {
            id[0] = id[1] = 0;
            if (fts8719_try_boot_once(id)) {
                printf("fts: FT8719 Boot ROM ID 0x%02x%02x (%s, attempt %d)\n",
                    id[0], id[1], mode == 0 ? "GENI" : "GPIO SPI", cnt);
                got_boot = true;
                break;
            }
        }
    }
    if (!got_boot) {
        spi_transfer = geni_transfer;
        gpio_configure(PIN_DATA0, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
        gpio_configure(PIN_DATA1, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
        gpio_configure(PIN_CLK, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
        gpio_configure(PIN_CS, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
        wr(SPI_DEMUX_OUTPUT_INV, 0u);
        fts_set_cpha(false);
        return false;
    }
    if (phone != NULL && found >= 0x120 && found <= 256 * 1024) {
        firmware = phone;
        firmware_length = found;
    }
    if (firmware_length < 0x120) {
        printf("fts: FT8719 detected, but no PRAM firmware available\n");
        fts_set_cpha(false);
        return false;
    }
    uint16_t code_len = (uint16_t)((firmware[0x100] << 8) | firmware[0x101]);
    uint16_t code_len_n = (uint16_t)((firmware[0x102] << 8) | firmware[0x103]);
    uint32_t fw_len = (code_len + code_len_n == 0xffff && code_len >= 0x120 && code_len <= firmware_length) ?
        code_len : (uint32_t)firmware_length;

    printf("fts: uploading %u bytes of FT8719 PRAM firmware...\n", fw_len);
    for (int retry = 0; retry < 3; retry++) {
        uint8_t c55 = 0x55, c90 = 0x90, ecc_cmd[7], ecc_fin = 0xce, ecc_rd = 0xcd;
        uint8_t ecc_done = 0xff, ecc_tp[2] = { 0 }, c08 = 0x08;
        bool ok = true;
        if (retry > 0) {
            gpio_set(PIN_RESET, false);
            touch_sleep_ms(5);
            gpio_set(PIN_RESET, true);
            touch_sleep_ms(8);
            if (!fts8719_write(&c55, 1, NULL, 0, false) || (touch_sleep_ms(8), !fts8719_read(&c90, 1, id, 2, false))) {
                continue;
            }
        }
        for (uint32_t off = 0; off < fw_len; off += 2048) {
            uint32_t chunk = fw_len - off > 2048 ? 2048 : fw_len - off;
            uint8_t wcmd[6] = {
                0xae, (uint8_t)(off >> 16), (uint8_t)(off >> 8), (uint8_t)off,
                (uint8_t)(chunk >> 8), (uint8_t)chunk
            };
            if (!fts8719_write(wcmd, sizeof(wcmd), firmware + off, chunk, false)) {
                printf("fts: FT8719 PRAM write failed at %u\n", off);
                ok = false;
                break;
            }
            touch_sleep_ms(3);
        }
        if (!ok) { continue; }
        ecc_cmd[0] = 0xcc;
        ecc_cmd[1] = 0; ecc_cmd[2] = 0; ecc_cmd[3] = 0;
        ecc_cmd[4] = (uint8_t)(fw_len >> 16);
        ecc_cmd[5] = (uint8_t)(fw_len >> 8);
        ecc_cmd[6] = (uint8_t)fw_len;
        if (!fts8719_write(ecc_cmd, sizeof(ecc_cmd), NULL, 0, false)) {
            printf("fts: FT8719 ECC cmd write failed (retry %d, status %#x)\n", retry, fts8719_last_status);
            continue;
        }
        touch_sleep_ms(3);
        for (int t = 0; t < 100; t++) {
            if (fts8719_read(&ecc_fin, 1, &ecc_done, 1, false) && ecc_done == 0) { break; }
            touch_sleep_ms(1);
        }
        if (ecc_done != 0 || !fts8719_read(&ecc_rd, 1, ecc_tp, sizeof(ecc_tp), false)) {
            printf("fts: FT8719 ECC readback failed (retry %d, done %#x, status %#x)\n",
                retry, ecc_done, fts8719_last_status);
            continue;
        }
        uint16_t tp_ecc = (uint16_t)((ecc_tp[0] << 8) | ecc_tp[1]);
        uint16_t host_ecc = fts8719_ecc_host(firmware, fw_len);
        if (tp_ecc != host_ecc) {
            printf("fts: FT8719 ECC mismatch (tp %#x != host %#x)\n", tp_ecc, host_ecc);
            continue;
        }
        if (!fts8719_write(&c08, 1, NULL, 0, false)) {
            printf("fts: FT8719 start-app write failed (status %#x)\n", fts8719_last_status);
            continue;
        }
        touch_sleep_ms(200);
        uint8_t ra3 = 0xa3, r9f = 0x9f, ra6 = 0xa6, hi = 0, lo = 0, rev = 0;
        for (int t = 0; t < 20; t++) {
            if (fts8719_read(&ra3, 1, &hi, 1, true) && hi == 0x87) { break; }
            touch_sleep_ms(30);
        }
        if (hi != 0x87) {
            printf("fts: FT8719 app ID 0xa3 failed (retry %d, hi=%#x, status=%#x, rx=%02x %02x %02x %02x)\n",
                retry, hi, fts8719_last_status, fts_rx[0], fts_rx[1], fts_rx[2], fts_rx[3]);
            continue;
        }
        (void)fts8719_read(&r9f, 1, &lo, 1, true);
        (void)fts8719_read(&ra6, 1, &rev, 1, true);
        printf("fts: FT8719 ID 0x%02x%02x, firmware %#x, SPI mode 1, %u Hz requested\n", hi, lo, rev, spi_hz);
        fts_is_ft8719 = true;
        return true;
    }
    fts_set_cpha(false);
    return false;
}

static void
fts_reset(void)
{
    gpio_set(PIN_RESET, false);
    touch_sleep_ms(1);
    gpio_set(PIN_RESET, true);
    touch_sleep_ms(200);
}

static bool
fts_boot_upload(void)
{
    const uint8_t *firmware = focaltech_fw;
    uint64_t firmware_length = FOCALTECH_FW_LENGTH, found = 0;
    const uint8_t *phone = darwin_image_file("fw", "focaltech_ts_fw*", &found, NULL);

    if (phone != NULL && found > 0 && found <= 256 * 1024) {
        printf("fts: using phone firmware (%llu bytes)\n", found);
        firmware = phone;
        firmware_length = found;
    }
    if (firmware_length <= 1) {
        return false;
    }
    for (int cnt = 0; cnt < 3; cnt++) {
        uint8_t aa = 0xaa, boot_id[2] = { 0 };
        gpio_set(PIN_RESET, false);
        touch_sleep_ms(1);
        gpio_set(PIN_RESET, true);
        touch_sleep_ms(12 + (uint32_t)cnt * 8);
        if (!fts_write(0x55, &aa, 1)) {
            continue;
        }
        touch_sleep_ms(12);
        if (!fts_read(0x90, boot_id, sizeof(boot_id))) {
            printf("fts: boot ID read failed (rx: %02x %02x %02x %02x | %02x %02x %02x %02x %02x)\n",
                fts_rx[0], fts_rx[1], fts_rx[2], fts_rx[3], fts_rx[7], fts_rx[8], fts_rx[9], fts_rx[10], fts_rx[11]);
            continue;
        }
        printf("fts: boot ROM ID %02x %02x (attempt %d)\n", boot_id[0], boot_id[1], cnt);
        if (boot_id[0] != 0x87 && boot_id[0] != 0x56) {
            continue;
        }
        printf("fts: uploading %llu bytes of PRAM firmware...\n", firmware_length);
        for (uint64_t off = 0; off < firmware_length; off += 32) {
            uint32_t chunk = (uint32_t)(firmware_length - off > 32 ? 32 : firmware_length - off);
            uint8_t addr[3] = { (uint8_t)(off >> 16), (uint8_t)(off >> 8), (uint8_t)off };
            if (!fts_write(0xad, addr, sizeof(addr)) || !fts_write(0xae, firmware + off, chunk)) {
                printf("fts: PRAM write failed at offset %llu\n", off);
                return false;
            }
        }
        if (!fts_write(0x08, NULL, 0)) {
            printf("fts: start-app command failed\n");
            return false;
        }
        touch_sleep_ms(300);
        return true;
    }
    return false;
}

static bool
fts_probe(void)
{
    uint8_t high = 0, low = 0, revision = 0, mode = 0xff;
    bool uploaded = false;
    if (fts8719_probe()) {
        return true;
    }
    for (unsigned attempt = 0; attempt < 10 && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST); attempt++) {
        if (fts_read(0xa3, &high, 1) && fts_read(0x9f, &low, 1) &&
            ((high == 0x56 && low == 0x52) || (high == 0x87 && low == 0x19))) {
            if (!fts_read(0x00, &mode, 1)) {
                /* (one read that failed is not the chip's mode: asked again as the ID was) */
                touch_sleep_ms(100);
                continue;
            }
            if ((mode & 0x70) != 0) {
                printf("fts: chip %#x%02x is not in application work mode (%#x)\n", high, low, mode);
                return false;
            }
            if (fts_read(0xa6, &revision, 1)) {
                printf("fts: %s ID 0x%02x%02x, firmware %#x, SPI mode 0, %u Hz requested\n",
                    (high == 0x87 && low == 0x19) ? "FT8719" : "FT3658U", high, low, revision, spi_hz);
            }
            return true;
        }
        if (attempt == 0) {
            if (!uploaded && fts_boot_upload()) {
                uploaded = true;
                continue;
            }
        }
        touch_sleep_ms(100);
    }
    printf("fts: no application ID 0x5652/0x8719 (last 0x%02x%02x); no firmware is flashed\n", high, low);
    return false;
}

static bool
fts_bring_up(void)
{
    if (!touch_power_on()) { return false; }
    const char *problem = touch_engine_on(spi_hz);
    if (problem == NULL) {
        fts_reset();
        if (fts_probe()) { return true; }
    } else {
        printf("fts: %s; trying GPIO SPI mode 0\n", problem);
    }
    spi_transfer = touch_bitbang_transfer;
    /* CS stays high while the pins change; use the minimum 2 mA drive. */
    touch_bitbang_init();
    fts_reset();
    if (fts_probe()) {
        printf("fts: GPIO SPI ready: MISO gpio%u, MOSI gpio%u, CLK gpio%u, CS gpio%u\n",
            bitbang_in, bitbang_out, PIN_CLK, PIN_CS);
        return true;
    }
    gpio_set(PIN_CS, true);
    return false;
}

/*
 * A finger is lifted once the controller has said nothing believable for FTS_LIFT_US, however many polls failed in that
 * time: counted in polls, a transfer that fails slowly held it down for seconds to minutes. The resets counted are
 * forgotten after FTS_TROUBLE_FORGOTTEN_US without a failed poll: an idle phone reads few reports, and a count kept
 * until enough of them arrived would end the polling over troubles of hours before.
 */
#define FTS_LIFT_US             250000
#define FTS_TROUBLE_FORGOTTEN_US (60 * 1000000ull)

/* consecutive bad polls, recoveries made, and when the controller last said something believable and last failed */
static struct { unsigned failures, resets; uint64_t last_good_us, last_failure_us; } trouble;

static void
fts_heard(uint64_t now)
{
    trouble.failures = 0;
    trouble.last_good_us = now;
    if (trouble.resets != 0 && now - trouble.last_failure_us >= FTS_TROUBLE_FORGOTTEN_US) {
        trouble.resets = 0;
    }
}

static bool
fts8719_read_report(uint8_t *report)
{
    /* focaltech_core.c:623 reads pnt_buf_size - 1 = 90 bytes (62 touch + 28 gesture) + 2 CRC bytes. */
    const uint32_t max_payload = 90;
    uint32_t txlen = 1 + max_payload + 2;
    fts_tx[0] = 0x3f;
    memset(fts_tx + 1, 0xff, max_payload + 2);
    memset(fts_rx, 0, txlen);
    __atomic_store_n(&in_transfer, true, __ATOMIC_SEQ_CST);
    bool ok = spi_transfer(fts_tx, fts_rx, txlen);
    __atomic_store_n(&in_transfer, false, __ATOMIC_SEQ_CST);
    if (!ok || (fts_rx[1] & 0xf0) != 0x90) {
        seen.transfers_failed++;
        return false;
    }
    static const uint32_t lens[] = { 90, 62, 64 };
    for (unsigned k = 0; k < sizeof(lens) / sizeof(lens[0]); k++) {
        uint32_t n = lens[k];
        uint16_t crc = (uint16_t)(fts_rx[1 + n] | (fts_rx[2 + n] << 8));
        if (fts_crc_with(fts_rx + 1, n, 0xffff) == crc) {
            memcpy(report, fts_rx + 1, FTS_REPORT_BYTES);
            return true;
        }
    }
    seen.transfers_failed++;
    return false;
}

static bool
fts8719_decode(const uint8_t *data, uint32_t max_x, uint32_t max_y, struct fts_frame *frame)
{
    struct fts_frame result = { 0 };
    uint32_t count = data[1] & 0x0f;
    if (count > FTS_CONTACTS) {
        return false;
    }
    for (unsigned i = 0; i < FTS_CONTACTS; i++) {
        const uint8_t *point = data + 2 + 6 * i;
        unsigned id = point[2] >> 4, event = point[0] >> 6;
        if (id >= FTS_CONTACTS) {
            break;
        }
        if (event == 1 || event == 3) {
            continue;
        }
        uint32_t x = (uint32_t)((point[0] & 0x0f) << 8 | point[1]);
        uint32_t y = (uint32_t)((point[2] & 0x0f) << 8 | point[3]);
        if (x > max_x || y > max_y) {
            return false;
        }
        result.x[id] = (uint16_t)x;
        result.y[id] = (uint16_t)y;
        result.active |= 1u << id;
    }
    *frame = result;
    return true;
}

/* The edge the controller announces a report with, kept by PIN_INT until cleared (bsd/dev/board/soc/tlmm.h). */
static void
fts_latch_on(void)
{
    uint32_t cfg = rd(GPIO_INTR_CFG(PIN_INT)) & ~(INTR_ENABLE | INTR_POLARITY | INTR_DETECTION_MASK);

    wr(GPIO_INTR_CFG(PIN_INT), cfg | INTR_RAW_STATUS_EN | INTR_DETECTION(2) | INTR_POLARITY);
    wr(GPIO_INTR_STATUS(PIN_INT), 0);
}

static bool
fts_pending(void)
{
    bool latched = (rd(GPIO_INTR_STATUS(PIN_INT)) & 1) != 0;

    if (latched) {
        wr(GPIO_INTR_STATUS(PIN_INT), 0);
    }
    return latched || !gpio_get(PIN_INT);
}

/* One look at the controller; false: it is given up. */
static bool
fts_poll(unsigned tick)
{
    uint8_t report[FTS_REPORT_BYTES];
    struct fts_frame frame;
    /* Falling-edge IRQ can be a brief pulse: latch it in TLMM hardware (GPIO_INTR_STATUS) so pulses between polls
     * (especially TOUCH_UP on quick taps) are never missed. */
    bool pending = fts_pending(), active = false;
    for (unsigned id = 0; id < FTS_CONTACTS; id++) { active |= contact[id].down; }
    if (fts_is_ft8719) {
        if (!pending) {
            return true;
        }
    } else if (!pending && !active && tick % 20 != 0) {
        return true;
    }
    seen.polls++;
    bool read_ok = fts_is_ft8719 ?
        fts8719_read_report(report) :
        fts_read(0x01, report, sizeof(report));
    uint64_t now = now_us();
    /* This chip returns a CRC-valid all-ff frame while idle. Android reads
     * only on IRQ; our periodic fallback must not reset an idle controller.
     * (With a finger down it is decoded below: no finger, its lift posted.) */
    if (!fts_is_ft8719 && read_ok && !pending && !active && fts_report_empty(report, sizeof(report))) {
        fts_heard(now);
        return true;
    }
    bool decoded = read_ok && (fts_is_ft8719 ?
        fts8719_decode(report, panel_x, panel_y, &frame) :
        fts_decode(report, sizeof(report), panel_x, panel_y, &frame));
    if (decoded) {
        fts_heard(now);
        seen.reports++;
        fts_report(&frame);
    } else {
        seen.bad++;
        trouble.last_failure_us = now;
        if (seen.bad <= 4) {
            if (read_ok) {
                printf("fts: rejected report: %02x %02x %02x %02x %02x %02x %02x %02x\n",
                    report[0], report[1], report[2], report[3], report[4], report[5], report[6], report[7]);
            } else {
                printf("fts: report SPI/status/CRC failure\n");
            }
        }
        if (active && now - trouble.last_good_us >= FTS_LIFT_US) {
            printf("fts: nothing believable for %u ms with a finger down: lifted\n",
                (unsigned)((now - trouble.last_good_us) / 1000));
            fts_release();
        }
        if (++trouble.failures >= 125) {
            fts_release();
            printf("fts: %u consecutive invalid reports (%u SPI failures); previous recoveries %u/3\n",
                trouble.failures, seen.transfers_failed, trouble.resets);
            if (trouble.resets++ >= 3) { return false; }
            fts_reset();
            if (!fts_probe()) { return false; }
            fts_latch_on();
            trouble.failures = 0;
        }
    }
    if (tick % (60 * 250) == 0) {
        printf("fts: polls %u, reports %u, invalid %u, failed SPI reads %u, positions %u, IRQ %s\n",
            seen.polls, seen.reports, seen.bad, seen.transfers_failed, seen.positions,
            gpio_get(PIN_INT) ? "high" : "low");
    }
    return true;
}

static void
fts_thread(__unused void *parameter, __unused wait_result_t result)
{
    bool mapped = touch_map();
    if (looking_only) {
        if (mapped) { touch_look(); }
        thread_terminate(current_thread());
        return;
    }
    if (!touch_begin()) {
        thread_terminate(current_thread());
        return;
    }
    if (!mapped || !fts_bring_up()) {
        printf("fts: touchscreen unavailable\n");
        touch_power_off();
        touch_done();
        darwin_touch_absent(DARWIN_HAS_TOUCH_FT3658U);  /* (another maker's controller on the same wires, perhaps) */
        thread_terminate(current_thread());
        return;
    }
    fts_latch_on();
    touch_done();
    printf("fts: touchscreen ready, %ux%u, ten contacts; polling at 250 Hz (edge latched)\n", panel_x, panel_y);
    trouble.last_good_us = now_us();
    for (unsigned tick = 1; touch_begin(); tick++) {
        if (!fts_poll(tick)) {
            fts_release();
            printf("fts: stopped after repeated controller errors\n");
            touch_power_off();
            touch_done();
            break;
        }
        touch_done();
        touch_sleep_ms(4);
    }
    /* (or the run's end has the controller: darwin_fts_quiesce() powers it off) */
    thread_terminate(current_thread());
}

void
darwin_fts_init(void)
{
    int32_t enabled = 0;
    thread_t thread;
    /* boot-arg touchscreen=1: the controller started, its touches posted to /dev/darwin-touch; -1: only looked at */
    if (!PE_parse_boot_argn("touchscreen", &enabled, sizeof(enabled)) || !enabled) { return; }
    looking_only = enabled == -1;
    /* (called only on a board that lists "touch-ft3658u": bsd/dev/board/core/drivers.c) */
    if (darwin_board()->pins.tlmm == 0 || darwin_board()->clocks.gcc == 0) {
        printf("fts: disabled: the SoC file does not say where the pins and the clock controller are (pins { }, clocks { })\n");
        return;
    }
    if (WIRED->serial_engine == 0 || WIRED->data_in < 0 || WIRED->data_out < 0 || WIRED->clock < 0 ||
        WIRED->chip_select < 0 || WIRED->interrupt < 0) {
        printf("fts: disabled: the board file does not say how the controller is wired (touch { })\n");
        return;
    }
    /* (a report carries 12 bits of a coordinate: a panel larger than that is one the board file has wrong) */
    panel_x = WIRED->max_x != 0 ? WIRED->max_x : FTS_MAX_X;
    panel_y = WIRED->max_y != 0 ? WIRED->max_y : FTS_MAX_Y;
    if (panel_x > FTS_COORDINATE_MAX || panel_y > FTS_COORDINATE_MAX) {
        printf("fts: disabled: touch { } coordinates %u x %u are more than a report can say (%u)\n", panel_x, panel_y,
            FTS_COORDINATE_MAX);
        return;
    }
    /*
     * touch_flip=N: bit 0 mirrors the touches left to right, bit 1 top to bottom.
     * fts_trace=1: the first 40 touches' positions as the controller gives them, in the log.
     * fts_spi_hz=N: the SPI clock, 1 to 12 MHz (default 12 MHz).
     */
    PE_parse_boot_argn("touch_flip", &flip, sizeof(flip));
    PE_parse_boot_argn("fts_trace", &trace, sizeof(trace));
    PE_parse_boot_argn("fts_spi_hz", &spi_hz, sizeof(spi_hz));
    if (spi_hz < 1000000 || spi_hz > 12000000) {
        printf("fts: invalid fts_spi_hz=%u (allowed 1..12 MHz)\n", spi_hz);
        return;
    }
    if (kernel_thread_start(fts_thread, NULL, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        printf("fts: cannot start touchscreen thread\n");
    }
}

/* At the run's end and on a panic's way out (osfmk/arm64/loader_return.c): the controller powered off (this file's head). */
void
darwin_fts_quiesce(void)
{
    touch_quiesce();
}
