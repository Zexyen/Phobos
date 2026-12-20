/*
 * Armored Core 2 (Phobos): Built-in HD UI & HUD Font Package ("Phobos Type").
 *
 * Uses our original clean-room TrueType font family (Phobos UI Regular,
 * Phobos Wide Light, Phobos Display Bold, Phobos HUD Heavy) embedded via phobos_fonts.inc and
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

enum class PhobosFont : int { kUi = 0, kDisplay = 1, kHud = 2, kWide = 3, kCount = 4 };

struct FontPack {
    stbtt_fontinfo info[int(PhobosFont::kCount)]{};
    bool loaded = false;

    void EnsureLoaded() {
        if (loaded) return;
        const unsigned char* blobs[int(PhobosFont::kCount)] = {
            kFontPhobosUi,
            kFontPhobosDisplay,
            kFontPhobosHud,
            kFontPhobosWide,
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

// Every Phobos face: UPM 1000, baseline 0, cap height 720 font units.
constexpr float kCapU = 720.0f;

/* Rasterizes glyph `gid` at scale (sx, sy) with its font origin at canvas point (ox, baseline), using
   stb_truetype's subpixel shift so edges land exactly where the vector outline puts them (no extra blur).
   Calls plot(x, y, cov) for every covered pixel inside [cx0, cx1) x [cy0, cy1). */
template <typename Plot>
void BlitGlyph(const stbtt_fontinfo& fi, int gid, float sx, float sy, float ox, float baseline, int cx0, int cy0,
               int cx1, int cy1, Plot&& plot) {
    if (gid == 0 || sx <= 0.0f || sy <= 0.0f) return;
    const float fx = std::floor(ox);
    const float fy = std::floor(baseline);
    const float shx = ox - fx;
    const float shy = baseline - fy;
    int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
    stbtt_GetGlyphBitmapBoxSubpixel(&fi, gid, sx, sy, shx, shy, &bx0, &by0, &bx1, &by1);
    const int w = bx1 - bx0;
    const int h = by1 - by0;
    if (w <= 0 || h <= 0) return;
    std::vector<u8> bmp(std::size_t(w) * h, 0);
    stbtt_MakeGlyphBitmapSubpixel(&fi, bmp.data(), w, h, w, sx, sy, shx, shy, gid);
    const int x0 = int(fx) + bx0;
    const int y0 = int(fy) + by0;
    for (int r = 0; r < h; ++r) {
        const int y = y0 + r;
        if (y < cy0 || y >= cy1) continue;
        for (int c = 0; c < w; ++c) {
            const int x = x0 + c;
            if (x < cx0 || x >= cx1) continue;
            const u8 cov = bmp[std::size_t(r) * w + c];
            if (cov != 0) plot(x, y, cov);
        }
    }
}

// Horizontal ink extent of a glyph in font units; false for empty glyphs (space).
bool GlyphInkX(const stbtt_fontinfo& fi, int gid, int* x0, int* x1) {
    int ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;
    if (gid == 0 || !stbtt_GetGlyphBox(&fi, gid, &ix0, &iy0, &ix1, &iy1) || ix1 <= ix0) return false;
    *x0 = ix0;
    *x1 = ix1;
    return true;
}

/* Draws one glyph of a fixed-cell font (menu 12x16 / 12x8 / 8x8, HUD digit & alphabet sheets).
   The reference glyph `ref_cp` ('H' for letters, '0' for digits) has its ink stretched to exactly
   [x0, x1]; cap height maps to [top, base] with the baseline on `base`. Every other glyph keeps its
   width relative to the reference (only squeezed when wider than the cell) and its advance box is
   centered on the cell, so the font's own outlines and sidebearings decide narrow letters (I, 1, !)
   and where punctuation sits (_ - , : ' .). The reference glyph must have symmetric sidebearings. */
void DrawGridGlyph(AtlasCanvas& cv, PhobosFont font, int cp, int ref_cp, float x0, float top, float x1, float base,
                   bool lum_mode, u8 fr, u8 fg, u8 fb, u8 fa) {
    const stbtt_fontinfo& fi = Pack().Get(font);
    const int gid = stbtt_FindGlyphIndex(&fi, cp);
    int gx0 = 0, gx1 = 0, rx0 = 0, rx1 = 0;
    if (!GlyphInkX(fi, gid, &gx0, &gx1)) return;
    if (!GlyphInkX(fi, stbtt_FindGlyphIndex(&fi, ref_cp), &rx0, &rx1)) {
        rx0 = gx0;
        rx1 = gx1;
    }
    const float box_w = x1 - x0;
    const float sy = (base - top) / kCapU;
    float sx = box_w / float(rx1 - rx0);
    // Advance box centered on the cell (sidebearings place narrow glyphs and punctuation);
    // a glyph wider than the cell is squeezed to it and its ink centered instead.
    int adv = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(&fi, gid, &adv, &lsb);
    float ox = (x0 + x1) * 0.5f - float(adv) * sx * 0.5f;
    if (float(gx1 - gx0) * sx > box_w) {
        sx = box_w / float(gx1 - gx0);
        ox = x0 - float(gx0) * sx;
    }
    // The original pixel fonts never leave their cap box, so clip to it (keeps packed cells from bleeding).
    const int cx0 = std::max(0, int(std::floor(x0)) - 1);
    const int cx1 = std::min(cv.w, int(std::ceil(x1)) + 1);
    const int cy0 = std::max(0, int(std::floor(top)));
    const int cy1 = std::min(cv.h, int(std::ceil(base)));
    BlitGlyph(fi, gid, sx, sy, ox, base, cx0, cy0, cx1, cy1,
              [&](int x, int y, u8 cov) {
                  if (lum_mode) cv.BlendLum(x, y, cov, fr, fa);
                  else cv.BlendMask(x, y, cov, fr, fg, fb, fa);
              });
}

