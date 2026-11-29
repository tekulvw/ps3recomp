# Single local HTTP route implementation plan

**Goal:** Permit one owner-qualified real local GET while keeping every other
HTTP destination behind an explicit pre-network stop.

- [x] Add actual guest-HLE subprocess tests: loopback XML transport, fatal
  network tripwires for malformed/nonmatch/body/query cases, capture priority,
  legacy default and log canaries. Observe RED before policy implementation.
- [x] Add bounded tuple validators and capability header, retaining raw URI/Host
  and capture behavior. Validate before resolver/socket; use numeric IPv4 only.
- [x] Run focused HTTP regressions, inspect source/privacy/diff, publish a
  focused integration PR without changing root/native/SDK adoption or services.
