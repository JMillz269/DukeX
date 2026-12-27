/*
 * iOS: opt-in sampling profiler for the emulated CPU thread
 *
 * About 500 times a second the sampler stops the vCPU thread for a moment,
 * copies its registers and lets it go. Names are looked up afterwards, because
 * looking them up while the vCPU is stopped could deadlock on a lock it holds.
 *
 * Only symbols the library exports can be named. A function that is not
 * exported is reported under the nearest exported symbol before it, so read
 * the names as "in or near".
 *
 * Other threads are sampled as well: some register for it, the rest is only
 * looked at while it runs.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "qemu/atomic.h"
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/arm/thread_status.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <pthread.h>
#include "xemu-ios-tcg-profile.h"
#include "qemu/xemu-ios-exec-stats.h"

#define SAMPLE_US 2000
#define WINDOW_US (5 * 1000 * 1000)
#define MAX_HOST 512
#define MAX_GUEST 1024
#define TOP_HOST 14
#define TOP_GUEST 8
#define TOP_EIP 6
#define MAX_EIP 2048
#define MAX_DUMPED 24

typedef struct HostEntry {
    const void *key; /* symbol name pointer, or image name pointer */
    const char *name;
    unsigned int count;
} HostEntry;

typedef struct GuestEntry {
    uint64_t page;
    unsigned int count;
    bool used;
} GuestEntry;

static mach_port_t vcpu_port;
static uintptr_t jit_lo, jit_hi;
static uint64_t (*guest_pc_fn)(void *);
static bool (*guest_read_fn)(void *, uint64_t, void *, size_t);
static bool (*block_at_fn)(uintptr_t, XemuIosProfileBlock *);
static void *guest_pc_opaque;

/* Symbols of our own image, including ones dladdr() hides as <redacted>. */
typedef struct Sym {
    uintptr_t addr;
    const char *name;
} Sym;

static Sym *syms;
static size_t num_syms;

static int by_sym_addr(const void *a, const void *b)
{
    uintptr_t x = ((const Sym *)a)->addr, y = ((const Sym *)b)->addr;

    return x < y ? -1 : x > y;
}

typedef struct Symtab {
    const struct nlist_64 *nl;
    uint32_t nsyms;
    const char *strtab;
    intptr_t slide;
    uintptr_t text_lo, text_hi;
} Symtab;

static bool find_symtab(Symtab *tab)
{
    Dl_info self;
    const struct mach_header_64 *hdr;
    const struct load_command *lc;
    const struct symtab_command *st = NULL;
    const struct segment_command_64 *linkedit = NULL;
    intptr_t slide = 0;

    if (!dladdr((void *)find_symtab, &self) || !self.dli_fbase) {
        return false;
    }
    hdr = self.dli_fbase;
    if (hdr->magic != MH_MAGIC_64) {
        return false;
    }
    lc = (const void *)(hdr + 1);
    for (uint32_t i = 0; i < hdr->ncmds; i++) {
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const void *)lc;

            if (!strcmp(seg->segname, "__TEXT")) {
                slide = (intptr_t)hdr - (intptr_t)seg->vmaddr;
                tab->text_lo = (uintptr_t)hdr;
                tab->text_hi = (uintptr_t)hdr + seg->vmsize;
            } else if (!strcmp(seg->segname, "__LINKEDIT")) {
                linkedit = seg;
            }
        } else if (lc->cmd == LC_SYMTAB) {
            st = (const void *)lc;
        }
        lc = (const void *)((const char *)lc + lc->cmdsize);
    }
    if (!st || !linkedit || st->nsyms > 8000000) {
        return false;
    }

    tab->nl = (const void *)((uintptr_t)linkedit->vmaddr + slide +
                             (st->symoff - linkedit->fileoff));
    tab->strtab = (const char *)((uintptr_t)linkedit->vmaddr + slide +
                                 (st->stroff - linkedit->fileoff));
    tab->nsyms = st->nsyms;
    tab->slide = slide;
    return true;
}

/* Address of a symbol for code or data of our image, or 0 */
static uintptr_t symbol_addr(const Symtab *tab, uint32_t i)
{
    const struct nlist_64 *nl = &tab->nl[i];

    if ((nl->n_type & N_STAB) || (nl->n_type & N_TYPE) != N_SECT ||
        !nl->n_value || !nl->n_un.n_strx) {
        return 0;
    }
    return (uintptr_t)nl->n_value + tab->slide;
}

static void load_symbols(void)
{
    Symtab tab;
    size_t n = 0;

    if (!find_symtab(&tab)) {
        return;
    }
    syms = g_new(Sym, tab.nsyms);
    for (uint32_t i = 0; i < tab.nsyms; i++) {
        uintptr_t addr = symbol_addr(&tab, i);

        if (!addr) {
            continue;
        }
        syms[n].addr = addr;
        syms[n].name = tab.strtab + tab.nl[i].n_un.n_strx;
        n++;
    }
    qsort(syms, n, sizeof(syms[0]), by_sym_addr);
    num_syms = n;
    fprintf(stderr, "xemu_ios: tcg-profile: %zu symbols in own image\n", n);
}

/* A symbol further away than this is not the one: the table has holes */
#define MAX_SYM_DISTANCE 0x10000

/* For a few addresses, without keeping a sorted copy of the table */
void xemu_ios_profile_names(const uintptr_t *pcs, const char **names, int n)
{
    g_autofree uintptr_t *best = g_new0(uintptr_t, n);
    Symtab tab;

    memset(names, 0, n * sizeof(*names));
    if (!find_symtab(&tab)) {
        return;
    }
    for (uint32_t i = 0; i < tab.nsyms; i++) {
        uintptr_t addr = symbol_addr(&tab, i);

        for (int j = 0; addr && j < n; j++) {
            if (addr <= pcs[j] && addr > best[j] &&
                pcs[j] - addr < MAX_SYM_DISTANCE) {
                best[j] = addr;
                names[j] = tab.strtab + tab.nl[i].n_un.n_strx;
            }
        }
    }
}

void xemu_ios_profile_own_code(uintptr_t *lo, uintptr_t *hi)
{
    Symtab tab = { 0 };

    if (!find_symtab(&tab)) {
        tab.text_lo = tab.text_hi = 0;
    }
    *lo = tab.text_lo;
    *hi = tab.text_hi;
}

static const char *find_symbol(uintptr_t pc)
{
    size_t lo = 0, hi = num_syms;

    while (lo < hi) {
        size_t mid = (lo + hi) / 2;

        if (syms[mid].addr <= pc) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo && pc - syms[lo - 1].addr < MAX_SYM_DISTANCE) {
        return syms[lo - 1].name;
    }
    return NULL;
}

typedef struct EipEntry {
    uint64_t block;
    unsigned int count;
    bool used;
} EipEntry;

static EipEntry eips[MAX_EIP];
static uint64_t dumped_pages[MAX_DUMPED];
static unsigned int num_dumped;

