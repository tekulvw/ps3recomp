# Quiet coherence lines (`PS3RECOMP_COH_QUIET_LINES`, opt-in)

Status: specification of an opt-in mode of the per-line version counter scheme
(`PS3RECOMP_COH_VERSIONS=1`, `runtime/spu/spu_coh_version.inc`). Default off. This
document is the behaviour the implementation follows. It is written from the
runtime's own model of the PS3's lock-line rules; it describes no game.

## 1. Problem

A 128-byte guest line becomes *marked* the first time an SPU GETLLAR, an SPU
PUTLLUC, a watch or a PPU load-reserve (`lwarx`/`ldarx`) touches it, and it stays
marked for the rest of the run. From then on every PPU access to it leaves the
inline fast path:

- a store goes through `cohv_write`, which takes the line with a compare-and-swap
  on its version word, stores, and releases it with a fetch-add that advances the
  count;
- a load goes through `ps3_spu_ppu_read_copy`, which takes and releases the line
  the same way (or, with `PS3RECOMP_PPU_READ_SNAPSHOT=1`, reads the word twice
  around the load).

Most of those lines are no longer held by any reservation: the SPU or PPU thread
that touched them moved on long ago. The protocol is still paid on every access.

Measurements on an M4 Pro (synthetic, `tests/bench_coh_marked_access.c`, ns per
access; the second number is with a second thread polling the line the way an
SPU GETLLAR loop does):

| path | alone | SPU polling the line |
|---|---|---|
| plain store | 0.5 | 0.4 |
| `cohv_write` store (marked) | 5.7 | 12.2 |
| `read_copy` load, taking the line | 5.2 | 10.4 |
| `read_copy` load, snapshot | 3.9 | 4.1 |
| one CAS to own the line, store, plain release | 1.7 | 36.7 |
| announce, full fence, check, store (mode 1) | 0.4 | 1.6 |
| announce, compiler barrier, check, store (mode 2) | 0.2 | 0.4 |
| plain-mode load (acquire fence, check, load) | 0.3 | 0.3 |

In-game coherence statistics (Windows, Dom canal, `PS3RECOMP_COH_STATS=1`) show 6
to 12 million marked-line writes and 6 to 11 million marked-line PPU loads per
second. They doubled within one run while GETLLAR, PUTLLC and section counts
stayed flat. That points at lines that are marked but no longer in use for
atomics.

A single atomic per store is no answer. One compare-and-swap on a version word
that an SPU is reading costs more than the current two operations (36.7 ns
above), because every one of them pulls the word's cache line away from the
poller.

## 2. Idea

Every marked line is in one of two **modes**:

- **Protocol mode.** This is exactly the version scheme of today: every write
  owns the line (`WRITING`) and advances its count, and every PPU load observes
  the line under its count.
- **Plain mode.** No reservation can exist on the line. A naturally aligned PPU
  load or store of 1, 2, 4 or 8 bytes goes straight to memory. Before storing,
  the store announces the line in a slot only its own thread writes.

A line enters plain mode (*demotion*) only when the holder census says that
nothing holds it and it has been quiet for a while. It goes back to protocol
mode (*promotion*) before anything that needs the protocol happens to it:

- a reservation (GETLLAR, `lwarx`);
- a watch;
- a host read-modify-write section;
- an access wider than one aligned value (PUTLLUC, DMA puts, block writes,
  16-byte loads).

Promotion owns the line, sets its protocol bit and then waits out every writer
that announced the line before seeing the bit. The waiting is what makes the
handshake exact.

The routing bitmap that generated code reads (`g_spu_coh_bitmap`) does not
change: it stays sticky, so a line once marked still leaves the inline paths.
The mode decision is made in the runtime's out-of-line paths, so no relift and no
header change are needed.

## 3. State

