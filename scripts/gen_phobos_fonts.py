#!/usr/bin/env python3
"""Generate the Phobos Type custom clean-room TrueType font package for AC2 (Phobos).

Creates four cohesive squared-geometric mecha-industrial typefaces inspired by
early-2000s console mecha UI typography (Eurostile / Microgramma / tech-sans DNA):
  - games/ac2/port/fonts/phobos/phobos-ui.ttf       (Body / Dialogue UI)
  - games/ac2/port/fonts/phobos/phobos-wide.ttf     (Pilot Name 24x24 full-width grid)
  - games/ac2/port/fonts/phobos/phobos-display.ttf  (6x7 px HUD captions, 8x8 small menu font)
  - games/ac2/port/fonts/phobos/phobos-hud.ttf      (Heavy menu fonts, titles, HUD numerals & labels)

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
    face: str = "ui"           # "ui" | "wide" | "display" | "hud": per-face letterform branch (see build_glyphs)
    kappa: float = 0.62        # corner tension for rrect/ring_rrect and every KAPPA-based curve; 0 = 45-degree chamfer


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
    """Return {unicode_codepoint: (advance_width, draw_fn)} for the given style.

    Style fields (font units, UPM 1000, baseline 0, cap height 720 in every face):
      cap_h / x_h / desc   cap height, lowercase x-height, descender depth (negative).
      width / lc_width     standard uppercase / lowercase advance; ink box is [sb, width - sb].
      sw / sh              vertical / horizontal stroke weight.
      ro / ri              outer / inner (counter) corner size. With kappa > 0 a squircle radius,
                           with kappa == 0 the leg of a straight 45-degree chamfer.
      sb                   sidebearing. Grid placement in hd_fonts.cpp ignores advances, but
                           DrawStringFitted (HUD/menu strings) uses advance = ink + 2*sb as the gap.
      face                 "ui" (body/dialogue font), "wide" (24x24 pilot-name font: ui letterforms
                           unless a glyph branches on WIDE), "display" (7 px HUD captions),
                           "hud" (menu 12x16 / 12x8 / 8x8 fonts, titles, HUD digits & labels).
                           Branch letterforms with `if HUD:` / `if UI:` / `if DISP:` below (`if WIDE:` inside UI).
      kappa                corner tension used by Draw.rrect/ring_rrect and by every hand-built
                           curve that reads KAPPA. 0.62 = squircle (ui), 0 = chamfer (hud, display).
    """
    global KAPPA
    KAPPA = st.kappa
    WIDE = st.face == "wide"
    UI = st.face == "ui" or WIDE
    HUD = st.face == "hud"
    DISP = st.face == "display"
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
    # Space: measured word gaps of the original HUD (~0.36 pitch) and 7 px caption (~0.5 pitch) fonts.
    reg(0x20, W * (0.36 if HUD else (0.39 if DISP else 0.48)), lambda d: None)

    # ============================================================== UPPERCASE A-Z

    # ---- uc_am: shared geometry for A-M. hud/display letterforms sit on the original pixel grid
    # (hud 11 px ink wide, 13 rows in the 12x16 font / 8 rows in the 12x8 font; display 6 x 7 px).
    uc_am_px = (ux1 - ux0) / (11.0 if HUD else 6.0)
    if HUD:
        # 2 px outer chamfers (vertical leg between the 13-row and 8-row fonts), 1 px inner chamfers.
        uc_am_co, uc_am_coy, uc_am_ci = 2.0 * uc_am_px, 135.0, uc_am_px
    else:
        uc_am_co, uc_am_coy, uc_am_ci = uc_am_px, uc_am_px, uc_am_px * 0.7

    def uc_am_rpoly(d: Draw, pts: list[tuple], hole: bool = False) -> None:
        """Closed polygon; a vertex (x, y, r) or (x, y, rx, ry) gets a corner of leg rx along horizontal
        edges and ry along vertical ones: a KAPPA curve, or a straight chamfer when KAPPA == 0."""
        n = len(pts)
        segs = []
        for i, p in enumerate(pts):
            x, y = p[0], p[1]
            rx = p[2] if len(p) > 2 else 0.0
            ry = p[3] if len(p) > 3 else rx
            ends = []
            for q in (pts[i - 1], pts[(i + 1) % n]):
                dx, dy = q[0] - x, q[1] - y
                ln = math.hypot(dx, dy) or 1.0
                r = rx if abs(dy) < 1e-6 else (ry if abs(dx) < 1e-6 else (rx + ry) * 0.5)
                r = min(r, ln * 0.5)
                ends.append((x + dx / ln * r, y + dy / ln * r))
            segs.append((ends[0], (x, y), ends[1], rx > 0 or ry > 0))
        R = lambda q: (round(q[0]), round(q[1]))
        pen = d.pen
        pen.expect_hole = hole
        start = R(segs[0][2] if segs[0][3] else segs[0][1])
        pen.moveTo(start)
        last = start
        for k, (a, v, b, rnd) in enumerate(segs[1:] + segs[:1]):
            final = k == n - 1
            if not rnd:
                if not final and R(v) != last:
                    pen.lineTo(R(v))
                    last = R(v)
                continue
            if R(a) != last:
                pen.lineTo(R(a))
            if KAPPA > 0:
                c1 = (a[0] + (v[0] - a[0]) * KAPPA, a[1] + (v[1] - a[1]) * KAPPA)
                c2 = (b[0] + (v[0] - b[0]) * KAPPA, b[1] + (v[1] - b[1]) * KAPPA)
                pen.curveTo(R(c1), R(c2), R(b))
            elif not final:
                pen.lineTo(R(b))
            last = R(b)
        pen.closePath()
        pen.expect_hole = False

    # A - ui: narrow flat apex, straight legs, bar at 0.25-0.42 cap.
    #     hud/display: 45-degree chamfered roof, vertical legs, counter with a pointed top.
    uc_am_A_iw = 525.0 if UI else ux1 - ux0

    def draw_A(d: Draw) -> None:
        if UI:
            x0, x1 = SB, SB + uc_am_A_iw
            mid = (x0 + x1) * 0.5
            top_hw, leg = 55.0, 90.0
            d.poly([(x0, 0), (mid - top_hw, H), (mid - top_hw + leg, H), (x0 + leg, 0)])
            d.poly([(x1 - leg, 0), (mid + top_hw - leg, H), (mid + top_hw, H), (x1, 0)])
            blo, bhi = 180.0, 180.0 + SH
            t = (blo + bhi) * 0.5 / H
            lx = x0 + (mid - top_hw - x0) * t + leg * 0.5
            rx = x1 - (x1 - mid - top_hw) * t - leg * 0.5
            d.rect(lx, blo, rx, bhi)
            return
        x0, x1, mid = ux0, ux1, W * 0.5
        if HUD:
            cx, cy, apex, blo = 4.0 * uc_am_px, 330.0, 495.0, 150.0
            bhi = blo + SH
        else:
            cx, cy, apex, blo, bhi = 2.0 * uc_am_px, 2.0 * uc_am_px, H - 2.0 * uc_am_px, 2.0 * uc_am_px, 3.0 * uc_am_px
        d.poly([(x0, 0), (x0, H - cy), (x0 + cx, H), (x1 - cx, H), (x1, H - cy), (x1, 0),
                (x1 - SW, 0), (x1 - SW, blo), (x0 + SW, blo), (x0 + SW, 0)])
        yl = apex - (mid - x0 - SW) * cy / cx
        d.poly([(x0 + SW, bhi), (x0 + SW, yl), (mid, apex), (x1 - SW, yl), (x1 - SW, bhi)], hole=True)
    reg(ord("A"), uc_am_A_iw + 2 * SB, draw_A)

    # B - ui: squared double bowl. hud/display: chamfered right corners, V notch at the waist,
    #     1 px chamfers inside the counters, 3-row bars (hud) / 1-row bars (display).
    def draw_B(d: Draw) -> None:
        if not UI:
            x0, x1 = ux0, ux1
            o, i = (uc_am_co, uc_am_coy), (uc_am_ci,)
            mlo, mhi = H * 0.5 - SH * 0.5, H * 0.5 + SH * 0.5
            nd, nh = (70.0, 100.0) if HUD else (72.0, 103.0)
            uc_am_rpoly(d, [(x0, 0), (x0, H), (x1, H, *o), (x1, H * 0.5 + nh), (x1 - nd, H * 0.5),
                            (x1, H * 0.5 - nh), (x1, 0, *o)])
            tl = i if HUD else ()
            uc_am_rpoly(d, [(x0 + SW, mhi), (x0 + SW, H - SH, *tl), (x1 - SW, H - SH, *i), (x1 - SW, mhi, *i)], hole=True)
            uc_am_rpoly(d, [(x0 + SW, SH, *tl), (x0 + SW, mlo), (x1 - SW, mlo, *i), (x1 - SW, SH, *i)], hole=True)
            return
        mid_y = H * 0.52
        top_x1 = ux1 - SW * 0.16
        r_top = min(RO * 0.88, (H - mid_y + SH * 0.5) * 0.48)
        r_bot = min(RO * 0.92, (mid_y + SH * 0.5) * 0.48)
        # Top bowl
        d.ring_rrect(ux0, mid_y - SH * 0.45, top_x1, H, SW, SH, r_top, tl=False, bl=False)
        # Bottom bowl
        d.ring_rrect(ux0, 0, ux1, mid_y + SH * 0.55, SW, SH, r_bot, tl=False, bl=False)
    reg(ord("B"), W, draw_B)

    # C - ui: rounded left corners, square arm ends, no right stubs. hud/display: chamfered left corners.
    uc_am_C_iw = 406.0 if UI else ux1 - ux0
    uc_am_R, uc_am_Ri = 200.0, 95.0   # ui round-left radius (outer / counter)

    def draw_C(d: Draw) -> None:
        x0, x1 = SB, SB + uc_am_C_iw
        if UI:
            o, i = (uc_am_R,), (uc_am_Ri,)
        else:
            o, i = (uc_am_co, uc_am_coy), (uc_am_ci,)
        uc_am_rpoly(d, [(x1, H), (x0, H, *o), (x0, 0, *o), (x1, 0), (x1, SH), (x0 + SW, SH, *i),
                        (x0 + SW, H - SH, *i), (x1, H - SH)])
    reg(ord("C"), uc_am_C_iw + 2 * SB, draw_C)

    # D - flat left stem; ui rounded right corners, hud/display chamfered right corners
    def draw_D(d: Draw) -> None:
        if UI:
            r = min(RO * 1.15, (ux1 - ux0) * 0.45, H * 0.45)
            d.ring_rrect(ux0, 0, ux1, H, SW, SH, r, tl=False, bl=False)
            return
        o, i = (uc_am_co, uc_am_coy), (uc_am_ci,)
        uc_am_rpoly(d, [(ux0, 0), (ux0, H), (ux1, H, *o), (ux1, 0, *o)])
        uc_am_rpoly(d, [(ux0 + SW, SH), (ux0 + SW, H - SH), (ux1 - SW, H - SH, *i), (ux1 - SW, SH, *i)], hole=True)
    reg(ord("D"), W, draw_D)

    # E - ui: rounded-left "C" with a full-width middle bar. hud/display: chamfered left corners, full width.
    uc_am_E_iw = 403.0 if UI else ux1 - ux0

    def draw_E(d: Draw) -> None:
        x0, x1 = SB, SB + uc_am_E_iw
        if UI:
            o, i, mlo, mhi = (uc_am_R,), (uc_am_Ri,), 300.0, 300.0 + SH
        else:
            o, i = (uc_am_co, uc_am_coy), ((uc_am_ci,) if HUD else ())
            mlo, mhi = H * 0.5 - SH * 0.5, H * 0.5 + SH * 0.5
        uc_am_rpoly(d, [(x1, H), (x0, H, *o), (x0, 0, *o), (x1, 0), (x1, SH), (x0 + SW, SH, *i),
                        (x0 + SW, mlo), (x1, mlo), (x1, mhi), (x0 + SW, mhi),
                        (x0 + SW, H - SH, *i), (x1, H - SH)])
    reg(ord("E"), uc_am_E_iw + 2 * SB, draw_E)

    # F - E without the bottom arm; square foot.
    uc_am_F_iw = 403.0 if UI else ux1 - ux0

    def draw_F(d: Draw) -> None:
        x0 = SB + (20.0 if UI else 0.0)   # ui ink sits right of centre like the original
        x1 = x0 + uc_am_F_iw
        if UI:
            o, i, mlo, mhi = (uc_am_R * 0.85,), (uc_am_Ri * 0.8,), 295.0, 295.0 + SH
        else:
            o, i = (uc_am_co, uc_am_coy), ((uc_am_ci,) if HUD else ())
            mlo, mhi = H * 0.5 - SH * 0.5, H * 0.5 + SH * 0.5
        uc_am_rpoly(d, [(x1, H), (x0, H, *o), (x0, 0), (x0 + SW, 0),
                        (x0 + SW, mlo), (x1, mlo), (x1, mhi), (x0 + SW, mhi),
                        (x0 + SW, H - SH, *i), (x1, H - SH)])
    reg(ord("F"), uc_am_F_iw + 2 * SB, draw_F)

    # G - flat top, spur from the centre to the right at mid height, right side on the lower half only.
    uc_am_G_iw = 452.0 if UI else ux1 - ux0

    def draw_G(d: Draw) -> None:
        x0, x1 = SB, SB + uc_am_G_iw
        if UI:
            o, i, br, slo, shi, xs, tx1 = (uc_am_R,), (uc_am_Ri,), (), 300.0, 300.0 + SH, x0 + uc_am_G_iw * 0.44, x1
        else:
            o, i, br = (uc_am_co, uc_am_coy), (uc_am_ci,), (uc_am_co, uc_am_coy)
            slo, shi, xs = H * 0.5 - SH * 0.5, H * 0.5 + SH * 0.5, W * 0.5
            tx1 = x1 - (1.2 if HUD else 1.0) * uc_am_px
        uc_am_rpoly(d, [(tx1, H), (x0, H, *o), (x0, 0, *o), (x1, 0, *br), (x1, shi), (xs, shi), (xs, slo),
                        (x1 - SW, slo), (x1 - SW, SH, *i), (x0 + SW, SH, *i), (x0 + SW, H - SH, *i), (tx1, H - SH)])
    reg(ord("G"), uc_am_G_iw + 2 * SB, draw_G)

    # H - hud/display H is the grid reference glyph: keep it full width and centred.
    #     ui H is narrower and sits a little left, like the original body/dialogue H.
    uc_am_H_iw = 415.0 if UI else ux1 - ux0

    def draw_H(d: Draw) -> None:
        x0 = SB + (-12.0 if UI else 0.0)
        x1 = x0 + uc_am_H_iw
        d.rect(x0, 0, x0 + SW, H)
        d.rect(x1 - SW, 0, x1, H)
        d.rect(x0, H * 0.5 - SH * 0.48, x1, H * 0.5 + SH * 0.52)
    reg(ord("H"), uc_am_H_iw + 2 * SB, draw_H)

    # I - ui ink sits 10 units left of centre like the original; hud/display centred stem
    iw = SW + SB * 2.0
    uc_am_I_dx = -10.0 if UI else 0.0
    reg(ord("I"), iw, lambda d: d.rect(SB + uc_am_I_dx, 0, SB + SW + uc_am_I_dx, H))

    # J - right stem and a full bottom arm with a square left end (no hook), rounded/chamfered bottom right.
    uc_am_J_iw = 344.0 if UI else ux1 - ux0

    def draw_J(d: Draw) -> None:
        x0 = SB - (20.0 if UI else 0.0)
        x1 = x0 + uc_am_J_iw
        if UI:
            o, i = (150.0,), (50.0,)
        else:
            o, i = (uc_am_co, uc_am_coy), ((1.5 * uc_am_px, 100.0) if HUD else (uc_am_ci,))
        uc_am_rpoly(d, [(x1, H), (x1, 0, *o), (x0, 0), (x0, SH), (x1 - SW, SH, *i), (x1 - SW, H)])
    reg(ord("J"), uc_am_J_iw + 2 * SB, draw_J)

    # K - ui: upper arm into the stem, lower leg branching off it. hud/display: chevron meeting at mid height.
    uc_am_K_iw = 406.0 if UI else ux1 - ux0

    def draw_K(d: Draw) -> None:
        x0 = SB - (20.0 if UI else 0.0)
        x1 = x0 + uc_am_K_iw
        d.rect(x0, 0, x0 + SW, H)
        if UI:
            aw = 118.0
            ja, jb = H * 0.38, H * 0.52
            d.diag_bar(x0 + SW + aw * 0.5 - 20.0, ja, x1 - aw * 0.5, H, aw)
            d.diag_bar(x0 + SW + aw * 0.5 - 10.0, jb, x1 - aw * 0.5, 0, aw)
            return
        tx, my, ry, vx = (445.0, 255.0, 100.0, 320.0) if HUD else (412.0, 206.0, 103.0, 360.0)
        xs = x0 + SW * 0.5
        ys = my + (SW * 0.5) * my / (tx - SW)   # arm edge extended half a stem into the stem
        d.poly([(xs, H - ys), (x0 + tx, H), (x1, H), (x1, H - ry), (x0 + vx, H * 0.5),
                (x1, ry), (x1, 0), (x0 + tx, 0), (xs, ys)])
    reg(ord("K"), uc_am_K_iw + 2 * SB, draw_K)

    # L - ui: rounded bottom-left. hud/display: chamfered bottom-left, full width.
    uc_am_L_iw = 337.0 if UI else ux1 - ux0

    def draw_L(d: Draw) -> None:
        x0, x1 = SB, SB + uc_am_L_iw
        o, i = ((150.0,), (50.0,)) if UI else ((uc_am_co, uc_am_coy), (uc_am_ci,))
        uc_am_rpoly(d, [(x0, H), (x0, 0, *o), (x1, 0), (x1, SH), (x0 + SW, SH, *i), (x0 + SW, H)])
    reg(ord("L"), uc_am_L_iw + 2 * SB, draw_L)

    # M - ui: vertical stems, V reaching nearly to the baseline.
    #     hud/display: vertical stems, thick V band meeting low in the middle (display notches the stem tops).
    uc_am_M_iw = 505.0 if UI else ux1 - ux0

    def draw_M(d: Draw) -> None:
        x0, x1 = SB, SB + uc_am_M_iw
        mid = (x0 + x1) * 0.5
        if UI:
            d.rect(x0, 0, x0 + SW, H)
            d.rect(x1 - SW, 0, x1, H)
            vy, dw = 0.03 * H, 1.1 * SW
            d.poly([(x0 + SW * 0.1, H), (x0 + SW * 0.1 + dw, H), (mid + dw * 0.43, vy), (mid - dw * 0.43, vy)])
            d.poly([(x1 - SW * 0.1 - dw, H), (x1 - SW * 0.1, H), (mid + dw * 0.43, vy), (mid - dw * 0.43, vy)])
            return
        if HUD:
            tcut, uv, ls, lv = SW, 510.0, 360.0, 150.0
        else:
            p = uc_am_px
            tcut, uv, ls, lv = p, H - 2 * p, H - 4 * p, H - 5 * p
        d.poly([(x0, 0), (x0, H), (x0 + tcut, H), (mid, uv), (x1 - tcut, H), (x1, H), (x1, 0),
                (x1 - SW, 0), (x1 - SW, ls), (mid, lv), (x0 + SW, ls), (x0 + SW, 0)])
    reg(ord("M"), uc_am_M_iw + 2 * SB, draw_M)

    # N..Z: ui widths are the measured ink widths of the original body font (+ 2*SB);
    # hud/display letters all share the H ink box, like the original grid fonts.
    # Functions reused by other glyphs (Greek capitals, $, Theta) default to the old 420/400 ink so
    # those advances still fit; the Latin letters pass their own measured width.
    def uc_nz_adv(ink: float) -> float:
        return ink + 2 * SB if UI else W

    # N - hud/display: wide 45-degree diagonal (about half the ink width) as in the 12x16 / 6x7 fonts
    def draw_N(d: Draw, ink: float = 420) -> None:
        x0, x1 = SB, uc_nz_adv(ink) - SB
        w = x1 - x0
        d.rect(x0, 0, x0 + SW, H)
        d.rect(x1 - SW, 0, x1, H)
        if UI:
            d.poly([(x0, H), (x0 + SW * 1.0, H), (x1, 0), (x1 - SW * 1.0, 0)])
        else:
            d.poly([(x0, H * 0.69), (x0, H), (x0 + w * 0.2, H), (x1, H * 0.31), (x1, 0), (x1 - w * 0.2, 0)])
    reg(ord("N"), uc_nz_adv(408) + (40 if UI else 0), lambda d: draw_N(d, 408))   # ui: extra rsb nudges the ink 20 units left, as in the original

    # O - squared oval (squircle in ui, chamfered in hud/display)
    def draw_O(d: Draw, ink: float = 420) -> None:
        x0, x1 = SB, uc_nz_adv(ink) - SB
        r = min(RO, (x1 - x0) * 0.45, (H + 2 * OV) * 0.45)
        d.ring_rrect(x0, -OV, x1, H + OV, SW, SH, r)
    reg(ord("O"), uc_nz_adv(427), lambda d: draw_O(d, 427))

    # P
    def draw_P(d: Draw, ink: float = 400) -> None:
        x0, x1 = SB, uc_nz_adv(ink) - SB
        mid_y = H * 0.42
        r = min(RO * 0.92, (H - mid_y) * 0.48)
        d.rect(x0, 0, x0 + SW, H)
        d.ring_rrect(x0, mid_y, x1, H, SW, SH, r, tl=False, bl=False)
    reg(ord("P"), uc_nz_adv(420), lambda d: draw_P(d, 420))

    # Q - ui: O + diagonal tail breaking out below the baseline.
    # hud/display: tail stays inside the box: counter's lower-right corner filled at 45 degrees
    # and a small notch cut into the bottom bar left of the corner.
    def draw_Q(d: Draw) -> None:
        x0, x1 = SB, uc_nz_adv(430) - SB
        w = x1 - x0
        r = min(RO, w * 0.45, H * 0.45)
        d.ring_rrect(x0, 0, x1, H, SW, SH, r)
        if UI:
            d.poly([
                (x1 - SW * 2.0, H * 0.24),
                (x1 - SW * 0.95, H * 0.24),
                (x1 + 12, -SH * 0.45),
                (x1 - SW * 1.05, -SH * 0.45),
            ])
        else:
            k = w * 0.36
            d.poly([(x1 - SW + 1, SH + k), (x1 - SW + 1, SH - 1), (x1 - SW - k, SH - 1)])
            d.poly([(x0 + w * 0.56, -1), (x0 + w * 0.74, -1), (x0 + w * 0.68, SH * 0.62)], hole=True)
    reg(ord("Q"), uc_nz_adv(430), draw_Q)

    # R - ui: bowl + straight diagonal leg. hud/display: bowl + vertical right leg with a
    # chamfered notch where the bowl meets the leg (12x16, 12x8 and 6x7 originals).
    def draw_R(d: Draw) -> None:
        x0, x1 = SB, uc_nz_adv(423) - SB
        if UI:
            mid_y = H * 0.43
            r = min(RO * 0.90, (H - mid_y) * 0.48)
            d.rect(x0, 0, x0 + SW, H)
            d.ring_rrect(x0, mid_y, x1, H, SW, SH, r, tl=False, bl=False)
            leg_x0 = x1 - SW * 1.65
            d.poly([(leg_x0, mid_y + SH * 0.6), (leg_x0 + SW * 1.05, mid_y + SH * 0.6), (x1, 0), (x1 - SW * 1.1, 0)])
            return
        mid_y = H * 0.40
        d.rect(x0, 0, x0 + SW, H)
        d.ring_rrect(x0, mid_y, x1, H, SW, SH, RO, tl=False, bl=False)
        c = SH * 0.4
        d.rrect(x1 - SW, 0, x1, mid_y + c, c, tl=False, br=False, bl=False)
        if RI > 0:
            d.poly([(x1 - SW + 1, mid_y + 1), (x1 - SW - RI, mid_y + 1), (x1 - SW + 1, mid_y - RI)])
    reg(ord("R"), uc_nz_adv(423), draw_R)

    # S - squared S with square terminals (top bar ends flat at the right, bottom bar flat at the
    # left, no hooks), rounded/chamfered top-left, bottom-right and the two mid-bar joins.
    def draw_S(d: Draw, ink: float = 420) -> None:
        x0, x1 = SB, uc_nz_adv(ink) - SB
        y0, y1 = -OV, H + OV
        mid_y = H * 0.51
        r = min(RO * 0.9, (x1 - x0) * 0.42, (y1 - mid_y + SH * 0.5) * 0.48)
        ir = max(10.0, r - max(SW, SH) * 0.72) if UI else RI
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1 = x0 + SW, x1 - SW
        iy0, iy1 = y0 + SH, y1 - SH
        my_hi = mid_y + SH * 0.5
        my_lo = mid_y - SH * 0.5
        p = d.pen
        p.moveTo((round(x1), round(iy1)))
        p.lineTo((round(x1), round(y1)))
        p.lineTo((round(x0 + r), round(y1)))
        p.curveTo((round(x0 + r - kx), round(y1)), (round(x0), round(y1 - r + ky)), (round(x0), round(y1 - r)))
        p.lineTo((round(x0), round(my_lo + r)))
        p.curveTo((round(x0), round(my_lo + r - ky)), (round(x0 + r - kx), round(my_lo)), (round(x0 + r), round(my_lo)))
        p.lineTo((round(ix1 - ir), round(my_lo)))
        if ir > 0.5:
            p.curveTo((round(ix1 - ir + ikx), round(my_lo)), (round(ix1), round(my_lo - ir + iky)), (round(ix1), round(my_lo - ir)))
        p.lineTo((round(ix1), round(iy0 + ir)))
        if ir > 0.5:
            p.curveTo((round(ix1), round(iy0 + ir - iky)), (round(ix1 - ir + ikx), round(iy0)), (round(ix1 - ir), round(iy0)))
        p.lineTo((round(x0), round(iy0)))
        p.lineTo((round(x0), round(y0)))
        p.lineTo((round(x1 - r), round(y0)))
        p.curveTo((round(x1 - r + kx), round(y0)), (round(x1), round(y0 + r - ky)), (round(x1), round(y0 + r)))
        p.lineTo((round(x1), round(my_hi - r)))
        p.curveTo((round(x1), round(my_hi - r + ky)), (round(x1 - r + kx), round(my_hi)), (round(x1 - r), round(my_hi)))
        p.lineTo((round(ix0 + ir), round(my_hi)))
        if ir > 0.5:
            p.curveTo((round(ix0 + ir - ikx), round(my_hi)), (round(ix0), round(my_hi + ir - iky)), (round(ix0), round(my_hi + ir)))
        p.lineTo((round(ix0), round(iy1 - ir)))
        if ir > 0.5:
            p.curveTo((round(ix0), round(iy1 - ir + iky)), (round(ix0 + ir - ikx), round(iy1)), (round(ix0 + ir), round(iy1)))
        p.closePath()
    reg(ord("S"), uc_nz_adv(445), lambda d: draw_S(d, 445))

    # T
    def draw_T(d: Draw, ink: float = 400) -> None:
        x0, x1 = SB, uc_nz_adv(ink) - SB
        mid_x = (x0 + x1) * 0.5
        d.rect(x0, H - SH, x1, H)
        d.rect(mid_x - SW * 0.5, 0, mid_x + SW * 0.5, H)
    reg(ord("T"), uc_nz_adv(426), lambda d: draw_T(d, 426))

    # U - vertical stems, squircle (ui) / chamfered (hud, display) bottom
    def draw_U(d: Draw) -> None:
        x0, x1 = SB, uc_nz_adv(429) - SB
        y0 = -OV
        r = min(RO, (x1 - x0) * 0.45, H * 0.45)
        ir = max(12.0, r - max(SW, SH) * 0.72) if UI else RI
        kx, ky = r * KAPPA, r * KAPPA
        ikx, iky = ir * KAPPA, ir * KAPPA
        ix0, ix1, iy0 = x0 + SW, x1 - SW, y0 + SH
        p = d.pen
        p.moveTo((round(x0), round(H)))
        p.lineTo((round(x0), round(y0 + r)))
        p.curveTo((round(x0), round(y0 + r - ky)), (round(x0 + r - kx), round(y0)), (round(x0 + r), round(y0)))
        p.lineTo((round(x1 - r), round(y0)))
        p.curveTo((round(x1 - r + kx), round(y0)), (round(x1), round(y0 + r - ky)), (round(x1), round(y0 + r)))
        p.lineTo((round(x1), round(H)))
        p.lineTo((round(ix1), round(H)))
        p.lineTo((round(ix1), round(iy0 + ir)))
        if ir > 0.5:
            p.curveTo((round(ix1), round(iy0 + ir - iky)), (round(ix1 - ir + ikx), round(iy0)), (round(ix1 - ir), round(iy0)))
        p.lineTo((round(ix0 + ir), round(iy0)))
        if ir > 0.5:
            p.curveTo((round(ix0 + ir - ikx), round(iy0)), (round(ix0), round(iy0 + ir - iky)), (round(ix0), round(iy0 + ir)))
        p.lineTo((round(ix0), round(H)))
        p.closePath()
    reg(ord("U"), uc_nz_adv(429), draw_U)

    # V - ui: straight diagonal V. hud/display: vertical stems that close into a flat-bottomed
    # point with deep 45-degree chamfers (the 12x16 and 6x7 originals).
    def draw_V(d: Draw) -> None:
        x0, x1 = SB, uc_nz_adv(520) - SB
        mid_x = (x0 + x1) * 0.5
        if UI:
            bot_hw = SW * 0.62
            d.poly([(x0, H), (x0 + SW * 1.02, H), (mid_x + bot_hw, 0), (mid_x - bot_hw, 0)])
            d.poly([(x1 - SW * 1.02, H), (x1, H), (mid_x + bot_hw, 0), (mid_x - bot_hw, 0)])
            return
        w = x1 - x0
        fb = w * 0.30                       # flat bottom
        yo = mid_x - fb * 0.5 - x0         # outer chamfer start (45 degrees)
        yv = H * 0.45                      # inner vertex
        yi = yv + (mid_x - x0 - SW)        # inner edges start converging (45 degrees)
        d.poly([
            (x0, H), (x0 + SW, H), (x0 + SW, yi), (mid_x, yv), (x1 - SW, yi), (x1 - SW, H), (x1, H),
            (x1, yo), (mid_x + fb * 0.5, 0), (mid_x - fb * 0.5, 0), (x0, yo),
        ])
    reg(ord("V"), uc_nz_adv(520), draw_V)

    # W - inverted M in every face: vertical outer stems and a centre peak rising from the
    # bottom of the stems (about 0.8 cap in ui, 0.65 cap in the heavy grid fonts).
    def draw_W(d: Draw) -> None:
        x0, x1 = SB, uc_nz_adv(470) - SB
        mid_x = (x0 + x1) * 0.5
        if UI:
            sw_w = SW * 0.82
            d.rect(x0, 0, x0 + sw_w, H)
            d.rect(x1 - sw_w, 0, x1, H)
            ia, ib = x0 + sw_w, x1 - sw_w
            ah = SW * 0.42                 # half-width of the flat peak
            d.poly([(ia - 1, H * 0.50), (mid_x - ah, H * 0.80), (mid_x + ah, H * 0.80), (ib + 1, H * 0.50), (ib + 1, 0),
                    (ib - SW * 0.3, 0), (mid_x, H * 0.42), (ia + SW * 0.3, 0), (ia - 1, 0)])
            return
        d.rect(x0, 0, x0 + SW, H)
        d.rect(x1 - SW, 0, x1, H)
        dd = mid_x - x0 - SW
        ya = H * 0.66
        d.poly([(x0 + SW - 1, ya - dd), (mid_x, ya), (x1 - SW + 1, ya - dd), (x1 - SW + 1, 0), (mid_x, dd), (x0 + SW - 1, 0)])
    reg(ord("W"), uc_nz_adv(470), draw_W)

    # X - ui: plain crossed diagonals. hud/display: double chevron with short vertical feet
    # (the 12x16 / 6x7 originals).
    def draw_X(d: Draw, ink: float = 420) -> None:
        x0, x1 = SB, uc_nz_adv(ink) - SB
        if UI:
            d.poly([(x0, H), (x0 + SW * 1.2, H), (x1, 0), (x1 - SW * 1.2, 0)])
            d.poly([(x1 - SW * 1.2, H), (x1, H), (x0 + SW * 1.2, 0), (x0, 0)])
            return
        w = x1 - x0
        mid_x = (x0 + x1) * 0.5
        f = SW
        n = w * 0.23
        ys = H * 0.55
        d.poly([
            (x0, H), (x0 + f, H), (mid_x, H * 0.75), (x1 - f, H), (x1, H),
            (x1, ys + n), (x1 - n, ys), (x1, ys - n),
            (x1, 0), (x1 - f, 0), (mid_x, H * 0.33), (x0 + f, 0), (x0, 0),
            (x0, ys - n), (x0 + n, ys), (x0, ys + n),
        ])
    reg(ord("X"), uc_nz_adv(450), lambda d: draw_X(d, 450))

    # Y - ui: straight arms into a stem. hud/display: vertical arms that close at 45 degrees into
    # the centre stem (between the 12x16 font's X-like top and the 12x8 / 6x7 fonts' U-like top).
    def draw_Y(d: Draw, ink: float = 420) -> None:
        x0, x1 = SB, uc_nz_adv(ink) - SB
        mid_x = (x0 + x1) * 0.5
        if UI:
            fork_y = H * 0.44
            d.rect(mid_x - SW * 0.5, 0, mid_x + SW * 0.5, fork_y + SH * 0.4)
            d.poly([(x0, H), (x0 + SW * 1.0, H), (mid_x + SW * 0.48, fork_y), (mid_x - SW * 0.55, fork_y)])
            d.poly([(x1 - SW * 1.0, H), (x1, H), (mid_x + SW * 0.55, fork_y), (mid_x - SW * 0.48, fork_y)])
            return
        hs = SW * 0.5
        yo = H * 0.60                       # outer edges leave the vertical
        yj = yo - (mid_x - hs - x0)         # ... and reach the stem at 45 degrees
        yv = H * 0.60                       # inner notch vertex
        yi = min(H, yv + (mid_x - x0 - SW))
        d.poly([
            (x0, H), (x0 + SW, H), (x0 + SW, yi), (mid_x, yv), (x1 - SW, yi), (x1 - SW, H), (x1, H),
            (x1, yo), (mid_x + hs, yj), (mid_x + hs, 0), (mid_x - hs, 0), (mid_x - hs, yj), (x0, yo),
        ])
    reg(ord("Y"), uc_nz_adv(505), lambda d: draw_Y(d, 505))

    # Z - hud/display: heavier diagonal (about half the ink width), as in the originals
    def draw_Z(d: Draw, ink: float = 420) -> None:
        x0, x1 = SB, uc_nz_adv(ink) - SB
        dw = SW * 1.22 if UI else (x1 - x0) * 0.48
        d.rect(x0, H - SH, x1, H)
        d.rect(x0, 0, x1, SH)
        d.poly([(x1 - dw, H - SH * 0.6), (x1, H - SH * 0.6), (x0 + dw, SH * 0.6), (x0, SH * 0.6)])
    reg(ord("Z"), uc_nz_adv(419), lambda d: draw_Z(d, 419))

    # ---- w_upper: Phobos Wide (pilot-name 24x24 grid) capitals. Drawn in 24x24 cell pixels
    # (x right, y down; cap top 3.0, baseline 19.4) and mapped to font units for the 1.58x stretch,
    # so stems (~2.7 px) and bars (~1.8 px) land monoline on screen. Letterforms follow the original
    # full-width font: pointed M/W, elliptical O/Q, rounded-left C/E/G, branching K.
    if WIDE:
        w_upper_pv = H / 16.4                  # font units per screen px, vertical
        w_upper_ph = w_upper_pv / 1.58         # ... horizontal (before the 1.58x draw stretch)
        w_upper_k = 0.5523                     # true circular/elliptical quarter arcs

        class w_upper_G:
            """Cell-pixel drawing context; the ink sits exactly where drawn (advance centred on x=12)."""

            def __init__(self, d: Draw, ox: float):
                self.d, self.ox = d, ox

            def X(self, x: float) -> float:
                return SB + (x - self.ox) * w_upper_ph

            def Y(self, y: float) -> float:
                return (19.4 - y) * w_upper_pv

            def poly(self, pts, hole: bool = False) -> None:
                self.d.poly([(self.X(x), self.Y(y)) for x, y in pts], hole=hole)

            def rpoly(self, pts, hole: bool = False) -> None:
                """Vertex (x, y, r) gets a round corner of r screen px (circular on screen), (x, y, rx, ry) an elliptical one."""
                out = []
                for p in pts:
                    q = (self.X(p[0]), self.Y(p[1]))
                    if len(p) > 2:
                        q += (p[2] * w_upper_ph, p[-1] * w_upper_pv)
                    out.append(q)
                self.round(uc_am_rpoly, self.d, out, hole=hole)

            @staticmethod
            def round(fn, *a, **kw) -> None:
                """Run a shared corner helper with circular (not squircle) corner tension."""
                global KAPPA
                old, KAPPA = KAPPA, w_upper_k
                try:
                    fn(*a, **kw)
                finally:
                    KAPPA = old

            def rect(self, x0: float, y0: float, x1: float, y1: float) -> None:
                self.d.rect(self.X(x0), self.Y(y1), self.X(x1), self.Y(y0))

            def ring(self, o, i, ro: float, ri: float, **corners) -> None:
                """Outer box o and counter i as (x0, y0, x1, y1); radii in screen px."""
                self.round(self.d.rrect, self.X(o[0]), self.Y(o[3]), self.X(o[2]), self.Y(o[1]),
                           ro * w_upper_ph, ro * w_upper_pv, **corners)
                self.round(self.d.rrect, self.X(i[0]), self.Y(i[3]), self.X(i[2]), self.Y(i[1]),
                           ri * w_upper_ph, ri * w_upper_pv, hole=True, **corners)

            def ell(self, x0: float, y0: float, x1: float, y1: float, hole: bool = False) -> None:
                cx, cy = (self.X(x0) + self.X(x1)) * 0.5, (self.Y(y0) + self.Y(y1)) * 0.5
                rx, ry = (self.X(x1) - self.X(x0)) * 0.5, (self.Y(y0) - self.Y(y1)) * 0.5
                kx, ky = rx * w_upper_k, ry * w_upper_k
                R = lambda a, b: (round(a), round(b))
                p = self.d.pen
                p.expect_hole = hole
                p.moveTo(R(cx - rx, cy))
                p.curveTo(R(cx - rx, cy + ky), R(cx - kx, cy + ry), R(cx, cy + ry))
                p.curveTo(R(cx + kx, cy + ry), R(cx + rx, cy + ky), R(cx + rx, cy))
                p.curveTo(R(cx + rx, cy - ky), R(cx + kx, cy - ry), R(cx, cy - ry))
                p.curveTo(R(cx - kx, cy - ry), R(cx - rx, cy - ky), R(cx - rx, cy))
                p.closePath()
                p.expect_hole = False

            def bar(self, xt: float, xb: float, w: float, yt: float = 3.0, yb: float = 19.4) -> None:
                """Slanted stroke of horizontal width w, centre xt at row yt to xb at row yb."""
                h = w * 0.5
                self.poly([(xt - h, yt), (xt + h, yt), (xb + h, yb), (xb - h, yb)])

        def w_upper_reg(ch: str, xl: float, xr: float, fn: Callable[["w_upper_G"], None]) -> None:
            hw = max(xr - 12.0, 12.0 - xl)
            reg(ord(ch), 2.0 * hw * w_upper_ph + 2 * SB, lambda d: fn(w_upper_G(d, 12.0 - hw)))

        w_upper_sv = 2.7                       # stem width, px
        w_upper_tb, w_upper_mb, w_upper_bb = (3.05, 4.85), (10.15, 11.95), (17.6, 19.4)   # top / middle / bottom bar rows

        def w_upper_A(g: "w_upper_G") -> None:
            # Narrow flat apex, straight legs; the counter peaks well below the apex like the original.
            lw, cx, sl = 2.8, 12.2, 7.2 / 16.4
            xi = lambda y: 3.0 + lw + (19.4 - y) * sl          # inner edge of the left leg
            g.poly([(3.0, 19.4), (3.0 + 16.4 * sl, 3.0), (2 * cx - 3.0 - 16.4 * sl, 3.0), (2 * cx - 3.0, 19.4),
                    (2 * cx - xi(19.4), 19.4), (2 * cx - xi(15.1), 15.1), (xi(15.1), 15.1), (xi(19.4), 19.4)])
            g.poly([(cx, 5.6), (2 * cx - xi(13.25), 13.25), (xi(13.25), 13.25)], hole=True)
        w_upper_reg("A", 3.0, 21.4, w_upper_A)

        def w_upper_B(g: "w_upper_G") -> None:
            # Square left, two right bowls (upper one a little narrower) sharing the middle bar.
            g.ring((4.45, 3.05, 19.3, 12.1), (4.45 + w_upper_sv, w_upper_tb[1], 19.3 - 3.0, 10.2), 4.2, 2.6, tl=False, bl=False)
            g.ring((4.45, 10.2, 19.9, 19.4), (4.45 + w_upper_sv, 12.1, 19.9 - 3.1, w_upper_bb[0]), 4.4, 2.8, tl=False, bl=False)
        w_upper_reg("B", 4.45, 19.9, w_upper_B)

        def w_upper_crescent(g: "w_upper_G", x0: float, xt: float, xb: float, sv: float, ro, ri,
                             mid: tuple | None = None) -> None:
            """C / E body: round left corners (r or (rx, ry) px), flat arm ends at xt (top) and xb (bottom)."""
            ro, ri = (ro if isinstance(ro, tuple) else (ro,)), (ri if isinstance(ri, tuple) else (ri,))
            pts = [(xt, w_upper_tb[0]), (x0, w_upper_tb[0], *ro), (x0, w_upper_bb[1], *ro), (xb, w_upper_bb[1]), (xb, w_upper_bb[0]), (x0 + sv, w_upper_bb[0], *ri)]
            if mid:
                pts += [(x0 + sv, w_upper_mb[1]), (mid[0], w_upper_mb[1]), (mid[0], w_upper_mb[0]), (x0 + sv, w_upper_mb[0])]
            pts += [(x0 + sv, w_upper_tb[1], *ri), (xt, w_upper_tb[1])]
            g.rpoly(pts)

        w_upper_reg("C", 5.0, 19.6, lambda g: w_upper_crescent(g, 5.0, 19.3, 19.6, 3.0, 7.5, 5.2))

        def w_upper_D(g: "w_upper_G") -> None:
            g.ring((4.05, 3.05, 20.5, 19.4), (4.05 + w_upper_sv, w_upper_tb[1], 20.5 - 3.0, w_upper_bb[0]), 8.5, 6.0, tl=False, bl=False)
        w_upper_reg("D", 4.05, 20.5, w_upper_D)

        w_upper_reg("E", 4.1, 18.1, lambda g: w_upper_crescent(g, 4.1, 18.1, 18.1, 2.9, (8.0, 7.0), (6.0, 4.2), mid=(18.0,)))

        def w_upper_F(g: "w_upper_G") -> None:
            x0, sv = 6.05, w_upper_sv
            g.rpoly([(19.4, w_upper_tb[0]), (x0, w_upper_tb[0], 5.5), (x0, 19.4), (x0 + sv, 19.4), (x0 + sv, w_upper_mb[1]), (19.4, w_upper_mb[1]),
                     (19.4, w_upper_mb[0]), (x0 + sv, w_upper_mb[0]), (x0 + sv, w_upper_tb[1], 4.0, 2.6), (19.4, w_upper_tb[1])])
        w_upper_reg("F", 6.05, 19.4, w_upper_F)

        def w_upper_G_(g: "w_upper_G") -> None:
            # C with a long top arm, a spur from the centre and a right stem on the lower half.
            x0, x1, sv = 4.4, 20.15, 2.6
            g.rpoly([(20.1, w_upper_tb[0]), (x0, w_upper_tb[0], 7.2), (x0, w_upper_bb[1], 7.5), (x1, w_upper_bb[1], 1.2), (x1, w_upper_mb[0]), (12.0, w_upper_mb[0]),
                     (12.0, w_upper_mb[1]), (x1 - w_upper_sv, w_upper_mb[1]), (x1 - w_upper_sv, w_upper_bb[0], 0.6), (x0 + sv, w_upper_bb[0], 5.8),
                     (x0 + sv, w_upper_tb[1], 5.8), (20.1, w_upper_tb[1])])
        w_upper_reg("G", 4.4, 20.15, w_upper_G_)

        def w_upper_H(g: "w_upper_G") -> None:
            g.rect(4.05, 3.0, 6.95, 19.4)
            g.rect(17.05, 3.0, 19.9, 19.4)
            g.rect(6.0, w_upper_mb[0], 18.0, w_upper_mb[1])
        w_upper_reg("H", 4.05, 19.9, w_upper_H)

        w_upper_reg("I", 10.47, 13.2, lambda g: g.rect(10.47, 3.0, 13.2, 19.4))

        def w_upper_J(g: "w_upper_G") -> None:
            x1 = 17.15
            g.rpoly([(x1, 3.0), (x1, 19.45, 4.5), (6.1, 19.45), (6.1, 17.65), (x1 - w_upper_sv, 17.65, 2.5),
                     (x1 - w_upper_sv, 3.0)])
        w_upper_reg("J", 6.1, 17.15, w_upper_J)

        def w_upper_K(g: "w_upper_G") -> None:
            # Upper arm runs into the stem; the lower leg branches off the arm.
            x0 = 5.05
            g.rect(x0, 3.0, x0 + w_upper_sv, 19.4)
            s_arm, s_leg = 1.18, 1.117
            ca = lambda y: 11.8 + (8.5 - y) * s_arm     # arm centre at row y
            cl = lambda y: 11.2 + (y - 12.5) * s_leg    # leg centre at row y
            g.bar(ca(3.0), ca(11.6), 3.4, 3.0, 11.6)
            g.bar(cl(9.8), cl(19.4), 3.7, 9.8, 19.4)
        w_upper_reg("K", 5.05, 11.2 + (19.4 - 12.5) * 1.117 + 1.85, w_upper_K)

        def w_upper_L(g: "w_upper_G") -> None:
            x0 = 6.05
            g.rpoly([(x0, 3.0), (x0, 19.4, 5.5), (17.9, 19.4), (17.9, w_upper_bb[0]), (x0 + 2.5, w_upper_bb[0], 3.5), (x0 + 2.5, 3.0)])
        w_upper_reg("L", 6.05, 17.9, w_upper_L)

        def w_upper_M(g: "w_upper_G") -> None:
            # Pointed M: outer stems, diagonals from the stem tops meeting on the baseline.
            g.rect(2.0, 3.0, 4.75, 19.4)
            g.rect(19.45, 3.0, 22.2, 19.4)
            g.bar(5.3, 12.1, 2.9)
            g.bar(18.9, 12.1, 2.9)
        w_upper_reg("M", 2.0, 22.2, w_upper_M)

        def w_upper_N(g: "w_upper_G") -> None:
            g.rect(4.05, 3.0, 6.75, 19.4)
            g.rect(17.05, 3.0, 19.75, 19.4)
            g.bar(5.9, 18.3, 3.0)
        w_upper_reg("N", 4.05, 19.75, w_upper_N)

        def w_upper_O(g: "w_upper_G") -> None:
            g.ell(3.05, 2.85, 20.75, 19.55)
            g.ell(3.05 + 2.7, 2.85 + 1.85, 20.75 - 2.7, 19.55 - 1.85, hole=True)
        w_upper_reg("O", 3.05, 20.75, w_upper_O)

        def w_upper_P(g: "w_upper_G") -> None:
            x0 = 5.05
            g.rect(x0, 3.0, x0 + w_upper_sv, 19.4)
            g.ring((x0, 3.05, 19.95, 13.6), (x0 + w_upper_sv, 4.8, 19.95 - 3.0, 11.5), 5.0, 3.0, tl=False, bl=False)
        w_upper_reg("P", 5.05, 19.95, w_upper_P)

        def w_upper_Q(g: "w_upper_G") -> None:
            # Elliptical O with a flat tail along the baseline to the right.
            g.ell(3.5, 2.9, 21.0, 19.45)
            g.ell(6.5, 2.9 + 1.85, 18.3, 19.45 - 1.85, hole=True)
            g.rpoly([(13.0, 17.3), (21.5, 17.3), (21.5, 19.3, 0.8), (13.0, 19.3)])
        w_upper_reg("Q", 3.5, 21.5, w_upper_Q)

        def w_upper_R(g: "w_upper_G") -> None:
            x0, x1 = 4.45, 19.95
            g.rect(x0, 3.0, x0 + 2.9, 19.4)
            g.ring((x0, 3.05, x1, 12.4), (x0 + 2.9, 4.8, x1 - 3.0, 10.4), 5.0, 3.0, tl=False, bl=False)
            g.poly([(15.0, 11.4), (17.9, 11.4), (19.95, 19.4), (17.25, 19.4)])
        w_upper_reg("R", 4.45, 19.95, w_upper_R)

        def w_upper_S(g: "w_upper_G") -> None:
            # Flat terminals (top right, bottom left), round corners at the turns.
            x0, x1, sv = 4.45, 19.9, 2.75
            m0, m1 = 9.95, 11.9
            b0, b1 = 17.4, 19.25
            g.rpoly([(18.7, w_upper_tb[0]), (x0, w_upper_tb[0], 5.0), (x0, m1, 4.0), (x1 - sv, m1, 3.0, 2.5), (x1 - sv, b0, 1.4),
                     (4.95, b0), (4.95, b1), (x1, b1, 4.2), (x1, m0, 4.0), (x0 + sv, m0, 3.0, 2.5),
                     (x0 + sv, w_upper_tb[1], 1.8), (18.7, w_upper_tb[1])])
        w_upper_reg("S", 4.35, 19.9, w_upper_S)

        def w_upper_T(g: "w_upper_G") -> None:
            g.rect(4.0, 2.75, 19.35, 4.65)
            g.rect(10.45, 4.0, 13.2, 19.4)
        w_upper_reg("T", 4.0, 19.35, w_upper_T)

        def w_upper_U(g: "w_upper_G") -> None:
            x0, x1 = 4.05, 18.95
            g.rpoly([(x0, 3.0), (x0, 19.4, 6.0), (x1, 19.4, 6.0), (x1, 3.0), (x1 - 2.7, 3.0),
                     (x1 - 2.7, 17.55, 3.2), (x0 + 2.7, 17.55, 3.2), (x0 + 2.7, 3.0)])
        w_upper_reg("U", 4.05, 18.95, w_upper_U)

        def w_upper_V(g: "w_upper_G") -> None:
            g.bar(4.1, 11.95, 2.9)
            g.bar(19.8, 11.95, 2.9)
        w_upper_reg("V", 2.65, 21.25, w_upper_V)

        def w_upper_W(g: "w_upper_G") -> None:
            # Two pointed V's sharing a peaked centre.
            for m in (lambda x: x, lambda x: 24.2 - x):
                g.poly([(m(x), y) for x, y in
                        [(2.3, 3.0), (4.7, 3.0), (6.9, 12.6), (7.6, 13.6), (8.5, 12.6), (10.6, 3.0), (12.5, 3.0),
                         (8.9, 19.4), (5.9, 19.4)]])
        w_upper_reg("W", 2.3, 21.9, w_upper_W)

        def w_upper_X(g: "w_upper_G") -> None:
            g.bar(6.6, 19.8, 3.1)
            g.bar(19.2, 5.0, 3.1)
        w_upper_reg("X", 3.45, 21.35, w_upper_X)

        def w_upper_Y(g: "w_upper_G") -> None:
            g.bar(4.6, 11.5, 3.1, 3.0, 12.3)
            g.bar(18.6, 11.5, 3.1, 3.0, 12.3)
            g.rect(10.15, 11.0, 12.85, 19.4)
        w_upper_reg("Y", 3.05, 20.15, w_upper_Y)

        def w_upper_Z(g: "w_upper_G") -> None:
            g.rect(4.0, 2.8, 19.35, 4.65)
            g.rect(4.0, 17.3, 19.35, 19.25)
            g.poly([(16.6, 4.6), (19.35, 4.6), (19.35, 5.7), (7.4, 17.35), (4.0, 17.35), (4.0, 16.9)])
        w_upper_reg("Z", 4.0, 19.35, w_upper_Z)

    # ============================================================== DIGITS 0-9
    # Every face shares one skeleton: three bars (bottom, centred middle, top) of weight dsh and two
    # stems of weight dsw, outlined as one polygon per digit with a per-corner radius. KAPPA turns
    # each corner into a squircle (ui) or a straight 45-degree chamfer (hud, display).

    DW = W if st.mono_digits else W * 0.96
    dsw, dsh = SW, SH
    dco = RO if UI else RO * 1.15         # outer corner (ui: round, hud/display: chamfer leg)
    dci = RI if UI else RI * 1.6          # inner (counter) corner
    # ui ink widths measured from the body font; hud/display digits all fill the '0' box.
    digits_uw = {"0": 470, "1": dsw, "2": 435, "3": 400, "4": 495, "5": 440, "6": 455, "7": 435, "8": 465, "9": 455}

    def digits_box(ch: str) -> tuple[float, float]:
        if not UI:
            return SB, DW - SB
        w = digits_uw[ch]
        return (DW - w) * 0.5, (DW + w) * 0.5

    def digits_outline(d: Draw, pts: list[tuple[float, float, float]], hole: bool = False) -> None:
        """Closed polygon through (x, y, r) vertices; r > 0 rounds (KAPPA > 0) or chamfers (KAPPA == 0) that corner."""
        ops: list[tuple] = []
        n = len(pts)
        for i in range(n):
            x, y, r = pts[i]
            px, py, _ = pts[i - 1]
            nx, ny, _ = pts[(i + 1) % n]
            li, lo = math.hypot(x - px, y - py), math.hypot(nx - x, ny - y)
            r = min(r, li * 0.49, lo * 0.49)
            if r <= 0.5:
                ops.append(("L", (x, y)))
                continue
            ix, iy = (x - px) / li, (y - py) / li
            ox, oy = (nx - x) / lo, (ny - y) / lo
            a = (x - ix * r, y - iy * r)
            b = (x + ox * r, y + oy * r)
            ops.append(("L", a))
            if KAPPA > 0:
                k = r * KAPPA
                ops.append(("C", (a[0] + ix * k, a[1] + iy * k), (b[0] - ox * k, b[1] - oy * k), b))
            else:
                ops.append(("L", b))
        rp = lambda q: (round(q[0]), round(q[1]))
        p = d.pen
        p.expect_hole = hole
        p.moveTo(rp(ops[0][1]))
        last = rp(ops[0][1])
        for op in ops[1:]:
            if op[0] == "L":
                if rp(op[1]) != last:
                    p.lineTo(rp(op[1]))
                    last = rp(op[1])
            else:
                p.curveTo(rp(op[1]), rp(op[2]), rp(op[3]))
                last = rp(op[3])
        p.closePath()
        p.expect_hole = False

    def digits_rect(d: Draw, x0: float, y0: float, x1: float, y1: float, r: float, hole: bool = False) -> None:
        digits_outline(d, [(x0, y0, r), (x0, y1, r), (x1, y1, r), (x1, y0, r)], hole)

    dm0 = (H - dsh) * 0.5                 # middle bar bottom / top
    dm1 = dm0 + dsh
    dnotch = dsw * 0.26                   # depth of the waist notch on 3 and 8

    def draw_0(d: Draw) -> None:
        L, R = digits_box("0")
        co = dco * 1.6 if UI else dco
        digits_rect(d, L, 0, R, H, co)
        digits_rect(d, L + dsw, dsh, R - dsw, H - dsh, dci * 2.0 if UI else dci, hole=True)
    reg(ord("0"), DW, draw_0)

    # 1 - a plain stem in every face
    def draw_1(d: Draw) -> None:
        cx = DW * 0.5
        d.rect(cx - dsw * 0.5, 0, cx + dsw * 0.5, H)
    reg(ord("1"), DW, draw_1)

    # 2 - square top-left, rounded/chamfered top-right, middle bar cut at top-left and bottom-right, square foot
    def draw_2(d: Draw) -> None:
        L, R = digits_box("2")
        digits_outline(d, [
            (L, H, 0), (R, H, dco), (R, dm0, dco), (L + dsw, dm0, dci), (L + dsw, dsh, 0), (R, dsh, 0),
            (R, 0, 0), (L, 0, 0), (L, dm1, dco), (R - dsw, dm1, dci), (R - dsw, H - dsh, dci), (L, H - dsh, 0),
        ])
    reg(ord("2"), DW, draw_2)

    # 3 - square left ends, full-width middle bar, small waist notch on the right
    def draw_3(d: Draw) -> None:
        L, R = digits_box("3")
        ml = L + (R - L) * 0.16 if UI else L
        ym = H * 0.5
        digits_outline(d, [
            (L, H, 0), (R, H, dco), (R, dm1, dco * 0.5), (R - dnotch, ym, 0), (R, dm0, dco * 0.5), (R, 0, dco),
            (L, 0, 0), (L, dsh, 0), (R - dsw, dsh, dci), (R - dsw, dm0, dci), (ml, dm0, 0), (ml, dm1, 0),
            (R - dsw, dm1, dci), (R - dsw, H - dsh, dci), (L, H - dsh, 0),
        ])
    reg(ord("3"), DW, draw_3)

    # 4 - closed: a heavy diagonal from the stem top down to the left, crossbar with a cut bottom-left
    def draw_4(d: Draw) -> None:
        L, R = digits_box("4")
        w = R - L
        if DISP:
            # 6x7 px form: short stair-step diagonal, left stem dropping to the bar, 1 px counter
            sx1 = L + w * 0.83
            sx0 = sx1 - dsw
            yb0, yb1 = H / 7.0, H / 7.0 + dsh
            yl = H * 4.0 / 7.0
            digits_outline(d, [
                (L, yb0, 0), (L, yl, 0), (L + w * 0.55, H, 0), (sx1, H, 0), (sx1, yb1, 0), (R, yb1, 0),
                (R, yb0, 0), (sx1, yb0, 0), (sx1, 0, 0), (sx0, 0, 0), (sx0, yb0, 0),
            ])
            d.rect(L + dsw, yb1, sx0, yl, hole=True)
            return
        sx1 = L + w * (0.85 if UI else 0.84)
        sx0 = sx1 - dsw
        yb0 = H * (0.18 if UI else 0.16)
        yb1 = yb0 + dsh
        e = H * 0.05                                  # short vertical where the diagonal lands on the bar
        tx = L + w * (0.52 if UI else 0.43)           # left end of the flat top
        th = dsw * 1.15 if UI else w * 0.37           # horizontal thickness of the diagonal
        k = (tx - L) / (H - yb1 - e)                  # dx per dy of the diagonal
        hx = L + th - e * k                           # counter corner on the bar
        ymeet = yb1 + (sx0 - hx) / k                  # counter apex on the stem
        digits_outline(d, [
            (L, yb0, dco), (L, yb1 + e, 0), (tx, H, 0), (sx1, H, 0), (sx1, yb1, 0), (R, yb1, 0),
            (R, yb0, 0), (sx1, yb0, 0), (sx1, 0, 0), (sx0, 0, 0), (sx0, yb0, 0),
        ])
        if ymeet < H - dsh * 0.5:
            digits_outline(d, [(hx, yb1, dci * 0.5), (sx0, yb1, dci), (sx0, ymeet, dci * 0.5)], hole=True)
    reg(ord("4"), DW, draw_4)

    # 5 - square top bar, bowl with rounded/chamfered right corners, square bottom-left
    def draw_5(d: Draw) -> None:
        L, R = digits_box("5")
        tr = R - (R - L) * 0.08 if UI else R
        digits_outline(d, [
            (L, H, 0), (tr, H, 0), (tr, H - dsh, 0), (L + dsw, H - dsh, 0), (L + dsw, dm1, 0), (R, dm1, dco),
            (R, 0, dco), (L, 0, 0), (L, dsh, 0), (R - dsw, dsh, dci), (R - dsw, dm0, dci), (L, dm0, 0),
        ])
    reg(ord("5"), DW, draw_5)

    # 6 - cut top-left, top bar stopping short of the right edge, closed lower bowl
    def draw_6(d: Draw) -> None:
        L, R = digits_box("6")
        tr = R - (R - L) * (0.0 if UI else (0.17 if DISP else 0.11))
        co = dco * 1.3 if UI else dco
        digits_outline(d, [
            (L, 0, co), (L, H, co), (tr, H, 0), (tr, H - dsh, 0), (L + dsw, H - dsh, dci), (L + dsw, dm1, 0),
            (R, dm1, co), (R, 0, co),
        ])
        digits_outline(d, [(L + dsw, dsh, dci), (L + dsw, dm0, 0), (R - dsw, dm0, dci), (R - dsw, dsh, dci)], hole=True)
    reg(ord("6"), DW, draw_6)

    # 7 - top bar and one straight diagonal from the right edge down to the bottom left
    def draw_7(d: Draw) -> None:
        L, R = digits_box("7")
        w = R - L
        # tht / thb: horizontal band width under the top bar / on the baseline; v: drop along the right edge
        if UI:
            tht, thb, off, v = dsw * 1.2, dsw * 1.2, w * 0.1, 0.0
        elif DISP:
            tht, thb, off, v = w * 0.33, w * 0.42, 0.0, H * 0.2
        else:
            tht, thb, off, v = w * 0.32, w * 0.40, w * 0.02, H * 0.06
        digits_outline(d, [
            (L, H, 0), (R, H, dco), (R, H - dsh - v, 0), (L + off + thb, 0, 0), (L + off, 0, 0), (R - tht, H - dsh, 0),
            (L, H - dsh, 0),
        ])
    reg(ord("7"), DW, draw_7)

    # 8 - two stacked bowls; hud/display pinch the waist with a notch, ui narrows the top bowl
    def draw_8(d: Draw) -> None:
        L, R = digits_box("8")
        if UI:
            ins = (R - L) * 0.05
            d.ring_rrect(L + ins, dm0, R - ins, H, dsw, dsh, dco, dci * 1.5)
            d.ring_rrect(L, 0, R, dm1, dsw, dsh, dco, dci * 1.5)
            return
        ym = H * 0.5
        digits_outline(d, [
            (L, 0, dco), (L, dm0, 0), (L + dnotch, ym, 0), (L, dm1, 0), (L, H, dco), (R, H, dco), (R, dm1, 0),
            (R - dnotch, ym, 0), (R, dm0, 0), (R, 0, dco),
        ])
        digits_rect(d, L + dsw, dsh, R - dsw, dm0, dci, hole=True)
        digits_rect(d, L + dsw, dm1, R - dsw, H - dsh, dci, hole=True)
    reg(ord("8"), DW, draw_8)

    # 9 - closed top bowl, middle bar cut bottom-left, tail bar ending square on the left
    def draw_9(d: Draw) -> None:
        L, R = digits_box("9")
        tb = L + (R - L) * (0.0 if UI else (0.17 if DISP else 0.11))
        m0, m1 = (dm0 + H * 0.04, dm1 + H * 0.04) if UI else (dm0, dm1)
        co = dco * 1.3 if UI else dco
        digits_outline(d, [
            (L, m0, co), (L, H, co), (R, H, co), (R, 0, co), (tb, 0, 0), (tb, dsh, 0), (R - dsw, dsh, dci),
            (R - dsw, m0, 0),
        ])
        digits_outline(d, [(L + dsw, m1, dci), (L + dsw, H - dsh, dci), (R - dsw, H - dsh, dci), (R - dsw, m1, 0)], hole=True)
    reg(ord("9"), DW, draw_9)

    if WIDE:
        # Pilot-name digits: light, round monoline numerals laid out in full-width cell pixels (x right,
        # y down, cap top 3.0, baseline 19.4; the 24 px advance is centred so x maps 1:1 onto the cell).
        # Strokes are swept with an elliptical pen (half widths in cell px) so that after the 1.58x
        # draw-time stretch stems land at ~2.4 px and bars at ~1.75 px.
        w_digits_fx, w_digits_fy = 720.0 / 16.4 / 1.58, 720.0 / 16.4
        w_digits_hx, w_digits_hy = 1.35, 1.0
        w_digits_adv = 24 * w_digits_fx

        def w_digits_u(x: float, y: float) -> tuple[float, float]:
            return (x * w_digits_fx, (19.4 - y) * w_digits_fy)

        def w_digits_arc(cx: float, cy: float, rx: float, ry: float, a0: float, a1: float, e: float = 2.0,
                         n: int = 32) -> list:
            """Superelliptic arc (e = 2: ellipse, larger e: squarer) from angle a0 to a1 (degrees, y down)."""
            pts = []
            for i in range(n + 1):
                t = math.radians(a0 + (a1 - a0) * i / n)
                c, s = math.cos(t), math.sin(t)
                pts.append((cx + rx * math.copysign(abs(c) ** (2 / e), c), cy + ry * math.copysign(abs(s) ** (2 / e), s)))
            return pts

        def w_digits_loop(cx: float, cy: float, a: float, b: float, e: float, n: int = 160) -> list:
            """Closed superellipse centreline |x/a|^e + |y/b|^e = 1."""
            pts = []
            for i in range(n):
                t = 2 * math.pi * i / n
                c, s = math.cos(t), math.sin(t)
                pts.append((cx + a * math.copysign(abs(c) ** (2 / e), c), cy + b * math.copysign(abs(s) ** (2 / e), s)))
            return pts

        def w_digits_stroke(d: Draw, pts: list, closed: bool = False, hx: float = 0.0, dg: float = 0.0) -> None:
            """Sweep the elliptical pen along a centreline: butt ends when open, fill + counter when closed."""
            q = [pts[0]]
            for p in pts[1:]:
                if math.hypot(p[0] - q[-1][0], p[1] - q[-1][1]) > 1e-3:
                    q.append(p)
            if closed and math.hypot(q[0][0] - q[-1][0], q[0][1] - q[-1][1]) < 1e-3:
                q.pop()
            n = len(q)
            left, right = [], []
            for i in range(n):
                a = q[i - 1] if (closed or i > 0) else q[i]
                b = q[(i + 1) % n] if (closed or i < n - 1) else q[i]
                tx, ty = b[0] - a[0], b[1] - a[1]
                ln = math.hypot(tx, ty)
                nx, ny = -ty / ln, tx / ln
                # Curve shoulders run heavier than the straights (dg = extra weight at 45 degrees).
                f = 1.0 + dg * abs(2 * nx * ny)
                ex, ey = (hx or w_digits_hx) * f, w_digits_hy * f
                k = math.hypot(ex * nx, ey * ny)
                ox, oy = ex ** 2 * nx / k, ey ** 2 * ny / k
                left.append(w_digits_u(q[i][0] + ox, q[i][1] + oy))
                right.append(w_digits_u(q[i][0] - ox, q[i][1] - oy))
            if closed:
                outer, inner = (left, right) if abs(d._area(left)) > abs(d._area(right)) else (right, left)
                d.poly(outer)
                d.poly(inner, hole=True)
            else:
                d.poly(left + right[::-1])

        def w_digits_rect(d: Draw, x0: float, y0: float, x1: float, y1: float) -> None:
            (ux0, uy0), (ux1, uy1) = w_digits_u(x0, y1), w_digits_u(x1, y0)
            d.rect(ux0, uy0, ux1, uy1)

        def w_digits_poly(d: Draw, pts: list, hole: bool = False) -> None:
            d.poly([w_digits_u(x, y) for x, y in pts], hole=hole)

        def w_digits_0(d: Draw) -> None:
            w_digits_stroke(d, w_digits_loop(12.55, 11.25, 7.15, 7.15, 2.3), closed=True, hx=1.5)

        def w_digits_1(d: Draw) -> None:
            w_digits_rect(d, 10.0, 3.0, 12.35, 19.4)

        def w_digits_2(d: Draw) -> None:
            w_digits_stroke(d, [(4.7, 4.15)] + w_digits_arc(15.6, 6.45, 2.4, 2.3, -90, 0)
                            + w_digits_arc(15.0, 7.9, 3.0, 3.0, 0, 90, 1.8) + w_digits_arc(8.2, 13.2, 2.4, 2.2, -90, -180, 1.8)
                            + [(5.8, 18.6)])
            w_digits_rect(d, 4.5, 17.45, 19.5, 19.45)

        def w_digits_3(d: Draw) -> None:
            w_digits_stroke(d, [(5.6, 4.0)] + w_digits_arc(16.0, 6.3, 2.5, 2.3, -90, 0)
                            + w_digits_arc(16.0, 7.9, 2.5, 3.1, 0, 90, 1.8) + [(7.2, 11.0)], hx=1.45)
            w_digits_stroke(d, [(7.2, 11.0)] + w_digits_arc(15.7, 13.6, 2.7, 2.6, -90, 0)
                            + w_digits_arc(15.7, 15.6, 2.7, 2.85, 0, 90, 1.8) + [(5.3, 18.45)], hx=1.5)

        def w_digits_4(d: Draw) -> None:
            w_digits_poly(d, [(12.5, 3.0), (17.6, 3.0), (17.6, 13.5), (20.4, 13.5), (20.4, 15.6), (17.6, 15.6),
                              (17.6, 19.4), (14.9, 19.4), (14.9, 15.6), (2.2, 15.6), (2.2, 13.6)])
            w_digits_poly(d, [(14.9, 4.5), (14.9, 13.5), (5.9, 13.5)], hole=True)

        def w_digits_5(d: Draw) -> None:
            w_digits_rect(d, 5.2, 3.0, 19.1, 4.7)
            w_digits_rect(d, 5.2, 3.0, 7.4, 11.0)
            w_digits_stroke(d, [(5.3, 10.85)] + w_digits_arc(15.5, 14.0, 3.35, 3.15, -90, 0)
                            + w_digits_arc(15.5, 15.3, 3.35, 3.15, 0, 90, 1.8) + [(5.0, 18.45)], hx=1.5)

        def w_digits_6(d: Draw) -> None:
            w_digits_stroke(d, [(19.9, 4.15)] + w_digits_arc(11.0, 9.8, 5.4, 5.65, 270, 180, 1.8)
                            + w_digits_arc(10.0, 14.6, 4.4, 3.8, 180, 90, 1.8) + w_digits_arc(14.8, 14.6, 4.5, 3.8, 90, 0)
                            + w_digits_arc(14.8, 14.6, 4.5, 3.8, 0, -90) + [(5.6, 10.8)], hx=1.45)

        def w_digits_7(d: Draw) -> None:
            k = 0.72
            w_digits_poly(d, [(4.3, 3.33), (19.6, 3.33), (19.6, 19.4 - 9.6 / k), (10.0, 19.4), (6.9, 19.4),
                              (6.9 + 14.4 * k, 5.0), (4.3, 5.0)])

        def w_digits_8(d: Draw) -> None:
            w_digits_stroke(d, w_digits_loop(12.5, 7.45, 6.8, 3.3, 2.5), closed=True)
            w_digits_stroke(d, w_digits_loop(12.4, 14.7, 7.0, 3.75, 2.3), closed=True)

        def w_digits_9(d: Draw) -> None:
            w_digits_stroke(d, w_digits_loop(11.9, 7.8, 6.6, 3.8, 2.3), closed=True, hx=1.45)
            w_digits_stroke(d, [(18.6, 7.8)] + w_digits_arc(13.6, 13.6, 5.0, 4.85, 0, 90, 1.7) + [(5.0, 18.45)], hx=1.45)

        for ch, fn in zip("0123456789", (w_digits_0, w_digits_1, w_digits_2, w_digits_3, w_digits_4,
                                         w_digits_5, w_digits_6, w_digits_7, w_digits_8, w_digits_9)):
            reg(ord(ch), w_digits_adv, fn)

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
    if not UI:
        reg(ord("a"), LW, draw_a)

    # b - ascender stem + squared bowl
    def draw_b(d: Draw) -> None:
        r = min(lro * 0.92, (lx1 - lx0) * 0.44, X * 0.44)
        d.rect(lx0, 0, lx0 + lsw, H)
        d.ring_rrect(lx0, -OV, lx1, X + OV, lsw, lsh, r, tl=False, bl=False)
    if not UI:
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
    if not UI:
        reg(ord("c"), LW * 0.94, draw_c)

    # d - squared bowl + right ascender stem
    def draw_d(d: Draw) -> None:
        r = min(lro * 0.92, (lx1 - lx0) * 0.44, X * 0.44)
        d.rect(lx1 - lsw, 0, lx1, H)
        d.ring_rrect(lx0, -OV, lx1, X + OV, lsw, lsh, r, tr=False, br=False)
    if not UI:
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
    if not UI:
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
    if not UI:
        reg(ord("g"), LW, draw_g)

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
    if not UI:
        reg(ord("j"), jw_lc, draw_j)

    # k
    def draw_k(d: Draw) -> None:
        kw = LW * 0.96
        kx1 = kw - SB
        d.rect(lx0, 0, lx0 + lsw, H)
        junc_y = X * 0.44
        d.poly([(lx0 + lsw * 0.85, junc_y), (kx1 - lsw * 1.1, X), (kx1, X), (lx0 + lsw * 0.95, junc_y - lsh * 0.7)])
        d.poly([(lx0 + lsw * 1.3, junc_y + lsh * 0.3), (kx1, 0), (kx1 - lsw * 1.15, 0), (lx0 + lsw * 0.65, junc_y - lsh * 0.25)])

    # l
    reg(ord("l"), iw_lc, lambda d: d.rect((iw_lc - lsw) * 0.5, 0, (iw_lc + lsw) * 0.5, H))

    # ---- lowercase a-m, measured per face. ui: body font 12x24 (1 px = 49 units at cap 14.66 px);
    # hud/display: square pixel letterforms of the menu k (11x13 px) and the "Km/h" caption (6x7 px).
    def lc_am_path(d: Draw, pts: list[tuple[float, float, float]], hole: bool = False) -> None:
        """Closed polygon of (x, y, r) corners: r > 0 rounds that corner (KAPPA squircle; 45-degree chamfer at KAPPA 0)."""
        n = len(pts)
        segs = []
        for i, (x, y, r) in enumerate(pts):
            if r <= 0:
                segs.append(((x, y), None, None, (x, y)))
                continue
            px, py, _ = pts[i - 1]
            nx, ny, _ = pts[(i + 1) % n]
            li, lo = math.hypot(x - px, y - py), math.hypot(nx - x, ny - y)
            uix, uiy, uox, uoy = (x - px) / li, (y - py) / li, (nx - x) / lo, (ny - y) / lo
            a = (x - r * uix, y - r * uiy)
            b = (x + r * uox, y + r * uoy)
            k = r * KAPPA
            segs.append((a, (a[0] + k * uix, a[1] + k * uiy), (b[0] - k * uox, b[1] - k * uoy), b))
        p = d.pen
        p.expect_hole = hole
        rnd = lambda q: (round(q[0]), round(q[1]))
        cur = rnd(segs[0][0])
        p.moveTo(cur)
        for i, (a, c1, c2, b) in enumerate(segs):
            if i and rnd(a) != cur:
                p.lineTo(rnd(a))
            cur = rnd(a)
            if c1 is not None and rnd(b) != cur:
                if KAPPA > 0:
                    p.curveTo(rnd(c1), rnd(c2), rnd(b))
                else:
                    p.lineTo(rnd(b))
                cur = rnd(b)
        p.closePath()
        p.expect_hole = False

    # ui strokes: body stems ~2 px, bars ~2 px, outer corners ~2 px radius, counters nearly square.
    am_v, am_h, am_ro, am_ri = 96.0, 112.0, 160.0, 30.0
    am_rs = 140.0  # shoulder corners (a, h, m) and the j/g hooks

    def lc_am_reg(ch: str, ink_w: float, fn: Callable[[Draw, float, float], None], shift: float = 0.0) -> None:
        # Symmetric sidebearings (advance box is centred on the cell); shift > 0 moves the ink left.
        reg(ord(ch), ink_w + 2 * SB + 2 * shift, lambda d: fn(d, SB, SB + ink_w))

    def lc_am_a(d: Draw, x0: float, x1: float) -> None:
        # Flat top bar into the right stem; squared lower bowl at 0.62 x-height, round on the left.
        lc_am_path(d, [(x0 + 12, X, 0), (x1, X, am_rs), (x1, 0, 0), (x1 - am_v, 0, 0),
                       (x1 - am_v, X - am_h, am_ri), (x0 + 12, X - am_h, 0)])
        bt = X * 0.61
        lc_am_path(d, [(x0, 0, am_ro), (x0, bt, am_ro * 0.8), (x1 - am_v + 1, bt, 0), (x1 - am_v + 1, 0, 0)])
        lc_am_path(d, [(x0 + am_v, am_h, am_ri), (x0 + am_v, bt - am_h * 0.9, am_ri),
                       (x1 - am_v, bt - am_h * 0.9, 0), (x1 - am_v, am_h, 0)], hole=True)

    def lc_am_bowl(d: Draw, x0: float, x1: float, left_round: bool) -> None:
        # x-height bowl, round on one side and square where it meets a stem.
        rl, rr = (am_ro, 0) if left_round else (0, am_ro)
        il, ir_ = (am_ri, 0) if left_round else (0, am_ri)
        lc_am_path(d, [(x0, 0, rl), (x0, X, rl), (x1, X, rr), (x1, 0, rr)])
        lc_am_path(d, [(x0 + am_v, am_h, il), (x0 + am_v, X - am_h, il), (x1 - am_v, X - am_h, ir_),
                       (x1 - am_v, am_h, ir_)], hole=True)

    def lc_am_b(d: Draw, x0: float, x1: float) -> None:
        d.rect(x0, 0, x0 + am_v, H)
        lc_am_bowl(d, x0, x1, False)

    def lc_am_d(d: Draw, x0: float, x1: float) -> None:
        d.rect(x1 - am_v, 0, x1, H)
        lc_am_bowl(d, x0, x1, True)

    def lc_am_c(d: Draw, x0: float, x1: float) -> None:
        # Open right side with square bar ends, no terminal spurs.
        lc_am_path(d, [(x1, X, 0), (x0, X, am_ro), (x0, 0, am_ro), (x1, 0, 0), (x1, am_h, 0),
                       (x0 + am_v, am_h, am_ri), (x0 + am_v, X - am_h, am_ri), (x1, X - am_h, 0)])

    def lc_am_e(d: Draw, x0: float, x1: float) -> None:
        # Squared epsilon: round left corners, square ends, the mid bar reaches furthest right.
        tx, bx = x1 - 40, x1 - 12
        lc_am_path(d, [(tx, X, 0), (x0, X, am_ro), (x0, 0, am_ro), (bx, 0, 0), (bx, am_h, 0),
                       (x0 + am_v, am_h, am_ri), (x0 + am_v, X - am_h, am_ri), (tx, X - am_h, 0)])
        my = X * 0.52
        d.rect(x0 + am_v * 0.5, my - am_h * 0.5, x1, my + am_h * 0.5)

    def lc_am_g(d: Draw, x0: float, x1: float) -> None:
        # d-bowl, right stem drops to a flat-bottomed hook.
        lc_am_bowl(d, x0, x1, True)
        lc_am_path(d, [(x1, X, 0), (x1, D, am_rs), (x0 + 22, D, 0), (x0 + 22, D + am_h, 0),
                       (x1 - am_v, D + am_h, am_ri * 0.5), (x1 - am_v, X, 0)])

    def lc_am_h(d: Draw, x0: float, x1: float) -> None:
        d.rect(x0, 0, x0 + am_v, H)
        lc_am_path(d, [(x0 + am_v * 0.5, X, 0), (x1, X, am_rs), (x1, 0, 0), (x1 - am_v, 0, 0),
                       (x1 - am_v, X - am_h, am_ri), (x0 + am_v * 0.5, X - am_h, 0)])

    def lc_am_j(d: Draw, x0: float, x1: float) -> None:
        # i-stem with a short flat hook to the left of the descender.
        sx0 = x1 - am_v
        lc_am_path(d, [(sx0, X, 0), (x1, X, 0), (x1, D, am_rs * 0.9), (x0, D, 0), (x0, D + am_h, 0),
                       (sx0, D + am_h, am_ri * 0.5)])
        dot_y0 = X + max(65.0, (H - X) * 0.35)
        d.rect(sx0, dot_y0, x1, H)

    def lc_am_k(d: Draw, x0: float, x1: float) -> None:
        # Arm (top end 5.4..8 px) and steeper leg (bottom 5.5..8.1 px) meeting the stem at ~0.55 x-height.
        d.rect(x0, 0, x0 + am_v, H)
        aw, lw_ = 128.0, 130.0
        ay = X * 0.43        # arm lower cut, inside the leg
        sa, sl = 0.8, 0.62   # dx/dy of arm and leg
        ax1 = x1 - 9
        lc_am_path(d, [(ax1 - aw, X, 0), (ax1, X, 0), (ax1 - sa * (X - ay), ay, 0),
                       (max(x0 + 20, ax1 - aw - sa * (X - ay)), ay, 0)])
        ly = X * 0.62        # leg upper cut, inside the arm/stem
        lc_am_path(d, [(x1 - lw_ - sl * ly, ly, 0), (x1 - sl * ly, ly, 0), (x1, 0, 0), (x1 - lw_, 0, 0)])

    def lc_am_m(d: Draw, x0: float, x1: float) -> None:
        # Flat-topped m: square top-left, rounded top-right, 1 px middle stem.
        mx = (x0 + x1) * 0.5
        mv = am_v * 0.66
        lc_am_path(d, [(x0, 0, 0), (x0, X, 0), (x1, X, am_rs * 0.8), (x1, 0, 0), (x1 - am_v, 0, 0),
                       (x1 - am_v, X - am_h, am_ri * 0.5), (mx + mv * 0.5, X - am_h, 0), (mx + mv * 0.5, 0, 0),
                       (mx - mv * 0.5, 0, 0), (mx - mv * 0.5, X - am_h, 0), (x0 + am_v, X - am_h, 0), (x0 + am_v, 0, 0)])

    # hud / display: pixel-grid forms on the cap ink box (ux0..ux1), stems SW, bars SH.
    def lc_am_px_k(d: Draw) -> None:
        # Menu k: 3 px stem, 45-degree chevron 5 px thick (horizontally), arms ending at 10.5 of 11 px.
        iw = ux1 - ux0
        xr = ux0 + iw * 10.5 / 11
        xl = xr - iw * 5.0 / 11
        d.rect(ux0, 0, ux0 + SW, H)
        d.poly([(xl, X), (xr, X), (xr - X * 0.5, X * 0.5), (xr, 0), (xl, 0), (max(ux0, xl - X * 0.5), X * 0.5)])

    def lc_am_px_m(d: Draw) -> None:
        # "Km/h" m: two stems with a V notch meeting a flat floor ~3 px below the x-height.
        p = SW * 0.5
        mx = (ux0 + ux1) * 0.5
        d.poly([(ux0, 0), (ux0, X), (ux0 + p, X), (mx, X - 2 * p), (ux1 - p, X), (ux1, X), (ux1, 0),
                (ux1 - SW, 0), (ux1 - SW, X - 3 * p), (ux0 + SW, X - 3 * p), (ux0 + SW, 0)])

    def lc_am_px_h(d: Draw) -> None:
        # "Km/h" h: full stem, 1 px shoulder 4 of 7 px high with a chamfered corner, right stem.
        ys = H * 4 / 7 if DISP else X
        d.rect(ux0, 0, ux0 + SW, H)
        lc_am_path(d, [(ux0 + SW * 0.5, ys, 0), (ux1, ys, RO), (ux1, 0, 0), (ux1 - SW, 0, 0),
                       (ux1 - SW, ys - SH, 0), (ux0 + SW * 0.5, ys - SH, 0)])

    if UI:
        lc_am_reg("a", 380, lc_am_a)
        lc_am_reg("b", 370, lc_am_b)
        lc_am_reg("c", 370, lc_am_c)
        lc_am_reg("d", 360, lc_am_d)
        lc_am_reg("e", 377, lc_am_e)
        lc_am_reg("g", 360, lc_am_g)
        lc_am_reg("h", 380, lc_am_h)
        lc_am_reg("j", 196, lc_am_j, shift=35)
        lc_am_reg("k", 399, lc_am_k, shift=-25)
        lc_am_reg("m", 452, lc_am_m, shift=5)
    else:
        reg(ord("k"), W, lc_am_px_k)
        reg(ord("m"), W, lc_am_px_m)
        reg(ord("h"), W, lc_am_px_h)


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

    # o
    def draw_o(d: Draw) -> None:
        r = min(lro * 0.92, (lx1 - lx0) * 0.45, (X + 2 * OV) * 0.45)
        d.ring_rrect(lx0, -OV, lx1, X + OV, lsw, lsh, r)

    # p
    def draw_p(d: Draw) -> None:
        r = min(lro * 0.92, (lx1 - lx0) * 0.44, X * 0.44)
        d.rect(lx0, D, lx0 + lsw, X)
        d.ring_rrect(lx0, -OV, lx1, X + OV, lsw, lsh, r, tl=False, bl=False)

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

    # v
    def draw_v(d: Draw) -> None:
        vw = LW * 0.96
        vx1 = vw - SB
        mid_x = vw * 0.5
        bot_hw = lsw * 0.54
        d.poly([(lx0, X), (lx0 + lsw * 0.96, X), (mid_x + bot_hw, 0), (mid_x - bot_hw, 0)])
        d.poly([(vx1 - lsw * 0.96, X), (vx1, X), (mid_x + bot_hw, 0), (mid_x - bot_hw, 0)])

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

    # ---------------------------------------------------------- n o p q r s t u v w x y z (Latin)
    # ui: ink widths measured from the original body font (style guide); hud/display keep their
    # previous proportions except r (hud menu 'r') and o (display "of").
    # Greek reuses the older draw_n/o/p/u/v/w above, so the Latin glyphs get their own functions.

    def lc_nz_box(ui_ink: float, legacy_adv: float, ui_shift: float = 0.0) -> tuple[float, float, float]:
        """(x0, x1, advance). Sidebearings are symmetric except ui_shift, which moves the ui ink right
        of the centred advance box by that many units (where the original glyph sits off-centre)."""
        if not UI:
            return SB, legacy_adv - SB, legacy_adv
        x0 = SB + max(0.0, 2 * ui_shift)
        return x0, x0 + ui_ink, ui_ink + 2 * SB + 2 * abs(ui_shift)

    def lc_nz_rpoly(d: Draw, pts: list[tuple[float, float, float]]) -> None:
        """Closed orthogonal/diagonal outline; each vertex (x, y, r) gets a KAPPA corner of size r
        (KAPPA 0 = straight chamfer, r 0 = sharp)."""
        n = len(pts)
        seq = []
        for i, (x, y, r) in enumerate(pts):
            if r <= 0.5:
                seq.append(("L", (x, y)))
                continue
            px, py, _ = pts[i - 1]
            nx, ny, _ = pts[(i + 1) % n]
            lp, ln = math.hypot(px - x, py - y), math.hypot(nx - x, ny - y)
            a = (x + (px - x) / lp * r, y + (py - y) / lp * r)
            b = (x + (nx - x) / ln * r, y + (ny - y) / ln * r)
            c1 = (a[0] + (x - a[0]) * KAPPA, a[1] + (y - a[1]) * KAPPA)
            c2 = (b[0] + (x - b[0]) * KAPPA, b[1] + (y - b[1]) * KAPPA)
            seq.append(("L", a))
            seq.append(("C", c1, c2, b))
        rd = lambda q: (round(q[0]), round(q[1]))
        p = d.pen
        p.expect_hole = False
        p.moveTo(rd(seq[0][-1]))
        for op in seq[1:]:
            if op[0] == "L":
                p.lineTo(rd(op[1]))
            elif KAPPA > 0:
                p.curveTo(rd(op[1]), rd(op[2]), rd(op[3]))
            else:
                p.lineTo(rd(op[3]))
        if seq[0][0] == "C":
            p.lineTo(rd(seq[0][1]))
        p.closePath()

    lc_nz_r = min(lro * 0.88, X * 0.42)
    lc_nz_ri = max(10.0, lc_nz_r - max(lsw, lsh) * 0.72)

    # n / r - stem with a softened top-left corner and a rounded shoulder (r: shoulder hook to ~0.57 x)
    def lc_nz_arch(d: Draw, x0: float, x1: float, hook_y: float) -> None:
        d.rrect(x0, 0, x0 + lsw, X, min(lsw * 0.45, lc_nz_r), tl=True, tr=False, br=False, bl=False)
        r = min(lc_nz_r, (X - hook_y) * 0.9, (x1 - x0) * 0.42)
        ir = max(10.0, r - max(lsw, lsh) * 0.72) if hook_y <= 0 else min(lc_nz_ri, r * 0.5)
        xm = x0 + lsw * 0.5
        lc_nz_rpoly(d, [(xm, X, 0), (x1, X, r), (x1, hook_y, 0), (x1 - lsw, hook_y, 0),
                        (x1 - lsw, X - lsh, ir), (xm, X - lsh, 0)])

    n_x0, n_x1, n_adv = lc_nz_box(386.0, LW)
    reg(ord("n"), n_adv, lambda d: lc_nz_arch(d, n_x0, n_x1, 0.0))

    r_x0, r_x1, r_adv = lc_nz_box(310.0, LW * 0.74, 20.0)

    def lc_nz_draw_r(d: Draw) -> None:
        if UI:
            lc_nz_arch(d, r_x0, r_x1, X * 0.57)
            return
        # hud / display menu 'r': full-width stem + top bar with a 45-degree fillet under the bar
        leg = SW * 0.95 if HUD else SH
        d.rect(ux0, 0, ux0 + SW, X)
        d.rect(ux0, X - SH, ux1, X)
        d.poly([(ux0 + SW - 1, X - SH + 1), (ux0 + SW + leg, X - SH + 1), (ux0 + SW - 1, X - SH - leg)])
    reg(ord("r"), r_adv if UI else W, lc_nz_draw_r)

    # o - rounded-rect ring (ui); display: 5 px chamfered ring with square counter
    o_x0, o_x1, o_adv = lc_nz_box(415.0, LW)
    if DISP:
        o_x0, o_x1, o_adv = SB, SB + (W - 2 * SB) * 5.0 / 6.0, (W - 2 * SB) * 5.0 / 6.0 + 2 * SB

    def lc_nz_draw_o(d: Draw) -> None:
        if DISP:
            d.ring_rrect(o_x0, 0, o_x1, X, SW, SH, RO, ri=0.0)
            return
        r = min(o_x1 - o_x0, X) * 0.47 if UI else min(lro * 0.92, (o_x1 - o_x0) * 0.45, X * 0.45)
        d.ring_rrect(o_x0, 0, o_x1, X, lsw, lsh, r)
    reg(ord("o"), o_adv, lc_nz_draw_o)

    # p / q - bowl + descender stem
    p_x0, p_x1, p_adv = lc_nz_box(389.0, LW, 15.0)
    q_x0, q_x1, q_adv = lc_nz_box(393.0, LW)

    def lc_nz_draw_p(d: Draw) -> None:
        r = min(lro * 0.92, (p_x1 - p_x0) * 0.44, X * 0.44)
        d.rect(p_x0, D, p_x0 + lsw, X)
        d.ring_rrect(p_x0, 0, p_x1, X, lsw, lsh, r, tl=False, bl=False)
    reg(ord("p"), p_adv, lc_nz_draw_p)

    def lc_nz_draw_q(d: Draw) -> None:
        r = min(lro * 0.92, (q_x1 - q_x0) * 0.44, X * 0.44)
        d.rect(q_x1 - lsw, D, q_x1, X)
        d.ring_rrect(q_x0, 0, q_x1, X, lsw, lsh, r, tr=False, br=False)
    reg(ord("q"), q_adv, lc_nz_draw_q)

    # s - stroke path: square top-right and bottom-left terminals, no stubs
    s_x0, s_x1, s_adv = lc_nz_box(377.0, LW * 0.94)

    def lc_nz_draw_s(d: Draw) -> None:
        x0, x1 = s_x0, s_x1
        mlo, mhi = X * 0.5 - lsh * 0.5, X * 0.5 + lsh * 0.5
        r = min(lro * 0.8, (X - mhi) * 0.8, (x1 - x0) * 0.4)
        ir = max(8.0, r - max(lsw, lsh) * 0.72)
        lc_nz_rpoly(d, [(x1, X, 0), (x0, X, r), (x0, mlo, r), (x1 - lsw, mlo, ir), (x1 - lsw, lsh, ir),
                        (x0, lsh, 0), (x0, 0, 0), (x1, 0, r), (x1, mhi, r), (x0 + lsw, mhi, ir),
                        (x0 + lsw, X - lsh, ir), (x1, X - lsh, 0)])
    reg(ord("s"), s_adv, lc_nz_draw_s)

    # t - stem from cap height (ui) with a hooked foot + crossbar on the x-height
    t_x0, t_x1, t_adv = lc_nz_box(275.0, LW * 0.74)

    def lc_nz_draw_t(d: Draw) -> None:
        tx1 = t_x1
        stem_x = t_x0 + lsw * 0.75
        top = H if UI else H * 0.92
        r = min(lro * 0.82, (tx1 - stem_x) * 0.65, X * 0.35)
        ir = max(10.0, r - max(lsw, lsh) * 0.72)
        lc_nz_rpoly(d, [(stem_x, top, 0), (stem_x + lsw, top, 0), (stem_x + lsw, lsh, ir), (tx1, lsh, 0),
                        (tx1, 0, 0), (stem_x, 0, r)])
        d.rect(t_x0, X - lsh, tx1, X)
    reg(ord("t"), t_adv, lc_nz_draw_t)

    # u / y - square-topped cup with a full right stem (y: flat-bottomed descender hook)
    u_x0, u_x1, u_adv = lc_nz_box(386.0, LW)
    y_x0, y_x1, y_adv = lc_nz_box(380.0, LW)

    def lc_nz_cup(d: Draw, x0: float, x1: float, y0: float = 0.0) -> None:
        d.rect(x1 - lsw, 0, x1, X)
        r = min(lc_nz_r, (x1 - x0) * 0.42)
        ir = max(10.0, r - max(lsw, lsh) * 0.72)
        xm = x1 - lsw * 0.5
        lc_nz_rpoly(d, [(x0, X, 0), (x0, y0, r), (xm, y0, 0), (xm, y0 + lsh, 0), (x0 + lsw, y0 + lsh, ir),
                        (x0 + lsw, X, 0)])

    reg(ord("u"), u_adv, lambda d: lc_nz_cup(d, u_x0, u_x1))

    def lc_nz_draw_y(d: Draw) -> None:
        x0, x1 = y_x0, y_x1
        # hud/display descenders are shallower than a bar is thick: lift the cup so the hook stays open
        lc_nz_cup(d, x0, x1, 0.0 if UI else X * 0.3)
        dr = min(lro * 0.85, (x1 - x0) * 0.42, abs(D) * 0.92)
        idr = max(10.0, dr - max(lsw, lsh) * 0.72)
        lc_nz_rpoly(d, [(x1, X * 0.5, 0), (x1, D, dr), (x0 + lsw * 0.3, D, 0), (x0 + lsw * 0.3, D + lsh, 0),
                        (x1 - lsw, D + lsh, idr), (x1 - lsw, X * 0.5, 0)])
    reg(ord("y"), y_adv, lc_nz_draw_y)

    # v - straight V with a flat 2 px tip
    v_x0, v_x1, v_adv = lc_nz_box(450.0, LW * 0.96)

    def lc_nz_draw_v(d: Draw) -> None:
        mid_x = (v_x0 + v_x1) * 0.5
        bot_hw = lsw * 0.54
        d.poly([(v_x0, X), (v_x0 + lsw * 0.96, X), (mid_x + bot_hw, 0), (mid_x - bot_hw, 0)])
        d.poly([(v_x1 - lsw * 0.96, X), (v_x1, X), (mid_x + bot_hw, 0), (mid_x - bot_hw, 0)])
    reg(ord("v"), v_adv, lc_nz_draw_v)

    # w - flat-bottomed three-stem 'ш' w; ui stems are lighter than the bars, as measured
    w_x0, w_x1, w_adv = lc_nz_box(475.0, LW * 1.38)

    def lc_nz_draw_w(d: Draw) -> None:
        x0, x1 = w_x0, w_x1
        wsw = lsw * 0.74 if UI else lsw
        mid_x = (x0 + x1) * 0.5
        r = min(lro * 0.72, (x1 - x0) * 0.22, X * 0.36)
        ir = max(8.0, r - max(wsw, lsh) * 0.7)
        d.rect(mid_x - wsw * 0.5, 0, mid_x + wsw * 0.5, X)
        lc_nz_rpoly(d, [(x0, X, 0), (x0, 0, r), (x1, 0, r), (x1, X, 0), (x1 - wsw, X, 0), (x1 - wsw, lsh, ir),
                        (x0 + wsw, lsh, ir), (x0 + wsw, X, 0)])
    reg(ord("w"), w_adv, lc_nz_draw_w)

    # x - two straight diagonals
    x_x0, x_x1, x_adv = lc_nz_box(430.0, LW * 0.94)

    def lc_nz_draw_x(d: Draw) -> None:
        x0, x1, t = x_x0, x_x1, lsw * 1.15
        d.poly([(x0, X), (x0 + t, X), (x1, 0), (x1 - t, 0)])
        d.poly([(x1 - t, X), (x1, X), (x0 + t, 0), (x0, 0)])
    reg(ord("x"), x_adv, lc_nz_draw_x)

    # z - bars + diagonal
    z_x0, z_x1, z_adv = lc_nz_box(370.0, LW * 0.94)

    def lc_nz_draw_z(d: Draw) -> None:
        x0, x1 = z_x0, z_x1
        d.rect(x0, X - lsh, x1, X)
        d.rect(x0, 0, x1, lsh)
        d.poly([(x1 - lsw * 1.2, X - lsh * 0.6), (x1, X - lsh * 0.6), (x0 + lsw * 1.2, lsh * 0.6), (x0, lsh * 0.6)])
    reg(ord("z"), z_adv, lc_nz_draw_z)

    # ---- wide (24x24 pilot-name grid) lowercase: own letterforms, laid out directly in on-screen cell pixels
    # (x right / y down in the 24x24 cell; hd_fonts.cpp draws a-z at 1.14x cap scale with x stretch 1.58/1.14,
    # baseline y=19.4 and the advance box centred on x=12). Measured from the original: x-height y 5.5..19.1,
    # ascender top 0.7, descender 23.0; stems ~2.75 px, bars ~2.05 px; round bowls, pointed v, ш-style w.
    def w_lower_build() -> None:
        w_lower_kx = 720.0 / (16.4 * 1.58)        # font units per screen px, horizontal
        w_lower_ky = 720.0 / (16.4 * 1.14)        # font units per screen px, vertical
        w_lower_adv = 24.0 * w_lower_kx           # advance = cell width, so x px maps 1:1 into the cell
        T, B, A, DS = 5.65, 19.1, 0.7, 23.0  # x-height top, baseline, ascender top, descender bottom
        SV, SHB = 2.75, 2.05  # stem / bar weight (screen px)

        def w_lower_pt(x: float, y: float) -> tuple[float, float]:
            return x * w_lower_kx, (19.4 - y) * w_lower_ky

        def w_lower_rp(d: Draw, pts: list[tuple], hole: bool = False) -> None:
            """Closed outline in cell px; vertex (x, y, r) rounds that corner, r = px or (to prev, to next)."""
            n, seq = len(pts), []
            for i, (x, y, r) in enumerate(pts):
                ra, rb = r if isinstance(r, tuple) else (r, r)
                if ra <= 0.01:
                    seq.append(("L", (x, y)))
                    continue
                px, py, _ = pts[i - 1]
                nx, ny, _ = pts[(i + 1) % n]
                lp, ln = math.hypot(px - x, py - y), math.hypot(nx - x, ny - y)
                a = (x + (px - x) / lp * ra, y + (py - y) / lp * ra)
                b = (x + (nx - x) / ln * rb, y + (ny - y) / ln * rb)
                k = 0.56  # near-circular corners: the original bowls are round, not squircle
                seq.append(("L", a))
                seq.append(("C", (a[0] + (x - a[0]) * k, a[1] + (y - a[1]) * k), (b[0] + (x - b[0]) * k, b[1] + (y - b[1]) * k), b))
            rd = lambda q: tuple(round(v) for v in w_lower_pt(*q))
            p = d.pen
            p.expect_hole = hole
            p.moveTo(rd(seq[0][-1]))
            for op in seq[1:]:
                if op[0] == "L":
                    p.lineTo(rd(op[1]))
                else:
                    p.curveTo(rd(op[1]), rd(op[2]), rd(op[3]))
            if seq[0][0] == "C":
                p.lineTo(rd(seq[0][1]))
            p.closePath()
            p.expect_hole = False

        def w_lower_rect(d: Draw, x0: float, y0: float, x1: float, y1: float) -> None:
            w_lower_rp(d, [(x0, y0, 0), (x1, y0, 0), (x1, y1, 0), (x0, y1, 0)])

        def w_lower_oval(d: Draw, x0: float, y0: float, x1: float, y1: float, hole: bool = False) -> None:
            rx, ry = (x1 - x0) * 0.5, (y1 - y0) * 0.5
            w_lower_rp(d, [(x0, y0, (rx, ry)), (x1, y0, (ry, rx)), (x1, y1, (rx, ry)), (x0, y1, (ry, rx))], hole)

        def w_lower_bowl(d: Draw, xs: float, xe: float, y0: float, y1: float, rx: float, ry: float,
                         sv: float = SV) -> None:
            """D-shaped bowl: flat on the xs side (where a stem goes), round (rx, ry) on the xe side."""
            s = 1.0 if xe > xs else -1.0
            w_lower_rp(d, [(xs, y0, 0), (xe, y0, (rx, ry)), (xe, y1, (ry, rx)), (xs, y1, 0)])
            ix = xe - s * sv
            w_lower_rp(d, [(xs, y0 + SHB, 0), (ix, y0 + SHB, (rx - sv * 0.75, ry - SHB * 0.75)),
                           (ix, y1 - SHB, (ry - SHB * 0.75, rx - sv * 0.75)), (xs, y1 - SHB, 0)], hole=True)

        def w_lower_c(d: Draw, x0: float, x1: float, bar: bool) -> None:
            rx, ry = 6.3, (B - T) * 0.5
            w_lower_rp(d, [(x1, T, 0), (x0, T, (rx, ry)), (x0, B, (ry, rx)), (x1, B, 0), (x1, B - SHB, 0),
                           (x0 + 3.0, B - SHB, (ry - SHB, rx - 3.0)), (x0 + 3.0, T + SHB, (rx - 3.0, ry - SHB)),
                           (x1, T + SHB, 0)])
            if bar:
                w_lower_rect(d, x0 + 1.0, 11.2, x1 - 0.2, 13.25)

        def w_lower_arch(d: Draw, x0: float, x1: float, top: float, ybot: float, r: float = 3.4) -> None:
            """n/h/r shoulder: bar along the x-height from x0 rounding down into a right leg ending at ybot."""
            w_lower_rp(d, [(x0, T, 0), (x1, T, r), (x1, ybot, 0), (x1 - SV, ybot, 0), (x1 - SV, T + SHB, 0.9),
                           (x0, T + SHB, 0)])
            w_lower_rect(d, x0, top, x0 + SV, B)

        def w_lower_cup(d: Draw, x0: float, x1: float, ybot: float, r: float = 3.4) -> None:
            """u/y cup: left stem rounding into a bottom bar, right stem straight down to ybot."""
            w_lower_rp(d, [(x0, T, 0), (x0, B, r), (x1 - SV, B, 0), (x1 - SV, B - SHB, 0),
                           (x0 + SV, B - SHB, 0.9), (x0 + SV, T, 0)])
            w_lower_rect(d, x1 - SV, T, x1, ybot)

        def w_lower_tail(d: Draw, x0: float, x1: float, y_top: float) -> None:
            """g/j/y descender: stem x1-SV..x1 from y_top hooking left into a bar ending at x0."""
            w_lower_rp(d, [(x1 - SV, y_top, 0), (x1, y_top, 0), (x1, DS + 0.25, 3.2), (x0, DS + 0.25, 0),
                           (x0, DS + 0.25 - 2.15, 0), (x1 - SV, DS + 0.25 - 2.15, 0.8)])

        def w_lower_dot(d: Draw, x0: float, x1: float) -> None:
            w_lower_rect(d, x0, A, x1, 3.35)

        w_lower_fns: dict[str, Callable[[Draw], None]] = {
            "a": lambda d: (w_lower_rp(d, [(5.2, T, 0), (18.9, T, 3.4), (18.9, B, 0), (18.9 - SV, B, 0),
                                           (18.9 - SV, T + SHB, 0.9), (5.2, T + SHB, 0)]),
                            w_lower_bowl(d, 17.0, 4.5, 11.2, B, 3.4, 3.0, sv=2.75)),
            "b": lambda d: (w_lower_rect(d, 5.5, A, 8.3, B), w_lower_bowl(d, 6.5, 19.9, T, B, 5.6, 6.2, sv=3.0)),
            "c": lambda d: w_lower_c(d, 4.5, 17.4, False),
            "d": lambda d: (w_lower_rect(d, 15.0, A, 18.0, B), w_lower_bowl(d, 17.0, 3.5, T, B, 5.6, 6.2, sv=3.1)),
            "e": lambda d: w_lower_c(d, 4.5, 17.3, True),
            "f": lambda d: (w_lower_rp(d, [(9.4, B, 0), (9.4, A, 2.9), (17.5, A, 0), (17.5, A + SHB, 0),
                                           (9.4 + SV, A + SHB, 0.7), (9.4 + SV, B, 0)]),
                            w_lower_rect(d, 6.6, T, 17.1, T + SHB)),
            "g": lambda d: (w_lower_bowl(d, 17.5, 5.0, T, 19.0, 5.2, 6.0, sv=3.0),
                            w_lower_rect(d, 19.3 - SV, T, 19.3, 20.0), w_lower_tail(d, 6.7, 19.3, 18.0)),
            "h": lambda d: w_lower_arch(d, 5.0, 18.5, A, B),
            "i": lambda d: (w_lower_dot(d, 11.5, 11.5 + SV), w_lower_rect(d, 11.5, 5.9, 11.5 + SV, B)),
            "j": lambda d: (w_lower_dot(d, 10.9, 10.9 + SV + 0.15), w_lower_tail(d, 6.6, 13.7, 5.8)),
            "k": lambda d: (w_lower_rect(d, 5.0, A, 5.0 + SV, B),
                            w_lower_rp(d, [(6.0, 10.8, 0), (18.7, 10.8, 4.0), (18.7, B, 0), (18.7 - SV, B, 0),
                                           (18.7 - SV, 10.8 + SHB, 0.9), (6.0, 10.8 + SHB, 0)]),
                            d.poly([w_lower_pt(*q) for q in [(15.6, T), (18.5, T), (18.5, 6.3), (11.4, 11.3),
                                                             (7.6, 11.3)]])),
            "l": lambda d: w_lower_rect(d, 10.0, A, 10.0 + SV, B),
            "m": lambda d: (w_lower_rp(d, [(4.0, B, 0), (4.0, T, 0), (20.8, T, 2.8), (20.8, B, 0), (18.5, B, 0),
                                           (18.5, T + SHB, 0.8), (4.0 + 1.85, T + SHB, 0), (4.0 + 1.85, B, 0)]),
                            w_lower_rect(d, 10.75, T, 13.05, B)),
            "n": lambda d: w_lower_arch(d, 5.0, 18.2, T, B),
            "o": lambda d: (w_lower_oval(d, 4.0, T, 19.5, B), w_lower_oval(d, 7.1, T + SHB, 16.4, B - SHB, hole=True)),
            "p": lambda d: (w_lower_rect(d, 5.5, T, 5.5 + SV, DS), w_lower_bowl(d, 6.5, 19.9, T, 18.9, 5.6, 5.4, sv=3.0)),
            "q": lambda d: (w_lower_rect(d, 19.7 - SV - 0.2, T, 19.7, DS), w_lower_bowl(d, 17.5, 4.5, T, 18.9, 5.4, 5.8, sv=3.1)),
            "r": lambda d: w_lower_arch(d, 8.5, 18.1, T, 11.3, 3.0),
            "s": lambda d: w_lower_rp(d, [(18.4, T, 0), (4.5, T, 3.6), (4.5, 13.2, 3.4), (16.2, 13.2, 1.0),
                                          (16.2, B - SHB, 1.0), (4.7, B - SHB, 0), (4.7, B - 0.05, 0),
                                          (19.0, B - 0.05, 3.2), (19.0, 11.2, 3.4), (7.4, 11.2, 1.0),
                                          (7.4, T + SHB, 1.0), (18.4, T + SHB, 0)]),
            "t": lambda d: (w_lower_rp(d, [(9.8, A, 0), (9.8 + SV, A, 0), (9.8 + SV, B - SHB, 0.8), (17.3, B - SHB, 0),
                                           (17.3, B, 0), (9.8, B, 2.6)]),
                            w_lower_rect(d, 6.6, 5.3, 17.3, 5.3 + SHB)),
            "u": lambda d: w_lower_cup(d, 5.0, 18.9, B),
            "v": lambda d: d.poly([w_lower_pt(*q) for q in [(3.9, T), (6.9, T), (11.75, 15.9), (16.6, T), (19.6, T),
                                                             (13.25, B - 0.1), (10.25, B - 0.1)]]),
            "w": lambda d: (w_lower_rp(d, [(3.5, T, 0), (3.5, B - 0.1, 3.2), (20.9, B - 0.1, 0), (20.9, T, 0),
                                           (18.6, T, 0), (18.6, B - 0.1 - SHB, 0), (5.8, B - 0.1 - SHB, 0.9),
                                           (5.8, T, 0)]),
                            w_lower_rect(d, 11.3, T, 13.55, B - 1.0)),
            "x": lambda d: (d.poly([w_lower_pt(*q) for q in [(4.8, T), (8.1, T), (19.4, B - 0.1), (16.1, B - 0.1)]]),
                            d.poly([w_lower_pt(*q) for q in [(16.0, T), (19.3, T), (8.1, B - 0.1), (4.8, B - 0.1)]])),
            "y": lambda d: (w_lower_cup(d, 5.6, 19.0, 20.0), w_lower_tail(d, 5.6, 19.0, 18.0)),
            "z": lambda d: (w_lower_rect(d, 6.0, T, 18.7, T + SHB), w_lower_rect(d, 6.0, B - 0.1 - SHB - 0.1, 18.5, B - 0.1),
                            # diagonal runs corner to corner (x = 18.2 - 1.11 (y - 8.5) on its right edge, 3.6 px wide)
                            d.poly([w_lower_pt(*q) for q in [(15.8, 7.4), (18.7, 7.4), (18.7, 8.05), (8.8, 17.0),
                                                             (6.0, 17.0), (6.0, 16.25)]])),
        }
        for ch, fn in w_lower_fns.items():
            reg(ord(ch), w_lower_adv, fn)

    if WIDE:
        w_lower_build()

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

    # ---- Measured punctuation overrides (registered last, so they replace the generic shapes above).
    # ui: the body/dialogue cell centres the advance box, so every shape is placed as an offset from the
    # advance centre PUC (units; 1 body px = 49 u). Thin ~1.5 px strokes, ink sitting where the original's does.
    # hud / display: drawn on the original pixel grid (11x13 menu cell / 6x7 caption cell) as clean chamfered
    # polygons; `punct_g` maps grid (column, row-from-top) to font units of the H ink box.
    PUA = 600.0
    PUC = PUA * 0.5
    PGW, PGH = (11.0, 13.0) if HUD else (6.0, 7.0)

    def punct_g(d: Draw, pts: list[tuple[float, float]], hole: bool = False) -> None:
        d.poly([(SB + c * (W - 2 * SB) / PGW, H - r * H / PGH) for c, r in pts], hole=hole)

    def punct_gr(d: Draw, c0: float, r0: float, c1: float, r1: float, hole: bool = False) -> None:
        punct_g(d, [(c0, r0), (c1, r0), (c1, r1), (c0, r1)], hole=hole)

    def punct_r(d: Draw, x0: float, y0: float, x1: float, y1: float) -> None:
        d.rect(PUC + x0, y0, PUC + x1, y1)

    def punct_p(d: Draw, pts: list[tuple[float, float]]) -> None:
        d.poly([(PUC + x, y) for x, y in pts])

    def punct_chevron(d: Draw, xt: float, ym: float, xe: float, yt: float, yb: float, tx: float) -> None:
        # < / > chevron: tip at (xt, ym), arms end at x = xe, constant horizontal stroke tx.
        s = 1.0 if xe > xt else -1.0
        punct_p(d, [(xe - s * tx, yt), (xe, yt), (xt + s * tx, ym), (xe, yb), (xe - s * tx, yb), (xt, ym)])

    punct_ui: dict[str, Callable[[Draw], None]] = {
        ".": lambda d: punct_r(d, -182, 0, -90, 135),
        ",": lambda d: (punct_r(d, -182, 0, -90, 135), punct_p(d, [(-145, 20), (-90, 20), (-140, -85), (-190, -85)])),
        ":": lambda d: (punct_r(d, -55, 110, 25, 232), punct_r(d, -55, 372, 25, 497)),
        ";": lambda d: (punct_r(d, -55, 372, 25, 497), punct_r(d, -55, 115, 25, 232),
                        punct_p(d, [(-55, 120), (25, 120), (-15, -5), (-80, -5)])),
        "!": lambda d: (punct_r(d, -50, 190, 50, 720), punct_r(d, -50, 0, 50, 135)),
        '"': lambda d: (punct_r(d, -172, 470, -104, 740), punct_r(d, -62, 470, 6, 740)),
        "'": lambda d: punct_p(d, [(-188, 728), (-92, 728), (-118, 530), (-162, 530)]),
        "`": lambda d: punct_p(d, [(-178, 728), (-104, 728), (-38, 588), (-112, 588)]),
        "-": lambda d: punct_r(d, -105, 210, 128, 335),
        "_": lambda d: punct_r(d, -172, -172, 172, -76),
        "+": lambda d: (punct_r(d, -222, 252, 186, 350), punct_r(d, -48, 10, 18, 592)),
        "=": lambda d: (punct_r(d, -222, 350, 186, 448), punct_r(d, -222, 152, 186, 250)),
        "|": lambda d: punct_r(d, -45, -168, 33, 756),
        "/": lambda d: punct_p(d, [(-160, -72), (-100, -72), (135, 715), (75, 715)]),
        "\\": lambda d: punct_p(d, [(-125, 710), (-63, 710), (160, -76), (98, -76)]),
        "<": lambda d: punct_chevron(d, -236, 300, 188, 562, 38, 140),
        ">": lambda d: punct_chevron(d, 238, 300, -184, 562, 38, 140),
        "[": lambda d: (punct_r(d, -72, -118, 8, 720), punct_r(d, -72, 604, 102, 720), punct_r(d, -72, -118, 102, -2)),
        "]": lambda d: (punct_r(d, 20, -118, 100, 720), punct_r(d, -74, 604, 100, 720), punct_r(d, -74, -118, 100, -2)),
    }

    def punct_ui_paren(d: Draw, s: float) -> None:
        # s=+1: '(' (bow on the left, sitting right of centre like the original); s=-1: ')'.
        cx, rx, a = (230.0, 158.0, 62.0) if s > 0 else (-215.0, 165.0, 64.0)
        a0, a1 = (180.0 - a, 180.0 + a) if s > 0 else (-a, a)
        d.arc_stroke(PUC + cx, 301, rx, 448, a0, a1, 82, 70, steps=28)
    punct_ui["("] = lambda d: punct_ui_paren(d, 1.0)
    punct_ui[")"] = lambda d: punct_ui_paren(d, -1.0)

    def punct_ui_brace(d: Draw, s: float) -> None:
        # s=+1: '{', s=-1: '}' (mirror): stem, rounded hooks top and bottom, pointed nub at mid height.
        def xs(a: float, b: float) -> tuple[float, float]:
            return min(PUC + s * a, PUC + s * b), max(PUC + s * a, PUC + s * b)
        x0, x1 = xs(-32, 52)
        d.rect(x0, -100, x1, 626)
        h0, h1 = xs(-32, 128)
        d.rrect(h0, 616, h1, 716, 90, tl=s > 0, tr=s < 0, br=False, bl=False)
        d.rrect(h0, -190, h1, -90, 90, bl=s > 0, br=s < 0, tl=False, tr=False)
        d.poly([(PUC + s * -22, 360), (PUC + s * -148, 278), (PUC + s * -22, 196)])
    punct_ui["{"] = lambda d: punct_ui_brace(d, 1.0)
    punct_ui["}"] = lambda d: punct_ui_brace(d, -1.0)

    def punct_ui_hash(d: Draw) -> None:
        punct_p(d, [(-32, 705), (47, 705), (-115, 12), (-194, 12)])
        punct_p(d, [(125, 705), (204, 705), (42, 12), (-37, 12)])
        punct_r(d, -194, 408, 243, 506)
        punct_r(d, -223, 205, 189, 302)
    punct_ui["#"] = punct_ui_hash

    def punct_ui_dollar(d: Draw) -> None:
        # S body with a thin through-stroke; registered on the S advance (W) so the S stays centred.
        draw_S(d)
        d.rect(W * 0.5 - 46, -60, W * 0.5, 770)

    def punct_ui_pct(d: Draw) -> None:
        punct_p(d, [(-150, 12), (-88, 12), (78, 718), (16, 718)])
        d.ring_rrect(PUC - 278, 380, PUC - 72, 718, 62, 60, 90, 30)
        d.ring_rrect(PUC + 44, 12, PUC + 232, 400, 62, 60, 90, 30)
    punct_ui["%"] = punct_ui_pct

    def punct_ui_amp(d: Draw) -> None:
        d.rrect(PUC - 243, 612, PUC + 66, 720, 110, tl=True, tr=False, br=False, bl=False)
        d.rrect(PUC - 243, 400, PUC - 145, 720, 110, tl=True, tr=False, br=False, bl=False)
        punct_r(d, -205, 320, -68, 432)
        d.rrect(PUC - 243, 20, PUC - 145, 336, 110, bl=True, tl=False, tr=False, br=False)
        d.rrect(PUC - 243, 20, PUC + 150, 132, 110, bl=True, br=True, tl=False, tr=False)
        punct_r(d, 0, 320, 252, 432)
        punct_p(d, [(80, 330), (192, 330), (150, 60), (36, 60)])
    punct_ui["&"] = punct_ui_amp

    def punct_ui_quest(d: Draw) -> None:
        d.rrect(PUC - 193, 610, PUC + 242, 720, 120, tr=True, tl=False, br=False, bl=False)
        d.rrect(PUC + 140, 330, PUC + 242, 720, 120, tr=True, br=True, tl=False, bl=False)
        d.rrect(PUC - 145, 330, PUC + 242, 450, 100, tl=True, br=True, tr=False, bl=False)
        punct_r(d, -145, 195, -47, 440)
        punct_r(d, -145, 8, -47, 140)
    punct_ui["?"] = punct_ui_quest

    def punct_ui_star(d: Draw) -> None:
        cx, cy = PUC - 22, 325.0
        d.rect(cx - 28, cy - 248, cx + 28, cy + 248)
        d.diag_bar(cx - 160, cy - 158, cx + 160, cy + 158, 62, flat_y=False)
        d.diag_bar(cx - 160, cy + 158, cx + 160, cy - 158, 62, flat_y=False)
        d.poly([(cx - 85, cy), (cx - 42, cy + 74), (cx + 42, cy + 74), (cx + 85, cy), (cx + 42, cy - 74), (cx - 42, cy - 74)])
    punct_ui["*"] = punct_ui_star

    def punct_ui_caret(d: Draw) -> None:
        xa, ya, xl, xr, yb, tx = 10.0, 712.0, -182.0, 200.0, 438.0, 92.0
        yi = ya - tx * (ya - yb) / (xa - xl)  # inner apex: left inner edge meets the centre line
        punct_p(d, [(xl, yb), (xl + tx, yb), (xa, yi), (xr - tx, yb), (xr, yb), (xa, ya)])
    punct_ui["^"] = punct_ui_caret

    def punct_ui_tilde(d: Draw) -> None:
        pts = [(-178, 500), (-172, 600), (-118, 636), (-62, 618), (36, 530), (96, 508), (148, 532), (158, 640)]
        d.polyline_stroke([(PUC + x, y) for x, y in pts], 80)
    punct_ui["~"] = punct_ui_tilde

    def punct_ui_at(d: Draw) -> None:
        d.ring_rrect(PUC - 285, -140, PUC + 234, 716, 56, 56, 230, 180)
        d.ring_rrect(PUC - 172, 50, PUC + 70, 470, 56, 56, 115, 60)
        d.rect(PUC + 70 - 56, 50, PUC + 120, 106)
    punct_ui["@"] = punct_ui_at

    # hud (11x13 grid) / display (6x7 grid): the punctuation present in the menu atlas and HUD alphabet.
    if HUD:
        punct_grid: dict[str, Callable[[Draw], None]] = {
            "?": lambda d: (punct_g(d, [(0, 0), (9, 0), (11, 2), (11, 6), (9, 8), (6, 8), (6, 9), (3, 9), (3, 5),
                                        (8, 5), (8, 4), (7, 3), (0, 3)]), punct_gr(d, 3, 10, 6, 13)),
            "!": lambda d: (punct_gr(d, 4, 0, 7, 9), punct_gr(d, 4, 10, 7, 13)),
            "/": lambda d: punct_g(d, [(8, 0.5), (11, 0.5), (11, 1.5), (3, 12.5), (0, 12.5), (0, 11.5)]),
            "%": lambda d: (punct_g(d, [(9, 1), (11, 1), (11, 3), (2, 12), (0, 12), (0, 10)]),
                            punct_g(d, [(1, 0), (4, 0), (5, 1), (5, 4), (4, 5), (1, 5), (0, 4), (0, 1)]),
                            punct_gr(d, 2, 2, 3, 3, hole=True),
                            punct_g(d, [(7, 7), (10, 7), (11, 8), (11, 11), (10, 12), (7, 12), (6, 11), (6, 8)]),
                            punct_gr(d, 8, 9, 9, 10, hole=True)),
            "_": lambda d: punct_gr(d, 1, 10, 10, 13),
            "+": lambda d: (punct_gr(d, 1, 5, 10, 8), punct_gr(d, 4, 2, 7, 11)),
            "-": lambda d: punct_gr(d, 1, 5, 10, 8),
            "&": lambda d: punct_g(d, [(1.5, 0), (7, 0), (7, 3), (3, 3), (3, 5), (5, 5), (5, 8), (3.5, 8), (3.5, 10),
                                       (6.5, 10), (6.5, 8), (6, 8), (6, 5), (11, 5), (11, 8), (10, 8), (10, 11),
                                       (8, 13), (2, 13), (0, 11), (0, 8), (1.5, 6.5), (0, 5), (0, 1.5)]),
            ":": lambda d: (punct_gr(d, 5, 3, 7, 5), punct_gr(d, 5, 8, 7, 10)),
            "'": lambda d: punct_g(d, [(2, 0), (4, 0), (4, 1), (2, 3), (1, 3), (1, 2)]),
            ".": lambda d: punct_gr(d, 1, 10, 4, 13),
            ",": lambda d: punct_g(d, [(1, 10), (4, 10), (4, 12), (3, 13), (1, 13)]),
        }
    else:
        punct_grid = {
            "?": lambda d: (punct_g(d, [(0, 0), (5, 0), (6, 1), (6, 3), (5, 4), (4, 4), (4, 5), (2, 5), (2, 3),
                                        (4, 3), (4, 1), (0, 1)]), punct_gr(d, 2, 6, 4, 7)),
            "!": lambda d: (punct_gr(d, 2, 0, 4, 5), punct_gr(d, 2, 6, 4, 7)),
            "/": lambda d: punct_g(d, [(5, 1), (6, 1), (6, 2), (1, 7), (0, 7), (0, 6)]),
            "%": lambda d: (punct_g(d, [(5, 1), (6, 1), (6, 2), (1, 7), (0, 7), (0, 6)]),
                            punct_gr(d, 0, 1, 2, 3), punct_gr(d, 4, 5, 6, 7)),
            "_": lambda d: punct_gr(d, 0, 6, 6, 7),
            "+": lambda d: (punct_gr(d, 0, 4, 6, 5), punct_gr(d, 2, 2, 4, 7)),
            "-": lambda d: punct_gr(d, 0, 4, 6, 5),
            "&": lambda d: (punct_g(d, [(1, 0), (4, 0), (4, 1), (2, 1), (2, 3), (6, 3), (6, 4), (5, 4), (5, 6), (4, 7),
                                        (1, 7), (0, 6), (0, 4), (1, 3), (0, 3), (0, 1)]),
                            punct_gr(d, 2, 4, 3, 6, hole=True)),
            ":": lambda d: (punct_gr(d, 2, 1, 4, 3), punct_gr(d, 2, 4, 4, 6)),
            "'": lambda d: punct_gr(d, 0, 1, 2, 3),
            '"': lambda d: punct_g(d, [(1, 1), (2, 1), (1, 3), (0, 3)]),
            ".": lambda d: punct_gr(d, 0, 5, 2, 7),
            ",": lambda d: punct_g(d, [(0, 5), (2, 5), (3, 6), (3, 7), (1, 7), (0, 6)]),
        }
    if UI:
        for ch, fn in punct_ui.items():
            reg(ord(ch), PUA, fn)
        reg(ord("$"), W, punct_ui_dollar)
    else:
        for ch, fn in punct_grid.items():
            reg(ord(ch), W, fn)

    # ============================================================== SPECIAL AC2 SYMBOLS

    # Menu-symbol pixel grid (hud & display): the menu 12x16 font's 11x13 px ink box, x = column, y = row
    # from the cap top. Display (6x7 captions) maps the same grid proportionally onto its own ink box.
    def menu_symbols_gx(px: float) -> float:
        return SB + px * (W - 2 * SB) / 11.0

    def menu_symbols_gy(row: float) -> float:
        return H - row * H / 13.0

    def menu_symbols_rect(d: Draw, c0: float, r0: float, c1: float, r1: float) -> None:
        d.rect(menu_symbols_gx(c0), menu_symbols_gy(r1), menu_symbols_gx(c1), menu_symbols_gy(r0))

    def menu_symbols_poly(d: Draw, pts: list[tuple[float, float]], hole: bool = False) -> None:
        d.poly([(menu_symbols_gx(x), menu_symbols_gy(y)) for x, y in pts], hole=hole)

    def menu_symbols_ring(d: Draw, cx: float, cy: float, rx: float, ry: float, t: float, n: int = 64) -> None:
        # True elliptical ring (rrect/circle turn into diamonds at KAPPA 0).
        for k, (ax, ay) in enumerate(((rx, ry), (rx - t, ry - t))):
            menu_symbols_poly(d, [(cx + ax * math.cos(2 * math.pi * i / n), cy + ay * math.sin(2 * math.pi * i / n))
                                  for i in range(n)], hole=k == 1)

    # 7-row display grid -> 13-row menu grid (columns: 6 -> 11).
    MSX, MSY = 11.0 / 6.0, 13.0 / 7.0

    # × (U+00D7) multiply: menu 9x9 px X with 3 px flat-ended arms; display 6x5 px X with 2 px arms.
    def draw_mul(d: Draw) -> None:
        if UI:
            mw = W * 0.86
            cx, cy = mw * 0.5, H * 0.46
            arm = (mw - SB * 2.2) * 0.46
            d.diag_bar(cx - arm, cy - arm, cx + arm, cy + arm, SW * 0.92, flat_y=False)
            d.diag_bar(cx - arm, cy + arm, cx + arm, cy - arm, SW * 0.92, flat_y=False)
            return
        if DISP:
            x0, x1, y0, y1, t = 0.0, 6.0 * MSX, 2.0 * MSY, 7.0 * MSY, 2.0 * MSX
        else:
            x0, x1, y0, y1, t = 1.0, 10.0, 2.0, 11.0, 3.0
        for xa, xb in ((x0 + t / 2, x1 - t / 2), (x1 - t / 2, x0 + t / 2)):
            d.diag_bar(menu_symbols_gx(xa), menu_symbols_gy(y0), menu_symbols_gx(xb), menu_symbols_gy(y1),
                       t * (W - 2 * SB) / 11.0)
    reg(0x00D7, W * 0.86 if UI else W, draw_mul)

    # ÷ (U+00F7) divide: menu 3x3 px dots over/under a 9x3 bar; display 2x1 dots, 6x1 bar.
    def draw_div(d: Draw) -> None:
        if UI:
            dw = W * 0.86
            cx, cy = dw * 0.5, H * 0.46
            arm = (dw - SB * 2.0) * 0.5
            d.rect(cx - arm, cy - SH * 0.5, cx + arm, cy + SH * 0.5)
            dot = SW * 0.62
            d.rect(cx - dot, cy + arm * 0.55, cx + dot, cy + arm * 0.55 + dot * 1.8)
            d.rect(cx - dot, cy - arm * 0.55 - dot * 1.8, cx + dot, cy - arm * 0.55)
            return
        if DISP:
            for c0, r0, c1 in ((2, 2, 4), (0, 4, 6), (2, 6, 4)):
                menu_symbols_rect(d, c0 * MSX, r0 * MSY, c1 * MSX, (r0 + 1) * MSY)
            return
        menu_symbols_rect(d, 4, 1, 7, 4)
        menu_symbols_rect(d, 1, 5, 10, 8)
        menu_symbols_rect(d, 4, 9, 7, 12)
    reg(0x00F7, W * 0.86 if UI else W, draw_div)

    # ∞ (U+221E) infinity (HUD unlimited ammo): two '0' rings sharing their middle stem
    def draw_inf(d: Draw) -> None:
        iw2 = W * 1.18
        ix1 = iw2 - SB
        mid_x = iw2 * 0.5
        if UI:
            y0, y1 = H * 0.14, H * 0.86
            r = min(RO * 0.85, (mid_x - ux0) * 0.46, (y1 - y0) * 0.46)
            d.ring_rrect(ux0, y0, mid_x + SW * 0.45, y1, SW * 0.88, SH * 0.88, r)
            d.ring_rrect(mid_x - SW * 0.45, y0, ix1, y1, SW * 0.88, SH * 0.88, r)
            return
        sw2, sh2 = SW * 0.85, SH * 1.0
        for x0, x1 in ((ux0, mid_x + sw2 * 0.65), (mid_x - sw2 * 0.65, ix1)):
            d.rrect(x0, 0, x1, H, RO * 1.3)
            d.rrect(x0 + sw2, sh2, x1 - sw2, H - sh2, RI * 1.6, hole=True)
    reg(0x221E, W * 1.18, draw_inf)

    # Arrows ↑ ↓ ← → (U+2190..U+2193). Menu: 45-degree heads, 3 px shafts; the up/down heads are 9 px
    # wide, the left head is short (tip at col 0, back at col 5) and the right head long (back at col 7).
    aw_arr = W * 0.96 if UI else W
    acx, acy = aw_arr * 0.5, H * 0.5
    ax0, ax1 = SB, aw_arr - SB
    def draw_arrow_left(d: Draw) -> None:
        if not UI:
            menu_symbols_poly(d, [(0, 6.5), (5, 1.8), (5, 5), (11, 5), (11, 8), (5, 8), (5, 11.2)])
            return
        d.rect(ax0 + SW * 1.4, acy - SH * 0.5, ax1, acy + SH * 0.5)
        d.poly([(ax0, acy), (ax0 + (ax1 - ax0) * 0.46, H * 0.88), (ax0 + (ax1 - ax0) * 0.46, H * 0.12)])
    def draw_arrow_up(d: Draw) -> None:
        if not UI:
            menu_symbols_poly(d, [(5.5, 0.5), (10, 5), (10, 6), (7, 6), (7, 13), (4, 13), (4, 6), (1, 6), (1, 5)])
            return
        d.rect(acx - SW * 0.5, 0, acx + SW * 0.5, H - SH * 1.4)
        d.poly([(acx, H), (ax1, H * 0.52), (ax0, H * 0.52)])
    def draw_arrow_right(d: Draw) -> None:
        if not UI:
            menu_symbols_poly(d, [(11, 6.5), (7, 1.3), (7, 5), (0, 5), (0, 8), (7, 8), (7, 11.7)])
            return
        d.rect(ax0, acy - SH * 0.5, ax1 - SW * 1.4, acy + SH * 0.5)
        d.poly([(ax1, acy), (ax1 - (ax1 - ax0) * 0.46, H * 0.12), (ax1 - (ax1 - ax0) * 0.46, H * 0.88)])
    def draw_arrow_down(d: Draw) -> None:
        if not UI:
            menu_symbols_poly(d, [(4, 1), (7, 1), (7, 7.6), (10, 7.6), (10, 8.5), (5.5, 13), (1, 8.5), (1, 7.6), (4, 7.6)])
            return
        d.rect(acx - SW * 0.5, SH * 1.4, acx + SW * 0.5, H)
        d.poly([(acx, 0), (ax0, H * 0.48), (ax1, H * 0.48)])
    reg(0x2190, aw_arr, draw_arrow_left)
    reg(0x2191, aw_arr, draw_arrow_up)
    reg(0x2192, aw_arr, draw_arrow_right)
    reg(0x2193, aw_arr, draw_arrow_down)

    # Geometric PlayStation / menu shapes ○ (U+25CB), △ (U+25B3), □ (U+25A1).
    # Menu: 11x12 px outlines on rows 1..13, 2-2.4 px strokes; ○ is a true round ring.
    def draw_ps_circle(d: Draw) -> None:
        if not UI:
            menu_symbols_ring(d, 5.5, 7.0, 5.5, 6.0, 2.4)
            return
        cx, cy = W * 0.5, H * 0.5
        ro = min(W - SB * 2, H) * 0.5
        ri = max(12.0, ro - SW * 0.92)
        d.circle(cx, cy, ro, hole=False)
        d.circle(cx, cy, ri, hole=True)
    reg(0x25CB, W, draw_ps_circle)

    def draw_ps_tri(d: Draw) -> None:
        if not UI:
            # Outer: 1 px flat apex on row 1, base 0..11 on row 13; open 6 px counter over a 2-row base.
            menu_symbols_poly(d, [(4.9, 1.0), (6.1, 1.0), (11, 13), (0, 13)])
            menu_symbols_poly(d, [(5.5, 4.8), (8.5, 11), (2.5, 11)], hole=True)
            return
        cx = W * 0.5
        d.poly([(cx, H), (ux1, 0), (ux0, 0)], hole=False)
        ins = SW * 1.15
        d.poly([(cx, H - ins * 1.75), (ux1 - ins * 1.3, ins * 0.85), (ux0 + ins * 1.3, ins * 0.85)], hole=True)
    reg(0x25B3, W, draw_ps_tri)

    def draw_ps_sq(d: Draw) -> None:
        if not UI:
            for c0, r0, c1, r1 in ((0, 1, 11, 3), (0, 11, 11, 13), (0, 1, 2, 13), (9, 1, 11, 13)):
                menu_symbols_rect(d, c0, r0, c1, r1)
            return
        d.rect(ux0, 0, ux1, H, hole=False)
        d.rect(ux0 + SW * 0.92, SH * 0.92, ux1 - SW * 0.92, H - SH * 0.92, hole=True)
    reg(0x25A1, W, draw_ps_sq)

    # ============================================================== ROMAN NUMERALS Ⅰ..Ⅹ (U+2160..U+2169)
    # Used in AC2 Pilot Name (ui face, 24x24 full-width cells) and the menu atlas (Ⅱ, hud face).

    # ui: the pilot-name serif numerals, laid out in full-width cell pixels (24 px cell, cap top y=3.0,
    # baseline y=19.4; DrawBodyGlyph stretches ui x by 1.58). Each I has 2 px slab serifs and a 2.5 px
    # stem; V/X legs are 2.5 px (horizontal) diagonals with a slab serif per leg; neighbours share slabs.
    FWX, FWY = 720.0 / 16.4 / 1.58, 720.0 / 16.4
    MS_TOP0, MS_TOP1, MS_BOT0, MS_BOT1, MS_T = 3.3, 5.3, 17.1, 19.1, 2.5
    MS_ROMAN = {
        # slabs: (x0, x1, top?) | stems: x0 | legs: (x at y=5.3, x at y_end, y_end)
        0x2160: ([(9, 15, 1), (9, 15, 0)], [10.5], []),
        0x2161: ([(6, 18, 1), (6, 18, 0)], [7.5, 13.5], []),
        0x2162: ([(3, 21, 1), (3, 21, 0)], [5, 10.5, 16], []),
        0x2163: ([(2, 12.5, 1), (15.4, 22.6, 1), (2, 8.5, 0)], [3.5], [(8.7, 13.3, 19.2), (19.0, 13.3, 19.2)]),
        0x2164: ([(3.5, 10, 1), (13.5, 20.5, 1)], [], [(6.8, 11.9, 19.2), (17.0, 11.9, 19.2)]),
        0x2165: ([(1.4, 7.6, 1), (10.4, 22, 1), (15.3, 22, 0)], [17.5], [(3.8, 8.5, 19.2), (13.2, 8.5, 19.2)]),
        0x2166: ([(1, 7, 1), (8.4, 22.6, 1), (12, 22.3, 0)], [14, 18], [(2.7, 7.4, 19.2), (11.3, 7.4, 19.2)]),
        0x2167: ([(1.2, 6, 1), (7.4, 22.6, 1), (10, 22.6, 0)], [11.8, 15.4, 19], [(2.5, 6.0, 19.2), (9.3, 6.0, 19.2)]),
        0x2168: ([(2, 13, 1), (15.4, 22, 1), (2, 12.5, 0), (13.5, 21.5, 0)], [3.5],
                 [(8.4, 17.7, 17.1), (18.1, 7.4, 17.1)]),
        0x2169: ([(3.5, 10, 1), (13.5, 20.5, 1), (2.5, 10, 0), (12, 19, 0)], [],
                 [(6.3, 16.8, 17.1), (16.4, 5.8, 17.1)]),
    }

    def menu_symbols_roman_ui(d: Draw, cp: int) -> None:
        slabs, stems, legs = MS_ROMAN[cp]
        fx = lambda x: x * FWX
        fy = lambda y: (19.4 - y) * FWY
        for x0, x1, top in slabs:
            y0, y1 = (MS_TOP0, MS_TOP1) if top else (MS_BOT0, MS_BOT1)
            d.rect(fx(x0), fy(y1), fx(x1), fy(y0))
        for x0 in stems:
            d.rect(fx(x0), fy(MS_BOT0 + 0.5), fx(x0 + MS_T), fy(MS_TOP1 - 0.5))
        for xa, xb, yb in legs:
            # Start inside the top slab so the flat end is hidden; V legs end at the apex, X legs in the bottom slab.
            ys = MS_TOP1 - 0.6
            xs = xa + (xb - xa) * (ys - MS_TOP1) / (yb - MS_TOP1)
            if yb < MS_BOT1:  # X leg: end just inside the bottom slab
                xb, yb = xa + (xb - xa) * (MS_BOT0 + 0.6 - MS_TOP1) / (yb - MS_TOP1), MS_BOT0 + 0.6
            d.diag_bar(fx(xs), fy(ys), fx(xb), fy(yb), MS_T * FWX)

    # hud / display: square menu numerals filling the 11x13 grid (menu Ⅱ: 3-row slabs, 3 px stems).
    def menu_symbols_roman_bars(d: Draw, count: int) -> None:
        x0, x1 = (3, 8) if count == 1 else (0, 11)
        menu_symbols_rect(d, x0, 0, x1, 3)
        menu_symbols_rect(d, x0, 10, x1, 13)
        stems = {1: [(4, 7)], 2: [(1, 4), (7, 10)], 3: [(0.5, 2.8), (4.35, 6.65), (8.2, 10.5)]}[count]
        for c0, c1 in stems:
            menu_symbols_rect(d, c0, 2.5, c1, 10.5)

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

    for k, (txt, wf) in enumerate([("I", 0.64), ("II", 0.84), ("III", 1.04), ("IV", 1.05), ("V", 0.94),
                                   ("VI", 1.05), ("VII", 1.18), ("VIII", 1.28), ("IX", 1.05), ("X", 0.94)]):
        cp = 0x2160 + k
        if UI:
            reg(cp, 24 * FWX, lambda d, cp=cp: menu_symbols_roman_ui(d, cp))
        elif k < 3:
            reg(cp, W, lambda d, n=k + 1: menu_symbols_roman_bars(d, n))
        else:
            reg(cp, W * wf, lambda d, t=txt, a=W * wf: draw_roman_combo(d, t, a))

    if WIDE:
        # Pilot-name numerals re-measured for the wide face: slab serifs (x0, x1, top?), stems by centre,
        # legs as centrelines (x at the top slab, x at y_end, y_end), stem/leg width t (cell px).
        w_digits_roman_tab = {
            0x2160: ([(9.3, 14.7, 1), (9.5, 14.5, 0)], [11.7], [], 2.5),
            0x2161: ([(6.2, 17.8, 1), (6.2, 17.8, 0)], [8.7, 14.7], [], 2.5),
            0x2162: ([(3.3, 20.7, 1), (3.3, 20.7, 0)], [6.3, 11.7, 17.3], [], 2.5),
            0x2163: ([(2.2, 13.4, 1), (15.55, 22.45, 1), (2.45, 8.15, 0)], [4.7],
                     [(9.4, 14.45, 19.2), (19.4, 14.45, 19.2)], 2.4),
            0x2164: ([(3.7, 9.8, 1), (13.7, 20.3, 1)], [], [(6.8, 11.9, 19.2), (17.0, 11.9, 19.2)], 2.5),
            0x2165: ([(1.55, 7.45, 1), (10.6, 21.8, 1), (15.85, 21.55, 0)], [18.7],
                     [(4.3, 9.1, 19.2), (13.9, 9.1, 19.2)], 2.4),
            0x2166: ([(1.1, 6.9, 1), (8.55, 22.45, 1), (12.7, 21.9, 0)], [15.3, 19.3],
                     [(3.65, 7.8, 19.2), (11.85, 7.8, 19.2)], 2.3),
            0x2167: ([(1.25, 5.75, 1), (7.75, 22.65, 1), (10.5, 22.5, 0)], [13.0, 16.5, 20.0],
                     [(3.2, 6.55, 19.2), (9.9, 6.55, 19.2)], 2.0),
            0x2168: ([(2.2, 12.8, 1), (15.55, 21.85, 1), (2.65, 11.95, 0), (15.85, 22.15, 0)], [4.7],
                     [(9.2, 19.1, 17.1), (19.0, 8.9, 17.1)], 2.5),
            0x2169: ([(3.55, 9.85, 1), (13.55, 20.45, 1), (2.85, 9.55, 0), (14.45, 20.55, 0)], [],
                     [(6.7, 17.3, 17.1), (16.75, 6.4, 17.1)], 2.5),
        }

        def w_digits_roman(d: Draw, cp: int) -> None:
            slabs, stems, legs, t = w_digits_roman_tab[cp]
            for x0, x1, top in slabs:
                y0, y1, ext = (MS_TOP0, MS_TOP1, 0.2) if top else (MS_BOT0 + 0.25, MS_BOT1, 0.4)
                w_digits_rect(d, x0 - ext, y0, x1 + ext, y1)
            for cx in stems:
                w_digits_rect(d, cx - t * 0.5, MS_TOP1 - 0.5, cx + t * 0.5, MS_BOT0 + 0.5)
            for xa, xb, yb in legs:
                # Start inside the top slab so the flat end is hidden; V legs meet at the apex, X legs end in the bottom slab.
                ys = MS_TOP1 - 0.6
                xs = xa + (xb - xa) * (ys - MS_TOP1) / (yb - MS_TOP1)
                if yb < MS_BOT1:
                    xb, yb = xa + (xb - xa) * (MS_BOT0 + 0.6 - MS_TOP1) / (yb - MS_TOP1), MS_BOT0 + 0.6
                (ux0, uy0), (ux1, uy1) = w_digits_u(xs, ys), w_digits_u(xb, yb)
                d.diag_bar(ux0, uy0, ux1, uy1, t * w_digits_fx)

        for cp in w_digits_roman_tab:
            reg(cp, w_digits_adv, lambda d, cp=cp: w_digits_roman(d, cp))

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

    # ---- Greek, ui face. In-game the ui Greek only appears in the 24x24 pilot-name grid (cap 16.4 px,
    # x stretched 1.58x, baseline y=19.4, advance box centred on x=12), where AC2 uses its own lighter
    # design: a thin upright sans for the capitals and a thin italic (math-style) lowercase, ~1.9 px
    # strokes. So the ui Greek is drawn in that cell's pixel space (x right, y down) and greek_pt maps
    # it to font units; every ui Greek glyph shares advance W so the cell mapping is exact.
    if UI:
        greek_kx = H / 16.4 / 1.58
        greek_ky = H / 16.4
        GREEK_CW = 1.9   # capital stroke, px
        GREEK_LW = 1.75  # lowercase stroke, px

        # Wide face: per-glyph fit (shift, scale about the cell centre) set by w_greek_fit.
        w_greek_st = {"dx": 0.0, "dy": 0.0, "sx": 1.0, "sy": 1.0}

        def greek_pt(x: float, y: float) -> tuple[float, float]:
            if WIDE:
                x = 12.0 + (x - 12.0) * w_greek_st["sx"] + w_greek_st["dx"]
                y = 11.2 + (y - 11.2) * w_greek_st["sy"] + w_greek_st["dy"]
            return (W * 0.5 + (x - 12.0) * greek_kx, (19.4 - y) * greek_ky)

        def greek_poly(d: Draw, pts, hole: bool = False) -> None:
            d.poly([greek_pt(x, y) for x, y in pts], hole=hole)

        def greek_box(d: Draw, x0: float, y0: float, x1: float, y1: float) -> None:
            greek_poly(d, [(x0, y0), (x1, y0), (x1, y1), (x0, y1)])

        def greek_leg(d: Draw, xt: float, yt: float, xb: float, yb: float, tw: float = 2.05) -> None:
            """Straight slanted stem with horizontal ends; (xt, yt)/(xb, yb) are the centre line ends,
            tw the horizontal thickness."""
            h = tw * 0.5
            greek_poly(d, [(xt - h, yt), (xt + h, yt), (xb + h, yb), (xb - h, yb)])

        def greek_cr(pts, closed: bool = False, n: int = 14):
            """Centripetal Catmull-Rom spline through pts, sampled into a dense centre line."""
            P = list(pts)
            if closed:
                ext = [P[-1]] + P + [P[0], P[1]]
            else:
                ext = [(2 * P[0][0] - P[1][0], 2 * P[0][1] - P[1][1])] + P + [
                    (2 * P[-1][0] - P[-2][0], 2 * P[-1][1] - P[-2][1])]
            out = []
            for i in range(1, len(ext) - 2):
                p0, p1, p2, p3 = ext[i - 1], ext[i], ext[i + 1], ext[i + 2]
                t0 = 0.0
                t1 = t0 + max(1e-4, math.dist(p0, p1) ** 0.5)
                t2 = t1 + max(1e-4, math.dist(p1, p2) ** 0.5)
                t3 = t2 + max(1e-4, math.dist(p2, p3) ** 0.5)
                for k in range(n):
                    t = t1 + (t2 - t1) * k / n
                    def lerp(a, b, ta, tb):
                        return ((tb - t) / (tb - ta) * a[0] + (t - ta) / (tb - ta) * b[0],
                                (tb - t) / (tb - ta) * a[1] + (t - ta) / (tb - ta) * b[1])
                    a1, a2, a3 = lerp(p0, p1, t0, t1), lerp(p1, p2, t1, t2), lerp(p2, p3, t2, t3)
                    b1, b2 = lerp(a1, a2, t0, t2), lerp(a2, a3, t1, t3)
                    out.append(lerp(b1, b2, t1, t2))
            if not closed:
                out.append(P[-1])
            return out

        def greek_stroke(d: Draw, pts, w: float, closed: bool = False) -> None:
            """Monoline stroke (mitred joins, butt ends) along a centre line given in cell px."""
            q = []
            for p in pts:
                if not q or math.dist(q[-1], p) > 1e-3:
                    q.append(p)
            if closed and math.dist(q[0], q[-1]) < 1e-3:
                q.pop()
            m = len(q)
            if m < 2:
                return
            def nrm(a, b):
                dx, dy = b[0] - a[0], b[1] - a[1]
                ln = math.hypot(dx, dy)
                return (-dy / ln, dx / ln)
            left, right = [], []
            for i in range(m):
                ins = nrm(q[i - 1], q[i]) if (closed or i > 0) else None
                outs = nrm(q[i], q[(i + 1) % m]) if (closed or i < m - 1) else None
                n1 = ins or outs
                n2 = outs or ins
                nx, ny = n1[0] + n2[0], n1[1] + n2[1]
                ln = math.hypot(nx, ny) or 1.0
                nx, ny = nx / ln, ny / ln
                s = w * 0.5 / max(0.35, nx * n1[0] + ny * n1[1])
                left.append((q[i][0] + nx * s, q[i][1] + ny * s))
                right.append((q[i][0] - nx * s, q[i][1] - ny * s))
            if closed:
                def area(pp):
                    return abs(sum(a[0] * b[1] - b[0] * a[1] for a, b in zip(pp, pp[1:] + pp[:1])))
                outer, inner = (left, right) if area(left) > area(right) else (right, left)
                greek_poly(d, outer)
                greek_poly(d, inner, hole=True)
            else:
                greek_poly(d, left + right[::-1])

        def greek_arc(cx, cy, rx, ry, a0, a1, p: float = 2.0, n: int = 24):
            """Superellipse arc points (angles in degrees, y down: 90 = bottom); p > 2 squarer."""
            out = []
            for k in range(n + 1):
                a = math.radians(a0 + (a1 - a0) * k / n)
                c, s = math.cos(a), math.sin(a)
                out.append((cx + rx * math.copysign(abs(c) ** (2.0 / p), c),
                            cy + ry * math.copysign(abs(s) ** (2.0 / p), s)))
            return out

        def greek_line(d: Draw, pts, w: float = GREEK_CW) -> None:
            greek_stroke(d, pts, w)

        def greek_curve(d: Draw, pts, w: float = GREEK_LW, closed: bool = False) -> None:
            greek_stroke(d, greek_cr(pts, closed=closed), w, closed=closed)

        cw = GREEK_CW
        hc = cw * 0.5

        # Capitals. Α-Κ sit on y 2.9..19.45, Λ-Ω one pixel higher on y 2.25..19.1 (as in the original).
        def greek_Alpha(d: Draw) -> None:
            greek_leg(d, 11.57, 2.9, 5.57, 19.45)
            greek_leg(d, 12.43, 2.9, 18.43, 19.45)
            greek_box(d, 8.2, 12.3, 15.8, 14.25)

        def greek_Beta(d: Draw) -> None:
            greek_line(d, [(7.0, 19.45), (7.0, 3.85)])
            greek_line(d, [(6.05, 3.85), (14.3, 3.85)] + greek_arc(14.3, 7.22, 3.25, 3.37, -90, 90, 2.6)
                       + [(6.05, 10.6)])
            greek_line(d, [(7.0, 10.6), (14.5, 10.6)] + greek_arc(14.5, 14.55, 3.55, 3.95, -90, 90, 2.6)
                       + [(6.05, 18.5)])

        def greek_Gamma(d: Draw) -> None:
            greek_line(d, [(8.0, 19.45), (8.0, 3.85), (18.9, 3.85)])

        def greek_Delta(d: Draw) -> None:
            greek_poly(d, [(11.85, 2.95), (11.95, 2.95), (19.7, 19.5), (4.1, 19.5)])
            greek_poly(d, [(11.9, 7.2), (16.6, 17.2), (7.2, 17.2)], hole=True)

        def greek_Epsilon(d: Draw) -> None:
            greek_line(d, [(17.45, 3.85), (8.0, 3.85), (8.0, 18.5), (18.5, 18.5)])
            greek_box(d, 8.0, 9.55, 15.4, 11.45)

        def greek_Zeta(d: Draw) -> None:
            greek_box(d, 6.55, 2.9, 17.95, 4.85)
            greek_box(d, 6.5, 17.5, 18.5, 19.45)
            greek_leg(d, 16.9, 4.8, 7.6, 17.55, 2.1)

        def greek_Eta(d: Draw) -> None:
            greek_line(d, [(6.5, 2.95), (6.5, 19.4)], 2.0)
            greek_line(d, [(17.5, 2.95), (17.5, 19.4)], 2.0)
            greek_box(d, 6.5, 10.05, 17.5, 11.95)

        def greek_Theta(d: Draw) -> None:
            greek_stroke(d, greek_arc(11.72, 11.05, 6.3, 7.35, 0, 360, 2.25, 72), cw, closed=True)
            greek_box(d, 8.6, 10.05, 15.4, 11.75)

        def greek_Iota(d: Draw) -> None:
            greek_line(d, [(12.0, 2.95), (12.0, 19.45)])

        def greek_Kappa(d: Draw) -> None:
            greek_line(d, [(7.0, 2.9), (7.0, 19.45)])
            greek_leg(d, 16.45, 2.9, 7.6, 12.8, 2.55)
            greek_leg(d, 11.4, 10.3, 18.4, 19.45, 2.55)

        def greek_Lambda(d: Draw) -> None:
            greek_leg(d, 11.78, 2.2, 5.45, 19.05)
            greek_leg(d, 12.08, 2.2, 18.4, 19.05)

        def greek_Mu(d: Draw) -> None:
            greek_line(d, [(4.5, 2.25), (4.5, 19.1)], 2.0)
            greek_line(d, [(19.5, 2.25), (19.5, 19.1)], 2.0)
            greek_leg(d, 5.75, 2.25, 12.0, 19.05, 2.1)
            greek_leg(d, 18.25, 2.25, 12.0, 19.05, 2.1)

        def greek_Nu(d: Draw) -> None:
            greek_line(d, [(6.0, 2.25), (6.0, 18.9)])
            greek_line(d, [(17.5, 2.25), (17.5, 19.2)], 2.0)
            greek_leg(d, 6.9, 2.25, 17.4, 19.2, 2.35)

        def greek_Xi(d: Draw) -> None:
            greek_box(d, 6.0, 2.3, 18.0, 4.1)
            greek_box(d, 7.6, 9.75, 15.9, 11.35)
            greek_box(d, 5.5, 17.05, 17.8, 18.95)

        def greek_Omicron(d: Draw) -> None:
            greek_stroke(d, greek_arc(11.7, 10.65, 6.28, 7.5, 0, 360, 2.25, 72), cw, closed=True)

        def greek_Pi(d: Draw) -> None:
            greek_box(d, 4.6, 2.25, 19.4, 4.2)
            greek_line(d, [(7.5, 4.0), (7.5, 19.05)], 2.0)
            greek_line(d, [(16.0, 4.0), (16.0, 19.05)], 2.0)

        def greek_Rho(d: Draw) -> None:
            greek_line(d, [(7.0, 19.05), (7.0, 3.25)])
            greek_line(d, [(6.05, 3.25), (14.5, 3.25)] + greek_arc(14.5, 6.62, 3.5, 3.37, -90, 90, 2.6)
                       + [(6.05, 10.0)])

        def greek_Sigma(d: Draw) -> None:
            greek_box(d, 6.6, 2.25, 17.4, 4.2)
            greek_box(d, 6.5, 16.95, 17.8, 18.95)
            greek_leg(d, 7.8, 4.15, 12.75, 10.0, 2.5)
            greek_leg(d, 12.75, 10.0, 7.65, 17.0, 2.5)

        def greek_Tau(d: Draw) -> None:
            greek_box(d, 5.55, 2.25, 18.45, 4.15)
            greek_line(d, [(12.0, 4.0), (12.0, 18.9)])

        def greek_Upsilon(d: Draw) -> None:
            greek_leg(d, 5.95, 2.25, 12.0, 12.1, 2.2)
            greek_leg(d, 18.05, 2.25, 12.0, 12.1, 2.2)
            greek_line(d, [(12.0, 11.0), (12.0, 18.9)])

        def greek_Phi(d: Draw) -> None:
            greek_line(d, [(12.0, 2.75), (12.0, 19.4)])
            greek_stroke(d, greek_arc(12.02, 10.5, 7.0, 5.2, 0, 360, 2.2, 72), cw, closed=True)

        def greek_Chi(d: Draw) -> None:
            greek_leg(d, 6.3, 2.6, 17.9, 19.3, 2.2)
            greek_leg(d, 17.6, 2.6, 6.0, 19.3, 2.2)

        def greek_Psi(d: Draw) -> None:
            greek_line(d, [(12.0, 2.75), (12.0, 19.4)])
            greek_curve(d, [(5.6, 2.75), (6.0, 6.0), (6.6, 9.0), (8.3, 11.2), (12.0, 12.1),
                            (15.7, 11.2), (17.4, 9.0), (18.0, 6.0), (18.4, 2.75)], cw)

        def greek_Omega(d: Draw) -> None:
            greek_curve(d, [(9.53, 17.6), (9.53, 15.4), (8.6, 13.6), (6.4, 12.0), (5.45, 9.5), (6.3, 6.0),
                            (8.5, 4.0), (12.0, 3.45), (15.5, 4.0), (17.8, 6.0), (18.55, 9.5), (17.6, 12.0),
                            (15.4, 13.6), (13.97, 15.4), (13.97, 17.6)], cw)
            greek_box(d, 5.6, 17.15, 10.5, 19.1)
            greek_box(d, 13.0, 17.15, 18.4, 19.1)

        # Lowercase: thin italic, x-height y 6.6..18.6, ascender ~1.8, descender ~21.3.
        def greek_alpha(d: Draw) -> None:
            greek_curve(d, [(14.3, 15.6), (14.3, 10.0), (12.6, 7.5), (9.6, 7.6), (7.2, 9.6), (6.4, 12.6),
                            (6.9, 15.8), (9.2, 17.6), (12.0, 16.8), (14.0, 14.6)])
            greek_curve(d, [(18.8, 6.9), (16.9, 10.2), (15.0, 13.5), (14.6, 16.4), (16.0, 17.6), (17.6, 16.5)])

        def greek_beta(d: Draw) -> None:
            greek_curve(d, [(4.9, 21.4), (6.3, 16.5), (8.1, 10.5), (9.3, 5.6), (11.0, 3.4), (13.6, 2.9),
                            (16.0, 4.2), (16.4, 6.5), (15.0, 8.5), (12.3, 9.6), (8.8, 9.7)])
            greek_curve(d, [(8.8, 9.7), (12.5, 10.1), (15.0, 11.6), (15.6, 13.9), (14.7, 16.4), (12.0, 17.6),
                            (8.6, 17.4), (6.6, 16.4)])

        def greek_gamma(d: Draw) -> None:
            greek_curve(d, [(6.9, 9.3), (7.6, 7.7), (9.4, 7.4), (10.8, 9.5), (11.2, 12.5), (10.5, 16.5),
                            (9.7, 19.5), (9.5, 21.1)])
            greek_curve(d, [(18.3, 7.0), (15.5, 9.2), (12.6, 12.0), (11.0, 14.5)])

        def greek_delta(d: Draw) -> None:
            greek_stroke(d, greek_arc(11.2, 13.0, 4.7, 4.65, 0, 360, 2.0, 60), GREEK_LW, closed=True)
            greek_curve(d, [(17.8, 6.0), (17.1, 3.6), (14.3, 2.2), (11.6, 2.5), (11.0, 4.2), (12.4, 6.4),
                            (13.8, 8.6)])

        def greek_epsilon(d: Draw) -> None:
            greek_curve(d, [(16.5, 8.0), (13.5, 7.25), (10.0, 7.45), (8.3, 8.8), (8.6, 10.4), (10.5, 11.3),
                            (13.7, 11.3)])
            greek_curve(d, [(10.5, 11.3), (8.0, 12.3), (6.9, 14.4), (7.6, 16.6), (10.5, 17.6), (13.5, 17.4),
                            (15.4, 16.5)])

        def greek_zeta(d: Draw) -> None:
            greek_curve(d, [(12.9, 1.7), (11.3, 3.3), (11.1, 5.4), (12.4, 6.5), (14.5, 6.3), (16.5, 6.2),
                            (18.2, 5.8)])
            greek_curve(d, [(11.8, 6.6), (9.0, 9.4), (6.8, 12.0), (6.0, 14.5), (7.0, 16.5), (10.0, 17.4),
                            (13.8, 18.2), (14.5, 19.6), (13.2, 20.6), (9.6, 20.8)])

        def greek_eta(d: Draw) -> None:
            greek_curve(d, [(6.9, 9.4), (7.6, 7.8), (9.0, 7.3), (10.0, 8.5), (9.9, 11.0), (8.9, 15.0),
                            (7.6, 18.6)])
            greek_curve(d, [(10.1, 10.0), (12.0, 7.8), (14.5, 7.2), (16.6, 8.0), (17.0, 10.0), (16.2, 13.0),
                            (15.0, 17.0), (14.0, 21.3)])

        def greek_theta(d: Draw) -> None:
            greek_curve(d, [(13.5, 2.9), (16.4, 4.4), (16.6, 8.5), (16.0, 13.0), (13.5, 16.8), (10.0, 17.7),
                            (7.2, 16.0), (7.0, 12.0), (7.8, 7.5), (10.0, 3.8)], closed=True)
            greek_line(d, [(7.2, 10.0), (16.7, 10.0)], 1.8)

        def greek_iota(d: Draw) -> None:
            greek_curve(d, [(12.2, 7.1), (11.4, 9.8), (10.0, 14.5), (9.8, 16.8), (11.3, 17.7), (13.6, 16.3)])

        def greek_kappa(d: Draw) -> None:
            greek_curve(d, [(9.6, 6.9), (8.0, 12.5), (6.0, 18.4)])
            greek_curve(d, [(18.2, 6.9), (16.6, 7.1), (14.4, 8.6), (11.8, 10.8), (7.9, 11.8)])
            greek_curve(d, [(10.6, 11.5), (12.5, 13.0), (12.8, 16.0), (14.2, 17.6), (16.6, 16.6)])

        def greek_lambda(d: Draw) -> None:
            greek_curve(d, [(9.6, 3.7), (10.8, 2.6), (12.6, 2.9), (13.3, 5.0), (13.3, 10.0), (13.7, 15.0),
                            (14.6, 17.3), (16.0, 17.8), (17.4, 16.6)])
            greek_curve(d, [(13.3, 9.3), (10.6, 12.6), (8.2, 15.8), (6.3, 18.5)])

        def greek_mu(d: Draw) -> None:
            greek_curve(d, [(9.7, 7.2), (8.5, 12.0), (7.3, 16.5), (6.2, 21.2)])
            greek_curve(d, [(7.7, 15.3), (8.8, 17.4), (11.0, 17.9), (13.2, 16.4), (14.6, 13.2)])
            greek_curve(d, [(17.0, 7.2), (15.6, 11.5), (14.4, 15.5), (14.6, 17.4), (15.8, 17.9), (17.0, 17.0)])

        def greek_nu(d: Draw) -> None:
            greek_stroke(d, greek_cr([(5.9, 9.3), (6.6, 7.7), (8.2, 7.3), (9.5, 8.5), (9.2, 11.5), (8.0, 15.5),
                                      (7.4, 18.2)])
                         + greek_cr([(7.4, 18.2), (10.0, 17.0), (12.8, 15.0), (15.0, 12.5), (16.5, 9.5),
                                     (17.0, 7.0)])[1:], GREEK_LW)

        def greek_xi(d: Draw) -> None:
            greek_curve(d, [(14.6, 1.6), (12.8, 3.0), (12.3, 4.8), (13.8, 5.9), (16.0, 5.8), (18.1, 5.6)])
            greek_curve(d, [(13.4, 6.0), (10.6, 6.8), (8.9, 8.4), (9.6, 10.3), (12.5, 11.2), (16.3, 11.0)])
            greek_curve(d, [(11.0, 11.4), (7.6, 12.6), (5.9, 14.7), (7.0, 16.7), (10.3, 17.6), (13.6, 18.3),
                            (14.3, 19.6), (12.8, 20.6), (9.5, 20.8)])

        def greek_omicron(d: Draw) -> None:
            greek_curve(d, [(12.5, 7.45), (15.6, 8.4), (16.2, 11.5), (15.4, 15.3), (12.8, 17.6), (9.8, 17.7),
                            (7.2, 15.6), (6.9, 12.0), (8.4, 9.0), (10.5, 7.6)], closed=True)

        def greek_pi(d: Draw) -> None:
            greek_curve(d, [(6.0, 9.0), (7.4, 7.95), (12.0, 7.95), (19.2, 7.9)], 1.9)
            greek_curve(d, [(10.6, 8.5), (9.9, 12.0), (8.4, 15.5), (6.2, 18.6)])
            greek_curve(d, [(15.2, 8.5), (14.0, 12.5), (13.7, 15.5), (14.2, 17.5), (15.5, 18.0), (17.0, 17.0)])

        def greek_rho(d: Draw) -> None:
            greek_curve(d, [(13.4, 7.45), (16.4, 8.4), (17.1, 11.5), (16.1, 15.3), (13.0, 17.6), (10.0, 17.4),
                            (7.8, 15.5), (7.8, 12.0), (9.3, 9.0), (11.2, 7.6)], closed=True)
            greek_curve(d, [(8.4, 11.0), (7.3, 14.5), (6.3, 18.0), (5.3, 21.3)])

        def greek_sigma(d: Draw) -> None:
            greek_curve(d, [(11.5, 7.6), (14.8, 8.6), (15.6, 11.5), (14.8, 15.3), (12.0, 17.6), (8.9, 17.6),
                            (6.4, 15.6), (6.0, 12.0), (7.4, 9.0), (9.5, 7.8)], closed=True)
            greek_curve(d, [(11.0, 7.65), (15.0, 7.8), (19.8, 7.1)])

        def greek_tau(d: Draw) -> None:
            greek_curve(d, [(7.4, 8.8), (8.4, 7.5), (10.0, 7.85), (13.0, 7.95), (17.5, 7.6)], 1.85)
            greek_curve(d, [(11.8, 8.5), (10.6, 12.5), (9.4, 16.0), (10.0, 17.6), (12.0, 17.9), (14.2, 15.8)])

        def greek_upsilon(d: Draw) -> None:
            greek_curve(d, [(5.2, 9.9), (5.9, 8.2), (7.6, 7.7), (9.3, 8.3), (9.5, 10.0), (8.6, 12.5), (7.4, 15.5),
                            (8.0, 17.4), (10.0, 18.0), (12.5, 17.5), (14.8, 15.0), (16.5, 11.5), (17.0, 7.2)])

        def greek_phi(d: Draw) -> None:
            greek_line(d, [(14.05, 2.3), (8.95, 21.3)], GREEK_LW)
            greek_curve(d, [(11.0, 7.65), (15.5, 8.2), (17.6, 11.0), (17.2, 14.5), (14.0, 17.4), (10.5, 17.8),
                            (6.8, 16.2), (5.3, 13.0), (6.2, 9.8), (8.5, 7.9)], closed=True)

        def greek_chi(d: Draw) -> None:
            greek_curve(d, [(7.3, 8.4), (8.2, 7.5), (9.7, 7.8), (10.6, 9.5), (11.2, 13.0), (12.0, 17.0),
                            (13.0, 19.6), (14.2, 20.6), (15.6, 20.4)])
            greek_curve(d, [(17.6, 7.0), (13.5, 11.0), (10.0, 15.0), (7.2, 18.3), (4.6, 21.0)])

        def greek_psi(d: Draw) -> None:
            greek_line(d, [(14.1, 2.3), (8.9, 21.3)], GREEK_LW)
            greek_curve(d, [(4.5, 9.2), (5.5, 7.4), (7.4, 7.6), (7.8, 9.0), (7.3, 10.5), (6.4, 13.0), (6.0, 15.0),
                            (6.8, 17.0), (9.5, 17.9), (12.5, 17.3), (15.5, 15.0), (17.2, 11.5), (17.8, 7.5)])

        def greek_omega(d: Draw) -> None:
            greek_curve(d, [(7.4, 7.3), (5.6, 9.3), (4.3, 12.5), (4.4, 15.8), (5.8, 17.7), (8.0, 17.9),
                            (10.0, 16.6), (11.2, 14.0), (12.1, 9.3)])
            greek_curve(d, [(11.2, 14.0), (12.5, 17.0), (14.8, 18.0), (17.2, 17.2), (18.6, 14.8), (19.0, 11.5),
                            (18.2, 7.0)])

        greek_ui = [
            greek_Alpha, greek_Beta, greek_Gamma, greek_Delta, greek_Epsilon, greek_Zeta, greek_Eta,
            greek_Theta, greek_Iota, greek_Kappa, greek_Lambda, greek_Mu, greek_Nu, greek_Xi, greek_Omicron,
            greek_Pi, greek_Rho, None, greek_Sigma, greek_Tau, greek_Upsilon, greek_Phi, greek_Chi, greek_Psi,
            greek_Omega,
        ]
        for i, fn in enumerate(greek_ui):
            if fn is not None:
                reg(0x0391 + i, W, fn)
        greek_ui_lc = [
            greek_alpha, greek_beta, greek_gamma, greek_delta, greek_epsilon, greek_zeta, greek_eta,
            greek_theta, greek_iota, greek_kappa, greek_lambda, greek_mu, greek_nu, greek_xi, greek_omicron,
            greek_pi, greek_rho, None, greek_sigma, greek_tau, greek_upsilon, greek_phi, greek_chi, greek_psi,
            greek_omega,
        ]
        for i, fn in enumerate(greek_ui_lc):
            if fn is not None:
                reg(0x03B1 + i, W, fn)

        if WIDE:
            def w_greek_fit(fn, dx, dy, sx, sy):
                def draw(d: Draw) -> None:
                    w_greek_st.update(dx=dx, dy=dy, sx=sx, sy=sy)
                    fn(d)
                    w_greek_st.update(dx=0.0, dy=0.0, sx=1.0, sy=1.0)
                return draw

            # (dx, dy, sx, sy) per glyph in cell px, fitted to the original glyph footprints.
            w_greek_adj = {
                0x0392: (-0.125, 0.125, 0.97, 0.99),  # Β
                0x0393: (0, 0, 1.02, 1),  # Γ
                0x0394: (0, 0, 1, 1.01),  # Δ
                0x0395: (0, 0, 1.02, 1),  # Ε
                0x0396: (0, 0, 1.01, 1.01),  # Ζ
                0x0397: (0, 0.125, 1, 1),  # Η
                0x0398: (0, 0.125, 1.02, 1.02),  # Θ
                0x039A: (0.125, 0, 1.04, 1),  # Κ
                0x039B: (0, -0.25, 1, 0.99),  # Λ
                0x039C: (0, -0.25, 1, 0.97),  # Μ
                0x039D: (0, -0.5, 1, 0.93),  # Ν
                0x039E: (0, -0.125, 1.02, 0.98),  # Ξ
                0x039F: (0.125, -0.25, 1.02, 1),  # Ο
                0x03A0: (0, 0, 1, 0.99),  # Π
                0x03A1: (-0.125, 0.625, 0.97, 1.06),  # Ρ
                0x03A3: (0.125, 0, 1, 0.99),  # Σ
                0x03A4: (0, 0.125, 1, 1.01),  # Τ
                0x03A5: (-0.125, -0.25, 0.98, 0.97),  # Υ
                0x03A6: (0, 0, 1.02, 1.02),  # Φ
                0x03A7: (0, 0, 1.01, 0.99),  # Χ
                0x03A8: (0, 0, 0.98, 1.01),  # Ψ
                0x03A9: (-0.125, 0.125, 1, 1.01),  # Ω
                0x03B1: (0.125, 0.25, 1.03, 1),  # α
                0x03B2: (0.25, 0, 0.99, 1),  # β
                0x03B3: (0.125, -0.125, 1.03, 0.95),  # γ
                0x03B4: (-0.125, 0.25, 1, 0.98),  # δ
                0x03B5: (0.125, 0.25, 1.01, 1),  # ε
                0x03B6: (0, 0.125, 1, 0.96),  # ζ
                0x03B7: (-0.25, 0.25, 1.03, 0.97),  # η
                0x03B8: (0, 0, 0.98, 0.99),  # θ
                0x03B9: (0, 0, 1.02, 1.02),  # ι
                0x03BA: (0, 0.375, 1.01, 0.96),  # κ
                0x03BB: (0, 0.5, 1.06, 0.98),  # λ
                0x03BC: (-0.125, 0.25, 1.04, 1.01),  # μ
                0x03BD: (0, 0.125, 0.98, 0.97),  # ν
                0x03BE: (0, 0.25, 1.02, 0.98),  # ξ
                0x03BF: (0, 0.25, 1, 1.01),  # ο
                0x03C0: (-0.125, 0.25, 1.01, 0.99),  # π
                0x03C1: (-0.125, 0.375, 0.98, 0.99),  # ρ
                0x03C3: (-0.125, 0.375, 0.98, 1),  # σ
                0x03C4: (0, 0.25, 0.99, 1),  # τ
                0x03C5: (0, 0.25, 1.04, 1),  # υ
                0x03C6: (0, 0.25, 1, 0.98),  # φ
                0x03C7: (0.125, 0.25, 1, 0.99),  # χ
                0x03C8: (0.125, 0.125, 1.01, 1),  # ψ
                0x03C9: (0, 0.25, 0.98, 0.98),  # ω
            }
            for base, fns in ((0x0391, greek_ui), (0x03B1, greek_ui_lc)):
                for i, fn in enumerate(fns):
                    if fn is not None and base + i in w_greek_adj:
                        reg(base + i, W, w_greek_fit(fn, *w_greek_adj[base + i]))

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

    # Proportions measured on AC2's original bitmaps (see the per-face notes); cap height is 720 everywhere.
    styles = [
        # Body / dialogue / pilot-name font: light-medium monoline, condensed, squared-round.
        # Original: cap 14.7 px (body) / 13.1 px (dialogue), stems ~2.1 px, bars ~2.4 px, H ink 0.56 cap.
        Style(
            family="Phobos UI",
            subfamily="Regular",
            filename="phobos-ui.ttf",
            weight_class=500,
            cap_h=720.0,
            x_h=527.0,
            desc=-192.0,
            asc=820.0,
            width=500.0,
            lc_width=455.0,
            sw=106.0,
            sh=122.0,
            ro=160.0,
            ri=40.0,
            sb=40.0,
            overshoot=0.0,
            face="ui",
            kappa=0.62,
        ),
        # Pilot-name 24x24 full-width font: the body font's letterforms, drawn ~1.58x wider by
        # hd_fonts.cpp, so its stems are thinner here to land at the original's lighter weight.
        Style(
            family="Phobos Wide",
            subfamily="Light",
            filename="phobos-wide.ttf",
            weight_class=300,
            cap_h=720.0,
            x_h=527.0,
            desc=-192.0,
            asc=820.0,
            width=500.0,
            lc_width=455.0,
            sw=85.0,
            sh=85.0,
            ro=160.0,
            ri=40.0,
            sb=40.0,
            overshoot=0.0,
            face="wide",
            kappa=0.62,
        ),
        # 7 px HUD captions (CAMERA COORDINATES, ZOOM FACTOR, Km/h): 6x7 px pixel font,
        # 2 px stems, 1 px bars, 1 px chamfers.
        Style(
            family="Phobos Display",
            subfamily="Bold",
            filename="phobos-display.ttf",
            weight_class=700,
            cap_h=720.0,
            x_h=515.0,
            desc=-150.0,
            asc=820.0,
            width=680.0,
            lc_width=680.0,
            sw=200.0,
            sh=105.0,
            ro=90.0,
            ri=0.0,
            sb=30.0,
            overshoot=0.0,
            face="display",
            kappa=0.0,
        ),
        # Menu 12x16 / 12x8 / 8x8 fonts, beveled titles, HUD digits & labels: heavy, wide, square,
        # letters fill the cell. Original L font: 11x13 px ink, 3 px stems & bars, 1-1.5 px chamfers.
        Style(
            family="Phobos HUD",
            subfamily="Heavy",
            filename="phobos-hud.ttf",
            weight_class=900,
            cap_h=720.0,
            x_h=500.0,
            desc=-150.0,
            asc=820.0,
            width=680.0,
            lc_width=640.0,
            sw=175.0,
            sh=166.0,
            ro=70.0,
            ri=24.0,
            sb=30.0,
            overshoot=0.0,
            face="hud",
            kappa=0.0,
        ),
    ]

    for st in styles:
        build_ttf(st, os.path.join(out_dir, st.filename))


if __name__ == "__main__":
    main()
