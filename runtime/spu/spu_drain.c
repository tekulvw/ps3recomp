/* SPU_DRAIN trampoline model -- runtime state + stub hooks (faithful-adopt).
 *
 * Milestone 1 lands the execution-model plumbing; the per-transfer hooks
 * (lockstep gate, flight recorder, SPURS task-launch) are inert stubs here and
 * gain real bodies in their own milestones. Keeping them as real out-of-line
 * functions (not macros) means the SPU_DRAIN/SPU_RET call sites are already in
 * place -- later milestones only replace the bodies. */
#include "spu_context.h"
#include "spu_lockstep.h"
#include <setjmp.h>
#include "spu_jmp.h"
/* setjmp/longjmp also save and restore the signal mask on POSIX: one
 * sigprocmask system call per halt, stack reset or task resume. These frames
 * never cross a signal handler, so the mask is the same at both ends. */
#if defined(_WIN32)
#define SPU_SETJMP(env) setjmp(env)
#define SPU_LONGJMP(env, v) longjmp(env, v)
#else
#define SPU_SETJMP(env) _setjmp(env)
#define SPU_LONGJMP(env, v) _longjmp(env, v)
#endif
#include <stdatomic.h>

/* See spu_context.h `irq_frame`. */
typedef struct spu_irq_frame {
    jmp_buf               env;
    struct spu_irq_frame* prev;
    uint32_t              depth;
    uint32_t              lean_depth;
    int                   image_id;
} spu_irq_frame;

/* Pending cross-function transfer target for this host thread's SPU context. */
SPU_THREAD_LOCAL void (*g_spu_trampoline_fn)(spu_context*) = 0;
SPU_THREAD_LOCAL uint32_t g_spu_pch[8];
SPU_THREAD_LOCAL unsigned g_spu_pch_n;

/* yz_lockstep_tick now has its real body in spu_lockstep.c (milestone 2). */

/* SPURS task-launch interception at a trampoline hop (milestone: SPURS kernel).
 * No-op until then. */

/* PM flow trace (SPURS_PM_FLOW=1): record every cross-function transfer of ONE
 * policy-module run (the ctx spurs_policy.c arms) so the post-claim decision
 * path can be reconstructed offline. Written by the drain-loop hook below;
 * armed/dumped by spu_run_policy_module. */
uint32_t          g_pm_flow_buf[8192];
volatile unsigned g_pm_flow_n = 0;
void* volatile    g_pm_flow_ctx = 0;

#include <stdlib.h>
#include <stdio.h>
#include "ps3emu/log_first.h"

/* Sync-model ring-drain: the wwsjob PM's job ring drains only when jobs mark
 * their record's "done" bit (0x8000 in the record's first halfword @LS 0xDF0).
 * On hardware the async load-completion INTERRUPT sets it; our loads complete
 * synchronously, so a job whose code never got a ring slot stays "pending"
 * forever and the ring deadlocks (scan re-bails at LS 0x2318). When we observe
 * that bail spin, the in-flight loads HAVE in fact completed in our model, so
 * set the done bit on the pending records -- the faithful sync equivalent of
 * the completion interrupt. Env SPU_JOBDRAIN (default off while validating). */
extern void spu_halt(spu_context*);
/* Last 32 drain steps on this host thread (pc), for post-mortems of a run that
 * ended where it should not have (spurs_policy.c, [pm-end]). */
/* One thread-local object: every Darwin TLV access is a call, and this runs
 * on every drain transfer. */
typedef struct spu_recent_history { uint32_t pc[32]; uint32_t n; } spu_recent_history;
static _Thread_local spu_recent_history t_recent;
unsigned spu_recent_pcs(uint32_t* out, unsigned max)
{
    unsigned n = t_recent.n < 32 ? t_recent.n : 32, k = n < max ? n : max;
    for (unsigned i = 0; i < k; i++) out[i] = t_recent.pc[(t_recent.n - k + i) & 31];
    return k;
}

#if defined(_MSC_VER)
#define SPU_DRAIN_COLD __declspec(noinline)
#define SPU_DRAIN_NOINLINE __declspec(noinline)
#define SPU_DRAIN_INLINE static __forceinline
#else
#define SPU_DRAIN_COLD __attribute__((noinline, cold))
#define SPU_DRAIN_NOINLINE __attribute__((noinline))
#define SPU_DRAIN_INLINE static inline __attribute__((always_inline))
#endif
static SPU_DRAIN_COLD void spu_task_launch_slow(spu_context* ctx);

/* Any of the step diagnostics below armed by the environment. */
static int spu_task_launch_diagnostics(void)
{
    int d = g_spu_dispatch_gates.task_diag;
    if (d >= 0) return d;
    static int s_on = -1;
    if (s_on < 0)
        s_on = getenv("SPU_NO_LS0_END") || getenv("SPU_EXITTRACE") ||
               getenv("SPU_STEPTRACE") || getenv("SPU_JOBDRAIN");
    g_spu_dispatch_gates.task_diag = s_on;
    return s_on;
}


/* The caller may resolve the history TLS address once for its owning drain.
 * Keep every checkpoint here, in order: a stack reset can unwind before the
 * step increment, and guest calls can change PM-flow/PC/steps at any hop. */
