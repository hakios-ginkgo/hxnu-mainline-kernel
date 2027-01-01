/*
 * ARMv8.2-A FEAT_FP16 emulation for ARMv8.0 cores (used by osfmk/arm64/a64emu.c).
 *
 * Pure integer IEEE-754 binary16 arithmetic and decoding: touches no VFP/NEON hardware registers
 * inside EL1 exception context.
 */
#ifndef _ARM64_A64EMU_FP16_H_
#define _ARM64_A64EMU_FP16_H_

#include <stdint.h>
#include <stdbool.h>
#include <mach/arm/thread_status.h>

#define A64EMU_FP16_QNAN        0x7e00u
#define A64EMU_FP32_QNAN        0x7fc00000u

static inline uint16_t
fp16_reg_get(const arm_context_t *ctx, unsigned reg, unsigned lane)
{
	uint16_t lanes[8];

	__builtin_memcpy(lanes, &ctx->ns.ns_64.v.q[reg], sizeof(lanes));
	return lanes[lane & 7u];
}

static inline void
fp16_reg_set_scalar(arm_context_t *ctx, unsigned reg, uint16_t val)
{
	uint64_t vec[2] = { (uint64_t)val, 0 };

	__builtin_memcpy(&ctx->ns.ns_64.v.q[reg], vec, sizeof(vec));
}

static inline void
fp16_vec_get(const arm_context_t *ctx, unsigned reg, uint16_t lanes[8])
{
	__builtin_memcpy(lanes, &ctx->ns.ns_64.v.q[reg], 16);
}

static inline void
fp16_vec_set(arm_context_t *ctx, unsigned reg, const uint16_t lanes[8], bool q128)
{
	uint64_t vec[2] = { 0, 0 };

	__builtin_memcpy(vec, lanes, q128 ? 16 : 8);
	__builtin_memcpy(&ctx->ns.ns_64.v.q[reg], vec, 16);
}

static inline bool
fp16_is_nan(uint16_t h)
{
	return (h & 0x7fffu) > 0x7c00u;
}

static inline bool
fp16_is_zero(uint16_t h)
{
	return (h & 0x7fffu) == 0;
}

static inline uint16_t
fp16_expand_imm8(uint8_t imm8)
{
	uint16_t sign = (uint16_t)(imm8 & 0x80u) << 8;
	uint16_t b_not = ((imm8 & 0x40u) == 0) ? 1u : 0u;
	uint16_t exp = (b_not << 4) | ((uint16_t)(imm8 & 0x40u) ? 0x0cu : 0x00u) |
	    ((uint16_t)(imm8 >> 4) & 0x03u);
	uint16_t frac = (uint16_t)(imm8 & 0x0fu) << 6;

	/* ARM aBbbbbbcdefgh: bit6=0 => exp = 1_00_bc; bit6=1 => exp = 0_11_bc -> WAIT: check bit pattern!
	 * Actually for 5-bit exp: exp[4] = NOT(b), exp[3:2] = Replicate(b, 2), exp[1:0] = imm8[5:4].
	 * Let's verify 1.0 (0x70 = 0b0111_0000): b=1 => b_not=0, rep=11, 5:4=11 => exp = 0_11_11 = 0x0f (1.0!).
	 * Check 2.0 (0x00 = 0b0000_0000): b=0 => b_not=1, rep=00, 5:4=00 => exp = 1_00_00 = 0x10 (2.0!).
	 */
	return sign | (exp << 10) | frac;
}

static inline uint32_t
fp16_to_f32(uint16_t h)
{
	uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
	uint32_t exp = (h >> 10) & 0x1fu;
	uint32_t frac = h & 0x3ffu;

	if (exp == 0) {
		if (frac == 0) {
			return sign;
		}
		int e = 127 - 14;
		while ((frac & 0x400u) == 0) {
			frac <<= 1;
			e--;
		}
		return sign | ((uint32_t)e << 23) | ((frac & 0x3ffu) << 13);
	}
	if (exp == 0x1fu) {
		if (frac == 0) {
			return sign | 0x7f800000u;
		}
		return sign | 0x7fc00000u | (frac << 13);
	}
	return sign | ((exp + (127u - 15u)) << 23) | (frac << 13);
}

static inline uint16_t
f32_to_fp16(uint32_t f)
{
	uint16_t sign = (uint16_t)((f >> 16) & 0x8000u);
	int exp = (int)((f >> 23) & 0xffu);
	uint32_t frac = f & 0x7fffffu;

	if (exp == 0xff) {
		if (frac == 0) {
			return sign | 0x7c00u;
		}
		return sign | 0x7e00u | (uint16_t)(frac >> 13);
	}
	int e16 = exp - 127 + 15;
	if (e16 >= 0x1f) {
		return sign | 0x7c00u;
	}
	if (e16 <= 0) {
		if (exp == 0 && frac == 0) {
			return sign;
		}
		if (e16 < -10) {
			return sign;
		}
		uint32_t mant = (exp == 0) ? frac : (frac | 0x800000u);
		int shift = 14 - e16; /* total shift right from 24-bit mant to 10-bit frac (13 + (1 - e16)) */
		uint32_t low_mask = (1u << shift) - 1u;
		uint32_t half = 1u << (shift - 1);
		uint32_t rem = mant & low_mask;
		uint32_t out = mant >> shift;
		if (rem > half || (rem == half && (out & 1u))) {
			out++;
		}
		return sign | (uint16_t)out;
	}
	uint32_t rem = frac & 0x1fffu;
	uint32_t out = frac >> 13;
	if (rem > 0x1000u || (rem == 0x1000u && (out & 1u))) {
		out++;
		if (out == 0x400u) {
			out = 0;
			e16++;
			if (e16 >= 0x1f) {
				return sign | 0x7c00u;
			}
		}
	}
	return sign | ((uint16_t)e16 << 10) | (uint16_t)out;
}

