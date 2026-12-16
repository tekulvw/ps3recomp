# Native queue order at a ring watch's arrival

Status: opt-in, Vulkan only. Off by default; with it off nothing here runs and
the reserved queue order behaves exactly as described under "Reserved queue
order for native work" in [RSX_EARLY_LABEL_RELEASE.md](RSX_EARLY_LABEL_RELEASE.md).

## The contract problem

A host that replaces one producer's command segment with native GPU work must
put its native batch at that segment's exact place in the queue: original work
the FIFO consumer submitted before the segment goes first, original work after
it goes second. On Metal the place is a command buffer enqueued at the boundary
and committed later, so the GPU orders the work and no CPU thread waits for the
host. Vulkan has no such slot, so `rsx_vulkan_backend_queue_order` keeps the
order on the CPU: `reserve()` starts a *hold*, every original `vkQueueSubmit`
after it is recorded instead of submitted, and `submit()` puts the native batch
on the queue followed by the recorded work.

While a hold is active, three kinds of wait block until it ends, with no time
limit:

- a wait on a fence whose submission is held (`vk_fence_wait`, the present
  thread's stage wait);
- a swapchain present, whose wait semaphore is signalled by held work;
- a device-idle wait.

`reserve()` needs the native lease, and the lease is refused (-4) whenever the
calling thread is inside an original scope or the owner is dirty. That is the
case on the FIFO consumer when a ring watch (`cellGcm_native_handoff_ring_watch`)
reports `RSX_NATIVE_WATCH_ARRIVED`: the report runs on the consumer at the
header, before it is decoded, while original work since the last boundary is
still outstanding. A host that needs the position therefore cannot take the
lease from the report.

The workaround that a host can build today is to reserve early, on the thread
that submits the producer job, and to release the hold when the watch reports
arrival. That makes the release depend on the FIFO consumer reaching the
header. If, before it gets there, the consumer or the present thread waits for
held work (one of the three waits above), nothing can ever end the hold: the
consumer waits for the hold, the hold waits for the consumer. On a Windows
Vulkan run this froze the title screen with the present thread parked in
`vk_queue_present`.

Rule this note adds: **a hold must never wait for the FIFO consumer's own
progress.** It may begin only at a point the consumer has already reached, and
every wait for it has a deadline.

## Options

**(a) Reserve at the watch's arrival.** The host asks, ahead of time, for the
hold to start at a given watch's arrival. When the consumer reaches the header
and the words match, the runtime itself, on the consumer, makes the queue
consistent up to that point and starts the hold, before the host's report
runs. The report hands the host a token. Original work recorded after that
point is held until the host submits its native batch with the token, or
abandons it.

- The hold starts exactly at the header, so the position is exact.
- The hold starts at a point the consumer has already reached, so its release
  never depends on the consumer advancing: only on the host's worker.
- No lease is needed at the report; the runtime works inside the consumer's
  own original scope, which already excludes every other original writer.

**(b) A callback after the current batch, where the lease is free.** The
runtime would note the arrival and call the host once the consumer has left its
original scope, where the host can take the lease and `reserve()` as it does
today.

- Original work decoded between the header and the end of the batch would
  already be on the queue, before the native batch: the position would not be
  exact unless the consumer also stopped at the header, which needs a new
  stop-and-resume point in the walker that every other FIFO user would see.
- The lease must also find the owner clean, so a boundary flush would still be
  needed there, and a lease refused because the present thread holds its lock
  would lose the position altogether.

**(c) Order on the GPU instead.** Later original submissions could wait on a
timeline semaphore the native batch signals. On one queue that is a wait
submitted before its signal, which implementations that run a queue in order
block on (see the reserved-queue-order note). A second queue would avoid that,
but the borrowed owner has one queue, image ownership would have to move
between queues, and a host that never signals would hang the GPU instead of a
CPU thread, which is harder to recover from.

**(d) Hand the runtime a finished batch before arrival.** If the host's native
batch is already encoded when the consumer arrives, the runtime could submit it
inline at the header with no hold at all. This is the best case of (a), not an
alternative: it needs (a) for a batch that is not ready in time, plus a rule for
a batch whose watch then fails (its fence would never be signalled). It can be
added on top of (a) later.

**Chosen: (a).** It is the only option that keeps the position exact without
changing how the walker stops, and it removes the deadlock by construction
rather than by timing. The deadline below is the backstop for a host that
never submits.

## Specification

### Opt-in

- `rsx_vulkan_backend_queue_order_v2(rsx_native_queue_order_v2*)` with
  `abi_version` 2 and `hold_timeout_ms` in 1..60000. It returns the same
  `base` as the version-1 getter plus `arm_arrival`, `take_arrival` and
  `stats`. The call turns on, for this process, the hold deadline (every
  reservation, arrival or not) and the watch observer that arrival
  reservations need. `rsx_d3d12_backend_queue_order_v2` and
  `rsx_metal_backend_queue_order_v2` return -2 (unsupported).
- `PS3RECOMP_VK_ORDER_HOLD_TIMEOUT_MS=N` (1..60000) turns on only the
  deadline, for hosts that still use the version-1 `reserve()`. A version-2
  request overrides it.
- With neither, no deadline exists, the observer is not registered, the wait
  loops make the same untimed condition waits as before, and nothing below
  runs.

### Arrival reservation

1. `arm_arrival(userdata, lifetime, cookie)`, from any thread without the
   lease, after `cellGcm_native_handoff_ring_watch` returned `cookie` and before
   the writer can run. 0 armed; -1 invalid; -2 no watch observer in this
   build; -3 stale lifetime; -4 already armed or no room (64 entries).
2. When the watch reports `ARRIVED`, the GCM consumer calls the runtime's
   observer before the host's `consume`. For an armed cookie, on the consumer,
   inside an original scope:
   - refuse with -4 if this thread holds the native lease, a primitive is open,
     the frontend is recording or a hold is already active;
   - refuse with -6 if the owner or engine has failed, or a deadline expired in
     this owner lifetime;
   - refuse with -3 if the lifetime changed or the owner is closing;
   - otherwise submit any recorded engine batch (so everything before the
     header is on the queue, unheld), then start the hold, with its deadline,
     and keep its token for the cookie.
   For any other watch outcome the arm is dropped and no hold starts.
3. In `consume`, `take_arrival(userdata, lifetime, cookie, &token)` returns 0
   and the token if the hold started; the token is then the caller's, to be
   passed exactly once to `base.submit` (with a batch, or NULL to abandon). It
   returns the refusal status from step 2 if the hold did not start, and -3 if
   the cookie was not armed or the watch did not arrive. Called before the
   watch reports, it disarms the cookie (-3): a host that cancels its watch
   disarms it this way. Each arm is taken at most once; an arm left over from
   an earlier owner lifetime is reused.
4. When `consume` returns, a hold that started at that arrival and was not
   taken is abandoned: the held work goes to the queue and `untaken` counts it.

The host must not need the FIFO consumer, or the native lease, to submit or
abandon a taken token: the lease is refused while any hold is active, and the
consumer may itself be waiting for the hold. Imports are validated before the
arrival, under a lease of their own.

### Deadline (fail safe)

- Every hold started while the deadline is on records its start time. Any
  thread that would wait for the hold (fence, present, present-thread stage,
  device idle) waits at most until start + timeout. A thread that finds the
  deadline passed (a waiter, or an original submission that would be held)
  ends the hold itself:
  - the held submissions go to the queue in their original order;
  - `timeouts` counts it and a bounded log line names the waiting site;
  - the expired token is remembered: `submit` with it returns
    `RSX_NATIVE_QUEUE_ORDER_EXPIRED` (-5) and does not submit the native batch,
    which no longer has a place in the order;
  - a failure is latched for this owner lifetime: `reserve()` returns -6 and
    arrival reservations are refused with -6, until the owner's generation
    changes.
- The deadline never makes the native batch late-but-submitted: after expiry,
  late native work is refused, so the host aborts its external publication
  (`rsx_draw_engine_native_abort_external`) instead of drawing out of order.
- A hold nobody waits for and nobody submits into is ended by the next
  original submission after its deadline, so held work never grows without
  bound.

### Present and device-idle

- A present during a hold waits for the release as before, but at most until
  the deadline; `PS3RECOMP_VK_DEFER_HELD_PRESENT` keeps deferring the present
  instead, as before.
- A device-idle wait during a hold waits for the release, at most until the
  deadline, then waits for the device.

### Threads and locks

- Consumer at arrival: GCM consumer lease, then the owner gate (original
  scope), then `queue_mu`. That is the order every original submission already
  uses. The arrival path never takes `present_mu`, so a present thread that
  holds `present_mu` while it waits for the hold cannot block it.
- The arm table has its own mutex, held only to read or change an entry, never
  while taking another lock.
- The GCM registry lock is never held while the observer runs; the observer is
  called outside it, like `consume`.
- Expiry runs under `queue_mu`, on whichever thread sees the deadline first;
  the host's `submit` also runs under `queue_mu`, so the two are serialised and
  exactly one of them ends a hold.
- Waiters release `queue_mu` while they wait (condition wait), as before.

### What the host sees

- The watch report is unchanged (same event, same statuses). For an armed
  cookie, `take_arrival` inside `consume` says whether a hold started there.
- `base.submit` returns the native `VkResult`, -3 for an unknown or consumed
  token, and -5 for a token whose hold expired.
- `stats` reports reservations, arrival reservations and refusals, held
  submissions, abandoned and untaken holds, timeouts, release failures, the
  latched state and the effective timeout.

## Host calls (Vulkan)

```c
rsx_native_queue_order_v2 q = { .abi_version = RSX_NATIVE_QUEUE_ORDER_V2_ABI,
                                .struct_size = sizeof q, .hold_timeout_ms = 250 };
rsx_vulkan_backend_queue_order_v2(&q);                 /* once the owner is borrowed */

/* job submission thread, after arming the watch */
cellGcm_native_handoff_ring_watch(&watch, &cookie);
q.arm_arrival(q.base.userdata, q.base.lifetime, cookie);

/* watch consume callback, status == RSX_NATIVE_WATCH_ARRIVED */
uint64_t token;
if (q.take_arrival(q.base.userdata, q.base.lifetime, e->source.cookie, &token) == 0)
    hand_to_native_worker(token);

/* native worker, no lease */
int r = q.base.submit(q.base.userdata, q.base.lifetime, token, &submit_info, fence);
/* or q.base.submit(..., token, NULL, NULL) to abandon; r == -5: expired, not submitted */
```

## Tests

`tools/test_vulkan_queue_order_arrival.py` builds the real Vulkan backend
against a recording stand-in for the queue (no device, no window) and checks:
arrival reservation and submit order, abandon and untaken release, the
deadline on a fence wait, a present and a device-idle wait, the latched
refusal and the expired token, refusals at arrival, and that without the
opt-in a hold still waits untimed and no observer is registered.
`tools/test_gcm_native_handoff.py` checks that the GCM observer sees each
watch outcome once, before and after `consume`, and that without an observer
the report is unchanged.

## Future work

**Inline submit at arrival (option (d)).** Not planned for now. If a host's
native batch is regularly encoded before the consumer reaches the header, a
later version could let the host hand the runtime a finished batch (command
buffer, signal semaphores and fence) when it arms the watch. On `ARRIVED` the
runtime would submit that batch itself, on the consumer, at the point where it
would otherwise start the hold, so no hold and no deadline would be needed for
that frame. It would build on the arrival reservation above rather than replace
it:

- a batch that is not ready at arrival falls back to the hold and token;
- a batch handed over for a watch that then fails, is cancelled or is taken in
  a later owner lifetime must be returned to the host unsubmitted, with a
  status the host can tell apart from a refusal, because its fence would
  otherwise never be signalled;
- the hand-over needs an ownership rule for the command buffer and semaphores
  between arming and arrival, and must not need the native lease.

Measure first: it is worth adding only if holds started at arrival show up as
a cost in the host's own timings.
