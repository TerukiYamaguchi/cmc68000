/*
 * test_linef_hook.c — mc68k_set_linef_hook()（Line-F 例外の通知）のテスト
 *
 *   1. 68000 の F-line 命令: 1 回だけ通知し、pc = 命令番地、opword = 命令語、
 *      SR・A7 は例外前の値（スーパーバイザは SSP、ユーザーは USP）。その後は通常どおり
 *      ベクタ 11 のハンドラへ進む
 *   2. 68040 FPU の未実装命令（format $2）: pc = 命令先頭（積まれる PC は次の命令）
 *   3. 68060 の FP 無効（PCR.DFP、format $4）: 1 回だけ通知し、pc = 命令先頭
 *   4. 68040 FPU の FP 例外（format $3、ベクタ 11 以外）: 通知しない
 *   5. フック NULL で通知しない
 */
#include "mc68000/cpu.h"
#include "cpu/cpu_internal.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#define RAM_SIZE  0x10000u
#define SSP_INIT  0x8000u
#define USP_INIT  0x7000u
#define RESET_PC  0x100u
#define TEST_PC   0x400u
#define DATA_AREA 0x6000u
#define HANDLER   0x3000u
#define SR_SUP    0x2700
#define SR_USER   0x0000
#define VEC_FLINE 11
#define VEC_OVFL  53
#define PCR_DFP   0x2u
#define BRA_SELF  0x60fe

#define FRAME_FMT_SHIFT 12
#define FRAME_FMT_2     0x2u
#define FRAME_FMT_4     0x4u

static uint8_t ram[RAM_SIZE];

static bool rb(void *c, uint32_t a, uint8_t *v) {
    (void)c;
    if (a >= RAM_SIZE)
        return false;
    *v = ram[a];
    return true;
}
static bool rw(void *c, uint32_t a, uint16_t *v) {
    (void)c;
    if (a + 2 > RAM_SIZE)
        return false;
    *v = (uint16_t)(ram[a] << 8 | ram[a + 1]);
    return true;
}
static bool rl(void *c, uint32_t a, uint32_t *v) {
    (void)c;
    if (a + 4 > RAM_SIZE)
        return false;
    *v = (uint32_t)ram[a] << 24 | (uint32_t)ram[a + 1] << 16 | (uint32_t)ram[a + 2] << 8 |
         ram[a + 3];
    return true;
}
static bool wb(void *c, uint32_t a, uint8_t v) {
    (void)c;
    if (a >= RAM_SIZE)
        return false;
    ram[a] = v;
    return true;
}
static bool ww(void *c, uint32_t a, uint16_t v) {
    (void)c;
    if (a + 2 > RAM_SIZE)
        return false;
    ram[a] = (uint8_t)(v >> 8);
    ram[a + 1] = (uint8_t)v;
    return true;
}
static bool wl(void *c, uint32_t a, uint32_t v) {
    (void)c;
    if (a + 4 > RAM_SIZE)
        return false;
    ram[a] = (uint8_t)(v >> 24);
    ram[a + 1] = (uint8_t)(v >> 16);
    ram[a + 2] = (uint8_t)(v >> 8);
    ram[a + 3] = (uint8_t)v;
    return true;
}

static void h_word(uint32_t a, uint16_t v) {
    if (!ww(NULL, a, v))
        abort();
}
static void h_long(uint32_t a, uint32_t v) {
    if (!wl(NULL, a, v))
        abort();
}
static uint16_t ram_w(uint32_t a) {
    uint16_t v;
    if (!rw(NULL, a, &v))
        abort();
    return v;
}
static uint32_t ram_l(uint32_t a) {
    uint32_t v;
    if (!rl(NULL, a, &v))
        abort();
    return v;
}

static uint32_t handler(int vec) {
    return HANDLER + (uint32_t)vec * 8u;
}

/* ---- フックの記録 ---- */
typedef struct {
    int count;
    uint32_t pc;
    uint16_t opword;
    uint16_t sr;
    uint32_t a7;
    uint32_t d0;
    void *ctx;
} hook_log_t;

