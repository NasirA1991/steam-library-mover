# Steam Library Mover v0.3.0 — alpha

**This alpha moves real game files and removes the originals after a successful move.**
Keep an independent backup of irreplaceable saves and game data. Close Steam and all games
before moving files.

## Library and transfer controls

- Use **List** for sortable columns or **Grid** for artwork. Both views use the same selection.
  The window remembers your view. Press **Ctrl+F** to search and **Esc** in the search box to clear it.
- Filters keep checked games in the batch. The count above the list identifies hidden selections.
  **All visible** toggles the filtered games in both views. **Clear** removes all checks across libraries.
- Right-click a grid tile for game actions or drag it to a library. Double-click or press
  **Enter** to include the game and review the transfer. **Space** toggles its check.
- The bar estimates free space while copying the reported game payload. Even on the same drive,
  both copies must fit until cleanup. Review checks the selected extra components before starting.
- The toolbar shows Steam status. Find **Show tools** in **View**, and Library Health,
  NTFS Doctor, Recovery and Settings in **Tools**.

## Transfers and recovery

Quick mode skips unnecessary hashing. Full verification remains the default. The mover checks
for source changes during copying and reads back the Steam metadata before removing the
source manifest. Recovery checks both component paths against the game manifest. If the source
has shrunk, or Steam has made independent changes to the library database, preserve both copies
and review the [recovery guidance](https://github.com/NasirA1991/steam-library-mover/blob/v0.3.0/docs/SAFETY.md#backups-and-journal).

A new library can receive its first Proton prefix even if a transfer was interrupted before
the mover created `steamapps/compatdata`. Recovery also accepts this state in 0.2.1 journals.
The dialog explains why resume is unavailable. Rollback scans run in the background. You can
cancel those checks before rollback starts changing files.

Recovery checks that destination components belong to this operation and that shared Proton
prefixes still resolve to the recorded path. Older journals need a complete matching copy for
any component already present. Resume checks space for outstanding writes on each drive.
Planning rejects symlinked game directory parents such as `steamapps/common` before copying.

If a save changes after verification, the mover checks the source again before commit and during
cleanup. Inspect any preserved source files for newer saves before removing them.

If the mover cannot record the cleanup phase after committing the destination, it keeps the
source payload. If it cannot save completion, Recovery may still list the operation. Check the
log and both libraries before cleaning up any leftover files.

## Safety notes

- A filename or symlink target that cannot round-trip through UTF-8 blocks the affected move.
  Back up the game, check the reported directory and repair the affected names or links before
  rescanning. Avoid bulk renaming because mods and saves may refer to those paths.
- Full SHA-256 verification remains the default. Quick verification checks paths and sizes only and
  cannot detect same-size corruption.
- Planned-size validation compares total component bytes. It catches a source that grows or shrinks
  between planning and copying/resume, but it is not a per-file content signature captured at plan
  time; full verification still checks the copied content against the source at copy time.
- The source remains authoritative until the destination verifies and the Steam manifest is
  committed. Cancelling before that point keeps the source intact.
- Rollback is available while the source manifest still exists; a crash after the source manifest
  has been removed is past the automatic rollback window.
- This is an alpha release: keep an independent backup of saves and irreplaceable data.

## Installation

Build from source using the [README](https://github.com/NasirA1991/steam-library-mover/blob/v0.3.0/README.md#build-from-source). Published releases provide these assets.

- `Steam_Library_Mover-x86_64.AppImage` — portable artifact.
- `steam-library-mover-*.pkg.tar.zst` — Arch Linux / CachyOS package.
- `steam-library-mover-*.tar.gz` — source archive.

The AUR packages are `steam-library-mover` (source) and `steam-library-mover-bin` (prebuilt). A
Flatpak build is **not** part of this release because host Steam/Proton process detection inside the
sandbox has not been validated.

## Known limitations

- Resume is supported before the manifest commit, not as an undo of a completed move. A crash after
  the source manifest is removed but before payload cleanup is a terminal failure state; keep the
  journal/log and clean up manually.
- Same-size content changes to the source between planning and copying are not detected by the
  planned-size check.
- xattrs, ACLs and file capabilities are not preserved.
- Flatpak as an application format remains experimental and is not published.
