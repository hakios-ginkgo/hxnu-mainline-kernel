/*
 * Adreno 610 (SM6125) power, clocks, and RPM GLINK support for bsd/dev/board/gpu/.
 * Unlike A660, the A610 has no GMU: GX power and clock are switched directly in GPUCC,
 * while bus clocks and MX/CX rail levels are voted through RPM GLINK.
 */
#include "adreno.h"
#include "rpm_glink.h"

#define A610_CX_GDSC            0x106cu
#define A610_GX_GDSC            0x100cu
#define A610_GX_RCGR            0x101cu
#define A610_GX_CFG             0x1020u
#define A610_GX_GFX3D_CBCR      0x1054u
#define A610_AHB_CBCR           0x1078u
#define A610_CX_GMU_CBCR        0x1098u
#define A610_CXO_CBCR           0x109cu
#define A610_SMMU_VOTE_CBCR     0x5000u

#define PLL_MODE                0x00u
#define A610_PLL_L              0x04u
#define A610_PLL_ALPHA          0x08u
#define A610_PLL_ALPHA_U        0x0cu
#define A610_PLL_USER           0x10u
#define A610_PLL_CONFIG         0x18u
#define A610_PLL_OUTCTRL        (1u << 0)
#define A610_PLL_BYPASSNL       (1u << 1)
#define A610_PLL_RESET_N        (1u << 2)
#define A610_PLL_LOCK_DET       (1u << 31)
#define A610_PLL_AUX2           (1u << 2)
#define A610_PLL_ALPHA_EN       (1u << 24)
#define A610_PLL_CONFIG_VAL     0x4001055bu

#define A610_RCG_ROOT_EN        (1u << 1)
#define A610_RCG_ROOT_OFF       (1u << 31)

static bool
a610_clock_on(const char *name, struct block *b, uint32_t offset, bool check)
{
	wr(b->base + offset, rd(b->base + offset) | CBCR_ENABLE);
	if (!check) {
		(void)rd(b->base + offset);
		return true;
	}
	for (int i = 0; i < 100; i++) {
		if (!(rd(b->base + offset) & CBCR_OFF)) {
			return true;
		}
		sleep_us(10);
	}
	step_say("%s did not come on (%#x)\n", name, rd(b->base + offset));
	return false;
}

static void
a610_clock_off(struct block *b, uint32_t offset)
{
	wr(b->base + offset, rd(b->base + offset) & ~CBCR_ENABLE);
	(void)rd(b->base + offset);
}

static bool
a610_gdsc_on(const char *name, uint32_t offset)
{
	wr(adreno_gpucc.base + offset, rd(adreno_gpucc.base + offset) & ~GDSC_SW_COLLAPSE);
	for (int i = 0; i < 200; i++) {
		if (rd(adreno_gpucc.base + offset) & GDSC_POWER_ON) {
			return true;
		}
		sleep_us(10);
	}
	step_say("%s power switch did not come on (%#x)\n", name, rd(adreno_gpucc.base + offset));
	return false;
}

static void
a610_gdsc_off(uint32_t offset)
{
	wr(adreno_gpucc.base + offset, rd(adreno_gpucc.base + offset) | GDSC_SW_COLLAPSE);
	for (int i = 0; i < 200; i++) {
		if (!(rd(adreno_gpucc.base + offset) & GDSC_POWER_ON)) {
			return;
		}
		sleep_us(10);
	}
}

bool
adreno_a610_step_outside(void)
{
	announce("open RPM GLINK and check GCC clocks for Adreno 610");
	if (!darwin_rpm_glink_init()) {
		return false;
	}
	get(&adreno_gcc, "gpu_cfg_ahb", GCC_A610_CFG_AHB_CBCR);
	get(&adreno_gcc, "gpu_memnoc_gfx", GCC_A610_MEMNOC_GFX_CBCR);
	get(&adreno_gcc, "gpu_snoc_dvm_gfx", GCC_A610_SNOC_DVM_GFX_CBCR);
	get(&adreno_gcc, "bimc_gpu_axi", GCC_A610_BIMC_GPU_AXI_CBCR);
	return true;
}

