# Complete GETLLAR publication reads

The default GETLLAR path must return one complete aligned128-byte version when a participating writer publishes that line. Losing the reservation after returning a mixed line cannot undo data already observed by the guest. This is an independent architecture-correctness issue; it does not establish a cause for any application stall.

A deterministic real-MFC fixture pauses an actual PUTLLC after publishing a synthetic count but before publishing its held field. A previously registered GETLLAR reader uses the real fast re-reservation helper and returns a line containing the new count and old held field. A cold reader takes the existing writer lock and returns a complete line.

## Approach

Acquire the existing global lock before either default reservation path and retain it through line-to-LS and LS-to-reservation copies. Keep the known-holder registration shortcut. Acquiring ownership before rearming prevents an in-flight writer from invalidating the newly acquired reservation while the reader waits.

Leaving GETLLAR unlocked and relying on reservation invalidation does not satisfy the read contract. A new per-line protocol would be a larger change. The existing default writer ownership is sufficient and preserves its lock ordering. Versioned operations return through their existing separate implementation.

## Boundaries

Only the default GETLLAR ownership boundary changes. No guest stores, scheduler changes, publication observers, recorder schemas, generated headers, ABI changes or application constants are added. This serializes fast GETLLAR copies and can increase lock contention; no performance claim is made. Raw writers outside the coherence protocol remain outside this guarantee.

The regression compiles the actual channels/coherence implementation. Test-only wrappers observe the real reservation result and writer-lock admission and pause the real publication copy. Condition-variable handshakes establish the schedule, with finite deadlines and subprocess cleanup; no scheduling sleep determines success.
