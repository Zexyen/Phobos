/*
 * Unit tests for games/ac2/port/high_fps.cpp and cutscene_skip.cpp integration:
 *   - Non-step subtitle rendering (HighFpsOnMsgRender) dispatches 0x00199098
 *     and 0x00198D80 via lifted::Call so widescreen.cpp's MsgBoxDrawOverride
 *     and MsgTextDrawOverride run identically on step and non-step frames.
 *   - Primary VIF1 build (F_0012CA78) is deferred until HighFpsOnSceneRender
 *     after PlaceSceneBetween(t), so ACs, AC part tables, and enemies copy
 *     interpolated bone+0x40 -> bone+0x00 at the exact picture time t on both
 *     step and non-step frames before F_0010E1B0 kicks, and canonical RAM is
 *     restored afterward.
 *
 * Build & run:
 *   clang++ -std=c++17 -Wall -Wextra -Werror \
 *       -Iengine/host/include -Iengine/runtime/include \
 *       games/ac2/port/high_fps.cpp games/ac2/port/cutscene_skip.cpp \
 *       games/ac2/port/test_high_fps.cpp -o /tmp/test_high_fps && /tmp/test_high_fps
 */

#include "cutscene_skip.h"
#include "high_fps.h"
#include "widescreen.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "ps2host/high_fps.h"
#include "ps2host/host.h"
#include "ps2host/memory.h"
#include "ps2host/run.h"
#include "ps2rt/generated.h"
#include "ps2rt/lifted.h"

namespace {

constexpr u32 kGpBase = 0x00300000u;
constexpr u32 kGpStageFxCounter = 0xFFFFB1D0u;
constexpr u32 kGpStageId = 0xFFFFB1E4u;
constexpr u32 kGpFreezeCounter = 0xFFFFB214u;
constexpr u32 kGpVif1TerrainPtr = 0xFFFFB27Cu;
constexpr u32 kGpAcCount = 0xFFFFB2B4u;
constexpr u32 kGpActivePlayer = 0xFFFFB2B8u;
constexpr u32 kGpMapHeaderPtr = 0xFFFFB2F4u;
constexpr u32 kGpParticleCount = 0xFFFFB354u;
constexpr u32 kGpMissionTimer = 0xFFFFB3A4u;

constexpr u32 kStageHookTableAddr = 0x003CA170u;
constexpr u32 kAddrWeatherSprite = 0x0010C950u;
constexpr u32 kAddrStage30Weather = 0x0015B4F8u;
constexpr u32 kAddrStage31Weather = 0x0015B830u;
constexpr u32 kAddrStageVramScroll = 0x0015B278u;
constexpr u32 kRaStage30Layer1 = 0x0015B6B4u;
constexpr u32 kRaStage30Layer2 = 0x0015B80Cu;
constexpr u32 kRaStage31Layer1 = 0x0015B9FCu;
constexpr u32 kRaStage31Layer2 = 0x0015BB5Cu;
constexpr u32 kRaPauseBackdrop = 0x00103794u;
constexpr u32 kWeatherXyzScratchAddr = 0x00603000u;

constexpr u32 kProjMatrixAddr = 0x002B5880u;
constexpr u32 kViewMatrixAddr = 0x002B5A00u;
constexpr u32 kInvViewRotAddr = 0x002B5A80u;
constexpr u32 kViewProjMatrixAddr = 0x002B5C00u;
constexpr u32 kRenderViewProjAddr = 0x002B5D80u;

constexpr u32 kGameStateBase = 0x002B67D0u;
constexpr u32 kMsgHideFlagAddr = kGameStateBase + 0x135u;
constexpr u32 kMessageShowFlagAddr = 0x003B8E83u;
constexpr u32 kMessageBoxBase = 0x003E8C80u;

constexpr u32 kAcArrayBase = 0x002BB8F0u;
constexpr u32 kAcObjAddr = 0x002C2B00u;
constexpr u32 kAcPart0Addr = 0x002CE400u;
constexpr u32 kParticleListAddr = 0x003C1780u;
constexpr u32 kParticle0Addr = 0x002D4D00u;
constexpr u32 kParticle1Addr = 0x002D4E00u;
constexpr u32 kParticle2Addr = 0x002D4F00u;
constexpr u32 kBoosterMat0Addr = kAcArrayBase + 0x2470u;
constexpr u32 kBoosterMat1Addr = kAcArrayBase + 0x24E0u;
constexpr u32 kAcBoneBase = 0x00500000u;
constexpr u32 kAcPartBoneBase = 0x00502000u;
constexpr u32 kTerrainChainSentinel = 0x00601000u;

constexpr u32 kRaMissionVsync = 0x00108458u;
constexpr u32 kRaMissionTerrainBuild = 0x00108494u;
constexpr u32 kRaMissionSceneRender = 0x00108B04u;
constexpr u32 kRaMissionMsgRender = 0x00108BA8u;
constexpr u32 kRaMissionHudRender = 0x00108B6Cu;
constexpr u32 kRaLockReticleProject = 0x00159118u;

ps2host::Memory g_mem;
std::map<u32, ps2host::GuestFunction> g_overrides;
std::atomic<bool> g_stop_requested{false};

bool g_high_fps_active = false;
int g_next_steps = 1;
float g_picture_time = 1.0f;

struct DispatchRecord {
    u32 target = 0;
    u32 ra = 0;
    u64 a0 = 0;
    u64 a1 = 0;
    u64 a2 = 0;
    u64 a3 = 0;
};
std::vector<DispatchRecord> g_dispatches;

int g_terrain_build_calls = 0;
int g_vif1_kick_calls = 0;
u32 g_last_kicked_ptr = 0;
float g_ac_bone_x_at_terrain_build = -1.0f;
float g_part_bone_x_at_terrain_build = -1.0f;
float g_ac_pos_x_at_terrain_build = -1.0f;
float g_rvp_tx_at_terrain_build = -1.0f;
float g_ac_bone00_x_at_vif1_kick = -1.0f;
float g_part_bone00_x_at_vif1_kick = -1.0f;
int g_scene_render_calls = 0;
int g_msg_render_orig_calls = 0;
int g_msg_box_override_calls = 0;
int g_msg_text_override_calls = 0;

// Captured state during F_0012B600 (SceneRender) for booster & lock-on tests.
bool g_enable_booster_probe = false;
float g_booster0_tx_at_render = -1.0f;
float g_booster0_sx_at_render = -1.0f;
float g_booster0_sz_at_render = -1.0f;
float g_booster1_tx_at_render = -1.0f;
float g_booster1_sz_at_render = -1.0f;
float g_part2_rot_x_at_render = 0.0f;
float g_part2_scale_x_at_render = 0.0f;

bool g_enable_lockon_probe = false;
float g_ac_struct_pos_x_at_render = -1.0f;
float g_ac_pitch_at_render = 0.0f;
float g_ac_yaw_at_render = 0.0f;
float g_fcs_aim_yaw_at_render = 0.0f;
float g_slot0_pos_x_at_render = -1.0f;
u32 g_freeze_at_lock_reticle_draw = 99u;
s32 g_lock_reticle_drawn_x = -1;
s32 g_lock_reticle_drawn_y = -1;
int g_lock_reticle_draw_calls = 0;

struct WeatherQuadRecord {
    u32 ra = 0;
    u32 x0 = 0;
    u32 y0 = 0;
    u32 x1 = 0;
    u32 y1 = 0;
};
std::vector<WeatherQuadRecord> g_weather_quads;
int g_vram_scroll_calls = 0;

void MockStageWeatherHook(lifted::Context& c, u32 ra1, u32 sx1, u32 sy1, u32 ra2, u32 sx2, u32 sy2) {
    const u32 counter = u32(g_mem.Read(u32(c.r[28]) + kGpStageFxCounter, 4));
    auto emit_layer = [&](u32 ra, u32 sx, u32 sy) {
        const u32 u_off = (counter * sx) % 640u;
        const u32 v_off = (counter * sy) % 224u;
        g_mem.Write(kWeatherXyzScratchAddr + 0x00u, (0x6C0u - u_off) << 4, 4);
        g_mem.Write(kWeatherXyzScratchAddr + 0x04u, (0x6B0u + v_off) << 4, 4);
        g_mem.Write(kWeatherXyzScratchAddr + 0x10u, (0xBC0u - u_off) << 4, 4);
        g_mem.Write(kWeatherXyzScratchAddr + 0x14u, (0x870u + v_off) << 4, 4);
        lifted::Context sc = c;
        sc.r[5] = kWeatherXyzScratchAddr;
        sc.r[31] = ra;
        g_overrides.at(kAddrWeatherSprite)(sc);
    };
    emit_layer(ra1, sx1, sy1);
    emit_layer(ra2, sx2, sy2);
}

void MockStage30Weather(lifted::Context& c) {
    MockStageWeatherHook(c, kRaStage30Layer1, 64u, 2u, kRaStage30Layer2, 32u, 1u);
}

void MockStage31Weather(lifted::Context& c) {
    MockStageWeatherHook(c, kRaStage31Layer1, 12u, 6u, kRaStage31Layer2, 6u, 3u);
}

void MockStageVramScroll(lifted::Context&) { ++g_vram_scroll_calls; }

void MockMsgBoxOverride(lifted::Context&) { ++g_msg_box_override_calls; }
void MockMsgTextOverride(lifted::Context&) { ++g_msg_text_override_calls; }

void WriteFloat(u32 addr, float v) {
    u8* p = g_mem.Translate(addr, 4);
    std::memcpy(p, &v, 4);
}

void WriteScaledMat4(u32 addr, float sx, float sy, float sz, float yaw, float tx, float ty, float tz) {
    const float cy = std::cos(yaw);
    const float syaw = std::sin(yaw);
    float m[16] = {
        cy * sx,  0.0f, -syaw * sx, 0.0f,
        0.0f,     sy,    0.0f,      0.0f,
        syaw * sz, 0.0f, cy * sz,   0.0f,
        tx,       ty,    tz,        1.0f,
    };
    u8* p = g_mem.Translate(addr, 64);
    std::memcpy(p, m, 64);
}

void WriteIdentityMat4(u32 addr, float tx, float ty, float tz) {
    float m[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        tx,   ty,   tz,   1.0f,
    };
    u8* p = g_mem.Translate(addr, 64);
    std::memcpy(p, m, 64);
}

void WriteVec3(u32 addr, float x, float y, float z) {
    float v[3] = {x, y, z};
    u8* p = g_mem.Translate(addr, 12);
    std::memcpy(p, v, 12);
}

float ReadFloat(u32 addr) {
    float f = 0.0f;
    std::memcpy(&f, g_mem.Translate(addr, 4), 4);
    return f;
}

float RowLen3(u32 mat_addr, int row) {
    const float x = ReadFloat(mat_addr + u32(row * 16 + 0));
    const float y = ReadFloat(mat_addr + u32(row * 16 + 4));
    const float z = ReadFloat(mat_addr + u32(row * 16 + 8));
    return std::sqrt(x * x + y * y + z * z);
}

void CopyMat4(u32 dst, u32 src) {
    std::memcpy(g_mem.Translate(dst, 64), g_mem.Translate(src, 64), 64);
}

lifted::Context MakeCtx(u32 ra) {
    lifted::Context c{};
    c.r[28] = kGpBase;
    c.r[29] = 0x01EFF000u;
    c.r[31] = ra;
    return c;
}

int g_failures = 0;
bool g_interrupt_taken = false;
bool g_taken_before_wait = false;

void Check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

void CheckNear(float got, float want, float eps, const char* msg) {
    if (!(std::fabs(got - want) <= eps)) {
        std::fprintf(stderr, "FAIL: %s (got %.4f, want %.4f)\n", msg, got, want);
        ++g_failures;
    }
}

}  // namespace

