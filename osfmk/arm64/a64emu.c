/*
 * The instructions of arm64e user code that a Cortex-A78/A55 (ARMv8.2) does not have, done
 * here when one of them traps (undefined instruction from EL0).
 *
 * Darwin 26 user space is arm64e only. tools/arm64/pacstrip rewrites the code sections of the dyld
 * shared cache and of the programs we ship so that pointer authentication is the identity: a
 * signature is never made and never checked (RETAB -> RET, BLRAA -> BLR, PACIA/AUTIA -> NOP,
 * PACGA -> EOR, ...). What it could not rewrite, or does not know about (code outside the sections
 * it walks, code generated at run time), arrives here, and gets the same meaning:
 *
 *   RETAA/RETAB                        return through x30
 *   BRAA/BRAB/BRAAZ/BRABZ              branch to Xn
 *   BLRAA/BLRAB/BLRAAZ/BLRABZ          call Xn
 *   PAC* / AUT* (register forms), XPACI/XPACD    nothing (the pointer stays as it is)
 *   PACGA Xd, Xn, Xm                   Xd = Xn ^ Xm (register 31 the zero register, as pacstrip's EOR)
 *   LDRAA/LDRAB                        LDR of 64 bits, with the pre-index writeback
 *   LDAPUR, LDAPURS, STLUR (RCPC2)     the access, with a barrier for the acquire or release order
 *   FJCVTZS (JSCVT)                    JavaScript's double -> int32, Z when exact
 *   SB                                 nothing (the exception return is a context synchronization)
 *
 * Anything else stays an undefined instruction (EXC_BAD_INSTRUCTION), as before. The first few
 * emulations of each kind are logged with the process and the address.
 *
 * The instruction is read as the processor fetched it (darwin_a64emu_fetch()): from a page the process may run but
 * not read too -- an execute-only page, vm_protect(VM_PROT_EXECUTE), as JavaScriptCore makes the thunk that writes
 * its JIT code where the processor has no fast JIT permissions; copyin(), whose reads are the process's own, could not
 * read its RETAB, and the process ended on SIGILL at the first JIT compilation.
 *
 * JavaScriptCore's JIT code (the region tagged VM_MEMORY_JAVASCRIPT_JIT_EXECUTABLE_ALLOCATOR) has pointer
 * authentication's instructions in every call through a signed pointer and every return, each a trap here on a
 * processor without them: on redwood fib(27) took 0.8 s under the JIT and 27 ms in the interpreter. One of them done
 * here there is made, in place, what pacstrip makes of the shared cache's (RETAA/RETAB RET, BRAA* BR, BLRAA* BLR,
 * PAC* and AUT* NOP, PACGA EOR) -- the same meaning here, where no signature is made or checked -- so that it traps
 * once (jit_patch()). Only that region, anonymous memory that JavaScriptCore alone writes, and only where the word is
 * still the one done (a compare-and-swap: the JIT may have put other code there meanwhile). A processor fetches either
 * word whole; both do the same. Boot-arg a64emu_jit=0: left as traps.
 */
/*
 * The setters of a saved state are Apple's for kernels with DTrace or of DEVELOPMENT only (mach/arm/thread_status.h);
 * the emulation sets the PC, LR and registers in every kernel, RELEASE among them (which did not build without them).
 */
#define HAS_SET_SAVED_STATE_PC          1
#define HAS_SET_SAVED_STATE_LR          1
#define HAS_SET_SAVED_STATE_REG         1
#define HAS_SET_SAVED_STATE_CPSR        1
#include <mach/mach_types.h>
#include <mach/arm/thread_status.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/task.h>
#include <kern/misc_protos.h>
#include <arm64/proc_reg.h>
#include <machine/atomic.h>
#include <mach/mach_vm.h>
#include <mach/vm_region.h>
#include <vm/vm_map_xnu.h>
#include <arm/machine_routines.h>
#include <arm/caches_internal.h>
#include <pexpert/pexpert.h>
#if defined(XNU_KERNEL_PRIVATE) && defined(__arm64__)
#include <vm/vm_fault.h>
#endif

#include "a64emu.h"
#include "a64emu_fp16.h"

enum {
	EMU_RET, EMU_BR, EMU_BLR, EMU_PAC, EMU_PACGA, EMU_LDRA, EMU_RCPC2, EMU_FJCVTZS, EMU_SB, EMU_LSE, EMU_FP16, EMU_KINDS
};
static const char *const emu_names[EMU_KINDS] = {
	"RETAA/RETAB", "BRAA*", "BLRAA*", "PAC/AUT", "PACGA", "LDRAA/LDRAB", "LDAPUR/STLUR", "FJCVTZS", "SB", "LSE", "FP16"
};
static uint64_t emu_count[EMU_KINDS];

/* Serialize emulated LSE read-modify-write ops when falling back to copyin/copyout. */
#define A64EMU_LSE_BUCKETS 64
static LCK_GRP_DECLARE(a64emu_lse_grp, "a64emu-lse");
static lck_mtx_t a64emu_lse_locks[A64EMU_LSE_BUCKETS];
#if defined(XNU_KERNEL_PRIVATE) && defined(__arm64__)
static int ldar_mode = -1;              /* (boot-arg a64emu_ldar: rewrite LDAPR* -> LDAR*) */
#endif

static void
a64emu_init(void)
{
	for (unsigned i = 0; i < A64EMU_LSE_BUCKETS; i++) {
		lck_mtx_init(&a64emu_lse_locks[i], &a64emu_lse_grp, LCK_ATTR_NULL);
	}
#if defined(XNU_KERNEL_PRIVATE) && defined(__arm64__)
	int mode = 1;
	(void)PE_parse_boot_argn("a64emu_ldar", &mode, sizeof(mode));
	ldar_mode = mode != 0;
#endif
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, a64emu_init);

static inline lck_mtx_t *
a64emu_lse_mtx(user_addr_t addr)
{
	return &a64emu_lse_locks[(addr >> 4) & (A64EMU_LSE_BUCKETS - 1)];
}

static uint64_t
xreg(arm_saved_state_t *ss, unsigned n, bool sp)
{
	if (n == 31) {
		return sp ? get_saved_state_sp(ss) : 0;
	}
	return get_saved_state_reg(ss, n);
}

static void
set_xreg(arm_saved_state_t *ss, unsigned n, uint64_t value, bool sp)
{
	if (n == 31) {
		if (sp) {
			set_saved_state_sp(ss, value);
		}
		return;
	}
	set_saved_state_reg(ss, n, value);
}

