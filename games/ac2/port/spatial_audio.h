/*
 * Armored Core 2: EE-side 3D sound emitter and listener overrides.
 *
 * Hooks AC2's SE manager (0x003E6B90, 63 slots) to feed live 3D world
 * coordinates and camera listener orientation into ac2::sound::spatial without
 * altering any guest EE state.
 */

#ifndef AC2_PORT_SPATIAL_AUDIO_H
#define AC2_PORT_SPATIAL_AUDIO_H

namespace ac2 {

void RegisterSpatialAudioOverrides();

}  // namespace ac2

#endif  /* AC2_PORT_SPATIAL_AUDIO_H */
