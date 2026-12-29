/*
 * Armored Core 2: Arbitrary aspect ratio scaling and HUD / UI anchoring.
 *
 * 1. 3D Projection (Hor+ for aspect > 4:3, Vert+ for aspect < 4:3):
 *    - F_0028AD48 is Sony's sceVu0ViewScreenMatrix(m, cz, ax, ay, cx, cy, ...).
 *      AC2 builds its main screen projection matrix at 0x002B5880 (and a menu
 *      3D matrix in F_002425B0). 0x002B5900 is the offscreen shadow projection
 *      (ay = -1.0f) and is left untouched.
 *    - F_001AB6E0 is an event-script FOV/zoom opcode that overwrites
 *      0x002B5880's m[0][0] and m[1][1] directly.
 *    - WidescreenOnFrame() updates 0x002B5880 live whenever PictureAspect()
 *      changes (e.g., switching aspect ratio in F1 or resizing in auto mode).
 *
 * 2. In-game HUD & 2D (F_0010A980):
 *    - All 34 in-game HUD slots in 0x003C2AA0 (F_00115078 / F_00115250 /
 *      F_001153F0 / F_00115460), radar blips & area bounds (F_0011EA18),
 *      dialogue MESSAGE box (F_00199AF8 -> F_00198D80 / F_00199098), pause
 *      menu (F_001036E0), and lock-on target reticles (F_00159C30) submit GIF
 *      PATH3 packets through F_0010A980.
 *    - Each HUD slot is registered with ps2host::hud so it supports:
 *        * HUD LAYOUT = CORNERS (outer HUD elements anchored to screen corners
 *          and edges, center widgets centered) or CENTERED (4:3 safe zone),
 *        * F10 HUD Editor for moving any individual HUD element live between
 *          left, centre, right, or stretch.
 *    - 3D-projected enemy lock-on reticles (F_00159C30) are squeezed around
 *      their own 3D-projected midpoint so they stay locked onto 3D targets
 *      while keeping square proportions.
 *    - The 3D FCS lock-on box (F_00159788) is projected through 0x002B5880
 *      directly, so it automatically matches the 3D field of view and lock cone.
 *
 * 3. Menus & UI (F_00232688, F_00232440, F_00248778, F_001B3D90, SetPath2Filter):
 *    - Menu 3D projection (F_001B3D90 -> 0x003EFD00) and 4-quadrant backdrop
 *      vignette (F_001FEAE0 / F_001FECA0) fill the full widescreen canvas.
 *    - MENU LAYOUT = EXTENDED (default) extends 3-slice/5-slice top header and
 *      bottom footer bars edge-to-edge (preserving 1:1 caps) via F_001B57D0 /
 *      F_001B6580 / F_001B6ED8, anchors Garage / Assembly / Color side panels
 *      and left-sidecar 3D previews to the edges whenever the 3D AC
 *      (F_001DFCB0) or left-column preview is active, and keeps Shop /
 *      Depository panels (F_00216948), split footers, modal popups, and
 *      centered multi-column forms intact.
 *    - MENU LAYOUT = CENTERED keeps all menu panels in the 4:3 safe area while
 *      still stretching the 3D hangar/tunnel and backdrop vignette full-width.
 */

#include "widescreen.h"
#include "hd_fonts.h"
#include "high_fps.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "ps2host/host.h"
#include "ps2host/hud.h"
#include "ps2host/memory.h"
#include "ps2host/native_video.h"
#include "ps2host/run.h"
#include "ps2host/settings.h"

// 3D projection & cutscene FOV functions.
extern void F_0028AD48(lifted::Context& c);
extern void F_001B3D90(lifted::Context& c);
extern void F_001AB6E0(lifted::Context& c);

// GIF PATH3 submitters & menu UI builders.
extern void F_0010A980(lifted::Context& c);
extern void F_00232688(lifted::Context& c);
extern void F_00232440(lifted::Context& c);
extern void F_00248778(lifted::Context& c);
extern void F_002425B0(lifted::Context& c);
extern void F_00242ED8(lifted::Context& c);
extern void F_001EC3A0(lifted::Context& c);
extern void F_001ED288(lifted::Context& c);
extern void F_001ED3C0(lifted::Context& c);
extern void F_001B57D0(lifted::Context& c);
extern void F_001B6580(lifted::Context& c);
extern void F_001B6ED8(lifted::Context& c);
extern void F_001B9EE8(lifted::Context& c);
extern void F_001BBAD8(lifted::Context& c);
extern void F_001FEAE0(lifted::Context& c);
extern void F_001FECA0(lifted::Context& c);
extern void F_001DFCB0(lifted::Context& c);

// In-game HUD, VS HUD, radar blips, lock-on reticles, message box, pause menu.
extern void F_00115250(lifted::Context& c);
extern void F_001153F0(lifted::Context& c);
extern void F_00115460(lifted::Context& c);
extern void F_0011EA18(lifted::Context& c);
extern void F_00123CC8(lifted::Context& c);
extern void F_00159080(lifted::Context& c);
extern void F_001595D0(lifted::Context& c);
extern void F_00159C30(lifted::Context& c);
extern void F_00198D80(lifted::Context& c);
extern void F_00199098(lifted::Context& c);
extern void F_001036E0(lifted::Context& c);

// Title screen, splash/loading art, and FMV playback.
extern void F_00107410(lifted::Context& c);
extern void F_00106B40(lifted::Context& c);
extern void F_0019EDE0(lifted::Context& c);
extern void F_00269500(lifted::Context& c);

// HUD / UI ST sprite emitters (/255.0f UV divisor + CLAMP=REPEAT fix),
// menu header text emitter (u1 = u0 + w + 1 bleed fix), and Arena rank digit
// emitter (w = stride + 1 UV bleed fix).
extern void F_0010D5A8(lifted::Context& c);
extern void F_001144A0(lifted::Context& c);
extern void F_001146D8(lifted::Context& c);
extern void F_00114800(lifted::Context& c);
extern void F_00114A98(lifted::Context& c);
extern void F_0019ECE0(lifted::Context& c);
extern void F_001A0008(lifted::Context& c);
extern void F_00232B90(lifted::Context& c);
extern void F_00257710(lifted::Context& c);

// 34 HUD slot draw handlers (table at 0x003C2AA0).
extern void F_00115CA8(lifted::Context& c);
extern void F_001160E0(lifted::Context& c);
extern void F_001164E0(lifted::Context& c);
extern void F_00116908(lifted::Context& c);
extern void F_00116E30(lifted::Context& c);
extern void F_00117258(lifted::Context& c);
extern void F_001173E0(lifted::Context& c);
extern void F_00117D80(lifted::Context& c);
extern void F_00118050(lifted::Context& c);
extern void F_001182E0(lifted::Context& c);
extern void F_00118568(lifted::Context& c);
extern void F_00119438(lifted::Context& c);
extern void F_00119780(lifted::Context& c);
extern void F_00119990(lifted::Context& c);
extern void F_00119BA8(lifted::Context& c);
extern void F_0011A130(lifted::Context& c);
extern void F_0011A498(lifted::Context& c);
extern void F_0011AAF8(lifted::Context& c);
extern void F_0011B160(lifted::Context& c);
extern void F_0011B5C0(lifted::Context& c);
extern void F_00117B30(lifted::Context& c);
extern void F_00117550(lifted::Context& c);
extern void F_00117938(lifted::Context& c);
extern void F_0011C5C8(lifted::Context& c);
extern void F_0011C9E0(lifted::Context& c);
extern void F_0011CEA0(lifted::Context& c);
extern void F_0011D3D0(lifted::Context& c);
extern void F_0011D838(lifted::Context& c);
extern void F_0011DBD8(lifted::Context& c);
extern void F_0011DE08(lifted::Context& c);
extern void F_0011E070(lifted::Context& c);
extern void F_0011E308(lifted::Context& c);
extern void F_0011E5C0(lifted::Context& c);
extern void F_0011B7D0(lifted::Context& c);

// VS split-screen per-player HUD slot handlers (called by F_00115250 / F_001153F0).
extern void F_0011F8E8(lifted::Context& c);
extern void F_0011FA50(lifted::Context& c);
extern void F_00120358(lifted::Context& c);
extern void F_001206C8(lifted::Context& c);
extern void F_00120998(lifted::Context& c);
extern void F_00120AD0(lifted::Context& c);
extern void F_00120C38(lifted::Context& c);
extern void F_00120ED0(lifted::Context& c);
extern void F_00121060(lifted::Context& c);
extern void F_001212A8(lifted::Context& c);
extern void F_00121690(lifted::Context& c);
extern void F_00121888(lifted::Context& c);
extern void F_00121E38(lifted::Context& c);