/*
 * The emulated loads and stores. An access of 4 or 8 bytes at an address that is a multiple of its size is one
 * access, as the instruction's own would be: copyin() and copyout() go a byte at a time under 16 bytes, and another
 * thread would see, or make, a value half old and half new -- a pointer or a counter of a lock-free structure torn.
 * (A load of 2 bytes reads the word they are in; a store of 2 bytes, or anything not so aligned, is a plain copy.)
 */
static int
user_load(user_addr_t address, uint64_t *value, unsigned size)
{
	uint32_t word;
	int error;

	if (size == 8 && (address & 7) == 0) {
		return copyin_atomic64(address, value);
	}
	if ((size == 4 && (address & 3) == 0) || (size == 2 && (address & 1) == 0)) {
		error = copyin_atomic32(address & ~(user_addr_t)3, &word);
		if (error == 0) {
			*value = size == 4 ? word : (word >> ((address & 2) * 8)) & 0xffff;
		}
		return error;
	}
	return copyin(address, value, size);
}

static int
user_store(user_addr_t address, uint64_t value, unsigned size)
{
	if (size == 8 && (address & 7) == 0) {
		return copyout_atomic64(value, address);
	}
	if (size == 4 && (address & 3) == 0) {
		return copyout_atomic32((uint32_t)value, address);
	}
	return copyout(&value, address, size);
}

/* JavaScript's ToInt32 of a double, as FJCVTZS: the result modulo 2^32, and whether it was exact */
static uint32_t
js_int32(uint64_t bits, bool *exact)
{
	bool negative = (bits >> 63) != 0;
	int exponent = (int)((bits >> 52) & 0x7ff);
	uint64_t fraction = bits & ((1ULL << 52) - 1);
	uint64_t mantissa = fraction | (1ULL << 52), integer;
	uint32_t result;
	bool inexact, overflow;

	if (exponent == 0x7ff) {                        /* infinity, NaN */
		*exact = false;
		return 0;
	}
	if (exponent == 0) {                            /* zero, subnormal */
		*exact = fraction == 0 && !negative;    /* (-0 is not exact) */
		return 0;
	}
	int shift = exponent - 1075;
	if (shift >= 0) {                               /* |value| >= 2^52: an integer, out of range */
		result = shift < 32 ? (uint32_t)(mantissa << shift) : 0;
		*exact = false;
		return negative ? (uint32_t)-result : result;
	}
	if (-shift >= 64) {
		integer = 0;
		inexact = true;
	} else {
		integer = mantissa >> -shift;
		inexact = (mantissa & ((1ULL << -shift) - 1)) != 0;
	}
	overflow = integer > (negative ? 0x80000000ULL : 0x7fffffffULL);
	result = (uint32_t)integer;
	*exact = !inexact && !overflow && !(negative && integer == 0);
	return negative ? (uint32_t)-result : result;
}

#if defined(XNU_KERNEL_PRIVATE) && defined(__arm64__)
/*
 * Translate an EL0 user virtual address to a normal cacheable RAM physical address without touching
 * locks or taking page faults. Returns false on translation/permission failure or non-RAM mappings.
 */
static inline bool
fast_at_s1e0(uint64_t va, bool write, pmap_paddr_t *pa_out)
{
	if ((va & (1ULL << 55)) != 0 || va == 0) {
		return false;
	}
	const uint64_t before = __builtin_arm_rsr64("PAR_EL1");
	if (write) {
		__asm__ volatile ("at s1e0w, %0\n\tisb" : : "r"(va));
	} else {
		__asm__ volatile ("at s1e0r, %0\n\tisb" : : "r"(va));
	}
	uint64_t par = __builtin_arm_rsr64("PAR_EL1");
	__builtin_arm_wsr64("PAR_EL1", before);
	if ((par & 1) != 0 || ((par >> 56) & 0xff) != 0xff) {
		return false;
	}
	pmap_paddr_t pa = (pmap_paddr_t)((par & 0x0000fffffffff000ULL) | (va & 0xfffULL));
	if (pa < gPhysBase || pa >= gPhysBase + gPhysSize) {
		return false;
	}
	*pa_out = pa;
	return true;
}

static inline uint64_t
fast_ram_load(const void *kva, unsigned size)
{
	switch (size) {
	case 1: return *(const volatile uint8_t *)kva;
	case 2: return *(const volatile uint16_t *)kva;
	case 4: return *(const volatile uint32_t *)kva;
	default: return *(const volatile uint64_t *)kva;
	}
}

static inline void
fast_ram_store(void *kva, uint64_t val, unsigned size)
{
	switch (size) {
	case 1: *(volatile uint8_t *)kva = (uint8_t)val; break;
	case 2: *(volatile uint16_t *)kva = (uint16_t)val; break;
	case 4: *(volatile uint32_t *)kva = (uint32_t)val; break;
	default: *(volatile uint64_t *)kva = val; break;
	}
}

/* Rewrite LDAPR{B,H,,} / LDAPUR* #0 / STLUR* #0 in place to ARMv8.0 LDAR/STLR on first trap. */
static void
ldar_patch(pmap_paddr_t pc_pa, uint32_t instr)
{
	uint32_t to;

	if (ldar_mode <= 0) {
		return;
	}
	if ((instr & 0x3ffffc00U) == 0x38bfc000U || (instr & 0x3ffffc00U) == 0x19400000U) {
		to = 0x08dffc00U | (instr & 0xc00003ffU);          /* LDAPR* / LDAPUR* #0 -> LDAR* */
	} else if ((instr & 0x3ffffc00U) == 0x19000000U) {
		to = 0x089ffc00U | (instr & 0xc00003ffU);          /* STLUR* #0 -> STLR* */
	} else {
		return;
	}
	uint32_t *const word = (uint32_t *)phystokv(pc_pa);
	if (!os_atomic_cmpxchg(word, instr, to, relaxed)) {
		return;
	}
	CleanPoU_DcacheRegion((vm_offset_t)word, sizeof(*word));
	InvalidatePoU_Icache();
}

