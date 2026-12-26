# Steam Library Mover v0.2.1 — public alpha

**This is an alpha release of a tool that moves real game files. Read the safety notes and keep an
independent backup of irreplaceable data.**

This release hardens the copy → verify → commit → cleanup transaction after an independent review of
v0.2.0. It adds planned-size validation, closes rollback and resume edge cases, refuses volatile
destinations, fixes a startup crash caused by saved sort preferences, and makes the transfer and
recovery interface more honest about cancellation and commit state.

## What changed in 0.2.1

### Safety and recovery

- **Planned-size validation** — the executor compares the bytes actually copied (or verified during
  a resume) with the planned component size. A source that changed after planning now fails before
  the manifest or library database is touched instead of completing with a partial game.
- **Rollback after the VDF commit** — rollback now works while the source manifest still exists,
  including the crash window between the `libraryfolders.vdf` update and source-manifest removal.
- **Stricter journal validation** — destinations must stay inside the destination library, except
  Proton prefixes under the destination's resolved `compatdata` target; a component whose
  destination is also its source is refused. A crafted or corrupt journal can no longer make
  rollback delete a shared prefix.
- **Shared compatdata resume** — resume accepts valid moves whose Proton prefix lands under the
  Steam root through a shared `compatdata` symlink.
- **Volatile destinations are blockers** — tmpfs, ramfs and overlay destinations are refused,
  matching the documented block-backed-filesystems guarantee.
- **Temporary-file handling** — verification ignores both `.slm-part-*` and `.slm-link-*`
  temporaries, and resume removes leftovers after reusing a verified component.
- **Sparse-copy fallback** — a sparse copy that aborts partway resets its partial output and hash
  before falling back to a normal copy.
- **Cross-user lock detection** — a lock held by another user is detected even when the lock file is
  not writable by the current user.
- **Journal and log hardening** — journal reads are capped at 4 MiB, VDF `\x` escapes require
  exactly two hex digits, `log.txt` is created with mode 0600 (repairing older logs), and
  `recover --resume` execution failures exit with code 3 and print the journal path.

### Interface

- **Startup crash fixed** — a saved sort mode other than "name" no longer crashes the window while
  it is being constructed.
- **Honest commit state** — once the manifest commit starts, Cancel is disabled and explained; the
  Recovery dialog prevents re-entrant resume/rollback while keeping its progress dialog cancellable.
- **Closing during a commit** — the window now warns that the current game must finish and does not
  offer a cancel that the executor ignores.
- **Sleep inhibition** — D-Bus calls are bounded to two seconds, a failure is reported to the user,
  and a hung system bus no longer freezes the window for the default timeout.
- **Artwork setting** — `SLM_DISABLE_ARTWORK=1` stays authoritative and disables the Settings
  checkbox without overwriting the saved preference.

### Development and testing

- The GUI tests compile on the project's Qt 6.4 minimum and no longer hang when the build or
  temporary directory is on tmpfs/ramfs/overlay.
- `SLM_MOUNTINFO_FILE` provides a deterministic mount table for tests and debugging.
- The test suite now covers the planned-size, rollback, resume-prefix, volatile-destination,
  journal-mode and stray-temp cases.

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

Download one of the release assets:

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
