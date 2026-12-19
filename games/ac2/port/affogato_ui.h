/*
 * Armored Core 2 (Phobos): Shared native Affogato UI engine.
 *
 * Powers both the pre-launch Affogato window (launcher.cpp) and the in-game
 * F9 settings panel (settings_panel.cpp), sharing the exact same palette,
 * Orbitron/Rajdhani TrueType font bank, chamfered panel primitives, animated
 * hexagonal tunnel backdrop, and settings.json catalog/bindings.
 */

#ifndef AC2_PORT_AFFOGATO_UI_H
#define AC2_PORT_AFFOGATO_UI_H

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "prompts.h"
#include "ps2host/run.h"
#include "ps2rt/types.h"

namespace ac2::ui {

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
constexpr Rgba kMars2     = {196, 59, 24, 255};
constexpr Rgba kAmber     = {255, 210, 58, 255};
constexpr Rgba kOk        = {76, 255, 138, 255};
constexpr Rgba kDarkText  = {2, 16, 24, 255};
constexpr Rgba kWell      = {2, 10, 18, 215};
constexpr Rgba kWhite     = {255, 255, 255, 255};
constexpr Rgba kGlyphBg     = {11, 26, 40, 255};
constexpr Rgba kGlyphLip    = {24, 92, 122, 255};
constexpr Rgba kGlyphX      = {90, 176, 255, 255};
constexpr Rgba kGlyphO      = {255, 75, 92, 255};
constexpr Rgba kGlyphTri    = {63, 224, 154, 255};
constexpr Rgba kGlyphXboxA  = {92, 224, 96, 255};
constexpr Rgba kGlyphXboxB  = {248, 92, 92, 255};
constexpr Rgba kGlyphXboxY  = {248, 214, 72, 255};
constexpr Rgba kGlyphSwitch = {246, 250, 255, 255};

constexpr Rgba WithAlpha(Rgba c, u8 a) { return {c.r, c.g, c.b, a}; }

inline u32 PackBgra(u8 r, u8 g, u8 b) {
    return 0xFF000000u | (u32(r) << 16) | (u32(g) << 8) | u32(b);
}

inline std::string ToUpper(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(char(std::toupper(c)));
    return out;
}

inline std::string ToLower(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(char(std::tolower(c)));
    return out;
}

inline bool IsOnValue(const std::string& v) {
    const std::string low = ToLower(v);
    return low == "on" || low == "1" || low == "true" || low == "yes";
}

struct RectF {
    float x = 0, y = 0, w = 0, h = 0;
    bool Contains(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; }
};

// ------------------------------------------------------------------ 2D software canvas

struct Canvas {
    int w = 0, h = 0;
    std::vector<u32>* pixels = nullptr;

    static inline u32 BlendPixel(u32 dst, u8 r, u8 g, u8 b, u8 a) {
        if (a == 255) return PackBgra(r, g, b);
        const u32 dr = (dst >> 16) & 0xFFu;
        const u32 dg = (dst >> 8) & 0xFFu;
        const u32 db = dst & 0xFFu;
        const u32 inv = 255u - u32(a);
        const u8 or_ = u8((dr * inv + u32(r) * u32(a) + 127u) / 255u);
        const u8 og = u8((dg * inv + u32(g) * u32(a) + 127u) / 255u);
        const u8 ob = u8((db * inv + u32(b) * u32(a) + 127u) / 255u);
        return PackBgra(or_, og, ob);
    }

    void Blend(int x, int y, u8 r, u8 g, u8 b, u8 a) {
        if (x < 0 || y < 0 || x >= w || y >= h || a == 0) return;
        u32& dst = (*pixels)[std::size_t(y) * std::size_t(w) + std::size_t(x)];
        dst = BlendPixel(dst, r, g, b, a);
    }

    void Blend(int x, int y, Rgba c) { Blend(x, y, c.r, c.g, c.b, c.a); }

