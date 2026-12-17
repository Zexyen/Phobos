"""Unit tests for scripts/release.py."""

from __future__ import annotations

import hashlib
import json
import os
import stat
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

SCRIPTS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPTS_DIR))

import release  # noqa: E402


class TestReleaseHelpers(unittest.TestCase):
    def test_format_duration(self):
        self.assertEqual(release.format_duration(9), "9s")
        self.assertEqual(release.format_duration(125), "2m 05s")
        self.assertEqual(release.format_duration(3661), "1h 01m 01s")

    def test_parse_targets(self):
        parser = release.build_parser()
        args = parser.parse_args(["build"])
        self.assertEqual(release.parse_targets(args), {"linux", "windows"})

        args = parser.parse_args(["build", "--linux-only"])
        self.assertEqual(release.parse_targets(args), {"linux"})

        args = parser.parse_args(["build", "--windows-only"])
        self.assertEqual(release.parse_targets(args), {"windows"})

        args = parser.parse_args(["build", "--linux-only", "--windows-only"])
        with self.assertRaises(SystemExit):
            release.parse_targets(args)

        args = parser.parse_args(["build", "--targets", "macos"])
        with self.assertRaises(SystemExit):
            release.parse_targets(args)

    def test_write_checksums_includes_only_release_archives(self):
        with tempfile.TemporaryDirectory() as tmp:
            rel = Path(tmp)
            (rel / "AC2-PC-0.1.1-windows-x64.zip").write_bytes(b"zip-bytes")
            (rel / "AC2-PC-0.1.1-linux-x64.tar.gz").write_bytes(b"tar-bytes")
            (rel / "AC2-PC-0.1.1-linux-x64.AppImage").write_bytes(b"app-bytes")
            (rel / "notes.txt").write_text("ignore me\n", encoding="utf-8")

            out = release.write_checksums(rel)
            lines = out.read_text(encoding="utf-8").splitlines()
            self.assertEqual(len(lines), 3)
            self.assertIn("AC2-PC-0.1.1-linux-x64.AppImage", lines[0])
            self.assertIn("AC2-PC-0.1.1-linux-x64.tar.gz", lines[1])
            self.assertIn("AC2-PC-0.1.1-windows-x64.zip", lines[2])
            expected_zip_sha = hashlib.sha256(b"zip-bytes").hexdigest()
            self.assertTrue(lines[2].startswith(expected_zip_sha + "  "))

    def test_stage_verifies_sha256_and_copies_elf_and_vu(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            elf = tmp_path / "SLUS_200.14"
            elf.write_bytes(b"fake-ps2-elf")
            sha = hashlib.sha256(b"fake-ps2-elf").hexdigest()
            vu = tmp_path / "vu_programs.txt"
            vu.write_text("# vu\n", encoding="utf-8")
            assets_dir = tmp_path / "assets"

            parser = release.build_parser()
            args = parser.parse_args([
                "stage", "--assets-dir", str(assets_dir),
                "--from", str(elf), "--vu-manifest", str(vu),
            ])
            with mock.patch.object(release, "load_game_meta", return_value={"executable_sha256": sha}):
                rc = release.cmd_stage(args)
            self.assertEqual(rc, 0)
            self.assertTrue((assets_dir / "SLUS_200.14").is_file())
            self.assertTrue((assets_dir / "vu_programs.txt").is_file())

            # Mismatched SHA must be rejected
            with mock.patch.object(release, "load_game_meta", return_value={"executable_sha256": "0" * 64}):
                with self.assertRaises(SystemExit) as caught:
                    release.cmd_stage(args)
            self.assertIn("SHA-256 mismatch", str(caught.exception))

    @unittest.skipIf(sys.platform == "win32", "POSIX executable stub test")
    def test_verify_appimage_checks_required_layout(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            fake = tmp_path / "AC2-PC-0.1.1-linux-x64.AppImage"
            fake.write_text(
                "#!/bin/sh\n"
                "set -e\n"
                '[ "$1" = "--appimage-extract" ]\n'
                '[ "$APPIMAGE_EXTRACT_AND_RUN" = "1" ]\n'
                "mkdir -p squashfs-root/usr/bin squashfs-root/usr/share/doc/ac2\n"
                "for f in AppRun usr/bin/ac2 usr/bin/ac2-sse4; do\n"
                '  printf "#!/bin/sh\\n" > "squashfs-root/$f"\n'
                '  chmod +x "squashfs-root/$f"\n'
                "done\n"
                "for f in ac2.desktop ac2.png recomplauncher.json usr/share/doc/ac2/README.txt usr/share/doc/ac2/THIRD-PARTY-NOTICES.txt; do\n"
                '  printf "ok\\n" > "squashfs-root/$f"\n'
                "done\n",
                encoding="utf-8",
            )
            fake.chmod(fake.stat().st_mode | stat.S_IXUSR)
            release.verify_appimage(fake)

            # Remove one required file from stub -> should fail
            bad = tmp_path / "bad.AppImage"
            bad.write_text("#!/bin/sh\nmkdir -p squashfs-root\n", encoding="utf-8")
            bad.chmod(bad.stat().st_mode | stat.S_IXUSR)
            with self.assertRaises(SystemExit) as caught:
                release.verify_appimage(bad)
            self.assertIn("AppImage missing executable", str(caught.exception))

    def test_build_publish_guardrails_and_dry_run(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            elf = tmp_path / "SLUS_200.14"
            elf.write_bytes(b"elf")
            meta = {"version": "0.1.1", "executable_sha256": hashlib.sha256(b"elf").hexdigest()}

            parser = release.build_parser()
            # Refuses --publish on dirty tree
            args_dirty = parser.parse_args(["build", "--publish", "--dry-run", "--assets-dir", str(tmp_path)])
            with mock.patch.object(release, "load_game_meta", return_value=meta), \
                 mock.patch.object(release, "git_is_dirty", return_value=[" M games/ac2/game.json"]):
                with self.assertRaises(SystemExit) as caught:
                    release.cmd_build(args_dirty)
            self.assertIn("uncommitted changes", str(caught.exception))

            # Refuses --publish with --no-verify
            args_unverified = parser.parse_args(["build", "--publish", "--no-verify", "--dry-run", "--assets-dir", str(tmp_path)])
            with mock.patch.object(release, "load_game_meta", return_value=meta), \
                 mock.patch.object(release, "git_is_dirty", return_value=[]):
                with self.assertRaises(SystemExit) as caught:
                    release.cmd_build(args_unverified)
            self.assertIn("refusing to --publish", str(caught.exception))

            # Dry run succeeds cleanly and invokes expected steps
            args_dry = parser.parse_args([
                "build", "--dry-run", "--assets-dir", str(tmp_path), "--jobs", "8", "--lto-jobs", "4",
            ])
            recorded_cmds: list[list[str]] = []

            def fake_run(cmd, **kw):
                recorded_cmds.append(cmd)

            with mock.patch.object(release, "load_game_meta", return_value=meta), \
                 mock.patch.object(release, "run_cmd", side_effect=fake_run), \
                 mock.patch("shutil.which", return_value="/usr/bin/cargo"):
                rc = release.cmd_build(args_dry)
            self.assertEqual(rc, 0)
            joined = [" ".join(c) for c in recorded_cmds]
            self.assertTrue(any("analyze.py" in c for c in joined))
            self.assertTrue(any("lift.py" in c and "--structure" in c for c in joined))
            self.assertTrue(any("linux.py" in c and "--sse4" in c and "--lto-jobs 4" in c for c in joined))
            self.assertTrue(any("win_cross.py" in c and "--sse4" in c and "--lto-jobs 4" in c for c in joined))


if __name__ == "__main__":
    unittest.main()
