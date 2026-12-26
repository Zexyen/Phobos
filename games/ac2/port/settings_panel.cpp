/*
 * Armored Core 2 (Phobos): Shared Affogato UI implementation and in-game
 * settings panel (F9 / L3+R3), powered by launcher/settings.json.
 *
 * Cross-platform software renderer (stb_truetype with embedded OFL Orbitron
 * and Rajdhani fonts + anti-aliased vector primitives) drawn into a BGRA
 * buffer. Used directly by the native Affogato boot launcher (launcher.cpp)
 * and handed to ps2host::SetWindowPanel() for the in-game F9 overlay.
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

#include "affogato_ui.h"
#include "controls.h"
#include "hd_fonts.h"
#include "high_fps.h"
#include "launcher_sfx.h"
#include "prompts.h"
#include "sound/spatial.h"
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
namespace ui {
namespace {

// ------------------------------------------------------------------ generated catalog & fonts

#include "settings_catalog.inc"
#include "settings_fonts.inc"

// ------------------------------------------------------------------ TrueType font cache

constexpr int kMinFontPx = 8;
constexpr int kMaxFontPx = 320;

struct Glyph {
    int w = 0, h = 0;
    int xoff = 0, yoff = 0;
    float advance = 0.0f;
    std::vector<u8> bitmap;
};

struct OutlinedGlyph {
    int bw = 0, bh = 0, pad = 0;
    std::vector<u8> dil_stroke;
    std::vector<u8> dil_glow;
};

struct FontBank {
    stbtt_fontinfo info[kFontCount]{};
    bool loaded[kFontCount]{};
    std::unordered_map<u64, Glyph> cache;
    std::unordered_map<u64, OutlinedGlyph> outlined_cache;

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
        const int sz = std::clamp(px_size, kMinFontPx, kMaxFontPx);
        const u64 key = (u64(id) << 40) | (u64(sz) << 24) | u64(cp & 0xFFFFFF);
        auto it = cache.find(key);
        if (it != cache.end()) return it->second;
        if (cache.size() >= 4096) cache.clear();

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

    const OutlinedGlyph& GetOutlinedGlyph(FontId id, int px_size, int cp, int pad, float stroke_r2, float glow_r2) {
        const int sz = std::clamp(px_size, kMinFontPx, kMaxFontPx);
        const u64 key = (u64(id) << 48) | (u64(pad & 0xFF) << 40) | (u64(sz) << 24) | u64(cp & 0xFFFFFF);
        auto it = outlined_cache.find(key);
        if (it != outlined_cache.end()) return it->second;
        if (outlined_cache.size() >= 1024) outlined_cache.clear();

        const Glyph& g = GetGlyph(id, sz, cp);
        OutlinedGlyph og{};
        if (g.w > 0 && g.h > 0) {
            og.pad = pad;
            og.bw = g.w + pad * 2;
            og.bh = g.h + pad * 2;
            og.dil_glow.assign(std::size_t(og.bw) * std::size_t(og.bh), 0);
            og.dil_stroke.assign(std::size_t(og.bw) * std::size_t(og.bh), 0);
            const int r = std::max(1, int(std::ceil(std::sqrt(glow_r2))));
            for (int y = 0; y < og.bh; ++y) {
                const int gy = y - pad;
                const int dy0 = std::max(-r, -gy);
                const int dy1 = std::min(r, g.h - 1 - gy);
                for (int x2 = 0; x2 < og.bw; ++x2) {
                    const int gx = x2 - pad;
                    const int dx0 = std::max(-r, -gx);
                    const int dx1 = std::min(r, g.w - 1 - gx);
                    u8 m_stroke = 0, m_glow = 0;
                    for (int dy = dy0; dy <= dy1; ++dy) {
                        const int dy2 = dy * dy;
                        const u8* srow = g.bitmap.data() + std::size_t(gy + dy) * std::size_t(g.w);
                        for (int dx = dx0; dx <= dx1; ++dx) {
                            const float d2 = float(dx * dx + dy2);
                            if (d2 > glow_r2) continue;
                            const u8 s = srow[gx + dx];
                            if (s > m_glow) m_glow = s;
                            if (d2 <= stroke_r2 && s > m_stroke) m_stroke = s;
                        }
                    }
                    const std::size_t idx = std::size_t(y) * std::size_t(og.bw) + std::size_t(x2);
                    og.dil_stroke[idx] = m_stroke;
                    og.dil_glow[idx] = m_glow;
                }
            }
        }
        return outlined_cache.emplace(key, std::move(og)).first->second;
    }

    void VerticalMetrics(FontId id, int px_size, float* ascent, float* descent) {
        EnsureLoaded();
        const int sz = std::clamp(px_size, kMinFontPx, kMaxFontPx);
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
        EnsureLoaded();
        float w = 0.0f;
        std::size_t pos = 0;
        int prev = 0;
        const float scale =
            loaded[id] ? stbtt_ScaleForPixelHeight(&info[id], float(std::clamp(px_size, kMinFontPx, kMaxFontPx))) : 0.0f;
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
        const float scale =
            loaded[id] ? stbtt_ScaleForPixelHeight(&info[id], float(std::clamp(px_size, kMinFontPx, kMaxFontPx))) : 0.0f;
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

    void DrawTextOutlined(Canvas& cv, FontId id, int px_size, float letter_spacing, const std::string& text, float x,
                          float baseline_y, Rgba stroke, Rgba interior, Rgba glow, float ui_scale = 1.0f) {
        EnsureLoaded();
        const float scale =
            loaded[id] ? stbtt_ScaleForPixelHeight(&info[id], float(std::clamp(px_size, kMinFontPx, kMaxFontPx))) : 0.0f;
        const float sc = std::max(1.0f, ui_scale);
        const float stroke_r = 1.42f * sc;
        const float glow_r = 2.45f * sc;
        const float stroke_r2 = stroke_r * stroke_r;
        const float glow_r2 = glow_r * glow_r;
        const int pad = std::clamp(int(std::ceil(glow_r)) + 1, 3, 16);
        float pen_x = x;
        std::size_t pos = 0;
        int prev = 0;
        while (pos < text.size()) {
            const int cp = NextCodepoint(text, &pos);
            if (prev && loaded[id]) pen_x += float(stbtt_GetCodepointKernAdvance(&info[id], prev, cp)) * scale;
            const OutlinedGlyph& og = GetOutlinedGlyph(id, px_size, cp, pad, stroke_r2, glow_r2);
            const Glyph& g = GetGlyph(id, px_size, cp);
            if (g.w > 0 && g.h > 0 && og.bw > 0 && og.bh > 0) {
                const int gx0 = int(std::round(pen_x)) + g.xoff - og.pad;
                const int gy0 = int(std::round(baseline_y)) + g.yoff - og.pad;
                for (int y = 0; y < og.bh; ++y) {
                    const int sy = y - og.pad;
                    for (int x2 = 0; x2 < og.bw; ++x2) {
                        const int sx = x2 - og.pad;
                        const std::size_t idx = std::size_t(y) * std::size_t(og.bw) + std::size_t(x2);
                        const u8 orig = (sx >= 0 && sy >= 0 && sx < g.w && sy < g.h)
                                            ? g.bitmap[std::size_t(sy) * std::size_t(g.w) + std::size_t(sx)]
                                            : 0;
                        const u8 gcov = og.dil_glow[idx];
                        if (gcov > 0) {
                            cv.Blend(gx0 + x2, gy0 + y, glow.r, glow.g, glow.b,
                                     u8((u32(gcov) * u32(glow.a) + 127u) / 255u));
                        }
                        const u8 scov = og.dil_stroke[idx];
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
};

FontBank& Fonts() {
    static FontBank bank;
    return bank;
}

struct BackdropCache {
    int w = 0, h = 0;
    std::vector<u32> pixels;
};

u8 CurrentPlatformMask() {
#ifdef _WIN32
    return kPlatWindows;
#else
    return kPlatLinux;
#endif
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

std::string NormalizeBool(bool on) { return on ? "on" : "off"; }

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

void KeepSelectionVisible(SettingsScreenState& st, const SettingsLayout& l, int row_count) {
    if (row_count <= 0) {
        st.scroll = 0;
        return;
    }
    const int row_sel = std::min(st.sel, row_count - 1);
    if (row_sel < st.scroll) st.scroll = row_sel;
    if (row_sel >= st.scroll + l.visible) st.scroll = row_sel - l.visible + 1;
    st.scroll = std::clamp(st.scroll, 0, std::max(0, row_count - l.visible));
}

void FlashState(SettingsScreenState& st, const std::string& text, bool bad = false, u64 frames = 240) {
    st.flash = text;
    st.flash_bad = bad;
    st.flash_until = st.tick + frames;
}

std::string BandMessageFor(const SettingsScreenState& st, const ActiveTab* tab, const CatalogRow* row, bool* is_bad) {
    *is_bad = false;
    if (!st.flash.empty() && st.tick <= st.flash_until) {
        *is_bad = st.flash_bad;
        return st.flash;
    }
    if (!row) {
        if (tab) return std::string("RESET TAB restores every ") + ToLower(tab->tab->title) + " setting to default.";
        return "";
    }
    if (st.binding >= 0) {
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

}  // namespace

// ------------------------------------------------------------------ Public Font API

float MeasureText(FontId id, int px_size, float letter_spacing, const std::string& text) {
    return Fonts().Measure(id, px_size, letter_spacing, text);
}

std::string TruncateText(FontId id, int px_size, float letter_spacing, const std::string& text, float max_w) {
    return Fonts().Truncate(id, px_size, letter_spacing, text, max_w);
}

void VerticalMetrics(FontId id, int px_size, float* ascent, float* descent) {
    Fonts().VerticalMetrics(id, px_size, ascent, descent);
}

void DrawText(Canvas& cv, FontId id, int px_size, float letter_spacing, const std::string& text, float x,
              float baseline_y, Rgba color, float max_w) {
    Fonts().DrawText(cv, id, px_size, letter_spacing, text, x, baseline_y, color, max_w);
}

void DrawTextOutlined(Canvas& cv, FontId id, int px_size, float letter_spacing, const std::string& text, float x,
                      float baseline_y, Rgba stroke, Rgba interior, Rgba glow, float scale) {
    Fonts().DrawTextOutlined(cv, id, px_size, letter_spacing, text, x, baseline_y, stroke, interior, glow, scale);
}

void DrawTextCenteredV(Canvas& cv, FontId id, int px_size, float letter_spacing, const std::string& text, float x,
                       float y0, float bh, Rgba color, float max_w) {
    float asc = 0.0f, desc = 0.0f;
    VerticalMetrics(id, px_size, &asc, &desc);
    const float baseline = y0 + (bh + asc + desc * 0.5f) * 0.5f;
    DrawText(cv, id, px_size, letter_spacing, text, x, baseline, color, max_w);
}

void DrawTextCentered(Canvas& cv, FontId id, int px_size, float letter_spacing, const std::string& text, float x0,
                      float y0, float bw, float bh, Rgba color) {
    const std::string shown = TruncateText(id, px_size, letter_spacing, text, bw);
    const float tw = MeasureText(id, px_size, letter_spacing, shown);
    DrawTextCenteredV(cv, id, px_size, letter_spacing, shown, x0 + (bw - tw) * 0.5f, y0, bh, color);
}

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
        if (!line.empty() && MeasureText(id, px_size, 0.2f, cand) > max_w) {
            flush();
            line = word;
        } else {
            line = std::move(cand);
        }
    }
    flush();
    return y;
}

// ------------------------------------------------------------------ Backdrop & Tunnel

const std::vector<u32>& GetSpaceBackdrop(int w, int h) {
    static BackdropCache c;
    if (c.w == w && c.h == h && c.pixels.size() == std::size_t(w) * std::size_t(h)) return c.pixels;

    c.w = w;
    c.h = h;
    c.pixels.assign(std::size_t(w) * std::size_t(h), PackBgra(kVoid.r, kVoid.g, kVoid.b));

    const float cx = float(w) * 0.70f;
    const float cy = float(h) * 0.40f;
    const float rx = float(w) * 0.72f;
    const float ry = float(h) * 0.72f;
    const float vcx = float(w) * 0.50f;
    const float vcy = float(h) * 0.50f;
    const float vrx = float(w) * 0.55f;
    const float vry = float(h) * 0.55f;

    const float sx = float(w) / 1280.0f;
    const float sy = float(h) / 720.0f;
    const float inv_sy = 720.0f / float(std::max(1, h));

    for (int y = 0; y < h; ++y) {
        const float dy = (float(y) - cy) / ry;
        const float vdy = (float(y) - vcy) / vry;
        const int src_y = int(std::floor(float(y) * inv_sy + 1e-4f));
        const float scan = (src_y % 3 == 0) ? 0.86f : 1.0f;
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

    // Six radial perspective rays from the vanishing point (860, 330 in 1280x720).
    Canvas cv{w, h, &c.pixels};
    const float min_s = std::min(sx, sy);
    const float vx = 860.0f * sx;
    const float vy = 330.0f * sy;
    const Rgba ray_col = {29, 111, 216, 48};
    const Canvas::Pt rays[6] = {
        {3675.0f * sx, 1630.0f * sy},
        {860.0f * sx, 2930.0f * sy},
        {-1955.0f * sx, 1630.0f * sy},
        {-1955.0f * sx, -970.0f * sy},
        {860.0f * sx, -2270.0f * sy},
        {3675.0f * sx, -970.0f * sy},
    };
    for (const Canvas::Pt& pt : rays) cv.DrawLineAA(vx, vy, pt.x, pt.y, ray_col, std::max(1.0f, min_s));
    cv.StrokeRect(0, 0, w, h, kWinBorder, std::max(1, int(std::round(min_s))));
    return c.pixels;
}

void DrawTunnelRings(Canvas& cv, float phase) {
    const float sx = float(cv.w) / 1280.0f;
    const float sy = float(cv.h) / 720.0f;
    const float vx = 860.0f * sx;
    const float vy = 330.0f * sy;
    const float p = phase - std::floor(phase);

    // Matches launcher/ui/index.html: ring d has half-width 43.3 * 1.32^d,
    // y-step 20 * 1.32^d, stroke 1 + 0.35d, opacity (0.7 - 0.045d) * min(d, 1).
    for (int i = 0; i < 14; ++i) {
        const float d = float(i) + p;
        const float sc = std::pow(1.32f, d);
        const float x = 43.3f * sc * sx;
        const float y = 20.0f * sc * sy;
        const float fade_in = (phase > 0.0f) ? std::min(d, 1.0f) : 1.0f;
        const float op = std::max(0.0f, 0.70f - 0.045f * d) * 0.55f * fade_in;
        if (op <= 0.005f) continue;
        const float thick = (1.0f + 0.30f * d) * std::min(sx, sy);
        const float t = std::clamp(d / 13.0f, 0.0f, 1.0f);
        const Rgba col{
            u8(29.0f + (34.0f - 29.0f) * t),
            u8(79.0f + (195.0f - 79.0f) * t),
            u8(216.0f + (255.0f - 216.0f) * t),
            u8(std::clamp(op * 255.0f, 0.0f, 255.0f)),
        };
        const Canvas::Pt hex[6] = {
            {vx + x, vy + y},
            {vx, vy + 2.0f * y},
            {vx - x, vy + y},
            {vx - x, vy - y},
            {vx, vy - 2.0f * y},
            {vx + x, vy - y},
        };
        cv.StrokePolygon(hex, 6, col, std::max(1.0f, thick));
    }
}

const std::vector<u32>& GetStaticBackdrop(int w, int h) {
    static BackdropCache c;
    if (c.w == w && c.h == h && c.pixels.size() == std::size_t(w) * std::size_t(h)) return c.pixels;
    c.w = w;
    c.h = h;
    c.pixels = GetSpaceBackdrop(w, h);
    Canvas cv{w, h, &c.pixels};
    DrawTunnelRings(cv, 0.0f);
    return c.pixels;
}

const std::vector<u32>& GetSidePanelBackdrop(int w, int h) {
    static BackdropCache c;
    if (c.w == w && c.h == h && c.pixels.size() == std::size_t(w) * std::size_t(h)) return c.pixels;
    c.w = w;
    c.h = h;
    c.pixels.assign(std::size_t(w) * std::size_t(h), PackBgra(kVoid.r, kVoid.g, kVoid.b));

    const float cx = float(w) * 0.85f;
    const float cy = float(h) * 0.36f;
    const float rx = std::max(1.0f, float(w) * 1.15f);
    const float ry = std::max(1.0f, float(h) * 0.72f);
    const float inv_sy = 720.0f / float(std::max(1, h));

    for (int y = 0; y < h; ++y) {
        const float dy = (float(y) - cy) / ry;
        const int src_y = int(std::floor(float(y) * inv_sy + 1e-4f));
        const float scan = (src_y % 3 == 0) ? 0.88f : 1.0f;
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
            const float edge_fade = 1.0f - 0.16f * std::max(0.0f, 1.0f - float(x) / std::max(1.0f, float(w) * 0.25f));
            const float mul = scan * edge_fade;
            c.pixels[std::size_t(y) * std::size_t(w) + std::size_t(x)] =
                PackBgra(u8(std::clamp(r * mul, 0.0f, 255.0f)), u8(std::clamp(g * mul, 0.0f, 255.0f)),
                         u8(std::clamp(b * mul, 0.0f, 255.0f)));
        }
    }

    Canvas cv{w, h, &c.pixels};
    const float s = std::min(float(w) / 540.0f, float(h) / 720.0f);
    // Subtle perspective rays radiating from the right seam to tie into the Phobos theme.
    const float vx = float(w) * 1.12f;
    const float vy = float(h) * 0.34f;
    const Rgba ray_col = {29, 111, 216, 40};
    const Canvas::Pt rays[4] = {
        {-float(w) * 0.4f, float(h) * 1.15f},
        {-float(w) * 0.5f, float(h) * 0.55f},
        {-float(w) * 0.5f, -float(h) * 0.05f},
        {float(w) * 0.25f, -float(h) * 0.35f},
    };
    for (const Canvas::Pt& pt : rays) cv.DrawLineAA(vx, vy, pt.x, pt.y, ray_col, std::max(1.0f, s));

    // Crisp right-edge divider separating the side drawer from the live game viewport.
    const int div_w = std::max(2, int(std::round(2.0f * s)));
    const int glow_w = std::max(4, int(std::round(6.0f * s)));
    if (w > glow_w + div_w) {
        cv.FillRectGradH(w - div_w - glow_w, 0, glow_w, h, {63, 180, 255, 0}, {63, 180, 255, 64});
    }
    cv.FillRect(std::max(0, w - div_w), 0, div_w, h, kLine);
    cv.FillRect(std::max(0, w - 1), 0, 1, h, WithAlpha(kIce, 220));
    return c.pixels;
}

// ------------------------------------------------------------------ Shared Chrome Primitives

void DrawHeaderStrip(Canvas& cv, const std::string& title, const std::string& crumb_bold, float s) {
    const auto S = [&](float v) { return v * s; };
    const int ttl_px = std::max(14, int(std::round(S(31))));
    float asc = 0, desc = 0;
    VerticalMetrics(kOrbitron900, ttl_px, &asc, &desc);
    const float head_baseline = S(26) + (S(40) + asc + desc * 0.5f) * 0.5f;
    DrawTextOutlined(cv, kOrbitron900, ttl_px, S(4.2f), title, S(36), head_baseline, kIce, {4, 14, 28, 225},
                     {95, 224, 255, 72}, s);
    const float ttl_w = MeasureText(kOrbitron900, ttl_px, S(4.2f), title);

    const int crumb_px = std::max(10, int(std::round(S(15.5f))));
    const std::string c1 = "PHOBOS / ";
    const std::string c2 = ToUpper(crumb_bold);
    const float c1_w = MeasureText(kRajdhani600, crumb_px, S(2.8f), c1);
    const float c2_w = MeasureText(kRajdhani700, crumb_px, S(2.8f), c2);
    const float crumb_x = S(1244) - (c1_w + c2_w);
    DrawTextCenteredV(cv, kRajdhani600, crumb_px, S(2.8f), c1, crumb_x, S(26), S(40), kMute);
    DrawTextCenteredV(cv, kRajdhani700, crumb_px, S(2.8f), c2, crumb_x + c1_w, S(26), S(40), kIce);

    const float bar_x = S(36) + ttl_w + S(16);
    const float bar_w = std::max(S(40), crumb_x - bar_x - S(18));
    cv.DrawRightSlantBox(bar_x, S(35), bar_w, S(22), S(14), {44, 159, 196, 140}, {44, 159, 196, 38}, kLine,
                         std::max(1.0f, 1.1f * s));
}

static void DrawSideHeaderStrip(Canvas& cv, const std::string& title, bool paused, float s, float sy) {
    const float pad_x = 14.0f * s;
    const float hdr_y = 12.0f * sy;
    const float hdr_h = 38.0f * sy;
    const int ttl_px = std::max(13, int(std::round(24.0f * s)));
    float asc = 0, desc = 0;
    VerticalMetrics(kOrbitron900, ttl_px, &asc, &desc);
    const float baseline = hdr_y + (hdr_h + asc + desc * 0.5f) * 0.5f;
    DrawTextOutlined(cv, kOrbitron900, ttl_px, 2.8f * s, title, pad_x, baseline, kIce, {4, 14, 28, 225},
                     {95, 224, 255, 72}, s);
    const float ttl_w = MeasureText(kOrbitron900, ttl_px, 2.8f * s, title);

    const std::string badge = paused ? "PAUSED" : "SETTINGS";
    const int badge_px = std::max(9, int(std::round(11.5f * s)));
    const float badge_tw = MeasureText(kOrbitron700, badge_px, 1.4f * s, badge);
    const float badge_w = badge_tw + 22.0f * s;
    const float badge_h = 22.0f * sy;
    const float badge_x = float(cv.w) - pad_x - badge_w;
    const float badge_y = hdr_y + (hdr_h - badge_h) * 0.5f;
    cv.DrawSlantBox(badge_x, badge_y, badge_w, badge_h, 7.0f * s,
                    paused ? Rgba{255, 190, 60, 48} : Rgba{44, 159, 196, 48}, paused ? kAmber : kLine,
                    std::max(1.0f, 1.1f * s));
    DrawTextCentered(cv, kOrbitron700, badge_px, 1.4f * s, badge, badge_x + 4.0f * s, badge_y, badge_w - 8.0f * s,
                     badge_h, paused ? kAmber : kIce);

    const float bar_x = pad_x + ttl_w + 12.0f * s;
    const float bar_w = badge_x - bar_x - 10.0f * s;
    if (bar_w >= 24.0f * s) {
        const float bar_h = 16.0f * sy;
        cv.DrawRightSlantBox(bar_x, hdr_y + (hdr_h - bar_h) * 0.5f, bar_w, bar_h, 10.0f * s, {44, 159, 196, 130},
                             {44, 159, 196, 36}, kLine, std::max(1.0f, 1.0f * s));
    }
}

const char* ShoulderHintLabel(PromptStyle style, bool right) {
    switch (style) {
        case PromptStyle::kPlayStation: return right ? "R1" : "L1";
        case PromptStyle::kXbox:        return right ? "RB" : "LB";
        case PromptStyle::kSwitch:      return right ? "R" : "L";
        case PromptStyle::kKeyboard:    return right ? "E" : "Q";
    }
    return right ? "R1" : "L1";
}

const char* FooterHintGlyphLabel(PromptStyle style, HintAction action) {
    switch (style) {
        case PromptStyle::kPlayStation:
            switch (action) {
                case HintAction::kSelect:  return "CROSS";
                case HintAction::kBack:    return "CIRCLE";
                case HintAction::kDefault: return "TRIANGLE";
            }
            break;
        case PromptStyle::kXbox:
            switch (action) {
                case HintAction::kSelect:  return "A";
                case HintAction::kBack:    return "B";
                case HintAction::kDefault: return "Y";
            }
            break;
        case PromptStyle::kSwitch:
            switch (action) {
                case HintAction::kSelect:  return "B";
                case HintAction::kBack:    return "A";
                case HintAction::kDefault: return "X";
            }
            break;
        case PromptStyle::kKeyboard:
            switch (action) {
                case HintAction::kSelect:  return "ENTER";
                case HintAction::kBack:    return "ESC";
                case HintAction::kDefault: return "DEL";
            }
            break;
    }
    return "";
}

static void DrawKeycapPill(Canvas& cv, const RectF& r, const char* label, float s) {
    const float rad = std::min(r.h * 0.28f, 4.0f * s);
    const float lip = std::max(1.2f, 1.8f * s);
    auto oct = [](float x, float y, float w, float h, float c) {
        return std::array<Canvas::Pt, 8>{{
            {x + c, y},         {x + w - c, y},
            {x + w, y + c},     {x + w, y + h - c},
            {x + w - c, y + h}, {x + c, y + h},
            {x, y + h - c},     {x, y + c},
        }};
    };
    const auto base = oct(r.x, r.y, r.w, r.h, rad);
    cv.FillPolygon(base.data(), 8, kGlyphLip);
    const float face_h = std::max(4.0f, r.h - lip);
    const auto face = oct(r.x, r.y, r.w, face_h, rad);
    cv.FillPolygon(face.data(), 8, kGlyphBg);
    cv.StrokePolygon(face.data(), 8, kLine, std::max(1.0f, 1.1f * s));
    DrawTextCentered(cv, kOrbitron700, std::max(8, int(std::round(10.0f * s))), 0.5f * s, label, r.x + 2.0f * s, r.y,
                     r.w - 4.0f * s, face_h, kText);
}

void DrawShoulderGlyph(Canvas& cv, const RectF& r, PromptStyle style, bool right, float s) {
    const char* label = ShoulderHintLabel(style, right);
    if (style == PromptStyle::kKeyboard) {
        DrawKeycapPill(cv, r, label, s);
        return;
    }
    const float rad = std::min(r.h * 0.38f, 6.0f * s);
    Canvas::Pt poly[8] = {
        {r.x + rad, r.y},           {r.x + r.w - rad, r.y},
        {r.x + r.w, r.y + rad},     {r.x + r.w, r.y + r.h - rad},
        {r.x + r.w - rad, r.y + r.h}, {r.x + rad, r.y + r.h},
        {r.x, r.y + r.h - rad},     {r.x, r.y + rad},
    };
    cv.FillPolygon(poly, 8, kGlyphBg);
    cv.StrokePolygon(poly, 8, kLine, std::max(1.0f, 1.1f * s));
    DrawTextCentered(cv, kOrbitron700, std::max(8, int(std::round(10.0f * s))), 0.5f * s, label, r.x, r.y, r.w, r.h,
                     kText);
}

float MeasureFooterGlyphWidth(PromptStyle style, HintAction action, float s) {
    if (style != PromptStyle::kKeyboard) return 22.0f * s;
    const int cap_px = std::max(8, int(std::round(10.0f * s)));
    const char* label = FooterHintGlyphLabel(style, action);
    const float tw = MeasureText(kOrbitron700, cap_px, 0.5f * s, label);
    return std::max(28.0f * s, tw + 14.0f * s);
}

void DrawFooterGlyph(Canvas& cv, float x, float cy, float glyph_w, float glyph_h, PromptStyle style, HintAction action,
                     float s) {
    if (style == PromptStyle::kKeyboard) {
        DrawKeycapPill(cv, {x, cy - glyph_h * 0.5f, glyph_w, glyph_h}, FooterHintGlyphLabel(style, action), s);
        return;
    }

    const float radius = glyph_h * 0.5f;
    const float cx = x + glyph_w * 0.5f;
    cv.FillCircleAA(cx, cy, radius, kGlyphBg);
    cv.StrokeCircleAA(cx, cy, radius, kLine, std::max(1.0f, 1.1f * s));

    if (style == PromptStyle::kPlayStation) {
        const float thick = std::max(1.5f, 2.0f * s);
        if (action == HintAction::kSelect) {
            const float d = radius * 0.42f;
            cv.DrawLineAA(cx - d, cy - d, cx + d, cy + d, kGlyphX, thick);
            cv.DrawLineAA(cx + d, cy - d, cx - d, cy + d, kGlyphX, thick);
        } else if (action == HintAction::kBack) {
            cv.StrokeCircleAA(cx, cy, radius * 0.47f, kGlyphO, thick);
        } else {
            const float r = radius * 0.52f;
            const Canvas::Pt tri[3] = {
                {cx, cy - r * 0.95f},
                {cx + r * 0.92f, cy + r * 0.72f},
                {cx - r * 0.92f, cy + r * 0.72f},
            };
            cv.StrokePolygon(tri, 3, kGlyphTri, thick);
        }
        return;
    }

    const char* letter = FooterHintGlyphLabel(style, action);
    Rgba letter_col = kGlyphSwitch;
    if (style == PromptStyle::kXbox) {
        letter_col = action == HintAction::kSelect ? kGlyphXboxA
                   : action == HintAction::kBack   ? kGlyphXboxB
                                                   : kGlyphXboxY;
    }
    const int letter_px = std::max(8, int(std::round(12.5f * s)));
    DrawTextCentered(cv, kOrbitron700, letter_px, 0.0f, letter, cx - radius, cy - radius, glyph_h, glyph_h, letter_col);
}

std::vector<RectF> LayoutFooterHints(const RectF& foot, PromptStyle style, const std::vector<FooterHintItem>& items,
                                     float s) {
    std::vector<RectF> rects(items.size());
    if (items.empty()) return rects;
    const int hint_px = std::max(9, int(std::round(13.0f * s)));
    const float label_gap = 8.0f * s;
    const float item_gap = 22.0f * s;
    float right = foot.x + foot.w;
    for (int i = int(items.size()) - 1; i >= 0; --i) {
        const float gw = MeasureFooterGlyphWidth(style, items[std::size_t(i)].action, s);
        const float lw = MeasureText(kOrbitron700, hint_px, 1.4f * s, items[std::size_t(i)].label);
        const float total_w = gw + label_gap + lw;
        const float x = right - total_w;
        rects[std::size_t(i)] = {x, foot.y, total_w, foot.h};
        right = x - item_gap;
    }
    return rects;
}

std::vector<RectF> DrawFooterHints(Canvas& cv, const RectF& foot, PromptStyle style,
                                   const std::vector<FooterHintItem>& items, float s) {
    const std::vector<RectF> rects = LayoutFooterHints(foot, style, items, s);
    const int hint_px = std::max(9, int(std::round(13.0f * s)));
    const float glyph_h = 22.0f * s;
    const float gcy = foot.y + foot.h * 0.5f;
    const float label_gap = 8.0f * s;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const float gw = MeasureFooterGlyphWidth(style, items[i].action, s);
        DrawFooterGlyph(cv, rects[i].x, gcy, gw, glyph_h, style, items[i].action, s);
        DrawTextCenteredV(cv, kOrbitron700, hint_px, 1.4f * s, items[i].label, rects[i].x + gw + label_gap, foot.y,
                          foot.h, kIce);
    }
    return rects;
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

void DrawAspectMini(Canvas& cv, float x, float y, float w, float h, const std::string& val, const std::string& label,
                    float s) {
    const int bdr = std::max(1, int(std::round(s)));
    cv.FillRect(int(x), int(y), int(w), int(h), {5, 13, 26, 255});
    cv.StrokeRect(int(x), int(y), int(w), int(h), kLine, bdr);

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
    cv.FillRectGradV(int(rx) + bdr, int(ry) + bdr, std::max(1, int(rw) - 2 * bdr), std::max(1, int(rh) - 2 * bdr),
                     {14, 42, 70, 255}, {29, 18, 16, 255});
    cv.StrokeDashedRect(int(rx), int(ry), std::max(2, int(rw)), std::max(2, int(rh)), kIce,
                        std::max(3, int(std::round(5.0f * s))), std::max(2, int(std::round(3.0f * s))), bdr);

    const int lbl_px = std::max(8, int(std::round(9.5f * s)));
    DrawTextCenteredV(cv, kOrbitron700, lbl_px, 1.0f * s, ToUpper(label), x + 8.0f * s, y + 1.5f * s, 14.0f * s,
                      kAmber, w - 16.0f * s);
    const std::string scr = "SCREEN 16:9";
    const float sw = MeasureText(kOrbitron700, lbl_px, 1.0f * s, scr);
    DrawTextCenteredV(cv, kOrbitron700, lbl_px, 1.0f * s, scr, x + w - sw - 8.0f * s, y + h - 15.5f * s, 14.0f * s,
                      kAmber);
}

void DrawBand(Canvas& cv, const RectF& band, const std::string& text, bool bad, float s) {
    const int bdr = std::max(1, int(std::round(s)));
    cv.FillRect(int(band.x), int(band.y), int(band.w), int(band.h), kPanel2Bg);
    cv.StrokeRect(int(band.x), int(band.y), int(band.w), int(band.h), bad ? kMars : kLine, bdr);
    const int band_px = std::max(11, int(std::round(18.0f * s)));
    DrawTextCenteredV(cv, kRajdhani600, band_px, 0.5f * s, text, band.x + 18.0f * s, band.y, band.h,
                      bad ? Rgba{255, 211, 192, 255} : Rgba{231, 244, 250, 255}, band.w - 36.0f * s);
}

// ------------------------------------------------------------------ Shared Catalog & Settings Model

const CatalogRow* FindCatalogRow(const char* key) {
    if (!key) return nullptr;
    const u8 mask = CurrentPlatformMask();
    for (int i = 0; i < kCatalogTabCount; ++i) {
        for (int r = 0; r < kCatalogTabs[i].row_count; ++r) {
            const CatalogRow& row = kCatalogTabs[i].rows[r];
            if ((row.platforms & mask) != 0 && std::strcmp(row.key, key) == 0) return &row;
        }
    }
    return nullptr;
}

static bool RowVisible(const CatalogRow& r, bool launcher_mode) {
    if ((r.platforms & CurrentPlatformMask()) == 0) return false;
    if (r.kind == SettingKind::kPath) return false;
    if (launcher_mode) {
        if (r.screen && r.screen[0] != '\0') return false;
        return true;
    }
    if (std::strcmp(r.key, "hd_textures") == 0 || std::strcmp(r.key, "hd_texture_scale") == 0)
        return ps2host::texture_pack::UpscaleAvailable();
    if (std::strcmp(r.key, "hd_fonts") == 0) return true;
    if (std::strcmp(r.key, "texture_pack") == 0) return ps2host::texture_pack::Count() > 0;
    if (r.screen && r.screen[0] != '\0') return false;
    if (ps2host::OnPhone()) {
        const std::string k = r.key;
        if (k == "fullscreen" || k == "fullscreen_mode" || k == "vsync" || k == "vrr" || k == "gpu_boost")
            return false;
    }
    return true;
}

std::vector<ActiveTab> BuildSettingsTabs(bool launcher_mode) {
    std::vector<ActiveTab> out;
    for (int i = 0; i < kCatalogTabCount; ++i) {
        ActiveTab at;
        at.tab = &kCatalogTabs[i];
        for (int r = 0; r < kCatalogTabs[i].row_count; ++r) {
            if (RowVisible(kCatalogTabs[i].rows[r], launcher_mode)) at.rows.push_back(&kCatalogTabs[i].rows[r]);
        }
        if (!at.rows.empty()) out.push_back(std::move(at));
    }
    return out;
}

std::string CurrentSettingValue(const CatalogRow& r, bool launcher_mode) {
    const std::string k = r.key;
    if (k == "fullscreen") return NormalizeBool(ps2host::WindowFullscreen());
    if (k == "vsync") return NormalizeBool(ps2host::WindowVsync());
    if (k == "vrr") return NormalizeBool(ps2host::WindowVrr());
    if (k == "hdr") return NormalizeBool(ps2host::WindowHdr());
    if (k == "hdr_peak_nits") return std::to_string(ps2host::WindowHdrPeakNits());
    if (k == "hdr_paper_white") return std::to_string(ps2host::WindowHdrPaperWhite());
    if (k == "frame_pacing") return NormalizeBool(ps2host::SettingOn("frame_pacing", ps2host::FramePacingDefault()));
    if (k == "gpu_boost") return NormalizeBool(ps2host::WindowGpuBoost());
    if (!launcher_mode) {
        if (k == "hd_textures") return NormalizeBool(ps2host::texture_pack::UpscaleEnabled());
        if (k == "hd_texture_scale") return ps2host::texture_pack::UpscaleScale() == 2u ? "2x" : "4x";
        if (k == "hd_fonts") return NormalizeBool(ac2::HdFontsEnabled());
        if (k == "texture_pack") return NormalizeBool(ps2host::texture_pack::Enabled());
        if (k == "master_volume") return std::to_string(ps2host::AudioVolume());
        if (k == "audio_mode") return ac2::sound::spatial::AudioModeName(ac2::sound::spatial::ActiveMode());
    } else {
        if (k == "hd_textures") return NormalizeBool(ps2host::SettingOn("hd_textures", true));
        if (k == "hd_fonts") return NormalizeBool(ps2host::SettingOn("hd_fonts", true));
        if (k == "texture_pack") return NormalizeBool(ps2host::SettingOn("texture_pack", true));
        if (k == "audio_mode") return ac2::sound::spatial::AudioModeName(ac2::sound::spatial::ParseAudioMode(ps2host::Setting("audio_mode", "stereo")));
    }
    if (k == "fps_counter") return NormalizeBool(ps2host::SettingOn("fps_counter", false));
    if (k == "fps_detail") return NormalizeBool(ps2host::SettingOn("fps_detail", false));
    if (k == "refresh_lock") return NormalizeBool(ps2host::SettingOn("refresh_lock", true));
    if (k == "update_check") return NormalizeBool(ps2host::SettingOn("update_check", true));
    if (k == "invert_look_y") return NormalizeBool(ps2host::SettingOn("invert_look_y", false));
    if (k == "mouse_look") return NormalizeBool(ps2host::SettingOn("mouse_look", true));
    if (k == "mouse_free_camera") return NormalizeBool(ps2host::SettingOn("mouse_free_camera", false));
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

std::string DisplaySettingLabel(const CatalogRow& r, const std::string& val) {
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

bool IsSettingModified(const CatalogRow& r, bool launcher_mode) {
    return CurrentSettingValue(r, launcher_mode) != r.def_val;
}

void ApplySetting(const CatalogRow& r, const std::string& v, bool launcher_mode) {
    const std::string k = r.key;
    if (k == "aspect") {
        ps2host::SetWindowAspect(v);
    } else if (k == "hud_layout") {
        ps2host::SetSetting("hud_layout", v);
        if (!launcher_mode) ApplyHudLayout();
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
        if (!launcher_mode) ps2host::ApplyGraphicsEnhancements();
    } else if (k == "gpu_boost") {
        ps2host::SetWindowGpuBoost(IsOnValue(v));
    } else if (k == "hd_textures") {
        const bool on = IsOnValue(v);
        if (!launcher_mode) ps2host::texture_pack::SetUpscaleEnabled(on);
        ps2host::SetSettingOn("hd_textures", on);
    } else if (k == "hd_texture_scale") {
        if (!launcher_mode) ps2host::texture_pack::SetUpscaleScale(v == "2x" ? 2u : 4u);
        ps2host::SetSetting("hd_texture_scale", v);
    } else if (k == "hd_fonts") {
        const bool on = IsOnValue(v);
        if (!launcher_mode) ac2::SetHdFontsEnabled(on);
        ps2host::SetSettingOn("hd_fonts", on);
    } else if (k == "texture_pack") {
        const bool on = IsOnValue(v);
        if (!launcher_mode) ps2host::texture_pack::SetEnabled(on);
        ps2host::SetSettingOn("texture_pack", on);
    } else if (k == "master_volume") {
        if (launcher_mode) ps2host::SetSetting("master_volume", v);
        else ps2host::SetAudioVolume(std::atoi(v.c_str()));
    } else if (k == "audio_mode") {
        const auto mode = ac2::sound::spatial::ParseAudioMode(v);
        ps2host::SetSetting("audio_mode", ac2::sound::spatial::AudioModeName(mode));
        ac2::sound::spatial::SetAudioMode(mode);
    } else if (k == "mouse_look") {
        const bool on = IsOnValue(v);
        ps2host::SetSettingOn("mouse_look", on);
        if (!launcher_mode && !on) ReleaseMouseCapture();
    } else if (k == "fps_counter" || k == "fps_detail" || k == "refresh_lock" ||
               k == "update_check" || k == "invert_look_y" || k == "invert_mouse_y" ||
               k == "mouse_free_camera") {
        ps2host::SetSettingOn(k, IsOnValue(v));
    } else {
        ps2host::SetSetting(k, v);
    }
    std::fprintf(stderr, "[settings] %s = %s\n", r.key, v.c_str());
}

void ResetSetting(const CatalogRow& r, bool launcher_mode) {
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
    ApplySetting(r, r.def_val, launcher_mode);
    ps2host::RemoveSetting(r.key);
}

// ------------------------------------------------------------------ Shared Navigation Inputs

std::array<bool, kNavInputs> ReadNavInputs() {
    std::array<bool, kNavInputs> kb{};
    const bool focused = ps2host::WindowFocused() || ps2host::KeysScripted();
    auto key = [&](int vk) { return focused && ps2host::HostKeyDown(vk); };
    kb[kToggle]    = key(VK_F9);
    kb[kUp]        = key(VK_UP);
    kb[kDown]      = key(VK_DOWN);
    kb[kLeft]      = key(VK_LEFT);
    kb[kRight]     = key(VK_RIGHT);
    kb[kAccept]    = key(VK_RETURN);
    kb[kBack]      = key(VK_ESCAPE);
    kb[kDefault]   = key(VK_DELETE) || key(VK_BACK);
    kb[kTabBefore] = key(VK_PRIOR) || key('Q');
    kb[kTabAfter]  = key(VK_NEXT) || key('E');

    static std::array<bool, kNavInputs> prev_kb{};
    bool kb_edge = false;
    for (int i = 0; i < kNavInputs; ++i) {
        if (kb[i] && !prev_kb[i]) kb_edge = true;
    }
    prev_kb = kb;
    if (kb_edge && !ps2host::KeysScripted()) {
        NotifyKeyboardMouseActivity();
    }

    std::array<bool, kNavInputs> held = kb;
    ps2host::HostPadState pad;
    if (focused && ps2host::HostPad(&pad)) {
        NotifyControllerActivity(pad);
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

// ------------------------------------------------------------------ Shared Settings Screen

SettingsLayout ComputeSettingsLayout(int stage_w, int stage_h, const std::vector<ActiveTab>& tabs, PromptStyle style,
                                     bool side_panel) {
    SettingsLayout l;
    l.w = stage_w;
    l.h = stage_h;
    l.side_panel = side_panel;

    if (side_panel) {
        const float sx = float(stage_w) / 540.0f;
        const float sy = float(stage_h) / 720.0f;
        l.s = std::min(sx, sy);
        const float s = l.s;
        const float pad_x = 14.0f * s;
        const float inner_w = std::max(200.0f, float(stage_w) - 2.0f * pad_x);

        l.main_panel = {pad_x, 58.0f * sy, inner_w, 472.0f * sy};
        l.prev_panel = {pad_x, l.main_panel.y + l.main_panel.h + 10.0f * sy, inner_w, 130.0f * sy};
        l.band       = {0.0f, 0.0f, 0.0f, 0.0f};
        l.foot       = {pad_x, l.prev_panel.y + l.prev_panel.h + 8.0f * sy, inner_w, 30.0f * sy};

        const float tab_y = l.main_panel.y + 12.0f * sy;
        const float tab_h = 30.0f * sy;
        const float gap = 4.0f * s;
        const float sh_w = 26.0f * s;
        const float sh_h = std::min(tab_h - 4.0f * sy, 22.0f * s);
        const float sh_y = tab_y + (tab_h - sh_h) * 0.5f;
        const float tab_x0 = l.main_panel.x + 12.0f * s;
        const float tab_x1 = l.main_panel.x + l.main_panel.w - 12.0f * s;

        l.l1_btn = {tab_x0, sh_y, sh_w, sh_h};
        l.r1_btn = {tab_x1 - sh_w, sh_y, sh_w, sh_h};

        const float strip_x0 = tab_x0 + sh_w + gap;
        const float strip_w = std::max(40.0f, (l.r1_btn.x - gap) - strip_x0);
        const int tab_px = std::max(8, int(std::round(10.5f * s)));
        std::vector<float> pref;
        pref.reserve(tabs.size());
        float total_pref = 0.0f;
        for (const ActiveTab& at : tabs) {
            const float tw = MeasureText(kOrbitron700, tab_px, 0.6f * s, at.tab->title);
            const float bw = tw + 16.0f * s;
            pref.push_back(bw);
            total_pref += bw;
        }
        const float gaps_w = tabs.size() > 1 ? gap * float(tabs.size() - 1) : 0.0f;
        const float avail = std::max(1.0f, strip_w - gaps_w);
        const float scale_w = (total_pref > 0.0f) ? (avail / total_pref) : 1.0f;
        float tx = strip_x0;
        for (std::size_t i = 0; i < tabs.size(); ++i) {
            const float bw = pref[i] * scale_w;
            l.tab_rects.push_back({tx, tab_y, bw, tab_h});
            tx += bw + gap;
        }

        l.row_h = 41.0f * sy;
        const float rows_y = tab_y + tab_h + 10.0f * sy;
        const float rows_h = 369.0f * sy;
        l.rows_area = {l.main_panel.x + 12.0f * s, rows_y, l.main_panel.w - 30.0f * s, rows_h};
        l.visible = std::max(1, int(std::floor(l.rows_area.h / l.row_h + 1e-3f)));

        l.val_w = std::clamp(l.rows_area.w * 0.45f, 150.0f * s, 232.0f * s);
        l.val_x = l.rows_area.x + l.rows_area.w - l.val_w - 4.0f * s;
        l.arrow_w = 24.0f * s;
        l.slider_x0 = l.val_x + l.arrow_w + 6.0f * s;
        l.slider_x1 = l.slider_x0 + std::max(44.0f * s, l.val_w - 2.0f * l.arrow_w - 78.0f * s);

        const float reset_w = 136.0f * s;
        const float reset_h = 32.0f * sy;
        l.reset_btn = {l.rows_area.x + l.rows_area.w - reset_w, l.main_panel.y + l.main_panel.h - reset_h - 10.0f * sy,
                       reset_w, reset_h};

        const std::vector<RectF> hint_rects = LayoutFooterHints(
            l.foot, style,
            {{HintAction::kDefault, "DEFAULT"}, {HintAction::kSelect, "SELECT"}, {HintAction::kBack, "BACK"}},
            s * 0.88f);
        l.hint_default = hint_rects[0];
        l.hint_back = hint_rects[2];
        return l;
    }

    l.s = std::min(float(stage_w) / 1280.0f, float(stage_h) / 720.0f);
    const float s = l.s;
    const auto S = [&](float v) { return v * s; };

    l.main_panel = {S(36), S(88), S(884), S(520)};
    l.prev_panel = {S(944), S(88), S(300), S(520)};
    l.band       = {S(36), S(622), S(1208), S(38)};
    l.foot       = {S(36), S(672), S(1208), S(30)};

    const float tab_y = S(104), tab_h = S(34), gap = S(6);
    float tx = S(56);
    l.l1_btn = {tx, tab_y + S(5), S(36), S(24)};
    tx += S(36) + gap;
    const int tab_px = std::max(9, int(std::round(S(13.5f))));
    for (const ActiveTab& at : tabs) {
        const float tw = MeasureText(kOrbitron700, tab_px, S(1.2f), at.tab->title);
        const float bw = std::max(S(78), tw + S(32));
        l.tab_rects.push_back({tx, tab_y, bw, tab_h});
        tx += bw + gap;
    }
    l.r1_btn = {tx, tab_y + S(5), S(36), S(24)};

    l.row_h = S(44);
    l.rows_area = {S(56), S(148), S(844), S(396)};
    l.visible = std::max(1, int(std::floor(l.rows_area.h / l.row_h + 1e-3f)));

    l.val_w = S(300);
    l.val_x = l.rows_area.x + l.rows_area.w - l.val_w - S(6);
    l.arrow_w = S(32);
    l.slider_x0 = l.val_x + l.arrow_w + S(12);
    l.slider_x1 = l.slider_x0 + S(128);

    l.reset_btn = {l.rows_area.x + l.rows_area.w - S(162), S(556), S(162), S(38)};

    const std::vector<RectF> hint_rects = LayoutFooterHints(
        l.foot, style,
        {{HintAction::kDefault, "DEFAULT"}, {HintAction::kSelect, "SELECT"}, {HintAction::kBack, "BACK"}}, s);
    l.hint_default = hint_rects[0];
    l.hint_back = hint_rects[2];
    return l;
}

void RenderSettingsOnCanvas(Canvas& cv, SettingsScreenState& st, bool launcher_mode, SettingsLayout* out_layout) {
    const std::vector<ActiveTab> tabs = BuildSettingsTabs(launcher_mode);
    if (tabs.empty()) return;
    st.tab = std::clamp(st.tab, 0, int(tabs.size()) - 1);
    const ActiveTab& cur_tab = tabs[std::size_t(st.tab)];
    const int row_count = int(cur_tab.rows.size());
    st.sel = std::clamp(st.sel, 0, row_count);

    const bool side_panel = !launcher_mode;
    const PromptStyle prompt_style = CurrentPromptStyle();
    const SettingsLayout l = ComputeSettingsLayout(cv.w, cv.h, tabs, prompt_style, side_panel);
    KeepSelectionVisible(st, l, row_count);
    if (out_layout) *out_layout = l;

    const float s = l.s;
    const float sy = side_panel ? (float(cv.h) / 720.0f) : s;
    const auto S = [&](float v) { return v * s; };
    const int bdr = std::max(1, int(std::round(s)));

    if (side_panel) {
        DrawSideHeaderStrip(cv, "SYSTEM", ac2::HighFpsMenuPaused(), s, sy);
    } else {
        DrawHeaderStrip(cv, "SYSTEM", "SETTINGS", s);
    }

    // Main settings chamfered panel.
    cv.DrawChamferPanel(l.main_panel.x, l.main_panel.y, l.main_panel.w, l.main_panel.h, S(side_panel ? 12.0f : 16.0f),
                        kPanelBg, kLine, true, s);

    DrawShoulderGlyph(cv, l.l1_btn, prompt_style, false, side_panel ? s * 0.85f : s);
    const int tab_px = std::max(8, int(std::round(S(side_panel ? 10.5f : 13.5f))));
    const float tab_ls = S(side_panel ? 0.6f : 1.2f);
    for (int i = 0; i < int(tabs.size()); ++i) {
        const RectF& tr = l.tab_rects[std::size_t(i)];
        const bool active = (i == st.tab);
        cv.DrawSlantBox(tr.x, tr.y, tr.w, tr.h, S(side_panel ? 6.0f : 9.0f), active ? kIce : Rgba{9, 32, 44, 110},
                        active ? kIce : kLineDim, std::max(1.0f, 1.1f * s));
        DrawTextCentered(cv, kOrbitron700, tab_px, tab_ls, tabs[std::size_t(i)].tab->title, tr.x + S(3), tr.y,
                         tr.w - S(6), tr.h, active ? kDarkText : kMute);
    }
    DrawShoulderGlyph(cv, l.r1_btn, prompt_style, true, side_panel ? s * 0.85f : s);

    const int row_px = std::max(10, int(std::round(S(side_panel ? 16.0f : 18.5f))));
    const int val_px = std::max(8, int(std::round(S(side_panel ? 11.5f : 13.5f))));
    const float row_ls = S(side_panel ? 0.8f : 1.2f);
    const float val_ls = S(side_panel ? 0.6f : 1.0f);
    const int end_r = std::min(row_count, st.scroll + l.visible);
    for (int r = st.scroll; r < end_r; ++r) {
        const CatalogRow& row = *cur_tab.rows[std::size_t(r)];
        const float ry = l.rows_area.y + float(r - st.scroll) * l.row_h;
        const bool selected = (r == st.sel);
        const bool waiting = (r == st.binding);

        if (selected) {
            cv.FillRectGradH(int(l.rows_area.x), int(ry), int(l.rows_area.w), int(l.row_h) - bdr, {63, 180, 255, 92},
                             {63, 180, 255, 10});
            const int bar_pad = std::max(2, int(std::round(S(2))));
            cv.FillRect(int(l.rows_area.x), int(ry) + bar_pad, std::max(2, int(std::round(S(3)))),
                        std::max(1, int(l.row_h) - bar_pad * 2 - bdr), kIce);
        }
        cv.FillRect(int(l.rows_area.x), int(ry + l.row_h) - bdr, int(l.rows_area.w), bdr, {63, 180, 255, 34});

        const std::string lbl = ToUpper(row.label);
        const float lbl_x = l.rows_area.x + S(side_panel ? 10.0f : 14.0f);
        const float lbl_max = l.val_x - lbl_x - S(side_panel ? 18.0f : 24.0f);
        const std::string shown_lbl = TruncateText(kRajdhani600, row_px, row_ls, lbl, lbl_max);
        DrawTextCenteredV(cv, kRajdhani600, row_px, row_ls, shown_lbl, lbl_x, ry, l.row_h,
                          selected ? kWhite : kRowText);

        if (IsSettingModified(row, launcher_mode)) {
            const float lw = MeasureText(kRajdhani600, row_px, row_ls, shown_lbl);
            const int dot = std::max(4, int(std::round(S(5.5f))));
            cv.FillRect(int(lbl_x + lw + S(8)), int(ry + (l.row_h - float(dot)) * 0.5f), dot, dot, kAmber);
        }

        const std::string cur_v = CurrentSettingValue(row, launcher_mode);
        const float cy = ry + l.row_h * 0.5f;
        const float arrow_s = side_panel ? s * 0.85f : s;
        if (row.kind == SettingKind::kKey) {
            const std::string txt = waiting ? "PRESS A KEY" : ToUpper(DisplaySettingLabel(row, cur_v));
            const Rgba vcol = waiting ? kAmber : (txt == "NONE" ? kMute : kWhite);
            DrawTextCentered(cv, kOrbitron700, val_px, val_ls, txt, l.val_x + l.arrow_w, ry,
                             l.val_w - 2.0f * l.arrow_w, l.row_h, vcol);
        } else if (row.kind == SettingKind::kSlider) {
            DrawAmberArrow(cv, l.val_x + l.arrow_w * 0.5f, cy, arrow_s, false, selected);
            DrawAmberArrow(cv, l.val_x + l.val_w - l.arrow_w * 0.5f, cy, arrow_s, true, selected);

            const float tw = l.slider_x1 - l.slider_x0;
            const float th = std::max(6.0f, S(side_panel ? 10.0f : 11.0f));
            const float ty = cy - th * 0.5f;
            cv.FillRect(int(l.slider_x0), int(ty), int(tw), int(th), kWell);
            cv.StrokeRect(int(l.slider_x0), int(ty), int(tw), int(th), selected ? kIce : kLine, bdr);

            const int iv = std::atoi(cur_v.c_str());
            const float frac = std::clamp(float(iv - row.min_val) / float(std::max(1, row.max_val - row.min_val)),
                                          0.0f, 1.0f);
            const int spad = std::max(2, int(std::round(S(2))));
            const int fill_w = int(std::round((tw - float(spad * 2)) * frac));
            if (fill_w > 0) {
                cv.FillRect(int(l.slider_x0) + spad, int(ty) + spad, fill_w, std::max(1, int(th) - spad * 2),
                            selected ? kIce : kCyan);
            }
            const std::string vtxt = DisplaySettingLabel(row, cur_v);
            const float tx0 = l.slider_x1 + S(6);
            const float tx_w = (l.val_x + l.val_w - l.arrow_w) - tx0;
            DrawTextCentered(cv, kOrbitron700, val_px, S(side_panel ? 0.5f : 0.8f), vtxt, tx0, ry, tx_w, l.row_h,
                             kWhite);
        } else {
            DrawAmberArrow(cv, l.val_x + l.arrow_w * 0.5f, cy, arrow_s, false, selected);
            DrawAmberArrow(cv, l.val_x + l.val_w - l.arrow_w * 0.5f, cy, arrow_s, true, selected);
            const std::string vtxt = ToUpper(DisplaySettingLabel(row, cur_v));
            DrawTextCentered(cv, kOrbitron700, val_px, val_ls, vtxt, l.val_x + l.arrow_w + S(2), ry,
                             l.val_w - 2.0f * l.arrow_w - S(4), l.row_h, selected ? kWhite : kText);
        }
    }

    if (row_count > l.visible) {
        const float sb_x = l.rows_area.x + l.rows_area.w + S(5);
        const float sb_y = l.rows_area.y + S(2);
        const float sb_h = l.rows_area.h - S(4);
        const int sb_w = std::max(3, int(std::round(S(4))));
        cv.FillRect(int(sb_x), int(sb_y), sb_w, int(sb_h), {63, 180, 255, 36});
        const float thumb_h = std::max(S(26), sb_h * float(l.visible) / float(row_count));
        const float thumb_y =
            sb_y + (sb_h - thumb_h) * float(st.scroll) / float(std::max(1, row_count - l.visible));
        cv.FillRect(int(sb_x), int(thumb_y), sb_w, int(thumb_h), kLine);
    }

    const bool reset_sel = (st.sel == row_count);
    cv.DrawSlantBox(l.reset_btn.x, l.reset_btn.y, l.reset_btn.w, l.reset_btn.h, S(side_panel ? 8.0f : 10.0f),
                    reset_sel ? Rgba{63, 180, 255, 145} : Rgba{44, 159, 196, 78}, reset_sel ? kAmber : kLine,
                    std::max(1.0f, (reset_sel ? 2.0f : 1.1f) * s));
    DrawTextCentered(cv, kOrbitron700, std::max(8, int(std::round(S(side_panel ? 11.5f : 13.5f)))),
                     S(side_panel ? 1.2f : 1.6f), "RESET TAB", l.reset_btn.x, l.reset_btn.y, l.reset_btn.w,
                     l.reset_btn.h, reset_sel ? kWhite : kText);

    const CatalogRow* sel_row = (st.sel < row_count) ? cur_tab.rows[std::size_t(st.sel)] : nullptr;

    if (side_panel) {
        // Subtle live-preview caption on bottom-left of main panel beside RESET TAB.
        const int cap_px = std::max(9, int(std::round(S(13.0f))));
        DrawTextCenteredV(cv, kRajdhani600, cap_px, S(0.8f), "CHANGES APPLY LIVE ON SCREEN", l.rows_area.x + S(4),
                          l.reset_btn.y, l.reset_btn.h, kMute, l.reset_btn.x - l.rows_area.x - S(16));

        // Bottom info / description / flash chamfered panel.
        const bool flash_active = !st.flash.empty() && st.tick <= st.flash_until;
        const Rgba info_border = (flash_active && st.flash_bad) ? kMars : (flash_active ? kAmber : kLine);
        cv.DrawChamferPanel(l.prev_panel.x, l.prev_panel.y, l.prev_panel.w, l.prev_panel.h, S(12), kPanelBg,
                            info_border, true, s);

        const float px0 = l.prev_panel.x + S(14);
        const float pw_inner = l.prev_panel.w - S(28);
        const float top_y = l.prev_panel.y + 10.0f * sy;
        const float top_h = 24.0f * sy;
        const int ptab_px = std::max(9, int(std::round(S(12.5f))));

        std::string def_txt;
        if (sel_row) {
            def_txt = "DEFAULT: " + ToUpper(DisplaySettingLabel(*sel_row, sel_row->def_val));
        }
        const int def_px = std::max(8, int(std::round(S(11.0f))));
        const float def_w = def_txt.empty() ? 0.0f : MeasureText(kOrbitron700, def_px, S(0.6f), def_txt);
        const float pill_max_w =
            def_txt.empty() ? pw_inner : std::max(S(100), pw_inner - def_w - S(14));

        const std::string pill_raw =
            flash_active ? (st.flash_bad ? "NOTICE" : "UPDATED")
                         : ToUpper(sel_row ? sel_row->label : std::string("RESET ") + cur_tab.tab->title);
        const std::string pill_shown = TruncateText(kRajdhani700, ptab_px, S(1.6f), pill_raw, pill_max_w - S(28));
        const float pill_w =
            std::min(pill_max_w, MeasureText(kRajdhani700, ptab_px, S(1.6f), pill_shown) + S(32));
        const Rgba pill_fill =
            flash_active ? (st.flash_bad ? Rgba{196, 68, 44, 110} : Rgba{255, 190, 60, 88}) : Rgba{44, 159, 196, 95};
        cv.DrawRightSlantBox(px0, top_y, pill_w, top_h, S(11), pill_fill, WithAlpha(pill_fill, 64), info_border,
                             std::max(1.0f, 1.0f * s));
        DrawTextCenteredV(cv, kRajdhani700, ptab_px, S(1.6f), pill_shown, px0 + S(10), top_y, top_h, kWhite);

        if (!def_txt.empty()) {
            const float dx = px0 + pw_inner - def_w;
            DrawTextCenteredV(cv, kOrbitron700, def_px, S(0.6f), def_txt, dx, top_y, top_h, kMute);
        }

        const float body_y = top_y + top_h + 8.0f * sy;
        const float body_h = std::max(24.0f, l.prev_panel.y + l.prev_panel.h - body_y - 10.0f * sy);
        const int note_px = std::max(10, int(std::round(S(14.5f))));
        const float note_lh = 18.5f * sy;
        if (flash_active) {
            DrawTextWrapped(cv, kRajdhani600, note_px, note_lh, st.flash, px0, body_y, pw_inner, body_h,
                            st.flash_bad ? Rgba{255, 211, 192, 255} : kAmber);
        } else if (sel_row && st.binding >= 0 && st.binding == st.sel) {
            const std::string bind_msg = std::string("Press the new key for ") + sel_row->label + ". Esc cancels.";
            DrawTextWrapped(cv, kRajdhani600, note_px, note_lh, bind_msg, px0, body_y, pw_inner, body_h, kAmber);
        } else if (sel_row) {
            DrawTextWrapped(cv, kRajdhani600, note_px, note_lh, sel_row->help, px0, body_y, pw_inner, body_h,
                            kNoteText);
        } else {
            const std::string msg = std::string("RESET TAB puts every ") + ToLower(cur_tab.tab->title) +
                                    " setting back to its default value.";
            DrawTextWrapped(cv, kRajdhani600, note_px, note_lh, msg, px0, body_y, pw_inner, body_h, kNoteText);
        }

        const std::vector<RectF> hint_rects = DrawFooterHints(
            cv, l.foot, prompt_style,
            {{HintAction::kDefault, "DEFAULT"}, {HintAction::kSelect, "SELECT"}, {HintAction::kBack, "BACK"}},
            s * 0.88f);
        const std::string foot_left = ps2host::OnPhone() ? "L3+R3 CLOSES" : "F9 CLOSES";
        const int foot_px = std::max(9, int(std::round(S(12.5f))));
        const float left_max_w =
            hint_rects.empty() ? S(140) : std::max(0.0f, hint_rects.front().x - l.foot.x - S(12));
        if (left_max_w >= S(56)) {
            DrawTextCenteredV(cv, kOrbitron700, foot_px, S(0.8f), foot_left, l.foot.x, l.foot.y, l.foot.h, kMute,
                              left_max_w);
        }
        return;
    }

    // Right Spec / Preview chamfered panel (full-screen launcher SYSTEM mode).
    cv.DrawChamferPanel(l.prev_panel.x, l.prev_panel.y, l.prev_panel.w, l.prev_panel.h, S(16), kPanelBg, kLine, true, s);

    const float px0 = l.prev_panel.x + S(18);
    const float pw_inner = l.prev_panel.w - S(36);
    const int ptab_px = std::max(9, int(std::round(S(14))));
    const std::string ptab_text = ToUpper(sel_row ? sel_row->label : cur_tab.tab->title);
    const std::string ptab_shown = TruncateText(kRajdhani700, ptab_px, S(2.0f), ptab_text, pw_inner - S(36));
    const float ptab_w = std::min(pw_inner, MeasureText(kRajdhani700, ptab_px, S(2.0f), ptab_shown) + S(40));
    cv.DrawRightSlantBox(px0, l.prev_panel.y + S(16), ptab_w, S(26), S(13), {44, 159, 196, 95}, {44, 159, 196, 70},
                         kLine, std::max(1.0f, 1.1f * s));
    DrawTextCenteredV(cv, kRajdhani700, ptab_px, S(2.0f), ptab_shown, px0 + S(12), l.prev_panel.y + S(16), S(26),
                      kWhite);

    float py = l.prev_panel.y + S(54);
    const int note_px = std::max(10, int(std::round(S(15.5f))));
    const float note_lh = S(21);

    if (sel_row) {
        const std::string cur_v = CurrentSettingValue(*sel_row, launcher_mode);
        const std::string cur_lbl = DisplaySettingLabel(*sel_row, cur_v);
        const std::string def_lbl = DisplaySettingLabel(*sel_row, sel_row->def_val);

        if (std::strcmp(sel_row->key, "aspect") == 0) {
            DrawAspectMini(cv, px0, py, pw_inner, S(148), cur_v, cur_lbl, s);
            py += S(162);
        }

        const float spec_y = l.prev_panel.y + l.prev_panel.h - S(132);
        const float max_note_h = std::max(S(42), spec_y - py - S(12));
        DrawTextWrapped(cv, kRajdhani600, note_px, note_lh, sel_row->help, px0, py, pw_inner, max_note_h, kNoteText);

        const int pv_lbl_px = std::max(9, int(std::round(S(12.5f))));
        const int pv_val_px = std::max(9, int(std::round(S(12.5f))));
        auto draw_pv = [&](float y, const char* k_lbl, const std::string& v_lbl, Rgba vc) {
            cv.FillRect(int(px0), int(y), int(pw_inner), bdr, {63, 180, 255, 42});
            DrawTextCenteredV(cv, kRajdhani600, pv_lbl_px, S(2.2f), k_lbl, px0, y + S(2), S(28), kMute);
            const std::string up = ToUpper(v_lbl);
            const std::string tr = TruncateText(kOrbitron700, pv_val_px, S(0.8f), up, pw_inner * 0.65f);
            const float vw = MeasureText(kOrbitron700, pv_val_px, S(0.8f), tr);
            DrawTextCenteredV(cv, kOrbitron700, pv_val_px, S(0.8f), tr, px0 + pw_inner - vw, y + S(2), S(28), vc);
        };
        const std::string now_str = (st.binding >= 0 && st.binding == st.sel) ? "PRESS A KEY" : cur_lbl;
        draw_pv(spec_y, "NOW", now_str, (st.binding >= 0 && st.binding == st.sel) ? kAmber : kWhite);
        draw_pv(spec_y + S(32), "DEFAULT", def_lbl, kText);
        cv.FillRect(int(px0), int(spec_y + S(64)), int(pw_inner), bdr, {63, 180, 255, 42});

        if (sel_row->kind == SettingKind::kKey) {
            DrawTextWrapped(cv, kRajdhani600, std::max(9, int(std::round(S(14)))), S(18),
                            "Press Enter or click the row, then the new key. Esc cancels.", px0, spec_y + S(74),
                            pw_inner, S(46), kMute);
        }
    } else {
        const std::string msg = std::string("RESET TAB puts every ") + ToLower(cur_tab.tab->title) +
                                " setting back to its default value.";
        DrawTextWrapped(cv, kRajdhani600, note_px, note_lh, msg, px0, py + S(4), pw_inner, S(200), kNoteText);
    }

    bool band_bad = false;
    const std::string band_txt = BandMessageFor(st, &cur_tab, sel_row, &band_bad);
    DrawBand(cv, l.band, band_txt, band_bad, s);

    std::string sp = ps2host::SettingsPath();
    if (sp.empty()) sp = "pc_settings.ini";
    if (sp.size() > 58) sp = "..." + sp.substr(sp.size() - 55);
    const std::string foot_left = "Saved to " + sp;
    const int foot_px = std::max(10, int(std::round(S(15))));
    const std::vector<RectF> hint_rects = DrawFooterHints(
        cv, l.foot, prompt_style,
        {{HintAction::kDefault, "DEFAULT"}, {HintAction::kSelect, "SELECT"}, {HintAction::kBack, "BACK"}}, s);
    const float left_max_w =
        hint_rects.empty() ? S(660) : std::max(S(120), hint_rects.front().x - l.foot.x - S(20));
    DrawTextCenteredV(cv, kRajdhani600, foot_px, S(0.6f), foot_left, l.foot.x, l.foot.y, l.foot.h, kMute, left_max_w);
}

static void SwitchSettingsTab(SettingsScreenState& st, const std::vector<ActiveTab>& tabs, int step,
                              bool launcher_mode) {
    if (tabs.empty()) return;
    const int n = int(tabs.size());
    const int next = ((st.tab + step) % n + n) % n;
    if (launcher_mode && next != st.tab) PlayLauncherSfx(LauncherSfxCue::kTab);
    st.tab = next;
    st.sel = 0;
    st.scroll = 0;
    st.binding = -1;
    st.sliding = false;
    st.sliding_row = -1;
}

static void StepSettingsRow(SettingsScreenState& st, const ActiveTab& cur, int step, bool launcher_mode) {
    const int row_count = int(cur.rows.size());
    if (st.sel < 0 || st.sel >= row_count) return;
    const CatalogRow& row = *cur.rows[std::size_t(st.sel)];
    if (row.kind == SettingKind::kKey) {
        st.binding = st.sel;
        st.binding_armed = false;
        st.binding_until = st.tick + 6 * 60;
        if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kConfirm);
        return;
    }
    if (row.kind == SettingKind::kSlider) {
        const int cur_i = std::atoi(CurrentSettingValue(row, launcher_mode).c_str());
        const int snapped =
            row.min_val + int(std::lround(float(cur_i + step * row.step_val - row.min_val) / float(row.step_val))) *
                              row.step_val;
        const int next = std::clamp(snapped, row.min_val, row.max_val);
        if (next != cur_i) {
            ApplySetting(row, std::to_string(next), launcher_mode);
            if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kStep);
        }
        return;
    }
    if (row.kind == SettingKind::kChoice && row.value_count > 0) {
        const std::string now = CurrentSettingValue(row, launcher_mode);
        int at = 0;
        for (int i = 0; i < row.value_count; ++i) {
            if (now == row.values[i]) {
                at = i;
                break;
            }
        }
        const int next = ((at + step) % row.value_count + row.value_count) % row.value_count;
        ApplySetting(row, row.values[next], launcher_mode);
        if (launcher_mode && row.value_count > 1) PlayLauncherSfx(LauncherSfxCue::kStep);
    }
}

static void ResetSettingsTab(SettingsScreenState& st, const ActiveTab& cur, bool launcher_mode) {
    for (const CatalogRow* r : cur.rows) ResetSetting(*r, launcher_mode);
    FlashState(st, std::string(cur.tab->title) + " settings are back to their defaults.");
    if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kConfirm);
    std::fprintf(stderr, "[settings] reset tab %s\n", cur.tab->title);
}

static void ResetSettingsRow(SettingsScreenState& st, const ActiveTab& cur, bool launcher_mode) {
    if (st.sel < int(cur.rows.size())) {
        const CatalogRow& row = *cur.rows[std::size_t(st.sel)];
        ResetSetting(row, launcher_mode);
        FlashState(st, std::string(row.label) + " reset to default.");
        if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kConfirm);
    } else {
        ResetSettingsTab(st, cur, launcher_mode);
    }
}

static void AwaitSettingsKeyBinding(SettingsScreenState& st, const ActiveTab& cur, bool cancel, bool launcher_mode) {
    if (st.binding < 0 || st.binding >= int(cur.rows.size())) {
        st.binding = -1;
        return;
    }
    const CatalogRow& row = *cur.rows[std::size_t(st.binding)];
    if (cancel || st.tick > st.binding_until) {
        st.binding = -1;
        if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kBack);
        return;
    }
    if (!(ps2host::WindowFocused() || ps2host::KeysScripted())) return;
    if (!st.binding_armed) {
        st.binding_armed = !ps2host::bindings::AnyKeyDown();
        return;
    }
    if (ps2host::HostKeyDown(VK_ESCAPE)) {
        st.binding = -1;
        if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kBack);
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
            FlashState(st, std::string(row.label) + " bound to " + (kname ? kname : "KEY") + ".");
            std::fprintf(stderr, "[settings] %s = %s\n", row.key, kname ? kname : "?");
        }
        st.binding = -1;
        if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kConfirm);
        return;
    }
}

bool HandleSettingsInput(SettingsScreenState& st, bool launcher_mode, const std::array<bool, kNavInputs>& edge,
                         const std::array<bool, kNavInputs>& repeated, bool has_mouse, float mx, float my, u32 m_held,
                         u32 m_pressed, float m_wheel, bool m_moved, int stage_w, int stage_h) {
    const std::vector<ActiveTab> tabs = BuildSettingsTabs(launcher_mode);
    if (tabs.empty()) {
        if (edge[kBack]) {
            if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kBack);
            return true;
        }
        return false;
    }
    st.tab = std::clamp(st.tab, 0, int(tabs.size()) - 1);
    const ActiveTab& cur = tabs[std::size_t(st.tab)];
    const int row_count = int(cur.rows.size());

    if (st.binding >= 0) {
        if (has_mouse && (m_pressed & 4u)) {
            AwaitSettingsKeyBinding(st, cur, true, launcher_mode);
            return false;
        }
        AwaitSettingsKeyBinding(st, cur, false, launcher_mode);
        return false;
    }

    if (edge[kBack]) {
        if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kBack);
        return true;
    }

    const int nav_count = row_count + 1;
    if (nav_count > 1 && repeated[kUp]) {
        st.sel = (st.sel + nav_count - 1) % nav_count;
        if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kMove);
    }
    if (nav_count > 1 && repeated[kDown]) {
        st.sel = (st.sel + 1) % nav_count;
        if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kMove);
    }
    if (repeated[kLeft]) StepSettingsRow(st, cur, -1, launcher_mode);
    if (repeated[kRight]) StepSettingsRow(st, cur, +1, launcher_mode);
    if (edge[kAccept]) {
        if (st.sel >= row_count) ResetSettingsTab(st, cur, launcher_mode);
        else StepSettingsRow(st, cur, +1, launcher_mode);
    }
    if (edge[kDefault]) ResetSettingsRow(st, cur, launcher_mode);
    if (edge[kTabBefore]) SwitchSettingsTab(st, tabs, -1, launcher_mode);
    if (edge[kTabAfter]) SwitchSettingsTab(st, tabs, +1, launcher_mode);

    if (!has_mouse) return false;
    if (m_pressed != 0 || m_wheel != 0.0f) NotifyKeyboardMouseActivity();
    if (m_pressed & 4u) {
        if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kBack);
        return true;
    }

    const SettingsLayout l = ComputeSettingsLayout(stage_w, stage_h, tabs, CurrentPromptStyle(), !launcher_mode);

    auto apply_slider_at_x = [&](int row_idx) {
        if (row_idx < 0 || row_idx >= row_count) return;
        const CatalogRow& r = *cur.rows[std::size_t(row_idx)];
        if (r.kind != SettingKind::kSlider) return;
        const float frac = std::clamp((mx - l.slider_x0) / std::max(1.0f, l.slider_x1 - l.slider_x0), 0.0f, 1.0f);
        const float raw = float(r.min_val) + frac * float(r.max_val - r.min_val);
        const int snapped =
            r.min_val + int(std::lround((raw - float(r.min_val)) / float(r.step_val))) * r.step_val;
        const int next = std::clamp(snapped, r.min_val, r.max_val);
        if (std::to_string(next) != CurrentSettingValue(r, launcher_mode)) {
            ApplySetting(r, std::to_string(next), launcher_mode);
            if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kStep);
        }
    };

    if (st.sliding) {
        st.sliding = (m_held & 1u) != 0;
        if (st.sliding) {
            apply_slider_at_x(st.sliding_row);
            return false;
        }
        st.sliding_row = -1;
    }

    if (m_wheel != 0.0f && row_count > l.visible) {
        const int prev_sel = st.sel;
        st.scroll = std::clamp(st.scroll - int(std::lround(m_wheel)), 0, std::max(0, row_count - l.visible));
        if (st.sel < row_count) {
            st.sel = std::clamp(st.sel, st.scroll, std::min(row_count - 1, st.scroll + l.visible - 1));
        }
        if (launcher_mode && st.sel != prev_sel) PlayLauncherSfx(LauncherSfxCue::kMove);
    }

    if (mx < 0 || my < 0 || mx >= float(l.w) || my >= float(l.h)) return false;

    const bool clicked = (m_pressed & 1u) != 0;
    if (clicked) {
        if (l.l1_btn.Contains(mx, my)) {
            SwitchSettingsTab(st, tabs, -1, launcher_mode);
            return false;
        }
        if (l.r1_btn.Contains(mx, my)) {
            SwitchSettingsTab(st, tabs, +1, launcher_mode);
            return false;
        }
        for (int i = 0; i < int(l.tab_rects.size()); ++i) {
            if (l.tab_rects[std::size_t(i)].Contains(mx, my)) {
                if (i != st.tab) {
                    st.tab = i;
                    st.sel = 0;
                    st.scroll = 0;
                    if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kTab);
                }
                return false;
            }
        }
        if (l.hint_back.Contains(mx, my)) {
            if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kBack);
            return true;
        }
        if (l.hint_default.Contains(mx, my)) {
            ResetSettingsRow(st, cur, launcher_mode);
            return false;
        }
    }

    if (l.reset_btn.Contains(mx, my)) {
        if (m_moved && !clicked && st.sel != row_count) {
            st.sel = row_count;
            if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kMove);
        }
        if (clicked) {
            st.sel = row_count;
            ResetSettingsTab(st, cur, launcher_mode);
        }
        return false;
    }

    if (l.rows_area.Contains(mx, my)) {
        const int r = st.scroll + int((my - l.rows_area.y) / l.row_h);
        if (r >= 0 && r < row_count && r < st.scroll + l.visible) {
            if (m_moved && !clicked && st.sel != r) {
                st.sel = r;
                if (launcher_mode) PlayLauncherSfx(LauncherSfxCue::kMove);
            }
            if (clicked) {
                st.sel = r;
                const CatalogRow& row = *cur.rows[std::size_t(r)];
                if (row.kind == SettingKind::kKey) {
                    StepSettingsRow(st, cur, +1, launcher_mode);
                } else if (row.kind == SettingKind::kSlider && mx >= l.slider_x0 - 6.0f * l.s &&
                           mx <= l.slider_x1 + 6.0f * l.s) {
                    st.sliding = true;
                    st.sliding_row = r;
                    apply_slider_at_x(r);
                } else if (mx >= l.val_x && mx < l.val_x + l.arrow_w + 6.0f * l.s) {
                    StepSettingsRow(st, cur, -1, launcher_mode);
                } else {
                    StepSettingsRow(st, cur, +1, launcher_mode);
                }
            }
        }
    }
    return false;
}

}  // namespace ui

// ------------------------------------------------------------------ In-Game F9 Settings Panel

namespace {

struct InGamePanelState {
    bool open = false;
    bool releasing = false;
    ui::SettingsScreenState ui;
    std::string last_draw_key;
};

InGamePanelState g_st;

void ComputePanelStage(int ww, int wh, int* out_w, int* out_h) {
    // Full-height left-docked side panel (~42% width on 16:9, capped at 45% of
    // window width and 0.75 of window height) so the live game remains clearly
    // visible on the right for real-time comparison.
    const int h = std::max(240, wh);
    const int ideal_w = int(std::round(float(h) * 0.75f));
    const int max_side_w = int(std::round(float(ww) * 0.45f));
    const int min_w = std::min(std::max(1, ww), 320);
    *out_w = std::clamp(std::min(ideal_w, max_side_w), min_w, std::max(min_w, ww));
    *out_h = h;
}

bool RenderSidePanelExact(int pw, int ph, std::vector<u32>* out_pixels) {
    if (!out_pixels || pw < 240 || ph < 240) return false;
    *out_pixels = ui::GetSidePanelBackdrop(pw, ph);
    ui::Canvas cv{pw, ph, out_pixels};
    ui::RenderSettingsOnCanvas(cv, g_st.ui, false);
    return true;
}

bool RenderInGamePanel(int window_w, int window_h, std::vector<u32>* out_pixels, int* out_w = nullptr,
                       int* out_h = nullptr) {
    int pw = 540, ph = 720;
    ComputePanelStage(window_w, window_h, &pw, &ph);
    if (out_w) *out_w = pw;
    if (out_h) *out_h = ph;
    return RenderSidePanelExact(pw, ph, out_pixels);
}

void DrawIfNeeded(bool force = false) {
    u32 ww = 1280, wh = 720;
    ps2host::WindowPixelSize(&ww, &wh);
    const std::vector<ui::ActiveTab> tabs = ui::BuildSettingsTabs(false);
    if (tabs.empty()) return;
    g_st.ui.tab = std::clamp(g_st.ui.tab, 0, int(tabs.size()) - 1);
    const ui::ActiveTab& cur = tabs[std::size_t(g_st.ui.tab)];

    const bool flash_active = !g_st.ui.flash.empty() && g_st.ui.tick <= g_st.ui.flash_until;
    std::string key = std::to_string(g_st.ui.tab) + "/" + std::to_string(g_st.ui.sel) + "/" +
                      std::to_string(g_st.ui.scroll) + "/" + std::to_string(g_st.ui.binding) + "/" +
                      std::to_string(int(CurrentPromptStyle())) + "/" +
                      std::to_string(ac2::HighFpsMenuPaused() ? 1 : 0) + "/" +
                      std::to_string(ww) + "x" + std::to_string(wh) + "/" + (flash_active ? g_st.ui.flash : "");
    for (const ui::CatalogRow* r : cur.rows) key += "|" + ui::CurrentSettingValue(*r, false);
    if (!force && key == g_st.last_draw_key) return;
    g_st.last_draw_key = key;

    std::vector<u32> pixels;
    int pw = 0, ph = 0;
    if (!RenderInGamePanel(int(ww), int(wh), &pixels, &pw, &ph)) return;

    static const char* dump = std::getenv("PS2HOST_PANEL_DUMP");
    if (dump) {
        static int n = 0;
        char path[512];
        std::snprintf(path, sizeof path, "%s/panel_%03d.bmp", dump, n++);
        if (std::FILE* f = std::fopen(path, "wb")) {
            const u32 w = u32(pw), h = u32(ph), bytes = w * h * 4;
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
    ps2host::SetWindowPanel(std::move(pixels), u32(pw), u32(ph), ps2host::WindowPanelAlign::kLeftDock);
}

void ClosePanel() {
    g_st.open = false;
    g_st.ui.binding = -1;
    g_st.ui.sliding = false;
    g_st.ui.sliding_row = -1;
    g_st.last_draw_key.clear();
    ps2host::SetWindowPanel({}, 0, 0);
}

void OpenPanel() {
    if (g_st.open) return;
    ReleaseMouseCapture();
    g_st.open = true;
    g_st.ui.binding = -1;
    g_st.ui.sliding = false;
    g_st.ui.sliding_row = -1;
    g_st.ui.flash.clear();
    g_st.last_draw_key.clear();
    std::fprintf(stderr, "[settings] open\n");
    DrawIfNeeded(true);
}

bool SettingsPanelOpen() { return g_st.open || g_st.releasing; }

void UpdateSettingsPanel() {
    ++g_st.ui.tick;
    static std::array<bool, ui::kNavInputs> before{};
    static std::array<std::chrono::steady_clock::time_point, ui::kNavInputs> next_repeat{};
    const auto now_tp = std::chrono::steady_clock::now();
    const std::array<bool, ui::kNavInputs> now = ui::ReadNavInputs();
    const bool was_open = g_st.open;

    std::array<bool, ui::kNavInputs> edge{};
    std::array<bool, ui::kNavInputs> repeated{};
    for (int i = 0; i < ui::kNavInputs; ++i) {
        edge[i] = now[i] && !before[i];
        if (now[i]) {
            if (!before[i]) {
                next_repeat[i] = now_tp + std::chrono::milliseconds(340);
                repeated[i] = true;
            } else if (now_tp >= next_repeat[i]) {
                next_repeat[i] = now_tp + std::chrono::milliseconds(95);
                repeated[i] = true;
            }
        }
    }

    if (edge[ui::kToggle]) {
        if (g_st.open) ClosePanel();
        else OpenPanel();
    } else if (g_st.open) {
        ps2host::PanelMouseState m;
        u32 ww = 1280, wh = 720;
        const bool has_win = ps2host::WindowPixelSize(&ww, &wh);
        int pw = 540, ph = 720;
        ComputePanelStage(int(ww), int(wh), &pw, &ph);
        const bool has_mouse = has_win && ps2host::TakePanelMouse(&m) && m.over;
        // Left-docked at (0, 0): window pixel coordinates map 1:1 into panel space.
        const float mx = m.px;
        const float my = m.py;
        if (ui::HandleSettingsInput(g_st.ui, false, edge, repeated, has_mouse, mx, my, m.held, m.pressed, m.wheel,
                                    m.moved, pw, ph)) {
            ClosePanel();
        }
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
    return RenderSidePanelExact(width, height, out_pixels);
}

int SettingsPanelTabCount() { return int(ui::BuildSettingsTabs(false).size()); }

std::string SettingsPanelTabTitle(int tab) {
    const auto tabs = ui::BuildSettingsTabs(false);
    if (tab < 0 || tab >= int(tabs.size())) return "";
    return tabs[std::size_t(tab)].tab->title;
}

void SettingsPanelSelectForTest(int tab, int row, bool binding, const std::string& flash, bool flash_bad) {
    const auto tabs = ui::BuildSettingsTabs(false);
    g_st.ui.tab = tabs.empty() ? 0 : std::clamp(tab, 0, int(tabs.size()) - 1);
    const int rc = tabs.empty() ? 0 : int(tabs[std::size_t(g_st.ui.tab)].rows.size());
    g_st.ui.sel = std::clamp(row, 0, rc);
    g_st.ui.scroll = 0;
    g_st.ui.binding = (binding && g_st.ui.sel < rc) ? g_st.ui.sel : -1;
    g_st.ui.flash = flash;
    g_st.ui.flash_bad = flash_bad;
    g_st.ui.flash_until = flash.empty() ? 0 : g_st.ui.tick + 1000;
}

}  // namespace ac2
