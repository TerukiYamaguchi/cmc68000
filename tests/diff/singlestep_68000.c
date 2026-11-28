/*
 * singlestep_68000.c — SingleStepTests/680x0（68000 v1）による命令単位の検証（Issue #1 段階 1・2）
 *
 * 各テストの initial 状態をコアへ注入し、mc68k_execute(cpu, 1) で1命令だけ実行して、
 * 次の2種類を独立に検査する。
 *   状態（段階 1）: final 状態（レジスタ、SR、PC、プリフェッチキュー、RAM）との一致
 *   サイクル数（段階 2）: mc68k_execute の戻り値と length の一致
 *
 *   test_singlestep_68000 --data DIR [--baseline FILE] [--write-baseline FILE]
 *                         [--cycle-baseline FILE] [--write-cycle-baseline FILE]
 *                         [--report] [--details N] [--only OP]
 *
 *   --data DIR                   68000/v1 の *.json.gz があるディレクトリ
 *   --baseline FILE              状態の既知の不合格テスト一覧。これに無い不合格があれば非0で終了する
 *   --write-baseline FILE        今回の状態の不合格テスト一覧を FILE へ書く
 *   --cycle-baseline FILE        サイクル数の既知の不合格テスト一覧（扱いは --baseline と同じ）
 *   --write-cycle-baseline FILE  今回のサイクル数の不合格テスト一覧を FILE へ書く
 *   --report               判定しない（全件を報告して 0 で終了する。入力エラーは除く）
 *   --details N            操作ごとに表示する不一致の詳細件数（既定 3）
 *   --only OP              指定した操作（ファイル名から .json.gz を除いたもの）だけ実行する
 *
 * データの意味（上流の実データで確認）:
 *   pc は命令先頭のアドレス（prefetch[0] の位置）で、次にフェッチする語は pc+4。
 *   usp/ssp はそれぞれのスタックポインタの値で、使用中の側は A7 に相当する。
 *   initial の ram には pc と pc+2 の語が含まれない（プリフェッチキューにだけある）。
 *   length は DTACK 即応答（ウェイトなし）での総サイクル数。例外処理を含む。
 *
 * 公開 API には全レジスタとプリフェッチキューを設定する手段が無いので、tests/cpu の試験と同じく
 * cpu/cpu_internal.h を include してフィールドへ直接書く。
 */
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "mc68000/bus_hooks.h"
#include "mc68000/cpu.h"
#include "mc68000/cpu_types.h"
#include "cpu/cpu_internal.h"
#include "singlestep_json.h"

/* ================================================================== */
/* 定数                                                                 */
/* ================================================================== */

#define ADDR_SPACE      (1u << 24) /* 68000 のアドレスバスは 24 bit */
#define ADDR_MASK       (ADDR_SPACE - 1u)
#define MAX_RAM_ENTRIES 256  /* 1テストの ram 配列の上限（実データは数十件） */
#define MAX_TOUCHED     4096 /* 1テストで初期化・書込みするバイト数の上限 */
#define MAX_TESTS       16384 /* 1ファイルのテスト数の上限（実データは 8,065 件） */
#define NAME_MAX_LEN    128
#define OP_MAX_LEN      64
#define DETAIL_MAX_LEN  1024
#define DEFAULT_DETAILS 3
#define GZ_CHUNK        (1u << 20)
#define JSON_SUFFIX     ".json.gz"
/* mc68k_execute に渡すサイクル予算。1 呼出し = 1 ステップ（include/mc68000/cpu.h）。 */
#define ONE_STEP_CYCLES 1

/* 終了コード */
#define EXIT_PASS       0
#define EXIT_REGRESSION 1
#define EXIT_INPUT      2

/* ================================================================== */
/* テストデータ                                                         */
/* ================================================================== */

typedef struct {
    uint32_t d[8];
    uint32_t a[7];
    uint32_t usp, ssp, sr, pc;
    uint32_t prefetch[2];
    size_t ram_count;
    uint32_t ram_addr[MAX_RAM_ENTRIES];
    uint8_t ram_val[MAX_RAM_ENTRIES];
} ss_state_t;

typedef struct {
    char name[NAME_MAX_LEN];
    ss_state_t initial;
    ss_state_t final;
    uint32_t length; /* 総サイクル数 */
} ss_test_t;

/* ================================================================== */
/* メモリとバス                                                         */
/* ================================================================== */

static uint8_t g_mem[ADDR_SPACE];
static uint8_t g_expected_mark[ADDR_SPACE]; /* final.ram に載っているアドレスの印 */
static uint32_t g_touched[MAX_TOUCHED];     /* 0 に戻すアドレス（初期化と書込み） */
static size_t g_touched_count;
static uint32_t g_written[MAX_TOUCHED]; /* バスから書かれたアドレス */
static size_t g_written_count;
static bool g_overflow; /* g_touched / g_written の容量超過 */

static void mem_note(uint32_t *list, size_t *count, uint32_t addr) {
    if (*count >= MAX_TOUCHED) {
        g_overflow = true;
        return;
    }
    list[(*count)++] = addr;
}

static void mem_poke(uint32_t addr, uint8_t val) {
    addr &= ADDR_MASK;
    g_mem[addr] = val;
    mem_note(g_touched, &g_touched_count, addr);
}

static void mem_bus_write(uint32_t addr, uint8_t val) {
    addr &= ADDR_MASK;
    mem_poke(addr, val);
    mem_note(g_written, &g_written_count, addr);
}

