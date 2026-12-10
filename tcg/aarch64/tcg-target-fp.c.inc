/*
 * x87 "hard FPU" ops for the AArch64 TCG backend (xemu).
 *
 * The i386 front end can keep x87 registers in host floating-point
 * registers (float or double, by precision control) for the length of a
 * translation block instead of calling a helper per instruction.  These are
 * the AArch64 versions of the ops the x86-64 backend implements; scratch
 * registers are TCG_REG_TMP0/1/2 (x16, x17, x30) and TCG_VEC_TMP0 (v31).
 *
 * Differences from the x86-64 backend:
 *  - 80-bit loads/stores convert inline for normal values and zero, and call
 *    out of line (tcg-fp-conv.h) for everything else.
 *  - sin/cos call the C library through the same out-of-line path.
 *  - float -> integer saturates on AArch64; the code below returns the x86
 *    "integer indefinite" value (most negative integer) for NaN and
 *    out-of-range inputs, as cvtsd2si does.
 */

#include "tcg-fp-conv.h"

#define AA64_FPR(r)  ((uint32_t)(r) & 31)
#define AA64_GPR(r)  ((uint32_t)(r) & 31)
#define AA64_FTYPE(dp) ((dp) ? 1u << 22 : 0)

enum {
    AA64_FADD   = 0x1e202800,
    AA64_FSUB   = 0x1e203800,
    AA64_FMUL   = 0x1e200800,
    AA64_FDIV   = 0x1e201800,
    AA64_FABS   = 0x1e20c000,
    AA64_FNEG   = 0x1e214000,
    AA64_FSQRT  = 0x1e21c000,
    AA64_FMOV   = 0x1e204000,
    AA64_FRINTI = 0x1e27c000,
    AA64_FCMP   = 0x1e202000,
    AA64_FCCMP  = 0x1e200400,
    AA64_FCVT_DS = 0x1e22c000,   /* Dd <- Sn */
    AA64_FCVT_SD = 0x1e624000,   /* Sd <- Dn */
    AA64_FCVTZS_X = 0x9e380000,  /* Xd <- (S|D)n, round toward zero */
    AA64_SCVTF_W = 0x1e220000,   /* (S|D)d <- Wn */
    AA64_SCVTF_X = 0x9e220000,   /* (S|D)d <- Xn */
    AA64_FMOV_WS = 0x1e260000,
    AA64_FMOV_SW = 0x1e270000,
    AA64_FMOV_XD = 0x9e660000,
    AA64_FMOV_DX = 0x9e670000,
};

enum {
    AA64_CC_EQ = 0, AA64_CC_NE = 1, AA64_CC_CS = 2, AA64_CC_CC = 3,
    AA64_CC_MI = 4, AA64_CC_PL = 5, AA64_CC_VS = 6, AA64_CC_VC = 7,
    AA64_CC_HI = 8, AA64_CC_LS = 9,
};

static void aa64_fp3(TCGContext *s, uint32_t op, bool dp,
                     TCGReg d, TCGReg n, TCGReg m)
{
    tcg_out32(s, op | AA64_FTYPE(dp) | AA64_FPR(m) << 16 |
              AA64_FPR(n) << 5 | AA64_FPR(d));
}

static void aa64_fp2(TCGContext *s, uint32_t op, bool dp, TCGReg d, TCGReg n)
{
    tcg_out32(s, op | AA64_FTYPE(dp) | AA64_FPR(n) << 5 | AA64_FPR(d));
}

/* Raw encoders with plain register numbers 0..31 (31 = zr/sp). */
static void aa64_ubfm(TCGContext *s, bool sf, unsigned d, unsigned n,
                      unsigned immr, unsigned imms)
{
    tcg_out32(s, (sf ? 0xd3400000u : 0x53000000u) | immr << 16 | imms << 10 |
              (n & 31) << 5 | (d & 31));
}

static void aa64_bfm(TCGContext *s, bool sf, unsigned d, unsigned n,
                     unsigned immr, unsigned imms)
{
    tcg_out32(s, (sf ? 0xb3400000u : 0x33000000u) | immr << 16 | imms << 10 |
              (n & 31) << 5 | (d & 31));
}

