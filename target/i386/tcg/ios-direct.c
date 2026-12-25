/*
 * iOS: translate x86 blocks straight into ARM64 code (see tcg/ios-direct.h)
 *
 * A block is decoded into an array first. Then, looking at all of it:
 *
 * - Which flags does anything still read? Only those are kept, in the same
 *   form as TCG does (cc_op, cc_dst, cc_src). A compare and the jump after it
 *   become an ARM compare and conditional branch.
 * - Which accesses are at a fixed distance from the value a register has at the
 *   start of the block (the stack, mostly)? They share one check of the direct
 *   page map at the start. If it fails, a second copy of the block runs that
 *   checks every access by itself. The first copy has no slow paths at all: an
 *   access that needs one starts its instruction again in the second copy.
 *
 * Registers in translated code:
 *   x19      env, x28 page map for reads (both as in TCG's code)
 *   w20-w27  EAX ECX EDX EBX ESP EBP ESI EDI
 *   w9-w11   cc_dst, cc_src, cc_op
 *   x12      page map for writes, x15 lookup cache
 *   d8-d15   fpregs[0] to [7], see below; v16-v31 XMM and MMX registers
 *   x13 x14  host addresses of the shared checks
 *   others   temporary; x16 x17 x30 also in the shared code
 *
 * x87: registers are double, or float if the control word asks for single
 * precision, as in TCG's code (ops_fpu.h). The difference is that they stay so
 * in between (ios_fp_regs in cpu.h), where TCG converts them from and to the 80
 * bits in env in each block. Blocks are told apart by the x87 state they start
 * with (x86_tb_state), so which one is ST(0) is known here. A block with x87
 * code always has two copies. In the first one, changes to fpstt and fptags[]
 * are only stored at the end, or on the way to the second one. The address of
 * the last x87 instruction and its operand (FIP, FDP) are not kept.
 *
 * SSE and MMX: v16-v23 are XMM0 to 7 and v24-v31 are MM0 to 7, loaded from env
 * when a block first needs one. Such a block has two copies as well. The first
 * one stores what it changed at the end, or on the way to the second one, which
 * loads and stores around each instruction: its calls to C change v16-v31. Math
 * is as in TCG's code (gen_hard_sse); no instruction here sets flags in MXCSR.
 * MMX needs the x87 registers in env, so a block has x87 math or MMX, not both.
 *
 * Whatever can fault or look at the guest goes through shared code that stores
 * the registers to env first. An instruction changes guest state only after
 * its last access that can fault, so the state is that of its start.
 *
 * REP MOVS and STOS do all of their work in shared code. Within one page that
 * is a plain copy; the rest goes to C, page by page (direct_rep).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <math.h>

#if defined(CONFIG_IOS) && defined(__aarch64__)
#include "qemu/cacheflush.h"
#include "qemu/cacheinfo.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "cpu.h"
#include "helper-tcg.h"
#include "exec/helper-proto.h"
#include "accel/tcg/cpu-ldst.h"
#include "exec/target_page.h"
#include "exec/translation-block.h"
#include "tcg/tcg.h"
#include "tcg/tcg-ldst.h"
#include "tcg/ios-barriers.h"
#include "tcg/ios-direct.h"
#include "tcg/ios-jit.h"
#include "tcg/ios-page-map.h"

#define MAX_INSNS 48
/* Less than this before an unknown instruction: TCG takes the whole block */
#define MIN_INSNS 3
/* How far to look for the next use of the flags. At most 255 bytes. */
#define LOOK_AHEAD 16
/* More than any block here can need, both copies and stubs */
#define MAX_CODE (56 * KiB)
/* Larger ones go to TCG: the branch for exit requests reaches 32 KB */
#define MAX_BLOCK (31 * KiB)

/* ---- Decoder ---- */

enum {
    K_NOP,
    K_MOV,
    K_ALU,
    K_TEST,
    K_LEA,
    K_PUSH,
    K_POP,
    K_INC,
    K_DEC,
    K_NEG,
    K_NOT,
    K_SHIFT,
    K_IMUL,
    K_MULHI,
    K_MOVX,
    K_XCHG,
    K_CDQ,
    K_CWDE,
    K_LEAVE,
    K_SETCC,
    K_CMOV,
    K_DIV,
    K_CLD,
    K_SFENCE,
    K_EMMS,
    K_FWAIT,
    K_FNSTSW,
    K_FP,
    K_VEC,
    K_COMIS,
    K_STR,
    K_REP,
    /* The rest end the block */
    K_JCC,
    K_JMP,
    K_CALL,
    K_RET,
    K_JMPI,
    K_CALLI,
    K_FLDCW,
};

enum { ALU_ADD, ALU_OR, ALU_ADC, ALU_SBB, ALU_AND, ALU_SUB, ALU_XOR, ALU_CMP };
enum { SH_SHL = 4, SH_SHR = 5, SH_SAR = 7 };
enum { O_NONE, O_REG, O_MEM, O_IMM };
/* K_STR, and the first two K_REP */
enum { STR_MOVS, STR_STOS, STR_LODS };
/* K_FP */
enum {
    F_LD, /* push memory */
    F_ST, /* store ST0 */
    F_LDST, /* push ST(st) */
    F_STST, /* ST(st) = ST0 */
    F_XCH,
    F_OP, /* ST0 = ST0 fop ST(st) or memory */
    F_OPR, /* ST(st) = ST(st) fop ST0 */
    F_COM, /* ST0 with ST(st) or memory */
    F_TST,
    F_CHS,
    F_ABS,
    F_SQRT,
    F_RNDINT,
    F_CONST,
    F_FREE,
    F_STCW,
    F_CLEX,
    F_COMI, /* the same as F_COM, but sets flags */
    F_CMOV, /* ST0 = ST(st) if cond */
    F_SIN,
    F_COS,
};

/*
 * K_VEC. d and s are the registers vd and vs, and s may be memory. "low" is
 * what an instruction for one float changes of its register.
 */
enum {
    V_LOAD, /* d = memory, the rest 0 */
    V_STORE, /* memory = the lowest part of s */
    V_STOREH, /* memory = upper half of s */
    V_MOV,
    V_MOVLOW, /* low d = low s */
    V_LOADL, /* lower half of d = memory */
    V_LOADH,
    V_MOVHL, /* lower half of d = upper half of s */
    V_MOVLH,
    V_OP3, /* d = d neon s */
    V_OP3R, /* d = s neon d */
    V_ZERO,
    V_SQRT,
    V_RCP,
    V_RSQRT,
    V_MIN,
    V_MAX,
    V_CMP,
    V_SHUFPS,
    V_PSHUFW,
    V_PACK,
    V_MULH,
    V_MADD,
    V_SAD,
    V_SHIFTI, /* d = d neon (by an immediate) */
    V_SHIFTR, /* d = d neon (by s) */
    V_FROMGEN, /* d = general register */
    V_TOGEN,
    V_MOVMSKPS,
    V_PMOVMSKB,
    V_PINSRW,
    V_PEXTRW,
    V_CVTSI2SS,
    V_CVTSS2SI,
    V_CVTPI2PS,
    V_CVTPS2PI,
};

/* Flags as the liveness pass sees them: carry, and all others */
#define FC 1
#define FO 2
#define FALL 3

typedef struct Mem {
    int8_t base, index; /* -1: none */
    uint8_t scale;
    bool fs;
    uint32_t disp;
} Mem;

typedef struct Insn {
    uint32_t pc;
    uint8_t len, kind, op, sz; /* sz: 0 = 8, 1 = 16, 2 = 32, 3 = 64 bits */
    uint8_t d, s; /* what the operands are (O_*) */
    uint8_t dr, sr; /* their registers */
    uint8_t cond;
    bool by_cl, sign;
    uint8_t ssz; /* source size of MOVX */
    /* K_FP: arithmetic as in opcode bits 3-5, register, pops after it */
    uint8_t fop, st, pops;
    bool isint; /* the memory operand is an integer */
    uint32_t imm, target;
    Mem m;
    /* K_VEC and K_COMIS; sz can also be 4 = 128 bits */
    uint32_t neon; /* the instruction, without registers */
    uint8_t vd, vs; /* XMM0 is 0, MM0 is 8 */
    bool low; /* only the lowest float */
    bool trunc; /* conversion: towards 0 */
    bool aligned; /* the address has to be */
    bool nt; /* store that need not wait for earlier ones */
    bool xmm, mmx; /* works on these */
    bool rounds;
    /* From the liveness pass */
    uint8_t live; /* flags read after it, other than through NZCV */
    bool fused; /* takes its condition from NZCV */
    bool nzcv; /* has to leave NZCV for a fused one */
    bool need_c; /* ... which looks at the carry */
    bool need_s; /* ... or at the sign */
    bool parity; /* Z has to be the parity instead */
    bool quiet; /* leaves the NZCV of the fcmp before it */
    uint8_t after_fcmp; /* fused with that one: ARM condition + 1 */
} Insn;

typedef struct Reader {
    const uint8_t *p;
    int left;
    bool bad;
} Reader;

static uint32_t rd8(Reader *r)
{
    if (r->left < 1) {
        r->bad = true;
        return 0;
    }
    r->left--;
    return *r->p++;
}

static uint32_t rd16(Reader *r)
{
    uint32_t v = rd8(r);
    return v | rd8(r) << 8;
}

static uint32_t rd32(Reader *r)
{
    uint32_t v = rd16(r);
    return v | rd16(r) << 16;
}

static uint32_t rd8s(Reader *r)
{
    return (int8_t)rd8(r);
}

static uint32_t rdz(Reader *r, int sz)
{
    return sz == 0 ? rd8(r) : sz == 1 ? rd16(r) : rd32(r);
}

/* ModRM: the r/m operand goes to @t, @reg; returns the reg field */
static int modrm(Reader *r, Insn *i, uint8_t *t, uint8_t *reg)
{
    int b = rd8(r), mod = b >> 6, rm = b & 7;

    if (mod == 3) {
        *t = O_REG;
        *reg = rm;
        return b >> 3 & 7;
    }
    *t = O_MEM;
    i->m.base = rm;
    if (rm == 4) {
        int sib = rd8(r);

        i->m.scale = sib >> 6;
        i->m.index = (sib >> 3 & 7) == 4 ? -1 : sib >> 3 & 7;
        i->m.base = sib & 7;
        if (i->m.base == 5 && mod == 0) {
            i->m.base = -1;
            i->m.disp = rd32(r);
            return b >> 3 & 7;
        }
    } else if (rm == 5 && mod == 0) {
        i->m.base = -1;
        i->m.disp = rd32(r);
        return b >> 3 & 7;
    }
    i->m.disp = mod == 1 ? rd8s(r) : mod == 2 ? rd32(r) : 0;
    return b >> 3 & 7;
}

/* x87, @b is 0xd8 to 0xdf */
static bool decode_fp(Reader *r, Insn *i, int b)
{
    uint8_t type, rm;
    int op = (b & 7) << 3, x;

    op |= modrm(r, i, &type, &rm);
    x = op & 7;
    i->kind = K_FP;
    if (type == O_MEM) {
        static const uint8_t size[4] = { 2, 2, 3, 1 };

        i->sz = size[op >> 4];
        i->isint = op >> 4 & 1;
        i->s = O_MEM;
        if (!(op & 8)) {
            i->op = x == 2 || x == 3 ? F_COM : F_OP;
            i->pops = x == 3;
            i->fop = x;
            return true;
        }
        switch (op) {
        case 0x08:
        case 0x18:
        case 0x28:
        case 0x38:
            i->op = F_LD;
            return true;
        case 0x3d:
            i->op = F_LD;
            i->sz = 3;
            return true;
        case 0x0a:
        case 0x0b:
        case 0x1a:
        case 0x1b:
        case 0x2a:
        case 0x2b:
        case 0x3a:
        case 0x3b:
            i->pops = op & 1;
            break;
        case 0x3f:
            i->sz = 3;
            i->pops = 1;
            break;
        case 0x0d:
            i->kind = K_FLDCW;
            i->sz = 1;
            return true;
        case 0x0f:
            i->op = F_STCW;
            i->s = O_NONE;
            i->d = O_MEM;
            i->sz = 1;
            return true;
        case 0x2f:
            i->kind = K_FNSTSW;
            i->s = O_NONE;
            i->d = O_MEM;
            i->sz = 1;
            return true;
        default:
            return false;
        }
        i->op = F_ST;
        i->s = O_NONE;
        i->d = O_MEM;
        return true;
    }

    i->st = rm;
    i->fop = x;
    switch (op) {
    case 0x00:
    case 0x01:
    case 0x04 ... 0x07:
        i->op = F_OP;
        return true;
    case 0x30:
    case 0x31:
    case 0x34 ... 0x37:
        i->pops = 1;
        /* fall through */
    case 0x20:
    case 0x21:
    case 0x24 ... 0x27:
        i->op = F_OPR;
        return true;
    case 0x03:
    case 0x23:
    case 0x32:
    case 0x2d: /* fucomp */
        i->pops = 1;
        /* fall through */
    case 0x02:
    case 0x22:
    case 0x2c: /* fucom */
        i->op = F_COM;
        return true;
    case 0x15: /* fucompp */
    case 0x33: /* fcompp */
        i->op = F_COM;
        i->pops = 2;
        return rm == 1;
    case 0x08:
        i->op = F_LDST;
        return true;
    case 0x09:
    case 0x29:
    case 0x39:
        i->op = F_XCH;
        return true;
    case 0x2b:
    case 0x0b:
    case 0x3a:
    case 0x3b:
        i->pops = 1;
        /* fall through */
    case 0x2a:
        i->op = F_STST;
        return true;
    case 0x0c:
        i->op = rm == 0 ? F_CHS : rm == 1 ? F_ABS : F_TST;
        return rm == 0 || rm == 1 || rm == 4;
    case 0x0d:
        i->op = F_CONST;
        return rm < 7;
    case 0x0f:
        i->op = rm == 2 ? F_SQRT : rm == 4 ? F_RNDINT : rm == 6 ? F_SIN : F_COS;
        return rm == 2 || rm == 4 || rm >= 6;
    case 0x3d: /* fucomip */
    case 0x3e: /* fcomip */
        i->pops = 1;
        /* fall through */
    case 0x1d:
    case 0x1e:
        i->op = F_COMI;
        return true;
    case 0x10 ... 0x13:
    case 0x18 ... 0x1b: {
        static const uint8_t cond[4] = { 2, 4, 6, 10 };

        i->op = F_CMOV;
        i->cond = cond[op & 3] + (op >> 3 & 1);
        return true;
    }
    case 0x1c:
        i->op = F_CLEX;
        return rm == 2;
    case 0x38:
        i->pops = 1;
        /* fall through */
    case 0x28:
        i->op = F_FREE;
        return true;
    case 0x3c:
        i->kind = K_FNSTSW;
        i->d = O_REG;
        i->dr = R_EAX;
        i->sz = 1;
        return rm == 0;
    }
    return false;
}

/* A right operand @i->vs or memory of @msz; returns the other register field */
static int modrm_vec(Reader *r, Insn *i, bool mmx, int msz)
{
    uint8_t reg = 0;
    int x = modrm(r, i, &i->s, &reg);

    i->vs = reg + (mmx ? 8 : 0);
    i->sz = msz;
    if (i->s == O_REG) {
        i->s = O_NONE;
    }
    if (mmx) {
        i->mmx = true;
    } else {
        i->xmm = true;
    }
    return x;
}

/* For those that write to memory, or the register there */
static void to_mem(Insn *i, int from)
{
    if (i->s == O_MEM) {
        i->s = O_NONE;
        i->d = O_MEM;
    } else {
        i->vd = i->vs;
    }
    i->vs = from;
}

/* d = d neon s, on MMX registers; 0 if @op is not that simple */
static uint32_t mmx_op3(int op)
{
    static const uint32_t neon[256] = {
        [0x60] = 0x0e003800, [0x61] = 0x0e403800,
        [0x62] = 0x0e803800, /* zip1 */
        [0x64] = 0x0e203400, [0x65] = 0x0e603400,
        [0x66] = 0x0ea03400, /* cmgt */
        [0x68] = 0x0e007800, [0x69] = 0x0e407800,
        [0x6a] = 0x0e807800, /* zip2 */
        [0x74] = 0x2e208c00, [0x75] = 0x2e608c00,
        [0x76] = 0x2ea08c00, /* cmeq */
        [0xd5] = 0x0e609c00, /* mul */
        [0xd8] = 0x2e202c00, [0xd9] = 0x2e602c00, /* uqsub */
        [0xda] = 0x2e206c00, /* umin */
        [0xdb] = 0x0e201c00, /* and */
        [0xdc] = 0x2e200c00, [0xdd] = 0x2e600c00, /* uqadd */
        [0xde] = 0x2e206400, /* umax */
        [0xe0] = 0x2e201400, [0xe3] = 0x2e601400, /* urhadd */
        [0xe8] = 0x0e202c00, [0xe9] = 0x0e602c00, /* sqsub */
        [0xea] = 0x0e606c00, /* smin */
        [0xeb] = 0x0ea01c00, /* orr */
        [0xec] = 0x0e200c00, [0xed] = 0x0e600c00, /* sqadd */
        [0xee] = 0x0e606400, /* smax */
        [0xef] = 0x2e201c00, /* eor */
        [0xf8] = 0x2e208400, [0xf9] = 0x2e608400,
        [0xfa] = 0x2ea08400, /* sub */
        [0xfc] = 0x0e208400, [0xfd] = 0x0e608400,
        [0xfe] = 0x0ea08400, /* add */
    };

    return neon[op];
}

/* 0x71 to 0x73: shifts by an immediate. Too far is 0, or all sign bits. */
static bool decode_shift(Reader *r, Insn *i, int op)
{
    int width = op == 0x71 ? 16 : op == 0x72 ? 32 : 64;
    int x = modrm_vec(r, i, true, 3), n = rd8(r);

    i->vd = i->vs;
    i->op = V_SHIFTI;
    if (i->s == O_MEM || (x != 2 && x != 6 && (x != 4 || width == 64))) {
        return false;
    }
    if (x == 4) {
        n = MIN(n, width - 1);
    } else if (n >= width) {
        i->op = V_ZERO;
        return true;
    }
    if (!n) {
        i->op = V_MOV;
    }
    /* shl, ushr, sshr; the ones for 64 bits are for scalars */
    i->neon = x == 6 ? 0x0f005400 : x == 2 ? 0x2f000400 : 0x0f000400;
    if (width == 64) {
        i->neon |= 0x50000000;
    }
    i->neon |= (x == 6 ? width + n : 2 * width - n) << 16;
    return true;
}