static inline uint32_t
f32_round_norm(uint32_t sign, int exp, uint64_t mant27)
{
	/* mant27 has implicit bit at bit 26 (0x04000000), GRS in bits 2:0 */
	if (mant27 == 0) {
		return sign;
	}
	while (mant27 >= (1ULL << 27)) {
		uint64_t sticky = mant27 & 1ULL;
		mant27 = (mant27 >> 1) | sticky;
		exp++;
	}
	while ((mant27 & (1ULL << 26)) == 0 && exp > -32) {
		mant27 <<= 1;
		exp--;
	}
	if (exp >= 0xff) {
		return sign | 0x7f800000u;
	}
	if (exp <= 0) {
		int shift = 1 - exp;
		if (shift >= 30) {
			return sign;
		}
		uint64_t mask = (1ULL << shift) - 1ULL;
		uint64_t sticky = (mant27 & mask) != 0 ? 1ULL : 0ULL;
		mant27 = (mant27 >> shift) | sticky;
		exp = 0;
	}
	uint32_t grs = (uint32_t)(mant27 & 7u);
	uint32_t frac = (uint32_t)((mant27 >> 3) & 0x7fffffu);
	if (grs > 4u || (grs == 4u && (frac & 1u))) {
		frac++;
		if (frac == 0x800000u) {
			frac = 0;
			exp++;
			if (exp >= 0xff) {
				return sign | 0x7f800000u;
			}
		} else if (exp == 0 && (mant27 >> 3) == 0x7fffffu) {
			exp = 1;
		}
	}
	return sign | ((uint32_t)exp << 23) | frac;
}

static inline void
f32_unpack(uint32_t f, uint32_t *sign, int *exp, uint64_t *mant23, bool *is_nan, bool *is_inf)
{
	*sign = f & 0x80000000u;
	uint32_t e = (f >> 23) & 0xffu;
	uint32_t m = f & 0x7fffffu;

	*is_nan = (e == 0xffu && m != 0);
	*is_inf = (e == 0xffu && m == 0);
	if (e == 0) {
		*exp = m ? 1 : 0;
		*mant23 = m;
		while (*mant23 && (*mant23 & 0x800000u) == 0) {
			*mant23 <<= 1;
			(*exp)--;
		}
	} else {
		*exp = (int)e;
		*mant23 = m | 0x800000u;
	}
}

static inline uint32_t
f32_add(uint32_t a, uint32_t b)
{
	uint32_t sa, sb;
	int ea, eb;
	uint64_t ma, mb;
	bool na, nb, ia, ib;

	f32_unpack(a, &sa, &ea, &ma, &na, &ia);
	f32_unpack(b, &sb, &eb, &mb, &nb, &ib);
	if (na) {
		return a | 0x00400000u;
	}
	if (nb) {
		return b | 0x00400000u;
	}
	if (ia && ib) {
		return (sa == sb) ? a : A64EMU_FP32_QNAN;
	}
	if (ia) {
		return a;
	}
	if (ib) {
		return b;
	}
	if (ma == 0 && mb == 0) {
		return (sa & sb); /* +0 unless both -0 (RNE) */
	}
	if (ma == 0) {
		return b;
	}
	if (mb == 0) {
		return a;
	}
	if (ea < eb || (ea == eb && ma < mb)) {
		uint32_t ts = sa; sa = sb; sb = ts;
		int te = ea; ea = eb; eb = te;
		uint64_t tm = ma; ma = mb; mb = tm;
	}
	ma <<= 3;
	mb <<= 3;
	int diff = ea - eb;
	if (diff > 0) {
		if (diff >= 30) {
			mb = 1;
		} else {
			uint64_t sticky = ((mb & ((1ULL << diff) - 1ULL)) != 0) ? 1ULL : 0ULL;
			mb = (mb >> diff) | sticky;
		}
	}
	if (sa == sb) {
		return f32_round_norm(sa, ea, ma + mb);
	}
	uint64_t res = ma - mb;
	if (res == 0) {
		return 0; /* RNE: x + (-x) = +0 */
	}
	return f32_round_norm(sa, ea, res);
}

static inline uint32_t
f32_sub(uint32_t a, uint32_t b)
{
	return f32_add(a, b ^ 0x80000000u);
}

static inline uint32_t
f32_mul(uint32_t a, uint32_t b)
{
	uint32_t sa, sb, sign;
	int ea, eb;
	uint64_t ma, mb;
	bool na, nb, ia, ib;

	f32_unpack(a, &sa, &ea, &ma, &na, &ia);
	f32_unpack(b, &sb, &eb, &mb, &nb, &ib);
	sign = sa ^ sb;
	if (na) {
		return a | 0x00400000u;
	}
	if (nb) {
		return b | 0x00400000u;
	}
	if ((ia && mb == 0) || (ib && ma == 0)) {
		return A64EMU_FP32_QNAN;
	}
	if (ia || ib) {
		return sign | 0x7f800000u;
	}
	if (ma == 0 || mb == 0) {
		return sign;
	}
	/* ma, mb have bit 23 set; product has bit 46 or 47 set -> shift right 20 to place bit 46 at bit 26 */
	uint64_t prod = ma * mb;
	uint64_t sticky = (prod & ((1ULL << 20) - 1ULL)) ? 1ULL : 0ULL;
	return f32_round_norm(sign, ea + eb - 127, (prod >> 20) | sticky);
}