SPU_DRAIN_INLINE void spu_task_launch_check_inline(spu_context* ctx, void* fn,
                                                  spu_recent_history* recent)
{
    /* The recent-pc ring only feeds the reports of a run that ends badly
     * (spu_recent_pcs); the compact form leaves it unwritten. */
    if (!spu_fast_path_on())
        recent->pc[recent->n++ & 31] = (uint32_t)ctx->pc & SPU_LS_MASK;
    extern void spu_check_stack_reset(spu_context*, void (*)(spu_context*));
    if (spu_stack_reset_needed(ctx))
        spu_check_stack_reset(ctx, (void (*)(spu_context*))fn);
    if (!spu_task_launch_diagnostics() && !g_pm_flow_ctx &&
        (!ctx->steps || (ctx->pc & SPU_LS_MASK))) {
        ctx->steps++;
        return;
    }
    spu_task_launch_slow(ctx);
}

/* Public checkpoint for generated, raw/async and region-local callers. */
void spu_task_launch_check(spu_context* ctx, void* fn)
{
    spu_task_launch_check_inline(ctx, fn, &t_recent);
}

SPU_DRAIN_INLINE void spu_drain_hop_inline(spu_context* ctx,
    void (*fn)(spu_context*), spu_recent_history* recent)
{
    /* Live each hop: a guest call can change the enabled mode. Uninitialized
     * state still enters the original initialization/full tick routine. */
    if (g_yz_lockstep_on != 0) yz_lockstep_tick(ctx);
    spu_task_launch_check_inline(ctx, (void*)fn, recent);
}

void spu_drain_hop(spu_context* ctx, void (*fn)(spu_context*))
{
    spu_drain_hop_inline(ctx, fn, &t_recent);
}

static void spu_task_launch_slow(spu_context* ctx)
{
    /* A SPURS job returning to LS 0 is finished -- its crt tail-jumps to the
     * resident job manager, and with the job loaded at 0 that lands on its own
     * entry. Planting a return address in r0 catches the jobs that get there
     * via `bi $r0`, but some branch to 0 DIRECTLY, which the lifter turns into
     * a plain trampoline that never reaches spu_indirect_branch. The drain sees
     * every step, so catch it here too. Step 0 is the real entry. */
    static int s_no_ls0 = -1;
    if (s_no_ls0 < 0) s_no_ls0 = getenv("SPU_NO_LS0_END") ? 1 : 0;
    /* SPU_EXITTRACE=<img>: remember the last PCs this image executed and dump
     * them when the job ends. "Why did it exit here" is a question about the
     * path taken, and a forward trace from the entry never reaches far enough
     * to show it. */
    static int64_t s_et = -2;
    if (s_et == -2) { const char* e = getenv("SPU_EXITTRACE");
                      s_et = e ? strtol(e, 0, 0) : -1; }
    static uint32_t s_ring[64]; static uint32_t s_ri;
    if (s_et >= 0 && ctx->image_id == s_et)
        s_ring[s_ri++ & 63] = (uint32_t)ctx->pc & SPU_LS_MASK;

    if (!s_no_ls0 && ctx->steps++ && (ctx->pc & SPU_LS_MASK) == 0 &&
        !ctx->policy_mode && ctx->image_id > 0) {
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 8))
            fprintf(stderr, "[spurs-job] img=%d branched to LS 0 -- job complete\n",
                    ctx->image_id);
        if (s_et >= 0 && ctx->image_id == s_et) {
            fprintf(stderr, "[spu-exit] img=%d last PCs:", ctx->image_id);
            for (int i = 32; i >= 1; i--)
                fprintf(stderr, " %05X", s_ring[(s_ri - i) & 63]);
            fputc(10, stderr); fflush(stderr);
        }
        spu_halt(ctx);
        return;
    }
    /* SPU_STEPTRACE=<img>: pc and the argument registers at every trampoline
     * step. This runs on each drain iteration, so it is the finest-grained
     * view of a register file changing under a running job. */
    { static int64_t s_t = -2;
      if (s_t == -2) { const char* e = getenv("SPU_STEPTRACE"); s_t = e ? strtol(e,0,0) : -1; }
      static int64_t s_from = -2;
      if (s_from == -2) { const char* e = getenv("SPU_STEPTRACE_FROM");
                          s_from = e ? strtol(e,0,16) : -1; }
      static int s_armed = 0;
      if (s_t >= 0 && ctx->image_id == s_t) {
          if (s_from >= 0 && !s_armed &&
              ((uint32_t)ctx->pc & SPU_LS_MASK) == (uint32_t)s_from) s_armed = 1;
          static int n = 0;
          if ((s_from < 0 || s_armed) && PS3_LOG_FIRST(n, 40)) {
              fprintf(stderr, "[step] pc=0x%05X r1=0x%05X r2=0x%08X r3=0x%08X r4=0x%08X\n",
                      (uint32_t)ctx->pc & SPU_LS_MASK, ctx->gpr[1]._u32[0],
                      ctx->gpr[2]._u32[0], ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0]);
              fflush(stderr);
          }
      } }
    if (g_pm_flow_ctx == (void*)ctx && g_pm_flow_n < 8192)
        g_pm_flow_buf[g_pm_flow_n++] = ctx->pc;

    static int s_on = -1;
    if (s_on < 0) s_on = getenv("SPU_JOBDRAIN") ? 1 : 0;
    if (!s_on || ctx->image_id != 2 || !ctx->policy_mode) return;

    /* 0x2318 = the type-2 load's ring-full bail (resets scan, retries). */
    if ((ctx->pc & 0x3FFFF) != 0x2318) return;

    static unsigned s_bail = 0;
    if (++s_bail < 4096) return;      /* only after a real spin, not one pass */
    s_bail = 0;

    /* Set bit 31 (the 0x8000 first-halfword done flag) on each pending record
     * the release sweep scans (16 slots, 4-byte stride at LS 0xDF0), for any
     * record that is non-empty and not already done. */
    int marked = 0;
    for (int i = 0; i < 16; i++) {
        uint8_t* r = &ctx->ls[0xDF0 + i * 4];
        uint32_t w = ((uint32_t)r[0] << 24) | ((uint32_t)r[1] << 16) |
                     ((uint32_t)r[2] << 8) | r[3];
        if (w == 0 || (w & 0x80000000u)) continue;
        w |= 0x80000000u;
        r[0] = (uint8_t)(w >> 24); r[1] = (uint8_t)(w >> 16);
        r[2] = (uint8_t)(w >> 8);  r[3] = (uint8_t)w;
        marked++;
    }
    static int _n = 0;
    if (marked && PS3_LOG_FIRST(_n, 12))
        fprintf(stderr, "[pm-jobdrain] ring-full spin: marked %d pending records done\n", marked);
}

