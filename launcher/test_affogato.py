"""Self-checks for the Affogato Launcher's backend (no network, no real build).

    python -m unittest discover -s launcher
    python launcher/test_affogato.py
"""

from __future__ import annotations

import http.client
import json
import os
import shutil
import subprocess
import sys
import tempfile
import textwrap
import threading
import time
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import affogato  # noqa: E402

REAL_ISO = "/home/kalvarez/.t3/projects/ac2recomp/Armored Core 2 (USA).iso"
REAL_SHA256 = "5d0d74f418a60c3e71b8ab082a63935c10ad06efe5a4f9328105229ff0f7a50e"
VERIFIED = {"path": None, "status": "verified", "size": 1, "boot": "SLUS_200.14", "region": "NTSC-U", "sha256": None, "message": ""}


def make_launcher(root: str) -> affogato.Launcher:
    """A launcher over a temporary game folder: its own game.json, exe path and UI."""
    game = os.path.join(root, "games", "ac2")
    os.makedirs(game)
    with open(os.path.join(game, "game.json"), "w") as handle:
        json.dump({"title": "Armored Core 2", "version": "0.0.1-dev", "iso": "missing.iso",
                   "executable": "SLUS_200.14"}, handle)
    launcher = affogato.Launcher(repo=affogato.REPO, game_dir=game, exe=os.path.join(root, "bin", "ac2"))
    launcher.ui = os.path.join(root, "ui")
    os.makedirs(launcher.ui)
    with open(os.path.join(launcher.ui, "index.html"), "w") as handle:
        handle.write('<meta name="affogato-token" content="{{TOKEN}}">')
    return launcher


class Ini(unittest.TestCase):
    def test_parse_like_the_engine(self):
        data = ("\ufeffresolution = 2x \r\n# a comment=1\n\nno equals here\n  vsync\t=on\r\n"
                "=empty key\nbind.keyboard.game.cross=LEFT SHIFT\n").encode("utf-8")
        self.assertEqual(affogato.parse_ini(data),
                         {"resolution": "2x", "vsync": "on", "bind.keyboard.game.cross": "LEFT SHIFT"})

    def test_format_sorted_with_header(self):
        text = affogato.format_ini({"vsync": "on", "Zed": "1", "aspect": "4:3"}).decode()
        self.assertEqual(text, affogato.HEADER + "Zed=1\naspect=4:3\nvsync=on\n")

    def test_windows_writes_crlf_like_a_text_mode_ofstream(self):
        data = affogato.format_ini({"vsync": "on", "aspect": "4:3"}, platform="windows")
        self.assertEqual(data, affogato.HEADER.replace("\n", "\r\n").encode() + b"aspect=4:3\r\nvsync=on\r\n")
        self.assertEqual(affogato.parse_ini(data), {"vsync": "on", "aspect": "4:3"})

    def test_windows_disc_path_in_the_ansi_code_page(self):
        with mock.patch.object(affogato, "DISC_CODEC", "cp1252"), tempfile.TemporaryDirectory() as root:
            launcher = make_launcher(root)
            launcher._store({"disc": "C:\\Users\\José\\ac2.iso", "texture_pack_dir": "D:\\Área"})
            with open(launcher.settings_path, "rb") as handle:
                data = handle.read()
            self.assertIn(b"disc=C:\\Users\\Jos\xe9\\ac2.iso", data)        # what fopen/GetFileAttributesA open
            self.assertIn("texture_pack_dir=D:\\Área".encode("utf-8"), data)     # fs::u8path's
            self.assertEqual(launcher.settings_object()["values"]["disc"], "C:\\Users\\José\\ac2.iso")
            with self.assertRaises(affogato.ApiError) as caught:
                launcher._store({"disc": "C:\\ディスク\\ac2.iso"})
            self.assertEqual(caught.exception.status, 400)

    def test_round_trip_keeps_unknown_keys_and_bytes(self):
        with tempfile.TemporaryDirectory() as root:
            launcher = make_launcher(root)
            path = launcher.settings_path
            os.makedirs(os.path.dirname(path))
            with open(path, "wb") as handle:     # a Windows ANSI path: not UTF-8, kept byte for byte
                handle.write(b"\xef\xbb\xbfhud.000001.000002.x=0.5\n# note\ndisc=C:\\Jeux\\caf\xe9.iso\n")
            launcher.set_setting({"key": "vsync", "value": "on"})
            with open(path, "rb") as handle:
                self.assertEqual(handle.read(), affogato.HEADER.encode() +
                                 b"disc=C:\\Jeux\\caf\xe9.iso\nhud.000001.000002.x=0.5\nvsync=on\n")
            launcher.set_setting({"key": "vsync", "value": None})
            self.assertNotIn("vsync", affogato.read_settings(path))
            self.assertEqual([n for n in os.listdir(os.path.dirname(path))], ["pc_settings.ini"])


