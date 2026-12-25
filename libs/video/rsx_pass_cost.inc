/* Included by rsx_fifo_busy.c, which is also linked by the standalone
 * walker, engine and backend fixtures. Independent of FIFO_BUSY enablement.
 * Sample one complete flip interval per 32. Never timestamp each FIFO word. */
#include "rsx_pass_cost.h"
#include <inttypes.h>

int rsx_pass_enabled;
static uint32_t rp_label;
static atomic_flag rp_lock = ATOMIC_FLAG_INIT;
static struct rp_tag { uint32_t release; unsigned pass, fence; } rp_tags[32];
static unsigned rp_pending;
static atomic_int rp_bad, rp_claimed;
static FB_TLS int rp_owner;
static struct {
    unsigned run, pass, stage, waits, backend, draining, after_main, sample;
    uint64_t last, flips, samples;
    uint64_t ns[RP_COUNT][RP_STAGES], draws[RP_COUNT], runs[RP_COUNT];
    uint32_t seed, pick;
    unsigned shadow_fence, shadows;
} rp;

void rsx_pass_enable(uint32_t label)
{
    rp_label = label;
    rsx_pass_enabled = 1;
    fprintf(stderr, "[rsx pass] enabled label=%x sample=1/32\n", label);
}

void rsx_pass_lost(void)
{
    if (!atomic_exchange(&rp_bad, 1))
        fprintf(stderr, "[rsx pass] lost synchronization, discard run\n");
}

/* Multiple producers, very short critical sections, no lock around the
 * original job. Never overwrite an old tag on wrap or buffer exhaustion. */
void rsx_pass_tag(uint32_t release, unsigned pass, unsigned fence)
{
    if (!rsx_pass_enabled || atomic_load(&rp_bad)) return;
    while (atomic_flag_test_and_set_explicit(&rp_lock, memory_order_acquire)) {}
    int bad = rp_pending == 32 || pass < RP_DEPTH || pass > RP_MAIN ||
              (release & 127) != 12 || fence >= 32;
    for (unsigned i = 0; i < rp_pending; ++i)
        if (rp_tags[i].release == release) bad = 1;
    if (!bad) rp_tags[rp_pending++] = (struct rp_tag){release, pass, fence};
    atomic_flag_clear_explicit(&rp_lock, memory_order_release);
    if (bad) rsx_pass_lost();
}

static unsigned rp_take(uint32_t value)
{
    unsigned pass = RP_UNKNOWN, fence = 0;
    while (atomic_flag_test_and_set_explicit(&rp_lock, memory_order_acquire)) {}
    for (unsigned i = 0; i < rp_pending; ++i) {
        if (rp_tags[i].release != value) continue;
        pass = rp_tags[i].pass;
        fence = rp_tags[i].fence;
        rp_tags[i] = rp_tags[--rp_pending];
        break;
    }
    atomic_flag_clear_explicit(&rp_lock, memory_order_release);
    // Slot numbering varies. Only a Depth-led consecutive pair establishes
    // the two cascades. Never infer a pass from an absolute slot alone.
    if (pass == RP_DEPTH) {
        rp.shadows = 0;
        rp.shadow_fence = fence + 1;
    } else if (pass == RP_OTHER) {
        if (rp.shadow_fence == fence) ++rp.shadow_fence;
        else rp.shadow_fence = 0;
    } else if (pass == RP_SHADOW0) {
        if (!rp.shadow_fence || rp.shadow_fence != fence || rp.shadows >= 2) {
            rp.shadow_fence = 0;
            return RP_UNKNOWN;
        }
        ++rp.shadow_fence;
        if (rp.shadows++) return RP_SHADOW1;
    } else rp.shadow_fence = 0;
    return pass;
}

static void rp_charge(void)
{
    if (!rp.sample) return;
    const uint64_t now = default_clock();
    const unsigned stage = rp.waits ? RP_WAIT : rp.backend ? RP_ENCODE :
        rp.draining ? rp.stage : RP_GAP;
    const unsigned pass = stage == RP_GAP || !rp.draining ? RP_UNKNOWN : rp.pass;
    rp.ns[pass][stage] += now - rp.last;
    rp.last = now;
}

static void rp_select(unsigned pass)
{
    rp_charge();
    rp.pass = rp.run = pass;
}

/* Opening, terminal and periodic releases occupy different positions in
 * 128-byte chunks. Wrap markers do not end a run. Untagged writers are real
 * work too. A second opening never inherits a previous run's identity. */
