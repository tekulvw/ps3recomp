/*
 * ps3recomp - cellSpurs HLE implementation
 *
 * Provides the SPURS management API so games can call SPU task/workload
 * functions without crashing.  Full SPU execution requires recompiling
 * SPU programs; this layer provides the scheduling and management APIs.
 *
 * Tasks and workloads are tracked.  If a game provides PPU fallback
 * callbacks, those can be invoked through the task submission path.
 */

#include "cellSpurs.h"
#include "../../runtime/diagnostics/audio_chronology.h"
#include "../../runtime/platform/win32_compat.h"
#include "../../runtime/ps3_log.h"
#include "spu_workload.h"   /* SPU image -> lifted-entry dispatch (runtime/spu) */
#include "spurs_workload_flag.h"
#include "spurs_native_pm.h"     /* PS3RECOMP_SPURS_NATIVE_PM: native policy modules (off) */
#include "spu_coh_section.h"   /* host line read-modify-writes */
#include "spurs_taskset.h"  /* REAL BE CellSpursTaskset layout builders (fork Option-B) */
#include "../../runtime/ppu/ppu_memory.h"   /* vm_base (guest mem) */
#include "../../runtime/memory/vm_watch_hooks.h"   /* pin pages the flag guard protects */
#include "ps3emu/ps3_ftrace.h"   /* PS3_FTRACE policy-module run spans */
#include "ps3emu/ps3_tprof.h"    /* PS3_TPROF: in-process samples of the SPU workers */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>   /* getenv -- an implicit decl returns int, truncating the pointer */
#include <string.h>
#include <stdint.h>
#include "ps3emu/log_first.h"
#include "spurs_pm_darwin_qos.h"
#include "spurs_latency.h"   /* SPURS_JOB_LATENCY_STATS, SPURS_WORKER_SPIN_* (off) */

/* Bridge the real (BE) taskset EA + selected taskId from CreateTask to the image-22
 * SPU dispatch (spu_workload.c), so spurs_pm_build_context can build the leaf's
 * SpursTasksetContext from the real taskset. Set right before dispatch_async (the PPU
 * create path is sequential here). Gated by YDKJ_REAL_TASKSET in the dispatch. */
uint32_t g_ydkj_real_taskset_ea = 0;
uint32_t g_ydkj_real_taskid     = 0;
uint32_t g_ydkj_real_spurs_ea   = 0;   /* real CellSpurs instance EA (for the taskset-policy handoff) */

/* Generic HLE adapter passes GUEST addresses; translate pointer args. CellSpurs
 * is treated opaquely by the game (passed back as a handle), so translating the
 * pointer is enough here. */
#define GUEST_PTR(p, T) ((T)((p) ? (void*)(vm_base + (uint32_t)(uintptr_t)(p)) : (void*)0))

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif

/* ---------------------------------------------------------------------------
 * Internal workload tracking
 * -----------------------------------------------------------------------*/

typedef struct {
    int         in_use;
    int         is_taskset;   /* tasks dispatch separately; no policy-module thread */
    const void* pm;            /* policy-module image EA (guest) */
    u32         sizePm;
    u64         data;          /* workload data (e.g. joblist EA) */
    u32         spurs_ea;      /* owning CellSpurs instance EA */
    u8          priority[CELL_SPURS_MAX_SPU];
    u32         minContention;
    u32         maxContention;
    u32         readyCount;
    int         started;       /* its SPU program has been dispatched        */
    u32         name_ea;       /* taskset workload name, guest string EA */
    int         join_releases; /* legacy taskset: a successful Join frees the slot */
} SpursWorkload;

typedef struct {
    int         in_use;
    u32         id;
    int         active;
    int         completed;
    s32         exitCode;
    void*       entryPoint;
    u64         argA;
} SpursTask;

/* Global workload table (per-SPURS instance in a real system, simplified) */
static SpursWorkload s_workloads[CELL_SPURS_MAX_WORKLOAD];
static SpursTask     s_tasks[CELL_SPURS_MAX_TASK];
static u32           s_next_task_id = 0;

/* ---------------------------------------------------------------------------
 * Event flag sync side table
 *
 * The CellSpursEventFlag itself is 128 bytes of GAME-owned guest memory in
 * the REAL big-endian kernel layout (see EF_* offsets below) — the SPU side
 * (lifted task-library code) reads/writes it with DMA + atomics, so the PPU
 * HLE must operate on the same guest bytes, never a host struct. This side
 * table (keyed by guest EA) only adds the host mutex + condvar used to block
 * and wake PPU waiters.
 * -----------------------------------------------------------------------*/
#define MAX_EVENT_FLAGS 64

typedef struct {
    uint32_t            ea;      /* guest EA of the 128-byte flag */
#ifdef _WIN32
    CRITICAL_SECTION    cs;
    CONDITION_VARIABLE  cv;
#else
    pthread_mutex_t     mtx;
    pthread_cond_t      cond;
#endif
    int                 initialized;
} EventFlagSync;

static EventFlagSync s_ef_sync[MAX_EVENT_FLAGS];

/* PPU threads inside cellSpursEventFlagWait. The SPU sets a flag with
 * GETLLAR/PUTLLC on the guest struct, which never touched the waiter's
 * condition variable, so every wait ran out its 2 ms poll: FMOD's mixer waits
 * on its SPU task once or twice per 5.3 ms audio block, fell behind, and
 * GH3's songs played ~60% silence (heard as static). */
static volatile long s_ef_ppu_waiters;
static void ef_line_committed(uint32_t line)
{
    if (!s_ef_ppu_waiters) return;
    for (int i = 0; i < MAX_EVENT_FLAGS; i++) {
        EventFlagSync* s = &s_ef_sync[i];
        if (!s->initialized || (s->ea & ~127u) != line) continue;
        /* Take the waiter's lock so the wake cannot fall between its check of
         * the flag and its sleep. Caller holds no lock-line lock. */
#ifdef _WIN32
        EnterCriticalSection(&s->cs); WakeAllConditionVariable(&s->cv); LeaveCriticalSection(&s->cs);
#else
        pthread_mutex_lock(&s->mtx); pthread_cond_broadcast(&s->cond); pthread_mutex_unlock(&s->mtx);
#endif
    }
}

static EventFlagSync* ef_sync_find(uint32_t ea)
{
    for (int i = 0; i < MAX_EVENT_FLAGS; i++) {
        if (s_ef_sync[i].initialized && s_ef_sync[i].ea == ea)
            return &s_ef_sync[i];
    }
    return NULL;
}

static void spurs_commit_hook(uint32_t line);
static void spurs_line_committed(uint32_t line);
static EventFlagSync* ef_sync_alloc(uint32_t ea)
{
    for (int i = 0; i < MAX_EVENT_FLAGS; i++) {
        if (!s_ef_sync[i].initialized) {
            s_ef_sync[i].ea = ea;
            { extern void (*g_spu_line_commit_hook)(uint32_t);
              g_spu_line_commit_hook = spurs_commit_hook;
      extern void (*g_host_line_write_hook)(uint32_t);
      g_host_line_write_hook = spurs_line_committed; }
#ifdef _WIN32
            InitializeCriticalSection(&s_ef_sync[i].cs);
            InitializeConditionVariable(&s_ef_sync[i].cv);
#else
            pthread_mutex_init(&s_ef_sync[i].mtx, NULL);
            pthread_cond_init(&s_ef_sync[i].cond, NULL);
#endif
            s_ef_sync[i].initialized = 1;
            return &s_ef_sync[i];
        }
    }
    return NULL;
}

/* Lenient lookup: a flag touched before we saw its Initialize (alternate init
 * paths, e.g. taskset2) still gets a sync slot instead of an error. */
static EventFlagSync* ef_sync_get(uint32_t ea)
{
    EventFlagSync* s = ef_sync_find(ea);
    if (!s) {
        s = ef_sync_alloc(ea);
        if (s)
            fprintf(stderr, "[cellSpurs] event flag 0x%08X used before Initialize "
                            "-- sync slot auto-allocated\n", ea);
    }
    return s;
}

static void ef_sync_free(EventFlagSync* sync)
{
    if (!sync) return;
#ifdef _WIN32
    DeleteCriticalSection(&sync->cs);
    /* CONDITION_VARIABLE has no destroy on Windows */
#else
    pthread_mutex_destroy(&sync->mtx);
    pthread_cond_destroy(&sync->cond);
#endif
    sync->ea = 0;
    sync->initialized = 0;
}

static inline void ef_lock(EventFlagSync* s)
{
#ifdef _WIN32
    EnterCriticalSection(&s->cs);
#else
    pthread_mutex_lock(&s->mtx);
#endif
}

static inline void ef_unlock(EventFlagSync* s)
{
#ifdef _WIN32
    LeaveCriticalSection(&s->cs);
#else
    pthread_mutex_unlock(&s->mtx);
#endif
}

/* Returns 1 if signaled, 0 if it timed out after `ms`. */
static inline int ef_wait_timed(EventFlagSync* s, unsigned ms)
{
#ifdef _WIN32
    return SleepConditionVariableCS(&s->cv, &s->cs, ms) ? 1 : 0;
#else
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000; ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(&s->cond, &s->mtx, &ts) == 0 ? 1 : 0;
#endif
}

static inline void ef_broadcast(EventFlagSync* s)
{
#ifdef _WIN32
    WakeAllConditionVariable(&s->cv);
#else
    pthread_cond_broadcast(&s->cond);
#endif
}

/* ---------------------------------------------------------------------------
 * REAL CellSpursEventFlag guest layout (128 bytes, big-endian; RPCS3
 * cellSpurs.h is the reference). The SPU task library manipulates this exact
 * layout with GETLLAR/PUTLLC, so every PPU-side access goes through vm_*.
 * -----------------------------------------------------------------------*/
#define EF_EVENTS            0x00u  /* be u16: the event bits */
#define EF_SPU_PENDING_RECV  0x02u  /* be u16: slot bits with met conditions */
#define EF_PPU_WAIT_MASK     0x04u  /* be u16: blocked PPU thread's mask */
#define EF_PPU_WAIT_SLOTMODE 0x06u  /* u8: hi4 = wait slot, lo4 = wait mode */
#define EF_PPU_PENDING_RECV  0x07u  /* u8: 1 when the PPU waiter's cond met */
#define EF_SPU_USED_SLOTS    0x08u  /* be u16: wait slots in use (bit 0x8000>>s) */
#define EF_SPU_WAIT_MODE     0x0Au  /* be u16: per-slot mode (1 = AND) */
#define EF_SPU_PORT          0x0Cu  /* u8 */
#define EF_IS_IWL            0x0Du  /* u8: addr is a wkl instead of taskset */
#define EF_DIRECTION         0x0Eu  /* u8: CELL_SPURS_EVENT_FLAG_* direction */
#define EF_CLEAR_MODE        0x0Fu  /* u8: 0 = AUTO, 1 = MANUAL */
#define EF_SPU_WAIT_MASK_ARR 0x10u  /* be u16 [16]: per-slot wait masks */
#define EF_PENDING_RECV_EVT  0x30u  /* be u16 [16]: events handed to waiters */
#define EF_WAITING_TASK_ID   0x50u  /* u8 [16]: waiting task ids */
#define EF_WAITING_WKL_ID    0x60u  /* u8 [16]: waiting workload ids */
#define EF_ADDR              0x70u  /* be u64: taskset EA (isIwl=0) */
#define EF_EVENT_PORT_ID     0x78u  /* be u32 */
#define EF_EVENT_QUEUE_ID    0x7Cu  /* be u32 */
#define EF_GUEST_SIZE        0x80u

/* Layer-2 hook: wake an SPU task that registered a wait slot and slept via
 * the taskset syscall. Implemented in runtime/spu (task park/wake); the
 * event-flag core only reports WHO must wake. */
extern void spu_taskset_signal_task(uint32_t taskset_ea, uint32_t taskId);

/* Core Set protocol on the guest struct (sync lock held). Mirrors the real
 * kernel/RPCS3 semantics: satisfy registered SPU-task wait slots (slot s uses
 * bit 0x8000>>s in the used/pending/mode words), hand each its received
 * events, auto-clear consumed bits, then signal the tasks. PPU waiters are
 * poll-based here (ef_wait_timed ticks re-check EF_EVENTS), so no PPU
 * wait-slot registration is needed — and deliberately NOT written, so the
 * SPU-side lifted Set code takes its "no PPU waiter" path and simply ORs
 * bits that our poll then observes. */
/* The flag struct is ONE 128-byte line the SPU task library updates with
 * GETLLAR/PUTLLC. A PPU read-modify-write of it must hold the lock-line lock
 * for its whole span, or a PUTLLC landing between the read and the write is
 * silently undone: an SPU wait registered there is lost, nothing ever signals
 * the task, and its PPU partner blocks for good (GH3: FMOD's mixer deadlocked
 * at boot in 1 run of ~4). Raw accesses inside: vm_write16 would take the
 * same (non-recursive) lock. The end notifies reserving SPUs, under the lock
 * as spu_coh_notify_write expects. */
extern void spu_lockline_lock(void);
extern void spu_lockline_unlock(void);
extern int  spu_coh_is_reserved(uint32_t);
extern void spu_coh_notify_write(uint32_t);
/* Read-modify-writes below mark their lines first (PS3RECOMP_PPU_STORE_SHARD_IDLE). */
extern void spu_coh_host_rmw_mark(uint32_t, uint32_t);
static inline u16 ef_r16(uint32_t a) { const uint8_t* p = vm_base + a; return (u16)((p[0] << 8) | p[1]); }
static inline void ef_w16(uint32_t a, u16 v) { uint8_t* p = vm_base + a; p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void ef_line_end(uint32_t ea)
{
    if (spu_coh_is_reserved(ea & ~127u)) spu_coh_notify_write(ea & ~127u);
    spu_coh_write_end();
}

static void spurs_ef_set_locked(uint32_t ea, u16 bits)
{
    spu_coh_write_begin(ea, 0x80);
    spu_coh_host_rmw_mark(ea, 0x80);
    u16 events        = ef_r16(ea + EF_EVENTS);
    u16 used          = (u16)(ef_r16(ea + EF_SPU_USED_SLOTS) &
                              ~ef_r16(ea + EF_SPU_PENDING_RECV));
    u16 waitmode      = ef_r16(ea + EF_SPU_WAIT_MODE);
    u16 eventsToClear = 0;
    u16 pendingRecv   = 0;

    for (int s = 0; s < CELL_SPURS_EVENT_FLAG_MAX_WAIT_SLOTS; s++) {
        u16 bit = (u16)(0x8000u >> s);
        if (!(used & bit)) continue;
        u16 mask = ef_r16(ea + EF_SPU_WAIT_MASK_ARR + 2u * s);
        u16 rel  = (u16)((events | bits) & mask);
        int mode_and = (waitmode & bit) != 0;
        if ((mask & ~rel) == 0 || (!mode_and && rel != 0)) {
            eventsToClear |= rel;
            pendingRecv   |= bit;
            ef_w16(ea + EF_PENDING_RECV_EVT + 2u * s, rel);
        }
    }

    events = (u16)(events | bits);
    if (pendingRecv) {
        ef_w16(ea + EF_SPU_PENDING_RECV,
               (u16)(ef_r16(ea + EF_SPU_PENDING_RECV) | pendingRecv));
        if (vm_read8(ea + EF_CLEAR_MODE) == CELL_SPURS_EVENT_FLAG_CLEAR_AUTO)
            events = (u16)(events & ~eventsToClear);
    }
    ef_w16(ea + EF_EVENTS, events);
    ef_line_end(ea);   /* before signalling: signal_task takes its own locks */

    for (int s = 0; s < CELL_SPURS_EVENT_FLAG_MAX_WAIT_SLOTS; s++) {
        if (pendingRecv & (0x8000u >> s)) {
            uint32_t taskset_ea = (uint32_t)vm_read64(ea + EF_ADDR);
            u32 taskId = vm_read8(ea + EF_WAITING_TASK_ID + s);
            if (ps3_log_verbose())
                fprintf(stderr, "[cellSpurs] EventFlagSet 0x%08X satisfies SPU task "
                        "slot %d (taskset=0x%08X task=%u)\n", ea, s, taskset_ea, taskId);
            spu_taskset_signal_task(taskset_ea, taskId);
        }
    }

    /* SPURS_EF_WAKE_PARKED: a task that parked in WAIT_SIGNAL WITHOUT registering
     * a wait slot in this flag is unreachable by the loop above, which only
     * signals slots present in `used`. YDKJ CRI tasks do exactly that, so a
     * PPU->SPU Set (direction 2) delivered nothing and they slept forever. Same
     * failure class canersaka documented for SPURS queues in Yakuza Dead Souls:
     * the HLE woke only its host condvar, which lifted SPU tasks never wait on.
     * Signalling a task that was not waiting on THIS flag is safe -- signals are
     * latched in guest state and every wait loop re-checks its own predicate. */
    /* Record the bits this Set owes the task waiting on (flag - 0x80),
     * unconditionally. Gating this on EF_DIRECTION made delivery depend on
     * Initialize having already run, and the CRI flags are Set before that --
     * so the post silently never happened. An unclaimed post is harmless: it is
     * only ever consumed by a task that names this exact object in its wait. */
    if (ea > 0x80u) {
        uint32_t obj = ea - 0x80u;
        /* Write NOW *and* record for consume time. The two orderings are both
         * real and neither alone is enough: if the task has not read yet the
         * immediate write is what it sees, and if it is parked (or took the
         * latched-wake path and never parked at all) the WAIT_SIGNAL handler
         * replays it just before returning. Writing the same bits twice is
         * idempotent, so covering both costs nothing and removes the race that
         * made this fire in only 1 of 4 runs. */
        { static int s_od = -1;
          if (s_od < 0) s_od = getenv("SPURS_EF_OBJ_DELIVER") ? 1 : 0;
          if (s_od) {
              vm_write16(obj + EF_EVENTS, bits);
              for (uint32_t s = 0; s < 16; s++)
                  vm_write16(obj + EF_PENDING_RECV_EVT + 2u * s, bits);
          } }
        { extern void spu_ef_bits_post(uint32_t, uint16_t);
          spu_ef_bits_post(obj, bits); }
    }
    if (!pendingRecv) {
        static int s_wp = -1;
        if (s_wp < 0) s_wp = getenv("SPURS_EF_WAKE_PARKED") ? 1 : 0;

        if (s_wp && vm_read8(ea + EF_DIRECTION) == 2) {
            uint32_t taskset_ea = (uint32_t)vm_read64(ea + EF_ADDR);
            /* The task waiting for THIS flag parked on object (flag - 0x80):
             * YDKJ CRI obj 0x006B4500/4780/4A00 <-> flag 0x006B4580/4800/4A80.
             * Fall back to any parked task of the taskset if none matches. */
            extern int spu_taskset_signal_parked_obj(uint32_t, uint32_t);

            int woke = spu_taskset_signal_parked_obj(taskset_ea, ea - 0x80u);
            if (!woke) woke = spu_taskset_signal_parked_obj(taskset_ea, 0);
            if (!woke) {   /* nobody parked yet -- do not lose the wakeup */
                extern void spu_taskset_latch_wake(uint32_t);
                spu_taskset_latch_wake(taskset_ea);
            }
            static int _n = 0;
            if (woke && PS3_LOG_FIRST(_n, 12))
                fprintf(stderr, "[cellSpurs] EventFlagSet 0x%08X woke %d parked "
                                "task(s) on taskset 0x%08X (no wait slot)\n",
                        ea, woke, taskset_ea);
        }
    }
}

/* SPU-side entry (Layer 2): a task's flag Set arriving via the taskset
 * syscall or a runtime bridge. Same protocol, takes the lock itself. */
void spurs_ef_set_from_spu(uint32_t flag_ea, uint16_t bits)
{
    EventFlagSync* sync = ef_sync_get(flag_ea);
    if (!sync) return;
    ef_lock(sync);
    spurs_ef_set_locked(flag_ea, (u16)bits);
    ef_broadcast(sync);
    ef_unlock(sync);
}

/* =========================================================================
 * SPURS core
 *
 * The CellSpurs instance (0x1000 bytes of GAME-owned guest memory) is real
 * shared state: the game's engine pokes it with INLINED atomics (readyCount
 * stores, signal bits) and the policy modules DMA it from the SPU side. So
 * it must hold the REAL big-endian kernel layout — never a host struct.
 * Verified offsets (RPCS3 cellSpurs.h contract):
 *   +0x00 wklReadyCount1[16] (u8/wid)   +0x80 wklState1[16] (u8: 2=runnable)
 *   +0x10 wklIdleSpuCount[16]           +0x90 wklStatus1[16]
 *   +0x20 wklCurrentContention[16]      +0xA0 wklEvent1[16]
 *   +0x40 wklMinContention[16]          +0xB0 wklEnabled (be u32, bit 31-wid)
 *   +0x50 wklMaxContention[16]          +0xBD sysSrvMsgUpdateWorkload (u8)
 *   +0x60 wklFlag (16-byte object)     +0xB00 wklInfo1[16] (32B each:
 *   +0x6C wklFlag.flag (be u32)                addr u64, arg u64, size u32,
 *   +0x70 wklSignal1 (be u16)                  uniqueId u8, prio[8] @+0x18)
 *   +0x76 nSpus (u8), +0x77 wklFlagReceiver (u8)
 * Our own bookkeeping lives in a host side-table keyed by instance EA.
 * A host "kernel" thread per instance polls readyCount/signal and runs the
 * workload's policy module (spurs_policy.c) — the virtual SPU.
 * =====================================================================*/
enum {
    SPURS_WKL_READY1   = 0x00,
    SPURS_WKL_IDLE2    = 0x10,
    SPURS_WKL_CURCONT  = 0x20,
    SPURS_WKL_MINCONT  = 0x40,
    SPURS_WKL_MAXCONT  = 0x50,
    SPURS_WKL_FLAG     = 0x60,
    SPURS_WKL_FLAG_VALUE = 0x6C,
    SPURS_WKL_FLAG_RECEIVER = 0x77,
    SPURS_WKL_SIGNAL1  = 0x70,
    SPURS_NSPUS        = 0x76,
    SPURS_WKL_STATE1   = 0x80,
    SPURS_WKL_ENABLED  = 0xB0,
    SPURS_SYSSRV_MSG   = 0xBD,
    SPURS_WKL_INFO1    = 0xB00,
    SPURS_WKL_INFO_SZ  = 0x20,
    /* CELL_SPURS_SIZE = 4096 (SDK cell/spurs/types.h). The 8192-byte variant
     * is CellSpurs2 (cellSpursInitialize*2* NIDs) which LBP does not use —
     * clearing 0x2000 here overran the game's 4KB heap block and corrupted
     * the allocator (abort in the job pump's first object destruction). */
    SPURS_INST_SIZE    = 0x1000,
};

#define MAX_SPURS_INST 4
struct SpursInst;
struct SpursPmSlot {
    struct SpursInst* instance;
    u32 spu_num, wid, ea, pm_size;
    spu_lifted_entry_fn fn;
    const struct spurs_native_pm* native;   /* NULL: the lifted policy module */
    int image_id, busy;
    const uint8_t* pm;
    u64 data;
    HANDLE thread;
    /* This worker's own wake: dispatch wakes only the slot it filled. On the
     * instance's shared condition variable every dispatch, PM return and
     * line commit woke every idle worker and the coordinator, and they all
     * queued for the instance lock in front of the one with work. */
    CONDITION_VARIABLE wake;
    /* SPURS_JOB_LATENCY_STATS: when the slot was given work, and when its
     * worker last went idle (0 = not recorded). */
    uint64_t lat_dispatch_ns, lat_idle_ns;
    /* SPURS_WORKER_SPIN_*: the worker is looking for work instead of sleeping */
    int spinning;
};
static struct SpursInst {
    u32 ea, nspus;
    char prefix[16];
    int kernel_live, stopping, starting;
    int kick;   /* an SPU committed the request line since the coordinator's last pass */
    int coord_sleeping;   /* SPURS_KICK_IF_SLEEPING: the coordinator is (about to be) in its wait */
    SRWLOCK lock;
    CONDITION_VARIABLE wake;
    HANDLE coordinator;
    struct SpursPmSlot slots[6];
    u8 active[16], idle[16];
    u32 cursor, pass_no;
    /* Coherence watch on the request line while the scheduler runs
     * (spurs_request_line_written). */
    spu_coh_watch request_watch;
    int request_watched;
    /* PS3RECOMP_SPURS_MODULE_POLL_PREEMPT: the workload one running module
     * was told to switch to, and when (spurs_module_poll). */
    u32 preempt_wid;
    uint64_t preempt_ns;
} s_inst[MAX_SPURS_INST];
#define SPURS_NO_PREEMPT 0xFFu
static SRWLOCK s_inst_directory_lock = SRWLOCK_INIT;

/* An SPU kicks a workload the way a PPU does, with an atomic on the instance's
 * first line -- wklReadyCount1, wklFlag and wklSignal1 all live in it. The PUTLLC
 * wakes nobody, so the coordinator only saw the request on its next timed pass,
 * up to a millisecond later, with the SPUs idle meanwhile. Wake it on every
 * committed write to that line; one that raised nothing only costs a pass. The
 * kick flag covers a commit that lands while the coordinator is mid-pass. Called
 * with no lock-line lock held. */
static int s_diag_on;
static void spurs_diag_line_commit(struct SpursInst* si, u32 ea);
/* SPURS_KICK_IF_SLEEPING=1 (or SPURS_JOB_FAST=1; off by default): a request
 * only wakes the coordinator while it sleeps. The kick is published first and
 * the coordinator rescans a pending kick after it says it sleeps, so a request
 * is never left for the timed pass. Without it every request-line write (two
 * or three per job from the native job manager) broadcasts the coordinator's
 * condition variable, a system call even while it is mid-pass. */
static void spurs_coordinator_kick(struct SpursInst* si)
{
    __atomic_store_n(&si->kick, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&si->coord_sleeping, __ATOMIC_SEQ_CST)) return;
    if (g_spurs_lat.stats) spurs_lat_count_event(SPURS_LAT_EV_WAKES);
    WakeAllConditionVariable(&si->wake);
}
static void spurs_line_committed(uint32_t line)
{
    for (int i = 0; i < MAX_SPURS_INST; i++) {
        struct SpursInst* si = &s_inst[i];
        const u32 ea = __atomic_load_n(&si->ea, __ATOMIC_ACQUIRE);
        if (s_diag_on > 0 && ea && __atomic_load_n(&si->kernel_live, __ATOMIC_ACQUIRE) &&
            ((ea & ~127u) == line || ((ea + 0x80u) & ~127u) == line || ((ea + 0xD6Cu) & ~127u) == line))
            spurs_diag_line_commit(si, ea);
        if (!ea || (ea & ~127u) != line || !__atomic_load_n(&si->kernel_live, __ATOMIC_ACQUIRE)) continue;
        if (g_spurs_lat.stats) spurs_lat_kick((unsigned)i);
        if (g_spurs_lat.kick_if_sleeping) { spurs_coordinator_kick(si); continue; }
        __atomic_store_n(&si->kick, 1, __ATOMIC_RELEASE);
        if (g_spurs_lat.stats) spurs_lat_count_event(SPURS_LAT_EV_WAKES);
        WakeAllConditionVariable(&si->wake);
    }
}
/* A PPU raises a ready count, signal or flag with a plain store or a
 * store-conditional on the request line, and neither woke the coordinator: the
 * request waited for its next timed pass, about a millisecond (1-2 ms on
 * Windows), with every SPU idle. The scheduler therefore keeps a coherence
 * watch on the line while it runs (spurs_scheduler_start), so every real write
 * to it -- PPU store or CAS, MFC put, SPU atomic, host store through the
 * coherent paths, under the default scheme and PS3RECOMP_COH_VERSIONS alike --
 * calls this. It only sets the kick and wakes the coordinator, which re-reads
 * the guest bytes as on any pass: a wake hint, no guest state. Called under
 * the lock-line lock. The scheduler's own bookkeeping writes (the consumed
 * request, the current contention) are skipped, so a dispatch does not
 * schedule a second, empty pass. PS3RECOMP_SPURS_STORE_WAKE=0 leaves the line
 * unwatched. */
static SPU_THREAD_LOCAL int t_spurs_scheduler_write;
static void spurs_request_line_written(void* opaque)
{
    struct SpursInst* si = (struct SpursInst*)opaque;
    if (t_spurs_scheduler_write) return;
    if (g_spurs_lat.stats) spurs_lat_kick((unsigned)(si - s_inst));
    if (g_spurs_lat.kick_if_sleeping) { spurs_coordinator_kick(si); return; }
    /* A pending kick has its wake already: the coordinator either sleeps
     * with that wake on its way or checks the kick before it sleeps again. */
    if (!__atomic_exchange_n(&si->kick, 1, __ATOMIC_ACQ_REL)) {
        if (g_spurs_lat.stats) spurs_lat_count_event(SPURS_LAT_EV_WAKES);
        WakeAllConditionVariable(&si->wake);
    }
}
static void spurs_commit_hook(uint32_t line)
{
    ef_line_committed(line);
    spurs_line_committed(line);
}
static SRWLOCK s_workload_registry_lock = SRWLOCK_INIT;

static s32 spurs_remove_workload_locked(struct SpursInst*, CellSpurs*, u32, int);
static s32 spurs_scheduler_start(struct SpursInst* si);
static s32 spurs_scheduler_stop(struct SpursInst* si, u32 ea);
static void spurs_scheduler_retire(u32 ea);
static void spurs_scheduler_forget(u32 wid);

static struct SpursInst* spurs_inst_find(u32 ea)
{
    for (int i = 0; i < MAX_SPURS_INST; i++)
        if (__atomic_load_n(&s_inst[i].ea, __ATOMIC_ACQUIRE) == ea) return &s_inst[i];
    return NULL;
}

/* Lock a live instance before changing admission. The global table retains
 * its existing ID convention; its allocation lock prevents cross-instance reuse. */
static s32 spurs_api_lock(u32 ea, struct SpursInst** out)
{
    struct SpursInst* si = spurs_inst_find(ea);
    if (!si) return CELL_SPURS_CORE_ERROR_STAT;
    AcquireSRWLockExclusive(&si->lock);
    if (si->ea != ea || !si->kernel_live || si->stopping || si->starting) {
        ReleaseSRWLockExclusive(&si->lock);
        return CELL_SPURS_CORE_ERROR_BUSY;
    }
    AcquireSRWLockExclusive(&s_workload_registry_lock);
    *out = si;
    return CELL_OK;
}
static void spurs_api_unlock(struct SpursInst* si)
{
    ReleaseSRWLockExclusive(&s_workload_registry_lock);
    WakeAllConditionVariable(&si->wake);
    ReleaseSRWLockExclusive(&si->lock);
}

/* A taskset's workload id field once its slot is gone (Join, Destroy2): no slot has it. */
#define SPURS_TASKSET_WID_RELEASED 32u

/* Registry lock held. Running out of the 16 workload slots stays an error, but
 * a title may not check it (MAG did not), so say what holds every slot. */
static void spurs_report_full_table(const char* what, u32 ea)
{
    static int s_n = 0;
    if (s_n >= 16) return;
    s_n++;
    fprintf(stderr, "[cellSpurs] %s ea=0x%08X: no free workload slot (all %u in use); returning NOMEM. Slots:",
            what, ea, (unsigned)CELL_SPURS_MAX_WORKLOAD);
    for (u32 i = 0; i < CELL_SPURS_MAX_WORKLOAD; i++)
        fprintf(stderr, " %u=%s0x%08X", i, s_workloads[i].is_taskset ? "taskset:" : "",
                (u32)s_workloads[i].data);
    fprintf(stderr, "\n");
    fflush(stderr);
}

static DWORD WINAPI spurs_kernel_thread(LPVOID p);

