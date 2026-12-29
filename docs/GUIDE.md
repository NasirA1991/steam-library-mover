# Steam Library Mover guide

[Install](INSTALL.md) · [Move a game](#how-to-move-a-game) · [Troubleshooting](#troubleshooting) · [All guides](#documentation)

## Before you start

Back up saves and anything you can’t replace. For your first move, try a small game.
Add the destination library in **Steam → Settings → Storage** first. The mover can scan
while Steam is running, but you need to exit Steam and all games before transferring files.

## Supported Steam installations

"Flatpak Steam" below refers to how Steam itself is installed. Steam Library Mover has no Flatpak
build. Run the AppImage, AUR package or source build natively.

| Installation | Support |
| --- | --- |
| Native Steam | Supported |
| Flatpak Steam | Supported when Steam Library Mover runs natively (AppImage, AUR or source build) |
| Snap Steam | Detected, but moves are not supported |
| Custom Steam installation root | Configurable under **Settings → Steam root override** |

If you have multiple Steam installations, choose the correct one in the Steam installation selector.

## How to move a game

1. **Close Steam and all Proton/Wine games.**
2. Select the games you want to move using the checkboxes. Press **Ctrl+F** to search by name,
   App ID or install folder. Press **Esc** in the search box to clear it.
   In **Grid**, click a tile or press **Space** to toggle it. In **List**, selecting a row checks
   it. Use its checkbox to uncheck it. **All visible** toggles the filtered games in either view.
3. Choose the destination in the transfer bar. **Filtered games stay checked.** Look for the
   hidden count above the list. **Clear** resets the whole selection. The bar estimates free space
   during the payload copy. Review includes extra components such as Proton prefixes.
4. Click **Review transfer** and check the destination space, source libraries and any warnings.
   In Grid, double-click a tile or press **Enter** to include that game and review the batch.
5. Click **Start transfer**.

The source data is not deleted until the destination has been copied, verified and the Steam
manifest has been updated. If something fails before that point, the source remains usable.

## Choosing games

Switch between **Grid** and **List** without losing your selection. The app remembers
your last view. In Grid, right-click a game for more actions or drag it to a library.
Choose **Light**, **Dark** or **System** in Settings.

| Light | Dark |
| --- | --- |
| ![List view in the light theme](screenshots/main-window.png) | ![List view in the dark theme](screenshots/main-window-dark.png) |

## Reviewing a transfer

Both copies need to fit until cleanup, even on the same drive. The transfer bar estimates
space for the game files. Check the review for anything extra, such as Proton prefixes.
Use **Why blocked?** to see which paths or settings need attention.

![Transfer review](screenshots/transfer-review.png)

Leave **Full** verification on to check the contents of copied files. **Quick** checks
paths and sizes only and can miss corruption that leaves the file size unchanged.

![Transfer progress](screenshots/transfer-progress.png)

## Interrupted transfers

Open **Tools → Recovery** and check the log before deleting anything. You can resume
before the mover commits the new Steam manifest. Rollback requires the original manifest
and a successful safety check. If either option is unavailable, keep both copies and the
operation log. Check any files left at the source for newer saves.

See [Safety and recovery](SAFETY.md#backups-and-journal) for the recovery steps.

## Library tools

Open **Tools → Library Health** to find stale locks, duplicate games and broken Proton
links. Quarantine renames files so you can restore them. For a Windows drive, see
[NTFS Doctor and shared Proton prefixes](NTFS.md).

## Limitations

- This is alpha software. Keep backups, and test the first move with a small game.
- Resume is supported only for operations interrupted **before** the Steam manifest commit. There is
  no one-click undo after a completed move.
- Steam Library Mover does not create or register Steam libraries, adopt unregistered games, or
  modify cloud saves.
- xattrs, ACLs and file capabilities are not preserved. Sparse holes are copied by data extent when
  supported. Other filesystems fall back to a normal copy. Symlinks, modes and mtimes are
  preserved where the destination supports them.
- A Flatpak build is not currently offered. Snap Steam is detected but not supported for moves.

## Troubleshooting

| Problem | What to do |
| --- | --- |
| Steam's own mover fails with “content file locked” | Steam Library Mover handles shared Proton prefixes without moving a prefix onto itself. |
| A library is read-only | Check `findmnt -T <library path>` and remount it read-write with the correct permissions. |
| Move blocked by an NTFS case collision | Use a case-sensitive Linux filesystem, or resolve the conflicting game file with a backup. The app does not modify game files automatically. |
| Game is not listed | Click **Rescan**, check the selected Steam installation, or set a custom Steam root in Settings. |
| Move interrupted or verification failed | Open **Recovery** and check whether you can resume, or run `steam-library-mover-cli recover --list`. See [Recovery](CLI.md#recover). |
| Filename or link target cannot be represented | Back up the affected game, check for invalid UTF-8 names or link targets, and repair them before retrying. See [Safety](SAFETY.md). |
| Need the operation log | Open **Recovery → View log**, or read `~/.local/state/steam-library-mover/operations/<operation-id>/log.txt`. |
| The AUR build still looks old | Check `command -v steam-library-mover`. An old copy in `/usr/local/bin` can shadow `/usr/bin/steam-library-mover`. |
| AppImage will not start | Make it executable and try `APPIMAGE_EXTRACT_AND_RUN=1 ./Steam_Library_Mover-x86_64.AppImage`. |

If a move is blocked and you are unsure why, the **Why blocked?** button in the review dialog
includes the exact paths and guidance. If the problem is not explained there,
[open an issue](https://github.com/NasirA1991/steam-library-mover/issues).

## Documentation

| Document | Use it for |
| --- | --- |
| [Installation](INSTALL.md) | AUR, AppImage, source install script, dependencies and uninstall |
| [CLI reference](CLI.md) | Commands, options, exit codes, JSON and recovery |
| [Safety model](SAFETY.md) | Transaction order, journals, rollback and deletion rules |
| [NTFS libraries](NTFS.md) | Proton prefixes, mount options and NTFS Doctor |
| [Architecture](ARCHITECTURE.md) | Code layout, data flow and recovery design |
| [Testing](TESTING.md) | Automated tests and manual acceptance checks |
| [Packaging](PACKAGING.md) | Release builds, AUR, AppImage, Flatpak and supply chain |
| [Roadmap](ROADMAP.md) | Current priorities and deliberate non-goals |
| [Release notes](RELEASE_NOTES.md) | Changes in the current release |
| [Contributing](../CONTRIBUTING.md) | Development setup, tests and pull-request expectations |
| [Security policy](../SECURITY.md) | Private reporting of destructive or security-sensitive bugs |

## Privacy

Steam Library Mover does not include telemetry or require an account. By default it fetches game
cover art from Valve's public Steam CDN. That request includes the game's appid and your IP address.
Disable artwork in **Settings** or set `SLM_DISABLE_ARTWORK=1` to keep the app fully local.

## Contributing and support

Bug reports and feature requests are welcome on the
[issue tracker](https://github.com/NasirA1991/steam-library-mover/issues). Read
[CONTRIBUTING.md](../CONTRIBUTING.md) before sending a pull request. Report security-sensitive issues
privately as described in [SECURITY.md](../SECURITY.md).
