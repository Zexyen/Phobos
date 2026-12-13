/*
 * Armored Core 2 (Phobos): In-game settings panel powered by Affogato's
 * launcher/settings.json catalog and themed to match Armored Core 2's HUD
 * and the Affogato SYSTEM screen.
 *
 * Cross-platform software renderer (stb_truetype with embedded OFL Orbitron
 * and Rajdhani fonts + anti-aliased vector primitives) drawn into a BGRA
 * buffer handed to ps2host::SetWindowPanel(). Works identically on Linux,
 * Windows, Vulkan, Direct3D 11, and SDL backends.
 *
 * Controls:
 *   F9 / L3+R3          open / close
 *   Esc / Circle / RMB  close (or cancel key rebinding)
 *   Up / Down / D-pad   move selection (with hold-to-repeat)
 *   Left / Right        step choice or slider
 *   Enter / Cross       cycle choice, rebind key, or activate RESET TAB
 *   PgUp / PgDn / Q / E switch tab (L1 / R1 on a controller)
 *   Del / Backspace / △ reset the selected setting to default
 *   Mouse               hover to select, click tabs/arrows/rows/buttons,
 *                       drag slider tracks, scroll wheel
 */

#include "settings_panel.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "controls.h"
#include "widescreen.h"

#include "ps2host/bindings.h"
#include "ps2host/high_fps.h"
#include "ps2host/platform.h"
#include "ps2host/run.h"
#include "ps2host/settings.h"
#include "ps2host/texture_pack.h"

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

namespace ac2 {
namespace {

// ------------------------------------------------------------------ generated catalog & fonts

enum class SettingKind : u8 { kChoice, kSlider, kKey, kPath };
enum PlatformMask : u8 { kPlatAll = 0xFF, kPlatLinux = 1 << 0, kPlatWindows = 1 << 1 };

struct CatalogRow {
    const char* key;
    const char* label;
    SettingKind kind;
    const char* const* values;
    const char* const* labels;
    int value_count;
    int min_val, max_val, step_val;
    const char* unit;
    const char* def_val;
    const char* help;
    const char* screen;
    u8 platforms;
};

struct CatalogTab {
    const char* id;
    const char* title;
    const CatalogRow* rows;
    int row_count;
};

#include "settings_catalog.inc"
#include "settings_fonts.inc"

// ------------------------------------------------------------------ AC2 / Phobos palette

struct Rgba {
    u8 r, g, b, a;
};

constexpr Rgba kVoid      = {3, 7, 15, 255};
constexpr Rgba kBgCenter  = {11, 33, 66, 255};
constexpr Rgba kBgMid     = {5, 13, 28, 255};
constexpr Rgba kWinBorder = {16, 36, 58, 255};
constexpr Rgba kPanelBg   = {14, 52, 66, 148};
constexpr Rgba kPanel2Bg  = {9, 32, 44, 210};
constexpr Rgba kLine      = {44, 159, 196, 255};
constexpr Rgba kLineDim   = {63, 180, 255, 74};
constexpr Rgba kCyan      = {63, 180, 255, 255};
constexpr Rgba kIce       = {95, 224, 255, 255};
constexpr Rgba kText      = {214, 236, 245, 255};
constexpr Rgba kRowText   = {207, 230, 240, 255};
constexpr Rgba kNoteText  = {169, 199, 212, 255};
constexpr Rgba kMute      = {127, 163, 181, 255};
constexpr Rgba kMars      = {255, 106, 47, 255};
constexpr Rgba kAmber     = {255, 210, 58, 255};
constexpr Rgba kDarkText  = {2, 16, 24, 255};
constexpr Rgba kWell      = {2, 10, 18, 215};
constexpr Rgba kWhite     = {255, 255, 255, 255};
constexpr Rgba kGlyphBg   = {11, 26, 40, 255};
constexpr Rgba kGlyphX    = {90, 176, 255, 255};
constexpr Rgba kGlyphO    = {255, 75, 92, 255};
constexpr Rgba kGlyphTri  = {63, 224, 154, 255};

constexpr Rgba WithAlpha(Rgba c, u8 a) { return {c.r, c.g, c.b, a}; }

inline u32 PackBgra(u8 r, u8 g, u8 b) {
    return 0xFF000000u | (u32(r) << 16) | (u32(g) << 8) | u32(b);
}

std::string ToUpper(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(char(std::toupper(c)));
    return out;
}

std::string ToLower(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(char(std::tolower(c)));
    return out;
}

// ------------------------------------------------------------------ 2D software canvas

struct Canvas {
    int w = 0, h = 0;
    std::vector<u32>* pixels = nullptr;

    void Blend(int x, int y, u8 r, u8 g, u8 b, u8 a) {
        if (x < 0 || y < 0 || x >= w || y >= h || a == 0) return;
        u32& dst = (*pixels)[std::size_t(y) * std::size_t(w) + std::size_t(x)];
        if (a == 255) {
            dst = PackBgra(r, g, b);
            return;
        }
        const u32 dr = (dst >> 16) & 0xFFu;
        const u32 dg = (dst >> 8) & 0xFFu;
        const u32 db = dst & 0xFFu;
        const u32 inv = 255u - u32(a);
        const u8 or_ = u8((dr * inv + u32(r) * u32(a) + 127u) / 255u);
        const u8 og = u8((dg * inv + u32(g) * u32(a) + 127u) / 255u);
        const u8 ob = u8((db * inv + u32(b) * u32(a) + 127u) / 255u);
        dst = PackBgra(or_, og, ob);
    }

    void Blend(int x, int y, Rgba c) { Blend(x, y, c.r, c.g, c.b, c.a); }

    void FillRect(int x0, int y0, int rw, int rh, Rgba c) {
        const int x1 = std::min(w, x0 + rw);
        const int y1 = std::min(h, y0 + rh);
        x0 = std::max(0, x0);
        y0 = std::max(0, y0);
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) Blend(x, y, c);
    }

    void FillRectGradH(int x0, int y0, int rw, int rh, Rgba left, Rgba right) {
        if (rw <= 0 || rh <= 0) return;
        const int cx0 = std::max(0, x0), cx1 = std::min(w, x0 + rw);
        const int cy0 = std::max(0, y0), cy1 = std::min(h, y0 + rh);
        const float denom = float(std::max(1, rw - 1));
        for (int x = cx0; x < cx1; ++x) {
            const float t = float(x - x0) / denom;
            const Rgba c{
                u8(left.r + (right.r - left.r) * t + 0.5f),
                u8(left.g + (right.g - left.g) * t + 0.5f),
                u8(left.b + (right.b - left.b) * t + 0.5f),
                u8(left.a + (right.a - left.a) * t + 0.5f),
            };
            for (int y = cy0; y < cy1; ++y) Blend(x, y, c);
        }
    }

    void FillRectGradV(int x0, int y0, int rw, int rh, Rgba top, Rgba bot) {
        if (rw <= 0 || rh <= 0) return;
        const int cx0 = std::max(0, x0), cx1 = std::min(w, x0 + rw);
        const int cy0 = std::max(0, y0), cy1 = std::min(h, y0 + rh);
        const float denom = float(std::max(1, rh - 1));
        for (int y = cy0; y < cy1; ++y) {
            const float t = float(y - y0) / denom;
            const Rgba c{
                u8(top.r + (bot.r - top.r) * t + 0.5f),
                u8(top.g + (bot.g - top.g) * t + 0.5f),
                u8(top.b + (bot.b - top.b) * t + 0.5f),
                u8(top.a + (bot.a - top.a) * t + 0.5f),
            };
            for (int x = cx0; x < cx1; ++x) Blend(x, y, c);
        }
    }

    void StrokeRect(int x0, int y0, int rw, int rh, Rgba c, int thickness = 1) {
        if (rw <= 0 || rh <= 0) return;
        FillRect(x0, y0, rw, thickness, c);
        FillRect(x0, y0 + rh - thickness, rw, thickness, c);
        FillRect(x0, y0 + thickness, thickness, std::max(0, rh - 2 * thickness), c);
        FillRect(x0 + rw - thickness, y0 + thickness, thickness, std::max(0, rh - 2 * thickness), c);
    }

    void StrokeDashedRect(int x0, int y0, int rw, int rh, Rgba c, int dash = 5, int gap = 3) {
        const int period = std::max(1, dash + gap);
        for (int i = 0; i < rw; ++i) {
            if ((i % period) < dash) {
                Blend(x0 + i, y0, c);
                Blend(x0 + i, y0 + rh - 1, c);
            }
        }
        for (int i = 0; i < rh; ++i) {
            if ((i % period) < dash) {
                Blend(x0, y0 + i, c);
                Blend(x0 + rw - 1, y0 + i, c);
            }
        }
    }

    // Distance-based anti-aliased line segment with arbitrary thickness.
    void DrawLineAA(float x0, float y0, float x1, float y1, Rgba c, float thickness = 1.0f) {
        const float dx = x1 - x0, dy = y1 - y0;
        const float len2 = dx * dx + dy * dy;
        if (len2 < 1e-4f) return;
        const float pad = thickness * 0.5f + 1.25f;
        const int min_x = std::max(0, int(std::floor(std::min(x0, x1) - pad)));
        const int max_x = std::min(w - 1, int(std::ceil(std::max(x0, x1) + pad)));
        const int min_y = std::max(0, int(std::floor(std::min(y0, y1) - pad)));
        const int max_y = std::min(h - 1, int(std::ceil(std::max(y0, y1) + pad)));
        const float half = thickness * 0.5f;
        const float inv_len2 = 1.0f / len2;
        for (int y = min_y; y <= max_y; ++y) {
            const float py = float(y) + 0.5f;
            for (int x = min_x; x <= max_x; ++x) {
                const float px = float(x) + 0.5f;
                const float t = std::clamp(((px - x0) * dx + (py - y0) * dy) * inv_len2, 0.0f, 1.0f);
                const float cx = x0 + t * dx, cy = y0 + t * dy;
                const float dist = std::hypot(px - cx, py - cy);
                const float cov = std::clamp(half + 0.5f - dist, 0.0f, 1.0f);
                if (cov > 0.0f) Blend(x, y, c.r, c.g, c.b, u8(float(c.a) * cov + 0.5f));
            }
        }
    }

    struct Pt {
        float x, y;
    };

