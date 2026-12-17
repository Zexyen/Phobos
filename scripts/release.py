#!/usr/bin/env python3
"""Local release builder for Phobos (Armored Core 2 PC port).

Builds, verifies, packages, and optionally publishes Linux (.tar.gz + .AppImage)
and Windows (.zip via win_cross.py) releases directly on a maintainer's Linux
dev machine while keeping all disc-derived files outside Git.

Usage:
    python3 scripts/release.py doctor                    # check local prerequisites & assets
    python3 scripts/release.py stage --from <iso|elf>    # one-time: stage SLUS_200.14 locally
    python3 scripts/release.py build                     # full verified build (Linux + Windows)
    python3 scripts/release.py build --publish           # build + upload draft GitHub Release
    python3 scripts/release.py build --linux-only --no-verify  # fast local test package

Persistent assets (SLUS_200.14, vu_programs.txt, verdicts.json) default to
$AC2_RELEASE_DIR or ~/.local/share/ac2-release so incremental caches survive
across releases and git worktrees without ever entering the repository.
"""

from __future__ import annotations

import argparse
import glob
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
GAME_DIR = REPO_ROOT / "games" / "ac2"
GAME_JSON = GAME_DIR / "game.json"
ENGINE_TOOLS = REPO_ROOT / "engine" / "tools"
BUILD_DIR = GAME_DIR / "build"
RELEASE_DIR = BUILD_DIR / "release"
EXTRACTED_DIR = GAME_DIR / "extracted"
SRC_DIR = GAME_DIR / "src"

APPIMAGE_REQUIRED_EXECS = (
    "AppRun",
    "usr/bin/ac2",
    "usr/bin/ac2-sse4",
)
APPIMAGE_REQUIRED_FILES = (
    "ac2.desktop",
    "ac2.png",
    "recomplauncher.json",
    "usr/share/doc/ac2/README.txt",
    "usr/share/doc/ac2/THIRD-PARTY-NOTICES.txt",
)


def fail(msg: str) -> None:
    raise SystemExit(f"release: {msg}")


def format_duration(seconds: float) -> str:
    total = int(round(seconds))
    mins, secs = divmod(total, 60)
    hours, mins = divmod(mins, 60)
    if hours:
        return f"{hours}h {mins:02d}m {secs:02d}s"
    if mins:
        return f"{mins}m {secs:02d}s"
    return f"{secs}s"


def default_assets_dir() -> Path:
    env = os.environ.get("AC2_RELEASE_DIR", "").strip()
    if env:
        return Path(os.path.expanduser(env)).resolve()
    xdg = os.environ.get("XDG_DATA_HOME", "").strip()
    base = Path(os.path.expanduser(xdg)) if xdg else Path.home() / ".local" / "share"
    return base / "ac2-release"


def load_game_meta(game_json: Path = GAME_JSON) -> dict:
    with open(game_json, encoding="utf-8") as handle:
        return json.load(handle)


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        while True:
            chunk = handle.read(1024 * 1024)
            if not chunk:
                break
            digest.update(chunk)
    return digest.hexdigest()


def atomic_copy(src: Path, dst: Path) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.with_name(f"{dst.name}.tmp.{os.getpid()}")
    shutil.copy2(src, tmp)
    os.replace(tmp, dst)


def find_first_file(candidates: list[str | Path | None]) -> Path | None:
    for item in candidates:
        if not item:
            continue
        p = Path(os.path.expanduser(str(item)))
        if p.is_file():
            return p.resolve()
    return None


def find_elf_source(assets_dir: Path, explicit_elf: str | None = None) -> Path | None:
    return find_first_file([
        explicit_elf,
        os.environ.get("AC2_ELF_PATH"),
        assets_dir / "SLUS_200.14",
        Path.home() / ".local" / "share" / "ac2-ci" / "SLUS_200.14",
        Path("/opt/ac2/SLUS_200.14"),
        EXTRACTED_DIR / "SLUS_200.14",
    ])


