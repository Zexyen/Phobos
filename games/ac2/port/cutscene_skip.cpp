/*
 * Armored Core 2: skip in-game mission dialogue cutscenes by pressing Start.
 *
 * In AC2's single-player mission loop (F_00108338), scripted cutscenes run in
 * the mission event VM (F_001A82A0) with player input locked via OP_123(0) or
 * OP_128 (0x002B67D0 + 0x11C != 0) while F_00108C88 ignores Start so the pause
 * menu cannot open. Because multiple parallel scripts coordinate camera cuts,
 * dialogue (F_00199780 -> 0x003E8C80), BGM transitions, AC animation, and
 * enemy activation through shared variables and frame waits, simply unlocking
 * input or killing a script would leave the camera stuck or enemies unspawned.
 *
 * Instead, on a Start rising edge while a mission cutscene is active:
 *   1. Stop any currently playing cutscene voice and clear the message box.
 *   2. At the next clean frame boundary (F_0010A8B8), enter headless
 *      fast-forward: run the full game simulation, AI, physics, camera, and
 *      event script VM at native CPU speed while skipping VSync, 3D/HUD/UI
 *      rendering, and cutscene dialogue/SFX queueing (preserving BGM changes
 *      and fade-counter progression).
 *   3. At the first frame boundary where player control returns (or mission
 *      end begins), resume normal rendering and suppress Start until released
 *      so the skip press never opens the pause menu.
 */

#include "cutscene_skip.h"
#include "high_fps.h"
#include "widescreen.h"

#include "ps2host/host.h"
#include "ps2host/memory.h"
#include "ps2host/run.h"

extern void F_0010A8B8(lifted::Context& c);
extern void F_001102F8(lifted::Context& c);
extern void F_0012CA78(lifted::Context& c);
extern void F_00277438(lifted::Context& c);
extern void F_00108C88(lifted::Context& c);
extern void F_00196F38(lifted::Context& c);
extern void F_00197748(lifted::Context& c);
extern void F_0012B600(lifted::Context& c);
extern void F_00115078(lifted::Context& c);
extern void F_00199AF8(lifted::Context& c);
extern void F_00199780(lifted::Context& c);
extern void F_00197EF8(lifted::Context& c);
extern void F_001AB248(lifted::Context& c);
extern void F_00198708(lifted::Context& c);
extern void F_00199AA8(lifted::Context& c);
extern void F_001978D0(lifted::Context& c);