    // Anti-aliased polygon fill (4x vertical sub-sampling on edges).
    void FillPolygon(const Pt* pts, int n, Rgba c, const Rgba* grad_right = nullptr, float gx0 = 0.0f,
                     float gx1 = 1.0f) {
        if (n < 3) return;
        float min_y = pts[0].y, max_y = pts[0].y;
        for (int i = 1; i < n; ++i) {
            min_y = std::min(min_y, pts[i].y);
            max_y = std::max(max_y, pts[i].y);
        }
        const int iy0 = std::max(0, int(std::floor(min_y)));
        const int iy1 = std::min(h - 1, int(std::ceil(max_y)));
        std::vector<float> xs;
        xs.reserve(std::size_t(n));
        for (int y = iy0; y <= iy1; ++y) {
            const float sy = float(y) + 0.5f;
            xs.clear();
            for (int i = 0; i < n; ++i) {
                const Pt& a = pts[i];
                const Pt& b = pts[(i + 1) % n];
                if ((a.y <= sy && b.y > sy) || (b.y <= sy && a.y > sy)) {
                    const float t = (sy - a.y) / (b.y - a.y);
                    xs.push_back(a.x + t * (b.x - a.x));
                }
            }
            std::sort(xs.begin(), xs.end());
            for (std::size_t k = 0; k + 1 < xs.size(); k += 2) {
                const float fx0 = xs[k], fx1 = xs[k + 1];
                const int ix0 = std::max(0, int(std::floor(fx0)));
                const int ix1 = std::min(w - 1, int(std::ceil(fx1)));
                for (int x = ix0; x <= ix1; ++x) {
                    const float left = std::max(fx0, float(x));
                    const float right = std::min(fx1, float(x) + 1.0f);
                    const float cov = std::clamp(right - left, 0.0f, 1.0f);
                    if (cov <= 0.0f) continue;
                    Rgba col = c;
                    if (grad_right) {
                        const float gt = std::clamp((float(x) - gx0) / std::max(1.0f, gx1 - gx0), 0.0f, 1.0f);
                        col.r = u8(c.r + (grad_right->r - c.r) * gt + 0.5f);
                        col.g = u8(c.g + (grad_right->g - c.g) * gt + 0.5f);
                        col.b = u8(c.b + (grad_right->b - c.b) * gt + 0.5f);
                        col.a = u8(c.a + (grad_right->a - c.a) * gt + 0.5f);
                    }
                    Blend(x, y, col.r, col.g, col.b, u8(float(col.a) * cov + 0.5f));
                }
            }
        }
    }

    void StrokePolygon(const Pt* pts, int n, Rgba c, float thickness = 1.0f) {
        for (int i = 0; i < n; ++i) {
            const Pt& a = pts[i];
            const Pt& b = pts[(i + 1) % n];
            DrawLineAA(a.x, a.y, b.x, b.y, c, thickness);
        }
    }

    void FillCircleAA(float cx, float cy, float radius, Rgba c) {
        const int x0 = std::max(0, int(std::floor(cx - radius - 1.0f)));
        const int x1 = std::min(w - 1, int(std::ceil(cx + radius + 1.0f)));
        const int y0 = std::max(0, int(std::floor(cy - radius - 1.0f)));
        const int y1 = std::min(h - 1, int(std::ceil(cy + radius + 1.0f)));
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                const float d = std::hypot(float(x) + 0.5f - cx, float(y) + 0.5f - cy);
                const float cov = std::clamp(radius + 0.5f - d, 0.0f, 1.0f);
                if (cov > 0.0f) Blend(x, y, c.r, c.g, c.b, u8(float(c.a) * cov + 0.5f));
            }
        }
    }

    void StrokeCircleAA(float cx, float cy, float radius, Rgba c, float thickness = 1.5f) {
        const float outer = radius + thickness * 0.5f;
        const int x0 = std::max(0, int(std::floor(cx - outer - 1.0f)));
        const int x1 = std::min(w - 1, int(std::ceil(cx + outer + 1.0f)));
        const int y0 = std::max(0, int(std::floor(cy - outer - 1.0f)));
        const int y1 = std::min(h - 1, int(std::ceil(cy + outer + 1.0f)));
        const float half = thickness * 0.5f;
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                const float d = std::fabs(std::hypot(float(x) + 0.5f - cx, float(y) + 0.5f - cy) - radius);
                const float cov = std::clamp(half + 0.5f - d, 0.0f, 1.0f);
                if (cov > 0.0f) Blend(x, y, c.r, c.g, c.b, u8(float(c.a) * cov + 0.5f));
            }
        }
    }

    // Affogato chamfered panel (top-left & bottom-right diagonal cut corners + cyan border + ice corner mark).
    void DrawChamferPanel(float x, float y, float pw, float ph, float cut, Rgba fill, Rgba border,
                          bool top_left_accent = true) {
        const Pt poly[6] = {
            {x + cut, y},
            {x + pw, y},
            {x + pw, y + ph - cut},
            {x + pw - cut, y + ph},
            {x, y + ph},
            {x, y + cut},
        };
        FillPolygon(poly, 6, fill);
        StrokePolygon(poly, 6, border, 1.15f);
        if (top_left_accent) {
            // Crisp bright ice accent along the top-left chamfer & corner (matches .panel::before).
            const float arm = cut * 1.15f;
            DrawLineAA(x + cut, y, x + cut + arm, y, kIce, 2.0f);
            DrawLineAA(x, y + cut, x + cut, y, kIce, 2.0f);
            DrawLineAA(x, y + cut, x, y + cut + arm, kIce, 2.0f);
        }
    }

    // Slanted parallelogram tab/button (matches .tab and .btn).
    void DrawSlantBox(float x, float y, float bw, float bh, float slant, Rgba fill, Rgba border,
                      float border_thick = 1.1f) {
        const Pt poly[4] = {
            {x + slant, y},
            {x + bw, y},
            {x + bw - slant, y + bh},
            {x, y + bh},
        };
        FillPolygon(poly, 4, fill);
        StrokePolygon(poly, 4, border, border_thick);
    }

    // Right-slanted badge (matches .ptab and .head .bar).
    void DrawRightSlantBox(float x, float y, float bw, float bh, float slant, Rgba fill_l, Rgba fill_r, Rgba border) {
        const Pt poly[4] = {
            {x, y},
            {x + bw, y},
            {x + bw - slant, y + bh},
            {x, y + bh},
        };
        FillPolygon(poly, 4, fill_l, &fill_r, x, x + bw);
        StrokePolygon(poly, 4, border, 1.1f);
    }
};

// ------------------------------------------------------------------ TrueType font cache

enum FontId : int { kOrbitron700 = 0, kOrbitron900 = 1, kRajdhani600 = 2, kRajdhani700 = 3, kFontCount = 4 };

struct Glyph {
    int w = 0, h = 0;
    int xoff = 0, yoff = 0;
    float advance = 0.0f;
    std::vector<u8> bitmap;
};

struct FontBank {
    stbtt_fontinfo info[kFontCount]{};
    bool loaded[kFontCount]{};
    std::unordered_map<u64, Glyph> cache;

    void EnsureLoaded() {
        if (loaded[0]) return;
        const unsigned char* data[kFontCount] = {kFontOrbitron700, kFontOrbitron900, kFontRajdhani600,
                                                 kFontRajdhani700};
        for (int i = 0; i < kFontCount; ++i) {
            loaded[i] = stbtt_InitFont(&info[i], data[i], stbtt_GetFontOffsetForIndex(data[i], 0)) != 0;
        }
    }

    const Glyph& GetGlyph(FontId id, int px_size, int cp) {
        EnsureLoaded();
        const int sz = std::clamp(px_size, 8, 96);
        const u64 key = (u64(id) << 40) | (u64(sz) << 24) | u64(cp & 0xFFFFFF);
        auto it = cache.find(key);
        if (it != cache.end()) return it->second;

        Glyph g{};
        if (loaded[id]) {
            const float scale = stbtt_ScaleForPixelHeight(&info[id], float(sz));
            int adv = 0, lsb = 0;
            stbtt_GetCodepointHMetrics(&info[id], cp, &adv, &lsb);
            g.advance = float(adv) * scale;
            int gw = 0, gh = 0, gx = 0, gy = 0;
            unsigned char* bmp = stbtt_GetCodepointBitmap(&info[id], scale, scale, cp, &gw, &gh, &gx, &gy);
            if (bmp && gw > 0 && gh > 0) {
                g.w = gw;
                g.h = gh;
                g.xoff = gx;
                g.yoff = gy;
                g.bitmap.assign(bmp, bmp + std::size_t(gw) * std::size_t(gh));
            }
            if (bmp) stbtt_FreeBitmap(bmp, nullptr);
        }
        return cache.emplace(key, std::move(g)).first->second;
    }

    void VerticalMetrics(FontId id, int px_size, float* ascent, float* descent) {
        EnsureLoaded();
        const int sz = std::clamp(px_size, 8, 96);
        if (!loaded[id]) {
            *ascent = float(sz) * 0.8f;
            *descent = -float(sz) * 0.2f;
            return;
        }
        const float scale = stbtt_ScaleForPixelHeight(&info[id], float(sz));
        int a = 0, d = 0, lg = 0;
        stbtt_GetFontVMetrics(&info[id], &a, &d, &lg);
        *ascent = float(a) * scale;
        *descent = float(d) * scale;
    }

    // Minimal UTF-8 decoder (handles ASCII + common punctuation like '·' U+00B7 and '…' U+2026).
    static int NextCodepoint(const std::string& s, std::size_t* pos) {
        const unsigned char c0 = static_cast<unsigned char>(s[*pos]);
        if (c0 < 0x80) {
            ++(*pos);
            return c0;
        }
        if ((c0 & 0xE0) == 0xC0 && *pos + 1 < s.size()) {
            const int cp = ((c0 & 0x1F) << 6) | (static_cast<unsigned char>(s[*pos + 1]) & 0x3F);
            *pos += 2;
            return cp;
        }
        if ((c0 & 0xF0) == 0xE0 && *pos + 2 < s.size()) {
            const int cp = ((c0 & 0x0F) << 12) | ((static_cast<unsigned char>(s[*pos + 1]) & 0x3F) << 6) |
                           (static_cast<unsigned char>(s[*pos + 2]) & 0x3F);
            *pos += 3;
            return cp;
        }
        ++(*pos);
        return '?';
    }

    float Measure(FontId id, int px_size, float letter_spacing, const std::string& text) {
        float w = 0.0f;
        std::size_t pos = 0;
        int prev = 0;
        const float scale = loaded[id] ? stbtt_ScaleForPixelHeight(&info[id], float(std::clamp(px_size, 8, 96))) : 0.0f;
        while (pos < text.size()) {
            const int cp = NextCodepoint(text, &pos);
            if (prev && loaded[id]) w += float(stbtt_GetCodepointKernAdvance(&info[id], prev, cp)) * scale;
            w += GetGlyph(id, px_size, cp).advance;
            if (pos < text.size()) w += letter_spacing;
            prev = cp;
        }
        return w;
    }

    std::string Truncate(FontId id, int px_size, float letter_spacing, const std::string& text, float max_w) {
        if (max_w <= 0.0f || Measure(id, px_size, letter_spacing, text) <= max_w) return text;
        const std::string ell = "...";
        const float ell_w = Measure(id, px_size, letter_spacing, ell);
        std::string out;
        std::size_t pos = 0;
        while (pos < text.size()) {
            const std::size_t start = pos;
            NextCodepoint(text, &pos);
            std::string cand = out + text.substr(start, pos - start);
            if (Measure(id, px_size, letter_spacing, cand) + ell_w > max_w) break;
            out = std::move(cand);
        }
        return out + ell;
    }

    void DrawText(Canvas& cv, FontId id, int px_size, float letter_spacing, const std::string& text, float x,
                  float baseline_y, Rgba color, float max_w = -1.0f) {
        EnsureLoaded();
        const std::string shown = max_w > 0.0f ? Truncate(id, px_size, letter_spacing, text, max_w) : text;
        const float scale = loaded[id] ? stbtt_ScaleForPixelHeight(&info[id], float(std::clamp(px_size, 8, 96))) : 0.0f;
        float pen_x = x;
        std::size_t pos = 0;
        int prev = 0;
        while (pos < shown.size()) {
            const int cp = NextCodepoint(shown, &pos);
            if (prev && loaded[id]) pen_x += float(stbtt_GetCodepointKernAdvance(&info[id], prev, cp)) * scale;
            const Glyph& g = GetGlyph(id, px_size, cp);
            const int gx0 = int(std::round(pen_x)) + g.xoff;
            const int gy0 = int(std::round(baseline_y)) + g.yoff;
            for (int row = 0; row < g.h; ++row) {
                for (int col = 0; col < g.w; ++col) {
                    const u8 cov = g.bitmap[std::size_t(row) * std::size_t(g.w) + std::size_t(col)];
                    if (cov == 0) continue;
                    const u8 a = u8((u32(cov) * u32(color.a) + 127u) / 255u);
                    cv.Blend(gx0 + col, gy0 + row, color.r, color.g, color.b, a);
                }
            }
            pen_x += g.advance + letter_spacing;
            prev = cp;
        }
    }

