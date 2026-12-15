#include "spu_atomic_observe.h"
#include "spu_atomic_record.h"
/*
 * ps3recomp - SPU channel + indirect-branch runtime glue
 *
 * Implements the externs the SPU lifter (tools/spu_lifter.py) emits:
 *   - spu_rdch / spu_rchcnt / spu_wrch : SPU channel access. MFC channels are
 *     routed to the DMA engine (spu_dma.h); mailboxes, signal notification,
 *     events and the decrementer use the spu_context channel fields.
 *   - spu_indirect_branch : resolves ctx->pc to a lifted spu_func_* via a
 *     registry that generated code populates by calling spu_recomp_register().
 *
 * The MFC engine state is kept per spu_context here (spu_context.h does not
 * embed one), in a small lazily-populated registry.
 */

#include "spu_dma.h"
#include "spu_dma_publication_impl.h"
#include "spu_coherency.h" /* lock-line lock + PPU-write coherence bitmap */
#include "spu_helpers.h"   /* spu_splat_u32 / spu_ls_read128 (SMC microstep) */
#include "spu_lockstep.h"
#include "spurs_workload_flag.h"
#include "spurs_policy_service.h"
#include "spu_pc_observer.h"
#include "spu_decrementer_observer.h"
#include "../diagnostics/critical_pc_trace.h"
#include "../diagnostics/job_io_recorder.h"
#include "../diagnostics/original_work_observer.h"
#include "spu_interp.h"    /* spu_lifted_fn / spu_lifted_lookup -- defined below */
#include "ps3emu/ps3_ftrace.h"
#include "spu_interp_attribution.h"
#include "spu_verified_overlay.h"
#include "spu_overlay_residency.h"
#include "spu_native_service.h"
#include "spurs_pm_observer.h"
#include "spurs_native_pm.h"
#include <stdint.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
#ifndef _WIN32
#include <sched.h>   /* sched_yield */
#endif
#include <time.h>
#include "../platform/win32_compat.h"
#include "ps3emu/log_first.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The SPU decrementer ticks at the PS3 timebase, 79.8 MHz -- the same clock
 * sys_time_get_timebase_frequency reports to the PPU. Titles calibrate real
 * delays against it, so the rate has to be right, not merely non-zero. */
#define SPU_DECREMENTER_HZ  79800000ull

static uint64_t spu_host_ns(void)
{
#ifdef _WIN32
    static LARGE_INTEGER s_freq;
    LARGE_INTEGER c;
    if (!s_freq.QuadPart) QueryPerformanceFrequency(&s_freq);
    QueryPerformanceCounter(&c);
    /* Split the divide to keep the multiply from overflowing: QPC counters are
     * large enough that (count * 1e9) wraps a u64 within hours of uptime. */
    return (uint64_t)(c.QuadPart / s_freq.QuadPart) * 1000000000ull
         + (uint64_t)(c.QuadPart % s_freq.QuadPart) * 1000000000ull
           / (uint64_t)s_freq.QuadPart;
#elif defined(__APPLE__)
    /* CLOCK_MONOTONIC on Darwin is gettimeofday plus the boot time, two
     * calls per read; the raw monotonic clock is the commpage counter. Both
     * are monotonic nanoseconds from an arbitrary origin, which is all the
     * decrementer needs, and the raw clock is not slewed. */
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

/* Immutable before guest threads; no environment or hot output path. */
typedef struct {
    _Atomic uint32_t busy;
    _Atomic uint64_t sequence;
    ps3_spu_atomic_record_entry entry;
} spu_ar_slot;
static _Atomic uint32_t s_spu_ar_state; /*0 off,1 configuring,2 published */
static uint32_t s_spu_ar_word, s_spu_ar_ids[PS3_SPU_ATOMIC_RECORD_MAX_IMAGES], s_spu_ar_count, s_spu_ar_flags;
static spu_ar_slot s_spu_ar_slots[PS3_SPU_ATOMIC_RECORD_CAPACITY];
static _Atomic uint64_t s_spu_ar_next, s_spu_ar_published, s_spu_ar_dropped, s_spu_ar_overwritten;

int ps3_spu_atomic_record_configure(uint32_t word_ea,const uint32_t* ids,uint32_t count)
{ return ps3_spu_atomic_record_configure_ex(word_ea,ids,count,0); }

int ps3_spu_atomic_record_configure_ex(uint32_t word_ea,const uint32_t* ids,uint32_t count,uint32_t flags)
{
    const int saved_errno=errno;
    if ((flags&~PS3_SPU_ATOMIC_RECORD_INCLUDE_OTHER_PUT_WORD_CHANGES)||
            (word_ea&3u)||!ids||!count||count>PS3_SPU_ATOMIC_RECORD_MAX_IMAGES ||
            !atomic_is_lock_free(&s_spu_ar_state)||!atomic_is_lock_free(&s_spu_ar_next))
        return -1;
    for(uint32_t i=0;i<count;i++) {
        if(!ids[i])return -1;
        for(uint32_t j=0;j<i;j++)if(ids[i]==ids[j])return -1;
    }
    uint32_t expected=0;
    if(!atomic_compare_exchange_strong_explicit(&s_spu_ar_state,&expected,1,
            memory_order_acq_rel,memory_order_relaxed))return -2;
    s_spu_ar_word=word_ea;s_spu_ar_count=count;s_spu_ar_flags=flags;
    for(uint32_t i=0;i<count;i++)s_spu_ar_ids[i]=ids[i];
    /* Prime the existing common diagnostic clock outside guest execution. */
    (void)spu_host_ns();
    atomic_store_explicit(&s_spu_ar_state,2,memory_order_release);
    errno=saved_errno;return 0;
}

int ps3_spu_atomic_record_snapshot(ps3_spu_atomic_record_snapshot_data* out)
{
    if(!out)return -1;
    const int saved_errno=errno;
    memset(out,0,sizeof(*out));out->version=PS3_SPU_ATOMIC_RECORD_VERSION;
    if(atomic_load_explicit(&s_spu_ar_state,memory_order_acquire)!=2) {
        errno=saved_errno;return 0;
    }
    out->configured=1;out->word_ea=s_spu_ar_word;out->code_image_count=s_spu_ar_count;
    memcpy(out->code_image_ids,s_spu_ar_ids,sizeof s_spu_ar_ids);
    const uint64_t last=atomic_load_explicit(&s_spu_ar_next,memory_order_acquire);
    const uint32_t window=last<PS3_SPU_ATOMIC_RECORD_CAPACITY?(uint32_t)last:PS3_SPU_ATOMIC_RECORD_CAPACITY;
    const uint64_t first=window?last-window+1:0;
    out->first_sequence=first;out->last_sequence=last;
    for(uint32_t i=0;i<window;i++) {
        const uint64_t wanted=first+i;
        spu_ar_slot* slot=&s_spu_ar_slots[(wanted-1)%PS3_SPU_ATOMIC_RECORD_CAPACITY];
        uint32_t free_slot=0;
        if(!atomic_compare_exchange_strong_explicit(&slot->busy,&free_slot,1,
                memory_order_acquire,memory_order_relaxed)) {out->skipped++;continue;}
        if(atomic_load_explicit(&slot->sequence,memory_order_acquire)==wanted)
            out->records[out->count++]=slot->entry;
        else out->skipped++;
        atomic_store_explicit(&slot->busy,0,memory_order_release);
    }
    out->published=atomic_load_explicit(&s_spu_ar_published,memory_order_relaxed);
    out->dropped=atomic_load_explicit(&s_spu_ar_dropped,memory_order_relaxed);
    out->overwritten=atomic_load_explicit(&s_spu_ar_overwritten,memory_order_relaxed);
    errno=saved_errno;return 0;
}

/* Ticket order is publication order, not an atomic-operation linearization. */
static void spu_ar_publish_ticket(ps3_spu_atomic_record_entry* entry,uint64_t ticket)
{
    spu_ar_slot* slot=&s_spu_ar_slots[(ticket-1)%PS3_SPU_ATOMIC_RECORD_CAPACITY];
    uint32_t free_slot=0;
    if(!atomic_compare_exchange_strong_explicit(&slot->busy,&free_slot,1,
            memory_order_acquire,memory_order_relaxed)) {
        atomic_fetch_add_explicit(&s_spu_ar_dropped,1,memory_order_relaxed);return;
    }
    const uint64_t previous=atomic_load_explicit(&slot->sequence,memory_order_relaxed);
    if(previous>ticket) {
        atomic_fetch_add_explicit(&s_spu_ar_dropped,1,memory_order_relaxed);
        atomic_store_explicit(&slot->busy,0,memory_order_release);return;
    }
    entry->sequence=ticket;slot->entry=*entry;
    atomic_store_explicit(&slot->sequence,ticket,memory_order_release);
    atomic_fetch_add_explicit(&s_spu_ar_published,1,memory_order_relaxed);
    if(previous)atomic_fetch_add_explicit(&s_spu_ar_overwritten,1,memory_order_relaxed);
    atomic_store_explicit(&slot->busy,0,memory_order_release);
}

static uint32_t spu_ar_read_be32(const uint8_t* p)
{ return (uint32_t)p[0]<<24 | (uint32_t)p[1]<<16 | (uint32_t)p[2]<<8 | p[3]; }

static int spu_ar_begin(const spu_context* ctx,uint32_t cmd,ps3_spu_atomic_record_entry* entry)
{
    if(cmd!=MFC_GETLLAR_CMD&&cmd!=MFC_PUTLLC_CMD&&cmd!=MFC_PUTLLUC_CMD&&cmd!=MFC_PUTQLLUC_CMD)
        return 0;
    if(ctx->mfc_eah!=0)return 0; /* this recorder's watched-EA contract is32-bit */
    const uint32_t line=ctx->mfc_eal&~127u;
    if(line!=(s_spu_ar_word&~127u))return 0;
    const uint32_t pc=ctx->pc&SPU_LS_MASK;
    uint32_t code=0;
    for(unsigned i=0;i<4;i++) {
        if(ctx->resident_code[i].image_id&&pc>=ctx->resident_code[i].lsa&&
                pc-ctx->resident_code[i].lsa<ctx->resident_code[i].size) {
            code=(uint32_t)ctx->resident_code[i].image_id;break;
        }
    }
    int selected=0;
    for(uint32_t i=0;i<s_spu_ar_count;i++)if(code==s_spu_ar_ids[i])selected=1;
    const uint32_t lsa=ctx->mfc_lsa&SPU_LS_MASK;
    if(!ctx->ls||lsa>SPU_LS_SIZE-128u)return 0;
    if(!selected) {
        if(!(s_spu_ar_flags&PS3_SPU_ATOMIC_RECORD_INCLUDE_OTHER_PUT_WORD_CHANGES)||
                cmd!=MFC_PUTLLC_CMD||ctx->resv_ea!=line)return 0;
        const uint32_t offset=s_spu_ar_word&127u;
        if(spu_ar_read_be32(ctx->ls+lsa+offset)==spu_ar_read_be32(ctx->resv_line+offset))
            return 0;
    }
    memset(entry,0,sizeof(*entry));entry->begin_qpc_ns=spu_host_ns();
    entry->context=(uint64_t)(uintptr_t)ctx;entry->cmd=cmd;entry->line_ea=line;entry->lsa=lsa;
    entry->word_ea=s_spu_ar_word;entry->spu_id=ctx->spu_id;
    entry->context_image_id=(uint32_t)ctx->image_id;entry->code_image_id=code;
    entry->ctx_pc=pc;entry->r0_link=ctx->gpr[0]._u32[0];
    entry->wid=spu_ar_read_be32(ctx->ls+0x1DC);
    entry->gpr3=ctx->gpr[3]._u32[0];entry->gpr4=ctx->gpr[4]._u32[0];
    entry->gpr6=ctx->gpr[6]._u32[0];entry->gpr7=ctx->gpr[7]._u32[0];
    entry->gpr8=ctx->gpr[8]._u32[0];entry->gpr9=ctx->gpr[9]._u32[0];
    entry->gpr13=ctx->gpr[13]._u32[0];entry->gpr80=ctx->gpr[80]._u32[0];
    if(cmd!=MFC_GETLLAR_CMD)entry->word_value=spu_ar_read_be32(ctx->ls+lsa+(s_spu_ar_word&127u));
    return 1;
}

/* ---------------------------------------------------------------------------
 * Clean SPU job abort (longjmp). The `br .` halt idiom and other terminal
 * spins can't be escaped by setting a status flag (lifted code never checks
 * it), so spu_halt() longjmps back to spu_run_with_halt() in the dispatcher.
 * -----------------------------------------------------------------------*/
#if defined(_MSC_VER)
#  define SPU_TLS __declspec(thread)
#else
#  define SPU_TLS __thread
#endif
/* Diagnostic only: no context registry, extra clock read, or guest mutation. */
static _Atomic(spu_decrementer_observer_fn) s_decrementer_observer;
static SPU_TLS uint64_t s_decrementer_read_ordinal;
void spu_decrementer_observer_set(spu_decrementer_observer_fn observer)
{
    atomic_store_explicit(&s_decrementer_observer, observer, memory_order_release);
}

/* Called after an SPU atomic commits a 128-byte line, with the lock-line lock
 * released. cellSpurs sets it so a PPU blocked in cellSpursEventFlagWait wakes
 * when a task sets the flag, instead of on its next 2 ms poll. */
void (*g_spu_line_commit_hook)(uint32_t line) = 0;
/* cellSpursModulePoll: the workload a scheduler would have this SPU run now,
 * given the polling module's own (libs/spurs, PS3RECOMP_SPURS_MODULE_POLL_
 * PREEMPT). Returning the current workload keeps the module running; NULL
 * (the default) never preempts. */
uint32_t (*g_spurs_module_poll_hook)(uint32_t spurs_ea, uint32_t wid, uint32_t spu_num) = 0;
/* Called by host-side writers of guest memory (an RSX label publication) that
 * opt in to waking line watchers; cellSpurs sets it to its line-commit wake. */
void (*g_host_line_write_hook)(uint32_t line) = 0;
/* The context whose atomic is being reported to g_spu_line_commit_hook, for the
 * hook's opt-in diagnostics only (cellSpurs PS3RECOMP_SPURS_DISPATCH_DIAG). */
static SPU_THREAD_LOCAL const spu_context* t_commit_ctx;
int spu_commit_ctx_describe(uint32_t* image, uint32_t* pc, uint32_t* lr, uint32_t* spu, int* code_image)
{
    const spu_context* c = t_commit_ctx;
    if (!c) return 0;
    *image = (uint32_t)c->image_id; *pc = c->pc & SPU_LS_MASK;
    *lr = c->gpr[0]._u32[0] & SPU_LS_MASK; *spu = c->spu_id;
    *code_image = 0;
    for (unsigned i = 0; i < 4; ++i)
        if (c->resident_code[i].image_id && *pc >= c->resident_code[i].lsa &&
            *pc - c->resident_code[i].lsa < c->resident_code[i].size) {
            *code_image = c->resident_code[i].image_id;
            break;
        }
    return 1;
}
/* PS3RECOMP_SPU_LINE_WATCH=<hex EA>[,<hex EA>...][:<start s>:<seconds>] (opt-in diagnostic, numbers only): every
 * committed SPU atomic (PUTLLC success, PUTLLUC) on the 128-byte line holding
 * that word, with a monotonic timestamp, SPU, image, SPURS workload (LS 0x1DC),
 * pc, link, the streamed job image being run and the word's value after the
 * commit. Capped. */
static uint32_t s_line_watch = 1u;   /* 1: not read yet; else the first watched EA, 0 off */
static uint32_t s_line_watch_eas[4];
static unsigned s_line_watch_n;
static void spu_line_watch_commit(const spu_context* c, uint32_t ea)
{
    static uint64_t from_ns, to_ns;
    const uint64_t now = spu_watch_now_ns();
    if (s_line_watch == 1u) {
        /* <hex EA>[,<hex EA>...up to 4][:<start s>:<seconds>], the window counted from this first call. */
        const char* e = getenv("PS3RECOMP_SPU_LINE_WATCH");
        s_line_watch = 0u;
        if (e && *e) {
            const char* p = e;
            while (s_line_watch_n < 4) {
                char* end = NULL;
                const unsigned long v = strtoul(p, &end, 16);
                if (end == p) break;
                s_line_watch_eas[s_line_watch_n++] = (uint32_t)v & ~3u;
                p = end;
                if (*p != ',') break;
                p++;
            }
            if (s_line_watch_n) s_line_watch = s_line_watch_eas[0] ? s_line_watch_eas[0] : 4u;
        }
        double start = 0, secs = 0;
        const char* colon = e ? strchr(e, ':') : NULL;
        if (colon && sscanf(colon + 1, "%lf:%lf", &start, &secs) == 2 && secs > 0) {
            from_ns = now + (uint64_t)(start * 1e9); to_ns = from_ns + (uint64_t)(secs * 1e9);
        } else { from_ns = 0; to_ns = UINT64_MAX; }
    }
    if (!s_line_watch || now < from_ns || now >= to_ns) return;
    unsigned hit = 4u;
    for (unsigned i = 0; i < s_line_watch_n; i++) if ((ea & ~127u) == (s_line_watch_eas[i] & ~127u)) { hit = i; break; }
    if (hit == 4u) return;
    static unsigned n;
    if (__atomic_fetch_add(&n, 1u, __ATOMIC_RELAXED) >= 400000u) return;
    const uint32_t pc = c->pc & SPU_LS_MASK;
    int job = 0;
    for (unsigned i = 0; i < 4; ++i)
        if (c->resident_code[i].image_id && pc >= c->resident_code[i].lsa &&
            pc - c->resident_code[i].lsa < c->resident_code[i].size) { job = c->resident_code[i].image_id; break; }
    const uint8_t* w = vm_base + s_line_watch_eas[hit];
    fprintf(stderr, "[spu-line-watch] t=%llu line=0x%08X spu=%u image=%d wid=%u pc=0x%05X lr=0x%05X job=%d word=0x%08X\n",
            (unsigned long long)now, ea & ~127u, c->spu_id, c->image_id,
            spu_ls_read32(c, 0x1DC), pc, c->gpr[0]._u32[0] & SPU_LS_MASK, job,
            (uint32_t)w[0] << 24 | (uint32_t)w[1] << 16 | (uint32_t)w[2] << 8 | w[3]);
}
/* spu_workload.c: wakes tasks parked in WAIT_SIGNAL on that line's taskset. */
void spu_taskset_line_committed(uint32_t line);
/* SPU_LS_WATCH=0x1BE80[,0x927D80...]: watch up to 4 16-byte LS lines (reads
 * and writes) in every SPU image. See spu_ls_watch_hit2 for the fast path. */
#define SPU_WATCH_MAX 4
int g_spu_ls_watch_n = -1;
static unsigned s_spu_ls_watch[SPU_WATCH_MAX];
unsigned* spu_ls_watch_list(int* out_n)
{
    if (g_spu_ls_watch_n < 0) {
        int n = 0; const char* e = getenv("SPU_LS_WATCH");
        while (e && *e && n < SPU_WATCH_MAX) {
            s_spu_ls_watch[n++] = (unsigned)strtoul(e, (char**)&e, 0) & ~0xFu;
            while (*e == ',' || *e == ' ') e++;
        }
        g_spu_ls_watch_n = n;
    }
    *out_n = g_spu_ls_watch_n;
    return s_spu_ls_watch;
}
void spu_ls_watch_slow(uint32_t lsa, int is_write, const uint8_t* p, uint32_t pc, uint32_t lr)
{
    int n; spu_ls_watch_list(&n);
    if (!n) return;
    uint32_t a = lsa & (SPU_LS_MASK & ~0xFu);
    for (int i = 0; i < g_spu_ls_watch_n; i++) {
        if (s_spu_ls_watch[i] == a) {
            fprintf(stderr, "[spu-watch %s 0x%05X pc=0x%05X lr=0x%05X] "
                "%02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
                is_write ? "WR" : "rd", a, pc, lr,
                p[0],p[1],p[2],p[3], p[4],p[5],p[6],p[7],
                p[8],p[9],p[10],p[11], p[12],p[13],p[14],p[15]);
            fflush(stderr);
            break;
        }
    }
}

static SPU_TLS jmp_buf s_spu_halt_env;
static SPU_TLS int     s_spu_halt_armed = 0;

void spu_lean_abandoned(spu_context* ctx, uint32_t kept, const char* where)
{
    if (ctx->lean_depth > kept) {
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 16))
            fprintf(stderr, "[spu] %s abandoned %u --lean-calls frame(s) at 0x%05X img=%d: their callers' "
                    "registers outside the callees were not stored and are lost (lift without --lean-calls)\n",
                    where, ctx->lean_depth - kept, (unsigned)(ctx->pc & SPU_LS_MASK), ctx->image_id);
    }
    ctx->lean_depth = kept;
}

/* A non-local return replaces the old host call chain without changing
 * any architectural registers, local store, or pending guest work. */
void spu_restart_dispatch(spu_context* ctx)
{
    ctx->region_dispatch_valid=0;
    g_spu_trampoline_fn = 0;
    if (s_spu_halt_armed) spu_interp_attr_unwind(), SPU_LONGJMP(s_spu_halt_env, 2);
    fprintf(stderr, "[spu] non-local return outside execution driver at 0x%05X\n", ctx->pc);
    ctx->status = SPU_STATUS_STOPPED_BY_HALT;
}

/* SPU->PPU outbound-mailbox delivery hook. The SPU writing WrOutMbox /
 * WrOutIntrMbox must wake PPU code blocked on the SPURS event queue bound to
 * the SPU thread group (e.g. cellSpursInitialize). lv2_register.c installs a
 * handler that maps spu_group_id -> connected event queue and pushes an event.
 * NULL until installed (plain SPU jobs with no PPU listener stay a no-op). */
int (*g_spu_user_event_hook)(spu_context*, uint32_t) = NULL;
void (*g_spu_out_mbox_hook)(uint32_t group_id, uint32_t spu_id,
                            int is_intr, uint32_t value) = 0;

/* Every MFC PUT an SPU completes, if anyone is listening. Installed by the GCM
 * layer (libs/video/cellGcmSys.c), which needs it to find the RSX pushbuffer:
 * a title whose SPUs build the command stream never tells libgcm where that
 * stream is, so the only evidence is the DMA that writes it. NULL until
 * installed, so a title with no SPU-built FIFO pays nothing. */
void (*g_spu_put_hook)(uint32_t ea, uint32_t size) = 0;

/* The policy-run recorder's halt hook (PS3RECOMP_SPURS_PM_RECORD_REGS); NULL unless set. */
void (*g_spurs_pm_halt_hook)(spu_context*) = 0;

void spu_halt(spu_context* ctx)
{
    ctx->region_dispatch_valid=0;
    if (g_spurs_pm_halt_hook && ctx->pm_observer)
        g_spurs_pm_halt_hook(ctx);
    /* Register/context dump at halt-asserts: the WWS job's parameter guard
     * (heqi 0x1650 in job_wws_7BD900) checks (r12 bit0) & (r9 16-aligned) &
     * (r15 != 0) -- job descriptor/ABI values our execute path must supply.
     * Dump the low registers + the job's parameter area so a firing assert
     * names exactly which input is wrong. */
    { static int _n = 0;
      if (_n < 6 && ctx->status == SPU_STATUS_STOPPED_BY_HALT) { _n++;
        fprintf(stderr, "[spu-halt] img=%d pc=0x%05X regs:", ctx->image_id,
                ctx->pc & SPU_LS_MASK);
        for (int r = 3; r <= 16; r++)
            fprintf(stderr, " r%d=%08X", r, ctx->gpr[r]._u32[0]);
        fprintf(stderr, " r80=%08X r85=%08X\n",
                ctx->gpr[80]._u32[0], ctx->gpr[85]._u32[0]);
        fflush(stderr);
      } }
    if (s_spu_halt_armed) { s_spu_halt_armed = 0; spu_interp_attr_unwind(), SPU_LONGJMP(s_spu_halt_env, 1); }
}

/* Diagnostic: dump the taskset-policy scheduler's working tables (LS 0x2700..)
 * at func_00000E60 entry, to reverse why it computes "no runnable task". Env
 * YDKJ_E60. Called from the lifted taskset policy. */
void spu_dbg_e60(spu_context* ctx)
{
    static int s_e = -1; if (s_e < 0) s_e = getenv("YDKJ_E60") ? 1 : 0;
    if (!s_e) return;
    static int _d = 0; if (!PS3_LOG_FIRST(_d, 6)) return;
    const uint8_t* L = ctx->ls;
    #define RD(o) (((uint32_t)L[(o)]<<24)|((uint32_t)L[(o)+1]<<16)|((uint32_t)L[(o)+2]<<8)|L[(o)+3])
    fprintf(stderr, "[E60] r20=%08X r24=%08X | run2700=%08X ready2710=%08X pend2720=%08X en2730=%08X sig2740=%08X wait2750=%08X x2770=%08X\n",
            ctx->gpr[20]._u32[0], ctx->gpr[24]._u32[0],
            RD(0x2700), RD(0x2710), RD(0x2720), RD(0x2730), RD(0x2740), RD(0x2750), RD(0x2770));
    #undef RD
    fflush(stderr);
}

/* SPU `stop` / stop-and-signal. A real SPU stop HALTS the core; the previous
 * lifted emission only did `status=...; return;`, which unwound ONE frame and
 * let the caller's service loop keep running -- so a SPURS policy doing
 * stop-and-signal in a loop spun millions of times instead of yielding. Halt the
 * host SPU thread (longjmp to spu_run_with_halt) so the job stops AT the stop,
 * with ctx->status + the outbound mailbox value available for the dispatcher to
 * service. Env YDKJ_STOP_NOHALT restores the old (looping) behavior for A/B. */
void spu_stop(spu_context* ctx)
{
    /* A lifted `stop` sets status and RETURNS to its caller -- for a SPURS
     * policy this is stop-and-signal: it returns up into the kernel/policy
     * service loop, which continues (i.e. the SPU "resumes" past the stop). That
     * resume-by-return behavior is correct; the previous spin was caused by the
     * lack of (a) a PPU listener for the outbound mailbox and (b) mailbox
     * backpressure -- both handled in the channel write path, not here. So by
     * default DO NOT halt. Env YDKJ_STOP_HALT forces a hard halt (longjmp) for
     * A/B experiments (it makes the kernel terminate, which the game restarts). */
    static int s_halt = -1;
    if (s_halt < 0) s_halt = getenv("YDKJ_STOP_HALT") ? 1 : 0;
    ctx->status = SPU_STATUS_STOPPED_BY_STOP;
    if (s_halt) spu_halt(ctx);
}

/* SPU_FLOAT_RZ=1: SPU code runs with FPCR at round toward zero with flush-to-zero, so the
 * single-precision helpers take their native form (spu_helpers.h, spu__nv_rz). The mode is set
 * on entry to spu_run_with_halt and the caller's FPCR is put back on the way out (normal return,
 * halt, nested run): a run can happen synchronously on a PPU thread (a workload dispatched from
 * the PPU caller), whose floating point must keep round to nearest with denormals. Double
 * precision restores the default around itself inside a run. arm64 only; elsewhere the exact
 * forms always run. Returns the FPCR to restore, or ~0 when nothing was changed. */
static uint64_t spu_float_mode_enter(void)
{
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)
    static atomic_int s_on = -1;
    int on = atomic_load_explicit(&s_on, memory_order_relaxed);
    if (on < 0) {
        const char* e = getenv("SPU_FLOAT_RZ");
        on = e && !strcmp(e, "1");
        atomic_store_explicit(&s_on, on, memory_order_relaxed);
    }
    if (!on) return ~0ull;
    uint64_t v;
    __asm__ volatile("mrs %0, fpcr" : "=r"(v));
    if (v == SPU_FPCR_RZFZ) return ~0ull;   /* nested run: the outer one restores */
    __asm__ volatile("msr fpcr, %0" :: "r"((uint64_t)SPU_FPCR_RZFZ));
    return v;
#else
    return ~0ull;
#endif
}
static void spu_float_mode_leave(uint64_t outer)
{
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)
    if (outer != ~0ull) __asm__ volatile("msr fpcr, %0" :: "r"(outer));
#else
    (void)outer;
#endif
}

/* Run a lifted SPU entry with a halt landing pad. Returns 1 if the job halted
 * (via spu_halt), 0 if it returned normally. */
int spu_run_with_halt(void (*entry)(spu_context*), spu_context* ctx)
{
    const uint64_t fpcr_outer = spu_float_mode_enter();   /* not modified after setjmp */
    ctx->region_dispatch_valid=0;
    int halted = 0;
    /* Job-args probe: image-1 (the WWS job binary) entries arrive at the crt
     * with r3/r4 zeroed in SOME runs while the jm2 runner sets them -- count
     * and stamp every image-1 run here to find the argless caller. */
    if (ctx->image_id == 1) {
        static int _n = 0;
        if (_n < 12) { _n++;
            fprintf(stderr, "[rwh] #%d img=1 ctx=%p r3=%08X r4=%08X entry=%p\n",
                    _n, (void*)ctx, ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0],
                    (void*)entry);
            fflush(stderr); }
    }
    /* Also discard any saved register file keyed to this context pointer:
     * contexts are stack locals, so the address recurs and a stale save from
     * an earlier run would be restored over this job's arguments. */
    { extern void spu_irq_regs_forget(spu_context*); spu_irq_regs_forget(ctx); }
    ctx->steps = 0;   /* fresh run: step 0 is the entry */
    /* The host stack is empty here by definition, so no lifted caller frame
     * is live. A persistent context (a SPURS policy module re-entered every
     * scheduling quantum) otherwise carries the depth its last quantum
     * halted at: two frames per quantum for an idle job manager, and the
     * recursion guard halted the SPU at 2000 after a few minutes of idling. */
    ctx->host_depth = 0;
    ctx->lean_depth = 0;
    ctx->irq_frame = 0;
    ctx->drain_ret_pc = 0;
    /* Nest-safe: a job run synchronously from inside another SPU's execution
     * re-enters here on the same host thread. The halt target is per-thread,
     * so save the outer one and put it back on the way out -- otherwise the
     * outer run's next halt longjmps into this (by then dead) frame, and a
     * stack-local job context skips its coherency unregister (GH3: crashes in
     * spu_coh_notify_write on a freed stack). */
    jmp_buf outer_env; const int outer_armed = s_spu_halt_armed;
    if (outer_armed) memcpy(outer_env, s_spu_halt_env, sizeof(jmp_buf));
    s_spu_halt_armed = 1;
    g_spu_trampoline_fn = 0;                        /* no stale transfer pending */
    /* Lockstep gate (env SPU_LOCKSTEP, default off): join the round-robin
     * ring and BLOCK until this ctx holds the run token, so only one lifted SPU
     * executes at a time. No-op when unarmed. The thread-local halt env above
     * makes a token pause/resume mid-run safe. */
    yz_lockstep_register(ctx);
    switch (SPU_SETJMP(s_spu_halt_env)) {
    case 1:
        ctx->region_dispatch_valid=0;
        halted = 1;
        ctx->lean_depth = 0;   /* a halted run is not resumed */
        g_spu_trampoline_fn = 0;
        break;
    case 2:
        ctx->region_dispatch_valid=0;
        /* A one-way guest stack reset invalidates every lifted host caller.
         * Re-enter its target with the same guest state on the driver stack. */
        ctx->host_depth = 0;
        spu_lean_abandoned(ctx, 0, "restart");
        g_spu_trampoline_fn = 0;
        spu_indirect_branch(ctx);
        SPU_DRAIN(ctx);
        break;
    default:
        spu_jmp_no_unwind(s_spu_halt_env);
        /* SPU_DRAIN trampoline model: the top-level entry runs until its first
         * cross-function tail transfer, which sets g_spu_trampoline_fn and
         * returns; the drain loop re-enters each queued target until the SPU
         * halts (stop -> longjmp) or the trampoline empties. Nested brsl/bisl
         * calls drain inside their own call brackets (see the lifter). */
        entry(ctx);
        { static int _e = 0; static int s_aw = -1;
          if (s_aw < 0) s_aw = getenv("SPU_ARGWATCH") ? 1 : 0;
          if (s_aw && _e < 8) { _e++;
              fprintf(stderr, "[argwatch] after entry(): img=%d pc=0x%05X "
                      "r2=0x%08X r3=0x%08X r4=0x%08X\n", ctx->image_id,
                      (uint32_t)ctx->pc & SPU_LS_MASK, ctx->gpr[2]._u32[0],
                      ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0]);
              fflush(stderr); } }
        SPU_DRAIN(ctx);
    }
    ctx->region_dispatch_valid=0;
    yz_lockstep_unregister(ctx);   /* leave the ring; hand the token onward */
    s_spu_halt_armed = outer_armed;
    if (outer_armed) memcpy(s_spu_halt_env, outer_env, sizeof(jmp_buf));
    spu_float_mode_leave(fpcr_outer);
    return halted;
}

/* Native workunit service scope; implemented beside the private halt TLS. */
extern void (*spu_take_interrupt(spu_context*,void (*)(spu_context*)))(spu_context*);
extern int spu_irq_regs_maybe_restore(spu_context*);
static int spu_native_service_call_impl(spu_context* ctx,uint32_t entry_pc,uint32_t return_pc,int prepared_link)
{
    if (!ctx || ctx->ls != ctx->ls_store || ctx->status != SPU_STATUS_RUNNING ||
        ctx->irq_frame || ctx->irq_saved || g_spu_trampoline_fn ||
        entry_pc >= SPU_LS_SIZE || return_pc >= SPU_LS_SIZE ||
        ((entry_pc | return_pc) & 3u) ||
        (ctx->gpr[1]._u32[0] & 15u) || ctx->host_depth == UINT32_MAX)
        return -1;
    const uint32_t stack = ctx->gpr[1]._u32[0];
    const uint32_t depth = ctx->host_depth;
    const uint32_t lean = ctx->lean_depth;
    const uint32_t outer_return = ctx->drain_ret_pc;
    const int image = ctx->image_id;
    const int outer_armed = s_spu_halt_armed;
    jmp_buf outer_env;
    if (outer_armed) memcpy(outer_env, s_spu_halt_env, sizeof outer_env);
    s_spu_halt_armed = 1;
    int result;
    int reason = SPU_SETJMP(s_spu_halt_env);
    if (reason == 0) spu_jmp_no_unwind(s_spu_halt_env);
    if (reason == 1) {
        result = 1;
    } else {
        /* A restart discards only this service's inner host frames. The
         * enclosing native POD owner remains below this landing pad. Its
         * effects and state are not recreated or replayed. */
        ctx->host_depth = depth + 1;
        if (reason) spu_lean_abandoned(ctx, lean, "service restart");
        ctx->irq_frame = 0;
        ctx->region_dispatch_valid = 0;
        if (reason == 0 && entry_pc == return_pc) {
            /* A native-body interrupt checkpoint has no guest callee and
             * must not overwrite its architectural link. The native owner
             * remains live below this scope while the genuine handler runs. */
            ctx->pc = return_pc;
            SPU_LR_POLL(ctx);
            g_spu_trampoline_fn = ctx->int_enable &&
                (ctx->event_status & ctx->event_mask) ?
                spu_take_interrupt(ctx, 0) : 0;
        } else {
            if (reason == 0) {
                if (!prepared_link) ctx->gpr[0] = spu_link(return_pc);
                ctx->pc = entry_pc;
            }
            g_spu_trampoline_fn = spu_indirect_branch;
        }
        spu_drain_call(ctx, return_pc);
        /* The exact return target can stop a drain before indirect dispatch
         * sees the IRET. Complete the same architectural register restoration
         * here; no saved handler state may leak into native continuation. */
        spu_irq_regs_maybe_restore(ctx);
        spu_img_restore(ctx, image);
        result = ctx->pc == return_pc && ctx->gpr[1]._u32[0] == stack &&
            ctx->image_id == (ctx->module_img_a00 ? ctx->module_img_a00 : image) &&
            ctx->status == SPU_STATUS_RUNNING && !ctx->irq_frame &&
            !ctx->irq_saved ? 0 : -1;
    }
    g_spu_trampoline_fn = 0;
    ctx->host_depth = depth;
    ctx->lean_depth = lean;
    ctx->irq_frame = 0;
    ctx->drain_ret_pc = outer_return;
    ctx->region_dispatch_valid = 0;
    s_spu_halt_armed = outer_armed;
    if (outer_armed) memcpy(s_spu_halt_env, outer_env, sizeof outer_env);
    return result;
}

int spu_native_service_call(spu_context* ctx,uint32_t entry_pc,uint32_t return_pc)
{ return spu_native_service_call_impl(ctx,entry_pc,return_pc,0); }

int spu_native_service_call_prepared(spu_context* ctx,uint32_t entry_pc,uint32_t return_pc)
{ return spu_native_service_call_impl(ctx,entry_pc,return_pc,1); }

/* Keep a plain-C native owner's cleanup reachable even when a direct channel
 * operation halts/restarts. Guest services install their own nested scopes. */
int spu_native_owner_call(spu_context* ctx, void (*body)(spu_context*))
{
    if (!ctx || !body || ctx->status != SPU_STATUS_RUNNING) return -1;
    const int outer_armed = s_spu_halt_armed;
    const uint32_t depth = ctx->host_depth, outer_return = ctx->drain_ret_pc, lean = ctx->lean_depth;
    jmp_buf outer_env;
    if (outer_armed) memcpy(outer_env, s_spu_halt_env, sizeof outer_env);
    s_spu_halt_armed = 1;
    int reason = SPU_SETJMP(s_spu_halt_env);
    if (reason == 0) spu_jmp_no_unwind(s_spu_halt_env);
    if (!reason) body(ctx);
    if (reason) {
        ctx->host_depth = depth;
        if (reason == 2) spu_lean_abandoned(ctx, lean, "owner restart");
        ctx->lean_depth = lean;
        ctx->drain_ret_pc = outer_return;
        ctx->region_dispatch_valid = 0;
        g_spu_trampoline_fn = 0;
    }
    s_spu_halt_armed = outer_armed;
    if (outer_armed) memcpy(s_spu_halt_env, outer_env, sizeof outer_env);
    return reason;
}

