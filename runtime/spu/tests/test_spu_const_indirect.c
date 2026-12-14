/* Constant-target indirect branches (spu_lifter.py --const-indirect) against
 * the ordinary lift and the interpreter, through the real drain, dispatcher,
 * interrupt delivery and halt paths. Neutral synthetic program only
 * (tools/test_spu_const_indirect.py).
 *
 *   test_spu_const_indirect <entry> <lift|interp> [irq] [iterations]
 *
 * Prints one RESULT line: a few registers, the interrupt mark, pc, status,
 * stop code, the interrupt-enable state, and FNV digests of the whole
 * register file and local store. With an iteration count above 1 the entry
 * is run that many times (registers reset each time, local store once) and
 * the time per run is printed as well: the micro-benchmark mode. */
#define main ci_unused_mfc_main
#include "test_spu_mfc_slots.c"
#undef main
#include "ci_program.h"
#include "spu_interp.h"
#include <time.h>

extern void CI_REGISTER(void);

static void interp_entry(spu_context* c) { spu_interp_run(c, c->pc); }

static uint64_t fnv(const void* p, size_t n)
{
    const unsigned char* b = p;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

static void reset(spu_context* ctx, uint32_t entry, int irq, int ls)
{
    ctx->status = SPU_STATUS_RUNNING;
    ctx->pc = entry;
    ctx->int_enable = 0;
    ctx->irq_saved = 0;
    for (int i = 0; i < 128; i++)
        for (int j = 0; j < 4; j++) ctx->gpr[i]._u32[j] = 0x01010101u * (uint32_t)(i + 1) + (uint32_t)j;
    ctx->gpr[1] = spu_link(0x3FF00);
    ctx->event_mask = irq ? 0x2u : 0;
    ctx->event_status = irq ? 0x2u : 0;
    if (!ls) return;
    memset(ctx->ls, 0, SPU_LS_SIZE);
    memcpy(ctx->ls + CI_BASE, ci_program, sizeof(ci_program));
    /* LS 0: the interrupt vector the drain decodes (`br handler`). */
    memcpy(ctx->ls, ci_vector, sizeof(ci_vector));
    for (uint32_t a = 0x30000; a < 0x30200; a++) ctx->ls[a] = (uint8_t)(a * 7);
}

int main(int argc, char** argv)
{
    uint32_t entry = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : CI_BASE;
    int interp = argc > 2 && !strcmp(argv[2], "interp");
    int irq = argc > 3 && atoi(argv[3]);
    long iters = argc > 4 ? atol(argv[4]) : 1;
    spu_context* ctx = calloc(1, sizeof(*ctx)); CHECK(ctx != NULL);
    if (!ctx) return 1;
    spu_context_init(ctx, 0);
    spu_lifted_fn fn = interp_entry;
    if (!interp) {
        spu_begin_image(0);
        CI_REGISTER();
        fn = spu_lifted_lookup(ctx, entry);
        CHECK(fn != NULL);
        if (!fn) return 1;
    }
    int halted = 0;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    /* Local store is set up once: a timed run repeats the entry on the
     * store the previous run left (the benchmark loop only adds into it). */
    reset(ctx, entry, irq, 1);
    for (long n = 0; n < iters; n++) {
        if (n) reset(ctx, entry, irq, 0);
        halted = spu_run_with_halt(fn, ctx);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    uint32_t irq_mark = (uint32_t)ctx->ls[0x30100] << 24 | (uint32_t)ctx->ls[0x30101] << 16 |
                        (uint32_t)ctx->ls[0x30102] << 8 | ctx->ls[0x30103];
    printf("RESULT r23=%u r34=%u r35=%u mark=%u pc=%05x status=%x stop=%x ie=%u halted=%d "
           "regs=%016llx ls=%016llx failed=%d\n",
           ctx->gpr[23]._u32[0], ctx->gpr[34]._u32[0], ctx->gpr[35]._u32[0], irq_mark,
           ctx->pc & SPU_LS_MASK, ctx->status, ctx->stop_code, ctx->int_enable, halted,
           (unsigned long long)fnv(ctx->gpr, sizeof ctx->gpr),
           (unsigned long long)fnv(ctx->ls, SPU_LS_SIZE), g_fail);
    if (iters > 1)
        printf("TIME ns_per_run=%.1f\n",
               ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / (double)iters);
    return g_fail ? 1 : 0;
}