    void FillRect(int x0, int y0, int rw, int rh, Rgba c) {
        if (c.a == 0 || rw <= 0 || rh <= 0) return;
        const int x1 = std::min(w, x0 + rw);
        const int y1 = std::min(h, y0 + rh);
        x0 = std::max(0, x0);
        y0 = std::max(0, y0);
        if (x0 >= x1 || y0 >= y1) return;
        u32* base = pixels->data();
        if (c.a == 255) {
            const u32 solid = PackBgra(c.r, c.g, c.b);
            for (int y = y0; y < y1; ++y) {
                std::fill_n(base + std::size_t(y) * std::size_t(w) + std::size_t(x0), std::size_t(x1 - x0), solid);
            }
            return;
        }
        for (int y = y0; y < y1; ++y) {
            u32* row = base + std::size_t(y) * std::size_t(w);
            for (int x = x0; x < x1; ++x) row[x] = BlendPixel(row[x], c.r, c.g, c.b, c.a);
        }
    }

    void FillRectGradH(int x0, int y0, int rw, int rh, Rgba left, Rgba right) {
        if (rw <= 0 || rh <= 0) return;
        const int cx0 = std::max(0, x0), cx1 = std::min(w, x0 + rw);
        const int cy0 = std::max(0, y0), cy1 = std::min(h, y0 + rh);
        if (cx0 >= cx1 || cy0 >= cy1) return;
        const float denom = float(std::max(1, rw - 1));
        u32* base = pixels->data();
        for (int x = cx0; x < cx1; ++x) {
            const float t = float(x - x0) / denom;
            const Rgba c{
                u8(left.r + (right.r - left.r) * t + 0.5f),
                u8(left.g + (right.g - left.g) * t + 0.5f),
                u8(left.b + (right.b - left.b) * t + 0.5f),
                u8(left.a + (right.a - left.a) * t + 0.5f),
            };
            if (c.a == 0) continue;
            for (int y = cy0; y < cy1; ++y) {
                u32& dst = base[std::size_t(y) * std::size_t(w) + std::size_t(x)];
                dst = BlendPixel(dst, c.r, c.g, c.b, c.a);
            }
        }
    }

    void FillRectGradV(int x0, int y0, int rw, int rh, Rgba top, Rgba bot) {
        if (rw <= 0 || rh <= 0) return;
        const int cx0 = std::max(0, x0), cx1 = std::min(w, x0 + rw);
        const int cy0 = std::max(0, y0), cy1 = std::min(h, y0 + rh);
        if (cx0 >= cx1 || cy0 >= cy1) return;
        const float denom = float(std::max(1, rh - 1));
        u32* base = pixels->data();
        for (int y = cy0; y < cy1; ++y) {
            const float t = float(y - y0) / denom;
            const Rgba c{
                u8(top.r + (bot.r - top.r) * t + 0.5f),
                u8(top.g + (bot.g - top.g) * t + 0.5f),
                u8(top.b + (bot.b - top.b) * t + 0.5f),
                u8(top.a + (bot.a - top.a) * t + 0.5f),
            };
            if (c.a == 0) continue;
            u32* row = base + std::size_t(y) * std::size_t(w);
            if (c.a == 255) {
                std::fill_n(row + cx0, std::size_t(cx1 - cx0), PackBgra(c.r, c.g, c.b));
            } else {
                for (int x = cx0; x < cx1; ++x) row[x] = BlendPixel(row[x], c.r, c.g, c.b, c.a);
            }
        }
    }

    void StrokeRect(int x0, int y0, int rw, int rh, Rgba c, int thickness = 1) {
        if (rw <= 0 || rh <= 0) return;
        FillRect(x0, y0, rw, thickness, c);
        FillRect(x0, y0 + rh - thickness, rw, thickness, c);
        FillRect(x0, y0 + thickness, thickness, std::max(0, rh - 2 * thickness), c);
        FillRect(x0 + rw - thickness, y0 + thickness, thickness, std::max(0, rh - 2 * thickness), c);
    }

    void StrokeDashedRect(int x0, int y0, int rw, int rh, Rgba c, int dash = 5, int gap = 3, int thickness = 1) {
        const int period = std::max(1, dash + gap);
        const int th = std::max(1, thickness);
        for (int i = 0; i < rw; i += period) {
            const int seg = std::min(dash, rw - i);
            FillRect(x0 + i, y0, seg, th, c);
            FillRect(x0 + i, y0 + rh - th, seg, th, c);
        }
        for (int i = 0; i < rh; i += period) {
            const int seg = std::min(dash, rh - i);
            FillRect(x0, y0 + i, th, seg, c);
            FillRect(x0 + rw - th, y0 + i, th, seg, c);
        }
    }