static inline uint32_t
f32_div(uint32_t a, uint32_t b)
{
	uint32_t sa, sb, sign;
	int ea, eb;
	uint64_t ma, mb;
	bool na, nb, ia, ib;

	f32_unpack(a, &sa, &ea, &ma, &na, &ia);
	f32_unpack(b, &sb, &eb, &mb, &nb, &ib);
	sign = sa ^ sb;
	if (na) {
		return a | 0x00400000u;
	}
	if (nb) {
		return b | 0x00400000u;
	}
	if ((ia && ib) || (ma == 0 && mb == 0)) {
		return A64EMU_FP32_QNAN;
	}
	if (ia || mb == 0) {
		return sign | 0x7f800000u;
	}
	if (ib || ma == 0) {
		return sign;
	}
	/* Shift numerator by 27 so quotient has implicit bit at 26..27 */
	uint64_t num = ma << 26;
	int exp = ea - eb + 127;
	if (ma < mb) {
		num <<= 1;
		exp--;
	}
	uint64_t q = num / mb;
	uint64_t rem = num % mb;
	if (rem) {
		q |= 1ULL;
	}
	return f32_round_norm(sign, exp, q);
}

static inline uint32_t
f32_sqrt(uint32_t a)
{
	uint32_t sa;
	int ea;
	uint64_t ma;
	bool na, ia;

	f32_unpack(a, &sa, &ea, &ma, &na, &ia);
	if (na) {
		return a | 0x00400000u;
	}
	if (ma == 0) {
		return sa; /* +/- 0 */
	}
	if (sa != 0) {
		return A64EMU_FP32_QNAN;
	}
	if (ia) {
		return a;
	}
	int e_unbiased = ea - 127;
	if (e_unbiased & 1) {
		ma <<= 1;
		e_unbiased--;
	}
	/* ma in [2^23, 2^25); scale by 2^29 -> target range [2^52, 2^54), root in [2^26, 2^27) */
	uint64_t val = ma << 29;
	uint64_t root = 0;
	uint64_t bit = 1ULL << 27;
	while (bit > 0) {
		uint64_t cand = root | bit;
		if (cand <= val / cand) {
			root = cand;
		}
		bit >>= 1;
	}
	if (root * root < val) {
		root |= 1ULL;
	}
	return f32_round_norm(0, (e_unbiased >> 1) + 127, root);
}

static inline uint16_t
fp16_fma(uint16_t ha, uint16_t hb, uint16_t hc)
{
	uint32_t a = fp16_to_f32(ha);
	uint32_t b = fp16_to_f32(hb);
	uint32_t c = fp16_to_f32(hc);
	/* Since a and b have 11-bit significands, a*b has <= 22 bits: EXACT in f32 (24 bits)! */
	uint32_t sa, sb, sc;
	int ea, eb, ec;
	uint64_t ma, mb, mc;
	bool na, nb, nc, ia, ib, ic;

	f32_unpack(a, &sa, &ea, &ma, &na, &ia);
	f32_unpack(b, &sb, &eb, &mb, &nb, &ib);
	f32_unpack(c, &sc, &ec, &mc, &nc, &ic);
	if (na || nb || nc) {
		return A64EMU_FP16_QNAN;
	}
	uint32_t sp = sa ^ sb;
	if ((ia && mb == 0) || (ib && ma == 0)) {
		return A64EMU_FP16_QNAN;
	}
	if (ia || ib) {
		if (ic && sp != sc) {
			return A64EMU_FP16_QNAN;
		}
		return f32_to_fp16(sp | 0x7f800000u);
	}
	if (ic) {
		return hc;
	}
	if (ma == 0 || mb == 0) {
		if (mc == 0) {
			return (sp == sc) ? (uint16_t)(sp >> 16) : 0;
		}
		return hc;
	}
	/* prod = exact product aligned so bit 46 is implicit bit 1; fit cleanly into uint64 via f32_add if |ep-ec| fits,
	 * or note ma*mb only uses top 22 bits so it ALWAYS fits in f32 exactly (mant23 has >=2 zero trailing bits)! */
	uint32_t prod_f32 = f32_mul(a, b); /* Exact unless prod overflows/underflows f32 (impossible for fp16 inputs since fp16 exp in [-24, 15] -> prod exp in [-48, 30]!) */
	return f32_to_fp16(f32_add(prod_f32, c));
}

static inline uint32_t
fp16_cmp_nzcv(uint16_t ha, uint16_t hb)
{
	if (fp16_is_nan(ha) || fp16_is_nan(hb)) {
		return 0x30000000u; /* N=0, Z=0, C=1, V=1 */
	}
	if (fp16_is_zero(ha) && fp16_is_zero(hb)) {
		return 0x60000000u; /* N=0, Z=1, C=1, V=0 */
	}
	int32_t ia = (ha & 0x8000u) ? -(int32_t)(ha & 0x7fffu) : (int32_t)(ha & 0x7fffu);
	int32_t ib = (hb & 0x8000u) ? -(int32_t)(hb & 0x7fffu) : (int32_t)(hb & 0x7fffu);
	if (ia == ib) {
		return 0x60000000u;
	}
	return (ia < ib) ? 0x80000000u : 0x20000000u;
}

static inline uint16_t
fp16_minmax(uint16_t ha, uint16_t hb, bool is_min, bool is_nm)
{
	bool na = fp16_is_nan(ha);
	bool nb = fp16_is_nan(hb);

	if (is_nm) {
		if (na && nb) {
			return A64EMU_FP16_QNAN;
		}
		if (na) {
			return hb;
		}
		if (nb) {
			return ha;
		}
	} else if (na || nb) {
		return A64EMU_FP16_QNAN;
	}
	if (fp16_is_zero(ha) && fp16_is_zero(hb)) {
		return is_min ? (ha | hb) : (ha & hb); /* min(+0,-0)=-0, max(+0,-0)=+0 */
	}
	int32_t ia = (ha & 0x8000u) ? -(int32_t)(ha & 0x7fffu) : (int32_t)(ha & 0x7fffu);
	int32_t ib = (hb & 0x8000u) ? -(int32_t)(hb & 0x7fffu) : (int32_t)(hb & 0x7fffu);
	return is_min ? ((ia < ib) ? ha : hb) : ((ia > ib) ? ha : hb);
}

