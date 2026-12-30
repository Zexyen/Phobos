/*
 * Armored Core 2: high frame rate and unlocked frame rate support.
 *
 * AC2's single-player mission / Arena / replay loop (F_00108338) steps at a
 * fixed 60 Hz (59.94 Hz NTSC) — one simulation step per VBlank (F_0010A8B8).
 * Above 60 FPS (120, 144, display refresh, or unlocked):
 *   - Non-step pictures skip all simulation updates (by temporarily holding
 *     AC2's own freeze-step counter gp+0xFFFFB214 = 1, skipping pad edge
 *     polling, SoundTick/BgmPoll, and gating fade/HUD/message timers) while
 *     running the full 3D + HUD render pipeline.
 *   - All high-FPS pictures defer the primary 3D VIF1 build (F_0012CA78 at
 *     0x00108494, which copies bone+0x40 -> bone+0x00 and builds the VIF1
 *     chain for terrain, enemies, ACs, and AC parts) and dynamic object list
 *     build (F_0012B5D0 at 0x00108ADC) until right before SceneRender
 *     (F_0012B600), after collision (F_0014F260) has finished on 100%
 *     canonical simulation state.
 *   - Immediately before 3D rendering, the camera (0x002B5A00 View,
 *     0x002B5A80 InvViewRot, 0x002B5C00 / 0x002B5D80 ViewProj = View * Proj),
 *     ACs, AC weapon/arm parts, AC FCS/lock-on transforms & target slots,
 *     dynamic scene objects, enemies, bone hierarchies, booster/attached
 *     effect matrices (*(entry+0x20) for flags & 0xC0), and active
 *     particles/projectiles (+0x80/+0x60/+0x90/+0xA0) are interpolated between
 *     the last two simulation steps at ps2host::HighFpsPictureTime(). Lock-on
 *     reticle smoothing (F_00159080 slot+0x70/+0x74) advances once per 60 Hz
 *     step on canonical projections and interpolates smoothly across both step
 *     and non-step frames without snapping to unsmoothed coordinates.
 *   - Immediately after SceneRender finishes (after all VIF1 DMAs complete),
 *     all interpolated RAM is restored before per-mission hooks (F_0015B198)
 *     and the mission event script VM (F_001A82A0) run.
 *   - Leaving F_00108338 (menus, pause screen, loading, FMVs, 2P VS, cutscene
 *     skip) returns to native 60 Hz immediately.
 */

#include "high_fps.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "ps2host/high_fps.h"
#include "ps2host/host.h"
#include "ps2host/memory.h"
#include "ps2host/run.h"
#include "ps2rt/generated.h"
#include "ps2rt/lifted.h"

extern void F_00101F10(lifted::Context& c);
extern void F_0010C950(lifted::Context& c);
extern void F_0010E1B0(lifted::Context& c);
extern void F_00115078(lifted::Context& c);
extern void F_0012B5D0(lifted::Context& c);
extern void F_0012B600(lifted::Context& c);
extern void F_0012CA78(lifted::Context& c);
extern void F_00159080(lifted::Context& c);
extern void F_00199AF8(lifted::Context& c);
extern void F_00281BA0(lifted::Context& c);

