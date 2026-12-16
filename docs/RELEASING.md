# Release & Distribution Architecture

Phobos ships releases as **prebuilt native binaries** (Model A) using `ps2-port-engine`'s packager ([`engine/tools/package.py`](../engine/tools/package.py)) and built-in updater ([`engine/host/src/updater.cpp`](../engine/host/src/updater.cpp)).

## How releases work

- **Git repository stays strictly clean-room.** No lifted C++ (`games/ac2/src/`), extracted ELF (`games/ac2/extracted/`), VU manifests (`build/vu_programs.txt`), or disc assets are ever committed.
- **Release archives contain the compiled native port only.** Players download a single zip (Windows), `.tar.gz` (Linux), or `.AppImage` (Linux) with no Python, CMake, Ninja, or C++ compiler prerequisites.
- **Zero game assets are distributed.** On first launch, the executable prompts for the player's own `Armored Core 2 (USA)` disc image (`.iso`, `.chd` or `.cue`/`.bin`), checks `SYSTEM.CNF` (`BOOT2 = SLUS_200.14`) **and** verifies the SHA-256 checksum of `SLUS_200.14` (`executable_sha256` in [`games/ac2/game.json`](../games/ac2/game.json)), remembers the path in `pc_settings.ini`, and reads all game assets directly from the disc image at runtime.
- **Why prebuilt binaries instead of shipping the lifter to players:**
  - `derive.py` is purely a decompilation/research tool; `port.py` never compiles `src/generated/`.
  - Prebuilt releases include **clang-cl + ThinLTO** (`"lto": true`), **AVX2 + SSE4.1 dual binaries** (automatic CPU dispatch via `cpu_check.cpp`), static hot-path branch/cold-path layout, and **ahead-of-time compiled VU1 microprograms** (`vurecomp.py`) recorded across playthroughs—none of which a fresh local build from a user's ISO produces automatically.
  - Every player runs the exact same binary, keeping crash logs and bug reports reproducible and enabling automatic update checks against GitHub Releases.

## Release archive layout

Configured by [`games/ac2/game.json`](../games/ac2/game.json) (`release.name = "AC2-PC"`, `release.github = "Zexyen/Phobos"`):

- **Windows**: `AC2-PC-<version>-windows-x64.zip`
  - `AC2-PC-<version>/ac2.exe` (AVX2, statically linked CRT, Phobos icon from `games/ac2/port/icon.ico`)
  - `AC2-PC-<version>/ac2-sse4.exe` (SSE4.1 fallback launched automatically on CPUs without AVX2)
  - `AC2-PC-<version>/recomplauncher.json` (RecompLauncher manifest from repo root)
  - `AC2-PC-<version>/README.txt` (from [`games/ac2/port/release/README.txt`](../games/ac2/port/release/README.txt))
  - `AC2-PC-<version>/THIRD-PARTY-NOTICES.txt`
- **Linux (tarball)**: `AC2-PC-<version>-linux-x64.tar.gz`
  - `AC2-PC-<version>/ac2` (AVX2, statically linked `libstdc++`/`libgcc_s`)
  - `AC2-PC-<version>/ac2-sse4` (SSE4.1 fallback)
  - `AC2-PC-<version>/recomplauncher.json` (RecompLauncher manifest from repo root)
  - `AC2-PC-<version>/README.txt`
  - `AC2-PC-<version>/THIRD-PARTY-NOTICES.txt`
- **Linux (AppImage)**: `AC2-PC-<version>-linux-x64.AppImage`
  - Single-file executable AppImage bundling `usr/bin/ac2` (AVX2) + `usr/bin/ac2-sse4` (automatic SSE4.1 fallback via `cpu_check.cpp`), Phobos icon (`assets/icon.png`), desktop entry (`ac2.desktop`), `/recomplauncher.json` at the AppDir root, `README.txt`, and `THIRD-PARTY-NOTICES.txt`.
  - Player files (`pc_settings.ini`, `memcard/`, logs) are stored in `RECOMPLAUNCHER_DATA` (or `--data <dir>`) when set, and otherwise in `$XDG_DATA_HOME/ac2` (`~/.local/share/ac2`), even under `--appimage-extract-and-run`, and first-launch disc discovery also checks beside the `.AppImage` file.

The archive names match what `updater.cpp` looks for on `https://github.com/Zexyen/Phobos/releases`.

## Cutting a release

Releases must be built either on a maintainer machine or on a **private self-hosted Linux runner** that has `Armored Core 2 (USA).iso` / `SLUS_200.14` locally (never on public GitHub-hosted runners).

## CI & automated release builders