def find_disc_source(assets_dir: Path, explicit_disc: str | None = None) -> Path | None:
    names = ("Armored Core 2 (USA).iso", "Armored Core 2 (USA).chd")
    candidates: list[str | Path | None] = [explicit_disc, os.environ.get("AC2_DISC_PATH")]
    for base in (assets_dir, Path.home() / ".local" / "share" / "ac2-ci", Path("/opt/ac2"), REPO_ROOT):
        for name in names:
            candidates.append(base / name)
    return find_first_file(candidates)


def find_vu_manifest(assets_dir: Path, explicit_vu: str | None = None) -> Path | None:
    return find_first_file([
        explicit_vu,
        os.environ.get("AC2_VU_MANIFEST_PATH"),
        assets_dir / "vu_programs.txt",
        Path.home() / ".local" / "share" / "ac2-ci" / "vu_programs.txt",
        Path("/opt/ac2/vu_programs.txt"),
        BUILD_DIR / "vu_programs.txt",
    ])


def host_glibc_version() -> tuple[int, int] | None:
    try:
        out = subprocess.run(["ldd", "--version"], capture_output=True, text=True, timeout=5)
    except (OSError, subprocess.TimeoutExpired):
        return None
    text = (out.stdout or "") + "\n" + (out.stderr or "")
    m = re.search(r"\b(\d+)\.(\d+)\b", text.splitlines()[0] if text.splitlines() else "")
    if m:
        return int(m.group(1)), int(m.group(2))
    return None


def docker_running() -> bool:
    try:
        return subprocess.run(["docker", "info"], capture_output=True, timeout=10).returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        return False


def git_output(args: list[str], cwd: Path = REPO_ROOT) -> str:
    res = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True)
    if res.returncode != 0:
        fail(f"git {' '.join(args)} failed: {res.stderr.strip()}")
    return res.stdout.strip()


def git_is_dirty(cwd: Path = REPO_ROOT) -> list[str]:
    res = subprocess.run(["git", "status", "--porcelain"], cwd=cwd, capture_output=True, text=True)
    if res.returncode != 0:
        return []
    return [line for line in res.stdout.splitlines() if line.strip()]


def run_cmd(cmd: list[str], cwd: Path = REPO_ROOT, env: dict[str, str] | None = None, dry_run: bool = False) -> None:
    printable = " ".join(cmd)
    print(f"+ {printable}", flush=True)
    if dry_run:
        return
    res = subprocess.run(cmd, cwd=cwd, env=env)
    if res.returncode != 0:
        fail(f"command failed (exit {res.returncode}): {printable}")


def verify_appimage(appimage_path: Path, dry_run: bool = False) -> None:
    if dry_run:
        print(f"+ [dry-run] smoke-verify AppImage {appimage_path}")
        return
    if not appimage_path.is_file() or not os.access(appimage_path, os.X_OK):
        fail(f"AppImage missing or not executable: {appimage_path}")
    with tempfile.TemporaryDirectory(prefix="ac2-appimage-check-") as tmp:
        env = dict(os.environ, APPIMAGE_EXTRACT_AND_RUN="1")
        res = subprocess.run(
            [str(appimage_path.resolve()), "--appimage-extract"],
            cwd=tmp, env=env, capture_output=True, text=True,
        )
        if res.returncode != 0:
            fail(f"AppImage extract failed ({res.returncode}): {(res.stdout + res.stderr)[-1000:]}")
        root = Path(tmp) / "squashfs-root"
        for rel in APPIMAGE_REQUIRED_EXECS:
            p = root / rel
            if not p.is_file() or not os.access(p, os.X_OK):
                fail(f"AppImage missing executable {rel}")
        for rel in APPIMAGE_REQUIRED_FILES:
            p = root / rel
            if not p.is_file():
                fail(f"AppImage missing file {rel}")
    print(f"release: AppImage structure verified: {appimage_path.name}", flush=True)