static uint8_t mem_peek(uint32_t addr) {
    return g_mem[addr & ADDR_MASK];
}

/* 前のテストで触れたアドレスだけ 0 に戻す（16MB 全体を消すと遅いため）。 */
static void mem_clear_touched(void) {
    for (size_t i = 0; i < g_touched_count; i++)
        g_mem[g_touched[i]] = 0;
    g_touched_count = 0;
    g_written_count = 0;
    g_overflow = false;
}

static bool bus_read_byte(void *ctx, uint32_t addr, uint8_t *out) {
    (void)ctx;
    *out = mem_peek(addr);
    return true;
}

static bool bus_read_word(void *ctx, uint32_t addr, uint16_t *out) {
    (void)ctx;
    *out = (uint16_t)((mem_peek(addr) << 8) | mem_peek(addr + 1));
    return true;
}

static bool bus_read_long(void *ctx, uint32_t addr, uint32_t *out) {
    (void)ctx;
    *out = ((uint32_t)mem_peek(addr) << 24) | ((uint32_t)mem_peek(addr + 1) << 16) |
           ((uint32_t)mem_peek(addr + 2) << 8) | mem_peek(addr + 3);
    return true;
}

static bool bus_write_byte(void *ctx, uint32_t addr, uint8_t val) {
    (void)ctx;
    mem_bus_write(addr, val);
    return true;
}

static bool bus_write_word(void *ctx, uint32_t addr, uint16_t val) {
    (void)ctx;
    mem_bus_write(addr, (uint8_t)(val >> 8));
    mem_bus_write(addr + 1, (uint8_t)val);
    return true;
}

static bool bus_write_long(void *ctx, uint32_t addr, uint32_t val) {
    (void)ctx;
    mem_bus_write(addr, (uint8_t)(val >> 24));
    mem_bus_write(addr + 1, (uint8_t)(val >> 16));
    mem_bus_write(addr + 2, (uint8_t)(val >> 8));
    mem_bus_write(addr + 3, (uint8_t)val);
    return true;
}

/* ページ表は登録しない（ヒットしたアクセスはコールバックを通らず、書込みを記録できないため）。 */
static mc68k_bus_t make_bus(void) {
    mc68k_bus_t bus;
    memset(&bus, 0, sizeof(bus));
    bus.read_byte = bus_read_byte;
    bus.read_word = bus_read_word;
    bus.read_long = bus_read_long;
    bus.write_byte = bus_write_byte;
    bus.write_word = bus_write_word;
    bus.write_long = bus_write_long;
    return bus;
}

/* ================================================================== */
/* JSON からの読込み                                                    */
/* ================================================================== */

static bool parse_ram(ssj_parser_t *ps, ss_state_t *st) {
    if (!ssj_expect(ps, '['))
        return false;
    st->ram_count = 0;
    bool first = true;
    while (ssj_next_element(ps, ']', &first)) {
        uint32_t addr, val;
        if (!ssj_expect(ps, '[') || !ssj_u32(ps, &addr) || !ssj_expect(ps, ',') ||
            !ssj_u32(ps, &val) || !ssj_expect(ps, ']'))
            return false;
        if (val > 0xFFu)
            return ssj_fail(ps, "ram value out of byte range");
        if (st->ram_count >= MAX_RAM_ENTRIES)
            return ssj_fail(ps, "too many ram entries");
        st->ram_addr[st->ram_count] = addr;
        st->ram_val[st->ram_count] = (uint8_t)val;
        st->ram_count++;
    }
    return !ps->failed;
}

static bool parse_prefetch(ssj_parser_t *ps, ss_state_t *st) {
    return ssj_expect(ps, '[') && ssj_u32(ps, &st->prefetch[0]) && ssj_expect(ps, ',') &&
           ssj_u32(ps, &st->prefetch[1]) && ssj_expect(ps, ']');
}

/* 整数フィールドの名前と格納先の対応を返す。該当しなければ NULL。 */
static uint32_t *state_u32_field(ss_state_t *st, const char *key) {
    static const char *const dnames[8] = {"d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7"};
    static const char *const anames[7] = {"a0", "a1", "a2", "a3", "a4", "a5", "a6"};
    for (int i = 0; i < 8; i++)
        if (strcmp(key, dnames[i]) == 0)
            return &st->d[i];
    for (int i = 0; i < 7; i++)
        if (strcmp(key, anames[i]) == 0)
            return &st->a[i];
    if (strcmp(key, "usp") == 0)
        return &st->usp;
    if (strcmp(key, "ssp") == 0)
        return &st->ssp;
    if (strcmp(key, "sr") == 0)
        return &st->sr;
    if (strcmp(key, "pc") == 0)
        return &st->pc;
    return NULL;
}

/* 必須フィールド（d0-d7, a0-a6, usp, ssp, sr, pc, prefetch, ram）の数 */
#define STATE_FIELD_COUNT 21