static s32 spurs_initialize_common(u32 spurs_ea, u32 nspus, const char* prefix)
{
    if (!nspus || nspus > 6) return CELL_SPURS_CORE_ERROR_INVAL;
    AcquireSRWLockExclusive(&s_inst_directory_lock);
    struct SpursInst* si = spurs_inst_find(spurs_ea);
    if (!si) {
        for (int i = 0; i < MAX_SPURS_INST; i++)
            if (!__atomic_load_n(&s_inst[i].ea, __ATOMIC_ACQUIRE)) { si = &s_inst[i]; break; }
    }
    if (!si) { ReleaseSRWLockExclusive(&s_inst_directory_lock); return CELL_SPURS_CORE_ERROR_NOMEM; }

    AcquireSRWLockExclusive(&si->lock);
    if (si->kernel_live || si->stopping || si->starting) {
        ReleaseSRWLockExclusive(&si->lock);
        ReleaseSRWLockExclusive(&s_inst_directory_lock);
        return CELL_SPURS_CORE_ERROR_BUSY;
    }
    si->starting = 1;
    si->kernel_live = 1; /* reserve this lifecycle before publishing guest memory */
    __atomic_store_n(&si->ea, spurs_ea, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&si->lock);
    ReleaseSRWLockExclusive(&s_inst_directory_lock);
    si->nspus = (nspus > 0 && nspus <= CELL_SPURS_MAX_SPU) ? nspus : 1;
    memset(si->prefix, 0, sizeof(si->prefix));
    if (prefix) memcpy(si->prefix, prefix, 15);

    /* Real BE instance: zero it, then the few live fields. (The global
     * workload table is NOT wiped here — the title may init several SPURS
     * instances before adding workloads to any of them.) */
    memset(vm_base + spurs_ea, 0, SPURS_INST_SIZE);
    *(vm_base + spurs_ea + SPURS_NSPUS) = (u8)si->nspus;
    /* CellSpursWorkloadFlag has 12 reserved bytes followed by a BE32 flag.
     * The receiver is a separate byte, not part of the flag object. */
    vm_write32(spurs_ea + SPURS_WKL_FLAG_VALUE, 0xFFFFFFFFu);
    vm_write8(spurs_ea + SPURS_WKL_FLAG_RECEIVER, 0xFF);

    s32 start_rc = spurs_scheduler_start(si);
    AcquireSRWLockExclusive(&si->lock);
    si->starting = 0;
    if (start_rc) __atomic_store_n(&si->ea, 0, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&si->lock);
    if (start_rc) return start_rc;
    printf("[cellSpurs] Initialize \"%s\" ea=0x%08X nSpus=%u (real BE instance + kernel poll)\n",
           si->prefix, spurs_ea, si->nspus);
    return CELL_OK;
}

/* Runtime backing limit: zero denotes the full 32-bit guest address space. */
extern uint32_t ppu_vm_size;

/* NID: 0xC765B995. This returns the existing guest object; it neither creates
 * a host flag nor resets state. RPCS3's cellSpursGetWorkloadFlag contract checks
 * null arguments and 128-byte instance alignment, not output alignment or the
 * HLE instance registry. See rpcs3/Emu/Cell/Modules/cellSpurs.{cpp,h}. */
s32 cellSpursGetWorkloadFlag(CellSpurs* spurs, CellSpursWorkloadFlag** flag)
{
    const uint64_t spurs_ea = (uintptr_t)spurs;
    const uint64_t out_ea = (uintptr_t)flag;
    const uint64_t limit = ppu_vm_size ? ppu_vm_size : UINT64_C(0x100000000);
    if (!spurs_ea || !out_ea)
        return CELL_SPURS_POLICY_MODULE_ERROR_NULL_POINTER;
    if (spurs_ea & 127)
        return CELL_SPURS_POLICY_MODULE_ERROR_ALIGN;
    /* HLE safety checks use widened arithmetic before narrowing guest EAs.
     * Only the returned 16-byte object and the four-byte output are required;
     * this getter does not access the remaining instance fields. */
    if (!vm_base || spurs_ea > UINT32_MAX || out_ea > UINT32_MAX ||
        spurs_ea + SPURS_WKL_FLAG + 16 > limit || out_ea + 4 > limit)
        return CELL_SPURS_POLICY_MODULE_ERROR_FAULT;
    vm_write32((u32)out_ea, (u32)spurs_ea + SPURS_WKL_FLAG);
    return CELL_OK;
}

/* NID: 0xA73BF47E. One receiver owns the flag; changing ownership resets it.
 * Use the same lock-line transaction as guest PPU/SPU atomic accesses. */
s32 _cellSpursWorkloadFlagReceiver(CellSpurs* spurs, u32 wid, u32 is_set)
{
    uint64_t address = (uintptr_t)spurs;
    if (!address) return CELL_SPURS_POLICY_MODULE_ERROR_NULL_POINTER;
    if (address & 127) return CELL_SPURS_POLICY_MODULE_ERROR_ALIGN;
    if (!spurs_flag_range(address)) return CELL_SPURS_POLICY_MODULE_ERROR_FAULT;
    u32 ea = (u32)address;
    u32 max_wid = (vm_base[ea + 0x74] & 0x40) ? 32 : 16;
    if (wid >= max_wid) return CELL_SPURS_POLICY_MODULE_ERROR_INVAL;
    if (!(vm_read32(ea + SPURS_WKL_ENABLED) & (0x80000000u >> wid)))
        return CELL_SPURS_POLICY_MODULE_ERROR_SRCH;
    if (vm_read32(ea + 0xD6C)) return CELL_SPURS_POLICY_MODULE_ERROR_STAT;
    if (max_wid != 16) {
        fprintf(stderr, "[cellSpurs] unsupported workload flag receiver: SPURS2 scheduler\n");
        return CELL_SPURS_POLICY_MODULE_ERROR_NOSYS;
    }
    s32 result = CELL_OK;
    spu_coh_write_begin(ea, 0x80);
    /* NULL marks the shared line coherent without registering a fake SPU. */
    spu_coh_reserve(NULL, ea);
    u8 receiver = vm_base[ea + SPURS_WKL_FLAG_RECEIVER];
    if (is_set && receiver != 0xFF)
        result = CELL_SPURS_POLICY_MODULE_ERROR_BUSY;
    else if (!is_set && receiver != wid)
        result = CELL_SPURS_POLICY_MODULE_ERROR_PERM;
    else {
        memset(vm_base + ea + SPURS_WKL_FLAG_VALUE, 0xFF, 4);
        vm_base[ea + SPURS_WKL_FLAG_RECEIVER] = is_set ? (u8)wid : 0xFF;
        spurs_flag_notify(ea, 1);
    }
    spu_coh_write_end();
    return result;
}

s32 cellSpursInitialize(CellSpurs* spurs, s32 nSpus, s32 spuPriority,
                        s32 ppuPriority, u8 exitIfNoWork)
{
    (void)spuPriority; (void)ppuPriority; (void)exitIfNoWork;
    if (!spurs)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    return spurs_initialize_common((u32)(uintptr_t)spurs, (u32)nSpus, NULL);
}

s32 cellSpursInitializeWithAttribute(CellSpurs* spurs,
                                     const CellSpursAttribute* attr)
{
    if (!spurs || !attr)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    u32 spurs_ea = (u32)(uintptr_t)spurs;
    attr = GUEST_PTR(attr, const CellSpursAttribute*);
    return spurs_initialize_common(spurs_ea, attr->nSpus, (const char*)attr->prefix);
}

static void spurs_cancel_attached_queues(u32 spurs_ea);  /* defined with the queue table */

s32 cellSpursFinalize(CellSpurs* spurs)
{
    if (!spurs)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;

    struct SpursInst* si = spurs_inst_find((u32)(uintptr_t)spurs);
    if (!si) return CELL_SPURS_CORE_ERROR_STAT;
    s32 rc = spurs_scheduler_stop(si, (u32)(uintptr_t)spurs);
    if (rc) return rc; /* BUSY changes neither admission nor attached queues. */
    u32 ea = si->ea;
    spurs_policy_release_instance(ea);
    spurs_scheduler_retire(ea);
    spurs_cancel_attached_queues(ea);
    AcquireSRWLockExclusive(&si->lock);
    __atomic_store_n(&si->ea, 0, __ATOMIC_RELEASE);
    si->stopping = 0;
    ReleaseSRWLockExclusive(&si->lock);
    return CELL_OK;
}

s32 cellSpursAttributeInitialize(CellSpursAttribute* attr, s32 nSpus,
                                 s32 spuPriority, s32 ppuPriority,
                                 u8 exitIfNoWork)
{
    (void)ppuPriority; (void)exitIfNoWork;

    if (!attr)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;

    /* `attr` is a GUEST address (generic HLE adapter passes r3 raw). */
    attr = GUEST_PTR(attr, CellSpursAttribute*);
    memset(attr, 0, sizeof(CellSpursAttribute));
    attr->nSpus = (nSpus > 0 && nSpus <= CELL_SPURS_MAX_SPU)
                  ? (u32)nSpus : 1;

    for (int i = 0; i < CELL_SPURS_MAX_SPU; i++)
        attr->spuPriority[i] = spuPriority;

    printf("[cellSpurs] AttributeInitialize(nSpus=%d)\n", nSpus);
    return CELL_OK;
}

/* The SDK's cellSpursAttributeInitialize() is an inline wrapper over this
 * internal export (NID 0x95180230), whose arguments are (attr, revision,
 * sdkVersion, nSpus, spuPriority, ppuPriority, exitIfNoWork). Reading them with
 * the public five-argument prototype took the revision (2) as nSpus, the SDK
 * version as spuPriority and the real nSpus as ppuPriority. */
s32 _cellSpursAttributeInitialize(CellSpursAttribute* attr, u32 revision,
                                  u32 sdkVersion, s32 nSpus, s32 spuPriority,
                                  s32 ppuPriority, u8 exitIfNoWork)
{
    (void)revision;
    (void)sdkVersion;
    return cellSpursAttributeInitialize(attr, nSpus, spuPriority,
                                        ppuPriority, exitIfNoWork);
}

s32 cellSpursAttributeSetNamePrefix(CellSpursAttribute* attr,
                                    const char* prefix, u32 size)
{
    if (!attr)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursAttribute*);
    const char* prefix_h = GUEST_PTR(prefix, const char*);

    if (prefix_h && size > 0) {
        u32 copyLen = size < sizeof(attr->prefix) ? size : sizeof(attr->prefix) - 1;
        memcpy(attr->prefix, prefix_h, copyLen);
        attr->prefix[copyLen] = '\0';
        attr->prefixSize = copyLen;
    }

    return CELL_OK;
}

s32 cellSpursAttributeSetSpuThreadGroupType(CellSpursAttribute* attr,
                                            s32 type)
{
    (void)type;
    if (!attr) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    return CELL_OK;
}

s32 cellSpursAttributeEnableSpuPrintfIfAvailable(CellSpursAttribute* attr)
{
    if (!attr) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    return CELL_OK;
}

s32 cellSpursGetNumSpuThread(const CellSpurs* spurs, u32* nThreads)
{
    if (!spurs || !nThreads)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    struct SpursInst* si = spurs_inst_find((u32)(uintptr_t)spurs);
    u32* nThreads_h = GUEST_PTR(nThreads, u32*);

    if (!si)
        return CELL_SPURS_CORE_ERROR_STAT;

    /* out-param is guest BE */
    vm_write32((u32)(uintptr_t)nThreads, si->nspus);
    (void)nThreads_h;
    return CELL_OK;
}

s32 cellSpursSetMaxContention(CellSpurs* spurs, CellSpursWorkloadId wid,
                              u32 maxContention)
{
    if (!spurs) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (wid >= CELL_SPURS_MAX_WORKLOAD) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }

    s_workloads[wid].maxContention = maxContention;
    vm_write8(si->ea + SPURS_WKL_MAXCONT + wid, (u8)maxContention);
    spurs_api_unlock(si);
    return CELL_OK;
}

s32 cellSpursSetPriorities(CellSpurs* spurs, CellSpursWorkloadId wid,
                           const u8* priorities)
{
    if (!spurs || !priorities) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    const u8* priorities_h = GUEST_PTR(priorities, const u8*);
    if (wid >= CELL_SPURS_MAX_WORKLOAD) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }

    memcpy(s_workloads[wid].priority, priorities_h, CELL_SPURS_MAX_SPU);
    for (u32 sn = 0; sn < CELL_SPURS_MAX_SPU; sn++)
        vm_write8(si->ea + SPURS_WKL_INFO1 + wid * SPURS_WKL_INFO_SZ + 0x18 + sn, priorities_h[sn]);
    spurs_api_unlock(si);
    return CELL_OK;
}

/* The lv2 event queues the app attached to SPURS, and the port we handed back.
 * A title may attach more than one (Tokyo Jungle attaches two), so keep them
 * all -- storing a single id let the second attach hide the first. */
#define MAX_SPURS_QUEUES 8
#define SPURS_EVENT_PORT 0u
extern int sys_event_queue_push_by_id(uint32_t queue_id, uint64_t source,
                                      uint64_t data1, uint64_t data2, uint64_t data3);
extern void sys_event_queue_cancel_by_id(uint32_t queue_id);
extern void sys_event_queue_uncancel_by_id(uint32_t queue_id);

static u32 s_spurs_event_queue[MAX_SPURS_QUEUES];
/* WHICH SPURS instance attached each queue. A title with more than one instance
 * -- Tokyo Jungle boots one for its data install and keeps a second for audio --
 * finalises them separately, and cancelling every queue on any Finalize kills
 * the surviving instance's queues too. That reads to the title as "the SPU
 * stopped answering": its sound engine's receives fail with ECANCELED and it
 * tears itself down. Cancel only the queues the instance being finalised owns. */
static u32 s_spurs_event_queue_owner[MAX_SPURS_QUEUES];
static int s_spurs_event_queue_n = 0;
static SRWLOCK s_spurs_queue_lock = SRWLOCK_INIT;
static u32 s_spurs_port_queue[64];

/* Release anyone blocked on the completion queues SPURS attached; see
 * cellSpursFinalize. */
static void spurs_cancel_attached_queues(u32 spurs_ea)
{
    AcquireSRWLockExclusive(&s_spurs_queue_lock);
    int keep = 0;
    for (int i = 0; i < s_spurs_event_queue_n; i++) {
        /* owner 0 means "attached before we tracked owners" -- cancel those on
         * any finalize, which is the old behaviour and the safe default. */
        u32 owner = s_spurs_event_queue_owner[i];
        if (spurs_ea == 0 || owner == 0 || owner == spurs_ea) {
            u32 q = s_spurs_event_queue[i];
            for (u32 p = 0; p < 64; p++)
                if (s_spurs_port_queue[p] == q) s_spurs_port_queue[p] = 0;
            sys_event_queue_cancel_by_id(q);
        } else {
            s_spurs_event_queue[keep]       = s_spurs_event_queue[i];
            s_spurs_event_queue_owner[keep] = owner;
            keep++;
        }
    }
    s_spurs_event_queue_n = keep;
    ReleaseSRWLockExclusive(&s_spurs_queue_lock);
}

/* SPU user-event port -> lv2 queue, for SPU code running under SPURS.
 *
 * A SPURS task signals the PPU with send_event(port, ...) exactly as a raw SPU
 * thread does, but there is no lv2 SPU thread group to hold the port binding,
 * so the lv2 delivery path had nowhere to look and dropped the event -- and
 * with it the ack the SPU then blocks on in SPU_RdInMbox. Havok's SPU task
 * stalls on the first physics step that way (port 2), and the PPU step waits
 * for it forever. */
uint32_t spurs_port_queue(uint32_t port)
{
    AcquireSRWLockShared(&s_spurs_queue_lock);
    u32 q = port < 64 ? s_spurs_port_queue[port] : 0;
    ReleaseSRWLockShared(&s_spurs_queue_lock);
    return q;
}

s32 cellSpursAttachLv2EventQueue(CellSpurs* spurs, u32 queue, u8* port,
                                 s32 isDynamic)
{
    if (!spurs || !port) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    AcquireSRWLockExclusive(&s_spurs_queue_lock);
    /* KEEP the queue id. SPURS signals the application through the queue it
     * attaches here, and this discarded it -- so nothing SPURS ever did could
     * wake a thread sitting in sys_event_queue_receive on it. Tokyo Jungle
     * kicks its job chain and then blocks on exactly that receive. */
    if (queue && s_spurs_event_queue_n < MAX_SPURS_QUEUES) {
        /* A previous cellSpursFinalize may have cancelled this queue. Attaching
         * gives it a producer again, so lift that -- otherwise a title that
         * tears its audio down and brings it back finds every receive failing. */
        sys_event_queue_uncancel_by_id(queue);
        int dup = 0;
        for (int i = 0; i < s_spurs_event_queue_n; i++)
            if (s_spurs_event_queue[i] == queue) dup = 1;
        if (!dup) { s_spurs_event_queue_owner[s_spurs_event_queue_n] = (u32)(uintptr_t)spurs;
                    s_spurs_event_queue[s_spurs_event_queue_n++] = queue; }
    }

    u8* port_h = GUEST_PTR(port, u8*);

    /* Static: the caller names the port in *port. Dynamic: pick a free one,
     * 0x10..0x3F first (the low ports are the ones titles ask for by number),
     * and hand it back. This used to write 0 either way, so every attach
     * landed on port 0 and the SPU's real port number routed nowhere. */
    u32 p = *port_h;
    if (isDynamic) {
        p = 64;
        for (u32 i = 0x10; i < 64 && p == 64; i++) if (!s_spurs_port_queue[i]) p = i;
        for (u32 i = 0; i < 0x10 && p == 64; i++) if (!s_spurs_port_queue[i]) p = i;
        if (p == 64) { ReleaseSRWLockExclusive(&s_spurs_queue_lock); return CELL_SPURS_CORE_ERROR_BUSY; }
        *port_h = (u8)p;
    } else if (p >= 64) {
        ReleaseSRWLockExclusive(&s_spurs_queue_lock);
        return CELL_SPURS_CORE_ERROR_INVAL;
    } else if (s_spurs_port_queue[p]) {
        ReleaseSRWLockExclusive(&s_spurs_queue_lock);
        return CELL_SPURS_CORE_ERROR_BUSY;
    }
    s_spurs_port_queue[p] = queue;
    printf("[cellSpurs] AttachLv2EventQueue(queue=%u) port=%u%s\n", queue, p,
           isDynamic ? " (dynamic)" : "");
    ReleaseSRWLockExclusive(&s_spurs_queue_lock);
    return CELL_OK;
}

s32 cellSpursDetachLv2EventQueue(CellSpurs* spurs, u8 port)
{
    if (!spurs) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    AcquireSRWLockExclusive(&s_spurs_queue_lock);
    if (port < 64) s_spurs_port_queue[port] = 0;
    ReleaseSRWLockExclusive(&s_spurs_queue_lock);
    printf("[cellSpurs] DetachLv2EventQueue(port=%u)\n", port);
    return CELL_OK;
}

/* Validate guest backing before forming a host pointer. A zero VM size is
 * the existing full-address-space convention; mapped native-VA ports can
 * use a null base with a nonzero VM size. */
static int spurs_guest_range_valid(u32 ea, u32 bytes)
{
    extern u32 ppu_vm_size;
    u64 end = (u64)ea + bytes;
    uintptr_t base = (uintptr_t)vm_base;
    return bytes && (vm_base || ppu_vm_size) && end <= 0x100000000ull &&
           (!ppu_vm_size || end <= ppu_vm_size) && base <= UINTPTR_MAX - ea &&
           base + ea <= UINTPTR_MAX - (bytes - 1u);
}

/* =========================================================================
 * Taskset
 * =====================================================================*/

static SRWLOCK s_taskset2_management_lock = SRWLOCK_INIT;

/* Retirement of a taskset generation has two parts: the guest-visible one
 * (every task's ENABLED bit has cleared) and the host one (each worker that
 * ran a task has dropped its admitted lifetime reference). A worker clears
 * ENABLED first and drops its reference after freeing its own state, so for a
 * short tail the guest sees the taskset as finished while creation at that
 * address would still report BUSY. Join covers the whole retirement, and
 * creation over a generation that no live workload owns gives that tail a
 * brief grace period. Both are bounded and say so when the bound expires. */
static unsigned s_taskset_join_timeout_ms = 10000;
static unsigned s_taskset_reuse_grace_ms = 100;

static int spurs_taskset_tasks_enabled(u32 ea)
{
    for (u32 off = 0; off < 16; off++)
        if (__atomic_load_n(vm_base + ea + CSTS_ENABLED + off, __ATOMIC_ACQUIRE)) return 1;
    return 0;
}

/* Wait until no task is enabled (when want_tasks_done) and no lifetime
 * reference is active. Returns 1 once retired, 0 when the bound expires. */
static int spurs_taskset_wait_retired(u32 ea, int want_tasks_done, unsigned timeout_ms)
{
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        if ((!want_tasks_done || !spurs_taskset_tasks_enabled(ea)) &&
            !spu_taskset_lifecycle_active(ea)) return 1;
        if (GetTickCount64() >= deadline) return 0;
        Sleep(1);
    }
}

static int spurs_taskset_owned_by_live_workload(u32 ea)
{
    for (u32 i = 0; i < CELL_SPURS_MAX_WORKLOAD; i++)
        if (__atomic_load_n(&s_workloads[i].in_use, __ATOMIC_ACQUIRE) &&
            s_workloads[i].is_taskset && s_workloads[i].data == ea) return 1;
    return 0;
}

static s32 spurs_create_taskset(u32 spurs_ea, u32 taskset_ea, u64 args,
                                const u8* priority, u32 maxContention,
                                u32 size, int clear_ls, u32 name_ea, int taskset2)
{
    if (!spurs_ea || !taskset_ea) {
        fprintf(stderr, "[cellSpurs] CreateTaskset REJECT null (spurs=0x%08X taskset=0x%08X)\n",
                spurs_ea, taskset_ea);
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    }

    if (!spurs_inst_find(spurs_ea)) {
        fprintf(stderr, "[cellSpurs] CreateTaskset REJECT unregistered spurs=0x%08X (taskset=0x%08X)\n",
                spurs_ea, taskset_ea);
        return CELL_SPURS_CORE_ERROR_STAT;
    }

    if (!spurs_guest_range_valid(taskset_ea, size)) return (s32)0x8041090Du;

    /* An earlier generation at this address that no live workload owns has
     * already been destroyed; only its worker tail can remain. Let that tail
     * finish instead of reporting BUSY for it. The authoritative check below
     * still runs under the instance lock. */
    if (spu_taskset_lifecycle_active(taskset_ea) &&
        !spurs_taskset_owned_by_live_workload(taskset_ea) &&
        !spurs_taskset_wait_retired(taskset_ea, 0, s_taskset_reuse_grace_ms))
        fprintf(stderr, "[cellSpurs] CreateTaskset%s ea=0x%08X: the destroyed generation still "
                "holds %u worker reference(s) after %u ms; reporting BUSY\n",
                taskset2 ? "2" : "", taskset_ea, spu_taskset_lifecycle_active(taskset_ea),
                s_taskset_reuse_grace_ms);

    struct SpursInst* si;
    s32 admission = spurs_api_lock(spurs_ea, &si);
    if (admission) return admission;
    if (taskset2) {
        for (u32 i = 0; i < CELL_SPURS_MAX_WORKLOAD; i++)
            if (s_workloads[i].in_use && s_workloads[i].is_taskset && s_workloads[i].data == taskset_ea) {
                spurs_api_unlock(si); return (s32)0x8041090Au;
            }
    }

    /* Tasksets occupy the same workload namespace as AddWorkload. Queue
     * notifications carry (wid << 8) | taskId and firmware resolves wid via
     * the guest workload info's data field. A hardcoded wid=0 is insufficient. */
    u32 wid;
    for (wid = 0; wid < CELL_SPURS_MAX_WORKLOAD; ++wid)
        if (!s_workloads[wid].in_use) break;
    if (wid == CELL_SPURS_MAX_WORKLOAD) {
        spurs_report_full_table(taskset2 ? "CreateTaskset2" : "CreateTaskset", taskset_ea);
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_NOMEM;
    }
    /* No fallible guest operation remains after the valid creation gate. Do
     * not reuse bytes while an earlier generation still has a worker/reference,
     * including one removed by the legacy Taskset destructor. */
    if (!spu_taskset_lifecycle_create(taskset_ea, taskset2)) {
        spurs_api_unlock(si); return (s32)0x8041090Au;
    }
    /* size is the guest ABI size, never sizeof the legacy native host shim.
     * Clearing that shim left stale TaskInfo slots and a false size field. */
    memset(vm_base + taskset_ea, 0, size);

    /* Both generations share the real BE taskset header and TaskInfo prefix. */
    spurs_taskset_init(taskset_ea, spurs_ea, args, wid,
                       size, /*evf1*/0, /*evf2*/0);
    vm_write8(taskset_ea + CSTS_ENABLE_CLEAR_LS, clear_ls > 0);
    vm_write8(taskset_ea + CSTS_WKL_FLAG_WAIT, 0x80);
    SpursWorkload* w = &s_workloads[wid];
    memset(w, 0, sizeof(*w));
    w->is_taskset = 1;
    w->pm = (const void*)(uintptr_t)0x200;
    w->sizePm = 0x1E40;
    w->data = taskset_ea;
    w->spurs_ea = spurs_ea;
    w->name_ea = name_ea;
    w->join_releases = !taskset2;   /* docs/SPURS_JOIN_TASKSET_RELEASE.md */
    w->minContention = 8;
    w->maxContention = maxContention;
    if (priority) memcpy(w->priority, priority, sizeof(w->priority));
    w->in_use = 1;
    vm_write64(spurs_ea + SPURS_WKL_INFO1 + wid * SPURS_WKL_INFO_SZ, (uintptr_t)w->pm);
    vm_write64(spurs_ea + SPURS_WKL_INFO1 + wid * SPURS_WKL_INFO_SZ + 8, taskset_ea);
    vm_write32(spurs_ea + SPURS_WKL_INFO1 + wid * SPURS_WKL_INFO_SZ + 0x14, wid << 24);
    vm_write32(spurs_ea + SPURS_WKL_INFO1 + wid * SPURS_WKL_INFO_SZ + 0x10, w->sizePm);
    memcpy(vm_base + spurs_ea + SPURS_WKL_INFO1 + wid * SPURS_WKL_INFO_SZ + 0x18,
           w->priority, sizeof(w->priority));
    vm_write8(spurs_ea + SPURS_WKL_MINCONT + wid, 8);
    vm_write8(spurs_ea + SPURS_WKL_MAXCONT + wid, (u8)maxContention);
    *(vm_base + spurs_ea + SPURS_WKL_STATE1 + wid) = 2;
    vm_write32(spurs_ea + SPURS_WKL_ENABLED,
               vm_read32(spurs_ea + SPURS_WKL_ENABLED) | (0x80000000u >> wid));
    g_ydkj_real_taskset_ea = taskset_ea;

    g_ydkj_real_spurs_ea = spurs_ea;   /* capture for the taskset-policy handoff (LS[0x1C0]) */
    printf("[cellSpurs] CreateTaskset%s() ea=0x%08X spurs=0x%08X size=0x%X (real BE layout)\n",
           taskset2 ? "2" : "", taskset_ea, spurs_ea, size);
    spurs_api_unlock(si);
    return CELL_OK;
}

s32 cellSpursCreateTaskset(CellSpurs* spurs, CellSpursTaskset* taskset,
                           u64 args, const u8* priority, u32 maxContention)
{
    return spurs_create_taskset((u32)(uintptr_t)spurs, (u32)(uintptr_t)taskset,
        args, GUEST_PTR(priority, const u8*), maxContention, CSTS_STRUCT_END, 0, 0, 0);
}

/* Taskset2 uses the task facility 0x804109xx. The older Task API macros in
 * cellSpurs.h predate the BE implementation and encode another facility. Keep
 * this ABI accurate without changing unrelated legacy API return values. */
#define TASKSET2_ERROR(code) ((s32)(0x80410900u | (code)))
static int spurs_guest_range(uint64_t ea, u32 size)
{
    return ea <= UINT32_MAX && spurs_guest_range_valid((u32)ea, size);
}

s32 _cellSpursTasksetAttribute2Initialize(CellSpursTasksetAttribute2* attr,
                                         u32 revision)
{
    uint64_t ea = (uintptr_t)attr;
    if (!ea) return TASKSET2_ERROR(0x11);
    if (ea & 7) return TASKSET2_ERROR(0x10);
    if (!spurs_guest_range(ea, CSTA2_STRUCT_END)) return TASKSET2_ERROR(0x0D);
    memset(vm_base + (u32)ea, 0, CSTA2_STRUCT_END);
    vm_write32((u32)ea + CSTA2_REVISION, revision);
    memset(vm_base + (u32)ea + CSTA2_PRIORITY, 1, CELL_SPURS_MAX_SPU);
    vm_write32((u32)ea + CSTA2_MAX_CONTENTION, 8);
    return CELL_OK;
}

/* NID 0x4A6465E3; three guest-pointer arguments. NULL attribute is supported
 * by the SDK and selects the same defaults as Attribute2Initialize(rev=0).
 * The shared prefix feeds the existing real task worker/PM context builder. */
static s32 spurs_create_taskset2(CellSpurs* spurs, CellSpursTaskset2* taskset,
                           const CellSpursTasksetAttribute2* attr)
{
    uint64_t se = (uintptr_t)spurs, te = (uintptr_t)taskset, ae = (uintptr_t)attr;
    u64 args = 0;
    u32 max_contention = 8, name_ea = 0;
    int clear_ls = 0;
    u8 priority[CELL_SPURS_MAX_SPU]; memset(priority, 1, sizeof(priority));
    if (!se || !te) return TASKSET2_ERROR(0x11);
    if (((se | te) & 127) || (ae & 7)) return TASKSET2_ERROR(0x10);
    if (!spurs_guest_range(se, SPURS_INST_SIZE) ||
        !spurs_guest_range(te, CSTS2_STRUCT_END) ||
        (ae && !spurs_guest_range(ae, CSTA2_STRUCT_END))) return TASKSET2_ERROR(0x0D);
    if (!spurs_inst_find((u32)se)) return CELL_SPURS_CORE_ERROR_STAT;
    /* Taskset2 can belong to an ordinary SPURS instance. SPURS2's separate
     * 32-workload namespace is not implemented by this registry. */
    if (vm_read8((u32)se + 0x74) & 0x40) return TASKSET2_ERROR(0x03);
    if (ae) {
        u32 ea = (u32)ae;
        u32 names = vm_read32(ea + CSTA2_TASK_NAME_BUFFER);
        if (names & 15) return TASKSET2_ERROR(0x10);
        /* The name-buffer extension has no implemented consumer. Explicitly
         * reject it rather than claiming to implement generation-2 task names. */
        if (names) {
            fprintf(stderr, "[cellSpurs] CreateTaskset2 task name buffer unsupported\n");
            return TASKSET2_ERROR(0x03);
        }
        args = vm_read64(ea + CSTA2_ARGS);
        memcpy(priority, vm_base + ea + CSTA2_PRIORITY, sizeof(priority));
        max_contention = vm_read32(ea + CSTA2_MAX_CONTENTION);
        clear_ls = (s32)vm_read32(ea + CSTA2_ENABLE_CLEAR_LS);
        name_ea = vm_read32(ea + CSTA2_NAME);
    }
    /* Workload registration clamps contention to the hardware SPU limit. */
    if (max_contention > CELL_SPURS_MAX_SPU) max_contention = CELL_SPURS_MAX_SPU;
    for (u32 i = 0; i < CELL_SPURS_MAX_SPU; i++)
        if (priority[i] >= CELL_SPURS_MAX_PRIORITY) return TASKSET2_ERROR(0x02);
    return spurs_create_taskset((u32)se, (u32)te, args, priority,
        max_contention, CSTS2_STRUCT_END, clear_ls, name_ea, 1);
}

s32 cellSpursCreateTaskset2(CellSpurs* spurs, CellSpursTaskset2* taskset,
                           const CellSpursTasksetAttribute2* attr)
{
    AcquireSRWLockExclusive(&s_taskset2_management_lock);
    s32 rc=spurs_create_taskset2(spurs,taskset,attr);
    ReleaseSRWLockExclusive(&s_taskset2_management_lock);
    return rc;
}

/* NID 1EBCF459: one guest Taskset2 pointer. The HLE can safely remove a
 * never-submitted empty set without firmware event semaphores. Submitted sets
 * require cooperative Shutdown/Join, which this runtime does not implement;
 * return TASK_BUSY rather than deleting a detached worker's backing memory. */
