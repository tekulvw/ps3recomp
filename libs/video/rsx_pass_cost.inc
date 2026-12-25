/* Included by rsx_fifo_busy.c, which is also linked by the standalone
 * walker, engine and backend fixtures. Independent of FIFO_BUSY enablement.
 * Sample one complete flip interval per 32. Never timestamp each FIFO word. */
#include "rsx_pass_cost.h"
#include <inttypes.h>

int rsx_pass_enabled;
static uint32_t rp_label;
static atomic_flag rp_lock = ATOMIC_FLAG_INIT;
static struct rp_tag { uint32_t release; unsigned pass, fence; uint64_t flip; } rp_tags[32];
/* Pending tags, loss serial and current picture number share the lock.
 * Workers never read the consumer's private timing or pass state. */
static unsigned rp_pending, rp_peak, rp_requested;
static uint64_t rp_picture, rp_losses;
static atomic_uint rp_mask, rp_active;
static atomic_int rp_bad, rp_claimed;
static FB_TLS int rp_owner;
static struct {
    unsigned run, pass, stage, waits, gpu_waits, idle, backend, draining, after_main, sample;
    uint64_t last, flips, samples, base_ns, progress12, progress20, progress36;
    uint64_t (*now_ns)(void);
    uint64_t ns[RP_COUNT][RP_STAGES], draws[RP_COUNT], runs[RP_COUNT];
    uint32_t seed, pick;
    unsigned shadow_fence, shadows, closing_main;
    unsigned recovering, dirty, main_complete;
} rp;

void rsx_pass_enable(uint32_t label)
{
    rp_label = label;
    rsx_pass_enabled = 1;
    fprintf(stderr, "[rsx pass] enabled label=%x sample=1/32\n", label);
}

static void rp_acquire(void)
{
    while (atomic_flag_test_and_set_explicit(&rp_lock, memory_order_acquire)) {}
}

static void rp_unlock(void)
{
    atomic_flag_clear_explicit(&rp_lock, memory_order_release);
}

/* One diagnostic per transition into quarantine. Snapshot under the lock,
 * print outside it. Disarming is permanent, including through recovery. */
static void rp_fail_unlock(const char* reason, uint32_t io, uint32_t value, uint32_t expected)
{
    if (atomic_exchange(&rp_bad, 1)) { rp_unlock(); return; }
    const uint64_t losses = ++rp_losses, flip = rp_picture;
    const unsigned pending = rp_pending, pass = atomic_load(&rp_active);
    const unsigned mask = atomic_exchange(&rp_mask, 0);
    rp_unlock();
    fprintf(stderr, "[rsx pass] lost synchronization reason=%s label=0x%x io=0x%08x"
            " value=0x%08x expected=0x%08x pending=%u pass=%u flip=%" PRIu64
            " losses=%" PRIu64 " disarmed=%u\n",
            reason, rp_label, io, value, expected, pending, pass, flip, losses, mask);
}

static void rp_fail(const char* reason, uint32_t io, uint32_t value, uint32_t expected)
{
    rp_acquire();
    rp_fail_unlock(reason, io, value, expected);
}

void rsx_pass_fifo_loss(const char* reason, uint32_t get, uint32_t put)
{
    rp_fail(reason, get, get, put);
}

void rsx_pass_tag(uint32_t release, unsigned pass, unsigned fence)
{
    if (!rsx_pass_enabled) return;
    rp_acquire();
    if (atomic_load(&rp_bad)) { rp_unlock(); return; }
    const uint32_t io = release & 0x3fffffffu;
    if (pass < RP_DEPTH || pass > RP_MAIN) {
        rp_fail_unlock("tag-pass", io, pass, RP_MAIN);
        return;
    }
    if ((release & 127) != 12) {
        rp_fail_unlock("tag-alignment", io, release, (release & ~127u) | 12u);
        return;
    }
    if (fence >= 32) {
        rp_fail_unlock("tag-fence", io, fence, 31);
        return;
    }
    for (unsigned i = 0; i < rp_pending; ++i) {
        if (rp_tags[i].release == release) {
            rp_fail_unlock("tag-duplicate", io, release, rp_tags[i].release);
            return;
        }
    }
    if (rp_pending == 32) {
        rp_fail_unlock("tag-overflow", io, release, rp_tags[0].release);
        return;
    }
    rp_tags[rp_pending++] = (struct rp_tag){release, pass, fence, rp_picture};
    if (rp_peak < rp_pending) rp_peak = rp_pending;
    rp_unlock();
}