/* ADD/ADDS/SUB/SUBS immediate; base is the 32-bit opcode. */
#define AA64_ADDI  0x11000000u
#define AA64_ADDSI 0x31000000u
#define AA64_SUBI  0x51000000u
#define AA64_SUBSI 0x71000000u

static void aa64_addsubi(TCGContext *s, uint32_t op, bool sf, unsigned d,
                         unsigned n, unsigned imm12, bool lsl12)
{
    tcg_out32(s, op | (sf ? 0x80000000u : 0) | (lsl12 ? 1u << 22 : 0) |
              (imm12 & 0xfff) << 10 | (n & 31) << 5 | (d & 31));
}

/* ADD/ADDS/ORR (shifted register, LSL) */
#define AA64_ADDR  0x0b000000u
#define AA64_ADDSR 0x2b000000u
#define AA64_SUBSR 0x6b000000u
#define AA64_ORRR  0x2a000000u

static void aa64_rrr_lsl(TCGContext *s, uint32_t op, bool sf, unsigned d,
                         unsigned n, unsigned m, unsigned sh)
{
    tcg_out32(s, op | (sf ? 0x80000000u : 0) | (m & 31) << 16 | sh << 10 |
              (n & 31) << 5 | (d & 31));
}

static void aa64_movz(TCGContext *s, bool sf, unsigned d, unsigned imm16,
                      unsigned hw)
{
    tcg_out32(s, (sf ? 0xd2800000u : 0x52800000u) | hw << 21 | imm16 << 5 |
              (d & 31));
}

static void aa64_csel(TCGContext *s, bool sf, bool inc, unsigned d,
                      unsigned n, unsigned m, unsigned cond)
{
    tcg_out32(s, (sf ? 0x9a800000u : 0x1a800000u) | (inc ? 0x400u : 0) |
              (m & 31) << 16 | cond << 12 | (n & 31) << 5 | (d & 31));
}

static void aa64_ldr_x(TCGContext *s, unsigned t, unsigned n, unsigned ofs)
{
    tcg_out32(s, 0xf9400000u | (ofs / 8) << 10 | (n & 31) << 5 | (t & 31));
}

static void aa64_str_x(TCGContext *s, unsigned t, unsigned n, unsigned ofs)
{
    tcg_out32(s, 0xf9000000u | (ofs / 8) << 10 | (n & 31) << 5 | (t & 31));
}

static void aa64_ldrh(TCGContext *s, unsigned t, unsigned n, unsigned ofs)
{
    tcg_out32(s, 0x79400000u | (ofs / 2) << 10 | (n & 31) << 5 | (t & 31));
}

static void aa64_strh(TCGContext *s, unsigned t, unsigned n, unsigned ofs)
{
    tcg_out32(s, 0x79000000u | (ofs / 2) << 10 | (n & 31) << 5 | (t & 31));
}

/* Forward branches, patched once the target is known. */
static tcg_insn_unit *aa64_fwd(TCGContext *s, uint32_t insn)
{
    tcg_insn_unit *p = s->code_ptr;

    tcg_out32(s, insn);
    return p;
}

static void aa64_patch_imm19(tcg_insn_unit *p, tcg_insn_unit *target)
{
    ptrdiff_t off = target - p;

    *p |= ((uint32_t)off & 0x7ffff) << 5;
}

static void aa64_patch_imm14(tcg_insn_unit *p, tcg_insn_unit *target)
{
    ptrdiff_t off = target - p;

    *p |= ((uint32_t)off & 0x3fff) << 5;
}

static void aa64_patch_imm26(tcg_insn_unit *p, tcg_insn_unit *target)
{
    ptrdiff_t off = target - p;

    *p |= (uint32_t)off & 0x3ffffff;
}

#define AA64_BCOND(c)  (0x54000000u | (c))
#define AA64_B         0x14000000u
#define AA64_CBNZ_X(t) (0xb5000000u | ((t) & 31))
#define AA64_TBZ(t, b) (0x36000000u | (((b) >> 5) << 31) | (((b) & 31) << 19) | \
                        ((t) & 31))