| state | where | written by | meaning |
|---|---|---|---|
| routing bit | `g_spu_coh_bitmap`, 1 bit per line (existing) | first mark | Routes the line's PPU accesses out of line. Sticky. |
| protocol bit | `s_proto_bitmap`, 1 bit per line (new, 4 MiB BSS) | first mark, promotion, demotion (always while owning the line, except the first mark) | 1 = protocol mode. Meaningful only when the routing bit is set. |
| holder census | 65,536 hashed slots of `{holders, quiet_since, demoted_at, level}` | attach, detach (holders); detach, promotion, demotion (heuristic fields) | `holders` is at least the number of contexts and threads attached to any line that hashes to the slot. |
| SPU attachments | `spu_context::coh_attach[4]` (new fields, appended) | the context's own thread | Up to four lines the context counts in the census. |
| PPU attachment | one thread-local line per host thread | that thread | The line of the thread's last load-reserve. |
| announce slot | one 64-byte slot per thread that has done a plain-mode store, 1,024 slots | the owning thread | Holds line+1 while that thread is between its protocol-bit check and the end of its plain store, and 0 otherwise. |

A thread that cannot get a slot (all 1,024 taken) never uses plain mode. It takes
the protocol path.

## 4. Invariants

- **I1 (holders keep protocol mode).** While any SPU reservation, PPU
  reservation token, watch or parked waiter exists on line L, L's census slot has
  `holders > 0`, L is in protocol mode and its last promotion has completed.
- **I2 (no plain writer under protocol).** Once a promotion of L has completed
  (the owner has passed its announce-slot wait), and until the next demotion of
  L, no store to L that skips the protocol is in flight or can start. Every
  write to L owns the line and advances its count, exactly as in the version
  scheme.
- **I3 (demotion is checked).** The protocol bit of L is cleared only by a thread
  that owns L (`WRITING`) and has found L's census slot at zero and `WAITERS`
  clear. After clearing, it re-reads the census across a full fence, and if the
  census is non-zero it promotes L again before releasing the line.
- **I4 (narrow plain accesses).** In plain mode the only accesses that skip the
  protocol are naturally aligned single values of 1, 2, 4 or 8 bytes. Every
  other access to a plain-mode routed line first promotes it.
- **I5 (attach before observe).** A reservation is attached (census raised, and
  the protocol bit observed set or the line promoted) before the line is read for
  it. It is detached only after the reservation has ended on the holder's own
  thread.
- **I6 (heuristics never decide correctness).** Quiet timers, levels and the
  hashing of the census decide only when demotion is attempted. A collision,
  stale stamp or wrapped clock can delay a demotion or cause an extra promotion,
  and nothing else.

## 5. Operations

L is the line, `w` its version word, `P(L)` its protocol bit and `H(L)` its
census slot's holder count.

### 5.1 Plain-mode store (PPU `vm_write*`, host `ops->write` of one value)

1. If the access is not a naturally aligned 1, 2, 4 or 8 bytes, the thread is
   inside a host section, there is no slot, or the old-lift reservation break is
   active (`g_spu_cohv_old_ppu_resv`), take the protocol path.