// Minimal ps2host / generated / lifted / ac2 stubs.
namespace generated {
u8* ram_base = nullptr;
u8* scratchpad_base = nullptr;
bool ram_watched = false;
}  // namespace generated

namespace lifted {
void Call(Context& c, u32 target) {
    g_dispatches.push_back(DispatchRecord{target, u32(c.r[31]), c.r[4], c.r[5], c.r[6], c.r[7]});
    auto it = g_overrides.find(target);
    if (it != g_overrides.end()) {
        it->second(c);
    }
}
void BudgetSpent(Context& c, u32) {
    c.attention = 0;
    g_interrupt_taken = true;
}
}  // namespace lifted

namespace ps2host {

Memory::Memory() : rdram_(kRdramSize, 0u) {
    generated::ram_base = rdram_.data();
    generated::scratchpad_base = scratchpad_.data();
}

u8* Memory::Translate(u32 address, u32 size) {
    if (address >= 0x70000000u && address < 0x70004000u) {
        const u32 off = address - 0x70000000u;
        return off + size <= scratchpad_.size() ? scratchpad_.data() + off : nullptr;
    }
    const u32 off = address & 0x01FFFFFFu;
    return off + size <= rdram_.size() ? rdram_.data() + off : nullptr;
}

u64 Memory::Read(u32 address, u32 size) {
    const u8* p = Translate(address, size);
    if (!p) return 0;
    u64 v = 0;
    std::memcpy(&v, p, size);
    return v;
}

void Memory::Write(u32 address, u64 value, u32 size) {
    if (u8* p = Translate(address, size)) std::memcpy(p, &value, size);
}

Memory& GuestMemory() { return g_mem; }

void Override(u32 address, GuestFunction fn, const char*) { g_overrides[address] = fn; }
void AddIdleLoop(u32) {}
InterruptWait::InterruptWait() { g_taken_before_wait = g_interrupt_taken; }
InterruptWait::~InterruptWait() = default;
std::atomic<bool>& StopRequested() { return g_stop_requested; }
bool WindowClosed() { return false; }
bool g_pc_menu_open = false;
int g_high_fps_steps_calls = 0;

bool PcMenuOpen() { return g_pc_menu_open; }
void KeepWindowAnswering() {}

void HighFpsConfigure(const HighFpsGame&) {}
bool HighFpsFrameSteps(u32, unsigned) { return true; }
void HighFpsStepped() {}
void HighFpsPicture() {}
int HighFpsSteps(unsigned, int) {
    ++g_high_fps_steps_calls;
    return g_next_steps;
}
void HighFpsBlank() {}
void HighFpsLeave(const char*) { g_high_fps_active = false; }
bool HighFpsActive() { return g_high_fps_active; }
float HighFpsPictureTime() { return g_picture_time; }

}  // namespace ps2host

namespace ac2 {
void WidescreenOnFrame() {}
}  // namespace ac2