    // Hollow outlined glowing text for the AC2 "SYSTEM" header.
    void DrawTextOutlined(Canvas& cv, FontId id, int px_size, float letter_spacing, const std::string& text, float x,
                          float baseline_y, Rgba stroke, Rgba interior, Rgba glow) {
        EnsureLoaded();
        const float scale = loaded[id] ? stbtt_ScaleForPixelHeight(&info[id], float(std::clamp(px_size, 8, 96))) : 0.0f;
        float pen_x = x;
        std::size_t pos = 0;
        int prev = 0;
        while (pos < text.size()) {
            const int cp = NextCodepoint(text, &pos);
            if (prev && loaded[id]) pen_x += float(stbtt_GetCodepointKernAdvance(&info[id], prev, cp)) * scale;
            const Glyph& g = GetGlyph(id, px_size, cp);
            if (g.w > 0 && g.h > 0) {
                const int pad = 3;
                const int bw = g.w + pad * 2, bh = g.h + pad * 2;
                std::vector<u8> dil_glow(std::size_t(bw) * std::size_t(bh), 0);
                std::vector<u8> dil_stroke(std::size_t(bw) * std::size_t(bh), 0);
                auto sample = [&](int sx, int sy) -> u8 {
                    if (sx < 0 || sy < 0 || sx >= g.w || sy >= g.h) return 0;
                    return g.bitmap[std::size_t(sy) * std::size_t(g.w) + std::size_t(sx)];
                };
                for (int y = 0; y < bh; ++y) {
                    for (int x2 = 0; x2 < bw; ++x2) {
                        const int gx = x2 - pad, gy = y - pad;
                        u8 m_stroke = 0, m_glow = 0;
                        for (int dy = -2; dy <= 2; ++dy) {
                            for (int dx = -2; dx <= 2; ++dx) {
                                const int d2 = dx * dx + dy * dy;
                                const u8 s = sample(gx + dx, gy + dy);
                                if (d2 <= 2 && s > m_stroke) m_stroke = s;
                                if (d2 <= 6 && s > m_glow) m_glow = s;
                            }
                        }
                        dil_stroke[std::size_t(y) * std::size_t(bw) + std::size_t(x2)] = m_stroke;
                        dil_glow[std::size_t(y) * std::size_t(bw) + std::size_t(x2)] = m_glow;
                    }
                }
                const int gx0 = int(std::round(pen_x)) + g.xoff - pad;
                const int gy0 = int(std::round(baseline_y)) + g.yoff - pad;
                for (int y = 0; y < bh; ++y) {
                    for (int x2 = 0; x2 < bw; ++x2) {
                        const std::size_t idx = std::size_t(y) * std::size_t(bw) + std::size_t(x2);
                        const u8 orig = sample(x2 - pad, y - pad);
                        const u8 gcov = dil_glow[idx];
                        if (gcov > 0) {
                            cv.Blend(gx0 + x2, gy0 + y, glow.r, glow.g, glow.b,
                                     u8((u32(gcov) * u32(glow.a) + 127u) / 255u));
                        }
                        const u8 scov = dil_stroke[idx];
                        if (scov > orig) {
                            const u8 edge = u8(scov - orig);
                            cv.Blend(gx0 + x2, gy0 + y, stroke.r, stroke.g, stroke.b,
                                     u8((u32(edge) * u32(stroke.a) + 127u) / 255u));
                        }
                        if (orig > 0) {
                            cv.Blend(gx0 + x2, gy0 + y, interior.r, interior.g, interior.b,
                                     u8((u32(orig) * u32(interior.a) + 127u) / 255u));
                        }
                    }
                }
            }
            pen_x += g.advance + letter_spacing;
            prev = cp;
        }
    }

    // Draws text vertically centered inside [y0, y0 + bh].
    void DrawTextCenteredV(Canvas& cv, FontId id, int px_size, float letter_spacing, const std::string& text, float x,
                           float y0, float bh, Rgba color, float max_w = -1.0f) {
        float asc = 0.0f, desc = 0.0f;
        VerticalMetrics(id, px_size, &asc, &desc);
        const float baseline = y0 + (bh + asc + desc * 0.5f) * 0.5f;
        DrawText(cv, id, px_size, letter_spacing, text, x, baseline, color, max_w);
    }

    // Draws text horizontally and vertically centered inside [x0, x0 + bw] x [y0, y0 + bh].
    void DrawTextCentered(Canvas& cv, FontId id, int px_size, float letter_spacing, const std::string& text, float x0,
                          float y0, float bw, float bh, Rgba color) {
        const std::string shown = Truncate(id, px_size, letter_spacing, text, bw);
        const float tw = Measure(id, px_size, letter_spacing, shown);
        DrawTextCenteredV(cv, id, px_size, letter_spacing, shown, x0 + (bw - tw) * 0.5f, y0, bh, color);
    }

    // Word-wraps text into [x0, x0 + max_w], returns final y below the last line.
    float DrawTextWrapped(Canvas& cv, FontId id, int px_size, float line_h, const std::string& text, float x0, float y0,
                          float max_w, float max_h, Rgba color) {
        float asc = 0.0f, desc = 0.0f;
        VerticalMetrics(id, px_size, &asc, &desc);
        std::vector<std::string> words;
        std::size_t i = 0;
        while (i < text.size()) {
            while (i < text.size() && text[i] == ' ') ++i;
            const std::size_t start = i;
            while (i < text.size() && text[i] != ' ') ++i;
            if (i > start) words.push_back(text.substr(start, i - start));
        }
        std::string line;
        float y = y0;
        auto flush = [&] {
            if (line.empty() || y + line_h > y0 + max_h + 2.0f) return;
            DrawText(cv, id, px_size, 0.2f, line, x0, y + asc, color, max_w);
            y += line_h;
            line.clear();
        };
        for (const std::string& word : words) {
            std::string cand = line.empty() ? word : line + " " + word;
            if (!line.empty() && Measure(id, px_size, 0.2f, cand) > max_w) {
                flush();
                line = word;
            } else {
                line = std::move(cand);
            }
        }
        flush();
        return y;
    }
};

FontBank& Fonts() {
    static FontBank bank;
    return bank;
}

// ------------------------------------------------------------------ cached Phobos backdrop

struct BackdropCache {
    int w = 0, h = 0;
    std::vector<u32> pixels;
};

BackdropCache& Backdrop() {
    static BackdropCache cache;
    return cache;
}

const std::vector<u32>& GetBackdrop(int w, int h) {
    BackdropCache& c = Backdrop();
    if (c.w == w && c.h == h && c.pixels.size() == std::size_t(w) * std::size_t(h)) return c.pixels;

    c.w = w;
    c.h = h;
    c.pixels.assign(std::size_t(w) * std::size_t(h), PackBgra(kVoid.r, kVoid.g, kVoid.b));

    // 1. Deep space radial gradient (centered at 70%, 40%) + subtle scanlines + vignette.
    const float cx = float(w) * 0.70f;
    const float cy = float(h) * 0.40f;
    const float rx = float(w) * 0.72f;
    const float ry = float(h) * 0.72f;
    const float vcx = float(w) * 0.50f;
    const float vcy = float(h) * 0.50f;
    const float vrx = float(w) * 0.55f;
    const float vry = float(h) * 0.55f;

    for (int y = 0; y < h; ++y) {
        const float dy = (float(y) - cy) / ry;
        const float vdy = (float(y) - vcy) / vry;
        const float scan = (y % 3 == 0) ? 0.86f : 1.0f;
        for (int x = 0; x < w; ++x) {
            const float dx = (float(x) - cx) / rx;
            const float d = std::min(1.0f, std::sqrt(dx * dx + dy * dy));
            float r, g, b;
            if (d < 0.55f) {
                const float t = d / 0.55f;
                r = kBgCenter.r + (kBgMid.r - kBgCenter.r) * t;
                g = kBgCenter.g + (kBgMid.g - kBgCenter.g) * t;
                b = kBgCenter.b + (kBgMid.b - kBgCenter.b) * t;
            } else {
                const float t = (d - 0.55f) / 0.45f;
                r = kBgMid.r + (kVoid.r - kBgMid.r) * t;
                g = kBgMid.g + (kVoid.g - kBgMid.g) * t;
                b = kBgMid.b + (kVoid.b - kBgMid.b) * t;
            }
            // Subtle edge vignette.
            const float vdx = (float(x) - vcx) / vrx;
            const float vd = std::sqrt(vdx * vdx + vdy * vdy);
            float vig = 1.0f;
            if (vd > 0.72f) {
                const float vt = std::min(1.0f, (vd - 0.72f) / 0.65f);
                vig = 1.0f - vt * 0.42f;
            }
            const float mul = scan * vig;
            c.pixels[std::size_t(y) * std::size_t(w) + std::size_t(x)] =
                PackBgra(u8(std::clamp(r * mul, 0.0f, 255.0f)), u8(std::clamp(g * mul, 0.0f, 255.0f)),
                         u8(std::clamp(b * mul, 0.0f, 255.0f)));
        }
    }

    // 2. Hexagonal tunnel wireframe (matching Affogato launcher/ui/index.html SVG).
    Canvas cv{w, h, &c.pixels};
    const float sx = float(w) / 1280.0f;
    const float sy = float(h) / 720.0f;
    const float vx = 860.0f * sx;
    const float vy = 330.0f * sy;

    // Six radial perspective rays from the vanishing point.
    constexpr float kAngles[6] = {
        0.52359878f,   //  30 deg
        1.57079633f,   //  90 deg
        2.61799388f,   // 150 deg
        3.66519143f,   // 210 deg
        4.71238898f,   // 270 deg
        5.75958653f,   // 330 deg
    };
    const Rgba ray_col = {29, 111, 216, 48};
    for (float ang : kAngles) {
        cv.DrawLineAA(vx, vy, vx + std::cos(ang) * 2000.0f * sx, vy + std::sin(ang) * 2000.0f * sy, ray_col, 1.0f);
    }

    // 14 concentric receding hexagons (same exponential spacing as launcher/ui/index.html).
    float radius = 40.0f;
    for (int ring = 0; ring < 14; ++ring) {
        const float op = std::max(0.06f, (0.70f - 0.045f * float(ring)) * 0.50f);
        const float thick = (1.0f + 0.25f * float(ring)) * std::min(sx, sy);
        const float t = float(ring) / 13.0f;
        const Rgba col{
            u8(29.0f + (34.0f - 29.0f) * t),
            u8(79.0f + (195.0f - 79.0f) * t),
            u8(216.0f + (255.0f - 216.0f) * t),
            u8(std::clamp(op * 255.0f, 0.0f, 255.0f)),
        };
        Canvas::Pt hex[6];
        for (int k = 0; k < 6; ++k) {
            // Flat-top/vertical-point hex matching Affogato's 860,330 + (cos, sin) aspect.
            hex[k] = {
                vx + std::cos(kAngles[k]) * radius * 1.25f * sx,
                vy + std::sin(kAngles[k]) * radius * 1.00f * sy,
            };
        }
        cv.StrokePolygon(hex, 6, col, std::max(1.0f, thick));
        radius *= 1.32f;
    }

    // 3. Outer window frame border.
    cv.StrokeRect(0, 0, w, h, kWinBorder, 1);
    return c.pixels;
}

