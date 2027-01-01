# Safety model

Steam Library Mover is a destructive file-management tool. Its safety claims depend on the checks
and ordering described here; do not weaken them casually.

## Requirements before a move

- Steam is completely closed, including `steamwebhelper`, Flatpak Steam, and any Proton/Wine
  processes.
- The game is fully installed, not updating, validating, downloading or otherwise busy.
- The destination is an existing Steam library registered in `libraryfolders.vdf`.
- Both library directories and their `steamapps` subdirectories must exist. A missing
  library cannot borrow the free-space reading of its parent filesystem. Cached capacity
  stays hidden until a fresh scan completes.
- The user has write access to both libraries and enough free space.
- No destination game, manifest, shader cache, Workshop data, or **different** Proton prefix exists.
- The destination filesystem can represent every filename (NTFS/exFAT/FAT32 checks run first).
- FAT32 and exFAT destinations cannot preserve hard links. Planning blocks a component
  when two or more names in its tree refer to the same regular file. A single name with an
  additional link outside the tree can still be copied.
- A moved Proton prefix is checked against its resolved destination filesystem. A Linux
  prefix target can contain names that would be invalid on the Windows game drive. Special
  files such as FIFOs block the move during planning.
- The tool is not running as root.

The planner records these as blockers and the executor rechecks the important ones immediately
before modifying anything. During copy and verification it also polls for Steam, game and
Proton/Wine processes every 30 seconds; if one starts, the operation stops before commit and can
be resumed after it is closed. The GUI and CLI also hold a machine-wide advisory lock so two
instances, including instances under different users, cannot modify libraries at the same time.

Before copying, the executor probes exclusive rename support with temporary entries in the
relevant directories. Directories require `RENAME_NOREPLACE`. A driver that lacks it will
stop the move before copying. For regular metadata files the mover can create a hard link
at the final name and unlink the staging name. A concurrent file at the final name blocks
publication. Mount checks use fresh snapshots for each game, sync grouping and commit.

## NTFS Doctor

The Doctor resolves existing ancestors before creating a target. It rejects read-only,
network, volatile, Windows and unrecognized targets. Hidden files and dangling symlinks
count as data when checking the old directory. It stages a replacement link beside an
existing link and renames it into place. Replacing an empty real directory requires
`RENAME_EXCHANGE`. Without that operation the original directory stays in place.

## Move transaction

```
Planned
  → copy game + prefix + shader/Workshop payload
  → sync each component before full SHA-256 verification (default)
  → sync destination filesystems
  → revalidate source manifest + library database + processes
  → write destination manifest atomically
  → update libraryfolders.vdf atomically (backup first)
  → remove source manifest
  → move source payload to a trash name and delete it
  → done
```

**Source deletion only happens after the destination has been verified and synchronized.** Full
SHA-256 verification is the default. Quick verification is an explicit opt-out that compares paths,
types and sizes only, and cannot detect same-size corruption; the GUI and CLI label that risk. The
source manifest is removed only after the destination manifest is written and the library database
is updated. Until that point the source installation remains valid.

For full verification, the mover requests writeback on the destination filesystem before
checking each copied, repaired or reused component. A reported sync error stops the move.
The mover asks Linux to discard cached destination pages before reading the files. The
filesystem may retain them, so a matching checksum cannot guarantee physical media readback.
Full verification rereads the source on Windows-compatible, FUSE and unknown filesystems.
It also rereads recently changed files to reduce the risk of missing two edits within the
same filesystem timestamp interval. Both verification modes retain the final sync before committing the manifest.

The executor also compares the bytes actually copied (or verified during a resume) with the planned
component size. A size mismatch stops the move before the destination manifest or library database
is written. Regular files are checked for identity and size before copying and for size and change
time after copying. During verification the mover records a fingerprint of the source tree,
including paths, file identities, sizes, change times, modification times and symlink targets.
It compares that fingerprint before commit and again after moving the source aside for cleanup.
If the source changed, the mover preserves it and reports its location. The fingerprint is
metadata, so it cannot catch every concurrent edit. Keep both libraries idle throughout the move.

Before removing the source manifest, the mover reads both manifests and the updated database
back. Unexpected content stops cleanup. If source manifest removal fails, the mover
tries to restore the original `libraryfolders.vdf` before removing the destination manifest.
If restoration fails, both copies remain for recovery.