namespace ac2 {
namespace {

// Guest addresses.
constexpr u32 kGameStateBase = 0x002B67D0u;
constexpr u32 kMissionStateOffset = 0x11Du;
constexpr u32 kFrameCounterOffset = 0x12Cu;
constexpr u32 kGameModeOffset = 0x132u;
constexpr u32 kMsgHideFlagOffset = 0x135u;  // 0x002B6905

constexpr u32 kProjMatrixAddr = 0x002B5880u;
constexpr u32 kViewMatrixAddr = 0x002B5A00u;
constexpr u32 kInvViewRotAddr = 0x002B5A80u;
constexpr u32 kViewProjMatrixAddr = 0x002B5C00u;
constexpr u32 kRenderViewProjAddr = 0x002B5D80u;

constexpr u32 kAcArrayBase = 0x002BB8F0u;
constexpr u32 kAcStructStride = 0x38E0u;
constexpr u32 kAcPitchOffset = 0x30u;
constexpr u32 kAcPosOffset = 0x50u;
constexpr u32 kAcYawOffset = 0x64u;
constexpr u32 kAcFcsAimYawOffset = 0x108u;
constexpr u32 kAcFcsAimPitchOffset = 0x10Cu;
constexpr u32 kAcFcsBaseYawOffset = 0x110u;
constexpr u32 kAcFcsBasePitchOffset = 0x114u;
constexpr u32 kAcFcsOriginOffset = 0x120u;
constexpr u32 kAcLockSlotBaseOffset = 0x130u;
constexpr u32 kAcLockSlotStride = 0x80u;
constexpr u32 kAcLockSlotCount = 12u;
constexpr u32 kAcObjTableAddr = 0x002C2B00u;
constexpr u32 kAcPartTableAddr = 0x002CE400u;
constexpr u32 kObjStride = 0x180u;
constexpr u32 kBoneStride = 0x100u;

constexpr u32 kParticleListAddr = 0x003C1780u;
constexpr u32 kParticleMinAddr = 0x002D4D00u;
constexpr u32 kParticleMaxAddr = 0x00353600u;

constexpr u32 kHudSlotsAddr = 0x003C2AA0u;
constexpr u32 kHudSlotsBytes = 34u * 0x40u;

constexpr u32 kMessageBoxBase = 0x003E8C80u;
constexpr u32 kMessageShowFlagAddr = 0x003B8E83u;

constexpr u32 kStageHookTableAddr = 0x003CA170u;
constexpr u32 kStageHookCount = 100u;

// GP-relative globals in F_00108338.
constexpr u32 kGpStageFxCounter = 0xFFFFB1D0u;  // -0x4E30($gp)
constexpr u32 kGpStageId = 0xFFFFB1E4u;         // -0x4E1C($gp)
constexpr u32 kGpFreezeCounter = 0xFFFFB214u;
constexpr u32 kGpVif1TerrainPtr = 0xFFFFB27Cu;
constexpr u32 kGpAcCount = 0xFFFFB2B4u;
constexpr u32 kGpActivePlayer = 0xFFFFB2B8u;
constexpr u32 kGpSceneObjsPtr = 0xFFFFB2C0u;
constexpr u32 kGpEnemyObjsPtr = 0xFFFFB2C8u;
constexpr u32 kGpMapHeaderPtr = 0xFFFFB2F4u;
constexpr u32 kGpParticleCount = 0xFFFFB354u;
constexpr u32 kGpMissionTimer = 0xFFFFB3A4u;  // frames left; HUD slot 7 (F_00117D80) decrements it per draw

// Call sites inside F_00108338, F_00159080, and stage 30/31 weather hooks.
constexpr u32 kRaMissionPadEdge = 0x001084E8u;
constexpr u32 kRaMissionDynObjBuild = 0x00108ADCu;
constexpr u32 kRaMissionStageHook = 0x00108B14u;
constexpr u32 kRaLockReticleProject = 0x00159118u;
constexpr u32 kRaStage30Layer1 = 0x0015B6B4u;
constexpr u32 kRaStage30Layer2 = 0x0015B80Cu;
constexpr u32 kRaStage31Layer1 = 0x0015B9FCu;
constexpr u32 kRaStage31Layer2 = 0x0015BB5Cu;

// Function addresses owned directly by high_fps.cpp or dispatched via lifted::Call.
constexpr u32 kAddrPadEdge = 0x00101F10u;
constexpr u32 kAddrWeatherSprite = 0x0010C950u;
constexpr u32 kAddrDynObjBuild = 0x0012B5D0u;
constexpr u32 kAddrStage30Weather = 0x0015B4F8u;
constexpr u32 kAddrStage31Weather = 0x0015B830u;
constexpr u32 kAddrMsgTextDraw = 0x00198D80u;
constexpr u32 kAddrMsgBoxDraw = 0x00199098u;
constexpr u32 kAddrGsSyncV = 0x00281BA0u;

constexpr u32 kRamMin = 0x00100000u;
constexpr u32 kRamMax = 0x01F80000u;
constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr float kObjectCutDist = 50.0f;
constexpr float kParticleCutDist = 40.0f;
constexpr float kAngleCutRad = 1.5707963f;  // 90 deg/step cut threshold
constexpr float kScaleCutDelta = 100.0f;

struct Mat4 {
    float m[16];
};

struct Vec3 {
    float v[3];
};

struct ScalarSample {
    float val = 0.0f;
    bool wrap = false;
};

struct ParticleSample {
    u16 id = 0;
    u8 flags = 0;
    Vec3 pos80{};
    Vec3 pos60{};
    Vec3 rot90{};
    Vec3 scaleA0{};
    bool has80 = false;
    bool has60 = false;
    bool has90 = false;
    bool hasA0 = false;
};

struct LockSlotSample {
    u32 target = 0;
    float pos30[4]{};
    float ang40 = 0.0f;
    float ang44 = 0.0f;
    bool has30 = false;
    bool has40 = false;
    bool has44 = false;
};

struct LockReticleSmooth {
    u32 target = 0;
    s32 prev_x = 0;
    s32 prev_y = 0;
    s32 curr_x = 0;
    s32 curr_y = 0;
    bool valid = false;
};

struct PlacedMat4 {
    u32 addr;
    Mat4 was;
    Mat4 placed;
};

struct PlacedVec3 {
    u32 addr;
    Vec3 was;
    Vec3 placed;
};

struct PlacedFloat {
    u32 addr;
    float was;
    float placed;
};

// Frame/mission state.
bool g_in_mission = false;
bool g_skip_step = false;
bool g_menu_paused = false;
bool g_saved_freeze_valid = false;
u32 g_saved_freeze = 0;
u32 g_saved_frame_counter = 0;
bool g_saved_frame_counter_valid = false;
u32 g_gp = 0;
u32 g_step_count = 0;

// Deferred primary VIF1 build (terrain/enemies/ACs) and dynamic object build
// so every 3D pass copies interpolated bone+0x40 -> bone+0x00 at the same t
// after collision finishes on canonical state.
bool g_has_deferred_terrain_build = false;
bool g_has_deferred_dynobj = false;

// Camera snapshot state (from 0x002B5A00 View matrix).
bool g_cam_has_prev = false;
bool g_cam_has_curr = false;
Mat4 g_cam_prev{};
Mat4 g_cam_curr{};
Vec3 g_cam_eye_prev{};
Vec3 g_cam_eye_curr{};
float g_cam_last_step = 0.0f;
float g_cam_last_turn = 0.0f;
Vec3 g_cam_last_way{};
bool g_cam_cut = false;

// Placed camera backup.
bool g_cam_placed = false;
Mat4 g_cam_was_view{};
Mat4 g_cam_was_inv{};
Mat4 g_cam_was_vp{};
Mat4 g_cam_was_rvp{};
Mat4 g_cam_put_view{};
Mat4 g_cam_put_inv{};
Mat4 g_cam_put_vp{};
Mat4 g_cam_put_rvp{};

// Object, bone, booster/effect matrix, FCS/lock-on, and particle snapshots
// across the last two simulation steps.
std::unordered_map<u32, Mat4> g_mat_prev, g_mat_curr;
std::unordered_map<u32, Mat4> g_scaled_mat_prev, g_scaled_mat_curr;
std::unordered_map<u32, Vec3> g_pos_prev, g_pos_curr;
std::unordered_map<u32, ScalarSample> g_scalar_prev, g_scalar_curr;
std::unordered_map<u32, ParticleSample> g_part_prev, g_part_curr;
std::unordered_map<u32, LockSlotSample> g_lock_slot_prev, g_lock_slot_curr;
std::unordered_map<u32, LockReticleSmooth> g_lock_reticle_smooth;

// Per-picture lock-on reticle smoothing coordination (F_00159080 / F_00123CC8).
bool g_picture_ran_step = false;
float g_picture_t = 1.0f;
u32 g_lock_reticle_stepped_bases[4]{};
u32 g_lock_reticle_stepped_count = 0;
bool g_in_lock_reticle_main = false;

// Stage weather overlay animation counter snapshots (gp - 0x4E30), read by
// stage 30 (F_0015B4F8) and stage 31 snow (F_0015B830) via F_0010C950.
bool g_stage_fx_has_prev = false;
bool g_stage_fx_has_curr = false;
u32 g_stage_fx_prev = 0;
u32 g_stage_fx_curr = 0;

// Placed entity backup for PutBackScene().
std::vector<PlacedMat4> g_placed_mats;
std::vector<PlacedVec3> g_placed_vecs;
std::vector<PlacedFloat> g_placed_floats;

float Dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

void Normalise3(float* v) {
    const float len = std::sqrt(Dot3(v, v));
    if (len > 1e-8f) {
        v[0] /= len;
        v[1] /= len;
        v[2] /= len;
    }
}

bool ShapedMat4(const float* m) {
    constexpr float kTol = 0.02f;
    for (int r = 0; r < 3; ++r) {
        const float l2 = Dot3(m + 4 * r, m + 4 * r);
        if (!std::isfinite(l2) || std::fabs(l2 - 1.0f) >= kTol) return false;
    }
    if (!(std::fabs(Dot3(m, m + 4)) < kTol && std::fabs(Dot3(m, m + 8)) < kTol &&
          std::fabs(Dot3(m + 4, m + 8)) < kTol))
        return false;
    for (int k = 12; k < 15; ++k) {
        if (!std::isfinite(m[k]) || std::fabs(m[k]) > 1e6f) return false;
    }
    return true;
}

bool ValidVec3(const Vec3& v) {
    for (int k = 0; k < 3; ++k) {
        if (!std::isfinite(v.v[k]) || std::fabs(v.v[k]) > 1e6f) return false;
    }
    return true;
}

bool ValidAngle(float a) { return std::isfinite(a) && std::fabs(a) <= 1e4f; }

float WrapAnglePi(float a) {
    if (!std::isfinite(a)) return 0.0f;
    while (a > kPi) a -= kTwoPi;
    while (a <= -kPi) a += kTwoPi;
    return a;
}

float AngleDelta(float a, float b) { return WrapAnglePi(b - a); }

// True for affine rigid or non-uniformly scaled orthogonal 4x4 matrices
// (including zero-scaled booster flames when off/ramping via F_0014B580).
bool ScaledOrRigidMat4(const float* m) {
    for (int k = 0; k < 16; ++k) {
        if (!std::isfinite(m[k])) return false;
    }
    if (std::fabs(m[3]) > 1e-3f || std::fabs(m[7]) > 1e-3f || std::fabs(m[11]) > 1e-3f ||
        std::fabs(m[15] - 1.0f) > 1e-3f) {
        return false;
    }
    for (int k = 12; k < 15; ++k) {
        if (std::fabs(m[k]) > 1e6f) return false;
    }
    float lens[3];
    float unit[3][3];
    for (int r = 0; r < 3; ++r) {
        const float l2 = Dot3(m + 4 * r, m + 4 * r);
        if (!std::isfinite(l2) || l2 > 1e8f) return false;
        lens[r] = std::sqrt(l2);
        if (lens[r] > 1e-3f) {
            unit[r][0] = m[4 * r + 0] / lens[r];
            unit[r][1] = m[4 * r + 1] / lens[r];
            unit[r][2] = m[4 * r + 2] / lens[r];
        }
    }
    for (int i = 0; i < 3; ++i) {
        if (lens[i] <= 1e-3f) continue;
        for (int j = i + 1; j < 3; ++j) {
            if (lens[j] <= 1e-3f) continue;
            if (std::fabs(Dot3(unit[i], unit[j])) >= 0.05f) return false;
        }
    }
    return true;
}

bool ReadMat4(u32 addr, Mat4& out) {
    const u8* p = generated::RamPointer(addr, 64);
    if (!p) return false;
    std::memcpy(out.m, p, 64);
    return true;
}

void WriteMat4(u32 addr, const Mat4& in) {
    if (u8* p = generated::RamPointer(addr, 64)) std::memcpy(p, in.m, 64);
}

bool ReadVec3(u32 addr, Vec3& out) {
    const u8* p = generated::RamPointer(addr, 12);
    if (!p) return false;
    std::memcpy(out.v, p, 12);
    return true;
}

bool ReadVec4(u32 addr, float out[4]) {
    const u8* p = generated::RamPointer(addr, 16);
    if (!p) return false;
    std::memcpy(out, p, 16);
    return true;
}

bool ReadFloat(u32 addr, float& out) {
    const u8* p = generated::RamPointer(addr, 4);
    if (!p) return false;
    std::memcpy(&out, p, 4);
    return true;
}

// Extract world camera eye position from row-vector View matrix V:
// V[3,:3] = -(eye @ R), so eye = -(V[3,:3] @ R^T).
Vec3 ExtractViewEye(const Mat4& v) {
    Vec3 eye{};
    for (int j = 0; j < 3; ++j) {
        eye.v[j] = -(v.m[12] * v.m[j * 4 + 0] + v.m[13] * v.m[j * 4 + 1] + v.m[14] * v.m[j * 4 + 2]);
    }
    return eye;
}

// Orthonormal interpolation of two 3x3 rotation rows + linear position blend.
Mat4 BlendRigidMat4(const Mat4& a, const Mat4& b, float t) {
    Mat4 out = b;
    float right[3], up[3], at[3];
    const float s = 1.0f - t;
    for (int k = 0; k < 3; ++k) {
        right[k] = s * a.m[k] + t * b.m[k];
        up[k] = s * a.m[4 + k] + t * b.m[4 + k];
        at[k] = s * a.m[8 + k] + t * b.m[8 + k];
        out.m[12 + k] = a.m[12 + k] + t * (b.m[12 + k] - a.m[12 + k]);
    }
    Normalise3(at);
    const float d = Dot3(up, at);
    for (int k = 0; k < 3; ++k) up[k] -= d * at[k];
    Normalise3(up);
    float cross[3] = {
        up[1] * at[2] - up[2] * at[1],
        up[2] * at[0] - up[0] * at[2],
        up[0] * at[1] - up[1] * at[0],
    };
    if (Dot3(cross, right) < 0.0f) {
        cross[0] = -cross[0];
        cross[1] = -cross[1];
        cross[2] = -cross[2];
    }
    for (int k = 0; k < 3; ++k) {
        out.m[k] = cross[k];
        out.m[4 + k] = up[k];
        out.m[8 + k] = at[k];
    }
    return out;
}

// Interpolate scaled or rigid 4x4 matrices (such as AC booster flame matrices
// written by F_0014B580): orthonormal rotation blend + linear axis-scale and
// translation blend, including clean ignition/shutdown transitions from/to 0.
Mat4 BlendScaledMat4(const Mat4& a, const Mat4& b, float t) {
    Mat4 out{};
    out.m[15] = 1.0f;
    for (int k = 0; k < 3; ++k) {
        out.m[12 + k] = a.m[12 + k] + t * (b.m[12 + k] - a.m[12 + k]);
    }

    float la[3], lb[3];
    bool a_ok = true, b_ok = true;
    for (int r = 0; r < 3; ++r) {
        la[r] = std::sqrt(Dot3(a.m + 4 * r, a.m + 4 * r));
        lb[r] = std::sqrt(Dot3(b.m + 4 * r, b.m + 4 * r));
        if (la[r] <= 1e-4f) a_ok = false;
        if (lb[r] <= 1e-4f) b_ok = false;
    }

    if (a_ok && b_ok) {
        Mat4 ra = a, rb = b;
        for (int r = 0; r < 3; ++r) {
            for (int k = 0; k < 3; ++k) {
                ra.m[4 * r + k] /= la[r];
                rb.m[4 * r + k] /= lb[r];
            }
        }
        const Mat4 r_blend = BlendRigidMat4(ra, rb, t);
        for (int r = 0; r < 3; ++r) {
            const float sr = la[r] + t * (lb[r] - la[r]);
            for (int k = 0; k < 3; ++k) out.m[4 * r + k] = r_blend.m[4 * r + k] * sr;
        }
    } else if (b_ok) {
        for (int r = 0; r < 3; ++r) {
            const float sr = la[r] + t * (lb[r] - la[r]);
            const float factor = sr / lb[r];
            for (int k = 0; k < 3; ++k) out.m[4 * r + k] = b.m[4 * r + k] * factor;
        }
    } else if (a_ok) {
        for (int r = 0; r < 3; ++r) {
            const float sr = la[r] + t * (lb[r] - la[r]);
            const float factor = sr / la[r];
            for (int k = 0; k < 3; ++k) out.m[4 * r + k] = a.m[4 * r + k] * factor;
        }
    } else {
        for (int r = 0; r < 3; ++r) {
            for (int k = 0; k < 3; ++k) {
                out.m[4 * r + k] = a.m[4 * r + k] + t * (b.m[4 * r + k] - a.m[4 * r + k]);
            }
        }
    }
    return out;
}

// Match F_00123CC8 -> F_002764B0 (world vec4 * ViewProj -> 28.4 GS fixed-point)
// and F_00159080's screen-bounds check (0x00159118..0x00159158).
bool ProjectWorldToGs(const Mat4& vp, const float pos[4], s32& out_x, s32& out_y, s32& out_z) {
    float clip[4];
    for (int col = 0; col < 4; ++col) {
        clip[col] = pos[0] * vp.m[0 * 4 + col] + pos[1] * vp.m[1 * 4 + col] + pos[2] * vp.m[2 * 4 + col] +
                    pos[3] * vp.m[3 * 4 + col];
    }
    if (!std::isfinite(clip[3]) || std::fabs(clip[3]) < 1e-12f) return false;
    const float q = 1.0f / clip[3];
    const float sx_f = clip[0] * q * 16.0f;
    const float sy_f = clip[1] * q * 16.0f;
    const float sz_f = clip[2] * q * 16.0f;
    if (!std::isfinite(sx_f) || !std::isfinite(sy_f) || !std::isfinite(sz_f)) return false;
    if (sx_f < -2147483520.0f || sx_f > 2147483520.0f || sy_f < -2147483520.0f || sy_f > 2147483520.0f ||
        sz_f < -2147483520.0f || sz_f > 2147483520.0f) {
        return false;
    }
    out_x = s32(sx_f);
    out_y = s32(sy_f);
    out_z = s32(sz_f);
    return (u32(out_x) <= 0xFFF0u) && (out_y >= 0 && out_y <= 0xFFF0) && (out_z >= 0);
}

s32 StepAc2ReticleSmooth(s32 prev, s32 raw) {
    const s32 delta = (raw - prev) >> 2;
    if (delta == 0) return raw;
    return s32(float(prev) + float(delta));
}

// Row-vector 4x4 matrix multiply: out = a * b (matches AC2's VP = V @ P).
Mat4 MulMat4(const Mat4& a, const Mat4& b) {
    Mat4 out{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            out.m[r * 4 + c] = a.m[r * 4 + 0] * b.m[0 * 4 + c] + a.m[r * 4 + 1] * b.m[1 * 4 + c] +
                               a.m[r * 4 + 2] * b.m[2 * 4 + c] + a.m[r * 4 + 3] * b.m[3 * 4 + c];
        }
    }
    return out;
}

bool BlendEnabled() {
    static const bool on = std::getenv("PS2HOST_HIGH_FPS_NO_BLEND") == nullptr;
    return on;
}

void ResetSnapshots() {
    g_cam_has_prev = false;
    g_cam_has_curr = false;
    g_cam_last_step = 0.0f;
    g_cam_last_turn = 0.0f;
    g_cam_last_way = {};
    g_cam_cut = false;
    g_mat_prev.clear();
    g_mat_curr.clear();
    g_scaled_mat_prev.clear();
    g_scaled_mat_curr.clear();
    g_pos_prev.clear();
    g_pos_curr.clear();
    g_scalar_prev.clear();
    g_scalar_curr.clear();
    g_part_prev.clear();
    g_part_curr.clear();
    g_lock_slot_prev.clear();
    g_lock_slot_curr.clear();
    g_lock_reticle_smooth.clear();
    g_picture_ran_step = false;
    g_picture_t = 1.0f;
    g_lock_reticle_stepped_count = 0;
    g_in_lock_reticle_main = false;
    g_stage_fx_has_prev = false;
    g_stage_fx_has_curr = false;
    g_stage_fx_prev = 0;
    g_stage_fx_curr = 0;
}

void PutBackScene() {
    if (g_cam_placed) {
        auto restore = [](u32 addr, const Mat4& put, const Mat4& was) {
            if (u8* p = generated::RamPointer(addr, 64)) {
                if (std::memcmp(p, put.m, 64) == 0) std::memcpy(p, was.m, 64);
            }
        };
        restore(kViewMatrixAddr, g_cam_put_view, g_cam_was_view);
        restore(kInvViewRotAddr, g_cam_put_inv, g_cam_was_inv);
        restore(kViewProjMatrixAddr, g_cam_put_vp, g_cam_was_vp);
        restore(kRenderViewProjAddr, g_cam_put_rvp, g_cam_was_rvp);
        g_cam_placed = false;
    }
    for (const PlacedMat4& pm : g_placed_mats) {
        if (u8* p = generated::RamPointer(pm.addr, 64)) {
            if (std::memcmp(p, pm.placed.m, 64) == 0) std::memcpy(p, pm.was.m, 64);
        }
    }
    g_placed_mats.clear();
    for (const PlacedVec3& pv : g_placed_vecs) {
        if (u8* p = generated::RamPointer(pv.addr, 12)) {
            if (std::memcmp(p, pv.placed.v, 12) == 0) std::memcpy(p, pv.was.v, 12);
        }
    }
    g_placed_vecs.clear();
    for (const PlacedFloat& pf : g_placed_floats) {
        if (u8* p = generated::RamPointer(pf.addr, 4)) {
            if (std::memcmp(p, &pf.placed, 4) == 0) std::memcpy(p, &pf.was, 4);
        }
    }
    g_placed_floats.clear();
}

void CaptureObjectArray(ps2host::Memory& mem, u32 base, u32 count) {
    if (base < kRamMin || base >= kRamMax || count == 0) return;
    count = std::min(count, 512u);
    for (u32 i = 0; i < count; ++i) {
        const u32 obj = base + i * kObjStride;
        if (obj + kObjStride > kRamMax) break;
        Mat4 root;
        const bool root_valid = ReadMat4(obj + 0x40u, root) && ShapedMat4(root.m);
        if (root_valid) {
            g_mat_curr.emplace(obj + 0x40u, root);
        }
        const u16 bone_count = u16(mem.Read(obj + 0x04u, 2));
        const u32 bone_ptr = u32(mem.Read(obj + 0xA0u, 4));
        const bool has_bones =
            bone_count > 0 && bone_count <= 128 && bone_ptr >= kRamMin &&
            bone_ptr + u32(bone_count) * kBoneStride <= kRamMax;
        if (root_valid || has_bones) {
            Vec3 pos;
            if (ReadVec3(obj + 0x10u, pos) && ValidVec3(pos)) {
                g_pos_curr.emplace(obj + 0x10u, pos);
            }
        }
        if (has_bones) {
            for (u32 b = 0; b < bone_count; ++b) {
                const u32 mat_addr = bone_ptr + b * kBoneStride + 0x40u;
                Mat4 bm;
                if (ReadMat4(mat_addr, bm) && ShapedMat4(bm.m)) {
                    g_mat_curr.emplace(mat_addr, bm);
                }
            }
        }
    }
}

void TakeDownScene(u32 gp) {
    ps2host::Memory& mem = ps2host::GuestMemory();

    // 0. Stage weather animation counter (gp - 0x4E30, incremented at 0x00108BB0
    //    after F_0012B600 / F_0015B198 on step frames).
    const u32 stage_fx_counter = u32(mem.Read(gp + kGpStageFxCounter, 4));
    if (g_stage_fx_has_curr) {
        g_stage_fx_prev = g_stage_fx_curr;
        g_stage_fx_has_prev = true;
    }
    g_stage_fx_curr = stage_fx_counter;
    g_stage_fx_has_curr = true;

    // 1. Camera (0x002B5A00 View matrix).
    Mat4 view{};
    if (ReadMat4(kViewMatrixAddr, view) && ShapedMat4(view.m)) {
        const Vec3 eye = ExtractViewEye(view);
        if (g_cam_has_curr) {
            g_cam_prev = g_cam_curr;
            g_cam_eye_prev = g_cam_eye_curr;
            g_cam_has_prev = true;
        }
        g_cam_curr = view;
        g_cam_eye_curr = eye;
        g_cam_has_curr = true;

        if (g_cam_has_prev) {
            const float d[3] = {
                g_cam_eye_curr.v[0] - g_cam_eye_prev.v[0],
                g_cam_eye_curr.v[1] - g_cam_eye_prev.v[1],
                g_cam_eye_curr.v[2] - g_cam_eye_prev.v[2],
            };
            const float step = std::sqrt(Dot3(d, d));
            const float trace = Dot3(g_cam_prev.m, g_cam_curr.m) + Dot3(g_cam_prev.m + 4, g_cam_curr.m + 4) +
                                Dot3(g_cam_prev.m + 8, g_cam_curr.m + 8);
            const float turn = std::acos(std::clamp((trace - 1.0f) * 0.5f, -1.0f, 1.0f)) * 57.29578f;
            const bool reversed = step > 3.0f && Dot3(d, g_cam_last_way.v) < 0.0f && g_cam_last_step > 1.0f;
            const bool jumped = step > kObjectCutDist || (step > 5.0f && step > 3.5f * g_cam_last_step + 1.0f);
            const bool snapped = turn > 45.0f && turn > 2.5f * g_cam_last_turn + 5.0f;
            g_cam_cut = jumped || reversed || snapped;
            g_cam_last_way = {{d[0], d[1], d[2]}};
            g_cam_last_step = step;
            g_cam_last_turn = turn;
        } else {
            g_cam_cut = true;
        }
    } else {
        g_cam_has_prev = false;
        g_cam_has_curr = false;
        g_cam_cut = true;
    }

    // 2. ACs, AC weapon/arm parts, dynamic scene objects, enemies, and bones.
    g_mat_prev.swap(g_mat_curr);
    g_mat_curr.clear();
    g_scaled_mat_prev.swap(g_scaled_mat_curr);
    g_scaled_mat_curr.clear();
    g_pos_prev.swap(g_pos_curr);
    g_pos_curr.clear();
    g_scalar_prev.swap(g_scalar_curr);
    g_scalar_curr.clear();
    g_lock_slot_prev.swap(g_lock_slot_curr);
    g_lock_slot_curr.clear();

    const s32 ac_count = s32(mem.Read(gp + kGpAcCount, 4));
    if (ac_count > 0) {
        CaptureObjectArray(mem, kAcObjTableAddr, u32(std::min(ac_count, 8)));
        // 6 AC part tables x 2 ACs (0x002CE400..0x002CF5FF); 0x002CF600+ is AC shadows.
        CaptureObjectArray(mem, kAcPartTableAddr, 12u);

        // AC struct transforms & FCS lock-on state read by F_00158F50
        // (F_00159788 FCS box, F_001595D0 aim diamond, F_00159080 lock reticles).
        // 0x002BB8F0 holds up to 2 AC structs (stride 0x38E0, ending at 0x002C2AB0).
        const u32 n_ac = u32(std::min(ac_count, 2));
        auto capture_angle = [](u32 addr, bool wrap) {
            float v = 0.0f;
            if (ReadFloat(addr, v) && ValidAngle(v)) {
                g_scalar_curr.emplace(addr, ScalarSample{v, wrap});
            }
        };
        for (u32 p = 0; p < n_ac; ++p) {
            const u32 ac = kAcArrayBase + p * kAcStructStride;
            Vec3 pos{};
            if (ReadVec3(ac + kAcPosOffset, pos) && ValidVec3(pos)) {
                g_pos_curr.emplace(ac + kAcPosOffset, pos);
            }
            if (ReadVec3(ac + kAcFcsOriginOffset, pos) && ValidVec3(pos)) {
                g_pos_curr.emplace(ac + kAcFcsOriginOffset, pos);
            }
            capture_angle(ac + kAcPitchOffset, false);
            capture_angle(ac + kAcYawOffset, true);
            capture_angle(ac + kAcFcsAimYawOffset, true);
            capture_angle(ac + kAcFcsAimPitchOffset, false);
            capture_angle(ac + kAcFcsBaseYawOffset, true);
            capture_angle(ac + kAcFcsBasePitchOffset, false);

            for (u32 i = 0; i < kAcLockSlotCount; ++i) {
                const u32 slot = ac + kAcLockSlotBaseOffset + i * kAcLockSlotStride;
                const u32 target = u32(mem.Read(slot, 4));
                if (target == 0u) continue;
                LockSlotSample ls{};
                ls.target = target;
                if (ReadVec4(slot + 0x30u, ls.pos30)) {
                    const Vec3 p3 = {{ls.pos30[0], ls.pos30[1], ls.pos30[2]}};
                    ls.has30 = ValidVec3(p3) && std::isfinite(ls.pos30[3]);
                }
                if (ReadFloat(slot + 0x40u, ls.ang40) && ValidAngle(ls.ang40)) ls.has40 = true;
                if (ReadFloat(slot + 0x44u, ls.ang44) && ValidAngle(ls.ang44)) ls.has44 = true;
                g_lock_slot_curr.emplace(slot, ls);
            }
        }
    }

    const u32 map_hdr = u32(mem.Read(gp + kGpMapHeaderPtr, 4));
    if (map_hdr >= kRamMin && map_hdr + 8u <= kRamMax) {
        const u16 scene_count = u16(mem.Read(map_hdr, 2));
        const u32 scene_objs = u32(mem.Read(gp + kGpSceneObjsPtr, 4));
        CaptureObjectArray(mem, scene_objs, scene_count);

        const u16 enemy_count = u16(mem.Read(map_hdr + 4u, 2));
        const u32 enemy_objs = u32(mem.Read(gp + kGpEnemyObjsPtr, 4));
        CaptureObjectArray(mem, enemy_objs, enemy_count);
    }

    // 3. Active particles, projectiles, and booster/attached effect matrices
    //    from the render pointer list (0x003C1780, processed by F_00111FF0).
    g_part_prev.swap(g_part_curr);
    g_part_curr.clear();
    const s32 part_count = s32(mem.Read(gp + kGpParticleCount, 4));
    if (part_count > 0) {
        const u32 n = u32(std::min(part_count, 1024));
        for (u32 i = 0; i < n; ++i) {
            const u32 entry = u32(mem.Read(kParticleListAddr + i * 4u, 4));
            if (entry < kParticleMinAddr || entry + 0xB0u > kParticleMaxAddr) continue;
            const u8 flags = u8(mem.Read(entry + 0x0Cu, 1));

            // Matrix-driven effects:
            //   - flags & 0x80: AC booster flames (F_0014B2F8/F_0014B580/F_001880E0)
            //     and attached OB/weapon effects (F_001A5950/F_001A59F8/F_00188230)
            //     whose 4x4 (possibly scaled) world matrix lives at *(entry+0x20).
            //   - flags & 0x40: parent-matrix effects (F_00111B88, e.g. F_0013B490,
            //     F_0014BC78) that multiply *(entry+0x20) by the entry's local TRS.
            if ((flags & 0xC0u) != 0u) {
                const u32 mat_ptr = u32(mem.Read(entry + 0x20u, 4));
                if (mat_ptr >= kRamMin && mat_ptr + 64u <= kRamMax) {
                    Mat4 pm{};
                    if (ReadMat4(mat_ptr, pm) && ScaledOrRigidMat4(pm.m)) {
                        g_scaled_mat_curr.emplace(mat_ptr, pm);
                    }
                }
            }
            if ((flags & 0x80u) != 0u) continue;

            ParticleSample s{};
            s.id = u16(mem.Read(entry, 2));
            s.flags = flags;
            if (ReadVec3(entry + 0x80u, s.pos80) && ValidVec3(s.pos80)) s.has80 = true;
            if (ReadVec3(entry + 0x60u, s.pos60) && ValidVec3(s.pos60)) s.has60 = true;
            if (ReadVec3(entry + 0x90u, s.rot90) && ValidAngle(s.rot90.v[0]) && ValidAngle(s.rot90.v[1]) &&
                ValidAngle(s.rot90.v[2])) {
                s.has90 = true;
            }
            if (ReadVec3(entry + 0xA0u, s.scaleA0) && ValidVec3(s.scaleA0)) s.hasA0 = true;
            if (s.has80 || s.has60 || s.has90 || s.hasA0) {
                g_part_curr.emplace(entry, s);
            }
        }
    }
}

void PlaceSceneBetween(float t) {
    if (!BlendEnabled() || !g_cam_has_prev || !g_cam_has_curr || t >= 0.9999f || g_cam_cut) {
        // Even on the first frame, when blending is disabled, at t=1.0, or on
        // a camera cut, keep 0x002B5D80 (terrain, enemies, ACs & dynamic
        // objects) aligned with 0x002B5C00 (particles & reticles).
        if (ReadMat4(kViewMatrixAddr, g_cam_was_view) && ReadMat4(kInvViewRotAddr, g_cam_was_inv) &&
            ReadMat4(kViewProjMatrixAddr, g_cam_was_vp) && ReadMat4(kRenderViewProjAddr, g_cam_was_rvp)) {
            g_cam_put_view = g_cam_was_view;
            g_cam_put_inv = g_cam_was_inv;
            g_cam_put_vp = g_cam_was_vp;
            g_cam_put_rvp = g_cam_was_vp;
            WriteMat4(kRenderViewProjAddr, g_cam_was_vp);
            g_cam_placed = true;
        }
        return;
    }
    t = std::clamp(t, 0.0f, 1.0f);

    // 1. Camera: interpolate world eye position & orthonormal View rotation,
    //    then rebuild View, InvViewRot, and ViewProj = View * Proj (using
    //    current 0x002B5880 so widescreen/FOV overrides are honored).
    Mat4 proj{};
    if (ReadMat4(kProjMatrixAddr, proj) && ReadMat4(kViewMatrixAddr, g_cam_was_view) &&
        ReadMat4(kInvViewRotAddr, g_cam_was_inv) && ReadMat4(kViewProjMatrixAddr, g_cam_was_vp) &&
        ReadMat4(kRenderViewProjAddr, g_cam_was_rvp)) {
        Mat4 v_blend = BlendRigidMat4(g_cam_prev, g_cam_curr, t);
        const float eye[3] = {
            g_cam_eye_prev.v[0] + t * (g_cam_eye_curr.v[0] - g_cam_eye_prev.v[0]),
            g_cam_eye_prev.v[1] + t * (g_cam_eye_curr.v[1] - g_cam_eye_prev.v[1]),
            g_cam_eye_prev.v[2] + t * (g_cam_eye_curr.v[2] - g_cam_eye_prev.v[2]),
        };
        for (int col = 0; col < 3; ++col) {
            v_blend.m[12 + col] = -(eye[0] * v_blend.m[0 * 4 + col] + eye[1] * v_blend.m[1 * 4 + col] +
                                    eye[2] * v_blend.m[2 * 4 + col]);
        }
        v_blend.m[3] = 0.0f;
        v_blend.m[7] = 0.0f;
        v_blend.m[11] = 0.0f;
        v_blend.m[15] = 1.0f;

        Mat4 inv_blend{};
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) inv_blend.m[r * 4 + c] = v_blend.m[c * 4 + r];
        inv_blend.m[15] = 1.0f;

        const Mat4 vp_blend = MulMat4(v_blend, proj);

        g_cam_put_view = v_blend;
        g_cam_put_inv = inv_blend;
        g_cam_put_vp = vp_blend;
        g_cam_put_rvp = vp_blend;
        WriteMat4(kViewMatrixAddr, v_blend);
        WriteMat4(kInvViewRotAddr, inv_blend);
        WriteMat4(kViewProjMatrixAddr, vp_blend);
        WriteMat4(kRenderViewProjAddr, vp_blend);
        g_cam_placed = true;
    }