/* Restore the active image after a lifted call bracket. The brsl/bisl emission
 * saves image_id in a call-site local and hands it back here so an image
 * adopted inside the callee cannot leak into the caller's continuation. A
 * persistent LS-0xA00 workload module (module_img_a00) is re-applied since the
 * plain restore would undo it. */
void spu_img_restore(spu_context* ctx, int32_t saved_img)
{
    ctx->image_id = ctx->module_img_a00 ? ctx->module_img_a00 : saved_img;
}

/* spu_ch_wake now has its real body in spu_channels.c (milestone 3). */

/* --- SPU interrupt dispatch (drain-loop hook) ------------------------------
 * Called when int_enable && (event_status & event_mask): architectural SPU
 * interrupt. srr0 <- the interrupted continuation (ctx->pc already holds the
 * pending transfer target), interrupts disable, and control vectors through
 * the guest-planted branch instruction at LS 0 (the WWS jobmanager's entry
 * writes `bra 0xA2C` there; its handler drives the DMA-list job pipeline and
 * returns via iret). If LS 0 holds no br/bra, the interrupt is NOT taken --
 * we log once and resume normal flow rather than jump into zeros. */
#include <stdio.h>
#include <stdlib.h>

/* ---- Deferred DMA-list stall-and-notify delivery --------------------------
 * Real MFC hardware processes a queued list command (the WWS job manager's
 * barriered null list, MFC_GETLB) ASYNCHRONOUSLY: the stall-and-notify -- and
 * the interrupt it raises -- land after the SPU has run on past the code that
 * armed it. We execute the list synchronously inside `wrch MFC_Cmd`, so the
 * interrupt was delivered before the job manager had stored
 * g_WwsJob_loadJobState = kReadCommands (LS 0x12A0).
 *
 * Its interrupt handler gates the Load->Run advance on BOTH the ch25 stall mask
 * carrying tag 0 (kLoadJob_readCommands) AND loadJobState == kReadCommands. With
 * the state still kNone it correctly declined to advance -- and because
 * MFC_RdListStallStat is "accumulative, clear on read" that single stall was
 * consumed, so no later interrupt could ever advance it: the job never ran and
 * LBP's loading thread deadlocked on a completion that never came.
 *
 * Holding the interrupt off for N drain ticks was tried and DISPROVEN: a probe
 * at the stall site shows loadJobState is ALREADY 0 when the GETLB is issued, so
 * the arming store never ran on this path at all -- it is not an interrupt-timing
 * race. (The pm takes trychangefreetoloadjob's early-exit `ceqhi jobHeader,1 /
 * brhz cond1,Exit` to LS 0x2D30, skipping the Load setup.) Default OFF; kept
 * env-gated for experiments: SPU_SN_DEFER=<n> ticks (0 = immediate, faithful
 * to the current synchronous list execution). */
void* volatile   g_sn_defer_ctx = 0;
volatile unsigned g_sn_defer     = 0;

unsigned spu_sn_defer_ticks(void)
{
    static int s_n = -1;
    if (s_n < 0) { const char* e = getenv("SPU_SN_DEFER"); s_n = e ? atoi(e) : 0; }
    return (unsigned)(s_n < 0 ? 0 : s_n);
}

/* ---- Interrupt register preservation --------------------------------------
 * Hardware contract: an SPU interrupt handler preserves every register (the
 * WWS jobmanager guarantees it with a save/restore shim it installs at the
 * TOP of LS, ~0x3FEC0 -- interrupthandlerasm.spu.s). That shim lies OUTSIDE
 * the PM image our lifter processed, so the lifted handler runs WITHOUT the
 * save/restore and eats the interrupted code's live registers. Measured
 * mid-GetBufferTag: the fsmbi mask registers (r13/r15) arrived zeroed at the
 * packing selbs, the BufferTag's lanes collapsed, the job saw a NULL buffer
 * and bailed -- LBP's loading freeze.
 *
 * Enforce the contract host-side: snapshot the full GPR file when the
 * interrupt is taken, restore it when the handler irets (detected in
 * spu_indirect_branch: pc == saved srr0 with interrupts re-enabled -- during
 * the handler int_enable stays 0, so the first enabled dispatch at srr0 IS
 * the irete). State the handler legitimately publishes lives in LS/channels
 * and is untouched. Per-ctx slots; no nesting (interrupts stay disabled
 * until iret). */