static unsigned rp_take(uint32_t value)
{
    unsigned pass = RP_UNKNOWN, fence = 0;
    rp_acquire();
    unsigned found = rp_pending;
    for (unsigned i = rp_pending; i > 0; --i) {
        const struct rp_tag tag = rp_tags[i - 1];
        /* Modulo-4 generations include the 3 -> 0 wrap. A skipped tag
         * must not survive long enough to alias a later lap. */
        if (tag.release - value >= 0x80000000u) {
            rp_fail_unlock("tag-passed", value & 0x3fffffffu, value, tag.release);
            return RP_UNKNOWN;
        }
        if (tag.release != value) continue;
        if (rp.run) {
            rp_fail_unlock("overlapping-open", value & 0x3fffffffu, value,
                           rp.run == RP_DEPTH ? 36 : 20);
            return RP_UNKNOWN;
        }
        pass = tag.pass;
        fence = tag.fence;
        found = i - 1;
    }
    if (found < rp_pending) rp_tags[found] = rp_tags[--rp_pending];
    rp_unlock();
    /* Within a contiguous run, an untagged progress marker can also
     * start on a line boundary. It does not consume a shadow slot. */
    if (rp.run) { ++rp.progress12; return RP_UNKNOWN; }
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
    const unsigned stage = rp.gpu_waits ? RP_GPU_WAIT : rp.idle ? RP_IDLE :
        rp.waits ? RP_WAIT : rp.backend ? RP_ENCODE :
        rp.draining ? rp.stage : RP_GAP;
    const unsigned pass = stage == RP_GAP || !rp.draining ? RP_UNKNOWN : rp.pass;
    rp.ns[pass][stage] += now - rp.last;
    rp.last = now;
}

static void rp_select(unsigned pass)
{
    rp_charge();
    rp.pass = rp.run = pass;
    atomic_store_explicit(&rp_active, pass, memory_order_relaxed);
}

/* A tagged stream is contiguous through its terminal. Offset alone
 * is insufficient to establish either boundary. */
void rsx_pass_release(uint32_t label, uint32_t io, uint32_t value, int terminal)
{
    if (label != rp_label || atomic_load(&rp_bad)) return;
    if (!rp_owner) { rp_fail("release-owner", io, value, io); return; }
    if (io != (value & 0x3fffffffu)) {
        if (rp.run) rp_fail("release-address", io, value, (value & 0xc0000000u) | io);
        return;
    }
    const unsigned pos = io & 127;
    if (pos == 12) {
        const unsigned pass = rp_take(value);
        if (rp.run || atomic_load(&rp_bad)) return;
        rp_select(pass);
        rp.after_main = rp.closing_main = 0;
        ++rp.runs[pass];
    } else if (terminal && (pos == 20 || pos == 36)) {
        if (rp.run && (rp.run == RP_DEPTH) != (pos == 36)) {
            rp_fail("terminal-kind", io, value, (value & ~127u) | (rp.run == RP_DEPTH ? 36u : 20u));
            return;
        }
        if (rp.run == RP_MAIN) rp.after_main = rp.main_complete = 1;
        rp.closing_main = 0;
        rp_select(RP_UNKNOWN);
    } else if (rp.run) {
        if (pos == 20) ++rp.progress20;
        if (pos == 36) ++rp.progress36;
    }
}

