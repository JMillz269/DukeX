/*
 * x87 "hard FPU" support for the AArch64 TCG backend: out-of-line pieces.
 *
 * The x86-64 backend converts between the guest's 80-bit registers and host
 * doubles with the host's own x87 unit (fld/fstp m80).  AArch64 has no
 * 80-bit format, so the backend converts inline for the common cases and
 * calls these functions for the rest (zero/denormal/unnormal mantissas,
 * values outside the double range, infinities, NaNs).  sin/cos, which
 * AArch64 also lacks, go through the same path.
 *
 * Generated code calls xemu_tcg_aa64_fpcall with:
 *   x16 = C function, x17 = pointer argument, d31 = double argument.
 * It calls fn(x17, d31) with x0 = x17 and d0 = d31, returns the function's
 * double result in d31, and preserves every register except x16, x17, x30
 * (all TCG scratch registers), v31 (TCG vector scratch) and the flags.
 */

#ifndef TCG_AARCH64_FP_CONV_H
#define TCG_AARCH64_FP_CONV_H

#include <stdint.h>
#include <string.h>

/* floatx80 (mantissa, sign+exponent) to IEEE double bits, round to even. */
static inline uint64_t aa64_x80_to_f64_bits(uint64_t mant, uint16_t se)
{
    uint64_t sign = (uint64_t)(se >> 15) << 63;
    int exp = se & 0x7fff;
    int e, sh, s;
    uint64_t m, rem, half;

    /*
     * Unnormals, pseudo-infinities and pseudo-NaNs (integer bit clear with a
     * non-zero exponent) are invalid operands on x87: the real FPU produces
     * the default NaN, as softfloat does.
     */
    if (exp != 0 && !(mant >> 63)) {
        return 0xfff8000000000000ULL;
    }
    if (exp == 0x7fff) {
        uint64_t frac = mant << 1;

        if (frac == 0) {
            return sign | 0x7ff0000000000000ULL;
        }
        return sign | 0x7ff8000000000000ULL | (frac >> 12);
    }
    if (mant == 0) {
        return sign;
    }
    /* Denormals and pseudo-denormals use exponent 1 with integer bit 0. */
    e = (exp ? exp : 1) - 16383;
    sh = __builtin_clzll(mant);
    mant <<= sh;
    e -= sh;
    if (e > 1023) {
        return sign | 0x7ff0000000000000ULL;
    }
    if (e >= -1022) {
        m = mant >> 11;
        rem = mant & 0x7ff;
        if (rem > 0x400 || (rem == 0x400 && (m & 1))) {
            m++;
            if (m >> 53) {
                m >>= 1;
                e++;
                if (e > 1023) {
                    return sign | 0x7ff0000000000000ULL;
                }
            }
        }
        return sign | ((uint64_t)(e + 1023) << 52) | (m & ((1ULL << 52) - 1));
    }
    /* Subnormal double: units of 2^-1074. */
    s = -1011 - e;
    if (s > 64) {
        return sign;
    }
    if (s == 64) {
        m = 0;
        rem = mant;
        half = 1ULL << 63;
    } else {
        m = mant >> s;
        rem = mant & ((1ULL << s) - 1);
        half = 1ULL << (s - 1);
    }
    if (rem > half || (rem == half && (m & 1))) {
        m++;
    }
    return sign | m;
}

/* IEEE double bits to floatx80 (always exact). */
static inline void aa64_f64_bits_to_x80(uint64_t bits, uint64_t *mant,
                                        uint16_t *se)
{
    uint16_t sign = (uint16_t)((bits >> 63) << 15);
    int e11 = (bits >> 52) & 0x7ff;
    uint64_t frac = bits & ((1ULL << 52) - 1);

    if (e11 == 0x7ff) {
        *se = sign | 0x7fff;
        *mant = (1ULL << 63) | (frac << 11);
    } else if (e11 == 0) {
        if (frac == 0) {
            *se = sign;
            *mant = 0;
        } else {
            int sh = __builtin_clzll(frac);

            *mant = frac << sh;
            *se = sign | (uint16_t)(15372 - sh);
        }
    } else {
        *se = sign | (uint16_t)(e11 + 15360);
        *mant = (1ULL << 63) | (frac << 11);
    }
}

#if defined(__aarch64__)
#include <math.h>