static bool parse_state(ssj_parser_t *ps, ss_state_t *st) {
    if (!ssj_expect(ps, '{'))
        return false;
    int seen = 0;
    bool first = true;
    while (ssj_next_element(ps, '}', &first)) {
        char key[16];
        if (!ssj_string(ps, key, sizeof(key)) || !ssj_expect(ps, ':'))
            return false;
        uint32_t *field = state_u32_field(st, key);
        bool ok;
        if (field)
            ok = ssj_u32(ps, field);
        else if (strcmp(key, "prefetch") == 0)
            ok = parse_prefetch(ps, st);
        else if (strcmp(key, "ram") == 0)
            ok = parse_ram(ps, st);
        else
            return ssj_fail(ps, "unknown state field");
        if (!ok)
            return false;
        seen++;
    }
    if (ps->failed)
        return false;
    if (seen != STATE_FIELD_COUNT)
        return ssj_fail(ps, "state field count mismatch");
    if (st->sr > 0xFFFFu || st->prefetch[0] > 0xFFFFu || st->prefetch[1] > 0xFFFFu)
        return ssj_fail(ps, "sr/prefetch out of 16-bit range");
    return true;
}

/* テスト1件を読む。transactions は段階 3 まで使わないので読み飛ばす。 */
static bool parse_test(ssj_parser_t *ps, ss_test_t *t) {
    if (!ssj_expect(ps, '{'))
        return false;
    bool has_name = false, has_initial = false, has_final = false, has_length = false;
    bool first = true;
    while (ssj_next_element(ps, '}', &first)) {
        char key[32];
        if (!ssj_string(ps, key, sizeof(key)) || !ssj_expect(ps, ':'))
            return false;
        bool ok;
        if (strcmp(key, "name") == 0) {
            ok = ssj_string(ps, t->name, sizeof(t->name));
            has_name = true;
        } else if (strcmp(key, "initial") == 0) {
            ok = parse_state(ps, &t->initial);
            has_initial = true;
        } else if (strcmp(key, "final") == 0) {
            ok = parse_state(ps, &t->final);
            has_final = true;
        } else if (strcmp(key, "length") == 0) {
            ok = ssj_u32(ps, &t->length);
            has_length = true;
        } else {
            ok = ssj_skip_value(ps);
        }
        if (!ok)
            return false;
    }
    if (ps->failed)
        return false;
    if (!has_name || !has_initial || !has_final || !has_length)
        return ssj_fail(ps, "test is missing name/initial/final/length");
    return true;
}

/* gzip ファイルを丸ごと展開して NUL 終端のバッファで返す。失敗時は NULL。 */
static char *load_gz(const char *path, size_t *len_out) {
    gzFile gz = gzopen(path, "rb");
    if (!gz) {
        fprintf(stderr, "error: cannot open %s: %s\n", path, strerror(errno));
        return NULL;
    }
    size_t cap = GZ_CHUNK, len = 0;
    char *buf = malloc(cap + 1);
    if (!buf) {
        fprintf(stderr, "error: out of memory reading %s\n", path);
        gzclose(gz);
        return NULL;
    }
    for (;;) {
        if (cap - len < GZ_CHUNK) {
            size_t ncap = cap * 2;
            char *nbuf = realloc(buf, ncap + 1);
            if (!nbuf) {
                fprintf(stderr, "error: out of memory reading %s\n", path);
                free(buf);
                gzclose(gz);
                return NULL;
            }
            buf = nbuf;
            cap = ncap;
        }
        int n = gzread(gz, buf + len, GZ_CHUNK);
        if (n < 0) {
            int zerr;
            fprintf(stderr, "error: gzread %s: %s\n", path, gzerror(gz, &zerr));
            free(buf);
            gzclose(gz);
            return NULL;
        }
        if (n == 0)
            break;
        len += (size_t)n;
    }
    if (gzclose(gz) != Z_OK) {
        fprintf(stderr, "error: gzclose %s failed\n", path);
        free(buf);
        return NULL;
    }
    buf[len] = '\0';
    *len_out = len;
    return buf;
}

/* ================================================================== */
/* 注入・実行・比較                                                     */
/* ================================================================== */

static bool sr_supervisor(uint32_t sr) {
    return (sr & SR_S) != 0;
}

static void inject_state(mc68k_state_t *cpu, const ss_state_t *st) {
    mem_clear_touched();
    /* reset はベクタ 0/4 を読むだけなので、RAM を置く前に行う。 */
    mc68k_reset(cpu);
    for (size_t i = 0; i < st->ram_count; i++)
        mem_poke(st->ram_addr[i], st->ram_val[i]);

    memcpy(cpu->d, st->d, sizeof(cpu->d));
    memcpy(cpu->a, st->a, sizeof(st->a));
    cpu->sr = (uint16_t)st->sr;
    cpu->usp = st->usp;
    cpu->ssp = st->ssp;
    /* 使用中のスタックポインタは A7 にあり、usp/ssp のフィールドは使っていない側の退避値。 */
    cpu->a[7] = sr_supervisor(st->sr) ? st->ssp : st->usp;

    cpu->pc = st->pc;
    cpu->instr_pc = st->pc;
    cpu->prefetch_words[0] = (uint16_t)st->prefetch[0];
    cpu->prefetch_words[1] = (uint16_t)st->prefetch[1];
    cpu->prefetch_pc = st->pc;
    cpu->prefetch_next_pc = st->pc + 4u;
    cpu->prefetch_count = 2;
    cpu->prefetch_primed = true;
    cpu->prefetch_fault = 0;
    cpu->prefetch_flush = false;
}

typedef struct {
    char text[DETAIL_MAX_LEN];
    size_t len;
    uint32_t sr_diff; /* SR の不一致ビット */
    bool other_diff;  /* SR 以外の状態の不一致 */
    bool cycles_diff; /* サイクル数の不一致（状態とは別に判定する） */
} ss_diff_t;