// Lifted guest function stubs.
void F_00101F10(lifted::Context&) {}
void F_00108C88(lifted::Context& c) { c.r[2] = 0; }
void F_0010A8B8(lifted::Context&) {}
void F_0010C950(lifted::Context& c) {
    const u32 xyz = u32(c.r[5]);
    g_weather_quads.push_back(WeatherQuadRecord{
        u32(c.r[31]),
        u32(g_mem.Read(xyz + 0x00u, 4)),
        u32(g_mem.Read(xyz + 0x04u, 4)),
        u32(g_mem.Read(xyz + 0x10u, 4)),
        u32(g_mem.Read(xyz + 0x14u, 4)),
    });
}
void F_0010E1B0(lifted::Context& c) {
    ++g_vif1_kick_calls;
    g_last_kicked_ptr = u32(c.r[4]);
    g_ac_bone00_x_at_vif1_kick = ReadFloat(kAcBoneBase + 0x30u);
    g_part_bone00_x_at_vif1_kick = ReadFloat(kAcPartBoneBase + 0x30u);
}
void F_001102F8(lifted::Context&) {}
// Like HUD slot 7 (F_00117D80): every draw decrements the mission countdown.
int g_hud_render_calls = 0;
void F_00115078(lifted::Context&) {
    ++g_hud_render_calls;
    g_mem.Write(kGpBase + kGpMissionTimer, g_mem.Read(kGpBase + kGpMissionTimer, 4) - 1u, 4);
}
void F_0012B5D0(lifted::Context&) {}
void F_00159080(lifted::Context& c) {
    // Mirrors F_00159080 for slot 0: projects slot+0x30 through 0x002B5D80,
    // invokes HighFpsOnLockReticleProject (just as widescreen's Project3DOverride
    // does), and applies internal smoothing only when gp+kGpFreezeCounter == 0.
    ++g_lock_reticle_draw_calls;
    const u32 gp = u32(c.r[28]);
    const u32 slot = u32(c.r[4]);
    const u32 freeze = u32(g_mem.Read(gp + kGpFreezeCounter, 4));
    g_freeze_at_lock_reticle_draw = freeze;

    float pos[4];
    std::memcpy(pos, g_mem.Translate(slot + 0x30u, 16), 16);
    float vp[16];
    std::memcpy(vp, g_mem.Translate(kRenderViewProjAddr, 64), 64);
    float clip[4];
    for (int col = 0; col < 4; ++col) {
        clip[col] = pos[0] * vp[col] + pos[1] * vp[4 + col] + pos[2] * vp[8 + col] + pos[3] * vp[12 + col];
    }
    const float q = 1.0f / clip[3];
    const u32 scratch_out = 0x00602000u;
    g_mem.Write(scratch_out + 0x0u, u32(s32(clip[0] * q * 16.0f)), 4);
    g_mem.Write(scratch_out + 0x4u, u32(s32(clip[1] * q * 16.0f)), 4);
    g_mem.Write(scratch_out + 0x8u, u32(s32(clip[2] * q * 16.0f)), 4);
    ac2::HighFpsOnLockReticleProject(kRaLockReticleProject, slot + 0x30u, scratch_out);

    s32 draw_x = s32(g_mem.Read(scratch_out + 0x0u, 4)) & ~0xF;
    s32 draw_y = s32(g_mem.Read(scratch_out + 0x4u, 4)) & ~0xF;
    if (freeze == 0u) {
        auto step_smooth = [](s32 prev, s32 raw) -> s32 {
            const s32 d = (raw - prev) >> 2;
            return (d == 0) ? raw : s32(float(prev) + float(d));
        };
        draw_x = step_smooth(s32(g_mem.Read(slot + 0x70u, 4)), draw_x);
        draw_y = step_smooth(s32(g_mem.Read(slot + 0x74u, 4)), draw_y);
        g_mem.Write(slot + 0x70u, u32(draw_x), 4);
        g_mem.Write(slot + 0x74u, u32(draw_y), 4);
    }
    g_lock_reticle_drawn_x = draw_x;
    g_lock_reticle_drawn_y = draw_y;
}
void F_0012B600(lifted::Context& c) {
    ++g_scene_render_calls;
    if (g_enable_booster_probe) {
        g_booster0_tx_at_render = ReadFloat(kBoosterMat0Addr + 0x30u);
        g_booster0_sx_at_render = RowLen3(kBoosterMat0Addr, 0);
        g_booster0_sz_at_render = RowLen3(kBoosterMat0Addr, 2);
        g_booster1_tx_at_render = ReadFloat(kBoosterMat1Addr + 0x30u);
        g_booster1_sz_at_render = RowLen3(kBoosterMat1Addr, 2);
        g_part2_rot_x_at_render = ReadFloat(kParticle2Addr + 0x90u);
        g_part2_scale_x_at_render = ReadFloat(kParticle2Addr + 0xA0u);
    }
    if (g_enable_lockon_probe) {
        g_ac_struct_pos_x_at_render = ReadFloat(kAcArrayBase + 0x50u);
        g_ac_pitch_at_render = ReadFloat(kAcArrayBase + 0x30u);
        g_ac_yaw_at_render = ReadFloat(kAcArrayBase + 0x64u);
        g_fcs_aim_yaw_at_render = ReadFloat(kAcArrayBase + 0x108u);
        g_slot0_pos_x_at_render = ReadFloat(kAcArrayBase + 0x130u + 0x30u);
        lifted::Context lc = c;
        lc.r[4] = kAcArrayBase + 0x130u;
        lc.r[5] = 1u;
        lc.r[6] = 0u;
        if (!ac2::HighFpsOnLockReticleMain(lc)) {
            F_00159080(lc);
        }
    }
}
void F_0012CA78(lifted::Context& c) {
    // Mirrors the real F_0012CA78: copies bone+0x40 -> bone+0x00 for ACs and
    // AC parts, then publishes the VIF1 DMA chain head at gp + 0xFFFFB27C.
    ++g_terrain_build_calls;
    g_ac_bone_x_at_terrain_build = ReadFloat(kAcBoneBase + 0x40u + 0x30u);
    g_part_bone_x_at_terrain_build = ReadFloat(kAcPartBoneBase + 0x40u + 0x30u);
    g_ac_pos_x_at_terrain_build = ReadFloat(kAcObjAddr + 0x10u);
    g_rvp_tx_at_terrain_build = ReadFloat(kRenderViewProjAddr + 0x30u);
    CopyMat4(kAcBoneBase, kAcBoneBase + 0x40u);
    CopyMat4(kAcPartBoneBase, kAcPartBoneBase + 0x40u);
    g_mem.Write(u32(c.r[28]) + kGpVif1TerrainPtr, kTerrainChainSentinel, 4);
}
void F_00196F38(lifted::Context&) {}
void F_00197748(lifted::Context&) {}
void F_001978D0(lifted::Context&) {}
void F_00197EF8(lifted::Context&) {}
void F_00198708(lifted::Context&) {}
void F_00199780(lifted::Context&) {}
void F_00199AA8(lifted::Context&) {}
void F_00199AF8(lifted::Context&) { ++g_msg_render_orig_calls; }
void F_001AB248(lifted::Context&) {}
void F_00277438(lifted::Context&) {}
void F_00281BA0(lifted::Context&) {}