/* SSE and MMX as the Pentium III has them. @rep: prefix f3 */
static bool decode_vec(Reader *r, Insn *i, int op, bool rep)
{
    static const uint32_t math[16] = {
        [0x8] = 0x4e20d400, /* fadd */
        [0x9] = 0x6e20dc00, /* fmul */
        [0xc] = 0x4ea0d400, /* fsub */
        [0xe] = 0x6e20fc00, /* fdiv */
    };
    uint8_t type, reg;
    int x;

    i->kind = K_VEC;
    if (rep && op != 0x10 && op != 0x11 && op != 0x2a && op != 0x2c &&
        op != 0x2d && (op < 0x51 || op > 0x53) && (op < 0x58 || op > 0x5f) &&
        op != 0xc2) {
        return false;
    }
    if (mmx_op3(op)) {
        i->op = V_OP3;
        i->neon = mmx_op3(op);
        /* The lower half is all that punpckl needs */
        i->vd = modrm_vec(r, i, true, op >= 0x60 && op <= 0x62 ? 2 : 3) + 8;
        if (op == 0xef && i->s != O_MEM && i->vd == i->vs) {
            i->op = V_ZERO;
        }
        return true;
    }

    switch (op) {
    case 0x10: /* movups, movss */
    case 0x28: /* movaps */
        i->vd = modrm_vec(r, i, false, rep ? 2 : 4);
        i->op = i->s == O_MEM ? V_LOAD : rep ? V_MOVLOW : V_MOV;
        i->aligned = op == 0x28;
        return true;
    case 0x11:
    case 0x29:
    case 0x2b: /* movntps */
        to_mem(i, modrm_vec(r, i, false, rep ? 2 : 4));
        i->op = i->d == O_MEM ? V_STORE : rep ? V_MOVLOW : V_MOV;
        i->aligned = op != 0x11;
        i->nt = op == 0x2b;
        return i->d == O_MEM || op != 0x2b;
    case 0x12: /* movlps, movhlps */
    case 0x16: /* movhps, movlhps */
        i->vd = modrm_vec(r, i, false, 3);
        i->op = op == 0x12 ? (i->s == O_MEM ? V_LOADL : V_MOVHL) :
                             (i->s == O_MEM ? V_LOADH : V_MOVLH);
        return true;
    case 0x13:
    case 0x17:
        to_mem(i, modrm_vec(r, i, false, 3));
        i->op = op == 0x13 ? V_STORE : V_STOREH;
        return i->d == O_MEM;
    case 0x14: /* unpcklps */
    case 0x15: /* unpckhps */
        i->op = V_OP3;
        i->neon = op == 0x14 ? 0x4e803800 : 0x4e807800; /* zip1, zip2 */
        break;
    case 0x2a: /* cvtsi2ss, cvtpi2ps */
        i->rounds = true;
        if (rep) {
            i->op = V_CVTSI2SS;
            i->vd = modrm(r, i, &i->s, &i->sr);
            i->sz = 2;
        } else {
            i->op = V_CVTPI2PS;
            i->vd = modrm_vec(r, i, true, 3);
        }
        i->xmm = true;
        return true;
    case 0x2c: /* cvttss2si, cvttps2pi */
    case 0x2d: /* cvtss2si, cvtps2pi */
        i->trunc = op == 0x2c;
        i->rounds = !i->trunc;
        x = modrm_vec(r, i, false, rep ? 2 : 3);
        if (rep) {
            i->op = V_CVTSS2SI;
            i->d = O_REG;
            i->dr = x;
        } else {
            i->op = V_CVTPS2PI;
            i->vd = x + 8;
            i->mmx = true;
        }
        return true;
    case 0x2e: /* ucomiss */
    case 0x2f: /* comiss */
        i->kind = K_COMIS;
        i->vd = modrm_vec(r, i, false, 2);
        return true;
    case 0x50:
        i->op = V_MOVMSKPS;
        i->d = O_REG;
        i->dr = modrm_vec(r, i, false, 2);
        return i->s != O_MEM;
    case 0x51:
    case 0x52:
    case 0x53:
        i->op = op == 0x51 ? V_SQRT : op == 0x52 ? V_RSQRT : V_RCP;
        i->rounds = true;
        break;
    case 0x54: /* andps */
    case 0x55: /* andnps */
    case 0x56: /* orps */
    case 0x57: /* xorps */
        i->op = op == 0x55 ? V_OP3R : V_OP3;
        i->neon = op == 0x54 ? 0x4e201c00 :
                  op == 0x55 ? 0x4e601c00 : /* bic */
                  op == 0x56 ? 0x4ea01c00 :
                               0x6e201c00;
        break;
    case 0x58:
    case 0x59:
    case 0x5c:
    case 0x5e:
        i->op = V_OP3;
        i->neon = math[op & 15];
        i->rounds = true;
        break;
    case 0x5d:
    case 0x5f:
        i->op = op == 0x5d ? V_MIN : V_MAX;
        break;
    case 0xc2:
        i->op = V_CMP;
        break;
    case 0xc6:
        i->op = V_SHUFPS;
        break;
    case 0x63: /* packsswb */
    case 0x67: /* packuswb */
    case 0x6b: /* packssdw */
        i->op = V_PACK;
        i->neon = op == 0x63 ? 0x0e214800 :
                  op == 0x67 ? 0x2e212800 :
                               0x0e614800;
        i->vd = modrm_vec(r, i, true, 3) + 8;
        return true;
    case 0x6e: /* movd */
    case 0x7e:
        i->mmx = true;
        i->sz = 2;
        x = modrm(r, i, &type, &reg) + 8;
        if (op == 0x6e) {
            i->op = type == O_MEM ? V_LOAD : V_FROMGEN;
            i->vd = x;
            i->s = type;
            i->sr = reg;
        } else {
            i->op = type == O_MEM ? V_STORE : V_TOGEN;
            i->vs = x;
            i->d = type;
            i->dr = reg;
        }
        return true;
    case 0x6f: /* movq */
        i->vd = modrm_vec(r, i, true, 3) + 8;
        i->op = i->s == O_MEM ? V_LOAD : V_MOV;
        return true;
    case 0x7f:
    case 0xe7: /* movntq */
        to_mem(i, modrm_vec(r, i, true, 3) + 8);
        i->op = i->d == O_MEM ? V_STORE : V_MOV;
        i->nt = op == 0xe7;
        return i->d == O_MEM || op == 0x7f;
    case 0x70:
        i->op = V_PSHUFW;
        i->vd = modrm_vec(r, i, true, 3) + 8;
        i->imm = rd8(r);
        return true;
    case 0x71:
    case 0x72:
    case 0x73:
        return decode_shift(r, i, op);
    case 0xc4:
        i->op = V_PINSRW;
        i->mmx = true;
        i->vd = modrm(r, i, &i->s, &i->sr) + 8;
        i->sz = 1;
        i->imm = rd8(r) & 3;
        return true;
    case 0xc5:
        i->op = V_PEXTRW;
        i->d = O_REG;
        i->dr = modrm_vec(r, i, true, 2);
        i->imm = rd8(r) & 3;
        return i->s != O_MEM;
    case 0xd7:
        i->op = V_PMOVMSKB;
        i->d = O_REG;
        i->dr = modrm_vec(r, i, true, 2);
        return i->s != O_MEM;
    case 0xd1 ... 0xd3: /* psrlw, psrld, psrlq */
    case 0xe1 ... 0xe2: /* psraw, psrad */
    case 0xf1 ... 0xf3: /* psllw, pslld, psllq */
        i->op = V_SHIFTR;
        i->vd = modrm_vec(r, i, true, 3) + 8;
        /* sshl or ushl; the one for 64 bits is for scalars */
        i->neon = (op >> 4 == 0xe ? 0x0e204400 : 0x2e204400) | (op & 3) << 22 |
                  ((op & 3) == 3 ? 0x50000000 : 0);
        i->sign = op >> 4 != 0xf; /* to the right */
        return true;
    case 0xdf: /* pandn */
        i->op = V_OP3R;
        i->neon = 0x0e601c00; /* bic */
        i->vd = modrm_vec(r, i, true, 3) + 8;
        return true;
    case 0xe4: /* pmulhuw */
    case 0xe5: /* pmulhw */
    case 0xf5: /* pmaddwd */
        i->op = op == 0xf5 ? V_MADD : V_MULH;
        i->neon = op == 0xe4 ? 0x2e60c000 : 0x0e60c000; /* umull, smull */
        i->vd = modrm_vec(r, i, true, 3) + 8;
        return true;
    case 0xf6:
        i->op = V_SAD;
        i->vd = modrm_vec(r, i, true, 3) + 8;
        return true;
    default:
        return false;
    }

    /* For one or four floats */
    i->low = rep;
    i->vd = modrm_vec(r, i, false, rep ? 2 : 4);
    /* unpck*ps, the logic ones and shufps are not checked in QEMU either */
    i->aligned =
        !rep && (op & 0xfe) != 0x14 && (op & 0xfc) != 0x54 && op != 0xc6;
    if (op == 0x57 && i->s != O_MEM && i->vd == i->vs) {
        i->op = V_ZERO;
    }
    if (op == 0xc2 || op == 0xc6) {
        i->imm = rd8(r);
    }
    return true;
}

static bool decode_0f(Reader *r, Insn *i, int osz, bool rep)
{
    int op = rd8(r);

    if (rep) {
        return osz == 2 && decode_vec(r, i, op, true);
    }
    switch (op) {
    case 0x18: /* prefetch */
        i->kind = K_NOP;
        modrm(r, i, &i->s, &i->sr);
        if (i->s != O_MEM) {
            return false;
        }
        i->s = O_NONE;
        return osz == 2;
    case 0x77:
        i->kind = K_EMMS;
        return osz == 2;
    case 0xae:
        i->kind = K_SFENCE;
        return osz == 2 && rd8(r) == 0xf8;
    case 0x40 ... 0x4f:
        i->kind = K_CMOV;
        i->cond = op & 15;
        i->sz = osz;
        i->d = O_REG;
        i->dr = modrm(r, i, &i->s, &i->sr);
        return osz == 2;
    case 0x80 ... 0x8f:
        i->kind = K_JCC;
        i->cond = op & 15;
        i->imm = rd32(r);
        return osz == 2;
    case 0x90 ... 0x9f:
        i->kind = K_SETCC;
        i->cond = op & 15;
        i->sz = 0;
        modrm(r, i, &i->d, &i->dr);
        return true;
    case 0xaf:
        i->kind = K_IMUL;
        i->sz = osz;
        i->d = O_REG;
        i->dr = modrm(r, i, &i->s, &i->sr);
        i->op = 2;
        return osz == 2;
    case 0xb6:
    case 0xb7:
    case 0xbe:
    case 0xbf:
        i->kind = K_MOVX;
        i->ssz = op & 1;
        i->sign = op & 8;
        i->sz = osz;
        i->d = O_REG;
        i->dr = modrm(r, i, &i->s, &i->sr);
        return osz == 2;
    }
    return osz == 2 && decode_vec(r, i, op, false);
}

/* False: not one of ours */
static bool decode_one(Reader *r, Insn *i)
{
    int osz = 2, op, x;
    bool rep = false;

    i->m.base = i->m.index = -1;
    for (;;) {
        op = rd8(r);
        if (op == 0x66) {
            osz = 1;
        } else if (op == 0x64) {
            i->m.fs = true;
        } else if (op == 0xf3) {
            rep = true;
        } else if (op != 0x26 && op != 0x2e && op != 0x36 && op != 0x3e) {
            break; /* those segments are flat here */
        }
        if (r->bad) {
            return false;
        }
    }
    i->sz = op & 1 ? osz : 0;
    if (rep && op != 0x0f && (op & 0xfe) != 0xa4 && (op & 0xfe) != 0xaa) {
        return false;
    }

    switch (op) {
    case 0x0f:
        return decode_0f(r, i, osz, rep);
    case 0x00 ... 0x05:
    case 0x08 ... 0x0d:
    case 0x10 ... 0x15:
    case 0x18 ... 0x1d:
    case 0x20 ... 0x25:
    case 0x28 ... 0x2d:
    case 0x30 ... 0x35:
    case 0x38 ... 0x3d:
        i->kind = K_ALU;
        i->op = op >> 3;
        switch (op & 7) {
        case 0:
        case 1:
            i->s = O_REG;
            i->sr = modrm(r, i, &i->d, &i->dr);
            break;
        case 2:
        case 3:
            i->d = O_REG;
            i->dr = modrm(r, i, &i->s, &i->sr);
            break;
        default:
            i->d = O_REG;
            i->dr = 0;
            i->s = O_IMM;
            i->imm = rdz(r, i->sz);
        }
        return i->sz == 2 || (i->op != ALU_ADC && i->op != ALU_SBB);
    case 0x40 ... 0x4f:
        i->kind = op < 0x48 ? K_INC : K_DEC;
        i->sz = osz;
        i->d = O_REG;
        i->dr = op & 7;
        return true;
    case 0x50 ... 0x57:
        i->kind = K_PUSH;
        i->sz = osz;
        i->s = O_REG;
        i->sr = op & 7;
        return osz == 2;
    case 0x58 ... 0x5f:
        i->kind = K_POP;
        i->sz = osz;
        i->d = O_REG;
        i->dr = op & 7;
        return osz == 2;
    case 0x68:
    case 0x6a:
        i->kind = K_PUSH;
        i->sz = osz;
        i->s = O_IMM;
        i->imm = op == 0x68 ? rd32(r) : rd8s(r);
        return osz == 2;
    case 0x69:
    case 0x6b:
        i->kind = K_IMUL;
        i->sz = osz;
        i->d = O_REG;
        i->dr = modrm(r, i, &i->s, &i->sr);
        i->op = 3;
        i->imm = op == 0x69 ? rd32(r) : rd8s(r);
        return osz == 2;
    case 0x70 ... 0x7f:
        i->kind = K_JCC;
        i->cond = op & 15;
        i->imm = rd8s(r);
        return osz == 2;
    case 0x80:
    case 0x81:
    case 0x83:
        i->kind = K_ALU;
        i->op = modrm(r, i, &i->d, &i->dr);
        i->s = O_IMM;
        i->imm = op == 0x81 ? rdz(r, i->sz) : rd8s(r);
        return i->sz == 2 || (i->op != ALU_ADC && i->op != ALU_SBB);
    case 0x84:
    case 0x85:
        i->kind = K_TEST;
        i->s = O_REG;
        i->sr = modrm(r, i, &i->d, &i->dr);
        return true;
    case 0x87:
        i->kind = K_XCHG;
        i->s = O_REG;
        i->sr = modrm(r, i, &i->d, &i->dr);
        return i->d == O_REG && osz == 2;
    case 0x88:
    case 0x89:
        i->kind = K_MOV;
        i->s = O_REG;
        i->sr = modrm(r, i, &i->d, &i->dr);
        return true;
    case 0x8a:
    case 0x8b:
        i->kind = K_MOV;
        i->d = O_REG;
        i->dr = modrm(r, i, &i->s, &i->sr);
        return true;
    case 0x8d:
        i->kind = K_LEA;
        i->d = O_REG;
        i->dr = modrm(r, i, &i->s, &i->sr);
        i->m.fs = false;
        return i->s == O_MEM && osz == 2;
    case 0x90:
        i->kind = K_NOP;
        return true;
    case 0x91 ... 0x97:
        i->kind = K_XCHG;
        i->sz = osz;
        i->s = O_REG;
        i->sr = op & 7;
        i->d = O_REG;
        i->dr = 0;
        return osz == 2;
    case 0x98:
        i->kind = K_CWDE;
        return osz == 2;
    case 0x99:
        i->kind = K_CDQ;
        return osz == 2;
    case 0xa0 ... 0xa3:
        i->kind = K_MOV;
        i->m.disp = rd32(r);
        i->d = op < 0xa2 ? O_REG : O_MEM;
        i->s = op < 0xa2 ? O_MEM : O_REG;
        return true;
    case 0xa4:
    case 0xa5:
    case 0xaa:
    case 0xab:
    case 0xac:
    case 0xad:
        i->kind = rep ? K_REP : K_STR;
        i->op = op < 0xa8 ? STR_MOVS : op < 0xac ? STR_STOS : STR_LODS;
        return !i->m.fs;
    case 0xa8:
    case 0xa9:
        i->kind = K_TEST;
        i->d = O_REG;
        i->dr = 0;
        i->s = O_IMM;
        i->imm = rdz(r, i->sz);
        return true;
    case 0xb0 ... 0xbf:
        i->kind = K_MOV;
        i->sz = op < 0xb8 ? 0 : osz;
        i->d = O_REG;
        i->dr = op & 7;
        i->s = O_IMM;
        i->imm = rdz(r, i->sz);
        return true;
    case 0xc0:
    case 0xc1:
    case 0xd0:
    case 0xd1:
    case 0xd2:
    case 0xd3:
        i->kind = K_SHIFT;
        i->op = modrm(r, i, &i->d, &i->dr);
        i->by_cl = (op & 0xfe) == 0xd2;
        i->imm = (op < 0xd0 ? rd8(r) : 1) & 31;
        if (!i->by_cl && !i->imm) {
            return false;
        }
        return i->op == SH_SHL || i->op == SH_SHR || i->op == SH_SAR;
    case 0xc2:
        i->kind = K_RET;
        i->imm = rd16(r);
        return osz == 2;
    case 0xc3:
        i->kind = K_RET;
        return osz == 2;
    case 0xc6:
    case 0xc7:
        i->kind = K_MOV;
        x = modrm(r, i, &i->d, &i->dr);
        i->s = O_IMM;
        i->imm = rdz(r, i->sz);
        return x == 0;
    case 0xc9:
        i->kind = K_LEAVE;
        return osz == 2;
    case 0xe8:
        i->kind = K_CALL;
        i->imm = rd32(r);
        return osz == 2;
    case 0xe9:
        i->kind = K_JMP;
        i->imm = rd32(r);
        return osz == 2;
    case 0xeb:
        i->kind = K_JMP;
        i->imm = rd8s(r);
        return osz == 2;
    case 0xd8 ... 0xdf:
        return osz == 2 && decode_fp(r, i, op);
    case 0x9b:
        i->kind = K_FWAIT;
        return true;
    case 0xfc:
        i->kind = K_CLD;
        return true;
    case 0xf6:
    case 0xf7:
        x = modrm(r, i, &i->d, &i->dr);
        switch (x) {
        case 0:
            i->kind = K_TEST;
            i->s = O_IMM;
            i->imm = rdz(r, i->sz);
            return true;
        case 2:
        case 3:
            i->kind = x == 2 ? K_NOT : K_NEG;
            return true;
        case 4:
        case 5:
            /* EDX:EAX = EAX * operand */
            i->kind = K_MULHI;
            i->sign = x == 5;
            i->s = i->d;
            i->sr = i->dr;
            i->d = O_NONE;
            return i->sz == 2;
        case 6:
        case 7:
            i->kind = K_DIV;
            i->sign = x == 7;
            i->s = i->d;
            i->sr = i->dr;
            i->d = O_NONE;
            return i->sz == 2;
        }
        return false;
    case 0xfe:
    case 0xff:
        x = modrm(r, i, &i->d, &i->dr);
        if (x < 2) {
            i->kind = x ? K_DEC : K_INC;
            return true;
        }
        i->s = i->d;
        i->sr = i->dr;
        i->d = O_NONE;
        i->kind = x == 2 ? K_CALLI : x == 4 ? K_JMPI : K_PUSH;
        return op == 0xff && osz == 2 && (x == 2 || x == 4 || x == 6);
    }
    return false;
}

static bool decode(const uint8_t *p, int left, uint32_t pc, Insn *i)
{
    Reader r = { p, MIN(left, 15) };

    memset(i, 0, sizeof(*i));
    if (!decode_one(&r, i) || r.bad) {
        return false;
    }
    i->pc = pc;
    i->len = r.p - p;
    if (i->kind == K_JCC || i->kind == K_JMP || i->kind == K_CALL) {
        i->target = pc + i->len + i->imm;
    }
    return true;
}

/* ---- What instructions read and write ---- */

static uint8_t cond_reads(int cond)
{
    switch (cond & 14) {
    case 2:
        return FC;
    case 6:
        return FALL;
    }
    return FO;
}

/* @live: flags read after it, which some need to know */
static uint8_t flags_read(const Insn *i, uint8_t live)
{
    switch (i->kind) {
    case K_JCC:
    case K_SETCC:
    case K_CMOV:
        return i->fused ? 0 : cond_reads(i->cond);
    case K_FP:
        return i->op != F_CMOV || i->fused ? 0 : cond_reads(i->cond);
    case K_ALU:
        return i->op == ALU_ADC || i->op == ALU_SBB ? FC : 0;
    case K_INC:
    case K_DEC:
        return live & FC;
    case K_SHIFT:
        return i->by_cl ? live : 0; /* unchanged if CL is 0 */
    }
    return 0;
}

static uint8_t flags_written(const Insn *i)
{
    switch (i->kind) {
    case K_ALU:
    case K_TEST:
    case K_NEG:
    case K_IMUL:
    case K_MULHI:
        return FALL;
    case K_INC:
    case K_DEC:
        return FO;
    case K_SHIFT:
        return i->by_cl ? 0 : FALL;
    case K_FP:
        return i->op == F_COMI ? FALL : 0;
    case K_COMIS:
        return FALL;
    }
    return 0;
}

/* What two numbers can be to each other, as a mask */
#define REL_LT 1
#define REL_EQ 2
#define REL_GT 4
#define REL_UO 8

/* The ARM condition after fcmp that is true for just these, + 1; or 0 */
static int fcmp_cond(int rel)
{
    /* EQ, NE, HS, LO, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE */
    static const uint8_t arm[14] = {
        2, 13, 14, 1, 1, 14, 8, 7, 12, 3, 6, 9, 4, 11,
    };

    for (int i = 0; i < 14; i++) {
        if (arm[i] == rel) {
            return i + 1;
        }
    }
    return 0;
}

/* C0, C2 and C3 for each of them, as in AH after fnstsw or in the flags */
static int fcom_codes(int rel)
{
    return rel == REL_LT ? 1 : rel == REL_EQ ? 0x40 : rel == REL_GT ? 0 : 0x45;
}

/* The same for x86 condition @c on flags from fcomi */
static int fcomi_cond(int c)
{
    int taken = 0;

    for (int rel = REL_LT; rel <= REL_UO; rel <<= 1) {
        int f = fcom_codes(rel);
        bool is = (c & 14) == 2 ? f & 1 :
                  (c & 14) == 4 ? f & 0x40 :
                  (c & 14) == 6 ? f & 0x41 :
                                  f & 4;

        taken |= is != (c & 1) ? rel : 0;
    }
    return (c >= 2 && c < 8) || (c & 14) == 10 ? fcmp_cond(taken) : 0;
}

/*
 * The same for jcc @j after fcom, fnstsw ax and test ah,imm (@j[-3] on), the
 * usual way to compare without fcomi. So it need not go through the codes.
 */
static int fcom_test_cond(const Insn *j)
{
    const Insn *t = j - 1, *sw = j - 2, *com = j - 3;
    int taken = 0;

    if (j->kind != K_JCC || t->kind != K_TEST || t->sz || t->d != O_REG ||
        t->dr != 4 || t->s != O_IMM || (t->imm & 0xff & ~0x45) ||
        sw->kind != K_FNSTSW || sw->d != O_REG || com->kind != K_FP ||
        (com->op != F_COM && com->op != F_TST) ||
        ((j->cond & 14) != 4 && (j->cond & 14) != 10)) {
        return 0;
    }
    for (int rel = REL_LT; rel <= REL_UO; rel <<= 1) {
        int v = fcom_codes(rel) & t->imm;
        bool is = (j->cond & 14) == 4 ? !v : !(ctpop32(v) & 1);

        taken |= is != (j->cond & 1) ? rel : 0;
    }
    return fcmp_cond(taken);
}

/* Whether @c can use the NZCV that @p leaves */
static bool can_fuse(const Insn *p, int c)
{
    if (p->kind == K_FP || p->kind == K_COMIS) {
        return (p->kind == K_COMIS || p->op == F_COMI) && fcomi_cond(c);
    }
    if ((c & 14) == 10) {
        return !p->nzcv &&
               (p->kind == K_TEST ||
                (p->kind == K_ALU &&
                 (p->op == ALU_AND || p->op == ALU_OR || p->op == ALU_XOR)));
    }
    if (p->parity) {
        return false;
    }
    switch (p->kind) {
    case K_TEST:
    case K_NEG:
        return true;
    case K_ALU:
        return p->op == ALU_ADD ? (c & 14) != 6 :
                                  p->op != ALU_ADC && p->op != ALU_SBB;
    case K_INC:
    case K_DEC:
        return !(cond_reads(c) & FC);
    case K_SHIFT:
        return !p->by_cl && ((c & 14) == 4 || (c & 14) == 8);
    }
    return false;
}

/* Guest registers it changes, as a mask */
static uint8_t regs_written(const Insn *i)
{
    uint8_t d = i->d != O_REG ?
                    0 :
                    1 << (i->sz == 0 && i->kind != K_MOVX ? i->dr & 3 : i->dr);

    switch (i->kind) {
    case K_NOP:
    case K_TEST:
    case K_JCC:
    case K_JMP:
    case K_JMPI:
        return 0;
    case K_ALU:
        return i->op == ALU_CMP ? 0 : d;
    case K_PUSH:
    case K_CALL:
    case K_RET:
    case K_CALLI:
        return 1 << R_ESP;
    case K_POP:
        return d | 1 << R_ESP;
    case K_XCHG:
        return d | 1 << i->sr;
    case K_MULHI:
    case K_DIV:
        return 1 << R_EAX | 1 << R_EDX;
    case K_CDQ:
        return 1 << R_EDX;
    case K_CWDE:
        return 1 << R_EAX;
    case K_LEAVE:
        return 1 << R_ESP | 1 << R_EBP;
    case K_STR:
    case K_REP:
        return (i->op != STR_LODS ? 1 << R_EDI : 1 << R_EAX) |
               (i->op != STR_STOS ? 1 << R_ESI : 0) |
               (i->kind == K_REP ? 1 << R_ECX : 0);
    }
    return d;
}

/* ---- Translator state ---- */

/* A register as "what @base was at the start of the block, plus @off" */
typedef struct Sym {
    int8_t base; /* -1: unknown */
    uint32_t off;
} Sym;

typedef struct Region {
    int8_t base;
    int32_t lo, hi;
    bool wr;
    bool aligned; /* base + align has to be a multiple of 16 */
    int32_t align;
    int uses;
} Region;

enum { SLOW_LD, SLOW_ST, SLOW_RMW, SLOW_DIV, SLOW_FWAIT, SLOW_REP };

typedef struct Slow {
    uint8_t what, sz, rt, ra;
    bool sign;
    bool aligned; /* as Insn's */
    bool checked; /* not here because of the alignment */
    uint8_t insn;
    uint32_t *from, *access, *back;
} Slow;

