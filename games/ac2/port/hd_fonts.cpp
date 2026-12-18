/*
 * Armored Core 2 (Phobos): Built-in HD UI & HUD Font Package ("Phobos Type").
 *
 * Uses our original clean-room TrueType font family (Phobos UI Regular,
 * Phobos Display Bold, Phobos HUD Heavy) embedded via phobos_fonts.inc and
 * rasterized with stb_truetype into high-resolution RGBA8 texture overrides
 * (ps2host::texture_pack::SetOverride).
 */

#include "hd_fonts.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ps2host/gs.h"
#include "ps2host/host.h"
#include "ps2host/memory.h"
#include "ps2host/run.h"
#include "ps2host/settings.h"
#include "ps2host/texture_pack.h"

#include "stb_truetype.h"

extern void F_00234630(lifted::Context& c);
extern void F_002487C8(lifted::Context& c);

namespace ac2 {
namespace {

#include "phobos_fonts.inc"

// ------------------------------------------------------------------ constants & hashes

constexpr u64 kMenuAtlasTexHash = 0x0e2c555095d413d0ull;
constexpr u64 kMenuAtlasClutHash = 0xddb7a31029fc4f67ull;
constexpr u64 kHudClutHash = 0x1b7e9c4cf0031c24ull;
constexpr u64 kHudSheet1TexHash = 0x16d76c889260a345ull;
constexpr u64 kHudSheet4TexHash = 0x722c11bc0edd2e61ull;
constexpr u64 kMsgClutHash = 0x7ff06e49ed18af66ull;
constexpr u64 kMenuDynClutHash = 0x4ae8e18aabfa95acull;

constexpr u32 kAddrMenuDynText1 = 0x00234630u;
constexpr u32 kAddrMenuDynText2 = 0x002487C8u;
constexpr u32 kMenuArchivePtrAddr = 0x003F8040u;
constexpr u32 kMsgFontClutAddr = 0x01CB7B00u;
constexpr u32 kMsgFontDataAddr = 0x01CB7B40u;

/* Returns the active internal resolution multiplier (1 = original 640x448/224,
   2 = 2x, 3 = 3x, 4 = 4x/5x/6x/display). Used to match texture rasterization scale
   so gs.frag always stays on its supersampled 2D UI path (major <= 4.5). */
int ActiveResScale() {
    const std::string res = ps2host::Setting("resolution", "original");
    if (res == "original" || res == "1x") return 1;
    if (res == "2x") return 2;
    if (res == "3x") return 3;
    return 4;  // 4x, 5x, 6x, display
}

int FontScaleForRes(int res_scale) {
    return std::max(2, res_scale);  // 2x at 1x/2x, 3x at 3x, 4x at 4x+
}

enum class PhobosFont : int { kUi = 0, kDisplay = 1, kHud = 2, kCount = 3 };

struct FontPack {
    stbtt_fontinfo info[int(PhobosFont::kCount)]{};
    bool loaded = false;

    void EnsureLoaded() {
        if (loaded) return;
        const unsigned char* blobs[int(PhobosFont::kCount)] = {
            kFontPhobosUi,
            kFontPhobosDisplay,
            kFontPhobosHud,
        };
        for (int i = 0; i < int(PhobosFont::kCount); ++i) {
            stbtt_InitFont(&info[i], blobs[i], stbtt_GetFontOffsetForIndex(blobs[i], 0));
        }
        loaded = true;
    }

    const stbtt_fontinfo& Get(PhobosFont f) {
        EnsureLoaded();
        return info[int(f)];
    }
};

FontPack& Pack() {
    static FontPack pack;
    return pack;
}

// ------------------------------------------------------------------ RGBA8 canvas (GS alpha 0x00..0x80)

constexpr u32 PackRgba(u8 r, u8 g, u8 b, u8 a) {
    return u32(r) | (u32(g) << 8) | (u32(b) << 16) | (u32(a) << 24);
}

struct AtlasCanvas {
    int w = 0;
    int h = 0;
    std::vector<u32> px;

    AtlasCanvas(int width, int height, u32 fill = 0u) : w(width), h(height), px(std::size_t(width) * height, fill) {}

    void Set(int x, int y, u32 c) {
        if (x >= 0 && y >= 0 && x < w && y < h) px[std::size_t(y) * w + x] = c;
    }

    u32 Get(int x, int y) const {
        if (x < 0 || y < 0 || x >= w || y >= h) return 0u;
        return px[std::size_t(y) * w + x];
    }

    void FillRect(int x0, int y0, int x1, int y1, u32 c) {
        x0 = std::max(0, x0);
        y0 = std::max(0, y0);
        x1 = std::min(w, x1);
        y1 = std::min(h, y1);
        for (int y = y0; y < y1; ++y) {
            std::fill_n(px.data() + std::size_t(y) * w + x0, x1 - x0, c);
        }
    }

    void FillRectF(float x0, float y0, float x1, float y1, u32 c) {
        FillRect(int(std::lround(x0)), int(std::lround(y0)), int(std::lround(x1)), int(std::lround(y1)), c);
    }

    void FillTriangle(float x0, float y0, float x1, float y1, float x2, float y2, u32 c) {
        const int bx0 = std::max(0, int(std::floor(std::min({x0, x1, x2}))));
        const int by0 = std::max(0, int(std::floor(std::min({y0, y1, y2}))));
        const int bx1 = std::min(w - 1, int(std::ceil(std::max({x0, x1, x2}))));
        const int by1 = std::min(h - 1, int(std::ceil(std::max({y0, y1, y2}))));
        auto edge = [](float ax, float ay, float bx, float by, float cx, float cy) {
            return (cx - ax) * (by - ay) - (cy - ay) * (bx - ax);
        };
        const float area = edge(x0, y0, x1, y1, x2, y2);
        if (std::fabs(area) < 1e-4f) return;
        const float sign = area > 0.0f ? 1.0f : -1.0f;
        for (int y = by0; y <= by1; ++y) {
            const float py = float(y) + 0.5f;
            for (int x = bx0; x <= bx1; ++x) {
                const float px_ = float(x) + 0.5f;
                if (edge(x0, y0, x1, y1, px_, py) * sign >= 0.0f &&
                    edge(x1, y1, x2, y2, px_, py) * sign >= 0.0f &&
                    edge(x2, y2, x0, y0, px_, py) * sign >= 0.0f) {
                    px[std::size_t(y) * w + x] = c;
                }
            }
        }
    }

    void StrokeRect(int x0, int y0, int x1, int y1, int thick, u32 c) {
        FillRect(x0, y0, x1, y0 + thick, c);
        FillRect(x0, y1 - thick, x1, y1, c);
        FillRect(x0, y0, x0 + thick, y1, c);
        FillRect(x1 - thick, y0, x1, y1, c);
    }

    // Blends coverage [0..255] onto existing pixel using linear interpolation toward `fg` (RGB & A).
    void BlendMask(int x, int y, u8 cov, u8 fr, u8 fg, u8 fb, u8 fa) {
        if (cov == 0 || x < 0 || y < 0 || x >= w || y >= h) return;
        u32& dst = px[std::size_t(y) * w + x];
        if (cov == 255) {
            dst = PackRgba(fr, fg, fb, fa);
            return;
        }
        const u32 dr = dst & 0xFFu;
        const u32 dg = (dst >> 8) & 0xFFu;
        const u32 db = (dst >> 16) & 0xFFu;
        const u32 da = (dst >> 24) & 0xFFu;
        const u32 inv = 255u - u32(cov);
        const u8 rr = u8((dr * inv + u32(fr) * cov + 127u) / 255u);
        const u8 rg = u8((dg * inv + u32(fg) * cov + 127u) / 255u);
        const u8 rb = u8((db * inv + u32(fb) * cov + 127u) / 255u);
        const u8 ra = u8((da * inv + u32(fa) * cov + 127u) / 255u);
        dst = PackRgba(rr, rg, rb, ra);
    }

