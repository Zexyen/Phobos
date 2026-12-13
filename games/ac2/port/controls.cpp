/*
 * Armored Core 2: Modern (AC6-style) twin-stick controller layout.
 *
 * AC2 separates menu input (F_001ECF58, F_00235D00, F_00268EA0, and the pause
 * menu F_001030A0) from live AC gameplay input, which always enters through
 * F_00138AB8(player, buttons). Each AC struct (0x002BB8F0 + player * 0x38E0)
 * stores its 14 active-high PS2 button masks at +0x730..+0x74A (populated from
 * the player's AC2 Key Config in F_00145180).
 *
 * By capturing the raw controller state in SetControllerFilter without mutating
 * it, every menu and pause screen keeps normal PS2 controls, while F_00138AB8
 * translates controller sticks and buttons into AC2's gameplay actions when
 * controller_layout=modern is enabled.
 */

#include "controls.h"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

#include "ps2host/bindings.h"
#include "ps2host/host.h"
#include "ps2host/memory.h"
#include "ps2host/run.h"
#include "ps2host/settings.h"

extern void F_00138AB8(lifted::Context& c);

namespace ac2 {
namespace {

constexpr u32 kAcInputUpdateAddr = 0x00138AB8u;
constexpr u32 kAcArrayBase = 0x002BB8F0u;
constexpr u32 kAcStructStride = 0x38E0u;
constexpr u32 kAcActionMasksOffset = 0x730u;

constexpr u32 kGameStateBase = 0x002B67D0u;
constexpr u32 kInputLockedOffset = 0x11Cu;
constexpr u32 kMissionStateOffset = 0x11Du;
constexpr u32 kGameModeOffset = 0x132u;

// Live-player call sites of F_00138AB8 (excludes replay playback call sites).
constexpr u32 kRaSingleMain = 0x001089DCu;
constexpr u32 kRaSingleInit = 0x00108740u;
constexpr u32 kRaVsInit = 0x00109418u;
constexpr u32 kRaVsMain = 0x00109B78u;

// Digital conversion deadzone around 0x80 (~22% of half-range; SDL already
// applies a 12.5% inner deadzone).
constexpr int kStickCenter = 0x80;
constexpr int kStickThreshold = 0x1C;
// Trigger pull threshold (matches window_display.cpp's 25% travel threshold).
constexpr u8 kTriggerThreshold = 64;

constexpr u32 kPorts = 2;

struct CapturedPad {
    ps2host::HostPadState state{};
    u64 frame = 0;
    bool valid = false;
};

CapturedPad g_captured[kPorts];

bool ModernLayoutEnabled() { return ps2host::Setting("controller_layout", "classic") == "modern"; }

bool InvertLookYEnabled() { return ps2host::SettingOn("invert_look_y", false); }

void CaptureController(ps2host::HostPadState* pad) {
    if (!pad || pad->port >= kPorts) return;
    CapturedPad& slot = g_captured[pad->port];
    const u64 frame = ps2host::FrameNumber();
    if (ps2host::PcMenuOpen()) {
        slot = CapturedPad{};
        return;
    }
    if (!slot.valid || slot.frame != frame) {
        slot.state = *pad;
        slot.frame = frame;
        slot.valid = true;
        return;
    }
    // Multiple controllers assigned to the same port: merge just like dbc.cpp.
    slot.state.buttons |= pad->buttons;
    slot.state.l2 = std::max(slot.state.l2, pad->l2);
    slot.state.r2 = std::max(slot.state.r2, pad->r2);
    bool centred = true;
    for (int i = 0; i < 4; ++i)
        centred = centred && std::abs(int(slot.state.sticks[i]) - kStickCenter) <= 0x10;
    if (centred) {
        for (int i = 0; i < 4; ++i) slot.state.sticks[i] = pad->sticks[i];
    }
}

bool IsLivePlayerCallSite(u32 ra) {
    return ra == kRaSingleMain || ra == kRaSingleInit || ra == kRaVsInit || ra == kRaVsMain;
}

ActionMasks ReadActionMasks(ps2host::Memory& mem, u32 player) {
    const u32 base = kAcArrayBase + player * kAcStructStride + kAcActionMasksOffset;
    ActionMasks a;
    a.forward = u16(mem.Read(base + 0x00u, 2));
    a.back = u16(mem.Read(base + 0x02u, 2));
    a.turn_left = u16(mem.Read(base + 0x04u, 2));
    a.turn_right = u16(mem.Read(base + 0x06u, 2));
    a.change_weapon = u16(mem.Read(base + 0x08u, 2));
    a.boost = u16(mem.Read(base + 0x0Au, 2));
    a.fire_weapon = u16(mem.Read(base + 0x0Cu, 2));
    a.event_blade = u16(mem.Read(base + 0x0Eu, 2));
    a.strafe_left = u16(mem.Read(base + 0x10u, 2));
    a.strafe_right = u16(mem.Read(base + 0x12u, 2));
    a.look_up = u16(mem.Read(base + 0x14u, 2));
    a.look_down = u16(mem.Read(base + 0x16u, 2));
    a.extension = u16(mem.Read(base + 0x18u, 2));
    a.over_boost = u16(mem.Read(base + 0x1Au, 2));
    return a;
}

void ModernAcInputOverride(lifted::Context& c) {
    const u32 player = u32(c.r[4]);
    const u32 ra = u32(c.r[31]);
    if (!ModernLayoutEnabled() || ps2host::PcMenuOpen() || player >= kPorts || !IsLivePlayerCallSite(ra)) {
        F_00138AB8(c);
        return;
    }

    ps2host::Memory& mem = ps2host::GuestMemory();
    const s8 game_mode = s8(mem.Read(kGameStateBase + kGameModeOffset, 1));
    const bool human = (player == 0 && game_mode != 1) || (player == 1 && game_mode == 3);
    const bool input_locked = s8(mem.Read(kGameStateBase + kInputLockedOffset, 1)) != 0;
    const u8 mission_state = u8(mem.Read(kGameStateBase + kMissionStateOffset, 1));
    const bool mission_ending = u8(mission_state - 3u) < 3u;
    if (!human || input_locked || mission_ending) {
        F_00138AB8(c);
        return;
    }

    const CapturedPad& cap = g_captured[player];
    const u64 frame = ps2host::FrameNumber();
    if (!cap.valid || frame < cap.frame || (frame - cap.frame) > 2u) {
        F_00138AB8(c);
        return;
    }

    const ActionMasks actions = ReadActionMasks(mem, player);
    const u16 buttons_in = u16(c.r[5]);
    // Keep keyboard/scripted inputs intact; replace only the controller's buttons.
    const u16 non_controller = u16(buttons_in & ~cap.state.buttons);
    const u16 modern = MapModernController(cap.state, actions, InvertLookYEnabled());
    c.r[5] = u64(non_controller | modern);

    F_00138AB8(c);
}

}  // namespace

u16 MapModernController(const ps2host::HostPadState& raw, const ActionMasks& a, bool invert_look_y) {
    using namespace ps2host::bindings;
    u16 out = 0;

    // Left Stick (sticks[2]=X, sticks[3]=Y): movement and strafing.
    const int lx = int(raw.sticks[2]) - kStickCenter;
    const int ly = int(raw.sticks[3]) - kStickCenter;
    if (ly < -kStickThreshold) out |= a.forward;
    if (ly > kStickThreshold) out |= a.back;
    if (lx < -kStickThreshold) out |= a.strafe_left;
    if (lx > kStickThreshold) out |= a.strafe_right;

    // Right Stick (sticks[0]=X, sticks[1]=Y): turn and vertical look.
    const int rx = int(raw.sticks[0]) - kStickCenter;
    const int ry = int(raw.sticks[1]) - kStickCenter;
    if (rx < -kStickThreshold) out |= a.turn_left;
    if (rx > kStickThreshold) out |= a.turn_right;
    if (ry < -kStickThreshold) out |= invert_look_y ? a.look_down : a.look_up;
    if (ry > kStickThreshold) out |= invert_look_y ? a.look_up : a.look_down;

    // Triggers and shoulders (AC6 TYPE A):
    // R2 = Fire Weapon, L2 = Event/Blade, R1 = Change Weapon, L1 = Extension.
    const bool r2 = (raw.buttons & Bit(kR2)) != 0 || raw.r2 > kTriggerThreshold;
    const bool l2 = (raw.buttons & Bit(kL2)) != 0 || raw.l2 > kTriggerThreshold;
    if (r2) out |= a.fire_weapon;
    if (l2) out |= a.event_blade;
    if (raw.buttons & Bit(kR1)) out |= a.change_weapon;
    if (raw.buttons & Bit(kL1)) out |= a.extension;

    // Face buttons (AC6 TYPE A):
    // Cross (Jump/Ascend) and Circle (Boost) = Boost; Triangle (Access) = Event/Blade.
    if (raw.buttons & (Bit(kCross) | Bit(kCircle))) out |= a.boost;
    if (raw.buttons & Bit(kTriangle)) out |= a.event_blade;

    // Stick clicks (AC6 TYPE A):
    // L3 (Assault Boost) = Over Boost; R3 (Target Assist) = Center Camera (Look Up + Look Down).
    if (raw.buttons & Bit(kL3)) out |= a.over_boost;
    if (raw.buttons & Bit(kR3)) out |= u16(a.look_up | a.look_down);

    // System buttons pass through untouched.
    out |= u16(raw.buttons & (Bit(kStart) | Bit(kSelect)));

    return out;
}

void RegisterControlOverrides() {
    ps2host::SetControllerFilter(CaptureController);
    ps2host::Override(kAcInputUpdateAddr, ModernAcInputOverride, "AC2 Modern controller layout");

    ps2host::PortOption layout;
    layout.page = "CONTROLS";
    layout.name = "CONTROLLER LAYOUT";
    layout.help =
        "Modern (AC6-style) twin-stick in missions/arena: L-Stick move/strafe, R-Stick look/turn, R2 fire, "
        "L2 blade, R1 swap, L1 ext, X/O boost, L3 overboost, R3 center camera. Menus stay normal.";
    layout.values = {"CLASSIC", "MODERN"};
    layout.now = [] { return ModernLayoutEnabled() ? 1 : 0; };
    layout.set = [](int i) { ps2host::SetSetting("controller_layout", i == 1 ? "modern" : "classic"); };

    ps2host::PortOption invert_y;
    invert_y.page = "CONTROLS";
    invert_y.name = "INVERT LOOK Y";
    invert_y.help = "Modern layout: invert right stick vertical look (up looks down, down looks up).";
    invert_y.values = {"OFF", "ON"};
    invert_y.now = [] { return InvertLookYEnabled() ? 1 : 0; };
    invert_y.set = [](int i) { ps2host::SetSettingOn("invert_look_y", i == 1); };

    ps2host::AddPortOptions({layout, invert_y});
}

}  // namespace ac2
