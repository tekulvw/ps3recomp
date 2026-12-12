/*
 * Micro-benchmark: per-call cost of three runtime paths a PPU thread takes on
 * nearly every guest operation. Synthetic; no game content or runs.
 *
 *  read_copy   ps3_spu_ppu_read_copy of 4 bytes from a line SPUs have
 *              reserved (every out-of-line PPU load of such a line), under
 *              per-line version counters (PS3RECOMP_COH_VERSIONS=1), taking
 *              the line and with PS3RECOMP_PPU_READ_SNAPSHOT=1.
 *  call_span   audio_chronology_call_begin + _call_end with the chronology off
 *              (every selected PPU dispatch), and wait_begin + wait_end (every
 *              guest sys_timer_usleep).
 *  resolve     prx_resolve_export for a rotating set of NIDs against several
 *              loaded libraries (every HLE import call).
 *
 * Build (from the repository root; any C17 compiler):
 *   cc -std=gnu17 -O2 -pthread -I include -I runtime/spu -I runtime/prx \
 *      -o /tmp/bench_runtime_hot_paths tests/bench_runtime_hot_paths.c \
 *      runtime/spu/spu_coherency.c runtime/prx/prx_loader.c runtime/platform/win32_compat.c
 * Windows (a Developer prompt; the runtime's own toolchain):
 *   clang-cl /O2 /std:c17 /I include /I runtime\spu /I runtime\prx tests\bench_runtime_hot_paths.c ^
 *      runtime\spu\spu_coherency.c runtime\prx\prx_loader.c
 * Run:
 *   bench_runtime_hot_paths [million-iterations=20]
 * Prints ns per call. Compare two checkouts by building this file against each.
 */
#include "spu_coherency.h"
#include "spu_ppu_read.h"
#include "prx_loader.h"
#include "../runtime/diagnostics/audio_chronology_impl.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Runtime pieces the linked units refer to. */
void spu_ch_wake(spu_context* ctx) { (void)ctx; }
static uint8_t s_guest[1u << 20];
uint8_t* vm_base = s_guest;
uint32_t ppu_vm_size = sizeof(s_guest);

static double now_s(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
#endif
}

static volatile uint32_t s_sink;

static void bench_read_copy_mode(uint64_t n, int snapshot)
{
    const uint32_t line = 0x00080000u;
    spu_coh_versions_install(1);
    spu_coh_reserve(NULL, line);              /* marks the line */
    if (!ps3_spu_ppu_read_marked(line + 20, 4)) { fprintf(stderr, "line not marked\n"); exit(1); }
    ps3_spu_ppu_read_snapshot_force(snapshot);
    errno = EDOM;
    uint32_t v = 0, acc = 0;
    const double t0 = now_s();
    for (uint64_t i = 0; i < n; i++) {
        (void)ps3_spu_ppu_read_copy(line + 20, vm_base + line + 20, &v, 4);
        acc += v;
    }
    const double t1 = now_s();
    s_sink = acc;
    if (errno != EDOM) { fprintf(stderr, "errno changed\n"); exit(1); }
    ps3_spu_ppu_read_snapshot_force(0);
    printf("read_copy  %7.2f ns/call  (marked line, versions on, %s)\n", (t1 - t0) * 1e9 / (double)n,
           snapshot ? "lock-free snapshot" : "takes the line");
}

static void bench_read_copy(uint64_t n)
{
    bench_read_copy_mode(n, 0);
    bench_read_copy_mode(n, 1);
}

static void bench_call_span(uint64_t n)
{
    ppu_context ctx;
    memset(&ctx, 0, sizeof ctx);
    errno = EDOM;
    double t0 = now_s();
    for (uint64_t i = 0; i < n; i++) {
        audio_chronology_call_token t;
        audio_chronology_call_begin(&t, &ctx, 0x12000u, 0);
        if (t.serial) audio_chronology_call_end(&t, 0);
    }
    double t1 = now_s();
    printf("call_span  %7.2f ns/pair (chronology off)\n", (t1 - t0) * 1e9 / (double)n);
    t0 = now_s();
    for (uint64_t i = 0; i < n; i++) {
        audio_chronology_wait_token w;
        audio_chronology_wait_begin(&w, 5);
        audio_chronology_wait_end(&w, 0, 0);
    }
    t1 = now_s();
    if (errno != EDOM) { fprintf(stderr, "errno changed\n"); exit(1); }
    printf("wait_note  %7.2f ns/pair (chronology off)\n", (t1 - t0) * 1e9 / (double)n);
}

static void bench_resolve(uint64_t n)
{
    enum { LIBS = 6, PER = 400, HOT = 32 };
    static prx_loaded_export e[PER];
    for (uint32_t l = 0; l < LIBS; l++) {
        for (uint32_t i = 0; i < PER; i++)
            e[i] = (prx_loaded_export){0x10000000u + l * 0x10000u + i * 7u, 0x1000u + 8u * i, PRX_EXPORT_FUNCTION};
        char name[16];
        snprintf(name, sizeof name, "lib%u", (unsigned)l);
        if (prx_register_loaded_library(100 + l, name, e, PER, sizeof(s_guest)) != PRX_REG_OK) exit(1);
    }
    uint32_t nids[HOT];
    for (uint32_t i = 0; i < HOT; i++) nids[i] = 0x10000000u + (i % LIBS) * 0x10000u + (i * 13u % PER) * 7u;
    uint32_t acc = 0;
    const double t0 = now_s();
    for (uint64_t i = 0; i < n; i++) acc += prx_resolve_export(nids[i & (HOT - 1)]);
    const double t1 = now_s();
    s_sink = acc;
    printf("resolve    %7.2f ns/call (%d libraries x %d exports, %d hot NIDs)\n",
           (t1 - t0) * 1e9 / (double)n, LIBS, PER, HOT);
}

int main(int argc, char** argv)
{
    const uint64_t n = (uint64_t)(argc > 1 ? atof(argv[1]) : 20.0) * 1000000ull;
    bench_read_copy(n);
    bench_call_span(n);
    bench_resolve(n);
    return 0;
}