static void diff_add(ss_diff_t *df, const char *fmt, ...) {
    if (df->len + 1 >= sizeof(df->text))
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(df->text + df->len, sizeof(df->text) - df->len, fmt, ap);
    va_end(ap);
    if (n > 0)
        df->len += (size_t)n;
    if (df->len >= sizeof(df->text))
        df->len = sizeof(df->text) - 1;
}

static void diff_u32(ss_diff_t *df, const char *what, uint32_t expected, uint32_t actual) {
    if (expected == actual)
        return;
    df->other_diff = true;
    diff_add(df, " %s=%08" PRIX32 "(exp %08" PRIX32 ")", what, actual, expected);
}

static void compare_regs(const mc68k_state_t *cpu, const ss_state_t *fin, ss_diff_t *df) {
    static const char *const dnames[8] = {"d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7"};
    static const char *const anames[7] = {"a0", "a1", "a2", "a3", "a4", "a5", "a6"};
    for (int i = 0; i < 8; i++)
        diff_u32(df, dnames[i], fin->d[i], cpu->d[i]);
    for (int i = 0; i < 7; i++)
        diff_u32(df, anames[i], fin->a[i], cpu->a[i]);
    /* 実行後の S ビットで、使用中の側を A7 と、使っていない側を退避フィールドと比べる。 */
    if (sr_supervisor(fin->sr)) {
        diff_u32(df, "ssp(a7)", fin->ssp, cpu->a[7]);
        diff_u32(df, "usp", fin->usp, cpu->usp);
    } else {
        diff_u32(df, "usp(a7)", fin->usp, cpu->a[7]);
        diff_u32(df, "ssp", fin->ssp, cpu->ssp);
    }
    if (fin->sr != cpu->sr) {
        df->sr_diff = fin->sr ^ cpu->sr;
        diff_add(df, " sr=%04X(exp %04" PRIX32 ")", cpu->sr, fin->sr);
    }
    diff_u32(df, "pc", fin->pc, cpu->pc);
}

static void compare_prefetch(const mc68k_state_t *cpu, const ss_state_t *fin, ss_diff_t *df) {
    diff_u32(df, "prefetch0", fin->prefetch[0], cpu->prefetch_words[0]);
    diff_u32(df, "prefetch1", fin->prefetch[1], cpu->prefetch_words[1]);
    /* 命令境界ではキューが満杯で、先頭が PC に一致し、保留フォルトが無いはず。 */
    if (cpu->prefetch_count != 2 || cpu->prefetch_pc != cpu->pc || cpu->prefetch_fault != 0) {
        df->other_diff = true;
        diff_add(df, " queue(count=%u pc=%08" PRIX32 " fault=%u)", (unsigned)cpu->prefetch_count,
                 cpu->prefetch_pc, (unsigned)cpu->prefetch_fault);
    }
}

static void compare_ram(const ss_state_t *fin, ss_diff_t *df) {
    for (size_t i = 0; i < fin->ram_count; i++) {
        uint32_t addr = fin->ram_addr[i] & ADDR_MASK;
        g_expected_mark[addr] = 1;
        uint8_t actual = mem_peek(addr);
        if (actual != fin->ram_val[i]) {
            df->other_diff = true;
            diff_add(df, " ram[%06" PRIX32 "]=%02X(exp %02X)", addr, actual, fin->ram_val[i]);
        }
    }
    /* final.ram に載っていないアドレスへの書込みも不一致とする。 */
    for (size_t i = 0; i < g_written_count; i++) {
        uint32_t addr = g_written[i];
        if (!g_expected_mark[addr]) {
            df->other_diff = true;
            diff_add(df, " unexpected-write[%06" PRIX32 "]=%02X", addr, mem_peek(addr));
            g_expected_mark[addr] = 1; /* 同じアドレスを重複して報告しない */
        }
    }
    for (size_t i = 0; i < fin->ram_count; i++)
        g_expected_mark[fin->ram_addr[i] & ADDR_MASK] = 0;
    for (size_t i = 0; i < g_written_count; i++)
        g_expected_mark[g_written[i]] = 0;
}

/* 1件実行して比較する。結果は df に入る（状態の一致は state_ok()、サイクル数は cycles_diff）。 */
static void run_test(mc68k_state_t *cpu, const ss_test_t *t, ss_diff_t *df) {
    memset(df, 0, sizeof(*df));
    inject_state(cpu, &t->initial);
    const int cycles = mc68k_execute(cpu, ONE_STEP_CYCLES);
    if (cycles < 0 || (uint32_t)cycles != t->length) {
        df->cycles_diff = true;
        diff_add(df, " cycles=%d(exp %" PRIu32 ")", cycles, t->length);
    }
    compare_regs(cpu, &t->final, df);
    compare_prefetch(cpu, &t->final, df);
    compare_ram(&t->final, df);
    if (cpu->exec_state != CPU_NORMAL) {
        df->other_diff = true;
        diff_add(df, " exec_state=%d", (int)cpu->exec_state);
    }
    if (g_overflow) {
        df->other_diff = true;
        diff_add(df, " (harness: touched-address list overflow)");
    }
}

static bool state_ok(const ss_diff_t *df) {
    return !df->other_diff && df->sr_diff == 0;
}

/* ================================================================== */
/* 未定義フラグ                                                         */
/* ================================================================== */

