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
 *   x13 x14  host addresses of the shared checks
 *   others   temporary; x16 x17 x30 also in the shared code
 *
 * Whatever can fault or look at the guest goes through shared code that stores
 * the registers to env first. An instruction changes guest state only after
 * its last access that can fault, so the state is that of its start.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"

#if defined(CONFIG_IOS) && defined(__aarch64__)
#include "qemu/cacheflush.h"
#include "qemu/cacheinfo.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "cpu.h"
#include "helper-tcg.h"
#include "exec/helper-proto.h"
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
    /* The rest end the block */
    K_JCC,
    K_JMP,
    K_CALL,
    K_RET,
    K_JMPI,
    K_CALLI,
};

enum { ALU_ADD, ALU_OR, ALU_ADC, ALU_SBB, ALU_AND, ALU_SUB, ALU_XOR, ALU_CMP };
enum { SH_SHL = 4, SH_SHR = 5, SH_SAR = 7 };
enum { O_NONE, O_REG, O_MEM, O_IMM };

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
    uint8_t len, kind, op, sz; /* sz: 0 = 8, 1 = 16, 2 = 32 bits */
    uint8_t d, s; /* what the operands are (O_*) */
    uint8_t dr, sr; /* their registers */
    uint8_t cond;
    bool by_cl, sign;
    uint8_t ssz; /* source size of MOVX */
    uint32_t imm, target;
    Mem m;
    /* From the liveness pass */
    uint8_t live; /* flags read after it, other than through NZCV */
    bool fused; /* takes its condition from NZCV */
    bool nzcv; /* has to leave NZCV for a fused one */
    bool need_c; /* ... which looks at the carry */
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