static void spu_irq_regs_save(spu_context* ctx)
{
    ctx->irq_saved = 1;
    ctx->irq_resume_pc = ctx->srr0;
    memcpy(ctx->irq_gpr, ctx->gpr, sizeof ctx->irq_gpr);
}

/* Called from spu_indirect_branch on every dispatch. Restores + clears when
 * the iret lands. Returns 1 if a restore happened (diagnostic). */
/* Drop any saved register file belonging to this context. The save slots are
 * keyed by RAW POINTER, and an spu_context is typically a stack local -- so a
 * later, unrelated run lands on the same address and inherits the earlier
 * context's registers wholesale. A fresh run must never do that. */
void spu_irq_regs_forget(spu_context* ctx)
{
    ctx->irq_saved = 0;
}

int spu_irq_regs_maybe_restore(spu_context* ctx)
{
    {
        if (ctx->irq_saved) {
            if ((ctx->pc & SPU_LS_MASK) == (ctx->irq_resume_pc & SPU_LS_MASK) &&
                ctx->int_enable) {
                memcpy(ctx->gpr, ctx->irq_gpr, sizeof ctx->irq_gpr);
                ctx->irq_saved = 0;
                /* The iret completed below the frame that took the interrupt:
                 * abandon the handler's host frames and resume there. */
                spu_irq_frame* f = (spu_irq_frame*)ctx->irq_frame;
                if (f && ctx->host_depth <= f->depth)
                    ctx->irq_frame = f->prev;      /* returned to its loop the ordinary way */
                if (f && ctx->host_depth > f->depth) {
                    { static int s_it = -1; if (s_it < 0) s_it = getenv("SPU_IRQTRACE") ? 1 : 0;
                      static int _n = 0;
                      if (s_it && PS3_LOG_FIRST(_n, 200))
                          fprintf(stderr, "[irq] IRET at depth %u unwinds to taking frame depth %u (srr0=0x%05X)\n",
                                  ctx->host_depth, f->depth, ctx->pc & SPU_LS_MASK); }
                    ctx->region_dispatch_valid=0;
                    SPU_LONGJMP(f->env, 1);
                }
                if (!f && ctx->host_depth > 0) {
                    /* Taken by the top-level driver loop (depth 0), which
                     * keeps no frame: the driver's own restart re-enters at
                     * srr0 with the host stack empty, which is that frame. */
                    { static int s_it = -1; if (s_it < 0) s_it = getenv("SPU_IRQTRACE") ? 1 : 0;
                      static int _n = 0;
                      if (s_it && PS3_LOG_FIRST(_n, 200))
                          fprintf(stderr, "[irq] IRET at depth %u unwinds to the driver (srr0=0x%05X)\n",
                                  ctx->host_depth, ctx->pc & SPU_LS_MASK); }
                    extern void spu_restart_dispatch(spu_context*);
                    spu_restart_dispatch(ctx);
                }
                return 1;
            }
            return 0;
        }
    }
    return 0;
}

void (*spu_take_interrupt(spu_context* ctx,
                          void (*tf)(spu_context*)))(spu_context*)
{
    /* Stall-and-notify still settling: let the SPU run on (see above). */
    if (g_sn_defer && g_sn_defer_ctx == (void*)ctx) {
        if (--g_sn_defer == 0) g_sn_defer_ctx = 0;
        return tf;
    }
    const uint8_t* v = ctx->ls;      /* vector word at LS 0, big-endian */
    uint32_t w = ((uint32_t)v[0] << 24) | ((uint32_t)v[1] << 16) |
                 ((uint32_t)v[2] << 8) | v[3];
    uint32_t op9 = w >> 23;          /* top 9 opcode bits */
    uint32_t target;
    if (op9 == 0x060) {              /* bra i16 (absolute) */
        target = ((w >> 7) & 0xFFFF) << 2;
    } else if (op9 == 0x064) {       /* br i16 (relative to LS 0) */
        target = (((w >> 7) & 0xFFFF) << 2) & SPU_LS_MASK;
    } else {
        static int _w = 0;
        if (PS3_LOG_FIRST(_w, 4))
            fprintf(stderr, "[spu-int] pending (st=0x%X mask=0x%X) but LS0 word "
                    "0x%08X is no branch -- not taken\n",
                    ctx->event_status, ctx->event_mask, w);
        return tf;
    }
    ctx->srr0 = ctx->pc;             /* resume point for iret */
    ctx->int_enable = 0;
    spu_irq_regs_save(ctx);          /* hardware contract: handler preserves regs */
    { static int s_it = -1; if (s_it < 0) s_it = getenv("SPU_IRQTRACE") ? 1 : 0;
      if (s_it) { static int _n = 0; if (PS3_LOG_FIRST(_n, 200))
        fprintf(stderr, "[irq] TAKE srr0=0x%05X depth=%d r13=%08X r15=%08X\n",
                ctx->srr0 & SPU_LS_MASK, ctx->host_depth,
                ctx->gpr[13]._u32[0], ctx->gpr[15]._u32[0]); } }
    ctx->pc = target & SPU_LS_MASK;
    { static int _n = 0;
      if (PS3_LOG_FIRST(_n, 16)) {
          /* WWS Load->Run diagnosis: the job-manager interrupt handler advances
           * g_WwsJob_loadJobState kReadCommands(1)->kExecuteCommands(2) only if
           * (a) the ch25 stall mask has tag 0 (kLoadJob_readCommands) AND
           * (b) loadJobState's HALFWORDS compare equal to 1 (ceqhi).
           * Log both at interrupt entry so we can see which test fails. */
          const uint8_t* js = ctx->ls + 0x12A0;   /* g_WwsJob_loadJobState quadword */
          fprintf(stderr, "[spu-int] TAKEN img=%d events=0x%X&0x%X vector->0x%05X "
                  "(srr0=0x%05X) stallstat=0x%X parked=0x%X loadJobState@12A0=%02X%02X%02X%02X "
                  "%02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n", ctx->image_id,
                  ctx->event_status, ctx->event_mask, ctx->pc, ctx->srr0,
                  ctx->list_stall_stat, ctx->list_stall_mask,
                  js[0],js[1],js[2],js[3], js[4],js[5],js[6],js[7],
                  js[8],js[9],js[10],js[11], js[12],js[13],js[14],js[15]); } }
    return spu_indirect_branch;
}