    // 2. Object and bone matrices.
    for (const auto& [addr, now] : g_mat_curr) {
        const auto it = g_mat_prev.find(addr);
        if (it == g_mat_prev.end()) continue;
        const Mat4& prev = it->second;
        const float d[3] = {now.m[12] - prev.m[12], now.m[13] - prev.m[13], now.m[14] - prev.m[14]};
        const float moved = std::sqrt(Dot3(d, d));
        bool changed = (moved > 1e-6f);
        for (int k = 0; k < 12 && !changed; ++k) changed = (now.m[k] != prev.m[k]);
        if (!changed || moved > kObjectCutDist) continue;
        u8* p = generated::RamPointer(addr, 64);
        if (!p) continue;
        PlacedMat4 pm{addr, {}, {}};
        std::memcpy(pm.was.m, p, 64);
        pm.placed = BlendRigidMat4(prev, now, t);
        std::memcpy(p, pm.placed.m, 64);
        g_placed_mats.push_back(pm);
    }

    // 2b. Scaled / rigid external effect matrices (AC booster flames & attached
    //     effects referenced via *(entry + 0x20) in F_00111FF0).
    for (const auto& [addr, now] : g_scaled_mat_curr) {
        if (g_mat_curr.find(addr) != g_mat_curr.end()) continue;
        const auto it = g_scaled_mat_prev.find(addr);
        if (it == g_scaled_mat_prev.end()) continue;
        const Mat4& prev = it->second;
        const float d[3] = {now.m[12] - prev.m[12], now.m[13] - prev.m[13], now.m[14] - prev.m[14]};
        const float moved = std::sqrt(Dot3(d, d));
        if (moved > kObjectCutDist) continue;
        if (std::memcmp(prev.m, now.m, 64) == 0) continue;
        u8* p = generated::RamPointer(addr, 64);
        if (!p) continue;
        PlacedMat4 pm{addr, {}, {}};
        std::memcpy(pm.was.m, p, 64);
        pm.placed = BlendScaledMat4(prev, now, t);
        std::memcpy(p, pm.placed.m, 64);
        g_placed_mats.push_back(pm);
    }

