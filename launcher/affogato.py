#!/usr/bin/env python3
"""Affogato Launcher: checks the disc, builds the port, edits its settings and starts it.

    python launcher/affogato.py [--game games/ac2] [--port 0] [--no-window]

A small HTTP server on 127.0.0.1 serves launcher/ui/index.html and a JSON API.
Every /api/ request needs the per-run token the page is served with, and every
request a localhost Host header. Python standard library only.
"""

from __future__ import annotations

import argparse
import collections
import hashlib
import hmac
import http.server
import json
import os
import re
import secrets
import shutil
import signal
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import traceback
import urllib.error
import urllib.parse
import urllib.request
import webbrowser
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(REPO, "engine"))

from ps2decomp.chd import ChdError  # noqa: E402
from ps2decomp.discimage import open_image  # noqa: E402
from ps2decomp.iso9660 import Iso9660  # noqa: E402  (the engine's own ISO reader)

PLATFORM = "windows" if sys.platform == "win32" else "linux" if sys.platform.startswith("linux") else "other"
HEADER = "# The PC port's settings (PC SETTINGS in the main menu).\n"
MAX_BODY = 64 * 1024
LOG_LINES = 2000
TEXTURE_CAP = 100000        # (the pack's files counted no further)

# (id, name, weight): the weights are each step's share of a full build's time.
STEPS = [
    ("disc", "Check the disc", 1),
    ("extract", "Extract the PS2 executable", 1),
    ("analyze", "Analyze the executable", 8),
    ("names", "Name known functions", 3),
    ("lift", "Translate MIPS to C++", 40),
    ("compile", "Compile and link the port", 30),
]
FONTS = ["orbitron-700.woff2", "orbitron-900.woff2", "rajdhani-500.woff2", "rajdhani-600.woff2", "rajdhani-700.woff2"]
REGIONS = {"SLUS": "NTSC-U", "SCUS": "NTSC-U", "SLES": "PAL", "SCES": "PAL",
           "SLPS": "NTSC-J", "SLPM": "NTSC-J", "SCPS": "NTSC-J"}
_STAGE_RANK = {"dev": 0, "alpha": 1, "a": 1, "beta": 2, "b": 2, "rc": 3}


# ------------------------------------------------------------------ GitHub releases updater

def _strip_v(version: str) -> str:
    text = (version or "").strip()
    return text[1:] if text[:1] in ("v", "V") else text


def _split_prerelease(pre: str) -> list:
    parts = []
    for token in re.findall(r"[0-9]+|[A-Za-z]+", pre):
        if token.isdigit():
            parts.append((True, int(token), ""))
        else:
            parts.append((False, 0, token.lower()))
    return parts


def compare_versions(a: str, b: str) -> int:
    """SemVer + pre-release comparison (-1, 0, +1). Stable beats pre-release of the same core."""
    def parse(raw: str):
        text = _strip_v(raw).split("+", 1)[0]
        core, _, pre = text.partition("-")
        nums = [int(p) for p in re.findall(r"[0-9]+", core)]
        return nums, pre

    na, pa = parse(a)
    nb, pb = parse(b)
    for i in range(max(len(na), len(nb))):
        x = na[i] if i < len(na) else 0
        y = nb[i] if i < len(nb) else 0
        if x != y:
            return -1 if x < y else 1
    if not pa and not pb:
        return 0
    if not pa:
        return 1
    if not pb:
        return -1
    ta, tb = _split_prerelease(pa), _split_prerelease(pb)
    for (num_a, val_a, str_a), (num_b, val_b, str_b) in zip(ta, tb):
        if num_a and num_b:
            if val_a != val_b:
                return -1 if val_a < val_b else 1
        elif num_a != num_b:
            return -1 if num_a else 1
        else:
            ra, rb = _STAGE_RANK.get(str_a, 4), _STAGE_RANK.get(str_b, 4)
            if ra != rb:
                return -1 if ra < rb else 1
            if str_a != str_b:
                return -1 if str_a < str_b else 1
    if len(ta) != len(tb):
        return -1 if len(ta) < len(tb) else 1
    return 0


def expected_asset_name(release_name: str, version: str, platform: str = PLATFORM, is_appimage: bool = False) -> str:
    base = "%s-%s" % (release_name, _strip_v(version))
    if platform == "windows":
        return base + "-windows-x64.zip"
    if platform == "linux":
        return base + ("-linux-x64.AppImage" if is_appimage else "-linux-x64.tar.gz")
    return ""


def package_label(platform: str = PLATFORM, is_appimage: bool = False) -> str:
    if platform == "windows":
        return "Windows x64 (.zip)"
    if platform == "linux":
        return "Linux x64 (.AppImage)" if is_appimage else "Linux x64 (.tar.gz)"
    return "Unsupported platform"


def parse_sha256sums(text: str, filename: str) -> str:
    for raw in (text or "").splitlines():
        line = raw.strip()
        if len(line) < 66:
            continue
        digest = line[:64].lower()
        if not re.fullmatch(r"[0-9a-f]{64}", digest) or line[64] not in (" ", "\t"):
            continue
        name = line[65:].strip().lstrip("*")
        if name.startswith("./"):
            name = name[2:]
        if name == filename:
            return digest
    return ""


def extract_release_notes(notes: str, max_lines: int = 8) -> list:
    out = []
    for raw in (notes or "").splitlines():
        line = raw.strip()
        if not line:
            continue
        line = line.lstrip("#").strip()
        if not line:
            continue
        if line.startswith(("- ", "* ")):
            line = "\u2022 " + line[2:].strip()
        out.append(line)
        if len(out) >= max_lines:
            break
    return out


def is_safe_archive_member(name: str) -> bool:
    entry = (name or "").strip()
    if not entry:
        return True
    if entry.startswith(("/", "\\")) or (len(entry) >= 2 and entry[1] == ":"):
        return False
    return ".." not in re.split(r"[/\\]", entry)


def select_release(releases: list, current_version: str, release_name: str,
                   platform: str = PLATFORM, is_appimage: bool = False) -> dict:
    """Pick the newest non-draft GitHub release and match this platform's package asset."""
    cur = _strip_v(current_version)
    best_any = None
    best_with_asset = None
    for rel in releases:
        if not isinstance(rel, dict) or rel.get("draft"):
            continue
        tag = rel.get("tag_name")
        if not isinstance(tag, str) or not _strip_v(tag):
            continue
        ver = _strip_v(tag)
        want = expected_asset_name(release_name, ver, platform, is_appimage)
        info = {
            "tag": tag,
            "version": ver,
            "title": rel.get("name") or tag,
            "page_url": rel.get("html_url") or "",
            "published_at": rel.get("published_at") or "",
            "notes": extract_release_notes(rel.get("body") or ""),
            "prerelease": bool(rel.get("prerelease")),
            "asset_name": None,
            "download_url": None,
            "asset_api_url": None,
            "size": 0,
            "sha256": "",
            "checksums_url": None,
            "checksums_api": None,
        }
        for asset in rel.get("assets") or []:
            if not isinstance(asset, dict):
                continue
            aname = asset.get("name")
            dl = asset.get("browser_download_url")
            if not isinstance(aname, str) or not isinstance(dl, str):
                continue
            if aname == "SHA256SUMS.txt":
                info["checksums_url"] = dl
                info["checksums_api"] = asset.get("url")
            if want and aname == want:
                info["asset_name"] = aname
                info["download_url"] = dl
                info["asset_api_url"] = asset.get("url")
                info["size"] = int(asset.get("size") or 0)
                digest = asset.get("digest") or ""
                if isinstance(digest, str) and digest.startswith("sha256:"):
                    info["sha256"] = digest[7:].lower()
        if best_any is None or compare_versions(info["version"], best_any["version"]) > 0:
            best_any = info
        if info["download_url"] and (best_with_asset is None or
                                     compare_versions(info["version"], best_with_asset["version"]) > 0):
            best_with_asset = info

    chosen = best_with_asset if (best_with_asset and (best_any is None or
                                 compare_versions(best_with_asset["version"], best_any["version"]) >= 0)) else best_any
    return {
        "current_version": cur,
        "release": chosen,
        "update_available": bool(chosen and compare_versions(chosen["version"], cur) > 0),
    }


