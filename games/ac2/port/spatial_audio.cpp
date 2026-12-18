/*
 * Armored Core 2: EE-side 3D sound emitter and listener overrides.
 *
 * AC2 manages up to 63 active SE slots at 0x003E6B90 (stride 0x80):
 *   +0x00  s8      active (0 free, 1 active)
 *   +0x01  s8      spatial mode (0 = 2D/finished one-shot, 1 = 3D one-shot,
 *                  2 = 3D tracked, 0x64 = fading out)
 *   +0x04  u32     pos_ptr (guest pointer to live float[3], or slot+0x10)
 *   +0x08  f32     max_distance (audible rolloff radius)
 *   +0x10  f32[3]  inline world position (x, y, z)
 *   +0x36  s16     se_id (0..62, passed as Sony FD message id == slot_idx)
 *
 * All overrides are pure read-only observers around the original lifted
 * functions, so AC2_SOUND_SPU2=1, AC2_SOUND_VM=1, and audio_mode=stereo remain
 * bit-identical.
 */

#include "spatial_audio.h"

#include <cmath>
#include <cstring>

#include "sound/spatial.h"

#include "ps2host/host.h"
#include "ps2host/memory.h"
#include "ps2rt/lifted.h"

extern void F_001979F0(lifted::Context& c);
extern void F_00197E80(lifted::Context& c);
extern void F_00197EF8(lifted::Context& c);
extern void F_001985B8(lifted::Context& c);
extern void F_00198708(lifted::Context& c);
extern void F_00198A90(lifted::Context& c);
extern void F_001AA700(lifted::Context& c);

