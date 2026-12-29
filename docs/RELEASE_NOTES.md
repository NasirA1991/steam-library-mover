# Steam Library Mover v0.3.0 — alpha

Pick games by cover art, switch to a sortable list and see how much space you’ll have
while the games are being copied. Both views share your selection.

![Grid view showing three games moving from Games SSD to Storage HDD](https://raw.githubusercontent.com/NasirA1991/steam-library-mover/8897aad1933751e8f6e2e8ab3b4c2c496863be7f/docs/screenshots/game-grid.png)

*In this demo, three games need 33.1 GiB. The destination starts with 651 GiB free
and will have about 618 GiB free during the copy. Review includes extras like Proton prefixes.*

[See the list in light and dark themes](https://github.com/NasirA1991/steam-library-mover/blob/main/docs/GUIDE.md#choosing-games)

## Try it out

- **Find a game.** Press **Ctrl+F** to search. Press **Esc** in the search box to clear it.
- **Select across libraries.** Use **All visible** to toggle the current results. Hidden games
  stay checked and a counter tells you how many. **Clear** unchecks everything.
- **Review a move.** Double-click a grid tile or press **Enter** to add the game and review
  your selection. You can also drag a game to a library.

## Safer transfers and recovery

The mover checks for changes before removing originals. If a save changes after verification,
look for the newer copy in the source library. Recovery now checks space on each drive and
handles interrupted moves into libraries that don’t have a Proton folder yet.

> **Before moving games**, back up your saves and close Steam and all games. This alpha
> removes the originals by default after verifying the copy and updating Steam.

<details>
<summary>Verification, interrupted moves and known limits</summary>

- **Full** verification checks file contents by default. **Quick** checks paths and sizes only.
- Resume is available before the new Steam manifest is committed. Rollback requires the original
  manifest and successful checks. Incomplete copies from 0.2.1 may need manual recovery.
  If recovery stops, keep both copies and the operation log. [Recovery guide](https://github.com/NasirA1991/steam-library-mover/blob/v0.3.0/docs/SAFETY.md#backups-and-journal)
- The mover blocks redirected game folders such as a symlinked `steamapps/common`, and names
  or link targets it can’t copy faithfully. Extended attributes, ACLs and file capabilities
  aren’t preserved. [NTFS and Proton guidance](https://github.com/NasirA1991/steam-library-mover/blob/v0.3.0/docs/NTFS.md)

</details>

## Install on Linux

[Download the x86_64 AppImage](https://github.com/NasirA1991/steam-library-mover/releases/download/v0.3.0/Steam_Library_Mover-x86_64.AppImage) · [Arch package](https://github.com/NasirA1991/steam-library-mover/releases/download/v0.3.0/steam-library-mover-0.3.0-1-x86_64.pkg.tar.zst) · [AUR and source instructions](https://github.com/NasirA1991/steam-library-mover/blob/main/docs/INSTALL.md)

The app works with native and Flatpak Steam. The mover itself has no Flatpak release.