def _is_https_url(url: str) -> bool:
    if not isinstance(url, str) or any(c in url for c in "\r\n\0"):
        return False
    parsed = urllib.parse.urlparse(url)
    return parsed.scheme == "https" and bool(parsed.netloc)


class _SafeHttpsRedirectHandler(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if not _is_https_url(newurl):
            raise urllib.error.URLError("Refused redirect to non-HTTPS URL.")
        new_req = super().redirect_request(req, fp, code, msg, headers, newurl)
        if new_req is not None and urllib.parse.urlparse(newurl).hostname != "api.github.com":
            new_req.remove_header("Authorization")
            new_req.unredirected_hdrs.pop("Authorization", None)
        return new_req


def _github_get(url: str, user_agent: str, api_json: bool = False, timeout: float = 10.0,
                token: str = "", cancel: threading.Event = None, on_chunk=None) -> bytes:
    if not _is_https_url(url):
        raise ValueError("Refused non-HTTPS URL.")
    headers = {
        "User-Agent": user_agent,
        "Accept": "application/vnd.github+json" if api_json else "application/octet-stream",
    }
    if api_json:
        headers["X-GitHub-Api-Version"] = "2022-11-28"
    if token and urllib.parse.urlparse(url).hostname == "api.github.com":
        headers["Authorization"] = "Bearer " + token
    req = urllib.request.Request(url, headers=headers)
    opener = urllib.request.build_opener(_SafeHttpsRedirectHandler())
    with opener.open(req, timeout=timeout) as resp:
        raw_len = resp.headers.get("Content-Length")
        total = int(raw_len) if raw_len and raw_len.isdigit() else 0
        chunks = []
        while True:
            if cancel is not None and cancel.is_set():
                raise RuntimeError("Download cancelled.")
            block = resp.read(65536)
            if not block:
                break
            if on_chunk is not None:
                on_chunk(block, total)
            else:
                chunks.append(block)
        return b"".join(chunks)


def _install_tree_safe(src_dir: str, dest_dir: str, platform: str = PLATFORM) -> None:
    """Copy unpacked release files into dest_dir safely, with rollback on failure."""
    moved = []      # (dest, backup_or_old)
    created = []
    try:
        for root, _, names in os.walk(src_dir):
            for name in names:
                src = os.path.join(root, name)
                if os.path.islink(src):
                    raise OSError("Update archive contains an unexpected symlink.")
                rel = os.path.relpath(src, src_dir)
                dest = os.path.join(dest_dir, rel)
                os.makedirs(os.path.dirname(dest), exist_ok=True)
                if platform == "windows":
                    if os.path.splitext(dest)[1].lower() in (".exe", ".dll") and os.path.exists(dest):
                        old = dest + ".old"
                        try:
                            os.unlink(old)
                        except FileNotFoundError:
                            pass
                        os.replace(dest, old)
                        moved.append((dest, old))
                    shutil.copy2(src, dest)
                    if not any(d == dest for d, _ in moved):
                        created.append(dest)
                else:
                    tmp = dest + ".update.tmp"
                    shutil.copy2(src, tmp)
                    if os.path.exists(dest):
                        bak = dest + ".update.bak"
                        shutil.copy2(dest, bak)
                        moved.append((dest, bak))
                    else:
                        created.append(dest)
                    os.replace(tmp, dest)
    except Exception:
        for dest, bak in reversed(moved):
            try:
                os.replace(bak, dest)
            except OSError:
                pass
        for path in created:
            try:
                os.unlink(path)
            except OSError:
                pass
        raise
    else:
        if platform != "windows":
            for _, bak in moved:
                try:
                    os.unlink(bak)
                except OSError:
                    pass


class ApiError(Exception):
    def __init__(self, status: int, message: str):
        super().__init__(message)
        self.status = status
        self.message = message


# ------------------------------------------------------------------ the settings file (engine/host/src/settings.cpp)

def _trim(text: str) -> str:
    return text.strip(" \t\r\n")


# On Windows the engine opens disc= with narrow ANSI calls (disc.cpp fopen, main.cpp GetFileAttributesA), so that
# one value is stored in the ANSI code page; everything else (texture_pack_dir: fs::u8path) is UTF-8.
DISC_CODEC = "mbcs" if PLATFORM == "windows" else "utf-8"


def parse_ini(data: bytes) -> dict:
    """The file's keys and values, read exactly as the engine's LoadSettings does."""
    values = {}
    for n, line in enumerate(data.decode("utf-8", "surrogateescape").split("\n")):
        if n == 0 and line.startswith("﻿"):
            line = line[1:]
        if not line or line[0] == "#" or "=" not in line:
            continue
        key, _, value = line.partition("=")
        if _trim(key):
            values[_trim(key)] = _trim(value)
    if "disc" in values and DISC_CODEC != "utf-8":
        values["disc"] = values["disc"].encode("utf-8", "surrogateescape").decode(DISC_CODEC, "replace")
    return values


def format_ini(values: dict, platform: str = PLATFORM) -> bytes:
    """As the engine writes it: its header, then every key in byte order (a text-mode ofstream: CRLF on Windows)."""
    newline = b"\r\n" if platform == "windows" else b"\n"
    lines = [HEADER.rstrip("\n").encode()]
    for key in sorted(values, key=lambda k: k.encode("utf-8", "surrogateescape")):
        value = values[key].encode(DISC_CODEC, "replace") if key == "disc" and DISC_CODEC != "utf-8" \
            else values[key].encode("utf-8", "surrogateescape")
        lines.append(key.encode("utf-8", "surrogateescape") + b"=" + value)
    return newline.join(lines) + newline


def read_settings(path: str) -> dict:
    try:
        with open(path, "rb") as handle:
            return parse_ini(handle.read())
    except FileNotFoundError:
        return {}


def write_settings(path: str, values: dict) -> None:
    folder = os.path.dirname(path)
    os.makedirs(folder, exist_ok=True)
    fd, temp = tempfile.mkstemp(prefix=".pc_settings.", dir=folder)
    try:
        with os.fdopen(fd, "wb") as handle:
            handle.write(format_ini(values))
        os.replace(temp, path)
    except BaseException:
        try:
            os.unlink(temp)
        except OSError:
            pass
        raise


def catalog_rows(catalog: dict, platform: str = PLATFORM) -> dict:
    """Each key's row for this platform."""
    return {row["key"]: row for tab in catalog["tabs"] for row in tab["rows"]
            if platform in row.get("platforms", [platform])}


def validate(catalog: dict, key, value) -> None:
    """Raises ApiError(400) unless `value` (a string, or None to remove the key) suits `key`'s row."""
    row = catalog_rows(catalog).get(key) if isinstance(key, str) else None
    if row is None:
        raise ApiError(400, "There's no setting called %r." % (key,))
    if value is None:
        return
    if not isinstance(value, str) or any(c in value for c in "\r\n\0"):
        raise ApiError(400, "A setting's value must be one line of text.")
    kind = row["kind"]
    if kind == "choice" and value not in row["values"]:
        raise ApiError(400, "%s can't be %r." % (row["label"], value))
    if kind == "slider":
        if not re.fullmatch(r"-?[0-9]+", value) or not row["min"] <= int(value) <= row["max"] \
                or (int(value) - row["min"]) % row["step"]:
            raise ApiError(400, "%s must be a whole number from %d to %d in steps of %d."
                           % (row["label"], row["min"], row["max"], row["step"]))
    if kind == "key" and value != "NONE" and value not in catalog["key_names"].values():
        raise ApiError(400, "%r isn't a key the game can use." % value)


# ------------------------------------------------------------------ the disc

def check_disc(path, executable: str, expected_sha256: str = None) -> dict:
    """The disc object for `path` (uncached): its boot executable (and optional SHA-256) compared with the game's."""
    info = {"path": path, "status": "missing", "size": None, "boot": None, "region": None, "sha256": None,
            "message": "Choose your disc image (.iso, .chd, or a .cue with its .bin)."}
    if not path:
        info["path"] = None
        return info
    try:
        info["size"] = os.stat(path).st_size
    except OSError:
        return dict(info, status="not_found", message="There's no file at that path.")
    try:
        # (Iso9660.open leaks its file when the image isn't ISO 9660: the stream is closed here instead)
        with open_image(path) as stream, Iso9660(stream) as iso:
            try:
                cnf = iso.read_file(iso.find("SYSTEM.CNF")).decode("ascii", "replace")
            except FileNotFoundError:
                return dict(info, status="wrong_disc", message="This isn't a PlayStation 2 disc: it has no SYSTEM.CNF.")
            found = re.search(r"^\s*BOOT2\s*=\s*cdrom0:[\\/]*([^;\s]+)", cnf, re.IGNORECASE | re.MULTILINE)
            if not found:
                return dict(info, status="wrong_disc", message="This isn't a PlayStation 2 game disc (no BOOT2 line).")
            boot = found.group(1)
            info.update(boot=boot, region=REGIONS.get(boot[:4].upper()))
            if boot.lower() != executable.lower():
                return dict(info, status="wrong_disc",
                            message="This is another game's disc (%s). The port needs %s." % (boot, executable))
            if expected_sha256:
                try:
                    elf_data = iso.read_file(iso.find(boot))
                except FileNotFoundError:
                    return dict(info, status="wrong_disc",
                                message="This disc names %s in SYSTEM.CNF, but the file is missing." % boot)
                digest = hashlib.sha256(elf_data).hexdigest()
                info["sha256"] = digest
                if digest.lower() != expected_sha256.lower():
                    return dict(info, status="bad_hash",
                                message="This %s image's checksum doesn't match (bad dump or unsupported revision; "
                                        "got %s...)." % (boot, digest[:12]))
    except ChdError as e:   # (libchdr missing and not buildable, or a CHD of a form not read)
        return dict(info, status="unreadable", message="This CHD can't be read: %s" % e)
    except Exception:  # anything the reader raises on a file that isn't a disc image
        return dict(info, status="unreadable", message="This file isn't a disc image the launcher can read.")
    return dict(info, status="verified", message="Verified: %s%s." % (boot, " (%s)" % info["region"] if info["region"] else ""))


# ------------------------------------------------------------------ processes

def kill_tree(pid: int) -> None:
    if PLATFORM == "windows":
        subprocess.run(["taskkill", "/T", "/F", "/PID", str(pid)], capture_output=True)
    else:
        try:
            os.killpg(pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass


def process_exe(pid: int):
    """The executable of the running process `pid`, or None (gone, or a platform the launcher can't ask)."""
    if PLATFORM == "linux":
        try:
            return os.readlink("/proc/%d/exe" % pid).removesuffix(" (deleted)")
        except OSError:
            return None
    if PLATFORM != "windows":
        return None
    import ctypes
    from ctypes import wintypes
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.OpenProcess.restype = wintypes.HANDLE
    kernel.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
    kernel.CloseHandle.argtypes = (wintypes.HANDLE,)
    handle = kernel.OpenProcess(0x1000, False, pid)        # PROCESS_QUERY_LIMITED_INFORMATION
    if not handle:
        return None
    try:
        code, size = wintypes.DWORD(), wintypes.DWORD(32768)
        name = ctypes.create_unicode_buffer(size.value)
        if not kernel.GetExitCodeProcess(handle, ctypes.byref(code)) or code.value != 259:    # STILL_ACTIVE
            return None
        return name.value if kernel.QueryFullProcessImageNameW(handle, 0, name, ctypes.byref(size)) else None
    finally:
        kernel.CloseHandle(handle)


def same_file(a, b) -> bool:
    return bool(a and b) and os.path.normcase(os.path.realpath(a)) == os.path.normcase(os.path.realpath(b))


def read_pid(path: str):
    try:
        with open(path, encoding="ascii") as handle:
            return int(handle.read())
    except (OSError, ValueError):
        return None


def write_pid(path: str, pid) -> None:
    """Records a process another launcher run (this one killed or closed) must know about; None forgets it."""
    try:
        if pid is None:
            os.unlink(path)
        else:
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="ascii") as handle:
                handle.write(str(pid))
    except OSError:
        pass


def group_flags() -> dict:
    """A child in a process group of its own, so its whole tree can be stopped."""
    if PLATFORM == "windows":
        return {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP}
    return {"start_new_session": True}


def open_with_os(path: str) -> None:
    if PLATFORM == "windows":
        os.startfile(path)  # noqa: S606 (a folder or log the launcher named)
    else:
        subprocess.Popen(["open" if sys.platform == "darwin" else "xdg-open", path], stdin=subprocess.DEVNULL,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)


def pick_file(title: str):
    """A native file picker's choice of disc image, or None (cancelled, or no picker)."""
    if PLATFORM == "windows":
        script = ("Add-Type -AssemblyName System.Windows.Forms;"
                  "$o = New-Object System.Windows.Forms.Form -Property @{TopMost=$true};"
                  "$d = New-Object System.Windows.Forms.OpenFileDialog;"
                  "$d.Title = '%s';"
                  "$d.Filter = 'Disc images (*.iso;*.chd;*.bin;*.cue)|*.iso;*.chd;*.bin;*.cue|All files (*.*)|*.*';"
                  "if ($d.ShowDialog($o) -eq 'OK') { [Console]::OutputEncoding = [Text.Encoding]::UTF8;"
                  " [Console]::Out.Write($d.FileName) }" % title.replace("'", "''"))
        commands = [["powershell", "-NoProfile", "-STA", "-Command", script]]
        extra = {"creationflags": subprocess.CREATE_NO_WINDOW}
    else:
        commands = [["zenity", "--file-selection", "--title=" + title,
                     "--file-filter=Disc images | *.iso *.ISO *.chd *.CHD *.bin *.BIN *.cue *.CUE"],
                    ["kdialog", "--getopenfilename", os.path.expanduser("~"), "*.iso *.chd *.bin *.cue|Disc images",
                     "--title", title]]
        extra = {}
    for command in commands:
        if not shutil.which(command[0]):
            continue
        result = subprocess.run(command, capture_output=True, stdin=subprocess.DEVNULL, **extra)
        path = result.stdout.decode("utf-8", "surrogateescape").strip("\r\n")
        return path if result.returncode == 0 and path else None
    return None


# ------------------------------------------------------------------ the launcher

class Launcher:
    def __init__(self, repo: str = REPO, game_dir: str = None, exe: str = None,
                 release: bool = None, verify_lift: bool = False):
        self.repo = os.path.abspath(repo)
        self.game_dir = os.path.abspath(game_dir or os.path.join(self.repo, "games", "ac2"))
        self.target = os.path.basename(self.game_dir)
        self.release = (not os.path.isfile(os.path.join(self.repo, "engine", "tools", "port.py"))
                        if release is None else bool(release))
        self.verify_lift = bool(verify_lift)
        self.exe = exe or os.path.join(self.game_dir, "build", "port", "cmake",
                                       self.target + (".exe" if PLATFORM == "windows" else ""))
        self.ui = os.path.join(HERE, "ui")
        self.work = os.path.join(self.game_dir, "build", "launcher")
        self.build_log = os.path.join(self.work, "build.log")
        self.state_file = os.path.join(self.work, "state.json")
        self.build_pid = os.path.join(self.work, "build.pid")      # the running step's (its process group's)
        self.game_pid = os.path.join(self.work, "game.pid")
        with open(os.path.join(self.game_dir, "game.json"), encoding="utf-8") as handle:
            self.game = json.load(handle)
        with open(os.path.join(HERE, "settings.json"), encoding="utf-8") as handle:
            self.catalog = json.load(handle)
        self.lock = threading.RLock()
        self.chosen = None              # the disc path last given this run (POST /api/disc)
        self.disc_cache = {}
        self.game_proc = None
        self.textures = {"dir": None, "files": 0, "at": 0.0, "busy": False}
        # the build
        self.steps = None               # [status] of this run's build; None: from state.json
        self.seconds = [None] * len(STEPS)
        self.current = None
        self.log = collections.deque(maxlen=LOG_LINES)
        self.error = None
        self.started = self.finished = self.began = None
        self.building = False
        self.stopping = False
        self.proc = None
        # GitHub releases updater
        rel_cfg = self.game.get("release") or {}
        self.release_github = (rel_cfg.get("github") or "").strip()
        self.release_name = (rel_cfg.get("name") or
                             re.sub(r"[^A-Za-z0-9]", "", self.game.get("title", self.target)) + "-PC")
        self.is_appimage = PLATFORM == "linux" and self.exe.lower().endswith(".appimage")
        self.installed_version = _strip_v(os.environ.get("PS2HOST_TEST_VERSION") or self.game.get("version", ""))
        self.update_cancel = threading.Event()
        self.update_busy = False
        self._latest_release = None
        self.update_status = "idle"
        self.update_downloaded = 0
        self.update_total = 0
        self.update_error = None
        self.update_message = "Press CHECK NOW to check GitHub for updates."

    # -- paths

    @property
    def folder(self) -> str:
        """Where the game keeps the player's files: main.cpp's PlayerFolder()."""
        here = os.path.dirname(self.exe)
        if PLATFORM != "linux":
            return here
        existing = here
        while not os.path.isdir(existing) and os.path.dirname(existing) != existing:
            existing = os.path.dirname(existing)
        if os.access(existing, os.W_OK):
            return here
        data = os.environ.get("XDG_DATA_HOME") or os.path.join(os.path.expanduser("~"), ".local", "share")
        return os.path.join(data, self.target)

    @property
    def settings_path(self) -> str:
        return os.path.join(self.folder, "pc_settings.ini")

    def texture_dir(self, values: dict) -> str:
        # A relative texture_pack_dir is the game's: relative to its working directory, the exe's folder.
        if values.get("texture_pack_dir"):
            return os.path.join(os.path.dirname(self.exe), values["texture_pack_dir"])
        return os.path.join(self.folder, "texture pack")

    # -- state

    def disc(self) -> dict:
        path = self.chosen
        if path is None:
            path = read_settings(self.settings_path).get("disc")
            # (the game resolves a relative one from its own folder, its working directory)
            path = os.path.join(os.path.dirname(self.exe), path) if path else None
        if not path and self.game.get("iso"):
            default = os.path.normpath(os.path.join(self.game_dir, self.game["iso"]))
            path = default if os.path.exists(default) else None
        path = os.path.abspath(path) if path else None
        try:
            stat = os.stat(path) if path else None
            key = (path, stat.st_size, stat.st_mtime_ns) if stat else None
        except OSError:
            key = None
        if key and key in self.disc_cache:
            return dict(self.disc_cache[key])
        info = check_disc(path, self.game["executable"], self.game.get("executable_sha256"))
        if key:
            self.disc_cache[key] = info
        return dict(info)

    @property
    def game_running(self) -> bool:
        if self.game_proc is not None and self.game_proc.poll() is None:
            return True
        # (one an earlier launcher run started: it outlives the launcher's window)
        pid = read_pid(self.game_pid)
        return pid is not None and same_file(process_exe(pid), self.exe)

    def texture_files(self, folder: str) -> int:
        """The pack's image count, counted in a worker (a big folder takes seconds) at most every 5 s."""
        with self.lock:
            known = self.textures
            if not known["busy"] and (known["dir"] != folder or time.time() - known["at"] > 5):
                known["busy"] = True
                threading.Thread(target=self._count_textures, args=(folder,), daemon=True).start()
            return known["files"] if known["dir"] == folder else 0

    def _count_textures(self, folder: str) -> None:
        files = 0
        try:
            for _, _, names in os.walk(folder):
                files += sum(1 for n in names if n.lower().endswith((".png", ".dds")))
                if files >= TEXTURE_CAP:
                    break
        finally:
            with self.lock:
                self.textures = {"dir": folder, "files": min(files, TEXTURE_CAP), "at": time.time(), "busy": False}

    def settings_object(self) -> dict:
        return {"path": self.settings_path, "values": read_settings(self.settings_path), "locked": self.game_running}

    def _done(self, disc: dict) -> list:
        """The steps state.json records done for this disc."""
        try:
            with open(self.state_file, encoding="utf-8") as handle:
                saved = json.load(handle)
            return saved["done"] if saved.get("disc") == self._stamp(disc) else []
        except (OSError, ValueError, KeyError, TypeError):
            return []

    @staticmethod
    def _stamp(disc: dict):
        try:
            return {"path": disc["path"], "size": os.stat(disc["path"]).st_size,
                    "mtime": os.stat(disc["path"]).st_mtime}
        except (OSError, TypeError):
            return None

    def _save_done(self, disc: dict, done: list) -> None:
        os.makedirs(self.work, exist_ok=True)
        with open(self.state_file, "w", encoding="utf-8") as handle:
            json.dump({"disc": self._stamp(disc), "done": done}, handle, indent=1)

    def build_object(self, disc: dict) -> dict:
        with self.lock:
            if self.steps is None:
                done = self._done(disc)
                statuses = ["done" if s[0] in done else "waiting" for s in STEPS]
            else:
                statuses = list(self.steps)
            total = sum(s[2] for s in STEPS)
            percent = int(100 * sum(s[2] for s, st in zip(STEPS, statuses) if st == "done") / total)
            try:
                built_at = os.stat(self.exe).st_mtime
            except OSError:
                built_at = None
            end = time.time() if self.building else self.finished
            seconds = list(self.seconds)
            if self.building and self.current is not None:      # the running step's time so far
                seconds[self.current] = round(time.time() - self.began, 1)
            return {
                "exe": self.exe, "exists": built_at is not None, "built_at": built_at, "running": self.building,
                "steps": [{"id": s[0], "name": s[1], "status": st, "seconds": sec}
                          for s, st, sec in zip(STEPS, statuses, seconds)],
                "current": self.current, "percent": percent, "log": list(self.log)[-60:], "error": self.error,
                "elapsed": end - self.started if self.started and end else None, "log_path": self.build_log,
            }

    def state(self) -> dict:
        disc = self.disc()
        settings = self.settings_object()
        texture_dir = self.texture_dir(settings["values"])
        files = self.texture_files(texture_dir)
        build = self.build_object(disc)
        return {
            "mode": "release" if self.release else "dev",
            "game": {"title": self.game.get("title", self.target), "version": self.installed_version or self.game.get("version", ""),
                     "executable": self.game["executable"], "codename": "PHOBOS"},
            "platform": PLATFORM,
            "disc": disc,
            "build": build,
            "settings": settings,
            "catalog": self.catalog,
            "texture_pack": {"dir": texture_dir, "exists": os.path.isdir(texture_dir), "files": files},
            "update": self.update_object(),
            "game_running": self.game_running,
            "ready": build["exists"] and disc["status"] == "verified" and not build["running"] and not self.game_running,
        }

    # -- GitHub updates

    @staticmethod
    def _managed_by_recomplauncher() -> bool:
        val = os.environ.get("RECOMPLAUNCHER", "").strip()
        return bool(val) and val != "0"

    def _can_install_update(self) -> tuple:
        if self._managed_by_recomplauncher():
            return False, "RecompLauncher keeps this up to date."
        if not self.release:
            return False, "Source checkout: pull/rebuild from git, or use OPEN RELEASE."
        if PLATFORM not in ("windows", "linux"):
            return False, "Automatic install isn't supported on this platform."
        target_dir = os.path.dirname(self.exe)
        existing = target_dir
        while existing and not os.path.isdir(existing) and os.path.dirname(existing) != existing:
            existing = os.path.dirname(existing)
        if not existing or not os.access(existing, os.W_OK):
            return False, "The install folder isn't writable (%s)." % target_dir
        return True, None

    def update_check_enabled(self) -> bool:
        if self._managed_by_recomplauncher():
            return False
        val = read_settings(self.settings_path).get("update_check", "on").lower()
        return val in ("on", "1", "true", "yes")

    def maybe_auto_check_update(self) -> None:
        if self._managed_by_recomplauncher():
            return
        if self.release_github and self.update_check_enabled():
            try:
                self.check_update()
            except ApiError:
                pass

    def update_object(self) -> dict:
        with self.lock:
            can_install, block_reason = self._can_install_update()
            rel = self._latest_release
            default_url = ("https://github.com/%s/releases" % self.release_github) if self.release_github else ""
            return {
                "repo": self.release_github,
                "release_name": self.release_name,
                "package_label": package_label(PLATFORM, self.is_appimage),
                "current_version": self.installed_version,
                "status": self.update_status,
                "busy": self.update_busy,
                "can_install": can_install and bool(rel and rel.get("download_url")),
                "install_block_reason": block_reason,
                "latest_version": rel["version"] if rel else None,
                "tag": rel["tag"] if rel else None,
                "release_url": (rel["page_url"] if rel and rel.get("page_url") else default_url),
                "asset_name": rel["asset_name"] if rel else None,
                "asset_size": rel["size"] if rel else 0,
                "notes": list(rel["notes"]) if rel else [],
                "downloaded": self.update_downloaded,
                "total": self.update_total,
                "message": self.update_message,
                "error": self.update_error,
            }

    def check_update(self, body: dict = None) -> dict:
        if self._managed_by_recomplauncher():
            raise ApiError(409, "RecompLauncher keeps this up to date.")
        if not self.release_github:
            raise ApiError(400, "GitHub repository is not configured in game.json.")
        with self.lock:
            if self.update_busy:
                return {"update": self.update_object()}
            self.update_busy = True
            self.update_status = "checking"
            self.update_error = None
            self.update_message = "Checking GitHub for newer releases..."
        threading.Thread(target=self._run_update_check, daemon=True).start()
        return {"update": self.update_object()}

    def _run_update_check(self) -> None:
        url = "https://api.github.com/repos/%s/releases?per_page=20" % self.release_github
        ua = "%s/%s (Phobos Affogato Launcher)" % (self.target, self.installed_version or "0.0.0")
        token = os.environ.get("PS2HOST_GITHUB_TOKEN", "")
        try:
            raw = _github_get(url, ua, api_json=True, timeout=8.0, token=token)
            releases = json.loads(raw.decode("utf-8"))
            if not isinstance(releases, list):
                raise ValueError("GitHub returned an unexpected response.")
            picked = select_release(releases, self.installed_version, self.release_name,
                                    platform=PLATFORM, is_appimage=self.is_appimage)
        except Exception as exc:
            with self.lock:
                self.update_busy = False
                self.update_status = "error"
                self.update_error = str(exc)
                self.update_message = "Could not check GitHub: %s" % exc
            return
        with self.lock:
            self.update_busy = False
            self._latest_release = picked["release"]
            self.update_error = None
            if picked["release"] is None:
                self.update_status = "up_to_date"
                self.update_message = "No GitHub releases published yet."
            elif picked["update_available"]:
                self.update_status = "available"
                ver = picked["release"]["version"]
                if picked["release"].get("download_url"):
                    self.update_message = "v%s is available on GitHub." % ver
                else:
                    self.update_message = "v%s is available on GitHub (no automatic package for this platform)." % ver
            else:
                self.update_status = "up_to_date"
                self.update_message = "You are running the latest version (v%s)." % picked["current_version"]

    def install_update(self, body: dict = None) -> dict:
        with self.lock:
            if self.update_busy:
                raise ApiError(409, "An update operation is already running.")
            if self.game_running:
                raise ApiError(409, "Close the game before updating.")
            if self.building:
                raise ApiError(409, "Wait for the build to finish before updating.")
            can_install, reason = self._can_install_update()
            if not can_install:
                raise ApiError(409, reason or "Automatic install isn't available here.")
            rel = self._latest_release
            if not rel or self.update_status != "available":
                raise ApiError(409, "No newer release is ready to install.")
            if not rel.get("download_url"):
                raise ApiError(409, "This release has no package for your platform. Open it on GitHub instead.")
            self.update_cancel.clear()
            self.update_busy = True
            self.update_status = "downloading"
            self.update_downloaded = 0
            self.update_total = int(rel.get("size") or 0)
            self.update_error = None
            self.update_message = "Downloading v%s..." % rel["version"]
            rel_copy = dict(rel)
        threading.Thread(target=self._run_update_install, args=(rel_copy,), daemon=True).start()
        return {"update": self.update_object()}

    def _run_update_install(self, rel: dict) -> None:
        ua = "%s/%s (Phobos Affogato Launcher)" % (self.target, self.installed_version or "0.0.0")
        token = os.environ.get("PS2HOST_GITHUB_TOKEN", "")
        dl_url = rel["asset_api_url"] if (token and rel.get("asset_api_url")) else rel["download_url"]
        dest_dir = os.path.dirname(self.exe)
        stage_dir = None
        tmp_appimage = None
        try:
            os.makedirs(dest_dir, exist_ok=True)
            if self.is_appimage:
                tmp_appimage = os.path.join(dest_dir, "." + os.path.basename(self.exe) + ".update.tmp")
                download_path = tmp_appimage
            else:
                stage_dir = tempfile.mkdtemp(prefix=".update-stage-", dir=dest_dir)
                download_path = os.path.join(stage_dir, rel["asset_name"])

            hasher = hashlib.sha256()
            got = 0

            with open(download_path, "wb") as handle:
                def on_chunk(chunk: bytes, content_len: int):
                    nonlocal got
                    handle.write(chunk)
                    hasher.update(chunk)
                    got += len(chunk)
                    with self.lock:
                        self.update_downloaded = got
                        if content_len > 0:
                            self.update_total = content_len
                        total = self.update_total
                        if total > 0:
                            self.update_message = "Downloading v%s... %.1f / %.1f MB" % (
                                rel["version"], got / 1e6, total / 1e6)
                        else:
                            self.update_message = "Downloading v%s... %.1f MB" % (rel["version"], got / 1e6)

                _github_get(dl_url, ua, api_json=False, timeout=30.0, token=token,
                            cancel=self.update_cancel, on_chunk=on_chunk)

            if rel.get("size") and got != rel["size"]:
                raise RuntimeError("Downloaded size mismatch (%d of %d bytes)." % (got, rel["size"]))

            with self.lock:
                self.update_status = "verifying"
                self.update_message = "Verifying SHA-256 checksum..."

            actual_sha = hasher.hexdigest().lower()
            expected_sha = rel.get("sha256") or ""
            if not expected_sha and rel.get("checksums_url"):
                sums_url = rel["checksums_api"] if (token and rel.get("checksums_api")) else rel["checksums_url"]
                try:
                    sums_raw = _github_get(sums_url, ua, api_json=False, timeout=10.0,
                                           token=token, cancel=self.update_cancel)
                    expected_sha = parse_sha256sums(sums_raw.decode("utf-8", "replace"), rel["asset_name"])
                except Exception:
                    expected_sha = ""
            if expected_sha and actual_sha != expected_sha:
                raise RuntimeError("SHA-256 checksum mismatch. The download may be corrupted.")

            if self.is_appimage:
                with self.lock:
                    self.update_status = "installing"
                    self.update_message = "Replacing AppImage..."
                os.chmod(download_path, 0o755)
                os.replace(download_path, self.exe)
                tmp_appimage = None
            else:
                with self.lock:
                    self.update_status = "unpacking"
                    self.update_message = "Unpacking v%s..." % rel["version"]
                unpacked = os.path.join(stage_dir, "new")
                os.makedirs(unpacked, exist_ok=True)
                if rel["asset_name"].lower().endswith(".zip"):
                    with zipfile.ZipFile(download_path, "r") as zf:
                        for info in zf.infolist():
                            if not is_safe_archive_member(info.filename):
                                raise RuntimeError("Archive contains an unsafe path.")
                        zf.extractall(unpacked)
                else:
                    with tarfile.open(download_path, "r:gz") as tf:
                        for member in tf.getmembers():
                            if not is_safe_archive_member(member.name) or member.issym() or member.islnk():
                                raise RuntimeError("Archive contains an unsafe path or link.")
                        tf.extractall(unpacked)
                entries = os.listdir(unpacked)
                top = os.path.join(unpacked, entries[0]) if (len(entries) == 1 and
                                                             os.path.isdir(os.path.join(unpacked, entries[0]))) else unpacked
                bin_name = self.target + (".exe" if PLATFORM == "windows" else "")
                if not os.path.isfile(os.path.join(top, bin_name)):
                    raise RuntimeError("Downloaded archive does not contain %s." % bin_name)
                with self.lock:
                    self.update_status = "installing"
                    self.update_message = "Installing v%s..." % rel["version"]
                _install_tree_safe(top, dest_dir, platform=PLATFORM)

            with self.lock:
                self.installed_version = rel["version"]
                self.update_busy = False
                self.update_status = "installed"
                self.update_error = None
                self.update_message = "Updated to v%s. Ready for sortie." % rel["version"]
        except Exception as exc:
            cancelled = self.update_cancel.is_set()
            with self.lock:
                self.update_busy = False
                self.update_status = "available" if cancelled else "error"
                self.update_error = None if cancelled else str(exc)
                self.update_message = "Update download cancelled." if cancelled else ("Update failed: %s" % exc)
        finally:
            if stage_dir:
                shutil.rmtree(stage_dir, ignore_errors=True)
            if tmp_appimage and os.path.exists(tmp_appimage):
                try:
                    os.unlink(tmp_appimage)
                except OSError:
                    pass

    def cancel_update(self, body: dict = None) -> dict:
        self.update_cancel.set()
        return {"ok": True}

    def open_release(self, body: dict = None) -> dict:
        url = self.update_object().get("release_url", "")
        if not _is_https_url(url):
            raise ApiError(400, "No valid GitHub release URL is available.")
        webbrowser.open(url)
        return {"ok": True, "url": url}

    # -- the API's actions

    def set_disc(self, body: dict) -> dict:
        path = body.get("path")
        if not isinstance(path, str) or not path.strip():
            raise ApiError(400, "Give the path of a disc image.")
        path = os.path.abspath(os.path.expanduser(path.strip()))
        if any(c in path for c in "\r\n\0"):
            raise ApiError(400, "A path must be one line of text.")
        with self.lock:
            if self.game_running:
                raise ApiError(409, "Close the game before changing its disc.")
            self.chosen = path
            self.disc_cache.clear()     # (a pick checks again: a CHD's libchdr may be buildable now)
        disc = self.disc()              # (not under the lock: a first CHD builds libchdr, which takes a while)
        if disc["status"] == "verified":
            self._store({"disc": path})
        return {"disc": disc}

    def _store(self, changes: dict) -> dict:
        """Read-modify-write of the settings file; a None value removes its key."""
        with self.lock:
            if self.game_running:
                raise ApiError(409, "The game is running and keeps its own copy of the settings. Close it first.")
            disc = changes.get("disc")
            if disc and DISC_CODEC != "utf-8" and disc.encode(DISC_CODEC, "replace").decode(DISC_CODEC) != disc:
                raise ApiError(400, "The game can't open a disc image whose path has characters outside this PC's "
                                    "language setting. Move it to a folder with a plain name, like C:\\Games.")
            values = read_settings(self.settings_path)
            for key, value in changes.items():
                if value is None:
                    values.pop(key, None)
                else:
                    values[key] = value
            write_settings(self.settings_path, values)
            return self.settings_object()

    def set_setting(self, body: dict) -> dict:
        key, value = body.get("key"), body.get("value")
        validate(self.catalog, key, value)
        return {"settings": self._store({key: _trim(value) if value is not None else None})}

    def defaults(self, body: dict) -> dict:
        tab = next((t for t in self.catalog["tabs"] if t["id"] == body.get("tab")), None)
        if tab is None:
            raise ApiError(400, "There's no settings tab called %r." % (body.get("tab"),))
        # (rows shown on another screen - the texture pack's on MODS - keep their values)
        return {"settings": self._store({row["key"]: None for row in tab["rows"] if "screen" not in row})}

    def commands(self, disc: str) -> dict:
        tools = os.path.join(self.repo, "engine", "tools")
        py, game = sys.executable, self.game_dir
        lift_args = ([py, os.path.join(tools, "lift.py"), "--game", game, "--no-verify", "--emit"]
                     if not self.verify_lift and self.game.get("executable_sha256")
                     else [py, os.path.join(tools, "lift.py"), "--game", game, "--structure", "--emit", "--csv"])
        return {
            "extract": [py, os.path.join(tools, "isotool.py"), "extract", disc, self.game["executable"],
                        "-o", os.path.join(game, self.game.get("extracted", "extracted"))],
            "analyze": [py, os.path.join(tools, "analyze.py"), "--game", game],
            "names": [py, os.path.join(tools, "signatures.py"), "--game", game, "name"],
            "lift": lift_args,
            "compile": [py, os.path.join(tools, "port.py"), "--game", game, "build"],
        }

    def start_build(self, body: dict) -> dict:
        if self.release:
            raise ApiError(409, "This is a prebuilt release; building is not needed.")
        start = body.get("from", "start")
        if start not in ("start", "resume"):
            raise ApiError(400, "Start the build from \"start\" or \"resume\".")
        with self.lock:
            if self.building:
                raise ApiError(409, "A build is already running.")
            if self.game_running:
                raise ApiError(409, "Close the game before building.")
            disc = self.disc()
            if disc["status"] != "verified":
                raise ApiError(400, "Choose a verified disc image first.")
            self._stop_orphan()
            done = self._done(disc) if start == "resume" else []
            first = next((i for i, s in enumerate(STEPS) if s[0] not in done), 0)
            if first == 0:
                done = []
            self._save_done(disc, done)
            self.steps = ["done" if i < first else "waiting" for i in range(len(STEPS))]
            self.seconds = [None] * len(STEPS)
            self.log.clear()
            self.error = self.finished = None
            self.started = time.time()
            self.building, self.stopping = True, False
        threading.Thread(target=self._build, args=(first, disc, done), daemon=True).start()
        return {"ok": True}

    def _stop_orphan(self) -> None:
        """Stops a step an earlier launcher run left running (it was killed outright), before it races this build."""
        pid = read_pid(self.build_pid)
        if pid is None:
            return
        leader = process_exe(pid)
        if leader is not None:
            ours = same_file(leader, sys.executable)
        else:       # (its leader gone: a group still using its id can only be the leader's children)
            try:
                os.killpg(pid, 0)
                ours = PLATFORM == "linux"
            except (OSError, AttributeError):
                ours = False
        if ours:
            kill_tree(pid)
        write_pid(self.build_pid, None)

    def _line(self, text: str, log) -> None:
        self.log.append(text)
        log.write(text + "\n")
        log.flush()

    def _build(self, first: int, disc: dict, done: list) -> None:
        try:
            self._run_steps(first, disc, done)
        except Exception as exc:  # (never leave the launcher stuck "building")
            traceback.print_exc()
            with self.lock:
                self.error = "The build stopped on an error in the launcher: %s" % exc
                if self.current is not None:
                    self.steps[self.current] = "failed"
                self.building, self.current, self.finished = False, None, time.time()

    def _run_steps(self, first: int, disc: dict, done: list) -> None:
        os.makedirs(self.work, exist_ok=True)
        env = dict(os.environ, PYTHONUNBUFFERED="1", PYTHONIOENCODING="utf-8")
        commands = self.commands(disc["path"])
        with open(self.build_log, "a", encoding="utf-8", errors="backslashreplace") as log:
            self._line("=== %s: build from %s ===" % (time.strftime("%Y-%m-%d %H:%M:%S"), STEPS[first][1]), log)
            for i in range(first, len(STEPS)):
                step_id, name, _ = STEPS[i]
                with self.lock:
                    if self.stopping:      # (stopped between two steps)
                        self.steps[i] = "stopped"
                        break
                    self.current, self.steps[i] = i, "running"
                    began = self.began = time.time()
                why = None
                self._line("--- %s" % name, log)
                try:
                    if step_id == "disc":
                        checked = check_disc(disc["path"], self.game["executable"],
                                             self.game.get("executable_sha256"))
                        self._line(checked["message"], log)
                        code = 0 if checked["status"] == "verified" else 1
                        why = None if code == 0 else checked["message"]
                    else:
                        self._line("$ " + subprocess.list2cmdline(commands[step_id]), log)
                        proc = subprocess.Popen(commands[step_id], cwd=self.repo, env=env, stdin=subprocess.DEVNULL,
                                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                                encoding="utf-8", errors="replace", **group_flags())
                        with self.lock:
                            self.proc = proc
                            write_pid(self.build_pid, proc.pid)
                            if self.stopping:
                                kill_tree(proc.pid)
                        with proc.stdout:
                            for line in proc.stdout:
                                self._line(line.rstrip("\n"), log)
                        code = proc.wait()
                        write_pid(self.build_pid, None)
                except OSError as exc:
                    self._line(str(exc), log)
                    code = -1
                with self.lock:
                    self.proc = None
                    self.seconds[i] = round(time.time() - began, 1)
                    if self.stopping:
                        self.steps[i] = "stopped"
                        self._line("--- stopped", log)
                        break
                    if code != 0:
                        self.steps[i] = "failed"
                        self.error = why or "%s failed (exit code %s). The log's last lines say why." % (name, code)
                        self._line("--- " + self.error, log)
                        break
                    self.steps[i] = "done"
                    done.append(step_id)
                    self._save_done(disc, done)
            with self.lock:
                if self.steps[-1] == "done":
                    self._line("=== built %s ===" % self.exe, log)
                self.building = False
                self.current = None
                self.finished = time.time()

    def stop_build(self, body: dict = None) -> dict:
        with self.lock:
            if not self.building:
                raise ApiError(409, "No build is running.")
            self.stopping = True
            if self.proc is not None:
                kill_tree(self.proc.pid)
        return {"ok": True}

    def play(self, body: dict = None) -> dict:
        with self.lock:
            state = self.state()
            if not state["ready"]:
                why = ("The game is already running." if state["game_running"] else
                       "A build is running." if state["build"]["running"] else
                       "Build the port first." if not state["build"]["exists"] else
                       "Choose a verified disc image first.")
                raise ApiError(409, why)
            if state["settings"]["values"].get("disc") != state["disc"]["path"]:
                self._store({"disc": state["disc"]["path"]})
            if PLATFORM == "windows":
                flags = {"creationflags": subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP}
            else:
                flags = {"start_new_session": True}
            # No arguments: the game's own player start (main.cpp PlayArguments) reads pc_settings.ini.
            # PS2HOST_NO_LAUNCHER=1 skips ac2's built-in Affogato window since the user already launched from here.
            env = dict(os.environ, PS2HOST_NO_LAUNCHER="1")
            self.game_proc = subprocess.Popen([self.exe], cwd=os.path.dirname(self.exe), env=env,
                                              stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                              stderr=subprocess.DEVNULL, **flags)
            write_pid(self.game_pid, self.game_proc.pid)
        return {"ok": True}

    def open(self, body: dict) -> dict:
        what = body.get("what")
        if what == "settings_folder" or what == "texture_pack":
            path = self.folder if what == "settings_folder" else self.texture_dir(read_settings(self.settings_path))
            os.makedirs(path, exist_ok=True)
        elif what == "log" or what == "build_log":
            path = os.path.join(self.folder, self.target + ".log") if what == "log" else self.build_log
            if not os.path.exists(path):
                raise ApiError(404, "There's no log there yet.")
        else:
            raise ApiError(400, "The launcher can open the settings folder, the texture pack folder or a log.")
        open_with_os(path)
        return {"ok": True}

    def browse(self, body: dict = None) -> dict:
        return {"path": pick_file("Choose your %s disc image" % self.game.get("title", "game"))}


# ------------------------------------------------------------------ HTTP

ROUTES = {
    ("GET", "/api/state"): lambda launcher, body: launcher.state(),
    ("POST", "/api/disc"): Launcher.set_disc,
    ("POST", "/api/disc/browse"): Launcher.browse,
    ("POST", "/api/build"): Launcher.start_build,
    ("POST", "/api/build/stop"): Launcher.stop_build,
    ("POST", "/api/settings"): Launcher.set_setting,
    ("POST", "/api/settings/defaults"): Launcher.defaults,
    ("POST", "/api/play"): Launcher.play,
    ("POST", "/api/open"): Launcher.open,
    ("POST", "/api/update/check"): Launcher.check_update,
    ("POST", "/api/update/install"): Launcher.install_update,
    ("POST", "/api/update/cancel"): Launcher.cancel_update,
    ("POST", "/api/update/open"): Launcher.open_release,
    ("POST", "/api/exit"): lambda launcher, body: {"ok": True},
}


class Handler(http.server.BaseHTTPRequestHandler):
    server_version = "Affogato"
    timeout = 30            # (a request that never finishes sending its body)

    def log_message(self, format, *args):  # noqa: A002 (quiet: the console is the player's)
        pass

    def do_GET(self):
        self.handle_request("GET")

    def do_POST(self):
        self.handle_request("POST")

    def send(self, status: int, data: bytes, content_type: str) -> None:
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)

    def send_json(self, status: int, payload: dict) -> None:
        self.send(status, json.dumps(payload).encode("utf-8"), "application/json")

    def handle_request(self, method: str) -> None:
        server = self.server
        port = server.server_address[1]
        # (DNS rebinding: another site's name pointed at 127.0.0.1 sends its own Host)
        if self.headers.get("Host", "") not in ("127.0.0.1:%d" % port, "localhost:%d" % port):
            return self.send_json(403, {"error": "This launcher only answers on localhost."})
        path = self.path.split("?", 1)[0]
        if path.startswith("/api/"):
            token = self.headers.get("X-Affogato-Token", "").encode("utf-8", "surrogateescape")
            if not hmac.compare_digest(token, server.token.encode()):
                return self.send_json(403, {"error": "Missing or wrong launcher token."})
            route = ROUTES.get((method, path))
            if route is None:
                return self.send_json(404, {"error": "There's no such API call."})
            try:
                body = self.read_body() if method == "POST" else {}
                payload = route(server.launcher, body)
                self.send_json(200, payload)
            except ApiError as exc:
                return self.send_json(exc.status, {"error": exc.message})
            except Exception:
                traceback.print_exc()
                return self.send_json(500, {"error": "The launcher hit an error. Its console says more."})
            if path == "/api/exit":
                server.exit.set()
                threading.Thread(target=server.shutdown, daemon=True).start()
            return None
        static = server.static.get(path) if method == "GET" else None
        if static is None:
            return self.send_json(404, {"error": "Not found."})
        file, content_type = static
        try:
            with open(file, "rb") as handle:
                data = handle.read()
        except OSError:
            return self.send_json(404, {"error": "Not found."})
        if content_type.startswith("text/html"):
            data = data.replace(b"{{TOKEN}}", server.token.encode())
        return self.send(200, data, content_type)

    def read_body(self) -> dict:
        try:
            length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            raise ApiError(400, "Bad Content-Length.")
        if length < 0 or length > MAX_BODY:
            raise ApiError(413, "The request is too large.")
        try:
            body = json.loads(self.rfile.read(length) or b"{}")
        except (ValueError, RecursionError):
            raise ApiError(400, "The request isn't valid JSON.")
        if not isinstance(body, dict):
            raise ApiError(400, "The request must be a JSON object.")
        return body


