# Owned macOS digital harness channel

This diagnostic is off by default. Select it with `PAD_FILE_PROTOCOL=D1`,
`PAD_FILE_REQUIRE_FOCUS=1`, an absolute `PAD_FILE` pathname and the existing
`PAD_FILE_ANALOG_NONCE` session token (1–64 ASCII letters, digits, `_` or `-`).
It shares the POSIX A1 diagnostic lock and mailbox; D1 mode does not admit A1
or legacy digital commands. Without D1 selection those paths retain their
existing behavior. Windows focused input and A1 are unchanged.

Publish one complete command atomically in an owned private directory:

```
D1 NONCE SEQUENCE REPORTS DEADLINE_MS PID WINDOW_ID FOCUS_GENERATION MASK
```

All numbers are decimal. Sequence must increase; PID, native parent window
and generation must match current SDK status. Reports are 1–120. Deadline is
an absolute `CLOCK_MONOTONIC` millisecond value, strictly in the next ten
seconds. Mask is the existing 16-bit cellPad encoding: CROSS is 16384
(`DIGITAL2=0x40`); DOWN is 64 (`DIGITAL1=0x40`); START is 8. Reports zero with
mask zero requests release. A new hold cannot replace an active hold.

`PAD_FILE.state` is atomically replaced on a change or after 50 ms during pad
polling. Its JSON fields are `version:1`, `protocol:"D1"`, `nonce`, `pid`,
`window_id`, `focus_generation`, `focused`, `osk_active`, `osk_focused`,
`osk_token` and `clock_ms`. Hosts must pause on missing/stale state and bind
the exact process and native parent window. A nonzero sheet token describes
the current native OSK sheet, independently of its lifecycle-ready log.

AppKit's owner thread publishes key-window/responder/app/session identity;
the guest does not call Cocoa. The opt-in publisher also reads the current
console-session dictionary and expires after 250 ms without a main-thread
refresh. Locked/inactive sessions, a foreign key window, a native sheet or a
stalled publisher do not authorize D1. This does not activate a window, send
host input, grant permissions or implement an unattended locked-session
override. Session dictionary availability and native window behavior still
need platform runtime qualification.

Focus/OSK changes cancel held work and discard queued commands, including on
zero-length drain calls. The first regain poll is cancellation-only. A new
command with current generation is required afterward. D1 owns its virtual
port-zero digital/axis/pressure contribution so unrelated input cannot
contaminate the receipt; other ports and normal mode are unaffected.

Only positive guest packets count toward the report budget. `PAD_FILE.ack`
is atomically replaced after an actual positive neutral packet has been
copied into guest memory. It includes the command's `nonce`, `sequence`,
`pid`, `window_id`, `focus_generation`, `mask`, `requested`, `delivered`,
`clock_ms`, `neutral_delivered:true`, and `status` (`consumed`, `released`,
`canceled` or `expired`), plus version/protocol. Canceled or expired delivery
is partial evidence, not successful interaction. Emptying a mailbox is
admission, never proof of guest consumption or title response.

`tools/test_pad_file_reports.py` exercises real big-endian cellPad packets
with synthetic time/focus/host input. Cocoa changes can be compiled with
`tools/test_macos_window_pad.py --build-only`; no native UI run is needed for
the source/synthetic checks. Game interaction acceptance remains separate.