def write_checksums(release_dir: Path, dry_run: bool = False) -> Path:
    out_path = release_dir / "SHA256SUMS.txt"
    if dry_run:
        print(f"+ [dry-run] write {out_path}")
        return out_path
    files = sorted(
        p for p in release_dir.iterdir()
        if p.is_file() and (p.name.endswith(".zip") or p.name.endswith(".tar.gz") or p.name.endswith(".AppImage"))
    )
    if not files:
        fail(f"no release archives found in {release_dir}")
    lines = [f"{sha256_file(p)}  {p.name}" for p in files]
    out_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print("\nSHA256SUMS.txt:")
    for line in lines:
        print("  " + line)
    return out_path


def stage_elf_into_workspace(
    assets_dir: Path,
    expected_sha: str,
    explicit_elf: str | None = None,
    explicit_disc: str | None = None,
    explicit_vu: str | None = None,
    dry_run: bool = False,
) -> None:
    elf_out = EXTRACTED_DIR / "SLUS_200.14"
    elf_src = find_elf_source(assets_dir, explicit_elf)
    disc_src = None if elf_src else find_disc_source(assets_dir, explicit_disc)

    if not elf_src and not disc_src:
        fail(
            "neither SLUS_200.14 nor an AC2 disc image was found.\n"
            f"Run: python3 scripts/release.py stage --from /path/to/Armored\\ Core\\ 2\\ (USA).iso\n"
            f"(or place SLUS_200.14 in {assets_dir}/, or pass --elf / --disc)"
        )

    if dry_run:
        src_desc = str(elf_src or disc_src)
        print(f"+ [dry-run] stage SLUS_200.14 from {src_desc} -> {elf_out}")
        return

    EXTRACTED_DIR.mkdir(parents=True, exist_ok=True)
    BUILD_DIR.mkdir(parents=True, exist_ok=True)

    if elf_src:
        if elf_src != elf_out.resolve():
            shutil.copy2(elf_src, elf_out)
        print(f"release: staged SLUS_200.14 from {elf_src}", flush=True)
    else:
        assert disc_src is not None
        run_cmd([
            sys.executable, str(ENGINE_TOOLS / "isotool.py"),
            "extract", str(disc_src), "SLUS_200.14", "-o", str(EXTRACTED_DIR),
        ])

    actual_sha = sha256_file(elf_out)
    if actual_sha != expected_sha:
        fail(f"SLUS_200.14 SHA-256 mismatch (got {actual_sha}, expected {expected_sha})")
    print(f"release: verified SLUS_200.14 ({actual_sha})", flush=True)

    # Persist extracted ELF to assets_dir if it came from a disc image
    cached_elf = assets_dir / "SLUS_200.14"
    if not cached_elf.is_file():
        atomic_copy(elf_out, cached_elf)
        print(f"release: cached verified SLUS_200.14 in {cached_elf}", flush=True)

    vu_src = find_vu_manifest(assets_dir, explicit_vu)
    if vu_src:
        vu_dst = BUILD_DIR / "vu_programs.txt"
        if vu_src != vu_dst.resolve():
            shutil.copy2(vu_src, vu_dst)
        print(f"release: loaded VU1 manifest from {vu_src}", flush=True)
    else:
        print("release: note: no vu_programs.txt manifest found (using static ELF VU discovery only)", flush=True)


