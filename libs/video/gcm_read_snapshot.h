/* Optional host diagnostic. Merely linking this API enables no observation. */
#ifndef PS3_GCM_READ_SNAPSHOT_H
#define PS3_GCM_READ_SNAPSHOT_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PS3_GCM_READ_SNAPSHOT_VERSION 1u
#define PS3_GCM_READ_SNAPSHOT_TRACE_CAPACITY 4u
#define PS3_GCM_READ_SNAPSHOT_OK 0
#define PS3_GCM_READ_SNAPSHOT_FIFO_BUSY 1
#define PS3_GCM_READ_SNAPSHOT_REF_BUSY 2
#define PS3_GCM_READ_SNAPSHOT_UNAVAILABLE 3
#define PS3_GCM_READ_SNAPSHOT_INVALID (-1)
#define PS3_GCM_READ_SNAPSHOT_VALID_CONTROL 1u
#define PS3_GCM_READ_SNAPSHOT_VALID_FIFO 2u
#define PS3_GCM_READ_SNAPSHOT_VALID_REF 4u
#define PS3_GCM_READ_SNAPSHOT_VALID_TRACE 8u
#define PS3_GCM_READ_SNAPSHOT_VALID_REF_NEXT 16u
#define PS3_GCM_READ_SNAPSHOT_VALID_REF_LAST 32u

typedef struct ps3_gcm_read_snapshot_trace {
    uint32_t io, header;
} ps3_gcm_read_snapshot_trace;
typedef struct ps3_gcm_read_snapshot_data {
    uint32_t version, struct_size, validity, current_racy;
    uint32_t control_ea, control_put, control_get, control_ref;
    uint32_t internal_get, calloff, context_ea, checked_failed;
    uint32_t deferred_reports; /* Number of queued deferred reports. */
    uint32_t ref_qhead, ref_qtail, ref_pending, ref_next, ref_last;
    uint32_t trace_count;
    uint32_t reserved; /* Zero; keeps the uint64 fields at explicit offsets. */
    uint64_t ref_pub_count, checked_receipt;
    ps3_gcm_read_snapshot_trace trace[PS3_GCM_READ_SNAPSHOT_TRACE_CAPACITY];
} ps3_gcm_read_snapshot_data;

/* Requires caller-owned live initialized VM lifetime: no concurrent teardown,
 * unmap, or change of vm_base/VM size/injection base. This is the existing GCM
 * initialized-control storage contract, not a mapping/readability probe.
 *
 * Attempts existing FIFO then REF locks once each; never waits for either.
 * No decoding, publication, flush, backend callback, VM helper, guest write,
 * environment read, or new per-command tracking occurs. errno is preserved.
 * The snapshot is current/racy: guest PUT stores and other writers need not
 * take these locks; no cross-thread/atomic coherence guarantee is added.
 *
 * out_size >= sizeof(*out) accepts this version and leaves any tail untouched.
 * Otherwise INVALID zeroes only min(out_size,sizeof(*out)) bytes. Full outputs
 * are always initialized with version/struct_size/current_racy, but only OK
 * exposes valid metadata; errors contain no partial snapshot. Queue next/last
 * denote oldest/newest PENDING values, available only with their validity bit.
 * Trace is oldest-to-newest, at most four existing decoder records. The
 * existing uint32 decoder index wraps; no new lifetime counter is maintained.
 */
int ps3_gcm_read_snapshot(ps3_gcm_read_snapshot_data* out, uint32_t out_size);
#ifdef __cplusplus
}
#endif
#endif