2. Store `L+1` in this thread's slot (relaxed).
3. Mode 1: full fence (`seq_cst`). Mode 2: compiler barrier only.
4. Load L's routing bit (acquire), then `P(L)`. If the line is not routed, or
   `P(L)` is set, store 0 in the slot and take the protocol path (for a line
   that is not routed, the protocol path is today's unmarked path). Plain mode
   exists only for routed lines. A line's first mark sets `P(L)` before the
   routing bit, so a writer that sees the routing bit also sees `P(L)`, and the
   first mark has no announced writers to wait for.
5. Store the value (relaxed atomic of its size).
6. Store 0 in the slot (release).

### 5.2 Plain-mode load (`ps3_spu_ppu_read_copy`)

1. A load that is not a naturally aligned 1, 2, 4 or 8 bytes promotes L (§5.4)
   and continues on the protocol path.
2. Acquire fence. This orders every earlier load by this thread before the
   check, and matters only on arm64.
3. Load `P(L)`. If it is set, take the protocol path.
4. Load the value (relaxed atomic of its size).

Plain loads do not announce. A one-value load needs no consistency beyond the
single-copy atomicity of that value. A load that began before a promotion and
reads a value a later protocol writer stored cannot be followed by a load of the
same line that misses the rest of that write: by step 2 the second load's check
is ordered after the first load, the writer issued a release fence after setting
`P(L)` and before its data, so the check sees `P(L)` set and waits for the
writer.

### 5.3 Attach and detach

- **Attach(L)**: `H(L)` fetch-add 1 (`seq_cst`), then load `P(L)` (`seq_cst`).
  If clear, promote (§5.4).
- **Detach(L)**: `H(L)` fetch-sub 1 (release). Underflow is impossible by
  construction. If it ever happens, it is undone and reported once. When the
  count reaches zero, `quiet_since` is set to the current coarse time.
- An **SPU context** attaches at GETLLAR to a line not among its four
  attachments. It replaces the oldest of them and detaches that one, never the
  line of the reservation being taken. It detaches all four at
  `spu_coh_unregister`. A PUTLLC or a failed reservation does not detach. The
  attachment outlives the reservation, which only keeps the line in protocol
  mode longer. A context that is freed without `spu_coh_unregister` leaks its
  counts, so its lines stay in protocol mode.
- A **PPU thread** attaches at load-reserve to a line other than its current
  one, then detaches the previous one. A store-conditional does not detach.
- A **watch** attaches at `spu_coh_watch_add` and detaches at removal.

### 5.4 Promotion (caller owns L)

1. If `P(L)` is set, stop: under ownership the bit is stable.
2. Set `P(L)` (`seq_cst` fetch-or).
3. Mode 1: full fence. Mode 2: process-wide barrier (§7), then a full fence.
4. For every slot in use, wait while it holds `L+1` (acquire loads, with
   pause/yield back-off).
5. Heuristics: set `quiet_since` to now. If L was demoted less than four quiet
   periods ago, raise its level.

A caller that does not own L (attach, wide access) owns it with
`spu_cohv_lock`, promotes, and releases it unchanged. Snapshot readers and
other writers meanwhile see `WRITING` and wait.

### 5.5 Demotion (attempted, never waited for)

Demotion is tried after a protocol-path PPU or host access to L when `H(L)` is
zero (relaxed check), on every sixteenth such access per thread, once L has been
quiet for `Q = 32 ms << level`. Level 7 never demotes.

1. `spu_cohv_try_lock(L)`. If that fails, stop.
2. If `P(L)` is clear, `WAITERS` is set or `H(L) != 0`, release unchanged and
   stop.
3. Clear `P(L)` (`seq_cst` fetch-and), then full fence.
4. Load `H(L)` (`seq_cst`). If it is non-zero, an attach raced: run §5.4 steps 2
   to 4.
5. Otherwise record `demoted_at`.
6. Release unchanged (the count does not move).

### 5.6 Protocol-mode operations

These are unchanged from the version scheme, with these additions:

- **GETLLAR**:
  1. settle the reservation being replaced;
  2. mark (on a first mark, `P(L)` is set before the routing bit);
  3. attach;
  4. snapshot.
- **PUTLLC**: unchanged. I1 holds through the context's attachment.
- **PUTLLUC**: owns L, promotes (§5.4 under the same ownership), copies,
  releases as written.
- **`cohv_write` (DMA puts, zeroing, host block writes, PPU stores the plain
  path declined)**: per line, it tries §5.1 for a single aligned value. Any
  other piece owns L, promotes if the piece is wider than one value, writes and
  releases as written.
- **Host sections**: after owning each routed line of the range, they promote
  it under that ownership.
- **Load-reserve and store-conditional**:
  - load-reserve: mark, attach, read under the count;
  - store-conditional: unchanged.
  - Old-lift compare-and-swaps (`cohv->cas`): unchanged. They own the line,
    which is correct in either mode.

## 6. Why it is exact

- **Store against reservation.** A reservation is taken only after an attach
  that found `P(L)` set (and its promotion complete, since the bit is set only
  while the promoter owns L and the snapshot waits for `WRITING`) or that
  promoted L itself. In mode 1 the plain store's announce and fence, and the
  promoter's fetch-or and fence, form a Dekker pair. Either the store sees
  `P(L)` and takes the protocol, or the promoter sees the announcement and waits
  until the store is complete and visible (the release clear and its acquire
  load). So every reservation's snapshot either contains a plain store or the
  store went through the protocol and advanced the count. No store can land
  inside a PUTLLC's compare-and-commit, which is the lost update that sank
  "unmark after quiet".
- **Demotion against attach.** The attacher writes `H` then reads `P`. The
  demoter writes `P` then reads `H`, both `seq_cst`. If the attacher saw `P` set
  and skipped promotion, the demoter sees `H > 0` and promotes again before
  releasing L. Meanwhile the attacher's snapshot is waiting on `WRITING`.
- **Wide accesses.** PUTLLUC, multi-value DMA puts and 16-byte loads are atomic
  for protocol readers today, and they still are: they run only in protocol
  mode, after a promotion that has excluded plain writers. A one-value plain load
  racing such a write sees one value, and its next load of the line is ordered
  behind the writer (§5.2).
- **Lost-reservation events.** A line with a parked waiter or a held
  reservation is in protocol mode, so every write advances the count and wakes
  `WAITERS`, as today. A same-value store therefore still kills the
  reservation.
- **Lazy reservation drop.** An SPU reservation is never dropped from the census
  while it can still be used. Attachments outlive reservations, so a lazily
  dropped reservation keeps its line in protocol mode.

Not changed:

- **The first-mark window.** A never-marked line is written plainly by the
  inline and wrapper paths without an announcement, exactly as today, so the
  window between such a store's bitmap check and its store stays the same once
  per line. Re-promotion does not reopen it, because every plain-mode store of a
  routed line announces. The race tests mark their lines before racing on them
  for this reason. An early run of the LR race on Linux x86-64 left the line
  unmarked and saw exactly this window once in 8,915 checks: a store to the
  never-marked line was delayed across the line's first GETLLAR.
- **DMA GETs** of marked lines read plainly, as today.

## 7. Memory ordering

### Mode 1 (`PS3RECOMP_COH_QUIET_LINES=1`)

The only cross-thread rule needed is the C11 `seq_cst`-fence Dekker:

- a store sequenced before fence X;
- a load sequenced after fence Y;
- if X precedes Y in the single total order, the load sees the store.

| platform | full fence | acquire fence | plain store and load |
|---|---|---|---|
| x86-64 | `mfence` or a locked operation | compiler barrier (TSO) | `mov` |
| arm64 | `dmb ish` | `dmb ishld` | `str` / `ldr` |

The release clear of the slot is `mov` on x86-64 and `stlr` on arm64. The
promoter's fetch-or is `lock or` on x86-64, and `ldsetal` or an LL/SC loop on
arm64.

### Mode 2 (`PS3RECOMP_COH_QUIET_LINES=2`)

The plain store's fence becomes a compiler barrier. The promoter instead issues a
process-wide barrier that forces a full memory barrier on every processor
running a thread of the process. Asymmetric Dekker: after the barrier, either
the other thread's announcement is visible to the scan, or its next load of
`P(L)` sees the bit.

| host | mode 2 |
|---|---|
| Windows | `FlushProcessWriteBuffers()` |
| Linux | `membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED)`, registered when the switch is read. If registration fails, mode 2 is unavailable: it runs mode 1 and logs `[spu-coh] quiet lines: mode 2 unavailable (membarrier), using mode 1`. |
| macOS | **Unavailable.** macOS has no documented process-wide barrier. Mode 2 runs mode 1 and logs `[spu-coh] quiet lines: mode 2 unavailable on macOS, using mode 1`. The `thread_get_register_pointer_values` technique that some runtimes use is not used here, because nothing documents it as a barrier. |

The effective mode is printed once at start (`[spu-coh] quiet lines on (mode N)`)
and is the mode the code runs. Correctness never silently depends on a barrier
that is not there.

Mode 2 makes each promotion cost a system call that interrupts the other
processors (microseconds) in exchange for the store's fence (2 to 10 ns on
x86-64). It pays off only when promotions are rare. The statistics below say
whether they are.

