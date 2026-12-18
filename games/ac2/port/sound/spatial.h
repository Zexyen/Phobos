/*
 * 3D spatial audio and surround sound engine for Armored Core 2 (Steam Audio).
 *
 * Bridges AC2's EE 3D SE system (0x003E6B90, 63 slots) and camera/listener
 * transform (0x002B6080 / 0x003C3580 / 0x002B5A00) to the native 48 kHz host
 * mixer (mixer.cpp), supporting four output modes:
 *   - Stereo (Original): exact original 2-channel SPU2-equivalent mix.
 *   - Headphones (3D HRTF): Steam Audio binaural HRTF (2ch).
 *   - 5.1 Surround: Steam Audio 5.1 speaker panning + LFE + surround reverb (6ch).
 *   - 7.1 Surround: Steam Audio 7.1 speaker panning + LFE + surround reverb (8ch).
 *
 * Steam Audio (libphonon.so / phonon.dll) is loaded dynamically at runtime so
 * executables carry no new DT_NEEDED / PE imports and fall back gracefully to
 * built-in 3D VBAP/stereo panning if the shared library is absent.
 *
 * Coordinate convention:
 *   AC2 world space is right-handed Y-down (+X right, +Y down, +Z forward).
 *   Steam Audio world space is right-handed Y-up (+X right, +Y up, -Z ahead).
 *   Mapping (x, y, z) -> (x, -y, -z) is a proper 180-degree X rotation
 *   (determinant +1) that preserves all distances, angles, and handedness.
 */

#ifndef AC2_PORT_SOUND_SPATIAL_H
#define AC2_PORT_SOUND_SPATIAL_H

#include <array>
#include <string>

#include "ps2rt/types.h"

namespace ac2::sound::spatial {

constexpr u32 kSeSlotCount = 63;       // AC2 active SE slots at 0x003E6B90 (0..62)
constexpr u32 kVoiceCount = 48;        // 2 SPU2 cores x 24 voices
constexpr u32 kSampleRate = 48000;
constexpr u32 kFrameSize = 256;        // 5.33 ms per Steam Audio processing block
constexpr u32 kMaxChannels = 8;        // Up to 7.1 surround

enum class AudioMode : u8 {
    Stereo = 0,       // Original 2-channel stereo mix (legacy s16 path)
    Hrtf = 1,         // Steam Audio binaural HRTF for headphones (2ch)
    Surround51 = 2,   // Steam Audio 5.1 speaker surround (6ch: FL,FR,FC,LFE,BL,BR)
    Surround71 = 3,   // Steam Audio 7.1 speaker surround (8ch: FL,FR,FC,LFE,BL,BR,SL,SR)
};

struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

struct ListenerPose {
    Vec3 origin_ac2;   // Camera eye in AC2 world coordinates
    Vec3 ahead_ac2;    // Unit look-ahead direction in AC2 world
    Vec3 up_ac2;       // Unit up direction in AC2 world (level = 0, -1, 0)
    Vec3 right_ac2;    // Unit right direction in AC2 world
    bool valid = false;
};

struct SeSlotInfo {
    bool is_3d = false;      // True for mode 1 (one-shot 3D) and mode 2 (continuous 3D)
    bool tracked = false;    // True when pos_ptr should be re-read each frame
    u32 pos_ptr = 0;         // Guest RAM address of live float[3] position (0 if inline)
    Vec3 pos_ac2;            // Last known world position in AC2 coordinates
    float max_dist = 0.0f;   // AC2 audible radius
    u32 generation = 0;      // Incremented on each new trigger of this slot
};

/* Mode management & settings integration ("audio_mode" in pc_settings.ini). */
AudioMode ParseAudioMode(const std::string& value);
const char* AudioModeName(AudioMode mode);
u32 OutputChannelsForMode(AudioMode mode);

void InitFromSettings();
AudioMode ActiveMode();
void SetAudioMode(AudioMode mode);
void SyncModeFromSettings();
bool SteamAudioLoaded();

/* EE-side 3D sound hooks and listener pose updates (EE host thread). */
void ResetSceneState();
void UpdateListener(const ListenerPose& pose);
void UpdateListenerFromAc2Camera(Vec3 eye_ac2, float yaw_rad, float pitch_rad, bool valid);
ListenerPose CurrentListener();

void OnSlotTriggered(u32 slot, bool is_3d, bool tracked, u32 pos_ptr, Vec3 pos_ac2, float max_dist);
void OnSlotUpdated(u32 slot, Vec3 pos_ac2);
void OnSlotStopped(u32 slot);
void OnAllSlotsStopped();
SeSlotInfo GetSlot(u32 slot);

/* Convert a world-space source position in AC2 coordinates into a listener-
   relative unit direction in Steam Audio coordinates (+X right, +Y up, -Z ahead)
   plus the Euclidean distance in AC2 world units. */
Vec3 ComputeRelativeDirection(const ListenerPose& listener, Vec3 source_ac2, float& out_distance);

/* Register EE overrides that observe AC2's 3D SE manager (0x00197EF8,
   0x001979F0, 0x001985B8, 0x00197E80, 0x00198708, 0x00198A90, 0x001AA700). */
void RegisterSpatialOverrides();

/* Steam Audio DSP processor owned by the native mixer (EE host thread only).
   Processes one kFrameSize-sample mono block per active 3D voice and mixes it
   into the planar output buffer for the active AudioMode. */
class SpatialProcessor {
public:
    SpatialProcessor();
    ~SpatialProcessor();
    SpatialProcessor(const SpatialProcessor&) = delete;
    SpatialProcessor& operator=(const SpatialProcessor&) = delete;