/* See the declaration in spu_context.h. */
uint32_t g_spu_depth_guard_limit;
SPU_DRAIN_COLD void spu_depth_guard(spu_context* ctx)
{
    if (!g_spu_depth_guard_limit) {
        const char* e = getenv("SPU_HOST_DEPTH_MAX");
        g_spu_depth_guard_limit = e ? (uint32_t)strtoul(e, 0, 0) : 2000u;
    }
    const uint32_t s_max=g_spu_depth_guard_limit;

    /* Ring of recent drain sites. When the depth trips, the useful question is
     * not "where are we" but "what cycle got us here" -- one pc names a point,
     * a ring names the loop. */
    enum { RING = 24 };
    static uint32_t s_ring[RING];
    static uint32_t s_n;
    /* Record only in the upper half of the budget: a runaway passes through it
     * on its way to the limit, and ordinary transfers from every SPU thread no
     * longer write this shared line. */
    if (ctx->host_depth < s_max / 2) return;
    s_ring[s_n % RING] = ((uint32_t)ctx->pc & SPU_LS_MASK);
    s_n++;

    if (ctx->host_depth < s_max) return;
    static int s_reported = 0;
    if (s_reported < 1) {   /* one report: five SPU threads all trip together */
        s_reported++;
        fprintf(stderr, "[spu-depth] img=%d pc=0x%05X lr=0x%05X host_depth=%u"
                        " -- lifted call recursion, halting the SPU\n",
                ctx->image_id, (uint32_t)ctx->pc & SPU_LS_MASK,
                ctx->gpr[0]._u32[0] & SPU_LS_MASK, ctx->host_depth);
        fprintf(stderr, "[spu-depth] recent drain sites (oldest first):");
        uint32_t start = (s_n > RING) ? (s_n - RING) : 0;
        for (uint32_t k = start; k < s_n; k++)
            fprintf(stderr, " %05X", s_ring[k % RING]);
        fprintf(stderr, "\n");
        fflush(stderr);
    }
    { extern void spu_halt(spu_context*); spu_halt(ctx); }
}

/* See spu_context.h. Env-gated: SPU_TAILRET=1. */
int spu_tailret_enabled(void)
{
    static int s_on = -1;
    if (s_on < 0) { const char* e = getenv("SPU_TAILRET"); s_on = (e && e[0] == 0x31) ? 1 : 0; }
    return s_on;
}

int g_spu_region_scope_mode=0;
int spu_region_scope_enabled(void)
{
    int mode=__atomic_load_n(&g_spu_region_scope_mode,__ATOMIC_RELAXED);
    if(!mode) {
        const char* e=getenv("SPU_REGION_FRAMED");
        int requested=e && !strcmp(e,"1") ? 2 : 1;
        int expected=0;
        __atomic_compare_exchange_n(&g_spu_region_scope_mode,&expected,requested,0,__ATOMIC_RELAXED,__ATOMIC_RELAXED);
        mode=__atomic_load_n(&g_spu_region_scope_mode,__ATOMIC_RELAXED);
    }
    return mode==2;
}

/* One report per rejection category and host thread in diagnostic runs. */
static int spu_region_reject(spu_context* ctx,unsigned reason)
{
    static SPU_THREAD_LOCAL int enabled=-1;
    static SPU_THREAD_LOCAL unsigned seen;
    if(enabled<0) {const char* e=getenv("SPU_REGION_REJECT_DIAGNOSTICS");enabled=e && !strcmp(e,"1");}
    if(enabled && !(seen&(1u<<reason))) {
        seen|=1u<<reason;
        fprintf(stderr,"[spu-region-reject] reason=%u image=%d depth=%u ret=%05X valid=%d scopeDepth=%u scopeRet=%05X hasRet=%d irqEnabled=%d irqSaved=%d irqFrame=%d status=%u pending=%d\n",
            reason,ctx->image_id,ctx->host_depth,ctx->drain_ret_pc,ctx->region_dispatch_valid,
            ctx->region_dispatch_depth,ctx->region_return_pc,ctx->region_has_return,
            ctx->int_enable,ctx->irq_saved,ctx->irq_frame!=0,ctx->status,g_spu_trampoline_fn!=0);
    }
    return 0;
}

