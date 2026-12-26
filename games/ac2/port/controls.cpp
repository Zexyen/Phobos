/*
 * Armored Core 2: Native keyboard & raw mouse camera support, plus Classic +
 * Analog (rebindable Key Assign + twin-stick), Modern (AC6-style) and AC4 / Nexus
 * controller layouts.
 *
 * AC2 separates menu input (F_001ECF58, F_00235D00, F_00268EA0, pause menu
 * F_001030A0, and map overlay F_00102AC8) from live AC gameplay input, which
 * always enters through F_00138AB8(player, buttons). Each AC struct
 * (0x002BB8F0 + player * 0x38E0) stores:
 *   +0x04  s32 AP (<= 0 when destroyed)
 *   +0x0C  u16 current AC state ID (0 = standing idle; active states use +0xCE4)
 *   +0x24  s32 pitch center-camera lockout timer
 *   +0x30  f32 vertical look pitch angle in radians (clamped to [-1.1781, +1.1781])
 *   +0x40  f32 vertical look pitch angular velocity
 *   +0x64  f32 AC horizontal yaw angle in radians (increasing turns right)
 *   +0xA8  f32 AC horizontal yaw angular velocity (used by F_00140AF8)
 *   +0xCE4 s32 per-state frame counter (F_0013F8D8; 30 s idle timeout only in state 0)
 *   +0x730..0x74A  14 active-high PS2 button masks (from AC2 Key Config)
 *
 * Inside F_00138AB8:
 *   1. F_00138C80 applies moving platform delta; prev_pos/prev_rot are saved.
 *   2. F_00138DF8 records held/edge buttons.
 *   3. F_0013E9D0 updates pitch from digital look buttons.
 *   4. F_00139050 runs AC movement (F_00140BB8 reads +0x64), turning (F_00140AF8),
 *      angle wrapping, weapon aiming/FCS lock-on, and model transform updates.
 *   5. F_00154630 updates the camera (0x002B6080 + player * 0x100):
 *      - Mode 0 (F_00154C00, 3rd-person) computes desired eye from ac->yaw (+0x64)
 *        and ac->pitch (+0x30), runs wall collision raycast, then lerps eye
 *        toward prev_eye (+0x10) by 0.13 and target toward prev_target (+0x30)
 *        by 0.207.
 *      - Mode 1 (F_001552F8, 1st-person) aims directly from ac->yaw and ac->pitch.
 *
 * Native mouse camera look hooks F_0013E9D0 (right after digital pitch and
 * before F_00139050 & F_00154630) to apply raw relative mouse deltas (dx, dy)
 * directly to ac->yaw and ac->pitch without emulating sticks or buttons, and
 * rotates cam->prev_eye around the camera pivot by (dyaw, dpitch) in mode 0 so
 * AC2 keeps its translational follow weight and wall raycast with zero angular
 * lag.
 *
 * With "mouse free camera" on, the mouse only moves the camera: how far it leads
 * the AC is kept here and added to the angles F_00154630 reads. The AC follows
 * through AC2's own turn states, at the acceleration and top speed they give
 * F_00140AF8, and in pitch at the speeds F_0013E9D0 uses.
 */

#include "controls.h"
#include "prompts.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

#include "ps2host/bindings.h"
#include "ps2host/host.h"
#include "ps2host/hud.h"
#include "ps2host/memory.h"
#include "ps2host/platform.h"
#include "ps2host/run.h"
#include "ps2host/settings.h"

extern void F_00102AC8(lifted::Context& c);
extern void F_001030A0(lifted::Context& c);
extern void F_00138AB8(lifted::Context& c);
extern void F_0013E9D0(lifted::Context& c);
extern void F_00140AF8(lifted::Context& c);
extern void F_00140D18(lifted::Context& c);
extern void F_00154630(lifted::Context& c);

