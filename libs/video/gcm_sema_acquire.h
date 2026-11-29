/* When an NV406E SEMAPHORE_ACQUIRE holds the FIFO walker.
 *
 * On the RSX an acquire stalls the command stream until the label holds the
 * wanted value. A title uses that to order RSX work after CPU or SPU work: it
 * kicks SPU jobs over a buffer, puts an acquire on the jobs' completion label
 * in the FIFO, then draws from the buffer. Consuming the acquire at once lets
 * the draw read the buffer while the jobs still write it.
 *
 * Waiting on every acquire is not safe here either: some labels have no
 * producer the runtime runs yet, and an unbounded wait on one stops the walker
 * for good. So the walker waits only on a label it has seen a producer write,
 * and only for a bounded time:
 *
 *  - A label counts as produced once its value at an acquire differs from the
 *    value the walker first saw there, or once a wait on it was satisfied.
 *    Until then an acquire that does not match is passed, as before.
 *  - An acquire on a produced label that does not match waits, up to
 *    `bound_ms` (0 waits without limit). When the bound runs out the acquire
 *    is passed and counted as a timeout.
 *  - A label whose waits time out GCM_SEMA_DEMOTE_AFTER times in a row is
 *    demoted: later acquires on it pass, as for a label with no producer.
 *
 * Modes (GCM_SEMA_ACQUIRE): 0 passes every acquire (the old default), 1 waits
 * on every acquire with the bound (the old opt-in), 2 is the rule above (the
 * default). The state is plain data so tests can drive it without a FIFO. */
#ifndef PS3RECOMP_GCM_SEMA_ACQUIRE_H
#define PS3RECOMP_GCM_SEMA_ACQUIRE_H
#include <stdint.h>
#include <string.h>

#define GCM_SEMA_LABELS        4096u   /* 64 KiB label window, 16 bytes a label */
#define GCM_SEMA_DEMOTE_AFTER  3u
#define GCM_SEMA_DEFAULT_MS    100u

enum { GCM_SEMA_MODE_OFF = 0, GCM_SEMA_MODE_ALL = 1, GCM_SEMA_MODE_PRODUCED = 2 };
enum { GCM_SEMA_PASS = 0, GCM_SEMA_WAIT = 1 };

/* Why an acquire was passed or held, for counters and the one-line logs. */
enum {
    GCM_SEMA_WHY_MATCH = 0,      /* the label holds the value                */
    GCM_SEMA_WHY_OFF,            /* mode 0                                   */
    GCM_SEMA_WHY_NO_PRODUCER,    /* nothing seen writing this label yet      */
    GCM_SEMA_WHY_DEMOTED,        /* waits on it kept timing out              */
    GCM_SEMA_WHY_TIMEOUT,        /* this wait ran out of time                */
    GCM_SEMA_WHY_WAITING,        /* held                                     */
    GCM_SEMA_WHY_COUNT
};

typedef struct {
    uint8_t  seen[GCM_SEMA_LABELS];
    uint8_t  produced[GCM_SEMA_LABELS];
    uint8_t  demoted[GCM_SEMA_LABELS];
    uint8_t  timeouts[GCM_SEMA_LABELS];      /* consecutive */
    uint32_t first[GCM_SEMA_LABELS];
    /* The wait in progress: one acquire at a time holds the walker. */
    int      waiting;
    uint32_t wait_label, wait_value;
    uint64_t wait_t0_ms;
    uint64_t count[GCM_SEMA_WHY_COUNT];
    uint64_t satisfied;                       /* waits that ended on a match */
    uint64_t waits;                           /* waits started               */
    uint64_t wait_ms;                         /* time held, ended waits only */
} gcm_sema_acquire_state;

static inline void gcm_sema_acquire_reset(gcm_sema_acquire_state* s)
{
    memset(s, 0, sizeof *s);
}

static inline uint32_t gcm_sema_label_index(uint32_t offset)
{
    return (offset & 0xFFFFu) >> 4;
}

/* One look at an acquire of `wanted` on the label at `offset`, whose memory
 * holds `now_value` at `now_ms`. Returns GCM_SEMA_WAIT to hold the walker
 * (the caller re-runs the acquire on a later pass) or GCM_SEMA_PASS to
 * consume it; *why says which rule decided. */
static inline int gcm_sema_acquire_decide(gcm_sema_acquire_state* s, int mode,
                                          uint32_t offset, uint32_t now_value,
                                          uint32_t wanted, uint64_t now_ms,
                                          uint32_t bound_ms, int* why)
{
    const uint32_t i = gcm_sema_label_index(offset);
    int w;
    if (!s->seen[i]) { s->seen[i] = 1; s->first[i] = now_value; }
    else if (now_value != s->first[i]) s->produced[i] = 1;

    const int this_wait = s->waiting && s->wait_label == i && s->wait_value == wanted;
    if (now_value == wanted) {
        if (this_wait) {
            s->satisfied++;
            s->wait_ms += now_ms - s->wait_t0_ms;
            s->produced[i] = 1;
            s->timeouts[i] = 0;
        }
        if (s->waiting && s->wait_label == i) s->waiting = 0;
        w = GCM_SEMA_WHY_MATCH;
        goto pass;
    }
    if (mode == GCM_SEMA_MODE_OFF) { w = GCM_SEMA_WHY_OFF; goto pass; }
    if (mode != GCM_SEMA_MODE_ALL) {
        if (s->demoted[i]) { w = GCM_SEMA_WHY_DEMOTED; goto pass; }
        if (!s->produced[i]) { w = GCM_SEMA_WHY_NO_PRODUCER; goto pass; }
    }
    if (!this_wait) {
        s->waits++;
        s->waiting = 1; s->wait_label = i; s->wait_value = wanted; s->wait_t0_ms = now_ms;
    }
    if (bound_ms && now_ms - s->wait_t0_ms >= bound_ms) {
        s->waiting = 0;
        s->wait_ms += now_ms - s->wait_t0_ms;
        if (mode != GCM_SEMA_MODE_ALL && ++s->timeouts[i] >= GCM_SEMA_DEMOTE_AFTER)
            s->demoted[i] = 1;
        w = GCM_SEMA_WHY_TIMEOUT;
        goto pass;
    }
    s->count[GCM_SEMA_WHY_WAITING]++;
    if (why) *why = GCM_SEMA_WHY_WAITING;
    return GCM_SEMA_WAIT;
pass:
    s->count[w]++;
    if (why) *why = w;
    return GCM_SEMA_PASS;
}

#endif
