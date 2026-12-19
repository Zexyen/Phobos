#pragma once
/*
 * Armored Core 2: high frame rate and unlocked frame rate support (60, 120,
 * 144, display refresh, and unlocked).
 *
 * AC2 runs a fixed 60 Hz simulation in its mission/arena loop (F_00108338).
 * Above 60 FPS (or unlocked), the simulation still steps at exact 59.94 Hz
 * while in-between pictures interpolate the camera (View / InvView / ViewProj
 * rebuilt from world eye position and orthonormal rotation), ACs, AC parts,
 * enemies, scene objects, bone hierarchies, and active particles/projectiles,
 * then restore canonical RAM immediately after 3D rendering so physics,
 * collision, and event scripts never see interpolated values.
 */

#include <cstdint>

namespace lifted {
struct Context;
}

namespace ac2 {

void RegisterHighFpsOverrides();

// Hooks invoked from cutscene_skip.cpp's shared mission-loop overrides so
// there are no conflicting overrides on the same guest addresses.
void HighFpsOnVsyncSwap(lifted::Context& c, bool in_mission_loop, bool cutscene_skipping);
void HighFpsAfterVsyncSwap(lifted::Context& c, bool in_mission_loop, bool cutscene_skipping);
bool HighFpsShouldSkipStep();
bool HighFpsMenuPaused();
bool HighFpsOnTerrainBuild(lifted::Context& c);
bool HighFpsOnSceneRender(lifted::Context& c);
bool HighFpsOnHudRender(lifted::Context& c);
bool HighFpsOnMsgRender(lifted::Context& c);
void HighFpsOnCutsceneSkipStart();

// Hooks invoked from widescreen.cpp's shared lock-on reticle overrides
// (F_00159080 and F_00123CC8) so both widescreen pivot capture and high-FPS
// reticle smoothing compose cleanly without conflicting overrides.
bool HighFpsOnLockReticleMain(lifted::Context& c);
void HighFpsOnLockReticleProject(std::uint32_t ra, std::uint32_t pos_ptr, std::uint32_t out_ptr);

}  // namespace ac2