static inline uint64_t
a64emu_llsc_cas(void *kva, unsigned size, uint64_t cmp, uint64_t nw)
{
	uint64_t cur = 0;
	uint32_t tmp = 0;

	switch (size) {
	case 1:
		__asm__ volatile (
			"1: ldaxrb %w0, [%3]\n"
			"   cmp %w0, %w4\n"
			"   b.ne 2f\n"
			"   stlxrb %w1, %w5, [%3]\n"
			"   cbnz %w1, 1b\n"
			"   b 3f\n"
			"2: clrex\n"
			"3:\n"
			: "=&r"(cur), "=&r"(tmp), "+m"(*(volatile uint8_t *)kva)
			: "r"(kva), "r"((uint32_t)cmp), "r"((uint32_t)nw)
			: "cc", "memory");
		return cur & 0xffU;
	case 2:
		__asm__ volatile (
			"1: ldaxrh %w0, [%3]\n"
			"   cmp %w0, %w4\n"
			"   b.ne 2f\n"
			"   stlxrh %w1, %w5, [%3]\n"
			"   cbnz %w1, 1b\n"
			"   b 3f\n"
			"2: clrex\n"
			"3:\n"
			: "=&r"(cur), "=&r"(tmp), "+m"(*(volatile uint16_t *)kva)
			: "r"(kva), "r"((uint32_t)cmp), "r"((uint32_t)nw)
			: "cc", "memory");
		return cur & 0xffffU;
	case 4:
		__asm__ volatile (
			"1: ldaxr %w0, [%3]\n"
			"   cmp %w0, %w4\n"
			"   b.ne 2f\n"
			"   stlxr %w1, %w5, [%3]\n"
			"   cbnz %w1, 1b\n"
			"   b 3f\n"
			"2: clrex\n"
			"3:\n"
			: "=&r"(cur), "=&r"(tmp), "+m"(*(volatile uint32_t *)kva)
			: "r"(kva), "r"((uint32_t)cmp), "r"((uint32_t)nw)
			: "cc", "memory");
		return cur & 0xffffffffU;
	default:
		__asm__ volatile (
			"1: ldaxr %0, [%3]\n"
			"   cmp %0, %4\n"
			"   b.ne 2f\n"
			"   stlxr %w1, %5, [%3]\n"
			"   cbnz %w1, 1b\n"
			"   b 3f\n"
			"2: clrex\n"
			"3:\n"
			: "=&r"(cur), "=&r"(tmp), "+m"(*(volatile uint64_t *)kva)
			: "r"(kva), "r"(cmp), "r"(nw)
			: "cc", "memory");
		return cur;
	}
}

static inline void
a64emu_llsc_casp(void *kva, bool is64, uint64_t cmp0, uint64_t cmp1, uint64_t nw0, uint64_t nw1,
    uint64_t *cur0_out, uint64_t *cur1_out)
{
	uint64_t cur0 = 0, cur1 = 0;
	uint32_t tmp = 0;

	if (!is64) {
		__asm__ volatile (
			"1: ldaxp %w0, %w1, [%4]\n"
			"   cmp %w0, %w5\n"
			"   ccmp %w1, %w6, #0, eq\n"
			"   b.ne 2f\n"
			"   stlxp %w2, %w7, %w8, [%4]\n"
			"   cbnz %w2, 1b\n"
			"   b 3f\n"
			"2: clrex\n"
			"3:\n"
			: "=&r"(cur0), "=&r"(cur1), "=&r"(tmp), "+m"(*(volatile uint64_t *)kva)
			: "r"(kva), "r"((uint32_t)cmp0), "r"((uint32_t)cmp1), "r"((uint32_t)nw0), "r"((uint32_t)nw1)
			: "cc", "memory");
		*cur0_out = cur0 & 0xffffffffU;
		*cur1_out = cur1 & 0xffffffffU;
	} else {
		__asm__ volatile (
			"1: ldaxp %0, %1, [%4]\n"
			"   cmp %0, %5\n"
			"   ccmp %1, %6, #0, eq\n"
			"   b.ne 2f\n"
			"   stlxp %w2, %7, %8, [%4]\n"
			"   cbnz %w2, 1b\n"
			"   b 3f\n"
			"2: clrex\n"
			"3:\n"
			: "=&r"(cur0), "=&r"(cur1), "=&r"(tmp), "+m"(*(volatile uint64_t (*)[2])kva)
			: "r"(kva), "r"(cmp0), "r"(cmp1), "r"(nw0), "r"(nw1)
			: "cc", "memory");
		*cur0_out = cur0;
		*cur1_out = cur1;
	}
}

#define A64EMU_LLSC_OP32_CASE(LD, ST, SEXT, kva, opc, uarg, sarg, cur_out) do { \
	uint32_t _cur = 0, _tmp = 0, _nw = 0, _sc = 0; \
	switch (opc) { \
	case 8: /* SWP */ \
		__asm__ volatile ("1: " LD " %w0, [%3]\n " ST " %w1, %w4, [%3]\n cbnz %w1, 1b" \
		    : "=&r"(_cur), "=&r"(_tmp), "+m"(*(volatile uint32_t *)(kva)) : "r"(kva), "r"(uarg) : "memory"); break; \
	case 0: /* LDADD */ \
		__asm__ volatile ("1: " LD " %w0, [%4]\n add %w2, %w0, %w5\n " ST " %w1, %w2, [%4]\n cbnz %w1, 1b" \
		    : "=&r"(_cur), "=&r"(_tmp), "=&r"(_nw), "+m"(*(volatile uint32_t *)(kva)) : "r"(kva), "r"(uarg) : "memory"); break; \
	case 1: /* LDCLR */ \
		__asm__ volatile ("1: " LD " %w0, [%4]\n bic %w2, %w0, %w5\n " ST " %w1, %w2, [%4]\n cbnz %w1, 1b" \
		    : "=&r"(_cur), "=&r"(_tmp), "=&r"(_nw), "+m"(*(volatile uint32_t *)(kva)) : "r"(kva), "r"(uarg) : "memory"); break; \
	case 2: /* LDEOR */ \
		__asm__ volatile ("1: " LD " %w0, [%4]\n eor %w2, %w0, %w5\n " ST " %w1, %w2, [%4]\n cbnz %w1, 1b" \
		    : "=&r"(_cur), "=&r"(_tmp), "=&r"(_nw), "+m"(*(volatile uint32_t *)(kva)) : "r"(kva), "r"(uarg) : "memory"); break; \
	case 3: /* LDSET */ \
		__asm__ volatile ("1: " LD " %w0, [%4]\n orr %w2, %w0, %w5\n " ST " %w1, %w2, [%4]\n cbnz %w1, 1b" \
		    : "=&r"(_cur), "=&r"(_tmp), "=&r"(_nw), "+m"(*(volatile uint32_t *)(kva)) : "r"(kva), "r"(uarg) : "memory"); break; \
	case 4: /* LDSMAX */ \
		__asm__ volatile ("1: " LD " %w0, [%5]\n " SEXT "\n cmp %w3, %w6\n csel %w2, %w3, %w6, gt\n " ST " %w1, %w2, [%5]\n cbnz %w1, 1b" \
		    : "=&r"(_cur), "=&r"(_tmp), "=&r"(_nw), "=&r"(_sc), "+m"(*(volatile uint32_t *)(kva)) : "r"(kva), "r"(sarg) : "cc", "memory"); break; \
	case 5: /* LDSMIN */ \
		__asm__ volatile ("1: " LD " %w0, [%5]\n " SEXT "\n cmp %w3, %w6\n csel %w2, %w3, %w6, lt\n " ST " %w1, %w2, [%5]\n cbnz %w1, 1b" \
		    : "=&r"(_cur), "=&r"(_tmp), "=&r"(_nw), "=&r"(_sc), "+m"(*(volatile uint32_t *)(kva)) : "r"(kva), "r"(sarg) : "cc", "memory"); break; \
	case 6: /* LDUMAX */ \
		__asm__ volatile ("1: " LD " %w0, [%4]\n cmp %w0, %w5\n csel %w2, %w0, %w5, hi\n " ST " %w1, %w2, [%4]\n cbnz %w1, 1b" \
		    : "=&r"(_cur), "=&r"(_tmp), "=&r"(_nw), "+m"(*(volatile uint32_t *)(kva)) : "r"(kva), "r"(uarg) : "cc", "memory"); break; \
	default: /* LDUMIN */ \
		__asm__ volatile ("1: " LD " %w0, [%4]\n cmp %w0, %w5\n csel %w2, %w0, %w5, lo\n " ST " %w1, %w2, [%4]\n cbnz %w1, 1b" \
		    : "=&r"(_cur), "=&r"(_tmp), "=&r"(_nw), "+m"(*(volatile uint32_t *)(kva)) : "r"(kva), "r"(uarg) : "cc", "memory"); break; \
	} \
	*(cur_out) = _cur; \
} while (0)