namespace ac2 {
namespace {

using ps2host::hud::Anchor;
using ps2host::hud::ElementId;

// Guest addresses.
constexpr u32 kAddrViewScreenMatrix = 0x0028AD48u;
constexpr u32 kAddrMenuViewScreenMatrix = 0x001B3D90u;
constexpr u32 kAddrOpCameraFov = 0x001AB6E0u;
constexpr u32 kMainProjMatrix = 0x002B5880u;
constexpr u32 kShadowProjMatrix = 0x002B5900u;
constexpr u32 kViewMatrix = 0x002B5A00u;
constexpr u32 kViewProjMatrix = 0x002B5C00u;
constexpr u32 kRenderViewProjMatrix = 0x002B5D80u;
constexpr u32 kMenuProjMatrix = 0x003EFD00u;

constexpr u32 kAddrGifSprSend = 0x0010A980u;
constexpr u32 kAddrMenuGifSend = 0x00232688u;
constexpr u32 kAddrMenuGifReg = 0x00232440u;
constexpr u32 kAddrSubMenuGifSend = 0x00248778u;
constexpr u32 kAddrSubMenu3DDraw = 0x002425B0u;
constexpr u32 kAddrSubMenu3DSubmit = 0x00242ED8u;
constexpr u32 kAddrMenuFrameStart = 0x001EC3A0u;
constexpr u32 kAddrMenuVifKick2 = 0x001ED288u;
constexpr u32 kAddrMenuVifKick1 = 0x001ED3C0u;
constexpr u32 kAddrMenuWin3Slice = 0x001B57D0u;
constexpr u32 kAddrMenuWinBorder = 0x001B6580u;
constexpr u32 kAddrMenuWinAlt = 0x001B6ED8u;
constexpr u32 kAddrMenuStringDraw = 0x001B9EE8u;
constexpr u32 kAddrMenuTileDraw = 0x001BBAD8u;
constexpr u32 kAddrMenuVignette1 = 0x001FEAE0u;
constexpr u32 kAddrMenuVignette2 = 0x001FECA0u;
constexpr u32 kAddrMenuAcDraw = 0x001DFCB0u;
constexpr u32 kMenuDmaStateAddr = 0x003F8650u;
constexpr u32 kMenuWinTableAddr = 0x01D1DA00u;
constexpr u32 kMenuTextCursorXAddr = 0x01D1DC30u;
constexpr u32 kMenuTileTableAddr = 0x01D1DDA0u;  // 20 pointers, x0 at +0x10, slot at +0x64

constexpr u32 kAddrHudVs = 0x00115250u;
constexpr u32 kAddrHudVsShared = 0x001153F0u;
constexpr u32 kAddrHudReplay = 0x00115460u;
constexpr u32 kAddrRadarBlips = 0x0011EA18u;
constexpr u32 kAddrProject3D = 0x00123CC8u;
constexpr u32 kAddrLockReticleMain = 0x00159080u;
constexpr u32 kAddrLockReticleSub = 0x001595D0u;
constexpr u32 kAddrLockReticleSend = 0x00159C30u;
constexpr u32 kAddrMsgTextDraw = 0x00198D80u;
constexpr u32 kAddrMsgBoxDraw = 0x00199098u;
constexpr u32 kAddrPauseDraw = 0x001036E0u;
constexpr u32 kAddrTitleLoop = 0x00107410u;
constexpr u32 kAddrTitleMenu = 0x00106B40u;
constexpr u32 kAddrSplashBlit = 0x0019EDE0u;
constexpr u32 kAddrFmvPlay = 0x00269500u;

constexpr u32 kAddrUiSpriteD5A8 = 0x0010D5A8u;
constexpr u32 kAddrHudSprite44A0 = 0x001144A0u;
constexpr u32 kAddrHudTexSetup = 0x001146D8u;
constexpr u32 kAddrHudGlyph4800 = 0x00114800u;
constexpr u32 kAddrHudGlyph4A98 = 0x00114A98u;
constexpr u32 kAddrUiSpriteECE0 = 0x0019ECE0u;
constexpr u32 kAddrUiSpriteA0008 = 0x001A0008u;
constexpr u32 kAddrMenuHeaderText = 0x00232B90u;
constexpr u32 kAddrArenaRankDraw = 0x00257710u;
constexpr u32 kArenaRankSingleTable = 0x00427CF8u;  // 10x {u, v, w=21, h=32}, 20px stride
constexpr u32 kArenaRankDoubleTable = 0x00427D20u;  // 10x {u, v, w=17, h=32}, 16px stride

// Context IDs for ps2host::hud keys ("hud.<context>.<object>.<cell>").
constexpr u32 kCtxHud = 0x00115078u;
constexpr u32 kCtxHudVs = 0x00115250u;
constexpr u32 kCtxMsg = 0x00199AF8u;
constexpr u32 kCtxPause = 0x001030A0u;
constexpr u32 kCtxTitle = 0x00107410u;
constexpr u32 kCtxSplash = 0x0019EDE0u;
constexpr u32 kCtxMenu = 0x00232688u;
constexpr u32 kCtxMenuPath2 = 0x00232689u;

// GP-relative menu scratchpad buffer table in F_00232688.
constexpr u32 kGpMenuBufIdx = 0xFFFFC18Cu;
constexpr u32 kGpMenuBufTable = 0xFFFFB940u;

// Standard AC2 screen GS coordinate space (640 x 224 field mode, XYOFFSET = 1728, 1936).
constexpr int kOfxMainGs = 0x6C00;          // 1728 << 4
constexpr int kOfyMainGs = 0x7900;          // 1936 << 4
constexpr int kCenterXGs = 0x8000;          // 2048 << 4 (screen x = 320)
constexpr int kCenterYGs = 0x8000;          // 2048 << 4 (screen y = 112)
constexpr int kHalfXFullGs = 0x1400;        // 320 << 4
constexpr int kHalfXSplitGs = 0x0A00;       // 160 << 4 (2P vertical split)
constexpr int kHalfYGs = 0x0700;            // 112 << 4

constexpr float kBaseAspect = 4.0f / 3.0f;

float BitsToFloat(u32 bits) {
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof f);
    return f;
}

u32 FloatToBits(float f) {
    u32 bits = 0;
    std::memcpy(&bits, &f, sizeof bits);
    return bits;
}

struct AspectScale {
    float sx = 1.0f;    // Horizontal squeeze (<= 1.0 for aspect >= 4:3; Hor+)
    float sy = 1.0f;    // Vertical squeeze (<= 1.0 for aspect < 4:3; Vert+)
    bool active = false;
};

AspectScale CurrentAspectScale() {
    float aspect = ps2host::PictureAspect();
    if (!(aspect > 0.0f)) aspect = kBaseAspect;
    aspect = std::clamp(aspect, 0.5f, 5.0f);
    const float ratio = aspect / kBaseAspect;
    if (std::fabs(ratio - 1.0f) < 1e-4f) return {};
    AspectScale s;
    s.active = true;
    if (ratio > 1.0f) {
        s.sx = 1.0f / ratio;
        s.sy = 1.0f;
    } else {
        s.sx = 1.0f;
        s.sy = ratio;
    }
    return s;
}

// Tracked unscaled 4:3 projection matrix values at 0x002B5880 and 0x003EFD00
// so live aspect ratio changes (F1 menu or window resizing in auto mode) apply
// immediately on both gameplay and menu 3D scenes.
bool g_proj_valid = false;
float g_proj_base_m00 = 0.0f;
float g_proj_base_m11 = 0.0f;
float g_proj_applied_sx = 1.0f;
float g_proj_applied_sy = 1.0f;

bool g_menu_proj_valid = false;
bool g_menu_proj_edge_anchor = false;
float g_menu_proj_base_m00 = 0.0f;
float g_menu_proj_base_m11 = 0.0f;
float g_menu_proj_base_cx = 2048.0f;
float g_menu_proj_base_cy = 2048.0f;
float g_menu_proj_applied_sx = 1.0f;
float g_menu_proj_applied_sy = 1.0f;

int g_submenu_3d_depth = 0;

bool MenuExtendedEnabled();
float PlaceMenuProjX(float cx, float sx, bool edge_anchor);
bool g_last_menu_extended = true;

void RefreshMainViewProj(ps2host::Memory& mem) {
    float v[16], p[16];
    for (int i = 0; i < 16; ++i) {
        v[i] = BitsToFloat(u32(mem.Read(kViewMatrix + u32(i * 4), 4)));
        p[i] = BitsToFloat(u32(mem.Read(kMainProjMatrix + u32(i * 4), 4)));
        if (!std::isfinite(v[i]) || !std::isfinite(p[i])) return;
    }
    auto dot3 = [](const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    constexpr float kTol = 0.02f;
    for (int r = 0; r < 3; ++r) {
        if (std::fabs(dot3(v + 4 * r, v + 4 * r) - 1.0f) >= kTol) return;
    }
    if (std::fabs(dot3(v, v + 4)) >= kTol || std::fabs(dot3(v, v + 8)) >= kTol ||
        std::fabs(dot3(v + 4, v + 8)) >= kTol) {
        return;
    }
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            const float val = v[r * 4 + 0] * p[0 * 4 + c] + v[r * 4 + 1] * p[1 * 4 + c] +
                              v[r * 4 + 2] * p[2 * 4 + c] + v[r * 4 + 3] * p[3 * 4 + c];
            const u32 bits = FloatToBits(val);
            mem.Write(kViewProjMatrix + u32((r * 4 + c) * 4), bits, 4);
            mem.Write(kRenderViewProjMatrix + u32((r * 4 + c) * 4), bits, 4);
        }
    }
}

void ApplyLiveMainProjection(const AspectScale& s) {
    ps2host::Memory& mem = ps2host::GuestMemory();
    if (g_proj_valid && (s.sx != g_proj_applied_sx || s.sy != g_proj_applied_sy)) {
        mem.Write(kMainProjMatrix + 0x00u, FloatToBits(g_proj_base_m00 * s.sx), 4);
        mem.Write(kMainProjMatrix + 0x14u, FloatToBits(g_proj_base_m11 * s.sy), 4);
        g_proj_applied_sx = s.sx;
        g_proj_applied_sy = s.sy;
        // Recompute ViewProj = View * Proj immediately so aspect changes
        // appear live on paused frames where camera update F_00154630 is skipped.
        RefreshMainViewProj(mem);
    }
    if (g_menu_proj_valid &&
        (s.sx != g_menu_proj_applied_sx || s.sy != g_menu_proj_applied_sy ||
         MenuExtendedEnabled() != g_last_menu_extended)) {
        mem.Write(kMenuProjMatrix + 0x00u, FloatToBits(g_menu_proj_base_m00 * s.sx), 4);
        mem.Write(kMenuProjMatrix + 0x14u, FloatToBits(g_menu_proj_base_m11 * s.sy), 4);
        const float cx = PlaceMenuProjX(g_menu_proj_base_cx, s.sx, g_menu_proj_edge_anchor);
        const float cy = 2048.0f + (g_menu_proj_base_cy - 2048.0f) * s.sy;
        mem.Write(kMenuProjMatrix + 0x20u, FloatToBits(cx), 4);
        mem.Write(kMenuProjMatrix + 0x24u, FloatToBits(cy), 4);
        g_menu_proj_applied_sx = s.sx;
        g_menu_proj_applied_sy = s.sy;
        g_last_menu_extended = MenuExtendedEnabled();
    }
}

// ------------------------------------------------------------------ HUD metadata

struct HudSlotMeta {
    u32 addr;
    void (*orig)(lifted::Context&);
    const char* name;
    char cell[3];
    Anchor corner_anchor;
};

constexpr HudSlotMeta kHudSlots[34] = {
    {0x00115CA8u, F_00115CA8, "RADAR",      "TR", Anchor::kRight},   // [0]  Radar + compass N/S/E/W
    {0x001160E0u, F_001160E0, "AP",         "TL", Anchor::kLeft},    // [1]  Player AP counter
    {0x001164E0u, F_001164E0, "ENEMY AP",   "TL", Anchor::kLeft},    // [2]  Enemy / 2P AP
    {0x00116908u, F_00116908, "ENERGY",     "ML", Anchor::kLeft},    // [3]  Energy gauge
    {0x00116E30u, F_00116E30, "WEAPON",     "MR", Anchor::kRight},   // [4]  Right-arm weapon & ammo
    {0x00117258u, F_00117258, "BOOST IND",  "ML", Anchor::kLeft},    // [5]  Left indicator
    {0x001173E0u, F_001173E0, "SUB WEAPON", "MR", Anchor::kRight},   // [6]  Sub-weapon / ammo
    {0x00117D80u, F_00117D80, "TIMER",      "TC", Anchor::kCentre},  // [7]  Top-center timer
    {0x00118050u, F_00118050, "HEAT",       "BR", Anchor::kRight},   // [8]  Heat gauge
    {0x001182E0u, F_001182E0, "OVERBOOST",  "BC", Anchor::kCentre},  // [9]  Bottom-center status
    {0x00118568u, F_00118568, "ARENA BAR",  "BC", Anchor::kCentre},  // [10] Bottom-center bar
    {0x00119438u, F_00119438, "STATUS",     "BC", Anchor::kCentre},  // [11] Bottom-center status
    {0x00119780u, F_00119780, "VS P1",      "TC", Anchor::kCentre},  // [12] Top-center-left VS
    {0x00119990u, F_00119990, "VS P2",      "TC", Anchor::kCentre},  // [13] Top-center-right VS
    {0x00119BA8u, F_00119BA8, "HEAT NUM",   "BR", Anchor::kRight},   // [14] Bottom-right heat/temp
    {0x0011A130u, F_0011A130, "SPEED",      "ML", Anchor::kLeft},    // [15] Speedometer
    {0x0011A498u, F_0011A498, "ALTITUDE",   "TR", Anchor::kRight},   // [16] Altitude below radar
    {0x0011AAF8u, F_0011AAF8, "TARGET AP",  "TC", Anchor::kCentre},  // [17] Top-center target gauge
    {0x0011B160u, F_0011B160, "BL GAUGE",   "BL", Anchor::kLeft},    // [18] Bottom-left gauge
    {0x0011B5C0u, F_0011B5C0, "BL INFO",    "BL", Anchor::kLeft},    // [19] Bottom-left info
    {0x00117B30u, F_00117B30, "EXTENSION",  "TR", Anchor::kRight},   // [20] Extension operating
    {0x00117550u, F_00117550, "AREA WARN",  "TR", Anchor::kRight},   // [21] Leaving area warning
    {0x00117938u, F_00117938, "WARN BOX",   "TR", Anchor::kRight},   // [22] Top-right warning
    {0x0011C5C8u, F_0011C5C8, "BANNER",     "MC", Anchor::kCentre},  // [23] Mission banner
    {0x0011C9E0u, F_0011C9E0, "BANNER",     "MC", Anchor::kCentre},  // [24] Mission banner
    {0x0011CEA0u, F_0011CEA0, "BANNER",     "MC", Anchor::kCentre},  // [25] Mission banner
    {0x0011D3D0u, F_0011D3D0, "BANNER",     "MC", Anchor::kCentre},  // [26] Mission banner
    {0x0011D838u, F_0011D838, "START",      "MC", Anchor::kCentre},  // [27] START banner
    {0x0011DBD8u, F_0011DBD8, "BANNER",     "MC", Anchor::kCentre},  // [28] Mission banner
    {0x0011DE08u, F_0011DE08, "BANNER",     "MC", Anchor::kCentre},  // [29] Mission banner
    {0x0011E070u, F_0011E070, "BANNER",     "MC", Anchor::kCentre},  // [30] Mission banner
    {0x0011E308u, F_0011E308, "BANNER",     "MC", Anchor::kCentre},  // [31] Mission banner
    {0x0011E5C0u, F_0011E5C0, "BANNER",     "MC", Anchor::kCentre},  // [32] Mission banner
    {0x0011B7D0u, F_0011B7D0, "PITCH",      "MC", Anchor::kCentre},  // [33] Center pitch/alt brackets
};

struct VsSlotMeta {
    u32 addr;
    void (*orig)(lifted::Context&);
    const char* name;
    char cell[3];
    Anchor corner_anchor;
};

constexpr VsSlotMeta kVsSlots[] = {
    {0x0011F8E8u, F_0011F8E8, "VS RADAR",  "TR", Anchor::kRight},
    {0x0011FA50u, F_0011FA50, "VS AP",     "TL", Anchor::kLeft},
    {0x00120358u, F_00120358, "VS ENERGY", "ML", Anchor::kLeft},
    {0x001206C8u, F_001206C8, "VS WEAPON", "MR", Anchor::kRight},
    {0x00120998u, F_00120998, "VS IND L",  "ML", Anchor::kLeft},
    {0x00120AD0u, F_00120AD0, "VS SUBWPN", "MR", Anchor::kRight},
    {0x00120C38u, F_00120C38, "VS HEAT",   "BR", Anchor::kRight},
    {0x00120ED0u, F_00120ED0, "VS BL",     "BL", Anchor::kLeft},
    {0x00121060u, F_00121060, "VS EXT",    "TR", Anchor::kRight},
    {0x001212A8u, F_001212A8, "VS WARN",   "TR", Anchor::kRight},
    {0x00121690u, F_00121690, "VS WARN2",  "TR", Anchor::kRight},
    {0x00121888u, F_00121888, "VS TIMER",  "TC", Anchor::kCentre},
    {0x00121E38u, F_00121E38, "REPLAY",    "TL", Anchor::kLeft},
};

