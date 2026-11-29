# Marked-line scalar read implementation plan

**Goal:** Correct scalar observations of an already marked line during an actual
MFC conditional line publication, preserving unmarked fast reads.

- [x] Reproduce RED with a real MFC PUTLLC controlled partial copy and actual
  out-of-line PPU scalar accessors, using manufactured count/held-slot states.
- [x] Add standalone bitmap/copy API; integrate all out-of-line8/16/32/64 reads.
  Add default-lock ownership and honor version host-section line ownership.
- [x] Verify both coherence schemes, fast/slow builds, reservation invariance,
  owned-section no-deadlock, cross-line scalar coverage and existing equivalence.
- [x] Inspect source/diff/privacy and publish a focused integration PR, keeping
  recorder200 and root/native/source adoption unchanged.