static inline uint16_t
fp16_from_int(uint64_t val, bool is_signed)
{
	if (val == 0) {
		return 0;
	}
	uint32_t sign = 0;
	if (is_signed && (int64_t)val < 0) {
		sign = 0x80000000u;
		val = (uint64_t)(-(int64_t)val);
	}
	int top = 63 - __builtin_clzll(val);
	int exp = 127 + top;
	uint64_t mant27;
	if (top <= 26) {
		mant27 = val << (26 - top);
	} else {
		int shift = top - 26;
		uint64_t sticky = (val & ((1ULL << shift) - 1ULL)) ? 1ULL : 0ULL;
		mant27 = (val >> shift) | sticky;
	}
	return f32_to_fp16(f32_round_norm(sign, exp, mant27));
}

/* Round modes matching ARM RMode / rint encoding: 0=N, 1=P (+Inf), 2=M (-Inf), 3=Z, 4=A (away) */
static inline int
fp16_round_dir(bool neg, unsigned rmode, bool half, bool gt_half, bool lsb_odd)
{
	switch (rmode) {
	case 0: /* N: ties to even */
		return (gt_half || (half && lsb_odd)) ? 1 : 0;
	case 1: /* P: toward +Inf */
		return (!neg && (gt_half || half)) ? 1 : 0;
	case 2: /* M: toward -Inf */
		return (neg && (gt_half || half)) ? 1 : 0;
	case 3: /* Z: toward 0 */
		return 0;
	default: /* A: ties away from 0 */
		return (gt_half || half) ? 1 : 0;
	}
}

static inline uint16_t
fp16_rint(uint16_t h, unsigned rmode)
{
	uint16_t sign = h & 0x8000u;
	uint16_t exp = (h >> 10) & 0x1fu;
	uint16_t frac = h & 0x3ffu;

	if (exp == 0x1fu) {
		return frac ? (h | 0x0200u) : h;
	}
	if (exp == 0 && frac == 0) {
		return h;
	}
	int e_unbiased = (int)exp - 15;
	if (e_unbiased >= 10) {
		return h;
	}
	if (e_unbiased < 0) {
		bool gt_half = (e_unbiased == -1 && frac != 0);
		bool half = (e_unbiased == -1 && frac == 0);
		int inc = fp16_round_dir(sign != 0, rmode, half, gt_half, false);
		return sign | (inc ? 0x3c00u : 0u);
	}
	int frac_bits = 10 - e_unbiased;
	uint16_t mask = (uint16_t)((1u << frac_bits) - 1u);
	uint16_t half_bit = (uint16_t)(1u << (frac_bits - 1));
	uint16_t rem = frac & mask;
	uint16_t base = (h & (uint16_t)~mask);
	bool inc = fp16_round_dir(sign != 0, rmode, rem == half_bit, rem > half_bit, (base & (1u << frac_bits)) != 0);
	return base + (inc ? (uint16_t)(1u << frac_bits) : 0u);
}

static inline uint64_t
fp16_to_int(uint16_t h, bool is_signed, unsigned bits, unsigned rmode)
{
	uint64_t umax = (bits == 64) ? ~0ULL : ((1ULL << bits) - 1ULL);
	int64_t smin = (bits == 64) ? INT64_MIN : (bits == 32 ? (int64_t)INT32_MIN : (int64_t)INT16_MIN);
	int64_t smax = (bits == 64) ? INT64_MAX : (bits == 32 ? (int64_t)INT32_MAX : (int64_t)INT16_MAX);

	if (fp16_is_nan(h)) {
		return 0;
	}
	bool neg = (h & 0x8000u) != 0;
	uint16_t exp = (h >> 10) & 0x1fu;
	if (exp == 0x1fu) {
		if (is_signed) {
			return (uint64_t)(neg ? smin : smax);
		}
		return neg ? 0ULL : umax;
	}
	uint16_t r = fp16_rint(h, rmode);
	if (fp16_is_zero(r)) {
		return 0;
	}
	neg = (r & 0x8000u) != 0;
	int e_unbiased = (int)((r >> 10) & 0x1fu) - 15;
	uint64_t sig = (r & 0x3ffu) | 0x400u;
	uint64_t mag = (e_unbiased >= 10) ? (sig << (e_unbiased - 10)) : (sig >> (10 - e_unbiased));

	if (!is_signed) {
		if (neg) {
			return 0;
		}
		return (mag > umax) ? umax : mag;
	}
	if (neg) {
		uint64_t abs_min = (uint64_t)(-(smin + 1)) + 1ULL;
		return (mag >= abs_min) ? (uint64_t)smin : (uint64_t)(-(int64_t)mag);
	}
	return (mag >= (uint64_t)smax) ? (uint64_t)smax : mag;
}

static inline bool
fp16_cond_holds(uint32_t cpsr, unsigned cond)
{
	bool n = (cpsr & 0x80000000u) != 0;
	bool z = (cpsr & 0x40000000u) != 0;
	bool c = (cpsr & 0x20000000u) != 0;
	bool v = (cpsr & 0x10000000u) != 0;
	bool res;

	switch (cond >> 1) {
	case 0: res = z; break;
	case 1: res = c; break;
	case 2: res = n; break;
	case 3: res = v; break;
	case 4: res = c && !z; break;
	case 5: res = (n == v); break;
	case 6: res = !z && (n == v); break;
	default: return true; /* 0xe (AL) and 0xf (NV) both always true in AArch64 */
	}
	return (cond & 1u) ? !res : res;
}

