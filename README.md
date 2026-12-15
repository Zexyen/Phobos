<p align="center"><img src="docs/brand/patch/nest-program-phobos-patch-512.png" width="280" alt="Phobos, Nest Program mission patch"></p>

# AC2Recomp (Phobos)

A native PC port of *Armored Core 2* (PS2, NTSC-U, SLUS-200.14), built by
static recompilation. The game's MIPS code is lifted to C++, checked against
the original machine code, and compiled into a native executable that runs on
[ps2-port-engine](https://github.com/danielgomesvieira2000/ps2-port-engine)'s
host. It runs directly on your machine, not in an emulator.

> **No game material here.** This repository holds no game code, assets, disc
> images or BIOS files. You need your own disc image of the game, and everything
> taken from it stays on your machine.

## Status

Early bring-up, not playable yet.

- The intro movie and its audio play, and the game reaches the title screen,
  the main menu and the first mission.
- VU0 and VU1 microcode execute natively on x86-64: static ELF discovery
  (`engine/tools/vudiscover.py`) and recorded manifests (`--vu-record`) compile
  microprograms ahead of time (`vurecomp.py`), and any unrecorded, dynamically
  loaded, or runtime-modified microcode (including fresh local builds without
  `vu_programs.txt`) is compiled on the fly by the native x86-64 SSE4.1 JIT
  (`PS2HOST_VU_JIT=0` or `--vu-interpret` falls back to the interpreter).
- Sound is native: host code in place of the game's four IOP sound modules
  (FSIOPSND, MODMIDI, MODHSYN, SDRDRV) backed by a native host 48 kHz audio
  mixer (`games/ac2/port/sound/mixer.cpp`) instead of the emulated SPU2.
  `AC2_SOUND_SPU2=1` routes the native driver through the emulated SPU2 as an
  A/B reference, and `AC2_SOUND_VM=1` runs the originals in the IOP interpreter.

What the binary has revealed so far is in
[games/ac2/docs/FINDINGS.md](games/ac2/docs/FINDINGS.md).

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
- A GPU with Vulkan 1.1 or later, and a CPU with AVX2
- Your own disc image of Armored Core 2 (USA), SLUS-200.14, as an `.iso` or
  a `.chd`. The port reads a CHD directly; the Python tools build libchdr with
  CMake the first time they open one (or set `PS2_LIBCHDR` to a libchdr you
  already have).

## Building

Clone with the engine:

```sh
git clone --recursive https://github.com/Zexyen/ac2recomp.git
cd ac2recomp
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

> **Engine changes.** Getting AC2 to boot took fixes in the engine (DMA,
> CD-ROM, file I/O, pad, GS field timing, IOP timers and a Linux build path in
> `port.py`) that aren't upstream yet. Until they are, the `engine` submodule
> as pinned won't build this port on its own.

## Brand

The project's codename is **Phobos**, mission 02 of the **Nest Program**, which
aims to cover the Armored Core series ([codenames](docs/brand/CODENAMES.md)).

- Mission patch: [`docs/brand/patch/`](docs/brand/patch/) (SVG, plus PNG at
  1024, 512, 256 and 64 px), used as the project's emblem.
- App icon: [`docs/brand/icon/`](docs/brand/icon/) (SVG, PNG from 16 to
  1024 px, `.ico`, and the frame-only mark). `assets/icon.png` and
  `assets/icon.ico` are copies for the launcher and shortcuts.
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

The code and documentation here are licensed under the MIT License, see
[LICENSE](LICENSE). The `engine` submodule has its own MIT license.