/* fpstt, and what of the x87, SSE and MMX state is not in env yet */
typedef struct FpState {
    uint8_t top, env_top;
    uint8_t tags, tag_values; /* fptags[] to store, and what */
    bool mmx; /* top is 0 and all are in use, as MMX leaves it */
    /* By number of Insn's vd */
    uint16_t vec_loaded; /* is in its register */
    uint16_t vec_changed; /* is not in env yet */
} FpState;

#define MAX_SLOW (MAX_INSNS * 6)
#define CC_UNKNOWN -1

typedef struct DC {
    uint32_t *p;
    TranslationBlock *tb;
    uint32_t pc0;
    const uint8_t *code;
    Insn in[MAX_INSNS];
    int n;
    uint32_t next_pc; /* behind the last instruction */

    Region rg[2];
    bool hot; /* writing the copy with the shared checks */
    Sym sym[8];
    int cc; /* cc_op in w11, if known */
    int cur; /* instruction being written */
    uint32_t *start[MAX_INSNS]; /* of the only copy, or the first */
    uint32_t *again[MAX_INSNS + 1]; /* of the copy that checks everything */

    Slow slow[MAX_SLOW];
    int nslow;
    uint32_t *exit_at[2]; /* the fast jumps */
    uint32_t exit_pc[2];
    uint32_t *exitreq, *lookup;
    uint32_t *spin_at, *spin_back;
    bool light;

    /* x87 */
    uint32_t fp_key; /* state at the start (IOS_FP_*) */
    bool dbl; /* registers are double, not float */
    bool has_fp; /* any x87, SSE or MMX instruction */
    bool x87, mmx; /* works on the registers of ... */
    bool sse; /* the CPU has it, and MMX */
    bool fp_regs; /* registers are in d8-d15 behind the start */
    FpState fp; /* at this point */
    FpState fp_at[MAX_INSNS]; /* in the first copy, before each instruction */

    /* For tcg_ctx: its own is only as large as the last block of TCG needed */
    uint64_t insn_data[MAX_INSNS * INSN_START_WORDS];
} DC;

static DC dc_state;

/*
 * Lookup cache for returns and indirect jumps: fast entries of direct blocks,
 * then normal entries of all others.
 */
#define LOOKUP_BITS 12
typedef struct LookupEntry {
    uint64_t key; /* lookup_key() */
    const void *entry;
} LookupEntry;
static LookupEntry lookup_cache[2][1 << LOOKUP_BITS] QEMU_ALIGNED(16);
static bool lookup_cache_used;

/* Shared code, as addresses to run */
static struct {
    /* [4]: 16 bytes, [5]: aligned */
    const void *ld[6], *st[6], *rep[2][3], *cc, *spin, *miss, *div, *fp_regs,
        *fp_mem, *fldcw, *fwait, *sin, *cos;
} thunk;
static bool have_thunks;

/*
 * All that tells blocks apart. The x87 state goes to bits of the flags that are
 * 0 where direct blocks run (see ios_direct_translate).
 */
static uint64_t lookup_key(uint32_t pc, uint32_t flags, uint32_t fp_key)
{
    QEMU_BUILD_BUG_ON(HF_CPL_MASK != 3 || HF_INHIBIT_IRQ_MASK != 8 ||
                      HF_ADDSEG_MASK != 0x40 || HF_TF_MASK != 0x100 ||
                      HF_RF_MASK != 0x10000 || HF_VM_MASK != 0x20000);
    flags |= (fp_key & 3) | (fp_key & 4) << 1 | (fp_key & 8) << 3 |
             (fp_key & 0x10) << 4 | (fp_key & 0x60) << 11;
    return pc | (uint64_t)flags << 32;
}

/*
 * The x87 state is part of it, from bit 32 of the key on: the same code runs in
 * several of them (see x86_tb_state).
 */
static unsigned int lookup_index(uint64_t key)
{
    return (key ^ key >> 10 ^ key >> 27) & ((1 << LOOKUP_BITS) - 1);
}

/* ---- ARM64 instructions ---- */

enum { WZR = 31, SP = 31 };
enum {
    W_ENV = 19,
    W_G0 = 20,
    W_DST = 9,
    W_SRC = 10,
    W_OP = 11,
    W_WMAP = 12,
    W_RG0 = 13,
    W_LOOK = 15,
    W_RMAP = 28,
    /* Temporaries */
    T_A = 1,
    T_V = 2,
    T_B = 3,
    T_R = 4,
    T_X = 5,
    T_C = 6,
    T_K = 7,
};
enum { EQ, NE, HS, LO, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE };

static int G(int r)
{
    return W_G0 + r;
}

static void w(DC *c, uint32_t insn)
{
    *c->p++ = insn;
}

/* rd = rn <op> (rm << sh) */
enum {
    ADD = 0x0b000000,
    SUB = 0x4b000000,
    ADDS = 0x2b000000,
    SUBS = 0x6b000000,
    AND = 0x0a000000,
    ORR = 0x2a000000,
    EOR = 0x4a000000,
    ANDS = 0x6a000000,
    ORN = 0x2a200000,
    X = 0x80000000u,
};

static void rrr(DC *c, uint32_t op, int rd, int rn, int rm, int sh)
{
    w(c, op | rm << 16 | sh << 10 | rn << 5 | rd);
}

static void mov(DC *c, int rd, int rm)
{
    if (rd != rm) {
        rrr(c, ORR, rd, WZR, rm, 0);
    }
}

static void movi(DC *c, int rd, uint32_t v)
{
    if (!(v >> 16)) {
        w(c, 0x52800000 | v << 5 | rd);
    } else if (!(v & 0xffff)) {
        w(c, 0x52a00000 | v >> 16 << 5 | rd);
    } else if (!(~v >> 16)) {
        w(c, 0x12800000 | (~v & 0xffff) << 5 | rd);
    } else if (!(~v & 0xffff)) {
        w(c, 0x12a00000 | ~v >> 16 << 5 | rd);
    } else {
        w(c, 0x52800000 | (v & 0xffff) << 5 | rd);
        w(c, 0x72a00000 | v >> 16 << 5 | rd);
    }
}

static void movi64(DC *c, int rd, uint64_t v)
{
    bool first = true;

    for (int i = 0; i < 4; i++) {
        uint32_t part = v >> (16 * i) & 0xffff;

        if (part || (i == 3 && first)) {
            w(c, (first ? 0xd2800000 : 0xf2800000) | i << 21 | part << 5 | rd);
            first = false;
        }
    }
}

/* rd = rn + v; @s sets NZCV */
static void addi(DC *c, int rd, int rn, uint32_t v, bool s)
{
    uint32_t op = s ? 0x31000000 : 0x11000000;

    if (!v && !s) {
        mov(c, rd, rn);
        return;
    }
    if (-v < v) {
        op ^= 0x40000000;
        v = -v;
    }
    if (v < 0x1000) {
        w(c, op | v << 10 | rn << 5 | rd);
    } else if (!(v & 0xfff) && v < 0x1000000) {
        w(c, op | 1 << 22 | v >> 12 << 10 | rn << 5 | rd);
    } else if (!s && v < 0x1000000) {
        w(c, op | 1 << 22 | v >> 12 << 10 | rn << 5 | rd);
        w(c, op | (v & 0xfff) << 10 | rd << 5 | rd);
    } else {
        movi(c, T_K, v);
        rrr(c, op & 0x40000000 ? (s ? SUBS : SUB) : (s ? ADDS : ADD), rd, rn,
            T_K, 0);
    }
}

/* rd = rn - v with NZCV, where v = 0 has to mean "no borrow" */
static void subsi(DC *c, int rd, int rn, uint32_t v)
{
    if (!v && rn != WZR) {
        w(c, 0x71000000 | rn << 5 | rd);
    } else if (!v) {
        rrr(c, SUBS, rd, WZR, WZR, 0);
    } else if (v == 0x80000000) {
        /* Its negative is the same number, which overflows differently */
        movi(c, T_K, v);
        rrr(c, SUBS, rd, rn, T_K, 0);
    } else {
        addi(c, rd, rn, -v, true);
    }
}

static bool logic_imm(uint32_t v, uint32_t *enc)
{
    if (!v || !~v) {
        return false;
    }
    for (int size = 2; size <= 32; size *= 2) {
        uint32_t mask = size == 32 ? ~0u : (1u << size) - 1, e = v & mask;
        bool rep = true;
        int ones = ctpop32(e);

        for (int i = size; i < 32; i += size) {
            rep &= (v >> i & mask) == e;
        }
        if (!rep || !ones || ones == size) {
            continue;
        }
        for (int rot = 0; rot < size; rot++) {
            /* e == ones low bits, rotated right by rot? */
            uint32_t run = (1ull << ones) - 1;
            uint32_t x = rot ? (run >> rot | run << (size - rot)) & mask : run;

            if (x == e) {
                uint32_t imms = (~(size * 2 - 1) & 0x3f) | (ones - 1);

                *enc = rot << 16 | (imms & 0x3f) << 10;
                return true;
            }
        }
        return false;
    }
    return false;
}

/* rd = rn <AND|ORR|EOR|ANDS> v */
static void logici(DC *c, uint32_t op, int rd, int rn, uint32_t v)
{
    uint32_t enc;

    if (logic_imm(v, &enc) && !(rd == WZR && op != ANDS)) {
        w(c, (op & 0x60000000) | 0x12000000 | enc | rn << 5 | rd);
    } else {
        movi(c, T_K, v);
        rrr(c, op, rd, rn, T_K, 0);
    }
}

static void ubfx(DC *c, int rd, int rn, int lsb, int width)
{
    w(c, 0x53000000 | lsb << 16 | (lsb + width - 1) << 10 | rn << 5 | rd);
}

static void sbfx(DC *c, int rd, int rn, int lsb, int width)
{
    w(c, 0x13000000 | lsb << 16 | (lsb + width - 1) << 10 | rn << 5 | rd);
}

static void bfi(DC *c, int rd, int rn, int lsb, int width)
{
    w(c, 0x33000000 | (-lsb & 31) << 16 | (width - 1) << 10 | rn << 5 | rd);
}

static void lsli(DC *c, int rd, int rn, int n)
{
    w(c, 0x53000000 | (-n & 31) << 16 | (31 - n) << 10 | rn << 5 | rd);
}

static void lsri(DC *c, int rd, int rn, int n)
{
    ubfx(c, rd, rn, n, 32 - n);
}

static void cset(DC *c, int rd, int cond)
{
    w(c, 0x1a800400 | WZR << 16 | (cond ^ 1) << 12 | WZR << 5 | rd);
}

static void csel(DC *c, int rd, int rn, int rm, int cond)
{
    w(c, 0x1a800000 | rm << 16 | cond << 12 | rn << 5 | rd);
}

/* For @rt of the loads and stores below: a floating point register */
#define FP(n) (32 + (n))

static uint32_t ldst_op(bool store, int sz, bool sign, int rt)
{
    if (sz == 4) {
        return 1 << 26 | (store ? 2 : 3) << 22 | (rt & 31);
    }
    return (uint32_t)sz << 30 |
           (store ? 0 :
            sign  ? 3 << 22 :
                    1 << 22) |
           (rt >= FP(0) ? 1 << 26 : 0) | (rt & 31);
}

/* Load or store [xn + off]; sz as in Insn */
static void ldst(DC *c, bool store, int sz, bool sign, int rt, int xn, int off)
{
    uint32_t op = ldst_op(store, sz, sign, rt);

    if (off >= 0 && !(off & ((1 << sz) - 1)) && off >> sz < 0x1000) {
        w(c, 0x39000000 | op | off >> sz << 10 | xn << 5);
    } else {
        g_assert(off >= -256 && off < 256);
        w(c, 0x38000000 | op | (off & 0x1ff) << 12 | xn << 5);
    }
}

/* The same at [xn + zero-extended wm] */
static void ldst_reg(DC *c, bool store, int sz, bool sign, int rt, int xn,
                     int wm)
{
    uint32_t op = ldst_op(store, sz, sign, rt);

    w(c, 0x38204800 | op | wm << 16 | xn << 5);
}

/* The offset field of ldp and stp, which reaches less far than ldst() */
static uint32_t pair_off(bool x, int off)
{
    int n = off / (x ? 8 : 4);

    g_assert(off % (x ? 8 : 4) == 0 && n >= -64 && n < 64);
    return (n & 0x7f) << 15;
}

static void ldp(DC *c, bool x, int a, int b, int xn, int off)
{
    w(c, (x ? 0xa9400000 : 0x29400000) | pair_off(x, off) | b << 10 | xn << 5 |
             a);
}

static void stp(DC *c, bool x, int a, int b, int xn, int off)
{
    w(c, (x ? 0xa9000000 : 0x29000000) | pair_off(x, off) | b << 10 | xn << 5 |
             a);
}

static void ldenv(DC *c, int rt, int off)
{
    ldst(c, false, 2, false, rt, W_ENV, off);
}

static void stenv(DC *c, int rt, int off)
{
    ldst(c, true, 2, false, rt, W_ENV, off);
}

/* vd = vn op vm; the same without vm */
static void v3(DC *c, uint32_t op, int vd, int vn, int vm)
{
    w(c, op | vm << 16 | vn << 5 | vd);
}

static void vmov(DC *c, int vd, int vn)
{
    if (vd != vn) {
        v3(c, 0x4ea01c00, vd, vn, vn); /* orr v.16b */
    }
}

/* vd.s[to] = vn.s[from], or with h or d. @sz as in Insn */
static void vins(DC *c, int sz, int vd, int to, int vn, int from)
{
    w(c, 0x6e000400 | (to << (sz + 1) | 1 << sz) << 16 | (from << sz) << 11 |
             vn << 5 | vd);
}

/* All of vd = vn.s[from], or .h */
static void vdup(DC *c, int sz, int vd, int vn, int from)
{
    w(c, 0x4e000400 | (from << (sz + 1) | 1 << sz) << 16 | vn << 5 | vd);
}

/* fd = fn op fm, on double or float */
enum {
    FADD = 0x1e202800,
    FSUB = 0x1e203800,
    FMUL = 0x1e200800,
    FDIV = 0x1e201800,
    FCMP = 0x1e202000,
    FCMP0 = 0x1e202008,
    FMOV = 0x1e204000,
    FABS = 0x1e20c000,
    FNEG = 0x1e214000,
    FSQRT = 0x1e21c000,
};

static void fp3(DC *c, uint32_t op, bool dbl, int fd, int fn, int fm)
{
    w(c, op | dbl << 22 | fm << 16 | fn << 5 | fd);
}

static void fmov(DC *c, bool dbl, int fd, int fn)
{
    if (fd != fn) {
        fp3(c, FMOV, dbl, fd, fn, 0);
    }
}

/* Float to double, or the opposite */
static void fp_convert(DC *c, bool to_dbl, int fd, int fn)
{
    w(c, (to_dbl ? 0x1e22c000 : 0x1e624000) | fn << 5 | fd);
}

/* Between general and floating point registers, 32 or 64 bits */
static void fmov_from_gen(DC *c, bool dbl, int fd, int rn)
{
    w(c, (dbl ? 0x9e670000 : 0x1e270000) | rn << 5 | fd);
}

static void fmov_to_gen(DC *c, bool dbl, int rd, int fn)
{
    w(c, (dbl ? 0x9e660000 : 0x1e260000) | fn << 5 | rd);
}

enum { B = 0x14000000, BCOND = 0x54000000, CBZX = 0xb4000000 };

/* A branch whose target patch() fills in */
static uint32_t *br_later(DC *c, uint32_t op)
{
    w(c, op);
    return c->p - 1;
}

static void patch(uint32_t *at, const uint32_t *to)
{
    int32_t d = to - at;

    if ((*at & 0x7c000000) == 0x14000000) {
        *at = deposit32(*at, 0, 26, d);
    } else if ((*at & 0x7e000000) == 0x36000000) {
        *at = deposit32(*at, 5, 14, d);
    } else {
        *at = deposit32(*at, 5, 19, d);
    }
}

static void br_to(DC *c, uint32_t op, const uint32_t *to)
{
    patch(br_later(c, op), to);
}

static const void *rx(const void *p)
{
    return tcg_splitwx_to_rx((void *)p);
}

/* Jump or call to an address outside the block; uses x30 or x16 when far */
static void far_branch(DC *c, const void *target, bool link)
{
    intptr_t d = (const uint32_t *)target - (const uint32_t *)rx(c->p);

    if (d == sextract64(d, 0, 26)) {
        w(c, (link ? 0x94000000 : 0x14000000) | (d & 0x3ffffff));
    } else {
        int reg = link ? 30 : 16;

        movi64(c, reg, (uintptr_t)target);
        w(c, (link ? 0xd63f0000 : 0xd61f0000) | reg << 5);
    }
}

/*
 * Landing pad for an indirect jump. Darwin does not map JIT memory as guarded,
 * so this is only for test builds on other systems.
 */
static void bti_j(DC *c)
{
#ifndef CONFIG_DARWIN
    w(c, 0xd503249f);
#endif
}

/* ---- Shared code ---- */

static const void *direct_lookup(CPUX86State *env);
static uint64_t direct_fldcw(CPUX86State *env, uint32_t value);
static G_NORETURN void direct_div_error(CPUX86State *env, uintptr_t ra);
static void direct_rep(CPUX86State *env, uint32_t op, uint32_t sz,
                       uintptr_t ra);

#define ENV(f) offsetof(CPUX86State, f)
#define CPUOFF(f) ((int)offsetof(CPUState, f) - (int)sizeof(CPUState))
/* In the frame of TCG's prologue: its temporaries, unused between blocks */
#define FRAME TCG_STATIC_CALL_ARGS_SIZE

QEMU_BUILD_BUG_ON(ENV(regs) != 0);
QEMU_BUILD_BUG_ON(ENV(cc_src) != ENV(cc_dst) + 4);
QEMU_BUILD_BUG_ON(ENV(cc_op) > 252);
QEMU_BUILD_BUG_ON(ENV(ios_fpd) + 48 > 504);
QEMU_BUILD_BUG_ON(ENV(fptags) % 4);
QEMU_BUILD_BUG_ON(offsetof(CPUX86State, ios_direct_lookup) !=
                  offsetof(CPUX86State, ios_direct_wmap) + 8);

static void spill(DC *c)
{
    for (int i = 0; i < 8; i += 2) {
        stp(c, false, G(i), G(i + 1), W_ENV, i * 4);
    }
    stp(c, false, W_DST, W_SRC, W_ENV, ENV(cc_dst));
    stenv(c, W_OP, ENV(cc_op));
}

/* The x87 registers, from or to env->ios_fpd */
static void ldst_fpd(DC *c, bool store)
{
    for (int i = 0; i < 8; i += 2) {
        w(c, (store ? 0x6d000000 : 0x6d400000) |
                 (ENV(ios_fpd) + i * 8) / 8 << 15 | (9 + i) << 10 | W_ENV << 5 |
                 (8 + i));
    }
}

static void reload_cc(DC *c)
{
    ldp(c, false, W_DST, W_SRC, W_ENV, ENV(cc_dst));
    ldenv(c, W_OP, ENV(cc_op));
}

static void reload_constants(DC *c)
{
    ldst(c, false, 3, false, W_WMAP, W_ENV, ENV(ios_direct_wmap));
    ldst(c, false, 3, false, W_LOOK, W_ENV, ENV(ios_direct_lookup));
}

/* Everything the code around a call expects to keep */
static void save_temps(DC *c)
{
    for (int i = 0; i < 8; i += 2) {
        stp(c, true, 1 + i, 2 + i, SP, FRAME + i * 8);
    }
    stp(c, true, W_RG0, W_RG0 + 1, SP, FRAME + 64);
    ldst(c, true, 3, false, 30, SP, FRAME + 80);
}

static void restore_temps(DC *c)
{
    for (int i = 0; i < 8; i += 2) {
        ldp(c, true, 1 + i, 2 + i, SP, FRAME + i * 8);
    }
    ldp(c, true, W_RG0, W_RG0 + 1, SP, FRAME + 64);
    ldst(c, false, 3, false, 30, SP, FRAME + 80);
}

static void call(DC *c, const void *fn)
{
    movi64(c, 16, (uintptr_t)fn);
    w(c, 0xd63f0000 | 16 << 5);
}

static void ret(DC *c)
{
    w(c, 0xd65f03c0);
}

/* w16 = address, w17 = value to store, x0 = host pc for the fault handler */
static const void *thunk_mem(DC *c, bool store, int sz, const void *fn)
{
    const void *start = rx(c->p);
    /* 16 bytes are in v0 */
    MemOpIdx oi =
        make_memop_idx(sz < 4 ? sz | MO_LE :
                                MO_128 | MO_LE | MO_ATOM_IFALIGN_PAIR |
                                    (sz == 5 ? MO_ALIGN_16 : 0),
                       TCG_IOS_PAGE_MAP_MMU_IDX);

    save_temps(c);
    spill(c);
    ldst_fpd(c, true); /* the call may not return */
    /* As after a helper that may do I/O in TCG's code */
    movi(c, 1, 1);
    ldst(c, true, 0, false, 1, W_ENV, CPUOFF(neg.can_do_io));
    if (store && sz >= 4) {
        rrr(c, ORR | X, 5, WZR, 0, 0);
        fmov_to_gen(c, true, 2, 0);
        w(c, 0x9eae0000 | 0 << 5 | 3); /* fmov x3, v0.d[1] */
        movi(c, 4, oi);
    } else if (store) {
        rrr(c, ORR | X, 4, WZR, 0, 0);
        rrr(c, ORR | X, 2, WZR, 17, 0);
        movi(c, 3, oi);
    } else {
        rrr(c, ORR | X, 3, WZR, 0, 0);
        movi(c, 2, oi);
    }
    mov(c, 1, 16);
    rrr(c, ORR | X, 0, WZR, W_ENV, 0);
    call(c, fn);
    if (!store && sz >= 4) {
        fmov_from_gen(c, true, 0, 0);
        w(c, 0x9eaf0000 | 1 << 5 | 0); /* fmov v0.d[1], x1 */
    }
    reload_cc(c);
    reload_constants(c);
    restore_temps(c);
    ret(c);
    return start;
}

/* What to add to the guest address @addr; to the slow path if that is not known
 * or @bytes from there are not all in its page */
static void rep_page(DC *c, int xd, int map, int addr, int bytes,
                     uint32_t **slow, int *n)
{
    lsri(c, xd, addr, TARGET_PAGE_BITS);
    w(c, 0xf8607800 | xd << 16 | map << 5 | xd);
    slow[(*n)++] = br_later(c, CBZX | xd);
    ubfx(c, T_X, addr, 0, TARGET_PAGE_BITS);
    rrr(c, ADD, T_X, T_X, bytes, 0);
    subsi(c, WZR, T_X, TARGET_PAGE_SIZE);
    slow[(*n)++] = br_later(c, BCOND | HI);
    rrr(c, ADD | X, xd, xd, addr, 0);
}