/* Draws a string whose INK spans exactly [bx0..bx1] x [by0 (cap top) .. by1 (baseline)], matching the
   original AC2 word sprite's ink box. Glyph gaps come from the font's sidebearings plus `tracking_em`
   (in em, added after every character); `space_em` >= 0 overrides the space advance. If the natural string would need more than kMaxStretch
   horizontal stretch it is centered instead. Beveled mode renders AC2's embossed main-menu titles. */
void DrawStringFitted(AtlasCanvas& cv, PhobosFont font, const std::string& text, float bx0, float by0, float bx1,
                      float by1, float tracking_em, bool lum_mode, u8 fr, u8 fg, u8 fb, u8 fa,
                      bool beveled = false, float space_em = -1.0f) {
    if (text.empty()) return;
    const stbtt_fontinfo& fi = Pack().Get(font);
    const float target_w = std::max(1.0f, bx1 - bx0);
    const float target_h = std::max(1.0f, by1 - by0);
    const float track_u = tracking_em * 1000.0f;

    // Pen positions in font units + overall ink extent.
    std::vector<int> gids(text.size());
    std::vector<float> pen_u(text.size());
    float pen = 0.0f;
    float ink_l = 1e9f, ink_r = -1e9f;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const int gid = stbtt_FindGlyphIndex(&fi, static_cast<unsigned char>(text[i]));
        gids[i] = gid;
        pen_u[i] = pen;
        int gx0 = 0, gx1 = 0;
        if (GlyphInkX(fi, gid, &gx0, &gx1)) {
            ink_l = std::min(ink_l, pen + float(gx0));
            ink_r = std::max(ink_r, pen + float(gx1));
        }
        int adv = 0, lsb = 0;
        stbtt_GetGlyphHMetrics(&fi, gid, &adv, &lsb);
        if (text[i] == ' ' && space_em >= 0.0f) adv = int(std::lround(space_em * 1000.0f));
        pen += float(adv) + track_u;
    }
    if (ink_r <= ink_l) return;

    constexpr float kMaxStretch = 2.5f;
    const float sy = target_h / kCapU;
    float sx = target_w / (ink_r - ink_l);
    if (sx > sy * kMaxStretch) sx = sy * kMaxStretch;
    const float origin_x = bx0 + (target_w - (ink_r - ink_l) * sx) * 0.5f - ink_l * sx;
    const float baseline_y = by1;
    const int cx0 = std::max(0, int(std::floor(bx0)) - 2);
    const int cy0 = std::max(0, int(std::floor(by0)) - 2);
    const int cx1 = std::min(cv.w, int(std::ceil(bx1)) + 2);
    const int cy1 = std::min(cv.h, int(std::ceil(by1)) + 2);

    if (!beveled) {
        for (std::size_t i = 0; i < text.size(); ++i) {
            BlitGlyph(fi, gids[i], sx, sy, origin_x + pen_u[i] * sx, baseline_y, cx0, cy0, cx1, cy1,
                      [&](int x, int y, u8 cov) {
                          if (lum_mode) cv.BlendLum(x, y, cov, fr, fa);
                          else cv.BlendMask(x, y, cov, fr, fg, fb, fa);
                      });
        }
        return;
    }

    // Embossed title mode (GARAGE / ARENA / SHOP / SYSTEM / MAIL / MISSION / VS MODE). Original: 1 px
    // highlight (208) on top/left edges, face 128, 1 px shadow (80) on bottom/right edges; an edge pixel
    // that is both top/left and bottom/right (1 px tips) stays face-colored.
    const int mw = cx1 - cx0;
    const int mh = cy1 - cy0;
    std::vector<u8> mask(std::size_t(mw) * mh, 0);
    for (std::size_t i = 0; i < text.size(); ++i) {
        BlitGlyph(fi, gids[i], sx, sy, origin_x + pen_u[i] * sx, baseline_y, cx0, cy0, cx1, cy1,
                  [&](int x, int y, u8 cov) {
                      u8& dst = mask[std::size_t(y - cy0) * mw + (x - cx0)];
                      dst = std::max(dst, cov);
                  });
    }
    const int bev = std::max(1, int(std::lround(target_h / 16.0f)));  // titles are 16 px tall: 1 original px
    auto sample = [&](int x, int y) -> u8 {
        if (x < 0 || y < 0 || x >= mw || y >= mh) return 0;
        return mask[std::size_t(y) * mw + x];
    };
    for (int y = 0; y < mh; ++y) {
        for (int x = 0; x < mw; ++x) {
            const u8 cov = sample(x, y);
            if (cov == 0) continue;
            const bool hi = sample(x, y - bev) < 128 || sample(x - bev, y) < 128;
            const bool sh = sample(x, y + bev) < 128 || sample(x + bev, y) < 128;
            const u8 l = (hi && !sh) ? 208 : ((sh && !hi) ? 80 : 128);
            const u8 a = u8((u32(cov) * 0x80u + 127u) / 255u);
            cv.Set(cx0 + x, cy0 + y, PackRgba(l, l, l, a));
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

    // Original ink: 11x13 px at the cell's top-left (x+0..11, y+0..13). 'H' spans the full 11 px.
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 21; ++col) {
            const int cp = kLargeGrid[row][col];
            if (cp == 0) continue;
            const float x0 = float(col * 12 * S);
            const float y0 = float(row * 16 * S);
            DrawGridGlyph(cv, PhobosFont::kHud, cp, 'H', x0, y0, x0 + 11.0f * S, y0 + 13.0f * S, true, 128, 128, 128,
                          0x80);
        }
    }

    // 2. Compact Menu Header Font (y=48..72, 21 cols x 3 rows of 12x8 cells): the 12x16 design squashed
    //    to 11x8 px ink (3 px stems, 2 px bars), filling the whole cell height.
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 21; ++col) {
            if (row == 2 && col >= 12) continue;
            const int cp = kLargeGrid[row][col];
            if (cp == 0) continue;
            const float x0 = float(col * 12 * S);
            const float y0 = float((48 + row * 8) * S);
            DrawGridGlyph(cv, PhobosFont::kHud, cp, 'H', x0, y0, x0 + 11.0f * S, y0 + 8.0f * S, true, 128, 128, 128,
                          0x80);
        }
    }

    // 3. Big Metallic Beveled Main Menu Titles (x=96..256, y=72..184) + flat END (x=96..132, y=188..200).
    //    Boxes are the original ink boxes: 16 px tall titles on a 24 px pitch (22 px letters, 2 px gaps),
    //    word space ~6 px (space_em 0.11).
    struct TitleSpec {
        const char* text;
        float x0, y0, x1, y1;
        bool beveled;
    };
    const TitleSpec titles[] = {
        {"GARAGE", 97.0f, 72.0f, 239.0f, 88.0f, true},
        {"ARENA", 97.0f, 88.0f, 215.0f, 104.0f, true},
        {"SHOP", 97.0f, 104.0f, 191.0f, 120.0f, true},
        {"SYSTEM", 97.0f, 120.0f, 239.0f, 136.0f, true},
        {"MAIL", 97.0f, 136.0f, 175.0f, 152.0f, true},
        {"MISSION", 97.0f, 152.0f, 231.0f, 168.0f, true},
        {"VS MODE", 97.0f, 168.0f, 243.0f, 184.0f, true},
        {"END", 96.0f, 188.0f, 132.0f, 200.0f, false},
    };
    for (const TitleSpec& t : titles) {
        DrawStringFitted(cv, PhobosFont::kHud, t.text, t.x0 * S, t.y0 * S, t.x1 * S, t.y1 * S, 0.0f, !t.beveled,
                         128, 128, 128, 0x80, t.beveled, 0.11f);
    }

    // 4. Small Menu Font (x=0..96, y=160..200, 12 cols x 4 rows of 8x8 cells + ' " on row 4):
    //    the 6x7 px caption design (Phobos Display), ink at x+1..7, y+0..7.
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
            const float x0 = float((col * 8 + 1) * S);
            const float y0 = float((160 + row * 8) * S);
            DrawGridGlyph(cv, PhobosFont::kDisplay, cp, 'H', x0, y0, x0 + 6.0f * S, y0 + 7.0f * S, true, 128, 128,
                          128, 0x80);
        }
    }

    return ps2host::texture_pack::MakeImage(std::move(cv.px), u32(cv.w), u32(cv.h));
}

