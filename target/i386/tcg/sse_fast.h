/*
 * DukeX (iOS): fast SSE/SSE2 add, sub, mul, div and sqrt on the host FPU.
 *
 * The SSE helpers call softfloat for every element. QEMU's own hardfloat
 * shortcut only runs once the guest's "inexact" flag is already set, and
 * games that clear MXCSR see most of their math go the slow way (Morrowind:
 * float32_mul/add and soft_f32_mul are ~3-4% of the vCPU thread).
 *
 * This path needs no flag to be set. It takes plain values only: inputs
 * that are zero or normal, round-to-nearest in MXCSR and on the host (the
 * JIT's hard FPU changes the host rounding mode to follow the x87 control
 * word), and results that are normal or an exact zero, so no exception but
 * "inexact" can happen. Inexactness is decided exactly:
 *
 *  - float32: computed in double, then rounded to float. Double has more
 *    than 2*24+2 bits, so this gives the correctly rounded float result
 *    for + - * / and sqrt. Products of two floats are exact in double; sums
 *    get their error from TwoSum; a quotient q is exact when q*b == a, a
 *    square root r when r*r == a (those products are exact in double).
 *  - float64: host double operations, with FMA or TwoSum for the error,
 *    within 2^-969 .. so no error term underflows.
 *
 * Results and flags match softfloat bit for bit (checked on Linux against
 * fpu/softfloat.c on random and edge inputs). Everything else, including
 * NaNs, infinities, denormals, overflow, underflow and division by zero,
 * goes to softfloat. XEMU_IOS_FAST_SSE=0 turns it off.
 */
#ifndef SSE_FAST_H
#define SSE_FAST_H

#include <math.h>
#include <float.h>
#include <string.h>
#if !defined(__aarch64__)
#include <fenv.h>
#endif

#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif

/* -1 until read; bit 0: fast path on; bit 1: statistics (profiler on) */
static int sse_fast_mode = -1;

static struct {
    uint64_t fast, slow, round_other, ops;
    int64_t last_log_us;
} sse_fast_stats;

static void sse_fast_init(void)
{
    const char *v = getenv("XEMU_IOS_FAST_SSE");
    const char *p = getenv("XEMU_IOS_TCG_PROFILE");

    sse_fast_mode = (!(v && v[0] == '0') ? 1 : 0) |
                    (p && p[0] == '1' ? 2 : 0);
    fprintf(stderr, "xemu_ios: sse: fast path %s, stats %s\n",
            sse_fast_mode & 1 ? "on" : "off",
            sse_fast_mode & 2 ? "on" : "off");
}

static void sse_fast_log(void)
{
    int64_t now = g_get_monotonic_time();

    if (now - sse_fast_stats.last_log_us < 5 * G_USEC_PER_SEC) {
        return;
    }
    if (sse_fast_stats.last_log_us) {
        fprintf(stderr,
                "xemu_ios: sse: arith fast=%" PRIu64 " slow=%" PRIu64
                " round_other=%" PRIu64 "\n",
                sse_fast_stats.fast, sse_fast_stats.slow,
                sse_fast_stats.round_other);
    }
    sse_fast_stats.fast = sse_fast_stats.slow = 0;
    sse_fast_stats.round_other = 0;
    sse_fast_stats.last_log_us = now;
}

static inline void sse_fast_count(bool fast)
{
    if (likely(!(sse_fast_mode & 2))) {
        return;
    }
    if (fast) {
        sse_fast_stats.fast++;
    } else {
        sse_fast_stats.slow++;
    }
    if (unlikely((++sse_fast_stats.ops & 0xfffff) == 0)) {
        sse_fast_log();
    }
}

/* Round-to-nearest in MXCSR and on the host */
static inline QEMU_ALWAYS_INLINE bool sse_fast_ok(const float_status *s)
{
    if (unlikely(sse_fast_mode < 0)) {
        sse_fast_init();
    }
    if (!(sse_fast_mode & 1)) {
        return false;
    }
    if (s->float_rounding_mode != float_round_nearest_even) {
        if (sse_fast_mode & 2) {
            sse_fast_stats.round_other++;
        }
        return false;
    }
#if defined(__aarch64__)
    uint64_t fpcr;

    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    /* RMode (23:22) must be nearest; FZ (24) would flush error terms */
    if (fpcr & (7u << 22)) {
        return false;
    }
#else
    if (fegetround() != FE_TONEAREST) {
        return false;
    }
#endif
    return true;
}

static inline float sse_f32_host(float32 a)
{
    float f;
    uint32_t b = float32_val(a);
    memcpy(&f, &b, sizeof(f));
    return f;
}

static inline float32 sse_f32_guest(float f)
{
    uint32_t b;
    memcpy(&b, &f, sizeof(b));
    return make_float32(b);
}

