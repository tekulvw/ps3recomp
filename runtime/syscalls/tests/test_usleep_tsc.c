/* USLEEP_TSC (runtime/syscalls/usleep_tsc.h): the TSC deadline arithmetic on
 * synthetic clock readings, then, on an x86-64 host with an invariant TSC, a
 * live check that a TSC deadline ends a wait when the reference clock says it
 * should. Synthetic; no game content.
 *
 * Build: cc -O2 -I runtime/syscalls runtime/syscalls/tests/test_usleep_tsc.c
 *        clang-cl /O2 /I runtime\syscalls runtime\syscalls\tests\test_usleep_tsc.c
 * `test_usleep_tsc bench` also prints the cost of one reading of each clock. */
#ifdef _WIN32
#include <windows.h>
#else
#define _POSIX_C_SOURCE 200809L
#include <time.h>
#endif
#include "usleep_tsc.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); s_fail++; } } while (0)

static usleep_tsc_pair pair(uint64_t before, int64_t ref, uint64_t after)
{
    usleep_tsc_pair p; p.tsc_before = before; p.ref = ref; p.tsc_after = after; return p;
}

/* A 10 MHz reference (QPC's usual rate) and a 3.7 GHz TSC: 370 TSC per tick. */
static void synthetic(void)
{
    const int64_t ref_hz = 10000000;
    usleep_tsc_anchor a; memset(&a, 0, sizeof a);
    usleep_tsc_pair p = pair(1000, 50, 1200);

    CHECK(usleep_tsc_deadline(&a, &p, 5000, ref_hz) == 0);          /* no anchor */

    /* A pair whose TSC reads are far apart (preempted between them) is no anchor. */
    usleep_tsc_pair skew = pair(5000000000ull, 1000, 5000000000ull + USLEEP_TSC_BRACKET + 1);
    CHECK(!usleep_tsc_anchor_offer(&a, &skew) && a.state == 0);
    usleep_tsc_pair back = pair(5000000100ull, 1000, 5000000000ull);
    CHECK(!usleep_tsc_anchor_offer(&a, &back) && a.state == 0);

    usleep_tsc_pair good = pair(5000000000ull, 1000, 5000000400ull);
    CHECK(usleep_tsc_anchor_offer(&a, &good) && a.state == 2);
    CHECK(a.ref == 1000 && a.tsc == 5000000200ull);
    usleep_tsc_pair later = pair(6000000000ull, 9000, 6000000100ull);
    CHECK(!usleep_tsc_anchor_offer(&a, &later) && a.tsc == 5000000200ull);   /* set once */

    /* Younger than the minimum span: keep the reference clock. */
    const int64_t half_s = ref_hz / 2;
    usleep_tsc_pair young = pair(5000000200ull + 370ull * half_s - 50, 1000 + half_s, 5000000200ull + 370ull * half_s + 50);
    CHECK(usleep_tsc_deadline(&a, &young, 5000, ref_hz) == 0);

    /* Two seconds on: a 500 us wait (5000 ticks) is 1,850,000 TSC from the end of the pair. */
    const int64_t two_s = 2 * ref_hz;
    const uint64_t mid = 5000000200ull + 370ull * (uint64_t)two_s;
    usleep_tsc_pair now = pair(mid - 40, 1000 + two_s, mid + 40);
    const uint64_t d = usleep_tsc_deadline(&a, &now, 5000, ref_hz);
    CHECK(d != 0);
    const double want = (double)(mid + 40) + 5000.0 * 370.0;
    CHECK(fabs((double)d - want) <= 2.0);
    CHECK(usleep_tsc_deadline(&a, &now, 0, ref_hz) == mid + 40);      /* zero wait: now */

    /* The anchor bracket's own skew bounds the ratio error: 200 TSC over 2 s of
     * 370 TSC per tick, i.e. under 3e-7 -- 0.0003 us on a 1,000 us wait. */
    const uint64_t d1ms = usleep_tsc_deadline(&a, &now, 10000, ref_hz);
    CHECK(fabs((double)(d1ms - (mid + 40)) - 3700000.0) <= 3700000.0 * 3e-7 + 1.0);

    /* A current pair that fails its bracket, or a TSC behind the anchor, keeps QPC. */
    usleep_tsc_pair skew_now = pair(mid - 30000, 1000 + two_s, mid + 30000);
    CHECK(usleep_tsc_deadline(&a, &skew_now, 5000, ref_hz) == 0);
    usleep_tsc_pair behind = pair(100, 1000 + two_s, 200);
    CHECK(usleep_tsc_deadline(&a, &behind, 5000, ref_hz) == 0);
    usleep_tsc_pair ref_back = pair(mid - 40, 500, mid + 40);
    CHECK(usleep_tsc_deadline(&a, &ref_back, 5000, ref_hz) == 0);
    CHECK(usleep_tsc_deadline(&a, &now, -1, ref_hz) == 0);
}