### Versions off

The switch needs `PS3RECOMP_COH_VERSIONS=1`. If versions are off it logs
`[spu-coh] PS3RECOMP_COH_QUIET_LINES needs PS3RECOMP_COH_VERSIONS=1: off`, and
nothing in this document is active.

## 8. Statistics (`PS3RECOMP_COH_STATS=1`)

These fields are appended to the existing `[coh-stats]` line:

| field | meaning |
|---|---|
| `quiet_st`, `quiet_ld` | Plain-mode stores and loads. |
| `promote` | Promotions. |
| `promote_wide` | The part of `promote` caused by an access wider than one value, or by a host section. |
| `promote_waits` | Promotions that found an announced writer. |
| `demote` | Demotions. |
| `plain_lines` | Lines in plain mode right now (demotions minus re-promotions). |
| `attach` | Census attaches. |

Compared with `writes` and `ppu_reads`, these give the fraction of marked
accesses that took the plain path, and the promotion rate that decides between
modes 1 and 2.

## 9. Test plan

All tests are synthetic. Each runs under both modes, with mode 2 where the host
has it, and on arm64 (macOS) and x86-64 (Linux CI).

1. **Line race** (`test_spu_ppu_line_race.c`, extended). SPU GETLLAR/PUTLLC
   increments, PPU `lwarx`/`stwcx.` increments and PPU plain stores all hit one
   line, which a demoter thread keeps forcing into plain mode. A thread that does
   attach-then-detach cycles promotes it again. Check that every increment is
   kept, and that no commit writes a plain store back over (each plain store
   writes a strictly increasing value to its own word, and the final word must
   be its last value).