// ------------------------------------------------------------------ catalog filtering & live binding

u8 CurrentPlatformMask() {
#ifdef _WIN32
    return kPlatWindows;
#else
    return kPlatLinux;
#endif
}

struct ActiveTab {
    const CatalogTab* tab = nullptr;
    std::vector<const CatalogRow*> rows;
};

bool RowVisibleInGame(const CatalogRow& r) {
    if ((r.platforms & CurrentPlatformMask()) == 0) return false;
    if (r.kind == SettingKind::kPath) return false;
    // In Affogato, hd_textures, hd_texture_scale, and texture_pack live on the
    // PARTS screen ("screen": "mods"). In-game, show them under GRAPHICS when
    // available so players can toggle them live.
    if (std::strcmp(r.key, "hd_textures") == 0 || std::strcmp(r.key, "hd_texture_scale") == 0)
        return ps2host::texture_pack::UpscaleAvailable();
    if (std::strcmp(r.key, "texture_pack") == 0) return ps2host::texture_pack::Count() > 0;
    if (r.screen && r.screen[0] != '\0') return false;
    if (ps2host::OnPhone()) {
        const std::string k = r.key;
        if (k == "fullscreen" || k == "fullscreen_mode" || k == "vsync" || k == "vrr" || k == "gpu_boost")
            return false;
    }
    return true;
}

std::vector<ActiveTab> BuildActiveTabs() {
    std::vector<ActiveTab> out;
    for (int i = 0; i < kCatalogTabCount; ++i) {
        ActiveTab at;
        at.tab = &kCatalogTabs[i];
        for (int r = 0; r < kCatalogTabs[i].row_count; ++r) {
            if (RowVisibleInGame(kCatalogTabs[i].rows[r])) at.rows.push_back(&kCatalogTabs[i].rows[r]);
        }
        if (!at.rows.empty()) out.push_back(std::move(at));
    }
    return out;
}

bool ParseBindKey(const char* key, std::string* context, int* input) {
    const char* prefix = "bind.keyboard.";
    const std::size_t plen = std::strlen(prefix);
    if (std::strncmp(key, prefix, plen) != 0) return false;
    const char* rest = key + plen;
    const char* dot = std::strchr(rest, '.');
    if (!dot) return false;
    *context = std::string(rest, std::size_t(dot - rest));
    const char* inp = dot + 1;
    for (int i = 0; i < ps2host::bindings::kInputs; ++i) {
        if (std::strcmp(ps2host::bindings::InputKey(i), inp) == 0) {
            *input = i;
            return true;
        }
    }
    return false;
}

bool RequiresRestart(const char* key) {
    return std::strcmp(key, "renderer") == 0 || std::strcmp(key, "vu_fast") == 0;
}

std::string NormalizeBool(bool on) { return on ? "on" : "off"; }

bool IsOnValue(const std::string& v) {
    const std::string low = ToLower(v);
    return low == "on" || low == "1" || low == "true" || low == "yes";
}

std::string CurrentValue(const CatalogRow& r) {
    const std::string k = r.key;
    if (k == "fullscreen") return NormalizeBool(ps2host::WindowFullscreen());
    if (k == "vsync") return NormalizeBool(ps2host::WindowVsync());
    if (k == "vrr") return NormalizeBool(ps2host::WindowVrr());
    if (k == "hdr") return NormalizeBool(ps2host::WindowHdr());
    if (k == "hdr_peak_nits") return std::to_string(ps2host::WindowHdrPeakNits());
    if (k == "hdr_paper_white") return std::to_string(ps2host::WindowHdrPaperWhite());
    if (k == "frame_pacing") return NormalizeBool(ps2host::SettingOn("frame_pacing", ps2host::FramePacingDefault()));
    if (k == "gpu_boost") return NormalizeBool(ps2host::WindowGpuBoost());
    if (k == "hd_textures") return NormalizeBool(ps2host::texture_pack::UpscaleEnabled());
    if (k == "hd_texture_scale") return ps2host::texture_pack::UpscaleScale() == 2u ? "2x" : "4x";
    if (k == "texture_pack") return NormalizeBool(ps2host::texture_pack::Enabled());
    if (k == "master_volume") return std::to_string(ps2host::AudioVolume());
    if (k == "fps_counter") return NormalizeBool(ps2host::SettingOn("fps_counter", false));
    if (k == "fps_detail") return NormalizeBool(ps2host::SettingOn("fps_detail", false));
    if (k == "fast_loading") return NormalizeBool(ps2host::SettingOn("fast_loading", false));
    if (k == "vu_fast") return NormalizeBool(ps2host::SettingOn("vu_fast", true));
    if (k == "refresh_lock") return NormalizeBool(ps2host::SettingOn("refresh_lock", true));
    if (k == "invert_look_y") return NormalizeBool(ps2host::SettingOn("invert_look_y", false));
    if (k == "mouse_look") return NormalizeBool(ps2host::SettingOn("mouse_look", true));
    if (k == "invert_mouse_y") return NormalizeBool(ps2host::SettingOn("invert_mouse_y", false));
    if (r.kind == SettingKind::kKey) {
        std::string ctx;
        int inp = 0;
        if (ParseBindKey(r.key, &ctx, &inp)) {
            const auto defaults = (ctx == "play") ? DefaultGameplayKeys() : DefaultMenuKeys();
            const auto table = ps2host::bindings::Load(ps2host::bindings::Device::kKeyboard, ctx, defaults);
            const int vk = table.physical[inp];
            const char* name = vk ? ps2host::bindings::KeyName(vk) : nullptr;
            return name ? std::string(name) : std::string("NONE");
        }
    }
    return ps2host::Setting(r.key, r.def_val);
}

std::string DisplayLabel(const CatalogRow& r, const std::string& val) {
    if (r.kind == SettingKind::kChoice) {
        for (int i = 0; i < r.value_count; ++i) {
            if (val == r.values[i]) return r.labels[i];
        }
        return val;
    }
    if (r.kind == SettingKind::kSlider) {
        return val + (r.unit ? r.unit : "");
    }
    return val.empty() ? "NONE" : val;
}

bool IsModified(const CatalogRow& r) { return CurrentValue(r) != r.def_val; }

void ApplySettingValue(const CatalogRow& r, const std::string& v) {
    const std::string k = r.key;
    if (k == "aspect") {
        ps2host::SetWindowAspect(v);
    } else if (k == "hud_layout") {
        ps2host::SetSetting("hud_layout", v);
        ApplyHudLayout();
    } else if (k == "fullscreen") {
        ps2host::SetWindowFullscreen(IsOnValue(v));
    } else if (k == "fullscreen_mode") {
        ps2host::SetWindowFullscreenMode(v);
    } else if (k == "vsync") {
        ps2host::SetWindowVsync(IsOnValue(v));
    } else if (k == "vrr") {
        ps2host::SetWindowVrr(IsOnValue(v));
    } else if (k == "hdr") {
        ps2host::SetWindowHdr(IsOnValue(v));
    } else if (k == "hdr_peak_nits") {
        ps2host::SetWindowHdrPeakNits(std::atoi(v.c_str()));
    } else if (k == "hdr_paper_white") {
        ps2host::SetWindowHdrPaperWhite(std::atoi(v.c_str()));
    } else if (k == "frame_rate") {
        ps2host::SetSetting("frame_rate", v);
        ps2host::SetWindowKeepRefresh(v == "144" || v == "display" || v == "unlocked");
    } else if (k == "frame_pacing") {
        ps2host::SetSettingOn("frame_pacing", IsOnValue(v));
    } else if (k == "antialiasing") {
        ps2host::SetWindowAntiAliasing(v);
    } else if (k == "msaa") {
        ps2host::SetSetting("msaa", v);
        ps2host::ApplyGraphicsEnhancements();
    } else if (k == "gpu_boost") {
        ps2host::SetWindowGpuBoost(IsOnValue(v));
    } else if (k == "hd_textures") {
        const bool on = IsOnValue(v);
        ps2host::texture_pack::SetUpscaleEnabled(on);
        ps2host::SetSettingOn("hd_textures", on);
    } else if (k == "hd_texture_scale") {
        ps2host::texture_pack::SetUpscaleScale(v == "2x" ? 2u : 4u);
        ps2host::SetSetting("hd_texture_scale", v);
    } else if (k == "texture_pack") {
        const bool on = IsOnValue(v);
        ps2host::texture_pack::SetEnabled(on);
        ps2host::SetSettingOn("texture_pack", on);
    } else if (k == "master_volume") {
        ps2host::SetAudioVolume(std::atoi(v.c_str()));
    } else if (k == "mouse_look") {
        const bool on = IsOnValue(v);
        ps2host::SetSettingOn("mouse_look", on);
        if (!on) ReleaseMouseCapture();
    } else if (k == "fast_loading") {
        const bool on = IsOnValue(v);
        ps2host::SetSettingOn("fast_loading", on);
        ps2host::SetFastDisc(on);
    } else if (k == "fps_counter" || k == "fps_detail" || k == "vu_fast" || k == "refresh_lock" ||
               k == "invert_look_y" || k == "invert_mouse_y") {
        ps2host::SetSettingOn(k, IsOnValue(v));
    } else {
        ps2host::SetSetting(k, v);
    }
    std::fprintf(stderr, "[settings] %s = %s\n", r.key, v.c_str());
}

void SaveBindTableMinimal(const std::string& ctx, const ps2host::bindings::Table& table,
                          const ps2host::bindings::Table& defaults) {
    for (int i = 0; i < ps2host::bindings::kInputs; ++i) {
        const std::string skey = ps2host::bindings::SettingKey(ps2host::bindings::Device::kKeyboard, ctx, i);
        if (table.physical[i] == defaults.physical[i]) {
            ps2host::RemoveSetting(skey);
        } else {
            const char* name = table.physical[i] ? ps2host::bindings::KeyName(table.physical[i]) : nullptr;
            ps2host::SetSetting(skey, name ? name : "NONE");
        }
    }
    if (ctx == "play") ReloadPlayKeys();
    else ReloadMenuKeys();
}

void ResetRowToDefault(const CatalogRow& r) {
    if (r.kind == SettingKind::kKey) {
        std::string ctx;
        int inp = 0;
        if (ParseBindKey(r.key, &ctx, &inp)) {
            ps2host::RemoveSetting(r.key);
            if (ctx == "play") ReloadPlayKeys();
            else ReloadMenuKeys();
            return;
        }
    }
    ApplySettingValue(r, r.def_val);
    ps2host::RemoveSetting(r.key);
}

// ------------------------------------------------------------------ panel state

struct PanelState {
    bool open = false;
    bool releasing = false;
    int tab = 0;
    int sel = 0;          // 0 .. rows.size()-1 for settings rows, rows.size() for RESET TAB button
    int scroll = 0;
    int binding = -1;     // row index awaiting keypress, or -1
    bool binding_armed = false;
    u64 binding_until = 0;
    u64 tick = 0;
    bool sliding = false;
    int sliding_row = -1;
    std::string flash;
    bool flash_bad = false;
    u64 flash_until = 0;
    std::string last_draw_key;
};

PanelState g_st;

