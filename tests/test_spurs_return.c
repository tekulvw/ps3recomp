/* Synthetic policy modules on the real scheduler. The test driver exposes
 * the channel implementation's private job-start hook in its own TU. */
#include "../libs/spurs/cellSpurs.c"
#include <assert.h>
#include <stdatomic.h>
void test_job_start(spu_context*, int);
void spu_indirect_branch(spu_context*);
uint8_t* vm_base;
uint32_t ppu_vm_size = 0x60000;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi, g_barrier_sync_watch;
uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
unsigned long long ps3_ms_now(void) { return ps3_ft_now() / 1000000; }
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a,uint64_t v,int w) { (void)a;(void)v;(void)w; }
void sys_event_queue_cancel_by_id(u32 id) { (void)id; }
void sys_event_queue_uncancel_by_id(u32 id) { (void)id; }

#ifdef _WIN32
/* COFF can retain references from unused async/taskset paths. None may
 * participate in the manufactured policy modules. */
int sys_event_queue_push_by_id(uint32_t q, uint64_t src, uint64_t a, uint64_t b, uint64_t d)
{ (void)q; (void)src; (void)a; (void)b; (void)d; abort(); }
void spu_thread_publish_ctx(uint32_t tid, void* c) { (void)tid; (void)c; abort(); }
uint64_t spurs_pm_build_context(uint8_t* p, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{ (void)p; (void)a; (void)b; (void)c; (void)d; abort(); }
void ydkj_wake_all_event_flags(void) { abort(); }
#endif

enum { EA = 0x2000, RESULT = 0x5000, PM = 0x9000 };
static atomic_uint opening, entered, gate;
static uint64_t last_action, next_cost;
static const char* mode;

FILE* test_trace_open(const char* path, const char* flags)
{
    assert(atomic_fetch_add(&opening, 1) == 0);
    Sleep(150);
    return fopen(path, flags);
}

static unsigned busy(unsigned wid)
{
    return __atomic_load_n(vm_base + EA + SPURS_WKL_CURCONT + wid, __ATOMIC_ACQUIRE);
}

static atomic_uint visits[2];
static uint64_t returned[2];

static void policy(spu_context* c)
{
    if (!strcmp(mode, "delay") || !strcmp(mode, "disabled")) {
        unsigned wid = spu_ls_read32(c, 0x1DC);
        assert(wid < 2 && busy(wid));
        returned[wid] = ps3_ft_now();
        atomic_fetch_add(&visits[wid], 1);
        c->pc = SPURS_PM_EXIT_TO_KERNEL_LS;
        spu_indirect_branch(c);
        return;
    }
    atomic_store(&entered, 1);
    while (!atomic_load(&gate)) Sleep(1);
    if (!strcmp(mode, "return") || !strcmp(mode, "next")) {
        /* Window expires inside this run. First job starts beyond it, so
         * either the next dispatch or the worker's end closes its span. */
        while (ps3_ft_now() <= g_ps3_ft.end) Sleep(1);
        test_job_start(c, 17);
        if (!strcmp(mode, "next")) {
            uint64_t begin = ps3_ft_now();
            test_job_start(c, 18);
            next_cost = ps3_ft_now() - begin;
        }
    }
    last_action = ps3_ft_now();
    vm_write32(RESULT, 0x12345678);
    c->pc = SPURS_PM_EXIT_TO_KERNEL_LS;
    spu_indirect_branch(c);
}

static void add(unsigned id)
{
    memset(vm_base + PM + id * 16, 1 + id, 16);
    spu_workload_register_img(spu_workload_fingerprint(vm_base + PM + id * 16, 16),
                              policy, 80 + id, "synthetic return");
    assert(!cellSpursAddWorkload((CellSpurs*)EA, (u32*)0x8000,
           (void*)(uintptr_t)(PM + id * 16), 16, 0, NULL, 1, 1));
    assert(vm_read32(0x8000) == id);
}

static void dispatch(unsigned wid)
{
    unsigned n = atomic_load(&visits[wid]);
    assert(!cellSpursReadyCountStore((CellSpurs*)EA, wid, 1));
    while (atomic_load(&visits[wid]) == n) Sleep(1);
}

static uint64_t wait_idle(unsigned wid)
{
    while (busy(wid)) Sleep(1);
    return (ps3_ft_now() - returned[wid]) / 1000;
}

static void check_delay(int enabled)
{
    assert(!cellSpursInitialize((CellSpurs*)EA, 2, 0, 0, 0));
    add(0);
    add(1);
    for (unsigned i = 1; i <= 4; ++i) {
        dispatch(1);
        if (enabled && !(i % 2)) {
            /* Start a second worker only once the delay has begun. If the
             * first held the scheduler lock, busy(1) would already be zero
             * by the time workload 0 could return. */
            while (__atomic_load_n(&s_return_delay.delays, __ATOMIC_RELAXED) < i / 2) Sleep(1);
            dispatch(0);
            assert(wait_idle(0) < 20000 && busy(1));
            uint64_t us = wait_idle(1);
            assert(us >= 30000);
            printf("delayed return %u: %llu us, other worker completed\n", i, (unsigned long long)us);
        } else {
            assert(wait_idle(1) < 20000);
            dispatch(0);
            assert(wait_idle(0) < 20000);
        }
    }
    assert(!cellSpursFinalize((CellSpurs*)EA));
    /* Starting another scheduler must not reset statistics or log twice. */
    assert(!cellSpursInitialize((CellSpurs*)EA, 1, 0, 0, 0));
    assert(!cellSpursFinalize((CellSpurs*)EA));
}

int main(int argc, char** argv)
{
    assert(argc == 2);
    mode = argv[1];
    vm_base = calloc(1, ppu_vm_size);
    assert(vm_base);
    if (!strcmp(mode, "delay") || !strcmp(mode, "disabled")) {
        check_delay(!strcmp(mode, "delay"));
        return 0;
    }
    int tracing = strcmp(mode, "off") != 0;
    assert(PS3_FT_ON() == tracing);
    if (tracing) {
        const uint64_t t = ps3_ft_now();
        ps3_ft_span(PS3_FT_SPU_BUSY, 1, 2, 3, t, t);
        ps3_ft_usleep(1, 4, t, t + 1);
    } else assert(!g_ps3_ft.buf);
    assert(!cellSpursInitialize((CellSpurs*)EA, 2, 0, 0, 0));
    add(0);
    assert(!cellSpursReadyCountStore((CellSpurs*)EA, 0, 1));
    while (!atomic_load(&entered)) Sleep(1);
    assert(busy(0) && !vm_read32(RESULT));
    atomic_store(&gate, 1);
    while (busy(0)) Sleep(1);
    assert(vm_read32(RESULT) == 0x12345678);
    uint64_t elapsed = ps3_ft_now() - last_action;
    printf("%s return_us=%llu next_us=%llu\n", mode,
           (unsigned long long)(elapsed / 1000), (unsigned long long)(next_cost / 1000));
    if (elapsed >= 20000000 || next_cost >= 20000000) return 2;
    if (!strcmp(mode, "return") || !strcmp(mode, "next")) {
        while (!atomic_load(&opening)) Sleep(1);
        assert(!PS3_FT_ON());
    } else assert(!atomic_load(&opening));
    assert(!cellSpursFinalize((CellSpurs*)EA));
    return 0;  /* exit during the delayed write, or before window expiry */
}