/*
 * System library code (other images) whose symbols dladdr() reports as
 * <redacted>: label it with the library name, and find the first caller in
 * our own image (or JIT code) by walking frame pointers while the vCPU thread
 * is suspended.
 */
#define MAX_FRAMES XEMU_IOS_PROFILE_FRAMES
static uintptr_t stack_lo, stack_hi;
static GHashTable *image_names;   /* dli_fbase -> "<redacted>@lib" */
static GHashTable *sys_callers;   /* "leaf <- caller" -> count */
static unsigned int sys_samples;

static const char *image_label(const Dl_info *info)
{
    const char *name;

    if (!image_names) {
        image_names = g_hash_table_new(NULL, NULL);
    }
    name = g_hash_table_lookup(image_names, info->dli_fbase);
    if (!name) {
        const char *base = info->dli_fname ? strrchr(info->dli_fname, '/') : NULL;

        base = base ? base + 1 : (info->dli_fname ? info->dli_fname : "?");
        name = g_strdup_printf("<redacted>@%s", base);
        g_hash_table_insert(image_names, info->dli_fbase, (gpointer)name);
    }
    return name;
}

static const char *own_or_jit_name(uintptr_t pc)
{
    const char *name;

    if (pc >= jit_lo && pc < jit_hi) {
        return "JIT";
    }
    name = find_symbol(pc);
    return name;
}

/* Lock and wait wrappers: report who called them as well. */
static bool is_wait_wrapper(const char *name)
{
    static const char *const prefixes[] = {
        "_qemu_mutex_lock", "_qemu_rec_mutex_lock", "_qemu_mutex_unlock",
        "_bql_lock", "_bql_unlock", "_qemu_cond_", "_qemu_sem_",
        "_qemu_event_", "_qemu_lockcnt_", "_qemu_mutex_trylock",
    };

    for (size_t i = 0; i < G_N_ELEMENTS(prefixes); i++) {
        if (g_str_has_prefix(name, prefixes[i]) ||
            g_str_has_prefix(name, prefixes[i] + 1)) {
            return true;
        }
    }
    return false;
}

static void add_sys_caller(const char *leaf, const uintptr_t *frames,
                           unsigned int nframes)
{
    char key[256];
    const char *chain[4];
    unsigned int depth = 0, real = 0;
    int len;

    /*
     * First own/JIT frame, then keep going past lock wrappers until two
     * callers that are not wrappers have been found.
     */
    for (unsigned int i = 0; i < nframes && depth < G_N_ELEMENTS(chain) &&
                             real < 2; i++) {
        const char *name = own_or_jit_name(frames[i]);

        if (!name || (depth && !strcmp(name, chain[depth - 1]))) {
            continue;
        }
        if (depth == 0 && !is_wait_wrapper(name)) {
            chain[depth++] = name;
            break;
        }
        chain[depth++] = name;
        if (!is_wait_wrapper(name)) {
            real++;
        }
    }
    len = g_snprintf(key, sizeof(key), "%s", leaf);
    if (!depth) {
        g_strlcat(key, "<-?", sizeof(key));
    }
    for (unsigned int i = 0; i < depth && len < (int)sizeof(key); i++) {
        len += g_snprintf(key + len, sizeof(key) - len, "<-%s", chain[i]);
    }
    if (!sys_callers) {
        sys_callers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    }
    gpointer v = g_hash_table_lookup(sys_callers, key);
    g_hash_table_replace(sys_callers, g_strdup(key),
                         GUINT_TO_POINTER(GPOINTER_TO_UINT(v) + 1));
    sys_samples++;
}

typedef struct CallerCount {
    const char *name;
    unsigned int count;
} CallerCount;

static int by_caller_count(const void *a, const void *b)
{
    return (int)((const CallerCount *)b)->count -
           (int)((const CallerCount *)a)->count;
}

static void report_sys_callers(unsigned int total)
{
    char line[2048];
    size_t n;
    GHashTableIter it;
    gpointer k, v;
    CallerCount *all;
    unsigned int used = 0;

    if (!sys_callers || !total) {
        return;
    }
    all = g_new(CallerCount, g_hash_table_size(sys_callers));
    g_hash_table_iter_init(&it, sys_callers);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        all[used++] = (CallerCount){ k, GPOINTER_TO_UINT(v) };
    }
    qsort(all, used, sizeof(all[0]), by_caller_count);
    n = g_snprintf(line, sizeof(line),
                   "xemu_ios: tcg-profile: system code %.1f%%, by caller:",
                   100.0 * sys_samples / total);
    for (unsigned int i = 0; i < used && i < 12 && n < sizeof(line) - 128; i++) {
        n += g_snprintf(line + n, sizeof(line) - n, " %s=%.1f%%", all[i].name,
                        100.0 * all[i].count / total);
    }
    fprintf(stderr, "%s\n", line);
    g_free(all);
    g_hash_table_remove_all(sys_callers);
    sys_samples = 0;
}

static HostEntry host[MAX_HOST];
static unsigned int host_used;
static GuestEntry guest[MAX_GUEST];
static unsigned int samples, in_jit, unknown, failed;

static void add_host(const void *key, const char *name)
{
    for (unsigned int i = 0; i < host_used; i++) {
        if (host[i].key == key) {
            host[i].count++;
            return;
        }
    }
    if (host_used < MAX_HOST) {
        host[host_used++] = (HostEntry){ key, name, 1 };
    }
}

/*
 * Samples in the address check that translated code runs before each guest
 * load or store. prepare_host_addr() in tcg/aarch64/tcg-target.c.inc emits it
 * as one fixed run of instructions, so it can be recognised from the code
 * around the sampled pc. There are two kinds: the TLB lookup, and the direct
 * page map (XEMU_IOS_PAGE_MAP). Keep the patterns here in step with that
 * function: if they no longer match, the reported share drops to zero.
 *
 * A sample lands on the instruction the core was waiting to finish, so the
 * shares are an estimate, and an upper limit on what a cheaper check can save.
 */
#define MEM_STEPS 10

typedef struct MemStep {
    uint32_t mask, value;
    const char *name;
    bool optional;
} MemStep;