/* ===========================================================================
 * One private MFC engine per live virtual context. Persistent policy contexts
 * outnumber physical SPUs even when their scheduling quanta run sequentially.
 * Registry nodes have stable addresses and survive a quantum, including stalled
 * lists and tag state. The registry lock protects lookup/publication/removal;
 * the context's single execution owner protects its engine after lookup.
 * Release is permitted only after that owner has stopped using the context.
 * ===========================================================================*/
typedef struct spu_mfc_slot {
    spu_context* ctx;
    mfc_engine mfc;
    struct spu_mfc_slot* next;
} spu_mfc_slot;

static spu_mfc_slot* s_mfc_slots;
static SRWLOCK s_mfc_claim_lock = SRWLOCK_INIT;

/* SPU_PCSAMPLE=<secs>: every <secs>, print image and pc of every context
 * holding an MFC slot -- i.e. every live SPU that has done DMA. Answers
 * "which SPU task never returned, and where is it" without a debugger. */
static DWORD WINAPI spu_pcsample_thread(LPVOID p)
{
    const DWORD ms = (DWORD)(uintptr_t)p;
    for (;;) {
        Sleep(ms);
        int i = 0;
        AcquireSRWLockShared(&s_mfc_claim_lock);
        for (spu_mfc_slot* slot = s_mfc_slots; slot; slot = slot->next, i++) {
            spu_context* c = slot->ctx;
            if (c) fprintf(stderr, "[pcsample] slot=%d img=%d spu=0x%X pc=0x%05X lr=0x%05X"
                                   " r3=0x%08X r81=0x%08X r84=0x%X r13=0x%08X r14=0x%08X\n",
                           i, c->image_id, c->spu_id, (unsigned)(c->pc & SPU_LS_MASK),
                           (unsigned)(c->gpr[0]._u32[0] & SPU_LS_MASK), c->gpr[3]._u32[0],
                           c->gpr[81]._u32[0], c->gpr[84]._u32[0], c->gpr[13]._u32[0], c->gpr[14]._u32[0]);
        }
        ReleaseSRWLockShared(&s_mfc_claim_lock);
        fflush(stderr);
    }
}

/* Default-off memoization of the last virtual owner used by this host thread.
 * Engines remain registry-owned, not host-thread or physical-SPU-owned. A hit
 * borrows exactly the same pointer as the locked path; both require the owner
 * to stop before release/range cleanup. No context layout or memory is touched.
 *
 * Cleanup publishes a new generation before freeing any slot. A stale TLS
 * pointer is compared only after an acquire generation load and is never
 * dereferenced on mismatch. Other owners' cleanup conservatively drops hits.
 * Capture generations under the registry lock so a miss cannot bless an old
 * pointer with a generation published by concurrent cleanup. Saturation disables
 * hits permanently rather than permitting a generation-wrap ABA. */
static _Atomic(uint64_t) s_mfc_cache_generation = 1;
static SPU_TLS struct {
    spu_context* ctx;
    mfc_engine* engine;
    uint64_t generation;
} s_mfc_recent;
static int spu_mfc_cache_enabled(void)
{
    static atomic_int cached;
    int value = atomic_load_explicit(&cached, memory_order_relaxed);
    if (!value) {
        const char* flag = getenv("SPU_MFC_LOOKUP_CACHE");
        value = flag && !strcmp(flag, "1") ? 2 : 1;
        atomic_store_explicit(&cached, value, memory_order_relaxed);
    }
    return value == 2;
}
static void spu_mfc_cache_remember(spu_context* ctx, mfc_engine* engine)
{
    /* Caller holds either registry lock; removal cannot interleave here. */
    s_mfc_recent.ctx = ctx;
    s_mfc_recent.engine = engine;
    s_mfc_recent.generation = atomic_load_explicit(&s_mfc_cache_generation, memory_order_relaxed);
}
static void spu_mfc_cache_invalidate(void)
{
    /* Caller holds the writer lock. Keep UINT64_MAX as a permanent slow mode. */
    uint64_t generation = atomic_load_explicit(&s_mfc_cache_generation, memory_order_relaxed);
    if (generation != UINT64_MAX)
        atomic_store_explicit(&s_mfc_cache_generation, generation + 1, memory_order_release);
}

static mfc_engine* mfc_for(spu_context* ctx)
{
    int cache_enabled = spu_mfc_cache_enabled();
    if (cache_enabled) {
        uint64_t generation = atomic_load_explicit(&s_mfc_cache_generation, memory_order_acquire);
        if (generation != UINT64_MAX && generation == s_mfc_recent.generation &&
            ctx == s_mfc_recent.ctx)
            return s_mfc_recent.engine;
    }
    { static volatile LONG started = 0; static int s_pcsample = -1; const char* e;
      if (s_pcsample < 0) s_pcsample = getenv("SPU_PCSAMPLE") ? 1 : 0;   /* per MFC op: read once */
      if (s_pcsample && !started && (e = getenv("SPU_PCSAMPLE")) && !InterlockedExchange(&started, 1))
          CreateThread(NULL, 0, spu_pcsample_thread, (LPVOID)(uintptr_t)(atoi(e) * 1000), 0, NULL); }
    AcquireSRWLockShared(&s_mfc_claim_lock);
    for (spu_mfc_slot* slot = s_mfc_slots; slot; slot = slot->next) {
        if (slot->ctx == ctx) {
            if (cache_enabled) spu_mfc_cache_remember(ctx, &slot->mfc);
            ReleaseSRWLockShared(&s_mfc_claim_lock);
            return &slot->mfc;
        }
    }
    ReleaseSRWLockShared(&s_mfc_claim_lock);

    /* A concurrent miss may publish while the read lock is released. Recheck
     * under the writer lock before creating this context's private engine. */
    AcquireSRWLockExclusive(&s_mfc_claim_lock);
    for (spu_mfc_slot* slot = s_mfc_slots; slot; slot = slot->next) {
        if (slot->ctx == ctx) {
            if (cache_enabled) spu_mfc_cache_remember(ctx, &slot->mfc);
            ReleaseSRWLockExclusive(&s_mfc_claim_lock);
            return &slot->mfc;
        }
    }
    spu_mfc_slot* slot = (spu_mfc_slot*)malloc(sizeof(*slot));
    if (!slot) {
        fprintf(stderr, "[SPU] cannot allocate private MFC engine for context %p\n", (void*)ctx);
        fflush(stderr);
        abort(); /* Shared fallback state would silently corrupt DMA completion. */
    }
    slot->ctx = ctx;
    mfc_engine_init(&slot->mfc);
    slot->next = s_mfc_slots;
    s_mfc_slots = slot;
    if (cache_enabled) spu_mfc_cache_remember(ctx, &slot->mfc);
    ReleaseSRWLockExclusive(&s_mfc_claim_lock);
    return &slot->mfc;
}

void spu_mfc_release(spu_context* ctx)
{
    if (!ctx) return;
    AcquireSRWLockExclusive(&s_mfc_claim_lock);
    for (spu_mfc_slot** link = &s_mfc_slots; *link; link = &(*link)->next) {
        if ((*link)->ctx != ctx) continue;
        spu_mfc_slot* slot = *link;
        *link = slot->next;
        spu_mfc_cache_invalidate();
        free(slot);
        break;
    }
    ReleaseSRWLockExclusive(&s_mfc_claim_lock);
}

/* Exit safety net for contexts unwound off a departing thread's stack.
 * Pointer comparisons suffice: the abandoned context need not be readable. */
void spu_mfc_forget_range(uintptr_t lo, uintptr_t hi)
{
    AcquireSRWLockExclusive(&s_mfc_claim_lock);
    for (spu_mfc_slot** link = &s_mfc_slots; *link;) {
        spu_mfc_slot* slot = *link;
        uintptr_t owner = (uintptr_t)slot->ctx;
        if (owner >= lo && owner < hi) {
            *link = slot->next;
            spu_mfc_cache_invalidate();
            free(slot);
        } else {
            link = &slot->next;
        }
    }
    ReleaseSRWLockExclusive(&s_mfc_claim_lock);
}

/* ===========================================================================
 * Atomic reservation (GETLLAR / PUTLLC / PUTLLUC) -- real lock-line semantics
 *
 * Multiple SPU kernel threads (the SPURS workload runtime runs several SPUs on
 * one shared lock-free queue) issue GETLLAR/PUTLLC on the SAME 128-byte lines.
 * Without honoring the reservation, two SPUs both "claim" the same slot and the
 * queue corrupts (observed: the 2nd claim returns garbage [1,1,1,1] -> the SPU
 * traps). PUTLLC must FAIL when the line changed since GETLLAR. We implement the
 * compare-and-swap under one global lock across all SPU host threads.
 * ===========================================================================*/
extern uint8_t* vm_base;

/* The spinlock guarding all atomic line ops now lives in spu_coherency.c as
 * spu_lockline_lock/unlock. It used to be a file-static here, which serialized
 * SPU against SPU but left the PPU free to store into a line in the middle of
 * a PUTLLC's compare-and-commit -- the update the SPU was about to make would
 * be written over, and the SPU would never learn the line had changed. Same
 * lock, same critical sections, now shared with the PPU store paths. */

/* Total PUTLLC attempts (all SPUs). The PM flow trace (spurs_policy.c) reads
 * the delta across one policy run to find the run that performed a claim. */
volatile unsigned g_spu_putllc_count = 0;
/* PUTLLCs that hit the WATCHED sync line (g_barrier_sync_watch) -- isolates the
 * work-run on the stalled job queue from the dozen idle jobmanager instances. */
volatile unsigned g_spu_putllc_sync_hit = 0;

/* Lowest LS address treated as "not job code". Jobs load at 0 and
 * their stacks top out well below this; a branch at or above it with no
 * lifted code is a runaway, not a service call. */
#define SPU_JM2_KERNEL_BASE 0x15000u

/* Link-register value handed to a SPURS job so its final `bi $r0` lands
 * somewhere we recognise. The real job manager passes a return address into
 * itself; we have no manager, so we pass this and treat arriving here as job
 * completion. Chosen above the context/descriptor we park near the top of LS. */
#define SPU_JOB_RETURN_LS   0x3FF00u

/* Returns 1 if `cmd` is an atomic line op and was handled here, else 0. */
static int spu_mfc_atomic(spu_context* ctx, uint32_t cmd)
{
    /* Classify FIRST. Every MFC_Cmd write lands here, and only the switch at
     * the bottom used to filter -- so the uncommitted-EA guard below reported
     * ORDINARY DMA as `[spu-atomic]`. A plain put (0x20) to a garbage EA read
     * as an atomic spin, which is a genuinely misleading place to start
     * debugging from. Non-atomic commands belong to the DMA engine. */
    if (cmd != MFC_GETLLAR_CMD && cmd != MFC_PUTLLC_CMD &&
        cmd != MFC_PUTLLUC_CMD && cmd != MFC_PUTQLLUC_CMD)
        return 0;

    uint32_t ea  = ctx->mfc_eal & ~(uint32_t)(MFC_ATOMIC_LINE - 1);
    uint32_t lsa = ctx->mfc_lsa & SPU_LS_MASK;
    uint8_t* ls  = &ctx->ls[lsa];
    uint8_t* mem = vm_base + ea;
    const uint64_t observe=__atomic_load_n(&g_spu_atomic_observe_state,__ATOMIC_ACQUIRE);
    const int observing=observe ? spu_atomic_observe_begin(ctx,cmd,ea,observe) : 0;
    /* SPU_DMA_RANGE (spu_dma_range_window): atomic line ops touching the
     * window. The plain-transfer log in mfc_do_transfer never sees these, and
     * a ring cursor next to the buffer it allocates is exactly what they hit. */
    { uint32_t w_lo, w_hi;
      if (spu_dma_range_window(&w_lo, &w_hi) && ea < w_hi && ea + MFC_ATOMIC_LINE > w_lo) {
          static int _n = 0;
          if (PS3_LOG_FIRST(_n, 256)) {
              char rs[48];
              spu_dma_resident_text(ctx, rs, sizeof rs);
              fprintf(stderr, "[dma-range] pc=0x%05X atomic cmd=0x%X lsa=0x%05X ea=0x%08X size=%u img=%d res=%s window=0x%08X-0x%08X\n",
                      (uint32_t)ctx->pc & SPU_LS_MASK, cmd, lsa, ea, (unsigned)MFC_ATOMIC_LINE,
                      ctx->image_id, rs, w_lo, w_hi); } } }
    ps3_critical_write_token critical_write = {0};
    uint32_t critical_generation = ps3_critical_write_watched(ea,128) ? ps3_critical_context_generation(ctx) : 0;

    { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_POLLTRACE") ? 1 : 0;
      if (s_t) { static uint64_t s_n = 0; static uint32_t s_lastea = 0;
        if ((++s_n % 2000000) == 0 || ea != s_lastea) {
          if ((s_n % 2000000) == 0)
            fprintf(stderr, "[atomcnt] %llu atomic ops; last cmd=0x%X ea=0x%08X\n",
                    (unsigned long long)s_n, cmd, ea);
          s_lastea = ea; } } }
    /* SPU_ATOMTRACE=1 keeps the old 40-line cap; =<N> raises it. A busy image
     * (FMOD) exhausts 40 before a quieter one issues its first atomic, which
     * reads as "that image never does atomics" when it simply never got a line. */
    { static int s_at = -1;
      if (s_at < 0) { const char* e = getenv("SPU_ATOMTRACE");
                      int v = e ? atoi(e) : 0; s_at = e ? (v > 1 ? v : 40) : 0; }
      if (s_at) { static int _a=0; if (PS3_LOG_FIRST(_a, s_at))
        fprintf(stderr, "[atom] cmd=0x%02X ea=0x%08X (img=%d)\n", cmd, ea, ctx->image_id); } }
    /* cri task (img22) atomic on the taskset: dump the loaded bitset line so we can
     * see if the task reads MY taskset (0x4005E000) with my READY bit, or elsewhere. */
    { static int s_ct=-1; if(s_ct<0) s_ct=getenv("SPU_ATOMTRACE")?1:0;
      if(s_ct && ctx->image_id==22 && cmd==0xD0 && mfc_ea_range_committed(ea,16)) {
        static int _c=0; if(PS3_LOG_FIRST(_c, 24)){
          uint8_t* m=vm_base+ea;
          #define BW(o) (((uint32_t)m[o]<<24)|((uint32_t)m[o+1]<<16)|((uint32_t)m[o+2]<<8)|m[o+3])
          fprintf(stderr,"[cri-atom] GETLLAR ea=0x%08X line[0..0x30]: %08X %08X %08X %08X | %08X %08X %08X %08X | %08X %08X %08X %08X\n",
            ea, BW(0),BW(4),BW(8),BW(0xC), BW(0x10),BW(0x14),BW(0x18),BW(0x1C), BW(0x20),BW(0x24),BW(0x28),BW(0x2C));
          #undef BW
        } } }
    /* YDKJ_CRI_R4: dump the CellSpursTaskset bitsets when the policy atomically
     * touches my taskset (0x0F000000), to watch the task-activation state machine
     * (why task0 isn't selected+first-run). running@0 ready@0x10 pending@0x20
     * enabled@0x30 signalled@0x40 waiting@0x50 (each 16B; word0 = MSB, task0=bit127). */
    { static int s_td = -1; if (s_td < 0) s_td = (getenv("YDKJ_CRI_CHAIN") && getenv("SPU_ATOMTRACE")) ? 1 : 0;
      if (s_td && ea >= 0x0F000000u && ea < 0x0F001900u) {
        extern uint8_t* vm_base;
        static int _t=0; if (vm_base && PS3_LOG_FIRST(_t, 24)) {
            uint8_t* t = vm_base + 0x0F000000u;
            #define TW(o) (((uint32_t)t[o]<<24)|((uint32_t)t[o+1]<<16)|((uint32_t)t[o+2]<<8)|t[o+3])
            fprintf(stderr, "[tset] %s run=%08X rdy=%08X pnd=%08X ena=%08X sig=%08X wait=%08X | wid=%08X last=%02X\n",
                    cmd==0xD0?"GET":cmd==0xB4?"PUT":"?", TW(0x00), TW(0x10), TW(0x20), TW(0x30), TW(0x40), TW(0x50), TW(0x74), t[0x73]);
            #undef TW
        }
      } }

    /* Guard atomic line ops against an uncommitted/garbage EA (e.g. a SPURS
     * policy computing a lock-line address from an incomplete instance context).
     * Same rationale as the DMA EA guard: a bad guest atomic must not segfault
     * the host. GETLLAR returns a zeroed line (no reservation); PUTLLC fails. */
    if (!mfc_ea_range_committed(ea, MFC_ATOMIC_LINE)) {
        static int s_w = 0;
        if (PS3_LOG_FIRST(s_w, 16))
            fprintf(stderr, "[spu-atomic] cmd=0x%X ea=0x%08X pc=0x%05X img=%d uncommitted -- skipped\n",
                    cmd, ea, (uint32_t)ctx->pc & SPU_LS_MASK, ctx->image_id);
        if (cmd == MFC_GETLLAR_CMD) {
            memset(ls, 0, MFC_ATOMIC_LINE);
            ctx->resv_ea = ea; ctx->resv_valid = 0; ctx->atomic_stat = 4;
        } else {
            ctx->atomic_stat = 1;   /* PUTLLC failure (line "moved") */
        }
        if(observing)spu_atomic_observe_end(ctx->atomic_stat);
        return 1;
    }

    /* SPU_ATOM_EA=<hex>: log every lock-line atomic touching that EA`s 128B line.
     * SPU_ATOM_FULL=1 additionally dumps 32 bytes of the line before and after.
     *
     * Built into ONE buffer and written with a single fprintf: several SPU host
     * threads and the PPU all write stderr, so a dump split across many fprintf
     * calls comes out shredded and unreadable exactly when it matters. */
    { static int s_ae = -1; static uint32_t s_aea;
      if (s_ae < 0) { const char* e = getenv("SPU_ATOM_EA");
        s_aea = e ? (uint32_t)strtoul(e, 0, 16) & ~127u : 0; s_ae = s_aea ? 1 : 0;
        if (s_ae == 1) { extern uint32_t g_barrier_sync_watch;
            g_barrier_sync_watch = s_aea; } /* arm PUTLLC OK/FAIL verdict log */ }
      if (s_ae == 1 && ((uint32_t)ea & ~127u) == s_aea) {
          static int _n = 0, s_cap = -1;
          /* SPU_ATOM_EA_MAX=<n>: lines to print (default 48, 0 = unlimited). */
          if (s_cap < 0) { const char* m = getenv("SPU_ATOM_EA_MAX"); s_cap = m ? atoi(m) : 48; }
          if (!s_cap || PS3_LOG_FIRST(_n, s_cap)) {
              extern uint8_t* vm_base;
              const uint8_t* r = vm_base + ((uint32_t)ea & ~127u);
              static int s_af = -1;
              if (s_af < 0) { const char* f = getenv("SPU_ATOM_FULL"); s_af = f ? (atoi(f) > 1 ? 2 : 1) : 0; }
              char buf[1024]; int p = 0;
              /* lr (gpr[0]) as well as pc: these atomics sit in generic helpers,
               * so pc names the HELPER and only lr names the real caller. */
              p += snprintf(buf + p, sizeof buf - p,
                            "[atom-ea] cmd=0x%X img=%d pc=0x%05X lr=0x%05X ea=0x%08X",
                            cmd, ctx->image_id, (uint32_t)ctx->pc & SPU_LS_MASK,
                            ctx->gpr[0]._u32[0] & SPU_LS_MASK, (uint32_t)ea);
              int nb = s_af == 2 ? 128 : s_af ? 64 : 8;   /* 64 covers +0x30 pendingRecv; =2 the whole line */
              p += snprintf(buf + p, sizeof buf - p, " RAM=");
              for (int i = 0; i < nb && p < (int)sizeof buf - 4; i++)
                  p += snprintf(buf + p, sizeof buf - p, "%02X%s", r[i],
                                (i % 4 == 3) ? " " : "");
              if (cmd == MFC_PUTLLC_CMD) {
                  p += snprintf(buf + p, sizeof buf - p, " STORE=");
                  for (int i = 0; i < nb && p < (int)sizeof buf - 4; i++)
                      p += snprintf(buf + p, sizeof buf - p, "%02X%s", ls[i],
                                    (i % 4 == 3) ? " " : "");
              }
              fprintf(stderr, "%s\n", buf); fflush(stderr);
          }
      } }
    /* Bink sync-line atomic trace (armed by the PPU-side producer probe). */
    { extern uint32_t g_barrier_sync_watch;
      uint32_t b = g_barrier_sync_watch;
      if (b && ea >= (b & ~127u) && ea < ((b + 0xC0 + 127) & ~127u)) {
          static int _n = 0;
          if (PS3_LOG_FIRST(_n, 64))
              fprintf(stderr, "[sync-atomic] %s img=%d pc=0x%05X ea=0x%08X\n",
                      cmd == MFC_GETLLAR_CMD ? "GETLLAR" :
                      cmd == MFC_PUTLLC_CMD ? "PUTLLC" : "PUTLLUC",
                      ctx->image_id, (uint32_t)ctx->pc, ea);
      } }
    switch (cmd) {
    case MFC_GETLLAR_CMD:
        /* Lockstep tick: a guest GETLLAR..PUTLLC poll loop is intra-function
         * (all gotos), so it never crosses the SPU_DRAIN tick site -- without a
         * tick here a polling SPU would hold the run token forever while the
         * peer that must WRITE the line waits for it (canersaka ticks the
         * GETLLAR fast+slow paths for exactly this reason). */
        yz_lockstep_tick(ctx);
        /* PS3RECOMP_COH_VERSIONS: a lock-free snapshot under the line's count
         * (spu_coh_ops.h); no lock, no holder registration. */
        { const spu_coh_ops* cohv = g_spu_coh_ops;
          if (cohv) {
              cohv->getllar(ctx, ea, mem, ls);
              ctx->atomic_stat = 4;
              ctx->dbg_getllar++;
              spu_dma_publication_observe_atomic(ctx, lsa, ea, cmd, SPU_DMA_ATOMIC_GETLLAR_COMPLETE);
              if(observing)spu_atomic_observe_end(ctx->atomic_stat);
              return 1;
          } }
        /* Re-reserving a registered holder can skip the registration walk,
         * but its complete 128-byte read must still exclude a line writer.
         * Reservation invalidation after a mixed copy cannot undo data the
         * guest already observed. Rearm only after acquiring ownership too:
         * a writer finishing while we wait must not invalidate the new read. */
        spu_lockline_lock();
        const int llar_fast = spu_coh_reserve_fast(ctx, ea);
        if (!llar_fast) {
            /* Tell the PPU store paths this line is live, so a store into it goes
             * through the lock and raises SPU_EVENT_LR here instead of landing
             * unannounced. Nothing else about this transaction changes. */
            spu_coh_reserve(ctx, ea);
        }
        /* Count this reservation's line before reading it (live tracking). */
        spu_coh_live_track(ctx, ea);

        /* ONE read of guest memory, then the snapshot from that copy.
         *
         * This used to memcpy from `mem` twice -- once to the local store, once
         * to resv_line -- and a PPU store landing BETWEEN the two reads gave the
         * SPU a stale line and a fresh snapshot. That is a permanent deadlock,
         * and it is the one this port spent a session chasing: the SPU compares
         * its (stale) copy, finds produced == consumed, and sleeps on
         * MFC_LLR_LOST_EVENT; spu_resv_lost_poll then compares memory against a
         * snapshot that ALREADY has the new value, finds no difference, and
         * never raises the event. Measured at a freeze: mirror 0x9E, snapshot
         * 0x9F, memory 0x9F, and the SPU polling rchcnt 1.6 billion times.
         *
         * Hardware cannot produce that state: GETLLAR is a single atomic
         * 128-byte read, so the reserved data and the reservation come from the
         * same instant. Copying the snapshot from `ls` restores that property,
         * and a store that lands after the read now leaves BOTH stale -- which
         * is what makes the lost-reservation event fire. */
        memcpy(ls, mem, MFC_ATOMIC_LINE);              /* line -> local store */
        /* Snapshot from `ls`, NOT a second read of `mem`. Hardware GETLLAR is a
         * single atomic 128-byte read, so the reserved data and the reservation
         * come from the same instant. Reading guest memory twice lets a PPU store
         * land between them, leaving the SPU a STALE line and a FRESH snapshot --
         * and then both halves of the wait fail: the SPU compares its stale copy,
         * sees produced == consumed and sleeps on MFC_LLR_LOST_EVENT, while the
         * reservation poll compares memory against a snapshot that already holds
         * the new value, finds no difference, and never raises the event. Nobody
         * wakes anybody. Snapshotting from `ls` makes a later store leave BOTH
         * stale, which is exactly what makes the lost-reservation event fire. */
        memcpy(ctx->resv_line, ls, MFC_ATOMIC_LINE);   /* snapshot for compare */
        /* MFC_RdAtomicStat after a GETLLAR reads 4 (GETLLAR complete), not 0:
         * Havok's SPU allocator (GH3 collide task, LS 0xA66C) re-issues the
         * GETLLAR until that bit is set, and spun forever on 0. PUTLLUC is 2. */
        if (!llar_fast) { ctx->resv_ea = ea; ctx->resv_valid = 1; }
        ctx->atomic_stat = 4;
        ctx->dbg_getllar++;
        /* A GETLLAR re-issued millions of times on one line is an SPU spin-wait
         * that nobody is releasing (a ticket lock, a counter barrier). Say so
         * once per line with the line's head, so the stuck word is visible
         * without a per-function probe. */
        { static SPU_THREAD_LOCAL uint32_t t_ea; static SPU_THREAD_LOCAL unsigned long t_n;
          if (ea != t_ea) { t_ea = ea; t_n = 0; }
          else if (++t_n == 4000000) {
              const uint8_t* m = vm_base + ea;
              fprintf(stderr, "[spu-spin] img=%d pc=0x%05X lr=0x%05X GETLLAR ea=0x%08X x4M; line:"
                              " %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
                      ctx->image_id, (unsigned)(ctx->pc & SPU_LS_MASK), ctx->gpr[0]._u32[0] & SPU_LS_MASK, ea,
                      m[0],m[1],m[2],m[3], m[4],m[5],m[6],m[7], m[8],m[9],m[10],m[11], m[12],m[13],m[14],m[15]);
          } }
        spu_lockline_unlock();
        spu_dma_publication_observe_atomic(ctx, lsa, ea, cmd, SPU_DMA_ATOMIC_GETLLAR_COMPLETE);
        /* SPU_LLARWATCH=<hex EA>: every GETLLAR of that line, with the LSA it
         * used and the first word as it lands in BOTH places.
         *
         * The deadlock this settles: at a freeze the reservation snapshot holds
         * the fresh produced value (0xC9) while the SPU's local-store mirror
         * still holds the stale one (0xC8) -- and the compare reads the mirror.
         * Both memcpys above copy from the same `mem`, so that can only happen
         * if `lsa` was not where the SPU asked. Reading ctx->mfc_lsa from a
         * later poll cannot prove it (by then the SPU has issued other DMA and
         * overwritten the field, which is exactly the compare-two-moments
         * mistake that has cost this port ten retractions). So log it HERE, at
         * the GETLLAR, with the word that actually landed. */
        { static int s_lw2 = -2; static uint32_t s_lwea;
          if (s_lw2 == -2) { const char* e6 = getenv("SPU_LLARWATCH");
                             s_lw2 = e6 ? 1 : 0;
                             s_lwea = e6 ? (uint32_t)strtoul(e6, 0, 16) & ~127u : 0u; }
          if (s_lw2 && (ea & ~127u) == s_lwea) {
              static unsigned long ln;
              /* A histogram of the LSAs this line's GETLLARs use, not a
               * sample of them. resv_line has exactly one writer -- this
               * GETLLAR -- and it copies to &ls[mfc_lsa] from the same source,
               * so a snapshot that is fresh while LS 0x10800 is stale can only
               * mean some GETLLAR ran with a DIFFERENT mfc_lsa. Sampling every
               * 256th hit would miss exactly those. Count them all and print
               * every LSA seen. */
              { static uint32_t seen[8]; static unsigned long cnt[8]; static int ns;
                int f = -1;
                for (int z = 0; z < ns; z++) if (seen[z] == lsa) { f = z; break; }
                if (f < 0 && ns < 8) { f = ns; seen[ns] = lsa; cnt[ns] = 0; ns++; }
                if (f >= 0) cnt[f]++;
                if ((ln % 4096) == 0) {
                    fprintf(stderr, "[llar-lsa] %lu GETLLARs on 0x%08X;", ln, ea);
                    for (int z = 0; z < ns; z++)
                        fprintf(stderr, " lsa=0x%05X x%lu", seen[z], cnt[z]);
                    fprintf(stderr, "\n"); fflush(stderr);
                } }
              if (++ln <= 8 || (ln % 256) == 0) {
                  const uint8_t* q = (const uint8_t*)ls;
                  const uint32_t landed = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16)
                                        | ((uint32_t)q[2] << 8) | q[3];
                  const uint8_t* m8 = (const uint8_t*)mem;
                  const uint32_t frommem = ((uint32_t)m8[0] << 24) | ((uint32_t)m8[1] << 16)
                                         | ((uint32_t)m8[2] << 8) | m8[3];
                  const uint8_t* mir = ctx->ls + 0x10800u;
                  const uint32_t mirw = ((uint32_t)mir[0] << 24) | ((uint32_t)mir[1] << 16)
                                      | ((uint32_t)mir[2] << 8) | mir[3];
                  fprintf(stderr, "[llar] n=%lu spu%u pc=0x%05X lsa=0x%05X"
                                  " ea=0x%08X mem=0x%08X landed=0x%08X"
                                  " mirror[0x10800]=0x%08X r90=0x%08X\n",
                          ln, (unsigned)(ctx->spu_id & 7u),
                          (uint32_t)ctx->pc & SPU_LS_MASK, lsa, ea,
                          frommem, landed, mirw, ctx->gpr[90]._u32[0]);
                  fflush(stderr);
              }
          } }
        if(observing)spu_atomic_observe_end(ctx->atomic_stat);
        return 1;

    case MFC_PUTLLC_CMD:
        g_spu_putllc_count++;   /* run-scoped delta read by the PM flow trace */
        { extern uint32_t g_barrier_sync_watch;
          uint32_t b = g_barrier_sync_watch;
          if (b && (ea & ~127u) == (b & ~127u)) g_spu_putllc_sync_hit++; }
        /* PS3RECOMP_COH_VERSIONS: commit if the line's count and bytes are
         * unchanged; peers learn of the commit when they next look. */
        { const spu_coh_ops* cohv = g_spu_coh_ops;
          if (cohv) {
              ctx->atomic_stat = cohv->putllc(ctx, ea, mem, ls) ? 0u : 1u;
              spu_dma_publication_observe_atomic(ctx, lsa, ea, cmd,
                  ctx->atomic_stat ? SPU_DMA_ATOMIC_PUTLLC_FAILURE : SPU_DMA_ATOMIC_PUTLLC_SUCCESS);
              if (ctx->atomic_stat == 0) {
                  spu_taskset_line_committed(ea & ~127u);
                  if (s_line_watch) spu_line_watch_commit(ctx, (uint32_t)ea);
                  if (g_spu_line_commit_hook) {
                      t_commit_ctx = ctx; g_spu_line_commit_hook(ea & ~127u); t_commit_ctx = NULL;
                  }
              }
              if(observing)spu_atomic_observe_end(ctx->atomic_stat);
              return 1;
          } }
        /* A PUTLLC that must fail needs no lock: the reservation is already
         * gone, or the line no longer matches the snapshot -- and every write
         * after the snapshot ends the reservation (spu_coh_reserve_fast), so a
         * mismatch seen here means the locked compare would fail too. Contended
         * job claims fail often. Diagnostics that report failures keep the
         * locked path. */
        { static int s_fail_diag = -1;
          if (s_fail_diag < 0) s_fail_diag = getenv("SPU_PUTLLC_WHY") || getenv("SPU_ATOM_EA");
          extern uint32_t g_barrier_sync_watch;
          if (!s_fail_diag && !g_barrier_sync_watch &&
              (!__atomic_load_n(&ctx->resv_valid, __ATOMIC_ACQUIRE) || ctx->resv_ea != ea ||
               memcmp(mem, ctx->resv_line, MFC_ATOMIC_LINE) != 0)) {
              ctx->atomic_stat = 1;                  /* PUTLLC_FAILURE -> retry */
              __atomic_store_n(&ctx->resv_valid, 0, __ATOMIC_RELAXED);
              spu_coh_live_untrack(ctx);
              spu_dma_publication_observe_atomic(ctx, lsa, ea, cmd, SPU_DMA_ATOMIC_PUTLLC_FAILURE);
              if(observing)spu_atomic_observe_end(ctx->atomic_stat);
        return 1;
          } }
        spu_lockline_lock();
        if (ctx->resv_valid && ctx->resv_ea == ea &&
            memcmp(mem, ctx->resv_line, MFC_ATOMIC_LINE) == 0) {
            { extern void spu_lockguard_check(spu_context*, uint32_t, const uint8_t*, uint32_t, const char*);
              spu_lockguard_check(ctx, ea, ls, MFC_ATOMIC_LINE, "PUTLLC"); }
            if(ps3_critical_write_watched(ea,128))ps3_critical_write_begin(&critical_write,(uint64_t)(uintptr_t)ctx,ea,128,mem,ls,9,cmd|((uint32_t)ctx->image_id<<16),ctx->pc,ctx->gpr[0]._u32[0],critical_generation,1);
            spu_line_store_piece(mem, ls, MFC_ATOMIC_LINE);   /* commit local store, first word last */
            if(critical_write.capture)ps3_critical_write_end(&critical_write,mem);
            /* A committing PUTLLC is a line write like any other, so every
             * PEER reservation on it is lost and its SPU takes SPU_EVENT_LR.
             * Silent, this is the same lost update the PPU half was added to
             * close, with an SPU on the writing side: a peer is never told to
             * re-read, so it goes on polling a line it believes it still owns,
             * and a peer parked on RdEventStat sleeps through the commit it
             * was waiting for.
             *
             * Our own reservation is dropped FIRST so the notify does not
             * raise a self-LR: hardware CONSUMES the reservation on a
             * successful PUTLLC, it does not report it lost. Already under the
             * lock-line lock, which is what spu_coh_notify_write expects. */
            ctx->resv_valid = 0;
            { static int s_w = -1;
              if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
              if (s_w) { static unsigned long long n;
                  if ((++n % 100000) == 1)
                      /* ...and the first four words of the line being written.
                       * A succeeding PUTLLC that repeats millions of times is a
                       * livelock, and the only useful question is what the SPU
                       * keeps seeing there -- the count alone cannot answer it. */
                      { uint32_t w[8] = {0,0,0,0,0,0,0,0};
                        for (int _i = 0; _i < 8; _i++) {
                            uint32_t t = 0;
                            memcpy(&t, (const unsigned char*)ctx->ls + ((lsa + _i*4) & SPU_LS_MASK), 4);
                            w[_i] = __builtin_bswap32(t);
                        }
                        fprintf(stderr, "[putllc-ok] %llu: img=%d ctx=%p ea=0x%08X"
                                        " line=%08X %08X %08X %08X %08X %08X %08X %08X\n",
                                n, ctx->image_id, (void*)ctx, ea,
                                w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]); } } }
            spu_coh_notify_write(ea);
            ctx->atomic_stat = 0;                      /* PUTLLC_SUCCESS */
        } else {
            ctx->atomic_stat = 1;                      /* PUTLLC_FAILURE -> retry */
            /* SPU_PUTLLC_WHY=1: which of the three conditions failed.
             * A PUTLLC retry loop that never succeeds is a livelock, and
             * "failed" alone cannot distinguish a lost reservation from a line
             * another agent is rewriting -- opposite causes, opposite fixes. */
            { static int s_w = -1;
              if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
              if (s_w) {
                  static unsigned long long n_noresv, n_ea, n_line;
                  if (!ctx->resv_valid)            n_noresv++;
                  else if (ctx->resv_ea != ea)     n_ea++;
                  else                             n_line++;
                  static unsigned long long total;
                  if ((++total % 500000) == 0) {
                      fprintf(stderr, "[putllc-why] %llu fails: no-reservation=%llu"
                                      " ea-mismatch=%llu line-changed=%llu"
                                      " (last ea=0x%08X img=%d resv_ea=0x%08X"
                                      " getllar=%llu)\n",
                              total, n_noresv, n_ea, n_line, ea, ctx->image_id,
                              ctx->resv_ea, (unsigned long long)ctx->dbg_getllar);
                      fflush(stderr);
                  }
              } }
        }
        { extern uint32_t g_barrier_sync_watch;
          uint32_t b = g_barrier_sync_watch;
          if (b && ea >= (b & ~127u) && ea < ((b + 0xC0 + 127) & ~127u)) {
              static int _n = 0;
              if (PS3_LOG_FIRST(_n, 96) && ctx->atomic_stat == 0) {
                  uint32_t sn = ((uint32_t)ctx->ls[0x1C8]<<24)|((uint32_t)ctx->ls[0x1C9]<<16)|
                                ((uint32_t)ctx->ls[0x1CA]<<8)|ctx->ls[0x1CB];
                  extern uint8_t* vm_base;
                  const uint8_t* r = vm_base + b + 0x70;   /* row 3 (sync+0x40+16*3) */
                  fprintf(stderr, "[sync-atomic] PUTLLC-OK spuNum=%u ea=+0x%X lanes@row3={%u %u %u %u %u %u %u}\n",
                          sn, ea - b,
                          (r[2]<<8)|r[3],(r[4]<<8)|r[5],(r[6]<<8)|r[7],(r[8]<<8)|r[9],
                          (r[10]<<8)|r[11],(r[12]<<8)|r[13],(r[14]<<8)|r[15]);
              }
          } }
        /* SPU_ATOM_EA: the [atom-ea] line above prints every ATTEMPT, before
         * the compare. Say which of them committed, or a retried failure reads
         * as a lost update. */
        { static int s_v = -1; static uint32_t s_vl;
          if (s_v < 0) { const char* e = getenv("SPU_ATOM_EA");
                         s_vl = e ? (uint32_t)strtoul(e, 0, 16) & ~127u : 0; s_v = s_vl ? 1 : 0; }
          if (s_v && (ea & ~127u) == s_vl)
              fprintf(stderr, "[atom-ea] PUTLLC %s lr=0x%05X ea=0x%08X\n",
                      ctx->atomic_stat ? "FAIL" : "OK",
                      ctx->gpr[0]._u32[0] & SPU_LS_MASK, ea); }
        ctx->resv_valid = 0;                           /* reservation consumed */
        spu_coh_live_untrack(ctx);
        spu_lockline_unlock();
        spu_dma_publication_observe_atomic(ctx, lsa, ea, cmd,
            ctx->atomic_stat ? SPU_DMA_ATOMIC_PUTLLC_FAILURE : SPU_DMA_ATOMIC_PUTLLC_SUCCESS);
        if (ctx->atomic_stat == 0) {
            spu_taskset_line_committed(ea & ~127u);
            if (s_line_watch) spu_line_watch_commit(ctx, (uint32_t)ea);
            if (g_spu_line_commit_hook) {
                t_commit_ctx = ctx; g_spu_line_commit_hook(ea & ~127u); t_commit_ctx = NULL;
            }
        }
        if(observing)spu_atomic_observe_end(ctx->atomic_stat);
        return 1;

    case MFC_PUTLLUC_CMD:
    case MFC_PUTQLLUC_CMD:
        { const spu_coh_ops* cohv = g_spu_coh_ops;
          if (cohv) {
              cohv->putlluc(ctx, ea, mem, ls);
              ctx->atomic_stat = 2;   /* PUTLLUC complete */
              spu_taskset_line_committed(ea & ~127u);
              if (s_line_watch) spu_line_watch_commit(ctx, (uint32_t)ea);
              if (g_spu_line_commit_hook) {
                  t_commit_ctx = ctx; g_spu_line_commit_hook(ea & ~127u); t_commit_ctx = NULL;
              }
              if(observing)spu_atomic_observe_end(ctx->atomic_stat);
              return 1;
          } }
        spu_lockline_lock();
        { extern void spu_lockguard_check(spu_context*, uint32_t, const uint8_t*, uint32_t, const char*);
          spu_lockguard_check(ctx, ea, ls, MFC_ATOMIC_LINE, "PUTLLUC"); }
        if(ps3_critical_write_watched(ea,128))ps3_critical_write_begin(&critical_write,(uint64_t)(uintptr_t)ctx,ea,128,mem,ls,9,cmd|((uint32_t)ctx->image_id<<16),ctx->pc,ctx->gpr[0]._u32[0],critical_generation,1);
        spu_line_store_piece(mem, ls, MFC_ATOMIC_LINE);   /* unconditional store, first word last */
        if(critical_write.capture)ps3_critical_write_end(&critical_write,mem);
        /* Unconditional, so it invalidates EVERY reservation on the line --
         * this SPU's included, which is why the notify runs before the
         * bookkeeping below rather than after it. A peer left holding a
         * reservation here would commit a PUTLLC against a snapshot this store
         * has already overwritten. */
        spu_coh_notify_write(ea);
        ctx->resv_valid = 0; ctx->atomic_stat = 2;   /* PUTLLUC complete */
        spu_coh_live_untrack(ctx);
        spu_lockline_unlock();
        spu_taskset_line_committed(ea & ~127u);
        if (s_line_watch) spu_line_watch_commit(ctx, (uint32_t)ea);
        if (g_spu_line_commit_hook) {
            t_commit_ctx = ctx; g_spu_line_commit_hook(ea & ~127u); t_commit_ctx = NULL;
        }
        if(observing)spu_atomic_observe_end(ctx->atomic_stat);
        return 1;

    default:
        return 0;
    }
}