static void aa64_fmov_d_from_x(TCGContext *s, TCGReg d, unsigned x)
{
    tcg_out32(s, AA64_FMOV_DX | (x & 31) << 5 | AA64_FPR(d));
}

/* Call fn(x17 pointer, d31 value) through xemu_tcg_aa64_fpcall. */
static void aa64_fpcall(TCGContext *s, const void *fn)
{
    const tcg_insn_unit *stub = (const tcg_insn_unit *)xemu_tcg_aa64_fpcall;
    ptrdiff_t off;

    tcg_out_movi(s, TCG_TYPE_I64, TCG_REG_TMP0, (intptr_t)fn);
    off = tcg_pcrel_diff(s, stub) >> 2;
    if (off == sextract64(off, 0, 26)) {
        tcg_out32(s, 0x94000000u | ((uint32_t)off & 0x3ffffff));  /* BL */
    } else {
        tcg_out_movi(s, TCG_TYPE_I64, TCG_REG_TMP2, (intptr_t)stub);
        tcg_out32(s, 0xd63f0000u | AA64_GPR(TCG_REG_TMP2) << 5);  /* BLR */
    }
}

/* Move between registers of the F32/F64 types (either may be general). */
static void aa64_fp_mov(TCGContext *s, bool dp, TCGReg ret, TCGReg arg)
{
    if (ret == arg) {
        return;
    }
    if (ret >= 32 && arg >= 32) {
        aa64_fp2(s, AA64_FMOV, dp, ret, arg);
    } else if (ret >= 32) {
        tcg_out32(s, (dp ? AA64_FMOV_DX : AA64_FMOV_SW) |
                  AA64_GPR(arg) << 5 | AA64_FPR(ret));
    } else if (arg >= 32) {
        tcg_out32(s, (dp ? AA64_FMOV_XD : AA64_FMOV_WS) |
                  AA64_FPR(arg) << 5 | AA64_GPR(ret));
    } else {
        tcg_out_movr(s, dp ? TCG_TYPE_I64 : TCG_TYPE_I32, ret, arg);
    }
}

/* Put the double in d31 into the result register (float or double). */
static void aa64_from_d31(TCGContext *s, bool dp, TCGReg ret)
{
    if (dp) {
        aa64_fp2(s, AA64_FMOV, true, ret, TCG_VEC_TMP0);
    } else {
        aa64_fp2(s, AA64_FCVT_SD, false, ret, TCG_VEC_TMP0);
    }
}