static inline uint64_t
a64emu_llsc_op(void *kva, unsigned size, bool is_swp, unsigned opc, uint64_t arg)
{
	unsigned op = is_swp ? 8 : opc;
	uint64_t cur = 0;

	if (size == 1) {
		uint32_t uarg = (uint32_t)(uint8_t)arg;
		int32_t sarg = (int32_t)(int8_t)arg;
		A64EMU_LLSC_OP32_CASE("ldaxrb", "stlxrb", "sxtb %w3, %w0", kva, op, uarg, sarg, &cur);
		return cur & 0xffU;
	}
	if (size == 2) {
		uint32_t uarg = (uint32_t)(uint16_t)arg;
		int32_t sarg = (int32_t)(int16_t)arg;
		A64EMU_LLSC_OP32_CASE("ldaxrh", "stlxrh", "sxth %w3, %w0", kva, op, uarg, sarg, &cur);
		return cur & 0xffffU;
	}
	if (size == 4) {
		uint32_t uarg = (uint32_t)arg;
		int32_t sarg = (int32_t)arg;
		A64EMU_LLSC_OP32_CASE("ldaxr", "stlxr", "mov %w3, %w0", kva, op, uarg, sarg, &cur);
		return cur & 0xffffffffU;
	}
	uint64_t tmp = 0, nw = 0;
	switch (op) {
	case 8: /* SWP */
		__asm__ volatile ("1: ldaxr %0, [%3]\n stlxr %w1, %4, [%3]\n cbnz %w1, 1b"
		    : "=&r"(cur), "=&r"(tmp), "+m"(*(volatile uint64_t *)kva) : "r"(kva), "r"(arg) : "memory");
		break;
	case 0: /* LDADD */
		__asm__ volatile ("1: ldaxr %0, [%4]\n add %2, %0, %5\n stlxr %w1, %2, [%4]\n cbnz %w1, 1b"
		    : "=&r"(cur), "=&r"(tmp), "=&r"(nw), "+m"(*(volatile uint64_t *)kva) : "r"(kva), "r"(arg) : "memory");
		break;
	case 1: /* LDCLR */
		__asm__ volatile ("1: ldaxr %0, [%4]\n bic %2, %0, %5\n stlxr %w1, %2, [%4]\n cbnz %w1, 1b"
		    : "=&r"(cur), "=&r"(tmp), "=&r"(nw), "+m"(*(volatile uint64_t *)kva) : "r"(kva), "r"(arg) : "memory");
		break;
	case 2: /* LDEOR */
		__asm__ volatile ("1: ldaxr %0, [%4]\n eor %2, %0, %5\n stlxr %w1, %2, [%4]\n cbnz %w1, 1b"
		    : "=&r"(cur), "=&r"(tmp), "=&r"(nw), "+m"(*(volatile uint64_t *)kva) : "r"(kva), "r"(arg) : "memory");
		break;
	case 3: /* LDSET */
		__asm__ volatile ("1: ldaxr %0, [%4]\n orr %2, %0, %5\n stlxr %w1, %2, [%4]\n cbnz %w1, 1b"
		    : "=&r"(cur), "=&r"(tmp), "=&r"(nw), "+m"(*(volatile uint64_t *)kva) : "r"(kva), "r"(arg) : "memory");
		break;
	case 4: /* LDSMAX */
		__asm__ volatile ("1: ldaxr %0, [%4]\n cmp %0, %5\n csel %2, %0, %5, gt\n stlxr %w1, %2, [%4]\n cbnz %w1, 1b"
		    : "=&r"(cur), "=&r"(tmp), "=&r"(nw), "+m"(*(volatile uint64_t *)kva) : "r"(kva), "r"((int64_t)arg) : "cc", "memory");
		break;
	case 5: /* LDSMIN */
		__asm__ volatile ("1: ldaxr %0, [%4]\n cmp %0, %5\n csel %2, %0, %5, lt\n stlxr %w1, %2, [%4]\n cbnz %w1, 1b"
		    : "=&r"(cur), "=&r"(tmp), "=&r"(nw), "+m"(*(volatile uint64_t *)kva) : "r"(kva), "r"((int64_t)arg) : "cc", "memory");
		break;
	case 6: /* LDUMAX */
		__asm__ volatile ("1: ldaxr %0, [%4]\n cmp %0, %5\n csel %2, %0, %5, hi\n stlxr %w1, %2, [%4]\n cbnz %w1, 1b"
		    : "=&r"(cur), "=&r"(tmp), "=&r"(nw), "+m"(*(volatile uint64_t *)kva) : "r"(kva), "r"(arg) : "cc", "memory");
		break;
	default: /* LDUMIN */
		__asm__ volatile ("1: ldaxr %0, [%4]\n cmp %0, %5\n csel %2, %0, %5, lo\n stlxr %w1, %2, [%4]\n cbnz %w1, 1b"
		    : "=&r"(cur), "=&r"(tmp), "=&r"(nw), "+m"(*(volatile uint64_t *)kva) : "r"(kva), "r"(arg) : "cc", "memory");
		break;
	}
	return cur;
}

/*
 * Fast path entered with interrupts masked before ml_set_interrupts_enabled(TRUE) in sleh_synchronous.
 * Handles RAM-resident LSE, RCPC/RCPC2, and FP16 instructions directly via AT S1E0* + hardware LL/SC,
 * and rewrites LDAPR/LDAPUR #0/STLUR #0 to ARMv8.0 LDAR/STLR in place.
 */