2. **Store against reservation.**
   - A plain-mode store (`spu_coh_quiet_store`) races a GETLLAR on a demoted
     line. The holder then waits for a lost-reservation event or commits.
   - Required: either the snapshot contains the store, or the reservation is
     lost.
   - Same-value stores included: the reservation must still be lost when the
     store came after the snapshot.
3. **Wide against narrow.**
   - A PUTLLUC or a multi-value DMA put writes a pattern across the line while
     PPU threads issue plain-mode 8-byte loads and 16-byte loads.
   - No 16-byte load may see two patterns.
   - No pair of successive loads by one thread may see a newer pattern followed
     by an older one.
4. **Read snapshot race** (`test_spu_ppu_read_snapshot_race.c`, extended with
   the quiet mode).
5. **Demotion against attach.** A thread loops attach, snapshot and detach while
   another loops demotion attempts and a third stores. Check I1 by asserting,
   while attached, that `P(L)` is set and no slot announces L.
6. **Path tests** (`test_spu_coh_version_paths.c`): GETLLAR, PUTLLC, DMA, PPU
   stores and store-conditionals, host sections and parked waits, with the quiet
   mode on and demotion forced between steps.
7. **Mutants.** Each must make at least one of the tests above fail. Compile-time
   switches in the test build (`COH_QUIET_MUTANT=n`):
   1. the plain store drops its fence (mode 1);
   2. promotion skips the slot wait;
   3. demotion skips the census re-check;
   4. attach reads `P(L)` before raising `H(L)`;
   5. the plain load drops its acquire fence (arm64 only);
   6. wide accesses skip promotion;
   7. GETLLAR attaches after its snapshot.