    // Scanline-bounded distance-based anti-aliased line segment (fast even for long diagonals).
    void DrawLineAA(float x0, float y0, float x1, float y1, Rgba c, float thickness = 1.0f) {
        if (c.a == 0) return;
        const float dx = x1 - x0, dy = y1 - y0;
        const float len2 = dx * dx + dy * dy;
        if (len2 < 1e-4f) return;
        const float half = thickness * 0.5f;
        const float outer = half + 0.5f;
        const float outer2 = outer * outer;
        const float pad = half + 1.25f;
        const int bx0 = std::max(0, int(std::floor(std::min(x0, x1) - pad)));
        const int bx1 = std::min(w - 1, int(std::ceil(std::max(x0, x1) + pad)));
        const int min_y = std::max(0, int(std::floor(std::min(y0, y1) - pad)));
        const int max_y = std::min(h - 1, int(std::ceil(std::max(y0, y1) + pad)));
        if (bx0 > bx1 || min_y > max_y) return;

        const float inv_len2 = 1.0f / len2;
        const float abs_dy = std::fabs(dy);
        const bool narrow_x = abs_dy > 1e-2f;
        const float inv_dy = narrow_x ? (dx / dy) : 0.0f;
        const float x_span = narrow_x ? pad * (std::sqrt(len2) / abs_dy) + pad : 0.0f;
        u32* base = pixels->data();

        for (int y = min_y; y <= max_y; ++y) {
            const float py = float(y) + 0.5f;
            int rx0 = bx0, rx1 = bx1;
            if (narrow_x) {
                const float xc = x0 + (py - y0) * inv_dy;
                rx0 = std::max(bx0, int(std::floor(xc - x_span)));
                rx1 = std::min(bx1, int(std::ceil(xc + x_span)));
                if (rx0 > rx1) continue;
            }
            u32* row = base + std::size_t(y) * std::size_t(w);
            const float py_y0 = py - y0;
            const float py_term = py_y0 * dy;
            for (int x = rx0; x <= rx1; ++x) {
                const float px = float(x) + 0.5f;
                const float t = std::clamp(((px - x0) * dx + py_term) * inv_len2, 0.0f, 1.0f);
                const float ddx = px - (x0 + t * dx);
                const float ddy = py - (y0 + t * dy);
                const float dist2 = ddx * ddx + ddy * ddy;
                if (dist2 >= outer2) continue;
                const float cov = std::min(1.0f, outer - std::sqrt(dist2));
                const u8 a = u8(float(c.a) * cov + 0.5f);
                if (a > 0) row[x] = BlendPixel(row[x], c.r, c.g, c.b, a);
            }
        }
    }

