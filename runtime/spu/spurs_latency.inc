/* spurs_latency.inc -- included once, by spurs_policy.c (so every program and
 * fixture that links the SPURS policy runner has it). See spurs_latency.h and docs/SPURS_JOB_LATENCY.md.
 *
 * Statistics are cumulative relaxed atomics; each print reports the change
 * since the previous print (a snapshot is kept), so recording threads never
 * wait for the printer and a print never loses a concurrent increment. */
#include "spurs_latency.h"
#include "../platform/win32_compat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

spurs_lat_options g_spurs_lat;
volatile int g_spurs_ppu_polling;
volatile uint32_t g_spurs_progress_gen;

static int sl_env_int(const char* name)
{
    const char* e = getenv(name);
    if (!e || !*e) return 0;
    long v = strtol(e, NULL, 10);
    return v > 0 ? (v > 1000000 ? 1000000 : (int)v) : 0;
}

void spurs_lat_init(void)
{
    if (__atomic_load_n(&g_spurs_lat.init, __ATOMIC_ACQUIRE)) return;
    spurs_lat_options o;
    memset(&o, 0, sizeof o);
    o.stats = sl_env_int("SPURS_JOB_LATENCY_STATS");
    o.spin_us = sl_env_int("SPURS_WORKER_SPIN_US");
    o.spin_ppu = sl_env_int("SPURS_WORKER_SPIN_PPU") ? 1 : 0;
    o.poll_wake = sl_env_int("SPURS_POLL_WAKE") ? 1 : 0;
    const int fast = sl_env_int("SPURS_JOB_FAST") ? 1 : 0;
    o.ready_skip_same = fast || sl_env_int("SPURS_READY_SKIP_SAME") ? 1 : 0;
    o.kick_if_sleeping = fast || sl_env_int("SPURS_KICK_IF_SLEEPING") ? 1 : 0;
    o.module_keep = fast || sl_env_int("SPURS_MODULE_KEEP") ? 1 : 0;
    o.track_ppu = o.stats || o.spin_ppu || o.poll_wake;
    o.init = 1;
    /* Two threads may race here; both compute the same values. */
    static int s_said;
    if (!__atomic_exchange_n(&s_said, 1, __ATOMIC_ACQ_REL) &&
        (o.stats || o.spin_us || o.spin_ppu || o.poll_wake || o.ready_skip_same || o.kick_if_sleeping || o.module_keep))
        fprintf(stderr, "[spurs-lat] SPURS_JOB_LATENCY_STATS=%d SPURS_WORKER_SPIN_US=%d SPURS_WORKER_SPIN_PPU=%d "
                        "SPURS_POLL_WAKE=%d SPURS_READY_SKIP_SAME=%d SPURS_KICK_IF_SLEEPING=%d SPURS_MODULE_KEEP=%d\n",
                o.stats, o.spin_us, o.spin_ppu, o.poll_wake, o.ready_skip_same, o.kick_if_sleeping, o.module_keep);
    g_spurs_lat.stats = o.stats;
    g_spurs_lat.spin_us = o.spin_us;
    g_spurs_lat.spin_ppu = o.spin_ppu;
    g_spurs_lat.poll_wake = o.poll_wake;
    g_spurs_lat.ready_skip_same = o.ready_skip_same;
    g_spurs_lat.kick_if_sleeping = o.kick_if_sleeping;
    g_spurs_lat.module_keep = o.module_keep;
    g_spurs_lat.track_ppu = o.track_ppu;
    static int s_atexit;
    if (o.stats && !__atomic_exchange_n(&s_atexit, 1, __ATOMIC_ACQ_REL)) atexit(spurs_lat_print_now);
    __atomic_store_n(&g_spurs_lat.init, 1, __ATOMIC_RELEASE);
}

