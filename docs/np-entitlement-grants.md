# Granting NP entitlements and upgrade licenses

By default the local NP holds no purchased content:
- `sceNpManagerGetEntitlementIdList` lists nothing;
- `sceNpManagerGetEntitlementById` answers `ID_NOT_FOUND` and writes nothing;
- `sceNpDrmVerifyUpgradeLicense[2]` answers `LICENSE_NOT_FOUND`, or an explicit error for a present license file it
  cannot verify.

A title can be told that it owns content with an explicit, opt-in policy:

```
PS3RECOMP_NP_ENTITLEMENTS=<token>[,<token>...]
```

A token is either `*` or an ID of 1 to 47 characters from `[A-Za-z0-9_-]`, and there can be at most 64 tokens. If
any token is malformed, the whole policy is refused: nothing is granted, and every lookup prints why.

| import | named ID | `*` |
|---|---|---|
| `sceNpManagerGetEntitlementById` | owned | owned |
| `sceNpManagerGetEntitlementIdList` | listed, if it fits a 32-byte entitlement ID | not listed: no ID is invented |
| `sceNpDrmVerifyUpgradeLicense[2]` | `CELL_OK` | `CELL_OK`, for any ID that is a safe file name |

## What "owned" means
- **An entitlement record:** a granted entitlement is reported as non-consumable. It has no creation or expiry date,
  and both `remainingCount` and `consumedCount` are zero. A grant therefore never offers a title something to
  consume, and never starts a consumption ticket.
- **An upgrade license:** this is a key, not content. A granted ID answers `CELL_OK` without looking for, or pretending
  to verify, a license file.

## What the policy does not touch
- **DRM on real files.** `sceNpDrmIsAvailable[2]` answers for the file it is given. The policy never makes a missing
  file exist.
- **The store and purchase flows.** `sceNpCommerce2*` and `sceNpDrmExecuteGamePurchase` stay explicitly unsupported.
  With content granted there is nothing to buy.
- **cellGame.** Boot, data and content-permission checks are not entitlement checks.

## How it is read
The variable is read on each call. Set it before the title starts; it is not meant to be changed while the title
runs.

Each granted answer is logged, so a run shows which IDs were treated as owned. See
`libs/network/np_entitlement_policy.h` for the grammar.

Tests: `libs/network/tests/test_np_entitlement.c` and `tools/test_np_drm_upgrade.py`. Both are synthetic.