/* PRM で未定義とされている CCR ビット。ここに収まる SR だけの不一致は、判定を緩めずに
 * 別件数として数える（不具合かテスト側の前提かの分類材料）。
 *   ABCD/SBCD/NBCD: N・V は未定義。
 *   CHK: Z・V・C は未定義。N は範囲内のとき未定義。
 *   DIVS/DIVU: オーバーフロー時の N・Z、ゼロ除算時の N・Z・V は未定義。 */
static uint32_t undefined_ccr_mask(const char *op) {
    if (strcmp(op, "ABCD") == 0 || strcmp(op, "SBCD") == 0 || strcmp(op, "NBCD") == 0)
        return CCR_N | CCR_V;
    if (strcmp(op, "CHK") == 0)
        return CCR_N | CCR_Z | CCR_V | CCR_C;
    if (strcmp(op, "DIVS") == 0 || strcmp(op, "DIVU") == 0)
        return CCR_N | CCR_Z | CCR_V;
    return 0;
}

/* ================================================================== */
/* 不合格テストの集合（基準値）                                         */
/* ================================================================== */

/* 操作ごとの不合格テスト番号（ファイル内の 0 始まりの位置）。 */
typedef struct {
    char op[OP_MAX_LEN];
    size_t count;
    uint32_t *indices; /* 昇順 */
} ss_failset_t;

typedef struct {
    ss_failset_t *items;
    size_t count;
} ss_failsets_t;

static ss_failset_t *failsets_find(ss_failsets_t *fs, const char *op) {
    for (size_t i = 0; i < fs->count; i++)
        if (strcmp(fs->items[i].op, op) == 0)
            return &fs->items[i];
    return NULL;
}

static ss_failset_t *failsets_add(ss_failsets_t *fs, const char *op) {
    ss_failset_t *items = realloc(fs->items, (fs->count + 1) * sizeof(*items));
    if (!items)
        return NULL;
    fs->items = items;
    ss_failset_t *f = &fs->items[fs->count++];
    memset(f, 0, sizeof(*f));
    snprintf(f->op, sizeof(f->op), "%s", op);
    return f;
}

static bool failset_push(ss_failset_t *f, uint32_t index) {
    uint32_t *p = realloc(f->indices, (f->count + 1) * sizeof(*p));
    if (!p)
        return false;
    f->indices = p;
    f->indices[f->count++] = index;
    return true;
}

static bool failset_contains(const ss_failset_t *f, uint32_t index) {
    size_t lo = 0, hi = f ? f->count : 0;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (f->indices[mid] == index)
            return true;
        if (f->indices[mid] < index)
            lo = mid + 1;
        else
            hi = mid;
    }
    return false;
}

static void failsets_free(ss_failsets_t *fs) {
    for (size_t i = 0; i < fs->count; i++)
        free(fs->items[i].indices);
    free(fs->items);
    fs->items = NULL;
    fs->count = 0;
}

/* 範囲表記（"1-5 9 12-14"）を読んで f へ追加する。昇順でなければエラー。 */
static bool parse_ranges(const char *s, ss_failset_t *f) {
    const char *p = s;
    while (*p) {
        while (*p == ' ')
            p++;
        if (!*p)
            break;
        char *endp;
        unsigned long lo = strtoul(p, &endp, 10);
        if (endp == p)
            return false;
        unsigned long hi = lo;
        p = endp;
        if (*p == '-') {
            p++;
            hi = strtoul(p, &endp, 10);
            if (endp == p || hi < lo)
                return false;
            p = endp;
        }
        if (*p != ' ' && *p != '\0')
            return false;
        for (unsigned long v = lo; v <= hi; v++) {
            if (v > UINT32_MAX)
                return false;
            if (f->count > 0 && f->indices[f->count - 1] >= v)
                return false;
            if (!failset_push(f, (uint32_t)v))
                return false;
        }
    }
    return true;
}

/* 基準値ファイル（CSV: "op,ranges"。# 始まりの行と空行は無視）を読む。 */
#define BASELINE_LINE_MAX 65536
static bool load_baseline(const char *path, ss_failsets_t *fs) {
    FILE *fp = fopen(path, "r");
    if (!fp) {
        fprintf(stderr, "error: cannot open baseline %s: %s\n", path, strerror(errno));
        return false;
    }
    static char line[BASELINE_LINE_MAX];
    int lineno = 0;
    bool ok = true;
    while (ok && fgets(line, sizeof(line), fp)) {
        lineno++;
        size_t n = strlen(line);
        if (n > 0 && line[n - 1] != '\n' && !feof(fp)) {
            fprintf(stderr, "error: %s:%d: line too long\n", path, lineno);
            ok = false;
            break;
        }
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';
        if (n == 0 || line[0] == '#')
            continue;
        char *comma = strchr(line, ',');
        if (!comma || (size_t)(comma - line) >= OP_MAX_LEN) {
            fprintf(stderr, "error: %s:%d: expected 'op,ranges'\n", path, lineno);
            ok = false;
            break;
        }
        *comma = '\0';
        if (failsets_find(fs, line)) {
            fprintf(stderr, "error: %s:%d: duplicate op %s\n", path, lineno, line);
            ok = false;
            break;
        }
        ss_failset_t *f = failsets_add(fs, line);
        if (!f || !parse_ranges(comma + 1, f)) {
            fprintf(stderr, "error: %s:%d: invalid ranges\n", path, lineno);
            ok = false;
        }
    }
    if (ferror(fp)) {
        fprintf(stderr, "error: reading %s failed\n", path);
        ok = false;
    }
    fclose(fp);
    return ok;
}