/* The last step is the access itself: ldr/str wD, [x17, wA, uxtw] */
static const MemStep mem_kinds[2][MEM_STEPS] = {
    {
        /* TLB lookup */
        { 0xffc07fff, 0xa9404670, "ldp" },    /* ldp x16, x17, [x19, #tlb] */
        { 0xffe003ff, 0x8a400210, "index" },  /* and x16, x16, xA, lsr #n */
        { 0xffffffff, 0x8b100231, "entry" },  /* add x17, x17, x16 */
        { 0xbffff3ff, 0xb9400230, "tag" },    /* ldr w16, [x17, #0 or #8] */
        { 0xffffffff, 0xf9400e31, "addend" }, /* ldr x17, [x17, #24] */
        { 0x7fc0001f, 0x1100001e, "last", true }, /* add w30, wA, #size - 1 */
        { 0x7f80001f, 0x1200001e, "page" },   /* and w30, wA, #page mask */
        { 0x7fffffff, 0x6b1e021f, "cmp" },    /* cmp w16, w30 */
        { 0xff00001f, 0x54000001, "branch" }, /* b.ne slow path */
        { 0x3f200fe0, 0x38200a20, "access" },
    },
    {
        /* Direct page map */
        { 0xfffffc1f, 0x530c7c10, "page" },   /* lsr w16, wA, #12 */
        { 0xffffffff, 0x91600391, "wbase", true }, /* add x17, x28, #8 MB */
        { 0xfffffc1f, 0xf8707811, "slot" },   /* ldr x17, [xB, x16, lsl #3] */
        { 0xff80001f, 0x7200001f, "align", true }, /* tst wA, #align mask */
        { 0xfffffc1f, 0x12002c1e, "offset", true }, /* and w30, wA, #0xfff */
        { 0xffc003ff, 0x710003df, "edge", true }, /* cmp w30, #last start */
        { 0xffff0fff, 0xfa400a24, "valid", true }, /* ccmp x17, #0, #4, ok */
        { 0xff00001f, 0x54000000, "branch", true }, /* b.eq slow path */
        { 0xff00001f, 0xb4000011, "zero", true }, /* cbz x17, slow path */
        { 0x3f200fe0, 0x38200a20, "access" },
    },
};

static unsigned int mem_hits[2][2][MEM_STEPS]; /* [kind][is_write][step] */

/*
 * Which step of a guest memory access of the given kind the instruction at
 * @pc is, or -1. Only reads code between @lo and @hi.
 */
static int classify_mem(int kind, uintptr_t pc, uintptr_t lo, uintptr_t hi,
                        bool *is_write)
{
    const MemStep *steps = mem_kinds[kind];

    for (unsigned int back = 0; back < MEM_STEPS; back++) {
        const uint32_t *insn = (const uint32_t *)pc - back;
        int found = -1;

        if ((uintptr_t)insn < lo) {
            return -1;
        }
        if ((*insn & steps[0].mask) != steps[0].value) {
            continue;
        }
        *is_write = false;
        for (int step = 0; step < MEM_STEPS; step++) {
            if ((uintptr_t)(insn + 1) > hi) {
                return -1;
            }
            if ((*insn & steps[step].mask) != steps[step].value) {
                if (steps[step].optional) {
                    continue;
                }
                /* A 16-byte access ends in other instructions. */
                return step == MEM_STEPS - 1 ? found : -1;
            }
            if (kind == 0 && step == 3) {
                *is_write = *insn & 0xc00; /* addr_write, not addr_read */
            } else if (kind == 1 && step == 1) {
                *is_write = true;
            }
            if ((uintptr_t)insn == pc) {
                found = step;
            }
            insn++;
        }
        return found;
    }
    return -1;
}

static void add_mem(uintptr_t pc)
{
    for (int kind = 0; kind < 2; kind++) {
        bool is_write = false;
        int step = classify_mem(kind, pc, jit_lo, jit_hi, &is_write);

        if (step >= 0) {
            mem_hits[kind][is_write][step]++;
            return;
        }
    }
}

static void report_mem(void)
{
    static const char *const kind_names[2] = { "tlb", "page map" };
    char line[768];
    unsigned int check[2] = { 0, 0 }, access = 0;
    size_t n;

    if (!in_jit) {
        return;
    }
    for (int kind = 0; kind < 2; kind++) {
        for (int wr = 0; wr < 2; wr++) {
            for (int step = 0; step < MEM_STEPS - 1; step++) {
                check[wr] += mem_hits[kind][wr][step];
            }
            access += mem_hits[kind][wr][MEM_STEPS - 1];
        }
    }
    n = g_snprintf(line, sizeof(line),
                   "xemu_ios: tcg-profile: guest memory: check=%.1f%% "
                   "(read=%.1f%% write=%.1f%%) access=%.1f%% of the thread | "
                   "check=%.1f%% access=%.1f%% of jit | samples by step:",
                   100.0 * (check[0] + check[1]) / samples,
                   100.0 * check[0] / samples, 100.0 * check[1] / samples,
                   100.0 * access / samples,
                   100.0 * (check[0] + check[1]) / in_jit,
                   100.0 * access / in_jit);
    for (int kind = 0; kind < 2; kind++) {
        n += g_snprintf(line + n, sizeof(line) - n, " %s:", kind_names[kind]);
        for (int step = 0; step < MEM_STEPS; step++) {
            n += g_snprintf(line + n, sizeof(line) - n, " %s=%u",
                            mem_kinds[kind][step].name,
                            mem_hits[kind][0][step] + mem_hits[kind][1][step]);
        }
    }
    fprintf(stderr, "%s\n", line);
    memset(mem_hits, 0, sizeof(mem_hits));
}

/*
 * Samples in translated code by block, summed over BLOCK_WINDOWS windows. The
 * direct translator keeps no guest pc in env while it runs, so the block comes
 * from the host pc. The place in the block is logged too: translating the
 * dumped guest code again shows which instructions the time went to.
 */
#define BLOCK_WINDOWS 6
#define TOP_BLOCKS 40
#define TOP_PLACES 60
/* Load of the exit request and the branch on it, after a bti */
#define ENTRY_BYTES 12

enum { PART_LOAD, PART_ENTRY, PART_BODY, PART_BARRIER, PART_LEAVE, PART_QEMU,
       PART_SHARED, NUM_PARTS };

static GHashTable *places; /* guest pc << 14 | host instruction -> count */
static unsigned int part_hits[NUM_PARTS];
static unsigned int block_windows;

/* The guest pc of the block, or 0 */
static uint64_t add_block(uintptr_t pc)
{
    XemuIosProfileBlock b;
    gpointer key;
    int part;

    if (!block_at_fn || !block_at_fn(pc, &b)) {
        /* Code that blocks share, mostly around calls */
        part_hits[PART_SHARED]++;
        return 0;
    }
    if (!b.entry) {
        part = PART_QEMU;
    } else if (b.offset < b.entry) {
        part = PART_LOAD;
    } else if (b.offset < b.entry + ENTRY_BYTES) {
        part = PART_ENTRY;
    } else if (b.stubs && b.offset >= b.stubs) {
        part = PART_LEAVE;
    } else if ((*(const uint32_t *)pc & 0xfffff0ff) == 0xd50330bf) { /* dmb */
        part = PART_BARRIER;
    } else {
        part = PART_BODY;
    }
    part_hits[part]++;

    if (!places) {
        places = g_hash_table_new(NULL, NULL);
    }
    key = (gpointer)(uintptr_t)(b.pc << 14 | (b.offset / 4 & 0x3fff));
    g_hash_table_insert(places, key, GUINT_TO_POINTER(
        GPOINTER_TO_UINT(g_hash_table_lookup(places, key)) + 1));
    return b.pc;
}