def cmd_stage(args: argparse.Namespace) -> int:
    meta = load_game_meta()
    expected_sha = meta["executable_sha256"]
    assets_dir = Path(args.assets_dir).expanduser().resolve()
    assets_dir.mkdir(parents=True, exist_ok=True)

    src = Path(args.source).expanduser().resolve()
    if not src.is_file():
        fail(f"source file not found: {src}")

    elf_dst = assets_dir / "SLUS_200.14"
    if src.suffix.lower() in (".iso", ".chd", ".bin", ".cue"):
        with tempfile.TemporaryDirectory(prefix="ac2-stage-") as tmp:
            run_cmd([
                sys.executable, str(ENGINE_TOOLS / "isotool.py"),
                "extract", str(src), "SLUS_200.14", "-o", tmp,
            ])
            extracted = Path(tmp) / "SLUS_200.14"
            if not extracted.is_file():
                fail("isotool.py did not produce SLUS_200.14")
            actual = sha256_file(extracted)
            if actual != expected_sha:
                fail(f"SLUS_200.14 SHA-256 mismatch (got {actual}, expected {expected_sha})")
            atomic_copy(extracted, elf_dst)
    else:
        actual = sha256_file(src)
        if actual != expected_sha:
            fail(f"SLUS_200.14 SHA-256 mismatch (got {actual}, expected {expected_sha})")
        atomic_copy(src, elf_dst)

    print(f"release: staged verified SLUS_200.14 -> {elf_dst}")

    if args.vu_manifest:
        vu_src = Path(args.vu_manifest).expanduser().resolve()
        if not vu_src.is_file():
            fail(f"VU manifest not found: {vu_src}")
        vu_dst = assets_dir / "vu_programs.txt"
        atomic_copy(vu_src, vu_dst)
        print(f"release: staged VU1 manifest -> {vu_dst}")
    return 0


def cmd_doctor(args: argparse.Namespace) -> int:
    meta = load_game_meta()
    version = meta["version"]
    expected_sha = meta["executable_sha256"]
    assets_dir = Path(args.assets_dir).expanduser().resolve()
    ok = True

    def report(status: str, label: str, detail: str) -> None:
        nonlocal ok
        if status == "FAIL":
            ok = False
        print(f"  [{status:4s}] {label:<24s} {detail}")

    print(f"Phobos local release doctor (v{version})")
    print(f"Assets dir: {assets_dir}\n")

    # Git status & tag
    dirty = git_is_dirty()
    report("OK" if not dirty else "WARN", "Git working tree",
           "clean" if not dirty else f"{len(dirty)} uncommitted change(s)")
    tag_name = f"v{version}"
    tag_check = subprocess.run(["git", "rev-parse", "-q", "--verify", f"refs/tags/{tag_name}"],
                               cwd=REPO_ROOT, capture_output=True, text=True)
    if tag_check.returncode == 0:
        head_sha = git_output(["rev-parse", "HEAD"])
        tag_sha = git_output(["rev-list", "-n", "1", tag_name])
        if tag_sha == head_sha:
            report("OK", f"Git tag {tag_name}", f"points to HEAD ({head_sha[:8]})")
        else:
            report("WARN", f"Git tag {tag_name}", f"points to {tag_sha[:8]}, HEAD is {head_sha[:8]}")
    else:
        report("INFO", f"Git tag {tag_name}", "not created yet (pass --tag with --publish, or tag before publishing)")

    # Game assets
    elf = find_elf_source(assets_dir, args.elf)
    disc = None if elf else find_disc_source(assets_dir, args.disc)
    if elf:
        actual = sha256_file(elf)
        if actual == expected_sha:
            report("OK", "SLUS_200.14", f"{elf} (SHA-256 verified)")
        else:
            report("FAIL", "SLUS_200.14", f"{elf} SHA-256 mismatch")
    elif disc:
        report("OK", "AC2 disc image", f"{disc} (will extract SLUS_200.14)")
    else:
        report("FAIL", "SLUS_200.14 / disc",
               f"not found — run `python3 scripts/release.py stage --from <iso-or-elf>`")

    vu = find_vu_manifest(assets_dir, args.vu_manifest)
    report("OK" if vu else "INFO", "VU1 manifest",
           str(vu) if vu else "not staged (optional; static ELF VU discovery still runs)")

    verdicts_cache = assets_dir / "verdicts.json"
    if verdicts_cache.is_file():
        size_mb = verdicts_cache.stat().st_size / (1024 * 1024)
        report("OK", "Lift verdicts cache", f"{verdicts_cache} ({size_mb:.1f} MB)")
    else:
        report("INFO", "Lift verdicts cache", "cold (first verified lift will populate it)")

    # Linux build prereqs
    glibc = host_glibc_version()
    glibc_str = f"{glibc[0]}.{glibc[1]}" if glibc else "unknown"
    if docker_running():
        report("OK", "Docker (Linux x64)", f"running (Ubuntu 22.04 glibc 2.35; host glibc is {glibc_str})")
    else:
        report("FAIL", "Docker (Linux x64)",
               f"daemon not running (host glibc is {glibc_str} — start with `sudo systemctl start docker`)")

    # Windows cross-build prereqs
    win_tools = ("clang-cl", "lld-link", "llvm-rc", "llvm-lib", "cmake", "ninja")
    missing_win = [t for t in win_tools if not shutil.which(t)]
    glslang = os.environ.get("PS2_HOST_GLSLANG") or shutil.which("glslang") or shutil.which("glslangValidator")
    if not glslang:
        missing_win.append("glslang")
    if missing_win:
        report("FAIL", "Windows cross tools", f"missing: {', '.join(missing_win)}")
    else:
        report("OK", "Windows cross tools", "clang-cl, lld-link, llvm-rc, llvm-lib, glslang, cmake, ninja")

    xwin_dir = Path(os.path.expanduser(
        os.environ.get("PS2_XWIN_DIR")
        or os.path.join(os.environ.get("XDG_CACHE_HOME") or os.path.expanduser("~/.cache"), "ps2port", "xwin")
    ))
    xwin_ready = (xwin_dir / "VC" / "Tools" / "MSVC").is_dir() and (xwin_dir / "Windows Kits" / "10").is_dir()
    report("OK" if xwin_ready else "INFO", "xwin Windows sysroot",
           str(xwin_dir) if xwin_ready else f"not yet initialized (will auto-download to {xwin_dir})")

    # Rust & gh
    cargo = shutil.which("cargo")
    report("OK" if cargo else "WARN", "Rust (ee_core)",
           cargo if cargo else "cargo not found (verified lift will be slow without ee_core)")

    gh_ok = (
        bool(shutil.which("gh"))
        and subprocess.run(["gh", "auth", "status", "--active"], capture_output=True).returncode == 0
    )
    report("OK" if gh_ok else "INFO", "GitHub CLI (gh)",
           "authenticated (ready for --publish)" if gh_ok else "not authenticated (needed only for --publish)")

    return 0 if ok else 1


