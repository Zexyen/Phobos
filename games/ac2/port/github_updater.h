/*
 * Armored Core 2 (Phobos): Cross-platform GitHub Releases updater for the
 * native Affogato Launcher (Windows .zip, Linux .tar.gz, Linux .AppImage).
 */

#ifndef AC2_PORT_GITHUB_UPDATER_H
#define AC2_PORT_GITHUB_UPDATER_H

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace ac2::updater {

enum class PackageKind {
    kWindowsZip,
    kLinuxTarGz,
    kLinuxAppImage,
    kUnsupported,
};

struct Config {
    std::string title;           // "Armored Core 2"
    std::string version;         // "0.1-beta"
    std::string target;          // "ac2"
    std::string github;          // "Zexyen/Phobos"
    std::string release_name;    // "AC2-PC"
    std::string exe_dir;         // directory containing the running executable
    std::string appimage_path;   // $APPIMAGE when running from a Linux AppImage
};

struct ReleaseInfo {
    std::string tag;             // "v0.2-beta"
    std::string version;         // "0.2-beta" (leading v/V stripped)
    std::string title;           // GitHub release name
    std::string page_url;        // https://github.com/.../releases/tag/...
    std::string published_at;    // ISO-8601 timestamp
    std::string notes;           // raw markdown body
    bool prerelease = false;

    // Matching asset for the active platform/package format (empty if none attached).
    std::string asset_name;
    std::string download_url;
    std::string asset_api_url;
    std::string sha256;          // lowercase 64-hex SHA-256 (from asset digest or SHA256SUMS.txt)
    std::string checksums_url;   // optional SHA256SUMS.txt download URL
    std::string checksums_api;   // optional SHA256SUMS.txt API URL
    std::uint64_t size = 0;

    bool HasAsset() const { return !asset_name.empty() && !download_url.empty(); }
};

struct CheckResult {
    bool ok = false;             // true if GitHub answered cleanly
    bool update_available = false;
    bool has_any_release = false;
    std::string current_version;
    ReleaseInfo release;         // newest matching release (even if <= current, when has_any_release)
    std::string error;
};

struct Progress {
    enum class Phase {
        kIdle,
        kDownloading,
        kVerifying,
        kUnpacking,
        kInstalling,
        kLaunching,
    };
    Phase phase = Phase::kIdle;
    std::uint64_t downloaded = 0;
    std::uint64_t total = 0;
    std::string detail;
};

struct InstallResult {
    bool ok = false;
    bool cancelled = false;
    bool relaunched = false;
    std::string error;
};

/* Compares two version strings ("0.1-beta" < "0.1-beta.2" < "0.1.0" < "0.2-alpha").
   Returns -1 if a < b, 0 if equal, +1 if a > b. */
int CompareVersions(const std::string& a, const std::string& b);

/* Active platform package format and human-readable label. */
PackageKind DetectPackageKind(const Config& cfg);
std::string ExpectedAssetName(const std::string& release_name, const std::string& version, PackageKind kind);
const char* PackageLabel(PackageKind kind);

/* Whether RecompLauncher manages updates for this session (RECOMPLAUNCHER=1). */
bool IsManagedByRecompLauncher();

/* Whether the current installation can be replaced in place (writable target dir & supported format). */
bool CanInstallInPlace(const Config& cfg, std::string* reason = nullptr);

/* Removes .old executables and leftover staging folders from a prior update. */
void TidyUpdateLeftovers(const Config& cfg);

/* Queries GitHub Releases API (blocking; call from a worker thread). */
CheckResult CheckForUpdates(const Config& cfg);

/* Downloads, verifies size & SHA-256, installs in place, and launches the new binary.
   Blocking; call from a worker thread. `on_progress` is invoked from the worker thread. */
InstallResult DownloadAndInstall(const Config& cfg, const ReleaseInfo& release,
                                 const std::atomic<bool>& cancel,
                                 const std::function<void(const Progress&)>& on_progress);

/* Opens an https:// URL in the user's default browser. */
bool OpenUrlWithOs(const std::string& url);

/* Pure helpers (exposed for unit tests). */
class StreamingSha256 {
public:
    StreamingSha256();
    void Update(const void* data, std::size_t len);
    std::string FinalHex();

private:
    void Transform(const std::uint8_t block[64]);
    std::uint32_t state_[8];
    std::uint64_t total_bits_ = 0;
    std::uint8_t buf_[64];
    std::size_t buf_len_ = 0;
};

std::string ParseSha256ForFile(const std::string& sums_text, const std::string& filename);
bool IsSafeArchiveEntry(const std::string& entry);
std::vector<std::string> ExtractReleaseNotesLines(const std::string& notes, std::size_t max_lines = 8);
CheckResult SelectReleaseFromJson(const std::string& json_body, const Config& cfg, PackageKind kind);

}  // namespace ac2::updater

#endif  /* AC2_PORT_GITHUB_UPDATER_H */
