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
 *     ACs, AC weapon/arm parts, dynamic scene objects, enemies, bone
 *     hierarchies, and active particles/projectiles are interpolated between
 *     the last two simulation steps at ps2host::HighFpsPictureTime().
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
extern void F_0010E1B0(lifted::Context& c);
extern void F_00115078(lifted::Context& c);
extern void F_0012B5D0(lifted::Context& c);
extern void F_0012B600(lifted::Context& c);
extern void F_0012CA78(lifted::Context& c);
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

// GP-relative globals in F_00108338.
constexpr u32 kGpFreezeCounter = 0xFFFFB214u;
constexpr u32 kGpVif1TerrainPtr = 0xFFFFB27Cu;
constexpr u32 kGpAcCount = 0xFFFFB2B4u;
constexpr u32 kGpActivePlayer = 0xFFFFB2B8u;
constexpr u32 kGpSceneObjsPtr = 0xFFFFB2C0u;
constexpr u32 kGpEnemyObjsPtr = 0xFFFFB2C8u;
constexpr u32 kGpMapHeaderPtr = 0xFFFFB2F4u;
constexpr u32 kGpParticleCount = 0xFFFFB354u;

// Call sites inside F_00108338.
constexpr u32 kRaMissionPadEdge = 0x001084E8u;
constexpr u32 kRaMissionDynObjBuild = 0x00108ADCu;

// Function addresses owned directly by high_fps.cpp or dispatched via lifted::Call.
constexpr u32 kAddrPadEdge = 0x00101F10u;
constexpr u32 kAddrDynObjBuild = 0x0012B5D0u;
constexpr u32 kAddrMsgTextDraw = 0x00198D80u;
constexpr u32 kAddrMsgBoxDraw = 0x00199098u;
constexpr u32 kAddrGsSyncV = 0x00281BA0u;

constexpr u32 kRamMin = 0x00100000u;
constexpr u32 kRamMax = 0x01F80000u;
constexpr float kObjectCutDist = 50.0f;
constexpr float kParticleCutDist = 40.0f;

struct Mat4 {
    float m[16];
};

struct Vec3 {
    float v[3];
};

struct ParticleSample {
    u16 id = 0;
    Vec3 pos80{};
    Vec3 pos60{};
    bool has60 = false;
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

// Frame/mission state.
bool g_in_mission = false;
bool g_skip_step = false;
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

// Object, bone, and particle snapshots across the last two simulation steps.
std::unordered_map<u32, Mat4> g_mat_prev, g_mat_curr;
std::unordered_map<u32, Vec3> g_pos_prev, g_pos_curr;
std::unordered_map<u32, ParticleSample> g_part_prev, g_part_curr;

// Placed entity backup for PutBackScene().
std::vector<PlacedMat4> g_placed_mats;
std::vector<PlacedVec3> g_placed_vecs;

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
    g_pos_prev.clear();
    g_pos_curr.clear();
    g_part_prev.clear();
    g_part_curr.clear();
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
    g_pos_prev.swap(g_pos_curr);
    g_pos_curr.clear();

    const s32 ac_count = s32(mem.Read(gp + kGpAcCount, 4));
    if (ac_count > 0) {
        CaptureObjectArray(mem, kAcObjTableAddr, u32(std::min(ac_count, 8)));
        // 6 AC part tables x 2 ACs (0x002CE400..0x002CF5FF); 0x002CF600+ is AC shadows.
        CaptureObjectArray(mem, kAcPartTableAddr, 12u);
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

    // 3. Active particles and projectiles from the render pointer list.
    g_part_prev.swap(g_part_curr);
    g_part_curr.clear();
    const s32 part_count = s32(mem.Read(gp + kGpParticleCount, 4));
    if (part_count > 0) {
        const u32 n = u32(std::min(part_count, 1024));
        for (u32 i = 0; i < n; ++i) {
            const u32 entry = u32(mem.Read(kParticleListAddr + i * 4u, 4));
            if (entry < kParticleMinAddr || entry + 0x90u > kParticleMaxAddr) continue;
            ParticleSample s{};
            s.id = u16(mem.Read(entry, 2));
            if (!ReadVec3(entry + 0x80u, s.pos80) || !ValidVec3(s.pos80)) continue;
            if (ReadVec3(entry + 0x60u, s.pos60) && ValidVec3(s.pos60)) s.has60 = true;
            g_part_curr.emplace(entry, s);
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

    // 3. Object root positions (+0x10, used by shadow projection & HUD lock-on).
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

    // 4. Particles and projectiles (+0x80 and +0x60).
    for (const auto& [entry, now] : g_part_curr) {
        const auto it = g_part_prev.find(entry);
        if (it == g_part_prev.end() || it->second.id != now.id) continue;
        const ParticleSample& prev = it->second;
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

void GsSyncVOverride(lifted::Context& c) {
    ps2host::HighFpsBlank();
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
        return;
    }

    ps2host::Memory& mem = ps2host::GuestMemory();
    const u32 gp = u32(c.r[28]);

    // Decide whether this picture runs a simulation step.
    const int steps = ps2host::HighFpsSteps(1, 1);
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

    // Place interpolated camera, objects, bones, and particles before any 3D
    // DMA is kicked for this picture.
    if (ps2host::HighFpsActive()) {
        PlaceSceneBetween(ps2host::HighFpsPictureTime());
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
    return true;
}

bool HighFpsOnHudRender(lifted::Context& c) {
    if (!g_skip_step) return false;

    // Render the HUD normally on non-step pictures, then restore HUD slot
    // timers/state (0x003C2AA0) and the AC HUD flag bits (+0x10) so HUD
    // animations and alerts stay at exact 60 Hz.
    u8* slots = generated::RamPointer(kHudSlotsAddr, kHudSlotsBytes);
    std::array<u8, kHudSlotsBytes> saved_slots{};
    if (slots) std::memcpy(saved_slots.data(), slots, kHudSlotsBytes);

    ps2host::Memory& mem = ps2host::GuestMemory();
    const u32 gp = u32(c.r[28]);
    const u32 player = std::min(u32(mem.Read(gp + kGpActivePlayer, 4)), 1u);
    const u32 ac_flag_addr = kAcArrayBase + player * kAcStructStride + 0x10u;
    const u16 saved_ac_flag = u16(mem.Read(ac_flag_addr, 2));

    F_00115078(c);

    if (slots) std::memcpy(slots, saved_slots.data(), kHudSlotsBytes);
    mem.Write(ac_flag_addr, saved_ac_flag, 2);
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
    ps2host::Override(kAddrDynObjBuild, DynObjBuildOverride,
                      "AC2 high fps: defer dynamic object list build until interpolated");
    ps2host::Override(kAddrGsSyncV, GsSyncVOverride, "AC2 high fps: blank watchdog and idle wait");
}

}  // namespace ac2