/* Internal edges retain the original transfer checkpoint. Enabled interrupts
 * always deopt before any hook, so the existing drain owns IRQ setjmp frames,
 * D/E delivery and restoration. Neither lockstep nor task-launch enables IRQs;
 * stack-reset may longjmp, exactly as it does from the ordinary drain.
 *
 * PCHIST requires original drain accounting and therefore also deopts. Recent
 * PC history includes local transfers; it is diagnostic, not architectural.
 * A direct native callee can run before its caller materializes the explicit
 * drain return PC. Keep framed transfers in the original drain, which sets
 * that PC before invoking the destination; interpreter fallback consumes it.
 * SPU_REGION_FRAMED=1 permits only the exact actual drain-owned scope;
 * nested drains/nonlocals invalidate it and caller return PCs still unwind.
 * This helper does not admit code: generated destination gates still compare
 * every byte of the complete original logical body before running it. */
int spu_region_local_step(spu_context* ctx, void (*target)(spu_context*))
{
    if (ctx->int_enable || spu_tailret_enabled()) return spu_region_reject(ctx,ctx->int_enable?1:2);
    if(spu_region_scope_on() && ctx->region_dispatch_valid && ctx->region_has_return &&
        (ctx->pc&SPU_LS_MASK)==ctx->region_return_pc)return spu_region_reject(ctx,3);
    int framed=ctx->host_depth || ctx->drain_ret_pc;
    if(framed && (!spu_region_scope_on() || !ctx->region_dispatch_valid ||
        !ctx->region_has_return || ctx->region_dispatch_depth!=ctx->host_depth ||
        ctx->region_return_pc!=ctx->drain_ret_pc ||
        (ctx->pc&SPU_LS_MASK)==ctx->region_return_pc || ctx->irq_saved ||
        ctx->irq_frame || ctx->status != SPU_STATUS_RUNNING || g_spu_trampoline_fn))return spu_region_reject(ctx,4);
    static atomic_int diagnostic_mode;
    int diagnostic = atomic_load_explicit(&diagnostic_mode, memory_order_relaxed);
    if (!diagnostic) {
        diagnostic = getenv("SPU_PCHIST") ? 2 : 1;
        atomic_store_explicit(&diagnostic_mode, diagnostic, memory_order_relaxed);
    }
    if (diagnostic == 2) return 0;
    spu_drain_hop_inline(ctx, target, &t_recent);
    if(framed && (!ctx->region_dispatch_valid ||
        ctx->region_dispatch_depth!=ctx->host_depth ||
        ctx->region_return_pc!=ctx->drain_ret_pc || ctx->int_enable ||
        ctx->status != SPU_STATUS_RUNNING || g_spu_trampoline_fn))return spu_region_reject(ctx,5);
    if(framed) {
        static SPU_THREAD_LOCAL int reported;
        static int diagnostics = -1;   /* per framed step: read once */
        if(diagnostics<0)diagnostics=getenv("SPU_REGION_FRAMED_DIAGNOSTICS")!=NULL;
        if(!reported && diagnostics) {
            reported=1;fprintf(stderr,"[spu-region-framed] accepted depth=%u return=%05X target=%05X\n",
                ctx->host_depth,ctx->region_return_pc,(unsigned)ctx->pc&SPU_LS_MASK);
        }
    }
    g_spu_pch[g_spu_pch_n++ & 7u] = (uint32_t)ctx->pc & SPU_LS_MASK;
    return 1;
}

/* A return may use any register, not only r0. Running that branch target
 * inside this drain executes the caller's continuation twice (once here,
 * once when its real host frame resumes), including its stack adjustment.
 *
 * One kind of "wrong" pc is safe to run here, and must be: a lifted ENTRY
 * that has no host frame of its own. Every WWS job module starts with
 *
 *     ila $r0, entry+0xAC ; a $r0, $r0, $r126 ; br body
 *
 * so the body ends `bi $r0` at a point the entry function tail-jumped to and
 * whose host frame is therefore gone: the continuation exists only as the
 * lifted function seeded at that address. Unwinding instead (the restart
 * below) leaves the manager unable to resume at ITS return point, which is a
 * plain r0 drain with no entry, and the job ends on a garbage r0. So when the
 * callee comes back on a lifted entry, run it in this drain until the pc
 * reaches return_pc; only a pc with no lifted code behind it is unwound. */
typedef void (*spu_drain_fn)(spu_context*);
extern spu_drain_fn spu_lookup(uint32_t addr, int image_id);

static SPU_DRAIN_NOINLINE int spu_drain_call_loop(spu_context* ctx, uint32_t return_pc, int lean);
/* SPU_DISPATCH_KIND_STATS=1 (with spu_channels.c's lookup kinds): what the
 * call drains do, per thread -- calls that returned natively (leaf), calls
 * that entered the loop, transfers it ran (to the indirect-branch dispatcher
 * or straight to a lifted function), transfers it ended because the pc was
 * already the return pc, and lifted-entry resumes. One cumulative line per
 * thread at most once a second. */
static int s_drain_stats = -1;
static SPU_THREAD_LOCAL struct { unsigned long long leaf, loop, hop_ib, hop_direct, ret_short, resume, next_ms;
                                  /* hop_direct by kind: the pending function is the one the context's own
                                   * image registers at the target pc (same image), the resident overlay's
                                   * or task's, or none of them (other); and how many were taken with
                                   * interrupts enabled or a stack-reset entry registered, or deep. */
                                  unsigned long long d_same, d_ovl, d_other, d_irq, d_reset, d_deep;
                                  unsigned id; } t_ds;