After removing the source manifest, the mover syncs its parent directory. If that sync
reports an error, the mover keeps the source payload and reports a cleanup warning.

If cleanup fails after the source manifest is removed, the game is already registered and complete
at the destination. Check for newer saves or other changes in the retained source files before
removing anything. If the original path was recreated, the warning identifies the hidden copy.

## Prefix rule

Resolve the effective prefix path on both sides:

- If the library has a real `compatdata` directory, the prefix is `<compatdata>/<appid>`.
- If it is a symlink, resolve the symlink first.

If the source and destination effective prefixes resolve to the same directory, **skip the prefix
move**. This is the primary fix for Steam's “content file locked” bug with shared compatdata
symlinks. If both prefixes exist and resolve differently, the move is blocked; the tool never merges
or overwrites Proton prefixes.

## Backups and journal

Each operation writes to `~/.local/state/steam-library-mover/operations/<opId>/`:

- `journal.json` — phase, components, destination identities, paths and state.
- `log.txt` — human-readable operation log.
- `backup/libraryfolders.vdf` — original library database.
- `backup/appmanifest_<appid>.acf` — original manifest.

Keep the state directory on a filesystem that enforces Unix permissions. The mover
checks mode 0600 before writing journal or backup data and stops if the filesystem
cannot enforce it. This requirement applies to the state directory even when the game
library is on a separate drive.

Journal and log files are mode 0600. They contain local paths but no Steam credentials or
environment data. After a move finishes, operations in a final state (`done`,
`done-with-warnings`, `rolled-back`) are pruned to the 20 most recent. Unfinished, failed and
cancelled operations are kept until Recovery resumes, rolls back or forgets them.

The mover creates a temporary sibling for each new destination component, records its device
and inode in the journal, then renames it into place without overwriting an existing path.
An interruption before publication can leave an empty `.slm-stage-*` directory or a temporary
metadata file beside the intended destination. Recovery does not delete unverified siblings.
Once the final name appears, recovery can check it against the recorded identity.
Recovery refuses a missing ownership record, a replaced component or an unexpected entry in a
partial tree. The mover recognizes temporary names scoped to that operation. Device identities
can change after remounting. If recovery refuses a path, keep both copies and inspect the log.
For older journals without ownership records, existing components must match the source exactly
under full verification. Incomplete older copies may require manual recovery.

Recovery checks that each component belongs to the recorded game and library. A Proton prefix
may use the library's resolved `compatdata` target. A new destination may lack that directory
until its first prefix is copied. Shared prefixes must still resolve to the same recorded directory
from both libraries. A broken symlink blocks recovery. Planning rejects redirected parents such
as a symlinked `steamapps/common`. Before discarding a partial destination for repair, the mover
rechecks the source size and the destination entries.

Rollback requires the original source manifest and checks any destination manifest against its
backup. Before removing a destination component, it checks that the source still has the planned
byte count. The library database must match the backup or the exact result of applying this
move to the backup. In the latter case, rollback restores the backup before removing any files.
Rollback removes the destination manifest and syncs its parent directory before deleting
destination payloads. A reported sync failure stops deletion and allows a retry.
Unrelated database changes stop rollback. Preserve both copies and the journal for manual review
if recovery reports a conflict. Open **Recovery → Open folder** to compare the journal and backup
with the current manifest and `libraryfolders.vdf`. Restoring an old database over unrelated edits
can remove other games' registrations. If the source manifest is gone, verify the destination
installation and saves before manually removing any leftover source files.

Rollback remains available after the database update until the source manifest is removed,
subject to these checks. It refuses to run as root or while Steam or a relevant game is running.

## Keep-source backup mode

When `keepSourceBackup` is enabled, the game is registered at the destination exactly like a normal
move, but the source game folder, shader/Workshop data and any moved Proton prefix are renamed to
hidden `.slm-backup-<appid>-<random>` entries instead of being deleted. The source manifest is still
removed so Steam does not see a duplicate installation. Source disk space is therefore not freed
until you remove those backups. Paths are reported in the completion dialog and logged in the
journal.

## Library Health quarantine