    // Additive-luminance glyph mode (used by menu_e2c5 & dynamic menu font where alpha is constant 0x80
    // and luminance encodes coverage: RGB = cov * max_lum / 255, A = 0x80).
    void BlendLum(int x, int y, u8 cov, u8 max_lum, u8 alpha) {
        if (cov == 0 || x < 0 || y < 0 || x >= w || y >= h) return;
        const u8 v = u8((u32(cov) * u32(max_lum) + 127u) / 255u);
        u32& dst = px[std::size_t(y) * w + x];
        const u8 cur = u8(dst & 0xFFu);
        const u8 out = std::max(cur, v);
        dst = PackRgba(out, out, out, alpha);
    }
};

// ------------------------------------------------------------------ stb_truetype glyph rasterizers

struct GlyphBmp {
    int w = 0, h = 0, xoff = 0, yoff = 0;
    std::vector<u8> alpha;
};

GlyphBmp RasterizeGlyph(PhobosFont font, int codepoint, float scale_x, float scale_y) {
    GlyphBmp out;
    const stbtt_fontinfo& fi = Pack().Get(font);
    const int gid = stbtt_FindGlyphIndex(&fi, codepoint);
    if (gid == 0) return out;
    int gw = 0, gh = 0, gx = 0, gy = 0;
    unsigned char* bmp = stbtt_GetGlyphBitmap(&fi, scale_x, scale_y, gid, &gw, &gh, &gx, &gy);
    if (bmp && gw > 0 && gh > 0) {
        out.w = gw;
        out.h = gh;
        out.xoff = gx;
        out.yoff = gy;
        out.alpha.assign(bmp, bmp + std::size_t(gw) * gh);
    }
    if (bmp) stbtt_FreeBitmap(bmp, nullptr);
    return out;
}

/* Fits a single glyph cleanly inside a target box [bx0..bx1, by0..by1] (in high-res
   canvas coordinates), preserving baseline alignment when `use_metrics` is true, or
   centering the exact ink bbox inside the target box when `use_metrics` is false. */
void DrawGlyphInBox(AtlasCanvas& cv, PhobosFont font, int cp, float bx0, float by0, float bx1, float by1,
                    float pad_x, float pad_y, bool lum_mode, u8 fr, u8 fg, u8 fb, u8 fa,
                    bool keep_aspect = false, bool cap_baseline = false) {
    const stbtt_fontinfo& fi = Pack().Get(font);
    const int gid = stbtt_FindGlyphIndex(&fi, cp);
    if (gid == 0) return;

    int ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;
    stbtt_GetGlyphBox(&fi, gid, &ix0, &iy0, &ix1, &iy1);
    const float gw_u = float(std::max(1, ix1 - ix0));
    const float gh_u = float(std::max(1, iy1 - iy0));

    const float avail_w = std::max(1.0f, (bx1 - bx0) - 2.0f * pad_x);
    const float avail_h = std::max(1.0f, (by1 - by0) - 2.0f * pad_y);

    // Our Phobos fonts all have capHeight = 720, baseline = 0, xHeight = 540, descender = -180.
    constexpr float kCapH = 720.0f;
    float sy = cap_baseline ? (avail_h / kCapH) : (avail_h / std::max(gh_u, kCapH * 0.85f));
    float sx = avail_w / gw_u;

    if (keep_aspect) {
        const float s = std::min(sx, sy);
        sx = s;
        sy = s;
    } else {
        // Clamp horizontal stretch so narrow glyphs (I, 1, !, :, .) never bloat to fill the whole cell!
        sx = std::min(sx, sy * 1.15f);
        // Slightly widen wide glyphs up to avail_w, but never clip past box!
        if (gw_u * sx > avail_w) sx = avail_w / gw_u;
        if (gh_u * sy > avail_h && !cap_baseline) sy = avail_h / gh_u;
    }

    const GlyphBmp g = RasterizeGlyph(font, cp, sx, sy);
    if (g.w <= 0 || g.h <= 0) return;

    const float cx = (bx0 + bx1) * 0.5f;
    const int draw_x = int(std::round(cx - float(g.w) * 0.5f));
    int draw_y = 0;
    if (cap_baseline) {
        // Place baseline at by1 - pad_y (yoff is negative from baseline to top of bitmap).
        const float baseline_y = by1 - pad_y;
        draw_y = int(std::round(baseline_y)) + g.yoff;
    } else {
        const float cy = (by0 + by1) * 0.5f;
        draw_y = int(std::round(cy - float(g.h) * 0.5f));
    }

    const int clip_x0 = int(std::floor(bx0));
    const int clip_y0 = int(std::floor(by0));
    const int clip_x1 = int(std::ceil(bx1));
    const int clip_y1 = int(std::ceil(by1));

    for (int row = 0; row < g.h; ++row) {
        const int dy = draw_y + row;
        if (dy < clip_y0 || dy >= clip_y1) continue;
        for (int col = 0; col < g.w; ++col) {
            const int dx = draw_x + col;
            if (dx < clip_x0 || dx >= clip_x1) continue;
            const u8 cov = g.alpha[std::size_t(row) * g.w + col];
            if (cov == 0) continue;
            if (lum_mode) {
                cv.BlendLum(dx, dy, cov, fr, fa);
            } else {
                cv.BlendMask(dx, dy, cov, fr, fg, fb, fa);
            }
        }
    }
}

/* Draws a UTF-8 / ASCII string stretched/fitted precisely inside [bx0..bx1, by0..by1]
   so it matches the original AC2 word banner's exact UV bounds and never clips. */
void DrawStringFitted(AtlasCanvas& cv, PhobosFont font, const std::string& text, float bx0, float by0, float bx1,
                      float by1, float tracking_em, bool lum_mode, u8 fr, u8 fg, u8 fb, u8 fa,
                      bool beveled = false) {
    if (text.empty()) return;
    const stbtt_fontinfo& fi = Pack().Get(font);
    const float target_w = std::max(1.0f, bx1 - bx0);
    const float target_h = std::max(1.0f, by1 - by0);

    // Measure unscaled width in font units (UPM = 1000, capHeight = 720).
    constexpr float kCapH = 720.0f;
    float total_u = 0.0f;
    std::vector<int> gids;
    gids.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const int cp = static_cast<unsigned char>(text[i]);
        const int gid = stbtt_FindGlyphIndex(&fi, cp);
        gids.push_back(gid);
        int adv = 0, lsb = 0;
        stbtt_GetGlyphHMetrics(&fi, gid, &adv, &lsb);
        total_u += float(adv);
        if (i + 1 < text.size()) total_u += tracking_em * 1000.0f;
    }
    if (total_u <= 1.0f) return;

    const float sy = target_h / kCapH;
    float sx = target_w / total_u;
    // Don't excessively distort narrow strings; center horizontally if naturally narrower than box.
    const float max_sx = sy * 1.42f;
    if (sx > max_sx) sx = max_sx;

    const float rendered_w = total_u * sx;
    float pen_x = bx0 + (target_w - rendered_w) * 0.5f;
    const float baseline_y = by1;

    if (!beveled) {
        for (std::size_t i = 0; i < gids.size(); ++i) {
            const int gid = gids[i];
            int adv = 0, lsb = 0;
            stbtt_GetGlyphHMetrics(&fi, gid, &adv, &lsb);
            if (text[i] != ' ') {
                int gw = 0, gh = 0, gx = 0, gy = 0;
                unsigned char* bmp = stbtt_GetGlyphBitmap(&fi, sx, sy, gid, &gw, &gh, &gx, &gy);
                if (bmp && gw > 0 && gh > 0) {
                    const int dx0 = int(std::round(pen_x)) + gx;
                    const int dy0 = int(std::round(baseline_y)) + gy;
                    for (int r = 0; r < gh; ++r) {
                        const int dy = dy0 + r;
                        if (dy < int(by0) - 2 || dy > int(by1) + 2) continue;
                        for (int c = 0; c < gw; ++c) {
                            const int dx = dx0 + c;
                            if (dx < int(bx0) - 2 || dx > int(bx1) + 2) continue;
                            const u8 cov = bmp[std::size_t(r) * gw + c];
                            if (cov == 0) continue;
                            if (lum_mode) cv.BlendLum(dx, dy, cov, fr, fa);
                            else cv.BlendMask(dx, dy, cov, fr, fg, fb, fa);
                        }
                    }
                }
                if (bmp) stbtt_FreeBitmap(bmp, nullptr);
            }
            pen_x += (float(adv) + tracking_em * 1000.0f) * sx;
        }
        return;
    }

    // Metallic 3D-beveled title mode (matches AC2's GARAGE / ARENA / SHOP / SYSTEM / MAIL / MISSION / VS MODE):
    // Rasterize alpha mask of whole banner, then shade top-left edge highlight (208), face (128), bottom-right shadow (80).
    const int mw = std::max(1, int(std::ceil(target_w)) + 8);
    const int mh = std::max(1, int(std::ceil(target_h)) + 8);
    std::vector<u8> mask(std::size_t(mw) * mh, 0);
    const int ox = int(std::floor(bx0)) - 4;
    const int oy = int(std::floor(by0)) - 4;

    for (std::size_t i = 0; i < gids.size(); ++i) {
        const int gid = gids[i];
        int adv = 0, lsb = 0;
        stbtt_GetGlyphHMetrics(&fi, gid, &adv, &lsb);
        if (text[i] != ' ') {
            int gw = 0, gh = 0, gx = 0, gy = 0;
            unsigned char* bmp = stbtt_GetGlyphBitmap(&fi, sx, sy, gid, &gw, &gh, &gx, &gy);
            if (bmp && gw > 0 && gh > 0) {
                const int dx0 = int(std::round(pen_x)) + gx - ox;
                const int dy0 = int(std::round(baseline_y)) + gy - oy;
                for (int r = 0; r < gh; ++r) {
                    const int my = dy0 + r;
                    if (my < 0 || my >= mh) continue;
                    for (int c = 0; c < gw; ++c) {
                        const int mx = dx0 + c;
                        if (mx < 0 || mx >= mw) continue;
                        u8& dst = mask[std::size_t(my) * mw + mx];
                        dst = std::max(dst, bmp[std::size_t(r) * gw + c]);
                    }
                }
            }
            if (bmp) stbtt_FreeBitmap(bmp, nullptr);
        }
        pen_x += (float(adv) + tracking_em * 1000.0f) * sx;
    }