// System B: HUD Sheet #1 (16d76c889260a345) — Giant AP digits, medium/small digits, labels.
std::shared_ptr<const ps2host::texture_pack::Image> BuildHudSheet1(u64 tex0, const u32* clut, int S) {
    AtlasCanvas cv = DecodeAndUpscaleHud256(tex0, clut, S);
    constexpr u8 kHudFg = 160;
    constexpr u8 kHudA = 0x80;

    // Digit cells below are filled edge to edge by the original ink ('0' spans the whole cell width).
    auto fg = [&](PhobosFont f, int cp, int ref, float x0, float y0, float x1, float y1) {
        DrawGridGlyph(cv, f, cp, ref, x0 * S, y0 * S, x1 * S, y1 * S, false, kHudFg, kHudFg, kHudFg, kHudA);
    };
    auto str = [&](PhobosFont f, const char* t, float x0, float y0, float x1, float y1, float track) {
        DrawStringFitted(cv, f, t, x0 * S, y0 * S, x1 * S, y1 * S, track, false, kHudFg, kHudFg, kHudFg, kHudA);
    };

    // 1. Medium HUD digits 0-9 (26x20 each: 0-4 at y=128..148, 5-9 at y=148..168)
    cv.FillRect(0, 128 * S, 130 * S, 168 * S, 0u);
    for (int d = 0; d < 10; ++d) {
        const float x0 = float((d % 5) * 26);
        const float y0 = float(128 + (d / 5) * 20);
        fg(PhobosFont::kHud, '0' + d, '0', x0, y0, x0 + 26.0f, y0 + 20.0f);
    }

    // 2. Giant AP digits 0-9 (36x28 each: 0-3 at y=168..196, 4-9 at y=196..224)
    cv.FillRect(0, 168 * S, 144 * S, 196 * S, 0u);
    cv.FillRect(0, 196 * S, 216 * S, 224 * S, 0u);
    for (int d = 0; d < 10; ++d) {
        const float x0 = float(((d < 4) ? d : (d - 4)) * 36);
        const float y0 = float((d < 4) ? 168 : 196);
        fg(PhobosFont::kHud, '0' + d, '0', x0, y0, x0 + 36.0f, y0 + 28.0f);
    }

    // 3. Small HUD digits row 1 (y=224..237, 11x13 ink in 12-px cells at x=0..120)
    cv.FillRect(0, 224 * S, 120 * S, 237 * S, 0u);
    cv.FillRect(155 * S, 227 * S, 256 * S, 236 * S, 0u);
    cv.FillRect(0, 237 * S, 256 * S, 256 * S, 0u);
    for (int d = 0; d < 10; ++d) {
        const float x0 = float(d * 12);
        fg(PhobosFont::kHud, '0' + d, '0', x0, 224.0f, x0 + 11.0f, 237.0f);
    }
    // Labels right of row 1 (keep x=120..155 compass/degree glyphs upscaled from VRAM): 6x7 caption font.
    str(PhobosFont::kDisplay, "PLAYER", 157.0f, 228.0f, 203.0f, 235.0f, 0.146f);
    fg(PhobosFont::kDisplay, 'K', 'H', 221.0f, 228.0f, 227.0f, 235.0f);
    fg(PhobosFont::kDisplay, 'm', 'H', 229.0f, 228.0f, 235.0f, 235.0f);
    fg(PhobosFont::kDisplay, '/', 'H', 236.0f, 228.0f, 243.0f, 235.0f);
    fg(PhobosFont::kDisplay, 'h', 'H', 245.0f, 228.0f, 251.0f, 235.0f);
    fg(PhobosFont::kDisplay, '.', 'H', 252.0f, 228.0f, 256.0f, 235.0f);

    // 4. Small HUD digits row 2 (y=238..246, 11x8 ink in 12-px cells — primary weapon ammo 180/180!)
    for (int d = 0; d < 10; ++d) {
        const float x0 = float(d * 12);
        fg(PhobosFont::kHud, '0' + d, '0', x0, 238.0f, x0 + 11.0f, 246.0f);
    }
    str(PhobosFont::kHud, "ENEMY", 120.0f, 238.0f, 179.0f, 246.0f, 0.0f);
    str(PhobosFont::kHud, "AP", 184.0f, 238.0f, 207.0f, 246.0f, 0.0f);
    fg(PhobosFont::kHud, 'F', 'H', 208.0f, 238.0f, 219.0f, 246.0f);
    fg(PhobosFont::kHud, '/', 'H', 220.0f, 238.0f, 231.0f, 246.0f);
    fg(PhobosFont::kHud, '%', 'H', 232.0f, 238.0f, 244.0f, 246.0f);
    cv.FillRect(246 * S, 240 * S, 255 * S, 243 * S, PackRgba(kHudFg, kHudFg, kHudFg, kHudA));

    // 5. Tiny HUD digits row 3 (y=248..255, 6x7 ink in 8-px cells — secondary ammo 24/24 & mission time)
    for (int d = 0; d < 10; ++d) {
        const float x0 = float(d * 8 + 1);
        fg(PhobosFont::kDisplay, '0' + d, '0', x0, 248.0f, x0 + 6.0f, 255.0f);
    }
    str(PhobosFont::kDisplay, "MISSION TIME", 81.0f, 248.0f, 159.0f, 255.0f, 0.146f);
    str(PhobosFont::kDisplay, "ENEMY", 153.0f, 248.0f, 191.0f, 255.0f, 0.146f);  // shares its E with TIME
    str(PhobosFont::kDisplay, "SELF", 193.0f, 248.0f, 223.0f, 255.0f, 0.146f);
    str(PhobosFont::kDisplay, "CH", 225.0f, 248.0f, 239.0f, 255.0f, 0.146f);
    cv.FillRect(250 * S, 250 * S, 255 * S, 254 * S, PackRgba(kHudFg, kHudFg, kHudFg, kHudA));

    // 6. Weapon slot knockout bars (x=148..224, y=148..196): dark text cut out of (160,160,160,0x80) fill
    const u32 slot_bg = PackRgba(kHudFg, kHudFg, kHudFg, kHudA);
    // Labels are 7 px knockouts in the caption design; text boxes are the original ink boxes.
    const char* slot_labels[4] = {"ARM UNIT R", "BACK UNIT L", "BACK UNIT R", "INSIDE"};
    const float slot_text_x1[4] = {212.0f, 216.0f, 216.0f, 188.0f};
    for (int i = 0; i < 4; ++i) {
        const int y0 = 148 + i * 12;
        const float x1 = (i == 3) ? 216.0f * S : 224.0f * S;
        cv.FillRect(148 * S, y0 * S, int(x1), (y0 + 12) * S, slot_bg);
        DrawStringFitted(cv, PhobosFont::kDisplay, slot_labels[i], 150.0f * S, float((y0 + 3) * S), slot_text_x1[i] * S,
                         float((y0 + 10) * S), 0.10f, false, 0, 0, 0, 0x80);
    }

    // 7. "ME" label on left (x=0..24, y=112..126), knocked out of the bar.
    cv.FillRect(0, 112 * S, 24 * S, 126 * S, PackRgba(kHudFg, kHudFg, kHudFg, kHudA));
    DrawStringFitted(cv, PhobosFont::kHud, "ME", 2.0f * S, 115.0f * S, 22.0f * S, 125.0f * S, 0.0f, false, 0, 0, 0, 0x80);

    return ps2host::texture_pack::MakeImage(std::move(cv.px), u32(cv.w), u32(cv.h));
}