typedef struct Place {
    uint64_t key;
    unsigned int count;
} Place;

static int by_place_count(const void *a, const void *b)
{
    return (int)((const Place *)b)->count - (int)((const Place *)a)->count;
}

static int by_place_key(const void *a, const void *b)
{
    uint64_t x = ((const Place *)a)->key, y = ((const Place *)b)->key;

    return x < y ? -1 : x > y;
}

static void dump_page(uint64_t page);

static void report_blocks(void)
{
    static const char *const part_names[NUM_PARTS] = {
        "load_state", "entry", "body", "barrier", "leave", "by_qemu", "shared",
    };
    char line[3072];
    unsigned int total = 0, used = 0, blocks = 0;
    GHashTableIter it;
    gpointer k, v;
    Place *all, *block;
    size_t n;

    if (++block_windows < BLOCK_WINDOWS) {
        return;
    }
    block_windows = 0;
    for (int i = 0; i < NUM_PARTS; i++) {
        total += part_hits[i];
    }
    if (!total || !places) {
        return;
    }

    n = g_snprintf(line, sizeof(line),
                   "xemu_ios: tcg-profile: translated code: samples=%u", total);
    for (int i = 0; i < NUM_PARTS; i++) {
        n += g_snprintf(line + n, sizeof(line) - n, " %s=%.1f%%", part_names[i],
                        100.0 * part_hits[i] / total);
    }
    fprintf(stderr, "%s\n", line);

    all = g_new(Place, g_hash_table_size(places));
    block = g_new(Place, g_hash_table_size(places));
    g_hash_table_iter_init(&it, places);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        all[used++] = (Place){ (uintptr_t)k, GPOINTER_TO_UINT(v) };
    }
    qsort(all, used, sizeof(all[0]), by_place_key);
    for (unsigned int i = 0; i < used; i++) {
        uint64_t pc = all[i].key >> 14;

        if (!blocks || block[blocks - 1].key != pc) {
            block[blocks++] = (Place){ pc, 0 };
        }
        block[blocks - 1].count += all[i].count;
    }
    qsort(block, blocks, sizeof(block[0]), by_place_count);
    n = g_snprintf(line, sizeof(line),
                   "xemu_ios: tcg-profile: blocks (%u):", blocks);
    for (unsigned int i = 0; i < blocks && i < TOP_BLOCKS; i++) {
        n += g_snprintf(line + n, sizeof(line) - n, " 0x%" PRIx64 "=%u",
                        block[i].key, block[i].count);
    }
    fprintf(stderr, "%s\n", line);

    qsort(all, used, sizeof(all[0]), by_place_count);
    n = g_snprintf(line, sizeof(line), "xemu_ios: tcg-profile: places:");
    for (unsigned int i = 0; i < used && i < TOP_PLACES; i++) {
        n += g_snprintf(line + n, sizeof(line) - n, " 0x%" PRIx64 "+0x%x=%u",
                        all[i].key >> 14, (unsigned int)(all[i].key & 0x3fff) * 4,
                        all[i].count);
    }
    fprintf(stderr, "%s\n", line);

    for (unsigned int i = 0; i < blocks && i < 8; i++) {
        dump_page(block[i].key >> 12);
    }
    g_free(all);
    g_free(block);
    g_hash_table_remove_all(places);
    memset(part_hits, 0, sizeof(part_hits));
}

/*
 * Samples inside helper_cc_compute_all, by the guest eip the CPU state
 * holds at that moment (synced at block boundaries, so usually the start
 * of the translated block that calls the helper).
 */
#define MAX_CC_BLOCKS 64
static struct {
    uint64_t block;
    unsigned int count;
} cc_blocks[MAX_CC_BLOCKS];
static unsigned int cc_blocks_used, cc_samples;
static uint64_t cc_dumped[32];
static unsigned int cc_num_dumped;

static void add_cc_block(uint64_t pc)
{
    uint64_t block = pc >> 4;

    cc_samples++;
    for (unsigned int i = 0; i < cc_blocks_used; i++) {
        if (cc_blocks[i].block == block) {
            cc_blocks[i].count++;
            return;
        }
    }
    if (cc_blocks_used < MAX_CC_BLOCKS) {
        cc_blocks[cc_blocks_used].block = block;
        cc_blocks[cc_blocks_used].count = 1;
        cc_blocks_used++;
    }
}

static int by_cc_count(const void *a, const void *b)
{
    return (int)((const typeof(cc_blocks[0]) *)b)->count -
           (int)((const typeof(cc_blocks[0]) *)a)->count;
}

static void report_cc_blocks(unsigned int total)
{
    char line[1024];
    size_t n;

    if (!cc_samples) {
        return;
    }
    qsort(cc_blocks, cc_blocks_used, sizeof(cc_blocks[0]), by_cc_count);
    n = g_snprintf(line, sizeof(line),
                   "xemu_ios: tcg-profile: cc_compute_all %.1f%% by guest "
                   "block:", 100.0 * cc_samples / total);
    for (unsigned int i = 0; i < cc_blocks_used && i < 10; i++) {
        n += g_snprintf(line + n, sizeof(line) - n, " 0x%08" PRIx64 "=%.0f%%",
                        cc_blocks[i].block << 4,
                        100.0 * cc_blocks[i].count / cc_samples);
    }
    fprintf(stderr, "%s\n", line);

    /* 96 bytes from 32 bytes before each of the top blocks, once each */
    for (unsigned int i = 0; i < cc_blocks_used && i < 4 && guest_read_fn;
         i++) {
        uint64_t addr = (cc_blocks[i].block << 4) - 32;
        uint8_t bytes[96];
        bool seen = false;

        for (unsigned int j = 0; j < cc_num_dumped; j++) {
            seen |= cc_dumped[j] == addr;
        }
        if (seen || cc_num_dumped == G_N_ELEMENTS(cc_dumped) ||
            !guest_read_fn(guest_pc_opaque, addr, bytes, sizeof(bytes))) {
            continue;
        }
        cc_dumped[cc_num_dumped++] = addr;
        n = g_snprintf(line, sizeof(line),
                       "xemu_ios: tcg-profile: cc code 0x%08" PRIx64 ":", addr);
        for (unsigned int k = 0; k < sizeof(bytes); k++) {
            n += g_snprintf(line + n, sizeof(line) - n, "%02x", bytes[k]);
        }
        fprintf(stderr, "%s\n", line);
    }
    cc_blocks_used = 0;
    cc_samples = 0;
}

/* Device accesses and timer callbacks (counted in memory.c/qemu-timer.c). */
static int by_io_total(const void *a, const void *b)
{
    const XemuIosIoStat *x = a, *y = b;
    uint64_t tx = x->reads + x->writes, ty = y->reads + y->writes;

    return tx < ty ? 1 : tx > ty ? -1 : 0;
}