static inline uint16_t
fp16_binop(unsigned op, uint16_t ha, uint16_t hb)
{
	switch (op) {
	case 0: return f32_to_fp16(f32_mul(fp16_to_f32(ha), fp16_to_f32(hb)));           /* FMUL */
	case 1: return f32_to_fp16(f32_div(fp16_to_f32(ha), fp16_to_f32(hb)));           /* FDIV */
	case 2: return f32_to_fp16(f32_add(fp16_to_f32(ha), fp16_to_f32(hb)));           /* FADD */
	case 3: return f32_to_fp16(f32_sub(fp16_to_f32(ha), fp16_to_f32(hb)));           /* FSUB */
	case 4: return fp16_minmax(ha, hb, false, false);                                /* FMAX */
	case 5: return fp16_minmax(ha, hb, true, false);                                 /* FMIN */
	case 6: return fp16_minmax(ha, hb, false, true);                                 /* FMAXNM */
	case 7: return fp16_minmax(ha, hb, true, true);                                  /* FMINNM */
	case 8: return f32_to_fp16(f32_mul(fp16_to_f32(ha), fp16_to_f32(hb)) ^ 0x80000000u); /* FNMUL */
	default: return A64EMU_FP16_QNAN;
	}
}

static inline bool
fp16_emulate_scalar_dp(arm_context_t *ctx, uint32_t instr)
{
	arm_saved_state_t *ss = &ctx->ss;
	uint64_t pc = get_saved_state_pc(ss);
	unsigned rd = instr & 31u;
	unsigned rn = (instr >> 5) & 31u;
	unsigned rm = (instr >> 16) & 31u;

	/* 3-source FP16: FMADD/FMSUB/FNMADD/FNMSUB (bits 31:22 == 0001_1111_11 -> 0x1fc00000) */
	if ((instr & 0xffc00000u) == 0x1fc00000u) {
		unsigned ra = (instr >> 10) & 31u;
		unsigned o1 = (instr >> 21) & 1u;
		unsigned o0 = (instr >> 15) & 1u;
		uint16_t a = fp16_reg_get(ctx, rn, 0);
		uint16_t b = fp16_reg_get(ctx, rm, 0);
		uint16_t c = fp16_reg_get(ctx, ra, 0);
		if (o1 ^ o0) {
			a ^= 0x8000u; /* FMSUB (0,1) and FNMADD (1,0) negate product */
		}
		if (o1) {
			c ^= 0x8000u; /* FNMADD (1,0) and FNMSUB (1,1) negate addend */
		}
		fp16_reg_set_scalar(ctx, rd, fp16_fma(a, b, c));
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	/* Int <-> FP16 conversions & FMOV GPR<->Hn: bits 30:21 = 00_11110_11_1, bits 15:10 = 000000 */
	if ((instr & 0x7fe0fc00u) == 0x1ee00000u) {
		bool sf = (instr >> 31) != 0;
		unsigned rmode = (instr >> 19) & 3u;
		unsigned opc = (instr >> 16) & 7u;
		unsigned bits = sf ? 64u : 32u;

		if (rmode == 0 && (opc == 2u || opc == 3u)) {
			uint64_t src = get_saved_state_reg(ss, rn);
			if (!sf) {
				src = (opc == 2u) ? (uint64_t)(int64_t)(int32_t)(uint32_t)src : (uint32_t)src;
			}
			fp16_reg_set_scalar(ctx, rd, fp16_from_int(src, opc == 2u));
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
		if (rmode == 0 && opc == 6u && rd < 31u) { /* FMOV Wd/Xd, Hn */
			set_saved_state_reg(ss, rd, (uint64_t)fp16_reg_get(ctx, rn, 0));
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
		if (rmode == 0 && opc == 7u) { /* FMOV Hd, Wn/Xn */
			uint64_t src = (rn == 31u) ? 0ULL : get_saved_state_reg(ss, rn);
			fp16_reg_set_scalar(ctx, rd, (uint16_t)src);
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
		if ((opc == 0u || opc == 1u) && rd < 31u) { /* FCVT*S / FCVT*U */
			static const unsigned rmode_map[4] = { 0u, 1u, 2u, 3u };
			uint64_t res = fp16_to_int(fp16_reg_get(ctx, rn, 0), opc == 0u, bits, rmode_map[rmode]);
			if (!sf) {
				res &= 0xffffffffULL;
			}
			set_saved_state_reg(ss, rd, res);
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
		if (rmode == 0 && opc == 4u && rd < 31u) { /* FCVTAS (rmode=0, opc=4) */
			uint64_t res = fp16_to_int(fp16_reg_get(ctx, rn, 0), true, bits, 4u);
			set_saved_state_reg(ss, rd, sf ? res : (res & 0xffffffffULL));
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
		if (rmode == 0 && opc == 5u && rd < 31u) { /* FCVTAU */
			uint64_t res = fp16_to_int(fp16_reg_get(ctx, rn, 0), false, bits, 4u);
			set_saved_state_reg(ss, rd, sf ? res : (res & 0xffffffffULL));
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
		return false;
	}

	/* All remaining scalar FP16 data-processing require bit 31 = 0, bit 29 = 0, bit 28:22 = 11110_11, bit 21 = 1 */
	if ((instr & 0xffe00000u) != 0x1ee00000u) {
		return false;
	}

	/* FMOV Hd, #imm8: 0x1ee01000..0x1eff1fff (bits 12:10=100, 9:5=00000) */
	if ((instr & 0xffe01fe0u) == 0x1ee01000u) {
		uint8_t imm8 = (uint8_t)((instr >> 13) & 0xffu);
		fp16_reg_set_scalar(ctx, rd, fp16_expand_imm8(imm8));
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	/* FCMP / FCMPE: bits 15:10 = 001000, bits 2:0 = 000, bit 3 = with_zero, bit 4 = E */
	if ((instr & 0xffe0fc07u) == 0x1ee02000u) {
		bool with_zero = (instr & 0x08u) != 0;
		uint16_t va = fp16_reg_get(ctx, rn, 0);
		uint16_t vb = with_zero ? 0u : fp16_reg_get(ctx, rm, 0);
		uint32_t nzcv = fp16_cmp_nzcv(va, vb);
		set_saved_state_cpsr(ss, (get_saved_state_cpsr(ss) & ~0xf0000000u) | nzcv);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	/* FCCMP / FCCMPE: bits 11:10 == 01 */
	if ((instr & 0xffe00c00u) == 0x1ee00400u) {
		unsigned cond = (instr >> 12) & 0xfu;
		uint32_t cpsr = get_saved_state_cpsr(ss);
		uint32_t nzcv;
		if (fp16_cond_holds(cpsr, cond)) {
			nzcv = fp16_cmp_nzcv(fp16_reg_get(ctx, rn, 0), fp16_reg_get(ctx, rm, 0));
		} else {
			nzcv = (instr & 0x0fu) << 28;
		}
		set_saved_state_cpsr(ss, (cpsr & ~0xf0000000u) | nzcv);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	/* FCSEL: bits 11:10 == 11 */
	if ((instr & 0xffe00c00u) == 0x1ee00c00u) {
		unsigned cond = (instr >> 12) & 0xfu;
		bool held = fp16_cond_holds(get_saved_state_cpsr(ss), cond);
		fp16_reg_set_scalar(ctx, rd, fp16_reg_get(ctx, held ? rn : rm, 0));
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	/* 2-source FP16: bits 11:10 == 10 */
	if ((instr & 0xffe00c00u) == 0x1ee00800u) {
		unsigned op = (instr >> 12) & 0xfu;
		if (op <= 8u) {
			fp16_reg_set_scalar(ctx, rd, fp16_binop(op, fp16_reg_get(ctx, rn, 0), fp16_reg_get(ctx, rm, 0)));
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
		return false;
	}

	/* 1-source FP16: bits 20:10 == xxxxxx_10000 -> (instr & 0xffe07c00) == 0x1ee04000 */
	if ((instr & 0xffe07c00u) == 0x1ee04000u) {
		unsigned opc = (instr >> 15) & 0x3fu;
		uint16_t a = fp16_reg_get(ctx, rn, 0);
		uint16_t out;
		switch (opc) {
		case 0: out = a; break;                                               /* FMOV Hd, Hn */
		case 1: out = a & 0x7fffu; break;                                     /* FABS */
		case 2: out = a ^ 0x8000u; break;                                     /* FNEG */
		case 3: out = f32_to_fp16(f32_sqrt(fp16_to_f32(a))); break;           /* FSQRT */
		case 8: out = fp16_rint(a, 0u); break;                                /* FRINTN */
		case 9: out = fp16_rint(a, 1u); break;                                /* FRINTP */
		case 10: out = fp16_rint(a, 2u); break;                               /* FRINTM */
		case 11: out = fp16_rint(a, 3u); break;                               /* FRINTZ */
		case 12: out = fp16_rint(a, 4u); break;                               /* FRINTA */
		case 14: out = fp16_rint(a, 0u); break;                               /* FRINTX */
		case 15: out = fp16_rint(a, 0u); break;                               /* FRINTI */
		default: return false; /* Leave FCVT (opc=4,5,7) alone */
		}
		fp16_reg_set_scalar(ctx, rd, out);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	return false;
}

static inline uint16_t
fp16_cmp_mask(uint16_t ha, uint16_t hb, unsigned cmp_kind)
{
	if (fp16_is_nan(ha) || fp16_is_nan(hb)) {
		return 0u;
	}
	if (fp16_is_zero(ha) && fp16_is_zero(hb)) {
		/* eq, ge, le are true; gt, lt are false */
		return (cmp_kind == 0u || cmp_kind == 1u || cmp_kind == 3u) ? 0xffffu : 0u;
	}
	int32_t ia = (ha & 0x8000u) ? -(int32_t)(ha & 0x7fffu) : (int32_t)(ha & 0x7fffu);
	int32_t ib = (hb & 0x8000u) ? -(int32_t)(hb & 0x7fffu) : (int32_t)(hb & 0x7fffu);
	bool res = false;
	switch (cmp_kind) {
	case 0: res = (ia == ib); break; /* EQ */
	case 1: res = (ia >= ib); break; /* GE */
	case 2: res = (ia > ib); break;  /* GT */
	case 3: res = (ia <= ib); break; /* LE */
	case 4: res = (ia < ib); break;  /* LT */
	}
	return res ? 0xffffu : 0u;
}

static inline uint16_t
fp16_approx_recip(uint16_t h)
{
	if (fp16_is_nan(h)) {
		return A64EMU_FP16_QNAN;
	}
	if (fp16_is_zero(h)) {
		return (h & 0x8000u) | 0x7c00u;
	}
	if ((h & 0x7fffu) == 0x7c00u) {
		return (h & 0x8000u);
	}
	return f32_to_fp16(f32_div(0x3f800000u, fp16_to_f32(h)));
}

static inline uint16_t
fp16_approx_rsqrt(uint16_t h)
{
	if (fp16_is_nan(h)) {
		return A64EMU_FP16_QNAN;
	}
	if (fp16_is_zero(h)) {
		return (h & 0x8000u) | 0x7c00u;
	}
	if (h & 0x8000u) {
		return A64EMU_FP16_QNAN;
	}
	if (h == 0x7c00u) {
		return 0u;
	}
	return f32_to_fp16(f32_div(0x3f800000u, f32_sqrt(fp16_to_f32(h))));
}

static inline bool
fp16_emulate_simd(arm_context_t *ctx, uint32_t instr)
{
	arm_saved_state_t *ss = &ctx->ss;
	uint64_t pc = get_saved_state_pc(ss);
	unsigned rd = instr & 31u;
	unsigned rn = (instr >> 5) & 31u;
	unsigned rm = (instr >> 16) & 31u;
	bool q = (instr >> 30) & 1u;
	unsigned count = q ? 8u : 4u;
	uint16_t a[8], b[8], d[8] = { 0 };

	/* Scalar pairwise FADDP / FMAXNMP / FMINNMP / FMAXP / FMINP (Hn, Vn.2H) */
	if ((instr & 0xdf3fec00u) == 0x5e30c800u) {
		unsigned u = (instr >> 29) & 1u;
		unsigned bit23 = (instr >> 23) & 1u;
		unsigned bit12 = (instr >> 12) & 1u;
		fp16_vec_get(ctx, rn, a);
		uint16_t out;
		if (bit12) {
			if (u || bit23) {
				return false;
			}
			out = fp16_binop(2u, a[0], a[1]); /* FADDP Hd, Vn.2H */
		} else if (!u) {
			out = fp16_minmax(a[0], a[1], bit23 != 0, true); /* FMAXNMP / FMINNMP */
		} else {
			out = fp16_minmax(a[0], a[1], bit23 != 0, false); /* FMAXP / FMINP */
		}
		fp16_reg_set_scalar(ctx, rd, out);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	/* AdvSIMD FMOV Vd.4H/8H, #imm8: bits 29=0, 28:19=01111_00000, 15:10=111111 */
	if ((instr & 0xbff8fc00u) == 0x0f00fc00u) {
		uint8_t imm8 = (uint8_t)((((instr >> 16) & 7u) << 5) | ((instr >> 5) & 0x1fu));
		uint16_t val = fp16_expand_imm8(imm8);
		for (unsigned i = 0; i < count; i++) {
			d[i] = val;
		}
		fp16_vec_set(ctx, rd, d, q);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	/* AdvSIMD Indexed Element FP16: scalar (0x5f000000) and vector (0x0f000000 / 0x2f.. / 0x4f.. / 0x6f..)
	 * Note size bits 23:22 == 00, bit 10 == 0, opcode[3:0] in {1(FMLA), 5(FMLS), 9(FMUL)} */
	if (((instr & 0x9fc00400u) == 0x0f000000u || (instr & 0xdfc00400u) == 0x5f000000u)) {
		bool is_scalar = (instr & 0x10000000u) != 0;
		bool u = (instr >> 29) & 1u;
		unsigned op = (instr >> 12) & 0xfu;
		unsigned H = (instr >> 11) & 1u;
		unsigned L = (instr >> 21) & 1u;
		unsigned M = (instr >> 20) & 1u;
		unsigned rm4 = (instr >> 16) & 0xfu;
		unsigned lane = (H << 2) | (L << 1) | M;

		if (op != 1u && op != 5u && op != 9u) {
			return false;
		}
		if (u && op != 9u) {
			return false; /* only FMULX has U=1, op=9 */
		}
		uint16_t elem = fp16_reg_get(ctx, rm4, lane);
		fp16_vec_get(ctx, rn, a);
		if (is_scalar) {
			fp16_vec_get(ctx, rd, d);
			uint16_t out;
			if (op == 9u) {
				out = fp16_binop(0u, a[0], elem);
			} else if (op == 1u) {
				out = fp16_fma(a[0], elem, d[0]);
			} else {
				out = fp16_fma(a[0] ^ 0x8000u, elem, d[0]);
			}
			fp16_reg_set_scalar(ctx, rd, out);
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
		fp16_vec_get(ctx, rd, d);
		for (unsigned i = 0; i < count; i++) {
			if (op == 9u) {
				d[i] = fp16_binop(0u, a[i], elem);
			} else if (op == 1u) {
				d[i] = fp16_fma(a[i], elem, d[i]);
			} else {
				d[i] = fp16_fma(a[i] ^ 0x8000u, elem, d[i]);
			}
		}
		fp16_vec_set(ctx, rd, d, q);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	/* AdvSIMD across-lanes FMAXNMV / FMINNMV / FMAXV / FMINV (Hd, Vn.4H/8H) */
	if ((instr & 0xbf7ffc00u) == 0x0e30c800u || (instr & 0xbf7ffc00u) == 0x0e30f800u) {
		bool is_min = (instr & 0x00800000u) != 0;
		bool is_nm = ((instr >> 12) & 0xfu) == 0xcu;
		fp16_vec_get(ctx, rn, a);
		uint16_t acc = a[0];
		for (unsigned i = 1; i < count; i++) {
			acc = fp16_minmax(acc, a[i], is_min, is_nm);
		}
		fp16_reg_set_scalar(ctx, rd, acc);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	/* AdvSIMD 2-reg misc FP16: vector (0x0e780800) and scalar (0x5e780800).
	 * bit 16 is s0, bits 15:12 are the 4-bit op; scalar AdvSIMD always has Q=1 (bit 30=1). */
	if ((instr & 0x9f7e0c00u) == 0x0e780800u || (instr & 0xdf7e0c00u) == 0x5e780800u) {
		bool is_scalar = (instr & 0x10000000u) != 0;
		unsigned u = (instr >> 29) & 1u;
		unsigned a_bit = (instr >> 23) & 1u;
		unsigned s0 = (instr >> 16) & 1u;
		unsigned op = (instr >> 12) & 0x0fu;
		unsigned n = is_scalar ? 1u : count;

		fp16_vec_get(ctx, rn, a);
		for (unsigned i = 0; i < n; i++) {
			if (!is_scalar && !u && a_bit && !s0 && op == 0xfu) {          /* FABS */
				d[i] = a[i] & 0x7fffu;
			} else if (!is_scalar && u && a_bit && !s0 && op == 0xfu) {    /* FNEG */
				d[i] = a[i] ^ 0x8000u;
			} else if (!is_scalar && u && a_bit && s0 && op == 0xfu) {     /* FSQRT */
				d[i] = f32_to_fp16(f32_sqrt(fp16_to_f32(a[i])));
			} else if (a_bit && !s0 && op == 0xcu) {                       /* FCMGT #0 (u=0) / FCMGE #0 (u=1) */
				d[i] = fp16_cmp_mask(a[i], 0u, u ? 1u : 2u);
			} else if (a_bit && !s0 && op == 0xdu) {                       /* FCMEQ #0 (u=0) / FCMLE #0 (u=1) */
				d[i] = fp16_cmp_mask(a[i], 0u, u ? 3u : 0u);
			} else if (!u && a_bit && !s0 && op == 0xeu) {                 /* FCMLT #0 */
				d[i] = fp16_cmp_mask(a[i], 0u, 4u);
			} else if (a_bit && s0 && op == 0xbu) {                        /* FCVTZS (u=0) / FCVTZU (u=1) */
				d[i] = (uint16_t)fp16_to_int(a[i], !u, 16u, 3u);
			} else if (!a_bit && s0 && op == 0xdu) {                       /* SCVTF (u=0) / UCVTF (u=1) */
				uint64_t iv = u ? (uint64_t)a[i] : (uint64_t)(int64_t)(int16_t)a[i];
				d[i] = fp16_from_int(iv, !u);
			} else if (!u && a_bit && s0 && op == 0xdu) {                  /* FRECPE */
				d[i] = fp16_approx_recip(a[i]);
			} else if (u && a_bit && s0 && op == 0xdu) {                   /* FRSQRTE */
				d[i] = fp16_approx_rsqrt(a[i]);
			} else if (!is_scalar && !a_bit && s0 && op == 0x8u) {         /* FRINTN (u=0) / FRINTA (u=1) */
				d[i] = fp16_rint(a[i], u ? 4u : 0u);
			} else if (!is_scalar && !u && a_bit && s0 && op == 0x8u) {    /* FRINTP */
				d[i] = fp16_rint(a[i], 1u);
			} else if (!is_scalar && !u && !a_bit && s0 && op == 0x9u) {   /* FRINTM */
				d[i] = fp16_rint(a[i], 2u);
			} else if (!is_scalar && u && !a_bit && s0 && op == 0x9u) {    /* FRINTX */
				d[i] = fp16_rint(a[i], 0u);
			} else if (!is_scalar && a_bit && s0 && op == 0x9u) {          /* FRINTZ (u=0) / FRINTI (u=1) */
				d[i] = fp16_rint(a[i], u ? 0u : 3u);
			} else {
				return false;
			}
		}
		if (is_scalar) {
			fp16_reg_set_scalar(ctx, rd, d[0]);
		} else {
			fp16_vec_set(ctx, rd, d, q);
		}
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	/* AdvSIMD 3-same FP16: (instr & 0x9f200400) == 0x0e400400 (note bit21=0, bit22=1, bit10=1) */
	if ((instr & 0x9f600400u) == 0x0e400400u) {
		unsigned u = (instr >> 29) & 1u;
		unsigned a_bit = (instr >> 23) & 1u;
		unsigned op = (instr >> 11) & 0x1fu;
		fp16_vec_get(ctx, rn, a);
		fp16_vec_get(ctx, rm, b);
		fp16_vec_get(ctx, rd, d);

		for (unsigned i = 0; i < count; i++) {
			if (!u && op == 0u) {
				d[i] = fp16_minmax(a[i], b[i], a_bit != 0, true);         /* FMAXNM / FMINNM */
			} else if (!u && op == 2u) {
				d[i] = fp16_binop(a_bit ? 3u : 2u, a[i], b[i]);           /* FADD / FSUB */
			} else if (!u && op == 1u) {
				d[i] = fp16_fma(a_bit ? (a[i] ^ 0x8000u) : a[i], b[i], d[i]); /* FMLA / FMLS */
			} else if (!u && op == 4u && !a_bit) {
				d[i] = fp16_cmp_mask(a[i], b[i], 0u);                     /* FCMEQ */
			} else if (u && op == 4u) {
				d[i] = fp16_cmp_mask(a[i], b[i], a_bit ? 2u : 1u);        /* FCMGT / FCMGE */
			} else if (!u && op == 6u) {
				d[i] = fp16_minmax(a[i], b[i], a_bit != 0, false);        /* FMAX / FMIN */
			} else if (!u && op == 7u) {
				d[i] = a_bit ? fp16_binop(0u, fp16_fma(a[i] ^ 0x8000u, b[i], 0x4200u), 0x3800u)
				             : fp16_fma(a[i] ^ 0x8000u, b[i], 0x4000u);   /* FRSQRTS / FRECPS */
			} else if ((op == 3u) && (!a_bit)) {
				d[i] = fp16_binop(0u, a[i], b[i]);                        /* FMUL / FMULX */
			} else if (u && !a_bit && op == 7u) {
				d[i] = fp16_binop(1u, a[i], b[i]);                        /* FDIV */
			} else if (u && a_bit && op == 2u) {
				uint16_t diff = fp16_binop(3u, a[i], b[i]);
				d[i] = diff & 0x7fffu;                                    /* FABD */
			} else if (u && (op == 0u || op == 2u || op == 6u)) {
				/* Pairwise FADDP / FMAXP / FMINP / FMAXNMP / FMINNMP */
				unsigned p = (i < (count / 2u)) ? (i * 2u) : ((i - count / 2u) * 2u);
				const uint16_t *src = (i < (count / 2u)) ? a : b;
				if (op == 2u && !a_bit) {
					d[i] = fp16_binop(2u, src[p], src[p + 1u]);
				} else if (op == 0u || op == 6u) {
					d[i] = fp16_minmax(src[p], src[p + 1u], a_bit != 0, op == 0u);
				} else {
					return false;
				}
			} else {
				return false;
			}
		}
		fp16_vec_set(ctx, rd, d, q);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	return false;
}

#endif /* _ARM64_A64EMU_FP16_H_ */
