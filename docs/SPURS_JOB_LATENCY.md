# SPURS job latency: statistics and switches

A title whose main PPU thread waits on SPU jobs is bound by **latency on the critical path**, not
SPU throughput: the SPU workers can sit idle while the PPU polls. This page covers an opt-in
statistics block that shows where that time goes, and four opt-in switches that act on it.

**Status:** every switch is off by default. With none set, nothing here records, prints, spins
or changes a wait. The packaged players clear inherited `PS3RECOMP_*`, `PS3_*`, `SPU_*`, `RSX_*`
and `MAG_*` variables, so these names use the `SPURS_` prefix.

Code: `runtime/spu/spurs_latency.{h,inc}` (included by `spurs_policy.c`), hooks in
`libs/spurs/cellSpurs.c` (kernel and workers), `runtime/spu/wwsjm/wwsjm_run.inc` (native job
manager) and `runtime/syscalls/sys_timer.c` (`sys_timer_usleep`).

| Switch | Effect |
|---|---|
| `SPURS_JOB_LATENCY_STATS=<seconds>` | A block of `[spurs-lat]` lines every `<seconds>` and at exit (below). |
| `SPURS_WORKER_SPIN_US=<n>` | An idle SPURS worker keeps looking for requested work for `n` µs before it sleeps. |
| `SPURS_WORKER_SPIN_PPU=1` | An idle worker also keeps looking, up to 4 ms, while a PPU thread is in a sub-millisecond `usleep` poll. |
| `SPURS_POLL_WAKE=1` | A sub-millisecond `sys_timer_usleep` returns as soon as a native-manager job retires or a job dependency counter reaches zero. |
| `SPURS_READY_SKIP_SAME=1` | The native job manager does not store a ready count that already holds the value. |
| `SPURS_KICK_IF_SLEEPING=1` | A request-line write wakes the SPURS coordinator only while it sleeps. |
| `SPURS_MODULE_KEEP=1` | The native job manager does not stage a shareable copy (a job module) that local store already holds byte for byte. |
| `SPURS_JOB_FAST=1` | The three switches above together. |
| `SPURS_SELF_DISPATCH=1` | The same as `PS3RECOMP_SPURS_SELF_DISPATCH=1` (docs/SPURS_SCHEDULING.md): a worker whose policy module returns takes the next requested workload itself. |

## The path from a request to the PPU seeing it done