/* Enabled-only stack record, so the default path gains no record-sized frame.
 * No ring slot is locked while the original atomic operation runs. */
static SPU_DMA_NOINLINE int spu_mfc_atomic_recorded(spu_context* ctx,uint32_t cmd)
{
    ps3_spu_atomic_record_entry entry;
    int saved_errno=errno;
    const int recording=spu_ar_begin(ctx,cmd,&entry);
    errno=saved_errno;
    const int handled=spu_mfc_atomic(ctx,cmd);
    saved_errno=errno;
    if(recording&&handled) {
        if(cmd==MFC_GETLLAR_CMD)
            entry.word_value=spu_ar_read_be32(ctx->ls+entry.lsa+(entry.word_ea&127u));
        entry.atomic_status=ctx->atomic_stat;entry.end_qpc_ns=spu_host_ns();
        const uint64_t ticket=atomic_fetch_add_explicit(&s_spu_ar_next,1,memory_order_relaxed)+1;
        if(ticket)spu_ar_publish_ticket(&entry,ticket);
        else atomic_fetch_add_explicit(&s_spu_ar_dropped,1,memory_order_relaxed);
    }
    errno=saved_errno;return handled;
}

static int channel_is_mfc(uint32_t ch)
{
    switch (ch) {
    case MFC_WrMSSyncReq: case MFC_RdTagMask:  case MFC_LSA:
    case MFC_EAH:         case MFC_EAL:         case MFC_Size:
    case MFC_TagID:       case MFC_Cmd:         case MFC_WrTagMask:
    case MFC_WrTagUpdate: case MFC_RdTagStat:   case MFC_RdListStallStat:
    case MFC_WrListStallAck: case MFC_RdAtomicStat:
        return 1;
    default:
        return 0;
    }
}

/* ===========================================================================
 * Channel write
 * ===========================================================================*/
static SPU_DMA_NOINLINE void spu_wrch_full(spu_context* ctx, uint32_t channel, u128 value);
/* Three writes in four only latch an MFC parameter. The compact form answers
 * them here, ahead of the full entry's frame; the full form keeps its own
 * latch cases behind the channel histogram so SPU_CHHIST still counts them. */
void spu_wrch(spu_context* ctx, uint32_t channel, u128 value)
{
    /* One load and one predicted branch when the compact form is off: the
     * switch is resolved by spu_context_init, and an unresolved -1 can only
     * mean the full form here. */
    if (g_spu_dispatch_gates.fast_path > 0 && spu_mfc_latch_write(ctx, channel, value))
        return;
    spu_wrch_full(ctx, channel, value);
}
static SPU_DMA_NOINLINE void spu_wrch_full(spu_context* ctx, uint32_t channel, u128 value)
{
    /* SPU_CHHIST=1: which channels a job actually touches, and how often. A
     * worker that never issues an MFC command is either not being handed its
     * work descriptor or is waiting on a channel we never satisfy; the channel
     * mix distinguishes those. */
    { static int s_c = -1; if (s_c < 0) { const char* e = getenv("SPU_CHHIST"); s_c = e ? (atoi(e) > 0 ? atoi(e) : 2000) : 0; }
      if (s_c) { static unsigned long long w[128]; static unsigned long long n;
          w[channel & 127]++;
          if ((++n % (unsigned long long)s_c) == 0) { fprintf(stderr, "[chw] %llu writes:%c", n, 10);
              for (int i = 0; i < 128; i++) if (w[i])
                  fprintf(stderr, "   wrch ch%-3d %llu%c", i, w[i], 10); } } }
    uint32_t v = value._u32[0];  /* channel writes use the preferred slot */

    /* The MFC parameter channels and the tag mask only latch a value in the
     * context (spu_channel_inline.h, as mfc_channel_write does); nothing reads
     * the engine for them. A DMA writes five or six of these per command, so
     * they skip the engine lookup and the command path. */
    if (spu_mfc_latch_write(ctx, channel, value))
        return;

    if (channel_is_mfc(channel)) {
        /* Atomic line ops (GETLLAR/PUTLLC/...) need real reservation semantics,
         * not the plain GET/PUT the DMA engine would do. */
        if (channel == MFC_Cmd) {
            const int jobio = ps3_jobio_is(ctx) && (v == MFC_GETLLAR_CMD || v == MFC_PUTLLC_CMD || v == MFC_PUTLLUC_CMD || v == MFC_PUTQLLUC_CMD);
            /* Opt-in policy-run recorder (spurs_pm_observer.h); NULL otherwise. */
            const struct spurs_pm_observer* const pm_observer = spu_pm_extras_on() &&
                (v == MFC_GETLLAR_CMD || v == MFC_PUTLLC_CMD || v == MFC_PUTLLUC_CMD || v == MFC_PUTQLLUC_CMD)
                ? ctx->pm_observer : NULL;
            const uint32_t jobio_ea = ctx->mfc_eal & ~(uint32_t)(MFC_ATOMIC_LINE - 1), jobio_lsa = ctx->mfc_lsa & SPU_LS_MASK;
            /* A conditional store is recorded with its source line before the
             * operation, and with the outcome afterwards. */
            uint8_t jobio_line[MFC_ATOMIC_LINE];
            if ((jobio || pm_observer) && v != MFC_GETLLAR_CMD) memcpy(jobio_line, &ctx->ls[jobio_lsa], MFC_ATOMIC_LINE);
            if (atomic_load_explicit(&s_spu_ar_state,memory_order_acquire)==2
                    ? spu_mfc_atomic_recorded(ctx,v) : spu_mfc_atomic(ctx,v)) {
                if (jobio) {
                    if (v == MFC_GETLLAR_CMD)
                        ps3_jobio_event(ctx, PS3_JOBIO_GETLLAR, v, jobio_lsa, jobio_ea, MFC_ATOMIC_LINE, &ctx->ls[jobio_lsa], 0);
                    else
                        ps3_jobio_event(ctx, v == MFC_PUTLLC_CMD ? PS3_JOBIO_PUTLLC : PS3_JOBIO_PUTLLUC, v, jobio_lsa, jobio_ea, MFC_ATOMIC_LINE, jobio_line, (uint32_t)ctx->atomic_stat);
                }
                if (pm_observer)
                    pm_observer->atomic(ctx, v, jobio_lsa, jobio_ea,
                                        v == MFC_GETLLAR_CMD ? &ctx->ls[jobio_lsa] : jobio_line,
                                        (uint32_t)ctx->atomic_stat);
                return;
            }
        }
        mfc_channel_write(mfc_for(ctx), ctx, channel, v);
        /* MFC tag-status-update EVENT producer (channel-stall milestone). Our
         * DMA completes synchronously, so the instant the program arms tag
         * notification (MFC_WrTagUpdate with a non-zero mode = any/all), the
         * tags in MFC_WrTagMask are already complete -- pend the tag event
         * (bit 0, MFC_TAG_STATUS_UPDATE_EVENT) when the SPU has it enabled, and
         * wake any host thread blocked in rdch SPU_RdEventStat. This is the
         * long-missing producer for event_status (previously only ever cleared
         * via WrEventAck -> RdEventStat waits could never complete). */
        if (channel == MFC_WrTagUpdate && v != 0 && (ctx->event_mask & 0x1u)) {
            __atomic_fetch_or(&ctx->event_status, 0x1u, __ATOMIC_SEQ_CST);
            spu_ch_wake(ctx);
        }
        return;
    }

    switch (channel) {
    case SPU_WrOutMbox:
        /* A raw SPU's outbound mailbox is one entry deep and wrch stalls while
         * it is full. Buffering instead let two replies queue up, and a PPU
         * that tests bit 0 of the count -- Tornado Outbreak's boot handshake,
         * func_000D5A10 -- read count 2 as empty and spun forever (an
         * intermittent boot hang). Raw SPUs only: their reader is the PPU
         * polling the MMIO window, whereas SPURS-thread mailboxes are drained
         * by paths that do not wake a stalled writer. A raw SPU's local store
         * is the guest window, not its own buffer. */
        if (ctx->ls != ctx->ls_store)
            while (ctx->ch_out_mbox.count >= SPU_MBOX_DEPTH && ctx->status != SPU_STATUS_STOPPED)
                Sleep(0);
        spu_channel_write(&ctx->ch_out_mbox, v);
        /* SPU_DBG_MBOX=1: depth after the write. The image-1 SPUs publish their
         * LS work buffer here (LS 0x11D4) and then poll it, and the guest sets
         * class-2 mask 0x3 -- which excludes the plain-mailbox bit 0x10 -- so
         * this write raises no interrupt and the PPU must POLL to see it. If the
         * depth climbs and stays, nobody is polling and the message is stranded.
         * That is the difference between "the PPU is slow" and "the PPU never
         * looks", which no other probe here distinguishes. */
        { static int _d = -1; if (_d < 0) _d = getenv("SPU_DBG_MBOX") ? 1 : 0;
          if (_d) { static unsigned long _n = 0; if (++_n <= 24)
            fprintf(stderr, "[spu-outmbox] spu=%X wrote 0x%08X depth=%u\n",
                    ctx->spu_id, v, (unsigned)ctx->ch_out_mbox.count); } }
        { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_MBOXTRACE") ? 1 : 0;
          if (s_t) fprintf(stderr, "[spu-mbox] OUT  grp=0x%X spu=0x%X val=0x%08X\n",
                           ctx->spu_group_id, ctx->spu_id, v); }
        /* Plain mailbox data is consumed by the following interrupt request. */
        break;
    case SPU_WrOutIntrMbox:
        { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_MBOXTRACE") ? 1 : 0;
          if (s_t) fprintf(stderr, "[spu-mbox] INTR grp=0x%X spu=0x%X val=0x%08X\n",
                           ctx->spu_group_id, ctx->spu_id, v); }
        if (g_spu_user_event_hook && g_spu_user_event_hook(ctx, v)) break;
        spu_channel_write(&ctx->ch_out_intr_mbox, v);
        if (g_spu_out_mbox_hook) g_spu_out_mbox_hook(ctx->spu_group_id, ctx->spu_id, 1, v);
        break;
    case SPU_WrDec:          ctx->decrementer = v;
                             ctx->dec_base_ns = spu_host_ns();              break;
    case SPU_WrEventMask:    ctx->event_mask = v;                           break; /* WrEventMask */
    case SPU_WrEventAck:
        /* Atomic, as is every producer's OR: the PPU coherent store, a peer
         * SPU's PUTLLC, PUTLLUC or plain PUT, a DMA stall or tag update. A bare
         * read-modify-write here can read event_status, have a concurrent
         * |= SPU_EVENT_LR land in between, and write the stale value back. The
         * edge is then gone, and an SPU that has just acknowledged the events it
         * read goes back to sleep believing it still holds a reservation it has
         * already lost, which is the parked SPURS kernel this whole mechanism
         * exists to wake. */
        __atomic_fetch_and(&ctx->event_status, ~v, __ATOMIC_SEQ_CST);
        break;
    case SPU_WrSRR0:         ctx->srr0 = v;                                 break;
    default:
        /* Unknown / unhandled channel write -- ignore (matches a no-op SPU). */
        break;
    }
}

/* ===========================================================================
 * Channel-stall contract (faithful-adopt, from canersaka's fork).
 *
 * A blocking spu_rdch on an empty read channel parks the SPU host thread on a
 * per-SPU CV until a producer (mailbox/signal write, event raise) calls
 * spu_ch_wake -- never fabricating a value. Under SPU_LOCKSTEP the wait
 * releases the run token first (block_begin) so a peer SPU that must post the
 * awaited data is never blocked on this ctx. A 10 ms re-poll is the missed-wake
 * safety net. Opt-in (env SPU_CH_BLOCK=1), default OFF while the producers
 * (mailbox/signal writes, MFC tag-status event raise) are being wired -- until
 * then blocking a read whose producer is missing would hang, so default stays
 * legacy non-blocking with zero regression, exactly like the lockstep gate.
 * ===========================================================================*/
/* Set by runtime/spu/spu_raw.c once a raw SPU exists. A raw SPU runs on its own
 * host thread against a PPU that pokes its mailboxes by MMIO, so an empty
 * RdInMbox must PARK, not fabricate a zero -- there is no scheduler above it to
 * retry. Off unless a raw SPU is actually created, so no other port changes. */
int g_spu_force_ch_block = 0;

static int yz_ch_block(void)
{
    static int v = -1;
    if (v < 0) v = getenv("SPU_CH_BLOCK") ? 1 : 0;
    return v || g_spu_force_ch_block;
}

/* Would rdch complete right now? Plain reads + the 10 ms re-poll cover cross-
 * thread visibility (x86 TSO + the wait syscall's barrier); the s43 atomics are
 * a later refinement. */
/* MFC_LLR_LOST_EVENT (0x400) -- the only producer for it.
 *
 * The SPU "wait until another processor touches this variable" idiom is: GETLLAR
 * the 128-byte line, set the event mask to Lr, then block in
 * `rdch SPU_RdEventStat` until the reservation is lost. Nothing ever raised that
 * bit, so an SPU using it waited forever -- ps1_netemu's GPU core (SPU 4) parks
 * at pc=0x0A5E8 with evmask=0x400 exactly here while the PPU spins waiting on the
 * SPU. Deadlock, and the reason the PS1 core never starts.
 *
 * Losing a reservation means the reserved line changed, and GETLLAR already
 * snapshots it, so compare against that snapshot rather than hooking every store.
 * ponytail: polled, not store-hooked -- one 128-byte memcmp per 10 ms poll on an
 * already-blocked SPU, and nothing at all on the PPU store path. The ceiling is
 * one poll of wake latency, and an A-B-A write that restores the same bytes
 * between polls is missed; hook the writers if either ever matters.
 */
static void spu_resv_lost_poll(spu_context* ctx)
{
    /* PS3RECOMP_COH_VERSIONS: the line's count says whether a write ended the
     * reservation. The byte compare below stays as the backstop for writers
     * outside the protocol, as it is for the default scheme. */
    { const spu_coh_ops* cohv = g_spu_coh_ops;
      if (cohv && cohv->settle(ctx)) return; }
    if (!(ctx->event_mask & 0x400u) || !ctx->resv_valid) return;
    if (!vm_base || ctx->resv_ea == 0) return;
    if (memcmp(vm_base + ctx->resv_ea, ctx->resv_line, 128) != 0) {
        __atomic_store_n(&ctx->resv_valid, 0, __ATOMIC_RELAXED);
        __atomic_fetch_or(&ctx->event_status, 0x400u, __ATOMIC_SEQ_CST);
    }
}

static int spu_ch_ready(spu_context* ctx, uint32_t channel)
{
    if (channel == SPU_RdEventStat) spu_resv_lost_poll(ctx);
    switch (channel) {
    case SPU_RdInMbox:      return ctx->rcv_evt_n != 0 || ctx->ch_in_mbox.count != 0;
    case SPU_RdSigNotify1:  return ctx->ch_sig_notify[0].count != 0;
    case SPU_RdSigNotify2:  return ctx->ch_sig_notify[1].count != 0;
    case SPU_RdEventStat:   return (ctx->event_status & ctx->event_mask) != 0;
    default:                return 1;   /* non-blocking channels: always ready */
    }
}

/* Signal the per-SPU wait CV so a blocked spu_rdch re-checks its predicate.
 * MUST be called by every producer AFTER it makes a read predicate true. */
void spu_ch_wake(spu_context* ctx)
{
    if (!ctx) return;
    WakeAllConditionVariable((CONDITION_VARIABLE*)&ctx->ch_wait_cv);
}

/* PS3RECOMP_COH_VERSIONS: a write to the line a parked SPU has reserved. The
 * waiter checks its predicate and sleeps under ch_wait_lock, so taking it here
 * means the broadcast cannot fall between that check and the sleep. */
static void spu_ch_wake_line_written(void* p)
{
    spu_context* ctx = (spu_context*)p;
    AcquireSRWLockExclusive((SRWLOCK*)&ctx->ch_wait_lock);
    ReleaseSRWLockExclusive((SRWLOCK*)&ctx->ch_wait_lock);
    WakeAllConditionVariable((CONDITION_VARIABLE*)&ctx->ch_wait_cv);
}

/* PS3_FTRACE: when this SPU thread last left a blocking wait. The time between
 * two waits is a busy span, tagged with the lifted image and the SPURS workload
 * id the kernel keeps at LS 0x1DC (SpursKernelContext.wklCurrentId) when it
 * goes idle. Waits shorter than PS3_FTRACE_MIN_US do not split a busy span. */
static __thread uint64_t t_ft_busy0;

/* The SPU number this host thread's spans carry. A SPURS policy-module
 * context is initialised with spu_id 0 on every SPU (spurs_policy.c), so
 * without this every policy-module thread's busy, wait and job spans read as
 * spu 0. The SPURS worker names its SPU once at start; -1 keeps spu_id. */
static SPU_TLS int t_ft_spu = -1;
void spu_ft_set_spu(int spu) { t_ft_spu = spu; }
int spu_ft_spu(void) { return t_ft_spu; }
static inline uint32_t spu_ft_who(const spu_context* ctx)
{
    return t_ft_spu >= 0 ? (uint32_t)t_ft_spu : ctx->spu_id;
}

static void spu_ft_wait_span(spu_context* ctx, uint32_t channel, uint64_t t0)
{
    const uint64_t t1 = ps3_ft_now();
    if (t1 - t0 < ps3_ft_min_ns()) return;
    if (t_ft_busy0 && t0 > t_ft_busy0) {
        const uint8_t* w = ctx->ls + 0x1DC;
        ps3_ft_span(PS3_FT_SPU_BUSY, spu_ft_who(ctx), (uint32_t)ctx->image_id,
                    ((uint32_t)w[0] << 24) | ((uint32_t)w[1] << 16) | ((uint32_t)w[2] << 8) | w[3],
                    t_ft_busy0, t0);
    }
    ps3_ft_span(PS3_FT_SPU_WAIT, spu_ft_who(ctx), channel, ctx->pc & SPU_LS_MASK, t0, t1);
    t_ft_busy0 = t1;
}

/* Block the calling SPU host thread until `channel` is readable. */
static void spu_ch_wait(spu_context* ctx, uint32_t channel, const char* op)
{
    int service_wait = channel == SPU_RdInMbox && spurs_policy_service_reply_pending(ctx);
    if ((!yz_ch_block() && !service_wait) || spu_ch_ready(ctx, channel)) return;
    const uint64_t ft_t0 = PS3_FT_ON() ? ps3_ft_now() : 0;

    { static unsigned long bn = 0; unsigned long n = ++bn;
      if (n <= 50 || (n % 512) == 0)
        fprintf(stderr, "[ch-block] spu=%X pc=0x%05X op=%s ch=%u evstat=0x%X evmask=0x%X\n",
                ctx->spu_id, ctx->pc & SPU_LS_MASK, op, channel,
                ctx->event_status, ctx->event_mask); }

    InterlockedExchange((LONG*)&ctx->status, SPU_STATUS_WAITING_CHANNEL);
    yz_lockstep_block_begin(ctx);          /* release the run token before the OS wait */
    /* PS3RECOMP_COH_VERSIONS: writers of the reserved line wake this thread. */
    void* cohv_waiter[SPU_COH_WAITER_BYTES / sizeof(void*)];
    const spu_coh_ops* cohv = channel == SPU_RdEventStat ? g_spu_coh_ops : NULL;
    if (cohv) cohv->wait_begin(ctx, cohv_waiter, spu_ch_wake_line_written);
    {
        unsigned long long start = GetTickCount64(), next_hb = 2000;
        while (!spu_ch_ready(ctx, channel)) {
            AcquireSRWLockExclusive((SRWLOCK*)&ctx->ch_wait_lock);
            if (!spu_ch_ready(ctx, channel))
                SleepConditionVariableSRW((CONDITION_VARIABLE*)&ctx->ch_wait_cv,
                                          (SRWLOCK*)&ctx->ch_wait_lock, 10, 0);
            ReleaseSRWLockExclusive((SRWLOCK*)&ctx->ch_wait_lock);
            unsigned long long waited = GetTickCount64() - start;
            if (waited >= next_hb) {
                fprintf(stderr, "[ch-wait] spu=%X pc=0x%05X ch=%u waited=%llums evstat=0x%X evmask=0x%X resv[valid=%d ea=0x%08X]\n",
                        ctx->spu_id, ctx->pc & SPU_LS_MASK, channel, waited,
                        ctx->event_status, ctx->event_mask,
                        ctx->resv_valid, ctx->resv_ea);
                fflush(stderr);
                next_hb = ((waited / 2000) + 1) * 2000;
            }
        }
    }
    if (cohv) cohv->wait_end(cohv_waiter);
    yz_lockstep_block_end(ctx);            /* rejoin the rotation, reacquire the token */
    if (ft_t0) spu_ft_wait_span(ctx, channel, ft_t0);
    InterlockedExchange((LONG*)&ctx->status, SPU_STATUS_RUNNING);
}

/* ===========================================================================
 * Channel read (returns value in the preferred word slot)
 * ===========================================================================*/
static SPU_DMA_NOINLINE u128 spu_rdch_full(spu_context* ctx, uint32_t channel);
/* The MFC status reads and the machine-status read are latched context state
 * and never block; the compact form returns them ahead of the full entry. */
u128 spu_rdch(spu_context* ctx, uint32_t channel)
{
    if (g_spu_dispatch_gates.fast_path > 0) {
        if (channel_is_mfc(channel))
            return spu_make_preferred_u32(mfc_channel_read(NULL, ctx, channel));
        if (channel == SPU_RdMachStat)
            return spu_make_preferred_u32(ctx->int_enable & 1u);
    }
    return spu_rdch_full(ctx, channel);
}
static SPU_DMA_NOINLINE u128 spu_rdch_full(spu_context* ctx, uint32_t channel)
{
    { static int s_c = -1; if (s_c < 0) { const char* e = getenv("SPU_CHHIST"); s_c = e ? (atoi(e) > 0 ? atoi(e) : 2000) : 0; }
      if (s_c) { static unsigned long long r[128]; static unsigned long long n;
          r[channel & 127]++;
          if ((++n % (unsigned long long)s_c) == 0) { fprintf(stderr, "[chr] %llu reads:%c", n, 10);
              for (int i = 0; i < 128; i++) if (r[i])
                  fprintf(stderr, "   rdch ch%-3d %llu%c", i, r[i], 10); } } }
    /* Block (never fabricate) on an empty producer-fed read channel (opt-in
     * SPU_CH_BLOCK). RdEventStat now has a producer (the MFC tag-status event
     * raise above), but only block it when the SPU has actually enabled events
     * (event_mask != 0) -- a masked-off read must return 0 immediately, not
     * park forever. RdInMbox/RdSigNotify park on their PPU producers. */
    if (channel == SPU_RdInMbox || channel == SPU_RdSigNotify1 || channel == SPU_RdSigNotify2)
        spu_ch_wait(ctx, channel, "rdch");
    else if (channel == SPU_RdEventStat && ctx->event_mask != 0)
        spu_ch_wait(ctx, channel, "rdch");

    uint32_t v = 0;

    { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_POLLTRACE") ? 1 : 0;
      if (s_t) { static uint64_t s_c[10] = {0}; static uint64_t s_tot = 0;
        int b = (channel==SPU_RdInMbox)?0:(channel==SPU_RdSigNotify1)?1:(channel==SPU_RdSigNotify2)?2:
                (channel==SPU_RdDec)?3:(channel==SPU_RdEventStat)?4:(channel==SPU_RdEventMask)?5:
                (channel==MFC_RdTagStat)?6:(channel==MFC_RdAtomicStat)?7:(channel==SPU_RdMachStat)?8:9;
        s_c[b]++;
        if ((++s_tot % 2000000) == 0)
          fprintf(stderr, "[rdch] InMbox=%llu Sig1=%llu Sig2=%llu Dec=%llu EvStat=%llu EvMask=%llu TagStat=%llu AtomStat=%llu MachStat=%llu other=%llu\n",
            (unsigned long long)s_c[0],(unsigned long long)s_c[1],(unsigned long long)s_c[2],(unsigned long long)s_c[3],
            (unsigned long long)s_c[4],(unsigned long long)s_c[5],(unsigned long long)s_c[6],(unsigned long long)s_c[7],
            (unsigned long long)s_c[8],(unsigned long long)s_c[9]); } }

    if (channel_is_mfc(channel)) {
        /* Every MFC read channel is state latched in the context (tag status,
         * tag mask, stall status, atomic status): mfc_channel_read never uses
         * the engine, so a tag or atomic-status poll does not look it up. */
        v = mfc_channel_read(NULL, ctx, channel);
        return spu_make_preferred_u32(v);
    }

    switch (channel) {
    case SPU_RdInMbox:
        if (ctx->rcv_evt_n > 0) { v = ctx->rcv_evt[ctx->rcv_evt_i++]; ctx->rcv_evt_n--; }
        else v = spu_channel_read(&ctx->ch_in_mbox);
        break;
    case SPU_RdSigNotify1:  v = spu_channel_read(&ctx->ch_sig_notify[0]); break;
    case SPU_RdSigNotify2:  v = spu_channel_read(&ctx->ch_sig_notify[1]); break;
    /* The decrementer must actually DECREMENT. Returning the latched WrDec
     * value verbatim makes every `rdch $ch8` deadline poll spin forever: the
     * elapsed-time term is always zero, so the deadline never passes. LBP's
     * wwsjob SPURS policy module hangs on exactly that at LS 0x2D68:
     *
     *     2d6c:  lqa   $2, 0x1530     ; deadline
     *     2d74:  rdch  $5, $ch8       ; now  <- always read 0
     *     2d78:  sf    $6, $2, $5     ; now - deadline
     *     2d80:  cgti  $5, $6, 0
     *     2d88:  binz  $2, $0         ; leave once it goes positive
     *
     * It never leaves, never reaches its first DMA, and blocks the workload.
     * Wraparound on subtract is deliberate -- it is what hardware does, and the
     * `cgti > 0` test above is written to tolerate it. */
    case SPU_RdDec: {
        /* Never armed by a WrDec: stamp the base on first read rather than
         * measuring from epoch 0, which would subtract the host's entire
         * uptime and hand back a wild value to code that has every right to
         * read the decrementer before writing it. */
        if (!ctx->dec_base_ns) ctx->dec_base_ns = spu_host_ns();
        uint64_t elapsed = spu_host_ns() - ctx->dec_base_ns;
        /* Split seconds from the remainder before scaling: elapsed_ns * 79.8M
         * overflows 64 bits 231 s after the base stamp, and a context that
         * never writes its decrementer (the SPURS kernel's) keeps the stamp
         * from boot, so every timed loop on that SPU saw the counter jump
         * forward by ~16 s of ticks at 231 s, 462 s, 693 s... */
        const uint64_t secs = elapsed / 1000000000ull, rem = elapsed % 1000000000ull;
        uint32_t ticks   = (uint32_t)(secs * SPU_DECREMENTER_HZ +
                                      (rem * SPU_DECREMENTER_HZ) / 1000000000ull);
        v = ctx->decrementer - ticks;
        spu_decrementer_observer_fn observer = atomic_load_explicit(
            &s_decrementer_observer, memory_order_acquire);
        if (observer) {
            const uint64_t ordinal = ++s_decrementer_read_ordinal;
            if ((ordinal & (SPU_DECREMENTER_OBSERVER_CADENCE - 1u)) == 0) {
                const int saved_errno = errno;
                uintptr_t host_caller = 0;
#if defined(__GNUC__) || defined(__clang__)
                /* Must be inside spu_rdch itself, not an observer helper. */
                host_caller = (uintptr_t)__builtin_extract_return_addr(
                    __builtin_return_address(0));
#endif
                observer(ctx, ctx->pc, v, ordinal, host_caller);
                errno = saved_errno;
            }
        }
        break;
    }
    case SPU_RdEventMask:   v = ctx->event_mask;                        break;
    case SPU_RdEventStat:   spu_resv_lost_poll(ctx); v = ctx->event_status; break;
    /* CBEA 9.8: numeric bit 0 is interrupt-enable, independent of run status.
     * This runtime models nonisolated SPUs, so the isolation bit stays clear. */
    case SPU_RdMachStat:    v = ctx->int_enable & 1u; break;
    case SPU_RdSRR0:        v = ctx->srr0;                              break;
    default:
        v = 0;
        break;
    }
    return spu_make_preferred_u32(v);
}

/* ===========================================================================
 * Channel count (rchcnt) -- how many entries can be read/written right now
 * ===========================================================================*/
