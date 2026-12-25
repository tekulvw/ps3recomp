#include "../../runtime/diagnostics/critical_trace.h"
/*
 * ps3recomp - cellGcmSys HLE module implementation
 *
 * Manages RSX initialization, display buffer registration, flip control,
 * command buffer control, tile/zcull configuration, IO memory mapping,
 * report/label areas, and address-to-offset translation.
 *
 * Actual rendering is handled elsewhere -- this module just tracks state.
 */

#include "rsx_live_draw.h"
#include "rsx_draw_engine.h"
#include "gcm_checked_completion.h"
#include "gcm_read_snapshot.h"
#include <errno.h>
#include "rsx_deferred_reports.h"
#include "rsx_ring_progress_observer.h"
#include "cellGcmSys.h"
#include "rsx_native_handoff.h"
#include "rsx_fifo_busy.h"
#include "../../runtime/platform/win32_compat.h"
#include "../../runtime/ppu/ppu_memory.h"   /* vm_write32 (translate + byte-swap, OOB-safe) */
#include "../../runtime/memory/vm.h"    /* VM_HLE_INJECT_BASE */
#include "../../runtime/spu/spu_coherency.h" /* the blit row copy's reservation bookkeeping */
#include "../../runtime/spu/spu_coh_section.h" /* host line read-modify-writes */
#include "rsx_commands.h"                    /* rsx_state, rsx_process_command_buffer */
#include "../../include/ps3emu/guest_call.h" /* g_ps3_guest_caller for direct handler dispatch */
#include "../../include/ps3emu/ps3_ftrace.h"  /* PS3_FTRACE timeline */

/* Guest EA of the GCM context (begin/end/current/callback) the title writes its
 * command stream into; recorded by cellGcmSetupContext, drained by the RSX. */
static u32 s_gcm_context_ea = 0;
static u32 s_fifo_getoff = 0;
static void gcm_sema_wait_clear(void);
static void* s_checked_completion_user;
static int (*s_checked_completion_ready)(void*);
static int (*s_checked_completion_flush)(void*);
static int gcm_checked_ref_mode(void);
static void gcm_checked_ref_fail(const char* why, u32 io);
static int gcm_checked_backend_ready(void) {
    return s_checked_completion_ready ?
        s_checked_completion_ready(s_checked_completion_user)==1 : rsx_draw_engine_checked_ready();
}
static u32 s_engine_barrier_reason;
#define GCM_BARRIER_REFERENCE 0x10050u
static int gcm_checked_backend_flush(void) {
    if(s_checked_completion_ready)
        return s_checked_completion_ready(s_checked_completion_user)==1 &&
               s_checked_completion_flush(s_checked_completion_user)==1;
    if(!rsx_draw_engine_enabled())return 0;
    const u32 outer=s_engine_barrier_reason;s_engine_barrier_reason=GCM_BARRIER_REFERENCE;
    const int ok=rsx_draw_engine_flush_checked()==1;s_engine_barrier_reason=outer;return ok;
}
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include "ps3emu/log_first.h"
#include <stdatomic.h>

/* Source-qualified, one-shot command publication. No work is done in the
 * ordinary path until an explicit producer arms an entry. The registry lock
 * is never held across user code or the owner/consumer lock hierarchy. */
#define GCM_NATIVE_HANDOFF_CAPACITY 64u
static SRWLOCK s_native_handoff_lock = SRWLOCK_INIT;
static atomic_uint s_native_handoff_count;
static uint64_t s_native_handoff_next = 1;
static struct {
    uint64_t cookie;
    uintptr_t vm_base_identity;
    unsigned phase; /* 1 armed, 2 published, 3 callback active */
    rsx_native_handoff_arm source;
    unsigned ring_writer;
    rsx_native_handoff_ring_arm ring;
    uint32_t writer_state[4];
    unsigned ring_watch; /* published at arm; judged at FIFO arrival */
    rsx_native_handoff_ring_watch watch;
    uint32_t flips_left;
} s_native_handoffs[GCM_NATIVE_HANDOFF_CAPACITY];
/* Error-only bounded context for the source-owned ring seam. These values
 * are copies of words already read by its checks, never fresh guest probes. */
static void gcm_native_ring_refusal(const char* stage,int status,const char* reason,
    uint64_t cookie,const rsx_native_handoff_ring_arm* a,const uint32_t expected[4],
    const uint32_t actual[4],unsigned phase,int header_checked,uint32_t header,uint32_t argument)
{
    static atomic_uint reported;
    unsigned n=atomic_load_explicit(&reported,memory_order_relaxed);
    while(n<8 && !atomic_compare_exchange_weak_explicit(&reported,&n,n+1,memory_order_relaxed,memory_order_relaxed)){}
    if(n>=8)return;
    fprintf(stderr,"[gcm native ring refusal] stage=%s status=%d reason=%s cookie=%llu source=%llu vm=%llu writer=%08x ring=%08x+%08x header_ea=%08x phase=%u expected_state=%08x,%08x,%08x,%08x actual_state=%08x,%08x,%08x,%08x header_checked=%d expected_words=%08x,%08x actual_words=%08x,%08x\n",
        stage,status,reason,(unsigned long long)cookie,(unsigned long long)a->source_observation,
        (unsigned long long)a->vm_identity,a->writer_state_ea,a->ring_begin_ea,a->ring_bytes,a->header_ea,phase,
        expected[0],expected[1],expected[2],expected[3],actual[0],actual[1],actual[2],actual[3],
        header_checked,a->expected_header,a->expected_argument,header,argument);
}
static void gcm_native_handoff_remove(unsigned i)
{
    memset(&s_native_handoffs[i], 0, sizeof(s_native_handoffs[i]));
    atomic_fetch_sub_explicit(&s_native_handoff_count, 1, memory_order_release);
}
int cellGcm_native_handoff_arm(const rsx_native_handoff_arm* source, uint64_t* cookie)
{
    if (cookie) *cookie = 0;
    if (!source || !cookie || source->abi_version != RSX_NATIVE_HANDOFF_ABI ||
        source->struct_size != sizeof(*source) || !source->consume || !source->source_observation ||
        !vm_base || !source->vm_identity ||
        !source->context_ea || (source->context_ea & 3u) || source->context_ea > UINT32_MAX - 16u ||
        !source->header_ea || (source->header_ea & 3u) || source->header_ea > UINT32_MAX - 8u ||
        /* One ordinary method with exactly one argument; no branches/fake opcodes. */
        (source->expected_header & 0xFFFF0003u) != 0x00040000u)
        return -1;
    AcquireSRWLockExclusive(&s_native_handoff_lock);
    int result = -4;
    if (vm_read32(source->context_ea + 8) != source->header_ea ||
        vm_read32(source->context_ea) > source->header_ea ||
        vm_read32(source->context_ea + 4) < source->header_ea + 8u) {
        result = -3;
    } else if (s_native_handoff_next != 0) {
        unsigned free_slot = GCM_NATIVE_HANDOFF_CAPACITY;
        int duplicate = 0;
        for (unsigned i = 0; i < GCM_NATIVE_HANDOFF_CAPACITY; ++i) {
            if (!s_native_handoffs[i].phase) free_slot = i;
            else if (s_native_handoffs[i].source.vm_identity == source->vm_identity &&
                     s_native_handoffs[i].source.header_ea == source->header_ea) duplicate = 1;
        }
        if (!duplicate && free_slot < GCM_NATIVE_HANDOFF_CAPACITY) {
            s_native_handoffs[free_slot].source = *source;
            s_native_handoffs[free_slot].vm_base_identity = (uintptr_t)vm_base;
            s_native_handoffs[free_slot].cookie = s_native_handoff_next++;
            s_native_handoffs[free_slot].phase = 1;
            *cookie = s_native_handoffs[free_slot].cookie;
            atomic_fetch_add_explicit(&s_native_handoff_count, 1, memory_order_release);
            result = 0;
        }
    }
    ReleaseSRWLockExclusive(&s_native_handoff_lock);
    return result;
}
int cellGcm_native_handoff_ring_arm(const rsx_native_handoff_ring_arm* source, uint64_t* cookie)
{
    if (cookie) *cookie = 0;
    const uint64_t limit = ppu_vm_size ? (uint64_t)ppu_vm_size : UINT64_C(0x100000000);
    if (!source || !cookie || source->abi_version != RSX_NATIVE_HANDOFF_ABI ||
        source->struct_size != sizeof(*source) || !source->consume || !source->source_observation ||
        !source->vm_identity || !vm_base || !source->writer_state_ea ||
        (source->writer_state_ea & 3u) || (uint64_t)source->writer_state_ea + 16u > limit ||
        !source->ring_begin_ea || (source->ring_begin_ea & 3u) || source->ring_bytes < 8u ||
        (source->ring_bytes & 3u) || (uint64_t)source->ring_begin_ea + source->ring_bytes > limit ||
        (source->header_ea & 3u) || source->header_ea < source->ring_begin_ea ||
        (uint64_t)source->header_ea + 8u > (uint64_t)source->ring_begin_ea + source->ring_bytes ||
        (source->expected_header & 0xFFFF0003u) != 0x00040000u)
        return -1;
    AcquireSRWLockExclusive(&s_native_handoff_lock);
    uint32_t state[4];
    for (unsigned n = 0; n < 4; ++n) state[n] = vm_read32(source->writer_state_ea + 4u * n);
    int result = -4;
    const char* reason = "cookie-exhausted";
    const uint64_t ring_end=(uint64_t)source->ring_begin_ea+source->ring_bytes;
    const int in_block=state[0]>=source->ring_begin_ea && state[0]<=source->header_ea &&
        state[1]>=source->header_ea+8u && (uint64_t)state[1]<=ring_end;
    /* Main's PPE allocator D12318/D128B4/D129E8 can wrap ONLY current to
     * the head, retaining begin/end/callback. Admit the observed final
     * 8192-byte tail shape; other out-of-block currents remain unsupported.
     * Publish still requires all four captured words to remain unchanged. */
    const int wrapped_tail=source->header_ea==source->ring_begin_ea &&
        source->ring_bytes>=0x4000u && state[0]>=source->ring_begin_ea &&
        (uint64_t)state[0]+0x2000u==ring_end &&
        (uint64_t)state[1]==(uint64_t)state[0]+0x1FECu;
    if (state[2] != source->header_ea || (!in_block && !wrapped_tail)) {
        result = -3;
        reason = "writer-state-bounds";
    } else if (s_native_handoff_next != 0) {
        unsigned free_slot = GCM_NATIVE_HANDOFF_CAPACITY;
        int duplicate = 0;
        for (unsigned i = 0; i < GCM_NATIVE_HANDOFF_CAPACITY; ++i) {
            if (!s_native_handoffs[i].phase) free_slot = i;
            else if (s_native_handoffs[i].source.vm_identity == source->vm_identity &&
                     s_native_handoffs[i].source.header_ea == source->header_ea) duplicate = 1;
        }
        reason = duplicate ? "duplicate-header" : "registry-capacity";
        if (!duplicate && free_slot < GCM_NATIVE_HANDOFF_CAPACITY) {
            rsx_native_handoff_arm* common = &s_native_handoffs[free_slot].source;
            common->abi_version = RSX_NATIVE_HANDOFF_ABI; common->struct_size = sizeof(*common);
            common->vm_identity = source->vm_identity; common->source_observation = source->source_observation;
            common->context_ea = 0; common->consume = NULL;
            common->header_ea = source->header_ea; common->expected_header = source->expected_header;
            common->expected_argument = source->expected_argument; common->userdata = source->userdata;
            s_native_handoffs[free_slot].ring_writer = 1;
            s_native_handoffs[free_slot].ring = *source;
            memcpy(s_native_handoffs[free_slot].writer_state, state, sizeof(state));
            s_native_handoffs[free_slot].vm_base_identity = (uintptr_t)vm_base;
            s_native_handoffs[free_slot].cookie = s_native_handoff_next++;
            s_native_handoffs[free_slot].phase = 1;
            *cookie = s_native_handoffs[free_slot].cookie;
            atomic_fetch_add_explicit(&s_native_handoff_count, 1, memory_order_release);
            result = 0;
        }
    }
    ReleaseSRWLockExclusive(&s_native_handoff_lock);
    if(result) { const uint32_t expected[4]={0};
        gcm_native_ring_refusal("arm",result,reason,0,source,expected,state,0,0,0,0); }
    return result;
}
int cellGcm_native_handoff_ring_publish(uint64_t cookie)
{
    if (!cookie) return -3;
    int result = -3;
    const char* reason = "cookie-not-found";
    rsx_native_handoff_ring_arm source={0};
    uint32_t expected[4]={0},actual[4]={0},header=0,argument=0;
    unsigned phase=0;int header_checked=0;
    AcquireSRWLockExclusive(&s_native_handoff_lock);
    for (unsigned i = 0; i < GCM_NATIVE_HANDOFF_CAPACITY; ++i) {
        if (s_native_handoffs[i].cookie != cookie) continue;
        const rsx_native_handoff_ring_arm* a = &s_native_handoffs[i].ring;
        source=*a;phase=s_native_handoffs[i].phase;
        memcpy(expected,s_native_handoffs[i].writer_state,sizeof(expected));
        reason=!s_native_handoffs[i].ring_writer ? "not-ring" : phase!=1 ? "phase" : "vm-base";
        if (s_native_handoffs[i].ring_writer && s_native_handoffs[i].phase == 1 &&
            s_native_handoffs[i].vm_base_identity == (uintptr_t)vm_base) {
            int same = 1;
            for (unsigned n = 0; n < 4; ++n) {
                actual[n]=vm_read32(a->writer_state_ea + 4u * n);
                if(actual[n]!=expected[n])same=0;
            }
            reason="writer-state-changed";
            if(same) {
                header=vm_read32(a->header_ea);header_checked=1;reason="header-word";
                if(header==a->expected_header) {
                    argument=vm_read32(a->header_ea+4u);header_checked=2;reason="argument-word";
                }
            }
            if (same && header_checked==2 && argument==a->expected_argument) {
                s_native_handoffs[i].phase = 2;
                result = 0;
            }
        }
        break;
    }
    ReleaseSRWLockExclusive(&s_native_handoff_lock);
    if(result)gcm_native_ring_refusal("publish",result,reason,cookie,&source,expected,actual,phase,header_checked,header,argument);
    return result;
}
int cellGcm_native_handoff_publish(uint64_t cookie)
{
    if (!cookie) return -3;
    int result = -3;
    AcquireSRWLockExclusive(&s_native_handoff_lock);
    for (unsigned i = 0; i < GCM_NATIVE_HANDOFF_CAPACITY; ++i) {
        if (s_native_handoffs[i].cookie != cookie) continue;
        const rsx_native_handoff_arm* a = &s_native_handoffs[i].source;
        if (!s_native_handoffs[i].ring_writer && s_native_handoffs[i].phase == 1 && s_native_handoffs[i].vm_base_identity == (uintptr_t)vm_base &&
            vm_read32(a->context_ea + 8) == a->header_ea + 8u &&
            vm_read32(a->header_ea) == a->expected_header &&
            vm_read32(a->header_ea + 4) == a->expected_argument) {
            s_native_handoffs[i].phase = 2;
            result = 0;
        }
        break;
    }
    ReleaseSRWLockExclusive(&s_native_handoff_lock);
    return result;
}
int cellGcm_native_handoff_ring_watch(const rsx_native_handoff_ring_watch* w, uint64_t* cookie)
{
    if (cookie) *cookie = 0;
    const uint64_t limit = ppu_vm_size ? (uint64_t)ppu_vm_size : UINT64_C(0x100000000);
    const uint64_t words = (w && (w->tail_mask[0] || w->tail_mask[1])) ? 16u : 8u;
    if (!w || !cookie || w->abi_version != RSX_NATIVE_HANDOFF_ABI ||
        w->struct_size != sizeof(*w) || !w->consume || !w->source_observation ||
        !w->vm_identity || !vm_base || !w->writer_state_ea ||
        (w->writer_state_ea & 3u) || (uint64_t)w->writer_state_ea + 16u > limit ||
        !w->ring_begin_ea || (w->ring_begin_ea & 3u) || w->ring_bytes < 8u ||
        (w->ring_bytes & 3u) || (uint64_t)w->ring_begin_ea + w->ring_bytes > limit ||
        (w->header_ea & 3u) || w->header_ea < w->ring_begin_ea ||
        (uint64_t)w->header_ea + words > (uint64_t)w->ring_begin_ea + w->ring_bytes ||
        (w->expected_header & 0xFFFF0003u) != 0x00040000u || w->reserved)
        return -1;
    AcquireSRWLockExclusive(&s_native_handoff_lock);
    int result = -4;
    if (s_native_handoff_next != 0) {
        unsigned free_slot = GCM_NATIVE_HANDOFF_CAPACITY;
        int duplicate = 0;
        for (unsigned i = 0; i < GCM_NATIVE_HANDOFF_CAPACITY; ++i) {
            if (!s_native_handoffs[i].phase) free_slot = i;
            else if (s_native_handoffs[i].source.vm_identity == w->vm_identity &&
                     s_native_handoffs[i].source.header_ea == w->header_ea) duplicate = 1;
        }
        if (!duplicate && free_slot < GCM_NATIVE_HANDOFF_CAPACITY) {
            rsx_native_handoff_arm* common = &s_native_handoffs[free_slot].source;
            common->abi_version = RSX_NATIVE_HANDOFF_ABI; common->struct_size = sizeof(*common);
            common->vm_identity = w->vm_identity; common->source_observation = w->source_observation;
            common->context_ea = 0; common->consume = NULL; common->header_ea = w->header_ea;
            common->expected_header = w->expected_header;
            common->expected_argument = w->expected_argument; common->userdata = w->userdata;
            s_native_handoffs[free_slot].ring_watch = 1;
            s_native_handoffs[free_slot].watch = *w;
            s_native_handoffs[free_slot].flips_left = w->max_flips;
            s_native_handoffs[free_slot].vm_base_identity = (uintptr_t)vm_base;
            s_native_handoffs[free_slot].cookie = s_native_handoff_next++;
            s_native_handoffs[free_slot].phase = 2; /* nothing to publish */
            *cookie = s_native_handoffs[free_slot].cookie;
            atomic_fetch_add_explicit(&s_native_handoff_count, 1, memory_order_release);
            result = 0;
        }
    }
    ReleaseSRWLockExclusive(&s_native_handoff_lock);
    return result;
}
/* Optional backend observer of watch outcomes (registry lock). */
static rsx_native_watch_observer_fn s_native_watch_observer;
static void* s_native_watch_observer_user;
int cellGcm_native_handoff_set_watch_observer(rsx_native_watch_observer_fn fn, void* userdata)
{
    int result = 0;
    AcquireSRWLockExclusive(&s_native_handoff_lock);
    if (fn && s_native_watch_observer &&
        (s_native_watch_observer != fn || s_native_watch_observer_user != userdata)) result = -4;
    else { s_native_watch_observer = fn; s_native_watch_observer_user = fn ? userdata : NULL; }
    ReleaseSRWLockExclusive(&s_native_handoff_lock);
    return result;
}
/* One watch outcome, copied under the registry lock with its entry held in
 * phase 3, and reported outside it. */
typedef struct gcm_native_watch_report {
    uint64_t cookie;
    unsigned slot;
    int32_t status;
    rsx_native_handoff_ring_watch watch;
    uint32_t header, argument;
    rsx_native_watch_observer_fn observer;
    void* observer_user;
} gcm_native_watch_report;
static void gcm_native_watch_take(unsigned i, int32_t status, uint32_t header,
    uint32_t argument, gcm_native_watch_report* out)
{
    s_native_handoffs[i].phase = 3;
    out->cookie = s_native_handoffs[i].cookie; out->slot = i; out->status = status;
    out->watch = s_native_handoffs[i].watch; out->header = header; out->argument = argument;
    out->observer = s_native_watch_observer; out->observer_user = s_native_watch_observer_user;
}
static void gcm_native_watch_report_one(const gcm_native_watch_report* r, u32 get, u32 put)
{
    rsx_native_handoff_ring_event owned = {0};
    owned.abi_version = RSX_NATIVE_HANDOFF_ABI; owned.struct_size = sizeof(owned);
    rsx_native_handoff_event* e = &owned.source;
    e->abi_version = RSX_NATIVE_HANDOFF_ABI; e->struct_size = sizeof(*e);
    e->cookie = r->cookie; e->vm_identity = r->watch.vm_identity;
    e->vm_base_identity = (uint64_t)(uintptr_t)vm_base;
    e->source_observation = r->watch.source_observation;
    e->header_ea = r->watch.header_ea; e->header = r->header; e->argument = r->argument;
    e->fifo_get = get; e->fifo_put = put;
    if (r->status == RSX_NATIVE_WATCH_ARRIVED) rsx_draw_engine_native_source_target(&e->target);
    owned.writer_state_ea = r->watch.writer_state_ea;
    owned.ring_begin_ea = r->watch.ring_begin_ea; owned.ring_bytes = r->watch.ring_bytes;
    rsx_fifo_busy_enter(RSX_FIFO_BUSY_HANDOFF);
    if (r->observer) r->observer(r->observer_user, r->cookie, r->status, RSX_NATIVE_WATCH_BEFORE_CONSUME);
    r->watch.consume(r->watch.userdata, &owned, r->status);
    if (r->observer) r->observer(r->observer_user, r->cookie, r->status, RSX_NATIVE_WATCH_AFTER_CONSUME);
    rsx_fifo_busy_leave(RSX_FIFO_BUSY_HANDOFF);
    AcquireSRWLockExclusive(&s_native_handoff_lock);
    if (s_native_handoffs[r->slot].cookie == r->cookie) gcm_native_handoff_remove(r->slot);
    ReleaseSRWLockExclusive(&s_native_handoff_lock);
}
/* Judge pending watches at a consumer event, then report the retired ones
 * outside the lock. kind 0: a JUMP from_ea -> to_ea leaves the ring span
 * before a header; kind 1: resynchronisation skips every header; kind 2: a
 * FIFO flip counts down max_flips. A changed VM base retires any watch. */
static void gcm_native_watch_sweep(int kind, u32 from_ea, u32 to_ea, u32 get, u32 put)
{
    if (!atomic_load_explicit(&s_native_handoff_count, memory_order_acquire)) return;
    gcm_native_watch_report reports[GCM_NATIVE_HANDOFF_CAPACITY];
    unsigned n = 0;
    AcquireSRWLockExclusive(&s_native_handoff_lock);
    for (unsigned i = 0; i < GCM_NATIVE_HANDOFF_CAPACITY; ++i) {
        if (!s_native_handoffs[i].ring_watch || s_native_handoffs[i].phase != 2) continue;
        const rsx_native_handoff_ring_watch* w = &s_native_handoffs[i].watch;
        int32_t status = 1;
        if (s_native_handoffs[i].vm_base_identity != (uintptr_t)vm_base) {
            status = RSX_NATIVE_WATCH_VM_RETIRED;
        } else if (kind == 0) { /* JUMP from_ea -> to_ea */
            const uint64_t end = (uint64_t)w->ring_begin_ea + w->ring_bytes;
            if (from_ea >= w->ring_begin_ea && from_ea < w->header_ea &&
                (to_ea <= from_ea || to_ea > w->header_ea || (uint64_t)to_ea >= end))
                status = RSX_NATIVE_WATCH_SKIPPED;
        } else if (kind == 1) { /* resynchronisation */
            status = RSX_NATIVE_WATCH_SKIPPED;
        } else if (kind == 2 && s_native_handoffs[i].flips_left) { /* flip */
            if (--s_native_handoffs[i].flips_left == 0) status = RSX_NATIVE_WATCH_EXPIRED;
        }
        if (status <= 0) gcm_native_watch_take(i, status, 0, 0, &reports[n++]);
    }
    ReleaseSRWLockExclusive(&s_native_handoff_lock);
    for (unsigned k = 0; k < n; ++k) gcm_native_watch_report_one(&reports[k], get, put);
}
int cellGcm_native_handoff_cancel(uint64_t cookie)
{
    if (!cookie) return -3;
    int result = -3;
    AcquireSRWLockExclusive(&s_native_handoff_lock);
    for (unsigned i = 0; i < GCM_NATIVE_HANDOFF_CAPACITY; ++i) {
        if (s_native_handoffs[i].cookie != cookie) continue;
        if (s_native_handoffs[i].phase == 3) result = -4;
        else { gcm_native_handoff_remove(i); result = 0; }
        break;
    }
    ReleaseSRWLockExclusive(&s_native_handoff_lock);
    return result;
}
/* 1 waits for the armed actual writer; 0 allows ordinary decoding. */
static int gcm_native_handoff_consume(u32 ea, u32 get, u32 put)
{
    if (!atomic_load_explicit(&s_native_handoff_count, memory_order_acquire)) return 0;
    rsx_native_handoff_arm source;
    rsx_native_handoff_ring_arm ring = {0};
    unsigned ring_writer = 0;
    uint64_t cookie = 0;
    unsigned slot = GCM_NATIVE_HANDOFF_CAPACITY;
    int waiting = 0;
    gcm_native_watch_report watched;
    int watch_due = 0;
    AcquireSRWLockExclusive(&s_native_handoff_lock);
    for (unsigned i = 0; i < GCM_NATIVE_HANDOFF_CAPACITY; ++i) {
        if (!s_native_handoffs[i].phase || s_native_handoffs[i].source.header_ea != ea) continue;
        if (s_native_handoffs[i].ring_watch) {
            if (s_native_handoffs[i].phase != 2) break; /* already reporting */
            const rsx_native_handoff_ring_watch* w = &s_native_handoffs[i].watch;
            if (s_native_handoffs[i].vm_base_identity != (uintptr_t)vm_base) {
                gcm_native_watch_take(i, RSX_NATIVE_WATCH_VM_RETIRED, 0, 0, &watched);
            } else {
                const uint32_t header = vm_read32(ea), argument = vm_read32(ea + 4);
                int same = header == w->expected_header && argument == w->expected_argument;
                for (unsigned n = 0; n < 2; ++n)
                    if (w->tail_mask[n] &&
                        ((vm_read32(ea + 8u + 4u * n) ^ w->expected_tail[n]) & w->tail_mask[n]))
                        same = 0;
                gcm_native_watch_take(i, same ? RSX_NATIVE_WATCH_ARRIVED : RSX_NATIVE_WATCH_MISMATCH,
                                      header, argument, &watched);
            }
            watch_due = 1;
            break;
        }
        source = s_native_handoffs[i].source;
        ring_writer = s_native_handoffs[i].ring_writer;
        if (ring_writer) ring = s_native_handoffs[i].ring;
        if (s_native_handoffs[i].vm_base_identity != (uintptr_t)vm_base) {
            gcm_native_handoff_remove(i);
        } else if (s_native_handoffs[i].phase == 1) {
            waiting = 1;
        } else if (s_native_handoffs[i].phase == 2) {
            if (vm_read32(ea) != source.expected_header || vm_read32(ea + 4) != source.expected_argument) {
                gcm_native_handoff_remove(i);
            } else {
                s_native_handoffs[i].phase = 3;
                cookie = s_native_handoffs[i].cookie;
                slot = i;
            }
        }
        break;
    }
    ReleaseSRWLockExclusive(&s_native_handoff_lock);
    if (watch_due) gcm_native_watch_report_one(&watched, get, put);
    if (cookie) {
        rsx_native_handoff_event event = {0};
        event.abi_version = RSX_NATIVE_HANDOFF_ABI;
        event.struct_size = sizeof(event);
        event.cookie = cookie;
        event.vm_identity = source.vm_identity;
        event.vm_base_identity = (uint64_t)(uintptr_t)vm_base;
        event.source_observation = source.source_observation;
        event.context_ea = source.context_ea;
        event.header_ea = ea;
        event.header = source.expected_header;
        event.argument = source.expected_argument;
        event.fifo_get = get;
        event.fifo_put = put;
        rsx_draw_engine_native_source_target(&event.target);
        if (ring_writer) {
            rsx_native_handoff_ring_event owned = {0};
            owned.abi_version = RSX_NATIVE_HANDOFF_ABI; owned.struct_size = sizeof(owned);
            owned.source = event; owned.writer_state_ea = ring.writer_state_ea;
            owned.ring_begin_ea = ring.ring_begin_ea; owned.ring_bytes = ring.ring_bytes;
            rsx_fifo_busy_enter(RSX_FIFO_BUSY_HANDOFF);
            ring.consume(ring.userdata, &owned);
            rsx_fifo_busy_leave(RSX_FIFO_BUSY_HANDOFF);
        } else {
            rsx_fifo_busy_enter(RSX_FIFO_BUSY_HANDOFF);
            source.consume(source.userdata, &event);
            rsx_fifo_busy_leave(RSX_FIFO_BUSY_HANDOFF);
        }
        AcquireSRWLockExclusive(&s_native_handoff_lock);
        gcm_native_handoff_remove(slot);
        ReleaseSRWLockExclusive(&s_native_handoff_lock);
    }
    return waiting;
}

/* Explicitly initialized by the application before guest/consumer threads.
 * Only launch-static diagnostic configuration is frozen. Runtime diagnostic
 * control files and all FIFO/guest state retain their existing behavior. */
static atomic_int s_native_consumer;
static int s_native_checked_ref,s_native_drain_debug;
/* Startup-only publication, before any PPU worker. Never changed thereafter;
 * the generated-code store seam compares only this exact control address. */
uint32_t g_gcm_consumer_put_wake_ea;
static SRWLOCK s_consumer_config_lock = SRWLOCK_INIT;
static int s_consumer_config_initialized;
int cellGcm_native_consumer_enabled(void) {
    return atomic_load_explicit(&s_native_consumer,memory_order_acquire);
}
static int gcm_drain_debug(void) {
    return cellGcm_native_consumer_enabled() ? s_native_drain_debug : getenv("GCM_DRAINDBG") != NULL;
}

static _Atomic(rsx_ring_progress_observer_fn) s_ring_observer;
static _Atomic(uint32_t) s_ring_target,s_ring_issue_ea,s_ring_issue_value;
static _Atomic(uint64_t) s_ring_snapshot_target;
static struct { _Atomic(uint64_t) ticket; _Atomic(uint32_t) completed; uint32_t ea,value; } s_ring_tickets[64];
void rsx_ring_progress_observer_set(uint32_t ea,rsx_ring_progress_observer_fn fn){
    atomic_store_explicit(&s_ring_observer,NULL,memory_order_release);
    atomic_store_explicit(&s_ring_target,ea,memory_order_release);
    atomic_store_explicit(&s_ring_observer,fn,memory_order_release);
}
static uint32_t ring_target(void){
    if(!atomic_load_explicit(&s_ring_observer,memory_order_acquire))return 0;
    return atomic_load_explicit(&s_ring_target,memory_order_acquire);
}
static void ring_note(uint32_t kind,uint32_t ea,uint32_t value,uint64_t ticket,uint64_t aux){
    rsx_ring_progress_observer_fn fn=atomic_load_explicit(&s_ring_observer,memory_order_acquire);
    if(fn&&ea&&ea==atomic_load_explicit(&s_ring_target,memory_order_acquire))fn(kind,ea,value,ticket,aux);
}
/* Only the serialized consumer inserts tickets. Setter never mutates this
 * table, so arming from an SPU cannot race its plain ea/value payload. */
static void ring_track(uint32_t ea,uint32_t value,uint64_t ticket){
    if(!ticket||ea!=ring_target())return;
    for(unsigned i=0;i<64;i++){
        uint64_t old=atomic_load_explicit(&s_ring_tickets[i].ticket,memory_order_acquire);
        if(old==ticket)return;
        if(!old){s_ring_tickets[i].ea=ea;s_ring_tickets[i].value=value;
            atomic_store_explicit(&s_ring_tickets[i].ticket,ticket,memory_order_release);return;}
    }
    ring_note(RSX_RING_TRACK_OVERFLOW,ea,value,ticket,64);
}
void rsx_ring_progress_metal_committed(uint64_t ticket,uint64_t records){
    uint32_t ea=atomic_load_explicit(&s_ring_issue_ea,memory_order_acquire);
    if(!ea||ea!=ring_target())return;
    uint32_t value=atomic_load_explicit(&s_ring_issue_value,memory_order_relaxed);
    ring_track(ea,value,ticket);ring_note(RSX_RING_METAL_COMMIT,ea,value,ticket,records);
}
void rsx_ring_progress_metal_completed(uint64_t ticket,uint64_t status){
    uint32_t target=ring_target();if(!target)return;
    for(unsigned i=0;i<64;i++)if(atomic_load_explicit(&s_ring_tickets[i].ticket,memory_order_acquire)==ticket){
        if(s_ring_tickets[i].ea==target&&!atomic_exchange_explicit(&s_ring_tickets[i].completed,1,memory_order_acq_rel))
            ring_note(RSX_RING_METAL_COMPLETE,target,s_ring_tickets[i].value,ticket,status);
        return;
    }
}

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

/* Experimental consumer lease also covers presentation and guest lifetime
 * transitions. No GPU callback publishes into guest memory. */
static SRWLOCK s_gcm_fifo_lock = SRWLOCK_INIT;
static _Thread_local unsigned s_consumer_depth;
static int s_deferred_reports;
static int s_live_report_batch;
/* PS3RECOMP_RSX_EARLY_LABEL_RELEASE=1 applies label releases and the SDK's
 * synthesized reports at their FIFO position instead of at GPU completion.
 * PS3RECOMP_RSX_EARLY_FIFO_SYNC=1 (with it) also stops the FIFO-ordered
 * SET_REFERENCE, NV406E ACQUIRE and NV0039 copy from waiting for the GPU.
 * Both rest on two renderer facts (docs/RSX_EARLY_LABEL_RELEASE.md): every
 * GPU input is copied out of guest memory when it is recorded, and GPU
 * results reach guest memory only through explicit synchronous readbacks at
 * their own stream position. Draw-engine deferred path only; default off. */
static int s_early_release;
/* PS3RECOMP_RSX_EARLY_LAZY_ISSUE=1 (default off; with early label release
 * only): a FIFO pass no longer ends by issuing its queued report records.
 * With every queued record already applied at its FIFO position, an issue
 * only asks the backend for a completion ticket to verify them, and on the
 * batched Vulkan engine every ticket submits the open batch (ending a merged
 * render pass); a frame took one per pass. The records are issued when the
 * batch fills (PS3RECOMP_RSX_DEFERRED_REPORT_BATCH), at a dependency, at
 * capacity, or at a pass that ends with one still unapplied (gated), which
 * keeps its publication latency as before. */
static int s_lazy_issue;
static int s_early_fifo_sync;
#define GCM_FRAME_RING 16u
static u64 s_frame_ticket[GCM_FRAME_RING];
static u64 s_frame_count,s_frame_waits,s_frame_wait_ns,s_frame_wait_max_ns;
static u32 s_frames_ahead=3;
static int s_frame_log;
/* Every queued LIVE record belongs to this one physical renderer lifetime.
 * Cleared only after the entire consumer-owned queue has published. */
static uint64_t s_report_live_lifetime;
static int s_query_observe;
static rsx_deferred_report_queue s_reports = {.generation=1};
static u32 s_backend_label_offset;
static u32 s_backend_label_dma;
static int gcm_reports_dependency(void);
static int gcm_engine_report_barrier(void);
static int gcm_reports_progress(int wait,int issue);
static int gcm_reports_live(void) { return s_live_report_batch && rsx_live_draw_enabled(); }
static int gcm_reports_sync_barrier_at(u32 reason);
#define gcm_reports_sync_barrier() gcm_reports_sync_barrier_at(__LINE__)
void cellGcm_rsx_consumer_begin(void) {
    if (s_deferred_reports && s_consumer_depth++ == 0) {
        rsx_fifo_busy_enter(RSX_FIFO_BUSY_LEASE_WAIT);
        AcquireSRWLockExclusive(&s_gcm_fifo_lock);
        rsx_fifo_busy_leave(RSX_FIFO_BUSY_LEASE_WAIT);
    }
}
void cellGcm_rsx_consumer_end(void) {
    if (s_deferred_reports && --s_consumer_depth == 0)
        ReleaseSRWLockExclusive(&s_gcm_fifo_lock);
}
static int gcm_report_vm_begin(uint64_t ea,uint64_t size) {
    cellGcm_rsx_consumer_begin();
    if (g_sys_memory_native_live && g_sys_memory_native_live(ea,size)) {
        fprintf(stderr,"[native output] VM transition refused: release owned native arena first ea=%llx size=%llx\n",(unsigned long long)ea,(unsigned long long)size);
        cellGcm_rsx_consumer_end();return 0;
    }
    if(gcm_reports_live()&&!gcm_reports_progress(1,1)){
        cellGcm_rsx_consumer_end();return 0;
    }
    if (s_reports.failed || rsx_reports_overlap(&s_reports,ea,size)) {
        fprintf(stderr,"[deferred reports] rejected overlapping VM transition ea=%llx size=%llx pending=%u failed=%u\n",
            (unsigned long long)ea,(unsigned long long)size,s_reports.count,s_reports.failed);
        cellGcm_rsx_consumer_end();return 0;
    }
    return 1;
}
static SRWLOCK s_deferred_init_lock = SRWLOCK_INIT;
static int s_deferred_initialized;
#if defined(__GNUC__)
__attribute__((constructor))
#endif
static void gcm_deferred_initialize(void) {
    AcquireSRWLockExclusive(&s_deferred_init_lock);
    if(s_deferred_initialized){ReleaseSRWLockExclusive(&s_deferred_init_lock);return;}
    const char *q=getenv("PS3RECOMP_RSX_QUERY_OBSERVE");s_query_observe=q&&!strcmp(q,"1");
    const char *e=getenv("PS3RECOMP_RSX_DEFERRED_REPORTS");
    s_deferred_reports=e && !strcmp(e,"1");
    {const char *live=getenv("PS3RECOMP_GCM_LIVE_REPORT_BATCH");
     s_live_report_batch=s_deferred_reports&&live&&!strcmp(live,"1");}
    /* PS3RECOMP_RSX_DEFERRED_REPORT_BATCH=<n>: issue after n unissued
     * records instead of RSX_DEFERRED_REPORT_BATCH (1..1024). */
    { const char *b=getenv("PS3RECOMP_RSX_DEFERRED_REPORT_BATCH");
      const long n=b?strtol(b,NULL,0):0;
      if(n>0&&n<=(long)RSX_DEFERRED_REPORT_CAPACITY)s_reports.batch=(uint32_t)n; }
    /* PS3RECOMP_RSX_DEFERRED_REPORT_CAPACITY=<n> (default 1024, up to 8192):
     * how many records may be queued before a push waits for completion. In
     * early mode applied records stay queued only to verify their completion,
     * so a larger bound lets the consumer run on while the GPU is behind; the
     * frames-ahead bound still limits how far. */
    { const char *c=getenv("PS3RECOMP_RSX_DEFERRED_REPORT_CAPACITY");
      const long n=c?strtol(c,NULL,0):0;
      if(n>=(long)RSX_DEFERRED_REPORT_CAPACITY&&n<=(long)RSX_DEFERRED_REPORT_STORAGE)s_reports.capacity=(uint32_t)n;
      else if(c)fprintf(stderr,"[deferred reports] ignored PS3RECOMP_RSX_DEFERRED_REPORT_CAPACITY=%s (allowed %u..%u)\n",c,RSX_DEFERRED_REPORT_CAPACITY,RSX_DEFERRED_REPORT_STORAGE); }
    { const char *a=getenv("PS3RECOMP_RSX_EARLY_LABEL_RELEASE"),*y=getenv("PS3RECOMP_RSX_EARLY_FIFO_SYNC");
      const int want=a&&!strcmp(a,"1"),want_sync=y&&!strcmp(y,"1");
      if((want||want_sync)&&(!s_deferred_reports||s_live_report_batch))
          fprintf(stderr,"[early release] refused: requires PS3RECOMP_RSX_DEFERRED_REPORTS=1 on the draw-engine path without PS3RECOMP_GCM_LIVE_REPORT_BATCH\n");
      else if(want_sync&&!want)
          fprintf(stderr,"[early release] refused: PS3RECOMP_RSX_EARLY_FIFO_SYNC requires PS3RECOMP_RSX_EARLY_LABEL_RELEASE=1\n");
      else{s_early_release=want;s_early_fifo_sync=want&&want_sync;}
      { const char *z=getenv("PS3RECOMP_RSX_EARLY_LAZY_ISSUE"); s_lazy_issue=s_early_release&&z&&!strcmp(z,"1"); }
      s_reports.early_mode=(uint32_t)s_early_release;
      { const char *f=getenv("PS3RECOMP_RSX_MAX_FRAMES_AHEAD"),*l=getenv("PS3RECOMP_RSX_INFLIGHT_LOG");
        if(f){const long n=strtol(f,NULL,0);s_frames_ahead=n<0?0u:n>(long)GCM_FRAME_RING-1?GCM_FRAME_RING-1u:(u32)n;}
        s_frame_log=l&&!strcmp(l,"1"); }
      if(s_early_release)
          fprintf(stderr,"[early release] labels and synthesized reports publish at FIFO position%s; completion still verified; frames ahead of GPU completion bounded to %u%s\n",
              s_early_fifo_sync?"; SET_REFERENCE/ACQUIRE/NV0039 do not wait for the GPU":"",s_frames_ahead,s_frames_ahead?"":" (unbounded)"); }
    if (s_deferred_reports) {
        rsx_draw_engine_set_report_barrier(gcm_engine_report_barrier);
        if(s_live_report_batch){
            if(!rsx_live_draw_set_report_lease(cellGcm_rsx_consumer_begin,cellGcm_rsx_consumer_end))s_reports.failed=1;
            rsx_live_draw_set_report_barrier(gcm_reports_dependency);
        }
        ps3_vm_release_guard.begin=gcm_report_vm_begin;
        ps3_vm_release_guard.end=cellGcm_rsx_consumer_end;
        fprintf(stderr,"[deferred reports] enabled batch=%u capacity=%u consumer-owned genuine completion\n",
            s_reports.batch?s_reports.batch:RSX_DEFERRED_REPORT_BATCH,rsx_reports_capacity(&s_reports));
    }
    s_deferred_initialized=1;
    ReleaseSRWLockExclusive(&s_deferred_init_lock);
}

/* ---------------------------------------------------------------------------
 * Timestamp helpers (same pattern as sys_timer)
 * -----------------------------------------------------------------------*/

#ifdef _WIN32
static LARGE_INTEGER s_qpc_freq;
static int           s_qpc_init = 0;

static void ensure_qpc_init(void)
{
    if (!s_qpc_init) {
        QueryPerformanceFrequency(&s_qpc_freq);
        s_qpc_init = 1;
    }
}

static u64 get_timestamp_ns(void)
{
    LARGE_INTEGER now;
    ensure_qpc_init();
    QueryPerformanceCounter(&now);
    /* Convert to nanoseconds: (count * 1e9) / freq */
    return (u64)((double)now.QuadPart * 1000000000.0 / (double)s_qpc_freq.QuadPart);
}
#else
static u64 get_timestamp_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000000ULL + (u64)ts.tv_nsec;
}
#endif

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

static int  s_gcm_initialized = 0;
static u32  s_flip_mode   = CELL_GCM_DISPLAY_VSYNC;
static u32  s_flip_status = CELL_GCM_FLIP_STATUS_DONE;
/* Flip requests (each puts the status back to WAITING) and the request a
 * pending flip completion was marked for: a completion delivered late must not
 * mark DONE a flip requested after it (see ppu_gcm_pump). */
static volatile u32 s_flip_req_seq, s_flip_tick_seq;
/* The status's read-modify-write transitions (request, tick, completion) run
 * on different threads; without a lock a completion could read "no newer
 * request" just before a request stored WAITING and then overwrite it. */
#ifdef _WIN32
static volatile LONG s_flip_lock;
#define FLIP_LOCK()   do { while (InterlockedCompareExchange(&s_flip_lock, 1, 0)) YieldProcessor(); } while (0)
#define FLIP_UNLOCK() InterlockedExchange(&s_flip_lock, 0)
#else
static volatile int s_flip_lock;
#define FLIP_LOCK()   do { while (__atomic_exchange_n(&s_flip_lock, 1, __ATOMIC_ACQUIRE)) {} } while (0)
#define FLIP_UNLOCK() __atomic_store_n(&s_flip_lock, 0, __ATOMIC_RELEASE)
#endif

/* Count of guest flip requests (SetFlipCommand / SetPrepareFlip). The present
 * loop uses this as the frame boundary: presenting only when a flip arrived
 * keeps partially-drained frames off screen (the ticker otherwise presents on
 * a fixed 16ms clock, and a drain that catches the guest mid-frame -- e.g.
 * while it's blocked in the FIFO-wrap recycle callback -- would show a
 * clear+few-draws frame as a visible flicker). */
#include "gcm_flip_receipt_state.h"
static GcmFlipReceiptState s_flip_receipts=GCM_FLIP_RECEIPT_STATE_INIT;

u32 cellGcm_flip_request_count(void)
{
    CellGcmFlipReceipt receipt;
    gcm_flip_receipt_latest(&s_flip_receipts,&receipt);
    return receipt.flip_count;
}
static u32  s_debug_level = CELL_GCM_DEBUG_LEVEL0;

/* Display buffers */
static CellGcmDisplayInfo s_display_buffers[CELL_GCM_MAX_DISPLAY_BUFFER_NUM];
static int s_display_buffer_set[CELL_GCM_MAX_DISPLAY_BUFFER_NUM];
static u32 s_current_display_buffer_id = 0;
/* Set by the flip (guest thread, at a get==put frame boundary); consumed by
 * the ticker, which presents the accumulated batch BEFORE draining further --
 * presenting on a raw flip-count change raced the drain and showed empty or
 * mixed batches (wave: black flashes, layout flicker). */
/* Pending status and identity are consumed together under the receipt lock. */
/* A flip _cellGcmSetFlipCommand queued in the FIFO: | bufferId, bit 8 = ours. */
#define GCM_FLIP_MARKER 0xFEAD0100u
/* Flips queued into the command stream by gcm_flip_into_fifo, and how many of
 * those markers the drain has reached. The RSX completes a flip when it
 * executes it; until the drain reaches the marker, the flip has not happened,
 * however many vblanks go by. */
static volatile u32 s_fifo_flips_queued = 0, s_fifo_flips_reached = 0;
static u32 s_fifo_flips_completed = 0;   /* reached count at the last completion */
/* A flip requested outside the command stream (cellGcmSetFlipCommand, or a
 * 0xFEAD word the drain met), not completed yet. */
static volatile int s_flip_direct_pending = 0;

/* May this beat complete a flip? Yes if the drain has executed a flip marker
 * since the last completion, or if a flip that never went through the stream
 * is waiting. A flip that is queued, or written but not yet flushed, does not
 * hold back the completion of one already executed: the RSX reports the flip
 * it did, not the ones still ahead of it. With no flip outstanding there is
 * nothing to complete: Twisted Metal resets the flip status, takes about a
 * second to build its next frame here, then queues the flip, and a beat in
 * between that reported a flip made it take the new one for done. It then
 * rebuilt the command segment the walker was still waiting in. */
static int gcm_flip_executed_take(void)
{
    const u32 r = s_fifo_flips_reached;
    if (r != s_fifo_flips_completed) { s_fifo_flips_completed = r; return 1; }
    if (s_flip_direct_pending) { s_flip_direct_pending = 0; return 1; }
    return 0;
}
static int s_flip_pacing = -1;              /* PS3RECOMP_GCM_FLIP_PACING: -1 unread, 0 fixed, 1 adaptive */
static void gcm_flip_adaptive_poll(void);   /* below */
/* ponytail: fixed headroom, far above one frame's commands (Simpsons ~10 KB);
 * derive it from the observed per-frame volume if a title outgrows it. */
#define GCM_FLIP_WRAP_BYTES 0x40000u

int cellGcm_take_flip_receipt(CellGcmFlipReceipt *out)
{
    return gcm_flip_receipt_take(&s_flip_receipts,out);
}

int cellGcm_latest_flip_receipt(CellGcmFlipReceipt *out)
{
    return gcm_flip_receipt_latest(&s_flip_receipts,out);
}

int cellGcm_take_flip_pending(void)
{
    return gcm_flip_receipt_take(&s_flip_receipts,NULL);
}

/* The flip now names this buffer. The shared draw engine presents on the
 * host's call and only learns a buffer from 0xE944 by itself, so it would
 * keep presenting display buffer 0 for a title that flips through 0xFEAD. */
static void gcm_set_current_display_buffer(u32 bufferId)
{
    s_current_display_buffer_id = bufferId;
    if (rsx_draw_engine_enabled())
        rsx_draw_engine_note_flip(bufferId);
}


/* Configuration */
static CellGcmConfig s_config;
/* Offset pages (1MB) known to be LOCAL-memory-derived (set by
 * cellGcmAddressToOffset when the guest converts a localAddress-range EA). */
static u8 s_local_offset_page[1024];

/* Command buffer control */
static CellGcmControl s_control;

/* Offset table storage
 *
 * set_offset_table/clear_offset_table keep these two host arrays in step with
 * the IO mappings, and that part was always fine. What was not: the tables
 * cellGcmGetOffsetTable hands out are indexed BY THE GUEST --
 * ioAddress[ea >> 20] and eaAddress[io >> 20] -- and it handed over 64-bit host
 * pointers through a struct whose guest form is two 4-byte fields, so the title
 * got two truncated addresses pointing at nothing it could read.
 *
 * The guest-visible copy lives in the reserved GCM window alongside the label
 * and control blocks, published on each call. 4096 pages covers the 4 GiB
 * address space at 1 MiB granularity, 8 KiB a side, and this is not a hot path.
 * 0xFFFF means "not mapped", as it does in the host tables. */
/* Default home for the HLE-visible GCM window; a port overrides it before
 * running guest code when its title claims this address range. */
uint32_t ppu_hle_inject_base = 0x20000000u;

static u16 s_io_address_table[65536];
static u16 s_ea_address_table[65536];

#define GCM_OFFSET_TABLE_PAGES   4096u                 /* 4 GiB / 1 MiB       */
#define GCM_OFFSET_TABLE_IO_ADDR (VM_HLE_INJECT_BASE + 0x3000u)           /* ea >> 20  -> io>>20 */
#define GCM_OFFSET_TABLE_EA_ADDR (VM_HLE_INJECT_BASE + 0x5000u)           /* io >> 20  -> ea>>20 */

/* Local memory bump allocator */
static u32 s_local_mem_allocated = 0;  /* next free offset in local memory */

/* IO memory mapping table */
typedef struct IoMapping {
    u32 ea;         /* effective address in main memory */
    u32 io;         /* IO offset (RSX-visible) */
    u32 size;       /* size of mapping */
    int active;     /* 1 if this slot is in use */
} IoMapping;

static IoMapping s_io_mappings[CELL_GCM_MAX_IO_MAPPINGS];
static int s_io_mapping_count = 0;
static u64 s_native_io_generations[CELL_GCM_MAX_IO_MAPPINGS];
static sys_memory_native_allocation s_native_io_allocations[CELL_GCM_MAX_IO_MAPPINGS];
static u64 s_native_io_generation;
static int native_io_overlap(u32 ea,u32 io,u32 size,int use_ea,int use_io) {
    for(int i=0;i<CELL_GCM_MAX_IO_MAPPINGS;++i){
        const IoMapping* m=&s_io_mappings[i];
        if(s_native_io_generations[i]&&m->active&&
           ((use_ea&&(u64)ea<(u64)m->ea+m->size&&(u64)m->ea<(u64)ea+size)||
            (use_io&&(u64)io<(u64)m->io+m->size&&(u64)m->io<(u64)io+size)))return 1;
    }
    return 0;
}
/* One past the highest slot ever handed out since the table was last cleared:
 * every active slot is below it. Slots are taken first-free, so it stays at
 * the peak number of simultaneous mappings. Lets gcm_ea2io_range(), which runs
 * on every SPU PUT, skip the never-used tail of the table. It only grows
 * between resets, so a reader racing a map or unmap elsewhere in the table
 * still reaches every mapping that stays active. */
static int s_io_mapping_hw = 0;

/* Callback handlers — these are GUEST OPD addresses passed by the
 * recompiled game, not host function pointers. Stored as uint32_t and
 * invoked through g_ps3_guest_caller (see ps3emu/guest_call.h). */

/* Handler mask exported for the RSX event delivery path. Bit layout matches
 * the RPCS3 SYS_RSX_EVENT enum (vblank=0x02, flip=0x04, user_cmd=0x80).
 * The runner's vblank tick reads this to decide which events to send to
 * the libgcm interrupt thread. Updated by Set*Handler below.
 *
 * If g_gcm_driver_info_ea is non-zero, the mask is also written to
 * driver_info + 0x12C0 so the game's own libgcm interrupt path can read it
 * directly from guest memory. The runner sets g_gcm_driver_info_ea during
 * RSX context allocation. */
uint32_t g_gcm_handler_mask = 0;
uint32_t g_gcm_driver_info_ea = 0;

static u32 s_flip_handler_opd     = 0;

/* GCM_FLIPCB_ONTICK=1: fire the guest flip handler only when the flip
 * completes (cellGcmTickFlip), not also when it is requested. */
static int gcm_flipcb_on_tick_only(void)
{
    static int v = -1;
    if (v < 0) v = getenv("GCM_FLIPCB_ONTICK") ? 1 : 0;
    return v;
}

/* FLIP_DBG (set): log flip status traffic. Read once: GetFlipStatus is polled
 * by every wait-for-flip loop. */
static int gcm_flip_dbg(void)
{
    static int v = -1;
    if (v < 0) v = getenv("FLIP_DBG") ? 1 : 0;
    return v;
}

static u32 s_vblank_handler_opd   = 0;
static u32 s_user_handler_opd     = 0;
static u32 s_second_v_handler_opd = 0;
/* YDKJ_HANDLERFIX: the handler OPD's code word (*(opd)) gets clobbered to 0 by a
 * mislifted store, so g_ps3_guest_caller reads code=0 -> "not registered" and the
 * game's per-flip/vblank callback never fires -> render/advance loop stalls. We
 * capture the code at Set*Handler time (OPD still valid) and restore the OPD word
 * before each invocation if it's been clobbered. */
extern u32 vm_read32(unsigned int);
static u32 s_flip_handler_code    = 0;
static u32 s_vblank_handler_code  = 0;
static void ydkj_restore_handler_opd(u32 opd, u32 code) {
    static int s_fix = -1;   /* per vblank/flip delivery: read once */
    if (s_fix < 0) s_fix = getenv("YDKJ_HANDLERFIX") ? 1 : 0;
    if (!s_fix || !opd || !code) return;
    extern u8* vm_base; if (!vm_base) return;
    if (vm_read32(opd) == 0) {
        u8* p = vm_base + opd; p[0]=(u8)(code>>24); p[1]=(u8)(code>>16); p[2]=(u8)(code>>8); p[3]=(u8)code;
        static int _n=0; if(PS3_LOG_FIRST(_n, 6)) fprintf(stderr,"[HANDLERFIX] restored clobbered OPD 0x%08X code=0x%08X\n",opd,code);
    }
}
static void gcm_update_handler_mask(void)
{
    uint32_t m = 0;
    if (s_vblank_handler_opd) m |= 0x02;
    if (s_flip_handler_opd)   m |= 0x04;
    if (s_user_handler_opd)   m |= 0x80;
    g_gcm_handler_mask = m;
    if (g_gcm_driver_info_ea)
        vm_write32(g_gcm_driver_info_ea + 0x12C0, m);
}

/* Legacy host-typed slots kept around for any caller still treating
 * these as host pointers. New code should use the _opd slots. */
static CellGcmFlipHandler    s_flip_handler    = NULL;
static CellGcmVBlankHandler  s_vblank_handler  = NULL;
static CellGcmUserHandler    s_user_handler    = NULL;
static CellGcmSecondVHandler s_second_v_handler = NULL;

/* Flip timing */
static u64 s_last_flip_time = 0;

/* VBlank counter (incremented on each flip as approximation) */
static u32 s_vblank_count = 0;

/* IO map reservation tracking */
static u32 s_io_map_reserved = 0;  /* bytes reserved for IO mapping */

/* Default FIFO mode */
static s32 s_default_fifo_mode = 0;

/* Graphics / queue handlers */
static CellGcmGraphicsHandler s_graphics_handler = NULL;
static CellGcmQueueHandler    s_queue_handler    = NULL;

/* Second V / VBlank frequency */
static u32 s_second_v_frequency = 0;
static u32 s_vblank_frequency   = 0;

/* User command */
#ifdef _WIN32
static volatile LONG s_user_command = 0;
#define GCM_USER_STORE(cmd) InterlockedExchange(&s_user_command, (LONG)(cmd))
/* Pair the pending marker with its cause so a later producer cannot
 * overwrite a cause already claimed by the callback pump. */
static volatile LONG64 s_user_pending = 0;
#define GCM_USER_PENDING_STORE(value) InterlockedExchange64(&s_user_pending, (LONG64)(value))
#define GCM_USER_PENDING_TAKE() ((u64)InterlockedExchange64(&s_user_pending, 0))
#else
#include <stdatomic.h>
static atomic_uint s_user_command = 0;
#define GCM_USER_STORE(cmd) atomic_store(&s_user_command, (cmd))
static _Atomic(u64) s_user_pending = 0;
#define GCM_USER_PENDING_STORE(value) atomic_store(&s_user_pending, (value))
#define GCM_USER_PENDING_TAKE() atomic_exchange(&s_user_pending, 0)
#endif

/* Tile configuration (up to 15 tiles, 8 commonly used) */
static CellGcmTileInfo s_tiles[CELL_GCM_MAX_TILE_COUNT];

/* Zcull configuration (8 zcull regions) */
static CellGcmZcullInfo s_zcull[CELL_GCM_MAX_ZCULL_COUNT];

/* Report data area (256 slots, each 16 bytes) */
static CellGcmReportData s_report_data[CELL_GCM_MAX_REPORT_COUNT];
/* NV4097_SET_CONTEXT_DMA_REPORT (byte method 0x1A8). Report-main uses
 * a dedicated IO window; HOST_BUFFER uses ordinary IO offsets. */
#define GCM_REPORT_DMA_LOCAL 0x66626660u
#define GCM_REPORT_DMA_MAIN  0xBAD68000u
#define GCM_REPORT_DMA_HOST  0xFEED0001u
static u32 s_report_dma = GCM_REPORT_DMA_LOCAL;

/* Preserve the legacy FEED0000 local-context alias at FIFO selection. */
static u64 s_report_last_ts;

/* GET_REPORT timestamp in nanoseconds, strictly rising: two reports in one
 * walker pass must not share a time stamp or go backwards. */
static u64 gcm_report_timestamp(void)
{
    u64 t = get_timestamp_ns();
    if (t <= s_report_last_ts) t = s_report_last_ts + 1u;
    s_report_last_ts = t;
    return t;
}

/* Label area (256 labels, each u32). Labels live in GUEST memory so the
 * recompiled game can poll them via vm_read32; cellGcmGetLabelAddress returns a
 * guest address into this window (16-byte spaced as on hardware). A host array
 * pointer would be read as a guest offset and land out of bounds. */
#define GCM_LABEL_GUEST_BASE  (VM_HLE_INJECT_BASE + 0x0000u)
#define GCM_LABEL_STRIDE      0x10u
static u32 s_labels[CELL_GCM_MAX_LABEL_COUNT];

/* GCM control register (put/get/ref). This MUST live in guest memory: the title
 * takes the pointer from cellGcmGetControlRegister, writes `put` when it kicks
 * the FIFO, and spins reading `get`/`ref` to know the RSX has caught up. A host
 * pointer would be read through vm_base as a guest address and never update, so
 * every FIFO-space / cellGcmFinish wait would hang. Placed just past the 256
 * label slots (0x03000000..0x03001000). Fields are big-endian (vm_write32). */
#define GCM_CONTROL_GUEST_ADDR (VM_HLE_INJECT_BASE + 0x2000u)

/* Synthetic guest code EA for the FIFO command-buffer-full callback. The title's
 * inline gcmReserve calls context->callback(context, count) when `current` nears
 * `end`; we point the context's callback OPD at this EA and register it in the
 * PPU function table (ppu_sysprx.cpp: hle_gcm_callback) so the indirect call
 * routes back into cellGcm_fifo_recycle(). Lives in the injected control page,
 * never real guest code. MUST match GCM_FIFO_CALLBACK_SENTINEL_EA there. */
#define GCM_FIFO_CALLBACK_SENTINEL_EA (VM_HLE_INJECT_BASE + 0x2F00u)

/* EA the ticker's RSX drain has consumed up to. Exposed so the wrap callback can
 * wait for the RSX to catch up before recycling the ring (else the frame's
 * just-written commands are lost). Updated in cellGcm_rsx_process_fifo. */
volatile u32 g_gcm_fifo_drained_ea = 0;

/* The guest variable cellGcmInit's ctx_out pointed at -- the title's own
 * gCellGcmCurrentContext. A title that switches to a command buffer of its own
 * does it by repointing this, and until something reads it back the runtime has
 * no way to notice. GCM_CTXDBG=1 reports it. */
static u32 s_gcm_ctx_out_ea = 0;

/* Set by cellGcm_syscall_bringup: this run reaches RSX through the lv2 sys_rsx_*
 * syscalls (libs/video/sys_rsx.c) rather than through the HLE cellGcm* imports. */
static int s_gcm_syscall_mode = 0;

/* ---------------------------------------------------------------------------
 * Internal helpers
 * -----------------------------------------------------------------------*/

/* Populate the offset table entries for an IO mapping */
static void populate_offset_table(u32 ea, u32 io, u32 size)
{
    /*
     * The offset table uses 1MB pages (20-bit shift).
     * ioAddress[ea >> 20] = io >> 20   (EA -> IO offset)
     * eaAddress[io >> 20] = ea >> 20   (IO offset -> EA)
     */
    /* Round UP: a mapping is described by whole 1MB table entries, so a size
     * that is not a multiple of 1MB still needs its final partial page mapped.
     * Truncating dropped that page -- and dropped the mapping ENTIRELY for any
     * size below 1MB (pages == 0) -- after which cellGcmResolveOffset finds no
     * IO entry and falls back to VRAM, where the guest never wrote anything. */
    u32 pages = (size + 0xFFFFFu) >> 20;  /* number of 1MB pages, rounded up */
    u32 ea_page = ea >> 20;
    u32 io_page = io >> 20;

    for (u32 i = 0; i < pages && (ea_page + i) < 65536 && (io_page + i) < 65536; i++) {
        s_io_address_table[ea_page + i] = (u16)(io_page + i);
        s_ea_address_table[io_page + i] = (u16)(ea_page + i);
    }
}

/* Clear offset table entries for an IO mapping */
static void clear_offset_table(u32 ea, u32 io, u32 size)
{
    u32 pages = size >> 20;
    u32 ea_page = ea >> 20;
    u32 io_page = io >> 20;

    for (u32 i = 0; i < pages && (ea_page + i) < 65536 && (io_page + i) < 65536; i++) {
        s_io_address_table[ea_page + i] = 0xFFFF;
        s_ea_address_table[io_page + i] = 0xFFFF;
    }
}

/* Find an IO mapping by EA */
static IoMapping* find_mapping_by_ea(u32 ea)
{
    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        if (s_io_mappings[i].active && s_io_mappings[i].ea == ea)
            return &s_io_mappings[i];
    }
    return NULL;
}

/* Find an IO mapping by IO offset */
static IoMapping* find_mapping_by_io(u32 io)
{
    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        if (s_io_mappings[i].active && s_io_mappings[i].io == io)
            return &s_io_mappings[i];
    }
    return NULL;
}

/* Find a free IO mapping slot */
static IoMapping* find_free_mapping(void)
{
    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        if (!s_io_mappings[i].active) {
            /* Raised before the caller activates the slot; a caller that then
             * fails leaves it one slot high, which only costs a visit. */
            if (i >= __atomic_load_n(&s_io_mapping_hw, __ATOMIC_RELAXED))
                __atomic_store_n(&s_io_mapping_hw, i + 1, __ATOMIC_RELAXED);
            return &s_io_mappings[i];
        }
    }
    return NULL;
}

/* Valid tiled pitch sizes (power-of-two aligned, common RSX values) */
static const u32 s_valid_pitches[] = {
    0x0200, 0x0300, 0x0400, 0x0500, 0x0600, 0x0700, 0x0800,
    0x0A00, 0x0C00, 0x0D00, 0x0E00, 0x1000, 0x1400, 0x1800,
    0x1A00, 0x1C00, 0x2000, 0x2800, 0x3000, 0x3400, 0x3800,
    0x4000, 0x5000, 0x6000, 0x6800, 0x7000, 0x8000, 0xA000,
    0xC000, 0xD000, 0xE000, 0x10000
};
static const int s_valid_pitch_count = sizeof(s_valid_pitches) / sizeof(s_valid_pitches[0]);

/* ---------------------------------------------------------------------------
 * API implementations -- Initialization
 * -----------------------------------------------------------------------*/

/* NID: 0xB2E761D4 */
static s32 cellGcmInit_consumer_body(u32 cmdSize, u32 ioSize, u32 ioAddress);
s32 cellGcmInit(u32 cmdSize, u32 ioSize, u32 ioAddress)
{
    if(!s_deferred_reports)return cellGcmInit_consumer_body(cmdSize, ioSize, ioAddress);
    cellGcm_rsx_consumer_begin();
    s32 result=CELL_GCM_ERROR_FAILURE;
    if(gcm_reports_sync_barrier())result=cellGcmInit_consumer_body(cmdSize, ioSize, ioAddress);
    else fprintf(stderr,"[deferred reports] rejected cellGcmInit after failure\n");
    cellGcm_rsx_consumer_end();return result;
}
static s32 cellGcmInit_consumer_body(u32 cmdSize, u32 ioSize, u32 ioAddress)
{
    printf("[cellGcmSys] Init(cmdSize=0x%X, ioSize=0x%X, ioAddr=0x%08X)\n",
           cmdSize, ioSize, ioAddress);

    if (s_gcm_initialized) {
        printf("[cellGcmSys] WARNING: already initialized\n");
        return CELL_GCM_ERROR_FAILURE;
    }

    gcm_sema_wait_clear();
    memset(s_display_buffers, 0, sizeof(s_display_buffers));
    memset(s_display_buffer_set, 0, sizeof(s_display_buffer_set));
    memset(&s_config, 0, sizeof(s_config));
    memset(&s_control, 0, sizeof(s_control));
    memset(s_io_mappings, 0, sizeof(s_io_mappings));
    __atomic_store_n(&s_io_mapping_hw, 0, __ATOMIC_RELAXED);
    memset(s_tiles, 0, sizeof(s_tiles));
    memset(s_zcull, 0, sizeof(s_zcull));
    memset(s_report_data, 0, sizeof(s_report_data));
    s_report_dma = GCM_REPORT_DMA_LOCAL;
    memset(s_labels, 0, sizeof(s_labels));
    memset(s_io_address_table, 0xFF, sizeof(s_io_address_table));
    memset(s_ea_address_table, 0xFF, sizeof(s_ea_address_table));

    /*
     * Populate a plausible configuration.
     * In a real implementation these would reflect actual allocated memory.
     */
    s_config.localAddress    = 0xC0000000;  /* typical RSX local mem base */
    s_config.localSize       = 256 * 1024 * 1024;  /* 256 MB */
    s_config.ioAddress       = ioAddress;
    s_config.ioSize          = ioSize;
    s_config.memoryFrequency = 650000000;   /* 650 MHz */
    s_config.coreFrequency   = 500000000;   /* 500 MHz */

    s_local_mem_allocated = 0;
    s_io_mapping_count = 0;
    /* Unmapped = 0xFFFF. The tables are static (zero-initialized), so without
     * this every unmapped EA page silently aliased io page 0 (and vice versa),
     * producing plausible-but-wrong offsets instead of a translation failure. */
    memset(s_io_address_table, 0xFF, sizeof(s_io_address_table));
    memset(s_ea_address_table, 0xFF, sizeof(s_ea_address_table));
    s_current_display_buffer_id = 0;
    s_flip_handler = NULL;
    s_vblank_handler = NULL;
    s_user_handler = NULL;
    s_second_v_handler = NULL;
    s_last_flip_time = get_timestamp_ns();
    s_flip_status = CELL_GCM_FLIP_STATUS_DONE;
    s_flip_mode = CELL_GCM_DISPLAY_VSYNC;
    s_debug_level = CELL_GCM_DEBUG_LEVEL0;
    s_vblank_count = 0;
    s_io_map_reserved = 0;
    s_default_fifo_mode = 0;
    s_graphics_handler = NULL;
    s_queue_handler = NULL;
    s_second_v_frequency = 0;
    s_vblank_frequency = 0;
    GCM_USER_STORE(0);
    GCM_USER_PENDING_STORE(0);

    /* Set up the initial IO mapping for the command buffer region */
    if (ioAddress != 0 && ioSize > 0) {
        populate_offset_table(ioAddress, 0, ioSize);

        s_io_mappings[0].ea     = ioAddress;
        s_io_mappings[0].io     = 0;
        s_io_mappings[0].size   = ioSize;
        __atomic_store_n(&s_io_mapping_hw, 1, __ATOMIC_RELAXED);
        s_io_mappings[0].active = 1;
        s_io_mapping_count = 1;
    }

    /* Zero the guest-visible control register (put/get/ref). */
    vm_write32(GCM_CONTROL_GUEST_ADDR + 0, 0);
    vm_write32(GCM_CONTROL_GUEST_ADDR + 4, 0);
    vm_write32(GCM_CONTROL_GUEST_ADDR + 8, 0);

    /* Watch SPU DMA for pushbuffers. A title that builds its command stream on
     * an SPU never tells libgcm where that stream is, so the write is the only
     * evidence of it -- see gcm_note_spu_put. Costs one NULL check per SPU DMA
     * for titles that do not. */
    { extern void (*g_spu_put_hook)(u32 ea, u32 size);
      void gcm_note_spu_put(u32 ea, u32 size);       /* defined with the walker */
      void gcm_forget_spu_blocks(void);
      gcm_forget_spu_blocks();
      g_spu_put_hook = gcm_note_spu_put; }

    s_gcm_initialized = 1;
    return CELL_OK;
}

/* Reusable _cellGcmInitBody core (NID 0x15BAE46B). See cellGcmSys.h for why the
 * guest vm is injected as callbacks. The CellGcmContextData layout here is the
 * one proven in the shipping Simpsons port (begin@0/end@4/current@8/callback@C);
 * getting it wrong makes the game read `current` as the callback OPD and stall
 * in cellGcmFlush. The command buffer is the start of the game's IO region. */
u32 cellGcmSetupContext(u32 ctx_out_addr, u32 cmdSize, u32 ioSize, u32 ioAddress,
                        CellGcmGuestAlloc galloc, CellGcmGuestWrite32 gwrite32)
{
    if (cmdSize < 0x10000)
        cmdSize = 0x10000;

    /* PSL1GHT's gcmInitBody passes ioAddress = 0, expecting gcm to allocate the
     * IO region itself (the official SDK has the app allocate and pass it).
     * Taking the 0 literally put the FIFO command buffer at guest address 0 --
     * the guest then wrote its command stream over low memory and every offset
     * resolution failed. Allocate a guest region of ioSize instead. */
    if (ioAddress == 0 && galloc)
        ioAddress = galloc(ioSize ? ioSize : 0x100000, 0x100000);

    cellGcmInit(cmdSize, ioSize, ioAddress);

    u32 cmdbuf = ioAddress;                 /* FIFO lives at the IO region start */
    u32 cdata  = galloc ? galloc(16, 16) : 0;
    if (cdata && gwrite32) {
        gwrite32(cdata + 0x0, cmdbuf);              /* begin   */
        gwrite32(cdata + 0x4, cmdbuf + cmdSize);    /* end     */
        gwrite32(cdata + 0x8, cmdbuf);              /* current */
        /* Command-buffer-full callback: a guest OPD {func, toc} routed to
         * hle_gcm_callback -> cellGcm_fifo_recycle. Without a real callback the
         * ring never recycles and the FIFO wedges once `current` reaches `end`. */
        u32 opd = galloc ? galloc(8, 8) : 0;
        if (opd) {
            gwrite32(opd + 0x0, GCM_FIFO_CALLBACK_SENTINEL_EA);  /* func EA */
            gwrite32(opd + 0x4, 0);                              /* toc (unused) */
            gwrite32(cdata + 0xC, opd);                          /* callback OPD */
        } else {
            gwrite32(cdata + 0xC, 0);
        }
        if (ctx_out_addr)
            gwrite32(ctx_out_addr, cdata);          /* *context = &ctxdata */
        s_gcm_ctx_out_ea = ctx_out_addr;   /* the title's gCellGcmCurrentContext */
        s_gcm_context_ea = cdata;                   /* RSX drains commands from here */
    }
    return cdata;
}

s32 cellGcmGetConfiguration(CellGcmConfig* config)
{
    /* `config` is a GUEST address; write the 6 u32 fields big-endian via
     * vm_write32 (a raw *config = s_config faults / is host-endian). The game
     * reads localAddress/localSize from here to lay out VRAM framebuffers. */
    uint32_t cfg = (uint32_t)(uintptr_t)config;
    if (!cfg)
        return CELL_GCM_ERROR_INVALID_VALUE;

    vm_write32(cfg +  0, s_config.localAddress);
    vm_write32(cfg +  4, s_config.ioAddress);
    vm_write32(cfg +  8, s_config.localSize);
    vm_write32(cfg + 12, s_config.ioSize);
    vm_write32(cfg + 16, s_config.memoryFrequency);
    vm_write32(cfg + 20, s_config.coreFrequency);
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Command buffer control
 * -----------------------------------------------------------------------*/

/* NID: 0x8572A8E0 */
CellGcmControl* cellGcmGetControlRegister(void)
{
    /* Return the GUEST address of the control register (not &s_control, a host
     * pointer). The recompiled title reads/writes it through vm_base, so it must
     * be a guest EA for put/get/ref to actually flow. */
    return (CellGcmControl*)(uintptr_t)GCM_CONTROL_GUEST_ADDR;
}

/* ---------------------------------------------------------------------------
 * Display / flip
 * -----------------------------------------------------------------------*/

/* NID: 0xDB23E867 */
u32 cellGcmGetCurrentField(void)
{
    /* Returns 0 or 1 for interlaced; always 0 for progressive. */
    return 0;
}

/* NID: 0xA53D12AE */
void cellGcmSetFlipMode(u32 mode)
{
    /* Titles call this every frame with the same mode (MAG: 80 lines a second,
     * a quarter of a long session's log, printed to stdout where they tore the
     * stderr lines around them). Log the first call and each change only. */
    static int s_logged = 0;
    if (!s_logged || mode != s_flip_mode)
        fprintf(stderr, "[cellGcmSys] SetFlipMode(mode=%u)\n", mode);
    s_logged = 1;
    s_flip_mode = mode;
}

/* NID: 0xC44D8F34 */
void cellGcmSetWaitFlip(void)
{
    /* Block until the pending flip completes (the present thread marks it done
     * via cellGcmTickFlip, ~once per display refresh). This throttles the title
     * to vsync; without it the guest loops unthrottled and many frames batch
     * into a single host present -> the console text stacks/duplicates. */
#ifdef _WIN32
    __declspec(dllimport) void __stdcall Sleep(unsigned long);
#endif  /* elsewhere: runtime/platform/win32_compat.h */
    for (int i = 0; i < 64 && s_flip_status == CELL_GCM_FLIP_STATUS_WAITING; i++) {
        if (s_flip_pacing != 0) gcm_flip_adaptive_poll();
        Sleep(1);
    }
    /* A flip still WAITING after the bound is left to the tick. Forcing DONE
     * here skipped its completion: the tick only completes WAITING flips, so
     * the flip handler never ran for it, and inFAMOUS 2, whose handler writes
     * the FIFO put it deferred, hung with get == put whenever a frame took
     * longer than the bound. */
}

/* NID: 0xDF6476BD. The same wait without libgcm's command-buffer space check;
 * this HLE writes no command, so it is the same call. GH3 makes it ~36 times
 * a boot and got a faked CELL_OK (no wait at all) before this was registered. */
void cellGcmSetWaitFlipUnsafe(void) { cellGcmSetWaitFlip(); }

/* NID: 0x51C9D62B */
void cellGcmResetFlipStatus(void)
{
    { static int n = 0;
      if (gcm_flip_dbg() && PS3_LOG_FIRST(n, 12))
          fprintf(stderr, "[FLIP] ResetFlipStatus%c", 10); }
    FLIP_LOCK();
    s_flip_status = CELL_GCM_FLIP_STATUS_WAITING;
    s_flip_req_seq++;
    FLIP_UNLOCK();
}

/* NID: 0xE315A0B2 */
u32 cellGcmGetFlipStatus(void)
{
    /* Avoid host-calling the guest OPDs directly (they're not valid host
     * function pointers). Use cellGcmTickVBlank() / TickFlip() instead,
     * which dispatch via g_ps3_guest_caller — see below. */
    /* Report the CURRENT status; cellGcmTickFlip (the ticker's 60Hz vblank
     * beat) completes pending flips. The old self-completing version made
     * every wait-for-flip loop exit on its first poll, so titles ran
     * completely unpaced (wave: 95 fps with a fixed-dt simulation). */
    { static int n = 0;
      if (gcm_flip_dbg() && PS3_LOG_FIRST(n, 24))
          fprintf(stderr, "[FLIP] GetFlipStatus -> %u (0=DONE 1=WAITING)%c",
                  s_flip_status, 10); }
    if (s_flip_pacing != 0) gcm_flip_adaptive_poll();
    return s_flip_status;
}

/* Host-side ticks. The game's host driver (e.g. flow main.cpp) calls
 * these periodically so registered guest handlers fire — that's what
 * drives the title-screen state machine for many games. */
#include "ps3emu/guest_call.h"

/* ---------------------------------------------------------------------------
 * Serialized vblank/flip/user handler delivery.
 *
 * Tick producers publish pending work. The runner pumps it at HLE boundaries
 * or on a dedicated callback thread. The pump serializes guest handlers with
 * one another; it does not stop unrelated guest execution on other threads.
 * -----------------------------------------------------------------------*/
#ifdef _WIN32
#include <windows.h>
static volatile LONG s_gcm_pending = 0;    /* bit0 = vblank, bit1 = flip */
#define GCM_PENDING_SET(bits)  InterlockedOr(&s_gcm_pending, (bits))
#define GCM_PENDING_TAKE()     InterlockedExchange(&s_gcm_pending, 0)
static volatile LONG s_gcm_pumping = 0;
#define GCM_PUMP_TRY_ENTER() (InterlockedCompareExchange(&s_gcm_pumping, 1, 0) == 0)
#define GCM_PUMP_LEAVE()     InterlockedExchange(&s_gcm_pumping, 0)
#else
#include <stdatomic.h>
static atomic_int s_gcm_pending = 0;
#define GCM_PENDING_SET(bits)  atomic_fetch_or(&s_gcm_pending, (bits))
#define GCM_PENDING_TAKE()     atomic_exchange(&s_gcm_pending, 0)
static atomic_flag s_gcm_pumping = ATOMIC_FLAG_INIT;
#define GCM_PUMP_TRY_ENTER() (!atomic_flag_test_and_set_explicit(&s_gcm_pumping, memory_order_acquire))
#define GCM_PUMP_LEAVE()     atomic_flag_clear_explicit(&s_gcm_pumping, memory_order_release)
#endif

/* PS3RECOMP_GCM_FLIP_PACING=adaptive (opt-in; unset keeps the fixed beat).
 *
 * By default a flip the drain has executed completes on the next 60 Hz beat
 * (cellGcmTickFlip), so a frame that misses a beat waits for the one after,
 * and everything the title orders behind its flip waits with it. Adaptive
 * pacing completes an executed flip as soon as one display period has passed
 * since the previous completion: at max(execution, last completion + 1/60 s).
 * It still completes only flips the drain has executed, through the same
 * pending-completion and delivery path as the beat (status, handler, the
 * late-delivery and newer-request rules in ppu_gcm_pump), and never more than
 * one per period. The vblank count, vblank interrupt and handler stay on the
 * ticker. Completions are polled wherever one may have become possible: after
 * each drain, on the beat, and while the guest waits on or polls the status. */
#define GCM_FLIP_PERIOD_NS 16666667ull
static int s_flip_done_any;
static uint64_t s_flip_done_ns;
static unsigned long long s_flip_adaptive_completions;
static uint64_t gcm_flip_clock_now(void)
{
#ifdef _WIN32
    LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
#else
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
#endif
}
static uint64_t (*s_flip_clock)(void) = gcm_flip_clock_now;   /* tests substitute it */
static int gcm_flip_adaptive(void)
{
    if (s_flip_pacing < 0) {
        const char* e = getenv("PS3RECOMP_GCM_FLIP_PACING");
        s_flip_pacing = e && !strcmp(e, "adaptive");
        if (s_flip_pacing) fprintf(stderr, "[flip pacing] adaptive: an executed flip completes one period after the last\n");
    }
    return s_flip_pacing;
}
static void gcm_flip_adaptive_poll(void)
{
    if (!gcm_flip_adaptive()) return;
    const uint64_t now = s_flip_clock();
    FLIP_LOCK();
    const int due = !s_flip_done_any || now - s_flip_done_ns >= GCM_FLIP_PERIOD_NS;
    const int waiting = due && s_flip_status == CELL_GCM_FLIP_STATUS_WAITING && gcm_flip_executed_take();
    if (waiting) { s_flip_tick_seq = s_flip_req_seq; s_flip_done_ns = now; s_flip_done_any = 1; }
    FLIP_UNLOCK();
    if (!waiting) return;
    GCM_PENDING_SET(2);
    if (++s_flip_adaptive_completions % 600ull == 0)
        fprintf(stderr, "[flip pacing] adaptive completions=%llu\n", s_flip_adaptive_completions);
}

/* Called by the vblank ticker thread. NO guest code -- advance the vblank count
 * and mark a vblank+flip tick pending for the main thread to deliver. */
static u32 s_fifo_getoff;   /* tentative: defined below */

void cellGcm_request_tick(void)
{
    s_vblank_count++;
    if (gcm_flip_adaptive()) { GCM_PENDING_SET(1); gcm_flip_adaptive_poll(); return; }
    /* GCM_FLIP_NEEDS_FIFO=1: only mark a flip pending once the walker has
     * actually consumed up to `put`.
     *
     * A title's fifo-finish can use flip status as a fast path -- Twisted
     * Metal's reads it first and, if the flip is done, skips waiting for `get`
     * entirely. Completing a flip on the 60 Hz beat regardless of FIFO
     * progress therefore tells it the RSX has caught up when it has not, and
     * it recycles a FIFO block the walker is still inside, overwriting the
     * JUMP out of it. Off by default: a title whose FIFO never drains would
     * stop flipping entirely. */
    { static int need = -1;
      if (need < 0) { const char* e = getenv("GCM_FLIP_NEEDS_FIFO"); need = e ? atoi(e) : 0; }
      if (need) {
          u32 put = vm_read32(GCM_CONTROL_GUEST_ADDR + 0);
          const int flip = s_fifo_getoff == put;
          if (flip) { FLIP_LOCK(); s_flip_tick_seq = s_flip_req_seq; FLIP_UNLOCK(); }
          GCM_PENDING_SET(flip ? 3 : 1);
          return;
      } }
    /* A flip queued in the command stream completes when the drain reaches
     * its marker, as on the RSX; until then this beat is a vblank only.
     * Completing it on the beat told Twisted Metal the RSX had finished frames
     * it had not reached, and the title rebuilt command segments the walker
     * was still waiting to execute. Flips that never went through the stream
     * are unaffected. The completion is stamped with the flip requested last
     * (see ppu_gcm_pump). */
    if (gcm_flip_executed_take()) {
        FLIP_LOCK(); s_flip_tick_seq = s_flip_req_seq; FLIP_UNLOCK();
        GCM_PENDING_SET(3);
    } else {
        GCM_PENDING_SET(1);
    }
}

/* Deliver pending handlers on the calling host thread. Serialize the entire
 * claim-and-deliver sequence across threads: an HLE boundary and a host ticker
 * may both pump, and newer causes must not overtake already claimed callbacks.
 * A nonblocking guard also prevents nested callbacks from reentering. Leave
 * pending notifications untouched when another pump is active. */
void ppu_gcm_pump(void)
{
    if (!GCM_PUMP_TRY_ENTER()) return;
    long p = (long)GCM_PENDING_TAKE();
    u64 user = GCM_USER_PENDING_TAKE();
    /* An empty HLE pump is hot. Only an actual notification can expose a
     * completion/callback and needs the consumer dependency. */
    if((p||user)&&gcm_reports_live()&&!gcm_reports_dependency()){
        GCM_PUMP_LEAVE();return;
    }
    /* GCM_PUMP_DBG=1: how often each guest handler is actually delivered. */
    { static int d = -1; static unsigned nv, nf, calls;
      if (d < 0) d = getenv("GCM_PUMP_DBG") ? 1 : 0;
      if (d) { calls++; if (p & 1) nv++; if (p & 2) nf++;
               if ((calls % 20000) == 0)
                   fprintf(stderr, "[gcm-pump] calls=%u vblank=%u flip=%u vcount=%u%c",
                           calls, nv, nf, s_vblank_count, 10); } }
    if ((p & 1) && s_vblank_handler_opd && g_ps3_guest_caller) {
        ydkj_restore_handler_opd(s_vblank_handler_opd, s_vblank_handler_code);
        g_ps3_guest_caller(s_vblank_handler_opd, (uint64_t)s_vblank_count,
                           0, 0, 0, 0, 0, 0, 0);
    }
    if (p & 2) {
        /* Delivery waits for a guest thread to reach an HLE call or a timer
         * sleep, so a newer flip may have been requested (status WAITING
         * again) since this completion was marked. Marking DONE then would
         * erase that request: the ticker only completes WAITING flips, so its
         * handler would never run. inFAMOUS 2 writes its next FIFO put from
         * the flip handler, and hung with get == put on exactly that. Leave
         * the newer flip WAITING for the next tick. */
        FLIP_LOCK();
        if (s_flip_tick_seq == s_flip_req_seq)
            s_flip_status = CELL_GCM_FLIP_STATUS_DONE;
        FLIP_UNLOCK();
        if (PS3_FT_ON()) { const uint64_t t = ps3_ft_now(); ps3_ft_span(PS3_FT_FLIP_DONE, 0, 0, 0, t, t); }
        if (s_flip_handler_opd && g_ps3_guest_caller) {
            ydkj_restore_handler_opd(s_flip_handler_opd, s_flip_handler_code);
            g_ps3_guest_caller(s_flip_handler_opd, 1, 0, 0, 0, 0, 0, 0, 0);
        }
    }
    if (user) {
        u32 cmd = (u32)user;
        if (s_user_handler_opd && g_ps3_guest_caller)
            g_ps3_guest_caller(s_user_handler_opd, (uint64_t)cmd, 0, 0, 0, 0, 0, 0, 0);
    }
    GCM_PUMP_LEAVE();
}

/* Back-compat: the old direct entry points now just mark a tick pending (so any
 * caller other than the ticker still works) -- delivery stays on the main thread. */
void cellGcmTickVBlank(void) { s_vblank_count++; GCM_PENDING_SET(1); }
/* Only deliver a flip completion when a flip is actually outstanding.
 *
 * Ticking unconditionally at 60 Hz fires the guest's flip handler even when
 * the guest never asked for a flip. A title whose handler touches the flip
 * status then livelocks: Tokyo Jungle's main loop is
 *
 *     do { usleep(100); } while (cellGcmGetFlipStatus() != DONE);
 *     cellGcmResetFlipStatus();
 *
 * and its handler runs code that puts the status back to WAITING, so the
 * poll never saw DONE and the game never rendered another frame. On hardware
 * the callback IS the flip interrupt -- no flip, no callback. */
void cellGcmTickFlip(void)
{
    if (gcm_flip_adaptive()) { gcm_flip_adaptive_poll(); return; }
    /* Same rule as cellGcm_request_tick: a flip still ahead of the drain has
     * not happened yet. */
    FLIP_LOCK();
    const int waiting = s_flip_status == CELL_GCM_FLIP_STATUS_WAITING && gcm_flip_executed_take();
    if (waiting) s_flip_tick_seq = s_flip_req_seq;
    FLIP_UNLOCK();
    if (waiting) {
        if (PS3_FT_ON()) { const uint64_t t = ps3_ft_now(); ps3_ft_span(PS3_FT_FLIP_TICK, 0, 0, 0, t, t); }
        GCM_PENDING_SET(2);
    }
}

/* Drain the game's GCM FIFO into the RSX backend. Called from the present thread
 * (boot_main vblank_ticker). Not yet active: s_control.put stays 0 because
 * cellGcmGetControlRegister returns a HOST pointer, so the title's put writes
 * don't reach this struct (the control register must live in guest memory for
 * the recompiled code to update it via vm_write). Once that's fixed (+ the title
 * runs past its early self-exit to actually draw), parse get..put here with
 * rsx_process_command_buffer so the game's clears/draws render. */
/* Translate an RSX IO offset to a guest EA via the offset table (1MB pages,
 * populated by cellGcmInit / cellGcmMapMainMemory / MapEaIoAddress). */
static u32 gcm_io2ea(u32 io)
{
    u32 page = io >> 20;
    if (page >= 65536) return 0;
    u16 ea_page = s_ea_address_table[page];
    if (ea_page == 0xFFFF) return 0;
    return ((u32)ea_page << 20) | (io & 0xFFFFFu);
}

/* For the RSX method layer: semaphores aimed at main memory carry IO offsets. */
u32 gcm_io_offset_to_ea(u32 io) { return gcm_io2ea(io); }

/* Snapshot and validate the report destination before enqueue and again before
 * publication. Mapping changes are serialized and drained by the same lease. */
static int gcm_report_destination(u32 argument,u32 context,u32 *ea) {
    u32 offset=argument&0xffffffu,index=offset/16u;*ea=0;
    if(offset&15u)return 0;
    if(context==GCM_REPORT_DMA_MAIN||context==GCM_REPORT_DMA_HOST){
        u32 io=offset+(context==GCM_REPORT_DMA_MAIN?0x0e000000u:0u);
        u32 page=s_ea_address_table[io>>20];
        if(!vm_base||page>=0x1000u)return 0;
        *ea=(page<<20)|(io&0xfffffu);
        u64 limit=ppu_vm_size?(u64)ppu_vm_size:UINT64_C(0x100000000);
        return (u64)*ea+16u<=limit;
    }
    return context==GCM_REPORT_DMA_LOCAL&&index<CELL_GCM_MAX_REPORT_COUNT;
}
/* RSX_ENGINE_PHASES=1: where the FIFO walker's time goes outside the draw
 * engine -- whole passes, report barriers by call site, inline-image
 * barriers, the end-of-pass report issue -- every two seconds. */
#if defined(__APPLE__)
#include <mach/mach_time.h>
#endif
static int s_gph_on=-1;
static int gph_enabled(void){if(s_gph_on<0){const char*e=getenv("RSX_ENGINE_PHASES");s_gph_on=e&&*e&&strcmp(e,"0");}return s_gph_on;}
static uint64_t gph_now(void){
#if defined(__APPLE__)
    static mach_timebase_info_data_t tb;if(!tb.denom)mach_timebase_info(&tb);
    return mach_absolute_time()*tb.numer/tb.denom;
#elif defined(_WIN32)
    return get_timestamp_ns();
#else
    struct timespec ts;clock_gettime(CLOCK_MONOTONIC,&ts);return (uint64_t)ts.tv_sec*1000000000ull+(uint64_t)ts.tv_nsec;
#endif
}
enum{GPH_SITES=16};
static struct{uint64_t pass_ns,pass_n,words,issue_ns,issue_n,inline_ns,inline_n,eng_ns,eng_n,legacy_ns,legacy_n,t0;
    uint64_t lab_n,lab_wait_issue,lab_wait_done,lab_hist[8];
    u32 site[GPH_SITES];uint64_t site_ns[GPH_SITES],site_n[GPH_SITES];}s_gph;
static void gph_site(u32 site,uint64_t ns){
    for(u32 i=0;i<GPH_SITES;i++)if(s_gph.site[i]==site||!s_gph.site[i]){s_gph.site[i]=site;s_gph.site_ns[i]+=ns;s_gph.site_n[i]++;return;}
}
static void gph_report(void){
    const uint64_t now=gph_now();if(!s_gph.t0)s_gph.t0=now;
    if(now-s_gph.t0<2000000000ull)return;
    const double s=(double)(now-s_gph.t0)/1e9;char line[1024];
    int n=snprintf(line,sizeof line,"[gcm phases] per s: pass=%.1fms/%.0f words=%.0f issue=%.1fms/%.0f inline=%.1fms/%.0f engine=%.1fms/%.0f legacy=%.1fms/%.0f barrier:",
        s_gph.pass_ns/1e6/s,s_gph.pass_n/s,s_gph.words/s,s_gph.issue_ns/1e6/s,s_gph.issue_n/s,s_gph.inline_ns/1e6/s,s_gph.inline_n/s,
        s_gph.eng_ns/1e6/s,s_gph.eng_n/s,s_gph.legacy_ns/1e6/s,s_gph.legacy_n/s);
    for(u32 i=0;i<GPH_SITES&&s_gph.site[i]&&n>0&&(size_t)n<sizeof line;i++)
        n+=snprintf(line+n,sizeof line-(size_t)n," L%u=%.1fms/%.0f",s_gph.site[i],s_gph.site_ns[i]/1e6/s,s_gph.site_n[i]/s);
    if(s_gph.lab_n&&n>0&&(size_t)n<sizeof line)
        n+=snprintf(line+n,sizeof line-(size_t)n," | labels %.0f/s enqueue->issue %.0fus issue->publish %.0fus; total <0.1/0.25/0.5/1/2/4/8ms/more: %llu %llu %llu %llu %llu %llu %llu %llu",
            s_gph.lab_n/s,s_gph.lab_wait_issue/1e3/s_gph.lab_n,s_gph.lab_wait_done/1e3/s_gph.lab_n,
            (unsigned long long)s_gph.lab_hist[0],(unsigned long long)s_gph.lab_hist[1],(unsigned long long)s_gph.lab_hist[2],(unsigned long long)s_gph.lab_hist[3],
            (unsigned long long)s_gph.lab_hist[4],(unsigned long long)s_gph.lab_hist[5],(unsigned long long)s_gph.lab_hist[6],(unsigned long long)s_gph.lab_hist[7]);
    fprintf(stderr,"%s\n",line);memset(&s_gph,0,sizeof s_gph);s_gph.t0=now;
}
static void gph_label_published(const rsx_deferred_report *r){
    if(!r->enqueued_ns||!r->issued_ns)return;
    const uint64_t now=gph_now(),total=now-r->enqueued_ns;
    s_gph.lab_n++;s_gph.lab_wait_issue+=r->issued_ns-r->enqueued_ns;s_gph.lab_wait_done+=now-r->issued_ns;
    static const uint64_t edge[7]={100000,250000,500000,1000000,2000000,4000000,8000000};
    u32 b=0;while(b<7&&total>=edge[b])b++;s_gph.lab_hist[b]++;
}
/* PS3RECOMP_RSX_REPORT_SPURS_KICK=1: a published label wakes whoever watches
 * its line (the SPURS coordinator, when a title signals a workload flag or
 * ready count from the command stream) at once, as an SPU commit to that line
 * does, instead of on the coordinator's next timed pass. Off by default. */
static int gcm_report_spurs_kick(void){
    static int on=-1;
    if(on<0){const char *e=getenv("PS3RECOMP_RSX_REPORT_SPURS_KICK");on=e&&!strcmp(e,"1");}
    return on;
}
static u32 s_lag_ea;   /* PS3RECOMP_RSX_LABEL_LAG target, defined below */
/* FIFO consumer owns the serial. Repeated writes of the same value to the
 * same EA stay distinguishable even across deferred completion and recovery. */
static u32 gcm_release_seen(u32 ea, u32 argument)
{
    static u32 serial;
    if (!ps3_ft_release_on()) return 0;
    if (!++serial) ++serial;
    ps3_ft_release_event(PS3_FT_RELEASE_SEEN, serial, ea, argument);
    return serial;
}
static int gcm_report_publish_now(const rsx_deferred_report *r, u32 reason) {
    u32 ea;
    /* A completion receipt carries no guest effect of its own. */
    if(r->operation==2)return r->vm==(uintptr_t)vm_base;
    if(r->operation&&s_gph_on>0)gph_label_published(r);
    if(r->operation){
        u64 limit=ppu_vm_size?(u64)ppu_vm_size:UINT64_C(0x100000000);
        if(!vm_base||r->vm!=(uintptr_t)vm_base||(u64)r->ea+4u>limit)return 0;
        if(r->trace_id)ps3_ft_release_event(PS3_FT_RELEASE_PUBLISH,r->trace_id,reason,s_fifo_getoff);
        vm_write32(r->ea,r->argument);
        extern void (*g_host_line_write_hook)(uint32_t);
        void (*kick)(uint32_t)=gcm_report_spurs_kick()?g_host_line_write_hook:NULL;
        if(r->trace_id)ps3_ft_release_event(PS3_FT_RELEASE_LINE,r->trace_id,r->ea&~127u,kick!=NULL);
        if(kick)kick(r->ea&~127u);
        if(s_lag_ea&&r->ea==s_lag_ea){static unsigned pn;if(pn++<20000u)fprintf(stderr,"[label-lag] t=%llu publish ea=0x%08X method=0x%04X value=0x%08X early=%u\n",(unsigned long long)ps3_critical_now_ns(),r->ea,r->context,r->argument,(unsigned)r->early);}
        ring_note(RSX_RING_VM_PUBLISH,r->ea,r->argument,r->ticket,r->context);
        if(r->start_ns){uint64_t w[5]={r->start_ns,r->ea,r->argument,r->context,1};ps3_critical_emit_capture(r->capture,20,r->ea,0,w,5);}
        return 1;
    }
    if(r->vm!=(uintptr_t)vm_base||!gcm_report_destination(r->argument,r->context,&ea)||ea!=r->ea)return 0;
    if(r->trace_id)ps3_ft_release_event(PS3_FT_RELEASE_PUBLISH,r->trace_id,reason,s_fifo_getoff);
    u64 timestamp=gcm_report_timestamp();
    u32 value=(r->argument>>24)==1u?0xffffu:0u;
    if(r->index<CELL_GCM_MAX_REPORT_COUNT){s_report_data[r->index].timestamp=timestamp;s_report_data[r->index].value=value;}
    if(r->main_memory){
        spu_coh_write_begin(ea, 16);
        const u32 words[4]={(u32)(timestamp>>32),(u32)timestamp,value,0};
        for(u32 i=0;i<4;i++){
            u32 address=ea+i*4u,raw=ps3_bswap32(words[i]);
            if(i==3)atomic_thread_fence(memory_order_release);
            PS3_WW_CHECK(address,words[i],4);memcpy(vm_base+address,&raw,sizeof(raw));
            if(g_resv_store_active>0)ppu_resv_break_store(address);
        }
        spu_coh_notify_write(ea);spu_coh_write_end();
        if(r->trace_id)ps3_ft_release_event(PS3_FT_RELEASE_LINE,r->trace_id,ea&~127u,0);
        if(s_lag_ea&&ea<=s_lag_ea&&s_lag_ea-ea<16u){static unsigned rn;if(rn++<20000u)fprintf(stderr,"[label-lag] t=%llu publish ea=0x%08X method=0x1800 value=0x%08X early=%u\n",(unsigned long long)ps3_critical_now_ns(),s_lag_ea,r->argument,(unsigned)r->early);}
    }
    if(r->start_ns){uint64_t w[5]={r->start_ns,ea,r->argument,r->context,1};ps3_critical_emit_capture(r->capture,PS3_CRITICAL_REPORT,ea,r->index,w,5);}
    return 1;
}
/* Releases land after the walker has fetched past them
 * (docs/RSX_RELEASE_AFTER_FETCH.md). During a FIFO pass a label or report
 * write is validated and queued here instead of written, and the walker
 * applies the queue, in stream order, once it has taken the next branch,
 * before anything that reads label memory or orders against it, after
 * GCM_RELEASE_FETCH_WINDOW bytes without a branch, and when the pass ends.
 * A guest producer that recycles the segment holding a release therefore
 * cannot rewrite words the walker has yet to fetch from it. All of it runs
 * under the FIFO consumer lock, like every other report operation. */
#define GCM_RELEASE_FETCH_WINDOW 0x100000u
/* Grown on demand: a segment may hold thousands of releases before its
 * branch (a report or texture-read release per draw). The fetch window
 * bounds it: every release takes at least two words. */
#define GCM_RELEASE_HOLD_MAX (GCM_RELEASE_FETCH_WINDOW / 8u)
static int s_release_after_fetch = -1;       /* PS3RECOMP_GCM_RELEASE_AFTER_FETCH, read once */
static int s_release_copy = -1;              /* PS3RECOMP_GCM_RELEASE_COPY, opt in */
static int s_release_copy_pending;           /* try once after each batch of writes */
static int s_release_hold_active;            /* inside a walker pass */
static u32 s_release_hold_n, s_release_hold_cap, s_release_hold_from, s_release_hold_published_at;
static rsx_deferred_report *s_release_hold;
static unsigned long long s_release_hold_forced;
static int gcm_release_after_fetch(void){
    if(s_release_after_fetch<0){const char *e=getenv("PS3RECOMP_GCM_RELEASE_AFTER_FETCH");
        s_release_after_fetch=!(e&&!strcmp(e,"0"));
        e=getenv("PS3RECOMP_GCM_RELEASE_COPY");
        s_release_copy=s_release_after_fetch && e && !strcmp(e,"1");
        if(!s_release_after_fetch)fprintf(stderr,"[release hold] PS3RECOMP_GCM_RELEASE_AFTER_FETCH=0: labels and reports land at their FIFO position, before the walker fetches past them\n");}
    return s_release_after_fetch;
}
/* The checks gcm_report_publish_now makes before it writes anything. */
static int gcm_report_publish_valid(const rsx_deferred_report *r){
    if(!vm_base||r->vm!=(uintptr_t)vm_base)return 0;
    if(r->operation){u64 limit=ppu_vm_size?(u64)ppu_vm_size:UINT64_C(0x100000000);return (u64)r->ea+4u<=limit;}
    u32 ea;return gcm_report_destination(r->argument,r->context,&ea)&&ea==r->ea;
}
static void gcm_release_hold_flush(u32 reason){
    if(!s_release_hold_n)return;
    const int active=s_release_hold_active;s_release_hold_active=0;
    s_release_hold_published_at=s_fifo_getoff;
    for(u32 i=0;i<s_release_hold_n;i++)
        if(!gcm_report_publish_now(&s_release_hold[i],reason)&&!s_reports.failed){
            s_reports.failed=1;
            fprintf(stderr,"[release hold] held write to %08X failed after validation; publication stopped\n",s_release_hold[i].ea);
        }
    s_release_hold_n=0;s_release_copy_pending=0;s_release_hold_active=active;
}
/* A forced flush lands a release before the walker has left its segment:
 * the race this hold exists for is open again for that release. Say so. */
static void gcm_release_hold_force(const char *why, u32 reason){
    ++s_release_hold_forced;
    { static int n; if(PS3_LOG_FIRST(n,8))
        fprintf(stderr,"[release hold] %s at io %08X: %u held write(s) land before the next branch (forced=%llu)\n",
                why,s_fifo_getoff,s_release_hold_n,s_release_hold_forced); }
    gcm_release_hold_flush(reason);
}
static int gcm_report_publish(void *user,const rsx_deferred_report *r) {
    (void)user;
    /* A completion receipt carries no guest effect of its own. */
    if(r->operation==2||!s_release_hold_active)return gcm_report_publish_now(r,PS3_FT_DIRECT);
    if(!gcm_report_publish_valid(r))return 0;
    if(s_release_hold_n==s_release_hold_cap){
        const u32 cap=s_release_hold_cap?s_release_hold_cap*2u:256u;
        rsx_deferred_report *grown=cap<=GCM_RELEASE_HOLD_MAX?realloc(s_release_hold,(size_t)cap*sizeof *grown):NULL;
        if(grown){s_release_hold=grown;s_release_hold_cap=cap;}
        else gcm_release_hold_force("hold full",PS3_FT_FULL);
    }
    if(!s_release_hold_n)s_release_hold_from=s_fifo_getoff;
    s_release_hold[s_release_hold_n++]=*r;
    s_release_copy_pending=s_release_copy>0;
    if(r->trace_id)ps3_ft_release_event(PS3_FT_RELEASE_HELD,r->trace_id,r->operation?r->context:0x1800u,s_fifo_getoff);
    return 1;
}
static uint64_t gcm_report_issue(void *user){
    (void)user;uint32_t target=ring_target(),value=0,selected=0;
    if(s_report_live_lifetime){
        if(!gcm_reports_live()||rsx_live_draw_report_batch_lifetime()!=s_report_live_lifetime)return 0;
        return rsx_live_draw_report_batch_issue(s_report_live_lifetime);
    }
    if(!target)return rsx_draw_engine_submit_async();
    if(target)for(uint32_t i=0;i<s_reports.count;i++){
        const rsx_deferred_report *r=&s_reports.records[(s_reports.head+i)%RSX_DEFERRED_REPORT_STORAGE];
        if(r->operation&&r->ea==target&&!r->ticket){selected=target;value=r->argument;break;}
    }
    atomic_store_explicit(&s_ring_issue_value,value,memory_order_relaxed);
    atomic_store_explicit(&s_ring_issue_ea,selected,memory_order_release);
    uint64_t ticket=rsx_draw_engine_submit_async();
    atomic_store_explicit(&s_ring_issue_ea,0,memory_order_release);
    if(selected&&ticket)for(uint32_t i=0;i<s_reports.count;i++){
        const rsx_deferred_report *r=&s_reports.records[(s_reports.head+i)%RSX_DEFERRED_REPORT_STORAGE];
        if(r->operation&&r->ea==selected&&!r->ticket){
            ring_track(r->ea,r->argument,ticket);
            ring_note(RSX_RING_TICKET_BIND,r->ea,r->argument,ticket,s_reports.generation);
        }
    }
    return ticket;
}
static int gcm_report_status(void *user,uint64_t ticket,int wait){
    (void)user;
    if(s_report_live_lifetime){
        if(!gcm_reports_live()||rsx_live_draw_report_batch_lifetime()!=s_report_live_lifetime)return -1;
        return rsx_live_draw_report_batch_status(s_report_live_lifetime,ticket,wait);
    }
    int ready=rsx_draw_engine_completion_status(ticket,wait);
    /* A left-censored ticket may already have been retired by the backend
     * before arming. Record its genuine positive API result once as well. */
    if(ready==1)rsx_ring_progress_metal_completed(ticket,UINT64_C(0x8000000000000001));
    return ready;
}
/* A pass can stop inside a primitive -- put lands between BEGIN and END, the
 * rest still to be written -- and the engine then takes no ticket: the draw
 * is not recorded yet. That is "not now", not a failure: the issue waits for
 * the primitive to end (rsx_deferred_report_ops.issue_ready). Treating it as
 * a failure froze publication for the rest of the run. */
static int gcm_report_issue_ready(void *user){
    (void)user;
    if(s_report_live_lifetime)return 1;
    return !rsx_draw_engine_in_primitive();
}
static const rsx_deferred_report_ops s_report_ops={NULL,gcm_report_issue,gcm_report_status,gcm_report_publish,gcm_report_issue_ready};
/* A failed queue no longer stays frozen: once the stream is outside a
 * primitive, a full checked wait on the backend genuinely completes all
 * recorded work, and the records not yet applied are published in order
 * (rsx_reports_recover). 1 recovered (or nothing to do), 0 not yet (inside a
 * primitive: tried again after the next pass), -1 impossible (the backend
 * itself failed or the live provider owns the queue): publication stays
 * stopped, as before, and says so. */
static int s_reports_recovering;
/* Failed inside a primitive: the walker keeps walking to reach the END (a
 * record it meets meanwhile stops it, as before), and recovery runs after. */
static int s_reports_recover_pending;
static int gcm_reports_try_recover_core(const char* when);
static int gcm_reports_try_recover(const char* when){
    const int r=gcm_reports_try_recover_core(when);
    s_reports_recover_pending=r==0;
    return r;
}
static int gcm_reports_try_recover_core(const char* when){
    if(!s_reports.failed)return 1;
    if(s_report_live_lifetime||gcm_reports_live()||!rsx_draw_engine_async_available())return -1;
    if(rsx_draw_engine_in_primitive())return 0;
    s_reports_recovering=1;
    const int flushed=rsx_draw_engine_flush_checked()==1;
    s_reports_recovering=0;
    if(!flushed)return -1;
    const uint32_t pending=s_reports.count;
    const int n=rsx_reports_recover(&s_reports,&s_report_ops);
    if(n<0)return -1;
    s_report_live_lifetime=0;
    fprintf(stderr,"[deferred reports] recovered (%s): %d of %u queued records published after a full GPU wait; publication resumes (recoveries=%llu)\n",
            when,n,pending,(unsigned long long)s_reports.recoveries);
    return 1;
}
static int gcm_reports_progress(int wait,int issue){
    if(!s_deferred_reports)return 1;
    uint32_t target=ring_target();
    if(target&&atomic_load_explicit(&s_ring_snapshot_target,memory_order_acquire)!=target){
        atomic_store_explicit(&s_ring_snapshot_target,target,memory_order_release);
        for(uint32_t i=0;i<s_reports.count;i++){
            const rsx_deferred_report *r=&s_reports.records[(s_reports.head+i)%RSX_DEFERRED_REPORT_STORAGE];
            if(r->operation&&r->ea==target){
                ring_track(r->ea,r->argument,r->ticket);
                ring_note(RSX_RING_PENDING_SNAPSHOT,r->ea,r->argument,r->ticket,s_reports.generation);
            }
        }
    }
    /* A failure from an earlier pass that could not recover then (inside a
     * primitive) recovers as soon as it can. */
    int recover=s_reports.failed&&!s_reports_recovering?gcm_reports_try_recover("retry"):1;
    int was_failed=s_reports.failed;
    int ok=!s_reports.failed&&rsx_reports_progress(&s_reports,&s_report_ops,wait,issue);
    if(ok&&!s_reports.count)s_report_live_lifetime=0;
    if(!ok&&!was_failed){
        fprintf(stderr,"[deferred reports] FAILED; publication stopped pending=%u issued=%llu published=%llu\n",s_reports.count,(unsigned long long)s_reports.issued,(unsigned long long)s_reports.published);
        if(!s_reports_recovering){
            recover=gcm_reports_try_recover("at failure");
            if(recover>0)ok=rsx_reports_progress(&s_reports,&s_report_ops,wait,issue);
            else if(recover==0)fprintf(stderr,"[deferred reports] inside a primitive: recovery waits for it to end\n");
        }
    }
    /* Checked REF stops only when publication cannot recover: freezing it
     * while a recovery is still possible stopped every later pass, so the
     * recovery never came. */
    if(s_reports.failed&&recover<0&&s_early_fifo_sync&&gcm_checked_ref_mode())gcm_checked_ref_fail("early-release-completion",s_fifo_getoff);
    return ok;
}
static int gcm_reports_can_defer(void){
    return s_deferred_reports&&(gcm_reports_live()||(!rsx_live_draw_enabled()&&rsx_draw_engine_async_available()));
}
/* Validate the original stream position, not the later issue position. The
 * single provider binding cannot change while any queued record remains. */
static int gcm_reports_admit(void){
    if(s_reports.failed)return 0;
    if(gcm_reports_live()){
        uint64_t lifetime=rsx_live_draw_report_batch_lifetime();
        if(!lifetime||!rsx_live_draw_report_batch_admit(lifetime)||
           (s_reports.count&&s_report_live_lifetime!=lifetime))
            return rsx_reports_fail(&s_reports,NULL,"live-admission",0,0,0,0);
        s_report_live_lifetime=lifetime;
    }else if(s_report_live_lifetime)return rsx_reports_fail(&s_reports,NULL,"live-provider-changed",0,0,0,0);
    return 1;
}
static int gcm_reports_dependency(void){
    if(!s_deferred_reports)return 1;
    /* The recovery's own full wait: it publishes everything right after. */
    if(s_reports_recovering)return 1;
    cellGcm_rsx_consumer_begin();int ok=gcm_reports_progress(1,1);
    cellGcm_rsx_consumer_end();return ok;
}
/* Draw-engine waits (surface/depth readback into guest memory, synchronous
 * flushes) pass this barrier first. A critical trace records it as kind 19
 * with a reason outside the source-line range, so the synchronous commit
 * that follows can be attributed. Diagnostic only; same dependency. */
#define GCM_BARRIER_ENGINE 0x10000u
#define GCM_BARRIER_NV0039 0x10039u
#define GCM_BARRIER_QUIET 0xffffffffu /* caller records its own event */
static int gcm_engine_report_barrier(void){
    if(!ps3_critical_enabled()||s_engine_barrier_reason==GCM_BARRIER_QUIET)return gcm_reports_dependency();
    uint64_t capture=ps3_critical_capture_id(),start=ps3_critical_now_ns();
    uint64_t pending=s_reports.count,issued=s_reports.issued,published=s_reports.published;
    int ok=gcm_reports_dependency();
    uint64_t w[7]={start,pending,issued,s_reports.issued,published,s_reports.published,(uint64_t)ok};
    ps3_critical_emit_capture(capture,19,s_engine_barrier_reason?s_engine_barrier_reason:GCM_BARRIER_ENGINE,0,w,7);
    return ok;
}
static int gcm_reports_sync_barrier_core(u32 reason);
static int gcm_reports_sync_barrier_at(u32 reason){
    rsx_fifo_busy_enter(RSX_FIFO_BUSY_SYNC);
    if(!gph_enabled()){const int ok=gcm_reports_sync_barrier_core(reason);rsx_fifo_busy_leave(RSX_FIFO_BUSY_SYNC);return ok;}
    const uint64_t t0=gph_now();const int ok=gcm_reports_sync_barrier_core(reason);
    gph_site(reason,gph_now()-t0);rsx_fifo_busy_leave(RSX_FIFO_BUSY_SYNC);return ok;
}
static int gcm_reports_sync_barrier_core(u32 reason){
    if(!s_deferred_reports)return 1;
    uint64_t capture=ps3_critical_capture_id(),start=ps3_critical_enabled()?ps3_critical_now_ns():0;
    uint64_t pending=s_reports.count,issued=s_reports.issued,published=s_reports.published;
    int ok=gcm_reports_dependency();
    if(ok&&rsx_live_draw_enabled())rsx_live_draw_flush();
    if(ok&&rsx_draw_engine_async_available()){
        const u32 outer=s_engine_barrier_reason;s_engine_barrier_reason=GCM_BARRIER_QUIET;
        ok=rsx_draw_engine_flush_checked()==1;s_engine_barrier_reason=outer;
    }
    if(start){uint64_t w[7]={start,pending,issued,s_reports.issued,published,s_reports.published,(uint64_t)ok};ps3_critical_emit_capture(capture,19,reason,0,w,7);}
    return ok;
}
/* NV308A/NV309E inline image data is applied below as an immediate CPU write
 * at its stream position. It must not overtake earlier deferred guest reports
 * or labels, so those publish first. The default barrier additionally commits
 * all recorded GPU work and waits for it. That wait protects no data here: the
 * register-file engine snapshots vertex, constant and texture bytes when it
 * records a draw, and the backend never reads guest memory in place. It does
 * cost one GPU round trip per packet -- every cellGcmSetFragmentProgramParameter
 * -- about 1,100 per frame in MAG's menu. PS3RECOMP_GCM_INLINE_NO_GPU_WAIT=1
 * keeps only the report ordering. Opt-in while it is measured. */
static int s_inline_no_gpu_wait=-1;
static int gcm_inline_image_barrier_core(void);
static int gcm_inline_image_barrier(void){
    rsx_fifo_busy_enter(RSX_FIFO_BUSY_SYNC);
    if(!gph_enabled()){const int ok=gcm_inline_image_barrier_core();rsx_fifo_busy_leave(RSX_FIFO_BUSY_SYNC);return ok;}
    const uint64_t t0=gph_now();const int ok=gcm_inline_image_barrier_core();
    s_gph.inline_ns+=gph_now()-t0;s_gph.inline_n++;rsx_fifo_busy_leave(RSX_FIFO_BUSY_SYNC);return ok;
}
static int gcm_inline_image_barrier_core(void){
    if(s_inline_no_gpu_wait<0){
        const char *e=getenv("PS3RECOMP_GCM_INLINE_NO_GPU_WAIT");
        s_inline_no_gpu_wait=e&&!strcmp(e,"1");
    }
    if(!s_inline_no_gpu_wait||!s_deferred_reports)return gcm_reports_sync_barrier();
    uint64_t capture=ps3_critical_capture_id(),start=ps3_critical_enabled()?ps3_critical_now_ns():0;
    uint64_t pending=s_reports.count,issued=s_reports.issued,published=s_reports.published;
    int ok=gcm_reports_dependency();
    if(ok&&rsx_live_draw_enabled()){
        /* Recorded LIVE draws own their copied inputs. The dependency above
         * still completes pending reports; only the redundant whole-work
         * flush may be omitted, with this opt-in and a valid batch provider.
         * Keep the old boundary for disabled batching or partial primitives. */
        uint64_t lifetime=gcm_reports_live()?rsx_live_draw_report_batch_lifetime():0;
        if(!lifetime||!rsx_live_draw_report_batch_admit(lifetime))rsx_live_draw_flush();
    }
    if(start){uint64_t w[7]={start,pending,issued,s_reports.issued,published,s_reports.published,(uint64_t)ok};ps3_critical_emit_capture(capture,19,__LINE__,0,w,7);}
    return ok;
}
/* Early release eligibility. A label's value comes from the command stream.
 * A diagnostic ring-progress target keeps completion-gated publication, since
 * its observer treats publication as a GPU receipt; later records then queue
 * behind it in order. */
static int gcm_early_label(u32 ea){
    if(!s_early_release)return 0;
    const u32 target=ring_target();
    if(target&&target==ea){
        static int noted;if(!noted++)fprintf(stderr,"[early release] observed progress word %08X stays completion-gated\n",ea);
        return 0;
    }
    return 1;
}
/* gcm_report_publish writes a fixed value per type and a host timestamp: no
 * report type carries a measured GPU result. A type that someday does must
 * return 0 here so it publishes only after completion. */
static int gcm_report_value_synthesized(u32 argument){(void)argument;return 1;}
static int gcm_early_report(u32 argument){return s_early_release&&gcm_report_value_synthesized(argument);}
/* Early release removes the GPU waits that used to pace the FIFO, so bound
 * how far it may run ahead instead: at each FIFO flip, commit the frame's
 * recorded work asynchronously and keep its ticket; before the next frame
 * proceeds, wait until the frame PS3RECOMP_RSX_MAX_FRAMES_AHEAD (default 3,
 * 0 = unbounded) flips back has genuinely completed. One in-order queue, so
 * that also covers any other renderer's work queued before it. */
static uint64_t gcm_bound_now(void){
#ifdef _WIN32
    LARGE_INTEGER c,f;QueryPerformanceCounter(&c);QueryPerformanceFrequency(&f);
    return (uint64_t)(c.QuadPart/f.QuadPart)*1000000000ull+(uint64_t)(c.QuadPart%f.QuadPart)*1000000000ull/(uint64_t)f.QuadPart;
#else
    struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000000000ull+(uint64_t)t.tv_nsec;
#endif
}
static void gcm_frame_bound(void){
    if(!s_early_release||!s_frames_ahead||s_reports.failed||!rsx_draw_engine_async_available())return;
    const u64 ticket=rsx_draw_engine_submit_async();
    if(!ticket)return; /* mid-primitive or failed: the failure path reports itself */
    s_frame_ticket[s_frame_count%GCM_FRAME_RING]=ticket;++s_frame_count;
    int waited=0;
    if(s_frame_count>s_frames_ahead){
        const u64 old=s_frame_ticket[(s_frame_count-1u-s_frames_ahead)%GCM_FRAME_RING];
        int ready=rsx_draw_engine_completion_status(old,0);
        if(ready==0){
            const uint64_t t0=gcm_bound_now();
            ready=rsx_draw_engine_completion_status(old,1);
            const uint64_t dt=gcm_bound_now()-t0;
            ++s_frame_waits;s_frame_wait_ns+=dt;if(dt>s_frame_wait_max_ns)s_frame_wait_max_ns=dt;waited=1;
        }
        if(ready<0)s_reports.failed=1;
    }
    static uint64_t last;const uint64_t now=gcm_bound_now();
    if((s_frame_log||waited)&&(!last||now-last>=2000000000ull)){
        last=now;
        fprintf(stderr,"[rsx inflight gcm] frames=%llu bound=%u waits=%llu wait_ms=%.1f max_wait_ms=%.2f reports_pending=%u gated=%u max_pending=%u applied_early=%llu capacity=%u capacity_waits=%llu\n",
            (unsigned long long)s_frame_count,s_frames_ahead,(unsigned long long)s_frame_waits,s_frame_wait_ns/1e6,s_frame_wait_max_ns/1e6,
            s_reports.count,s_reports.gated,s_reports.max_pending,(unsigned long long)s_reports.applied_early,
            rsx_reports_capacity(&s_reports),(unsigned long long)s_reports.capacity_waits);
    }
}
/* Early SET_REFERENCE: commit the work recorded so far without waiting, and
 * queue a receipt so its genuine completion is still verified. A later
 * failure freezes certification (gcm_reports_progress). */
static int gcm_early_reference_receipt(void){
    extern u32 g_rsx_last_reference;
    if(s_reports.failed||!gcm_checked_backend_ready())return 0;
    rsx_deferred_report r={0};r.operation=2;r.context=0x50u;r.argument=g_rsx_last_reference;r.vm=(uintptr_t)vm_base;
    r.capture=ps3_critical_capture_id();
    return gcm_reports_admit()&&rsx_reports_enqueue_early(&s_reports,&s_report_ops,r)&&rsx_reports_issue(&s_reports,&s_report_ops);
}
/* PS3RECOMP_RSX_LABEL_LAG=<hex EA> (opt-in diagnostic, numbers only): for label
 * writes (semaphore releases of either class) that land on that guest word, print when the FIFO
 * consumes each one (critical-trace clock) and the command's get offset; from
 * the first such release, a sampler prints every change of the guest put
 * pointer for 40 s, so the time put passed each release can be found offline. */
static u32 s_lag_ea=1u;
static int s_lag_sampler;
/* PS3RECOMP_RSX_LABEL_LAG_WINDOW=<start_s>,<seconds> (default 0,40): sample
 * put, and print consume and pass lines, only in that window, counted from
 * the release's first consume -- so a window in gameplay is not spent on
 * loading. s_lag_from/s_lag_to: the window on the critical-trace clock. */
static volatile uint64_t s_lag_from,s_lag_to;
static int gcm_lag_in_window(void){
    const uint64_t now=ps3_critical_now_ns();
    return s_lag_to&&now>=s_lag_from&&now<s_lag_to;
}
static DWORD WINAPI gcm_lag_sampler(LPVOID unused){
    (void)unused;u32 last=0xFFFFFFFFu;unsigned lines=0;
    while(ps3_critical_now_ns()<s_lag_from){
#ifdef _WIN32
        Sleep(50);
#else
        {const struct timespec ts={0,50000000};nanosleep(&ts,NULL);}
#endif
    }
    const uint64_t end=s_lag_to;
    while(ps3_critical_now_ns()<end&&lines<2000000u){
        const u32 put=vm_read32(GCM_CONTROL_GUEST_ADDR+0);
        if(put!=last){last=put;lines++;fprintf(stderr,"[label-lag] t=%llu put=0x%08X\n",(unsigned long long)ps3_critical_now_ns(),put);}
#ifdef _WIN32
        Sleep(0);
#else
        {const struct timespec ts={0,20000};nanosleep(&ts,NULL);}
#endif
    }
    return 0;
}
static void gcm_label_lag_note(u32 ea,u32 method,u32 value){
    if(s_lag_ea==1u){const char *e=getenv("PS3RECOMP_RSX_LABEL_LAG");s_lag_ea=e&&*e?(u32)strtoul(e,0,16):0u;}
    if(!s_lag_ea||ea!=s_lag_ea)return;
    if(!s_lag_sampler){
        double start=0,secs=40;const char*w=getenv("PS3RECOMP_RSX_LABEL_LAG_WINDOW");
        if(w)sscanf(w,"%lf,%lf",&start,&secs);
        if(start<0)start=0;if(secs<=0||secs>3600)secs=40;
        const uint64_t now=ps3_critical_now_ns();
        s_lag_from=now+(uint64_t)(start*1e9);s_lag_to=s_lag_from+(uint64_t)(secs*1e9);
        s_lag_sampler=1;HANDLE h=CreateThread(NULL,0,gcm_lag_sampler,NULL,0,NULL);if(h)CloseHandle(h);
        fprintf(stderr,"[label-lag] window %.1f s after the first consume, %.1f s long\n",start,secs);
    }
    if(!gcm_lag_in_window())return;
    static unsigned n;
    if(n++<200000u)fprintf(stderr,"[label-lag] t=%llu consume ea=0x%08X method=0x%04X value=0x%08X get=0x%08X\n",
        (unsigned long long)ps3_critical_now_ns(),ea,method,value,s_fifo_getoff);
}
/* Label writes retain the existing value/byte-order semantics, but release
 * guest reuse only after the same genuine ordered GPU completion as reports,
 * unless early release applies them at their stream position. */
static int gcm_defer_label_get(u32 ea,u32 value,u32 method,u32 fifo_ea,u32 get_before_publish){
    const u32 trace_id=gcm_release_seen(ea,value);
    if(s_lag_ea)gcm_label_lag_note(ea,method,value);
    if(!gcm_reports_admit())return 0;
    ring_note(RSX_RING_DECODE,ea,value,0,((uint64_t)method<<32)|fifo_ea);
    rsx_deferred_report r={0};r.operation=1;r.main_memory=1;r.trace_id=trace_id;
    if(gph_enabled()){r.enqueued_ns=gph_now();s_reports.clock=gph_now;}
    r.ea=ea;r.argument=value;r.context=method;r.vm=(uintptr_t)vm_base;
    r.capture=ps3_critical_capture_id();r.start_ns=ps3_critical_enabled()?ps3_critical_now_ns():0;
    u64 limit=ppu_vm_size?(u64)ppu_vm_size:UINT64_C(0x100000000);
    if(!vm_base||(u64)ea+4u>limit){s_reports.failed=1;fprintf(stderr,"[deferred reports] invalid label destination %08X; publication stopped\n",ea);return 0;}
    /* A threshold enqueue can synchronously publish. GET must already lead
     * an NV406E RELEASE when a guest observes its label. */
    if(get_before_publish)vm_write32(GCM_CONTROL_GUEST_ADDR+4,get_before_publish);
    unsigned failed=s_reports.failed;
    int ok=gcm_early_label(ea)?rsx_reports_enqueue_early(&s_reports,&s_report_ops,r):rsx_reports_enqueue(&s_reports,&s_report_ops,r);
    ring_note(RSX_RING_ENQUEUE,ea,value,0,((uint64_t)(ok!=0)<<63)|s_reports.count);
    if(!ok&&!failed)fprintf(stderr,"[deferred reports] label enqueue FAILED; publication stopped\n");
    return ok;
}
static int gcm_defer_label(u32 ea,u32 value,u32 method,u32 fifo_ea){
    return gcm_defer_label_get(ea,value,method,fifo_ea,0);
}

/* Separate diagnostic capture only. Counts are FIFO draw-method words, not
 * certified encoded draws or visibility results. Unknown initial state stays
 * explicit until an actual enable and clear have been observed. */
static void gcm_query_observe(u32 method,u32 argument,u32 fifo){
    if(!s_query_observe)return;
    static u64 generation;static u32 enabled,known,draws,clear_argument;
    if(method==0x1814u||method==0x1824u){++draws;return;}
    if(method==0x17ccu){enabled=argument;known|=1u;}
    else if(method==0x17c8u){++generation;draws=0;clear_argument=argument;known|=2u;}
    else if(method!=0x1800u)return;
    if(!ps3_critical_enabled()||ps3_critical_capture_id()!=2)return;
    uint64_t id=ps3_critical_capture_id();
    uint64_t w[7]={method,argument,enabled,known,draws,s_report_dma,clear_argument};
    ps3_critical_emit_capture(id,22,fifo,generation,w,7);
}

static void gcm_get_report(u32 argument){
    rsx_deferred_report r={0};r.argument=argument;r.context=s_report_dma;r.index=(argument&0xffffffu)/16u;
    r.vm=(uintptr_t)vm_base;r.capture=ps3_critical_capture_id();
    r.start_ns=ps3_critical_enabled()?ps3_critical_now_ns():0;
    r.main_memory=r.context!=GCM_REPORT_DMA_LOCAL;
    if(!gcm_report_destination(argument,r.context,&r.ea))goto invalid;
    r.trace_id=gcm_release_seen(r.ea,argument);
    if(s_lag_ea&&r.main_memory&&r.ea<=s_lag_ea&&s_lag_ea-r.ea<16u)gcm_label_lag_note(s_lag_ea,0x1800u,argument);
    {static unsigned reports;if(reports++<6)printf("[GET_REPORT] type=%u idx=%u context=%08X ea=%08X%s\n",argument>>24,r.index,r.context,r.ea,r.main_memory?"":" host-only");}
    if(gcm_reports_can_defer()){
        if(!gcm_reports_admit())goto invalid;
        unsigned failed=s_reports.failed;
        const int ok=gcm_early_report(argument)?rsx_reports_enqueue_early(&s_reports,&s_report_ops,r):rsx_reports_enqueue(&s_reports,&s_report_ops,r);
        if(!ok&&!failed)
            fprintf(stderr,"[deferred reports] enqueue FAILED; publication stopped pending=%u\n",s_reports.count);
        return;
    }
    if(!gcm_reports_dependency())goto invalid;
    if(gcm_checked_ref_mode() && s_checked_completion_ready) {
        if(!gcm_checked_backend_flush()) {gcm_checked_ref_fail("report-backend-completion",s_fifo_getoff);goto invalid;}
    } else {
        if(rsx_live_draw_enabled())rsx_live_draw_flush();
        if(rsx_draw_engine_enabled())rsx_draw_engine_flush();
    }
    if(gcm_report_publish(NULL,&r))return;
invalid:
    if(r.start_ns){uint64_t w[5]={r.start_ns,r.ea,argument,r.context,0};ps3_critical_emit_capture(r.capture,PS3_CRITICAL_REPORT,r.ea,r.index,w,5);}
    {static unsigned warnings;if(warnings++<8)fprintf(stderr,"[cellGcmSys] GET_REPORT rejected context=%08X offset=%06X\n",r.context,argument&0xffffffu);}
}

/* RSX get pointer (IO offset) + one-deep CALL return slot. The FIFO-wrap
 * recycle path teleports these when it resets a ring without a JUMP command. */
/* Milliseconds on a monotonic clock, for the runtime's own timeouts and rate
 * logs. Off Windows this returned 0, so every interval measured with it was
 * 0 there: rate logs never printed and timeouts never expired. */
unsigned long long ps3_ms_now(void)
{
#ifdef _WIN32
    return (unsigned long long)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
#endif
}

static u32 s_sema_offset = 0;   /* NV406E semaphore offset (label window) */
/* A timeout belongs to one pending FIFO argument, not to its label/value:
 * titles reuse both on every frame. Keep retries on the original deadline,
 * and retire it when the command is consumed or the FIFO/context is reset. */
static struct {
    int active;
    u32 packet_io, argument_ea, offset, value;
    unsigned long long started_ms;
    unsigned long long started_us;   /* GCM_SEMA_STATS: when the hold began */
} s_sema_wait;
static uint64_t s_ft_sema_t0;  /* PS3_FTRACE: start of the current acquire wait */
static void gcm_sema_wait_clear(void) {
    s_sema_wait.active = 0;
    s_ft_sema_t0 = 0;
}

/* NV406E SEMAPHORE_ACQUIRE switches (docs/GCM_SEMAPHORE_ACQUIRE.md), read
 * together at the first acquire the walker meets:
 *
 *   GCM_SEMA_ACQUIRE=1        hold the walker until the label matches.
 *   GCM_SEMA_ACQUIRE_MS=<ms>  bound on one held acquire (unset or 0: none).
 *   GCM_SEMA_ACQUIRE_LABELS=<offset>[,<offset>...]
 *                             with GCM_SEMA_ACQUIRE=1, hold only on these label
 *                             offsets; an acquire on any other label passes at
 *                             once, as with GCM_SEMA_ACQUIRE unset.
 *   GCM_SEMA_KICK=1           while the walker is held on an acquire, an SPU
 *                             transfer that writes that label wakes it at once,
 *                             and its idle wait is at most 1 ms, so a label any
 *                             other writer sets is seen within about a
 *                             millisecond instead of at the next kick or 4 ms
 *                             tick.
 *   GCM_SEMA_STATS=1          one [SEMA stats] line every 5 s, per label.
 *
 * Every one of them is off unless set. None changes which value an acquire
 * waits for: scope decides whether a label holds the walker at all, and the
 * kick only shortens how long the walker takes to notice a write. */
enum { GCM_SEMA_SCOPE_MAX = 16, GCM_SEMA_STAT_LABELS = 8 };
static struct {
    int read;
    int block;                 /* GCM_SEMA_ACQUIRE */
    unsigned bound_ms;         /* GCM_SEMA_ACQUIRE_MS */
    unsigned scope_n;          /* GCM_SEMA_ACQUIRE_LABELS; 0: every label */
    u32 scope[GCM_SEMA_SCOPE_MAX];
    int stats;                 /* GCM_SEMA_STATS */
} s_sema_cfg;
/* GCM_SEMA_KICK, read by SPU threads in gcm_note_spu_put: -1 until the walker
 * reads the switches, then 0 or 1. */
static int s_sema_kick = -1;
/* The label the walker is held on (guest EA), and the value it waits for;
 * 0: not held. Set by the walker when a pass stops on an acquire, taken by
 * the transfer that writes it, cleared when the next pass starts. */
static _Atomic u32 s_sema_kick_ea, s_sema_kick_want;
static _Atomic unsigned long long s_sema_kicks, s_sema_self_kicks;

static u32 gcm_sema_scope_parse(const char* s, u32* out, unsigned max, unsigned* n)
{
    unsigned bad = 0;
    *n = 0;
    while (s && *s) {
        while (*s == ',' || *s == ' ' || *s == ';') s++;
        if (!*s) break;
        char* end = NULL;
        const unsigned long v = strtoul(s, &end, 0);
        if (end == s || v > 0xFFFFul || (*end && *end != ',' && *end != ' ' && *end != ';')) {
            bad++;
            while (*s && *s != ',' && *s != ' ' && *s != ';') s++;
            continue;
        }
        if (*n < max) out[(*n)++] = (u32)v;
        else bad++;
        s = end;
    }
    return bad;
}

static void gcm_sema_config(void)
{
    if (s_sema_cfg.read) return;
    const char* e = getenv("GCM_SEMA_ACQUIRE");
    const char* t = getenv("GCM_SEMA_ACQUIRE_MS");
    const char* l = getenv("GCM_SEMA_ACQUIRE_LABELS");
    const char* k = getenv("GCM_SEMA_KICK");
    const char* st = getenv("GCM_SEMA_STATS");
    s_sema_cfg.block = e ? atoi(e) : 0;
    s_sema_cfg.bound_ms = t ? (unsigned)atoi(t) : 0;
    s_sema_cfg.stats = st && *st && strcmp(st, "0") != 0;
    if (l && *l) {
        const u32 bad = gcm_sema_scope_parse(l, s_sema_cfg.scope, GCM_SEMA_SCOPE_MAX, &s_sema_cfg.scope_n);
        if (bad)
            fprintf(stderr, "[SEMA] GCM_SEMA_ACQUIRE_LABELS=%s: %u entr%s not understood (label offsets 0..0xFFFF,"
                            " at most %d), ignored\n", l, bad, bad == 1 ? "y" : "ies", GCM_SEMA_SCOPE_MAX);
        if (!s_sema_cfg.scope_n)
            fprintf(stderr, "[SEMA] GCM_SEMA_ACQUIRE_LABELS names no label: every label is held\n");
    }
    if (s_sema_cfg.block && (s_sema_cfg.scope_n || s_sema_cfg.stats || (k && *k && strcmp(k, "0")))) {
        fprintf(stderr, "[SEMA] acquire: holds on %s, bound %u ms%s%s\n",
                s_sema_cfg.scope_n ? "the listed labels" : "every label", s_sema_cfg.bound_ms,
                k && *k && strcmp(k, "0") ? ", SPU label writes wake the walker" : "",
                s_sema_cfg.stats ? ", stats every 5 s" : "");
        for (unsigned i = 0; i < s_sema_cfg.scope_n; i++)
            fprintf(stderr, "[SEMA]   held label offset 0x%X\n", s_sema_cfg.scope[i]);
    } else if (!s_sema_cfg.block && (s_sema_cfg.scope_n || (k && *k && strcmp(k, "0")))) {
        fprintf(stderr, "[SEMA] GCM_SEMA_ACQUIRE_LABELS and GCM_SEMA_KICK act only with GCM_SEMA_ACQUIRE=1:"
                        " every acquire passes at once\n");
    }
    s_sema_cfg.read = 1;
    __atomic_store_n(&s_sema_kick, (s_sema_cfg.block && k && *k && strcmp(k, "0")) ? 1 : 0, __ATOMIC_RELEASE);
}

static int gcm_sema_in_scope(u32 offset)
{
    if (!s_sema_cfg.scope_n) return 1;
    for (unsigned i = 0; i < s_sema_cfg.scope_n; i++)
        if (s_sema_cfg.scope[i] == (offset & 0xFFFFu)) return 1;
    return 0;
}

/* GCM_SEMA_STATS: what each label's acquires did since the last line. An
 * acquire is counted once, when it is consumed: at once (`at_once`: the label
 * already matched, or the label is outside GCM_SEMA_ACQUIRE_LABELS,
 * `unscoped`), or after a hold that ended on a match (`satisfied`) or on the
 * bound (`timed_out`). `held_ms` is the walker's time held, `max_ms` the
 * longest single hold. Labels past the table's size share one `other` row. */
enum { GCM_SEMA_END_AT_ONCE, GCM_SEMA_END_UNSCOPED, GCM_SEMA_END_SATISFIED, GCM_SEMA_END_TIMEOUT };
static struct {
    u32 offset;
    unsigned long long n[4], held_us, max_us;
} s_sema_stat[GCM_SEMA_STAT_LABELS + 1];
static unsigned s_sema_stat_n;
static unsigned long long s_sema_stat_t0_us, s_sema_stat_kicks0, s_sema_stat_self0;
unsigned long long ps3_qpc_us(void);

static void gcm_sema_stats_print(unsigned long long now)
{
    const unsigned long long kicks = atomic_load(&s_sema_kicks), self = atomic_load(&s_sema_self_kicks);
    fprintf(stderr, "[SEMA stats] %.1f s: kicks=%llu self_kicks=%llu",
            (double)(now - s_sema_stat_t0_us) / 1e6, kicks - s_sema_stat_kicks0, self - s_sema_stat_self0);
    for (unsigned i = 0; i <= GCM_SEMA_STAT_LABELS; i++) {
        if (i == GCM_SEMA_STAT_LABELS ? !(s_sema_stat[i].n[0] | s_sema_stat[i].n[1] | s_sema_stat[i].n[2] |
                                          s_sema_stat[i].n[3])
                                      : i >= s_sema_stat_n) continue;
        if (i == GCM_SEMA_STAT_LABELS) fprintf(stderr, "; other:");
        else fprintf(stderr, "; off=0x%X:", s_sema_stat[i].offset);
        fprintf(stderr, " at_once=%llu unscoped=%llu satisfied=%llu timed_out=%llu held_ms=%.1f max_ms=%.1f",
                s_sema_stat[i].n[GCM_SEMA_END_AT_ONCE], s_sema_stat[i].n[GCM_SEMA_END_UNSCOPED],
                s_sema_stat[i].n[GCM_SEMA_END_SATISFIED], s_sema_stat[i].n[GCM_SEMA_END_TIMEOUT],
                (double)s_sema_stat[i].held_us / 1000.0, (double)s_sema_stat[i].max_us / 1000.0);
    }
    fputc('\n', stderr);
    for (unsigned i = 0; i <= GCM_SEMA_STAT_LABELS; i++) {
        memset(s_sema_stat[i].n, 0, sizeof s_sema_stat[i].n);
        s_sema_stat[i].held_us = s_sema_stat[i].max_us = 0;
    }
    s_sema_stat_t0_us = now;
    s_sema_stat_kicks0 = kicks;
    s_sema_stat_self0 = self;
}

static void gcm_sema_stat(u32 offset, int end, unsigned long long held_us)
{
    if (!s_sema_cfg.stats) return;
    const unsigned long long now = ps3_qpc_us();
    if (!s_sema_stat_t0_us) {
        s_sema_stat_t0_us = now;
        s_sema_stat_kicks0 = atomic_load(&s_sema_kicks);
        s_sema_stat_self0 = atomic_load(&s_sema_self_kicks);
    }
    unsigned i = 0;
    offset &= 0xFFFFu;
    while (i < s_sema_stat_n && s_sema_stat[i].offset != offset) i++;
    if (i == s_sema_stat_n) {
        if (s_sema_stat_n < GCM_SEMA_STAT_LABELS) s_sema_stat[s_sema_stat_n++].offset = offset;
        else i = GCM_SEMA_STAT_LABELS;
    }
    s_sema_stat[i].n[end]++;
    s_sema_stat[i].held_us += held_us;
    if (held_us > s_sema_stat[i].max_us) s_sema_stat[i].max_us = held_us;
    if (now - s_sema_stat_t0_us >= 5000000ull) gcm_sema_stats_print(now);
}

/* GCM_SEMA_KICK: the walker is about to stop on an acquire of `want` at the
 * label `ea`. Publish it, then look at the label again: a write that landed
 * between the walker's read and the store above found nothing armed, so the
 * walker kicks itself (the same store-then-reread as the park kick). */
void cellGcm_fifo_kick_notify(void);
static void gcm_sema_kick_arm(u32 ea, u32 want)
{
    if (s_sema_kick <= 0 || !ea) return;
    atomic_store(&s_sema_kick_want, want);
    atomic_store(&s_sema_kick_ea, ea);
    if (vm_read32(ea) == want && atomic_exchange(&s_sema_kick_ea, 0u)) {
        atomic_fetch_add(&s_sema_self_kicks, 1ull);
        cellGcm_fifo_kick_notify();
    }
}
/* An SPU transfer of [ea, ea + size) has landed. If it covers the label the
 * walker is held on, wake the walker; it re-reads the label and decides
 * again, so a write of some other value costs one pass and nothing more. */
static void gcm_sema_kick_put(u32 ea, u32 size)
{
    /* Pairs with gcm_sema_kick_arm: either this load sees the armed label,
     * or the walker's reread sees this write. */
    atomic_thread_fence(memory_order_seq_cst);
    u32 le = atomic_load_explicit(&s_sema_kick_ea, memory_order_relaxed);
    if (!le || le - ea >= size) return;
    /* A write of another value (a producer counting up to it) leaves the
     * walker asleep and the label armed. */
    if (vm_read32(le) != atomic_load_explicit(&s_sema_kick_want, memory_order_relaxed)) return;
    if (!atomic_compare_exchange_strong(&s_sema_kick_ea, &le, 0u)) return;
    atomic_fetch_add(&s_sema_kicks, 1ull);
    cellGcm_fifo_kick_notify();
}
static int s_sema_blocked_pass = 0;   /* this drain stopped on a semaphore acquire */
static int s_park_pass = 0;           /* this drain stopped on a self-JUMP park */
/* Backlog past which the drain stops honouring one-flip-per-tick and
 * catches up instead. Sized well above a frame's command list so a
 * title that keeps up never sees this path. */
#define GCM_FIFO_CATCHUP_BYTES 0x10000u
/* How long a self-JUMP park may stand with `put` somewhere else before the
 * drain gives up on it being patched and follows `put` instead. */
#define GCM_PARK_GRACE_MS 50ull
/* How close `current` must get to `end` before the runtime will recycle a ring
 * on the title's behalf. One gcmReserve is 8 bytes; a page of slack keeps a
 * title that is merely near the end from being touched. */
#define GCM_RECYCLE_SLACK 0x1000u
/* How far past the ring's start the walker must have read before the runtime
 * will recycle on the title's behalf. The guest resumes writing at `begin`, so
 * this is the amount of already-consumed head room it gets. */
#define GCM_RECYCLE_MARGIN 0x20000u
static u32 gcm_ea2io(u32 ea);   /* defined with the wrap callback below */
/* Backward JUMPs the walker has taken. The ring recycle waits for this to move:
 * it is the walker following the JUMP-to-begin the recycle wrote, i.e. having
 * consumed the whole tail. g_gcm_fifo_drained_ea == begin cannot say that on its
 * own, because it is also begin before the walker has moved at all. */
static volatile u32 s_fifo_back_jumps = 0;
/* Set while the title's buffer-full callback (cellGcm_fifo_recycle) is waiting
 * for the walker. Its context still reads current == end then, which is exactly
 * what the drain's own overrun recycle looks for; firing that under the
 * callback teleports get to begin and drops the tail the callback is waiting on. */
static volatile int s_fifo_recycle_waiting = 0;

/* Bytes the walker is behind the writer. Linear while put >= get. Once the
 * title's ring wraps, put sits BEHIND get and the backlog is the rest of the
 * ring plus everything from its start to put -- nearly the whole ring, not
 * nothing. Only computed when both pointers lie inside the title's own ring;
 * any other layout (segments linked by JUMPs) reports 0, as before. */
static u32 gcm_fifo_backlog(u32 put, u32 get)
{
    if (put >= get) return put - get;
    if (!s_gcm_context_ea) return 0;
    u32 b = gcm_ea2io(vm_read32(s_gcm_context_ea + 0x0));
    u32 e = gcm_ea2io(vm_read32(s_gcm_context_ea + 0x4));
    if (b == 0xFFFFFFFFu || e == 0xFFFFFFFFu || e <= b) return 0;
    if (get < b || get > e || put < b || put > e) return 0;
    return (e - get) + (put - b);
}
static u32 s_last_ring_off = 0;   /* last offset the walker actually consumed */
static u32 s_fifo_calloff = 0;

/* ---------------------------------------------------------------------------
 * 2D transfer engines (FIFO subchannels != 0).
 *
 * libgcm binds: sub 1/6 = NV0039 (m2mf buffer copy), sub 2 = NV3062 (context
 * surface 2D), sub 3 = NV309E (swizzled surface), sub 4 = NV308A (image from
 * CPU / inline transfer), sub 5 = NV3089 (scaled image).
 *
 * cellGcmSetFragmentProgramParameter patches a fragment program's inline
 * constants by emitting NV3062 (destination surface) + NV308A (COLOR data
 * words) through the FIFO -- it does NOT CPU-write the ucode copy. Without
 * this engine the patched constants stay zero in local memory (demosaic: all
 * its texture-size constants -> UVs scaled by 0 -> uniform output).
 * -----------------------------------------------------------------------*/
extern u32 cellGcmResolveLocated(int local, u32 offset);

static struct {
    u32 dst_dma;      /* NV3062 0x0188 SET_CONTEXT_DMA_IMAGE_DESTIN */
    u32 color_fmt;    /* NV3062 0x0300 SET_COLOR_FORMAT             */
    u32 pitch;        /* NV3062 0x0304 SET_PITCH (dst in bits 16-31) */
    u32 dst_offset;   /* NV3062 0x030C SET_OFFSET_DESTIN            */
    u32 point;        /* NV308A 0x0304 SET_POINT ((y<<16)|x)        */
    u32 size_out;     /* NV308A 0x0308 SET_SIZE_OUT                 */
} s_gcm2d;

static struct {
    u32 src_dma, dst_surf, fmt, op, clip_pt, clip_sz, out_pt, out_sz;
    u32 ds_dx, dt_dy, in_sz, in_fmt, in_off, in_uv;
} s_nv3089;

/* NV309E "swizzled surface" -- the destination object for a scaled-image blit
 * whose target is a swizzled (Morton-ordered) texture rather than a linear
 * surface. Rubber Ducky binds it to the same subchannel this file previously
 * assumed was always NV308A (image-from-CPU), so its SET_OFFSET was being read
 * as an NV308A "point" and the blit destination was never picked up at all.
 * The two are told apart by method 0x0300: NV308A has no such method. */
static struct {
    u32 fmt;        /* 0x0300: (log2h << 24) | (log2w << 16) | format */
    u32 offset;     /* 0x0304: destination offset                     */
    int active;
    int subch;      /* which subchannel NV309E is bound to. Per-subchannel:
                     * this title has NV309E on 4 and NV308A on 5, and a global
                     * flag made 5's NV308A POINT (also 0x0304) be swallowed as
                     * an NV309E offset, breaking every inline transfer. */
} s_nv309e;

/* Execute one NV3089 blit into the currently-bound NV3062 destination surface.
 * Point-sampled: ds/dx and dt/dy are 20.12 fixed point and are 0x100000 (1.0)
 * for the straight uploads this exists for; a scaled blit still lands, just
 * without filtering. */
/* Morton/Z-order offset for an NV309E swizzled surface: interleave the low
 * min(l2w,l2h) bits of x and y, then append the remaining bits of the larger
 * dimension above them. */
static u32 nv309e_swz(u32 x, u32 y, u32 l2w, u32 l2h)
{
    u32 n = l2w < l2h ? l2w : l2h, off = 0;
    for (u32 i = 0; i < n; i++)
        off |= (((x >> i) & 1u) << (2 * i)) | (((y >> i) & 1u) << (2 * i + 1));
    if (l2w > l2h)      off |= (x >> n) << (2 * n);
    else if (l2h > l2w) off |= (y >> n) << (2 * n);
    return off;
}

/* IMAGE_IN_POINT is 12.4 fixed point per axis; DS_DX / DT_DY step the source in 20 fractional bits (1.0 = 0x100000).
 * The origin in the steps' scale is therefore origin << 16: an origin of one texel (0x10) is 0x100000. */
static inline u64 nv3089_origin(u32 p) { return (u64)p << 16; }

/* The draw engine renders on the host GPU, so the scene a title copies out
 * with NV3089 is not in guest memory, and what it copies in never reaches the
 * engine's surfaces. Around the guest-memory copy below: write the source
 * rectangle back from any engine surface first, and push the written
 * rectangle into any engine surface after. 32-bit pixels only. */
static void nv3089_engine_read(u32 in_pitch, u32 out_w, u32 out_h)
{
    if (!rsx_draw_engine_enabled() || !out_w || !out_h) return;
    const u32 u0 = s_nv3089.in_uv & 0xFFFF, v0 = s_nv3089.in_uv >> 16;   /* 12.4 */
    const u32 sx0 = (u32)(nv3089_origin(u0) >> 20), sy0 = (u32)(nv3089_origin(v0) >> 20);
    const u32 sx1 = (u32)((nv3089_origin(u0) + (u64)(out_w - 1) * s_nv3089.ds_dx) >> 20);
    const u32 sy1 = (u32)((nv3089_origin(v0) + (u64)(out_h - 1) * s_nv3089.dt_dy) >> 20);
    if (sx1 < sx0 || sy1 < sy0) return;
    const u32 loc = (s_nv3089.src_dma != 0xFEED0001u) ? RSX_LOCATION_LOCAL : RSX_LOCATION_MAIN;
    rsx_draw_engine_guest_read(loc, s_nv3089.in_off + sy0 * in_pitch + sx0 * 4u, in_pitch,
                               sx1 - sx0 + 1u, sy1 - sy0 + 1u);
}

static void nv3089_engine_wrote(u32 dst_pitch, u32 x0, u32 y0, u32 x1, u32 y1)
{
    if (!rsx_draw_engine_enabled() || x1 <= x0 || y1 <= y0) return;
    const u32 loc = (s_gcm2d.dst_dma != 0xFEED0001u) ? RSX_LOCATION_LOCAL : RSX_LOCATION_MAIN;
    rsx_draw_engine_guest_wrote(loc, s_gcm2d.dst_offset + y0 * dst_pitch + x0 * 4u, dst_pitch,
                                x1 - x0, y1 - y0);
}

/* A guest-memory row copy with the same reservation bookkeeping a coherent
 * PPU store does (ppu_loader.cpp VM_WRITE_COH), once per row instead of per
 * pixel: an SPU holding a reservation on a 128-byte line the row overwrites
 * loses it and gets its lost-reservation event. The two byte swaps a
 * vm_read32/vm_write32 pair does cancel, so the bytes move verbatim. */
static void gcm_row_copy(u32 d, u32 s, u32 n)
{
    extern u8* vm_base;
    const u32 l0 = d & ~127u, l1 = (d + n - 1) & ~127u;
    int reserved = 0;
    for (u32 a = l0; a <= l1 && !reserved; a += 128) reserved = spu_coh_is_reserved(a);
    if (!reserved) { memmove(vm_base + d, vm_base + s, n); return; }
    spu_coh_write_begin(d, n);
    memmove(vm_base + d, vm_base + s, n);
    for (u32 a = l0; a <= l1; a += 128)
        if (spu_coh_is_reserved(a)) spu_coh_notify_write(a);
    spu_coh_write_end();
}

static void nv3089_blit(void)
{
    if(!gcm_reports_sync_barrier())return;
    u32 out_w = s_nv3089.out_sz & 0xFFFF, out_h = s_nv3089.out_sz >> 16;
    u32 out_x = s_nv3089.out_pt & 0xFFFF, out_y = s_nv3089.out_pt >> 16;
    u32 in_pitch = s_nv3089.in_fmt & 0xFFFF;
    u32 dst_pitch = s_gcm2d.pitch >> 16;
    if (!out_w || !out_h || !in_pitch || !dst_pitch) return;
    /* NV3089_GATE=<file>: log every blit's geometry while <file> exists, so a
     * capture covers the scene of interest instead of the first N since boot. */
    { static const char* gate = (const char*)-1; static unsigned poll; static int open_gate;
      if (gate == (const char*)-1) gate = getenv("NV3089_GATE");
      if (gate) {
          if ((poll++ & 63u) == 0) { FILE* g = fopen(gate, "rb"); open_gate = g != NULL; if (g) fclose(g); }
          if (open_gate) {
              int _sl = (s_nv3089.src_dma != 0xFEED0001u), _dl = (s_gcm2d.dst_dma != 0xFEED0001u);
              printf("[NV3089G] fmt=0x%X out=%ux%u at %u,%u in=%ux%u uv=0x%08X ds=0x%X dt=0x%X src=0x%08X/%u dst=0x%08X/%u swz=%d%c",
                     s_nv3089.fmt & 0xFF, out_w, out_h, out_x, out_y,
                     s_nv3089.in_sz & 0xFFFF, s_nv3089.in_sz >> 16, s_nv3089.in_uv,
                     s_nv3089.ds_dx, s_nv3089.dt_dy,
                     cellGcmResolveLocated(_sl, s_nv3089.in_off), in_pitch,
                     cellGcmResolveLocated(_dl, s_gcm2d.dst_offset), dst_pitch,
                     s_nv309e.active, 10);
          }
      } }
    /* A copy out of a surface the live renderer drew exists only on the GPU;
     * mirror 1:1 blits there too (the guest-memory copy below still runs). */
    if (s_nv3089.ds_dx == 0x100000u && s_nv3089.dt_dy == 0x100000u &&
        rsx_live_draw_enabled()) {
        const u32 u0 = (s_nv3089.in_uv & 0xFFFF) >> 4, v0 = (s_nv3089.in_uv >> 16) >> 4;
        const int sl = (s_nv3089.src_dma != 0xFEED0001u);
        const int dl = (s_gcm2d.dst_dma  != 0xFEED0001u);
        rsx_live_draw_blit(sl ? 0u : 1u, s_nv3089.in_off + v0 * in_pitch + u0 * 4u, in_pitch,
                           dl ? 0u : 1u, s_gcm2d.dst_offset + (s_nv3089.out_pt >> 16) * dst_pitch
                                         + (s_nv3089.out_pt & 0xFFFF) * 4u, dst_pitch,
                           out_w, out_h);
    } else if (rsx_live_draw_enabled()) {
        /* Scaled: a resolve. Copy it on the GPU into the display buffer; fall
         * back to presenting the source when that cannot be done. */
        const u32 sl = s_nv3089.src_dma != 0xFEED0001u ? 0u : 1u;
        const u32 dl = s_gcm2d.dst_dma  != 0xFEED0001u ? 0u : 1u;
        const u32 u0 = (s_nv3089.in_uv & 0xFFFF) >> 4, v0 = (s_nv3089.in_uv >> 16) >> 4;
        const int rok = rsx_live_draw_resolve_blit(sl, s_nv3089.in_off + v0 * in_pitch + u0 * 4u, in_pitch,
                                        s_nv3089.ds_dx, s_nv3089.dt_dy, dl, s_gcm2d.dst_offset,
                                        dst_pitch, out_x, out_y, out_w, out_h);
        if (!rok && s_nv3089.in_uv <= 0x00100010u && !s_nv3089.out_pt)
            rsx_live_draw_note_resolve(sl, s_nv3089.in_off, dl, s_gcm2d.dst_offset);
    }
    /* Only the 32-bit colour formats are handled; anything else would need a
     * per-format converter and is better skipped loudly than written wrong. */
    u32 f = s_nv3089.fmt & 0xFF;
    /* NOTE: format 0x3 appears here as a downsample chain (1024x512 -> 1024x256
     * -> 512x128 -> 256x64 -> 128x32, all into one destination) that builds a
     * mip/blur pyramid, and skipping it leaves that texture empty. Treating it
     * as 4-byte A8R8G8B8 like 7/8/0xD is WRONG -- it floods the scene blue
     * (flat-blue coverage 17k -> 537k pixels), so its pixel layout differs.
     * Decode it properly before enabling; do not just add it to this list. */
    /* NV309E swizzled destination. Colour format 0x3 is A8R8G8B8 in the
     * scaled-image enum; this title uses it to build a mip/blur pyramid into a
     * swizzled texture (1024x512 -> 1024x256 -> ... all through NV309E).
     * Writing it LINEARLY into the NV3062 destination is what flooded the scene
     * blue -- wrong destination and wrong layout. */
    { u32 l2w = (s_nv309e.fmt >> 16) & 0xFF, l2h = (s_nv309e.fmt >> 24) & 0xFF;
      static int en = -1;
      /* On by default: this is the mip/blur pyramid. Without it textures have
       * no mip levels, which shows up as aliased blocky tiles and a noise patch
       * where a minified surface should be, and the shell that samples the
       * pyramid draws untextured. NV309E_BLIT=0 disables. */
      if (en < 0) { const char* e = getenv("NV309E_BLIT"); en = e ? atoi(e) : 1; }
      if (en && f == 3 && s_nv309e.active && s_nv309e.offset &&
          (1u << l2w) == out_w && (1u << l2h) == out_h) {
        int sl = (s_nv3089.src_dma != 0xFEED0001u);
        u32 src2 = cellGcmResolveLocated(sl, s_nv3089.in_off);
        u32 dst2 = cellGcmResolveLocated(1, s_nv309e.offset);
        u32 u0b = s_nv3089.in_uv & 0xFFFF, v0b = s_nv3089.in_uv >> 16;
        nv3089_engine_read(in_pitch, out_w, out_h);
        /* Copy words verbatim through raw pointers rather than vm_read32/
         * vm_write32: this moves ~500k pixels per blit and several blits run per
         * frame, and the two byte swaps would cancel anyway. */
        { extern u8* vm_base;
          const u8* sbase = vm_base + src2;
          u8* dbase = vm_base + dst2;
          for (u32 y = 0; y < out_h; y++) {
              u64 sv = nv3089_origin(v0b) + (u64)y * s_nv3089.dt_dy;
              const u8* srow = sbase + (u32)(sv >> 20) * in_pitch;
              for (u32 x = 0; x < out_w; x++) {
                  u64 su = nv3089_origin(u0b) + (u64)x * s_nv3089.ds_dx;
                  memcpy(dbase + (u64)nv309e_swz(x, y, l2w, l2h) * 4,
                         srow + (u32)(su >> 20) * 4, 4);
              }
          } }
        { static int _n = 0; static int cap = -1;
          if (cap < 0) { const char* e = getenv("NV3089_DBG"); cap = e ? atoi(e) : 0; }
          if (cap && _n < cap) { _n++;
            printf("[NV3089] swizzled %ux%u fmt=0x%X src=0x%08X -> NV309E dst=0x%08X%c",
                   out_w, out_h, f, src2, dst2, 10); } }
        return;
      } }
    /* 0x3 is A8R8G8B8 in the scaled-image format enum. This title uses it for
     * two different things: the swizzled mip/blur pyramid handled above, and
     * (with a LINEAR NV3062 destination) copies of the rendered scene surface
     * into the textures its water and effects sample -- e.g.
     * src=0xCE340000 (the scene) -> dst=0xC3746200, which is the single most
     * sampled blended texture in the frame. Skipping those left every one of
     * those textures empty. Same 4-byte pixel layout as the formats already
     * handled. */
    if (f != 3 /* A8R8G8B8 (scale-format enum) */ &&
        f != 7 /* A8R8G8B8 */ && f != 8 /* X8R8G8B8 */ && f != 0xD /* A8B8G8R8 */) {
        /* Log the GEOMETRY of a skipped blit, not just the format: a full-screen
         * copy from the scene surface to a registered display buffer is the
         * composite this title needs, and is worth telling apart from some
         * incidental small transfer. */
        { int _sl = (s_nv3089.src_dma != 0xFEED0001u);
          int _dl = (s_gcm2d.dst_dma  != 0xFEED0001u);
          printf("[NV3089] SKIPPED fmt=0x%X  %ux%u  src=0x%08X(pitch %u,%s) -> dst=0x%08X(pitch %u,%s) at %u,%u%c",
                 f, out_w, out_h,
                 cellGcmResolveLocated(_sl, s_nv3089.in_off), in_pitch, _sl?"LOCAL":"MAIN",
                 cellGcmResolveLocated(_dl, s_gcm2d.dst_offset), dst_pitch, _dl?"LOCAL":"MAIN",
                 out_x, out_y, 10); }
        static int _w = 0;
        if (PS3_LOG_FIRST(_w, 4)) printf("[NV3089] unsupported colour format 0x%X, blit skipped\n", f);
        return;
    }
    int src_local = (s_nv3089.src_dma != 0xFEED0001u);
    int dst_local = (s_gcm2d.dst_dma  != 0xFEED0001u);
    u32 src = cellGcmResolveLocated(src_local, s_nv3089.in_off);
    u32 dst = cellGcmResolveLocated(dst_local, s_gcm2d.dst_offset);
    u32 u0 = s_nv3089.in_uv & 0xFFFF, v0 = s_nv3089.in_uv >> 16;   /* 12.4 start */
    /* Clip to SET_CLIP_POINT/SIZE (destination coordinates). A title tiling a
     * resolve in 512x512 blocks relies on it to stop at the surface edge:
     * Tornado Outbreak's bottom band is 512 rows tall with 208 left in the
     * display buffer, and writing all 512 ran on into the VRAM after it --
     * where its full-screen quad's vertices were staged, so the quad drew with
     * all-zero positions. A zero clip size means unclipped. */
    u32 cx0 = s_nv3089.clip_pt & 0xFFFF, cy0 = s_nv3089.clip_pt >> 16;
    u32 cx1 = (s_nv3089.clip_sz & 0xFFFF) ? cx0 + (s_nv3089.clip_sz & 0xFFFF) : 0xFFFFFFFFu;
    u32 cy1 = (s_nv3089.clip_sz >> 16)    ? cy0 + (s_nv3089.clip_sz >> 16)    : 0xFFFFFFFFu;
    /* Bytes per pixel from the SDK enums (CELL_GCM_TRANSFER_SCALE_FORMAT_*:
     * 7 = R5G6B5, 8 = Y8 -- not 32-bit as they were once labelled). When the
     * destination surface format agrees it is a plain copy of that width; a
     * real format conversion keeps the old 4-byte copy rather than guess. */
    u32 sbpp = (f == 7) ? 2u : (f == 8) ? 1u : 4u;
    u32 dbpp = (s_gcm2d.color_fmt == 4u /* R5G6B5 */) ? 2u
             : (s_gcm2d.color_fmt == 1u /* Y8 */)     ? 1u : 4u;
    u32 bpp = (sbpp == dbpp) ? sbpp : 4u;
    if (bpp == 4) nv3089_engine_read(in_pitch, out_w, out_h);
    /* NV3089_ROWCOPY (default 1): an unscaled blit copies a row at a time.
     * The per-pixel loop pays a vm_read32 and a vm_write32 per pixel -- the
     * bounds and null-store checks, the store hooks, a reservation lookup and
     * two byte swaps that cancel -- and a title that copies 1280x720 surfaces
     * to main memory every frame (inFAMOUS 2 does, for its SPU lighting)
     * spent a quarter of the FIFO thread there. NV3089_ROWCOPY=0 keeps the
     * per-pixel copy, which is what the PPU store watches see. */
    static int rowcopy = -1;
    if (rowcopy < 0) { const char* e = getenv("NV3089_ROWCOPY"); rowcopy = e ? atoi(e) : 1; }
    if (rowcopy && s_nv3089.ds_dx == 0x100000u && s_nv3089.dt_dy == 0x100000u) {
        /* the source start in whole texels: IMAGE_IN_POINT is 12.4 */
        const u32 sx0 = (u32)(nv3089_origin(u0) >> 20), sy0 = (u32)(nv3089_origin(v0) >> 20);
        u32 xa = 0, xb = out_w;                       /* destination x range inside the clip */
        if (out_x < cx0) xa = cx0 - out_x;
        if ((u64)out_x + xb > cx1) xb = cx1 > out_x ? cx1 - out_x : 0;
        if (xa < xb) {
            const u32 n = (xb - xa) * bpp;
            for (u32 y = 0; y < out_h; y++) {
                const u32 dy = out_y + y;
                if (dy < cy0 || dy >= cy1) continue;
                const u64 sa = (u64)src + (u64)(sy0 + y) * in_pitch + (u64)(sx0 + xa) * bpp;
                const u64 da = (u64)dst + (u64)dy * dst_pitch + (u64)(out_x + xa) * bpp;
                if (sa + n > 0x100000000ull || da + n > 0x100000000ull) continue;
                gcm_row_copy((u32)da, (u32)sa, n);
            }
        }
    } else
    for (u32 y = 0; y < out_h; y++) {
        u32 dy = out_y + y;
        if (dy < cy0 || dy >= cy1) continue;
        u64 sv = nv3089_origin(v0) + (u64)y * s_nv3089.dt_dy;
        u32 sy = (u32)(sv >> 20);
        for (u32 x = 0; x < out_w; x++) {
            u32 dx = out_x + x;
            if (dx < cx0 || dx >= cx1) continue;
            u64 su = nv3089_origin(u0) + (u64)x * s_nv3089.ds_dx;
            u32 sx = (u32)(su >> 20);
            u32 s = src + sy * in_pitch + sx * bpp;
            u32 d = dst + dy * dst_pitch + dx * bpp;
            if (bpp == 4)      vm_write32(d, vm_read32(s));
            else if (bpp == 2) vm_write16(d, vm_read16(s));
            else               vm_write8(d, vm_read8(s));
        }
    }
    if (bpp == 4) {
        const u32 x0 = out_x > cx0 ? out_x : cx0, y0 = out_y > cy0 ? out_y : cy0;
        const u32 x1 = (out_x + out_w < cx1) ? out_x + out_w : cx1;
        const u32 y1 = (out_y + out_h < cy1) ? out_y + out_h : cy1;
        nv3089_engine_wrote(dst_pitch, x0, y0, x1, y1);
    }
    { static int _n = 0; static int cap = -1;
      if (cap < 0) { const char* e = getenv("NV3089_DBG"); cap = e ? atoi(e) : 0; }
      if (cap && _n < cap) { _n++;
        printf("[NV3089] %ux%u fmt=0x%X src=0x%08X(pitch %u) -> dst=0x%08X(pitch %u) at %u,%u\n",
               out_w, out_h, f, src, in_pitch, dst, dst_pitch, out_x, out_y); } }
}

static void gcm_2d_method(u32 subch, u32 method, u32 data)
{
    /* GCM2D_TRACE=1: histogram of (subchannel, method) actually seen. The
     * subchannel a title binds each 2D object to is libgcm-version-specific and
     * SET_OBJECT binds are not tracked, so state landing on an unexpected
     * subchannel is silently dropped -- which looks like a blit using stale
     * destination state rather than like missing state. */
    { static int tr = -1;
      if (tr < 0) { const char* e = getenv("GCM2D_TRACE"); tr = e ? atoi(e) : 0; }
      if (tr) {
          static u8 seen[8][1024]; static u64 n = 0;
          u32 mi = (method >> 2) & 1023;
          if (subch < 8 && !seen[subch][mi]) {
              seen[subch][mi] = 1;
              printf("[GCM2D-TRACE] subch=%u method=0x%04X (first, data=0x%08X)%c",
                     subch, method, data, 10);
          }
          if (++n == 400000ull) {
              printf("[GCM2D-TRACE] --- subchannels used: ");
              for (u32 sc = 0; sc < 8; sc++) {
                  u32 c = 0; for (u32 m = 0; m < 1024; m++) c += seen[sc][m];
                  if (c) printf("%u(%u methods) ", sc, c);
              }
              printf("---%c", 10);
          }
      } }
    /* Subchannel bindings are libgcm-version-specific (SET_OBJECT binds are
     * not tracked): demosaic's SDK emits dest-surface on sub 3 and image-from-
     * CPU on sub 5 (cellGcmSetInlineTransfer: 0x4630C / 0xCA304 / 0xA400
     * headers); other versions use the classic 2 / 4. Accept both. */
    if (subch == 2 || subch == 3) {         /* NV3062 context surface 2D */
        switch (method) {
        case 0x0184: case 0x0188: s_gcm2d.dst_dma = data; return;
        case 0x0300: s_gcm2d.color_fmt  = data; return;
        case 0x0304: s_gcm2d.pitch      = data; return;
        case 0x030C: s_gcm2d.dst_offset = data; return;
        }
        return;
    }
    if (subch == 4 || subch == 5) {         /* NV308A image-from-CPU, or NV309E */
        /* NV309E swizzled-surface state. SET_FORMAT (0x0300) does not exist on
         * NV308A, so seeing it identifies the object bound here. */
        if (method == 0x0300) { s_nv309e.fmt = data; s_nv309e.active = 1;
                                s_nv309e.subch = (int)subch;
            { static int _n = 0; if (PS3_LOG_FIRST(_n, 4))
                printf("[NV309E] format=0x%08X (log2 %ux%u fmt=0x%X)%c", data,
                       1u << ((data >> 16) & 0xFF), 1u << ((data >> 24) & 0xFF),
                       data & 0xFFFF, 10); }
            return; }
        if (method == 0x0304 && s_nv309e.active && s_nv309e.subch == (int)subch) {
            s_nv309e.offset = data; return; }
        switch (method) {
        case 0x0304: s_gcm2d.point    = data; return;
        case 0x0308: s_gcm2d.size_out = data; return;
        case 0x030C: return;                /* SIZE_IN */
        }
        if (method >= 0x0400 && method <= 0x07FC) {
            /* COLOR data word: write into the destination surface. Inline
             * transfers use format Y32 (4 bytes/px, one row per point.y).
             * DMA 0xFEED0000 = local memory, 0xFEED0001 = main memory. */
            u32 idx = (method - 0x0400) >> 2;
            u32 px  = (s_gcm2d.point & 0xFFFF) + idx;
            u32 py  = s_gcm2d.point >> 16;
            u32 dst_pitch = s_gcm2d.pitch >> 16;
            int local = (s_gcm2d.dst_dma != 0xFEED0001u);
            u32 base = cellGcmResolveLocated(local, s_gcm2d.dst_offset);
            { static int _it = 0;
              if (PS3_LOG_FIRST(_it, 6))
                  printf("[GCM2D] inline write dst=0x%08X (off=0x%X dma=0x%X pt=%u,%u pitch=%u) = 0x%08X\n",
                         base + py * dst_pitch + px * 4, s_gcm2d.dst_offset,
                         s_gcm2d.dst_dma, px, py, dst_pitch, data); }
            vm_write32(base + py * dst_pitch + px * 4, data);
            return;
        }
        return;
    }
    /* NV3089 "scaled image from memory" -- the blit PSGL uses to move a texture
     * it has assembled elsewhere into the VRAM the sampler reads. Without it a
     * title's textures stay whatever the destination was before (zero), so
     * geometry renders flat no matter how correct the sampler is.
     *
     * Registers: 0x0184 source DMA, 0x0198 destination surface (the NV3062
     * state above), 0x0300 colour format, 0x0304 operation, 0x0308/0x030C clip
     * point/size, 0x0310/0x0314 out point/size, 0x0318/0x031C ds/dx dt/dy in
     * 20.12 fixed point, 0x0400 in size, 0x0404 (origin<<16)|pitch, 0x0408 in
     * offset, 0x040C in u/v start -- which is also the trigger. */
    if (subch == 6 || subch == 7) {
        switch (method) {
        case 0x0184: s_nv3089.src_dma   = data; return;
        case 0x0198: s_nv3089.dst_surf  = data; return;
        case 0x0300: s_nv3089.fmt       = data; return;
        case 0x0304: s_nv3089.op        = data; return;
        case 0x0308: s_nv3089.clip_pt   = data; return;
        case 0x030C: s_nv3089.clip_sz   = data; return;
        case 0x0310: s_nv3089.out_pt    = data; return;
        case 0x0314: s_nv3089.out_sz    = data; return;
        case 0x0318: s_nv3089.ds_dx     = data; return;
        case 0x031C: s_nv3089.dt_dy     = data; return;
        case 0x0400: s_nv3089.in_sz     = data; return;
        case 0x0404: s_nv3089.in_fmt    = data; return;
        case 0x0408: s_nv3089.in_off    = data; return;
        case 0x040C: s_nv3089.in_uv     = data; nv3089_blit(); return;
        }
        return;
    }
    /* NV0039 / NV309E: not implemented yet -- log first sightings. */
    /* GCM2D_DBG=<N> raises the cap and adds the data word: the fixed 8 showed
     * only that SOMETHING was unhandled, not enough to implement it. */
    static int warned = 0, wcap = -1;
    if (wcap < 0) { const char* e = getenv("GCM2D_DBG"); wcap = e ? atoi(e) : 8; }
    if (warned < wcap) { warned++;
        printf("[GCM2D-UNH] subch %u method 0x%04X data=0x%08X\n", subch, method, data); }
    if (0)
        printf("[cellGcmSys] FIFO subch %u method 0x%04X (unhandled 2D engine)\n",
               subch, method);
}

/* Present gate for the ticker: a flip is ready once the drain has consumed
 * everything up to put. The guest blocks in its own WaitFlip right after
 * flipping, so the FIFO holds EXACTLY the completed frame -- no guest-side
 * blocking needed (the old spin serialized two vsync-class waits per frame
 * and halved the frame rate). Call AFTER draining. */
int cellGcm_take_flip_pending_synced(void)
{
    if(!gcm_flip_receipt_is_pending(&s_flip_receipts))return 0;
    u32 put = vm_read32(GCM_CONTROL_GUEST_ADDR + 0);
    u32 get = vm_read32(GCM_CONTROL_GUEST_ADDR + 4);
    if (get != put) return 0;   /* frame not fully drained yet */
    return gcm_flip_receipt_take(&s_flip_receipts,NULL);
}

/* ---- fence (SET_REFERENCE) observability ---------------------------------
 * cellGcmFinish waits for ctrl->ref with EQUALITY. On hardware every fence
 * value persists in the register for the RSX-time until the next fence
 * (~a frame), so an equality poll cannot miss it. Our drain consumes a whole
 * backlog in microseconds; publishing only the final value made intermediate
 * fences invisible -- LBP's boot deadlocked with a thread spinning on a fence
 * the counter had already passed (waiting 0x13 while ref climbed 0x51->0x1F4).
 * Queue every fence as it is drained and publish ONE per tick: the GPU work
 * is never throttled (draw/recycle proceed at full speed), only the ref
 * register advances at most one fence per tick, so every value is observable
 * for >= 16 ms, like hardware. (Throttling the DRAIN at fence boundaries
 * instead starved wrap recycles and wedged the backend -- don't.) */
#define GCM_REF_QLEN 4096
static u32 s_ref_q[GCM_REF_QLEN];
static volatile u32 s_ref_qhead = 0, s_ref_qtail = 0;   /* single producer+consumer: the ticker */

#include "gcm_fifo_observer.h"

/* A JUMP/CALL whose target has no IO mapping must not be taken. Taking one
 * teleports the walker into unmapped space, where it can never reach `put`
 * again: the FIFO silently stops being processed, no fences are published, and
 * a title spinning on ctrl->ref waits forever with no indication why. Tokyo
 * Jungle did exactly this -- get left the 1 MB ring for IO 0x00F00000, which it
 * never mapped, while put sat at 0x604. Stop at the bad word and say so. */
static void gcm_fifo_bad_branch(const char* kind, u32 target, u32 word)
{
    static int n = 0;
    if (PS3_LOG_FIRST(n, 8))
        fprintf(stderr, "[cellGcmSys] FIFO %s to unmapped IO 0x%08X (word 0x%08X) "
                "-- not taken, drain stops here\n", kind, target, word);
}

/* A bad branch nearly always means the walker mis-counted a method batch a few
 * dwords back and is now reading vertex data -- a float 1.0f is 0x3F800000,
 * which decodes as JUMP 0x1F800000. Dump the run-up: the command that consumed
 * the wrong count is in here. */
/* Last words the walker actually consumed, so a bad branch can show the decode
 * chain that led there rather than raw memory around it. */
#define GCM_TRACE_N 64
static u32 s_tr_off[GCM_TRACE_N], s_tr_w[GCM_TRACE_N];
static u32 s_cf_off[8], s_cf_w[8], s_cf_i;   /* last JUMP/CALL words, for GCM_CIRCLE_DUMP */
static u32 s_tr_i = 0;

/* A branch we cannot take leaves the walker pointing at whatever it
 * mis-decoded, and it never recovers -- get freezes for the rest of the
 * run and nothing renders. Resynchronise to `put` instead, the same trade
 * the unmapped-get path already makes: the commands between here and put
 * are lost, but the next frame is written from a clean boundary and the
 * FIFO lives. */
static void gcm_ref_push_at(u32 v, u32 getoff);
static SRWLOCK s_ref_pub_lock = SRWLOCK_INIT;
static atomic_int s_checked_ref_failed;
static u64 s_checked_ref_receipt;
static u64 s_ref_receipts[GCM_REF_QLEN];
/* Read several times per command packet. A FIFO drain pass takes one reading
 * at its start (s_checked_ref_pass); outside a pass the environment is read
 * as before, so a caller that changes it between passes still sees the change. */
static int s_checked_ref_pass = -1;
/* Set once checked REF has stood down for the rest of the run (see
 * gcm_checked_ref_stand_down); from then on every path runs as without it. */
static atomic_int s_checked_ref_off;
static int gcm_checked_ref_mode(void)
{
    if(atomic_load_explicit(&s_checked_ref_off,memory_order_relaxed))return 0;
    if(cellGcm_native_consumer_enabled())return s_native_checked_ref;
    if (s_checked_ref_pass >= 0) return s_checked_ref_pass;
    const char* e = getenv("PS3RECOMP_GCM_CHECKED_REF");
    return e && !strcmp(e, "1");
}
/* An unknown command word under checked REF. Failing the mode here froze
 * reclamation, which stopped every later drain pass: the title then waits on
 * REF and labels forever and the picture freezes for the rest of the run.
 * A word the decoder does not know is not proof the queued references are
 * wrong, so stand checked REF down instead -- the run keeps the plain
 * paced-REF behaviour from here on -- and let the caller skip the word as it
 * would without checked REF. Report once, with the words the walker consumed
 * just before it (from the decode trace) and the raw words just after it, so
 * the cause can be read from the next occurrence. */
static void gcm_checked_ref_stand_down(u32 io, u32 word)
{
    if (atomic_exchange(&s_checked_ref_off, 1)) return;
    fprintf(stderr, "[gcm checked REF] unknown word 0x%08X at io %08X: checked REF off for "
            "the rest of the run; the word is skipped as without it\n", word, io);
    fprintf(stderr, "[gcm checked REF] consumed before:");
    for (u32 k = 8; k >= 1; k--) {
        if (s_tr_i < k + 1) continue;           /* the current word is the newest entry */
        u32 at = (s_tr_i - 1 - k) % GCM_TRACE_N;
        fprintf(stderr, " %08X:%08X", s_tr_off[at], s_tr_w[at]);
    }
    fprintf(stderr, "\n[gcm checked REF] following:");
    for (u32 k = 1; k <= 8; k++) {
        u32 ea = gcm_io2ea(io + 4 * k);
        if (!ea) break;
        fprintf(stderr, " %08X:%08X", io + 4 * k, vm_read32(ea));
    }
    fprintf(stderr, "\n");
}
static void gcm_checked_ref_fail(const char* why, u32 io)
{
    if (!atomic_exchange(&s_checked_ref_failed, 1))
        fprintf(stderr, "[gcm checked REF] failed reason=%s io=%08X; reclamation frozen\n", why, io);
}
/* NV0039 is a distinct FIFO object. In the observed default PS3 binding,
 * recognize its complete DMA-pair + eight-register copy packet rather than
 * stealing individual slot-1 methods (0x30c/0x310 are valid NV4097 state).
 * Explicit SET_OBJECT removes this inference; handles are not class IDs. */
static struct { u32 in_dma, out_dma, next_io; int active, rebound; } s_nv0039;
#define NV0039_COPY_MAX (64u * 1024u * 1024u)

static void nv0039_fail(const char* why)
{
    static unsigned warned;
    if (warned++ < 16)
        fprintf(stderr,"[NV0039] skipped reason=%s io=%08X; destination unchanged\n",why,s_fifo_getoff);
    if (gcm_checked_ref_mode()) gcm_checked_ref_fail(why,s_fifo_getoff);
}

/* Return one actually mapped contiguous piece, never table-first local/main
 * guessing. A main-memory row may cross non-contiguous physical IO pages. */
static int nv0039_piece(u32 dma, int64_t offset, u32 left, u32* ea, u32* n)
{
    if (!VM_READY || offset < 0 || (u64)offset + left > 0x100000000ull) return 0;
    if (dma == 0xFEED0000u) {
        if ((u64)offset + left > s_config.localSize ||
            (u64)s_config.localAddress + offset + left > 0x100000000ull) return 0;
        *ea = s_config.localAddress + (u32)offset; *n = left;
    } else if (dma == 0xFEED0001u) {
        const u32 off = (u32)offset, page = off >> 20;
        const u16 mapped = s_ea_address_table[page];
        if (mapped >= GCM_OFFSET_TABLE_PAGES) return 0;
        *ea = ((u32)mapped << 20) | (off & 0xFFFFFu);
        *n = 0x100000u - (off & 0xFFFFFu);
        if (*n > left) *n = left;
        if ((u64)*ea + *n > 0x100000000ull ||
            (ppu_vm_size && (u64)*ea + *n > ppu_vm_size)) return 0;
    } else return 0;
    return *ea >= 0x10000u;
}

static int nv0039_rows_valid(u32 dma,u32 offset,s32 pitch,u32 length,u32 rows)
{
    for(u32 row=0;row<rows;row++) {
        int64_t off=(int64_t)offset+(int64_t)pitch*row;
        u32 left=length;
        while(left) {
            u32 ea,n;
            if(!nv0039_piece(dma,off,left,&ea,&n)) return 0;
            off+=n;left-=n;
        }
    }
    return 1;
}

static void nv0039_copy(const u32 v[8])
{
    static u64 sequence;
    const u64 order=++sequence;
    const u32 length=v[4], rows=v[5];
    const s32 in_pitch=(s32)v[2], out_pitch=(s32)v[3];
    if(v[6]!=0x101u || v[7]!=0) { nv0039_fail("nv0039-unsupported-format-notify");return; }
    if(!length || !rows) return;
    const u64 total=(u64)length*rows;
    if(total>NV0039_COPY_MAX) { nv0039_fail("nv0039-copy-budget");return; }
    if(!nv0039_rows_valid(s_nv0039.in_dma,v[0],in_pitch,length,rows) ||
       !nv0039_rows_valid(s_nv0039.out_dma,v[1],out_pitch,length,rows)) {
        nv0039_fail("nv0039-unmapped-range");return;
    }
    u8* snapshot=(u8*)malloc((size_t)total);
    if(!snapshot) { nv0039_fail("nv0039-allocation");return; }
    /* Order prior draws before the guest resource mutation. This does not
     * materialize GPU-only render targets in guest memory. */
    if(gcm_reports_live()&&!gcm_reports_dependency()){free(snapshot);return;}
    /* Early FIFO sync: recorded draws already own copies of their inputs, so
     * only unapplied reports must precede the copy. */
    if(s_early_fifo_sync){if(!gcm_reports_dependency()){free(snapshot);return;}}
    else if(rsx_draw_engine_enabled()){s_engine_barrier_reason=GCM_BARRIER_NV0039;rsx_draw_engine_flush();s_engine_barrier_reason=0;}
    if(rsx_live_draw_enabled()) rsx_live_draw_flush();
    for(u32 row=0;row<rows;row++) {
        int64_t off=(int64_t)v[0]+(int64_t)in_pitch*row;
        u32 left=length, at=0;
        while(left) {
            u32 ea,n;nv0039_piece(s_nv0039.in_dma,off,left,&ea,&n);
            vm_memcpy_from(snapshot+(size_t)row*length+at,ea,n);
            off+=n;left-=n;at+=n;
        }
    }
    /* Snapshot all rows first: row-by-row memmove alone loses source rows
     * when a pitched destination overlaps a later source row. */
    for(u32 row=0;row<rows;row++) {
        int64_t off=(int64_t)v[1]+(int64_t)out_pitch*row;
        u32 left=length, at=0;
        while(left) {
            u32 ea,n;nv0039_piece(s_nv0039.out_dma,off,left,&ea,&n);
            vm_memcpy_to(ea,snapshot+(size_t)row*length+at,n);
            rsx_draw_engine_mark_guest_dirty(ea,n);
            off+=n;left-=n;at+=n;
        }
    }
    static int trace_limit=-1;static unsigned traced;
    if(trace_limit<0) {
        const char* e=getenv("PS3RECOMP_NV0039_TRACE_LIMIT");
        long n=e?strtol(e,NULL,10):0;trace_limit=n>256?256:n>0?(int)n:0;
    }
    if(traced<(unsigned)trace_limit) {
        u64 hash=1469598103934665603ull;
        for(size_t i=0;i<(size_t)total;i++) hash=(hash^snapshot[i])*1099511628211ull;
        printf("[NV0039] copied sequence=%llu io=%08X src=%08X/%08X pitch=%d dst=%08X/%08X pitch=%d length=%u rows=%u hash=%016llX\n",
               (unsigned long long)order,s_fifo_getoff,s_nv0039.in_dma,v[0],in_pitch,s_nv0039.out_dma,v[1],out_pitch,
               length,rows,(unsigned long long)hash);traced++;
    }
    free(snapshot);
}

/* 1 means consumed; 2 means producer has not published the complete packet.
 * Keep get at the initial DMA header while waiting, including split drains. */
static int nv0039_packet(u32 w,u32 put)
{
    const u32 count=(w>>18)&0x7FFu, method=w&0x1FFCu, subch=(w>>13)&7u;
    if(subch==1 && method==0 && count==1) { s_nv0039.rebound=1;s_nv0039.active=0;return 0; }
    if(s_nv0039.rebound) return 0;
    if(s_nv0039.active && s_fifo_getoff!=s_nv0039.next_io) s_nv0039.active=0;
    const int pair=subch==1 && method==0x184u && count==2 && !(w&0x40000000u);
    const int continuation=s_nv0039.active && subch==1 && method==0x30Cu && count==8 && !(w&0x40000000u);
    const int reset=s_nv0039.active && subch==1 && method==0x310u && count==1 && !(w&0x40000000u);
    if(!pair && !continuation && !reset) { s_nv0039.active=0;return 0; }
    u32 start=s_fifo_getoff, copy=start;
    if(pair) {
        /* Only this exact original producer form establishes copy identity. */
        if(start<put && (u64)start+16>put) return 2;
        u32 a=gcm_io2ea(start+4), b=gcm_io2ea(start+8), h=gcm_io2ea(start+12);
        if(!a||!b||!h) return 0;
        u32 in=vm_read32(a),out=vm_read32(b),next=vm_read32(h);
        if(next!=0x0020230Cu) return 0;
        s_nv0039.in_dma=in;s_nv0039.out_dma=out;copy=start+12;
    }
    const u32 words=reset?1u:8u;
    const u64 end=(u64)copy+4+words*4;
    if(end>0xFFFFFFFFull) { nv0039_fail("nv0039-packet-range");return 2; }
    if(start<put && end>put) return 2;
    u32 v[8]={0};
    for(u32 i=0;i<words;i++) {
        u32 ea=gcm_io2ea(copy+4+i*4);
        if(!ea) { nv0039_fail("nv0039-unmapped-packet");return 2; }
        v[i]=vm_read32(ea);
    }
    if(reset) {
        s_nv0039.active=0;
        if(v[0]) return 0; /* Ordinary blend writes remain ordinary writes. */
    } else { nv0039_copy(v);s_nv0039.active=1; }
    s_fifo_getoff=(u32)end;
    s_nv0039.next_io=s_fifo_getoff;
    return 1;
}

int cellGcm_checked_reference_ready(void)
{
    return gcm_checked_ref_mode() && !atomic_load(&s_checked_ref_failed) &&
        gcm_checked_backend_ready();
}

int cellGcm_set_checked_completion(void* user,int (*ready)(void*),int (*flush)(void*))
{
    if((ready==NULL)!=(flush==NULL) || s_ref_qhead!=s_ref_qtail || s_reports.count) return 0;
    s_checked_completion_user=user;
    s_checked_completion_ready=ready;
    s_checked_completion_flush=flush;
    return 1;
}

/* ---- SPU-built pushbuffers ------------------------------------------------
 * Some titles do not build the RSX command stream on the PPU at all. The
 * Orange Box is one: its libgcm context points at a 64 KB buffer in the
 * binary's own .bss that is never mapped into IO space, because that buffer is
 * where the PPU records draw commands for an SPU to consume. CB.SPU reads it
 * and DMAs the real pushbuffer into mapped main memory, then `put` is set past
 * the end of what it wrote.
 *
 * So libgcm is never told where the stream is, and the walker -- which starts
 * at IO 0 and has no JUMP to follow, because the SPU side did the binding --
 * scans tens of megabytes of unrelated memory, NOPs through the zeros (a zero
 * word is a valid NOP) and dies on the first vertex float it meets.
 *
 * The DMA is the only evidence there is, so record it. Each PUT that lands in
 * a mapped IO range is a candidate pushbuffer; the one that ends just short of
 * `put` is the block the RSX is actually being pointed at. */
#define GCM_SPU_BLK_N 16
static struct { u32 io_start, io_end; } s_spu_blk[GCM_SPU_BLK_N];
static int s_spu_blk_w = 0;

/* EA -> IO through the mapping list (range lookup; the by-ea helper is exact). */
static u32 gcm_ea2io_range(u32 ea, u32* room)
{
    /* Called for every SPU PUT. The table has CELL_GCM_MAX_IO_MAPPINGS slots
     * and a title uses a handful, all below the high-water mark; the first
     * match in slot order is the one a full scan returns. */
    const int n = __atomic_load_n(&s_io_mapping_hw, __ATOMIC_RELAXED);
    for (int i = 0; i < n; i++) {
        IoMapping* m = &s_io_mappings[i];
        if (!m->active || !m->size) continue;
        if (ea >= m->ea && ea < m->ea + m->size) {
            if (room) *room = m->ea + m->size - ea;
            return m->io + (ea - m->ea);
        }
    }
    return 0xFFFFFFFFu;
}

void gcm_forget_spu_blocks(void)
{
    memset(s_spu_blk, 0, sizeof s_spu_blk);
    s_spu_blk_w = 0;
}

/* PS3RECOMP_GCM_PARK_KICK=1 (default off; read once): wake the walker when an
 * SPU transfer lands on the self-JUMP it parked on. A title whose SPU jobs
 * fill reserved holes in the command stream leaves a jump-to-self where the
 * walker must wait; the fill is an SPU DMA, which kicks nothing, so a walker
 * that reached the hole first slept until the next PPU put or its idle
 * timeout. s_park_wait_ea is the parked word's guest address (0: not parked):
 * set by the walker when a pass ends on a park, taken by the transfer that
 * covers it, cleared when the next pass starts. */
void cellGcm_fifo_kick_notify(void);
static int s_park_kick = -1;
static _Atomic u32 s_park_wait_ea;
static _Atomic unsigned long long s_park_kicks, s_park_self_kicks;
static int gcm_park_kick_on(void)
{
    if (s_park_kick < 0) { const char* e = getenv("PS3RECOMP_GCM_PARK_KICK"); s_park_kick = e && !strcmp(e, "1"); }
    return s_park_kick;
}
static void gcm_park_kick_put(u32 ea, u32 size)
{
    /* Pairs with the walker's store-then-reread in gcm_park_kick_arm: either
     * this load sees the park, or the walker's reread sees this write. */
    atomic_thread_fence(memory_order_seq_cst);
    u32 pe = atomic_load_explicit(&s_park_wait_ea, memory_order_relaxed);
    if (!pe || pe - ea >= size) return;
    if (!atomic_compare_exchange_strong(&s_park_wait_ea, &pe, 0u)) return;
    atomic_fetch_add(&s_park_kicks, 1ull);
    cellGcm_fifo_kick_notify();
}
static void gcm_park_kick_arm(u32 ea, u32 word)
{
    if (!gcm_park_kick_on() || !ea) return;
    static unsigned long long parks, last_ms;
    parks++;
    if (s_frame_log) {   /* PS3RECOMP_RSX_INFLIGHT_LOG=1 */
        extern unsigned long long ps3_ms_now(void);
        const unsigned long long now = ps3_ms_now();
        if (now - last_ms >= 2000u) {
            last_ms = now;
            fprintf(stderr, "[park kick] parks=%llu kicked_by_fill=%llu kicked_on_reread=%llu\n",
                    parks, (unsigned long long)atomic_load(&s_park_kicks),
                    (unsigned long long)atomic_load(&s_park_self_kicks));
        }
    }
    atomic_store(&s_park_wait_ea, ea);
    /* A fill that landed after the walker read the park and before the store
     * above found nothing to wake: look at the word again. */
    if (vm_read32(ea) != word && atomic_exchange(&s_park_wait_ea, 0u)) {
        atomic_fetch_add(&s_park_self_kicks, 1ull);
        cellGcm_fifo_kick_notify();
    }
}

/* PS3RECOMP_GCM_SPU_PUT_KICK=1 (default off; read once): an SPU transfer
 * that writes the control register's put word wakes the FIFO walker, as a PPU
 * store to it already does. Titles whose SPU jobs advance put by DMA otherwise
 * leave the walker asleep until its idle-wait timeout with new commands
 * already in the buffer; the RSX itself sees put whoever writes it. The hook
 * runs after the transfer has landed, so the woken walker reads the new put. */
static int s_spu_put_kick = -1;
static _Atomic unsigned long long s_spu_put_kicks;
static int gcm_spu_put_kick_on(void)
{
    if (s_spu_put_kick < 0) {
        const char* e = getenv("PS3RECOMP_GCM_SPU_PUT_KICK");
        s_spu_put_kick = e && !strcmp(e, "1");
        if (s_spu_put_kick) fprintf(stderr, "[gcm] an SPU DMA over the put word wakes the FIFO walker\n");
    }
    return s_spu_put_kick;
}

static void gcm_kick_stats_spu_put(u32 ea, u32 size);
void gcm_note_spu_put(u32 ea, u32 size)
{
    gcm_kick_stats_spu_put(ea, size);   /* PS3RECOMP_RSX_KICK_STATS: before the kick it may make */
    if (size && GCM_CONTROL_GUEST_ADDR - ea < size && gcm_spu_put_kick_on()) {
        atomic_fetch_add_explicit(&s_spu_put_kicks, 1ull, memory_order_relaxed);
        cellGcm_fifo_kick_notify();
    }
    if (s_park_kick > 0 && size) gcm_park_kick_put(ea, size);
    if (s_sema_kick > 0 && size) gcm_sema_kick_put(ea, size);   /* GCM_SEMA_KICK */
    if (!size || size > 0x40000u) return;
    u32 room = 0;
    u32 io = gcm_ea2io_range(ea, &room);
    if (io == 0xFFFFFFFFu || size > room) return;   /* not in RSX-visible memory */

    /* Coalesce with the previous block when an SPU emits one buffer in several
     * transfers -- otherwise only the last fragment is remembered and the
     * walker still starts in the middle of the stream. */
    int prev = (s_spu_blk_w + GCM_SPU_BLK_N - 1) % GCM_SPU_BLK_N;
    if (s_spu_blk[prev].io_end == io) { s_spu_blk[prev].io_end = io + size; return; }

    s_spu_blk[s_spu_blk_w].io_start = io;
    s_spu_blk[s_spu_blk_w].io_end   = io + size;
    s_spu_blk_w = (s_spu_blk_w + 1) % GCM_SPU_BLK_N;
}

/* The recorded block the RSX is being pointed at, or 0xFFFFFFFF.
 *
 * `put` sits at or just past the end of the block the title wants executed --
 * the gap is whatever libgcm appended after the SPU's data, a fence and its
 * argument in this title's case. Require the block to END within a small window
 * before `put` and to START before it, so an older double-buffered block (the
 * SPU alternates between two) is not chosen over the current one. */
static u32 gcm_spu_block_for_put(u32 put)
{
    u32 best = 0xFFFFFFFFu, best_end = 0;
    for (int i = 0; i < GCM_SPU_BLK_N; i++) {
        u32 s = s_spu_blk[i].io_start, e = s_spu_blk[i].io_end;
        if (!e || s >= put || e > put) continue;
        if (put - e > 0x40u) continue;              /* too far back to be current */
        if (e >= best_end) { best_end = e; best = s; }
    }
    return best;
}

/* A resync jumps `get` straight to `put`, which is what keeps the FIFO alive
 * when the walker cannot make progress -- but everything in between is
 * dropped, and if a SET_REFERENCE is in there the cellGcmFinish waiting on it
 * never wakes. Tokyo Jungle lost exactly one that way: two fences in the ring
 * (arg 0 at io 0x09A0, arg 1 at io 0x19E8), the walker parked before the
 * second, and the resync to put=0x19F0 stepped straight over it -- ref stayed
 * 0 while the title spun for ref==1 forever.
 *
 * Dropping DRAWS on a resync is survivable: a frame is lost. Dropping a FENCE
 * is not, it deadlocks the title. Sweep the skipped range first. */
static void gcm_fifo_resync_why(const char* why, u32* getoff, u32 put)
{
    gcm_native_watch_sweep(1, 0, 0, *getoff, put); /* a resync may skip any header */
    if (gcm_checked_ref_mode()) { gcm_checked_ref_fail(why, *getoff); return; }
    static int n = 0;
    if (PS3_LOG_FIRST(n, 8))
        fprintf(stderr, "[cellGcmSys] FIFO resync (%s) 0x%08X -> put 0x%08X\n",
                why, *getoff, put);
    /* If an SPU DMA'd a pushbuffer that ends just short of `put`, that is the
     * stream the RSX is being pointed at -- land at its START and walk it,
     * instead of landing on `put` and skipping it. Resyncing to `put` keeps the
     * FIFO alive but drops every command in between, and SET_BEGIN_END is one
     * of them: the draws still arrive, with no primitive type, and are dropped
     * by the backend as prim=0. */
    u32 land = gcm_spu_block_for_put(put);
    if (land == 0xFFFFFFFFu) land = put;
    else { static int b = 0; if (PS3_LOG_FIRST(b, 8))
        fprintf(stderr, "[cellGcmSys] resync landing on SPU pushbuffer "
                "0x%08X (put 0x%08X) instead of skipping to put\n", land, put); }

    /* Sweep only the range still being skipped; the walker will consume the
     * fences inside the block itself, and pushing them here too would publish
     * every one twice. */
    u32 from = (*getoff <= land) ? *getoff : s_last_ring_off;
    if (from < land) {
        unsigned rescued = 0;
        for (u32 io = from; io + 8 <= land; io += 4) {
            u32 ea = gcm_io2ea(io); if (!ea) continue;
            u32 w = vm_read32(ea);
            /* A flip marker skipped here will never be reached: count it, or
             * every flip after it waits for the drain forever. */
            if ((w & 0xFFFFFF00u) == GCM_FLIP_MARKER &&
                s_fifo_flips_reached != s_fifo_flips_queued) { s_fifo_flips_reached++; continue; }
            if ((w >> 29) != 0 || (w & 0x1FFCu) != 0x0050u) continue;
            u32 dea = gcm_io2ea(io + 4); if (!dea) continue;
            gcm_ref_push_at(vm_read32(dea), io);
            rescued++;
        }
        if (rescued) { static int m = 0; if (PS3_LOG_FIRST(m, 8))
            fprintf(stderr, "[cellGcmSys] resync rescued %u fence(s) from"
                    " 0x%08X..0x%08X\n", rescued, from, land); }
    }
    *getoff = land;
}

static void gcm_fifo_dump_around(u32 getoff)
{
    /* Only ever called on a recovery (bad branch, stuck get), and capped, so
     * it no longer hides behind GCM_RECDBG: the words the walker stopped on
     * are the one thing a run that wedged once in three can still tell us,
     * and GCM_RECDBG is far too loud to leave on for a 15-minute run. */
    static int d = 0;
    if (!PS3_LOG_FIRST(d, 3)) return;
    for (u32 t = 0; t < GCM_TRACE_N; t++) {
        u32 k = (s_tr_i + t) % GCM_TRACE_N;
        if (!s_tr_w[k]) continue;
        u32 w = s_tr_w[k];
        fprintf(stderr, "[FIFOSTEP] io=%08X w=%08X  type=%u method=0x%04X count=%u\n",
                s_tr_off[k], w, w >> 29, w & 0x1FFCu, (w >> 18) & 0x7FFu);
    }
    for (int k = -20; k <= 2; k++) {
        u32 io = getoff + (u32)(k * 4);
        u32 ea = gcm_io2ea(io);
        if (!ea) continue;
        fprintf(stderr, "[FIFODUMP] %+3d io=%08X w=%08X%s\n",
                k, io, vm_read32(ea), k ? "" : "   <-- bad word");
    }
}


static void gcm_ref_push_at(u32 v, u32 getoff)
{
    AcquireSRWLockExclusive(&s_ref_pub_lock);
    if (gcm_checked_ref_mode() && atomic_load(&s_checked_ref_failed)) {
        ReleaseSRWLockExclusive(&s_ref_pub_lock); return;
    }
    u32 t = s_ref_qtail;
    if (t - s_ref_qhead >= GCM_REF_QLEN) {
        if (gcm_checked_ref_mode()) {
            gcm_checked_ref_fail("reference-queue-overflow", getoff);
            ReleaseSRWLockExclusive(&s_ref_pub_lock); return;
        }
        s_ref_qhead++;
        static int _o = 0;
        if (PS3_LOG_FIRST(_o, 4)) fprintf(stderr, "[cellGcmSys] fence queue overflow -- oldest dropped\n");
    }
    s_ref_q[t % GCM_REF_QLEN] = v;
    s_ref_receipts[t % GCM_REF_QLEN] = gcm_checked_ref_mode() ? ++s_checked_ref_receipt : 0;
    s_ref_qtail = t + 1;
    if (gcm_checked_ref_mode() && getenv("PS3RECOMP_GCM_CHECKED_REF_LOG"))
        fprintf(stderr,"[gcm checked REF] completed receipt=%llu io=%08X ref=%08X\n",
            (unsigned long long)s_checked_ref_receipt,getoff,v);
    ReleaseSRWLockExclusive(&s_ref_pub_lock);
}

/* Global fence-publication counter: lets the lwmutex convoy trace correlate a
 * long lock hold with the number of paced fence publications inside it (the
 * 200us pacing x hundreds of one-ahead fences = the ~156ms holds). */
volatile long long g_gcm_ref_pub_count = 0;

/* Optional diagnostic reader. Keep this separate from the VM read hook: a
 * query must never publish the very REF progress it is trying to observe. */
int ps3_gcm_read_snapshot(ps3_gcm_read_snapshot_data* out, uint32_t out_size)
{
    const int saved_errno = errno;
    int result = PS3_GCM_READ_SNAPSHOT_INVALID;
    if (!out) goto done;
    memset(out, 0, out_size < sizeof(*out) ? out_size : sizeof(*out));
    if (out_size < sizeof(*out)) goto done;
    out->version = PS3_GCM_READ_SNAPSHOT_VERSION;
    out->struct_size = sizeof(*out);
    out->current_racy = 1;
    if (!TryAcquireSRWLockExclusive(&s_gcm_fifo_lock)) {
        result = PS3_GCM_READ_SNAPSHOT_FIFO_BUSY;
        goto done;
    }
    if (!TryAcquireSRWLockExclusive(&s_ref_pub_lock)) {
        result = PS3_GCM_READ_SNAPSHOT_REF_BUSY;
        ReleaseSRWLockExclusive(&s_gcm_fifo_lock);
        goto done;
    }
    /* Widen BEFORE addition: the public control macro is a 32-bit expression.
     * Initialization sets its flag only after writing these three words. */
    const uint64_t control = (uint64_t)VM_HLE_INJECT_BASE + 0x2000u;
    const uint64_t limit = ppu_vm_size ? ppu_vm_size : UINT64_C(0x100000000);
    const uint32_t head = s_ref_qhead, tail = s_ref_qtail;
    const uint32_t pending_count = tail - head;
    result = PS3_GCM_READ_SNAPSHOT_UNAVAILABLE;
    if (s_gcm_initialized && vm_base && control + 12u <= limit &&
        pending_count <= GCM_REF_QLEN) {
        ps3_gcm_read_snapshot_data value = {0};
        value.version = PS3_GCM_READ_SNAPSHOT_VERSION;
        value.struct_size = sizeof(value);
        value.current_racy = 1;
        value.validity = PS3_GCM_READ_SNAPSHOT_VALID_CONTROL |
            PS3_GCM_READ_SNAPSHOT_VALID_FIFO | PS3_GCM_READ_SNAPSHOT_VALID_REF |
            PS3_GCM_READ_SNAPSHOT_VALID_TRACE;
        value.control_ea = (uint32_t)control;
        /* Raw host loads intentionally bypass vm_read32 and its REF hook. */
        uint32_t words[3];
        memcpy(words, vm_base + control, sizeof(words));
        value.control_put = ps3_bswap32(words[0]);
        value.control_get = ps3_bswap32(words[1]);
        value.control_ref = ps3_bswap32(words[2]);
        value.internal_get = s_fifo_getoff;
        value.calloff = s_fifo_calloff;
        value.context_ea = s_gcm_context_ea;
        value.checked_failed = (uint32_t)atomic_load_explicit(&s_checked_ref_failed, memory_order_relaxed);
        value.deferred_reports = s_reports.count;
        value.ref_qhead = head;
        value.ref_qtail = tail;
        value.ref_pending = pending_count;
        if (pending_count) {
            value.ref_next = s_ref_q[head % GCM_REF_QLEN];
            value.ref_last = s_ref_q[(tail - 1u) % GCM_REF_QLEN];
            value.validity |= PS3_GCM_READ_SNAPSHOT_VALID_REF_NEXT | PS3_GCM_READ_SNAPSHOT_VALID_REF_LAST;
        }
        value.ref_pub_count = (uint64_t)g_gcm_ref_pub_count;
        value.checked_receipt = s_checked_ref_receipt;
        value.trace_count = s_tr_i < PS3_GCM_READ_SNAPSHOT_TRACE_CAPACITY ?
            s_tr_i : PS3_GCM_READ_SNAPSHOT_TRACE_CAPACITY;
        for (uint32_t i = 0; i < value.trace_count; ++i) {
            const uint32_t slot = (s_tr_i - value.trace_count + i) % GCM_TRACE_N;
            value.trace[i].io = s_tr_off[slot];
            value.trace[i].header = s_tr_w[slot];
        }
        *out = value;
        result = PS3_GCM_READ_SNAPSHOT_OK;
    }
    ReleaseSRWLockExclusive(&s_ref_pub_lock);
    ReleaseSRWLockExclusive(&s_gcm_fifo_lock);
done:
    errno = saved_errno;
    return result;
}

/* Absolute microseconds from the QPC hardware counter -- the SAME origin in every
 * translation unit, so two probes in different files can be compared directly.
 * That is the whole point: every wrong conclusion about this stall came from
 * comparing orderings instead of times. */
unsigned long long ps3_qpc_us(void)
{
    static LARGE_INTEGER f; if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER n; QueryPerformanceCounter(&n);
    return (unsigned long long)(n.QuadPart / (f.QuadPart / 1000000));
}

static void gcm_ref_publish_one(void)
{
    if (gcm_checked_ref_mode() && atomic_load(&s_checked_ref_failed)) return;
    u32 h = s_ref_qhead;
    if (h == s_ref_qtail) return;
    vm_write32(GCM_CONTROL_GUEST_ADDR + 8, s_ref_q[h % GCM_REF_QLEN]);
    /* stderr, deliberately: [DRAIN] uses printf and stdout is block-buffered
     * when redirected, so its interleaving with an stderr probe is not a
     * timeline. Same stream = same ordering. */
    { static int _rd = -1; if (_rd < 0) _rd = getenv("GCM_REFPUB") ? 1 : 0;
      if (_rd) { static unsigned long _n = 0; if (++_n <= 24)
        fprintf(stderr, "[refpub] t=%lluus #%lu wrote 0x%08X -> readback 0x%08X\n", ps3_qpc_us(), _n,
                s_ref_q[h % GCM_REF_QLEN], vm_read32(GCM_CONTROL_GUEST_ADDR + 8)); } }
    s_ref_qhead = h + 1;
    g_gcm_ref_pub_count++;
    if (gcm_checked_ref_mode() && getenv("PS3RECOMP_GCM_CHECKED_REF_LOG"))
        fprintf(stderr,"[gcm checked REF] published receipt=%llu ref=%08X\n",
            (unsigned long long)s_ref_receipts[h % GCM_REF_QLEN],s_ref_q[h % GCM_REF_QLEN]);
}

/* Read-driven fence publication. cellGcmFinish / FIFO-space waits spin-read the
 * ref register (GCM_CONTROL+8). The 60 Hz present-thread ticker publishes only
 * one queued fence per frame, so when present overruns during heavy boot load
 * the tick rate -- and thus fence publication -- collapses and an equality-
 * waiter stalls seconds per fence (the [finspin] boot crawl; the game is not
 * deadlocked, just starved). Let the spinning reader drive publication too:
 * this is called from vm_read32 on each ref read, advancing one queued fence,
 * globally paced to at most one per millisecond so every value stays visible
 * >= 1 ms to any equality-waiter (no skip-past). Decoupled from present, so a
 * wait makes progress even when the ticker is starved. Idempotent + additive:
 * it only ever publishes fences the ticker would eventually publish anyway. */
/* Serializes the FIFO walker between the 60 Hz present thread and the
 * poll-path below. TryAcquire on the poll path avoids re-entrancy (the walker
 * itself performs guest reads) and never blocks a spinning game thread. */

static void gcm_rsx_process_fifo_unlocked(void);

/* Kick event: a game thread whose fence wait finds the queue DRY signals the
 * present thread to run the FIFO walker NOW instead of on its next 16 ms
 * tick. A movie frame issues ~46 one-ahead cellGcmFinish waits; paying a
 * 16 ms tick per fence was ~0.75 s/frame (the 2 FPS intro). The walker (and
 * the D3D12 backend it feeds) stays on the present thread -- running it from
 * the polling game thread killed the process silently. */
/* Process-lifetime event: never closed while a producer or Metal callback may
 * signal it. Release publication permits callbacks to load without a lock. */
static _Atomic(HANDLE) s_gcm_kick_ev;
static SRWLOCK s_gcm_kick_init_lock = SRWLOCK_INIT;
void* cellGcm_fifo_kick_event(void)
{
    HANDLE ev=atomic_load_explicit(&s_gcm_kick_ev,memory_order_acquire);
    if(!ev){
        AcquireSRWLockExclusive(&s_gcm_kick_init_lock);
        ev=atomic_load_explicit(&s_gcm_kick_ev,memory_order_relaxed);
        if(!ev){ev=CreateEventA(NULL,FALSE,FALSE,NULL);atomic_store_explicit(&s_gcm_kick_ev,ev,memory_order_release);}
        ReleaseSRWLockExclusive(&s_gcm_kick_init_lock);
    }
    return (void*)ev;
}
void cellGcm_native_consumer_init(void)
{
    /* Explicit application startup seam on MSVC (no GNU constructor). Call
     * before guest/consumer threads; configuration is immutable thereafter. */
    gcm_deferred_initialize();
    AcquireSRWLockExclusive(&s_consumer_config_lock);
    if(!s_consumer_config_initialized){
        const char* flag=getenv("MAG_NATIVE_CONSUMER");
        int on=flag&&!strcmp(flag,"1");
        if(on){
            const char* checked=getenv("PS3RECOMP_GCM_CHECKED_REF");
            s_native_checked_ref=checked&&!strcmp(checked,"1");
            s_native_drain_debug=getenv("GCM_DRAINDBG")!=NULL;
            if(!cellGcm_fifo_kick_event())on=0;
        }
        if(on)g_gcm_consumer_put_wake_ea=GCM_CONTROL_GUEST_ADDR;
        atomic_store_explicit(&s_native_consumer,on,memory_order_release);
        s_consumer_config_initialized=1;
    }
    ReleaseSRWLockExclusive(&s_consumer_config_lock);
}
/* PS3RECOMP_RSX_KICK_STATS=1 (opt-in diagnostic, read once; printed every
 * 2 s): how the walker's idle waits end. A wait ends on a kick or on its
 * timeout; a timed-out wait during which `put` moved was owed a kick. Each
 * such wait is put down to who moved `put` meanwhile: an SPU DMA over the put
 * word (which kicks nothing), a kick that was made but did not end the wait,
 * or neither (another writer). Wait times are summed by kind. */
static int s_kick_stats = -1;
static _Atomic(unsigned long long) s_ks_notifies, s_ks_spu_put_writes;
static unsigned long long s_ks_waits, s_ks_kicked, s_ks_timeouts, s_ks_moved, s_ks_moved_spu,
                          s_ks_moved_lost_kick, s_ks_moved_other, s_ks_kicked_put_moved;
static uint64_t s_ks_kicked_us, s_ks_timeout_us, s_ks_last_us;
static int gcm_kick_stats_on(void)
{
    if (s_kick_stats < 0) { const char* e = getenv("PS3RECOMP_RSX_KICK_STATS"); s_kick_stats = e && !strcmp(e, "1"); }
    return s_kick_stats;
}
static void gcm_kick_stats_spu_put(u32 ea, u32 size)
{
    if (!size || !gcm_kick_stats_on()) return;
    if (GCM_CONTROL_GUEST_ADDR - ea < size)
        atomic_fetch_add_explicit(&s_ks_spu_put_writes, 1ull, memory_order_relaxed);
}
static uint64_t gcm_kick_stats_now_us(void)
{
    extern unsigned long long ps3_qpc_us(void);
    return ps3_qpc_us();
}
static void gcm_kick_stats_report(uint64_t now)
{
    if (s_ks_last_us && now - s_ks_last_us < 2000000ull) return;
    s_ks_last_us = now;
    fprintf(stderr, "[gcm kick stats] waits=%llu kicked=%llu kicked_put_moved=%llu timeouts=%llu "
            "timeout_put_moved=%llu (spu_dma=%llu kick_lost=%llu other=%llu) kicked_ms=%.1f timeout_ms=%.1f "
            "notifies=%llu spu_put_writes=%llu\n",
            s_ks_waits, s_ks_kicked, s_ks_kicked_put_moved, s_ks_timeouts, s_ks_moved, s_ks_moved_spu,
            s_ks_moved_lost_kick, s_ks_moved_other, s_ks_kicked_us / 1000.0, s_ks_timeout_us / 1000.0,
            atomic_load(&s_ks_notifies), atomic_load(&s_ks_spu_put_writes));
}

void cellGcm_fifo_kick_notify(void)
{
    if (gcm_kick_stats_on()) atomic_fetch_add_explicit(&s_ks_notifies, 1ull, memory_order_relaxed);
    if(!cellGcm_native_consumer_enabled())return;
    HANDLE ev=atomic_load_explicit(&s_gcm_kick_ev,memory_order_acquire);
    if(ev)SetEvent(ev);
}

/* The present thread's idle wait. It used to be a flat Sleep(4), which meant
 * the kick above was created, signalled -- and waited on by nobody, so a
 * starved guest still paid the full tick. Waiting here instead costs nothing
 * when no one kicks (the timeout is the old sleep) and drains immediately when
 * someone does. */
void cellGcm_fifo_kick_wait(unsigned ms)
{
    /* GCM_SEMA_KICK: held on an acquire whose label may be set by a writer
     * that kicks nothing (a PPU store), look again within about 1 ms. */
    if (s_sema_kick > 0 && ms > 1 && atomic_load_explicit(&s_sema_kick_ea, memory_order_relaxed)) ms = 1;
    static int on = -1;
    if (on < 0) { const char* e = getenv("GCM_FIFO_KICK"); on = (e && *e == '0') ? 0 : 1; }
    HANDLE ev = on ? (HANDLE)cellGcm_fifo_kick_event() : NULL;
    if (gcm_kick_stats_on()) {
        const u32 put0 = vm_base ? vm_read32(GCM_CONTROL_GUEST_ADDR + 0) : 0;
        const unsigned long long n0 = atomic_load(&s_ks_notifies), w0 = atomic_load(&s_ks_spu_put_writes);
        const uint64_t t0 = gcm_kick_stats_now_us();
        rsx_fifo_busy_idle_begin();
        const DWORD r = ev ? WaitForSingleObject(ev, ms) : (Sleep(ms), WAIT_TIMEOUT);
        rsx_fifo_busy_idle_end();
        const uint64_t t1 = gcm_kick_stats_now_us();
        const int moved = vm_base && vm_read32(GCM_CONTROL_GUEST_ADDR + 0) != put0;
        s_ks_waits++;
        if (r == WAIT_OBJECT_0) {
            s_ks_kicked++; s_ks_kicked_us += t1 - t0;
            s_ks_kicked_put_moved += (unsigned long long)moved;
        } else {
            s_ks_timeouts++; s_ks_timeout_us += t1 - t0;
            if (moved) {
                s_ks_moved++;
                if (atomic_load(&s_ks_spu_put_writes) != w0) s_ks_moved_spu++;
                else if (atomic_load(&s_ks_notifies) != n0) s_ks_moved_lost_kick++;
                else s_ks_moved_other++;
            }
        }
        gcm_kick_stats_report(t1);
        return;
    }
    rsx_fifo_busy_idle_begin();
    if (ev) WaitForSingleObject(ev, ms);
    else    Sleep(ms);
    rsx_fifo_busy_idle_end();
}


/* Serializes fence publication between the present ticker and every guest
 * thread poll-reading the ref register (REFPOLL default-on made this path
 * multi-threaded; the SPSC queue head raced and publication order broke --
 * boot froze with all threads parked on fences that were never published in
 * order). TryAcquire: a contended poll just reads the current ref. */
void cellGcm_ref_on_poll(void)
{
    /* Pace: leave each published value observable for >= ~200us of spins
     * (equality-waiters at any poll rate see every value; still ~5000/s so
     * loading's fence storms clear in seconds, not minutes). */
    static LARGE_INTEGER s_freq;
    static volatile LONGLONG s_last_pub;
    if (!TryAcquireSRWLockExclusive(&s_ref_pub_lock))
        return;
    if (!s_freq.QuadPart) QueryPerformanceFrequency(&s_freq);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    LONGLONG min_gap = s_freq.QuadPart / 5000;          /* ~200us */
    int dry = 0;
    if (now.QuadPart - s_last_pub >= min_gap) {
        gcm_ref_publish_one();
        s_last_pub = now.QuadPart;
        dry = (s_ref_qhead == s_ref_qtail);
    }
    ReleaseSRWLockExclusive(&s_ref_pub_lock);
    HANDLE ev=atomic_load_explicit(&s_gcm_kick_ev,memory_order_acquire);
    if (dry && ev)
        SetEvent(ev);       /* dry: ask the present thread to walk */
}

/* RSX_WALKER_PROF=<file>: an in-process sampling profile of the FIFO walker
 * thread, for hosts where an external sampler cannot attach. Once
 * RSX_WALKER_PROF_TRIGGER=<file> exists (immediately when unset), a sampler
 * thread signals the walker every millisecond for RSX_WALKER_PROF_SECONDS
 * (default 10); the handler records the interrupted pc and the frame-pointer
 * chain. The file gets one sample per line, innermost first: addresses in
 * the main image relative to it, for symbolizing offline; addresses in other
 * images as @symbol. The profiled thread is the first one to drain the FIFO.
 * Diagnostic only, off unless RSX_WALKER_PROF is set; macOS arm64. While it
 * samples, the walker takes a SIGPROF every millisecond (SA_RESTART). */
#if defined(__APPLE__) && defined(__aarch64__)
#include <signal.h>
#include <pthread.h>
#include <sys/ucontext.h>
#include <mach-o/dyld.h>
#include <dlfcn.h>
enum { WPROF_MAX = 120000, WPROF_DEPTH = 32 };
static uintptr_t (*s_wprof_buf)[WPROF_DEPTH];
static unsigned char* s_wprof_len;
static atomic_int s_wprof_n;
static pthread_t s_wprof_target;
static atomic_int s_wprof_state;     /* 0 unset, 1 armed, 2 done */
static uintptr_t s_wprof_lo, s_wprof_hi;
static void wprof_handler(int sig, siginfo_t* si, void* ctx)
{
    (void)sig; (void)si;
    const int i = atomic_load_explicit(&s_wprof_n, memory_order_relaxed);
    if (i >= WPROF_MAX || !s_wprof_buf) return;
    const ucontext_t* uc = (const ucontext_t*)ctx;
    uintptr_t* o = s_wprof_buf[i];
    unsigned d = 0;
    o[d++] = (uintptr_t)__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
    uintptr_t fp = (uintptr_t)__darwin_arm_thread_state64_get_fp(uc->uc_mcontext->__ss);
    while (d < WPROF_DEPTH && fp >= s_wprof_lo && fp + 16 <= s_wprof_hi && !(fp & 7u)) {
        const uintptr_t next = ((const uintptr_t*)fp)[0], ret = ((const uintptr_t*)fp)[1];
        if (!ret) break;
        o[d++] = ret;
        if (next <= fp) break;
        fp = next;
    }
    s_wprof_len[i] = (unsigned char)d;
    /* Release: the writer reads this sample's frames after it sees the count. */
    atomic_store_explicit(&s_wprof_n, i + 1, memory_order_release);
}
static void* wprof_thread(void* arg)
{
    (void)arg;
    const char* out = getenv("RSX_WALKER_PROF");
    const char* trig = getenv("RSX_WALKER_PROF_TRIGGER");
    const char* secs_e = getenv("RSX_WALKER_PROF_SECONDS");
    const int secs = secs_e && atoi(secs_e) > 0 ? atoi(secs_e) : 10;
    struct timespec poll = {0, 100000000}, tick = {0, 1000000};
    while (trig && *trig && access(trig, F_OK) != 0) nanosleep(&poll, NULL);
    void* top = pthread_get_stackaddr_np(s_wprof_target);
    const size_t size = pthread_get_stacksize_np(s_wprof_target);
    s_wprof_hi = (uintptr_t)top; s_wprof_lo = (uintptr_t)top - size;
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = wprof_handler; sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, NULL);
    fprintf(stderr, "[walker prof] sampling for %d s\n", secs);
    for (int k = 0; k < secs * 1000 && atomic_load(&s_wprof_n) < WPROF_MAX; k++) {
        pthread_kill(s_wprof_target, SIGPROF);
        nanosleep(&tick, NULL);
    }
    nanosleep(&poll, NULL);
    const int n = atomic_load_explicit(&s_wprof_n, memory_order_acquire);
    FILE* f = fopen(out, "w");
    if (f) {
        const intptr_t slide = _dyld_get_image_vmaddr_slide(0);
        fprintf(f, "# walker samples %d slide 0x%llx image %s\n", n, (unsigned long long)slide,
                _dyld_get_image_name(0));
        /* Addresses outside the main image (system frameworks) are named
         * here with dladdr, since only this process knows where they are. */
        const struct mach_header* mh = _dyld_get_image_header(0);
        Dl_info self_info; uintptr_t self_lo = 0;
        if (dladdr(mh, &self_info)) self_lo = (uintptr_t)self_info.dli_fbase;
        for (int i = 0; i < n; i++) {
            for (unsigned d = 0; d < s_wprof_len[i]; d++) {
                const uintptr_t pc = s_wprof_buf[i][d];
                Dl_info info;
                if (dladdr((const void*)pc, &info) && (uintptr_t)info.dli_fbase != self_lo && info.dli_sname)
                    fprintf(f, "%s@%s", d ? " " : "", info.dli_sname);
                else
                    fprintf(f, "%s%llx", d ? " " : "", (unsigned long long)(pc - (uintptr_t)slide));
            }
            fputc('\n', f);
        }
        fclose(f);
    }
    fprintf(stderr, "[walker prof] %d samples -> %s\n", n, out ? out : "(none)");
    atomic_store(&s_wprof_state, 2);
    return NULL;
}
static void wprof_note_walker(void)
{
    if (atomic_load_explicit(&s_wprof_state, memory_order_relaxed) != 0) return;
    /* One caller arms it; that thread is the one sampled. */
    int unset = 0;
    if (!atomic_compare_exchange_strong(&s_wprof_state, &unset, 1)) return;
    const char* out = getenv("RSX_WALKER_PROF");
    if (!out || !*out) { atomic_store(&s_wprof_state, 2); return; }
    s_wprof_buf = calloc(WPROF_MAX, sizeof *s_wprof_buf);
    s_wprof_len = calloc(WPROF_MAX, 1);
    if (!s_wprof_buf || !s_wprof_len) { atomic_store(&s_wprof_state, 2); return; }
    s_wprof_target = pthread_self();
    pthread_t t;
    if (pthread_create(&t, NULL, wprof_thread, NULL) != 0) {
        fprintf(stderr, "[walker prof] sampler thread not started\n");
        atomic_store(&s_wprof_state, 2);
        return;
    }
    pthread_detach(t);
}
#else
static void wprof_note_walker(void) {}
#endif

void cellGcm_rsx_process_fifo(void)
{
    wprof_note_walker();
    rsx_fifo_busy_enter(RSX_FIFO_BUSY_DRAIN);
    rsx_fifo_busy_pass_stopped(RSX_FIFO_BUSY_STOP_OTHER);   /* a pass that returns early */
    const uint64_t ft_t0 = PS3_FT_ON() ? ps3_ft_now() : 0;
    if(!s_deferred_reports){
        AcquireSRWLockExclusive(&s_gcm_fifo_lock);gcm_rsx_process_fifo_unlocked();ReleaseSRWLockExclusive(&s_gcm_fifo_lock);
    } else {
        cellGcm_rsx_consumer_begin();
        const int ph=gph_enabled();uint64_t p0=ph?gph_now():0,p1=0;const u32 g0=s_fifo_getoff;
        if(gcm_reports_progress(0,0)||s_reports_recover_pending){gcm_rsx_process_fifo_unlocked();if(ph)p1=gph_now();
            gcm_reports_progress(0,!(s_lazy_issue&&s_early_release&&!s_reports.gated));}
        if(ph){const uint64_t p2=gph_now();if(p1){s_gph.pass_ns+=p1-p0;s_gph.pass_n++;s_gph.issue_ns+=p2-p1;s_gph.issue_n++;}
               if(s_fifo_getoff>=g0)s_gph.words+=(s_fifo_getoff-g0)/4u;gph_report();}
        cellGcm_rsx_consumer_end();
    }
    if (ft_t0) {
        const uint64_t t1 = ps3_ft_now();
        if (t1 - ft_t0 >= ps3_ft_min_ns())
            ps3_ft_span(PS3_FT_DRAIN, 0, s_ft_sema_t0 ? 1u : 0u, 0, ft_t0, t1);
    }
    if (s_flip_pacing != 0) gcm_flip_adaptive_poll();
    rsx_fifo_busy_leave(RSX_FIFO_BUSY_DRAIN);
}

/* GCM_GET_EQ_PUT=1: see where get is published at the end of a pass. */
static int gcm_get_eq_put(void)
{
    static int eq = -1;
    if (eq < 0) { const char* e = getenv("GCM_GET_EQ_PUT"); eq = e ? atoi(e) : 0; }
    return eq;
}

static void gcm_rsx_process_fifo_pass(void);
static void gcm_rsx_process_fifo_unlocked(void)
{
    const char* e = getenv("PS3RECOMP_GCM_CHECKED_REF");
    s_checked_ref_pass = e && !strcmp(e, "1");
    /* Hold release writes until the walker has fetched past them; whatever
     * is still held when the pass ends, for any reason, lands here. */
    s_release_hold_active = s_deferred_reports && gcm_release_after_fetch();
    gcm_rsx_process_fifo_pass();
    s_release_hold_active = 0;
    gcm_release_hold_flush(PS3_FT_PASS_END);
    s_checked_ref_pass = -1;
}

/* Diagnostic switches the walker tests on every pass or semaphore: read once. */
static int gcm_env_flag(int* cached, const char* name)
{
    if (*cached < 0) *cached = getenv(name) != NULL;
    return *cached;
}

/* The diagnostics the walker would otherwise test on every command word
 * (gcm_fifo_diag_env.h lists the variables that arm them), resolved once into
 * one word. A pass reads it once; its per-word path then skips the observer,
 * the word statistics and their control-flow ring, the constant-stream
 * histogram and the dispatch clock behind a single test while nothing is
 * armed, and runs them exactly as before when anything is. The decode trace
 * ring (s_tr_*) is not among them: the recovery reports read it without any
 * variable set. */
#include "gcm_fifo_diag_env.h"
static int s_fifo_diag = -1;
#if defined(_MSC_VER)
static __declspec(noinline) int gcm_fifo_diag_resolve(void)
#else
static __attribute__((noinline, cold)) int gcm_fifo_diag_resolve(void)
#endif
{
    int armed = 0;
    for (const char* const* n = gcm_fifo_diag_env; *n; ++n)
        if (getenv(*n)) { armed = 1; break; }
    s_fifo_diag = armed;
    return armed;
}
static inline int gcm_fifo_diag_armed(void)
{
    return s_fifo_diag >= 0 ? s_fifo_diag : gcm_fifo_diag_resolve();
}

/* Settings the walker's per-word path reads, cached at first use. Kept here
 * rather than as statics inside the loop so the plain-method path below can
 * ask for them before the first word. */
static int s_walk_eng = -1, s_walk_live = -1, s_walk_s1_2d = -1;
static void gcm_walk_settings(void)
{
    if (s_walk_eng < 0) s_walk_eng = rsx_draw_engine_enabled();
    if (s_walk_live < 0) s_walk_live = rsx_live_draw_enabled();
    if (s_walk_s1_2d < 0) { const char* e = getenv("GCM_SUBCH1_2D"); s_walk_s1_2d = e ? atoi(e) : 0; }
}

/* PS3RECOMP_GCM_FAST_WALK=1 (default off; read once): a data word of a
 * subchannel 0 (or 3D subchannel 1) packet whose method has no effect outside
 * the register file goes straight to the draw engine -- the one thing the
 * general per-word path does with it when no per-word diagnostic, no live
 * draw engine, no legacy register state and no query observation is on. The
 * methods with effects of their own (gcm_walk_special) still take the general
 * path, in stream order. -1 until read; s_walk_diag likewise. */
static int s_walk_fast = -1, s_walk_diag = -1;
/* Keep this list complete: it must name every subchannel 0/1 method the
 * general per-word path acts on beyond forwarding it to the draw engine --
 * everything gcm_legacy_method_has_effect names, the report and report-DMA
 * methods, and any method a report gate, flip or label check tests. A side
 * effect added to that path for a method missing here is skipped for it under
 * PS3RECOMP_GCM_FAST_WALK=1. */
static int gcm_walk_special(u32 m)
{
    switch (m) {
    case 0x0050u: case 0x0104u: case 0x0180u: case 0x01A4u: case 0x01A8u:
    case 0x1800u: case 0x1D6Cu: case 0x1D70u: case 0x1D74u:
        return 1;
    default:
        return 0;
    }
}
static int gcm_can_forward_plain(int legacy_state_live)
{
    if (s_walk_diag < 0) {
        const char* vw = getenv("GCM_VAL_WATCH");
        const char* hs = getenv("GCM_METHOD_HIST");
        s_walk_diag = getenv("GCM_SUBCH7") || getenv("GCM_SUBCH_GATE") || getenv("GCM_OBJDBG") ||
                      getenv("RSX_LIVE_FEED_DBG") || (vw && strtoul(vw, 0, 16)) || (hs && atoi(hs) > 0);
    }
    gcm_walk_settings();
    return !s_walk_diag && s_walk_eng && !s_walk_live && !legacy_state_live && !s_query_observe;
}
static int gcm_plain_walk(int legacy_state_live)
{
    if (s_walk_fast < 0) { const char* e = getenv("PS3RECOMP_GCM_FAST_WALK"); s_walk_fast = e && !strcmp(e, "1"); }
    return s_walk_fast && gcm_can_forward_plain(legacy_state_live);
}
static unsigned long long s_walk_plain_words;
static int s_packet_walk = -1;

/* The same plain-method contract as FAST_WALK. For a packet contained
 * in the header's mapped IO page, the table and pass eligibility are
 * invariant until a method with side effects. Stop BEFORE that method.
 * Fetch each argument at dispatch, with its original source address. */
static u32 gcm_forward_prefix(u32 ea, u32 method, u32 count, int repeat)
{
    if ((ea & 0xfffffu) + 4u * count >= 0x100000u) return 0;
    if (repeat) {
        if (gcm_walk_special(method)) return 0;
        for (u32 i = 0; i < count; ++i) {
            ea += 4;
            rsx_draw_engine_method_at(method, vm_read32(ea), ea);
        }
        return count;
    }
    u32 i = 0;
    for (; i < count && method <= 0x1ffcu && !gcm_walk_special(method); ++i, method += 4) {
        ea += 4;
        rsx_draw_engine_method_at(method, vm_read32(ea), ea);
    }
    return i;
}

/* The methods rsx_process_method acts on beyond its own rsx_state: notify
 * and semaphore DMA contexts, the notify write, back-end label writes and
 * SET_REFERENCE (g_rsx_last_reference). Everything else only updates state
 * for a vtable backend. */
static int gcm_legacy_method_has_effect(u32 m)
{
    switch (m) {
    case 0x0050u: case 0x0104u: case 0x0180u: case 0x01A4u:
    case 0x1D6Cu: case 0x1D70u: case 0x1D74u:
        return 1;
    default:
        return 0;
    }
}

/* Between packets only. Fetch a complete, uninterrupted tail of ordinary
 * draw-engine packets through a mapped JUMP or the sampled PUT. No effects
 * during the scan. Once GET moves, even the *first* held write can cause
 * immediate reuse, so replay must never fetch commands from guest memory,
 * wait for a producer, or return to the outer loop partway through the copy.
 * The FIFO consumer owns the scratch space. */
static int gcm_release_copy_tail(u32 put, int* budget, int checked)
{
    enum { COPY_WORDS = 16384 };
    static u32 words[COPY_WORDS];
    const u32 start = s_fifo_getoff;
    if (((start | put) & 3u) || start >= put || s_fifo_calloff || s_reports.failed || gcm_get_eq_put() ||
        atomic_load_explicit(&s_native_handoff_count, memory_order_acquire)) return 0;
    const u32 base = gcm_io2ea(start);
    if (!base) return 0;
    const u64 limit = ppu_vm_size ? (u64)ppu_vm_size : UINT64_C(0x100000000);
    /* A context can describe a segment much smaller than an IO page.
     * A syscall-only FIFO instead supplies PUT and explicit branches. */
    const u32 ctx = s_gcm_context_ea;
    u32 begin = 0, end_ea = 0;
    u64 bound = limit;
    if (ctx) {
        if ((u64)ctx + 8 > limit || (s_gcm_ctx_out_ea &&
            ((u64)s_gcm_ctx_out_ea + 4 > limit || vm_read32(s_gcm_ctx_out_ea) != ctx))) return 0;
        begin = vm_read32(ctx);
        end_ea = vm_read32(ctx + 4);
        if (base < begin || base >= end_ea || end_ea > limit) return 0;
        bound = end_ea;
    }
    u32 n = 0, packets = 0, next = put;
    int jump = 0;
    while (n < (put - start) / 4u) {
        /* The outer loop has already charged this iteration's header. */
        if (n >= COPY_WORDS || packets > (u32)*budget) return 0;
        const u32 io = start + n * 4u;
        if ((io >> 20) != (start >> 20) || (u64)base + n * 4u + 4u > bound) return 0;
        const u32 w = ps3_bswap32(__atomic_load_n((const u32*)vm_ptr8(base + n * 4u), __ATOMIC_ACQUIRE));
#ifdef GCM_RELEASE_COPY_TEST
        GCM_RELEASE_COPY_TEST(io); /* deterministic producer interleaving */
#endif
        ++packets;
        if ((w >> 29) == 1u) {
            next = w & 0x1ffffffcu;
            if (!n || (w & 3u) || next <= io || !gcm_io2ea(next)) return 0;
            words[n] = w;
            jump = 1;
            break;
        }
        /* Subchannel zero only. Exclude CALL, RET, flips, semaphores,
         * reports, references and anything needing the general path. */
        if ((w >> 29) != 0u && (w >> 29) != 2u) return 0;
        if (w & 0x0003e003u) return 0; /* reserved, subchannel, low bits (includes RET) */
        const u32 count = (w >> 18) & 0x7ffu, method = w & 0x1ffcu;
        const u32 end = n + 1u + count;
        if (end > COPY_WORDS || end > (put - start) / 4u ||
            (start & 0xfffffu) + end * 4u > 0x100000u || (u64)base + end * 4u > bound ||
            method == 0x50u || method == 0x64u || method == 0x68u || method == 0x6cu) return 0;
        words[n++] = w;
        for (u32 i = 0; i < count; ++i, ++n) {
            const u32 m = method + ((w & 0x40000000u) ? 0 : i * 4u);
            /* SET_OBJECT and the context DMA bank can change bindings. */
            if (m < 0x100u || (m >= 0x180u && m < 0x200u) || m > 0x1ffcu || gcm_walk_special(m)) return 0;
            words[n] = ps3_bswap32(__atomic_load_n((const u32*)vm_ptr8(base + n * 4u), __ATOMIC_ACQUIRE));
        }
    }
    /* Never extend the scan to chase a newer PUT. A subsequent append
     * after this check belongs to the next pass, as in the ordinary walk. */
    if (vm_read32(GCM_CONTROL_GUEST_ADDR) != put || ctx != s_gcm_context_ea ||
        (ctx && (begin != vm_read32(ctx) || end_ea != vm_read32(ctx + 4) ||
                 (s_gcm_ctx_out_ea && vm_read32(s_gcm_ctx_out_ea) != ctx))) ||
        (checked && atomic_load(&s_checked_ref_failed)) ||
        atomic_load_explicit(&s_native_handoff_count, memory_order_acquire)) return 0;

    /* A producer can also recycle on GET, before the first label store. */
    atomic_thread_fence(memory_order_release);
    *budget -= (int)packets - 1;
    s_fifo_getoff = next;
    vm_write32(GCM_CONTROL_GUEST_ADDR + 4, next);
    atomic_thread_fence(memory_order_release);
    gcm_release_hold_flush(jump ? PS3_FT_COPY_JUMP : PS3_FT_COPY_PUT);

    /* Same argument, method and source EA as the plain walker. EA is
     * metadata only. Keep the recovery history in packet order too. */
    for (u32 k = 0; k < n + (u32)jump;) {
        const u32 io = start + k * 4u;
        const u32 w = words[k++];
        s_last_ring_off = io + 4;
        s_tr_off[s_tr_i % GCM_TRACE_N] = io;
        s_tr_w[s_tr_i % GCM_TRACE_N] = w;
        ++s_tr_i;
        if ((w >> 29) == 1u) {
            s_nv0039.active = 0;
            break;
        }
        if (!s_nv0039.rebound) s_nv0039.active = 0;
        const u32 count = (w >> 18) & 0x7ffu;
        for (u32 i = 0; i < count; ++i, ++k) {
            const u32 m = (w & 0x1ffcu) + ((w & 0x40000000u) ? 0 : i * 4u);
            rsx_draw_engine_method_at(m, words[k], base + k * 4u);
        }
    }
    return 1;
}

static void gcm_rsx_process_fifo_pass(void)
{
    { static unsigned _n = 0; static unsigned long long _t0 = 0;
      extern unsigned long long ps3_ms_now(void);
      _n++;
      static int s_rate = -1;
      if (gcm_env_flag(&s_rate, "GCM_RATE")) {
          unsigned long long now = ps3_ms_now();
          if (_t0 == 0) _t0 = now;
          if (now - _t0 >= 2000) {
              fprintf(stderr, "[RATE] drains/sec=%.0f\n", _n * 1000.0 / (now - _t0));
              _n = 0; _t0 = now;
          }
      } }
    static rsx_state s_state;
    static int  s_inited = 0;
    extern u32 g_rsx_last_reference;

    /* A statically-linked libgcm (PS3 firmware modules -- ps1_netemu) never calls
     * cellGcmSetupContext, so there is no CellGcmContextData EA to gate on: it gets
     * its ring through sys_rsx_context_allocate instead. The walk below only needs
     * `put` and the IO table, both of which the syscall layer fills; the one part
     * that does read the context (the ring-recycle heuristic) is separately guarded
     * by s_gcm_ctx_out_ea, which stays 0 on that path. */
    if (!s_gcm_context_ea && !s_gcm_syscall_mode) return;
    /* Checked REF is fixed for a pass (gcm_rsx_process_fifo_unlocked reads
     * the environment into s_checked_ref_pass around it) except where the
     * pass itself stands it down, below, which reads it again. One read here
     * instead of two calls per method header. */
    int checked = gcm_checked_ref_mode();
    if (checked && atomic_load(&s_checked_ref_failed)) return;
    const int diag = gcm_fifo_diag_armed();
    /* This pass looks at the stream again: a park it ends on is armed anew. */
    if (s_park_kick > 0) atomic_store(&s_park_wait_ea, 0u);
    if (s_sema_kick > 0) atomic_store(&s_sema_kick_ea, 0u);   /* likewise a held acquire */
    if (!s_inited) { rsx_state_init(&s_state); s_inited = 1; }
    /* rsx_state feeds only the legacy vtable backend. With the draw engine
     * up and no vtable registered, the state it builds is never read, and
     * the only methods worth handing it are the ones with effects outside
     * it (gcm_legacy_method_has_effect). RSX_TRACE still sees every method. */
    static int s_rsx_trace = -1;
    const int legacy_state_live = rsx_get_backend() != NULL || !rsx_draw_engine_enabled() ||
                                  gcm_env_flag(&s_rsx_trace, "RSX_TRACE");
    const int plain_walk = gcm_plain_walk(legacy_state_live);
    if (s_packet_walk < 0) {
        const char* e = getenv("PS3RECOMP_GCM_PACKET_WALK");
        s_packet_walk = e && !strcmp(e, "1");
    }
    const int packet_walk = s_packet_walk && !diag && gcm_can_forward_plain(legacy_state_live);

    /* Walk the FIFO exactly like the RSX: chase the guest-written `put` (an IO
     * offset in the control register), decoding method headers and following
     * JUMP/CALL/RET control words. The old linear drain copied context->current
     * onward and treated a JUMP as end-of-buffer -- fine for titles that write
     * one flat ring (cellmark), but PSL1GHT/Tiny3D immediately JUMPs into its
     * own command ring, so everything after the jump (including the reference
     * writes its waits spin on) silently never executed. */
    u32 put = vm_read32(GCM_CONTROL_GUEST_ADDR + 0);
    /* The words behind `put` were stored by another thread (the title, or the
     * recycle below) before it stored `put`. On x86 the hardware keeps loads
     * in order; on arm64 it does not, so without an acquire here the ring
     * word can be fetched before `put` was and come back stale -- the walker
     * then runs off the end of the previous frame's bytes until it meets a
     * word that is not a command, and parks there forever. */
    atomic_thread_fence(memory_order_acquire);

    /* GCM_CTXDBG=1: which context the title is actually driving. Ours is written
     * once at init; if the title repoints gCellGcmCurrentContext at a buffer of
     * its own, every field below moves with it and the FIFO the runtime walks
     * stops being the one the title fills. Reported on change, not per tick. */
    static int s_ctxdbg = -1;
    if (gcm_env_flag(&s_ctxdbg, "GCM_CTXDBG") && s_gcm_ctx_out_ea) {
        static u32 last_ptr = 0xFFFFFFFFu, last_cur = 0xFFFFFFFFu;
        u32 ptr = vm_read32(s_gcm_ctx_out_ea);
        u32 cur = ptr ? vm_read32(ptr + 0x8) : 0;
        if (ptr != last_ptr || cur != last_cur) {
            last_ptr = ptr; last_cur = cur;
            fprintf(stderr, "[CTX] gCellGcmCurrentContext@0x%08X -> 0x%08X  "
                    "begin=%08X end=%08X current=%08X callback=%08X  (ours=0x%08X)\n",
                    s_gcm_ctx_out_ea, ptr,
                    ptr ? vm_read32(ptr + 0x0) : 0, ptr ? vm_read32(ptr + 0x4) : 0,
                    cur, ptr ? vm_read32(ptr + 0xC) : 0, s_gcm_context_ea);
            fflush(stderr);
        }
    }

    u32 start_off = s_fifo_getoff;
    if (s_sema_wait.active && s_sema_wait.packet_io != s_fifo_getoff)
        gcm_sema_wait_clear();
    /* GCM_DRAINDBG: log one drain pass in GCM_DRAINDBG_EVERY (default 60). */
    static int s_drain_every = -1;
    if (s_drain_every < 0) { const char* e = getenv("GCM_DRAINDBG_EVERY");
                             s_drain_every = (e && atoi(e) > 0) ? atoi(e) : 60; }
    if (gcm_drain_debug()) {
        static int n = 0;
        if (n++ % s_drain_every == 0)
            printf("[DRAIN] getoff=%08X put=%08X ref=%08X ctx.current=%08X\n",
                   s_fifo_getoff, put, vm_read32(GCM_CONTROL_GUEST_ADDR + 8),
                   vm_read32(s_gcm_context_ea + 0x8));
    }

    /* GCM_SCANREF=1 (one-shot): list every NV406E_SET_REFERENCE actually
     * present in 0..put. "The title waits for a fence we never published" has
     * two very different causes -- we missed the command, or it was never
     * submitted -- and only a direct scan of the ring separates them. */
    { static int scanned = 0;
      static int s_scanref = -1;
      if (!scanned && gcm_env_flag(&s_scanref, "GCM_SCANREF") && put >= 0x19F0) { scanned = 1;
        unsigned found = 0;
        for (u32 io = 0; io + 8 <= put; io += 4) {
            u32 ea = gcm_io2ea(io); if (!ea) continue;
            u32 w = vm_read32(ea);
            if ((w & 0x1FFCu) == 0x0050u && (w >> 29) == 0) {
                u32 dea = gcm_io2ea(io + 4);
                fprintf(stderr, "[SCANREF] io=%08X w=%08X count=%u arg=%08X\n",
                        io, w, (w >> 18) & 0x7FFu, dea ? vm_read32(dea) : 0xDEADu);
                found++;
            }
        }
        fprintf(stderr, "[SCANREF] %u SET_REFERENCE in 0..%08X\n", found, put);
      } }

    /* GCM_FIFO_SNAP=N: dump N snapshots of the raw words at both ends of the
     * ring -- what `get` is about to decode, and what the title just wrote at
     * `put`. When get and put drift apart, the two windows say immediately
     * whether get is grinding through NOPs/garbage or the title is writing
     * somewhere get can never reach. The [FIFOSTEP] trace only ever fired on a
     * bad branch, which is exactly the case where the drift is silent. */
    { static int snap = -1;
      if (snap < 0) { const char* e = getenv("GCM_FIFO_SNAP"); snap = e ? atoi(e) : 0; }
      if (snap > 0 && put) {
          snap--;
          fprintf(stderr, "[SNAP] get=%08X put=%08X\n", s_fifo_getoff, put);
          for (int k = 0; k < 16; k++) {
              u32 gio = s_fifo_getoff + (u32)(k * 4), pio = put + (u32)(k * 4);
              u32 gea = gcm_io2ea(gio), pea = gcm_io2ea(pio);
              fprintf(stderr, "[SNAP]  get+%-3d io=%08X w=%08X   put+%-3d io=%08X w=%08X\n",
                      k * 4, gio, gea ? vm_read32(gea) : 0xDEADDEADu,
                      k * 4, pio, pea ? vm_read32(pea) : 0xDEADDEADu);
          }
          fflush(stderr);
      } }

    int budget = 0x100000;                    /* words per tick cap */
    /* GCM_DRAINDBG also reports WHY each pass stopped. A drain that ends far
     * short of `put` every tick is the signature of a FIFO that can never
     * catch up, and the reason is the whole diagnosis. */
    const char* why = "caught-up";
    /* Recognized producer waits must not become stuck-GET recovery faults. */
    int producer_waiting=0;
    /* EA of the command word this pass read last (docs/SPU_PUT_LINE_ORDER.md). */
    u32 prev_word_ea = 0xFFFFFFFFu;
    while (s_fifo_getoff != put && budget-- > 0) {
        if(checked && atomic_load(&s_checked_ref_failed))break;
        if (s_release_hold_n) {
            if (s_fifo_getoff - s_release_hold_from >= GCM_RELEASE_FETCH_WINDOW)
                gcm_release_hold_force("fetch window",PS3_FT_WINDOW);
            else if (s_release_copy_pending) {
                s_release_copy_pending = 0;
                if (!diag && gcm_can_forward_plain(legacy_state_live) &&
                    gcm_release_copy_tail(put, &budget, checked)) {
                    prev_word_ea = 0xffffffffu; /* acquire anew at the target */
                    continue;
                }
            }
        }
        u32 ea = gcm_io2ea(s_fifo_getoff);
        if (!ea) {
            /* get is sitting on an IO offset with no mapping -- the title
             * branched into a region and then unmapped it, or the offset was
             * never valid. Breaking silently (what this did) leaves get stuck
             * there FOREVER: it can never reach put, the FIFO stops draining,
             * no fences publish, and anything waiting on ctrl->ref hangs with
             * nothing logged. Resynchronise to put instead. Commands between
             * here and put are lost, which is bad, but a permanently dead FIFO
             * is worse -- and now it says so. */
            static u32 last_bad; static int n;
            if (s_fifo_getoff != last_bad || n < 4) {
                last_bad = s_fifo_getoff;
                if (PS3_LOG_FIRST(n, 16))
                    fprintf(stderr, "[cellGcmSys] FIFO get=0x%08X has no IO "
                            "mapping -- resyncing to put=0x%08X\n",
                            s_fifo_getoff, put);
            }
            if (checked) { gcm_checked_ref_fail("no-io-mapping", s_fifo_getoff); break; }
            gcm_native_watch_sweep(1, 0, 0, s_fifo_getoff, put);
            s_fifo_getoff = put;
            /* Whatever the walker had not reached is gone, and so are the flips
             * queued in it: none of them will ever be executed, so do not let a
             * flip wait on them. */
            s_fifo_flips_reached = s_fifo_flips_queued;
            why = "no-io-mapping";
            break;
        }
        if (gcm_native_handoff_consume(ea, s_fifo_getoff, put)) {
            why = "native-source-publication"; producer_waiting = 1; break;
        }
        /* An SPU write stores a line's first word last, with release
         * ordering. Acquiring the first word read in each line means a
         * changed word comes with the rest of that write's bytes in the line;
         * an unchanged park parks. Later words of the line are ordered
         * after this load. A branch back into a line acquires again. */
        u32 w;
        if ((ea >> 7) != (prev_word_ea >> 7) || ea <= prev_word_ea)
            w = ps3_bswap32(__atomic_load_n((const uint32_t*)vm_ptr8(ea), __ATOMIC_ACQUIRE));
        else
            w = vm_read32(ea);
        prev_word_ea = ea;
        /* Only remember offsets BELOW put -- those are positions in the
         * ring the title is writing. A park in another region is where the
         * walker gave up, not how far it got through the ring. */
        if (s_fifo_getoff < put) s_last_ring_off = s_fifo_getoff + 4;
        s_tr_off[s_tr_i % GCM_TRACE_N] = s_fifo_getoff;
        s_tr_w[s_tr_i % GCM_TRACE_N] = w;
        s_tr_i++;
        /* Per-word diagnostics (gcm_fifo_diag_env.h): one test while none is
         * armed. The observer's branch/event reports stay silent without this
         * call, since nothing selects a packet. */
        if (diag) {
        gcm_observer_packet(s_fifo_getoff,w,put);
        if (w && ((w & 0xE0000003u) == 0x20000000u || (w & 3u) == 1u || (w & 3u) == 2u)) {
            s_cf_off[s_cf_i % 8] = s_fifo_getoff; s_cf_w[s_cf_i % 8] = w; s_cf_i++; }
        /* GCM_WORD_STATS=<secs>: NOP words vs headers vs jumps/calls/returns
         * walked -- a frame that is mostly NOPs is reserved space someone
         * (an SPU job) was supposed to fill. */
        { static int ws = -1; static unsigned long long nop, hdr, jmp, cal, ret, t0;
          if (ws < 0) { const char* e = getenv("GCM_WORD_STATS"); ws = e ? atoi(e) : 0; }
          if (ws > 0) {
              if (!w && s_fifo_getoff < put) { static int mm = 0;
                  const u32 alias = s_fifo_getoff + 0x11000000u;
                  if (mm < 6 && ea != alias && vm_read32(alias)) { mm++;
                      fprintf(stderr, "[io2ea-mismatch] io=%08X walker_ea=%08X (w=0) alias=%08X w=%08X\n",
                              s_fifo_getoff, ea, alias, vm_read32(alias)); } }
              if (!w) nop++;
              else if ((w & 0xE0000003u) == 0x20000000u || (w & 3u) == 1u) jmp++;
              else if ((w & 3u) == 2u) cal++;
              else if (w == 0x00020000u) ret++;
              else hdr++;
              extern unsigned long long ps3_ms_now(void);
              const unsigned long long now = ps3_ms_now();
              if (!t0) t0 = now;
              if (now - t0 >= (unsigned long long)ws * 1000u) {
                  fprintf(stderr, "[words] nop=%llu hdr=%llu jump=%llu call=%llu ret=%llu get=0x%08X put=0x%08X jumps:",
                          nop, hdr, jmp, cal, ret, s_fifo_getoff, put);
                  for (u32 t = 4; t >= 1; t--) { u32 q = (s_cf_i - t) % 8;
                      fprintf(stderr, " %08X@%08X", s_cf_w[q], s_cf_off[q]); }
                  fprintf(stderr, "\n");
                  nop = hdr = jmp = cal = ret = 0; t0 = now;
              } } }
        }
        u32 type = w >> 29;
        if ((type != 0 && type != 2) || (w & 3u) == 2u || w == 0x00020000u)
            s_nv0039.active=0; /* Control flow ends contiguous packet inference. */

        if ((w & 0xFFFF0000u) == 0xFEAD0000u) {
            /* A flip is guest-visible progress: releases before it land first. */
            gcm_release_hold_flush(PS3_FT_ORDER);
            if(gcm_reports_live()&&!gcm_reports_dependency())return;
            /* lv1 driver flip: statically-linked libgcm cellGcmSetFlip writes
             * this word into the FIFO instead of calling any import. Fire the
             * flip (status/count/handler) and STOP this drain so the ticker's
             * flip-gated present shows exactly the completed frame -- draining
             * on would mix the next frame's head into the batch (wave: every
             * frame split across 4 presents, layout flashing/zooming). */
            extern s32 cellGcmSetFlipCommand(u32 bufferId);
            s_fifo_getoff += 4;
            /* Count the flip WORDS the title actually writes into the FIFO,
             * separately from the presents that result. When a title stops
             * appearing on screen the first question is which side stopped:
             * this counter still climbing while presents do not is a runtime
             * problem, both stopping together is the guest's. */
            { static unsigned long long flips = 0; static int dbg = -1;
              if (dbg < 0) dbg = getenv("GCM_FLIPCOUNT") ? 1 : 0;
              ++flips;
              if (dbg && (flips <= 8ull || (flips % 200ull) == 0))
                  fprintf(stderr, "[flipword] %llu FIFO flip words decoded%c",
                          flips, 10); }
            if (PS3_FT_ON()) { const uint64_t t = ps3_ft_now();
                               ps3_ft_span(PS3_FT_FLIP_FIFO, 0, w & 7u, 0, t, t); }
            rsx_fifo_busy_flip();
            if ((w & 0xFFFFFF00u) == GCM_FLIP_MARKER) {
                /* Queued by _cellGcmSetFlipCommand, which already did the
                 * guest-visible half of the request. */
                gcm_set_current_display_buffer(w & 7u);
                gcm_flip_receipt_publish(&s_flip_receipts,w & 7u,1);
                /* Not past `queued`: a resync may already have written off
                 * this flip. */
                if (s_fifo_flips_reached != s_fifo_flips_queued) s_fifo_flips_reached++;
            } else {
                cellGcmSetFlipCommand(w & 0xFFu);
            }
            gcm_frame_bound();
            gcm_native_watch_sweep(2, 0, 0, s_fifo_getoff, put);
            /* ...unless the FIFO is badly backlogged. One flip per drain is
             * right while `get` is keeping up with `put`; when it is megabytes
             * behind it is a deadlock, because the title's ring can only be
             * reclaimed as `get` advances. VF5 submits ~5x faster than one
             * flip per drain consumes, so its 4 MB ring fills, its own
             * buffer-full callback can never free space, and AMGL prints
             * "Command Buffer Overflow" forever. Past the threshold keep
             * draining -- the intermediate presents are frames we are too far
             * behind to show anyway. No-op for a title that is keeping up. */
            /* A wrapped ring has put behind get, and that is the most
             * backlogged it can be, not the least: God of War HD fills its
             * 3 MB ring at boot, wraps, and a walker stopping at every flip
             * then crawled ~1 KB a tick while the title wrote over the
             * commands ahead of it. */
            if (gcm_fifo_backlog(put, s_fifo_getoff) < GCM_FIFO_CATCHUP_BYTES)
                { why = "flip"; break; }
            continue;
        }

        if (type == 1) {                       /* JUMP: 0x20000000 | offset */
            { static int _rd = -1; if (_rd < 0) _rd = getenv("GCM_RECDBG") ? 1 : 0;
              if (_rd) fprintf(stderr, "[JMP] %08X -> %08X (put=%08X)\n",
                               s_fifo_getoff, w & 0x1FFFFFFCu, put); }
            { u32 tgt = w & 0x1FFFFFFCu;
              if (!gcm_io2ea(tgt)) { gcm_observer_branch(s_fifo_getoff,"unmapped-jump",tgt); gcm_fifo_bad_branch("JUMP", tgt, w); gcm_fifo_dump_around(s_fifo_getoff); gcm_fifo_resync_why("unmapped-JUMP", &s_fifo_getoff, put); break; }
              /* A JUMP to its own address is the "park the RSX here" idiom:
               * the title leaves it at the write head so the GPU stops if it
               * catches up, and overwrites it when the next segment is
               * appended. Taking it re-reads the same word forever -- 38.8 M
               * times in one Twisted Metal run, which is the drain burning the
               * CPU the guest needs. Stop this pass instead; the next one
               * re-reads the word, so a patched jump is still followed. */
              if (tgt == s_fifo_getoff) {
                  gcm_observer_branch(s_fifo_getoff,"park",tgt);
                  /* Parked. If the title has meanwhile moved `put` somewhere
                   * else, it has switched to its other segment and left this
                   * park standing -- it only patches a park when it reuses that
                   * block. Waiting for a patch that will not come freezes the
                   * FIFO for the rest of the run, so follow the write head. */
                  /* ...but not at once. A title that links its segments by
                   * patching the park moves `put` first and patches second:
                   * inFAMOUS 2 ends each of its main-memory command blocks in
                   * a park, writes the next commands at the ring start, sets
                   * put, and only then rewrites the park as a JUMP to them. A
                   * drain that lands between the two saw put elsewhere, went
                   * straight to it, and dropped everything from the ring
                   * start to put -- the frame's fence with it, so the title
                   * waited on that label for the rest of the run. Give the
                   * patch time to arrive, and resync only for a park that
                   * has stood with the same put for longer than any title
                   * takes between the two stores. */
                  /* Checked streams must never skip a producer park. */
                  if (put != s_fifo_getoff && !checked) {
                      extern unsigned long long ps3_ms_now(void);
                      static u32 park_off, park_put;
                      static unsigned long long park_since;
                      const unsigned long long now = ps3_ms_now();
                      if (park_off != s_fifo_getoff || park_put != put) {
                          park_off = s_fifo_getoff; park_put = put; park_since = now;
                      } else if (now - park_since >= GCM_PARK_GRACE_MS) {
                          park_off = 0;
                          gcm_fifo_dump_around(s_fifo_getoff);
                          gcm_fifo_resync_why("jump-park", &s_fifo_getoff, put);
                      }
                  }
                  why = "parked";
                  s_park_pass = 1;
                  gcm_park_kick_arm(ea, w);
                  if (checked) {
                      producer_waiting=1;
                      why="checked-jump-producer-wait";
                  }
                  break;
              }
              gcm_observer_branch(s_fifo_getoff,"jump",tgt);
              gcm_native_watch_sweep(0, ea, gcm_io2ea(tgt), s_fifo_getoff, put);
              if (tgt < s_fifo_getoff) s_fifo_back_jumps++;
              s_fifo_getoff = tgt;
              /* get is the RSX's fetch pointer: a title polling it sees the
               * GPU leave a segment as soon as the JUMP out of it is taken.
               * The end of the pass, where get is otherwise published, can
               * come tens of milliseconds later. GCM_GET_EQ_PUT keeps its
               * own value. */
              if (!gcm_get_eq_put()) vm_write32(GCM_CONTROL_GUEST_ADDR + 4, tgt);
              /* The branch out of the segment is fetched: held releases
               * from it may land now. */
              gcm_release_hold_flush(PS3_FT_BRANCH); }
            continue;
        }
        if ((w & 3) == 2) {                    /* CALL: offset | 2 */
            { u32 tgt = w & 0x1FFFFFFCu;
              if (!gcm_io2ea(tgt)) { gcm_observer_branch(s_fifo_getoff,"unmapped-call",tgt); gcm_fifo_bad_branch("CALL", tgt, w); gcm_fifo_resync_why("unmapped-CALL", &s_fifo_getoff, put); break; }
              gcm_observer_branch(s_fifo_getoff,"call",tgt);
              s_fifo_calloff = s_fifo_getoff + 4;
              s_fifo_getoff  = tgt;
              gcm_release_hold_flush(PS3_FT_BRANCH); }
            continue;
        }
        if (w == 0x00020000u) {                /* RET */
            gcm_observer_branch(s_fifo_getoff,"return",s_fifo_calloff);
            s_fifo_getoff = s_fifo_calloff;
            s_fifo_calloff = 0;
            gcm_release_hold_flush(PS3_FT_BRANCH);
            continue;
        }
        if (type == 0 || type == 2) {          /* method (incrementing / NI) */
            u32 count  = (w >> 18) & 0x7FF;
            u32 method = w & 0x1FFCu;
            u32 subch  = (w >> 13) & 7;
            /* NV0039 inference (nv0039_packet) only ever recognises subchannel 1
             * headers; for any other header it returned 0 and dropped an active
             * copy unless the object was rebound. Do that here and spare the
             * call: it was made for every method header (0.4 ms a frame in a
             * MAG Training walker profile). */
            { int transfer=0;
              if(subch==1u) transfer=nv0039_packet(w,put);
              else if(!s_nv0039.rebound) s_nv0039.active=0;
              if(transfer==1) continue;
              if(transfer==2) {
                  producer_waiting=!atomic_load(&s_checked_ref_failed);
                  why=producer_waiting?"nv0039-producer-wait":"nv0039-failed";
                  break; } }
            if (checked && method == 0x50 && (count != 1 || subch != 0 || type != 0)) {
                gcm_checked_ref_fail("malformed-reference", s_fifo_getoff); break;
            }
            if (checked) {
                if(s_fifo_getoff < put && (u64)s_fifo_getoff+4+(u64)count*4 > put) {
                    gcm_checked_ref_fail("packet-past-put",s_fifo_getoff);break;
                }
                /* The IO table maps whole 1 MB pages (gcm_io2ea), so a data
                 * word is mapped exactly when the first word of its page is:
                 * test the first data word and then one word per page the
                 * packet goes on to cross, the same answer as testing every
                 * word. */
                int mapped = count == 0 || gcm_io2ea(s_fifo_getoff + 4) != 0;
                if (mapped && count) {
                    const u64 last = (u64)s_fifo_getoff + 4 + (u64)(count - 1) * 4;
                    for (u64 page = ((u64)s_fifo_getoff + 4) >> 20; ++page <= (last >> 20);)
                        if (page > 0xFFFFu || !gcm_io2ea((u32)(page << 20))) { mapped = 0; break; }
                }
                if(!mapped){gcm_checked_ref_fail("unmapped-packet",s_fifo_getoff);break;}
            }
            /* TCONST_FIFO=1: how the title actually streams vertex constants.
             * NV4097_SET_TRANSFORM_CONSTANT is a 32-register window; if a block
             * arrives NON-INCREMENTING then every dword carries the same method
             * and any handler that derives the constant slot from the method
             * offset writes them all on top of each other. */
            if (diag) { static int tf = -1;
              if (tf < 0) { const char* e = getenv("TCONST_FIFO"); tf = e ? atoi(e) : 0; }
              if (tf && subch == 0) {
                  static u32 hist[2048]; static u32 tot[2048]; static int dumped = 0;
                  u32 mi = (method >> 2) & 2047;
                  hist[mi]++; tot[mi] += count;
                  static u64 seen = 0;
                  if (++seen == 200000ull && !dumped) { dumped = 1;
                      fprintf(stderr, "[TCFIFO] method histogram (blocks, dwords):%c", 10);
                      for (u32 k = 0; k < 2048; k++) if (hist[k])
                          fprintf(stderr, "[TCFIFO]   0x%04X  %8u blocks %10u dwords%c",
                                  k << 2, hist[k], tot[k], 10);
                  }
              } }
            /* NV406E semaphore: OFFSET(0x64) / ACQUIRE(0x68) / RELEASE(0x6C).
             *
             * These were falling through to rsx_process_method as "unknown method" --
             * i.e. no-ops. A title that syncs with cellGcmSetFlipCommandWithWaitLabel and
             * cellGcmGetLabelAddress (Twisted Metal does both) then waits on a label the
             * RSX is supposed to write and never sees it move, so it never appends its
             * next FIFO segment and the GPU sits on a park forever.
             *
             * RELEASE writes the value; ACQUIRE stops this drain pass without consuming
             * the method, so the next pass re-reads it -- which is what the hardware does
             * while it waits. Semaphore offsets index the same label window
             * cellGcmGetLabelAddress hands out. */
            if (subch == 0 && (method == 0x64u || method == 0x68u || method == 0x6Cu)) {
                int sem_blocked = 0;
                for (u32 i = 0; i < count; i++) {
                    u32 dea = gcm_io2ea(s_fifo_getoff + 4 + i * 4);
                    if (!dea) break;
                    u32 m = (type == 0) ? method + i * 4 : method;
                    u32 v = vm_read32(dea);
                    u32 la = GCM_LABEL_GUEST_BASE + (s_sema_offset & 0xFFFFu);
                    { static int sn = 0, recdbg = -1; if (gcm_env_flag(&recdbg, "GCM_RECDBG") && PS3_LOG_FIRST(sn, 12))
                        fprintf(stderr, "[SEMA] m=0x%02X v=0x%08X off=0x%X\n", m, v, s_sema_offset); }
                    /* Early FIFO sync: every release an ACQUIRE can depend on
                     * has already been applied, so no GPU wait is needed. */
                    /* An acquire reads label memory: held releases land first. */
                    if(m==0x68u)gcm_release_hold_flush(PS3_FT_ORDER);
                    if(m==0x68u&&!(s_early_fifo_sync?gcm_reports_dependency():gcm_reports_sync_barrier())){sem_blocked=1;break;}
                    /* PS3_FTRACE: an acquire this walker sat on is satisfied now. */
                    if (m == 0x68u && s_ft_sema_t0 && vm_read32(la) == v) {
                        ps3_ft_span(PS3_FT_SEMA, 0, s_sema_offset, v, s_ft_sema_t0, ps3_ft_now());
                        s_ft_sema_t0 = 0;
                    }
                    /* (GCM_SEMA_STATS counts from the first acquire that does
                     * not match, where the switches are read, as they always were.) */
                    if (m == 0x68u && vm_read32(la) == v) {
                        const int held = s_sema_wait.active && s_sema_wait.packet_io == s_fifo_getoff &&
                                         s_sema_wait.argument_ea == dea;
                        if (s_sema_cfg.stats)
                            gcm_sema_stat(s_sema_offset, held ? GCM_SEMA_END_SATISFIED : GCM_SEMA_END_AT_ONCE,
                                          held ? ps3_qpc_us() - s_sema_wait.started_us : 0);
                        if (held) gcm_sema_wait_clear();
                    }
                    if (m == 0x64u)      s_sema_offset = v;
                    else if(m==0x6cu && gcm_reports_can_defer()){
                        if(!gcm_defer_label_get(la,v,m,dea,gcm_get_eq_put()?0:s_fifo_getoff+4+count*4)){sem_blocked=1;break;}
                    }
                    else if (m == 0x6Cu) {
                        if(!gcm_reports_sync_barrier()){sem_blocked=1;break;}
                        /* The RSX has fetched past a RELEASE before its
                         * semaphore write lands, so a guest that sees the
                         * label must also see `get` past the command. `get`
                         * was published only at a JUMP and at the end of the
                         * pass: Ratchet & Clank: Tools of Destruction waits
                         * for a label, then reads `get` once and spins until
                         * its own `put` equals it, which a snapshot from
                         * before the RELEASE never does. GCM_GET_EQ_PUT keeps
                         * publishing put at the end of the pass instead. */
                        if (!gcm_get_eq_put())
                            vm_write32(GCM_CONTROL_GUEST_ADDR + 4, s_fifo_getoff + 4 + count * 4);
                        atomic_thread_fence(memory_order_release);
                        vm_write32(la, v);
                        { static int rn = 0; if (s_sema_offset != 0x400u && PS3_LOG_FIRST(rn, 40))   /* TEMP */
                            fprintf(stderr, "[SEMA-REL] get=0x%08X off=0x%X val=0x%08X\n", s_fifo_getoff, s_sema_offset, v); }
                    }
                    else if (m == 0x68u && vm_read32(la) != v) {
            /* GCM_SEMA_ACQUIRE=1 makes ACQUIRE actually block, which is what
             * the hardware does. Off by default: a title whose label nothing
             * ever writes would wedge the drain permanently, and RELEASE on
             * its own is the half that unblocks a waiting guest.
             * GCM_SEMA_ACQUIRE_LABELS narrows the hold to the listed labels:
             * an acquire on any other one passes at once, as with the switch
             * off (gcm_sema_config). */
            gcm_sema_config();
            if (s_sema_cfg.block && gcm_sema_in_scope(s_sema_offset)) {
                /* GCM_SEMA_ACQUIRE_MS=<ms>: a bounded wait. The hardware waits
                 * for ever; an emulated producer that never comes (a boot-time
                 * label nobody services yet) would wedge the drain, so after
                 * <ms> on the same acquire it is consumed and said so. inFAMOUS 2
                 * acquires a label its SPU lighting writes each frame: waiting
                 * here is what orders the RSX's sampling after that write. */
                extern unsigned long long ps3_ms_now(void);
                const unsigned long long now = ps3_ms_now();
                const unsigned blk_ms = s_sema_cfg.bound_ms;
                if (!s_sema_wait.active || s_sema_wait.packet_io != s_fifo_getoff ||
                    s_sema_wait.argument_ea != dea || s_sema_wait.offset != s_sema_offset || s_sema_wait.value != v) {
                    gcm_sema_wait_clear();
                    s_sema_wait.active = 1;
                    s_sema_wait.packet_io = s_fifo_getoff; s_sema_wait.argument_ea = dea;
                    s_sema_wait.offset = s_sema_offset; s_sema_wait.value = v;
                    s_sema_wait.started_ms = now;
                    s_sema_wait.started_us = s_sema_cfg.stats ? ps3_qpc_us() : 0;
                }
                if (!blk_ms || now - s_sema_wait.started_ms < blk_ms) {
                    if (PS3_FT_ON() && !s_ft_sema_t0) s_ft_sema_t0 = ps3_ft_now();
                    gcm_sema_kick_arm(la, v);   /* GCM_SEMA_KICK */
                    sem_blocked = 1; break;
                }
                { static int tn; if (PS3_LOG_FIRST(tn, 12))
                    fprintf(stderr, "[SEMA] acquire off=0x%X == 0x%08X gave up after %u ms (label 0x%08X)\n",
                            s_sema_offset, v, blk_ms, vm_read32(la)); }
                if (s_sema_cfg.stats)
                    gcm_sema_stat(s_sema_offset, GCM_SEMA_END_TIMEOUT, ps3_qpc_us() - s_sema_wait.started_us);
                gcm_sema_wait_clear();
            } else if (s_sema_cfg.stats) {
                gcm_sema_stat(s_sema_offset, s_sema_cfg.block ? GCM_SEMA_END_UNSCOPED : GCM_SEMA_END_AT_ONCE, 0);
            }
        }
                }
                if (sem_blocked) { s_sema_blocked_pass = 1; break; }
                gcm_sema_wait_clear();
                s_fifo_getoff += 4 + count * 4;
                continue;
            }
            if(count && (subch==4u||subch==5u) && method<=0x7fcu &&
               (method>=0x400u || (type==0u && (u64)method+(u64)(count-1u)*4u>=0x400u)) &&
               !gcm_inline_image_barrier())return;
            u32 dea = 0, first = 0;
            if (packet_walk && subch == 0 && count >= 4 && method >= 0x200u) {
                first = gcm_forward_prefix(ea, method, count, type == 2);
                s_walk_plain_words += first;
            }
            for (u32 i = first; i < count; i++) {
                /* Plain walk: within one 1 MB IO page the next word's address
                 * is the previous one's plus 4 (no method on that path can
                 * remap IO), so the table is consulted once per page. */
                const u32 dio = s_fifo_getoff + 4 + i * 4;
                dea = (plain_walk && dea && (dio & 0xFFFFFu)) ? dea + 4u : gcm_io2ea(dio);
                if (!dea) break;
                u32 m = (type == 0) ? method + i * 4 : method;
                /* Fast path: forwards the word and nothing else. Any per-method
                 * effect the general path below gains must be matched by adding
                 * that method to gcm_walk_special, or this path skips it. */
                if (plain_walk && (subch == 0 || (subch == 1 && !s_walk_s1_2d)) && !gcm_walk_special(m)) {
                    if (diag && s_gph_on > 0) {
                        const uint64_t e0 = gph_now();
                        rsx_draw_engine_method_at((subch << 13) | m, vm_read32(dea), dea);
                        s_gph.eng_ns += gph_now() - e0; s_gph.eng_n++;
                    } else
                        rsx_draw_engine_method_at((subch << 13) | m, vm_read32(dea), dea);
                    s_walk_plain_words++;
                    continue;
                }
                if(s_query_observe && subch==0 && (m==0x17c8u||m==0x17ccu||m==0x1800u||m==0x1814u||m==0x1824u))
                    gcm_query_observe(m,vm_read32(dea),s_fifo_getoff+4+i*4);
                /* GCM_SET_USER_COMMAND is method 0xEB00, which this decode
                 * splits into subchannel 7 / method 0x0B00 -- so it was landing
                 * in the 2D engine path and being dropped as unrecognised. It
                 * is not a 2D method at all: it tells the RSX to raise a
                 * USER_CMD interrupt, which is what ps1_netemu's flip path
                 * blocks on. */
                { static int sd = -1; static unsigned long s7 = 0;
                  if (sd < 0) sd = getenv("GCM_SUBCH7") ? 1 : 0;
                  if (sd && subch == 7 && (PS3_LOG_FIRST(s7, 16)))
                      fprintf(stderr, "[subch7] method=0x%04X data=0x%08X\n",
                              m, vm_read32(dea)); }
                if (subch == 7 && m == 0x0B00u) {
                    if(gcm_reports_live()&&!gcm_reports_dependency())return;
                    extern void rsx_raise_user_cmd(u32 arg);
                    rsx_raise_user_cmd(vm_read32(dea));
                    /* A title that registered its handler with the HLE
                     * cellGcmSetUserHandler has no lv2 interrupt thread
                     * reading that event; its handler runs from the pump.
                     * The `continue` skips the 0xEB00 case below, so queue
                     * it for the pump here. */
                    if (s_user_handler_opd) cellGcmQueueUserCommand(vm_read32(dea));
                    continue;
                }
                /* GCM_SUBCH1_3D=1: treat subchannel 1 as the 3D object too.
                 * The title issues NV4097 methods on it -- 0x1A80..0x1AC0 is
                 * SET_TEXTURE_OFFSET for units 4-6 -- and the 2D path silently
                 * discards whatever it does not recognise, so that state never
                 * reaches the renderer. SET_OBJECT binds are not tracked, which
                 * is what makes the subchannel-to-engine mapping a guess. */
                /* GCM_OBJDBG=1: log every SET_OBJECT (method 0). The handle a
                 * title binds to a subchannel is what says which engine that
                 * subchannel drives; comparing subchannel 1 against subchannel 0
                 * turns the routing below from a guess into a reading. */
                { static int od = -1;
                  if (od < 0) { const char* e = getenv("GCM_OBJDBG"); od = e ? 1 : 0; }
                  if (od && m == 0) {
                      static unsigned seen[8]; static int have[8];
                      const unsigned h = vm_read32(dea);
                      if (subch < 8 && (!have[subch] || seen[subch] != h)) {
                          have[subch] = 1; seen[subch] = h;
                          printf("[GCM-OBJ] subch=%u SET_OBJECT handle=0x%08X%c",
                                 subch, h, 10); fflush(stdout);
                      } } }
                /* The subchannel is a binding slot, not an engine selector: a
                 * title may bind NV4097 to something other than subchannel 0.
                 * Twisted Metal uses subchannel 1, and caner (canersaka) hit
                 * the same thing in Yakuza Dead Souls, where SPU-built command
                 * lists bind NV4097 elsewhere -- his rsx_live_draw.c masks the
                 * subchannel out of the method for exactly this reason.
                 *
                 * gcm_2d_method only ever handles subchannels 2..7 (NV3062,
                 * NV308A/NV309E, NV3089), so anything arriving on 1 was being
                 * dropped on the floor -- for this title that included
                 * SET_SHADER_PROGRAM, leaving one stale fragment program bound
                 * for every draw in the game. Treat the subchannels the 2D path
                 * does not claim as 3D. GCM_SUBCH1_2D=1 restores the old split.
                 */
                gcm_walk_settings();
                const int s1_2d = s_walk_s1_2d;
                /* GCM_SUBCH_GATE=<file>: while <file> exists, log every method on a
                 * non-zero subchannel -- what each binding slot actually carries. */
                { static const char* sg = (const char*)-1; static unsigned poll; static int open_g;
                  if (sg == (const char*)-1) sg = getenv("GCM_SUBCH_GATE");
                  const u32 cm3 = m & 0x1FFCu;
                  /* GCM_VAL_WATCH=<hex>: every FIFO word carrying that value, any method. */
                  { static u32 vw = 1;
                    if (vw == 1) { const char* e = getenv("GCM_VAL_WATCH"); vw = e ? (u32)strtoul(e, 0, 16) : 0; }
                    if (vw && vm_read32(dea) == vw) {
                        static int vn; if (PS3_LOG_FIRST(vn, 64))
                            printf("[valwatch] subch=%u method=0x%04X = 0x%08X get=0x%X%c", subch, m, vw, s_fifo_getoff, 10);
                    } }
                  /* ...and surface offsets (colour 0x210/0x218/0x288/0x28C, zeta 0x214) and texture 1 offset */
                  if (sg && !subch && (cm3 == 0x210 || cm3 == 0x214 || cm3 == 0x218 || cm3 == 0x288 || cm3 == 0x28C ||
                                       cm3 == 0x1A20)) {
                      if ((poll++ & 255u) == 0) { FILE* g = fopen(sg, "rb"); open_g = g != NULL; if (g) fclose(g); }
                      if (open_g) printf("[surfreg] 0x%04X = 0x%08X%c", cm3, vm_read32(dea), 10);
                  }
                  if (sg && subch) {
                      if ((poll++ & 255u) == 0) { FILE* g = fopen(sg, "rb"); open_g = g != NULL; if (g) fclose(g); }
                      if (open_g) printf("[subch] %u 0x%04X = 0x%08X%c", subch, m, vm_read32(dea), 10);
                  } }
                /* Mirror the whole method stream into the live NV4097->D3D12
                 * engine (caner / canersaka). Inert unless RSX_LIVE_DRAW is set.
                 * It wants the raw method with its subchannel bits -- it
                 * canonicalises with & 0x1FFC itself. */
                { const int live = s_walk_live;
                  /* Close report work before raw dispatch can expose an
                   * effect; the legacy handler below runs too late. */
                  if(gcm_reports_live()&&(((subch<<13)|m)==0xE920u||
                     ((subch<<13)|m)==0xE924u||((subch<<13)|m)==0xEB00u||
                     ((subch<<13)|m)==0xEB04u||((subch==0u||subch==1u)&&(m==0x50u||m==0x104u)))&&
                     !gcm_reports_dependency())return;
                  if (live) rsx_live_draw_method_at((subch << 13) | m, vm_read32(dea),dea); }
                /* GCM_METHOD_HIST=<secs>: every <secs>, the most frequent
                 * (subchannel, method) pairs dispatched since the last report --
                 * what a frame is actually made of when nothing draws. */
                { static int hs = -1; static u32 cnt[8][0x800]; static unsigned long long t0;
                  if (hs < 0) { const char* e = getenv("GCM_METHOD_HIST"); hs = e ? atoi(e) : 0; }
                  if (hs > 0) {
                      cnt[subch & 7][(m & 0x1FFCu) >> 2]++;
                      extern unsigned long long ps3_ms_now(void);
                      const unsigned long long now = ps3_ms_now();
                      if (!t0) t0 = now;
                      if (now - t0 >= (unsigned long long)hs * 1000u) {
                          t0 = now;
                          fprintf(stderr, "[mhist]");
                          for (int top = 0; top < 16; top++) {
                              u32 bs = 0, bm = 0, bc = 0;
                              for (u32 sc = 0; sc < 8; sc++) for (u32 mi = 0; mi < 0x800; mi++)
                                  if (cnt[sc][mi] > bc) { bc = cnt[sc][mi]; bs = sc; bm = mi; }
                              if (!bc) break;
                              fprintf(stderr, " %u:%04X=%u", bs, bm << 2, bc);
                              cnt[bs][bm] = 0;
                          }
                          fprintf(stderr, "\n");
                          memset(cnt, 0, sizeof cnt);
                      } } }

                /* And into the platform-neutral register-file draw engine,
                 * which is the macOS path under PS3RECOMP_RSX_ENGINE=dispatch.
                 * It wants the raw method with its subchannel bits for the
                 * same reason the live engine does, and masks them itself. */
                { const int eng = s_walk_eng;
                  if (eng) {
                      const uint64_t e0=s_gph_on>0?gph_now():0;
                      rsx_draw_engine_method_at((subch << 13) | m, vm_read32(dea),dea);
                      if(e0){s_gph.eng_ns+=gph_now()-e0;s_gph.eng_n++;}
                  } }

                /* RSX_LIVE_FEED_DBG=1: what the FIFO actually carries. Counted
                 * for any run, live engine or not, so the method stream and the
                 * backend's draw callbacks can be compared in one measurement. */
                { static int fdbg = -1;
                  if (fdbg < 0) fdbg = getenv("RSX_LIVE_FEED_DBG") ? 1 : 0;
                  if (fdbg) {
                      static long long n_be = 0, n_va = 0, n_ia = 0, tick = 0;
                      const u32 cm = m & 0x1FFCu;
                      if      (cm == 0x1808u) n_be++;
                      else if (cm == 0x1814u) n_va++;
                      else if (cm == 0x1824u) n_ia++;
                      if (((++tick) % 200000) == 0)
                          printf("[feed] begin_end=%lld draw_arrays=%lld draw_index=%lld\n",
                                 n_be, n_va, n_ia), fflush(stdout);
                  } }

                /* Driver methods (0xE9xx, 0xEBxx) occupy bits 2-15 of the
                 * FIFO word; the standard 11-bit extraction (w & 0x1FFC)
                 * truncates them.  Reconstruct the full address the same way
                 * the draw-engine call above does. */
                { const u32 mfull = (subch << 13) | m;
                if (mfull == 0xEB00u || mfull == 0xEB04u) {
                    gcm_release_hold_flush(PS3_FT_ORDER);   /* guest-visible, like a flip */
                    cellGcmQueueUserCommand(vm_read32(dea));
                } else if (mfull == 0xE920u || mfull == 0xE924u) {
                    gcm_release_hold_flush(PS3_FT_ORDER);
                    cellGcmSetFlipCommand(vm_read32(dea) & 7u);
                } else if (subch == 0 || (subch == 1 && !s1_2d)) {
                    /* A method this branch acts on must be in gcm_walk_special
                     * too, or PS3RECOMP_GCM_FAST_WALK=1 never brings it here. */
                    if(m==0x50u && !((s_early_fifo_sync||checked)?gcm_reports_dependency():gcm_reports_sync_barrier()))return;
                    if(m==0x1d6cu)s_backend_label_offset=vm_read32(dea);
                    if(m==0x1a4u)s_backend_label_dma=vm_read32(dea);
                    if((m==0x1d70u||m==0x1d74u)&&gcm_reports_can_defer()){
                        u32 value=vm_read32(dea);
                        if(m==0x1d70u)value=(value&0xff00ff00u)|((value>>16)&0xffu)|((value&0xffu)<<16);
                        u32 label_ea=VM_HLE_INJECT_BASE+(s_backend_label_offset&0xffffffu);
                        if(gcm_reports_live()&&s_backend_label_dma==0xFEED0001u){
                            label_ea=gcm_io2ea(s_backend_label_offset);
                            /* Legacy HOST_BUFFER skips an unmapped write. */
                            if(!label_ea){if(!gcm_reports_sync_barrier())return;continue;}
                        }
                        if(!gcm_defer_label(label_ea,value,m,dea))return;
                        continue;
                    }
                    if((m==0x1d70u||m==0x1d74u)&&!gcm_reports_sync_barrier())return;
                    if (legacy_state_live || gcm_legacy_method_has_effect(m))
                    { const uint64_t l0=s_gph_on>0?gph_now():0;
                      rsx_process_method(&s_state, m, vm_read32(dea));
                      if(l0){s_gph.legacy_ns+=gph_now()-l0;s_gph.legacy_n++;} }
                    /* NV406E_SET_REFERENCE: queue the fence value for PACED
                     * publication (gcm_ref_publish below) instead of letting a
                     * later fence in the same batch overwrite it. */
                    if (m == 0x50) {
                        /* A reference publishes progress: releases before it land first. */
                        gcm_release_hold_flush(PS3_FT_ORDER);
                        if(checked && (count!=1 || method!=0x50)){gcm_checked_ref_fail("malformed-reference",s_fifo_getoff);continue;}
                        if (checked &&
                            !(s_early_fifo_sync ? gcm_early_reference_receipt() : gcm_checked_backend_flush()))
                            gcm_checked_ref_fail(s_early_fifo_sync ? "early-reference-receipt" : "backend-completion", s_fifo_getoff);
                        else gcm_ref_push_at(g_rsx_last_reference, s_fifo_getoff);
                    }
                    if (m == 0x1A8u) {
                        u32 dma = vm_read32(dea);
                        s_report_dma = dma == 0xFEED0000u ? GCM_REPORT_DMA_LOCAL : dma;
                    }
                    if (m == 0x1800u) {
                        u32 argument=vm_read32(dea);
                        gcm_observer_event(s_fifo_getoff,"report",argument);
                        gcm_get_report(argument);
                    }
                } else
                    gcm_2d_method(subch, m, vm_read32(dea));
                }
            }
            s_fifo_getoff += 4 + count * 4;
            continue;
        }
        { static int _uw = 0; if (PS3_LOG_FIRST(_uw, 16) && getenv("RTT_DUMP"))
            fprintf(stderr, "[FIFOUW] unknown word 0x%08X at getoff 0x%X\n", w, s_fifo_getoff); }
        if (checked) { gcm_checked_ref_stand_down(s_fifo_getoff, w); checked = gcm_checked_ref_mode(); }
        s_fifo_getoff += 4;                    /* unknown word: skip */
    }
    gcm_observer_flush_zeros();

    /* Walker watchdog. Everything above recovers from a *recognised* stall --
     * a branch we cannot take, a park the title abandoned. A walker that stops
     * for any other reason simply freezes `get` for the rest of the run and
     * nothing renders again, and which of those happens is a race, so the same
     * boot renders one time in five. If `get` has not moved across several
     * passes while `put` is somewhere else, there is work the walker will
     * never reach: resynchronise to the write head. Same trade as the
     * unmapped-get path -- commands are lost, the FIFO lives. */
    /* The stuck-detector above only fires when `get` stops MOVING. A walker
     * going in circles moves plenty -- it just never arrives. Twisted Metal
     * and flOw both write one ring and their JUMPs lead to `put`; VF5 does
     * not. AMGL leaves libgcm's default ring at IO 0 parked on its own JUMP
     * loop and drives the RSX from a second buffer it mapped at IO 0xA00000,
     * so the walker circulates the default ring forever, `get` never reaches
     * `put`, the title's ring is never reclaimed, and AMGL prints "Command
     * Buffer Overflow" until it runs off the end of its own mapping.
     *
     * A drain that burns its ENTIRE word budget without arriving is that
     * signature: no legitimate frame leaves a million words pending, and a
     * genuine burst clears within a tick or two. Circling does not, so
     * require several passes in a row before following the write head.
     *
     * ponytail: consecutive-budget-burn is a heuristic, not a proof. The real
     * fix is knowing which buffer the RSX is bound to -- that needs the
     * SetQueueHandler / context-switch path modelled, not a walker rule. */
    { static int burned = 0, passes = -1;
      if (passes < 0) { const char* e = getenv("GCM_FIFO_CIRCLE_PASSES");
                        passes = e ? atoi(e) : 4; }
      if (passes && budget <= 0 && s_fifo_getoff != put) {
          if (++burned >= passes) {
              static int n = 0;
              if (PS3_LOG_FIRST(n, 8))
                  fprintf(stderr, "[cellGcmSys] FIFO walker circling (get=0x%08X, "
                          "put=0x%08X, full budget burned x%d) -- following the "
                          "write head\n", s_fifo_getoff, put, burned);
              /* What the walker circles in: the words at get, and where the
               * buffer it is in was jumped/called from (GCM_CIRCLE_DUMP=1). */
              if (n <= 3 && getenv("GCM_CIRCLE_DUMP"))
                  for (u32 t = 0; t < 8; t++) {
                      u32 q = (s_cf_i + t) % 8;
                      if (s_cf_w[q]) fprintf(stderr, "[circle-jump] at io=%08X w=%08X\n", s_cf_off[q], s_cf_w[q]);
                  }
              if (n <= 3 && getenv("GCM_CIRCLE_DUMP"))
                  for (int k = -8; k <= 24; k++) {
                      u32 io = s_fifo_getoff + (u32)(k * 4), ea = gcm_io2ea(io);
                      if (ea) fprintf(stderr, "[circle] %+3d io=%08X ea=%08X w=%08X\n", k, io, ea, vm_read32(ea));
                  }
              gcm_fifo_resync_why("circling", &s_fifo_getoff, put);
              burned = 0;
          }
      } else burned = 0; }

    /* A drain stopped on a semaphore acquire (GCM_SEMA_ACQUIRE) holds `get`
     * on purpose: that is the wait, not a stuck walker, and the acquire's own
     * bound (GCM_SEMA_ACQUIRE_MS) is what ends it. So is a self-JUMP park,
     * which GCM_PARK_GRACE_MS ends. This counter counts drain passes, not
     * time: both stop every pass at the same `get`, so it fired a few
     * milliseconds in and resynced to put. For a park that is before the
     * title has patched it into a JUMP to the commands it just wrote at the
     * ring start, and the resync dropped them: inFAMOUS 2 stopped presenting
     * for good that way in about one New Marais run in five ("stuck-get" at a
     * self-jump with no "jump-park" before it). */
    rsx_fifo_busy_pass_stopped(s_sema_blocked_pass ? RSX_FIFO_BUSY_STOP_SEMA :
                               producer_waiting ? RSX_FIFO_BUSY_STOP_WRITER :
                               (!s_park_pass && s_fifo_getoff == put) ? RSX_FIFO_BUSY_STOP_PUT :
                               RSX_FIFO_BUSY_STOP_OTHER);
    { static u32 last = 0xFFFFFFFFu; static int stuck = 0;
      if (s_sema_blocked_pass || s_park_pass || producer_waiting) {
          stuck = 0; last = s_fifo_getoff; s_sema_blocked_pass = 0; s_park_pass = 0; }
      else if (s_fifo_getoff == last && s_fifo_getoff != put) {
          if (++stuck >= 8) { gcm_fifo_dump_around(s_fifo_getoff);
                             gcm_fifo_resync_why("stuck-get", &s_fifo_getoff, put); stuck = 0; }
      } else { stuck = 0; last = s_fifo_getoff; } }

    /* Publish progress: get chases put; ref advances at most ONE queued fence
     * per tick (gcm_ref_push/gcm_ref_publish_one above) so every SET_REFERENCE
     * value stays observable to equality-waiters. The wrap recycle path polls
     * the drained EA. */
    if (s_lag_ea && s_lag_ea != 1u && s_lag_sampler && gcm_lag_in_window()) {
        static unsigned ln;
        if (ln++ < 600000u)
        {
            /* With PS3RECOMP_RSX_FIFO_BUSY=1 too: the walker's time in each
             * category so far (us), so the time between a release's put and
             * its consume can be split by what the walker was doing. */
            uint64_t tot[RSX_FIFO_BUSY_BUILTIN_COUNT];
            const int nt = rsx_fifo_busy_totals(tot, RSX_FIFO_BUSY_BUILTIN_COUNT);
            char cats[512]; int cl = 0; cats[0] = 0;
            for (int c = 0; c < nt && cl < (int)sizeof cats - 32; c++)
                cl += snprintf(cats + cl, sizeof cats - (size_t)cl, "%s%llu", c ? "," : " busy_us=",
                               (unsigned long long)(tot[c] / 1000u));
            fprintf(stderr, "[label-lag] t=%llu pass why=%s start=0x%08X end=0x%08X put=0x%08X%s\n",
                    (unsigned long long)ps3_critical_now_ns(), why, start_off, s_fifo_getoff, put, cats);
        }
    }
    if (gcm_drain_debug()) {
        static int n2 = 0;
        if (n2++ % s_drain_every == 0)
            fprintf(stderr, "[DRAINEND] %s: %08X -> %08X (%u bytes), put=%08X\n",
                    why, start_off, s_fifo_getoff, s_fifo_getoff - start_off, put);
    }
    /* Recycle the TITLE'S OWN command buffer when its callback will not.
     *
     * gCellGcmCurrentContext points at the title's context, not the one
     * cellGcmInit handed back: Virtua Fighter 5's is a 512 KB ring at EA
     * 0x4AE00000, and the buffer-full callback AMGL installs (0x006A8030) only
     * prints "[AMGL]:[ERROR] Command Buffer Overflow!" and returns 0 -- which
     * libgcm's gcmReserve reads as "retry", so the title writes straight past
     * `end` into unmapped memory and never renders again.
     *
     * Hardware never reaches that state because the ring is recycled once the
     * RSX has consumed it. Do the same here, on the title's context, and only
     * when it is provably safe: the walker has drained everything the title
     * submitted (get == put) and `current` is within one reserve of `end`.
     * A title whose own callback recycles never reaches that state, so this is
     * inert for every port that works today.
     *
     * ponytail: append the JUMP at `current` the way the SDK's own callback
     * does, rather than tracking a second copy of the ring's geometry. */
    if (s_gcm_ctx_out_ea && !checked && !producer_waiting) {
        u32 ctx = vm_read32(s_gcm_ctx_out_ea);
        u32 begin = ctx ? vm_read32(ctx + 0x0) : 0;
        u32 end   = ctx ? vm_read32(ctx + 0x4) : 0;
        u32 cur   = ctx ? vm_read32(ctx + 0x8) : 0;
        /* `get == put` -- a fully drained FIFO -- was too strict. It holds
         * while a title is only clearing, and stops holding the moment its SPU
         * work starts producing real command volume: the walker then always has
         * a backlog, the recycle never fires, and the ring overflows again.
         * That is exactly where Virtua Fighter 5 stalls once its "SPU Delegate"
         * group starts feeding the renderer.
         *
         * Hardware does not need a drained FIFO either -- only that the bytes
         * about to be overwritten have already been read. So require the walker
         * to be a margin PAST `begin` instead: the head of the ring is consumed,
         * which is the region the guest is about to write. */
        u32 io_begin_chk = begin ? gcm_ea2io(begin) : 0xFFFFFFFFu;
        int head_consumed =
            (io_begin_chk != 0xFFFFFFFFu) &&
            (s_fifo_getoff == put ||
             (s_fifo_getoff > io_begin_chk &&
              s_fifo_getoff - io_begin_chk >= GCM_RECYCLE_MARGIN));
        /* Already overrun. gcmReserve writes past `end` when its callback
         * declines to recycle (AMGL's only prints), and once the guest is out
         * there the walker follows into memory that is not the ring: `get`
         * stops advancing, head_consumed can never become true again, and the
         * title is wedged for good -- which is exactly where Virtua Fighter 5
         * stops, at the same flip every run however long it is left.
         *
         * There is nothing left to protect at that point. Recycling loses
         * whatever was written past the end; not recycling loses the rest of
         * the run. */
        /* A pass that stopped at a flip has a backlog on purpose (the next
         * frame), and teleporting `get` to `begin` would drop it -- fence
         * writes included, so the title then waits on a reference that never
         * comes (The Simpsons Arcade Game froze at its 4th recycle). The next
         * pass drains to `put` and recycles then. */
        if (!strcmp(why, "flip") && s_fifo_getoff != put) head_consumed = 0;
        /* Only once the title has been SEEN to overrun. Near `end` is also
         * where a title whose callback does recycle sits just before calling
         * it: Tornado Outbreak's steps its context through 64 KB segments of a
         * larger ring, and recycling under it from this thread rewound put/get
         * behind its callback's bookkeeping -- which then waited forever for a
         * GET that could not arrive. A callback that declines (AMGL's) always
         * overruns first, so the first overrun is recycled by the path above
         * and near-end recycling is enabled from then on. */
        static int s_title_overran = 0;
        if (s_fifo_recycle_waiting) head_consumed = 0;   /* its callback is recycling */
        else if (begin && end > begin && cur >= end) { head_consumed = 1; s_title_overran = 1; }
        if (begin && end > begin && cur >= begin && cur + GCM_RECYCLE_SLACK >= end
                && head_consumed && s_title_overran) {
            u32 io_begin = gcm_ea2io(begin);
            if (io_begin != 0xFFFFFFFFu) {
                u32 jmp_at = (cur + 4 <= end) ? cur : end - 4;
                vm_write32(jmp_at, 0x20000000u | io_begin);   /* JUMP -> begin */
                vm_write32(ctx + 0x8, begin);                 /* current = begin */
                vm_write32(GCM_CONTROL_GUEST_ADDR + 0, io_begin);  /* put */
                s_fifo_getoff = io_begin;                          /* get */
                put = io_begin;
                static int n = 0;
                if (PS3_LOG_FIRST(n, 8))
                    fprintf(stderr, "[cellGcmSys] recycled the title's own ring "
                            "(ctx=0x%08X begin=0x%08X end=0x%08X) -- its callback "
                            "does not%c", ctx, begin, end, 10);
            }
        }
    }

    g_gcm_fifo_drained_ea = gcm_io2ea(s_fifo_getoff);
    /* GCM_GET_EQ_PUT=1: publish `get` as having reached `put` rather than where
     * the walker actually is. A probe, not a fix -- it removes the back-pressure
     * a title uses to avoid overwriting commands the GPU has not read. It exists
     * to answer one question for a title that reports its ring full while the
     * walker says it is drained: is the title reading `get`, or something else?
     * If the overflow survives this, `get` is not what it consults. */
    vm_write32(GCM_CONTROL_GUEST_ADDR + 4, (gcm_get_eq_put() && !gcm_checked_ref_mode()) ? put : s_fifo_getoff);

    AcquireSRWLockExclusive(&s_ref_pub_lock);                           /* ref */
    gcm_ref_publish_one();
    ReleaseSRWLockExclusive(&s_ref_pub_lock);
}

/* FIFO command-buffer-full callback body. The title's inline gcmReserve calls
 * context->callback(context, count) (routed here via the synthetic OPD) when the
 * ring's `current` nears `end`. Real libgcm flushes, waits for the RSX `get` to
 * pass, then recycles `current` to `begin`. We mirror that: wait (bounded) for
 * the ticker drain to consume everything up to `current`, then reset current to
 * begin. Runs on the guest thread; the ticker owns all rendering, so we only
 * pointer-shuffle here (the drain's own wrap-detect handles s_get). Without this
 * the ring never recycles and the whole pipeline wedges once the FIFO wraps
 * (~200 frames at the 256KB default), which looked like a GPU/driver hang. */
static u32 gcm_ea2io(u32 ea)
{
    u32 page = ea >> 20;
    if (page >= 65536) return 0xFFFFFFFFu;
    u16 io_page = s_io_address_table[page];
    if (io_page == 0xFFFF) return 0xFFFFFFFFu;
    return ((u32)io_page << 20) | (ea & 0xFFFFFu);
}

void cellGcm_fifo_recycle(u32 ctx_ea)
{
    if (!ctx_ea) return;
    u32 begin   = vm_read32(ctx_ea + 0x0);
    u32 current = vm_read32(ctx_ea + 0x8);
    if (current <= begin) return;                       /* nothing to recycle */

    static int s_blinkdbg = -1;   /* per ring wrap: read once */
    if (s_blinkdbg < 0) s_blinkdbg = getenv("CELLMARK_BLINKDBG") ? 1 : 0;
    if (s_blinkdbg)
        printf("[RECYCLE] ring wrap: current=0x%08X -> begin=0x%08X\n", current, begin);

    static int s_recdbg = -1;
    if (s_recdbg < 0) s_recdbg = getenv("GCM_RECDBG") ? 1 : 0;
    if (s_recdbg)
        fprintf(stderr, "[REC>] tid=%lu begin=%08X cur=%08X put=%08X get=%08X drained=%08X\n",
                (unsigned long)GetCurrentThreadId(), begin, current,
                vm_read32(GCM_CONTROL_GUEST_ADDR + 0),
                vm_read32(GCM_CONTROL_GUEST_ADDR + 4),
                g_gcm_fifo_drained_ea);

    /* Do what the SDK's default command-buffer-full callback does: append a
     * JUMP-to-begin at the write head and move `put` to begin. The FIFO walker
     * consumes the tail, follows the jump, and idles at begin; then it's safe
     * for the guest to write from begin (that region was consumed long ago). */
    u32 io_begin = gcm_ea2io(begin);
    const u32 back_jumps0 = s_fifo_back_jumps;
    if (io_begin != 0xFFFFFFFFu) {
        vm_write32(current, 0x20000000u | io_begin);            /* JUMP begin  */
        /* The jump has to be in guest memory before `put` moves behind the
         * walker's `get`. Program order is not enough on arm64: the walker
         * may observe the new `put`, find `get` != `put`, and read the old
         * word at `current` before the jump lands there. */
        atomic_thread_fence(memory_order_release);
        vm_write32(GCM_CONTROL_GUEST_ADDR + 0, io_begin);        /* put = begin */
    }

    /* Wait (bounded ~2s) for the walker to consume the tail + take the jump so
     * no commands are lost; a stalled ticker degrades to dropped commands.
     * "Took the jump" is a backward JUMP counted after the one written above.
     * Comparing the drained EA with begin let the wait through at once when
     * the walker had not moved yet (drained starts at begin), and the title
     * then overwrote megabytes of commands the RSX had never read. */
    /* The bound is on the walker making no progress, not on the total wait: a
     * title that fills a 3 MB ring with hundreds of tiny frames at boot (God of
     * War HD) leaves a backlog the draw engine needs tens of seconds to execute,
     * and giving up after 2 s handed the title megabytes of commands to write
     * over. A walker that has stopped moving still ends the wait after 2 s, and
     * 60 s caps the whole thing. */
    int spins = 0, idle = 0;
    u32 last_get = s_fifo_getoff;
    s_fifo_recycle_waiting = 1;
    while (io_begin != 0xFFFFFFFFu && s_fifo_back_jumps == back_jumps0 &&
           idle < 2000 && spins < 60000) {
        Sleep(1); spins++;
        if (s_fifo_getoff != last_get) { last_get = s_fifo_getoff; idle = 0; }
        else idle++;
        if (s_recdbg && spins % 1000 == 0)
            fprintf(stderr, "[REC~] %d ms: walker get=%08X put=%08X back_jumps=%u\n",
                    spins, s_fifo_getoff, vm_read32(GCM_CONTROL_GUEST_ADDR + 0),
                    s_fifo_back_jumps);
    }
    if (s_fifo_back_jumps == back_jumps0 && io_begin != 0xFFFFFFFFu) {
        static int warned = 0;
        if (PS3_LOG_FIRST(warned, 4))
            printf("[cellGcmSys] fifo recycle: drain stalled (drained=0x%08X begin=0x%08X, %d ms)\n",
                   g_gcm_fifo_drained_ea, begin, spins);
    }

    vm_write32(ctx_ea + 0x8, begin);                    /* recycle ring to base */
    s_fifo_recycle_waiting = 0;                          /* current no longer reads end */

    if (s_recdbg)
        fprintf(stderr, "[REC<] tid=%lu cur-now=%08X put=%08X get=%08X drained=%08X spins=%d\n",
                (unsigned long)GetCurrentThreadId(), vm_read32(ctx_ea + 0x8),
                vm_read32(GCM_CONTROL_GUEST_ADDR + 0),
                vm_read32(GCM_CONTROL_GUEST_ADDR + 4),
                g_gcm_fifo_drained_ea, spins);
}

/* A host that brings its backend up on another thread -- a frame clock that
 * opens the window while the title boots -- can register the draw engine after
 * the title has already called cellGcmSetDisplayBuffer. The engine then knows
 * no scanout, and every flip presents whatever surface happens to be bound:
 * Twisted Metal on Linux showed an offscreen target instead of its composited
 * display buffer. rsx_draw_engine_init calls this to catch up. */
void cellGcm_replay_display_buffers_to_engine(void)
{
    for (u32 i = 0; i < CELL_GCM_MAX_DISPLAY_BUFFER_NUM; i++)
        if (s_display_buffer_set[i])
            rsx_draw_engine_set_display_buffer(i, 0, s_display_buffers[i].offset,
                                               s_display_buffers[i].pitch,
                                               s_display_buffers[i].width,
                                               s_display_buffers[i].height);
}

/* NID: 0xDC09357E */
s32 cellGcmSetDisplayBuffer(u32 bufferId, u32 offset, u32 pitch,
                            u32 width, u32 height)
{
    printf("[cellGcmSys] SetDisplayBuffer(id=%u, offset=0x%X, pitch=%u, %ux%u)\n",
           bufferId, offset, pitch, width, height);

    if (bufferId >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM)
        return CELL_GCM_ERROR_INVALID_VALUE;

    s_display_buffers[bufferId].offset = offset;
    s_display_buffers[bufferId].pitch  = pitch;
    s_display_buffers[bufferId].width  = width;
    s_display_buffers[bufferId].height = height;
    s_display_buffer_set[bufferId] = 1;

    /* Tell the live engine too, or it has no registered scanout to present and
     * falls back to whatever surface happens to be current. Display buffers are
     * always in RSX local memory (location 0). */
    if (rsx_live_draw_enabled())
        rsx_live_draw_set_display_buffer(bufferId, 0, offset, pitch, width, height);
    if (rsx_draw_engine_enabled())
        rsx_draw_engine_set_display_buffer(bufferId, 0, offset, pitch, width, height);

    return CELL_OK;
}

/* Backend query (not a guest API): is this raw RSX offset a registered
 * display buffer? Used to split display draws (-> backbuffer) from
 * offscreen render-to-texture passes. */
int cellGcmOffsetIsDisplay(u32 offset)
{
    for (int i = 0; i < CELL_GCM_MAX_DISPLAY_BUFFER_NUM; i++)
        if (s_display_buffer_set[i] && s_display_buffers[i].offset == offset)
            return 1;
    return 0;
}

/* NID: 0xEAA52F23 */
/* How many display buffers the title has actually registered. cellResc needs
 * it to know how far to rotate its flip target; nothing else about the set is
 * anyone else's business, so this stays a count rather than exposing the array. */
u32 cellGcm_display_buffer_count(void)
{
    u32 n = 0;
    for (u32 i = 0; i < CELL_GCM_MAX_DISPLAY_BUFFER_NUM; i++)
        if (s_display_buffer_set[i]) n++;
    return n;
}

static s32 gcm_flip_request(u32 bufferId, int in_fifo)
{
    if(gcm_reports_live()&&!gcm_reports_dependency())return CELL_GCM_ERROR_FAILURE;
    /* GCM_FLIPCOUNT=1: every flip, with a timestamp. FLIP_DBG caps at 20 lines,
     * which answers "did it ever flip?" and not "is it still flipping, and how
     * fast?" -- the question that matters when a title stops appearing on
     * screen. Virtua Fighter 5 does not use the in-FIFO 0xFEADxxxx flip word at
     * all (that counter stays at zero for the whole run); it flips through
     * cellGcmSetFlip, so this is where its frame rate actually is. */
    { static int dbg = -1;
      if (dbg < 0) dbg = getenv("GCM_FLIPCOUNT") ? 1 : 0;
      if (dbg) {
          extern unsigned long long ps3_ms_now(void);
          static unsigned long long n = 0, t0 = 0;
          unsigned long long now = ps3_ms_now();
          if (!t0) t0 = now;
          ++n;
          if (n <= 400ull || (n % 10ull) == 0)
              fprintf(stderr, "[flip] %llu at %llu ms%c", n, now - t0, 10);
      } }

    /* GCM_FLIP_BT=<n>: dump the flipping thread's guest stack for the flips
     * around n. When a title renders correctly for a while and then stops
     * submitting -- no error, no unresolved import, no overflow -- the only
     * thing separating the last good frame from the first missing one is what
     * the render path was doing on each. This is the window onto that. */
    { static long long at = -2;
      if (at == -2) { const char* e = getenv("GCM_FLIP_BT"); at = e ? atoll(e) : -1; }
      if (at >= 0) {
          static unsigned long long m = 0;
          ++m;
          if ((long long)m >= at - 5 && (long long)m <= at + 5) {
              extern PPU_THREAD_LOCAL ppu_context* g_active_ctx;
              extern void ppu_dump_guest_stack(ppu_context*, const char*);
              if (g_active_ctx) {
                  char tag[48];
                  snprintf(tag, sizeof tag, "flip#%llu", m);
                  ppu_dump_guest_stack(g_active_ctx, tag);
                  { extern void ppu_dump_bctrl_ring(uint32_t, const char*);
                    ppu_dump_bctrl_ring((uint32_t)g_active_ctx->thread_id, tag); }
              }
          }
      } }

    { static int _n=0; if (gcm_flip_dbg() && PS3_LOG_FIRST(_n, 20))
        fprintf(stderr, "[FLIP] SetFlipCommand(buf=%u) set=%d\n",
                bufferId, bufferId < CELL_GCM_MAX_DISPLAY_BUFFER_NUM ? s_display_buffer_set[bufferId] : -1); }
    if (bufferId >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM)
        return CELL_GCM_ERROR_INVALID_VALUE;

    if (!s_display_buffer_set[bufferId])
        return CELL_GCM_ERROR_INVALID_VALUE;


    /* in_fifo: the flip sits in the command stream as a GCM_FLIP_MARKER, and
     * the drain does this half when it reaches it (see the 0xFEAD case). */
    if (!in_fifo) {
        gcm_set_current_display_buffer(bufferId);
        gcm_flip_receipt_publish(&s_flip_receipts,bufferId,1); /* present before next drain */
        s_flip_direct_pending = 1;
    }
    /* Flip requested but not yet shown: a subsequent cellGcmSetWaitFlip blocks
     * until the present thread's cellGcmTickFlip marks it done (vsync). */
    FLIP_LOCK();
    s_flip_status = CELL_GCM_FLIP_STATUS_WAITING;
    s_flip_req_seq++;
    FLIP_UNLOCK();
    s_last_flip_time = get_timestamp_ns();
    if (PS3_FT_ON()) { const uint64_t t = ps3_ft_now();
                       ps3_ft_span(PS3_FT_FLIP_REQ, 0, bufferId, (uint32_t)in_fifo, t, t); }

    /* Invoke via OPD resolution, not a raw call into guest code.
     *
     * On hardware this callback fires when the flip COMPLETES, at vsync --
     * which is what cellGcmTickFlip does. Calling it again here, at request
     * time, is a compatibility wart: some titles need the early edge, but a
     * title that issues its first flip while still initialising then runs its
     * handler against half-built state. Tokyo Jungle faults that way, in
     * func_001F2D3C, dereferencing a singleton it has not constructed yet.
     * GCM_FLIPCB_ONTICK=1 leaves the callback to the tick alone. */
    if (s_flip_handler_opd && g_ps3_guest_caller && !gcm_flipcb_on_tick_only())
        g_ps3_guest_caller(s_flip_handler_opd, 0, 0, 0, 0, 0, 0, 0, 0);  /* head 0 = primary display */

    return CELL_OK;
}

s32 cellGcmSetFlipCommand(u32 bufferId) { return gcm_flip_request(bufferId, 0); }

/* The real _cellGcmSetFlipCommand appends the flip to the command buffer, so
 * the RSX flips once it has executed everything queued before it. Firing it
 * at call time instead presented whatever the drain had reached by then --
 * and the title has not even flushed its frame's tail yet: The Simpsons Arcade
 * Game calls it with ctx->current ~2.4 KB past put, so frames showed without
 * their last draws (a dialog, a dimming overlay) for one flip. Write a marker
 * at ctx->current instead; the drain stops at it and fires the flip there,
 * exactly as it does for the 0xFEAD words a statically-linked libgcm emits.
 * Returns 0 when there is no room or ctx is not a mapped command buffer. */
static int gcm_flip_into_fifo(u32 ctx, u32 bufferId)
{
    if (!ctx || bufferId >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM ||
        !s_display_buffer_set[bufferId]) return 0;
    const u32 end = vm_read32(ctx + 4), cur = vm_read32(ctx + 8);
    /* Never near the end: those bytes are the title's reserve before its
     * ring wraps, and the recycle above keys on them. */
    if (cur + 8 + GCM_RECYCLE_SLACK > end || gcm_ea2io(cur) == 0xFFFFFFFFu) return 0;
    vm_write32(cur, GCM_FLIP_MARKER | bufferId);
    s_fifo_flips_queued++;
    /* Wrap here, on the guest thread, once the ring is nearly used -- what the
     * SDK's buffer-full callback does. Otherwise the drain thread recycles it
     * (see "recycled the title's own ring"), rewriting ctx->current and put
     * while the guest may be between advancing current and flushing: put
     * then lands on begin, the guest's closing fence is never executed, and
     * it spins on `ref` for good. Safe when the walker has left the head of
     * the ring well behind, which is the region the guest writes next.
     *
     * Only for a ring the runtime owns, i.e. one whose buffer-full callback is
     * still the runtime's (cellGcmSetupContext installs it). A title with its
     * own callback manages its own buffers, and its context need not be a ring
     * at all: Killzone 3 flips on a 0x30000-byte draw context whose `end`
     * moves down as it allocates from the top, so it always looks nearly full.
     * Rewinding it to `begin` in mid-frame cut the frame short, dropping the
     * fence release in its tail, and the title then waited for it forever. */
    const u32 begin = vm_read32(ctx), io_begin = gcm_ea2io(begin);
    const u32 cb_opd = vm_read32(ctx + 0xC);
    const int runtime_ring = cb_opd && vm_read32(cb_opd) == GCM_FIFO_CALLBACK_SENTINEL_EA;
    const u32 io_last = end > begin ? gcm_ea2io(end - 1) : 0xFFFFFFFFu;
    /* A title can switch this context to another segment before GET leaves
     * the previous one. A numerically higher GET outside this ring proves
     * nothing about consumption of its head. Do not rewind that new segment
     * or the closing SET_REFERENCE can be written behind the consumer. */
    if (runtime_ring && end - (cur + 4) < GCM_FLIP_WRAP_BYTES && io_begin != 0xFFFFFFFFu &&
        io_last != 0xFFFFFFFFu && io_last >= io_begin && cur >= begin &&
        (uint64_t)s_fifo_getoff >= (uint64_t)io_begin + GCM_RECYCLE_MARGIN &&
        (uint64_t)s_fifo_getoff <= io_last) {
        vm_write32(cur + 4, 0x20000000u | io_begin);   /* JUMP -> begin */
        vm_write32(ctx + 8, begin);
        return 1;
    }
    vm_write32(ctx + 8, cur + 4);
    return 1;
}

/* cellGcmSetFlip(context, buffer_id) — immediate flip request. PSL1GHT's
 * gcmSetFlip import (NID 0xDC09357E) lands here; without it vkcube's flip was
 * a no-op, GetFlipStatus never cleared, and init timed out into exit(-1). */
s32 cellGcmSetFlip(void* context, u32 bufferId)
{
    (void)context;   /* command context — flip is immediate in HLE */
    return cellGcmSetFlipCommand(bufferId);
}

/* NID: 0xD01B570F */
static s32 cellGcmSetFlipCommandWithWaitLabel_consumer_body(u32 bufferId, u32 labelIndex, u32 labelValue);
s32 cellGcmSetFlipCommandWithWaitLabel(u32 bufferId, u32 labelIndex, u32 labelValue)
{
    if(!s_deferred_reports)return cellGcmSetFlipCommandWithWaitLabel_consumer_body(bufferId, labelIndex, labelValue);
    cellGcm_rsx_consumer_begin();
    s32 result=CELL_GCM_ERROR_FAILURE;
    if(gcm_reports_sync_barrier())result=cellGcmSetFlipCommandWithWaitLabel_consumer_body(bufferId, labelIndex, labelValue);
    else fprintf(stderr,"[deferred reports] rejected cellGcmSetFlipCommandWithWaitLabel after failure\n");
    cellGcm_rsx_consumer_end();return result;
}
static s32 cellGcmSetFlipCommandWithWaitLabel_consumer_body(u32 bufferId, u32 labelIndex, u32 labelValue)
{
    if (labelIndex >= CELL_GCM_MAX_LABEL_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    /* Wait until the label reaches the expected value (instant in HLE). Labels
     * live in guest memory (see cellGcmGetLabelAddress) so the game can poll. */
    vm_write32(GCM_LABEL_GUEST_BASE + labelIndex * GCM_LABEL_STRIDE, labelValue);

    return cellGcmSetFlipCommand(bufferId);
}

/* NID: 0xA2478CA3 */
s32 cellGcmSetPrepareFlip(void* ctx, u32 bufferId)
{
    (void)ctx;  /* command buffer context -- not used in HLE */

    if (bufferId >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM)
        return CELL_GCM_ERROR_INVALID_VALUE;

    if (!s_display_buffer_set[bufferId])
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] SetPrepareFlip(bufferId=%u)\n", bufferId);

    gcm_set_current_display_buffer(bufferId);
    s_flip_status = CELL_GCM_FLIP_STATUS_DONE;
    gcm_flip_receipt_publish(&s_flip_receipts,bufferId,0);
    s_last_flip_time = get_timestamp_ns();

    /* Invoke the guest flip handler via OPD resolution -- s_flip_handler holds
     * the raw guest OPD (e.g. 0x530D70); calling it as a host function pointer
     * jumps into guest code and crashes. See cellGcmSetFlipCommand for why
     * GCM_FLIPCB_ONTICK exists. */
    if (s_flip_handler_opd && g_ps3_guest_caller && !gcm_flipcb_on_tick_only())
        g_ps3_guest_caller(s_flip_handler_opd, 0, 0, 0, 0, 0, 0, 0, 0);

    return CELL_OK;
}

/* NID: 0x1BFAB6EE */
CellGcmDisplayInfo* cellGcmGetDisplayBufferByFlipIndex(u32 index)
{
    u32 id = index % CELL_GCM_MAX_DISPLAY_BUFFER_NUM;
    return &s_display_buffers[id];
}

/* NID: 0x8BADE8BE */
u32 cellGcmGetCurrentDisplayBufferId(void)
{
    return s_current_display_buffer_id;
}

/* NID: 0xD9B7653E */
void cellGcmSetFlipHandler(CellGcmFlipHandler handler)
{
    /* `handler` is a guest OPD address — store as such and remember
     * the legacy host-typed value too for any callers still using
     * the old API style. Real dispatch goes through
     * cellGcmDispatchVBlank()/DispatchFlip() via g_ps3_guest_caller. */
    printf("[cellGcmSys] SetFlipHandler(opd=0x%08X)\n", (unsigned)(size_t)handler);
    s_flip_handler_opd = (u32)(size_t)handler;
    s_flip_handler = handler;
    { u32 c = s_flip_handler_opd ? vm_read32(s_flip_handler_opd) : 0; if (c) s_flip_handler_code = c; }
    gcm_update_handler_mask();
}

/* NID: 0xA547ADDE */
void cellGcmSetVBlankHandler(CellGcmVBlankHandler handler)
{
    printf("[cellGcmSys] SetVBlankHandler(opd=0x%08X)\n", (unsigned)(size_t)handler);
    s_vblank_handler_opd = (u32)(size_t)handler;
    s_vblank_handler = handler;
    { u32 c = s_vblank_handler_opd ? vm_read32(s_vblank_handler_opd) : 0; if (c) s_vblank_handler_code = c; }
    gcm_update_handler_mask();
}

/* NID: 0xF9BFCDA3 */
void cellGcmSetSecondVHandler(CellGcmSecondVHandler handler)
{
    printf("[cellGcmSys] SetSecondVHandler(opd=0x%08X)\n", (unsigned)(size_t)handler);
    s_second_v_handler_opd = (u32)(size_t)handler;
    s_second_v_handler = handler;
}

/* NID: 0x0B4B62D5 */
void cellGcmSetUserHandler(CellGcmUserHandler handler)
{
    printf("[cellGcmSys] SetUserHandler(opd=0x%08X)\n", (unsigned)(size_t)handler);
    s_user_handler_opd = (u32)(size_t)handler;
    s_user_handler = handler;
    gcm_update_handler_mask();
}

/* NID: 0x21AC3697 */
u64 cellGcmGetLastFlipTime(void)
{
    return s_last_flip_time;
}

/* ---------------------------------------------------------------------------
 * Address translation / IO mapping
 * -----------------------------------------------------------------------*/

/* NID: 0x0E6B0DFF */
/* Mirror the host tables into the guest window the title will index. */
static void gcm_publish_offset_tables(void)
{
    for (u32 i = 0; i < GCM_OFFSET_TABLE_PAGES; i++) {
        vm_write16(GCM_OFFSET_TABLE_IO_ADDR + i * 2, s_io_address_table[i]);
        vm_write16(GCM_OFFSET_TABLE_EA_ADDR + i * 2, s_ea_address_table[i]);
    }
}

s32 cellGcmGetOffsetTable(CellGcmOffsetTable* table)
{
    u32 ea = (u32)(uintptr_t)table;
    if (!ea)
        return CELL_GCM_ERROR_INVALID_VALUE;

    gcm_publish_offset_tables();

    /* The guest struct is two 4-byte EAs, not two host pointers. */
    vm_write32(ea + 0, GCM_OFFSET_TABLE_IO_ADDR);
    vm_write32(ea + 4, GCM_OFFSET_TABLE_EA_ADDR);
    return CELL_OK;
}

/* NID: 0xDB769B32 */
static u32 gcm_io_alloc(u32 size);   /* defined below */

s32 cellGcmAddressToOffset(u32 address, u32* offset)
{
    /* `offset` is a GUEST address; write big-endian via vm_write32. */
    uint32_t off_ea = (uint32_t)(uintptr_t)offset;
    if (!off_ea)
        return CELL_GCM_ERROR_INVALID_VALUE;
    /* A2O_DBG=<N>: the EA->offset conversions a title asks for. A texture bound
     * at an offset nothing ever writes usually means the offset came from an EA
     * in a space we classified wrongly, and that is only visible here. */
    { static int cap = -1, k = 0;
      if (cap < 0) { const char* e = getenv("A2O_DBG"); cap = e ? atoi(e) : 0; }
      if (cap && k < cap) { k++;
        u32 nz = 0;
        for (u32 i = 0; i < 0x400u; i += 13) if (vm_base && vm_base[address + i]) nz++;
        printf("[A2O] ea=0x%08X  (first 1KB nonzero=%u/79)\n", address, nz); } }

    /* Local memory: offset = address - localBase. Record the offset page as
     * LOCAL-derived so cellGcmResolveOffset can disambiguate it from an IO
     * (main-memory) offset with the same page number -- the two offset spaces
     * overlap, and a title with a large IO region (gcm/cube: 16MB) otherwise
     * gets its VRAM vertex/texture/FP reads resolved into the empty command
     * buffer. */
    if (address >= s_config.localAddress &&
        address < s_config.localAddress + s_config.localSize) {
        u32 loff = address - s_config.localAddress;
        if ((loff >> 20) < sizeof(s_local_offset_page)) s_local_offset_page[loff >> 20] = 1;
        vm_write32(off_ea, loff);
        return CELL_OK;
    }

    /* IO-mapped main memory: consult offset table */
    u32 page = address >> 20;
    if (page < 65536 && s_io_address_table[page] != 0xFFFF) {
        u32 io_page = s_io_address_table[page];
        vm_write32(off_ea, (io_page << 20) | (address & 0xFFFFF));
        return CELL_OK;
    }

    /* Legacy fallback for initial IO region */
    if (s_config.ioAddress != 0 && address >= s_config.ioAddress &&
        address < s_config.ioAddress + s_config.ioSize) {
        vm_write32(off_ea, address - s_config.ioAddress);
        return CELL_OK;
    }

    /* Auto-map unmapped main memory. On real hardware PSL1GHT pre-maps its
     * whole RSX heap in gcmInitBody, so its libraries never call MapMainMemory
     * before handing an EA to the RSX (Tiny3D's command ring lives in an
     * sys_mmapper region). Mirror that by mapping the 1MB page on first use.
     *
     * The bound used to be a flat `< 0x40000000`, which is not a description of
     * anything -- RSX local memory is already handled at the top of this
     * function against its real base, and the raw-SPU window at 0x30000000 sits
     * *below* the old bound, so it was not keeping that out either. What it did
     * do was exclude titles whose RSX-visible heap lives high: Virtua Fighter 5
     * maps 0x4A900000..0x4B400000 and then hands us 0x4B400040, which fell past
     * 0x40000000, skipped the auto-map, and failed -- 976 times a boot, leaving
     * the title with no offsets to draw with (20 draws in five minutes).
     *
     * So the test is now what it always meant: anything below RSX local memory
     * is main memory. Local is checked first and returns above, so reaching
     * here with an address under localAddress means an unmapped main-memory
     * page, which is exactly the case this fallback exists for. */
    /* NULL is not a buffer. Auto-mapping it costs an IO page and, worse, hands
     * the title a real-looking offset for guest address 0 -- so an EA the title
     * computed as NULL (a failed allocation, an out-param it never filled)
     * silently becomes a valid RSX offset instead of an error it could notice.
     * The Orange Box's chooser asks for exactly this, and the page it burned was
     * the one the following cellGcmMapMainMemory would otherwise have taken. */
    if (address < 0x100000u) {
        printf("[cellGcmSys] AddressToOffset REFUSED: ea 0x%08X is not a mappable "
               "address (page 0)\n", address);
        vm_write32(off_ea, 0);
        return CELL_GCM_ERROR_INVALID_VALUE;
    }

    u32 auto_map_limit = s_config.localAddress ? s_config.localAddress : 0x40000000u;
    if (address < auto_map_limit && s_gcm_initialized) {
        cellGcm_rsx_consumer_begin();
        if(!gcm_reports_sync_barrier()){cellGcm_rsx_consumer_end();return CELL_GCM_ERROR_FAILURE;}
        u32 ea_page = address & ~0xFFFFFu;
        u32 io      = gcm_io_alloc(0x100000u);
        if (io == 0xFFFFFFFFu) {
            printf("[cellGcmSys] AddressToOffset: no free IO page to auto-map ea 0x%08X\n", address);
            vm_write32(off_ea, 0);
            cellGcm_rsx_consumer_end();return CELL_GCM_ERROR_FAILURE;
        }
        populate_offset_table(ea_page, io, 0x100000u);
        /* Record it in the mapping list too, not just the offset table.
         *
         * These are two different structures answering two different questions,
         * and only the offset table was being filled in. The FIFO walker
         * resolves io -> ea through the MAPPING LIST (find_io_mapping_by_io),
         * so an auto-mapped range was invisible to it: a JUMP into one reported
         * "no IO mapping", the walker resynced straight to put, and every fence
         * in the skipped range was lost -- which strands a title spinning on
         * ctrl->ref with no way to see why. Both paths have to agree about what
         * is mapped. */
        IoMapping* m = find_free_mapping();
        if (m) {
            m->ea = ea_page; m->io = io; m->size = 0x100000u; m->active = 1;
            s_io_mapping_count++;
        } else {
            printf("[cellGcmSys] WARNING: auto-map has no free IO mapping slot; "
                   "the FIFO will not be able to walk io 0x%08X\n", io);
        }
        printf("[cellGcmSys] AddressToOffset: auto-mapped ea 0x%08X -> io 0x%08X\n",
               ea_page, io);
        vm_write32(off_ea, io | (address & 0xFFFFFu));
        cellGcm_rsx_consumer_end();return CELL_OK;
    }

    printf("[cellGcmSys] WARNING: AddressToOffset failed for 0x%08X\n", address);
    vm_write32(off_ea, 0);
    { static int _d = -1; if (_d < 0) _d = getenv("A2O_FAILDBG") ? 1 : 0;
      if (_d) { static int _n = 0; if (PS3_LOG_FIRST(_n, 12))
          fprintf(stderr, "[A2O] FAILED ea=0x%08X (not in local or IO space)%c",
                  address, 10); } }
    return CELL_GCM_ERROR_FAILURE;
}

/* IO-offset space allocator for main-memory mappings. It never hands out a
 * page that is mapped, the Init command-buffer region included: handing out io
 * 0 (the old s_local_mem_allocated bump, which begins at 0) remapped the FIFO's
 * own io page -- demosaic's cellGcmMapMainMemory(sys heap) got offset 0,
 * io2ea(0) then resolved into its heap (all zeros) and the RSX walker consumed
 * every frame's commands as no-ops (no draws, label fence never written, guest
 * waited forever). */
/* First fit over the IO -> EA table: the lowest run of 1MB IO pages that no
 * mapping holds. A bump pointer kept across cellGcmInit (Init wipes the tables
 * and claims io 0..ioSize itself) handed a later map IO pages inside the Init
 * window: a title that maps 2MB before Init left the pointer at 0x300000, and
 * its next map took io 0x300000 onwards, on top of the window. Command buffers
 * in that part of its IO heap then resolved into the other mapping, the FIFO
 * walker read zeros and resynced, and a frame's commands were lost. Searching
 * the table cannot hand out a page that is in use.
 * Returns 0xFFFFFFFF when no run is free. */
#define GCM_IO_PAGES 256u   /* the RSX's 256MB IO window (cellGcmGetMaxIoMapSize) */
static u32 gcm_io_alloc(u32 size)
{
    const u32 need = (size + 0xFFFFFu) >> 20;
    u32 run = 0;
    for (u32 p = 1; p < GCM_IO_PAGES && need; p++) {   /* io 0 is the FIFO's own page */
        run = (s_ea_address_table[p] == 0xFFFF) ? run + 1 : 0;
        if (run == need) return (p + 1 - need) << 20;
    }
    return 0xFFFFFFFFu;
}

/* NID: 0x2A6FBA9C */
static s32 cellGcmMapMainMemory_consumer_body(u32 ea, u32 size, u32* offset);
s32 cellGcmMapMainMemory(u32 ea, u32 size, u32* offset)
{
    if(!s_deferred_reports)return cellGcmMapMainMemory_consumer_body(ea, size, offset);
    cellGcm_rsx_consumer_begin();
    s32 result=CELL_GCM_ERROR_FAILURE;
    if(gcm_reports_sync_barrier())result=cellGcmMapMainMemory_consumer_body(ea, size, offset);
    else fprintf(stderr,"[deferred reports] rejected cellGcmMapMainMemory after failure\n");
    cellGcm_rsx_consumer_end();return result;
}
static s32 gcm_map_main_host_core(u32 ea, u32 size, u32* offset, int bounded)
{
    /* Log the REQUEST before validating it. Every rejection below used to
     * happen before the only printf in this function, so a title whose
     * mapping we refused looked -- in the log -- like a title that never asked.
     * Virtua Fighter 5 then fails cellGcmAddressToOffset ~976 times a boot for
     * addresses immediately past the region it did get, draws 20 times instead
     * of thousands, and never flips; the refusal that would explain it was
     * invisible. Same lesson as the savedata early returns. */
    printf("[cellGcmSys] MapMainMemory(ea=0x%08X, size=0x%X)\n", ea, size);

    if (!offset) {
        printf("[cellGcmSys] MapMainMemory REFUSED: offset out-param is NULL\n");
        return CELL_GCM_ERROR_INVALID_VALUE;
    }
    /* Size and EA must both be 1MB aligned. */
    if (size == 0 || (size & 0xFFFFF) != 0) {
        printf("[cellGcmSys] MapMainMemory REFUSED: size 0x%X is not a non-zero multiple of 1MB\n", size);
        return CELL_GCM_ERROR_INVALID_ALIGNMENT;
    }
    if ((ea & 0xFFFFF) != 0) {
        printf("[cellGcmSys] MapMainMemory REFUSED: ea 0x%08X is not 1MB aligned\n", ea);
        return CELL_GCM_ERROR_INVALID_ALIGNMENT;
    }

    /* Before cellGcmInit there is no IO page table to map into (the reference
     * emulator returns NO_IO_PAGE_TABLE here too). Accepting the map only for
     * Init to wipe it left the title holding an offset that Init then gave to
     * its own window. */
    if (!s_gcm_initialized) {
        printf("[cellGcmSys] MapMainMemory REFUSED: cellGcmInit has not run (no IO page table)\n");
        return CELL_GCM_ERROR_NO_IO_PAGE_TABLE;
    }

    if(native_io_overlap(ea,0,size,1,0))return CELL_GCM_ERROR_ADDRESS_OVERWRAP;
    /* A free slot first, then the IO region: allocating the region before
     * the slot check leaked IO space on every refused call. */
    IoMapping* mapping = find_free_mapping();
    if (!mapping) {
        printf("[cellGcmSys] WARNING: no free IO mapping slots\n");
        return CELL_GCM_ERROR_FAILURE;
    }

    if(bounded){
        if(!ea||(u64)ea+size>UINT64_C(0x100000000))return CELL_GCM_ERROR_INVALID_VALUE;
        if(s_io_map_reserved>0x10000000u)return CELL_GCM_ERROR_FAILURE;
        for(int i=0;i<CELL_GCM_MAX_IO_MAPPINGS;++i){const IoMapping* m=&s_io_mappings[i];
            if(m->active&&(u64)ea<(u64)m->ea+m->size&&(u64)m->ea<(u64)ea+size)return CELL_GCM_ERROR_ADDRESS_OVERWRAP;}
    }
    u32 io_offset = gcm_io_alloc(size);
    if (io_offset == 0xFFFFFFFFu) {
        printf("[cellGcmSys] MapMainMemory REFUSED: no free run of 0x%X bytes of IO space\n", size);
        return CELL_GCM_ERROR_NO_IO_PAGE_TABLE;
    }
    /* Owned native mappings stay below the IO space the title reserved. */
    if(bounded&&(u64)io_offset+size>0x10000000u-s_io_map_reserved)return CELL_GCM_ERROR_FAILURE;
    printf("[cellGcmSys] MapMainMemory -> io 0x%08X\n", io_offset);

    mapping->ea     = ea;
    mapping->io     = io_offset;
    mapping->size   = size;
    mapping->active = 1;
    s_io_mapping_count++;

    populate_offset_table(ea, io_offset, size);

    *offset=io_offset; /* true host out-param; guest adapter translates below */
    return CELL_OK;
}
static s32 cellGcmMapMainMemory_consumer_body(u32 ea, u32 size, u32* offset)
{
    if(!offset)return CELL_GCM_ERROR_INVALID_VALUE;
    u32 io=0;s32 rc=gcm_map_main_host_core(ea,size,&io,0);
    if(rc==CELL_OK)vm_write32((u32)(uintptr_t)offset,io);
    return rc;
}

/* NID: 0x5A41C10F */
static s32 cellGcmMapEaIoAddress_consumer_body(u32 ea, u32 io, u32 size);
s32 cellGcmMapEaIoAddress(u32 ea, u32 io, u32 size)
{
    if(!s_deferred_reports)return cellGcmMapEaIoAddress_consumer_body(ea, io, size);
    cellGcm_rsx_consumer_begin();
    s32 result=CELL_GCM_ERROR_FAILURE;
    if(gcm_reports_sync_barrier())result=cellGcmMapEaIoAddress_consumer_body(ea, io, size);
    else fprintf(stderr,"[deferred reports] rejected cellGcmMapEaIoAddress after failure\n");
    cellGcm_rsx_consumer_end();return result;
}
static s32 cellGcmMapEaIoAddress_consumer_body(u32 ea, u32 io, u32 size)
{
    if(native_io_overlap(ea,io,size,1,1))return CELL_GCM_ERROR_ADDRESS_OVERWRAP;
    /* Logged before validation, and every failure path named -- same reason as
     * cellGcmMapMainMemory above. Two of these returned silently AFTER the log
     * line as well, so even a call that got that far could vanish. */
    printf("[cellGcmSys] MapEaIoAddress(ea=0x%08X, io=0x%08X, size=0x%X)\n", ea, io, size);

    if ((ea & 0xFFFFF) != 0 || (io & 0xFFFFF) != 0) {
        printf("[cellGcmSys] MapEaIoAddress REFUSED: ea 0x%08X / io 0x%08X not 1MB aligned\n", ea, io);
        return CELL_GCM_ERROR_INVALID_ALIGNMENT;
    }
    if (size == 0 || (size & 0xFFFFF) != 0) {
        printf("[cellGcmSys] MapEaIoAddress REFUSED: size 0x%X is not a non-zero multiple of 1MB\n", size);
        return CELL_GCM_ERROR_INVALID_ALIGNMENT;
    }
    if (find_mapping_by_ea(ea) != NULL) {
        printf("[cellGcmSys] MapEaIoAddress REFUSED: ea 0x%08X is already mapped\n", ea);
        return CELL_GCM_ERROR_ADDRESS_OVERWRAP;
    }

    IoMapping* mapping = find_free_mapping();
    if (!mapping) {
        printf("[cellGcmSys] MapEaIoAddress REFUSED: no free IO mapping slots\n");
        return CELL_GCM_ERROR_FAILURE;
    }

    mapping->ea     = ea;
    mapping->io     = io;
    mapping->size   = size;
    mapping->active = 1;
    s_io_mapping_count++;

    populate_offset_table(ea, io, size);

    return CELL_OK;
}

/* NID: 0x626E8518 */
static s32 cellGcmMapEaIoAddressWithFlags_consumer_body(u32 ea, u32 io, u32 size, u32 flags);
s32 cellGcmMapEaIoAddressWithFlags(u32 ea, u32 io, u32 size, u32 flags)
{
    if(!s_deferred_reports)return cellGcmMapEaIoAddressWithFlags_consumer_body(ea, io, size, flags);
    cellGcm_rsx_consumer_begin();
    s32 result=CELL_GCM_ERROR_FAILURE;
    if(gcm_reports_sync_barrier())result=cellGcmMapEaIoAddressWithFlags_consumer_body(ea, io, size, flags);
    else fprintf(stderr,"[deferred reports] rejected cellGcmMapEaIoAddressWithFlags after failure\n");
    cellGcm_rsx_consumer_end();return result;
}
static s32 cellGcmMapEaIoAddressWithFlags_consumer_body(u32 ea, u32 io, u32 size, u32 flags)
{
    /* RPCS3 cellGcmSys.cpp accepts exactly STRICT_ORDERING (not an arbitrary
     * bit mask). The software FIFO already reads shared guest memory in FIFO
     * order after its acquire fence; there is no relaxed DMA mapping path to
     * select here. Preserve that path rather than pretending to enable a new
     * ordering mode by storing an unused flag. */
    if (flags != CELL_GCM_IOMAP_FLAG_STRICT_ORDERING)
        return CELL_GCM_ERROR_INVALID_VALUE;
    if ((ea | io | size) & 0xFFFFFu || !size)
        return CELL_GCM_ERROR_INVALID_ALIGNMENT;
    const u64 ea_end = (u64)ea + size;
    const u64 io_end = (u64)io + size;
    /* The HLE models the standard 256 MiB RSX IO aperture. Widen sums before
     * checking bounds so wrapping inputs cannot publish aliases at page 0. */
    if (ea_end > 0x100000000ull || io_end > 0x10000000ull)
        return CELL_GCM_ERROR_INVALID_VALUE;
    /* The legacy mapper checks only an identical EA base. Preflight complete
     * intervals on both sides so a rejected flagged map changes neither the
     * mapping list nor either direction of the translation table. */
    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        const IoMapping* m = &s_io_mappings[i];
        if (m->active &&
            (((u64)ea < (u64)m->ea + m->size && ea_end > m->ea) ||
             ((u64)io < (u64)m->io + m->size && io_end > m->io)))
            return CELL_GCM_ERROR_ADDRESS_OVERWRAP;
    }
    return cellGcmMapEaIoAddress(ea, io, size);
}

/* NID: 0xDB23E867 (disambiguation by context) */
static s32 cellGcmUnmapEaIoAddress_consumer_body(u32 ea);
s32 cellGcmUnmapEaIoAddress(u32 ea)
{
    if(!s_deferred_reports)return cellGcmUnmapEaIoAddress_consumer_body(ea);
    cellGcm_rsx_consumer_begin();
    s32 result=CELL_GCM_ERROR_FAILURE;
    if(gcm_reports_sync_barrier())result=cellGcmUnmapEaIoAddress_consumer_body(ea);
    else fprintf(stderr,"[deferred reports] rejected cellGcmUnmapEaIoAddress after failure\n");
    cellGcm_rsx_consumer_end();return result;
}
static s32 cellGcmUnmapEaIoAddress_consumer_body(u32 ea)
{
    IoMapping* mapping = find_mapping_by_ea(ea);
    if (!mapping)
        return CELL_GCM_ERROR_FAILURE;

    if(s_native_io_generations[mapping-s_io_mappings])return CELL_GCM_ERROR_FAILURE;
    printf("[cellGcmSys] UnmapEaIoAddress(ea=0x%08X)\n", ea);

    clear_offset_table(mapping->ea, mapping->io, mapping->size);
    mapping->active = 0;
    s_io_mapping_count--;

    return CELL_OK;
}

/* NID: 0x3B9BD5BD */
static s32 cellGcmUnmapIoAddress_consumer_body(u32 io);
s32 cellGcmUnmapIoAddress(u32 io)
{
    if(!s_deferred_reports)return cellGcmUnmapIoAddress_consumer_body(io);
    cellGcm_rsx_consumer_begin();
    s32 result=CELL_GCM_ERROR_FAILURE;
    if(gcm_reports_sync_barrier())result=cellGcmUnmapIoAddress_consumer_body(io);
    else fprintf(stderr,"[deferred reports] rejected cellGcmUnmapIoAddress after failure\n");
    cellGcm_rsx_consumer_end();return result;
}
static s32 cellGcmUnmapIoAddress_consumer_body(u32 io)
{
    IoMapping* mapping = find_mapping_by_io(io);
    if (!mapping)
        return CELL_GCM_ERROR_FAILURE;

    if(s_native_io_generations[mapping-s_io_mappings])return CELL_GCM_ERROR_FAILURE;
    printf("[cellGcmSys] UnmapIoAddress(io=0x%08X)\n", io);

    clear_offset_table(mapping->ea, mapping->io, mapping->size);
    mapping->active = 0;
    s_io_mapping_count--;

    return CELL_OK;
}

/* NID: 0xC47D0812 */
s32 cellGcmIoOffsetToAddress(u32 ioOffset, u32* ea)
{
    uint32_t ea_ea = (uint32_t)(uintptr_t)ea;   /* guest out-param */
    if (!ea_ea)
        return CELL_GCM_ERROR_INVALID_VALUE;

    u32 page = ioOffset >> 20;
    if (page < 65536 && s_ea_address_table[page] != 0xFFFF) {
        u32 ea_page = s_ea_address_table[page];
        vm_write32(ea_ea, (ea_page << 20) | (ioOffset & 0xFFFFF));
        return CELL_OK;
    }

    printf("[cellGcmSys] WARNING: IoOffsetToAddress failed for 0x%08X\n", ioOffset);
    vm_write32(ea_ea, 0);
    return CELL_GCM_ERROR_FAILURE;
}

/* Resolve an RSX FIFO offset (from a vertex-array / texture / surface method)
 * to a guest effective address the backend can read via vm_base + addr.
 *
 * An RSX offset refers to either IO-mapped *main* memory or *local* video
 * memory, distinguished on hardware by a per-object location bit that the
 * command stream no longer carries by the time the backend sees it. Resolve by
 * table: if the offset's 1MB page is IO-mapped, it's main memory; otherwise it
 * is local video memory (localAddress + offset). IO mappings are sparse (the
 * command/IO window is a few MB) while local objects sit high in the local
 * heap, so this disambiguates every real case — only offsets inside the small
 * IO window are treated as main. */
u32 cellGcmResolveOffset(u32 offset)
{
    u32 page = offset >> 20;
    /* A page the guest derived from a LOCAL EA resolves to VRAM even when the
     * IO table also covers that page number (overlapping offset spaces). */
    if (page < sizeof(s_local_offset_page) && s_local_offset_page[page])
        return s_config.localAddress + offset;
    if (page < 65536) {
        u16 ea_page = s_ea_address_table[page];
        if (ea_page != 0 && ea_page != 0xFFFF)
            return ((u32)ea_page << 20) | (offset & 0xFFFFF);
    }
    return s_config.localAddress + offset;
}

/* IO-table-first resolve: skip the local-page shortcut and ask the IO offset
 * table, falling back to VRAM only if the page is unmapped. cellGcmResolveOffset
 * prefers local for any page the guest ever derived from a local EA, which is
 * right for a title that really does keep the data in VRAM but wrong for one
 * that builds its textures in main memory on pages whose numbers happen to
 * collide. Returns 0 when the IO table has no mapping, so a caller can tell
 * "not IO-mapped" from "IO-mapped at 0". */
u32 cellGcmResolveIO(u32 offset)
{
    u32 page = offset >> 20;
    if (page < 65536) {
        u16 ea_page = s_ea_address_table[page];
        if (ea_page != 0 && ea_page != 0xFFFF)
            return ((u32)ea_page << 20) | (offset & 0xFFFFF);
    }
    return 0;
}

s32 cellGcmNativeReadLocatedRange(u32 location,u32 offset,u32 requested,
                                u32* host_ea,u32* host_bytes)
{
    if (!host_ea || !host_bytes || host_ea == host_bytes || !s_gcm_initialized ||
        !requested || (u64)offset + requested > 0x100000000ull)
        return CELL_GCM_ERROR_INVALID_VALUE;
    u32 ea, bytes;
    if (location == CELL_GCM_LOCATION_LOCAL) {
        if (!s_config.localAddress || (u64)offset + requested > s_config.localSize ||
            (u64)s_config.localAddress + offset + requested > 0x100000000ull)
            return CELL_GCM_ERROR_INVALID_VALUE;
        ea = s_config.localAddress + offset;
        bytes = requested;
    } else if (location == CELL_GCM_LOCATION_MAIN) {
        const u32 page = offset >> 20;
        const u16 mapped = s_ea_address_table[page];
        if (mapped >= GCM_OFFSET_TABLE_PAGES)
            return CELL_GCM_ERROR_INVALID_VALUE;
        ea = ((u32)mapped << 20) | (offset & 0xFFFFFu);
        bytes = 0x100000u - (offset & 0xFFFFFu);
        if (bytes > requested) bytes = requested;
    } else return CELL_GCM_ERROR_INVALID_VALUE;
    if (ea < 0x10000u || (u64)ea + bytes > 0x100000000ull ||
        (ppu_vm_size && (u64)ea + bytes > ppu_vm_size))
        return CELL_GCM_ERROR_INVALID_VALUE;
    *host_ea = ea;
    *host_bytes = bytes;
    return CELL_OK;
}

/* Location-aware resolve. RSX offsets are TWO overlapping number spaces --
 * LOCAL (VRAM, ea = localAddress + offset) and MAIN (IO-mapped, via the
 * offset table). cellGcmResolveOffset guesses table-first, which breaks when
 * a title's IO region is large enough to cover the same page numbers as its
 * local allocations (gcm/cube: ioSize 16MB, FP ucode at local 0xB90000 --
 * table hit returned the empty command-buffer EA instead of VRAM). Callers
 * that KNOW the location (texture format bits, SET_SHADER_PROGRAM bits) must
 * use this. `local` != 0 -> local memory.
 *
 * A MAIN offset asks the IO table first. cellGcmResolveOffset would send it
 * to VRAM whenever the guest once derived a local offset in the same 1 MB
 * page number, and a title with both a large IO map and a full VRAM has
 * many such pages: Twisted Metal's menu fragment programs at IO 0x08B96040
 * and 0x0F75E800 and a G-buffer texture at IO 0x02A1F380 were read out of
 * VRAM -- texture bytes that decode as a NOP program, so the menu's UI drew
 * transparent black. An offset the IO table does not map keeps the old
 * guess. */
u32 cellGcmResolveLocated(int local, u32 offset)
{
    if (local)
        return s_config.localAddress + offset;
    const u32 ea = cellGcmResolveIO(offset);
    return ea ? ea : cellGcmResolveOffset(offset);
}

/* ---------------------------------------------------------------------------
 * Label / report / timestamp
 * -----------------------------------------------------------------------*/

/* NID: 0xF80196C1 */
u32* cellGcmGetLabelAddress(u8 index)
{
    if (index >= CELL_GCM_MAX_LABEL_COUNT) {
        printf("[cellGcmSys] WARNING: GetLabelAddress index %u out of range\n", index);
        return NULL;
    }
    { static int n = 0; if (n++ < 32)   /* TEMP */
        fprintf(stderr, "[cellGcmSys] GetLabelAddress(0x%X) -> 0x%08X\n", index,
                GCM_LABEL_GUEST_BASE + (u32)index * GCM_LABEL_STRIDE); }
    return (u32*)(uintptr_t)(GCM_LABEL_GUEST_BASE + (u32)index * GCM_LABEL_STRIDE);
}

/* NID: 0x8572ADE4 */
CellGcmReportData* cellGcmGetReportDataAddress(u32 index)
{
    if(gcm_reports_live()&&!gcm_reports_dependency())return NULL;
    if (index >= CELL_GCM_MAX_REPORT_COUNT) {
        printf("[cellGcmSys] WARNING: GetReportDataAddress index %u out of range\n", index);
        return NULL;
    }
    return &s_report_data[index];
}

/* NID: 0x97FC4B73 */
/* NID: 0x99D397AC. The value NV4097_GET_REPORT stored at this index (the
 * walker fills it). Unregistered, every call returned a faked 0. */
static u32 cellGcmGetReport_consumer_body(u32 type, u32 index);
u32 cellGcmGetReport(u32 type, u32 index)
{
    if(!s_deferred_reports)return cellGcmGetReport_consumer_body(type, index);
    cellGcm_rsx_consumer_begin();
    u32 result=0;
    if(gcm_reports_progress(gcm_reports_live(),gcm_reports_live()))result=cellGcmGetReport_consumer_body(type, index);
    else fprintf(stderr,"[deferred reports] rejected cellGcmGetReport after failure\n");
    cellGcm_rsx_consumer_end();return result;
}
static u32 cellGcmGetReport_consumer_body(u32 type, u32 index)
{
    { static unsigned n = 0;   /* unsigned: the periodic line keeps counting, and wrapping is defined */
      if (n++ < 8 || (n % 2000) == 0) printf("[cellGcmSys] GetReport(type=%u, index=%u) -> %u%c", type, index,
                          index < CELL_GCM_MAX_REPORT_COUNT ? s_report_data[index].value : 0u, 10); }
    if (index >= CELL_GCM_MAX_REPORT_COUNT) return 0;
    return s_report_data[index].value;
}

static u64 cellGcmGetTimeStamp_consumer_body(u32 index);
u64 cellGcmGetTimeStamp(u32 index)
{
    if(!s_deferred_reports)return cellGcmGetTimeStamp_consumer_body(index);
    cellGcm_rsx_consumer_begin();
    u64 result=0;
    if(gcm_reports_progress(gcm_reports_live(),gcm_reports_live()))result=cellGcmGetTimeStamp_consumer_body(index);
    else fprintf(stderr,"[deferred reports] rejected cellGcmGetTimeStamp after failure\n");
    cellGcm_rsx_consumer_end();return result;
}
static u64 cellGcmGetTimeStamp_consumer_body(u32 index)
{
    if (index >= CELL_GCM_MAX_REPORT_COUNT)
        return 0;

    /*
     * On real hardware this reads the RSX timestamp for a given report index.
     * We return the host timestamp in nanoseconds as a reasonable approximation.
     */
    s_report_data[index].timestamp = get_timestamp_ns();
    return s_report_data[index].timestamp;
}

/* ---------------------------------------------------------------------------
 * Tile / Zcull configuration
 * -----------------------------------------------------------------------*/

/* NID: 0x0B4B62D5 */
s32 cellGcmSetTile(u8 index, u8 location, u32 offset, u32 size,
                   u32 pitch, u8 comp, u16 base, u8 bank)
{
    if (index >= CELL_GCM_MAX_TILE_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] SetTile(index=%u, loc=%u, offset=0x%X, size=0x%X, pitch=%u)\n",
           index, location, offset, size, pitch);

    s_tiles[index].offset = offset;
    s_tiles[index].size   = size;
    s_tiles[index].pitch  = pitch;
    s_tiles[index].format = comp;
    s_tiles[index].base   = base;
    s_tiles[index].bank   = bank;
    s_tiles[index].bound  = 0;

    /* Build tile register value (simplified) */
    s_tiles[index].tile  = (location << 0) | (pitch << 8);
    s_tiles[index].limit = offset + size - 1;

    return CELL_OK;
}

/* NID: 0x06EDEA25 */
s32 cellGcmSetZcull(u8 index, u32 offset, u32 width, u32 height,
                    u32 cullStart, u32 zFormat, u32 aaFormat,
                    u32 zcullDir, u32 zcullFormat,
                    u32 sFunc, u32 sRef, u32 sMask)
{
    if (index >= CELL_GCM_MAX_ZCULL_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] SetZcull(index=%u, offset=0x%X, %ux%u)\n",
           index, offset, width, height);

    s_zcull[index].offset      = offset;
    s_zcull[index].width       = width;
    s_zcull[index].height      = height;
    s_zcull[index].cullStart   = cullStart;
    s_zcull[index].zFormat     = zFormat;
    s_zcull[index].aaFormat    = aaFormat;
    s_zcull[index].zcullDir    = zcullDir;
    s_zcull[index].zcullFormat = zcullFormat;
    s_zcull[index].sFunc       = sFunc;
    s_zcull[index].sRef        = sRef;
    s_zcull[index].sMask       = sMask;
    s_zcull[index].bound       = 0;

    return CELL_OK;
}

/* NID: 0x2BB1F1E5 */
s32 cellGcmBindTile(u8 index)
{
    if (index >= CELL_GCM_MAX_TILE_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] BindTile(index=%u)\n", index);
    s_tiles[index].bound = 1;
    return CELL_OK;
}

/* NID: 0x1F61F9D3 */
s32 cellGcmBindZcull(u8 index)
{
    if (index >= CELL_GCM_MAX_ZCULL_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] BindZcull(index=%u)\n", index);
    s_zcull[index].bound = 1;
    return CELL_OK;
}

/* NID: 0x75843042 */
s32 cellGcmUnbindTile(u8 index)
{
    if (index >= CELL_GCM_MAX_TILE_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] UnbindTile(index=%u)\n", index);
    s_tiles[index].bound = 0;
    return CELL_OK;
}

/* NID: 0xA093BE1C */
s32 cellGcmUnbindZcull(u8 index)
{
    if (index >= CELL_GCM_MAX_ZCULL_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] UnbindZcull(index=%u)\n", index);
    s_zcull[index].bound = 0;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Misc
 * -----------------------------------------------------------------------*/

/* NID: 0x107BF789
 * SDK prototype (cell/gcm.h): uint32_t cellGcmGetTiledPitchSize(const uint32_t size)
 * -- returns the pitch BY VALUE in r3 (no out-pointer!). The old signature here
 * took (size, u32* pitch-out) and returned a status code, so every caller got 0
 * / an error code as its "pitch" -- gcm/cube's `bne` on the result then skipped
 * its entire config+framebuffer-alloc block (GetConfiguration never ran, local
 * memory base stayed 0, AddressToOffset(0) auto-mapped a bogus IO alias, and the
 * FIFO teleported into it). Returns 0 only for size > max, like hardware. */
u32 cellGcmGetTiledPitchSize(u32 size)
{
    u32 r = 0;
    /* Smallest valid tiled pitch >= size (RSX supports only specific pitches). */
    if (size) {
        for (int i = 0; i < s_valid_pitch_count; i++) {
            if (s_valid_pitches[i] >= size) { r = s_valid_pitches[i]; break; }
        }
    }
    { static int _n=0; if (PS3_LOG_FIRST(_n, 4)) fprintf(stderr, "[cellGcmSys] GetTiledPitchSize(0x%X) -> 0x%X\n", size, r); }
    return r;
}

/* NID: 0xBC982946 */
void cellGcmSetDebugOutputLevel(u32 level)
{
    printf("[cellGcmSys] SetDebugOutputLevel(level=%u)\n", level);
    s_debug_level = level;
}

/* ---------------------------------------------------------------------------
 * Additional functions needed by Tokyo Jungle
 * -----------------------------------------------------------------------*/

/* Notify data area — similar to report data, 16 bytes per slot */

/* Notify data lives in the IO page 0xF1 (IO 0x0F100000 + index * 0x40), the
 * page NV4097_NOTIFY writes {timestamp, 0} into. This returned a HOST pointer,
 * so the guest wrote its "pending" flags through a truncated address and the
 * RSX had nothing to clear: Twisted Metal's SpuPostFX thread waits for that
 * clear, so post-processing never ran and the frame label it releases never
 * moved. NULL when the title has not mapped the page, as libgcm does. */
void* cellGcmGetNotifyDataAddress(u32 index)
{
    u32 ea = gcm_io2ea(0x0F100000u);
    if (index >= 256 || !ea) return NULL;
    return (void*)(uintptr_t)(ea + index * 0x40u);
}

/* Timestamp location — returns CELL_GCM_LOCATION_LOCAL or MAIN */
/* The Location suffix names an ARGUMENT, not an out-parameter: it is the
 * caller saying which memory the report lives in, CELL_GCM_LOCATION_LOCAL or
 * _MAIN, exactly as cellGcmGetReportDataLocation and
 * cellGcmGetReportDataAddressLocation take it three hundred lines below. This
 * one alone was declared u32* and treated the value as a guest address to
 * write the location INTO, which inverts the parameter and loses the return.
 *
 * A title passing CELL_GCM_LOCATION_MAIN therefore had a 1 taken for an
 * effective address, and vm_write32 stored four bytes at guest address 1.
 * Yakuza: Dead Souls does that during display setup and dies there.
 *
 * It returns the timestamp, like cellGcmGetTimeStamp, whose body this is with
 * a location the report table does not distinguish. */
static u64 cellGcmGetTimeStampLocation_consumer_body(u32 index, u32 location);
u64 cellGcmGetTimeStampLocation(u32 index, u32 location)
{
    if(!s_deferred_reports)return cellGcmGetTimeStampLocation_consumer_body(index, location);
    cellGcm_rsx_consumer_begin();
    u64 result=0;
    if(gcm_reports_progress(gcm_reports_live(),gcm_reports_live()))result=cellGcmGetTimeStampLocation_consumer_body(index, location);
    else fprintf(stderr,"[deferred reports] rejected cellGcmGetTimeStampLocation after failure\n");
    cellGcm_rsx_consumer_end();return result;
}
static u64 cellGcmGetTimeStampLocation_consumer_body(u32 index, u32 location)
{
    (void)location;

    if (index >= CELL_GCM_MAX_REPORT_COUNT)
        return 0;

    s_report_data[index].timestamp = get_timestamp_ns();
    return s_report_data[index].timestamp;
}

/* SetTileInfo — alternative to SetTile with same parameters */
s32 cellGcmSetTileInfo(u8 index, u8 location, u32 offset, u32 size,
                       u32 pitch, u8 comp, u16 base, u8 bank)
{
    /* Delegates to existing SetTile */
    return cellGcmSetTile(index, location, offset, size, pitch, comp, base, bank);
}

/* Default FIFO size — configures command buffer size before init */
static u32 s_default_fifo_size = 0x40000; /* 256KB default */

s32 cellGcmSetDefaultFifoSize(u32 size)
{
    printf("[cellGcmSys] SetDefaultFifoSize(0x%X)\n", size);
    s_default_fifo_size = size;
    return CELL_OK;
}

/* Internal flip commands — called directly by some games */
/* libgcm's internal exports pass the command context FIRST -- taking
 * bufferId as arg1 made the range check eat the context pointer, so the
 * flip counter never advanced (wave: presents free-ran 4x per frame,
 * layout flashing/zooming). */
/* NID 0x21397818 is gcmSetFlipCommand (PSL1GHT libgcm_sys exports.h) -- it
 * was misassigned to cellGcmGetLabelAddress (real NID 0xF80196C1), so every
 * import-based flip (LBP: cellGcmSetFlip -> stub 0x7482FC(ctx, id)) landed
 * in the label getter and no flip was EVER issued: the intro-movie pump ran,
 * drew, "flipped" into the wrong function, and the screen stayed black. */
/* NID: 0x21397818 */
s32 _cellGcmSetFlipCommand(void* ctx, u32 bufferId)
{
    if (gcm_flip_into_fifo((u32)(uintptr_t)ctx, bufferId))
        return gcm_flip_request(bufferId, 1);
    return cellGcmSetFlipCommand(bufferId);
}

/* NID: 0xD8F88E1A */
/* libgcm writes this into the context: NV406E SEMAPHORE_OFFSET and
 * SEMAPHORE_ACQUIRE for the label, then the flip, so the RSX flips once the
 * label holds the value. The import used to write the label itself, from the
 * PPU, and flip at call time: whoever was meant to write the label was
 * overruled, and the flip did not wait for anything. Twisted Metal flips this
 * way on its main context. Queue it the same way as _cellGcmSetFlipCommand,
 * and fall back to the immediate form when the context is not a mapped command
 * buffer or has no room. */
s32 _cellGcmSetFlipCommandWithWaitLabel(void* ctx, u32 bufferId,
                                        u32 labelIndex, u32 labelValue)
{
    const u32 c = (u32)(uintptr_t)ctx;
    if (c && labelIndex < CELL_GCM_MAX_LABEL_COUNT &&
        bufferId < CELL_GCM_MAX_DISPLAY_BUFFER_NUM && s_display_buffer_set[bufferId]) {
        const u32 end = vm_read32(c + 4), cur = vm_read32(c + 8);
        if (cur + 16 + 8 + GCM_RECYCLE_SLACK <= end && gcm_ea2io(cur) != 0xFFFFFFFFu) {
            vm_write32(cur + 0,  0x00040064u);   /* SEMAPHORE_OFFSET  */
            vm_write32(cur + 4,  labelIndex * GCM_LABEL_STRIDE);
            vm_write32(cur + 8,  0x00040068u);   /* SEMAPHORE_ACQUIRE */
            vm_write32(cur + 12, labelValue);
            vm_write32(c + 8, cur + 16);
            if (gcm_flip_into_fifo(c, bufferId))
                return gcm_flip_request(bufferId, 1);
            vm_write32(c + 8, cur);              /* no room for the flip */
        }
    }
    return cellGcmSetFlipCommandWithWaitLabel(bufferId, labelIndex, labelValue);
}

/* ---------------------------------------------------------------------------
 * Additional functions (RPCS3 parity)
 * -----------------------------------------------------------------------*/

/* FIFO command buffer callback — called when put pointer wraps.
 * In recomp we don't have a real GPU consuming FIFO, so this is a no-op. */
s32 cellGcmCallback(void* context, u32 count)
{
    (void)context;
    (void)count;
    return CELL_OK;
}

/* Map RSX local memory — returns the base address and size of local VRAM */
s32 cellGcmMapLocalMemory(u32* address, u32* size)
{
    if (!address || !size)
        return CELL_GCM_ERROR_INVALID_VALUE;

    /* Guest out-params, like every other pointer parameter in this file. */
    vm_write32((uint32_t)(uintptr_t)address, s_config.localAddress);
    vm_write32((uint32_t)(uintptr_t)size,    s_config.localSize);

    printf("[cellGcmSys] MapLocalMemory(address=0x%08X, size=0x%X)\n",
           s_config.localAddress, s_config.localSize);
    return CELL_OK;
}

/* Shutdown RSX — clear all state */
static void cellGcmTerminate_consumer_body(void);
void cellGcmTerminate(void)
{
    if(!s_deferred_reports){cellGcmTerminate_consumer_body();return;}
    cellGcm_rsx_consumer_begin();
    if(gcm_reports_sync_barrier()) cellGcmTerminate_consumer_body();
    else fprintf(stderr,"[deferred reports] rejected cellGcmTerminate after failure\n");
    cellGcm_rsx_consumer_end();
}
static void cellGcmTerminate_consumer_body(void)
{
    for(int i=0;i<CELL_GCM_MAX_IO_MAPPINGS;++i)if(s_native_io_generations[i]){
        fprintf(stderr,"[native output] GCM terminate refused: quiesce and release owned native mappings first\n");return;
    }
    printf("[cellGcmSys] Terminate\n");

    s_gcm_initialized = 0;
    gcm_sema_wait_clear();
    s_flip_mode   = CELL_GCM_DISPLAY_VSYNC;
    s_flip_status = CELL_GCM_FLIP_STATUS_DONE;
    s_debug_level = CELL_GCM_DEBUG_LEVEL0;
    s_vblank_count = 0;
    s_io_map_reserved = 0;
    s_default_fifo_mode = 0;
    GCM_USER_STORE(0);
    GCM_USER_PENDING_STORE(0);

    memset(s_display_buffers, 0, sizeof(s_display_buffers));
    memset(s_display_buffer_set, 0, sizeof(s_display_buffer_set));
    memset(&s_config, 0, sizeof(s_config));
    memset(&s_control, 0, sizeof(s_control));
    memset(s_io_mappings, 0, sizeof(s_io_mappings));
    __atomic_store_n(&s_io_mapping_hw, 0, __ATOMIC_RELAXED);
    memset(s_tiles, 0, sizeof(s_tiles));
    memset(s_zcull, 0, sizeof(s_zcull));
    memset(s_report_data, 0, sizeof(s_report_data));
    s_report_dma = GCM_REPORT_DMA_LOCAL;
    memset(s_labels, 0, sizeof(s_labels));
    memset(s_io_address_table, 0xFF, sizeof(s_io_address_table));
    memset(s_ea_address_table, 0xFF, sizeof(s_ea_address_table));

    s_flip_handler     = NULL;
    s_vblank_handler   = NULL;
    s_user_handler     = NULL;
    s_second_v_handler = NULL;
    s_graphics_handler = NULL;
    s_queue_handler    = NULL;
    s_local_mem_allocated = 0;
    s_io_mapping_count = 0;
    /* Unmapped = 0xFFFF. The tables are static (zero-initialized), so without
     * this every unmapped EA page silently aliased io page 0 (and vice versa),
     * producing plausible-but-wrong offsets instead of a translation failure. */
    memset(s_io_address_table, 0xFF, sizeof(s_io_address_table));
    memset(s_ea_address_table, 0xFF, sizeof(s_ea_address_table));
    s_current_display_buffer_id = 0;
    s_last_flip_time = 0;
}

/* Return remaining IO map space (256MB total IO space minus already mapped) */
u32 cellGcmGetMaxIoMapSize(void)
{
    /* RSX has a 256MB IO address window */
    u32 total_io = 256 * 1024 * 1024;
    u32 used = 0;

    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        if (s_io_mappings[i].active)
            used += s_io_mappings[i].size;
    }

    return (used < total_io) ? (total_io - used) : 0;
}

/* Reserve IO map space (pre-allocation for future mappings) */
s32 cellGcmReserveIoMapSize(u32 size)
{
    u32 max_size = cellGcmGetMaxIoMapSize();
    if (size > max_size - s_io_map_reserved)
        return CELL_GCM_ERROR_FAILURE;

    s_io_map_reserved += size;
    return CELL_OK;
}

/* Unreserve IO map space */
s32 cellGcmUnreserveIoMapSize(u32 size)
{
    if (size > s_io_map_reserved)
        return CELL_GCM_ERROR_FAILURE;

    s_io_map_reserved -= size;
    return CELL_OK;
}

/* Return incrementing VBlank counter */
u32 cellGcmGetVBlankCount(void)
{
    /* Approximate: increment each time queried (games use this for timing) */
    return s_vblank_count++;
}

/* Return tile info for a given index */
CellGcmTileInfo* cellGcmGetTileInfo(u8 index)
{
    if (index >= CELL_GCM_MAX_TILE_COUNT) {
        printf("[cellGcmSys] WARNING: GetTileInfo index %u out of range\n", index);
        return NULL;
    }
    return &s_tiles[index];
}

/* Return zcull info for a given index */
CellGcmZcullInfo* cellGcmGetZcullInfo(u8 index)
{
    if (index >= CELL_GCM_MAX_ZCULL_COUNT) {
        printf("[cellGcmSys] WARNING: GetZcullInfo index %u out of range\n", index);
        return NULL;
    }
    return &s_zcull[index];
}

/* Return display buffer info by index */
CellGcmDisplayInfo* cellGcmGetDisplayInfo(u32 index)
{
    if (index >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM) {
        printf("[cellGcmSys] WARNING: GetDisplayInfo index %u out of range\n", index);
        return NULL;
    }
    return &s_display_buffers[index];
}

/* Set default FIFO mode (before init) */
void cellGcmInitDefaultFifoMode(s32 mode)
{
    printf("[cellGcmSys] InitDefaultFifoMode(mode=%d)\n", mode);
    s_default_fifo_mode = mode;
}

/* Set command buffer to defaults (reset put/get pointers) */
void cellGcmSetDefaultCommandBuffer(void)
{
    printf("[cellGcmSys] SetDefaultCommandBuffer\n");
    s_control.put = 0;
    s_control.get = 0;
    s_control.ref = 0;

    /* On hardware this re-points gCellGcmCurrentContext at the default context
     * cellGcmInit built. Zeroing a host-side struct is not that: a title that
     * calls it to go back to the big default buffer stays on whatever smaller
     * segment it had switched to.
     *
     * GCM_DEFAULT_CTX_REPOINT=1 does the real thing -- write our context's EA
     * into the guest variable cellGcmInit's ctx_out pointed at, and rewind that
     * context. Off by default because a title managing its own segment chain
     * may hold pointers into the old one; this exists to be measured, not
     * assumed.
     *
     * Measured once now, on Virtua Fighter 5, which is the case this was
     * written for. VF5's AMGL keeps its own command buffers (it repoints
     * gCellGcmCurrentContext at a 512 KB segment of its own inside the 4 MB it
     * maps) and calls this entry to recover when one fills. Getting a host-side
     * struct zeroed instead leaves it on the exhausted segment, so it allocates
     * another, fills that, and asks again:
     *
     *     [AMGL]:[ERROR] Command Buffer Overflow!   x91, 636 calls to here
     *
     * With the repoint: **0 overflows**, and the command packets reaching the
     * draw engine go from 12,756 to 15,097 over the same five minutes. Still
     * one title's evidence, so still opt-in -- but it is no longer unmeasured,
     * and a port whose title manages its own segments should try it. */
    if (getenv("GCM_DEFAULT_CTX_REPOINT") && s_gcm_ctx_out_ea && s_gcm_context_ea) {
        vm_write32(s_gcm_context_ea + 0x8, vm_read32(s_gcm_context_ea + 0x0));
        vm_write32(s_gcm_ctx_out_ea, s_gcm_context_ea);
        printf("[cellGcmSys] SetDefaultCommandBuffer: repointed "
               "gCellGcmCurrentContext@0x%08X -> 0x%08X\n",
               s_gcm_ctx_out_ea, s_gcm_context_ea);
    }
}

/* Debug dump — no-op in recomp */
void cellGcmDumpGraphicsError(void)
{
    printf("[cellGcmSys] DumpGraphicsError (no-op)\n");
}

/* Default command word size: 0x400 (1024) words */
u32 cellGcmGetDefaultCommandWordSize(void)
{
    return 0x400;
}

/* Default segment word size: 0x100 (256) words */
u32 cellGcmGetDefaultSegmentWordSize(void)
{
    return 0x100;
}

/* Immediate flip — perform flip right now */
s32 cellGcmSetFlipImmediate(u32 bufferId)
{
    printf("[cellGcmSys] SetFlipImmediate(bufferId=%u)\n", bufferId);
    return cellGcmSetFlipCommand(bufferId);
}

/* Set flip status directly */
void cellGcmSetFlipStatus(u32 status)
{
    s_flip_status = status;
}

/* Store graphics handler callback */
void cellGcmSetGraphicsHandler(CellGcmGraphicsHandler handler)
{
    printf("[cellGcmSys] SetGraphicsHandler(%p)\n", (void*)(size_t)handler);
    s_graphics_handler = handler;
}

/* Store queue handler callback */
void cellGcmSetQueueHandler(CellGcmQueueHandler handler)
{
    printf("[cellGcmSys] SetQueueHandler(%p)\n", (void*)(size_t)handler);
    s_queue_handler = handler;
}

/* Set second V frequency */
void cellGcmSetSecondVFrequency(u32 freq)
{
    printf("[cellGcmSys] SetSecondVFrequency(%u)\n", freq);
    s_second_v_frequency = freq;
}

/* Set VBlank frequency */
void cellGcmSetVBlankFrequency(u32 freq)
{
    printf("[cellGcmSys] SetVBlankFrequency(%u)\n", freq);
    s_vblank_frequency = freq;
}

/* Store user command value */
void cellGcmSetUserCommand(u32 cmd)
{
    GCM_USER_STORE(cmd);
}

/* Called when a FIFO consumer retires a user-interrupt method. Publishing
 * the cause and pending marker is atomic; guest code runs later in the pump.
 * Like the driver cause register, multiple pending commands coalesce. */
void cellGcmQueueUserCommand(u32 cmd)
{
    GCM_USER_STORE(cmd);
    GCM_USER_PENDING_STORE((1ULL << 32) | cmd);
}

/* Invalidate a tile region (unbind + clear) */
s32 cellGcmSetInvalidateTile(u8 index)
{
    if (index >= CELL_GCM_MAX_TILE_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] SetInvalidateTile(index=%u)\n", index);

    s_tiles[index].bound = 0;
    memset(&s_tiles[index], 0, sizeof(CellGcmTileInfo));
    return CELL_OK;
}

/* EA IO address remap — stub, sorting not needed in recomp */
void cellGcmSortRemapEaIoAddress(void)
{
    /* No-op: IO address remapping not required for recomp */
}

/* Report data with location parameter */
CellGcmReportData* cellGcmGetReportDataAddressLocation(u32 index, u32 location)
{
    if(gcm_reports_live()&&!gcm_reports_dependency())return NULL;
    (void)location;  /* We only have one report area */

    if (index >= CELL_GCM_MAX_REPORT_COUNT) {
        printf("[cellGcmSys] WARNING: GetReportDataAddressLocation index %u out of range\n", index);
        return NULL;
    }
    return &s_report_data[index];
}

/* Get report value at index with location */
static u32 cellGcmGetReportDataLocation_consumer_body(u32 index, u32 location);
u32 cellGcmGetReportDataLocation(u32 index, u32 location)
{
    if(!s_deferred_reports)return cellGcmGetReportDataLocation_consumer_body(index, location);
    cellGcm_rsx_consumer_begin();
    u32 result=0;
    if(gcm_reports_progress(gcm_reports_live(),gcm_reports_live()))result=cellGcmGetReportDataLocation_consumer_body(index, location);
    else fprintf(stderr,"[deferred reports] rejected cellGcmGetReportDataLocation after failure\n");
    cellGcm_rsx_consumer_end();return result;
}
static u32 cellGcmGetReportDataLocation_consumer_body(u32 index, u32 location)
{
    (void)location;

    if (index >= CELL_GCM_MAX_REPORT_COUNT)
        return 0;

    return s_report_data[index].value;
}

/* ---------------------------------------------------------------------------
 * VRAM upload registry
 *
 * A title whose texture uploads land at an address that does not match the
 * offset it later programs into SET_TEXTURE_OFFSET leaves the sampler reading
 * untouched memory. Recording what was uploaded lets the texture path find the
 * real bytes by size instead of trusting the offset. Diagnostic bridge: it is
 * a lookup, not a fix for the offset bookkeeping itself.
 * -----------------------------------------------------------------------*/
#define RSX_UPLOAD_LOG 256
static struct { u32 dst, size; int claimed; } s_uploads[RSX_UPLOAD_LOG];
static u32 s_upload_n;

void rsx_note_vram_upload(u32 dst_ea, u32 size)
{
    if (!size) return;
    s_uploads[s_upload_n % RSX_UPLOAD_LOG].dst     = dst_ea;
    s_uploads[s_upload_n % RSX_UPLOAD_LOG].size    = size;
    s_uploads[s_upload_n % RSX_UPLOAD_LOG].claimed = 0;
    s_upload_n++;
}

/* OLDEST unclaimed upload of exactly `want` bytes, claimed on return. Matching
 * by size alone hands every same-sized surface the same image; consuming them in
 * order pairs the Nth bind of a size with the Nth upload of that size, which is
 * the order a title loads and then draws its materials in. Returns 0 if none. */
u32 rsx_find_vram_upload(u32 want)
{
    u32 n = s_upload_n < RSX_UPLOAD_LOG ? s_upload_n : RSX_UPLOAD_LOG;
    u32 first = s_upload_n > RSX_UPLOAD_LOG ? s_upload_n - RSX_UPLOAD_LOG : 0;
    for (u32 i = 0; i < n; i++) {
        u32 idx = (first + i) % RSX_UPLOAD_LOG;
        if (s_uploads[idx].size == want && !s_uploads[idx].claimed) {
            s_uploads[idx].claimed = 1;
            return s_uploads[idx].dst;
        }
    }
    return 0;
}

/* Let the same pairing repeat next frame. */
void rsx_reset_upload_claims(void)
{
    for (u32 i = 0; i < RSX_UPLOAD_LOG; i++) s_uploads[i].claimed = 0;
}

/* ---------------------------------------------------------------------------
 * sys_rsx_* bridge (libs/video/sys_rsx.c)
 *
 * A PS3 firmware module links libgcm statically and drives RSX through the lv2
 * syscalls instead of importing cellGcmSys, so none of the HLE entry points above
 * ever run. Everything the FIFO walker needs is still here -- it just has to be
 * reachable from the syscall layer. These four accessors are that surface; the
 * walker, the method decoder and rsx_live_draw are untouched.
 * -----------------------------------------------------------------------*/

/* Bring the GCM state up the way cellGcmInit would, minus the IO window (the
 * driver maps that itself with sys_rsx_context_iomap). Returns the guest base of
 * RSX local memory, which is what sys_rsx_memory_allocate hands back. */
u32 cellGcm_syscall_bringup(u32 local_size)
{
    if (!s_gcm_initialized)
        cellGcmInit(0x10000, 0, 0);
    if (local_size)
        s_config.localSize = local_size;
    s_gcm_syscall_mode = 1;
    return s_config.localAddress;
}

/* Guest EA of the put/get/ref triple. The driver gets this as
 * sys_rsx_context_allocate's lpar_dma_control + 0x40 (verified in the image:
 * `lwz r3,0x18(r9)` / `addi r3,r3,64`), so the syscall returns this minus 0x40
 * and the driver's own flushes land exactly where the walker reads. */
u32 cellGcm_control_guest_addr(void) { return GCM_CONTROL_GUEST_ADDR; }

/* sys_rsx_context_iomap / iounmap: the same 1MB-page offset table
 * cellGcmMapEaIoAddress fills, which is what gcm_io2ea() and every offset
 * resolution read. */
static void cellGcm_syscall_iomap_consumer_body(u32 ea, u32 io, u32 size);
void cellGcm_syscall_iomap(u32 ea, u32 io, u32 size)
{
    if(!s_deferred_reports){cellGcm_syscall_iomap_consumer_body(ea, io, size);return;}
    cellGcm_rsx_consumer_begin();
    if(gcm_reports_sync_barrier()) cellGcm_syscall_iomap_consumer_body(ea, io, size);
    else fprintf(stderr,"[deferred reports] rejected cellGcm_syscall_iomap after failure\n");
    cellGcm_rsx_consumer_end();
}
static void cellGcm_syscall_iomap_consumer_body(u32 ea, u32 io, u32 size)
{
    if(native_io_overlap(ea,io,size,1,1)){fprintf(stderr,"[native output] guest iomap overlaps native arena; refused\n");return;}
    populate_offset_table(ea, io, size);
    /* A free slot, not s_io_mappings[count]: an unmap leaves a hole, and the
     * count then indexes a live slot. */
    IoMapping* m = find_free_mapping();
    if (m) {
        m->ea = ea; m->io = io; m->size = size; m->active = 1;
        s_io_mapping_count++;
    }
    if (!s_config.ioSize) { s_config.ioAddress = ea; s_config.ioSize = size; }
}

static void cellGcm_syscall_iounmap_consumer_body(u32 io, u32 size);
void cellGcm_syscall_iounmap(u32 io, u32 size)
{
    if(!s_deferred_reports){cellGcm_syscall_iounmap_consumer_body(io, size);return;}
    cellGcm_rsx_consumer_begin();
    if(gcm_reports_sync_barrier()) cellGcm_syscall_iounmap_consumer_body(io, size);
    else fprintf(stderr,"[deferred reports] rejected cellGcm_syscall_iounmap after failure\n");
    cellGcm_rsx_consumer_end();
}
static void cellGcm_syscall_iounmap_consumer_body(u32 io, u32 size)
{
    if(native_io_overlap(0,io,size,0,1)){fprintf(stderr,"[native output] guest iounmap overlaps native arena; refused\n");return;}
    u32 page = io >> 20;
    u32 ea = (page < 65536 && s_ea_address_table[page] != 0xFFFF)
             ? ((u32)s_ea_address_table[page] << 20) : 0;
    if (ea) clear_offset_table(ea, io, size);
}

/* sys_rsx_context_attribute(0x001): the driver's explicit FIFO reset. Move the
 * walker with it -- leaving s_fifo_getoff where it was makes the next drain walk
 * from a stale offset through whatever the driver has since overwritten. */
static void cellGcm_syscall_set_fifo_consumer_body(u32 put, u32 get);
void cellGcm_syscall_set_fifo(u32 put, u32 get)
{
    if(!s_deferred_reports){cellGcm_syscall_set_fifo_consumer_body(put, get);return;}
    cellGcm_rsx_consumer_begin();
    if(gcm_reports_sync_barrier()) cellGcm_syscall_set_fifo_consumer_body(put, get);
    else fprintf(stderr,"[deferred reports] rejected cellGcm_syscall_set_fifo after failure\n");
    cellGcm_rsx_consumer_end();
}
static void cellGcm_syscall_set_fifo_consumer_body(u32 put, u32 get)
{
    gcm_sema_wait_clear();
    vm_write32(GCM_CONTROL_GUEST_ADDR + 0, put);
    vm_write32(GCM_CONTROL_GUEST_ADDR + 4, get);
    s_fifo_getoff  = get;
    s_fifo_calloff = 0;
    /* Wake only after this real control-register publication. The consumer
     * still performs its acquire and ordinary FIFO/dependency validation. */
    cellGcm_fifo_kick_notify();
}

/* Host output mapping uses an owned allocation, never a guest out-param. */
static int native_mapping_index(const CellGcmNativeOutputMapping* m)
{
    if(!m||!m->generation)return -1;
    for(int i=0;i<CELL_GCM_MAX_IO_MAPPINGS;++i){
        const sys_memory_native_allocation* a=&s_native_io_allocations[i];
        if(s_io_mappings[i].active&&s_native_io_generations[i]==m->generation&&s_io_mappings[i].ea==m->allocation.ea&&s_io_mappings[i].io==m->io&&
           a->ea==m->allocation.ea&&a->size==m->allocation.size&&a->owner==m->allocation.owner&&a->generation==m->allocation.generation&&a->vm_epoch==m->allocation.vm_epoch)return i;
    }
    return -1;
}
s32 cellGcmNativeMapMainMemory(const sys_memory_native_allocation* a,CellGcmNativeOutputMapping* out)
{
    if(!a||!out)return CELL_GCM_ERROR_INVALID_VALUE;
    if(!s_deferred_reports)return CELL_GCM_ERROR_FAILURE;
    if(sys_memory_native_acquire(a)!=CELL_OK)return CELL_GCM_ERROR_FAILURE;
    if(sys_memory_native_mapping_ref(a,1)!=CELL_OK){sys_memory_native_unpin(a);return CELL_GCM_ERROR_FAILURE;}
    cellGcm_rsx_consumer_begin();
    s32 rc=CELL_GCM_ERROR_FAILURE;u32 io=0;
    if(s_gcm_initialized&&s_native_io_generation!=UINT64_MAX&&gcm_reports_sync_barrier()){
        rc=gcm_map_main_host_core(a->ea,a->size,&io,1);
        if(rc==CELL_OK){
            IoMapping* map=find_mapping_by_io(io);size_t i=(size_t)(map-s_io_mappings);
            s_native_io_allocations[i]=*a;s_native_io_generations[i]=++s_native_io_generation;
            *out=(CellGcmNativeOutputMapping){*a,io,s_native_io_generations[i]};
        }
    }
    cellGcm_rsx_consumer_end();
    if(rc!=CELL_OK)(void)sys_memory_native_mapping_ref(a,-1);
    (void)sys_memory_native_unpin(a);return rc;
}
s32 cellGcmNativeUnmapMainMemory(CellGcmNativeOutputMapping* m,CellGcmNativeOutputQuiescent quiet,void* owner)
{
    if(!m||!quiet)return CELL_GCM_ERROR_INVALID_VALUE;
    if(!s_deferred_reports||sys_memory_native_acquire(&m->allocation)!=CELL_OK)return CELL_GCM_ERROR_FAILURE;
    cellGcm_rsx_consumer_begin();s32 rc=CELL_GCM_ERROR_FAILURE;
    int i=native_mapping_index(m);
    if(i>=0&&quiet(owner,m)&&gcm_reports_sync_barrier()){
        IoMapping* map=&s_io_mappings[i];u32 io=map->io,size=map->size;
        clear_offset_table(map->ea,io,size);map->active=0;--s_io_mapping_count;
        s_native_io_generations[i]=0;memset(&s_native_io_allocations[i],0,sizeof(s_native_io_allocations[i]));
        rc=CELL_OK;
    }
    cellGcm_rsx_consumer_end();
    if(rc==CELL_OK)(void)sys_memory_native_mapping_ref(&m->allocation,-1);
    (void)sys_memory_native_unpin(&m->allocation);
    if(rc==CELL_OK)memset(m,0,sizeof(*m));
    return rc;
}