    // 3. Object root positions (+0x10), AC pos (+0x50), and FCS origin (+0x120).
    for (const auto& [addr, now] : g_pos_curr) {
        const auto it = g_pos_prev.find(addr);
        if (it == g_pos_prev.end()) continue;
        const Vec3& prev = it->second;
        const float d[3] = {now.v[0] - prev.v[0], now.v[1] - prev.v[1], now.v[2] - prev.v[2]};
        const float moved = std::sqrt(Dot3(d, d));
        if (moved <= 1e-6f || moved > kObjectCutDist) continue;
        u8* p = generated::RamPointer(addr, 12);
        if (!p) continue;
        PlacedVec3 pv{addr, {}, {}};
        std::memcpy(pv.was.v, p, 12);
        for (int k = 0; k < 3; ++k) pv.placed.v[k] = prev.v[k] + t * d[k];
        std::memcpy(p, pv.placed.v, 12);
        g_placed_vecs.push_back(pv);
    }

    // 3b. AC yaw/pitch and FCS aim/base angles (read by F_00158F50 -> F_00159788 / F_001595D0).
    auto place_float = [&](u32 addr, float prev_v, float now_v, bool wrap) {
        const float delta = wrap ? AngleDelta(prev_v, now_v) : (now_v - prev_v);
        if (std::fabs(delta) <= 1e-6f || std::fabs(delta) > kAngleCutRad) return;
        u8* p = generated::RamPointer(addr, 4);
        if (!p) return;
        PlacedFloat pf{addr, 0.0f, 0.0f};
        std::memcpy(&pf.was, p, 4);
        pf.placed = wrap ? WrapAnglePi(prev_v + t * delta) : (prev_v + t * delta);
        std::memcpy(p, &pf.placed, 4);
        g_placed_floats.push_back(pf);
    };
    for (const auto& [addr, now] : g_scalar_curr) {
        const auto it = g_scalar_prev.find(addr);
        if (it == g_scalar_prev.end()) continue;
        place_float(addr, it->second.val, now.val, now.wrap);
    }