static s32 spurs_destroy_taskset2(CellSpursTaskset2* taskset)
{
    uint64_t address=(uintptr_t)taskset;
    if (!address) return TASKSET2_ERROR(0x11);
    if (address & 127) return TASKSET2_ERROR(0x10);
    if (!spurs_guest_range(address,CSTS2_STRUCT_END)) return TASKSET2_ERROR(0x0D);
    u32 ea=(u32)address, wid=vm_read32(ea+CSTS_WID);
    if (wid >= CELL_SPURS_MAX_WORKLOAD) return TASKSET2_ERROR(0x02);
    if (vm_read32(ea+CSTS_SIZE_FIELD)!=CSTS2_STRUCT_END) return TASKSET2_ERROR(0x0F);
    /* HLE Create2 owns no LV2 event semaphores. Foreign firmware objects
     * require the unimplemented shutdown/wait/destroy sequence. */
    if (vm_read32(ea+CSTS_EVENT_FLAG_ID1) || vm_read32(ea+CSTS_EVENT_FLAG_ID2))
        return TASKSET2_ERROR(0x03);
    uint64_t owner=vm_read64(ea+CSTS_SPURS);
    if (!spurs_guest_range(owner,SPURS_INST_SIZE) || !spurs_inst_find((u32)owner))
        return TASKSET2_ERROR(0x0F);
    struct SpursInst* si;
    s32 admission=spurs_api_lock((u32)owner,&si);
    if (admission) return TASKSET2_ERROR((u32)admission & 0xFF);
    SpursWorkload* w=&s_workloads[wid];
    if (!w->in_use || !w->is_taskset || w->data!=ea || w->spurs_ea!=owner) {
        spurs_api_unlock(si); return TASKSET2_ERROR(0x05);
    }
    /* All six task bitsets must be empty. The host gate is authoritative for
     * pre-spawn admission and worker tails after task-exit clears these bits. */
    /* Tasksets do not enter the policy coordinator. Check every fallible
     * admission/retirement gate before mutating lifetime or guest metadata. */
    if (w->started || si->active[wid] || spurs_policy_release_workload((u32)owner,wid) ||
        !spurs_flag_range(owner) || !spu_taskset_lifecycle_retire_unused(ea)) {
        spurs_api_unlock(si); return TASKSET2_ERROR(0x0A);
    }
    /* Prepare all owned metadata while the slot is still unavailable. Keep
     * in_use/owner for RemoveWorkload validation and is_taskset so the kernel
     * cannot mistake this retiring slot for a runnable policy module. Never
     * write this slot or its workload info after Remove publishes it free. */
    vm_write64((u32)owner+SPURS_WKL_INFO1+wid*SPURS_WKL_INFO_SZ+8,0);
    w->pm=NULL; w->sizePm=0; w->data=0;
    memset(w->priority,0,sizeof(w->priority));
    w->minContention=0; w->maxContention=0; w->readyCount=0;
    w->started=0; w->name_ea=0;
    s32 rc=spurs_remove_workload_locked(si,(CellSpurs*)(uintptr_t)owner,wid,1);
    if (rc) { spurs_api_unlock(si); return TASKSET2_ERROR((u32)rc & 0xFF); }
    vm_write32(ea+CSTS_WID,SPURS_TASKSET_WID_RELEASED); /* firmware invalidates the workload id */
    spurs_api_unlock(si);
    return CELL_OK;
}
s32 cellSpursDestroyTaskset2(CellSpursTaskset2* taskset)
{
    AcquireSRWLockExclusive(&s_taskset2_management_lock);
    s32 rc=spurs_destroy_taskset2(taskset);
    ReleaseSRWLockExclusive(&s_taskset2_management_lock);
    return rc;
}

s32 cellSpursCreateTasksetWithAttribute(CellSpurs* spurs,
                                        CellSpursTaskset* taskset,
                                        const CellSpursTasksetAttribute* attr)
{
    u32 attr_ea = (u32)(uintptr_t)attr;
    if (!attr_ea) return (s32)0x80410911u;
    if (attr_ea & 7u) return (s32)0x80410910u;
    if (!spurs_guest_range_valid(attr_ea, sizeof(*attr))) return (s32)0x8041090Du;
    const CellSpursTasksetAttribute* attr_h = GUEST_PTR(attr, const CellSpursTasksetAttribute*);
    u32 size = attr_h->tasksetSize;
    if (size != 0x1900u && size != 0x2900u) return (s32)0x80410902u;
    AcquireSRWLockExclusive(&s_taskset2_management_lock);
    s32 rc = spurs_create_taskset((u32)(uintptr_t)spurs, (u32)(uintptr_t)taskset,
                                  0, NULL, 0, size, 0, 0, 0);
    ReleaseSRWLockExclusive(&s_taskset2_management_lock);
    return rc;
}

s32 cellSpursDestroyTaskset(CellSpursTaskset* taskset)
{
    u32 ea = (u32)(uintptr_t)taskset;
    if (!ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    u32 wid = vm_read32(ea + CSTS_WID);
    u32 spurs_ea = (u32)vm_read64(ea + CSTS_SPURS);
    /* Join already gave the slot back (docs/SPURS_JOIN_TASKSET_RELEASE.md);
     * whatever holds that slot now is not this taskset's to remove. */
    if (wid == SPURS_TASKSET_WID_RELEASED) return CELL_OK;
    if (wid >= CELL_SPURS_MAX_WORKLOAD) return CELL_SPURS_TASK_ERROR_SRCH;
    struct SpursInst* si;
    s32 admission=spurs_api_lock(spurs_ea,&si);
    if (admission) return admission;
    if (!s_workloads[wid].in_use ||
        !s_workloads[wid].is_taskset || s_workloads[wid].data != ea ||
        s_workloads[wid].spurs_ea != spurs_ea)
        { spurs_api_unlock(si); return CELL_SPURS_TASK_ERROR_SRCH; }
    vm_write32(spurs_ea + SPURS_WKL_ENABLED,
               vm_read32(spurs_ea + SPURS_WKL_ENABLED) & ~(0x80000000u >> wid));
    *(vm_base + spurs_ea + SPURS_WKL_STATE1 + wid) = 0;
    vm_write64(spurs_ea + SPURS_WKL_INFO1 + wid * SPURS_WKL_INFO_SZ + 8, 0);
    memset(&s_workloads[wid], 0, sizeof(s_workloads[wid]));
    spurs_api_unlock(si);
    return CELL_OK;
}

s32 cellSpursShutdownTaskset(CellSpursTaskset* taskset)
{
    taskset = GUEST_PTR(taskset, CellSpursTaskset*);
    if (!taskset)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    printf("[cellSpurs] ShutdownTaskset()\n");
    return CELL_OK;
}

/* A legacy taskset's workload slot after a successful Join.
 *
 * A title ends a legacy taskset with Shutdown then Join and may then free its
 * memory or create another taskset in it, so the slot must be free again. A
 * level-loading title creates and joins one per level; keeping the slot leaked
 * one of the 16 per level until creation failed (docs/SPURS_JOIN_TASKSET_RELEASE.md).
 * Generation-2 tasksets keep theirs for cellSpursDestroyTaskset2. */
static void spurs_join_release_workload(u32 ea)
{
    u32 wid = vm_read32(ea + CSTS_WID);
    if (wid >= CELL_SPURS_MAX_WORKLOAD) return;
    u32 owner = (u32)vm_read64(ea + CSTS_SPURS);
    struct SpursInst* si;
    if (spurs_api_lock(owner, &si)) {
        fprintf(stderr, "[cellSpurs] JoinTaskset ea=0x%08X: SPURS 0x%08X not accepting calls; "
                "workload %u stays registered\n", ea, owner, wid);
        return;
    }
    SpursWorkload* w = &s_workloads[wid];
    if (!w->in_use || !w->is_taskset || !w->join_releases || w->data != ea || w->spurs_ea != owner) {
        spurs_api_unlock(si); return;   /* not this taskset's, or released by Destroy2 */
    }
    if (si->active[wid]) {
        fprintf(stderr, "[cellSpurs] JoinTaskset ea=0x%08X: a SPURS worker is in workload %u; "
                "it stays registered\n", ea, wid);
        spurs_api_unlock(si); return;
    }
    vm_write64(owner + SPURS_WKL_INFO1 + wid * SPURS_WKL_INFO_SZ + 8, 0);
    w->pm = NULL; w->sizePm = 0; w->data = 0;
    memset(w->priority, 0, sizeof(w->priority));
    w->minContention = 0; w->maxContention = 0; w->readyCount = 0;
    w->started = 0; w->name_ea = 0; w->join_releases = 0;
    s32 rc = spurs_remove_workload_locked(si, (CellSpurs*)(uintptr_t)owner, wid, 1);
    if (rc) {
        fprintf(stderr, "[cellSpurs] JoinTaskset ea=0x%08X: releasing workload %u failed rc=0x%08X\n",
                ea, wid, (u32)rc);
        spurs_api_unlock(si); return;
    }
    vm_write32(ea + CSTS_WID, SPURS_TASKSET_WID_RELEASED);
    spurs_api_unlock(si);
}

/* Join returns once the taskset has retired: every task has exited and every
 * worker has dropped its reference, so a same-address Create that follows it
 * cannot see BUSY. A legacy taskset's workload slot is then released. The wait
 * is bounded; on expiry Join reports BUSY, says what is still outstanding and
 * releases nothing. */
s32 cellSpursJoinTaskset(CellSpursTaskset* taskset)
{
    u32 ea = (u32)(uintptr_t)taskset;
    if (!ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (!spurs_guest_range_valid(ea, CSTS_TASKINFO)) return (s32)0x8041090Du;
    u32 wid = vm_read32(ea + CSTS_WID);
    if (wid != SPURS_TASKSET_WID_RELEASED &&
        (wid >= CELL_SPURS_MAX_WORKLOAD || !s_workloads[wid].in_use ||
         !s_workloads[wid].is_taskset || s_workloads[wid].data != ea))
        fprintf(stderr, "[cellSpurs] JoinTaskset ea=0x%08X wid=%u: no live taskset workload; "
                "waiting only for worker references\n", ea, wid);
    printf("[cellSpurs] JoinTaskset() ea=0x%08X\n", ea);
    if (!spurs_taskset_wait_retired(ea, 1, s_taskset_join_timeout_ms)) {
        fprintf(stderr, "[cellSpurs] JoinTaskset ea=0x%08X TIMEOUT after %u ms: tasks %s, "
                "%u worker reference(s) active\n", ea, s_taskset_join_timeout_ms,
                spurs_taskset_tasks_enabled(ea) ? "still enabled" : "exited",
                spu_taskset_lifecycle_active(ea));
        return (s32)0x8041090Au;
    }
    spurs_join_release_workload(ea);
    return CELL_OK;
}

s32 cellSpursTasksetAttributeInitialize(CellSpursTasksetAttribute* attr)
{
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursTasksetAttribute*);
    memset(attr, 0, sizeof(CellSpursTasksetAttribute));
    attr->revision = 1;
    attr->tasksetSize = CSTS_STRUCT_END;
    return CELL_OK;
}

s32 cellSpursTasksetAttributeSetName(CellSpursTasksetAttribute* attr,
                                      const char* name)
{
    (void)name;
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    return CELL_OK;
}

/* =========================================================================
 * Task
 * =====================================================================*/

/* Real SDK ABI (verified against RPCS3 cellSpurs.cpp:370):
 *   cellSpursCreateTask(taskset, taskId, elf, context, sizeContext,
 *                       CellSpursTaskLsPattern* lsPattern,
 *                       CellSpursTaskArgument*  argument)
 * -- SEVEN args (r3..r9), not six. The old 6-arg form treated r8 as an opaque
 * `attr` and never read r9 (the argument), so the task's 16-byte work-descriptor
 * argument was dropped and TaskInfo.args stayed 0. LBP's audio task DMAs its work
 * from an EA computed out of r3 = that argument (spu_0003 task main @0x17e70:
 * `wrch $ch18, f(r3.word3)`), so a zero argument makes it GET from EA 0 and
 * stall. lsPattern/argument arrive as guest EAs (generic adapter forwards r3..r10). */
static s32 spurs_create_task(CellSpursTaskset*, CellSpursTaskId*, void*, void*, u32, u32, u32, u32);
/* A refused CreateTask leaves the caller waiting for work that never starts
 * if it does not check the result, so say so, and whether the taskset was
 * ever registered (a creation that ran out of workload slots, say). */
static void spurs_report_task_refused(u32 taskset_ea, s32 rc)
{
    static int s_n = 0;
    if (s_n >= 16) return;
    s_n++;
    int live = 0;
    if (spurs_guest_range_valid(taskset_ea, CSTS_TASKINFO)) {
        u32 wid = vm_read32(taskset_ea + CSTS_WID);
        AcquireSRWLockExclusive(&s_workload_registry_lock);
        live = wid < CELL_SPURS_MAX_WORKLOAD && s_workloads[wid].in_use &&
               s_workloads[wid].is_taskset && s_workloads[wid].data == taskset_ea;
        ReleaseSRWLockExclusive(&s_workload_registry_lock);
    }
    fprintf(stderr, "[cellSpurs] CreateTask on taskset 0x%08X refused rc=0x%08X%s\n", taskset_ea,
            (u32)rc, live ? "" : " (the taskset has no live workload)");
    fflush(stderr);
}
static s32 spurs_create_task_admitted(CellSpursTaskset* taskset, CellSpursTaskId* taskId,
                                       void* elf, void* context, u32 sizeContext,
                                       u32 lsPattern_ea, u32 argument_ea,
                                       u32 exit_container_ea)
{
    uint64_t address=(uintptr_t)taskset;
    /* A wide invalid EA must not alias a tracked 32-bit generation. */
    if (address>UINT32_MAX) return TASKSET2_ERROR(0x0D);
    int admission=spu_taskset_lifecycle_enter((u32)address);
    if (admission<0) return TASKSET2_ERROR(0x0F);
    s32 rc=spurs_create_task(taskset,taskId,elf,context,sizeContext,lsPattern_ea,argument_ea,exit_container_ea);
    if (admission>0) spu_taskset_lifecycle_leave((u32)address);
    if (rc) spurs_report_task_refused((u32)address, rc);
    return rc;
}

s32 cellSpursCreateTask(CellSpursTaskset* taskset, CellSpursTaskId* taskId,
                        void* elf, void* context, u32 sizeContext,
                        u32 lsPattern_ea, u32 argument_ea)
{
    return spurs_create_task_admitted(taskset,taskId,elf,context,sizeContext,
                                      lsPattern_ea,argument_ea,0);
}

static s32 spurs_create_task(CellSpursTaskset* taskset, CellSpursTaskId* taskId,
                              void* elf, void* context, u32 sizeContext,
                              u32 lsPattern_ea, u32 argument_ea,
                              u32 exit_container_ea)
{
    (void)context; (void)sizeContext;
    u32 bound_taskset_ea = (u32)(uintptr_t)taskset;
    if (exit_container_ea) {
        if (!bound_taskset_ea) return (s32)0x80410911u;
        if (exit_container_ea & 127u) return (s32)0x80410910u;
        if (!spurs_guest_range_valid(bound_taskset_ea, CSTS_SIZE_FIELD + 4u))
            return (s32)0x8041090Du;
        if (vm_read32(bound_taskset_ea + CSTS_SIZE_FIELD) < 0x2900u)
            return (s32)0x80410909u; /* extended taskset required */
        if (!spurs_guest_range_valid(bound_taskset_ea, 0x2900u) ||
            !spurs_guest_range_valid(exit_container_ea, 128u))
            return (s32)0x8041090Du;
    }


    /* Read the 16-byte CellSpursTaskArgument + optional LS pattern from guest mem. */
    uint32_t task_arg[4] = {0,0,0,0};
    uint32_t task_lsp[4] = {0,0,0,0};
    if (argument_ea)  for (int _i=0;_i<4;_i++) task_arg[_i] = vm_read32(argument_ea + _i*4);
    if (lsPattern_ea) for (int _i=0;_i<4;_i++) task_lsp[_i] = vm_read32(lsPattern_ea + _i*4);

    /* Capture guest EAs BEFORE host translation (the real BE taskset builder + the
     * SPU DMA use guest EAs). */
    uint32_t taskset_ea = (uint32_t)(uintptr_t)taskset;
    uint32_t elf_ea     = (uint32_t)(uintptr_t)elf;
    uint32_t context_ea = (uint32_t)(uintptr_t)context;

    /* taskId/taskset are guest EAs; translate before deref. elf/context stay
     * guest EAs (handled below — elf is translated for load, context kept EA). */
    taskset = GUEST_PTR(taskset, CellSpursTaskset*);
    CellSpursTaskId* taskId_h = GUEST_PTR(taskId, CellSpursTaskId*);

    if (!taskset) {
        fprintf(stderr, "[cellSpurs] CreateTask REJECT null taskset (elf=0x%08X)\n", elf_ea);
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    }

    if (!g_ydkj_real_taskset_ea) { /* real-BE init flag (native ->initialized clobbered by BE layout) */
        fprintf(stderr, "[cellSpurs] CreateTask REJECT no-init (taskset=0x%08X elf=0x%08X)\n",
                taskset_ea, elf_ea);
        return CELL_SPURS_TASK_ERROR_STAT;
    }

    /* Find a free task slot IN THIS TASKSET: the first task id whose bit in the
     * taskset's enabled bitset (+0x30, 128 bits, task 0 = MSB) is clear. Task
     * exit clears that bit (spu_taskset_task_exited), so ids recycle the way
     * real SPURS recycles them. The old scan of the global s_tasks[] never
     * freed a slot unless the task was joined; Havok creates a task per step
     * and never joins, so after 128 steps CreateTask failed and the physics
     * step waited forever for a task that was never started.
     * ponytail: s_tasks[] is shared by every taskset and now only records the
     * last task per slot id -- enough for JoinTask2's lookup; key it by
     * (taskset, id) if a title joins tasks in two tasksets at once. */
    /* The search and the enabled bit are one atomic step: a task exiting between
     * a plain read and the later bit set got its enabled bit back with no task
     * behind it, so cellSpursJoinTask2 on that id never returned. */
    u32 free_slot = spurs_taskset_take_slot(taskset_ea, CELL_SPURS_MAX_TASK);
    if (free_slot < CELL_SPURS_MAX_TASK) {
        u32 i = free_slot;
        {
            s_tasks[i].in_use = 1;
            s_tasks[i].id = s_next_task_id++;
            s_tasks[i].active = 1;
            s_tasks[i].completed = 0;
            s_tasks[i].exitCode = 0;
            s_tasks[i].entryPoint = elf;

            /* The guest reads this out-param BIG-ENDIAN, and a native store
             * put it in host order: task 1 came back to the game as 0x01000000,
             * which it then handed to _cellSpursSendSignal. No task by that id
             * exists, the signal was dropped, and the SPU task sat in
             * WAIT_SIGNAL while the PPU waited on the event flag it would have
             * set -- a two-sided deadlock from one missing byte swap.
             *
             * Hand back the SLOT INDEX, not the global counter: `i` is what
             * spurs_taskset_add_task() sets as the taskset's bitset bit and
             * what spu_taskset_signal_task() looks up, so the id the guest
             * signals with has to be the same number. */
            if (taskId) vm_write32((u32)(uintptr_t)taskId, i);
            (void)taskId_h;

            /* Register the task in the REAL BE taskset: writes task_info[slot]
             * (args/elf/context/ls_pattern) + sets enabled+ready bits so the PM's
             * SELECT_TASK picks it. Slot index i = the SPURS taskId (bitset bit). */
            { extern void spu_taskset_mark_running(uint32_t, uint32_t);
              spu_taskset_mark_running(taskset_ea, i); }
            { extern void spu_taskset2_set_exit(uint32_t, uint32_t, int, uint32_t);
              spu_taskset2_set_exit(taskset_ea, i, 0, 0); }   /* fresh entry for a recycled id */
            /* Bind before publishing ready/enabled or dispatching a worker.
             * Preserve an authentic helper descriptor when one is installed.
             * A zero descriptor deliberately leaves terminal publication
             * unsupported; adapter rc==0 cannot supply a guest exit result. */
            if (exit_container_ea) {
                u32 record_ea = taskset_ea + 0x1980u + i * 16u;
                vm_write64(record_ea, vm_read64(taskset_ea + 0x1900u));
                vm_write64(record_ea + 8u, (u64)exit_container_ea);
                vm_write32(exit_container_ea + 0x20u, 1u);
                vm_write64(exit_container_ea + 0x50u, (u64)taskset_ea);
                vm_write8(exit_container_ea + 0x39u, (u8)i);
            }
            spurs_taskset_add_task(taskset_ea, i, (uint64_t)(elf_ea | (exit_container_ea ? 1u : 0u)),
                                   (uint64_t)context_ea, task_arg, task_lsp);
            if (exit_container_ea) {
                /* Successful task publication makes the container available
                 * for retrieval (bit 2). This is submission, not completion.
                 * CAS the flags+semaphore word just as a guest publisher does,
                 * preserving concurrent terminal/result flags and waiter data. */
                ppu_context reserve = {0};
                u64 flags_and_semaphore;
                do {
                    flags_and_semaphore = ppu_ldarx(&reserve, exit_container_ea + 0x20u);
                } while (!ppu_stdcx(&reserve, exit_container_ea + 0x20u,
                                     flags_and_semaphore | (2ull << 32)));
            }
            /* Bridge to the image-22 dispatch so build_context uses this taskset+task. */
            g_ydkj_real_taskset_ea = taskset_ea;
            g_ydkj_real_taskid     = i;

            if (ps3_log_verbose()) {
                printf("[cellSpurs] CreateTask(id=%u, entry=%p, arg=%08X %08X %08X %08X"
                       " ctx=0x%08X lsp=%08X %08X %08X %08X)\n",
                       s_tasks[i].id, elf, task_arg[0], task_arg[1], task_arg[2], task_arg[3],
                       context_ea, task_lsp[0], task_lsp[1], task_lsp[2], task_lsp[3]);
            }

            /* One-shot: dump the memory the task argument points at, to find the
             * pointer that reads back 0 (the task GETs from EA 0 -> some field of
             * its work descriptor is null in our run). Each of the 4 arg words that
             * looks like a valid guest EA gets 64 bytes dumped as BE u32s. */
            if (getenv("SPURS_TASKSET_TRACE")) {
                for (int a = 0; a < 4; a++) {
                    uint32_t p = task_arg[a];
                    if (p < 0x10000 || p >= 0x50000000u) continue;   /* not a plausible EA */
                    fprintf(stderr, "[argdump] arg[%d]=0x%08X ->", a, p);
                    for (int o = 0; o < 64; o += 4)
                        fprintf(stderr, " %08X", vm_read32(p + o));
                    fprintf(stderr, "\n");
                }
                /* Full heap object (arg[2], the audio engine object): the count the
                 * PPU validated is at +0xC8 (16-aligned, <=0x160 = stream count); the
                 * task's per-stream buffer pointers live at +0x124 (=arg[1]). Dump
                 * +0x00..+0x160 so we can see: 0 streams (task should yield) vs N
                 * streams with null data buffers (fill gap). */
                uint32_t ho = task_arg[2];
                if (ho >= 0x10000 && ho < 0x50000000u) {
                    fprintf(stderr, "[heapobj] 0x%08X count@+0xC8=0x%08X\n", ho, vm_read32(ho + 0xC8));
                    for (int o = 0; o < 0x160; o += 16)
                        fprintf(stderr, "  +%03X: %08X %08X %08X %08X\n", o,
                                vm_read32(ho+o), vm_read32(ho+o+4), vm_read32(ho+o+8), vm_read32(ho+o+12));
                }
                /* The descriptor block the SPU task actually DMAs + reads its buffer
                 * pointers from: v10[336..] at v10+1344 = arg[3]-64 (arg[3]=v10+1408).
                 * v10[344]=a1[141], v10[345]=a1[140] (the FMOD DSP buffers). If those
                 * words are 0 here, they are the null source (task GETs from EA 0). */
                uint32_t d = task_arg[3];
                if (d >= 0x10040 && d < 0x50000000u) {
                    uint32_t db = d - 64;   /* 0x0094F6C0 = v10+1344 */
                    fprintf(stderr, "[descblk] v10+1344=0x%08X (a1[141]@+0x20, a1[140]@+0x24):\n", db);
                    for (int o = 0; o < 0x40; o += 16)
                        fprintf(stderr, "  +%02X: %08X %08X %08X %08X\n", o,
                                vm_read32(db+o), vm_read32(db+o+4), vm_read32(db+o+8), vm_read32(db+o+12));
                }
                /* a1 (the FMOD object) = taskId_ea - 628 (sub_48420C passes the taskId
                 * out-param as (_DWORD)a1+628 for task 0). a1[140]/a1[141] (= a1+0x230/
                 * +0x234) are the null DSP-buffer fields. Log the EAs so the next run
                 * can YDKJ_WWATCH=<a1+0x230> to catch who should write it (or prove no
                 * one does). Only for task 0 (offset 628); task 1 uses +688. */
                uint32_t a1 = (uint32_t)(uintptr_t)taskId - 628u;
                if (a1 < 0x50000000u)
                    fprintf(stderr, "[a1obj] a1=0x%08X  a1+0x230(dsp0)=0x%08X val=0x%08X  "
                            "a1+0x234(dsp1)=0x%08X val=0x%08X\n", a1,
                            a1+0x230, vm_read32(a1+0x230), a1+0x234, vm_read32(a1+0x234));
                fflush(stderr);
            }

            /* Run the task's SPU program if a lifted build is registered for it.
             * The registry maps the task ELF (by content fingerprint) to its
             * pre-lifted native entry; dispatch loads the ELF into a local store
             * and runs it with the task arg in r3. INERT until the title
             * registers its lifted SPU set: an unregistered image MISSes and
             * returns 0, preserving the prior "track only" behaviour.
             *
             * NOTE: dispatch is synchronous (runs to completion inline). That
             * suits create+join task patterns; a workload/taskset whose SPU job
             * waits on concurrent PPU-side signals will want the async lv2
             * SPU-thread path instead — wired when a title exercises it. */
            if (elf) {
                /* elf/context are guest effective addresses; translate the image
                 * pointer to host memory for fingerprint+load, but keep context
                 * as the guest EA (the SPU job's DMA uses guest EAs / r3). */
                const uint8_t* host_elf = GUEST_PTR(elf, const uint8_t*);
                size_t sz = spu_elf_image_size(host_elf, 2u * 1024 * 1024);
                if (sz)
                    /* Async: SPURS tasks are persistent workers — running them
                     * inline would block this PPU thread forever (deadlock). */
                    spu_workload_dispatch_async(host_elf, (uint32_t)sz,
                                                (uint32_t)(uintptr_t)context);
            }
            return CELL_OK;
        }
    }

    fprintf(stderr, "[cellSpurs] CreateTask: taskset 0x%08X has no free task id (all 128 enabled)\n",
            taskset_ea);
    return CELL_SPURS_TASK_ERROR_NOMEM;
}

/* The SDK's versioned task-attribute initializer. ABI (8 GPR args):
 *   r3=attr r4=revision r5=sdkVersion r6=eaElf r7=eaContext r8=sizeContext
 *   r9=lsPattern r10=argument
 * Stash the task ELF EA + context so cellSpursCreateTaskWithAttribute can
 * dispatch the SPU job. */
s32 _cellSpursTaskAttributeInitialize(CellSpursTaskAttribute* attr, u32 revision,
                                      u32 sdkVersion, u64 eaElf, u64 eaContext,
                                      u32 sizeContext, const void* lsPattern,
                                      const void* argument)
{
    (void)sdkVersion;
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursTaskAttribute*);
    memset(attr, 0, sizeof(CellSpursTaskAttribute));
    attr->revision    = revision;
    attr->sizeContext = sizeContext;
    attr->eaContext   = eaContext;
    attr->eaElf       = eaElf;
    /* lsPattern/argument are guest EAs of 16-byte blocks; carry them so
     * CreateTaskWithAttribute writes them into the TaskInfo. The SPU task
     * library refuses blocking waits for a task whose argument is zero or
     * whose lsPattern doesn't cover its stack (0x8041090F). */
    attr->lsPattern_ea = (u32)(uintptr_t)lsPattern;
    attr->argument_ea  = (u32)(uintptr_t)argument;

    /* SPURS_TASKATTR_R8: some callers use a SIX-argument form, passing only
     * r3..r8 -- r9/r10 then hold caller leftovers, not arguments. YDKJ is one:
     * func_00331DA4 sets r3..r8 and nothing else, so our 8-parameter prototype
     * reads lsPattern=r9 (a size, 0x0003D400) and argument=r10 (0x2E, the ASCII
     * terminator its hex-string parser stopped on). r8 is the real 16-byte
     * CellSpursTaskArgument -- proven by its contents matching the quadword the
     * SPU task later receives in r3. A zero/garbage argument makes the SPU task
     * library refuse every blocking wait (0x8041090F), which is exactly how the
     * CRI tasks end up parked in WAIT_SIGNAL forever.
     * CONFIRMED by a second, independently lifted title: Jackbox Party Pack
     * calls the same NID with the same shape -- r3=attr, r4=1, r5=0x00330000,
     * r6=eaElf, r7=sp+0x180, r8=sp+0x170 (two adjacent 16-byte blocks), and
     * r9/r10 never written. Two unrelated callers agreeing settles it, so this
     * is now the default; SPURS_TASKATTR_LEGACY=1 restores the old 8-arg read. */
    { static int s_r8 = -1;
      if (s_r8 < 0) s_r8 = getenv("SPURS_TASKATTR_LEGACY") ? 0 : 1;
      if (s_r8) {
          attr->argument_ea  = (u32)sizeContext;   /* r8 */
          attr->lsPattern_ea = 0;                  /* r9 was a leftover */
          if (ps3_log_verbose()) {
              printf("[cellSpurs] TaskAttr R8-form: argument_ea=0x%08X (was 0x%08X)\n",
                     attr->argument_ea, (u32)(uintptr_t)argument);
          }
      } }
    /* SPURS_TASKATTR_DESC: a THIRD caller shape, found in Saints Row 2. Its
     * taskset builder (func_009F56E0) does not pass eaContext/sizeContext/
     * lsPattern as separate arguments at all -- r7 points at a 3-word
     * DESCRIPTOR it fills immediately before the call, and r8 is the argument:
     *
     *   009F58D0  addi r7, r1, 128     ; r7 = sp+0x80  -> the descriptor
     *   009F58D4  addi r8, r1, 176     ; r8 = sp+0xB0  -> CellSpursTaskArgument
     *   009F58E8  stw  r9,  0x80(r1)   ;   [0] context EA
     *   009F58EC  stw  r11, 0x84(r1)   ;   [1] context size, straight out of
     *                                  ;       cellSpursTaskGetContextSaveAreaSize
     *   009F58F0  stw  r25, 0x88(r1)   ;   [2] CellSpursTaskLsPattern*
     *
     * Read the 8-argument way, sizeContext comes out as r8 -- a STACK ADDRESS,
     * not a size (the log shows szctx=267382952 = 0x0FEFF0A8) -- and lsPattern
     * comes out of r9, which this caller never sets, so it is 0. Those are
     * exactly the conditions the SPU task library refuses to run a blocking
     * task under, and the tasks then park in WAIT_SIGNAL forever doing 0 ms of
     * work apiece, which is the symptom this title shows. Off by default: the
     * R8-form above is right for YDKJ and Jackbox and they are unaffected. */
    { static int s_desc = -1;
      if (s_desc < 0) s_desc = getenv("SPURS_TASKATTR_DESC") ? 1 : 0;
      if (s_desc) {
          uint32_t d = (uint32_t)eaContext;          /* r7 */
          attr->eaContext    = vm_read32(d + 0);
          attr->sizeContext  = vm_read32(d + 4);
          attr->lsPattern_ea = vm_read32(d + 8);
          attr->argument_ea  = (u32)sizeContext;     /* r8 */
          printf("[cellSpurs] TaskAttr DESC-form: desc=0x%08X -> ctx=0x%08X size=%u lsp=0x%08X arg=0x%08X\n",
                 d, (u32)attr->eaContext, attr->sizeContext,
                 attr->lsPattern_ea, attr->argument_ea);
      } }
    if (ps3_log_verbose()) {
        printf("[cellSpurs] _TaskAttributeInitialize(eaElf=0x%08X ctx=0x%08X szctx=%u lsp=0x%08X arg=0x%08X)\n",
               (u32)eaElf, (u32)eaContext, sizeContext,
               attr->lsPattern_ea, attr->argument_ea);
    }
    return CELL_OK;
}