uint32_t spu_rchcnt(spu_context* ctx, uint32_t channel)
{
    /* SPU_WHOPOLLS=<n>: rchcnt/park accounting PER SPU, printed every n calls
     * with the pc each SPU is sitting at.
     *
     * SPU_CHHIST sums every SPU into one histogram, which is exactly the wrong
     * shape for a deadlock: it showed rchcnt ch0/ch4 climbing past 1.7 billion
     * while MFC_WrTagUpdate (ch23) stayed frozen, i.e. somebody polls forever
     * and somebody else stopped doing DMA -- without saying whether that is one
     * SPU or two. The freeze under investigation is the PPU-side spin in
     * func_000D2298 waiting for spu4 to advance a counter at 0x002DF008, so
     * which SPU is parked, and on what, is the whole question. */
    { static int s_w = -1;
      if (s_w < 0) { const char* e = getenv("SPU_WHOPOLLS");
        s_w = e ? (atoi(e) > 0 ? atoi(e) : 4000000) : 0; }
      if (s_w) { static unsigned long long c[8][40]; static unsigned long long n;
          static uint32_t lastpc[8], lastst[8], lastmask[8];
          static uint32_t lastsig[8][2], lastmb[8], lastrea[8];
          static int lastrv[8], lastrd[8];
          static uint32_t lastline[8][8], lastls[8][8];
          static uint32_t lastlsa[8], lastr90[8];
          const unsigned sp = (unsigned)(ctx->spu_id & 7u);
          if (channel < 40u) c[sp][channel]++;
          lastpc[sp] = (uint32_t)ctx->pc & SPU_LS_MASK;
          lastst[sp] = ctx->event_status; lastmask[sp] = ctx->event_mask;
          lastsig[sp][0] = ctx->ch_sig_notify[0].count;
          lastsig[sp][1] = ctx->ch_sig_notify[1].count;
          lastmb[sp] = ctx->ch_in_mbox.count;
          lastrv[sp] = ctx->resv_valid; lastrea[sp] = ctx->resv_ea;
          lastlsa[sp] = ctx->mfc_lsa & SPU_LS_MASK;
          lastr90[sp] = ctx->gpr[90]._u32[0];
          lastrd[sp] = (ctx->resv_valid && vm_base && ctx->resv_ea)
                     ? (memcmp(vm_base + ctx->resv_ea, ctx->resv_line, 128) != 0)
                     : -1;
          { static int s_ld2 = -2; static uint32_t s_lo2;
            if (s_ld2 == -2) { const char* e5 = getenv("SPU_LSDUMP");
                               s_ld2 = e5 ? 1 : 0;
                               s_lo2 = e5 ? (uint32_t)strtoul(e5,0,16) : 0u; }
            if (s_ld2 && ctx->ls)
                for (int z = 0; z < 8; z++) {
                    const uint8_t* l8 = ctx->ls + ((s_lo2 + z * 4) & SPU_LS_MASK);
                    lastls[sp][z] = ((uint32_t)l8[0] << 24) | ((uint32_t)l8[1] << 16)
                                  | ((uint32_t)l8[2] << 8) | l8[3];
                } }
          for (int z = 0; z < 8; z++) {
              const uint8_t* b8 = ctx->resv_line + z * 4;
              lastline[sp][z] = ((uint32_t)b8[0] << 24) | ((uint32_t)b8[1] << 16)
                              | ((uint32_t)b8[2] << 8) | b8[3];
          }
          if ((++n % (unsigned long long)s_w) == 0) {
              fprintf(stderr, "[whopolls] %llu rchcnt calls\n", n);
              for (unsigned q = 0; q < 8; q++) {
                  int any = 0;
                  for (unsigned k = 0; k < 40; k++) if (c[q][k]) any = 1;
                  if (!any) continue;
                  /* The channel state each poll is actually testing. Counts
                   * alone cannot say whether a poll returns 0 or 1, and that is
                   * the difference between "the SPU is not being told" and "the
                   * SPU is told and ignores it". */
                  fprintf(stderr, "   spu%u pc=0x%05X ev[st=%08X mask=%08X]"
                                  " sig[%u %u] inmbox=%u", q, lastpc[q],
                          lastst[q], lastmask[q], lastsig[q][0], lastsig[q][1],
                          lastmb[q]);
                  /* The reservation is the other half of an evmask=0x400 wait:
                   * spu_resv_lost_poll returns immediately unless resv_valid,
                   * so a cleared reservation is indistinguishable from "nobody
                   * wrote the line" in event_status alone -- and they are
                   * different bugs. diff says whether the line has actually
                   * changed under the snapshot right now. */
                  /* mfc_lsa and r90 alongside the reservation. GETLLAR
                   * copies the line to &ls[mfc_lsa] and to resv_line from the
                   * same source, so a snapshot that disagrees with the local
                   * store can only mean mfc_lsa was not what the SPU asked for
                   * -- and the SPU computes both that LSA and the address its
                   * compare reads from r90. Printing the two together is what
                   * decides it. */
                  fprintf(stderr, " resv[v=%d ea=0x%08X diff=%d]"
                                  " mfc_lsa=0x%05X r90=0x%08X",
                          lastrv[q], lastrea[q], lastrd[q],
                          lastlsa[q], lastr90[q]);
                  /* And the line itself. "The reservation is intact and the
                   * line has not changed" still does not say what the SPU is
                   * waiting FOR; the words do. Snapshot side, so it is exactly
                   * what the SPU last read. */
                  /* SPU_LSDUMP=<hex LS offset>: 8 words of this SPU's local
                   * store. The reserved line says what the SPU can SEE; its LS
                   * says what it BELIEVES. For the spu4 deadlock those are the
                   * two numbers to compare -- its consumed counter is staged at
                   * LS 0x10888 (the counter PUT's lsa 0x10880, +8). */
                  { static int s_ld = -2; static uint32_t s_lo;
                    if (s_ld == -2) { const char* e4 = getenv("SPU_LSDUMP");
                                      s_ld = e4 ? 1 : 0;
                                      s_lo = e4 ? (uint32_t)strtoul(e4,0,16) : 0u; }
                    if (s_ld) {
                        fprintf(stderr, " ls[0x%05X:", s_lo);
                        for (int z = 0; z < 8; z++)
                            fprintf(stderr, " %08X", lastls[q][z]);
                        fprintf(stderr, "]");
                    } }
                  if (lastrv[q]) {
                      fprintf(stderr, " line[");
                      for (int z = 0; z < 8; z++)
                          fprintf(stderr, "%s%08X", z ? " " : "", lastline[q][z]);
                      fprintf(stderr, "]");
                  }
                  for (unsigned k = 0; k < 40; k++) if (c[q][k])
                      fprintf(stderr, " ch%u=%llu", k, c[q][k]);
                  fprintf(stderr, "\n");
              }
              fflush(stderr);
          } } }
    /* SPU_CHHIST also covers rchcnt. It used to instrument only wrch/rdch,
     * which is the one place a parked persistent worker is guaranteed NOT to
     * appear: park_on_empty_inmbox halts from inside THIS function, so a
     * worker that polls rchcnt and parks produced a completely empty channel
     * histogram and read as 'never touches a channel'. */
    { static int s_c = -1;
      if (s_c < 0) { const char* e = getenv("SPU_CHHIST");
        s_c = e ? (atoi(e) > 0 ? atoi(e) : 2000) : 0; }
      if (s_c) { static unsigned long long c[128]; static unsigned long long n;
          c[channel & 127]++;
          if ((++n % (unsigned long long)s_c) == 0) {
              fprintf(stderr, "[chc] %llu rchcnt:%c", n, 10);
              for (int i = 0; i < 128; i++) if (c[i])
                  fprintf(stderr, "   rchcnt ch%-3d %llu%c", i, c[i], 10);
              fflush(stderr); } } }
    { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_POLLTRACE") ? 1 : 0;
      if (s_t) { static uint64_t s_cnt[8] = {0}; static uint64_t s_total = 0;
        int b = (channel==SPU_RdInMbox)?0:(channel==SPU_RdEventStat)?1:(channel==SPU_RdSigNotify1)?2:
                (channel==SPU_RdSigNotify2)?3:(channel==MFC_RdTagStat)?4:(channel==SPU_WrOutMbox)?5:
                (channel==SPU_WrOutIntrMbox)?6:7;
        s_cnt[b]++;
        if ((++s_total % 2000000) == 0)
          fprintf(stderr, "[pollcnt] InMbox=%llu EvStat=%llu Sig1=%llu Sig2=%llu TagStat=%llu OutMbox=%llu OutIntr=%llu other=%llu (ch last=%u)\n",
                  (unsigned long long)s_cnt[0],(unsigned long long)s_cnt[1],(unsigned long long)s_cnt[2],
                  (unsigned long long)s_cnt[3],(unsigned long long)s_cnt[4],(unsigned long long)s_cnt[5],
                  (unsigned long long)s_cnt[6],(unsigned long long)s_cnt[7], channel); } }
    switch (channel) {
    case SPU_RdInMbox:
        /* Synchronous persistent-worker park: after its handshake the SPU polls
         * the inbound mailbox for PPU commands; if empty and parking is armed,
         * halt (longjmp out of spu_run_with_halt) instead of spinning forever. */
        /* A pending sys_spu_thread_receive_event reply counts as readable
         * mailbox words: the worker checks rchcnt to decide whether its reply
         * has arrived, and parking on an "empty" inbox that actually holds the
         * reply strands it. */
        if (ctx->park_on_empty_inmbox && ctx->rcv_evt_n == 0 &&
            ctx->ch_in_mbox.count == 0) {
            extern void spu_halt(spu_context*);
            spu_halt(ctx);
        }
        return (uint32_t)ctx->rcv_evt_n + ctx->ch_in_mbox.count;           /* readable */
    /* Free slots, CLAMPED. The queue behind each channel is SPU_CHANNEL_CAP
     * deep -- deeper than the hardware depth reported here -- so `count` can
     * exceed the depth and a bare subtraction underflows, telling the SPU it
     * has four billion free slots. That silently converts a bounded mailbox
     * into an unbounded one for any title that polls before writing, which is
     * every SPU-heavy one. */
    case SPU_WrOutMbox:
        return ctx->ch_out_mbox.count >= SPU_MBOX_DEPTH
             ? 0u : (uint32_t)(SPU_MBOX_DEPTH - ctx->ch_out_mbox.count);
    case SPU_WrOutIntrMbox:
        return ctx->ch_out_intr_mbox.count >= SPU_INTR_MBOX_DEPTH
             ? 0u : (uint32_t)(SPU_INTR_MBOX_DEPTH - ctx->ch_out_intr_mbox.count);
    case SPU_RdSigNotify1:   return ctx->ch_sig_notify[0].count;
    case SPU_RdSigNotify2:   return ctx->ch_sig_notify[1].count;
    case MFC_Cmd:            return MFC_QUEUE_DEPTH - mfc_for(ctx)->queue_count;
    /* An enabled event pending, or 0 -- NOT the `default: 1` this used to fall
     * through to. The SPU idiom is `rchcnt SPU_RdEventStat; brnz -> rdch`: it
     * asks whether an event is pending and only commits to the BLOCKING read if
     * the answer is yes. Answering 1 unconditionally lured it into a read that
     * then parked forever, because rdch correctly blocks while
     * (event_status & event_mask) == 0 -- rchcnt and rdch disagreed.
     *
     * ps1_netemu's audio SPU does exactly this at LS 0x8934 and parked at
     * 0x0A5E8 waiting for MFC_LLR_LOST_EVENT on a line nothing was ever going
     * to touch; on hardware it would simply have fallen through to 0x893C and
     * kept working. Same condition as spu_ch_ready's case, including the
     * lost-reservation poll, so the two now agree by construction. */
    case SPU_RdEventStat:
        spu_resv_lost_poll(ctx);
        return (ctx->event_status & ctx->event_mask) != 0;
    case MFC_RdTagStat:      return 1;  /* synchronous: status always ready */
    /* Stall-and-notify status is a single-value channel: count is 1 while a
     * newly-stalled tag is pending to be read, else 0. The wwsjob interrupt
     * handler gates on this (rchcnt $ch25; brz IhcExit) -- returning the old
     * default of 1 made it enter on spurious interrupts with an empty stat,
     * running IhcLoop on a zero mask (clz(0) -> bogus tagId/ack). */
    case MFC_RdListStallStat: return ctx->list_stall_stat ? 1 : 0;
    default:                 return 1;  /* default: channel ready */
    }
}

/* ===========================================================================
 * Indirect-branch dispatch + function registry
 * ===========================================================================*/
typedef void (*spu_fn)(spu_context*);

typedef struct {
    uint32_t addr;
    spu_fn   fn;
    int      image_id;   /* which recompiled image this function belongs to */
} spu_reg_entry;

/* One entry per lifted SPU function across EVERY registered image, and a game
 * that lifts its whole SPU workload set has a lot of them: Yakuza: Dead Souls
 * registers ~170k (cri_audio alone is ~35k, gs_task ~9k, the job binaries ~11k).
 * At 65536 the registry silently truncated every image registered past the cap
 * -- and the SPURS job-chain policy, the job binaries and the Edge geometry
 * task (gs_task) register LAST, so their functions were dropped wholesale and
 * every indirect branch into them fell through to a branch-to-0. Size it for
 * the real workload; the overflow is now loud (see spu_register_function). */
#define SPU_FN_REGISTRY_MAX 262144
static spu_reg_entry s_registry[SPU_FN_REGISTRY_MAX];
static uint32_t s_registry_count = 0;

/* Accessor for the sampling profiler in ppu_loader.cpp. Its address->function
 * map is built from the PPU table alone, which leaves the SPU-lifted bodies as
 * unowned gaps -- and an [entry, next_entry) extent then charges every SPU
 * sample to whichever PPU function happens to precede it. That produced a
 * confident and completely wrong "99% of guest time in one PPU function".
 * Handing the SPU host pointers over lets the map cover both, so the gaps are
 * real entries and the extents mean something. */
uint32_t spu_registry_size(void) { return s_registry_count; }

int spu_registry_entry(uint32_t i, void** host, uint32_t* ls_addr)
{
    if (i >= s_registry_count) return 0;
    if (host)    *host    = (void*)s_registry[i].fn;
    if (ls_addr) *ls_addr = s_registry[i].addr;
    return 1;
}

/* Hash index over the registry. spu_lookup runs on EVERY guest indirect
 * branch -- with the Bink decoder live that is millions of dispatches per
 * second, and the old linear scan (~950 binkspu entries walked per branch)
 * dominated movie playback. Buckets chain in REGISTRATION ORDER (tail
 * append) so the first-registered-match-wins semantics of the linear scan
 * are preserved exactly; the image-id wildcard rules stay in the bucket
 * walk, which is 1-3 entries (same LS addr across overlapping images).
 * Registration is startup-single-threaded; lookups treat the index as
 * read-only. Chain links store index+1 so zero-init means "empty". */
#define SPU_FN_HASH_SIZE 131072   /* power of two, ~= MAX/2 -> load factor ~2 */
static uint32_t s_hash_head[SPU_FN_HASH_SIZE];
static uint32_t s_hash_tail[SPU_FN_HASH_SIZE];
static uint32_t s_hash_next[SPU_FN_REGISTRY_MAX];

/* Negative-only rejoin prefilter. Registration and the function table are
 * startup-single-threaded; readers use both after registration completes.
 * A bit says some image registered this exact canonical LS word, never that
 * its owner or current bytes are valid. Noncanonical addresses conservatively
 * retain the full resolver so unusual legacy registrations keep their behavior. */
static uint8_t s_entry_bits[SPU_LS_SIZE / 32];
int spu_lifted_entry_maybe(uint32_t addr)
{
    if (addr >= SPU_LS_SIZE || (addr & 3u)) return 1;
    uint32_t word = addr >> 2;
    return (s_entry_bits[word >> 3] >> (word & 7u)) & 1u;
}


static inline uint32_t spu_fn_hash(uint32_t addr)
{
    return ((addr >> 2) * 2654435761u) & (SPU_FN_HASH_SIZE - 1);
}

/* Image currently being registered. SPURS images (kernel/policy/job) overlap in
 * LS, so each registers under a distinct id via spu_begin_image() before calling
 * its (prefixed) spu_recomp_register(). Single-image callers leave it 0. */
static int s_reg_image = 0;
/* Registration is serialized by the same startup contract as s_reg_image.
 * Diagnostics describe actual insertions; they never change admission. */
static int s_registry_trace_on = -1;
static unsigned s_registry_trace_lines, s_registry_trace_batch;
static struct {
    unsigned functions, duplicates, null_functions, function_overflows;
    unsigned regions, region_rejections;
} s_registry_trace;
static int spu_registry_trace_on(void)
{
    if (s_registry_trace_on < 0) {
        const char* option = getenv("SPU_REGISTRY_TRACE");
        s_registry_trace_on = option && !strcmp(option, "1");
    }
    return s_registry_trace_on;
}
static int spu_registry_trace_row(void)
{
    if (!spu_registry_trace_on()) return 0;
    if (s_registry_trace_lines >= 512) {
        if (s_registry_trace_lines == 512) {
            fputs("[spu-registry] event=limit rows=512 truncated=1\n", stderr);
            s_registry_trace_lines++;
        }
        return 0;
    }
    s_registry_trace_lines++;
    return 1;
}
void spu_begin_image(int image_id)
{
    if (spu_registry_trace_on()) {
        if ((s_registry_trace.functions || s_registry_trace.function_overflows ||
             s_registry_trace.regions || s_registry_trace.region_rejections) &&
            spu_registry_trace_row())
            fprintf(stderr, "[spu-registry] event=batch image=%d batch=%u functions=%u"
                " duplicates=%u null_functions=%u function_overflows=%u regions=%u"
                " region_rejections=%u\n", s_reg_image, s_registry_trace_batch,
                s_registry_trace.functions, s_registry_trace.duplicates,
                s_registry_trace.null_functions, s_registry_trace.function_overflows,
                s_registry_trace.regions, s_registry_trace.region_rejections);
        memset(&s_registry_trace, 0, sizeof s_registry_trace);
        s_registry_trace_batch++;
    }
    s_reg_image = image_id;
}

static void spu_registry_trace_function(unsigned index)
{
    if (!spu_registry_trace_on()) return;
    const spu_reg_entry* entry = &s_registry[index];
    for (uint32_t n = s_hash_head[spu_fn_hash(entry->addr)]; n; n = s_hash_next[n - 1]) {
        if (n - 1 == index) continue;
        if (s_registry[n - 1].addr == entry->addr &&
            s_registry[n - 1].image_id == entry->image_id) {
            s_registry_trace.duplicates++;
            break;
        }
    }
    s_registry_trace.functions++;
    if (!entry->fn) s_registry_trace.null_functions++;
}

static int spu_registry_trace_region(uint32_t ea, uint32_t lsa, uint32_t span,
    int image, unsigned segments, int result, const char* reason, int duplicate)
{
    if (!spu_registry_trace_on()) return result;
    const int matches = image == s_reg_image;
    if (matches) {
        if (result) s_registry_trace.regions++;
        else s_registry_trace.region_rejections++;
    }
    if (spu_registry_trace_row()) {
        fprintf(stderr, "[spu-registry] event=region result=%s reason=%s image=%d"
            " batch=%u ea=0x%08X lsa=0x%05X span=0x%X segments=%u"
            " duplicate_region=%d batch_matches=%d", result ? "inserted" : "rejected",
            reason, image, s_registry_trace_batch, ea, lsa, span, segments, duplicate, matches);
        if (matches)
            fprintf(stderr, " functions=%u duplicates=%u null_functions=%u function_overflows=%u\n",
                s_registry_trace.functions, s_registry_trace.duplicates,
                s_registry_trace.null_functions, s_registry_trace.function_overflows);
        else fputs(" functions=unknown duplicates=unknown null_functions=unknown function_overflows=unknown\n", stderr);
    }
    return result;
}

void spu_register_function(uint32_t addr, spu_fn fn)
{
    if (s_registry_count >= SPU_FN_REGISTRY_MAX) {
        if (spu_registry_trace_on()) s_registry_trace.function_overflows++;
        /* Silent truncation here dropped whole late-registered SPU images and
         * cost a multi-round hunt (the branch-to-0 looked like a lifter/overlay
         * bug). Never again: say so, once, loudly, with the number to raise the
         * cap to. */
        static int warned = 0;
        if (!warned) {
            warned = 1;
            fprintf(stderr,
                    "[spu] FATAL: SPU function registry full at %u entries "
                    "(SPU_FN_REGISTRY_MAX=%u) -- image %d function 0x%05X and all "
                    "later registrations DROPPED. Raise SPU_FN_REGISTRY_MAX.\n",
                    s_registry_count, (unsigned)SPU_FN_REGISTRY_MAX,
                    s_reg_image, addr);
            fflush(stderr);
        }
        return;
    }
    uint32_t i = s_registry_count;
    s_registry[i].addr = addr;
    s_registry[i].fn = fn;
    s_registry[i].image_id = s_reg_image;
    uint32_t h = spu_fn_hash(addr);
    s_hash_next[i] = 0;
    if (s_hash_head[h] == 0)
        s_hash_head[h] = i + 1;
    else
        s_hash_next[s_hash_tail[h] - 1] = i + 1;
    s_hash_tail[h] = i + 1;
    if (addr < SPU_LS_SIZE && !(addr & 3u)) {
        uint32_t word = addr >> 2;
        s_entry_bits[word >> 3] |= (uint8_t)(1u << (word & 7u));
    }
    /* Published after the entry is linked: the dispatch cache keys its entries
     * by this count, so a lookup that sees the new count also finds the entry. */
    __atomic_store_n(&s_registry_count, i + 1, __ATOMIC_RELEASE);
    spu_registry_trace_function(i);
}

/* Report a CROSS-IMAGE match: the registry served a function some other image
 * registered at this address, because one side's image_id was the 0 wildcard.
 *
 * This is a real hazard, reported with evidence by @canersaka (#59): SPURS job
 * chains load job binaries into descriptor-assigned LS slots, so the same binary
 * can sit at different addresses on different rounds. If the lift was fixed-base
 * and the exact match misses, the wildcard can serve ANOTHER image's function at
 * that address -- the job then runs the wrong program end to end, returns
 * cleanly, and the only symptom is something three layers downstream that never
 * happens. Their words: one log line would have saved a day.
 *
 * Logging, not refusing. Refusing the wildcard outright was measured and does
 * NOT survive contact: a dormant task image can register spans overlapping the
 * resident kernel's low LS range, so a legitimate service-to-kernel yield gets
 * falsely rejected. Telling resident from dormant needs residency tracking the
 * registry does not have. So this reports and keeps going.
 *
 * Deduped per (addr, from, to): spu_lookup runs millions of times a second, and
 * a substitution that repeats every dispatch would bury the log it is meant to
 * make readable. */
static void spu_report_cross_image(uint32_t addr, int want, int got)
{
    enum { SEEN_MAX = 64 };
    static struct { uint32_t addr; int want, got; } seen[SEEN_MAX];
    static unsigned n_seen = 0;
    for (unsigned i = 0; i < n_seen; i++)
        if (seen[i].addr == addr && seen[i].want == want && seen[i].got == got)
            return;
    if (n_seen < SEEN_MAX) {
        seen[n_seen].addr = addr; seen[n_seen].want = want; seen[n_seen].got = got;
        n_seen++;
    }
    fprintf(stderr,
            "[spu] CROSS-IMAGE dispatch: LS 0x%05X requested by image %d, served "
            "by image %d's function (id-0 wildcard). If this job was loaded at a "
            "runtime-chosen base, it may be running the WRONG program -- see "
            "issue #59.\n", addr, want, got);
}

spu_fn spu_lookup(uint32_t addr, int image_id)   /* exported: clang-built fast-path dispatch (spu_dispatch_mt.c) needs it */
{
    /* Match the context's active image; image_id 0 (context or entry) matches
     * any, for back-compat with single-image contexts. */
    for (uint32_t n = s_hash_head[spu_fn_hash(addr)]; n; n = s_hash_next[n - 1]) {
        const spu_reg_entry* e = &s_registry[n - 1];
        if (e->addr == addr &&
            (image_id == 0 || e->image_id == 0 || e->image_id == image_id)) {
            /* One compare on the return path; the report itself is rare. */
            if (e->image_id != image_id)
                spu_report_cross_image(addr, image_id, e->image_id);
            return e->fn;
        }
    }
    return NULL;
}

/* Which image registered a function at this LS address, or -1 if none did.
 *
 * Deliberately NOT spu_lookup(addr, 0): that call means "dispatch here in a
 * context with no image", so it reports a cross-image substitution for every
 * hit in a real image. This is a question about the registry, not a dispatch,
 * and it runs once per SPU thread start. First match wins, in registration
 * order, so it agrees with which function spu_lookup would actually serve. */
int spu_image_of_function(uint32_t addr)
{
    for (uint32_t n = s_hash_head[spu_fn_hash(addr)]; n; n = s_hash_next[n - 1]) {
        const spu_reg_entry* e = &s_registry[n - 1];
        if (e->addr == addr) return e->image_id;
    }
    return -1;
}

/* Does a lifted function exist at this LS address (any image)? Lets the lv2
 * layer decide between real SPU execution and the PPU-fallback paths. */
int spu_have_function(uint32_t addr)
{
    return spu_image_of_function(addr) >= 0;
}

/* Exact-image lookup: verification must never adopt a compatibility wildcard. */
static spu_fn spu_lookup_exact(uint32_t addr, int image_id)
{
    for (uint32_t n = s_hash_head[spu_fn_hash(addr)]; n; n = s_hash_next[n - 1]) {
        const spu_reg_entry* e = &s_registry[n - 1];
        if (e->addr == addr && e->image_id == image_id) return e->fn;
    }
    return NULL;
}

#define SPU_VERIFIED_IMAGES 16u
#define SPU_VERIFIED_SEGMENTS 8u
#define SPU_VERIFIED_BYTES (4u * 1024u * 1024u)
typedef struct {
    int policy, image, entry_only;
    uint32_t lo, hi;
    unsigned count;
    spu_verified_code_segment segments[SPU_VERIFIED_SEGMENTS];
} spu_verified_image;
static spu_verified_image s_verified_images[SPU_VERIFIED_IMAGES];
static unsigned s_verified_count;
/* One bit per 128-byte LS block that any registered verified segment
 * covers. Set before the image is published and never cleared (images are
 * never removed), so a GET touching no set block cannot overlap a segment:
 * spu_dcache_note_get tests it before walking every image's segments. */
#define SPU_VERIFIED_COVER_SHIFT 7u
static uint8_t s_verified_cover[SPU_LS_SIZE >> SPU_VERIFIED_COVER_SHIFT >> 3];
static void spu_verified_cover_mark(uint32_t lsa, uint32_t size)
{
    for (uint32_t b = lsa >> SPU_VERIFIED_COVER_SHIFT; b <= (lsa + size - 1u) >> SPU_VERIFIED_COVER_SHIFT; ++b)
        __atomic_fetch_or(&s_verified_cover[b >> 3], (uint8_t)(1u << (b & 7u)), __ATOMIC_RELAXED);
}
static int spu_verified_cover_any(uint32_t lsa, uint32_t size)
{
    if (!size || lsa >= SPU_LS_SIZE) return 0;
    uint32_t last = lsa + size - 1u;
    if (last >= SPU_LS_SIZE) last = SPU_LS_SIZE - 1u;
    const uint32_t b0 = lsa >> SPU_VERIFIED_COVER_SHIFT, b1 = last >> SPU_VERIFIED_COVER_SHIFT;
    if (spu_fast_path_on()) {
        /* The same test a byte at a time: a 16 KiB transfer covers 128 bits
         * of the map, sixteen bytes, instead of 128 single-bit probes. */
        for (uint32_t i = b0 >> 3; i <= b1 >> 3; ++i) {
            uint8_t m = __atomic_load_n(&s_verified_cover[i], __ATOMIC_RELAXED);
            if (!m) continue;
            if (i == b0 >> 3) m &= (uint8_t)(0xFFu << (b0 & 7u));
            if (i == b1 >> 3) m &= (uint8_t)(0xFFu >> (7u - (b1 & 7u)));
            if (m) return 1;
        }
        return 0;
    }
    for (uint32_t b = b0; b <= b1; ++b)
        if ((__atomic_load_n(&s_verified_cover[b >> 3], __ATOMIC_RELAXED) >> (b & 7u)) & 1u) return 1;
    return 0;
}
/* Serialized registration copies immutable ranges/bytes. Even generations
 * describe complete snapshots; odd means append publication is in progress.
 * Failed validation/allocation and rejected replacements never change it. */
static uint32_t s_verified_generation;
static uint32_t s_verified_bytes;

static int spu_verified_register(int policy, int image,
    const spu_verified_code_segment* segments, unsigned count, int entry_only)
{
    if (policy <= 0 || image <= 0 || policy == image || !segments ||
        !count || count > SPU_VERIFIED_SEGMENTS || s_verified_count >= SPU_VERIFIED_IMAGES)
        return 0;
    for (unsigned i = 0; i < s_verified_count; ++i)
        if (s_verified_images[i].policy == policy && s_verified_images[i].image == image)
            return 0;
    uint32_t total = 0, lo = SPU_LS_SIZE, hi = 0;
    for (unsigned i = 0; i < count; ++i) {
        const spu_verified_code_segment* s = &segments[i];
        if (!s->bytes || !s->size || (s->lsa & 3u) || (s->size & 3u) ||
            s->lsa >= SPU_LS_SIZE || s->size > SPU_LS_SIZE - s->lsa ||
            s->size > SPU_LS_SIZE - total) return 0;
        for (unsigned j = 0; j < i; ++j)
            if (s->lsa < segments[j].lsa + segments[j].size &&
                segments[j].lsa < s->lsa + s->size) return 0;
        total += s->size;
        if (s->lsa < lo) lo = s->lsa;
        if (s->lsa + s->size > hi) hi = s->lsa + s->size;
    }
    if (total > SPU_VERIFIED_BYTES - s_verified_bytes) return 0;
    uint8_t* copy = (uint8_t*)malloc(total);
    if (!copy) return 0;
    spu_verified_image next = {0};
    next.entry_only = entry_only; next.policy = policy; next.image = image; next.lo = lo; next.hi = hi; next.count = count;
    uint32_t at = 0;
    for (unsigned i = 0; i < count; ++i) {
        next.segments[i] = segments[i];
        memcpy(copy + at, segments[i].bytes, segments[i].size);
        next.segments[i].bytes = copy + at;
        at += segments[i].size;
    }
    for (unsigned i = 0; i < count; ++i) spu_verified_cover_mark(segments[i].lsa, segments[i].size);
    __atomic_add_fetch(&s_verified_generation,1,__ATOMIC_ACQ_REL);
    s_verified_images[s_verified_count] = next;
    __atomic_store_n(&s_verified_count, s_verified_count + 1, __ATOMIC_RELEASE);   /* the dispatch cache keys by it */
    s_verified_bytes += total;
    __atomic_add_fetch(&s_verified_generation,1,__ATOMIC_RELEASE);
    return 1;
}

int spu_verified_overlay_register(int policy, int image,
    const spu_verified_code_segment* segments, unsigned count)
{
    return spu_verified_register(policy,image,segments,count,0);
}
int spu_verified_entry_override_register(int policy, int image,
    const spu_verified_code_segment* segments, unsigned count)
{
    return spu_verified_register(policy,image,segments,count,1);
}

/* Stateless negative-only precheck. Matching anchors confer no trust: every
 * survivor still passes the original complete image comparison below. */
static int spu_verified_entry_prefilter_mode(void)
{
    static atomic_int mode;
    int value=atomic_load_explicit(&mode,memory_order_relaxed);
    if(!value){const char *e=getenv("SPU_VERIFIED_ENTRY_PREFILTER");
        value=e&&!strcmp(e,"1")?2:1;atomic_store_explicit(&mode,value,memory_order_relaxed);}
    return value==2;
}
static int spu_verified_negative_precheck(const spu_context *ctx,
    const spu_verified_image *v,uint32_t entry)
{
    for(unsigned j=0;j<v->count;j++){
        const spu_verified_code_segment *s=&v->segments[j];
        uint32_t width=s->size<16u?s->size:16u;
        if(entry>=s->lsa && entry-s->lsa<s->size){
            uint32_t offset=entry-s->lsa,bytes=s->size-offset;
            if(bytes>16u)bytes=16u;
            if(memcmp(ctx->ls+entry,s->bytes+offset,bytes))return 0;
        }
        for(unsigned k=0;k<5;k++){
            uint32_t offset=(((s->size-width)*k)/4u)&~3u;
            if(memcmp(ctx->ls+s->lsa+offset,s->bytes+offset,width))return 0;
        }
    }
    return 1;
}

/* Complete immutable identity for an already qualified exact entry. */
static int spu_verified_matches(const spu_context* ctx,const spu_verified_image* v,uint32_t entry)
{
    int in_text=0;
    for(unsigned i=0;i<v->count;++i)
        if(entry>=v->segments[i].lsa && entry-v->segments[i].lsa<v->segments[i].size)in_text=1;
    if(!in_text)return 0;
    if(spu_verified_entry_prefilter_mode() && !spu_verified_negative_precheck(ctx,v,entry))return 0;
    for(unsigned i=0;i<v->count;++i){
        const spu_verified_code_segment*s=&v->segments[i];
        if(memcmp(ctx->ls + s->lsa, s->bytes, s->size))return 0;
    }
    return 1;
}
/* Direct generated calls do not pass through the indirect resolver. Their
 * existing failure continuation must defer to the exact sparse owner too.
 * A function-table miss performs no byte scan. Two sparse claims fail closed. */
static int spu_verified_sparse_preempts(const spu_context*ctx,int image,uint32_t entry)
{
    unsigned matches=0;int owner=0;
    for(unsigned i=0;i<s_verified_count;++i){
        const spu_verified_image*v=&s_verified_images[i];
        if(!v->entry_only || v->policy!=ctx->image_id || entry<v->lo || entry>=v->hi ||
           !spu_lookup_exact(entry,v->image) || !spu_verified_matches(ctx,v,entry))continue;
        ++matches;owner=v->image;
    }
    return matches>1 || (matches==1 && owner!=image);
}

/* On an exact function-table miss there is no large byte comparison. A known
 * registered region still blocks stale primary functions, including holes.
 * No cached trust survives DMA, SPU stores, or PPU changes between entries. */
static spu_fn spu_verified_lookup(const spu_context* ctx, uint32_t lsa,
    int* covered, int* image)
{
    spu_fn result = NULL;
    int rank=-1;unsigned matches=0;
    *covered = 0; *image = 0;
    if (!ctx || (lsa & 3u)) return NULL;
    for (unsigned i = 0; i < s_verified_count; ++i) {
        const spu_verified_image* v = &s_verified_images[i];
        if (lsa < v->lo || lsa >= v->hi) continue;
        /* A guarded image must not recursively re-enter itself through legacy
         * primary/resident lookup after rejecting an inappropriate context. */
        if (!v->entry_only) {
            if (ctx->image_id == v->policy || ctx->image_id == v->image || ctx->resident_ovl == v->image ||
                ctx->resident_task == v->image) *covered = 1;
            for (unsigned k = 0; k < 4; ++k)
                if (ctx->resident_code[k].image_id == v->image) *covered = 1;
        }
        if (!ctx->policy_mode || ctx->ls != ctx->ls_store || ctx->image_id != v->policy)
            continue;
        if (!v->entry_only) *covered = 1;
        spu_fn fn = spu_lookup_exact(lsa, v->image);
        if (!fn) continue;
        if(!spu_verified_matches(ctx,v,lsa))continue;
        /* A sparse override supersedes the authoritative image at this exact
         * entry only. Equal-priority ambiguity remains closed; do not stop
         * before a later higher-priority exact sparse claim is considered. */
        *covered=1;
        int priority=v->entry_only?1:0;
        if(priority>rank){rank=priority;matches=1;result=fn;*image=v->image;}
        else if(priority==rank){++matches;result=NULL;*image=0;}
    }
    return matches==1?result:NULL;
}

int spu_verified_code_enter(const spu_context* ctx, int image, uint32_t entry)
{
    int covered, owner;
    return spu_verified_lookup(ctx, entry, &covered, &owner) != NULL && owner == image;
}

/* Why does indirect dispatch at `lsa` have no lifted function? Diagnostic
 * only (SPU_INTERP_ATTRIBUTION); mirrors spu_verified_lookup and
 * spu_lifted_lookup ownership without changing either. */
int spu_interp_attr_classify(const spu_context* ctx, uint32_t lsa)
{
    lsa &= SPU_LS_MASK & ~3u;
    int covered = 0, mismatch = 0, matched = 0;
    for (unsigned i = 0; i < s_verified_count; ++i) {
        const spu_verified_image* v = &s_verified_images[i];
        if (lsa < v->lo || lsa >= v->hi || !ctx->policy_mode ||
            ctx->ls != ctx->ls_store || ctx->image_id != v->policy) continue;
        if (!v->entry_only) covered = 1;
        if (!spu_lookup_exact(lsa, v->image)) continue;
        covered = 1;
        if (spu_verified_matches(ctx, v, lsa)) matched++; else mismatch = 1;
    }
    if (matched > 1) return SPU_IATTR_VERIFIED_AMBIGUOUS;
    if (mismatch && !matched) return SPU_IATTR_VERIFIED_MISMATCH;
    if (covered) return SPU_IATTR_VERIFIED_NO_ENTRY;
    for (unsigned slot = 0; slot < 4; ++slot)
        if (ctx->resident_code[slot].image_id && lsa >= ctx->resident_code[slot].lsa &&
            lsa - ctx->resident_code[slot].lsa < ctx->resident_code[slot].size)
            return SPU_IATTR_RESIDENT_NO_ENTRY;
    return spu_image_of_function(lsa) >= 0 ? SPU_IATTR_OTHER_IMAGE : SPU_IATTR_UNLIFTED;
}

int spu_verified_code_enter_span(const spu_context* ctx, int image,
    uint32_t entry, uint32_t end)
{
    if (!ctx || !ctx->policy_mode || ctx->ls != ctx->ls_store ||
        ((entry | end) & 3u) || end <= entry || end > SPU_LS_SIZE)
        return 0;
    if(spu_verified_sparse_preempts(ctx,image,entry))return 0;
    for (unsigned i = 0; i < s_verified_count; ++i) {
        const spu_verified_image* v = &s_verified_images[i];
        if (v->image != image || v->policy != ctx->image_id) continue;
        for (unsigned j = 0; j < v->count; ++j) {
            const spu_verified_code_segment* s = &v->segments[j];
            if (entry < s->lsa || end > s->lsa + s->size) continue;
            if (!spu_lookup_exact(entry, image)) return 0;
            uint32_t offset = entry - s->lsa;
            return memcmp(ctx->ls + entry, s->bytes + offset, end - entry) == 0;
        }
        return 0;
    }
    return 0;
}

/* Independently translated raw-ISA spans. Never use these for legacy
 * classifier-dependent functions. Startup validation is all-or-nothing. */
#define SPU_VERIFIED_LEAF_MAX 8192u
typedef struct {
    uint32_t start,end,next;
    int policy,image;
    const uint8_t* expected;
    spu_fn fn;
} spu_verified_leaf;
static spu_verified_leaf s_verified_leaf[SPU_VERIFIED_LEAF_MAX];
static uint32_t s_verified_leaf_head[SPU_LS_SIZE/4];
static unsigned s_verified_leaf_count;
static int spu_verified_leaf_mode(void)
{
    static atomic_int mode;
    int value=atomic_load_explicit(&mode,memory_order_relaxed);
    if(!value) {
        const char* e=getenv("SPU_VERIFIED_LEAF_BLOCKS");value=e&&!strcmp(e,"1")?2:1;
        atomic_store_explicit(&mode,value,memory_order_relaxed);
    }
    return value==2;
}
static const uint8_t* spu_verified_leaf_bytes(const spu_verified_image* v,
    uint32_t start,uint32_t end)
{
    if(((start|end)&3u)||end<=start||end>SPU_LS_SIZE)return NULL;
    for(unsigned j=0;j<v->count;++j) {
        const spu_verified_code_segment* s=&v->segments[j];
        if(start>=s->lsa && end<=s->lsa+s->size)return s->bytes+start-s->lsa;
    }
    return NULL;
}
int spu_verified_leaf_register(int image,const spu_verified_leaf_unit* units,unsigned count)
{
    if(!units||!count||count>SPU_VERIFIED_LEAF_MAX-s_verified_leaf_count)return 0;
    const spu_verified_image* v=NULL;
    for(unsigned k=0;k<s_verified_count;++k)
        if(s_verified_images[k].image==image)v=&s_verified_images[k];
    if(!v)return 0;
    for(unsigned k=0;k<count;++k) {
        const spu_verified_leaf_unit* u=&units[k];
        if(!u->func||!spu_verified_leaf_bytes(v,u->start,u->end)||
            !spu_lookup_exact(u->start,image))return 0;
        for(unsigned j=0;j<k;++j)if(units[j].start==u->start)return 0;
        for(uint32_t n=s_verified_leaf_head[u->start>>2];n;n=s_verified_leaf[n-1].next)
            if(s_verified_leaf[n-1].image==image)return 0;
    }
    for(unsigned k=0;k<count;++k) {
        const spu_verified_leaf_unit* u=&units[k];unsigned at=s_verified_leaf_count++;
        s_verified_leaf[at]=(spu_verified_leaf){u->start,u->end,
            s_verified_leaf_head[u->start>>2],v->policy,image,
            spu_verified_leaf_bytes(v,u->start,u->end),u->func};
        s_verified_leaf_head[u->start>>2]=at+1;
    }
    return 1;
}
/* Native execution can retain status0; only an active owner may admit it. */
static int spu_verified_leaf_eligible(const spu_context* c)
{
    return c && c->policy_mode && c->ls==c->ls_store &&
        (c->status==SPU_STATUS_RUNNING ||
         (c->status==0 && c->region_dispatch_valid && c->region_dispatch_depth==c->host_depth)) &&
        !(c->int_enable && (c->event_status&c->event_mask)) && !c->irq_saved && !c->irq_frame;
}
/* Raw blocks may not execute through an owning native caller continuation. */
static int spu_verified_leaf_scope(const spu_context* c,const spu_verified_leaf* u)
{
    if(!c->region_dispatch_valid||!c->region_has_return||
       c->region_dispatch_depth!=c->host_depth||c->region_return_pc!=c->drain_ret_pc)return 0;
    return !(c->region_return_pc>=u->start && c->region_return_pc<u->end);
}
static spu_fn spu_verified_leaf_lookup(const spu_context* c,uint32_t pc,int* covered)
{
    *covered=0;
    if(pc>=SPU_LS_SIZE||(pc&3u)||!spu_verified_leaf_eligible(c))return NULL;
    spu_fn result=NULL;
    const spu_verified_leaf* selected=NULL;
    for(uint32_t n=s_verified_leaf_head[pc>>2];n;n=s_verified_leaf[n-1].next) {
        const spu_verified_leaf* u=&s_verified_leaf[n-1];
        if(c->image_id!=u->policy||!spu_verified_leaf_scope(c,u))continue;
        if(memcmp(c->ls+u->start,u->expected,u->end-u->start))continue;
        *covered=1; /* misses retain the original legacy/module resolver */
        if(result)return NULL; /* ambiguity: never choose the first translation */
        result=u->fn;selected=u;
    }
    static SPU_THREAD_LOCAL int reported;
    if(result && !reported) {
        reported=1;
        if(getenv("SPU_VERIFIED_LEAF_DIAGNOSTICS"))
            fprintf(stderr,"[spu-leaf] lookup image=%d pc=%05X bytes=%u\n",
                selected->image,pc,selected->end-selected->start);
    }
    return result;
}
/* Generated indirect C calls already own a real continuation. Publish it
 * around the ORIGINAL dispatcher, preserving every service/IRQ/owner hook. */