static void write_ranges(FILE *fp, const ss_failset_t *f) {
    size_t i = 0;
    bool first = true;
    while (i < f->count) {
        size_t j = i;
        while (j + 1 < f->count && f->indices[j + 1] == f->indices[j] + 1)
            j++;
        fprintf(fp, first ? "" : " ");
        first = false;
        if (j == i)
            fprintf(fp, "%" PRIu32, f->indices[i]);
        else
            fprintf(fp, "%" PRIu32 "-%" PRIu32, f->indices[i], f->indices[j]);
        i = j + 1;
    }
}

static bool write_baseline(const char *path, const ss_failsets_t *fs, const char *label,
                           const char *option) {
    FILE *fp = fopen(path, "w");
    if (!fp) {
        fprintf(stderr, "error: cannot write baseline %s: %s\n", path, strerror(errno));
        return false;
    }
    fprintf(fp,
            "# SingleStepTests 68000 v1 の既知の不合格テスト（Issue #1、%s）。\n"
            "# 形式: op,不合格テストの番号（ファイル内の 0 始まりの位置。範囲表記）\n"
            "# test_singlestep_68000 %s で生成する。手で編集しない。\n",
            label, option);
    for (size_t i = 0; i < fs->count; i++) {
        if (fs->items[i].count == 0)
            continue;
        fprintf(fp, "%s,", fs->items[i].op);
        write_ranges(fp, &fs->items[i]);
        fputc('\n', fp);
    }
    bool ok = !ferror(fp);
    if (fclose(fp) != 0)
        ok = false;
    if (!ok)
        fprintf(stderr, "error: writing %s failed\n", path);
    return ok;
}

/* ================================================================== */
/* 操作ファイルの実行                                                   */
/* ================================================================== */

/* 独立に判定する検査の種類。それぞれに基準値と不合格一覧を持つ。 */
typedef enum { CHECK_STATE, CHECK_CYCLES, CHECK_COUNT } ss_check_kind_t;

typedef struct {
    const char *label;              /* 出力の見出し */
    const char *write_option;       /* 基準値を生成するオプション名（ファイルの注記用） */
    const char *baseline_path;      /* NULL なら判定しない */
    const char *write_baseline_path;
    ss_failsets_t known, failed;
    uint64_t passed, regressions, fixed;
} ss_check_t;

typedef struct {
    const char *data_dir;
    const char *only;
    bool report;
    int details;
} ss_options_t;

/* 不一致の詳細1件。操作の集計行の後にまとめて表示する。 */
typedef struct {
    char line[NAME_MAX_LEN + DETAIL_MAX_LEN + 32];
} ss_detail_t;

static void format_detail(ss_detail_t *out, const ss_test_t *t, uint32_t index,
                          const ss_diff_t *df, bool is_new) {
    snprintf(out->line, sizeof(out->line), "    %s#%" PRIu32 " [%s]:%s", is_new ? "NEW " : "",
             index, t->name, df->text);
}

/* 1操作分の、検査ごとの集計。 */
typedef struct {
    ss_failset_t *failed;      /* 今回の不合格一覧（この操作の分） */
    const ss_failset_t *known; /* 基準値（この操作の分。無ければ NULL） */
    uint64_t passed, regressions;
} ss_op_check_t;

/* 1件の結果を検査1種類分だけ記録する。新しい不合格なら *is_new を立てる。 */
static bool record_result(ss_op_check_t *oc, const ss_check_t *check, uint32_t index, bool pass,
                          bool *is_new) {
    if (pass) {
        oc->passed++;
        return true;
    }
    if (!failset_push(oc->failed, index)) {
        fprintf(stderr, "error: out of memory\n");
        return false;
    }
    if (check->baseline_path && !failset_contains(oc->known, index)) {
        oc->regressions++;
        *is_new = true;
    }
    return true;
}

static uint64_t count_fixed(const ss_failset_t *known, const ss_failset_t *failed) {
    uint64_t fixed = 0;
    if (known)
        for (size_t i = 0; i < known->count; i++)
            if (!failset_contains(failed, known->indices[i]))
                fixed++;
    return fixed;
}

static double percent(uint64_t passed, uint64_t total) {
    return total ? 100.0 * (double)passed / (double)total : 0.0;
}

static void print_op_summary(const char *op, uint64_t total, uint64_t undef_only,
                             const ss_op_check_t oc[CHECK_COUNT], const uint64_t fixed[CHECK_COUNT],
                             const ss_check_t checks[CHECK_COUNT]) {
    printf("%-14s", op);
    for (int k = 0; k < CHECK_COUNT; k++)
        printf("  %s %5" PRIu64 "/%5" PRIu64 " (%6.2f%%)", checks[k].label, oc[k].passed, total,
               percent(oc[k].passed, total));
    if (undef_only)
        printf("  undefined-flags-only=%" PRIu64, undef_only);
    for (int k = 0; k < CHECK_COUNT; k++) {
        if (oc[k].regressions)
            printf("  NEW-FAIL(%s)=%" PRIu64, checks[k].label, oc[k].regressions);
        if (fixed[k])
            printf("  fixed(%s)=%" PRIu64, checks[k].label, fixed[k]);
    }
    printf("\n");
}