1. The PPU (or a job's dependency wake) raises a workload's ready count on the SPURS instance's
   request line. The line's coherence watch wakes the **coordinator** (`kick->pass`).
2. The coordinator admits the workload to an idle slot and wakes that slot's **worker**
   (`dispatch->run`). These are two host thread wakes.
3. The worker runs the policy module. The native job manager claims entries, stages each job
   (`job-stage`), runs it (`job-run`), and retires it with its dependency decrements, wakes and
   ready count (`job-retire`). A gate entry waits for its counter to reach zero
   (`gate-open->claim`).
4. The PPU polls its completion word with a sub-millisecond `usleep` in a loop. On Windows that
   sleep yields to a precise deadline; it does not wake early when the job finishes.

## Reading the statistics

```
[spurs-lat] window=5.00s kicks=… passes=… dispatches=… self_dispatches=… ready_stores=… ready_skipped=…
            wakes=… module_kept=… module_staged=…
[spurs-lat]   kick->pass         us n=… mean=… p50=… p90=… p99=… max=… total_ms=…
[spurs-lat]   dispatch->run      us …
[spurs-lat]   pm-run             us …      one policy-module dispatch
[spurs-lat]   worker-idle        us …      a worker's gap between two dispatches
[spurs-lat]   spin-found         us …      a spinning worker: idle start to work found
[spurs-lat]   job-stage          us …      job claimed to job entered (staging; a job claimed in
                                           finish also waits for the job before it)
[spurs-lat]   job-run            us …      job code, lifted or through the payload hook
[spurs-lat]   job-retire         us …      retire, decrements, wakes, ready count
[spurs-lat]   gate-open->claim   us …      a dependency counter reached zero to its gate claimed
[spurs-lat]   usleep-overshoot   us …      sub-ms usleep: time slept beyond the request
[spurs-lat]   ppu-wait           us …      one PPU wait: consecutive polls of one thread at one site
[spurs-lat]   wait-after-zero    us …      the last counter zero inside a wait to the wait's end
[spurs-lat]   wait-after-retire  us …      the last job retire inside a wait to the wait's end
[spurs-lat]   ppu-site tid=… lr=0x… waits=… wait_ms=… (…%) mean_us=… max_us=… polls=… poll_usec=…
              inst0_busy=2.10/5 inst0_req_idle=3.0% after: 0x…(n) 0x…(n) 0x…(n)
[spurs-lat]   module 0x… bytes=… jobs=… (…/s) run_ms=… run_us mean=… p50=… p99=… max=… stage_us=…
              retire_us=… run_ms_while_ppu_polls=…
```

- Percentiles come from a histogram with two buckets per power of two, so they are upper bounds
  within about 40%. Every line reports the change since the previous block.
- **`ppu-site`** rows are the PPU's sub-millisecond poll sites, by total wait. `lr` is the
  guest return address of the `usleep`. `(…%)` is the share of the window. `poll_usec` is the
  mean requested sleep. `instN_busy` is the mean number of busy workers of SPURS instance N while
  that site polled. `instN_req_idle` is the share of those samples in which a workload had a
  ready count, was below its maximum contention, and a slot of its instance was idle: work that
  is requested but not yet admitted. `after:` names the job modules whose job retired last
  before each wait ended.
- **`module`** rows are the native manager's job modules, keyed by the guest address the job's
  module copy is loaded from (the same addresses `SPURS_SKIP_JOB_MODULES=list` prints), by run
  time. `run_ms_while_ppu_polls` is run time that ended while a PPU thread was polling.

What to look for:
- `ppu-site` share high and `instN_busy` well below the slot count: the PPU waits while workers
  idle. If `req_idle` is also high, admission is late: compare `kick->pass` and `dispatch->run`.
- `wait-after-retire` / `wait-after-zero` near `poll_usec`: the PPU notices late; try
  `SPURS_POLL_WAKE=1`.
- `gate-open->claim` large: a dependency barrier is serialising the list.
- `job-run` per module: a lift or native change shows here directly.

## The switches

- **Worker spin.** A request then starts on a thread that is already running, without the
  coordinator's wake and the worker's wake. The worker takes work through the same admission
  self-dispatch uses (`spurs_dispatch_slot` under the instance and registry locks), so contention
  limits and request consumption are unchanged. Without a lock it only reads a signature of the
  instance's ready counts and signal bits, and takes the locks when that changes (or every
  20 µs while a request stays unadmitted). The coordinator offers idle slots whose worker is
  spinning first. The cost is CPU: each idle worker spins for up to `n` µs after every dispatch.
- **Poll wake.** A guest job wait is a poll loop around `usleep`; returning early only makes it
  check again. The early return happens only on SPU job progress. A title that used a short
  `usleep` for pacing would see shorter sleeps while jobs complete.
- **Same-value ready skip.** The native manager republishes its ready count several times per job
  (in finish and after retire). A store-conditional of an unchanged byte changes no guest data. The
  switch first reads the byte with one atomic load; when it already holds the value, no line
  transaction happens at all (the store is linearised at that read). Otherwise the store runs as
  before, and it is still skipped if the reservation read finds the value. Each skipped store
  saves a GETLLAR and a PUTLLC on the SPURS instance line under the lock-line lock, and the two
  coordinator kicks and the condition-variable broadcast every request-line commit makes. Not
  while a policy-run observer records the run.
