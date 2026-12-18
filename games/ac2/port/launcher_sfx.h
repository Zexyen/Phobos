/*
 * Armored Core 2 (Phobos): Procedural Affogato launcher UI sound effects.
 *
 * Synthesizes crisp, zero-asset, sci-fi HUD menu cues (cursor move, setting
 * step, tab switch, confirm, back, denied, sortie) at 48 kHz stereo and plays
 * them through a lightweight lock-free polyphonic mixer on SDL3 while the
 * native Affogato launcher is active.
 */

#ifndef AC2_PORT_LAUNCHER_SFX_H
#define AC2_PORT_LAUNCHER_SFX_H

#include <array>
#include <atomic>
#include <cstddef>
#include <vector>

#include "ps2rt/types.h"

namespace ac2::ui {

enum class LauncherSfxCue : u8 {
    kMove = 0,
    kStep,
    kTab,
    kConfirm,
    kBack,
    kDenied,
    kSortie,
    kCount,
};

constexpr int kLauncherSfxRate = 48000;

/* Pure procedural synthesizer (48 kHz interleaved stereo float). Deterministic
   and device-free so unit tests can inspect every cue directly. */
void SynthesizeLauncherSfx(LauncherSfxCue cue, std::vector<float>* out_interleaved_stereo);

/* Perceptual volume curve matching engine/host/src/audio.cpp (level^2). */
float LauncherSfxGainForVolume(int percent);

/* Lock-free single-producer/single-consumer polyphonic mixer for launcher cues. */
class LauncherSfxMixer {
public:
    static constexpr std::size_t kCueCount = static_cast<std::size_t>(LauncherSfxCue::kCount);
    static constexpr std::size_t kMaxVoices = 8;
    static constexpr std::size_t kQueueCapacity = 32;  // power of two

    LauncherSfxMixer();

    /* Enqueues a cue trigger from the UI thread (non-blocking, allocation-free). */
    void Trigger(LauncherSfxCue cue, float gain);

    /* Mixes `frames` interleaved stereo floats into `out` (audio thread only). */
    void Render(float* out_interleaved_stereo, unsigned frames);

    /* True while any trigger is pending or any voice is still sounding. */
    bool HasActiveVoices() const;

    /* Clears queued triggers and active voices (call only when stream is stopped). */
    void Reset();

    const std::vector<float>& CuePcm(LauncherSfxCue cue) const {
        return cues_[static_cast<std::size_t>(cue)];
    }

private:
    struct TriggerEvent {
        u8 cue = 0;
        float gain = 0.0f;
    };

    struct Voice {
        u8 cue = 0;
        std::size_t frame = 0;
        float gain = 0.0f;
        bool active = false;
    };

    std::array<std::vector<float>, kCueCount> cues_;
    std::array<TriggerEvent, kQueueCapacity> queue_{};
    std::atomic<u32> queue_head_{0};  // producer writes
    std::atomic<u32> queue_tail_{0};  // consumer reads
    std::array<Voice, kMaxVoices> voices_{};
    std::atomic<int> active_voices_{0};
};

/* Native launcher audio session lifecycle (no-op if muted, headless, or
   PS2HOST_LAUNCHER_DUMP is set). */
void InitLauncherSfx();
void ShutdownLauncherSfx();
bool LauncherSfxActive();

/* Plays a cue at the current master_volume setting (throttled for rapid move/step). */
void PlayLauncherSfx(LauncherSfxCue cue);

/* Briefly lets active voices finish (up to max_ms) before closing the stream,
   e.g. so kSortie or kBack is heard cleanly on launcher exit. */
void WaitLauncherSfxDrain(int max_ms);

struct ScopedLauncherSfx {
    ScopedLauncherSfx() { InitLauncherSfx(); }
    ~ScopedLauncherSfx() { ShutdownLauncherSfx(); }
    ScopedLauncherSfx(const ScopedLauncherSfx&) = delete;
    ScopedLauncherSfx& operator=(const ScopedLauncherSfx&) = delete;
};

}  // namespace ac2::ui

#endif  /* AC2_PORT_LAUNCHER_SFX_H */