// Defaults table for CORNERS HUD layout.
constexpr std::pair<const char*, Anchor> kCornerDefaults[] = {
    // Mission / Arena HUD: left-edge elements.
    {"hud.115078.1160E0.", Anchor::kLeft},   // AP
    {"hud.115078.1164E0.", Anchor::kLeft},   // ENEMY AP
    {"hud.115078.116908.", Anchor::kLeft},   // ENERGY
    {"hud.115078.117258.", Anchor::kLeft},   // BOOST IND
    {"hud.115078.11A130.", Anchor::kLeft},   // SPEED
    {"hud.115078.11B160.", Anchor::kLeft},   // BL GAUGE
    {"hud.115078.11B5C0.", Anchor::kLeft},   // BL INFO
    // Mission / Arena HUD: right-edge elements.
    {"hud.115078.115CA8.", Anchor::kRight},  // RADAR (+ blips & area bounds)
    {"hud.115078.116E30.", Anchor::kRight},  // WEAPON
    {"hud.115078.1173E0.", Anchor::kRight},  // SUB WEAPON
    {"hud.115078.118050.", Anchor::kRight},  // HEAT
    {"hud.115078.119BA8.", Anchor::kRight},  // HEAT NUM
    {"hud.115078.11A498.", Anchor::kRight},  // ALTITUDE
    {"hud.115078.117B30.", Anchor::kRight},  // EXTENSION
    {"hud.115078.117550.", Anchor::kRight},  // AREA WARN
    {"hud.115078.117938.", Anchor::kRight},  // WARN BOX
    // VS split-screen HUD: left/right within each player's half.
    {"hud.115250.11FA50.", Anchor::kLeft},
    {"hud.115250.120358.", Anchor::kLeft},
    {"hud.115250.120998.", Anchor::kLeft},
    {"hud.115250.120ED0.", Anchor::kLeft},
    {"hud.115250.121E38.", Anchor::kLeft},
    {"hud.115250.11F8E8.", Anchor::kRight},
    {"hud.115250.1206C8.", Anchor::kRight},
    {"hud.115250.120AD0.", Anchor::kRight},
    {"hud.115250.120C38.", Anchor::kRight},
    {"hud.115250.121060.", Anchor::kRight},
    {"hud.115250.1212A8.", Anchor::kRight},
    {"hud.115250.121690.", Anchor::kRight},
};

const char* HudElementName(const ElementId& id) {
    if (id.context == kCtxMsg) return "MESSAGE";
    if (id.context == kCtxPause) return "PAUSE";
    if (id.context == kCtxTitle) return "TITLE";
    if (id.context == kCtxSplash) return "SPLASH";
    if (id.context == kCtxMenu || id.context == kCtxMenuPath2) return "MENU";
    for (const auto& s : kHudSlots) {
        if (s.addr == id.object) return s.name;
    }
    for (const auto& s : kVsSlots) {
        if (s.addr == id.object) return s.name;
    }
    return "";
}

bool HudCornersEnabled() {
    return ps2host::Setting("hud_layout", "corners") != "centered";
}

bool MenuExtendedEnabled() {
    return ps2host::Setting("menu_layout", "extended") != "centered";
}

bool g_last_hud_corners = true;

// ------------------------------------------------------------------ Menu UI extension state

enum class MenuSpanKind {
    kStretch,      // Fullscreen 4-quadrant menu backdrop vignette (always stretched)
    kExtendBar,    // 3-slice / 5-slice header or footer bar extended across widescreen
    kAnchorLeft,   // Top-left title badge
    kAnchorRight,  // Top-right badge
    kAnchorCentre, // Centered modal dialog box or split footer box
    kBodyBox,      // Body panel (left/right anchored on 3D AC hangar screens, else centered)
    kTextSpan,     // Complete menu string drawn via F_001B9EE8 (anchors whole string together)
};

struct MenuPacketSpan {
    u32 lo = 0;
    u32 hi = 0;
    MenuSpanKind kind = MenuSpanKind::kAnchorCentre;
    int mid_x0_gs = kCenterXGs;
    int mid_x1_gs = kCenterXGs;
    Anchor body_anchor = Anchor::kCentre;
    float text_x0 = 0.0f;
    float text_x1 = 0.0f;
};

struct MenuRect {
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
};

struct MenuFrameState {
    bool has_ac_3d = false;
    bool has_full_footer = false;
    bool menu_extended = true;
    std::vector<MenuPacketSpan> spans;
    std::vector<MenuRect> modal_rects;

    void Reset() {
        has_ac_3d = false;
        has_full_footer = false;
        spans.clear();
        modal_rects.clear();
    }

    const MenuPacketSpan* FindSpan(u32 from) const {
        for (const auto& sp : spans) {
            if (from >= sp.lo && from < sp.hi) return &sp;
        }
        return nullptr;
    }

    bool InsideModal(float cx, float cy) const {
        for (const auto& r : modal_rects) {
            if (cx >= r.x0 - 4.0f && cx <= r.x1 + 4.0f && cy >= r.y0 - 4.0f && cy <= r.y1 + 4.0f) {
                return true;
            }
        }
        return false;
    }
};

// EE thread builds g_menu_frame_ee during the frame and publishes an immutable
// snapshot into g_menu_frame_vif via ps2host::Vif1Run right before each menu
// VIF1 DMA kick (F_001ED3C0 / F_001ED288), so Path2MenuFilter on the async
// VIF1 worker thread never races with MenuFrameStartOverride or next-frame
// draws.
MenuFrameState g_menu_frame_ee;
MenuFrameState g_menu_frame_vif;

float PlaceMenuProjX(float cx, float sx, bool edge_anchor) {
    if (std::fabs(cx - 2048.0f) <= 0.5f) return cx;
    if (edge_anchor && MenuExtendedEnabled() && sx < 1.0f) {
        if (cx < 2040.0f) {
            // Left-side 3D part preview box: anchor left.
            return 1728.0f + (cx - 1728.0f) * sx;
        }
        if (cx > 2056.0f) {
            // Right-side 3D AC: anchor right.
            return 1728.0f + 640.0f - (640.0f - (cx - 1728.0f)) * sx;
        }
    }
    return 2048.0f + (cx - 2048.0f) * sx;
}

void ApplyHudGameConfig() {
    g_last_hud_corners = HudCornersEnabled();
    ps2host::hud::Game g;
    if (g_last_hud_corners) {
        g.defaults = kCornerDefaults;
        g.default_count = sizeof(kCornerDefaults) / sizeof(kCornerDefaults[0]);
    } else {
        g.defaults = nullptr;
        g.default_count = 0;
    }
    g.width = 640.0f;
    g.height = 224.0f;
    g.name = HudElementName;
    g.can_pause = false;
    ps2host::hud::SetGame(g);
}

// ------------------------------------------------------------------ Scope stack

enum class DrawMode {
    kNone,
    kAnchored2D,        // Anchor via ps2host::hud (HUD, MESSAGE, Pause, Menu)
    kLockReticle3D,     // Squeeze width around each sprite's own 3D-projected center
};

struct DrawScope {
    DrawMode mode = DrawMode::kNone;
    ElementId id{};
    int half_x_gs = kHalfXFullGs;
    bool has_pivot = false;
    int pivot_x_gs = kCenterXGs;
    int pivot_y_gs = kCenterYGs;
    bool skip_draw = false;
    bool is_path2_menu = false;
    const MenuPacketSpan* menu_span = nullptr;
};

DrawScope g_scope{};
int g_vs_split_depth = 0;
int g_hud_clamp_depth = 0;
int g_st255_d5a8_depth = 0;
int g_st255_msgbox_depth = 0;
int g_menu_header_text_depth = 0;

bool HudTexDims(u64 tex0, float& w, float& h) {
    const u32 tw = u32((tex0 >> 26) & 0xFu);
    const u32 th = u32((tex0 >> 30) & 0xFu);
    if (tw < 4u || tw > 10u || th < 4u || th > 10u) return false;
    w = float(1u << tw);
    h = float(1u << th);
    return true;
}

bool IsTex256x256(u64 tex0) {
    return ((tex0 >> 26) & 0xFu) == 8u && ((tex0 >> 30) & 0xFu) == 8u;
}

// AC2's HUD sprite emitters divide integer texel coordinates [0..W] x [0..H] by
// (W-1, H-1) instead of (W, H) (e.g. 255.0f on 256x256 HUD sheets and 255/127
// on the 256x128 radar backdrop), shifting UVs up to +1.0 full texel (skipping
// the top row of small ammo digits at y=248, wrapping 256/255=1.0039 to row 0,
// and pushing the radar backdrop past row 87 into row 88). Rescaling by
// ((W-1)/W, (H-1)/H) restores exact texel alignment.
constexpr float kHudStFix = 255.0f / 256.0f;

bool PatchUnitStQuad(u32 st_ptr, float s_fix, float t_fix, u32 saved[4]) {
    if (st_ptr == 0u) return false;
    ps2host::Memory& mem = ps2host::GuestMemory();
    for (int i = 0; i < 4; ++i) {
        saved[i] = u32(mem.Read(st_ptr + u32(i * 4), 4));
        const float f = BitsToFloat(saved[i]);
        if (!(f >= 0.0f && f <= 1.01f)) return false;
    }
    for (int i = 0; i < 4; ++i) {
        const float scale = (i & 1) ? t_fix : s_fix;
        mem.Write(st_ptr + u32(i * 4), FloatToBits(BitsToFloat(saved[i]) * scale), 4);
    }
    return true;
}

void RestoreStQuad(u32 st_ptr, const u32 saved[4]) {
    ps2host::Memory& mem = ps2host::GuestMemory();
    for (int i = 0; i < 4; ++i) mem.Write(st_ptr + u32(i * 4), saved[i], 4);
}

void FixHudSpriteStPacket(u32 packet_addr) {
    ps2host::Memory& mem = ps2host::GuestMemory();
    constexpr u32 kOffsets[4] = {0x10u, 0x14u, 0x40u, 0x44u};
    for (u32 off : kOffsets) {
        const float v = BitsToFloat(u32(mem.Read(packet_addr + off, 4)));
        if (v >= 0.0f && v <= 1.01f) {
            mem.Write(packet_addr + off, FloatToBits(v * kHudStFix), 4);
        }
    }
}

struct ScopedDraw {
    DrawScope prev;
    explicit ScopedDraw(const DrawScope& next) : prev(g_scope) { g_scope = next; }
    ~ScopedDraw() { g_scope = prev; }
};

// ------------------------------------------------------------------ GIF packet rewriter

struct VertexRef {
    u32* word_x;        // Pointer to 32-bit word containing X in bits [0..15]
    u32* word_y;        // Pointer to 32-bit word containing Y (bits [0..15] if separate, [16..31] if packed)
    bool y_in_high16;
    int x_gs;
    int y_gs;
};

void WriteVertexX(const VertexRef& v, int new_x) {
    const u32 clamped = u32(std::clamp(new_x, 0, 0xFFFF));
    *v.word_x = (*v.word_x & 0xFFFF0000u) | clamped;
}

void WriteVertexY(const VertexRef& v, int new_y) {
    const u32 clamped = u32(std::clamp(new_y, 0, 0xFFFF));
    if (v.y_in_high16) {
        *v.word_y = (*v.word_y & 0x0000FFFFu) | (clamped << 16);
    } else {
        *v.word_y = (*v.word_y & 0xFFFF0000u) | clamped;
    }
}

