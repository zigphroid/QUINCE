// tools/xipmodel.c: a QEMU plugin for SIMMER that runs the RP2350's XIP
// cache over what QUINCE reads and writes in PSRAM, and counts only a
// benchmark's timed frames (make xip-model, docs/XIPMODEL.md). A host
// tool, not part of the .JAM.
//
//   qemu-system-arm ... -plugin xipmodel.so,out=PREFIX,start=PC,stop=PC
//                       [,map=LAYOUT][,var=NAME/LO-HI[/LO-HI...]]...
//                       [,var=NAME@FILE]...
//
// Why our own: pectinos's tools/xip/layout.c models the same cache, but it
// asks where the kernel's flash code goes. It counts from an instruction
// number to the end of the run, so a timedemo's load is counted with its
// frames, and it names every PC in the program area "program"
// (zigphroid/pectinos#3065). QUINCE wants the frames alone, and the
// misses by the data they hit and by the function that asked.
//
// The cache follows the RP2350 datasheet, section 4.4.1, and the rules
// layout.c measured against the board: 16 KB, two ways of 1024 sets of
// 8-byte lines (address bits 12:3 pick the set), write-back and
// write-allocate, one cache for flash (0x10000000) and PSRAM
// (0x11000000). Replacement is LRU, which two ways make exact. SRAM
// (0x20000000, the TPA and the stack) isn't behind the cache and costs
// nothing here.
//
// SIMMER's kernel isn't the board's: its own drivers replace some of the
// board's, and the two link differently. With map=LAYOUT (lines of "simlo
// simhi boardlo" in hex, tools/xipmodel.py makes it from the two kernels'
// maps) a flash fetch goes to the board address of the same function, and
// SIMMER-only code touches no cache, as in layout.c. Without it, flash
// addresses are SIMMER's own.
//
// Counting opens the first time the program runs the instruction at
// start= and closes at stop= (two functions' addresses, from the .JAM's
// function table). It counts, for the base cache and for each var:
// accesses, flash misses, PSRAM read and write misses, and dirty lines
// written back. A var is another cache beside the base one, fed the same
// accesses, in which the PSRAM ranges it lists are SRAM instead: what if
// that data were in SRAM: its ranges inline, or one "LO HI" (hex) a line
// in FILE, as many as it takes (the world's polygons are thousands of
// hunk blocks); a line the ranges touch at all is SRAM. For the base
// cache only, it also keeps each
// PSRAM line's accesses and misses, and the read misses by (PC, 64-byte
// block), which tools/xipmodel.py folds into Quake's data and functions.
//
// Files, written when the window closes (or at exit if it never did):
// PREFIX.counts, PREFIX.lines ("addr acc rmiss wmiss", hex then decimal),
// PREFIX.pairs ("pc block store count").
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef XIPMODEL_TEST          // tests/test_xipmodel.c takes the cache alone
#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;
#endif

#define FLASH_LO 0x10000000u
#define FLASH_HI 0x10400000u    // two 2 MB kernel slots
#define PSRAM_LO 0x11000000u
#define PSRAM_HI 0x11800000u    // the Fruit Jam's 8 MB
#define PLINES   ((PSRAM_HI - PSRAM_LO) / 8)
#define SETS     1024u
#define VARS     12

enum { ACC, FMISS, PRMISS, PWMISS, WB, SRAMED, NKINDS };
static const char *const kind_name[NKINDS] = {"acc", "fmiss", "prmiss", "pwmiss", "wb", "sramed"};

struct cache {
    char name[64];
    uint8_t *sram;                      // per PSRAM line, a bit: taken as SRAM
    uint32_t nsram;                     // lines so taken
    uint32_t tag[SETS][2];              // line number + 1; 0 is empty
    uint8_t dirty[SETS][2];
    uint8_t lru[SETS];                  // the way to evict next
    uint64_t n[NKINDS];                 // in the window only
};

static struct cache C[VARS];
static int ncache;
static int win, closed;                 // the window: open, and done with
static uint32_t start_pc, stop_pc, cur_pc, last_line = 0xffffffffu;
static uint64_t win_insns, win_sram, win_unmapped;
static int32_t *delta;                  // per word of SIMMER flash; INT32_MIN unmapped
static const char *prefix = "xipmodel";
static uint32_t *line_acc, *line_rmiss, *line_wmiss;   // the base cache's, by PSRAM line