class Validation(unittest.TestCase):
    catalog = json.load(open(os.path.join(affogato.HERE, "settings.json")))

    def bad(self, key, value):
        with self.assertRaises(affogato.ApiError) as caught:
            affogato.validate(self.catalog, key, value)
        self.assertEqual(caught.exception.status, 400)

    def test_rules(self):
        ok = affogato.validate
        ok(self.catalog, "resolution", "2x")
        for rate in ("60", "120", "144", "display", "unlocked"):
            ok(self.catalog, "frame_rate", rate)
        self.bad("frame_rate", "999")
        ok(self.catalog, "master_volume", "35")
        ok(self.catalog, "controller_layout", "classic")
        ok(self.catalog, "controller_layout", "classic_analog")
        ok(self.catalog, "controller_layout", "modern")
        ok(self.catalog, "controller_layout", "nexus")
        self.bad("controller_layout", "dualshock")
        ok(self.catalog, "mouse_look", "on")
        ok(self.catalog, "mouse_sensitivity", "120")
        ok(self.catalog, "invert_mouse_y", "on")
        ok(self.catalog, "button_prompts", "auto")
        ok(self.catalog, "button_prompts", "playstation")
        ok(self.catalog, "button_prompts", "xbox")
        ok(self.catalog, "button_prompts", "switch")
        ok(self.catalog, "button_prompts", "keyboard")
        ok(self.catalog, "bind.keyboard.play.up", "W")
        ok(self.catalog, "bind.keyboard.play.cross", "SPACE")
        ok(self.catalog, "bind.keyboard.play.r1", "X")
        ok(self.catalog, "bind.keyboard.game.cross", "LEFT SHIFT")
        ok(self.catalog, "bind.keyboard.game.l3", "NONE")
        ok(self.catalog, "texture_pack_dir", "/any/where")
        ok(self.catalog, "hd_textures", "on")
        ok(self.catalog, "hd_textures", "off")
        ok(self.catalog, "hd_texture_scale", "2x")
        ok(self.catalog, "hd_texture_scale", "4x")
        ok(self.catalog, "hd_fonts", "on")
        ok(self.catalog, "hd_fonts", "off")
        ok(self.catalog, "hdr", "off")
        ok(self.catalog, "hdr", "on")
        ok(self.catalog, "hdr_peak_nits", "400")
        ok(self.catalog, "hdr_peak_nits", "1000")
        ok(self.catalog, "hdr_peak_nits", "2000")
        ok(self.catalog, "hdr_paper_white", "100")
        ok(self.catalog, "hdr_paper_white", "200")
        ok(self.catalog, "hdr_paper_white", "400")
        ok(self.catalog, "update_check", "on")
        ok(self.catalog, "update_check", "off")
        self.bad("update_check", "always")
        self.bad("renderer", "vulkan")
        self.bad("fast_loading", "off")
        self.bad("vu_fast", "off")
        self.bad("native_video", "off")
        ok(self.catalog, "resolution", None)
        self.bad("nonsense", "1")
        self.bad(None, "1")
        self.bad("resolution", "7x")
        self.bad("hd_textures", "maybe")
        self.bad("hd_texture_scale", "8x")
        self.bad("hd_fonts", "maybe")
        self.bad("hdr", "auto")
        self.bad("hdr_peak_nits", "300")
        self.bad("hdr_peak_nits", "1050")
        self.bad("hdr_peak_nits", "2500")
        self.bad("hdr_paper_white", "75")
        self.bad("hdr_paper_white", "210")
        self.bad("hdr_paper_white", "500")
        self.bad("resolution", 2)
        self.bad("master_volume", "105")
        self.bad("master_volume", "33")
        self.bad("master_volume", "fifty")
        self.bad("mouse_sensitivity", "5")
        self.bad("mouse_sensitivity", "250")
        self.bad("mouse_sensitivity", "15")
        self.bad("button_prompts", "gamecube")
        self.bad("bind.keyboard.play.up", "F9")
        self.bad("bind.keyboard.play.r1", "F9")
        self.bad("bind.keyboard.game.cross", "F9")
        self.bad("texture_pack_dir", "two\nlines")
        self.bad("master_volume", "\u0668\u0660")          # (Arabic-Indic 80: the engine's atoi reads 0)

    def test_catalog_shape(self):
        titles = [t["title"] for t in self.catalog["tabs"]]
        self.assertEqual(titles, ["DISPLAY", "GRAPHICS", "AUDIO", "CONTROLS", "KEYBOARD", "SYSTEM"])
        for tab in self.catalog["tabs"]:
            for row in tab["rows"]:
                if row["kind"] == "choice":
                    self.assertIn(row["default"], row["values"], row["key"])
                    self.assertEqual(len(row["values"]), len(row["labels"]), row["key"])
                if row["kind"] == "key":
                    self.assertTrue(row["default"] == "NONE" or row["default"] in self.catalog["key_names"].values())
        for platform in ("linux", "windows"):
            rows = affogato.catalog_rows(self.catalog, platform)
            for removed in ("renderer", "fast_loading", "vu_fast", "native_video"):
                self.assertNotIn(removed, rows)

    def test_defaults_resets_a_tab_but_not_the_mods_rows(self):
        with tempfile.TemporaryDirectory() as root:
            launcher = make_launcher(root)
            for key, value in (("antialiasing", "smaa"), ("hd_textures", "off"), ("hd_texture_scale", "2x"),
                               ("hd_fonts", "off"), ("texture_pack_dir", "/p"), ("vsync", "on")):
                launcher.set_setting({"key": key, "value": value})
            values = launcher.defaults({"tab": "graphics"})["settings"]["values"]
            self.assertEqual(values, {"hd_textures": "off", "hd_texture_scale": "2x", "hd_fonts": "off",
                                      "texture_pack_dir": "/p", "vsync": "on"})
            with self.assertRaises(affogato.ApiError):
                launcher.defaults({"tab": "nope"})

    def test_texture_pack_dir_is_relative_to_the_games_working_directory(self):
        with tempfile.TemporaryDirectory() as root:
            launcher = make_launcher(root)
            exe_dir = os.path.dirname(launcher.exe)
            self.assertEqual(launcher.texture_dir({}), os.path.join(launcher.folder, "texture pack"))
            self.assertEqual(launcher.texture_dir({"texture_pack_dir": "packs/hd"}), os.path.join(exe_dir, "packs/hd"))
            self.assertEqual(launcher.texture_dir({"texture_pack_dir": "/abs/hd"}), "/abs/hd")