void TransformPrimitiveBatch(const std::vector<VertexRef>& verts,
                             const AspectScale& scale,
                             const DrawScope& scope,
                             int ofx_gs,
                             int ofy_gs,
                             bool is_textured) {
    if (verts.empty() || !scale.active) return;

    // Skip offscreen render targets (e.g., 256x256 shadow textures use XYOFFSET 1920,1920).
    if (ofx_gs == (1920 << 4) && ofy_gs == (1920 << 4)) return;

    // Fullscreen 4-quadrant menu backdrop vignette stretches edge-to-edge on all ratios.
    if (scope.menu_span && scope.menu_span->kind == MenuSpanKind::kStretch) {
        return;
    }

    if (scope.mode == DrawMode::kLockReticle3D) {
        // 3D-projected target lock reticles, < > arrows, leader lines, and LOCK text:
        // scale around the target's exact 3D-projected GS pivot so every piece stays
        // locked onto the 3D enemy with exact 4:3 proportions at any aspect ratio.
        if (scope.has_pivot) {
            const float cx = float(scope.pivot_x_gs);
            const float cy = float(scope.pivot_y_gs);
            for (const auto& v : verts) {
                if (scale.sx != 1.0f) {
                    WriteVertexX(v, int(std::lround(cx + (float(v.x_gs) - cx) * scale.sx)));
                }
                if (scale.sy != 1.0f) {
                    WriteVertexY(v, int(std::lround(cy + (float(v.y_gs) - cy) * scale.sy)));
                }
            }
            return;
        }
        for (std::size_t i = 0; i + 1 < verts.size(); i += 2) {
            const float cx = 0.5f * float(verts[i].x_gs + verts[i + 1].x_gs);
            const float cy = 0.5f * float(verts[i].y_gs + verts[i + 1].y_gs);
            if (scale.sx != 1.0f) {
                WriteVertexX(verts[i], int(std::lround(cx + (float(verts[i].x_gs) - cx) * scale.sx)));
                WriteVertexX(verts[i + 1], int(std::lround(cx + (float(verts[i + 1].x_gs) - cx) * scale.sx)));
            }
            if (scale.sy != 1.0f) {
                WriteVertexY(verts[i], int(std::lround(cy + (float(verts[i].y_gs) - cy) * scale.sy)));
                WriteVertexY(verts[i + 1], int(std::lround(cy + (float(verts[i + 1].y_gs) - cy) * scale.sy)));
            }
        }
        return;
    }

    int min_x = verts[0].x_gs, max_x = verts[0].x_gs;
    int min_y = verts[0].y_gs, max_y = verts[0].y_gs;
    for (const auto& v : verts) {
        min_x = std::min(min_x, v.x_gs);
        max_x = std::max(max_x, v.x_gs);
        min_y = std::min(min_y, v.y_gs);
        max_y = std::max(max_y, v.y_gs);
    }

    // Screen-space extents (in pixels, relative to current XYOFFSET).
    const float sx0 = float(min_x - ofx_gs) / 16.0f;
    const float sx1 = float(max_x - ofx_gs) / 16.0f;
    const float sy0 = float(min_y - ofy_gs) / 16.0f;
    const float sy1 = float(max_y - ofy_gs) / 16.0f;

    // Extended 3-slice / 5-slice menu header & footer bars: caps keep 1:1
    // proportions anchored to left/right edges while the center bar and top/bottom
    // border lines bridge seamlessly across the entire widescreen canvas.
    if (scope.menu_span && scope.menu_span->kind == MenuSpanKind::kExtendBar &&
        g_menu_frame_vif.menu_extended && scale.sx < 1.0f) {
        const int mid0 = scope.menu_span->mid_x0_gs;
        const int mid1 = scope.menu_span->mid_x1_gs;
        const int mid_c = (mid0 + mid1) / 2;
        if (max_x <= mid0 + 16) {
            for (const auto& v : verts) {
                WriteVertexX(v, ps2host::hud::PlaceGs(v.x_gs, kCenterXGs, scope.half_x_gs, scale.sx, Anchor::kLeft));
            }
        } else if (min_x >= mid1 - 16) {
            for (const auto& v : verts) {
                WriteVertexX(v, ps2host::hud::PlaceGs(v.x_gs, kCenterXGs, scope.half_x_gs, scale.sx, Anchor::kRight));
            }
        } else {
            for (const auto& v : verts) {
                const Anchor va = (v.x_gs <= mid_c) ? Anchor::kLeft : Anchor::kRight;
                WriteVertexX(v, ps2host::hud::PlaceGs(v.x_gs, kCenterXGs, scope.half_x_gs, scale.sx, va));
            }
        }
        return;
    }

    // Detect untextured full-screen clears/fades/flashes, plus the Pause screen's
    // full-screen textured copy of the frozen widescreen framebuffer, so they
    // always stretch across the entire widescreen framebuffer. Textured splash/logo
    // art (Agetec, FromSoftware, title art) stays aspect-corrected.
    const bool full_width = (sx0 <= 2.0f && sx1 >= 638.0f && (sx1 - sx0) >= 630.0f);
    const bool full_height = (sy0 <= 2.0f && sy1 >= 220.0f && (sy1 - sy0) >= 216.0f);
    const bool is_fullscreen_clear =
        full_width && full_height && (!is_textured || scope.id.context == kCtxPause);

    Anchor anchor = Anchor::kStretch;
    if (!is_fullscreen_clear) {
        if (scope.is_path2_menu) {
            anchor = Anchor::kCentre;
            if (g_menu_frame_vif.menu_extended && scale.sx < 1.0f) {
                auto anchor_for_box = [&](float bx0, float bx1, float by0, float by1) -> Anchor {
                    const float cx_px = 0.5f * (bx0 + bx1);
                    const float cy_px = 0.5f * (by0 + by1);
                    if (by1 <= 24.0f) {
                        // Top header bar: left title badge vs right button prompts.
                        return (cx_px < 280.0f) ? Anchor::kLeft : Anchor::kRight;
                    }
                    if (by0 >= 192.0f && g_menu_frame_vif.has_full_footer) {
                        // Description text inside extended full-width footer bar.
                        return Anchor::kLeft;
                    }
                    if (g_menu_frame_vif.InsideModal(cx_px, cy_px)) {
                        return Anchor::kCentre;
                    }
                    if (g_menu_frame_vif.has_ac_3d && by0 >= 22.0f && by1 <= 199.0f) {
                        // Split-column Garage / Assembly / Color hangar screens.
                        // Edit Color's RGB slider panel and 5th swatch extend to
                        // x=316 (with bottom-right corner glows to x=320, y=198),
                        // still cleanly in the left half above y=200 footers.
                        if (bx1 <= 320.0f) return Anchor::kLeft;
                        if (bx0 >= 320.0f) return Anchor::kRight;
                        return Anchor::kCentre;
                    }
                    return Anchor::kCentre;
                };
                if (scope.menu_span) {
                    switch (scope.menu_span->kind) {
                        case MenuSpanKind::kAnchorLeft: anchor = Anchor::kLeft; break;
                        case MenuSpanKind::kAnchorRight: anchor = Anchor::kRight; break;
                        case MenuSpanKind::kBodyBox:
                            anchor = g_menu_frame_vif.has_ac_3d ? scope.menu_span->body_anchor : Anchor::kCentre;
                            break;
                        case MenuSpanKind::kTextSpan:
                            anchor = anchor_for_box(scope.menu_span->text_x0, scope.menu_span->text_x1, sy0, sy1);
                            break;
                        default: anchor = Anchor::kCentre; break;
                    }
                } else {
                    anchor = anchor_for_box(sx0, sx1, sy0, sy1);
                }
            }
        } else {
            ElementId id = scope.id;
            if (id.cell[0] == '?') {
                ps2host::hud::CellOf(0.5f * (sx0 + sx1), 0.5f * (sy0 + sy1), id.cell);
            }
            ps2host::hud::Seen(id);
            anchor = ps2host::hud::AnchorOf(id);
        }
    }

    if (scale.sx != 1.0f && anchor != Anchor::kStretch) {
        for (const auto& v : verts) {
            const int nx = ps2host::hud::PlaceGs(v.x_gs, kCenterXGs, scope.half_x_gs, scale.sx, anchor);
            WriteVertexX(v, nx);
        }
    }

    if (scale.sy != 1.0f && !is_fullscreen_clear) {
        // For aspect ratios narrower than 4:3 (Vert+), anchor top/bottom HUD
        // elements to top/bottom when CORNERS layout is enabled, else center.
        Anchor y_anchor = Anchor::kCentre;
        if (HudCornersEnabled() && scope.id.context == kCtxHud) {
            if (scope.id.cell[0] == 'T') y_anchor = Anchor::kLeft;       // top edge (center - half)
            else if (scope.id.cell[0] == 'B') y_anchor = Anchor::kRight; // bottom edge (center + half)
        }
        for (const auto& v : verts) {
            const int ny = ps2host::hud::PlaceGs(v.y_gs, kCenterYGs, kHalfYGs, scale.sy, y_anchor);
            WriteVertexY(v, ny);
        }
    }
}

u64 TransformScissorReg(u64 val, const AspectScale& scale, Anchor anchor) {
    if (!scale.active || anchor == Anchor::kStretch) return val;
    const int scax0 = int(val & 0x7FFu);
    const int scax1 = int((val >> 16) & 0x7FFu);
    const int scay0 = int((val >> 32) & 0x7FFu);
    const int scay1 = int((val >> 48) & 0x7FFu);

    int nx0 = scax0, nx1 = scax1, ny0 = scay0, ny1 = scay1;
    // Leave full-width scissor (0..639+) untouched so fullscreen draws aren't clipped.
    if (scale.sx != 1.0f && !(scax0 <= 1 && scax1 >= 639)) {
        nx0 = std::clamp(int(std::floor(ps2host::hud::Place(float(scax0), 320.0f, 320.0f, scale.sx, anchor))), 0, 2047);
        nx1 = std::clamp(int(std::ceil(ps2host::hud::Place(float(scax1 + 1), 320.0f, 320.0f, scale.sx, anchor))) - 1,
                         nx0, 2047);
    }
    if (scale.sy != 1.0f && !(scay0 <= 1 && scay1 >= 223)) {
        ny0 = std::clamp(int(std::floor(ps2host::hud::Place(float(scay0), 112.0f, 112.0f, scale.sy, Anchor::kCentre))), 0, 2047);
        ny1 = std::clamp(int(std::ceil(ps2host::hud::Place(float(scay1 + 1), 112.0f, 112.0f, scale.sy, Anchor::kCentre))) - 1,
                         ny0, 2047);
    }
    return u64(nx0 & 0x7FF) | (u64(nx1 & 0x7FF) << 16) | (u64(ny0 & 0x7FF) << 32) | (u64(ny1 & 0x7FF) << 48);
}