namespace {

void SetupAcAndCamera(float cam_tx, float ac_x, float part_x) {
    // Projection = identity so ViewProj == View.
    WriteIdentityMat4(kProjMatrixAddr, 0.0f, 0.0f, 0.0f);
    // View matrix: row 3 = (-eye_x, 0, 0, 1), so eye_x = -cam_tx.
    WriteIdentityMat4(kViewMatrixAddr, cam_tx, 0.0f, 0.0f);
    WriteIdentityMat4(kInvViewRotAddr, 0.0f, 0.0f, 0.0f);
    WriteIdentityMat4(kViewProjMatrixAddr, cam_tx, 0.0f, 0.0f);

    g_mem.Write(kGpBase + kGpAcCount, 1u, 4);
    g_mem.Write(kGpBase + kGpActivePlayer, 0u, 4);
    g_mem.Write(kGpBase + kGpMapHeaderPtr, 0u, 4);

    // AC object at 0x002C2B00 with 1 bone at kAcBoneBase.
    g_mem.Write(kAcObjAddr + 0x04u, 1u, 2);
    g_mem.Write(kAcObjAddr + 0xA0u, kAcBoneBase, 4);
    WriteVec3(kAcObjAddr + 0x10u, ac_x, 0.0f, 0.0f);
    WriteIdentityMat4(kAcBoneBase + 0x40u, ac_x, 0.0f, 0.0f);

    // AC part 0 at 0x002CE400 with 1 bone at kAcPartBoneBase.
    g_mem.Write(kAcPart0Addr + 0x04u, 1u, 2);
    g_mem.Write(kAcPart0Addr + 0xA0u, kAcPartBoneBase, 4);
    WriteIdentityMat4(kAcPartBoneBase + 0x40u, part_x, 0.0f, 0.0f);
}

void RunMissionFrame(bool active_high_fps, int steps, float t, float next_cam_tx, float next_ac_x, float next_part_x) {
    g_high_fps_active = active_high_fps;
    g_next_steps = steps;
    g_picture_time = t;

    // 1. VsyncSwap (0x00108458)
    {
        auto c = MakeCtx(kRaMissionVsync);
        g_overrides.at(0x0010A8B8u)(c);
    }

    // 2. Game copies 0x002B5C00 -> 0x002B5D80 (0x0010846C)
    CopyMat4(kRenderViewProjAddr, kViewProjMatrixAddr);

    // 3. Terrain/AC/enemy build (0x00108494) + immediate kick if pointer != 0 (0x001084A8)
    {
        auto c = MakeCtx(kRaMissionTerrainBuild);
        g_overrides.at(0x0012CA78u)(c);
        const u32 chain = u32(g_mem.Read(kGpBase + kGpVif1TerrainPtr, 4));
        if (chain != 0u) {
            c.r[4] = chain;
            F_0010E1B0(c);
        }
    }

    // 4. Simulation step (runs only when gp + kGpFreezeCounter == 0)
    if (g_mem.Read(kGpBase + kGpFreezeCounter, 4) == 0u) {
        SetupAcAndCamera(next_cam_tx, next_ac_x, next_part_x);
    }

    // 5. SceneRender (0x00108B04)
    {
        auto c = MakeCtx(kRaMissionSceneRender);
        c.r[4] = (g_mem.Read(kGpBase + kGpFreezeCounter, 4) == 0u) ? 1u : 0u;
        g_overrides.at(0x0012B600u)(c);
    }
}

void TestSubtitleDispatchesThroughOverrides() {
    g_msg_box_override_calls = 0;
    g_msg_text_override_calls = 0;
    g_overrides[0x00199098u] = MockMsgBoxOverride;
    g_overrides[0x00198D80u] = MockMsgTextOverride;

    // Put mission loop into a non-step picture (steps = 0).
    SetupAcAndCamera(0.0f, 0.0f, 0.0f);
    RunMissionFrame(true, 0, 0.5f, 0.0f, 0.0f, 0.0f);
    Check(ac2::HighFpsShouldSkipStep(), "non-step frame sets HighFpsShouldSkipStep()");

    // Configure an active MESSAGE box in state 2 (box + text visible).
    g_mem.Write(kMsgHideFlagAddr, 0u, 1);
    g_mem.Write(kMessageShowFlagAddr, 1u, 1);
    g_mem.Write(kMessageBoxBase + 0xF8u, 2u, 2);   // state = 2
    g_mem.Write(kMessageBoxBase + 0xFCu, 42u, 4);  // counter = 42

    g_dispatches.clear();
    g_msg_render_orig_calls = 0;
    {
        auto c = MakeCtx(kRaMissionMsgRender);
        g_overrides.at(0x00199AF8u)(c);
    }

    Check(g_msg_render_orig_calls == 0, "non-step MsgRender does not advance F_00199AF8 state");
    Check(g_mem.Read(kMessageBoxBase + 0xFCu, 4) == 42u, "non-step MsgRender preserves subtitle counter");
    Check(g_msg_box_override_calls == 1, "non-step state 2 invokes MsgBoxDraw override (0x00199098)");
    Check(g_msg_text_override_calls == 1, "non-step state 2 invokes MsgTextDraw override (0x00198D80)");
    Check(g_dispatches.size() == 2, "state 2 dispatches exactly 2 lifted::Call targets");
    if (g_dispatches.size() == 2) {
        Check(g_dispatches[0].target == 0x00199098u && g_dispatches[0].a0 == 0x3E7u,
              "state 2 box call passes a0 = 0x3E7");
        Check(g_dispatches[1].target == 0x00198D80u && g_dispatches[1].a0 == 0xAAu && g_dispatches[1].a1 == 0xA7u &&
                  g_dispatches[1].a2 == kMessageBoxBase && g_dispatches[1].a3 == 42u,
              "state 2 text call passes (0xAA, 0xA7, 0x003E8C80, counter)");
    }

    // Also verify state 1 (opening) and state 3 (closing) dispatch MsgBoxDraw through overrides.
    g_mem.Write(kMessageBoxBase + 0xF8u, 1u, 2);
    g_mem.Write(kMessageBoxBase + 0xFCu, 7u, 4);
    g_dispatches.clear();
    {
        auto c = MakeCtx(kRaMissionMsgRender);
        g_overrides.at(0x00199AF8u)(c);
    }
    Check(g_msg_box_override_calls == 2 && g_msg_text_override_calls == 1,
          "state 1 dispatches only MsgBoxDraw override");
    Check(g_dispatches.size() == 1 && g_dispatches[0].target == 0x00199098u && g_dispatches[0].a0 == 7u,
          "state 1 passes current counter to MsgBoxDraw");

    g_mem.Write(kMessageBoxBase + 0xF8u, 3u, 2);
    g_mem.Write(kMessageBoxBase + 0xFCu, 11u, 4);
    g_dispatches.clear();
    {
        auto c = MakeCtx(kRaMissionMsgRender);
        g_overrides.at(0x00199AF8u)(c);
    }
    Check(g_msg_box_override_calls == 3 && g_msg_text_override_calls == 1,
          "state 3 dispatches only MsgBoxDraw override");
    Check(g_dispatches.size() == 1 && g_dispatches[0].target == 0x00199098u && g_dispatches[0].a0 == 11u,
          "state 3 passes current counter to MsgBoxDraw");

    // Leave mission to clean up state for the next test.
    auto leave_ctx = MakeCtx(0x00101234u);
    g_overrides.at(0x0010A8B8u)(leave_ctx);
}

void TestMissionTimerOnlyTicksOnSteps() {
    SetupAcAndCamera(0.0f, 0.0f, 0.0f);
    RunMissionFrame(true, 0, 0.5f, 0.0f, 0.0f, 0.0f);
    Check(ac2::HighFpsShouldSkipStep(), "timer test: non-step frame");

    g_mem.Write(kGpBase + kGpMissionTimer, 3600u, 4);
    g_hud_render_calls = 0;
    {
        auto c = MakeCtx(kRaMissionHudRender);
        g_overrides.at(0x00115078u)(c);
    }
    Check(g_hud_render_calls == 1, "non-step HUD render still draws");
    Check(g_mem.Read(kGpBase + kGpMissionTimer, 4) == 3600u, "non-step HUD render does not tick mission timer");

    auto leave_ctx = MakeCtx(0x00101234u);
    g_overrides.at(0x0010A8B8u)(leave_ctx);
}

void TestAcAndPartBonesInterpolatedBeforeVif1Kick() {
    g_terrain_build_calls = 0;
    g_vif1_kick_calls = 0;
    g_scene_render_calls = 0;

    // Seed initial canonical state at step 0: cam = 0, ac = 0, part = 0.
    SetupAcAndCamera(0.0f, 0.0f, 0.0f);

    // Step 1: advance canonical state to cam = -10, ac = 10, part = 20 (t = 1.0, first step has no prev yet).
    RunMissionFrame(true, 1, 1.0f, -10.0f, 10.0f, 20.0f);
    Check(g_terrain_build_calls == 1, "step 1 runs deferred F_0012CA78 once");
    Check(g_vif1_kick_calls == 1 && g_last_kicked_ptr == kTerrainChainSentinel, "step 1 kicks VIF1 once");
    CheckNear(g_ac_bone00_x_at_vif1_kick, 10.0f, 1e-3f, "step 1 AC bone+0x00 matches step 1 pose");
    CheckNear(g_rvp_tx_at_terrain_build, -10.0f, 1e-3f, "step 1 0x002B5D80 aligned with 0x002B5C00");

    // Step 2 (STEP picture at t = 0.25): normal motion (+2.0 units/step -> cam -12, ac 12, part 22).
    // Before our fix, F_0012CA78 ran BEFORE step 2 and copied stale 10.0 into bone+0x00 while camera was at -10.5!
    RunMissionFrame(true, 1, 0.25f, -12.0f, 12.0f, 22.0f);
    Check(g_terrain_build_calls == 2, "step 2 runs deferred F_0012CA78 once");
    Check(g_vif1_kick_calls == 2, "step 2 kicks VIF1 once");
    CheckNear(g_ac_bone_x_at_terrain_build, 10.5f, 1e-3f, "step 2 F_0012CA78 sees interpolated AC bone+0x40 (t=0.25)");
    CheckNear(g_part_bone_x_at_terrain_build, 20.5f, 1e-3f, "step 2 F_0012CA78 sees interpolated AC part bone+0x40");
    CheckNear(g_ac_pos_x_at_terrain_build, 10.5f, 1e-3f, "step 2 F_0012CA78 sees interpolated AC pos+0x10");
    CheckNear(g_rvp_tx_at_terrain_build, -10.5f, 1e-3f, "step 2 F_0012CA78 sees interpolated camera 0x002B5D80");
    CheckNear(g_ac_bone00_x_at_vif1_kick, 10.5f, 1e-3f, "step 2 VIF1 kick renders interpolated AC bone+0x00 (t=0.25)");
    CheckNear(g_part_bone00_x_at_vif1_kick, 20.5f, 1e-3f, "step 2 VIF1 kick renders interpolated AC part bone+0x00");
    // Canonical RAM must be restored right after SceneRender!
    CheckNear(ReadFloat(kAcBoneBase + 0x40u + 0x30u), 12.0f, 1e-3f, "step 2 restores canonical AC bone+0x40");
    CheckNear(ReadFloat(kAcPartBoneBase + 0x40u + 0x30u), 22.0f, 1e-3f, "step 2 restores canonical AC part bone+0x40");
    CheckNear(ReadFloat(kAcObjAddr + 0x10u), 12.0f, 1e-3f, "step 2 restores canonical AC pos+0x10");

    // Frame 3 (NON-STEP picture at t = 0.75): canonical stays at 12 (prev=10, curr=12).
    // Before our fix, F_0012CA78 ran before PlaceSceneBetween and snapped AC bone+0x00 to 12.0 while camera was -11.5!
    RunMissionFrame(true, 0, 0.75f, -999.0f, 999.0f, 999.0f);
    Check(g_terrain_build_calls == 3, "non-step frame runs deferred F_0012CA78 once");
    Check(g_vif1_kick_calls == 3, "non-step frame kicks VIF1 once");
    Check(g_scene_render_calls == 3, "SceneRender ran once per frame");
    CheckNear(g_ac_bone00_x_at_vif1_kick, 11.5f, 1e-3f, "non-step VIF1 kick renders interpolated AC bone+0x00 (t=0.75)");
    CheckNear(g_part_bone00_x_at_vif1_kick, 21.5f, 1e-3f, "non-step VIF1 kick renders interpolated part bone+0x00");
    CheckNear(g_ac_pos_x_at_terrain_build, 11.5f, 1e-3f, "non-step F_0012CA78 sees interpolated AC pos+0x10");
    CheckNear(g_rvp_tx_at_terrain_build, -11.5f, 1e-3f, "non-step F_0012CA78 sees interpolated camera 0x002B5D80");
    // Canonical RAM must still be intact after non-step frame!
    CheckNear(ReadFloat(kAcBoneBase + 0x40u + 0x30u), 12.0f, 1e-3f, "non-step restores canonical AC bone+0x40");
    CheckNear(ReadFloat(kAcObjAddr + 0x10u), 12.0f, 1e-3f, "non-step restores canonical AC pos+0x10");

    // Leave mission cleanly.
    auto leave_ctx = MakeCtx(0x00101234u);
    g_overrides.at(0x0010A8B8u)(leave_ctx);
}

void TestBoosterFlameMatrixInterpolatedAndRestored() {
    g_enable_booster_probe = true;
    g_enable_lockon_probe = false;

    auto setup_boosters = [](float cam_tx, float ac_x, float sx0, float sz0, float yaw0, float sz1, float rot2,
                             float scale2) {
        SetupAcAndCamera(cam_tx, ac_x, ac_x);

        // 3 active entries in kParticleListAddr (0x003C1780):
        //   0: AC main booster flame (flags=0x81, mat_ptr=kBoosterMat0Addr)
        //   1: AC booster flame igniting from zero scale (flags=0x81, mat_ptr=kBoosterMat1Addr)
        //   2: Non-0x80 rotating/scaling particle (flags=0x01)
        g_mem.Write(kGpBase + kGpParticleCount, 3u, 4);
        g_mem.Write(kParticleListAddr + 0x0u, kParticle0Addr, 4);
        g_mem.Write(kParticleListAddr + 0x4u, kParticle1Addr, 4);
        g_mem.Write(kParticleListAddr + 0x8u, kParticle2Addr, 4);

        g_mem.Write(kParticle0Addr + 0x00u, 10u, 2);
        g_mem.Write(kParticle0Addr + 0x0Cu, 0x81u, 1);
        g_mem.Write(kParticle0Addr + 0x20u, kBoosterMat0Addr, 4);
        WriteScaledMat4(kBoosterMat0Addr, sx0, 2.0f, sz0, yaw0, ac_x, 1.0f, 0.0f);

        g_mem.Write(kParticle1Addr + 0x00u, 11u, 2);
        g_mem.Write(kParticle1Addr + 0x0Cu, 0x81u, 1);
        g_mem.Write(kParticle1Addr + 0x20u, kBoosterMat1Addr, 4);
        WriteScaledMat4(kBoosterMat1Addr, sz1 > 0.0f ? 1.0f : 0.0f, sz1 > 0.0f ? 1.0f : 0.0f, sz1, 0.0f, ac_x, 0.5f,
                        0.0f);

        g_mem.Write(kParticle2Addr + 0x00u, 12u, 2);
        g_mem.Write(kParticle2Addr + 0x0Cu, 0x01u, 1);
        WriteVec3(kParticle2Addr + 0x80u, ac_x, 0.0f, 0.0f);
        WriteVec3(kParticle2Addr + 0x90u, rot2, 0.0f, 0.0f);
        WriteVec3(kParticle2Addr + 0xA0u, scale2, 1.0f, 1.0f);
    };

    auto run_step = [&](bool step, float t, float cam_tx, float ac_x, float sx0, float sz0, float yaw0, float sz1,
                        float rot2, float scale2) {
        g_high_fps_active = true;
        g_next_steps = step ? 1 : 0;
        g_picture_time = t;
        {
            auto c = MakeCtx(kRaMissionVsync);
            g_overrides.at(0x0010A8B8u)(c);
        }
        CopyMat4(kRenderViewProjAddr, kViewProjMatrixAddr);
        {
            auto c = MakeCtx(kRaMissionTerrainBuild);
            g_overrides.at(0x0012CA78u)(c);
        }
        if (g_mem.Read(kGpBase + kGpFreezeCounter, 4) == 0u) {
            setup_boosters(cam_tx, ac_x, sx0, sz0, yaw0, sz1, rot2, scale2);
        }
        {
            auto c = MakeCtx(kRaMissionSceneRender);
            c.r[4] = (g_mem.Read(kGpBase + kGpFreezeCounter, 4) == 0u) ? 1u : 0u;
            g_overrides.at(0x0012B600u)(c);
        }
    };

    // Step 1: booster0 active at x=10 (scale x=1, z=4), booster1 off (scale 0) at x=10, particle2 rot=3.0 rad.
    setup_boosters(0.0f, 0.0f, 1.0f, 4.0f, 0.0f, 0.0f, 3.0f, 1.0f);
    run_step(true, 1.0f, -10.0f, 10.0f, 1.0f, 4.0f, 0.0f, 0.0f, 3.0f, 1.0f);

    // Step 2 (t=0.25): AC moves to x=12, booster0 scales to (2, 8) and turns 0.4 rad,
    // booster1 ignites from 0 -> 4, particle2 wraps from +3.0 -> -3.0 (+0.283 rad across pi).
    run_step(true, 0.25f, -12.0f, 12.0f, 2.0f, 8.0f, 0.4f, 4.0f, -3.0f, 5.0f);
    CheckNear(g_booster0_tx_at_render, 10.5f, 1e-3f, "step 2 booster0 translation interpolated (t=0.25)");
    CheckNear(g_booster0_sx_at_render, 1.25f, 1e-3f, "step 2 booster0 X scale interpolated (t=0.25)");
    CheckNear(g_booster0_sz_at_render, 5.0f, 1e-3f, "step 2 booster0 Z scale interpolated (t=0.25)");
    CheckNear(g_booster1_tx_at_render, 10.5f, 1e-3f, "step 2 igniting booster1 translation interpolated (t=0.25)");
    CheckNear(g_booster1_sz_at_render, 1.0f, 1e-3f, "step 2 igniting booster1 Z scale interpolated from 0 (t=0.25)");
    CheckNear(g_part2_scale_x_at_render, 2.0f, 1e-3f, "step 2 particle2 scale interpolated (t=0.25)");
    Check(g_part2_rot_x_at_render > 3.0f && g_part2_rot_x_at_render < 3.15f,
          "step 2 particle2 angle wraps shortest path across pi");
    // Canonical RAM must be restored right after SceneRender.
    CheckNear(ReadFloat(kBoosterMat0Addr + 0x30u), 12.0f, 1e-3f, "step 2 restores canonical booster0 tx");
    CheckNear(RowLen3(kBoosterMat0Addr, 2), 8.0f, 1e-3f, "step 2 restores canonical booster0 sz");
    CheckNear(ReadFloat(kParticle2Addr + 0xA0u), 5.0f, 1e-3f, "step 2 restores canonical particle2 scale");

    // Frame 3 (non-step, t=0.75): smoothly continues to 75% between step 1 and step 2.
    run_step(false, 0.75f, -999.0f, 999.0f, 99.0f, 99.0f, 0.0f, 99.0f, 0.0f, 99.0f);
    CheckNear(g_booster0_tx_at_render, 11.5f, 1e-3f, "non-step booster0 translation interpolated (t=0.75)");
    CheckNear(g_booster0_sx_at_render, 1.75f, 1e-3f, "non-step booster0 X scale interpolated (t=0.75)");
    CheckNear(g_booster0_sz_at_render, 7.0f, 1e-3f, "non-step booster0 Z scale interpolated (t=0.75)");
    CheckNear(g_booster1_tx_at_render, 11.5f, 1e-3f, "non-step igniting booster1 translation interpolated (t=0.75)");
    CheckNear(g_booster1_sz_at_render, 3.0f, 1e-3f, "non-step igniting booster1 Z scale interpolated (t=0.75)");
    CheckNear(ReadFloat(kBoosterMat0Addr + 0x30u), 12.0f, 1e-3f, "non-step restores canonical booster0 tx");

    g_enable_booster_probe = false;
    g_mem.Write(kGpBase + kGpParticleCount, 0u, 4);
    auto leave_ctx = MakeCtx(0x00101234u);
    g_overrides.at(0x0010A8B8u)(leave_ctx);
}

void TestLockOnBoxAndReticleSmoothAtHighFps() {
    g_enable_booster_probe = false;
    g_enable_lockon_probe = true;
    g_lock_reticle_draw_calls = 0;

    // Viewport-like projection: sx = (x + 2048) * 16, sy = (y + 2048) * 16, sz = (z + 100) * 16, w = 1.
    auto setup_lockon_step = [](float cam_tx, float ac_x, float pitch, float yaw, float aim_yaw, float target_x,
                                bool init_smooth) {
        WriteIdentityMat4(kProjMatrixAddr, 2048.0f, 2048.0f, 100.0f);
        WriteIdentityMat4(kViewMatrixAddr, cam_tx, 0.0f, 0.0f);
        WriteIdentityMat4(kInvViewRotAddr, 0.0f, 0.0f, 0.0f);
        WriteIdentityMat4(kViewProjMatrixAddr, cam_tx + 2048.0f, 2048.0f, 100.0f);

        g_mem.Write(kGpBase + kGpAcCount, 1u, 4);
        g_mem.Write(kGpBase + kGpActivePlayer, 0u, 4);
        g_mem.Write(kGpBase + kGpMapHeaderPtr, 0u, 4);
        g_mem.Write(kGpBase + kGpParticleCount, 0u, 4);

        WriteVec3(kAcArrayBase + 0x50u, ac_x, 0.0f, 0.0f);
        WriteFloat(kAcArrayBase + 0x30u, pitch);
        WriteFloat(kAcArrayBase + 0x64u, yaw);
        WriteFloat(kAcArrayBase + 0x108u, aim_yaw);
        WriteFloat(kAcArrayBase + 0x10Cu, 0.0f);
        WriteFloat(kAcArrayBase + 0x110u, yaw);
        WriteFloat(kAcArrayBase + 0x114u, pitch);
        WriteVec3(kAcArrayBase + 0x120u, ac_x, 2.0f, 0.0f);

        const u32 slot0 = kAcArrayBase + 0x130u;
        g_mem.Write(slot0 + 0x00u, 0x00324D80u, 4);  // active target pointer
        g_mem.Write(slot0 + 0x0Eu, 0x000Eu, 2);      // visible lock flags
        WriteVec3(slot0 + 0x30u, target_x, 0.0f, 0.0f);
        WriteFloat(slot0 + 0x3Cu, 1.0f);
        WriteFloat(slot0 + 0x40u, 0.0f);
        WriteFloat(slot0 + 0x44u, 0.0f);
        if (init_smooth) {
            // Fresh lock starts at screen center (0x8000 = 2048 * 16).
            g_mem.Write(slot0 + 0x70u, 0x8000u, 4);
            g_mem.Write(slot0 + 0x74u, 0x8000u, 4);
        }
    };

    auto run_lock_frame = [&](bool step, float t, float cam_tx, float ac_x, float pitch, float yaw, float aim_yaw,
                              float target_x, bool init_smooth) {
        g_high_fps_active = true;
        g_next_steps = step ? 1 : 0;
        g_picture_time = t;
        {
            auto c = MakeCtx(kRaMissionVsync);
            g_overrides.at(0x0010A8B8u)(c);
        }
        CopyMat4(kRenderViewProjAddr, kViewProjMatrixAddr);
        {
            auto c = MakeCtx(kRaMissionTerrainBuild);
            g_overrides.at(0x0012CA78u)(c);
        }
        if (g_mem.Read(kGpBase + kGpFreezeCounter, 4) == 0u) {
            setup_lockon_step(cam_tx, ac_x, pitch, yaw, aim_yaw, target_x, init_smooth);
        }
        {
            auto c = MakeCtx(kRaMissionSceneRender);
            c.r[4] = (g_mem.Read(kGpBase + kGpFreezeCounter, 4) == 0u) ? 1u : 0u;
            g_overrides.at(0x0012B600u)(c);
        }
    };

    const u32 slot0 = kAcArrayBase + 0x130u;

    // Step 1 (first lock): target at world x=80 -> canonical screen X = (2048 + 80) * 16 = 0x8500.
    // Starting from 0x8000, canonical 60 Hz step moves 1/4 of 0x500 = +0x140 -> 0x8140.
    setup_lockon_step(0.0f, 10.0f, 0.2f, 3.0f, 3.0f, 80.0f, true);
    run_lock_frame(true, 1.0f, 0.0f, 10.0f, 0.2f, 3.0f, 3.0f, 80.0f, true);
    Check(g_freeze_at_lock_reticle_draw == 1u, "step 1 holds freeze=1 inside F_00159080");
    Check(s32(g_mem.Read(slot0 + 0x70u, 4)) == 0x8140, "step 1 advances canonical slot+0x70 to 0x8140");
    Check(g_lock_reticle_drawn_x == 0x8140, "step 1 draws reticle at canonical 0x8140 (t=1.0)");

    // Step 2 (t=0.25): AC moves 10 -> 12, pitch 0.2 -> 0.6, yaw wraps +3.0 -> -3.0 (+0.283 rad across pi),
    // target moves x=80 -> x=84 -> canonical screen X = 0x8540.
    // Canonical 60 Hz smooth: 0x8140 + ((0x8540 - 0x8140) >> 2) = 0x8140 + 0x100 = 0x8240!
    // At t=0.25, drawn X should be lerp(0x8140, 0x8240, 0.25) = 0x8180!
    run_lock_frame(true, 0.25f, -2.0f, 12.0f, 0.6f, -3.0f, -3.0f, 86.0f, false);
    CheckNear(g_ac_struct_pos_x_at_render, 10.5f, 1e-3f, "step 2 interpolates AC pos+0x50 for FCS box (t=0.25)");
    CheckNear(g_ac_pitch_at_render, 0.3f, 1e-3f, "step 2 interpolates AC pitch+0x30 for FCS box (t=0.25)");
    Check(g_ac_yaw_at_render > 3.0f && g_ac_yaw_at_render < 3.15f,
          "step 2 interpolates AC yaw+0x64 across pi seam for FCS box");
    Check(g_fcs_aim_yaw_at_render > 3.0f && g_fcs_aim_yaw_at_render < 3.15f,
          "step 2 interpolates FCS aim yaw+0x108 across pi seam");
    CheckNear(g_slot0_pos_x_at_render, 81.5f, 1e-3f, "step 2 interpolates lock slot+0x30 target pos (t=0.25)");
    Check(s32(g_mem.Read(slot0 + 0x70u, 4)) == 0x8240,
          "step 2 advances canonical slot+0x70 on canonical projection (0x8240)");
    Check(g_lock_reticle_drawn_x == 0x8180, "step 2 draws reticle smoothly at 0x8180 (t=0.25)");
    // Canonical AC & lock slot fields restored after SceneRender.
    CheckNear(ReadFloat(kAcArrayBase + 0x50u), 12.0f, 1e-3f, "step 2 restores canonical AC pos+0x50");
    CheckNear(ReadFloat(kAcArrayBase + 0x64u), -3.0f, 1e-3f, "step 2 restores canonical AC yaw+0x64");
    CheckNear(ReadFloat(slot0 + 0x30u), 86.0f, 1e-3f, "step 2 restores canonical slot0 pos+0x30");

    // Non-step frame 3 (t=0.50): MUST NOT snap to raw 0x8540 and MUST NOT mutate canonical slot+0x70!
    // Drawn X should be lerp(0x8140, 0x8240, 0.50) = 0x81C0!
    run_lock_frame(false, 0.50f, -999.0f, 999.0f, 0.0f, 0.0f, 0.0f, 999.0f, false);
    Check(s32(g_mem.Read(slot0 + 0x70u, 4)) == 0x8240, "non-step frame preserves canonical slot+0x70 (0x8240)");
    Check(g_lock_reticle_drawn_x == 0x81C0, "non-step frame draws reticle smoothly at 0x81C0 (t=0.50), no raw snap");

    // Non-step frame 4 (t=0.75): drawn X should be lerp(0x8140, 0x8240, 0.75) = 0x8200!
    run_lock_frame(false, 0.75f, -999.0f, 999.0f, 0.0f, 0.0f, 0.0f, 999.0f, false);
    Check(s32(g_mem.Read(slot0 + 0x70u, 4)) == 0x8240, "second non-step frame preserves canonical slot+0x70");
    Check(g_lock_reticle_drawn_x == 0x8200, "second non-step frame draws reticle smoothly at 0x8200 (t=0.75)");
    Check(g_lock_reticle_drawn_y == 0x8000, "lock reticle drawn Y stays centered at 0x8000");
    Check(g_lock_reticle_draw_calls == 4, "lock reticle drew once per rendered frame (4 calls)");
    CheckNear(g_ac_struct_pos_x_at_render, 11.5f, 1e-3f, "non-step interpolates AC pos+0x50 (t=0.75)");
    CheckNear(g_ac_pitch_at_render, 0.5f, 1e-3f, "non-step interpolates AC pitch+0x30 (t=0.75)");
    CheckNear(ReadFloat(kAcArrayBase + 0x50u), 12.0f, 1e-3f, "non-step restores canonical AC pos+0x50");

    g_enable_lockon_probe = false;
    auto leave_ctx = MakeCtx(0x00101234u);
    g_overrides.at(0x0010A8B8u)(leave_ctx);
}

void TestWeatherOverlayNoFlickerAndSmoothScrollAtHighFps() {
    g_enable_booster_probe = false;
    g_enable_lockon_probe = false;
    g_overrides[kAddrStage30Weather] = MockStage30Weather;
    g_overrides[kAddrStage31Weather] = MockStage31Weather;
    g_overrides[kAddrStageVramScroll] = MockStageVramScroll;

    // Populate the stage hook table (0x003CA170) as in SLUS_200.14.
    g_mem.Write(kStageHookTableAddr + 6u * 4u, kAddrStageVramScroll, 4);
    g_mem.Write(kStageHookTableAddr + 30u * 4u, kAddrStage30Weather, 4);
    g_mem.Write(kStageHookTableAddr + 31u * 4u, kAddrStage31Weather, 4);

    auto run_weather_frame = [&](bool active_high_fps, int steps, float t, u32 stage_id) {
        g_mem.Write(kGpBase + kGpStageId, stage_id, 4);
        g_high_fps_active = active_high_fps;
        g_next_steps = steps;
        g_picture_time = t;
        {
            auto c = MakeCtx(kRaMissionVsync);
            g_overrides.at(0x0010A8B8u)(c);
        }
        CopyMat4(kRenderViewProjAddr, kViewProjMatrixAddr);
        {
            auto c = MakeCtx(kRaMissionTerrainBuild);
            g_overrides.at(0x0012CA78u)(c);
        }
        const bool s6 = (g_mem.Read(kGpBase + kGpFreezeCounter, 4) == 0u);
        {
            auto c = MakeCtx(kRaMissionSceneRender);
            c.r[4] = s6 ? 1u : 0u;
            g_overrides.at(0x0012B600u)(c);
        }
        // Mirror F_00108338: when $s6 != 0, invoke F_0015B198 (stage hook)
        // and then increment gp - 0x4E30 at 0x00108BB0.
        if (s6) {
            const u32 hook = u32(g_mem.Read(kStageHookTableAddr + stage_id * 4u, 4));
            if (hook != 0u) {
                auto c = MakeCtx(0x00108B14u);
                lifted::Call(c, hook);
            }
            const u32 ctr = u32(g_mem.Read(kGpBase + kGpStageFxCounter, 4));
            g_mem.Write(kGpBase + kGpStageFxCounter, ctr + 1u, 4);
        }
    };

    SetupAcAndCamera(0.0f, 0.0f, 0.0f);
    g_mem.Write(kGpBase + kGpFreezeCounter, 0u, 4);
    g_mem.Write(kGpBase + kGpStageFxCounter, 100u, 4);

    // Step 100 (first step, t=1.0) on Stage 31 (snow):
    // Layer 1: u_off = (100*12)%640 = 560, v_off = (100*6)%224 = 152.
    // Layer 2: u_off = (100*6)%640 = 600, v_off = (100*3)%224 = 76.
    g_weather_quads.clear();
    run_weather_frame(true, 1, 1.0f, 31u);
    Check(g_weather_quads.size() == 2, "stage 31 step 100 draws both snow layers");
    if (g_weather_quads.size() == 2) {
        Check(g_weather_quads[0].x0 == ((0x6C0u - 560u) << 4) && g_weather_quads[0].y0 == ((0x6B0u + 152u) << 4),
              "step 100 snow layer 1 matches exact integer step 100");
        Check(g_weather_quads[1].x0 == ((0x6C0u - 600u) << 4) && g_weather_quads[1].y0 == ((0x6B0u + 76u) << 4),
              "step 100 snow layer 2 matches exact integer step 100");
    }
    Check(g_mem.Read(kGpBase + kGpStageFxCounter, 4) == 101u, "step 100 advances stage counter to 101");

    // Step 101 (t=0.25): prev=100, curr=101 -> continuous step 100.25!
    // Layer 1: u_gs = 560*16 + 0.25*12*16 = 8960 + 48 = 9008, v_gs = 152*16 + 24 = 2456.
    // Layer 2: u_gs = 600*16 + 0.25*6*16 = 9600 + 24 = 9624, v_gs = 76*16 + 12 = 1228.
    g_weather_quads.clear();
    run_weather_frame(true, 1, 0.25f, 31u);
    Check(g_weather_quads.size() == 2, "stage 31 step 101 draws both snow layers");
    if (g_weather_quads.size() == 2) {
        Check(g_weather_quads[0].x0 == ((0x6C0u << 4) - 9008u) && g_weather_quads[0].y0 == ((0x6B0u << 4) + 2456u),
              "step 101 (t=0.25) snow layer 1 scrolls smoothly to 100.25");
        Check(g_weather_quads[0].x1 - g_weather_quads[0].x0 == (0x500u << 4) &&
                  g_weather_quads[0].y1 - g_weather_quads[0].y0 == (0x1C0u << 4),
              "step 101 snow layer 1 preserves 1280x448 quad size");
        Check(g_weather_quads[1].x0 == ((0x6C0u << 4) - 9624u) && g_weather_quads[1].y0 == ((0x6B0u << 4) + 1228u),
              "step 101 (t=0.25) snow layer 2 scrolls smoothly to 100.25");
    }
    // Note: gp - 0x4E30 is now 102 (already incremented after step 101)!
    Check(g_mem.Read(kGpBase + kGpStageFxCounter, 4) == 102u, "step 101 advances stage counter to 102");

    // Non-step frame (t=0.75): MUST still draw both snow layers (no flicker!),
    // AND interpolate at 100.75 (not jumping ahead to 102!).
    // Layer 1: u_gs = 560*16 + 0.75*12*16 = 8960 + 144 = 9104, v_gs = 152*16 + 72 = 2504.
    // Layer 2: u_gs = 600*16 + 0.75*6*16 = 9600 + 72 = 9672, v_gs = 76*16 + 36 = 1252.
    g_weather_quads.clear();
    run_weather_frame(true, 0, 0.75f, 31u);
    Check(g_weather_quads.size() == 2, "stage 31 non-step frame draws both snow layers (no flicker)");
    if (g_weather_quads.size() == 2) {
        Check(g_weather_quads[0].x0 == ((0x6C0u << 4) - 9104u) && g_weather_quads[0].y0 == ((0x6B0u << 4) + 2504u),
              "non-step (t=0.75) snow layer 1 scrolls smoothly to 100.75 without +1 jump");
        Check(g_weather_quads[1].x0 == ((0x6C0u << 4) - 9672u) && g_weather_quads[1].y0 == ((0x6B0u << 4) + 1252u),
              "non-step (t=0.75) snow layer 2 scrolls smoothly to 100.75 without +1 jump");
    }
    Check(g_mem.Read(kGpBase + kGpStageFxCounter, 4) == 102u, "non-step frame preserves stage counter at 102");

    // Stage 30 (sandstorm/blizzard) non-step frame (t=0.50): also draws both layers smoothly!
    // prev=100, curr=101 -> 100.50:
    // Layer 1: (100*64)%640 = 0, + 0.5*64*16 = 512; (100*2)%224 = 200, + 0.5*2*16 = 3216.
    // Layer 2: (100*32)%640 = 0, + 0.5*32*16 = 256; (100*1)%224 = 100, + 0.5*1*16 = 1608.
    g_weather_quads.clear();
    run_weather_frame(true, 0, 0.50f, 30u);
    Check(g_weather_quads.size() == 2, "stage 30 non-step frame draws both weather layers");
    if (g_weather_quads.size() == 2) {
        Check(g_weather_quads[0].x0 == ((0x6C0u << 4) - 512u) && g_weather_quads[0].y0 == ((0x6B0u << 4) + 3216u),
              "stage 30 non-step (t=0.50) layer 1 scrolls smoothly");
        Check(g_weather_quads[1].x0 == ((0x6C0u << 4) - 256u) && g_weather_quads[1].y0 == ((0x6B0u << 4) + 1608u),
              "stage 30 non-step (t=0.50) layer 2 scrolls smoothly");
    }

    // Non-weather VRAM-scrolling stage (stage 6) MUST NOT run on non-step frames!
    g_vram_scroll_calls = 0;
    run_weather_frame(true, 0, 0.50f, 6u);
    Check(g_vram_scroll_calls == 0, "VRAM-scrolling stage hook stays 60 Hz (skipped on non-step frame)");

    // Genuine freeze frame (set during a step, so freeze counter != 0 entering
    // the next non-step frame) skips weather overlay just like 60 FPS.
    run_weather_frame(true, 1, 1.0f, 31u);
    g_mem.Write(kGpBase + kGpFreezeCounter, 2u, 4);
    g_weather_quads.clear();
    run_weather_frame(true, 0, 0.50f, 31u);
    Check(g_weather_quads.empty(), "genuine freeze-frame skips non-step weather overlay");
    run_weather_frame(true, 1, 1.0f, 31u);
    g_mem.Write(kGpBase + kGpFreezeCounter, 0u, 4);

    // Unrelated F_0010C950 caller (e.g. pause screen backdrop) is never rewritten.
    g_weather_quads.clear();
    g_mem.Write(kWeatherXyzScratchAddr + 0x00u, 0x6C00u, 4);
    g_mem.Write(kWeatherXyzScratchAddr + 0x04u, 0x7900u, 4);
    g_mem.Write(kWeatherXyzScratchAddr + 0x10u, 0x9400u, 4);
    g_mem.Write(kWeatherXyzScratchAddr + 0x14u, 0x8700u, 4);
    {
        auto c = MakeCtx(kRaPauseBackdrop);
        c.r[5] = kWeatherXyzScratchAddr;
        g_overrides.at(kAddrWeatherSprite)(c);
    }
    Check(g_weather_quads.size() == 1 && g_weather_quads[0].x0 == 0x6C00u && g_weather_quads[0].y0 == 0x7900u,
          "non-weather F_0010C950 caller (pause backdrop) is untouched");

    auto leave_ctx = MakeCtx(0x00101234u);
    g_overrides.at(0x0010A8B8u)(leave_ctx);
}

void TestF9MenuPausesSimulationAt60AndHighFps() {
    constexpr u32 kGameStateBase = 0x002B67D0u;
    constexpr u32 kFrameCounterOffset = 0x12Cu;

    // 1. 60 FPS mode: HighFpsActive() == false, HighFpsSteps() returns -1.
    ps2host::g_pc_menu_open = false;
    g_mem.Write(kGpBase + kGpFreezeCounter, 0u, 4);
    g_mem.Write(kGameStateBase + kFrameCounterOffset, 100u, 4);
    SetupAcAndCamera(0.0f, 10.0f, 10.0f);
    RunMissionFrame(false, -1, 1.0f, 0.0f, 15.0f, 15.0f);
    Check(!ac2::HighFpsShouldSkipStep(), "60 FPS unpaused frame runs simulation");
    Check(!ac2::HighFpsMenuPaused(), "60 FPS unpaused frame reports HighFpsMenuPaused() == false");
    CheckNear(ReadFloat(kAcObjAddr + 0x10u), 15.0f, 1e-4f, "60 FPS unpaused frame advances AC position");

    // Open F9 menu while at 60 FPS: simulation must pause, rendering must continue.
    ps2host::g_pc_menu_open = true;
    const int renders_before = g_scene_render_calls;
    const int steps_calls_before = ps2host::g_high_fps_steps_calls;
    RunMissionFrame(false, -1, 1.0f, 0.0f, 99.0f, 99.0f);
    Check(ac2::HighFpsShouldSkipStep(), "60 FPS F9 open sets HighFpsShouldSkipStep()");
    Check(ac2::HighFpsMenuPaused(), "60 FPS F9 open reports HighFpsMenuPaused() == true");
    Check(g_mem.Read(kGpBase + kGpFreezeCounter, 4) == 1u, "60 FPS F9 open holds freeze counter at 1");
    Check(ps2host::g_high_fps_steps_calls == steps_calls_before, "F9 pause does not advance HighFpsSteps");
    CheckNear(ReadFloat(kAcObjAddr + 0x10u), 15.0f, 1e-4f, "60 FPS F9 open keeps AC position frozen");
    Check(g_scene_render_calls == renders_before + 1, "60 FPS F9 open still renders scene for live preview");

    // Simulate frame counter bump during paused frame; next VsyncSwap restores it.
    g_mem.Write(kGameStateBase + kFrameCounterOffset, 101u, 4);
    RunMissionFrame(false, -1, 1.0f, 0.0f, 120.0f, 120.0f);
    Check(g_mem.Read(kGameStateBase + kFrameCounterOffset, 4) == 100u,
          "60 FPS F9 pause restores mission frame counter");
    CheckNear(ReadFloat(kAcObjAddr + 0x10u), 15.0f, 1e-4f, "second 60 FPS F9 paused frame stays frozen");

    // Close F9 menu: simulation resumes and freeze counter is restored.
    ps2host::g_pc_menu_open = false;
    RunMissionFrame(false, -1, 1.0f, 0.0f, 25.0f, 25.0f);
    Check(!ac2::HighFpsShouldSkipStep(), "60 FPS F9 close clears HighFpsShouldSkipStep()");
    Check(!ac2::HighFpsMenuPaused(), "60 FPS F9 close clears HighFpsMenuPaused()");
    Check(g_mem.Read(kGpBase + kGpFreezeCounter, 4) == 0u, "60 FPS F9 close restores freeze counter to 0");
    CheckNear(ReadFloat(kAcObjAddr + 0x10u), 25.0f, 1e-4f, "60 FPS F9 close resumes AC movement");

    // 2. High FPS mode: opening F9 freezes simulation AND keeps picture_t frozen (no drift).
    SetupAcAndCamera(0.0f, 10.0f, 10.0f);
    RunMissionFrame(true, 1, 1.0f, 0.0f, 10.0f, 10.0f);
    RunMissionFrame(true, 1, 1.0f, 0.0f, 20.0f, 20.0f);
    RunMissionFrame(true, 0, 0.25f, 0.0f, 99.0f, 99.0f);
    CheckNear(g_ac_bone_x_at_terrain_build, 12.5f, 1e-4f, "high-FPS non-step baseline renders at t=0.25 (x=12.5)");

    ps2host::g_pc_menu_open = true;
    const int hf_renders_before = g_scene_render_calls;
    const int hf_steps_before = ps2host::g_high_fps_steps_calls;
    // Even if ps2host::HighFpsPictureTime() reports 0.90 now, frozen picture_t must stay 0.25.
    RunMissionFrame(true, 1, 0.90f, 0.0f, 80.0f, 80.0f);
    Check(ac2::HighFpsMenuPaused(), "high-FPS F9 open reports HighFpsMenuPaused() == true");
    Check(ps2host::g_high_fps_steps_calls == hf_steps_before, "high-FPS F9 pause does not call HighFpsSteps");
    Check(g_scene_render_calls == hf_renders_before + 1, "high-FPS F9 pause keeps rendering scene");
    CheckNear(g_ac_bone_x_at_terrain_build, 12.5f, 1e-4f, "high-FPS F9 pause keeps interpolated pose frozen at t=0.25");
    CheckNear(ReadFloat(kAcObjAddr + 0x10u), 20.0f, 1e-4f, "high-FPS F9 pause keeps canonical AC position frozen");

    // Closing F9 resumes stepping normally.
    ps2host::g_pc_menu_open = false;
    RunMissionFrame(true, 1, 1.0f, 0.0f, 30.0f, 30.0f);
    Check(!ac2::HighFpsMenuPaused(), "high-FPS F9 close clears HighFpsMenuPaused()");
    CheckNear(ReadFloat(kAcObjAddr + 0x10u), 30.0f, 1e-4f, "high-FPS F9 close resumes simulation");

    auto leave_ctx = MakeCtx(0x00101234u);
    g_overrides.at(0x0010A8B8u)(leave_ctx);
}

// Taken after the wait starts, the interrupt leaves it spinning until the blank (#111).
void TestPendingInterruptTakenBeforeBlankWait() {
    auto c = MakeCtx(0x001001A4u);
    c.budget = 0;
    g_interrupt_taken = g_taken_before_wait = false;
    g_overrides.at(0x00281BA0u)(c);
    Check(g_taken_before_wait, "a pending interrupt is taken before the blank wait starts");
}

}  // namespace

int main() {
    ac2::RegisterCutsceneSkipOverrides();
    ac2::RegisterHighFpsOverrides();

    TestSubtitleDispatchesThroughOverrides();
    TestMissionTimerOnlyTicksOnSteps();
    TestAcAndPartBonesInterpolatedBeforeVif1Kick();
    TestBoosterFlameMatrixInterpolatedAndRestored();
    TestLockOnBoxAndReticleSmoothAtHighFps();
    TestWeatherOverlayNoFlickerAndSmoothScrollAtHighFps();
    TestF9MenuPausesSimulationAt60AndHighFps();
    TestPendingInterruptTakenBeforeBlankWait();

    if (g_failures > 0) {
        std::fprintf(stderr, "%d test(s) FAILED\n", g_failures);
        return 1;
    }
    std::printf("All high_fps tests passed.\n");
    return 0;
}