static inline double sse_f64_host(float64 a)
{
    double d;
    uint64_t b = float64_val(a);
    memcpy(&d, &b, sizeof(d));
    return d;
}

static inline float64 sse_f64_guest(double d)
{
    uint64_t b;
    memcpy(&b, &d, sizeof(b));
    return make_float64(b);
}

/* Zero or normal */
static inline bool sse_f32_plain(float32 a)
{
    uint32_t e = (float32_val(a) >> 23) & 0xff;
    return e != 0xff && (e != 0 || !(float32_val(a) & 0x7fffff));
}

static inline bool sse_f64_plain(float64 a)
{
    uint64_t e = (float64_val(a) >> 52) & 0x7ff;
    return e != 0x7ff && (e != 0 || !(float64_val(a) & 0xfffffffffffffull));
}

/* float32 results: normal, or zero from an exact zero */
static inline bool sse_f32_result(double d, float r)
{
    if (d == 0) {
        return true;
    }
    /* Strictly above the smallest normal: no tininess before rounding */
    return fabs(d) > FLT_MIN && fabsf(r) <= FLT_MAX;
}

#define SSE_F64_MIN 0x1p-969

/* Normal and away from the limits, or a zero that @zero_ok says is exact */
static inline bool sse_f64_result(double r, bool zero_ok)
{
    if (r == 0) {
        return zero_ok;
    }
    return fabs(r) >= SSE_F64_MIN && fabs(r) <= DBL_MAX;
}

/* error-free sum: a + b == s + err exactly */
static inline double sse_two_sum_err(double a, double b, double s)
{
    double bb = s - a;
    return (a - (s - bb)) + (b - bb);
}

static inline QEMU_ALWAYS_INLINE bool sse_f32_try(int op, float32 a, float32 b,
                                                  float32 *res,
                                                  float_status *s)
{
    if (!sse_fast_ok(s) || !sse_f32_plain(a) || !sse_f32_plain(b)) {
        return false;
    }
    double x = sse_f32_host(a), y = sse_f32_host(b), d;
    bool exact;
    float r;

    switch (op) {
    case 0: /* add */
    case 1: /* sub */
        if (op == 1) {
            y = -y;
        }
        d = x + y;
        r = (float)d;
        exact = sse_two_sum_err(x, y, d) == 0 && (double)r == d;
        break;
    case 2: /* mul */
        d = x * y; /* exact: 24 x 24 bits */
        r = (float)d;
        exact = (double)r == d;
        break;
    default: /* div */
        if (y == 0) {
            return false;
        }
        d = x / y;
        r = (float)d;
        exact = (double)r * y == x;
        break;
    }
    if (!sse_f32_result(d, r)) {
        return false;
    }
    /* x - x and x + -x are +0 in round-to-nearest; double agrees */
    if (!exact) {
        s->float_exception_flags |= float_flag_inexact;
    }
    *res = sse_f32_guest(r);
    return true;
}

static inline QEMU_ALWAYS_INLINE bool sse_f64_try(int op, float64 a, float64 b,
                                                  float64 *res,
                                                  float_status *s)
{
    if (!sse_fast_ok(s) || !sse_f64_plain(a) || !sse_f64_plain(b)) {
        return false;
    }
    double x = sse_f64_host(a), y = sse_f64_host(b), r;
    bool exact, zero_ok;

    /* Operands far from the exponent limits keep every error term exact */
    if ((x != 0 && fabs(x) < SSE_F64_MIN) || (y != 0 && fabs(y) < SSE_F64_MIN)) {
        return false;
    }
    switch (op) {
    case 0:
    case 1:
        if (op == 1) {
            y = -y;
        }
        r = x + y;
        exact = sse_two_sum_err(x, y, r) == 0;
        zero_ok = true; /* operands this large cancel exactly or not at all */
        break;
    case 2:
        r = x * y;
        exact = fma(x, y, -r) == 0;
        zero_ok = x == 0 || y == 0; /* not an underflow */
        break;
    default:
        if (y == 0) {
            return false;
        }
        r = x / y;
        exact = fma(-r, y, x) == 0;
        zero_ok = x == 0;
        break;
    }
    if (!sse_f64_result(r, zero_ok)) {
        return false;
    }
    if (!exact) {
        s->float_exception_flags |= float_flag_inexact;
    }
    *res = sse_f64_guest(r);
    return true;
}

static inline QEMU_ALWAYS_INLINE bool sse_f32_try_sqrt(float32 a, float32 *res,
                                                       float_status *s)
{
    if (!sse_fast_ok(s) || !sse_f32_plain(a) || (float32_val(a) >> 31)) {
        return false; /* negative (also -0, which softfloat keeps) */
    }
    double x = sse_f32_host(a);
    double d = sqrt(x);
    float r = (float)d;

    if (!sse_f32_result(d, r)) {
        return false;
    }
    if ((double)r * (double)r != x) {
        s->float_exception_flags |= float_flag_inexact;
    }
    *res = sse_f32_guest(r);
    return true;
}

