# cellAudio block pacing

The mixing thread reads one block (256 frames) from every started port, sends the period
notification and submits the mix to the host device. Guest mixers that are notified once per
period and write the next block just in time depend on those reads being evenly spaced: one every
256 frames of the 48 kHz clock, about 5.33 ms.

## The problem with reads tied to device room

Host devices drain their queue in chunks. Through SDL, CoreAudio takes 512 frames (two blocks) at a
time. The previous pacing read a guest block whenever the device queue had room, within a cap of
four blocks. Each two-block pull therefore produced two guest reads about 1 ms apart, then none for
about 10 ms. A synthetic probe against the real CoreAudio device on macOS measured 50% of read
intervals under 2 ms.

A writer that keeps several blocks ahead of the read index does not notice. A writer that produces
exactly one block per notification does: it has not written the second block of each pair yet, so
about half of what it plays is silence. In one title, the movie mixer filled only 97 to 115 of 188
blocks per second this way, and its audio sounded broken up. Its other audio engine, which writes
seven blocks ahead, was unaffected.

## Clock pacing (default)

`audio_pace` schedules guest reads on the monotonic clock: block *k* is read at
`epoch + k * 256 / 48000 s`. The device pull size has no effect on that schedule. The cushion
for the device's chunked pulls is made of silence, queued once at the device, rather than guest
blocks read early:

| Parameter | POSIX (SDL) | Meaning |
|---|---|---|
| prime | 4 blocks (21.3 ms) | silence queued before the first read, and again after the device returns |
| low | 1 block | below this at a read, one more silence block is queued (device clock faster than ours) |
| high | 12 blocks (64 ms) | at or above this, the schedule moves one period later instead of reading (device slower than ours, or stalled) |

Against the real CoreAudio device, the queue holds 1024 to 1280 frames at each read: 21 to 27 ms of
output latency. The previous pacing held about 768 frames, so the change adds about 5 to 10 ms. Over
15 s the probe saw no read interval under 2 ms and no silence beyond the initial prime.

Unchanged from before:
- With no device, or with SDL's dummy driver and `PS3RECOMP_AUDIO_DUMMY_CLOCK=1`, reads are paced
  on the clock alone.
- A suspension, or a stall longer than four periods, drops the backlog instead of reading it in a
  burst.
- A stalled device stops the guest once twelve blocks are queued.

## Windows

The WASAPI loop had the same problem. It read a guest block whenever the 20 ms endpoint buffer had
256 frames of room, and shared-mode WASAPI releases room one device period at a time (about 10 ms,
480 frames). That gave about two reads back to back per period.

With clock pacing, the Windows loop uses the same `audio_pace`. It requests a 40 ms endpoint buffer
and keeps half of it queued as silence:

| Parameter | WASAPI | Meaning |
|---|---|---|
| prime | half the endpoint buffer, in whole blocks (about 20 ms) | as above |
| low | 1 block | as above |
| high | buffer minus one block | a block needs 256 frames of room |

Between reads the Windows loop waits on a high-resolution waitable timer (Windows 10 1803 and
later) until the next read is due. `Sleep(1)` lasts a full 15.6 ms system tick unless the process
has raised the timer resolution, and Windows 11 may ignore that request for an occluded or
minimized window. A schedule woken that late would read three blocks back to back. The loop logs
which timer it got at startup. On every platform, reads are never less than half a period apart,
however late the thread wakes; the schedule catches up at that spacing.

A build with `PS3RECOMP_AUDIO_USE_SDL2` on Windows uses the SDL parameters. Test mode 11 checks this
WASAPI shape against a simulated device: 480-frame pulls every 10 ms and 1 ms polling. The shape has
not yet been measured against a real Windows endpoint.

### The output and device loss

The WASAPI backend plays to the default output (`eRender`, `eConsole`) through a shared-mode stream
of 48 kHz stereo float, and asks Windows to convert it to the output's own mix format
(`AUTOCONVERTPCM`), so an output that mixes 8 channels or 44.1 kHz, as virtual mixers often do,
takes the same stream. When it opens, it logs the output's name, its mix format and the stream:

```
[cellAudio] WASAPI output "Speakers (Example)", mix format 8 ch 44100 Hz 32-bit float; stream 2 ch 48000 Hz float, converted by Windows; buffer 1920 frames, event-driven
```

When it cannot, it logs the step that failed, its HRESULT, and, once it got that far, the output
and its mix format, for example
`[cellAudio] WASAPI Initialize failed: 0x88890008 (output "...", mix format ...)`.

A shared-mode stream stays bound to the output it opened on. Once Windows invalidates it
(`AUDCLNT_E_DEVICE_INVALIDATED`: the output was removed or disabled, its format changed, a virtual
mixer restarted its engine, the audio service restarted), every call on it fails. The loop then
paces on the clock, as with no device, and logs `GetCurrentPadding failed 0x... -- clock pacing,
reopening the output`. The mixing thread, which alone uses the stream while it runs, closes the dead
stream and opens the default output again: at once, then every 2 s while that fails. Each attempt
that fails is logged for the first three and every 30th after, and a success logs
`WASAPI output reopened (attempt n)` and the output it opened. The same retry covers an output that
failed to open at `cellAudioInit`, for example one that did not exist yet. Before this, either case
left the title silent for the rest of the session. A change of default output that leaves the old
one working does not move the stream.