bool
darwin_a64emu_fast(arm_context_t *context)
{
	arm_saved_state_t *ss = &context->ss;
	uint64_t pc;
	pmap_paddr_t pc_pa, pa;
	uint32_t instr;
	unsigned kind = EMU_KINDS;

	if (!PSR64_IS_USER64(get_saved_state_cpsr(ss))) {
		return false;
	}
	pc = get_saved_state_pc(ss);
	if ((pc & 3) != 0 || !fast_at_s1e0(pc, false, &pc_pa)) {
		return false;
	}
	instr = *(const volatile uint32_t *)phystokv(pc_pa);

	/* Another core may have patched this word in place while our local I-cache held the old word. */
	if ((instr & 0x3ffffc00U) == 0x08dffc00U || (instr & 0x3ffffc00U) == 0x089ffc00U ||
	    instr == 0xd65f03c0U || (instr & 0xfffffc1fU) == 0xd61f0000U ||
	    (instr & 0xfffffc1fU) == 0xd63f0000U || instr == 0xd503201fU) {
		__asm__ volatile ("ic iallu\n\tdsb nsh\n\tisb" : : : "memory");
		return true;
	}

	if ((instr & 0x3ffffc00U) == 0x38bfc000U) {                     /* LDAPR/LDAPRB/LDAPRH */
		unsigned size = 1U << (instr >> 30);
		unsigned rn = (instr >> 5) & 31, rt = instr & 31;
		uint64_t addr = xreg(ss, rn, true);
		if ((addr & (size - 1)) != 0 || !fast_at_s1e0(addr, false, &pa)) {
			return false;
		}
		uint64_t val = fast_ram_load((const void *)phystokv(pa), size);
		__builtin_arm_dmb(0x9);
		set_xreg(ss, rt, val, false);
		set_saved_state_pc(ss, pc + 4);
		ldar_patch(pc_pa, instr);
		os_atomic_inc_orig(&emu_count[EMU_RCPC2], relaxed);
		return true;
	}

	if ((instr & 0x3f200c00U) == 0x19000000U) {                     /* LDAPUR*, STLUR* */
		unsigned size = 1U << (instr >> 30), opc = (instr >> 22) & 3;
		unsigned rd = instr & 31, rn = (instr >> 5) & 31;
		int64_t offset = (int64_t)((uint64_t)((instr >> 12) & 0x1ff) << 55) >> 55;
		uint64_t addr = xreg(ss, rn, true) + (uint64_t)offset;
		if ((addr & (size - 1)) != 0 || !fast_at_s1e0(addr, opc == 0, &pa)) {
			return false;
		}
		if (opc == 0) {
			__builtin_arm_dmb(0xb);
			fast_ram_store((void *)phystokv(pa), xreg(ss, rd, false), size);
			ldar_patch(pc_pa, instr);
		} else {
			if ((size == 8 && opc != 1) || (size == 4 && opc == 3)) {
				return false;
			}
			uint64_t value = fast_ram_load((const void *)phystokv(pa), size);
			__builtin_arm_dmb(0x9);
			if (opc >= 2 && size < 8) {
				unsigned bits = size * 8;
				value = (uint64_t)((int64_t)(value << (64 - bits)) >> (64 - bits));
				if (opc == 3) {
					value &= 0xffffffffULL;
				}
			}
			set_xreg(ss, rd, value, false);
			if (opc == 1 && offset == 0) {
				ldar_patch(pc_pa, instr);
			}
		}
		set_saved_state_pc(ss, pc + 4);
		os_atomic_inc_orig(&emu_count[EMU_RCPC2], relaxed);
		return true;
	}

	if ((instr & 0x3fa07c00U) == 0x08a07c00U) {                     /* CAS/CASA/CASL/CASAL */
		unsigned size = 1U << (instr >> 30);
		unsigned rs = (instr >> 16) & 31, rn = (instr >> 5) & 31, rt = instr & 31;
		uint64_t addr = xreg(ss, rn, true);
		if ((addr & (size - 1)) != 0 || !fast_at_s1e0(addr, true, &pa)) {
			return false;
		}
		uint64_t cur = a64emu_llsc_cas((void *)phystokv(pa), size, xreg(ss, rs, false), xreg(ss, rt, false));
		set_xreg(ss, rs, cur, false);
		set_saved_state_pc(ss, pc + 4);
		os_atomic_inc_orig(&emu_count[EMU_LSE], relaxed);
		return true;
	}

	if ((instr & 0xbfa07c00U) == 0x08207c00U) {                     /* CASP/CASPA/CASPL/CASPAL */
		bool is64 = (instr >> 30) & 1;
		unsigned rs = (instr >> 16) & 31, rn = (instr >> 5) & 31, rt = instr & 31;
		uint64_t addr = xreg(ss, rn, true);
		unsigned psize = is64 ? 16 : 8;
		if ((addr & (psize - 1)) != 0 || !fast_at_s1e0(addr, true, &pa)) {
			return false;
		}
		uint64_t cur0 = 0, cur1 = 0;
		a64emu_llsc_casp((void *)phystokv(pa), is64, xreg(ss, rs, false), xreg(ss, (rs + 1) & 31, false),
		    xreg(ss, rt, false), xreg(ss, (rt + 1) & 31, false), &cur0, &cur1);
		set_xreg(ss, rs, cur0, false);
		set_xreg(ss, (rs + 1) & 31, cur1, false);
		set_saved_state_pc(ss, pc + 4);
		os_atomic_inc_orig(&emu_count[EMU_LSE], relaxed);
		return true;
	}

	if ((instr & 0x3f20fc00U) == 0x38208000U || (instr & 0x3f208c00U) == 0x38200000U) { /* SWP / LD* / ST* */
		bool is_swp = (instr & 0x3f20fc00U) == 0x38208000U;
		unsigned size = 1U << (instr >> 30);
		unsigned opc = (instr >> 12) & 7;
		unsigned rs = (instr >> 16) & 31, rn = (instr >> 5) & 31, rt = instr & 31;
		uint64_t addr = xreg(ss, rn, true);
		if ((addr & (size - 1)) != 0 || !fast_at_s1e0(addr, true, &pa)) {
			return false;
		}
		uint64_t cur = a64emu_llsc_op((void *)phystokv(pa), size, is_swp, opc, xreg(ss, rs, false));
		set_xreg(ss, rt, cur, false);
		set_saved_state_pc(ss, pc + 4);
		os_atomic_inc_orig(&emu_count[EMU_LSE], relaxed);
		return true;
	}

	if (instr == 0xd50330ffU) {                                     /* SB */
		set_saved_state_pc(ss, pc + 4);
		os_atomic_inc_orig(&emu_count[EMU_SB], relaxed);
		return true;
	}

	if ((instr & 0xfffffc00U) == 0x1e7e0000U) {                     /* FJCVTZS */
		unsigned rd = instr & 31, rn = (instr >> 5) & 31;
		uint64_t bits;
		bool exact;
		__builtin_memcpy(&bits, &context->ns.ns_64.v.q[rn], sizeof(bits));
		uint32_t result = js_int32(bits, &exact);
		set_xreg(ss, rd, result, false);
		set_saved_state_cpsr(ss, (get_saved_state_cpsr(ss) & ~0xf0000000U) | (exact ? 0x40000000U : 0));
		set_saved_state_pc(ss, pc + 4);
		os_atomic_inc_orig(&emu_count[EMU_FJCVTZS], relaxed);
		return true;
	}

	if (fp16_emulate_scalar_dp(context, instr) || fp16_emulate_simd(context, instr)) {
		os_atomic_inc_orig(&emu_count[EMU_FP16], relaxed);
		return true;
	}
	(void)kind;
	return false;
}
#else
bool
darwin_a64emu_fast(arm_context_t *context)
{
	(void)context;
	return false;
}
#endif