/* Create a task from a pre-initialized attribute (carries ELF EA + context).
 * Forwards to cellSpursCreateTask, which translates taskset/taskId and runs the
 * SPU image through spu_workload_dispatch. */
s32 cellSpursCreateTaskWithAttribute(CellSpursTaskset* taskset,
                                     CellSpursTaskId* taskId,
                                     CellSpursTaskAttribute* attr)
{
    u32 attr_ea = (u32)(uintptr_t)attr;
    if (!attr_ea) return (s32)0x80410911u;
    if (attr_ea & 7u) return (s32)0x80410910u;
    if (!spurs_guest_range_valid(attr_ea, sizeof(*attr))) return (s32)0x8041090Du;
    CellSpursTaskAttribute* attr_h = GUEST_PTR(attr, CellSpursTaskAttribute*);
    /* Dump the raw attribute: our struct doesn't model lsPattern/argument, and
     * a wait-capable task NEEDS its context size + ls pattern carried through
     * (a no-context task may not block -- SPU task-lib waits then fail with
     * ERROR_STAT). Learn the real field offsets from the bytes. */
    { uint32_t aea = (uint32_t)(uintptr_t)attr;
      static int _n = 0; if (PS3_LOG_FIRST(_n, 6)) {
        fprintf(stderr, "[cellSpurs] CreateTaskWithAttr attr=0x%08X raw:", aea);
        for (int o = 0; o < 0x40; o += 4) fprintf(stderr, " %08X", vm_read32(aea + o));
        fprintf(stderr, "\n"); } }
    /* taskset/taskId forwarded raw (callee translates); elf/context are guest
     * EAs, as are lsPattern/argument (stored by _cellSpursTaskAttributeInitialize;
     * dropping them left the TaskInfo with a zero argument + zero lsPattern and
     * the SPU task library then refuses every blocking wait with 0x8041090F --
     * LBP's binkspu movie-IO task spun forever on that). */
    return spurs_create_task_admitted(taskset, taskId,
                               (void*)(uintptr_t)(u32)attr_h->eaElf,
                               (void*)(uintptr_t)(u32)attr_h->eaContext,
                               attr_h->sizeContext,
                               attr_h->lsPattern_ea, attr_h->argument_ea,
                               (u32)vm_read64(attr_ea + 0x40u));
}

/* Versioned host-layout attribute initialization restores the base guest size. */
s32 _cellSpursTasksetAttributeInitialize(CellSpursTasksetAttribute* attr,
                                         u32 revision, u32 sdkVersion, u64 argTaskset,
                                         u64 priority, u32 maxContention)
{
    (void)sdkVersion; (void)argTaskset; (void)priority; (void)maxContention;
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursTasksetAttribute*);
    memset(attr, 0, sizeof(CellSpursTasksetAttribute));
    attr->revision = revision ? revision : 1;
    attr->tasksetSize = CSTS_STRUCT_END;
    printf("[cellSpurs] _TasksetAttributeInitialize(rev=%u)\n", revision);
    return CELL_OK;
}

s32 cellSpursJoinTask(CellSpursTaskset* taskset, CellSpursTaskId taskId,
                      s32* exitCode)
{
    (void)taskset;
    s32* exitCode_h = GUEST_PTR(exitCode, s32*);

    printf("[cellSpurs] JoinTask(id=%u)\n", taskId);

    /* Find the task and mark as completed */
    for (u32 i = 0; i < CELL_SPURS_MAX_TASK; i++) {
        if (s_tasks[i].in_use && s_tasks[i].id == taskId) {
            s_tasks[i].completed = 1;
            s_tasks[i].active = 0;
            if (exitCode_h)
                *exitCode_h = s_tasks[i].exitCode;
            s_tasks[i].in_use = 0;
            return CELL_OK;
        }
    }

    return CELL_SPURS_TASK_ERROR_SRCH;
}

s32 cellSpursSendSignal(CellSpursTaskset* taskset, CellSpursTaskId taskId)
{
    /* Capture the guest taskset EA before host translation -- the WAIT_SIGNAL
     * waiter (spu_taskset_wait_signal) keys on the guest EA + taskId. */
    uint32_t taskset_ea = (uint32_t)(uintptr_t)taskset;

    printf("[cellSpurs] SendSignal(taskset=0x%08X id=%u)\n", taskset_ea, taskId);

    /* Deliver the signal for real: set the task's bit in the guest taskset's
     * SIGNALLED bitset and wake its blocked host thread. (Was a documented
     * no-op from the pre-SPU-execution era -- a dropped signal deadlocked any
     * task parked in WAIT_SIGNAL waiting for it.) */
    if (taskset_ea) spu_taskset_signal_task(taskset_ea, taskId);
    return CELL_OK;
}

s32 cellSpursTaskAttributeInitialize(CellSpursTaskAttribute* attr)
{
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursTaskAttribute*);
    memset(attr, 0, sizeof(CellSpursTaskAttribute));
    attr->revision = 1;
    return CELL_OK;
}

s32 cellSpursTaskAttributeSetExitCodeContainer(CellSpursTaskAttribute* attr,
                                               CellSpursTaskExitCode* exitCode)
{
    u32 attr_ea = (u32)(uintptr_t)attr;
    u32 container_ea = (u32)(uintptr_t)exitCode;
    if (!attr_ea || !container_ea) return (s32)0x80410911u;
    if ((attr_ea & 7u) || (container_ea & 127u)) return (s32)0x80410910u;
    if (!spurs_guest_range_valid(attr_ea, sizeof(*attr))) return (s32)0x8041090Du;
    const CellSpursTaskAttribute* attr_h = GUEST_PTR(attr, const CellSpursTaskAttribute*);
    if (attr_h->revision != 1u) return (s32)0x80410902u;
    if (!spurs_guest_range_valid(container_ea, 128u)) return (s32)0x8041090Du;
    vm_write64(attr_ea + 0x40u, (u64)container_ea);
    return CELL_OK;
}


/* NID: 0x34552FA6. Initialization only; task attachment and completion are
 * separate APIs. Use the firmware's task-domain errors here rather than the
 * legacy module-wide error aliases in cellSpurs.h. */
s32 cellSpursTaskExitCodeInitialize(CellSpursTaskExitCode* exitCode)
{
    u32 ea = (u32)(uintptr_t)exitCode;
    if (!ea) return (s32)0x80410911u;
    if (ea & 0x7Fu) return (s32)0x80410910u;

    /* A zero size denotes the existing fully backed 32-bit VM convention.
     * Native-VA ports may have a null base with a nonzero mapped size. Check
     * before forming a host address, so malformed EAs cannot wrap or write
     * outside a bounded arena. FAULT is a host-backing safety failure. */
    extern u32 ppu_vm_size;
    u64 end = (u64)ea + 0x80u;
    uintptr_t base = (uintptr_t)vm_base;
    if ((!vm_base && !ppu_vm_size) ||
        end > 0x100000000ull ||
        (ppu_vm_size && end > ppu_vm_size) ||
        base > UINTPTR_MAX - ea || base + ea > UINTPTR_MAX - 0x7Fu)
        return (s32)0x8041090Du;

    memset((void*)(base + ea), 0, 0x80u);
    return CELL_OK;
}

/* =========================================================================
 * Workload
 * =====================================================================*/

s32 cellSpursAddWorkload(CellSpurs* spurs, CellSpursWorkloadId* wid,
                         const void* pm, u32 sizePm, u64 data,
                         const u8* priority, u32 minContention,
                         u32 maxContention)
{
    if (!spurs || !wid)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    /* spurs/wid/priority are guest EAs; pm stays a guest EA (it's the SPU
     * program address consumed later by the workload dispatch). */
    uint32_t spurs_ea = (uint32_t)(uintptr_t)spurs;
    struct SpursInst* si;
    s32 lock_rc = spurs_api_lock(spurs_ea, &si);
    if (lock_rc) return lock_rc;
    const u8* priority_h = GUEST_PTR(priority, const u8*);


    for (u32 i = 0; i < CELL_SPURS_MAX_WORKLOAD; i++) {
        if (!s_workloads[i].in_use) {
            s_workloads[i].is_taskset = 0;
            s_workloads[i].join_releases = 0;
            spurs_scheduler_forget(i);
            si->idle[i] = 0;
            spu_coh_write_begin(spurs_ea, 0x80);
            spu_coh_host_rmw_mark(spurs_ea, 0x80);
            vm_base[spurs_ea + SPURS_WKL_READY1 + i] = 0;
            vm_base[spurs_ea + SPURS_WKL_CURCONT + i] = 0;
            ef_w16(spurs_ea + SPURS_WKL_SIGNAL1,
                   (u16)(vm_read16(spurs_ea + SPURS_WKL_SIGNAL1) & ~(0x8000u >> i)));
            ef_line_end(spurs_ea);
            s_workloads[i].in_use = 1;
            s_workloads[i].pm = pm;
            s_workloads[i].sizePm = sizePm;
            s_workloads[i].data = data;
            s_workloads[i].spurs_ea = spurs_ea;
            s_workloads[i].minContention = minContention;
            s_workloads[i].maxContention = maxContention;
            s_workloads[i].readyCount = 0;

            if (priority_h)
                memcpy(s_workloads[i].priority, priority_h, CELL_SPURS_MAX_SPU);
            else
                memset(s_workloads[i].priority, 1, CELL_SPURS_MAX_SPU);

            /* Publish the workload in the REAL BE instance so the game's
             * inlined kernel protocol (readyCount stores, signal bits, state
             * reads) and the policy module's own instance DMAs see it. */
            u32 info = spurs_ea + SPURS_WKL_INFO1 + i * SPURS_WKL_INFO_SZ;
            vm_write64(info + 0x00, (u64)(uintptr_t)pm);        /* addr */
            vm_write64(info + 0x08, data);                       /* arg  */
            vm_write32(info + 0x10, sizePm);                     /* size */
            vm_write32(info + 0x14, i << 24);                    /* uniqueId */
            for (int b = 0; b < 8; b++)
                *(vm_base + info + 0x18 + b) = priority_h ? priority_h[b] : 1;
            *(vm_base + spurs_ea + SPURS_WKL_STATE1  + i) = 2;   /* runnable */
            *(vm_base + spurs_ea + SPURS_WKL_MINCONT + i) = (u8)(minContention ? minContention : 1);
            *(vm_base + spurs_ea + SPURS_WKL_MAXCONT + i) = (u8)(maxContention ? maxContention : 1);
            vm_write32(spurs_ea + SPURS_WKL_ENABLED,
                       vm_read32(spurs_ea + SPURS_WKL_ENABLED) | (0x80000000u >> i));
            *(vm_base + spurs_ea + SPURS_SYSSRV_MSG) = 0xFF;

            /* wid out-param is guest BE */
            vm_write32((u32)(uintptr_t)wid, i);
            printf("[cellSpurs] AddWorkload(wid=%u, pm=%p, size=%u)\n",
                   i, pm, sizePm);
            spurs_api_unlock(si);
            return CELL_OK;
        }
    }

    spurs_report_full_table("AddWorkload", (u32)data);
    spurs_api_unlock(si);
    return CELL_SPURS_CORE_ERROR_NOMEM;
}

/* Real (BE) CellSpursWorkloadAttribute offsets (libspurs layout; the game's
 * inlined SDK code writes the struct directly in guest memory, so it must be
 * read back big-endian at these offsets -- never through a native host struct
 * (see the BIG-ENDIAN WARNING in spurs_taskset.h). */
enum {
    WKATTR_REVISION   = 0x00,   /* be u32 */
    WKATTR_SDKVERSION = 0x04,   /* be u32 */
    WKATTR_PM         = 0x08,   /* be u32: policy-module image EA */
    WKATTR_SIZE       = 0x0C,   /* be u32: policy-module size */
    WKATTR_DATA       = 0x10,   /* be u64: workload data (jobchain/queue EA) */
    WKATTR_PRIORITY   = 0x18,   /* u8[8] */
    WKATTR_MIN_CONT   = 0x20,   /* be u32 */
    WKATTR_MAX_CONT   = 0x24,   /* be u32 */
    WKATTR_NAME_CLASS = 0x28,   /* be u32: char* EA */
    WKATTR_NAME_INST  = 0x2C,   /* be u32: char* EA */
    WKATTR_HOOK       = 0x30,   /* be u32 */
    WKATTR_HOOK_ARG   = 0x34,   /* be u32 */
};

static volatile u32 s_pmwatch_ea = 0, s_pmwatch_sz = 0;
static DWORD WINAPI pm_write_watch(LPVOID unused)
{
    (void)unused;
    u32 ea = s_pmwatch_ea, sz = s_pmwatch_sz;
    u32 last_exe = vm_read32(ea + 0xAF4), last_hot = vm_read32(ea + 0x7E4); /* 0x14f4, 0x11e4 */
    for (int t = 0; t < 6000; t++) {          /* ~60s at 10ms */
        u32 exe = vm_read32(ea + 0xAF4), hot = vm_read32(ea + 0x7E4);
        if ((exe != last_exe && exe != 0) || (hot != last_hot && hot != 0xFFFFFFFFu)) {
            fprintf(stderr, "[pm-watch] PM ASSEMBLED at ~%dms: exe@0x14f4 %08X->%08X hot@0x11e4 %08X->%08X\n",
                    t * 10, last_exe, exe, last_hot, hot);
            FILE* pf = fopen("lbp_spu/pm_wwsjob_complete.bin", "wb");
            if (pf) { fwrite(vm_base + ea, 1, sz, pf); fclose(pf);
                fprintf(stderr, "[pm-watch] wrote lbp_spu/pm_wwsjob_complete.bin (0x%X bytes)\n", sz); }
            return 0;
        }
        Sleep(10);
    }
    fprintf(stderr, "[pm-watch] PM NEVER assembled in 60s (exe@0x14f4=%08X hot@0x11e4=%08X) "
            "-> assembly is HLE'd/external\n", vm_read32(ea + 0xAF4), vm_read32(ea + 0x7E4));
    return 0;
}

s32 cellSpursAddWorkloadWithAttribute(CellSpurs* spurs,
                                       CellSpursWorkloadId* wid,
                                       const CellSpursWorkloadAttribute* attr)
{
    if (!attr) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    uint32_t attr_ea = (uint32_t)(uintptr_t)attr;

    /* Decode the REAL BE attribute from guest memory. */
    u32 pm_ea = vm_read32(attr_ea + WKATTR_PM);
    u32 pm_sz = vm_read32(attr_ea + WKATTR_SIZE);
    u64 data  = vm_read64(attr_ea + WKATTR_DATA);
    u32 minc  = vm_read32(attr_ea + WKATTR_MIN_CONT);
    u32 maxc  = vm_read32(attr_ea + WKATTR_MAX_CONT);
    u32 nmcls = vm_read32(attr_ea + WKATTR_NAME_CLASS);
    u32 nmins = vm_read32(attr_ea + WKATTR_NAME_INST);

    {   /* Layout ground truth: dump the raw attr words for the first few calls
         * (if the decode above prints nonsense, these bytes are the arbiter). */
        static int _n = 0;
        if (_n < 3) {
            printf("[cellSpurs] AddWorkloadWA attr=0x%08X raw:", attr_ea);
            for (int o = 0; o < 0x40; o += 4) {
                if ((o & 15) == 0) printf("\n    +%02X:", o);
                printf(" %08X", vm_read32(attr_ea + o));
            }
            printf("\n");
        } else if (_n == 3) {
            printf("[cellSpurs] AddWorkloadWA raw dumps suppressed from here\n");
        }
        printf("[cellSpurs] AddWorkloadWA: pm=0x%08X size=%u data=0x%016llX minC=%u maxC=%u name=%s/%s\n",
               pm_ea, pm_sz, (unsigned long long)data, minc, maxc,
               nmcls ? (const char*)(vm_base + nmcls) : "-",
               nmins ? (const char*)(vm_base + nmins) : "-");
        if (_n == 0 && pm_ea && pm_ea < 0x10000000u) {
            printf("[cellSpurs] PM@0x%08X first 96B:", pm_ea);
            for (int o = 0; o < 96; o += 4) {
                if ((o & 15) == 0) printf("\n    +%02X:", o);
                printf(" %08X", vm_read32(pm_ea + o));
            }
            printf("\n");
        }
        /* PM-COMPLETENESS PROBE (SPURS_PM_DUMP): the wwsjob job-manager PM is
         * ASSEMBLED at runtime -- the embedded ELF (LS 0xA00) has zero HOLES at
         * LS 0xAEE..0x11B0 and the executeStage lives at LS 0x14f4, both filled
         * by SPURS setup. Report whether OUR runtime's PM has that code or the
         * holes, and (once) write the whole image out so we can re-lift it. */
        if (getenv("SPURS_PM_DUMP") && pm_ea && pm_sz >= 0x2200 && pm_sz <= 0x4000) {
            u32 exe = vm_read32(pm_ea + 0xAF4);          /* LS 0x14f4 executeStage */
            int zeros = 0; for (u32 o = 0xEE; o < 0x7B0; o += 4)
                if (vm_read32(pm_ea + o) == 0) zeros += 4;
            fprintf(stderr, "[pm-dump] wid-PM ea=0x%08X sz=0x%X exe@+0xAF4=%08X (want 24F880ED) "
                    "holeZeros=%d/1730 -> %s\n", pm_ea, pm_sz, exe, zeros,
                    (exe == 0x24F880EDu ? "COMPLETE (we assemble it)"
                                        : zeros > 1000 ? "HOLEY (assembly skipped)" : "PARTIAL"));
            static int _dumped = 0;
            if (!_dumped) { _dumped = 1;
                FILE* pf = fopen("lbp_spu/pm_wwsjob_runtime.bin", "wb");
                if (pf) { fwrite(vm_base + pm_ea, 1, pm_sz, pf); fclose(pf);
                    fprintf(stderr, "[pm-dump] wrote lbp_spu/pm_wwsjob_runtime.bin (0x%X bytes)\n", pm_sz); }
                /* WRITE-WATCH: spawn a poller that reports if/when the PM's
                 * placeholder hot-loop (LS 0x11e4, currently 0xFFFFFFFF) and
                 * executeStage (LS 0x14f4, currently 0) get real code written by
                 * PPU code at runtime -> tells us whether our recompiled game
                 * assembles the PM (dump it) or the assembly is HLE'd away. */
                s_pmwatch_ea = pm_ea; s_pmwatch_sz = pm_sz;
                CreateThread(NULL, 1u << 18, pm_write_watch, NULL, 0, NULL);
            }
        }
        _n++;
    }

    /* Forward the BE-decoded values (priority as guest EA of the 8-byte table). */
    return cellSpursAddWorkload(spurs, wid, (const void*)(uintptr_t)pm_ea,
                               pm_sz, data,
                               (const u8*)(uintptr_t)(attr_ea + WKATTR_PRIORITY),
                               minc, maxc);
}

/* The SDK-versioned workload-attribute initializer (the import the game links;
 * NID differs from the non-underscore inline wrapper). Args arrive raw in
 * r3..r10 plus the ninth stack argument decoded by the typed HLE bridge;
 * writes the REAL BE layout so AddWorkloadWithAttribute round-trips. */
s32 _cellSpursWorkloadAttributeInitialize(u64 attr_ea, u32 revision, u32 sdkVersion,
                                          u64 pm_ea, u32 size, u64 data,
                                          u64 prio_ea, u32 minContention,
                                          u32 maxContention)
{
    if (!attr_ea) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    vm_write32((u32)attr_ea + WKATTR_REVISION,   revision);
    vm_write32((u32)attr_ea + WKATTR_SDKVERSION, sdkVersion);
    vm_write32((u32)attr_ea + WKATTR_PM,         (u32)pm_ea);
    vm_write32((u32)attr_ea + WKATTR_SIZE,       size);
    vm_write64((u32)attr_ea + WKATTR_DATA,       data);
    for (int i = 0; i < 8; i++)
        *(vm_base + (u32)attr_ea + WKATTR_PRIORITY + i) =
            prio_ea ? *(vm_base + (u32)prio_ea + i) : 0;
    vm_write32((u32)attr_ea + WKATTR_MIN_CONT, minContention);
    vm_write32((u32)attr_ea + WKATTR_MAX_CONT, maxContention);
    vm_write32((u32)attr_ea + WKATTR_NAME_CLASS, 0);
    vm_write32((u32)attr_ea + WKATTR_NAME_INST,  0);
    vm_write32((u32)attr_ea + WKATTR_HOOK,     0);
    vm_write32((u32)attr_ea + WKATTR_HOOK_ARG, 0);
    printf("[cellSpurs] _WorkloadAttributeInitialize(attr=0x%08X pm=0x%08X size=%u data=0x%llX minC=%u)\n",
           (u32)attr_ea, (u32)pm_ea, size, (unsigned long long)data, minContention);
    return CELL_OK;
}

s32 cellSpursWorkloadAttributeSetName(u64 attr_ea, u64 nameClass_ea, u64 nameInstance_ea)
{
    if (!attr_ea) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    vm_write32((u32)attr_ea + WKATTR_NAME_CLASS, (u32)nameClass_ea);
    vm_write32((u32)attr_ea + WKATTR_NAME_INST,  (u32)nameInstance_ea);
    printf("[cellSpurs] WorkloadAttributeSetName(attr=0x%08X, \"%s\", \"%s\")\n",
           (u32)attr_ea,
           nameClass_ea ? (const char*)(vm_base + (u32)nameClass_ea) : "-",
           nameInstance_ea ? (const char*)(vm_base + (u32)nameInstance_ea) : "-");
    return CELL_OK;
}

static s32 spurs_remove_workload_locked(struct SpursInst* si, CellSpurs* spurs, u32 wid, int retired)
{
    if (!retired && (si->active[wid] || spurs_policy_release_workload(si->ea, wid))) {
        return CELL_SPURS_CORE_ERROR_BUSY;
    }
    uint64_t address = (uintptr_t)spurs;
    if (!spurs_flag_range(address)) { return CELL_SPURS_POLICY_MODULE_ERROR_FAULT; }
    u32 ea = (u32)address;
    if (s_workloads[wid].spurs_ea != ea) { return CELL_SPURS_CORE_ERROR_SRCH; }
    /* Release receiver ownership before making this workload unavailable.
     * Keep a nonowner's pending flag intact. Publish removal in guest state
     * too, otherwise the removed wid could immediately register again. */
    spu_coh_write_begin(ea, 0x100);   /* the flag line and the state line */
    spu_coh_reserve(NULL, ea);
    spu_coh_reserve(NULL, ea + 0x80);
    if (vm_base[ea + SPURS_WKL_FLAG_RECEIVER] == wid) {
        memset(vm_base + ea + SPURS_WKL_FLAG_VALUE, 0xFF, 4);
        vm_base[ea + SPURS_WKL_FLAG_RECEIVER] = 0xFF;
        spurs_flag_notify(ea, 1);
    }
    vm_base[ea + SPURS_WKL_ENABLED + (wid >> 3)] &= (u8)~(0x80u >> (wid & 7));
    vm_base[ea + SPURS_WKL_STATE1 + wid] = 0;
    spu_coh_notify_write(ea + 0x80);
    ppu_resv_break_store(ea + SPURS_WKL_ENABLED);
    ppu_resv_break_store(ea + SPURS_WKL_STATE1 + wid);
    s_workloads[wid].in_use = 0;
    spu_coh_write_end();
    spurs_scheduler_forget(wid);
    printf("[cellSpurs] RemoveWorkload(wid=%u)\n", wid);
    return CELL_OK;
}

s32 cellSpursRemoveWorkload(CellSpurs* spurs, CellSpursWorkloadId wid)
{
    if (!spurs) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (wid >= CELL_SPURS_MAX_WORKLOAD) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }

    rc = spurs_remove_workload_locked(si, spurs, wid, 0);
    spurs_api_unlock(si);
    return rc;
}