/* ret (float/double) <- 80-bit value at [ptr] */
static void aa64_ld80f(TCGContext *s, bool dp, TCGReg ret, TCGReg ptr)
{
    const unsigned m = TCG_REG_TMP0, se = TCG_REG_TMP1, t = TCG_REG_TMP2;
    tcg_insn_unit *to_zero, *to_slow1, *to_slow2, *to_done1;
    tcg_insn_unit *to_slow3, *to_slow4, *to_done2;

    aa64_ldr_x(s, m, ptr, 0);
    aa64_ldrh(s, se, ptr, 8);
    to_zero = aa64_fwd(s, AA64_TBZ(m, 63));
    /* round the 64-bit mantissa to 53 bits, ties to even */
    aa64_ubfm(s, true, t, m, 11, 11);                 /* t = bit 11 */
    aa64_addsubi(s, AA64_ADDI, true, t, t, 0x3ff, false);
    aa64_rrr_lsl(s, AA64_ADDSR, true, m, m, t, 0);
    to_slow1 = aa64_fwd(s, AA64_BCOND(AA64_CC_CS));    /* carry: rare */
    aa64_ubfm(s, true, m, m, 11, 63);                 /* m >>= 11 */
    /* t = biased double exponent - 1 = exp15 - 15361, must be 0..2045 */
    tcg_out32(s, 0x12000000u | 14u << 10 | (se & 31) << 5 | (t & 31)); /* and w,#0x7fff */
    aa64_addsubi(s, AA64_SUBI, false, t, t, 3, true);
    aa64_addsubi(s, AA64_SUBI, false, t, t, 3073, false);
    aa64_addsubi(s, AA64_SUBSI, false, 31, t, 2045, false);
    to_slow2 = aa64_fwd(s, AA64_BCOND(AA64_CC_HI));
    aa64_rrr_lsl(s, AA64_ADDR, true, m, m, t, 52);    /* m has bit 52 set */
    aa64_ubfm(s, false, se, se, 15, 31);              /* sign */
    aa64_rrr_lsl(s, AA64_ORRR, true, m, m, se, 63);
    aa64_fmov_d_from_x(s, TCG_VEC_TMP0, m);
    to_done1 = aa64_fwd(s, AA64_B);

    /* integer bit clear: zero is handled here, the rest out of line */
    aa64_patch_imm14(to_zero, s->code_ptr);
    to_slow3 = aa64_fwd(s, AA64_CBNZ_X(m));
    tcg_out32(s, 0x72000000u | 14u << 10 | (se & 31) << 5 | 31);  /* tst w,#0x7fff */
    to_slow4 = aa64_fwd(s, AA64_BCOND(AA64_CC_NE));
    aa64_ubfm(s, false, se, se, 15, 31);
    aa64_ubfm(s, true, m, se, 1, 0);                  /* m = sign << 63 */
    aa64_fmov_d_from_x(s, TCG_VEC_TMP0, m);
    to_done2 = aa64_fwd(s, AA64_B);

    aa64_patch_imm19(to_slow1, s->code_ptr);
    aa64_patch_imm19(to_slow2, s->code_ptr);
    aa64_patch_imm19(to_slow3, s->code_ptr);
    aa64_patch_imm19(to_slow4, s->code_ptr);
    tcg_out_movr(s, TCG_TYPE_I64, TCG_REG_TMP1, ptr);
    aa64_fpcall(s, (const void *)aa64_ld80f_slow);

    aa64_patch_imm26(to_done1, s->code_ptr);
    aa64_patch_imm26(to_done2, s->code_ptr);
    aa64_from_d31(s, dp, ret);
}

/* 80-bit value at [ptr] <- arg (float/double) */
static void aa64_st80f(TCGContext *s, bool dp, TCGReg arg, TCGReg ptr)
{
    const unsigned b = TCG_REG_TMP0, e = TCG_REG_TMP1, t = TCG_REG_TMP2;
    tcg_insn_unit *to_special, *to_done1, *to_slow, *to_done2;
    TCGReg src = arg;

    if (!dp) {
        aa64_fp2(s, AA64_FCVT_DS, false, TCG_VEC_TMP0, arg);
        src = TCG_VEC_TMP0;
    }
    tcg_out32(s, AA64_FMOV_XD | AA64_FPR(src) << 5 | (b & 31));
    aa64_ubfm(s, true, e, b, 52, 62);                 /* e = exponent */
    aa64_addsubi(s, AA64_SUBI, false, t, e, 1, false);
    aa64_addsubi(s, AA64_SUBSI, false, 31, t, 2045, false);
    to_special = aa64_fwd(s, AA64_BCOND(AA64_CC_HI));
    aa64_addsubi(s, AA64_ADDI, false, e, e, 3, true);
    aa64_addsubi(s, AA64_ADDI, false, e, e, 3072, false);  /* +15360 */
    aa64_ubfm(s, true, t, b, 63, 63);                 /* sign */
    aa64_rrr_lsl(s, AA64_ORRR, false, e, e, t, 15);
    aa64_strh(s, e, ptr, 8);
    aa64_ubfm(s, true, b, b, 53, 52);                 /* b <<= 11 */
    tcg_out32(s, 0xb2410000u | (b & 31) << 5 | (b & 31)); /* orr x,#1<<63 */
    aa64_str_x(s, b, ptr, 0);
    to_done1 = aa64_fwd(s, AA64_B);

    /* zero here; denormal, infinity and NaN out of line */
    aa64_patch_imm19(to_special, s->code_ptr);
    tcg_out32(s, 0xf240f800u | (b & 31) << 5 | 31);   /* tst x,#~(1<<63) */
    to_slow = aa64_fwd(s, AA64_BCOND(AA64_CC_NE));
    aa64_ubfm(s, true, b, b, 63, 63);
    aa64_ubfm(s, false, b, b, 17, 16);                /* b <<= 15 */
    aa64_strh(s, b, ptr, 8);
    aa64_str_x(s, 31, ptr, 0);                        /* xzr */
    to_done2 = aa64_fwd(s, AA64_B);

    aa64_patch_imm19(to_slow, s->code_ptr);
    aa64_fmov_d_from_x(s, TCG_VEC_TMP0, b);
    tcg_out_movr(s, TCG_TYPE_I64, TCG_REG_TMP1, ptr);
    aa64_fpcall(s, (const void *)aa64_st80f_slow);

    aa64_patch_imm26(to_done1, s->code_ptr);
    aa64_patch_imm26(to_done2, s->code_ptr);
}