bool
adreno_a610_step_fuses(void)
{
	uint32_t fuse;

	need(&adreno_qfprom);
	adreno_speed_bin = 0;
	if (adreno_profile != NULL && adreno_profile->gaming_fuse != 0) {
		fuse = get(&adreno_qfprom, "gaming bin fuse", adreno_profile->gaming_fuse);
		step_say("speed bin %u (%s), gaming bin %u\n", adreno_speed_bin, adreno_profile->model, (fuse >> 7) & 1u);
	}
	return true;
}

bool
adreno_a610_step_gpucc(void)
{
	announce("read GPUCC state for Adreno 610");
	need(&adreno_gpucc);
	get(&adreno_gpucc, "cx_gdscr", A610_CX_GDSC);
	get(&adreno_gpucc, "gx_gdscr", A610_GX_GDSC);
	get(&adreno_gpucc, "ahb_cbcr", A610_AHB_CBCR);
	get(&adreno_gpucc, "gx_gfx3d_cbcr", A610_GX_GFX3D_CBCR);
	return true;
}

bool
adreno_a610_step_cx_power(void)
{
	announce("enable GPU bus clocks in GCC and switch CX power on");
	if (!a610_clock_on("gcc_gpu_memnoc_gfx_clk", &adreno_gcc, GCC_A610_MEMNOC_GFX_CBCR, false) ||
	    !a610_clock_on("gcc_bimc_gpu_axi_clk", &adreno_gcc, GCC_A610_BIMC_GPU_AXI_CBCR, false) ||
	    !a610_clock_on("gcc_sys_noc_compute_sf_axi_clk", &adreno_gcc, GCC_A610_SYS_NOC_COMPUTE_SF_AXI_CBCR, true) ||
	    !a610_clock_on("gcc_gpu_snoc_dvm_gfx_clk", &adreno_gcc, GCC_A610_SNOC_DVM_GFX_CBCR, false)) {
		return false;
	}
	if (!(rd(adreno_gpucc.base + A610_CX_GDSC) & GDSC_POWER_ON) && !a610_gdsc_on("CX", A610_CX_GDSC)) {
		return false;
	}
	adreno_cx_ours = true;
	sleep_us(100);
	(void)a610_clock_on("gcc_gpu_memnoc_gfx_clk", &adreno_gcc, GCC_A610_MEMNOC_GFX_CBCR, true);
	(void)a610_clock_on("gcc_gpu_snoc_dvm_gfx_clk", &adreno_gcc, GCC_A610_SNOC_DVM_GFX_CBCR, true);
	(void)a610_clock_on("gcc_bimc_gpu_axi_clk", &adreno_gcc, GCC_A610_BIMC_GPU_AXI_CBCR, false);
	return true;
}

bool
adreno_a610_step_clocks(void)
{
	announce("enable GPUCC CX clocks and SMMU vote");
	wr(adreno_gpucc.base + A610_CX_GMU_CBCR, (rd(adreno_gpucc.base + A610_CX_GMU_CBCR) & ~0xff0u) | (0xfu << 8) | (0xfu << 4));
	return a610_clock_on("gpu_cc_ahb_clk", &adreno_gpucc, A610_AHB_CBCR, true) &&
	       a610_clock_on("gpu_cc_cxo_clk", &adreno_gpucc, A610_CXO_CBCR, true) &&
	       a610_clock_on("gpu_cc_cx_gmu_clk", &adreno_gpucc, A610_CX_GMU_CBCR, false) &&
	       a610_clock_on("gpu_cc_hlos1_vote_gpu_smmu_clk", &adreno_gpucc, A610_SMMU_VOTE_CBCR, false);
}