- **Clean-room PR CI** ([`.github/workflows/ci.yml`](../.github/workflows/ci.yml)): runs on ephemeral Proxmox LXC runners (`[self-hosted, linux, x64, proxmox]`) with zero game material. Builds `ee_core` and `derive_core`, runs the full engine and Affogato Python test suites, validates `game.json` / `settings.json` / `gen_settings_assets.py`, and builds & runs `ps2host_tests` and `ps2gpu_tests` (on Mesa lavapipe).
- **Self-hosted release builder** ([`.github/workflows/release-build.yml`](../.github/workflows/release-build.yml)): runs on `[self-hosted, linux, x64, proxmox]` via `workflow_dispatch` or `v*` tag push.
  - Toggleable artifacts: **Linux `.tar.gz`**, **Linux `.AppImage`**, and **Windows `.zip`** (via `win_cross.py`), plus `SHA256SUMS.txt` and optional draft GitHub Release publishing.
  - **Runner setup**: on the Proxmox runner host (`gh-runner-pool`), `SLUS_200.14` and `vu_programs.txt` live under `/var/lib/gh-runner-pool/repo-files/Zexyen/Phobos/opt/ac2/` and are pushed into `/opt/ac2/` only for `Zexyen/Phobos` jobs (or override with repository variables `AC2_ELF_PATH` / `AC2_DISC_PATH` / `AC2_VU_MANIFEST_PATH`). Docker is used by default for Ubuntu 22.04 (glibc 2.35) Linux builds; pass `linux_build_mode=native` to build with the runner's host toolchain instead.
  - `games/ac2/extracted/` and `games/ac2/src/` are scrubbed in an `always()` cleanup step at the end of every run.

### 1. Prepare metadata

1. Bump `"version"` in [`games/ac2/game.json`](../games/ac2/game.json) (e.g. `"0.1.0-alpha"`).
2. Update `Known issues` in [`games/ac2/port/release/README.txt`](../games/ac2/port/release/README.txt).
3. Ensure `games/ac2/build/port/icon.ico` does **not** exist—`package.py` refuses disc-derived icons and embeds the original Phobos icon at [`games/ac2/port/icon.ico`](../games/ac2/port/icon.ico).

### 2. Generate verified lifted sources and VU1 manifest

```sh
python engine/tools/isotool.py extract "Armored Core 2 (USA).iso" SLUS_200.14 -o games/ac2/extracted/
python engine/tools/analyze.py    --game games/ac2
python engine/tools/signatures.py --game games/ac2 name
python engine/tools/lift.py       --game games/ac2 --structure --emit --csv
```

Record VU1 microprograms across scripted runs (and manual mission play) so `port.py` compiles them ahead of time via `vurecomp.py`:

```sh
python engine/tools/port.py --game games/ac2 build
# Run with --vu-interpret --vu-record games/ac2/build/vu_programs.txt across missions/menus
```

### 3. Build and package Windows (x64 AVX2 + SSE4.1)

**From Linux (recommended — Vulkan-only, uses `clang-cl` + `lld-link` + `llvm-rc` + `xwin`):**

```sh
python engine/tools/win_cross.py setup                        # one-time: downloads MSVC CRT & Windows SDK
python engine/tools/win_cross.py --game games/ac2 build
python engine/tools/win_cross.py --game games/ac2 build --sse4
python engine/tools/win_cross.py --game games/ac2 package
```

**Or natively on Windows (includes optional D3D11 fallback & PGO):**

```sh
python engine/tools/port.py --game games/ac2 build            # or `pgo` once port/runs/*.args exist
python engine/tools/port.py --game games/ac2 build --sse4
python engine/tools/package.py --game games/ac2
```

Output: `games/ac2/build/release/AC2-PC-<version>-windows-x64.zip`

### 4. Build and package Linux (x64 AVX2 + SSE4.1)

Using Docker ([`engine/tools/linux.py`](../engine/tools/linux.py)) for Ubuntu 22.04 / glibc 2.35 compatibility (or pass `--native` on an Ubuntu 22.04 host without Docker):

```sh
python engine/tools/linux.py --game games/ac2 build
python engine/tools/linux.py --game games/ac2 build --sse4
python engine/tools/package.py --game games/ac2 --platform linux --format tar.gz    # .tar.gz only (default)
python engine/tools/package.py --game games/ac2 --platform linux --format appimage  # .AppImage only
python engine/tools/package.py --game games/ac2 --platform linux --format all       # both .tar.gz and .AppImage
```

Outputs:
- `games/ac2/build/release/AC2-PC-<version>-linux-x64.tar.gz`
- `games/ac2/build/release/AC2-PC-<version>-linux-x64.AppImage`

`package.py` automatically downloads and SHA-256-verifies `appimagetool` (`1.9.1`) into `~/.local/bin/appimagetool` if it is not already on `PATH` or set via `PS2_APPIMAGETOOL` / `--appimagetool`, and runs it with `APPIMAGE_EXTRACT_AND_RUN=1` so FUSE is not required in CI or containers.

`package.py` automatically verifies that:
- C/C++ runtimes are statically linked (pure-Python PE32+ import parser on Windows binaries—works on both Linux and Windows—and ELF `DT_NEEDED` parser on Linux).
- No local developer/container paths are embedded in the binaries.
- No disc-derived icon (`build/port/icon.ico`) was bundled.
- All third-party notices are present.

### 5. Publish to GitHub Releases

1. Tag the commit `v<version>` (matching `game.json`'s `"version"`).
2. Create a GitHub Release on `Zexyen/Phobos` for tag `v<version>` and attach both archives (plus SHA-256 checksums for the release zips).

## Using Affogato with a release build

Launching `ac2(.exe)` directly opens the built-in Affogato launcher right inside the game's native window (disc setup with SHA-256 verification, HD/custom texture mods, and all settings) and transitions straight into the game in the same window on **SORTIE** (pass `--no-launcher` to skip straight to the game).

For developers who also want the browser-based build pipeline frontend:

```sh
python launcher/affogato.py --release --exe /path/to/ac2
```

Affogato also enters release mode automatically whenever `engine/tools/port.py` is absent.
