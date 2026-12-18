/*
 * Armored Core 2 (Phobos): Native in-window Affogato Launcher.
 *
 * Runs directly in ac2's native window before the PS2 runtime boots:
 *   - TITLE     SORTIE, ASSEMBLY, PARTS, SYSTEM, UPDATES, EXIT + live status & FPS readout
 *   - ASSEMBLY  Disc image setup (.iso / .chd / .cue / .bin), native file browser,
 *               SYSTEM.CNF BOOT2 + region + SHA-256 verification
 *   - PARTS     Built-in GPU HD Texture Pack (4x/2x) and custom PCSX2 texture pack
 *   - SYSTEM    Full Affogato settings UI (shared with the in-game F9 panel)
 *   - UPDATES   GitHub Releases checker and in-place self-updater (Windows & Linux)
 *
 * Selecting SORTIE transitions seamlessly into Armored Core 2 inside the exact
 * same native window (no second window, no relaunch, no Python/browser needed).
 */

#include "launcher.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "affogato_ui.h"
#include "github_updater.h"
#include "launcher_sfx.h"
#include "prompts.h"

#include "ps2host/disc.h"
#include "ps2host/platform.h"
#include "ps2host/run.h"
#include "ps2host/settings.h"

#include "stb_image.h"

namespace ac2 {
namespace {

#include "launcher_art.inc"

constexpr int kDesignW = 1280;
constexpr int kDesignH = 720;
constexpr int kMinStageW = 640;
constexpr int kMinStageH = 360;
constexpr int kMaxStageW = 3840;
constexpr int kMaxStageH = 2160;
constexpr int kTextureCap = 100000;

/* Matches the 16:9 viewport computed by VulkanDisplay/D3D11Display so the
   presented launcher buffer maps 1:1 to display pixels (up to 4K). */
void ComputeLauncherStage(u32 ww, u32 wh, int* out_w, int* out_h) {
    if (ww == 0 || wh == 0) {
        *out_w = kDesignW;
        *out_h = kDesignH;
        return;
    }
    constexpr float kAspect = float(kDesignW) / float(kDesignH);
    int dw = int(ww);
    int dh = int(wh);
    if (float(dw) > float(dh) * kAspect) dw = int(float(dh) * kAspect + 0.5f);
    else dh = int(float(dw) / kAspect + 0.5f);

    if (dw > kMaxStageW || dh > kMaxStageH) {
        const float down = std::min(float(kMaxStageW) / float(dw), float(kMaxStageH) / float(dh));
        dw = int(std::round(float(dw) * down));
        dh = int(std::round(float(dh) * down));
    } else if (dw < kMinStageW || dh < kMinStageH) {
        const float up = std::max(float(kMinStageW) / float(dw), float(kMinStageH) / float(dh));
        dw = int(std::round(float(dw) * up));
        dh = int(std::round(float(dh) * up));
    }
    *out_w = std::clamp(dw, kMinStageW, kMaxStageW);
    *out_h = std::clamp(dh, kMinStageH, kMaxStageH);
}

struct DecodedImage {
    int w = 0, h = 0;
    std::vector<u8> rgba;
};

/* High-quality premultiplied RGBA resampler: area-averaged box filter when
   downscaling (keeps 1024px/256px brand art crisp at 720p/1080p/1440p/4K),
   bilinear when upscaling. */
DecodedImage ResampleRgba(const DecodedImage& src, int dst_w, int dst_h) {
    DecodedImage out;
    if (src.rgba.empty() || src.w <= 0 || src.h <= 0 || dst_w <= 0 || dst_h <= 0) return out;
    if (src.w == dst_w && src.h == dst_h) return src;
    out.w = dst_w;
    out.h = dst_h;
    out.rgba.resize(std::size_t(dst_w) * std::size_t(dst_h) * 4u);

    const float scale_x = float(src.w) / float(dst_w);
    const float scale_y = float(src.h) / float(dst_h);
    const bool box = (scale_x > 1.0f || scale_y > 1.0f);

    if (box) {
        for (int dy = 0; dy < dst_h; ++dy) {
            const float sy0 = float(dy) * scale_y;
            const float sy1 = float(dy + 1) * scale_y;
            const int iy0 = std::clamp(int(std::floor(sy0)), 0, src.h - 1);
            const int iy1 = std::clamp(int(std::ceil(sy1)) - 1, iy0, src.h - 1);
            for (int dx = 0; dx < dst_w; ++dx) {
                const float sx0 = float(dx) * scale_x;
                const float sx1 = float(dx + 1) * scale_x;
                const int ix0 = std::clamp(int(std::floor(sx0)), 0, src.w - 1);
                const int ix1 = std::clamp(int(std::ceil(sx1)) - 1, ix0, src.w - 1);
                float sum_w = 0.0f, sum_a = 0.0f, sum_r = 0.0f, sum_g = 0.0f, sum_b = 0.0f;
                for (int iy = iy0; iy <= iy1; ++iy) {
                    const float wy = std::min(sy1, float(iy + 1)) - std::max(sy0, float(iy));
                    if (wy <= 0.0f) continue;
                    const u8* srow = src.rgba.data() + std::size_t(iy) * std::size_t(src.w) * 4u;
                    for (int ix = ix0; ix <= ix1; ++ix) {
                        const float wx = std::min(sx1, float(ix + 1)) - std::max(sx0, float(ix));
                        if (wx <= 0.0f) continue;
                        const float w = wx * wy;
                        const u8* p = srow + std::size_t(ix) * 4u;
                        const float a = float(p[3]) * (1.0f / 255.0f);
                        const float wa = w * a;
                        sum_w += w;
                        sum_a += wa;
                        sum_r += float(p[0]) * wa;
                        sum_g += float(p[1]) * wa;
                        sum_b += float(p[2]) * wa;
                    }
                }
                u8* d = out.rgba.data() + (std::size_t(dy) * std::size_t(dst_w) + std::size_t(dx)) * 4u;
                if (sum_w <= 1e-6f || sum_a <= 1e-6f) {
                    d[0] = d[1] = d[2] = d[3] = 0;
                } else {
                    const float out_a = sum_a / sum_w;
                    d[0] = u8(std::clamp(sum_r / sum_a + 0.5f, 0.0f, 255.0f));
                    d[1] = u8(std::clamp(sum_g / sum_a + 0.5f, 0.0f, 255.0f));
                    d[2] = u8(std::clamp(sum_b / sum_a + 0.5f, 0.0f, 255.0f));
                    d[3] = u8(std::clamp(out_a * 255.0f + 0.5f, 0.0f, 255.0f));
                }
            }
        }
    } else {
        for (int dy = 0; dy < dst_h; ++dy) {
            const float sy = (float(dy) + 0.5f) * scale_y - 0.5f;
            const int iy0 = std::clamp(int(std::floor(sy)), 0, src.h - 1);
            const int iy1 = std::clamp(iy0 + 1, 0, src.h - 1);
            const float fy = std::clamp(sy - float(iy0), 0.0f, 1.0f);
            for (int dx = 0; dx < dst_w; ++dx) {
                const float sx = (float(dx) + 0.5f) * scale_x - 0.5f;
                const int ix0 = std::clamp(int(std::floor(sx)), 0, src.w - 1);
                const int ix1 = std::clamp(ix0 + 1, 0, src.w - 1);
                const float fx = std::clamp(sx - float(ix0), 0.0f, 1.0f);
                const u8* p00 = src.rgba.data() + (std::size_t(iy0) * std::size_t(src.w) + std::size_t(ix0)) * 4u;
                const u8* p10 = src.rgba.data() + (std::size_t(iy0) * std::size_t(src.w) + std::size_t(ix1)) * 4u;
                const u8* p01 = src.rgba.data() + (std::size_t(iy1) * std::size_t(src.w) + std::size_t(ix0)) * 4u;
                const u8* p11 = src.rgba.data() + (std::size_t(iy1) * std::size_t(src.w) + std::size_t(ix1)) * 4u;
                const float w00 = (1.0f - fx) * (1.0f - fy);
                const float w10 = fx * (1.0f - fy);
                const float w01 = (1.0f - fx) * fy;
                const float w11 = fx * fy;
                const float a00 = p00[3] / 255.0f, a10 = p10[3] / 255.0f, a01 = p01[3] / 255.0f, a11 = p11[3] / 255.0f;
                const float a = w00 * a00 + w10 * a10 + w01 * a01 + w11 * a11;
                u8* d = out.rgba.data() + (std::size_t(dy) * std::size_t(dst_w) + std::size_t(dx)) * 4u;
                if (a <= 1e-4f) {
                    d[0] = d[1] = d[2] = d[3] = 0;
                } else {
                    const float pr = w00 * p00[0] * a00 + w10 * p10[0] * a10 + w01 * p01[0] * a01 + w11 * p11[0] * a11;
                    const float pg = w00 * p00[1] * a00 + w10 * p10[1] * a10 + w01 * p01[1] * a01 + w11 * p11[1] * a11;
                    const float pb = w00 * p00[2] * a00 + w10 * p10[2] * a10 + w01 * p01[2] * a01 + w11 * p11[2] * a11;
                    d[0] = u8(std::clamp(pr / a + 0.5f, 0.0f, 255.0f));
                    d[1] = u8(std::clamp(pg / a + 0.5f, 0.0f, 255.0f));
                    d[2] = u8(std::clamp(pb / a + 0.5f, 0.0f, 255.0f));
                    d[3] = u8(std::clamp(a * 255.0f + 0.5f, 0.0f, 255.0f));
                }
            }
        }
    }
    return out;
}

struct BrandArt {
    DecodedImage icon;
    DecodedImage patch;
    DecodedImage icon_scaled;
    DecodedImage patch_scaled;
    bool loaded = false;

    void EnsureLoaded() {
        if (loaded) return;
        loaded = true;
        auto decode = [](const unsigned char* data, int size, DecodedImage* out) {
            int w = 0, h = 0, ch = 0;
            unsigned char* px = stbi_load_from_memory(data, size, &w, &h, &ch, 4);
            if (px && w > 0 && h > 0) {
                out->w = w;
                out->h = h;
                out->rgba.assign(px, px + std::size_t(w) * std::size_t(h) * 4u);
            }
            if (px) stbi_image_free(px);
        };
        decode(kArtIconPng, kArtIconPngSize, &icon);
        decode(kArtPatchPng, kArtPatchPngSize, &patch);
    }

    const DecodedImage& IconAt(int sz) {
        EnsureLoaded();
        if (sz <= 0 || icon.rgba.empty()) return icon_scaled;
        if (icon_scaled.w != sz || icon_scaled.h != sz) icon_scaled = ResampleRgba(icon, sz, sz);
        return icon_scaled;
    }

