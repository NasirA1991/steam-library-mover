# Testing

## Automated suite

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build --output-on-failure --timeout 60
```

The suite has 19 CTest suites. Run it as a normal user; some filesystem and GUI tests skip when
run as root, and a real move is always refused as root. The tests use temporary Steam roots, fixture
manifests and injectable mount tables. They do not need a writable real Steam library.

| Test | Focus |
| --- | --- |
| `tst_vdf` | Valve KeyValues parsing, escapes, comments, duplicate keys, round-trips and edits. |
| `tst_appmanifest` | ACF parsing, appid/install-dir checks and state flags. |
| `tst_mountinfo` | `/proc/self/mountinfo` parsing, path escapes and longest-prefix matching. |
| `tst_filetree` | No-follow scanning, hardlinks, symlinks, Windows names, case collisions and FAT32 limits. |
| `tst_fileops` | Descriptor-relative recursive deletion, symlink-swap resistance and file roots. |
| `tst_instance_lock` | Machine-wide lock rejection and reuse after release. |
| `tst_library` | `libraryfolders.vdf` loading, compatdata symlink resolution and app-map updates. |
| `tst_scanner` | Runtime classification, mixed-case keys, Snap roots and unavailable libraries. |
| `tst_process_check` | Game and prefix process detection, including `WINEPREFIX` and unrelated Wine sessions. |
| `tst_cli` | Numeric and legacy journal app IDs and unavailable libraries in list and Doctor output. |
| `tst_transferfaults` | Injected sparse I/O and sync failures, interrupted publication, exclusive rename, mount changes and cleanup. |
| `tst_mover` | End-to-end moves, prefixes, resume/repair, rollback (including the post-VDF-commit crash window and crafted-journal refusals), copy-time hash verification, parallel/sparse copies, atomic finalization, pause/cancel, NTFS and volatile-filesystem blockers, keep-source, batch VDF, journal/log file modes and pruned journals. |
| `tst_doctor` | Compatdata states, safe symlink setup, non-empty-directory refusal and idempotent targets. |
| `tst_scancache` | Scan-cache round-trip, stale capacity suppression and isolated cache directories. |
| `tst_health` | Stale lock/temp/orphan detection and quarantine renames. |
| `tst_theme` | Light/dark palette contrast. |
| `tst_uiformat` | Drive names, home display, subtitles and full-path tooltips. |
| `tst_artwork` | Local artwork, cache hits and disabled downloads. Live CDN fetching is a manual, network-dependent check. |
| `tst_gui` | Offscreen scan, model, selection, unavailable drives, batch space checks after deselection, backup estimates, health dialog, transfer strip, nested close prompts and simulated session shutdown. |

The GUI tests set `QT_QPA_PLATFORM=offscreen` and use temporary `SLM_STATE_DIR`, `SLM_CACHE_DIR`
and `XDG_CONFIG_HOME` paths. Process detection is injected in tests so a running host Steam client does
not make the suite flaky.

Tests that need a deterministic filesystem layout can set `SLM_MOUNTINFO_FILE` to a file in
`/proc/self/mountinfo` syntax; `MountTable::load()` reads it instead of the host mount table. The GUI
move test uses this so its temporary destination is not misclassified when `TMPDIR` is tmpfs. This is
a test/debug override only; do not set it for normal use.

CI runs the GCC Debug and Clang Release suites on Ubuntu 24.04, plus an Arch Linux release build.
Local results can differ from CI if the host has a different Qt patch release or a running Steam
client; see the sandbox caveat below.

## Manual NTFS test

Close Steam and run the script as a regular user with a persistent Linux home directory.
The script creates temporary libraries, moves a fixture in both directions, checks the
payload, shader cache, shared prefix and unrelated files, then cleans up. With no drive
arguments it needs ntfs-3g and uses sudo only to mount and unmount disposable loop images.
To test two writable NTFS volumes without sudo, supply their mount paths.

```bash
tests/manual/ntfs-loop.sh build/steam-library-mover-cli /mnt/drive-a /mnt/drive-b
```

The GUI suite simulates a session close during a move. For desktop acceptance, also test
logout in a disposable desktop session during a scan, active move, recovery and commit.
Check that the session can close during scans and that a veto leaves an active transfer intact.

## Real-machine acceptance

Never test the first real move on a large game.

1. Back up `~/.local/share/Steam/steamapps/libraryfolders.vdf` and the game's manifest.
2. Pick a small game that has a Proton prefix and is not updating.
3. Move it from one NTFS library to another. Confirm:
   - the source folder and manifest are gone;
   - the destination has the game and manifest;
   - the shared prefix remains where it was;
   - Steam shows the game only in the destination;
   - the game launches and saves are present.
4. Move it back.
5. Test a game from NTFS to ext4/btrfs, including prefix migration.
6. Test pause, cancel and recovery before trusting a very large game.
7. Test a batch of two games and confirm the second move sees the updated library database.

## Test environment caveat

The development sandbox may expose host filesystems read-only and may have Steam running. The suite
is written to avoid both: it uses temporary directories and an injectable mount table, and it does
not write to the real Steam libraries. Do not "fix" a test by making it depend on the host's real
Steam installation.

## Missing coverage

- Privileged loopback NTFS integration in CI.
- Crash injection at every executor phase; rollback and resume paths exist, but not every
  power-loss window is simulated.
- Full GUI keyboard/accessibility interaction tests.
- Performance and free-space behavior during very large copies.
- Flatpak host-process detection and shutdown in a real sandbox.

## See also

- [Contributing](../CONTRIBUTING.md)
- [Architecture](ARCHITECTURE.md)
- [Safety model](SAFETY.md)
- [Installation](INSTALL.md)