static int by_timer_count(const void *a, const void *b)
{
    const XemuIosTimerStat *x = a, *y = b;

    return x->count < y->count ? 1 : x->count > y->count ? -1 : 0;
}

static void report_devices(double seconds)
{
    static XemuIosIoStat io[XEMU_IOS_IO_SLOTS];
    static XemuIosTimerStat tm[XEMU_IOS_TIMER_SLOTS];
    char line[2048];
    size_t n;
    unsigned int nio = 0, ntm = 0;

    for (unsigned int i = 0; i < XEMU_IOS_IO_SLOTS; i++) {
        XemuIosIoStat *e = &xemu_ios_io_stats[i];

        if (qatomic_read(&e->mr) && (e->reads || e->writes)) {
            io[nio++] = *e;
        }
        e->reads = e->writes = e->vcpu = e->nolock = 0;
    }
    for (unsigned int i = 0; i < XEMU_IOS_TIMER_SLOTS; i++) {
        XemuIosTimerStat *e = &xemu_ios_timer_stats[i];

        if (qatomic_read(&e->cb) && e->count) {
            tm[ntm++] = *e;
        }
        e->count = 0;
    }
    qsort(io, nio, sizeof(io[0]), by_io_total);
    n = g_snprintf(line, sizeof(line), "xemu_ios: io:");
    for (unsigned int i = 0; i < nio && i < 14 && n < sizeof(line) - 120; i++) {
        uint64_t total = io[i].reads + io[i].writes;

        n += g_snprintf(line + n, sizeof(line) - n,
                        " %s r=%.0f/s w=%.0f/s vcpu=%.0f%% nobql=%.0f%%",
                        io[i].name ? io[i].name : "?", io[i].reads / seconds,
                        io[i].writes / seconds, 100.0 * io[i].vcpu / total,
                        100.0 * io[i].nolock / total);
    }
    fprintf(stderr, "%s\n", line);

    qsort(tm, ntm, sizeof(tm[0]), by_timer_count);
    n = g_snprintf(line, sizeof(line), "xemu_ios: timers:");
    for (unsigned int i = 0; i < ntm && i < 12 && n < sizeof(line) - 100; i++) {
        const char *sym = find_symbol((uintptr_t)tm[i].cb);
        Dl_info info;

        if (!sym && dladdr(tm[i].cb, &info) && info.dli_sname) {
            sym = info.dli_sname;
        }
        n += g_snprintf(line + n, sizeof(line) - n, " %s=%.0f/s",
                        sym ? sym : "?", tm[i].count / seconds);
    }
    fprintf(stderr, "%s\n", line);
}

static void add_guest(uint64_t pc)
{
    uint64_t page = pc >> 12;
    unsigned int i = (page * 0x9E3779B97F4A7C15ULL) >> 54; /* 10 bits */

    for (unsigned int n = 0; n < MAX_GUEST; n++, i = (i + 1) % MAX_GUEST) {
        if (!guest[i].used) {
            guest[i] = (GuestEntry){ page, 1, true };
            return;
        }
        if (guest[i].page == page) {
            guest[i].count++;
            return;
        }
    }
}

static void add_eip(uint64_t pc)
{
    uint64_t block = pc >> 4;
    unsigned int i = (block * 0x9E3779B97F4A7C15ULL) >> 53; /* 11 bits */

    for (unsigned int n = 0; n < MAX_EIP; n++, i = (i + 1) % MAX_EIP) {
        if (!eips[i].used) {
            eips[i] = (EipEntry){ block, 1, true };
            return;
        }
        if (eips[i].block == block) {
            eips[i].count++;
            return;
        }
    }
}

static int by_eip_count(const void *a, const void *b)
{
    return (int)((const EipEntry *)b)->count - (int)((const EipEntry *)a)->count;
}

/* The guest code of a page, once */
static void dump_page(uint64_t page)
{
    static uint8_t bytes[4096];
    char line[1100];

    if (!guest_read_fn || num_dumped == MAX_DUMPED) {
        return;
    }
    for (unsigned int i = 0; i < num_dumped; i++) {
        if (dumped_pages[i] == page) {
            return;
        }
    }
    if (!guest_read_fn(guest_pc_opaque, page << 12, bytes, sizeof(bytes))) {
        return;
    }
    dumped_pages[num_dumped++] = page;
    for (unsigned int off = 0; off < sizeof(bytes); off += 512) {
        size_t n = g_snprintf(line, sizeof(line),
                              "xemu_ios: tcg-profile: code 0x%08" PRIx64 ":", (page << 12) + off);
        for (unsigned int i = 0; i < 512; i++) {
            n += g_snprintf(line + n, sizeof(line) - n, "%02x", bytes[off + i]);
        }
        fprintf(stderr, "%s\n", line);
    }
}

static int by_host_count(const void *a, const void *b)
{
    return (int)((const HostEntry *)b)->count - (int)((const HostEntry *)a)->count;
}

static int by_guest_count(const void *a, const void *b)
{
    return (int)((const GuestEntry *)b)->count - (int)((const GuestEntry *)a)->count;
}

static void report(void)
{
    char line[1536];
    size_t n = 0;
    static GuestEntry top_guest[MAX_GUEST];
    unsigned int guest_used = 0;

    if (!samples) {
        return;
    }

    qsort(host, host_used, sizeof(host[0]), by_host_count);
    n += g_snprintf(line + n, sizeof(line) - n,
                    "xemu_ios: tcg-profile: samples=%u jit=%.1f%% unknown=%.1f%% "
                    "failed=%u |", samples, 100.0 * in_jit / samples,
                    100.0 * unknown / samples, failed);
    for (unsigned int i = 0; i < host_used && i < TOP_HOST; i++) {
        n += g_snprintf(line + n, sizeof(line) - n, " %s=%.1f%%",
                        host[i].name, 100.0 * host[i].count / samples);
    }
    fprintf(stderr, "%s\n", line);

    for (unsigned int i = 0; i < MAX_GUEST; i++) {
        if (guest[i].used) {
            top_guest[guest_used++] = guest[i];
        }
    }
    qsort(top_guest, guest_used, sizeof(top_guest[0]), by_guest_count);
    n = g_snprintf(line, sizeof(line), "xemu_ios: tcg-profile: guest 4K pages:");
    for (unsigned int i = 0; i < guest_used && i < TOP_GUEST; i++) {
        n += g_snprintf(line + n, sizeof(line) - n, " 0x%08" PRIx64 "=%.1f%%",
                        top_guest[i].page << 12,
                        100.0 * top_guest[i].count / samples);
    }
    fprintf(stderr, "%s\n", line);

    static EipEntry top_eip[MAX_EIP];
    unsigned int eip_used = 0;

    for (unsigned int i = 0; i < MAX_EIP; i++) {
        if (eips[i].used) {
            top_eip[eip_used++] = eips[i];
        }
    }
    qsort(top_eip, eip_used, sizeof(top_eip[0]), by_eip_count);
    n = g_snprintf(line, sizeof(line), "xemu_ios: tcg-profile: guest 16-byte blocks:");
    for (unsigned int i = 0; i < eip_used && i < TOP_EIP; i++) {
        n += g_snprintf(line + n, sizeof(line) - n, " 0x%08" PRIx64 "=%.1f%%",
                        top_eip[i].block << 4,
                        100.0 * top_eip[i].count / samples);
    }
    fprintf(stderr, "%s\n", line);

    report_mem();
    report_sys_callers(samples);
    report_cc_blocks(samples);
    xemu_ios_exec_stats_report(WINDOW_US / 1e6);
    report_devices(WINDOW_US / 1e6);

    report_blocks();

    memset(host, 0, sizeof(host));
    memset(guest, 0, sizeof(guest));
    memset(eips, 0, sizeof(eips));
    host_used = 0;
    samples = in_jit = unknown = failed = 0;
}

