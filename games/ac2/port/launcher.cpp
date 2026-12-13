/*
 * Armored Core 2 (Phobos): Native in-window Affogato Launcher.
 *
 * Runs directly in ac2's native window before the PS2 runtime boots:
 *   - TITLE     SORTIE, ASSEMBLY, PARTS, SYSTEM, EXIT + live status & FPS readout
 *   - ASSEMBLY  Disc image setup (.iso / .chd / .cue / .bin), native file browser,
 *               SYSTEM.CNF BOOT2 + region + SHA-256 verification
 *   - PARTS     Built-in GPU HD Texture Pack (4x/2x) and custom PCSX2 texture pack
 *   - SYSTEM    Full Affogato settings UI (shared with the in-game F9 panel)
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

#include "ps2host/disc.h"
#include "ps2host/platform.h"
#include "ps2host/run.h"
#include "ps2host/settings.h"

#include "stb_image.h"

namespace ac2 {
namespace {

#include "launcher_art.inc"

constexpr int kStageW = 1280;
constexpr int kStageH = 720;
constexpr int kTextureCap = 100000;

struct DecodedImage {
    int w = 0, h = 0;
    std::vector<u8> rgba;
};

struct BrandArt {
    DecodedImage icon;
    DecodedImage patch;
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
    enum class Screen { kTitle, kSetup, kMods, kSettings };

    explicit AffogatoLauncher(ps2host::LauncherContext* ctx) : ctx_(ctx) {
        Art().EnsureLoaded();
        if (ctx_->game_title.empty()) ctx_->game_title = "Armored Core 2";
        if (ctx_->game_version.empty()) ctx_->game_version = "0.0.1-dev";
        if (ctx_->game_executable.empty()) ctx_->game_executable = "SLUS_200.14";

        const std::string initial = FindCandidateDisc(*ctx_);
        if (!initial.empty()) {
            StartVerifyDisc(initial, /*auto_save=*/false);
        } else {
            title_sel_ = 1;  // SORTIE unavailable yet -> focus ASSEMBLY
        }
        RefreshTextureCount(true);
    }

    ~AffogatoLauncher() {
        shutdown_.store(true);
        if (verify_thread_.joinable()) verify_thread_.join();
        if (browse_thread_.joinable()) browse_thread_.join();
        if (tex_thread_.joinable()) tex_thread_.join();
    }

    bool Run() {
        ps2host::BeginLauncherWindow("Phobos \xc2\xb7 Affogato Launcher", 16.0f / 9.0f);

        std::array<bool, ui::kNavInputs> before{};
        std::array<std::chrono::steady_clock::time_point, ui::kNavInputs> next_repeat{};
        const auto start_tp = std::chrono::steady_clock::now();
        std::vector<u32> frame(std::size_t(kStageW) * std::size_t(kStageH));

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

            // Mouse mapping into 1280x720 16:9 stage coordinates.
            ps2host::PanelMouseState m{};
            u32 ww = kStageW, wh = kStageH;
            const bool has_win = ps2host::WindowPixelSize(&ww, &wh);
            const bool has_mouse = has_win && ps2host::TakePanelMouse(&m) && m.over;
            float mx = -1.0f, my = -1.0f;
            if (has_mouse) {
                float dw = float(ww), dh = float(wh);
                const float aspect = 16.0f / 9.0f;
                if (dw > dh * aspect) dw = dh * aspect;
                else dh = dw / aspect;
                const float x0 = (float(ww) - dw) * 0.5f;
                const float y0 = (float(wh) - dh) * 0.5f;
                mx = (m.px - x0) * (float(kStageW) / std::max(1.0f, dw));
                my = (m.py - y0) * (float(kStageH) / std::max(1.0f, dh));
            }

            HandleInput(edge, repeated, has_mouse, mx, my, m.held, m.pressed, m.wheel, m.moved);

            const double elapsed = std::chrono::duration<double>(frame_begin - start_tp).count();
            const float tunnel_phase = float(std::fmod(elapsed / 1.8, 1.0));
            const bool blink_on = std::fmod(elapsed, 1.6) < 0.8;

            RenderFrame(&frame, tunnel_phase, blink_on);

            if (dump_dir && !dumped_all && disc_.status != DiscStatus::kChecking) {
                dumped_all = true;
                const Screen saved = screen_;
                for (const auto& pair : std::array<std::pair<Screen, const char*>, 4>{{
                         {Screen::kTitle, "title"},
                         {Screen::kSetup, "setup"},
                         {Screen::kMods, "mods"},
                         {Screen::kSettings, "settings"},
                     }}) {
                    screen_ = pair.first;
                    std::vector<u32> snap;
                    RenderFrame(&snap, 0.25f, true);
                    WriteBmp(std::string(dump_dir) + "/launcher_" + pair.second + ".bmp", snap, kStageW, kStageH);
                }
                screen_ = saved;
            }

            if (!ps2host::PresentLauncherFrame(frame.data(), kStageW, kStageH)) {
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

    void PollAsyncTasks() {
        bool got_verify = false;
        DiscInfo verified;
        bool auto_save = false;
        bool got_browse = false;
        std::string picked;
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
    }

    // -------------------------------------------------------------- Input handling

    void TriggerSortie() {
        if (!Ready()) {
            bool bad = false;
            const std::string msg = NextStepText(&bad);
            Flash(msg, bad);
            return;
        }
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
        }
    }

    void HandleInput(const std::array<bool, ui::kNavInputs>& edge, const std::array<bool, ui::kNavInputs>& repeated,
                     bool has_mouse, float mx, float my, u32 m_held, u32 m_pressed, float m_wheel, bool m_moved) {
        if (browsing_) return;

        if (screen_ == Screen::kSettings) {
            if (ui::HandleSettingsInput(settings_, true, edge, repeated, has_mouse, mx, my, m_held, m_pressed, m_wheel,
                                        m_moved, kStageW, kStageH)) {
                ShowScreen(Screen::kTitle);
            }
            return;
        }

        if (screen_ == Screen::kTitle) {
            if (repeated[ui::kUp]) {
                title_sel_ = (title_sel_ + 4) % 5;
                user_moved_title_ = true;
            }
            if (repeated[ui::kDown]) {
                title_sel_ = (title_sel_ + 1) % 5;
                user_moved_title_ = true;
            }
            if (edge[ui::kAccept]) ActivateTitleItem(title_sel_);

            if (has_mouse) {
                for (int i = 0; i < 5; ++i) {
                    const ui::RectF r = TitleMenuItemRect(i);
                    if (r.Contains(mx, my)) {
                        if (m_moved) {
                            title_sel_ = i;
                            user_moved_title_ = true;
                        }
                        if (m_pressed & 1u) {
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
                ShowScreen(Screen::kTitle);
                return;
            }
            if (repeated[ui::kUp] || repeated[ui::kLeft]) setup_sel_ = (setup_sel_ + count - 1) % count;
            if (repeated[ui::kDown] || repeated[ui::kRight]) setup_sel_ = (setup_sel_ + 1) % count;
            if (edge[ui::kAccept]) ActivateSetupItem(setup_sel_);

            if (has_mouse) {
                const ui::RectF back_btn{1148.0f, 672.0f, 96.0f, 30.0f};
                if ((m_pressed & 1u) && back_btn.Contains(mx, my)) {
                    ShowScreen(Screen::kTitle);
                    return;
                }
                for (int i = 0; i < count; ++i) {
                    const ui::RectF r = SetupButtonRect(i);
                    if (r.Contains(mx, my)) {
                        if (m_moved) setup_sel_ = i;
                        if (m_pressed & 1u) {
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
            constexpr int kModsItems = 4;  // 0: HD toggle, 1: HD scale, 2: Custom pack toggle, 3: Open folder
            if (edge[ui::kBack] || (has_mouse && (m_pressed & 4u))) {
                ShowScreen(Screen::kTitle);
                return;
            }
            if (repeated[ui::kUp]) mods_sel_ = (mods_sel_ + kModsItems - 1) % kModsItems;
            if (repeated[ui::kDown]) mods_sel_ = (mods_sel_ + 1) % kModsItems;
            if (edge[ui::kAccept] || ((edge[ui::kLeft] || edge[ui::kRight]) && mods_sel_ < 3)) {
                ActivateModsItem(mods_sel_);
            }

            if (has_mouse) {
                const ui::RectF back_btn{1148.0f, 672.0f, 96.0f, 30.0f};
                if ((m_pressed & 1u) && back_btn.Contains(mx, my)) {
                    ShowScreen(Screen::kTitle);
                    return;
                }
                for (int i = 0; i < kModsItems; ++i) {
                    const ui::RectF r = ModsItemRect(i);
                    if (r.Contains(mx, my)) {
                        if (m_moved) mods_sel_ = i;
                        if (m_pressed & 1u) {
                            mods_sel_ = i;
                            ActivateModsItem(i);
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
            case 1: ShowScreen(Screen::kSetup); break;
            case 2: ShowScreen(Screen::kMods); break;
            case 3: ShowScreen(Screen::kSettings); break;
            case 4: start_game_ = false; done_ = true; break;
        }
    }

    void ActivateSetupItem(int idx) {
        if (idx == 0) {
            StartBrowseDisc();
        } else if (idx == 1) {
            if (disc_.path.empty()) Flash("Use BROWSE to choose your disc image.", true);
            else StartVerifyDisc(disc_.path, /*auto_save=*/true);
        } else if (idx == 2 && Ready()) {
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
            }
        } else if (idx == 1) {
            const ui::CatalogRow* hd = ui::FindCatalogRow("hd_textures");
            const ui::CatalogRow* sc = ui::FindCatalogRow("hd_texture_scale");
            if (sc && (!hd || ui::IsOnValue(ui::CurrentSettingValue(*hd, true)))) {
                const std::string cur = ui::CurrentSettingValue(*sc, true);
                ui::ApplySetting(*sc, cur == "4x" ? "2x" : "4x", true);
            }
        } else if (idx == 2) {
            if (const ui::CatalogRow* r = ui::FindCatalogRow("texture_pack")) {
                const bool on = ui::IsOnValue(ui::CurrentSettingValue(*r, true));
                ui::ApplySetting(*r, on ? "off" : "on", true);
            }
        } else if (idx == 3) {
            const std::string dir = ResolveTextureDir(*ctx_);
            if (ps2host::OpenFolderWithOs(dir)) {
                Flash("Opened texture pack folder.");
            } else {
                Flash("Could not open folder: " + dir, true);
            }
            RefreshTextureCount(true);
        }
    }

    // -------------------------------------------------------------- Geometry helpers

    static ui::RectF TitleMenuItemRect(int i) {
        return {52.0f, 150.0f + float(i) * 70.0f, 380.0f, 62.0f};
    }

    static ui::RectF SetupButtonRect(int i) {
        // 0: BROWSE, 1: CHECK, 2: BACK TO TITLE (READY FOR SORTIE), 3: SORTIE
        if (i == 0) return {996.0f, 148.0f, 114.0f, 42.0f};
        if (i == 1) return {1118.0f, 148.0f, 100.0f, 42.0f};
        if (i == 2) return {866.0f, 542.0f, 204.0f, 42.0f};
        return {1082.0f, 542.0f, 136.0f, 42.0f};
    }

    static ui::RectF ModsItemRect(int i) {
        if (i == 0) return {476.0f, 148.0f, 742.0f, 64.0f};
        if (i == 1) return {476.0f, 214.0f, 742.0f, 52.0f};
        if (i == 2) return {476.0f, 316.0f, 742.0f, 64.0f};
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
        return "Texture pack changes apply when you sortie (Tab toggles live in-game).";
    }

    // -------------------------------------------------------------- Rendering

    void RenderFrame(std::vector<u32>* out, float tunnel_phase, bool blink_on) {
        *out = ui::GetSpaceBackdrop(kStageW, kStageH);
        ui::Canvas cv{kStageW, kStageH, out};
        ui::DrawTunnelRings(cv, tunnel_phase);

        if (screen_ == Screen::kSettings) {
            ui::RenderSettingsOnCanvas(cv, settings_, true);
            return;
        }
        if (screen_ == Screen::kTitle) RenderTitle(cv, blink_on);
        else if (screen_ == Screen::kSetup) RenderSetup(cv);
        else if (screen_ == Screen::kMods) RenderMods(cv);
    }

    void DrawFooter(ui::Canvas& cv, const std::string& left_text, bool show_back) {
        const ui::RectF foot{36.0f, 672.0f, 1208.0f, 30.0f};
        ui::DrawTextCenteredV(cv, ui::kRajdhani600, 15, 0.6f, left_text, foot.x, foot.y, foot.h, ui::kMute, 860.0f);
        const float gr = 11.0f;
        const float gcy = foot.y + foot.h * 0.5f;
        auto draw_hint = [&](float rx, char glyph, const char* label) {
            ui::DrawFooterGlyph(cv, rx + gr, gcy, gr, glyph, 1.0f);
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, 13, 1.4f, label, rx + gr * 2.0f + 8.0f, foot.y, foot.h,
                                  ui::kIce);
        };
        if (show_back) {
            draw_hint(1038.0f, 'x', "SELECT");
            draw_hint(1152.0f, 'o', "BACK");
        } else {
            draw_hint(1134.0f, 'x', "SELECT");
        }
    }

    void RenderTitle(ui::Canvas& cv, bool blink_on) {
        // Brand top-left (icon + PHOBOS + version).
        const BrandArt& art = Art();
        if (!art.icon.rgba.empty()) {
            cv.BlitRgba(52.0f, 40.0f, 64.0f, 64.0f, art.icon.rgba.data(), art.icon.w, art.icon.h);
        }
        ui::DrawTextCenteredV(cv, ui::kOrbitron900, 21, 2.0f, "PHOBOS", 130.0f, 46.0f, 28.0f, ui::kText);
        ui::DrawTextCenteredV(cv, ui::kRajdhani600, 14, 3.2f, "AC2 RECOMP \xc2\xb7 V" + ui::ToUpper(ctx_->game_version),
                              130.0f, 74.0f, 22.0f, ui::kMute);

        // Compute PARTS tag (HD 4X / HD 2X / PACK / OFF).
        const ui::CatalogRow* hd_row = ui::FindCatalogRow("hd_textures");
        const ui::CatalogRow* hd_sc_row = ui::FindCatalogRow("hd_texture_scale");
        const ui::CatalogRow* tp_row = ui::FindCatalogRow("texture_pack");
        const bool hd_on = hd_row ? ui::IsOnValue(ui::CurrentSettingValue(*hd_row, true)) : true;
        const std::string hd_scale = hd_sc_row ? ui::ToUpper(ui::CurrentSettingValue(*hd_sc_row, true)) : "4X";
        const bool tp_on = tp_row ? ui::IsOnValue(ui::CurrentSettingValue(*tp_row, true)) : true;
        int tex_files = 0;
        {
            std::lock_guard<std::mutex> lock(async_lock_);
            tex_files = tex_files_;
        }
        const bool parts_active = hd_on || (tp_on && tex_files > 0);
        const std::string parts_tag = hd_on ? ("HD " + hd_scale) : (tp_on && tex_files > 0 ? "PACK" : "OFF");

        // Left menu (01..05).
        struct MenuItem {
            const char* num;
            const char* key;
            const char* sub;
            bool dim;
            std::string tag;
            bool tag_on;
        };
        const MenuItem items[5] = {
            {"01", "SORTIE", "Play the game", !Ready(), "", false},
            {"02", "ASSEMBLY", "Disc image setup", false, "", false},
            {"03", "PARTS", "Mods and textures", false, parts_tag, parts_active},
            {"04", "SYSTEM", "Display, graphics, controls", false, "", false},
            {"05", "EXIT", "Close the launcher", false, "", false},
        };
        for (int i = 0; i < 5; ++i) {
            const ui::RectF r = TitleMenuItemRect(i);
            const bool sel = (i == title_sel_);
            const ui::Rgba fill_l = sel ? ui::Rgba{63, 180, 255, 108} : ui::Rgba{9, 32, 44, 118};
            const ui::Rgba fill_r = sel ? ui::Rgba{63, 180, 255, 22} : ui::Rgba{9, 32, 44, 118};
            const ui::Rgba border = sel ? ui::kIce : ui::kLineDim;
            cv.DrawMenuCutBox(r.x, r.y, r.w, r.h, 12.0f, fill_l, fill_r, border, sel ? 1.4f : 1.0f);

            if (sel) {
                const ui::Canvas::Pt tri[3] = {
                    {r.x + 6.0f, r.y + r.h * 0.5f - 8.0f},
                    {r.x + 16.0f, r.y + r.h * 0.5f},
                    {r.x + 6.0f, r.y + r.h * 0.5f + 8.0f},
                };
                cv.FillPolygon(tri, 3, ui::kAmber);
            }
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, 12, 0.8f, items[i].num, r.x + 24.0f, r.y, r.h, ui::kLine);
            const ui::Rgba key_col = items[i].dim ? ui::Rgba{95, 122, 138, 255}
                                   : sel          ? ui::kWhite
                                                  : ui::Rgba{207, 230, 240, 255};
            ui::DrawTextCenteredV(cv, ui::kOrbitron900, 21, 2.6f, items[i].key, r.x + 60.0f, r.y + 8.0f, 26.0f,
                                  key_col);
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, 15, 0.8f, items[i].sub, r.x + 60.0f, r.y + 34.0f, 20.0f,
                                  ui::kMute);

            if (!items[i].tag.empty()) {
                const ui::Rgba tc = items[i].tag_on ? ui::kMars : ui::kMute;
                const float tw = ui::MeasureText(ui::kRajdhani700, 12, 2.0f, items[i].tag) + 18.0f;
                const float tx = r.x + r.w - tw - 18.0f;
                const float ty = r.y + (r.h - 22.0f) * 0.5f;
                cv.StrokeRect(int(tx), int(ty), int(tw), 22, tc, 1);
                ui::DrawTextCentered(cv, ui::kRajdhani700, 12, 2.0f, items[i].tag, tx, ty, tw, 22.0f, tc);
            }
        }

        // Hero mission patch centered in right area (x=480..1244, y=96..408).
        if (!art.patch.rgba.empty()) {
            const float patch_sz = 296.0f;
            const float px = 480.0f + (764.0f - patch_sz) * 0.5f;
            const float py = 102.0f;
            cv.FillCircleAA(px + patch_sz * 0.5f, py + patch_sz * 0.5f + 8.0f, patch_sz * 0.45f, {0, 0, 0, 88});
            cv.BlitRgba(px, py, patch_sz, patch_sz, art.patch.rgba.data(), art.patch.w, art.patch.h);
        }

        // Bottom readout panels (x=520..1204, y=418, h=190).
        const ui::RectF stat_p{520.0f, 418.0f, 348.0f, 190.0f};
        const ui::RectF ready_p{886.0f, 418.0f, 318.0f, 190.0f};
        cv.DrawChamferPanel(stat_p.x, stat_p.y, stat_p.w, stat_p.h, 16.0f, ui::kPanelBg, ui::kLine, true);
        cv.DrawChamferPanel(ready_p.x, ready_p.y, ready_p.w, ready_p.h, 16.0f, ui::kPanelBg, ui::kLine, true);

        // Status panel header badge & rows.
        cv.DrawRightSlantBox(stat_p.x + 18.0f, stat_p.y + 12.0f, 114.0f, 26.0f, 13.0f, {44, 159, 196, 95},
                             {44, 159, 196, 70}, ui::kLine);
        ui::DrawTextCenteredV(cv, ui::kRajdhani700, 14, 2.2f, "STATUS", stat_p.x + 30.0f, stat_p.y + 12.0f, 26.0f,
                              ui::kWhite);

        const ui::Rgba disc_col = disc_.status == DiscStatus::kVerified ? ui::kOk
                                : (disc_.status == DiscStatus::kMissing || disc_.status == DiscStatus::kChecking)
                                      ? ui::kAmber
                                      : ui::kMars;
        const ui::CatalogRow* rr = ui::FindCatalogRow("renderer");
        const std::string ren_lbl = rr ? ui::ToUpper(ui::DisplaySettingLabel(*rr, ui::CurrentSettingValue(*rr, true)))
                                       : "AUTO";

        struct StatRow {
            const char* k;
            std::string v;
            ui::Rgba vc;
        };
        const StatRow stats[4] = {
            {"DISC IMAGE", DiscStatusWord(disc_.status), disc_col},
            {"REGION", disc_.region.empty() ? "-" : disc_.region, ui::kWhite},
            {"NATIVE BUILD", "V" + ui::ToUpper(ctx_->game_version) + " READY", ui::kOk},
            {"RENDERER", ren_lbl, ui::kWhite},
        };
        for (int i = 0; i < 4; ++i) {
            const float ry = stat_p.y + 48.0f + float(i) * 32.0f;
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, 17, 1.2f, stats[i].k, stat_p.x + 18.0f, ry, 28.0f,
                                  {191, 224, 238, 255});
            const float vw = ui::MeasureText(ui::kOrbitron700, 13, 0.8f, stats[i].v);
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, 13, 0.8f, stats[i].v, stat_p.x + stat_p.w - 18.0f - vw, ry,
                                  28.0f, stats[i].vc);
        }

        // Ready panel: blinking status pill + big FPS + settings summary note.
        const ui::Rgba pill_col = Ready() ? ui::kOk
                                : disc_.status == DiscStatus::kChecking ? ui::kAmber
                                                                        : ui::kMars;
        const char* pill_txt = Ready() ? "SYSTEM READY"
                             : disc_.status == DiscStatus::kChecking ? "CHECKING DISC"
                                                                     : "DISC NEEDED";
        const float rx0 = ready_p.x + 22.0f;
        cv.FillRect(int(rx0), int(ready_p.y + 38.0f), 10, 10, ui::WithAlpha(pill_col, blink_on ? 255 : 68));
        ui::DrawTextCenteredV(cv, ui::kRajdhani700, 15, 2.8f, pill_txt, rx0 + 18.0f, ready_p.y + 30.0f, 26.0f,
                              pill_col);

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
        const int big_px = digits_only ? 54 : (fr_big.size() > 8 ? 24 : 30);
        const float big_w = ui::MeasureText(ui::kOrbitron900, big_px, 1.0f, fr_big);
        ui::DrawTextCenteredV(cv, ui::kOrbitron900, big_px, 1.0f, fr_big, rx0, ready_p.y + 66.0f, 64.0f, ui::kCyan,
                              ready_p.w - 92.0f);
        ui::DrawTextCenteredV(cv, ui::kOrbitron700, 15, 2.4f, "FPS", rx0 + std::min(big_w, ready_p.w - 92.0f) + 10.0f,
                              ready_p.y + 92.0f, 26.0f, ui::kIce);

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
        ui::DrawTextCenteredV(cv, ui::kRajdhani600, 16, 0.4f, note, rx0, ready_p.y + 140.0f, 26.0f, ui::kNoteText,
                              ready_p.w - 44.0f);

        bool band_bad = false;
        const std::string band_txt = BandText(&band_bad);
        ui::DrawBand(cv, {36.0f, 622.0f, 1208.0f, 38.0f}, band_txt, band_bad, 1.0f);
        DrawFooter(cv, "Requires your own disc image \xc2\xb7 no game assets included", false);
    }

    void RenderSetup(ui::Canvas& cv) {
        ui::DrawHeaderStrip(cv, "ASSEMBLY", "DISC", 1.0f);

        // Left lead column.
        cv.DrawRightSlantBox(52.0f, 96.0f, 138.0f, 26.0f, 13.0f, {44, 159, 196, 95}, {44, 159, 196, 70}, ui::kLine);
        ui::DrawTextCenteredV(cv, ui::kRajdhani700, 14, 2.2f, "DISC IMAGE", 64.0f, 96.0f, 26.0f, ui::kWhite);
        ui::DrawTextCenteredV(cv, ui::kOrbitron900, 26, 2.0f, "SELECT YOUR DISC", 52.0f, 134.0f, 34.0f, ui::kWhite);
        cv.FillRectGradH(52, 178, 120, 3, ui::kMars, {255, 106, 47, 0});

        float ly = 196.0f;
        ly = ui::DrawTextWrapped(cv, ui::kRajdhani600, 17, 23.0f,
                                 "Choose the ISO or CHD you dumped from your own PlayStation 2 disc. Nothing is "
                                 "downloaded or sent anywhere.",
                                 52.0f, ly, 360.0f, 120.0f, ui::kNoteText);
        ui::DrawTextWrapped(cv, ui::kRajdhani600, 17, 23.0f,
                            "The port reads all game data directly from your disc image. Your choice is saved in "
                            "pc_settings.ini.",
                            52.0f, ly + 12.0f, 360.0f, 120.0f, ui::kNoteText);

        // Main panel (450, 96, 794, 512).
        cv.DrawChamferPanel(450.0f, 96.0f, 794.0f, 512.0f, 16.0f, ui::kPanelBg, ui::kLine, true);
        ui::DrawTextCenteredV(cv, ui::kOrbitron700, 13, 2.8f, "DISC IMAGE", 476.0f, 118.0f, 22.0f, ui::kIce);
        const std::string want = ui::ToUpper(ctx_->game_title) + " / " + ui::ToUpper(ctx_->game_executable);
        const float ww = ui::MeasureText(ui::kOrbitron700, 12, 2.0f, want);
        ui::DrawTextCenteredV(cv, ui::kOrbitron700, 12, 2.0f, want, 1218.0f - ww, 118.0f, 22.0f, ui::kMute);

        // Path readout well + BROWSE + CHECK buttons.
        cv.FillRect(476, 148, 510, 42, ui::kWell);
        cv.StrokeRect(476, 148, 510, 42, ui::kLine, 1);
        std::string shown_path = disc_.path.empty() ? "No disc image selected (.iso, .chd, .cue, .bin)" : disc_.path;
        if (!disc_.path.empty() && ui::MeasureText(ui::kRajdhani600, 17, 0.5f, shown_path) > 482.0f) {
            // Keep the filename at the end visible (matches index.html scrollLeft = scrollWidth).
            while (shown_path.size() > 16 &&
                   ui::MeasureText(ui::kRajdhani600, 17, 0.5f, "..." + shown_path) > 482.0f) {
                shown_path.erase(0, 1);
            }
            shown_path = "..." + shown_path;
        }
        ui::DrawTextCenteredV(cv, ui::kRajdhani600, 17, 0.5f, shown_path, 490.0f, 148.0f, 42.0f,
                              disc_.path.empty() ? ui::Rgba{85, 120, 138, 255} : ui::kWhite, 482.0f);

        auto draw_btn = [&](int idx, const char* label, bool primary) {
            const ui::RectF b = SetupButtonRect(idx);
            const bool sel = (setup_sel_ == idx);
            if (primary) {
                cv.DrawSlantBox(b.x, b.y, b.w, b.h, 10.0f, ui::kMars2, sel ? ui::kAmber : ui::kMars, sel ? 2.0f : 1.1f,
                                &ui::kMars);
            } else {
                cv.DrawSlantBox(b.x, b.y, b.w, b.h, 10.0f,
                                sel ? ui::Rgba{63, 180, 255, 145} : ui::Rgba{44, 159, 196, 78},
                                sel ? ui::kAmber : ui::kLine, sel ? 2.0f : 1.1f);
            }
            ui::DrawTextCentered(cv, ui::kOrbitron700, 14, 1.8f, label, b.x, b.y, b.w, b.h,
                                 (primary || sel) ? ui::kWhite : ui::kText);
        };
        draw_btn(0, "BROWSE", false);
        draw_btn(1, "CHECK", false);

        // Verification checklist rows.
        enum DotState { kDotWait, kDotRun, kDotDone, kDotFail };
        auto draw_check_row = [&](float y, DotState st, const char* label, const std::string& right) {
            cv.FillRect(476, int(y + 44), 742, 1, {63, 180, 255, 36});
            const ui::Rgba dot_col = st == kDotDone ? ui::kOk
                                   : st == kDotRun  ? ui::kAmber
                                   : st == kDotFail ? ui::kMars
                                                    : ui::kMute;
            if (st == kDotWait) cv.StrokeRect(480, int(y + 16), 12, 12, dot_col, 1);
            else cv.FillRect(480, int(y + 16), 12, 12, dot_col);
            const ui::Rgba text_col = st == kDotWait ? ui::WithAlpha(ui::kText, 130) : ui::kText;
            const ui::Rgba right_col = st == kDotFail ? ui::kMars
                                     : st == kDotWait ? ui::WithAlpha(ui::kWhite, 130)
                                                      : ui::kWhite;
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, 18, 0.8f, label, 506.0f, y, 44.0f, text_col);
            const float rw = ui::MeasureText(ui::kOrbitron700, 14, 0.8f, right);
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, 14, 0.8f, right, 1214.0f - rw, y, 44.0f, right_col);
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

        float cy = 208.0f;
        draw_check_row(cy, found_st, "Disc image found", size_buf);
        cy += 46.0f;
        draw_check_row(cy, boot_st, "PlayStation 2 boot executable", disc_.boot.empty() ? "-" : disc_.boot);
        cy += 46.0f;
        draw_check_row(cy, reg_st, "Region", disc_.region.empty() ? "-" : disc_.region);
        cy += 46.0f;
        if (!disc_.sha256.empty()) {
            const DotState hash_st = disc_.status == DiscStatus::kVerified ? kDotDone : kDotFail;
            draw_check_row(cy, hash_st, "Executable checksum (SHA-256)", disc_.sha256.substr(0, 12) + "...");
            cy += 46.0f;
        }
        if (!disc_.message.empty()) {
            ui::DrawTextWrapped(cv, ui::kRajdhani600, 16, 22.0f, disc_.message, 480.0f, cy + 12.0f, 734.0f, 64.0f,
                                disc_.status == DiscStatus::kVerified ? ui::kOk : ui::kNoteText);
        }

        if (Ready()) {
            draw_btn(2, "MAIN MENU", false);
            draw_btn(3, "SORTIE", true);
        }

        bool band_bad = false;
        const std::string band_txt = BandText(&band_bad);
        ui::DrawBand(cv, {36.0f, 622.0f, 1208.0f, 38.0f}, band_txt, band_bad, 1.0f);
        DrawFooter(cv, "The disc path is saved in pc_settings.ini beside the executable", true);
    }

    void RenderMods(ui::Canvas& cv) {
        ui::DrawHeaderStrip(cv, "PARTS", "MODS", 1.0f);

        const ui::CatalogRow* hd_r = ui::FindCatalogRow("hd_textures");
        const ui::CatalogRow* sc_r = ui::FindCatalogRow("hd_texture_scale");
        const ui::CatalogRow* tp_r = ui::FindCatalogRow("texture_pack");
        const bool hd_on = hd_r ? ui::IsOnValue(ui::CurrentSettingValue(*hd_r, true)) : true;
        const std::string hd_sc = sc_r ? ui::ToUpper(ui::CurrentSettingValue(*sc_r, true)) : "4X";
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
        cv.DrawRightSlantBox(52.0f, 96.0f, 220.0f, 26.0f, 13.0f, {44, 159, 196, 95}, {44, 159, 196, 70}, ui::kLine);
        ui::DrawTextCenteredV(cv, ui::kRajdhani700, 14, 2.2f, "BUILT-IN & CUSTOM MODS", 64.0f, 96.0f, 26.0f, ui::kWhite);
        ui::DrawTextCenteredV(cv, ui::kOrbitron900, 26, 2.0f, "MODS & TEXTURES", 52.0f, 134.0f, 34.0f, ui::kWhite);
        cv.FillRectGradH(52, 178, 120, 3, ui::kMars, {255, 106, 47, 0});

        float ly = 196.0f;
        ly = ui::DrawTextWrapped(cv, ui::kRajdhani600, 17, 23.0f,
                                 "The built-in HD Texture Pack upscales every game texture on the GPU with "
                                 "neural/edge-aware super-resolution, mipmaps and 16x anisotropic filtering, "
                                 "including custom AC paint schemes.",
                                 52.0f, ly, 360.0f, 130.0f, ui::kNoteText);
        ly = ui::DrawTextWrapped(cv, ui::kRajdhani600, 17, 23.0f,
                                 "Press Tab in-game to compare HD and original textures live. Custom PCSX2 PNG/DDS "
                                 "packs override individual textures on top.",
                                 52.0f, ly + 10.0f, 360.0f, 100.0f, ui::kNoteText);
        const std::string where_txt =
            tex_exists ? (std::to_string(tex_files) + " custom pack file" + (tex_files == 1 ? "" : "s") + " found.")
                       : "No custom pack folder yet. OPEN FOLDER creates it.";
        ui::DrawTextWrapped(cv, ui::kRajdhani600, 16, 22.0f, where_txt, 52.0f, ly + 10.0f, 360.0f, 60.0f, ui::kIce);

        // Main panel (450, 96, 794, 512).
        cv.DrawChamferPanel(450.0f, 96.0f, 794.0f, 512.0f, 16.0f, ui::kPanelBg, ui::kLine, true);

        auto draw_section_label = [&](float y, const char* left, const char* right) {
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, 13, 2.8f, left, 476.0f, y, 22.0f, ui::kIce);
            const float rw = ui::MeasureText(ui::kOrbitron700, 12, 2.0f, right);
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, 12, 2.0f, right, 1218.0f - rw, y, 22.0f, ui::kMute);
        };

        auto draw_switch = [&](float x, float y, bool on) {
            cv.FillRect(int(x), int(y), 46, 22, ui::kWell);
            cv.StrokeRect(int(x), int(y), 46, 22, ui::kLine, 1);
            cv.FillRect(int(x) + (on ? 23 : 3), int(y) + 3, 18, 14, on ? ui::kIce : ui::Rgba{51, 84, 102, 255});
        };

        draw_section_label(118.0f, "BUILT-IN MOD", "GPU UPSCALER");

        // Row 0: HD Texture Pack toggle.
        {
            const ui::RectF r = ModsItemRect(0);
            const bool sel = (mods_sel_ == 0);
            if (sel) cv.FillRectGradH(int(r.x), int(r.y), int(r.w), int(r.h) - 1, {63, 180, 255, 86}, {63, 180, 255, 10});
            cv.FillRect(int(r.x), int(r.y + r.h) - 1, int(r.w), 1, {63, 180, 255, 36});
            draw_switch(r.x + 8.0f, r.y + 21.0f, hd_on);
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, 19, 0.8f, "HD Texture Pack", r.x + 68.0f, r.y + 8.0f, 24.0f,
                                  sel ? ui::kWhite : ui::kText);
            const float nw = ui::MeasureText(ui::kRajdhani600, 19, 0.8f, "HD Texture Pack");
            cv.FillRect(int(r.x + 68.0f + nw + 10.0f), int(r.y + 11.0f), 74, 18, {44, 159, 196, 46});
            cv.StrokeRect(int(r.x + 68.0f + nw + 10.0f), int(r.y + 11.0f), 74, 18, ui::kLine, 1);
            ui::DrawTextCentered(cv, ui::kOrbitron700, 10, 1.2f, "BUILT-IN", r.x + 68.0f + nw + 10.0f, r.y + 11.0f,
                                 74.0f, 18.0f, ui::kIce);
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, 14, 0.4f,
                                  "Upscales all decoded textures on the GPU (no extra disc assets needed).",
                                  r.x + 68.0f, r.y + 34.0f, 22.0f, ui::kMute);
            const std::string st_txt = hd_on ? (hd_sc + " ON") : "OFF";
            const float sw = ui::MeasureText(ui::kOrbitron700, 14, 1.0f, st_txt);
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, 14, 1.0f, st_txt, r.x + r.w - sw - 8.0f, r.y, r.h,
                                  hd_on ? ui::kWhite : ui::kMute);
        }

        // Row 1: Upscale resolution (4X / 2X).
        {
            const ui::RectF r = ModsItemRect(1);
            const bool sel = (mods_sel_ == 1);
            if (sel) cv.FillRectGradH(int(r.x), int(r.y), int(r.w), int(r.h) - 1, {63, 180, 255, 86}, {63, 180, 255, 10});
            cv.FillRect(int(r.x), int(r.y + r.h) - 1, int(r.w), 1, {63, 180, 255, 36});
            const u8 alpha = hd_on ? 255 : 120;
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, 18, 0.8f, "Upscale resolution", r.x + 8.0f, r.y, r.h,
                                  ui::WithAlpha(sel ? ui::kWhite : ui::kText, alpha));
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, 14, 0.4f, "4x is sharpest; 2x uses less VRAM", r.x + 178.0f,
                                  r.y, r.h, ui::WithAlpha(ui::kMute, alpha));
            const float sw = ui::MeasureText(ui::kOrbitron700, 14, 1.0f, hd_sc);
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, 14, 1.0f, hd_sc, r.x + r.w - sw - 8.0f, r.y, r.h,
                                  ui::WithAlpha(ui::kWhite, alpha));
        }

        draw_section_label(286.0f, "CUSTOM TEXTURE PACK", "PCSX2 FORMAT");

        // Row 2: Custom texture pack toggle.
        {
            const ui::RectF r = ModsItemRect(2);
            const bool sel = (mods_sel_ == 2);
            if (sel) cv.FillRectGradH(int(r.x), int(r.y), int(r.w), int(r.h) - 1, {63, 180, 255, 86}, {63, 180, 255, 10});
            cv.FillRect(int(r.x), int(r.y + r.h) - 1, int(r.w), 1, {63, 180, 255, 36});
            draw_switch(r.x + 8.0f, r.y + 21.0f, tp_on);
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, 19, 0.8f, "Use custom texture pack", r.x + 68.0f, r.y + 8.0f,
                                  24.0f, sel ? ui::kWhite : ui::kText);
            ui::DrawTextCenteredV(cv, ui::kRajdhani600, 14, 0.4f,
                                  "Overrides built-in HD textures with PNG/DDS files in the pack folder.",
                                  r.x + 68.0f, r.y + 34.0f, 22.0f, ui::kMute);
            const char* st_txt = tp_on ? "ON" : "OFF";
            const float sw = ui::MeasureText(ui::kOrbitron700, 14, 1.0f, st_txt);
            ui::DrawTextCenteredV(cv, ui::kOrbitron700, 14, 1.0f, st_txt, r.x + r.w - sw - 8.0f, r.y, r.h,
                                  tp_on ? ui::kWhite : ui::kMute);
        }

        // Folder status row.
        ui::DrawTextCenteredV(cv, ui::kOrbitron700, 12, 2.4f, "PACK FOLDER", 476.0f, 400.0f, 20.0f, ui::kIce);
        cv.FillRect(476, 474, 742, 1, {63, 180, 255, 36});
        if (tex_exists) cv.FillRect(480, 444, 12, 12, ui::kOk);
        else cv.StrokeRect(480, 444, 12, 12, ui::kMute, 1);
        const std::string right_cnt =
            tex_exists ? (std::to_string(tex_files) + " FILE" + (tex_files == 1 ? "" : "S")) : "NOT FOUND";
        const float rcw = ui::MeasureText(ui::kOrbitron700, 14, 0.8f, right_cnt);
        ui::DrawTextCenteredV(cv, ui::kRajdhani600, 17, 0.4f, tex_dir, 506.0f, 428.0f, 44.0f,
                              tex_exists ? ui::kText : ui::WithAlpha(ui::kText, 130), 690.0f - rcw);
        ui::DrawTextCenteredV(cv, ui::kOrbitron700, 14, 0.8f, right_cnt, 1214.0f - rcw, 428.0f, 44.0f,
                              tex_exists ? ui::kWhite : ui::kMute);
        ui::DrawTextCenteredV(cv, ui::kRajdhani600, 15, 0.4f,
                              "Drop PNG or DDS texture replacements in this folder beside pc_settings.ini.", 476.0f,
                              484.0f, 26.0f, ui::kNoteText);

        // Row 3: OPEN FOLDER button.
        {
            const ui::RectF b = ModsItemRect(3);
            const bool sel = (mods_sel_ == 3);
            cv.DrawSlantBox(b.x, b.y, b.w, b.h, 10.0f,
                            sel ? ui::Rgba{63, 180, 255, 145} : ui::Rgba{44, 159, 196, 78},
                            sel ? ui::kAmber : ui::kLine, sel ? 2.0f : 1.1f);
            ui::DrawTextCentered(cv, ui::kOrbitron700, 14, 1.8f, "OPEN FOLDER", b.x, b.y, b.w, b.h,
                                 sel ? ui::kWhite : ui::kText);
        }

        bool band_bad = false;
        const std::string band_txt = BandText(&band_bad);
        ui::DrawBand(cv, {36.0f, 622.0f, 1208.0f, 38.0f}, band_txt, band_bad, 1.0f);
        const std::string hd_foot =
            hd_on ? ("Built-in HD Texture Pack (" + hd_sc + ") active") : "Built-in HD Texture Pack off";
        const std::string foot = (tex_exists && tex_files > 0)
                                     ? (hd_foot + " \xc2\xb7 " + std::to_string(tex_files) + " custom file" +
                                        (tex_files == 1 ? "" : "s"))
                                     : hd_foot;
        DrawFooter(cv, foot, true);
    }

    ps2host::LauncherContext* ctx_ = nullptr;
    Screen screen_ = Screen::kTitle;
    int title_sel_ = 0;
    int setup_sel_ = 0;
    int mods_sel_ = 0;
    bool user_moved_title_ = false;
    bool done_ = false;
    bool start_game_ = false;
    u64 tick_ = 0;
    ui::SettingsScreenState settings_;

    DiscInfo disc_;
    std::string flash_;
    bool flash_bad_ = false;
    u64 flash_until_ = 0;

    std::atomic<bool> shutdown_{false};
    std::atomic<u64> verify_gen_{0};
    std::mutex async_lock_;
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