void spu_verified_leaf_indirect_call(spu_context* c,uint32_t return_pc)
{
    static SPU_THREAD_LOCAL int diagnostic=-1;
    static SPU_THREAD_LOCAL unsigned reports;
    if(diagnostic<0)diagnostic=getenv("SPU_VERIFIED_LEAF_DIAGNOSTICS")!=NULL;
    if(diagnostic && reports<8) {
        ++reports;
        uint32_t pc=(uint32_t)c->pc&0x3fffcu;
        fprintf(stderr,"[spu-leaf-call] pc=%05X unit=%u image=%d state=%u enabled=%d pending=%u saved=%d frame=%d depth=%u return=%05X mode=%d\n",
            pc,s_verified_leaf_head[pc>>2]!=0,c->image_id,c->status,c->int_enable,
            c->event_status&c->event_mask,c->irq_saved,c->irq_frame!=0,c->host_depth,
            return_pc,spu_verified_leaf_mode());
    }
    if(!spu_verified_leaf_mode()||!spu_region_scope_on()||!c->host_depth||
        return_pc>=SPU_LS_SIZE||(return_pc&3u)) {
        spu_indirect_branch(c);return;
    }
    uint32_t outer_return=c->drain_ret_pc;
    c->drain_ret_pc=return_pc;
    spu_region_dispatch_invoke(c,spu_indirect_branch,1,return_pc);
    c->region_dispatch_valid=0;
    c->drain_ret_pc=outer_return;
}
int spu_verified_leaf_enter(const spu_context* c,int image,uint32_t start,uint32_t end)
{
    if(!spu_verified_leaf_mode()||start>=SPU_LS_SIZE||(start&3u)||
        !spu_verified_leaf_eligible(c))return 0;
    for(uint32_t n=s_verified_leaf_head[start>>2];n;n=s_verified_leaf[n-1].next) {
        const spu_verified_leaf* u=&s_verified_leaf[n-1];
        if(u->image==image && u->policy==c->image_id && u->end==end) {
            int covered;
            return spu_verified_leaf_lookup(c,start,&covered)==u->fn;
        }
    }
    return 0;
}

/* Apply to every legacy resolver exit, including authoritative resident
 * owners. A guarded image outside its verified span must not reject and then
 * be selected repeatedly through a legacy ownership binding. */
static spu_lifted_fn spu_verified_filter_legacy(uint32_t lsa, spu_fn fn)
{
    if (fn && s_verified_count)
        for (unsigned i = 0; i < s_verified_count; ++i)
            if (fn == spu_lookup_exact(lsa, s_verified_images[i].image)) return NULL;
    return (spu_lifted_fn)fn;
}

/* Indirect dispatch resolves the same (address, image) pairs millions of
 * times a second. Each resolution walks the address's hash chain -- one entry
 * per image registered there, about thirty for a shared job-code buffer --
 * and the legacy filter walks it again per verified image. Memoize both
 * results per host thread. Registration only appends, so the registry and
 * verified-image counts are a complete generation. */
typedef struct { uint32_t addr, reg_gen, ver_gen; int image; spu_fn raw, filtered; } spu_lookup_memo;
static SPU_TLS spu_lookup_memo t_lookup_memo[512];
static const spu_lookup_memo* spu_lookup_memoized(uint32_t addr, int image)
{
    spu_lookup_memo* m = &t_lookup_memo[((addr >> 2) ^ ((uint32_t)image * 0x9E3779B1u)) & 511u];
    const uint32_t reg_gen = s_registry_count + 1, ver_gen = s_verified_count;
    if (m->reg_gen != reg_gen || m->ver_gen != ver_gen || m->addr != addr || m->image != image) {
        m->addr = addr; m->image = image; m->reg_gen = reg_gen; m->ver_gen = ver_gen;
        m->raw = spu_lookup(addr, image);
        m->filtered = (spu_fn)spu_verified_filter_legacy(addr, m->raw);
    }
    return m;
}

/* Shared by indirect dispatch and interpreter rejoin. A bounded resident
 * code owner is authoritative even if it has no lift at this LSA: falling
 * through would execute stale code registered under another image. Task and
 * unbounded overlay misses retain their existing primary-image fallback. */
static int spu_overlay_resident_verified(spu_context* ctx, unsigned slot);
static spu_lifted_fn spu_lifted_lookup_full(const spu_context* ctx, uint32_t lsa)
{
    if (!ctx) return spu_verified_filter_legacy(lsa, spu_lookup(lsa, 0));
    if(s_verified_leaf_count && spu_verified_leaf_mode()) {
        int covered;spu_fn fn=spu_verified_leaf_lookup(ctx,lsa,&covered);
        if(covered)return (spu_lifted_fn)fn;
    }
    if (s_verified_count) {
        int covered, image;
        spu_fn fn = spu_verified_lookup(ctx, lsa, &covered, &image);
        if (covered) return (spu_lifted_fn)fn;
    }
    for (unsigned slot = 0; slot < 4; ++slot)
        if (ctx->resident_code[slot].image_id &&
            lsa >= ctx->resident_code[slot].lsa &&
            lsa - ctx->resident_code[slot].lsa < ctx->resident_code[slot].size) {
            /* A region registered with its code bytes owns its span even when
             * unverified: other images' functions there would be stale. */
            if (ctx->resident_code[slot].verify_state &&
                !spu_overlay_resident_verified((spu_context*)ctx, slot)) return NULL;
            return (spu_lifted_fn)spu_lookup_memoized(lsa, ctx->resident_code[slot].image_id)->filtered;
        }
    const spu_lookup_memo* m = NULL;
    if (ctx->resident_task) m = spu_lookup_memoized(lsa, ctx->resident_task);
    if ((!m || !m->raw) && ctx->resident_ovl) m = spu_lookup_memoized(lsa, ctx->resident_ovl);
    if (!m || !m->raw) m = spu_lookup_memoized(lsa, ctx->image_id);
    return (spu_lifted_fn)m->filtered;
}

/* ---- Swappable code overlays (see spu_context.resident_ovl) --------------
 * A title registers each runtime-streamed overlay's SOURCE content EA with
 * the image id its lifted functions were registered under. The MFC GET path
 * marks that overlay resident in the streaming context; dispatch retries a
 * primary-image miss against the resident overlay's registry. */
typedef struct { uint32_t src_ea; int image_id; uint8_t sig[16]; int has_sig; uint32_t span;
                 uint32_t load_lsa; unsigned code_count; spu_overlay_code_segment* code; } spu_ovl_src;
/* 6 FMOD codec/DSP overlays + up to 89 WWS job-code modules (all stream into
 * the same job code buffer at LS 0x4000, dispatched by content signature). */
#define SPU_OVL_SRC_MAX 128
static spu_ovl_src s_ovl_src[SPU_OVL_SRC_MAX];
static int s_ovl_src_count = 0;
/* Monotonic: published before any signature entry becomes visible through
 * s_ovl_src_count. A reader that acquired that count cannot miss the flag.
 * This lets EA-only registries reject unrelated GETs of every size. */
static atomic_int s_ovl_has_sig;

/* Every MFC GET is checked against the registered sources, and a job that
 * streams its data in small pieces issues thousands of GETs a frame against
 * up to SPU_OVL_SRC_MAX sources. A GET under 512 bytes can only match a
 * source by EA (signature entries need >= 512 bytes), so keep every
 * registered source EA in an insert-only open-addressed set and skip the
 * scan for a small GET whose EA was never registered.
 *
 * The set is a superset of the EA-keyed entries the scan can see: it has
 * four times as many slots as there can be sources (so an insert always
 * finds a slot, and a probe always reaches an empty one), nothing is ever
 * removed, and an EA is inserted before the source count that publishes its
 * entry is release-stored. spu_overlay_note_get acquire-loads the count
 * before probing, so any entry the scan would visit is already in the set. */
#define SPU_OVL_EA_SET 512u
static uint32_t s_ovl_ea_set[SPU_OVL_EA_SET];
static uint8_t s_ovl_ea_used[SPU_OVL_EA_SET];
static unsigned spu_ovl_ea_slot(uint32_t ea) { return (ea * 0x9E3779B1u) >> 23; }
static void spu_ovl_ea_add(uint32_t ea)
{
    for (unsigned i = spu_ovl_ea_slot(ea), n = 0; n < SPU_OVL_EA_SET; ++n, i = (i + 1) & (SPU_OVL_EA_SET - 1)) {
        if (__atomic_load_n(&s_ovl_ea_used[i], __ATOMIC_ACQUIRE)) {
            if (s_ovl_ea_set[i] == ea) return;
            continue;
        }
        s_ovl_ea_set[i] = ea;
        __atomic_store_n(&s_ovl_ea_used[i], 1, __ATOMIC_RELEASE);
        return;
    }
}
static int spu_ovl_ea_known(uint32_t ea)
{
    for (unsigned i = spu_ovl_ea_slot(ea), n = 0; n < SPU_OVL_EA_SET; ++n, i = (i + 1) & (SPU_OVL_EA_SET - 1)) {
        if (!__atomic_load_n(&s_ovl_ea_used[i], __ATOMIC_ACQUIRE)) return 0;
        if (s_ovl_ea_set[i] == ea) return 1;
    }
    return 1;   /* full (cannot happen): never filter */
}

/* The same for content signatures. A GET of 512 bytes or more was compared
 * against every signature source (16-byte memcmp each, up to
 * SPU_OVL_SRC_MAX), and most such GETs are data, not code. A signature can
 * only match when the GET's first 8 bytes equal the first 8 of some
 * registered signature, so keep those prefixes in an insert-only set, built
 * and published exactly like the EA set, and run the scan only when the
 * prefix is present (or the EA is registered). */
