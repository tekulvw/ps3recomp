/* spurs_latency.h -- SPURS job latency: opt-in statistics and the opt-in
 * switches that act on dispatch, wake and completion latency.
 *
 * Every switch here is off by default; with none set, nothing here records,
 * prints, spins or changes a wait (docs/SPURS_JOB_LATENCY.md).
 *
 *   SPURS_JOB_LATENCY_STATS=<seconds>  a block of [spurs-lat] lines every
 *       <seconds>: where the time goes between a request for SPU work and the
 *       PPU seeing it done (scheduler hops, job staging/run/retire by module,
 *       dependency gates, PPU sub-millisecond poll waits).
 *   SPURS_WORKER_SPIN_US=<n>  an idle SPURS worker keeps looking for requested
 *       work for n microseconds before it sleeps.
 *   SPURS_WORKER_SPIN_PPU=1   ... and keeps looking (up to 4 ms) while a PPU
 *       thread is in a sub-millisecond usleep poll.
 *   SPURS_POLL_WAKE=1  a PPU sub-millisecond usleep returns as soon as an SPU
 *       job retires or a job dependency counter reaches zero.
 *   SPURS_READY_SKIP_SAME=1  the native job manager skips a ready-count store
 *       that would not change the byte.
 *   SPURS_KICK_IF_SLEEPING=1  a request-line write wakes the SPURS coordinator
 *       only while it sleeps (it rescans a pending kick before it sleeps).
 *   SPURS_MODULE_KEEP=1  the native job manager does not stage a shareable
 *       copy (a job module) whose bytes local store already holds.
 *   SPURS_JOB_FAST=1  all three of the above.
 *
 * The packaged players clear inherited PS3RECOMP_*, PS3_*, SPU_*, RSX_* and
 * MAG_* variables, so these use the SPURS_ prefix. */
#ifndef SPURS_LATENCY_H
#define SPURS_LATENCY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Switch state, read once (spurs_lat_init). */
typedef struct {
    int init;               /* 0 not read, 1 read */
    int stats;              /* print period in seconds, 0 = off */
    int spin_us;            /* SPURS_WORKER_SPIN_US */
    int spin_ppu;           /* SPURS_WORKER_SPIN_PPU */
    int poll_wake;          /* SPURS_POLL_WAKE */
    int ready_skip_same;    /* SPURS_READY_SKIP_SAME (or SPURS_JOB_FAST) */
    int kick_if_sleeping;   /* SPURS_KICK_IF_SLEEPING (or SPURS_JOB_FAST) */
    int module_keep;        /* SPURS_MODULE_KEEP (or SPURS_JOB_FAST) */
    int track_ppu;          /* derived: stats || spin_ppu || poll_wake */
} spurs_lat_options;

extern spurs_lat_options g_spurs_lat;
void spurs_lat_init(void);

static inline const spurs_lat_options* spurs_lat_opt(void)
{
    if (!__atomic_load_n(&g_spurs_lat.init, __ATOMIC_ACQUIRE)) spurs_lat_init();
    return &g_spurs_lat;
}
static inline int spurs_lat_stats_on(void) { return spurs_lat_opt()->stats > 0; }

uint64_t spurs_lat_now(void);

/* ---- timings ---------------------------------------------------------------- */
enum {
    SPURS_LAT_KICK_TO_PASS = 0,   /* request-line write -> coordinator pass        */
    SPURS_LAT_DISPATCH_TO_RUN,    /* slot given work -> its worker starts the PM   */
    SPURS_LAT_PM_RUN,             /* one policy-module dispatch, start to return   */
    SPURS_LAT_WORKER_IDLE,        /* PM return -> the same worker's next PM start  */
    SPURS_LAT_SPIN_FOUND,         /* spinning worker: idle start -> work found     */
    SPURS_LAT_JOB_STAGE,          /* job claimed -> job entered                    */
    SPURS_LAT_JOB_RUN,            /* job entered -> job returned                   */
    SPURS_LAT_JOB_RETIRE,         /* job returned -> retire, decrements, wakes done */
    SPURS_LAT_GATE_OPEN,          /* dependency counter reached 0 -> its gate claimed */
    SPURS_LAT_USLEEP_OVER,        /* sub-ms usleep: time slept beyond the request  */
    SPURS_LAT_WAIT_EPISODE,       /* one PPU poll wait (merged usleeps, one site)  */
    SPURS_LAT_WAIT_AFTER_ZERO,    /* last counter zero in a wait -> the wait ends  */
    SPURS_LAT_WAIT_AFTER_RETIRE,  /* last job retire in a wait -> the wait ends    */
    SPURS_LAT_METRICS
};
void spurs_lat_record(int metric, uint64_t ns);

/* ---- scheduler ---------------------------------------------------------------- */
/* A write to a SPURS instance's request line (instance index 0..3). */
void spurs_lat_kick(unsigned inst);
/* The coordinator of `inst` begins a pass at `now`. */
void spurs_lat_pass(unsigned inst, uint64_t now);
void spurs_lat_count_dispatch(int self);
/* Event counters in the window line (statistics on only). */
enum { SPURS_LAT_EV_WAKES = 0, SPURS_LAT_EV_MODULE_KEPT, SPURS_LAT_EV_MODULE_STAGED, SPURS_LAT_EVENTS };
void spurs_lat_count_event(int ev);
/* A sampler the SPURS kernel installs: per instance (up to 4), slots busy,
 * slots, and whether a requested workload waits with a slot idle. */
typedef void (*spurs_lat_sampler_fn)(unsigned busy[4], unsigned slots[4], unsigned req_idle[4]);
void spurs_lat_set_sampler(spurs_lat_sampler_fn fn);

/* ---- jobs (native job manager) --------------------------------------------- */
/* The module table index of the job module loaded from `ea` (`bytes` long), or
 * -1 when the table is full. */
int spurs_lat_module(uint32_t ea, uint32_t bytes);
void spurs_lat_job(int module, uint64_t claimed, uint64_t entered, uint64_t returned, uint64_t retired);
void spurs_lat_counter_zero(uint32_t counter_ea, uint64_t now);
void spurs_lat_gate_claimed(uint32_t counter_ea, uint64_t now);
void spurs_lat_count_ready(int skipped);

/* ---- PPU poll waits ---------------------------------------------------------- */
/* Around one sys_timer_usleep of `usec` by guest thread `tid` from `lr`. */
void spurs_lat_usleep_begin(uint64_t usec);
void spurs_lat_usleep_end(uint32_t tid, uint32_t lr, uint64_t usec, uint64_t t0, uint64_t t1);
/* PPU threads now inside a sub-millisecond usleep (track_ppu only). */
extern volatile int g_spurs_ppu_polling;
/* Bumped at every job retire and counter zero (poll_wake or stats). */
extern volatile uint32_t g_spurs_progress_gen;
static inline void spurs_lat_progress(void)
{
    __atomic_add_fetch(&g_spurs_progress_gen, 1u, __ATOMIC_RELEASE);
}

/* Print the block now if the period has passed (any thread may call). */
void spurs_lat_maybe_print(uint64_t now);
/* Print the block now (also registered at exit while the statistics are on). */
void spurs_lat_print_now(void);

#ifdef __cplusplus
}
#endif
#endif