    // 3c. Lock-on target slot world positions (+0x30) and relative angles (+0x40/+0x44).
    for (const auto& [slot, now] : g_lock_slot_curr) {
        const auto it = g_lock_slot_prev.find(slot);
        if (it == g_lock_slot_prev.end() || it->second.target != now.target) continue;
        const LockSlotSample& prev = it->second;
        if (now.has30 && prev.has30) {
            const float d[3] = {
                now.pos30[0] - prev.pos30[0],
                now.pos30[1] - prev.pos30[1],
                now.pos30[2] - prev.pos30[2],
            };
            const float moved = std::sqrt(Dot3(d, d));
            if (moved > 1e-6f && moved <= kObjectCutDist) {
                if (u8* p = generated::RamPointer(slot + 0x30u, 12)) {
                    PlacedVec3 pv{slot + 0x30u, {}, {}};
                    std::memcpy(pv.was.v, p, 12);
                    for (int k = 0; k < 3; ++k) pv.placed.v[k] = prev.pos30[k] + t * d[k];
                    std::memcpy(p, pv.placed.v, 12);
                    g_placed_vecs.push_back(pv);
                }
            }
        }
        if (now.has40 && prev.has40) place_float(slot + 0x40u, prev.ang40, now.ang40, true);
        if (now.has44 && prev.has44) place_float(slot + 0x44u, prev.ang44, now.ang44, false);
    }