**Tools → Library Health…** can move stale lock and manifest temporary files into a hidden
`.slm-quarantine` directory next to the original file. The original file is renamed, not deleted, so
it can be restored. Quarantine is refused while Steam or any Proton/Wine game is running. Source
backups created by keep-source mode are reported but never removed automatically.

The health scan is read-only. Orphaned payloads, prefixes, shadercache and Workshop content are
reported for manual investigation; the app does not delete them.

## Startup scan cache

The startup cache is a display convenience only. It is written after a successful scan under
`~/.cache/steam-library-mover/` and may contain stale game/library data. The app always runs a fresh
scan in the background; Review, Library Health and NTFS Doctor are blocked while the cached view is
in use. The cache is never consulted by the planner or executor.

## Reflink copies

On reflink-capable filesystems the copy engine clones each regular file with `FICLONE` and then
performs the same metadata, journal and verification steps as a byte copy. The destination is an
independent CoW file; source changes after the clone do not affect it. If cloning is unsupported,
the engine falls back to the normal read/write loop. The fast path never bypasses verification or
the manifest/VDF commit barrier.

## Pause and cancellation

Pause is checked between copy chunks and at file boundaries; it applies to the current game and to
the start of the next game in a batch queue. Cancellation is checked during copying and verification.
A cancelled move leaves the source intact and may leave a partial destination. Recovery can resume the
operation before the manifest commit begins: it verifies and reuses complete destination components,
and repairs incomplete or corrupt components after the checks above. Free space is checked per
filesystem for outstanding writes. A component that needs recopying is checked again after its
partial copy is removed. You can also roll back the partial copy.
Cancellation is intentionally ignored once the manifest commit begins so that the library database
and manifests cannot be left in a half-updated state.

In a batch queue, each successful move refreshes the VDF snapshot before the next game so that the
next manifest/VDF commit sees the updated library database. Free-space planning reserves the full
batch requirement before queueing. Review recalculates the bytes and safety margin for
each selected game on each affected filesystem when you change the selection. Keeping
source backups removes the expected space savings from the estimate.

## Deletion safety

- Only known components from the plan/journal are removed.
- Top-level game directories must be real directories, not symlinks.
- Symlinks are unlinked, never followed.
- Source payloads are renamed to a hidden trash name and then removed recursively without traversal
  through symlinks. Deletion is anchored at directory descriptors, opens children with `O_NOFOLLOW`,
  and rejects changes of device, as does the initial tree scan. Same-device bind mounts
  cannot be distinguished by this check. If the quarantine rename fails, cleanup stops
  with a warning.
- Cleanup can temporarily grant owner permissions on a directory owned by the current
  user inside the removal tree. On failure it attempts to restore the original mode.
  Opening an unreadable directory this way requires Linux `/proc/self/fd` access.
- The compatdata library symlink itself is never removed.

## Known limitations

- Resume is supported for operations interrupted before the manifest commit. If the process crashes
  during or after the commit, roll back if the source manifest still exists; otherwise Recovery
  reports what remains. Keep-source backups are a manual fallback.
- Batch queues stop at the first failed move; unfinished games are not attempted. Re-plan them.
- Unknown filesystem types are refused. `fuseblk` cannot be distinguished reliably from
  NTFS/exFAT/FAT32 by mount type alone, so it is treated as Windows-compatible with an explicit
  warning; verify the actual filesystem when using FUSE mounts.
- The GUI never creates/registers a new Steam library or adds a new drive entry. It only updates the
  moved game's existing `apps` entry, with a VDF backup.
- Free space is checked at plan time, at execute start and immediately before commit, not
  continuously during a copy.
- If the destination already has a shader cache for the game, the existing cache is kept
  and the source cache is not copied; the source cache is left in the old library and can
  be removed manually. Steam regenerates shader caches safely.
- xattrs, ACLs and file capabilities are not preserved. Sparse holes are copied by data extent when supported; unsupported filesystems fall back to a normal copy. Symlinks, ordinary permissions and mtimes are preserved best-effort. The mover strips setuid,
  setgid and sticky bits. Scans reject filenames and symlink targets that cannot round-trip through
  the app's text encoding.
- Flatpak builds cannot detect host Steam/Wine processes without a host-spawn permission; do not
  ship a Flatpak build without validating that path.
- A network filesystem destination is refused; only local block-backed filesystems are
accepted as destinations (tmpfs/ramfs/overlay are refused, not just warned about).