static int64_t ref_now(void)
{
#ifdef _WIN32
    LARGE_INTEGER c; QueryPerformanceCounter(&c); return c.QuadPart;
#else
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000ll + t.tv_nsec;
#endif
}
static int64_t ref_hz(void)
{
#ifdef _WIN32
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart;
#else
    return 1000000000ll;
#endif
}
static usleep_tsc_pair read_pair(void)
{
    usleep_tsc_pair p;
    p.tsc_before = usleep_tsc_read(); p.ref = ref_now(); p.tsc_after = usleep_tsc_read();
    return p;
}

/* Live: anchor, let 0.3 s pass, then wait 200/500/900 us on the TSC alone and
 * measure each wait on the reference clock. The best of a few tries must land
 * within 5 us (the check is about the conversion, not the scheduler). */
static void live(void)
{
    if (!USLEEP_TSC_AVAILABLE || !usleep_tsc_invariant()) { printf("live check skipped: no invariant TSC\n"); return; }
    const int64_t hz = ref_hz();
    usleep_tsc_anchor a; memset(&a, 0, sizeof a);
    for (int i = 0; i < 100 && a.state != 2; i++) { usleep_tsc_pair p = read_pair(); usleep_tsc_anchor_offer(&a, &p); }
    if (a.state != 2) { printf("live check skipped: no clean anchor pair\n"); return; }
    const int64_t until = ref_now() + hz * 3 / 10;
    while (ref_now() < until) { }
    static const int waits_us[] = { 200, 500, 900 };
    for (unsigned w = 0; w < 3; w++) {
        double best = 1e9;
        for (int t = 0; t < 8; t++) {
            usleep_tsc_pair p = read_pair();
            const int64_t wait_ref = (int64_t)waits_us[w] * hz / 1000000;
            const uint64_t dl = usleep_tsc_deadline(&a, &p, wait_ref, hz / 5);
            if (!dl) continue;
            while (usleep_tsc_read() < dl) { }
            const double got_us = (double)(ref_now() - p.ref) * 1e6 / (double)hz;
            const double err = fabs(got_us - waits_us[w]);
            if (err < best) best = err;
        }
        printf("live: %d us wait on the TSC measured %.3f us off on the reference clock\n", waits_us[w], best);
        CHECK(best < 5.0);
    }
}

static void bench(void)
{
    enum { N = 2000000 };
    volatile uint64_t sink = 0;
    int64_t t0 = ref_now();
    for (int i = 0; i < N; i++) sink += (uint64_t)ref_now();
    int64_t t1 = ref_now();
    for (int i = 0; i < N; i++) sink += usleep_tsc_read();
    int64_t t2 = ref_now();
    const double ns = 1e9 / (double)ref_hz();
    printf("one reading: reference clock (%s) %.1f ns, TSC %.1f ns%s\n",
#ifdef _WIN32
           "QueryPerformanceCounter",
#else
           "clock_gettime",
#endif
           (double)(t1 - t0) * ns / N, (double)(t2 - t1) * ns / N,
           USLEEP_TSC_AVAILABLE ? "" : " (no TSC on this architecture)");
    (void)sink;
}

int main(int argc, char** argv)
{
    if (argc > 1 && !strcmp(argv[1], "bench")) { bench(); return 0; }
    synthetic();
    live();
    if (s_fail) { printf("FAIL: %d checks\n", s_fail); return 1; }
    printf("PASS: USLEEP_TSC deadline arithmetic%s\n", USLEEP_TSC_AVAILABLE ? " and live TSC waits" : "");
    return 0;
}