static bool
emulate(arm_context_t *context, uint32_t instr, unsigned *kind)
{
	arm_saved_state_t *ss = &context->ss;
	uint64_t pc = get_saved_state_pc(ss);
	unsigned rd = instr & 31, rn = (instr >> 5) & 31, rm = (instr >> 16) & 31;

	if ((instr & 0xfffffbffU) == 0xd65f0bffU) {                     /* RETAA, RETAB */
		*kind = EMU_RET;
		set_saved_state_pc(ss, get_saved_state_reg(ss, 30));
		return true;
	}
	if ((instr & 0xfffff800U) == 0xd71f0800U || (instr & 0xfffff81fU) == 0xd61f081fU) {     /* BRAA/BRAB, BRAAZ/BRABZ */
		*kind = EMU_BR;
		set_saved_state_pc(ss, xreg(ss, rn, false));
		return true;
	}
	if ((instr & 0xfffff800U) == 0xd73f0800U || (instr & 0xfffff81fU) == 0xd63f081fU) {     /* BLRAA/BLRAB, BLRAAZ/BLRABZ */
		uint64_t target = xreg(ss, rn, false);

		*kind = EMU_BLR;
		set_saved_state_lr(ss, pc + 4);
		set_saved_state_pc(ss, target);
		return true;
	}
	/* (PACIZA..AUTDZB, opcode 8 to 15, only with Rn 31: with another register they are unallocated, as pacstrip has them) */
	if (((instr & 0xffffc000U) == 0xdac10000U && ((instr & (1U << 13)) == 0 || rn == 31)) ||
	    (instr & 0xfffffbe0U) == 0xdac143e0U) {                     /* PAC*, AUT*, XPACI/XPACD */
		*kind = EMU_PAC;
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xffe0fc00U) == 0x9ac03000U) {                     /* PACGA */
		*kind = EMU_PACGA;
		set_xreg(ss, rd, xreg(ss, rn, false) ^ xreg(ss, rm, false), false);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xff200400U) == 0xf8200400U) {                     /* LDRAA, LDRAB */
		int64_t offset = (int64_t)((uint64_t)(((instr >> 12) & 0x1ff) | ((instr >> 13) & 0x200)) << 54) >> 51;
		uint64_t address = xreg(ss, rn, true) + (uint64_t)offset, value;

		*kind = EMU_LDRA;
		if (user_load((user_addr_t)address, &value, sizeof(value)) != 0) {
			return false;                   /* (a bad address: the undefined instruction stands) */
		}
		if (instr & (1U << 11)) {
			set_xreg(ss, rn, address, true);
		}
		set_xreg(ss, rd, value, false);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0x3f200c00U) == 0x19000000U) {                     /* LDAPUR*, STLUR* */
		unsigned size = 1U << (instr >> 30), opc = (instr >> 22) & 3;
		int64_t offset = (int64_t)((uint64_t)((instr >> 12) & 0x1ff) << 55) >> 55;
		uint64_t address = xreg(ss, rn, true) + (uint64_t)offset, value = 0;

		*kind = EMU_RCPC2;
		if (opc == 0) {                                         /* STLUR: release, then the store */
			value = xreg(ss, rd, false);
			__builtin_arm_dmb(0xb);                         /* DMB ISH */
			if (user_store((user_addr_t)address, value, size) != 0) {
				return false;
			}
		} else {
			if ((size == 8 && opc != 1) || (size == 4 && opc == 3)) {
				return false;                           /* (unallocated) */
			}
			if (user_load((user_addr_t)address, &value, size) != 0) {
				return false;
			}
			__builtin_arm_dmb(0x9);                         /* DMB ISHLD: acquire */
			if (opc >= 2 && size < 8) {                     /* LDAPURS*: sign-extended */
				unsigned bits = size * 8;

				value = (uint64_t)((int64_t)(value << (64 - bits)) >> (64 - bits));
				if (opc == 3) {
					value &= 0xffffffffULL;         /* (to a W register) */
				}
			}
			set_xreg(ss, rd, value, false);
		}
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xfffffc00U) == 0x1e7e0000U) {                     /* FJCVTZS Wd, Dn */
		uint64_t bits;
		bool exact;
		uint32_t result;

		*kind = EMU_FJCVTZS;
		__builtin_memcpy(&bits, &context->ns.ns_64.v.q[rn], sizeof(bits));
		result = js_int32(bits, &exact);
		set_xreg(ss, rd, result, false);
		set_saved_state_cpsr(ss, (get_saved_state_cpsr(ss) & ~0xf0000000U) | (exact ? 0x40000000U : 0));
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if (instr == 0xd50330ffU) {                                     /* SB */
		*kind = EMU_SB;
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0x3ffffc00U) == 0x38bfc000U) {                     /* LDAPR/LDAPRB/LDAPRH (ARMv8.3 RCPC) */
		unsigned size = 1U << (instr >> 30);
		unsigned rn = (instr >> 5) & 31, rt = instr & 31;
		uint64_t val = 0;
		if (user_load((user_addr_t)xreg(ss, rn, true), &val, size) != 0) {
			return false;
		}
		__builtin_arm_dmb(0x9);                         /* DMB ISHLD */
		set_xreg(ss, rt, val, false);
		*kind = EMU_RCPC2;
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	/* ARMv8.1 LSE atomics (for ARMv8.0 CPUs such as Kryo 260) */
	if ((instr & 0xbfa07c00U) == 0x08207c00U) {                     /* CASP/CASPA/CASPL/CASPAL */
		bool is64 = (instr >> 30) & 1;
		unsigned rs = (instr >> 16) & 31, rn = (instr >> 5) & 31, rt = instr & 31;
		user_addr_t addr = (user_addr_t)xreg(ss, rn, true);
		unsigned esize = is64 ? 8 : 4;
		uint64_t cur0 = 0, cur1 = 0;
		uint64_t cmp0 = xreg(ss, rs, false), cmp1 = xreg(ss, (rs + 1) & 31, false);
		uint64_t new0 = xreg(ss, rt, false), new1 = xreg(ss, (rt + 1) & 31, false);
		if (!is64) {
			cmp0 &= 0xffffffffU; cmp1 &= 0xffffffffU;
			new0 &= 0xffffffffU; new1 &= 0xffffffffU;
		}
#if defined(XNU_KERNEL_PRIVATE) && defined(__arm64__)
		if ((addr & ((2 * esize) - 1)) == 0 &&
		    vm_fault(current_map(), (vm_map_offset_t)(addr & ~((uint64_t)PAGE_MASK)),
		    VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) == KERN_SUCCESS) {
			pmap_paddr_t pa;
			boolean_t istate = ml_set_interrupts_enabled(FALSE);
			if (fast_at_s1e0(addr, true, &pa)) {
				a64emu_llsc_casp((void *)phystokv(pa), is64, cmp0, cmp1, new0, new1, &cur0, &cur1);
				ml_set_interrupts_enabled(istate);
				set_xreg(ss, rs, cur0, false);
				set_xreg(ss, (rs + 1) & 31, cur1, false);
				*kind = EMU_LSE;
				set_saved_state_pc(ss, pc + 4);
				return true;
			}
			ml_set_interrupts_enabled(istate);
		}
#endif
		lck_mtx_t *mtx = a64emu_lse_mtx(addr);
		lck_mtx_lock(mtx);
		if (user_load(addr, &cur0, esize) != 0 || user_load(addr + esize, &cur1, esize) != 0) {
			lck_mtx_unlock(mtx);
			return false;
		}
		if (cur0 == cmp0 && cur1 == cmp1) {
			if (user_store(addr, new0, esize) != 0 || user_store(addr + esize, new1, esize) != 0) {
				lck_mtx_unlock(mtx);
				return false;
			}
		}
		lck_mtx_unlock(mtx);
		set_xreg(ss, rs, cur0, false);
		set_xreg(ss, (rs + 1) & 31, cur1, false);
		__builtin_arm_dmb(0xb);                         /* DMB ISH */
		*kind = EMU_LSE;
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0x3fa07c00U) == 0x08a07c00U) {                     /* CAS/CASA/CASL/CASAL */
		unsigned size = 1U << (instr >> 30);
		unsigned rs = (instr >> 16) & 31, rn = (instr >> 5) & 31, rt = instr & 31;
		user_addr_t addr = (user_addr_t)xreg(ss, rn, true);
		uint64_t mask = (size == 8) ? ~0ULL : ((1ULL << (size * 8)) - 1);
		uint64_t cur = 0, cmp = xreg(ss, rs, false) & mask, nw = xreg(ss, rt, false) & mask;
#if defined(XNU_KERNEL_PRIVATE) && defined(__arm64__)
		if ((addr & (size - 1)) == 0 &&
		    vm_fault(current_map(), (vm_map_offset_t)(addr & ~((uint64_t)PAGE_MASK)),
		    VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) == KERN_SUCCESS) {
			pmap_paddr_t pa;
			boolean_t istate = ml_set_interrupts_enabled(FALSE);
			if (fast_at_s1e0(addr, true, &pa)) {
				cur = a64emu_llsc_cas((void *)phystokv(pa), size, cmp, nw);
				ml_set_interrupts_enabled(istate);
				set_xreg(ss, rs, cur, false);
				*kind = EMU_LSE;
				set_saved_state_pc(ss, pc + 4);
				return true;
			}
			ml_set_interrupts_enabled(istate);
		}
#endif
		lck_mtx_t *mtx = a64emu_lse_mtx(addr);
		lck_mtx_lock(mtx);
		if (user_load(addr, &cur, size) != 0) {
			lck_mtx_unlock(mtx);
			return false;
		}
		if ((cur & mask) == cmp && user_store(addr, nw, size) != 0) {
			lck_mtx_unlock(mtx);
			return false;
		}
		lck_mtx_unlock(mtx);
		set_xreg(ss, rs, cur & mask, false);
		__builtin_arm_dmb(0xb);                         /* DMB ISH */
		*kind = EMU_LSE;
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0x3f20fc00U) == 0x38208000U || (instr & 0x3f208c00U) == 0x38200000U) { /* SWP / LD* / ST* */
		bool is_swp = (instr & 0x3f20fc00U) == 0x38208000U;
		unsigned size = 1U << (instr >> 30);
		unsigned opc = (instr >> 12) & 7;
		unsigned rs = (instr >> 16) & 31, rn = (instr >> 5) & 31, rt = instr & 31;
		user_addr_t addr = (user_addr_t)xreg(ss, rn, true);
		uint64_t mask = (size == 8) ? ~0ULL : ((1ULL << (size * 8)) - 1);
		uint64_t cur = 0, arg = xreg(ss, rs, false) & mask, nw = 0;
#if defined(XNU_KERNEL_PRIVATE) && defined(__arm64__)
		if ((addr & (size - 1)) == 0 &&
		    vm_fault(current_map(), (vm_map_offset_t)(addr & ~((uint64_t)PAGE_MASK)),
		    VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) == KERN_SUCCESS) {
			pmap_paddr_t pa;
			boolean_t istate = ml_set_interrupts_enabled(FALSE);
			if (fast_at_s1e0(addr, true, &pa)) {
				cur = a64emu_llsc_op((void *)phystokv(pa), size, is_swp, opc, arg);
				ml_set_interrupts_enabled(istate);
				set_xreg(ss, rt, cur, false);
				*kind = EMU_LSE;
				set_saved_state_pc(ss, pc + 4);
				return true;
			}
			ml_set_interrupts_enabled(istate);
		}
#endif
		lck_mtx_t *mtx = a64emu_lse_mtx(addr);
		lck_mtx_lock(mtx);
		if (user_load(addr, &cur, size) != 0) {
			lck_mtx_unlock(mtx);
			return false;
		}
		cur &= mask;
		if (is_swp) {
			nw = arg;
		} else {
			unsigned bits = size * 8;
			uint64_t sign = 1ULL << (bits - 1);
			int64_t sc = (int64_t)((cur ^ sign) - sign);
			int64_t sa = (int64_t)((arg ^ sign) - sign);
			switch (opc) {
			case 0: nw = (cur + arg) & mask; break;                 /* LDADD */
			case 1: nw = (cur & ~arg) & mask; break;                /* LDCLR */
			case 2: nw = (cur ^ arg) & mask; break;                 /* LDEOR */
			case 3: nw = (cur | arg) & mask; break;                 /* LDSET */
			case 4: nw = (sc > sa ? cur : arg); break;              /* LDSMAX */
			case 5: nw = (sc < sa ? cur : arg); break;              /* LDSMIN */
			case 6: nw = (cur > arg ? cur : arg); break;            /* LDUMAX */
			case 7: nw = (cur < arg ? cur : arg); break;            /* LDUMIN */
			}
		}
		if (user_store(addr, nw, size) != 0) {
			lck_mtx_unlock(mtx);
			return false;
		}
		lck_mtx_unlock(mtx);
		set_xreg(ss, rt, cur, false);
		__builtin_arm_dmb(0xb);                         /* DMB ISH */
		*kind = EMU_LSE;
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if (fp16_emulate_scalar_dp(context, instr) || fp16_emulate_simd(context, instr)) {
		*kind = EMU_FP16;
		return true;
	}
	return false;
}

