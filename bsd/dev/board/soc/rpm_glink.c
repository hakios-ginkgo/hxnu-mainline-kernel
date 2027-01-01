/*
 * RPM GLINK client for SM6125: sends resource requests behind UEFI's already-open
 * "rpm_requests" GLINK channel in the RPM message RAM, ringing the APCS IPC doorbell.
 */
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/systm.h>

#include "board.h"
#include "cache.h"
#include "kernel.h"
#include "rpm_glink.h"
#include "time.h"
#define DARWIN_MMIO_EXACT
#include "mmio.h"

#define TOC_SIZE                256u
#define TOC_MAGIC               0x67727430u     /* "grt0" */
#define TX_FIFO_ID              0x61703272u     /* "ap2r" */
#define RX_FIFO_ID              0x72326170u     /* "r2ap" */
#define IPC_DOORBELL            8u              /* bit 0: RPM */
#define GLINK_CMD_TX_DATA       9u
#define UEFI_CHANNEL            1u              /* "rpm_requests" opened by UEFI */
#define RPM_REQUEST             0x00716572u     /* "req" */
#define RPM_ACTIVE_STATE        0u
#define KEY_KHZ                 0x007a484bu     /* "KHz" */
#define KEY_LEVEL               0x6c766c76u     /* "vlvl" */
#define TYPE_BUS_CLK            0x316b6c63u     /* "clk1" */
#define TYPE_MEM_CLK            0x326b6c63u     /* "clk2" */
#define TYPE_CE_CLK             0x00006563u     /* "ce" */
#define TYPE_RAIL_CX            0x78637772u     /* "rwcx" */
#define TYPE_RAIL_MX            0x786d7772u     /* "rwmx" */
#define LEVEL_NOM               256u

struct rpm_fifo {
	uint32_t offset, size;
	bool found;
};

static LCK_GRP_DECLARE(rpm_glink_lck_grp, "darwin-rpm-glink");
static LCK_MTX_DECLARE(rpm_glink_lock, &rpm_glink_lck_grp);
static vm_offset_t msg_ram, ipc;
static uint32_t msg_ram_size;
static struct rpm_fifo tx_fifo, rx_fifo;
static bool glink_ready;

static bool
fifo_put(const uint32_t *words, uint32_t count)
{
	uint32_t tail = rd(msg_ram + tx_fifo.offset);
	uint32_t head = rd(msg_ram + tx_fifo.offset + 4);
	uint32_t room = tail <= head ? tx_fifo.size - head + tail : tail - head;
	vm_offset_t data = msg_ram + tx_fifo.offset + 8;

	if (count + 8 > room || head >= tx_fifo.size || (head & 3)) {
		printf("rpm: no room in TX FIFO (tail %u, head %u)\n", tail, head);
		return false;
	}
	for (uint32_t i = 0; i < count / 4; i++) {
		wr(data + head, words[i]);
		head = (head + 4) % tx_fifo.size;
	}
	darwin_barrier();
	wr(msg_ram + tx_fifo.offset + 4, head);
	darwin_barrier();
	return true;
}

static bool
fifo_take(void)
{
	uint32_t tail, head, n, words[24];
	vm_offset_t data = msg_ram + rx_fifo.offset + 8;

	for (int i = 0; i < 2000; i++) {
		if (rd(msg_ram + rx_fifo.offset + 4) != rd(msg_ram + rx_fifo.offset)) {
			break;
		}
		sleep_us(100);
	}
	sleep_us(2000);
	tail = rd(msg_ram + rx_fifo.offset);
	head = rd(msg_ram + rx_fifo.offset + 4);
	n = head >= tail ? head - tail : rx_fifo.size - tail + head;
	if (n == 0) {
		printf("rpm: no answer in 200 ms\n");
		return false;
	}
	for (uint32_t i = 0; i < 24 && 4 * i < n; i++) {
		words[i] = rd(data + (tail + 4 * i) % rx_fifo.size);
	}
	if (n >= 40 && (words[0] & 0xffff) == GLINK_CMD_TX_DATA &&
	    words[6] == 0x2367736du && words[9] == 0x00727265u) {
		char text[4 * 13 + 1];
		uint32_t len = words[10] < sizeof(text) - 1 ? words[10] : sizeof(text) - 1;

		memcpy(text, &words[11], len);
		text[len] = 0;
		printf("rpm: REFUSED \"%s\"\n", text);
		wr(msg_ram + rx_fifo.offset, head);
		darwin_barrier();
		return false;
	}
	wr(msg_ram + rx_fifo.offset, head);
	darwin_barrier();
	return true;
}