static hook_log_t g_log;

static void record_hook(mc68k_state_t *cpu, uint32_t pc, uint16_t opword, void *ctx) {
    mc68k_regs_t r;
    mc68k_get_regs(cpu, &r);
    g_log.count++;
    g_log.pc = pc;
    g_log.opword = opword;
    g_log.sr = r.sr;
    g_log.a7 = r.a[7];
    g_log.d0 = r.d[0];
    g_log.ctx = ctx;
}

static mc68k_state_t *make(mc68k_model_t model, mc68k_fpu_config_t fpu) {
    mc68k_bus_t bus = {.read_byte = rb,
                       .read_word = rw,
                       .read_long = rl,
                       .write_byte = wb,
                       .write_word = ww,
                       .write_long = wl};
    memset(ram, 0, sizeof ram);
    h_long(0, SSP_INIT);
    h_long(4, RESET_PC);
    for (int v = 2; v < 64; ++v) {
        h_long((uint32_t)v * 4u, handler(v));
        h_word(handler(v), BRA_SELF);
    }
    mc68k_state_t *cpu = fpu == MC68K_FPU_NONE ? mc68k_create_model(&bus, model)
                                               : mc68k_create_model_with_fpu(&bus, model, fpu);
    assert(cpu);
    mc68k_reset(cpu);
    memset(&g_log, 0, sizeof g_log);
    return cpu;
}

/* 命令語列を TEST_PC に置き、指定の SR で 1 命令実行する。 */
static void step_at(mc68k_state_t *cpu, uint16_t sr, const uint16_t *w, int n) {
    for (int i = 0; i < n; ++i)
        h_word(TEST_PC + (uint32_t)i * 2u, w[i]);
    cpu->a[7] = SSP_INIT;
    cpu->usp = USP_INIT;
    cpu->pc = TEST_PC;
    cpu_set_sr(cpu, sr);
    mc68k_execute(cpu, 1);
}
#define STEP(cpu, sr, ...)                                         \
    do {                                                           \
        const uint16_t w_[] = {__VA_ARGS__};                       \
        step_at((cpu), (sr), w_, (int)(sizeof w_ / sizeof w_[0])); \
    } while (0)

static int g_ctx_tag;

/* ---- 1. 68000: スーパーバイザ ---- */
static void test_68000_supervisor(void) {
    mc68k_state_t *cpu = make(MC68K_MODEL_68000, MC68K_FPU_NONE);
    mc68k_set_linef_hook(cpu, record_hook, &g_ctx_tag);
    cpu->d[0] = 0x12345678u;
    STEP(cpu, SR_SUP, 0xff09); /* DOS _PRINT 相当 */

    assert(g_log.count == 1);
    assert(g_log.pc == TEST_PC);
    assert(g_log.opword == 0xff09);
    assert(g_log.sr == SR_SUP);
    assert(g_log.a7 == SSP_INIT);
    assert(g_log.d0 == 0x12345678u);
    assert(g_log.ctx == &g_ctx_tag);
    /* 例外処理は通常どおり: ハンドラへ進み、6 バイトのフレームに例外前の SR と命令番地 */
    assert(cpu->pc == handler(VEC_FLINE));
    assert(cpu->a[7] == SSP_INIT - 6);
    assert(ram_w(SSP_INIT - 6) == SR_SUP);
    assert(ram_l(SSP_INIT - 4) == TEST_PC);
    mc68k_destroy(cpu);
}

/* ---- 1. 68000: ユーザー（A7 = USP） ---- */
static void test_68000_user(void) {
    mc68k_state_t *cpu = make(MC68K_MODEL_68000, MC68K_FPU_NONE);
    mc68k_set_linef_hook(cpu, record_hook, NULL);
    STEP(cpu, SR_USER, 0xffff);

    assert(g_log.count == 1);
    assert(g_log.pc == TEST_PC);
    assert(g_log.opword == 0xffff);
    assert(g_log.sr == SR_USER);
    assert(g_log.a7 == USP_INIT);
    assert(cpu->pc == handler(VEC_FLINE));
    assert(cpu->a[7] == SSP_INIT - 6); /* フレームは SSP に積む */
    mc68k_destroy(cpu);
}

