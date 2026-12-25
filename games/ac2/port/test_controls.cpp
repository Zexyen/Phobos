/*
 * Unit tests for games/ac2/port/controls.cpp (native mouse camera & input mapping).
 *
 * Build & run:
 *   clang++ -std=c++17 -Wall -Wextra -Werror \
 *       -Iengine/host/include -Iengine/runtime/include \
 *       games/ac2/port/controls.cpp games/ac2/port/test_controls.cpp \
 *       -o /tmp/test_controls && /tmp/test_controls
 */

#include "controls.h"
#include "prompts.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "ps2host/bindings.h"
#include "ps2host/host.h"
#include "ps2host/hud.h"
#include "ps2host/memory.h"
#include "ps2host/platform.h"
#include "ps2host/run.h"
#include "ps2host/settings.h"

// Minimal stubs for lifted functions and host/port hooks referenced by controls.cpp.
namespace {

ps2host::Memory g_mem;
std::map<u32, ps2host::GuestFunction> g_overrides;
std::map<std::string, std::string> g_settings;
ps2host::HostMouseState g_mouse{};
u64 g_frame = 100;
bool g_focused = true;
bool g_mouse_captured = false;
int g_f0013e9d0_calls = 0;
constexpr u32 kPitchTopSpeed = 0x004299D4u;
float g_seen_pitch_top = 0.0f;  // top speeds F_0013E9D0 and F_00140AF8 were given
float g_seen_turn_top = 0.0f;
u16 (*g_keyboard_mapper)() = nullptr;
void (*g_controller_filter)(ps2host::HostPadState*) = nullptr;
std::vector<ps2host::PortOption> g_port_options;
std::set<int> g_keys_down;
void (*g_on_f001030a0)() = nullptr;
u16 g_last_f00138ab8_buttons = 0;

float ReadF32(u32 addr) {
    const u32 bits = u32(g_mem.Read(addr, 4));
    float v = 0.0f;
    std::memcpy(&v, &bits, sizeof v);
    return v;
}

void WriteF32(u32 addr, float v) {
    u32 bits = 0;
    std::memcpy(&bits, &v, sizeof bits);
    g_mem.Write(addr, bits, 4);
}

int g_failures = 0;

void Expect(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define EXPECT(x) Expect(static_cast<bool>(x), #x, __LINE__)

}  // namespace

void F_00102AC8(lifted::Context&) {}
void F_001030A0(lifted::Context&) {
    if (g_on_f001030a0) g_on_f001030a0();
}
void F_0013E9D0(lifted::Context&) {
    ++g_f0013e9d0_calls;
    g_seen_pitch_top = ReadF32(kPitchTopSpeed);
}
float g_seen_move[3] = {};  // x, z and top speed F_00140D18 was given
void F_00140D18(lifted::Context& c) {
    g_seen_move[0] = ReadF32(u32(c.r[5]));
    g_seen_move[1] = ReadF32(u32(c.r[5]) + 8u);
    std::memcpy(&g_seen_move[2], &c.f[12], sizeof(float));
}
void F_00140AF8(lifted::Context& c) { std::memcpy(&g_seen_turn_top, &c.f[13], sizeof g_seen_turn_top); }

float g_seen_camera[2] = {};  // AC yaw and pitch F_00154630 read
void F_00154630(lifted::Context&) {
    g_seen_camera[0] = ReadF32(0x002BB8F0u + 0x64u);
    g_seen_camera[1] = ReadF32(0x002BB8F0u + 0x30u);
}

float g_turn_accel = 0.0f, g_turn_top = 1.0f;  // what the AC's state gives F_00140AF8
void F_00138AB8(lifted::Context& c) {
    g_last_f00138ab8_buttons = u16(c.r[5]);
    // Mirror AC2's real call chain: F_00138AB8 calls F_0013E9D0(ac_base).
    lifted::Context pitch_ctx = c;
    pitch_ctx.r[4] = 0x002BB8F0u + u32(c.r[4]) * 0x38E0u;
    auto it = g_overrides.find(0x0013E9D0u);
    if (it != g_overrides.end()) {
        it->second(pitch_ctx);
    } else {
        F_0013E9D0(pitch_ctx);
    }
    // ... then F_00140AF8(ac_base, acceleration, top speed) from the AC's state.
    lifted::Context turn_ctx = pitch_ctx;
    const float top = 1.0f;
    std::memcpy(&turn_ctx.f[12], &g_turn_accel, sizeof g_turn_accel);
    std::memcpy(&turn_ctx.f[13], &g_turn_top, sizeof g_turn_top);
    it = g_overrides.find(0x00140AF8u);
    if (it != g_overrides.end()) it->second(turn_ctx);
    // ... and F_00140D18(ac_base, world acceleration, top speed): forward at yaw 0.
    lifted::Context move_ctx = turn_ctx;
    move_ctx.r[5] = 0x00100000u;
    WriteF32(0x00100000u, 0.0f);
    WriteF32(0x00100008u, -2.0f);
    std::memcpy(&move_ctx.f[12], &top, sizeof top);
    it = g_overrides.find(0x00140D18u);
    if (it != g_overrides.end()) it->second(move_ctx);
    // ... and last F_00154630(camera, ...).
    lifted::Context cam_ctx = c;
    it = g_overrides.find(0x00154630u);
    if (it != g_overrides.end()) it->second(cam_ctx);
}

namespace ac2 {
void NotifyKeyboardMouseActivity() {}
void NotifyControllerActivity(const ps2host::HostPadState&) {}
void NotifyMenuKeysChanged(const ps2host::bindings::Table&) {}
void UpdateButtonPrompts(const ps2host::bindings::Table&) {}
}  // namespace ac2

namespace ps2host {

Memory::Memory() : rdram_(kRdramSize, 0u) {}

u64 Memory::Read(u32 address, u32 size) {
    const u32 phys = address & 0x01FFFFFFu;
    u64 v = 0;
    if (phys + size <= rdram_.size()) {
        std::memcpy(&v, rdram_.data() + phys, size);
    }
    return v;
}

void Memory::Write(u32 address, u64 value, u32 size) {
    const u32 phys = address & 0x01FFFFFFu;
    if (phys + size <= rdram_.size()) {
        std::memcpy(rdram_.data() + phys, &value, size);
    }
}

Memory& GuestMemory() { return g_mem; }

const char* FunctionName(u32) { return nullptr; }

void Override(u32 address, GuestFunction function, const char*) { g_overrides[address] = function; }

void SetControllerFilter(void (*filter)(HostPadState*)) { g_controller_filter = filter; }
void SetKeyboardMapper(u16 (*mapper)()) { g_keyboard_mapper = mapper; }
void AddPortOptions(const std::vector<PortOption>& opts) {
    g_port_options.insert(g_port_options.end(), opts.begin(), opts.end());
}

u64 FrameNumber() { return g_frame; }
bool WindowFocused() { return g_focused; }
bool KeysScripted() { return false; }
bool HostKeyDown(int vk) { return g_keys_down.count(vk) != 0; }
bool PcMenuOpen() { return false; }

bool TakeHostMouse(HostMouseState* state) {
    if (!state) return false;
    *state = g_mouse;
    g_mouse.dx = 0.0f;
    g_mouse.dy = 0.0f;
    g_mouse.pressed = 0;
    g_mouse.wheel = 0.0f;
    return true;
}

void SetMouseCaptured(bool on) { g_mouse_captured = on; }

std::string Setting(const std::string& key, const std::string& fallback) {
    auto it = g_settings.find(key);
    return it != g_settings.end() ? it->second : fallback;
}

bool SettingOn(const std::string& key, bool fallback) {
    auto it = g_settings.find(key);
    if (it == g_settings.end()) return fallback;
    return it->second == "on" || it->second == "true" || it->second == "1";
}

void SetSetting(const std::string& key, const std::string& value) { g_settings[key] = value; }
void SetSettingOn(const std::string& key, bool on) { g_settings[key] = on ? "on" : "off"; }

namespace hud {
bool EditorOn() { return false; }
}  // namespace hud

namespace bindings {
Table Load(Device, const std::string&, const Table& defaults, bool) { return defaults; }
void AddPanelPage(const PanelPage&) {}
}  // namespace bindings

}  // namespace ps2host

namespace {

void TestShouldResetStateTimer() {
    EXPECT(ac2::ShouldResetStateTimerOnMouseLook(0u));
    for (u16 state = 1u; state <= 19u; ++state) {
        EXPECT(!ac2::ShouldResetStateTimerOnMouseLook(state));
    }
}

void TestMouseCameraPreservesActiveStateTimer() {
    ac2::RegisterControlOverrides();
    auto it_input = g_overrides.find(0x00138AB8u);
    auto it_pitch = g_overrides.find(0x0013E9D0u);
    EXPECT(it_input != g_overrides.end());
    EXPECT(it_pitch != g_overrides.end());
    if (it_input == g_overrides.end() || it_pitch == g_overrides.end()) return;

    constexpr u32 kAc0 = 0x002BB8F0u;
    constexpr u32 kCam0 = 0x002B6080u;
    constexpr u32 kGameState = 0x002B67D0u;
    constexpr u32 kPitchConsts = 0x004299C8u;

    // Set up controllable player 0 in mission.
    g_mem.Write(kGameState + 0x132u, 0u, 1);  // game_mode = single player
    g_mem.Write(kGameState + 0x11Cu, 0u, 1);  // input_locked = 0
    g_mem.Write(kGameState + 0x11Du, 0u, 1);  // mission_state = live
    g_mem.Write(kAc0 + 0x04u, 5000u, 4);      // AP > 0
    g_mem.Write(kCam0 + 0x00u, 0u, 1);        // 3rd-person camera
    g_mem.Write(kCam0 + 0x08u, 10u, 4);       // cam_frames > 0
    WriteF32(kPitchConsts + 0x10u, -1.1781f);
    WriteF32(kPitchConsts + 0x14u, +1.1781f);

    auto run_frame = [&](float dx, float dy) {
        ++g_frame;
        g_mouse.dx = dx;
        g_mouse.dy = dy;
        lifted::Context c{};
        c.r[4] = 0u;           // player 0
        c.r[5] = 0u;           // buttons
        c.r[31] = 0x001089DCu; // kRaSingleMain
        it_input->second(c);
    };

    // First 3 frames acquire mouse capture and clear the 2-frame warmup.
    run_frame(0.0f, 0.0f);
    EXPECT(g_mouse_captured);
    run_frame(0.0f, 0.0f);
    run_frame(0.0f, 0.0f);

    // State 0 (standing idle): mouse look resets +0xCE4 so the 30 s idle
    // animation does not trigger while looking around.
    g_mem.Write(kAc0 + 0x0Cu, 0u, 2);
    g_mem.Write(kAc0 + 0xCE4u, 1200u, 4);
    WriteF32(kAc0 + 0x64u, 0.0f);
    WriteF32(kAc0 + 0x30u, 0.0f);
    run_frame(40.0f, -20.0f);
    EXPECT(std::fabs(ReadF32(kAc0 + 0x64u)) > 0.05f);
    EXPECT(std::fabs(ReadF32(kAc0 + 0x30u)) > 0.02f);
    EXPECT(u32(g_mem.Read(kAc0 + 0xCE4u, 4)) == 0u);

    // Active states (walk startup, ground boost, boost stop/braking, airborne,
    // landing recovery, ground/air blade, blade recovery): mouse look must
    // still rotate yaw/pitch without clobbering +0xCE4.
    const u16 active_states[] = {1u, 5u, 6u, 8u, 9u, 11u, 12u, 13u};
    for (u16 state : active_states) {
        const u32 timer_before = 12u + state;
        g_mem.Write(kAc0 + 0x0Cu, state, 2);
        g_mem.Write(kAc0 + 0xCE4u, timer_before, 4);
        const float yaw_before = ReadF32(kAc0 + 0x64u);
        run_frame(25.0f, 10.0f);
        EXPECT(ReadF32(kAc0 + 0x64u) != yaw_before);
        EXPECT(u32(g_mem.Read(kAc0 + 0xCE4u, 4)) == timer_before);
    }
    EXPECT(g_f0013e9d0_calls > 0);
}

void TestMouseFreeCamera() {
    constexpr u32 kAc0 = 0x002BB8F0u, kYaw = kAc0 + 0x64u, kPitch = kAc0 + 0x30u;
    constexpr u32 kPitchConsts = 0x004299C8u;
    constexpr u16 kRight = 0x0020u, kLeft = 0x0080u;
    constexpr float kTop = 0.017f, kAccel = 0.002f, kPitchTop = 0.027f;
    auto near = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
    auto run_frame = [&](float dx, float dy, u16 buttons = 0u) {
        ++g_frame;
        g_mouse.dx = dx;
        g_mouse.dy = dy;
        lifted::Context c{};
        c.r[5] = buttons;
        c.r[31] = 0x001089DCu;  // kRaSingleMain
        g_overrides.at(0x00138AB8u)(c);
    };

    // Runs after TestMouseCameraPreservesActiveStateTimer: live mission, mouse captured.
    g_settings["mouse_free_camera"] = "on";
    g_turn_accel = kAccel;
    g_turn_top = kTop;
    g_mem.Write(kAc0 + 0x734u, kLeft, 2);
    g_mem.Write(kAc0 + 0x736u, kRight, 2);
    WriteF32(kPitchConsts + 0x04u, 0.003f);
    WriteF32(kPitchTopSpeed, kPitchTop);
    WriteF32(kYaw, 0.0f);
    WriteF32(kPitch, 0.0f);
    WriteF32(kAc0 + 0xA8u, 0.0f);

    // A flick moves the camera at once; the AC follows within its own limits.
    run_frame(200.0f, -100.0f);  // 0.5 rad right, 0.25 rad up
    EXPECT(near(g_seen_camera[0], 0.5f) && near(g_seen_camera[1], 0.25f));
    int frames = 0;
    for (float yaw = ReadF32(kYaw), pitch = ReadF32(kPitch); frames < 200 && yaw < 0.4999f; ++frames) {
        run_frame(0.0f, 0.0f);
        const float now = ReadF32(kYaw), now_pitch = ReadF32(kPitch);
        EXPECT(now >= yaw && now - yaw <= kTop + 1e-5f && now <= 0.5001f);
        EXPECT(now_pitch >= pitch && now_pitch - pitch <= kPitchTop + 1e-5f && now_pitch <= 0.2501f);
        if (now < 0.45f) EXPECT((g_last_f00138ab8_buttons & kRight) != 0);
        EXPECT(near(g_seen_camera[0], 0.5f) && near(g_seen_camera[1], 0.25f));
        yaw = now;
        pitch = now_pitch;
    }
    EXPECT(frames >= 29 && frames < 60);  // 0.5 rad at 0.017 rad/frame, plus speeding up and braking
    EXPECT(near(ReadF32(kPitch), 0.25f));
    g_seen_turn_top = -1.0f;
    run_frame(0.0f, 0.0f);
    EXPECT((g_last_f00138ab8_buttons & (kLeft | kRight)) == 0);
    // AC2's own turn would still act on the released button and overshoot.
    EXPECT(g_seen_turn_top == -1.0f && near(ReadF32(kYaw), 0.5f));

    // The camera stops 90 degrees ahead, the other way too.
    run_frame(-4000.0f, 0.0f);
    EXPECT(near(g_seen_camera[0], 0.5f - 1.570796f));
    run_frame(0.0f, 0.0f);
    EXPECT((g_last_f00138ab8_buttons & kLeft) != 0);

    // A held turn button is AC2's own turn: the port adds nothing.
    const float before = ReadF32(kYaw);
    run_frame(0.0f, 0.0f, kRight);
    EXPECT((g_last_f00138ab8_buttons & kLeft) == 0 && ReadF32(kYaw) == before);

    // Centering the camera drops the pitch lead.
    run_frame(0.0f, -100.0f);
    EXPECT(g_seen_camera[1] > ReadF32(kPitch) + 0.1f);
    g_mem.Write(kAc0 + 0x24u, 27u, 4);
    run_frame(0.0f, 0.0f);
    EXPECT(g_seen_camera[1] == ReadF32(kPitch));
    g_mem.Write(kAc0 + 0x24u, 0u, 4);

    // Turned off, the camera is back on the AC.
    g_settings.erase("mouse_free_camera");
    run_frame(0.0f, 0.0f);
    EXPECT(g_seen_camera[0] == ReadF32(kYaw));
    g_turn_accel = 0.0f;
    g_turn_top = 1.0f;
}

void TestShouldUseMissionKeyboardMode() {
    EXPECT(ac2::ShouldUseMissionKeyboardMode(0u));  // Live gameplay
    EXPECT(ac2::ShouldUseMissionKeyboardMode(1u));  // Fade in
    EXPECT(ac2::ShouldUseMissionKeyboardMode(2u));  // Cutscene fade out
    EXPECT(!ac2::ShouldUseMissionKeyboardMode(3u)); // Post-battle / abort fade out
    EXPECT(!ac2::ShouldUseMissionKeyboardMode(4u)); // Mission end fade out
    EXPECT(!ac2::ShouldUseMissionKeyboardMode(5u)); // Arena / VS / post-battle prompt
    EXPECT(ac2::ShouldUseMissionKeyboardMode(6u));  // Cutscene white flash
}

void TestArenaDefeatEnablesMenuKeys() {
    using namespace ps2host::bindings;
    ac2::RegisterControlOverrides();
    auto it_input = g_overrides.find(0x00138AB8u);
    EXPECT(it_input != g_overrides.end());
    EXPECT(g_keyboard_mapper != nullptr);
    if (it_input == g_overrides.end() || !g_keyboard_mapper) return;

    constexpr u32 kAc0 = 0x002BB8F0u;
    constexpr u32 kCam0 = 0x002B6080u;
    constexpr u32 kGameState = 0x002B67D0u;

    auto step_ac_input = [&](u32 ra) {
        ++g_frame;
        lifted::Context c{};
        c.r[4] = 0u;
        c.r[5] = 0u;
        c.r[31] = ra;
        it_input->second(c);
    };

    auto map_key = [&](int vk) -> u16 {
        g_keys_down.clear();
        g_keys_down.insert(vk);
        const u16 mask = g_keyboard_mapper();
        g_keys_down.clear();
        return mask;
    };

    // Live Arena battle (game_mode=2, mission_state=0): mission keyboard mode
    // only emits Start (Esc/Enter) and Select (M) at the DBC pad level.
    g_mem.Write(kGameState + 0x132u, 2u, 1);  // Arena
    g_mem.Write(kGameState + 0x11Cu, 0u, 1);  // input_locked = 0
    g_mem.Write(kGameState + 0x11Du, 0u, 1);  // mission_state = live
    g_mem.Write(kAc0 + 0x04u, 5000u, 4);      // AP > 0
    g_mem.Write(kCam0 + 0x00u, 0u, 1);        // 3rd-person camera
    step_ac_input(0x001089DCu);               // kRaSingleMain
    EXPECT(g_mouse_captured);
    EXPECT(map_key('X') == 0u);
    EXPECT(map_key('C') == 0u);
    EXPECT(map_key(VK_SPACE) == 0u);
    EXPECT(map_key('M') == Bit(kSelect));
    EXPECT(map_key(VK_ESCAPE) == Bit(kStart));

    // Arena defeat (mission_state=5): F_00108338 keeps calling F_00138AB8 from
    // kRaSingleMain while F_0012B600 displays HUD slot 26 (Retry/Exit/Replay)
    // and polls raw Cross (0x4000), Circle (0x2000), and Select (0x0001).
    g_mem.Write(kGameState + 0x11Du, 5u, 1);  // mission_state = post-battle
    g_mem.Write(kAc0 + 0x04u, 0u, 4);         // AP = 0 (defeated)
    step_ac_input(0x001089DCu);
    EXPECT(!g_mouse_captured);
    EXPECT(map_key('X') == Bit(kCross));
    EXPECT(map_key(VK_SPACE) == Bit(kCross));
    EXPECT(map_key('C') == Bit(kCircle));
    EXPECT(map_key(VK_ESCAPE) == Bit(kCircle));
    EXPECT(map_key(VK_BACK) == Bit(kSelect));

    // Repeated frames in mission_state=5 must stay in menu mode (no relapse).
    step_ac_input(0x001089DCu);
    EXPECT(map_key('X') == Bit(kCross));
    EXPECT(map_key('C') == Bit(kCircle));

    // 2P Splitscreen VS post-battle prompt (game_mode=3, kRaVsMain, state=5).
    g_mem.Write(kGameState + 0x132u, 3u, 1);  // 2P VS
    g_mem.Write(kGameState + 0x11Du, 5u, 1);  // post-battle prompt
    step_ac_input(0x00109B78u);               // kRaVsMain
    EXPECT(map_key('X') == Bit(kCross));
    EXPECT(map_key('C') == Bit(kCircle));
    EXPECT(map_key(VK_BACK) == Bit(kSelect));

    // Retrying the Arena match transitions through state 3 (fade out) back to
    // state 0 (live), restoring mission keyboard mode immediately.
    g_mem.Write(kGameState + 0x132u, 2u, 1);
    g_mem.Write(kGameState + 0x11Du, 3u, 1);
    step_ac_input(0x001089DCu);
    EXPECT(map_key('X') == Bit(kCross));

    g_mem.Write(kGameState + 0x11Du, 0u, 1);
    g_mem.Write(kAc0 + 0x04u, 5000u, 4);
    step_ac_input(0x001089DCu);
    EXPECT(g_mouse_captured);
    EXPECT(map_key('X') == 0u);
    EXPECT(map_key('C') == 0u);
    EXPECT(map_key('M') == Bit(kSelect));

    // In-mission cutscenes (mission_state=0, input_locked=1) keep mission
    // keyboard mode so Esc still emits Start (cutscene skip) and releases mouse.
    g_mem.Write(kGameState + 0x132u, 0u, 1);  // Mission
    g_mem.Write(kGameState + 0x11Cu, 1u, 1);  // input_locked = 1
    g_mem.Write(kGameState + 0x11Du, 0u, 1);  // live cutscene
    step_ac_input(0x001089DCu);
    EXPECT(!g_mouse_captured);
    EXPECT(map_key(VK_ESCAPE) == Bit(kStart));
    EXPECT(map_key('X') == 0u);
}

void TestPauseMenuSelectAndAbortKeys() {
    using namespace ps2host::bindings;
    const Table menu = ac2::DefaultMenuKeys();
    Table play = ac2::DefaultGameplayKeys();

    auto map_pause = [&](int vk) -> u16 {
        g_keys_down.clear();
        g_keys_down.insert(vk);
        const u16 mask = ac2::MapNativeKeyboardMenu(
            menu, play, /*in_mission=*/false, /*in_pause=*/true, /*in_map=*/false,
            [](int key) { return g_keys_down.count(key) != 0; });
        g_keys_down.clear();
        return mask;
    };

    // Pause screen: both gameplay Select (M) and menu Select (Backspace) emit
    // Select to trigger abort; Esc/Enter resume, X/Space confirm, C/Esc cancel.
    EXPECT(map_pause('M') == Bit(kSelect));
    EXPECT(map_pause(VK_BACK) == Bit(kSelect));
    EXPECT(map_pause(VK_ESCAPE) == u16(Bit(kStart) | Bit(kCircle)));
    EXPECT(map_pause(VK_RETURN) == Bit(kStart));
    EXPECT(map_pause('X') == Bit(kCross));
    EXPECT(map_pause(VK_SPACE) == Bit(kCross));
    EXPECT(map_pause('C') == Bit(kCircle));

    // Rebound gameplay Select key is honored in the pause menu as well.
    play.physical[kSelect] = 'N';
    EXPECT(map_pause('N') == Bit(kSelect));
    EXPECT(map_pause('M') == 0u);
    EXPECT(map_pause(VK_BACK) == Bit(kSelect));

    // End-to-end through PauseMenuOverride (F_001030A0): releases mouse capture
    // and maps M, Backspace, X, Space, C, and Esc while inside the pause loop.
    ac2::RegisterControlOverrides();
    auto it_pause = g_overrides.find(0x001030A0u);
    EXPECT(it_pause != g_overrides.end());
    EXPECT(g_keyboard_mapper != nullptr);
    if (it_pause == g_overrides.end() || !g_keyboard_mapper) return;

    static bool checked_inside_pause = false;
    checked_inside_pause = false;
    g_on_f001030a0 = [] {
        checked_inside_pause = true;
        EXPECT(!g_mouse_captured);
        auto map_live = [](int vk) -> u16 {
            g_keys_down.clear();
            g_keys_down.insert(vk);
            const u16 mask = g_keyboard_mapper();
            g_keys_down.clear();
            return mask;
        };
        EXPECT(map_live('M') == Bit(kSelect));
        EXPECT(map_live(VK_BACK) == Bit(kSelect));
        EXPECT(map_live('X') == Bit(kCross));
        EXPECT(map_live(VK_SPACE) == Bit(kCross));
        EXPECT(map_live('C') == Bit(kCircle));
        EXPECT(map_live(VK_ESCAPE) == u16(Bit(kStart) | Bit(kCircle)));
    };
    lifted::Context c{};
    it_pause->second(c);
    g_on_f001030a0 = nullptr;
    EXPECT(checked_inside_pause);
}

void TestLimiterReleaseKeyboardBinding() {
    using namespace ps2host::bindings;
    const Table defaults = ac2::DefaultGameplayKeys();
    EXPECT(defaults.physical[kR1] == 'X');

    // Every bound default gameplay key must be unique (no accidental collisions).
    std::set<int> seen;
    for (int i = 0; i < kInputs; ++i) {
        if (defaults.physical[i] != 0) {
            EXPECT(seen.insert(defaults.physical[i]).second);
        }
    }

    auto map_play = [&](const Table& keys, const ac2::ActionMasks& actions, int vk) -> u16 {
        g_keys_down.clear();
        if (vk != 0) g_keys_down.insert(vk);
        const u16 mask = ac2::MapNativeKeyboardGameplay(
            keys, actions, [](int key) { return g_keys_down.count(key) != 0; });
        g_keys_down.clear();
        return mask;
    };

    // Default PS2 ActionMasks: look_up = R2, look_down = L2, over_boost = R3.
    ac2::ActionMasks ps2_default{};
    ps2_default.look_up = Bit(kR2);
    ps2_default.look_down = Bit(kL2);
    ps2_default.over_boost = Bit(kR3);

    EXPECT(map_play(defaults, ps2_default, 'X') == u16(Bit(kR2) | Bit(kL2) | Bit(kR3)));
    EXPECT(map_play(defaults, ps2_default, VK_LSHIFT) == Bit(kR3));
    EXPECT(map_play(defaults, ps2_default, 'C') == u16(Bit(kR2) | Bit(kL2)));

    // Custom in-game AC2 Key Config ActionMasks are honored automatically.
    ac2::ActionMasks custom{};
    custom.look_up = Bit(kTriangle);
    custom.look_down = Bit(kCross);
    custom.over_boost = Bit(kL1);
    EXPECT(map_play(defaults, custom, 'X') == u16(Bit(kTriangle) | Bit(kCross) | Bit(kL1)));

    // Rebinding play.r1 moves Limiter Release to the new key; unbinding clears it.
    Table rebound = defaults;
    rebound.physical[kR1] = 'G';
    EXPECT(map_play(rebound, ps2_default, 'G') == u16(Bit(kR2) | Bit(kL2) | Bit(kR3)));
    EXPECT(map_play(rebound, ps2_default, 'X') == 0u);

    rebound.physical[kR1] = 0;
    EXPECT(map_play(rebound, ps2_default, 'X') == 0u);
    EXPECT(map_play(rebound, ps2_default, 'G') == 0u);

    // End-to-end through AcInputUpdateOverride (F_00138AB8): holding X in live
    // gameplay passes look_up | look_down | over_boost into F_00138AB8 while
    // Ac2KeyboardMapper keeps X silent during live mission mode and restores X
    // as menu Cross once mission_state enters post-battle (5).
    ac2::RegisterControlOverrides();
    ac2::ReloadPlayKeys();
    auto it_input = g_overrides.find(0x00138AB8u);
    EXPECT(it_input != g_overrides.end());
    EXPECT(g_keyboard_mapper != nullptr);
    if (it_input == g_overrides.end() || !g_keyboard_mapper) return;

    constexpr u32 kAc0 = 0x002BB8F0u;
    constexpr u32 kCam0 = 0x002B6080u;
    constexpr u32 kGameState = 0x002B67D0u;

    g_mem.Write(kGameState + 0x132u, 0u, 1);  // Mission
    g_mem.Write(kGameState + 0x11Cu, 0u, 1);  // input_locked = 0
    g_mem.Write(kGameState + 0x11Du, 0u, 1);  // mission_state = live
    g_mem.Write(kAc0 + 0x04u, 5000u, 4);      // AP > 0
    g_mem.Write(kCam0 + 0x00u, 0u, 1);        // 3rd-person camera
    g_mem.Write(kAc0 + 0x730u + 0x14u, Bit(kR2), 2);  // look_up
    g_mem.Write(kAc0 + 0x730u + 0x16u, Bit(kL2), 2);  // look_down
    g_mem.Write(kAc0 + 0x730u + 0x1Au, Bit(kR3), 2);  // over_boost

    ++g_frame;
    g_keys_down.clear();
    g_keys_down.insert('X');
    g_last_f00138ab8_buttons = 0;
    lifted::Context c{};
    c.r[4] = 0u;
    c.r[5] = 0u;
    c.r[31] = 0x001089DCu;  // kRaSingleMain
    it_input->second(c);
    EXPECT(g_last_f00138ab8_buttons == u16(Bit(kR2) | Bit(kL2) | Bit(kR3)));
    EXPECT(g_keyboard_mapper() == 0u);

    // Post-battle prompt: X reverts cleanly to menu Cross.
    g_mem.Write(kGameState + 0x11Du, 5u, 1);
    ++g_frame;
    it_input->second(c);
    EXPECT(g_keyboard_mapper() == Bit(kCross));
    g_keys_down.clear();
}

void TestControllerLayoutsAndClassicAnalog() {
    using namespace ps2host::bindings;

    // Custom in-game AC2 Key Config matching issue #77: Boost moved to L2
    // (swapped with Look Down on Cross), with all other actions distinct.
    ac2::ActionMasks custom{};
    custom.forward = Bit(kUp);
    custom.back = Bit(kDown);
    custom.turn_left = Bit(kLeft);
    custom.turn_right = Bit(kRight);
    custom.change_weapon = Bit(kTriangle);
    custom.boost = Bit(kL2);
    custom.fire_weapon = Bit(kSquare);
    custom.event_blade = Bit(kCircle);
    custom.strafe_left = Bit(kL1);
    custom.strafe_right = Bit(kR1);
    custom.look_up = Bit(kR2);
    custom.look_down = Bit(kCross);
    custom.extension = Bit(kL3);
    custom.over_boost = Bit(kR3);

    // MapControllerSticks: centered and within deadzone emit nothing.
    ps2host::HostPadState pad{};
    EXPECT(ac2::MapControllerSticks(pad, custom, false) == 0u);
    pad.sticks[0] = 0x80 + 0x1C;
    pad.sticks[1] = 0x80 - 0x1C;
    pad.sticks[2] = 0x80 - 0x13;  // the left stick's deadzone is round
    pad.sticks[3] = 0x80 + 0x13;
    EXPECT(ac2::MapControllerSticks(pad, custom, false) == 0u);

    // Left stick drives forward/back/strafe using live ActionMasks.
    pad = ps2host::HostPadState{};
    pad.sticks[3] = 0x00;  // left stick up
    EXPECT(ac2::MapControllerSticks(pad, custom, false) == custom.forward);
    pad.sticks[3] = 0xFF;  // left stick down
    EXPECT(ac2::MapControllerSticks(pad, custom, false) == custom.back);
    pad.sticks[3] = 0x80;
    pad.sticks[2] = 0x00;  // left stick left
    EXPECT(ac2::MapControllerSticks(pad, custom, false) == custom.strafe_left);
    pad.sticks[2] = 0xFF;  // left stick right
    EXPECT(ac2::MapControllerSticks(pad, custom, false) == custom.strafe_right);

    // Right stick drives turn/look and honors invert_look_y.
    pad = ps2host::HostPadState{};
    pad.sticks[0] = 0x00;  // right stick left
    EXPECT(ac2::MapControllerSticks(pad, custom, false) == custom.turn_left);
    pad.sticks[0] = 0xFF;  // right stick right
    EXPECT(ac2::MapControllerSticks(pad, custom, false) == custom.turn_right);
    pad.sticks[0] = 0x80;
    pad.sticks[1] = 0x00;  // right stick up
    EXPECT(ac2::MapControllerSticks(pad, custom, false) == custom.look_up);
    EXPECT(ac2::MapControllerSticks(pad, custom, true) == custom.look_down);
    pad.sticks[1] = 0xFF;  // right stick down
    EXPECT(ac2::MapControllerSticks(pad, custom, false) == custom.look_down);
    EXPECT(ac2::MapControllerSticks(pad, custom, true) == custom.look_up);

    // MapModernController combines stick mapping with AC6 button defaults.
    pad = ps2host::HostPadState{};
    pad.sticks[3] = 0x00;       // forward
    pad.buttons = Bit(kL2);     // in Modern, L2 is blade/event
    pad.l2 = 255;
    EXPECT(ac2::MapModernController(pad, custom, false) == u16(custom.forward | custom.event_blade));

    // D-pad Down is Limiter Release in Modern (L3 + R3 opens the settings overlay).
    const u16 limiter_release = u16(custom.look_up | custom.look_down | custom.over_boost);
    pad = ps2host::HostPadState{};
    pad.buttons = Bit(kDown);
    EXPECT(ac2::MapModernController(pad, custom, false) == limiter_release);

    // MapNexusController: every button, plus an analog-only trigger pull.
    const struct { int input; u16 want; } nexus[] = {
        {kR1, custom.fire_weapon}, {kL1, custom.event_blade}, {kR2, custom.boost},
        {kL2, custom.change_weapon}, {kCross, custom.over_boost}, {kCircle, custom.extension},
        {kR3, u16(custom.look_up | custom.look_down)}, {kDown, limiter_release},
        {kStart, Bit(kStart)}, {kSelect, Bit(kSelect)},
        {kSquare, 0}, {kTriangle, 0}, {kL3, 0}, {kUp, 0}, {kLeft, 0}, {kRight, 0},
    };
    for (const auto& n : nexus) {
        ps2host::HostPadState p{};
        p.buttons = Bit(n.input);
        EXPECT(ac2::MapNexusController(p, custom, false) == n.want);
    }
    ps2host::HostPadState trigger{};
    trigger.r2 = 255;
    trigger.sticks[3] = 0x00;
    EXPECT(ac2::MapNexusController(trigger, custom, false) == u16(custom.forward | custom.boost));

    // End-to-end through CaptureController + AcInputUpdateOverride (F_00138AB8).
    g_port_options.clear();
    ac2::RegisterControlOverrides();
    auto it_input = g_overrides.find(0x00138AB8u);
    EXPECT(it_input != g_overrides.end());
    EXPECT(g_controller_filter != nullptr);
    if (it_input == g_overrides.end() || !g_controller_filter) return;

    // Verify PortOption exposes every layout.
    const ps2host::PortOption* layout_opt = nullptr;
    for (const auto& opt : g_port_options) {
        if (opt.name == "CONTROLLER LAYOUT") {
            layout_opt = &opt;
            break;
        }
    }
    EXPECT(layout_opt != nullptr);
    if (layout_opt) {
        EXPECT(layout_opt->values.size() == 4u);
        layout_opt->set(0);
        EXPECT(g_settings["controller_layout"] == "classic");
        EXPECT(layout_opt->now() == 0);
        layout_opt->set(1);
        EXPECT(g_settings["controller_layout"] == "classic_analog");
        EXPECT(layout_opt->now() == 1);
        layout_opt->set(2);
        EXPECT(g_settings["controller_layout"] == "modern");
        EXPECT(layout_opt->now() == 2);
        layout_opt->set(3);
        EXPECT(g_settings["controller_layout"] == "nexus");
        EXPECT(layout_opt->now() == 3);
    }

    constexpr u32 kAc0 = 0x002BB8F0u;
    constexpr u32 kAcStride = 0x38E0u;
    constexpr u32 kCam0 = 0x002B6080u;
    constexpr u32 kCamStride = 0x100u;
    constexpr u32 kGameState = 0x002B67D0u;

    auto write_actions = [&](u32 player, const ac2::ActionMasks& a) {
        const u32 base = kAc0 + player * kAcStride + 0x730u;
        g_mem.Write(base + 0x00u, a.forward, 2);
        g_mem.Write(base + 0x02u, a.back, 2);
        g_mem.Write(base + 0x04u, a.turn_left, 2);
        g_mem.Write(base + 0x06u, a.turn_right, 2);
        g_mem.Write(base + 0x08u, a.change_weapon, 2);
        g_mem.Write(base + 0x0Au, a.boost, 2);
        g_mem.Write(base + 0x0Cu, a.fire_weapon, 2);
        g_mem.Write(base + 0x0Eu, a.event_blade, 2);
        g_mem.Write(base + 0x10u, a.strafe_left, 2);
        g_mem.Write(base + 0x12u, a.strafe_right, 2);
        g_mem.Write(base + 0x14u, a.look_up, 2);
        g_mem.Write(base + 0x16u, a.look_down, 2);
        g_mem.Write(base + 0x18u, a.extension, 2);
        g_mem.Write(base + 0x1Au, a.over_boost, 2);
    };

    g_mem.Write(kGameState + 0x132u, 0u, 1);  // Mission
    g_mem.Write(kGameState + 0x11Cu, 0u, 1);  // input_locked = 0
    g_mem.Write(kGameState + 0x11Du, 0u, 1);  // mission_state = live
    g_mem.Write(kAc0 + 0x04u, 5000u, 4);      // P0 AP > 0
    g_mem.Write(kCam0 + 0x00u, 0u, 1);        // P0 3rd-person camera
    write_actions(0u, custom);

    auto run_pad_frame = [&](u32 player, u32 ra, ps2host::HostPadState p) -> u16 {
        ++g_frame;
        p.port = u8(player);
        g_controller_filter(&p);
        g_keys_down.clear();
        g_last_f00138ab8_buttons = 0;
        lifted::Context c{};
        c.r[4] = player;
        c.r[5] = p.buttons;
        c.r[31] = ra;
        it_input->second(c);
        return g_last_f00138ab8_buttons;
    };

    // Hold L2 (rebound to Boost in Key Config) while pushing Left Stick Up and
    // Right Stick Right + Up.
    ps2host::HostPadState combo{};
    combo.buttons = Bit(kL2);
    combo.l2 = 255;
    combo.sticks[2] = 0x80;
    combo.sticks[3] = 0x00;  // left stick up -> forward
    combo.sticks[0] = 0xFF;  // right stick right -> turn_right
    combo.sticks[1] = 0x00;  // right stick up -> look_up (or look_down if inverted)

    // Classic: raw L2 passes through; sticks are ignored.
    g_settings["controller_layout"] = "classic";
    g_settings["invert_look_y"] = "off";
    EXPECT(run_pad_frame(0u, 0x001089DCu, combo) == Bit(kL2));

    // Classic + Analog: raw L2 (Boost) passes through intact AND sticks drive
    // forward + turn_right + look_up using custom ActionMasks.
    g_settings["controller_layout"] = "classic_analog";
    g_settings["invert_look_y"] = "off";
    EXPECT(run_pad_frame(0u, 0x001089DCu, combo) ==
           u16(Bit(kL2) | custom.forward | custom.turn_right | custom.look_up));

    // Classic + Analog honors invert_look_y.
    g_settings["invert_look_y"] = "on";
    EXPECT(run_pad_frame(0u, 0x001089DCu, combo) ==
           u16(Bit(kL2) | custom.forward | custom.turn_right | custom.look_down));

    // Modern: replaces L2 with AC6 blade/event (ignoring Key Config on L2) and
    // maps sticks.
    g_settings["controller_layout"] = "modern";
    g_settings["invert_look_y"] = "off";
    EXPECT(run_pad_frame(0u, 0x001089DCu, combo) ==
           u16(custom.event_blade | custom.forward | custom.turn_right | custom.look_up));
    EXPECT(run_pad_frame(0u, 0x001089DCu, pad) == limiter_release);

    // AC4 / Nexus: L2 is weapon change, whatever Key Config has on it.
    g_settings["controller_layout"] = "nexus";
    EXPECT(run_pad_frame(0u, 0x001089DCu, combo) ==
           u16(custom.change_weapon | custom.forward | custom.turn_right | custom.look_up));

    // 2P splitscreen VS: Player 1 also gets Classic + Analog with P1's own
    // ActionMasks.
    g_settings["controller_layout"] = "classic_analog";
    g_settings["invert_look_y"] = "off";
    g_mem.Write(kGameState + 0x132u, 3u, 1);  // 2P VS
    g_mem.Write(kAc0 + kAcStride + 0x04u, 5000u, 4);
    g_mem.Write(kCam0 + kCamStride + 0x00u, 0u, 1);
    write_actions(1u, custom);
    EXPECT(run_pad_frame(1u, 0x00109B78u, combo) ==
           u16(Bit(kL2) | custom.forward | custom.turn_right | custom.look_up));

    // Right stick travel sets the turn and look speed, on either player's AC.
    auto near = [](float a, float b) { return std::fabs(a - b) < 1e-5f; };
    EXPECT(ac2::StickLookScale(0x80) == 0.0f && ac2::StickLookScale(0x80 + 0x1C) == 0.0f);
    EXPECT(ac2::StickLookScale(0x80 + 0x1D) > 0.0f && ac2::StickLookScale(0x80 + 0x1D) < 0.02f);
    EXPECT(ac2::StickLookScale(0xFF) == 1.0f && ac2::StickLookScale(0x00) == 1.0f);
    EXPECT(near(ac2::StickLookScale(0x80 + 0x4A), 0.5f) && near(ac2::StickLookScale(0x80 - 0x4A), 0.5f));
    WriteF32(kPitchTopSpeed, 0.027f);
    ps2host::HostPadState half{};
    half.sticks[0] = 0x80 + 0x4A;
    half.sticks[1] = 0x80 - 0x4A;
    for (const char* layout : {"classic_analog", "modern", "nexus"}) {
        g_settings["controller_layout"] = layout;
        EXPECT(run_pad_frame(1u, 0x00109B78u, half) == u16(custom.turn_right | custom.look_up));
        EXPECT(near(g_seen_turn_top, 0.5f) && near(g_seen_pitch_top, 0.0135f));
        EXPECT(ReadF32(kPitchTopSpeed) == 0.027f);
        // Let go: the limit stays, as AC2 still acts on the button for a moment.
        EXPECT(run_pad_frame(1u, 0x00109B78u, ps2host::HostPadState{}) == 0u);
        EXPECT(near(g_seen_turn_top, 0.5f) && near(g_seen_pitch_top, 0.0135f));
        run_pad_frame(1u, 0x00109B78u, combo);
        EXPECT(g_seen_turn_top == 1.0f && g_seen_pitch_top == 0.027f);
    }
    // A turn or look button keeps full speed whatever the stick does, and Classic ignores the stick.
    g_settings["controller_layout"] = "classic_analog";
    half.buttons = u16(custom.turn_right | custom.look_up);
    run_pad_frame(1u, 0x00109B78u, half);
    EXPECT(g_seen_turn_top == 1.0f && g_seen_pitch_top == 0.027f);
    half.buttons = 0;
    g_settings["controller_layout"] = "classic";
    run_pad_frame(1u, 0x00109B78u, half);
    EXPECT(g_seen_turn_top == 1.0f && g_seen_pitch_top == 0.027f);

    // Left stick: nearest of AC2's 8 directions as buttons, exact angle and
    // travel in F_00140D18. The stubbed AC walks forward (0, -2) at top speed 1.
    auto moved = [&](float x, float z, float speed) {
        return near(g_seen_move[0], x) && near(g_seen_move[1], z) && near(g_seen_move[2], speed);
    };
    const u32 ac1 = kAc0 + kAcStride;
    g_settings["controller_layout"] = "modern";
    g_mem.Write(ac1 + 0x0Cu, 3u, 2);
    WriteF32(ac1 + 0x64u, 0.0f);
    ps2host::HostPadState push{};
    push.sticks[3] = 0x80 - 0x4A;
    EXPECT(run_pad_frame(1u, 0x00109B78u, push) == custom.forward);
    EXPECT(moved(0.0f, -2.0f, 0.5f));
    push.sticks[2] = 0x80 + 30;  // 14 degrees right (-x) of forward, full travel
    push.sticks[3] = 0x80 - 120;
    EXPECT(run_pad_frame(1u, 0x00109B78u, push) == custom.forward);
    const float r = std::sqrt(30.0f * 30.0f + 120.0f * 120.0f);
    EXPECT(moved(-2.0f * 30.0f / r, -2.0f * 120.0f / r, 1.0f));
    // Let go: held, as AC2 still acts on the button for a moment.
    EXPECT(run_pad_frame(1u, 0x00109B78u, ps2host::HostPadState{}) == 0u);
    EXPECT(moved(-2.0f * 30.0f / r, -2.0f * 120.0f / r, 1.0f));
    push.sticks[2] = 0x80 + 90;
    push.sticks[3] = 0x80 + 90;
    EXPECT(run_pad_frame(1u, 0x00109B78u, push) == u16(custom.back | custom.strafe_right));
    EXPECT(moved(0.0f, -2.0f, 1.0f));  // AC2 is not moving that way yet
    push = ps2host::HostPadState{};
    push.sticks[3] = 0x80 - 0x4A;
    g_mem.Write(ac1 + 0x0Cu, 11u, 2);  // blade: not steered
    run_pad_frame(1u, 0x00109B78u, push);
    EXPECT(moved(0.0f, -2.0f, 1.0f));
    g_mem.Write(ac1 + 0x0Cu, 3u, 2);
    g_settings["controller_layout"] = "classic_analog";
    push.buttons = custom.forward;  // a held direction button walks at full speed
    run_pad_frame(1u, 0x00109B78u, push);
    EXPECT(moved(0.0f, -2.0f, 1.0f));

    // Reset settings so later tests see defaults.
    g_settings.erase("controller_layout");
    g_settings.erase("invert_look_y");
}

}  // namespace

int main() {
    TestShouldResetStateTimer();
    TestMouseCameraPreservesActiveStateTimer();
    TestMouseFreeCamera();
    TestShouldUseMissionKeyboardMode();
    TestArenaDefeatEnablesMenuKeys();
    TestPauseMenuSelectAndAbortKeys();
    TestLimiterReleaseKeyboardBinding();
    TestControllerLayoutsAndClassicAnalog();
    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("PASS: test_controls\n");
    return 0;
}