def make_server(launcher: Launcher, port: int = 0) -> http.server.ThreadingHTTPServer:
    server = http.server.ThreadingHTTPServer(("127.0.0.1", port), Handler)
    server.daemon_threads = True
    server.launcher = launcher
    server.token = secrets.token_urlsafe(24)
    server.exit = threading.Event()
    index = (os.path.join(launcher.ui, "index.html"), "text/html; charset=utf-8")
    server.static = {"/": index, "/index.html": index,
                     "/patch.png": (os.path.join(launcher.repo, "docs", "brand", "patch",
                                                 "nest-program-phobos-patch-256.png"), "image/png"),
                     "/icon.png": (os.path.join(launcher.repo, "assets", "icon.png"), "image/png")}
    server.static.update({"/fonts/" + f: (os.path.join(launcher.ui, "fonts", f), "font/woff2") for f in FONTS})
    return server


def find_browser():
    """A Chromium-family browser (for its --app window), or None."""
    for name in ("chromium", "chromium-browser", "google-chrome", "google-chrome-stable", "brave", "brave-browser",
                 "microsoft-edge", "microsoft-edge-stable", "msedge"):
        found = shutil.which(name)
        if found:
            return found
    if PLATFORM == "windows":
        for root in filter(None, (os.environ.get("ProgramFiles(x86)"), os.environ.get("ProgramFiles"),
                                  os.environ.get("LOCALAPPDATA"))):
            for relative in (r"Microsoft\Edge\Application\msedge.exe", r"Google\Chrome\Application\chrome.exe",
                             r"BraveSoftware\Brave-Browser\Application\brave.exe"):
                if os.path.exists(os.path.join(root, relative)):
                    return os.path.join(root, relative)
    return None


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--game", default=os.path.join(REPO, "games", "ac2"), help="the game's directory")
    parser.add_argument("--exe", default=None, help="path to the prebuilt or built game executable")
    parser.add_argument("--release", action="store_true",
                        help="run in release mode (prebuilt binary: disc setup, settings and launch only)")
    parser.add_argument("--verify", action="store_true",
                        help="run full differential verification and structuring during lift.py")
    parser.add_argument("--port", type=int, default=0, help="the port to listen on (0: any free one)")
    parser.add_argument("--no-window", action="store_true", help="don't open a browser window")
    parser.add_argument("--no-update-check", action="store_true", help="skip automatic GitHub update check on startup")
    args = parser.parse_args(argv)
    launcher = Launcher(game_dir=args.game, exe=args.exe,
                        release=True if args.release else None, verify_lift=args.verify)
    if not args.no_update_check:
        launcher.maybe_auto_check_update()
    server = make_server(launcher, args.port)
    url = "http://127.0.0.1:%d/" % server.server_address[1]
    print("Affogato Launcher: %s" % url, flush=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    browser = None if args.no_window else find_browser()

    def leave(signum, frame):       # (a closed terminal or a kill: the finally below still stops the build)
        raise SystemExit(128 + signum)

    for name in ("SIGTERM", "SIGHUP", "SIGBREAK"):
        if hasattr(signal, name):
            signal.signal(getattr(signal, name), leave)
    try:
        if browser:
            subprocess.run([browser, "--app=" + url, "--window-size=1280,720", "--no-first-run",
                            "--no-default-browser-check",
                            "--user-data-dir=" + os.path.join(launcher.work, "profile")])
        else:
            if not args.no_window:
                webbrowser.open(url)
            while not server.exit.wait(0.5):
                pass
    except KeyboardInterrupt:
        pass
    finally:
        with launcher.lock:
            if launcher.building:
                launcher.stop_build()
        server.shutdown()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