/*
 * x87 rounding control from the front end's MXCSR-style value (RC in bits
 * 13-14: 0 nearest, 1 down, 2 up, 3 zero) into FPCR.RMode (bits 22-23:
 * 0 nearest, 1 up, 2 down, 3 zero), written only when it changes.
 */
static void aa64_flcr(TCGContext *s, TCGReg arg)
{
    const unsigned r = TCG_REG_TMP0, f = TCG_REG_TMP1, t = TCG_REG_TMP2;
    tcg_insn_unit *to_done;

    aa64_ubfm(s, false, r, arg, 13, 14);
    tcg_out32(s, 0x5ac00000u | (r & 31) << 5 | (r & 31));   /* rbit w */
    aa64_ubfm(s, false, r, r, 30, 31);
    tcg_out32(s, 0xd53b4400u | (f & 31));                   /* mrs x, fpcr */
    aa64_ubfm(s, true, t, f, 22, 23);
    aa64_rrr_lsl(s, AA64_SUBSR, false, 31, t, r, 0);
    to_done = aa64_fwd(s, AA64_BCOND(AA64_CC_EQ));
    aa64_bfm(s, true, f, r, 42, 1);                        /* bfi x,x,#22,#2 */
    tcg_out32(s, 0xd51b4400u | (f & 31));                   /* msr fpcr, x */
    aa64_patch_imm19(to_done, s->code_ptr);
}

/*
 * Compare, result in the x86 EFLAGS layout the front end expects from
 * comisd: greater 0, less CF (1), equal ZF (0x40), unordered ZF|PF|CF.
 */
static void aa64_com(TCGContext *s, bool dp, TCGReg ret, TCGReg a, TCGReg b)
{
    unsigned d = AA64_GPR(ret);

    tcg_out32(s, AA64_FCMP | AA64_FTYPE(dp) | AA64_FPR(b) << 16 |
              AA64_FPR(a) << 5);
    aa64_csel(s, true, true, d, 31, 31, AA64_CC_PL);      /* cset d, mi */
    aa64_movz(s, false, TCG_REG_TMP0, 0x40, 0);
    aa64_csel(s, true, false, d, TCG_REG_TMP0, d, AA64_CC_EQ);
    aa64_movz(s, false, TCG_REG_TMP0, 0x45, 0);
    aa64_csel(s, true, false, d, TCG_REG_TMP0, d, AA64_CC_VS);
}

/* Float to integer with the current rounding mode, x86 overflow result. */
static void aa64_cvt_fi(TCGContext *s, bool src_dp, bool dst64,
                        TCGReg ret, TCGReg arg)
{
    const unsigned x = TCG_REG_TMP0, ind = TCG_REG_TMP1;
    const TCGReg v = TCG_VEC_TMP0;

    aa64_fp2(s, AA64_FRINTI, src_dp, v, arg);
    tcg_out32(s, AA64_FCVTZS_X | AA64_FTYPE(src_dp) | AA64_FPR(v) << 5 | x);
    if (dst64) {
        /* x == INT64_MAX only on positive overflow */
        aa64_addsubi(s, AA64_ADDSI, true, 31, x, 1, false);  /* cmn x, #1 */
        tcg_out32(s, AA64_FCCMP | AA64_FTYPE(src_dp) | AA64_FPR(v) << 16 |
                  AA64_CC_VC << 12 | AA64_FPR(v) << 5 | 1);  /* else V=1 */
        aa64_movz(s, true, ind, 0x8000, 3);
        aa64_csel(s, true, false, AA64_GPR(ret), x, ind, AA64_CC_VC);
    } else {
        /* must fit in 32 bits, and not be NaN */
        tcg_out32(s, 0xeb20c000u | (x & 31) << 16 | (x & 31) << 5 | 31);
                                                       /* cmp x, w, sxtw */
        tcg_out32(s, AA64_FCCMP | AA64_FTYPE(src_dp) | AA64_FPR(v) << 16 |
                  AA64_CC_EQ << 12 | AA64_FPR(v) << 5 | 0);  /* else Z=0 */
        aa64_movz(s, false, ind, 0x8000, 1);
        aa64_csel(s, false, false, AA64_GPR(ret), x, ind, AA64_CC_EQ);
    }
}