## Host timing counters

The mixing thread always counts the timing events above, so an embedding application can report a
session's audio health without any diagnostic switch. `ps3recomp_audio_host_stats()` in
`include/ps3emu/audio_host_stats.h` copies them out; it is lock-free, and returns -1 until the
first guest block read. The counters are relaxed atomics, incremented at most a few times per
period and never per sample, and they are cumulative for the process.

| Field | Counted when |
|---|---|
| `periods` | the host device accepted a mixed guest block (`SDL_QueueAudio` succeeded, or WASAPI took at least one of its frames); silence blocks are not periods |
| `underruns`, `starved_frames` | `audio_pace` found the device queue below the low-water mark at a read and queued one silence block (256 frames); the prime at start and after a device returns is not counted |
| `late_periods` | `audio_pace` moved the schedule one period later at the high-water mark, or a read came a whole period or more after it was due |
| `dropped_periods` | the backlog after a stall or suspension longer than four periods was dropped (every pacing, every host), counted in periods; or WASAPI had no room for all of a submission (one per trimmed submission) |
| `device_errors` | host backend initialisation failed at `cellAudioInit`, `SDL_QueueAudio` returned an error, or WASAPI's `GetCurrentPadding` started failing (once per failing spell) |
| `clock_frames`, `clock_ns` | 256 frames per guest block read after the first, and the monotonic time from the first read to the latest. `clock_frames - clock_ns * 48000 / 1e9` is the guest audio clock's drift against 48 kHz |
| `backend` | `sdl2`, `dummy` (SDL's dummy driver), `wasapi`, or `none` when no device opened; `none` becomes `wasapi` when the mixing thread opens the output later |

The struct and the getter share one name, as `struct stat` and `stat()` do, so the type is written
`struct ps3recomp_audio_host_stats` in both C and C++. `tools/test_posix_audio_pacing.py` checks the
counters against what the fixture's device and guest saw in every mode, and
`tools/test_audio_host_stats_header.py` checks the layout and C linkage from C++.

## Switch

| Variable | Values | Effect |
|---|---|---|
| `PS3RECOMP_AUDIO_PACING` | unset (default): clock pacing; `queue`: the previous queue-gated pacing | Selects how guest block reads are paced. `queue` is kept for A/B comparisons |
| `PS3RECOMP_AUDIO_BUFFER_MS` | unset (default); `20` to `200` | Clock pacing only. The device cushion in milliseconds, half of it primed as silence. Windows requests an endpoint buffer of that length instead of 40 ms. SDL primes half of it in whole blocks instead of 4 blocks, and raises the high-water mark to three times the prime when that is above 12 blocks. A larger cushion rides out longer late wake-ups of the mixing thread on a loaded host, at the cost of half of it in output latency. Other values are ignored, with a log line. |
| `PS3RECOMP_AUDIO_THREAD_PRIORITY` | unset (default); `1` | Raises the mixing thread at start. Windows registers it with MMCSS as "Pro Audio" and falls back to time-critical priority; macOS gives it the user-interactive QoS class; other hosts log that it is unavailable. The thread sleeps between reads, so the raise takes little from other threads. The log names the outcome. |

Both are opt-in for A/B runs: a busy game can wake the mixing thread late, and every wake later than
the primed cushion is an underrun (`underruns`), or, after four periods, a dropped backlog
(`dropped_periods`).

## Diagnostics

With `AUDIO_DIAGNOSTICS=1` the once-a-second `[audio-diag]` lines also report:

| Field | Line | Meaning |
|---|---|---|
| `read_gap_us=[min,median,max]` | summary | intervals between consecutive guest block reads in the window, in microseconds (on Windows from the performance counter, no longer from `GetTickCount64`) |
| `short_gaps` | summary | intervals under 2 ms: reads that a one-block-per-notification writer cannot keep up with |
| `refilled_prev` | per port | reads where the slot read one period earlier already holds PCM again. Normal for a writer that runs ahead and refills freed slots. For a writer that fills the next slot just in time, it means the write arrived after the read it was meant for |

If `read_gap_us` stays near 5333 and `short_gaps` is 0 while a just-in-time port still reads
silence, the reader is not the cause: the writer is late.

## Tests

`python tools/test_posix_audio_pacing.py` runs the real POSIX mixing thread against a
deterministic clock and an inert SDL device, under both pacings. Mode 10 models CoreAudio's
two-block pulls:
- clock pacing must keep every read at least 4 ms after the previous one, with no device
  starvation;
- the queue pacing is asserted to read in pairs, which documents the defect.

Mode 11 drives `audio_pace` alone with the shape of a WASAPI endpoint. Mode 12 wakes the pacer
0 to 3 ms late at every wait and checks that reads stay at least half a period apart and keep the
long-run rate.

`python tools/test_wasapi_device_recovery.py` runs the real Windows mixing thread and WASAPI
backend against fake COM objects, with no audio device. An output that refuses the stream format
must be reported with its name and mix format and leave nothing open; a stream Windows invalidates
must be reopened on the default output once it returns, and play on; an output refused at
`cellAudioInit` must open once it accepts; and `cellAudioQuit` must release every COM object. The
scenarios run on Windows; elsewhere the script only builds the fixture with a MinGW cross compiler
when one is installed.