static bool
rpm_send(const uint32_t *words, uint32_t count)
{
	bool answered = false;

	lck_mtx_lock(&rpm_glink_lock);
	if (fifo_put(words, count)) {
		wr(ipc + IPC_DOORBELL, 1);
		darwin_barrier();
		answered = fifo_take();
	}
	lck_mtx_unlock(&rpm_glink_lock);
	return answered;
}

static bool
rpm_ask_key(const char *what, uint32_t type, uint32_t id, uint32_t key, uint32_t value)
{
	static uint32_t msg_id = 0x7000;
	uint32_t m[14];

	m[0] = GLINK_CMD_TX_DATA | (UEFI_CHANNEL << 16);
	m[1] = 0;
	m[2] = 40;
	m[3] = 0;
	m[4] = RPM_REQUEST;
	m[5] = 20 + 12;
	m[6] = msg_id++;
	m[7] = RPM_ACTIVE_STATE;
	m[8] = type;
	m[9] = id;
	m[10] = 12;
	m[11] = key;
	m[12] = 4;
	m[13] = value;
	if (!rpm_send(m, sizeof(m))) {
		printf("rpm: request for %s (%u) failed\n", what, value);
		return false;
	}
	return true;
}

bool
darwin_rpm_glink_init(void)
{
	const struct darwin_board *board = darwin_board();
	vm_offset_t toc;
	uint32_t count;

	if (glink_ready) {
		return true;
	}
	if (board == NULL || board->rpm_glink.msg_ram == 0 || board->rpm_glink.msg_ram_size < TOC_SIZE ||
	    board->rpm_glink.ipc == 0) {
		printf("rpm: rpm-glink addresses not configured\n");
		return false;
	}
	msg_ram_size = board->rpm_glink.msg_ram_size;
	msg_ram = ml_io_map(board->rpm_glink.msg_ram, msg_ram_size);
	ipc = ml_io_map(board->rpm_glink.ipc, 0x1000);
	if (msg_ram == 0 || ipc == 0) {
		return false;
	}
	toc = msg_ram + msg_ram_size - TOC_SIZE;
	count = rd(toc + 4);
	if (rd(toc) != TOC_MAGIC || count > (TOC_SIZE - 8) / 12) {
		printf("rpm: invalid message RAM TOC magic %#x count %u\n", rd(toc), count);
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint32_t id = rd(toc + 8 + 12 * i);
		uint32_t offset = rd(toc + 12 + 12 * i);
		uint32_t size = rd(toc + 16 + 12 * i);
		struct rpm_fifo *f = id == TX_FIFO_ID ? &tx_fifo : id == RX_FIFO_ID ? &rx_fifo : NULL;

		if (f != NULL && offset + size <= msg_ram_size) {
			f->offset = offset;
			f->size = size;
			f->found = true;
		}
	}
	if (!tx_fifo.found || !rx_fifo.found) {
		printf("rpm: TX/RX FIFOs not found in message RAM\n");
		return false;
	}
	if (!rpm_ask_key("bimc", TYPE_MEM_CLK, 0, KEY_KHZ, 400000)) {
		return false;
	}
	(void)rpm_ask_key("snoc", TYPE_BUS_CLK, 2, KEY_KHZ, 200000);
	(void)rpm_ask_key("ce1", TYPE_CE_CLK, 0, KEY_KHZ, 100000);
	glink_ready = true;
	printf("rpm: GLINK ready (bimc 400 MHz, snoc 200 MHz, ce1 100 MHz)\n");
	return true;
}

bool
darwin_rpm_glink_rail_level(const char *what, bool mx, uint32_t level)
{
	if (!glink_ready && !darwin_rpm_glink_init()) {
		return false;
	}
	if (level < LEVEL_NOM) {
		level = LEVEL_NOM;
	}
	return rpm_ask_key(what, mx ? TYPE_RAIL_MX : TYPE_RAIL_CX, 0, KEY_LEVEL, level);
}