static void aa64_trig(TCGContext *s, bool dp, TCGReg ret, TCGReg arg,
                      const void *fn)
{
    if (dp) {
        aa64_fp2(s, AA64_FMOV, true, TCG_VEC_TMP0, arg);
    } else {
        aa64_fp2(s, AA64_FCVT_DS, false, TCG_VEC_TMP0, arg);
    }
    aa64_fpcall(s, fn);
    aa64_from_d31(s, dp, ret);
}

/* Returns false if opc is not a floating-point op. */
static bool aa64_out_fp_op(TCGContext *s, TCGOpcode opc,
                           const TCGArg *args)
{
    TCGReg a0 = args[0], a1 = args[1], a2 = args[2];

    switch (opc) {
    case INDEX_op_flcr:
        aa64_flcr(s, a0);
        return true;
    case INDEX_op_ld80f_f32:
    case INDEX_op_ld80f_f64:
        aa64_ld80f(s, opc == INDEX_op_ld80f_f64, a0, a1);
        return true;
    case INDEX_op_st80f_f32:
    case INDEX_op_st80f_f64:
        aa64_st80f(s, opc == INDEX_op_st80f_f64, a0, a1);
        return true;
    case INDEX_op_add_f32:
    case INDEX_op_add_f64:
        aa64_fp3(s, AA64_FADD, opc == INDEX_op_add_f64, a0, a1, a2);
        return true;
    case INDEX_op_sub_f32:
    case INDEX_op_sub_f64:
        aa64_fp3(s, AA64_FSUB, opc == INDEX_op_sub_f64, a0, a1, a2);
        return true;
    case INDEX_op_mul_f32:
    case INDEX_op_mul_f64:
        aa64_fp3(s, AA64_FMUL, opc == INDEX_op_mul_f64, a0, a1, a2);
        return true;
    case INDEX_op_div_f32:
    case INDEX_op_div_f64:
        aa64_fp3(s, AA64_FDIV, opc == INDEX_op_div_f64, a0, a1, a2);
        return true;
    case INDEX_op_abs_f32:
    case INDEX_op_abs_f64:
        aa64_fp2(s, AA64_FABS, opc == INDEX_op_abs_f64, a0, a1);
        return true;
    case INDEX_op_chs_f32:
    case INDEX_op_chs_f64:
        aa64_fp2(s, AA64_FNEG, opc == INDEX_op_chs_f64, a0, a1);
        return true;
    case INDEX_op_sqrt_f32:
    case INDEX_op_sqrt_f64:
        aa64_fp2(s, AA64_FSQRT, opc == INDEX_op_sqrt_f64, a0, a1);
        return true;
    case INDEX_op_sin_f32:
    case INDEX_op_sin_f64:
        aa64_trig(s, opc == INDEX_op_sin_f64, a0, a1,
                  (const void *)aa64_sin_slow);
        return true;
    case INDEX_op_cos_f32:
    case INDEX_op_cos_f64:
        aa64_trig(s, opc == INDEX_op_cos_f64, a0, a1,
                  (const void *)aa64_cos_slow);
        return true;
    case INDEX_op_com_f32:
    case INDEX_op_com_f64:
        aa64_com(s, opc == INDEX_op_com_f64, a0, a1, a2);
        return true;
    case INDEX_op_cvt32f_f64:
        aa64_fp2(s, AA64_FCVT_DS, false, a0, a1);
        return true;
    case INDEX_op_cvt64f_f32:
        aa64_fp2(s, AA64_FCVT_SD, false, a0, a1);
        return true;
    case INDEX_op_cvt32f_i32:
        aa64_cvt_fi(s, false, false, a0, a1);
        return true;
    case INDEX_op_cvt32f_i64:
        aa64_cvt_fi(s, false, true, a0, a1);
        return true;
    case INDEX_op_cvt64f_i32:
        aa64_cvt_fi(s, true, false, a0, a1);
        return true;
    case INDEX_op_cvt64f_i64:
        aa64_cvt_fi(s, true, true, a0, a1);
        return true;
    case INDEX_op_cvt32i_f32:
    case INDEX_op_cvt32i_f64:
        tcg_out32(s, AA64_SCVTF_W | AA64_FTYPE(opc == INDEX_op_cvt32i_f64) |
                  AA64_GPR(a1) << 5 | AA64_FPR(a0));
        return true;
    case INDEX_op_cvt64i_f32:
    case INDEX_op_cvt64i_f64:
        tcg_out32(s, AA64_SCVTF_X | AA64_FTYPE(opc == INDEX_op_cvt64i_f64) |
                  AA64_GPR(a1) << 5 | AA64_FPR(a0));
        return true;
    case INDEX_op_mov64f_i64:
    case INDEX_op_mov64i_f64:
    case INDEX_op_mov_f64:
        aa64_fp_mov(s, true, a0, a1);
        return true;
    case INDEX_op_mov32f_i32:
    case INDEX_op_mov32i_f32:
    case INDEX_op_mov_f32:
        aa64_fp_mov(s, false, a0, a1);
        return true;
    default:
        return false;
    }
}