/*
 * REP MOVS or STOS. x0 = host pc for the fault handler; w0 = 0 if everything is
 * as before the call, 1 if other code has run (and so env is up to date).
 */
static const void *thunk_rep(DC *c, bool stos, int sz)
{
    const void *start = rx(c->p);
    const int from = T_A, to = T_V, bytes = T_B, rest = T_R;
    uint32_t *slow[8], *loop, *small, *none;
    int n = 0;

    none = br_later(c, (CBZX & ~X) | G(R_ECX));
    subsi(c, WZR, G(R_ECX), TARGET_PAGE_SIZE >> sz);
    slow[n++] = br_later(c, BCOND | HI);
    ldenv(c, T_X, ENV(df));
    subsi(c, WZR, T_X, 1);
    slow[n++] = br_later(c, BCOND | NE);
    lsli(c, bytes, G(R_ECX), sz);
    rep_page(c, to, W_WMAP, G(R_EDI), bytes, slow, &n);
    if (!stos) {
        rep_page(c, from, W_RMAP, G(R_ESI), bytes, slow, &n);
        /* Into what it still has to read: this repeats a pattern */
        rrr(c, SUB | X, T_X, to, from, 0);
        rrr(c, SUBS | X, WZR, T_X, bytes, 0);
        slow[n++] = br_later(c, BCOND | LO);
    }
    /* As before other loads and stores, but once: dmb ishst or ish */
    w(c, tcg_ios_light_barriers ? 0xd5033abf : 0xd5033bbf);
    if (stos) {
        /* dup v0, w; v1 = v0 */
        w(c, 0x4e000c00 | (1 << sz) << 16 | G(R_EAX) << 5 | 0);
        w(c, 0x4ea01c00 | 0 << 16 | 0 << 5 | 1);
    }
    subsi(c, rest, bytes, 32);
    small = br_later(c, BCOND | LO);
    loop = c->p;
    if (!stos) {
        w(c, 0xacc10400 | from << 5 | 0); /* ldp q0, q1, [from], #32 */
    }
    w(c, 0xac810400 | to << 5 | 0); /* stp q0, q1, [to], #32 */
    subsi(c, rest, rest, 32);
    br_to(c, BCOND | HS, loop);
    patch(small, c->p);
    /* The lower bits of the rest are right although it is negative */
    for (int k = 4; k >= sz; k--) {
        /* tbz rest, #k; ldr and str with post-index */
        uint32_t *skip = br_later(c, 0x36000000 | k << 19 | rest);
        uint32_t op = 0x3c000400 | (k == 4 ? 1 << 23 : (uint32_t)k << 30) |
                      (1 << k) << 12;

        if (!stos) {
            w(c, op | 1 << 22 | from << 5 | 0);
        }
        w(c, op | to << 5 | 0);
        patch(skip, c->p);
    }
    rrr(c, ADD, G(R_EDI), G(R_EDI), bytes, 0);
    if (!stos) {
        rrr(c, ADD, G(R_ESI), G(R_ESI), bytes, 0);
    }
    movi(c, G(R_ECX), 0);
    patch(none, c->p);
    movi(c, 0, 0);
    ret(c);

    while (n) {
        patch(slow[--n], c->p);
    }
    ldst(c, true, 3, false, 30, SP, FRAME + 80);
    spill(c);
    ldst_fpd(c, true); /* the call may not return */
    /* As after a helper that may do I/O in TCG's code */
    movi(c, 1, 1);
    ldst(c, true, 0, false, 1, W_ENV, CPUOFF(neg.can_do_io));
    rrr(c, ORR | X, 3, WZR, 0, 0);
    movi(c, 2, sz);
    movi(c, 1, stos ? STR_STOS : STR_MOVS);
    rrr(c, ORR | X, 0, WZR, W_ENV, 0);
    call(c, direct_rep);
    for (int i = 0; i < 8; i += 2) {
        ldp(c, false, G(i), G(i + 1), W_ENV, i * 4);
    }
    reload_cc(c);
    reload_constants(c);
    ldst(c, false, 3, false, 30, SP, FRAME + 80);
    movi(c, 0, 1);
    ret(c);
    return start;
}

/*
 * eflags in w0, and NZCV as an ARM compare would leave them for the same
 * conditions (C is "no borrow", the opposite of the x86 carry).
 */
static const void *thunk_cc(DC *c)
{
    const void *start = rx(c->p);

    save_temps(c);
    stp(c, true, W_DST, W_SRC, SP, FRAME + 96);
    ldst(c, true, 3, false, W_OP, SP, FRAME + 112);
    mov(c, 0, W_DST);
    mov(c, 1, W_SRC);
    ldenv(c, 2, ENV(cc_src2));
    mov(c, 3, W_OP);
    call(c, helper_cc_compute_all);
    logici(c, AND, 16, 0, CC_S | CC_Z);
    lsli(c, 16, 16, 24);
    ubfx(c, 17, 0, 0, 1);
    logici(c, EOR, 17, 17, 1);
    rrr(c, ORR, 16, 16, 17, 29);
    ubfx(c, 17, 0, 11, 1);
    rrr(c, ORR, 16, 16, 17, 28);
    w(c, 0xd51b4200 | 16);
    ldp(c, true, W_DST, W_SRC, SP, FRAME + 96);
    ldst(c, false, 3, false, W_OP, SP, FRAME + 112);
    reload_constants(c);
    restore_temps(c);
    ret(c);
    return start;
}

/* w16 = start of the loop */
static const void *thunk_spin(DC *c)
{
    const void *start = rx(c->p);

    save_temps(c);
    spill(c);
    mov(c, 1, 16);
    rrr(c, ORR | X, 0, WZR, W_ENV, 0);
    call(c, helper_ios_spin_check);
    reload_cc(c);
    reload_constants(c);
    restore_temps(c);
    ret(c);
    return start;
}

/*
 * x0 = pc and flags to go on with, which are not in the first lookup table; x1
 * = where they would be
 */
static const void *thunk_miss(DC *c)
{
    const void *start = rx(c->p);
    uint32_t *miss;

    bti_j(c);
    spill(c);
    ldst_fpd(c, true);
    stenv(c, 0, ENV(eip));
    /* add x1, x1, #sizeof(lookup_cache[0]), lsl #12 */
    w(c, 0x91400000 | sizeof(lookup_cache[0]) >> 12 << 10 | 1 << 5 | 1);
    ldp(c, true, 2, 3, 1, 0);
    rrr(c, SUBS | X, WZR, 2, 0, 0);
    miss = br_later(c, BCOND | NE);
    w(c, 0xd61f0000 | 3 << 5);
    patch(miss, c->p);
    rrr(c, ORR | X, 0, WZR, W_ENV, 0);
    call(c, direct_lookup);
    rrr(c, ORR | X, 16, WZR, 0, 0);
    w(c, 0xd61f0000 | 16 << 5);
    return start;
}

/* x0 = pc and flags to go on with: to the block in the first lookup table */
static uint32_t *lookup_jump(DC *c)
{
    uint32_t *miss;

    /* lookup_index(): eor x1, x0, x0, lsr #10; eor x1, x1, x0, lsr #27 */
    w(c, EOR | X | 1 << 22 | 10 << 10 | 0 << 16 | 0 << 5 | 1);
    w(c, EOR | X | 1 << 22 | 27 << 10 | 0 << 16 | 1 << 5 | 1);
    /* ubfiz x1, x1, #4, #LOOKUP_BITS */
    w(c, 0xd3400000 | 60 << 16 | (LOOKUP_BITS - 1) << 10 | 1 << 5 | 1);
    rrr(c, ADD | X, 1, W_LOOK, 1, 0);
    ldp(c, true, 2, 3, 1, 0);
    rrr(c, SUBS | X, WZR, 2, 0, 0);
    miss = br_later(c, BCOND | NE);
    w(c, 0xd61f0000 | 3 << 5);
    return miss;
}

/* x0 = host pc for the exception */
static const void *thunk_div(DC *c)
{
    const void *start = rx(c->p);

    spill(c);
    ldst_fpd(c, true);
    rrr(c, ORR | X, 1, WZR, 0, 0);
    rrr(c, ORR | X, 0, WZR, W_ENV, 0);
    call(c, direct_div_error);
    return start;
}

/* From fpregs[] to d8-d15, at the start of a block */
static const void *thunk_fp_regs(DC *c)
{
    const void *start = rx(c->p);

    stp(c, true, W_DST, W_SRC, SP, FRAME);
    stp(c, true, W_OP, 30, SP, FRAME + 16);
    rrr(c, ORR | X, 0, WZR, W_ENV, 0);
    call(c, ios_fp_to_regs);
    ldst_fpd(c, false);
    ldp(c, true, W_DST, W_SRC, SP, FRAME);
    ldp(c, true, W_OP, 30, SP, FRAME + 16);
    reload_constants(c);
    ret(c);
    return start;
}

/* The opposite */
static const void *thunk_fp_mem(DC *c)
{
    const void *start = rx(c->p);

    stp(c, true, W_DST, W_SRC, SP, FRAME);
    stp(c, true, W_OP, 30, SP, FRAME + 16);
    ldst_fpd(c, true);
    rrr(c, ORR | X, 0, WZR, W_ENV, 0);
    call(c, ios_fp_to_mem);
    ldp(c, true, W_DST, W_SRC, SP, FRAME);
    ldp(c, true, W_OP, 30, SP, FRAME + 16);
    reload_constants(c);
    ret(c);
    return start;
}

/* w16 = pc. If this raises an exception, env is right already. */
static const void *thunk_fwait(DC *c)
{
    const void *start = rx(c->p);

    save_temps(c);
    spill(c);
    ldst_fpd(c, true);
    stenv(c, 16, ENV(eip));
    rrr(c, ORR | X, 0, WZR, W_ENV, 0);
    call(c, helper_fwait);
    reload_cc(c);
    reload_constants(c);
    restore_temps(c);
    ret(c);
    return start;
}

/* d0 = fn(d0) */
static const void *thunk_math(DC *c, double (*fn)(double))
{
    const void *start = rx(c->p);

    save_temps(c);
    stp(c, true, W_DST, W_SRC, SP, FRAME + 96);
    ldst(c, true, 3, false, W_OP, SP, FRAME + 112);
    call(c, fn);
    ldp(c, true, W_DST, W_SRC, SP, FRAME + 96);
    ldst(c, false, 3, false, W_OP, SP, FRAME + 112);
    reload_constants(c);
    restore_temps(c);
    ret(c);
    return start;
}

/* w0 = next pc, w17 = new control word; ends the block */
static const void *thunk_fldcw(DC *c)
{
    const void *start = rx(c->p);
    uint32_t *miss;

    bti_j(c);
    spill(c);
    ldst_fpd(c, true);
    stenv(c, 0, ENV(eip));
    mov(c, 1, 17);
    rrr(c, ORR | X, 0, WZR, W_ENV, 0);
    call(c, direct_fldcw);
    reload_cc(c);
    reload_constants(c);
    /* Its result has the flags */
    ldenv(c, 1, ENV(eip));
    rrr(c, ORR | X, 0, 0, 1, 0);
    miss = lookup_jump(c);
    patch(miss, c->p);
    far_branch(c, thunk.miss, false);
    return start;
}

void ios_direct_prepare(CPUState *cs)
{
    CPUX86State *env = cpu_env(cs);
    DC *c = &dc_state;
    uint32_t *start = tcg_ctx->code_gen_ptr;

    if (have_thunks || !tcg_ios_direct_on || !tcg_ios_page_map_on ||
        (char *)start + 2 * MAX_CODE > (char *)tcg_ctx->code_gen_highwater) {
        return;
    }
    env->ios_direct_wmap =
        (uintptr_t)tcg_ios_page_map + TCG_IOS_PAGE_MAP_WRITE_OFS;
    env->ios_direct_lookup = (uintptr_t)lookup_cache;

    c->p = start;
    thunk.ld[0] = thunk_mem(c, false, 0, helper_ldub_mmu);
    thunk.ld[1] = thunk_mem(c, false, 1, helper_lduw_mmu);
    thunk.ld[2] = thunk_mem(c, false, 2, helper_ldul_mmu);
    thunk.ld[3] = thunk_mem(c, false, 3, helper_ldq_mmu);
    thunk.ld[4] = thunk_mem(c, false, 4, helper_ld16_mmu);
    thunk.ld[5] = thunk_mem(c, false, 5, helper_ld16_mmu);
    thunk.st[0] = thunk_mem(c, true, 0, helper_stb_mmu);
    thunk.st[1] = thunk_mem(c, true, 1, helper_stw_mmu);
    thunk.st[2] = thunk_mem(c, true, 2, helper_stl_mmu);
    thunk.st[3] = thunk_mem(c, true, 3, helper_stq_mmu);
    thunk.st[4] = thunk_mem(c, true, 4, helper_st16_mmu);
    thunk.st[5] = thunk_mem(c, true, 5, helper_st16_mmu);
    for (int sz = 0; sz < 3; sz++) {
        thunk.rep[STR_MOVS][sz] = thunk_rep(c, false, sz);
        thunk.rep[STR_STOS][sz] = thunk_rep(c, true, sz);
    }
    thunk.cc = thunk_cc(c);
    thunk.spin = thunk_spin(c);
    thunk.miss = thunk_miss(c);
    thunk.div = thunk_div(c);
    thunk.fp_regs = thunk_fp_regs(c);
    thunk.fp_mem = thunk_fp_mem(c);
    thunk.fldcw = thunk_fldcw(c);
    thunk.fwait = thunk_fwait(c);
    thunk.sin = thunk_math(c, sin);
    thunk.cos = thunk_math(c, cos);
    if (xemu_ios_universal_jit_needs_copy() &&
        !xemu_ios_universal_jit_copy_code((void *)rx(start), start,
                                          (char *)c->p - (char *)start)) {
        error_report("Universal.js failed to copy direct code into RX memory");
        exit(1);
    }
    flush_idcache_range((uintptr_t)rx(start), (uintptr_t)start,
                        (char *)c->p - (char *)start);
    qatomic_set(&tcg_ctx->code_gen_ptr,
                (void *)ROUND_UP((uintptr_t)c->p, qemu_icache_linesize));
    have_thunks = true;
}

void ios_direct_cache_clear(void)
{
    if (lookup_cache_used) {
        memset(lookup_cache, 0, sizeof(lookup_cache));
        lookup_cache_used = false;
    }
}

void ios_direct_cache_remove(const TranslationBlock *tb)
{
    unsigned int i =
        lookup_index(lookup_key(tb->pc, tb->flags, tb->cs_base >> 32));

    if (lookup_cache_used) {
        lookup_cache[0][i].key = 0;
        lookup_cache[1][i].key = 0;
    }
}

void ios_direct_cache_clear_pages(vaddr first, vaddr npages)
{
    LookupEntry *l = lookup_cache[0];

    for (int i = 0; lookup_cache_used && i < 2 << LOOKUP_BITS; i++) {
        if ((((uint32_t)l[i].key - first) >> TARGET_PAGE_BITS) < npages) {
            l[i].key = 0;
        }
    }
}

void ios_direct_flushed(void)
{
    have_thunks = false;
    ios_direct_cache_clear();
}

static uint64_t direct_fldcw(CPUX86State *env, uint32_t value)
{
    uint32_t flags;
    uint64_t cs_base;
    vaddr pc;

    if ((env->fpuc ^ value) & 0x200) {
        ios_fp_to_mem(env); /* it changes how they are kept */
    }
    cpu_set_fpuc(env, value);
    x86_tb_state(env, &pc, &cs_base, &flags);
    return lookup_key(0, flags, cs_base >> 32);
}

static void direct_div_error(CPUX86State *env, uintptr_t ra)
{
    raise_exception_ra(env, EXCP00_DIVZ, ra);
}

/* All of REP MOVS or STOS, with the registers in env */
static void direct_rep(CPUX86State *env, uint32_t op, uint32_t sz, uintptr_t ra)
{
    const uintptr_t *rmap = tcg_ios_page_map;
    const uintptr_t *wmap = rmap + TCG_IOS_PAGE_MAP_PAGES;
    const MemOpIdx oi = make_memop_idx(sz | MO_LE, TCG_IOS_PAGE_MAP_MMU_IDX);
    const bool stos = op == STR_STOS;
    CPUState *cs = env_cpu(env);

    while ((uint32_t)env->regs[R_ECX]) {
        uint32_t ecx = env->regs[R_ECX], n = 0, bytes;
        uint32_t di = env->regs[R_EDI], si = env->regs[R_ESI];
        uintptr_t to = wmap[di >> TARGET_PAGE_BITS];
        uintptr_t from = stos ? 0 : rmap[si >> TARGET_PAGE_BITS];

        if (env->df == 1 && to && (stos || from)) {
            /* As many as both pages have */
            n = MIN(ecx, -(di | TARGET_PAGE_MASK) >> sz);
            if (!stos) {
                n = MIN(n, -(si | TARGET_PAGE_MASK) >> sz);
            }
        }
        if (n) {
            uint8_t *d = (uint8_t *)(to + di), *s = (uint8_t *)(from + si);

            bytes = n << sz;
            if (tcg_ios_light_barriers) {
                smp_wmb();
            } else {
                smp_mb();
            }
            if (!stos && (uintptr_t)(d - s) >= bytes) {
                memmove(d, s, bytes);
            } else {
                for (uint32_t k = 0; k < bytes; k += 1 << sz) {
                    uint32_t v = env->regs[R_EAX];

                    if (!stos) {
                        memcpy(&v, s + k, 1 << sz);
                    }
                    memcpy(d + k, &v, 1 << sz);
                }
            }
        } else {
            uint32_t v = env->regs[R_EAX];

            n = 1;
            bytes = (uint32_t)env->df << sz;
            if (!stos) {
                v = sz == 0 ? cpu_ldb_mmu(env, si, oi, ra) :
                    sz == 1 ? cpu_ldw_mmu(env, si, oi, ra) :
                              cpu_ldl_mmu(env, si, oi, ra);
            }
            if (sz == 0) {
                cpu_stb_mmu(env, di, v, oi, ra);
            } else if (sz == 1) {
                cpu_stw_mmu(env, di, v, oi, ra);
            } else {
                cpu_stl_mmu(env, di, v, oi, ra);
            }
        }
        env->regs[R_EDI] = di + bytes;
        if (!stos) {
            env->regs[R_ESI] = si + bytes;
        }
        env->regs[R_ECX] = ecx - n;
        if (ecx != n &&
            unlikely((int32_t)qatomic_read(&cs->neg.icount_decr.u32) < 0)) {
            /* Something else first. RF as in do_gen_rep(). */
            env->eflags |= RF_MASK;
            cpu_loop_exit_restore(cs, ra);
        }
    }
}

static const void *direct_lookup(CPUX86State *env)
{
    uint32_t flags;
    uint64_t cs_base, key;
    vaddr pc;
    TranslationBlock *tb;

    x86_tb_state(env, &pc, &cs_base, &flags);
    tb = tb_ios_direct_lookup(env_cpu(env), pc, cs_base, flags);
    if (!tb) {
        return tcg_code_gen_epilogue;
    }
    key = lookup_key(pc, flags, cs_base >> 32);
    lookup_cache[!tb->ios_fast_off][lookup_index(key)] =
        (LookupEntry){ key, tb->tc.ptr + tb->ios_fast_off };
    lookup_cache_used = true;
    return tb->tc.ptr;
}

/* ---- Memory ---- */

static Mem stack_mem(uint32_t disp)
{
    return (Mem){ .base = R_ESP, .index = -1, .disp = disp };
}

/* Where @m is relative to the start of the block, if known */
static bool mem_sym(DC *c, const Mem *m, Sym *out)
{
    if (m->fs || m->index >= 0 || m->base < 0 || c->sym[m->base].base < 0) {
        return false;
    }
    *out = c->sym[m->base];
    out->off += m->disp;
    return true;
}

static Region *find_region(DC *c, const Mem *m, int sz, int *off)
{
    Sym s;

    if (!c->hot || !mem_sym(c, m, &s)) {
        return NULL;
    }
    for (int i = 0; i < 2; i++) {
        Region *g = &c->rg[i];
        int32_t o = s.off;

        if (g->uses && g->base == s.base && o >= g->lo &&
            o + (1 << sz) <= g->hi &&
            (!c->in[c->cur].aligned ||
             (g->aligned && !((o - g->align) & 15)))) {
            *off = o - g->lo;
            return g;
        }
    }
    return NULL;
}

/* The register with the address of @m: @tmp if it has to be calculated */
static int ea(DC *c, const Mem *m, int tmp)
{
    int r = WZR;

    if (m->base < 0 && m->index < 0 && !m->fs) {
        movi(c, tmp, m->disp);
        return tmp;
    }
    if (m->base >= 0) {
        r = G(m->base);
    }
    if (m->index >= 0) {
        rrr(c, ADD, tmp, r, G(m->index), m->scale);
        r = tmp;
    }
    if (m->fs) {
        ldenv(c, T_K, ENV(segs[R_FS].base));
        rrr(c, ADD, tmp, r, T_K, 0);
        r = tmp;
    }
    if (m->disp) {
        if (r == WZR) {
            movi(c, tmp, m->disp);
        } else {
            addi(c, tmp, r, m->disp, false);
        }
        r = tmp;
    }
    return r;
}

/* x17 = what to add to the guest address in @ra, or off to the slow path */
static Slow *check(DC *c, const Mem *m, int what, int sz, bool sign, int rt,
                   int ra)
{
    Slow *s = &c->slow[c->nslow++];
    bool store = what != SLOW_LD;
    bool aligned = c->in[c->cur].aligned;
    /* Known not to run into the next page, and to be aligned if it has to be */
    bool fits = m->base < 0 && m->index < 0 && !m->fs &&
                (m->disp & 0xfff) <= 0x1000 - (1 << sz) &&
                !(aligned && (m->disp & 15));

    lsri(c, 16, ra, TARGET_PAGE_BITS);
    /* ldr x17, [map, x16, lsl #3] */
    w(c, 0xf8607800 | 16 << 16 | (store ? W_WMAP : W_RMAP) << 5 | 17);
    if (sz >= 3 && !fits && !aligned) {
        /* Often not aligned: the last bytes of a page need another look */
        uint32_t last = 0x1000 - (1 << sz);

        logici(c, AND, 16, ra, last);
        w(c, 0x71000000 | last << 10 | 16 << 5 | WZR);
        /* ccmp x17, #0, #Z, ne */
        w(c, 0xfa400800 | NE << 12 | 17 << 5 | 4);
        s->from = br_later(c, BCOND | EQ);
    } else if (sz && !fits) {
        logici(c, ANDS, WZR, ra, (1 << sz) - 1);
        /* ccmp x17, #0, #Z, eq */
        w(c, 0xfa400800 | EQ << 12 | 17 << 5 | 4);
        s->from = br_later(c, BCOND | EQ);
    } else {
        s->from = br_later(c, CBZX | 17);
    }
    s->what = what;
    s->checked = fits || aligned;
    s->aligned = aligned;
    s->sz = sz;
    s->sign = sign;
    s->rt = rt;
    s->ra = ra;
    s->insn = c->cur;
    return s;
}

