/*
 * ps3recomp - a cheap clock for sub-millisecond sys_timer_usleep deadlines
 *
 * USLEEP_TSC=1 (opt-in, Windows x64; default off): the sub-millisecond usleep
 * yield loop compares the CPU's time-stamp counter against its deadline
 * instead of calling QueryPerformanceCounter on every pass. That loop is how
 * the guest polls for SPU jobs, and QPC was 1.25% of the MAG 2.12 client's
 * main thread in Domination and 5% in Training, nearly all of it there.
 *
 * The deadline is still set from QPC. Each usleep reads QPC once, bracketed
 * by two TSC reads, and converts the wait into TSC ticks with a ratio taken
 * against an anchor pair recorded at the first such usleep:
 *
 *     tsc_per_ref = (tsc_now - tsc_anchor) / (ref_now - ref_anchor)
 *
 * Both counters run at constant rates, so the ratio only gets more precise
 * with time. A pair is accepted only when its two TSC reads are close
 * (USLEEP_TSC_BRACKET cycles), so a thread preempted between the reads
 * cannot skew it, and the TSC path is used only once the anchor is
 * USLEEP_TSC_MIN_SPAN_S old. Until then, for a pair that fails its bracket,
 * on a CPU without an invariant TSC, or on any other architecture, the loop
 * keeps calling QPC exactly as before. With a 1 s span and a 20,000-cycle
 * bracket, the ratio is within 2e-5 at worst: 0.02 us on a 1,000 us wait,
 * well inside the yield loop's own ~0.1 us granularity.
 *
 * The arithmetic is kept apart from the clocks (usleep_tsc_deadline) so a
 * test can drive it with synthetic readings.
 */
#ifndef PS3RECOMP_USLEEP_TSC_H
#define PS3RECOMP_USLEEP_TSC_H

#include <stdint.h>

#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#include <x86intrin.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Largest TSC gap between the two reads around a reference-clock read. */
#define USLEEP_TSC_BRACKET 20000u
/* The anchor must be this old (seconds) before the TSC path is used. */
#define USLEEP_TSC_MIN_SPAN_S 1

typedef struct {
    int     state;      /* 0 unset, 1 being written, 2 ready */
    int64_t ref;        /* reference clock at the anchor */
    uint64_t tsc;       /* TSC at the anchor (midpoint of its bracket) */
} usleep_tsc_anchor;

/* One reading of both clocks: TSC before and after a reference read. */
typedef struct { uint64_t tsc_before, tsc_after; int64_t ref; } usleep_tsc_pair;

static inline int usleep_tsc_pair_ok(const usleep_tsc_pair* p)
{
    return p->tsc_after >= p->tsc_before && p->tsc_after - p->tsc_before <= USLEEP_TSC_BRACKET;
}

static inline uint64_t usleep_tsc_pair_mid(const usleep_tsc_pair* p)
{
    return p->tsc_before + (p->tsc_after - p->tsc_before) / 2;
}

/* Record the first good pair as the anchor. Returns 1 if this call set it. */
static inline int usleep_tsc_anchor_offer(usleep_tsc_anchor* a, const usleep_tsc_pair* p)
{
    if (!usleep_tsc_pair_ok(p) || __atomic_load_n(&a->state, __ATOMIC_ACQUIRE) != 0) return 0;
    int expected = 0;
    if (!__atomic_compare_exchange_n(&a->state, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return 0;
    a->ref = p->ref;
    a->tsc = usleep_tsc_pair_mid(p);
    __atomic_store_n(&a->state, 2, __ATOMIC_RELEASE);
    return 1;
}

/* The TSC value at which `wait_ref` reference ticks from `p` have passed, or 0
 * when the TSC cannot be used for this wait (no anchor yet, anchor younger than
 * `min_span_ref` reference ticks, a skewed pair, or a counter that went back). */
static inline uint64_t usleep_tsc_deadline(const usleep_tsc_anchor* a, const usleep_tsc_pair* p,
                                           int64_t wait_ref, int64_t min_span_ref)
{
    if (__atomic_load_n(&a->state, __ATOMIC_ACQUIRE) != 2 || !usleep_tsc_pair_ok(p)) return 0;
    const int64_t dref = p->ref - a->ref;
    const uint64_t mid = usleep_tsc_pair_mid(p);
    if (dref < min_span_ref || dref <= 0 || mid <= a->tsc || wait_ref < 0) return 0;
    const double tsc_per_ref = (double)(mid - a->tsc) / (double)dref;
    const double wait_tsc = (double)wait_ref * tsc_per_ref;
    if (!(wait_tsc >= 0.0) || wait_tsc > 1e15) return 0;
    /* Counted from the end of the bracket, as the old loop counted from its QPC read. */
    return p->tsc_after + (uint64_t)wait_tsc;
}

/* ---- the live clocks ------------------------------------------------------ */
#if defined(_M_X64) || defined(__x86_64__)
#define USLEEP_TSC_AVAILABLE 1
static inline uint64_t usleep_tsc_read(void) { return __rdtsc(); }
/* CPUID 0x80000007 EDX bit 8: the TSC runs at a constant rate in every
 * P-, C- and T-state and is synchronised across cores. Hypervisors that do not
 * guarantee that clear the bit, and the switch then stays inert. */
static inline int usleep_tsc_invariant(void)
{
#if defined(_MSC_VER)
    int r[4];
    __cpuid(r, (int)0x80000000);
    if ((unsigned)r[0] < 0x80000007u) return 0;
    __cpuid(r, (int)0x80000007);
    return (r[3] >> 8) & 1;
#else
    unsigned a, b, c, d;
    if (!__get_cpuid(0x80000000u, &a, &b, &c, &d) || a < 0x80000007u) return 0;
    __get_cpuid(0x80000007u, &a, &b, &c, &d);
    return (d >> 8) & 1;
#endif
}
#else
#define USLEEP_TSC_AVAILABLE 0
static inline uint64_t usleep_tsc_read(void) { return 0; }
static inline int usleep_tsc_invariant(void) { return 0; }
#endif

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_USLEEP_TSC_H */