// The read misses by (PC, 64-byte block): an open-addressed table, its
// size a power of two, grown at three quarters full. A key's top bit
// marks a slot in use.
static uint64_t *pair_key;
static uint32_t *pair_n;
static size_t pair_cap, pair_used;

static uint64_t mix(uint64_t x)
{
    x ^= x >> 31;
    x *= 0x9e3779b97f4a7c15ull;
    return x ^ x >> 29;
}

static void pair_put(uint64_t key, uint32_t n)
{
    size_t j = mix(key) & (pair_cap - 1);
    while (pair_key[j] && pair_key[j] != key)
        j = (j + 1) & (pair_cap - 1);
    if (!pair_key[j]) {
        pair_key[j] = key;
        pair_used++;
    }
    pair_n[j] += n;
}

static void pair_add(uint32_t pc, uint32_t addr)
{
    if (4 * (pair_used + 1) > 3 * pair_cap) {
        uint64_t *ok = pair_key;
        uint32_t *on = pair_n;
        size_t oc = pair_cap;
        pair_cap = oc ? 2 * oc : 1u << 16;
        pair_key = calloc(pair_cap, sizeof *pair_key);
        pair_n = calloc(pair_cap, sizeof *pair_n);
        if (!pair_key || !pair_n) {
            fprintf(stderr, "xipmodel: out of memory for the pairs\n");
            exit(1);
        }
        pair_used = 0;
        for (size_t i = 0; i < oc; i++)
            if (ok[i])
                pair_put(ok[i], on[i]);
        free(ok);
        free(on);
    }
    pair_put(1ull << 63 | (uint64_t)pc << 24 | (addr - PSRAM_LO) >> 6, 1);
}

static int in_sram(const struct cache *c, uint32_t a)
{
    uint32_t k = (a - PSRAM_LO) >> 3;
    return c->sram && c->sram[k >> 3] >> (k & 7) & 1;
}

// [lo, hi) of PSRAM into the var's SRAM, a line at a time.
static int sram_range(struct cache *c, uint32_t lo, uint32_t hi)
{
    if (lo >= hi || lo < PSRAM_LO || hi > PSRAM_HI)
        return -1;
    if (!c->sram && !(c->sram = calloc(PLINES / 8, 1)))
        return -1;
    for (uint32_t k = (lo - PSRAM_LO) >> 3; k <= (hi - 1 - PSRAM_LO) >> 3; k++)
        if (!(c->sram[k >> 3] >> (k & 7) & 1)) {
            c->sram[k >> 3] |= (uint8_t)(1u << (k & 7));
            c->nsram++;
        }
    return 0;
}

// One access to one cache: a hit changes only the LRU bit (and dirty, for a
// store); a miss evicts the LRU way, writing it back if dirty, and fills.
static void touch(struct cache *c, int base, uint32_t a, int psram, int store)
{
    uint32_t line = a >> 3, set = line & (SETS - 1), t = line + 1;
    if (psram && in_sram(c, a)) {
        if (win)
            c->n[SRAMED]++;
        return;
    }
    if (win)
        c->n[ACC]++;
    if (base && psram && win)
        line_acc[line - PSRAM_LO / 8]++;
    for (int w = 0; w < 2; w++)
        if (c->tag[set][w] == t) {
            if (store)
                c->dirty[set][w] = 1;
            c->lru[set] = (uint8_t)!w;
            return;
        }
    int w = c->lru[set];
    if (win) {
        if (c->tag[set][w] && c->dirty[set][w])
            c->n[WB]++;
        c->n[!psram ? FMISS : store ? PWMISS : PRMISS]++;
        if (base && psram) {
            (store ? line_wmiss : line_rmiss)[line - PSRAM_LO / 8]++;
            if (!store)
                pair_add(cur_pc, a);
        }
    }
    c->tag[set][w] = t;
    c->dirty[set][w] = (uint8_t)store;
    c->lru[set] = (uint8_t)!w;
}