void rsx_pass_reference(void)
{
    if (rp_owner && rp.run == RP_MAIN) {
        rp_select(RP_UNKNOWN);
        rp.after_main = rp.closing_main = rp.main_complete = 1;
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

static void rp_wait(unsigned* depth, int begin)
{
    if (!rp_owner || !rp.sample) return;
    rp_charge();
    if (begin) ++*depth;
    else if (*depth) --*depth;
}

void rsx_pass_wait(int begin) { rp_wait(&rp.waits, begin); }
void rsx_pass_gpu_wait(int begin) { rp_wait(&rp.gpu_waits, begin); }

/* The FIFO owner borrows the trace clock, including for the first report
 * after the dump. A standalone counter run has no trace identity. */
void rsx_pass_trace_clock(uint64_t base_ns, uint64_t (*now_ns)(void))
{
    if (!rp_owner || rp.now_ns) return;
    rp.base_ns = base_ns;
    rp.now_ns = now_ns;
}

static void rp_event(int category, int begin)
{
    if (category == RSX_FIFO_BUSY_DRAIN && begin && !rp_owner) {
        if (atomic_exchange(&rp_claimed, 1)) { rp_fail("drain-owner", 0, 2, 1); return; }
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

static char* rp_arm_file;
static uint64_t rp_seen[RP_COUNT], rp_skipped[RP_COUNT], rp_reports[RP_COUNT];

static int rp_exists(const char* path)
{
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

int rsx_pass_ablate(const char* mode, const char* arm_file)
{
    if (!rsx_pass_enabled || rp_requested || !mode || !arm_file || !*arm_file ||
        rp_exists(arm_file)) return 0;
    unsigned mask = 1u << RP_MAIN;
    if (!strcmp(mode, "world")) mask = (2u << RP_MAIN) - 2u;
    else if (!strcmp(mode, "depth-main")) mask |= 1u << RP_DEPTH;
    else if (strcmp(mode, "main")) return 0;
    rp_arm_file = malloc(strlen(arm_file) + 1);
    if (!rp_arm_file) return 0;
    memcpy(rp_arm_file, arm_file, strlen(arm_file) + 1);
    rp_requested = mask;
    fprintf(stderr, "[rsx pass] requested=%s awaiting arm file\n", mode);
    return 1;
}

void rsx_pass_report_seen(void)
{
    if (rp_owner) ++rp_reports[rp.closing_main ? RP_MAIN : rp.run];
}

int rsx_pass_skip(void)
{
    if (!rp_owner || !rp.draining) return 0;
    ++rp_seen[rp.run];
    if (!(atomic_load(&rp_mask) & (1u << rp.run)) || atomic_load(&rp_bad))
        return 0;
    ++rp_skipped[rp.run];
    return 1;
}

static void rp_report(uint64_t losses, unsigned peak, unsigned mask, uint64_t now)
{
    static const char* const names[] = {
        "unassigned", "DepthNormal", "Other", "Shadow0", "Shadow1", "Main", "post", "UI"
    };
    for (unsigned i = 0; i < RP_COUNT; ++i) {
        const uint64_t* n = rp.ns[i];
        fprintf(stderr, "[rsx pass] flip=%" PRIu64 " samples=%" PRIu64 " bad=%u pass=%s"
                " runs=%" PRIu64 " ends=%" PRIu64 " fifo_ns=%" PRIu64 " vertex_ns=%" PRIu64
                " bind_ns=%" PRIu64 " encode_ns=%" PRIu64 " wait_ns=%" PRIu64 " gap_ns=%" PRIu64
                " gpu_wait_ns=%" PRIu64 " idle_ns=%" PRIu64 " base_ns=%" PRIu64 " now_ns=%" PRIu64
                " seen=%" PRIu64 " skipped=%" PRIu64 " reports=%" PRIu64 " mask=%u"
                " losses=%" PRIu64 " sync=%u peak=%u"
                " progress12=%" PRIu64 " progress20=%" PRIu64 " progress36=%" PRIu64 "\n",
                rp.flips, rp.samples, rp.dirty, names[i], rp.runs[i], rp.draws[i],
                n[RP_FIFO], n[RP_VERTEX], n[RP_BIND], n[RP_ENCODE], n[RP_WAIT], n[RP_GAP],
                n[RP_GPU_WAIT], n[RP_IDLE], rp.base_ns, now,
                rp_seen[i], rp_skipped[i], rp_reports[i], mask, losses, !rp.recovering, peak,
                rp.progress12, rp.progress20, rp.progress36);
    }
}

/* Pending future work is normal across flips. Bound orphan lifetime even
 * if the queue stops issuing openings entirely. This is a diagnostic limit,
 * not an assertion about maximum GPU latency. */
static void rp_expire(void)
{
    rp_acquire();
    for (unsigned i = 0; i < rp_pending; ++i) {
        const struct rp_tag tag = rp_tags[i];
        if (rp_picture - tag.flip >= 32) {
            rp_fail_unlock("tag-expired", tag.release & 0x3fffffffu, tag.release, tag.release);
            return;
        }
    }
    rp_unlock();
}

static void rp_flip(void)
{
    if (!rp_owner) { rp_fail("flip-owner", 0, 0, 1); return; }
    rp_charge();
    rp.samples += rp.sample;
    rp.sample = 0;
    if (rp.run) rp_fail("open-at-flip", 0, rp.run, RP_UNKNOWN);
    rp_expire();
    rp_select(RP_UNKNOWN);
    rp.after_main = rp.closing_main = rp.shadow_fence = rp.shadows = 0;

    /* Cut the queue and timing interval together. The first fresh tagged
     * Main must finish in a clean picture before arming becomes possible. */
    const int report = rp.flips && !(rp.flips % 128);
    rp_acquire();
    const uint64_t now = report && rp.now_ns ? rp.now_ns() : 0;
    const unsigned lost = atomic_load(&rp_bad);
    const unsigned recovered = !lost && rp.recovering && rp.main_complete;
    if (lost) {
        rp_pending = 0;
        rp.recovering = 1;
        atomic_store(&rp_bad, 0);
    }
    rp.dirty |= rp.recovering;
    if (recovered) rp.recovering = 0;
    rp.main_complete = 0;
    const uint64_t losses = rp_losses;
    const unsigned peak = rp_peak, mask = atomic_load(&rp_mask);
    rp_picture = rp.flips + 1;
    rp_unlock();

    if (recovered)
        fprintf(stderr, "[rsx pass] RECOVERED flip=%" PRIu64 " losses=%" PRIu64 "\n",
                rp.flips, losses);
    if (report) {
        rp_report(losses, peak, mask, now);
        rp.dirty = 0;
    }
    if (rp_arm_file && !rp.recovering && !(rp.flips % 16) && rp_exists(rp_arm_file)) {
        rp_acquire();
        const int arm = !atomic_load(&rp_bad) && rp_losses == losses;
        if (arm) atomic_store(&rp_mask, rp_requested);
        rp_unlock();
        if (arm) {
            free(rp_arm_file);
            rp_arm_file = NULL;
            fprintf(stderr, "[rsx pass] ARMED flip=%" PRIu64 " mask=%u"
                    " base_ns=%" PRIu64 " now_ns=%" PRIu64 " INVALID PICTURE\n",
                    rp.flips, rp_requested, rp.base_ns, rp.now_ns ? rp.now_ns() : 0);
        }
    }
    if (!(rp.flips % 32)) {
        rp.seed = rp.seed * 1664525u + 1013904223u;
        rp.pick = rp.seed >> 27;
    }
    rp.sample = rp.flips++ % 32 == rp.pick;
    if (rp.sample) rp.last = default_clock();
}