    const DecodedImage& PatchAt(int sz) {
        EnsureLoaded();
        if (sz <= 0 || patch.rgba.empty()) return patch_scaled;
        if (patch_scaled.w != sz || patch_scaled.h != sz) patch_scaled = ResampleRgba(patch, sz, sz);
        return patch_scaled;
    }
};

BrandArt& Art() {
    static BrandArt art;
    return art;
}

// ------------------------------------------------------------------ Disc verification

enum class DiscStatus {
    kMissing,
    kChecking,
    kNotFound,
    kWrongDisc,
    kBadHash,
    kUnreadable,
    kVerified,
};

struct DiscInfo {
    DiscStatus status = DiscStatus::kMissing;
    std::string path;
    u64 size = 0;
    bool has_size = false;
    std::string boot;
    std::string region;
    std::string sha256;
    std::string message = "Choose your disc image (.iso, .chd, or a .cue with its .bin).";
};

std::string RegionForBoot(const std::string& boot) {
    if (boot.size() < 4) return "";
    const std::string p = ui::ToUpper(boot.substr(0, 4));
    if (p == "SLUS" || p == "SCUS") return "NTSC-U";
    if (p == "SLES" || p == "SCES") return "PAL";
    if (p == "SLPS" || p == "SLPM" || p == "SCPS") return "NTSC-J";
    return "";
}

const char* DiscStatusWord(DiscStatus st) {
    switch (st) {
        case DiscStatus::kVerified:   return "VERIFIED";
        case DiscStatus::kChecking:   return "CHECKING";
        case DiscStatus::kBadHash:    return "BAD DUMP";
        case DiscStatus::kMissing:    return "NOT SET";
        case DiscStatus::kNotFound:   return "NOT FOUND";
        case DiscStatus::kWrongDisc:  return "WRONG DISC";
        case DiscStatus::kUnreadable: return "UNREADABLE";
    }
    return "NOT SET";
}

DiscInfo InspectDisc(const std::string& path, const std::string& expected_exe, const std::string& expected_sha256) {
    DiscInfo info;
    info.path = path;
    if (path.empty()) return info;

    std::error_code ec;
    const std::filesystem::path fs_path = std::filesystem::u8path(path);
    if (!std::filesystem::exists(fs_path, ec) || !std::filesystem::is_regular_file(fs_path, ec)) {
        info.status = DiscStatus::kNotFound;
        info.message = "There's no file at that path.";
        return info;
    }
    const auto fsize = std::filesystem::file_size(fs_path, ec);
    if (!ec) {
        info.size = u64(fsize);
        info.has_size = true;
    }

    ps2host::Disc disc;
    if (!disc.Open(path)) {
        info.status = DiscStatus::kUnreadable;
        info.message = "This file isn't a disc image the launcher can read.";
        return info;
    }

    const std::string boot_path = disc.BootPath();
    if (boot_path.empty()) {
        info.status = DiscStatus::kWrongDisc;
        info.message = "This isn't a PlayStation 2 game disc (no SYSTEM.CNF BOOT2 line).";
        return info;
    }

    std::string boot = boot_path;
    const std::size_t semi = boot.find(';');
    if (semi != std::string::npos) boot.resize(semi);
    while (!boot.empty() && (boot[0] == '\\' || boot[0] == '/')) boot.erase(0, 1);
    info.boot = boot;
    info.region = RegionForBoot(boot);

    if (!expected_exe.empty() && ui::ToUpper(boot) != ui::ToUpper(expected_exe)) {
        info.status = DiscStatus::kWrongDisc;
        info.message = "This is another game's disc (" + boot + "). The port needs " + expected_exe + ".";
        return info;
    }

    if (!expected_sha256.empty()) {
        std::vector<u8> elf;
        if (!disc.ReadFile(boot_path, &elf)) {
            info.status = DiscStatus::kWrongDisc;
            info.message = "This disc names " + boot + " in SYSTEM.CNF, but the file is missing.";
            return info;
        }
        const std::string digest = ps2host::Sha256Hex(elf.data(), elf.size());
        info.sha256 = digest;
        if (ui::ToUpper(digest) != ui::ToUpper(expected_sha256)) {
            info.status = DiscStatus::kBadHash;
            info.message = "This " + boot + " image's checksum doesn't match (bad dump or unsupported revision; got " +
                           digest.substr(0, 12) + "...).";
            return info;
        }
    }

    info.status = DiscStatus::kVerified;
    info.message = "Verified: " + boot + (info.region.empty() ? "." : " (" + info.region + ").");
    return info;
}

std::string ResolveTextureDir(const ps2host::LauncherContext& ctx) {
    const std::string custom = ps2host::Setting("texture_pack_dir", "");
    if (!custom.empty()) {
        const std::filesystem::path p = std::filesystem::u8path(custom);
        if (p.is_absolute()) return p.u8string();
        return (std::filesystem::u8path(ctx.exe_dir) / p).lexically_normal().u8string();
    }
    return (std::filesystem::u8path(ctx.player_dir) / "texture pack").lexically_normal().u8string();
}

std::string FindCandidateDisc(const ps2host::LauncherContext& ctx) {
    if (!ctx.disc_path.empty()) return ctx.disc_path;
    const std::string saved = ps2host::Setting("disc", "");
    if (!saved.empty()) {
        const std::filesystem::path p = std::filesystem::u8path(saved);
        if (p.is_absolute()) return saved;
        return (std::filesystem::u8path(ctx.exe_dir) / p).lexically_normal().u8string();
    }
    // Check player_dir, exe_dir, and cwd for a matching disc image.
    std::vector<std::filesystem::path> dirs = {
        std::filesystem::u8path(ctx.player_dir),
        std::filesystem::u8path(ctx.exe_dir),
        std::filesystem::current_path(),
    };
    for (const auto& dir : dirs) {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            std::string ext = ui::ToLower(entry.path().extension().u8string());
            if (ext == ".iso" || ext == ".chd" || ext == ".bin" || ext == ".cue") {
                const std::string cand = entry.path().u8string();
                const DiscInfo checked = InspectDisc(cand, ctx.game_executable, ctx.game_sha256);
                if (checked.status == DiscStatus::kVerified) return cand;
            }
        }
    }
    return "";
}

void WriteBmp(const std::string& path, const std::vector<u32>& pixels, u32 w, u32 h) {
    if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
        const u32 bytes = w * h * 4u;
        unsigned char head[54] = {'B', 'M'};
        auto put32 = [&](int at, u32 v) {
            for (int i = 0; i < 4; ++i) head[at + i] = u8(v >> (8 * i));
        };
        put32(2, 54 + bytes);
        put32(10, 54);
        put32(14, 40);
        put32(18, w);
        put32(22, u32(-s32(h)));
        head[26] = 1;
        head[28] = 32;
        put32(34, bytes);
        std::fwrite(head, 1, 54, f);
        std::fwrite(pixels.data(), 4, pixels.size(), f);
        std::fclose(f);
    }
}

// ------------------------------------------------------------------ Native Affogato Launcher

class AffogatoLauncher {
public:
    enum class Screen { kTitle, kSetup, kMods, kSettings, kUpdate };

    explicit AffogatoLauncher(ps2host::LauncherContext* ctx) : ctx_(ctx) {
        Art().EnsureLoaded();
        if (ctx_->game_title.empty()) ctx_->game_title = "Armored Core 2";
        if (ctx_->game_version.empty()) ctx_->game_version = "0.0.1-dev";
        if (ctx_->game_executable.empty()) ctx_->game_executable = "SLUS_200.14";

        update_cfg_.title = ctx_->game_title;
        update_cfg_.version = ctx_->game_version;
#ifdef PS2HOST_GAME_TARGET
        update_cfg_.target = PS2HOST_GAME_TARGET;
#else
        update_cfg_.target = "ac2";
#endif
#ifdef PS2HOST_GAME_GITHUB
        update_cfg_.github = PS2HOST_GAME_GITHUB;
#else
        update_cfg_.github = "Zexyen/Phobos";
#endif
#ifdef PS2HOST_GAME_RELEASE
        update_cfg_.release_name = PS2HOST_GAME_RELEASE;
#else
        update_cfg_.release_name = "AC2-PC";
#endif
        update_cfg_.exe_dir = ctx_->exe_dir;
        if (const char* env_ai = std::getenv("APPIMAGE"); env_ai && *env_ai) {
            update_cfg_.appimage_path = env_ai;
        }
        managed_by_recomplauncher_ = updater::IsManagedByRecompLauncher();
        update_pkg_kind_ = updater::DetectPackageKind(update_cfg_);
        update_can_install_ = updater::CanInstallInPlace(update_cfg_, &update_install_block_reason_);
        if (!managed_by_recomplauncher_) {
            updater::TidyUpdateLeftovers(update_cfg_);
        }

        const std::string initial = FindCandidateDisc(*ctx_);
        if (!initial.empty()) {
            StartVerifyDisc(initial, /*auto_save=*/false);
        } else {
            title_sel_ = 1;  // SORTIE unavailable yet -> focus ASSEMBLY
        }
        RefreshTextureCount(true);

        if (!managed_by_recomplauncher_ && !std::getenv("PS2HOST_LAUNCHER_DUMP") && !update_cfg_.github.empty() &&
            ps2host::SettingOn("update_check", true)) {
            StartUpdateCheck();
        }
    }

    ~AffogatoLauncher() {
        shutdown_.store(true);
        update_cancel_.store(true);
        if (verify_thread_.joinable()) verify_thread_.join();
        if (browse_thread_.joinable()) browse_thread_.join();
        if (tex_thread_.joinable()) tex_thread_.join();
        if (update_check_thread_.joinable()) update_check_thread_.join();
        if (update_install_thread_.joinable()) update_install_thread_.join();
    }

    bool Run() {
        ps2host::BeginLauncherWindow("Phobos \xc2\xb7 Affogato Launcher", 16.0f / 9.0f);
        ui::ScopedLauncherSfx scoped_sfx;

        std::array<bool, ui::kNavInputs> before{};
        std::array<std::chrono::steady_clock::time_point, ui::kNavInputs> next_repeat{};
        const auto start_tp = std::chrono::steady_clock::now();
        std::vector<u32> frame;

        const char* dump_dir = std::getenv("PS2HOST_LAUNCHER_DUMP");
        bool dumped_all = false;

        while (!done_) {
            const auto frame_begin = std::chrono::steady_clock::now();
            ++tick_;
            settings_.tick = tick_;

            if (!ps2host::PumpLauncherWindow()) {
                start_game_ = false;
                break;
            }

            PollAsyncTasks();

            const std::array<bool, ui::kNavInputs> now = ui::ReadNavInputs();
            std::array<bool, ui::kNavInputs> edge{};
            std::array<bool, ui::kNavInputs> repeated{};
            for (int i = 0; i < ui::kNavInputs; ++i) {
                edge[i] = now[i] && !before[i];
                if (now[i]) {
                    if (!before[i]) {
                        next_repeat[i] = frame_begin + std::chrono::milliseconds(340);
                        repeated[i] = true;
                    } else if (frame_begin >= next_repeat[i]) {
                        next_repeat[i] = frame_begin + std::chrono::milliseconds(95);
                        repeated[i] = true;
                    }
                }
            }
            before = now;

            // Render at the fitted 16:9 native window pixel resolution (up to 4K)
            // so fullscreen presentation is 1:1 with zero upscaling blur.
            u32 ww = kDesignW, wh = kDesignH;
            const bool has_win = ps2host::WindowPixelSize(&ww, &wh);
            int stage_w = kDesignW, stage_h = kDesignH;
            if (has_win) ComputeLauncherStage(ww, wh, &stage_w, &stage_h);

            // Mouse mapping into 1280x720 16:9 design coordinates.
            ps2host::PanelMouseState m{};
            const bool has_mouse = has_win && ps2host::TakePanelMouse(&m) && m.over;
            float mx = -1.0f, my = -1.0f;
            if (has_mouse) {
                float dw = float(ww), dh = float(wh);
                const float aspect = float(kDesignW) / float(kDesignH);
                if (dw > dh * aspect) dw = dh * aspect;
                else dh = dw / aspect;
                const float x0 = (float(ww) - dw) * 0.5f;
                const float y0 = (float(wh) - dh) * 0.5f;
                mx = (m.px - x0) * (float(kDesignW) / std::max(1.0f, dw));
                my = (m.py - y0) * (float(kDesignH) / std::max(1.0f, dh));
            }

            HandleInput(edge, repeated, has_mouse, mx, my, m.held, m.pressed, m.wheel, m.moved, stage_w, stage_h);

            const double elapsed = std::chrono::duration<double>(frame_begin - start_tp).count();
            const float tunnel_phase = float(std::fmod(elapsed / 1.8, 1.0));
            const bool blink_on = std::fmod(elapsed, 1.6) < 0.8;

            RenderFrame(&frame, stage_w, stage_h, tunnel_phase, blink_on);

            if (dump_dir && !dumped_all && disc_.status != DiscStatus::kChecking) {
                dumped_all = true;
                const Screen saved = screen_;
                for (const auto& pair : std::array<std::pair<Screen, const char*>, 5>{{
                         {Screen::kTitle, "title"},
                         {Screen::kSetup, "setup"},
                         {Screen::kMods, "mods"},
                         {Screen::kSettings, "settings"},
                         {Screen::kUpdate, "update"},
                     }}) {
                    screen_ = pair.first;
                    std::vector<u32> snap;
                    RenderFrame(&snap, stage_w, stage_h, 0.25f, true);
                    WriteBmp(std::string(dump_dir) + "/launcher_" + pair.second + ".bmp", snap, u32(stage_w),
                             u32(stage_h));
                }
                screen_ = saved;
            }

            if (!ps2host::PresentLauncherFrame(frame.data(), u32(stage_w), u32(stage_h))) {
                start_game_ = false;
                break;
            }

            if (screen_ == Screen::kMods || screen_ == Screen::kTitle) RefreshTextureCount(false);

            const auto spent = std::chrono::steady_clock::now() - frame_begin;
            if (spent < std::chrono::milliseconds(16)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(16) - spent);
            }
        }

        if (start_game_) {
            ctx_->disc_path = disc_.path;
            if (!disc_.path.empty() && ps2host::Setting("disc", "") != disc_.path) {
                ps2host::SetSetting("disc", disc_.path);
            }
            ui::WaitLauncherSfxDrain(260);
        } else if (done_) {
            ui::WaitLauncherSfxDrain(110);
        }
        return start_game_;
    }

