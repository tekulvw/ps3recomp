# Releases land after the walker has fetched past them

A label release (`NV406E` `0x6C`, `NV4097` `0x1D70`/`0x1D74`) and a `GET_REPORT`
(`0x1800`) tell the guest that the GPU has got past a point in the command
stream. A title may react by recycling memory that it knows the GPU will not
read again. On the hardware, the front end fetches commands well ahead of the
point where a release writes its label: by the time the label lands, the
front end has read the rest of the segment that held the release, including
the branch out of it. A title can therefore recycle the whole segment, branch
included, as soon as it sees the label.

## The problem

With deferred reports and early release (`RSX_EARLY_LABEL_RELEASE.md`), the
FIFO walker writes a label the moment it decodes the release, and only then
reads the words after it. A guest producer that polls the label (a PPU
thread, or an SPU job polling it by DMA) can rewrite those words in between.
On a loaded host the walker's thread can lose its CPU right after the write,
so the producer always wins that race eventually. The walker then follows a
branch the producer has already re-pointed at a block it has not filled yet,
and decodes stale data as commands:

- `[gcm checked REF] unknown word …`, `malformed-reference`;
- `FIFO JUMP to unmapped IO …` / `FIFO resync (unmapped-JUMP)`;
- a semaphore context set to a float-looking value.

After that, no further labels are released. A job that polls one of them
waits until the SPU identical-transfer watchdog halts it, 30 seconds later.

Seen in MAG: the derail sat right after a segment ending in a `0x1D6C`/`0x1D74`
pair and a `JUMP` (`IO 0x1B75B8` release, `0x1B75C0` `JUMP` into data at
`0x80310`). Display stopped there; about 30 s later the SPU job polling the
label at `0xB00004C0` was halted. It happened only under heavy host load
(load average 8–10 on an 8+4-core Mac).

The same symptoms have a second cause, a walker that catches up with an SPU
write still in progress. `SPU_PUT_LINE_ORDER.md` describes it and its rule.

## Rule

During a FIFO pass, the guest-visible write of a label or report is **held**:
the walker queues it and goes on fetching. Held writes are applied, in stream
order and exactly as they would have been, at the first of:

1. the walker **takes a control transfer**: a `JUMP` (not a park), a `CALL` or
   a `RET`. The branch word has been read, and `GET` has been published for
   a `JUMP`, before any held write lands;
2. the walker is about to do something that reads or orders against label
   memory or guest-visible progress: an `NV406E` acquire (`0x68`), a
   `SET_REFERENCE` (`0x50`), a flip;
3. the walker has fetched `GCM_RELEASE_FETCH_WINDOW` bytes (1 MiB) past the
   first held write without a branch, so a long linear stretch cannot hold
   a release for long;
4. the pass ends for any reason: `put` reached, a park, an acquire that
   blocks, a failure, the word budget.

The held queue grows on demand. A segment can release thousands of times
before its branch: MAG's Training stream overflowed a fixed queue of 1024.
Every release takes at least two words, so the fetch window bounds the queue
at 128 Ki entries. If the queue cannot grow, the held writes are applied
first.

A forced flush, at the fetch window or when the queue cannot grow, lands
releases before the walker has left their segment. That reopens the race for
those releases. Each forced flush is counted and reported, up to eight times,
as `[release hold] fetch window …` or `[release hold] hold full …`.

Nothing else changes:

- The values, their encodings, the report words and their order, the
  SPURS line-commit kick, and the `GET`-leads-the-release rule are the same.
  Only the moment of the write moves, to a point no later than the end of the
  pass that decoded it.
- Each write is validated when it is queued, so a bad destination fails at
  the same point as before.
- Completion receipts (checked `SET_REFERENCE`) carry no guest effect and are
  not held. Neither is anything published outside a pass, such as API-level
  barriers or completion processing between passes.

`PS3RECOMP_GCM_RELEASE_AFTER_FETCH=0` turns the hold off and restores
publication at the release itself. It is read once.

## Cost

A held label lands, at the latest, when the walker reaches the next branch.
In segment-linked streams this is a few words later. Otherwise it is at most
1 MiB of linear commands later, or at the end of the pass. Producers waiting
on a label see it microseconds later, never a frame later.

## Test

`python3 tools/test_gcm_release_after_fetch.py` drives the real walker with a
synthetic producer. The producer reacts to a label inside the label write
itself, which is the worst case of a walker that is descheduled right after
publishing. It recycles the segment by re-pointing its closing `JUMP`, `CALL`
or `RET` at an unfilled block. The test checks that the walker still follows
the branch it was given, that `GET` leads the release, stream order, that an
acquire of a just-released label does not wait on itself, the fetch window,
and that the switch off reproduces the race.

## Measuring a late workload start