void rsx_pass_release(uint32_t label, uint32_t io, uint32_t value)
{
    if (label != rp_label) return;
    if (!rp_owner || io != (value & 0x3fffffffu)) {
        if (rp_owner && !rp.run) return;
        rsx_pass_lost();
        return;
    }
    const unsigned pos = io & 127;
    if (pos == 12) {
        if (rp.run) rsx_pass_lost();
        unsigned pass = rp_take(value);
        if (atomic_load(&rp_bad)) pass = RP_UNKNOWN;
        rp_select(pass);
        rp.after_main = 0;
        ++rp.runs[pass];
    } else if (pos == 20 || pos == 36) {
        if (rp.run && (rp.run == RP_DEPTH) != (pos == 36)) rsx_pass_lost();
        if (rp.run == RP_MAIN) rp.after_main = 1;
        rp_select(RP_UNKNOWN);
    }
}

void rsx_pass_reference(void)
{
    if (rp_owner && rp.run == RP_MAIN) {
        rp_select(RP_UNKNOWN);
        rp.after_main = 1;
    }
}

int rsx_pass_draw_begin(void)
{
    if (!rp_owner || !rp.draining || !rp.sample) return 0;
    rp_charge();
    rp.stage = RP_VERTEX;
    return 1;
}

int rsx_pass_after_main(void) { return rp.after_main; }

/* Only post-Main draws have target-based proxy labels. A display copy
 * without blending is ambiguous. Never use these guesses for ownership. */
void rsx_pass_target(int display, int blended)
{
    if (!rp.run && rp.after_main) {
        rp_charge();
        rp.pass = !display ? RP_POST : blended ? RP_UI : RP_UNKNOWN;
    }
}

void rsx_pass_stage(unsigned stage)
{
    rp_charge();
    rp.stage = stage;
}

void rsx_pass_draw_end(void)
{
    rp_charge();
    ++rp.draws[rp.pass];
    rp.pass = rp.run;
    rp.stage = RP_FIFO;
}

void rsx_pass_wait(int begin)
{
    if (!rp_owner || !rp.sample) return;
    rp_charge();
    if (begin) ++rp.waits;
    else if (rp.waits) --rp.waits;
}

static void rp_event(int category, int begin)
{
    if (category == RSX_FIFO_BUSY_DRAIN && begin && !rp_owner) {
        if (atomic_exchange(&rp_claimed, 1)) { rsx_pass_lost(); return; }
        rp_owner = 1;
    }
    if (!rp_owner) return;
    if (category == RSX_FIFO_BUSY_DRAIN) {
        rp_charge();
        rp.draining = begin;
    } else if (rp.sample) {
        if (category == RSX_FIFO_BUSY_LEASE_WAIT || category == RSX_FIFO_BUSY_DRAWABLE)
            rsx_pass_wait(begin);
        else if (category == RSX_FIFO_BUSY_FLUSH || category == RSX_FIFO_BUSY_PRESENT ||
                 category == RSX_FIFO_BUSY_PRESENT_HOST) {
            rp_charge();
            if (begin) ++rp.backend;
            else if (rp.backend) --rp.backend;
        }
    }
}

static void rp_report(void)
{
    static const char* const names[] = {
        "unassigned", "DepthNormal", "Other", "Shadow0", "Shadow1", "Main", "post", "UI"
    };
    for (unsigned i = 0; i < RP_COUNT; ++i) {
        const uint64_t* n = rp.ns[i];
        fprintf(stderr, "[rsx pass] flip=%" PRIu64 " samples=%" PRIu64 " bad=%d pass=%s"
                " runs=%" PRIu64 " ends=%" PRIu64 " fifo_ns=%" PRIu64 " vertex_ns=%" PRIu64
                " bind_ns=%" PRIu64 " encode_ns=%" PRIu64 " wait_ns=%" PRIu64 " gap_ns=%" PRIu64 "\n",
                rp.flips, rp.samples, atomic_load(&rp_bad), names[i], rp.runs[i], rp.draws[i],
                n[RP_FIFO], n[RP_VERTEX], n[RP_BIND], n[RP_ENCODE], n[RP_WAIT], n[RP_GAP]);
    }
}

static void rp_flip(void)
{
    if (!rp_owner) { rsx_pass_lost(); return; }
    rp_charge();
    rp.samples += rp.sample;
    rp.sample = 0;
    if (rp.run) rsx_pass_lost();
    rp_select(RP_UNKNOWN);
    rp.after_main = 0;
    rp.shadow_fence = 0;
    if (rp.flips && !(rp.flips % 128)) rp_report();
    if (!(rp.flips % 32)) {
        rp.seed = rp.seed * 1664525u + 1013904223u;
        rp.pick = rp.seed >> 27;
    }
    rp.sample = rp.flips++ % 32 == rp.pick;
    if (rp.sample) rp.last = default_clock();
}