    const int bev = std::max(1, int(std::lround(target_h / 20.0f)));
    auto sample = [&](int x, int y) -> u8 {
        if (x < 0 || y < 0 || x >= mw || y >= mh) return 0;
        return mask[std::size_t(y) * mw + x];
    };
    for (int y = 0; y < mh; ++y) {
        const int dy = oy + y;
        if (dy < int(by0) - 1 || dy > int(by1) + 1) continue;
        for (int x = 0; x < mw; ++x) {
            const int dx = ox + x;
            if (dx < int(bx0) - 1 || dx > int(bx1) + 1) continue;
            const u8 cov = sample(x, y);
            if (cov < 16) continue;
            const u8 up = sample(x, y - bev);
            const u8 lf = sample(x - bev, y);
            const u8 dn = sample(x, y + bev);
            const u8 rt = sample(x + bev, y);
            float lum = 140.0f;
            if (up < 128 || lf < 128) lum = 220.0f;
            else if (dn < 128 || rt < 128) lum = 72.0f;
            const u8 a = u8((u32(cov) * 0x80u + 127u) / 255u);
            const u8 l = u8(std::clamp(int(std::lround(lum)), 0, 255));
            cv.Set(dx, dy, PackRgba(l, l, l, a));
        }
    }
}

// ------------------------------------------------------------------ 256x256 Hybrid VRAM Decoder

/* Reads a 4-bit CLUT (16 entries) directly from GS VRAM at the TEX0's CBP/CPSM/CSA. */
void LoadClut4FromGsMemory(const ps2host::gs::Memory& memory, u64 tex0, u32 out_clut[256]) {
    const u32 cbp = u32((tex0 >> 37) & 0x3FFFu);
    const u32 cpsm = u32((tex0 >> 51) & 0xFu);
    const u32 csa = u32((tex0 >> 56) & 0x1Fu);
    const u32 format = (cpsm == 0u) ? 0u : cpsm;  // 0 = PSMCT32
    for (u32 i = 0; i < 16u; ++i) {
        u32 raw = memory.Read(cbp, 1u, i % 8u, i / 8u, format);
        if (format == 2u || format == 10u) {  // PSMCT16 / PSMCT16S
            const u32 r = (raw & 0x1Fu) << 3;
            const u32 g = ((raw >> 5) & 0x1Fu) << 3;
            const u32 b = ((raw >> 10) & 0x1Fu) << 3;
            const u32 a = (raw & 0x8000u) ? 0x80u : 0x00u;
            raw = r | (g << 8) | (b << 16) | (a << 24);
        }
        out_clut[(csa * 16u + i) % 256u] = raw;
    }
}

/* Decodes a 256x256 paletted GS texture (PSMT4 / PSMT4HL / PSMT4HH) from VRAM + CLUT
   and replicates each texel SxS via nearest-neighbor copy. Nearest-neighbor avoids
   cross-sprite bilinear bleed across tightly packed 256x256 HUD/menu borders while
   keeping all non-text UI chrome, gradients, and weapon silhouettes pixel-faithful. */
AtlasCanvas DecodeAndUpscaleHud256(u64 tex0, const u32* clut, int S) {
    const ps2host::gs::Memory& gmem = ps2host::gs::TheGs().memory;
    const u32 tbp = u32(tex0 & 0x3FFFu);
    const u32 tbw = u32((tex0 >> 14) & 0x3Fu);
    const u32 psm = u32((tex0 >> 20) & 0x3Fu);
    const u32 csa = u32((tex0 >> 56) & 0x1Fu);
    const u32* pal = clut + ((csa * 16u) % 256u);

    AtlasCanvas out(256 * S, 256 * S, 0u);
    for (int y = 0; y < 256; ++y) {
        for (int x = 0; x < 256; ++x) {
            const u32 idx = gmem.Read(tbp, tbw, u32(x), u32(y), psm) & 0xFu;
            const u32 c = pal[idx];
            if (c == 0u) continue;
            for (int sy = 0; sy < S; ++sy) {
                u32* row = out.px.data() + std::size_t(y * S + sy) * out.w + x * S;
                for (int sx = 0; sx < S; ++sx) row[sx] = c;
            }
        }
    }
    return out;
}

// ------------------------------------------------------------------ System A: Menu Atlas (e2c555095d413d0)
// Hybrid compositor: preserves 100% of original menu buttons, bars, gradients, and icons
// from live GS VRAM while replacing all 4 text regions with crisp Phobos Type glyphs.

std::shared_ptr<const ps2host::texture_pack::Image> BuildMenuAtlasFromGs(u64 tex0, const u32* clut, int S) {
    AtlasCanvas cv = DecodeAndUpscaleHud256(tex0, clut, S);

    // Clear ONLY text regions before drawing crisp Sx Phobos Type glyphs:
    // - Large 12x16 font (0..252, 0..48) & Compact 12x8 font (0..252, 48..72): opaque black bg (0,0,0,0x80)
    // - Small 8x8 font (0..96, 160..192) + row 4 cols 0..1 (0..16, 192..200): opaque black bg (0,0,0,0x80)
    // - Metallic beveled titles (96..256, 72..184): transparent bg (0,0,0,0)
    // - Flat END label (96..132, 188..200): opaque black bg (0,0,0,0x80) — preserves grayscale ramp at y=184..188!
    cv.FillRect(0, 0, 252 * S, 48 * S, PackRgba(0, 0, 0, 0x80));
    cv.FillRect(0, 48 * S, 252 * S, 64 * S, PackRgba(0, 0, 0, 0x80));
    cv.FillRect(0, 64 * S, 228 * S, 72 * S, PackRgba(0, 0, 0, 0x80));
    cv.FillRect(96 * S, 72 * S, 256 * S, 184 * S, PackRgba(0, 0, 0, 0));
    cv.FillRect(96 * S, 188 * S, 132 * S, 200 * S, PackRgba(0, 0, 0, 0x80));
    cv.FillRect(0, 160 * S, 96 * S, 192 * S, PackRgba(0, 0, 0, 0x80));
    cv.FillRect(0, 192 * S, 16 * S, 200 * S, PackRgba(0, 0, 0, 0x80));

    // 1. Large Menu Font (y=0..48, 21 cols x 3 rows of 12x16 cells, ink in y+0..y+13)
    //    Uses Phobos HUD Heavy (900) to match AC2's bold chunky menu buttons (DIFFICULTY, NORMAL, OK, CANCEL).
    static const int kLargeGrid[3][21] = {
        {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U'},
        {'V', 'W', 'X', 'Y', 'Z', '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '?', '!', '/', '%', '_', '+'},
        {'-', 0x00D7, 0x00F7, 0x2191, 0x2193, 0x2190, 0x2192, '&', ':', 'k', 0x2161, '\'',
         0, 0, 0, 0x25CB, 0x00D7, 0x25B3, 0x25A1, 'C', 'r'},
    };

    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 21; ++col) {
            const int cp = kLargeGrid[row][col];
            if (cp == 0) continue;
            const float x0 = float(col * 12 * S);
            const float y0 = float(row * 16 * S);
            const float x1 = float((col + 1) * 12 * S);
            const float y1 = float((row * 16 + 13) * S);
            const bool is_lower = (cp == 'k' || cp == 'r');
            const bool is_punct = (cp == ':' || cp == '\'' || cp == '_' || cp == '-' || cp == '+');
            const PhobosFont font = is_lower ? PhobosFont::kDisplay : PhobosFont::kHud;
            const float pad_x = (cp == 'I' || cp == '!') ? float(3.1f * S) : float(0.65f * S);
            DrawGlyphInBox(cv, font, cp, x0, y0, x1, y1, pad_x, float(0.55f * S), true, 128, 128, 128, 0x80,
                           false, is_punct || is_lower);
        }
    }

    // 2. Compact Menu Header Font (y=48..72, 21 cols x 3 rows of 12x8 cells, ink in y+0..y+7)
    //    Uses Phobos HUD Heavy (900) for authentic bold condensed-wide headers (MESSAGE, PILOT NAME, SELECT, EXIT).
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 21; ++col) {
            if (row == 2 && col >= 12) continue;
            const int cp = kLargeGrid[row][col];
            if (cp == 0) continue;
            const float x0 = float(col * 12 * S);
            const float y0 = float((48 + row * 8) * S);
            const float x1 = float((col + 1) * 12 * S);
            const float y1 = float((48 + row * 8 + 7) * S);
            const bool is_lower = (cp == 'k' || cp == 'r');
            const bool is_punct = (cp == ':' || cp == '\'' || cp == '_' || cp == '-' || cp == '+');
            const PhobosFont font = is_lower ? PhobosFont::kDisplay : PhobosFont::kHud;
            const float pad_x = (cp == 'I' || cp == '!') ? float(3.1f * S) : float(0.55f * S);
            DrawGlyphInBox(cv, font, cp, x0, y0, x1, y1, pad_x, float(0.30f * S), true, 128, 128, 128, 0x80,
                           false, is_punct || is_lower);
        }
    }

    // 3. Big Metallic Beveled Main Menu Titles (x=96..256, y=72..184) + flat END (x=96..132, y=188..200)
    struct TitleSpec {
        const char* text;
        float x0, y0, x1, y1;
        bool beveled;
        PhobosFont font;
    };
    const TitleSpec titles[] = {
        {"GARAGE", 97.0f, 72.5f, 238.0f, 87.0f, true, PhobosFont::kHud},
        {"ARENA", 97.0f, 88.5f, 214.0f, 103.0f, true, PhobosFont::kHud},
        {"SHOP", 97.0f, 104.5f, 190.0f, 119.0f, true, PhobosFont::kHud},
        {"SYSTEM", 97.0f, 120.5f, 238.0f, 135.0f, true, PhobosFont::kHud},
        {"MAIL", 97.0f, 136.5f, 174.0f, 151.0f, true, PhobosFont::kHud},
        {"MISSION", 97.0f, 152.5f, 230.0f, 167.0f, true, PhobosFont::kHud},
        {"VS MODE", 97.0f, 168.5f, 242.0f, 183.0f, true, PhobosFont::kHud},
        {"END", 96.5f, 188.5f, 131.0f, 199.5f, false, PhobosFont::kHud},
    };
    for (const TitleSpec& t : titles) {
        DrawStringFitted(cv, t.font, t.text, t.x0 * S, t.y0 * S, t.x1 * S, t.y1 * S, 0.04f, !t.beveled,
                         128, 128, 128, 0x80, t.beveled);
    }

    // 4. Small Menu Font (x=0..96, y=160..200, 12 cols x 4 rows of 8x8 cells + ' " on row 4)
    static const int kSmallGrid[5][12] = {
        {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L'},
        {'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X'},
        {'Y', 'Z', '0', '1', '2', '3', '4', '5', '6', '7', '8', '9'},
        {'?', '!', '/', '%', '_', '+', '-', 0x00D7, 0x00F7, '&', '.', ','},
        {'\'', '"', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    for (int row = 0; row < 5; ++row) {
        for (int col = 0; col < 12; ++col) {
            const int cp = kSmallGrid[row][col];
            if (cp == 0) continue;
            const float x0 = float(col * 8 * S);
            const float y0 = float((160 + row * 8) * S);
            const float x1 = float((col + 1) * 8 * S);
            const float y1 = float((160 + row * 8 + 7) * S);
            const bool is_punct = (cp == '.' || cp == ',' || cp == '\'' || cp == '"' || cp == '_' || cp == '-');
            const float pad_x = (cp == 'I' || cp == '!' || cp == '.' || cp == ',') ? float(1.6f * S) : float(0.30f * S);
            DrawGlyphInBox(cv, PhobosFont::kHud, cp, x0, y0, x1, y1, pad_x, float(0.30f * S), true, 128, 128, 128,
                           0x80, false, is_punct);
        }
    }

    return ps2host::texture_pack::MakeImage(std::move(cv.px), u32(cv.w), u32(cv.h));
}

// System B: HUD Sheet #1 (16d76c889260a345) — Giant AP digits, medium/small digits, labels.
std::shared_ptr<const ps2host::texture_pack::Image> BuildHudSheet1(u64 tex0, const u32* clut, int S) {
    AtlasCanvas cv = DecodeAndUpscaleHud256(tex0, clut, S);
    constexpr u8 kHudFg = 160;
    constexpr u8 kHudA = 0x80;

    // 1. Medium HUD digits 0-9 (26x20 each: 0-4 at y=128..148, 5-9 at y=148..168)
    cv.FillRect(0, 128 * S, 130 * S, 168 * S, 0u);
    for (int d = 0; d < 10; ++d) {
        const int col = d % 5;
        const int row = d / 5;
        const float x0 = float(col * 26 * S);
        const float y0 = float((128 + row * 20) * S);
        const float pad_x = (d == 1) ? float(7.5f * S) : float(1.2f * S);
        DrawGlyphInBox(cv, PhobosFont::kHud, '0' + d, x0, y0, x0 + 26.0f * S, y0 + 20.0f * S, pad_x, 1.0f * S,
                       false, kHudFg, kHudFg, kHudFg, kHudA);
    }

    // 2. Giant AP digits 0-9 (36x28 each: 0-3 at y=168..196, 4-9 at y=196..224)
    cv.FillRect(0, 168 * S, 144 * S, 196 * S, 0u);
    cv.FillRect(0, 196 * S, 216 * S, 224 * S, 0u);
    for (int d = 0; d < 10; ++d) {
        const int col = (d < 4) ? d : (d - 4);
        const int row = (d < 4) ? 0 : 1;
        const float x0 = float(col * 36 * S);
        const float y0 = float((168 + row * 28) * S);
        const float pad_x = (d == 1) ? float(10.5f * S) : float(1.4f * S);
        DrawGlyphInBox(cv, PhobosFont::kHud, '0' + d, x0, y0, x0 + 36.0f * S, y0 + 28.0f * S, pad_x, 1.2f * S,
                       false, kHudFg, kHudFg, kHudFg, kHudA);
    }

    // 3. Small HUD digits row 1 (y=224..237, 12x13 digits 0-9 at x=0..120)
    cv.FillRect(0, 224 * S, 120 * S, 237 * S, 0u);
    cv.FillRect(155 * S, 227 * S, 256 * S, 236 * S, 0u);
    cv.FillRect(0, 237 * S, 256 * S, 256 * S, 0u);
    for (int d = 0; d < 10; ++d) {
        const float x0 = float(d * 12 * S);
        const float pad_x = (d == 1) ? float(3.4f * S) : float(0.75f * S);
        DrawGlyphInBox(cv, PhobosFont::kHud, '0' + d, x0, 224.0f * S, x0 + 12.0f * S, 237.0f * S, pad_x,
                       0.65f * S, false, kHudFg, kHudFg, kHudFg, kHudA);
    }
    // Labels right of row 1 (keep x=120..155 compass/degree glyphs upscaled from VRAM; replace PLAYER & Km/h. with exact / bounds!)
    DrawStringFitted(cv, PhobosFont::kHud, "PLAYER", 156.5f * S, 228.0f * S, 204.5f * S, 235.0f * S, 0.04f, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawGlyphInBox(cv, PhobosFont::kHud, 'K', 220.5f * S, 227.8f * S, 227.5f * S, 235.2f * S, 0.4f * S, 0.35f * S, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawGlyphInBox(cv, PhobosFont::kDisplay, 'm', 228.5f * S, 229.2f * S, 235.2f * S, 235.2f * S, 0.3f * S, 0.25f * S, false, kHudFg, kHudFg, kHudFg, kHudA, false, true);
    DrawGlyphInBox(cv, PhobosFont::kHud, '/', 236.5f * S, 227.8f * S, 243.5f * S, 235.2f * S, 0.6f * S, 0.35f * S, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawGlyphInBox(cv, PhobosFont::kDisplay, 'h', 244.5f * S, 227.8f * S, 251.5f * S, 235.2f * S, 0.4f * S, 0.35f * S, false, kHudFg, kHudFg, kHudFg, kHudA, false, true);
    DrawGlyphInBox(cv, PhobosFont::kHud, '.', 252.5f * S, 231.8f * S, 255.8f * S, 235.2f * S, 0.3f * S, 0.25f * S, false, kHudFg, kHudFg, kHudFg, kHudA);

    // 4. Small HUD digits row 2 (y=238..246, 12x8 digits 0-9 at x=0..120 — primary weapon ammo 180/180!)
    for (int d = 0; d < 10; ++d) {
        const float x0 = float(d * 12 * S);
        const float pad_x = (d == 1) ? float(3.4f * S) : float(0.75f * S);
        DrawGlyphInBox(cv, PhobosFont::kHud, '0' + d, x0, 238.0f * S, x0 + 12.0f * S, 246.0f * S, pad_x,
                       0.45f * S, false, kHudFg, kHudFg, kHudFg, kHudA);
    }
    DrawStringFitted(cv, PhobosFont::kHud, "ENEMY", 120.5f * S, 238.0f * S, 180.5f * S, 245.5f * S, 0.04f, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawStringFitted(cv, PhobosFont::kHud, "AP", 183.0f * S, 238.0f * S, 208.0f * S, 245.5f * S, 0.04f, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawGlyphInBox(cv, PhobosFont::kHud, 'F', 208.5f * S, 238.0f * S, 219.5f * S, 245.5f * S, 0.8f * S, 0.45f * S, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawGlyphInBox(cv, PhobosFont::kHud, '/', 220.5f * S, 238.0f * S, 231.5f * S, 245.5f * S, 1.2f * S, 0.45f * S, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawGlyphInBox(cv, PhobosFont::kHud, '%', 232.0f * S, 238.0f * S, 244.0f * S, 245.5f * S, 0.8f * S, 0.45f * S, false, kHudFg, kHudFg, kHudFg, kHudA);
    cv.FillRect(246 * S, 240 * S, 255 * S, 243 * S, PackRgba(kHudFg, kHudFg, kHudFg, kHudA));

    // 5. Tiny HUD digits row 3 (y=248..255, 8x7 digits 0-9 at x=0..80 — secondary ammo 24/24 & mission time)
    for (int d = 0; d < 10; ++d) {
        const float x0 = float(d * 8 * S);
        const float pad_x = (d == 1) ? float(2.2f * S) : float(0.55f * S);
        DrawGlyphInBox(cv, PhobosFont::kHud, '0' + d, x0, 248.0f * S, x0 + 8.0f * S, 255.0f * S, pad_x,
                       0.35f * S, false, kHudFg, kHudFg, kHudFg, kHudA);
    }
    DrawStringFitted(cv, PhobosFont::kHud, "MISSION TIME", 80.5f * S, 248.0f * S, 159.5f * S, 255.0f * S, 0.03f, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawStringFitted(cv, PhobosFont::kHud, "ENEMY", 160.5f * S, 248.0f * S, 197.5f * S, 255.0f * S, 0.03f, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawStringFitted(cv, PhobosFont::kHud, "SELF", 198.5f * S, 248.0f * S, 223.5f * S, 255.0f * S, 0.03f, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawStringFitted(cv, PhobosFont::kHud, "CH", 224.5f * S, 248.0f * S, 239.5f * S, 255.0f * S, 0.03f, false, kHudFg, kHudFg, kHudFg, kHudA);
    cv.FillRect(250 * S, 250 * S, 255 * S, 254 * S, PackRgba(kHudFg, kHudFg, kHudFg, kHudA));

    // 6. Weapon slot knockout bars (x=148..224, y=148..196): dark text cut out of (160,160,160,0x80) fill
    const u32 slot_bg = PackRgba(kHudFg, kHudFg, kHudFg, kHudA);
    const char* slot_labels[4] = {"ARM UNIT R", "BACK UNIT L", "BACK UNIT R", "INSIDE"};
    for (int i = 0; i < 4; ++i) {
        const float y0 = float((148 + i * 12) * S);
        const float y1 = float((160 + i * 12) * S);
        const float x1 = (i == 3) ? 216.0f * S : 224.0f * S;
        cv.FillRect(148 * S, int(y0), int(x1), int(y1), slot_bg);
        const float text_x1 = (i == 3) ? 190.0f * S : 220.0f * S;
        DrawStringFitted(cv, PhobosFont::kHud, slot_labels[i], 150.0f * S, y0 + 2.0f * S, text_x1, y1 - 2.0f * S,
                         0.03f, false, 0, 0, 0, 0x80);
    }

    // 7. "ME" label on left (x=0..24, y=112..126)
    cv.FillRect(0, 112 * S, 24 * S, 126 * S, PackRgba(kHudFg, kHudFg, kHudFg, kHudA));
    DrawStringFitted(cv, PhobosFont::kDisplay, "ME", 1.5f * S, 114.0f * S, 22.5f * S, 124.0f * S, 0.03f, false, 0, 0, 0, 0x80);

    return ps2host::texture_pack::MakeImage(std::move(cv.px), u32(cv.w), u32(cv.h));
}

// System C: HUD Sheet #4 (722c11bc0edd2e61) — PAUSE / MESSAGE / OPERATING / CAMERA / AREMP.
std::shared_ptr<const ps2host::texture_pack::Image> BuildHudSheet4(u64 tex0, const u32* clut, int S) {
    AtlasCanvas cv = DecodeAndUpscaleHud256(tex0, clut, S);
    constexpr u8 kHudFg = 160;
    constexpr u8 kHudA = 0x80;

    // 1. PAUSE (0..188, 0..28)
    cv.FillRect(0, 0, 188 * S, 28 * S, 0u);
    DrawStringFitted(cv, PhobosFont::kHud, "PAUSE", 1.0f * S, 1.0f * S, 187.0f * S, 27.0f * S, 0.03f, false, kHudFg,
                     kHudFg, kHudFg, kHudA);

    // 2. PUSH SELECT TO (0..139) + QUIT MISSION (144..255) on y=28..36 (drawn as two separate sprites!)
    cv.FillRect(0, 28 * S, 256 * S, 36 * S, 0u);
    DrawStringFitted(cv, PhobosFont::kHud, "PUSH SELECT TO", 0.5f * S, 28.4f * S, 138.5f * S,
                     35.6f * S, 0.02f, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawStringFitted(cv, PhobosFont::kHud, "QUIT MISSION", 144.5f * S, 28.4f * S, 254.5f * S,
                     35.6f * S, 0.02f, false, kHudFg, kHudFg, kHudFg, kHudA);

    // 3. QUIT VERSUS (0..116, 36..44) & REPLAY (0..80, 44..52)
    cv.FillRect(0, 36 * S, 116 * S, 52 * S, 0u);
    DrawStringFitted(cv, PhobosFont::kDisplay, "QUIT VERSUS", 1.0f * S, 36.5f * S, 114.0f * S, 43.5f * S, 0.02f,
                     false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawStringFitted(cv, PhobosFont::kDisplay, "REPLAY", 1.0f * S, 44.5f * S, 70.0f * S, 51.5f * S, 0.03f, false,
                     kHudFg, kHudFg, kHudFg, kHudA);

    // 4. YES (117..186, 36..52) & NO (187..235, 36..52)
    cv.FillRect(116 * S, 36 * S, 236 * S, 52 * S, 0u);
    DrawStringFitted(cv, PhobosFont::kHud, "YES", 117.0f * S, 36.5f * S, 186.0f * S, 51.5f * S, 0.03f, false, kHudFg,
                     kHudFg, kHudFg, kHudA);
    DrawStringFitted(cv, PhobosFont::kHud, "NO", 187.5f * S, 36.5f * S, 234.5f * S, 51.5f * S, 0.03f, false, kHudFg,
                     kHudFg, kHudFg, kHudA);

    // 5. MESSAGE knockout label inside chamfered bar (112..228, 172..188)
    cv.FillRect(118 * S, 175 * S, 206 * S, 185 * S, PackRgba(kHudFg, kHudFg, kHudFg, kHudA));
    DrawStringFitted(cv, PhobosFont::kHud, "MESSAGE", 119.5f * S, 176.2f * S, 203.0f * S, 184.0f * S, 0.05f, false,
                     0, 0, 0, 0);

    // 6. OPERATING knockout label inside box (108..216, 196..212)
    cv.FillRect(111 * S, 199 * S, 213 * S, 209 * S, PackRgba(kHudFg, kHudFg, kHudFg, kHudA));
    DrawStringFitted(cv, PhobosFont::kHud, "OPERATING", 112.5f * S, 200.0f * S, 211.5f * S, 208.5f * S, 0.04f,
                     false, 0, 0, 0, 0);

    // 7. Bottom camera / telemetry strings (y=212..256)
    cv.FillRect(0, 212 * S, 256 * S, 220 * S, 0u);
    cv.FillRect(0, 220 * S, 204 * S, 228 * S, 0u);
    cv.FillRect(0, 228 * S, 184 * S, 236 * S, 0u);
    cv.FillRect(0, 236 * S, 140 * S, 256 * S, 0u);

    DrawStringFitted(cv, PhobosFont::kDisplay, "CAMERA COORDINATES", 1.0f * S, 212.5f * S, 134.0f * S, 218.5f * S, 0.02f, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawStringFitted(cv, PhobosFont::kDisplay, "CAMERA ANGLE", 136.0f * S, 212.5f * S, 224.0f * S, 218.5f * S, 0.02f, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawStringFitted(cv, PhobosFont::kDisplay, "XYZ", 226.0f * S, 212.5f * S, 250.0f * S, 218.5f * S, 0.04f, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawStringFitted(cv, PhobosFont::kDisplay, "ZOOM FACTOR", 1.0f * S, 220.5f * S, 86.0f * S, 226.5f * S, 0.02f, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawStringFitted(cv, PhobosFont::kDisplay, "PRESENT LOCATION", 88.0f * S, 220.5f * S, 202.0f * S, 226.5f * S, 0.02f, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawStringFitted(cv, PhobosFont::kDisplay, "OUTER TEMPERATURE", 1.0f * S, 228.5f * S, 183.0f * S, 235.0f * S, 0.03f, false, kHudFg, kHudFg, kHudFg, kHudA);
    DrawStringFitted(cv, PhobosFont::kHud, "AREMP", 1.0f * S, 236.5f * S, 138.0f * S, 255.0f * S, 0.03f, false, kHudFg, kHudFg, kHudFg, kHudA);

    return ps2host::texture_pack::MakeImage(std::move(cv.px), u32(cv.w), u32(cv.h));
}

// System D: Dynamic Loadout HUD Sheet #2 (7ac66965... any weapon loadout!).
// Detects Sheet #2 by checking its static warning-bar structure in the bottom half so it works
// regardless of which weapon icons are blitted into top-left (0..108, 0..128).
bool LooksLikeHudSheet2(const AtlasCanvas& cv, int S) {
    // Check that left warning strip at y=144..254 has solid opaque bars (alpha=0x80, lum>=64)
    // and ammo digits row at y=128..138 has transparent background between digits.
    int bar_hits = 0;
    for (int row = 0; row < 10; ++row) {
        const u32 p = cv.Get(4 * S, (148 + row * 10) * S);
        const u8 a = u8((p >> 24) & 0xFFu);
        const u8 r = u8(p & 0xFFu);
        if (a >= 0x40 && r >= 48) ++bar_hits;
    }
    const u32 gap = cv.Get(142 * S, 132 * S);
    return bar_hits >= 8 && ((gap >> 24) & 0xFFu) == 0;
}

std::shared_ptr<const ps2host::texture_pack::Image> BuildHudSheet2(AtlasCanvas cv, int S) {
    constexpr u8 kHudFg = 160;
    constexpr u8 kHudHi = 200;
    constexpr u8 kHudBar = 128;
    constexpr u8 kHudA = 0x80;

    // 1. Small HUD alphabet A-Z ?!/%_-& (11 cols x 3 rows of 12x8 at x=124..256, y=44..68)
    static const int kHudAlpha[3][11] = {
        {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K'},
        {'L', 'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V'},
        {'W', 'X', 'Y', 'Z', '?', '!', '/', '%', '_', '-', '&'},
    };
    cv.FillRect(124 * S, 44 * S, 256 * S, 76 * S, 0u);
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 11; ++col) {
            const int cp = kHudAlpha[row][col];
            const float x0 = float((124 + col * 12) * S);
            const float y0 = float((44 + row * 8) * S);
            const float pad_x = (cp == 'I' || cp == '!') ? float(3.2f * S) : float(0.70f * S);
            DrawGlyphInBox(cv, PhobosFont::kHud, cp, x0, y0, x0 + 12.0f * S, y0 + 8.0f * S, pad_x, 0.55f * S,
                           false, kHudFg, kHudFg, kHudFg, kHudA);
        }
    }
    DrawStringFitted(cv, PhobosFont::kHud, "REMNANTS of ENEMIES", 141.0f * S, 68.5f * S, 255.0f * S, 74.5f * S,
                     0.02f, false, kHudFg, kHudFg, kHudFg, kHudA);

    // 2. Ammo digits 0-9 + ∞ (x=0..140, y=128..138)
    cv.FillRect(0, 128 * S, 140 * S, 140 * S, 0u);
    for (int d = 0; d < 10; ++d) {
        const float x0 = float(d * 12 * S);
        const float pad_x = (d == 1) ? float(3.4f * S) : float(0.75f * S);
        DrawGlyphInBox(cv, PhobosFont::kHud, '0' + d, x0, 128.0f * S, x0 + 12.0f * S, 137.8f * S, pad_x, 0.55f * S,
                       false, kHudHi, kHudHi, kHudHi, kHudA);
    }
    DrawGlyphInBox(cv, PhobosFont::kHud, 0x221E, 120.0f * S, 128.0f * S, 140.0f * S, 137.8f * S, 0.8f * S, 0.55f * S,
                   false, kHudHi, kHudHi, kHudHi, kHudA);

    // Helper for AC2 flanked HUD warning strips (gray wing bars + dark text center + bright text)
    auto draw_warning_strip = [&](int sx0, int sx1, int y0, int bx0, int bx1, const char* label) {
        const int y1 = y0 + 10;
        cv.FillRect(sx0 * S, y0 * S, sx1 * S, y1 * S, PackRgba(0, 0, 0, kHudA));
        cv.FillRect(sx0 * S, (y0 + 1) * S, (bx0 - 2) * S, (y1 - 1) * S, PackRgba(kHudBar, kHudBar, kHudBar, kHudA));
        cv.FillRect((bx1 + 2) * S, (y0 + 1) * S, sx1 * S, (y1 - 1) * S, PackRgba(kHudBar, kHudBar, kHudBar, kHudA));
        DrawStringFitted(cv, PhobosFont::kHud, label, float(bx0 * S), float((y0 + 1) * S), float(bx1 * S),
                         float((y1 - 1) * S), 0.03f, false, kHudHi, kHudHi, kHudHi, kHudA);
    };

    // 3. Right warning strips (x=144..255, y=80..140)
    draw_warning_strip(144, 255, 80, 185, 213, "HIT");
    draw_warning_strip(144, 255, 90, 164, 234, "DAMAGE");
    draw_warning_strip(144, 255, 100, 156, 242, "CHARGING");
    draw_warning_strip(144, 255, 110, 150, 249, "ARMOR LOW");
    draw_warning_strip(144, 255, 120, 158, 240, "DESTROY");
    draw_warning_strip(144, 255, 130, 171, 229, "GUARD");

    // 4. Left warning strips (x=0..167, y=144..254)
    draw_warning_strip(0, 167, 144, 16, 151, "SYSTEM ERROR");
    draw_warning_strip(0, 167, 154, 37, 131, "OPTIMIZING");
    draw_warning_strip(0, 167, 164, 22, 145, "RADAR ERROR");
    draw_warning_strip(0, 167, 174, 34, 133, "FCS ERROR");
    draw_warning_strip(0, 167, 184, 23, 145, "DANGER HEAT");
    draw_warning_strip(0, 167, 194, 20, 147, "OUT PUT DOWN");
    draw_warning_strip(0, 167, 204, 7, 160, "LIMITER RELEASE");
    draw_warning_strip(0, 167, 214, 46, 121, "OB DOWN");
    draw_warning_strip(0, 167, 224, 26, 141, "DRIVE ERROR");
    draw_warning_strip(0, 167, 234, 22, 145, "ENERGY DOWN");
    draw_warning_strip(0, 167, 244, 22, 145, "NONE LOCKED");

    // 5. Right status indicators (EXTENSION OPERATING, LEAVING AREA, LOCKED, OVER BOOST)
    cv.FillRect(169 * S, 144 * S, 229 * S, 163 * S, 0u);
    DrawStringFitted(cv, PhobosFont::kHud, "EXTENSION", 170.0f * S, 145.0f * S, 228.0f * S, 153.0f * S, 0.02f, false, kHudHi, kHudHi, kHudHi, kHudA);
    DrawStringFitted(cv, PhobosFont::kHud, "OPERATING", 170.0f * S, 154.5f * S, 228.0f * S, 162.5f * S, 0.02f, false, kHudHi, kHudHi, kHudHi, kHudA);

    // LEAVING AREA (knockout on bright card)
    cv.FillRect(171 * S, 178 * S, 215 * S, 197 * S, PackRgba(kHudHi, kHudHi, kHudHi, kHudA));
    DrawStringFitted(cv, PhobosFont::kHud, "LEAVING", 173.0f * S, 179.5f * S, 213.0f * S, 186.5f * S, 0.02f, false, 0, 0, 0, kHudA);
    DrawStringFitted(cv, PhobosFont::kHud, "AREA", 178.0f * S, 188.5f * S, 208.0f * S, 195.5f * S, 0.03f, false, 0, 0, 0, kHudA);

    // LOCKED (knockout on bright card)
    cv.FillRect(171 * S, 201 * S, 215 * S, 211 * S, PackRgba(kHudHi, kHudHi, kHudHi, kHudA));
    DrawStringFitted(cv, PhobosFont::kHud, "LOCKED", 173.0f * S, 202.5f * S, 213.0f * S, 209.5f * S, 0.02f, false, 0, 0, 0, kHudA);

    // OVER BOOST (knockout on bright framed card)
    cv.FillRect(172 * S, 220 * S, 213 * S, 241 * S, PackRgba(kHudHi, kHudHi, kHudHi, kHudA));
    DrawStringFitted(cv, PhobosFont::kHud, "OVER", 176.0f * S, 221.5f * S, 209.0f * S, 229.5f * S, 0.03f, false, 0, 0, 0, kHudA);
    DrawStringFitted(cv, PhobosFont::kHud, "BOOST", 173.5f * S, 231.5f * S, 211.5f * S, 239.5f * S, 0.02f, false, 0, 0, 0, kHudA);

    return ps2host::texture_pack::MakeImage(std::move(cv.px), u32(cv.w), u32(cv.h));
}

// ------------------------------------------------------------------ System E & F: Dynamic Glyphs (Sx: 64..128px)

/* Rasterizes a single dynamic menu glyph (F_00234630 / F_002487C8) into an Sx RGBA8
   tile representing the 32x32 PSMT4 scratch slot (TBP=0x2D40).
   Matches CLUT 4ae8e18aabfa95ac: constant alpha=0x80, luminance=coverage (used for both
   subtractive drop-shadow pass ALPHA=0x42 and additive foreground pass ALPHA=0x48). */
std::shared_ptr<const ps2host::texture_pack::Image> RenderMenuDynGlyph(int cp, bool full_width, int S) {
    AtlasCanvas cv(32 * S, 32 * S, PackRgba(0, 0, 0, 0x80));

    const stbtt_fontinfo& fi = Pack().Get(PhobosFont::kUi);
    const int gid = stbtt_FindGlyphIndex(&fi, cp);
    if (gid == 0) return nullptr;

    // Exact measured AC2 metrics:
    // Half-width (12x24): cap top y=3, baseline y=18 (cap_h = 15px -> 120px at 8x), x in 1..11 (10px -> 80px)
    // Full-width (24x24): cap top y=2.5, baseline y=19 (cap_h = 16.5px -> 132px at 8x), x in 3..21 (18px -> 144px)
    constexpr float kCapH = 720.0f;
    const float cell_w = float((full_width ? 24 : 12) * S);
    const float max_ink_w = float((full_width ? 19.0f : 9.8f) * S);
    const float cap_px = float((full_width ? 16.5f : 15.0f) * S);
    const float baseline_y = float((full_width ? 19.0f : 18.0f) * S);

    int ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;
    stbtt_GetGlyphBox(&fi, gid, &ix0, &iy0, &ix1, &iy1);
    const float gw_u = float(std::max(1, ix1 - ix0));

    const float sy = cap_px / kCapH;
    float sx = sy;
    if (gw_u * sx > max_ink_w) sx = max_ink_w / gw_u;

    const GlyphBmp g = RasterizeGlyph(PhobosFont::kUi, cp, sx, sy);
    if (g.w > 0 && g.h > 0) {
        const int draw_x = int(std::round((cell_w - float(g.w)) * 0.5f));
        const int draw_y = int(std::round(baseline_y)) + g.yoff;
        const int clip_x1 = int(cell_w);
        const int clip_y1 = 24 * S;
        for (int r = 0; r < g.h; ++r) {
            const int dy = draw_y + r;
            if (dy < 0 || dy >= clip_y1) continue;
            for (int c = 0; c < g.w; ++c) {
                const int dx = draw_x + c;
                if (dx < 0 || dx >= clip_x1) continue;
                const u8 cov = g.alpha[std::size_t(r) * g.w + c];
                if (cov > 0) {
                    const u8 v = u8(std::clamp(int(std::lround(std::pow(float(cov) / 255.0f, 0.78f) * 255.0f)), 0, 255));
                    cv.Set(dx, dy, PackRgba(v, v, v, 0x80));
                }
            }
        }
    }
    return ps2host::texture_pack::MakeImage(std::move(cv.px), u32(cv.w), u32(cv.h));
}

/* Rasterizes a pair of mission-dialogue glyphs (F_00198D80) into an Sx RGBA8 tile
   representing the 32x32 PSMT4 slot (TBP=0x3A60): ch0 at [0..10, 0..20], ch1 at [10..20, 0..20].
   Matches CLUT 7ff06e49ed18af66: alpha=0 where cov==0, (cov, cov, cov, 0x80) where cov>0. */
std::shared_ptr<const ps2host::texture_pack::Image> RenderMsgPairGlyphs(int cp0, int cp1, int S) {
    AtlasCanvas cv(32 * S, 32 * S, 0u);

    const stbtt_fontinfo& fi = Pack().Get(PhobosFont::kUi);
    constexpr float kCapH = 720.0f;
    // Exact measured AC2 mission dialogue metrics (10x20 cell):
    // cap top y=2, baseline y=14.5 (cap_h = 12.5px -> 100px at 8x), ink width <= 8.2px -> 65.6px
    const float cell_w = float(10 * S);
    const float max_ink_w = float(8.4f * S);
    const float cap_px = float(12.5f * S);
    const float baseline_y = float(14.5f * S);

    const int cps[2] = {cp0, cp1};
    for (int slot = 0; slot < 2; ++slot) {
        const int cp = cps[slot];
        if (cp < 0x21 || cp > 0x7E) continue;
        const int gid = stbtt_FindGlyphIndex(&fi, cp);
        if (gid == 0) continue;
        int ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;
        stbtt_GetGlyphBox(&fi, gid, &ix0, &iy0, &ix1, &iy1);
        const float gw_u = float(std::max(1, ix1 - ix0));

        const float sy = cap_px / kCapH;
        float sx = sy;
        if (gw_u * sx > max_ink_w) sx = max_ink_w / gw_u;

        const GlyphBmp g = RasterizeGlyph(PhobosFont::kUi, cp, sx, sy);
        if (g.w <= 0 || g.h <= 0) continue;

        const int slot_x0 = slot * 10 * S;
        const int slot_x1 = (slot + 1) * 10 * S;
        const int draw_x = slot_x0 + int(std::round((cell_w - float(g.w)) * 0.5f));
        const int draw_y = int(std::round(baseline_y)) + g.yoff;
        for (int r = 0; r < g.h; ++r) {
            const int dy = draw_y + r;
            if (dy < 0 || dy >= 20 * S) continue;
            for (int c = 0; c < g.w; ++c) {
                const int dx = draw_x + c;
                if (dx < slot_x0 || dx >= slot_x1) continue;
                const u8 cov = g.alpha[std::size_t(r) * g.w + c];
                if (cov > 0) {
                    const u8 v = u8(std::clamp(int(std::lround(std::pow(float(cov) / 255.0f, 0.78f) * 255.0f)), 0, 255));
                    cv.Set(dx, dy, PackRgba(v, v, v, 0x80));
                }
            }
        }
    }
    return ps2host::texture_pack::MakeImage(std::move(cv.px), u32(cv.w), u32(cv.h));
}

// ------------------------------------------------------------------ state & registration management

struct RegisteredEntry {
    std::string name;
    std::shared_ptr<const ps2host::texture_pack::Image> image;
};

struct HdFontState {
    std::mutex lock;
    std::atomic<bool> enabled{true};
    std::atomic<int> res_scale{1};
    std::atomic<u32> scale_epoch{0};

    // Cached static/dynamic overrides so live toggling ON/OFF is instantaneous.
    std::unordered_map<std::string, std::shared_ptr<const ps2host::texture_pack::Image>> overrides;

    std::atomic<bool> menu_atlas_built{false};
    u32 dyn_menu_archive_addr = 0u;
    bool msg_box_built = false;
    std::unordered_set<u64> hud_observed_tex_hashes;

    int FontScale() const { return FontScaleForRes(res_scale.load(std::memory_order_acquire)); }

    void Put(const std::string& name, std::shared_ptr<const ps2host::texture_pack::Image> img) {
        if (!img) return;
        overrides[name] = img;
        if (enabled.load(std::memory_order_acquire)) {
            ps2host::texture_pack::SetOverride(name, std::move(img));
        }
    }

    void ApplyAll(bool on) {
        for (const auto& kv : overrides) {
            ps2host::texture_pack::SetOverride(kv.first, on ? kv.second : std::shared_ptr<const ps2host::texture_pack::Image>{});
        }
    }

    void ResetForResScale(int new_res_scale) {
        ApplyAll(false);
        overrides.clear();
        menu_atlas_built.store(false, std::memory_order_release);
        dyn_menu_archive_addr = 0u;
        msg_box_built = false;
        hud_observed_tex_hashes.clear();
        res_scale.store(new_res_scale, std::memory_order_release);
        scale_epoch.fetch_add(1u, std::memory_order_acq_rel);
    }
};

HdFontState& State() {
    static HdFontState st;
    return st;
}

thread_local int g_dyn_text_depth = 0;

/* Writes a 32x32 4-bit (PSMT4) tile into a scratch gs::Memory at TBP=0, TBW=1 and
   computes its exact PCSX2 texture_pack::Name for the given CLUT. */
ps2host::texture_pack::Name HashPsmt4Tile32(ps2host::gs::Memory& scratch, const u8 tile_16x32[512],
                                            const u32 clut16[16]) {
    for (u32 y = 0; y < 32u; ++y) {
        for (u32 x = 0; x < 32u; x += 2u) {
            const u8 byte = tile_16x32[y * 16u + (x >> 1)];
            scratch.Write(0u, 1u, x, y, 0x14u, byte & 0x0Fu);
            scratch.Write(0u, 1u, x + 1u, y, 0x14u, (byte >> 4) & 0x0Fu);
        }
    }
    u32 full_clut[256] = {};
    std::memcpy(full_clut, clut16, 16u * sizeof(u32));
    // TEX0 with TBP=0, TBW=1, PSM=0x14, TW=5 (32), TH=5 (32), CSA=0
    constexpr u64 kTex0Scratch = (1ull << 14) | (0x14ull << 20) | (5ull << 26) | (5ull << 30);
    return ps2host::texture_pack::NameOf(scratch, kTex0Scratch, 0ull, 0ull, full_clut);
}

/* Registers all 94 half-width ASCII + 120 full-width Latin/Digit/Roman/Greek glyphs
   from AC2's in-RAM menu font archive (*(u32*)0x003F8040). */
void EnsureMenuDynGlyphsLoaded() {
    HdFontState& st = State();
    if (!st.enabled.load(std::memory_order_acquire)) return;

    ps2host::Memory& mem = ps2host::GuestMemory();
    const u32 archive = u32(mem.Read(kMenuArchivePtrAddr, 4));
    if (archive == 0u || archive >= 0x02000000u) return;

    std::lock_guard<std::mutex> hold(st.lock);
    if (st.dyn_menu_archive_addr == archive) return;

    auto bank_addr = [&](u32 bank_id) -> u32 {
        const u32 rel = u32(mem.Read(archive + bank_id * 16u + 0x14u, 4));
        if (rel == 0u || archive + rel >= 0x02000000u) return 0u;
        return archive + rel;
    };

    const u32 bank_hw = bank_addr(0x0Du);
    if (bank_hw == 0u) return;

    // Exact 16-entry linear grayscale CLUT used at CBP=0x3C85 (hash = 4ae8e18aabfa95ac).
    u32 dyn_clut[16];
    for (u32 i = 0; i < 16u; ++i) {
        const u8 v = u8(i * 17u);
        dyn_clut[i] = PackRgba(v, v, v, 0x80u);
    }

    auto scratch = std::make_unique<ps2host::gs::Memory>();
    u8 tile[512];
    const int S = st.FontScale();

    // 1. Half-width ASCII 0x21..0x7E (glyph_id 0..93, 21 per row, 6 bytes/row x 24 rows, bank stride 0x80)
    for (int id = 0; id < 94; ++id) {
        const int row = id / 21;
        const int col = id % 21;
        const u32 src = bank_hw + 0x20u + u32(row) * 0xC00u + u32(col) * 6u;
        const u8* ptr = mem.Translate(src, 24u * 0x80u);
        if (!ptr) continue;
        std::memset(tile, 0, sizeof(tile));
        for (int y = 0; y < 24; ++y) {
            std::memcpy(tile + y * 16, ptr + y * 0x80, 6);
        }
        ps2host::texture_pack::Name name = HashPsmt4Tile32(*scratch, tile, dyn_clut);
        name.clut = kMenuDynClutHash;
        if (auto img = RenderMenuDynGlyph(0x21 + id, false, S)) {
            st.Put(name.Text(), std::move(img));
        }
    }

    // 2. Full-width glyphs mapped by func_001BD128 (banks 9 & 10, 10x10 per bank, 12 bytes/row x 24 rows)
    struct FwRange {
        int id_start;
        int count;
        int uni_start;
        int skip_uni;  // -1 if none (Greek skips U+03A2 / U+03C2)
    };
    static const FwRange kFwRanges[] = {
        {50, 26, 'A', -1},      // Full-width A..Z
        {80, 26, 'a', -1},      // Full-width a..z
        {110, 10, '0', -1},     // Full-width 0..9
        {120, 10, 0x2160, -1},  // Roman Ⅰ..Ⅹ
        {130, 24, 0x0391, 0x03A2},  // Greek Α..Ω
        {160, 24, 0x03B1, 0x03C2},  // Greek α..ω
    };
    for (const FwRange& r : kFwRanges) {
        int cp = r.uni_start;
        for (int k = 0; k < r.count; ++k, ++cp) {
            if (r.skip_uni >= 0 && cp == r.skip_uni) ++cp;
            const int id = r.id_start + k;
            const u32 bank = bank_addr(9u + u32(id / 100));
            if (bank == 0u) continue;
            const int rem = id % 100;
            const int row = rem / 10;
            const int col = rem % 10;
            const u32 src = bank + 0x20u + u32(row) * 0xC00u + u32(col) * 12u;
            const u8* ptr = mem.Translate(src, 24u * 0x80u);
            if (!ptr) continue;
            std::memset(tile, 0, sizeof(tile));
            for (int y = 0; y < 24; ++y) {
                std::memcpy(tile + y * 16, ptr + y * 0x80, 12);
            }
            ps2host::texture_pack::Name name = HashPsmt4Tile32(*scratch, tile, dyn_clut);
            name.clut = kMenuDynClutHash;
            if (auto img = RenderMenuDynGlyph(cp, true, S)) {
                st.Put(name.Text(), std::move(img));
            }
        }
    }

    st.dyn_menu_archive_addr = archive;
}

void MenuDynText1Override(lifted::Context& c) {
    EnsureMenuDynGlyphsLoaded();
    const bool patch = HdFontsEnabled();
    if (patch) ++g_dyn_text_depth;
    F_00234630(c);
    if (patch) --g_dyn_text_depth;
}

void MenuDynText2Override(lifted::Context& c) {
    EnsureMenuDynGlyphsLoaded();
    const bool patch = HdFontsEnabled();
    if (patch) ++g_dyn_text_depth;
    F_002487C8(c);
    if (patch) --g_dyn_text_depth;
}

}  // namespace

// ------------------------------------------------------------------ public API

bool HdFontsEnabled() {
    return State().enabled.load(std::memory_order_acquire);
}

void SetHdFontsEnabled(bool on) {
    HdFontState& st = State();
    std::lock_guard<std::mutex> hold(st.lock);
    const bool prev = st.enabled.exchange(on, std::memory_order_acq_rel);
    if (prev != on) {
        st.ApplyAll(on);
    }
}

bool HdFontsNeedsMenuAtlas() {
    HdFontState& st = State();
    return st.enabled.load(std::memory_order_acquire) && !st.menu_atlas_built.load(std::memory_order_acquire);
}

bool HdFontsInDynamicText() {
    return g_dyn_text_depth > 0 && HdFontsEnabled();
}

void HdFontsEnsureMsgBox() {
    HdFontState& st = State();
    if (!st.enabled.load(std::memory_order_acquire)) return;

    std::lock_guard<std::mutex> hold(st.lock);
    if (st.msg_box_built) return;

    ps2host::Memory& mem = ps2host::GuestMemory();
    const u8* clut_raw = mem.Translate(kMsgFontClutAddr, 64u);
    const u8* font_raw = mem.Translate(kMsgFontDataAddr, 47u * 320u + 64u);
    if (!clut_raw || !font_raw) return;

    // Verify font buffer has actually been loaded into guest RAM.
    bool any_nonzero = false;
    for (int i = 0; i < 64; ++i) {
        if (clut_raw[i] != 0) {
            any_nonzero = true;
            break;
        }
    }
    if (!any_nonzero) return;

    u32 msg_clut[16];
    std::memcpy(msg_clut, clut_raw, 64u);

    auto scratch = std::make_unique<ps2host::gs::Memory>();
    u8 tile[512];
    const int S = st.FontScale();

    // F_00198B60 uploads 32x24 pixels (384 bytes = 24 rows x 16 bytes) starting at
    // 0x01CB7B40 + k * 320 into TBP=0x3A60 (rows 24..31 remain 0).
    for (int k = 0; k < 47; ++k) {
        std::memset(tile, 0, sizeof(tile));
        std::memcpy(tile, font_raw + k * 320, 384);
        ps2host::texture_pack::Name name = HashPsmt4Tile32(*scratch, tile, msg_clut);
        name.clut = kMsgClutHash;
        const int cp0 = 0x21 + k * 2;
        const int cp1 = cp0 + 1;
        if (auto img = RenderMsgPairGlyphs(cp0, cp1, S)) {
            st.Put(name.Text(), std::move(img));
        }
    }
    st.msg_box_built = true;
}

void HdFontsObserveHudTex0(u64 tex0) {
    HdFontState& st = State();
    if (!st.enabled.load(std::memory_order_acquire)) return;

    const u32 psm = u32((tex0 >> 20) & 0x3Fu);
    const u32 tw = u32((tex0 >> 26) & 0xFu);
    const u32 th = u32((tex0 >> 30) & 0xFu);
    if ((psm != 0x14u && psm != 0x24u && psm != 0x2Cu) || tw != 8u || th != 8u) return;
    if (psm == 0x14u && st.menu_atlas_built.load(std::memory_order_acquire)) return;

    // Fast EE-thread throttle: cache every distinct 256x256 TEX0 so SyncGs() runs only
    // a handful of times per scene instead of thrashing on 3D textures.
    static thread_local std::unordered_map<u64, u64> recent_next_frame;
    static thread_local u32 local_epoch = 0u;
    const u32 cur_epoch = st.scale_epoch.load(std::memory_order_acquire);
    if (local_epoch != cur_epoch) {
        recent_next_frame.clear();
        local_epoch = cur_epoch;
    }
    const u64 tex0_key = tex0 & 0x1FFFFFFFFFFFFFFFull;  // ignore CLD bits
    const u64 now = ps2host::FrameNumber();
    if (auto it = recent_next_frame.find(tex0_key); it != recent_next_frame.end()) {
        if (now < it->second) return;
    }
    if (recent_next_frame.size() > 512u) recent_next_frame.clear();
    recent_next_frame[tex0_key] = now + 300u;

    // Drain pending GIF uploads so gs::TheGs().memory holds the latest texture & CLUT.
    ps2host::SyncGs();
    const ps2host::gs::Memory& gmem = ps2host::gs::TheGs().memory;

    // Reconstruct the 16-entry CLUT directly from VRAM at TEX0.CBP (since the GIF packet
    // referencing this TEX0 has not yet executed LoadClut on the GS thread).
    u32 clut_buf[256];
    std::memcpy(clut_buf, ps2host::gs::TheGs().Clut().data(), sizeof(clut_buf));
    const u32 cbp = u32((tex0 >> 37) & 0x3FFFu);
    if (cbp != 0u) {
        LoadClut4FromGsMemory(gmem, tex0, clut_buf);
    }

    ps2host::texture_pack::Name name = ps2host::texture_pack::NameOf(gmem, tex0, 0ull, 0ull, clut_buf);
    const u32* active_clut = clut_buf;
    if (name.clut != kHudClutHash && name.clut != kMenuAtlasClutHash) {
        // Fallback: try the currently loaded GS CLUT (when CLD=0 reused an earlier CLUT).
        const u32* gs_clut = ps2host::gs::TheGs().Clut().data();
        const ps2host::texture_pack::Name alt = ps2host::texture_pack::NameOf(gmem, tex0, 0ull, 0ull, gs_clut);
        if (alt.clut == kHudClutHash || alt.clut == kMenuAtlasClutHash) {
            name = alt;
            active_clut = gs_clut;
        } else {
            recent_next_frame[tex0_key] = now + 600u;
            return;
        }
    }

    std::lock_guard<std::mutex> hold(st.lock);
    const int res_s = st.res_scale.load(std::memory_order_acquire);
    const int S = FontScaleForRes(res_s);
    if (name.clut == kMenuAtlasClutHash && name.texture == kMenuAtlasTexHash && psm == 0x14u) {
        if (!st.menu_atlas_built.load(std::memory_order_acquire)) {
            st.Put(name.Text(), BuildMenuAtlasFromGs(tex0, active_clut, S));
            st.menu_atlas_built.store(true, std::memory_order_release);
        }
        return;
    }

    // At 1x (640x224 interlaced), tiny 7-8px HUD labels only span 3.5-4 physical scanlines,
    // so keep AC2's hand-pixelled 1x HUD sheets intact; upgrade them at 2x and higher.
    if (res_s < 2) return;
    if (name.clut != kHudClutHash) return;
    if (!st.hud_observed_tex_hashes.insert(name.texture).second) return;

    if (name.texture == kHudSheet1TexHash && psm == 0x24u) {
        st.Put(name.Text(), BuildHudSheet1(tex0, active_clut, S));
        recent_next_frame[tex0_key] = ~0ull;  // static sheet, never needs re-check
    } else if (name.texture == kHudSheet4TexHash && psm == 0x2Cu) {
        st.Put(name.Text(), BuildHudSheet4(tex0, active_clut, S));
        recent_next_frame[tex0_key] = ~0ull;  // static sheet, never needs re-check
    } else if (psm == 0x24u) {
        // Dynamic weapon-loadout HUD Sheet #2: check static warning-strip signature before upgrading.
        AtlasCanvas upscaled = DecodeAndUpscaleHud256(tex0, active_clut, S);
        if (LooksLikeHudSheet2(upscaled, S)) {
            st.Put(name.Text(), BuildHudSheet2(std::move(upscaled), S));
        }
    }
}

void SyncHdFontsFromSettings() {
    HdFontState& st = State();
    const bool want = ps2host::SettingOn("hd_fonts", true);
    if (want != HdFontsEnabled()) {
        SetHdFontsEnabled(want);
    }
    const int want_res = ActiveResScale();
    if (want_res != st.res_scale.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> hold(st.lock);
        if (want_res != st.res_scale.load(std::memory_order_acquire)) {
            st.ResetForResScale(want_res);
        }
    }
}

void RegisterHdFontOverrides() {
    const bool initial = ps2host::SettingOn("hd_fonts", true);
    SetHdFontsEnabled(initial);

    ps2host::Override(kAddrMenuDynText1, MenuDynText1Override,
                      "AC2 HD fonts: upgrade dynamic menu body glyphs (Phobos Type)");
    ps2host::Override(kAddrMenuDynText2, MenuDynText2Override,
                      "AC2 HD fonts: upgrade submenu body glyphs (Phobos Type)");
}

}  // namespace ac2