static unsigned s_ds_threads;
static void spu_drain_stats_tick(void)
{
    if (((t_ds.leaf + t_ds.loop) & 4095u) != 0) return;
    extern unsigned long long ps3_ms_now(void);
    const unsigned long long now = ps3_ms_now();
    if (now < t_ds.next_ms) return;
    t_ds.next_ms = now + 1000;
    if (!t_ds.id) t_ds.id = __atomic_add_fetch(&s_ds_threads, 1u, __ATOMIC_RELAXED);
    fprintf(stderr, "[spu-drain-kind] t_ms=%llu thread=%u leaf=%llu loop=%llu hop_ib=%llu hop_direct=%llu "
            "ret_short=%llu resume=%llu | direct same_image=%llu ovl_or_task=%llu other=%llu"
            " int_enabled=%llu stack_reset=%llu deep=%llu\n", now, t_ds.id, t_ds.leaf, t_ds.loop, t_ds.hop_ib,
            t_ds.hop_direct, t_ds.ret_short, t_ds.resume, t_ds.d_same, t_ds.d_ovl, t_ds.d_other,
            t_ds.d_irq, t_ds.d_reset, t_ds.d_deep);
}
static int spu_drain_stats_on(void)
{
    if (s_drain_stats < 0) { const char* e = getenv("SPU_DISPATCH_KIND_STATS"); s_drain_stats = e && !strcmp(e, "1"); }
    return s_drain_stats;
}
/* Every lifted brsl/bisl ends in this drain, so it runs once per guest call.
 * Nearly always the callee returned through SPU_RET while its host frame was
 * live: no transfer is pending and the pc is already the return pc. The loop
 * below then does nothing but its exit bookkeeping, yet every call paid for
 * its frame (an interrupt frame with a jmp_buf, the thread-local addresses,
 * the depth guard). That case is handled here, as a leaf, with the same
 * effects; anything else -- a pending transfer, another pc, the depth
 * guard's upper half or first use -- runs the loop. */
void spu_drain_call(spu_context* ctx, uint32_t return_pc)
{
    const uint32_t limit = g_spu_depth_guard_limit;
    if (!g_spu_trampoline_fn && !((ctx->pc ^ return_pc) & SPU_LS_MASK) &&
        limit && ctx->host_depth < limit / 2) {
        ctx->region_dispatch_valid = 0;
        ctx->drain_ret_pc = 0;
        if (__builtin_expect(s_drain_stats != 0, 0) && spu_drain_stats_on()) { t_ds.leaf++; spu_drain_stats_tick(); }
        return;
    }
    if (__builtin_expect(s_drain_stats != 0, 0) && spu_drain_stats_on()) { t_ds.loop++; spu_drain_stats_tick(); }
    (void)spu_drain_call_loop(ctx, return_pc, 0);
}

/* --lean-calls (spu_lifter.py): the drain of a call whose caller stored only
 * the registers its callee's closure names. 0: the same as spu_drain_call, and
 * control is back at return_pc. 1: the chain ended anywhere else -- where
 * spu_drain_call would resume at, or restart dispatch from, that pc -- and
 * nothing has been done about it: the caller stores its other registers and
 * calls spu_drain_call, which then does exactly that. */
int spu_drain_call_lean(spu_context* ctx, uint32_t return_pc)
{
    const uint32_t limit = g_spu_depth_guard_limit;
    if (!g_spu_trampoline_fn && !((ctx->pc ^ return_pc) & SPU_LS_MASK) &&
        limit && ctx->host_depth < limit / 2) {
        ctx->region_dispatch_valid = 0;
        ctx->drain_ret_pc = 0;
        if (__builtin_expect(s_drain_stats != 0, 0) && spu_drain_stats_on()) { t_ds.leaf++; spu_drain_stats_tick(); }
        return 0;
    }
    if (__builtin_expect(s_drain_stats != 0, 0) && spu_drain_stats_on()) { t_ds.loop++; spu_drain_stats_tick(); }
    return spu_drain_call_loop(ctx, return_pc, 1);
}

/* The drain loop. With `lean` (spu_drain_call_lean) a chain that ends away from
 * return_pc returns 1 instead of resuming or restarting there. */