    // 4. Particles and projectiles (+0x80, +0x60, +0x90 rotation, +0xA0 scale).
    for (const auto& [entry, now] : g_part_curr) {
        const auto it = g_part_prev.find(entry);
        if (it == g_part_prev.end() || it->second.id != now.id) continue;
        const ParticleSample& prev = it->second;
        if (now.has80 && prev.has80) {
            const float d80[3] = {
                now.pos80.v[0] - prev.pos80.v[0],
                now.pos80.v[1] - prev.pos80.v[1],
                now.pos80.v[2] - prev.pos80.v[2],
            };
            const float m80 = std::sqrt(Dot3(d80, d80));
            if (m80 > 1e-5f && m80 <= kParticleCutDist) {
                if (u8* p = generated::RamPointer(entry + 0x80u, 12)) {
                    PlacedVec3 pv{entry + 0x80u, {}, {}};
                    std::memcpy(pv.was.v, p, 12);
                    for (int k = 0; k < 3; ++k) pv.placed.v[k] = prev.pos80.v[k] + t * d80[k];
                    std::memcpy(p, pv.placed.v, 12);
                    g_placed_vecs.push_back(pv);
                }
            }
        }
        if (now.has60 && prev.has60) {
            const float d60[3] = {
                now.pos60.v[0] - prev.pos60.v[0],
                now.pos60.v[1] - prev.pos60.v[1],
                now.pos60.v[2] - prev.pos60.v[2],
            };
            const float m60 = std::sqrt(Dot3(d60, d60));
            if (m60 > 1e-5f && m60 <= kParticleCutDist) {
                if (u8* p = generated::RamPointer(entry + 0x60u, 12)) {
                    PlacedVec3 pv{entry + 0x60u, {}, {}};
                    std::memcpy(pv.was.v, p, 12);
                    for (int k = 0; k < 3; ++k) pv.placed.v[k] = prev.pos60.v[k] + t * d60[k];
                    std::memcpy(p, pv.placed.v, 12);
                    g_placed_vecs.push_back(pv);
                }
            }
        }
        if (now.has90 && prev.has90) {
            const float dr[3] = {
                AngleDelta(prev.rot90.v[0], now.rot90.v[0]),
                AngleDelta(prev.rot90.v[1], now.rot90.v[1]),
                AngleDelta(prev.rot90.v[2], now.rot90.v[2]),
            };
            const float max_dr = std::max({std::fabs(dr[0]), std::fabs(dr[1]), std::fabs(dr[2])});
            if (max_dr > 1e-5f && max_dr <= kAngleCutRad) {
                if (u8* p = generated::RamPointer(entry + 0x90u, 12)) {
                    PlacedVec3 pv{entry + 0x90u, {}, {}};
                    std::memcpy(pv.was.v, p, 12);
                    for (int k = 0; k < 3; ++k) pv.placed.v[k] = prev.rot90.v[k] + t * dr[k];
                    std::memcpy(p, pv.placed.v, 12);
                    g_placed_vecs.push_back(pv);
                }
            }
        }
        if (now.hasA0 && prev.hasA0) {
            const float ds[3] = {
                now.scaleA0.v[0] - prev.scaleA0.v[0],
                now.scaleA0.v[1] - prev.scaleA0.v[1],
                now.scaleA0.v[2] - prev.scaleA0.v[2],
            };
            const float max_ds = std::max({std::fabs(ds[0]), std::fabs(ds[1]), std::fabs(ds[2])});
            if (max_ds > 1e-5f && max_ds <= kScaleCutDelta) {
                if (u8* p = generated::RamPointer(entry + 0xA0u, 12)) {
                    PlacedVec3 pv{entry + 0xA0u, {}, {}};
                    std::memcpy(pv.was.v, p, 12);
                    for (int k = 0; k < 3; ++k) pv.placed.v[k] = prev.scaleA0.v[k] + t * ds[k];
                    std::memcpy(p, pv.placed.v, 12);
                    g_placed_vecs.push_back(pv);
                }
            }
        }
    }
}

void RestoreMissionCounters(ps2host::Memory& mem, u32 gp) {
    if (g_saved_freeze_valid && gp >= kRamMin) {
        mem.Write(gp + kGpFreezeCounter, g_saved_freeze, 4);
        g_saved_freeze_valid = false;
    }
    if (g_saved_frame_counter_valid) {
        mem.Write(kGameStateBase + kFrameCounterOffset, g_saved_frame_counter, 4);
        g_saved_frame_counter_valid = false;
    }
}

void LeaveMission(const char* why) {
    PutBackScene();
    if (g_saved_freeze_valid || g_saved_frame_counter_valid) {
        RestoreMissionCounters(ps2host::GuestMemory(), g_gp);
    }
    g_in_mission = false;
    g_skip_step = false;
    g_menu_paused = false;
    g_has_deferred_terrain_build = false;
    g_has_deferred_dynobj = false;
    ResetSnapshots();
    ps2host::HighFpsLeave(why);
}

void PadEdgeOverride(lifted::Context& c) {
    if (g_skip_step && u32(c.r[31]) == kRaMissionPadEdge) return;
    F_00101F10(c);
}

void DynObjBuildOverride(lifted::Context& c) {
    if (g_in_mission && u32(c.r[31]) == kRaMissionDynObjBuild && ps2host::HighFpsActive()) {
        g_has_deferred_dynobj = true;
        return;
    }
    F_0012B5D0(c);
}

void WeatherOverlaySpriteOverride(lifted::Context& c) {
    if (g_in_mission && ps2host::HighFpsActive() && g_stage_fx_has_curr) {
        u32 speed_x = 0;
        u32 speed_y = 0;
        switch (u32(c.r[31])) {
            case kRaStage30Layer1:
                speed_x = 64u;
                speed_y = 2u;
                break;
            case kRaStage30Layer2:
                speed_x = 32u;
                speed_y = 1u;
                break;
            case kRaStage31Layer1:
                speed_x = 12u;
                speed_y = 6u;
                break;
            case kRaStage31Layer2:
                speed_x = 6u;
                speed_y = 3u;
                break;
            default:
                break;
        }
        const u32 xyz_ptr = u32(c.r[5]);
        if (speed_x != 0u && xyz_ptr >= kRamMin && xyz_ptr + 0x20u <= kRamMax) {
            constexpr s64 kPeriodXGs = 640 * 16;  // 0x280 << 4
            constexpr s64 kPeriodYGs = 224 * 16;  // 0xE0 << 4
            const bool smooth = BlendEnabled() && g_stage_fx_has_prev &&
                                g_stage_fx_curr == g_stage_fx_prev + 1u && g_picture_t < 0.9999f;
            const u64 base_step = smooth ? u64(g_stage_fx_prev) : u64(g_stage_fx_curr);
            const double frac_t = smooth ? double(g_picture_t) : 0.0;

            s64 u_gs = (s64((base_step * speed_x) % 640u) * 16 +
                        s64(std::llround(frac_t * double(speed_x) * 16.0))) %
                       kPeriodXGs;
            if (u_gs < 0) u_gs += kPeriodXGs;
            s64 v_gs = (s64((base_step * speed_y) % 224u) * 16 +
                        s64(std::llround(frac_t * double(speed_y) * 16.0))) %
                       kPeriodYGs;
            if (v_gs < 0) v_gs += kPeriodYGs;

            ps2host::Memory& mem = ps2host::GuestMemory();
            mem.Write(xyz_ptr + 0x00u, u32((0x6C0 << 4) - u_gs), 4);
            mem.Write(xyz_ptr + 0x04u, u32((0x6B0 << 4) + v_gs), 4);
            mem.Write(xyz_ptr + 0x10u, u32((0xBC0 << 4) - u_gs), 4);
            mem.Write(xyz_ptr + 0x14u, u32((0x870 << 4) + v_gs), 4);
        }
    }
    F_0010C950(c);
}

void DrawNonStepWeatherOverlay(lifted::Context& c, u32 gp) {
    ps2host::Memory& mem = ps2host::GuestMemory();
    const u32 stage_id = u32(mem.Read(gp + kGpStageId, 4));
    if (stage_id >= kStageHookCount) return;
    const u32 hook = u32(mem.Read(kStageHookTableAddr + stage_id * 4u, 4));
    if (hook != kAddrStage30Weather && hook != kAddrStage31Weather) return;

    const u64 s_v0 = c.r[2], s_v1 = c.r[3], s_a0 = c.r[4], s_a1 = c.r[5], s_a2 = c.r[6], s_a3 = c.r[7],
              s_ra = c.r[31];
    lifted::Call(c, hook, kRaMissionStageHook);
    c.r[2] = s_v0;
    c.r[3] = s_v1;
    c.r[4] = s_a0;
    c.r[5] = s_a1;
    c.r[6] = s_a2;
    c.r[7] = s_a3;
    c.r[31] = s_ra;
}

void GsSyncVOverride(lifted::Context& c) {
    ps2host::HighFpsBlank();
    // The menus get here with a DMA interrupt still to take. Taken inside the wait it puts the loop's old
    // budget back, and the loop spins until the blank instead of sleeping, so take it first (#111).
    lifted::Tick(c, kAddrGsSyncV);
    ps2host::InterruptWait wait;
    F_00281BA0(c);
}

}  // namespace

void HighFpsOnCutsceneSkipStart() {
    if (g_in_mission || ps2host::HighFpsActive()) {
        LeaveMission("cutscene skip");
    }
}