void Flash(const std::string& text, bool bad = false, u64 frames = 240) {
    g_st.flash = text;
    g_st.flash_bad = bad;
    g_st.flash_until = g_st.tick + frames;
}

// ------------------------------------------------------------------ layout geometry (1280x720 scaled)

struct RectF {
    float x = 0, y = 0, w = 0, h = 0;
    bool Contains(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; }
};

struct Layout {
    int w = 1280, h = 720;
    float s = 1.0f;

    RectF main_panel;
    RectF prev_panel;
    RectF band;
    RectF foot;

    RectF l1_btn;
    RectF r1_btn;
    std::vector<RectF> tab_rects;

    RectF rows_area;
    float row_h = 44.0f;
    int visible = 9;
    float val_x = 0.0f;
    float val_w = 290.0f;
    float arrow_w = 34.0f;
    float slider_x0 = 0.0f;
    float slider_x1 = 0.0f;

    RectF reset_btn;
    RectF hint_default;
    RectF hint_back;
};

Layout ComputeLayout(int ww, int wh, const std::vector<ActiveTab>& tabs) {
    Layout l;
    const int max_w = std::min(1280, std::max(320, ww - 32));
    const int max_h = std::min(720, std::max(240, wh - 32));
    l.s = std::min(float(max_w) / 1280.0f, float(max_h) / 720.0f);
    l.w = std::max(320, int(std::round(1280.0f * l.s)));
    l.h = std::max(240, int(std::round(720.0f * l.s)));
    const float s = l.s;
    const auto S = [&](float v) { return v * s; };

    l.main_panel = {S(36), S(88), S(884), S(520)};
    l.prev_panel = {S(944), S(88), S(300), S(520)};
    l.band       = {S(36), S(622), S(1208), S(38)};
    l.foot       = {S(36), S(672), S(1208), S(30)};

    // Tab strip inside main panel.
    const float tab_y = S(104), tab_h = S(34), gap = S(6);
    float tx = S(56);
    l.l1_btn = {tx, tab_y + S(5), S(36), S(24)};
    tx += S(36) + gap;
    const int tab_px = std::max(9, int(std::round(S(13.5f))));
    for (const ActiveTab& at : tabs) {
        const float tw = Fonts().Measure(kOrbitron700, tab_px, S(1.2f), at.tab->title);
        const float bw = std::max(S(78), tw + S(32));
        l.tab_rects.push_back({tx, tab_y, bw, tab_h});
        tx += bw + gap;
    }
    l.r1_btn = {tx, tab_y + S(5), S(36), S(24)};

    // Rows viewport inside main panel.
    l.row_h = S(44);
    l.rows_area = {S(56), S(148), S(844), S(396)};
    l.visible = std::max(1, int(l.rows_area.h / l.row_h));

    l.val_w = S(300);
    l.val_x = l.rows_area.x + l.rows_area.w - l.val_w - S(6);
    l.arrow_w = S(32);
    l.slider_x0 = l.val_x + l.arrow_w + S(12);
    l.slider_x1 = l.slider_x0 + S(128);

    l.reset_btn = {l.rows_area.x + l.rows_area.w - S(162), S(556), S(162), S(38)};

    // Footer action button hit boxes (right-aligned: DEFAULT | SELECT | BACK).
    l.hint_back    = {S(1148), l.foot.y, S(96), l.foot.h};
    l.hint_default = {S(912), l.foot.y, S(118), l.foot.h};
    return l;
}

void KeepSelectionVisible(const Layout& l, int row_count) {
    if (row_count <= 0) {
        g_st.scroll = 0;
        return;
    }
    const int row_sel = std::min(g_st.sel, row_count - 1);
    if (row_sel < g_st.scroll) g_st.scroll = row_sel;
    if (row_sel >= g_st.scroll + l.visible) g_st.scroll = row_sel - l.visible + 1;
    g_st.scroll = std::clamp(g_st.scroll, 0, std::max(0, row_count - l.visible));
}

// ------------------------------------------------------------------ PlayStation & shoulder glyphs

void DrawShoulderGlyph(Canvas& cv, const RectF& r, const char* label, float s) {
    // Rounded dark pill with cyan border and Orbitron text (matches GLYPH.shoulder).
    const float rad = std::min(r.h * 0.38f, 6.0f * s);
    Canvas::Pt poly[8] = {
        {r.x + rad, r.y},           {r.x + r.w - rad, r.y},
        {r.x + r.w, r.y + rad},     {r.x + r.w, r.y + r.h - rad},
        {r.x + r.w - rad, r.y + r.h}, {r.x + rad, r.y + r.h},
        {r.x, r.y + r.h - rad},     {r.x, r.y + rad},
    };
    cv.FillPolygon(poly, 8, kGlyphBg);
    cv.StrokePolygon(poly, 8, kLine, 1.1f);
    Fonts().DrawTextCentered(cv, kOrbitron700, std::max(8, int(std::round(10.0f * s))), 0.5f * s, label, r.x, r.y,
                             r.w, r.h, kText);
}

void DrawFooterGlyph(Canvas& cv, float cx, float cy, float radius, char kind, float s) {
    cv.FillCircleAA(cx, cy, radius, kGlyphBg);
    cv.StrokeCircleAA(cx, cy, radius, kLine, std::max(1.0f, 1.1f * s));
    const float thick = std::max(1.5f, 2.0f * s);
    if (kind == 'x') {
        const float d = radius * 0.42f;
        cv.DrawLineAA(cx - d, cy - d, cx + d, cy + d, kGlyphX, thick);
        cv.DrawLineAA(cx + d, cy - d, cx - d, cy + d, kGlyphX, thick);
    } else if (kind == 'o') {
        cv.StrokeCircleAA(cx, cy, radius * 0.47f, kGlyphO, thick);
    } else if (kind == 't') {
        const float r = radius * 0.52f;
        const Canvas::Pt tri[3] = {
            {cx, cy - r * 0.95f},
            {cx + r * 0.92f, cy + r * 0.72f},
            {cx - r * 0.92f, cy + r * 0.72f},
        };
        cv.StrokePolygon(tri, 3, kGlyphTri, thick);
    }
}

void DrawAmberArrow(Canvas& cv, float cx, float cy, float s, bool right, bool bright) {
    const Rgba col = WithAlpha(kAmber, bright ? 255 : 68);
    const float w = 9.0f * s;
    const float h = 6.5f * s;
    Canvas::Pt tri[3];
    if (right) {
        tri[0] = {cx - w * 0.45f, cy - h};
        tri[1] = {cx + w * 0.55f, cy};
        tri[2] = {cx - w * 0.45f, cy + h};
    } else {
        tri[0] = {cx + w * 0.45f, cy - h};
        tri[1] = {cx - w * 0.55f, cy};
        tri[2] = {cx + w * 0.45f, cy + h};
    }
    cv.FillPolygon(tri, 3, col);
}

// ------------------------------------------------------------------ Aspect Ratio Mini Preview

void DrawAspectMini(Canvas& cv, float x, float y, float w, float h, const std::string& val, const std::string& label,
                    float s) {
    cv.FillRect(int(x), int(y), int(w), int(h), {5, 13, 26, 255});
    cv.StrokeRect(int(x), int(y), int(w), int(h), kLine, 1);

    // Parse "W:H" ratio (or full box for "auto").
    float rw = w, rh = h, rx = x, ry = y;
    float a = 0.0f, b = 0.0f;
    if (std::sscanf(val.c_str(), "%f:%f", &a, &b) == 2 && a > 0.0f && b > 0.0f) {
        const float ratio = a / b;
        if (ratio < w / h) {
            rw = h * ratio;
            rx = x + (w - rw) * 0.5f;
        } else {
            rh = w / ratio;
            ry = y + (h - rh) * 0.5f;
        }
    }
    // Inner sky-to-Mars-horizon gradient inside dashed cyan frame.
    cv.FillRectGradV(int(rx) + 1, int(ry) + 1, std::max(1, int(rw) - 2), std::max(1, int(rh) - 2), {14, 42, 70, 255},
                     {29, 18, 16, 255});
    cv.StrokeDashedRect(int(rx), int(ry), std::max(2, int(rw)), std::max(2, int(rh)), kIce,
                        std::max(3, int(std::round(5.0f * s))), std::max(2, int(std::round(3.0f * s))));

    const int lbl_px = std::max(8, int(std::round(9.5f * s)));
    Fonts().DrawTextCenteredV(cv, kOrbitron700, lbl_px, 1.0f * s, ToUpper(label), x + 8.0f * s, y + 1.5f * s,
                              14.0f * s, kAmber, w - 16.0f * s);
    const std::string scr = "SCREEN 16:9";
    const float sw = Fonts().Measure(kOrbitron700, lbl_px, 1.0f * s, scr);
    Fonts().DrawTextCenteredV(cv, kOrbitron700, lbl_px, 1.0f * s, scr, x + w - sw - 8.0f * s, y + h - 15.5f * s,
                              14.0f * s, kAmber);
}

// ------------------------------------------------------------------ Contextual bottom band text

std::string BandMessage(const ActiveTab* tab, const CatalogRow* row, bool* is_bad) {
    *is_bad = false;
    if (!g_st.flash.empty() && g_st.tick <= g_st.flash_until) {
        *is_bad = g_st.flash_bad;
        return g_st.flash;
    }
    if (!row) {
        if (tab) return std::string("RESET TAB restores every ") + ToLower(tab->tab->title) + " setting to default.";
        return "";
    }
    if (g_st.binding >= 0) {
        return std::string("Press the key for ") + row->label + ". Esc cancels.";
    }
    if (row->kind == SettingKind::kChoice) {
        std::string s = std::string(row->label) + ": ";
        for (int i = 0; i < row->value_count; ++i) {
            if (i > 0) s += ", ";
            s += row->labels[i];
        }
        s += ".";
        return s;
    }
    if (row->kind == SettingKind::kSlider) {
        return std::string(row->label) + ": " + std::to_string(row->min_val) + " to " + std::to_string(row->max_val) +
               (row->unit ? row->unit : "") + ".";
    }
    return std::string(row->label) + ": press Enter or click, then the key to use.";
}

// ------------------------------------------------------------------ Full frame rendering