s32 cellSpursWorkloadAttributeInitialize(CellSpursWorkloadAttribute* attr,
                                         u32 revision, u32 sdkVersion,
                                         const void* pm, u32 sizePm,
                                         u64 data, const u8* priority,
                                         u32 minContention,
                                         u32 maxContention)
{
    if (!attr) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursWorkloadAttribute*);
    const u8* priority_h = GUEST_PTR(priority, const u8*);

    memset(attr, 0, sizeof(CellSpursWorkloadAttribute));
    attr->revision = revision;
    attr->sdkVersion = sdkVersion;
    attr->pm = (u64)(uintptr_t)pm;   /* pm kept as guest EA */
    attr->sizePm = sizePm;
    attr->data = data;
    attr->minContention = minContention;
    attr->maxContention = maxContention;

    if (priority_h)
        memcpy(attr->priority, priority_h, CELL_SPURS_MAX_SPU);

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * The SPURS "kernel": a coordinator plus the configured virtual-SPU workers.
 *
 * The game kicks work by storing a nonzero wklReadyCount1[wid] byte or a
 * wklSignal1 bit into the instance — mostly with INLINED atomics (LBP never
 * calls an API for it beyond cellSpursReadyCountStore). The kernel thread
 * polls those real BE fields, consumes one ready unit (decrement / clear the
 * signal bit, like the real kernel's dispatch), and runs the workload's
 * policy module to completion via spu_run_policy_module.
 * -----------------------------------------------------------------------*/
typedef struct {
    spu_lifted_entry_fn fn;
    int                 image_id;
    int                 resolved;   /* 0=not tried, 1=found, -1=missing */
    /* A registered native implementation chosen for this workload by
     * PS3RECOMP_SPURS_NATIVE_PM (spurs_native_pm.h); NULL = the lifted path. */
    const struct spurs_native_pm* native;
} WklPm;
static WklPm s_wkl_pm[CELL_SPURS_MAX_WORKLOAD];

static u32 spurs_inst_nspus(u32 ea)
{
    struct SpursInst* si = spurs_inst_find(ea);
    return si ? si->nspus : 0;
}

static WklPm* spurs_resolve_pm(u32 wid)
{
    WklPm* r = &s_wkl_pm[wid];
    if (r->resolved) return r->resolved > 0 ? r : NULL;
    SpursWorkload* w = &s_workloads[wid];
    uint64_t fp = spu_workload_fingerprint(vm_base + (uint32_t)(uintptr_t)w->pm,
                                           w->sizePm);
    r->fn = spu_workload_find_img(fp, &r->image_id);
    /* PS3RECOMP_SPURS_NATIVE_PM (read once, here, at the first resolution):
     * unset, the registry is never consulted. */
    r->native = spurs_native_pm_mode() != SPURS_NATIVE_PM_OFF
        ? spurs_native_pm_select_instance(wid, fp, vm_base + (uint32_t)(uintptr_t)w->pm, w->sizePm,
                                          w->spurs_ea, spurs_inst_nspus(w->spurs_ea)) : NULL;
    r->resolved = (r->fn || r->native) ? 1 : -1;
    if (!r->fn && r->native)
        printf("[cellSpurs] wid=%u PM not lifted (fp=0x%016llX): native only\n",
               wid, (unsigned long long)fp);
    else if (r->fn)
        printf("[cellSpurs] wid=%u PM resolved (fp=0x%016llX image=%d)\n",
               wid, (unsigned long long)fp, r->image_id);
    else {
        printf("[cellSpurs] wid=%u PM NOT LIFTED (fp=0x%016llX size=%u) -- workload will not run\n",
               wid, (unsigned long long)fp, w->sizePm);
        /* SPU_DUMP_MISS=<dir>: write the PM exactly as fingerprinted, like the
         * two miss paths in spu_workload.c. This path refused the workload
         * before either of those ran, so an unlifted PM was never captured. */
        const char* dir = getenv("SPU_DUMP_MISS");
        if (dir && *dir) {
            char path[512];
            snprintf(path, sizeof(path), "%s/spujob_%016llX_%u.bin",
                     dir, (unsigned long long)fp, w->sizePm);
            FILE* f = fopen(path, "wb");
            if (f) {
                fwrite(vm_base + (uint32_t)(uintptr_t)w->pm, 1, w->sizePm, f);
                fclose(f);
                printf("[cellSpurs] wid=%u PM dumped to %s\n", wid, path);
            }
        }
    }
    return r->resolved > 0 ? r : NULL;
}

/* PS3RECOMP_SPURS_DISPATCH_DIAG=<start s>:<seconds> (opt-in, off by default):
 * numbers-only record of why the kernel does or does not dispatch each
 * registered workload, and how each policy-module run ends, for <seconds>
 * starting <start s> after the first kernel pass. Per-workload state lines are
 * printed only when the observed tuple or the reason changes, and the whole
 * window is capped, so a busy kernel cannot flood the log. Timestamps are the
 * ftrace / critical-trace clock (ps3_ft_now) so the lines align with both.
 * Reading the guest bytes has no side effects; nothing here alters dispatch. */
static int spurs_ready_requests(u32 ea, u32 wid, u32 ready, u32 active, int target_mode);
enum { SPURS_DIAG_CAP = 400000 };
static int s_diag_read;
static uint64_t s_diag_t0, s_diag_from, s_diag_to;
static unsigned s_diag_lines;
static u32 s_diag_last[MAX_SPURS_INST][CELL_SPURS_MAX_WORKLOAD];
static int spurs_diag_active(void)
{
    if (!s_diag_read) {
        s_diag_read = 1;
        const char* e = getenv("PS3RECOMP_SPURS_DISPATCH_DIAG");
        double start = 0, secs = 0;
        s_diag_on = e && sscanf(e, "%lf:%lf", &start, &secs) == 2 && secs > 0;
        if (s_diag_on) {
            s_diag_t0 = ps3_ft_now();
            s_diag_from = s_diag_t0 + (uint64_t)(start * 1e9);
            s_diag_to = s_diag_from + (uint64_t)(secs * 1e9);
            fprintf(stderr, "[spurs-diag] window start_ns=%llu end_ns=%llu\n",
                    (unsigned long long)s_diag_from, (unsigned long long)s_diag_to);
        }
    }
    if (!s_diag_on) return 0;
    const uint64_t now = ps3_ft_now();
    return now >= s_diag_from && now < s_diag_to &&
           __atomic_load_n(&s_diag_lines, __ATOMIC_RELAXED) < SPURS_DIAG_CAP;
}
/* PS3RECOMP_SPURS_FLAG_GUARD=1 with the diagnostic window (Linux x86-64 only):
 * for the window, write-protect the host page holding instance 0's receiver
 * flag word, let each write through by single-stepping it, and report every
 * write that turns a non-zero flag word into zero: host instruction offset in
 * the executable (resolve offline), thread name and id. Most faults on that page
 * are the ready-count traffic; they are counted, not printed.
 * PS3RECOMP_SPURS_GUARD_EA=<hex EA> (with the window) guards that 128-byte region
 * instead and reports every word it changes: offset, old and new value, writer. */
#if defined(__linux__) && defined(__x86_64__)
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
extern char __executable_start;
enum { FG_REG_RIP = 16, FG_REG_EFL = 17 };   /* glibc x86-64 gregs indices */
static uintptr_t s_fg_page;
static const volatile uint8_t* s_fg_word;
static int s_fg_state;                          /* 0 off, 1 armed, 2 finished */
static struct sigaction s_fg_prev_segv, s_fg_prev_trap;
static __thread uint32_t t_fg_pre;
static const volatile uint8_t* s_fg_region;   /* PS3RECOMP_SPURS_GUARD_EA: 128-byte region, else NULL */
static __thread uint8_t t_fg_snap[128];
static __thread int t_fg_in_region;
static unsigned s_fg_region_lines;
static __thread uintptr_t t_fg_rip;
static __thread int t_fg_step;
static unsigned s_fg_faults, s_fg_zeroes;
static uint32_t fg_word(void)
{
    return (uint32_t)s_fg_word[0] << 24 | (uint32_t)s_fg_word[1] << 16 | (uint32_t)s_fg_word[2] << 8 | s_fg_word[3];
}
static void fg_chain(struct sigaction* prev, int sig, siginfo_t* si, void* uc)
{
    if (prev->sa_flags & SA_SIGINFO) { if (prev->sa_sigaction) prev->sa_sigaction(sig, si, uc); return; }
    if (prev->sa_handler == SIG_DFL || prev->sa_handler == SIG_IGN) { signal(sig, SIG_DFL); raise(sig); return; }
    prev->sa_handler(sig);
}
static void fg_segv(int sig, siginfo_t* si, void* ucv)
{
    const uintptr_t a = (uintptr_t)si->si_addr;
    if (s_fg_page && a >= s_fg_page && a < s_fg_page + 4096u) {
        ucontext_t* uc = (ucontext_t*)ucv;
        __atomic_fetch_add(&s_fg_faults, 1u, __ATOMIC_RELAXED);
        t_fg_pre = fg_word();
        t_fg_in_region = s_fg_region && a >= (uintptr_t)s_fg_region && a < (uintptr_t)s_fg_region + 128u;
        if (t_fg_in_region) memcpy(t_fg_snap, (const void*)s_fg_region, 128u);
        t_fg_rip = (uintptr_t)uc->uc_mcontext.gregs[FG_REG_RIP];
        t_fg_step = 1;
        mprotect((void*)s_fg_page, 4096u, PROT_READ | PROT_WRITE);
        uc->uc_mcontext.gregs[FG_REG_EFL] |= 0x100;
        return;
    }
    fg_chain(&s_fg_prev_segv, sig, si, ucv);
}
static void fg_trap(int sig, siginfo_t* si, void* ucv)
{
    if (!t_fg_step) { fg_chain(&s_fg_prev_trap, sig, si, ucv); return; }
    ucontext_t* uc = (ucontext_t*)ucv;
    t_fg_step = 0;
    uc->uc_mcontext.gregs[FG_REG_EFL] &= ~0x100;
    if (s_fg_region) {
        if (t_fg_in_region) {
            char name[17] = {0}; prctl(PR_GET_NAME, name, 0, 0, 0);
            struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
            for (unsigned o = 0; o < 128u; o += 4u) {
                const volatile uint8_t* q = s_fg_region + o;
                const uint32_t was = (uint32_t)t_fg_snap[o] << 24 | (uint32_t)t_fg_snap[o + 1] << 16 | (uint32_t)t_fg_snap[o + 2] << 8 | t_fg_snap[o + 3];
                const uint32_t is = (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3];
                if (was == is || __atomic_fetch_add(&s_fg_region_lines, 1u, __ATOMIC_RELAXED) >= 100000u) continue;
                char line[256];
                const int n = snprintf(line, sizeof line,
                    "[spurs-diag] t=%llu guard write off=0x%02X old=0x%08X new=0x%08X rip_off=0x%llX thread=%s tid=%ld\n",
                    (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec, o, was, is,
                    (unsigned long long)(t_fg_rip - (uintptr_t)&__executable_start), name, (long)syscall(SYS_gettid));
                if (n > 0) { ssize_t w = write(2, line, (size_t)n); (void)w; }
            }
        }
        if (__atomic_load_n(&s_fg_state, __ATOMIC_ACQUIRE) == 1) mprotect((void*)s_fg_page, 4096u, PROT_READ);
        return;
    }
    const uint32_t now = fg_word();
    if (t_fg_pre && !now && __atomic_fetch_add(&s_fg_zeroes, 1u, __ATOMIC_RELAXED) < 256u) {
        char name[17] = {0}, line[256];
        prctl(PR_GET_NAME, name, 0, 0, 0);
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        const int n = snprintf(line, sizeof line,
            "[spurs-diag] t=%llu guard zeroed flag word pre=0x%08X rip_off=0x%llX thread=%s tid=%ld\n",
            (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec, t_fg_pre,
            (unsigned long long)(t_fg_rip - (uintptr_t)&__executable_start), name, (long)syscall(SYS_gettid));
        if (n > 0) { ssize_t w = write(2, line, (size_t)n); (void)w; }
    }
    if (__atomic_load_n(&s_fg_state, __ATOMIC_ACQUIRE) == 1)
        mprotect((void*)s_fg_page, 4096u, PROT_READ);
}
static void spurs_diag_guard_tick(struct SpursInst* si, u32 ea, int active)
{
    if (si != &s_inst[0] || s_fg_state == 2) return;
    if (s_fg_state == 0 && active) {
        const char* e = getenv("PS3RECOMP_SPURS_FLAG_GUARD");
        const char* r = getenv("PS3RECOMP_SPURS_GUARD_EA");
        const u32 region = r && *r ? (u32)strtoul(r, 0, 16) & ~127u : 0u;
        if (!region && (!e || strcmp(e, "1"))) { s_fg_state = 2; return; }
        s_fg_word = vm_base + ea + 0x6C;
        if (region) s_fg_region = vm_base + region;
        s_fg_page = (uintptr_t)(region ? s_fg_region : s_fg_word) & ~(uintptr_t)4095u;
        /* The guard owns this page's protection from here on: pin it out of
         * the guest write watch so the watch never restores write access the
         * guard removed. A no-op while the watch is off. */
        vm_watch_forget_host((const void*)s_fg_page, 4096u, 0);
        struct sigaction sa; memset(&sa, 0, sizeof sa);
        sa.sa_flags = SA_SIGINFO; sigemptyset(&sa.sa_mask);
        sa.sa_sigaction = fg_segv; sigaction(SIGSEGV, &sa, &s_fg_prev_segv);
        sa.sa_sigaction = fg_trap; sigaction(SIGTRAP, &sa, &s_fg_prev_trap);
        __atomic_store_n(&s_fg_state, 1, __ATOMIC_RELEASE);
        mprotect((void*)s_fg_page, 4096u, PROT_READ);
        fprintf(stderr, "[spurs-diag] guard armed on 0x%08X\n", region ? region : ea + 0x6C);
    } else if (s_fg_state == 1 && !active) {
        __atomic_store_n(&s_fg_state, 2, __ATOMIC_RELEASE);
        mprotect((void*)s_fg_page, 4096u, PROT_READ | PROT_WRITE);
        fprintf(stderr, "[spurs-diag] guard disarmed faults=%u zeroes=%u\n",
                __atomic_load_n(&s_fg_faults, __ATOMIC_RELAXED), __atomic_load_n(&s_fg_zeroes, __ATOMIC_RELAXED));
    }
}
#else
static void spurs_diag_guard_tick(struct SpursInst* si, u32 ea, int active) { (void)si; (void)ea; (void)active; }
#endif
static void spurs_diag_line(const char* fmt, ...)
{
    if (__atomic_fetch_add(&s_diag_lines, 1u, __ATOMIC_RELAXED) >= SPURS_DIAG_CAP) return;
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
}
/* A committed SPU atomic on a line holding the receiver-flag fields: report each change of the
 * flag word (+0x6C: 0 = pending), receiver (+0x77), control (+0x74), eligible mask (+0xB0) and
 * block word (+0xD6C), with the committing context's image, pc, link and the lifted
 * streamed-job image whose code it was executing. */
static u32 s_diag_flag[MAX_SPURS_INST];
/* The kernel resets a delivered flag with a host store that no commit reports,
 * so each kernel pass re-reads the fields; a later commit is then compared with
 * what is in memory, not with the last commit. */
static u32 spurs_diag_flag_key(u32 ea)
{
    return spurs_flag_be32(ea + 0x6C) ^ (u32)vm_base[ea + 0x77] << 8 ^ (u32)vm_base[ea + 0x74] << 16 ^
           spurs_flag_be32(ea + 0xB0) * 0x9E3779B1u ^ spurs_flag_be32(ea + 0xD6C) * 0x85EBCA77u;
}
static void spurs_diag_line_commit(struct SpursInst* si, u32 ea)
{
    if (!spurs_diag_active()) return;
    const int inst = (int)(si - s_inst);
    const u32 flag = spurs_flag_be32(ea + 0x6C);
    const u32 recv = vm_base[ea + 0x77], ctl = vm_base[ea + 0x74];
    const u32 mask = spurs_flag_be32(ea + 0xB0), block = spurs_flag_be32(ea + 0xD6C);
    const u32 key = spurs_diag_flag_key(ea);
    if (key == s_diag_flag[inst]) return;
    s_diag_flag[inst] = key;
    extern int spu_commit_ctx_describe(uint32_t*, uint32_t*, uint32_t*, uint32_t*, int*);
    uint32_t image = 0, pc = 0, lr = 0, spu = 0; int code_image = 0;
    spu_commit_ctx_describe(&image, &pc, &lr, &spu, &code_image);
    spurs_diag_line("[spurs-diag] t=%llu inst=%d flagword=0x%08X receiver=%u ctl=0x%02X mask=0x%08X block=0x%08X by_image=%u pc=0x%05X lr=0x%05X spu=%u job_image=%d\n",
                    (unsigned long long)ps3_ft_now(), inst, flag, recv, ctl, mask, block, image, pc, lr, spu, code_image);
}
/* Reasons: 1 disabled, 2 not in state 2, 3 not this instance's or a taskset,
 * 4 contention full (maxcont 0 or active >= maxcont), 5 policy module
 * unresolved, 6 no request (ready/signal/flag), 7 requested. */
static void spurs_diag_scan(struct SpursInst* si, u32 ea, u32 enabled, int target_mode)
{
    const int inst = (int)(si - s_inst);
    s_diag_flag[inst] = spurs_diag_flag_key(ea);
    for (u32 wid = 0; wid < CELL_SPURS_MAX_WORKLOAD; wid++) {
        if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != ea) continue;
        const u32 ready = vm_read8(ea + SPURS_WKL_READY1 + wid);
        const u32 signal = (vm_read16(ea + SPURS_WKL_SIGNAL1) >> (15 - wid)) & 1u;
        const u32 flag = spurs_flag_status(ea, wid, 0) ? 1u : 0u;
        const u32 maxcont = vm_read8(ea + SPURS_WKL_MAXCONT + wid);
        const u32 active = si->active[wid];
        int why;
        if (!(enabled & (0x80000000u >> wid))) why = 1;
        else if (vm_read8(ea + SPURS_WKL_STATE1 + wid) != 2) why = 2;
        else if (s_workloads[wid].is_taskset) why = 3;
        else if (!maxcont || active >= maxcont) why = 4;
        else if (s_wkl_pm[wid].resolved < 0) why = 5;
        else if (!spurs_ready_requests(ea, wid, ready, active, target_mode) && !signal && !flag) why = 6;
        else why = 7;
        const u32 key = ready | signal << 8 | flag << 9 | (active & 15u) << 10 | (maxcont & 15u) << 14 |
                        (u32)si->idle[wid] << 18 | (u32)why << 24 | 1u << 31;
        if (s_diag_last[inst][wid] == key) continue;
        s_diag_last[inst][wid] = key;
        spurs_diag_line("[spurs-diag] t=%llu inst=%d pass=%u wid=%u ready=%u signal=%u flag=%u active=%u maxcont=%u idle=%u why=%d fw=0x%08X recv=%u ctl=0x%02X blk=0x%08X\n",
                        (unsigned long long)ps3_ft_now(), inst, si->pass_no, wid, ready, signal, flag,
                        active, maxcont, si->idle[wid], why, spurs_flag_be32(ea + 0x6C), vm_base[ea + 0x77],
                        vm_base[ea + 0x74], spurs_flag_be32(ea + 0xD6C));
    }
}

/* Hand workload wid to the slot if it may run there and is requested.
 * Caller holds si->lock and the registry lock. Returns 1 when dispatched. */
static int spurs_dispatch_wid(struct SpursInst* si, struct SpursPmSlot* slot, u32 ea, u32 enabled,
                              int target_mode, u32 wid)
{
    const u32 sn = slot->spu_num;
    if (!(enabled & (0x80000000u >> wid)) ||
        vm_read8(ea + SPURS_WKL_STATE1 + wid) != 2 ||
        !s_workloads[wid].in_use || s_workloads[wid].spurs_ea != ea ||
        s_workloads[wid].is_taskset)
        return 0;
    if (!vm_read8(ea + SPURS_WKL_INFO1 + wid * SPURS_WKL_INFO_SZ + 0x18 + sn))
        return 0; /* priority zero makes this physical lane ineligible */
    u32 maxcont = vm_read8(ea + SPURS_WKL_MAXCONT + wid);
    if (!maxcont || si->active[wid] >= maxcont) return 0;
    WklPm* pm = spurs_resolve_pm(wid);
    if (!pm) return 0;
    u32 signal = vm_read16(ea + SPURS_WKL_SIGNAL1);
    u32 ready = vm_read8(ea + SPURS_WKL_READY1 + wid);
    int kicked = spurs_ready_requests(ea, wid, ready, si->active[wid], target_mode) ||
                 (signal & (0x8000u >> wid)) ||
                 spurs_flag_status(ea, wid, 0);
    /* Registration/minimum contention do not request execution.
     * Unsolicited policy probes make an idle workload appear busy
     * to GetWorkloadInfo and can send callers into obsolete waits. */
    if (!kicked) return 0;
    spu_coh_write_begin(ea, 0x80);
    spu_coh_host_rmw_mark(ea, 0x80);
    ready = vm_read8(ea + SPURS_WKL_READY1 + wid);
    signal = vm_read16(ea + SPURS_WKL_SIGNAL1);
    /* Recheck all request sources in the consumption transaction;
     * a PPU/SPU may have withdrawn a request since the first probe. */
    if (!spurs_ready_requests(ea, wid, ready, si->active[wid], target_mode) &&
        !(signal & (0x8000u >> wid)) &&
        !spurs_flag_status_locked(ea, wid)) {
        spu_coh_write_end();
        return 0;
    }
    si->idle[wid] = 0;
    /* A guest reading ready then contention must not see an idle gap
     * during handoff. Publish both in the same line transaction. */
    si->active[wid]++;
    __atomic_store_n(vm_base + ea + SPURS_WKL_CURCONT + wid, si->active[wid], __ATOMIC_RELEASE);
    if (ready && !target_mode)
        __atomic_store_n(vm_base + ea + SPURS_WKL_READY1 + wid, (u8)(ready - 1), __ATOMIC_RELEASE);
    if (signal & (0x8000u >> wid))
        ef_w16(ea + SPURS_WKL_SIGNAL1, (u16)(signal & ~(0x8000u >> wid)));
    ef_line_end(ea);
    slot->fn = pm->fn; slot->native = pm->native; slot->image_id = pm->image_id;
    slot->pm = vm_base + (u32)(uintptr_t)s_workloads[wid].pm;
    slot->pm_size = s_workloads[wid].sizePm;
    slot->data = vm_read64(ea + SPURS_WKL_INFO1 + wid * SPURS_WKL_INFO_SZ + 8);
    slot->wid = wid; slot->ea = ea;
    slot->busy = 1;
    if (g_spurs_lat.stats) slot->lat_dispatch_ns = spurs_lat_now();
    if (wid == __atomic_load_n(&si->preempt_wid, __ATOMIC_RELAXED))
        __atomic_store_n(&si->preempt_wid, SPURS_NO_PREEMPT, __ATOMIC_RELEASE);   /* the switch it asked for happened */
    if (spurs_diag_active())
        spurs_diag_line("[spurs-diag] t=%llu inst=%d pass=%u dispatch wid=%u spu=%u ready=%u signal=%u active=%u\n",
                        (unsigned long long)ps3_ft_now(), (int)(si - s_inst), si->pass_no, wid, sn, ready,
                        (signal >> (15 - wid)) & 1u, si->active[wid]);
    return 1;
}

/* Hand the next requested workload this slot may run to the slot. The
 * coordinator calls it for each idle slot on every pass; with
 * PS3RECOMP_SPURS_SELF_DISPATCH=1 a worker also calls it for its own slot as
 * its policy module returns, the way each SPU's own kernel selects the next
 * workload on hardware. A workload a module poll asked a running module to
 * switch to (spurs_module_poll) is offered the slot first. Caller holds
 * si->lock and the registry lock. Returns 1 when the slot was given work
 * (slot->busy is set). */
static int spurs_dispatch_slot(struct SpursInst* si, struct SpursPmSlot* slot, u32 ea, u32 enabled, int target_mode)
{
    const u32 pending = __atomic_load_n(&si->preempt_wid, __ATOMIC_ACQUIRE);
    if (pending < CELL_SPURS_MAX_WORKLOAD && spurs_dispatch_wid(si, slot, ea, enabled, target_mode, pending))
        return 1;
    for (u32 checked = 0; checked < 16; checked++) {
        u32 wid = si->cursor;
        si->cursor = (wid + 1) & 15;
        if (spurs_dispatch_wid(si, slot, ea, enabled, target_mode, wid)) return 1;
    }
    return 0;
}

/* Lab only. A process-wide sequence counts returns for just the chosen
 * workload number, across workers and scheduler restarts. */
static struct {
    uint32_t wid, us, every;
    uint64_t returns, delays;
} s_return_delay;

static int spurs_delay_number(const char** cursor, char delimiter, uint32_t* out)
{
    const char* p = *cursor;
    uint32_t value = 0;
    if (*p < '0' || *p > '9') return 0;
    do {
        unsigned digit = (unsigned)(*p++ - '0');
        if (value > (UINT32_MAX - digit) / 10) return 0;
        value = 10 * value + digit;
    } while (*p >= '0' && *p <= '9');
    if (*p != delimiter) return 0;
    *cursor = p + 1;
    *out = value;
    return 1;
}

static void spurs_delay_report(void)
{
    fprintf(stderr, "[spurs-return-delay] delays=%llu\n",
            (unsigned long long)__atomic_load_n(&s_return_delay.delays, __ATOMIC_RELAXED));
}

static void spurs_delay_init(void)
{
    static unsigned once;
    unsigned expected = 0;
    if (!__atomic_compare_exchange_n(&once, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&once, __ATOMIC_ACQUIRE) != 2) SwitchToThread();
        return;
    }
    const char* p = getenv("PS3RECOMP_SPURS_RETURN_DELAY");
    if (p) {
        uint32_t wid, us, every;
        if (spurs_delay_number(&p, ':', &wid) && wid < CELL_SPURS_MAX_WORKLOAD &&
            spurs_delay_number(&p, ':', &us) && us &&
            spurs_delay_number(&p, 0, &every) && every) {
            s_return_delay.wid = wid;
            s_return_delay.us = us;
            s_return_delay.every = every;
            atexit(spurs_delay_report);
            fprintf(stderr, "[spurs-return-delay] on wid=%u us=%u every=%u\n", wid, us, every);
        } else {
            fprintf(stderr, "[spurs-return-delay] malformed PS3RECOMP_SPURS_RETURN_DELAY, "
                            "expected workload:microseconds:every, disabled\n");
        }
    }
    __atomic_store_n(&once, 2, __ATOMIC_RELEASE);
}

static void spurs_delay_return(uint32_t wid)
{
    if (!s_return_delay.every || s_return_delay.wid != wid) return;
    if (__atomic_add_fetch(&s_return_delay.returns, 1, __ATOMIC_RELAXED) % s_return_delay.every) return;
    const uint32_t us = s_return_delay.us;
    __atomic_add_fetch(&s_return_delay.delays, 1, __ATOMIC_RELAXED);
#ifdef _WIN32
    HANDLE timer = CreateWaitableTimerW(NULL, TRUE, NULL);
    LARGE_INTEGER due;
    due.QuadPart = -10LL * us;
    if (timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE))
        WaitForSingleObject(timer, INFINITE);
    else
        Sleep(1 + (us - 1) / 1000);
    if (timer) CloseHandle(timer);
#else
    struct timespec left = { us / 1000000, (long)(us % 1000000) * 1000 };
    while (nanosleep(&left, &left) && errno == EINTR) {}
#endif
}

/* Scheduler switches, read once before the instance's threads start (the
 * thread creation orders them before every read):
 *   PS3_NO_SPURS_PM                 the coordinator dispatches nothing;
 *   PS3RECOMP_SPURS_READY_TARGET=1  ready counts are demand levels (above);
 *   PS3RECOMP_SPURS_POLL_US=<n>     look for requests every n microseconds instead
 *       of sleeping up to a millisecond: a guest that raises a ready count or signal
 *       with a plain store wakes nobody, so new work otherwise waits for a pass;
 *   PS3RECOMP_SPURS_SELF_DISPATCH=1 a worker whose PM returns takes the next
 *       requested workload itself (spurs_pm_worker);
 *   PS3RECOMP_SPURS_MODULE_POLL_PREEMPT=1 a module poll may tell a running
 *       module to switch to a flagged workload that has no free SPU
 *       (spurs_module_poll);
 *   PS3RECOMP_SPURS_STORE_WAKE=0    no coherence watch on the request line
 *       (spurs_request_line_written): requests a PPU stores wait for a pass. */
static struct { int disabled, target_mode, self_dispatch, store_wake, module_poll_preempt; long poll_us; } s_sched_opt;
static void spurs_sched_options_read(void)
{
    const char* e;
    s_sched_opt.disabled = getenv("PS3_NO_SPURS_PM") != NULL;
    e = getenv("PS3RECOMP_SPURS_READY_TARGET"); s_sched_opt.target_mode = e && !strcmp(e, "1");
    e = getenv("PS3RECOMP_SPURS_POLL_US");      s_sched_opt.poll_us = e ? atol(e) : 0;
    e = getenv("PS3RECOMP_SPURS_SELF_DISPATCH"); s_sched_opt.self_dispatch = e && !strcmp(e, "1");
    /* SPURS_SELF_DISPATCH=1: the same, under a name the packaged players pass
     * through (they clear inherited PS3RECOMP_* variables). */
    e = getenv("SPURS_SELF_DISPATCH");           if (e && !strcmp(e, "1")) s_sched_opt.self_dispatch = 1;
    e = getenv("PS3RECOMP_SPURS_STORE_WAKE");    s_sched_opt.store_wake = !(e && !strcmp(e, "0"));
    e = getenv("PS3RECOMP_SPURS_MODULE_POLL_PREEMPT"); s_sched_opt.module_poll_preempt = e && !strcmp(e, "1");
}

/* cellSpursModulePoll with preemption (PS3RECOMP_SPURS_MODULE_POLL_PREEMPT=1).
 *
 * A running policy module polls the kernel to learn whether it should give
 * its SPU to another workload. On hardware the kernel answers with the
 * workload its selection rules would run there now; a module told about a
 * different one finishes up and exits, and the kernel switches within one
 * poll interval. The HLE answer used to be "keep running" always, so a
 * workload requested while every SPU held an idling module waited until one
 * of those modules happened to exit on its own -- milliseconds, in titles
 * whose modules poll for minutes.
 *
 * The narrow, faithful case implemented here: the workload named by the
 * instance's workload flag (the flag is pending for its receiver), runnable
 * on this SPU, below its maximum contention, with no SPU free to take it.
 * It is compared with the polling module's own workload by the kernel's
 * selection weight, in decreasing significance: requested (flag, signal, or
 * ready count above the SPUs it already has), priority on this SPU, being
 * this SPU's current workload, fewer SPUs in use, lower id. Only a strictly
 * heavier receiver is named. One module at a time is asked: the request is
 * recorded (preempt_wid) until the receiver is dispatched -- the freed SPU
 * offers it first (spurs_dispatch_slot) -- or 2 ms pass without that, when
 * another poll may ask again. The flag is consumed when the receiver runs,
 * so a switch is not repeated for the same request. This is a hint: the
 * module chooses when to exit, and the coordinator's dispatch is unchanged.
 * Called on the polling SPU's thread with no scheduler lock held. */