// System C: HUD Sheet #4 (722c11bc0edd2e61) — PAUSE / MESSAGE / OPERATING / CAMERA / AREMP.
std::shared_ptr<const ps2host::texture_pack::Image> BuildHudSheet4(u64 tex0, const u32* clut, int S) {
    AtlasCanvas cv = DecodeAndUpscaleHud256(tex0, clut, S);
    constexpr u8 kHudFg = 160;
    constexpr u8 kHudA = 0x80;

    // All boxes below are the original ink boxes (cap top .. baseline).
    auto str = [&](PhobosFont f, const char* t, float x0, float y0, float x1, float y1, float track) {
        DrawStringFitted(cv, f, t, x0 * S, y0 * S, x1 * S, y1 * S, track, false, kHudFg, kHudFg, kHudFg, kHudA);
    };
    auto knock = [&](PhobosFont f, const char* t, float x0, float y0, float x1, float y1, float track) {
        DrawStringFitted(cv, f, t, x0 * S, y0 * S, x1 * S, y1 * S, track, false, 0, 0, 0, 0);
    };

    // 1. PAUSE (0..188, 0..28)
    cv.FillRect(0, 0, 188 * S, 28 * S, 0u);
    str(PhobosFont::kHud, "PAUSE", 0.0f, 0.0f, 188.0f, 28.0f, 0.0f);

    // 2. PUSH SELECT TO (0..139) + QUIT MISSION (144..255) on y=28..36 (drawn as two separate sprites!)
    cv.FillRect(0, 28 * S, 256 * S, 36 * S, 0u);
    str(PhobosFont::kHud, "PUSH SELECT TO", 0.0f, 28.0f, 139.0f, 36.0f, 0.0f);
    str(PhobosFont::kHud, "QUIT MISSION", 144.0f, 28.0f, 255.0f, 36.0f, 0.0f);

    // 3. QUIT VERSUS (0..116, 36..44) & REPLAY (0..80, 44..52): same 11x8 heavy design as above.
    cv.FillRect(0, 36 * S, 116 * S, 52 * S, 0u);
    str(PhobosFont::kHud, "QUIT VERSUS", 0.0f, 36.0f, 115.0f, 44.0f, 0.0f);
    str(PhobosFont::kHud, "REPLAY", 0.0f, 44.0f, 71.0f, 52.0f, 0.0f);

    // 4. YES (117..186, 36..52) & NO (187..235, 36..52)
    cv.FillRect(116 * S, 36 * S, 236 * S, 52 * S, 0u);
    str(PhobosFont::kHud, "YES", 117.0f, 36.0f, 187.0f, 52.0f, 0.0f);
    str(PhobosFont::kHud, "NO", 189.0f, 36.0f, 235.0f, 52.0f, 0.0f);

    // 5. MESSAGE knockout label inside chamfered bar (112..228, 172..188)
    cv.FillRect(118 * S, 175 * S, 206 * S, 185 * S, PackRgba(kHudFg, kHudFg, kHudFg, kHudA));
    knock(PhobosFont::kHud, "MESSAGE", 120.0f, 176.0f, 203.0f, 184.0f, 0.0f);

    // 6. OPERATING knockout label inside box (108..216, 196..212)
    cv.FillRect(111 * S, 199 * S, 213 * S, 209 * S, PackRgba(kHudFg, kHudFg, kHudFg, kHudA));
    knock(PhobosFont::kHud, "OPERATING", 112.0f, 200.0f, 211.0f, 208.0f, 0.0f);

    // 7. Bottom camera / telemetry strings (y=212..256): 6x7 px caption design, 2 px gaps.
    cv.FillRect(0, 212 * S, 256 * S, 220 * S, 0u);
    cv.FillRect(0, 220 * S, 204 * S, 228 * S, 0u);
    cv.FillRect(0, 228 * S, 184 * S, 236 * S, 0u);
    cv.FillRect(0, 236 * S, 140 * S, 256 * S, 0u);

    str(PhobosFont::kDisplay, "CAMERA COORDINATES", 1.0f, 212.0f, 135.0f, 219.0f, 0.146f);
    str(PhobosFont::kDisplay, "CAMERA ANGLE", 137.0f, 212.0f, 227.0f, 219.0f, 0.146f);
    str(PhobosFont::kDisplay, "XYZ", 229.0f, 212.0f, 251.0f, 219.0f, 0.146f);
    str(PhobosFont::kDisplay, "ZOOM FACTOR", 1.0f, 220.0f, 83.0f, 227.0f, 0.146f);
    str(PhobosFont::kDisplay, "PRESENT LOCATION", 85.0f, 220.0f, 203.0f, 227.0f, 0.146f);
    str(PhobosFont::kHud, "OUTER TEMPERATURE", 0.0f, 228.0f, 184.0f, 236.0f, 0.0f);
    str(PhobosFont::kHud, "AREMP", 1.0f, 236.0f, 139.0f, 256.0f, 0.0f);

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
            const float x0 = float((124 + col * 12) * S);
            const float y0 = float((44 + row * 8) * S);
            DrawGridGlyph(cv, PhobosFont::kHud, kHudAlpha[row][col], 'H', x0, y0, x0 + 11.0f * S, y0 + 8.0f * S,
                          false, kHudFg, kHudFg, kHudFg, kHudA);
        }
    }
    DrawStringFitted(cv, PhobosFont::kDisplay, "REMNANTS of ENEMIES", 141.0f * S, 68.0f * S, 256.0f * S, 75.0f * S,
                     0.0f, false, kHudFg, kHudFg, kHudFg, kHudA);

    // 2. Ammo digits 0-9 + ∞ (x=0..140, y=128..138): 10x8 px ink at x+1, y+1.
    cv.FillRect(0, 128 * S, 140 * S, 140 * S, 0u);
    for (int d = 0; d < 10; ++d) {
        const float x0 = float((d * 12 + 1) * S);
        DrawGridGlyph(cv, PhobosFont::kHud, '0' + d, '0', x0, 129.0f * S, x0 + 10.0f * S, 137.0f * S, false, kHudHi,
                      kHudHi, kHudHi, kHudA);
    }
    DrawGridGlyph(cv, PhobosFont::kHud, 0x221E, 0x221E, 121.0f * S, 129.0f * S, 139.0f * S, 137.0f * S, false, kHudHi,
                  kHudHi, kHudHi, kHudA);

    // Helper for AC2 flanked HUD warning strips (gray wing bars + dark text center + bright text).
    // [tx0, tx1] x [y0+1, y0+9] is the original text ink box.
    auto draw_warning_strip = [&](int sx0, int sx1, int y0, int bx0, int bx1, int tx0, int tx1, const char* label) {
        const int y1 = y0 + 10;
        cv.FillRect(sx0 * S, y0 * S, sx1 * S, y1 * S, PackRgba(0, 0, 0, kHudA));
        cv.FillRect(sx0 * S, (y0 + 1) * S, (bx0 - 2) * S, (y1 - 1) * S, PackRgba(kHudBar, kHudBar, kHudBar, kHudA));
        cv.FillRect((bx1 + 2) * S, (y0 + 1) * S, sx1 * S, (y1 - 1) * S, PackRgba(kHudBar, kHudBar, kHudBar, kHudA));
        DrawStringFitted(cv, PhobosFont::kHud, label, float(tx0 * S), float((y0 + 1) * S), float(tx1 * S),
                         float((y1 - 1) * S), 0.0f, false, kHudHi, kHudHi, kHudHi, kHudA);
    };

    // 3. Right warning strips (x=144..255, y=80..140)
    draw_warning_strip(144, 255, 80, 185, 213, 186, 213, "HIT");
    draw_warning_strip(144, 255, 90, 164, 234, 164, 235, "DAMAGE");
    draw_warning_strip(144, 255, 100, 156, 242, 156, 243, "CHARGING");
    draw_warning_strip(144, 255, 110, 150, 249, 150, 250, "ARMOR LOW");
    draw_warning_strip(144, 255, 120, 158, 240, 158, 241, "DESTROY");
    draw_warning_strip(144, 255, 130, 171, 229, 171, 230, "GUARD");

    // 4. Left warning strips (x=0..167, y=144..254)
    draw_warning_strip(0, 167, 144, 16, 151, 16, 152, "SYSTEM ERROR");
    draw_warning_strip(0, 167, 154, 37, 131, 37, 132, "OPTIMIZING");
    draw_warning_strip(0, 167, 164, 22, 145, 22, 146, "RADAR ERROR");
    draw_warning_strip(0, 167, 174, 34, 133, 34, 134, "FCS ERROR");
    draw_warning_strip(0, 167, 184, 23, 145, 23, 146, "DANGER HEAT");
    draw_warning_strip(0, 167, 194, 20, 147, 20, 148, "OUT PUT DOWN");
    draw_warning_strip(0, 167, 204, 7, 160, 7, 161, "LIMITER RELEASE");
    draw_warning_strip(0, 167, 214, 46, 121, 46, 122, "OB DOWN");
    draw_warning_strip(0, 167, 224, 26, 141, 26, 142, "DRIVE ERROR");
    draw_warning_strip(0, 167, 234, 22, 145, 22, 146, "ENERGY DOWN");
    draw_warning_strip(0, 167, 244, 22, 145, 22, 146, "NONE LOCKED");

    // 5. Right status indicators (EXTENSION OPERATING, LEAVING AREA, LOCKED, OVER BOOST)
    // Text boxes are the original ink boxes: 6x8 px glyphs with 2 px bars (heavy design, 1 px gaps).
    cv.FillRect(169 * S, 144 * S, 229 * S, 163 * S, 0u);
    auto hi = [&](const char* t, float x0, float y0, float x1, float y1) {
        DrawStringFitted(cv, PhobosFont::kHud, t, x0 * S, y0 * S, x1 * S, y1 * S, 0.06f, false, kHudHi, kHudHi, kHudHi,
                         kHudA);
    };
    auto knock = [&](const char* t, float x0, float y0, float x1, float y1) {
        DrawStringFitted(cv, PhobosFont::kHud, t, x0 * S, y0 * S, x1 * S, y1 * S, 0.06f, false, 0, 0, 0, kHudA);
    };
    hi("EXTENSION", 169.0f, 145.0f, 230.0f, 153.0f);
    hi("OPERATING", 170.0f, 155.0f, 229.0f, 163.0f);

    // LEAVING AREA (knockout on bright card)
    cv.FillRect(171 * S, 178 * S, 215 * S, 197 * S, PackRgba(kHudHi, kHudHi, kHudHi, kHudA));
    knock("LEAVING", 171.0f, 179.0f, 214.0f, 186.0f);
    knock("AREA", 179.0f, 188.0f, 206.0f, 195.0f);

    // LOCKED (knockout on bright card)
    cv.FillRect(171 * S, 201 * S, 215 * S, 211 * S, PackRgba(kHudHi, kHudHi, kHudHi, kHudA));
    knock("LOCKED", 172.0f, 203.0f, 213.0f, 210.0f);

    // OVER BOOST: bright text on the clear interior of the (VRAM-preserved) bright frame.
    cv.FillRect(171 * S, 219 * S, 213 * S, 238 * S, 0u);
    hi("OVER", 177.0f, 220.0f, 208.0f, 228.0f);
    hi("BOOST", 173.0f, 230.0f, 212.0f, 238.0f);

    return ps2host::texture_pack::MakeImage(std::move(cv.px), u32(cv.w), u32(cv.h));
}