static void barrier_load(DC *c)
{
    if (!c->light) {
        w(c, 0xd50339bf); /* dmb ishld */
    }
}

/*
 * @m: only the CPU itself looks at the stack. The stores that go past the cache
 * are in no order on the Xbox either, up to the next SFENCE or device access.
 */
static void barrier_store(DC *c, const Mem *m)
{
    Sym s;

    if (!c->light) {
        w(c, 0xd5033bbf); /* dmb ish */
    } else if (!c->in[c->cur].nt && (!mem_sym(c, m, &s) || s.base != R_ESP)) {
        w(c, 0xd5033abf); /* dmb ishst */
    }
}

/* Loads are zero-extended, or sign-extended to 32 bits */
static void load(DC *c, int rt, const Mem *m, int sz, bool sign)
{
    int off, ra;
    Region *g = find_region(c, m, sz, &off);
    Slow *s;

    barrier_load(c);
    if (g) {
        ldst(c, false, sz, sign, rt, W_RG0 + (int)(g - c->rg), off);
        return;
    }
    ra = ea(c, m, T_A);
    s = check(c, m, SLOW_LD, sz, sign, rt, ra);
    s->access = c->p;
    ldst_reg(c, false, sz, sign, rt, 17, ra);
    s->back = c->p;
}

static void store(DC *c, int rt, const Mem *m, int sz)
{
    int off, ra;
    Region *g = find_region(c, m, sz, &off);
    Slow *s;

    barrier_store(c, m);
    if (g) {
        ldst(c, true, sz, false, rt, W_RG0 + (int)(g - c->rg), off);
        return;
    }
    ra = ea(c, m, T_A);
    s = check(c, m, SLOW_ST, sz, false, rt, ra);
    s->access = c->p;
    ldst_reg(c, true, sz, false, rt, 17, ra);
    s->back = c->p;
}

/*
 * Load for a read-modify-write. A page that may be written may be read too. The
 * store after it uses the same x17, which nothing in between may change; it is
 * 0 when the load had to go through the slow path.
 */
static int load_rmw(DC *c, int rt, const Mem *m, int sz)
{
    int off, ra;
    Region *g = find_region(c, m, sz, &off);
    Slow *s;

    barrier_load(c);
    if (g) {
        ldst(c, false, sz, false, rt, W_RG0 + (int)(g - c->rg), off);
        return -1;
    }
    ra = ea(c, m, T_A);
    s = check(c, m, SLOW_RMW, sz, false, rt, ra);
    s->access = c->p;
    ldst_reg(c, false, sz, false, rt, 17, ra);
    s->back = c->p;
    return ra;
}

static void store_rmw(DC *c, int rt, const Mem *m, int sz, int ra)
{
    Slow *s;

    if (ra < 0) {
        store(c, rt, m, sz);
        return;
    }
    barrier_store(c, m);
    if (c->hot) {
        /* That instruction would be in the other copy now */
        ldst_reg(c, true, sz, false, rt, 17, ra);
        return;
    }
    s = &c->slow[c->nslow++];
    s->from = br_later(c, CBZX | 17);
    ldst_reg(c, true, sz, false, rt, 17, ra);
    s->back = c->p;
    s->what = SLOW_ST;
    s->checked = true;
    s->aligned = false;
    s->sz = sz;
    s->sign = false;
    s->rt = rt;
    s->ra = ra;
    s->insn = c->cur;
}

static bool fp_pending(const FpState *fp)
{
    return fp->top != fp->env_top || fp->tags || fp->vec_changed;
}

/* Load or store XMM register @r, or MMX register @r - 8 */
static void ldst_vec(DC *c, bool store, int r)
{
    if (r < 8) {
        ldst(c, store, 4, false, FP(16 + r), W_ENV, ENV(xmm_regs[r]));
    } else {
        ldst(c, store, 3, false, FP(16 + r), W_ENV, ENV(fpregs[r - 8]));
    }
}

static void vec_commit(DC *c, FpState *fp)
{
    for (int r = 0; r < 16; r++) {
        if (fp->vec_changed & 1 << r) {
            ldst_vec(c, true, r);
        }
    }
    fp->vec_changed = 0;
}

/*
 * Bring env up to date: fpstt, fptags[], the XMM and MMX registers. Leaves NZCV
 * alone.
 */
static void fp_commit(DC *c, FpState *fp)
{
    vec_commit(c, fp);
    if (fp->top != fp->env_top) {
        movi(c, T_K, fp->top);
        stenv(c, T_K, ENV(fpstt));
        fp->env_top = fp->top;
    }
    if (fp->tags & fp->tag_values) {
        movi(c, T_K, 1);
    }
    if (fp->tags == 0xff && !fp->tag_values) {
        stenv(c, WZR, ENV(fptags));
        stenv(c, WZR, ENV(fptags) + 4);
        fp->tags = 0;
    }
    for (int i = 0; i < 8; i++) {
        if (fp->tags & 1 << i) {
            ldst(c, true, 0, false, fp->tag_values & 1 << i ? T_K : WZR, W_ENV,
                 ENV(fptags) + i);
        }
    }
    fp->tags = 0;
}

/* The host pc for the fault handler: just after the start of the instruction */
static void insn_pc(DC *c, int rd, int insn)
{
    intptr_t d = c->start[insn] + 1 - c->p;

    /* adr */
    w(c, 0x10000000 | (d & 0x7ffff) << 5 | rd);
}

static void slow_paths(DC *c, int first)
{
    for (int i = first; i < c->nslow; i++) {
        Slow *s = &c->slow[i];
        int sz = s->sz;

        patch(s->from, c->p);
        if (sz && !s->checked) {
            /* Not aligned, or at the end of the page: maybe it still fits */
            uint32_t *real = br_later(c, CBZX | 17), *cross;

            ubfx(c, 16, s->ra, 0, 12);
            w(c, 0x71000000 | (0x1000 - (1 << sz)) << 10 | 16 << 5 | WZR);
            cross = br_later(c, BCOND | HI);
            br_to(c, B, s->access);
            patch(real, c->p);
            patch(cross, c->p);
        }
        if (s->what == SLOW_FWAIT) {
            movi(c, 16, c->in[s->insn].pc);
            far_branch(c, thunk.fwait, true);
            br_to(c, B, s->back);
            continue;
        }
        mov(c, 16, s->ra);
        if (sz == 4) {
            if (s->what == SLOW_ST) {
                vmov(c, 0, s->rt - FP(0));
            }
            sz += s->aligned;
        } else if (s->what == SLOW_ST) {
            if (s->rt >= FP(0)) {
                fmov_to_gen(c, sz == 3, 17, s->rt - FP(0));
            } else {
                rrr(c, ORR | X, 17, WZR, s->rt, 0);
            }
        }
        insn_pc(c, 0, s->insn);
        if (s->what == SLOW_DIV) {
            far_branch(c, thunk.div, false);
            continue;
        }
        far_branch(c, s->what == SLOW_ST ? thunk.st[sz] : thunk.ld[sz], true);
        if (s->what != SLOW_ST) {
            if (sz >= 4) {
                vmov(c, s->rt - FP(0), 0);
            } else if (s->rt >= FP(0)) {
                fmov_from_gen(c, sz == 3, s->rt - FP(0), 0);
            } else if (s->sign) {
                sbfx(c, s->rt, 0, 0, 8 << sz);
            } else if (sz == 3) {
                rrr(c, ORR | X, s->rt, WZR, 0, 0);
            } else {
                mov(c, s->rt, 0);
            }
        }
        if (s->what == SLOW_RMW) {
            movi(c, 17, 0);
        }
        br_to(c, B, s->back);
    }
}

/* The first copy is written: its slow paths are in the second one */
static void slow_paths_again(DC *c, int n)
{
    uint32_t *stub = NULL;

    for (int i = 0; i < n; i++) {
        int k = c->slow[i].insn;

        if (c->slow[i].what == SLOW_REP) {
            /* That instruction is done. See body() for the x87 state. */
            patch(c->slow[i].from, c->again[k + 1]);
            continue;
        }
        if (!fp_pending(&c->fp_at[k])) {
            patch(c->slow[i].from, c->again[k]);
            continue;
        }
        /* Those of one instruction are next to each other */
        if (!i || c->slow[i - 1].insn != k) {
            FpState fp = c->fp_at[k];

            stub = c->p;
            fp_commit(c, &fp);
            br_to(c, B, c->again[k]);
        }
        patch(c->slow[i].from, stub);
    }
}

/* ---- Registers and flags ---- */

/* The value of register @r, zero-extended; @tmp if it takes one */
static int get_reg(DC *c, int r, int sz, int tmp)
{
    if (sz == 2) {
        return G(r);
    }
    if (sz == 1) {
        ubfx(c, tmp, G(r), 0, 16);
    } else {
        ubfx(c, tmp, G(r & 3), r & 4 ? 8 : 0, 8);
    }
    return tmp;
}

static void set_reg(DC *c, int r, int sz, int from)
{
    if (sz == 2) {
        mov(c, G(r), from);
    } else if (sz == 1) {
        bfi(c, G(r), from, 0, 16);
    } else {
        bfi(c, G(r & 3), from, r & 4 ? 8 : 0, 8);
    }
}

/* The value of the source operand */
static int get_src(DC *c, const Insn *i, int tmp)
{
    if (i->s == O_IMM) {
        movi(c, tmp, i->imm);
        return tmp;
    }
    if (i->s == O_MEM) {
        load(c, tmp, &i->m, i->sz, false);
        return tmp;
    }
    return get_reg(c, i->sr, i->sz, tmp);
}

/* The flags are now those of @op (for bytes) on operands of size @sz */
static void set_cc(DC *c, int op, int sz)
{
    movi(c, W_OP, op + sz);
    c->cc = op + sz;
}

/* NZCV from a value of size @sz: Z and N right, no carry, no overflow */
static void nzcv_logic(DC *c, int r, int sz)
{
    if (sz < 2) {
        lsli(c, T_X, r, sz ? 16 : 24);
        r = T_X;
    }
    subsi(c, WZR, r, 0);
}

/*
 * Z = whether an even number of the bits @mask of @r are set. Those are in the
 * byte at bit @shift.
 */
static void nzcv_parity(DC *c, int r, uint32_t mask, int shift)
{
    int low;

    mask &= 0xff << shift;
    low = ctz32(mask | 1u << 31);
    if (ctpop32(mask) <= 1) {
        if (mask) {
            logici(c, ANDS, WZR, r, mask);
        } else {
            subsi(c, WZR, WZR, 0);
        }
        return;
    }
    if (ctpop32(mask) == 2) {
        int high = 31 - clz32(mask);

        w(c, EOR | 1 << 22 | r << 16 | (high - low) << 10 | r << 5 | T_X);
        logici(c, ANDS, WZR, T_X, 1 << low);
        return;
    }
    if (mask != 0xff << shift) {
        logici(c, AND, T_X, r, mask);
        r = T_X;
    }
    for (int n = 4; n; n >>= 1) {
        w(c, EOR | 1 << 22 | r << 16 | n << 10 | r << 5 | T_X);
        r = T_X;
    }
    logici(c, ANDS, WZR, T_X, 1 << shift);
}

static int cc_size(int op)
{
    return op & 3;
}

/* The x86 carry flag in @rd, 0 or 1 */
static void get_carry(DC *c, int rd)
{
    int op = c->cc, sh = op < 0 ? 0 : 32 - (8 << cc_size(op));

    switch (op) {
    case CC_OP_SUBB:
    case CC_OP_SUBW:
    case CC_OP_SUBL:
        rrr(c, ADD, T_X, W_DST, W_SRC, 0);
        if (sh) {
            lsli(c, T_X, T_X, sh);
        }
        rrr(c, SUBS, WZR, T_X, W_SRC, sh);
        cset(c, rd, LO);
        break;
    case CC_OP_ADDL:
        rrr(c, SUBS, WZR, W_DST, W_SRC, 0);
        cset(c, rd, LO);
        break;
    case CC_OP_LOGICB:
    case CC_OP_LOGICW:
    case CC_OP_LOGICL:
        movi(c, rd, 0);
        break;
    case CC_OP_INCB:
    case CC_OP_INCW:
    case CC_OP_INCL:
    case CC_OP_DECB:
    case CC_OP_DECW:
    case CC_OP_DECL:
        mov(c, rd, W_SRC);
        break;
    case CC_OP_SARB:
    case CC_OP_SARW:
    case CC_OP_SARL:
        ubfx(c, rd, W_SRC, 0, 1);
        break;
    case CC_OP_SHLB:
    case CC_OP_SHLW:
    case CC_OP_SHLL:
        ubfx(c, rd, W_SRC, 31 - sh, 1);
        break;
    default:
        far_branch(c, thunk.cc, true);
        ubfx(c, rd, 0, 0, 1);
    }
}

/* Sets up NZCV for x86 condition @cond; returns the ARM one to test */
static int condition(DC *c, const Insn *i)
{
    static const uint8_t arm[16] = { VS, VC, LO, HS, EQ, NE, LS, HI,
                                     MI, PL, 0,  0,  LT, GE, LE, GT };
    int cond = i->cond, op = c->cc;
    int sh = op < 0 ? 0 : 32 - (8 << cc_size(op));

    if (i->after_fcmp) {
        return i->after_fcmp - 1;
    }
    if (i->fused) {
        const Insn *p = i;

        do {
            p--;
        } while (!p->nzcv);
        if (p->parity) {
            return cond & 1 ? NE : EQ;
        }
        /* An addition leaves the x86 carry, not the opposite */
        if (p->kind == K_ALU && p->op == ALU_ADD && (cond & 14) == 2) {
            return arm[cond] ^ 1;
        }
        return arm[cond];
    }
    if (op == CC_OP_EFLAGS && (cond & 14) < 12) {
        static const uint32_t bit[6] = {
            CC_O, CC_C, CC_Z, CC_C | CC_Z, CC_S, CC_P,
        };

        logici(c, ANDS, WZR, W_SRC, bit[cond >> 1]);
        return cond & 1 ? EQ : NE;
    }
    if ((cond & 14) == 10 && op >= CC_OP_LOGICB && op <= CC_OP_LOGICL) {
        nzcv_parity(c, W_DST, 0xff, 0);
        return cond & 1 ? NE : EQ;
    }
    if ((cond & 14) != 10) {
        if (op >= CC_OP_SUBB && op <= CC_OP_SUBL) {
            rrr(c, ADD, T_X, W_DST, W_SRC, 0);
            if (sh) {
                lsli(c, T_X, T_X, sh);
            }
            rrr(c, SUBS, WZR, T_X, W_SRC, sh);
            return arm[cond];
        }
        if ((op >= CC_OP_LOGICB && op <= CC_OP_LOGICL) ||
            (op >= CC_OP_ADDB && op <= CC_OP_SARL &&
             ((cond & 14) == 4 || (cond & 14) == 8))) {
            nzcv_logic(c, W_DST, cc_size(op));
            return arm[cond];
        }
        if (op == CC_UNKNOWN) {
            /* Most often a 32-bit compare in the block before */
            uint32_t *other, *done;

            w(c, 0x71000000 | CC_OP_SUBL << 10 | W_OP << 5 | WZR);
            other = br_later(c, BCOND | NE);
            rrr(c, ADD, T_X, W_DST, W_SRC, 0);
            rrr(c, SUBS, WZR, T_X, W_SRC, 0);
            done = br_later(c, B);
            patch(other, c->p);
            far_branch(c, thunk.cc, true);
            patch(done, c->p);
            return arm[cond];
        }
    }
    far_branch(c, thunk.cc, true);
    if ((cond & 14) == 10) {
        logici(c, ANDS, WZR, 0, CC_P);
        return cond & 1 ? EQ : NE;
    }
    return arm[cond];
}

/* ---- Instructions ---- */

static const uint32_t alu_op[8] = {
    [ALU_ADD] = ADD, [ALU_OR] = ORR,  [ALU_AND] = AND,
    [ALU_SUB] = SUB, [ALU_XOR] = EOR, [ALU_CMP] = SUB,
};

/* rd = a <op> b, or an immediate */
static void alu(DC *c, int op, int rd, int a, int b, bool imm, uint32_t v)
{
    if (!imm) {
        rrr(c, alu_op[op], rd, a, b, 0);
    } else if (op == ALU_ADD) {
        addi(c, rd, a, v, false);
    } else if (op == ALU_SUB || op == ALU_CMP) {
        addi(c, rd, a, -v, false);
    } else {
        logici(c, alu_op[op], rd, a, v);
    }
}

static void emit_alu(DC *c, const Insn *i)
{
    bool test = i->kind == K_TEST;
    int op = test ? ALU_AND : i->op, sz = i->sz;
    bool logic = op == ALU_AND || op == ALU_OR || op == ALU_XOR;
    bool keep = !test && op != ALU_CMP, imm = i->s == O_IMM;
    int sh = 32 - (8 << sz), a, b = WZR, res, ra = -1;
    uint32_t v = i->imm;

    if (i->quiet) {
        if (i->live) {
            logici(c, AND, W_DST, get_reg(c, i->dr, sz, T_V), v);
            set_cc(c, CC_OP_LOGICB, sz);
        }
        return;
    }
    if (test && imm && i->d == O_REG && !i->live && !i->need_c && !i->need_s) {
        /* Only zero or parity counts: no need to take a part out first */
        int shift = sz == 0 && i->dr & 4 ? 8 : 0;

        a = G(sz ? i->dr : i->dr & 3);
        v = (sz == 2 ? v : v & ((1 << (8 << sz)) - 1)) << shift;
        if (i->parity) {
            nzcv_parity(c, a, v, shift);
        } else if (i->nzcv && v) {
            logici(c, ANDS, WZR, a, v);
        } else if (i->nzcv) {
            subsi(c, WZR, WZR, 0);
        }
        return;
    }
    if (!imm) {
        b = get_src(c, i, T_B);
    }
    if (i->d == O_MEM) {
        a = T_V;
        if (keep) {
            ra = load_rmw(c, a, &i->m, sz);
        } else {
            load(c, a, &i->m, sz, false);
        }
    } else {
        a = get_reg(c, i->dr, sz, T_V);
    }

    /* xor r,r and the like */
    if (!imm && i->d == O_REG && i->s == O_REG && i->dr == i->sr && sz == 2 &&
        (op == ALU_XOR || op == ALU_SUB)) {
        movi(c, G(i->dr), 0);
        if (i->live) {
            movi(c, W_DST, 0);
            movi(c, W_SRC, 0);
            set_cc(c, logic ? CC_OP_LOGICB : CC_OP_SUBB, sz);
        }
        if (i->nzcv) {
            subsi(c, WZR, WZR, 0);
        }
        return;
    }
    /* and/or r,r only sets flags */
    if (!imm && logic && a == b) {
        test = true;
        keep = false;
    }

    /*
     * The common case, a 32-bit register: one instruction, with NZCV if a
     * jump wants them. (An operand it overwrites is saved first.)
     */
    if (sz == 2 && i->d == O_REG) {
        int rd = keep ? G(i->dr) : i->live ? W_DST : WZR;

        if (i->live && !logic) {
            if (imm) {
                movi(c, W_SRC, v);
            } else {
                mov(c, W_SRC, b);
                b = keep && b == rd ? W_SRC : b;
            }
        }
        if (logic) {
            if (!i->nzcv && rd == WZR) {
                return;
            }
            if (!imm && a == b) {
                rd = a;
            } else if (op == ALU_AND && i->nzcv && !i->need_c && !i->parity) {
                /* Has the right N, Z and V, but C as for a borrow */
                if (imm) {
                    logici(c, ANDS, rd, a, v);
                } else {
                    rrr(c, ANDS, rd, a, b, 0);
                }
                goto logic_done;
            } else {
                rd = rd == WZR ? T_R : rd;
                alu(c, op, rd, a, b, imm, v);
            }
            if (i->parity) {
                nzcv_parity(c, rd, 0xff, 0);
            } else if (i->nzcv) {
                nzcv_logic(c, rd, sz);
            }
        logic_done:;
        } else if (!i->nzcv) {
            if (rd != WZR) {
                alu(c, op, rd, a, b, imm, v);
            }
        } else if (imm) {
            if (op == ALU_ADD) {
                addi(c, rd, a, v, true);
            } else {
                subsi(c, rd, a, v);
            }
        } else {
            rrr(c, op == ALU_ADD ? ADDS : SUBS, rd, a, b, 0);
        }
        if (i->live) {
            mov(c, W_DST, rd);
            set_cc(c,
                   logic         ? CC_OP_LOGICB :
                   op == ALU_ADD ? CC_OP_ADDB :
                                   CC_OP_SUBB,
                   sz);
        }
        return;
    }

    res = WZR;
    if (keep || i->live || (logic && i->nzcv)) {
        res = T_R;
        alu(c, op, res, a, b, imm, v);
    }
    if (keep) {
        if (i->d == O_MEM) {
            store_rmw(c, res, &i->m, sz, ra);
        } else {
            set_reg(c, i->dr, sz, res);
        }
    }
    if (i->live) {
        if (!logic) {
            if (imm) {
                movi(c, W_SRC, v);
            } else {
                mov(c, W_SRC, b);
            }
        }
        mov(c, W_DST, res);
        set_cc(c,
               logic         ? CC_OP_LOGICB :
               op == ALU_ADD ? CC_OP_ADDB :
                               CC_OP_SUBB,
               sz);
    }
    if (i->nzcv) {
        if (i->parity) {
            nzcv_parity(c, res, 0xff, 0);
        } else if (logic) {
            nzcv_logic(c, res, sz);
        } else {
            /* Again, at the top of the register, for the carry and overflow */
            if (sh) {
                lsli(c, T_X, a, sh);
                a = T_X;
            }
            if (imm) {
                v <<= sh;
                if (op == ALU_ADD) {
                    addi(c, WZR, a, v, true);
                } else {
                    subsi(c, WZR, a, v);
                }
            } else {
                rrr(c, op == ALU_ADD ? ADDS : SUBS, WZR, a, b, sh);
            }
        }
    }
}