// Every load, store and fetch SIMMER makes: flash and PSRAM go to the
// caches (a flash address first to its board address), the rest is SRAM.
static void access_(uint32_t a, int store)
{
    int psram;
    if (a >= FLASH_LO && a < FLASH_HI) {
        if (store)
            return;
        if (delta) {
            int32_t d = delta[(a - FLASH_LO) >> 2];
            if (d == INT32_MIN) {
                if (win)
                    win_unmapped++;
                return;
            }
            a = (uint32_t)((int64_t)a + d);
        }
        psram = 0;
    } else if (a >= PSRAM_LO && a < PSRAM_HI) {
        psram = 1;
    } else {
        if (win)
            win_sram++;
        return;
    }
    for (int i = 0; i < ncache; i++)
        touch(&C[i], i == 0, a, psram, store);
}

static void write_out(void)
{
    static int written;
    char fn[512];
    FILE *f;
    if (written)
        return;
    written = 1;
    snprintf(fn, sizeof fn, "%s.counts", prefix);
    if (!(f = fopen(fn, "w"))) {
        fprintf(stderr, "xipmodel: can't write %s\n", fn);
        return;
    }
    fprintf(f, "window %s insns %llu sram %llu unmapped %llu\n",
            closed ? "closed" : win ? "open" : "never",
            (unsigned long long)win_insns, (unsigned long long)win_sram,
            (unsigned long long)win_unmapped);
    for (int i = 0; i < ncache; i++) {
        fprintf(f, "cache %s", C[i].name);
        fprintf(f, " lines %u", C[i].nsram);
        for (int k = 0; k < NKINDS; k++)
            fprintf(f, " %s %llu", kind_name[k], (unsigned long long)C[i].n[k]);
        fprintf(f, "\n");
    }
    fclose(f);
    snprintf(fn, sizeof fn, "%s.lines", prefix);
    if ((f = fopen(fn, "w"))) {
        for (uint32_t k = 0; k < PLINES; k++)
            if (line_acc[k] || line_rmiss[k] || line_wmiss[k])
                fprintf(f, "%x %u %u %u\n", PSRAM_LO + 8 * k, line_acc[k], line_rmiss[k],
                        line_wmiss[k]);
        fclose(f);
    }
    snprintf(fn, sizeof fn, "%s.pairs", prefix);
    if ((f = fopen(fn, "w"))) {
        for (size_t i = 0; i < pair_cap; i++)
            if (pair_key[i])
                fprintf(f, "%x %x %u\n", (unsigned)(pair_key[i] >> 24 & 0xffffffffu),
                        (unsigned)(PSRAM_LO + ((pair_key[i] & 0xffffffu) << 6)), pair_n[i]);
        fclose(f);
    }
}

// One instruction at pc: the window's edges, then its fetch, once per run
// of instructions in one line (the next one in the same line is a hit
// that changes nothing), as layout.c counts them.
static void insn(uint32_t pc)
{
    cur_pc = pc;
    if (!win && !closed && pc == start_pc) {
        win = 1;
    } else if (win && pc == stop_pc) {
        win = 0;
        closed = 1;
        write_out();
    }
    if (win)
        win_insns++;
    if (pc >> 3 == last_line)
        return;
    last_line = pc >> 3;
    access_(pc, 0);
}

// "NAME/LO-HI/LO-HI..." or "NAME@FILE": another cache, those PSRAM
// ranges in SRAM.
static int add_var(const char *spec)
{
    char buf[512], *tok, *at;
    struct cache *c;
    unsigned lo, hi;
    if (ncache == VARS) {
        fprintf(stderr, "xipmodel: at most %d caches\n", VARS);
        return -1;
    }
    c = &C[ncache++];
    snprintf(buf, sizeof buf, "%s", spec);
    if ((at = strchr(buf, '@'))) {
        FILE *f;
        int n = 0;
        *at++ = 0;
        snprintf(c->name, sizeof c->name, "%.63s", buf);
        if (!(f = fopen(at, "r"))) {
            fprintf(stderr, "xipmodel: var %s: no %s\n", c->name, at);
            return -1;
        }
        while (fscanf(f, "%x %x", &lo, &hi) == 2) {
            if (sram_range(c, lo, hi)) {
                fprintf(stderr, "xipmodel: var %s: %x %x isn't a range in PSRAM\n", c->name, lo, hi);
                fclose(f);
                return -1;
            }
            n++;
        }
        fclose(f);
        return n ? 0 : -1;
    }
    tok = strtok(buf, "/");
    snprintf(c->name, sizeof c->name, "%.63s", tok ? tok : "var");
    while ((tok = strtok(NULL, "/")))
        if (sscanf(tok, "%x-%x", &lo, &hi) != 2 || sram_range(c, lo, hi)) {
            fprintf(stderr, "xipmodel: var %s: %s isn't LO-HI in hex, in PSRAM\n", c->name, tok);
            return -1;
        }
    return 0;
}