static inline QEMU_ALWAYS_INLINE bool sse_f64_try_sqrt(float64 a, float64 *res,
                                                       float_status *s)
{
    if (!sse_fast_ok(s) || !sse_f64_plain(a) || (float64_val(a) >> 63)) {
        return false;
    }
    double x = sse_f64_host(a);

    if (x != 0 && x < SSE_F64_MIN) {
        return false;
    }
    double r = sqrt(x);

    if (!sse_f64_result(r, x == 0)) {
        return false;
    }
    if (fma(r, r, -x) != 0) {
        s->float_exception_flags |= float_flag_inexact;
    }
    *res = sse_f64_guest(r);
    return true;
}

#define SSE_FAST_OP(name, op, size, fallback)                               \
static inline float##size sse_fast_##name##size(float##size a,              \
                                                float##size b,              \
                                                float_status *s)            \
{                                                                           \
    float##size r;                                                          \
    if (sse_f##size##_try(op, a, b, &r, s)) {                               \
        sse_fast_count(true);                                               \
        return r;                                                           \
    }                                                                       \
    sse_fast_count(false);                                                  \
    return fallback(a, b, s);                                               \
}

SSE_FAST_OP(add, 0, 32, float32_add)
SSE_FAST_OP(sub, 1, 32, float32_sub)
SSE_FAST_OP(mul, 2, 32, float32_mul)
SSE_FAST_OP(div, 3, 32, float32_div)
SSE_FAST_OP(add, 0, 64, float64_add)
SSE_FAST_OP(sub, 1, 64, float64_sub)
SSE_FAST_OP(mul, 2, 64, float64_mul)
SSE_FAST_OP(div, 3, 64, float64_div)

/*
 * A whole packed (or scalar) float32 add/sub/mul/div at once: the mode and
 * rounding checks run once per instruction instead of once per lane, and the
 * lanes are computed without branches. All lanes must be plain, with plain
 * results; otherwise nothing is written or flagged and the caller takes the
 * per-lane path. Results and flags are the per-lane path's (same arithmetic).
 * @op is a constant after inlining: 0 add, 1 sub, 2 mul, 3 div.
 */
static inline QEMU_ALWAYS_INLINE bool sse_f32_lanes(int op, float32 *out,
                                                    const float32 *a,
                                                    const float32 *b, int n,
                                                    float_status *s)
{
    if (!sse_fast_ok(s)) {
        return false;
    }

    float32 r[8];
    bool ok = true, inexact = false;

    for (int i = 0; i < n; i++) {
        double x = sse_f32_host(a[i]), y = sse_f32_host(b[i]), d;
        bool exact;
        float f;

        ok &= (int)sse_f32_plain(a[i]) & (int)sse_f32_plain(b[i]);
        switch (op) {
        case 0:
        case 1:
            if (op == 1) {
                y = -y;
            }
            d = x + y;
            f = (float)d;
            exact = (sse_two_sum_err(x, y, d) == 0) & ((double)f == d);
            break;
        case 2:
            d = x * y;
            f = (float)d;
            exact = (double)f == d;
            break;
        default:
            /* y == 0 gives inf or NaN, which the result check refuses */
            d = x / y;
            f = (float)d;
            exact = (double)f * y == x;
            break;
        }
        /* Same as sse_f32_result, without branches */
        ok &= (d == 0) | ((fabs(d) > FLT_MIN) & (fabsf(f) <= FLT_MAX));
        inexact |= !exact;
        r[i] = sse_f32_guest(f);
    }
    if (!ok) {
        return false;
    }
    if (inexact) {
        s->float_exception_flags |= float_flag_inexact;
    }
    memcpy(out, r, n * sizeof(float32));
    if (unlikely(sse_fast_mode & 2)) {
        sse_fast_stats.fast += n - 1;
        sse_fast_count(true);
    }
    return true;
}

static inline float32 sse_fast_sqrt32(float32 a, float_status *s)
{
    float32 r;
    if (sse_f32_try_sqrt(a, &r, s)) {
        sse_fast_count(true);
        return r;
    }
    sse_fast_count(false);
    return float32_sqrt(a, s);
}

static inline float64 sse_fast_sqrt64(float64 a, float_status *s)
{
    float64 r;
    if (sse_f64_try_sqrt(a, &r, s)) {
        sse_fast_count(true);
        return r;
    }
    sse_fast_count(false);
    return float64_sqrt(a, s);
}

#endif /* SSE_FAST_H */