/* ADC and SBB, 32 bits */
static void emit_carry_alu(DC *c, const Insn *i)
{
    bool sbb = i->op == ALU_SBB;
    int a, b, ra = -1;

    b = get_src(c, i, T_B);
    if (i->d == O_MEM) {
        a = T_V;
        ra = load_rmw(c, a, &i->m, 2);
    } else {
        a = G(i->dr);
    }
    if (ra >= 0) {
        /* The flags helper would lose x17 */
        rrr(c, ORR | X, 8, WZR, 17, 0);
    }
    get_carry(c, T_C);
    if (ra >= 0) {
        rrr(c, ORR | X, 17, WZR, 8, 0);
    }
    rrr(c, sbb ? SUB : ADD, T_R, a, b, 0);
    rrr(c, sbb ? SUB : ADD, T_R, T_R, T_C, 0);
    if (i->live) {
        mov(c, T_B, b); /* may be the register about to change */
    }
    if (i->d == O_MEM) {
        store_rmw(c, T_R, &i->m, 2, ra);
    } else {
        mov(c, G(i->dr), T_R);
    }
    if (i->live) {
        mov(c, W_DST, T_R);
        mov(c, W_SRC, T_B);
        stenv(c, T_C, ENV(cc_src2));
        set_cc(c, sbb ? CC_OP_SBBB : CC_OP_ADCB, 2);
    }
}

static void emit_incdec(DC *c, const Insn *i)
{
    int sz = i->sz, sh = 32 - (8 << sz), a, ra = -1, res = T_R;
    uint32_t v = i->kind == K_INC ? 1 : -1;

    if (i->d == O_MEM) {
        a = T_V;
        ra = load_rmw(c, a, &i->m, sz);
    } else {
        a = get_reg(c, i->dr, sz, T_V);
        if (sz == 2) {
            res = a;
        }
    }
    if (i->live == FALL) {
        if (ra >= 0) {
            rrr(c, ORR | X, 8, WZR, 17, 0);
        }
        get_carry(c, T_C);
        if (ra >= 0) {
            rrr(c, ORR | X, 17, WZR, 8, 0);
        }
    }
    addi(c, res, a, v, sz == 2 && i->d == O_REG && i->nzcv);
    if (i->d == O_MEM) {
        store_rmw(c, res, &i->m, sz, ra);
    } else if (sz < 2) {
        set_reg(c, i->dr, sz, res);
    }
    /* If only the carry is needed, leave the flags as they are */
    if (i->live & FO) {
        mov(c, W_DST, res);
        if (i->live & FC) {
            mov(c, W_SRC, T_C);
        } else {
            movi(c, W_SRC, 0);
        }
        set_cc(c, i->kind == K_INC ? CC_OP_INCB : CC_OP_DECB, sz);
    }
    if (i->nzcv && !(sz == 2 && i->d == O_REG)) {
        if (sh) {
            lsli(c, T_V, a, sh);
        }
        addi(c, WZR, T_V, v << sh, true);
    }
}

static void emit_negnot(DC *c, const Insn *i)
{
    int sz = i->sz, sh = 32 - (8 << sz), a, res = T_R, ra = -1;
    bool neg = i->kind == K_NEG, reg = sz == 2 && i->d == O_REG;

    if (i->d == O_MEM) {
        a = T_V;
        ra = load_rmw(c, a, &i->m, sz);
    } else {
        a = get_reg(c, i->dr, sz, T_V);
        res = reg ? a : T_R;
    }
    if (!neg) {
        rrr(c, ORN, res, WZR, a, 0);
    } else if (reg && i->live) {
        mov(c, W_SRC, a);
        rrr(c, SUBS, res, WZR, a, 0);
    } else {
        rrr(c, reg ? SUBS : SUB, res, WZR, a, 0);
    }
    if (i->d == O_MEM) {
        store_rmw(c, res, &i->m, sz, ra);
    } else if (!reg) {
        set_reg(c, i->dr, sz, res);
    }
    if (!neg) {
        return;
    }
    if (i->live) {
        mov(c, W_DST, res);
        if (!reg) {
            mov(c, W_SRC, a);
        }
        set_cc(c, CC_OP_SUBB, sz);
    }
    if (i->nzcv && !reg) {
        rrr(c, SUBS, WZR, WZR, a, sh);
    }
}

static void emit_shift(DC *c, const Insn *i)
{
    static const uint32_t by_reg[8] = {
        [SH_SHL] = 0x1ac02000,
        [SH_SHR] = 0x1ac02400,
        [SH_SAR] = 0x1ac02800,
    };
    int sz = i->sz, a, ra = -1, n = i->imm;
    int flags = i->op == SH_SHL ? CC_OP_SHLB : CC_OP_SARB;
    bool reg = sz == 2 && i->d == O_REG;
    int res = reg ? G(i->dr) : T_R;
    /* One bit less, which has the last bit shifted out */
    int prev = reg && !i->by_cl ? W_SRC : T_B;

    if (i->d == O_MEM) {
        a = T_V;
        ra = load_rmw(c, a, &i->m, sz);
    } else {
        a = get_reg(c, i->dr, sz, T_V);
    }
    if (i->op == SH_SAR && sz < 2) {
        sbfx(c, T_V, a, 0, 8 << sz);
        a = T_V;
    }

    if (i->by_cl) {
        /* The shifts take the count modulo 32, as x86 does */
        if (i->live) {
            ubfx(c, T_C, G(R_ECX), 0, 5);
            addi(c, T_X, T_C, -1, false);
            /* Not used if the count is 0 */
            w(c, by_reg[i->op] | T_X << 16 | a << 5 | prev);
            w(c, by_reg[i->op] | T_C << 16 | a << 5 | res);
        } else {
            w(c, by_reg[i->op] | G(R_ECX) << 16 | a << 5 | res);
        }
    } else if (i->op == SH_SHL) {
        if (i->live && n == 1) {
            mov(c, prev, a);
        } else if (i->live) {
            lsli(c, prev, a, n - 1);
        }
        lsli(c, res, a, n);
    } else {
        void (*shift)(DC *, int, int, int, int) = i->op == SH_SHR ? ubfx : sbfx;

        if (i->live && n == 1) {
            mov(c, prev, a);
        } else if (i->live) {
            shift(c, prev, a, n - 1, 33 - n);
        }
        shift(c, res, a, n, 32 - n);
    }

    if (i->d == O_MEM) {
        store_rmw(c, res, &i->m, sz, ra);
    } else if (!reg) {
        set_reg(c, i->dr, sz, res);
    }
    if (i->live && i->by_cl) {
        movi(c, T_X, flags + sz);
        subsi(c, WZR, T_C, 0);
        csel(c, W_DST, res, W_DST, NE);
        csel(c, W_SRC, prev, W_SRC, NE);
        csel(c, W_OP, T_X, W_OP, NE);
        c->cc = CC_UNKNOWN;
    } else if (i->live) {
        mov(c, W_DST, res);
        mov(c, W_SRC, prev);
        set_cc(c, flags, sz);
    }
    if (i->nzcv) {
        nzcv_logic(c, res, sz);
    }
}

static void emit_mul(DC *c, const Insn *i)
{
    int b;

    if (i->kind == K_IMUL) {
        int a = get_src(
            c, &(Insn){ .s = i->s, .sr = i->sr, .m = i->m, .sz = 2 }, T_V);

        if (i->op == 3) {
            movi(c, T_B, i->imm);
            b = T_B;
        } else {
            b = G(i->dr);
        }
        if (!i->live) {
            w(c, 0x1b007c00 | b << 16 | a << 5 | G(i->dr));
            return;
        }
        w(c, 0x9b207c00 | b << 16 | a << 5 | T_R); /* smull */
        mov(c, G(i->dr), T_R);
        w(c, 0xd360fc00 | T_R << 5 | T_X); /* lsr x, #32 */
        mov(c, W_DST, G(i->dr));
        /* The sign of the result, minus the high half */
        sbfx(c, T_B, G(i->dr), 31, 1);
        rrr(c, SUB, W_SRC, T_B, T_X, 0);
        set_cc(c, CC_OP_MULB, 2);
        return;
    }

    b = get_src(c, i, T_B);
    w(c, (i->sign ? 0x9b207c00 : 0x9ba07c00) | b << 16 | G(R_EAX) << 5 | T_R);
    mov(c, G(R_EAX), T_R);
    w(c, 0xd360fc00 | T_R << 5 | G(R_EDX));
    if (i->live) {
        mov(c, W_DST, G(R_EAX));
        if (i->sign) {
            sbfx(c, T_B, G(R_EAX), 31, 1);
            rrr(c, SUB, W_SRC, T_B, G(R_EDX), 0);
        } else {
            mov(c, W_SRC, G(R_EDX));
        }
        set_cc(c, CC_OP_MULB, 2);
    }
}

static void emit_mov(DC *c, const Insn *i)
{
    if (i->d == O_MEM) {
        int r = i->s == O_IMM && !i->imm ? WZR :
                i->s == O_REG && (i->sz || !(i->sr & 4)) ?
                                           G(i->sz ? i->sr : i->sr & 3) :
                                           get_src(c, i, T_V);

        store(c, r, &i->m, i->sz);
    } else if (i->sz == 2) {
        if (i->s == O_IMM) {
            movi(c, G(i->dr), i->imm);
        } else if (i->s == O_MEM) {
            load(c, G(i->dr), &i->m, 2, false);
        } else {
            mov(c, G(i->dr), G(i->sr));
        }
    } else {
        set_reg(c, i->dr, i->sz, get_src(c, i, T_V));
    }
}

static void emit_push(DC *c, int from)
{
    Mem m = stack_mem(-4);

    store(c, from, &m, 2);
    addi(c, G(R_ESP), G(R_ESP), -4, false);
}

/* ---- x87 ---- */

/* The register with ST(@n) */
static int st(DC *c, int n)
{
    return 8 + ((c->fp.top + n) & 7);
}

static void fp_push(DC *c)
{
    c->fp.top = (c->fp.top - 1) & 7;
    c->fp.tags |= 1 << c->fp.top;
    c->fp.tag_values &= ~(1 << c->fp.top);
}

static void fp_free(DC *c, int n)
{
    int reg = (c->fp.top + n) & 7;

    c->fp.mmx = false;
    c->fp.tags |= 1 << reg;
    c->fp.tag_values |= 1 << reg;
}

static void fp_pop(DC *c)
{
    fp_free(c, 0);
    c->fp.top = (c->fp.top + 1) & 7;
}

/* Load the memory operand of @i into @fd, in the current precision */
static void fp_load(DC *c, const Insn *i, int fd)
{
    if (i->isint) {
        load(c, T_V, &i->m, i->sz, i->sz == 1);
        /* scvtf from w or x */
        w(c, (i->sz == 3 ? 0x9e220000 : 0x1e220000) | c->dbl << 22 | T_V << 5 |
                 fd);
    } else if ((i->sz == 3) == c->dbl) {
        load(c, FP(fd), &i->m, i->sz, false);
    } else {
        load(c, FP(0), &i->m, i->sz, false);
        fp_convert(c, c->dbl, fd, 0);
    }
}

/* T_V = fd as an integer; @op converts it to 64 bits */
static void fp_to_int(DC *c, uint32_t op, bool dbl, int fd, int sz)
{
    w(c, op | dbl << 22 | fd << 5 | T_V);
    if (sz == 3) {
        /* INT64_MAX is only the result of an overflow */
        w(c, 0xb1000400 | T_V << 5 | WZR);
    } else {
        /* cmp x, w, sxth or sxtw */
        w(c, 0xeb200000 | (sz == 2 ? 0xc000 : 0xa000) | T_V << 16 | T_V << 5 |
                 WZR);
    }
    /* fccmp: not a number? */
    w(c, 0x1e200400 | dbl << 22 | fd << 16 | (sz == 3 ? VC : EQ) << 12 |
             fd << 5 | (sz == 3 ? 1 : 0));
    /* Then or if it does not fit, the lowest number */
    if (sz == 3) {
        w(c, 0xd2f00000 | T_B); /* mov x, #1 << 63 */
        csel(c, T_V, T_V, T_B, VC);
        c->p[-1] |= X;
    } else {
        movi(c, T_B, sz == 2 ? 0x80000000 : 0x8000);
        csel(c, T_V, T_V, T_B, EQ);
    }
}

static void fp_store(DC *c, const Insn *i)
{
    int from = st(c, 0);

    if (i->isint) {
        /* fcvtns, fcvtms, fcvtps, fcvtzs: x = ST0, by rounding control */
        static const uint32_t op[4] = {
            0x9e200000,
            0x9e300000,
            0x9e280000,
            0x9e380000,
        };
        int rc = (c->fp_key & IOS_FP_RC) >> IOS_FP_RC_SHIFT;

        fp_to_int(c, op[rc], c->dbl, from, i->sz);
        store(c, T_V, &i->m, i->sz);
    } else if ((i->sz == 3) == c->dbl) {
        store(c, FP(from), &i->m, i->sz);
    } else {
        fp_convert(c, !c->dbl, 0, from);
        store(c, FP(0), &i->m, i->sz);
    }
}

/* fd = ST0 fop ST(st), as in TCG's code also where only the kind of NaN counts
 */
static void fp_arith(DC *c, int fop, int fd, int a, int b)
{
    static const uint32_t op[8] = {
        [0] = FADD, [1] = FMUL, [4] = FSUB, [5] = FSUB, [6] = FDIV, [7] = FDIV,
    };

    if (fop == 5 || fop == 7) {
        fp3(c, op[fop], c->dbl, fd, b, a);
    } else {
        fp3(c, op[fop], c->dbl, fd, a, b);
    }
}

/*
 * T_V = C0, C2 and C3 from NZCV after fcmp, which stays: in the places they
 * have in the upper byte of the status word, and in the flags for CF, PF, ZF.
 */
static void fp_codes(DC *c)
{
    cset(c, T_V, LT); /* less or unordered: C0 */
    cset(c, T_B, VS); /* unordered: C2 */
    /* equal or unordered: C3 */
    w(c, 0x1a800400 | WZR << 16 | NE << 12 | T_B << 5 | T_R);
    rrr(c, ORR, T_V, T_V, T_B, 2);
    rrr(c, ORR, T_V, T_V, T_R, 6);
}

/* The x86 flags of @i from there, if something needs them */
static void fcom_flags(DC *c, const Insn *i)
{
    if (i->live) {
        fp_codes(c);
        mov(c, W_SRC, T_V);
        movi(c, W_DST, 0);
        movi(c, W_OP, CC_OP_EFLAGS);
        c->cc = CC_OP_EFLAGS;
    }
}

static void fp_const(DC *c, int fd, int n)
{
    /* 1, log2 10, log2 e, pi, log10 2, ln 2, 0, rounded to double */
    static const uint64_t value[7] = {
        0x3ff0000000000000,
        0x400a934f0979a371,
        0x3ff71547652b82fe,
        0x400921fb54442d18,
        0x3fd34413509f79ff,
        0x3fe62e42fefa39ef,
        0,
    };
    union {
        uint64_t i;
        double d;
    } dbl = { value[n] };
    union {
        float f;
        uint32_t i;
    } single = { dbl.d };

    if (n == 6) {
        fmov_from_gen(c, c->dbl, fd, WZR);
    } else if (n == 0) {
        w(c, 0x1e2e1000 | c->dbl << 22 | fd); /* fmov fd, #1.0 */
    } else if (c->dbl) {
        movi64(c, T_K, dbl.i);
        fmov_from_gen(c, true, fd, T_K);
    } else {
        movi(c, T_K, single.i);
        fmov_from_gen(c, false, fd, T_K);
    }
}

static void emit_fp(DC *c, const Insn *i)
{
    /* frintn, frintm, frintp, frintz */
    static const uint32_t round[4] = {
        0x1e244000,
        0x1e254000,
        0x1e24c000,
        0x1e25c000,
    };
    int a, b;

    switch (i->op) {
    case F_LD:
        fp_load(c, i, st(c, -1));
        fp_push(c);
        break;
    case F_ST:
        fp_store(c, i);
        break;
    case F_LDST:
        fmov(c, c->dbl, st(c, -1), st(c, i->st));
        fp_push(c);
        break;
    case F_STST:
        fmov(c, c->dbl, st(c, i->st), st(c, 0));
        break;
    case F_XCH:
        a = st(c, 0);
        b = st(c, i->st);
        if (a != b) {
            fmov(c, c->dbl, 0, a);
            fmov(c, c->dbl, a, b);
            fmov(c, c->dbl, b, 0);
        }
        break;
    case F_OP:
        b = st(c, i->st);
        if (i->s == O_MEM) {
            b = 0;
            fp_load(c, i, b);
        }
        fp_arith(c, i->fop, st(c, 0), st(c, 0), b);
        break;
    case F_OPR:
        /* The opcodes for the reverse operations are swapped here */
        a = st(c, i->st);
        fp_arith(c, i->fop >= 4 ? i->fop ^ 1 : i->fop, a, a, st(c, 0));
        break;
    case F_COM:
    case F_TST:
        b = st(c, i->st);
        if (i->s == O_MEM) {
            b = 0;
            fp_load(c, i, b);
        }
        fp3(c, i->op == F_TST ? FCMP0 : FCMP, c->dbl, 0, st(c, 0),
            i->op == F_TST ? 0 : b);
        fp_codes(c);
        /* C1 is 0 after a compare, TOP is not kept here */
        ldst(c, true, 0, false, T_V, W_ENV, ENV(fpus) + 1);
        break;
    case F_COMI:
        fp3(c, FCMP, c->dbl, 0, st(c, 0), st(c, i->st));
        fcom_flags(c, i);
        break;
    case F_CMOV:
        a = condition(c, i);
        /* fcsel */
        w(c, 0x1e200c00 | c->dbl << 22 | st(c, 0) << 16 | a << 12 |
                 st(c, i->st) << 5 | st(c, 0));
        break;
    case F_SIN:
    case F_COS:
        if (c->dbl) {
            fmov(c, true, 0, st(c, 0));
        } else {
            fp_convert(c, true, 0, st(c, 0));
        }
        far_branch(c, i->op == F_SIN ? thunk.sin : thunk.cos, true);
        if (c->dbl) {
            fmov(c, true, st(c, 0), 0);
        } else {
            fp_convert(c, false, st(c, 0), 0);
        }
        /* C2 = 0: the operand was in range, as TCG says of all */
        ldst(c, false, 0, false, T_V, W_ENV, ENV(fpus) + 1);
        logici(c, AND, T_V, T_V, ~4);
        ldst(c, true, 0, false, T_V, W_ENV, ENV(fpus) + 1);
        break;
    case F_CHS:
        fp3(c, FNEG, c->dbl, st(c, 0), st(c, 0), 0);
        break;
    case F_ABS:
        fp3(c, FABS, c->dbl, st(c, 0), st(c, 0), 0);
        break;
    case F_SQRT:
        fp3(c, FSQRT, c->dbl, st(c, 0), st(c, 0), 0);
        break;
    case F_RNDINT:
        fp3(c, round[(c->fp_key & IOS_FP_RC) >> IOS_FP_RC_SHIFT], c->dbl,
            st(c, 0), st(c, 0), 0);
        break;
    case F_CONST:
        fp_const(c, st(c, -1), i->st);
        fp_push(c);
        break;
    case F_FREE:
        fp_free(c, i->st);
        break;
    case F_STCW:
        ldst(c, false, 1, false, T_V, W_ENV, ENV(fpuc));
        store(c, T_V, &i->m, 1);
        break;
    case F_CLEX:
        ldst(c, false, 1, false, T_V, W_ENV, ENV(fpus));
        logici(c, AND, T_V, T_V, 0x7f00);
        ldst(c, true, 1, false, T_V, W_ENV, ENV(fpus));
        break;
    }
    for (int k = 0; k < i->pops; k++) {
        fp_pop(c);
    }
}

/* ---- SSE and MMX ---- */

/* The register that has XMM register @r, or MMX register @r - 8 */
static int vec_get(DC *c, int r)
{
    if (!(c->fp.vec_loaded & 1 << r)) {
        ldst_vec(c, false, r);
        c->fp.vec_loaded |= 1 << r;
    }
    return 16 + r;
}

/* The same to write all of it, or part of it after vec_get() */
static int vec_set(DC *c, int r)
{
    c->fp.vec_loaded |= 1 << r;
    c->fp.vec_changed |= 1 << r;
    return 16 + r;
}

/*
 * The right operand: a guest register, or memory in v0. As this may call C
 * code, it has to come before anything that uses temporaries.
 */
static int vec_src(DC *c, const Insn *i)
{
    if (i->s == O_MEM) {
        load(c, FP(0), &i->m, i->sz, false);
        return 0;
    }
    return vec_get(c, i->vs);
}

/* What every MMX instruction does to the x87 state */
static void enter_mmx(DC *c)
{
    if (!c->fp.mmx) {
        c->fp.top = 0;
        c->fp.tags = 0xff;
        c->fp.tag_values = 0;
        c->fp.mmx = true;
    }
}

/* d = the floats of a and b that @imm asks for */
static void vec_shuffle(DC *c, int d, int a, int b, int imm)
{
    int n[4] = { imm & 3, imm >> 2 & 3, imm >> 4 & 3, imm >> 6 & 3 };
    uint32_t op = 0;

    if (a == b && n[0] == n[1] && n[0] == n[2] && n[0] == n[3]) {
        vdup(c, 2, d, a, n[0]);
        return;
    }
    switch (imm) {
    case 0x44:
        op = 0x4ec03800; /* zip1 v.2d */
        break;
    case 0xee:
        op = 0x4ec07800; /* zip2 v.2d */
        break;
    case 0x88:
        op = 0x4e801800; /* uzp1 v.4s */
        break;
    case 0xdd:
        op = 0x4e805800; /* uzp2 v.4s */
        break;
    case 0x4e:
        op = 0x6e004000; /* ext, by 8 bytes */
        break;
    case 0xe4:
        if (d != a) {
            break;
        }
        if (a != b) {
            vins(c, 3, d, 1, b, 1);
        }
        return;
    }
    if (a == b) {
        switch (imm) {
        case 0x50:
            op = 0x4e803800; /* zip1 v.4s */
            break;
        case 0xfa:
            op = 0x4e807800; /* zip2 v.4s */
            break;
        case 0x39:
            op = 0x6e002000; /* ext, by 4 bytes */
            break;
        case 0x93:
            op = 0x6e006000; /* ext, by 12 bytes */
            break;
        case 0xb1:
            w(c, 0x4ea00800 | a << 5 | d); /* rev64 v.4s */
            return;
        }
    }
    if (op) {
        v3(c, op, d, a, b);
        return;
    }
    vdup(c, 2, 1, a, n[0]);
    if (n[1] != n[0]) {
        vins(c, 2, 1, 1, a, n[1]);
    }
    if (a != b || n[2] != n[0]) {
        vins(c, 2, 1, 2, b, n[2]);
    }
    if (a != b || n[3] != n[0]) {
        vins(c, 2, 1, 3, b, n[3]);
    }
    vmov(c, d, 1);
}

