# Steam Library Mover v0.3.1 — Stability hotfix (alpha)

This update fixes a shutdown delay that could occur even when no game was moving. It also improves recovery of interrupted transfers.

- Closing SLM stops background scans and artwork downloads. If a move has started updating Steam’s database, SLM waits for that game to finish.
- SLM checks drive capacity only for paths it needs. An unrelated slow mount no longer holds up a library scan or shutdown.
- Recovery runs Resume and Rollback in the background so the dialog stays responsive during copying and verification.
- Selecting games quickly now runs one size calculation at a time. Results from an earlier library scan are discarded.
- Fixed a potential crash when using a game’s context menu while the library refreshes.

A drive that SLM is actively reading or writing can still delay shutdown. If you see “Closing safely…”, let SLM finish before disconnecting the drive.

> Back up your saves and close Steam and all games before moving files. By default, SLM removes the originals after verifying the copy and updating Steam.

## Install on Linux

[Download the x86_64 AppImage](https://github.com/NasirA1991/steam-library-mover/releases/download/v0.3.1/Steam_Library_Mover-x86_64.AppImage) · [Arch package](https://github.com/NasirA1991/steam-library-mover/releases/download/v0.3.1/steam-library-mover-0.3.1-1-x86_64.pkg.tar.zst) · [AUR and source instructions](https://github.com/NasirA1991/steam-library-mover/blob/main/docs/INSTALL.md)

The app works with native and Flatpak Steam. The mover itself has no Flatpak release.
