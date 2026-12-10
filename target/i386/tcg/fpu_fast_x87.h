/*
 * Fast x87 arithmetic on the host's double-precision unit.
 *
 * The x87 helpers normally compute every operation in software at 80-bit
 * precision.  Most game code runs the FPU with the precision control set
 * to 24 or 53 bits and round-to-nearest, and works on values that fit in a
 * host double.  For those cases the host can compute the same result in a
 * few instructions:
 *
 *  - PC=53: the x87 rounds the exact result once to 53 bits.  A host double
 *    operation does the same, as long as the result is a normal double
 *    (the x87 has a wider exponent range, so anything near the edges of the
 *    double range goes to softfloat).
 *  - PC=24: when both inputs have at most 24 significant bits, computing in
 *    double and then rounding to float gives the correctly rounded 24-bit
 *    result for + - * / (double has more than 2*24+2 bits, so the double
 *    rounding is innocuous).  The result must be a normal float.
 *  - PC=64: only results that are exact in double are taken.
 *
 * Exactness is checked with error-free transformations (TwoSum, FMA), which
 * also gives the precision (inexact) exception flag exactly.  Every other
 * exception (invalid, denormal, divide by zero, overflow, underflow) can only
 * happen on inputs or results this path refuses, so those always go to
 * softfloat.  The results and the status word match softfloat bit for bit.
 */
#ifndef FPU_FAST_X87_H
#define FPU_FAST_X87_H

#include <math.h>
#include <float.h>
#include <string.h>

/* Operands and results stay within 2^-900 .. 2^900 so no step underflows. */
#define FX87_RANGE 900

typedef enum {
    FX87_ADD,
    FX87_SUB,
    FX87_MUL,
    FX87_DIV,
} FX87Op;

static inline double fx87_bits_to_double(uint64_t b)
{
    double d;
    memcpy(&d, &b, sizeof(d));
    return d;
}

static inline uint64_t fx87_double_to_bits(double d)
{
    uint64_t b;
    memcpy(&b, &d, sizeof(b));
    return b;
}

/* Exact floatx80 -> double for zeros and normals of at most 53 bits. */
static inline QEMU_ALWAYS_INLINE bool fx87_to_double(floatx80 a, double *out)
{
    uint64_t m = a.low;
    unsigned e = a.high & 0x7fff;
    uint64_t sign = (uint64_t)(a.high & 0x8000) << 48;
    int ue;

    if (e == 0) {
        if (m != 0) {
            return false;
        }
        *out = fx87_bits_to_double(sign);
        return true;
    }
    if (!(m >> 63) || (m & 0x7ff)) {
        return false;
    }
    ue = (int)e - 16383;
    if (ue < -FX87_RANGE || ue > FX87_RANGE) {
        return false;
    }
    *out = fx87_bits_to_double(sign | ((uint64_t)(ue + 1023) << 52) |
                               ((m << 1) >> 12));
    return true;
}

/* double (zero or normal) -> floatx80, always exact. */
static inline floatx80 fx87_from_double(double d)
{
    uint64_t b = fx87_double_to_bits(d);
    uint16_t sign = (b >> 48) & 0x8000;
    unsigned ed = (b >> 52) & 0x7ff;

    if (ed == 0) {
        return make_floatx80(sign, 0);
    }
    return make_floatx80(sign | (ed - 1023 + 16383),
                         (1ULL << 63) | ((b & 0xfffffffffffffULL) << 11));
}

/* Zero (callers rule out underflow to zero) or a normal within the range. */
static inline bool fx87_range_ok(double r)
{
    unsigned ed = (fx87_double_to_bits(r) >> 52) & 0x7ff;

    if (r == 0) {
        return true;
    }
    return ed >= 1023 - FX87_RANGE && ed <= 1023 + FX87_RANGE;
}

/*
 * a op b under the control word fpuc.  On success stores the result and
 * whether it was rounded (precision exception) and returns true.
 */
