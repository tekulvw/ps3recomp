# Owned macOS PAD_FILE implementation plan

**Goal:** Add the approved default-off D1 digital harness channel, preserving legacy and A1 behavior.

**Design:** One owned mailbox and existing diagnostic serialization lock. Commands bind nonce, PID, native parent window, focus generation, monotonic deadline and sequence. Focus/OSK transitions cancel held and queued input. A terminal receipt follows the actual positive neutral guest packet.

- [x] Extend the synthetic real-cellPad fixture with D1 identity, report accounting, cancellation, stale generation, expiry and incompatible-command checks; observe failure first.
- [x] Implement bounded D1 parsing/state/file IO and source-published macOS focus/OSK snapshots. Retain default paths unchanged.
- [x] Run focused synthetic input and OSK checks; compile Cocoa changes without opening native UI.
- [x] Document the exact protocol, source identities and limitations for the coordinating harness owner; prepare focused SDK source PR.

No game launches, input events, UI control, release actions or changes to the build SDK are part of this task.