8. **Existing suites** with the switch on: every coherence suite in the Linux
   workflow's version-counter rerun, `test_wwsjm_run --mutants`, and
   `tools/test_coh_versions_suites.py`.
9. **Micro-benchmark** (`tests/bench_coh_marked_access.c`): per-access cost
   before and after, alone and with an SPU polling the line.

### 9.1 What was built and what it found (macOS arm64, M4 Pro)

| plan item | where | result |
|---|---|---|
| 1 line race | `test_spu_ppu_line_race.c`: rounds for quiet mode 1 and 2, contexts detach after each commit, demoter thread | passes; about 200-300 demotions and promotions per round |
| 2 store against reservation | `test_spu_coh_quiet.c`: store race (counter words, a plain-store sequence) and LR race (each store that completes after a snapshot must cost that reservation; same values count) | passes; about 44,000 demotions and promotions per store race |
| 3 wide against narrow | `test_spu_coh_quiet.c`: wide race (PUTLLUC and 128-byte writes against 8- and 16-byte loads) | passes; about 5,000-25,000 promotions per round |
| 4 read snapshot race | `test_spu_ppu_read_snapshot_race.c`: rounds for quiet mode 1 (loads take the line) and 2 (snapshots) | passes |
| 5 demotion against attach | the LR and store races (the demoter thread runs throughout) together with mutants 3 and 4; there is no separate I1 assertion test | caught by mutants 3 and 4 |
| 6 path tests | `COHV_PATHS_QUIET=1/2 test_spu_coh_version_paths` | passes |
| 7 mutants | `tools/test_coh_quiet_mutants.py` (the races with the test-only window delays, `COH_QUIET_TEST_DELAY`) | On arm64, 1, 2, 3, 4, 6 and 7 are caught on every run. On x86-64 (Linux CI), 2, 3, 4, 6 and 7 are caught. 1 (the plain store's fence) is not reproduced there: the store-load reordering it permits lives in the store buffer, and no software delay widens that window. 5 (the plain load's acquire fence) is not reproduced on either: it needs arm64 to reorder two loads across a call around a concurrent promotion. Both fences stay, because the memory model requires them (7). |
| 8 existing suites | `tools/test_coh_quiet_suites.py`; every suite in the workflow's version-counter rerun with `PS3RECOMP_COH_QUIET_LINES=1` and `=2`; `tools/test_coh_versions_suites.py` with `=1` and `=2`; `test_wwsjm_run.py --mutants` (it sets its own environment, so it runs the default scheme) | all pass |
| 9 micro-benchmark | see the table below | |

The sanitizers were not run. On this host the ThreadSanitizer and
AddressSanitizer runtimes crash or hang at startup, even for a hello-world
program. The data accesses are relaxed atomics throughout, so ThreadSanitizer
would check that and nothing about the ordering argument.

Per-access cost, ns. The line is in plain mode for the "after" column; the
second number in each cell is with an SPU polling the line:

| access | before (protocol) | after (plain mode) |
|---|---|---|
| store, plain-store entry (`spu_coh_quiet_store`, the fast wrapper's call) | 5.7 / 12.2 (`cohv_write`) | 2.2 / 3.5 |
| store through `g_spu_coh_ops->write` (`VM_WRITE_COH`, no fast accessors) | 5.7 / 12.2 | 5.3 / 7.7 |
| load (`ps3_spu_ppu_read_copy`) | 5.2 / 10.4 | 2.0 / 2.0 |

Most of the remaining 2 ns on macOS is the cost of reaching thread-local storage
through the macOS thread-local-variable call. Windows and Linux reach it with a
segment-register load.

## 10. Rollout

Opt-in only. The PC A/B (Dom 256 and Training, through the replay launcher)
compares these arms:

- default;
- `PS3RECOMP_COH_QUIET_LINES=1`;
- `=2`;

each also with `PS3RECOMP_COH_STATS=1`. Making it the default needs the user's
approval of this specification and an A/B gain recorded in mag-recomp's
`docs/ps3recomp-flags.md`.