static u32 spurs_select_weight(struct SpursInst* si, u32 ea, u32 wid, u32 sn, u32 current, int flagged)
{
    const u32 contention = si->active[wid] - (wid == current && si->active[wid] ? 1u : 0u);
    const u32 ready = vm_read8(ea + SPURS_WKL_READY1 + wid);
    const u32 signal = (vm_read16(ea + SPURS_WKL_SIGNAL1) >> (15 - wid)) & 1u;
    const u32 requested = flagged || signal || ready > contention;
    const u32 priority = vm_read8(ea + SPURS_WKL_INFO1 + wid * SPURS_WKL_INFO_SZ + 0x18 + sn) & 0x7Fu;
    return requested << 31 | priority << 23 | (wid == current) << 22 |
           ((15u - (contention > 15u ? 15u : contention)) << 4) | (15u - wid);
}
static uint32_t spurs_module_poll(uint32_t ea, uint32_t current, uint32_t sn)
{
    struct SpursInst* si = spurs_inst_find(ea);
    if (!si || !__atomic_load_n(&si->kernel_live, __ATOMIC_ACQUIRE) || current >= CELL_SPURS_MAX_WORKLOAD ||
        sn >= si->nspus)
        return current;
    const u32 r = vm_base[ea + SPURS_WKL_FLAG_RECEIVER];
    if (r >= CELL_SPURS_MAX_WORKLOAD || r == current || spurs_flag_be32(ea + SPURS_WKL_FLAG_VALUE) != 0)
        return current;
    for (u32 n = 0; n < si->nspus; n++)
        if (!__atomic_load_n(&si->slots[n].busy, __ATOMIC_RELAXED)) return current;   /* a free SPU can take it */
    const u32 pending = __atomic_load_n(&si->preempt_wid, __ATOMIC_ACQUIRE);
    const uint64_t now = ps3_ft_now();
    if (pending < CELL_SPURS_MAX_WORKLOAD &&
        now - __atomic_load_n(&si->preempt_ns, __ATOMIC_RELAXED) < 2000000ull)
        return current;                                         /* one module at a time */
    if (!s_workloads[r].in_use || s_workloads[r].spurs_ea != ea || s_workloads[r].is_taskset ||
        s_wkl_pm[r].resolved <= 0 ||
        !(vm_read32(ea + SPURS_WKL_ENABLED) & (0x80000000u >> r)) || vm_read8(ea + SPURS_WKL_STATE1 + r) != 2 ||
        !vm_read8(ea + SPURS_WKL_INFO1 + r * SPURS_WKL_INFO_SZ + 0x18 + sn))
        return current;
    const u32 maxcont = vm_read8(ea + SPURS_WKL_MAXCONT + r);
    if (!maxcont || si->active[r] >= maxcont || !spurs_flag_status(ea, r, 0)) return current;
    if (spurs_select_weight(si, ea, r, sn, current, 1) <= spurs_select_weight(si, ea, current, sn, current, 0))
        return current;
    u32 expect = pending;
    if (!__atomic_compare_exchange_n(&si->preempt_wid, &expect, r, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return current;                                         /* another poll asked first */
    __atomic_store_n(&si->preempt_ns, now, __ATOMIC_RELAXED);
    if (spurs_diag_active())
        spurs_diag_line("[spurs-diag] t=%llu inst=%d poll-preempt spu=%u current=%u -> wid=%u\n",
                        (unsigned long long)now, (int)(si - s_inst), sn, current, r);
    return r;
}

/* The diagnostic lane a worker's PS3_FTRACE and tprof records carry. Each
 * instance numbers its SPUs from 0, so a title with two instances (one of 5
 * SPUs and one of 1, say) has two "SPU 0" threads; labelled by SPU number
 * alone their busy time summed into one row and read as one saturated SPU.
 * The lane is the instance's index times 8 plus its SPU number. Labels only:
 * the guest's spuNum (LS 0x1C8) and the scheduler keep slot->spu_num. */
static u32 spurs_ft_lane(const struct SpursInst* si, u32 spu_num)
{
    return (u32)(si - s_inst) * 8u + spu_num;
}

/* Whether any workload of the instance asks for an SPU: a cheap, unlocked
 * signature of its ready counts and signal bits (0 = nothing requested). A
 * hint only; spurs_dispatch_slot decides under the locks. Workload flags are
 * left to the coordinator. */
static uint64_t spurs_request_signature(u32 ea)
{
    uint64_t r0, r1;
    memcpy(&r0, vm_base + ea + SPURS_WKL_READY1, 8);
    memcpy(&r1, vm_base + ea + SPURS_WKL_READY1 + 8, 8);
    uint16_t sig;
    memcpy(&sig, vm_base + ea + SPURS_WKL_SIGNAL1, 2);
    if (!(r0 | r1 | sig)) return 0;
    return ((r0 ^ (r1 * 0x9E3779B97F4A7C15ull)) + sig) | 1u;
}

/* SPURS_WORKER_SPIN_US=<n> / SPURS_WORKER_SPIN_PPU=1 (spurs_latency.h; both
 * off by default): an idle worker looks for requested work itself, for n
 * microseconds, and with _PPU for as long as (up to 4 ms) a PPU thread is in a
 * sub-millisecond usleep poll, before it sleeps. A request then starts on this
 * thread at once instead of after a coordinator wake and a worker wake. It
 * takes work through the same admission as self-dispatch
 * (spurs_dispatch_slot), so contention limits and request consumption are
 * unchanged. Entered and left with si->lock held and the slot idle. */
static void spurs_worker_spin(struct SpursInst* si, struct SpursPmSlot* slot)
{
    const spurs_lat_options* o = spurs_lat_opt();
    if ((!o->spin_us && !o->spin_ppu) || s_sched_opt.disabled) return;
    const uint64_t t0 = spurs_lat_now(), budget = (uint64_t)o->spin_us * 1000u, ppu_cap = 4000000u;
    uint64_t last_sig = 0, last_try = 0;
    __atomic_store_n(&slot->spinning, 1, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&si->lock);
    for (unsigned it = 0;; it++) {
        if (__atomic_load_n(&slot->busy, __ATOMIC_ACQUIRE) || __atomic_load_n(&si->stopping, __ATOMIC_ACQUIRE)) break;
        const uint64_t now = spurs_lat_now();
        const uint64_t sig = spurs_request_signature(si->ea);
        if (sig && (sig != last_sig || now - last_try >= 20000u)) {
            last_sig = sig;
            last_try = now;
            AcquireSRWLockExclusive(&si->lock);
            if (!slot->busy && !si->stopping) {
                t_spurs_scheduler_write = 1;
                AcquireSRWLockExclusive(&s_workload_registry_lock);
                const int got = spurs_dispatch_slot(si, slot, si->ea, vm_read32(si->ea + SPURS_WKL_ENABLED),
                                                    s_sched_opt.target_mode);
                ReleaseSRWLockExclusive(&s_workload_registry_lock);
                if (got && g_spurs_lat.stats) {
                    spurs_lat_count_dispatch(1);
                    spurs_lat_record(SPURS_LAT_SPIN_FOUND, spurs_lat_now() - t0);
                }
            }
            if (slot->busy || si->stopping) { __atomic_store_n(&slot->spinning, 0, __ATOMIC_RELEASE); return; }   /* lock held */
            ReleaseSRWLockExclusive(&si->lock);
        }
        const uint64_t spent = now - t0;
        if (spent >= budget &&
            !(o->spin_ppu && spent < ppu_cap && __atomic_load_n(&g_spurs_ppu_polling, __ATOMIC_RELAXED) > 0))
            break;
        for (int k = 0; k < 16; k++) YieldProcessor();
        if ((it & 63u) == 63u) SwitchToThread();
    }
    AcquireSRWLockExclusive(&si->lock);
    __atomic_store_n(&slot->spinning, 0, __ATOMIC_RELEASE);
}

/* SPURS_JOB_LATENCY_STATS: a sample of every live instance's workers, taken
 * while a PPU thread polls (spurs_latency.c). Unlocked reads: a sample. */
static void spurs_lat_sample(unsigned busy[4], unsigned slots[4], unsigned req_idle[4])
{
    for (int i = 0; i < MAX_SPURS_INST; i++) {
        struct SpursInst* si = &s_inst[i];
        const u32 ea = __atomic_load_n(&si->ea, __ATOMIC_ACQUIRE);
        if (!ea || !__atomic_load_n(&si->kernel_live, __ATOMIC_ACQUIRE)) continue;
        const u32 n = si->nspus > 6 ? 6 : si->nspus;
        unsigned b = 0;
        for (u32 k = 0; k < n; k++) b += __atomic_load_n(&si->slots[k].busy, __ATOMIC_RELAXED) ? 1u : 0u;
        busy[i] = b;
        slots[i] = n;
        if (b < n) {
            for (u32 wid = 0; wid < CELL_SPURS_MAX_WORKLOAD; wid++) {
                if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != ea || s_workloads[wid].is_taskset) continue;
                const u32 ready = vm_base[ea + SPURS_WKL_READY1 + wid];
                const u32 maxcont = vm_base[ea + SPURS_WKL_MAXCONT + wid];
                if (ready && si->active[wid] < maxcont) { req_idle[i] = 1; break; }
            }
        }
    }
}

/* One persistent worker for each configured virtual SPU. A waiting policy
 * occupies only its own slot; a later runnable producer can use another slot.
 * Admission and lifecycle state are serialized per instance. Guest execution
 * never runs under that lock, and only a genuine return releases contention. */
static DWORD WINAPI spurs_pm_worker(LPVOID p)
{
    struct SpursPmSlot* slot = (struct SpursPmSlot*)p;
    struct SpursInst* si = slot->instance;
    const u32 lane = spurs_ft_lane(si, slot->spu_num);
#if defined(__APPLE__)
    spurs_pm_darwin_qos((unsigned)slot->spu_num);
#endif
#ifdef _WIN32
    { ULONG g = 256 * 1024; SetThreadStackGuarantee(&g); }
#endif
    ps3_tprof_thread('S', lane);
    { extern void spu_ft_set_spu(int); spu_ft_set_spu((int)lane); }   /* PS3_FTRACE span labels */
    AcquireSRWLockExclusive(&si->lock);
    for (;;) {
        while (!slot->busy && !si->stopping)
            SleepConditionVariableSRW(&slot->wake, &si->lock, INFINITE, 0);
        if (si->stopping && !slot->busy) break;
        t_spurs_scheduler_write = 0;   /* the PM's own writes are requests */
        ReleaseSRWLockExclusive(&si->lock);
        const uint64_t lat_t0 = g_spurs_lat.stats ? spurs_lat_now() : 0;
        if (lat_t0) {
            if (slot->lat_dispatch_ns && lat_t0 >= slot->lat_dispatch_ns)
                spurs_lat_record(SPURS_LAT_DISPATCH_TO_RUN, lat_t0 - slot->lat_dispatch_ns);
            if (slot->lat_idle_ns && lat_t0 >= slot->lat_idle_ns)
                spurs_lat_record(SPURS_LAT_WORKER_IDLE, lat_t0 - slot->lat_idle_ns);
            slot->lat_dispatch_ns = 0;
        }
        const uint64_t ft_t0 = PS3_FT_ON() ? ps3_ft_now() : 0;
        const uint64_t diag_t0 = s_diag_on > 0 ? ps3_ft_now() : 0;
        const int pm_rc = spu_run_policy_module_native(slot->native, slot->fn, slot->image_id, slot->pm,
                              slot->pm_size, slot->data, slot->wid, slot->ea, slot->spu_num);
        const uint64_t ft_end = ft_t0 ? ps3_ft_now() : 0;
        const int image = slot->image_id;  /* self-dispatch may replace the slot */
        const uint64_t lat_end = lat_t0 ? spurs_lat_now() : 0;
        spurs_delay_return(slot->wid);  /* PM returned, no scheduler lock held */
        extern SPU_THREAD_LOCAL volatile unsigned g_spurs_pm_polls;
        unsigned polls = g_spurs_pm_polls;
        AcquireSRWLockExclusive(&si->lock);
        t_spurs_scheduler_write = 1;   /* bookkeeping and self-dispatch below */
        u32 wid = slot->wid;
        if (si->active[wid]) si->active[wid]--;
        spu_coh_write_begin(slot->ea, 0x80);
        /* Publish the completed module's stores to guest idle observers. */
        __atomic_store_n(vm_base + slot->ea + SPURS_WKL_CURCONT + wid, si->active[wid], __ATOMIC_RELEASE);
        ef_line_end(slot->ea);
        if (polls) si->idle[wid] = 0;
        else if (si->idle[wid] < 4) si->idle[wid]++;
        slot->busy = 0;
        if (diag_t0 && spurs_diag_active()) {
            extern SPU_THREAD_LOCAL volatile unsigned g_spurs_pm_exited;
            spurs_diag_line("[spurs-diag] t=%llu inst=%d return wid=%u spu=%u image=%d rc=%d polls=%u exited=%u run_us=%llu ready=%u active=%u idle=%u\n",
                            (unsigned long long)ps3_ft_now(), (int)(si - s_inst), wid, slot->spu_num, slot->image_id, pm_rc, polls,
                            g_spurs_pm_exited, (unsigned long long)((ps3_ft_now() - diag_t0) / 1000u),
                            vm_read8(slot->ea + SPURS_WKL_READY1 + wid), si->active[wid], si->idle[wid]);
        }
        /* PS3RECOMP_SPURS_SELF_DISPATCH=1: take the next requested workload
         * now, on this thread, instead of sleeping until the coordinator's
         * pass hands it back. A PM that requests the next stage of a serial
         * chain and returns then continues without two thread wakes. */
        if (s_sched_opt.self_dispatch && !si->stopping && !s_sched_opt.disabled) {
            AcquireSRWLockExclusive(&s_workload_registry_lock);
            if (spurs_dispatch_slot(si, slot, si->ea, vm_read32(si->ea + SPURS_WKL_ENABLED), s_sched_opt.target_mode) &&
                g_spurs_lat.stats)
                spurs_lat_count_dispatch(1);
            ReleaseSRWLockExclusive(&s_workload_registry_lock);
        }
        WakeAllConditionVariable(&si->wake);   /* the coordinator: contention changed */
        if (ft_t0 || lat_t0) {
            ReleaseSRWLockExclusive(&si->lock);
            if (ft_t0) {
                extern void spu_ft_job_end(uint64_t end);
                spu_ft_job_end(ft_end);
                ps3_ft_span(PS3_FT_SPU_BUSY, lane, (uint32_t)image, wid, ft_t0, ft_end);
            }
            if (lat_t0) {
                spurs_lat_record(SPURS_LAT_PM_RUN, lat_end - lat_t0);
                slot->lat_idle_ns = lat_end;
                spurs_lat_maybe_print(lat_end);
            }
            AcquireSRWLockExclusive(&si->lock);
        }
        /* SPURS_WORKER_SPIN_US / _PPU: look for requested work before sleeping */
        if (!slot->busy && !si->stopping) spurs_worker_spin(si, slot);
    }
    ReleaseSRWLockExclusive(&si->lock);
    ps3_tprof_thread_exit();
    return 0;
}

/* Opt-in SPURS1 ready level: ready is guest-owned demand, not a token.
 * Keep the legacy default while this bounded coordinator experiment is measured.
 * Signal/receiver flag requests remain independent admission sources. */
static int spurs_ready_requests(u32 ea, u32 wid, u32 ready, u32 active, int target_mode)
{
    if (!target_mode) return ready != 0;
    u32 idle = vm_read8(ea + SPURS_WKL_IDLE2 + wid);
    u32 requested = (ready > 8 ? 8 : ready) + (idle > 8 ? 8 : idle);
    return ready != 0 && requested > active;
}

static DWORD WINAPI spurs_kernel_thread(LPVOID p)
{
    struct SpursInst* si = (struct SpursInst*)p;
    const int disabled = s_sched_opt.disabled, target_mode = s_sched_opt.target_mode;
    const long poll_us = s_sched_opt.poll_us;
    t_spurs_scheduler_write = 1;   /* every write this thread makes is bookkeeping */
    AcquireSRWLockExclusive(&si->lock);
    while (!si->stopping) {
        if (__atomic_exchange_n(&si->kick, 0, __ATOMIC_ACQ_REL)) {
            /* an SPU raised a request during the last pass: scan again now */
        } else if (poll_us > 0 && poll_us < 1000) {
            ReleaseSRWLockExclusive(&si->lock);
#ifdef _WIN32
            Sleep(0);
#else
            const struct timespec ts = { 0, poll_us * 1000 };
            nanosleep(&ts, NULL);
#endif
            AcquireSRWLockExclusive(&si->lock);
        } else if (g_spurs_lat.kick_if_sleeping) {
            /* say we sleep, then look for a kick published before that */
            __atomic_store_n(&si->coord_sleeping, 1, __ATOMIC_SEQ_CST);
            if (!__atomic_exchange_n(&si->kick, 0, __ATOMIC_SEQ_CST))
                SleepConditionVariableSRW(&si->wake, &si->lock, 1, 0);
            __atomic_store_n(&si->coord_sleeping, 0, __ATOMIC_SEQ_CST);
        } else {
            SleepConditionVariableSRW(&si->wake, &si->lock, 1, 0);
        }
        if (si->stopping) break;
        if (disabled) continue;
        u32 ea = si->ea;
        AcquireSRWLockExclusive(&s_workload_registry_lock);
        si->pass_no++;
        if (g_spurs_lat.stats) spurs_lat_pass((unsigned)(si - s_inst), spurs_lat_now());
        u32 enabled = vm_read32(ea + SPURS_WKL_ENABLED);
        if (s_diag_on > 0 || !s_diag_read) {
            const int diag_active = spurs_diag_active();
            if (diag_active) spurs_diag_scan(si, ea, enabled, target_mode);
            if (s_diag_on > 0) spurs_diag_guard_tick(si, ea, diag_active);
        }
        /* With SPURS_WORKER_SPIN_*, idle slots whose worker is still looking
         * for work are offered first: their worker starts without a wake. */
        const int spin_first = spurs_lat_opt()->spin_us || spurs_lat_opt()->spin_ppu;
        for (u32 k = 0; k < si->nspus * (spin_first ? 2u : 1u); k++) {
            const u32 sn = k % si->nspus;
            struct SpursPmSlot* slot = &si->slots[sn];
            if (slot->busy) continue;
            if (spin_first && (k < si->nspus) != (__atomic_load_n(&slot->spinning, __ATOMIC_ACQUIRE) != 0)) continue;
            if (spurs_dispatch_slot(si, slot, ea, enabled, target_mode)) {
                if (g_spurs_lat.stats) spurs_lat_count_dispatch(0);
                WakeConditionVariable(&slot->wake);   /* only the worker that has work */
            }
        }
        ReleaseSRWLockExclusive(&s_workload_registry_lock);
    }
    ReleaseSRWLockExclusive(&si->lock);
    return 0;
}

static void spurs_request_watch(struct SpursInst* si, int on)
{
    spu_lockline_lock();
    if (on && !si->request_watched)
        spu_coh_watch_add(&si->request_watch, si->ea, spurs_request_line_written, si);
    else if (!on && si->request_watched)
        spu_coh_watch_remove(&si->request_watch);
    si->request_watched = on;
    spu_lockline_unlock();
}

static void spurs_wake_all_workers(struct SpursInst* si)
{
    WakeAllConditionVariable(&si->wake);
    for (u32 sn = 0; sn < 6; sn++) WakeAllConditionVariable(&si->slots[sn].wake);
}

static s32 spurs_scheduler_start(struct SpursInst* si)
{
    si->stopping = 0; si->cursor = si->pass_no = 0;
    (void)spurs_lat_opt();   /* the latency switches, read before any hook below can run */
    { extern void (*g_spu_line_commit_hook)(uint32_t);
      g_spu_line_commit_hook = spurs_commit_hook;
              extern void (*g_host_line_write_hook)(uint32_t);
              g_host_line_write_hook = spurs_line_committed; }
    memset(si->active, 0, sizeof(si->active));
    memset(si->idle, 0, sizeof(si->idle));
    spurs_sched_options_read();
    spurs_delay_init();
    if (spurs_lat_stats_on()) spurs_lat_set_sampler(spurs_lat_sample);
    __atomic_store_n(&si->preempt_wid, SPURS_NO_PREEMPT, __ATOMIC_RELEASE);
    if (s_sched_opt.module_poll_preempt) {
        extern uint32_t (*g_spurs_module_poll_hook)(uint32_t, uint32_t, uint32_t);
        g_spurs_module_poll_hook = spurs_module_poll;
    }
    for (u32 sn = 0; sn < si->nspus; sn++) {
        struct SpursPmSlot* slot = &si->slots[sn];
        CONDITION_VARIABLE wake = slot->wake;   /* a POSIX shim object survives a restart */
        memset(slot, 0, sizeof(*slot));
        slot->wake = wake;
        slot->instance = si; slot->spu_num = sn;
        if (PS3_FT_ON()) {   /* name the lane for the report (spurs_ft_lane) */
            char text[64];
            snprintf(text, sizeof text, "spurs=%d ea=0x%08X spu=%u nspus=%u %s",
                     (int)(si - s_inst), si->ea, sn, si->nspus, si->prefix);
            ps3_ft_lane_name(spurs_ft_lane(si, sn), text);
        }
        slot->thread = CreateThread(NULL, 1u << 20, spurs_pm_worker, slot, 0, NULL);
        if (!slot->thread) goto failed;
    }
    si->coordinator = CreateThread(NULL, 1u << 20, spurs_kernel_thread, si, 0, NULL);
    if (!si->coordinator) goto failed;
    if (s_sched_opt.store_wake) spurs_request_watch(si, 1);
    return CELL_OK;
failed:
    AcquireSRWLockExclusive(&si->lock);
    si->stopping = 1; spurs_wake_all_workers(si);
    ReleaseSRWLockExclusive(&si->lock);
    for (u32 sn = 0; sn < si->nspus; sn++) {
        HANDLE h = si->slots[sn].thread;
        if (h) { WaitForSingleObject(h, INFINITE); CloseHandle(h); si->slots[sn].thread = NULL; }
    }
    AcquireSRWLockExclusive(&si->lock);
    si->kernel_live = 0; si->stopping = 0;
    ReleaseSRWLockExclusive(&si->lock);
    return CELL_SPURS_CORE_ERROR_NOMEM;
}

static s32 spurs_scheduler_stop(struct SpursInst* si, u32 ea)
{
    AcquireSRWLockExclusive(&si->lock);
    if (si->ea != ea || !si->kernel_live) { ReleaseSRWLockExclusive(&si->lock); return CELL_SPURS_CORE_ERROR_STAT; }
    if (si->stopping || si->starting) { ReleaseSRWLockExclusive(&si->lock); return CELL_SPURS_CORE_ERROR_BUSY; }
    for (u32 wid = 0; wid < 16; wid++)
        if (si->active[wid]) { ReleaseSRWLockExclusive(&si->lock); return CELL_SPURS_CORE_ERROR_BUSY; }
    si->stopping = 1; spurs_wake_all_workers(si);
    ReleaseSRWLockExclusive(&si->lock);
    if (si->coordinator) { WaitForSingleObject(si->coordinator, INFINITE); CloseHandle(si->coordinator); si->coordinator = NULL; }
    for (u32 sn = 0; sn < si->nspus; sn++) {
        HANDLE h = si->slots[sn].thread;
        if (h) { WaitForSingleObject(h, INFINITE); CloseHandle(h); si->slots[sn].thread = NULL; }
    }
    spurs_request_watch(si, 0);   /* the callback's instance is about to be reused */
    AcquireSRWLockExclusive(&si->lock);
    si->kernel_live = 0;
    ReleaseSRWLockExclusive(&si->lock);
    return CELL_OK;
}

static void spurs_scheduler_forget(u32 wid)
{
    memset(&s_wkl_pm[wid], 0, sizeof(s_wkl_pm[wid]));
}

static void spurs_scheduler_retire(u32 ea)
{
    AcquireSRWLockExclusive(&s_workload_registry_lock);
    for (u32 wid = 0; wid < CELL_SPURS_MAX_WORKLOAD; wid++)
        if (s_workloads[wid].in_use && s_workloads[wid].spurs_ea == ea) {
            memset(&s_workloads[wid], 0, sizeof(s_workloads[wid]));
            spurs_scheduler_forget(wid);
        }
    ReleaseSRWLockExclusive(&s_workload_registry_lock);
}

s32 cellSpursReadyCountStore(CellSpurs* spurs, CellSpursWorkloadId wid,
                             u32 value)
{
    if (!spurs) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (wid >= CELL_SPURS_MAX_WORKLOAD) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }

    s_workloads[wid].readyCount = value;
    /* The real store: the instance byte the kernel (poll thread) watches. */
    vm_write8(si->ea + SPURS_WKL_READY1 + wid, (u8)value);
    {   static int _n = 0;
        if (_n < 32)
            printf("[cellSpurs] ReadyCountStore(wid=%u, value=%u)\n", wid, value);
        else if (_n == 32)
            printf("[cellSpurs] ReadyCountStore further logs suppressed\n");
        _n++;
    }
    spurs_api_unlock(si);
    return CELL_OK;
}

static s32 spurs_ready_exchange(CellSpurs* spurs, CellSpursWorkloadId wid,
                                 u32* old, u32 compare, u32 value, int conditional)
{
    if (!spurs || !old) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (wid >= CELL_SPURS_MAX_WORKLOAD) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }
    spu_coh_write_begin(si->ea, 0x80);
    spu_coh_host_rmw_mark(si->ea, 0x80);
    u8 previous = vm_read8(si->ea + SPURS_WKL_READY1 + wid);
    if (!conditional || previous == compare) {
        vm_base[si->ea + SPURS_WKL_READY1 + wid] = (u8)value;
        s_workloads[wid].readyCount = value;
        ef_line_end(si->ea);
    } else spu_coh_write_end();
    vm_write32((u32)(uintptr_t)old, previous);
    spurs_api_unlock(si);
    return CELL_OK;
}

s32 cellSpursReadyCountSwap(CellSpurs* spurs, CellSpursWorkloadId wid,
                            u32* old, u32 value)
{ return spurs_ready_exchange(spurs, wid, old, 0, value, 0); }

s32 cellSpursReadyCountCompareAndSwap(CellSpurs* spurs, CellSpursWorkloadId wid,
                                      u32* old, u32 compare, u32 value)
{ return spurs_ready_exchange(spurs, wid, old, compare, value, 1); }

s32 cellSpursWakeUp(CellSpurs* spurs)
{
    if (!spurs) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    const uint32_t spurs_ea = (uint32_t)(uintptr_t)spurs;
    AcquireSRWLockExclusive(&s_taskset2_management_lock);
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) { ReleaseSRWLockExclusive(&s_taskset2_management_lock); return rc; }
    for (u32 i = 0; i < CELL_SPURS_MAX_WORKLOAD; i++) {
        SpursWorkload* w = &s_workloads[i];
        if (!w->in_use || !w->is_taskset || w->started || w->spurs_ea != spurs_ea) continue;
        if (!w->pm || !w->sizePm) continue;
        const uint8_t* host = GUEST_PTR(w->pm, const uint8_t*);
        if (!host) continue;
        /* A policy attempt is submission even if no lifted image is found.
         * Use this workload's actual owner, not the last task's global EA. */
        int admission=w->is_taskset ? spu_taskset_lifecycle_enter((u32)w->data) : 0;
        if (admission<0) continue;
        w->started = 1;
        fprintf(stderr, "[cellSpurs] WakeUp: starting workload %u pm=0x%08X size=%u\n",
                i, (uint32_t)(uintptr_t)w->pm, w->sizePm);
        fflush(stderr);
        /* One instance. readyCount is how many SPUs the workload MAY run on,
         * and running 2 or 4 changes nothing for the title this was written
         * against -- measured, not assumed -- so the conservative reading
         * stands until a title needs otherwise. */
        if (w->is_taskset)
            spu_workload_dispatch_async_owned(host,w->sizePm,(uint32_t)w->data,(uint32_t)w->data,0);
        else spu_workload_dispatch_async(host,w->sizePm,(uint32_t)w->data);
        if (admission>0) spu_taskset_lifecycle_leave((u32)w->data);
    }
    /* Work is admitted only by the coordinator, including explicit wakes. */
    memset(si->idle, 0, sizeof(si->idle));
    spurs_api_unlock(si);
    ReleaseSRWLockExclusive(&s_taskset2_management_lock);
    return CELL_OK;
}

/* =========================================================================
 * Event flags
 * =====================================================================*/