/* what the current map says of the address: its protection and its region's tag; false where it maps nothing there */
static bool
region_at(uint64_t address, vm_prot_t *protection, unsigned *tag)
{
	mach_vm_address_t addr = address;
	mach_vm_size_t size = 0;
	vm_region_extended_info_data_t info = {};
	mach_msg_type_number_t count = VM_REGION_EXTENDED_INFO_COUNT;
	mach_port_t object = MACH_PORT_NULL;

	/* (the region at the address, or the next one: above it, a hole) */
	if (mach_vm_region(current_map(), &addr, &size, VM_REGION_EXTENDED_INFO, (vm_region_info_t)&info, &count,
	    &object) != KERN_SUCCESS || addr > address) {
		return false;
	}
	*protection = info.protection;
	*tag = info.user_tag;
	return true;
}

/*
 * The current process's instruction at pc, as the processor fetches it: where the process may read it, as it would
 * (copyin()); else where its map lets it run what it cannot read (execute-only), from the page the tables map there.
 * 0, or -1.
 */
int
darwin_a64emu_fetch(uint64_t pc, uint32_t *instr)
{
	if (copyin((user_addr_t)pc, instr, sizeof(*instr)) == 0) {
		return 0;
	}
	vm_prot_t protection;
	unsigned tag;

	if ((pc & 3) != 0 || !region_at(pc, &protection, &tag) || !(protection & VM_PROT_EXECUTE)) {
		return -1;
	}
	const pmap_paddr_t pa = pmap_find_pa(current_map()->pmap, pc);
	if (pa == 0) {
		return -1;
	}
	*instr = (uint32_t)ml_phys_read_word((vm_offset_t)pa);
	return 0;
}