class Disc(unittest.TestCase):
    def test_missing_not_found_unreadable(self):
        self.assertEqual(affogato.check_disc(None, "SLUS_200.14")["status"], "missing")
        self.assertEqual(affogato.check_disc("/no/such/disc.iso", "SLUS_200.14")["status"], "not_found")
        with tempfile.NamedTemporaryFile(suffix=".iso") as handle:
            handle.write(os.urandom(64 * 1024))
            handle.flush()
            self.assertEqual(affogato.check_disc(handle.name, "SLUS_200.14")["status"], "unreadable")

    @unittest.skipUnless(os.path.exists(REAL_ISO), "the player's disc image isn't here")
    def test_real_disc(self):
        disc = affogato.check_disc(REAL_ISO, "SLUS_200.14", REAL_SHA256)
        self.assertEqual((disc["status"], disc["boot"], disc["region"], disc["sha256"]),
                         ("verified", "SLUS_200.14", "NTSC-U", REAL_SHA256))
        self.assertEqual(affogato.check_disc(REAL_ISO, "SLES_500.00")["status"], "wrong_disc")
        bad = affogato.check_disc(REAL_ISO, "SLUS_200.14", "0" * 64)
        self.assertEqual(bad["status"], "bad_hash")
        self.assertEqual(bad["sha256"], REAL_SHA256)
        self.assertIn("checksum doesn't match", bad["message"])