s32 cellSpursEventFlagInitialize(CellSpursTaskset* taskset,
                                 CellSpursEventFlag* eventFlag,
                                 u32 clearMode, u32 direction)
{
    /* All pointers are raw guest EAs; the flag lives in guest memory in the
     * REAL BE layout (the SPU task library DMAs this exact struct). */
    uint32_t eventFlag_ea = (uint32_t)(uintptr_t)eventFlag;
    uint32_t taskset_ea   = (uint32_t)(uintptr_t)taskset;

    if (!eventFlag_ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (eventFlag_ea & 0x7F)
        return CELL_SPURS_TASK_ERROR_ALIGN;

    /* Re-initialization: recycle the sync slot. */
    EventFlagSync* old = ef_sync_find(eventFlag_ea);
    if (old) ef_sync_free(old);

    for (uint32_t o = 0; o < EF_GUEST_SIZE; o += 8)
        vm_write64(eventFlag_ea + o, 0);
    vm_write8(eventFlag_ea + EF_DIRECTION,  (uint8_t)direction);
    vm_write8(eventFlag_ea + EF_CLEAR_MODE, (uint8_t)clearMode);
    /* addr = the owning taskset (isIwl=0); SPU-side Set uses it to find whom
     * to signal, and our Set hook passes it to spu_taskset_signal_task. */
    vm_write8(eventFlag_ea + EF_IS_IWL, 0);
    vm_write64(eventFlag_ea + EF_ADDR, (uint64_t)taskset_ea);

    EventFlagSync* sync = ef_sync_alloc(eventFlag_ea);
    if (!sync) {
        printf("[cellSpurs] EventFlagInitialize: no free sync slots!\n");
        return CELL_SPURS_TASK_ERROR_NOMEM;
    }

    printf("[cellSpurs] EventFlagInitialize(clearMode=%u, direction=%u) flagEA=0x%08X taskset=0x%08X\n",
           clearMode, direction, eventFlag_ea, taskset_ea);
    return CELL_OK;
}

s32 cellSpursEventFlagAttachLv2EventQueue(CellSpursEventFlag* eventFlag)
{
    eventFlag = GUEST_PTR(eventFlag, CellSpursEventFlag*);
    if (!eventFlag) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    printf("[cellSpurs] EventFlagAttachLv2EventQueue()\n");
    return CELL_OK;
}

s32 cellSpursEventFlagDetachLv2EventQueue(CellSpursEventFlag* eventFlag)
{
    eventFlag = GUEST_PTR(eventFlag, CellSpursEventFlag*);
    if (!eventFlag) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    printf("[cellSpurs] EventFlagDetachLv2EventQueue()\n");
    return CELL_OK;
}

s32 cellSpursEventFlagSet(CellSpursEventFlag* eventFlag, u16 bits)
{
    uint32_t ea = (uint32_t)(uintptr_t)eventFlag;
    if (!ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    EventFlagSync* sync = ef_sync_get(ea);
    if (!sync)
        return CELL_SPURS_TASK_ERROR_STAT;

    { static unsigned _n=0; if (_n++ < 40 || (_n%1000)==0)   /* unsigned: periodic, wrapping is defined */
        fprintf(stderr, "[cellSpurs] EventFlagSet#%u flagEA=0x%08X bits=0x%04X "
                "events=0x%04X used=0x%04X pend=0x%04X mode=0x%04X\n",
                _n, ea, (unsigned)bits,
                vm_read16(ea + EF_EVENTS), vm_read16(ea + EF_SPU_USED_SLOTS),
                vm_read16(ea + EF_SPU_PENDING_RECV), vm_read16(ea + EF_SPU_WAIT_MODE)); }

    ef_lock(sync);
    spurs_ef_set_locked(ea, bits);
    ef_broadcast(sync);
    ef_unlock(sync);

    return CELL_OK;
}

/* SPURS_EF_STATS=1: per flag, how many PPU waits completed in the last 5 s
 * and their mean / max duration -- one SPU task round trip each. */
static void ef_wait_stats(uint32_t ea, long long t0)
{
    static int on = -1; if (on < 0) on = getenv("SPURS_EF_STATS") ? 1 : 0;
    if (!on) return;
    static uint32_t fea[8]; static unsigned n[8]; static double sum[8], mx[8];
    static long long last; static SRWLOCK lk = SRWLOCK_INIT;
    LARGE_INTEGER now, f; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&f);
    double us = (now.QuadPart - t0) * 1e6 / (double)f.QuadPart;
    AcquireSRWLockExclusive(&lk);
    for (int i = 0; i < 8; i++)
        if (fea[i] == ea || !fea[i]) { fea[i] = ea; n[i]++; sum[i] += us; if (us > mx[i]) mx[i] = us; break; }
    if (!last) last = now.QuadPart;
    if ((now.QuadPart - last) > 5 * f.QuadPart) {
        for (int i = 0; i < 8 && fea[i]; i++) {
            fprintf(stderr, "[ef-stats] flag=0x%08X waits=%.1f/s mean=%.0fus max=%.0fus%c",
                    fea[i], n[i] * (double)f.QuadPart / (now.QuadPart - last),
                    n[i] ? sum[i] / n[i] : 0.0, mx[i], 10);
            n[i] = 0; sum[i] = mx[i] = 0;
        }
        last = now.QuadPart;
    }
    ReleaseSRWLockExclusive(&lk);
}

s32 cellSpursEventFlagWait(CellSpursEventFlag* eventFlag, u16* bits,
                           u32 mode)
{
    uint32_t ea      = (uint32_t)(uintptr_t)eventFlag;
    uint32_t bits_ea = (uint32_t)(uintptr_t)bits;
    if (!ea || !bits_ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    EventFlagSync* sync = ef_sync_get(ea);
    if (!sync)
        return CELL_SPURS_TASK_ERROR_STAT;

    u16 pattern = vm_read16(bits_ea);

    ef_lock(sync);

    /* Block until the requested bit pattern is satisfied in the GUEST struct
     * (BE events word at +0x00) — set by an SPU task (lifted code / taskset
     * syscall) or another PPU thread. Poll-based: ef_wait_timed ticks re-read
     * guest memory, so task-side PUTLLC stores are observed without needing
     * the real lv2-event-queue notification path.
     *
     * A wait the SPU never satisfies is a REAL deadlock and must present as
     * one — that is the signal naming the workload that is not executing.
     * SPURS_EF_FORCE=1 restores the old fake for A/B comparison only. */
    static int s_force = -1;
    if (s_force < 0) s_force = getenv("SPURS_EF_FORCE") ? 1 : 0;
    unsigned waits = 0;
    u16 current;
    __atomic_add_fetch(&s_ef_ppu_waiters, 1, __ATOMIC_SEQ_CST);
    LARGE_INTEGER ef_t0; QueryPerformanceCounter(&ef_t0);
    for (;;) {
        current = vm_read16(ea + EF_EVENTS);

        if (mode == CELL_SPURS_EVENT_FLAG_AND) {
            if ((current & pattern) == pattern)
                break;
        } else {
            /* OR mode: any requested bit set */
            if ((current & pattern) != 0)
                break;
        }

        if (!ef_wait_timed(sync, 2)) {
            /* Report the stall once per second, naming what would have to run. */
            if (++waits % 500 == 0) {
                static int _n = 0;
                if (_n < 24) { _n++;
                    fprintf(stderr, "[cellSpurs] EventFlagWait BLOCKED tid=%lu %us on pattern 0x%04X "
                                    "(mode=%s, bits=0x%04X) flagEA=0x%08X -- waiting for an SPU "
                                    "workload to cellSpursEventFlagSet it\n",
                            (unsigned long)GetCurrentThreadId(), waits / 500, pattern,
                            mode == CELL_SPURS_EVENT_FLAG_AND ? "AND" : "OR",
                            current, ea);
                    fflush(stderr);
                }
            }
            if (s_force && waits >= 1000) {
                fprintf(stderr, "[cellSpurs] EventFlagWait: SPURS_EF_FORCE -- faking pattern "
                                "0x%04X (NOT real; A/B only)\n", pattern);
                vm_write16(ea + EF_EVENTS, (u16)(current | pattern));
            }
        }
    }

    __atomic_sub_fetch(&s_ef_ppu_waiters, 1, __ATOMIC_SEQ_CST);
    ef_wait_stats(ea, ef_t0.QuadPart);
    /* Hand back the observed bits; consume the received ones on AUTO clear. */
    vm_write16(bits_ea, current);
    u16 received = (mode == CELL_SPURS_EVENT_FLAG_AND) ? pattern
                                                       : (u16)(current & pattern);
    { static int _n = 0; if (PS3_LOG_FIRST(_n, 40))
        fprintf(stderr, "[cellSpurs] EventFlagWait WAKE tid=%lu flagEA=0x%08X "
                "pattern=0x%04X got=0x%04X (waits=%u)\n",
                (unsigned long)GetCurrentThreadId(), ea, pattern, current, waits); }
    if (vm_read8(ea + EF_CLEAR_MODE) == CELL_SPURS_EVENT_FLAG_CLEAR_AUTO) {
        /* Clear from the CURRENT word: bits an SPU set since `current` was
         * read must survive. */
        spu_coh_write_begin(ea, 0x80);
        spu_coh_host_rmw_mark(ea, 0x80);
        ef_w16(ea + EF_EVENTS, (u16)(ef_r16(ea + EF_EVENTS) & ~received));
        ef_line_end(ea);
    }

    ef_unlock(sync);

    return CELL_OK;
}

s32 cellSpursEventFlagTryWait(CellSpursEventFlag* eventFlag, u16* bits,
                              u32 mode)
{
    uint32_t ea      = (uint32_t)(uintptr_t)eventFlag;
    uint32_t bits_ea = (uint32_t)(uintptr_t)bits;
    if (!ea || !bits_ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    EventFlagSync* sync = ef_sync_get(ea);
    if (!sync)
        return CELL_SPURS_TASK_ERROR_STAT;

    u16 pattern = vm_read16(bits_ea);

    ef_lock(sync);

    u16 current = vm_read16(ea + EF_EVENTS);

    if (mode == CELL_SPURS_EVENT_FLAG_AND) {
        if ((current & pattern) != pattern) {
            ef_unlock(sync);
            return CELL_SPURS_TASK_ERROR_BUSY;
        }
    } else {
        if ((current & pattern) == 0) {
            ef_unlock(sync);
            return CELL_SPURS_TASK_ERROR_BUSY;
        }
    }

    vm_write16(bits_ea, current);
    u16 received = (mode == CELL_SPURS_EVENT_FLAG_AND) ? pattern
                                                       : (u16)(current & pattern);
    if (vm_read8(ea + EF_CLEAR_MODE) == CELL_SPURS_EVENT_FLAG_CLEAR_AUTO) {
        spu_coh_write_begin(ea, 0x80);
        spu_coh_host_rmw_mark(ea, 0x80);
        ef_w16(ea + EF_EVENTS, (u16)(ef_r16(ea + EF_EVENTS) & ~received));
        ef_line_end(ea);
    }

    ef_unlock(sync);
    return CELL_OK;
}

s32 cellSpursEventFlagClear(CellSpursEventFlag* eventFlag, u16 bits)
{
    uint32_t ea = (uint32_t)(uintptr_t)eventFlag;
    if (!ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    EventFlagSync* sync = ef_sync_get(ea);
    if (!sync)
        return CELL_SPURS_TASK_ERROR_STAT;

    ef_lock(sync);
    spu_coh_write_begin(ea, 0x80);
    spu_coh_host_rmw_mark(ea, 0x80);
    ef_w16(ea + EF_EVENTS, (u16)(ef_r16(ea + EF_EVENTS) & ~bits));
    ef_line_end(ea);
    ef_unlock(sync);

    return CELL_OK;
}

s32 cellSpursEventFlagGetDirection(CellSpursEventFlag* eventFlag,
                                   u32* direction)
{
    uint32_t ea     = (uint32_t)(uintptr_t)eventFlag;
    uint32_t dir_ea = (uint32_t)(uintptr_t)direction;
    if (!ea || !dir_ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    vm_write32(dir_ea, vm_read8(ea + EF_DIRECTION));
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Additional functions needed by Tokyo Jungle (from RPCS3 audit)
 * -----------------------------------------------------------------------*/

/* _cellSpursEventFlagInitialize — internal init with more parameters */
s32 _cellSpursEventFlagInitialize(void* spurs, void* taskset,
                                    CellSpursEventFlag* eventFlag,
                                    u32 clearMode, u32 direction)
{
    (void)spurs; (void)taskset;
    printf("[cellSpurs] _EventFlagInitialize(clearMode=%u, dir=%u)\n",
           clearMode, direction);
    if (!eventFlag) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    /* Forward raw guest pointers; cellSpursEventFlagInitialize translates them
     * (translating here too would double-translate -> out-of-bounds). */
    return cellSpursEventFlagInitialize((CellSpursTaskset*)taskset, eventFlag, clearMode, direction);
}

/* _cellSpursSendSignal — internal signal delivery */
s32 _cellSpursSendSignal(void* taskset, u32 taskId)
{
    uint32_t taskset_ea = (uint32_t)(uintptr_t)taskset;
    printf("[cellSpurs] _SendSignal(taskset=0x%08X id=%u)\n", taskset_ea, taskId);
    /* Real delivery now that SPU tasks execute (comment was stale). */
    if (taskset_ea) spu_taskset_signal_task(taskset_ea, taskId);
    return CELL_OK;
}

/* =========================================================================
 * Job chains (LBP's render path: the game emits SPURS job descriptors and
 * chains them via u64 command words; the jobchain policy module walks the
 * chain on SPU). Facts-first bring-up: decode + log the REAL BE guest
 * structures at the SDK offsets; execution wiring lands once the logged
 * shapes confirm the descriptor formats.
 * =====================================================================*/

/* Real (BE) CellSpursJobChainAttribute offsets. */
enum {
    JCATTR_REVISION   = 0x00,   /* be u32 */
    JCATTR_SDKVERSION = 0x04,   /* be u32 */
    JCATTR_ENTRY      = 0x08,   /* be u32: EA of the first jobchain command word */
    JCATTR_SIZE_DESC  = 0x0C,   /* be u16: sizeJobDescriptor */
    JCATTR_MAX_GRAB   = 0x0E,   /* be u16: maxGrabbedJob */
    JCATTR_PRIORITY   = 0x10,   /* u8[8] */
    JCATTR_MAX_CONT   = 0x18,   /* be u32 */
    JCATTR_AUTO_RDY   = 0x1C,   /* u8 bool: autoReadyCount */
    JCATTR_TAG1       = 0x20,   /* be u32 */
    JCATTR_TAG2       = 0x24,   /* be u32 */
    JCATTR_FIXED_MEM  = 0x28,   /* u8 bool */
    JCATTR_MAX_SIZE_D = 0x2C,   /* be u32 */
    JCATTR_INIT_SPU   = 0x30,   /* be u32 */
    JCATTR_NAME       = 0x34,   /* be u32: char* EA (SetName) */
};

/* Host-side jobchain registry (the CellSpursJobChain guest struct is opaque
 * to the game; we track what we need beside it). */
#define MAX_JOBCHAINS 32
static struct {
    u32 jc_ea;        /* CellSpursJobChain EA (0 = free) */
    u32 entry_ea;     /* first command word EA */
    u16 size_desc;
    u16 max_grab;
    int run_count;
    volatile long running;   /* 1 while a host thread walks this chain */
} s_jobchains[MAX_JOBCHAINS];

static void jc_dump_commands(const char* tag, u32 ea, int max_words)
{
    printf("[cellSpurs] %s chain@0x%08X commands:", tag, ea);
    for (int i = 0; i < max_words; i++) {
        u64 cmd = vm_read64(ea + (u32)i * 8);
        printf("\n    [%2d] 0x%016llX", i, (unsigned long long)cmd);
        if (cmd == 0) { printf(" (halt/empty)"); break; }
    }
    printf("\n");
}

/* SDK ABI (cell/spurs/job_chain.h): the REVISIONS come first -- attr is r5.
 *   _cellSpursJobChainAttributeInitialize(jmRevision, sdkRevision, attr,
 *       jobChainEntry, sizeJobDescriptor, maxGrabbedJob, priorityTable,
 *       maxContention, [stack: autoRequestSpuCount, tag1, tag2,
 *       isFixedMemAlloc, maxSizeJobDescriptor, initialRequestSpuCount]) */
s32 _cellSpursJobChainAttributeInitialize(u32 jmRevision, u32 sdkRevision, u64 attr_ea,
                                          u64 entry_ea, u32 sizeJobDescriptor,
                                          u32 maxGrabbedJob, u64 prio_ea, u32 maxContention)
{
    if (!attr_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    vm_write32((u32)attr_ea + JCATTR_REVISION,   jmRevision);
    vm_write32((u32)attr_ea + JCATTR_SDKVERSION, sdkRevision);
    vm_write32((u32)attr_ea + JCATTR_ENTRY,      (u32)entry_ea);
    vm_write32((u32)attr_ea + JCATTR_SIZE_DESC,
               ((sizeJobDescriptor & 0xFFFFu) << 16) | (maxGrabbedJob & 0xFFFFu));
    for (int i = 0; i < 8; i++)
        *(vm_base + (u32)attr_ea + JCATTR_PRIORITY + i) =
            prio_ea ? *(vm_base + (u32)prio_ea + i) : 0;
    vm_write32((u32)attr_ea + JCATTR_MAX_CONT, maxContention);
    /* args 9+ (autoReadyCount, tag1, tag2, isFixedMemAlloc, maxSizeJobDescriptor,
     * initSpuCount) are on the guest stack, beyond the 8-GPR HLE adapter -- defaults. */
    vm_write32((u32)attr_ea + JCATTR_AUTO_RDY,   0);
    vm_write32((u32)attr_ea + JCATTR_TAG1,       0);
    vm_write32((u32)attr_ea + JCATTR_TAG2,       0);
    vm_write32((u32)attr_ea + JCATTR_FIXED_MEM,  0);
    vm_write32((u32)attr_ea + JCATTR_MAX_SIZE_D, 0);
    vm_write32((u32)attr_ea + JCATTR_INIT_SPU,   0);
    vm_write32((u32)attr_ea + JCATTR_NAME,       0);
    printf("[cellSpurs] _JobChainAttributeInitialize(attr=0x%08X entry=0x%08X sizeDesc=%u maxGrab=%u maxCont=%u)\n",
           (u32)attr_ea, (u32)entry_ea, sizeJobDescriptor, maxGrabbedJob, maxContention);
    return CELL_OK;
}

s32 cellSpursJobChainAttributeSetName(u64 attr_ea, u64 name_ea)
{
    if (!attr_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    vm_write32((u32)attr_ea + JCATTR_NAME, (u32)name_ea);
    printf("[cellSpurs] JobChainAttributeSetName(attr=0x%08X, \"%s\")\n",
           (u32)attr_ea, name_ea ? (const char*)(vm_base + (u32)name_ea) : "-");
    return CELL_OK;
}

/* Register (or re-register) a job chain handle. Shared by both Create forms. */
static s32 jc_register(u32 jc_ea, u32 entry_ea, u16 size_desc, u16 max_grab,
                       const char* who)
{
    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        if (!s_jobchains[i].jc_ea || s_jobchains[i].jc_ea == jc_ea) {
            s_jobchains[i].jc_ea     = jc_ea;
            s_jobchains[i].entry_ea  = entry_ea;
            s_jobchains[i].size_desc = size_desc;
            s_jobchains[i].max_grab  = max_grab;
            s_jobchains[i].run_count = 0;
            return CELL_OK;
        }
    }
    printf("[cellSpurs] %s: registry full\n", who);
    return CELL_OK;
}

s32 cellSpursCreateJobChainWithAttribute(u64 spurs_ea, u64 jc_ea, u64 attr_ea)
{
    if (!spurs_ea || !jc_ea || !attr_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    u32 entry   = vm_read32((u32)attr_ea + JCATTR_ENTRY);
    u32 sd_mg   = vm_read32((u32)attr_ea + JCATTR_SIZE_DESC);
    u32 name_ea = vm_read32((u32)attr_ea + JCATTR_NAME);

    {   /* Layout ground truth (same rationale as AddWorkloadWA). */
        static int _n = 0;
        if (_n < 3) {
            printf("[cellSpurs] CreateJobChainWA jc=0x%08X attr=0x%08X raw:", (u32)jc_ea, (u32)attr_ea);
            for (int o = 0; o < 0x40; o += 4) {
                if ((o & 15) == 0) printf("\n    +%02X:", o);
                printf(" %08X", vm_read32((u32)attr_ea + o));
            }
            printf("\n");
            if (entry && entry < 0x10000000u) jc_dump_commands("CreateJobChainWA", entry, 16);
        } else if (_n == 3) {
            printf("[cellSpurs] CreateJobChainWA raw dumps suppressed from here\n");
        }
        _n++;
    }
    printf("[cellSpurs] CreateJobChainWithAttribute(jc=0x%08X entry=0x%08X sizeDesc=%u maxGrab=%u name=\"%s\")\n",
           (u32)jc_ea, entry, sd_mg >> 16, sd_mg & 0xFFFFu,
           name_ea ? (const char*)(vm_base + name_ea) : "-");

    return jc_register((u32)jc_ea, entry, (u16)(sd_mg >> 16), (u16)(sd_mg & 0xFFFFu),
                       "CreateJobChainWithAttribute");
}

/* cellSpursCreateJobChain -- the no-attribute form, and the one the WWS job
 * manager's own wrapper calls. Same registration, with the fields passed
 * directly instead of read back out of a CellSpursJobChainAttribute:
 *
 *   cellSpursCreateJobChain(CellSpurs*, CellSpursJobChain*, const u64* entry,
 *                           u16 sizeJobDescriptor, u16 maxGrabbedJob,
 *                           const u8 priorityTable[8], u32 maxContention,
 *                           bool autoRequestSpuCount, u32 tag1, u32 tag2)
 *
 * tag1/tag2 are guest-stack args, past the 8-GPR HLE adapter; nothing here
 * needs them. Without this entry point the chain is never registered at all,
 * so the later kick finds "UNKNOWN chain (no Create seen)" and returns
 * CELL_OK having walked nothing -- and the title waits forever on SPU work
 * that was never started. Gran Turismo 5 Prologue parks its whole boot there. */
s32 cellSpursCreateJobChain(u64 spurs_ea, u64 jc_ea, u64 entry_ea,
                            u32 sizeJobDescriptor, u32 maxGrabbedJob,
                            u64 prio_ea, u32 maxContention,
                            u32 autoRequestSpuCount)
{
    (void)spurs_ea; (void)prio_ea;
    if (!jc_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 3)) {
        printf("[cellSpurs] CreateJobChain(jc=0x%08X entry=0x%08X sizeDesc=%u maxGrab=%u "
               "maxCont=%u autoReq=%u)\n",
               (u32)jc_ea, (u32)entry_ea, sizeJobDescriptor, maxGrabbedJob,
               maxContention, autoRequestSpuCount);
        if (entry_ea && (u32)entry_ea < 0x10000000u)
            jc_dump_commands("CreateJobChain", (u32)entry_ea, 16);
    }
    return jc_register((u32)jc_ea, (u32)entry_ea, (u16)sizeJobDescriptor,
                       (u16)maxGrabbedJob, "CreateJobChain");
}

/* ---------------------------------------------------------------------------
 * Job-chain execution
 *
 * A job chain is a u64 command stream (SDK cell/spurs/job_commands.h): the low
 * 3 bits select the opcode, and a nonzero word whose low 3 bits are 0 IS a job
 * pointer. The real jobchain policy module walks this on an SPU, fetching each
 * CellSpursJobHeader and running its binary.
 *
 * LBP's draw pipeline is built on this -- the jobs emit the GCM commands. With
 * the chain unimplemented the FIFO starves, the RSX `ref` fence stops advancing
 * and the game spins on it forever (the boot hang: ref frozen at 0x2B3 while
 * the chain sat un-run).
 *
 * We walk the stream on a host thread (one per chain; the real thing is async
 * on SPUs, so RunJobChain must not block the PPU) and push each job binary
 * through the same fingerprint -> lifted-SPU dispatch that already runs this
 * title's workload images.
 * -----------------------------------------------------------------------*/
enum {                              /* CellSpursJobHeader (48 B) */
    JH_EA_BINARY     = 0x00,        /* be u64: job binary EA (low 3 bits = flags) */
    JH_SIZE_BINARY   = 0x08,        /* be u16: binary size >> 4                   */
    JH_JOB_TYPE      = 0x2C,        /* u8                                         */
    JH_SIZE          = 0x30,
};

static void jc_run_one_job(u32 job_ea, int idx, u32 size_desc)
{
    u64 ea_bin_raw = vm_read64(job_ea + JH_EA_BINARY);
    u32 ea_bin     = (u32)(ea_bin_raw & ~7ull);          /* low 3 bits = flags */
    u32 size_bin   = ((vm_read32(job_ea + JH_SIZE_BINARY) >> 16) & 0xFFFFu) << 4;
    u8  job_type   = *(vm_base + job_ea + JH_JOB_TYPE);

    { static int _n = 0;
      if (_n < 8) {
          printf("[cellSpurs]   job[%d] @0x%08X eaBinary=0x%08X size=%u type=0x%02X hdr:",
                 idx, job_ea, ea_bin, size_bin, job_type);
          for (int o = 0; o < JH_SIZE; o += 4) {
              if ((o & 15) == 0) printf("\n      +%02X:", o);
              printf(" %08X", vm_read32(job_ea + o));
          }
          printf("\n");
      }
      _n++; }

    if (!ea_bin || !size_bin || ea_bin >= 0x10000000u) {
        static int _b = 0;
        if (PS3_LOG_FIRST(_b, 4))
            printf("[cellSpurs]   job[%d]: implausible binary (ea=0x%08X size=%u) -- skipped\n",
                   idx, ea_bin, size_bin);
        return;
    }
    /* A jobchain job is NOT a SPURS task: Sony's jm2 stages the whole working
     * set in local store and enters the job's CRT with r3 = CellSpursJobContext2*
     * and r4 = the job descriptor, both LS pointers. Dispatching it on the task
     * ABI (arg EA in r3) left it reading a zeroed context and parking with no
     * DMA traffic at all. spu_workload_dispatch_job reproduces jm2's staging.
     * Synchronous by design: a job runs to completion, and the chain's own
     * NEXT/CALL/RET commands are what order them. */
    spu_workload_dispatch_job(vm_base + ea_bin, size_bin, job_ea, size_desc);
}

/* Walk one chain's command stream. Bounded: a malformed or self-looping stream
 * must not spin a host thread forever. */
/* ---------------------------------------------------------------------------
 * Job guards
 *
 * A job chain can begin with a GUARD command (op 7, ext 7|(1<<3)), whose EA is
 * the CellSpursJobGuard. The chain BLOCKS there until the guard's notify count
 * reaches zero; the PPU releases it with cellSpursJobGuardNotify once the job's
 * parameters are ready. With autoReset the count is restored afterwards, so a
 * looping chain waits again on the next pass.
 *
 * These were unimplemented, and the walker fell through the GUARD command into
 * the default (ignore) case. Tokyo Jungle's "soc-job" chain is
 *
 *     [0] GUARD 0x02932C00      [1] JOB 0x02932D00
 *     [2] SYNC                  [3] NEXT -> [0]        (a loop)
 *
 * so the job ran immediately, on the first pass, against a parameter block the
 * game had not filled in yet -- 0x02937580 read back as all zeroes -- and the
 * SPU went on to compute a wild DMA address from it. Honouring the guard is
 * what makes "run this job when I say so" mean anything.
 * -----------------------------------------------------------------------*/

#define MAX_JOBGUARDS 32
static struct {
    u32 ea;          /* guest CellSpursJobGuard address (128-byte aligned) */
    u32 count;       /* notifications still outstanding                    */
    u32 reset;       /* value to restore when autoReset is set             */
    u32 pending;     /* notifications received, not yet consumed        */
    u32 auto_reset;
    int active;
} s_jobguards[MAX_JOBGUARDS];

static int jg_find(u32 ea)
{
    for (int i = 0; i < MAX_JOBGUARDS; i++)
        if (s_jobguards[i].active && s_jobguards[i].ea == ea) return i;
    return -1;
}

/* cellSpursJobGuardInitialize(CellSpursJobChain* jobChain,
 *                             CellSpursJobGuard* jobGuard,
 *                             u32 notifyCount, u8 requestSpuCount, u8 autoReset)
 * Argument order confirmed against the guest: r3 is the chain (0x02932A80,
 * the handle CreateJobChainWithAttribute registered) and r4 is the guard
 * (0x02932C00, the EA the chain's GUARD command carries). */
s32 cellSpursJobGuardInitialize(u64 jc_ea, u64 guard_ea, u32 notify_count,
                                u32 request_spu_count, u32 auto_reset)
{
    (void)jc_ea; (void)request_spu_count;
    u32 ea = (u32)guard_ea;
    if (!ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    int i = jg_find(ea);
    if (i < 0)
        for (i = 0; i < MAX_JOBGUARDS; i++) if (!s_jobguards[i].active) break;
    if (i >= MAX_JOBGUARDS) return CELL_SPURS_TASK_ERROR_AGAIN;

    s_jobguards[i].ea         = ea;
    s_jobguards[i].count      = notify_count;
    s_jobguards[i].reset      = notify_count;
    s_jobguards[i].pending    = 0;
    s_jobguards[i].auto_reset = auto_reset;
    s_jobguards[i].active     = 1;

    /* Mirror the count into guest memory. The SPU side reads the guard on
     * hardware; keeping the two consistent costs nothing and makes a guest-side
     * peek meaningful. */
    vm_write32(ea, notify_count);

    printf("[cellSpurs] JobGuardInitialize(guard=0x%08X chain=0x%08X notify=%u "
           "autoReset=%u)\n", ea, (u32)jc_ea, notify_count, auto_reset);
    return CELL_OK;
}

/* cellSpursJobGuardNotify(CellSpursJobGuard* jobGuard) -- one argument. */
s32 cellSpursJobGuardNotify(u64 guard_ea)
{
    u32 ea = (u32)guard_ea;
    int i = jg_find(ea);
    if (i < 0) {
        printf("[cellSpurs] JobGuardNotify(0x%08X) -- unknown guard\n", ea);
        return CELL_SPURS_TASK_ERROR_INVAL;
    }
    /* Count notifications as CREDITS rather than decrementing to a floor of
     * zero. The guard used to reload its count at the moment the walker
     * OBSERVED zero, which threw away any notify that arrived while the job
     * was still running -- the title notified 6 times and the chain completed
     * 2 laps, so the thread waiting on the other 4 completions never woke. */
    s_jobguards[i].pending++;
    { u32 remaining = (s_jobguards[i].pending >= s_jobguards[i].reset)
                    ? 0u : s_jobguards[i].reset - s_jobguards[i].pending;
      s_jobguards[i].count = remaining;
      vm_write32(ea, remaining); }
    { static int _n = 0;
      if (PS3_LOG_FIRST(_n, 8))
          printf("[cellSpurs] JobGuardNotify(0x%08X) -> %u remaining\n",
                 ea, s_jobguards[i].count); }
    return CELL_OK;
}

/* cellSpursJobGuardReset(CellSpursJobGuard*) -- restore the initial count. */
s32 cellSpursJobGuardReset(u64 guard_ea)
{
    u32 ea = (u32)guard_ea;
    int i = jg_find(ea);
    if (i < 0) return CELL_SPURS_TASK_ERROR_INVAL;
    s_jobguards[i].count = s_jobguards[i].reset;
    vm_write32(ea, s_jobguards[i].count);
    return CELL_OK;
}

/* Wait for a guard to be released. Returns 1 if it opened, 0 on timeout (the
 * chain then gives up this pass rather than spinning the walker thread
 * forever). An unknown guard opens immediately -- a chain guarded by something
 * we never saw initialised must not deadlock the walker. */
static int jg_wait(u32 ea)
{
    int i = jg_find(ea);
    if (i < 0) return 1;
    for (int spin = 0; spin < 20000; spin++) {     /* ~20 s at 1 ms */
        if (s_jobguards[i].pending >= s_jobguards[i].reset) {
            /* Consume exactly one release worth of credits, so notifies that
             * arrived during the previous lap still count. */
            s_jobguards[i].pending -= s_jobguards[i].reset;
            if (!s_jobguards[i].auto_reset) s_jobguards[i].reset = 0;
            s_jobguards[i].count = s_jobguards[i].reset;
            vm_write32(ea, s_jobguards[i].count);
            return 1;
        }
#ifdef _WIN32
        Sleep(1);
#else
        usleep(1000);
#endif
    }
    printf("[cellSpurs] guard 0x%08X still closed after 20 s -- chain gives up\n", ea);
    return 0;
}

/* Tell the application a lap of chain work is done.
 *
 * Timing is the whole point here. The obvious place is after the walk
 * FINISHES, but a guarded chain never finishes: it loops back to its GUARD and
 * blocks for the next notify. Tokyo Jungle notifies the guard, then waits on
 * this queue, and would only notify again after the event arrives -- so
 * signalling at walker exit deadlocks both sides. Signal when the WORK
 * completes: at END, and on reaching a guard with jobs run this lap. */
/* __declspec(thread) for MSVC only: MinGW GCC ignores it, which would make
 * these process-wide. spurs_job.c and cellSpurs.c must agree. */
#if defined(_MSC_VER)
#  define SPURS_JOB_TLS __declspec(thread)
#else
#  define SPURS_JOB_TLS __thread
#endif
extern SPURS_JOB_TLS uint32_t g_spurs_job_mbox, g_spurs_job_mbox_intr, g_spurs_job_cmd;
extern SPURS_JOB_TLS int g_spurs_job_mbox_valid;

/* SPURS_EVENT_D3=<n>: probe. The value a job query returns to the PPU is read
 * from the completion event's data3 field (the guest stores r7 at sp+0xB8 and
 * reads the count back from sp+0xBC). This lets that be confirmed by observing
 * the returned count change, without having to guess the real value first. */
static int d3_probe_valid = 0;
static u64 spurs_event_data3_probe(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("SPURS_EVENT_D3");
                 d3_probe_valid = e ? 1 : 0; v = e ? atoi(e) : 0; }
    return (u64)(unsigned)v;
}

static void jc_signal_done(u32 jc_ea, int job_index)
{
    /* Carry the job's mailbox answer in the completion event. On hardware the
     * SPU's outbound/interrupt mailbox is what the SPURS event delivers; a
     * synthetic payload means the caller reads back zero for whatever it
     * asked. Keep the chain EA in data1 for anything that used it.
     *
     * data2 is WHICH job finished: the PPU side of a job chain counts on it.
     * GT5P's audio service does
     *     do { JobGuardNotify; receive(q); i = data2; run_callback(i); }
     *     while (i + 1 < queued);
     * so a data2 pinned at 0 never ends that loop -- with the chain's lwmutex
     * held, which blocks the main thread's teardown behind it. A chain-level
     * signal (job_index < 0) sends 0. */
    u64 d2 = (u64)(unsigned)(job_index < 0 ? 0 : job_index);
    u64 mbox = 0, d3 = 0;
    (void)spurs_event_data3_probe();   /* prime d3_probe_valid */
    /* A PPU-side query submits a job and reads the reply out of the completion
     * event's data3 (the guest stores r7 at sp+0xB8 and reads the value back
     * from sp+0xBC, the low half). Tokyo Jungle asks each DSP module for its
     * input and output bus count this way -- commands 0x105 and 0x106 -- and
     * the SPU answers both in its outbound mailbox. We computed that mailbox
     * and then dropped it, pushing 0, so every module registered with a bus
     * count of 0 and the bus setup rejected the first bus it was asked for
     * ("sgxbus.c: out of range bus"): the check errors when count < requested,
     * and 0 < 1.
     *
     * Only the two count queries are forwarded. Neighbouring commands
     * (0x102/0x103/0x104) reply with LS ADDRESSES rather than counts, and
     * func_00201D38 stores each reply into module+0x1C/+0x20/+0x24. The
     * mailbox never goes in data2, which is the job index above: a mailbox
     * value there would end the consumer's wait early. */
    enum { SGX_Q_IN_BUSES = 0x105, SGX_Q_OUT_BUSES = 0x106 };
    const int answers_a_count = (g_spurs_job_cmd == SGX_Q_IN_BUSES ||
                                 g_spurs_job_cmd == SGX_Q_OUT_BUSES);
    if (g_spurs_job_mbox_valid) {
        mbox = g_spurs_job_mbox;
        d3 = g_spurs_job_mbox_intr; (void)d3;
        g_spurs_job_mbox_valid = 0;
    }
    for (int i = 0; i < s_spurs_event_queue_n; i++) {
        int rc = sys_event_queue_push_by_id(s_spurs_event_queue[i],
                                            SPURS_EVENT_PORT, jc_ea, d2,
                                            d3_probe_valid
                                                ? spurs_event_data3_probe()
                                                : (answers_a_count ? mbox : 0));
        static int n = 0;
        if (PS3_LOG_FIRST(n, 8))
            printf("[cellSpurs] chain 0x%08X job %d done -> event queue %u "
                   "(data2=%llu rc=%d)\n",
                   jc_ea, job_index, s_spurs_event_queue[i],
                   (unsigned long long)d2, rc);
    }
}

static void jc_execute(u32 entry_ea, u32 jc_ea, u32 size_desc)
{
    u32 pc = entry_ea, ret_pc = 0;
    int jobs = 0;
    /* Bound IDLE steps, not total steps. A SPURS job chain is frequently a
     * SERVICE LOOP -- guard, job, sync, next, repeat -- and is meant to run for
     * the lifetime of the subsystem. A flat cap on total commands therefore
     * kills a perfectly healthy chain: Tokyo Jungle's audio chain hit it after
     * 1332 jobs and its sound pipeline simply stopped. What actually indicates
     * a malformed chain is spinning through commands WITHOUT running a job, so
     * count that instead and reset it whenever real work happens. */
    int idle = 0;
    for (;; idle++) {
        if (idle > 4096) break;
        u64 cmd = vm_read64(pc);
        u32 op  = (u32)(cmd & 7);
        u32 ext = (u32)(cmd & 127);

        if (cmd != 0 && op == 0) {                    /* JOB */
            { extern u32 g_spurs_job_ls_handle; g_spurs_job_ls_handle = jc_ea; }
            int idx = jobs++;
            jc_run_one_job((u32)(cmd & ~7ull), idx, size_desc);
            idle = 0;                    /* real work: the chain is healthy */
            /* Signal per JOB, not per lap. The application waits once for each
             * unit of work it queued -- this title notified the guard 7 times
             * and sat in event_queue_receive 30 times -- so batching the
             * completion into one event per pass leaves it waiting for
             * completions that, from its point of view, never arrive. */
            jc_signal_done(jc_ea, idx);
            pc += 8; continue;
        }
        if (op == 1) { pc = (u32)(cmd & ~7ull); continue; }   /* RESET_PC */
        if (op == 3) { pc = (u32)(cmd & ~7ull); continue; }   /* NEXT     */
        if (op == 4) { ret_pc = pc + 8; pc = (u32)(cmd & ~7ull); continue; }  /* CALL */
        if (op == 7) {
            if (ext == (7 | (15 << 3))) {                     /* END */
                printf("[cellSpurs] chain 0x%08X: END after %d job(s)\n", jc_ea, jobs);
                if (jobs) jc_signal_done(jc_ea, jobs - 1);
                return;
            }
            if (ext == (7 | (14 << 3))) {                     /* RET */
                if (!ret_pc) return;
                pc = ret_pc; ret_pc = 0; continue;
            }
            if (ext == (7 | (0 << 3))) {                      /* ABORT */
                printf("[cellSpurs] chain 0x%08X: ABORT\n", jc_ea);
                return;
            }
        }
        if (op == 7 && ext == (7 | (1 << 3))) {           /* GUARD */
            u32 g_ea = (u32)(cmd & ~127ull);
            if (!jg_wait(g_ea)) return;                  /* still closed */
            pc += 8; continue;
        }
        /* NOP(0) / SYNC+LWSYNC(2, one virtual SPU: nothing to wait for) /
         * FLUSH(5) / JOBLIST(6, nested arrays TODO) / SET_LABEL */
        pc += 8;
    }
    printf("[cellSpurs] chain 0x%08X: 4096 commands with no job run after %d "
           "job(s) -- malformed?\n",
           jc_ea, jobs);
}

static DWORD WINAPI jc_thread(LPVOID p)
{
    int slot = (int)(intptr_t)p;
    /* TIMING PROBE (SPURS_JC_DELAY=ms): the real jm2 chain walker is async and
     * picks up jobs as the PPU appends them + fills their descriptors. Our walk
     * is one-shot; if it reads descriptors before the PPU populates the I/O
     * (n_dma=0, empty ioBuffer), deferring the walk should let real I/O appear.
     * Confirms timing-vs-never before committing to the async rewrite. */
    { const char* d = getenv("SPURS_JC_DELAY");
      if (d && *d) Sleep((unsigned)atoi(d)); }
    jc_execute(s_jobchains[slot].entry_ea, s_jobchains[slot].jc_ea,
               s_jobchains[slot].size_desc);
    s_jobchains[slot].running = 0;
    /* Tell the application the chain is done. Without this the walk finishes
     * in silence and a thread waiting on the attached queue never runs again. */
    jc_signal_done(s_jobchains[slot].jc_ea, -1);
    return 0;
}

/* cellSpursRunJobChain -- start job chain execution (async, like the real one). */
/* cellSpursRunJobChain(const CellSpursJobChain* jobChain) -- ONE argument.
 *
 * This was declared (spurs, jobChain), so the ABI adapter fed it r3=spurs,
 * r4=<whatever>, and the chain it looked up was r4 -- never the handle
 * CreateJobChainWithAttribute registered. Every run logged
 * "UNKNOWN chain (no Create seen)" and returned CELL_OK without walking
 * anything, so the title sat in event_queue_receive waiting for SPU work that
 * was never started. Tokyo Jungle blocks its whole boot there.
 *
 * Verified against the guest: Create takes the chain in r4 (r3 is the CellSpurs)
 * and passes 0x02932A80; Run then arrives with r3=0x02932A80. Join and Shutdown
 * are the same one-argument shape. */
static s32 jc_start(u64 jc_ea, const char* who)
{
    static int s_off = -1;
    if (s_off < 0) s_off = getenv("PS3_NO_JOBCHAIN") ? 1 : 0;

    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        if (s_jobchains[i].jc_ea != (u32)jc_ea) continue;
        s_jobchains[i].run_count++;
        if (s_jobchains[i].run_count <= 3) {
            printf("[cellSpurs] %s(jc=0x%08X) run#%d entry=0x%08X\n",
                   who, (u32)jc_ea, s_jobchains[i].run_count, s_jobchains[i].entry_ea);
            jc_dump_commands(who, s_jobchains[i].entry_ea, 16);
        }
        if (s_off || !s_jobchains[i].entry_ea) return CELL_OK;
        /* Coalesce: a chain already being walked must not start twice. */
        if (_InterlockedCompareExchange(&s_jobchains[i].running, 1, 0) == 0) {
            HANDLE th = CreateThread(NULL, 1u << 20, jc_thread, (LPVOID)(intptr_t)i, 0, NULL);
            if (th) CloseHandle(th);
            else s_jobchains[i].running = 0;
        }
        return CELL_OK;
    }
    printf("[cellSpurs] %s(jc=0x%08X) -- UNKNOWN chain (no Create seen)\n", who, (u32)jc_ea);
    return CELL_OK;
}

s32 cellSpursRunJobChain(u64 jc_ea)
{
    return jc_start(jc_ea, "RunJobChain");
}

/* cellSpursShutdownJobChain(CellSpursJobChain*) -- the other half of the pair.
 *
 * A title that starts a chain with Run/Kick ends it with Shutdown, then blocks
 * in Join until the chain has actually stopped. Leaving Shutdown unimplemented
 * is not harmless: the import logs UNIMPLEMENTED and returns whatever was in
 * r3, so the caller reads a garbage result for "did the shutdown take?" and a
 * title that checks it can decide the subsystem failed and tear itself down.
 *
 * Clearing `running` is what makes the pair honest: the host walker stops
 * grabbing new work, and the Join that follows has something true to observe.
 * Found in Tokyo Jungle, whose sound engine shuts its chain down during init
 * and then reports "failed to recv data from SPU" when the handshake does not
 * complete. */
s32 cellSpursShutdownJobChain(u64 jc_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] ShutdownJobChain(jc=0x%08X)\n", (u32)jc_ea);
    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        if (s_jobchains[i].jc_ea == (u32)jc_ea) {
            s_jobchains[i].running = 0;   /* stop the walker; Join can now succeed */
            return CELL_OK;
        }
    }
    /* Not one of ours: still CELL_OK -- the chain is, trivially, not running. */
    return CELL_OK;
}

/* cellSpursJoinJobChain(const CellSpursJobChain*) -- one argument, as above. */
s32 cellSpursJoinJobChain(u64 jc_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] JoinJobChain(jc=0x%08X)\n", (u32)jc_ea);
    /* Run/Kick walk the chain on a host thread, so Join has to wait for it.
     * Returning at once told the title its jobs were done while they were
     * still running. The Simpsons Arcade Game runs and joins a chain every
     * frame, and those jobs DMA the fragment programs and vertices of draws
     * already queued in the FIFO: the RSX drain then reached the draws first
     * (black frames, glyph quads built from half-written vertices), and the
     * next frame's Run was coalesced away while this walker was still busy,
     * so that frame's data was never written at all. */
    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        if (s_jobchains[i].jc_ea != (u32)jc_ea) continue;
        while (s_jobchains[i].running) {
#ifdef _WIN32
            Sleep(0);
#else
            usleep(0);
#endif
        }
    }
    return CELL_OK;
}

s32 cellSpursJobChainGetError(u64 jc_ea, u64 cause_out_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] JobChainGetError(jc=0x%08X)\n", (u32)jc_ea);
    if (cause_out_ea) vm_write32((u32)cause_out_ea, 0);
    return CELL_OK;
}

/* cellSpursKickJobChain(CellSpursJobChain* jobChain, u8 numReadyCount)
 *
 * Two arguments, jobChain in r3 -- the same one-handle shape as Run/Join, not
 * (spurs, jobChain). It is the *other* way a title starts a chain: Run for one
 * that was created ready to go, Kick to hand the SPUs another `numReadyCount`
 * units of an already-created chain. Titles built on the WWS job manager use
 * Kick, so leaving this a no-op meant their chains were created and then never
 * walked -- which looks exactly like a hang with no error anywhere. */
s32 cellSpursKickJobChain(u64 jc_ea, u32 numReadyCount)
{
    (void)numReadyCount;
    return jc_start(jc_ea, "KickJobChain");
}

/* =========================================================================
 * SPURS queues (PPU<->SPU bounded FIFO; LBP's audio instance uses these).
 * Log-only bring-up: capture the shapes before wiring real state.
 * =====================================================================*/

/* SDK ABI (cell/spurs/queue.h):
 *   _cellSpursQueueInitialize(CellSpurs*, CellSpursTaskset*, CellSpursQueue*,
 *       const void* buffer, u32 size, u32 depth, CellSpursQueueDirection) */
s32 _cellSpursQueueInitialize(u64 spurs_ea, u64 taskset_ea, u64 queue_ea,
                              u64 buffer_ea, u32 size, u32 depth, u32 direction)
{
    (void)spurs_ea;
    if (!queue_ea || !buffer_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (!size || !depth)         return CELL_SPURS_TASK_ERROR_INVAL;

    /* Same 128-byte big-endian line as the LF variant below, and the title's
     * own call says so: it passes q=0x032B2980 with buffer=0x032B2A00, exactly
     * 0x80 apart, just as its LFQueue passes 0x4059FD00/0x4059FD80. The
     * consumer is task 5 (image 1), whose CellSpursTaskArgument points into
     * this same 0x032B2xxx block and which reads the line with GETLLAR/PUTLLC,
     * so leaving it uninitialised handed recompiled SPU code a zero-depth
     * queue to reason about. */
    uint32_t q = (uint32_t)queue_ea;
    for (uint32_t o = 0; o < 128; o += 4) vm_write32(q + o, 0);
    /* W3 at +0x0C is the ring modulus the consumer reduces indices by: the
     * empty test is (W1-W0) mod 2*W3 and the buffer slot is index mod W3
     * (derived at 0x12914..0x129B8). Leaving it zero degenerated both and made
     * the queue look permanently empty no matter what a producer wrote. */
    vm_write32(q + 0x0C, depth);
    vm_write32(q + 0x10, size);
    vm_write32(q + 0x14, depth);
    vm_write64(q + 0x18, (u64)(uint32_t)buffer_ea);
    /* NOT direction at +0x24 and NOT init at +0x2C. Both sit inside the
     * 16-byte group at +0x20..+0x2F that the consumer owns and shifts wholesale
     * (shlqbyi <group>,1 at 0x12A0C). The trace shows the two values we used to
     * write there marching through it one byte per dequeue --
     *   +0x24: 00000002 -> 00000200 -> 00020000 -> 02000000
     *   +0x2C: 00000001 -> 00000100 -> 00010000 -> 01000000
     * -- i.e. we were feeding garbage into the SPU's own state every cycle.
     * Whatever holds direction/init, it is not these offsets. */
    vm_write64(q + 0x70, (u64)(uint32_t)taskset_ea);
    memset(vm_base + (uint32_t)buffer_ea, 0, (size_t)size * depth);

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8))
        printf("[cellSpurs] _QueueInitialize(taskset=0x%08X q=0x%08X buf=0x%08X size=%u depth=%u dir=%u) -> BE line written\n",
               (u32)taskset_ea, (u32)queue_ea, (u32)buffer_ea, size, depth, direction);
    return CELL_OK;
}