void HighFpsOnVsyncSwap(lifted::Context& c, bool in_mission_loop, bool cutscene_skipping) {
    PutBackScene();
    ps2host::Memory& mem = ps2host::GuestMemory();
    const u32 gp = u32(c.r[28]);
    g_gp = gp;

    if (!in_mission_loop || cutscene_skipping) {
        if (g_in_mission || ps2host::HighFpsActive()) {
            LeaveMission(cutscene_skipping ? "cutscene skip" : "left mission loop");
        }
        return;
    }

    // iLink network multiplayer (game_mode == 1) uses its own packet-lockstep
    // branch inside F_00108338; keep it at 60 Hz.
    const s8 game_mode = s8(mem.Read(kGameStateBase + kGameModeOffset, 1));
    if (game_mode == 1) {
        if (g_in_mission || ps2host::HighFpsActive()) {
            LeaveMission("iLink mode");
        }
        return;
    }

    RestoreMissionCounters(mem, gp);
    g_has_deferred_terrain_build = false;
    g_has_deferred_dynobj = false;
    g_in_mission = true;
}

void HighFpsAfterVsyncSwap(lifted::Context& c, bool in_mission_loop, bool cutscene_skipping) {
    if (!in_mission_loop || cutscene_skipping || !g_in_mission) {
        g_skip_step = false;
        g_menu_paused = false;
        return;
    }

    ps2host::Memory& mem = ps2host::GuestMemory();
    const u32 gp = u32(c.r[28]);

    // Decide whether this picture runs a simulation step. While the in-game F9
    // settings panel is open, pause all simulation steps (at 60 FPS and above)
    // while continuing to render every frame so live setting changes appear in
    // real time beside the side panel.
    const bool menu_paused = ps2host::PcMenuOpen();
    g_menu_paused = menu_paused;
    const int steps = menu_paused ? 0 : ps2host::HighFpsSteps(1, 1);
    if (steps == 0) {
        g_skip_step = true;
        g_saved_freeze = u32(mem.Read(gp + kGpFreezeCounter, 4));
        g_saved_freeze_valid = true;
        // Holding gp+0xFFFFB214 = 1 makes F_00108338 set s6 = 0 and cleanly
        // bypass all simulation steps (AC physics, AI, projectiles, particles,
        // collision, event VM, replay/step counters) while keeping rendering.
        mem.Write(gp + kGpFreezeCounter, 1u, 4);
        g_saved_frame_counter = u32(mem.Read(kGameStateBase + kFrameCounterOffset, 4));
        g_saved_frame_counter_valid = true;
    } else {
        g_skip_step = false;
    }
}

bool HighFpsShouldSkipStep() { return g_skip_step; }

bool HighFpsMenuPaused() { return g_in_mission && g_menu_paused; }

bool HighFpsOnTerrainBuild(lifted::Context& c) {
    if (!g_in_mission || !ps2host::HighFpsActive()) return false;
    // Defer F_0012CA78 until HighFpsOnSceneRender (after PlaceSceneBetween) so
    // its bone+0x40 -> bone+0x00 copies for terrain, enemies, ACs, and AC parts
    // use interpolated poses rather than stale/un-interpolated step matrices.
    g_has_deferred_terrain_build = true;
    const u32 gp = u32(c.r[28]);
    ps2host::GuestMemory().Write(gp + kGpVif1TerrainPtr, 0u, 4);
    return true;
}

bool HighFpsOnSceneRender(lifted::Context& c) {
    if (!g_in_mission) return false;

    const u32 gp = u32(c.r[28]);
    const bool ran_step = !g_skip_step;
    if (ran_step) ++g_step_count;

    // Report actual steps run to the engine's high-FPS tracker.
    ps2host::HighFpsFrameSteps(g_step_count, 1);
    if (ran_step) {
        TakeDownScene(gp);
        ps2host::HighFpsStepped();
    }

    // Update target rate (enters/leaves 120, 144, display, or unlocked).
    ps2host::HighFpsPicture();

    g_picture_ran_step = ran_step;
    g_lock_reticle_stepped_count = 0;
    if (!g_menu_paused) {
        g_picture_t = ps2host::HighFpsActive() ? std::clamp(ps2host::HighFpsPictureTime(), 0.0f, 1.0f) : 1.0f;
    } else if (!ps2host::HighFpsActive()) {
        g_picture_t = 1.0f;
    }

    // Place interpolated camera, objects, bones, booster/effect matrices,
    // FCS/lock-on transforms, and particles before any 3D DMA is kicked.
    if (ps2host::HighFpsActive()) {
        PlaceSceneBetween(g_picture_t);
    }

    // Build and kick the deferred primary VIF1 chain (terrain, enemies, ACs,
    // and AC parts) and dynamic object list now that collision has finished
    // and interpolated transforms are in RAM.
    // Pass `c` directly (never a copy) because LoopHead verifies &c == current->context.
    if (g_has_deferred_terrain_build) {
        g_has_deferred_terrain_build = false;
        const u64 s_v0 = c.r[2], s_v1 = c.r[3], s_a0 = c.r[4], s_a1 = c.r[5], s_a2 = c.r[6], s_a3 = c.r[7],
                  s_ra = c.r[31];
        F_0012CA78(c);
        const u32 terrain_ptr = u32(ps2host::GuestMemory().Read(gp + kGpVif1TerrainPtr, 4));
        if (terrain_ptr != 0u) {
            c.r[4] = u64(terrain_ptr);
            F_0010E1B0(c);
        }
        c.r[2] = s_v0;
        c.r[3] = s_v1;
        c.r[4] = s_a0;
        c.r[5] = s_a1;
        c.r[6] = s_a2;
        c.r[7] = s_a3;
        c.r[31] = s_ra;
    }
    if (g_has_deferred_dynobj) {
        g_has_deferred_dynobj = false;
        const u64 s_v0 = c.r[2], s_v1 = c.r[3], s_a0 = c.r[4], s_a1 = c.r[5], s_ra = c.r[31];
        F_0012B5D0(c);
        c.r[2] = s_v0;
        c.r[3] = s_v1;
        c.r[4] = s_a0;
        c.r[5] = s_a1;
        c.r[31] = s_ra;
    }

    // Run SceneRender. On non-step pictures where the game itself was not in
    // freeze-frame (g_saved_freeze == 0), pass a0 = 1 so F_0012E668 (enemies)
    // and F_0012C628 (ACs & shadows) still render, while preserving the fade
    // state machine (0x002B67D0 + 0x11D..0x120) so fades stay at 60 Hz.
    if (g_skip_step) {
        ps2host::Memory& mem = ps2host::GuestMemory();
        u8 saved_fade[4];
        for (u32 i = 0; i < 4; ++i) saved_fade[i] = u8(mem.Read(kGameStateBase + kMissionStateOffset + i, 1));
        const u64 saved_a0 = c.r[4];
        if (g_saved_freeze == 0u) c.r[4] = 1ull;
        F_0012B600(c);
        c.r[4] = saved_a0;
        for (u32 i = 0; i < 4; ++i) mem.Write(kGameStateBase + kMissionStateOffset + i, saved_fade[i], 1);
    } else {
        F_0012B600(c);
    }

    // All VIF1 DMAs have completed inside F_0012B600; restore canonical RAM
    // immediately before F_0015B198 and the mission event VM (F_001A82A0).
    PutBackScene();

    // On non-step pictures, F_00108338 skips F_0015B198 ($s6 == 0). Most stage
    // hooks scroll persistent VRAM textures and must stay at 60 Hz, but stages
    // 30 (F_0015B4F8) and 31 (F_0015B830, snow) draw fullscreen weather overlays
    // straight to the framebuffer each frame and would flicker if omitted.
    if (g_skip_step && g_saved_freeze == 0u) {
        DrawNonStepWeatherOverlay(c, gp);
    }

    g_picture_ran_step = false;
    return true;
}