namespace ac2 {
namespace {

constexpr u32 kMapScreenAddr = 0x00102AC8u;
constexpr u32 kPauseMenuAddr = 0x001030A0u;
constexpr u32 kAcInputUpdateAddr = 0x00138AB8u;
constexpr u32 kAcPitchUpdateAddr = 0x0013E9D0u;
constexpr u32 kAcTurnUpdateAddr = 0x00140AF8u;
constexpr u32 kAcMoveUpdateAddr = 0x00140D18u;
constexpr u32 kCameraUpdateAddr = 0x00154630u;

constexpr u32 kAcArrayBase = 0x002BB8F0u;
constexpr u32 kAcStructStride = 0x38E0u;
constexpr u32 kAcApOffset = 0x04u;
constexpr u32 kAcStateOffset = 0x0Cu;
constexpr u32 kAcPitchLockTimerOffset = 0x24u;
constexpr u32 kAcPitchOffset = 0x30u;
constexpr u32 kAcPitchVelOffset = 0x40u;
constexpr u32 kAcYawOffset = 0x64u;
constexpr u32 kAcYawVelOffset = 0xA8u;
constexpr u32 kAcActionMasksOffset = 0x730u;
constexpr u32 kAcStateTimerOffset = 0xCE4u;
constexpr u16 kAcStateIdle = 0u;

constexpr u32 kPitchConstantsAddr = 0x004299C8u;
constexpr u32 kPitchAccelAddr = kPitchConstantsAddr + 0x04u;
constexpr u32 kPitchMaxSpeedAddr = kPitchConstantsAddr + 0x0Cu;
constexpr float kDefaultPitchMin = -1.1781f;  // -3*pi/8 (-67.5 deg)
constexpr float kDefaultPitchMax = +1.1781f;  // +3*pi/8 (+67.5 deg)

constexpr u32 kCameraArrayBase = 0x002B6080u;
constexpr u32 kCameraStride = 0x100u;
constexpr u32 kCameraModeOffset = 0x00u;
constexpr u32 kCameraPlayerOffset = 0x02u;
constexpr u32 kCameraFrameCountOffset = 0x08u;
constexpr u32 kCameraPrevEyeOffset = 0x10u;
constexpr u32 kCameraPrevTargetOffset = 0x30u;
constexpr u32 kCameraHeightOffset = 0x54u;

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
// Travel that already gives full speed: worn sticks stop short of 0x7F.
constexpr int kStickFull = 0x78;
// Trigger pull threshold (matches window_display.cpp's 25% travel threshold).
constexpr u8 kTriggerThreshold = 64;

constexpr u32 kPorts = 2;

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;
// At 100% sensitivity: ~0.143 deg/px (~2513 px per 360 deg, ~3.1 in at 800 DPI).
constexpr float kBaseMouseRadPerPx = 0.0025f;

// How far the free camera may turn ahead of the AC, and the lead that is worth
// a turn step (~0.1 deg).
constexpr float kFreeCameraMaxLead = kPi / 2.0f;
constexpr float kFreeCameraTurnLead = 0.002f;

constexpr int kMouseSensMin = 10;
constexpr int kMouseSensMax = 200;
constexpr int kMouseSensStep = 10;
constexpr int kMouseSensDefault = 100;

struct CapturedPad {
    ps2host::HostPadState state{};
    u64 frame = 0;
    bool valid = false;
};

CapturedPad g_captured[kPorts];

// Rebindable keyboard tables (loaded once, reloaded when changed in F9).
bool g_keys_loaded = false;
ps2host::bindings::Table g_play_keys{};
ps2host::bindings::Table g_menu_keys{};

// Modal & mission tracking so keyboard/mouse automatically switch between
// captured gameplay and free-cursor menus/pause/map/cutscenes.
bool g_in_pause_menu = false;
bool g_in_map_screen = false;
u64 g_last_mission_frame = 0;
bool g_seen_mission = false;
u64 g_last_live_gameplay_frame = 0;
bool g_seen_live_gameplay = false;

// Last DualShock 2 mask emitted by Ac2KeyboardMapper() on the current frame,
// so F_00138AB8 can strip menu-layer keyboard bits without touching --press
// scripted inputs or controller buttons.
u16 g_last_kb_menu_buttons = 0;
u64 g_last_kb_menu_frame = 0;

// Native mouse capture & per-frame raw delta state.
bool g_mouse_captured = false;
bool g_was_focused = false;
int g_mouse_warmup_frames = 0;
u32 g_suppressed_mouse_buttons = 0;
MouseWheelState g_wheel_state{};

// Active live-player-0 context handed from F_00138AB8 to F_0013E9D0 on the
// same call stack.
bool g_live_human_p0_active = false;
float g_frame_mouse_dx = 0.0f;
float g_frame_mouse_dy = 0.0f;

// Right stick travel for the live player's AC, handed from F_00138AB8 to
// F_0013E9D0 (pitch) and F_00140AF8 (turn) on the same call stack.
struct StickLook {
    float turn = 1.0f;
    float pitch = 1.0f;
};
StickLook g_stick_look[kPorts];
u32 g_stick_look_ac = 0;
StickLook g_stick_look_now;

// The same for the left stick, for F_00140D18 (movement).
StickMove g_stick_move[kPorts];
StickMove g_stick_move_now;

// Free camera (player 0): how far the camera leads the AC. `active` only holds
// inside F_00138AB8; a held turn or look button moves AC and camera together.
struct FreeCamera {
    float yaw = 0.0f;
    float pitch = 0.0f;
    float pitch_vel = 0.0f;
    bool active = false;
    bool turn_held = false;
    bool look_held = false;
    bool following = false;  // the last turn was the port's, not the player's
};
FreeCamera g_free_camera;

// AC2 still acts on a button just after its release, so a released stick keeps
// its last scale: back at 1 at once, the turn would speed up as it ends.
void UpdateLookScale(float& scale, bool button_held, u8 axis) {
    const float stick = StickLookScale(axis);
    if (button_held) scale = 1.0f;
    else if (stick > 0.0f) scale = stick;
}

float ReadF32(ps2host::Memory& mem, u32 addr) {
    const u32 bits = u32(mem.Read(addr, 4));
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof value);
    return value;
}

void WriteF32(ps2host::Memory& mem, u32 addr, float value) {
    u32 bits = 0;
    std::memcpy(&bits, &value, sizeof bits);
    mem.Write(addr, bits, 4);
}

enum class ControllerLayout {
    kClassic,
    kClassicAnalog,
    kModern,
    kNexus,
};

ControllerLayout ActiveControllerLayout() {
    const std::string v = ps2host::Setting("controller_layout", "classic");
    if (v == "modern") return ControllerLayout::kModern;
    if (v == "nexus") return ControllerLayout::kNexus;
    if (v == "classic_analog") return ControllerLayout::kClassicAnalog;
    return ControllerLayout::kClassic;
}
bool InvertLookYEnabled() { return ps2host::SettingOn("invert_look_y", false); }
bool MouseLookEnabled() { return ps2host::SettingOn("mouse_look", true); }
bool MouseFreeCameraEnabled() { return ps2host::SettingOn("mouse_free_camera", false); }
bool InvertMouseYEnabled() { return ps2host::SettingOn("invert_mouse_y", false); }

int MouseSensitivityPercent() {
    const std::string raw = ps2host::Setting("mouse_sensitivity", std::to_string(kMouseSensDefault));
    char* end = nullptr;
    const long parsed = std::strtol(raw.c_str(), &end, 10);
    if (!end || *end != '\0') return kMouseSensDefault;
    const int clamped = std::clamp(int(parsed), kMouseSensMin, kMouseSensMax);
    return kMouseSensMin + ((clamped - kMouseSensMin + kMouseSensStep / 2) / kMouseSensStep) * kMouseSensStep;
}

void EnsureKeyTablesLoaded() {
    if (g_keys_loaded) return;
    g_play_keys = ps2host::bindings::Load(ps2host::bindings::Device::kKeyboard, "play", DefaultGameplayKeys());
    g_menu_keys = ps2host::bindings::Load(ps2host::bindings::Device::kKeyboard, "game", DefaultMenuKeys());
    g_keys_loaded = true;
}

bool TableUsesKey(const ps2host::bindings::Table& table, int vk) {
    for (int i = 0; i < ps2host::bindings::kInputs; ++i)
        if (table.physical[i] == vk) return true;
    return false;
}

bool IsLivePlayerCallSite(u32 ra) {
    return ra == kRaSingleMain || ra == kRaSingleInit || ra == kRaVsInit || ra == kRaVsMain;
}

bool InMissionNow(u64 frame) {
    return g_seen_mission && frame >= g_last_mission_frame && (frame - g_last_mission_frame) <= 4u &&
           !g_in_pause_menu && !g_in_map_screen;
}

bool InLiveGameplayNow(u64 frame) {
    return g_seen_live_gameplay && frame >= g_last_live_gameplay_frame &&
           (frame - g_last_live_gameplay_frame) <= 3u && !g_in_pause_menu && !g_in_map_screen;
}

void SyncMouseCapture(bool want_capture) {
    const bool focused = ps2host::WindowFocused();
    const bool allowed = want_capture && MouseLookEnabled() && focused && !ps2host::PcMenuOpen() &&
                         !ps2host::hud::EditorOn() && !g_in_pause_menu && !g_in_map_screen;
    if (allowed != g_mouse_captured) {
        g_mouse_captured = allowed;
        ps2host::SetMouseCaptured(allowed);
        if (allowed) {
            // Discard two frames of mouse motion after entering relative mode
            // so SDL's warp-to-center event cannot whip the camera, and ignore
            // any mouse buttons already held until released.
            g_mouse_warmup_frames = 2;
            ps2host::HostMouseState drain{};
            if (ps2host::TakeHostMouse(&drain)) {
                g_suppressed_mouse_buttons = drain.held;
            }
        } else {
            g_mouse_warmup_frames = 0;
            g_suppressed_mouse_buttons = 0;
            g_frame_mouse_dx = 0.0f;
            g_frame_mouse_dy = 0.0f;
            g_wheel_state = MouseWheelState{};
        }
    } else if (allowed && !g_was_focused && focused) {
        g_mouse_warmup_frames = 2;
        ps2host::HostMouseState drain{};
        if (ps2host::TakeHostMouse(&drain)) {
            g_suppressed_mouse_buttons = drain.held;
        }
    }
    if (!g_mouse_captured) {
        // Drain uncaptured mouse deltas while in menus/pause/cutscenes so no
        // stale motion accumulates before gameplay resumes.
        ps2host::HostMouseState drain{};
        ps2host::TakeHostMouse(&drain);
    }
    g_was_focused = focused;
}

void CaptureController(ps2host::HostPadState* pad) {
    if (!pad || pad->port >= kPorts) return;
    CapturedPad& slot = g_captured[pad->port];
    const u64 frame = ps2host::FrameNumber();
    if (ps2host::PcMenuOpen()) {
        slot = CapturedPad{};
        return;
    }
    NotifyControllerActivity(*pad);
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

bool LiveKeyDown(int vk) {
    if (!vk) return false;
    if (!ps2host::WindowFocused() && !ps2host::KeysScripted()) return false;
    return ps2host::HostKeyDown(vk);
}

/* Called by ps2host::DbcFrame() once per VBlank for port 0 keyboard input.
   Drives menu navigation, pause, map, and cutscene skip; gameplay actions are
   mapped directly to AC2's ActionMasks inside F_00138AB8. */
u16 Ac2KeyboardMapper() {
    EnsureKeyTablesLoaded();
    UpdateButtonPrompts(g_menu_keys);
    const u64 frame = ps2host::FrameNumber();
    if (!InLiveGameplayNow(frame)) {
        SyncMouseCapture(false);
    }
    if (ps2host::PcMenuOpen() || ps2host::hud::EditorOn()) {
        g_last_kb_menu_buttons = 0;
        g_last_kb_menu_frame = frame;
        return 0;
    }
    const bool in_mission = InMissionNow(frame);
    const u16 buttons = MapNativeKeyboardMenu(g_menu_keys, g_play_keys, in_mission, g_in_pause_menu, g_in_map_screen,
                                              LiveKeyDown);
    if (buttons & ~g_last_kb_menu_buttons) {
        NotifyKeyboardMouseActivity();
    }
    g_last_kb_menu_buttons = buttons;
    g_last_kb_menu_frame = frame;
    return buttons;
}

void PauseMenuOverride(lifted::Context& c) {
    g_in_pause_menu = true;
    SyncMouseCapture(false);
    F_001030A0(c);
    g_in_pause_menu = false;
}

void MapScreenOverride(lifted::Context& c) {
    g_in_map_screen = true;
    SyncMouseCapture(false);
    F_00102AC8(c);
    g_in_map_screen = false;
}

void AcInputUpdateOverride(lifted::Context& c) {
    EnsureKeyTablesLoaded();
    const u32 player = u32(c.r[4]);
    const u32 ra = u32(c.r[31]);
    if (player >= kPorts || !IsLivePlayerCallSite(ra)) {
        F_00138AB8(c);
        return;
    }

    const u64 frame = ps2host::FrameNumber();
    ps2host::Memory& mem = ps2host::GuestMemory();
    const s8 game_mode = s8(mem.Read(kGameStateBase + kGameModeOffset, 1));
    const bool human = (player == 0 && game_mode != 1) || (player == 1 && game_mode == 3);
    const bool input_locked = s8(mem.Read(kGameStateBase + kInputLockedOffset, 1)) != 0;
    const u8 mission_state = u8(mem.Read(kGameStateBase + kMissionStateOffset, 1));
    const bool mission_ending = !ShouldUseMissionKeyboardMode(mission_state);
    const u32 ac_base = kAcArrayBase + player * kAcStructStride;
    const s32 ac_ap = s32(mem.Read(ac_base + kAcApOffset, 4));
    const u32 cam_base = kCameraArrayBase + player * kCameraStride;
    const u8 cam_mode = u8(mem.Read(cam_base + kCameraModeOffset, 1));
    const bool controllable = human && !input_locked && !mission_ending && ac_ap > 0 && cam_mode <= 1u;

    if (player == 0) {
        if (!mission_ending) {
            g_last_mission_frame = frame;
            g_seen_mission = true;
        } else {
            g_seen_mission = false;
        }
        if (controllable && !ps2host::PcMenuOpen() && !ps2host::hud::EditorOn()) {
            g_last_live_gameplay_frame = frame;
            g_seen_live_gameplay = true;
            SyncMouseCapture(true);
        } else {
            g_seen_live_gameplay = false;
            SyncMouseCapture(false);
        }
    }

    const bool free_camera = controllable && player == 0 && MouseLookEnabled() && MouseFreeCameraEnabled();
    if (player == 0 && (!free_camera || mem.Read(cam_base + kCameraFrameCountOffset, 4) == 0u)) {
        g_free_camera = FreeCamera{};
    }

    if (!human || input_locked || mission_ending || ps2host::PcMenuOpen() || ps2host::hud::EditorOn()) {
        F_00138AB8(c);
        return;
    }

    const ActionMasks actions = ReadActionMasks(mem, player);
    u16 buttons = u16(c.r[5]);

    // Controller layout translation: Modern and AC4 / Nexus replace controller
    // buttons with a fixed preset + twin-stick; Classic + Analog keeps AC2's in-game Key
    // Assign buttons intact and layers twin-stick move/look on top.
    u16 stick_buttons = 0;
    ps2host::HostPadState sticks{};
    const ControllerLayout layout = ActiveControllerLayout();
    if (layout != ControllerLayout::kClassic) {
        const CapturedPad& cap = g_captured[player];
        if (cap.valid && frame >= cap.frame && (frame - cap.frame) <= 2u) {
            // The sticks go in last, so a held turn/look button keeps full speed.
            ps2host::HostPadState pad = cap.state;
            std::fill(std::begin(pad.sticks), std::end(pad.sticks), u8(kStickCenter));
            if (layout == ControllerLayout::kModern) {
                buttons = u16((buttons & ~pad.buttons) | MapModernController(pad, actions, InvertLookYEnabled()));
            } else if (layout == ControllerLayout::kNexus) {
                buttons = u16((buttons & ~pad.buttons) | MapNexusController(pad, actions, InvertLookYEnabled()));
            }
            sticks = cap.state;
            stick_buttons = MapControllerSticks(sticks, actions, InvertLookYEnabled());
        }
    }

    // Native PC keyboard & mouse (Player 0).
    bool live_p0 = false;
    if (player == 0) {
        // Strip menu-layer keyboard bits emitted by Ac2KeyboardMapper() on this
        // frame (leaving --press scripted inputs and controller inputs intact),
        // then apply AC2 gameplay keyboard bindings directly via ActionMasks.
        if (frame >= g_last_kb_menu_frame && (frame - g_last_kb_menu_frame) <= 2u) {
            buttons = u16(buttons & ~g_last_kb_menu_buttons);
        }
        const u16 kb_play = MapNativeKeyboardGameplay(g_play_keys, actions, LiveKeyDown);
        if (kb_play != 0) NotifyKeyboardMouseActivity();
        buttons |= kb_play;

        // Read raw host mouse once per gameplay frame for Player 0.
        g_frame_mouse_dx = 0.0f;
        g_frame_mouse_dy = 0.0f;
        if (controllable && g_mouse_captured) {
            ps2host::HostMouseState mouse{};
            if (ps2host::TakeHostMouse(&mouse)) {
                g_suppressed_mouse_buttons &= mouse.held;
                const u32 effective_buttons = (mouse.held & ~g_suppressed_mouse_buttons) | mouse.pressed;
                if (g_mouse_warmup_frames > 0) {
                    --g_mouse_warmup_frames;
                } else {
                    g_frame_mouse_dx = mouse.dx;
                    g_frame_mouse_dy = mouse.dy;
                    if (effective_buttons != 0 || mouse.wheel != 0.0f ||
                        std::fabs(mouse.dx) > 1.0f || std::fabs(mouse.dy) > 1.0f) {
                        NotifyKeyboardMouseActivity();
                    }
                    buttons |= MapNativeMouseButtons(effective_buttons, mouse.wheel, g_wheel_state, actions);
                }
            }
            live_p0 = true;
        }
    }

    g_stick_look_ac = ac_base;
    StickLook& look = g_stick_look[player];
    UpdateLookScale(look.turn, (buttons & (actions.turn_left | actions.turn_right)) != 0, sticks.sticks[0]);
    UpdateLookScale(look.pitch, (buttons & (actions.look_up | actions.look_down)) != 0, sticks.sticks[1]);
    g_stick_look_now = look;
    // Held after release for the same reason; a direction button moves AC2's own way.
    StickMove& move = g_stick_move[player];
    const StickMove stick_move = StickMovement(sticks.sticks[2], sticks.sticks[3]);
    if (buttons & (actions.forward | actions.back | actions.strafe_left | actions.strafe_right)) move = StickMove{};
    else if (stick_move.scale > 0.0f) move = stick_move;
    g_stick_move_now = move;
    buttons |= stick_buttons;
    if (free_camera) {
        g_free_camera.active = true;
        g_free_camera.turn_held = (buttons & (actions.turn_left | actions.turn_right)) != 0;
        g_free_camera.look_held = (buttons & (actions.look_up | actions.look_down)) != 0;
        // AC2 only turns (and plays the turn animation) for a held turn button.
        if (g_free_camera.turn_held) g_free_camera.following = false;
        if (!g_free_camera.turn_held && std::fabs(g_free_camera.yaw) > kFreeCameraTurnLead) {
            buttons |= g_free_camera.yaw > 0.0f ? actions.turn_right : actions.turn_left;
        }
    }
    c.r[5] = u64(buttons);
    g_live_human_p0_active = live_p0;
    F_00138AB8(c);
    g_live_human_p0_active = false;
    g_free_camera.active = false;
    g_stick_look_ac = 0;
    g_frame_mouse_dx = 0.0f;
    g_frame_mouse_dy = 0.0f;
}

/* Hook on F_00140AF8(ac, f12 = acceleration, f13 = top speed): every AC state
   turns through it, so the right stick's travel scales the top speed here, and
   the AC follows the free camera here. */
void AcTurnOverride(lifted::Context& c) {
    FreeCamera& cam = g_free_camera;
    // Also once caught up: AC2 still acts on the port's turn button for a few frames.
    if (cam.active && !cam.turn_held && (cam.yaw != 0.0f || cam.following) && u32(c.r[4]) == kAcArrayBase) {
        cam.following = true;
        ps2host::Memory& mem = ps2host::GuestMemory();
        const u32 ac_base = u32(c.r[4]);
        float accel = 0.0f, top = 0.0f;
        std::memcpy(&accel, &c.f[12], sizeof accel);
        std::memcpy(&top, &c.f[13], sizeof top);
        const u64 turning = cam.yaw == 0.0f ? 0u : cam.yaw > 0.0f ? 1u : ~u64(0);  // what AC2 returns for a held button
        float vel = ReadF32(mem, ac_base + kAcYawVelOffset);
        const float step = FollowStep(cam.yaw, vel, accel, top);
        WriteF32(mem, ac_base + kAcYawOffset, ReadF32(mem, ac_base + kAcYawOffset) + step);
        WriteF32(mem, ac_base + kAcYawVelOffset, vel);
        cam.yaw -= step;
        c.r[2] = turning;
        return;
    }
    if (u32(c.r[4]) == g_stick_look_ac && g_stick_look_now.turn < 1.0f) {
        float top = 0.0f;
        std::memcpy(&top, &c.f[13], sizeof top);
        top *= g_stick_look_now.turn;
        std::memcpy(&c.f[13], &top, sizeof top);
    }
    F_00140AF8(c);
}

/* Hook on F_00140D18(ac, r5 = acceleration in world space, f12 = top speed):
   walking (whose acceleration is its animation's step), boosting and airborne
   movement all go through it, on every leg type. AC2 only knows 8 directions,
   so point the acceleration where the left stick points and scale the top speed
   by its travel. */
void AcMoveOverride(lifted::Context& c) {
    const u32 ac_base = u32(c.r[4]);
    const StickMove& move = g_stick_move_now;
    if (ac_base == g_stick_look_ac && move.scale > 0.0f) {
        ps2host::Memory& mem = ps2host::GuestMemory();
        const u32 vec = u32(c.r[5]);
        const float x = ReadF32(mem, vec), z = ReadF32(mem, vec + 8u);
        const float length = std::sqrt(x * x + z * z);
        const float yaw = ReadF32(mem, ac_base + kAcYawOffset);
        const float to_x = move.x * std::cos(yaw) + move.z * std::sin(yaw);
        const float to_z = move.z * std::cos(yaw) - move.x * std::sin(yaw);
        // Only near the direction AC2 is moving in: it acts on a new one a little later.
        if (StickMovesAcState(u16(mem.Read(ac_base + kAcStateOffset, 2))) && x * to_x + z * to_z > 0.7f * length) {
            WriteF32(mem, vec, to_x * length);
            WriteF32(mem, vec + 8u, to_z * length);
            float top = 0.0f;
            std::memcpy(&top, &c.f[12], sizeof top);
            top *= move.scale;
            std::memcpy(&c.f[12], &top, sizeof top);
        }
    }
    F_00140D18(c);
}

/* Hook on F_0013E9D0(ac): runs inside F_00138AB8 after digital pitch update
   and before F_00139050 (movement/aim/model) & F_00154630 (camera). Applies
   raw mouse deltas directly to AC2's native yaw (+0x64), pitch (+0x30), and
   3rd-person camera orbit vector (+0x10). */
void AcPitchAndMouseCameraOverride(lifted::Context& c) {
    const u32 ac_base = u32(c.r[4]);
    ps2host::Memory& mem = ps2host::GuestMemory();
    if (ac_base == g_stick_look_ac && g_stick_look_now.pitch < 1.0f) {
        // The game reads its top pitch speed from this constant, shared by all ACs.
        const float top = ReadF32(mem, kPitchMaxSpeedAddr);
        WriteF32(mem, kPitchMaxSpeedAddr, top * g_stick_look_now.pitch);
        F_0013E9D0(c);
        WriteF32(mem, kPitchMaxSpeedAddr, top);
    } else {
        F_0013E9D0(c);
    }

    if (!g_live_human_p0_active || ac_base != kAcArrayBase) return;
    FreeCamera& cam = g_free_camera;
    if (!cam.active && g_frame_mouse_dx == 0.0f && g_frame_mouse_dy == 0.0f) return;

    float pitch_min = ReadF32(mem, kPitchConstantsAddr + 0x10u);
    float pitch_max = ReadF32(mem, kPitchConstantsAddr + 0x14u);
    if (!(pitch_min < 0.0f && pitch_max > 0.0f && pitch_min >= -kPi && pitch_max <= kPi)) {
        pitch_min = kDefaultPitchMin;
        pitch_max = kDefaultPitchMax;
    }

    const float ac_yaw = ReadF32(mem, ac_base + kAcYawOffset);
    const float ac_pitch = ReadF32(mem, ac_base + kAcPitchOffset);
    // Centering the camera (AC2 holds this timer meanwhile) drops the pitch lead.
    if (cam.active && g_frame_mouse_dy == 0.0f && s32(mem.Read(ac_base + kAcPitchLockTimerOffset, 4)) > 0) {
        cam.pitch = 0.0f;
        cam.pitch_vel = 0.0f;
    }
    const float old_yaw = ac_yaw + cam.yaw;
    const float old_pitch = ac_pitch + cam.pitch;
    const float rad_per_px = MouseRadiansPerPixel(MouseSensitivityPercent());
    MouseCameraDelta delta = ApplyMouseLookDelta(old_yaw, old_pitch, pitch_min, pitch_max, g_frame_mouse_dx,
                                                       g_frame_mouse_dy, rad_per_px, InvertMouseYEnabled());

    if (cam.active) {
        const float lead = std::clamp(cam.yaw + delta.dyaw, -kFreeCameraMaxLead, kFreeCameraMaxLead);
        delta.dyaw = lead - cam.yaw;
        cam.yaw = lead;
        cam.pitch = delta.pitch - ac_pitch;
        if (delta.dpitch != 0.0f) mem.Write(ac_base + kAcPitchLockTimerOffset, 0u, 4);
        if (cam.look_held) {
            cam.pitch_vel = 0.0f;
        } else if (cam.pitch != 0.0f) {
            const float step = FollowStep(cam.pitch, cam.pitch_vel, ReadF32(mem, kPitchAccelAddr),
                                          ReadF32(mem, kPitchMaxSpeedAddr));
            WriteF32(mem, ac_base + kAcPitchOffset, std::clamp(ac_pitch + step, pitch_min, pitch_max));
            WriteF32(mem, ac_base + kAcPitchVelOffset, 0.0f);
            cam.pitch -= step;
        }
    } else if (delta.dyaw != 0.0f) {
        WriteF32(mem, ac_base + kAcYawOffset, delta.yaw);
        WriteF32(mem, ac_base + kAcYawVelOffset, 0.0f);
    }
    if (!cam.active && delta.dpitch != 0.0f) {
        WriteF32(mem, ac_base + kAcPitchOffset, delta.pitch);
        WriteF32(mem, ac_base + kAcPitchVelOffset, 0.0f);
        mem.Write(ac_base + kAcPitchLockTimerOffset, 0u, 4);
    }
    if (delta.dyaw != 0.0f || delta.dpitch != 0.0f) {
        const u16 ac_state = u16(mem.Read(ac_base + kAcStateOffset, 2));
        if (ShouldResetStateTimerOnMouseLook(ac_state)) {
            mem.Write(ac_base + kAcStateTimerOffset, 0u, 4);
        }

        // Keep 3rd-person camera (mode 0) angularly locked to raw mouse
        // movement while preserving AC2's translational smoothing & wall raycast.
        const u32 cam_base = kCameraArrayBase;
        const u8 cam_mode = u8(mem.Read(cam_base + kCameraModeOffset, 1));
        const u32 cam_frames = u32(mem.Read(cam_base + kCameraFrameCountOffset, 4));
        if (cam_mode == 0u && cam_frames > 0u) {
            float prev_eye[3] = {
                ReadF32(mem, cam_base + kCameraPrevEyeOffset + 0x0u),
                ReadF32(mem, cam_base + kCameraPrevEyeOffset + 0x4u),
                ReadF32(mem, cam_base + kCameraPrevEyeOffset + 0x8u),
            };
            const float prev_target[3] = {
                ReadF32(mem, cam_base + kCameraPrevTargetOffset + 0x0u),
                ReadF32(mem, cam_base + kCameraPrevTargetOffset + 0x4u),
                ReadF32(mem, cam_base + kCameraPrevTargetOffset + 0x8u),
            };
            const float height_off = ReadF32(mem, cam_base + kCameraHeightOffset);
            RotateThirdPersonPrevEye(prev_eye, prev_target, height_off, delta.dyaw, delta.dpitch);
            WriteF32(mem, cam_base + kCameraPrevEyeOffset + 0x0u, prev_eye[0]);
            WriteF32(mem, cam_base + kCameraPrevEyeOffset + 0x4u, prev_eye[1]);
            WriteF32(mem, cam_base + kCameraPrevEyeOffset + 0x8u, prev_eye[2]);
        }
    }
}

/* Hook on F_00154630(camera, ...): the camera reads its angles from the AC
   struct, so the free camera's lead is only there while it does. */
void CameraUpdateOverride(lifted::Context& c) {
    ps2host::Memory& mem = ps2host::GuestMemory();
    const FreeCamera& cam = g_free_camera;
    if (u32(c.r[4]) != 0u || (cam.yaw == 0.0f && cam.pitch == 0.0f) ||
        mem.Read(kCameraArrayBase + kCameraModeOffset, 1) > 1u ||
        mem.Read(kCameraArrayBase + kCameraPlayerOffset, 1) != 0u) {
        F_00154630(c);
        return;
    }
    const float yaw = ReadF32(mem, kAcArrayBase + kAcYawOffset);
    const float pitch = ReadF32(mem, kAcArrayBase + kAcPitchOffset);
    WriteF32(mem, kAcArrayBase + kAcYawOffset, WrapAnglePi(yaw + cam.yaw));
    WriteF32(mem, kAcArrayBase + kAcPitchOffset, pitch + cam.pitch);
    F_00154630(c);
    WriteF32(mem, kAcArrayBase + kAcYawOffset, yaw);
    WriteF32(mem, kAcArrayBase + kAcPitchOffset, pitch);
}

}  // namespace

float WrapAnglePi(float angle) {
    if (!std::isfinite(angle)) return 0.0f;
    while (angle > kPi) angle -= kTwoPi;
    while (angle <= -kPi) angle += kTwoPi;
    return angle;
}

float MouseRadiansPerPixel(int sensitivity_percent) {
    const int clamped = std::clamp(sensitivity_percent, kMouseSensMin, kMouseSensMax);
    return kBaseMouseRadPerPx * (float(clamped) / 100.0f);
}

MouseCameraDelta ApplyMouseLookDelta(float yaw, float pitch, float pitch_min, float pitch_max, float dx, float dy,
                                     float rad_per_px, bool invert_y) {
    MouseCameraDelta out;
    const float dyaw = dx * rad_per_px;
    const float raw_dpitch = (invert_y ? dy : -dy) * rad_per_px;
    const float new_yaw = WrapAnglePi(yaw + dyaw);
    const float new_pitch = std::clamp(pitch + raw_dpitch, pitch_min, pitch_max);
    out.yaw = new_yaw;
    out.pitch = new_pitch;
    out.dyaw = dyaw;
    out.dpitch = new_pitch - pitch;
    return out;
}

float FollowStep(float lead, float& vel, float accel, float top) {
    // The fastest speed that can still brake to a stop on the target.
    const float want = std::copysign(std::min(top, std::sqrt(2.0f * accel * std::fabs(lead))), lead);
    vel += std::clamp(want - vel, -accel, accel);
    if (vel * lead > 0.0f && std::fabs(vel) >= std::fabs(lead)) {
        vel = 0.0f;
        return lead;
    }
    return vel;
}

bool ShouldResetStateTimerOnMouseLook(u16 ac_state) { return ac_state == kAcStateIdle; }

bool ShouldUseMissionKeyboardMode(u8 mission_state) { return u8(mission_state - 3u) >= 3u; }

void RotateThirdPersonPrevEye(float prev_eye[3], const float prev_target[3], float height_off, float dyaw,
                              float dpitch) {
    const float pivot[3] = {prev_target[0], prev_target[1] - height_off, prev_target[2]};
    float vx = prev_eye[0] - pivot[0];
    float vy = prev_eye[1] - pivot[1];
    float vz = prev_eye[2] - pivot[2];

    const float rh = std::sqrt(vx * vx + vz * vz);
    if (rh < 1e-3f) return;

    if (dyaw != 0.0f) {
        const float cy = std::cos(dyaw);
        const float sy = std::sin(dyaw);
        const float rx = vx * cy + vz * sy;
        const float rz = -vx * sy + vz * cy;
        vx = rx;
        vz = rz;
    }

    if (dpitch != 0.0f) {
        const float cp = std::cos(dpitch);
        const float sp = std::sin(dpitch);
        const float rh_new = rh * cp - vy * sp;
        const float vy_new = rh * sp + vy * cp;
        if (rh_new > 1e-3f) {
            const float scale = rh_new / rh;
            vx *= scale;
            vz *= scale;
            vy = vy_new;
        }
    }

    prev_eye[0] = pivot[0] + vx;
    prev_eye[1] = pivot[1] + vy;
    prev_eye[2] = pivot[2] + vz;
}

ps2host::bindings::Table DefaultGameplayKeys() {
    using namespace ps2host::bindings;
    Table t{};
    for (int i = 0; i < kInputs; ++i) t.physical[i] = 0;
    t.physical[kUp] = 'W';            // Forward
    t.physical[kDown] = 'S';          // Back
    t.physical[kLeft] = 'A';          // Strafe Left
    t.physical[kRight] = 'D';         // Strafe Right
    t.physical[kCross] = VK_SPACE;    // Boost / Jump
    t.physical[kL3] = VK_LSHIFT;      // Over Boost
    t.physical[kR1] = 'X';            // Limiter Release (Look Up + Look Down + Over Boost)
    t.physical[kSquare] = 'F';        // Fire Weapon (+ LMB)
    t.physical[kCircle] = 'E';        // Blade / Event (+ RMB)
    t.physical[kTriangle] = 'Q';      // Change Weapon (+ Wheel)
    t.physical[kL1] = 'R';            // Extension
    t.physical[kR3] = 'C';            // Center Camera (+ MMB)
    t.physical[kSelect] = 'M';        // Map / Radar
    t.physical[kStart] = VK_RETURN;   // Pause (+ Esc)
    return t;
}

ps2host::bindings::Table DefaultMenuKeys() {
    using namespace ps2host::bindings;
    Table t{};
    for (int i = 0; i < kInputs; ++i) t.physical[i] = 0;
    t.physical[kSelect] = VK_BACK;
    t.physical[kStart] = VK_RETURN;
    t.physical[kUp] = VK_UP;
    t.physical[kRight] = VK_RIGHT;
    t.physical[kDown] = VK_DOWN;
    t.physical[kLeft] = VK_LEFT;
    t.physical[kL2] = '1';
    t.physical[kR2] = '3';
    t.physical[kL1] = 'Q';
    t.physical[kR1] = 'E';
    t.physical[kTriangle] = 'V';
    t.physical[kCircle] = 'C';
    t.physical[kCross] = 'X';
    t.physical[kSquare] = 'Z';
    return t;
}

u16 MapNativeKeyboardGameplay(const ps2host::bindings::Table& play_keys, const ActionMasks& a,
                              bool (*key_down)(int)) {
    using namespace ps2host::bindings;
    if (!key_down) return 0;
    auto held = [&](int slot) { return play_keys.physical[slot] != 0 && key_down(play_keys.physical[slot]); };

    u16 out = 0;
    if (held(kUp)) out |= a.forward;
    if (held(kDown)) out |= a.back;
    if (held(kLeft)) out |= a.strafe_left;
    if (held(kRight)) out |= a.strafe_right;
    if (held(kCross)) out |= a.boost;
    if (held(kL3)) out |= a.over_boost;
    if (held(kR1)) out |= u16(a.look_up | a.look_down | a.over_boost);
    if (held(kSquare)) out |= a.fire_weapon;
    if (held(kCircle)) out |= a.event_blade;
    if (held(kTriangle)) out |= a.change_weapon;
    if (held(kL1)) out |= a.extension;
    if (held(kR3)) out |= u16(a.look_up | a.look_down);
    if (held(kSelect)) out |= Bit(kSelect);
    if (held(kStart) || key_down(VK_ESCAPE)) out |= Bit(kStart);

    // Arrow keys act as keyboard camera turn/look fallback when not bound to
    // another gameplay action.
    if (!TableUsesKey(play_keys, VK_LEFT) && key_down(VK_LEFT)) out |= a.turn_left;
    if (!TableUsesKey(play_keys, VK_RIGHT) && key_down(VK_RIGHT)) out |= a.turn_right;
    if (!TableUsesKey(play_keys, VK_UP) && key_down(VK_UP)) out |= a.look_up;
    if (!TableUsesKey(play_keys, VK_DOWN) && key_down(VK_DOWN)) out |= a.look_down;

    return out;
}

u16 MapNativeKeyboardMenu(const ps2host::bindings::Table& menu_keys, const ps2host::bindings::Table& play_keys,
                          bool in_mission, bool in_pause, bool in_map, bool (*key_down)(int)) {
    using namespace ps2host::bindings;
    if (!key_down) return 0;

    u16 out = 0;
    if (in_mission) {
        // Inside the mission loop (live gameplay or cutscene): only emit
        // system buttons (Start/Pause/Cutscene-skip and Select/Map) at the
        // DBC pad level so gameplay keys are routed cleanly through ActionMasks.
        if (key_down(VK_ESCAPE) || (play_keys.physical[kStart] && key_down(play_keys.physical[kStart]))) {
            out |= Bit(kStart);
        }
        if (play_keys.physical[kSelect] && key_down(play_keys.physical[kSelect])) {
            out |= Bit(kSelect);
        }
        return out;
    }

    // Menus, title screen, garage, shop, briefing, pause menu, and map screen.
    for (int input = 0; input < kInputs; ++input) {
        if (menu_keys.physical[input] && key_down(menu_keys.physical[input])) {
            out |= Bit(input);
        }
    }

    // Natural PC menu conveniences when not conflicting with explicit menu bindings.
    if (!TableUsesKey(menu_keys, 'W') && key_down('W')) out |= Bit(kUp);
    if (!TableUsesKey(menu_keys, 'S') && key_down('S')) out |= Bit(kDown);
    if (!TableUsesKey(menu_keys, 'A') && key_down('A')) out |= Bit(kLeft);
    if (!TableUsesKey(menu_keys, 'D') && key_down('D')) out |= Bit(kRight);
    if (!TableUsesKey(menu_keys, VK_SPACE) && key_down(VK_SPACE)) out |= Bit(kCross);

    if (in_pause) {
        // In AC2's pause menu, Start resumes, Select starts mission/arena abort,
        // and Circle cancels abort confirm. Accept the gameplay Select key (M by
        // default) alongside menu Select (Backspace), matching in_map.
        if (key_down(VK_ESCAPE)) out |= u16(Bit(kStart) | Bit(kCircle));
        if (play_keys.physical[kStart] && key_down(play_keys.physical[kStart])) out |= Bit(kStart);
        if (play_keys.physical[kSelect] && key_down(play_keys.physical[kSelect])) out |= Bit(kSelect);
    } else if (in_map) {
        // In the mission map overlay, Select or Circle closes the map.
        if (key_down(VK_ESCAPE)) out |= u16(Bit(kSelect) | Bit(kCircle));
        if (play_keys.physical[kSelect] && key_down(play_keys.physical[kSelect])) out |= Bit(kSelect);
    } else {
        // Regular menus (Garage, Shop, Assembly, Briefing, Title): Esc = Back.
        if (key_down(VK_ESCAPE)) out |= Bit(kCircle);
    }

    return out;
}

u16 MapNativeMouseButtons(u32 effective_buttons, float wheel, MouseWheelState& wheel_state, const ActionMasks& a) {
    u16 out = 0;
    if (effective_buttons & 1u) out |= a.fire_weapon;                 // Left click: Fire Weapon
    if (effective_buttons & 4u) out |= a.event_blade;                 // Right click: Blade / Event
    if (effective_buttons & 2u) out |= u16(a.look_up | a.look_down);  // Middle click: Center Camera

    // Mouse wheel: swap weapons (pulse 1 frame on, 1 frame off for rising edge).
    if (wheel != 0.0f) {
        wheel_state.accum += wheel;
        while (wheel_state.accum >= 0.5f) {
            wheel_state.accum -= 1.0f;
            wheel_state.queued_pulses = std::min(wheel_state.queued_pulses + 1, 2);
        }
        while (wheel_state.accum <= -0.5f) {
            wheel_state.accum += 1.0f;
            wheel_state.queued_pulses = std::min(wheel_state.queued_pulses + 1, 2);
        }
    }
    if (!wheel_state.pulsed_last_frame && wheel_state.queued_pulses > 0) {
        out |= a.change_weapon;
        --wheel_state.queued_pulses;
        wheel_state.pulsed_last_frame = true;
    } else {
        wheel_state.pulsed_last_frame = false;
    }

    return out;
}

namespace {
float StickTravelScale(float travel) {
    return std::clamp((travel - float(kStickThreshold)) / float(kStickFull - kStickThreshold), 0.0f, 1.0f);
}
}  // namespace

float StickLookScale(u8 axis) { return StickTravelScale(std::fabs(float(axis) - float(kStickCenter))); }

StickMove StickMovement(u8 axis_x, u8 axis_y) {
    const float x = float(axis_x) - float(kStickCenter), y = float(axis_y) - float(kStickCenter);
    const float travel = std::sqrt(x * x + y * y);
    StickMove move;
    move.scale = StickTravelScale(travel);
    if (move.scale > 0.0f) {
        move.x = -x / travel;
        move.z = y / travel;
    }
    return move;
}

bool StickMovesAcState(u16 ac_state) { return ac_state == 1u || ac_state == 3u || ac_state == 5u || ac_state == 8u; }

u16 MapControllerSticks(const ps2host::HostPadState& raw, const ActionMasks& a, bool invert_look_y) {
    u16 out = 0;

    // Left Stick (sticks[2]=X, sticks[3]=Y): the nearest of AC2's 8 directions.
    const StickMove move = StickMovement(raw.sticks[2], raw.sticks[3]);
    constexpr float kOctant = 0.38268343f;  // sin(22.5 deg)
    if (move.z < -kOctant) out |= a.forward;
    if (move.z > kOctant) out |= a.back;
    if (move.x > kOctant) out |= a.strafe_left;
    if (move.x < -kOctant) out |= a.strafe_right;

    // Right Stick (sticks[0]=X, sticks[1]=Y): turn and vertical look.
    const int rx = int(raw.sticks[0]) - kStickCenter;
    const int ry = int(raw.sticks[1]) - kStickCenter;
    if (rx < -kStickThreshold) out |= a.turn_left;
    if (rx > kStickThreshold) out |= a.turn_right;
    if (ry < -kStickThreshold) out |= invert_look_y ? a.look_down : a.look_up;
    if (ry > kStickThreshold) out |= invert_look_y ? a.look_up : a.look_down;

    return out;
}

u16 MapModernController(const ps2host::HostPadState& raw, const ActionMasks& a, bool invert_look_y) {
    using namespace ps2host::bindings;
    u16 out = MapControllerSticks(raw, a, invert_look_y);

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

    // D-pad Down = Limiter Release: its R3 + L3 combo here opens the settings overlay instead.
    if (raw.buttons & Bit(kDown)) out |= u16(a.look_up | a.look_down | a.over_boost);

    // System buttons pass through untouched.
    out |= u16(raw.buttons & (Bit(kStart) | Bit(kSelect)));

    return out;
}

u16 MapNexusController(const ps2host::HostPadState& raw, const ActionMasks& a, bool invert_look_y) {
    using namespace ps2host::bindings;
    u16 out = MapControllerSticks(raw, a, invert_look_y);

    // Shoulders are the arms, triggers are boost and weapon change.
    const bool r2 = (raw.buttons & Bit(kR2)) != 0 || raw.r2 > kTriggerThreshold;
    const bool l2 = (raw.buttons & Bit(kL2)) != 0 || raw.l2 > kTriggerThreshold;
    if (raw.buttons & Bit(kR1)) out |= a.fire_weapon;
    if (raw.buttons & Bit(kL1)) out |= a.event_blade;
    if (r2) out |= a.boost;
    if (l2) out |= a.change_weapon;

    if (raw.buttons & Bit(kCross)) out |= a.over_boost;
    if (raw.buttons & Bit(kCircle)) out |= a.extension;

    // R3 = Center Camera and D-pad Down = Limiter Release, as in Modern.
    if (raw.buttons & Bit(kR3)) out |= u16(a.look_up | a.look_down);
    if (raw.buttons & Bit(kDown)) out |= u16(a.look_up | a.look_down | a.over_boost);

    // System buttons pass through untouched.
    out |= u16(raw.buttons & (Bit(kStart) | Bit(kSelect)));

    return out;
}

void ReloadPlayKeys() {
    g_play_keys = ps2host::bindings::Load(ps2host::bindings::Device::kKeyboard, "play", DefaultGameplayKeys());
    g_keys_loaded = true;
}

void ReloadMenuKeys() {
    g_menu_keys = ps2host::bindings::Load(ps2host::bindings::Device::kKeyboard, "game", DefaultMenuKeys());
    g_keys_loaded = true;
    NotifyMenuKeysChanged(g_menu_keys);
}

void ReleaseMouseCapture() { SyncMouseCapture(false); }

void RegisterControlOverrides() {
    ps2host::SetControllerFilter(CaptureController);
    ps2host::SetKeyboardMapper(Ac2KeyboardMapper);
    ps2host::Override(kPauseMenuAddr, PauseMenuOverride, "AC2 pause menu: release mouse capture and Esc resume");
    ps2host::Override(kMapScreenAddr, MapScreenOverride, "AC2 map overlay: release mouse capture and Esc close");
    ps2host::Override(kAcInputUpdateAddr, AcInputUpdateOverride,
                      "AC2 native keyboard, mouse buttons, and controller layouts");
    ps2host::Override(kAcPitchUpdateAddr, AcPitchAndMouseCameraOverride,
                      "AC2 native raw mouse camera yaw/pitch control");
    ps2host::Override(kAcTurnUpdateAddr, AcTurnOverride, "AC2 analog right stick turn speed");
    ps2host::Override(kCameraUpdateAddr, CameraUpdateOverride, "AC2 mouse free camera");
    ps2host::Override(kAcMoveUpdateAddr, AcMoveOverride, "AC2 analog left stick movement");

    ps2host::PortOption layout;
    layout.page = "CONTROLS";
    layout.name = "CONTROLLER LAYOUT";
    layout.help =
        "Classic: original PS2 controls. Classic + Analog: adds twin sticks (move/strafe, turn/look). Both use "
        "the in-game Key Assign. Modern: AC6-style preset. AC4 / Nexus: R1/L1 arms, R2 boost, L2 change weapon. "
        "D-pad Down is Limiter Release in both presets.";
    layout.values = {"CLASSIC", "CLASSIC + ANALOG", "MODERN", "AC4 / NEXUS"};
    layout.now = [] {
        switch (ActiveControllerLayout()) {
            case ControllerLayout::kClassicAnalog: return 1;
            case ControllerLayout::kModern: return 2;
            case ControllerLayout::kNexus: return 3;
            case ControllerLayout::kClassic:
            default: return 0;
        }
    };
    layout.set = [](int i) {
        const char* v = (i == 1) ? "classic_analog" : (i == 2) ? "modern" : (i == 3) ? "nexus" : "classic";
        ps2host::SetSetting("controller_layout", v);
    };

    ps2host::PortOption invert_y;
    invert_y.page = "CONTROLS";
    invert_y.name = "INVERT LOOK Y";
    invert_y.help =
        "All twin-stick controller layouts: invert right stick vertical look (up looks down, down looks up).";
    invert_y.values = {"OFF", "ON"};
    invert_y.now = [] { return InvertLookYEnabled() ? 1 : 0; };
    invert_y.set = [](int i) { ps2host::SetSettingOn("invert_look_y", i == 1); };

    ps2host::PortOption mouse_look;
    mouse_look.page = "CONTROLS";
    mouse_look.name = "MOUSE CAMERA";
    mouse_look.help =
        "Native raw mouse camera in missions/arena: moves AC yaw and pitch directly, LMB fire, RMB blade/event, "
        "Wheel swap weapon, MMB center camera. Releases cursor in menus and pause.";
    mouse_look.values = {"OFF", "ON"};
    mouse_look.now = [] { return MouseLookEnabled() ? 1 : 0; };
    mouse_look.set = [](int i) {
        ps2host::SetSettingOn("mouse_look", i == 1);
        if (i == 0) SyncMouseCapture(false);
    };

    ps2host::PortOption mouse_sens;
    mouse_sens.page = "CONTROLS";
    mouse_sens.name = "MOUSE SENSITIVITY";
    mouse_sens.help = "Native mouse camera speed (10% to 200%).";
    for (int pct = kMouseSensMin; pct <= kMouseSensMax; pct += kMouseSensStep) {
        mouse_sens.values.push_back(std::to_string(pct) + "%");
    }
    mouse_sens.now = [] { return (MouseSensitivityPercent() - kMouseSensMin) / kMouseSensStep; };
    mouse_sens.set = [](int i) {
        const int pct = std::clamp(kMouseSensMin + i * kMouseSensStep, kMouseSensMin, kMouseSensMax);
        ps2host::SetSetting("mouse_sensitivity", std::to_string(pct));
    };

    ps2host::PortOption invert_mouse_y;
    invert_mouse_y.page = "CONTROLS";
    invert_mouse_y.name = "INVERT MOUSE Y";
    invert_mouse_y.help = "Native mouse camera: invert vertical look (moving mouse up looks down).";
    invert_mouse_y.values = {"OFF", "ON"};
    invert_mouse_y.now = [] { return InvertMouseYEnabled() ? 1 : 0; };
    invert_mouse_y.set = [](int i) { ps2host::SetSettingOn("invert_mouse_y", i == 1); };

    ps2host::PortOption mouse_free_camera;
    mouse_free_camera.page = "CONTROLS";
    mouse_free_camera.name = "MOUSE FREE CAMERA";
    mouse_free_camera.help =
        "Mouse moves only the camera; the AC and its lock-on box catch up at the AC's own turn speed.";
    mouse_free_camera.values = {"OFF", "ON"};
    mouse_free_camera.now = [] { return MouseFreeCameraEnabled() ? 1 : 0; };
    mouse_free_camera.set = [](int i) { ps2host::SetSettingOn("mouse_free_camera", i == 1); };

    ps2host::AddPortOptions({layout, invert_y, mouse_look, mouse_free_camera, mouse_sens, invert_mouse_y});

    using namespace ps2host::bindings;
    PanelPage play_page;
    play_page.title = "KEYBOARD (PLAY)";
    play_page.context = "play";
    play_page.device = Device::kKeyboard;
    play_page.defaults = DefaultGameplayKeys();
    play_page.rows = {
        {kUp, "Move forward"},
        {kDown, "Move back"},
        {kLeft, "Strafe left"},
        {kRight, "Strafe right"},
        {kCross, "Boost / jump"},
        {kL3, "Over boost"},
        {kR1, "Limiter release"},
        {kSquare, "Fire weapon (also LMB)"},
        {kCircle, "Blade / event (also RMB)"},
        {kTriangle, "Change weapon (also wheel)"},
        {kL1, "Extension"},
        {kR3, "Center camera (also MMB)"},
        {kSelect, "Map / Select"},
        {kStart, "Pause (also Esc)"},
    };
    play_page.changed = ReloadPlayKeys;
    AddPanelPage(play_page);

    PanelPage menu_page;
    menu_page.title = "KEYBOARD (MENUS)";
    menu_page.context = "game";
    menu_page.device = Device::kKeyboard;
    menu_page.defaults = DefaultMenuKeys();
    menu_page.rows = {
        {kUp, "D-pad up"},
        {kDown, "D-pad down"},
        {kLeft, "D-pad left"},
        {kRight, "D-pad right"},
        {kCross, "Cross (confirm)"},
        {kCircle, "Circle (back)"},
        {kSquare, "Square"},
        {kTriangle, "Triangle"},
        {kL1, "L1"},
        {kR1, "R1"},
        {kL2, "L2"},
        {kR2, "R2"},
        {kL3, "L3"},
        {kR3, "R3"},
        {kStart, "Start"},
        {kSelect, "Select"},
    };
    menu_page.changed = ReloadMenuKeys;
    AddPanelPage(menu_page);
}

}  // namespace ac2
