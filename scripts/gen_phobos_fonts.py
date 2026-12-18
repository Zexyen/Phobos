#!/usr/bin/env python3
"""Generate the Phobos Type custom clean-room TrueType font package for AC2 (Phobos).

Creates three cohesive squared-geometric mecha-industrial typefaces inspired by
early-2000s console mecha UI typography (Eurostile / Microgramma / tech-sans DNA):
  - games/ac2/port/fonts/phobos/phobos-ui.ttf       (Body / Dialogue / Pilot Name UI)
  - games/ac2/port/fonts/phobos/phobos-display.ttf  (Menu Labels / Headers / HUD Banners)
  - games/ac2/port/fonts/phobos/phobos-hud.ttf      (Heavy Extended HUD Numerals & Titles)

All outlines are 100% original procedural vector geometry built with fontTools
and released under the project's MIT license.
"""

from __future__ import annotations

import math
import os
from dataclasses import dataclass
from typing import Callable

from fontTools.pens.areaPen import AreaPen
from fontTools.pens.cu2quPen import Cu2QuPen
from fontTools.pens.recordingPen import RecordingPen
from fontTools.pens.reverseContourPen import ReverseContourPen
from fontTools.fontBuilder import FontBuilder
from fontTools.pens.ttGlyphPen import TTGlyphPen

# Standard cubic Bezier quarter-circle constant (kappa = 4*(sqrt(2)-1)/3)
# Slightly superelliptical (0.62 vs 0.5523) for authentic squared-mecha corners!
KAPPA = 0.62


@dataclass(frozen=True)
class Style:
    family: str
    subfamily: str
    filename: str
    weight_class: int
    cap_h: float = 720.0
    x_h: float = 540.0
    desc: float = -180.0
    asc: float = 820.0
    width: float = 680.0       # standard uppercase advance width
    lc_width: float = 620.0    # standard lowercase advance width
    sw: float = 92.0           # vertical stroke weight
    sh: float = 84.0           # horizontal stroke weight
    ro: float = 140.0          # outer corner radius (squircle)
    ri: float = 52.0           # inner counter corner radius
    sb: float = 54.0           # default sidebearing
    overshoot: float = 12.0
    mono_digits: bool = True


# ------------------------------------------------------------------ vector primitives (Y-up, CW = fill, CCW = hole)

class AutoWindPen:
    """Wraps a cubic pen so every non-hole contour is guaranteed CW (negative area in Y-up)
    and every hole contour is guaranteed CCW (positive area in Y-up)."""

    def __init__(self, target):
        self._target = target
        self._rec = RecordingPen()
        self.expect_hole = False

    def moveTo(self, pt):
        self._rec = RecordingPen()
        self._rec.moveTo(pt)

    def lineTo(self, pt):
        self._rec.lineTo(pt)

    def curveTo(self, *pts):
        self._rec.curveTo(*pts)

    def qCurveTo(self, *pts):
        self._rec.qCurveTo(*pts)

    def closePath(self):
        self._rec.closePath()
        ap = AreaPen()
        self._rec.replay(ap)
        is_ccw = ap.value > 0
        if is_ccw != self.expect_hole:
            self._rec.replay(ReverseContourPen(self._target))
        else:
            self._rec.replay(self._target)


class Draw:
    """High-level geometric vector pen emitting cubic contours into a Cu2Qu -> TTGlyphPen."""

    def __init__(self, pen: AutoWindPen):
        self.pen = pen

    def _area(self, pts: list[tuple[float, float]]) -> float:
        a = 0.0
        n = len(pts)
        for i in range(n):
            x0, y0 = pts[i]
            x1, y1 = pts[(i + 1) % n]
            a += x0 * y1 - x1 * y0
        return a * 0.5

    def poly(self, pts: list[tuple[float, float]], hole: bool = False) -> None:
        """Emit a closed polygon with guaranteed CW (fill) or CCW (hole) winding in Y-up."""
        if len(pts) < 3:
            return
        self.pen.expect_hole = hole
        area = self._area(pts)
        want_ccw = hole
        is_ccw = area > 0
        if is_ccw != want_ccw:
            pts = list(reversed(pts))
        self.pen.moveTo((round(pts[0][0]), round(pts[0][1])))
        for p in pts[1:]:
            self.pen.lineTo((round(p[0]), round(p[1])))
        self.pen.closePath()
        self.pen.expect_hole = False

    def rect(self, x0: float, y0: float, x1: float, y1: float, hole: bool = False) -> None:
        if x1 <= x0 or y1 <= y0:
            return
        # CW in Y-up: (x0,y0) -> (x0,y1) -> (x1,y1) -> (x1,y0)
        pts = [(x0, y0), (x0, y1), (x1, y1), (x1, y0)]
        self.poly(pts, hole=hole)

    def rrect(
        self,
        x0: float,
        y0: float,
        x1: float,
        y1: float,
        rx: float,
        ry: float | None = None,
        hole: bool = False,
        tl: bool = True,
        tr: bool = True,
        br: bool = True,
        bl: bool = True,
    ) -> None:
        """Superellipse-cornered rectangle (squircle), CW for fill, CCW for hole."""
        if ry is None:
            ry = rx
        w = x1 - x0
        h = y1 - y0
        if w <= 0 or h <= 0:
            return
        rx = min(rx, w * 0.49)
        ry = min(ry, h * 0.49)
        kx = rx * KAPPA
        ky = ry * KAPPA

        # Build segments in CW order in Y-up:
        # start at bottom-left after bl corner -> up left -> tl -> right top -> tr -> down right -> br -> left bottom -> bl
        segs: list[tuple] = []
        # Point order (CW in Y-up):
        # BL -> left edge -> TL -> top edge -> TR -> right edge -> BR -> bottom edge
        r_bl_x, r_bl_y = (rx, ry) if bl else (0.0, 0.0)
        r_tl_x, r_tl_y = (rx, ry) if tl else (0.0, 0.0)
        r_tr_x, r_tr_y = (rx, ry) if tr else (0.0, 0.0)
        r_br_x, r_br_y = (rx, ry) if br else (0.0, 0.0)

        # Express as list of (kind, args) in CW order
        start = (x0, y0 + r_bl_y)
        ops = []
        # Left edge up to TL start
        ops.append(("L", (x0, y1 - r_tl_y)))
        if tl and rx > 0.5 and ry > 0.5:
            ops.append(("C", (x0, y1 - r_tl_y + ky), (x0 + r_tl_x - kx, y1), (x0 + r_tl_x, y1)))
        # Top edge right to TR start
        ops.append(("L", (x1 - r_tr_x, y1)))
        if tr and rx > 0.5 and ry > 0.5:
            ops.append(("C", (x1 - r_tr_x + kx, y1), (x1, y1 - r_tr_y + ky), (x1, y1 - r_tr_y)))
        # Right edge down to BR start
        ops.append(("L", (x1, y0 + r_br_y)))
        if br and rx > 0.5 and ry > 0.5:
            ops.append(("C", (x1, y0 + r_br_y - ky), (x1 - r_br_x + kx, y0), (x1 - r_br_x, y0)))
        # Bottom edge left to BL start
        ops.append(("L", (x0 + r_bl_x, y0)))
        if bl and rx > 0.5 and ry > 0.5:
            ops.append(("C", (x0 + r_bl_x - kx, y0), (x0, y0 + r_bl_y - ky), (x0, y0 + r_bl_y)))

        self.pen.expect_hole = hole
        if not hole:
            self.pen.moveTo((round(start[0]), round(start[1])))
            prev = start
            for op in ops:
                if op[0] == "L":
                    p = op[1]
                    if math.hypot(p[0] - prev[0], p[1] - prev[1]) > 0.5:
                        self.pen.lineTo((round(p[0]), round(p[1])))
                        prev = p
                else:
                    c1, c2, p = op[1], op[2], op[3]
                    self.pen.curveTo(
                        (round(c1[0]), round(c1[1])),
                        (round(c2[0]), round(c2[1])),
                        (round(p[0]), round(p[1])),
                    )
                    prev = p
            self.pen.closePath()
        else:
            # Reverse the path for CCW hole
            # Reconstruct exact segments (p0, kind, data, p1)
            chain = []
            cur = start
            for op in ops:
                if op[0] == "L":
                    nxt = op[1]
                    if math.hypot(nxt[0] - cur[0], nxt[1] - cur[1]) > 0.5:
                        chain.append(("L", cur, nxt))
                        cur = nxt
                else:
                    c1, c2, nxt = op[1], op[2], op[3]
                    chain.append(("C", cur, c1, c2, nxt))
                    cur = nxt
            if not chain:
                self.pen.expect_hole = False
                return
            end_pt = chain[-1][-1]
            self.pen.moveTo((round(end_pt[0]), round(end_pt[1])))
            for seg in reversed(chain):
                if seg[0] == "L":
                    self.pen.lineTo((round(seg[1][0]), round(seg[1][1])))
                else:
                    self.pen.curveTo(
                        (round(seg[3][0]), round(seg[3][1])),
                        (round(seg[2][0]), round(seg[2][1])),
                        (round(seg[1][0]), round(seg[1][1])),
                    )
            self.pen.closePath()
        self.pen.expect_hole = False

    def ring_rrect(
        self,
        x0: float,
        y0: float,
        x1: float,
        y1: float,
        sw: float,
        sh: float,
        ro: float,
        ri: float | None = None,
        tl: bool = True,
        tr: bool = True,
        br: bool = True,
        bl: bool = True,
    ) -> None:
        """Hollow squircle ring (outer CW, inner CCW)."""
        self.rrect(x0, y0, x1, y1, ro, ro, hole=False, tl=tl, tr=tr, br=br, bl=bl)
        if ri is None:
            ri = max(14.0, ro - max(sw, sh) * 0.72)
        ix0, iy0, ix1, iy1 = x0 + sw, y0 + sh, x1 - sw, y1 - sh
        if ix1 > ix0 + 4 and iy1 > iy0 + 4:
            self.rrect(ix0, iy0, ix1, iy1, ri, ri, hole=True, tl=tl, tr=tr, br=br, bl=bl)

    def circle(self, cx: float, cy: float, r: float, hole: bool = False) -> None:
        self.rrect(cx - r, cy - r, cx + r, cy + r, r, r, hole=hole)

    def ellipse(self, cx: float, cy: float, rx: float, ry: float, hole: bool = False) -> None:
        self.rrect(cx - rx, cy - ry, cx + rx, cy + ry, rx, ry, hole=hole)

    def diag_bar(
        self,
        x0: float,
        y0: float,
        x1: float,
        y1: float,
        thick: float,
        flat_y: bool = True,
    ) -> None:
        """Diagonal bar from (x0,y0) to (x1,y1). If flat_y=True, horizontal ends of width thick."""
        if flat_y:
            hw = thick * 0.5
            self.poly([(x0 - hw, y0), (x1 - hw, y1), (x1 + hw, y1), (x0 + hw, y0)])
        else:
            dx, dy = x1 - x0, y1 - y0
            ln = math.hypot(dx, dy)
            if ln < 1e-3:
                return
            nx, ny = -dy / ln * (thick * 0.5), dx / ln * (thick * 0.5)
            self.poly([(x0 + nx, y0 + ny), (x1 + nx, y1 + ny), (x1 - nx, y1 - ny), (x0 - nx, y0 - ny)])

    def arc_stroke(
        self,
        cx: float,
        cy: float,
        rx: float,
        ry: float,
        a0_deg: float,
        a1_deg: float,
        sw: float,
        sh: float | None = None,
        steps: int = 20,
    ) -> None:
        """Smooth stroked elliptical arc (polygonized cleanly, CW)."""
        if sh is None:
            sh = sw
        outer = []
        inner = []
        for i in range(steps + 1):
            t = i / steps
            ang = math.radians(a0_deg + (a1_deg - a0_deg) * t)
            ca, sa = math.cos(ang), math.sin(ang)
            outer.append((cx + ca * (rx + sw * 0.5), cy + sa * (ry + sh * 0.5)))
            inner.append((cx + ca * max(2.0, rx - sw * 0.5), cy + sa * max(2.0, ry - sh * 0.5)))
        pts = outer + list(reversed(inner))
        self.poly(pts)

    def polyline_stroke(self, pts: list[tuple[float, float]], thick: float) -> None:
        """Draw a thick stroked open polyline using clean beveled mitered segments + circles at joints."""
        for i in range(len(pts) - 1):
            x0, y0 = pts[i]
            x1, y1 = pts[i + 1]
            self.diag_bar(x0, y0, x1, y1, thick, flat_y=False)
            if i > 0:
                self.circle(x0, y0, thick * 0.5)


# ------------------------------------------------------------------ glyph builders