// Single-pass GIF stream rewriter: fuses aspect-ratio coordinate/scissor
// rewriting with HUD CLAMP_1 fix (REPEAT -> CLAMP) and menu header glyph UV
// bleed fix (F_00232B90) into one walk over the packet.
void RewriteGifStream(u32* words, u32 word_count, const AspectScale& scale, const DrawScope& scope,
                      bool rewrite_aspect = true, bool fix_hud_clamp = false, bool fix_menu_header_uv = false,
                      bool patch_dyn_font_tex0 = false, bool observe_tex0 = false) {
    const bool do_aspect = rewrite_aspect && scale.active;
    if ((!do_aspect && !fix_hud_clamp && !fix_menu_header_uv && !patch_dyn_font_tex0) || word_count < 4) return;
    const u32 qwords = word_count / 4;
    u32 qi = 0;
    int ofx_gs = kOfxMainGs;
    int ofy_gs = kOfyMainGs;
    bool cur_textured = false;

    static thread_local std::vector<VertexRef> batch;
    batch.clear();

    auto flush = [&] {
        if (do_aspect && !batch.empty()) {
            TransformPrimitiveBatch(batch, scale, scope, ofx_gs, ofy_gs, cur_textured);
            batch.clear();
        }
    };

    while (qi < qwords) {
        u32* tag_w = words + qi * 4;
        const u64 tag_lo = u64(tag_w[0]) | (u64(tag_w[1]) << 32);
        const u64 tag_hi = u64(tag_w[2]) | (u64(tag_w[3]) << 32);
        ++qi;

        const u32 nloop = u32(tag_lo & 0x7FFFu);
        const bool pre = ((tag_lo >> 46) & 1u) != 0;
        const u32 prim = u32((tag_lo >> 47) & 0x7FFu);
        const u32 flg = u32((tag_lo >> 58) & 3u);
        u32 nreg = u32((tag_lo >> 60) & 0xFu);
        if (nreg == 0) nreg = 16;

        if (do_aspect && pre) {
            flush();
            cur_textured = (prim & 0x10u) != 0;
        }

        if (nloop == 0) continue;

        if (flg == 2 || flg == 3) {
            // IMAGE transfer: raw pixel/CLUT data, skip untouched.
            flush();
            qi += nloop;
            continue;
        }

        if (flg == 0) {
            // PACKED format: nloop * nreg quadwords.
            if (qi + nloop * nreg > qwords) break;
            if (fix_menu_header_uv && nreg == 3 && (tag_hi & 0xFFFu) == 0x513u && (nloop & 1u) == 0u) {
                // F_00232B90 sets u1 = u0 + glyph_width + 1, bleeding 1 texel
                // into the neighboring glyph in the menu font atlas.
                for (u32 l = 0; l < nloop; l += 2) {
                    u32* uv0 = words + (qi + l * 3u) * 4u;
                    u32* uv1 = words + (qi + (l + 1u) * 3u) * 4u;
                    const u32 u0 = uv0[0] & 0x3FFFu;
                    const u32 u1 = uv1[0] & 0x3FFFu;
                    if (u1 > u0 + 16u) {
                        uv1[0] = (uv1[0] & ~0x3FFFu) | (u1 - 16u);
                    }
                }
            }
            if (!do_aspect && !fix_hud_clamp && !patch_dyn_font_tex0 && !observe_tex0) {
                qi += nloop * nreg;
                continue;
            }
            for (u32 l = 0; l < nloop; ++l) {
                for (u32 r = 0; r < nreg; ++r) {
                    u32* qw = words + qi * 4;
                    ++qi;
                    const u32 reg = u32((tag_hi >> (4 * r)) & 0xFu);
                    if (do_aspect && (reg == 0x4u || reg == 0x5u || reg == 0xCu || reg == 0xDu)) {
                        // PACKED XYZF2 / XYZ2 / XYZF3 / XYZ3: X in w[0][15:0], Y in w[1][15:0].
                        batch.push_back(VertexRef{&qw[0], &qw[1], false, int(qw[0] & 0xFFFFu), int(qw[1] & 0xFFFFu)});
                    } else if (reg == 0xEu) {
                        // A+D: 64-bit data in w[0..1], register address in w[2][7:0].
                        const u32 addr = qw[2] & 0xFFu;
                        if (addr == 0x06u) {
                            const u64 val = u64(qw[0]) | (u64(qw[1]) << 32);
                            if (patch_dyn_font_tex0 && val == ac2::kMenuDynFontTex0Orig) {
                                qw[0] = u32(ac2::kMenuDynFontTex0Patched & 0xFFFFFFFFull);
                                qw[1] = u32(ac2::kMenuDynFontTex0Patched >> 32);
                            } else if (observe_tex0) {
                                ac2::HdFontsObserveHudTex0(val);
                            }
                        } else if (fix_hud_clamp && addr == 0x08u && qw[0] == 0u && qw[1] == 0u) {
                            // CLAMP_1 = 0 (REPEAT) -> 5 (CLAMP both S and T).
                            qw[0] = 5u;
                        } else if (do_aspect) {
                            if (addr == 0x04u || addr == 0x05u || addr == 0x0Cu || addr == 0x0Du) {
                                batch.push_back(VertexRef{&qw[0], &qw[0], true,
                                                          int(qw[0] & 0xFFFFu), int((qw[0] >> 16) & 0xFFFFu)});
                            } else if (addr == 0x18u || addr == 0x19u) {
                                flush();
                                ofx_gs = int(qw[0] & 0xFFFFu);
                                ofy_gs = int(qw[1] & 0xFFFFu);
                            } else if (addr == 0x40u || addr == 0x41u) {
                                flush();
                                const u64 val = u64(qw[0]) | (u64(qw[1]) << 32);
                                Anchor a = scope.id.known() ? ps2host::hud::AnchorOf(scope.id) : Anchor::kCentre;
                                if (scope.is_path2_menu) {
                                    a = Anchor::kCentre;
                                    if (g_menu_frame_vif.menu_extended && g_menu_frame_vif.has_ac_3d && scale.sx < 1.0f) {
                                        const int scax0 = int(val & 0x7FFu);
                                        const int scax1 = int((val >> 16) & 0x7FFu);
                                        if (scax1 <= 320) a = Anchor::kLeft;
                                        else if (scax0 >= 320) a = Anchor::kRight;
                                    }
                                }
                                const u64 nv = TransformScissorReg(val, scale, a);
                                qw[0] = u32(nv & 0xFFFFFFFFu);
                                qw[1] = u32(nv >> 32);
                            } else if (addr == 0x00u) {
                                flush();
                                cur_textured = (qw[0] & 0x10u) != 0;
                            } else if (addr == 0x06u || addr == 0x07u) {
                                // TEX0 change starts a new primitive group.
                                flush();
                            }
                        }
                    }
                }
            }
            flush();
        } else if (flg == 1) {
            // REGLIST format: nloop * nreg 64-bit entries, packed 2 per quadword.
            const u32 total_entries = nloop * nreg;
            const u32 data_qwords = (total_entries + 1) / 2;
            if (qi + data_qwords > qwords) break;
            u32* base = words + qi * 4;
            qi += data_qwords;
            if (!do_aspect) continue;
            for (u32 idx = 0; idx < total_entries; ++idx) {
                const u32 reg = u32((tag_hi >> (4 * (idx % nreg))) & 0xFu);
                if (reg == 0x4u || reg == 0x5u || reg == 0xCu || reg == 0xDu) {
                    u32* dw = base + idx * 2;
                    batch.push_back(VertexRef{&dw[0], &dw[0], true,
                                              int(dw[0] & 0xFFFFu), int((dw[0] >> 16) & 0xFFFFu)});
                } else if (reg == 0x0u) {
                    flush();
                }
            }
            flush();
        }
    }
    flush();
}

// ------------------------------------------------------------------ 3D overrides

void ViewScreenMatrixOverride(lifted::Context& c) {
    const u32 dst = u32(c.r[4]);
    const float cz = BitsToFloat(c.f[12]);
    const float ax = BitsToFloat(c.f[13]);
    const float ay = BitsToFloat(c.f[14]);
    const float cx = BitsToFloat(c.f[15]);
    const float cy = BitsToFloat(c.f[16]);

    // Never widen the offscreen projected shadow matrix (0x002B5900, ay = -1.0f).
    if (dst == kShadowProjMatrix) {
        F_0028AD48(c);
        return;
    }

    const AspectScale s = CurrentAspectScale();
    if (dst == kMainProjMatrix) {
        g_proj_base_m00 = cz * ax;
        g_proj_base_m11 = cz * ay;
        g_proj_valid = true;
        g_proj_applied_sx = s.sx;
        g_proj_applied_sy = s.sy;
    }

    if (s.active) {
        c.f[13] = FloatToBits(ax * s.sx);
        c.f[14] = FloatToBits(ay * s.sy);
        if (g_submenu_3d_depth > 0) {
            // F_002425B0 renders 3D AC previews with XYOFFSET=(1536, 1984), placing
            // cx=2048 at screen x=512 (192 px right of 320) and cy=2048 at y=64.
            // Keep it aligned with centered 2D menu panels.
            const float screen_x = cx - 1536.0f;
            const float screen_y = cy - 1984.0f;
            c.f[15] = FloatToBits(1536.0f + 320.0f + (screen_x - 320.0f) * s.sx);
            c.f[16] = FloatToBits(1984.0f + 112.0f + (screen_y - 112.0f) * s.sy);
        } else if (dst != kMainProjMatrix) {
            if (std::fabs(cx - 2048.0f) > 0.5f) {
                c.f[15] = FloatToBits(2048.0f + (cx - 2048.0f) * s.sx);
            }
            if (std::fabs(cy - 2048.0f) > 0.5f) {
                c.f[16] = FloatToBits(2048.0f + (cy - 2048.0f) * s.sy);
            }
        }
    }
    F_0028AD48(c);
}

void MenuViewScreenMatrixOverride(lifted::Context& c) {
    // F_001B3D90: Garage, Shop, AC Assembly, Arena, Paint, and VS Setup 3D
    // projection matrix builder (writes 0x003EFD00).
    const u32 dst = u32(c.r[4]);
    const float cz = BitsToFloat(c.f[12]);
    const float ax = BitsToFloat(c.f[13]);
    const float ay = BitsToFloat(c.f[14]);
    const float cx = BitsToFloat(c.f[15]);
    const float cy = BitsToFloat(c.f[16]);

    const u32 ra = u32(c.r[31]);
    // F_001C53B0 (Assembly) and F_001D9DA0/F_001DA448 (left sidecar previews)
    // render in fixed left-column boxes alongside the 3D AC. F_00216948 (Shop
    // Buy / Sell / Depository) renders a standalone 3D part preview whose box
    // (x=286..560) and stats straddle screen center and slide across center on
    // SPEC view, so keep F_00216948 and its panels centered together.
    const bool is_left_preview =
        (ra >= 0x001C53B0u && ra < 0x001C5700u) ||
        (ra >= 0x001D9DA0u && ra < 0x001DA700u);
    const bool is_shop_preview = (ra >= 0x00216948u && ra < 0x00216C60u);
    if (is_left_preview) {
        g_menu_frame_ee.has_ac_3d = true;
    }
    const bool edge_anchor = !is_shop_preview;

    const AspectScale s = CurrentAspectScale();
    if (dst == kMenuProjMatrix) {
        g_menu_proj_base_m00 = cz * ax;
        g_menu_proj_base_m11 = cz * ay;
        g_menu_proj_base_cx = cx;
        g_menu_proj_base_cy = cy;
        g_menu_proj_edge_anchor = edge_anchor;
        g_menu_proj_valid = true;
        g_menu_proj_applied_sx = s.sx;
        g_menu_proj_applied_sy = s.sy;
        g_last_menu_extended = MenuExtendedEnabled();
    }

    if (s.active) {
        c.f[13] = FloatToBits(ax * s.sx);
        c.f[14] = FloatToBits(ay * s.sy);
        // Scale off-center 3D viewport centers (part preview box, right-side AC)
        // to stay aligned with either extended or centered 2D menu frames.
        if (std::fabs(cx - 2048.0f) > 0.5f) {
            c.f[15] = FloatToBits(PlaceMenuProjX(cx, s.sx, edge_anchor));
        }
        if (std::fabs(cy - 2048.0f) > 0.5f) {
            c.f[16] = FloatToBits(2048.0f + (cy - 2048.0f) * s.sy);
        }
    }
    F_001B3D90(c);
}

void OpCameraFovOverride(lifted::Context& c) {
    const u32 slot = u32(c.r[4]);
    const float fov = BitsToFloat(u32(ps2host::GuestMemory().Read(slot + 0x8u, 4)));
    F_001AB6E0(c);
    g_proj_base_m00 = fov;
    g_proj_base_m11 = fov * 0.5f;
    g_proj_valid = true;
    const AspectScale s = CurrentAspectScale();
    g_proj_applied_sx = 1.0f;
    g_proj_applied_sy = 1.0f;
    ApplyLiveMainProjection(s);
}

// ------------------------------------------------------------------ HUD / UI overrides

template <std::size_t I>
void HudSlotOverride(lifted::Context& c) {
    const HudSlotMeta& m = kHudSlots[I];
    DrawScope next;
    next.mode = DrawMode::kAnchored2D;
    next.id.context = g_vs_split_depth > 0 ? kCtxHudVs : kCtxHud;
    next.id.object = m.addr;
    next.id.cell[0] = m.cell[0];
    next.id.cell[1] = m.cell[1];
    next.id.cell[2] = 0;
    next.half_x_gs = g_vs_split_depth > 0 ? kHalfXSplitGs : kHalfXFullGs;

    if (CurrentAspectScale().active) {
        ps2host::hud::Seen(next.id);
        if (ps2host::hud::Hidden(next.id)) return;
    }

    ScopedDraw guard(next);
    m.orig(c);
}

template <std::size_t I>
void VsSlotOverride(lifted::Context& c) {
    const VsSlotMeta& m = kVsSlots[I];
    DrawScope next;
    next.mode = DrawMode::kAnchored2D;
    next.id.context = kCtxHudVs;
    next.id.object = m.addr;
    next.id.cell[0] = m.cell[0];
    next.id.cell[1] = m.cell[1];
    next.id.cell[2] = 0;
    next.half_x_gs = g_vs_split_depth > 0 ? kHalfXSplitGs : kHalfXFullGs;

    if (CurrentAspectScale().active) {
        ps2host::hud::Seen(next.id);
        if (ps2host::hud::Hidden(next.id)) return;
    }

    ScopedDraw guard(next);
    m.orig(c);
}

void RadarBlipsOverride(lifted::Context& c) {
    // Group radar blips & mission boundary lines with Radar (HUD[0]) so they
    // always move together when anchored to the top-right corner or edited.
    DrawScope next;
    next.mode = DrawMode::kAnchored2D;
    next.id.context = g_vs_split_depth > 0 ? kCtxHudVs : kCtxHud;
    next.id.object = g_vs_split_depth > 0 ? 0x0011F8E8u : 0x00115CA8u;
    next.id.cell[0] = 'T';
    next.id.cell[1] = 'R';
    next.id.cell[2] = 0;
    next.half_x_gs = g_vs_split_depth > 0 ? kHalfXSplitGs : kHalfXFullGs;

    if (CurrentAspectScale().active && ps2host::hud::Hidden(next.id)) return;

    ScopedDraw guard(next);
    F_0011EA18(c);
}

void HudVsOverride(lifted::Context& c) {
    ++g_vs_split_depth;
    F_00115250(c);
    --g_vs_split_depth;
}

void HudVsSharedOverride(lifted::Context& c) {
    F_001153F0(c);
}

void HudReplayOverride(lifted::Context& c) {
    F_00115460(c);
}