/* 1ファイル分を実行する。入力エラーなら false。 */
static bool run_op_file(mc68k_state_t *cpu, const char *path, const char *op,
                        const ss_options_t *opt, ss_check_t checks[CHECK_COUNT],
                        uint64_t *total_out, uint64_t *undef_only_out) {
    ss_op_check_t oc[CHECK_COUNT];
    memset(oc, 0, sizeof(oc));
    for (int k = 0; k < CHECK_COUNT; k++) {
        oc[k].failed = failsets_add(&checks[k].failed, op);
        oc[k].known = failsets_find(&checks[k].known, op);
        if (!oc[k].failed) {
            fprintf(stderr, "error: out of memory\n");
            return false;
        }
    }
    size_t len;
    char *text = load_gz(path, &len);
    if (!text)
        return false;
    ss_detail_t *details = NULL;
    if (opt->details > 0) {
        details = calloc((size_t)opt->details, sizeof(*details));
        if (!details) {
            fprintf(stderr, "error: out of memory\n");
            free(text);
            return false;
        }
    }
    static ss_test_t test;
    ssj_parser_t ps;
    ssj_init(&ps, text, len);
    const uint32_t mask = undefined_ccr_mask(op);
    uint64_t total = 0, undef_only = 0;
    int shown = 0;
    bool first = true;
    bool ok = ssj_expect(&ps, '[');
    while (ok && ssj_next_element(&ps, ']', &first)) {
        if (!parse_test(&ps, &test)) {
            ok = false;
            break;
        }
        if (total >= MAX_TESTS) {
            ok = ssj_fail(&ps, "too many tests in file");
            break;
        }
        const uint32_t index = (uint32_t)total++;
        ss_diff_t df;
        run_test(cpu, &test, &df);
        const bool pass[CHECK_COUNT] = {[CHECK_STATE] = state_ok(&df),
                                        [CHECK_CYCLES] = !df.cycles_diff};
        if (!pass[CHECK_STATE] && !df.other_diff && (df.sr_diff & ~mask) == 0)
            undef_only++;
        bool is_new = false;
        for (int k = 0; ok && k < CHECK_COUNT; k++)
            ok = record_result(&oc[k], &checks[k], index, pass[k], &is_new);
        if (ok && (!pass[CHECK_STATE] || !pass[CHECK_CYCLES]) && shown < opt->details)
            format_detail(&details[shown++], &test, index, &df, is_new);
    }
    if (ok && !ps.failed)
        ok = ssj_finish(&ps);
    free(text);
    if (!ok) {
        if (ps.failed)
            fprintf(stderr, "error: %s: %s\n", path, ps.error);
        free(details);
        return false;
    }
    uint64_t fixed[CHECK_COUNT];
    for (int k = 0; k < CHECK_COUNT; k++) {
        fixed[k] = count_fixed(oc[k].known, oc[k].failed);
        checks[k].passed += oc[k].passed;
        checks[k].regressions += oc[k].regressions;
        checks[k].fixed += fixed[k];
    }
    print_op_summary(op, total, undef_only, oc, fixed, checks);
    for (int i = 0; i < shown; i++)
        printf("%s\n", details[i].line);
    free(details);
    *total_out += total;
    *undef_only_out += undef_only;
    return true;
}

/* ================================================================== */
/* ディレクトリの列挙                                                   */
/* ================================================================== */

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static bool has_suffix(const char *s, const char *suffix) {
    size_t n = strlen(s), m = strlen(suffix);
    return n > m && strcmp(s + n - m, suffix) == 0;
}

/* DIR 直下の *.json.gz を名前順で返す。失敗時は NULL。 */
static char **list_op_files(const char *dir, size_t *count_out) {
    DIR *d = opendir(dir);
    if (!d) {
        fprintf(stderr, "error: cannot open data dir %s: %s\n", dir, strerror(errno));
        return NULL;
    }
    char **names = NULL;
    size_t count = 0;
    struct dirent *e;
    bool ok = true;
    while (ok && (e = readdir(d)) != NULL) {
        if (!has_suffix(e->d_name, JSON_SUFFIX))
            continue;
        char **nn = realloc(names, (count + 1) * sizeof(*nn));
        char *dup = nn ? strdup(e->d_name) : NULL;
        if (!nn || !dup) {
            free(nn ? nn : names);
            names = NULL;
            ok = false;
            fprintf(stderr, "error: out of memory\n");
            break;
        }
        names = nn;
        names[count++] = dup;
    }
    closedir(d);
    if (!ok)
        return NULL;
    if (count == 0) {
        fprintf(stderr, "error: no *%s in %s (run scripts/fetch_singlestep.sh)\n", JSON_SUFFIX,
                dir);
        free(names);
        return NULL;
    }
    qsort(names, count, sizeof(*names), cmp_str);
    *count_out = count;
    return names;
}

/* ================================================================== */
/* main                                                                 */
/* ================================================================== */

static void usage(const char *argv0) {
    fprintf(stderr,
            "usage: %s --data DIR [--baseline FILE] [--write-baseline FILE]\n"
            "          [--cycle-baseline FILE] [--write-cycle-baseline FILE]\n"
            "          [--report] [--details N] [--only OP]\n",
            argv0);
}

