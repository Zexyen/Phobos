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
constexpr u32 kGpFreezeCounter = 0xFFFFB214u;
constexpr u32 kGpVif1TerrainPtr = 0xFFFFB27Cu;
constexpr u32 kGpAcCount = 0xFFFFB2B4u;
constexpr u32 kGpActivePlayer = 0xFFFFB2B8u;
constexpr u32 kGpMapHeaderPtr = 0xFFFFB2F4u;

constexpr u32 kProjMatrixAddr = 0x002B5880u;
constexpr u32 kViewMatrixAddr = 0x002B5A00u;
constexpr u32 kInvViewRotAddr = 0x002B5A80u;
constexpr u32 kViewProjMatrixAddr = 0x002B5C00u;
constexpr u32 kRenderViewProjAddr = 0x002B5D80u;

constexpr u32 kGameStateBase = 0x002B67D0u;
constexpr u32 kMsgHideFlagAddr = kGameStateBase + 0x135u;
constexpr u32 kMessageShowFlagAddr = 0x003B8E83u;
constexpr u32 kMessageBoxBase = 0x003E8C80u;

constexpr u32 kAcObjAddr = 0x002C2B00u;
constexpr u32 kAcPart0Addr = 0x002CE400u;
constexpr u32 kAcBoneBase = 0x00500000u;
constexpr u32 kAcPartBoneBase = 0x00502000u;
constexpr u32 kTerrainChainSentinel = 0x00601000u;

constexpr u32 kRaMissionVsync = 0x00108458u;
constexpr u32 kRaMissionTerrainBuild = 0x00108494u;
constexpr u32 kRaMissionSceneRender = 0x00108B04u;
constexpr u32 kRaMissionMsgRender = 0x00108BA8u;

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

void MockMsgBoxOverride(lifted::Context&) { ++g_msg_box_override_calls; }
void MockMsgTextOverride(lifted::Context&) { ++g_msg_text_override_calls; }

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
InterruptWait::InterruptWait() = default;
InterruptWait::~InterruptWait() = default;
std::atomic<bool>& StopRequested() { return g_stop_requested; }
bool WindowClosed() { return false; }
bool PcMenuOpen() { return false; }
void KeepWindowAnswering() {}

void HighFpsConfigure(const HighFpsGame&) {}
bool HighFpsFrameSteps(u32, unsigned) { return true; }
void HighFpsStepped() {}
void HighFpsPicture() {}
int HighFpsSteps(unsigned, int) { return g_next_steps; }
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
void F_0010E1B0(lifted::Context& c) {
    ++g_vif1_kick_calls;
    g_last_kicked_ptr = u32(c.r[4]);
    g_ac_bone00_x_at_vif1_kick = ReadFloat(kAcBoneBase + 0x30u);
    g_part_bone00_x_at_vif1_kick = ReadFloat(kAcPartBoneBase + 0x30u);
}
void F_001102F8(lifted::Context&) {}
void F_00115078(lifted::Context&) {}
void F_0012B5D0(lifted::Context&) {}
void F_0012B600(lifted::Context&) { ++g_scene_render_calls; }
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

}  // namespace

int main() {
    ac2::RegisterCutsceneSkipOverrides();
    ac2::RegisterHighFpsOverrides();

    TestSubtitleDispatchesThroughOverrides();
    TestAcAndPartBonesInterpolatedBeforeVif1Kick();

    if (g_failures > 0) {
        std::fprintf(stderr, "%d test(s) FAILED\n", g_failures);
        return 1;
    }
    std::printf("All high_fps tests passed.\n");
    return 0;
}
