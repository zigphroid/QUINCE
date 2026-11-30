/* tests/test_xipmodel.c: tools/xipmodel.c's cache, window and bookkeeping
 * on hand-made accesses, without QEMU (make test). The plugin's numbers
 * are only worth what its cache is, so each rule it claims is checked:
 * two ways, LRU, write-back, one cache for flash and PSRAM, SRAM free,
 * the window's edges, the board layout's mapping, and the per-line and
 * per-PC records. */
#define XIPMODEL_TEST
#include "../tools/xipmodel.c"

static int fails, checks;

#define CHECK(c) do { checks++; if (!(c)) { fails++; \
    fprintf(stderr, "test_xipmodel: FAIL line %d: %s\n", __LINE__, #c); } } while (0)

#define TPA 0x20000000u
#define START (TPA + 0x100)
#define STOP  (TPA + 0x200)
#define WAY   0x2000u           /* 1024 sets of 8 bytes: one way's span */

static void reset(void)
{
    for (int i = 0; i < VARS; i++)
        free(C[i].sram);
    memset(C, 0, sizeof C);
    ncache = 0;
    win = closed = 0;
    last_line = 0xffffffffu;
    win_insns = win_sram = win_unmapped = 0;
    free(delta);
    delta = NULL;
    free(line_acc);
    free(line_rmiss);
    free(line_wmiss);
    free(pair_key);
    free(pair_n);
    line_acc = line_rmiss = line_wmiss = pair_n = NULL;
    pair_key = NULL;
    pair_cap = pair_used = 0;
    start_pc = stop_pc = 0;
}

static void begin(int argc, char **argv)
{
    reset();
    CHECK(setup(argc, argv) == 0);
}

static char *base_args[] = {"start=20000100", "stop=20000200"};

static void open_window(void)
{
    insn(START);
}

/* A load, a store: as on_mem gives them. */
static void ld(uint32_t a) { access_(a, 0); }
static void st(uint32_t a) { access_(a, 1); }

static void test_window(void)
{
    char *args[] = {"start=20000100", "stop=20000200", "out=build/test_xipmodel"};
    char line[256];
    FILE *f;
    begin(3, args);
    ld(PSRAM_LO);                       /* before the window: warms, not counted */
    CHECK(C[0].n[ACC] == 0 && C[0].n[PRMISS] == 0);
    open_window();
    ld(PSRAM_LO);                       /* filled before: a hit */
    CHECK(C[0].n[ACC] == 1 && C[0].n[PRMISS] == 0);
    ld(PSRAM_LO + 8);
    CHECK(C[0].n[PRMISS] == 1);
    insn(STOP);
    CHECK(closed && !win);
    ld(PSRAM_LO + 16);
    CHECK(C[0].n[ACC] == 2 && C[0].n[PRMISS] == 1);
    insn(START);                        /* the window opens once */
    CHECK(!win);
    /* the files are written when the window closes */
    f = fopen("build/test_xipmodel.counts", "r");
    CHECK(f != NULL);
    if (f) {
        CHECK(fgets(line, sizeof line, f) && !strncmp(line, "window closed insns ", 20));
        CHECK(fgets(line, sizeof line, f) && strstr(line, "cache base lines 0 acc 2 fmiss 0 prmiss 1 "));
        fclose(f);
    }
    f = fopen("build/test_xipmodel.lines", "r");
    CHECK(f != NULL);
    if (f) {
        CHECK(fgets(line, sizeof line, f) && !strcmp(line, "11000000 1 0 0\n"));
        CHECK(fgets(line, sizeof line, f) && !strcmp(line, "11000008 1 1 0\n"));
        fclose(f);
    }
    f = fopen("build/test_xipmodel.pairs", "r");
    CHECK(f != NULL);
    if (f) {
        CHECK(fgets(line, sizeof line, f) && !strcmp(line, "20000100 11000000 1\n"));
        fclose(f);
    }
    remove("build/test_xipmodel.counts");
    remove("build/test_xipmodel.lines");
    remove("build/test_xipmodel.pairs");
}

static void test_lru(void)
{
    uint32_t a = PSRAM_LO + 0x40, b = a + WAY, c = a + 2 * WAY;
    begin(2, base_args);
    open_window();
    ld(a);                              /* a, b: both ways of one set */
    ld(b);
    CHECK(C[0].n[PRMISS] == 2);
    ld(a);                              /* a is the newer */
    ld(c);                              /* so c evicts b */
    CHECK(C[0].n[PRMISS] == 3);
    ld(a);
    CHECK(C[0].n[PRMISS] == 3);
    ld(b);                              /* b missed; c went (a was used last) */
    CHECK(C[0].n[PRMISS] == 4);
    ld(a);
    CHECK(C[0].n[PRMISS] == 4);
    ld(c);
    CHECK(C[0].n[PRMISS] == 5);
    ld(a + 4);                          /* another word of a's line */
    ld(a + 8);                          /* the next line is another set */
    CHECK(C[0].n[PRMISS] == 6);
}

static void test_writeback(void)
{
    uint32_t a = PSRAM_LO + 0x80, b = a + WAY, c = a + 2 * WAY;
    begin(2, base_args);
    open_window();
    st(a);                              /* write-allocate: a fill, dirty */
    CHECK(C[0].n[PWMISS] == 1 && C[0].n[PRMISS] == 0);
    ld(b);
    ld(c);                              /* evicts a: written back */
    CHECK(C[0].n[WB] == 1);
    ld(a);                              /* evicts b, clean */
    CHECK(C[0].n[WB] == 1);
    CHECK(line_wmiss[(a - PSRAM_LO) / 8] == 1 && line_rmiss[(a - PSRAM_LO) / 8] == 1);
    CHECK(line_acc[(a - PSRAM_LO) / 8] == 2);
}

static void test_flash_shares(void)
{
    uint32_t p = PSRAM_LO + 0x100, f1 = FLASH_LO + 0x100, f2 = FLASH_LO + 0x100 + WAY;
    begin(2, base_args);
    open_window();
    ld(p);
    insn(f1);                           /* a fetch: same set as p */
    insn(f1 + 2);                       /* same line: no access */
    insn(f2);                           /* evicts p */
    CHECK(C[0].n[FMISS] == 2);
    CHECK(C[0].n[ACC] == 3);
    ld(p);
    CHECK(C[0].n[PRMISS] == 2);
    st(f1);                             /* a store to flash goes nowhere */
    CHECK(C[0].n[ACC] == 4);
    uint64_t sram = win_sram;
    ld(TPA + 0x1000);                   /* SRAM: not the cache's */
    CHECK(C[0].n[ACC] == 4 && win_sram == sram + 1);
}

static void test_sram_var(void)
{
    char *args[] = {"start=20000100", "stop=20000200", "var=low/11000000-11001000"};
    uint32_t in = PSRAM_LO + 0x10, out = PSRAM_LO + 0x10 + WAY;
    begin(3, args);
    CHECK(ncache == 2 && !strcmp(C[1].name, "low") && C[1].nsram == 0x1000 / 8);
    open_window();
    ld(in);
    ld(out);
    ld(out + WAY);                      /* base: three lines in one set */
    ld(in);
    CHECK(C[0].n[PRMISS] == 4);
    CHECK(C[1].n[PRMISS] == 2 && C[1].n[SRAMED] == 2);
    CHECK(C[1].n[ACC] == 2);
}

static void test_sram_file(void)
{
    char path[] = "build/test_xipmodel.ranges";
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (!f)
        return;
    /* two ranges, the second not line-aligned: its lines count whole */
    fprintf(f, "11000000 11000010\n11000104 11000109\n");
    fclose(f);
    char *args[] = {"start=20000100", "stop=20000200", "var=two@build/test_xipmodel.ranges"};
    begin(3, args);
    CHECK(ncache == 2 && !strcmp(C[1].name, "two") && C[1].nsram == 2 + 2);
    CHECK(in_sram(&C[1], PSRAM_LO + 8) && !in_sram(&C[1], PSRAM_LO + 0x10));
    CHECK(in_sram(&C[1], PSRAM_LO + 0x100) && in_sram(&C[1], PSRAM_LO + 0x10f));
    CHECK(!in_sram(&C[1], PSRAM_LO + 0x110) && !in_sram(&C[0], PSRAM_LO));
    remove(path);
    char *missing[] = {"start=20000100", "stop=20000200", "var=none@build/no-such-file"};
    reset();
    CHECK(setup(3, missing) != 0);
    char *outside[] = {"start=20000100", "stop=20000200", "var=x/20000000-20001000"};
    reset();
    CHECK(setup(3, outside) != 0);
}

static void test_layout(void)
{
    char path[] = "build/test_xipmodel.layout";
    FILE *f = fopen(path, "w");
    char arg[64];
    CHECK(f != NULL);
    if (!f)
        return;
    /* SIMMER 0x10001000-0x10001100 is the board's 0x10200000 */
    fprintf(f, "10001000 10001100 10200000\n");
    fclose(f);
    snprintf(arg, sizeof arg, "map=%s", path);
    char *args[] = {"start=20000100", "stop=20000200", arg};
    begin(3, args);
    open_window();
    insn(0x10001010);
    CHECK(C[0].n[FMISS] == 1 && win_unmapped == 0);
    CHECK(C[0].tag[(0x10200010u >> 3) & (SETS - 1)][0] == (0x10200010u >> 3) + 1
          || C[0].tag[(0x10200010u >> 3) & (SETS - 1)][1] == (0x10200010u >> 3) + 1);
    insn(0x10002000);                   /* SIMMER's own code: no cache */
    CHECK(win_unmapped == 1 && C[0].n[FMISS] == 1 && C[0].n[ACC] == 1);
    remove(path);
}

static void test_pairs(void)
{
    begin(2, base_args);
    open_window();
    insn(TPA + 0x400);                  /* SRAM code: the PC that asks */
    ld(PSRAM_LO + 0x1234);
    ld(PSRAM_LO + 0x1238);              /* another line, same 64-byte block */
    st(PSRAM_LO + 0x2000 + WAY * 2);    /* a store: not a read pair */
    size_t found = 0;
    for (size_t i = 0; i < pair_cap; i++)
        if (pair_key[i]) {
            uint32_t pc = (uint32_t)(pair_key[i] >> 24 & 0xffffffffu);
            uint32_t blk = PSRAM_LO + (uint32_t)((pair_key[i] & 0xffffffu) << 6);
            CHECK(pc == TPA + 0x400 && blk == PSRAM_LO + 0x1200 && pair_n[i] == 2);
            found++;
        }
    CHECK(found == 1);
    for (int i = 0; i < 70000; i++)     /* past the table's first size */
        pair_add(TPA + 2 * (uint32_t)i, PSRAM_LO);
    CHECK(pair_used == 70001 && 4 * pair_used <= 3 * pair_cap);
}

static void test_bad_args(void)
{
    char *nostop[] = {"start=20000100"};
    char *badvar[] = {"start=20000100", "stop=20000200", "var=x/zz"};
    reset();
    CHECK(setup(1, nostop) != 0);
    reset();
    CHECK(setup(3, badvar) != 0);
}

int main(void)
{
    test_window();
    test_lru();
    test_writeback();
    test_flash_shares();
    test_sram_var();
    test_sram_file();
    test_layout();
    test_pairs();
    test_bad_args();
    reset();
    if (fails) {
        fprintf(stderr, "test_xipmodel: %d of %d checks failed\n", fails, checks);
        return 1;
    }
    printf("test_xipmodel: %d checks passed\n", checks);
    return 0;
}
