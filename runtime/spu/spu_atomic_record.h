/* Optional numeric atomic history. No environment, files, allocation or guest writes. */
#ifndef PS3_SPU_ATOMIC_RECORD_H
#define PS3_SPU_ATOMIC_RECORD_H
#include <stdint.h>
#define PS3_SPU_ATOMIC_RECORD_VERSION 1u
#define PS3_SPU_ATOMIC_RECORD_CAPACITY 256u
#define PS3_SPU_ATOMIC_RECORD_MAX_IMAGES 4u
#ifdef __cplusplus
extern "C" {
#endif

typedef struct ps3_spu_atomic_record_entry {
    uint64_t sequence;
    uint64_t begin_qpc_ns, end_qpc_ns; /* existing SPU host clock, monotonic ns */
    uint64_t context;                /* numeric host context identity */
    uint32_t cmd, line_ea, lsa, word_ea, word_value, atomic_status;
    uint32_t spu_id, context_image_id, code_image_id, ctx_pc, r0_link;
    uint32_t wid;                    /* raw BE32 LS+0x1DC (SPURS wklCurrentId) */
    uint32_t gpr3, gpr4, gpr6, gpr7, gpr8, gpr9, gpr13, gpr80; /* preferred words */
} ps3_spu_atomic_record_entry;

typedef struct ps3_spu_atomic_record_snapshot_data {
    uint32_t version, configured, word_ea, code_image_count;
    uint32_t code_image_ids[PS3_SPU_ATOMIC_RECORD_MAX_IMAGES];
    uint32_t count, skipped;
    uint64_t first_sequence, last_sequence; /* requested retained ticket window */
    uint64_t published, dropped, overwritten; /* cumulative, live best effort */
    ps3_spu_atomic_record_entry records[PS3_SPU_ATOMIC_RECORD_CAPACITY];
} ps3_spu_atomic_record_snapshot_data;

/* Caller MUST configure once before guest threads. IDs match resident_code at
 * the context PC; context image alone never matches. High-EA requests (EAH!=0)
 * are not recorded. Word EA must be 4-byte aligned; count 1..4, IDs nonzero/unique.
 * Returns 0 success, -1 invalid/unsupported atomics, -2 already set.
 * This API does not discover guest-thread lifecycle or enable itself. */
int ps3_spu_atomic_record_configure(uint32_t word_ea,
                                  const uint32_t* code_image_ids, uint32_t count);

/* Never waits: at most 256 slot trylocks, copied in publication-ticket order.
 * Only completed operations are published; in-flight operations are not counted.
 * first/last bound the last 256 tickets, not first-ever events. Busy, dropped or
 * overwritten-during-read slots contribute to per-snapshot skipped; records
 * can have sequence gaps. Counters are not an atomic global cut with writers.
 * Returns 0 also when disabled (configured/count zero), -1 for NULL output.
 * GETLLAR word_value is returned LS after the operation; PUTLLC/UC/QLLUC is
 * proposed LS before it, with actual status afterward. Context PC/link/GPRs
 * are pre-operation snapshots, not an exact instruction location. Timing is
 * perturbed when enabled. 64-bit publication-ticket wrap is unsupported; this
 * is a finite diagnostic. No time cap, reset, logging or guest-memory API.
 * Configure and snapshot preserve errno; snapshots never alter guest context. */
int ps3_spu_atomic_record_snapshot(ps3_spu_atomic_record_snapshot_data* out);

#ifdef __cplusplus
}
#endif
#endif