static uint32_t
a610_set_core_speed(uint32_t mhz, uint32_t level)
{
	uint32_t pll = (2u * mhz >= 1000u) ? 0u : 1u;
	uint32_t source = (pll == 0u) ? 2u : 4u;
	uint32_t l = (20u * mhz) / 192u;
	uint64_t fraction = ((uint64_t)((20u * mhz) % 192u) << 40) / 192u;
	vm_offset_t p = adreno_gpucc.base + 0x100u * pll;
	int i;

	if (!darwin_rpm_glink_rail_level("MX", true, level) ||
	    !darwin_rpm_glink_rail_level("CX", false, level)) {
		step_say("RPM refused rail level %u: leaving core on 19.2 MHz\n", level);
		return 0;
	}
	/* Reset PLL cleanly before programming (e.g. after a previous kernel run). */
	wr(p + PLL_MODE, 0);
	darwin_barrier();
	wr(p + A610_PLL_L, l);
	wr(p + A610_PLL_ALPHA, (uint32_t)fraction);
	wr(p + A610_PLL_ALPHA_U, (uint32_t)(fraction >> 32));
	wr(p + A610_PLL_CONFIG, A610_PLL_CONFIG_VAL);
	wr(p + A610_PLL_USER, (rd(p + A610_PLL_USER) & ~(3u << 20)) | ((pll == 0u ? 0u : 2u) << 20) |
	    A610_PLL_ALPHA_EN | A610_PLL_AUX2);
	wr(p + PLL_MODE, rd(p + PLL_MODE) | A610_PLL_BYPASSNL);
	sleep_us(5);
	wr(p + PLL_MODE, rd(p + PLL_MODE) | A610_PLL_RESET_N);
	for (i = 0; i < 200 && !(rd(p + PLL_MODE) & A610_PLL_LOCK_DET); i++) {
		sleep_us(10);
	}
	if (!(rd(p + PLL_MODE) & A610_PLL_LOCK_DET)) {
		step_say("PLL%u did not lock (%#x)\n", pll, rd(p + PLL_MODE));
		wr(p + PLL_MODE, 0);
		return 0;
	}
	wr(p + PLL_MODE, rd(p + PLL_MODE) | A610_PLL_OUTCTRL);

	wr(adreno_gpucc.base + A610_GX_RCGR, rd(adreno_gpucc.base + A610_GX_RCGR) | A610_RCG_ROOT_EN);
	for (i = 0; i < 100 && (rd(adreno_gpucc.base + A610_GX_RCGR) & A610_RCG_ROOT_OFF); i++) {
		sleep_us(10);
	}
	wr(adreno_gpucc.base + A610_GX_CFG, (rd(adreno_gpucc.base + A610_GX_CFG) & ~0x71fu) | (source << 8) | 3u);
	wr(adreno_gpucc.base + A610_GX_RCGR, rd(adreno_gpucc.base + A610_GX_RCGR) | RCG_UPDATE);
	for (i = 0; i < 500 && (rd(adreno_gpucc.base + A610_GX_RCGR) & RCG_UPDATE); i++) {
		sleep_us(10);
	}
	if (rd(adreno_gpucc.base + A610_GX_RCGR) & RCG_UPDATE) {
		step_say("gx_gfx3d RCG did not switch\n");
		return 0;
	}
	return mhz;
}

bool
adreno_a610_step_core_power(void)
{
	uint32_t speed = adreno_profile ? adreno_profile->default_speed : 0;
	uint32_t asked_mhz = 0, level = 256, set_mhz;

	announce("switch GX power on and raise the 3D core clock");
	if (!a610_gdsc_on("GX", A610_GX_GDSC)) {
		return false;
	}
	/* Park RCG on XO first before touching PLL0/PLL1. */
	wr(adreno_gpucc.base + A610_GX_CFG, rd(adreno_gpucc.base + A610_GX_CFG) & ~0x71fu);
	wr(adreno_gpucc.base + A610_GX_RCGR, rd(adreno_gpucc.base + A610_GX_RCGR) | RCG_UPDATE);
	for (int i = 0; i < 500 && (rd(adreno_gpucc.base + A610_GX_RCGR) & RCG_UPDATE); i++) {
		sleep_us(10);
	}
	if (PE_parse_boot_argn("adreno_speed", &speed, sizeof(speed)) && adreno_profile != NULL &&
	    speed > 0 && speed < adreno_profile->speed_count) {
		asked_mhz = adreno_profile->speeds[speed].khz / 1000u;
		level = adreno_profile->speeds[speed].level;
	} else if (PE_parse_boot_argn("a610_mhz", &asked_mhz, sizeof(asked_mhz)) && adreno_profile != NULL) {
		for (uint32_t i = 1; i < adreno_profile->speed_count; i++) {
			if (adreno_profile->speeds[i].khz / 1000u == asked_mhz) {
				level = adreno_profile->speeds[i].level;
				break;
			}
		}
	} else if (adreno_profile != NULL && speed > 0 && speed < adreno_profile->speed_count) {
		asked_mhz = adreno_profile->speeds[speed].khz / 1000u;
		level = adreno_profile->speeds[speed].level;
	}

	set_mhz = asked_mhz != 0 ? a610_set_core_speed(asked_mhz, level) : 0;
	if (!a610_clock_on("gpu_cc_gx_gfx3d_clk", &adreno_gpucc, A610_GX_GFX3D_CBCR, true)) {
		return false;
	}
	if (set_mhz != 0) {
		wr(adreno_gpucc.base + A610_GX_RCGR, rd(adreno_gpucc.base + A610_GX_RCGR) & ~A610_RCG_ROOT_EN);
		adreno_core_khz = set_mhz * 1000u;
		step_say("3D core running at %u MHz\n", set_mhz);
	} else {
		adreno_core_khz = 19200u;
		step_say("3D core running at 19.2 MHz (XO)\n");
	}
	adreno_is.core_on = true;
	need(&adreno_core);
	get(&adreno_core, "rbbm_status", RBBM_STATUS);
	return true;
}

