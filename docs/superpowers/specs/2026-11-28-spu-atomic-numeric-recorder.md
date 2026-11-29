# Finite numeric SPU atomic history

The recorder observes one caller-selected aligned guest word and at most four
caller-selected resident code image IDs. It is off until a controller configures
it once before guest threads. It has no environment control, allocator, file or
logging path and performs no guest writes. Existing MFC atomic operations and
coherence callbacks execute exactly once, with their original inputs and results.

The existing MFC command bracket captures a small pre-operation record only when
enabled and matching the128-byte line and resident-code ownership at the context
PC. Context image alone is insufficient. The 32-bit watched-word API declines any
request with nonzero EAH. GETLLAR records the returned LS word;
conditional/unconditional stores record the proposed LS word before the operation
and the resulting atomic status after it. Selected registers are preferred numeric
words, including gpr80; no register array or LS dump is captured. Workload ID is
explicitly the raw generic SPURS field at LS+0x1DC. PC is a context snapshot,
not an independently reconstructed instruction address.

A static 256-slot rolling ring retains the latest publication tickets without a
time or first-event cap. Each slot has a nonblocking integer trylock. Completed
writers reserve a ticket, try its slot once and either publish or count a drop;
an older delayed writer never replaces a newer ticket. Readers take at most 256
trylocks and never wait. Records are returned in ticket order, with requested
window bounds, cumulative published/dropped/overwritten counters and per-snapshot
skipped slots. The snapshot is best effort while writers run; counters are not an
atomic global cut. First-ever entries are unavailable after overwrite.
Uncompleted operations are not published or counted; this cannot prove absence
of an in-flight atomic operation.
64-bit publication-ticket wrap is not supported by this finite diagnostic.

No ring lock spans the actual atomic operation. Slot locking only protects plain
record copying/publication. Default off adds one state check to the existing
atomic-command bracket and no context/header/generated ABI changes. Enabled
timestamps and copies perturb diagnostic timing; there is no performance claim.
Timestamps use the existing SPU host clock (QPC on Windows, monotonic raw on
macOS, monotonic on Linux), normalized to nanoseconds with arbitrary origin.
Recorder work preserves errno across itself while preserving errno produced by
the underlying atomic operation.

The public contract is `runtime/spu/spu_atomic_record.h`. Configuration is immutable
and the caller owns lifecycle admission. Synthetic fixtures use the real channel
and coherent atomic implementation; they cover default equivalence, filtering,
success/failure, proposed versus returned data, wrap, bounds and contention.


## Explicit reservation-word-change extension

`PS3_SPU_ATOMIC_RECORD_HAS_CONFIGURE_EX` advertises `configure_ex`, with the same
once-before-threads lifecycle. Flags zero and the original `configure` retain the
strict resident-only filter. The only accepted bit is
`PS3_SPU_ATOMIC_RECORD_INCLUDE_OTHER_PUT_WORD_CHANGES`; unknown bits reject before
configuration. VERSION1 and record/snapshot struct layouts are unchanged.

With that bit, an unselected PUTLLC is additionally eligible when its proposed
watched BE32 word differs from the saved `ctx->resv_line` word and `resv_ea` matches
the requested aligned line. Reservation validity is not required, so a failed
attempt after a peer invalidation remains visible. This does not admit unselected
GETLLAR or unconditional stores. An actual resident code ID remains in the record;
zero means no resident range matched the context PC, not an inferred policy ID.

The comparison is against the saved reservation snapshot, not guest memory
immediately before the PUT. It cannot establish all-writer coverage or a committed
word change: the proposed value and resulting status must be read together. The
completed-operation publication, ring loss and timing limitations above still
apply. No reservation, context or guest state is modified by this extension.