static int load_map(const char *path)
{
    FILE *m = fopen(path, "r");
    unsigned lo, hi, b;
    if (!m) {
        fprintf(stderr, "xipmodel: no %s\n", path);
        return -1;
    }
    delta = malloc((FLASH_HI - FLASH_LO) / 4 * sizeof *delta);
    if (!delta) {
        fclose(m);
        return -1;
    }
    for (uint32_t k = 0; k < (FLASH_HI - FLASH_LO) / 4; k++)
        delta[k] = INT32_MIN;
    while (fscanf(m, "%x %x %x", &lo, &hi, &b) == 3)
        for (unsigned x = lo & ~3u; x < hi && x < FLASH_HI; x += 4)
            if (x >= FLASH_LO)
                delta[(x - FLASH_LO) / 4] = (int32_t)((int64_t)b - lo);
    fclose(m);
    return 0;
}

static int setup(int argc, char **argv)
{
    strcpy(C[0].name, "base");
    ncache = 1;
    for (int i = 0; i < argc; i++) {
        if (!strncmp(argv[i], "out=", 4))
            prefix = argv[i] + 4;
        else if (!strncmp(argv[i], "start=", 6))
            start_pc = (uint32_t)strtoul(argv[i] + 6, NULL, 16);
        else if (!strncmp(argv[i], "stop=", 5))
            stop_pc = (uint32_t)strtoul(argv[i] + 5, NULL, 16);
        else if (!strncmp(argv[i], "map=", 4)) {
            if (load_map(argv[i] + 4))
                return -1;
        } else if (!strncmp(argv[i], "var=", 4)) {
            if (add_var(argv[i] + 4))
                return -1;
        } else {
            fprintf(stderr, "xipmodel: unknown argument %s\n", argv[i]);
            return -1;
        }
    }
    if (!start_pc || !stop_pc) {
        fprintf(stderr, "xipmodel: needs start= and stop=\n");
        return -1;
    }
    line_acc = calloc(PLINES, sizeof *line_acc);
    line_rmiss = calloc(PLINES, sizeof *line_rmiss);
    line_wmiss = calloc(PLINES, sizeof *line_wmiss);
    pair_cap = 1u << 16;
    pair_key = calloc(pair_cap, sizeof *pair_key);
    pair_n = calloc(pair_cap, sizeof *pair_n);
    if (!line_acc || !line_rmiss || !line_wmiss || !pair_key || !pair_n)
        return -1;
    return 0;
}

#ifndef XIPMODEL_TEST
static void on_mem(unsigned int vcpu, qemu_plugin_meminfo_t info, uint64_t vaddr, void *udata)
{
    (void)vcpu;
    (void)udata;
    access_((uint32_t)vaddr, qemu_plugin_mem_is_store(info));
}

static void on_insn(unsigned int vcpu, void *udata)
{
    (void)vcpu;
    insn((uint32_t)(uintptr_t)udata);
}

static void on_tb(struct qemu_plugin_tb *tb, void *udata)
{
    (void)udata;
    size_t n = qemu_plugin_tb_n_insns(tb);
    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn *in = qemu_plugin_tb_get_insn(tb, i);
        uint32_t pc = (uint32_t)qemu_plugin_insn_vaddr(in);
        qemu_plugin_register_vcpu_insn_exec_cb(in, on_insn, QEMU_PLUGIN_CB_NO_REGS,
                                               (void *)(uintptr_t)pc);
        qemu_plugin_register_vcpu_mem_cb(in, on_mem, QEMU_PLUGIN_CB_NO_REGS,
                                         QEMU_PLUGIN_MEM_RW, NULL);
    }
}

static void on_exit_(void *p)
{
    (void)p;
    write_out();
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                           int argc, char **argv)
{
    (void)info;
    if (setup(argc, argv))
        return -1;
    qemu_plugin_register_vcpu_tb_trans_cb(id, on_tb, NULL);
    qemu_plugin_register_atexit_cb(id, on_exit_, NULL);
    return 0;
}
#endif