static TCGConstraintSetIndex aa64_fp_op_def(TCGOpcode op)
{
    switch (op) {
    case INDEX_op_ld80f_f32:
    case INDEX_op_ld80f_f64:
        return C_O1_I1(w, r);
    case INDEX_op_st80f_f32:
    case INDEX_op_st80f_f64:
        return C_O0_I2(w, r);
    case INDEX_op_flcr:
        return C_O0_I1(r);
    case INDEX_op_mul_f32:
    case INDEX_op_mul_f64:
    case INDEX_op_div_f32:
    case INDEX_op_div_f64:
    case INDEX_op_add_f32:
    case INDEX_op_add_f64:
    case INDEX_op_sub_f32:
    case INDEX_op_sub_f64:
        return C_O1_I2(w, w, w);
    case INDEX_op_cvt32i_f32:
    case INDEX_op_cvt32i_f64:
    case INDEX_op_cvt64i_f32:
    case INDEX_op_cvt64i_f64:
    case INDEX_op_mov32i_f32:
    case INDEX_op_mov64i_f64:
        return C_O1_I1(w, r);
    case INDEX_op_mov_f32:
    case INDEX_op_mov_f64:
    case INDEX_op_abs_f32:
    case INDEX_op_abs_f64:
    case INDEX_op_chs_f32:
    case INDEX_op_chs_f64:
    case INDEX_op_sqrt_f32:
    case INDEX_op_sqrt_f64:
    case INDEX_op_cos_f32:
    case INDEX_op_cos_f64:
    case INDEX_op_sin_f32:
    case INDEX_op_sin_f64:
    case INDEX_op_cvt32f_f64:
    case INDEX_op_cvt64f_f32:
        return C_O1_I1(w, w);
    case INDEX_op_com_f32:
    case INDEX_op_com_f64:
        return C_O1_I2(r, w, w);
    case INDEX_op_cvt32f_i32:
    case INDEX_op_cvt32f_i64:
    case INDEX_op_cvt64f_i32:
    case INDEX_op_cvt64f_i64:
    case INDEX_op_mov32f_i32:
    case INDEX_op_mov64f_i64:
        return C_O1_I1(r, w);
    default:
        return C_NotImplemented;
    }
}
