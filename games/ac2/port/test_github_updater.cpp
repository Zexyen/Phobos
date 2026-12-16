/*
 * Unit tests for games/ac2/port/github_updater.cpp (no network required).
 *
 * Build & run:
 *   clang++ -std=c++17 -Wall -Wextra -Werror games/ac2/port/github_updater.cpp \
 *       games/ac2/port/test_github_updater.cpp -o /tmp/test_github_updater && /tmp/test_github_updater
 */

#include "github_updater.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

int g_failures = 0;

void Expect(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define EXPECT(x) Expect(static_cast<bool>(x), #x, __LINE__)

void TestCompareVersions() {
    using ac2::updater::CompareVersions;
    EXPECT(CompareVersions("0.1-beta", "v0.1-beta") == 0);
    EXPECT(CompareVersions("0.1", "0.1.0") == 0);
    EXPECT(CompareVersions("0.0.1-dev", "0.1-beta") < 0);
    EXPECT(CompareVersions("0.1-alpha", "0.1-beta") < 0);
    EXPECT(CompareVersions("0.1-beta", "0.1-beta.2") < 0);
    EXPECT(CompareVersions("0.1-beta.2", "0.1-beta.10") < 0);
    EXPECT(CompareVersions("0.1-beta", "0.1-rc.1") < 0);
    EXPECT(CompareVersions("0.1-beta", "0.1") < 0);
    EXPECT(CompareVersions("0.1-beta", "0.1.0") < 0);
    EXPECT(CompareVersions("0.1.0", "0.2-alpha") < 0);
    EXPECT(CompareVersions("0.2-beta", "0.1-beta") > 0);
    EXPECT(CompareVersions("1.0.0+build.1", "1.0.0") == 0);
}

void TestSha256() {
    {
        ac2::updater::StreamingSha256 h;
        EXPECT(h.FinalHex() == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    }
    {
        ac2::updater::StreamingSha256 h;
        h.Update("ab", 2);
        h.Update("c", 1);
        EXPECT(h.FinalHex() == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    }
    {
        // Multi-block input (> 64 bytes)
        std::string s(200, 'a');
        ac2::updater::StreamingSha256 h;
        h.Update(s.data(), 73);
        h.Update(s.data() + 73, 127);
        EXPECT(h.FinalHex() == "c2a908d98f5df987ade41b5fce213067efbcc21ef2240212a41e54b5e7c28ae5");
    }
    {
        // Exact 56-byte boundary (forces 2-block padding)
        std::string s(56, 'b');
        ac2::updater::StreamingSha256 h;
        h.Update(s.data(), s.size());
        EXPECT(h.FinalHex() == "a5fc6e203a4c2b657d0d153885932414b2ffc6a93f0f8bf8b3183315e5a7212c");
    }
}

void TestSha256SumsAndArchiveSafety() {
    const std::string sums =
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa  AC2-PC-0.2-beta-windows-x64.zip\n"
        "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB *./AC2-PC-0.2-beta-linux-x64.AppImage\n"
        "not-a-hash  broken.zip\n";
    EXPECT(ac2::updater::ParseSha256ForFile(sums, "AC2-PC-0.2-beta-windows-x64.zip") == std::string(64, 'a'));
    EXPECT(ac2::updater::ParseSha256ForFile(sums, "AC2-PC-0.2-beta-linux-x64.AppImage") == std::string(64, 'b'));
    EXPECT(ac2::updater::ParseSha256ForFile(sums, "missing.zip").empty());

    EXPECT(ac2::updater::IsSafeArchiveEntry("AC2-PC-0.2-beta/ac2"));
    EXPECT(ac2::updater::IsSafeArchiveEntry("README.txt"));
    EXPECT(!ac2::updater::IsSafeArchiveEntry("../evil"));
    EXPECT(!ac2::updater::IsSafeArchiveEntry("a/../../evil"));
    EXPECT(!ac2::updater::IsSafeArchiveEntry("/etc/passwd"));
    EXPECT(!ac2::updater::IsSafeArchiveEntry("C:\\Windows\\evil.dll"));
}

void TestReleaseSelectionAndNotes() {
    ac2::updater::Config cfg;
    cfg.version = "0.1-beta";
    cfg.release_name = "AC2-PC";
    cfg.github = "Zexyen/Phobos";
    cfg.target = "ac2";

    const std::string json = R"JSON([
      {"tag_name": "v9.9.9", "draft": true, "assets": []},
      {
        "tag_name": "v0.2-beta",
        "name": "Phobos v0.2-beta",
        "draft": false,
        "prerelease": true,
        "html_url": "https://github.com/Zexyen/Phobos/releases/tag/v0.2-beta",
        "published_at": "2026-12-14T00:00:00Z",
        "body": "### What's New\n- Native GitHub updater\n- Better HDR tone mapping\n",
        "assets": [
          {
            "name": "AC2-PC-0.2-beta-linux-x64.AppImage",
            "browser_download_url": "https://github.com/Zexyen/Phobos/releases/download/v0.2-beta/AC2-PC-0.2-beta-linux-x64.AppImage",
            "url": "https://api.github.com/repos/Zexyen/Phobos/releases/assets/101",
            "size": 19500000,
            "digest": "sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
          },
          {
            "name": "AC2-PC-0.2-beta-windows-x64.zip",
            "browser_download_url": "https://github.com/Zexyen/Phobos/releases/download/v0.2-beta/AC2-PC-0.2-beta-windows-x64.zip",
            "url": "https://api.github.com/repos/Zexyen/Phobos/releases/assets/102",
            "size": 18200000
          },
          {
            "name": "SHA256SUMS.txt",
            "browser_download_url": "https://github.com/Zexyen/Phobos/releases/download/v0.2-beta/SHA256SUMS.txt"
          }
        ]
      },
      {"tag_name": "v0.1-beta", "draft": false, "assets": []}
    ])JSON";

    const auto ai = ac2::updater::SelectReleaseFromJson(json, cfg, ac2::updater::PackageKind::kLinuxAppImage);
    EXPECT(ai.ok);
    EXPECT(ai.has_any_release);
    EXPECT(ai.update_available);
    EXPECT(ai.release.version == "0.2-beta");
    EXPECT(ai.release.HasAsset());
    EXPECT(ai.release.asset_name == "AC2-PC-0.2-beta-linux-x64.AppImage");
    EXPECT(ai.release.size == 19500000u);
    EXPECT(ai.release.sha256 == "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");

    const auto win = ac2::updater::SelectReleaseFromJson(json, cfg, ac2::updater::PackageKind::kWindowsZip);
    EXPECT(win.ok && win.update_available && win.release.HasAsset());
    EXPECT(win.release.asset_name == "AC2-PC-0.2-beta-windows-x64.zip");
    EXPECT(win.release.checksums_url.find("SHA256SUMS.txt") != std::string::npos);

    const auto notes = ac2::updater::ExtractReleaseNotesLines(ai.release.notes, 4);
    EXPECT(notes.size() == 3);
    EXPECT(notes[0] == "What's New");
    EXPECT(notes[1] == "\xe2\x80\xa2 Native GitHub updater");

    cfg.version = "0.2-beta";
    const auto cur = ac2::updater::SelectReleaseFromJson(json, cfg, ac2::updater::PackageKind::kLinuxAppImage);
    EXPECT(cur.ok && cur.has_any_release && !cur.update_available);
}

void TestTidyLeftovers() {
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / "ac2_updater_test_tidy";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp / "update", ec);
    fs::create_directories(tmp / ".update-stage", ec);
    {
        std::ofstream(tmp / "ac2.exe.old") << "old";
        std::ofstream(tmp / "pc_settings.ini") << "keep=1\n";
    }
    ac2::updater::Config cfg;
    cfg.exe_dir = tmp.string();
    ac2::updater::TidyUpdateLeftovers(cfg);
    EXPECT(!fs::exists(tmp / "ac2.exe.old"));
    EXPECT(!fs::exists(tmp / "update"));
    EXPECT(!fs::exists(tmp / ".update-stage"));
    EXPECT(fs::exists(tmp / "pc_settings.ini"));
    fs::remove_all(tmp, ec);
}

void TestRecompLauncherDisablesUpdates() {
    ac2::updater::Config cfg;
    cfg.version = "0.1";
    cfg.release_name = "AC2-PC";
    cfg.github = "Zexyen/Phobos";
    cfg.target = "ac2";
    cfg.exe_dir = "/tmp";

#ifdef _WIN32
    _putenv_s("RECOMPLAUNCHER", "1");
#else
    setenv("RECOMPLAUNCHER", "1", 1);
#endif
    EXPECT(ac2::updater::IsManagedByRecompLauncher());
    std::string reason;
    EXPECT(!ac2::updater::CanInstallInPlace(cfg, &reason));
    EXPECT(reason.find("RecompLauncher") != std::string::npos);

    const auto check = ac2::updater::CheckForUpdates(cfg);
    EXPECT(!check.ok);
    EXPECT(!check.update_available);
    EXPECT(check.error.find("RecompLauncher") != std::string::npos);

    ac2::updater::ReleaseInfo rel;
    rel.version = "0.2";
    rel.asset_name = "AC2-PC-0.2-linux-x64.tar.gz";
    rel.download_url = "https://github.com/Zexyen/Phobos/releases/download/v0.2/AC2-PC-0.2-linux-x64.tar.gz";
    std::atomic<bool> cancel{false};
    const auto inst = ac2::updater::DownloadAndInstall(cfg, rel, cancel, nullptr);
    EXPECT(!inst.ok);
    EXPECT(inst.error.find("RecompLauncher") != std::string::npos);

#ifdef _WIN32
    _putenv_s("RECOMPLAUNCHER", "");
#else
    unsetenv("RECOMPLAUNCHER");
#endif
    EXPECT(!ac2::updater::IsManagedByRecompLauncher());
}

}  // namespace

int main() {
    TestCompareVersions();
    TestSha256();
    TestSha256SumsAndArchiveSafety();
    TestReleaseSelectionAndNotes();
    TestTidyLeftovers();
    TestRecompLauncherDisablesUpdates();
    if (g_failures > 0) {
        std::fprintf(stderr, "%d test(s) failed.\n", g_failures);
        return 1;
    }
    std::printf("test_github_updater: all tests passed.\n");
    return 0;
}