bool RenderFrameInternal(int window_w, int window_h, std::vector<u32>* out_pixels, Layout* out_layout) {
    const std::vector<ActiveTab> tabs = BuildActiveTabs();
    if (tabs.empty()) return false;
    g_st.tab = std::clamp(g_st.tab, 0, int(tabs.size()) - 1);
    const ActiveTab& cur_tab = tabs[std::size_t(g_st.tab)];
    const int row_count = int(cur_tab.rows.size());
    g_st.sel = std::clamp(g_st.sel, 0, row_count);  // row_count == RESET TAB button

    const Layout l = ComputeLayout(window_w, window_h, tabs);
    KeepSelectionVisible(l, row_count);
    if (out_layout) *out_layout = l;

    // Copy cached Phobos deep-space + hex-tunnel backdrop.
    *out_pixels = GetBackdrop(l.w, l.h);
    Canvas cv{l.w, l.h, out_pixels};
    const float s = l.s;
    const auto S = [&](float v) { return v * s; };

    // 1. Header strip (AC2 Garage title bar).
    const int ttl_px = std::max(14, int(std::round(S(31))));
    float asc = 0, desc = 0;
    Fonts().VerticalMetrics(kOrbitron900, ttl_px, &asc, &desc);
    const float head_baseline = S(26) + (S(40) + asc + desc * 0.5f) * 0.5f;
    Fonts().DrawTextOutlined(cv, kOrbitron900, ttl_px, S(4.2f), "SYSTEM", S(36), head_baseline, kIce,
                             {4, 14, 28, 225}, {95, 224, 255, 72});
    const float ttl_w = Fonts().Measure(kOrbitron900, ttl_px, S(4.2f), "SYSTEM");

    const int crumb_px = std::max(10, int(std::round(S(15.5f))));
    const std::string c1 = "PHOBOS / ";
    const std::string c2 = "SETTINGS";
    const float c1_w = Fonts().Measure(kRajdhani600, crumb_px, S(2.8f), c1);
    const float c2_w = Fonts().Measure(kRajdhani700, crumb_px, S(2.8f), c2);
    const float crumb_x = S(1244) - (c1_w + c2_w);
    Fonts().DrawTextCenteredV(cv, kRajdhani600, crumb_px, S(2.8f), c1, crumb_x, S(26), S(40), kMute);
    Fonts().DrawTextCenteredV(cv, kRajdhani700, crumb_px, S(2.8f), c2, crumb_x + c1_w, S(26), S(40), kIce);

    const float bar_x = S(36) + ttl_w + S(16);
    const float bar_w = std::max(S(40), crumb_x - bar_x - S(18));
    cv.DrawRightSlantBox(bar_x, S(35), bar_w, S(22), S(14), {44, 159, 196, 140}, {44, 159, 196, 38}, kLine);

    // 2. Main settings chamfered panel (left).
    cv.DrawChamferPanel(l.main_panel.x, l.main_panel.y, l.main_panel.w, l.main_panel.h, S(16), kPanelBg, kLine, true);

    // Tab strip: [L1] DISPLAY GRAPHICS AUDIO CONTROLS KEYBOARD SYSTEM [R1]
    DrawShoulderGlyph(cv, l.l1_btn, "L1", s);
    const int tab_px = std::max(9, int(std::round(S(13.5f))));
    for (int i = 0; i < int(tabs.size()); ++i) {
        const RectF& tr = l.tab_rects[std::size_t(i)];
        const bool active = (i == g_st.tab);
        cv.DrawSlantBox(tr.x, tr.y, tr.w, tr.h, S(9), active ? kIce : Rgba{9, 32, 44, 110},
                        active ? kIce : kLineDim, 1.1f);
        Fonts().DrawTextCentered(cv, kOrbitron700, tab_px, S(1.2f), tabs[std::size_t(i)].tab->title, tr.x + S(4), tr.y,
                                 tr.w - S(8), tr.h, active ? kDarkText : kMute);
    }
    DrawShoulderGlyph(cv, l.r1_btn, "R1", s);

    // Setting rows.
    const int row_px = std::max(11, int(std::round(S(18.5f))));
    const int val_px = std::max(9, int(std::round(S(13.5f))));
    const int end_r = std::min(row_count, g_st.scroll + l.visible);
    for (int r = g_st.scroll; r < end_r; ++r) {
        const CatalogRow& row = *cur_tab.rows[std::size_t(r)];
        const float ry = l.rows_area.y + float(r - g_st.scroll) * l.row_h;
        const bool selected = (r == g_st.sel);
        const bool waiting = (r == g_st.binding);

        if (selected) {
            cv.FillRectGradH(int(l.rows_area.x), int(ry), int(l.rows_area.w), int(l.row_h) - 1, {63, 180, 255, 92},
                             {63, 180, 255, 10});
            // Crisp cyan left accent bar on selected row.
            cv.FillRect(int(l.rows_area.x), int(ry) + 2, std::max(2, int(std::round(S(3)))), int(l.row_h) - 5, kIce);
        }
        // Subtle divider below row.
        cv.FillRect(int(l.rows_area.x), int(ry + l.row_h) - 1, int(l.rows_area.w), 1, {63, 180, 255, 34});

        const std::string lbl = ToUpper(row.label);
        const float lbl_x = l.rows_area.x + S(14);
        const float lbl_max = l.val_x - lbl_x - S(24);
        const std::string shown_lbl = Fonts().Truncate(kRajdhani600, row_px, S(1.2f), lbl, lbl_max);
        Fonts().DrawTextCenteredV(cv, kRajdhani600, row_px, S(1.2f), shown_lbl, lbl_x, ry, l.row_h,
                                  selected ? kWhite : kRowText);

        // Amber modified indicator dot (matches Affogato .set .mod).
        if (IsModified(row)) {
            const float lw = Fonts().Measure(kRajdhani600, row_px, S(1.2f), shown_lbl);
            const int dot = std::max(4, int(std::round(S(6))));
            cv.FillRect(int(lbl_x + lw + S(10)), int(ry + (l.row_h - float(dot)) * 0.5f), dot, dot, kAmber);
        }

        // Right value widget.
        const std::string cur_v = CurrentValue(row);
        const float cy = ry + l.row_h * 0.5f;
        if (row.kind == SettingKind::kKey) {
            const std::string txt = waiting ? "PRESS A KEY" : ToUpper(DisplayLabel(row, cur_v));
            const Rgba vcol = waiting ? kAmber : (txt == "NONE" ? kMute : kWhite);
            Fonts().DrawTextCentered(cv, kOrbitron700, val_px, S(1.1f), txt, l.val_x + l.arrow_w, ry,
                                     l.val_w - 2.0f * l.arrow_w, l.row_h, vcol);
        } else if (row.kind == SettingKind::kSlider) {
            DrawAmberArrow(cv, l.val_x + l.arrow_w * 0.5f, cy, s, false, selected);
            DrawAmberArrow(cv, l.val_x + l.val_w - l.arrow_w * 0.5f, cy, s, true, selected);

            const float tw = l.slider_x1 - l.slider_x0;
            const float th = std::max(6.0f, S(11));
            const float ty = cy - th * 0.5f;
            cv.FillRect(int(l.slider_x0), int(ty), int(tw), int(th), kWell);
            cv.StrokeRect(int(l.slider_x0), int(ty), int(tw), int(th), selected ? kIce : kLine, 1);

            const int iv = std::atoi(cur_v.c_str());
            const float frac = std::clamp(float(iv - row.min_val) / float(std::max(1, row.max_val - row.min_val)),
                                          0.0f, 1.0f);
            const int fill_w = int(std::round((tw - 4.0f) * frac));
            if (fill_w > 0) {
                cv.FillRect(int(l.slider_x0) + 2, int(ty) + 2, fill_w, std::max(1, int(th) - 4),
                            selected ? kIce : kCyan);
            }
            const std::string vtxt = DisplayLabel(row, cur_v);
            const float tx0 = l.slider_x1 + S(8);
            const float tx_w = (l.val_x + l.val_w - l.arrow_w) - tx0;
            Fonts().DrawTextCentered(cv, kOrbitron700, val_px, S(0.8f), vtxt, tx0, ry, tx_w, l.row_h, kWhite);
        } else {
            DrawAmberArrow(cv, l.val_x + l.arrow_w * 0.5f, cy, s, false, selected);
            DrawAmberArrow(cv, l.val_x + l.val_w - l.arrow_w * 0.5f, cy, s, true, selected);
            const std::string vtxt = ToUpper(DisplayLabel(row, cur_v));
            Fonts().DrawTextCentered(cv, kOrbitron700, val_px, S(1.0f), vtxt, l.val_x + l.arrow_w + S(4), ry,
                                     l.val_w - 2.0f * l.arrow_w - S(8), l.row_h, selected ? kWhite : kText);
        }
    }

    // Scrollbar when rows overflow (e.g. KEYBOARD tab).
    if (row_count > l.visible) {
        const float sb_x = l.rows_area.x + l.rows_area.w + S(5);
        const float sb_y = l.rows_area.y + S(2);
        const float sb_h = l.rows_area.h - S(4);
        const int sb_w = std::max(3, int(std::round(S(4))));
        cv.FillRect(int(sb_x), int(sb_y), sb_w, int(sb_h), {63, 180, 255, 36});
        const float thumb_h = std::max(S(26), sb_h * float(l.visible) / float(row_count));
        const float thumb_y =
            sb_y + (sb_h - thumb_h) * float(g_st.scroll) / float(std::max(1, row_count - l.visible));
        cv.FillRect(int(sb_x), int(thumb_y), sb_w, int(thumb_h), kLine);
    }

    // RESET TAB button inside bottom-right of main panel.
    const bool reset_sel = (g_st.sel == row_count);
    cv.DrawSlantBox(l.reset_btn.x, l.reset_btn.y, l.reset_btn.w, l.reset_btn.h, S(10),
                    reset_sel ? Rgba{63, 180, 255, 145} : Rgba{44, 159, 196, 78}, reset_sel ? kAmber : kLine,
                    reset_sel ? 2.0f : 1.1f);
    Fonts().DrawTextCentered(cv, kOrbitron700, std::max(9, int(std::round(S(13.5f)))), S(1.6f), "RESET TAB",
                             l.reset_btn.x, l.reset_btn.y, l.reset_btn.w, l.reset_btn.h,
                             reset_sel ? kWhite : kText);

    // 3. Right Spec / Preview chamfered panel.
    cv.DrawChamferPanel(l.prev_panel.x, l.prev_panel.y, l.prev_panel.w, l.prev_panel.h, S(16), kPanelBg, kLine, true);
    const CatalogRow* sel_row = (g_st.sel < row_count) ? cur_tab.rows[std::size_t(g_st.sel)] : nullptr;

    const float px0 = l.prev_panel.x + S(18);
    const float pw_inner = l.prev_panel.w - S(36);
    const int ptab_px = std::max(9, int(std::round(S(14))));
    const std::string ptab_text = ToUpper(sel_row ? sel_row->label : cur_tab.tab->title);
    const std::string ptab_shown = Fonts().Truncate(kRajdhani700, ptab_px, S(2.0f), ptab_text, pw_inner - S(36));
    const float ptab_w =
        std::min(pw_inner, Fonts().Measure(kRajdhani700, ptab_px, S(2.0f), ptab_shown) + S(40));
    cv.DrawRightSlantBox(px0, l.prev_panel.y + S(16), ptab_w, S(26), S(13), {44, 159, 196, 95}, {44, 159, 196, 70},
                         kLine);
    Fonts().DrawTextCenteredV(cv, kRajdhani700, ptab_px, S(2.0f), ptab_shown, px0 + S(12), l.prev_panel.y + S(16),
                              S(26), kWhite);

    float py = l.prev_panel.y + S(54);
    const int note_px = std::max(10, int(std::round(S(15.5f))));
    const float note_lh = S(21);

    if (sel_row) {
        const std::string cur_v = CurrentValue(*sel_row);
        const std::string cur_lbl = DisplayLabel(*sel_row, cur_v);
        const std::string def_lbl = DisplayLabel(*sel_row, sel_row->def_val);

        if (std::strcmp(sel_row->key, "aspect") == 0) {
            DrawAspectMini(cv, px0, py, pw_inner, S(148), cur_v, cur_lbl, s);
            py += S(162);
        }

        const float spec_y = l.prev_panel.y + l.prev_panel.h - S(132);
        const float max_note_h = std::max(S(42), spec_y - py - S(12));
        Fonts().DrawTextWrapped(cv, kRajdhani600, note_px, note_lh, sel_row->help, px0, py, pw_inner, max_note_h,
                                kNoteText);

        // Spec rows: NOW and DEFAULT.
        const int pv_lbl_px = std::max(9, int(std::round(S(12.5f))));
        const int pv_val_px = std::max(9, int(std::round(S(12.5f))));
        auto draw_pv = [&](float y, const char* k_lbl, const std::string& v_lbl, Rgba vc) {
            cv.FillRect(int(px0), int(y), int(pw_inner), 1, {63, 180, 255, 42});
            Fonts().DrawTextCenteredV(cv, kRajdhani600, pv_lbl_px, S(2.2f), k_lbl, px0, y + S(2), S(28), kMute);
            const std::string up = ToUpper(v_lbl);
            const std::string tr = Fonts().Truncate(kOrbitron700, pv_val_px, S(0.8f), up, pw_inner * 0.65f);
            const float vw = Fonts().Measure(kOrbitron700, pv_val_px, S(0.8f), tr);
            Fonts().DrawTextCenteredV(cv, kOrbitron700, pv_val_px, S(0.8f), tr, px0 + pw_inner - vw, y + S(2), S(28),
                                      vc);
        };
        const std::string now_str = (g_st.binding >= 0 && g_st.binding == g_st.sel) ? "PRESS A KEY" : cur_lbl;
        draw_pv(spec_y, "NOW", now_str, (g_st.binding >= 0 && g_st.binding == g_st.sel) ? kAmber : kWhite);
        draw_pv(spec_y + S(32), "DEFAULT", def_lbl, kText);
        cv.FillRect(int(px0), int(spec_y + S(64)), int(pw_inner), 1, {63, 180, 255, 42});

        if (sel_row->kind == SettingKind::kKey) {
            Fonts().DrawTextWrapped(cv, kRajdhani600, std::max(9, int(std::round(S(14)))), S(18),
                                    "Press Enter or click the row, then the new key. Esc cancels.", px0,
                                    spec_y + S(74), pw_inner, S(46), kMute);
        } else if (RequiresRestart(sel_row->key)) {
            Fonts().DrawTextWrapped(cv, kRajdhani600, std::max(9, int(std::round(S(14)))), S(18),
                                    "Saved immediately. Applies the next time the game starts.", px0, spec_y + S(74),
                                    pw_inner, S(46), kAmber);
        }
    } else {
        const std::string msg = std::string("RESET TAB puts every ") + ToLower(cur_tab.tab->title) +
                                " setting back to its default value.";
        Fonts().DrawTextWrapped(cv, kRajdhani600, note_px, note_lh, msg, px0, py + S(4), pw_inner, S(200), kNoteText);
    }

    // 4. Bottom description band.
    bool band_bad = false;
    const std::string band_txt = BandMessage(&cur_tab, sel_row, &band_bad);
    cv.FillRect(int(l.band.x), int(l.band.y), int(l.band.w), int(l.band.h), kPanel2Bg);
    cv.StrokeRect(int(l.band.x), int(l.band.y), int(l.band.w), int(l.band.h), band_bad ? kMars : kLine, 1);
    const int band_px = std::max(11, int(std::round(S(18))));
    Fonts().DrawTextCenteredV(cv, kRajdhani600, band_px, S(0.5f), band_txt, l.band.x + S(18), l.band.y, l.band.h,
                              band_bad ? Rgba{255, 211, 192, 255} : Rgba{231, 244, 250, 255}, l.band.w - S(36));

    // 5. Footer strip: save path on left, PlayStation-style control hints on right.
    std::string sp = ps2host::SettingsPath();
    if (sp.empty()) sp = "pc_settings.ini";
    if (sp.size() > 58) sp = "..." + sp.substr(sp.size() - 55);
    const std::string foot_left = "Saved to " + sp;
    const int foot_px = std::max(10, int(std::round(S(15))));
    Fonts().DrawTextCenteredV(cv, kRajdhani600, foot_px, S(0.6f), foot_left, l.foot.x, l.foot.y, l.foot.h, kMute,
                              S(660));

    const int hint_px = std::max(9, int(std::round(S(13))));
    const float gr = S(11);
    const float gcy = l.foot.y + l.foot.h * 0.5f;
    auto draw_hint = [&](float rx, char glyph, const char* label) {
        DrawFooterGlyph(cv, rx + gr, gcy, gr, glyph, s);
        Fonts().DrawTextCenteredV(cv, kOrbitron700, hint_px, S(1.4f), label, rx + gr * 2.0f + S(8), l.foot.y,
                                  l.foot.h, kIce);
    };
    draw_hint(S(912), 't', "DEFAULT");
    draw_hint(S(1038), 'x', "SELECT");
    draw_hint(S(1152), 'o', "BACK");

    return true;
}