// ------------------------------------------------------------------ System E & F: Dynamic Glyphs (Sx: 64..128px)

/* Body-font placement shared by the dynamic menu glyphs and the mission dialogue font (Phobos UI).
   Cap height maps to cap_px with the baseline on `baseline`; glyphs keep the font's own widths
   (times x_stretch), are squeezed only beyond max_ink_w, and their advance box is centered on center_x.
   Coverage goes through a mild tone curve (cov^kInkGamma) that matches the original's AA weight
   without widening the 4K edge. */
constexpr float kInkGamma = 0.78f;

void DrawBodyGlyph(AtlasCanvas& cv, PhobosFont font, int cp, float cap_px, float baseline, float x_stretch,
                   float center_x, float max_ink_w, int cx0, int cy0, int cx1, int cy1) {
    const stbtt_fontinfo& fi = Pack().Get(font);
    const int gid = stbtt_FindGlyphIndex(&fi, cp);
    int gx0 = 0, gx1 = 0;
    if (!GlyphInkX(fi, gid, &gx0, &gx1)) return;
    const float sy = cap_px / kCapU;
    float sx = sy * x_stretch;
    if (float(gx1 - gx0) * sx > max_ink_w) sx = max_ink_w / float(gx1 - gx0);
    // The advance box is centered on the cell, so sidebearings decide where the ink sits
    // (symmetric for letters; punctuation like . , ' ` may sit left or right like the original).
    int adv = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(&fi, gid, &adv, &lsb);
    const float ox = center_x - float(adv) * sx * 0.5f;
    BlitGlyph(fi, gid, sx, sy, ox, baseline, cx0, cy0, cx1, cy1, [&](int x, int y, u8 cov) {
        const u8 v = u8(std::clamp(int(std::lround(std::pow(float(cov) / 255.0f, kInkGamma) * 255.0f)), 0, 255));
        cv.Set(x, y, PackRgba(v, v, v, 0x80));
    });
}

