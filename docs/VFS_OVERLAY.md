# File overlays for disc and HDD mounts

A port sometimes needs the game to see a few of its files changed, for example one settings
archive rewritten for a different server, while every other file stays the original. Without
runtime help the only way is a second view of the whole game tree (copies, or links that archive
tools still count at full size). The runtime can use separate directories holding just the changed
files for the disc mount (`PS3_VFS_OVERLAY`) and HDD mount (`PS3_HDD0_OVERLAY`). Both are optional.

## Behaviour

- **Off by default.** An unset or empty overlay variable leaves that mount's files unchanged.
- **Where each applies.** `PS3_VFS_OVERLAY` applies to translated host paths under `PS3_VFS_ROOT`,
  the directory that holds `PS3_GAME`. `PS3_HDD0_OVERLAY` applies to translated host paths under
  `PS3_HDD0_ROOT`, the directory that holds `game/<title>/`. Each overlay requires its matching
  root to be explicitly set to an existing directory. A missing, empty or invalid root is reported
  once on stderr and uses the original path. All three file layers (`sys_fs`, library `cellFs`
  and the PPU `cellFs` HLE) support HDD replacements. The library's default HDD mapping adopts
  `PS3_HDD0_ROOT`; an explicit `cellfs_add_path_mapping` still takes precedence.
- **Layout.** Each overlay directory mirrors its own root. For the disc mount,
  `<overlay>/PS3_GAME/USRDIR/a/b.bin` replaces `<root>/PS3_GAME/USRDIR/a/b.bin`. For the HDD mount,
  `<hdd-overlay>/game/<title>/USRDIR/a/b.bin` replaces
  `<hdd-root>/game/<title>/USRDIR/a/b.bin`. Paths outside the matching root, including sibling
  directories that merely share its prefix, are unchanged.
- **Both together.** The two overlays can be enabled together. HDD replacement is selected before
  the disc overlay and is final: even if the HDD replacement directory lies inside `PS3_VFS_ROOT`,
  the selected replacement is not mapped again through `PS3_VFS_OVERLAY`.
- **Only ordinary files.** A path is redirected when the overlay has an ordinary file (or a link to
  one) at the same relative path. Directories in the overlay are never used, so opening, listing
  or checking a directory always uses the root's own directory, and a listing shows the root's
  entries.
- **Whole-file replacement.** A redirected path supplies the overlay's file for open, read,
  stat, fstat and the per-entry size in a directory listing. The disc guest mount
  `/dev_bdvd` remains read-only, even if the underlying host directory or private overlay is
  writable: write/create/truncate opens, path truncation, rename (either endpoint), deletion
  and directory creation/removal return `CELL_EROFS` before host I/O. HDD files remain writable;
  HDD replacements receive writes instead of the root's files. Files that are not in an HDD
  overlay, including new files the game creates, behave as without that overlay.
- **Matching.** Separators may be `/` or `\`, repeated separators and `.` components are ignored,
  and on Windows the root prefix is compared without regard to letter case (the rest of the path
  follows the file system's own rules, since it is looked up there). A path with a `..`
  component is never redirected, so a path cannot leave the overlay directory.
- **Looked up on use.** The overlay's file is looked up each time a path is translated; nothing is
  cached, so a port may create the overlay before boot and needs no restart rule beyond that.
- **Visible.** Each mount independently announces its overlay and root on stderr, and its first
  redirects name the files they redirect. A missing or invalid overlay directory, or a redirected
  path too long for the caller's buffer, is reported and that path keeps the root's file. Existing
  disc diagnostics retain the `[vfs] overlay` prefix; HDD diagnostics use `[vfs] hdd0 overlay`.

For example, keep a separate HDD file replacement without modifying the installed tree:

```sh
export PS3_HDD0_ROOT=/path/to/dev_hdd0
export PS3_HDD0_OVERLAY=/path/to/hdd-file-replacements
# A replacement at hdd-file-replacements/game/TITLE/USRDIR/settings.bin
# supplies the corresponding /dev_hdd0/game/TITLE/USRDIR/settings.bin.
```

## Where it lives

`runtime/syscalls/sys_fs.c` shares the normalization and ordinary-file logic between both mounts.
The shared `ps3_vfs_ps3game_fallback` selects an HDD replacement first, then applies the existing
disc-layout fallback and disc overlay when no HDD replacement was selected. PPU and raw-syscall
HDD early-return paths call `ps3_vfs_hdd0_overlay_apply` directly, preserving their existing HDD
layout behavior when the overlay is off or no replacement matches. The PPU
`cellFsGetDirectoryEntries` passes each entry's path through the same function before reading its
size, so a listing agrees with `stat`.

Ports that require this HDD support can include `include/ps3emu/vfs_overlay.h` and require
`PS3RECOMP_HDD0_OVERLAY_VERSION >= 1` during configuration or compilation. An older SDK without
that capability should be rejected explicitly instead of silently ignoring its overlay setting.

## Tests

`python3 tools/test_vfs_overlay.py` builds the real `cellFs`, `sys_fs` and PPU file layer with a
synthetic game tree and overlay (no game data) and checks, in separate processes: no change
without the switch; the overridden file through all three translators, PPU `cellFsOpen`/`Read`,
`cellFsStat`, `cellFsFstat` and a directory listing's entry size; every other file, directories
and non-overlaid files from the root; refused disc writes preserving both trees; `..`,
sibling-prefix and directory-in-overlay cases; and the warnings for a missing root or overlay.
The HDD cases also exercise real open/read/stat/fstat/write operations through all three file
layers, absent/empty/missing/invalid mount and overlay configuration, directory listings without
an overlay union, trailing separators and a concurrently enabled disc overlay with a bait file
that would expose accidental remapping of the selected HDD replacement.

`python3 tools/test_disc_read_only.py` checks real library, PPU and syscall write/create/truncate
opens, library path truncation to 500 bytes, library/syscall rename in both directions, unlink,
mkdir and syscall rmdir. It verifies exact disc bytes with and without a private overlay and
retains successful HDD writes through all three layers. All inputs are invented temporary files.