static SPU_DRAIN_NOINLINE int spu_drain_call_loop(spu_context* ctx, uint32_t return_pc, int lean)
{
    ctx->region_dispatch_valid=0;
    spu_depth_guard_check(ctx);
    /* The frame an interrupt taken in THIS loop returns to. It stays armed
     * after the handler's first host function returns -- the handler keeps
     * running as trampolines of this loop -- until its iret fires or the
     * loop exits, whichever first. */
    spu_irq_frame f;
    f.prev = 0; f.depth = 0; f.lean_depth = 0; f.image_id = 0;
    /* The pending-transfer slot is thread-local, and on Darwin every access
     * to a thread-local is a call to the TLV resolver. The slot's address is
     * fixed for the life of this host thread, and a drain never leaves its
     * thread, so resolve it once per drain instead of once per access. */
    void (**const tramp)(spu_context*) = &g_spu_trampoline_fn;
    /* Nested contexts/drains share this thread's cursor. Only the object
     * address is stable across calls and IRQ longjmps, never its contents. */
    spu_recent_history* const recent = &t_recent;
#define SPU_DRAIN_POP_IRQ() do { if (ctx->irq_frame == &f) ctx->irq_frame = f.prev; ctx->drain_ret_pc = 0; ctx->region_dispatch_valid=0; } while (0)
    for (;;) {
        while (*tramp) {
            if (*tramp == spu_indirect_branch &&
                (ctx->pc & SPU_LS_MASK) == (return_pc & SPU_LS_MASK)) {
                if (s_drain_stats > 0) t_ds.ret_short++;
                *tramp = 0;
                SPU_DRAIN_POP_IRQ();
                return 0;
            }
            void (*fn)(spu_context*) = *tramp;
            *tramp = 0;
            if (s_drain_stats > 0) {
                if (fn == spu_indirect_branch) t_ds.hop_ib++;
                else {
                    const uint32_t tpc = (uint32_t)ctx->pc & SPU_LS_MASK;
                    t_ds.hop_direct++;
                    if ((void*)spu_lookup(tpc, ctx->image_id) == (void*)fn) t_ds.d_same++;
                    else if ((ctx->resident_ovl && (void*)spu_lookup(tpc, ctx->resident_ovl) == (void*)fn) ||
                             (ctx->resident_task && (void*)spu_lookup(tpc, ctx->resident_task) == (void*)fn)) t_ds.d_ovl++;
                    else t_ds.d_other++;
                    if (ctx->int_enable) t_ds.d_irq++;
                    if (spu_stack_reset_needed(ctx)) t_ds.d_reset++;
                    if (g_spu_depth_guard_limit && ctx->host_depth >= g_spu_depth_guard_limit / 2) t_ds.d_deep++;
                }
            }
            ctx->drain_ret_pc = return_pc & SPU_LS_MASK;   /* re-set: a nested drain changed it */
            spu_drain_hop_inline(ctx, fn, recent);
            SPU_LR_POLL(ctx);
            if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) {
                void (*vf)(spu_context*) = spu_take_interrupt(ctx, fn);
                if (!ctx->int_enable) {   /* taken (a take clears the enable; a deferral leaves it) */
                    /* Interrupt taken here: this loop is the frame the iret
                     * comes back to, however deep the handler leaves from. */
                    if (ctx->irq_frame != &f) {
                        f.prev = (spu_irq_frame*)ctx->irq_frame;
                        f.depth = ctx->host_depth;
                        f.lean_depth = ctx->lean_depth;
                        f.image_id = ctx->image_id;
                        ctx->irq_frame = &f;
                    }
                    if (SPU_SETJMP(f.env) == 0) {
                        spu_jmp_no_unwind(f.env);
                        spu_region_dispatch_invoke(ctx,vf,1,return_pc);
                    } else {
                        ctx->region_dispatch_valid=0;
                        /* iret fired deeper: registers restored, pc = srr0 */
                        ctx->host_depth = f.depth;
                        ctx->lean_depth = f.lean_depth;   /* only the handler's frames are gone */
                        ctx->image_id = f.image_id;
                        (*tramp) = spu_indirect_branch;
                        SPU_DRAIN_POP_IRQ();
                    }
                    continue;
                }
            }
            spu_region_dispatch_invoke(ctx,fn,1,return_pc);
        }
        if ((ctx->pc & SPU_LS_MASK) == (return_pc & SPU_LS_MASK)) {
            SPU_DRAIN_POP_IRQ();
            return 0;
        }
        if (lean) {
            if (ctx->irq_frame != &f) {
                SPU_DRAIN_POP_IRQ();
                return 1;
            }
            /* An interrupt taken in this loop is still being handled: its
             * iret must find this frame, so the loop goes on as
             * spu_drain_call's would -- with the caller's registers outside
             * its callee's closure not stored. Unsupported; say so. */
            { static int _n = 0; if (PS3_LOG_FIRST(_n, 8))
                fprintf(stderr, "[spu] lean call: chain left return_pc=0x%05X at 0x%05X inside an interrupt; "
                        "registers outside the callee may be stale (lift without --lean-calls)\n",
                        (unsigned)(return_pc & SPU_LS_MASK), (unsigned)(ctx->pc & SPU_LS_MASK)); }
        }
        {
            uint32_t pc = ctx->pc & SPU_LS_MASK;
            spu_drain_fn fn = ctx->resident_ovl ? spu_lookup(pc, ctx->resident_ovl) : 0;
            if (!fn) fn = spu_lookup(pc, ctx->image_id);
            if (fn) {
                { static int _n = 0; if (PS3_LOG_FIRST(_n, 8))
                    fprintf(stderr, "[spu] drain-resume return_pc=0x%05X at lifted entry 0x%05X img=%d depth=%d ovl=%d\n",
                            (unsigned)(return_pc & SPU_LS_MASK), pc, ctx->image_id, ctx->host_depth,
                            (int)ctx->resident_ovl); }
                if (s_drain_stats > 0) t_ds.resume++;
                (*tramp) = spu_indirect_branch;
                continue;
            }
        }
        {
            extern void spu_restart_dispatch(spu_context*);
            SPU_DRAIN_POP_IRQ();
            spu_restart_dispatch(ctx);
            return 0;
        }
    }
#undef SPU_DRAIN_POP_IRQ
}