/* Rasterizes a single dynamic menu glyph (F_00234630 / F_002487C8) into an Sx RGBA8
   tile representing the 32x32 PSMT4 scratch slot (TBP=0x2D40).
   Matches CLUT 4ae8e18aabfa95ac: constant alpha=0x80, luminance=coverage (used for both
   subtractive drop-shadow pass ALPHA=0x42 and additive foreground pass ALPHA=0x48). */
std::shared_ptr<const ps2host::texture_pack::Image> RenderMenuDynGlyph(int cp, bool full_width, int S) {
    AtlasCanvas cv(32 * S, 32 * S, PackRgba(0, 0, 0, 0x80));
    if (stbtt_FindGlyphIndex(&Pack().Get(PhobosFont::kUi), cp) == 0) return nullptr;

    // Measured AC2 metrics (ink coverage, original pixels):
    // Half-width 12x24 cell: cap top y=3.47, baseline y=18.13 (cap 14.66), ink centered on x=5.95, <= 10.8 wide.
    // Full-width 24x24 cell: cap top y=3.0, baseline y=19.4 (cap 16.4), ~1.62x wider letterforms
    //   than the half-width design, ink centered on x=11.5, <= 21.5 wide.
    if (full_width) {
        // Full-width Latin lowercase is drawn ~14% taller than the caps (x-height 13.7 px, ascender 19 px).
        const float lc = (cp >= 'a' && cp <= 'z') ? 1.14f : 1.0f;
        DrawBodyGlyph(cv, PhobosFont::kWide, cp, 16.4f * lc * S, 19.4f * S, 1.58f / lc, 12.0f * S, 21.5f * S, 0, 0,
                      24 * S, 24 * S);
    } else {
        DrawBodyGlyph(cv, PhobosFont::kUi, cp, 14.66f * S, 18.13f * S, 1.0f, 5.95f * S, 10.8f * S, 0, 0, 12 * S,
                      24 * S);
    }
    return ps2host::texture_pack::MakeImage(std::move(cv.px), u32(cv.w), u32(cv.h));
}