/* v1 = all bits where @imm is true for the floats of a and b */
static void vec_compare(DC *c, int imm, int a, int b)
{
    enum { FCMEQ = 0x4e20e400, FCMGE = 0x6e20e400, FCMGT = 0x6ea0e400 };

    switch (imm & 3) {
    case 0:
        v3(c, FCMEQ, 1, a, b);
        break;
    case 1:
        v3(c, FCMGT, 1, b, a);
        break;
    case 2:
        v3(c, FCMGE, 1, b, a);
        break;
    case 3:
        /* Both are numbers; the opposite is asked for with 3, not with 7 */
        v3(c, FCMEQ, 1, a, a);
        v3(c, FCMEQ, 2, b, b);
        v3(c, 0x4e201c00, 1, 1, 2); /* and */
        imm ^= 4;
        break;
    }
    if (imm & 4) {
        w(c, 0x6e205800 | 1 << 5 | 1); /* mvn */
    }
}

/* d = v1, or only its lowest float */
static void vec_result(DC *c, const Insn *i)
{
    if (i->low) {
        vec_get(c, i->vd);
        vins(c, 2, vec_set(c, i->vd), 0, 1, 0);
    } else {
        vmov(c, vec_set(c, i->vd), 1);
    }
}

static void emit_vec(DC *c, const Insn *i)
{
    int a, b, d;

    if (i->mmx) {
        enter_mmx(c);
    }
    switch (i->op) {
    case V_LOAD:
        load(c, FP(vec_set(c, i->vd)), &i->m, i->sz, false);
        break;
    case V_STORE:
        store(c, FP(vec_get(c, i->vs)), &i->m, i->sz);
        break;
    case V_STOREH:
        vdup(c, 3, 1, vec_get(c, i->vs), 1);
        store(c, FP(1), &i->m, 3);
        break;
    case V_MOV:
        b = vec_get(c, i->vs);
        vmov(c, vec_set(c, i->vd), b);
        break;
    case V_MOVLOW:
        b = vec_get(c, i->vs);
        vec_get(c, i->vd);
        vins(c, 2, vec_set(c, i->vd), 0, b, 0);
        break;
    case V_LOADL:
    case V_LOADH:
    case V_MOVHL:
    case V_MOVLH:
        b = vec_src(c, i);
        vec_get(c, i->vd);
        vins(c, 3, vec_set(c, i->vd), i->op == V_LOADH || i->op == V_MOVLH, b,
             i->op == V_MOVHL);
        break;
    case V_OP3:
    case V_OP3R:
        b = vec_src(c, i);
        a = vec_get(c, i->vd);
        d = i->low ? 1 : vec_set(c, i->vd);
        if (i->op == V_OP3) {
            v3(c, i->neon, d, a, b);
        } else {
            v3(c, i->neon, d, b, a);
        }
        if (i->low) {
            vec_result(c, i);
        }
        break;
    case V_ZERO:
        w(c, 0x6f00e400 | vec_set(c, i->vd)); /* movi v.2d, #0 */
        break;
    case V_SQRT:
    case V_RSQRT:
    case V_RCP:
        a = b = vec_src(c, i);
        if (i->op != V_RCP) {
            w(c, 0x6ea1f800 | b << 5 | 1); /* fsqrt */
            b = 1;
        }
        if (i->op != V_SQRT) {
            w(c, 0x4f03f600 | 2); /* fmov v.4s, #1.0 */
            v3(c, 0x6e20fc00, 1, 2, b); /* fdiv */
        }
        if (i->op == V_RSQRT) {
            /* The sign is always that of the operand; ARM has a NaN without */
            w(c, 0x4f046400 | 2); /* movi v.4s, #0x80, lsl #24 */
            v3(c, 0x6ea01c00, 1, a, 2); /* bit */
        }
        vec_result(c, i);
        break;
    case V_MIN:
    case V_MAX:
        /* d if it is really less or greater, else s: also for NaN, 0 and -0 */
        b = vec_src(c, i);
        a = vec_get(c, i->vd);
        if (i->op == V_MIN) {
            v3(c, 0x6ea0e400, 1, b, a); /* fcmgt */
        } else {
            v3(c, 0x6ea0e400, 1, a, b);
        }
        v3(c, 0x6e601c00, 1, a, b); /* bsl */
        vec_result(c, i);
        break;
    case V_CMP:
        b = vec_src(c, i);
        a = vec_get(c, i->vd);
        vec_compare(c, i->imm, a, b);
        vec_result(c, i);
        break;
    case V_SHUFPS:
        b = vec_src(c, i);
        a = vec_get(c, i->vd);
        vec_shuffle(c, vec_set(c, i->vd), a, b, i->imm);
        break;
    case V_PSHUFW:
        b = vec_src(c, i);
        vdup(c, 1, 1, b, i->imm & 3);
        for (int k = 1; k < 4; k++) {
            if ((i->imm >> 2 * k & 3) != (i->imm & 3)) {
                vins(c, 1, 1, k, b, i->imm >> 2 * k & 3);
            }
        }
        vmov(c, vec_set(c, i->vd), 1);
        break;
    case V_PACK:
        b = vec_src(c, i);
        a = vec_get(c, i->vd);
        v3(c, 0x4ec03800, 1, a, b); /* zip1 v.2d */
        w(c, i->neon | 1 << 5 | vec_set(c, i->vd));
        break;
    case V_MULH:
    case V_MADD:
        b = vec_src(c, i);
        a = vec_get(c, i->vd);
        d = vec_set(c, i->vd);
        v3(c, i->neon, 1, a, b);
        if (i->op == V_MULH) {
            w(c, 0x0f108400 | 1 << 5 | d); /* shrn v.4h, v.4s, #16 */
        } else {
            v3(c, 0x4ea0bc00, d, 1, 1); /* addp v.4s */
        }
        break;
    case V_SAD:
        b = vec_src(c, i);
        a = vec_get(c, i->vd);
        v3(c, 0x2e207400, 1, a, b); /* uabd v.8b */
        w(c, 0x2e303800 | 1 << 5 | vec_set(c, i->vd)); /* uaddlv h, v.8b */
        break;
    case V_SHIFTI:
        a = vec_get(c, i->vd);
        w(c, i->neon | a << 5 | vec_set(c, i->vd));
        break;
    case V_SHIFTR:
        b = vec_src(c, i);
        a = vec_get(c, i->vd);
        /* 64 is as good as anything above it, and fits the byte it is taken
         * from. To the right is a negative one. */
        fmov_to_gen(c, true, T_V, b);
        movi(c, T_B, 64);
        rrr(c, SUBS | X, WZR, T_V, T_B, 0);
        csel(c, T_V, T_V, T_B, LO);
        if (i->sign) {
            rrr(c, SUB, T_V, WZR, T_V, 0);
        }
        w(c, 0x4e020c00 | T_V << 5 | 1); /* dup v.8h, w */
        v3(c, i->neon, vec_set(c, i->vd), a, 1);
        break;
    case V_FROMGEN:
        fmov_from_gen(c, false, vec_set(c, i->vd), G(i->sr));
        break;
    case V_TOGEN:
        fmov_to_gen(c, false, G(i->dr), vec_get(c, i->vs));
        break;
    case V_MOVMSKPS:
        w(c, 0x6f210400 | vec_get(c, i->vs) << 5 | 1); /* ushr v.4s, #31 */
        fmov_to_gen(c, true, T_V, 1);
        w(c, 0x9eae0000 | 1 << 5 | T_B); /* fmov x, v.d[1] */
        /* orr x, x, x, lsr #31 */
        w(c, ORR | X | 1 << 22 | T_V << 16 | 31 << 10 | T_V << 5 | T_V);
        w(c, ORR | X | 1 << 22 | T_B << 16 | 31 << 10 | T_B << 5 | T_B);
        ubfx(c, G(i->dr), T_V, 0, 2);
        bfi(c, G(i->dr), T_B, 2, 2);
        break;
    case V_PMOVMSKB:
        fmov_to_gen(c, true, T_V, vec_get(c, i->vs));
        w(c, 0xd347fc00 | T_V << 5 | T_V); /* lsr x, x, #7 */
        /* and x, x, #0x0101010101010101 */
        w(c, 0x9200c000 | T_V << 5 | T_V);
        movi64(c, T_B, 0x0102040810204080);
        w(c, 0x9b007c00 | T_B << 16 | T_V << 5 | T_V); /* mul */
        w(c, 0xd378fc00 | T_V << 5 | G(i->dr)); /* lsr x, x, #56 */
        break;
    case V_PINSRW:
        a = i->sr;
        if (i->s == O_MEM) {
            load(c, T_V, &i->m, 1, false);
            a = T_V;
        } else {
            a = G(a);
        }
        vec_get(c, i->vd);
        /* ins v.h[], w */
        w(c, 0x4e001c00 | (i->imm << 2 | 2) << 16 | a << 5 | vec_set(c, i->vd));
        break;
    case V_PEXTRW:
        /* umov w, v.h[] */
        w(c, 0x0e003c00 | (i->imm << 2 | 2) << 16 | vec_get(c, i->vs) << 5 |
                 G(i->dr));
        break;
    case V_CVTSI2SS:
        a = G(i->sr);
        if (i->s == O_MEM) {
            load(c, T_V, &i->m, 2, false);
            a = T_V;
        }
        vec_get(c, i->vd);
        w(c, 0x1e220000 | a << 5 | 1); /* scvtf s, w */
        vins(c, 2, vec_set(c, i->vd), 0, 1, 0);
        break;
    case V_CVTSS2SI:
        /* fcvtzs or fcvtns x, s */
        fp_to_int(c, i->trunc ? 0x9e380000 : 0x9e200000, false, vec_src(c, i),
                  2);
        mov(c, G(i->dr), T_V);
        break;
    case V_CVTPI2PS:
        b = vec_src(c, i);
        vec_get(c, i->vd);
        w(c, 0x0e21d800 | b << 5 | 1); /* scvtf v.2s */
        vins(c, 3, vec_set(c, i->vd), 0, 1, 0);
        break;
    case V_CVTPS2PI:
        b = vec_src(c, i);
        /* fcvtzs or fcvtns v.2s. 0x80000000 unless it is less than 2^31. */
        w(c, (i->trunc ? 0x0ea1b800 : 0x0e21a800) | b << 5 | 1);
        w(c, 0x0f0265e0 | 2); /* movi v.2s, #0x4f, lsl #24 */
        w(c, 0x0f046400 | 3); /* movi v.2s, #0x80, lsl #24 */
        v3(c, 0x2ea0e400, 2, 2, b); /* fcmgt v.2s */
        v3(c, 0x2e601c00, 2, 1, 3); /* bsl */
        vmov(c, vec_set(c, i->vd), 2);
        break;
    }
}

/* COMISS and UCOMISS: the flags are as after fcomi */
static void emit_comis(DC *c, const Insn *i)
{
    int b = vec_src(c, i);

    fp3(c, FCMP, false, 0, vec_get(c, i->vd), b);
    fcom_flags(c, i);
}

static void emit_fnstsw(DC *c, const Insn *i)
{
    int top = WZR;

    if (i->d == O_REG && c->cur && i[-1].kind == K_FP &&
        (i[-1].op == F_COM || i[-1].op == F_TST)) {
        /* The upper byte was just made in T_V, except for TOP */
        ldst(c, false, 0, false, T_X, W_ENV, ENV(fpus));
        if (c->fp.top) {
            logici(c, ORR, T_V, T_V, c->fp.top << 3);
        }
        bfi(c, G(R_EAX), T_X, 0, 8);
        bfi(c, G(R_EAX), T_V, 8, 8);
        return;
    }
    ldst(c, false, 1, false, T_V, W_ENV, ENV(fpus));
    if (c->fp.top) {
        top = T_B;
        movi(c, top, c->fp.top);
    }
    bfi(c, T_V, top, 11, 3);
    if (i->d == O_MEM) {
        store(c, T_V, &i->m, 1);
    } else {
        set_reg(c, R_EAX, 1, T_V);
    }
}

/* Exceptions are only reported here, and hardly ever: TCG sets none */
static void emit_fwait(DC *c, const Insn *i)
{
    Slow *s = &c->slow[c->nslow++];

    ldst(c, false, 0, false, T_V, W_ENV, ENV(fpus));
    memset(s, 0, sizeof(*s));
    s->from = br_later(c, 0x37000000 | 7 << 19 | T_V); /* tbnz: ES */
    s->back = c->p;
    s->what = SLOW_FWAIT;
    s->insn = c->cur;
}

/* One MOVS, STOS or LODS. Which way it goes is only known when it runs. */
static void emit_str(DC *c, const Insn *i)
{
    const Mem from = { .base = R_ESI, .index = -1 };
    const Mem to = { .base = R_EDI, .index = -1 };
    int v = i->op == STR_STOS ? G(R_EAX) : T_R;

    if (i->op != STR_STOS) {
        load(c, v, &from, i->sz, false);
    }
    if (i->op != STR_LODS) {
        store(c, v, &to, i->sz);
    } else {
        set_reg(c, R_EAX, i->sz, v);
    }
    ldenv(c, T_V, ENV(df));
    if (i->op != STR_STOS) {
        rrr(c, ADD, G(R_ESI), G(R_ESI), T_V, i->sz);
    }
    if (i->op != STR_LODS) {
        rrr(c, ADD, G(R_EDI), G(R_EDI), T_V, i->sz);
    }
}

static void emit_rep(DC *c, const Insn *i)
{
    insn_pc(c, 0, c->cur);
    far_branch(c, thunk.rep[i->op][i->sz], true);
    if (c->hot) {
        /*
         * If it was not only a copy, the shared checks may be out of date: go
         * on in the other copy.
         */
        Slow *s = &c->slow[c->nslow++];

        memset(s, 0, sizeof(*s));
        s->what = SLOW_REP;
        s->insn = c->cur;
        s->from = br_later(c, CBZX | 1 << 24 | 0); /* cbnz x0 */
    }
}

/* EDX:EAX by a 32-bit number */
static void emit_div(DC *c, const Insn *i)
{
    int b = get_src(c, i, T_B);
    Slow *s;

    rrr(c, ORR | X, T_V, G(R_EAX), G(R_EDX), 32);
    if (i->sign) {
        w(c, 0x93407c00 | b << 5 | T_B); /* sxtw */
        w(c, 0x9ac00c00 | T_B << 16 | T_V << 5 | T_R); /* sdiv */
    } else {
        mov(c, T_B, b);
        w(c, 0x9ac00800 | T_B << 16 | T_V << 5 | T_R); /* udiv */
    }
    /* Exception if the result does not fit (cmp x, w, sxtw/uxtw) or b is 0 */
    w(c, 0xeb204000 | (i->sign ? 0x8000 : 0) | T_R << 16 | T_R << 5 | WZR);
    w(c, 0xfa400800 | EQ << 12 | T_B << 5 | 4);
    s = &c->slow[c->nslow++];
    memset(s, 0, sizeof(*s));
    s->from = br_later(c, BCOND | EQ);
    s->what = SLOW_DIV;
    s->insn = c->cur;
    /* msub: the rest */
    w(c, 0x1b008000 | T_B << 16 | T_V << 10 | T_R << 5 | G(R_EDX));
    mov(c, G(R_EAX), T_R);
}

/* ---- Leaving the block ---- */

static bool chain_ok(DC *c, uint32_t target)
{
    return !((target ^ c->pc0) & TARGET_PAGE_MASK) || tb_ios_xpage_enabled;
}

/* The x87 state in the key of the next block */
static uint32_t fp_key_now(DC *c)
{
    return (c->fp_key & (IOS_FP_RC | IOS_FP_SSE_RC)) | c->fp.top |
           (c->fp_regs ? IOS_FP_REGS : 0);
}

/* Continue at the pc in w0 */
static void go_lookup(DC *c)
{
    uint32_t *miss, key;

    if (c->lookup) {
        br_to(c, B, c->lookup);
        return;
    }
    c->lookup = c->p;
    key = lookup_key(0, c->tb->flags, fp_key_now(c)) >> 32;
    w(c, 0xf2c00000 | (key & 0xffff) << 5 | 0);
    w(c, 0xf2e00000 | key >> 16 << 5 | 0);
    miss = lookup_jump(c);
    patch(miss, c->p);
    far_branch(c, thunk.miss, false);
}

/* Jump to a known pc, linked like TCG's goto_tb @n */
static void go_direct(DC *c, int n, uint32_t target)
{
    if (c->exit_at[n]) {
        br_to(c, B, c->exit_at[n]);
        return;
    }
    if (!chain_ok(c, target)) {
        c->exit_at[n] = c->p;
        movi(c, 0, target);
        go_lookup(c);
        c->exit_pc[n] = target;
        return;
    }
    if ((target ^ c->pc0) & TARGET_PAGE_MASK) {
        c->tb->ios_xpage_jmp |= 1 << n;
    }
    c->exit_at[n] = c->p;
    c->exit_pc[n] = target;
    c->tb->ios_fast_jmp[n] = (char *)c->p - (char *)c->start[0];
    w(c, B);
}

/* A jump that the check for waiting loops looks at (see gen_jmp_rel) */
static bool is_short_loop(const Insn *i)
{
    int32_t diff = i->target - (i->pc + i->len);

    return (i->kind == K_JCC || i->kind == K_JMP) && diff < 0 && diff >= -64 &&
           ios_spin_yield_enabled();
}

/* The part of that check in translated code */
static void spin_check(DC *c, const Insn *i)
{
    if (!is_short_loop(i)) {
        return;
    }
    ldenv(c, 0, ENV(ios_spin_ctr));
    addi(c, 0, 0, 1, false);
    stenv(c, 0, ENV(ios_spin_ctr));
    logici(c, ANDS, WZR, 0, 0x7f);
    c->spin_at = br_later(c, BCOND | EQ);
    c->spin_back = c->p;
}

static void emit_jcc(DC *c, const Insn *i)
{
    int cond = condition(c, i);
    uint32_t *taken = br_later(c, BCOND | cond);

    go_direct(c, 0, c->next_pc);
    if (c->exit_at[1]) {
        /* The other copy has it, with the loop check in front */
        patch(taken, c->spin_at ? c->spin_at - 4 : c->exit_at[1]);
    } else {
        patch(taken, c->p);
        spin_check(c, i);
        go_direct(c, 1, i->target);
    }
}

static void exits(DC *c)
{
    TranslationBlock *tb = c->tb;
    uintptr_t rx_tb = (uintptr_t)rx(tb);
    char *base = (char *)c->start[0];

    if (c->spin_at) {
        patch(c->spin_at, c->p);
        movi(c, 16, c->in[c->n - 1].target);
        far_branch(c, thunk.spin, true);
        br_to(c, B, c->spin_back);
    }
    for (int n = 0; n < 2; n++) {
        if (!tb->ios_fast_jmp[n]) {
            continue;
        }
        tb->ios_fast_stub[n] = (char *)c->p - base;
        patch(c->exit_at[n], c->p);
        spill(c);
        if (c->fp_regs) {
            ldst_fpd(c, true);
        }
        /* From here on the same as tcg_out_goto_tb() and tcg_out_exit_tb() */
        tb->jmp_insn_offset[n] = (char *)c->p - base;
        w(c, B);
        w(c, 0xd61f0000 | 16 << 5);
        tb->jmp_reset_offset[n] = (char *)c->p - base;
        bti_j(c);
        movi(c, 0, c->exit_pc[n]);
        stenv(c, 0, ENV(eip));
        movi64(c, 0, rx_tb | n);
        far_branch(c, tcg_ios_tb_ret_addr(), false);
    }
    patch(c->exitreq, c->p);
    spill(c);
    if (c->fp_key & IOS_FP_REGS) {
        ldst_fpd(c, true);
    }
    movi64(c, 0, rx_tb | TB_EXIT_REQUESTED);
    far_branch(c, tcg_ios_tb_ret_addr(), false);
}

/* ---- The block ---- */

/* Follow what @i does to registers that are "start value + constant" */
static void sym_step(DC *c, const Insn *i)
{
    Sym *sp = &c->sym[R_ESP], bp = c->sym[R_EBP], t;
    uint8_t wr = regs_written(i);

    switch (i->kind) {
    case K_PUSH:
    case K_CALL:
    case K_CALLI:
        sp->off -= 4;
        return;
    case K_POP:
        sp->off += 4;
        c->sym[i->dr].base = -1;
        return;
    case K_RET:
        sp->off += 4 + i->imm;
        return;
    case K_LEAVE:
        *sp = bp;
        sp->off += 4;
        c->sym[R_EBP].base = -1;
        return;
    case K_XCHG:
        t = c->sym[i->dr];
        c->sym[i->dr] = c->sym[i->sr];
        c->sym[i->sr] = t;
        return;
    case K_MOV:
        if (i->sz == 2 && i->d == O_REG && i->s == O_REG) {
            c->sym[i->dr] = c->sym[i->sr];
            return;
        }
        break;
    case K_LEA:
        if (mem_sym(c, &i->m, &t)) {
            c->sym[i->dr] = t;
            return;
        }
        break;
    case K_ALU:
        if (i->sz == 2 && i->d == O_REG && i->s == O_IMM &&
            (i->op == ALU_ADD || i->op == ALU_SUB)) {
            c->sym[i->dr].off += i->op == ALU_ADD ? i->imm : -i->imm;
            return;
        }
        break;
    case K_INC:
    case K_DEC:
        if (i->sz == 2 && i->d == O_REG) {
            c->sym[i->dr].off += i->kind == K_INC ? 1 : -1;
            return;
        }
        break;
    }
    for (int r = 0; r < 8; r++) {
        if (wr & 1 << r) {
            c->sym[r].base = -1;
        }
    }
}

static void sym_reset(DC *c)
{
    for (int r = 0; r < 8; r++) {
        c->sym[r] = (Sym){ r, 0 };
    }
}

static void region_use(DC *c, Region *by_base, const Mem *m, int sz, bool wr,
                       bool aligned)
{
    Sym s;
    Region *g;
    int32_t lo, hi;

    if (!mem_sym(c, m, &s)) {
        return;
    }
    g = &by_base[s.base];
    lo = s.off;
    hi = lo + (1 << sz);
    if (lo < -2048 || hi > 2048) {
        return;
    }
    if (aligned && g->aligned && ((lo - g->align) & 15)) {
        return; /* only one of them can be right */
    }
    if (g->uses) {
        lo = MIN(lo, g->lo);
        hi = MAX(hi, g->hi);
        if (hi - lo > 256) {
            return;
        }
    }
    g->lo = lo;
    g->hi = hi;
    g->base = s.base;
    g->wr |= wr;
    if (aligned && !g->aligned) {
        g->aligned = true;
        g->align = s.off;
    }
    g->uses++;
}

