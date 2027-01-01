# Steam Library Mover v0.3.2 — Transfer safety (alpha)

### Safer moves and recovery

- Full verification now waits for destination writes before checking file contents. It rereads recently changed source files and files on Windows drives. Sparse copies stop on I/O errors.
- Recovery records which files belong to a move before publishing them. Rollback removes the destination manifest before deleting the game files.
- The mover checks mount changes and required filesystem features before committing a transfer. NTFS Doctor checks the resolved prefix location and preserves existing links if replacement fails.
- Review recalculates space as you select games, includes each game's safety margin and accounts for retained backups. Missing libraries no longer show free space from a parent drive.
- During a move or recovery, SLM declines session close requests reported by Qt without opening a prompt or cancelling the transfer.
- Prefix checks recognize Wine sessions using `WINEPREFIX`. Recovery lists show game IDs from both current and older journals.

A drive that SLM is actively reading or writing can still delay shutdown. If you see “Closing safely…”, let SLM finish before disconnecting the drive.

> Back up your saves and close Steam and all games before moving files. By default, SLM removes the originals after verifying the copy and updating Steam.

## Install on Linux

[Download the x86_64 AppImage](https://github.com/NasirA1991/steam-library-mover/releases/download/v0.3.2/Steam_Library_Mover-x86_64.AppImage) · [Arch package](https://github.com/NasirA1991/steam-library-mover/releases/download/v0.3.2/steam-library-mover-0.3.2-1-x86_64.pkg.tar.zst) · [AUR and source instructions](https://github.com/NasirA1991/steam-library-mover/blob/main/docs/INSTALL.md)

The app works with native and Flatpak Steam. The mover itself has no Flatpak release.