/* Called through xemu_tcg_aa64_fpcall: (x0 = pointer, d0 = value). */
static double aa64_ld80f_slow(const void *p, double unused)
{
    uint64_t mant, bits;
    uint16_t se;
    double d;

    memcpy(&mant, p, 8);
    memcpy(&se, (const char *)p + 8, 2);
    bits = aa64_x80_to_f64_bits(mant, se);
    memcpy(&d, &bits, 8);
    return d;
}

static double aa64_st80f_slow(void *p, double v)
{
    uint64_t bits, mant;
    uint16_t se;

    memcpy(&bits, &v, 8);
    aa64_f64_bits_to_x80(bits, &mant, &se);
    memcpy(p, &mant, 8);
    memcpy((char *)p + 8, &se, 2);
    return v;
}

static double aa64_sin_slow(void *p, double v)
{
    return sin(v);
}

static double aa64_cos_slow(void *p, double v)
{
    return cos(v);
}

#ifdef __APPLE__
#define AA64_FPCALL_SYM "_xemu_tcg_aa64_fpcall"
#define AA64_FPCALL_VIS ".private_extern _xemu_tcg_aa64_fpcall\n"
#else
#define AA64_FPCALL_SYM "xemu_tcg_aa64_fpcall"
#define AA64_FPCALL_VIS ".hidden xemu_tcg_aa64_fpcall\n" \
                        ".type xemu_tcg_aa64_fpcall, %function\n"
#endif

void xemu_tcg_aa64_fpcall(void);

/*
 * Saves x0-x15 and q0-q30 (TCG may hold live values in any of them, and
 * C code only preserves the low halves of v8-v15), plus x29/x30.
 */
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl " AA64_FPCALL_SYM "\n"
    AA64_FPCALL_VIS
    AA64_FPCALL_SYM ":\n"
    "stp x29, x30, [sp, #-16]!\n"
    "mov x29, sp\n"
    "sub sp, sp, #640\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x9, [sp, #64]\n"
    "stp x10, x11, [sp, #80]\n"
    "stp x12, x13, [sp, #96]\n"
    "stp x14, x15, [sp, #112]\n"
    "stp q0, q1, [sp, #128]\n"
    "stp q2, q3, [sp, #160]\n"
    "stp q4, q5, [sp, #192]\n"
    "stp q6, q7, [sp, #224]\n"
    "stp q8, q9, [sp, #256]\n"
    "stp q10, q11, [sp, #288]\n"
    "stp q12, q13, [sp, #320]\n"
    "stp q14, q15, [sp, #352]\n"
    "stp q16, q17, [sp, #384]\n"
    "stp q18, q19, [sp, #416]\n"
    "stp q20, q21, [sp, #448]\n"
    "stp q22, q23, [sp, #480]\n"
    "stp q24, q25, [sp, #512]\n"
    "stp q26, q27, [sp, #544]\n"
    "stp q28, q29, [sp, #576]\n"
    "str q30, [sp, #608]\n"
    "mov x0, x17\n"
    "fmov d0, d31\n"
    "blr x16\n"
    "fmov d31, d0\n"
    "ldp x0, x1, [sp, #0]\n"
    "ldp x2, x3, [sp, #16]\n"
    "ldp x4, x5, [sp, #32]\n"
    "ldp x6, x7, [sp, #48]\n"
    "ldp x8, x9, [sp, #64]\n"
    "ldp x10, x11, [sp, #80]\n"
    "ldp x12, x13, [sp, #96]\n"
    "ldp x14, x15, [sp, #112]\n"
    "ldp q0, q1, [sp, #128]\n"
    "ldp q2, q3, [sp, #160]\n"
    "ldp q4, q5, [sp, #192]\n"
    "ldp q6, q7, [sp, #224]\n"
    "ldp q8, q9, [sp, #256]\n"
    "ldp q10, q11, [sp, #288]\n"
    "ldp q12, q13, [sp, #320]\n"
    "ldp q14, q15, [sp, #352]\n"
    "ldp q16, q17, [sp, #384]\n"
    "ldp q18, q19, [sp, #416]\n"
    "ldp q20, q21, [sp, #448]\n"
    "ldp q22, q23, [sp, #480]\n"
    "ldp q24, q25, [sp, #512]\n"
    "ldp q26, q27, [sp, #544]\n"
    "ldp q28, q29, [sp, #576]\n"
    "ldr q30, [sp, #608]\n"
    "add sp, sp, #640\n"
    "ldp x29, x30, [sp], #16\n"
    "ret\n"
);
#endif /* __aarch64__ */

#endif