class Server(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.mkdtemp()
        self.launcher = make_launcher(self.root)
        self.server = affogato.make_server(self.launcher, 0)
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        if self.launcher.game_proc:
            self.launcher.game_proc.kill()
            self.launcher.game_proc.wait()
        shutil.rmtree(self.root)

    def request(self, method, path, body=None, token=True, host=None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        conn.putrequest(method, path, skip_host=True)
        conn.putheader("Host", host or "127.0.0.1:%d" % self.port)
        if token:
            conn.putheader("X-Affogato-Token", self.server.token if token is True else token)
        data = json.dumps(body).encode() if body is not None else b""
        if method == "POST":
            conn.putheader("Content-Type", "application/json")
            conn.putheader("Content-Length", str(len(data)))
        conn.endheaders(data)
        response = conn.getresponse()
        payload = response.read()
        conn.close()
        return response.status, payload

    def test_token_and_host(self):
        self.assertEqual(self.request("GET", "/api/state", token=False)[0], 403)
        self.assertEqual(self.request("GET", "/api/state", token="wrong")[0], 403)
        self.assertEqual(self.request("GET", "/api/state", host="evil.example:%d" % self.port)[0], 403)
        self.assertEqual(self.request("GET", "/", host="evil.example")[0], 403)
        self.assertEqual(self.request("POST", "/api/settings", {"key": "vsync", "value": "on"}, token=False)[0], 403)
        status, payload = self.request("GET", "/api/state", host="localhost:%d" % self.port)
        self.assertEqual(status, 200)
        state = json.loads(payload)
        self.assertEqual(state["mode"], "dev")
        self.assertEqual(state["disc"]["status"], "missing")
        self.assertFalse(state["ready"])
        self.assertEqual([s["id"] for s in state["build"]["steps"]],
                         ["disc", "extract", "analyze", "names", "lift", "compile"])

    def test_release_mode_disables_build(self):
        with tempfile.TemporaryDirectory() as root:
            launcher = make_launcher(root)
            rel = affogato.Launcher(repo=root, game_dir=launcher.game_dir, exe=launcher.exe)
            self.assertTrue(rel.release)
            self.assertEqual(rel.state()["mode"], "release")
            with self.assertRaises(affogato.ApiError) as caught:
                rel.start_build({"from": "start"})
            self.assertEqual(caught.exception.status, 409)

    def test_commands_skip_derive_and_use_fast_lift_when_hashed(self):
        with tempfile.TemporaryDirectory() as root:
            launcher = make_launcher(root)
            self.assertNotIn("derive", launcher.commands("/d.iso"))
            self.assertIn("--structure", launcher.commands("/d.iso")["lift"])
            launcher.game["executable_sha256"] = REAL_SHA256
            self.assertIn("--no-verify", launcher.commands("/d.iso")["lift"])
            self.assertNotIn("--structure", launcher.commands("/d.iso")["lift"])
            verified = affogato.Launcher(repo=affogato.REPO, game_dir=launcher.game_dir,
                                         exe=launcher.exe, verify_lift=True)
            verified.game["executable_sha256"] = REAL_SHA256
            self.assertIn("--structure", verified.commands("/d.iso")["lift"])

    def test_page_and_static_whitelist(self):
        status, page = self.request("GET", "/", token=False)
        self.assertEqual(status, 200)
        self.assertIn(self.server.token.encode(), page)
        self.assertNotIn(b"{{TOKEN}}", page)
        self.assertEqual(self.request("GET", "/patch.png", token=False)[0], 200)
        self.assertEqual(self.request("GET", "/icon.png", token=False)[0], 200)
        for path in ("/../launcher/affogato.py", "/fonts/x", "/launcher/affogato.py", "/fonts/../index.html",
                     "/%2e%2e/README.md", "/settings.json"):
            self.assertEqual(self.request("GET", path, token=False)[0], 404, path)

    def test_settings_api(self):
        status, payload = self.request("POST", "/api/settings", {"key": "msaa", "value": "4x"})
        self.assertEqual(status, 200)
        self.assertEqual(json.loads(payload)["settings"]["values"], {"msaa": "4x"})
        self.assertEqual(self.request("POST", "/api/settings", {"key": "msaa", "value": "16x"})[0], 400)
        self.assertEqual(self.request("POST", "/api/settings", ["not", "an", "object"])[0], 400)
        self.assertEqual(self.request("POST", "/api/disc", {"path": " "})[0], 400)
        self.assertEqual(self.request("POST", "/api/open", {"what": "/etc"})[0], 400)
        self.assertEqual(self.request("POST", "/api/play", {})[0], 409)

    @unittest.skipIf(affogato.PLATFORM == "windows", "the stub game is a POSIX script")
    def test_play_starts_the_exe_without_arguments(self):
        record = os.path.join(self.root, "record.json")
        exe = self.launcher.exe
        os.makedirs(os.path.dirname(exe))
        with open(exe, "w") as handle:
            handle.write(textwrap.dedent("""\
                #!%s
                import json, os, sys, time
                json.dump({"argv": sys.argv[1:], "cwd": os.getcwd(), "no_launcher": os.environ.get("PS2HOST_NO_LAUNCHER")}, open(%r, "w"))
                time.sleep(1.5)
                """ % (sys.executable, record)))
        os.chmod(exe, 0o755)
        disc = os.path.join(self.root, "disc.iso")
        open(disc, "w").close()
        self.launcher.disc = lambda: dict(VERIFIED, path=disc)
        status, payload = self.request("POST", "/api/play", {})
        self.assertEqual((status, payload), (200, b'{"ok": true}'))
        state = json.loads(self.request("GET", "/api/state")[1])
        self.assertTrue(state["game_running"] and state["settings"]["locked"])
        self.assertFalse(state["ready"])
        self.assertEqual(state["settings"]["values"]["disc"], disc)
        self.assertEqual(self.request("POST", "/api/settings", {"key": "vsync", "value": "on"})[0], 409)
        self.assertEqual(self.request("POST", "/api/build", {"from": "start"})[0], 409)
        for _ in range(100):
            if os.path.exists(record) and os.path.getsize(record):
                break
            time.sleep(0.05)
        with open(record) as handle:
            seen = json.load(handle)
        self.assertEqual(seen["argv"], [])
        self.assertEqual(seen["no_launcher"], "1")
        self.assertEqual(os.path.realpath(seen["cwd"]), os.path.realpath(os.path.dirname(exe)))
        self.launcher.game_proc.wait(10)
        self.assertFalse(json.loads(self.request("GET", "/api/state")[1])["game_running"])

    def test_deep_json_is_a_400(self):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        conn.request("POST", "/api/settings", "[" * 60000, {"Host": "127.0.0.1:%d" % self.port,
                                                           "X-Affogato-Token": self.server.token})
        self.assertEqual(conn.getresponse().status, 400)
        conn.close()

    @unittest.skipIf(affogato.PLATFORM != "linux", "reads /proc")
    def test_a_game_an_earlier_launcher_started_still_locks(self):
        game = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(30)"])
        self.addCleanup(game.wait)
        self.addCleanup(game.kill)
        affogato.write_pid(self.launcher.game_pid, game.pid)
        self.assertFalse(self.launcher.game_running)                    # (another program's pid)
        reopened = affogato.Launcher(repo=affogato.REPO, game_dir=self.launcher.game_dir, exe=sys.executable)
        self.assertTrue(reopened.game_running)
        with self.assertRaises(affogato.ApiError):
            reopened.set_setting({"key": "vsync", "value": "on"})
        game.kill()
        game.wait()
        self.assertFalse(reopened.game_running)

    def test_texture_files_counted_in_the_background(self):
        folder = os.path.join(self.root, "pack")
        os.makedirs(os.path.join(folder, "sub"))
        for name in ("a.png", "sub/b.DDS", "c.txt"):
            open(os.path.join(folder, name), "w").close()
        self.launcher.texture_files(folder)
        for _ in range(100):
            if not self.launcher.textures["busy"]:
                break
            time.sleep(0.02)
        self.assertEqual(self.launcher.texture_files(folder), 2)

    def test_exit(self):
        self.assertEqual(self.request("POST", "/api/exit", {}), (200, b'{"ok": true}'))
        self.assertTrue(self.server.exit.wait(5))

    def test_update_routes(self):
        # Default make_launcher has no release.github configured -> 400 on check/open, 200 on cancel
        self.assertEqual(self.request("POST", "/api/update/check", {})[0], 400)
        self.assertEqual(self.request("POST", "/api/update/open", {})[0], 400)
        self.assertEqual(self.request("POST", "/api/update/cancel", {}), (200, b'{"ok": true}'))
        state = json.loads(self.request("GET", "/api/state")[1])
        self.assertIn("update", state)
        self.assertEqual(state["update"]["status"], "idle")


class Pipeline(unittest.TestCase):
    """The runner with each tool replaced by a tiny command."""

    def setUp(self):
        patch = mock.patch.object(affogato, "check_disc", return_value=dict(VERIFIED, message="Verified."))
        patch.start()
        self.addCleanup(patch.stop)

    def run_build(self, launcher, commands, start="start"):
        launcher.commands = lambda disc: commands
        launcher.start_build({"from": start})
        for _ in range(200):
            if not launcher.building:
                break
            time.sleep(0.05)
        return launcher.build_object(launcher.disc())

    def test_done_then_resume_after_a_failure(self):
        with tempfile.TemporaryDirectory() as root:
            launcher = make_launcher(root)
            disc = os.path.join(root, "disc.iso")
            open(disc, "w").close()
            launcher.disc = lambda: dict(VERIFIED, path=disc)
            echo = [sys.executable, "-c", "print('step ran')"]
            fail = [sys.executable, "-c", "import sys; print('broken'); sys.exit(3)"]
            commands = {s[0]: echo for s in affogato.STEPS}
            build = self.run_build(launcher, dict(commands, lift=fail))
            self.assertEqual([s["status"] for s in build["steps"]],
                             ["done"] * 4 + ["failed", "waiting"])
            self.assertIn("exit code 3", build["error"])
            self.assertIn("broken", build["log"])
            build = self.run_build(launcher, commands, "resume")
            self.assertEqual([s["status"] for s in build["steps"]], ["done"] * 6)
            self.assertEqual(build["percent"], 100)
            self.assertEqual(build["steps"][0]["seconds"], None)        # (resumed past it)
            with open(launcher.build_log) as handle:
                self.assertIn("broken", handle.read())

    def test_stop_kills_the_step(self):
        with tempfile.TemporaryDirectory() as root:
            launcher = make_launcher(root)
            disc = os.path.join(root, "disc.iso")
            open(disc, "w").close()
            launcher.disc = lambda: dict(VERIFIED, path=disc)
            slow = [sys.executable, "-c", "import time; print('working', flush=True); time.sleep(60)"]
            launcher.commands = lambda d: {s[0]: slow for s in affogato.STEPS}
            launcher.start_build({"from": "start"})
            for _ in range(200):
                if launcher.proc is not None:
                    break
                time.sleep(0.05)
            time.sleep(0.2)
            self.assertGreater(launcher.build_object(launcher.disc())["steps"][1]["seconds"], 0)  # live timer
            started = time.time()
            launcher.stop_build()
            for _ in range(200):
                if not launcher.building:
                    break
                time.sleep(0.05)
            self.assertLess(time.time() - started, 5)
            statuses = [s["status"] for s in launcher.build_object(launcher.disc())["steps"]]
            self.assertEqual(statuses, ["done", "stopped"] + ["waiting"] * 4)

    @unittest.skipIf(affogato.PLATFORM != "linux", "process groups and /proc")
    def test_a_step_an_earlier_launcher_left_running_is_stopped(self):
        with tempfile.TemporaryDirectory() as root:
            launcher = make_launcher(root)
            disc = os.path.join(root, "disc.iso")
            open(disc, "w").close()
            launcher.disc = lambda: dict(VERIFIED, path=disc)
            # (the killed launcher's step: a python leader in its own session, with a child)
            orphan = subprocess.Popen([sys.executable, "-c", "import subprocess, sys, time; subprocess.Popen("
                                       "[sys.executable, '-c', 'import time; time.sleep(30)']); time.sleep(30)"],
                                      start_new_session=True)
            self.addCleanup(lambda: affogato.kill_tree(orphan.pid))
            time.sleep(0.3)
            affogato.write_pid(launcher.build_pid, orphan.pid)
            echo = [sys.executable, "-c", "print('step ran')"]
            self.run_build(launcher, {s[0]: echo for s in affogato.STEPS})
            self.assertIsNotNone(orphan.wait(5))
            with self.assertRaises(ProcessLookupError):
                for _ in range(50):                 # (the child too: its whole group)
                    os.killpg(orphan.pid, 0)
                    time.sleep(0.05)


class GitHubUpdater(unittest.TestCase):
    def test_compare_versions_semver_and_prerelease(self):
        cmp = affogato.compare_versions
        self.assertEqual(cmp("0.1-beta", "v0.1-beta"), 0)
        self.assertEqual(cmp("0.1", "0.1.0"), 0)
        self.assertLess(cmp("0.0.1-dev", "0.1-beta"), 0)
        self.assertLess(cmp("0.1-alpha", "0.1-beta"), 0)
        self.assertLess(cmp("0.1-beta", "0.1-beta.2"), 0)
        self.assertLess(cmp("0.1-beta.2", "0.1-beta.10"), 0)
        self.assertLess(cmp("0.1-beta", "0.1-rc.1"), 0)
        self.assertLess(cmp("0.1-beta", "0.1.0"), 0)
        self.assertLess(cmp("0.1-beta", "0.1"), 0)
        self.assertLess(cmp("0.1.0", "0.2-alpha"), 0)
        self.assertGreater(cmp("0.2-beta", "0.1-beta"), 0)

    def test_asset_matching_and_sha256sums_and_safety(self):
        self.assertEqual(affogato.expected_asset_name("AC2-PC", "v0.2-beta", "windows", False),
                         "AC2-PC-0.2-beta-windows-x64.zip")
        self.assertEqual(affogato.expected_asset_name("AC2-PC", "0.2-beta", "linux", False),
                         "AC2-PC-0.2-beta-linux-x64.tar.gz")
        self.assertEqual(affogato.expected_asset_name("AC2-PC", "0.2-beta", "linux", True),
                         "AC2-PC-0.2-beta-linux-x64.AppImage")
        sums = (
            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa  AC2-PC-0.2-beta-windows-x64.zip\n"
            "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB *./AC2-PC-0.2-beta-linux-x64.tar.gz\n"
        )
        self.assertEqual(affogato.parse_sha256sums(sums, "AC2-PC-0.2-beta-windows-x64.zip"), "a" * 64)
        self.assertEqual(affogato.parse_sha256sums(sums, "AC2-PC-0.2-beta-linux-x64.tar.gz"), "b" * 64)
        self.assertEqual(affogato.parse_sha256sums(sums, "missing.zip"), "")
        self.assertTrue(affogato.is_safe_archive_member("AC2-PC-0.2-beta/ac2"))
        self.assertFalse(affogato.is_safe_archive_member("../evil"))
        self.assertFalse(affogato.is_safe_archive_member("a/../../evil"))
        self.assertFalse(affogato.is_safe_archive_member("/etc/passwd"))
        self.assertFalse(affogato.is_safe_archive_member("C:\\Windows\\evil.dll"))

    def test_select_release_skips_drafts_and_picks_newest(self):
        releases = [
            {"tag_name": "v9.9.9", "draft": True, "assets": []},
            {
                "tag_name": "v0.2-beta",
                "draft": False,
                "prerelease": True,
                "html_url": "https://github.com/Zexyen/Phobos/releases/tag/v0.2-beta",
                "body": "### Highlights\n- Added updater\n- Faster VU1\n",
                "assets": [
                    {
                        "name": "AC2-PC-0.2-beta-linux-x64.tar.gz",
                        "browser_download_url": "https://github.com/Zexyen/Phobos/releases/download/v0.2-beta/AC2-PC-0.2-beta-linux-x64.tar.gz",
                        "size": 1234,
                        "digest": "sha256:" + ("c" * 64),
                    },
                    {
                        "name": "SHA256SUMS.txt",
                        "browser_download_url": "https://github.com/Zexyen/Phobos/releases/download/v0.2-beta/SHA256SUMS.txt",
                    },
                ],
            },
            {
                "tag_name": "v0.1-beta",
                "draft": False,
                "assets": [],
            },
        ]
        picked = affogato.select_release(releases, "0.1-beta", "AC2-PC", platform="linux", is_appimage=False)
        self.assertTrue(picked["update_available"])
        self.assertEqual(picked["release"]["version"], "0.2-beta")
        self.assertEqual(picked["release"]["asset_name"], "AC2-PC-0.2-beta-linux-x64.tar.gz")
        self.assertEqual(picked["release"]["sha256"], "c" * 64)
        self.assertEqual(picked["release"]["notes"], ["Highlights", "\u2022 Added updater", "\u2022 Faster VU1"])

        same = affogato.select_release(releases, "0.2-beta", "AC2-PC", platform="linux", is_appimage=False)
        self.assertFalse(same["update_available"])

    @unittest.skipIf(affogato.PLATFORM == "windows", "tar.gz and AppImage install tests run on POSIX")
    def test_release_mode_check_and_install_tarball_and_sha_mismatch(self):
        import hashlib
        import io
        import tarfile

        with tempfile.TemporaryDirectory() as root:
            game = os.path.join(root, "games", "ac2")
            os.makedirs(game)
            with open(os.path.join(game, "game.json"), "w") as handle:
                json.dump({
                    "title": "Armored Core 2",
                    "version": "0.1-beta",
                    "iso": "missing.iso",
                    "executable": "SLUS_200.14",
                    "release": {"name": "AC2-PC", "github": "Zexyen/Phobos"},
                }, handle)
            exe_dir = os.path.join(root, "bin")
            os.makedirs(exe_dir)
            exe = os.path.join(exe_dir, "ac2")
            with open(exe, "wb") as handle:
                handle.write(b"old-binary")
            with open(os.path.join(exe_dir, "pc_settings.ini"), "w") as handle:
                handle.write("# keep me\nresolution=4x\n")

            buf = io.BytesIO()
            with tarfile.open(fileobj=buf, mode="w:gz") as tf:
                for name, payload, mode in (
                    ("AC2-PC-0.2-beta/ac2", b"new-binary-v2", 0o755),
                    ("AC2-PC-0.2-beta/README.txt", b"hello v2", 0o644),
                ):
                    info = tarfile.TarInfo(name)
                    info.size = len(payload)
                    info.mode = mode
                    tf.addfile(info, io.BytesIO(payload))
            archive_bytes = buf.getvalue()
            archive_sha = hashlib.sha256(archive_bytes).hexdigest()

            releases_json = json.dumps([{
                "tag_name": "v0.2-beta",
                "draft": False,
                "html_url": "https://github.com/Zexyen/Phobos/releases/tag/v0.2-beta",
                "body": "### Release\n- Works!",
                "assets": [{
                    "name": "AC2-PC-0.2-beta-linux-x64.tar.gz",
                    "browser_download_url": "https://example.invalid/AC2-PC-0.2-beta-linux-x64.tar.gz",
                    "size": len(archive_bytes),
                    "digest": "sha256:" + archive_sha,
                }],
            }]).encode("utf-8")

            def fake_get(url, ua, api_json=False, timeout=10.0, token="", cancel=None, on_chunk=None):
                data = releases_json if api_json else archive_bytes
                if on_chunk is not None:
                    on_chunk(data, len(data))
                    return b""
                return data

            # Dev mode blocks automatic in-place install
            dev = affogato.Launcher(repo=affogato.REPO, game_dir=game, exe=exe, release=False)
            self.assertFalse(dev.update_object()["can_install"])

            rel = affogato.Launcher(repo=root, game_dir=game, exe=exe, release=True)
            with mock.patch.object(affogato, "_github_get", side_effect=fake_get):
                rel.check_update()
                for _ in range(100):
                    if not rel.update_busy:
                        break
                    time.sleep(0.02)
                st = rel.update_object()
                self.assertEqual(st["status"], "available")
                self.assertTrue(st["can_install"])
                self.assertEqual(st["latest_version"], "0.2-beta")

                rel.install_update()
                for _ in range(100):
                    if not rel.update_busy:
                        break
                    time.sleep(0.02)
                st = rel.update_object()
                self.assertEqual(st["status"], "installed", st)
                self.assertEqual(st["current_version"], "0.2-beta")
            with open(exe, "rb") as handle:
                self.assertEqual(handle.read(), b"new-binary-v2")
            with open(os.path.join(exe_dir, "pc_settings.ini")) as handle:
                self.assertIn("resolution=4x", handle.read())

            # SHA-256 mismatch refuses to overwrite binary
            bad_rel = affogato.Launcher(repo=root, game_dir=game, exe=exe, release=True)
            bad_json = json.dumps([{
                "tag_name": "v0.3-beta",
                "draft": False,
                "html_url": "https://github.com/Zexyen/Phobos/releases/tag/v0.3-beta",
                "assets": [{
                    "name": "AC2-PC-0.3-beta-linux-x64.tar.gz",
                    "browser_download_url": "https://example.invalid/AC2-PC-0.3-beta-linux-x64.tar.gz",
                    "size": len(archive_bytes),
                    "digest": "sha256:" + ("0" * 64),
                }],
            }]).encode("utf-8")

            def fake_bad_get(url, ua, api_json=False, timeout=10.0, token="", cancel=None, on_chunk=None):
                data = bad_json if api_json else archive_bytes
                if on_chunk is not None:
                    on_chunk(data, len(data))
                    return b""
                return data

            with mock.patch.object(affogato, "_github_get", side_effect=fake_bad_get):
                bad_rel.check_update()
                for _ in range(100):
                    if not bad_rel.update_busy:
                        break
                    time.sleep(0.02)
                bad_rel.install_update()
                for _ in range(100):
                    if not bad_rel.update_busy:
                        break
                    time.sleep(0.02)
                self.assertEqual(bad_rel.update_object()["status"], "error")
                self.assertIn("SHA-256", bad_rel.update_object()["error"])

    @unittest.skipIf(affogato.PLATFORM != "linux", "AppImage replacement is Linux-specific")
    def test_release_mode_appimage_update(self):
        import hashlib

        with tempfile.TemporaryDirectory() as root:
            game = os.path.join(root, "games", "ac2")
            os.makedirs(game)
            with open(os.path.join(game, "game.json"), "w") as handle:
                json.dump({
                    "title": "Armored Core 2",
                    "version": "0.1-beta",
                    "iso": "missing.iso",
                    "executable": "SLUS_200.14",
                    "release": {"name": "AC2-PC", "github": "Zexyen/Phobos"},
                }, handle)
            ai_path = os.path.join(root, "AC2-PC-0.1-beta-linux-x64.AppImage")
            with open(ai_path, "wb") as handle:
                handle.write(b"old-appimage")
            new_bytes = b"new-appimage-v2"
            new_sha = hashlib.sha256(new_bytes).hexdigest()
            sums = ("%s  AC2-PC-0.2-beta-linux-x64.AppImage\n" % new_sha).encode("utf-8")
            releases_json = json.dumps([{
                "tag_name": "v0.2-beta",
                "draft": False,
                "html_url": "https://github.com/Zexyen/Phobos/releases/tag/v0.2-beta",
                "assets": [
                    {
                        "name": "AC2-PC-0.2-beta-linux-x64.AppImage",
                        "browser_download_url": "https://example.invalid/AC2-PC-0.2-beta-linux-x64.AppImage",
                        "size": len(new_bytes),
                    },
                    {
                        "name": "SHA256SUMS.txt",
                        "browser_download_url": "https://example.invalid/SHA256SUMS.txt",
                    },
                ],
            }]).encode("utf-8")

            def fake_get(url, ua, api_json=False, timeout=10.0, token="", cancel=None, on_chunk=None):
                data = releases_json if api_json else (sums if url.endswith("SHA256SUMS.txt") else new_bytes)
                if on_chunk is not None:
                    on_chunk(data, len(data))
                    return b""
                return data

            rel = affogato.Launcher(repo=root, game_dir=game, exe=ai_path, release=True)
            self.assertTrue(rel.is_appimage)
            with mock.patch.object(affogato, "_github_get", side_effect=fake_get):
                rel.check_update()
                for _ in range(100):
                    if not rel.update_busy:
                        break
                    time.sleep(0.02)
                rel.install_update()
                for _ in range(100):
                    if not rel.update_busy:
                        break
                    time.sleep(0.02)
                self.assertEqual(rel.update_object()["status"], "installed")
            with open(ai_path, "rb") as handle:
                self.assertEqual(handle.read(), new_bytes)
            self.assertTrue(os.access(ai_path, os.X_OK))

    def test_recomplauncher_disables_self_updates(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = os.path.join(tmp, "repo")
            game = os.path.join(root, "games", "ac2")
            os.makedirs(game)
            with open(os.path.join(game, "game.json"), "w", encoding="utf-8") as handle:
                json.dump({
                    "title": "Armored Core 2",
                    "version": "0.1",
                    "iso": "missing.iso",
                    "executable": "SLUS_200.14",
                    "release": {"name": "AC2-PC", "github": "Zexyen/Phobos"},
                }, handle)
            exe_path = os.path.join(root, "ac2")
            with open(exe_path, "wb") as handle:
                handle.write(b"fake-bin")
            with mock.patch.dict(os.environ, {"RECOMPLAUNCHER": "1"}):
                rel = affogato.Launcher(repo=root, game_dir=game, exe=exe_path, release=True)
                self.assertFalse(rel.update_check_enabled())
                info = rel.update_object()
                self.assertFalse(info["can_install"])
                self.assertIn("RecompLauncher", info["install_block_reason"])
                with mock.patch.object(affogato, "_github_get") as mock_get:
                    rel.maybe_auto_check_update()
                    mock_get.assert_not_called()
                with self.assertRaises(affogato.ApiError):
                    rel.check_update()
                with self.assertRaises(affogato.ApiError):
                    rel.install_update()


if __name__ == "__main__":
    unittest.main()