With deferred reports enabled, add `PS3_FTRACE_RELEASE=1` to a timed capture,
for example `PS3_FTRACE=235:8:hold.ftrace`. The extra records share the
timeline clock, time window and `PS3_FTRACE_CAP`. They bypass the minimum
span duration. Reject captures with drops. For high traffic try
`PS3_FTRACE_CAP=8388608` (256 MiB). With diagnostics off the new events
read no clock and reserve no trace slots.

The columns are `kind who a b start_us end_us`. Only a and b are hex.
Group by time between consecutive FIFO flips (8). Drain spans are 7.
Busy spans (4) give the lane and workload in who and b. Use the header's
lane map to identify the instance. Sort by timestamp across threads.

| Kind | who | a | b |
| --- | --- | --- | --- |
| 18 seen | release serial | destination EA | encoded label value or report argument |
| 19 held | same serial | method | walker IO offset |
| 20 publishing | same serial | reason | walker IO offset |
| 21 store returned | same serial | 128-byte line EA | 1 if about to invoke the explicit hook |
| 22 request line | instance | line EA | 0 coherence watch, 1 commit hook |
| 23 coordinator resumed | instance | upcoming pass | 0 pending kick, 1 wake, 2 timeout, 3 polling, 4 wait error |
| 24 dispatched | lane | workload | pass, or 0 for worker admission |
| 25 entered | lane | workload | same pass, same timestamp as the busy span start |

Reasons for kind 20 are 0 direct, 1 branch, 2 window, 3 ordering point,
4 pass end, 5 capacity, 6 copied through JUMP, 7 copied to PUT. A record
waiting for backend completion may spend time between 18 and 19. Local
reports have no guest line. A store can trigger the coherence watch
*inside* the 20 to 21 interval, even with the explicit kick disabled.
The explicit hook can also miss every instance. A wake can come from
another source, including a returning worker.

Run `python3 tools/ftrace_release.py hold.ftrace` for the longest idle
interval of at least 1 ms from workload 6 returning to workload 4 entering
on lanes 0 through 4 in each complete FIFO picture. Aggregate time includes
zero for pictures without such a gap. Use `--min-us 0` to inspect shorter
gaps too. The reader shows the last graphics store and last instance-zero
request in the gap independently. Follow a recurring destination with
`--ea HEX`. Check the raw records if several releases land together or
a store straddles the gap. A write after dispatch cannot explain admission.

## Optional private copy

`PS3RECOMP_GCM_RELEASE_COPY=1` leaves the hold enabled and tries once after
a packet adds held writes. The draw-engine path can fetch up to 64 KiB of
ordinary subchannel-zero packets within one mapped IO page through the
first mapped forward JUMP or exactly to the sampled PUT. It checks the packet lengths,
remaining pass budget and method set, acquiring every word. Payloads that
look like branches stay data. Only after a complete copy does it advance
GET, flush the existing queue in order and feed the saved methods and
arguments to the engine. The original argument EA is retained as metadata.
Immediate reuse of the command bytes, including the branch, cannot change
this replay. The copy covers FIFO commands only. Referenced render resources
still have their own lifetime requirements.

The scan declines wrapped ranges, active native handoffs, a live return
address, CALL, RET, flips, object and context DMA bindings, semaphore
acquires, other ordering methods and releases, per-word observers and
non-plain engine paths. Each packet must fit the current context bounds
when present. In syscall-only mode PUT and explicit branches delimit the
stream within a page. An unmarked subdivision has no separate descriptor.
Before moving GET the walker rechecks PUT and the context pointer and
extent. A mismatch discards the copy. The ordinary walker resumes at the
original header with the sampled PUT. New appends wait for the next pass.
The producer must keep submitted bytes stable until GET or publication.
The original window and capacity exceptions still apply. The switch never
makes a pending backend record eligible or generates a completion.
A long scan that finds no eligible boundary costs extra CPU. An immediate
branch leaves no work to overlap.

Run the following headless regressions sequentially.

```sh
python3 tools/test_gcm_release_after_fetch.py --mutants
python3 tools/test_gcm_early_label_release.py
python3 tools/test_gcm_plain_walk.py
python3 tools/test_ftrace_header.py
python3 tools/test_spurs_scheduler.py --release-trace
```

The recycle fixture overwrites the command stream as soon as GET moves
and again on publication. The optional mutation checks compile temporary
variants that publish before fetching or reread arguments after release.
Both must fail the corresponding replay assertions.

For a matched comparison keep deferred reports, early labels and the rest
of the workload configuration fixed. Set `PS3RECOMP_GCM_RELEASE_AFTER_FETCH=1`
throughout. Capture the same eight seconds with copy and
`PS3RECOMP_RSX_REPORT_SPURS_KICK` set to 0/0, 0/1, 1/0 and 1/1 in separate
processes. Compare time in the hold, time from request to coordinator,
dispatch to entry, gap time per picture and picture rate. Confirm picture
rate again without the extra events. Check for new FIFO resyncs, checked
reference failures, forced flushes and visual regressions.