/* (VM_MEMORY_JAVASCRIPT_JIT_EXECUTABLE_ALLOCATOR: JavaScriptCore's tag of its JIT region) */
#define A64EMU_JIT_TAG          64
static uint64_t jit_patched[EMU_KINDS];
static int jit_mode = -1;               /* (boot-arg a64emu_jit, read at the first use) */

/* instr, at pc in JavaScriptCore's JIT code and just done (kind), made what pacstrip makes it, in place */
static void
jit_patch(uint64_t pc, uint32_t instr, unsigned kind)
{
	const unsigned rn = (instr >> 5) & 31;
	uint32_t to;

	switch (kind) {
	case EMU_RET:
		to = 0xd65f03c0U;                       /* RET */
		break;
	case EMU_BR:
		to = 0xd61f0000U | rn << 5;             /* BR Xn */
		break;
	case EMU_BLR:
		to = 0xd63f0000U | rn << 5;             /* BLR Xn */
		break;
	case EMU_PAC:
		to = 0xd503201fU;                       /* NOP */
		break;
	case EMU_PACGA:
		to = 0xca000000U | (instr & 0x001f03ffU);       /* EOR Xd, Xn, Xm */
		break;
	default:
		return;                                 /* (LDRAA's offset, FJCVTZS, RCPC2, SB: no one word does them) */
	}
	if (jit_mode < 0) {
		int mode = 1;

		(void)PE_parse_boot_argn("a64emu_jit", &mode, sizeof(mode));
		jit_mode = mode != 0;
	}
	vm_prot_t protection;
	unsigned tag;

	if (!jit_mode || !region_at(pc, &protection, &tag) || tag != A64EMU_JIT_TAG || !(protection & VM_PROT_EXECUTE)) {
		return;
	}
	const pmap_paddr_t pa = pmap_find_pa(current_map()->pmap, pc);
	if (pa == 0) {
		return;
	}
	uint32_t *const word = (uint32_t *)phystokv(pa);
	if (!os_atomic_cmpxchg(word, instr, to, relaxed)) {
		return;                                 /* (other code there now: the JIT's) */
	}
	CleanPoU_DcacheRegion((vm_offset_t)word, sizeof(*word));
	InvalidatePoU_IcacheRegion((vm_offset_t)word, sizeof(*word));
	const uint64_t n = os_atomic_inc_orig(&jit_patched[kind], relaxed);
	if (n < 3 || n == 1000 || n == 1000000) {
		printf("a64emu: pid %d: %s (%#x) at %#llx made %#x in place (JavaScriptCore's JIT code), %llu so far\n",
		    task_pid(current_task()), emu_names[kind], instr, (unsigned long long)pc, to, (unsigned long long)n + 1);
	}
}

bool
darwin_a64emu(arm_context_t *context)
{
	arm_saved_state_t *ss = &context->ss;
	uint64_t pc;
	uint32_t instr;
	unsigned kind = EMU_KINDS;

	if (!PSR64_IS_USER64(get_saved_state_cpsr(ss))) {
		return false;
	}
	pc = get_saved_state_pc(ss);
	if (darwin_a64emu_fetch(pc, &instr) != 0) {
		return false;
	}
	if (!emulate(context, instr, &kind)) {
		return false;
	}
	jit_patch(pc, instr, kind);
	if (kind < EMU_KINDS) {
		uint64_t n = os_atomic_inc_orig(&emu_count[kind], relaxed);

		if (n < 3 || n == 1000 || n == 1000000) {
			printf("a64emu: pid %d: %s (%#x) at %#llx, %llu so far\n", task_pid(current_task()), emu_names[kind], instr,
			    (unsigned long long)pc, (unsigned long long)n + 1);
		}
	}
	return true;
}