bool
adreno_a610_gx_on(void)
{
	return (rd(adreno_gpucc.base + A610_GX_GDSC) & GDSC_POWER_ON) != 0 &&
	       !(rd(adreno_gpucc.base + A610_GX_GFX3D_CBCR) & CBCR_OFF);
}

uint32_t
adreno_a610_core_mhz(void)
{
	if (!adreno_is.kept || !adreno_is.core_on) {
		return 0;
	}
	return (adreno_core_khz + 500u) / 1000u;
}

void
adreno_a610_stop(bool power_off)
{
	if (adreno_is.core_running && adreno_is.core_on && !adreno_is.core_lost) {
		adreno_core_bus_halt(adreno_is.core_stuck);
		wr(adreno_core.base + CP_SQE_CNTL, 0);
	}
	if (adreno_is.core_on) {
		wr(adreno_gpucc.base + A610_GX_CFG, rd(adreno_gpucc.base + A610_GX_CFG) & ~0x71fu);
		wr(adreno_gpucc.base + A610_GX_RCGR, rd(adreno_gpucc.base + A610_GX_RCGR) | RCG_UPDATE);
		for (int i = 0; i < 500 && (rd(adreno_gpucc.base + A610_GX_RCGR) & RCG_UPDATE); i++) {
			sleep_us(10);
		}
		a610_clock_off(&adreno_gpucc, A610_GX_GFX3D_CBCR);
		a610_gdsc_off(A610_GX_GDSC);
		wr(adreno_gpucc.base + GPUCC_PLL0_MODE, 0);
		wr(adreno_gpucc.base + GPUCC_PLL1_MODE, 0);
		adreno_is.core_on = false;
	}
	if (adreno_is.zap_loaded) {
		adreno_is.zap_loaded = false;
	}
	adreno_core_space_off();
	if (power_off && adreno_gpucc.base != 0) {
		a610_clock_off(&adreno_gpucc, A610_SMMU_VOTE_CBCR);
		a610_clock_off(&adreno_gpucc, A610_CX_GMU_CBCR);
		a610_clock_off(&adreno_gpucc, A610_CXO_CBCR);
		a610_clock_off(&adreno_gpucc, A610_AHB_CBCR);
		a610_gdsc_off(A610_CX_GDSC);
		a610_clock_off(&adreno_gcc, GCC_A610_SNOC_DVM_GFX_CBCR);
		a610_clock_off(&adreno_gcc, GCC_A610_SYS_NOC_COMPUTE_SF_AXI_CBCR);
		a610_clock_off(&adreno_gcc, GCC_A610_BIMC_GPU_AXI_CBCR);
		a610_clock_off(&adreno_gcc, GCC_A610_MEMNOC_GFX_CBCR);
		adreno_is.cx_off = true;
	}
}

void
adreno_a610_quiesce(void)
{
	if (adreno_is.cx_off) {
		return;
	}
	if (adreno_is.core_running) {
		if (adreno_gpucc.base != 0 && (rd(adreno_gpucc.base + A610_GX_GDSC) & GDSC_POWER_ON)) {
			adreno_core_bus_halt(true);
			wr(adreno_core.base + CP_SQE_CNTL, 0);
		}
		adreno_is.core_running = false;
	}
	adreno_core_space_cut();
}
