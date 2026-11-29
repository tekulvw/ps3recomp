# NV406E semaphore acquire

`SEMAPHORE_ACQUIRE` stalls the RSX command stream until a label holds a value. Titles use it to
order RSX work after CPU or SPU work. A typical sequence:

1. Kick SPU jobs over a buffer in main memory.
2. Put an acquire on the jobs' completion label in the FIFO.
3. Draw from the buffer.

The FIFO walker used to consume every acquire at once unless `GCM_SEMA_ACQUIRE=1` was set. A
draw after an acquire could then read the buffer while the jobs were still writing it.

MAG retail 2.12 hits this. Its SPU morphological anti-aliasing (MLAA) works in place on a main-memory
copy of the scene, and the tonemap composite then samples that copy. Frames that sample it too
early show 128x128 blocks in the top-left of the screen. Those are blocks the vertical pass still
holds transposed in place. inFAMOUS 2's SPU lighting is ordered the same way.

## What the walker does now

`libs/video/gcm_sema_acquire.h` decides each acquire. The rules:

- **Labels that may hold the walker:** only a label a producer has been seen writing. That means
  its value at an acquire differed from the value the walker first saw there, or an earlier wait
  on it ended on a match. A label with no producer yet passes, as before, so a label nothing
  services cannot stop the walker.
- **Bounded waits:** a wait lasts up to `GCM_SEMA_ACQUIRE_MS`, which defaults to 100 ms. The
  walker re-reads the acquire on each pass. When the bound runs out, the acquire is passed and
  logged (`[SEMA] acquire off=... gave up after ... ms`). The log shows the first 12 timeouts.
- **Demotion:** a label whose waits time out three times in a row is demoted. Later acquires on it
  pass at once, and the log line says so. A wait that ends on a match resets that count.

While the walker waits it holds `get` at the acquire. This is the same stop
`GCM_SEMA_ACQUIRE=1` always made, and the stuck-`get` recovery already treats it as a wait.

| `GCM_SEMA_ACQUIRE` | Behaviour | Default bound |
|---|---|---|
| unset or `2` | waits on labels a producer writes, demotes labels that keep timing out | 100 ms |
| `1` | waits on every acquire, never demotes (the old opt-in) | none, unless `GCM_SEMA_ACQUIRE_MS` is set |
| `0` | never waits (the old default) | none |

The walker prints the mode and the bound once, at the first acquire. `GCM_SEMA_STATS=1` adds a
line every 5 s (`[SEMA stats]`) with these counts:

- acquires that matched at once;
- acquires passed for want of a producer, by demotion, or because the mode is off;
- waits started, and how many of them were satisfied or timed out;
- the total time the walker was held.

Use it to see what the default costs a title. `GCM_RECDBG` logs only the first 12 semaphore
methods after boot, so it cannot show this.

## Tests

`tools/test_gcm_semaphore_acquire.py` builds the real FIFO walker with a synthetic producer. It
checks the following:

- the policy on its own;
- that a first acquire on an unwritten label passes;
- that after a producer has written the label, the draw behind the next acquire does not run
  until the producer writes the wanted value, however many passes the walker makes;
- the bounded timeout and demotion after three timeouts;
- modes 0 and 1.

The other walker fixtures (`tools/test_gcm_*.py`) run unchanged.

## Cost

A wait moves FIFO time to the walker, which now stands still while the producer finishes, as the
RSX does. A title whose SPU work already finished before its acquire sees no change. One that read
too early now waits. Measure frame rate on a title before and after when moving a runtime pin that
changes this default.
