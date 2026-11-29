# SPU atomic numeric recorder implementation plan

**Goal:** Retain the last256 filtered numeric producer atomics without hot I/O.

**Spec:** `docs/superpowers/specs/2026-11-28-spu-atomic-numeric-recorder.md`.

**Architecture:** New standalone C API header, private static ring implementation
in `spu_channels.c`, and enabled-only capture at its existing MFC atomic bracket.
No context/common-header, generated code, dispatcher or scheduler changes.

- [x] Write a real-channel driver with missing-API fallback; observe runtime RED.
- [x] Implement immutable configuration and a bounded nonblocking rolling ring.
- [x] Capture pre-operation proposed values/registers and post-operation results.
- [x] Verify default equivalence, resident/line filters, failure, wrap and bounds.
- [x] Verify concurrent reader/writer safety and deterministic drops without blocking guest operations.
- [x] Run focused real-atomic/coherence checks and sanitizers; publish source PR
  into `codex/retail-v2.12`, without merging or adopting an SDK/native build.

## Follow-up: explicit reservation-word-change coverage

- [x] Add real-channel tests that fail without configure_ex: unselected changed
  conditional PUT succeeds/is retained, failed attempt is retained, unchanged
  PUT and unselected GET/UC are excluded. Verify flags zero and legacy API remain
  strict, unknown bits fail, and selected job coverage is unchanged.
- [x] Add HAS_CONFIGURE_EX plus one flag, retaining VERSION1 and both struct ABIs.
  Configure once as before; compare proposed watched word to saved reservation
  bytes before PUTLLC, not live memory. Keep publication/outcome logic unchanged.
- [x] Run the focused driver and UBSan modes, inspect diff, publish a follow-up
  commit without rewriting the original qualified recorder commit.