def build_glyphs(st: Style) -> dict[int, tuple[float, Callable[[Draw], None]]]:
    """Return {unicode_codepoint: (advance_width, draw_fn)} for the given style."""
    glyphs: dict[int, tuple[float, Callable[[Draw], None]]] = {}

    H = st.cap_h
    X = st.x_h
    D = st.desc
    SW = st.sw
    SH = st.sh
    RO = st.ro
    RI = st.ri
    SB = st.sb
    OV = st.overshoot
    W = st.width
    LW = st.lc_width
    # Body box x0..x1 for standard uppercase / lowercase
    ux0, ux1 = SB, W - SB
    lx0, lx1 = SB, LW - SB
    is_display = st.weight_class >= 700

    # Helper to register glyph
    def reg(cp: int, adv: float, fn: Callable[[Draw], None]) -> None:
        glyphs[cp] = (round(adv), fn)

    # Space
    reg(0x20, W * 0.48, lambda d: None)

    # ============================================================== UPPERCASE A-Z

    # A - flat-apex mecha A (signature AC2!)
    def draw_A(d: Draw) -> None:
        mid_x = W * 0.5
        top_hw = SW * (0.95 if is_display else 0.72)
        bar_y = H * 0.28
        # Left & right angled legs with flat top
        d.poly([(ux0, 0), (mid_x - top_hw, H), (mid_x - top_hw + SW * 1.08, H), (ux0 + SW * 1.12, 0)])
        d.poly([(ux1 - SW * 1.12, 0), (mid_x + top_hw - SW * 1.08, H), (mid_x + top_hw, H), (ux1, 0)])
        # Flat cap bridge
        d.rect(mid_x - top_hw, H - SH, mid_x + top_hw, H)
        # Crossbar
        t = bar_y / H
        lx = ux0 + (mid_x - top_hw - ux0) * t + SW * 0.4
        rx = ux1 - (ux1 - (mid_x + top_hw)) * t - SW * 0.4
        d.rect(lx, bar_y, rx, bar_y + SH)
    reg(ord("A"), W, draw_A)

    # B - squared Eurostile double bowl
    def draw_B(d: Draw) -> None:
        mid_y = H * 0.52
        top_x1 = ux1 - SW * 0.16
        r_top = min(RO * 0.88, (H - mid_y + SH * 0.5) * 0.48)
        r_bot = min(RO * 0.92, (mid_y + SH * 0.5) * 0.48)
        # Top bowl
        d.ring_rrect(ux0, mid_y - SH * 0.45, top_x1, H, SW, SH, r_top, tl=False, bl=False)
        # Bottom bowl
        d.ring_rrect(ux0, 0, ux1, mid_y + SH * 0.55, SW, SH, r_bot, tl=False, bl=False)
    reg(ord("B"), W, draw_B)

    # C - squared-round open C
    def draw_C(d: Draw) -> None:
        # Build open C cleanly with top/bottom arcs + vertical left stem
        y0, y1 = -OV, H + OV
        gap_y0 = H * 0.24
        gap_y1 = H * 0.76
        # Full squircle outer + inner, except open right gap -> construct with 5 clean CW pieces!
        r = min(RO, (ux1 - ux0) * 0.44, (y1 - y0) * 0.44)
        # Left stem + corners via outer rounded C built as two half-arcs + stem
        # Easier & ultra-clean: top-left + top bar + top-right stub; bottom-left + bottom bar + bottom-right stub; left stem
        # Actually, let's draw C with exact cubic path (1 single CW contour, zero seams!)
        ir = max(12.0, r - max(SW, SH) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1, iy0, iy1 = ux0 + SW, ux1 - SW, y0 + SH, y1 - SH
        # Top right drop down to top_stub, bottom right up to bot_stub
        top_stub = max(iy1 - 12.0, H - max(SH + r * 0.35, H * 0.25))
        bot_stub = min(iy0 + 12.0, max(SH + r * 0.35, H * 0.25))
        if top_stub > y1 - r:
            top_stub = y1 - r
        if bot_stub < y0 + r:
            bot_stub = y0 + r
        p = d.pen
        # Start outer top-right stub bottom
        p.moveTo((round(ux1), round(top_stub)))
        # Up to TR corner
        p.lineTo((round(ux1), round(y1 - r)))
        p.curveTo((round(ux1), round(y1 - r + ky)), (round(ux1 - r + kx), round(y1)), (round(ux1 - r), round(y1)))
        # Top edge to TL
        p.lineTo((round(ux0 + r), round(y1)))
        p.curveTo((round(ux0 + r - kx), round(y1)), (round(ux0), round(y1 - r + ky)), (round(ux0), round(y1 - r)))
        # Left edge to BL
        p.lineTo((round(ux0), round(y0 + r)))
        p.curveTo((round(ux0), round(y0 + r - ky)), (round(ux0 + r - kx), round(y0)), (round(ux0 + r), round(y0)))
        # Bottom edge to BR
        p.lineTo((round(ux1 - r), round(y0)))
        p.curveTo((round(ux1 - r + kx), round(y0)), (round(ux1), round(y0 + r - ky)), (round(ux1), round(y0 + r)))
        # Up to bot_stub
        p.lineTo((round(ux1), round(bot_stub)))
        # Step inward to inner right
        p.lineTo((round(ix1), round(bot_stub)))
        if bot_stub > iy0 + ir:
            p.lineTo((round(ix1), round(iy0 + ir)))
        p.curveTo((round(ix1), round(iy0 + ir - iky)), (round(ix1 - ir + ikx), round(iy0)), (round(ix1 - ir), round(iy0)))
        p.lineTo((round(ix0 + ir), round(iy0)))
        p.curveTo((round(ix0 + ir - ikx), round(iy0)), (round(ix0), round(iy0 + ir - iky)), (round(ix0), round(iy0 + ir)))
        p.lineTo((round(ix0), round(iy1 - ir)))
        p.curveTo((round(ix0), round(iy1 - ir + iky)), (round(ix0 + ir - ikx), round(iy1)), (round(ix0 + ir), round(iy1)))
        p.lineTo((round(ix1 - ir), round(iy1)))
        p.curveTo((round(ix1 - ir + ikx), round(iy1)), (round(ix1), round(iy1 - ir + iky)), (round(ix1), round(iy1 - ir)))
        if top_stub < iy1 - ir:
            p.lineTo((round(ix1), round(top_stub)))
        p.closePath()
    reg(ord("C"), W, draw_C)

    # D - flat left stem, rounded right squircle corners
    def draw_D(d: Draw) -> None:
        r = min(RO * 1.15, (ux1 - ux0) * 0.45, H * 0.45)
        d.ring_rrect(ux0, 0, ux1, H, SW, SH, r, tl=False, bl=False)
    reg(ord("D"), W, draw_D)

    # E - crisp mecha E
    def draw_E(d: Draw) -> None:
        ew = W * 0.94
        ex1 = ew - SB
        d.rect(ux0, 0, ux0 + SW, H)
        d.rect(ux0, H - SH, ex1, H)
        d.rect(ux0, H * 0.5 - SH * 0.48, ex1 - SW * 0.35, H * 0.5 + SH * 0.52)
        d.rect(ux0, 0, ex1, SH)
    reg(ord("E"), W * 0.94, draw_E)

    # F - crisp mecha F
    def draw_F(d: Draw) -> None:
        fw = W * 0.90
        fx1 = fw - SB
        d.rect(ux0, 0, ux0 + SW, H)
        d.rect(ux0, H - SH, fx1, H)
        d.rect(ux0, H * 0.48 - SH * 0.48, fx1 - SW * 0.35, H * 0.48 + SH * 0.52)
    reg(ord("F"), W * 0.90, draw_F)

    # G - squared-round G with AC2 horizontal spur & vertical lower right bar
    def draw_G(d: Draw) -> None:
        y0, y1 = -OV, H + OV
        r = min(RO, (ux1 - ux0) * 0.44, (y1 - y0) * 0.44)
        ir = max(12.0, r - max(SW, SH) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1, iy0, iy1 = ux0 + SW, ux1 - SW, y0 + SH, y1 - SH
        top_stub = min(y1 - r, H * 0.74)
        mid_y = H * 0.48
        spur_x = ux0 + (ux1 - ux0) * 0.48
        p = d.pen
        p.moveTo((round(ux1), round(top_stub)))
        p.lineTo((round(ux1), round(y1 - r)))
        p.curveTo((round(ux1), round(y1 - r + ky)), (round(ux1 - r + kx), round(y1)), (round(ux1 - r), round(y1)))
        p.lineTo((round(ux0 + r), round(y1)))
        p.curveTo((round(ux0 + r - kx), round(y1)), (round(ux0), round(y1 - r + ky)), (round(ux0), round(y1 - r)))
        p.lineTo((round(ux0), round(y0 + r)))
        p.curveTo((round(ux0), round(y0 + r - ky)), (round(ux0 + r - kx), round(y0)), (round(ux0 + r), round(y0)))
        p.lineTo((round(ux1 - r), round(y0)))
        p.curveTo((round(ux1 - r + kx), round(y0)), (round(ux1), round(y0 + r - ky)), (round(ux1), round(y0 + r)))
        p.lineTo((round(ux1), round(mid_y)))
        p.lineTo((round(spur_x), round(mid_y)))
        p.lineTo((round(spur_x), round(mid_y - SH)))
        p.lineTo((round(ix1), round(mid_y - SH)))
        p.lineTo((round(ix1), round(iy0 + ir)))
        p.curveTo((round(ix1), round(iy0 + ir - iky)), (round(ix1 - ir + ikx), round(iy0)), (round(ix1 - ir), round(iy0)))
        p.lineTo((round(ix0 + ir), round(iy0)))
        p.curveTo((round(ix0 + ir - ikx), round(iy0)), (round(ix0), round(iy0 + ir - iky)), (round(ix0), round(iy0 + ir)))
        p.lineTo((round(ix0), round(iy1 - ir)))
        p.curveTo((round(ix0), round(iy1 - ir + iky)), (round(ix0 + ir - ikx), round(iy1)), (round(ix0 + ir), round(iy1)))
        p.lineTo((round(ix1 - ir), round(iy1)))
        p.curveTo((round(ix1 - ir + ikx), round(iy1)), (round(ix1), round(iy1 - ir + iky)), (round(ix1), round(iy1 - ir)))
        if top_stub < iy1 - ir:
            p.lineTo((round(ix1), round(top_stub)))
        p.closePath()
    reg(ord("G"), W, draw_G)

    # H
    def draw_H(d: Draw) -> None:
        d.rect(ux0, 0, ux0 + SW, H)
        d.rect(ux1 - SW, 0, ux1, H)
        d.rect(ux0, H * 0.5 - SH * 0.48, ux1, H * 0.5 + SH * 0.52)
    reg(ord("H"), W, draw_H)

    # I
    iw = SW + SB * 2.0
    reg(ord("I"), iw, lambda d: d.rect(SB, 0, SB + SW, H))

    # J - straight stem curving left at bottom with squircle corner
    def draw_J(d: Draw) -> None:
        jw = W * 0.86
        jx1 = jw - SB
        y0 = -OV
        r = min(RO, (jx1 - ux0) * 0.46, H * 0.36)
        ir = max(12.0, r - max(SW, SH) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1, iy0 = ux0 + SW, jx1 - SW, y0 + SH
        stub_y = max(y0 + r, H * 0.28)
        p = d.pen
        p.moveTo((round(jx1), round(H)))
        p.lineTo((round(ix1), round(H)))
        p.lineTo((round(ix1), round(iy0 + ir)))
        p.curveTo((round(ix1), round(iy0 + ir - iky)), (round(ix1 - ir + ikx), round(iy0)), (round(ix1 - ir), round(iy0)))
        p.lineTo((round(ix0 + ir), round(iy0)))
        p.curveTo((round(ix0 + ir - ikx), round(iy0)), (round(ix0), round(iy0 + ir - iky)), (round(ix0), round(iy0 + ir)))
        if stub_y > iy0 + ir:
            p.lineTo((round(ix0), round(stub_y)))
        p.lineTo((round(ux0), round(stub_y)))
        p.lineTo((round(ux0), round(y0 + r)))
        p.curveTo((round(ux0), round(y0 + r - ky)), (round(ux0 + r - kx), round(y0)), (round(ux0 + r), round(y0)))
        p.lineTo((round(jx1 - r), round(y0)))
        p.curveTo((round(jx1 - r + kx), round(y0)), (round(jx1), round(y0 + r - ky)), (round(jx1), round(y0 + r)))
        p.closePath()
    reg(ord("J"), W * 0.86, draw_J)

    # K - clean geometric AC2 K
    def draw_K(d: Draw) -> None:
        d.rect(ux0, 0, ux0 + SW, H)
        junc_y = H * 0.44
        # Upper diagonal
        d.poly([(ux0 + SW * 0.85, junc_y), (ux1 - SW * 1.15, H), (ux1, H), (ux0 + SW * 0.95, junc_y - SH * 0.75)])
        # Lower diagonal
        d.poly([(ux0 + SW * 1.35, junc_y + SH * 0.35), (ux1, 0), (ux1 - SW * 1.18, 0), (ux0 + SW * 0.65, junc_y - SH * 0.25)])
    reg(ord("K"), W, draw_K)

    # L
    def draw_L(d: Draw) -> None:
        lw = W * 0.88
        lx = lw - SB
        d.rect(ux0, 0, ux0 + SW, H)
        d.rect(ux0, 0, lx, SH)
    reg(ord("L"), W * 0.88, draw_L)

    # M - vertical outer stems, sharp inner V
    def draw_M(d: Draw) -> None:
        mw = W * 1.12
        mx1 = mw - SB
        mid_x = mw * 0.5
        d.rect(ux0, 0, ux0 + SW, H)
        d.rect(mx1 - SW, 0, mx1, H)
        # Left diagonal to center bottom
        d.poly([(ux0 + SW * 0.1, H), (ux0 + SW * 1.15, H), (mid_x + SW * 0.45, H * 0.12), (mid_x - SW * 0.45, H * 0.12)])
        # Right diagonal to center bottom
        d.poly([(mx1 - SW * 1.15, H), (mx1 - SW * 0.1, H), (mid_x + SW * 0.45, H * 0.12), (mid_x - SW * 0.45, H * 0.12)])
    reg(ord("M"), W * 1.12, draw_M)

    # N
    def draw_N(d: Draw) -> None:
        d.rect(ux0, 0, ux0 + SW, H)
        d.rect(ux1 - SW, 0, ux1, H)
        d.poly([(ux0, H), (ux0 + SW * 1.15, H), (ux1, 0), (ux1 - SW * 1.15, 0)])
    reg(ord("N"), W, draw_N)

    # O - iconic squared-oval squircle
    def draw_O(d: Draw) -> None:
        r = min(RO, (ux1 - ux0) * 0.45, (H + 2 * OV) * 0.45)
        d.ring_rrect(ux0, -OV, ux1, H + OV, SW, SH, r)
    reg(ord("O"), W, draw_O)

    # P
    def draw_P(d: Draw) -> None:
        pw = W * 0.96
        px1 = pw - SB
        mid_y = H * 0.42
        r = min(RO * 0.92, (H - mid_y) * 0.48)
        d.rect(ux0, 0, ux0 + SW, H)
        d.ring_rrect(ux0, mid_y, px1, H, SW, SH, r, tl=False, bl=False)
    reg(ord("P"), W * 0.96, draw_P)

    # Q - O + short diagonal tail at bottom-right
    def draw_Q(d: Draw) -> None:
        draw_O(d)
        d.poly([
            (ux1 - SW * 2.1, H * 0.24),
            (ux1 - SW * 1.05, H * 0.24),
            (ux1 + SW * 0.35, -OV - SH * 0.55),
            (ux1 - SW * 0.72, -OV - SH * 0.55),
        ])
    reg(ord("Q"), W, draw_Q)

    # R - Eurostile/AC2 R (bowl + straight angled leg OR curved-shoulder leg)
    def draw_R(d: Draw) -> None:
        mid_y = H * 0.43
        r = min(RO * 0.90, (H - mid_y) * 0.48)
        d.rect(ux0, 0, ux0 + SW, H)
        d.ring_rrect(ux0, mid_y, ux1, H, SW, SH, r, tl=False, bl=False)
        # Crisp AC2 leg descending from right side of bowl junction
        leg_x0 = ux1 - SW * 1.65
        d.poly([(leg_x0, mid_y + SH * 0.6), (leg_x0 + SW * 1.05, mid_y + SH * 0.6), (ux1, 0), (ux1 - SW * 1.1, 0)])
    reg(ord("R"), W, draw_R)

    # S - iconic Eurostile squared S!
    def draw_S(d: Draw) -> None:
        y0, y1 = -OV, H + OV
        mid_y = H * 0.51
        r = min(RO * 0.9, (ux1 - ux0) * 0.42, (y1 - mid_y + SH * 0.5) * 0.48)
        ir = max(10.0, r - max(SW, SH) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1 = ux0 + SW, ux1 - SW
        iy0, iy1 = y0 + SH, y1 - SH
        my_hi = mid_y + SH * 0.5
        my_lo = mid_y - SH * 0.5
        # Single continuous CW contour tracing the squared S!
        # Top-right open stub & bottom-left open stub
        top_stub = min(y1 - r, max(my_hi + 22.0, H * 0.76))
        bot_stub = max(y0 + r, min(my_lo - 22.0, H * 0.24))
        p = d.pen
        p.moveTo((round(ux1), round(top_stub)))
        p.lineTo((round(ux1), round(y1 - r)))
        p.curveTo((round(ux1), round(y1 - r + ky)), (round(ux1 - r + kx), round(y1)), (round(ux1 - r), round(y1)))
        p.lineTo((round(ux0 + r), round(y1)))
        p.curveTo((round(ux0 + r - kx), round(y1)), (round(ux0), round(y1 - r + ky)), (round(ux0), round(y1 - r)))
        # Down left side of top bowl to middle
        p.lineTo((round(ux0), round(my_lo + r)))
        p.curveTo((round(ux0), round(my_lo + r - ky)), (round(ux0 + r - kx), round(my_lo)), (round(ux0 + r), round(my_lo)))
        # Across middle underside to inner right of bottom bowl
        p.lineTo((round(ix1 - ir), round(my_lo)))
        p.curveTo((round(ix1 - ir + ikx), round(my_lo)), (round(ix1), round(my_lo - ir + iky)), (round(ix1), round(my_lo - ir)))
        p.lineTo((round(ix1), round(iy0 + ir)))
        p.curveTo((round(ix1), round(iy0 + ir - iky)), (round(ix1 - ir + ikx), round(iy0)), (round(ix1 - ir), round(iy0)))
        p.lineTo((round(ix0 + ir), round(iy0)))
        p.curveTo((round(ix0 + ir - ikx), round(iy0)), (round(ix0), round(iy0 + ir - iky)), (round(ix0), round(iy0 + ir)))
        if bot_stub > iy0 + ir:
            p.lineTo((round(ix0), round(bot_stub)))
        p.lineTo((round(ux0), round(bot_stub)))
        p.lineTo((round(ux0), round(y0 + r)))
        p.curveTo((round(ux0), round(y0 + r - ky)), (round(ux0 + r - kx), round(y0)), (round(ux0 + r), round(y0)))
        p.lineTo((round(ux1 - r), round(y0)))
        p.curveTo((round(ux1 - r + kx), round(y0)), (round(ux1), round(y0 + r - ky)), (round(ux1), round(y0 + r)))
        # Up right side of bottom bowl to middle top
        p.lineTo((round(ux1), round(my_hi - r)))
        p.curveTo((round(ux1), round(my_hi - r + ky)), (round(ux1 - r + kx), round(my_hi)), (round(ux1 - r), round(my_hi)))
        # Across middle top to inner left of top bowl
        p.lineTo((round(ix0 + ir), round(my_hi)))
        p.curveTo((round(ix0 + ir - ikx), round(my_hi)), (round(ix0), round(my_hi + ir - iky)), (round(ix0), round(my_hi + ir)))
        p.lineTo((round(ix0), round(iy1 - ir)))
        p.curveTo((round(ix0), round(iy1 - ir + iky)), (round(ix0 + ir - ikx), round(iy1)), (round(ix0 + ir), round(iy1)))
        p.lineTo((round(ix1 - ir), round(iy1)))
        p.curveTo((round(ix1 - ir + ikx), round(iy1)), (round(ix1), round(iy1 - ir + iky)), (round(ix1), round(iy1 - ir)))
        if top_stub < iy1 - ir:
            p.lineTo((round(ix1), round(top_stub)))
        p.closePath()
    reg(ord("S"), W, draw_S)

    # T
    def draw_T(d: Draw) -> None:
        tw = W * 0.96
        tx1 = tw - SB
        mid_x = tw * 0.5
        d.rect(ux0, H - SH, tx1, H)
        d.rect(mid_x - SW * 0.5, 0, mid_x + SW * 0.5, H)
    reg(ord("T"), W * 0.96, draw_T)

    # U - vertical stems, squircle bottom
    def draw_U(d: Draw) -> None:
        y0 = -OV
        r = min(RO, (ux1 - ux0) * 0.45, H * 0.45)
        ir = max(12.0, r - max(SW, SH) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1, iy0 = ux0 + SW, ux1 - SW, y0 + SH
        p = d.pen
        p.moveTo((round(ux0), round(H)))
        p.lineTo((round(ux0), round(y0 + r)))
        p.curveTo((round(ux0), round(y0 + r - ky)), (round(ux0 + r - kx), round(y0)), (round(ux0 + r), round(y0)))
        p.lineTo((round(ux1 - r), round(y0)))
        p.curveTo((round(ux1 - r + kx), round(y0)), (round(ux1), round(y0 + r - ky)), (round(ux1), round(y0 + r)))
        p.lineTo((round(ux1), round(H)))
        p.lineTo((round(ix1), round(H)))
        p.lineTo((round(ix1), round(iy0 + ir)))
        p.curveTo((round(ix1), round(iy0 + ir - iky)), (round(ix1 - ir + ikx), round(iy0)), (round(ix1 - ir), round(iy0)))
        p.lineTo((round(ix0 + ir), round(iy0)))
        p.curveTo((round(ix0 + ir - ikx), round(iy0)), (round(ix0), round(iy0 + ir - iky)), (round(ix0), round(iy0 + ir)))
        p.lineTo((round(ix0), round(H)))
        p.closePath()
    reg(ord("U"), W, draw_U)

    # V
    def draw_V(d: Draw) -> None:
        mid_x = W * 0.5
        bot_hw = SW * 0.56
        d.poly([(ux0, H), (ux0 + SW * 0.98, H), (mid_x + bot_hw, 0), (mid_x - bot_hw, 0)])
        d.poly([(ux1 - SW * 0.98, H), (ux1, H), (mid_x + bot_hw, 0), (mid_x - bot_hw, 0)])
    reg(ord("V"), W, draw_V)

    # W - AC2 uppercase W
    def draw_W(d: Draw) -> None:
        ww = W * 1.18
        wx1 = ww - SB
        mid_x = ww * 0.5
        q1 = ux0 + (wx1 - ux0) * 0.25
        q3 = ux0 + (wx1 - ux0) * 0.75
        sw_w = SW * 0.94
        d.poly([(ux0, H), (ux0 + sw_w, H), (q1 + sw_w * 0.42, 0), (q1 - sw_w * 0.52, 0)])
        d.poly([(q1 - sw_w * 0.42, 0), (q1 + sw_w * 0.52, 0), (mid_x + sw_w * 0.45, H * 0.84), (mid_x - sw_w * 0.45, H * 0.84)])
        d.poly([(mid_x - sw_w * 0.45, H * 0.84), (mid_x + sw_w * 0.45, H * 0.84), (q3 + sw_w * 0.42, 0), (q3 - sw_w * 0.52, 0)])
        d.poly([(q3 - sw_w * 0.42, 0), (q3 + sw_w * 0.52, 0), (wx1, H), (wx1 - sw_w, H)])
    reg(ord("W"), W * 1.18, draw_W)

    # X
    def draw_X(d: Draw) -> None:
        d.poly([(ux0, H), (ux0 + SW * 1.2, H), (ux1, 0), (ux1 - SW * 1.2, 0)])
        d.poly([(ux1 - SW * 1.2, H), (ux1, H), (ux0 + SW * 1.2, 0), (ux0, 0)])
    reg(ord("X"), W, draw_X)

    # Y
    def draw_Y(d: Draw) -> None:
        mid_x = W * 0.5
        fork_y = H * 0.44
        d.rect(mid_x - SW * 0.5, 0, mid_x + SW * 0.5, fork_y + SH * 0.4)
        d.poly([(ux0, H), (ux0 + SW * 1.15, H), (mid_x + SW * 0.48, fork_y), (mid_x - SW * 0.55, fork_y)])
        d.poly([(ux1 - SW * 1.15, H), (ux1, H), (mid_x + SW * 0.55, fork_y), (mid_x - SW * 0.48, fork_y)])
    reg(ord("Y"), W, draw_Y)

    # Z
    def draw_Z(d: Draw) -> None:
        d.rect(ux0, H - SH, ux1, H)
        d.rect(ux0, 0, ux1, SH)
        d.poly([(ux1 - SW * 1.22, H - SH * 0.6), (ux1, H - SH * 0.6), (ux0 + SW * 1.22, SH * 0.6), (ux0, SH * 0.6)])
    reg(ord("Z"), W, draw_Z)

    # ============================================================== DIGITS 0-9 (AC2 Iconic Eurostile/Mecha!)

    DW = W if st.mono_digits else W * 0.96
    dx0, dx1 = SB, DW - SB

    # 0
    def draw_0(d: Draw) -> None:
        r = min(RO, (dx1 - dx0) * 0.45, (H + 2 * OV) * 0.45)
        d.ring_rrect(dx0, -OV, dx1, H + OV, SW, SH, r)
    reg(ord("0"), DW, draw_0)

    # 1 - clean iconic AC2 vertical numeral bar (with subtle top-left notch in UI weight, pure clean bar in HUD)
    def draw_1(d: Draw) -> None:
        mid_x = DW * 0.5
        x0 = mid_x - SW * 0.5
        x1 = mid_x + SW * 0.5
        d.rect(x0, 0, x1, H)
        if not is_display:
            d.poly([(x0 - SW * 0.9, H - SH * 1.25), (x0, H), (x0, H - SH * 0.95), (x0 - SW * 0.9, H - SH * 2.15)])
    reg(ord("1"), DW, draw_1)

    # 2 - iconic flat-top, squared-right, flat-middle, squared-left, flat-bottom AC2 numeral 2!
    def draw_2(d: Draw) -> None:
        y1 = H + OV
        mid_y = H * 0.44
        r = min(RO * 0.9, (dx1 - dx0) * 0.42, (y1 - mid_y) * 0.46)
        ir = max(10.0, r - max(SW, SH) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1, iy1 = dx0 + SW, dx1 - SW, y1 - SH
        my_hi = mid_y + SH * 0.5
        my_lo = mid_y - SH * 0.5
        top_stub = min(y1 - r, H * 0.72)
        p = d.pen
        p.moveTo((round(dx0), round(top_stub)))
        p.lineTo((round(dx0), round(y1 - r)))
        p.curveTo((round(dx0), round(y1 - r + ky)), (round(dx0 + r - kx), round(y1)), (round(dx0 + r), round(y1)))
        p.lineTo((round(dx1 - r), round(y1)))
        p.curveTo((round(dx1 - r + kx), round(y1)), (round(dx1), round(y1 - r + ky)), (round(dx1), round(y1 - r)))
        p.lineTo((round(dx1), round(my_lo + r)))
        p.curveTo((round(dx1), round(my_lo + r - ky)), (round(dx1 - r + kx), round(my_lo)), (round(dx1 - r), round(my_lo)))
        p.lineTo((round(ix0 + ir), round(my_lo)))
        p.curveTo((round(ix0 + ir - ikx), round(my_lo)), (round(ix0), round(my_lo - ir + iky)), (round(ix0), round(my_lo - ir)))
        p.lineTo((round(ix0), round(SH)))
        p.lineTo((round(dx1), round(SH)))
        p.lineTo((round(dx1), 0))
        p.lineTo((round(dx0), 0))
        p.lineTo((round(dx0), round(my_hi - r)))
        p.curveTo((round(dx0), round(my_hi - r + ky)), (round(dx0 + r - kx), round(my_hi)), (round(dx0 + r), round(my_hi)))
        p.lineTo((round(ix1 - ir), round(my_hi)))
        p.curveTo((round(ix1 - ir + ikx), round(my_hi)), (round(ix1), round(my_hi + ir - iky)), (round(ix1), round(my_hi + ir)))
        p.lineTo((round(ix1), round(iy1 - ir)))
        p.curveTo((round(ix1), round(iy1 - ir + iky)), (round(ix1 - ir + ikx), round(iy1)), (round(ix1 - ir), round(iy1)))
        p.lineTo((round(ix0 + ir), round(iy1)))
        p.curveTo((round(ix0 + ir - ikx), round(iy1)), (round(ix0), round(iy1 - ir + iky)), (round(ix0), round(iy1 - ir)))
        if top_stub < iy1 - ir:
            p.lineTo((round(ix0), round(top_stub)))
        p.closePath()
    reg(ord("2"), DW, draw_2)

    # 3 - squared double right bowls (clean CW outer contour)
    def draw_3_clean(d: Draw) -> None:
        y0, y1 = -OV, H + OV
        mid_y = H * 0.52
        my_hi = mid_y + SH * 0.48
        my_lo = mid_y - SH * 0.48
        r = min(RO * 0.82, (y1 - my_lo) * 0.46, (my_hi - y0) * 0.46)
        ir = max(10.0, r - max(SW, SH) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix1 = dx1 - SW
        iy0, iy1 = y0 + SH, y1 - SH
        mid_x0 = dx0 + (dx1 - dx0) * 0.24
        waist_x = dx1 - r * 0.32
        p = d.pen
        p.moveTo((round(dx0), round(y1)))
        p.lineTo((round(dx1 - r), round(y1)))
        p.curveTo((round(dx1 - r + kx), round(y1)), (round(dx1), round(y1 - r + ky)), (round(dx1), round(y1 - r)))
        p.lineTo((round(dx1), round(mid_y + r * 0.55)))
        p.curveTo((round(dx1), round(mid_y + r * 0.2)), (round(waist_x + r * 0.22), round(mid_y + r * 0.12)), (round(waist_x), round(mid_y)))
        p.curveTo((round(waist_x + r * 0.22), round(mid_y - r * 0.12)), (round(dx1), round(mid_y - r * 0.2)), (round(dx1), round(mid_y - r * 0.55)))
        p.lineTo((round(dx1), round(y0 + r)))
        p.curveTo((round(dx1), round(y0 + r - ky)), (round(dx1 - r + kx), round(y0)), (round(dx1 - r), round(y0)))
        p.lineTo((round(dx0), round(y0)))
        p.lineTo((round(dx0), round(iy0)))
        p.lineTo((round(ix1 - ir), round(iy0)))
        p.curveTo((round(ix1 - ir + ikx), round(iy0)), (round(ix1), round(iy0 + ir - iky)), (round(ix1), round(iy0 + ir)))
        p.lineTo((round(ix1), round(my_lo - ir)))
        p.curveTo((round(ix1), round(my_lo - ir + iky)), (round(ix1 - ir + ikx), round(my_lo)), (round(ix1 - ir), round(my_lo)))
        p.lineTo((round(mid_x0), round(my_lo)))
        p.lineTo((round(mid_x0), round(my_hi)))
        p.lineTo((round(ix1 - ir), round(my_hi)))
        p.curveTo((round(ix1 - ir + ikx), round(my_hi)), (round(ix1), round(my_hi + ir - iky)), (round(ix1), round(my_hi + ir)))
        p.lineTo((round(ix1), round(iy1 - ir)))
        p.curveTo((round(ix1), round(iy1 - ir + iky)), (round(ix1 - ir + ikx), round(iy1)), (round(ix1 - ir), round(iy1)))
        p.lineTo((round(dx0), round(iy1)))
        p.closePath()
    reg(ord("3"), DW, draw_3_clean)

    # 4 - iconic crisp angular AC2 4
    def draw_4(d: Draw) -> None:
        stem_x = dx1 - SW * 1.45
        bar_y = H * 0.26
        d.rect(stem_x, 0, stem_x + SW, H)
        d.rect(dx0, bar_y, dx1, bar_y + SH)
        d.poly([(dx0, bar_y + SH * 0.65), (stem_x + SW * 0.12, H), (stem_x + SW * 0.85, H), (dx0 + SW * 1.15, bar_y + SH * 0.65)])
    reg(ord("4"), DW, draw_4)

    # 5 - flat top, straight left stem, squared lower bowl
    def draw_5(d: Draw) -> None:
        y0 = -OV
        mid_y = H * 0.56
        r = min(RO * 0.88, (dx1 - dx0) * 0.42, (mid_y - y0) * 0.46)
        ir = max(10.0, r - max(SW, SH) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1, iy0 = dx0 + SW, dx1 - SW, y0 + SH
        bot_stub = max(y0 + r, H * 0.22)
        p = d.pen
        p.moveTo((round(dx0), round(H)))
        p.lineTo((round(dx1 - SW * 0.15), round(H)))
        p.lineTo((round(dx1 - SW * 0.15), round(H - SH)))
        p.lineTo((round(ix0), round(H - SH)))
        p.lineTo((round(ix0), round(mid_y)))
        p.lineTo((round(dx1 - r), round(mid_y)))
        p.curveTo((round(dx1 - r + kx), round(mid_y)), (round(dx1), round(mid_y - r + ky)), (round(dx1), round(mid_y - r)))
        p.lineTo((round(dx1), round(y0 + r)))
        p.curveTo((round(dx1), round(y0 + r - ky)), (round(dx1 - r + kx), round(y0)), (round(dx1 - r), round(y0)))
        p.lineTo((round(dx0 + r), round(y0)))
        p.curveTo((round(dx0 + r - kx), round(y0)), (round(dx0), round(y0 + r - ky)), (round(dx0), round(y0 + r)))
        p.lineTo((round(dx0), round(bot_stub)))
        p.lineTo((round(ix0), round(bot_stub)))
        if bot_stub > iy0 + ir:
            p.lineTo((round(ix0), round(iy0 + ir)))
        p.curveTo((round(ix0), round(iy0 + ir - iky)), (round(ix0 + ir - ikx), round(iy0)), (round(ix0 + ir), round(iy0)))
        p.lineTo((round(ix1 - ir), round(iy0)))
        p.curveTo((round(ix1 - ir + ikx), round(iy0)), (round(ix1), round(iy0 + ir - iky)), (round(ix1), round(iy0 + ir)))
        p.lineTo((round(ix1), round(mid_y - SH - ir)))
        p.curveTo((round(ix1), round(mid_y - SH - ir + iky)), (round(ix1 - ir + ikx), round(mid_y - SH)), (round(ix1 - ir), round(mid_y - SH)))
        p.lineTo((round(dx0), round(mid_y - SH)))
        p.closePath()
    reg(ord("5"), DW, draw_5)

    # 6 - squared lower bowl + curved top-left hook (CW outer + CCW hole!)
    def draw_6(d: Draw) -> None:
        y0, y1 = -OV, H + OV
        mid_y = H * 0.56
        r = min(RO * 0.88, (dx1 - dx0) * 0.42, (mid_y - y0) * 0.46)
        ir = max(10.0, r - max(SW, SH) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1, iy0, iy1 = dx0 + SW, dx1 - SW, y0 + SH, y1 - SH
        top_stub = min(y1 - r, H * 0.78)
        # Outer contour (CW in Y-up: go UP left -> RIGHT top -> DOWN right -> LEFT bottom!)
        p = d.pen
        p.moveTo((round(dx0), round(y0 + r)))
        p.lineTo((round(dx0), round(y1 - r)))
        p.curveTo((round(dx0), round(y1 - r + ky)), (round(dx0 + r - kx), round(y1)), (round(dx0 + r), round(y1)))
        p.lineTo((round(dx1 - r), round(y1)))
        p.curveTo((round(dx1 - r + kx), round(y1)), (round(dx1), round(y1 - r + ky)), (round(dx1), round(y1 - r)))
        p.lineTo((round(dx1), round(top_stub)))
        p.lineTo((round(ix1), round(top_stub)))
        if top_stub < iy1 - ir:
            p.lineTo((round(ix1), round(iy1 - ir)))
        p.curveTo((round(ix1), round(iy1 - ir + iky)), (round(ix1 - ir + ikx), round(iy1)), (round(ix1 - ir), round(iy1)))
        p.lineTo((round(ix0 + ir), round(iy1)))
        p.curveTo((round(ix0 + ir - ikx), round(iy1)), (round(ix0), round(iy1 - ir + iky)), (round(ix0), round(iy1 - ir)))
        p.lineTo((round(ix0), round(mid_y)))
        p.lineTo((round(dx1 - r), round(mid_y)))
        p.curveTo((round(dx1 - r + kx), round(mid_y)), (round(dx1), round(mid_y - r + ky)), (round(dx1), round(mid_y - r)))
        p.lineTo((round(dx1), round(y0 + r)))
        p.curveTo((round(dx1), round(y0 + r - ky)), (round(dx1 - r + kx), round(y0)), (round(dx1 - r), round(y0)))
        p.lineTo((round(dx0 + r), round(y0)))
        p.curveTo((round(dx0 + r - kx), round(y0)), (round(dx0), round(y0 + r - ky)), (round(dx0), round(y0 + r)))
        p.closePath()
        # Inner bowl hole (CCW)
        d.rrect(ix0, iy0, ix1, mid_y - SH, ir, ir, hole=True)
    reg(ord("6"), DW, draw_6)

    # 7 - flat top bar + bold mecha diagonal stem
    def draw_7(d: Draw) -> None:
        d.rect(dx0, H - SH, dx1, H)
        d.poly([(dx1 - SW * 1.18, H - SH * 0.5), (dx1, H - SH * 0.5), (dx0 + SW * 1.65, 0), (dx0 + SW * 0.42, 0)])
    reg(ord("7"), DW, draw_7)

    # 8 - double stacked squared bowls
    def draw_8(d: Draw) -> None:
        y0, y1 = -OV, H + OV
        mid_y = H * 0.52
        r = min(RO * 0.86, (dx1 - dx0) * 0.42, (y1 - mid_y + SH * 0.5) * 0.48)
        d.ring_rrect(dx0, mid_y - SH * 0.45, dx1, y1, SW, SH, r)
        d.ring_rrect(dx0, y0, dx1, mid_y + SH * 0.55, SW, SH, r)
    reg(ord("8"), DW, draw_8)

    # 9 - 180-degree rotated 6 (CW outer + CCW hole!)
    def draw_9(d: Draw) -> None:
        y0, y1 = -OV, H + OV
        mid_y = H * 0.44
        r = min(RO * 0.88, (dx1 - dx0) * 0.42, (y1 - mid_y) * 0.46)
        ir = max(10.0, r - max(SW, SH) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1, iy0, iy1 = dx0 + SW, dx1 - SW, y0 + SH, y1 - SH
        bot_stub = max(y0 + r, H * 0.22)
        # Outer contour (CW in Y-up!)
        p = d.pen
        p.moveTo((round(dx1), round(y1 - r)))
        p.lineTo((round(dx1), round(y0 + r)))
        p.curveTo((round(dx1), round(y0 + r - ky)), (round(dx1 - r + kx), round(y0)), (round(dx1 - r), round(y0)))
        p.lineTo((round(dx0 + r), round(y0)))
        p.curveTo((round(dx0 + r - kx), round(y0)), (round(dx0), round(y0 + r - ky)), (round(dx0), round(y0 + r)))
        p.lineTo((round(dx0), round(bot_stub)))
        p.lineTo((round(ix0), round(bot_stub)))
        if bot_stub > iy0 + ir:
            p.lineTo((round(ix0), round(iy0 + ir)))
        p.curveTo((round(ix0), round(iy0 + ir - iky)), (round(ix0 + ir - ikx), round(iy0)), (round(ix0 + ir), round(iy0)))
        p.lineTo((round(ix1 - ir), round(iy0)))
        p.curveTo((round(ix1 - ir + ikx), round(iy0)), (round(ix1), round(iy0 + ir - iky)), (round(ix1), round(iy0 + ir)))
        p.lineTo((round(ix1), round(mid_y)))
        p.lineTo((round(dx0 + r), round(mid_y)))
        p.curveTo((round(dx0 + r - kx), round(mid_y)), (round(dx0), round(mid_y + r - ky)), (round(dx0), round(mid_y + r)))
        p.lineTo((round(dx0), round(y1 - r)))
        p.curveTo((round(dx0), round(y1 - r + ky)), (round(dx0 + r - kx), round(y1)), (round(dx0 + r), round(y1)))
        p.lineTo((round(dx1 - r), round(y1)))
        p.curveTo((round(dx1 - r + kx), round(y1)), (round(dx1), round(y1 - r + ky)), (round(dx1), round(y1 - r)))
        p.closePath()
        # Inner bowl hole (CCW)
        d.rrect(ix0, mid_y + SH, ix1, iy1, ir, ir, hole=True)
    reg(ord("9"), DW, draw_9)

    # ============================================================== LOWERCASE a-z (Signature AC2 Mecha UI!)

    lsw = SW * 0.94
    lsh = SH * 0.94
    lro = RO * 0.85
    lri = max(12.0, lro - lsw * 0.72)

    # a - AC2 signature flat-top arched tech 'a' with squared lower bowl
    def draw_a(d: Draw) -> None:
        y0, y1 = -OV, X + OV
        mid_y = X * 0.56
        r = min(lro * 0.9, (lx1 - lx0) * 0.42, (mid_y - y0) * 0.48)
        ir = max(10.0, r - max(lsw, lsh) * 0.72)
        # Right stem curving across top
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix1, iy1 = lx1 - lsw, y1 - lsh
        p = d.pen
        p.moveTo((round(lx0 + lsw * 0.25), round(y1)))
        p.lineTo((round(lx1 - r), round(y1)))
        p.curveTo((round(lx1 - r + kx), round(y1)), (round(lx1), round(y1 - r + ky)), (round(lx1), round(y1 - r)))
        p.lineTo((round(lx1), 0))
        p.lineTo((round(ix1), 0))
        p.lineTo((round(ix1), round(iy1 - ir)))
        p.curveTo((round(ix1), round(iy1 - ir + iky)), (round(ix1 - ir + ikx), round(iy1)), (round(ix1 - ir), round(iy1)))
        p.lineTo((round(lx0 + lsw * 0.25), round(iy1)))
        p.closePath()
        # Lower squared bowl
        d.ring_rrect(lx0, y0, lx1, mid_y, lsw, lsh, r, tr=False, br=False)
    reg(ord("a"), LW, draw_a)

    # b - ascender stem + squared bowl
    def draw_b(d: Draw) -> None:
        r = min(lro * 0.92, (lx1 - lx0) * 0.44, X * 0.44)
        d.rect(lx0, 0, lx0 + lsw, H)
        d.ring_rrect(lx0, -OV, lx1, X + OV, lsw, lsh, r, tl=False, bl=False)
    reg(ord("b"), LW, draw_b)

    # c - squared open c
    def draw_c(d: Draw) -> None:
        cw = LW * 0.94
        cx1 = cw - SB
        y0, y1 = -OV, X + OV
        r = min(lro * 0.92, (cx1 - lx0) * 0.44, (y1 - y0) * 0.44)
        ir = max(10.0, r - max(lsw, lsh) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1, iy0, iy1 = lx0 + lsw, cx1 - lsw, y0 + lsh, y1 - lsh
        top_stub = min(y1 - r, X * 0.72)
        bot_stub = max(y0 + r, X * 0.28)
        p = d.pen
        p.moveTo((round(cx1), round(top_stub)))
        p.lineTo((round(cx1), round(y1 - r)))
        p.curveTo((round(cx1), round(y1 - r + ky)), (round(cx1 - r + kx), round(y1)), (round(cx1 - r), round(y1)))
        p.lineTo((round(lx0 + r), round(y1)))
        p.curveTo((round(lx0 + r - kx), round(y1)), (round(lx0), round(y1 - r + ky)), (round(lx0), round(y1 - r)))
        p.lineTo((round(lx0), round(y0 + r)))
        p.curveTo((round(lx0), round(y0 + r - ky)), (round(lx0 + r - kx), round(y0)), (round(lx0 + r), round(y0)))
        p.lineTo((round(cx1 - r), round(y0)))
        p.curveTo((round(cx1 - r + kx), round(y0)), (round(cx1), round(y0 + r - ky)), (round(cx1), round(y0 + r)))
        p.lineTo((round(cx1), round(bot_stub)))
        p.lineTo((round(ix1), round(bot_stub)))
        if bot_stub > iy0 + ir:
            p.lineTo((round(ix1), round(iy0 + ir)))
        p.curveTo((round(ix1), round(iy0 + ir - iky)), (round(ix1 - ir + ikx), round(iy0)), (round(ix1 - ir), round(iy0)))
        p.lineTo((round(ix0 + ir), round(iy0)))
        p.curveTo((round(ix0 + ir - ikx), round(iy0)), (round(ix0), round(iy0 + ir - iky)), (round(ix0), round(iy0 + ir)))
        p.lineTo((round(ix0), round(iy1 - ir)))
        p.curveTo((round(ix0), round(iy1 - ir + iky)), (round(ix0 + ir - ikx), round(iy1)), (round(ix0 + ir), round(iy1)))
        p.lineTo((round(ix1 - ir), round(iy1)))
        p.curveTo((round(ix1 - ir + ikx), round(iy1)), (round(ix1), round(iy1 - ir + iky)), (round(ix1), round(iy1 - ir)))
        if top_stub < iy1 - ir:
            p.lineTo((round(ix1), round(top_stub)))
        p.closePath()
    reg(ord("c"), LW * 0.94, draw_c)

    # d - squared bowl + right ascender stem
    def draw_d(d: Draw) -> None:
        r = min(lro * 0.92, (lx1 - lx0) * 0.44, X * 0.44)
        d.rect(lx1 - lsw, 0, lx1, H)
        d.ring_rrect(lx0, -OV, lx1, X + OV, lsw, lsh, r, tr=False, br=False)
    reg(ord("d"), LW, draw_d)

    # e - ICONIC ARMORED CORE 2 OPEN-RIGHT UNCIAL-TECH 'e' (Є-like squared C + middle bar!)
    def draw_e(d: Draw) -> None:
        ew = LW * 0.96
        ex1 = ew - SB
        y0, y1 = -OV, X + OV
        r = min(lro * 0.95, (ex1 - lx0) * 0.44, (y1 - y0) * 0.44)
        ir = max(10.0, r - max(lsw, lsh) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, iy0, iy1 = lx0 + lsw, y0 + lsh, y1 - lsh
        p = d.pen
        # Open C with full-width flat top & bottom terminals + centered horizontal bar!
        p.moveTo((round(ex1), round(y1)))
        p.lineTo((round(lx0 + r), round(y1)))
        p.curveTo((round(lx0 + r - kx), round(y1)), (round(lx0), round(y1 - r + ky)), (round(lx0), round(y1 - r)))
        p.lineTo((round(lx0), round(y0 + r)))
        p.curveTo((round(lx0), round(y0 + r - ky)), (round(lx0 + r - kx), round(y0)), (round(lx0 + r), round(y0)))
        p.lineTo((round(ex1), round(y0)))
        p.lineTo((round(ex1), round(iy0)))
        p.lineTo((round(ix0 + ir), round(iy0)))
        p.curveTo((round(ix0 + ir - ikx), round(iy0)), (round(ix0), round(iy0 + ir - iky)), (round(ix0), round(iy0 + ir)))
        p.lineTo((round(ix0), round(iy1 - ir)))
        p.curveTo((round(ix0), round(iy1 - ir + iky)), (round(ix0 + ir - ikx), round(iy1)), (round(ix0 + ir), round(iy1)))
        p.lineTo((round(ex1), round(iy1)))
        p.closePath()
        # Signature middle horizontal bar
        d.rect(lx0 + lsw * 0.5, X * 0.5 - lsh * 0.48, ex1 - lsw * 0.2, X * 0.5 + lsh * 0.52)
    reg(ord("e"), LW * 0.96, draw_e)

    # f - squared hook top + crisp crossbar
    def draw_f(d: Draw) -> None:
        fw = LW * 0.72
        fx1 = fw - SB * 0.6
        stem_x = lx0 + lsw * 0.7
        r = min(lro * 0.85, (fx1 - stem_x) * 0.65, (H - X) * 0.85)
        ir = max(10.0, r - max(lsw, lsh) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        p = d.pen
        p.moveTo((round(fx1), round(H + OV)))
        p.lineTo((round(stem_x + r), round(H + OV)))
        p.curveTo((round(stem_x + r - kx), round(H + OV)), (round(stem_x), round(H + OV - r + ky)), (round(stem_x), round(H + OV - r)))
        p.lineTo((round(stem_x), 0))
        p.lineTo((round(stem_x + lsw), 0))
        p.lineTo((round(stem_x + lsw), round(H + OV - lsh - ir)))
        p.curveTo((round(stem_x + lsw), round(H + OV - lsh - ir + iky)), (round(stem_x + lsw + ir - ikx), round(H + OV - lsh)), (round(stem_x + lsw + ir), round(H + OV - lsh)))
        p.lineTo((round(fx1), round(H + OV - lsh)))
        p.closePath()
        d.rect(lx0, X - lsh, fx1, X)
    reg(ord("f"), LW * 0.72, draw_f)

    # g - squared bowl + right stem curving cleanly left at descender
    def draw_g(d: Draw) -> None:
        r = min(lro * 0.9, (lx1 - lx0) * 0.44, X * 0.44)
        d.ring_rrect(lx0, -OV, lx1, X + OV, lsw, lsh, r, tr=False, br=False)
        # Descender hook curving left to D
        dr = min(lro * 0.85, (lx1 - lx0) * 0.42, abs(D) * 0.92)
        idr = max(10.0, dr - max(lsw, lsh) * 0.72)
        kx, ky = dr * KAPPA, dr * KAPPA
        ikx, iky = idr * KAPPA, idr * KAPPA
        ix1 = lx1 - lsw
        p = d.pen
        p.moveTo((round(lx1), round(X + OV)))
        p.lineTo((round(lx1), round(D + dr)))
        p.curveTo((round(lx1), round(D + dr - ky)), (round(lx1 - dr + kx), round(D)), (round(lx1 - dr), round(D)))
        p.lineTo((round(lx0 + lsw * 0.3), round(D)))
        p.lineTo((round(lx0 + lsw * 0.3), round(D + lsh)))
        p.lineTo((round(ix1 - idr), round(D + lsh)))
        p.curveTo((round(ix1 - idr + ikx), round(D + lsh)), (round(ix1), round(D + lsh + idr - iky)), (round(ix1), round(D + lsh + idr)))
        p.lineTo((round(ix1), round(X + OV)))
        p.closePath()
    reg(ord("g"), LW, draw_g)

    # h - ascender stem + squared arch
    def draw_h(d: Draw) -> None:
        r = min(lro * 0.88, (lx1 - lx0) * 0.42, X * 0.42)
        ir = max(10.0, r - max(lsw, lsh) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix1, iy1 = lx1 - lsw, X + OV - lsh
        d.rect(lx0, 0, lx0 + lsw, H)
        p = d.pen
        p.moveTo((round(lx0 + lsw * 0.5), round(X + OV)))
        p.lineTo((round(lx1 - r), round(X + OV)))
        p.curveTo((round(lx1 - r + kx), round(X + OV)), (round(lx1), round(X + OV - r + ky)), (round(lx1), round(X + OV - r)))
        p.lineTo((round(lx1), 0))
        p.lineTo((round(ix1), 0))
        p.lineTo((round(ix1), round(iy1 - ir)))
        p.curveTo((round(ix1), round(iy1 - ir + iky)), (round(ix1 - ir + ikx), round(iy1)), (round(ix1 - ir), round(iy1)))
        p.lineTo((round(lx0 + lsw * 0.5), round(iy1)))
        p.closePath()
    reg(ord("h"), LW, draw_h)

    # i - clean stem + square tech dot
    iw_lc = lsw + SB * 1.9
    def draw_i(d: Draw) -> None:
        x0 = (iw_lc - lsw) * 0.5
        d.rect(x0, 0, x0 + lsw, X)
        dot_y0 = X + max(65.0, (H - X) * 0.35)
        d.rect(x0, dot_y0, x0 + lsw, min(H, dot_y0 + lsh * 1.15))
    reg(ord("i"), iw_lc, draw_i)

    # j - clean stem curving left at descender + square dot
    jw_lc = LW * 0.62
    def draw_j(d: Draw) -> None:
        jx1 = jw_lc - SB
        dr = min(lro * 0.85, (jx1 - lx0) * 0.6, abs(D) * 0.92)
        idr = max(10.0, dr - max(lsw, lsh) * 0.72)
        kx, ky = dr * KAPPA, dr * KAPPA
        ikx, iky = idr * KAPPA, idr * KAPPA
        ix1 = jx1 - lsw
        p = d.pen
        p.moveTo((round(jx1), round(X)))
        p.lineTo((round(jx1), round(D + dr)))
        p.curveTo((round(jx1), round(D + dr - ky)), (round(jx1 - dr + kx), round(D)), (round(jx1 - dr), round(D)))
        p.lineTo((round(lx0), round(D)))
        p.lineTo((round(lx0), round(D + lsh)))
        p.lineTo((round(ix1 - idr), round(D + lsh)))
        p.curveTo((round(ix1 - idr + ikx), round(D + lsh)), (round(ix1), round(D + lsh + idr - iky)), (round(ix1), round(D + lsh + idr)))
        p.lineTo((round(ix1), round(X)))
        p.closePath()
        dot_y0 = X + max(65.0, (H - X) * 0.35)
        d.rect(ix1, dot_y0, jx1, min(H, dot_y0 + lsh * 1.15))
    reg(ord("j"), jw_lc, draw_j)

    # k
    def draw_k(d: Draw) -> None:
        kw = LW * 0.96
        kx1 = kw - SB
        d.rect(lx0, 0, lx0 + lsw, H)
        junc_y = X * 0.44
        d.poly([(lx0 + lsw * 0.85, junc_y), (kx1 - lsw * 1.1, X), (kx1, X), (lx0 + lsw * 0.95, junc_y - lsh * 0.7)])
        d.poly([(lx0 + lsw * 1.3, junc_y + lsh * 0.3), (kx1, 0), (kx1 - lsw * 1.15, 0), (lx0 + lsw * 0.65, junc_y - lsh * 0.25)])
    reg(ord("k"), LW * 0.96, draw_k)

    # l
    reg(ord("l"), iw_lc, lambda d: d.rect((iw_lc - lsw) * 0.5, 0, (iw_lc + lsw) * 0.5, H))

    # m - AC2 squared triple-legged flat-top arch
    def draw_m(d: Draw) -> None:
        mw = LW * 1.38
        mx1 = mw - SB
        mid_x = (lx0 + mx1) * 0.5
        r = min(lro * 0.72, (mx1 - lx0) * 0.22, X * 0.36)
        ir = max(8.0, r - max(lsw, lsh) * 0.7)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        d.rect(lx0, 0, lx0 + lsw, X)
        d.rect(mid_x - lsw * 0.5, 0, mid_x + lsw * 0.5, X + OV)
        # Right arch
        ix1, iy1 = mx1 - lsw, X + OV - lsh
        p = d.pen
        p.moveTo((round(lx0 + lsw * 0.5), round(X + OV)))
        p.lineTo((round(mx1 - r), round(X + OV)))
        p.curveTo((round(mx1 - r + kx), round(X + OV)), (round(mx1), round(X + OV - r + ky)), (round(mx1), round(X + OV - r)))
        p.lineTo((round(mx1), 0))
        p.lineTo((round(ix1), 0))
        p.lineTo((round(ix1), round(iy1 - ir)))
        p.curveTo((round(ix1), round(iy1 - ir + iky)), (round(ix1 - ir + ikx), round(iy1)), (round(ix1 - ir), round(iy1)))
        p.lineTo((round(lx0 + lsw * 0.5), round(iy1)))
        p.closePath()
    reg(ord("m"), LW * 1.38, draw_m)

    # n - AC2 squared arch
    def draw_n(d: Draw) -> None:
        r = min(lro * 0.88, (lx1 - lx0) * 0.42, X * 0.42)
        ir = max(10.0, r - max(lsw, lsh) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix1, iy1 = lx1 - lsw, X + OV - lsh
        d.rect(lx0, 0, lx0 + lsw, X)
        p = d.pen
        p.moveTo((round(lx0 + lsw * 0.5), round(X + OV)))
        p.lineTo((round(lx1 - r), round(X + OV)))
        p.curveTo((round(lx1 - r + kx), round(X + OV)), (round(lx1), round(X + OV - r + ky)), (round(lx1), round(X + OV - r)))
        p.lineTo((round(lx1), 0))
        p.lineTo((round(ix1), 0))
        p.lineTo((round(ix1), round(iy1 - ir)))
        p.curveTo((round(ix1), round(iy1 - ir + iky)), (round(ix1 - ir + ikx), round(iy1)), (round(ix1 - ir), round(iy1)))
        p.lineTo((round(lx0 + lsw * 0.5), round(iy1)))
        p.closePath()
    reg(ord("n"), LW, draw_n)

    # o
    def draw_o(d: Draw) -> None:
        r = min(lro * 0.92, (lx1 - lx0) * 0.45, (X + 2 * OV) * 0.45)
        d.ring_rrect(lx0, -OV, lx1, X + OV, lsw, lsh, r)
    reg(ord("o"), LW, draw_o)

    # p
    def draw_p(d: Draw) -> None:
        r = min(lro * 0.92, (lx1 - lx0) * 0.44, X * 0.44)
        d.rect(lx0, D, lx0 + lsw, X)
        d.ring_rrect(lx0, -OV, lx1, X + OV, lsw, lsh, r, tl=False, bl=False)
    reg(ord("p"), LW, draw_p)

    # q
    def draw_q(d: Draw) -> None:
        r = min(lro * 0.92, (lx1 - lx0) * 0.44, X * 0.44)
        d.rect(lx1 - lsw, D, lx1, X)
        d.ring_rrect(lx0, -OV, lx1, X + OV, lsw, lsh, r, tr=False, br=False)
    reg(ord("q"), LW, draw_q)

    # r - AC2 crisp vertical stem + straight horizontal top arm
    def draw_r(d: Draw) -> None:
        rw = LW * 0.74
        rx1 = rw - SB * 0.7
        r = min(lro * 0.72, (rx1 - lx0) * 0.45, X * 0.35)
        ir = max(10.0, r - max(lsw, lsh) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, iy1 = lx0 + lsw, X + OV - lsh
        p = d.pen
        p.moveTo((round(rx1), round(X + OV)))
        p.lineTo((round(lx0 + r), round(X + OV)))
        p.curveTo((round(lx0 + r - kx), round(X + OV)), (round(lx0), round(X + OV - r + ky)), (round(lx0), round(X + OV - r)))
        p.lineTo((round(lx0), 0))
        p.lineTo((round(ix0), 0))
        p.lineTo((round(ix0), round(iy1 - ir)))
        p.curveTo((round(ix0), round(iy1 - ir + iky)), (round(ix0 + ir - ikx), round(iy1)), (round(ix0 + ir), round(iy1)))
        p.lineTo((round(rx1), round(iy1)))
        p.closePath()
    reg(ord("r"), LW * 0.74, draw_r)

    # s - squared mecha lowercase s
    def draw_s(d: Draw) -> None:
        sw_adv = LW * 0.94
        sx1 = sw_adv - SB
        y0, y1 = -OV, X + OV
        mid_y = X * 0.52
        r = min(lro * 0.82, (sx1 - lx0) * 0.40, (y1 - mid_y + lsh * 0.5) * 0.48)
        ir = max(8.0, r - max(lsw, lsh) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1 = lx0 + lsw, sx1 - lsw
        iy0, iy1 = y0 + lsh, y1 - lsh
        my_hi = mid_y + lsh * 0.48
        my_lo = mid_y - lsh * 0.48
        top_stub = min(y1 - r, max(my_hi + 16.0, X * 0.76))
        bot_stub = max(y0 + r, min(my_lo - 16.0, X * 0.24))
        p = d.pen
        p.moveTo((round(sx1), round(top_stub)))
        p.lineTo((round(sx1), round(y1 - r)))
        p.curveTo((round(sx1), round(y1 - r + ky)), (round(sx1 - r + kx), round(y1)), (round(sx1 - r), round(y1)))
        p.lineTo((round(lx0 + r), round(y1)))
        p.curveTo((round(lx0 + r - kx), round(y1)), (round(lx0), round(y1 - r + ky)), (round(lx0), round(y1 - r)))
        p.lineTo((round(lx0), round(my_lo + r)))
        p.curveTo((round(lx0), round(my_lo + r - ky)), (round(lx0 + r - kx), round(my_lo)), (round(lx0 + r), round(my_lo)))
        p.lineTo((round(ix1 - ir), round(my_lo)))
        p.curveTo((round(ix1 - ir + ikx), round(my_lo)), (round(ix1), round(my_lo - ir + iky)), (round(ix1), round(my_lo - ir)))
        p.lineTo((round(ix1), round(iy0 + ir)))
        p.curveTo((round(ix1), round(iy0 + ir - iky)), (round(ix1 - ir + ikx), round(iy0)), (round(ix1 - ir), round(iy0)))
        p.lineTo((round(ix0 + ir), round(iy0)))
        p.curveTo((round(ix0 + ir - ikx), round(iy0)), (round(ix0), round(iy0 + ir - iky)), (round(ix0), round(iy0 + ir)))
        if bot_stub > iy0 + ir:
            p.lineTo((round(ix0), round(bot_stub)))
        p.lineTo((round(lx0), round(bot_stub)))
        p.lineTo((round(lx0), round(y0 + r)))
        p.curveTo((round(lx0), round(y0 + r - ky)), (round(lx0 + r - kx), round(y0)), (round(lx0 + r), round(y0)))
        p.lineTo((round(sx1 - r), round(y0)))
        p.curveTo((round(sx1 - r + kx), round(y0)), (round(sx1), round(y0 + r - ky)), (round(sx1), round(y0 + r)))
        p.lineTo((round(sx1), round(my_hi - r)))
        p.curveTo((round(sx1), round(my_hi - r + ky)), (round(sx1 - r + kx), round(my_hi)), (round(sx1 - r), round(my_hi)))
        p.lineTo((round(ix0 + ir), round(my_hi)))
        p.curveTo((round(ix0 + ir - ikx), round(my_hi)), (round(ix0), round(my_hi + ir - iky)), (round(ix0), round(my_hi + ir)))
        p.lineTo((round(ix0), round(iy1 - ir)))
        p.curveTo((round(ix0), round(iy1 - ir + iky)), (round(ix0 + ir - ikx), round(iy1)), (round(ix0 + ir), round(iy1)))
        p.lineTo((round(ix1 - ir), round(iy1)))
        p.curveTo((round(ix1 - ir + ikx), round(iy1)), (round(ix1), round(iy1 - ir + iky)), (round(ix1), round(iy1 - ir)))
        if top_stub < iy1 - ir:
            p.lineTo((round(ix1), round(top_stub)))
        p.closePath()
    reg(ord("s"), LW * 0.94, draw_s)

    # t - crisp vertical stem curving right at baseline + crossbar
    def draw_t(d: Draw) -> None:
        tw = LW * 0.74
        tx1 = tw - SB * 0.65
        stem_x = lx0 + lsw * 0.75
        r = min(lro * 0.82, (tx1 - stem_x) * 0.65, X * 0.35)
        ir = max(10.0, r - max(lsw, lsh) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        y0 = -OV
        p = d.pen
        p.moveTo((round(stem_x), round(H * 0.92)))
        p.lineTo((round(stem_x + lsw), round(H * 0.92)))
        p.lineTo((round(stem_x + lsw), round(y0 + lsh + ir)))
        p.curveTo((round(stem_x + lsw), round(y0 + lsh + ir - iky)), (round(stem_x + lsw + ir - ikx), round(y0 + lsh)), (round(stem_x + lsw + ir), round(y0 + lsh)))
        p.lineTo((round(tx1), round(y0 + lsh)))
        p.lineTo((round(tx1), round(y0)))
        p.lineTo((round(stem_x + r), round(y0)))
        p.curveTo((round(stem_x + r - kx), round(y0)), (round(stem_x), round(y0 + r - ky)), (round(stem_x), round(y0 + r)))
        p.closePath()
        d.rect(lx0, X - lsh, tx1, X)
    reg(ord("t"), LW * 0.74, draw_t)

    # u - squared inverted arch
    def draw_u(d: Draw) -> None:
        y0 = -OV
        r = min(lro * 0.88, (lx1 - lx0) * 0.42, X * 0.42)
        ir = max(10.0, r - max(lsw, lsh) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, iy0 = lx0 + lsw, y0 + lsh
        d.rect(lx1 - lsw, 0, lx1, X)
        p = d.pen
        p.moveTo((round(lx0), round(X)))
        p.lineTo((round(lx0), round(y0 + r)))
        p.curveTo((round(lx0), round(y0 + r - ky)), (round(lx0 + r - kx), round(y0)), (round(lx0 + r), round(y0)))
        p.lineTo((round(lx1 - lsw * 0.5), round(y0)))
        p.lineTo((round(lx1 - lsw * 0.5), round(iy0)))
        p.lineTo((round(ix0 + ir), round(iy0)))
        p.curveTo((round(ix0 + ir - ikx), round(iy0)), (round(ix0), round(iy0 + ir - iky)), (round(ix0), round(iy0 + ir)))
        p.lineTo((round(ix0), round(X)))
        p.closePath()
    reg(ord("u"), LW, draw_u)

    # v
    def draw_v(d: Draw) -> None:
        vw = LW * 0.96
        vx1 = vw - SB
        mid_x = vw * 0.5
        bot_hw = lsw * 0.54
        d.poly([(lx0, X), (lx0 + lsw * 0.96, X), (mid_x + bot_hw, 0), (mid_x - bot_hw, 0)])
        d.poly([(vx1 - lsw * 0.96, X), (vx1, X), (mid_x + bot_hw, 0), (mid_x - bot_hw, 0)])
    reg(ord("v"), LW * 0.96, draw_v)

    # w - ICONIC ARMORED CORE 2 SQUARED FLAT-BOTTOMED 'ш'-STYLE 'w'!
    def draw_w(d: Draw) -> None:
        ww = LW * 1.38
        wx1 = ww - SB
        mid_x = (lx0 + wx1) * 0.5
        y0 = -OV
        r = min(lro * 0.72, (wx1 - lx0) * 0.22, X * 0.36)
        ir = max(8.0, r - max(lsw, lsh) * 0.7)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1, iy0 = lx0 + lsw, wx1 - lsw, y0 + lsh
        d.rect(mid_x - lsw * 0.5, y0, mid_x + lsw * 0.5, X)
        p = d.pen
        p.moveTo((round(lx0), round(X)))
        p.lineTo((round(lx0), round(y0 + r)))
        p.curveTo((round(lx0), round(y0 + r - ky)), (round(lx0 + r - kx), round(y0)), (round(lx0 + r), round(y0)))
        p.lineTo((round(wx1 - r), round(y0)))
        p.curveTo((round(wx1 - r + kx), round(y0)), (round(wx1), round(y0 + r - ky)), (round(wx1), round(y0 + r)))
        p.lineTo((round(wx1), round(X)))
        p.lineTo((round(ix1), round(X)))
        p.lineTo((round(ix1), round(iy0 + ir)))
        p.curveTo((round(ix1), round(iy0 + ir - iky)), (round(ix1 - ir + ikx), round(iy0)), (round(ix1 - ir), round(iy0)))
        p.lineTo((round(ix0 + ir), round(iy0)))
        p.curveTo((round(ix0 + ir - ikx), round(iy0)), (round(ix0), round(iy0 + ir - iky)), (round(ix0), round(iy0 + ir)))
        p.lineTo((round(ix0), round(X)))
        p.closePath()
    reg(ord("w"), LW * 1.38, draw_w)

    # x
    def draw_x(d: Draw) -> None:
        xw = LW * 0.94
        xx1 = xw - SB
        d.poly([(lx0, X), (lx0 + lsw * 1.15, X), (xx1, 0), (xx1 - lsw * 1.15, 0)])
        d.poly([(xx1 - lsw * 1.15, X), (xx1, X), (lx0 + lsw * 1.15, 0), (lx0, 0)])
    reg(ord("x"), LW * 0.94, draw_x)

    # y - AC2 squared U-cup + vertical right descender curving left!
    def draw_y(d: Draw) -> None:
        y0 = -OV
        r = min(lro * 0.88, (lx1 - lx0) * 0.42, X * 0.42)
        ir = max(10.0, r - max(lsw, lsh) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1, iy0 = lx0 + lsw, lx1 - lsw, y0 + lsh
        # Upper cup
        p = d.pen
        p.moveTo((round(lx0), round(X)))
        p.lineTo((round(lx0), round(y0 + r)))
        p.curveTo((round(lx0), round(y0 + r - ky)), (round(lx0 + r - kx), round(y0)), (round(lx0 + r), round(y0)))
        p.lineTo((round(lx1 - lsw * 0.5), round(y0)))
        p.lineTo((round(lx1 - lsw * 0.5), round(iy0)))
        p.lineTo((round(ix0 + ir), round(iy0)))
        p.curveTo((round(ix0 + ir - ikx), round(iy0)), (round(ix0), round(iy0 + ir - iky)), (round(ix0), round(iy0 + ir)))
        p.lineTo((round(ix0), round(X)))
        p.closePath()
        # Descender hook
        dr = min(lro * 0.85, (lx1 - lx0) * 0.42, abs(D) * 0.92)
        idr = max(10.0, dr - max(lsw, lsh) * 0.72)
        dkx, dky = dr * KAPPA, dr * KAPPA
        dikx, diky = idr * KAPPA, idr * KAPPA
        p.moveTo((round(lx1), round(X)))
        p.lineTo((round(lx1), round(D + dr)))
        p.curveTo((round(lx1), round(D + dr - dky)), (round(lx1 - dr + dkx), round(D)), (round(lx1 - dr), round(D)))
        p.lineTo((round(lx0 + lsw * 0.3), round(D)))
        p.lineTo((round(lx0 + lsw * 0.3), round(D + lsh)))
        p.lineTo((round(ix1 - idr), round(D + lsh)))
        p.curveTo((round(ix1 - idr + dikx), round(D + lsh)), (round(ix1), round(D + lsh + idr - diky)), (round(ix1), round(D + lsh + idr)))
        p.lineTo((round(ix1), round(X)))
        p.closePath()
    reg(ord("y"), LW, draw_y)

    # z
    def draw_z(d: Draw) -> None:
        zw = LW * 0.94
        zx1 = zw - SB
        d.rect(lx0, X - lsh, zx1, X)
        d.rect(lx0, 0, zx1, lsh)
        d.poly([(zx1 - lsw * 1.2, X - lsh * 0.6), (zx1, X - lsh * 0.6), (lx0 + lsw * 1.2, lsh * 0.6), (lx0, lsh * 0.6)])
    reg(ord("z"), LW * 0.94, draw_z)

    # ============================================================== PUNCTUATION & SYMBOLS

    pw_sm = SW + SB * 2.2
    mid_sm = pw_sm * 0.5

    # .
    reg(ord("."), pw_sm, lambda d: d.rect(mid_sm - SW * 0.55, 0, mid_sm + SW * 0.55, SH * 1.2))
    # ,
    def draw_comma(d: Draw) -> None:
        d.rect(mid_sm - SW * 0.55, 0, mid_sm + SW * 0.55, SH * 1.2)
        d.poly([(mid_sm - SW * 0.15, SH * 0.3), (mid_sm + SW * 0.55, SH * 0.3), (mid_sm - SW * 0.2, D * 0.85), (mid_sm - SW * 0.72, D * 0.85)])
    reg(ord(","), pw_sm, draw_comma)
    # :
    def draw_colon(d: Draw) -> None:
        d.rect(mid_sm - SW * 0.55, H * 0.16, mid_sm + SW * 0.55, H * 0.16 + SH * 1.2)
        d.rect(mid_sm - SW * 0.55, H * 0.56, mid_sm + SW * 0.55, H * 0.56 + SH * 1.2)
    reg(ord(":"), pw_sm, draw_colon)
    # ;
    def draw_semi(d: Draw) -> None:
        d.rect(mid_sm - SW * 0.55, H * 0.56, mid_sm + SW * 0.55, H * 0.56 + SH * 1.2)
        draw_comma(d)
    reg(ord(";"), pw_sm, draw_semi)
    # !
    def draw_bang(d: Draw) -> None:
        d.rect(mid_sm - SW * 0.5, SH * 2.2, mid_sm + SW * 0.5, H)
        d.rect(mid_sm - SW * 0.55, 0, mid_sm + SW * 0.55, SH * 1.2)
    reg(ord("!"), pw_sm, draw_bang)
    # ?
    def draw_quest(d: Draw) -> None:
        qw = W * 0.88
        qx1 = qw - SB
        mid_x = qw * 0.5
        y1 = H + OV
        mid_y = H * 0.44
        r = min(RO * 0.82, (qx1 - ux0) * 0.42, (y1 - mid_y) * 0.48)
        ir = max(10.0, r - max(SW, SH) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1, iy1 = ux0 + SW, qx1 - SW, y1 - SH
        top_stub = min(y1 - r, H * 0.72)
        stem_x0, stem_x1 = mid_x - SW * 0.5, mid_x + SW * 0.5
        p = d.pen
        p.moveTo((round(ux0), round(top_stub)))
        p.lineTo((round(ux0), round(y1 - r)))
        p.curveTo((round(ux0), round(y1 - r + ky)), (round(ux0 + r - kx), round(y1)), (round(ux0 + r), round(y1)))
        p.lineTo((round(qx1 - r), round(y1)))
        p.curveTo((round(qx1 - r + kx), round(y1)), (round(qx1), round(y1 - r + ky)), (round(qx1), round(y1 - r)))
        p.lineTo((round(qx1), round(mid_y + r)))
        p.curveTo((round(qx1), round(mid_y + r - ky)), (round(qx1 - r + kx), round(mid_y)), (round(qx1 - r), round(mid_y)))
        p.lineTo((round(stem_x1), round(mid_y)))
        p.lineTo((round(stem_x1), round(SH * 2.15)))
        p.lineTo((round(stem_x0), round(SH * 2.15)))
        p.lineTo((round(stem_x0), round(mid_y + SH)))
        p.lineTo((round(ix1 - ir), round(mid_y + SH)))
        p.curveTo((round(ix1 - ir + ikx), round(mid_y + SH)), (round(ix1), round(mid_y + SH + ir - iky)), (round(ix1), round(mid_y + SH + ir)))
        p.lineTo((round(ix1), round(iy1 - ir)))
        p.curveTo((round(ix1), round(iy1 - ir + iky)), (round(ix1 - ir + ikx), round(iy1)), (round(ix1 - ir), round(iy1)))
        p.lineTo((round(ix0 + ir), round(iy1)))
        p.curveTo((round(ix0 + ir - ikx), round(iy1)), (round(ix0), round(iy1 - ir + iky)), (round(ix0), round(iy1 - ir)))
        if top_stub < iy1 - ir:
            p.lineTo((round(ix0), round(top_stub)))
        p.closePath()
        d.rect(stem_x0, 0, stem_x1, SH * 1.2)
    reg(ord("?"), W * 0.88, draw_quest)

    # ' and " and `
    reg(ord("'"), pw_sm, lambda d: d.rect(mid_sm - SW * 0.48, H * 0.68, mid_sm + SW * 0.48, H))
    def draw_dquote(d: Draw) -> None:
        qw = SW * 2.7 + SB * 2.0
        d.rect(SB, H * 0.68, SB + SW * 0.9, H)
        d.rect(qw - SB - SW * 0.9, H * 0.68, qw - SB, H)
    reg(ord('"'), SW * 2.7 + SB * 2.0, draw_dquote)
    reg(ord("`"), pw_sm, lambda d: d.poly([(mid_sm - SW * 0.6, H), (mid_sm + SW * 0.2, H), (mid_sm + SW * 0.6, H * 0.72), (mid_sm - SW * 0.15, H * 0.72)]))

    # - _ + = ~
    reg(ord("-"), W * 0.76, lambda d: d.rect(SB, H * 0.46, W * 0.76 - SB, H * 0.46 + SH))
    reg(ord("_"), W * 0.90, lambda d: d.rect(SB * 0.5, -SH * 0.4, W * 0.90 - SB * 0.5, SH * 0.6))
    def draw_plus(d: Draw) -> None:
        pw = W * 0.86
        cx, cy = pw * 0.5, H * 0.46
        arm = (pw - SB * 2) * 0.5
        d.rect(cx - arm, cy - SH * 0.5, cx + arm, cy + SH * 0.5)
        d.rect(cx - SW * 0.5, cy - arm, cx + SW * 0.5, cy + arm)
    reg(ord("+"), W * 0.86, draw_plus)
    def draw_eq(d: Draw) -> None:
        pw = W * 0.86
        d.rect(SB, H * 0.30, pw - SB, H * 0.30 + SH)
        d.rect(SB, H * 0.56, pw - SB, H * 0.56 + SH)
    reg(ord("="), W * 0.86, draw_eq)
    def draw_tilde(d: Draw) -> None:
        pw = W * 0.86
        pts = []
        for i in range(13):
            t = i / 12.0
            pts.append((SB + (pw - 2 * SB) * t, H * 0.48 + math.sin(t * 2 * math.pi) * 48.0))
        d.polyline_stroke(pts, SH * 0.85)
    reg(ord("~"), W * 0.86, draw_tilde)

    # / and \ and |
    def draw_slash(d: Draw) -> None:
        sw_adv = W * 0.74
        d.poly([(SB, -OV * 2), (SB + SW * 1.05, -OV * 2), (sw_adv - SB, H + OV * 2), (sw_adv - SB - SW * 1.05, H + OV * 2)])
    reg(ord("/"), W * 0.74, draw_slash)
    def draw_bslash(d: Draw) -> None:
        sw_adv = W * 0.74
        d.poly([(SB, H + OV * 2), (SB + SW * 1.05, H + OV * 2), (sw_adv - SB, -OV * 2), (sw_adv - SB - SW * 1.05, -OV * 2)])
    reg(ord("\\"), W * 0.74, draw_bslash)
    reg(ord("|"), pw_sm, lambda d: d.rect(mid_sm - SW * 0.45, D, mid_sm + SW * 0.45, H + 40))

    # %
    def draw_pct(d: Draw) -> None:
        pw = W * 1.04
        px1 = pw - SB
        d.poly([(ux0 + SW * 0.2, 0), (ux0 + SW * 1.2, 0), (px1 - SW * 0.2, H), (px1 - SW * 1.2, H)])
        sz = H * 0.34
        d.ring_rrect(ux0, H - sz, ux0 + sz * 1.05, H, SW * 0.72, SH * 0.72, sz * 0.34)
        d.ring_rrect(px1 - sz * 1.05, 0, px1, sz, SW * 0.72, SH * 0.72, sz * 0.34)
    reg(ord("%"), W * 1.04, draw_pct)

    # &
    def draw_amp(d: Draw) -> None:
        aw = W * 1.0
        ax1 = aw - SB
        top_x1 = ax1 - SW * 0.9
        mid_y = H * 0.48
        r_t = min(RO * 0.72, (top_x1 - ux0) * 0.42, (H - mid_y) * 0.48)
        r_b = min(RO * 0.8, (ax1 - ux0) * 0.38, mid_y * 0.48)
        d.ring_rrect(ux0 + SW * 0.45, mid_y - SH * 0.35, top_x1, H + OV, SW * 0.85, SH * 0.85, r_t)
        d.ring_rrect(ux0, -OV, ax1 - SW * 0.55, mid_y + SH * 0.45, SW * 0.88, SH * 0.88, r_b)
        d.poly([(ux0 + SW * 1.3, mid_y + SH * 0.1), (ux0 + SW * 2.25, mid_y + SH * 0.1), (ax1, 0), (ax1 - SW * 1.05, 0)])
        d.rect(ax1 - SW * 0.95, mid_y * 0.42, ax1, mid_y * 0.42 + SH * 0.9)
    reg(ord("&"), W, draw_amp)

    # ( ) [ ] { } < >
    bw = W * 0.56
    bx1 = bw - SB * 0.7
    def draw_lparen(d: Draw) -> None:
        r = min(RO * 1.1, (bx1 - SB) * 0.85)
        ir = max(10.0, r - SW * 0.7)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        p = d.pen
        p.moveTo((round(bx1), round(H + 30)))
        p.lineTo((round(SB + r), round(H + 30)))
        p.curveTo((round(SB + r - kx), round(H + 30)), (round(SB), round(H + 30 - r + ky)), (round(SB), round(H + 30 - r)))
        p.lineTo((round(SB), round(D * 0.6 + r)))
        p.curveTo((round(SB), round(D * 0.6 + r - ky)), (round(SB + r - kx), round(D * 0.6)), (round(SB + r), round(D * 0.6)))
        p.lineTo((round(bx1), round(D * 0.6)))
        p.lineTo((round(bx1), round(D * 0.6 + SH)))
        p.lineTo((round(SB + SW + ir), round(D * 0.6 + SH)))
        p.curveTo((round(SB + SW + ir - ikx), round(D * 0.6 + SH)), (round(SB + SW), round(D * 0.6 + SH + ir - iky)), (round(SB + SW), round(D * 0.6 + SH + ir)))
        p.lineTo((round(SB + SW), round(H + 30 - SH - ir)))
        p.curveTo((round(SB + SW), round(H + 30 - SH - ir + iky)), (round(SB + SW + ir - ikx), round(H + 30 - SH)), (round(SB + SW + ir), round(H + 30 - SH)))
        p.lineTo((round(bx1), round(H + 30 - SH)))
        p.closePath()
    reg(ord("("), bw, draw_lparen)
    def draw_rparen(d: Draw) -> None:
        r = min(RO * 1.1, (bx1 - SB) * 0.85)
        ir = max(10.0, r - SW * 0.7)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        p = d.pen
        p.moveTo((round(SB), round(H + 30)))
        p.lineTo((round(bx1 - r), round(H + 30)))
        p.curveTo((round(bx1 - r + kx), round(H + 30)), (round(bx1), round(H + 30 - r + ky)), (round(bx1), round(H + 30 - r)))
        p.lineTo((round(bx1), round(D * 0.6 + r)))
        p.curveTo((round(bx1), round(D * 0.6 + r - ky)), (round(bx1 - r + kx), round(D * 0.6)), (round(bx1 - r), round(D * 0.6)))
        p.lineTo((round(SB), round(D * 0.6)))
        p.lineTo((round(SB), round(D * 0.6 + SH)))
        p.lineTo((round(bx1 - SW - ir), round(D * 0.6 + SH)))
        p.curveTo((round(bx1 - SW - ir + ikx), round(D * 0.6 + SH)), (round(bx1 - SW), round(D * 0.6 + SH + ir - iky)), (round(bx1 - SW), round(D * 0.6 + SH + ir)))
        p.lineTo((round(bx1 - SW), round(H + 30 - SH - ir)))
        p.curveTo((round(bx1 - SW), round(H + 30 - SH - ir + iky)), (round(bx1 - SW - ir + ikx), round(H + 30 - SH)), (round(bx1 - SW - ir), round(H + 30 - SH)))
        p.lineTo((round(SB), round(H + 30 - SH)))
        p.closePath()
    reg(ord(")"), bw, draw_rparen)

    def draw_lbrack(d: Draw) -> None:
        d.rect(SB, D * 0.6, SB + SW, H + 30)
        d.rect(SB, H + 30 - SH, bx1, H + 30)
        d.rect(SB, D * 0.6, bx1, D * 0.6 + SH)
    reg(ord("["), bw, draw_lbrack)
    def draw_rbrack(d: Draw) -> None:
        d.rect(bx1 - SW, D * 0.6, bx1, H + 30)
        d.rect(SB, H + 30 - SH, bx1, H + 30)
        d.rect(SB, D * 0.6, bx1, D * 0.6 + SH)
    reg(ord("]"), bw, draw_rbrack)
    def draw_lbrace(d: Draw) -> None:
        draw_lparen(d)
        d.rect(SB * 0.35, H * 0.44, SB + SW * 0.5, H * 0.44 + SH)
    reg(ord("{"), bw, draw_lbrace)
    def draw_rbrace(d: Draw) -> None:
        draw_rparen(d)
        d.rect(bx1 - SW * 0.5, H * 0.44, bw - SB * 0.35, H * 0.44 + SH)
    reg(ord("}"), bw, draw_rbrace)

    def draw_lt(d: Draw) -> None:
        gw = W * 0.82
        gx1 = gw - SB
        d.polyline_stroke([(gx1, H * 0.78), (SB + SW * 0.5, H * 0.46), (gx1, H * 0.14)], SH * 0.95)
    reg(ord("<"), W * 0.82, draw_lt)
    def draw_gt(d: Draw) -> None:
        gw = W * 0.82
        gx1 = gw - SB
        d.polyline_stroke([(SB, H * 0.78), (gx1 - SW * 0.5, H * 0.46), (SB, H * 0.14)], SH * 0.95)
    reg(ord(">"), W * 0.82, draw_gt)

    # # $ * ^ @
    def draw_hash(d: Draw) -> None:
        hw = W * 0.94
        hx1 = hw - SB
        d.rect(ux0 + (hx1 - ux0) * 0.24, 0, ux0 + (hx1 - ux0) * 0.24 + SW * 0.85, H)
        d.rect(ux0 + (hx1 - ux0) * 0.64, 0, ux0 + (hx1 - ux0) * 0.64 + SW * 0.85, H)
        d.rect(ux0, H * 0.28, hx1, H * 0.28 + SH * 0.88)
        d.rect(ux0, H * 0.64, hx1, H * 0.64 + SH * 0.88)
    reg(ord("#"), W * 0.94, draw_hash)
    def draw_dollar(d: Draw) -> None:
        draw_S(d)
        d.rect(W * 0.5 - SW * 0.4, -75, W * 0.5 + SW * 0.4, H + 75)
    reg(ord("$"), W, draw_dollar)
    def draw_star(d: Draw) -> None:
        sw_adv = W * 0.78
        cx, cy = sw_adv * 0.5, H * 0.68
        arm = H * 0.26
        for k in range(3):
            ang = math.radians(k * 60 + 90)
            dx, dy = math.cos(ang) * arm, math.sin(ang) * arm
            d.diag_bar(cx - dx, cy - dy, cx + dx, cy + dy, SW * 0.72, flat_y=False)
    reg(ord("*"), W * 0.78, draw_star)
    def draw_caret(d: Draw) -> None:
        cw = W * 0.80
        d.polyline_stroke([(SB, H * 0.55), (cw * 0.5, H), (cw - SB, H * 0.55)], SH * 0.92)
    reg(ord("^"), W * 0.80, draw_caret)
    def draw_at(d: Draw) -> None:
        aw = W * 1.12
        ax1 = aw - SB
        r = min(RO, (ax1 - ux0) * 0.44, H * 0.44)
        d.ring_rrect(ux0, -OV, ax1, H + OV, SW * 0.75, SH * 0.75, r)
        d.ring_rrect(ux0 + SW * 1.9, H * 0.22, ax1 - SW * 1.9, H * 0.78, SW * 0.7, SH * 0.7, r * 0.55)
    reg(ord("@"), W * 1.12, draw_at)

    # ============================================================== SPECIAL AC2 SYMBOLS

    # × (U+00D7) multiply
    def draw_mul(d: Draw) -> None:
        mw = W * 0.86
        cx, cy = mw * 0.5, H * 0.46
        arm = (mw - SB * 2.2) * 0.46
        d.diag_bar(cx - arm, cy - arm, cx + arm, cy + arm, SW * 0.92, flat_y=False)
        d.diag_bar(cx - arm, cy + arm, cx + arm, cy - arm, SW * 0.92, flat_y=False)
    reg(0x00D7, W * 0.86, draw_mul)

    # ÷ (U+00F7) divide
    def draw_div(d: Draw) -> None:
        dw = W * 0.86
        cx, cy = dw * 0.5, H * 0.46
        arm = (dw - SB * 2.0) * 0.5
        d.rect(cx - arm, cy - SH * 0.5, cx + arm, cy + SH * 0.5)
        dot = SW * 0.62
        d.rect(cx - dot, cy + arm * 0.55, cx + dot, cy + arm * 0.55 + dot * 1.8)
        d.rect(cx - dot, cy - arm * 0.55 - dot * 1.8, cx + dot, cy - arm * 0.55)
    reg(0x00F7, W * 0.86, draw_div)

    # ∞ (U+221E) infinity (HUD unlimited ammo!)
    def draw_inf(d: Draw) -> None:
        iw2 = W * 1.18
        ix1 = iw2 - SB
        mid_x = iw2 * 0.5
        y0, y1 = H * 0.14, H * 0.86
        r = min(RO * 0.85, (mid_x - ux0) * 0.46, (y1 - y0) * 0.46)
        d.ring_rrect(ux0, y0, mid_x + SW * 0.45, y1, SW * 0.88, SH * 0.88, r)
        d.ring_rrect(mid_x - SW * 0.45, y0, ix1, y1, SW * 0.88, SH * 0.88, r)
    reg(0x221E, W * 1.18, draw_inf)

    # Arrows ↑ ↓ ← → (U+2190..U+2193)
    aw_arr = W * 0.96
    acx, acy = aw_arr * 0.5, H * 0.5
    ax0, ax1 = SB, aw_arr - SB
    def draw_arrow_left(d: Draw) -> None:
        d.rect(ax0 + SW * 1.4, acy - SH * 0.5, ax1, acy + SH * 0.5)
        d.poly([(ax0, acy), (ax0 + (ax1 - ax0) * 0.46, H * 0.88), (ax0 + (ax1 - ax0) * 0.46, H * 0.12)])
    def draw_arrow_up(d: Draw) -> None:
        d.rect(acx - SW * 0.5, 0, acx + SW * 0.5, H - SH * 1.4)
        d.poly([(acx, H), (ax1, H * 0.52), (ax0, H * 0.52)])
    def draw_arrow_right(d: Draw) -> None:
        d.rect(ax0, acy - SH * 0.5, ax1 - SW * 1.4, acy + SH * 0.5)
        d.poly([(ax1, acy), (ax1 - (ax1 - ax0) * 0.46, H * 0.12), (ax1 - (ax1 - ax0) * 0.46, H * 0.88)])
    def draw_arrow_down(d: Draw) -> None:
        d.rect(acx - SW * 0.5, SH * 1.4, acx + SW * 0.5, H)
        d.poly([(acx, 0), (ax0, H * 0.48), (ax1, H * 0.48)])
    reg(0x2190, aw_arr, draw_arrow_left)
    reg(0x2191, aw_arr, draw_arrow_up)
    reg(0x2192, aw_arr, draw_arrow_right)
    reg(0x2193, aw_arr, draw_arrow_down)

    # Geometric PlayStation / menu shapes ○ (U+25CB), △ (U+25B3), □ (U+25A1)
    def draw_ps_circle(d: Draw) -> None:
        cx, cy = W * 0.5, H * 0.5
        ro = min(W - SB * 2, H) * 0.5
        ri = max(12.0, ro - SW * 0.92)
        d.circle(cx, cy, ro, hole=False)
        d.circle(cx, cy, ri, hole=True)
    reg(0x25CB, W, draw_ps_circle)

    def draw_ps_tri(d: Draw) -> None:
        cx = W * 0.5
        d.poly([(cx, H), (ux1, 0), (ux0, 0)], hole=False)
        ins = SW * 1.15
        d.poly([(cx, H - ins * 1.75), (ux1 - ins * 1.3, ins * 0.85), (ux0 + ins * 1.3, ins * 0.85)], hole=True)
    reg(0x25B3, W, draw_ps_tri)

    def draw_ps_sq(d: Draw) -> None:
        d.rect(ux0, 0, ux1, H, hole=False)
        d.rect(ux0 + SW * 0.92, SH * 0.92, ux1 - SW * 0.92, H - SH * 0.92, hole=True)
    reg(0x25A1, W, draw_ps_sq)

    # ============================================================== ROMAN NUMERALS Ⅰ..Ⅹ (U+2160..U+2169)
    # Used in AC2 Pilot Name & AC2 model names (e.g. "Ⅱ" in e2c555095d413d0 and I..X in Pilot Name!)

    def draw_roman_bars(d: Draw, count: int, width: float) -> None:
        x0, x1 = SB, width - SB
        d.rect(x0, H - SH * 0.88, x1, H)
        d.rect(x0, 0, x1, SH * 0.88)
        if count == 1:
            cx = width * 0.5
            d.rect(cx - SW * 0.5, 0, cx + SW * 0.5, H)
        else:
            span = (x1 - x0) - SW * 1.4
            for i in range(count):
                cx = x0 + SW * 0.7 + span * (i / (count - 1))
                d.rect(cx - SW * 0.44, 0, cx + SW * 0.44, H)

    reg(0x2160, W * 0.64, lambda d: draw_roman_bars(d, 1, W * 0.64))  # Ⅰ
    reg(0x2161, W * 0.84, lambda d: draw_roman_bars(d, 2, W * 0.84))  # Ⅱ
    reg(0x2162, W * 1.04, lambda d: draw_roman_bars(d, 3, W * 1.04))  # Ⅲ

    def draw_roman_combo(d: Draw, text: str, adv: float) -> None:
        # Clean top/bottom serif bars + inner strokes for Ⅳ..Ⅹ
        x0, x1 = SB, adv - SB
        d.rect(x0, H - SH * 0.78, x1, H)
        d.rect(x0, 0, x1, SH * 0.78)
        n = len(text)
        slot = (x1 - x0) / n
        for idx, ch in enumerate(text):
            sx0 = x0 + idx * slot + SW * 0.15
            sx1 = x0 + (idx + 1) * slot - SW * 0.15
            sm = (sx0 + sx1) * 0.5
            s = SW * (0.72 if n >= 3 else 0.82)
            if ch == "I":
                d.rect(sm - s * 0.5, 0, sm + s * 0.5, H)
            elif ch == "V":
                d.poly([(sx0, H), (sx0 + s, H), (sm + s * 0.5, 0), (sm - s * 0.5, 0)])
                d.poly([(sx1 - s, H), (sx1, H), (sm + s * 0.5, 0), (sm - s * 0.5, 0)])
            elif ch == "X":
                d.poly([(sx0, H), (sx0 + s, H), (sx1, 0), (sx1 - s, 0)])
                d.poly([(sx1 - s, H), (sx1, H), (sx0 + s, 0), (sx0, 0)])

    reg(0x2163, W * 1.05, lambda d: draw_roman_combo(d, "IV", W * 1.05))
    reg(0x2164, W * 0.94, lambda d: draw_roman_combo(d, "V", W * 0.94))
    reg(0x2165, W * 1.05, lambda d: draw_roman_combo(d, "VI", W * 1.05))
    reg(0x2166, W * 1.18, lambda d: draw_roman_combo(d, "VII", W * 1.18))
    reg(0x2167, W * 1.28, lambda d: draw_roman_combo(d, "VIII", W * 1.28))
    reg(0x2168, W * 1.05, lambda d: draw_roman_combo(d, "IX", W * 1.05))
    reg(0x2169, W * 0.94, lambda d: draw_roman_combo(d, "X", W * 0.94))

    # ============================================================== GREEK Α-Ω & α-ω (AC2 Pilot Name!)

    # Uppercase Greek sharing Latin forms
    reg(0x0391, W, draw_A)                  # Α
    reg(0x0392, W, draw_B)                  # Β
    reg(0x0395, W * 0.94, draw_E)           # Ε
    reg(0x0396, W, draw_Z)                  # Ζ
    reg(0x0397, W, draw_H)                  # Η
    reg(0x0399, iw, lambda d: d.rect(SB, 0, SB + SW, H))  # Ι
    reg(0x039A, W, draw_K)                  # Κ
    reg(0x039C, W * 1.12, draw_M)           # Μ
    reg(0x039D, W, draw_N)                  # Ν
    reg(0x039F, W, draw_O)                  # Ο
    reg(0x03A1, W * 0.96, draw_P)           # Ρ
    reg(0x03A4, W * 0.96, draw_T)           # Τ
    reg(0x03A5, W, draw_Y)                  # Υ
    reg(0x03A7, W, draw_X)                  # Χ

    # Γ (Gamma)
    def draw_Gamma(d: Draw) -> None:
        gw = W * 0.88
        d.rect(ux0, 0, ux0 + SW, H)
        d.rect(ux0, H - SH, gw - SB, H)
    reg(0x0393, W * 0.88, draw_Gamma)

    # Δ (Delta)
    def draw_Delta(d: Draw) -> None:
        mid_x = W * 0.5
        d.poly([(mid_x, H), (ux1, 0), (ux0, 0)], hole=False)
        d.poly([(mid_x, H - SH * 2.1), (ux1 - SW * 1.45, SH), (ux0 + SW * 1.45, SH)], hole=True)
    reg(0x0394, W, draw_Delta)

    # Θ (Theta)
    def draw_Theta(d: Draw) -> None:
        draw_O(d)
        d.rect(ux0 + SW * 1.1, H * 0.5 - SH * 0.48, ux1 - SW * 1.1, H * 0.5 + SH * 0.52)
    reg(0x0398, W, draw_Theta)

    # Λ (Lambda)
    def draw_Lambda(d: Draw) -> None:
        mid_x = W * 0.5
        top_hw = SW * 0.65
        d.poly([(ux0, 0), (mid_x - top_hw, H), (mid_x - top_hw + SW * 1.1, H), (ux0 + SW * 1.12, 0)])
        d.poly([(ux1 - SW * 1.12, 0), (mid_x + top_hw - SW * 1.1, H), (mid_x + top_hw, H), (ux1, 0)])
        d.rect(mid_x - top_hw, H - SH, mid_x + top_hw, H)
    reg(0x039B, W, draw_Lambda)

    # Ξ (Xi)
    def draw_Xi(d: Draw) -> None:
        d.rect(ux0, H - SH, ux1, H)
        d.rect(ux0 + SW * 0.6, H * 0.5 - SH * 0.48, ux1 - SW * 0.6, H * 0.5 + SH * 0.52)
        d.rect(ux0, 0, ux1, SH)
    reg(0x039E, W, draw_Xi)

    # Π (Pi)
    def draw_Pi(d: Draw) -> None:
        d.rect(ux0, 0, ux0 + SW, H)
        d.rect(ux1 - SW, 0, ux1, H)
        d.rect(ux0, H - SH, ux1, H)
    reg(0x03A0, W, draw_Pi)

    # Σ (Sigma)
    def draw_Sigma(d: Draw) -> None:
        d.rect(ux0, H - SH, ux1, H)
        d.rect(ux0, 0, ux1, SH)
        mid_x = ux0 + (ux1 - ux0) * 0.52
        d.poly([(ux0, H - SH * 0.5), (ux0 + SW * 1.25, H - SH * 0.5), (mid_x + SW * 0.4, H * 0.5), (mid_x - SW * 0.85, H * 0.5)])
        d.poly([(mid_x - SW * 0.85, H * 0.5), (mid_x + SW * 0.4, H * 0.5), (ux0 + SW * 1.25, SH * 0.5), (ux0, SH * 0.5)])
    reg(0x03A3, W, draw_Sigma)

    # Φ (Phi)
    def draw_Phi(d: Draw) -> None:
        mid_x = W * 0.5
        d.rect(mid_x - SW * 0.5, 0, mid_x + SW * 0.5, H)
        r = min(RO * 0.9, (ux1 - ux0) * 0.44, H * 0.34)
        d.ring_rrect(ux0, H * 0.16, ux1, H * 0.84, SW * 0.9, SH * 0.9, r)
    reg(0x03A6, W, draw_Phi)

    # Ψ (Psi)
    def draw_Psi(d: Draw) -> None:
        mid_x = W * 0.5
        d.rect(mid_x - SW * 0.5, 0, mid_x + SW * 0.5, H)
        r = min(RO * 0.85, (ux1 - ux0) * 0.42, H * 0.34)
        # U-shaped upper arms
        y0 = H * 0.28
        ir = max(10.0, r - max(SW, SH) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1, iy0 = ux0 + SW, ux1 - SW, y0 + SH
        p = d.pen
        p.moveTo((round(ux0), round(H)))
        p.lineTo((round(ux0), round(y0 + r)))
        p.curveTo((round(ux0), round(y0 + r - ky)), (round(ux0 + r - kx), round(y0)), (round(ux0 + r), round(y0)))
        p.lineTo((round(ux1 - r), round(y0)))
        p.curveTo((round(ux1 - r + kx), round(y0)), (round(ux1), round(y0 + r - ky)), (round(ux1), round(y0 + r)))
        p.lineTo((round(ux1), round(H)))
        p.lineTo((round(ix1), round(H)))
        p.lineTo((round(ix1), round(iy0 + ir)))
        p.curveTo((round(ix1), round(iy0 + ir - iky)), (round(ix1 - ir + ikx), round(iy0)), (round(ix1 - ir), round(iy0)))
        p.lineTo((round(ix0 + ir), round(iy0)))
        p.curveTo((round(ix0 + ir - ikx), round(iy0)), (round(ix0), round(iy0 + ir - iky)), (round(ix0), round(iy0 + ir)))
        p.lineTo((round(ix0), round(H)))
        p.closePath()
    reg(0x03A8, W, draw_Psi)

    # Ω (Omega)
    def draw_Omega(d: Draw) -> None:
        ow = W * 1.04
        ox1 = ow - SB
        mid_x = ow * 0.5
        y_arch = SH * 1.65
        gap = SW * 1.35
        r = min(RO * 1.0, (ox1 - ux0) * 0.44, (H + OV - y_arch) * 0.48)
        d.ring_rrect(ux0, y_arch, ox1, H + OV, SW, SH, r)
        # Foot bars + clear bottom center opening by drawing clean Omega legs
        d.rect(ux0, 0, mid_x - gap * 0.5, SH)
        d.rect(mid_x + gap * 0.5, 0, ox1, SH)
        d.rect(mid_x - gap * 0.5 - SW, 0, mid_x - gap * 0.5, y_arch + SH)
        d.rect(mid_x + gap * 0.5, 0, mid_x + gap * 0.5 + SW, y_arch + SH)
    # Better clean Omega with true bottom opening!
    def draw_Omega_clean(d: Draw) -> None:
        ow = W * 1.04
        ox1 = ow - SB
        mid_x = ow * 0.5
        y1 = H + OV
        y_base = SH
        gap = SW * 1.2
        r = min(RO * 0.95, (ox1 - ux0) * 0.44, (y1 - y_base) * 0.44)
        ir = max(10.0, r - max(SW, SH) * 0.72)
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1, iy1 = ux0 + SW, ox1 - SW, y1 - SH
        gl, gr = mid_x - gap * 0.5, mid_x + gap * 0.5
        p = d.pen
        p.moveTo((round(ux0), 0))
        p.lineTo((round(ux0), round(SH)))
        p.lineTo((round(gl - SW), round(SH)))
        p.lineTo((round(gl - SW), round(SH * 1.6)))
        p.lineTo((round(ux0 + r), round(SH * 1.6)))
        p.curveTo((round(ux0 + r - kx), round(SH * 1.6)), (round(ux0), round(SH * 1.6 + r - ky)), (round(ux0), round(SH * 1.6 + r)))
        p.lineTo((round(ux0), round(y1 - r)))
        p.curveTo((round(ux0), round(y1 - r + ky)), (round(ux0 + r - kx), round(y1)), (round(ux0 + r), round(y1)))
        p.lineTo((round(ox1 - r), round(y1)))
        p.curveTo((round(ox1 - r + kx), round(y1)), (round(ox1), round(y1 - r + ky)), (round(ox1), round(y1 - r)))
        p.lineTo((round(ox1), round(SH * 1.6 + r)))
        p.curveTo((round(ox1), round(SH * 1.6 + r - ky)), (round(ox1 - r + kx), round(SH * 1.6)), (round(ox1 - r), round(SH * 1.6)))
        p.lineTo((round(gr + SW), round(SH * 1.6)))
        p.lineTo((round(gr + SW), round(SH)))
        p.lineTo((round(ox1), round(SH)))
        p.lineTo((round(ox1), 0))
        p.lineTo((round(gr), 0))
        p.lineTo((round(gr), round(SH * 2.5)))
        p.lineTo((round(ix1 - ir), round(SH * 2.5)))
        p.curveTo((round(ix1 - ir + ikx), round(SH * 2.5)), (round(ix1), round(SH * 2.5 + ir - iky)), (round(ix1), round(SH * 2.5 + ir)))
        p.lineTo((round(ix1), round(iy1 - ir)))
        p.curveTo((round(ix1), round(iy1 - ir + iky)), (round(ix1 - ir + ikx), round(iy1)), (round(ix1 - ir), round(iy1)))
        p.lineTo((round(ix0 + ir), round(iy1)))
        p.curveTo((round(ix0 + ir - ikx), round(iy1)), (round(ix0), round(iy1 - ir + iky)), (round(ix0), round(iy1 - ir)))
        p.lineTo((round(ix0), round(SH * 2.5 + ir)))
        p.curveTo((round(ix0), round(SH * 2.5 + ir - iky)), (round(ix0 + ir - ikx), round(SH * 2.5)), (round(ix0 + ir), round(SH * 2.5)))
        p.lineTo((round(gl), round(SH * 2.5)))
        p.lineTo((round(gl), 0))
        p.closePath()
    reg(0x03A9, W * 1.04, draw_Omega_clean)

    # Lowercase Greek α-ω (U+03B1..U+03C9) — crisp clean geometric forms matching AC2 Pilot Name!
    def draw_alpha(d: Draw) -> None:
        r = min(lro * 0.9, (lx1 - lx0) * 0.36, X * 0.45)
        d.ring_rrect(lx0, -OV, lx1 - lsw * 1.1, X + OV, lsw * 0.9, lsh * 0.9, r)
        d.poly([(lx1 - lsw * 1.6, X), (lx1 - lsw * 0.6, X), (lx1, 0), (lx1 - lsw, 0)])
        d.poly([(lx1 - lsw, X), (lx1, X), (lx1 - lsw * 1.6, 0), (lx1 - lsw * 2.4, 0)])
    reg(0x03B1, LW, draw_alpha)

    def draw_beta(d: Draw) -> None:
        d.rect(lx0, D, lx0 + lsw, H)
        mid_y = H * 0.50
        d.ring_rrect(lx0, mid_y - lsh * 0.45, lx1 - lsw * 0.2, H + OV, lsw * 0.9, lsh * 0.9, lro * 0.85, tl=False, bl=False)
        d.ring_rrect(lx0, -OV, lx1, mid_y + lsh * 0.5, lsw * 0.9, lsh * 0.9, lro * 0.9, tl=False, bl=False)
    reg(0x03B2, LW, draw_beta)

    def draw_gamma(d: Draw) -> None:
        mid_x = LW * 0.5
        d.poly([(lx0, X), (lx0 + lsw, X), (mid_x + lsw * 0.5, 0), (mid_x - lsw * 0.5, 0)])
        d.poly([(lx1 - lsw, X), (lx1, X), (mid_x + lsw * 0.5, D), (mid_x - lsw * 0.5, D)])
    reg(0x03B3, LW, draw_gamma)

    def draw_delta(d: Draw) -> None:
        r = min(lro * 0.9, (lx1 - lx0) * 0.44, X * 0.44)
        d.ring_rrect(lx0, -OV, lx1, X + OV, lsw, lsh, r)
        d.polyline_stroke([(lx0 + lsw, X), (lx0 + lsw * 0.8, H * 0.92), (lx1 - lsw * 0.3, H * 0.92)], lsh * 0.9)
    reg(0x03B4, LW, draw_delta)

    reg(0x03B5, LW * 0.96, draw_e)  # ε matches our open uncial-tech e!

    def draw_zeta(d: Draw) -> None:
        d.rect(lx0, H * 0.88 - lsh, lx1, H * 0.88)
        d.polyline_stroke([(lx1 - lsw * 0.5, H * 0.84), (lx0 + lsw * 0.6, X * 0.42), (lx1 - lsw * 0.4, 0), (lx1 - lsw * 0.4, D)], lsw * 0.88)
    reg(0x03B6, LW, draw_zeta)

    def draw_eta(d: Draw) -> None:
        draw_n(d)
        d.rect(lx1 - lsw, D, lx1, 0)
    reg(0x03B7, LW, draw_eta)

    def draw_theta(d: Draw) -> None:
        r = min(lro * 0.92, (lx1 - lx0) * 0.44, H * 0.44)
        d.ring_rrect(lx0, -OV, lx1, H + OV, lsw * 0.9, lsh * 0.9, r)
        d.rect(lx0 + lsw * 0.8, H * 0.5 - lsh * 0.48, lx1 - lsw * 0.8, H * 0.5 + lsh * 0.52)
    reg(0x03B8, LW, draw_theta)

    reg(0x03B9, iw_lc, lambda d: d.rect((iw_lc - lsw) * 0.5, 0, (iw_lc + lsw) * 0.5, X))  # ι
    reg(0x03BA, LW * 0.96, draw_k)  # κ

    def draw_lambda(d: Draw) -> None:
        d.poly([(lx0 + lsw * 0.3, H), (lx0 + lsw * 1.35, H), (lx1, 0), (lx1 - lsw * 1.1, 0)])
        d.poly([(LW * 0.46, H * 0.54), (LW * 0.46 + lsw, H * 0.54), (lx0 + lsw * 1.1, 0), (lx0, 0)])
    reg(0x03BB, LW, draw_lambda)

    def draw_mu(d: Draw) -> None:
        draw_u(d)
        d.rect(lx0, D, lx0 + lsw, 0)
    reg(0x03BC, LW, draw_mu)

    reg(0x03BD, LW * 0.96, draw_v)  # ν

    def draw_xi(d: Draw) -> None:
        d.rect(lx0, H * 0.88 - lsh, lx1, H * 0.88)
        d.rect(lx0 + lsw * 0.5, X * 0.58, lx1 - lsw * 0.5, X * 0.58 + lsh * 0.9)
        d.polyline_stroke([(lx0 + lsw, X * 0.58), (lx0 + lsw * 0.5, lsh), (lx1 - lsw * 0.5, lsh), (lx1 - lsw * 0.5, D)], lsw * 0.82)
    reg(0x03BE, LW, draw_xi)

    reg(0x03BF, LW, draw_o)  # ο

    def draw_pi(d: Draw) -> None:
        d.rect(lx0, X - lsh, lx1, X)
        d.rect(lx0 + lsw * 0.65, 0, lx0 + lsw * 1.65, X)
        d.rect(lx1 - lsw * 1.65, 0, lx1 - lsw * 0.65, X)
    reg(0x03C0, LW, draw_pi)

    reg(0x03C1, LW, draw_p)  # ρ

    def draw_sigma(d: Draw) -> None:
        r = min(lro * 0.9, (lx1 - lx0) * 0.42, X * 0.44)
        d.ring_rrect(lx0, -OV, lx1 - lsw * 0.35, X + OV, lsw, lsh, r)
        d.rect(lx0 + (lx1 - lx0) * 0.45, X + OV - lsh, lx1 + SB * 0.25, X + OV)
    reg(0x03C3, LW, draw_sigma)
    reg(0x03C2, LW, draw_c)  # ς final sigma

    def draw_tau(d: Draw) -> None:
        tw = LW * 0.88
        cx = tw * 0.5
        d.rect(lx0, X - lsh, tw - SB, X)
        d.rect(cx - lsw * 0.5, 0, cx + lsw * 0.5, X)
    reg(0x03C4, LW * 0.88, draw_tau)

    reg(0x03C5, LW, draw_u)  # υ

    def draw_phi(d: Draw) -> None:
        cx = LW * 0.5
        d.rect(cx - lsw * 0.5, D, cx + lsw * 0.5, H * 0.88)
        r = min(lro * 0.9, (lx1 - lx0) * 0.44, X * 0.44)
        d.ring_rrect(lx0, -OV, lx1, X + OV, lsw * 0.9, lsh * 0.9, r)
    reg(0x03C6, LW, draw_phi)

    def draw_chi(d: Draw) -> None:
        d.poly([(lx0, X), (lx0 + lsw * 1.1, X), (lx1, D), (lx1 - lsw * 1.1, D)])
        d.poly([(lx1 - lsw * 1.1, X), (lx1, X), (lx0 + lsw * 1.1, D), (lx0, D)])
    reg(0x03C7, LW, draw_chi)

    def draw_psi(d: Draw) -> None:
        cx = LW * 0.5
        d.rect(cx - lsw * 0.5, D, cx + lsw * 0.5, H * 0.86)
        draw_u(d)
    reg(0x03C8, LW, draw_psi)

    reg(0x03C9, LW * 1.38, draw_w)  # ω matches our squared w!

    return glyphs


# ------------------------------------------------------------------ font compilation

def build_ttf(st: Style, out_path: str) -> None:
    glyph_map = build_glyphs(st)

    glyph_order = [".notdef"]
    cmap: dict[int, str] = {}
    tt_glyphs = {}
    metrics: dict[str, tuple[int, int]] = {}

    # .notdef box
    pen = TTGlyphPen(None)
    cu = Cu2QuPen(pen, max_err=1.0, reverse_direction=False)
    d0 = Draw(AutoWindPen(cu))
    d0.ring_rrect(st.sb, 0, st.width - st.sb, st.cap_h, st.sw * 0.75, st.sh * 0.75, 40.0)
    tt_glyphs[".notdef"] = pen.glyph()
    metrics[".notdef"] = (round(st.width), round(st.sb))

    for cp in sorted(glyph_map.keys()):
        adv, draw_fn = glyph_map[cp]
        gname = f"uni{cp:04X}"
        glyph_order.append(gname)
        cmap[cp] = gname

        gpen = TTGlyphPen(None)
        cpen = Cu2QuPen(gpen, max_err=1.0, reverse_direction=False)
        draw_fn(Draw(AutoWindPen(cpen)))
        g = gpen.glyph()
        if g.numberOfContours > 0:
            g.recalcBounds(None)
            lsb = int(g.xMin)
        else:
            lsb = 0
        tt_glyphs[gname] = g
        metrics[gname] = (int(adv), lsb)

    fb = FontBuilder(1000, isTTF=True)
    fb.setupGlyphOrder(glyph_order)
    fb.setupCharacterMap(cmap)
    fb.setupGlyf(tt_glyphs)
    fb.setupHorizontalMetrics(metrics)
    fb.setupHorizontalHeader(ascent=int(st.asc), descent=int(st.desc))
    fb.setupNameTable({
        "familyName": st.family,
        "styleName": st.subfamily,
        "copyright": "Copyright (c) 2026 Phobos Project (MIT License). Original clean-room typeface.",
        "version": "Version 1.000",
        "licenseDescription": "MIT License",
    })
    fb.setupOS2(
        sTypoAscender=int(st.asc),
        sTypoDescender=int(st.desc),
        sTypoLineGap=60,
        usWinAscent=int(st.asc) + 40,
        usWinDescent=abs(int(st.desc)) + 20,
        usWeightClass=st.weight_class,
        sCapHeight=int(st.cap_h),
        sxHeight=int(st.x_h),
    )
    fb.setupPost()

    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    fb.save(out_path)
    print(f"Wrote {out_path} ({os.path.getsize(out_path):,} bytes, {len(glyph_order)} glyphs)")


def main() -> None:
    repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out_dir = os.path.join(repo, "games", "ac2", "port", "fonts", "phobos")

    styles = [
        Style(
            family="Phobos UI",
            subfamily="Regular",
            filename="phobos-ui.ttf",
            weight_class=500,
            cap_h=720.0,
            x_h=540.0,
            desc=-180.0,
            asc=820.0,
            width=660.0,
            lc_width=600.0,
            sw=88.0,
            sh=80.0,
            ro=138.0,
            ri=52.0,
            sb=48.0,
            overshoot=12.0,
        ),
        Style(
            family="Phobos Display",
            subfamily="Bold",
            filename="phobos-display.ttf",
            weight_class=700,
            cap_h=720.0,
            x_h=540.0,
            desc=-180.0,
            asc=820.0,
            width=820.0,
            lc_width=720.0,
            sw=128.0,
            sh=118.0,
            ro=160.0,
            ri=48.0,
            sb=46.0,
            overshoot=12.0,
        ),
        Style(
            family="Phobos HUD",
            subfamily="Heavy",
            filename="phobos-hud.ttf",
            weight_class=900,
            cap_h=720.0,
            x_h=540.0,
            desc=-180.0,
            asc=820.0,
            width=940.0,
            lc_width=820.0,
            sw=166.0,
            sh=152.0,
            ro=168.0,
            ri=38.0,
            sb=42.0,
            overshoot=12.0,
        ),
    ]

    for st in styles:
        build_ttf(st, os.path.join(out_dir, st.filename))


if __name__ == "__main__":
    main()
