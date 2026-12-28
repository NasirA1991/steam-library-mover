# Steam Library Mover v0.3.0 — alpha

Keep an independent backup of irreplaceable saves and game data. Close Steam and all games
before moving files.

## Library and transfer controls

- Use **List** for sortable columns or **Grid** for artwork. Both views use the same selection.
  The window remembers your view. Press **Ctrl+F** to search and **Esc** to clear the search.
- Filters keep checked games in the batch. The count above the list identifies hidden selections.
  The list header toggles visible games. **Clear** removes all checks across libraries.
- The transfer bar estimates destination usage from the reported game payload. Review runs
  a fresh preflight including selected extra components before starting.
- The toolbar shows Steam status. Find **Show tools** in **View**, and Library Health,
  NTFS Doctor, Recovery and Settings in **Tools**.

## Transfers and recovery

Quick mode skips unnecessary hashing. Full verification remains the default. The mover checks
for source changes during copying and reads back the Steam metadata before removing the
source manifest. Recovery checks both component paths against the game manifest. If the source
has shrunk, or Steam has made independent changes to the library database, preserve both copies
and review the [recovery guidance](SAFETY.md#backups-and-journal).

## Safety notes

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

Build from source using the [README](../README.md#build-from-source). Published releases provide these assets.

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
