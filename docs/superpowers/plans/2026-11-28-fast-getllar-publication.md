# Complete GETLLAR Publication Implementation Plan

> Execute this focused task directly; no application run or SDK adoption.

**Goal:** Preserve complete default GETLLAR reads during a concurrent atomic publication.

**Architecture:** Reuse existing writer ownership around both default reservation paths and copies. Keep the registration shortcut; versioned paths remain independent.

**Tech Stack:** C17, POSIX synthetic fixture, Python subprocess driver.

**Spec:** `docs/superpowers/specs/2026-11-28-fast-getllar-publication-design.md`

## Task

- [x] Add `runtime/spu/tests/test_spu_fast_getllar_publication.c` and `tools/test_spu_fast_getllar_publication.py`. Assert complete128-byte result after a paused actual PUTLLC; verify actual fast-helper result, writer status and reservation state. Cold registration is the control.
- [x] Run before production changes: warm GET returns a mixed line and fails; cold GET passes.
- [x] In `runtime/spu/spu_channels.c`, acquire global ownership before fast re-reservation and release it after both copies/status.
- [x] Verify the regression normally and with UBSan; run critical existing coherence, atomic-publication and recorder checks. Check source-only diff and publish a focused integration PR.

## Review focus

Rearm must occur after acquiring ownership. Warm GET must still establish a valid reservation after an overlapping writer completes. The existing cold path lock order must remain unchanged. The versioned implementation and observer callbacks must remain outside this change. No result establishes an application-specific cause or performance improvement.
