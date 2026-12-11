# NV406E semaphore acquire

`SEMAPHORE_ACQUIRE` (NV406E method `0x68`, with the label set by `0x64`) stalls the RSX command
stream until a label holds a value. Titles use it to order RSX work after CPU or SPU work: they
kick SPU jobs over a buffer, put an acquire on the jobs' completion label in the FIFO, then draw
from the buffer. A walker that consumes the acquire at once lets that draw read the buffer while
the jobs still write it.

By default the FIFO walker consumes every acquire at once. A label that nothing the runtime runs
ever writes cannot then stop the walker, and a `RELEASE` is still the half that unblocks a waiting
guest. The switches below make it wait. All of them are off unless set, and all are read once, at
the first acquire whose label does not already match.

| Switch | Effect |
|---|---|
| `GCM_SEMA_ACQUIRE=1` | An acquire whose label does not hold the value stops the pass before it, and the next pass reads it again, as the RSX waits. |
| `GCM_SEMA_ACQUIRE_MS=<ms>` | Bounds one held acquire. When the bound runs out the acquire is consumed and logged (`[SEMA] acquire off=... gave up after ... ms`, the first 12). The bound belongs to the pending command, not to its label and value, which titles reuse every frame. Unset or `0`: no bound. |
| `GCM_SEMA_ACQUIRE_LABELS=<offset>[,<offset>...]` | With `GCM_SEMA_ACQUIRE=1`, only acquires on the listed label offsets (as set by method `0x64`; decimal or `0x` hex, at most 16) hold the walker. An acquire on any other label is consumed at once, as with the switch off. An entry that is not an offset in `0..0xFFFF` is reported and ignored. A list with no valid entry holds on every label. |
| `GCM_SEMA_KICK=1` | With `GCM_SEMA_ACQUIRE=1`: while the walker is held on an acquire, an SPU DMA PUT that lands the wanted value in that label wakes the walker at once, and the walker's idle wait is at most 1 ms. A label set by any other writer (a PPU store, an SPU atomic lock-line store, which the PUT hook does not see) is therefore seen within about a millisecond, instead of at the next kick or idle tick. Needs the native consumer's kick event (`MAG_NATIVE_CONSUMER=1`) for the wake; the 1 ms idle wait applies either way. |
| `GCM_SEMA_STATS=1` | One `[SEMA stats]` line every 5 s (see below). |

The walker prints one `[SEMA] acquire: ...` line naming the held labels, the bound and the kick
when any of the last three switches is set, and says so when `GCM_SEMA_ACQUIRE_LABELS` or
`GCM_SEMA_KICK` is set without `GCM_SEMA_ACQUIRE=1` (both are then inert).

## What stays the same

None of these switches changes the value an acquire waits for or the order of the stream:

- **Scope** decides whether an acquire on a label may hold the walker at all. Use it to keep the
  wait on labels whose producer the title really orders against (a list measured with
  `GCM_SEMA_STATS`), and to stop paying for holds on labels it does not need. A label left out
  of the list behaves exactly as with `GCM_SEMA_ACQUIRE` unset, so a label that needs its wait
  must stay in the list.
- **The kick** changes only how soon the walker notices a write. A kicked pass reads the label
  again and decides again, so a spurious wake costs one pass. A transfer of another value (a
  producer counting towards the wanted one) does not wake it. The walker arms the label before
  it stops and then reads the label once more, so a write that lands in between is not missed
  (it kicks itself). Each pass starts unarmed and arms again only if it stops on an acquire.

## `[SEMA stats]`

Every acquire is counted once, when it is consumed, under its label offset (the first eight labels
seen; the rest share an `other` row):

- `at_once`: the label already held the value, or `GCM_SEMA_ACQUIRE` is off;
- `unscoped`: passed at once because the label is not in `GCM_SEMA_ACQUIRE_LABELS`;
- `satisfied`: held, then the label reached the value;
- `timed_out`: held until `GCM_SEMA_ACQUIRE_MS` ran out;
- `held_ms` and `max_ms`: the walker's total and longest time held on the label.

The line also gives `kicks` (SPU transfers that woke the walker) and `self_kicks` (writes that
landed while it armed). Counters reset after each line. Compare `held_ms` per second with the
frame time to see what a title's acquires cost the walker.

## Tests

- `tools/test_gcm_release_after_fetch.py` runs `test_gcm_sema_acquire_lifetime` on the real
  walker: the wait, the bound, and a bound that belongs to one pending command.
- `tools/test_gcm_sema_scope_kick.py` builds `libs/video/tests/test_gcm_sema_scope_kick.c` on the
  real walker with synthetic command words and a controlled clock, one process per switch set:
  - **scope:** an unlisted label passes at once, listed labels hold until written, the bound still
    applies, and a bad list entry is reported;
  - **kick:** only the wanted value landing on the held label kicks, and only once; transfers next
    to it or of another value do not; the woken pass consumes the acquire; the idle wait is short
    while held and full otherwise; a write landing while the walker arms makes it kick itself;
  - **off:** without `GCM_SEMA_KICK` nothing is armed or kicked, and without `GCM_SEMA_ACQUIRE`
    the kick is inert;
  - **stats:** the counts and held times of one satisfied, one timed-out, one unscoped and one
    at-once acquire.