- **Kick if sleeping.** Every commit to the request line used to broadcast the coordinator's
  condition variable, a system call, even while the coordinator was mid-pass. With the switch the
  waker publishes the kick and broadcasts only when the coordinator has said it is going to
  sleep; the coordinator says so first, then takes any pending kick and rescans instead of
  sleeping. A request is never left for the 1 ms timed pass that remains as the fallback.
- **Module keep.** Each dispatch of the native manager starts with an empty residency table
  (spec R6), so the first job of every run copies its module (about 100 KiB for MAG's geometry
  job) into local store again, and the code residency is verified again at the next lookup. A
  policy context stays resident per (instance, workload, SPU) in this runtime, so local store
  usually still holds those bytes. With the switch, a shareable copy is compared with guest
  memory first and not transferred when local store already holds exactly those bytes: the GET
  would write the same bytes. A changed module or reused local store fails the comparison and
  loads as before. Not while a policy-run observer records the run.

## Tests and benchmarks

- `python3 tools/test_wwsjm_run.py` runs the native manager fixture with the statistics, worker
  spin, poll wake, ready skip and self-dispatch all on (modes `1` and `check`). The contract
  results and the list's end state must match the plain run; the statistics must time all 73
  jobs, show the gate, the PPU wait and the module rows, and skip same-value ready stores. The
  plain native run must print no `[spurs-lat]` line. Two more arms run with `SPURS_JOB_FAST=1`
  (modes `1` and `check`): the fixture's jobs check their module bytes, and its two modules share
  one local-store address, so a module kept without its bytes matching fails them. `--mutants`
  includes a keep without the comparison and a ready skip without the read.
- `python3 tools/bench_wwsjm_jobs.py` (POSIX) measures the native manager's per-job cost for
  geometry-shaped jobs (a 96 KiB module, a six-piece gather, a work buffer) that a stand-in native
  payload handler completes (get buffer twice, release, finish), with MAG's compiled runtime
  switches, on 1 and 5 lanes, with 9-job runs (MAG's lists average about 9 jobs a dispatch) and
  long runs. It reports the policy-module busy time per job (worker time inside the manager, from
  the latency statistics every arm runs with) and the wall lane time per job (which also holds
  the waits for a dispatch). Apple M-series Mac, 2026-12-12, busy ns per job:

  | arm | 1 lane, 9 jobs/run | 5 lanes, 9 jobs/run | 1 lane, long runs | 5 lanes, long runs |
  |---|---:|---:|---:|---:|
  | baseline | 2972 | 8213 | 2487 | 15165 |
  | `SPURS_READY_SKIP_SAME=1` | 1522 | 4691 | 766 | 3349 |
  | `+ SPURS_KICK_IF_SLEEPING=1` | 1501 | 4605 | 780 | 3428 |
  | `SPURS_MODULE_KEEP=1` | 3031 | 8727 | 2537 | 15132 |
  | `SPURS_JOB_FAST=1` | 1649 | 5127 | 780 | 3571 |

  The ready-count stores dominate. Module keep kept 119,970 of 120,000 module chunk copies but
  saved nothing here: on this machine the comparison costs about what the copy does, and the
  stand-in handler never makes the code-residency check that a fresh load sends through a second
  comparison in game. The five-lane rows are one list contended by five lanes of empty jobs, an
  upper bound on contention.
- `python3 tools/bench_spurs_wake.py [--iters N] [--think lo:hi] [--poll-us P] [--rounds R]
  [--stats]` (POSIX) measures the request-to-PPU-notices round trip through the real kernel,
  workers and policy runner with a manufactured policy module, under each switch, and the CPU
  each arm used. On an Apple M-series Mac (2026-12-11, 1,500 trips, 50–1000 µs of PPU work
  between trips, 10 µs polls) the baseline round trip was a 12–13 µs median, of which about 3 µs
  was `kick->pass`, about 3 µs `dispatch->run` and about 5 µs the poll granularity: poll wake took
  the median to 7–8 µs, and worker spin did not change it (thread wakes are cheap there) while
  costing up to 2x the CPU. Windows thread wakes cost more; measure there with the statistics.