static inline QEMU_ALWAYS_INLINE bool fx87_arith(FX87Op op, floatx80 a, floatx80 b,
                              uint16_t fpuc, floatx80 *res, bool *inexact)
{
#ifdef __clang__
#pragma clang fp contract(off)
#endif
    unsigned pc = (fpuc >> 8) & 3;
    double x, y, r, err;
    bool inex;

    if ((fpuc & 0xc00) != 0 || pc == 1) {
        return false;
    }
    if (!fx87_to_double(a, &x) || !fx87_to_double(b, &y)) {
        return false;
    }
    if (pc == 0 && ((a.low | b.low) & 0xffffffffffULL)) {
        return false;
    }

    switch (op) {
    case FX87_ADD:
    case FX87_SUB: {
        double bb, yy = op == FX87_SUB ? -y : y;
        r = x + yy;
        bb = r - x;
        err = (x - (r - bb)) + (yy - bb);
        break;
    }
    case FX87_MUL:
        r = x * y;
        if (!fx87_range_ok(r) || (r == 0 && x != 0 && y != 0)) {
            return false;
        }
        err = fma(x, y, -r);
        break;
    case FX87_DIV:
        if (y == 0) {
            return false;
        }
        r = x / y;
        if (!fx87_range_ok(r) || (r == 0 && x != 0)) {
            return false;
        }
        err = fma(-r, y, x);
        break;
    default:
        return false;
    }
    if (!fx87_range_ok(r)) {
        return false;
    }
    inex = err != 0;

    if (pc == 0) {
        float f;

        if (r != 0 && !(fabs(r) >= FLT_MIN)) {
            return false;
        }
        f = (float)r;
        if (isinf(f)) {
            return false;
        }
        if ((double)f != r) {
            inex = true;
        }
        r = f;
    } else if (pc == 3 && inex) {
        return false;
    }

    *res = fx87_from_double(r);
    *inexact = inex;
    return true;
}

/* Zero or normal (explicit integer bit), not inf/NaN/denormal/unnormal. */
static inline bool fx87_is_plain(floatx80 a)
{
    unsigned e = a.high & 0x7fff;

    if (e == 0x7fff) {
        return false;
    }
    if (e == 0) {
        return a.low == 0;
    }
    return a.low >> 63;
}

/* Ordered comparison of plain values: -1, 0, 1 like FloatRelation. */
static inline QEMU_ALWAYS_INLINE bool fx87_compare(floatx80 a, floatx80 b, int *rel)
{
    bool na, nb, za, zb;
    unsigned ea, eb;
    int mag;

    if (!fx87_is_plain(a) || !fx87_is_plain(b)) {
        return false;
    }
    ea = a.high & 0x7fff;
    eb = b.high & 0x7fff;
    za = ea == 0;
    zb = eb == 0;
    if (za && zb) {
        *rel = 0;
        return true;
    }
    na = a.high & 0x8000;
    nb = b.high & 0x8000;
    if (na != nb) {
        *rel = na ? -1 : 1;
        return true;
    }
    if (ea != eb) {
        mag = ea < eb ? -1 : 1;
    } else if (a.low != b.low) {
        mag = a.low < b.low ? -1 : 1;
    } else {
        mag = 0;
    }
    *rel = na ? -mag : mag;
    return true;
}

static inline bool fx87_load_f32(uint32_t v, floatx80 *out)
{
    uint16_t sign = (v >> 16) & 0x8000;
    unsigned e = (v >> 23) & 0xff;
    uint32_t frac = v & 0x7fffff;

    if (e == 0) {
        if (frac) {
            return false;
        }
        *out = make_floatx80(sign, 0);
        return true;
    }
    if (e == 0xff) {
        return false;
    }
    *out = make_floatx80(sign | (e - 127 + 16383),
                         (1ULL << 63) | ((uint64_t)frac << 40));
    return true;
}

static inline bool fx87_load_f64(uint64_t v, floatx80 *out)
{
    uint16_t sign = (v >> 48) & 0x8000;
    unsigned e = (v >> 52) & 0x7ff;
    uint64_t frac = v & 0xfffffffffffffULL;

    if (e == 0) {
        if (frac) {
            return false;
        }
        *out = make_floatx80(sign, 0);
        return true;
    }
    if (e == 0x7ff) {
        return false;
    }
    *out = make_floatx80(sign | (e - 1023 + 16383),
                         (1ULL << 63) | (frac << 11));
    return true;
}

/* Store rounding uses the rounding control only, not the precision. */
static inline bool fx87_store_f32(floatx80 a, uint16_t fpuc, uint32_t *out,
                                  bool *inexact)
{
    double d;
    float f;

    if ((fpuc & 0xc00) != 0 || !fx87_to_double(a, &d)) {
        return false;
    }
    if (d != 0 && !(fabs(d) >= FLT_MIN)) {
        return false;
    }
    f = (float)d;
    if (isinf(f)) {
        return false;
    }
    *inexact = (double)f != d;
    memcpy(out, &f, sizeof(*out));
    return true;
}

static inline bool fx87_store_f64(floatx80 a, uint64_t *out)
{
    double d;

    if (!fx87_to_double(a, &d)) {
        return false;
    }
    *out = fx87_double_to_bits(d);
    return true;
}

#endif