static bool parse_args(int argc, char **argv, ss_options_t *opt, ss_check_t checks[CHECK_COUNT]) {
    memset(opt, 0, sizeof(*opt));
    opt->details = DEFAULT_DETAILS;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const bool has_value = i + 1 < argc;
        if (strcmp(a, "--data") == 0 && has_value)
            opt->data_dir = argv[++i];
        else if (strcmp(a, "--baseline") == 0 && has_value)
            checks[CHECK_STATE].baseline_path = argv[++i];
        else if (strcmp(a, "--write-baseline") == 0 && has_value)
            checks[CHECK_STATE].write_baseline_path = argv[++i];
        else if (strcmp(a, "--cycle-baseline") == 0 && has_value)
            checks[CHECK_CYCLES].baseline_path = argv[++i];
        else if (strcmp(a, "--write-cycle-baseline") == 0 && has_value)
            checks[CHECK_CYCLES].write_baseline_path = argv[++i];
        else if (strcmp(a, "--only") == 0 && has_value)
            opt->only = argv[++i];
        else if (strcmp(a, "--details") == 0 && has_value) {
            char *endp;
            long v = strtol(argv[++i], &endp, 10);
            if (*endp != '\0' || v < 0 || v > INT32_MAX)
                return false;
            opt->details = (int)v;
        } else if (strcmp(a, "--report") == 0)
            opt->report = true;
        else
            return false;
    }
    return opt->data_dir != NULL;
}

static void print_totals(uint64_t total, uint64_t undef_only, const ss_check_t checks[CHECK_COUNT]) {
    printf("TOTAL         ");
    for (int k = 0; k < CHECK_COUNT; k++)
        printf("  %s %" PRIu64 "/%" PRIu64 " (%.2f%%)", checks[k].label, checks[k].passed, total,
               percent(checks[k].passed, total));
    printf("  undefined-flags-only=%" PRIu64 "\n", undef_only);
    for (int k = 0; k < CHECK_COUNT; k++) {
        if (!checks[k].baseline_path)
            continue;
        printf("%-14s  NEW-FAIL=%" PRIu64 "  fixed=%" PRIu64 "\n", checks[k].label,
               checks[k].regressions, checks[k].fixed);
        if (checks[k].fixed > 0)
            printf("note: %" PRIu64 " known %s failures now pass; regenerate the baseline with "
                   "%s\n",
                   checks[k].fixed, checks[k].label, checks[k].write_option);
    }
}

static void free_checks(ss_check_t checks[CHECK_COUNT]) {
    for (int k = 0; k < CHECK_COUNT; k++) {
        failsets_free(&checks[k].known);
        failsets_free(&checks[k].failed);
    }
}

int main(int argc, char **argv) {
    ss_check_t checks[CHECK_COUNT] = {
        [CHECK_STATE] = {.label = "state", .write_option = "--write-baseline"},
        [CHECK_CYCLES] = {.label = "cycles", .write_option = "--write-cycle-baseline"},
    };
    ss_options_t opt;
    if (!parse_args(argc, argv, &opt, checks)) {
        usage(argv[0]);
        return EXIT_INPUT;
    }
    for (int k = 0; k < CHECK_COUNT; k++) {
        if (checks[k].baseline_path && !load_baseline(checks[k].baseline_path, &checks[k].known)) {
            free_checks(checks);
            return EXIT_INPUT;
        }
    }

    size_t nfiles = 0;
    char **files = list_op_files(opt.data_dir, &nfiles);
    if (!files) {
        free_checks(checks);
        return EXIT_INPUT;
    }

    mc68k_bus_t bus = make_bus();
    mc68k_state_t *cpu = mc68k_create_model(&bus, MC68K_MODEL_68000);
    bool ok = cpu != NULL;
    if (!ok)
        fprintf(stderr, "error: mc68k_create_model failed\n");

    uint64_t total = 0, undef_only = 0;
    size_t ran = 0;
    for (size_t i = 0; ok && i < nfiles; i++) {
        char op[OP_MAX_LEN];
        size_t oplen = strlen(files[i]) - strlen(JSON_SUFFIX);
        if (oplen >= sizeof(op)) {
            fprintf(stderr, "error: file name too long: %s\n", files[i]);
            ok = false;
            break;
        }
        memcpy(op, files[i], oplen);
        op[oplen] = '\0';
        if (opt.only && strcmp(opt.only, op) != 0)
            continue;
        char path[4096];
        if (snprintf(path, sizeof(path), "%s/%s", opt.data_dir, files[i]) >= (int)sizeof(path)) {
            fprintf(stderr, "error: path too long\n");
            ok = false;
            break;
        }
        ok = run_op_file(cpu, path, op, &opt, checks, &total, &undef_only);
        ran++;
    }
    if (ok && opt.only && ran == 0) {
        fprintf(stderr, "error: op %s not found in %s\n", opt.only, opt.data_dir);
        ok = false;
    }
    if (ok)
        print_totals(total, undef_only, checks);
    for (int k = 0; ok && k < CHECK_COUNT; k++)
        if (checks[k].write_baseline_path)
            ok = write_baseline(checks[k].write_baseline_path, &checks[k].failed, checks[k].label,
                                checks[k].write_option);

    bool regressed = false;
    for (int k = 0; k < CHECK_COUNT; k++)
        if (checks[k].baseline_path && checks[k].regressions > 0)
            regressed = true;

    if (cpu)
        mc68k_destroy(cpu);
    for (size_t i = 0; i < nfiles; i++)
        free(files[i]);
    free(files);
    free_checks(checks);

    if (!ok)
        return EXIT_INPUT;
    if (!opt.report && regressed)
        return EXIT_REGRESSION;
    return EXIT_PASS;
}