/* Which registers' accesses share a check: up to two with the most accesses */
static void find_regions(DC *c)
{
    Region by_base[8] = { 0 };

    sym_reset(c);
    for (int k = 0; k < c->n; k++) {
        const Insn *i = &c->in[k];
        Mem push = stack_mem(-4), pop = stack_mem(0);

        if (i->s == O_MEM && i->kind != K_LEA) {
            region_use(c, by_base, &i->m, i->kind == K_MOVX ? i->ssz : i->sz,
                       false, i->aligned);
        }
        if (i->kind == K_STR) {
            Mem from = { .base = R_ESI, .index = -1 };
            Mem to = { .base = R_EDI, .index = -1 };

            if (i->op != STR_STOS) {
                region_use(c, by_base, &from, i->sz, false, false);
            }
            if (i->op != STR_LODS) {
                region_use(c, by_base, &to, i->sz, true, false);
            }
        }
        if (i->d == O_MEM) {
            bool wr =
                !(i->kind == K_TEST || (i->kind == K_ALU && i->op == ALU_CMP));

            region_use(c, by_base, &i->m, i->sz, wr, i->aligned);
        }
        switch (i->kind) {
        case K_PUSH:
        case K_CALL:
        case K_CALLI:
            region_use(c, by_base, &push, 2, true, false);
            break;
        case K_POP:
        case K_RET:
            region_use(c, by_base, &pop, 2, false, false);
            break;
        case K_LEAVE:
            pop.base = R_EBP;
            region_use(c, by_base, &pop, 2, false, false);
            break;
        }
        sym_step(c, i);
    }
    memset(c->rg, 0, sizeof(c->rg));
    for (int n = 0; n < 2; n++) {
        Region *best = &by_base[0];

        for (int r = 1; r < 8; r++) {
            if (by_base[r].uses > best->uses) {
                best = &by_base[r];
            }
        }
        if (best->uses < 2) {
            break;
        }
        c->rg[n] = *best;
        best->uses = 0;
    }
}

/* x13 or x14 = host address of the region; to the other copy if it can't be */
static uint32_t *region_check(DC *c, int n)
{
    const Region *g = &c->rg[n];
    int x = W_RG0 + n;
    uint32_t *fail;

    addi(c, T_A, G(g->base), g->lo, false);
    lsri(c, T_B, T_A, TARGET_PAGE_BITS);
    w(c, 0xf8607800 | T_B << 16 | (g->wr ? W_WMAP : W_RMAP) << 5 | x);
    ubfx(c, T_V, T_A, 0, TARGET_PAGE_BITS);
    if (g->aligned) {
        /* The bits that have to be 0 go above those of the page */
        int by = (g->align - g->lo) & 15, r = T_A;

        if (by) {
            r = T_B;
            addi(c, r, T_A, by, false);
        }
        bfi(c, T_V, r, TARGET_PAGE_BITS, 4);
    }
    w(c, 0x71000000 | (0x1000 - (g->hi - g->lo)) << 10 | T_V << 5 | WZR);
    w(c, 0xfa400800 | LS << 12 | x << 5 | 4);
    fail = br_later(c, BCOND | EQ);
    rrr(c, ADD | X, x, x, T_A, 0);
    return fail;
}

static void emit_insn(DC *c, const Insn *i)
{
    Mem m;
    int r;

    switch (i->kind) {
    case K_NOP:
        break;
    case K_MOV:
        emit_mov(c, i);
        break;
    case K_ALU:
        if (i->op == ALU_ADC || i->op == ALU_SBB) {
            emit_carry_alu(c, i);
            break;
        }
        /* fall through */
    case K_TEST:
        emit_alu(c, i);
        break;
    case K_LEA:
        mov(c, G(i->dr), ea(c, &i->m, G(i->dr)));
        break;
    case K_PUSH:
        emit_push(c, i->s == O_IMM && !i->imm ? WZR : get_src(c, i, T_V));
        break;
    case K_POP:
        m = stack_mem(0);
        if (i->dr == R_ESP) {
            load(c, G(R_ESP), &m, 2, false);
        } else {
            load(c, G(i->dr), &m, 2, false);
            addi(c, G(R_ESP), G(R_ESP), 4, false);
        }
        break;
    case K_INC:
    case K_DEC:
        emit_incdec(c, i);
        break;
    case K_NEG:
    case K_NOT:
        emit_negnot(c, i);
        break;
    case K_SHIFT:
        emit_shift(c, i);
        break;
    case K_IMUL:
    case K_MULHI:
        emit_mul(c, i);
        break;
    case K_DIV:
        emit_div(c, i);
        break;
    case K_CLD:
        movi(c, T_V, 1);
        stenv(c, T_V, ENV(df));
        break;
    case K_SFENCE:
        w(c, 0xd5033abf); /* dmb ishst */
        break;
    case K_EMMS:
        movi(c, T_V, 0x01010101);
        /* Too far from env for stp */
        stenv(c, T_V, ENV(fptags));
        stenv(c, T_V, ENV(fptags) + 4);
        c->fp.tags = 0;
        c->fp.mmx = false;
        break;
    case K_FWAIT:
        emit_fwait(c, i);
        break;
    case K_FNSTSW:
        emit_fnstsw(c, i);
        break;
    case K_FP:
        emit_fp(c, i);
        break;
    case K_VEC:
        emit_vec(c, i);
        break;
    case K_COMIS:
        emit_comis(c, i);
        break;
    case K_STR:
        emit_str(c, i);
        break;
    case K_REP:
        emit_rep(c, i);
        break;
    case K_MOVX:
        if (i->s == O_MEM) {
            load(c, G(i->dr), &i->m, i->ssz, i->sign);
        } else if (i->ssz) {
            (i->sign ? sbfx : ubfx)(c, G(i->dr), G(i->sr), 0, 16);
        } else {
            (i->sign ? sbfx : ubfx)(c, G(i->dr), G(i->sr & 3),
                                    i->sr & 4 ? 8 : 0, 8);
        }
        break;
    case K_XCHG:
        mov(c, T_V, G(i->dr));
        mov(c, G(i->dr), G(i->sr));
        mov(c, G(i->sr), T_V);
        break;
    case K_CDQ:
        sbfx(c, G(R_EDX), G(R_EAX), 31, 1);
        break;
    case K_CWDE:
        sbfx(c, G(R_EAX), G(R_EAX), 0, 16);
        break;
    case K_LEAVE:
        m = stack_mem(0);
        m.base = R_EBP;
        load(c, T_V, &m, 2, false);
        addi(c, G(R_ESP), G(R_EBP), 4, false);
        mov(c, G(R_EBP), T_V);
        break;
    case K_SETCC:
        r = condition(c, i);
        cset(c, T_R, r);
        if (i->d == O_MEM) {
            store(c, T_R, &i->m, 0);
        } else {
            set_reg(c, i->dr, 0, T_R);
        }
        break;
    case K_CMOV:
        if (i->s == O_MEM) {
            load(c, T_V, &i->m, 2, false);
            r = condition(c, i);
            csel(c, G(i->dr), T_V, G(i->dr), r);
        } else {
            r = condition(c, i);
            csel(c, G(i->dr), G(i->sr), G(i->dr), r);
        }
        break;

    case K_JCC:
        emit_jcc(c, i);
        break;
    case K_JMP:
        if (c->exit_at[0]) {
            br_to(c, B, c->spin_at ? c->spin_at - 4 : c->exit_at[0]);
        } else {
            spin_check(c, i);
            go_direct(c, 0, i->target);
        }
        break;
    case K_CALL:
        movi(c, T_V, i->pc + i->len);
        emit_push(c, T_V);
        go_direct(c, 0, i->target);
        break;
    case K_RET:
        m = stack_mem(0);
        load(c, 0, &m, 2, false);
        addi(c, G(R_ESP), G(R_ESP), 4 + i->imm, false);
        go_lookup(c);
        break;
    case K_JMPI:
        r = get_src(c, i, T_R);
        mov(c, 0, r);
        go_lookup(c);
        break;
    case K_CALLI:
        r = get_src(c, i, T_R);
        mov(c, T_R, r);
        movi(c, T_V, i->pc + i->len);
        emit_push(c, T_V);
        mov(c, 0, T_R);
        go_lookup(c);
        break;
    case K_FLDCW:
        load(c, T_V, &i->m, 1, false);
        mov(c, 17, T_V);
        movi(c, 0, i->pc + i->len); /* far_branch() may need w16 */
        far_branch(c, thunk.fldcw, false);
        break;
    }
}

/* Whether @i can fault, so that env has to be right */
static bool may_leave(const Insn *i)
{
    return i->s == O_MEM || i->d == O_MEM || i->kind == K_PUSH ||
           i->kind == K_POP || i->kind == K_LEAVE || i->kind == K_DIV ||
           i->kind == K_FWAIT || i->kind == K_STR || i->kind == K_REP;
}

/* Whether @i can call C code in the first copy, which changes v16-v31 */
static bool may_call(const Insn *i)
{
    switch (i->kind) {
    case K_ALU:
        return i->op == ALU_ADC || i->op == ALU_SBB;
    case K_INC:
    case K_DEC:
        return i->live & FC;
    case K_SETCC:
    case K_CMOV:
    case K_SHIFT:
        return true;
    case K_FP:
        return i->op == F_CMOV || i->op == F_SIN || i->op == F_COS;
    }
    return false;
}

static void body(DC *c, bool first)
{
    sym_reset(c);
    c->cc = CC_UNKNOWN;
    c->fp = (FpState){ .top = c->fp_key & IOS_FP_TOP,
                       .env_top = c->fp_key & IOS_FP_TOP };
    for (c->cur = 0; c->cur < c->n; c->cur++) {
        const Insn *i = &c->in[c->cur];

        /* K_REP goes to C and back in both copies, and then changes over */
        if (i->kind >= K_JCC || i->kind == K_REP || (!c->hot && may_leave(i))) {
            fp_commit(c, &c->fp);
        }
        if (may_call(i)) {
            vec_commit(c, &c->fp);
            c->fp.vec_loaded = 0;
        }
        if (first) {
            c->fp_at[c->cur] = c->fp;
        }
        c->again[c->cur] = c->p;
        if (first && c->cur) {
            c->start[c->cur] = c->p;
        }
        emit_insn(c, i);
        if (!c->hot) {
            vec_commit(c, &c->fp);
            c->fp.vec_loaded = 0;
        }
        sym_step(c, i);
        if (first) {
            tcg_ctx->gen_insn_end_off[c->cur] =
                (char *)c->p - (char *)c->start[0];
        }
    }
    c->again[c->n] = c->p;
    if (c->in[c->n - 1].kind < K_JCC) {
        fp_commit(c, &c->fp);
        go_direct(c, 0, c->next_pc);
    }
}

/*
 * Flags that code at @pc may read before it sets them. Only looks at a few
 * instructions in this block's page, up to the next jump; what it is not sure
 * of counts. As the block then depends on that code too, it is noted as @n.
 */
static uint8_t flags_live_at(DC *c, uint32_t pc, int n)
{
    const uint8_t *page = c->code - (c->pc0 & ~TARGET_PAGE_MASK);
    uint32_t start = pc & ~TARGET_PAGE_MASK, off = start;
    uint8_t open = FALL, live = 0;
    Insn i;

    if ((pc ^ c->pc0) & TARGET_PAGE_MASK) {
        return FALL;
    }
    for (int k = 0; k < LOOK_AHEAD && open; k++) {
        if (!decode(page + off, TARGET_PAGE_SIZE - off, 0, &i)) {
            break;
        }
        live |= flags_read(&i, FALL) & open;
        open &= ~flags_written(&i);
        off += i.len;
        if (i.kind >= K_JCC) {
            break;
        }
    }
    c->tb->ios_dep_off[n] = start;
    c->tb->ios_dep_len[n] = off - start;
    return live | open;
}

static void find_flags(DC *c)
{
    Insn *last = &c->in[c->n - 1];
    uint8_t live;

    /* Consumers that can use NZCV as the producer left them */
    for (int k = 1; k < c->n; k++) {
        Insn *i = &c->in[k], *p = i - 1;

        if (i->kind != K_JCC && i->kind != K_SETCC && i->kind != K_CMOV &&
            !(i->kind == K_FP && i->op == F_CMOV)) {
            continue;
        }
        if (i->kind == K_CMOV && i->s == O_MEM) {
            continue; /* its load comes first and changes NZCV */
        }
        if (k >= 3) {
            i->after_fcmp = fcom_test_cond(i);
            if (i->after_fcmp) {
                i->fused = p->quiet = true;
                continue;
            }
        }
        /* Look past those that change neither flags nor NZCV */
        while (p > c->in &&
               ((p->kind == K_MOV && p->d == O_REG && p->s != O_MEM) ||
                p->kind == K_LEA || p->kind == K_NOP ||
                (p->fused && p->d == O_REG && p->kind == K_SETCC) ||
                (p->fused && p->kind == K_CMOV) ||
                (p->fused && p->kind == K_FP))) {
            p--;
        }
        if (can_fuse(p, i->cond)) {
            i->fused = true;
            p->nzcv = true;
            p->need_c |= cond_reads(i->cond) & FC;
            p->need_s |= (i->cond & 14) != 4 && (i->cond & 14) != 10;
            if (p->kind == K_FP || p->kind == K_COMIS) {
                i->after_fcmp = fcomi_cond(i->cond);
            } else {
                p->parity = (i->cond & 14) == 10;
            }
        }
    }

    switch (last->kind) {
    case K_JCC:
        live =
            flags_live_at(c, last->target, 0) | flags_live_at(c, c->next_pc, 1);
        break;
    case K_JMP:
    case K_CALL:
        live = flags_live_at(c, last->target, 0);
        break;
    case K_RET:
    case K_JMPI:
    case K_CALLI:
        live = FALL;
        break;
    default:
        live = flags_live_at(c, c->next_pc, 0);
    }
    if (is_short_loop(last)) {
        /*
         * helper_ios_spin_check() takes a loop in which no register and no
         * flag changes for one that only waits. If it counts in memory, only
         * the flags show that.
         */
        for (int k = c->n - 1; k >= 0; k--) {
            const Insn *i = &c->in[k];

            if (flags_written(i)) {
                if (i->d == O_MEM || i->s == O_MEM) {
                    live = FALL;
                }
                break;
            }
        }
    }
    for (int k = c->n - 1; k >= 0; k--) {
        Insn *i = &c->in[k];

        i->live = live;
        live = (live & ~flags_written(i)) | flags_read(i, live);
    }
}

/* Whether @i works on the registers themselves */
static bool needs_fp_regs(const Insn *i)
{
    return i->kind == K_FP && i->op != F_STCW && i->op != F_CLEX &&
           i->op != F_FREE;
}

/*
 * Whether to take @i, given the x87 state. The host only rounds to nearest in
 * direct blocks (ios_fp_rounding). With any other rounding control, leave what
 * may round to TCG, except where the instruction itself says how.
 */
static bool fp_allowed(DC *c, const Insn *i)
{
    bool nearest = !(c->fp_key & (IOS_FP_RC | IOS_FP_SSE_RC));

    if (i->kind == K_VEC || i->kind == K_COMIS) {
        return !(c->tb->flags & (HF_EM_MASK | HF_TS_MASK)) && c->sse &&
               (!i->xmm || (c->tb->flags & HF_OSFXSR_MASK)) &&
               (!i->rounds || (nearest && ios_hard_sse)) && !(i->mmx && c->x87);
    }
    if (needs_fp_regs(i) && c->mmx) {
        return false;
    }
    if (i->kind == K_FWAIT) {
        return ~c->tb->flags & (HF_MP_MASK | HF_TS_MASK);
    }
    if (i->kind != K_FP && i->kind != K_FNSTSW && i->kind != K_EMMS &&
        i->kind != K_FLDCW) {
        return true;
    }
    if (!ios_hard_fpu || (c->tb->flags & (HF_EM_MASK | HF_TS_MASK))) {
        return false;
    }
    if (nearest || !needs_fp_regs(i)) {
        return true;
    }
    if (!c->fp_regs) {
        return false; /* converting them can round */
    }
    switch (i->op) {
    case F_LD:
    case F_COM:
        return i->s != O_MEM ||
               (c->dbl ? !i->isint || i->sz < 3 : !i->isint && i->sz == 2);
    case F_ST:
        return i->isint || c->dbl == (i->sz == 3) || !c->dbl;
    case F_CONST:
        return i->st == 0 || i->st == 6;
    case F_OP:
    case F_OPR:
    case F_SQRT:
    case F_SIN:
    case F_COS:
        return false;
    }
    return true;
}

/*
 * Log how many blocks this takes, and which opcodes kept it from others: @more
 * bytes at @unknown, or NULL.
 */
static void count_block(const uint8_t *unknown, int more)
{
    /* Two-byte opcodes, which start with 0f, from 256 on */
    static unsigned int direct, other, first[512];

    if (unknown) {
        other++;
        if (*unknown == 0xf3 && more > 2) {
            unknown++;
            more--;
        }
        first[*unknown == 0x0f && more > 1 ? 256 + unknown[1] : *unknown]++;
    } else {
        direct++;
    }
    if ((direct + other) % 8192) {
        return;
    }
    fprintf(stderr, "xemu_ios: direct: blocks=%u, by QEMU=%u because of",
            direct, other);
    for (int k = 0; k < 8; k++) {
        int max = 0;

        for (int i = 1; i < 512; i++) {
            max = first[i] > first[max] ? i : max;
        }
        fprintf(stderr, " %s%02x:%u", max < 256 ? "" : "0f", max & 0xff,
                first[max]);
        first[max] = 0;
    }
    fprintf(stderr, "\n");
    memset(first, 0, sizeof(first));
    direct = other = 0;
}

int ios_direct_translate(CPUState *cs, TranslationBlock *tb, vaddr pc,
                         const void *host_pc, int max_insns)
{
    /* Flags that make a block something else than plain flat ring 0 code */
    const uint32_t want = HF_PE_MASK | HF_CS32_MASK | HF_SS32_MASK;
    const uint32_t never = HF_CPL_MASK | HF_INHIBIT_IRQ_MASK | HF_ADDSEG_MASK |
                           HF_TF_MASK | HF_RF_MASK | HF_VM_MASK | HF_CS64_MASK;
    DC *c = &dc_state;
    uint32_t *fail[2] = { 0 }, *p0;
    int left = TARGET_PAGE_SIZE - (pc & ~TARGET_PAGE_MASK), off = 0;
    int slow_from = 0;

    if (!have_thunks || !tcg_ios_direct_on || !host_pc ||
        (uint32_t)tb->cs_base || (tb->flags & want) != want ||
        (tb->flags & never) || (tb->cflags & ~CF_CLUSTER_MASK) ||
        (char *)tcg_ctx->code_gen_ptr + 2 * MAX_CODE >
            (char *)tcg_ctx->code_gen_highwater) {
        return 0;
    }

    c->tb = tb;
    c->pc0 = pc;
    c->code = host_pc;
    c->n = 0;
    c->fp_key = tb->cs_base >> 32;
    c->fp_regs = c->fp_key & IOS_FP_REGS;
    c->dbl = tb->flags & HF_FPU_PC_MASK;
    c->has_fp = c->x87 = c->mmx = false;
    c->sse = !(~cpu_env(cs)->features[FEAT_1_EDX] & (CPUID_SSE | CPUID_MMX));
    while (c->n < MIN(MAX_INSNS, max_insns)) {
        Insn *i = &c->in[c->n];

        if (!decode(c->code + off, left - off, pc + off, i) ||
            !fp_allowed(c, i)) {
            if (c->n < MIN_INSNS) {
                if (off < left) {
                    count_block(c->code + off, left - off);
                }
                return 0;
            }
            break;
        }
        off += i->len;
        c->n++;
        if (i->kind == K_FP || i->kind == K_FNSTSW || i->kind == K_EMMS) {
            c->has_fp = true;
            c->x87 |= needs_fp_regs(i);
            c->fp_regs |= needs_fp_regs(i);
        } else if (i->kind == K_VEC || i->kind == K_COMIS) {
            c->has_fp = true;
            if (i->mmx) {
                c->mmx = true;
                c->fp_regs = false;
            }
        }
        if (i->kind >= K_JCC) {
            break;
        }
    }
    c->next_pc = pc + off;

    tb->ios_dep_len[0] = tb->ios_dep_len[1] = 0;
    count_block(NULL, 0);
    find_flags(c);
    find_regions(c);

    c->p = p0 = tcg_ctx->code_gen_ptr;
    c->start[0] = p0;
    c->nslow = 0;
    c->exit_at[0] = c->exit_at[1] = NULL;
    c->lookup = c->spin_at = c->spin_back = NULL;
    c->light = tcg_ios_light_barriers;
    memset(tb->ios_fast_jmp, 0, sizeof(tb->ios_fast_jmp));
    tb->jmp_reset_offset[0] = tb->jmp_reset_offset[1] = TB_JMP_OFFSET_INVALID;
    tb->jmp_insn_offset[0] = tb->jmp_insn_offset[1] = TB_JMP_OFFSET_INVALID;

    /* From TCG's code and the main loop */
    bti_j(c);
    for (int i = 0; i < 8; i += 2) {
        ldp(c, false, G(i), G(i + 1), W_ENV, i * 4);
    }
    reload_cc(c);
    reload_constants(c);
    if (c->fp_key & IOS_FP_REGS) {
        ldst_fpd(c, false);
    }

    /* From direct blocks */
    tb->ios_fast_off = (char *)c->p - (char *)p0;
    bti_j(c);
    ldst(c, false, 2, false, 0, W_ENV, CPUOFF(neg.icount_decr.u32));
    c->exitreq = br_later(c, 0x37000000 | 31 << 19 | 0); /* tbnz w0, #31 */

    if (c->fp_regs && !(c->fp_key & IOS_FP_REGS)) {
        far_branch(c, thunk.fp_regs, true);
    } else if (c->mmx && (c->fp_key & IOS_FP_REGS)) {
        far_branch(c, thunk.fp_mem, true);
    }
    for (int n = 0; n < 2; n++) {
        if (c->rg[n].uses) {
            fail[n] = region_check(c, n);
        }
    }
    c->hot = fail[0] || c->has_fp;
    body(c, true);
    if (c->hot) {
        int nslow = c->nslow;

        c->hot = false;
        for (int n = 0; n < 2; n++) {
            if (fail[n]) {
                patch(fail[n], c->p);
            }
        }
        body(c, false);
        slow_paths_again(c, nslow);
        slow_from = nslow;
    }
    slow_paths(c, slow_from);
    exits(c);

    if ((char *)c->p - (char *)p0 > MAX_BLOCK) {
        return 0;
    }
    tcg_ctx->gen_insn_data = c->insn_data;
    for (int k = 0; k < c->n; k++) {
        tcg_ctx->gen_insn_data[k * INSN_START_WORDS] = c->in[k].pc;
        /* env->cc_op is right whenever something looks */
        tcg_ctx->gen_insn_data[k * INSN_START_WORDS + 1] = CC_OP_DYNAMIC;
        tcg_ctx->gen_insn_data[k * INSN_START_WORDS + 2] = 0;
    }
    tb->size = off;
    tb->icount = c->n;
    flush_idcache_range((uintptr_t)rx(p0), (uintptr_t)p0,
                        (char *)c->p - (char *)p0);
    return (char *)c->p - (char *)p0;
}
#endif