/* Rasterizes a pair of mission-dialogue glyphs (F_00198D80) into an Sx RGBA8 tile
   representing the 32x32 PSMT4 slot (TBP=0x3A60): ch0 at [0..10, 0..20], ch1 at [10..20, 0..20].
   Matches CLUT 7ff06e49ed18af66: alpha=0 where cov==0, (cov, cov, cov, 0x80) where cov>0. */
std::shared_ptr<const ps2host::texture_pack::Image> RenderMsgPairGlyphs(int cp0, int cp1, int S) {
    AtlasCanvas cv(32 * S, 32 * S, 0u);
    // Measured AC2 mission dialogue metrics (10x20 cell): cap top y=2.0, baseline y=15.13 (cap 13.1),
    // same design as the body font but lowercase ~12% narrower; ink centered on x=5.15, <= 9.4 wide.
    const int cps[2] = {cp0, cp1};
    for (int slot = 0; slot < 2; ++slot) {
        const int cp = cps[slot];
        if (cp < 0x21 || cp > 0x7E) continue;
        const float stretch = (cp >= 'a' && cp <= 'z') ? 0.88f : 1.0f;
        DrawBodyGlyph(cv, PhobosFont::kUi, cp, 13.1f * S, 15.13f * S, stretch, (slot * 10 + 5.15f) * S, 9.4f * S,
                      slot * 10 * S, 0, (slot + 1) * 10 * S, 20 * S);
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
