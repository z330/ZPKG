<div align="center">
  <img src="assets/icon0.png" alt="ZPKG" width="150">
  <h1>ZPKG</h1>
  <p>Browse, download and install your own PS4 packages from your own PC.<br>Built by <b>ZeeO</b>.</p>
</div>

ZPKG has two parts:

- **The PS4 app**: a fast package browser and installer for jailbroken consoles.
- **The server** (`server/zpkg_server.py`): one Python file that shows a folder of `.pkg` files to the app.

It is a trimmed, faster version of [FPKGi+](https://github.com/jw-notes/FPKGiPLUS-PS4) by jw-notes. On the console it was made for, the game list is ready about 3 seconds after launch instead of 21.

No games or packages are included. Only use it with software you have the right to install.

## Set up

You need a jailbroken PS4 running GoldHEN, and a PC with Python 3.9 or later on the same network.

1. On the PC, start the server and leave it running:

       python3 server/zpkg_server.py serve -d /path/to/games

   It prints its address, such as `http://192.168.0.10:8099`. Open that in a browser to see your packages.
2. Download the PKG from [Releases](https://github.com/z330/ZPKG/releases/latest) (or build it, below), and install it with the PS4's Package Installer.
3. In ZPKG, enter the address in **Settings > Game server**.

Give the PC a fixed address in your router, so it does not change.

## The server

- Reads the title, version, category and icon from inside each package. File names do not matter.
- New files are found by themselves: press the **touch pad** in the app to refresh its list.
- To choose a category yourself, put the file in a folder with its name, such as `PS2/` or `Themes/`.
- Leaves out incomplete, split and still-copying files, and archives. The web page says why.
- `scan` prints what it finds. `export` writes the JSON lists and a CSV.
- The lists use the FPKGi format, so they also work in FPKGi+.
- To start it at boot, see `server/zpkg-server.service.example`.

**There is no password.** Anyone on your network can download from it, so do not forward its port to the internet. It is read-only and serves only the packages it lists.

## The app

- **Download and install** downloads a package, installs it, and deletes the PKG once the install is confirmed. Both steps can be turned off in Settings.
- On the games screen, the **touch pad** looks for new packages without losing your place, and **Square** searches by name.
- **Download in background** hands the package to the PS4, which downloads and installs it by itself, even with ZPKG closed. No PKG is kept. To make it the default, set **Settings > Download with** to the console. The PC server must stay on until it finishes.
- Other downloads run while ZPKG is open. They can be paused, and resumed after a restart.
- Settings are kept in `/data/ZPKG`, and downloads in `/data/pkg`. The log is `/data/ZPKG/zpkg.log`.
- It installs beside FPKGi+ and does not touch its settings.

Changes from FPKGi+:

- Faster: one shared background, redraws only what changed, and checks installed titles on a separate thread.
- Removed: trailers, screenshots, store lookups, its separate background downloader service, the PlayStation Network update blocker, Archive.org sign-in and the built-in homebrew list.

Without the update blocker, turn off **Application Update Files** in PS4 **Settings > System > Automatic Downloads**. An official update stops a fake package from starting.

## Building the app

On Linux you need `clang`, `lld`, `python3`, `openssl`, and the [OpenOrbis toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain). Its packaging tool needs OpenSSL 1.1.

    OO_PS4_TOOLCHAIN=/path/to/OpenOrbis/PS4Toolchain LLD=/usr/bin/lld tools/build.sh

The package is written to `dist/`. `make host` builds a desktop version for development.

To build in your own server's address, create `local.mk` (ignored by git):

    DEFAULT_SERVER = http://192.168.0.10:8099

## Credits and licence

GNU GPL v3, with the attribution terms in [NOTICE](NOTICE). See [LICENSE](LICENSE).

- ZPKG and its server: ZeeO.
- Based on FPKGi+ by jw-notes - https://github.com/jw-notes
- FPKGi+ is based on [Librarian](https://github.com/jw-notes/Librarian) and inspired by [PKGi](https://github.com/bucanero/pkgi-ps3) by bucanero.
- Credential helper from [Itemzflow](https://github.com/LightningMods/Itemzflow). Other libraries are listed in NOTICE.

Not affiliated with Sony Interactive Entertainment.