def parse_targets(args: argparse.Namespace) -> set[str]:
    if args.linux_only and args.windows_only:
        fail("cannot combine --linux-only and --windows-only")
    if args.linux_only:
        return {"linux"}
    if args.windows_only:
        return {"windows"}
    targets = {t.strip().lower() for t in args.targets.split(",") if t.strip()}
    invalid = targets - {"linux", "windows"}
    if invalid:
        fail(f"unknown target(s): {', '.join(sorted(invalid))} (choose linux, windows)")
    if not targets:
        fail("select at least one target (linux, windows)")
    return targets


def publish_github_release(version: str, draft: bool, create_tag: bool, dry_run: bool = False) -> None:
    if not shutil.which("gh"):
        fail("gh CLI not found on PATH (required for --publish)")
    tag = f"v{version}"
    tag_exists = subprocess.run(
        ["git", "rev-parse", "-q", "--verify", f"refs/tags/{tag}"],
        cwd=REPO_ROOT, capture_output=True, text=True,
    ).returncode == 0
    if not tag_exists:
        if not create_tag:
            fail(f"git tag {tag} does not exist yet (pass --tag to create & push it, or tag manually first)")
        run_cmd(["git", "tag", tag], dry_run=dry_run)
        run_cmd(["git", "push", "origin", tag], dry_run=dry_run)
    else:
        head_sha = git_output(["rev-parse", "HEAD"])
        tag_sha = git_output(["rev-list", "-n", "1", tag])
        if tag_sha != head_sha:
            fail(f"git tag {tag} points to {tag_sha[:8]}, but HEAD is {head_sha[:8]}")
        # Ensure the tag is pushed to origin
        remote_tag = subprocess.run(
            ["git", "ls-remote", "--tags", "origin", f"refs/tags/{tag}"],
            cwd=REPO_ROOT, capture_output=True, text=True,
        )
        if not remote_tag.stdout.strip():
            run_cmd(["git", "push", "origin", tag], dry_run=dry_run)

    files = sorted(str(p) for p in RELEASE_DIR.iterdir() if p.is_file()) if not dry_run else [
        str(RELEASE_DIR / f"AC2-PC-{version}-*")
    ]
    if not files:
        fail(f"no release files found in {RELEASE_DIR}")

    view = subprocess.run(["gh", "release", "view", tag], cwd=REPO_ROOT, capture_output=True, text=True)
    if view.returncode == 0:
        run_cmd(["gh", "release", "upload", tag, *files, "--clobber"], dry_run=dry_run)
    else:
        cmd = ["gh", "release", "create", tag, *files, "--title", f"Phobos {tag}", "--generate-notes"]
        if draft:
            cmd.append("--draft")
        run_cmd(cmd, dry_run=dry_run)