/* Other threads registered for host-only profiling. */
#define MAX_EXTRA 8
#define TOP_EXTRA 16
typedef struct ProfThread {
    char label[40];
    mach_port_t port;
    uintptr_t stack_lo, stack_hi;
    GHashTable *leaf;   /* name pointer -> count */
    GHashTable *pairs;  /* "leaf<-caller" (owned) -> count */
    unsigned int samples, failed;
} ProfThread;
static ProfThread extra[MAX_EXTRA];
static int num_extra;
static QemuMutex extra_lock;
static bool extra_lock_ready;

static bool profiling_requested(void)
{
    static int cached = -1;

    if (cached < 0) {
        const char *v = getenv("XEMU_IOS_TCG_PROFILE");
        cached = v && v[0] == '1';
    }
    return cached;
}

void xemu_ios_profile_register_thread(const char *label)
{
    static gsize once;
    ProfThread *t;
    int i;

    if (!profiling_requested()) {
        return;
    }
    if (g_once_init_enter(&once)) {
        qemu_mutex_init(&extra_lock);
        extra_lock_ready = true;
        g_once_init_leave(&once, 1);
    }
    qemu_mutex_lock(&extra_lock);
    i = num_extra;
    if (i < MAX_EXTRA) {
        int same = 0;

        for (int j = 0; j < i; j++) {
            same += !strncmp(extra[j].label, label, strlen(label));
        }
        t = &extra[i];
        if (same) {
            g_snprintf(t->label, sizeof(t->label), "%s#%d", label, same);
        } else {
            g_strlcpy(t->label, label, sizeof(t->label));
        }
        t->port = mach_thread_self();
        t->stack_hi = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
        t->stack_lo = t->stack_hi - pthread_get_stacksize_np(pthread_self());
        t->leaf = g_hash_table_new(NULL, NULL);
        t->pairs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        /* Publish only once filled in: the sampler reads num_extra. */
        qatomic_store_release(&num_extra, i + 1);
        fprintf(stderr, "xemu_ios: thread-profile: registered %s\n", t->label);
    }
    qemu_mutex_unlock(&extra_lock);
}

/* Suspend a thread, read pc and return addresses, resume. No calls between. */
bool xemu_ios_profile_sample(unsigned int port, uintptr_t lo, uintptr_t hi,
                             uintptr_t *pc, uintptr_t *frames,
                             unsigned int *nframes)
{
    arm_thread_state64_t state;
    mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    bool ok;

    *nframes = 0;
    if (thread_suspend(port) != KERN_SUCCESS) {
        return false;
    }
    ok = thread_get_state(port, ARM_THREAD_STATE64, (thread_state_t)&state,
                          &count) == KERN_SUCCESS;
    if (ok) {
        const uintptr_t va_mask = 0x7FFFFFFFFFULL;
        uintptr_t fp = (uintptr_t)arm_thread_state64_get_fp(state) & va_mask;

        *pc = (uintptr_t)arm_thread_state64_get_pc(state);
        frames[(*nframes)++] =
            (uintptr_t)arm_thread_state64_get_lr(state) & va_mask;
        while (*nframes < MAX_FRAMES && fp >= lo && fp + 16 <= hi &&
               !(fp & 7)) {
            const uintptr_t *f = (const uintptr_t *)fp;
            uintptr_t next = f[0] & va_mask;

            frames[(*nframes)++] = f[1] & va_mask;
            if (next <= fp) {
                break;
            }
            fp = next;
        }
    }
    thread_resume(port);
    return ok;
}

/* Name of the host function at pc (own image first, then dladdr). */
static const char *host_name(uintptr_t pc)
{
    static const char unknown_name[] = "unknown";
    const char *name = find_symbol(pc);
    Dl_info info;

    if (name) {
        return name;
    }
    memset(&info, 0, sizeof(info));
    if (dladdr((void *)pc, &info)) {
        if (info.dli_sname && strcmp(info.dli_sname, "<redacted>")) {
            return info.dli_sname;
        }
        if (info.dli_fbase) {
            return image_label(&info);
        }
    }
    return unknown_name;
}

static void sample_extra(ProfThread *t)
{
    uintptr_t pc, frames[MAX_FRAMES];
    unsigned int nframes;
    const char *leaf, *caller = NULL;
    char key[256];
    gpointer v;

    if (!xemu_ios_profile_sample(t->port, t->stack_lo, t->stack_hi, &pc, frames,
                                 &nframes)) {
        t->failed++;
        return;
    }
    t->samples++;
    leaf = host_name(pc);
    v = g_hash_table_lookup(t->leaf, leaf);
    g_hash_table_insert(t->leaf, (gpointer)leaf,
                        GUINT_TO_POINTER(GPOINTER_TO_UINT(v) + 1));

    /* First caller that is a different function: shows where inlined or
     * library work comes from. */
    for (unsigned int i = 0; i < nframes && !caller; i++) {
        const char *c = host_name(frames[i]);

        if (c != leaf && strcmp(c, leaf)) {
            caller = c;
        }
    }
    g_snprintf(key, sizeof(key), "%s<-%s", leaf, caller ? caller : "?");
    v = g_hash_table_lookup(t->pairs, key);
    g_hash_table_replace(t->pairs, g_strdup(key),
                         GUINT_TO_POINTER(GPOINTER_TO_UINT(v) + 1));
}

static void report_table(const char *label, const char *what, GHashTable *h,
                         unsigned int total, unsigned int failed,
                         unsigned int top)
{
    char line[2048];
    size_t n;
    GHashTableIter it;
    gpointer k, v;
    CallerCount *all = g_new(CallerCount, g_hash_table_size(h) + 1);
    unsigned int used = 0;

    g_hash_table_iter_init(&it, h);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        all[used++] = (CallerCount){ k, GPOINTER_TO_UINT(v) };
    }
    qsort(all, used, sizeof(all[0]), by_caller_count);
    n = g_snprintf(line, sizeof(line),
                   "xemu_ios: thread-profile: %s %s samples=%u failed=%u |",
                   label, what, total, failed);
    for (unsigned int i = 0; i < used && i < top && n < sizeof(line) - 128;
         i++) {
        n += g_snprintf(line + n, sizeof(line) - n, " %s=%.1f%%",
                        all[i].name, 100.0 * all[i].count / total);
    }
    fprintf(stderr, "%s\n", line);
    g_free(all);
}

