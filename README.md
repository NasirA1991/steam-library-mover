<p align="center">
  <img src="resources/icons/steam-library-mover.svg" width="88" alt="">
</p>

<h1 align="center">Steam Library Mover</h1>

<p align="center">
  <strong>Move Steam games between drives on Linux without downloading them again.</strong><br>
  Pick several games at once, check how much space they need and verify each copy before removing the originals.
</p>

<p align="center">
  <a href="https://github.com/NasirA1991/steam-library-mover/releases/latest"><img src="https://img.shields.io/github/v/release/NasirA1991/steam-library-mover?label=release" alt="Latest release"></a>
  <a href="https://aur.archlinux.org/packages/steam-library-mover"><img src="https://img.shields.io/aur/version/steam-library-mover?label=AUR" alt="Arch User Repository"></a>
  <a href="https://github.com/NasirA1991/steam-library-mover/actions/workflows/ci.yml"><img src="https://github.com/NasirA1991/steam-library-mover/actions/workflows/ci.yml/badge.svg" alt="Build and tests"></a>
  <a href="LICENSE"><img src="https://img.shields.io/github/license/NasirA1991/steam-library-mover" alt="GPL-3.0-or-later"></a>
</p>

<p align="center">
  <a href="#installation"><strong>Install</strong></a> &nbsp; · &nbsp;
  <a href="docs/GUIDE.md#how-to-move-a-game">Move a game</a> &nbsp; · &nbsp;
  <a href="docs/GUIDE.md#troubleshooting">Get help</a> &nbsp; · &nbsp;
  <a href="docs/GUIDE.md#documentation">All guides</a> &nbsp; · &nbsp;
  <a href="CHANGELOG.md">What’s new</a>
</p>

<p align="center">
  <img src="docs/screenshots/game-grid.png" width="780" alt="Three games selected for a 33.1 GiB transfer from Games SSD to Storage HDD">
  <br><sub>Native and Flatpak Steam · Linux x86_64 · <a href="docs/GUIDE.md#choosing-games">See list view in light and dark themes</a></sub>
</p>

## Installation

```bash
curl -fsSL https://raw.githubusercontent.com/NasirA1991/steam-library-mover/main/get.sh | bash
```

The installer uses the AUR on Arch-based systems and the AppImage elsewhere.
[Inspect the script](get.sh) · [Download the AppImage](https://github.com/NasirA1991/steam-library-mover/releases/latest/download/Steam_Library_Mover-x86_64.AppImage) · [More install options](docs/INSTALL.md)

## How to move a game

> **Alpha software.** Back up your saves first. By default, a successful move removes the original files.

1. Add the destination in **Steam → Settings → Storage**, then close Steam and all games.
2. Open Steam Library Mover, check the games you want and choose a destination.
3. Select **Review transfer**, check the space and warnings, then select **Start transfer**.

[NTFS and Proton](docs/NTFS.md) · [Safety and recovery](docs/SAFETY.md) · [Command line](docs/CLI.md) · [Privacy](docs/GUIDE.md#privacy)

<sub>Steam is a trademark of Valve Corporation. This project is independent of Valve.</sub>