static uint64_t s_ovl_sig_set[SPU_OVL_EA_SET];
static uint8_t s_ovl_sig_used[SPU_OVL_EA_SET];
static unsigned spu_ovl_sig_slot(uint64_t prefix) { return (unsigned)((prefix * 0x9E3779B97F4A7C15ull) >> 55); }
static uint64_t spu_ovl_sig_prefix(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void spu_ovl_sig_add(const uint8_t sig[16])
{
    const uint64_t prefix = spu_ovl_sig_prefix(sig);
    for (unsigned i = spu_ovl_sig_slot(prefix), n = 0; n < SPU_OVL_EA_SET; ++n, i = (i + 1) & (SPU_OVL_EA_SET - 1)) {
        if (__atomic_load_n(&s_ovl_sig_used[i], __ATOMIC_ACQUIRE)) {
            if (s_ovl_sig_set[i] == prefix) return;
            continue;
        }
        s_ovl_sig_set[i] = prefix;
        __atomic_store_n(&s_ovl_sig_used[i], 1, __ATOMIC_RELEASE);
        return;
    }
}
static int spu_ovl_sig_known(const uint8_t* head)
{
    const uint64_t prefix = spu_ovl_sig_prefix(head);
    for (unsigned i = spu_ovl_sig_slot(prefix), n = 0; n < SPU_OVL_EA_SET; ++n, i = (i + 1) & (SPU_OVL_EA_SET - 1)) {
        if (!__atomic_load_n(&s_ovl_sig_used[i], __ATOMIC_ACQUIRE)) return 0;
        if (s_ovl_sig_set[i] == prefix) return 1;
    }
    return 1;   /* full (cannot happen): never filter */
}

void spu_overlay_register_source(uint32_t content_ea, int image_id)
{
    if (s_ovl_src_count < SPU_OVL_SRC_MAX) {
        spu_ovl_ea_add(content_ea);
        s_ovl_src[s_ovl_src_count].src_ea = content_ea;
        s_ovl_src[s_ovl_src_count].image_id = image_id;
        s_ovl_src[s_ovl_src_count].has_sig = 0;
        __atomic_store_n(&s_ovl_src_count, s_ovl_src_count + 1, __ATOMIC_RELEASE);
    }
}

/* Register a bounded code image that may coexist with other streamed images.
 * Its functions must be translated at the local-store addresses used by the title. */
void spu_overlay_register_region(uint32_t content_ea, uint32_t span, int image_id)
{
    if (!span || span > SPU_LS_SIZE || s_ovl_src_count >= SPU_OVL_SRC_MAX) return;
    spu_overlay_register_source(content_ea, image_id);
    s_ovl_src[s_ovl_src_count - 1].span = span;
}

/* Residency proves which load happened, not what the bytes are: the source EA
 * could hold different content than was lifted. Compare the lifted segments
 * once per load, at the first dispatch into the span, instead of at every
 * transfer. Any later GET into the span resets the slot to pending (contiguous
 * continuation) or clears it (anything else), see spu_overlay_note_get. */
enum { SPU_OVERLAY_PENDING = 1, SPU_OVERLAY_VERIFIED, SPU_OVERLAY_REJECTED };
#define SPU_OVERLAY_CODE_SEGMENTS 8u
int spu_overlay_register_verified_region(uint32_t content_ea, uint32_t load_lsa,
    uint32_t span, int image_id, const spu_overlay_code_segment* code, unsigned count)
{
    if (!span || load_lsa >= SPU_LS_SIZE || span > SPU_LS_SIZE - load_lsa || image_id <= 0 ||
        !code || !count || count > SPU_OVERLAY_CODE_SEGMENTS || s_ovl_src_count >= SPU_OVL_SRC_MAX)
        return spu_registry_trace_region(content_ea, load_lsa, span, image_id, count, 0,
            s_ovl_src_count >= SPU_OVL_SRC_MAX ? "capacity" : "invalid_input", 0);
    size_t total = 0;
    for (unsigned i = 0; i < count; ++i) {
        const spu_overlay_code_segment* c = &code[i];
        if (!c->bytes || !c->size || c->lsa < load_lsa || c->size > span ||
            c->lsa - load_lsa > span - c->size)
            return spu_registry_trace_region(content_ea, load_lsa, span, image_id, count, 0,
                                              "invalid_segment", 0);
        total += c->size;
    }
    spu_overlay_code_segment* copy = (spu_overlay_code_segment*)malloc(count * sizeof *copy + total);
    if (!copy)
        return spu_registry_trace_region(content_ea, load_lsa, span, image_id, count, 0,
                                          "allocation", 0);
    uint8_t* bytes = (uint8_t*)(copy + count);
    for (unsigned i = 0; i < count; ++i) {
        copy[i] = code[i];
        memcpy(bytes, code[i].bytes, code[i].size);
        copy[i].bytes = bytes;
        bytes += code[i].size;
    }
    int duplicate = 0;
    if (spu_registry_trace_on())
        for (int i = 0; i < s_ovl_src_count; i++)
            if (s_ovl_src[i].src_ea == content_ea && s_ovl_src[i].load_lsa == load_lsa &&
                s_ovl_src[i].span == span && s_ovl_src[i].image_id == image_id) {
                duplicate = 1;
                break;
            }
    spu_overlay_register_region(content_ea, span, image_id);
    spu_ovl_src* o = &s_ovl_src[s_ovl_src_count - 1];
    o->load_lsa = load_lsa; o->code = copy; o->code_count = count;
    return spu_registry_trace_region(content_ea, load_lsa, span, image_id, count, 1, "none", duplicate);
}

/* Opt-in diagnostics. SPU_OVERLAY_RESIDENCY_SHADOW=1 re-compares on every
 * residency dispatch and counts disagreements (a disagreement also rejects,
 * so shadow mode never runs mismatched code). SPU_OVERLAY_RESIDENCY_STATS=1
 * prints the counters at most every two seconds. */
static atomic_ullong s_ovl_res_loads, s_ovl_res_checks, s_ovl_res_rejects,
    s_ovl_res_dispatches, s_ovl_res_refused, s_ovl_res_shadow, s_ovl_res_shadow_bad;
static int spu_overlay_residency_option(const char* name)
{
    const char* e = getenv(name);
    return e && !strcmp(e, "1");
}
static int spu_overlay_residency_shadow(void)
{
    static int on = -1;
    if (on < 0) on = spu_overlay_residency_option("SPU_OVERLAY_RESIDENCY_SHADOW");
    return on;
}
static void spu_overlay_residency_print(void)
{
    fprintf(stderr, "[spu overlay residency] loads=%llu checks=%llu rejects=%llu dispatches=%llu"
            " refused=%llu shadow_checks=%llu shadow_mismatches=%llu\n",
            atomic_load(&s_ovl_res_loads), atomic_load(&s_ovl_res_checks),
            atomic_load(&s_ovl_res_rejects), atomic_load(&s_ovl_res_dispatches),
            atomic_load(&s_ovl_res_refused), atomic_load(&s_ovl_res_shadow),
            atomic_load(&s_ovl_res_shadow_bad));
}
/* The residency counters are only ever printed by the statistics (and the
 * shadow check reports through them), so they are kept only while either is
 * on: incremented on every residency dispatch by every SPU thread, they kept
 * a cache line moving between cores that the dispatch path reads
 * (spu_context.h, spu_dispatch_gates). */
static int spu_overlay_residency_counting(void)
{
    int c = g_spu_dispatch_gates.ovl_stats;
    if (c < 0) {
        c = spu_overlay_residency_option("SPU_OVERLAY_RESIDENCY_STATS") ||
            spu_overlay_residency_option("SPU_OVERLAY_RESIDENCY_SHADOW");
        g_spu_dispatch_gates.ovl_stats = c;
    }
    return c;
}
static void spu_overlay_residency_stats(void)
{
    static int on = -1;
    if (on < 0) {
        on = spu_overlay_residency_option("SPU_OVERLAY_RESIDENCY_STATS");
        if (on) atexit(spu_overlay_residency_print);
    }
    if (!on) return;
    static atomic_ullong next_ms;
    extern unsigned long long ps3_ms_now(void);
    unsigned long long now = ps3_ms_now(), due = atomic_load_explicit(&next_ms, memory_order_relaxed);
    if (now < due || !atomic_compare_exchange_strong(&next_ms, &due, now + 2000)) return;
    spu_overlay_residency_print();
}
/* PS3_FTRACE job spans: the job running on this SPU thread, from its first
 * verified dispatch until the next job's or the end of the policy-module run
 * (spu_ft_job_end, called by the SPURS worker). */
static SPU_TLS struct { uint64_t t0; uint32_t spu, image; } t_ft_job;
static void spu_ft_job_begin(const spu_context* ctx, int image)
{
    const uint64_t now = ps3_ft_now();
    if (t_ft_job.image) ps3_ft_span(PS3_FT_SPU_JOB, t_ft_job.spu, t_ft_job.image, 0, t_ft_job.t0, now);
    t_ft_job.t0 = now; t_ft_job.spu = spu_ft_who(ctx); t_ft_job.image = (uint32_t)image;
}
void spu_ft_job_end(void)
{
    if (!t_ft_job.image) return;
    ps3_ft_span(PS3_FT_SPU_JOB, t_ft_job.spu, t_ft_job.image, 0, t_ft_job.t0, ps3_ft_now());
    t_ft_job.image = 0;
}
static int spu_overlay_code_matches(const spu_context* ctx, const spu_ovl_src* o)
{
    for (unsigned i = 0; i < o->code_count; ++i)
        if (memcmp(ctx->ls + o->code[i].lsa, o->code[i].bytes, o->code[i].size)) return 0;
    return 1;
}

static int spu_overlay_resident_verified(spu_context* ctx, unsigned slot)
{
    int* state = &ctx->resident_code[slot].verify_state;
    const spu_ovl_src* o = &s_ovl_src[ctx->resident_code[slot].source_index];
    const int counting = spu_overlay_residency_counting();
    if (*state == SPU_OVERLAY_PENDING) {
        if (counting) atomic_fetch_add_explicit(&s_ovl_res_checks, 1, memory_order_relaxed);
        *state = spu_overlay_code_matches(ctx, o) ? SPU_OVERLAY_VERIFIED : SPU_OVERLAY_REJECTED;
        if (*state == SPU_OVERLAY_VERIFIED && PS3_FT_ON())
            spu_ft_job_begin(ctx, ctx->resident_code[slot].image_id);
        if (*state == SPU_OVERLAY_REJECTED && counting)
            atomic_fetch_add_explicit(&s_ovl_res_rejects, 1, memory_order_relaxed);
    } else if (*state == SPU_OVERLAY_VERIFIED && spu_overlay_residency_shadow()) {
        atomic_fetch_add_explicit(&s_ovl_res_shadow, 1, memory_order_relaxed);
        if (!spu_overlay_code_matches(ctx, o)) {
            atomic_fetch_add_explicit(&s_ovl_res_shadow_bad, 1, memory_order_relaxed);
            *state = SPU_OVERLAY_REJECTED;
        }
    }
    const int ok = *state == SPU_OVERLAY_VERIFIED;
    if (counting) atomic_fetch_add_explicit(ok ? &s_ovl_res_dispatches : &s_ovl_res_refused, 1, memory_order_relaxed);
    spu_overlay_residency_stats();
    return ok;
}

/* Register one-way runtime entries that replace the guest call stack.
 * Matching the resolved function, not just its LS address, avoids affecting
 * unrelated overlays using the same address. Registration precedes execution. */
static struct { uint32_t entry; int image_id; } s_stack_reset[16];
unsigned g_spu_stack_reset_count;
void spu_register_stack_reset_entry(uint32_t entry, int image_id)
{
    unsigned n=__atomic_load_n(&g_spu_stack_reset_count,__ATOMIC_ACQUIRE);
    if (n < 16) {
        s_stack_reset[n].entry = entry & SPU_LS_MASK;
        s_stack_reset[n].image_id = image_id;
        __atomic_store_n(&g_spu_stack_reset_count,n+1,__ATOMIC_RELEASE);
        __atomic_store_n(&g_spu_dispatch_gates.stack_reset_count,n+1,__ATOMIC_RELEASE);
    }
}

#if defined(_MSC_VER)
static __declspec(noinline) void spu_check_stack_reset_scan(spu_context*, void (*)(spu_context*));
#else
static __attribute__((noinline, cold)) void spu_check_stack_reset_scan(spu_context*, void (*)(spu_context*));
#endif
/* Also called before direct trampoline transfers: generated calls can enter
 * a stack-switching routine without going through spu_indirect_branch. */
void spu_check_stack_reset(spu_context* ctx, void (*fn)(spu_context*))
{
    /* Runs on every drain transfer: test the registry before the
     * thread-local halt state, which is a function call on Darwin, and keep
     * the scan out of line so the common return needs no frame. */
    if (!spu_stack_reset_needed(ctx)) return;
    spu_check_stack_reset_scan(ctx, fn);
}

static void spu_check_stack_reset_scan(spu_context* ctx, void (*fn)(spu_context*))
{
    if (!s_spu_halt_armed) return;
    const unsigned count=__atomic_load_n(&g_spu_stack_reset_count,__ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < count; ++i)
        if (ctx->pc == s_stack_reset[i].entry &&
            fn == spu_lookup(ctx->pc, s_stack_reset[i].image_id)) {
            g_spu_trampoline_fn = 0;
            ctx->region_dispatch_valid=0;
            spu_interp_attr_unwind(), SPU_LONGJMP(s_spu_halt_env, 2);
        }
}

/* SPURS taskset TASK entries (see spu_context.resident_task). A taskset can hold
 * several tasks whose lifts share the SAME LS base -- the co-resident task-code
 * region -- so no LS address identifies which task owns it. The title registers
 * each task's ELF ENTRY point with the image id its functions were registered
 * under; spu_indirect_branch adopts that image the moment the policy branches
 * into the entry from outside the region. This is what lets each such task be
 * registered under its own real image id instead of the id-0 wildcard, so a
 * dormant co-resident task can no longer shadow the one the policy launched. */
#define SPU_TASK_ENTRY_MAX 16
static struct { uint32_t entry; int image_id; } s_task_entry[SPU_TASK_ENTRY_MAX];
static int s_task_entry_count = 0;
void spu_taskset_register_task_entry(uint32_t entry, int image_id)
{
    if (s_task_entry_count < SPU_TASK_ENTRY_MAX) {
        s_task_entry[s_task_entry_count].entry = entry & SPU_LS_MASK;
        s_task_entry[s_task_entry_count].image_id = image_id;
        s_task_entry_count++;
    }
}
static int spu_taskset_task_image(uint32_t entry)
{
    for (int i = 0; i < s_task_entry_count; i++)
        if (s_task_entry[i].entry == entry) return s_task_entry[i].image_id;
    return 0;
}
/* Resume PCs and even fresh entry PCs overlap between task ELFs. The
 * taskset policy's TaskInfo identifies which ELF it has actually loaded. */
static struct { uint32_t elf_ea; int image_id, policy_image_id; }
    s_task_elf[SPU_TASK_ENTRY_MAX];
static int s_task_elf_count;
void spu_taskset_register_task_elf(uint32_t elf_ea, int image_id, int policy_image_id)
{
    if (s_task_elf_count < SPU_TASK_ENTRY_MAX) {
        s_task_elf[s_task_elf_count].elf_ea = elf_ea & ~7u;
        s_task_elf[s_task_elf_count].image_id = image_id;
        s_task_elf[s_task_elf_count++].policy_image_id = policy_image_id;
    }
}
static int spu_taskset_resident_image(const spu_context* ctx)
{
    const uint8_t* p = ctx->ls + 0x2794; /* SpursTasksetContext.taskInfo.elf */
    uint32_t elf = (((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                    ((uint32_t)p[2] << 8) | p[3]) & ~7u;
    for (int i = 0; i < s_task_elf_count; ++i)
        if (s_task_elf[i].elf_ea == elf &&
            s_task_elf[i].policy_image_id == ctx->resident_ovl)
            return s_task_elf[i].image_id;
    return 0;
}
/* Lowest LS address of the shared task-code region: the taskset tasks all lift
 * at LS 0x3000 (below it is the SPURS kernel/policy/context, 0x290..0x2FFF). */
#define SPU_TASKSET_TASK_LO 0x3000u

/* Content-signature variant: FMOD COPIES codec overlays to the heap before
 * streaming them into the swap slot, so the source EA is unknowable ahead of
 * time -- match the first 16 bytes of the streamed content instead. */
void spu_overlay_register_sig(const uint8_t sig[16], int image_id)
{
    if (s_ovl_src_count < SPU_OVL_SRC_MAX) {
        s_ovl_src[s_ovl_src_count].src_ea = 0;
        s_ovl_src[s_ovl_src_count].image_id = image_id;
        memcpy(s_ovl_src[s_ovl_src_count].sig, sig, 16);
        s_ovl_src[s_ovl_src_count].has_sig = 1;
        spu_ovl_sig_add(sig);
        atomic_store_explicit(&s_ovl_has_sig, 1, memory_order_release);
        __atomic_store_n(&s_ovl_src_count, s_ovl_src_count + 1, __ATOMIC_RELEASE);
    }
}

/* Called from the MFC GET path after the copy: ls points at the JUST-COPIED
 * bytes. EA match first (exact, cheap), then content signature for sizeable
 * chunks (overlay bodies are >= 0x500 bytes). */
/* SPU_DUMP_OVL=<dir>[,<lsa>]: write out every distinct code body streamed into
 * LS <lsa> (default 0x5000, the job code buffer), so job bodies the title
 * keeps in its own data can be lifted. A body larger than one DMA arrives as
 * consecutive GETs (contiguous EA and LS); those are appended to the same
 * file. One file per source EA: ovl_<ea>.bin. */
static void spu_ovl_dump(spu_context* ctx, uint32_t ea, uint32_t lsa, const uint8_t* ls, uint32_t size)
{
    static int s_on = -1; static char s_dir[400]; static uint32_t s_lsa = 0x5000;
    if (s_on < 0) { const char* e = getenv("SPU_DUMP_OVL"); s_on = e && *e;
        if (s_on) { snprintf(s_dir, sizeof s_dir, "%s", e);
                    char* c = strchr(s_dir, ','); if (c) { *c = 0; s_lsa = (uint32_t)strtoul(c + 1, 0, 0); } } }
    if (!s_on) return;
    static uint32_t s_seen[256]; static unsigned s_n;
    static SPU_TLS uint32_t t_src, t_next_ea, t_next_lsa;
    FILE* f = NULL; char path[512];
    if (lsa == s_lsa && size >= 256) {
        for (unsigned i = 0; i < s_n; i++) if (s_seen[i] == ea) { t_src = 0; return; }
        if (s_n < 256) s_seen[s_n++] = ea;
        t_src = ea;
        snprintf(path, sizeof path, "%s/ovl_%08X.bin", s_dir, ea);
        f = fopen(path, "wb");
        fprintf(stderr, "[spu-ovl-dump] img=%d body ea=0x%08X size=%u -> %s\n", ctx->image_id, ea, size, path);
    } else if (t_src && ea == t_next_ea && lsa == t_next_lsa) {
        snprintf(path, sizeof path, "%s/ovl_%08X.bin", s_dir, t_src);
        f = fopen(path, "ab");
    } else { t_src = 0; return; }
    if (f) { fwrite(ls, 1, size, f); fclose(f); }
    t_next_ea = ea + size; t_next_lsa = lsa + size;
}

/* SPU_LOCKGUARD=<hex ea>: the word at that EA is a ticket lock (serving,next
 * halfwords). Log any SPU write that moves either halfword by anything other
 * than 0 or +1 -- a stale whole-line store rolling the lock back. `src` is the
 * new bytes for [ea, ea+size). */
void spu_lockguard_check(spu_context* ctx, uint32_t ea, const uint8_t* src, uint32_t size, const char* what)
{
    static int64_t s_g = -2;
    if (s_g == -2) { const char* e = getenv("SPU_LOCKGUARD"); s_g = e ? (int64_t)strtoul(e, 0, 16) : -1; }
    if (s_g < 0 || !vm_base) return;
    uint32_t g = (uint32_t)s_g;
    if (g < ea || g + 4 > ea + size) return;
    const uint8_t* o = vm_base + g; const uint8_t* n = src + (g - ea);
    unsigned os = (o[0] << 8) | o[1], on = (o[2] << 8) | o[3];
    unsigned ns = (n[0] << 8) | n[1], nn = (n[2] << 8) | n[3];
    int bad = !(ns == os || ns == ((os + 1) & 0xFFFF)) || !(nn == on || nn == ((on + 1) & 0xFFFF));
    if (bad) { static int c; if (PS3_LOG_FIRST(c, 32))
        fprintf(stderr, "[lockguard] %s img=%d pc=0x%05X ea=0x%08X size=%u: %04X/%04X -> %04X/%04X\n",
                what, ctx ? ctx->image_id : -1, ctx ? (unsigned)(ctx->pc & SPU_LS_MASK) : 0u,
                ea, size, os, on, ns, nn); }
}

/* ---- Dispatch cache (SPU_DISPATCH_CACHE=1, or =shadow) --------------------
 * Indirect dispatch resolves the same few targets millions of times a second,
 * and each resolution re-derives ownership: verified images, resident slots,
 * task and overlay registries. The answer only changes when one of its
 * inputs does, so remember it per host thread, keyed by everything the
 * resolver reads from the context, and drop it when the inputs move:
 *  - registrations (registry/verified counts and verified publication generation);
 *  - resident code slots: spu_overlay_note_get bumps the residency epoch on
 *    every slot change, as it is the only runtime writer of those slots;
 *  - verified-image bytes: a GET overlapping an image's code segments bumps
 *    that image's epoch. An entry records the sum of the epochs of every
 *    image whose range covers its target, so a GET that could change what
 *    the resolver compares invalidates it, whichever way the answer went.
 * Like residency (verify once per load), an SPU store into code is not
 * tracked. Misses are not cached. =shadow runs the full resolver on every
 * hit, counts disagreements and returns the full answer. */
typedef struct {
    spu_lifted_fn fn;
    uint32_t id, lsa, rgen, vgen, vregistration, residency, vsum; uint16_t vmask;
    int image, ovl, task; uint8_t flags;
} spu_dcache_ent;
typedef struct {
    uint32_t vepoch[SPU_VERIFIED_IMAGES];
    uint32_t vtotal;   /* bumped with any vepoch: the short dispatch entry's one epoch */
    spu_dcache_ent ent[512];
    /* SPU_DCACHE_MISS_STATS=1: this thread's lookups and misses by reason. */
    unsigned long long st_hits, st_miss[8], st_next_ms; unsigned st_thread;
    /* Residency epoch bumps by cause: a GET over resident code from another
     * source (slot cleared), a GET re-delivering a slot's own bytes
     * (re-verify), a load into a slot that held the same image from the same
     * source (same reload), and a load of other code (new). */
    unsigned long long st_res[4];
} spu_dcache_tls;
/* Why a lookup missed, in the order the entry is tested: the slot was empty;
 * it holds another target or context lifetime (conflict); the same target
 * under another image/overlay/task/mode; a registry or verified-image
 * registration changed; only the residency epoch moved; only a verified
 * image's GET epoch moved; and resolutions that are not cached at all. */
enum { DCM_EMPTY, DCM_CONFLICT, DCM_CONTEXT, DCM_REGISTRY, DCM_RESIDENCY, DCM_VEPOCH, DCM_UNCACHED, DCM_N };
static const char* const s_dcm_name[DCM_N] = { "empty", "conflict", "context", "registry",
                                               "residency", "vepoch", "uncached" };
static SPU_TLS spu_dcache_tls t_dcache;   /* one TLS object: Darwin TLV access is a call */
static atomic_ullong s_dcache_hits, s_dcache_misses, s_dcache_shadow_bad;
static uint32_t s_dcache_next_id;
static int spu_dcache_mode(void)
{
    const int g = g_spu_dispatch_gates.dcache_mode;
    if (g >= 0) return g;
    static atomic_int mode;
    int m = atomic_load_explicit(&mode, memory_order_relaxed);
    if (!m) {
        const char* e = getenv("SPU_DISPATCH_CACHE");
        m = !e ? 1 : !strcmp(e, "1") ? 2 : !strcmp(e, "shadow") ? 3 : 1;
        atomic_store_explicit(&mode, m, memory_order_relaxed);
    }
    g_spu_dispatch_gates.dcache_mode = m - 1;
    return m - 1;   /* 0 off, 1 on, 2 shadow */
}
static void spu_dcache_note_get(uint32_t lsa, uint32_t size)
{
    /* Every MFC GET lands here; almost none touch verified code. */
    if (!spu_verified_cover_any(lsa, size) || !spu_dcache_mode()) return;
    spu_dcache_tls* t = &t_dcache;
    for (unsigned i = 0; i < s_verified_count; ++i) {
        const spu_verified_image* v = &s_verified_images[i];
        if (lsa >= v->hi || lsa + size <= v->lo) continue;
        for (unsigned j = 0; j < v->count; ++j)
            if (lsa < v->segments[j].lsa + v->segments[j].size && lsa + size > v->segments[j].lsa) {
                t->vepoch[i]++;
                t->vtotal++;
                break;
            }
    }
}
/* Per context, not per thread: a context's resident code is what its cached
 * resolutions depend on, whichever thread changed it. */
static void spu_dcache_residency_changed(spu_context* ctx) { ctx->dcache_residency++; }
static int spu_dcache_miss_stats(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("SPU_DCACHE_MISS_STATS"); on = e && !strcmp(e, "1"); }
    return on;
}
/* Cumulative counts, one line per thread at most once a second (checked every
 * 4096 lookups), tagged with a thread number, the SPU the thread serves as a
 * SPURS worker (-1 otherwise) and a millisecond clock. Shares stay per thread,
 * so the counting itself never bounces a cache line between SPU threads. */
static atomic_uint s_dcache_stat_threads;
static void spu_dcache_miss_report(spu_dcache_tls* t)
{
    unsigned long long miss = 0;
    for (int i = 0; i < DCM_N; ++i) miss += t->st_miss[i];
    const unsigned long long n = t->st_hits + miss;
    if (n & 4095u) return;
    const unsigned long long now = GetTickCount64();
    if (now < t->st_next_ms) return;
    t->st_next_ms = now + 1000;
    if (!t->st_thread) t->st_thread = atomic_fetch_add(&s_dcache_stat_threads, 1u) + 1u;
    char line[640]; int k = snprintf(line, sizeof line, "[spu-dcache-miss] t_ms=%llu thread=%u spu=%d lookups=%llu hits=%llu",
                                     now, t->st_thread, t_ft_spu, n, t->st_hits);
    for (int i = 0; i < DCM_N && k > 0 && k < (int)sizeof line; ++i)
        k += snprintf(line + k, sizeof line - (size_t)k, " %s=%llu", s_dcm_name[i], t->st_miss[i]);
    if (k > 0 && k < (int)sizeof line)
        snprintf(line + k, sizeof line - (size_t)k, " | residency bumps: cleared=%llu reverify=%llu same_reload=%llu new=%llu",
                 t->st_res[0], t->st_res[1], t->st_res[2], t->st_res[3]);
    fprintf(stderr, "%s\n", line);
}
static void spu_dcache_stats(void)
{
    const unsigned long long n = atomic_fetch_add_explicit(&s_dcache_hits, 0, memory_order_relaxed) +
                                 atomic_load_explicit(&s_dcache_misses, memory_order_relaxed);
    if ((n & ((1ull << 24) - 1)) == 0 && n)
        fprintf(stderr, "[spu-dcache] hits=%llu misses=%llu shadow_mismatches=%llu\n",
                atomic_load(&s_dcache_hits), atomic_load(&s_dcache_misses), atomic_load(&s_dcache_shadow_bad));
}
/* Range coverage depends only on the LSA and immutable registration snapshot.
 * Keep all overlapping bounding spans: a DMA into a later segment can change
 * the owner at this LSA even when it does not touch the current owner's code. */
static uint16_t spu_dcache_coverage_mask(uint32_t lsa, unsigned count)
{
    uint16_t mask=0;
    for(unsigned i=0;i<count;++i)
        if(lsa>=s_verified_images[i].lo && lsa<s_verified_images[i].hi)
            mask|=(uint16_t)(1u<<i);
    return mask;
}
static uint32_t spu_dcache_epoch_sum(const spu_dcache_tls* t,uint16_t mask)
{
    uint32_t sum=0;
    for(unsigned i=0;mask;++i,mask>>=1)
        if(mask&1u)sum+=t->vepoch[i];
    return sum;
}
spu_lifted_fn spu_lifted_lookup(const spu_context* ctx, uint32_t lsa)
{
    const int mode = spu_dcache_mode();
    if (!mode || !ctx || (s_verified_leaf_count && spu_verified_leaf_mode()) || spu_overlay_residency_shadow())
        return spu_lifted_lookup_full(ctx, lsa);
    spu_context* c = (spu_context*)ctx;
    uint32_t id = c->dcache_id;   /* 0 after spu_context_init: a fresh lifetime takes a fresh id */
    if (!id) {
        do id = __atomic_add_fetch(&s_dcache_next_id, 1, __ATOMIC_RELAXED); while (!id);
        c->dcache_id = id;
    }
    /* Read before the resolver walks the registries: an entry is never keyed
     * by a count newer than the registry it saw. */
    const uint32_t rgen = __atomic_load_n(&s_registry_count, __ATOMIC_ACQUIRE);
    const uint32_t vregistration=__atomic_load_n(&s_verified_generation,__ATOMIC_ACQUIRE);
    if(vregistration&1u)return spu_lifted_lookup_full(ctx,lsa);
    const uint32_t vgen = __atomic_load_n(&s_verified_count, __ATOMIC_ACQUIRE);
    if(__atomic_load_n(&s_verified_generation,__ATOMIC_ACQUIRE)!=vregistration)
        return spu_lifted_lookup_full(ctx,lsa);
    spu_dcache_tls* t = &t_dcache;
    const uint8_t flags = (uint8_t)((ctx->policy_mode ? 1 : 0) | (ctx->ls != ctx->ls_store ? 2 : 0));
    spu_dcache_ent* e = &t->ent[(((lsa >> 2) ^ id) * 0x9E3779B1u) >> 23];
    const uint16_t vmask=e->fn && e->lsa==lsa && e->vgen==vgen &&
        e->vregistration==vregistration ? e->vmask : spu_dcache_coverage_mask(lsa,vgen);
    uint32_t vsum=spu_dcache_epoch_sum(t,vmask);
    if (e->fn && e->id == id && e->lsa == lsa && e->image == ctx->image_id &&
        e->ovl == ctx->resident_ovl && e->task == ctx->resident_task && e->flags == flags &&
        e->rgen == rgen && e->vgen == vgen &&
        e->vregistration==vregistration &&
        e->residency == c->dcache_residency && e->vmask == vmask && e->vsum == vsum &&
        __atomic_load_n(&s_verified_generation,__ATOMIC_ACQUIRE)==vregistration) {
        if (spu_dcache_miss_stats()) { t->st_hits++; spu_dcache_miss_report(t); }
        if (mode == 2) {
            atomic_fetch_add_explicit(&s_dcache_hits, 1, memory_order_relaxed);
            spu_lifted_fn full = spu_lifted_lookup_full(ctx, lsa);
            if (full != e->fn) {
                const unsigned long long bad = atomic_fetch_add(&s_dcache_shadow_bad, 1);
                if (bad < 16)
                    fprintf(stderr, "[spu-dcache] shadow mismatch img=%d ovl=%d task=%d lsa=0x%05X cached=%p full=%p\n",
                            ctx->image_id, ctx->resident_ovl, ctx->resident_task, lsa, (void*)e->fn, (void*)full);
                e->fn = NULL;
                return full;
            }
            spu_dcache_stats();
        }
        return e->fn;
    }
    if (mode == 2) {   /* shared counters only in shadow mode: they would bounce between SPU threads */
        atomic_fetch_add_explicit(&s_dcache_misses, 1, memory_order_relaxed);
        spu_dcache_stats();
    }
    int why = -1;
    if (spu_dcache_miss_stats()) {
        why = !e->fn ? DCM_EMPTY
            : (e->id != id || e->lsa != lsa) ? DCM_CONFLICT
            : (e->image != ctx->image_id || e->ovl != ctx->resident_ovl ||
               e->task != ctx->resident_task || e->flags != flags) ? DCM_CONTEXT
            : (e->rgen != rgen || e->vgen != vgen || e->vregistration != vregistration) ? DCM_REGISTRY
            : e->residency != c->dcache_residency ? DCM_RESIDENCY
            : DCM_VEPOCH;
    }
    /* The full resolver may verify a resident slot (pending -> verified);
     * read the epochs after it so the entry describes the state it saw. */
    spu_lifted_fn fn = spu_lifted_lookup_full(ctx, lsa);
    if (fn && __atomic_load_n(&s_verified_generation,__ATOMIC_ACQUIRE)==vregistration) {
        vsum=spu_dcache_epoch_sum(t,vmask);
        e->id = id; e->fn = fn; e->lsa = lsa; e->image = ctx->image_id;
        e->ovl = ctx->resident_ovl; e->task = ctx->resident_task; e->flags = flags;
        e->rgen = rgen; e->vgen = vgen; e->vregistration=vregistration;
        e->residency = c->dcache_residency; e->vmask = vmask; e->vsum = vsum;
    } else if (why >= 0) why = DCM_UNCACHED;
    if (why >= 0) { t->st_miss[why]++; spu_dcache_miss_report(t); }
    return fn;
}

/* ---- Short dispatch entry (PS3RECOMP_SPU_IB_FAST=1, opt-in) ---------------
 * spu_indirect_branch runs, on every computed branch, call or return it is
 * handed: the interrupt-restore test, the policy-module service addresses,
 * the taskset residency rules, the dispatch cache's hash into its 512-entry
 * table and twelve-field compare, and the diagnostics after the lookup. A
 * title's job manager and its jobs cross that entry several times per job,
 * mostly to the same few targets. With the switch on, a dispatch that the
 * full entry answered plainly -- the resolver's own function, none of the
 * special cases -- is remembered in a small per-thread table keyed by
 * everything the full entry reads before it calls that function, and the
 * next dispatch of the same target under the same key calls it directly.
 *
 * The key is the dispatch cache's key (spu_lifted_lookup) with one change:
 * the per-image byte epochs are replaced by their running total, so a GET
 * into any verified image's code drops every entry on the thread instead of
 * the entries whose target that image covers. A hit therefore never
 * outlives a dispatch-cache hit for the same target. Beyond the cache's
 * key, the short entry is taken only when the full entry's other branches
 * cannot apply: no interrupt register file is saved on the context, no
 * taskset task entries or ELFs are registered (those rules read local store
 * on every dispatch), and the target is none of the reserved service
 * addresses. Targets the full entry resolved through a fallback (an overlay
 * signature match, a kernel/job-manager special case) are not recorded.
 *
 * Diagnostics the short entry does not run keep the full entry: the switch
 * is ignored while any name in spu_ib_fast_env is set (spu_context.h). */
enum { SPU_IBF_ENTRIES = 128 };
typedef struct {
    spu_lifted_fn fn;
    uint32_t lsa, id;
    int image, ovl, task;
    uint32_t flags, rgen, vgen, vreg, residency, vtotal;
} spu_ibf_ent;
static SPU_TLS spu_ibf_ent t_ibf[SPU_IBF_ENTRIES];
static inline int spu_ib_fast_on(void) { return g_spu_dispatch_gates.ib_fast > 0; }
static inline uint32_t spu_ibf_flags(const spu_context* ctx)
{
    return (ctx->policy_mode ? 1u : 0u) | (ctx->ls != ctx->ls_store ? 2u : 0u);
}
/* The full entry's branches the short entry cannot take are closed. */
static inline int spu_ibf_armed(const spu_context* ctx)
{
    return !ctx->irq_saved && !s_task_entry_count && !s_task_elf_count;
}
static inline spu_ibf_ent* spu_ibf_slot(uint32_t pc)
{
    return &t_ibf[(pc >> 2) & (SPU_IBF_ENTRIES - 1)];
}
/* The entry answers this dispatch: same target, same context lifetime, and
 * every input of the full entry unchanged since the entry was recorded. */
static inline int spu_ibf_hit(const spu_ibf_ent* e, const spu_context* ctx)
{
    return e->fn && e->lsa == ctx->pc && ctx->dcache_id && e->id == ctx->dcache_id &&
        e->image == ctx->image_id && e->ovl == ctx->resident_ovl && e->task == ctx->resident_task &&
        e->flags == spu_ibf_flags(ctx) && e->residency == ctx->dcache_residency &&
        e->vtotal == t_dcache.vtotal &&
        e->rgen == __atomic_load_n(&s_registry_count, __ATOMIC_ACQUIRE) &&
        e->vgen == __atomic_load_n(&s_verified_count, __ATOMIC_ACQUIRE) &&
        e->vreg == __atomic_load_n(&s_verified_generation, __ATOMIC_ACQUIRE);
}
/* The reserved addresses the full entry services itself (policy-module
 * kernel services, the taskset syscall, the planted job return). */
static inline int spu_ibf_reserved(uint32_t pc)
{
    return pc == SPURS_PM_EXIT_TO_KERNEL_LS || pc == SPURS_PM_SELECT_WORKLOAD_LS ||
           pc == SPURS_TASKSET_PM_SYSCALL_LS || pc == SPU_JOB_RETURN_LS;
}
/* Record a plain resolution. rgen/vgen/vreg were read before the resolver
 * ran (an entry is never keyed by a count newer than the registry it saw);
 * the residency and byte epochs are read after it, as the dispatch cache
 * does, since the resolver may itself verify a pending resident slot. */
static void spu_ibf_store(const spu_context* ctx, spu_lifted_fn fn, uint32_t pc,
                          uint32_t rgen, uint32_t vgen, uint32_t vreg)
{
    if (!fn || !ctx->dcache_id || ctx->pc != pc || (vreg & 1u) || spu_ibf_reserved(pc) ||
        __atomic_load_n(&s_verified_generation, __ATOMIC_ACQUIRE) != vreg)
        return;
    spu_ibf_ent* e = spu_ibf_slot(pc);
    e->fn = fn; e->lsa = pc; e->id = ctx->dcache_id;
    e->image = ctx->image_id; e->ovl = ctx->resident_ovl; e->task = ctx->resident_task;
    e->flags = spu_ibf_flags(ctx); e->rgen = rgen; e->vgen = vgen; e->vreg = vreg;
    e->residency = ctx->dcache_residency; e->vtotal = t_dcache.vtotal;
}

void spu_overlay_note_get(spu_context* ctx, uint32_t ea, const uint8_t* ls, uint32_t size)
{
    uint32_t lsa = (uint32_t)(ls - ctx->ls);
    spu_ovl_dump(ctx, ea, lsa, ls, size);
    spu_dcache_note_get(lsa, size);
    for (unsigned slot = 0; slot < 4; ++slot) {
        if (!ctx->resident_code[slot].image_id) continue;
        uint32_t base = ctx->resident_code[slot].lsa;
        uint32_t end = base + ctx->resident_code[slot].size;
        if (lsa < end && lsa + size > base) {
            if (lsa < base || ea != ctx->resident_code[slot].source_ea + (lsa - base)) {
                { static int s_log = -1; static atomic_int s_n;
                  if (s_log < 0) s_log = getenv("SPU_RESIDENCY_CLEAR_LOG") != NULL;
                  if (s_log && lsa != base && atomic_fetch_add(&s_n, 1) < 400)
                      fprintf(stderr, "[residency-clear] img=%d slot_img=%d base=0x%05X span=0x%X src=0x%08X <- get lsa=0x%05X size=0x%X ea=0x%08X pc=0x%05X\n",
                              ctx->image_id, ctx->resident_code[slot].image_id, base, ctx->resident_code[slot].size,
                              ctx->resident_code[slot].source_ea, lsa, size, ea, (unsigned)(ctx->pc & SPU_LS_MASK)); }
                ctx->resident_code[slot].image_id = 0;
                spu_dcache_residency_changed(ctx);
                if (spu_dcache_miss_stats()) t_dcache.st_res[0]++;
            }
            else if (ctx->resident_code[slot].verify_state) {
                ctx->resident_code[slot].verify_state = SPU_OVERLAY_PENDING;
                spu_dcache_residency_changed(ctx);
                if (spu_dcache_miss_stats()) t_dcache.st_res[1]++;
            }
        }
    }
    int nsrc = __atomic_load_n(&s_ovl_src_count, __ATOMIC_ACQUIRE);
    /* Invalidate destination code/residency above even for an unrelated EA.
     * Acquire count before the signature flag: if this snapshot contains a
     * signature, its earlier flag publication is visible. A racing future
     * signature can only force an unnecessary scan of the older snapshot. */
    if ((size < 512 || !atomic_load_explicit(&s_ovl_has_sig, memory_order_acquire) ||
         !spu_ovl_sig_known(ls)) && !spu_ovl_ea_known(ea)) return;
    for (int i = 0; i < nsrc; i++) {
        const spu_ovl_src* o = &s_ovl_src[i];
        int hit = o->has_sig ? (size >= 512 && memcmp(ls, o->sig, 16) == 0)
                             : (o->src_ea == ea);
        if (hit) {
            if (o->span) {
                if (lsa + o->span > SPU_LS_SIZE) return;
                /* Verified code was lifted for one load address. */
                if (o->code && lsa != o->load_lsa) continue;
                for (unsigned slot = 0; slot < 4; ++slot) {
                    if (ctx->resident_code[slot].image_id && ctx->resident_code[slot].lsa != lsa)
                        continue;
                    if (spu_dcache_miss_stats())
                        t_dcache.st_res[ctx->resident_code[slot].image_id == o->image_id &&
                                        ctx->resident_code[slot].source_ea == ea ? 2 : 3]++;
                    ctx->resident_code[slot].lsa = lsa;
                    ctx->resident_code[slot].size = o->span;
                    ctx->resident_code[slot].source_ea = ea;
                    ctx->resident_code[slot].image_id = o->image_id;
                    ctx->resident_code[slot].verify_state = o->code ? SPU_OVERLAY_PENDING : 0;
                    if (o->code && spu_overlay_residency_counting())
                        atomic_fetch_add_explicit(&s_ovl_res_loads, 1, memory_order_relaxed);
                    ctx->resident_code[slot].source_index = i;
                    spu_dcache_residency_changed(ctx);
                    return;
                }
                fprintf(stderr, "[spu-ovl] no free resident code span for image %d\n", o->image_id);
                return;
            }
            if (ctx->resident_ovl != o->image_id) {
                ctx->resident_ovl = o->image_id;
                { static int _n = 0; if (PS3_LOG_FIRST(_n, 32))
                    fprintf(stderr, "[spu-ovl] img=%d streamed overlay src=0x%08X "
                            "-> LS 0x%05X size=%u -> resident ovl image %d%s\n",
                            ctx->image_id, ea, (uint32_t)(ls - ctx->ls), size,
                            ctx->resident_ovl, o->has_sig ? " (sig match)" : ""); }
            }
            return;
        }
    }
}

/* Match a 16-byte module header against the registered content signatures.
 * Returns the overlay image id, or 0 if none. Used by the WWS job-code dispatch
 * path: the job manager streams a module into the code buffer via a DMA LIST
 * (per-element GETs the single-transfer note_get hook doesn't see as one >=512
 * chunk), so resident_ovl is set at branch-in time by matching the buffer head. */
int spu_overlay_match_sig(const uint8_t hdr[16])
{
    for (int i = 0; i < s_ovl_src_count; i++) {
        const spu_ovl_src* o = &s_ovl_src[i];
        if (o->has_sig && memcmp(hdr, o->sig, 16) == 0)
            return o->image_id;
    }
    return 0;
}

/* HLE of the taskset Policy Module's task-syscall entry (LS 0xA70). A SPURS task
 * (e.g. the cri_mpv task, image 22) reads syscallAddr from its SpursTasksetContext
 * (LS 0x27C4) and branches to it to perform a task syscall (EXIT/YIELD/WAIT/POLL).
 * The real kernel has the PM code resident at 0xA70; we don't, so we plant 0xA70 as
 * syscallAddr (in the cri dispatch) and INTERCEPT a branch to it here to HLE the
 * syscall. num = r3&0xF (0x10 bit = the "2" variant), args in r4. Adopted from the
 * JonathanDC64/ps3recomp fork (aaea4158) which uses this to run SPURS tasks clean. */
/* Write the event bits a PPU-side Set owed this wait object into guest memory,
 * at object+0x00 (events) and every object+0x30 slot (pendingRecv).
 *
 * Called from the WAIT_SIGNAL handler immediately before control returns to the
 * guest. Doing it at Set time loses a race: the guest reads object+0x30 the
 * instant it resumes, and a task that took the latched-wake path was never
 * parked for the Set to target. Here the guest demonstrably has not read yet.
 *
 * ponytail: fills all 16 slots rather than the one the guest picked -- the slot
 * index is derived from state we do not model, and a wrong slot delivers
 * nothing. Narrow it if a title ever cares which slot fired. */
static void spu_ef_deliver_owed(spu_context* ctx, uint32_t wobj)
{
    (void)ctx;
    static int s_od = -1;
    if (s_od < 0) s_od = getenv("SPURS_EF_OBJ_DELIVER") ? 1 : 0;
    if (!s_od || !wobj || !vm_base) return;
    extern uint16_t spu_ef_bits_take(uint32_t);
    uint16_t bits = spu_ef_bits_take(wobj);
    if (!bits) return;
    uint8_t* m = vm_base + wobj;
    m[0] = (uint8_t)(bits >> 8); m[1] = (uint8_t)bits;          /* +0x00 events */
    for (uint32_t s = 0; s < 16; s++) {                          /* +0x30 slots */
        m[0x30 + 2*s]     = (uint8_t)(bits >> 8);
        m[0x30 + 2*s + 1] = (uint8_t)bits;
    }
    { static int _n = 0; if (PS3_LOG_FIRST(_n, 8))
        fprintf(stderr, "[spu] delivered owed bits=0x%04X to object 0x%08X \n",
                (unsigned)bits, wobj); }
}

/* The cri task's EXIT count below, per task. */
static _Thread_local int s_exit_seen = 0;
/* An async task's host thread is about to run another task (spu_workload.c). */
void spu_spurs_task_thread_reset(void) { s_exit_seen = 0; }

void spu_spurs_taskset_syscall(spu_context* ctx)   /* non-static: also called by the pure interpreter (spu_interp.c) */
{
    uint32_t raw = ctx->gpr[3]._u32[0];
    uint32_t num = raw & 0x0F;
    /* SPU_SYSCALL_IMG=<n>: every syscall of image n, uncapped (the 24-line
     * budget is spent by FMOD's WAIT_SIGNAL loop long before a later task). */
    static int s_si = -2;
    if (s_si == -2) { const char* e = getenv("SPU_SYSCALL_IMG"); s_si = e ? atoi(e) : -1; }
    { static int _n = 0; if (PS3_LOG_FIRST(_n, 24) || ctx->image_id == s_si)
        fprintf(stderr, "[spu] SPURS taskset syscall num=%u (raw=0x%X args=0x%08X) image=%d link/r0=0x%05X wobj@2FDC=0x%02X%02X%02X%02X\n",
                num, raw, ctx->gpr[4]._u32[0], ctx->image_id, ctx->gpr[0]._u32[0] & SPU_LS_MASK,
                ctx->ls[0x2FDC], ctx->ls[0x2FDD], ctx->ls[0x2FDE], ctx->ls[0x2FDF]); }
    /* The task-API argument is passed in LOCAL STORE at 0x2FD0, not in r4: the
     * caller does shufb(arg,...) -> stqd 0x2FD0 and only then sets r3 = number
     * (see func_00026DE0 / func_000272AC in image 22). Logging r4 shows caller
     * leftovers and hides what the task actually asked for. */
    { static int s_sa = -1; if (s_sa < 0) s_sa = getenv("YDKJ_SYSCALL_ARG") ? 1 : 0;
      if (s_sa) { static int _n = 0; if (PS3_LOG_FIRST(_n, 40)) {
        const uint8_t* a = &ctx->ls[0x2FD0];
        fprintf(stderr, "[spu] syscall num=%u LS[0x2FD0]=%02X%02X%02X%02X %02X%02X%02X%02X"
                        " %02X%02X%02X%02X %02X%02X%02X%02X img=%d\n",
                num, a[0],a[1],a[2],a[3], a[4],a[5],a[6],a[7],
                a[8],a[9],a[10],a[11], a[12],a[13],a[14],a[15], ctx->image_id);
        fflush(stderr); } } }
    /* NOTE (YDKJ cri_mpv): the cri task's BOOTSTRAP (func_00003040) calls the
     * task-API syscall and EXPECTS IT TO RETURN, then branches to the real task
     * entry (0x3050). Halting on num=0 here kills the task at bootstrap before it
     * runs. So for image 22 we DON'T halt on num=0 -- we return so the bootstrap
     * continues to the decode entry. (A genuine end-of-task EXIT would re-enter and
     * spin; if that happens, gate a real halt after the task has done work.)
     * For non-cri images keep the fork's EXIT=halt semantics. Env YDKJ_CRI_EXIT_HALT
     * forces the old halt behaviour for comparison. */
    /* The cri bootstrap calls EXIT once and EXPECTS IT TO RETURN, then branches to
     * the real task entry -- so image 22 cannot halt on the first one. But a task
     * that has since done work and calls EXIT again means it: returning there makes
     * it re-enter and spin (observed: 6x num=0 from link 0x26E18 once the task is
     * woken). Honour the first call, halt on the rest. Each task runs on its own
     * host thread, so a thread-local count is per task (a reused pool thread
     * clears it between tasks: spu_spurs_task_thread_reset). */
    static int s_cri_exit_halt = -1;
    if (num == 0 && s_cri_exit_halt < 0) s_cri_exit_halt = getenv("YDKJ_CRI_EXIT_HALT") ? 1 : 0;
    if (num == 0 && ctx->image_id == 22 && !s_cri_exit_halt) {
        if (s_exit_seen++ == 0) { ctx->gpr[3]._u32[0] = 0; return; }   /* bootstrap */
        { static int _n = 0; if (PS3_LOG_FIRST(_n, 8))
            fprintf(stderr, "[spu] cri task EXIT #%d -- halting (was spinning)\n",
                    s_exit_seen); }
        ctx->status = SPU_STATUS_STOPPED_BY_STOP;
        spu_halt(ctx);
        return;
    }
    if (num == 0 && (ctx->image_id != 22 || s_cri_exit_halt)) {
        ctx->status = SPU_STATUS_STOPPED_BY_STOP;
        spu_halt(ctx);          /* longjmp out to spu_run_with_halt; post-run writes exit code */
        return;
    }
    /* WAIT_SIGNAL(2): REAL semantics (RPCS3 spursTasksetProcessSyscall) --
     * consume the task's bit in the guest taskset's `signalled` bitset, or
     * SLEEP this task's host thread until _cellSpursSendSignal /
     * cellSpursEventFlagSet delivers one (the FMOD mixer's flag-A wait path:
     * the task registers its wait slot in the flag struct with atomics, then
     * syscalls WAIT_SIGNAL; the PPU-side Set satisfies the slot and signals).
     * Returning "success" here without waiting made the task spin on empty
     * work state forever -- the LBP boot deadlock. taskset/taskId come from
     * the SpursTasksetContext this runtime planted at LS 0x2700. */
    if (num == 2) {
        uint32_t ts  = ((uint32_t)ctx->ls[0x27BC] << 24) | ((uint32_t)ctx->ls[0x27BD] << 16) |
                       ((uint32_t)ctx->ls[0x27BE] << 8)  |  (uint32_t)ctx->ls[0x27BF];
        uint32_t tid = ((uint32_t)ctx->ls[0x27D4] << 24) | ((uint32_t)ctx->ls[0x27D5] << 16) |
                       ((uint32_t)ctx->ls[0x27D6] << 8)  |  (uint32_t)ctx->ls[0x27D7];
        /* The guest names its wait OBJECT in the task-API argument at LS 0x2FD0
         * (low nibble is flags). It reads its received event bits from
         * object+0x30, so this is both who to wake and where to deliver. */
        uint32_t wobj = (((uint32_t)ctx->ls[0x2FDC] << 24) |
                         ((uint32_t)ctx->ls[0x2FDD] << 16) |
                         ((uint32_t)ctx->ls[0x2FDE] << 8)  |
                          (uint32_t)ctx->ls[0x2FDF]) & ~0xFu;
        /* SPURS_EF_SPU_REPLY=1 -- DIAGNOSTIC BISECT, NOT A FIX.
         *
         * The guest task is supposed to set its SPU->PPU flag (object+0x100)
         * when a work cycle completes; it never does, so the PPU blocks on that
         * flag forever and can never enqueue the next unit of work. That is a
         * cycle: we cannot see what the PPU would do next without breaking it.
         *
         * On RE-ENTRY to WAIT_SIGNAL for the same object the previous cycle has
         * finished, so set the flag on the task`s behalf and watch where the PPU
         * goes. This FABRICATES guest state -- the repo`s own history says faked
         * success is the most expensive kind of bug (see the unresolved-NID note
         * in ppu_hle.cpp), so it stays opt-in and must never become the default.
         * If the PPU advances, the answer is what the task must do to earn it. */
        { static int s_rp = -1;
          if (s_rp < 0) { const char* e = getenv("SPURS_EF_SPU_REPLY");
                          s_rp = e ? atoi(e) : 0; }   /* 2 = reply on EVERY entry */
          if (s_rp && wobj) {
              static uint32_t seen[8]; static int seen_n = 0;
              int again = 0;
              for (int i = 0; i < seen_n; i++) if (seen[i] == wobj) { again = 1; break; }
              if (s_rp >= 2) again = 1;   /* force: answer "would the PPU move at all?" */
              if (!again) { if (seen_n < 8) seen[seen_n++] = wobj; }
              else {
                  extern void spurs_ef_set_from_spu(uint32_t, uint16_t);
                  spurs_ef_set_from_spu(wobj + 0x100u, 1);
                  static int _n = 0;
                  if (PS3_LOG_FIRST(_n, 8))
                      fprintf(stderr, "[spu] SPU-REPLY: set flag 0x%08X for object "
                                      "0x%08X (cycle complete)\n", wobj + 0x100u, wobj);
              }
          } }

        if (ts) {
            extern int spu_taskset_wait_signal(uint32_t, uint32_t);
            /* Park = OS-level wait on this SPU's host thread. Under the lockstep
             * gate the thread HOLDS the global run token here; parking without
             * releasing it starves every other lifted SPU (observed: FMOD task 1
             * parks in WAIT_SIGNAL holding the token -> the mixer never runs
             * again -> the PPU audio pump blocks forever on flag 0x94F600). */
            /* Publish that this task is parked so a PPU-side event-flag Set can
             * reach it even though it registered no wait slot in the flag. */
            extern void spu_taskset_parked_add(uint32_t, uint32_t, uint32_t);
            extern void spu_taskset_parked_del(uint32_t, uint32_t);
            extern int spu_taskset_consume_wake(uint32_t);
            if (spu_taskset_consume_wake(ts)) {   /* a Set beat us to the park */
                spu_ef_deliver_owed(ctx, wobj);
                ctx->gpr[3]._u32[0] = 0;
                return;
            }
            yz_lockstep_block_begin(ctx);
            spu_taskset_parked_add(ts, tid, wobj);
            spu_taskset_wait_signal(ts, tid);
            spu_taskset_parked_del(ts, tid);
            yz_lockstep_block_end(ctx);
            spu_ef_deliver_owed(ctx, wobj);
        }
        ctx->gpr[3]._u32[0] = 0;
        return;
    }
    /* EXIT(0, cri bootstrap)/YIELD(1)/POLL(3)/RECV_WKL_FLAG(4):
     * report success and resume (return -> lifted caller continues at its link). */
    ctx->gpr[3]._u32[0] = 0;
}

/* ---------------------------------------------------------------------------
 * Micro-interpreter for RUNTIME-GENERATED stub code (SMC).
 *
 * The WWS jobmanager's interrupt handler GENERATES a register save/restore
 * stub above the static image (LS 0x3FEC0: a chain of stqd/lqd plus a `bi`
 * terminator, written at interrupt entry) and calls it. No lift can exist for
 * bytes that only come into being at runtime, so when the indirect dispatch
 * finds no registered function we interpret the LIVE LS bytes directly for
 * the small instruction set such stubs use, and exit back into lifted code at
 * the first branch (trampoline re-dispatch). Returns 1 if it executed to a
 * branch, 0 on an unknown opcode (caller falls through to BRANCH-TO-0). */
/* ---- Decoded-trace cache for the micro-interpreter -----------------------
 * The WWS job manager regenerates the same save/restore stub (a straight run
 * of quadword loads and stores ending in a branch) and calls it on every
 * interrupt: about 11k times a frame in MAG Training, at ~335 ns a call, most
 * of it re-decoding the same words. A trace caches the decode of one straight
 * run, from its entry to its first unconditional branch, together with the
 * words it was decoded from. An entry replays only while the live words still
 * equal that snapshot, and stops at the first store that lands inside the
 * run (the stub may rewrite itself), resuming the ordinary microstep at the
 * next instruction. Runs holding anything else (a conditional branch, an
 * instruction outside the set below) are remembered as uncacheable. Each op
 * does exactly what the corresponding case of spu_smc_microstep does; the
 * instruction-level observers (PC observer, original-work steps, a critical
 * arrival PC inside the run) need the ordinary path and get it.
 * PS3RECOMP_SPU_SMC_TRACE=0 turns the cache off. */
enum { SMC_OP_NONE, SMC_OP_STQD, SMC_OP_LQD, SMC_OP_STQA, SMC_OP_LQA, SMC_OP_STQR, SMC_OP_LQR,
       SMC_OP_XORI, SMC_OP_AI, SMC_OP_SF, SMC_OP_A, SMC_OP_IL, SMC_OP_ILHU, SMC_OP_IOHL, SMC_OP_ILA,
       SMC_OP_NOP, SMC_OP_BI_FAMILY, SMC_OP_BR_FAMILY };
typedef struct { uint8_t kind, rt, ra, rb; uint32_t w; } smc_op;
#define SMC_TRACE_MAX 256u
#define SMC_TRACE_WAYS 8u
typedef struct { uint32_t pc, n, state; uint8_t bytes[4 * SMC_TRACE_MAX]; smc_op ops[SMC_TRACE_MAX]; } smc_trace;
enum { SMC_TRACE_EMPTY, SMC_TRACE_REPLAY, SMC_TRACE_UNCACHEABLE };
typedef struct { smc_trace way[SMC_TRACE_WAYS]; unsigned next; } smc_trace_cache;
static SPU_THREAD_LOCAL smc_trace_cache* t_smc_trace;

/* Classify one word exactly as spu_smc_microstep's chain does, in its order.
 * Returns the op kind, SMC_OP_NONE for anything a trace cannot hold
 * (conditional branches included), or SMC_OP_BI/BR_FAMILY for a terminator. */
static int smc_trace_decode(uint32_t w, smc_op* o)
{
    const uint32_t op11 = w >> 21, op9 = w >> 23, op8 = w >> 24, op7 = w >> 25;
    o->w = w; o->rt = (uint8_t)(w & 0x7F); o->ra = (uint8_t)((w >> 7) & 0x7F); o->rb = (uint8_t)((w >> 14) & 0x7F);
    if (op11 == 0x1A8 || op11 == 0x1A9 || op11 == 0x1AA) return o->kind = SMC_OP_BI_FAMILY;
    if (op11 == 0x1AB) return o->kind = SMC_OP_NONE;                    /* bisled: conditional */
    if (op11 >= 0x128 && op11 <= 0x12B) return o->kind = SMC_OP_NONE;   /* biz..bihnz */
    if (op9 == 0x064 || op9 == 0x060 || op9 == 0x066 || op9 == 0x062) return o->kind = SMC_OP_BR_FAMILY;
    if (op9 == 0x040 || op9 == 0x042 || op9 == 0x044 || op9 == 0x046) return o->kind = SMC_OP_NONE;
    if (op8 == 0x24) return o->kind = SMC_OP_STQD;
    if (op8 == 0x34) return o->kind = SMC_OP_LQD;
    if (op9 == 0x041) return o->kind = SMC_OP_STQA;
    if (op9 == 0x061) return o->kind = SMC_OP_LQA;
    if (op9 == 0x047) return o->kind = SMC_OP_STQR;
    if (op9 == 0x067) return o->kind = SMC_OP_LQR;
    if (op8 == 0x44) return o->kind = SMC_OP_XORI;
    if (op8 == 0x1C) return o->kind = SMC_OP_AI;
    if (op11 == 0x040) return o->kind = SMC_OP_SF;
    if (op11 == 0x0C0) return o->kind = SMC_OP_A;
    if (op9 == 0x081) return o->kind = SMC_OP_IL;
    if (op9 == 0x082) return o->kind = SMC_OP_ILHU;
    if (op9 == 0x0C1) return o->kind = SMC_OP_IOHL;
    if (op7 == 0x21) return o->kind = SMC_OP_ILA;
    if (op11 == 0x201 || op11 == 0x001 || op11 == 0x002 || op11 == 0x003 ||
        op11 == 0x1AC || op7 == 0x08 || op7 == 0x09) return o->kind = SMC_OP_NOP;
    return o->kind = SMC_OP_NONE;
}

static int smc_trace_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_SPU_SMC_TRACE"); on = !(e && !strcmp(e, "0")); }
#if defined(PS3RECOMP_ORIGINAL_OBSERVER) && PS3RECOMP_ORIGINAL_OBSERVER
    return 0;   /* every microstep instruction is an original-work step */
#else
    return on && !spu_pc_observer_enabled();
#endif
}

static uint32_t smc_trace_word(const spu_context* ctx, uint32_t pc)
{
    return ((uint32_t)ctx->ls[pc] << 24) | ((uint32_t)ctx->ls[pc+1] << 16) |
           ((uint32_t)ctx->ls[pc+2] << 8) | ctx->ls[pc+3];
}

/* PS3RECOMP_SPU_SMC_TRACE_STATS=1: per thread, every 2^18 microstep entries,
 * how the cache served them (replayed, decoded anew, stopped at a store into
 * the run, uncacheable) and the time spent replaying vs in the ordinary
 * microstep. Off: one test of a cached flag per entry. */
static int smc_trace_stats_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_SPU_SMC_TRACE_STATS"); on = e && !strcmp(e, "1"); }
    return on;
}
static SPU_THREAD_LOCAL struct { uint64_t n[5], replay_ns, step_ns, entries; } t_smc_stats;
static void smc_trace_stat(int k) { if (smc_trace_stats_on()) t_smc_stats.n[k]++; }
static void smc_trace_stats_entry(spu_context* ctx, uint64_t replay_ns, uint64_t step_ns)
{
    t_smc_stats.replay_ns += replay_ns; t_smc_stats.step_ns += step_ns;
    if ((++t_smc_stats.entries & ((1u << 18) - 1u)) == 0)
        fprintf(stderr, "[spu-smc-trace] spu=%u entries=%llu replayed=%llu decoded=%llu stopped=%llu uncacheable=%llu off=%llu replay_ns=%llu microstep_ns=%llu\n",
                ctx->spu_id & 7u, (unsigned long long)t_smc_stats.entries, (unsigned long long)t_smc_stats.n[0],
                (unsigned long long)t_smc_stats.n[1], (unsigned long long)t_smc_stats.n[2],
                (unsigned long long)t_smc_stats.n[3], (unsigned long long)t_smc_stats.n[4],
                (unsigned long long)t_smc_stats.replay_ns, (unsigned long long)t_smc_stats.step_ns);
}

/* Find or build the trace for the run at pc. NULL: run the ordinary path. */
static const smc_trace* smc_trace_get(spu_context* ctx, uint32_t pc)
{
    smc_trace_cache* c = t_smc_trace;
    if (!c) {
        c = (smc_trace_cache*)calloc(1, sizeof *c);
        if (!c) return NULL;
        t_smc_trace = c;
    }
    /* Several variants of one entry can be live: a stub that toggles its own
     * words alternates between them. Each keeps its own way; a variant that
     * matches none is decoded into a free way or the oldest one. */
    for (unsigned i = 0; i < SMC_TRACE_WAYS; i++) {
        smc_trace* t = &c->way[i];
        if (t->state == SMC_TRACE_EMPTY || t->pc != pc) continue;
        if (pc + 4 * t->n <= SPU_LS_SIZE && !memcmp(ctx->ls + pc, t->bytes, 4 * t->n)) {
            smc_trace_stat(t->state == SMC_TRACE_REPLAY ? 0 : 3);
            return t->state == SMC_TRACE_REPLAY ? t : NULL;
        }
    }
    smc_trace_stat(1);
    smc_trace* t = NULL;
    for (unsigned i = 0; i < SMC_TRACE_WAYS && !t; i++)
        if (c->way[i].state == SMC_TRACE_EMPTY) t = &c->way[i];
    if (!t) { t = &c->way[c->next]; c->next = (c->next + 1) % SMC_TRACE_WAYS; }
    t->pc = pc; t->n = 0; t->state = SMC_TRACE_UNCACHEABLE;
    for (uint32_t a = pc; t->n < SMC_TRACE_MAX && a + 3 < SPU_LS_SIZE; a += 4) {
        const uint32_t w = smc_trace_word(ctx, a);
        smc_op* o = &t->ops[t->n];
        memcpy(t->bytes + 4 * t->n++, ctx->ls + a, 4);
        const int kind = smc_trace_decode(w, o);
        if (kind == SMC_OP_NONE) break;   /* stays uncacheable while these words hold */
        if (kind == SMC_OP_BI_FAMILY || kind == SMC_OP_BR_FAMILY) { t->state = SMC_TRACE_REPLAY; break; }
    }
    return t->state == SMC_TRACE_REPLAY ? t : NULL;
}

/* Replay a trace. 1: it reached its branch (as spu_smc_microstep returns 1).
 * 0: a store landed inside the run; ctx->pc is the next instruction. */