void Project3DOverride(lifted::Context& c) {
    const u32 ra = u32(c.r[31]);
    const u32 pos_ptr = u32(c.r[4]);
    const u32 out_ptr = u32(c.r[5]);
    F_00123CC8(c);
    HighFpsOnLockReticleProject(ra, pos_ptr, out_ptr);
    if (g_scope.mode == DrawMode::kLockReticle3D && out_ptr != 0u) {
        ps2host::Memory& mem = ps2host::GuestMemory();
        const int x_gs = int(u32(mem.Read(out_ptr + 0x0u, 4)) & 0xFFFFFFF0u);
        const int y_gs = int(u32(mem.Read(out_ptr + 0x4u, 4)) & 0xFFFFFFF0u);
        if (x_gs >= 0 && x_gs <= 0xFFFF && y_gs >= 0 && y_gs <= 0xFFFF) {
            g_scope.has_pivot = true;
            g_scope.pivot_x_gs = x_gs;
            g_scope.pivot_y_gs = y_gs;
        }
    }
}

void LockReticleMainOverride(lifted::Context& c) {
    DrawScope next;
    next.mode = DrawMode::kLockReticle3D;
    ScopedDraw guard(next);
    if (HighFpsOnLockReticleMain(c)) return;
    F_00159080(c);
}

void LockReticleSubOverride(lifted::Context& c) {
    DrawScope next;
    next.mode = DrawMode::kLockReticle3D;
    ScopedDraw guard(next);
    F_001595D0(c);
}

void LockReticleSendOverride(lifted::Context& c) {
    if (g_scope.mode == DrawMode::kLockReticle3D) {
        F_00159C30(c);
        return;
    }
    DrawScope next;
    next.mode = DrawMode::kLockReticle3D;
    ScopedDraw guard(next);
    F_00159C30(c);
}

void TitleLoopOverride(lifted::Context& c) {
    // Wraps the entire title screen (background art, ARMORED CORE 2 logo,
    // PUSH START BUTTON prompt, copyright, and main menu wheel). Fullscreen
    // untextured fades (F_00111D00) are automatically stretched edge-to-edge.
    DrawScope next;
    next.mode = DrawMode::kAnchored2D;
    next.id.context = kCtxTitle;
    next.id.object = kAddrTitleLoop;
    next.id.cell[0] = 'M';
    next.id.cell[1] = 'C';
    next.id.cell[2] = 0;
    ScopedDraw guard(next);
    F_00107410(c);
}

void TitleMenuOverride(lifted::Context& c) {
    DrawScope next;
    next.mode = DrawMode::kAnchored2D;
    next.id.context = kCtxTitle;
    next.id.object = kAddrTitleMenu;
    next.id.cell[0] = 'B';
    next.id.cell[1] = 'C';
    next.id.cell[2] = 0;
    ScopedDraw guard(next);
    F_00106B40(c);
}

void SubMenu3DDrawOverride(lifted::Context& c) {
    ++g_submenu_3d_depth;
    F_002425B0(c);
    --g_submenu_3d_depth;
}

void SubMenu3DSubmitOverride(lifted::Context& c) {
    // 3D AC geometry from F_002425B0 is already aspect-corrected by
    // ViewScreenMatrixOverride; bypass 2D rewriting when F_00242ED8 submits
    // via F_00248778.
    DrawScope next;
    next.mode = DrawMode::kNone;
    ScopedDraw guard(next);
    ++g_submenu_3d_depth;
    F_00242ED8(c);
    --g_submenu_3d_depth;
}

void SubMenuGifSendOverride(lifted::Context& c) {
    // F_00248778 submits 2D UI sprites for Emblem Editor, Save/Load, Pilot
    // Report, and Arena Report via F_0010A980.
    if (g_submenu_3d_depth > 0 || g_scope.mode != DrawMode::kNone) {
        F_00248778(c);
        return;
    }
    DrawScope next;
    next.mode = DrawMode::kAnchored2D;
    next.id.context = kCtxMenu;
    next.id.object = u32(c.r[31]);
    next.id.cell[0] = '?';
    next.id.cell[1] = '?';
    next.id.cell[2] = 0;
    ScopedDraw guard(next);
    F_00248778(c);
}

void SplashBlitOverride(lifted::Context& c) {
    DrawScope next;
    next.mode = DrawMode::kAnchored2D;
    next.id.context = kCtxSplash;
    next.id.object = kAddrSplashBlit;
    next.id.cell[0] = 'M';
    next.id.cell[1] = 'C';
    next.id.cell[2] = 0;
    ScopedDraw guard(next);
    ++g_st255_d5a8_depth;
    F_0019EDE0(c);
    --g_st255_d5a8_depth;
}

void UiSpriteECE0Override(lifted::Context& c) {
    ++g_st255_d5a8_depth;
    F_0019ECE0(c);
    --g_st255_d5a8_depth;
}

void UiSpriteD5A8Override(lifted::Context& c) {
    if (g_st255_d5a8_depth <= 0) {
        F_0010D5A8(c);
        return;
    }
    const u32 st_ptr = u32(c.r[7]);
    u32 saved[4] = {};
    const bool patched = PatchUnitStQuad(st_ptr, kHudStFix, kHudStFix, saved);
    if (patched) ++g_hud_clamp_depth;
    F_0010D5A8(c);
    if (patched) {
        --g_hud_clamp_depth;
        RestoreStQuad(st_ptr, saved);
    }
}

void UiSpriteA0008Override(lifted::Context& c) {
    // F_00199098 submits textured 256x256 HUD message-box header sprites with
    // pre-divided /255.0f ST floats and CLAMP_1 = 0 (REPEAT). Only adjust
    // textured 256x256 calls (PRIM.TME = bit 19 of GIFtag high word t0).
    const bool textured = (u32(c.r[8]) & 0x00080000u) != 0u;
    const u32 st_ptr = u32(c.r[7]);
    if (g_st255_msgbox_depth <= 0 || !textured || !IsTex256x256(c.r[6])) {
        F_001A0008(c);
        return;
    }
    u32 saved[4] = {};
    const bool patched = PatchUnitStQuad(st_ptr, kHudStFix, kHudStFix, saved);
    if (patched) ++g_hud_clamp_depth;
    F_001A0008(c);
    if (patched) {
        --g_hud_clamp_depth;
        RestoreStQuad(st_ptr, saved);
    }
}

void FmvPlayOverride(lifted::Context& c) {
    // IPU MPEG FMVs (emulated) and native MPEG-2 video both present 4:3
    // 640x448 frames; pillarbox cleanly at native 4:3 while playing and
    // restore the player's chosen aspect ratio immediately afterward.
    const std::string saved = ps2host::Setting("aspect", "4:3");
    const bool pillarbox = saved != "4:3";
    if (pillarbox) ps2host::RunWindowAspect("4:3");
    F_00269500(c);
    ps2host::OnFmvPlaybackEnd();
    if (pillarbox && ps2host::Setting("aspect", "4:3") == "4:3") {
        ps2host::RunWindowAspect(saved);
    }
}

void MsgTextDrawOverride(lifted::Context& c) {
    DrawScope next;
    next.mode = DrawMode::kAnchored2D;
    next.id.context = kCtxMsg;
    next.id.object = kAddrMsgBoxDraw;
    next.id.cell[0] = 'B';
    next.id.cell[1] = 'C';
    next.id.cell[2] = 0;
    if (CurrentAspectScale().active) {
        ps2host::hud::Seen(next.id);
        if (ps2host::hud::Hidden(next.id)) return;
    }
    ScopedDraw guard(next);
    ac2::HdFontsEnsureMsgBox();
    F_00198D80(c);
}

void MsgBoxDrawOverride(lifted::Context& c) {
    DrawScope next;
    next.mode = DrawMode::kAnchored2D;
    next.id.context = kCtxMsg;
    next.id.object = kAddrMsgBoxDraw;
    next.id.cell[0] = 'B';
    next.id.cell[1] = 'C';
    next.id.cell[2] = 0;
    if (CurrentAspectScale().active) {
        ps2host::hud::Seen(next.id);
        if (ps2host::hud::Hidden(next.id)) return;
    }
    ScopedDraw guard(next);
    ++g_st255_msgbox_depth;
    F_00199098(c);
    --g_st255_msgbox_depth;
}

void PauseDrawOverride(lifted::Context& c) {
    DrawScope next;
    next.mode = DrawMode::kAnchored2D;
    next.id.context = kCtxPause;
    next.id.object = kAddrPauseDraw;
    next.id.cell[0] = 'M';
    next.id.cell[1] = 'C';
    next.id.cell[2] = 0;
    if (CurrentAspectScale().active) {
        ps2host::hud::Seen(next.id);
        if (ps2host::hud::Hidden(next.id)) return;
    }
    ScopedDraw guard(next);
    F_001036E0(c);
}

void HudSprite44A0Override(lifted::Context& c) {
    const u64 tex0 = c.r[6];
    ac2::HdFontsObserveHudTex0(tex0);
    const u32 st_ptr = u32(c.r[7]);
    float tw = 0.0f, th = 0.0f;
    const bool fix = HudTexDims(tex0, tw, th) && st_ptr != 0u;
    u32 saved[4] = {};
    bool patched = false;
    if (fix) {
        patched = PatchUnitStQuad(st_ptr, (tw - 1.0f) / tw, (th - 1.0f) / th, saved);
        ++g_hud_clamp_depth;
    }
    F_001144A0(c);
    if (fix) --g_hud_clamp_depth;
    if (patched) RestoreStQuad(st_ptr, saved);
}

void HudTexSetupOverride(lifted::Context& c) {
    const u64 tex0 = c.r[4];
    ac2::HdFontsObserveHudTex0(tex0);
    const u32 gp = u32(c.r[28]);
    ps2host::Memory& mem = ps2host::GuestMemory();
    const u32 old_ptr = u32(mem.Read(gp + 0xFFFFBEDCu, 4));
    F_001146D8(c);
    float tw = 0.0f, th = 0.0f;
    if (HudTexDims(tex0, tw, th) && mem.Read(old_ptr + 0x38u, 8) == 0x08ull && mem.Read(old_ptr + 0x30u, 8) == 0ull) {
        mem.Write(old_ptr + 0x30u, 5ull, 8);
    }
}

void HudGlyph4800Override(lifted::Context& c) {
    const u64 tex0 = c.r[8];
    ac2::HdFontsObserveHudTex0(tex0);
    const u32 gp = u32(c.r[28]);
    const u32 old_ptr = u32(ps2host::GuestMemory().Read(gp + 0xFFFFBEDCu, 4));
    F_00114800(c);
    if (IsTex256x256(tex0)) FixHudSpriteStPacket(old_ptr);
}

void HudGlyph4A98Override(lifted::Context& c) {
    const u64 tex0 = c.r[8];
    ac2::HdFontsObserveHudTex0(tex0);
    const u32 gp = u32(c.r[28]);
    const u32 old_ptr = u32(ps2host::GuestMemory().Read(gp + 0xFFFFBEDCu, 4));
    F_00114A98(c);
    if (IsTex256x256(tex0)) FixHudSpriteStPacket(old_ptr);
}

void MenuHeaderTextOverride(lifted::Context& c) {
    ++g_menu_header_text_depth;
    F_00232B90(c);
    --g_menu_header_text_depth;
}

void ArenaRankDrawOverride(lifted::Context& c) {
    // F_00257710 draws "RANK" and the rank number from the 128x128 Arena rank
    // sheet (TBP=0x3040). Its 4-byte {u, v, w, h} tables store w=21 on the
    // 20-texel-stride single-digit cells (0x00427CF8, ranks 0..9) and w=17 on
    // the 16-texel-stride double-digit cells (0x00427D20, digits 0..9), causing
    // both UV and screen width to overrun by 1 texel into the adjacent digit
    // (and past u=128 on double digits 1 and 9). Trim w by 1 during the call
    // and restore guest memory afterward.
    ps2host::Memory& mem = ps2host::GuestMemory();
    const s32 rank = s32(u32(c.r[4]));
    u32 patched_addrs[2] = {};
    u8 saved_vals[2] = {};
    int patched_count = 0;

    auto patch_w = [&](u32 w_addr, u8 expected, u8 fixed) {
        for (int i = 0; i < patched_count; ++i) {
            if (patched_addrs[i] == w_addr) return;
        }
        const u8 cur = u8(mem.Read(w_addr, 1));
        if (cur == expected) {
            mem.Write(w_addr, fixed, 1);
            patched_addrs[patched_count] = w_addr;
            saved_vals[patched_count] = cur;
            ++patched_count;
        }
    };

    if (rank >= 0 && rank < 10) {
        patch_w(kArenaRankSingleTable + u32(rank) * 4u + 2u, 21u, 20u);
    } else if (rank >= 10 && rank < 100) {
        patch_w(kArenaRankDoubleTable + u32(rank / 10) * 4u + 2u, 17u, 16u);
        patch_w(kArenaRankDoubleTable + u32(rank % 10) * 4u + 2u, 17u, 16u);
    }

    F_00257710(c);

    for (int i = patched_count - 1; i >= 0; --i) {
        mem.Write(patched_addrs[i], saved_vals[i], 1);
    }
}

// ------------------------------------------------------------------ GIF DMA interceptors

