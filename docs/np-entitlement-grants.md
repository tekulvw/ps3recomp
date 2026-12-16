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
  file exist. See "Add-on packs" below.
- **The store and purchase flows.** `sceNpCommerce2*` and `sceNpDrmExecuteGamePurchase` stay explicitly unsupported.
  With content granted there is nothing to buy.
- **cellGame.** Boot, data and content-permission checks are not entitlement checks.

## Add-on packs: licence files
Some titles do not ask NP about an add-on by ID. Instead, each pack installs a small licence-only EDAT, and the title
asks `sceNpDrmIsAvailable[2]` about that file's path to learn whether the pack is there. MAG retail 2.12 does this for
its map packs.

The runtime answers for the file:
- A path that resolves to an ordinary file answers `CELL_OK`, and its klicensee is recorded for the EDAT reader.
- A path with no file behind it, or a directory, answers `CELL_ENOENT`, as the title's own open of it would. No
  klicensee is recorded. A miss is looked up 3 times, 5 ms apart, because a Windows `stat` can fail briefly for a file
  that exists.
- An empty path answers `SCE_NP_DRM_ERROR_INVALID_PARAM`.

The guest path is translated the way the title's own `sys_fs` opens translate it, including `PS3_HDD0_ROOT` and its
overlay. A present file's licence is not verified, so an installed pack needs no console licence (RIF or RAP). Each
answer is logged as `available` or `not installed`.

`PS3RECOMP_NP_ENTITLEMENTS` does not change these answers: an installed pack is owned, and a missing one is not.

## How it is read
The variable is read on each call. Set it before the title starts; it is not meant to be changed while the title
runs.

Each granted answer is logged, so a run shows which IDs were treated as owned. See
`libs/network/np_entitlement_policy.h` for the grammar.

Tests: `libs/network/tests/test_np_entitlement.c`, `tools/test_np_drm_upgrade.py` and, for licence files,
`tools/test_edat_guest_klicensee.py`. All are synthetic.