    /* Ensure Steam Audio resources match `mode`. Safe to call every block. */
    void Configure(AudioMode mode);

    /* Reset per-voice overlap-add / panning filter state on KeyOn. */
    void ResetVoice(u32 voice_index);

    /* Reset all voices and LFE filter state (on mixer Init/Reset). */
    void ResetAll();

    /* Process a single 3D voice's mono block (`kFrameSize` samples) at
       listener-relative unit direction `dir` and world distance `distance`,
       accumulating into `out_planar[0..out_channels-1][0..kFrameSize-1]` and
       `lfe_accum[0..kFrameSize-1]`. Returns true if the effect still has
       internal tail remaining (e.g. HRTF convolution tail). */
    bool ProcessVoice(u32 voice_index, const float* mono_in, Vec3 dir, float distance,
                      float out_planar[kMaxChannels][kFrameSize], float lfe_accum[kFrameSize]);

    /* Drain any remaining HRTF tail on an inactive voice into `out_planar`. */
    bool DrainVoiceTail(u32 voice_index, float out_planar[kMaxChannels][kFrameSize]);

    /* Apply 95 Hz 2nd-order Butterworth LPF to `lfe_in` and write to `lfe_out`. */
    void FilterLfe(const float lfe_in[kFrameSize], float lfe_out[kFrameSize]);

    bool HasTail(u32 voice_index) const;
    AudioMode ConfiguredMode() const { return mode_; }
    bool UsingSteamAudio() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
    AudioMode mode_ = AudioMode::Stereo;
    // 2nd-order Butterworth LPF state for LFE (95 Hz @ 48 kHz, double precision
    // to keep low-frequency poles near z=1 numerically exact).
    double lfe_z1_ = 0.0;
    double lfe_z2_ = 0.0;
    std::array<bool, kVoiceCount> tail_active_{};
    std::array<bool, kVoiceCount> panning_primed_{};
    std::array<Vec3, kVoiceCount> last_dir_{};
    std::array<float, kVoiceCount> last_blend_{};
};

}  // namespace ac2::sound::spatial

#endif  /* AC2_PORT_SOUND_SPATIAL_H */