def cmd_build(args: argparse.Namespace) -> int:
    t_total = time.monotonic()
    timings: list[tuple[str, float]] = []

    meta = load_game_meta()
    version = meta["version"]
    expected_sha = meta["executable_sha256"]
    targets = parse_targets(args)
    assets_dir = Path(args.assets_dir).expanduser().resolve()

    if args.publish:
        if not args.allow_dirty and git_is_dirty():
            fail("working tree has uncommitted changes (commit first or pass --allow-dirty)")
        if (args.no_verify or args.skip_lift) and not args.allow_unverified:
            fail("refusing to --publish with --no-verify or --skip-lift (pass --allow-unverified to override)")

    if "linux" in targets and args.linux_mode == "docker" and not args.dry_run and not docker_running():
        fail("Docker daemon is not running (needed for Ubuntu 22.04 glibc 2.35 Linux builds; run `sudo systemctl start docker`)")

    if "linux" in targets and args.linux_mode == "native":
        glibc = host_glibc_version()
        if glibc and glibc > (2, 35):
            print(
                f"release: WARNING: host glibc is {glibc[0]}.{glibc[1]} (> 2.35); "
                f"--linux-mode native binaries will NOT run on Ubuntu 22.04 / Debian 12 / SteamOS!",
                file=sys.stderr, flush=True,
            )

    print(f"=== Phobos local release build: v{version} (targets: {', '.join(sorted(targets))}) ===", flush=True)

    # Always remove disc-derived icon and stale release outputs before building
    if not args.dry_run:
        icon_ico = BUILD_DIR / "port" / "icon.ico"
        if icon_ico.exists():
            icon_ico.unlink()
        if RELEASE_DIR.exists():
            shutil.rmtree(RELEASE_DIR)
        RELEASE_DIR.mkdir(parents=True, exist_ok=True)

    # Step 1: Stage ELF & VU manifest
    t0 = time.monotonic()
    stage_elf_into_workspace(
        assets_dir, expected_sha,
        explicit_elf=args.elf, explicit_disc=args.disc, explicit_vu=args.vu_manifest,
        dry_run=args.dry_run,
    )
    timings.append(("Stage & verify ELF", time.monotonic() - t0))

    # Step 2: Analyze & lift (preserving verdicts.json cache across runs)
    if not args.skip_lift:
        t0 = time.monotonic()
        verdicts_cache = assets_dir / "verdicts.json"
        verdicts_work = BUILD_DIR / "verdicts.json"
        if not args.dry_run and verdicts_cache.is_file():
            shutil.copy2(verdicts_cache, verdicts_work)
            print(f"release: loaded remembered verdicts from {verdicts_cache}", flush=True)
        try:
            run_cmd([sys.executable, str(ENGINE_TOOLS / "analyze.py"), "--game", "games/ac2"], dry_run=args.dry_run)
            run_cmd([sys.executable, str(ENGINE_TOOLS / "signatures.py"), "--game", "games/ac2", "name"], dry_run=args.dry_run)
            if args.no_verify:
                run_cmd([sys.executable, str(ENGINE_TOOLS / "lift.py"), "--game", "games/ac2", "--no-verify", "--emit"],
                        dry_run=args.dry_run)
            else:
                if shutil.which("cargo"):
                    run_cmd([sys.executable, str(ENGINE_TOOLS / "build_native.py"), "ee_core"], dry_run=args.dry_run)
                run_cmd([sys.executable, str(ENGINE_TOOLS / "lift.py"), "--game", "games/ac2", "--structure", "--emit", "--csv"],
                        dry_run=args.dry_run)
        finally:
            if not args.dry_run and verdicts_work.is_file():
                atomic_copy(verdicts_work, verdicts_cache)
                size_mb = verdicts_cache.stat().st_size / (1024 * 1024)
                print(f"release: saved {size_mb:.1f} MB of verdicts to {verdicts_cache}", flush=True)
        timings.append(("Analyze & lift", time.monotonic() - t0))
    else:
        if not args.dry_run and not (SRC_DIR / "lifted").is_dir():
            fail("--skip-lift was passed, but games/ac2/src/lifted does not exist")
        print("release: skipping analyze & lift (--skip-lift)", flush=True)

    # Step 3: Build & package Linux x64
    if "linux" in targets:
        t0 = time.monotonic()
        base_linux = [sys.executable, str(ENGINE_TOOLS / "linux.py"), "--game", "games/ac2", "build"]
        if args.linux_mode == "native":
            base_linux.append("--native")
        if args.jobs:
            base_linux.extend(["--jobs", str(args.jobs)])
        if args.lto_jobs:
            base_linux.extend(["--lto-jobs", str(args.lto_jobs)])
        run_cmd(base_linux, dry_run=args.dry_run)
        run_cmd(base_linux + ["--sse4"], dry_run=args.dry_run)
        run_cmd([
            sys.executable, str(ENGINE_TOOLS / "package.py"),
            "--game", "games/ac2", "--platform", "linux", "--format", args.linux_format,
        ], dry_run=args.dry_run)
        if args.linux_format in ("appimage", "all"):
            if args.dry_run:
                verify_appimage(RELEASE_DIR / f"AC2-PC-{version}-linux-x64.AppImage", dry_run=True)
            else:
                matches = sorted(Path(p) for p in glob.glob(str(RELEASE_DIR / "*-linux-x64.AppImage")))
                if len(matches) != 1:
                    fail(f"expected 1 Linux AppImage in {RELEASE_DIR}, found {len(matches)}")
                verify_appimage(matches[0])
        timings.append(("Linux x64 build & package", time.monotonic() - t0))

    # Step 4: Build & package Windows x64 (cross-build)
    if "windows" in targets:
        t0 = time.monotonic()
        run_cmd([sys.executable, str(ENGINE_TOOLS / "win_cross.py"), "setup"], dry_run=args.dry_run)
        base_win = [sys.executable, str(ENGINE_TOOLS / "win_cross.py"), "--game", "games/ac2", "build"]
        if args.jobs:
            base_win.extend(["--jobs", str(args.jobs)])
        if args.lto_jobs:
            base_win.extend(["--lto-jobs", str(args.lto_jobs)])
        run_cmd(base_win, dry_run=args.dry_run)
        run_cmd(base_win + ["--sse4"], dry_run=args.dry_run)
        run_cmd([sys.executable, str(ENGINE_TOOLS / "win_cross.py"), "--game", "games/ac2", "package"], dry_run=args.dry_run)
        timings.append(("Windows x64 build & package", time.monotonic() - t0))

    # Step 5: Checksums
    t0 = time.monotonic()
    write_checksums(RELEASE_DIR, dry_run=args.dry_run)
    timings.append(("SHA-256 checksums", time.monotonic() - t0))

    # Step 6: Optional GitHub Release publish
    if args.publish:
        t0 = time.monotonic()
        publish_github_release(version, draft=args.draft, create_tag=args.tag, dry_run=args.dry_run)
        timings.append(("Publish GitHub Release", time.monotonic() - t0))

    # Step 7: Optional scrub
    if args.scrub and not args.dry_run:
        shutil.rmtree(EXTRACTED_DIR, ignore_errors=True)
        shutil.rmtree(SRC_DIR, ignore_errors=True)
        print("release: scrubbed games/ac2/extracted and games/ac2/src", flush=True)

    total = time.monotonic() - t_total
    print("\n=== Release timing summary ===")
    for label, secs in timings:
        print(f"  {label:<30s} {format_duration(secs)}")
    print(f"  {'Total':<30s} {format_duration(total)}")
    print(f"\nArtifacts: {RELEASE_DIR}")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Build and publish Phobos releases locally.")
    sub = parser.add_subparsers(dest="command")

    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--assets-dir", default=str(default_assets_dir()),
                        help="persistent directory for SLUS_200.14, vu_programs.txt, verdicts.json")
    common.add_argument("--elf", default=None, help="explicit path to SLUS_200.14")
    common.add_argument("--disc", default=None, help="explicit path to Armored Core 2 (USA) .iso/.chd")
    common.add_argument("--vu-manifest", default=None, help="explicit path to vu_programs.txt")

    sub.add_parser("doctor", parents=[common], help="check local release prerequisites and cached assets")

    p_stage = sub.add_parser("stage", parents=[common], help="extract/copy and verify SLUS_200.14 into assets-dir")
    p_stage.add_argument("--from", dest="source", required=True, help="path to SLUS_200.14 or AC2 .iso/.chd")

    p_build = sub.add_parser("build", parents=[common], help="build, verify, package, and optionally publish a release")
    p_build.add_argument("--targets", default="linux,windows", help="comma-separated targets: linux,windows")
    p_build.add_argument("--linux-only", action="store_true", help="build Linux x64 only")
    p_build.add_argument("--windows-only", action="store_true", help="build Windows x64 only")
    p_build.add_argument("--linux-format", default="all", choices=("all", "tar.gz", "appimage"),
                         help="Linux package format (default: all)")
    p_build.add_argument("--linux-mode", default="docker", choices=("docker", "native"),
                         help="Linux build mode (default: docker for Ubuntu 22.04 glibc 2.35)")
    p_build.add_argument("--no-verify", action="store_true", help="skip lift verification (dev/test builds only)")
    p_build.add_argument("--skip-lift", action="store_true", help="reuse existing games/ac2/src/lifted")
    p_build.add_argument("--allow-unverified", action="store_true", help="allow --publish with --no-verify/--skip-lift")
    p_build.add_argument("--jobs", type=int, default=0, help="compile parallelism (default: auto by CPU & RAM)")
    p_build.add_argument("--lto-jobs", type=int, default=0, help="ThinLTO link parallelism (default: PS2_LTO_JOBS or jobs/2)")
    p_build.add_argument("--publish", action="store_true", help="create/update GitHub Release via gh CLI")
    p_build.add_argument("--draft", action=argparse.BooleanOptionalAction, default=True,
                         help="create GitHub Release as draft when publishing (default: --draft)")
    p_build.add_argument("--tag", action="store_true", help="create and push git tag v<version> if missing")
    p_build.add_argument("--allow-dirty", action="store_true", help="allow --publish with uncommitted git changes")
    p_build.add_argument("--scrub", action="store_true", help="delete games/ac2/extracted and games/ac2/src after packaging")
    p_build.add_argument("--dry-run", action="store_true", help="print commands without executing builds or publishing")

    return parser


def main(argv: list[str] | None = None) -> int:
    raw = list(sys.argv[1:] if argv is None else argv)
    if not raw or (raw[0].startswith("-") and raw[0] not in ("-h", "--help")):
        raw = ["build", *raw]
    parser = build_parser()
    args = parser.parse_args(raw)
    if args.command == "doctor":
        return cmd_doctor(args)
    if args.command == "stage":
        return cmd_stage(args)
    return cmd_build(args)


if __name__ == "__main__":
    raise SystemExit(main())