bool HighFpsOnLockReticleMain(lifted::Context& c) {
    if (!g_in_mission || !ps2host::HighFpsActive()) return false;

    ps2host::Memory& mem = ps2host::GuestMemory();
    const u32 gp = u32(c.r[28]);
    const u32 slots_base = u32(c.r[4]);
    const u32 count = std::min(u32(c.r[5]), 16u);
    const u32 freeze_before = u32(mem.Read(gp + kGpFreezeCounter, 4));
    const bool genuinely_frozen = g_skip_step ? (g_saved_freeze != 0u) : (freeze_before != 0u);

    if (genuinely_frozen) {
        g_lock_reticle_smooth.clear();
        return false;
    }

    // Advance canonical 60 Hz lock-on reticle smoothing (slot+0x70 / +0x74)
    // once per simulation step using canonical ViewProj and canonical target
    // positions so step frames never mix t-interpolated projections into
    // canonical state and non-step frames never snap to unsmoothed positions.
    bool already_stepped_base = false;
    for (u32 i = 0; i < g_lock_reticle_stepped_count; ++i) {
        if (g_lock_reticle_stepped_bases[i] == slots_base) {
            already_stepped_base = true;
            break;
        }
    }
    if (g_picture_ran_step && !already_stepped_base && slots_base >= kRamMin &&
        slots_base + count * kAcLockSlotStride <= kRamMax) {
        if (g_lock_reticle_stepped_count < 4u) {
            g_lock_reticle_stepped_bases[g_lock_reticle_stepped_count++] = slots_base;
        }
        Mat4 canon_vp{};
        const bool have_vp = g_cam_placed ? (canon_vp = g_cam_was_vp, true) : ReadMat4(kViewProjMatrixAddr, canon_vp);
        if (have_vp) {
            for (u32 i = 0; i < count; ++i) {
                const u32 slot = slots_base + i * kAcLockSlotStride;
                const u32 target = u32(mem.Read(slot, 4));
                const u16 flags = u16(mem.Read(slot + 0x0Eu, 2));
                if (target == 0u || (flags & 0x0Eu) == 0u) {
                    g_lock_reticle_smooth.erase(slot);
                    continue;
                }
                float pos[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                bool have_pos = false;
                const auto it = g_lock_slot_curr.find(slot);
                if (it != g_lock_slot_curr.end() && it->second.target == target && it->second.has30) {
                    std::memcpy(pos, it->second.pos30, 16);
                    have_pos = true;
                } else {
                    have_pos = ReadVec4(slot + 0x30u, pos);
                }
                s32 sx = 0, sy = 0, sz = 0;
                if (!have_pos || !ProjectWorldToGs(canon_vp, pos, sx, sy, sz)) {
                    g_lock_reticle_smooth.erase(slot);
                    continue;
                }
                const s32 raw_x = sx & ~0xF;
                const s32 raw_y = sy & ~0xF;
                const s32 prev_x = s32(mem.Read(slot + 0x70u, 4));
                const s32 prev_y = s32(mem.Read(slot + 0x74u, 4));
                const s32 next_x = StepAc2ReticleSmooth(prev_x, raw_x);
                const s32 next_y = StepAc2ReticleSmooth(prev_y, raw_y);
                mem.Write(slot + 0x70u, u32(next_x), 4);
                mem.Write(slot + 0x74u, u32(next_y), 4);
                g_lock_reticle_smooth[slot] = LockReticleSmooth{target, prev_x, prev_y, next_x, next_y, true};
            }
        }
    }

    // Hold gp+kGpFreezeCounter = 1 across F_00159080 so it skips its internal
    // step-only smoothing mutation and draws at the exact (x, y) returned by
    // F_00123CC8 + HighFpsOnLockReticleProject (keeping widescreen's pivot
    // aligned with the drawn reticle on every frame).
    mem.Write(gp + kGpFreezeCounter, 1u, 4);
    g_in_lock_reticle_main = true;
    F_00159080(c);
    g_in_lock_reticle_main = false;
    mem.Write(gp + kGpFreezeCounter, freeze_before, 4);
    return true;
}

void HighFpsOnLockReticleProject(u32 ra, u32 pos_ptr, u32 out_ptr) {
    if (!g_in_lock_reticle_main || ra != kRaLockReticleProject) return;
    if (pos_ptr < kRamMin + 0x30u || out_ptr == 0u) return;

    ps2host::Memory& mem = ps2host::GuestMemory();
    const s32 px = s32(mem.Read(out_ptr + 0x0u, 4));
    const s32 py = s32(mem.Read(out_ptr + 0x4u, 4));
    const s32 pz = s32(mem.Read(out_ptr + 0x8u, 4));
    if (u32(px) > 0xFFF0u || py < 0 || py > 0xFFF0 || pz < 0) return;

    const u32 slot = pos_ptr - 0x30u;
    const auto it = g_lock_reticle_smooth.find(slot);
    if (it == g_lock_reticle_smooth.end() || !it->second.valid) return;
    const u32 target = u32(mem.Read(slot, 4));
    if (target != it->second.target) return;

    s32 draw_x = it->second.curr_x;
    s32 draw_y = it->second.curr_y;
    if (BlendEnabled() && !g_cam_cut && g_picture_t < 0.9999f) {
        draw_x = s32(std::lround(float(it->second.prev_x) + g_picture_t * float(it->second.curr_x - it->second.prev_x)));
        draw_y = s32(std::lround(float(it->second.prev_y) + g_picture_t * float(it->second.curr_y - it->second.prev_y)));
    }
    draw_x = std::clamp(draw_x & ~0xF, 0, 0xFFF0);
    draw_y = std::clamp(draw_y & ~0xF, 0, 0xFFF0);
    mem.Write(out_ptr + 0x0u, u32(draw_x), 4);
    mem.Write(out_ptr + 0x4u, u32(draw_y), 4);
}

bool HighFpsOnHudRender(lifted::Context& c) {
    if (!g_skip_step) return false;

    // Render the HUD normally on non-step pictures, then restore HUD slot
    // timers/state (0x003C2AA0), the AC HUD flag bits (+0x10) and the mission
    // countdown timer so HUD animations, alerts and the timer stay at 60 Hz.
    u8* slots = generated::RamPointer(kHudSlotsAddr, kHudSlotsBytes);
    std::array<u8, kHudSlotsBytes> saved_slots{};
    if (slots) std::memcpy(saved_slots.data(), slots, kHudSlotsBytes);

    ps2host::Memory& mem = ps2host::GuestMemory();
    const u32 gp = u32(c.r[28]);
    const u32 player = std::min(u32(mem.Read(gp + kGpActivePlayer, 4)), 1u);
    const u32 ac_flag_addr = kAcArrayBase + player * kAcStructStride + 0x10u;
    const u16 saved_ac_flag = u16(mem.Read(ac_flag_addr, 2));
    const u32 saved_timer = u32(mem.Read(gp + kGpMissionTimer, 4));

    F_00115078(c);

    if (slots) std::memcpy(slots, saved_slots.data(), kHudSlotsBytes);
    mem.Write(ac_flag_addr, saved_ac_flag, 2);
    mem.Write(gp + kGpMissionTimer, saved_timer, 4);
    return true;
}

bool HighFpsOnMsgRender(lifted::Context& c) {
    if (!g_skip_step) return false;

    // On non-step pictures, draw the active message box at its current counter
    // without advancing its frame timer or triggering voice lines.
    ps2host::Memory& mem = ps2host::GuestMemory();
    if (s8(mem.Read(kGameStateBase + kMsgHideFlagOffset, 1)) != 0) return true;
    const u8 show = u8(mem.Read(kMessageShowFlagAddr, 1));
    if (show == 0) return true;
    const s16 state = s16(mem.Read(kMessageBoxBase + 0xF8u, 2));
    const s32 counter = s32(mem.Read(kMessageBoxBase + 0xFCu, 4));

    // Dispatch via lifted::Call so widescreen.cpp's MsgBoxDrawOverride and
    // MsgTextDrawOverride (aspect scaling + /255 ST UV fix) run identically on
    // non-step and step pictures instead of flickering between stretched and
    // aspect-corrected layouts.
    const u64 s_v0 = c.r[2], s_v1 = c.r[3], s_a0 = c.r[4], s_a1 = c.r[5], s_a2 = c.r[6], s_a3 = c.r[7], s_ra = c.r[31];
    if (state == 1 || state == 3) {
        c.r[4] = u64(s64(counter));
        lifted::Call(c, kAddrMsgBoxDraw, state == 1 ? 0x00199B74u : 0x00199CB0u);
    } else if (state == 2) {
        c.r[4] = 0x3E7ull;
        lifted::Call(c, kAddrMsgBoxDraw, 0x00199C54u);
        c.r[4] = 0xAAull;
        c.r[5] = 0xA7ull;
        c.r[6] = u64(kMessageBoxBase);
        c.r[7] = u64(s64(counter));
        lifted::Call(c, kAddrMsgTextDraw, 0x00199C68u);
    }
    c.r[2] = s_v0;
    c.r[3] = s_v1;
    c.r[4] = s_a0;
    c.r[5] = s_a1;
    c.r[6] = s_a2;
    c.r[7] = s_a3;
    c.r[31] = s_ra;
    return true;
}

void RegisterHighFpsOverrides() {
    ps2host::HighFpsGame game;
    game.steps_per_blank = 1.0;
    game.default_rate = "60";
    game.adaptive_cap = false;
    game.real_clock_steps = true;
    game.running = 8;
    game.settle = 16;
    game.gone = 30;
    ps2host::HighFpsConfigure(game);

    // sceGsSyncV polls INTC_STAT bit 2 in F_00283590 (0x002835A0) and F_002835C8
    // (0x002835F0); register both as idle loops so the EE sleeps cleanly in
    // capped modes and delivers blanks immediately in unlocked mode.
    ps2host::AddIdleLoop(0x002835A0u);
    ps2host::AddIdleLoop(0x002835F0u);

    ps2host::Override(kAddrPadEdge, PadEdgeOverride, "AC2 high fps: skip pad edge update on non-step pictures");
    ps2host::Override(kAddrWeatherSprite, WeatherOverlaySpriteOverride,
                      "AC2 high fps: interpolate fullscreen stage weather overlays");
    ps2host::Override(kAddrDynObjBuild, DynObjBuildOverride,
                      "AC2 high fps: defer dynamic object list build until interpolated");
    ps2host::Override(kAddrGsSyncV, GsSyncVOverride, "AC2 high fps: blank watchdog and idle wait");
}

}  // namespace ac2