static bool decode_0f(Reader *r, Insn *i, int osz)
{
    int op = rd8(r);

    switch (op) {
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
    return false;
}

/* False: not one of ours */
static bool decode_one(Reader *r, Insn *i)
{
    int osz = 2, op, x;

    i->m.base = i->m.index = -1;
    for (;;) {
        op = rd8(r);
        if (op == 0x66) {
            osz = 1;
        } else if (op == 0x64) {
            i->m.fs = true;
        } else if (op != 0x26 && op != 0x2e && op != 0x36 && op != 0x3e) {
            break; /* those segments are flat here */
        }
        if (r->bad) {
            return false;
        }
    }
    i->sz = op & 1 ? osz : 0;

    switch (op) {
    case 0x0f:
        return decode_0f(r, i, osz);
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
    }
    return 0;
}

/* Whether @c can use the NZCV that @p leaves */
static bool can_fuse(const Insn *p, int c)
{
    if ((c & 14) == 10) {
        return false; /* parity */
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
        return 1 << R_EAX | 1 << R_EDX;
    case K_CDQ:
        return 1 << R_EDX;
    case K_CWDE:
        return 1 << R_EAX;
    case K_LEAVE:
        return 1 << R_ESP | 1 << R_EBP;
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
    int uses;
} Region;

enum { SLOW_LD, SLOW_ST, SLOW_RMW };

typedef struct Slow {
    uint8_t what, sz, rt, ra;
    bool sign;
    bool checked; /* not here because of the alignment */
    uint8_t insn;
    uint32_t *from, *access, *back;
} Slow;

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
    uint32_t *again[MAX_INSNS]; /* of the copy that checks everything */

    Slow slow[MAX_SLOW];
    int nslow;
    uint32_t *exit_at[2]; /* the fast jumps */
    uint32_t exit_pc[2];
    uint32_t *exitreq, *lookup;
    uint32_t *spin_at, *spin_back;
    bool light;
} DC;

static DC dc_state;

/*
 * Lookup cache for returns and indirect jumps: fast entries of direct blocks,
 * then normal entries of all others.
 */
#define LOOKUP_BITS 12
typedef struct LookupEntry {
    uint64_t key; /* pc | flags << 32 */
    const void *entry;
} LookupEntry;
static LookupEntry lookup_cache[2][1 << LOOKUP_BITS] QEMU_ALIGNED(16);
static bool lookup_cache_used;

/* Shared code, as addresses to run */
static struct {
    const void *ld[3], *st[3], *cc, *spin, *miss;
} thunk;
static bool have_thunks;

static unsigned int lookup_index(uint32_t pc)
{
    return (pc ^ pc >> 10) & ((1 << LOOKUP_BITS) - 1);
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

/* Load or store [xn + off]; sz as in Insn, 3 for 64 bits */
static void ldst(DC *c, bool store, int sz, bool sign, int rt, int xn, int off)
{
    uint32_t op = (uint32_t)sz << 30 | (store ? 0 : sign ? 3 << 22 : 1 << 22);

    if (off >= 0 && !(off & ((1 << sz) - 1)) && off >> sz < 0x1000) {
        w(c, 0x39000000 | op | off >> sz << 10 | xn << 5 | rt);
    } else {
        g_assert(off >= -256 && off < 256);
        w(c, 0x38000000 | op | (off & 0x1ff) << 12 | xn << 5 | rt);
    }
}

/* The same at [xn + zero-extended wm] */
static void ldst_reg(DC *c, bool store, int sz, bool sign, int rt, int xn,
                     int wm)
{
    uint32_t op = (uint32_t)sz << 30 | (store ? 0 : sign ? 3 << 22 : 1 << 22);

    w(c, 0x38204800 | op | wm << 16 | xn << 5 | rt);
}

static void ldp(DC *c, bool x, int a, int b, int xn, int off)
{
    w(c, (x ? 0xa9400000 : 0x29400000) | (off / (x ? 8 : 4) & 0x7f) << 15 |
             b << 10 | xn << 5 | a);
}

static void stp(DC *c, bool x, int a, int b, int xn, int off)
{
    w(c, (x ? 0xa9000000 : 0x29000000) | (off / (x ? 8 : 4) & 0x7f) << 15 |
             b << 10 | xn << 5 | a);
}

static void ldenv(DC *c, int rt, int off)
{
    ldst(c, false, 2, false, rt, W_ENV, off);
}

static void stenv(DC *c, int rt, int off)
{
    ldst(c, true, 2, false, rt, W_ENV, off);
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

#define ENV(f) offsetof(CPUX86State, f)
#define CPUOFF(f) ((int)offsetof(CPUState, f) - (int)sizeof(CPUState))
/* In the frame of TCG's prologue: its temporaries, unused between blocks */
#define FRAME TCG_STATIC_CALL_ARGS_SIZE

QEMU_BUILD_BUG_ON(ENV(regs) != 0);
QEMU_BUILD_BUG_ON(ENV(cc_src) != ENV(cc_dst) + 4);
QEMU_BUILD_BUG_ON(ENV(cc_op) > 252);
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
    MemOpIdx oi = make_memop_idx(sz | MO_LE, TCG_IOS_PAGE_MAP_MMU_IDX);

    save_temps(c);
    spill(c);
    /* As after a helper that may do I/O in TCG's code */
    movi(c, 1, 1);
    ldst(c, true, 0, false, 1, W_ENV, CPUOFF(neg.can_do_io));
    if (store) {
        rrr(c, ORR | X, 4, WZR, 0, 0);
        mov(c, 2, 17);
        movi(c, 3, oi);
    } else {
        rrr(c, ORR | X, 3, WZR, 0, 0);
        movi(c, 2, oi);
    }
    mov(c, 1, 16);
    rrr(c, ORR | X, 0, WZR, W_ENV, 0);
    call(c, fn);
    reload_cc(c);
    reload_constants(c);
    restore_temps(c);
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
    thunk.st[0] = thunk_mem(c, true, 0, helper_stb_mmu);
    thunk.st[1] = thunk_mem(c, true, 1, helper_stw_mmu);
    thunk.st[2] = thunk_mem(c, true, 2, helper_stl_mmu);
    thunk.cc = thunk_cc(c);
    thunk.spin = thunk_spin(c);
    thunk.miss = thunk_miss(c);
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
    unsigned int i = lookup_index(tb->pc);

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

static const void *direct_lookup(CPUX86State *env)
{
    uint32_t flags;
    uint64_t cs_base;
    vaddr pc;
    TranslationBlock *tb;

    x86_tb_state(env, &pc, &cs_base, &flags);
    tb = tb_ios_direct_lookup(env_cpu(env), pc, cs_base, flags);
    if (!tb) {
        return tcg_code_gen_epilogue;
    }
    lookup_cache[!tb->ios_fast_off][lookup_index(pc)] =
        (LookupEntry){ pc | (uint64_t)flags << 32,
                       tb->tc.ptr + tb->ios_fast_off };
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
            o + (1 << sz) <= g->hi) {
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
    bool aligned =
        m->base < 0 && m->index < 0 && !m->fs && !(m->disp & ((1 << sz) - 1));

    lsri(c, 16, ra, TARGET_PAGE_BITS);
    /* ldr x17, [map, x16, lsl #3] */
    w(c, 0xf8607800 | 16 << 16 | (store ? W_WMAP : W_RMAP) << 5 | 17);
    if (sz && !aligned) {
        logici(c, ANDS, WZR, ra, (1 << sz) - 1);
        /* ccmp x17, #0, #Z, eq */
        w(c, 0xfa400800 | EQ << 12 | 17 << 5 | 4);
        s->from = br_later(c, BCOND | EQ);
    } else {
        s->from = br_later(c, CBZX | 17);
    }
    s->what = what;
    s->checked = aligned;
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

/* @m: only the CPU itself looks at the stack */
static void barrier_store(DC *c, const Mem *m)
{
    Sym s;

    if (!c->light) {
        w(c, 0xd5033bbf); /* dmb ish */
    } else if (!mem_sym(c, m, &s) || s.base != R_ESP) {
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
    s->sz = sz;
    s->sign = false;
    s->rt = rt;
    s->ra = ra;
    s->insn = c->cur;
}

static void slow_paths(DC *c, int first)
{
    for (int i = first; i < c->nslow; i++) {
        Slow *s = &c->slow[i];
        int sz = s->sz;
        intptr_t d;

        patch(s->from, c->p);
        if (sz && !s->checked) {
            /* Not aligned, but in one page: the check was good otherwise */
            uint32_t *real = br_later(c, CBZX | 17), *cross;

            ubfx(c, 16, s->ra, 0, 12);
            w(c, 0x71000000 | (0x1000 - (1 << sz)) << 10 | 16 << 5 | WZR);
            cross = br_later(c, BCOND | HI);
            br_to(c, B, s->access);
            patch(real, c->p);
            patch(cross, c->p);
        }
        mov(c, 16, s->ra);
        if (s->what == SLOW_ST) {
            mov(c, 17, s->rt);
        }
        /* adr x0, just after the start of the instruction's code */
        d = c->start[s->insn] + 1 - c->p;
        w(c, 0x10000000 | (d & 0x7ffff) << 5 | 0);
        far_branch(c, s->what == SLOW_ST ? thunk.st[sz] : thunk.ld[sz], true);
        if (s->what != SLOW_ST) {
            if (s->sign) {
                sbfx(c, s->rt, 0, 0, 8 << sz);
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
    for (int i = 0; i < n; i++) {
        patch(c->slow[i].from, c->again[c->slow[i].insn]);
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

    if (i->fused) {
        const Insn *p = i;

        do {
            p--;
        } while (!p->nzcv);
        /* An addition leaves the x86 carry, not the opposite */
        if (p->kind == K_ALU && p->op == ALU_ADD && (cond & 14) == 2) {
            return arm[cond] ^ 1;
        }
        return arm[cond];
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
            } else if (op == ALU_AND && i->nzcv && !i->need_c) {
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
            if (i->nzcv) {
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
        if (logic) {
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

/* ---- Leaving the block ---- */

static bool chain_ok(DC *c, uint32_t target)
{
    return !((target ^ c->pc0) & TARGET_PAGE_MASK) || tb_ios_xpage_enabled;
}

/* Continue at the pc in w0 */
static void go_lookup(DC *c)
{
    uint32_t *miss;

    if (c->lookup) {
        br_to(c, B, c->lookup);
        return;
    }
    c->lookup = c->p;
    w(c, 0xf2c00000 | (c->tb->flags & 0xffff) << 5 | 0);
    w(c, 0xf2e00000 | c->tb->flags >> 16 << 5 | 0);
    w(c, EOR | 1 << 22 | 10 << 10 | 0 << 16 | 0 << 5 | 1);
    /* ubfiz x1, x1, #4, #LOOKUP_BITS */
    w(c, 0xd3400000 | 60 << 16 | (LOOKUP_BITS - 1) << 10 | 1 << 5 | 1);
    rrr(c, ADD | X, 1, W_LOOK, 1, 0);
    ldp(c, true, 2, 3, 1, 0);
    rrr(c, SUBS | X, WZR, 2, 0, 0);
    miss = br_later(c, BCOND | NE);
    w(c, 0xd61f0000 | 3 << 5);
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

static void region_use(DC *c, Region *by_base, const Mem *m, int sz, bool wr)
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
                       false);
        }
        if (i->d == O_MEM) {
            bool wr =
                !(i->kind == K_TEST || (i->kind == K_ALU && i->op == ALU_CMP));

            region_use(c, by_base, &i->m, i->sz, wr);
        }
        switch (i->kind) {
        case K_PUSH:
        case K_CALL:
        case K_CALLI:
            region_use(c, by_base, &push, 2, true);
            break;
        case K_POP:
        case K_RET:
            region_use(c, by_base, &pop, 2, false);
            break;
        case K_LEAVE:
            pop.base = R_EBP;
            region_use(c, by_base, &pop, 2, false);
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
    }
}

static void body(DC *c, bool first)
{
    sym_reset(c);
    c->cc = CC_UNKNOWN;
    for (c->cur = 0; c->cur < c->n; c->cur++) {
        const Insn *i = &c->in[c->cur];

        c->again[c->cur] = c->p;
        if (first && c->cur) {
            c->start[c->cur] = c->p;
        }
        emit_insn(c, i);
        sym_step(c, i);
        if (first) {
            tcg_ctx->gen_insn_end_off[c->cur] =
                (char *)c->p - (char *)c->start[0];
        }
    }
    if (c->in[c->n - 1].kind < K_JCC) {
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

        if (i->kind != K_JCC && i->kind != K_SETCC && i->kind != K_CMOV) {
            continue;
        }
        if (i->kind == K_CMOV && i->s == O_MEM) {
            continue; /* its load comes first and changes NZCV */
        }
        /* Look past those that change neither flags nor NZCV */
        while (p > c->in &&
               ((p->kind == K_MOV && p->d == O_REG && p->s != O_MEM) ||
                p->kind == K_LEA || p->kind == K_NOP ||
                (p->fused && p->d == O_REG && p->kind == K_SETCC) ||
                (p->fused && p->kind == K_CMOV))) {
            p--;
        }
        if (can_fuse(p, i->cond)) {
            i->fused = true;
            p->nzcv = true;
            p->need_c |= cond_reads(i->cond) & FC;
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

/* Log how many blocks this takes, and which opcodes kept it from others */
static void count_block(const uint8_t *unknown)
{
    static unsigned int direct, other, first[256];

    if (unknown) {
        other++;
        first[*unknown]++;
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

        for (int i = 1; i < 256; i++) {
            max = first[i] > first[max] ? i : max;
        }
        fprintf(stderr, " %02x:%u", max, first[max]);
        first[max] = 0;
    }
    fprintf(stderr, "\n");
    memset(first, 0, sizeof(first));
    direct = other = 0;
}

int ios_direct_translate(CPUState *cs, TranslationBlock *tb, uint64_t pc,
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

    if (!have_thunks || !tcg_ios_direct_on || !host_pc || tb->cs_base ||
        (tb->flags & want) != want || (tb->flags & never) ||
        (tb->cflags & ~CF_CLUSTER_MASK) ||
        (char *)tcg_ctx->code_gen_ptr + 2 * MAX_CODE >
            (char *)tcg_ctx->code_gen_highwater) {
        return 0;
    }

    c->tb = tb;
    c->pc0 = pc;
    c->code = host_pc;
    c->n = 0;
    while (c->n < MIN(MAX_INSNS, max_insns)) {
        Insn *i = &c->in[c->n];

        if (!decode(c->code + off, left - off, pc + off, i)) {
            if (c->n < MIN_INSNS) {
                if (off < left) {
                    count_block(c->code + off);
                }
                return 0;
            }
            break;
        }
        off += i->len;
        c->n++;
        if (i->kind >= K_JCC) {
            break;
        }
    }
    c->next_pc = pc + off;

    tb->ios_dep_len[0] = tb->ios_dep_len[1] = 0;
    count_block(NULL);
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

    /* From direct blocks */
    tb->ios_fast_off = (char *)c->p - (char *)p0;
    bti_j(c);
    ldst(c, false, 2, false, 0, W_ENV, CPUOFF(neg.icount_decr.u32));
    c->exitreq = br_later(c, 0x37000000 | 31 << 19 | 0); /* tbnz w0, #31 */

    for (int n = 0; n < 2; n++) {
        if (c->rg[n].uses) {
            fail[n] = region_check(c, n);
        }
    }
    c->hot = fail[0];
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