void RewriteAndCallGifDma(u32 guest_addr, u32 qwc, const DrawScope& scope, void (*orig)(lifted::Context&),
                          lifted::Context& c, bool fix_hud_clamp = false, bool fix_menu_header_uv = false,
                          bool patch_dyn_font_tex0 = false, bool observe_tex0 = false) {
    const AspectScale s = CurrentAspectScale();
    const bool need_aspect = s.active && scope.mode != DrawMode::kNone;
    if ((!need_aspect && !fix_hud_clamp && !fix_menu_header_uv && !patch_dyn_font_tex0 && !observe_tex0) || qwc == 0 || qwc > 4096u) {
        orig(c);
        return;
    }

    const u32 byte_size = qwc * 16u;
    u8* raw = ps2host::GuestMemory().Translate(guest_addr, byte_size);
    if (!raw) {
        orig(c);
        return;
    }

    static thread_local std::vector<u32> saved;
    const u32 word_count = qwc * 4u;
    saved.resize(word_count);
    std::memcpy(saved.data(), raw, byte_size);

    u32* words = reinterpret_cast<u32*>(raw);
    RewriteGifStream(words, word_count, s, scope, need_aspect, fix_hud_clamp, fix_menu_header_uv, patch_dyn_font_tex0, observe_tex0);
    orig(c);

    // Restore original guest memory so cached/reused buffers are never mutated.
    std::memcpy(raw, saved.data(), byte_size);
}

void GifSprSendOverride(lifted::Context& c) {
    // F_0010A980(a0 = scratchpad addr, a1 = qwc)
    const bool fix_clamp = g_hud_clamp_depth > 0;
    const bool patch_dyn_font = ac2::HdFontsInDynamicText();
    const bool observe_tex0 = ac2::HdFontsNeedsMenuAtlas();
    if (g_scope.mode == DrawMode::kNone && !fix_clamp && !patch_dyn_font && !observe_tex0) {
        F_0010A980(c);
        return;
    }
    const u32 addr = u32(c.r[4]);
    const u32 qwc = u32(c.r[5]);
    // F_0010A980 sets bit 31 (SPR) on MADR, so guest address is in scratchpad (0x70000000 | (addr & 0x3FFF)).
    const u32 spr_addr = 0x70000000u | (addr & 0x3FFFu);
    RewriteAndCallGifDma(spr_addr, qwc, g_scope, F_0010A980, c, fix_clamp, false, patch_dyn_font, observe_tex0);
}

void MenuGifSendOverride(lifted::Context& c) {
    // F_00232688(a0 = qwc): sends from scratchpad buffer *(gp + 0xFFFFB940 + idx*4).
    const AspectScale s = CurrentAspectScale();
    const bool fix_header_uv = g_menu_header_text_depth > 0;
    const bool patch_dyn_font = ac2::HdFontsInDynamicText();
    const bool observe_tex0 = ac2::HdFontsNeedsMenuAtlas();
    if (!s.active && !fix_header_uv && !patch_dyn_font && !observe_tex0) {
        F_00232688(c);
        return;
    }
    const u32 qwc = u32(c.r[4]);
    const u32 gp = u32(c.r[28]);
    ps2host::Memory& mem = ps2host::GuestMemory();
    const u32 idx = u32(mem.Read(gp + kGpMenuBufIdx, 4));
    const u32 buf = u32(mem.Read(gp + kGpMenuBufTable + (idx << 2), 4));
    const u32 spr_addr = 0x70000000u | (buf & 0x3FFFu);

    DrawScope menu_scope;
    menu_scope.mode = DrawMode::kAnchored2D;
    menu_scope.id.context = kCtxMenu;
    menu_scope.id.object = u32(c.r[31]);  // caller function differentiates menu panels in F10 editor
    menu_scope.id.cell[0] = '?';
    menu_scope.id.cell[1] = '?';
    menu_scope.id.cell[2] = 0;

    RewriteAndCallGifDma(spr_addr, qwc, menu_scope, F_00232688, c, false, fix_header_uv, patch_dyn_font, observe_tex0);
}

void MenuGifRegOverride(lifted::Context& c) {
    // F_00232440(a0 = GS reg addr, a1 = 64-bit value): menu register write.
    const AspectScale s = CurrentAspectScale();
    const u32 reg = u32(c.r[4]);
    if (reg == 0x06u && ac2::HdFontsNeedsMenuAtlas()) {
        ac2::HdFontsObserveHudTex0(c.r[5]);
    }
    if (s.active && (reg == 0x40u || reg == 0x41u)) {
        // SCISSOR_1 / SCISSOR_2 in menus: transform sub-region clip boxes to match centered menu UI.
        c.r[5] = TransformScissorReg(c.r[5], s, Anchor::kCentre);
    }
    F_00232440(c);
}

void PublishMenuFrameToVif() {
    g_menu_frame_ee.menu_extended = MenuExtendedEnabled();
    ps2host::Vif1Run([snap = g_menu_frame_ee]() mutable {
        g_menu_frame_vif = std::move(snap);
    });
}

void MenuVifKick1Override(lifted::Context& c) {
    PublishMenuFrameToVif();
    F_001ED3C0(c);
}

void MenuVifKick2Override(lifted::Context& c) {
    PublishMenuFrameToVif();
    F_001ED288(c);
}

void MenuFrameStartOverride(lifted::Context& c) {
    g_menu_frame_ee.Reset();
    const bool ext = MenuExtendedEnabled();
    g_menu_frame_ee.menu_extended = ext;
    ps2host::Vif1Run([ext] {
        g_menu_frame_vif.Reset();
        g_menu_frame_vif.menu_extended = ext;
    });
    WidescreenOnFrame();
    F_001EC3A0(c);
}

u32 MenuSpriteWritePtr() {
    return u32(ps2host::GuestMemory().Read(kMenuDmaStateAddr + 0x2C0u, 4));
}

u32 FindMenuWindowStruct(u32 win_id) {
    ps2host::Memory& mem = ps2host::GuestMemory();
    for (u32 i = 0; i < 128u; ++i) {
        const u32 ptr = u32(mem.Read(kMenuWinTableAddr + i * 4u, 4));
        if (ptr != 0u && u32(mem.Read(ptr, 4)) == win_id) {
            return ptr;
        }
    }
    return 0u;
}

void RecordMenuWindowDraw(lifted::Context& c, void (*orig)(lifted::Context&)) {
    const u32 win_id = u32(c.r[4]);
    const u32 s0 = FindMenuWindowStruct(win_id);
    const u32 lo = MenuSpriteWritePtr();
    orig(c);
    const u32 hi = MenuSpriteWritePtr();
    if (s0 == 0u || hi <= lo) return;

    ps2host::Memory& mem = ps2host::GuestMemory();
    // Live animated inner X bounds (+0xA0/+0xB0) split 3-slice kExtendBar caps
    // cleanly on the current frame. Resting target bounds (+0x10..+0x1C) stay
    // invariant while F_001B5360/F_001B62C0/F_001B6C30 expand windows from
    // center on open and stretch them past the screen edges on close; using
    // them for classification keeps closing split footers (e.g. Shop 0..480)
    // from falsely setting has_full_footer and shifting Credits text to kLeft.
    const float cur_mid_x0 = BitsToFloat(u32(mem.Read(s0 + 0xA0u, 4)));
    const float cur_mid_x1 = BitsToFloat(u32(mem.Read(s0 + 0xB0u, 4)));
    const float mid_x0 = BitsToFloat(u32(mem.Read(s0 + 0x10u, 4)));
    // Window Y coordinates in 0x01D1DA00 are in 448-line frame coords; F_001B9228
    // halves them (<< 3 instead of << 4) into 224-line GS field coords.
    const float y0 = BitsToFloat(u32(mem.Read(s0 + 0x14u, 4))) * 0.5f;
    const float mid_x1 = BitsToFloat(u32(mem.Read(s0 + 0x18u, 4)));
    const float y1 = BitsToFloat(u32(mem.Read(s0 + 0x1Cu, 4))) * 0.5f;
    const float left_w = BitsToFloat(u32(mem.Read(s0 + 0x48u, 4)));
    const float right_w = BitsToFloat(u32(mem.Read(s0 + 0x4Cu, 4)));
    const float full_x0 = mid_x0 - left_w;
    const float full_x1 = mid_x1 + right_w;

    MenuPacketSpan sp;
    sp.lo = lo;
    sp.hi = hi;
    sp.mid_x0_gs = kOfxMainGs + int(std::lround(cur_mid_x0 * 16.0f));
    sp.mid_x1_gs = kOfxMainGs + int(std::lround(cur_mid_x1 * 16.0f));

    if (y0 >= 188.0f && full_x0 <= 64.0f && full_x1 >= 576.0f) {
        // Full-width bottom footer / description bar.
        sp.kind = MenuSpanKind::kExtendBar;
        g_menu_frame_ee.has_full_footer = true;
    } else if (y0 >= 188.0f) {
        // Split bottom footer (e.g. description + Credits boxes): stay centered
        // together with footer text so side-by-side footer boxes never detach.
        sp.kind = MenuSpanKind::kAnchorCentre;
    } else if (y1 <= 24.0f) {
        // Top header row: left title badge, extending middle bar, or right badge.
        if (full_x0 <= 280.0f && full_x1 >= 320.0f) {
            sp.kind = MenuSpanKind::kExtendBar;
        } else if (full_x1 <= 260.0f) {
            sp.kind = MenuSpanKind::kAnchorLeft;
        } else if (full_x0 >= 320.0f) {
            sp.kind = MenuSpanKind::kAnchorRight;
        } else {
            sp.kind = MenuSpanKind::kAnchorCentre;
        }
    } else if (full_x0 < 280.0f && full_x1 > 360.0f) {
        // Centered modal popup / wide form panel crossing screen center.
        sp.kind = MenuSpanKind::kAnchorCentre;
        g_menu_frame_ee.modal_rects.push_back(MenuRect{full_x0, y0, full_x1, y1});
    } else {
        // Left or right body panel: anchors cleanly outward on 3D AC hangar screens.
        // Edit Color's RGB panel (40..316) and 5th swatch (264..316) end at x=316,
        // still within the left half of the 640px canvas.
        sp.kind = MenuSpanKind::kBodyBox;
        if (full_x1 <= 320.0f) sp.body_anchor = Anchor::kLeft;
        else if (full_x0 >= 320.0f) sp.body_anchor = Anchor::kRight;
        else sp.body_anchor = Anchor::kCentre;
    }
    g_menu_frame_ee.spans.push_back(sp);
}

void MenuWin3SliceOverride(lifted::Context& c) { RecordMenuWindowDraw(c, F_001B57D0); }
void MenuWinBorderOverride(lifted::Context& c) { RecordMenuWindowDraw(c, F_001B6580); }
void MenuWinAltOverride(lifted::Context& c) { RecordMenuWindowDraw(c, F_001B6ED8); }

void MenuStringDrawOverride(lifted::Context& c) {
    // F_001B9EE8 emits one VIF1 packet per glyph via F_001B9228. Record the
    // full string's horizontal extent [start_x, end_x] as one span so glyphs
    // belonging to a single label are never split across different anchors.
    const u32 arg_ptr = u32(c.r[4]);
    ps2host::Memory& mem = ps2host::GuestMemory();
    const float start_x = (arg_ptr != 0u) ? BitsToFloat(u32(mem.Read(arg_ptr, 4))) : 0.0f;
    const u32 lo = MenuSpriteWritePtr();
    F_001B9EE8(c);
    const u32 hi = MenuSpriteWritePtr();
    if (arg_ptr == 0u || hi <= lo) return;
    const float end_x = BitsToFloat(u32(mem.Read(kMenuTextCursorXAddr, 4)));
    MenuPacketSpan sp;
    sp.lo = lo;
    sp.hi = hi;
    sp.kind = MenuSpanKind::kTextSpan;
    sp.text_x0 = std::min(start_x, end_x);
    sp.text_x1 = std::max(start_x, end_x);
    g_menu_frame_ee.spans.push_back(sp);
}

void MenuTileDrawOverride(lifted::Context& c) {
    // Assembly's warnings (OVER WEIGHT, EQUIPMENT INCOMPLETE, ...) are too wide
    // for one 256 texel sprite, so the game draws each as two tiles, 308..564 and
    // 564..616. On its own the second one looks like a right-side panel, so keep
    // both centred over the AC (#109).
    const u32 slot = u32(c.r[4]);
    const u32 lo = MenuSpriteWritePtr();
    F_001BBAD8(c);
    const u32 hi = MenuSpriteWritePtr();
    if (hi <= lo) return;
    ps2host::Memory& mem = ps2host::GuestMemory();
    for (u32 i = 0; i < 20u; ++i) {
        const u32 ptr = u32(mem.Read(kMenuTileTableAddr + i * 4u, 4));
        if (ptr == 0u || u32(mem.Read(ptr + 0x64u, 4)) != slot) continue;
        const float x0 = BitsToFloat(u32(mem.Read(ptr + 0x10u, 4)));
        if (x0 == 308.0f || x0 == 564.0f) {
            g_menu_frame_ee.spans.push_back(MenuPacketSpan{lo, hi, MenuSpanKind::kAnchorCentre});
        }
        return;
    }
}