static int spu_smc_microstep_steps(spu_context* ctx);
static int smc_trace_replay(spu_context* ctx, const smc_trace* t)
{
    const uint32_t lo = t->pc, hi = t->pc + 4 * t->n;
#if defined(PS3RECOMP_CRITICAL_WRITE_AVAILABLE) || defined(PS3_CRITICAL_WRITE_IMPLEMENTATION)
    { const uint32_t arrive = __atomic_load_n(&ps3_critical_arrival_pc, __ATOMIC_RELAXED);
      if (arrive >= lo && arrive < hi) { ctx->pc = lo; return 0; } }
#endif
    uint32_t pc = lo;
    for (uint32_t i = 0; i < t->n; i++, pc += 4) {
        const smc_op* o = &t->ops[i];
        const uint32_t w = o->w, rt = o->rt, ra = o->ra, rb = o->rb;
        const int32_t i10 = (int32_t)(w << 8) >> 22;
        const int32_t i16 = (int32_t)(int16_t)((w >> 7) & 0xFFFF);
        uint32_t store = 0xFFFFFFFFu;
        switch (o->kind) {
        case SMC_OP_STQD: store = (ctx->gpr[ra]._u32[0] + ((uint32_t)i10 << 4)) & SPU_LS_MASK & ~15u;
                          spu_ls_write128(ctx, store, ctx->gpr[rt]); break;
        case SMC_OP_LQD:  ctx->gpr[rt] = spu_ls_read128(ctx, (ctx->gpr[ra]._u32[0] + ((uint32_t)i10 << 4)) & SPU_LS_MASK & ~15u); break;
        case SMC_OP_STQA: store = (((w >> 7) & 0xFFFF) << 2) & SPU_LS_MASK & ~15u;
                          spu_ls_write128(ctx, store, ctx->gpr[rt]); break;
        case SMC_OP_LQA:  ctx->gpr[rt] = spu_ls_read128(ctx, (((w >> 7) & 0xFFFF) << 2) & SPU_LS_MASK & ~15u); break;
        case SMC_OP_STQR: store = (pc + ((uint32_t)i16 << 2)) & SPU_LS_MASK & ~15u;
                          spu_ls_write128(ctx, store, ctx->gpr[rt]); break;
        case SMC_OP_LQR:  ctx->gpr[rt] = spu_ls_read128(ctx, (pc + ((uint32_t)i16 << 2)) & SPU_LS_MASK & ~15u); break;
        case SMC_OP_XORI: ctx->gpr[rt] = spu_xori(ctx->gpr[ra], i10); break;
        case SMC_OP_AI: { u128 r = ctx->gpr[ra];
                          for (int k = 0; k < 4; k++) r._u32[k] += (uint32_t)i10;
                          ctx->gpr[rt] = r; break; }
        case SMC_OP_SF:
        case SMC_OP_A:  { u128 x = ctx->gpr[ra], y = ctx->gpr[rb], r;
                          for (int k = 0; k < 4; k++)
                              r._u32[k] = o->kind == SMC_OP_SF ? y._u32[k] - x._u32[k] : x._u32[k] + y._u32[k];
                          ctx->gpr[rt] = r; break; }
        case SMC_OP_IL:   ctx->gpr[rt] = spu_splat_u32((uint32_t)i16); break;
        case SMC_OP_ILHU: ctx->gpr[rt] = spu_splat_u32(((w >> 7) & 0xFFFF) << 16); break;
        case SMC_OP_IOHL: { u128 r = ctx->gpr[rt];
                            for (int k = 0; k < 4; k++) r._u32[k] |= (w >> 7) & 0xFFFF;
                            ctx->gpr[rt] = r; break; }
        case SMC_OP_ILA:  ctx->gpr[rt] = spu_splat_u32((w >> 7) & 0x3FFFF); break;
        case SMC_OP_NOP:  break;
        case SMC_OP_BI_FAMILY: {
            const uint32_t op11 = w >> 21;
            if (w & 0x40000) ctx->int_enable = 1;
            else if (w & 0x80000) ctx->int_enable = 0;
            const uint32_t tgt = op11 == 0x1AA ? ctx->srr0 : ctx->gpr[ra]._u32[0];
            if (op11 == 0x1A9) ctx->gpr[rt] = spu_splat_u32(pc + 4);
            ctx->pc = tgt & SPU_LS_MASK & ~3u;
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1; }
        case SMC_OP_BR_FAMILY: {
            const uint32_t op9 = w >> 23;
            const uint32_t tgt = (op9 == 0x060 || op9 == 0x062) ? ((uint32_t)i16 << 2) : (pc + ((uint32_t)i16 << 2));
            if (op9 == 0x066 || op9 == 0x062) ctx->gpr[rt] = spu_splat_u32(pc + 4);
            ctx->pc = tgt & SPU_LS_MASK & ~3u;
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1; }
        default: ctx->pc = pc; return 0;
        }
        if (store < hi && store + 16 > lo) {
            /* The run rewrote itself. Words already executed do not matter;
             * stop only if a word still ahead now differs from the decode. */
            const uint32_t first = store > pc + 4 ? store : pc + 4, last = store + 16 < hi ? store + 16 : hi;
            if (first < last && memcmp(ctx->ls + first, t->bytes + (first - lo), last - first)) {
                smc_trace_stat(2);
                ctx->pc = pc + 4; return 0;
            }
        }
    }
    ctx->pc = pc;
    return 0;
}

static int spu_smc_microstep(spu_context* ctx)
{
    if (smc_trace_enabled()) {
        const int stats = smc_trace_stats_on();
        const uint64_t t0 = stats ? spu_host_ns() : 0;
        const smc_trace* t = smc_trace_get(ctx, ctx->pc & SPU_LS_MASK & ~3u);
        if (t && smc_trace_replay(ctx, t)) {
            if (stats) smc_trace_stats_entry(ctx, spu_host_ns() - t0, 0);
            return 1;
        }
        /* Not cached, or stopped at a store into the run: microstep on from
         * ctx->pc, which the replay left at its next instruction. */
        if (stats) {
            const uint64_t t1 = spu_host_ns();
            const int r = spu_smc_microstep_steps(ctx);
            smc_trace_stats_entry(ctx, t1 - t0, spu_host_ns() - t1);
            return r;
        }
    } else if (smc_trace_stats_on()) {
        smc_trace_stat(4);
        const uint64_t t1 = spu_host_ns();
        const int r = spu_smc_microstep_steps(ctx);
        smc_trace_stats_entry(ctx, 0, spu_host_ns() - t1);
        return r;
    }
    return spu_smc_microstep_steps(ctx);
}

/* The ordinary micro-interpreter: decode and run the live words. */
static int spu_smc_microstep_steps(spu_context* ctx)
{
    int observe = spu_pc_observer_enabled();
    uint32_t pc = ctx->pc & SPU_LS_MASK & ~3u;
    for (int steps = 0; steps < 4096; steps++) {
        ps3_critical_pc_arrive(ctx,pc,3);
        uint32_t w = ((uint32_t)ctx->ls[pc] << 24) | ((uint32_t)ctx->ls[pc+1] << 16) |
                     ((uint32_t)ctx->ls[pc+2] << 8) | ctx->ls[pc+3];
        uint32_t op11 = w >> 21, op9 = w >> 23, op8 = w >> 24, op7 = w >> 25;
        uint32_t rt = w & 0x7F, ra = (w >> 7) & 0x7F, rb = (w >> 14) & 0x7F;
        int32_t  i10 = (int32_t)(w << 8) >> 22;               /* bits 14-23 sext */
        int32_t  i16 = (int32_t)(int16_t)((w >> 7) & 0xFFFF);
        (void)rb;

        if (op11 == 0x1A8 || op11 == 0x1A9 || op11 == 0x1AA || op11 == 0x1AB) {
            PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe);
            /* bi / bisl / iret / bisled (+E/D interrupt bits) */
            if (op11 == 0x1AB &&                       /* bisled: only on event */
                (ctx->event_status & ctx->event_mask) == 0) { pc += 4; continue; }
            if (w & 0x40000) ctx->int_enable = 1;
            else if (w & 0x80000) ctx->int_enable = 0;
            uint32_t tgt = (op11 == 0x1AA) ? ctx->srr0
                                           : ctx->gpr[ra]._u32[0];
            if (op11 == 0x1A9 || op11 == 0x1AB)
                ctx->gpr[rt] = spu_splat_u32(pc + 4);
            ctx->pc = tgt & SPU_LS_MASK & ~3u;
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1;
        }
        if (op11 >= 0x128 && op11 <= 0x12B) {
            PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe);
            /* biz / binz / bihz / bihnz rt,ra (+E/D bits, taken-only) */
            uint32_t cv = ctx->gpr[rt]._u32[0];
            int taken;
            switch (op11) {
            case 0x128: taken = (cv == 0); break;                     /* biz  */
            case 0x129: taken = (cv != 0); break;                     /* binz */
            case 0x12A: taken = ((cv & 0xFFFF) == 0); break;          /* bihz */
            default:    taken = ((cv & 0xFFFF) != 0); break;          /* bihnz*/
            }
            if (!taken) { pc += 4; continue; }
            if (w & 0x40000) ctx->int_enable = 1;
            else if (w & 0x80000) ctx->int_enable = 0;
            ctx->pc = ctx->gpr[ra]._u32[0] & SPU_LS_MASK & ~3u;
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1;
        }
        if (op9 == 0x064 || op9 == 0x060 || op9 == 0x066 || op9 == 0x062) {
            PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe);
            /* br / bra / brsl / brasl */
            uint32_t tgt = (op9 == 0x060 || op9 == 0x062)
                         ? ((uint32_t)i16 << 2)
                         : (pc + ((uint32_t)i16 << 2));
            if (op9 == 0x066 || op9 == 0x062)
                ctx->gpr[rt] = spu_splat_u32(pc + 4);
            ctx->pc = tgt & SPU_LS_MASK & ~3u;
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1;
        }
        if (op9 == 0x040 || op9 == 0x042 || op9 == 0x044 || op9 == 0x046) {
            PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe);
            /* brz / brnz / brhz / brhnz rt,label (relative) */
            uint32_t cv = ctx->gpr[rt]._u32[0];
            int taken;
            switch (op9) {
            case 0x040: taken = (cv == 0); break;
            case 0x042: taken = (cv != 0); break;
            case 0x044: taken = ((cv & 0xFFFF) == 0); break;
            default:    taken = ((cv & 0xFFFF) != 0); break;
            }
            if (!taken) { pc += 4; continue; }
            ctx->pc = (pc + ((uint32_t)i16 << 2)) & SPU_LS_MASK & ~3u;
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1;
        }
        if (op8 == 0x24) {                                    /* stqd rt,i10(ra) */
            PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe);
            uint32_t a = (ctx->gpr[ra]._u32[0] + ((uint32_t)i10 << 4)) & SPU_LS_MASK & ~15u;
            spu_ls_write128(ctx, a, ctx->gpr[rt]);
            pc += 4; continue;
        }
        if (op8 == 0x34) {                                    /* lqd rt,i10(ra) */
            PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe);
            uint32_t a = (ctx->gpr[ra]._u32[0] + ((uint32_t)i10 << 4)) & SPU_LS_MASK & ~15u;
            ctx->gpr[rt] = spu_ls_read128(ctx, a);
            pc += 4; continue;
        }
        if (op9 == 0x041 || op9 == 0x061) {                   /* stqa / lqa (abs) */
            PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe);
            /* LSA = I16 << 2 (SPU ISA, RI16 form), as in spu_interp.c and
             * the lifter. */
            uint32_t a = (((w >> 7) & 0xFFFF) << 2) & SPU_LS_MASK & ~15u;
            if (op9 == 0x041) spu_ls_write128(ctx, a, ctx->gpr[rt]);
            else              ctx->gpr[rt] = spu_ls_read128(ctx, a);
            pc += 4; continue;
        }
        if (op9 == 0x047 || op9 == 0x067) {                   /* stqr / lqr (rel) */
            PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe);
            uint32_t a = (pc + ((uint32_t)i16 << 2)) & SPU_LS_MASK & ~15u;
            if (op9 == 0x047) spu_ls_write128(ctx, a, ctx->gpr[rt]);
            else              ctx->gpr[rt] = spu_ls_read128(ctx, a);
            pc += 4; continue;
        }
        if (op8 == 0x44) {                                    /* xori rt,ra,i10 */
            PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe);
            /* Runtime-generated job stubs toggle their own instruction words.
             * Use the signed RI10 immediate, just like statically lifted xori. */
            ctx->gpr[rt] = spu_xori(ctx->gpr[ra], i10);
            pc += 4; continue;
        }
        if (op8 == 0x1C) {                                    /* ai rt,ra,i10 */
            PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe);
            u128 r = ctx->gpr[ra];
            for (int k = 0; k < 4; k++) r._u32[k] += (uint32_t)i10;
            ctx->gpr[rt] = r; pc += 4; continue;
        }
        if (op11 == 0x040 || op11 == 0x0C0) {                 /* sf / a (word) */
            PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe);
            u128 x = ctx->gpr[ra], y = ctx->gpr[rb], r;
            for (int k = 0; k < 4; k++)
                r._u32[k] = (op11 == 0x040) ? y._u32[k] - x._u32[k]
                                            : x._u32[k] + y._u32[k];
            ctx->gpr[rt] = r; pc += 4; continue;
        }
        if (op9 == 0x081) { PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe); ctx->gpr[rt] = spu_splat_u32((uint32_t)i16); pc += 4; continue; }  /* il  */
        if (op9 == 0x082) { PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe); ctx->gpr[rt] = spu_splat_u32(((w >> 7) & 0xFFFF) << 16); pc += 4; continue; } /* ilhu */
        if (op9 == 0x0C1) { PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe); u128 r = ctx->gpr[rt];            /* iohl */
            for (int k = 0; k < 4; k++) r._u32[k] |= (w >> 7) & 0xFFFF;
            ctx->gpr[rt] = r; pc += 4; continue; }
        if (op7 == 0x21)  { PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe); ctx->gpr[rt] = spu_splat_u32((w >> 7) & 0x3FFFF); pc += 4; continue; } /* ila */
        if (op11 == 0x201 || op11 == 0x001) { PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe); pc += 4; continue; }  /* nop/lnop */
        if (op11 == 0x002 || op11 == 0x003) { PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe); pc += 4; continue; }  /* sync/dsync */
        /* Branch hints, all no-ops for execution: hbr is the 11-bit-opcode RR
         * form (0x1AC), hbra and hbrr are the 7-bit-opcode RI18 form (0x08,
         * 0x09) -- the same op7 group as ila (0x21) above, NOT op9. Testing
         * op9 here never matched either (hbrr 0x12033296 has op9 0x24), so a
         * runtime-generated stub carrying a branch hint decoded to UNKNOWN,
         * the microstep bailed, and the SPU fell into branch-to-0. */
        /* sagemono reached the same fix independently in #166, from a different
         * witness (hbrr 0x1200048C rather than 0x12033296). Same line, same
         * diagnosis, arrived at separately -- which is about as good as
         * corroboration gets for a decode bug. */
        if (op11 == 0x1AC || op7 == 0x08 || op7 == 0x09) { PS3_ORIGINAL_STEP(ctx,pc,PS3_ORIGINAL_MICROSTEP); spu_pc_observe_cached(ctx, pc, w, &observe); pc += 4; continue; } /* hbr/hbra/hbrr */

        /* Hand off to the real interpreter rather than giving up.
         *
         * This microstepper knows a dozen opcodes -- enough for the
         * runtime-generated stubs it was written for -- and spu_interp.c is a
         * full, selftested SPU interpreter that was already sitting here
         * unused on this path. Bailing on the first ordinary instruction is
         * strictly worse than running it.
         *
         * It matters for overlay code: a SPURS job policy module DMAs its job
         * bodies into local store and branches to them, so there is no lifted
         * body to find and the fallback IS the execution path. Guitar Hero
         * III`s job kernel dies here on an `ilh` at LS 0x6638 -- a perfectly
         * ordinary instruction the interpreter handles -- and with it the
         * decompression job it was running never completes. */
        { static int _n = 0;
          if (PS3_LOG_FIRST(_n, 8))
              fprintf(stderr, "[spu-smc] microstep img=%d pc=0x%05X word 0x%08X not in the"
                      " microstep set -- handing to the interpreter (steps=%d)\n",
                      ctx->image_id, pc, w, steps); }
        ctx->pc = pc;
        /* Stop at the drain's return point too: it sits mid-function, so it is
         * no lifted entry, and a job's return would otherwise run on through
         * the caller's code (GH3's song-freeze; see drain_ret_pc). */
        const uint32_t return_pc = ctx->drain_ret_pc;
        uint32_t result = spu_interp_run_until(ctx, pc, return_pc);
        /* A live interpreter rejoin is a transfer, not a host return. Nested
         * drains can repair an empty trampoline, but the top-level driver
         * otherwise ends the run before executing the lifted target.
         * An already-owning drain must retain its own host continuation;
         * stopped states and diagnostic exits keep their existing behavior. */
        if (ctx->image_id >= 0 && (ctx->status & SPU_STATUS_RUNNING) &&
            (!return_pc || (ctx->pc & SPU_LS_MASK) != return_pc) &&
            (spu_lifted_lookup(ctx, ctx->pc) || spu_native_window_target(ctx, ctx->pc))) {
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1;
        }
        return result ? 1 : 0;
    }
    { static int _n = 0; if (PS3_LOG_FIRST(_n, 4))
        fprintf(stderr, "[spu-smc] microstep img=%d runaway (4096 steps from 0x%05X)\n",
                ctx->image_id, ctx->pc & SPU_LS_MASK); }
    return 0;
}

#ifndef _WIN32
/* SPU_IBHIST=1: which indirect-branch targets reach the full resolver. Kind
 * bit 0: target == r0 (a return through the link register); bit 1: target ==
 * the innermost drain's return pc. Process-wide table, dumped every 2 s. */
#include <pthread.h>
typedef struct { uint32_t pc; int image, ovl, kind; uint64_t n; } spu_ibhist_ent;
static spu_ibhist_ent s_ibhist[4096];
static pthread_mutex_t s_ibhist_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t s_ibhist_total, s_ibhist_last_ns;
static int spu_ibhist_cmp(const void* a, const void* b)
{
    const uint64_t x = ((const spu_ibhist_ent*)a)->n, y = ((const spu_ibhist_ent*)b)->n;
    return x < y ? 1 : x > y ? -1 : 0;
}
static void spu_ibhist_note(const spu_context* ctx)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("SPU_IBHIST"); on = e && e[0] == '1'; }
    if (!on) return;
    const uint32_t pc = ctx->pc & SPU_LS_MASK;
    const int kind = (pc == (ctx->gpr[0]._u32[0] & SPU_LS_MASK)) | (pc == ctx->drain_ret_pc) << 1;
    const int ovl = ctx->resident_ovl;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t now = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
    pthread_mutex_lock(&s_ibhist_lock);
    unsigned h = ((pc >> 2) * 0x9E3779B1u ^ (unsigned)ctx->image_id * 31u ^ (unsigned)ovl * 7u ^ (unsigned)kind) & 4095u;
    for (unsigned i = 0; i < 4096; ++i, h = (h + 1) & 4095u) {
        spu_ibhist_ent* e = &s_ibhist[h];
        if (!e->n) { e->pc = pc; e->image = ctx->image_id; e->ovl = ovl; e->kind = kind; }
        if (e->pc == pc && e->image == ctx->image_id && e->ovl == ovl && e->kind == kind) { e->n++; break; }
    }
    s_ibhist_total++;
    if (!s_ibhist_last_ns) s_ibhist_last_ns = now;
    if (now - s_ibhist_last_ns >= 2000000000u) {
        static spu_ibhist_ent snap[4096];
        memcpy(snap, s_ibhist, sizeof snap);
        const uint64_t total = s_ibhist_total, dt = now - s_ibhist_last_ns;
        memset(s_ibhist, 0, sizeof s_ibhist); s_ibhist_total = 0; s_ibhist_last_ns = now;
        pthread_mutex_unlock(&s_ibhist_lock);
        qsort(snap, 4096, sizeof snap[0], spu_ibhist_cmp);
        fprintf(stderr, "[ibhist] t=%llu total/s=%llu top:", (unsigned long long)(now / 1000000u),
                (unsigned long long)(total * 1000000000u / dt));
        for (int i = 0; i < 32 && snap[i].n; ++i)
            fprintf(stderr, " img%d/ovl%d:%05X:k%d=%llu", snap[i].image, snap[i].ovl, snap[i].pc, snap[i].kind,
                    (unsigned long long)(snap[i].n * 1000000000u / dt));
        fprintf(stderr, "\n");
        return;
    }
    pthread_mutex_unlock(&s_ibhist_lock);
}
#else
static void spu_ibhist_note(const spu_context* ctx) { (void)ctx; }
#endif

static int spu_ib_diagnostics_armed(void)
{
    static atomic_int armed = ATOMIC_VAR_INIT(-1);
    int value = atomic_load_explicit(&armed, memory_order_relaxed);
    if (value < 0) {
        value = getenv("SPU_IBCOV") || getenv("SPU_POLLTRACE") || getenv("YDKJ_POLTRACE");
        atomic_store_explicit(&armed, value, memory_order_relaxed);
    }
    return value;
}

/* A branch into the native-service window during a native policy run: call
 * the slot's host service; it reads r3..r6 and writes r3. Unless it says it
 * placed pc itself, continue at the r0 link: pc = link with the transfer
 * pending, so a lifted caller's drain bracket (waiting for that link) ends at
 * once and any other caller (a drain hop, interpreted code handed over by
 * spu_interp.c) dispatches the link instead of unwinding to a halt bracket.
 * The job-return slot is normally reached by host return into the job's entry
 * bracket; a branch to it here comes from a frame deeper than that bracket and
 * ends the job by unwinding to it (spurs_native_pm_job_return_far). Outside a
 * job, and for an empty slot or the middle of a slot, the branch is
 * unsupported and stops the process. */
static __attribute__((noinline, cold)) void spurs_native_window(spu_context* ctx)
{
    const uint32_t pc = ctx->pc & SPU_LS_MASK, off = pc - SPURS_NATIVE_PM_WINDOW_LS;
    const unsigned slot = off / SPURS_NATIVE_PM_SLOT_BYTES;
    spurs_native_service_fn fn = (off % SPURS_NATIVE_PM_SLOT_BYTES) == 0 && slot < SPURS_NATIVE_PM_SLOTS - 1
                                 ? ctx->native_services->slot[slot] : NULL;
    if (!fn && pc == SPURS_NATIVE_PM_JOB_RETURN_LS) {
        /* the job returned with `bi $r0` from a frame deeper than its entry
         * bracket: end it there (does not return while a job is active) */
        extern void spurs_native_pm_job_return_far(spu_context*);
        spurs_native_pm_job_return_far(ctx);
    }
    if (!fn) {
        fprintf(stderr, "[spurs-native-pm] unsupported branch to LS 0x%05X (window slot %u%s) lr=0x%05X r3=0x%08X: "
                "no native service there; stopping\n", pc, slot,
                pc == SPURS_NATIVE_PM_JOB_RETURN_LS ? ", the job-return slot outside a job" : "",
                ctx->gpr[0]._u32[0] & SPU_LS_MASK, ctx->gpr[3]._u32[0]);
        fflush(stderr);
        _Exit(SPURS_NATIVE_PM_FATAL_EXIT);
    }
    if (fn(ctx) == SPURS_NATIVE_SERVICE_RETURN) {
        ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
        g_spu_trampoline_fn = spu_indirect_branch;
    }
}

/* cellSpursModulePoll as the HLE kernel answers it (spu_context.h). Inlined
 * into the resolver's intercept; spurs_kernel_select_workload is the same body
 * for other callers. */
static inline void spurs_kernel_select_workload_body(spu_context* ctx)
{
    extern SPU_THREAD_LOCAL volatile unsigned g_spurs_pm_polls;
    /* cellSpursModulePoll: report "no contention — keep running".
     * (The host scheduler admits bounded workers; this service does not preempt.) */
    unsigned n = ++g_spurs_pm_polls;
    /* The poll count restarts with every policy-module run, which is
     * thousands of runs a second: limit the log by process, not run. */
    static atomic_uint s_poll_logs;
    if ((n <= 4 || (n % 4096) == 0) &&
        atomic_fetch_add_explicit(&s_poll_logs, 1, memory_order_relaxed) < 64)
        fprintf(stderr, "[spurs-pm] poll #%u (r3=0x%08X) -> continue\n",
                n, ctx->gpr[3]._u32[0]);
    /* The kernel ABI returns {selected wid, poll reason} in the
     * preferred doubleword. Keep this runtime's current workload;
     * returning all zero falsely requests a switch for every wid>0.
     * Only its registered receiver may consume a pending flag. */
    uint32_t ea_hi = spu_ls_read32(ctx, 0x1C0);
    uint32_t ea = spu_ls_read32(ctx, 0x1C4);
    uint32_t wid = spu_ls_read32(ctx, 0x1DC);
    uint32_t status = ea_hi ? 0 : spurs_flag_status(ea, wid, 1);
    /* A scheduler may name another workload this SPU should switch
     * to (g_spurs_module_poll_hook); by default it never does. */
    uint32_t selected = wid;
    if (g_spurs_module_poll_hook && !ea_hi)
        selected = g_spurs_module_poll_hook(ea, wid, spu_ls_read32(ctx, 0x1C8));
    ctx->gpr[3] = spu_make_preferred_u32(selected);
    ctx->gpr[3]._u32[1] = status;
    /* Opt-in policy-run recorder: every caller's poll, with its answer. */
    if (spu_pm_extras_on() && ctx->pm_observer) ctx->pm_observer->kernel(ctx, SPURS_PM_KERNEL_SELECT);
}
void spurs_kernel_select_workload(spu_context* ctx) { spurs_kernel_select_workload_body(ctx); }

/* SPU_DISPATCH_KIND_STATS=1: what the indirect-branch lookups are. Lifted
 * code already returns natively through a live brsl/bisl frame (SPU_RET with
 * host_depth > 0 never gets here), so a lookup is one of:
 *   ret_pc   the target is the innermost live call's planted return pc
 *            (drain_ret_pc) -- a return the drain did not short-circuit;
 *   link0    the target is the value in r0, the link register: a return
 *            through r0, split by whether a host call frame is live (depth>0)
 *            or gone (depth 0: task resume, restack, top-level drain);
 *   other    any other target: indirect calls (bisl), computed jumps,
 *            returns through another link register, interrupt returns.
 * Counted per thread; one cumulative line per thread at most once a second. */
static int spu_dispatch_kind_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("SPU_DISPATCH_KIND_STATS"); on = e && !strcmp(e, "1"); }
    return on;
}
static SPU_TLS struct { unsigned long long n, ret_pc, link0_live, link0_gone, other_live, other_gone, next_ms; unsigned id; } t_dk;
static unsigned s_dk_threads;
static void spu_dispatch_kind_note(const spu_context* ctx)
{
    const uint32_t pc = ctx->pc & SPU_LS_MASK;
    const int live = ctx->host_depth > 0;
    if (ctx->drain_ret_pc && pc == (ctx->drain_ret_pc & SPU_LS_MASK)) t_dk.ret_pc++;
    else if (pc == (ctx->gpr[0]._u32[0] & SPU_LS_MASK)) { if (live) t_dk.link0_live++; else t_dk.link0_gone++; }
    else if (live) t_dk.other_live++;
    else t_dk.other_gone++;
    if ((++t_dk.n & 4095u) == 0) {
        const unsigned long long now = GetTickCount64();
        if (now >= t_dk.next_ms) {
            t_dk.next_ms = now + 1000;
            if (!t_dk.id) t_dk.id = __atomic_add_fetch(&s_dk_threads, 1u, __ATOMIC_RELAXED);
            fprintf(stderr, "[spu-dispatch-kind] t_ms=%llu thread=%u spu=%d lookups=%llu ret_pc=%llu "
                    "link0_live=%llu link0_gone=%llu other_live=%llu other_gone=%llu\n",
                    now, t_dk.id, t_ft_spu, t_dk.n, t_dk.ret_pc, t_dk.link0_live, t_dk.link0_gone,
                    t_dk.other_live, t_dk.other_gone);
        }
    }
}

