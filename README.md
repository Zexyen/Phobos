<p align="center"><picture><source media="(prefers-color-scheme: dark)" srcset="docs/brand/logo/phobos-logo-dark.svg"><img src="docs/brand/logo/phobos-logo-light.svg" width="480" alt="Phobos"></picture></p>

# Phobos

<p>
  <a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>
  <a href="https://github.com/Zexyen/NEST"><img alt="Launch with NEST" src="https://img.shields.io/badge/NEST-Armored_Core_Launcher-18181b?style=for-the-badge" height="48"></a>
</p>

A native PC port of *Armored Core 2* (PS2, NTSC-U, SLUS-200.14), built by
static recompilation. The game's MIPS code is lifted to C++, checked against
the original machine code, and compiled into a native executable that runs on
[ps2-port-engine](https://github.com/danielgomesvieira2000/ps2-port-engine)'s
host. It runs directly on your machine, not in an emulator.

> **No game material here.** This repository holds no game code, assets, disc
> images or BIOS files. You need your own disc image of the game, and everything
> taken from it stays on your machine.

## Status

Playable early preview (`v0.1`). Prebuilt releases for Windows x64 and Linux x64
(`.AppImage` and `.tar.gz`) are available on
[GitHub Releases](https://github.com/Zexyen/Phobos/releases). Expect bugs and
rough edges, especially in later missions and garage edge cases.

- **Native runtime:** statically recompiled x86-64 executable with automatic
  AVX2 / SSE4.1 CPU dispatch, native VU0/VU1 microcode execution (ahead-of-time
  compilation via `engine/tools/vudiscover.py` and recorded manifests, with an
  on-the-fly x86-64 SSE4.1 JIT for unrecorded or dynamically loaded microcode;
  `PS2HOST_VU_JIT=0` or `--vu-interpret` falls back to the interpreter), native
  MPEG-2 FMV playback, and optimized GS/VIF/DMA paths.
- **Native audio:** host reimplementation of the game's four IOP sound modules
  (FSIOPSND, MODMIDI, MODHSYN, SDRDRV) backed by a native 48 kHz audio mixer
  (`games/ac2/port/sound/mixer.cpp`) instead of the emulated SPU2
  (`AC2_SOUND_SPU2=1` routes through the emulated SPU2 as an A/B reference, and
  `AC2_SOUND_VM=1` runs the originals in the IOP interpreter).
- **PC enhancements:** resolution scaling up to 6x (4K) or native display
  resolution, arbitrary aspect ratios (`4:3` through `32:9` or custom) with
  customizable HUD (`F10`), high frame rate (60/120/144/Display/Unlocked with
  60 Hz simulation), HDR (HDR10 PQ / scRGB), built-in HD texture pack and
  custom texture pack support, DualShock 2 / modern controller / keyboard / raw
  mouse camera with dynamic button prompts, built-in Affogato launcher with
  in-app updates, and an in-game settings overlay (`F9` or `L3 + R3`).

What the binary has revealed so far is in
[games/ac2/docs/FINDINGS.md](games/ac2/docs/FINDINGS.md).

## Playing

Download the latest build from
[GitHub Releases](https://github.com/Zexyen/Phobos/releases):

- **Windows x64:** extract `AC2-PC-*-windows-x64.zip` to a writable folder and
  run `ac2.exe`.
- **Linux x64 (AppImage):** `chmod +x AC2-PC-*-linux-x64.AppImage` and run it.
- **Linux x64 (Tarball):** extract `AC2-PC-*-linux-x64.tar.gz` and run `./ac2`.

You can also download, update, and launch Phobos alongside the other
*Armored Core* static recompilation projects with
[NEST](https://github.com/Zexyen/NEST).

You need Windows 10/11 x64 or Linux x86-64, a Vulkan 1.1+ GPU, a 64-bit CPU
with SSE4.1 (AVX2 recommended; `ac2-sse4` is bundled and selected
automatically on older CPUs), and your own disc image of *Armored Core 2*
(USA, `SLUS-200.14`) in `.iso`, `.chd`, or `.cue`/`.bin` format. On first
launch, point the built-in Affogato launcher at your disc image (or place it
beside the executable or AppImage).

### Bringing over your PS2 saves

Phobos keeps its memory card as a plain folder, `memcard/`, with one folder per
save. A card image (`.mcd`, `.mc2`, `.ps2`) or a `.psu` has to be unpacked into
it. If you only rename a `.psu` to match a save, the game lists it as
"Broken file".

`memcard/` is beside the executable, or in `~/.local/share/ac2` with the
AppImage. In NEST, use **OPEN SAVES FOLDER**. The save has to come from the USA
version, so its name starts with `BASLUS-20014`.

1. Back up `memcard/` if you already have saves in it, as a save with the same
   name gets replaced.
2. Install [mymc++](https://github.com/Adubbz/mymcplusplus) (needs Python):

   ```sh
   python -m pip install mymcplusplus
   ```

   The commands below start with `python -m` so they work from any folder. On
   Windows, use `py` in place of `python` if it isn't found.

3. If you only have a `.psu`, put it on a new card image first. Skip this if you
   have the whole card.

   ```sh
   python -m mymcplusplus card.ps2 format
   python -m mymcplusplus card.ps2 import save.psu
   ```

4. List the saves on the card (use your own file's name for `card.ps2`):

   ```sh
   python -m mymcplusplus card.ps2 dir
   ```

5. Make a folder in `memcard/` with exactly the save's name, open a terminal in
   it and extract the save there. For `BASLUS-20014S00`:

   ```sh
   python -m mymcplusplus "/path/to/card.ps2" extract "BASLUS-20014S00/*"
   ```

You should end up with `memcard/BASLUS-20014S00/BASLUS-20014S00`, with
`icon.sys` and an `.ICO` file next to it. Repeat step 5 for each save, then pick
**LOAD GAME**.

## Layout

```
engine/            ps2-port-engine, a git submodule
games/ac2/
  game.json        the executable, disc image path and memory layout
  config/          function names and per-function settings
  port/            the port's build, AC2-specific overrides, release files
  docs/            findings
```

The game's lifted C++ (`games/ac2/src/`), the extracted executable and all
build output are generated from your disc and are never committed.
`.gitignore` keeps them out.

## Requirements

- Linux x86-64 or Windows 10/11 x64
- Python 3.10+
- clang (Linux) or Visual Studio 2022 with C++ (Windows), plus CMake and Ninja
- A GPU with Vulkan 1.1 or later, and a 64-bit CPU with SSE4.1 (AVX2
  recommended; pass `--sse4` to `port.py` for an SSE4.1 build)
- Your own disc image of Armored Core 2 (USA), SLUS-200.14, as an `.iso`,
  `.chd`, or `.cue`/`.bin`. The port reads CHD directly; the Python tools build
  libchdr with CMake the first time they open one (or set `PS2_LIBCHDR` to a
  libchdr you already have).

## Building

Clone with the engine:

```sh
git clone --recursive https://github.com/Zexyen/Phobos.git
cd Phobos
```

Put your disc image at the repository root as `Armored Core 2 (USA).iso`
(the path is set in `games/ac2/game.json`; point it at your `.chd` instead if
that's what you have, and use that name in the commands below), then run the
pipeline:

```sh
python engine/tools/isotool.py extract "Armored Core 2 (USA).iso" SLUS_200.14 -o games/ac2/extracted/
python engine/tools/analyze.py    --game games/ac2
python engine/tools/signatures.py --game games/ac2 name
python engine/tools/lift.py       --game games/ac2 --no-verify --emit   # fast build; use --structure --emit --csv for full verification
python engine/tools/port.py       --game games/ac2                      # build and run
```

(`engine/tools/derive.py --game games/ac2 --emit --csv` is optional and only needed for human-readable decompilation in `games/ac2/src/generated/`; `port.py` compiles `games/ac2/src/lifted/` directly.)

For packaging and shipping prebuilt releases to end users, see [docs/RELEASING.md](docs/RELEASING.md).

`port.py run -- <options>` passes options to the port itself. Two useful ones
are `--memcard <dir>` for a memory card folder and `--virtual-time` for runs
that come out the same on every machine.

### Affogato Launcher

Launching `ac2` directly opens the built-in Affogato launcher right inside the
game's own window (disc setup with `SLUS_200.14` SHA-256 verification, built-in
HD texture pack & custom pack management, and every setting in `pc_settings.ini`),
then starts the game in that same window on **SORTIE** (`--no-launcher` skips
straight to the game).

For building the port from source in a GUI, `launcher/affogato.py` runs the
build pipeline (stop and resume at any step), edits settings and launches the game:

```sh
python launcher/affogato.py
```

It uses only Python's standard library and opens as a Chromium, Chrome, Brave
or Edge app window. If none is installed it opens in your default browser, and
`--no-window` just prints the address. The server listens on 127.0.0.1 only.
SYSTEM edits the same `pc_settings.ini` that the in-game F9 panel and the game
read, which sits beside the built executable. Every setting the engine and the
port actually use for AC2 is in [`launcher/settings.json`](launcher/settings.json).

> **Engine submodule.** `engine/` tracks the
> [Zexyen/ps2-port-engine](https://github.com/Zexyen/ps2-port-engine) fork,
> which includes the AC2 host, renderer, audio, FMV, and Linux build changes on
> top of upstream `ps2-port-engine`.

## Brand

The project is named **Phobos**, mission 02 of the
[**Nest Program**](https://github.com/Zexyen/NEST), which aims to cover the
Armored Core series ([codenames](docs/brand/CODENAMES.md)).

- Logo: [`docs/brand/logo/`](docs/brand/logo/) (SVG and PNG, for dark and light
  backgrounds and in one color). The first O is Mars crossed by the overboost
  streak, and that letter on its own is the mark.
- App icon: [`docs/brand/icon/`](docs/brand/icon/) (SVG, PNG from 16 to
  1024 px, and `.ico`). `assets/icon.png`, `assets/icon.ico` and
  `games/ac2/port/icon.ico` are copies for the launcher, shortcuts and
  executable.
- The original mission patch is kept in [`docs/brand/patch/`](docs/brand/patch/).
- The Affogato Launcher's original design mockup, themed to the game's UI:
  [`docs/brand/launcher-mockup/index.html`](docs/brand/launcher-mockup/index.html).
  The working launcher is in [`launcher/`](launcher/).

| Main menu | Build |
|---|---|
| ![Main menu](docs/brand/launcher-mockup/screen-title.jpg) | ![Build](docs/brand/launcher-mockup/screen-build.jpg) |
| ![Disc setup](docs/brand/launcher-mockup/screen-setup.jpg) | ![Settings](docs/brand/launcher-mockup/screen-settings.jpg) |

The launcher's and the mockup's fonts (Orbitron, Rajdhani) are under the SIL Open Font License,
see [`docs/brand/fonts/`](docs/brand/fonts/).

## Credits

- [ps2-port-engine](https://github.com/danielgomesvieira2000/ps2-port-engine)
  by Daniel Gomes Vieira (MIT), the toolchain and runtime this port is built on.

## Legal

This is an unofficial fan project, not affiliated with or endorsed by
FromSoftware or Sony Interactive Entertainment. *Armored Core* is a trademark
of FromSoftware, Inc. and all other trademarks belong to their owners.

This repository contains original code and documentation only. It
redistributes no game code or assets and needs the player's own copy of the
game.

The original code and documentation in this repository are licensed under the
MIT License, see [LICENSE](LICENSE) (this does not cover *Armored Core 2*, its
code, or its assets). The `engine` submodule has its own MIT license.