namespace ac2 {
namespace {

constexpr u32 kGameStateBase = 0x002B67D0u;
constexpr u32 kInputLockedOffset = 0x11Cu;
constexpr u32 kMissionStateOffset = 0x11Du;
constexpr u32 kFadeCounterOffset = 0x11Eu;
constexpr u32 kFadeStepOffset = 0x120u;
constexpr u32 kMissionExitOffset = 0x122u;
constexpr u32 kMissionEndFlagOffset = 0x126u;
constexpr u32 kGameModeOffset = 0x132u;

// HUD[27] (F_0011D838) active flag: used by the short Arena/VS countdown banner.
constexpr u32 kHudStartBannerAddr = 0x003C3160u;

// In-game orange MESSAGE box state (F_00199AF8 / F_00199780).
constexpr u32 kMessageBoxBase = 0x003E8C80u;
constexpr u32 kMessageVoiceSlotOffset = 0x10Cu;

// GP-relative pointer to the terrain VIF1 DMA list built by F_0012CA78.
constexpr u32 kGpVif1TerrainPtrOffset = 0xFFFFB27Cu;

// PS2 DualShock 2 Start button bit (1 << 3).
constexpr u32 kStartButtonMask = 0x8u;

// F_00197EF8 returns 0x52 when no SFX voice channel is allocated.
constexpr u64 kNoSfxChannel = 0x52ull;

// Safety cap (~200 seconds at 60 fps) so a malformed state can never hang.
constexpr u32 kMaxSkipFrames = 12000u;

// Call sites inside the live single-player mission loop (F_00108338).
constexpr u32 kRaMissionVsync = 0x00108458u;
constexpr u32 kRaMissionGsSetup = 0x00108480u;
constexpr u32 kRaMissionTerrainBuild = 0x00108494u;
constexpr u32 kRaMissionPadUpdate = 0x001084DCu;
constexpr u32 kRaMissionPauseCheck = 0x0010883Cu;
constexpr u32 kRaMissionSoundTick = 0x00108ACCu;
constexpr u32 kRaMissionBgmPoll = 0x00108AD4u;
constexpr u32 kRaMissionSceneRender = 0x00108B04u;
constexpr u32 kRaMissionHudRender = 0x00108B6Cu;
constexpr u32 kRaMissionMsgRender = 0x00108BA8u;

// Function addresses.
constexpr u32 kAddrVsyncSwap = 0x0010A8B8u;
constexpr u32 kAddrGsSetup = 0x001102F8u;
constexpr u32 kAddrTerrainBuild = 0x0012CA78u;
constexpr u32 kAddrPadUpdate = 0x00277438u;
constexpr u32 kAddrPauseCheck = 0x00108C88u;
constexpr u32 kAddrSoundTick = 0x00196F38u;
constexpr u32 kAddrBgmPoll = 0x00197748u;
constexpr u32 kAddrSceneRender = 0x0012B600u;
constexpr u32 kAddrHudRender = 0x00115078u;
constexpr u32 kAddrMsgRender = 0x00199AF8u;
constexpr u32 kAddrQueueDialogMsg = 0x00199780u;
constexpr u32 kAddrAllocSfxVoice = 0x00197EF8u;
constexpr u32 kAddrOpBgmFadeOut = 0x001AB248u;

bool g_skip_requested = false;
bool g_skipping = false;
bool g_suppress_start = false;
u32 g_skip_frames = 0;

void ResetSkipState() {
    g_skip_requested = false;
    g_skipping = false;
    g_suppress_start = false;
    g_skip_frames = 0;
}

bool IsCutsceneActive(ps2host::Memory& mem) {
    const s8 game_mode = s8(mem.Read(kGameStateBase + kGameModeOffset, 1));
    if (game_mode != 0) return false;
    const u8 mission_exit = u8(mem.Read(kGameStateBase + kMissionExitOffset, 1));
    if (mission_exit != 0) return false;
    const s8 mission_end = s8(mem.Read(kGameStateBase + kMissionEndFlagOffset, 1));
    if (mission_end != 0) return false;
    const u8 mission_state = u8(mem.Read(kGameStateBase + kMissionStateOffset, 1));
    if (u8(mission_state - 3u) < 3u) return false;  // states 3, 4, 5 = mission ending
    const s8 input_locked = s8(mem.Read(kGameStateBase + kInputLockedOffset, 1));
    if (input_locked == 0) return false;
    const u8 start_banner = u8(mem.Read(kHudStartBannerAddr, 1));
    if (start_banner != 0) return false;
    return true;
}

void StopActiveDialogueMessage(lifted::Context& c) {
    ps2host::Memory& mem = ps2host::GuestMemory();
    const s32 voice_slot = s32(mem.Read(kMessageBoxBase + kMessageVoiceSlotOffset, 4));
    if (voice_slot > 0) {
        lifted::Context stop_ctx = c;
        stop_ctx.r[4] = u64(u32(voice_slot - 1));
        stop_ctx.r[5] = 0ull;
        F_00198708(stop_ctx);
    }
    lifted::Context clear_ctx = c;
    F_00199AA8(clear_ctx);
}

void VsyncSwapOverride(lifted::Context& c) {
    const u32 ra = u32(c.r[31]);
    if (ra != kRaMissionVsync) {
        // Left the single-player mission loop (menus, pause, loading, VS): clear state.
        HighFpsOnVsyncSwap(c, false, false);
        ResetSkipState();
        WidescreenOnFrame();
        F_0010A8B8(c);
        return;
    }

    ps2host::Memory& mem = ps2host::GuestMemory();
    if (g_skip_requested) {
        g_skip_requested = false;
        if (IsCutsceneActive(mem)) {
            HighFpsOnCutsceneSkipStart();
            g_skipping = true;
            g_skip_frames = 0;
        }
    }

    if (g_skipping) {
        if (!IsCutsceneActive(mem) || g_skip_frames >= kMaxSkipFrames ||
            ps2host::StopRequested().load() || ps2host::WindowClosed()) {
            g_skipping = false;
            g_skip_frames = 0;
            HighFpsOnVsyncSwap(c, true, false);
            WidescreenOnFrame();
            F_0010A8B8(c);
            HighFpsAfterVsyncSwap(c, true, false);
            return;
        }
        ++g_skip_frames;
        if ((g_skip_frames & 0xFFu) == 0u) {
            ps2host::KeepWindowAnswering();
        }
        return;
    }

    HighFpsOnVsyncSwap(c, true, false);
    WidescreenOnFrame();
    F_0010A8B8(c);
    HighFpsAfterVsyncSwap(c, true, false);
}

void GsSetupOverride(lifted::Context& c) {
    if (g_skipping && u32(c.r[31]) == kRaMissionGsSetup) return;
    F_001102F8(c);
}

void TerrainBuildOverride(lifted::Context& c) {
    if (u32(c.r[31]) == kRaMissionTerrainBuild) {
        if (g_skipping) {
            const u32 gp = u32(c.r[28]);
            ps2host::GuestMemory().Write(gp + kGpVif1TerrainPtrOffset, 0u, 4);
            return;
        }
        if (HighFpsOnTerrainBuild(c)) return;
    }
    F_0012CA78(c);
}

void PadUpdateOverride(lifted::Context& c) {
    if ((g_skipping || HighFpsShouldSkipStep()) && u32(c.r[31]) == kRaMissionPadUpdate) return;
    F_00277438(c);
}

void PauseCheckOverride(lifted::Context& c) {
    if (u32(c.r[31]) != kRaMissionPauseCheck) {
        F_00108C88(c);
        return;
    }

    if (g_skipping || HighFpsShouldSkipStep()) {
        c.r[2] = 0ull;
        return;
    }

    ps2host::Memory& mem = ps2host::GuestMemory();
    const u32 buttons_ptr = u32(c.r[4]);
    const u32 inv_prev_ptr = u32(c.r[5]);
    const u32 buttons = u32(mem.Read(buttons_ptr, 4));
    const u32 inv_prev = u32(mem.Read(inv_prev_ptr, 4));

    if (!g_skip_requested && !ps2host::PcMenuOpen() && IsCutsceneActive(mem)) {
        const bool start_rising = ((buttons & kStartButtonMask) != 0u) && ((inv_prev & kStartButtonMask) != 0u);
        if (start_rising) {
            StopActiveDialogueMessage(c);
            g_skip_requested = true;
            g_suppress_start = true;
        }
    }

    if (g_suppress_start) {
        if ((buttons & kStartButtonMask) == 0u) {
            g_suppress_start = false;
        } else {
            // Mask Start only for F_00108C88, then restore so F_00108338 still records it in inv_prev.
            mem.Write(buttons_ptr, buttons & ~kStartButtonMask, 4);
            F_00108C88(c);
            mem.Write(buttons_ptr, buttons, 4);
            return;
        }
    }

    F_00108C88(c);
}

void SoundTickOverride(lifted::Context& c) {
    if ((g_skipping || HighFpsShouldSkipStep()) && u32(c.r[31]) == kRaMissionSoundTick) return;
    F_00196F38(c);
}

void BgmPollOverride(lifted::Context& c) {
    if ((g_skipping || HighFpsShouldSkipStep()) && u32(c.r[31]) == kRaMissionBgmPoll) return;
    F_00197748(c);
}

void SceneRenderOverride(lifted::Context& c) {
    if (u32(c.r[31]) != kRaMissionSceneRender) {
        F_0012B600(c);
        return;
    }
    if (!g_skipping) {
        if (HighFpsOnSceneRender(c)) return;
        F_0012B600(c);
        return;
    }

    // Advance only the fade state machine (mirroring F_0012B600) so script waits
    // on FADE_IN / FADE_OUT / WHITE_FADE complete on the exact same frame.
    ps2host::Memory& mem = ps2host::GuestMemory();
    const s8 state = s8(mem.Read(kGameStateBase + kMissionStateOffset, 1));
    if (state == 0) {
        mem.Write(kGameStateBase + kFadeCounterOffset, 0u, 2);
        return;
    }
    if (state == 1 || state == 2 || state == 6) {
        const u16 counter = u16(mem.Read(kGameStateBase + kFadeCounterOffset, 2));
        const s32 step = s8(mem.Read(kGameStateBase + kFadeStepOffset, 1));
        const s16 next = s16(s32(counter) + step);
        if (next < 255) {
            mem.Write(kGameStateBase + kFadeCounterOffset, u16(next), 2);
        } else {
            if (state == 1) {
                mem.Write(kGameStateBase + kMissionStateOffset, 0u, 1);
            }
            mem.Write(kGameStateBase + kFadeCounterOffset, 0xFFu, 2);
        }
        return;
    }

    // Unexpected mission-ending state: run original handler.
    F_0012B600(c);
}

void HudRenderOverride(lifted::Context& c) {
    if (u32(c.r[31]) == kRaMissionHudRender) {
        if (g_skipping) return;
        if (HighFpsOnHudRender(c)) return;
    }
    F_00115078(c);
}

void MsgRenderOverride(lifted::Context& c) {
    if (u32(c.r[31]) == kRaMissionMsgRender) {
        if (g_skipping) return;
        if (HighFpsOnMsgRender(c)) return;
    }
    F_00199AF8(c);
}

void QueueDialogMsgOverride(lifted::Context& c) {
    if (g_skipping || g_skip_requested) return;
    F_00199780(c);
}

void AllocSfxVoiceOverride(lifted::Context& c) {
    if (g_skipping) {
        c.r[2] = kNoSfxChannel;
        return;
    }
    F_00197EF8(c);
}

void OpBgmFadeOutOverride(lifted::Context& c) {
    if (!g_skipping) {
        F_001AB248(c);
        return;
    }

    // Preserve exact 60-frame timing of OP_55 without issuing 59 intermediate
    // SIF volume-ramp RPCs; stop the BGM on frame 60 just like F_001AB248.
    ps2host::Memory& mem = ps2host::GuestMemory();
    const u32 slot = u32(c.r[4]);
    if (mem.Read(slot + 0x84u, 4) == 0u) {
        mem.Write(slot + 0x84u, 1u, 4);
        mem.Write(slot + 0x8Cu, 0u, 4);
    }
    const s32 count = s32(mem.Read(slot + 0x8Cu, 4)) + 1;
    mem.Write(slot + 0x8Cu, u32(count), 4);
    if (count >= 60) {
        lifted::Context stop_ctx = c;
        F_001978D0(stop_ctx);
        mem.Write(slot, 0u, 4);
    }
}

}  // namespace

void RegisterCutsceneSkipOverrides() {
    ps2host::Override(kAddrVsyncSwap, VsyncSwapOverride, "AC2 cutscene skip: frame boundary and fast-forward");
    ps2host::Override(kAddrGsSetup, GsSetupOverride, "AC2 cutscene skip: omit GS setup while skipping");
    ps2host::Override(kAddrTerrainBuild, TerrainBuildOverride, "AC2 cutscene skip: omit terrain VIF1 build while skipping");
    ps2host::Override(kAddrPadUpdate, PadUpdateOverride, "AC2 cutscene skip: omit pad poll while skipping");
    ps2host::Override(kAddrPauseCheck, PauseCheckOverride, "AC2 cutscene skip: Start trigger and pause suppression");
    ps2host::Override(kAddrSoundTick, SoundTickOverride, "AC2 cutscene skip: omit sound tick while skipping");
    ps2host::Override(kAddrBgmPoll, BgmPollOverride, "AC2 cutscene skip: omit BGM poll while skipping");
    ps2host::Override(kAddrSceneRender, SceneRenderOverride, "AC2 cutscene skip: advance fades without 3D render");
    ps2host::Override(kAddrHudRender, HudRenderOverride, "AC2 cutscene skip: omit HUD render while skipping");
    ps2host::Override(kAddrMsgRender, MsgRenderOverride, "AC2 cutscene skip: omit dialogue box while skipping");
    ps2host::Override(kAddrQueueDialogMsg, QueueDialogMsgOverride, "AC2 cutscene skip: suppress cutscene dialogue messages");
    ps2host::Override(kAddrAllocSfxVoice, AllocSfxVoiceOverride, "AC2 cutscene skip: suppress cutscene SFX while skipping");
    ps2host::Override(kAddrOpBgmFadeOut, OpBgmFadeOutOverride, "AC2 cutscene skip: fast BGM fade-out without RPC spam");
}

}  // namespace ac2