static void report_extra(void)
{
    int count = qatomic_load_acquire(&num_extra);

    for (int i = 0; i < count; i++) {
        ProfThread *t = &extra[i];

        if (!t->samples) {
            continue;
        }
        report_table(t->label, "functions", t->leaf, t->samples, t->failed,
                     TOP_EXTRA);
        report_table(t->label, "callers", t->pairs, t->samples, t->failed,
                     12);
        g_hash_table_remove_all(t->leaf);
        g_hash_table_remove_all(t->pairs);
        t->samples = t->failed = 0;
    }
}

/*
 * All threads that did not register: the app's main thread, those of system
 * libraries (Grand Central Dispatch's have no name) and the rest of QEMU's.
 * Only sampled while they run, so the counts are CPU time. What to know about
 * them is who asked for the work, so whole call paths are counted: names of our
 * own functions, and just the library for system code.
 */
#define MAX_OTHER 64
#define OTHER_EVERY 2 /* samples of the vCPU thread per look at these */
#define LIST_EVERY 25 /* looks per search for new threads */
#define PATH_FRAMES 48
#define PATH_STEPS 9
#define TOP_PATHS 16
#define MAX_GROUPS 24

typedef struct Group {
    char name[64];
    GHashTable *paths; /* path (owned) -> count */
    unsigned int samples;
} Group;

static mach_port_t main_port;
static thread_act_array_t other;
static mach_msg_type_number_t num_other;
static Group groups[MAX_GROUPS];
static unsigned int num_groups, looks;

void xemu_ios_profile_main_thread(void)
{
    if (profiling_requested()) {
        qatomic_set(&main_port, mach_thread_self());
    }
}

static void list_others(void)
{
    if (other) {
        for (unsigned int i = 0; i < num_other; i++) {
            mach_port_deallocate(mach_task_self(), other[i]);
        }
        vm_deallocate(mach_task_self(), (vm_address_t)other,
                      num_other * sizeof(other[0]));
        other = NULL;
    }
    if (task_threads(mach_task_self(), &other, &num_other) != KERN_SUCCESS) {
        other = NULL;
        num_other = 0;
    }
}

static bool is_registered(mach_port_t port)
{
    int count = qatomic_load_acquire(&num_extra);

    for (int i = 0; i < count; i++) {
        if (extra[i].port == port) {
            return true;
        }
    }
    return port == vcpu_port;
}

static Group *find_group(const char *name)
{
    for (unsigned int i = 0; i < num_groups; i++) {
        if (!strcmp(groups[i].name, name)) {
            return &groups[i];
        }
    }
    if (num_groups == MAX_GROUPS) {
        return NULL;
    }
    Group *g = &groups[num_groups++];
    g_strlcpy(g->name, name, sizeof(g->name));
    g->paths = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    return g;
}

/* Name of one step of a path. @own: a function of the app, not the system's */
static const char *step_name(uintptr_t pc, bool leaf, bool *own)
{
    const char *name = find_symbol(pc);
    Dl_info info;

    *own = name != NULL;
    if (name) {
        return name;
    }
    memset(&info, 0, sizeof(info));
    if (!dladdr((void *)pc, &info) || !info.dli_fbase) {
        return "?";
    }
    *own = info.dli_fname && !g_str_has_prefix(info.dli_fname, "/usr/lib/") &&
           !g_str_has_prefix(info.dli_fname, "/System/");
    if ((leaf || *own) && info.dli_sname &&
        strcmp(info.dli_sname, "<redacted>")) {
        return info.dli_sname;
    }
    return image_label(&info) + strlen("<redacted>@");
}

static void add_path(Group *g, uintptr_t pc, const uintptr_t *frames,
                     unsigned int nframes)
{
    char path[512];
    const char *last;
    bool own;
    unsigned int steps = 1, owned;
    size_t n;
    gpointer v;

    last = step_name(pc, true, &own);
    owned = own;
    n = g_snprintf(path, sizeof(path), "%s", last);
    /* Our own callers of the third one do not tell much more */
    for (unsigned int i = 0;
         i < nframes && steps < PATH_STEPS && owned < 3 && n < sizeof(path) - 1;
         i++) {
        const char *name = step_name(frames[i], false, &own);

        if (!strcmp(name, last)) {
            continue;
        }
        n += g_snprintf(path + n, sizeof(path) - n, "<-%s", name);
        last = name;
        steps++;
        owned += own;
    }
    v = g_hash_table_lookup(g->paths, path);
    g_hash_table_replace(g->paths, g_strdup(path),
                         GUINT_TO_POINTER(GPOINTER_TO_UINT(v) + 1));
    g->samples++;
}

static void sample_other(mach_port_t port)
{
    const uintptr_t va_mask = 0x7FFFFFFFFFULL;
    thread_extended_info_data_t info;
    mach_msg_type_number_t info_count = THREAD_EXTENDED_INFO_COUNT;
    arm_thread_state64_t state;
    mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    uintptr_t frames[PATH_FRAMES], pc = 0;
    unsigned int nframes = 0;
    Group *g;
    bool ok;

    if (thread_info(port, THREAD_EXTENDED_INFO, (thread_info_t)&info,
                    &info_count) != KERN_SUCCESS ||
        info.pth_run_state != TH_STATE_RUNNING ||
        thread_suspend(port) != KERN_SUCCESS) {
        return;
    }
    ok = thread_get_state(port, ARM_THREAD_STATE64, (thread_state_t)&state,
                          &count) == KERN_SUCCESS;
    if (ok) {
        uintptr_t fp = (uintptr_t)arm_thread_state64_get_fp(state) & va_mask;

        pc = (uintptr_t)arm_thread_state64_get_pc(state);
        frames[nframes++] =
            (uintptr_t)arm_thread_state64_get_lr(state) & va_mask;
        /*
         * The stack's bounds are not known, and asking pthread could take a
         * lock that this thread holds: let the kernel do the reading.
         */
        while (nframes < PATH_FRAMES && fp && !(fp & 7)) {
            uintptr_t f[2];
            vm_size_t got = 0;

            if (vm_read_overwrite(mach_task_self(), fp, sizeof(f),
                                  (vm_address_t)f, &got) != KERN_SUCCESS ||
                got != sizeof(f)) {
                break;
            }
            frames[nframes++] = f[1] & va_mask;
            if ((f[0] & va_mask) <= fp) {
                break;
            }
            fp = f[0] & va_mask;
        }
    }
    thread_resume(port);
    if (!ok) {
        return;
    }

    info.pth_name[sizeof(info.pth_name) - 1] = '\0';
    g = find_group(port == qatomic_read(&main_port) ? "main" :
                   info.pth_name[0]                 ? info.pth_name :
                                                      "unnamed");
    if (g) {
        add_path(g, pc, frames, nframes);
    }
}

