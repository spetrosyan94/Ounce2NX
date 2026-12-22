# Building

## Prerequisites

- Linux x86-64, or macOS 12 or newer ([macOS](#macos)).
- [devkitPro](https://devkitpro.org/) at `/opt/devkitpro` with devkitA64,
  libnx, deko3d, uam, switch-tools and switch-glm (the settings app's UI
  library uses glm).
- `make`, `git`, `patch`, `curl`, `sha256sum` or `shasum`, `python3` (with
  `venv`), a C and C++ compiler, `cmake` and `ninja`.
- For the shader tools: `bison` 3 or newer, `flex`, the .NET 10 SDK, and
  `meson` with Python's `mako` module. Where the system's meson cannot
  import mako, `make shader-tools` installs both into a venv of its own
  (`external/uam-venv`, `tools/shaders/uam/requirements.txt`).
- For the desktop app: a C++17 compiler and, on Linux, SDL2 with its
  development files (elsewhere the app is built with borealis's own SDL2).
- For `make game`: your own console's keyset.

## macOS

With Xcode's command line tools (`xcode-select --install`),
[Homebrew](https://brew.sh) and devkitPro's
[installer](https://devkitpro.org/wiki/devkitPro_pacman#macOS):

```bash
brew install cmake ninja bison dotnet@10
sudo dkp-pacman -S switch-dev deko3d uam switch-glm
```

macOS's own bison is too old for uam: `make shader-tools` puts Homebrew's
first. `make gui` builds the app bundle `build/gui/Ounce2NX.app`. A build
from source makes its own tools, as below (the macOS app of a release
carries prebuilt ones).

For direct DBI transfers from source, install the USB dependencies in the
Python environment used by the engine with
`python3 -m pip install -r scripts/requirements-mac-usb.txt`.
The packaged app includes them. Use `--via mtp` for DBI on macOS or
`--via usb` for hekate USB mass storage. FTP and card readers also work.

## First setup

```bash
./scripts/bootstrap.sh
source scripts/env.sh
```

`bootstrap.sh` checks the toolchain, writes `.env` from `.env.example`,
builds hacBrewPack and fetches borealis into `external/`, and builds the
runtime and the settings app. Install the shader tools' prerequisites
first: the runtime's upscalers are compiled with Ounce2NX's uam, and
without it they stay off. Then edit `.env`:

| Variable | Meaning |
|---|---|
| `O2N_KEYS` | your keyset (default `~/.switch/prod.keys`) |
| `O2N_VIA` | how `sdftp.py` reaches the SD card: `ftp` (default), `usb` or a card folder |
| `O2N_FTP_HOST`, `O2N_FTP_PORT`, `O2N_FTP_USER`, `O2N_FTP_PASS` | the console's FTP server |
| `O2N_OUTPUT` | a folder for titles and shader packs, outside the checkout |

## Build targets

| Command | Result |
|---|---|
| `make` | `build/o2n-game.nso` (the runtime) and `build/Ounce2NX.nro` (the settings app). The runtime's log names it by its build ID, so titles need building again only when its code changed |
| `make shader-tools` | uam with Ounce2NX's patch, the shader translator and the extractor's Python, under `external/` |
| `make gui` | the desktop app, `build/gui/ounce2nx-gui` (macOS: `build/gui/Ounce2NX.app`) |
| `make game PROFILE=games/<folder>` | one game's title, `build/games/<Name>.nsp` |
| `make check-cave` | checks that a profile's cave code (`games/*/asm`) matches its patch files |
| `make check-public` | checks the tree for keys, game files and local paths |
| `make clean` | removes build output |

Downloads, all into `external/`: borealis and hacBrewPack at fixed commits
(outside Linux, borealis's SDL2 submodule too), Mbed TLS 2.16.12,
portable-file-dialogs and the IBM Plex fonts (checked against their
hashes), the uam source, the translator's NuGet packages, and the Python
packages in `tools/shaders/requirements.txt` (and, where needed,
`tools/shaders/uam/requirements.txt`). No game data, keys or firmware.

## Release builds

```bash
make
O2N_XLATE_SELF_CONTAINED=1 make shader-tools
python3 scripts/build-toolkit.py --out dist
scripts/build-appimage.sh
scripts/test-appimage.sh dist/Ounce2NX-x86_64.AppImage
```

`build-toolkit.py` packs the prebuilt tools, `build-appimage.sh` the
AppImage, and `test-appimage.sh` checks it with no tools on the PATH.
`build-appimage.sh` also needs `mksquashfs` and the development files SDL2
needs for X11, Wayland and OpenGL (its header lists them).

A release must be built on a system as old as Ubuntu 22.04: newer glibc
versions are refused. The release workflow does this on GitHub Actions
([gui.md](gui.md#prebuilt-tools)). For a local test on a newer system, add
`--allow-libs` to `build-toolkit.py` and `build-appimage.sh`.

On macOS the same `make`, `make shader-tools` and `build-toolkit.py` lines
make `dist/ounce2nx-toolkit-macos-arm64.zip` (`macos-x86_64` on an Intel
Mac), then `scripts/build-macapp.sh` makes the app,
`dist/Ounce2NX-macos-arm64.zip` (Apple silicon only so far), and
`scripts/test-macapp.sh dist/Ounce2NX-macos-arm64.zip` verifies the signature
after extraction with both `ditto` and `unzip`, then tests the bundled
tools with a minimal PATH. Its tools must run on macOS 12.0 (the oldest
.NET 10 runs on) and link only the system's libraries: `build-toolkit.py`
refuses anything else (`otool`). `build-hacbrewpack.sh` and
`build-shader-tools.sh` build for macOS 12.0, and the translator takes
Microsoft's .NET runtime from NuGet, not the one Homebrew's .NET carries
(it links Homebrew's libraries). A hacBrewPack or uam built before these
settings must be built again: delete `external/bin/hacbrewpack.commit`, or
`external/uam-src/build` and run `build-shader-tools.sh --uam-only --force`.

Release builds need a git checkout (a clone, not a downloaded archive):
the toolkit, the AppImage and the macOS app are made for the commit checked
out. Without a GitHub `origin` remote, set `O2N_APPIMAGE_REPO=<owner>/<repo>`
first: the AppImage and the macOS app record it as the repository their
source comes from.

### Local macOS test before committing

Stage the changes you want in the app. Once the native tools, runtime
and settings app above are built, run:

```bash
python3 scripts/build-toolkit.py --commit "$(git write-tree)"
scripts/build-macapp.sh --staged
scripts/test-macapp.sh dist/Ounce2NX-macos-arm64.zip
```

This identifies the local bundle by its Git tree, so the bundled Python
scripts match the staged sources. It creates no commit or release.
For a release, use the normal build from a clean checkout.

The Apple silicon port builds on [robbcocco's work](https://github.com/robbcocco/Ounce2NX/tree/macos-release).

## Troubleshooting

| Problem | Fix |
|---|---|
| `Please set DEVKITPRO` | `source scripts/env.sh` |
| deko3d or uam not found | install the devkitPro packages `deko3d` and `uam` |
| `glm/vec2.hpp: No such file or directory` | install the devkitPro package `switch-glm` (a glm installed for the host does not reach the Switch compiler) |
| `make game` says keys are missing | set `O2N_KEYS` to your keyset |
| `hacbrewpack not found` | run `scripts/build-hacbrewpack.sh` |
| The install stays at "checking" | the console lacks signature patches |
| "No game files for this title" | copy the game (`sdftp.py push-game`) |

### macOS regression checks

Run `python3 -m unittest discover -s tests` for the card, DBI protocol and
job progress tests. No console is required. To include window navigation
and DBI selection on a logged-in Mac, run:

```bash
O2N_TEST_UI=1 scripts/test-macapp.sh dist/Ounce2NX-macos-arm64.zip
```

The test launches the packaged window with a temporary home and checkout,
checks the five rendered pages and the saved USB choice, then exits.
It does not transfer files to a console.