uint64_t spurs_lat_now(void)
{
#ifdef _WIN32
    static LARGE_INTEGER s_f;
    LARGE_INTEGER c;
    if (!s_f.QuadPart) QueryPerformanceFrequency(&s_f);
    QueryPerformanceCounter(&c);
    const uint64_t q = (uint64_t)c.QuadPart, f = (uint64_t)s_f.QuadPart;
    return q / f * 1000000000ull + q % f * 1000000000ull / f;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

/* ---- histograms: two buckets per power of two from 64 ns ------------------------ */
enum { sl_LAT_BUCKETS = 64 };
typedef struct {
    uint64_t n, sum, max;
    uint64_t b[sl_LAT_BUCKETS];
} sl_lat_hist;

static unsigned sl_lat_bucket(uint64_t ns)
{
    if (ns < 64) return 0;
    unsigned msb = 63u - (unsigned)__builtin_clzll(ns);
    unsigned idx = (msb - 6u) * 2u + (unsigned)((ns >> (msb - 1u)) & 1u) + 1u;
    return idx < sl_LAT_BUCKETS ? idx : sl_LAT_BUCKETS - 1;
}
/* The upper bound of bucket `i` (what a percentile in it reports). */
static uint64_t sl_lat_bucket_top(unsigned i)
{
    if (i == 0) return 64;
    const unsigned msb = (i - 1u) / 2u + 6u, half = (i - 1u) & 1u;
    const uint64_t lo = (1ull << msb) + (uint64_t)half * (1ull << (msb - 1u));
    return lo + (1ull << (msb - 1u));
}
static void sl_lat_add(sl_lat_hist* h, uint64_t ns)
{
    __atomic_add_fetch(&h->n, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&h->sum, ns, __ATOMIC_RELAXED);
    __atomic_add_fetch(&h->b[sl_lat_bucket(ns)], 1, __ATOMIC_RELAXED);
    uint64_t m = __atomic_load_n(&h->max, __ATOMIC_RELAXED);
    while (ns > m && !__atomic_compare_exchange_n(&h->max, &m, ns, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}
/* d = h - prev, then prev = h. The max is the cumulative one, reset per print. */
static void sl_lat_delta(sl_lat_hist* h, sl_lat_hist* prev, sl_lat_hist* d)
{
    d->n = __atomic_load_n(&h->n, __ATOMIC_RELAXED) - prev->n;
    d->sum = __atomic_load_n(&h->sum, __ATOMIC_RELAXED) - prev->sum;
    d->max = __atomic_exchange_n(&h->max, 0, __ATOMIC_RELAXED);
    prev->n += d->n; prev->sum += d->sum;
    for (unsigned i = 0; i < sl_LAT_BUCKETS; i++) {
        d->b[i] = __atomic_load_n(&h->b[i], __ATOMIC_RELAXED) - prev->b[i];
        prev->b[i] += d->b[i];
    }
}
static uint64_t sl_lat_pct(const sl_lat_hist* d, double p)
{
    if (!d->n) return 0;
    const uint64_t want = (uint64_t)((double)d->n * p + 0.5);
    uint64_t seen = 0;
    for (unsigned i = 0; i < sl_LAT_BUCKETS; i++) {
        seen += d->b[i];
        if (seen >= want && seen) {
            const uint64_t top = sl_lat_bucket_top(i);
            return d->max && top > d->max ? d->max : top;
        }
    }
    return d->max;
}
/* "n= mean= p50= p90= p99= max=" in microseconds. */
static void sl_lat_fmt(char* out, size_t cap, const sl_lat_hist* d)
{
    if (!d->n) { snprintf(out, cap, "n=0"); return; }
    snprintf(out, cap, "n=%llu mean=%.1f p50=%.1f p90=%.1f p99=%.1f max=%.1f total_ms=%.1f",
             (unsigned long long)d->n, (double)d->sum / (double)d->n / 1000.0, sl_lat_pct(d, 0.5) / 1000.0,
             sl_lat_pct(d, 0.9) / 1000.0, sl_lat_pct(d, 0.99) / 1000.0, d->max / 1000.0, d->sum / 1e6);
}

static const char* const sl_s_metric_name[SPURS_LAT_METRICS] = {
    "kick->pass", "dispatch->run", "pm-run", "worker-idle", "spin-found", "job-stage", "job-run",
    "job-retire", "gate-open->claim", "usleep-overshoot", "ppu-wait", "wait-after-zero", "wait-after-retire",
};
static sl_lat_hist sl_s_m[SPURS_LAT_METRICS], sl_s_m_prev[SPURS_LAT_METRICS];

void spurs_lat_record(int metric, uint64_t ns)
{
    if (metric < 0 || metric >= SPURS_LAT_METRICS) return;
    sl_lat_add(&sl_s_m[metric], ns);
}

/* ---- counters ------------------------------------------------------------------ */
enum { sl_C_DISPATCH, sl_C_SELF_DISPATCH, sl_C_READY_STORES, sl_C_READY_SKIPPED, sl_C_KICKS, sl_C_PASSES,
       sl_C_WAKES, sl_C_MODULE_KEPT, sl_C_MODULE_STAGED, sl_C_COUNT };
static uint64_t sl_s_c[sl_C_COUNT], sl_s_c_prev[sl_C_COUNT];
static uint64_t sl_cdelta(int i)
{
    const uint64_t v = __atomic_load_n(&sl_s_c[i], __ATOMIC_RELAXED), d = v - sl_s_c_prev[i];
    sl_s_c_prev[i] = v;
    return d;
}

void spurs_lat_count_dispatch(int self) { __atomic_add_fetch(&sl_s_c[self ? sl_C_SELF_DISPATCH : sl_C_DISPATCH], 1, __ATOMIC_RELAXED); }
void spurs_lat_count_event(int ev)
{
    if (ev >= 0 && ev < SPURS_LAT_EVENTS) __atomic_add_fetch(&sl_s_c[sl_C_WAKES + ev], 1, __ATOMIC_RELAXED);
}
void spurs_lat_count_ready(int skipped) { __atomic_add_fetch(&sl_s_c[skipped ? sl_C_READY_SKIPPED : sl_C_READY_STORES], 1, __ATOMIC_RELAXED); }

static uint64_t sl_s_kick_ns[4];
void spurs_lat_kick(unsigned inst)
{
    if (inst >= 4) return;
    __atomic_add_fetch(&sl_s_c[sl_C_KICKS], 1, __ATOMIC_RELAXED);
    uint64_t z = 0;
    if (!__atomic_load_n(&sl_s_kick_ns[inst], __ATOMIC_RELAXED))
        __atomic_compare_exchange_n(&sl_s_kick_ns[inst], &z, spurs_lat_now(), 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}
void spurs_lat_pass(unsigned inst, uint64_t now)
{
    if (inst >= 4) return;
    __atomic_add_fetch(&sl_s_c[sl_C_PASSES], 1, __ATOMIC_RELAXED);
    const uint64_t k = __atomic_exchange_n(&sl_s_kick_ns[inst], 0, __ATOMIC_RELAXED);
    if (k && now >= k) spurs_lat_record(SPURS_LAT_KICK_TO_PASS, now - k);
}

static spurs_lat_sampler_fn sl_s_sampler;
void spurs_lat_set_sampler(spurs_lat_sampler_fn fn) { __atomic_store_n(&sl_s_sampler, fn, __ATOMIC_RELEASE); }

/* ---- job modules ------------------------------------------------------------- */
enum { sl_LAT_MODULES = 64 };
typedef struct {
    uint32_t ea, bytes;
    uint64_t jobs, stage, run, retire, run_ppu_waiting;
    sl_lat_hist run_h;
} sl_lat_module;
static sl_lat_module sl_s_mod[sl_LAT_MODULES];
static struct { uint64_t jobs, stage, run, retire, run_ppu_waiting; } sl_s_mod_prev[sl_LAT_MODULES];
static sl_lat_hist sl_s_mod_run_prev[sl_LAT_MODULES];
static uint32_t sl_s_mod_n;
static SRWLOCK sl_s_mod_lock = SRWLOCK_INIT;
static volatile int sl_s_last_retire_mod = -1;
static volatile uint64_t sl_s_last_retire_ns, sl_s_last_zero_ns;

int spurs_lat_module(uint32_t ea, uint32_t bytes)
{
    const uint32_t n = __atomic_load_n(&sl_s_mod_n, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; i++)
        if (sl_s_mod[i].ea == ea) return (int)i;
    AcquireSRWLockExclusive(&sl_s_mod_lock);
    uint32_t i = 0;
    for (; i < sl_s_mod_n; i++)
        if (sl_s_mod[i].ea == ea) break;
    if (i == sl_s_mod_n) {
        if (sl_s_mod_n == sl_LAT_MODULES) { ReleaseSRWLockExclusive(&sl_s_mod_lock); return -1; }
        sl_s_mod[i].ea = ea;
        sl_s_mod[i].bytes = bytes;
        __atomic_store_n(&sl_s_mod_n, sl_s_mod_n + 1, __ATOMIC_RELEASE);
    }
    ReleaseSRWLockExclusive(&sl_s_mod_lock);
    return (int)i;
}

void spurs_lat_job(int module, uint64_t claimed, uint64_t entered, uint64_t returned, uint64_t retired)
{
    const uint64_t stage = entered - claimed, run = returned - entered, retire = retired - returned;
    spurs_lat_record(SPURS_LAT_JOB_STAGE, stage);
    spurs_lat_record(SPURS_LAT_JOB_RUN, run);
    spurs_lat_record(SPURS_LAT_JOB_RETIRE, retire);
    __atomic_store_n(&sl_s_last_retire_ns, retired, __ATOMIC_RELAXED);
    __atomic_store_n(&sl_s_last_retire_mod, module, __ATOMIC_RELAXED);
    if (module < 0 || module >= sl_LAT_MODULES) return;
    sl_lat_module* m = &sl_s_mod[module];
    __atomic_add_fetch(&m->jobs, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&m->stage, stage, __ATOMIC_RELAXED);
    __atomic_add_fetch(&m->run, run, __ATOMIC_RELAXED);
    __atomic_add_fetch(&m->retire, retire, __ATOMIC_RELAXED);
    if (__atomic_load_n(&g_spurs_ppu_polling, __ATOMIC_RELAXED) > 0)
        __atomic_add_fetch(&m->run_ppu_waiting, run, __ATOMIC_RELAXED);
    sl_lat_add(&m->run_h, run);
}

/* Counters that reached zero, by EA, until their gate is claimed. */
enum { sl_LAT_ZEROS = 256 };
static struct { uint32_t ea; uint64_t ns; } sl_s_zero[sl_LAT_ZEROS];
static unsigned sl_zero_slot(uint32_t ea) { return (ea * 2654435761u) >> 24; }

void spurs_lat_counter_zero(uint32_t counter_ea, uint64_t now)
{
    __atomic_store_n(&sl_s_last_zero_ns, now, __ATOMIC_RELAXED);
    const unsigned i = sl_zero_slot(counter_ea) & (sl_LAT_ZEROS - 1);
    /* Racy pairs only misattribute one sample. */
    __atomic_store_n(&sl_s_zero[i].ns, now, __ATOMIC_RELAXED);
    __atomic_store_n(&sl_s_zero[i].ea, counter_ea, __ATOMIC_RELAXED);
}
void spurs_lat_gate_claimed(uint32_t counter_ea, uint64_t now)
{
    const unsigned i = sl_zero_slot(counter_ea) & (sl_LAT_ZEROS - 1);
    if (__atomic_load_n(&sl_s_zero[i].ea, __ATOMIC_RELAXED) != counter_ea) return;
    const uint64_t z = __atomic_exchange_n(&sl_s_zero[i].ns, 0, __ATOMIC_RELAXED);
    if (z && now >= z) spurs_lat_record(SPURS_LAT_GATE_OPEN, now - z);
}

/* ---- PPU poll waits --------------------------------------------------------------- */
enum { sl_LAT_SITES = 16, sl_LAT_TIDS = 128 };
typedef struct {
    uint32_t lr, tid;
    uint64_t episodes, wait_ns, calls, usec_sum, max_ns;
    uint64_t samples, busy[4], slots[4], req_idle[4];
    uint64_t after_mod[sl_LAT_MODULES];   /* episodes ended after a job of this module retired last */
} sl_lat_site;
static sl_lat_site sl_s_site[sl_LAT_SITES];
static sl_lat_site sl_s_site_prev[sl_LAT_SITES];
static uint32_t sl_s_site_n;
static SRWLOCK sl_s_site_lock = SRWLOCK_INIT;
/* the open episode of each PPU thread (only that thread touches its entry) */
static struct { uint32_t lr, calls; uint64_t t0, t1, usec; int site; } sl_s_ep[sl_LAT_TIDS];

static int sl_site_of(uint32_t lr, uint32_t tid)
{
    const uint32_t n = __atomic_load_n(&sl_s_site_n, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; i++)
        if (sl_s_site[i].lr == lr && sl_s_site[i].tid == tid) return (int)i;
    AcquireSRWLockExclusive(&sl_s_site_lock);
    uint32_t i = 0;
    for (; i < sl_s_site_n; i++)
        if (sl_s_site[i].lr == lr && sl_s_site[i].tid == tid) break;
    if (i == sl_s_site_n) {
        if (sl_s_site_n == sl_LAT_SITES) { ReleaseSRWLockExclusive(&sl_s_site_lock); return -1; }
        sl_s_site[i].lr = lr; sl_s_site[i].tid = tid;
        __atomic_store_n(&sl_s_site_n, sl_s_site_n + 1, __ATOMIC_RELEASE);
    }
    ReleaseSRWLockExclusive(&sl_s_site_lock);
    return (int)i;
}

static void sl_episode_close(unsigned slot)
{
    const uint64_t t0 = sl_s_ep[slot].t0, t1 = sl_s_ep[slot].t1;
    const uint64_t d = t1 - t0;
    spurs_lat_record(SPURS_LAT_WAIT_EPISODE, d);
    const uint64_t z = __atomic_load_n(&sl_s_last_zero_ns, __ATOMIC_RELAXED);
    if (z >= t0 && z <= t1) spurs_lat_record(SPURS_LAT_WAIT_AFTER_ZERO, t1 - z);
    const uint64_t r = __atomic_load_n(&sl_s_last_retire_ns, __ATOMIC_RELAXED);
    if (r >= t0 && r <= t1) spurs_lat_record(SPURS_LAT_WAIT_AFTER_RETIRE, t1 - r);
    const int s = sl_s_ep[slot].site;
    if (s < 0) return;
    sl_lat_site* st = &sl_s_site[s];
    __atomic_add_fetch(&st->episodes, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&st->wait_ns, d, __ATOMIC_RELAXED);
    uint64_t m = __atomic_load_n(&st->max_ns, __ATOMIC_RELAXED);
    while (d > m && !__atomic_compare_exchange_n(&st->max_ns, &m, d, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    const int mod = __atomic_load_n(&sl_s_last_retire_mod, __ATOMIC_RELAXED);
    if (r >= t0 && r <= t1 && mod >= 0 && mod < sl_LAT_MODULES)
        __atomic_add_fetch(&st->after_mod[mod], 1, __ATOMIC_RELAXED);
}

void spurs_lat_usleep_begin(uint64_t usec)
{
    (void)usec;
    __atomic_add_fetch(&g_spurs_ppu_polling, 1, __ATOMIC_RELAXED);
}

void spurs_lat_usleep_end(uint32_t tid, uint32_t lr, uint64_t usec, uint64_t t0, uint64_t t1)
{
    __atomic_sub_fetch(&g_spurs_ppu_polling, 1, __ATOMIC_RELAXED);
    if (!g_spurs_lat.stats) return;
    if (t1 - t0 > usec * 1000u) spurs_lat_record(SPURS_LAT_USLEEP_OVER, t1 - t0 - usec * 1000u);
    const unsigned slot = tid % sl_LAT_TIDS;
    /* one wait: consecutive polls of one thread from one site with only the
     * guest's own check between them */
    const uint64_t gap = 50000u + 2u * usec * 1000u;
    if (sl_s_ep[slot].calls && (sl_s_ep[slot].lr != lr || t0 - sl_s_ep[slot].t1 > gap)) {
        sl_episode_close(slot);
        sl_s_ep[slot].calls = 0;
    }
    if (!sl_s_ep[slot].calls) {
        sl_s_ep[slot].lr = lr;
        sl_s_ep[slot].t0 = t0;
        sl_s_ep[slot].site = sl_site_of(lr, tid);
    }
    sl_s_ep[slot].t1 = t1;
    sl_s_ep[slot].calls++;
    const int s = sl_s_ep[slot].site;
    if (s >= 0) {
        sl_lat_site* st = &sl_s_site[s];
        __atomic_add_fetch(&st->calls, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&st->usec_sum, usec, __ATOMIC_RELAXED);
        spurs_lat_sampler_fn fn = __atomic_load_n(&sl_s_sampler, __ATOMIC_ACQUIRE);
        if (fn) {
            unsigned busy[4] = { 0 }, slots[4] = { 0 }, req[4] = { 0 };
            fn(busy, slots, req);
            __atomic_add_fetch(&st->samples, 1, __ATOMIC_RELAXED);
            for (unsigned i = 0; i < 4; i++) {
                if (busy[i]) __atomic_add_fetch(&st->busy[i], busy[i], __ATOMIC_RELAXED);
                if (slots[i]) __atomic_add_fetch(&st->slots[i], slots[i], __ATOMIC_RELAXED);
                if (req[i]) __atomic_add_fetch(&st->req_idle[i], 1, __ATOMIC_RELAXED);
            }
        }
    }
    spurs_lat_maybe_print(t1);
}

/* ---- the print ---------------------------------------------------------------- */
static uint64_t sl_s_next_print, sl_s_last_print;
static SRWLOCK sl_s_print_lock = SRWLOCK_INIT;

static uint64_t sl_site_d(uint64_t* now_v, uint64_t* prev)
{
    const uint64_t v = __atomic_load_n(now_v, __ATOMIC_RELAXED), d = v - *prev;
    *prev = v;
    return d;
}

typedef struct { int i; uint64_t ep, wait, calls, usec, max, samples, busy[4], slots[4], req[4]; int top[3]; uint64_t topn[3]; } sl_site_row;
typedef struct { int i; uint64_t jobs, stage, run, retire, wrun; sl_lat_hist h; } sl_module_row;

static void sl_print_block(uint64_t now)
{
    const double window = sl_s_last_print ? (double)(now - sl_s_last_print) / 1e9 : (double)g_spurs_lat.stats;
    sl_s_last_print = now;
    char buf[256];
    fprintf(stderr, "[spurs-lat] window=%.2fs kicks=%llu passes=%llu dispatches=%llu self_dispatches=%llu "
                    "ready_stores=%llu ready_skipped=%llu wakes=%llu module_kept=%llu module_staged=%llu\n",
            window, (unsigned long long)sl_cdelta(sl_C_KICKS), (unsigned long long)sl_cdelta(sl_C_PASSES),
            (unsigned long long)sl_cdelta(sl_C_DISPATCH), (unsigned long long)sl_cdelta(sl_C_SELF_DISPATCH),
            (unsigned long long)sl_cdelta(sl_C_READY_STORES), (unsigned long long)sl_cdelta(sl_C_READY_SKIPPED),
            (unsigned long long)sl_cdelta(sl_C_WAKES), (unsigned long long)sl_cdelta(sl_C_MODULE_KEPT),
            (unsigned long long)sl_cdelta(sl_C_MODULE_STAGED));
    for (int i = 0; i < SPURS_LAT_METRICS; i++) {
        sl_lat_hist d;
        sl_lat_delta(&sl_s_m[i], &sl_s_m_prev[i], &d);
        sl_lat_fmt(buf, sizeof buf, &d);
        fprintf(stderr, "[spurs-lat]   %-18s us %s\n", sl_s_metric_name[i], buf);
    }
    /* PPU wait sites, by wait time */
    const uint32_t ns = __atomic_load_n(&sl_s_site_n, __ATOMIC_ACQUIRE);
    static sl_site_row row[sl_LAT_SITES];   /* under sl_s_print_lock */
    unsigned rows = 0;
    for (uint32_t i = 0; i < ns; i++) {
        sl_lat_site* s = &sl_s_site[i];
        sl_lat_site* p = &sl_s_site_prev[i];
        row[rows].i = (int)i;
        row[rows].ep = sl_site_d(&s->episodes, &p->episodes);
        row[rows].wait = sl_site_d(&s->wait_ns, &p->wait_ns);
        row[rows].calls = sl_site_d(&s->calls, &p->calls);
        row[rows].usec = sl_site_d(&s->usec_sum, &p->usec_sum);
        row[rows].max = __atomic_exchange_n(&s->max_ns, 0, __ATOMIC_RELAXED);
        row[rows].samples = sl_site_d(&s->samples, &p->samples);
        for (unsigned k = 0; k < 4; k++) {
            row[rows].busy[k] = sl_site_d(&s->busy[k], &p->busy[k]);
            row[rows].slots[k] = sl_site_d(&s->slots[k], &p->slots[k]);
            row[rows].req[k] = sl_site_d(&s->req_idle[k], &p->req_idle[k]);
        }
        for (unsigned k = 0; k < 3; k++) { row[rows].top[k] = -1; row[rows].topn[k] = 0; }
        for (unsigned m = 0; m < sl_LAT_MODULES; m++) {
            uint64_t c = sl_site_d(&s->after_mod[m], &p->after_mod[m]);
            for (unsigned k = 0; k < 3; k++)
                if (c > row[rows].topn[k]) {
                    for (unsigned j = 2; j > k; j--) { row[rows].top[j] = row[rows].top[j - 1]; row[rows].topn[j] = row[rows].topn[j - 1]; }
                    row[rows].top[k] = (int)m; row[rows].topn[k] = c;
                    break;
                }
        }
        if (row[rows].calls) rows++;
    }
    for (unsigned a = 0; a < rows; a++)
        for (unsigned b = a + 1; b < rows; b++)
            if (row[b].wait > row[a].wait) { sl_site_row t = row[a]; row[a] = row[b]; row[b] = t; }
    for (unsigned r = 0; r < rows && r < 8; r++) {
        const sl_lat_site* s = &sl_s_site[row[r].i];
        int o = snprintf(buf, sizeof buf, "after:");
        for (unsigned k = 0; k < 3 && row[r].top[k] >= 0 && o > 0 && (size_t)o < sizeof buf; k++)
            o += snprintf(buf + o, sizeof buf - (size_t)o, " 0x%08X(%llu)", sl_s_mod[row[r].top[k]].ea,
                          (unsigned long long)row[r].topn[k]);
        fprintf(stderr, "[spurs-lat]   ppu-site tid=%u lr=0x%08X waits=%llu wait_ms=%.1f (%.1f%%) mean_us=%.1f max_us=%.1f "
                        "polls=%llu poll_usec=%.1f",
                s->tid, s->lr, (unsigned long long)row[r].ep, row[r].wait / 1e6,
                window > 0 ? row[r].wait / 1e7 / window : 0.0, row[r].ep ? row[r].wait / 1e3 / (double)row[r].ep : 0.0,
                row[r].max / 1e3, (unsigned long long)row[r].calls,
                row[r].calls ? (double)row[r].usec / (double)row[r].calls : 0.0);
        for (unsigned k = 0; k < 4; k++)
            if (row[r].slots[k] && row[r].samples)
                fprintf(stderr, " inst%u_busy=%.2f/%.0f inst%u_req_idle=%.1f%%", k,
                        (double)row[r].busy[k] / (double)row[r].samples,
                        (double)row[r].slots[k] / (double)row[r].samples, k,
                        100.0 * (double)row[r].req[k] / (double)row[r].samples);
        fprintf(stderr, " %s\n", buf);
    }
    /* job modules, by run time */
    const uint32_t nm = __atomic_load_n(&sl_s_mod_n, __ATOMIC_ACQUIRE);
    static sl_module_row mr[sl_LAT_MODULES];
    unsigned mrows = 0;
    for (uint32_t i = 0; i < nm; i++) {
        sl_lat_module* m = &sl_s_mod[i];
        mr[mrows].i = (int)i;
        mr[mrows].jobs = sl_site_d(&m->jobs, &sl_s_mod_prev[i].jobs);
        mr[mrows].stage = sl_site_d(&m->stage, &sl_s_mod_prev[i].stage);
        mr[mrows].run = sl_site_d(&m->run, &sl_s_mod_prev[i].run);
        mr[mrows].retire = sl_site_d(&m->retire, &sl_s_mod_prev[i].retire);
        mr[mrows].wrun = sl_site_d(&m->run_ppu_waiting, &sl_s_mod_prev[i].run_ppu_waiting);
        sl_lat_delta(&m->run_h, &sl_s_mod_run_prev[i], &mr[mrows].h);
        if (mr[mrows].jobs) mrows++;
    }
    for (unsigned a = 0; a < mrows; a++)
        for (unsigned b = a + 1; b < mrows; b++)
            if (mr[b].run > mr[a].run) { sl_module_row t = mr[a]; mr[a] = mr[b]; mr[b] = t; }
    for (unsigned r = 0; r < mrows && r < 24; r++) {
        const sl_lat_module* m = &sl_s_mod[mr[r].i];
        const double j = (double)mr[r].jobs;
        fprintf(stderr, "[spurs-lat]   module 0x%08X bytes=%u jobs=%llu (%.0f/s) run_ms=%.1f run_us mean=%.1f p50=%.1f p99=%.1f "
                        "max=%.1f stage_us=%.2f retire_us=%.2f run_ms_while_ppu_polls=%.1f\n",
                m->ea, m->bytes, (unsigned long long)mr[r].jobs, window > 0 ? j / window : 0.0, mr[r].run / 1e6,
                mr[r].run / 1e3 / j, sl_lat_pct(&mr[r].h, 0.5) / 1e3, sl_lat_pct(&mr[r].h, 0.99) / 1e3, mr[r].h.max / 1e3,
                mr[r].stage / 1e3 / j, mr[r].retire / 1e3 / j, mr[r].wrun / 1e6);
    }
    fflush(stderr);
}

void spurs_lat_maybe_print(uint64_t now)
{
    const int period = g_spurs_lat.stats;
    if (period <= 0) return;
    uint64_t next = __atomic_load_n(&sl_s_next_print, __ATOMIC_RELAXED);
    if (!next) {
        __atomic_compare_exchange_n(&sl_s_next_print, &next, now + (uint64_t)period * 1000000000ull, 0,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        if (!sl_s_last_print) sl_s_last_print = now;
        return;
    }
    if (now < next) return;
    if (!__atomic_compare_exchange_n(&sl_s_next_print, &next, now + (uint64_t)period * 1000000000ull, 0,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    AcquireSRWLockExclusive(&sl_s_print_lock);
    sl_print_block(now);
    ReleaseSRWLockExclusive(&sl_s_print_lock);
}

void spurs_lat_print_now(void)
{
    if (g_spurs_lat.stats <= 0) return;
    AcquireSRWLockExclusive(&sl_s_print_lock);
    sl_print_block(spurs_lat_now());
    ReleaseSRWLockExclusive(&sl_s_print_lock);
}