/* ---- 2. 68040 FPU 未実装命令（format $2） ---- */
static void test_68040_unimplemented(void) {
    mc68k_state_t *cpu = make(MC68K_MODEL_68040, MC68K_FPU_68040);
    mc68k_set_linef_hook(cpu, record_hook, NULL);
    STEP(cpu, SR_SUP, 0xf200, 0x040e); /* FSIN FP1,FP0（040 では未実装） */

    assert(g_log.count == 1);
    assert(g_log.pc == TEST_PC);
    assert(g_log.opword == 0xf200);
    assert(g_log.sr == SR_SUP);
    assert(g_log.a7 == SSP_INIT);
    assert(cpu->pc == handler(VEC_FLINE));
    const uint32_t base = SSP_INIT - 12;
    assert(ram_l(base + 2) == TEST_PC + 4); /* 積まれる PC は次の命令 */
    assert(ram_w(base + 6) == (uint16_t)(FRAME_FMT_2 << FRAME_FMT_SHIFT | VEC_FLINE * 4));
    mc68k_destroy(cpu);
}

/* ---- 3. 68060 FP 無効（format $4） ---- */
static void test_68060_disabled_fpu(void) {
    mc68k_state_t *cpu = make(MC68K_MODEL_68060, MC68K_FPU_68060);
    mc68k_set_linef_hook(cpu, record_hook, NULL);
    cpu->pcr = PCR_DFP;
    STEP(cpu, SR_SUP, 0xf280, 0x0000); /* FNOP */

    assert(g_log.count == 1);
    assert(g_log.pc == TEST_PC);
    assert(g_log.opword == 0xf280);
    assert(g_log.a7 == SSP_INIT);
    assert(cpu->pc == handler(VEC_FLINE));
    const uint32_t base = SSP_INIT - 16;
    assert(ram_l(base + 2) == TEST_PC + 4);
    assert(ram_w(base + 6) == (uint16_t)(FRAME_FMT_4 << FRAME_FMT_SHIFT | VEC_FLINE * 4));
    mc68k_destroy(cpu);
}

/* ---- 4. 68040 FP 例外（format $3、ベクタ 11 以外）は通知しない ---- */
static void test_68040_fp_exception_not_notified(void) {
    mc68k_state_t *cpu = make(MC68K_MODEL_68040, MC68K_FPU_68040);
    mc68k_set_linef_hook(cpu, record_hook, NULL);
    cpu->fpu040->state.fpcr_enable = MC68K_FPU_EXC_OVFL;
    cpu->fpu040->state.fp[0] = (mc68k_fp80_t){0x4080, 0x8000000000000000ull}; /* 2^129 */
    cpu->a[1] = DATA_AREA;
    STEP(cpu, SR_SUP, 0xf211, 0x6400); /* FMOVE.S FP0,(A1): single で溢れる */

    assert(cpu->last_exception_vector == VEC_OVFL);
    assert(g_log.count == 0);
    mc68k_destroy(cpu);
}

/* ---- 5. フック NULL で通知しない ---- */
static void test_unregistered(void) {
    mc68k_state_t *cpu = make(MC68K_MODEL_68000, MC68K_FPU_NONE);
    mc68k_set_linef_hook(cpu, record_hook, NULL);
    mc68k_set_linef_hook(cpu, NULL, NULL);
    STEP(cpu, SR_SUP, 0xff09);

    assert(g_log.count == 0);
    assert(cpu->pc == handler(VEC_FLINE));
    mc68k_destroy(cpu);
}

int main(void) {
    test_68000_supervisor();
    test_68000_user();
    test_68040_unimplemented();
    test_68060_disabled_fpu();
    test_68040_fp_exception_not_notified();
    test_unregistered();
    return 0;
}