static void sample_others(void)
{
    static unsigned int tick;
    mach_port_t self;

    if (++tick % OTHER_EVERY) {
        return;
    }
    if (looks++ % LIST_EVERY == 0) {
        list_others();
    }
    self = pthread_mach_thread_np(pthread_self());
    for (unsigned int i = 0; i < num_other && i < MAX_OTHER; i++) {
        if (other[i] != self && !is_registered(other[i])) {
            sample_other(other[i]);
        }
    }
}

/* Every BLOCK_WINDOWS windows, as a share of one core */
static void report_others(void)
{
    static unsigned int windows;
    char line[4096];

    if (++windows < BLOCK_WINDOWS || !looks) {
        return;
    }
    windows = 0;
    for (unsigned int i = 0; i < num_groups; i++) {
        Group *g = &groups[i];
        GHashTableIter it;
        gpointer k, v;
        CallerCount *all;
        unsigned int used = 0;
        size_t n;

        /* Under half a percent of a core: not worth a line */
        if (g->samples * 200 >= looks) {
            all = g_new(CallerCount, g_hash_table_size(g->paths));
            g_hash_table_iter_init(&it, g->paths);
            while (g_hash_table_iter_next(&it, &k, &v)) {
                all[used++] = (CallerCount){ k, GPOINTER_TO_UINT(v) };
            }
            qsort(all, used, sizeof(all[0]), by_caller_count);
            n = g_snprintf(line, sizeof(line),
                           "xemu_ios: thread-paths: %s running=%.1f%% of a "
                           "core paths=%u |",
                           g->name, 100.0 * g->samples / looks, used);
            for (unsigned int j = 0;
                 j < used && j < TOP_PATHS && n < sizeof(line) - 1; j++) {
                n += g_snprintf(line + n, sizeof(line) - n, " %s=%.2f%%",
                                all[j].name, 100.0 * all[j].count / looks);
            }
            fprintf(stderr, "%s\n", line);
            g_free(all);
        }
        g_hash_table_remove_all(g->paths);
        g->samples = 0;
    }
    looks = 0;
}

static void *sampler_thread(void *opaque)
{
    int64_t window_start = g_get_monotonic_time();

    pthread_setname_np("xemu-tcg-profile");
    load_symbols();

    for (;;) {
        arm_thread_state64_t state;
        mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
        bool ok;
        uintptr_t frames[MAX_FRAMES];
        unsigned int nframes = 0;

        g_usleep(SAMPLE_US);

        /* Stopped for as short a time as possible: no calls in between. */
        ok = thread_suspend(vcpu_port) == KERN_SUCCESS;
        if (ok) {
            ok = thread_get_state(vcpu_port, ARM_THREAD_STATE64,
                                  (thread_state_t)&state,
                                  &count) == KERN_SUCCESS;
            if (ok) {
                /*
                 * Return addresses: LR first (leaf functions), then the
                 * frame-pointer chain, bounded by the vCPU thread's stack.
                 * Plain loads only, while the thread cannot change them.
                 */
                /* System code is arm64e: strip pointer signatures. */
                const uintptr_t va_mask = 0x7FFFFFFFFFULL;
                uintptr_t fp = (uintptr_t)arm_thread_state64_get_fp(state) &
                               va_mask;

                frames[nframes++] =
                    (uintptr_t)arm_thread_state64_get_lr(state) & va_mask;
                while (nframes < MAX_FRAMES && fp >= stack_lo &&
                       fp + 16 <= stack_hi && !(fp & 7)) {
                    const uintptr_t *f = (const uintptr_t *)fp;
                    uintptr_t next = f[0] & va_mask;

                    frames[nframes++] = f[1] & va_mask;
                    if (next <= fp) {
                        break;
                    }
                    fp = next;
                }
            }
            thread_resume(vcpu_port);
        }

        if (!ok) {
            failed++;
        } else {
            uintptr_t pc = (uintptr_t)arm_thread_state64_get_pc(state);
            uint64_t block_pc = 0;
            Dl_info info;

            memset(&info, 0, sizeof(info));
            samples++;
            if (pc >= jit_lo && pc < jit_hi) {
                add_mem(pc);
                block_pc = add_block(pc);
                in_jit++;
                add_host(&jit_lo, "JIT");
            } else if (find_symbol(pc)) {
                const char *name = find_symbol(pc);

                add_host(name, name);
            } else if (dladdr((void *)pc, &info) && info.dli_sname) {
                const char *leaf = info.dli_sname;

                if (!strcmp(leaf, "<redacted>")) {
                    leaf = image_label(&info);
                }
                add_host(leaf, leaf);
                add_sys_caller(leaf, frames, nframes);
            } else if (info.dli_fname) {
                unknown++;
                add_host(info.dli_fname, strrchr(info.dli_fname, '/') ?
                         strrchr(info.dli_fname, '/') + 1 : info.dli_fname);
            } else {
                unknown++;
                add_host(&unknown, "unknown");
            }
            if (guest_pc_fn) {
                uint64_t gpc =
                    block_pc ? block_pc : guest_pc_fn(guest_pc_opaque);
                const char *sym = find_symbol(pc);

                add_guest(gpc);
                add_eip(gpc);
                if (sym && strstr(sym, "helper_cc_compute_all")) {
                    add_cc_block(gpc);
                }
            }
        }

        {
            int count = qatomic_load_acquire(&num_extra);

            for (int i = 0; i < count; i++) {
                sample_extra(&extra[i]);
            }
        }
        sample_others();

        if (g_get_monotonic_time() - window_start >= WINDOW_US) {
            report();
            report_extra();
            report_others();
            window_start = g_get_monotonic_time();
        }
    }

    return NULL;
}

void xemu_ios_tcg_profile_start(uintptr_t lo, uintptr_t hi,
                                uint64_t (*guest_pc)(void *opaque),
                                bool (*guest_read)(void *opaque, uint64_t addr,
                                                   void *buf, size_t len),
                                bool (*block_at)(uintptr_t host_pc,
                                                 XemuIosProfileBlock *block),
                                void *opaque)
{
    pthread_t thread;

    vcpu_port = mach_thread_self();
    stack_hi = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
    stack_lo = stack_hi - pthread_get_stacksize_np(pthread_self());
    jit_lo = lo;
    jit_hi = hi;
    guest_pc_fn = guest_pc;
    guest_read_fn = guest_read;
    block_at_fn = block_at;
    guest_pc_opaque = opaque;
    xemu_ios_exec_stats_on = true;
    fprintf(stderr, "xemu_ios: tcg-profile: started, jit=0x%" PRIxPTR "-0x%" PRIxPTR "\n",
            lo, hi);
    pthread_create(&thread, NULL, sampler_thread, NULL);
    pthread_detach(thread);
}