void MenuVignette1Override(lifted::Context& c) {
    const u32 lo = MenuSpriteWritePtr();
    F_001FEAE0(c);
    const u32 hi = MenuSpriteWritePtr();
    if (hi > lo) g_menu_frame_ee.spans.push_back(MenuPacketSpan{lo, hi, MenuSpanKind::kStretch});
}

void MenuVignette2Override(lifted::Context& c) {
    const u32 lo = MenuSpriteWritePtr();
    F_001FECA0(c);
    const u32 hi = MenuSpriteWritePtr();
    if (hi > lo) g_menu_frame_ee.spans.push_back(MenuPacketSpan{lo, hi, MenuSpanKind::kStretch});
}

void MenuAcDrawOverride(lifted::Context& c) {
    g_menu_frame_ee.has_ac_3d = true;
    F_001DFCB0(c);
}

void Path2MenuFilter(u32* words, u32 count, u32 from) {
    if (count < 4) return;
    // Fast skip for pure IMAGE uploads (texture/CLUT transfers over DIRECT/DIRECTHL):
    // RewriteGifStream leaves IMAGE payloads untouched, so avoid aspect lookup & scan.
    const u64 tag_lo = u64(words[0]) | (u64(words[1]) << 32);
    const u32 flg = u32((tag_lo >> 58) & 3u);
    if (flg >= 2u) {
        const u32 nloop = u32(tag_lo & 0x7FFFu);
        if ((1u + nloop) * 4u >= count) return;
    }
    const AspectScale s = CurrentAspectScale();
    const bool observe_tex0 = ac2::HdFontsNeedsMenuAtlas();
    if (!s.active && !observe_tex0) return;
    DrawScope p2_scope;
    p2_scope.mode = DrawMode::kAnchored2D;
    p2_scope.id.context = kCtxMenuPath2;
    p2_scope.id.object = kCtxMenuPath2;
    p2_scope.id.cell[0] = '?';
    p2_scope.id.cell[1] = '?';
    p2_scope.id.cell[2] = 0;
    p2_scope.is_path2_menu = true;
    p2_scope.menu_span = g_menu_frame_vif.spans.empty() ? nullptr : g_menu_frame_vif.FindSpan(from);
    RewriteGifStream(words, count, s, p2_scope, s.active, false, false, false, observe_tex0);
}

// ------------------------------------------------------------------ Registration helpers

template <std::size_t... Is>
void RegisterHudSlots(std::index_sequence<Is...>) {
    (ps2host::Override(kHudSlots[Is].addr, HudSlotOverride<Is>, "AC2 widescreen HUD slot"), ...);
}

template <std::size_t... Is>
void RegisterVsSlots(std::index_sequence<Is...>) {
    (ps2host::Override(kVsSlots[Is].addr, VsSlotOverride<Is>, "AC2 widescreen VS HUD slot"), ...);
}

const std::vector<std::string> kAspectValues = {"4:3", "16:10", "16:9", "21:9", "32:9", "auto"};
const std::vector<std::string> kAspectLabels = {"4:3", "16:10", "16:9", "21:9", "32:9", "AUTO (FILL)"};

int CurrentAspectIndex() {
    const std::string cur = ps2host::Setting("aspect", "4:3");
    for (std::size_t i = 0; i < kAspectValues.size(); ++i) {
        if (cur == kAspectValues[i]) return int(i);
    }
    return int(kAspectValues.size() - 1);
}

}  // namespace

void WidescreenOnFrame() {
    SyncHdFontsFromSettings();
    if (HudCornersEnabled() != g_last_hud_corners) {
        ApplyHudGameConfig();
    }
    ps2host::hud::EditorInput();
    ApplyLiveMainProjection(CurrentAspectScale());
}

void ApplyHudLayout() { ApplyHudGameConfig(); }

void RegisterWidescreenOverrides() {
    ApplyHudGameConfig();

    // 3D projection hooks.
    ps2host::Override(kAddrViewScreenMatrix, ViewScreenMatrixOverride, "AC2 arbitrary aspect 3D projection");
    ps2host::Override(kAddrMenuViewScreenMatrix, MenuViewScreenMatrixOverride, "AC2 arbitrary aspect menu 3D projection");
    ps2host::Override(kAddrOpCameraFov, OpCameraFovOverride, "AC2 arbitrary aspect cutscene FOV");

    // In-game HUD & UI hooks.
    RegisterHudSlots(std::make_index_sequence<sizeof(kHudSlots) / sizeof(kHudSlots[0])>{});
    RegisterVsSlots(std::make_index_sequence<sizeof(kVsSlots) / sizeof(kVsSlots[0])>{});
    ps2host::Override(kAddrRadarBlips, RadarBlipsOverride, "AC2 widescreen radar blips and area bounds");
    ps2host::Override(kAddrHudVs, HudVsOverride, "AC2 widescreen VS split-screen HUD");
    ps2host::Override(kAddrHudVsShared, HudVsSharedOverride, "AC2 widescreen VS shared HUD");
    ps2host::Override(kAddrHudReplay, HudReplayOverride, "AC2 widescreen replay HUD");
    ps2host::Override(kAddrProject3D, Project3DOverride, "AC2 widescreen 3D-to-2D reticle pivot capture");
    ps2host::Override(kAddrLockReticleMain, LockReticleMainOverride, "AC2 widescreen target lock-on reticles");
    ps2host::Override(kAddrLockReticleSub, LockReticleSubOverride, "AC2 widescreen secondary lock reticles");
    ps2host::Override(kAddrLockReticleSend, LockReticleSendOverride, "AC2 widescreen 3D lock-on reticle sprites");
    ps2host::Override(kAddrMsgTextDraw, MsgTextDrawOverride, "AC2 widescreen message box text");
    ps2host::Override(kAddrMsgBoxDraw, MsgBoxDrawOverride, "AC2 widescreen message box frame");
    ps2host::Override(kAddrPauseDraw, PauseDrawOverride, "AC2 widescreen pause menu");
    ps2host::Override(kAddrTitleLoop, TitleLoopOverride, "AC2 widescreen title screen");
    ps2host::Override(kAddrTitleMenu, TitleMenuOverride, "AC2 widescreen title menu");
    ps2host::Override(kAddrSplashBlit, SplashBlitOverride, "AC2 widescreen splash and loading screens");
    ps2host::Override(kAddrFmvPlay, FmvPlayOverride, "AC2 native 4:3 pillarboxing during FMV playback");

    // HUD / Menu UI text UV and clamp precision fixes.
    ps2host::Override(kAddrUiSpriteD5A8, UiSpriteD5A8Override, "AC2 UI: exact 1/256 ST divisor and CLAMP wrap for F_0019ECE0/EDE0");
    ps2host::Override(kAddrUiSpriteECE0, UiSpriteECE0Override, "AC2 UI: flag F_0019ECE0 /255.0f ST divisor fix");
    ps2host::Override(kAddrUiSpriteA0008, UiSpriteA0008Override, "AC2 MESSAGE box: exact 1/256 ST divisor and CLAMP wrap");
    ps2host::Override(kAddrHudSprite44A0, HudSprite44A0Override, "AC2 HUD: exact 1/256 ST divisor and CLAMP wrap");
    ps2host::Override(kAddrHudTexSetup, HudTexSetupOverride, "AC2 HUD: CLAMP wrap on 256x256 HUD sheets");
    ps2host::Override(kAddrHudGlyph4800, HudGlyph4800Override, "AC2 HUD: exact 1/256 ST divisor for glyph sprites");
    ps2host::Override(kAddrHudGlyph4A98, HudGlyph4A98Override, "AC2 HUD: exact 1/256 ST divisor for scaled HUD sprites");
    ps2host::Override(kAddrMenuHeaderText, MenuHeaderTextOverride, "AC2 menu: fix +1 texel UV bleed on header text");
    ps2host::Override(kAddrArenaRankDraw, ArenaRankDrawOverride, "AC2 Arena: fix +1 texel UV bleed on rank digits");

    // GIF PATH3 and PATH2 hooks.
    ps2host::Override(kAddrGifSprSend, GifSprSendOverride, "AC2 widescreen HUD/2D GIF PATH3 rewrite");
    ps2host::Override(kAddrMenuGifSend, MenuGifSendOverride, "AC2 widescreen menu GIF PATH3 rewrite");
    ps2host::Override(kAddrMenuGifReg, MenuGifRegOverride, "AC2 widescreen menu scissor rewrite");
    ps2host::Override(kAddrSubMenu3DDraw, SubMenu3DDrawOverride, "AC2 widescreen submenu 3D AC projection");
    ps2host::Override(kAddrSubMenu3DSubmit, SubMenu3DSubmitOverride, "AC2 widescreen submenu 3D AC submit");
    ps2host::Override(kAddrSubMenuGifSend, SubMenuGifSendOverride, "AC2 widescreen submenu 2D GIF PATH3 rewrite");
    ps2host::Override(kAddrMenuFrameStart, MenuFrameStartOverride, "AC2 widescreen menu frame start");
    ps2host::Override(kAddrMenuVifKick1, MenuVifKick1Override, "AC2 widescreen menu VIF1 kick 1 snapshot");
    ps2host::Override(kAddrMenuVifKick2, MenuVifKick2Override, "AC2 widescreen menu VIF1 kick 2 snapshot");
    ps2host::Override(kAddrMenuWin3Slice, MenuWin3SliceOverride, "AC2 widescreen menu 3-slice window");
    ps2host::Override(kAddrMenuWinBorder, MenuWinBorderOverride, "AC2 widescreen menu bordered window");
    ps2host::Override(kAddrMenuWinAlt, MenuWinAltOverride, "AC2 widescreen menu alt window");
    ps2host::Override(kAddrMenuStringDraw, MenuStringDrawOverride, "AC2 widescreen menu string span grouping");
    ps2host::Override(kAddrMenuTileDraw, MenuTileDrawOverride, "AC2 widescreen Assembly warnings");
    ps2host::Override(kAddrMenuVignette1, MenuVignette1Override, "AC2 widescreen menu backdrop vignette");
    ps2host::Override(kAddrMenuVignette2, MenuVignette2Override, "AC2 widescreen menu clipped backdrop vignette");
    ps2host::Override(kAddrMenuAcDraw, MenuAcDrawOverride, "AC2 widescreen garage 3D AC detection");
    ps2host::SetPath2Filter(Path2MenuFilter);
    ps2host::SetPath2FilterActive([] { return CurrentAspectScale().active; });

    // PC Settings (F1 / L3+R3) options for arbitrary aspect ratio and HUD corner layout.
    ps2host::PortOption aspect_opt;
    aspect_opt.page = "DISPLAY";
    aspect_opt.name = "ASPECT RATIO";
    aspect_opt.help =
        "Screen ratio scaling: 4:3, 16:10, 16:9, 21:9, 32:9, or AUTO (fill any window aspect ratio). "
        "Any custom W:H also works in pc_settings.ini.";
    aspect_opt.values = kAspectLabels;
    aspect_opt.now = CurrentAspectIndex;
    aspect_opt.set = [](int i) {
        if (i >= 0 && i < int(kAspectValues.size())) {
            ps2host::SetWindowAspect(kAspectValues[std::size_t(i)]);
        }
    };

    ps2host::PortOption hud_layout_opt;
    hud_layout_opt.page = "DISPLAY";
    hud_layout_opt.name = "HUD LAYOUT";
    hud_layout_opt.help =
        "CORNERS pushes outer in-game HUD elements (AP, Energy, Radar, Weapon, Heat) to the screen corners; "
        "CENTERED keeps them in the 4:3 safe area. Press F10 in-game to customize individual elements.";
    hud_layout_opt.values = {"CORNERS", "CENTERED"};
    hud_layout_opt.now = [] { return HudCornersEnabled() ? 0 : 1; };
    hud_layout_opt.set = [](int i) {
        ps2host::SetSetting("hud_layout", i == 1 ? "centered" : "corners");
        ApplyHudGameConfig();
    };

    ps2host::PortOption menu_layout_opt;
    menu_layout_opt.page = "DISPLAY";
    menu_layout_opt.name = "MENU LAYOUT";
    menu_layout_opt.help =
        "EXTENDED stretches menu header/footer bars across the full width and anchors Garage/Assembly panels to the edges; "
        "CENTERED keeps menu panels in the 4:3 safe area.";
    menu_layout_opt.values = {"EXTENDED", "CENTERED"};
    menu_layout_opt.now = [] { return MenuExtendedEnabled() ? 0 : 1; };
    menu_layout_opt.set = [](int i) {
        ps2host::SetSetting("menu_layout", i == 1 ? "centered" : "extended");
    };

    ps2host::AddPortOptions({aspect_opt, hud_layout_opt, menu_layout_opt});
}

}  // namespace ac2