private:
    bool Ready() const { return disc_.status == DiscStatus::kVerified; }

    void Flash(const std::string& text, bool bad = false, u64 frames = 300) {
        flash_ = text;
        flash_bad_ = bad;
        flash_until_ = tick_ + frames;
    }

    void StartVerifyDisc(const std::string& path, bool auto_save) {
        if (verify_thread_.joinable()) verify_thread_.join();
        const u64 gen = ++verify_gen_;
        {
            std::lock_guard<std::mutex> lock(async_lock_);
            verify_ready_ = false;
        }
        disc_.path = path;
        disc_.status = path.empty() ? DiscStatus::kMissing : DiscStatus::kChecking;
        disc_.message = path.empty() ? "Choose your disc image (.iso, .chd, or a .cue with its .bin)."
                                     : "Checking disc image...";
        if (path.empty()) return;

        const std::string exp_exe = ctx_->game_executable;
        const std::string exp_sha = ctx_->game_sha256;
        verify_thread_ = std::thread([this, path, exp_exe, exp_sha, gen, auto_save] {
            DiscInfo res = InspectDisc(path, exp_exe, exp_sha);
            std::lock_guard<std::mutex> lock(async_lock_);
            if (gen == verify_gen_) {
                verify_result_ = std::move(res);
                verify_auto_save_ = auto_save;
                verify_ready_ = true;
            }
        });
    }

    void StartBrowseDisc() {
        if (browsing_) return;
        if (browse_thread_.joinable()) browse_thread_.join();
        browsing_ = true;
        {
            std::lock_guard<std::mutex> lock(async_lock_);
            browse_ready_ = false;
            browse_result_.clear();
        }
        const std::string title = "Choose your " + ctx_->game_title + " disc image";
        browse_thread_ = std::thread([this, title] {
            const std::string picked = ps2host::BrowseForDisc(title);
            std::lock_guard<std::mutex> lock(async_lock_);
            browse_result_ = picked;
            browse_ready_ = true;
        });
    }

    void RefreshTextureCount(bool force) {
        const std::string dir = ResolveTextureDir(*ctx_);
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(async_lock_);
        if (tex_busy_) return;
        if (!force && tex_dir_ == dir && now - tex_counted_at_ < std::chrono::seconds(5)) return;
        tex_busy_ = true;
        tex_dir_ = dir;
        if (tex_thread_.joinable()) tex_thread_.join();
        tex_thread_ = std::thread([this, dir] {
            int count = 0;
            bool exists = false;
            std::error_code ec;
            const std::filesystem::path root = std::filesystem::u8path(dir);
            if (std::filesystem::is_directory(root, ec)) {
                exists = true;
                for (auto it = std::filesystem::recursive_directory_iterator(
                         root, std::filesystem::directory_options::skip_permission_denied, ec);
                     !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
                    if (shutdown_.load()) break;
                    if (!it->is_regular_file(ec)) continue;
                    const std::string ext = ui::ToLower(it->path().extension().u8string());
                    if (ext == ".png" || ext == ".dds") {
                        if (++count >= kTextureCap) break;
                    }
                }
            }
            std::lock_guard<std::mutex> lock2(async_lock_);
            tex_exists_ = exists;
            tex_files_ = count;
            tex_counted_at_ = std::chrono::steady_clock::now();
            tex_busy_ = false;
        });
    }

    void StartUpdateCheck() {
        if (managed_by_recomplauncher_) {
            Flash("RecompLauncher keeps this up to date.");
            return;
        }
        if (update_checking_ || update_installing_) return;
        if (update_check_thread_.joinable()) update_check_thread_.join();
        update_checking_ = true;
        {
            std::lock_guard<std::mutex> lock(async_lock_);
            update_check_ready_ = false;
        }
        const updater::Config cfg = update_cfg_;
        update_check_thread_ = std::thread([this, cfg] {
            updater::CheckResult res = updater::CheckForUpdates(cfg);
            std::lock_guard<std::mutex> lock(async_lock_);
            update_check_pending_ = std::move(res);
            update_check_ready_ = true;
        });
    }

    void StartUpdateInstall() {
        if (managed_by_recomplauncher_) {
            Flash("RecompLauncher keeps this up to date.");
            return;
        }
        if (update_installing_ || update_checking_) return;
        if (!update_checked_ || !update_result_.update_available) {
            Flash("No newer release to install.", true);
            return;
        }
        if (!update_result_.release.HasAsset()) {
            Flash("No downloadable package for this platform. Use OPEN RELEASE.", true);
            return;
        }
        if (!update_can_install_) {
            Flash(update_install_block_reason_.empty() ? "Install folder is not writable."
                                                       : update_install_block_reason_,
                  true);
            return;
        }
        if (update_install_thread_.joinable()) update_install_thread_.join();
        update_installing_ = true;
        update_cancel_.store(false);
        {
            std::lock_guard<std::mutex> lock(async_lock_);
            update_install_ready_ = false;
            update_progress_ = {updater::Progress::Phase::kDownloading, 0, update_result_.release.size,
                                "Starting download..."};
        }
        const updater::Config cfg = update_cfg_;
        const updater::ReleaseInfo rel = update_result_.release;
        update_install_thread_ = std::thread([this, cfg, rel] {
            updater::InstallResult res = updater::DownloadAndInstall(
                cfg, rel, update_cancel_, [this](const updater::Progress& p) {
                    std::lock_guard<std::mutex> lock(async_lock_);
                    update_progress_ = p;
                });
            std::lock_guard<std::mutex> lock(async_lock_);
            update_install_pending_ = std::move(res);
            update_install_ready_ = true;
        });
    }

    std::string ReleasesUrl() const {
        if (update_checked_ && !update_result_.release.page_url.empty()) {
            return update_result_.release.page_url;
        }
        if (!update_cfg_.github.empty()) {
            return "https://github.com/" + update_cfg_.github + "/releases";
        }
        return "";
    }

    void PollAsyncTasks() {
        bool got_verify = false;
        DiscInfo verified;
        bool auto_save = false;
        bool got_browse = false;
        std::string picked;
        bool got_update_check = false;
        updater::CheckResult check_res;
        bool got_update_install = false;
        updater::InstallResult install_res;
        {
            std::lock_guard<std::mutex> lock(async_lock_);
            if (verify_ready_) {
                verify_ready_ = false;
                verified = verify_result_;
                auto_save = verify_auto_save_;
                got_verify = true;
            }
            if (browse_ready_) {
                browse_ready_ = false;
                picked = browse_result_;
                got_browse = true;
            }
            if (update_check_ready_) {
                update_check_ready_ = false;
                check_res = update_check_pending_;
                got_update_check = true;
            }
            if (update_install_ready_) {
                update_install_ready_ = false;
                install_res = update_install_pending_;
                got_update_install = true;
            }
        }
        if (got_verify) {
            disc_ = std::move(verified);
            if (disc_.status == DiscStatus::kVerified) {
                if (auto_save || ps2host::Setting("disc", "") != disc_.path) {
                    ps2host::SetSetting("disc", disc_.path);
                }
                if (screen_ == Screen::kTitle && title_sel_ == 1 && !user_moved_title_) title_sel_ = 0;
            } else {
                if (screen_ == Screen::kTitle && title_sel_ == 0 && !user_moved_title_) title_sel_ = 1;
            }
        }
        if (got_browse) {
            browsing_ = false;
            if (picked.empty()) {
                Flash("No file chosen.");
            } else {
                flash_.clear();
                StartVerifyDisc(picked, /*auto_save=*/true);
            }
        }
        if (got_update_check) {
            update_checking_ = false;
            update_checked_ = true;
            update_result_ = std::move(check_res);
            if (update_result_.update_available && screen_ == Screen::kUpdate) {
                update_sel_ = (update_result_.release.HasAsset() && update_can_install_) ? 2 : 1;
            }
        }
        if (got_update_install) {
            update_installing_ = false;
            if (install_res.ok && install_res.relaunched) {
                start_game_ = false;
                done_ = true;
            } else if (install_res.ok) {
                Flash(install_res.error.empty() ? "Update installed. Restart the launcher." : install_res.error);
            } else if (install_res.cancelled) {
                Flash("Update download cancelled.");
            } else {
                Flash(install_res.error.empty() ? "Update failed." : install_res.error, true, 480);
            }
        }
    }

    // -------------------------------------------------------------- Input handling

    void TriggerSortie() {
        if (!Ready()) {
            ui::PlayLauncherSfx(ui::LauncherSfxCue::kDenied);
            bool bad = false;
            const std::string msg = NextStepText(&bad);
            Flash(msg, bad);
            return;
        }
        ui::PlayLauncherSfx(ui::LauncherSfxCue::kSortie);
        start_game_ = true;
        done_ = true;
    }

    void ShowScreen(Screen s) {
        screen_ = s;
        flash_.clear();
        if (s == Screen::kTitle) {
            if (!Ready() && title_sel_ == 0) title_sel_ = 1;
            else if (Ready() && title_sel_ == 1 && !user_moved_title_) title_sel_ = 0;
        } else if (s == Screen::kSetup) {
            setup_sel_ = Ready() ? 2 : 0;  // READY FOR SORTIE if verified, else BROWSE
        } else if (s == Screen::kMods) {
            mods_sel_ = 0;
            RefreshTextureCount(true);
        } else if (s == Screen::kSettings) {
            settings_.binding = -1;
            settings_.sliding = false;
            settings_.flash.clear();
        } else if (s == Screen::kUpdate) {
            if (update_installing_) {
                update_sel_ = 0;
            } else if (update_checked_ && update_result_.update_available && update_result_.release.HasAsset() &&
                       update_can_install_) {
                update_sel_ = 2;  // focus UPDATE NOW
            } else {
                update_sel_ = 0;  // focus CHECK NOW
            }
            if (!update_checked_ && !update_checking_ && !update_cfg_.github.empty() &&
                !std::getenv("PS2HOST_LAUNCHER_DUMP")) {
                StartUpdateCheck();
            }
        }
    }

    void HandleInput(const std::array<bool, ui::kNavInputs>& edge, const std::array<bool, ui::kNavInputs>& repeated,
                     bool has_mouse, float mx, float my, u32 m_held, u32 m_pressed, float m_wheel, bool m_moved,
                     int stage_w, int stage_h) {
        if (browsing_) return;

        if (screen_ == Screen::kSettings) {
            const float sx = float(stage_w) / float(kDesignW);
            const float sy = float(stage_h) / float(kDesignH);
            if (ui::HandleSettingsInput(settings_, true, edge, repeated, has_mouse, mx * sx, my * sy, m_held, m_pressed,
                                        m_wheel, m_moved, stage_w, stage_h)) {
                ShowScreen(Screen::kTitle);
            }
            return;
        }

        if (has_mouse && (m_pressed != 0 || m_wheel != 0.0f)) {
            NotifyKeyboardMouseActivity();
        }

        auto back_hint_rect = []() -> ui::RectF {
            const ui::RectF foot{36.0f, 672.0f, 1208.0f, 30.0f};
            const auto rects = ui::LayoutFooterHints(
                foot, CurrentPromptStyle(),
                {{ui::HintAction::kSelect, "SELECT"}, {ui::HintAction::kBack, "BACK"}}, 1.0f);
            return rects[1];
        };

        if (screen_ == Screen::kTitle) {
            constexpr int kTitleItems = 6;
            if (repeated[ui::kUp]) {
                title_sel_ = (title_sel_ + kTitleItems - 1) % kTitleItems;
                user_moved_title_ = true;
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kMove);
            }
            if (repeated[ui::kDown]) {
                title_sel_ = (title_sel_ + 1) % kTitleItems;
                user_moved_title_ = true;
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kMove);
            }
            if (edge[ui::kAccept]) ActivateTitleItem(title_sel_);

            if (has_mouse) {
                const bool clicked = (m_pressed & 1u) != 0;
                for (int i = 0; i < kTitleItems; ++i) {
                    const ui::RectF r = TitleMenuItemRect(i);
                    if (r.Contains(mx, my)) {
                        if (m_moved && !clicked && i != title_sel_) {
                            title_sel_ = i;
                            user_moved_title_ = true;
                            ui::PlayLauncherSfx(ui::LauncherSfxCue::kMove);
                        }
                        if (clicked) {
                            title_sel_ = i;
                            user_moved_title_ = true;
                            ActivateTitleItem(i);
                        }
                        break;
                    }
                }
            }
            return;
        }

        if (screen_ == Screen::kSetup) {
            const int count = Ready() ? 4 : 2;  // 0: BROWSE, 1: CHECK, 2: READY FOR SORTIE, 3: SORTIE
            setup_sel_ = std::clamp(setup_sel_, 0, count - 1);
            if (edge[ui::kBack] || (has_mouse && (m_pressed & 4u))) {
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kBack);
                ShowScreen(Screen::kTitle);
                return;
            }
            if (repeated[ui::kUp] || repeated[ui::kLeft]) {
                const int next = (setup_sel_ + count - 1) % count;
                if (next != setup_sel_) {
                    setup_sel_ = next;
                    ui::PlayLauncherSfx(ui::LauncherSfxCue::kMove);
                }
            }
            if (repeated[ui::kDown] || repeated[ui::kRight]) {
                const int next = (setup_sel_ + 1) % count;
                if (next != setup_sel_) {
                    setup_sel_ = next;
                    ui::PlayLauncherSfx(ui::LauncherSfxCue::kMove);
                }
            }
            if (edge[ui::kAccept]) ActivateSetupItem(setup_sel_);

            if (has_mouse) {
                const bool clicked = (m_pressed & 1u) != 0;
                const ui::RectF back_btn = back_hint_rect();
                if (clicked && back_btn.Contains(mx, my)) {
                    ui::PlayLauncherSfx(ui::LauncherSfxCue::kBack);
                    ShowScreen(Screen::kTitle);
                    return;
                }
                for (int i = 0; i < count; ++i) {
                    const ui::RectF r = SetupButtonRect(i);
                    if (r.Contains(mx, my)) {
                        if (m_moved && !clicked && i != setup_sel_) {
                            setup_sel_ = i;
                            ui::PlayLauncherSfx(ui::LauncherSfxCue::kMove);
                        }
                        if (clicked) {
                            setup_sel_ = i;
                            ActivateSetupItem(i);
                        }
                        break;
                    }
                }
            }
            return;
        }

        if (screen_ == Screen::kMods) {
            constexpr int kModsItems = 5;  // 0: HD tex, 1: HD scale, 2: HD fonts, 3: Custom pack, 4: Open folder
            if (edge[ui::kBack] || (has_mouse && (m_pressed & 4u))) {
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kBack);
                ShowScreen(Screen::kTitle);
                return;
            }
            if (repeated[ui::kUp]) {
                mods_sel_ = (mods_sel_ + kModsItems - 1) % kModsItems;
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kMove);
            }
            if (repeated[ui::kDown]) {
                mods_sel_ = (mods_sel_ + 1) % kModsItems;
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kMove);
            }
            if (edge[ui::kAccept] || ((edge[ui::kLeft] || edge[ui::kRight]) && mods_sel_ < 4)) {
                ActivateModsItem(mods_sel_);
            }

            if (has_mouse) {
                const bool clicked = (m_pressed & 1u) != 0;
                const ui::RectF back_btn = back_hint_rect();
                if (clicked && back_btn.Contains(mx, my)) {
                    ui::PlayLauncherSfx(ui::LauncherSfxCue::kBack);
                    ShowScreen(Screen::kTitle);
                    return;
                }
                for (int i = 0; i < kModsItems; ++i) {
                    const ui::RectF r = ModsItemRect(i);
                    if (r.Contains(mx, my)) {
                        if (m_moved && !clicked && i != mods_sel_) {
                            mods_sel_ = i;
                            ui::PlayLauncherSfx(ui::LauncherSfxCue::kMove);
                        }
                        if (clicked) {
                            mods_sel_ = i;
                            ActivateModsItem(i);
                        }
                        break;
                    }
                }
            }
            return;
        }

        if (screen_ == Screen::kUpdate) {
            const int count = UpdateButtonCount();
            update_sel_ = std::clamp(update_sel_, 0, std::max(0, count - 1));
            if (edge[ui::kBack] || (has_mouse && (m_pressed & 4u))) {
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kBack);
                if (update_installing_) {
                    update_cancel_.store(true);
                    Flash("Cancelling download...");
                } else {
                    ShowScreen(Screen::kTitle);
                }
                return;
            }
            if (count > 1) {
                if (repeated[ui::kUp] || repeated[ui::kLeft]) {
                    update_sel_ = (update_sel_ + count - 1) % count;
                    ui::PlayLauncherSfx(ui::LauncherSfxCue::kMove);
                }
                if (repeated[ui::kDown] || repeated[ui::kRight]) {
                    update_sel_ = (update_sel_ + 1) % count;
                    ui::PlayLauncherSfx(ui::LauncherSfxCue::kMove);
                }
            }
            if (edge[ui::kAccept]) ActivateUpdateItem(update_sel_);

            if (has_mouse) {
                const bool clicked = (m_pressed & 1u) != 0;
                const ui::RectF back_btn = back_hint_rect();
                if (clicked && back_btn.Contains(mx, my)) {
                    ui::PlayLauncherSfx(ui::LauncherSfxCue::kBack);
                    if (update_installing_) {
                        update_cancel_.store(true);
                        Flash("Cancelling download...");
                    } else {
                        ShowScreen(Screen::kTitle);
                    }
                    return;
                }
                for (int i = 0; i < count; ++i) {
                    const ui::RectF r = UpdateButtonRect(i, count);
                    if (r.Contains(mx, my)) {
                        if (m_moved && !clicked && i != update_sel_) {
                            update_sel_ = i;
                            ui::PlayLauncherSfx(ui::LauncherSfxCue::kMove);
                        }
                        if (clicked) {
                            update_sel_ = i;
                            ActivateUpdateItem(i);
                        }
                        break;
                    }
                }
            }
        }
    }

    void ActivateTitleItem(int idx) {
        switch (idx) {
            case 0: TriggerSortie(); break;
            case 1:
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kConfirm);
                ShowScreen(Screen::kSetup);
                break;
            case 2:
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kConfirm);
                ShowScreen(Screen::kMods);
                break;
            case 3:
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kConfirm);
                ShowScreen(Screen::kSettings);
                break;
            case 4:
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kConfirm);
                ShowScreen(Screen::kUpdate);
                break;
            case 5:
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kBack);
                start_game_ = false;
                done_ = true;
                break;
        }
    }

    bool CanStartUpdateNow() const {
        return !managed_by_recomplauncher_ && !update_installing_ && !update_checking_ && update_checked_ &&
               update_result_.update_available && update_result_.release.HasAsset() && update_can_install_;
    }

    int UpdateButtonCount() const {
        if (managed_by_recomplauncher_) return 1;  // 0: OPEN RELEASES
        if (update_installing_) return 1;          // 0: CANCEL
        if (CanStartUpdateNow()) return 3;         // 0: CHECK AGAIN, 1: OPEN RELEASE, 2: UPDATE NOW
        return 2;                                  // 0: CHECK NOW, 1: OPEN RELEASES
    }

    void ActivateUpdateItem(int idx) {
        if (managed_by_recomplauncher_) {
            const std::string url = ReleasesUrl();
            if (!url.empty() && updater::OpenUrlWithOs(url)) {
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kConfirm);
                Flash("Opened GitHub releases in your browser.");
            } else {
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kDenied);
                Flash("Could not open browser for " + url, true);
            }
            return;
        }
        if (update_installing_) {
            ui::PlayLauncherSfx(ui::LauncherSfxCue::kBack);
            update_cancel_.store(true);
            Flash("Cancelling download...");
            return;
        }
        if (idx == 0) {
            if (update_checking_) {
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kDenied);
                return;
            }
            ui::PlayLauncherSfx(ui::LauncherSfxCue::kConfirm);
            Flash("Checking GitHub for updates...");
            StartUpdateCheck();
        } else if (idx == 1) {
            const std::string url = ReleasesUrl();
            if (!url.empty() && updater::OpenUrlWithOs(url)) {
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kConfirm);
                Flash("Opened GitHub releases in your browser.");
            } else {
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kDenied);
                Flash("Could not open browser for " + url, true);
            }
        } else if (idx == 2 && CanStartUpdateNow()) {
            ui::PlayLauncherSfx(ui::LauncherSfxCue::kConfirm);
            StartUpdateInstall();
        }
    }

    void ActivateSetupItem(int idx) {
        if (idx == 0) {
            ui::PlayLauncherSfx(ui::LauncherSfxCue::kConfirm);
            StartBrowseDisc();
        } else if (idx == 1) {
            if (disc_.path.empty()) {
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kDenied);
                Flash("Use BROWSE to choose your disc image.", true);
            } else {
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kConfirm);
                StartVerifyDisc(disc_.path, /*auto_save=*/true);
            }
        } else if (idx == 2 && Ready()) {
            ui::PlayLauncherSfx(ui::LauncherSfxCue::kConfirm);
            title_sel_ = 0;
            user_moved_title_ = false;
            ShowScreen(Screen::kTitle);
        } else if (idx == 3 && Ready()) {
            TriggerSortie();
        }
    }

    void ActivateModsItem(int idx) {
        if (idx == 0) {
            if (const ui::CatalogRow* r = ui::FindCatalogRow("hd_textures")) {
                const bool on = ui::IsOnValue(ui::CurrentSettingValue(*r, true));
                ui::ApplySetting(*r, on ? "off" : "on", true);
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kStep);
            }
        } else if (idx == 1) {
            const ui::CatalogRow* hd = ui::FindCatalogRow("hd_textures");
            const ui::CatalogRow* sc = ui::FindCatalogRow("hd_texture_scale");
            if (sc && (!hd || ui::IsOnValue(ui::CurrentSettingValue(*hd, true)))) {
                const std::string cur = ui::CurrentSettingValue(*sc, true);
                ui::ApplySetting(*sc, cur == "4x" ? "2x" : "4x", true);
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kStep);
            } else {
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kDenied);
            }
        } else if (idx == 2) {
            if (const ui::CatalogRow* r = ui::FindCatalogRow("hd_fonts")) {
                const bool on = ui::IsOnValue(ui::CurrentSettingValue(*r, true));
                ui::ApplySetting(*r, on ? "off" : "on", true);
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kStep);
            }
        } else if (idx == 3) {
            if (const ui::CatalogRow* r = ui::FindCatalogRow("texture_pack")) {
                const bool on = ui::IsOnValue(ui::CurrentSettingValue(*r, true));
                ui::ApplySetting(*r, on ? "off" : "on", true);
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kStep);
            }
        } else if (idx == 4) {
            const std::string dir = ResolveTextureDir(*ctx_);
            if (ps2host::OpenFolderWithOs(dir)) {
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kConfirm);
                Flash("Opened texture pack folder.");
            } else {
                ui::PlayLauncherSfx(ui::LauncherSfxCue::kDenied);
                Flash("Could not open folder: " + dir, true);
            }
            RefreshTextureCount(true);
        }
    }

    // -------------------------------------------------------------- Geometry helpers

    static ui::RectF TitleMenuItemRect(int i) {
        return {52.0f, 144.0f + float(i) * 68.0f, 380.0f, 60.0f};
    }

    static ui::RectF UpdateButtonRect(int i, int count) {
        if (count == 1) return {1014.0f, 542.0f, 204.0f, 42.0f};  // CANCEL or OPEN RELEASES
        if (count == 3) {
            if (i == 0) return {640.0f, 542.0f, 178.0f, 42.0f};   // CHECK AGAIN
            if (i == 1) return {830.0f, 542.0f, 194.0f, 42.0f};   // OPEN RELEASE
            return {1036.0f, 542.0f, 182.0f, 42.0f};              // UPDATE NOW
        }
        if (i == 0) return {824.0f, 542.0f, 178.0f, 42.0f};       // CHECK NOW
        return {1014.0f, 542.0f, 204.0f, 42.0f};                  // OPEN RELEASES
    }

    static ui::RectF SetupButtonRect(int i) {
        // 0: BROWSE, 1: CHECK, 2: BACK TO TITLE (READY FOR SORTIE), 3: SORTIE
        if (i == 0) return {996.0f, 148.0f, 114.0f, 42.0f};
        if (i == 1) return {1118.0f, 148.0f, 100.0f, 42.0f};
        if (i == 2) return {866.0f, 542.0f, 204.0f, 42.0f};
        return {1082.0f, 542.0f, 136.0f, 42.0f};
    }

    static ui::RectF ModsItemRect(int i) {
        if (i == 0) return {476.0f, 140.0f, 742.0f, 56.0f};
        if (i == 1) return {476.0f, 198.0f, 742.0f, 44.0f};
        if (i == 2) return {476.0f, 244.0f, 742.0f, 56.0f};
        if (i == 3) return {476.0f, 336.0f, 742.0f, 56.0f};
        return {1018.0f, 540.0f, 200.0f, 42.0f};  // OPEN FOLDER
    }

    // -------------------------------------------------------------- Status messages

    std::string NextStepText(bool* bad) const {
        *bad = false;
        if (disc_.status == DiscStatus::kChecking) return "Checking your disc image...";
        if (disc_.status == DiscStatus::kMissing) return "Choose your disc image in ASSEMBLY to get started.";
        if (disc_.status != DiscStatus::kVerified) {
            *bad = true;
            return disc_.message.empty() ? "The disc image can't be used. Choose it again in ASSEMBLY." : disc_.message;
        }
        return "Ready for sortie. Your disc image is verified.";
    }

    std::string BandText(bool* bad) const {
        *bad = false;
        if (!flash_.empty() && tick_ <= flash_until_) {
            *bad = flash_bad_;
            return flash_;
        }
        if (browsing_) return "Choose your disc image in the file picker...";
        if (screen_ == Screen::kTitle) return NextStepText(bad);
        if (screen_ == Screen::kSetup) {
            if (disc_.status == DiscStatus::kChecking) return "Checking your disc image...";
            if (disc_.status == DiscStatus::kMissing) return "Choose your disc image with BROWSE.";
            if (disc_.status != DiscStatus::kVerified) {
                *bad = true;
                return disc_.message;
            }
            return "The disc checks out. Press SORTIE to launch, or return to the main menu.";
        }
        if (screen_ == Screen::kUpdate) {
            if (managed_by_recomplauncher_) return "RecompLauncher keeps this up to date.";
            if (update_installing_) {
                std::lock_guard<std::mutex> lock(async_lock_);
                return update_progress_.detail.empty() ? "Installing update..." : update_progress_.detail;
            }
            if (update_checking_) return "Checking GitHub for newer releases...";
            if (!update_checked_) return "Press CHECK NOW to check GitHub for updates.";
            if (!update_result_.ok) {
                *bad = true;
                return update_result_.error.empty() ? "Could not check GitHub for updates." : update_result_.error;
            }
            if (update_result_.update_available) {
                if (!update_result_.release.HasAsset()) {
                    return "v" + update_result_.release.version +
                           " is available on GitHub (no automatic package for this platform). Use OPEN RELEASES.";
                }
                if (!update_can_install_) {
                    *bad = true;
                    return update_install_block_reason_.empty()
                               ? "v" + update_result_.release.version + " is available, but this folder isn't writable."
                               : update_install_block_reason_;
                }
                return "v" + update_result_.release.version +
                       " is ready to install. Updating keeps your disc, saves and settings.";
            }
            return "You are running the latest version (v" + update_result_.current_version + ").";
        }
        return "Texture pack changes apply when you sortie (Tab toggles live in-game).";
    }

    // -------------------------------------------------------------- Rendering

    void RenderFrame(std::vector<u32>* out, int stage_w, int stage_h, float tunnel_phase, bool blink_on) {
        const std::vector<u32>& bg = ui::GetSpaceBackdrop(stage_w, stage_h);
        out->resize(bg.size());
        std::memcpy(out->data(), bg.data(), bg.size() * sizeof(u32));
        ui::Canvas cv{stage_w, stage_h, out};
        ui::DrawTunnelRings(cv, tunnel_phase);

        if (screen_ == Screen::kSettings) {
            ui::RenderSettingsOnCanvas(cv, settings_, true);
            return;
        }
        const float s = std::min(float(stage_w) / float(kDesignW), float(stage_h) / float(kDesignH));
        if (screen_ == Screen::kTitle) RenderTitle(cv, s, blink_on);
        else if (screen_ == Screen::kSetup) RenderSetup(cv, s);
        else if (screen_ == Screen::kMods) RenderMods(cv, s);
        else if (screen_ == Screen::kUpdate) RenderUpdate(cv, s);
    }

    void DrawFooter(ui::Canvas& cv, float s, const std::string& left_text, bool show_back) {
        const auto S = [&](float v) { return v * s; };
        const auto Px = [&](float v) { return std::max(8, int(std::round(v * s))); };
        const ui::RectF foot{S(36.0f), S(672.0f), S(1208.0f), S(30.0f)};
        std::vector<ui::FooterHintItem> items = {{ui::HintAction::kSelect, "SELECT"}};
        if (show_back) items.push_back({ui::HintAction::kBack, "BACK"});
        const std::vector<ui::RectF> rects = ui::DrawFooterHints(cv, foot, CurrentPromptStyle(), items, s);
        const float left_max_w =
            rects.empty() ? S(860.0f) : std::max(S(160.0f), rects.front().x - foot.x - S(20.0f));
        ui::DrawTextCenteredV(cv, ui::kRajdhani600, Px(15), S(0.6f), left_text, foot.x, foot.y, foot.h, ui::kMute,
                              left_max_w);
    }

    void RenderTitle(ui::Canvas& cv, float s, bool blink_on) {
        const auto S = [&](float v) { return v * s; };
        const auto Px = [&](float v) { return std::max(8, int(std::round(v * s))); };
        const auto I = [&](float v) { return int(std::round(v * s)); };
        const auto B = [&](float v) { return std::max(1, int(std::round(v * s))); };
        const auto R = [&](const ui::RectF& r) -> ui::RectF { return {r.x * s, r.y * s, r.w * s, r.h * s}; };

        // Brand top-left (icon + PHOBOS + version).
        BrandArt& art = Art();
        const int icon_sz = std::max(16, I(64.0f));
        const DecodedImage& icon_img = art.IconAt(icon_sz);
        if (!icon_img.rgba.empty()) {
            cv.BlitRgba1To1(I(52.0f), I(40.0f), icon_img.rgba.data(), icon_img.w, icon_img.h);
        }
        ui::DrawTextCenteredV(cv, ui::kOrbitron900, Px(21), S(2.0f), "PHOBOS", S(130.0f), S(46.0f), S(28.0f),
                              ui::kText);
        ui::DrawTextCenteredV(cv, ui::kRajdhani600, Px(14), S(3.2f), "AC2 RECOMP \xc2\xb7 V" + ui::ToUpper(ctx_->game_version),
                              S(130.0f), S(74.0f), S(22.0f), ui::kMute);

        // Compute PARTS tag (HD 4X / HD 2X / HD FONT / PACK / OFF).
        const ui::CatalogRow* hd_row = ui::FindCatalogRow("hd_textures");
        const ui::CatalogRow* hd_sc_row = ui::FindCatalogRow("hd_texture_scale");
        const ui::CatalogRow* hf_row = ui::FindCatalogRow("hd_fonts");
        const ui::CatalogRow* tp_row = ui::FindCatalogRow("texture_pack");
        const bool hd_on = hd_row ? ui::IsOnValue(ui::CurrentSettingValue(*hd_row, true)) : true;
        const std::string hd_scale = hd_sc_row ? ui::ToUpper(ui::CurrentSettingValue(*hd_sc_row, true)) : "4X";
        const bool hf_on = hf_row ? ui::IsOnValue(ui::CurrentSettingValue(*hf_row, true)) : true;
        const bool tp_on = tp_row ? ui::IsOnValue(ui::CurrentSettingValue(*tp_row, true)) : true;
        int tex_files = 0;
        {
            std::lock_guard<std::mutex> lock(async_lock_);
            tex_files = tex_files_;
        }
        const bool parts_active = hd_on || hf_on || (tp_on && tex_files > 0);
        const std::string parts_tag =
            hd_on ? ("HD " + hd_scale) : (hf_on ? "HD FONT" : (tp_on && tex_files > 0 ? "PACK" : "OFF"));

        // Left menu (01..06).
        struct MenuItem {
            const char* num;
            const char* key;
            const char* sub;
            bool dim;
            std::string tag;
            ui::Rgba tag_col;
        };
        std::string upd_tag;
        ui::Rgba upd_col = ui::kMute;
        if (update_installing_) {
            upd_tag = "UPDATING";
            upd_col = ui::kAmber;
        } else if (update_checking_) {
            upd_tag = "CHECKING";
            upd_col = ui::kAmber;
        } else if (update_checked_ && update_result_.ok && update_result_.update_available) {
            upd_tag = "V" + ui::ToUpper(update_result_.release.version);
            upd_col = ui::kMars;
        } else if (update_checked_ && update_result_.ok) {
            upd_tag = "LATEST";
            upd_col = ui::kOk;
        }
        const MenuItem items[6] = {
            {"01", "SORTIE", "Play the game", !Ready(), "", ui::kMute},
            {"02", "ASSEMBLY", "Disc image setup", false, "", ui::kMute},
            {"03", "PARTS", "Mods and textures", false, parts_tag, parts_active ? ui::kMars : ui::kMute},
            {"04", "SYSTEM", "Display, graphics, controls", false, "", ui::kMute},
            {"05", "UPDATES", "GitHub releases & version", false, upd_tag, upd_col},
            {"06", "EXIT", "Close the launcher", false, "", ui::kMute},
        };
        const int num_px = Px(12);
        const int key_px = Px(21);
        const int sub_px = Px(15);
        const int tag_px = Px(12);
        for (int i = 0; i < 6; ++i) {
            const ui::RectF r = R(TitleMenuItemRect(i));
            const bool sel = (i == title_sel_);
            const ui::Rgba fill_l = sel ? ui::Rgba{63, 180, 255, 108} : ui::Rgba{9, 32, 44, 118};
            const ui::Rgba fill_r = sel ? ui::Rgba{63, 180, 255, 22} : ui::Rgba{9, 32, 44, 118};
            const ui::Rgba border = sel ? ui::kIce : ui::kLineDim;
            cv.DrawMenuCutBox(r.x, r.y, r.w, r.h, S(12.0f), fill_l, fill_r, border,
                              std::max(1.0f, (sel ? 1.4f : 1.0f) * s));

            if (sel) {
                const ui::Canvas::Pt tri[3] = {
                    {r.x + S(6.0f), r.y + r.h * 0.5f - S(8.0f)},
                    {r.x + S(16.0f), r.y + r.h * 0.5f},
                    {r.x + S(6.0f), r.y + r.h * 0.5f + S(8.0f)},
                };
                cv.FillPolygon(tri, 3, ui::kAmber);
            }
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, num_px, S(0.8f), items[i].num, r.x + S(24.0f), r.y, r.h,
                                  ui::kLine);
            const ui::Rgba key_col = items[i].dim ? ui::Rgba{95, 122, 138, 255}
                                   : sel          ? ui::kWhite
                                                  : ui::Rgba{207, 230, 240, 255};
            ui::DrawTextCenteredV(cv, ui::kOrbitron900, key_px, S(2.6f), items[i].key, r.x + S(60.0f), r.y + S(7.0f),
                                  S(26.0f), key_col);
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, sub_px, S(0.8f), items[i].sub, r.x + S(60.0f), r.y + S(33.0f),
                                  S(20.0f), ui::kMute);

            if (!items[i].tag.empty()) {
                const ui::Rgba tc = items[i].tag_col;
                const float tw = ui::MeasureText(ui::kRajdhani700, tag_px, S(2.0f), items[i].tag) + S(18.0f);
                const float th = S(22.0f);
                const float tx = r.x + r.w - tw - S(18.0f);
                const float ty = r.y + (r.h - th) * 0.5f;
                cv.StrokeRect(int(std::round(tx)), int(std::round(ty)), int(std::round(tw)), int(std::round(th)), tc,
                              B(1));
                ui::DrawTextCentered(cv, ui::kRajdhani700, tag_px, S(2.0f), items[i].tag, tx, ty, tw, th, tc);
            }
        }

        // Hero mission patch centered in right area (x=480..1244, y=96..408).
        const int patch_sz_i = std::max(32, I(296.0f));
        const DecodedImage& patch_img = art.PatchAt(patch_sz_i);
        if (!patch_img.rgba.empty()) {
            const float patch_sz = float(patch_sz_i);
            const float px = S(480.0f) + (S(764.0f) - patch_sz) * 0.5f;
            const float py = S(102.0f);
            cv.FillCircleAA(px + patch_sz * 0.5f, py + patch_sz * 0.5f + S(8.0f), patch_sz * 0.45f, {0, 0, 0, 88});
            cv.BlitRgba1To1(int(std::round(px)), int(std::round(py)), patch_img.rgba.data(), patch_img.w, patch_img.h);
        }

        // Bottom readout panels (x=520..1204, y=418, h=190).
        const ui::RectF stat_p{S(520.0f), S(418.0f), S(348.0f), S(190.0f)};
        const ui::RectF ready_p{S(886.0f), S(418.0f), S(318.0f), S(190.0f)};
        cv.DrawChamferPanel(stat_p.x, stat_p.y, stat_p.w, stat_p.h, S(16.0f), ui::kPanelBg, ui::kLine, true, s);
        cv.DrawChamferPanel(ready_p.x, ready_p.y, ready_p.w, ready_p.h, S(16.0f), ui::kPanelBg, ui::kLine, true, s);

        // Status panel header badge & rows.
        cv.DrawRightSlantBox(stat_p.x + S(18.0f), stat_p.y + S(12.0f), S(114.0f), S(26.0f), S(13.0f),
                             {44, 159, 196, 95}, {44, 159, 196, 70}, ui::kLine, std::max(1.0f, 1.1f * s));
        ui::DrawTextCenteredV(cv, ui::kRajdhani700, Px(14), S(2.2f), "STATUS", stat_p.x + S(30.0f), stat_p.y + S(12.0f),
                              S(26.0f), ui::kWhite);

        const ui::Rgba disc_col = disc_.status == DiscStatus::kVerified ? ui::kOk
                                : (disc_.status == DiscStatus::kMissing || disc_.status == DiscStatus::kChecking)
                                      ? ui::kAmber
                                      : ui::kMars;

        struct StatRow {
            const char* k;
            std::string v;
            ui::Rgba vc;
        };
        const bool upd_avail = update_checked_ && update_result_.ok && update_result_.update_available;
        const std::string build_val =
            upd_avail ? ("V" + ui::ToUpper(update_result_.release.version) + " AVAIL")
                      : ("V" + ui::ToUpper(ctx_->game_version) + " READY");
        const ui::Rgba build_col = upd_avail ? ui::kAmber : ui::kOk;
        const StatRow stats[4] = {
            {"DISC IMAGE", DiscStatusWord(disc_.status), disc_col},
            {"REGION", disc_.region.empty() ? "-" : disc_.region, ui::kWhite},
            {"NATIVE BUILD", build_val, build_col},
            {"RENDERER", "VULKAN", ui::kWhite},
        };
        const int stat_k_px = Px(17);
        const int stat_v_px = Px(13);
        for (int i = 0; i < 4; ++i) {
            const float ry = stat_p.y + S(48.0f) + float(i) * S(32.0f);
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, stat_k_px, S(1.2f), stats[i].k, stat_p.x + S(18.0f), ry,
                                  S(28.0f), {191, 224, 238, 255});
            const float vw = ui::MeasureText(ui::kOrbitron700, stat_v_px, S(0.8f), stats[i].v);
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, stat_v_px, S(0.8f), stats[i].v,
                                  stat_p.x + stat_p.w - S(18.0f) - vw, ry, S(28.0f), stats[i].vc);
        }

        // Ready panel: blinking status pill + big FPS + settings summary note.
        const ui::Rgba pill_col = Ready() ? ui::kOk
                                : disc_.status == DiscStatus::kChecking ? ui::kAmber
                                                                        : ui::kMars;
        const char* pill_txt = Ready() ? "SYSTEM READY"
                             : disc_.status == DiscStatus::kChecking ? "CHECKING DISC"
                                                                     : "DISC NEEDED";
        const float rx0 = ready_p.x + S(22.0f);
        cv.FillRect(int(std::round(rx0)), int(std::round(ready_p.y + S(38.0f))), B(10), B(10),
                    ui::WithAlpha(pill_col, blink_on ? 255 : 68));
        ui::DrawTextCenteredV(cv, ui::kRajdhani700, Px(15), S(2.8f), pill_txt, rx0 + S(18.0f), ready_p.y + S(30.0f),
                              S(26.0f), pill_col);

        // Big FPS figure (matches index.html #t-big: raw value for numeric caps, short label otherwise).
        const ui::CatalogRow* fr = ui::FindCatalogRow("frame_rate");
        const std::string fr_val = fr ? ui::CurrentSettingValue(*fr, true) : "60";
        bool digits_only = !fr_val.empty();
        for (char ch : fr_val) {
            if (ch < '0' || ch > '9') digits_only = false;
        }
        std::string fr_big = digits_only ? fr_val
                           : (fr_val == "display" ? "DISPLAY"
                              : fr_val == "unlocked" ? "UNLOCKED"
                              : ui::ToUpper(fr ? ui::DisplaySettingLabel(*fr, fr_val) : fr_val));
        const int big_px = Px(digits_only ? 54.0f : (fr_big.size() > 8 ? 24.0f : 30.0f));
        const float big_w = ui::MeasureText(ui::kOrbitron900, big_px, S(1.0f), fr_big);
        ui::DrawTextCenteredV(cv, ui::kOrbitron900, big_px, S(1.0f), fr_big, rx0, ready_p.y + S(66.0f), S(64.0f),
                              ui::kCyan, ready_p.w - S(92.0f));
        ui::DrawTextCenteredV(cv, ui::kOrbitron700, Px(15), S(2.4f), "FPS",
                              rx0 + std::min(big_w, ready_p.w - S(92.0f)) + S(10.0f), ready_p.y + S(92.0f), S(26.0f),
                              ui::kIce);

        // Summary line: resolution · aspect · Fullscreen/Windowed · HDR.
        const ui::CatalogRow* res_r = ui::FindCatalogRow("resolution");
        const ui::CatalogRow* asp_r = ui::FindCatalogRow("aspect");
        const ui::CatalogRow* fs_r = ui::FindCatalogRow("fullscreen");
        const ui::CatalogRow* hdr_r = ui::FindCatalogRow("hdr");
        std::string note;
        auto add_note = [&](const std::string& part) {
            if (part.empty()) return;
            if (!note.empty()) note += " \xc2\xb7 ";
            note += part;
        };
        if (res_r) add_note(ui::DisplaySettingLabel(*res_r, ui::CurrentSettingValue(*res_r, true)));
        if (asp_r) add_note(ui::DisplaySettingLabel(*asp_r, ui::CurrentSettingValue(*asp_r, true)));
        if (fs_r) add_note(ui::IsOnValue(ui::CurrentSettingValue(*fs_r, true)) ? "Fullscreen" : "Windowed");
        if (hdr_r && ui::IsOnValue(ui::CurrentSettingValue(*hdr_r, true))) add_note("HDR");
        ui::DrawTextCenteredV(cv, ui::kRajdhani600, Px(16), S(0.4f), note, rx0, ready_p.y + S(140.0f), S(26.0f),
                              ui::kNoteText, ready_p.w - S(44.0f));

        bool band_bad = false;
        const std::string band_txt = BandText(&band_bad);
        ui::DrawBand(cv, {S(36.0f), S(622.0f), S(1208.0f), S(38.0f)}, band_txt, band_bad, s);
        DrawFooter(cv, s, "Requires your own disc image \xc2\xb7 no game assets included", false);
    }

    void RenderSetup(ui::Canvas& cv, float s) {
        const auto S = [&](float v) { return v * s; };
        const auto Px = [&](float v) { return std::max(8, int(std::round(v * s))); };
        const auto I = [&](float v) { return int(std::round(v * s)); };
        const auto B = [&](float v) { return std::max(1, int(std::round(v * s))); };
        const auto R = [&](const ui::RectF& r) -> ui::RectF { return {r.x * s, r.y * s, r.w * s, r.h * s}; };

        ui::DrawHeaderStrip(cv, "ASSEMBLY", "DISC", s);

        // Left lead column.
        cv.DrawRightSlantBox(S(52.0f), S(96.0f), S(138.0f), S(26.0f), S(13.0f), {44, 159, 196, 95}, {44, 159, 196, 70},
                             ui::kLine, std::max(1.0f, 1.1f * s));
        ui::DrawTextCenteredV(cv, ui::kRajdhani700, Px(14), S(2.2f), "DISC IMAGE", S(64.0f), S(96.0f), S(26.0f),
                              ui::kWhite);
        ui::DrawTextCenteredV(cv, ui::kOrbitron900, Px(26), S(2.0f), "SELECT YOUR DISC", S(52.0f), S(134.0f), S(34.0f),
                              ui::kWhite);
        cv.FillRectGradH(I(52), I(178), I(120), B(3), ui::kMars, {255, 106, 47, 0});

        float ly = S(196.0f);
        ly = ui::DrawTextWrapped(cv, ui::kRajdhani600, Px(17), S(23.0f),
                                 "Choose the ISO or CHD you dumped from your own PlayStation 2 disc. Nothing is "
                                 "downloaded or sent anywhere.",
                                 S(52.0f), ly, S(360.0f), S(120.0f), ui::kNoteText);
        ui::DrawTextWrapped(cv, ui::kRajdhani600, Px(17), S(23.0f),
                            "The port reads all game data directly from your disc image. Your choice is saved in "
                            "pc_settings.ini.",
                            S(52.0f), ly + S(12.0f), S(360.0f), S(120.0f), ui::kNoteText);

        // Main panel (450, 96, 794, 512).
        cv.DrawChamferPanel(S(450.0f), S(96.0f), S(794.0f), S(512.0f), S(16.0f), ui::kPanelBg, ui::kLine, true, s);
        ui::DrawTextCenteredV(cv, ui::kOrbitron700, Px(13), S(2.8f), "DISC IMAGE", S(476.0f), S(118.0f), S(22.0f),
                              ui::kIce);
        const std::string want = ui::ToUpper(ctx_->game_title) + " / " + ui::ToUpper(ctx_->game_executable);
        const int want_px = Px(12);
        const float ww = ui::MeasureText(ui::kOrbitron700, want_px, S(2.0f), want);
        ui::DrawTextCenteredV(cv, ui::kOrbitron700, want_px, S(2.0f), want, S(1218.0f) - ww, S(118.0f), S(22.0f),
                              ui::kMute);

        // Path readout well + BROWSE + CHECK buttons.
        cv.FillRect(I(476), I(148), I(510), I(42), ui::kWell);
        cv.StrokeRect(I(476), I(148), I(510), I(42), ui::kLine, B(1));
        const int path_px = Px(17);
        const float path_max_w = S(482.0f);
        std::string shown_path = disc_.path.empty() ? "No disc image selected (.iso, .chd, .cue, .bin)" : disc_.path;
        if (!disc_.path.empty() && ui::MeasureText(ui::kRajdhani600, path_px, S(0.5f), shown_path) > path_max_w) {
            // Keep the filename at the end visible (matches index.html scrollLeft = scrollWidth).
            while (shown_path.size() > 16 &&
                   ui::MeasureText(ui::kRajdhani600, path_px, S(0.5f), "..." + shown_path) > path_max_w) {
                shown_path.erase(0, 1);
            }
            shown_path = "..." + shown_path;
        }
        ui::DrawTextCenteredV(cv, ui::kRajdhani600, path_px, S(0.5f), shown_path, S(490.0f), S(148.0f), S(42.0f),
                              disc_.path.empty() ? ui::Rgba{85, 120, 138, 255} : ui::kWhite, path_max_w);

        const int btn_px = Px(14);
        auto draw_btn = [&](int idx, const char* label, bool primary) {
            const ui::RectF b = R(SetupButtonRect(idx));
            const bool sel = (setup_sel_ == idx);
            if (primary) {
                cv.DrawSlantBox(b.x, b.y, b.w, b.h, S(10.0f), ui::kMars2, sel ? ui::kAmber : ui::kMars,
                                std::max(1.0f, (sel ? 2.0f : 1.1f) * s), &ui::kMars);
            } else {
                cv.DrawSlantBox(b.x, b.y, b.w, b.h, S(10.0f),
                                sel ? ui::Rgba{63, 180, 255, 145} : ui::Rgba{44, 159, 196, 78},
                                sel ? ui::kAmber : ui::kLine, std::max(1.0f, (sel ? 2.0f : 1.1f) * s));
            }
            ui::DrawTextCentered(cv, ui::kOrbitron700, btn_px, S(1.8f), label, b.x, b.y, b.w, b.h,
                                 (primary || sel) ? ui::kWhite : ui::kText);
        };
        draw_btn(0, "BROWSE", false);
        draw_btn(1, "CHECK", false);

        // Verification checklist rows.
        enum DotState { kDotWait, kDotRun, kDotDone, kDotFail };
        const int chk_l_px = Px(18);
        const int chk_r_px = Px(14);
        auto draw_check_row = [&](float y, DotState st, const char* label, const std::string& right) {
            cv.FillRect(I(476), int(std::round(y + S(44.0f))), I(742), B(1), {63, 180, 255, 36});
            const ui::Rgba dot_col = st == kDotDone ? ui::kOk
                                   : st == kDotRun  ? ui::kAmber
                                   : st == kDotFail ? ui::kMars
                                                    : ui::kMute;
            if (st == kDotWait) cv.StrokeRect(I(480), int(std::round(y + S(16.0f))), B(12), B(12), dot_col, B(1));
            else cv.FillRect(I(480), int(std::round(y + S(16.0f))), B(12), B(12), dot_col);
            const ui::Rgba text_col = st == kDotWait ? ui::WithAlpha(ui::kText, 130) : ui::kText;
            const ui::Rgba right_col = st == kDotFail ? ui::kMars
                                     : st == kDotWait ? ui::WithAlpha(ui::kWhite, 130)
                                                      : ui::kWhite;
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, chk_l_px, S(0.8f), label, S(506.0f), y, S(44.0f), text_col);
            const float rw = ui::MeasureText(ui::kOrbitron700, chk_r_px, S(0.8f), right);
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, chk_r_px, S(0.8f), right, S(1214.0f) - rw, y, S(44.0f),
                                  right_col);
        };

        char size_buf[32] = "-";
        if (disc_.has_size) std::snprintf(size_buf, sizeof size_buf, "%.2f GB", double(disc_.size) / 1e9);
        else if (disc_.status == DiscStatus::kNotFound) std::snprintf(size_buf, sizeof size_buf, "NOT FOUND");

        const DotState found_st = disc_.status == DiscStatus::kChecking ? kDotRun
                                : disc_.has_size                        ? kDotDone
                                : disc_.status == DiscStatus::kNotFound ? kDotFail
                                                                        : kDotWait;
        const bool boot_ok = !disc_.boot.empty() && ui::ToUpper(disc_.boot) == ui::ToUpper(ctx_->game_executable);
        const DotState boot_st = disc_.status == DiscStatus::kChecking ? kDotRun
                               : disc_.boot.empty()                    ? kDotWait
                               : boot_ok                               ? kDotDone
                                                                       : kDotFail;
        const DotState reg_st = disc_.region.empty() ? kDotWait : (boot_ok ? kDotDone : kDotWait);

        float cy = S(208.0f);
        draw_check_row(cy, found_st, "Disc image found", size_buf);
        cy += S(46.0f);
        draw_check_row(cy, boot_st, "PlayStation 2 boot executable", disc_.boot.empty() ? "-" : disc_.boot);
        cy += S(46.0f);
        draw_check_row(cy, reg_st, "Region", disc_.region.empty() ? "-" : disc_.region);
        cy += S(46.0f);
        if (!disc_.sha256.empty()) {
            const DotState hash_st = disc_.status == DiscStatus::kVerified ? kDotDone : kDotFail;
            draw_check_row(cy, hash_st, "Executable checksum (SHA-256)", disc_.sha256.substr(0, 12) + "...");
            cy += S(46.0f);
        }
        if (!disc_.message.empty()) {
            ui::DrawTextWrapped(cv, ui::kRajdhani600, Px(16), S(22.0f), disc_.message, S(480.0f), cy + S(12.0f),
                                S(734.0f), S(64.0f), disc_.status == DiscStatus::kVerified ? ui::kOk : ui::kNoteText);
        }

        if (Ready()) {
            draw_btn(2, "MAIN MENU", false);
            draw_btn(3, "SORTIE", true);
        }

        bool band_bad = false;
        const std::string band_txt = BandText(&band_bad);
        ui::DrawBand(cv, {S(36.0f), S(622.0f), S(1208.0f), S(38.0f)}, band_txt, band_bad, s);
        DrawFooter(cv, s, "The disc path is saved in pc_settings.ini beside the executable", true);
    }

    void RenderMods(ui::Canvas& cv, float s) {
        const auto S = [&](float v) { return v * s; };
        const auto Px = [&](float v) { return std::max(8, int(std::round(v * s))); };
        const auto I = [&](float v) { return int(std::round(v * s)); };
        const auto B = [&](float v) { return std::max(1, int(std::round(v * s))); };
        const auto R = [&](const ui::RectF& r) -> ui::RectF { return {r.x * s, r.y * s, r.w * s, r.h * s}; };

        ui::DrawHeaderStrip(cv, "PARTS", "MODS", s);

        const ui::CatalogRow* hd_r = ui::FindCatalogRow("hd_textures");
        const ui::CatalogRow* sc_r = ui::FindCatalogRow("hd_texture_scale");
        const ui::CatalogRow* hf_r = ui::FindCatalogRow("hd_fonts");
        const ui::CatalogRow* tp_r = ui::FindCatalogRow("texture_pack");
        const bool hd_on = hd_r ? ui::IsOnValue(ui::CurrentSettingValue(*hd_r, true)) : true;
        const std::string hd_sc = sc_r ? ui::ToUpper(ui::CurrentSettingValue(*sc_r, true)) : "4X";
        const bool hf_on = hf_r ? ui::IsOnValue(ui::CurrentSettingValue(*hf_r, true)) : true;
        const bool tp_on = tp_r ? ui::IsOnValue(ui::CurrentSettingValue(*tp_r, true)) : true;

        std::string tex_dir;
        bool tex_exists = false;
        int tex_files = 0;
        {
            std::lock_guard<std::mutex> lock(async_lock_);
            tex_dir = tex_dir_;
            tex_exists = tex_exists_;
            tex_files = tex_files_;
        }
        if (tex_dir.empty()) tex_dir = ResolveTextureDir(*ctx_);

        // Left lead column.
        cv.DrawRightSlantBox(S(52.0f), S(96.0f), S(220.0f), S(26.0f), S(13.0f), {44, 159, 196, 95}, {44, 159, 196, 70},
                             ui::kLine, std::max(1.0f, 1.1f * s));
        ui::DrawTextCenteredV(cv, ui::kRajdhani700, Px(14), S(2.2f), "BUILT-IN & CUSTOM MODS", S(64.0f), S(96.0f),
                              S(26.0f), ui::kWhite);
        ui::DrawTextCenteredV(cv, ui::kOrbitron900, Px(26), S(2.0f), "MODS & TEXTURES", S(52.0f), S(134.0f), S(34.0f),
                              ui::kWhite);
        cv.FillRectGradH(I(52), I(178), I(120), B(3), ui::kMars, {255, 106, 47, 0});

        float ly = S(196.0f);
        ly = ui::DrawTextWrapped(cv, ui::kRajdhani600, Px(17), S(23.0f),
                                 "The built-in HD Texture Pack upscales every game texture on the GPU with "
                                 "neural/edge-aware super-resolution, mipmaps and 16x anisotropic filtering, "
                                 "including custom AC paint schemes.",
                                 S(52.0f), ly, S(360.0f), S(130.0f), ui::kNoteText);
        ly = ui::DrawTextWrapped(cv, ui::kRajdhani600, Px(17), S(23.0f),
                                 "HD UI Fonts (Phobos Type) replaces AC2's low-res menu, dialogue, and HUD fonts "
                                 "with crisp high-res typography closely matching the original game.",
                                 S(52.0f), ly + S(10.0f), S(360.0f), S(105.0f), ui::kNoteText);
        const std::string where_txt =
            tex_exists ? (std::to_string(tex_files) + " custom pack file" + (tex_files == 1 ? "" : "s") + " found.")
                       : "No custom pack folder yet. OPEN FOLDER creates it.";
        ui::DrawTextWrapped(cv, ui::kRajdhani600, Px(16), S(22.0f), where_txt, S(52.0f), ly + S(10.0f), S(360.0f),
                            S(60.0f), ui::kIce);

        // Main panel (450, 96, 794, 512).
        cv.DrawChamferPanel(S(450.0f), S(96.0f), S(794.0f), S(512.0f), S(16.0f), ui::kPanelBg, ui::kLine, true, s);

        const int sec_l_px = Px(13);
        const int sec_r_px = Px(12);
        auto draw_section_label = [&](float y, const char* left, const char* right) {
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, sec_l_px, S(2.8f), left, S(476.0f), y, S(22.0f), ui::kIce);
            const float rw = ui::MeasureText(ui::kOrbitron700, sec_r_px, S(2.0f), right);
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, sec_r_px, S(2.0f), right, S(1218.0f) - rw, y, S(22.0f),
                                  ui::kMute);
        };

        auto draw_switch = [&](float x, float y, bool on) {
            const int sx = int(std::round(x)), sy = int(std::round(y));
            cv.FillRect(sx, sy, I(46), I(22), ui::kWell);
            cv.StrokeRect(sx, sy, I(46), I(22), ui::kLine, B(1));
            cv.FillRect(sx + (on ? I(23) : I(3)), sy + I(3), I(18), I(14),
                        on ? ui::kIce : ui::Rgba{51, 84, 102, 255});
        };

        draw_section_label(S(112.0f), "BUILT-IN MODS", "GPU + FONTS");
        const int row_t_px = Px(18);
        const int row_sub_px = Px(13);
        const int row_st_px = Px(14);
        const int bdr = B(1);

        // Row 0: HD Texture Pack toggle.
        {
            const ui::RectF r = R(ModsItemRect(0));
            const bool sel = (mods_sel_ == 0);
            if (sel) cv.FillRectGradH(int(r.x), int(r.y), int(r.w), int(r.h) - bdr, {63, 180, 255, 86}, {63, 180, 255, 10});
            cv.FillRect(int(r.x), int(r.y + r.h) - bdr, int(r.w), bdr, {63, 180, 255, 36});
            draw_switch(r.x + S(8.0f), r.y + S(17.0f), hd_on);
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, row_t_px, S(0.8f), "HD Texture Pack", r.x + S(68.0f),
                                  r.y + S(6.0f), S(22.0f), sel ? ui::kWhite : ui::kText);
            const float nw = ui::MeasureText(ui::kRajdhani600, row_t_px, S(0.8f), "HD Texture Pack");
            const float bx = r.x + S(68.0f) + nw + S(10.0f);
            const float by = r.y + S(8.0f);
            cv.FillRect(int(std::round(bx)), int(std::round(by)), I(74), I(18), {44, 159, 196, 46});
            cv.StrokeRect(int(std::round(bx)), int(std::round(by)), I(74), I(18), ui::kLine, bdr);
            ui::DrawTextCentered(cv, ui::kOrbitron700, Px(10), S(1.2f), "BUILT-IN", bx, by, S(74.0f), S(18.0f),
                                 ui::kIce);
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, row_sub_px, S(0.4f),
                                  "Upscales all decoded textures on the GPU (no extra disc assets needed).",
                                  r.x + S(68.0f), r.y + S(30.0f), S(20.0f), ui::kMute);
            const std::string st_txt = hd_on ? (hd_sc + " ON") : "OFF";
            const float sw = ui::MeasureText(ui::kOrbitron700, row_st_px, S(1.0f), st_txt);
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, row_st_px, S(1.0f), st_txt, r.x + r.w - sw - S(8.0f), r.y, r.h,
                                  hd_on ? ui::kWhite : ui::kMute);
        }

        // Row 1: Upscale resolution (4X / 2X).
        {
            const ui::RectF r = R(ModsItemRect(1));
            const bool sel = (mods_sel_ == 1);
            if (sel) cv.FillRectGradH(int(r.x), int(r.y), int(r.w), int(r.h) - bdr, {63, 180, 255, 86}, {63, 180, 255, 10});
            cv.FillRect(int(r.x), int(r.y + r.h) - bdr, int(r.w), bdr, {63, 180, 255, 36});
            const u8 alpha = hd_on ? 255 : 120;
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, Px(17), S(0.8f), "Upscale resolution", r.x + S(8.0f), r.y, r.h,
                                  ui::WithAlpha(sel ? ui::kWhite : ui::kText, alpha));
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, row_sub_px, S(0.4f), "4x is sharpest; 2x uses less VRAM",
                                  r.x + S(178.0f), r.y, r.h, ui::WithAlpha(ui::kMute, alpha));
            const float sw = ui::MeasureText(ui::kOrbitron700, row_st_px, S(1.0f), hd_sc);
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, row_st_px, S(1.0f), hd_sc, r.x + r.w - sw - S(8.0f), r.y, r.h,
                                  ui::WithAlpha(ui::kWhite, alpha));
        }

        // Row 2: HD UI Fonts (Phobos Type) toggle.
        {
            const ui::RectF r = R(ModsItemRect(2));
            const bool sel = (mods_sel_ == 2);
            if (sel) cv.FillRectGradH(int(r.x), int(r.y), int(r.w), int(r.h) - bdr, {63, 180, 255, 86}, {63, 180, 255, 10});
            cv.FillRect(int(r.x), int(r.y + r.h) - bdr, int(r.w), bdr, {63, 180, 255, 36});
            draw_switch(r.x + S(8.0f), r.y + S(17.0f), hf_on);
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, row_t_px, S(0.8f), "HD UI Fonts (Phobos Type)", r.x + S(68.0f),
                                  r.y + S(6.0f), S(22.0f), sel ? ui::kWhite : ui::kText);
            const float nw = ui::MeasureText(ui::kRajdhani600, row_t_px, S(0.8f), "HD UI Fonts (Phobos Type)");
            const float bx = r.x + S(68.0f) + nw + S(10.0f);
            const float by = r.y + S(8.0f);
            cv.FillRect(int(std::round(bx)), int(std::round(by)), I(74), I(18), {44, 159, 196, 46});
            cv.StrokeRect(int(std::round(bx)), int(std::round(by)), I(74), I(18), ui::kLine, bdr);
            ui::DrawTextCentered(cv, ui::kOrbitron700, Px(10), S(1.2f), "BUILT-IN", bx, by, S(74.0f), S(18.0f),
                                 ui::kIce);
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, row_sub_px, S(0.4f),
                                  "Replaces low-res PS2 menu, dialogue, and HUD fonts with custom HD typography.",
                                  r.x + S(68.0f), r.y + S(30.0f), S(20.0f), ui::kMute);
            const char* st_txt = hf_on ? "ON" : "OFF";
            const float sw = ui::MeasureText(ui::kOrbitron700, row_st_px, S(1.0f), st_txt);
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, row_st_px, S(1.0f), st_txt, r.x + r.w - sw - S(8.0f), r.y, r.h,
                                  hf_on ? ui::kWhite : ui::kMute);
        }

        draw_section_label(S(310.0f), "CUSTOM TEXTURE PACK", "PCSX2 FORMAT");

        // Row 3: Custom texture pack toggle.
        {
            const ui::RectF r = R(ModsItemRect(3));
            const bool sel = (mods_sel_ == 3);
            if (sel) cv.FillRectGradH(int(r.x), int(r.y), int(r.w), int(r.h) - bdr, {63, 180, 255, 86}, {63, 180, 255, 10});
            cv.FillRect(int(r.x), int(r.y + r.h) - bdr, int(r.w), bdr, {63, 180, 255, 36});
            draw_switch(r.x + S(8.0f), r.y + S(17.0f), tp_on);
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, row_t_px, S(0.8f), "Use custom texture pack", r.x + S(68.0f),
                                  r.y + S(6.0f), S(22.0f), sel ? ui::kWhite : ui::kText);
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, row_sub_px, S(0.4f),
                                  "Overrides built-in HD textures with PNG/DDS files in the pack folder.",
                                  r.x + S(68.0f), r.y + S(30.0f), S(20.0f), ui::kMute);
            const char* st_txt = tp_on ? "ON" : "OFF";
            const float sw = ui::MeasureText(ui::kOrbitron700, row_st_px, S(1.0f), st_txt);
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, row_st_px, S(1.0f), st_txt, r.x + r.w - sw - S(8.0f), r.y, r.h,
                                  tp_on ? ui::kWhite : ui::kMute);
        }

        // Folder status row.
        ui::DrawTextCenteredV(cv, ui::kOrbitron700, Px(12), S(2.4f), "PACK FOLDER", S(476.0f), S(400.0f), S(20.0f),
                              ui::kIce);
        cv.FillRect(I(476), I(474), I(742), bdr, {63, 180, 255, 36});
        if (tex_exists) cv.FillRect(I(480), I(444), B(12), B(12), ui::kOk);
        else cv.StrokeRect(I(480), I(444), B(12), B(12), ui::kMute, bdr);
        const std::string right_cnt =
            tex_exists ? (std::to_string(tex_files) + " FILE" + (tex_files == 1 ? "" : "S")) : "NOT FOUND";
        const float rcw = ui::MeasureText(ui::kOrbitron700, row_st_px, S(0.8f), right_cnt);
        ui::DrawTextCenteredV(cv, ui::kRajdhani600, Px(17), S(0.4f), tex_dir, S(506.0f), S(428.0f), S(44.0f),
                              tex_exists ? ui::kText : ui::WithAlpha(ui::kText, 130), S(690.0f) - rcw);
        ui::DrawTextCenteredV(cv, ui::kOrbitron700, row_st_px, S(0.8f), right_cnt, S(1214.0f) - rcw, S(428.0f),
                              S(44.0f), tex_exists ? ui::kWhite : ui::kMute);
        ui::DrawTextCenteredV(cv, ui::kRajdhani600, Px(15), S(0.4f),
                              "Drop PNG or DDS texture replacements in this folder beside pc_settings.ini.", S(476.0f),
                              S(484.0f), S(26.0f), ui::kNoteText);

        // Row 4: OPEN FOLDER button.
        {
            const ui::RectF b = R(ModsItemRect(4));
            const bool sel = (mods_sel_ == 4);
            cv.DrawSlantBox(b.x, b.y, b.w, b.h, S(10.0f),
                            sel ? ui::Rgba{63, 180, 255, 145} : ui::Rgba{44, 159, 196, 78},
                            sel ? ui::kAmber : ui::kLine, std::max(1.0f, (sel ? 2.0f : 1.1f) * s));
            ui::DrawTextCentered(cv, ui::kOrbitron700, Px(14), S(1.8f), "OPEN FOLDER", b.x, b.y, b.w, b.h,
                                 sel ? ui::kWhite : ui::kText);
        }

        bool band_bad = false;
        const std::string band_txt = BandText(&band_bad);
        ui::DrawBand(cv, {S(36.0f), S(622.0f), S(1208.0f), S(38.0f)}, band_txt, band_bad, s);
        const std::string hd_foot =
            (hd_on ? ("HD Textures (" + hd_sc + ")") : "HD Textures off") +
            std::string(" \xc2\xb7 ") + (hf_on ? "Phobos HD Fonts on" : "Phobos HD Fonts off");
        const std::string foot = (tex_exists && tex_files > 0)
                                     ? (hd_foot + " \xc2\xb7 " + std::to_string(tex_files) + " custom file" +
                                        (tex_files == 1 ? "" : "s"))
                                     : hd_foot;
        DrawFooter(cv, s, foot, true);
    }

    void RenderUpdate(ui::Canvas& cv, float s) {
        const auto S = [&](float v) { return v * s; };
        const auto Px = [&](float v) { return std::max(8, int(std::round(v * s))); };
        const auto I = [&](float v) { return int(std::round(v * s)); };
        const auto B = [&](float v) { return std::max(1, int(std::round(v * s))); };
        const auto R = [&](const ui::RectF& r) -> ui::RectF { return {r.x * s, r.y * s, r.w * s, r.h * s}; };

        ui::DrawHeaderStrip(cv, "UPDATES", "GITHUB", s);

        // Left lead column.
        cv.DrawRightSlantBox(S(52.0f), S(96.0f), S(186.0f), S(26.0f), S(13.0f), {44, 159, 196, 95}, {44, 159, 196, 70},
                             ui::kLine, std::max(1.0f, 1.1f * s));
        ui::DrawTextCenteredV(cv, ui::kRajdhani700, Px(14), S(2.2f), "GITHUB RELEASES", S(64.0f), S(96.0f), S(26.0f),
                              ui::kWhite);
        ui::DrawTextCenteredV(cv, ui::kOrbitron900, Px(26), S(2.0f), "PORT UPDATES", S(52.0f), S(134.0f), S(34.0f),
                              ui::kWhite);
        cv.FillRectGradH(I(52), I(178), I(120), B(3), ui::kMars, {255, 106, 47, 0});

        float ly = S(196.0f);
        ly = ui::DrawTextWrapped(cv, ui::kRajdhani600, Px(17), S(23.0f),
                                 "Checks GitHub for newer Phobos releases and installs them in place.",
                                 S(52.0f), ly, S(360.0f), S(90.0f), ui::kNoteText);
        ly = ui::DrawTextWrapped(cv, ui::kRajdhani600, Px(17), S(23.0f),
                                 "Updating replaces the port executable and keeps your disc setting, memory card, "
                                 "and texture packs untouched.",
                                 S(52.0f), ly + S(10.0f), S(360.0f), S(110.0f), ui::kNoteText);
        ly = ui::DrawTextWrapped(cv, ui::kRajdhani600, Px(16), S(22.0f),
                                 "Repository: " + update_cfg_.github,
                                 S(52.0f), ly + S(16.0f), S(360.0f), S(44.0f), ui::kIce);
        ui::DrawTextWrapped(cv, ui::kRajdhani600, Px(16), S(22.0f),
                            std::string("Package: ") + updater::PackageLabel(update_pkg_kind_),
                            S(52.0f), ly + S(4.0f), S(360.0f), S(44.0f), ui::kMute);

        // Main panel (450, 96, 794, 512).
        cv.DrawChamferPanel(S(450.0f), S(96.0f), S(794.0f), S(512.0f), S(16.0f), ui::kPanelBg, ui::kLine, true, s);
        ui::DrawTextCenteredV(cv, ui::kOrbitron700, Px(13), S(2.8f), "RELEASE STATUS", S(476.0f), S(118.0f), S(22.0f),
                              ui::kIce);
        const std::string repo_hdr = ui::ToUpper(update_cfg_.github);
        const int repo_px = Px(12);
        const float rw_hdr = ui::MeasureText(ui::kOrbitron700, repo_px, S(2.0f), repo_hdr);
        ui::DrawTextCenteredV(cv, ui::kOrbitron700, repo_px, S(2.0f), repo_hdr, S(1218.0f) - rw_hdr, S(118.0f),
                              S(22.0f), ui::kMute);

        enum DotState { kDotWait, kDotRun, kDotDone, kDotFail };
        const int row_l_px = Px(18);
        const int row_r_px = Px(13);
        const int bdr = B(1);
        auto draw_row = [&](float y, DotState st, const char* label, const std::string& right) {
            cv.FillRect(I(476), int(std::round(y + S(44.0f))), I(742), bdr, {63, 180, 255, 36});
            const ui::Rgba dot_col = st == kDotDone ? ui::kOk
                                   : st == kDotRun  ? ui::kAmber
                                   : st == kDotFail ? ui::kMars
                                                    : ui::kMute;
            if (st == kDotWait) cv.StrokeRect(I(480), int(std::round(y + S(16.0f))), B(12), B(12), dot_col, bdr);
            else cv.FillRect(I(480), int(std::round(y + S(16.0f))), B(12), B(12), dot_col);
            const ui::Rgba text_col = st == kDotWait ? ui::WithAlpha(ui::kText, 145) : ui::kText;
            const ui::Rgba right_col = st == kDotFail ? ui::kMars
                                     : st == kDotRun  ? ui::kAmber
                                     : st == kDotDone ? ui::kOk
                                                      : ui::kMute;
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, row_l_px, S(0.8f), label, S(506.0f), y, S(44.0f), text_col);
            const std::string shown = ui::TruncateText(ui::kOrbitron700, row_r_px, S(0.8f), right, S(440.0f));
            const float vw = ui::MeasureText(ui::kOrbitron700, row_r_px, S(0.8f), shown);
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, row_r_px, S(0.8f), shown, S(1214.0f) - vw, y, S(44.0f),
                                  right_col);
        };

        const std::string cur_ver =
            update_checked_ && !update_result_.current_version.empty() ? update_result_.current_version
                                                                       : ctx_->game_version;
        DotState latest_dot = kDotWait;
        std::string latest_val = "NOT CHECKED";
        if (managed_by_recomplauncher_) {
            latest_dot = kDotDone;
            latest_val = "MANAGED BY RECOMPLAUNCHER";
        } else if (update_checking_) {
            latest_dot = kDotRun;
            latest_val = "CHECKING...";
        } else if (update_checked_) {
            if (!update_result_.ok) {
                latest_dot = kDotFail;
                latest_val = "CHECK FAILED";
            } else if (!update_result_.has_any_release) {
                latest_dot = kDotWait;
                latest_val = "NO RELEASES";
            } else if (update_result_.update_available) {
                latest_dot = kDotRun;
                latest_val = "V" + ui::ToUpper(update_result_.release.version) + " AVAILABLE";
            } else {
                latest_dot = kDotDone;
                latest_val = "V" + ui::ToUpper(update_result_.release.version) + " (UP TO DATE)";
            }
        }

        DotState pkg_dot = kDotWait;
        std::string pkg_val = "-";
        if (update_checked_ && update_result_.ok && update_result_.has_any_release) {
            if (update_result_.release.HasAsset()) {
                pkg_dot = update_can_install_ ? kDotDone : kDotRun;
                char sz_buf[32] = "";
                if (update_result_.release.size > 0) {
                    std::snprintf(sz_buf, sizeof sz_buf, " (%.1f MB)", double(update_result_.release.size) / 1e6);
                }
                pkg_val = update_result_.release.asset_name + sz_buf;
            } else {
                pkg_dot = kDotFail;
                pkg_val = "NONE FOR THIS PLATFORM";
            }
        }

        draw_row(S(148.0f), kDotDone, "Installed version", "V" + ui::ToUpper(cur_ver));
        draw_row(S(194.0f), latest_dot, "Latest GitHub release", latest_val);
        draw_row(S(240.0f), pkg_dot, "Release package", pkg_val);

        if (update_installing_) {
            updater::Progress prog;
            {
                std::lock_guard<std::mutex> lock(async_lock_);
                prog = update_progress_;
            }
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, Px(12), S(2.4f), "INSTALLING UPDATE", S(476.0f), S(304.0f),
                                  S(20.0f), ui::kIce);
            const float frac = (prog.phase == updater::Progress::Phase::kDownloading && prog.total > 0)
                                   ? std::clamp(float(double(prog.downloaded) / double(prog.total)), 0.0f, 1.0f)
                                   : (prog.phase == updater::Progress::Phase::kDownloading ? 0.0f : 1.0f);
            const int pct = int(frac * 100.0f + 0.5f);
            const std::string pct_s = std::to_string(pct) + "%";
            const int pct_px = Px(44);
            const float pw = ui::MeasureText(ui::kOrbitron900, pct_px, S(1.0f), pct_s);
            ui::DrawTextCenteredV(cv, ui::kOrbitron900, pct_px, S(1.0f), pct_s, S(476.0f), S(336.0f), S(52.0f),
                                  ui::kCyan);
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, Px(17), S(0.5f), prog.detail, S(492.0f) + pw, S(354.0f),
                                  S(26.0f), ui::kText, S(710.0f) - pw);

            // Segmented progress bar (matching Affogato's build gauge).
            const int bx = I(476), by = I(404), bw = I(742), bh = I(20);
            cv.FillRect(bx, by, bw, bh, ui::kWell);
            cv.StrokeRect(bx, by, bw, bh, ui::kLine, bdr);
            const int pad = std::max(2, B(2));
            const int fill_w = int(float(std::max(0, bw - pad * 2)) * frac);
            const int step = std::max(4, I(13));
            const int seg_w = std::max(3, I(10));
            for (int sx = 0; sx < fill_w; sx += step) {
                const int seg = std::min(seg_w, fill_w - sx);
                if (seg > 0) cv.FillRect(bx + pad + sx, by + pad, seg, std::max(1, bh - pad * 2), ui::kCyan);
            }
            ui::DrawTextWrapped(cv, ui::kRajdhani600, Px(15), S(21.0f),
                                "The download is verified with SHA-256 before replacing any files. Phobos will "
                                "restart automatically when done.",
                                S(476.0f), S(442.0f), S(742.0f), S(64.0f), ui::kNoteText);
        } else {
            const char* box_title = (update_checked_ && !update_result_.ok) ? "ERROR DETAILS" : "RELEASE NOTES";
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, Px(12), S(2.4f), box_title, S(476.0f), S(302.0f), S(20.0f),
                                  ui::kIce);
            cv.FillRect(I(476), I(328), I(742), I(192), ui::kWell);
            cv.StrokeRect(I(476), I(328), I(742), I(192), {63, 180, 255, 64}, bdr);

            float ny = S(340.0f);
            const int note_px = Px(16);
            if (managed_by_recomplauncher_) {
                ui::DrawTextWrapped(cv, ui::kRajdhani600, note_px, S(22.0f),
                                    "RecompLauncher keeps this up to date. Built-in update checks and in-place "
                                    "self-updates are disabled while running under RecompLauncher.",
                                    S(492.0f), ny, S(710.0f), S(160.0f), ui::kNoteText);
            } else if (update_checking_) {
                ui::DrawTextCenteredV(cv, ui::kRajdhani600, Px(17), S(0.5f), "Contacting api.github.com...", S(492.0f),
                                      ny, S(26.0f), ui::kAmber);
            } else if (update_checked_ && !update_result_.ok) {
                ui::DrawTextWrapped(cv, ui::kRajdhani600, Px(17), S(23.0f),
                                    update_result_.error.empty() ? "Unable to contact GitHub." : update_result_.error,
                                    S(492.0f), ny, S(710.0f), S(160.0f), ui::kMars);
            } else if (update_checked_ && update_result_.has_any_release) {
                const auto lines = updater::ExtractReleaseNotesLines(update_result_.release.notes, 6);
                if (lines.empty()) {
                    ui::DrawTextWrapped(cv, ui::kRajdhani600, note_px, S(22.0f),
                                        "Release " + update_result_.release.tag +
                                            " has no release notes. Use OPEN RELEASE to view it on GitHub.",
                                        S(492.0f), ny, S(710.0f), S(160.0f), ui::kNoteText);
                } else {
                    for (const std::string& line : lines) {
                        if (ny > S(492.0f)) break;
                        const std::string clipped = ui::TruncateText(ui::kRajdhani600, note_px, S(0.4f), line, S(710.0f));
                        ui::DrawTextCenteredV(cv, ui::kRajdhani600, note_px, S(0.4f), clipped, S(492.0f), ny, S(24.0f),
                                              ui::kNoteText, S(710.0f));
                        ny += S(27.0f);
                    }
                }
            } else {
                ui::DrawTextWrapped(cv, ui::kRajdhani600, note_px, S(22.0f),
                                    "Press CHECK NOW to query GitHub Releases, or OPEN RELEASES to browse them in "
                                    "your browser.",
                                    S(492.0f), ny, S(710.0f), S(160.0f), ui::kNoteText);
            }
        }

        // Action buttons.
        const int count = UpdateButtonCount();
        const int ubtn_px = Px(13);
        auto draw_ubtn = [&](int idx, const char* label, bool primary) {
            const ui::RectF b = R(UpdateButtonRect(idx, count));
            const bool sel = (update_sel_ == idx);
            if (primary) {
                cv.DrawSlantBox(b.x, b.y, b.w, b.h, S(10.0f), ui::kMars2, sel ? ui::kAmber : ui::kMars,
                                std::max(1.0f, (sel ? 2.0f : 1.1f) * s), &ui::kMars);
            } else {
                cv.DrawSlantBox(b.x, b.y, b.w, b.h, S(10.0f),
                                sel ? ui::Rgba{63, 180, 255, 145} : ui::Rgba{44, 159, 196, 78},
                                sel ? ui::kAmber : ui::kLine, std::max(1.0f, (sel ? 2.0f : 1.1f) * s));
            }
            ui::DrawTextCentered(cv, ui::kOrbitron700, ubtn_px, S(1.6f), label, b.x, b.y, b.w, b.h,
                                 (primary || sel) ? ui::kWhite : ui::kText);
        };
        if (managed_by_recomplauncher_) {
            draw_ubtn(0, "OPEN RELEASES", false);
        } else if (count == 1) {
            draw_ubtn(0, "CANCEL", false);
        } else if (count == 3) {
            draw_ubtn(0, "CHECK AGAIN", false);
            draw_ubtn(1, "OPEN RELEASE", false);
            draw_ubtn(2, "UPDATE NOW", true);
        } else {
            draw_ubtn(0, update_checking_ ? "CHECKING..." : "CHECK NOW", !update_checked_ || !update_result_.ok);
            draw_ubtn(1, "OPEN RELEASES", false);
        }

        bool band_bad = false;
        const std::string band_txt = BandText(&band_bad);
        ui::DrawBand(cv, {S(36.0f), S(622.0f), S(1208.0f), S(38.0f)}, band_txt, band_bad, s);
        DrawFooter(cv, s, "Toggle automatic checks in SYSTEM \xc2\xb7 Check for updates", true);
    }

    ps2host::LauncherContext* ctx_ = nullptr;
    Screen screen_ = Screen::kTitle;
    int title_sel_ = 0;
    int setup_sel_ = 0;
    int mods_sel_ = 0;
    int update_sel_ = 0;
    bool user_moved_title_ = false;
    bool done_ = false;
    bool start_game_ = false;
    u64 tick_ = 0;
    ui::SettingsScreenState settings_;

    DiscInfo disc_;
    std::string flash_;
    bool flash_bad_ = false;
    u64 flash_until_ = 0;

    updater::Config update_cfg_;
    bool managed_by_recomplauncher_ = false;
    updater::PackageKind update_pkg_kind_ = updater::PackageKind::kUnsupported;
    bool update_can_install_ = false;
    std::string update_install_block_reason_;
    bool update_checking_ = false;
    bool update_checked_ = false;
    bool update_installing_ = false;
    updater::CheckResult update_result_;
    updater::Progress update_progress_;

    std::atomic<bool> shutdown_{false};
    std::atomic<bool> update_cancel_{false};
    std::atomic<u64> verify_gen_{0};
    mutable std::mutex async_lock_;
    bool verify_ready_ = false;
    bool verify_auto_save_ = false;
    DiscInfo verify_result_;
    std::thread verify_thread_;

    bool browsing_ = false;
    bool browse_ready_ = false;
    std::string browse_result_;
    std::thread browse_thread_;

    bool tex_busy_ = false;
    bool tex_exists_ = false;
    int tex_files_ = 0;
    std::string tex_dir_;
    std::chrono::steady_clock::time_point tex_counted_at_{};
    std::thread tex_thread_;

    bool update_check_ready_ = false;
    updater::CheckResult update_check_pending_;
    std::thread update_check_thread_;

    bool update_install_ready_ = false;
    updater::InstallResult update_install_pending_;
    std::thread update_install_thread_;
};

bool RunAc2Launcher(ps2host::LauncherContext* ctx) {
    if (!ctx) return true;
    AffogatoLauncher launcher(ctx);
    return launcher.Run();
}

}  // namespace

void RegisterLauncher() {
    ps2host::CustomLauncher launcher;
    launcher.run = RunAc2Launcher;
    ps2host::SetCustomLauncher(launcher);
}

}  // namespace ac2