// ------------------------------------------------------------------ panel update & input

void DrawIfNeeded(bool force = false) {
    u32 ww = 1280, wh = 720;
    ps2host::WindowPixelSize(&ww, &wh);
    const std::vector<ActiveTab> tabs = BuildActiveTabs();
    if (tabs.empty()) return;
    g_st.tab = std::clamp(g_st.tab, 0, int(tabs.size()) - 1);
    const ActiveTab& cur = tabs[std::size_t(g_st.tab)];

    const bool flash_active = !g_st.flash.empty() && g_st.tick <= g_st.flash_until;
    std::string key = std::to_string(g_st.tab) + "/" + std::to_string(g_st.sel) + "/" + std::to_string(g_st.scroll) +
                      "/" + std::to_string(g_st.binding) + "/" + std::to_string(ww) + "x" + std::to_string(wh) +
                      "/" + (flash_active ? g_st.flash : "");
    for (const CatalogRow* r : cur.rows) key += "|" + CurrentValue(*r);
    if (!force && key == g_st.last_draw_key) return;
    g_st.last_draw_key = key;

    std::vector<u32> pixels;
    Layout l;
    if (!RenderFrameInternal(int(ww), int(wh), &pixels, &l)) return;

    // Optional test dump (same env var convention as ps2host's pc_menu.cpp).
    static const char* dump = std::getenv("PS2HOST_PANEL_DUMP");
    if (dump) {
        static int n = 0;
        char path[512];
        std::snprintf(path, sizeof path, "%s/panel_%03d.bmp", dump, n++);
        if (std::FILE* f = std::fopen(path, "wb")) {
            const u32 w = u32(l.w), h = u32(l.h), bytes = w * h * 4;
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
    ps2host::SetWindowPanel(std::move(pixels), u32(l.w), u32(l.h));
}

void ClosePanel() {
    g_st.open = false;
    g_st.binding = -1;
    g_st.sliding = false;
    g_st.sliding_row = -1;
    g_st.last_draw_key.clear();
    ps2host::SetWindowPanel({}, 0, 0);
}

void OpenPanel() {
    if (g_st.open) return;
    g_st.open = true;
    g_st.binding = -1;
    g_st.sliding = false;
    g_st.sliding_row = -1;
    g_st.flash.clear();
    g_st.last_draw_key.clear();
    std::fprintf(stderr, "[settings] open\n");
    DrawIfNeeded(true);
}

void SwitchTab(int step) {
    const std::vector<ActiveTab> tabs = BuildActiveTabs();
    if (tabs.empty()) return;
    const int n = int(tabs.size());
    g_st.tab = ((g_st.tab + step) % n + n) % n;
    g_st.sel = 0;
    g_st.scroll = 0;
    g_st.binding = -1;
    g_st.sliding = false;
    g_st.sliding_row = -1;
}

void StepCurrentRow(int step) {
    const std::vector<ActiveTab> tabs = BuildActiveTabs();
    if (tabs.empty()) return;
    const ActiveTab& cur = tabs[std::size_t(std::clamp(g_st.tab, 0, int(tabs.size()) - 1))];
    const int row_count = int(cur.rows.size());
    if (g_st.sel >= row_count) return;
    const CatalogRow& row = *cur.rows[std::size_t(g_st.sel)];
    if (row.kind == SettingKind::kKey) {
        g_st.binding = g_st.sel;
        g_st.binding_armed = false;
        g_st.binding_until = g_st.tick + 6 * 60;
        return;
    }
    if (row.kind == SettingKind::kSlider) {
        const int cur_i = std::atoi(CurrentValue(row).c_str());
        const int snapped =
            row.min_val + int(std::lround(float(cur_i + step * row.step_val - row.min_val) / float(row.step_val))) *
                              row.step_val;
        const int next = std::clamp(snapped, row.min_val, row.max_val);
        if (next != cur_i) ApplySettingValue(row, std::to_string(next));
        return;
    }
    if (row.kind == SettingKind::kChoice && row.value_count > 0) {
        const std::string now = CurrentValue(row);
        int at = 0;
        for (int i = 0; i < row.value_count; ++i) {
            if (now == row.values[i]) {
                at = i;
                break;
            }
        }
        const int next = ((at + step) % row.value_count + row.value_count) % row.value_count;
        ApplySettingValue(row, row.values[next]);
    }
}

void ResetCurrentTab() {
    const std::vector<ActiveTab> tabs = BuildActiveTabs();
    if (tabs.empty()) return;
    const ActiveTab& cur = tabs[std::size_t(std::clamp(g_st.tab, 0, int(tabs.size()) - 1))];
    for (const CatalogRow* r : cur.rows) ResetRowToDefault(*r);
    Flash(std::string(cur.tab->title) + " settings are back to their defaults.");
    std::fprintf(stderr, "[settings] reset tab %s\n", cur.tab->title);
}

void ResetSelectedRow() {
    const std::vector<ActiveTab> tabs = BuildActiveTabs();
    if (tabs.empty()) return;
    const ActiveTab& cur = tabs[std::size_t(std::clamp(g_st.tab, 0, int(tabs.size()) - 1))];
    if (g_st.sel < int(cur.rows.size())) {
        const CatalogRow& row = *cur.rows[std::size_t(g_st.sel)];
        ResetRowToDefault(row);
        Flash(std::string(row.label) + " reset to default.");
    } else {
        ResetCurrentTab();
    }
}

void ActivateSelection() {
    const std::vector<ActiveTab> tabs = BuildActiveTabs();
    if (tabs.empty()) return;
    const ActiveTab& cur = tabs[std::size_t(std::clamp(g_st.tab, 0, int(tabs.size()) - 1))];
    if (g_st.sel >= int(cur.rows.size())) {
        ResetCurrentTab();
    } else {
        StepCurrentRow(+1);
    }
}

void AwaitKeyBinding(bool cancel) {
    const std::vector<ActiveTab> tabs = BuildActiveTabs();
    if (tabs.empty()) {
        g_st.binding = -1;
        return;
    }
    const ActiveTab& cur = tabs[std::size_t(std::clamp(g_st.tab, 0, int(tabs.size()) - 1))];
    if (g_st.binding < 0 || g_st.binding >= int(cur.rows.size())) {
        g_st.binding = -1;
        return;
    }
    const CatalogRow& row = *cur.rows[std::size_t(g_st.binding)];
    if (cancel || g_st.tick > g_st.binding_until) {
        g_st.binding = -1;
        return;
    }
    if (!(ps2host::WindowFocused() || ps2host::KeysScripted())) return;
    if (!g_st.binding_armed) {
        g_st.binding_armed = !ps2host::bindings::AnyKeyDown();
        return;
    }
    if (ps2host::HostKeyDown(VK_ESCAPE)) {
        g_st.binding = -1;
        return;
    }
    for (int vk : ps2host::bindings::BindableKeys()) {
        if (!ps2host::HostKeyDown(vk)) continue;
        std::string ctx;
        int inp = 0;
        if (ParseBindKey(row.key, &ctx, &inp)) {
            const auto defaults = (ctx == "play") ? DefaultGameplayKeys() : DefaultMenuKeys();
            auto table = ps2host::bindings::Load(ps2host::bindings::Device::kKeyboard, ctx, defaults);
            ps2host::bindings::Bind(table, inp, vk);
            SaveBindTableMinimal(ctx, table, defaults);
            const char* kname = ps2host::bindings::KeyName(vk);
            Flash(std::string(row.label) + " bound to " + (kname ? kname : "KEY") + ".");
            std::fprintf(stderr, "[settings] %s = %s\n", row.key, kname ? kname : "?");
        }
        g_st.binding = -1;
        return;
    }
}

void HandleMouse() {
    ps2host::PanelMouseState m;
    if (!ps2host::TakePanelMouse(&m) || !m.over) return;
    u32 ww = 0, wh = 0;
    if (!ps2host::WindowPixelSize(&ww, &wh)) return;

    const std::vector<ActiveTab> tabs = BuildActiveTabs();
    if (tabs.empty()) return;
    g_st.tab = std::clamp(g_st.tab, 0, int(tabs.size()) - 1);
    const ActiveTab& cur = tabs[std::size_t(g_st.tab)];
    const int row_count = int(cur.rows.size());
    const Layout l = ComputeLayout(int(ww), int(wh), tabs);

    const float x = m.px - float((int(ww) - l.w) / 2);
    const float y = m.py - float((int(wh) - l.h) / 2);

    if (m.pressed & 4u) {
        if (g_st.binding >= 0) AwaitKeyBinding(true);
        else ClosePanel();
        return;
    }
    if (g_st.binding >= 0) return;

    auto apply_slider_at_x = [&](int row_idx) {
        if (row_idx < 0 || row_idx >= row_count) return;
        const CatalogRow& r = *cur.rows[std::size_t(row_idx)];
        if (r.kind != SettingKind::kSlider) return;
        const float frac = std::clamp((x - l.slider_x0) / std::max(1.0f, l.slider_x1 - l.slider_x0), 0.0f, 1.0f);
        const float raw = float(r.min_val) + frac * float(r.max_val - r.min_val);
        const int snapped =
            r.min_val + int(std::lround((raw - float(r.min_val)) / float(r.step_val))) * r.step_val;
        const int next = std::clamp(snapped, r.min_val, r.max_val);
        if (std::to_string(next) != CurrentValue(r)) ApplySettingValue(r, std::to_string(next));
    };

    if (g_st.sliding) {
        g_st.sliding = (m.held & 1u) != 0;
        if (g_st.sliding) {
            apply_slider_at_x(g_st.sliding_row);
            return;
        }
        g_st.sliding_row = -1;
    }

    if (m.wheel != 0.0f && row_count > l.visible) {
        g_st.scroll = std::clamp(g_st.scroll - int(std::lround(m.wheel)), 0, std::max(0, row_count - l.visible));
        if (g_st.sel < row_count) {
            g_st.sel = std::clamp(g_st.sel, g_st.scroll, std::min(row_count - 1, g_st.scroll + l.visible - 1));
        }
    }

    if (x < 0 || y < 0 || x >= float(l.w) || y >= float(l.h)) return;

    // Tab strip clicks.
    if (m.pressed & 1u) {
        if (l.l1_btn.Contains(x, y)) {
            SwitchTab(-1);
            return;
        }
        if (l.r1_btn.Contains(x, y)) {
            SwitchTab(+1);
            return;
        }
        for (int i = 0; i < int(l.tab_rects.size()); ++i) {
            if (l.tab_rects[std::size_t(i)].Contains(x, y)) {
                if (i != g_st.tab) {
                    g_st.tab = i;
                    g_st.sel = 0;
                    g_st.scroll = 0;
                }
                return;
            }
        }
        if (l.hint_back.Contains(x, y)) {
            ClosePanel();
            return;
        }
        if (l.hint_default.Contains(x, y)) {
            ResetSelectedRow();
            return;
        }
    }

    // RESET TAB button hover/click.
    if (l.reset_btn.Contains(x, y)) {
        if (m.moved) g_st.sel = row_count;
        if (m.pressed & 1u) {
            g_st.sel = row_count;
            ResetCurrentTab();
        }
        return;
    }

    // Settings rows hover/click.
    if (l.rows_area.Contains(x, y)) {
        const int r = g_st.scroll + int((y - l.rows_area.y) / l.row_h);
        if (r >= 0 && r < row_count && r < g_st.scroll + l.visible) {
            if (m.moved) g_st.sel = r;
            if (m.pressed & 1u) {
                g_st.sel = r;
                const CatalogRow& row = *cur.rows[std::size_t(r)];
                if (row.kind == SettingKind::kKey) {
                    StepCurrentRow(+1);
                } else if (row.kind == SettingKind::kSlider && x >= l.slider_x0 - 6.0f * l.s &&
                           x <= l.slider_x1 + 6.0f * l.s) {
                    g_st.sliding = true;
                    g_st.sliding_row = r;
                    apply_slider_at_x(r);
                } else if (x >= l.val_x && x < l.val_x + l.arrow_w + 6.0f * l.s) {
                    StepCurrentRow(-1);
                } else {
                    StepCurrentRow(+1);
                }
            }
        }
    }
}

enum Input : int {
    kToggle,
    kUp,
    kDown,
    kLeft,
    kRight,
    kAccept,
    kBack,
    kDefault,
    kTabBefore,
    kTabAfter,
    kInputs
};

std::array<bool, kInputs> ReadHeldInputs() {
    std::array<bool, kInputs> held{};
    const bool focused = ps2host::WindowFocused() || ps2host::KeysScripted();
    auto key = [&](int vk) { return focused && ps2host::HostKeyDown(vk); };
    held[kToggle]    = key(VK_F9);
    held[kUp]        = key(VK_UP);
    held[kDown]      = key(VK_DOWN);
    held[kLeft]      = key(VK_LEFT);
    held[kRight]     = key(VK_RIGHT);
    held[kAccept]    = key(VK_RETURN);
    held[kBack]      = key(VK_ESCAPE);
    held[kDefault]   = key(VK_DELETE) || key(VK_BACK);
    held[kTabBefore] = key(VK_PRIOR) || key('Q');
    held[kTabAfter]  = key(VK_NEXT) || key('E');

    ps2host::HostPadState pad;
    if (focused && ps2host::HostPad(&pad)) {
        // DualShock 2 bits: 1 L3, 2 R3, 4 up, 5 right, 6 down, 7 left, 10 L1, 11 R1, 12 tri, 13 circle, 14 cross.
        auto btn = [&](int bit) { return ((pad.buttons >> bit) & 1u) != 0; };
        held[kToggle]    = held[kToggle] || (btn(1) && btn(2));
        held[kUp]        = held[kUp] || btn(4) || pad.sticks[3] < 0x40;
        held[kDown]      = held[kDown] || btn(6) || pad.sticks[3] > 0xC0;
        held[kLeft]      = held[kLeft] || btn(7) || pad.sticks[2] < 0x40;
        held[kRight]     = held[kRight] || btn(5) || pad.sticks[2] > 0xC0;
        held[kAccept]    = held[kAccept] || btn(14);
        held[kBack]      = held[kBack] || btn(13);
        held[kDefault]   = held[kDefault] || btn(12);
        held[kTabBefore] = held[kTabBefore] || btn(10);
        held[kTabAfter]  = held[kTabAfter] || btn(11);
    }
    return held;
}

bool SettingsPanelOpen() { return g_st.open || g_st.releasing; }

void UpdateSettingsPanel() {
    ++g_st.tick;
    static std::array<bool, kInputs> before{};
    static std::array<std::chrono::steady_clock::time_point, kInputs> next_repeat{};
    const auto now_tp = std::chrono::steady_clock::now();
    const std::array<bool, kInputs> now = ReadHeldInputs();
    const bool was_open = g_st.open;

    auto edge = [&](Input i) { return now[i] && !before[i]; };
    auto repeated = [&](Input i) {
        if (!now[i]) return false;
        if (!before[i]) {
            next_repeat[i] = now_tp + std::chrono::milliseconds(340);
            return true;
        }
        if (now_tp >= next_repeat[i]) {
            next_repeat[i] = now_tp + std::chrono::milliseconds(95);
            return true;
        }
        return false;
    };

    if (g_st.open && g_st.binding >= 0 && !edge(kToggle)) {
        HandleMouse();
        if (g_st.binding >= 0) AwaitKeyBinding(false);
        before = now;
        if (g_st.open) DrawIfNeeded();
        return;
    }
    g_st.binding = -1;

    if (edge(kToggle)) {
        if (g_st.open) ClosePanel();
        else OpenPanel();
    } else if (g_st.open && edge(kBack)) {
        ClosePanel();
    } else if (g_st.open) {
        const std::vector<ActiveTab> tabs = BuildActiveTabs();
        const int row_count = tabs.empty() ? 0 : int(tabs[std::size_t(std::clamp(g_st.tab, 0, int(tabs.size()) - 1))].rows.size());
        const int nav_count = row_count + 1;  // rows + RESET TAB
        if (nav_count > 0 && repeated(kUp)) g_st.sel = (g_st.sel + nav_count - 1) % nav_count;
        if (nav_count > 0 && repeated(kDown)) g_st.sel = (g_st.sel + 1) % nav_count;
        if (repeated(kLeft)) StepCurrentRow(-1);
        if (repeated(kRight)) StepCurrentRow(+1);
        if (edge(kAccept)) ActivateSelection();
        if (edge(kDefault)) ResetSelectedRow();
        if (edge(kTabBefore)) SwitchTab(-1);
        if (edge(kTabAfter)) SwitchTab(+1);
        if (g_st.open) HandleMouse();
    }

    before = now;
    if (!g_st.open && was_open) g_st.releasing = true;
    if (g_st.releasing) {
        bool any = false;
        for (bool h : now) any = any || h;
        g_st.releasing = any;
    }
    if (g_st.open) DrawIfNeeded();
}

}  // namespace

void RegisterSettingsPanel() {
    ps2host::CustomPcMenu menu;
    menu.update = UpdateSettingsPanel;
    menu.open = SettingsPanelOpen;
    menu.show = OpenPanel;
    ps2host::SetCustomPcMenu(menu);
}

bool RenderSettingsPanel(int width, int height, std::vector<u32>* out_pixels) {
    if (!out_pixels || width < 320 || height < 240) return false;
    return RenderFrameInternal(width + 32, height + 32, out_pixels, nullptr);
}

int SettingsPanelTabCount() { return int(BuildActiveTabs().size()); }

std::string SettingsPanelTabTitle(int tab) {
    const auto tabs = BuildActiveTabs();
    if (tab < 0 || tab >= int(tabs.size())) return "";
    return tabs[std::size_t(tab)].tab->title;
}

void SettingsPanelSelectForTest(int tab, int row, bool binding, const std::string& flash, bool flash_bad) {
    const auto tabs = BuildActiveTabs();
    g_st.tab = tabs.empty() ? 0 : std::clamp(tab, 0, int(tabs.size()) - 1);
    const int rc = tabs.empty() ? 0 : int(tabs[std::size_t(g_st.tab)].rows.size());
    g_st.sel = std::clamp(row, 0, rc);
    g_st.scroll = 0;
    g_st.binding = (binding && g_st.sel < rc) ? g_st.sel : -1;
    g_st.flash = flash;
    g_st.flash_bad = flash_bad;
    g_st.flash_until = flash.empty() ? 0 : g_st.tick + 1000;
}

}  // namespace ac2