    struct Pt {
        float x, y;
    };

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
        if (iy0 > iy1) return;
        std::vector<float> xs;
        xs.reserve(std::size_t(n));
        u32* base = pixels->data();
        const float inv_gw = 1.0f / std::max(1.0f, gx1 - gx0);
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
            u32* row = base + std::size_t(y) * std::size_t(w);
            for (std::size_t k = 0; k + 1 < xs.size(); k += 2) {
                const float fx0 = xs[k], fx1 = xs[k + 1];
                const int ix0 = std::max(0, int(std::floor(fx0)));
                const int ix1 = std::min(w - 1, int(std::ceil(fx1)));
                if (ix0 > ix1) continue;
                if (!grad_right) {
                    if (c.a == 0) continue;
                    const int mid0 = std::max(ix0, int(std::ceil(fx0)));
                    const int mid1 = std::min(ix1 + 1, int(std::floor(fx1)));
                    for (int x = ix0; x < std::min(mid0, ix1 + 1); ++x) {
                        const float cov = std::clamp(std::min(fx1, float(x) + 1.0f) - std::max(fx0, float(x)), 0.0f, 1.0f);
                        const u8 a = u8(float(c.a) * cov + 0.5f);
                        if (a > 0) row[x] = BlendPixel(row[x], c.r, c.g, c.b, a);
                    }
                    if (mid0 < mid1) {
                        if (c.a == 255) {
                            std::fill_n(row + mid0, std::size_t(mid1 - mid0), PackBgra(c.r, c.g, c.b));
                        } else {
                            for (int x = mid0; x < mid1; ++x) row[x] = BlendPixel(row[x], c.r, c.g, c.b, c.a);
                        }
                    }
                    for (int x = std::max(mid1, ix0); x <= ix1; ++x) {
                        const float cov = std::clamp(std::min(fx1, float(x) + 1.0f) - std::max(fx0, float(x)), 0.0f, 1.0f);
                        const u8 a = u8(float(c.a) * cov + 0.5f);
                        if (a > 0) row[x] = BlendPixel(row[x], c.r, c.g, c.b, a);
                    }
                } else {
                    for (int x = ix0; x <= ix1; ++x) {
                        const float left = std::max(fx0, float(x));
                        const float right = std::min(fx1, float(x) + 1.0f);
                        const float cov = std::clamp(right - left, 0.0f, 1.0f);
                        if (cov <= 0.0f) continue;
                        const float gt = std::clamp((float(x) - gx0) * inv_gw, 0.0f, 1.0f);
                        const u8 r = u8(c.r + (grad_right->r - c.r) * gt + 0.5f);
                        const u8 g = u8(c.g + (grad_right->g - c.g) * gt + 0.5f);
                        const u8 b = u8(c.b + (grad_right->b - c.b) * gt + 0.5f);
                        const u8 ca = u8(c.a + (grad_right->a - c.a) * gt + 0.5f);
                        const u8 a = u8(float(ca) * cov + 0.5f);
                        if (a > 0) row[x] = BlendPixel(row[x], r, g, b, a);
                    }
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
        if (c.a == 0) return;
        const int x0 = std::max(0, int(std::floor(cx - radius - 1.0f)));
        const int x1 = std::min(w - 1, int(std::ceil(cx + radius + 1.0f)));
        const int y0 = std::max(0, int(std::floor(cy - radius - 1.0f)));
        const int y1 = std::min(h - 1, int(std::ceil(cy + radius + 1.0f)));
        const float outer = radius + 0.5f;
        const float outer2 = outer * outer;
        const float inner = std::max(0.0f, radius - 0.5f);
        const float inner2 = inner * inner;
        u32* base = pixels->data();
        for (int y = y0; y <= y1; ++y) {
            const float dy = float(y) + 0.5f - cy;
            const float dy2 = dy * dy;
            u32* row = base + std::size_t(y) * std::size_t(w);
            for (int x = x0; x <= x1; ++x) {
                const float dx = float(x) + 0.5f - cx;
                const float d2 = dx * dx + dy2;
                if (d2 >= outer2) continue;
                if (d2 <= inner2) {
                    row[x] = BlendPixel(row[x], c.r, c.g, c.b, c.a);
                } else {
                    const float cov = std::clamp(outer - std::sqrt(d2), 0.0f, 1.0f);
                    const u8 a = u8(float(c.a) * cov + 0.5f);
                    if (a > 0) row[x] = BlendPixel(row[x], c.r, c.g, c.b, a);
                }
            }
        }
    }

    void StrokeCircleAA(float cx, float cy, float radius, Rgba c, float thickness = 1.5f) {
        if (c.a == 0) return;
        const float half = thickness * 0.5f;
        const float outer = radius + half + 0.5f;
        const float inner = std::max(0.0f, radius - half - 0.5f);
        const float outer2 = outer * outer;
        const float inner2 = inner * inner;
        const int x0 = std::max(0, int(std::floor(cx - outer - 1.0f)));
        const int x1 = std::min(w - 1, int(std::ceil(cx + outer + 1.0f)));
        const int y0 = std::max(0, int(std::floor(cy - outer - 1.0f)));
        const int y1 = std::min(h - 1, int(std::ceil(cy + outer + 1.0f)));
        u32* base = pixels->data();
        for (int y = y0; y <= y1; ++y) {
            const float dy = float(y) + 0.5f - cy;
            const float dy2 = dy * dy;
            u32* row = base + std::size_t(y) * std::size_t(w);
            for (int x = x0; x <= x1; ++x) {
                const float dx = float(x) + 0.5f - cx;
                const float d2 = dx * dx + dy2;
                if (d2 >= outer2 || d2 <= inner2) continue;
                const float d = std::fabs(std::sqrt(d2) - radius);
                const float cov = std::clamp(half + 0.5f - d, 0.0f, 1.0f);
                const u8 a = u8(float(c.a) * cov + 0.5f);
                if (a > 0) row[x] = BlendPixel(row[x], c.r, c.g, c.b, a);
            }
        }
    }

    void DrawChamferPanel(float x, float y, float pw, float ph, float cut, Rgba fill, Rgba border,
                          bool top_left_accent = true, float scale = 1.0f) {
        const Pt poly[6] = {
            {x + cut, y},
            {x + pw, y},
            {x + pw, y + ph - cut},
            {x + pw - cut, y + ph},
            {x, y + ph},
            {x, y + cut},
        };
        FillPolygon(poly, 6, fill);
        StrokePolygon(poly, 6, border, std::max(1.0f, 1.15f * scale));
        if (top_left_accent) {
            const float arm = cut * 1.15f;
            const float accent_thick = std::max(1.5f, 2.0f * scale);
            DrawLineAA(x + cut, y, x + cut + arm, y, kIce, accent_thick);
            DrawLineAA(x, y + cut, x + cut, y, kIce, accent_thick);
            DrawLineAA(x, y + cut, x, y + cut + arm, kIce, accent_thick);
        }
    }

    // Bottom-right cut menu item (matches .mi in launcher/ui/index.html).
    void DrawMenuCutBox(float x, float y, float bw, float bh, float cut, Rgba fill_l, Rgba fill_r, Rgba border,
                        float border_thick = 1.1f) {
        const Pt poly[5] = {
            {x, y},
            {x + bw, y},
            {x + bw, y + bh - cut},
            {x + bw - cut, y + bh},
            {x, y + bh},
        };
        FillPolygon(poly, 5, fill_l, &fill_r, x, x + bw);
        StrokePolygon(poly, 5, border, border_thick);
    }

    void DrawSlantBox(float x, float y, float bw, float bh, float slant, Rgba fill, Rgba border,
                      float border_thick = 1.1f, const Rgba* grad_right = nullptr) {
        const Pt poly[4] = {
            {x + slant, y},
            {x + bw, y},
            {x + bw - slant, y + bh},
            {x, y + bh},
        };
        FillPolygon(poly, 4, fill, grad_right, x, x + bw);
        StrokePolygon(poly, 4, border, border_thick);
    }

    void DrawRightSlantBox(float x, float y, float bw, float bh, float slant, Rgba fill_l, Rgba fill_r, Rgba border,
                           float border_thick = 1.1f) {
        const Pt poly[4] = {
            {x, y},
            {x + bw, y},
            {x + bw - slant, y + bh},
            {x, y + bh},
        };
        FillPolygon(poly, 4, fill_l, &fill_r, x, x + bw);
        StrokePolygon(poly, 4, border, border_thick);
    }

    // Fast 1:1 RGBA alpha-blended sprite blit (for pre-scaled brand icons & patches).
    void BlitRgba1To1(int dx, int dy, const u8* src, int sw, int sh) {
        if (!src || sw <= 0 || sh <= 0) return;
        const int x0 = std::max(0, dx);
        const int y0 = std::max(0, dy);
        const int x1 = std::min(w, dx + sw);
        const int y1 = std::min(h, dy + sh);
        if (x0 >= x1 || y0 >= y1) return;
        u32* base = pixels->data();
        for (int y = y0; y < y1; ++y) {
            const u8* srow = src + std::size_t(y - dy) * std::size_t(sw) * 4u + std::size_t(x0 - dx) * 4u;
            u32* drow = base + std::size_t(y) * std::size_t(w) + std::size_t(x0);
            const int count = x1 - x0;
            for (int i = 0; i < count; ++i) {
                const u8 a = srow[3];
                if (a != 0) drow[i] = BlendPixel(drow[i], srow[0], srow[1], srow[2], a);
                srow += 4;
            }
        }
    }

    // Bilinear alpha-blended RGBA image blit (for Phobos icon & mission patch).
    void BlitRgba(float dx, float dy, float dw, float dh, const u8* src, int sw, int sh, float opacity = 1.0f) {
        if (!src || sw <= 0 || sh <= 0 || dw <= 0.0f || dh <= 0.0f) return;
        const int x0 = std::max(0, int(std::floor(dx)));
        const int y0 = std::max(0, int(std::floor(dy)));
        const int x1 = std::min(w, int(std::ceil(dx + dw)));
        const int y1 = std::min(h, int(std::ceil(dy + dh)));
        const float scale_x = float(sw) / dw;
        const float scale_y = float(sh) / dh;
        for (int y = y0; y < y1; ++y) {
            const float sy = (float(y) + 0.5f - dy) * scale_y - 0.5f;
            const int iy0 = std::clamp(int(std::floor(sy)), 0, sh - 1);
            const int iy1 = std::clamp(iy0 + 1, 0, sh - 1);
            const float fy = std::clamp(sy - float(iy0), 0.0f, 1.0f);
            for (int x = x0; x < x1; ++x) {
                const float sx = (float(x) + 0.5f - dx) * scale_x - 0.5f;
                const int ix0 = std::clamp(int(std::floor(sx)), 0, sw - 1);
                const int ix1 = std::clamp(ix0 + 1, 0, sw - 1);
                const float fx = std::clamp(sx - float(ix0), 0.0f, 1.0f);
                const u8* p00 = src + (std::size_t(iy0) * std::size_t(sw) + std::size_t(ix0)) * 4u;
                const u8* p10 = src + (std::size_t(iy0) * std::size_t(sw) + std::size_t(ix1)) * 4u;
                const u8* p01 = src + (std::size_t(iy1) * std::size_t(sw) + std::size_t(ix0)) * 4u;
                const u8* p11 = src + (std::size_t(iy1) * std::size_t(sw) + std::size_t(ix1)) * 4u;
                const float w00 = (1.0f - fx) * (1.0f - fy);
                const float w10 = fx * (1.0f - fy);
                const float w01 = (1.0f - fx) * fy;
                const float w11 = fx * fy;
                const float a00 = p00[3] / 255.0f, a10 = p10[3] / 255.0f, a01 = p01[3] / 255.0f, a11 = p11[3] / 255.0f;
                const float a = w00 * a00 + w10 * a10 + w01 * a01 + w11 * a11;
                if (a <= 1e-4f) continue;
                const float pr = w00 * p00[0] * a00 + w10 * p10[0] * a10 + w01 * p01[0] * a01 + w11 * p11[0] * a11;
                const float pg = w00 * p00[1] * a00 + w10 * p10[1] * a10 + w01 * p01[1] * a01 + w11 * p11[1] * a11;
                const float pb = w00 * p00[2] * a00 + w10 * p10[2] * a10 + w01 * p01[2] * a01 + w11 * p11[2] * a11;
                Blend(x, y, u8(std::clamp(pr / a, 0.0f, 255.0f)), u8(std::clamp(pg / a, 0.0f, 255.0f)),
                      u8(std::clamp(pb / a, 0.0f, 255.0f)), u8(std::clamp(a * opacity * 255.0f, 0.0f, 255.0f)));
            }
        }
    }
};

// ------------------------------------------------------------------ Fonts (implemented in settings_panel.cpp)

enum FontId : int { kOrbitron700 = 0, kOrbitron900 = 1, kRajdhani600 = 2, kRajdhani700 = 3, kFontCount = 4 };

float MeasureText(FontId id, int px_size, float letter_spacing, const std::string& text);
std::string TruncateText(FontId id, int px_size, float letter_spacing, const std::string& text, float max_w);
void VerticalMetrics(FontId id, int px_size, float* ascent, float* descent);
void DrawText(Canvas& cv, FontId id, int px_size, float letter_spacing, const std::string& text, float x,
              float baseline_y, Rgba color, float max_w = -1.0f);
void DrawTextOutlined(Canvas& cv, FontId id, int px_size, float letter_spacing, const std::string& text, float x,
                      float baseline_y, Rgba stroke, Rgba interior, Rgba glow, float scale = 1.0f);
void DrawTextCenteredV(Canvas& cv, FontId id, int px_size, float letter_spacing, const std::string& text, float x,
                       float y0, float bh, Rgba color, float max_w = -1.0f);
void DrawTextCentered(Canvas& cv, FontId id, int px_size, float letter_spacing, const std::string& text, float x0,
                      float y0, float bw, float bh, Rgba color);
float DrawTextWrapped(Canvas& cv, FontId id, int px_size, float line_h, const std::string& text, float x0, float y0,
                      float max_w, float max_h, Rgba color);

// ------------------------------------------------------------------ Backdrop, tunnel & common chrome

/* Cached deep-space radial gradient + scanlines + vignette + perspective rays
   (without the moving hex rings, so the launcher can animate the tunnel smoothly
   at 60 FPS on top of it). */
const std::vector<u32>& GetSpaceBackdrop(int w, int h);
/* Draws the 14 receding hexagonal tunnel rings at animation phase `phase` in
   [0, 1) (0.0 matches the static markup; advances by dt / 1.8s each frame). */
void DrawTunnelRings(Canvas& cv, float phase);
/* Cached static backdrop (space + rays + static hex rings), used by the F9 panel. */
const std::vector<u32>& GetStaticBackdrop(int w, int h);
/* Cached side-drawer backdrop (space + scanlines + subtle framing + glowing
   right edge divider), used by the left-docked in-game F9 settings panel. */
const std::vector<u32>& GetSidePanelBackdrop(int w, int h);

enum class HintAction : u8 { kSelect, kBack, kDefault };

struct FooterHintItem {
    HintAction action;
    const char* label;
};

const char* ShoulderHintLabel(PromptStyle style, bool right);
const char* FooterHintGlyphLabel(PromptStyle style, HintAction action);

void DrawHeaderStrip(Canvas& cv, const std::string& title, const std::string& crumb_bold, float s);
void DrawShoulderGlyph(Canvas& cv, const RectF& r, PromptStyle style, bool right, float s);
float MeasureFooterGlyphWidth(PromptStyle style, HintAction action, float s);
void DrawFooterGlyph(Canvas& cv, float x, float cy, float glyph_w, float glyph_h, PromptStyle style, HintAction action,
                     float s);
std::vector<RectF> LayoutFooterHints(const RectF& foot, PromptStyle style, const std::vector<FooterHintItem>& items,
                                     float s);
std::vector<RectF> DrawFooterHints(Canvas& cv, const RectF& foot, PromptStyle style,
                                   const std::vector<FooterHintItem>& items, float s);
void DrawAmberArrow(Canvas& cv, float cx, float cy, float s, bool right, bool bright);
void DrawAspectMini(Canvas& cv, float x, float y, float w, float h, const std::string& val, const std::string& label,
                    float s);
void DrawBand(Canvas& cv, const RectF& band, const std::string& text, bool bad, float s);

// ------------------------------------------------------------------ Shared catalog & settings model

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

struct ActiveTab {
    const CatalogTab* tab = nullptr;
    std::vector<const CatalogRow*> rows;
};

const CatalogRow* FindCatalogRow(const char* key);
std::vector<ActiveTab> BuildSettingsTabs(bool launcher_mode);
std::string CurrentSettingValue(const CatalogRow& r, bool launcher_mode = false);
std::string DisplaySettingLabel(const CatalogRow& r, const std::string& val);
bool IsSettingModified(const CatalogRow& r, bool launcher_mode = false);
void ApplySetting(const CatalogRow& r, const std::string& value, bool launcher_mode = false);
void ResetSetting(const CatalogRow& r, bool launcher_mode = false);

// ------------------------------------------------------------------ Shared settings screen (used by F9 & Launcher SYSTEM)

struct SettingsLayout {
    int w = 1280, h = 720;
    float s = 1.0f;
    bool side_panel = false;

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

struct SettingsScreenState {
    int tab = 0;
    int sel = 0;
    int scroll = 0;
    int binding = -1;
    bool binding_armed = false;
    u64 binding_until = 0;
    u64 tick = 0;
    bool sliding = false;
    int sliding_row = -1;
    std::string flash;
    bool flash_bad = false;
    u64 flash_until = 0;
};

enum NavInput : int {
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
    kNavInputs
};

std::array<bool, kNavInputs> ReadNavInputs();

SettingsLayout ComputeSettingsLayout(int stage_w, int stage_h, const std::vector<ActiveTab>& tabs,
                                     PromptStyle style = PromptStyle::kPlayStation, bool side_panel = false);
/* Renders the SYSTEM settings UI onto an already-prepared backdrop Canvas (w x h). */
void RenderSettingsOnCanvas(Canvas& cv, SettingsScreenState& st, bool launcher_mode, SettingsLayout* out_layout = nullptr);
/* Handles keyboard/pad/mouse input for the SYSTEM settings UI.
   `mx, my` are pointer coordinates in stage space [0..stage_w] x [0..stage_h].
   Returns true if the user requested BACK (close panel / return to Title). */
bool HandleSettingsInput(SettingsScreenState& st, bool launcher_mode, const std::array<bool, kNavInputs>& edge,
                         const std::array<bool, kNavInputs>& repeated, bool has_mouse, float mx, float my, u32 m_held,
                         u32 m_pressed, float m_wheel, bool m_moved, int stage_w, int stage_h);

}  // namespace ac2::ui

#endif  /* AC2_PORT_AFFOGATO_UI_H */