void spu_indirect_branch(spu_context* ctx)
{
    /* Real SPU bi/bisl mask the target to the 256 KB local store; the high bits
     * of a computed pointer (e.g. a packed handle like 0x7a028803) are ignored.
     * Without this, any indirect branch through such a value fails the lookup
     * and falls into branch-to-0. All lifted funcs live below SPU_LS_SIZE, so
     * masking is a no-op for already-valid targets. */
    ctx->pc &= SPU_LS_MASK;
    /* PS3RECOMP_SPU_IB_FAST=1: a target this thread resolved plainly under
     * the same key is called here (spu_ibf_store, above). */
    const int ibf = spu_ib_fast_on() && spu_ibf_armed(ctx);
    if (ibf) {
        const spu_ibf_ent* e = spu_ibf_slot(ctx->pc);
        if (spu_ibf_hit(e, ctx)) {
            spu_check_stack_reset(ctx, e->fn);
#if defined(__clang__)
            __attribute__((musttail)) return e->fn(ctx);
#else
            e->fn(ctx);
            return;
#endif
        }
    }
    const uint32_t ibf_pc = ctx->pc;
    const uint32_t ibf_rgen = ibf ? __atomic_load_n(&s_registry_count, __ATOMIC_ACQUIRE) : 0;
    const uint32_t ibf_vreg = ibf ? __atomic_load_n(&s_verified_generation, __ATOMIC_ACQUIRE) : 0;
    const uint32_t ibf_vgen = ibf ? __atomic_load_n(&s_verified_count, __ATOMIC_ACQUIRE) : 0;
    spu_ibhist_note(ctx);
    /* Interrupt-return register restore (see spu_drain.c spu_irq_regs_save):
     * the WWS handler's save/restore shim lives at unlifted top-of-LS, so we
     * enforce the preserve-all-registers hardware contract here -- the first
     * interrupts-enabled dispatch at the saved srr0 is the irete. */
    { extern int spu_irq_regs_maybe_restore(spu_context*);
      /* Only a context holding saved interrupt registers can restore them. */
      if (ctx->irq_saved && spu_irq_regs_maybe_restore(ctx)) {
          static int s_it = -1; if (s_it < 0) s_it = getenv("SPU_IRQTRACE") ? 1 : 0;
          static int _r = 0;
          if (s_it && PS3_LOG_FIRST(_r, 200))
              fprintf(stderr, "[irq] IRET restore at srr0=0x%05X\n", ctx->pc & SPU_LS_MASK);
      } }
    /* SPURS kernel services (policy-module runs only): the HLE kernel plants
     * these two reserved addresses as exitToKernelAddr / selectWorkloadAddr in
     * the SpursKernelContext (spurs_policy.c). */
    if (ctx->policy_mode) {
        extern SPU_THREAD_LOCAL volatile unsigned g_spurs_pm_exited;
        /* Opt-in policy extras, all behind one test of the gate line: the
         * policy-run recorder (spurs_pm_observer.h) and the native-service
         * window (spurs_native_pm.h, only while a native run installed its
         * table). */
        const struct spurs_pm_observer* pm_observer = NULL;
        if (spu_pm_extras_on()) {
            pm_observer = ctx->pm_observer;
            if (pm_observer && pm_observer->branch(ctx))
                return;
            if (ctx->native_services &&
                ctx->pc - SPURS_NATIVE_PM_WINDOW_LS < SPURS_NATIVE_PM_WINDOW_END - SPURS_NATIVE_PM_WINDOW_LS) {
                spurs_native_window(ctx);
                return;
            }
        }
        if (ctx->pc == SPURS_PM_EXIT_TO_KERNEL_LS) {
            /* Module exit: the workload returned to the kernel (drained/yield).
             * Print gated: fires once per policy run = thousands/sec. */
            g_spurs_pm_exited = 1;
            { static SPU_THREAD_LOCAL int s_t = -1; if (s_t < 0) s_t = getenv("SPURS_PM_TRACE") ? 1 : 0;
              if (s_t) { extern SPU_THREAD_LOCAL volatile unsigned g_spurs_pm_polls;
                static SPU_THREAD_LOCAL unsigned long _n = 0; unsigned long n = ++_n;
                if (n <= 64 || (n & 0xFFF) == 0)
                    fprintf(stderr, "[spurs-pm] exit-to-kernel#%lu (r3=0x%08X polls=%u)\n",
                            n, ctx->gpr[3]._u32[0], g_spurs_pm_polls); } }
            if (pm_observer) pm_observer->kernel(ctx, SPURS_PM_KERNEL_EXIT);
            ctx->status = SPU_STATUS_STOPPED_BY_STOP;
            spu_halt(ctx);
            return;
        }
        if (ctx->pc == SPURS_PM_SELECT_WORKLOAD_LS) {
            spurs_kernel_select_workload_body(ctx);
            ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
            return;
        }
    }
    /* Synthetic HLE tasks have no resident taskset policy at 0xA70. Real
     * tasksets use the SAME syscall address, so the API table alone is not
     * evidence that this is an HLE context. LLE tasks must enter Sony's policy
     * to yield/select workloads instead of parking an entire SPU host thread.
     * Image 22 is the legacy standalone HLE CRI task runner. */
    if (ctx->pc == SPURS_TASKSET_PM_SYSCALL_LS) {
        uint32_t sc = ((uint32_t)ctx->ls[0x27C4] << 24) | ((uint32_t)ctx->ls[0x27C5] << 16)
                    | ((uint32_t)ctx->ls[0x27C6] << 8)  | ctx->ls[0x27C7];
        /* A task dispatched standalone (no policy module in this local store)
         * runs on the SpursTasksetContext spu_workload.c plants, whose
         * syscallAddr is this address; nothing is lifted at 0xA70 for it, so
         * the only alternative to the HLE is the synthesised-stop exit below
         * -- which is how LBP's audio tasks (images 6/7) ended on their first
         * syscall and left the loading thread waiting on their event flag. */
        int lifted = spu_lookup(SPURS_TASKSET_PM_SYSCALL_LS, ctx->image_id) ||
            (ctx->resident_task && spu_lookup(SPURS_TASKSET_PM_SYSCALL_LS, ctx->resident_task)) ||
            (ctx->resident_ovl  && spu_lookup(SPURS_TASKSET_PM_SYSCALL_LS, ctx->resident_ovl));
        int standalone = !ctx->policy_mode && sc == SPURS_TASKSET_PM_SYSCALL_LS && !lifted;
        if (ctx->image_id == 22 || standalone ||
            (ctx->policy_mode && sc == SPURS_TASKSET_PM_SYSCALL_LS)) {
            spu_spurs_taskset_syscall(ctx);
            ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
            return;
        }
    }
    /* YDKJ_CRI_R4: the taskset policy entry (LS 0xA00, image 23) writes r4 into
     * SpursTasksetContext.taskset @LS 0x27B8 (per RPCS3 cellSpursSpu.cpp). Our
     * kernel->policy handoff doesn't convey the taskset EA, so the policy DMAs
     * the taskset from garbage -> waiting!=0 -> wrong resume path -> savedContextLr=0.
     * Inject r4 = taskset EA (0x0F000000) at the policy entry dispatch (this is the
     * exact point before the entry reads r4, after the kernel's arg setup). */
    static int s_no_cri_r4 = -1;
    if (ctx->image_id == SPU_RESOLVER_ONLY_IMAGE_ID && s_no_cri_r4 < 0)
        s_no_cri_r4 = getenv("YDKJ_NO_CRI_R4") ? 1 : 0;
    if (ctx->image_id == SPU_RESOLVER_ONLY_IMAGE_ID && !s_no_cri_r4) {
        static int s_r4 = -1; if (s_r4 < 0) s_r4 = getenv("YDKJ_CRI_CHAIN") ? 1 : 0;
        if (s_r4) {
            /* Force ctxt->taskset @LS 0x27B8 = the REAL game taskset EA on every
             * image-23 branch, so the policy's atomic reads + context-EA computation
             * use the actual taskset (the r4 handoff sets it to garbage 0x0000FFFF via
             * a path we can't intercept). Was hardcoded 0x0F000000, which mismatched
             * the game's real taskset (0x45F1B000) -> policy DMA'd garbage. */
            extern uint32_t g_ydkj_real_taskset_ea;
            uint32_t ts = g_ydkj_real_taskset_ea ? g_ydkj_real_taskset_ea : 0x0F000000u;
            ctx->ls[0x27B8]=0x00; ctx->ls[0x27B9]=0x00; ctx->ls[0x27BA]=0x00; ctx->ls[0x27BB]=0x00;
            ctx->ls[0x27BC]=(uint8_t)(ts>>24); ctx->ls[0x27BD]=(uint8_t)(ts>>16); ctx->ls[0x27BE]=(uint8_t)(ts>>8); ctx->ls[0x27BF]=(uint8_t)ts;
            if (ctx->pc == 0xA00u) { static int _n=0; if (PS3_LOG_FIRST(_n, 4))
                fprintf(stderr, "[cri-r4] policy entry pc=0xA00: forced ctxt->taskset LS[0x27B8]=0x0F000000\n"); }
        }
    }
    /* Dispatch diagnostics (SPU_IBCOV, SPU_POLLTRACE, YDKJ_POLTRACE), each
     * still read once by its own block: one cached test here keeps the
     * ordinary dispatch from walking every gate. */
    if (spu_ib_diagnostics_armed()) {
        /* SPU_IBCOV: image-3 (Bink SPU) PC-page coverage. Track which 0x1000-byte LS
         * pages the task's indirect branches land in; dump the set periodically. If
         * coverage stays in the kernel/wait region (~0x13xxx) the decode routine never
         * runs; if it spans a wide high range, decode executes but doesn't output. */
        { static int s_cov = -1; if (s_cov < 0) s_cov = getenv("SPU_IBCOV") ? 1 : 0;
          if (s_cov && ctx->image_id == 3) {
            static uint8_t pages[64] = {0};   /* 64 pages * 0x1000 = 256KB LS */
            static uint64_t hits = 0;
            uint32_t pg = (ctx->pc & 0x3FFFF) >> 12;
            int newp = 0;
            if (pg < 64 && !pages[pg]) { pages[pg] = 1; newp = 1; }
            ++hits;
            if (newp || (hits % 200000) == 0) {
                char line[400]; int p = snprintf(line, sizeof line, "[ibcov3] hits=%llu tgt=0x%05X pages:", (unsigned long long)hits, ctx->pc & 0x3FFFF);
                for (int i = 0; i < 64; i++) if (pages[i]) p += snprintf(line+p, sizeof(line)-p, " 0x%X", i<<12);
                fprintf(stderr, "%s\n", line); }
          } }
        { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_POLLTRACE") ? 1 : 0;
          if (s_t) { static uint64_t s_n = 0; static uint32_t s_last = 0; static uint64_t s_run = 0;
            if (ctx->pc == s_last) s_run++; else { s_last = ctx->pc; s_run = 1; }
            if ((++s_n % 2000000) == 0)
              fprintf(stderr, "[ibranch] %llu indirect branches; current target=0x%05X run=%llu\n",
                      (unsigned long long)s_n, ctx->pc, (unsigned long long)s_run); } }
        /* Policy-entry trace: the SPURS policy at LS 0xA00 branches on
         * r8 = word at LS[r6] (must be 32 for the path that sets the dispatch ptr
         * LS[0x780]). Log r3..r6 + the word the kernel handed it, to see why the
         * wrong branch is taken. Env YDKJ_POLTRACE. */
        if (ctx->pc == 0xA00u) {
            static int64_t pt=-2; if (pt==-2){ const char* e=getenv("YDKJ_POLTRACE"); pt=e?1:0; }
            if (pt) { static int _p=0; if (PS3_LOG_FIRST(_p, 8)) {
                /* re-lifted policy entry uses r80 (kernel-set context base): r44=LS[r80+0xC0] */
                uint32_t r80=ctx->gpr[80]._u32[0] & SPU_LS_MASK;
                const uint8_t* q = ctx->ls + ((r80+0xC0)&SPU_LS_MASK);
                uint32_t ctxw = ((uint32_t)q[0]<<24)|((uint32_t)q[1]<<16)|((uint32_t)q[2]<<8)|q[3];
                fprintf(stderr, "[POLTRACE] policy@0xA00 r3=%08X r4=%08X r80=%08X  LS[r80+0xC0]=%08X\n",
                    ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0], r80, ctxw);
                fflush(stderr);
            } }
        }
    }
    /* Resolve both fresh launches and mid-function resumes from TaskInfo.
     * A scheduler call temporarily leaves the task region, but its return PC
     * is usually not an ELF entry. Prefer the policy's selected ELF so tasks
     * sharing an entry address cannot shadow one another. Keep the legacy
     * entry-only mapping for runners that have not registered ELF metadata. */
    if (ctx->pc < SPU_TASKSET_TASK_LO) {
        ctx->resident_task = 0;
    } else {
        int ti = spu_taskset_resident_image(ctx);
        if (ti && !ctx->resident_task && ctx->host_depth &&
            s_spu_halt_armed && !ctx->policy_mode) {
            /* The policy restored a task's guest registers and branches to
             * its saved PC. Its host frames still belong to the scheduler or
             * an earlier task invocation; none can satisfy this task's return.
             * Resume at depth zero so SPU_RET follows the restored guest link. */
            ctx->resident_task = ti;
            g_spu_trampoline_fn = 0;
            ctx->region_dispatch_valid=0;
            spu_interp_attr_unwind(), SPU_LONGJMP(s_spu_halt_env, 2);
        }
        if (!ti && !ctx->resident_task) ti = spu_taskset_task_image(ctx->pc);
        if (ti) ctx->resident_task = ti;
    }
    /* Use the same ownership order as the interpreter's rejoin probe. */
    if (spu_dispatch_kind_on()) spu_dispatch_kind_note(ctx);
    spu_fn fn = spu_lifted_lookup(ctx, ctx->pc);
    const spu_fn ibf_plain = fn;   /* the short entry records only this answer */
    /* The job returned through the link register we planted: it is finished.
     * Its outermost frame ends in `bi $r0`, and r0 was 0 -- so without this the
     * return landed on LS 0, which is the job's OWN entry, and it ran a second
     * lap with dead registers: re-reading its parameters through a now-zero
     * context pointer and spinning on a DMA to what were really its own
     * opcodes. The work is already done by the time it returns. */
    if (!ctx->policy_mode && ctx->pc == SPU_JOB_RETURN_LS) {
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 4))
            fprintf(stderr, "[spurs-job] img=%d returned to the job manager \n",
                    ctx->image_id);
        spu_halt(ctx);
        return;
    }
    /* Branch into high LS with no lifted code there.
     *
     * This was added believing the jobs called a resident SPURS job-manager
     * kernel at 0x16100 / 0x18160 / 0x1A100. That was WRONG. Those "absolute
     * branches" were the disassembler decoding ASCII as instructions: the
     * bytes behind one of them are 30 2C 20 43, i.e. "0, C" from the string
     * "ch0, F:0:400, 100, Channel 0 level, %". Every job embeds the same
     * parameter-description text, which is why the same phantom target
     * appeared in 9 of 12 unrelated images and looked like a shared ABI.
     *
     * The guard is kept because branching into unlifted high local store is
     * still an error worth stopping at rather than executing whatever is
     * there -- but it is a backstop, not a kernel interface. */
    /* SPU exit: the CRT does not branch to a `stop` in the image -- it BUILDS one
     * in memory and jumps to it. ps1_netemu's GPU core ends with
     *
     *     ori $r80,$r3,0 / andi $r80,$r80,255 / iohl $r80,0x2000
     *     stqd $r80,0x10($r1) / sync / ai $r3,$r1,16 / bi $r3
     *
     * i.e. `stop (0x2000 | status)` assembled onto the stack and executed there.
     * That target is a stack address with no lifted code, so the unlifted-branch
     * guard below called a clean exit "branched into unlifted LS 0x3FFB0 -- ending
     * the job" and reported stop_code 0, which reads as a runaway and sent a long
     * chase after phantom memory corruption. Decode the target word instead: a
     * `stop` is opcode 0 in the top 11 bits, so this is unambiguous. */
    if (!fn) {
        uint32_t p0 = ctx->pc & SPU_LS_MASK;
        if (p0 + 3 < SPU_LS_SIZE) {
            uint32_t w = ((uint32_t)ctx->ls[p0] << 24) | ((uint32_t)ctx->ls[p0+1] << 16) |
                         ((uint32_t)ctx->ls[p0+2] << 8) | ctx->ls[p0+3];
            if ((w >> 21) == 0u) {                 /* stop / stopd */
                ctx->stop_code = w & 0x3FFFu;
                static int _n = 0;
                if (PS3_LOG_FIRST(_n, 8))
                    fprintf(stderr, "[spu] img=%d exit: synthesised stop 0x%04X at LS 0x%05X\n",
                            ctx->image_id, ctx->stop_code, p0);
                spu_halt(ctx);
                return;
            }
        }
    }

    if (!fn && !ctx->policy_mode && ctx->pc >= SPU_JM2_KERNEL_BASE) {
        static uint32_t seen[16]; static int n_seen = 0;
        int known = 0;
        for (int i = 0; i < n_seen; i++) if (seen[i] == ctx->pc) { known = 1; break; }
        if (!known && n_seen < 16) {
            seen[n_seen++] = ctx->pc;
            fprintf(stderr, "[spu] img=%d branched into unlifted LS 0x%05X "
                    "(lr=0x%05X) -- ending the job\n",
                    ctx->image_id, ctx->pc, ctx->gpr[0]._u32[0] & SPU_LS_MASK);
            { fprintf(stderr, "      last dispatched PCs (oldest first):");
              for (unsigned q = 0; q < 8; q++) {
                  unsigned idx = (g_spu_pch_n + q) & 7u;
                  if (g_spu_pch_n > q || g_spu_pch[idx]) fprintf(stderr, " 0x%05X", g_spu_pch[idx]);
              }
              fprintf(stderr, "%c", 10); }
            /* Is there real code at the target, or is the pc garbage? Eight
             * words at the target and at the return address separate "the lift
             * missed a function" from "this branch should never have happened". */
            { uint32_t a[2]; a[0] = ctx->pc & SPU_LS_MASK;
              a[1] = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
              for (int k = 0; k < 2; k++) {
                  fprintf(stderr, "      LS[0x%05X]:", a[k]);
                  for (uint32_t o = 0; o < 32 && a[k] + o + 3 < SPU_LS_SIZE; o += 4)
                      fprintf(stderr, " %02X%02X%02X%02X",
                              ctx->ls[a[k]+o], ctx->ls[a[k]+o+1],
                              ctx->ls[a[k]+o+2], ctx->ls[a[k]+o+3]);
                  fprintf(stderr, "\n");
              } }
            fflush(stderr);
        }
        /* SPU_INTERP_UNLIFTED=1: if real code is present at the target, run it
         * through the interpreter instead of ending the job. No lift can exist
         * for a module the title loads at runtime -- You Don't Know Jack's FMOD
         * mixer relocates a DSP plugin into local store and calls it -- and the
         * interpreter rejoins the compiled path as soon as it reaches a lifted
         * address, which is what the plugin's return does. Opt-in so titles
         * that reach here on a genuinely bad pc keep the loud stop. */
        { uint32_t p = ctx->pc & SPU_LS_MASK;
          uint32_t w0 = ((uint32_t)ctx->ls[p] << 24) | ((uint32_t)ctx->ls[p+1] << 16) |
                        ((uint32_t)ctx->ls[p+2] << 8) | ctx->ls[p+3];
          static int s_iu = -1;
          if (s_iu < 0) { const char* e = getenv("SPU_INTERP_UNLIFTED"); s_iu = e ? 1 : 0; }
          if (s_iu && w0) {
              static int _n = 0;
              if (PS3_LOG_FIRST(_n, 8))
                  fprintf(stderr, "[spu] img=%d interpreting unlifted LS 0x%05X "
                          "(runtime-loaded code)\n", ctx->image_id, p);
              spu_interp_run(ctx, p);
              return;
          } }
        spu_halt(ctx);
        return;
    }
    /* WWS job-code overlay match: the PM (image 2) streams a job module into the
     * code buffer (base = LS[0x1320]) and branches to base+entryOffset. Its 16-byte
     * ila header identifies which of the 89 lifted job modules it is; match it and
     * mark that overlay resident so the module's lifted functions dispatch. The
     * module arrives via a DMA LIST, so the single-GET note_get hook never fired. */
    if (!fn && ctx->image_id == 2 && ctx->pc >= 0x4000 && ctx->pc < 0x3E000) {
        uint32_t codeBase = ((uint32_t)ctx->ls[0x1320] << 24) | ((uint32_t)ctx->ls[0x1321] << 16) |
                            ((uint32_t)ctx->ls[0x1322] << 8) | ctx->ls[0x1323];
        if (codeBase + 16 <= SPU_LS_SIZE) {
            extern int spu_overlay_match_sig(const uint8_t hdr[16]);
            int img = spu_overlay_match_sig(&ctx->ls[codeBase]);
            if (img) {
                if (ctx->resident_ovl != img) {
                    ctx->resident_ovl = img;
                    static int _n = 0; if (PS3_LOG_FIRST(_n, 32))
                        fprintf(stderr, "[spu-ovl] WWS job module resident: codeBase=0x%05X "
                                "pc=0x%05X -> overlay image %d\n", codeBase, ctx->pc & SPU_LS_MASK, img);
                }
                fn = spu_lookup(ctx->pc, img);
            }
        }
    }
    /* WWS job-code fallback: the jobmanager PM (image 2) stages each job's
     * code into an LS buffer and branches into it. The staged blobs are
     * lifted as their own images at their LS residence addresses (image 1 =
     * job_wws_7BD900 at the 0x14400-region buffer); the PM's own table can
     * never contain them. On a policy-module miss inside the job-buffer
     * range, retry against the job image before falling to the interpreter. */
    /* WWS job-code fallback -- but ONLY when real code is staged at the target.
     * A PM job whose code buffer is empty (the {0xA400,0} null-code placeholder)
     * must NOT resolve to image-1's unrelated function that happens to share the
     * file offset: that ran garbage, the job did no work, and its ring slot
     * never advanced -> the loader's job ring deadlocked. An empty buffer falls
     * through to the null-job handling below. */
    if (!fn && ctx->image_id == 2 && ctx->policy_mode &&
        ctx->pc >= 0x4000 && ctx->pc < 0x3E000) {
        uint32_t w0 = ((uint32_t)ctx->ls[ctx->pc] << 24) | ((uint32_t)ctx->ls[ctx->pc+1] << 16) |
                      ((uint32_t)ctx->ls[ctx->pc+2] << 8) | ctx->ls[ctx->pc+3];
        if (w0 != 0)
            fn = spu_lookup(ctx->pc, 1);
    }
    /* Null-code PM job (empty buffer): return control to the dispatcher's own
     * host-call bracket so its post-job continuation runs the completion
     * bookkeeping -- exactly as a real job that did nothing and returned.
     * (Falling to the SMC microstep would log a spurious BRANCH-TO-0 on the
     * 0x00000000 word; this is the same outcome, quiet.) */
    if (!fn && ctx->image_id == 2 && ctx->policy_mode &&
        ctx->pc >= 0x4000 && ctx->pc < 0x3E000 &&
        ((uint32_t)ctx->ls[ctx->pc] | ctx->ls[ctx->pc+1] |
         ctx->ls[ctx->pc+2] | ctx->ls[ctx->pc+3]) == 0) {
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 8)) {
            /* Ground-truth dump of the WWS code-buffer resolution at dispatch
             * (wwsjob-rosetta offsets). jobEntry = lsaJobCodeBuffer + [buf+0x10];
             * lsaJobCodeBuffer = Gbt_bufferPageNum<<10 from the RunJob command.
             * If the code buffer really is 0x4000 but empty -> the code LOAD is
             * the bug; if lsaJobCodeBuffer should be 0x14400 -> the RunJob
             * buffer-set resolution is. Dump both + the bufferSetArray rows. */
            uint32_t lsaCode = (uint32_t)ctx->ls[0x1330]<<24 | ctx->ls[0x1331]<<16 |
                               ctx->ls[0x1332]<<8 | ctx->ls[0x1333];
            uint32_t runJob  = (uint32_t)ctx->ls[0x12E0]<<24 | ctx->ls[0x12E1]<<16 |
                               ctx->ls[0x12E2]<<8 | ctx->ls[0x12E3];
            const uint8_t* bs = ctx->ls + 0xDF0;   /* g_WwsJob_bufferSetArray */
            fprintf(stderr, "[pm-jobres] pc=0x%05X lsaJobCodeBuffer(0x1330)=0x%08X "
                    "runJobNum(0x12E0)=0x%08X code@14400:%02X%02X%02X%02X\n"
                    "           bufferSetArray[0xDF0]: %02X%02X%02X%02X %02X%02X%02X%02X "
                    "%02X%02X%02X%02X %02X%02X%02X%02X\n",
                    ctx->pc & SPU_LS_MASK, lsaCode, runJob,
                    ctx->ls[0x14400],ctx->ls[0x14401],ctx->ls[0x14402],ctx->ls[0x14403],
                    bs[0],bs[1],bs[2],bs[3], bs[4],bs[5],bs[6],bs[7],
                    bs[8],bs[9],bs[10],bs[11], bs[12],bs[13],bs[14],bs[15]);
        }
        return;   /* enclosing SPU_DRAIN bracket resumes the dispatcher */
    }
    /* JOB-BODY EXECUTION probe: the WWS job manager enters a staged job via
     * `bie pJobCode` (changeloadtorunjob.spu), an INDIRECT branch to
     * lsaJobCodeBuffer + entryOffset. A successful dispatch with the pc inside
     * the job code buffer and a jobmod overlay resident (image ids 200+) is the
     * proof the lifted job module actually runs. Env SPU_JOBEXEC=1. */
    /* SPU_JOBTRACE=1: log EVERY dispatcher entry while a job module (overlay
     * id >= 200) is resident -- the job's cross-function control-flow trail.
     * The pm-flow drain hook can't see a job that performs no channel ops
     * (LBP's frozen job runs as a complete no-op: entry, no DMAs, return);
     * this names its early-out path instead. */
    { static int s_jt = -1;
      if (s_jt < 0) { const char* e = getenv("SPU_JOBTRACE"); s_jt = e ? 1 : 0; }
      if (s_jt && ctx->resident_ovl >= 200) { static int _n = 0;
        uint32_t p = ctx->pc & SPU_LS_MASK;
        /* Full trail, but only start logging once the job body proper begins
         * (pc in the job code buffer >= 0x4000) so the cap isn't spent on the
         * PM code the job calls back into -- and keep logging thereafter. */
        static int _armed = 0;
        if (p >= 0x4000) _armed = 1;
        if (_armed && PS3_LOG_FIRST(_n, 1500)) {
            fprintf(stderr, "[jobtrace] pc=0x%05X lr=0x%05X%s",
                    p, ctx->gpr[0]._u32[0] & SPU_LS_MASK,
                    fn ? "" : " (no lift)");
            /* JobApi entries: args r3-r5. Post-job return 0x3308: result r3 +
             * the job's saved GetBufferTag result r80. */
            if (p == 0x2F30 || p == 0x1700 || p == 0x1770 || p == 0x17C8)
                fprintf(stderr, " args r3=%08X.%08X r4=%08X r5=%08X",
                        ctx->gpr[3]._u32[0], ctx->gpr[3]._u32[1],
                        ctx->gpr[4]._u32[0], ctx->gpr[5]._u32[0]);
            if (p == 0x3308 || p == 0x3258)
                fprintf(stderr, " r3=%08X.%08X.%08X.%08X r80=%08X.%08X",
                        ctx->gpr[3]._u32[0], ctx->gpr[3]._u32[1],
                        ctx->gpr[3]._u32[2], ctx->gpr[3]._u32[3],
                        ctx->gpr[80]._u32[0], ctx->gpr[80]._u32[1]);
            /* Mid-GetBufferTag: r8 = the set/buf id bytes computed at 0x2F30
             * entry; if wrong here, something clobbered it ACROSS the
             * GetLogicalBuffer call (interrupt delivery?). */
            if (p == 0x2F6C)
                fprintf(stderr, " r8=%08X r10=%08X r13=%08X r15=%08X int=%d",
                        ctx->gpr[8]._u32[0], ctx->gpr[10]._u32[0],
                        ctx->gpr[13]._u32[0], ctx->gpr[15]._u32[0],
                        ctx->int_enable);
            if (p == 0x3030)   /* final BufferTag in r7 (result) */
                fprintf(stderr, " BufferTag r7=%08X.%08X",
                        ctx->gpr[7]._u32[0], ctx->gpr[7]._u32[1]);
            fprintf(stderr, "\n");
        }
      } }
    /* LBP_HLE_JOBDONE=1: HLE the WWS job COMPLETION. Our lifted SPURS PM never
     * reaches the store/DecrementDependency phase (the multi-SPU barrier never
     * converges), so a job's completion word -- passed by the PPU as param[4],
     * an EA in the 0x470Axxxx pool, embedded in the job's command list at LS
     * ~0xC00 -- is never written, and the PPU JobManagerWorker (guest-fn
     * 0x521BD4) spins on it forever (loading freeze). When a job body actually
     * dispatches (overlay >=200, entry 0x4A40), scan its staged command list
     * for the completion EA and write it nonzero, unblocking the worker. This
     * fakes ONLY the done-signal (not the job's data DMA), so it tests how far
     * the boot gets once loading stops deadlocking. */
    if (ctx->pc == 0x4A40 && ctx->resident_ovl >= 200) {
        static int s_hd = -1;
        if (s_hd < 0) { const char* e = getenv("LBP_HLE_JOBDONE"); s_hd = e ? 1 : 0; }
        if (s_hd) {
            extern uint8_t* vm_base;
            int wrote = 0;
            for (uint32_t o = 0xC00; o + 4 <= 0xE80 && wrote < 4; o += 4) {
                uint32_t w = (ctx->ls[o]<<24)|(ctx->ls[o+1]<<16)|(ctx->ls[o+2]<<8)|ctx->ls[o+3];
                if ((w & 0xFFFF0000u) == 0x470A0000u && vm_base) {
                    /* write nonzero to the completion word in main RAM (BE) */
                    if (vm_base[w]==0 && vm_base[w+1]==0 && vm_base[w+2]==0 && vm_base[w+3]==0) {
                        vm_base[w+3] = 1;
                        static int _n = 0; if (PS3_LOG_FIRST(_n, 24))
                            fprintf(stderr, "[hle-jobdone] wrote completion 0x%08X=1 (job overlay %d)\n",
                                    w, ctx->resident_ovl);
                        wrote++;
                    }
                }
            }
        }
    }
    if (fn && ctx->pc >= 0x4000 && ctx->resident_ovl >= 200) {
        static int s_je = -1;
        if (s_je < 0) { const char* e = getenv("SPU_JOBEXEC"); s_je = e ? 1 : 0; }
        if (s_je) { static int _n = 0; if (PS3_LOG_FIRST(_n, 24))
            fprintf(stderr, "[jobexec] DISPATCH job code pc=0x%05X overlay=%d "
                    "runJobNum=0x%02X%02X%02X%02X\n",
                    ctx->pc & SPU_LS_MASK, ctx->resident_ovl,
                    ctx->ls[0x12E0], ctx->ls[0x12E1], ctx->ls[0x12E2], ctx->ls[0x12E3]);
          /* SPU_JOBEXEC_DUMP=<path>: write the full 256KB LS the first time a job
           * entry (pc==codeBuffer+entryOffset) dispatches, to diff vs the RPCS3
           * oracle SPU4 dump (why our job bails where the oracle's runs). */
          static int s_dumped = 0;
          if (!s_dumped && ctx->pc == 0x4A40) {
              const char* dp = getenv("SPU_JOBEXEC_DUMP");
              if (dp) { FILE* f = fopen(dp, "wb");
                  if (f) { fwrite(ctx->ls, 1, SPU_LS_SIZE, f); fclose(f);
                      fprintf(stderr, "[jobexec] dumped LS at job entry -> %s\n", dp); }
                  s_dumped = 1; } } }
    }
    if (fn) {
        if (ibf && fn == ibf_plain) spu_ibf_store(ctx, fn, ibf_pc, ibf_rgen, ibf_vgen, ibf_vreg);
        spu_check_stack_reset(ctx, fn);
        /* MUSTTAIL: a guest loop that iterates through an indirect branch (the
         * Bink decoder's per-command dispatch does) must not grow the host
         * stack -- a plain call here leaked a resolver+callee frame per
         * iteration and blew the thread stack ~4k iterations into the first
         * really-decoding movie frame (silent 0x80000001 death). */
#if defined(__clang__)
        __attribute__((musttail)) return fn(ctx);
#else
        fn(ctx);
        return;
#endif
    }
    /* wwsjob JOB-CODE entry probe: the PM stages each job's code into a
     * buffer above its static image (0x3700..) and branches into it. No lift
     * exists at those pcs (the code arrives at runtime), so the branch lands
     * here. Log the entry + leading bytes -- the bytes identify WHICH job
     * blob was staged (match against lifted job images for dispatch). */
    /* Staged-job "return to kernel": a jm2-protocol job binary ends by
     * jumping to LS 0 (the jm2 kernel's home on real hardware). Inside the
     * wwsjob PM's LS, address 0 holds the interrupt VECTOR instead -- letting
     * the jump proceed runs the interrupt handler as the job's continuation
     * and wedges the pipeline (lanes freeze mid-queue). The PM called the job
     * with a return link in r0 (0x31C8 sets 0x3258); route the kernel-return
     * there: the PM resumes its post-job flow, which is exactly what the jm2
     * kernel hand-back does on hardware. */
    if (ctx->image_id == 2 && ctx->policy_mode && ctx->pc == 0 &&
        (ctx->gpr[0]._u32[0] & SPU_LS_MASK) >= 0xA00 &&
        (ctx->gpr[0]._u32[0] & SPU_LS_MASK) < 0x3700) {
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 8))
            fprintf(stderr, "[wws-jobret] staged job returned to kernel (LS 0); "
                    "resuming PM at link 0x%05X\n", ctx->gpr[0]._u32[0] & SPU_LS_MASK);
        ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
        spu_indirect_branch(ctx);      /* re-dispatch at the rewritten pc */
        return;
    }

    /* A SPURS *job* that branches back to LS 0 has RETURNED TO THE JOB MANAGER.
     * That is how a jm2 job signals completion: its crt tail-jumps to the
     * resident manager, which on hardware loads the next job and sets up r3/r4
     * afresh. We load the job at LS 0 and have no manager, so the jump lands on
     * the job's OWN entry and it runs a second lap -- with dead registers.
     *
     * Tokyo Jungle showed exactly that: lap one is correct at every step and
     * does the real work, then the crt jumps to 0 and lap two re-reads its
     * parameters through a now-zero context pointer (hence the reads of LS 0x20
     * and the DMA addresses that were really its own opcodes) and spins forever.
     * The work was already finished before the jump; the second lap is noise.
     *
     * The initial entry is called directly, not through here, so any arrival at
     * LS 0 in this path is a re-entry. Treat it as job end. */
    if (!ctx->policy_mode && ctx->pc == 0 && ctx->image_id > 0) {
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 8))
            fprintf(stderr, "[spurs-job] img=%d returned to the job manager "
                    "(branch to LS 0) -- job complete\n", ctx->image_id);
        spu_halt(ctx);
        return;
    }
    if (ctx->image_id == 2 &&
        ((ctx->pc >= 0x3700 && ctx->pc < 0x3FE80) ||
         (ctx->pc < 0xA00 && ctx->pc != SPURS_PM_EXIT_TO_KERNEL_LS &&
          ctx->pc != SPURS_PM_SELECT_WORKLOAD_LS))) {
        static int _n = 0;
        if (_n < 12) {
            _n++;
            const uint8_t* p = ctx->ls + (ctx->pc & SPU_LS_MASK);
            fprintf(stderr, "[wws-jobentry] pc=0x%05X lr=0x%05X bytes:"
                    " %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
                    ctx->pc & SPU_LS_MASK, ctx->gpr[0]._u32[0] & SPU_LS_MASK,
                    p[0],p[1],p[2],p[3], p[4],p[5],p[6],p[7],
                    p[8],p[9],p[10],p[11], p[12],p[13],p[14],p[15]);
            /* Companion state: the OTHER load target (the real 0x100-byte
             * loads land at 0x14400 -- possibly the actual job code, with the
             * entry computed from the wrong slot's base) + the job records
             * the entry math reads (0x1320 base block, 0x1440 batch record). */
            { const uint8_t* q = ctx->ls + 0x14400;
              const uint8_t* r1 = ctx->ls + 0x1320;
              const uint8_t* r2 = ctx->ls + 0x1440;
              fprintf(stderr, "[wws-jobentry]   LS14400: %02X%02X%02X%02X %02X%02X%02X%02X"
                      "  LS1320: %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X"
                      "  LS1440: %02X%02X%02X%02X %02X%02X%02X%02X\n",
                      q[0],q[1],q[2],q[3], q[4],q[5],q[6],q[7],
                      r1[0],r1[1],r1[2],r1[3], r1[4],r1[5],r1[6],r1[7],
                      r1[8],r1[9],r1[10],r1[11], r1[12],r1[13],r1[14],r1[15],
                      r2[0],r2[1],r2[2],r2[3], r2[4],r2[5],r2[6],r2[7]); }
            fflush(stderr);
        }
    }
    /* No lifted function at this PC: it may be RUNTIME-GENERATED code (the
     * WWS jobmanager writes a save/restore stub above its static
     * image and calls it). Interpret the live LS bytes; on success the next
     * branch re-enters lifted code via the trampoline. */
    {   /* Default-off attribution of the interpreted run this miss starts. */
        const int attr = spu_interp_attr_enabled();
        const void* frame = __builtin_frame_address(0);
        if (attr) spu_interp_attr_begin(ctx, ctx->pc, spu_interp_attr_classify(ctx, ctx->pc), frame);
        const int handled = spu_smc_microstep(ctx);
        if (attr) spu_interp_attr_end(frame);
        if (handled) return;
    }
    /* Cap the unresolved-branch log PER IMAGE: a global cap let one noisy
     * image (the FMOD mixer's overlay calls) exhaust it and silently hide
     * every other image's misses -- LBP's loading jobs skipped their command
     * handlers for a whole session without a single log line. */
    { enum { BT0_MAX_IMG = 64, BT0_PER_IMG = 12 };
      static int _bt0[BT0_MAX_IMG];
      unsigned img = (ctx->image_id >= 0 && ctx->image_id < BT0_MAX_IMG)
                     ? (unsigned)ctx->image_id : 0;
      if (PS3_LOG_FIRST(_bt0[img], BT0_PER_IMG))
        fprintf(stderr, "[SPU] BRANCH-TO-0 unresolved pc=0x%05X image=%d lr=0x%05X\n",
                ctx->pc, ctx->image_id, ctx->gpr[0]._u32[0] & SPU_LS_MASK); }
    /* One-shot: the FMOD null-handler DSP node carries a PPU descriptor EA at
     * node+0x14 (observed 0x93C3C0). Dump it to identify which plugin/unit
     * type never got its SPU code streamed (env SPU_DSPDESC=<hex ea>). */
    { static int _d = -1; static uint32_t _ea = 0;
      if (_d < 0) { const char* e = getenv("SPU_DSPDESC");
        _ea = e ? (uint32_t)strtoul(e, 0, 16) : 0; _d = _ea ? 1 : 0; }
      if (_d == 1) { _d = 2;
        extern uint8_t* vm_base;
        fprintf(stderr, "[dspdesc] RAM[0x%08X]:", _ea);
        for (int k = 0; k < 0x60; k += 4)
            fprintf(stderr, " %02X%02X%02X%02X", vm_base[_ea+k], vm_base[_ea+k+1],
                    vm_base[_ea+k+2], vm_base[_ea+k+3]);
        fprintf(stderr, "\n"); fflush(stderr); } }
    /* SPU_MISS_DUMP_IMG=<n>: reserve the deep-dump budget for image n's misses
     * (the global 2-shot budget was always consumed by an earlier image's
     * misses, hiding the one under investigation). Unset = old behavior. */
    { static int s_img = -2; static uint32_t s_pcmin = 0;
      if (s_img == -2) { const char* e = getenv("SPU_MISS_DUMP_IMG"); s_img = e ? atoi(e) : -1;
        const char* p = getenv("SPU_MISS_DUMP_PCMIN"); s_pcmin = p ? (uint32_t)strtoul(p,0,0) : 0; }
      static int _n=0;
      uint32_t misspc = ctx->pc & SPU_LS_MASK;
      if ((s_img < 0 || ctx->image_id == s_img) && misspc >= s_pcmin && PS3_LOG_FIRST(_n, 2)) {
        fprintf(stderr, "[SPU] branch-to-0 lr=0x%05X r1=0x%05X\n",
                ctx->gpr[0]._u32[0] & SPU_LS_MASK, ctx->gpr[1]._u32[0] & SPU_LS_MASK);
#ifdef _WIN32
        void* frames[24]; unsigned short fn = RtlCaptureStackBackTrace(0, 24, frames, NULL);
        char* base = (char*)GetModuleHandleA(NULL);
        fprintf(stderr, "[SPU] host bt RVAs:");
        for (unsigned short i = 0; i < fn; i++)
            fprintf(stderr, " 0x%zX", (size_t)((char*)frames[i] - base));
        fprintf(stderr, "\n");
#endif
        /* State-diff oracle: dump full LS + all GPRs at the branch-to-0 so it can
         * be compared byte-for-byte against the RPCS3 savestate LS of the same
         * (cri_mpv) task. Path from YDKJ_SPU_LSDUMP, else ./recomp_spu_ls.bin. */
        const char* dp = getenv("YDKJ_SPU_LSDUMP");
        if (!dp || !*dp) dp = "recomp_spu_ls.bin";
        FILE* lf = fopen(dp, "wb");
        if (lf) { fwrite(ctx->ls, 1, SPU_LS_SIZE, lf); fclose(lf);
                  fprintf(stderr, "[SPU] dumped 256KB LS -> %s\n", dp); }
        fprintf(stderr, "[SPU] image_id=%d  GPR dump (r0..r127, hi64:lo64 of each quadword, preferred slot = _u32[0]):\n", ctx->image_id);
        for (int g = 0; g < 128; g++) {
            fprintf(stderr, " r%-3d=%08X %08X %08X %08X", g,
                    ctx->gpr[g]._u32[0], ctx->gpr[g]._u32[1],
                    ctx->gpr[g]._u32[2], ctx->gpr[g]._u32[3]);
            if ((g & 1) == 1) fprintf(stderr, "\n");
        }
        fprintf(stderr, "\n");
        /* echo the dispatch chain values the way func_00026DE0 computes them */
        { uint32_t bec0 = ctx->ls[0xBEC0]<<24 | ctx->ls[0xBEC1]<<16 | ctx->ls[0xBEC2]<<8 | ctx->ls[0xBEC3];
          fprintf(stderr, "[SPU] LS[0xBEC0].w0=0x%08X  LS[0x2d4e0:16]=%02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
            bec0,
            ctx->ls[0x2d4e0],ctx->ls[0x2d4e1],ctx->ls[0x2d4e2],ctx->ls[0x2d4e3],
            ctx->ls[0x2d4e4],ctx->ls[0x2d4e5],ctx->ls[0x2d4e6],ctx->ls[0x2d4e7],
            ctx->ls[0x2d4e8],ctx->ls[0x2d4e9],ctx->ls[0x2d4ea],ctx->ls[0x2d4eb],
            ctx->ls[0x2d4ec],ctx->ls[0x2d4ed],ctx->ls[0x2d4ee],ctx->ls[0x2d4ef]); }
    } }
    ctx->status = SPU_STATUS_STOPPED_BY_HALT;
}

/* ===========================================================================
 * Execution trace (for §3 validation: diff vs RPCS3 SPU interpreter)
 *
 * When the lifter is invoked with --trace, every emitted instruction is
 * surrounded by spu_trace_pc(ctx, PC) before execution and spu_trace_rt(
 * ctx, RT) after, for instructions whose destination is the rt slot. The
 * output is one line per event:
 *
 *     <PC-5hex>                          - PC about to execute
 *       r<rt> <hi-64hex> <lo-64hex>      - register written, post-state
 *
 * Direct to stderr by default; call spu_trace_init(path) once at startup
 * to redirect to a file. The format is intentionally minimal and stable
 * so a small converter can line it up against an RPCS3.log SPU trace.
 * ===========================================================================*/
static FILE* s_trace_fp = NULL;

void spu_trace_init(const char* path)
{
    if (!path || !*path) { s_trace_fp = stderr; return; }
    s_trace_fp = fopen(path, "w");
    if (!s_trace_fp) s_trace_fp = stderr;
}

/* Bounded by design: a --trace lift emits one call PER INSTRUCTION, so an image
 * that spins (a persistent SPURS policy module polling its job queue never
 * returns) would otherwise write stderr until the disk fills. The cap keeps the
 * useful part -- the entry path plus enough revolutions to show what the loop
 * tests -- and the tail IS the loop. SPU_TRACE_MAX=0 restores unbounded.
 * SPU_TRACE_FILE redirects off stderr so the trace does not interleave with the
 * boot log. */
/* Trace output is OPT-IN at runtime: a --trace lift bakes the calls into the
 * generated C forever, so a trace-lifted image shipped in a title build (LBP's
 * job kernel, kept from the WWS verification) would otherwise spew the
 * per-instruction log into every boot. Enable with SPU_TRACE=1 (stderr) or
 * SPU_TRACE_FILE=<path>. */
static long long s_trace_left = -1;     /* -1 uninit, -2 unbounded, 0 off */
/* Set when spu_trace_pc suppressed its line (gates below): the paired
 * spu_trace_rt call for the same instruction must also stay silent. */
static SPU_THREAD_LOCAL int s_trace_suppress;

void spu_trace_pc(spu_context* ctx, uint32_t pc)
{
    (void)ctx;
    /* SPU_TRACE_AT_WALL=1: hold the trace until the PPU's job-barrier probe
     * arms g_barrier_sync_watch, so the budget covers the post-ticket claim/
     * stage pass instead of boot-time idle polling. */
    { static int s_aw = -1;
      if (s_aw < 0) s_aw = getenv("SPU_TRACE_AT_WALL") ? 1 : 0;
      if (s_aw) { extern uint32_t g_barrier_sync_watch;
                  if (!g_barrier_sync_watch) { s_trace_suppress = 1; return; } } }
    /* SPU_TRACE_FLOWCTX=1: trace ONLY the run the SPURS_PM_FLOW tracer armed
     * (the stalled queue's spu0 dispatch) -- post-wall idle dispatches of the
     * other 13 jobmanager wids otherwise exhaust the budget in under a second. */
    { static int s_fc = -1;
      if (s_fc < 0) s_fc = getenv("SPU_TRACE_FLOWCTX") ? 1 : 0;
      if (s_fc) { extern void* volatile g_pm_flow_ctx;
                  if (g_pm_flow_ctx != (void*)ctx) { s_trace_suppress = 1; return; } } }
    /* SPU_TRACE_IMG=<n>: trace only contexts running image n (e.g. 1 = the
     * WWS job binary, to catch the crt corrupting the job's r3/r4 args). */
    { static int64_t s_ti = -2;
      if (s_ti == -2) { const char* e = getenv("SPU_TRACE_IMG");
                        s_ti = e ? atoll(e) : -1; }
      if (s_ti >= 0 && ctx->image_id != (int)s_ti) { s_trace_suppress = 1; return; } }
    s_trace_suppress = 0;
    if (s_trace_left < 0) {
        if (s_trace_left == -1) {
            const char* p = getenv("SPU_TRACE_FILE");
            if ((!p || !*p) && !getenv("SPU_TRACE")) { s_trace_left = 0; return; }
            if (p && *p && !s_trace_fp) spu_trace_init(p);
            const char* m = getenv("SPU_TRACE_MAX");
            s_trace_left = (m && *m) ? atoll(m) : 200000;
            if (s_trace_left == 0) s_trace_left = -2;   /* -2 = unbounded */
        }
    }
    if (!s_trace_fp) s_trace_fp = stderr;
    if (s_trace_left == 0) return;
    if (s_trace_left > 0 && --s_trace_left == 0) {
        fprintf(s_trace_fp, "-- SPU_TRACE_MAX reached; trace stopped --\n");
        fflush(s_trace_fp);
        return;
    }
    fprintf(s_trace_fp, "%05X\n", pc & SPU_LS_MASK);
}

void spu_trace_rt(spu_context* ctx, uint32_t rt)
{
    if (s_trace_suppress) return;          /* paired _pc line was gated out */
    if (s_trace_left == 0) return;         /* tracing off/stopped (see _pc) */
    if (!s_trace_fp) s_trace_fp = stderr;
    u128 v = ctx->gpr[rt & 0x7F];
    fprintf(s_trace_fp, "  r%-3u %016llX %016llX\n",
            (unsigned)(rt & 0x7F),
            (unsigned long long)v._u64[0],
            (unsigned long long)v._u64[1]);
}

#ifdef __cplusplus
}
#endif