namespace ac2 {
namespace {

using ac2::sound::spatial::Vec3;

constexpr u32 kGameStateBase = 0x002B67D0u;
constexpr u32 kGameModeOffset = 0x132u;          // 3 = 2P split-screen
constexpr u32 kReplayCamModeOffset = 0x144u;     // 2 = free/spectator camera at 0x003C3580
constexpr u32 kCameraBase = 0x002B6080u;         // stride 0x100 per player
constexpr u32 kSpectatorCameraBase = 0x003C3580u;
constexpr u32 kSeTableBase = 0x003E6B90u;        // 63 slots, stride 0x80
constexpr u32 kSeSlotStride = 0x80u;
constexpr u32 kAmbientPointTable = 0x01D09B20u;  // stride 0x20: pos[3], pad, slot_idx, radius

constexpr u32 kGpActivePlayer = 0xFFFFB2B8u;
constexpr u32 kGpSeReqPtr = 0xFFFFBF64u;
constexpr u32 kGpAmbientPointCount = 0xFFFFBFA4u;

constexpr u32 kRamMin = 0x00100000u;
constexpr u32 kRamMax = 0x01F80000u;

inline bool ValidGuestPtr(u32 addr, u32 bytes) {
    return addr >= kRamMin && addr <= kRamMax - bytes;
}

inline float ReadF32(ps2host::Memory& mem, u32 addr) {
    const u32 bits = u32(mem.Read(addr, 4));
    float v = 0.0f;
    std::memcpy(&v, &bits, 4);
    return v;
}

inline bool ReadVec3(ps2host::Memory& mem, u32 addr, Vec3& out) {
    if (!ValidGuestPtr(addr, 12)) return false;
    const float x = ReadF32(mem, addr + 0x0u);
    const float y = ReadF32(mem, addr + 0x4u);
    const float z = ReadF32(mem, addr + 0x8u);
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return false;
    if (std::fabs(x) > 1e6f || std::fabs(y) > 1e6f || std::fabs(z) > 1e6f) return false;
    out = {x, y, z};
    return true;
}

inline bool IsSplitScreen(ps2host::Memory& mem) {
    return s8(mem.Read(kGameStateBase + kGameModeOffset, 1)) == 3;
}

void UpdateListenerFromGameState(ps2host::Memory& mem, u32 gp) {
    if (IsSplitScreen(mem)) {
        ac2::sound::spatial::UpdateListenerFromAc2Camera({}, 0.0f, 0.0f, false);
        return;
    }
    const s32 replay_cam = s32(mem.Read(kGameStateBase + kReplayCamModeOffset, 4));
    u32 cam_base = kSpectatorCameraBase;
    if (replay_cam != 2) {
        const u32 active_player = ValidGuestPtr(gp + kGpActivePlayer, 4) ? (u32(mem.Read(gp + kGpActivePlayer, 4)) & 1u) : 0u;
        cam_base = kCameraBase + active_player * 0x100u;
    }
    Vec3 eye{};
    if (!ReadVec3(mem, cam_base + 0x10u, eye)) {
        ac2::sound::spatial::UpdateListenerFromAc2Camera({}, 0.0f, 0.0f, false);
        return;
    }
    const float pitch = ReadF32(mem, cam_base + 0x20u);
    const float yaw = ReadF32(mem, cam_base + 0x24u);
    ac2::sound::spatial::UpdateListenerFromAc2Camera(eye, yaw, pitch, true);
}

// F_00197EF8: Play SE from request struct at *(gp + 0xFFFFBF64).
void SePlayOverride(lifted::Context& c) {
    ps2host::Memory& mem = ps2host::GuestMemory();
    const u32 gp = u32(c.r[28]);
    u8 req_mode = 0;
    float req_max_dist = 0.0f;
    Vec3 req_inline_pos{};
    bool has_inline = false;

    if (ValidGuestPtr(gp + kGpSeReqPtr, 4)) {
        const u32 req = u32(mem.Read(gp + kGpSeReqPtr, 4));
        if (ValidGuestPtr(req, 0x20u)) {
            req_mode = u8(mem.Read(req + 0x01u, 1));
            req_max_dist = ReadF32(mem, req + 0x08u);
            has_inline = ReadVec3(mem, req + 0x10u, req_inline_pos);
        }
    }

    F_00197EF8(c);

    const s32 slot = s32(c.r[2]);
    if (slot < 0 || slot >= s32(ac2::sound::spatial::kSeSlotCount)) return;

    const bool is_3d = (req_mode == 1 || req_mode == 2) && !IsSplitScreen(mem);
    if (!is_3d) {
        ac2::sound::spatial::OnSlotTriggered(u32(slot), false, false, 0, {}, 0.0f);
        return;
    }

    const u32 slot_addr = kSeTableBase + u32(slot) * kSeSlotStride;
    const u32 pos_ptr = u32(mem.Read(slot_addr + 0x04u, 4));
    Vec3 pos{};
    if (!ReadVec3(mem, pos_ptr, pos)) {
        if (has_inline) pos = req_inline_pos;
        else {
            ac2::sound::spatial::OnSlotTriggered(u32(slot), false, false, 0, {}, 0.0f);
            return;
        }
    }
    ac2::sound::spatial::OnSlotTriggered(u32(slot), true, req_mode == 2, pos_ptr, pos, req_max_dist);
}

// F_001985B8: Play 2D/UI SE (always non-spatial).
void SePlay2dOverride(lifted::Context& c) {
    F_001985B8(c);
    const s32 slot = s32(c.r[2]);
    if (slot >= 0 && slot < s32(ac2::sound::spatial::kSeSlotCount)) {
        ac2::sound::spatial::OnSlotTriggered(u32(slot), false, false, 0, {}, 0.0f);
    }
}

// F_001979F0: Per-frame 3D SE update.
void SeUpdateOverride(lifted::Context& c) {
    ac2::sound::spatial::SyncModeFromSettings();
    const u32 gp = u32(c.r[28]);
    ps2host::Memory& mem = ps2host::GuestMemory();
    UpdateListenerFromGameState(mem, gp);
    F_001979F0(c);

    // Refresh live world positions for active 3D SE slots.
    for (u32 slot = 0; slot < ac2::sound::spatial::kSeSlotCount; ++slot) {
        const u32 slot_addr = kSeTableBase + slot * kSeSlotStride;
        if (u8(mem.Read(slot_addr + 0x00u, 1)) == 0) continue;
        const ac2::sound::spatial::SeSlotInfo info = ac2::sound::spatial::GetSlot(slot);
        if (!info.is_3d) continue;
        const u32 pos_ptr = info.pos_ptr ? info.pos_ptr : u32(mem.Read(slot_addr + 0x04u, 4));
        Vec3 live_pos{};
        if (ReadVec3(mem, pos_ptr, live_pos)) {
            ac2::sound::spatial::OnSlotUpdated(slot, live_pos);
        }
    }
}

// F_00198A90: Explicit world position update for a mode-2 SE slot.
void SeSetPosOverride(lifted::Context& c) {
    const u32 slot = u32(c.r[4]);
    F_00198A90(c);
    if (slot >= ac2::sound::spatial::kSeSlotCount) return;
    ps2host::Memory& mem = ps2host::GuestMemory();
    const u32 slot_addr = kSeTableBase + slot * kSeSlotStride;
    Vec3 pos{};
    if (ReadVec3(mem, slot_addr + 0x10u, pos)) {
        ac2::sound::spatial::OnSlotUpdated(slot, pos);
    }
}

// F_00198708: Stop or fade out a single SE slot.
void SeStopOverride(lifted::Context& c) {
    const u32 slot = u32(c.r[4]);
    const u32 fade = u32(c.r[5]);
    F_00198708(c);
    if (slot < ac2::sound::spatial::kSeSlotCount && fade == 0) {
        ac2::sound::spatial::OnSlotStopped(slot);
    }
}

// F_00197E80: Stop all SE slots (scene/menu transition).
void SeStopAllOverride(lifted::Context& c) {
    F_00197E80(c);
    ac2::sound::spatial::OnAllSlotsStopped();
    ac2::sound::spatial::UpdateListenerFromAc2Camera({}, 0.0f, 0.0f, false);
}

// F_001AA700: Stage 3D ambient point emitters (0x01D09B20, stride 0x20).
// Aggregates multiple stage ambient points sharing one SE slot by energy weight
// so turbines, waterfalls, and generators localize in 3D surround.
void AmbientPointUpdateOverride(lifted::Context& c) {
    const u32 gp = u32(c.r[28]);
    F_001AA700(c);

    ps2host::Memory& mem = ps2host::GuestMemory();
    if (IsSplitScreen(mem) || !ValidGuestPtr(gp + kGpAmbientPointCount, 4)) return;
    const s32 count = s32(mem.Read(gp + kGpAmbientPointCount, 4));
    if (count <= 0 || count > 128) return;

    const ac2::sound::spatial::ListenerPose listener = ac2::sound::spatial::CurrentListener();
    if (!listener.valid) return;

    float wx = 0.0f, wy = 0.0f, wz = 0.0f, wsum = 0.0f;
    s32 target_slot = -1;
    for (s32 i = 0; i < count; ++i) {
        const u32 entry = kAmbientPointTable + u32(i) * 0x20u;
        Vec3 p{};
        if (!ReadVec3(mem, entry, p)) continue;
        target_slot = s32(mem.Read(entry + 0x10u, 4));
        const float radius = ReadF32(mem, entry + 0x14u);
        if (!std::isfinite(radius) || radius <= 1e-3f) continue;
        const float dx = p.x - listener.origin_ac2.x;
        const float dy = p.y - listener.origin_ac2.y;
        const float dz = p.z - listener.origin_ac2.z;
        const float d2 = dx * dx + dy * dy + dz * dz;
        const float r2 = radius * radius;
        if (d2 >= r2) continue;
        const float weight = (r2 - d2) / r2;
        wx += p.x * weight;
        wy += p.y * weight;
        wz += p.z * weight;
        wsum += weight;
    }

    if (target_slot >= 0 && target_slot < s32(ac2::sound::spatial::kSeSlotCount) && wsum > 1e-5f) {
        const Vec3 avg{wx / wsum, wy / wsum, wz / wsum};
        const ac2::sound::spatial::SeSlotInfo cur = ac2::sound::spatial::GetSlot(u32(target_slot));
        if (!cur.is_3d) {
            ac2::sound::spatial::OnSlotTriggered(u32(target_slot), true, true, 0, avg, 0.0f);
        } else {
            ac2::sound::spatial::OnSlotUpdated(u32(target_slot), avg);
        }
    }
}

}  // namespace

void RegisterSpatialAudioOverrides() {
    ac2::sound::spatial::InitFromSettings();
    ps2host::Override(0x00197EF8u, SePlayOverride, "AC2 3D audio: capture SE slot world position");
    ps2host::Override(0x001985B8u, SePlay2dOverride, "AC2 3D audio: mark 2D/UI SE slots non-spatial");
    ps2host::Override(0x001979F0u, SeUpdateOverride, "AC2 3D audio: update listener camera and tracked SE positions");
    ps2host::Override(0x00198A90u, SeSetPosOverride, "AC2 3D audio: track explicit SE position updates");
    ps2host::Override(0x00198708u, SeStopOverride, "AC2 3D audio: clear stopped SE slot metadata");
    ps2host::Override(0x00197E80u, SeStopAllOverride, "AC2 3D audio: reset SE slots on scene change");
    ps2host::Override(0x001AA700u, AmbientPointUpdateOverride, "AC2 3D audio: spatialize stage ambient point emitters");
}

}  // namespace ac2