s32 cellSpursQueueClear(u64 queue_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] QueueClear(q=0x%08X)\n", (u32)queue_ea);
    return CELL_OK;
}

/* SDK ABI: cellSpursQueueSize(CellSpursQueue*, unsigned int* size): the number of entries in the queue.
 *
 * Without a handler the import was unresolved: it returned CELL_OK without writing *size, so a title that waits for a
 * queue to drain (QueueSize, then a short sleep while the size is above zero) read stale stack and waited out its whole
 * retry budget every frame. The occupancy is the ring's: W0 (+0x00) the pop index, W1 (+0x04) the push index, both
 * normalised (~v marks an operation in progress) and running modulo 2*W3 (+0x0C, the depth), the same model
 * cellSpursQueuePushBody uses. A queue with no depth was never initialised. */
s32 cellSpursQueueSize(u64 queue_ea, u64 size_ea)
{
    if (!queue_ea || !size_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (queue_ea & 0x7F)       return CELL_SPURS_TASK_ERROR_ALIGN;

    uint32_t q   = (uint32_t)queue_ea;
    int32_t  w0  = (int32_t)vm_read32(q + 0x00);
    int32_t  w1  = (int32_t)vm_read32(q + 0x04);
    int32_t  mod = (int32_t)vm_read32(q + 0x0C);
    if (mod <= 0) return CELL_SPURS_TASK_ERROR_INVAL;

    int32_t  pop  = (w0 < 0) ? ~w0 : w0;
    int32_t  push = (w1 < 0) ? ~w1 : w1;
    uint32_t n    = (uint32_t)((pop > push) ? push - pop + 2 * mod : push - pop);
    vm_write32((uint32_t)size_ea, n);

    static int _n = 0;
    if (_n < 8 || (n && _n < 64))
        printf("[cellSpurs] QueueSize(q=0x%08X) -> %u (pop=%d push=%d mod=%d)\n", q, n, pop, push, mod);
    _n++;
    return CELL_OK;
}

/* SDK ABI: cellSpursQueuePushBody(CellSpursQueue*, const void* buffer, bool isBlocking) */
s32 cellSpursQueuePushBody(u64 queue_ea, u64 data_ea, u32 isBlocking)
{
    /* SPURS_QUEUE_PUSH=1 -- EXPERIMENT, off by default.
     *
     * A deliberately self-revealing probe rather than a finished push. The
     * waiter half of the protocol is known (see PROGRESS.md phase 19): the
     * 16-byte group at queue+0x20 is a ring of blocked task ids, byte[0] the
     * count and byte[13] the cursor. The DATA half is not: which ring slot an
     * element belongs in has never been observed, because nothing has ever
     * pushed and so the consumer has never taken its non-empty path.
     *
     * So push into a CANDIDATE slot (a counter kept in the push1 half of the
     * line at +0x0C), wake the registered waiter, and let the consumer's own
     * DMA say where it actually looks. Its read address names the correct slot
     * whether or not the guess was right, which turns one run into the answer.
     * Everything is logged for that reason. */
    static int s_exp = -1;
    if (s_exp < 0) s_exp = getenv("SPURS_QUEUE_PUSH") ? 1 : 0;

    static int _n = 0;
    if (!s_exp) {
        if (_n < 8)
            printf("[cellSpurs] QueuePushBody(q=0x%08X data=0x%08X blocking=%u)\n",
                   (u32)queue_ea, (u32)data_ea, isBlocking);
        else if (_n == 8)
            printf("[cellSpurs] QueuePushBody further logs suppressed\n");
        _n++;
        return CELL_OK;
    }

    if (!queue_ea || !data_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    uint32_t q   = (uint32_t)queue_ea;
    uint32_t sz  = vm_read32(q + 0x10);
    uint32_t dep = vm_read32(q + 0x14);
    uint32_t buf = (uint32_t)vm_read64(q + 0x18);
    uint32_t tsp = (uint32_t)vm_read64(q + 0x70);      /* eaSignal: taskset */
    if (!sz || !dep || !buf) return CELL_SPURS_TASK_ERROR_INVAL;

    /* Derived ring model (see PROGRESS.md phase 22). Working the dataflow of
     * the consumer's decision at 0x12914..0x129D0 backwards:
     *
     *   r11 = normalise(W0)        W0 = queue+0x00
     *   r2  = normalise(W1)        W1 = queue+0x04
     *   r60 = W3                   W3 = queue+0x0C
     *     where normalise(v) is  cgti/nor/selb  ==  (v >= 0 ? v : ~v)
     *
     *   r81 = r2 - r11
     *   r79 = (r2 + r60) - (r11 - r60)  =  r2 - r11 + 2*r60
     *   r68 = (r11 > r2) ? r79 : r81    =  (r2 - r11) mod 2*r60
     *   ceqi r77, r68, 0                -> the EMPTY test
     *
     * and, separately at 0x129A8..0x129B8,
     *
     *   r14 = (r60 > r11) ? r11 : r11 - r60   =  index mod r60
     *
     * which is the buffer slot. So this is an ordinary ring: W0 is the pop
     * index, W1 the push index, indices run modulo 2*W3, and the slot is the
     * index modulo W3 -- the standard scheme that keeps "full" distinguishable
     * from "empty". W3 is therefore the depth.
     *
     * And that is the bug: the initialiser left queue+0x0C at ZERO, so r60 = 0
     * and the whole computation degenerates -- occupancy is (W1-W0) mod 0 and
     * the slot is index mod 0. With both indices at 0 the empty test is
     * trivially true, which is precisely why the consumer parked every time and
     * never once read the element buffer, whatever the producer wrote. */
    uint8_t* qp = vm_base + q;

    int32_t  sync  = (int32_t)vm_read32(q + 0x00);          /* W0, pop  */
    int32_t  tail  = (int32_t)vm_read32(q + 0x04);          /* W1, push */
    int32_t  mod   = (int32_t)vm_read32(q + 0x0C);          /* W3       */
    if (mod <= 0) mod = (int32_t)dep;                       /* pre-fix queues */

    int32_t  nsync = (sync < 0) ? ~sync : sync;             /* normalise */
    int32_t  cur   = (tail < 0) ? ~tail : tail;
    uint32_t slot  = (uint32_t)(cur % mod);

    memcpy(vm_base + buf + (size_t)slot * sz, vm_base + (uint32_t)data_ea, sz);

    int32_t  nxt   = (cur + 1) % (2 * mod);
    int32_t  ntail = nxt;
    vm_write32(q + 0x04, (uint32_t)ntail);

    /* Waiter ring at +0x20: byte[0] = count, byte[1..12] = task ids. */
    uint32_t waiters = qp[0x20];
    int woke = -1;
    if (waiters > 0 && waiters <= 3 && tsp) {
        /* The entry area is m_bs[1..3] ONLY -- bytes 0x21..0x23. Shifting the
         * whole 16-byte group (as a first cut of this did) walks straight over
         * direction at +0x24 and init at +0x2C and corrupts the header; the
         * trace caught it as direction turning from 00000002 into 00020000. */
        woke = qp[0x21];
        qp[0x21] = qp[0x22];
        qp[0x22] = qp[0x23];
        qp[0x23] = 0;
        qp[0x20] = (uint8_t)(waiters - 1);
        extern void spu_taskset_signal_task(uint32_t taskset_ea, uint32_t taskId);
        spu_taskset_signal_task(tsp, (uint32_t)woke);
    }

    if (PS3_LOG_FIRST(_n, 16))
        printf("[cellSpurs] QueuePush#%d q=0x%08X slot=%u (cur=%u->%u) buf=0x%08X+0x%X "
               "size=%u depth=%u waiters=%u woke=%d sync=%d/%d tail=%d->%d taskset=0x%08X\n",
               _n, q, slot, cur, nxt, buf, slot * sz, sz, dep, waiters, woke, sync, nsync, tail, ntail, tsp);
    return CELL_OK;
}

/* =========================================================================
 * Misc SPURS surface the title links (logged CELL_OK stubs).
 * =====================================================================*/

s32 cellSpursRequestIdleSpu(u64 spurs_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 4)) printf("[cellSpurs] RequestIdleSpu(spurs=0x%08X)\n", (u32)spurs_ea);
    return CELL_OK;
}

s32 cellSpursGetInfo(u64 spurs_ea, u64 info_ea)
{
    struct SpursInst* si = spurs_inst_find((u32)spurs_ea);
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 4)) printf("[cellSpurs] GetInfo(spurs=0x%08X info=0x%08X)\n", (u32)spurs_ea, (u32)info_ea);
    if (info_ea) {
        vm_write32((u32)info_ea, si ? si->nspus : 1);   /* nSpus */
        for (int o = 4; o < 0x28; o += 4) vm_write32((u32)info_ea + o, 0);
    }
    return CELL_OK;
}

s32 cellSpursSetExceptionEventHandler(u64 spurs_ea, u64 handler_ea, u64 arg_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 4))
        printf("[cellSpurs] SetExceptionEventHandler(spurs=0x%08X handler=0x%08X)\n",
               (u32)spurs_ea, (u32)handler_ea);
    return CELL_OK;
}

s32 cellSpursGetWorkloadInfo(u64 spurs_ea, u32 wid, u64 info_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] GetWorkloadInfo(wid=%u info=0x%08X)\n", wid, (u32)info_ea);

    if (!spurs_ea || !info_ea) {
        audio_chronology_workload(spurs_ea,wid,info_ea,CELL_SPURS_CORE_ERROR_NULL_POINTER,0,0,0);
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    }
    if (wid >= CELL_SPURS_MAX_WORKLOAD || !s_workloads[wid].in_use) {
        audio_chronology_workload(spurs_ea,wid,info_ea,CELL_SPURS_CORE_ERROR_INVAL,0,0,0);
        return CELL_SPURS_CORE_ERROR_INVAL;
    }

    /* CellSpursWorkloadInfo is a GUEST out-buffer (cell/spurs/workload_types.h),
     * big-endian, 32-bit pointers. This used to return CELL_OK writing NOTHING,
     * so the guest read whatever stale bytes sat at info_ea as the descriptor.
     * Fill the header from our workload mirror + the live BE instance counters;
     * zero the pointer/name/hook fields we do not track. Byte fields are single
     * bytes (endian-neutral); multi-byte fields go through vm_write* (BE). */
    const SpursWorkload* w = &s_workloads[wid];
    u32 base = (u32)info_ea;
    for (u32 o = 0; o < 0x30; o += 4) vm_write32(base + o, 0);   /* header clean */

    vm_write64(base + 0x00, w->data);                            /* data        */
    for (int b = 0; b < 8 && b < CELL_SPURS_MAX_SPU; b++)
        *(vm_base + base + 0x08 + b) = w->priority[b];           /* priority[8] */
    vm_write32(base + 0x10, (u32)(uintptr_t)w->pm);              /* policyModule (32-bit EA) */
    vm_write32(base + 0x14, w->sizePm);                          /* sizePolicyModule */
    /* Taskset Attribute2's name is the workload instance name. Other workload
     * paths currently leave name_ea zero, preserving their previous output. */
    vm_write32(base + 0x1C, w->name_ea);

    u32 se = (u32)spurs_ea;
    u8 ac_contention = *(vm_base + se + SPURS_WKL_CURCONT + wid);
    *(vm_base + base + 0x20) = ac_contention;  /* contention   */
    *(vm_base + base + 0x21) = (u8)w->minContention;                       /* minContention */
    *(vm_base + base + 0x22) = (u8)w->maxContention;                       /* maxContention */
    u8 ac_ready = *(vm_base + se + SPURS_WKL_READY1 + wid);
    *(vm_base + base + 0x23) = ac_ready;   /* readyCount   */
    u8 ac_idle = *(vm_base + se + SPURS_WKL_IDLE2 + wid);
    *(vm_base + base + 0x24) = ac_idle;   /* idleSpuRequest */
    u32 sig = vm_read32(se + SPURS_WKL_SIGNAL1) >> 16;
    *(vm_base + base + 0x25) = (sig & (0x8000u >> wid)) ? 1 : 0;           /* hasSignal    */
    audio_chronology_workload(spurs_ea,wid,info_ea,CELL_OK,ac_contention,ac_ready,ac_idle);
    return CELL_OK;
}

s32 cellSpursShutdownWorkload(u64 spurs_ea, u32 wid)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] ShutdownWorkload(wid=%u)\n", wid);
    return CELL_OK;
}

s32 cellSpursWaitForWorkloadShutdown(u64 spurs_ea, u32 wid)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] WaitForWorkloadShutdown(wid=%u)\n", wid);
    return CELL_OK;
}

/* =========================================================================
 * Task LS patterns and context save area sizing.
 *
 * Saints Row 2 builds every taskset through this sequence (func_009F56E0):
 *
 *   _cellSpursTasksetAttributeInitialize(attr, ...)
 *   cellSpursTasksetAttributeSetName(attr, name)
 *   cellSpursTasksetAttributeSetTasksetSize(attr, size)
 *   cellSpursCreateTasksetWithAttribute(spurs, taskset, attr)
 *   ...
 *   _cellSpursQueueInitialize(...) / cellSpursQueueAttachLv2EventQueue(q)
 *   cellSpursTaskGetReadOnlyAreaPattern(&ro,   elf)
 *   cellSpursTaskGetContextSaveAreaSize (&size, &ls)   ls = default & ~ro
 *   _cellSpursTaskAttributeInitialize(attr2, .., size, &ls, ..)
 *
 * The ABI of the last two is not guesswork -- it is readable straight off the
 * call site. At 0x009F5878 the caller sets r3 = sp+0x70 and r4 = r25, where
 * r25 = sp+0x90 (set at 0x009F5744) is exactly the 16-byte pattern the two
 * `andc`+`std` pairs at 0x009F5888..0x009F5894 had just built. After the call
 * it does `lwz r11, 0x70(r1)` -- reading a u32 back out of r3 -- checks it
 * against 0x2D400 and bails if it does not fit, then stores the size and the
 * pattern pointer side by side at sp+0x84/sp+0x88 for the task attribute. So:
 *
 *   s32 cellSpursTaskGetContextSaveAreaSize(u32* size_out,
 *                                           const CellSpursTaskLsPattern* ls);
 *
 * A task's context save area holds the SPU register file plus every 2 KB local
 * store block the task may dirty; the read-only blocks (its code/rodata, which
 * can simply be reloaded from the ELF) are masked out by the caller first.
 * Local store is 256 KB and the pattern is 128 bits, so one bit == 2 KB.
 * =====================================================================*/

#define SPURS_LS_BLOCK      2048u    /* 256 KB local store / 128 pattern bits */
#define SPURS_CTX_HDR       2048u    /* 128 SPU registers x 16 bytes          */
#define SPURS_CTX_ALIGN     128u     /* CELL_SPURS_TASK_CONTEXT_SAVE_AREA_ALIGN */

/* cellSpursTaskGetReadOnlyAreaPattern(CellSpursTaskLsPattern* pattern,
 *                                     const void* elf)
 *
 * Mark the local-store blocks covered by the image's NON-writable PT_LOAD
 * segments. The caller clears these out of its default pattern, so anything we
 * fail to report simply ends up saved as well -- costing context space, never
 * correctness. Bit numbering is PPC-style (bit 0 = MSB of the first word), and
 * the size path below only ever popcounts the result, so a bit-order mistake
 * here cannot change the computed size.
 */
s32 cellSpursTaskGetReadOnlyAreaPattern(u64 pattern_ea, u64 elf_ea)
{
    if (!pattern_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    u64 word[2] = { 0, 0 };

    if (elf_ea) {
        const uint8_t* img = vm_base + (uint32_t)elf_ea;
        if (img[0] == 0x7F && img[1] == 'E' && img[2] == 'L' && img[3] == 'F' &&
            img[4] == 1 /*ELFCLASS32*/ && img[5] == 2 /*ELFDATA2MSB*/) {
            uint32_t e_phoff = ((uint32_t)img[0x1C] << 24) | ((uint32_t)img[0x1D] << 16) |
                               ((uint32_t)img[0x1E] << 8)  |  (uint32_t)img[0x1F];
            uint16_t e_phentsize = (uint16_t)((img[0x2A] << 8) | img[0x2B]);
            uint16_t e_phnum     = (uint16_t)((img[0x2C] << 8) | img[0x2D]);
            if (e_phentsize < 0x20) e_phentsize = 0x20;

            for (uint16_t i = 0; i < e_phnum; i++) {
                const uint8_t* ph = img + e_phoff + (size_t)i * e_phentsize;
                #define BE32(p) (((uint32_t)(p)[0] << 24) | ((uint32_t)(p)[1] << 16) | \
                                 ((uint32_t)(p)[2] << 8)  |  (uint32_t)(p)[3])
                uint32_t p_type  = BE32(ph + 0x00);
                uint32_t p_vaddr = BE32(ph + 0x08);
                uint32_t p_memsz = BE32(ph + 0x14);
                uint32_t p_flags = BE32(ph + 0x18);
                #undef BE32
                if (p_type != 1 /*PT_LOAD*/ || !p_memsz) continue;
                if (p_flags & 2 /*PF_W*/)                continue;   /* writable: must be saved */
                if ((uint64_t)p_vaddr + p_memsz > SPU_LS_SIZE) continue;

                uint32_t first = p_vaddr / SPURS_LS_BLOCK;
                uint32_t last  = (p_vaddr + p_memsz - 1) / SPURS_LS_BLOCK;
                for (uint32_t b = first; b <= last && b < 128; b++)
                    word[b >> 6] |= (u64)1 << (63 - (b & 63));
            }
        }
    }

    vm_write64((uint32_t)pattern_ea,     word[0]);
    vm_write64((uint32_t)pattern_ea + 8, word[1]);

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8))
        printf("[cellSpurs] TaskGetReadOnlyAreaPattern(elf=0x%08X) -> %016llX %016llX\n",
               (u32)elf_ea, (unsigned long long)word[0], (unsigned long long)word[1]);
    return CELL_OK;
}

/* cellSpursTaskGetContextSaveAreaSize(u32* size_out,
 *                                     const CellSpursTaskLsPattern* lsPattern) */
s32 cellSpursTaskGetContextSaveAreaSize(u64 size_out_ea, u64 pattern_ea)
{
    if (!size_out_ea || !pattern_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    u64 hi = vm_read64((uint32_t)pattern_ea);
    u64 lo = vm_read64((uint32_t)pattern_ea + 8);

    uint32_t blocks = 0;
    for (int i = 0; i < 64; i++) {
        if (hi & ((u64)1 << i)) blocks++;
        if (lo & ((u64)1 << i)) blocks++;
    }

    uint32_t size = SPURS_CTX_HDR + blocks * SPURS_LS_BLOCK;
    size = (size + (SPURS_CTX_ALIGN - 1)) & ~(SPURS_CTX_ALIGN - 1);

    vm_write32((uint32_t)size_out_ea, size);

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8))
        printf("[cellSpurs] TaskGetContextSaveAreaSize(ls=%016llX %016llX, %u blocks) -> %u (0x%X)\n",
               (unsigned long long)hi, (unsigned long long)lo, blocks, size, size);
    return CELL_OK;
}

/* cellSpursBarrierInitialize(CellSpursTaskset* taskset, CellSpursBarrier* barrier,
 *                            u32 total)
 *
 * A barrier is 128 bytes, 128-aligned, opaque in the SDK: the PPU only
 * initialises it, and the tasks of `taskset` meet at it from the SPU through
 * the barrier code linked into their own images. That code reads the count
 * of tasks still to arrive as a u32 at +0x04 and the owning taskset's EA at
 * +0x34, the layout reverse engineering of the SPU side has found; the rest
 * starts zeroed. Up to 128 tasks, one per taskset slot.
 */
s32 cellSpursBarrierInitialize(u64 taskset_ea, u64 barrier_ea, u32 total)
{
    if (!taskset_ea || !barrier_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if ((taskset_ea & 127u) || (barrier_ea & 127u)) return CELL_SPURS_TASK_ERROR_ALIGN;
    if (!total || total > 128u) return CELL_SPURS_TASK_ERROR_INVAL;

    for (uint32_t o = 0; o < 128u; o += 8u) vm_write64((uint32_t)barrier_ea + o, 0);
    vm_write32((uint32_t)barrier_ea + 0x04, total);
    vm_write32((uint32_t)barrier_ea + 0x34, (uint32_t)taskset_ea);

    printf("[cellSpurs] BarrierInitialize(taskset=0x%08X, barrier=0x%08X, total=%u)\n",
           (u32)taskset_ea, (u32)barrier_ea, total);
    return CELL_OK;
}

/* cellSpursGetTasksetInfo(const CellSpursTaskset* taskset, CellSpursTasksetInfo* info)
 *
 * CellSpursTasksetInfo is 128 per-task entries of 0x48 bytes, then the
 * taskset's own fields: argument (u64, +0x2400), workload id (+0x2408), last
 * scheduled task (+0x240C), name, exception handler and its argument
 * (+0x2410..+0x241B), and the taskset's size (+0x241C). The taskset-level
 * fields are filled from the taskset itself; the per-task entries are left
 * zeroed, which reads as "no task", since nothing here tracks a task's state
 * the way the SPU kernel does. Twisted Metal's post-FX init reads the
 * workload id back from it.
 */
#define TSI_ARGUMENT     0x2400u
#define TSI_WORKLOAD     0x2408u
#define TSI_LAST_TASK    0x240Cu
#define TSI_SIZE         0x241Cu
#define TSI_BYTES        0x2420u

s32 cellSpursGetTasksetInfo(u64 taskset_ea, u64 info_ea)
{
    if (!taskset_ea || !info_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (taskset_ea & 127u) return CELL_SPURS_TASK_ERROR_ALIGN;

    const uint32_t ts = (uint32_t)taskset_ea, info = (uint32_t)info_ea;
    for (uint32_t o = 0; o < TSI_BYTES; o += 4u) vm_write32(info + o, 0);
    vm_write64(info + TSI_ARGUMENT, vm_read64(ts + CSTS_ARGS));
    vm_write32(info + TSI_WORKLOAD, vm_read32(ts + CSTS_WID));
    vm_write32(info + TSI_LAST_TASK, 0);
    vm_write32(info + TSI_SIZE, vm_read32(ts + CSTS_SIZE_FIELD));
    return CELL_OK;
}

/* NID 0x8F122EF8: the SDK supports the base and extended taskset sizes.
 * Attributes retain the existing host layout; creation writes guest BE fields. */
s32 cellSpursTasksetAttributeSetTasksetSize(CellSpursTasksetAttribute* attr, u32 size)
{
    u32 ea = (u32)(uintptr_t)attr;
    if (!ea) return (s32)0x80410911u;
    if (ea & 7u) return (s32)0x80410910u;
    if (size != 0x1900u && size != 0x2900u) return (s32)0x80410902u;
    if (!spurs_guest_range_valid(ea, sizeof(*attr))) return (s32)0x8041090Du;
    attr = GUEST_PTR(attr, CellSpursTasksetAttribute*);
    attr->tasksetSize = size;
    return CELL_OK;
}

/* cellSpursQueueAttachLv2EventQueue(CellSpursQueue*)
 * The queue's completion signalling runs through our own event-flag path, so
 * there is no lv2 queue to bind; accept and log. */
s32 cellSpursQueueAttachLv2EventQueue(u64 queue_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] QueueAttachLv2EventQueue(q=0x%08X)\n", (u32)queue_ea);
    return CELL_OK;
}

/* _cellSpursLFQueueInitialize(void* pTasksetOrSpurs, CellSpursLFQueue* pQueue,
 *      const void* buffer, u32 size, u32 depth, u32 direction)
 *
 * This one CANNOT be a stub, because the consumer is recompiled SPU code that
 * reads the queue out of main memory itself. Disassembling image 1 around the
 * task's WAIT_SIGNAL call site (LS 0x12B80) shows the real protocol: it builds
 * a 128-byte line at LS 0x80 and commits it with
 *
 *   wrch MFC_LSA,0x80 / MFC_EAH / MFC_EAL / MFC_Size,128 / MFC_Cmd,0xB4 (PUTLLC)
 *   rdch MFC_RdAtomicStat ; brnz -> retry
 *
 * i.e. a GETLLAR/PUTLLC lock-line atomic on the queue's own cache line. So the
 * bytes in guest memory ARE the interface, and they have to be the real
 * big-endian CellSyncLFQueue: one 128-byte, 128-aligned line.
 *
 *   0x00 pop1     0x10 size     0x18 buffer(u64)  0x24 direction  0x2C init
 *   0x08 push1    0x14 depth    0x20 bs[4]        0x28 v1         0x70 eaSignal
 *
 * The title's own call corroborates the size: it passes q=0x4059FD00 with
 * buffer=0x4059FD80, exactly 128 bytes later.
 *
 * NOTE: libs/sync/cellSync.c has a CellSyncLFQueue too, but that one is a
 * HOST-native struct (atomic_uint, a 64-bit host buffer pointer). It is fine
 * for a queue both of whose ends are HLE, and completely wrong here -- writing
 * it into guest memory would hand the SPU a host pointer where a 32-bit big-
 * endian EA belongs. Hence a separate, guest-accurate initializer rather than
 * delegating to it.
 *
 * What is set here is only what the arguments determine outright: size, depth,
 * buffer, direction, and the init flag, over a zeroed line (the documented
 * empty state). The bs[]/v1 slot state machine is left zero -- see PROGRESS.md;
 * it is not guessed at. */
s32 _cellSpursLFQueueInitialize(u64 owner_ea, u64 queue_ea, u64 buffer_ea,
                                u32 size, u32 depth, u32 direction)
{
    if (!queue_ea || !buffer_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (!size || !depth)         return CELL_SPURS_TASK_ERROR_INVAL;

    uint32_t q = (uint32_t)queue_ea;
    for (uint32_t o = 0; o < 128; o += 4) vm_write32(q + o, 0);

    /* W3 at +0x0C is the ring modulus the consumer reduces indices by: the
     * empty test is (W1-W0) mod 2*W3 and the buffer slot is index mod W3
     * (derived at 0x12914..0x129B8). Leaving it zero degenerated both and made
     * the queue look permanently empty no matter what a producer wrote. */
    vm_write32(q + 0x0C, depth);
    vm_write32(q + 0x10, size);
    vm_write32(q + 0x14, depth);
    vm_write64(q + 0x18, (u64)(uint32_t)buffer_ea);   /* bcptr<void,u64> */
    /* NOT direction at +0x24 and NOT init at +0x2C. Both sit inside the
     * 16-byte group at +0x20..+0x2F that the consumer owns and shifts wholesale
     * (shlqbyi <group>,1 at 0x12A0C). The trace shows the two values we used to
     * write there marching through it one byte per dequeue --
     *   +0x24: 00000002 -> 00000200 -> 00020000 -> 02000000
     *   +0x2C: 00000001 -> 00000100 -> 00010000 -> 01000000
     * -- i.e. we were feeding garbage into the SPU's own state every cycle.
     * Whatever holds direction/init, it is not these offsets. */                          /* init: constructed */
    vm_write64(q + 0x70, (u64)(uint32_t)owner_ea);    /* eaSignal <- taskset/spurs */

    memset(vm_base + (uint32_t)buffer_ea, 0, (size_t)size * depth);

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8))
        printf("[cellSpurs] _LFQueueInitialize(owner=0x%08X q=0x%08X buf=0x%08X size=%u depth=%u dir=%u) -> BE line written\n",
               (u32)owner_ea, (u32)queue_ea, (u32)buffer_ea, size, depth, direction);
    return CELL_OK;
}

s32 cellSpursLFQueueAttachLv2EventQueue(u64 queue_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] LFQueueAttachLv2EventQueue(q=0x%08X)\n", (u32)queue_ea);
    return CELL_OK;
}
