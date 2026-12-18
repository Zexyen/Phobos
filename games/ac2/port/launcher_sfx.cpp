/*
 * Armored Core 2 (Phobos): Procedural Affogato launcher UI sound effects.
 */

#include "launcher_sfx.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#ifndef AC2_LAUNCHER_SFX_NO_HOST
#include "ps2host/settings.h"
#endif

#if !defined(AC2_LAUNCHER_SFX_NO_DEVICE) && __has_include(<SDL3/SDL.h>)
#define AC2_LAUNCHER_SFX_HAS_SDL 1
#include <SDL3/SDL.h>
#else
#define AC2_LAUNCHER_SFX_HAS_SDL 0
#endif

namespace ac2::ui {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 2.0 * kPi;

inline double SmoothAttack(double t, double attack_s) {
    if (t <= 0.0) return 0.0;
    if (t >= attack_s) return 1.0;
    const double u = t / attack_s;
    return 0.5 - 0.5 * std::cos(kPi * u);
}

inline double SmoothRelease(double t, double total_s, double release_s) {
    const double rem = total_s - t;
    if (rem <= 0.0) return 0.0;
    if (rem >= release_s) return 1.0;
    const double u = rem / release_s;
    return 0.5 - 0.5 * std::cos(kPi * u);
}

struct ToneParams {
    double start_s = 0.0;
    double dur_s = 0.04;
    double f_start = 1046.5;
    double f_end = 1046.5;
    double pitch_tau = 0.003;
    double amp = 0.8;
    double decay_tau = 0.012;
    double attack_s = 0.0012;
    double h2_amp = 0.25;
    double h2_tau_ratio = 0.55;
    double shimmer_ratio = 2.756;
    double shimmer_amp = 0.12;
    double shimmer_tau = 0.0055;
    double pan = 0.0;
    double stereo_detune_hz = 1.8;
};

void AddTonePulse(std::vector<double>& bl, std::vector<double>& br, const ToneParams& p) {
    const int n_start = int(std::llround(p.start_s * kLauncherSfxRate));
    const int n_len = int(std::llround(p.dur_s * kLauncherSfxRate));
    const int total = int(bl.size());
    const double pan_l = std::cos((p.pan + 1.0) * kPi * 0.25) * std::sqrt(2.0);
    const double pan_r = std::sin((p.pan + 1.0) * kPi * 0.25) * std::sqrt(2.0);

    double phase_l = 0.0;
    double phase_r = 0.0;
    double phase_s = 0.0;
    const double dt = 1.0 / double(kLauncherSfxRate);
    const double release_s = std::min(0.005, p.dur_s * 0.22);

    for (int i = 0; i < n_len; ++i) {
        const int idx = n_start + i;
        if (idx < 0 || idx >= total) continue;
        const double t = double(i) * dt;
        const double f = (p.pitch_tau > 0.0) ? (p.f_end + (p.f_start - p.f_end) * std::exp(-t / p.pitch_tau)) : p.f_end;

        phase_l += kTwoPi * (f - p.stereo_detune_hz * 0.5) * dt;
        phase_r += kTwoPi * (f + p.stereo_detune_hz * 0.5) * dt;
        phase_s += kTwoPi * (f * p.shimmer_ratio) * dt;

        const double rel = SmoothRelease(t, p.dur_s, release_s);
        const double atk = SmoothAttack(t, p.attack_s);
        const double env = atk * std::exp(-t / p.decay_tau) * rel;
        const double env_h2 = atk * std::exp(-t / (p.decay_tau * p.h2_tau_ratio)) * rel;
        const double env_sh = SmoothAttack(t, 0.0006) * std::exp(-t / p.shimmer_tau) * rel;

        const double sl = std::sin(phase_l) * env + p.h2_amp * std::sin(2.0 * phase_l) * env_h2 +
                          p.shimmer_amp * std::sin(phase_s) * env_sh;
        const double sr = std::sin(phase_r) * env + p.h2_amp * std::sin(2.0 * phase_r) * env_h2 +
                          p.shimmer_amp * std::sin(phase_s + 0.35) * env_sh;

        bl[std::size_t(idx)] += p.amp * sl * pan_l;
        br[std::size_t(idx)] += p.amp * sr * pan_r;
    }
}

void AddMicroClick(std::vector<double>& bl, std::vector<double>& br, double start_s, double f_hi, double f_lo,
                   double amp, double tau_s = 0.0014) {
    const double dur_s = std::max(0.005, tau_s * 5.0);
    const int n_start = int(std::llround(start_s * kLauncherSfxRate));
    const int n_len = int(std::llround(dur_s * kLauncherSfxRate));
    const int total = int(bl.size());
    const double dt = 1.0 / double(kLauncherSfxRate);
    double phase = 0.0;
    for (int i = 0; i < n_len; ++i) {
        const int idx = n_start + i;
        if (idx < 0 || idx >= total) continue;
        const double t = double(i) * dt;
        const double f = f_lo + (f_hi - f_lo) * std::exp(-t / (tau_s * 0.85));
        phase += kTwoPi * f * dt;
        const double env = SmoothAttack(t, 0.00035) * std::exp(-t / tau_s) * SmoothRelease(t, dur_s, 0.0012);
        const double s = amp * env * (0.75 * std::sin(phase) + 0.25 * std::sin(phase * 1.97));
        bl[std::size_t(idx)] += s;
        br[std::size_t(idx)] += s;
    }
}

void NormalizeAndInterleave(const std::vector<double>& bl, const std::vector<double>& br, double target_peak,
                            std::vector<float>* out) {
    const std::size_t n = bl.size();
    double peak = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        peak = std::max(peak, std::max(std::fabs(bl[i]), std::fabs(br[i])));
    }
    const double scale = (peak > 1e-6) ? (target_peak / peak) : 0.0;
    out->resize(n * 2u);
    for (std::size_t i = 0; i < n; ++i) {
        (*out)[i * 2u] = float(bl[i] * scale);
        (*out)[i * 2u + 1u] = float(br[i] * scale);
    }
    if (n > 0) {
        (*out)[0] = (*out)[1] = 0.0f;
        (*out)[(n - 1u) * 2u] = (*out)[(n - 1u) * 2u + 1u] = 0.0f;
    }
}

}  // namespace

void SynthesizeLauncherSfx(LauncherSfxCue cue, std::vector<float>* out_interleaved_stereo) {
    if (!out_interleaved_stereo) return;
    out_interleaved_stereo->clear();

    auto make_bufs = [](double dur_s, std::vector<double>& bl, std::vector<double>& br) {
        const std::size_t n = std::size_t(std::max(1LL, std::llround(dur_s * kLauncherSfxRate)));
        bl.assign(n, 0.0);
        br.assign(n, 0.0);
    };

    std::vector<double> bl, br;
    switch (cue) {
        case LauncherSfxCue::kMove: {
            constexpr double kDur = 0.036;
            make_bufs(kDur, bl, br);
            AddMicroClick(bl, br, 0.0, 3800.0, 1550.0, 0.36, 0.0012);
            ToneParams p;
            p.start_s = 0.0;
            p.dur_s = kDur;
            p.f_start = 1190.0;
            p.f_end = 1046.5;
            p.pitch_tau = 0.0028;
            p.amp = 0.80;
            p.decay_tau = 0.0088;
            p.attack_s = 0.0008;
            p.h2_amp = 0.22;
            p.h2_tau_ratio = 0.45;
            p.shimmer_ratio = 2.76;
            p.shimmer_amp = 0.10;
            p.shimmer_tau = 0.0038;
            p.stereo_detune_hz = 2.0;
            AddTonePulse(bl, br, p);
            NormalizeAndInterleave(bl, br, 0.70, out_interleaved_stereo);
            break;
        }
        case LauncherSfxCue::kStep: {
            constexpr double kDur = 0.034;
            make_bufs(kDur, bl, br);
            AddMicroClick(bl, br, 0.0, 4400.0, 1950.0, 0.34, 0.0011);
            ToneParams p;
            p.start_s = 0.0;
            p.dur_s = kDur;
            p.f_start = 1540.0;
            p.f_end = 1396.9;
            p.pitch_tau = 0.0025;
            p.amp = 0.78;
            p.decay_tau = 0.0092;
            p.attack_s = 0.0008;
            p.h2_amp = 0.24;
            p.h2_tau_ratio = 0.45;
            p.shimmer_ratio = 2.50;
            p.shimmer_amp = 0.12;
            p.shimmer_tau = 0.0040;
            p.stereo_detune_hz = 2.5;
            AddTonePulse(bl, br, p);
            NormalizeAndInterleave(bl, br, 0.68, out_interleaved_stereo);
            break;
        }
        case LauncherSfxCue::kTab: {
            constexpr double kDur = 0.072;
            make_bufs(kDur, bl, br);
            AddMicroClick(bl, br, 0.0, 3200.0, 1300.0, 0.24, 0.0014);
            ToneParams p1;
            p1.start_s = 0.0;
            p1.dur_s = 0.040;
            p1.f_start = 960.0;
            p1.f_end = 880.0;
            p1.pitch_tau = 0.003;
            p1.amp = 0.55;
            p1.decay_tau = 0.012;
            p1.attack_s = 0.001;
            p1.h2_amp = 0.22;
            p1.shimmer_amp = 0.10;
            p1.shimmer_tau = 0.005;
            p1.pan = -0.15;
            AddTonePulse(bl, br, p1);

            AddMicroClick(bl, br, 0.022, 3900.0, 1700.0, 0.22, 0.0012);
            ToneParams p2;
            p2.start_s = 0.022;
            p2.dur_s = 0.050;
            p2.f_start = 1410.0;
            p2.f_end = 1318.5;
            p2.pitch_tau = 0.003;
            p2.amp = 0.80;
            p2.decay_tau = 0.017;
            p2.attack_s = 0.001;
            p2.h2_amp = 0.26;
            p2.shimmer_amp = 0.14;
            p2.shimmer_tau = 0.006;
            p2.pan = 0.15;
            AddTonePulse(bl, br, p2);
            NormalizeAndInterleave(bl, br, 0.74, out_interleaved_stereo);
            break;
        }
        case LauncherSfxCue::kConfirm: {
            constexpr double kDur = 0.105;
            make_bufs(kDur, bl, br);
            AddMicroClick(bl, br, 0.0, 3800.0, 1600.0, 0.28, 0.0014);
            ToneParams p1;
            p1.start_s = 0.0;
            p1.dur_s = 0.052;
            p1.f_start = 1140.0;
            p1.f_end = 1046.5;
            p1.pitch_tau = 0.003;
            p1.amp = 0.65;
            p1.decay_tau = 0.015;
            p1.attack_s = 0.001;
            p1.h2_amp = 0.30;
            p1.shimmer_ratio = 2.76;
            p1.shimmer_amp = 0.15;
            p1.shimmer_tau = 0.006;
            p1.pan = -0.08;
            AddTonePulse(bl, br, p1);

            AddMicroClick(bl, br, 0.030, 4500.0, 2000.0, 0.22, 0.0012);
            ToneParams p2;
            p2.start_s = 0.030;
            p2.dur_s = 0.075;
            p2.f_start = 1660.0;
            p2.f_end = 1568.0;
            p2.pitch_tau = 0.0035;
            p2.amp = 0.90;
            p2.decay_tau = 0.024;
            p2.attack_s = 0.001;
            p2.h2_amp = 0.28;
            p2.shimmer_ratio = 2.50;
            p2.shimmer_amp = 0.16;
            p2.shimmer_tau = 0.008;
            p2.pan = 0.08;
            AddTonePulse(bl, br, p2);
            NormalizeAndInterleave(bl, br, 0.80, out_interleaved_stereo);
            break;
        }
        case LauncherSfxCue::kBack: {
            constexpr double kDur = 0.092;
            make_bufs(kDur, bl, br);
            AddMicroClick(bl, br, 0.0, 2900.0, 1150.0, 0.22, 0.0014);
            ToneParams p1;
            p1.start_s = 0.0;
            p1.dur_s = 0.044;
            p1.f_start = 1220.0;
            p1.f_end = 1174.7;
            p1.pitch_tau = 0.003;
            p1.amp = 0.58;
            p1.decay_tau = 0.013;
            p1.attack_s = 0.0012;
            p1.h2_amp = 0.18;
            p1.shimmer_amp = 0.06;
            p1.shimmer_tau = 0.004;
            p1.pan = 0.08;
            AddTonePulse(bl, br, p1);

            ToneParams p2;
            p2.start_s = 0.028;
            p2.dur_s = 0.064;
            p2.f_start = 830.0;
            p2.f_end = 784.0;
            p2.pitch_tau = 0.004;
            p2.amp = 0.78;
            p2.decay_tau = 0.022;
            p2.attack_s = 0.0015;
            p2.h2_amp = 0.15;
            p2.shimmer_amp = 0.05;
            p2.shimmer_tau = 0.005;
            p2.pan = -0.08;
            AddTonePulse(bl, br, p2);
            NormalizeAndInterleave(bl, br, 0.72, out_interleaved_stereo);
            break;
        }
        case LauncherSfxCue::kDenied: {
            constexpr double kDur = 0.135;
            make_bufs(kDur, bl, br);
            const struct {
                double start;
                double f_hi;
                double f_lo;
            } pulses[2] = {
                {0.0, 290.0, 260.0},
                {0.056, 240.0, 215.0},
            };
            for (const auto& q : pulses) {
                AddMicroClick(bl, br, q.start, 1750.0, 680.0, 0.18, 0.0018);
                ToneParams p1;
                p1.start_s = q.start;
                p1.dur_s = 0.055;
                p1.f_start = q.f_hi;
                p1.f_end = q.f_lo;
                p1.pitch_tau = 0.004;
                p1.amp = 0.70;
                p1.decay_tau = 0.017;
                p1.attack_s = 0.0015;
                p1.h2_amp = 0.32;
                p1.h2_tau_ratio = 0.7;
                p1.shimmer_ratio = 1.414;
                p1.shimmer_amp = 0.20;
                p1.shimmer_tau = 0.014;
                p1.stereo_detune_hz = 1.2;
                AddTonePulse(bl, br, p1);

                ToneParams p2;
                p2.start_s = q.start;
                p2.dur_s = 0.055;
                p2.f_start = q.f_hi * 1.19;
                p2.f_end = q.f_lo * 1.19;
                p2.pitch_tau = 0.004;
                p2.amp = 0.38;
                p2.decay_tau = 0.015;
                p2.attack_s = 0.0015;
                p2.h2_amp = 0.18;
                p2.shimmer_amp = 0.0;
                p2.stereo_detune_hz = 1.5;
                AddTonePulse(bl, br, p2);
            }
            NormalizeAndInterleave(bl, br, 0.72, out_interleaved_stereo);
            break;
        }
        case LauncherSfxCue::kSortie: {
            constexpr double kDur = 0.250;
            make_bufs(kDur, bl, br);
            AddMicroClick(bl, br, 0.0, 3400.0, 1300.0, 0.24, 0.0016);
            ToneParams sub;
            sub.start_s = 0.0;
            sub.dur_s = 0.120;
            sub.f_start = 135.0;
            sub.f_end = 261.63;
            sub.pitch_tau = 0.055;
            sub.amp = 0.36;
            sub.decay_tau = 0.055;
            sub.attack_s = 0.004;
            sub.h2_amp = 0.18;
            sub.shimmer_amp = 0.0;
            sub.stereo_detune_hz = 0.8;
            AddTonePulse(bl, br, sub);

            ToneParams p1;
            p1.start_s = 0.0;
            p1.dur_s = 0.085;
            p1.f_start = 550.0;
            p1.f_end = 523.25;
            p1.pitch_tau = 0.004;
            p1.amp = 0.58;
            p1.decay_tau = 0.026;
            p1.attack_s = 0.0012;
            p1.h2_amp = 0.28;
            p1.shimmer_ratio = 2.76;
            p1.shimmer_amp = 0.12;
            p1.shimmer_tau = 0.009;
            p1.pan = -0.16;
            AddTonePulse(bl, br, p1);

            AddMicroClick(bl, br, 0.042, 4000.0, 1750.0, 0.22, 0.0013);
            ToneParams p2;
            p2.start_s = 0.042;
            p2.dur_s = 0.095;
            p2.f_start = 820.0;
            p2.f_end = 783.99;
            p2.pitch_tau = 0.004;
            p2.amp = 0.68;
            p2.decay_tau = 0.032;
            p2.attack_s = 0.0012;
            p2.h2_amp = 0.28;
            p2.shimmer_ratio = 2.76;
            p2.shimmer_amp = 0.14;
            p2.shimmer_tau = 0.010;
            p2.pan = 0.16;
            AddTonePulse(bl, br, p2);

            AddMicroClick(bl, br, 0.084, 4800.0, 2100.0, 0.26, 0.0012);
            ToneParams p3;
            p3.start_s = 0.084;
            p3.dur_s = 0.166;
            p3.f_start = 1095.0;
            p3.f_end = 1046.50;
            p3.pitch_tau = 0.004;
            p3.amp = 0.85;
            p3.decay_tau = 0.052;
            p3.attack_s = 0.0012;
            p3.h2_amp = 0.30;
            p3.shimmer_ratio = 2.50;
            p3.shimmer_amp = 0.18;
            p3.shimmer_tau = 0.014;
            p3.pan = -0.05;
            p3.stereo_detune_hz = 2.8;
            AddTonePulse(bl, br, p3);

            ToneParams p4;
            p4.start_s = 0.084;
            p4.dur_s = 0.166;
            p4.f_start = 1620.0;
            p4.f_end = 1567.98;
            p4.pitch_tau = 0.004;
            p4.amp = 0.52;
            p4.decay_tau = 0.046;
            p4.attack_s = 0.0015;
            p4.h2_amp = 0.18;
            p4.shimmer_amp = 0.10;
            p4.shimmer_tau = 0.012;
            p4.pan = 0.05;
            p4.stereo_detune_hz = 3.2;
            AddTonePulse(bl, br, p4);
            NormalizeAndInterleave(bl, br, 0.84, out_interleaved_stereo);
            break;
        }
        case LauncherSfxCue::kCount:
            break;
    }
}

float LauncherSfxGainForVolume(int percent) {
    const int clamped = std::clamp(percent, 0, 100);
    const float level = float(clamped) / 100.0f;
    return level * level;
}

LauncherSfxMixer::LauncherSfxMixer() {
    for (std::size_t i = 0; i < kCueCount; ++i) {
        SynthesizeLauncherSfx(static_cast<LauncherSfxCue>(i), &cues_[i]);
    }
}

void LauncherSfxMixer::Trigger(LauncherSfxCue cue, float gain) {
    const std::size_t idx = static_cast<std::size_t>(cue);
    if (idx >= kCueCount || gain <= 0.0f) return;
    const u32 head = queue_head_.load(std::memory_order_relaxed);
    const u32 tail = queue_tail_.load(std::memory_order_acquire);
    if (head - tail >= kQueueCapacity) return;  // queue full: drop rather than block
    queue_[head & (kQueueCapacity - 1u)] = TriggerEvent{u8(idx), std::clamp(gain, 0.0f, 1.0f)};
    queue_head_.store(head + 1u, std::memory_order_release);
}

void LauncherSfxMixer::Render(float* out_interleaved_stereo, unsigned frames) {
    if (!out_interleaved_stereo || frames == 0) return;

    // Drain pending UI triggers into voice slots.
    u32 tail = queue_tail_.load(std::memory_order_relaxed);
    const u32 head = queue_head_.load(std::memory_order_acquire);
    while (tail != head) {
        const TriggerEvent ev = queue_[tail & (kQueueCapacity - 1u)];
        ++tail;
        if (ev.cue < kCueCount && !cues_[ev.cue].empty()) {
            std::size_t slot = kMaxVoices;
            std::size_t oldest_slot = 0;
            std::size_t oldest_frame = 0;
            for (std::size_t i = 0; i < kMaxVoices; ++i) {
                if (!voices_[i].active) {
                    slot = i;
                    break;
                }
                if (voices_[i].frame >= oldest_frame) {
                    oldest_frame = voices_[i].frame;
                    oldest_slot = i;
                }
            }
            if (slot == kMaxVoices) slot = oldest_slot;
            voices_[slot] = Voice{ev.cue, 0, ev.gain, true};
        }
    }
    queue_tail_.store(tail, std::memory_order_release);

    std::fill_n(out_interleaved_stereo, std::size_t(frames) * 2u, 0.0f);

    int active = 0;
    for (Voice& v : voices_) {
        if (!v.active) continue;
        const std::vector<float>& pcm = cues_[v.cue];
        const std::size_t total_frames = pcm.size() / 2u;
        const std::size_t remaining = (v.frame < total_frames) ? (total_frames - v.frame) : 0u;
        const std::size_t take = std::min<std::size_t>(frames, remaining);
        const float g = v.gain;
        const float* src = pcm.data() + v.frame * 2u;
        for (std::size_t i = 0; i < take; ++i) {
            out_interleaved_stereo[i * 2u] += src[i * 2u] * g;
            out_interleaved_stereo[i * 2u + 1u] += src[i * 2u + 1u] * g;
        }
        v.frame += take;
        if (v.frame >= total_frames) {
            v.active = false;
        } else {
            ++active;
        }
    }

    // Soft-limit polyphonic peaks to prevent digital clipping.
    const std::size_t samples = std::size_t(frames) * 2u;
    for (std::size_t i = 0; i < samples; ++i) {
        float x = out_interleaved_stereo[i];
        if (x > 0.92f || x < -0.92f) {
            x = std::tanh(x);
            out_interleaved_stereo[i] = x;
        }
    }

    active_voices_.store(active, std::memory_order_release);
}

bool LauncherSfxMixer::HasActiveVoices() const {
    if (active_voices_.load(std::memory_order_acquire) > 0) return true;
    return queue_head_.load(std::memory_order_acquire) != queue_tail_.load(std::memory_order_acquire);
}

void LauncherSfxMixer::Reset() {
    queue_tail_.store(queue_head_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    for (Voice& v : voices_) v = Voice{};
    active_voices_.store(0, std::memory_order_relaxed);
}

// ------------------------------------------------------------------ SDL3 device runtime

namespace {

struct SfxRuntime {
    LauncherSfxMixer mixer;
    std::atomic<bool> active{false};
    std::array<std::chrono::steady_clock::time_point, LauncherSfxMixer::kCueCount> last_played{};
#if AC2_LAUNCHER_SFX_HAS_SDL
    SDL_AudioStream* stream = nullptr;
    bool sdl_audio_init = false;
#endif
};

SfxRuntime& Runtime() {
    static SfxRuntime rt;
    return rt;
}

#if AC2_LAUNCHER_SFX_HAS_SDL
void SDLCALL SdlAudioCallback(void* userdata, SDL_AudioStream* stream, int additional_amount, int /*total_amount*/) {
    auto* mixer = static_cast<LauncherSfxMixer*>(userdata);
    if (!mixer || additional_amount <= 0) return;
    const unsigned frames = unsigned(additional_amount) / (2u * sizeof(float));
    if (frames == 0) return;
    thread_local std::vector<float> scratch;
    scratch.resize(std::size_t(frames) * 2u);
    mixer->Render(scratch.data(), frames);
    SDL_PutAudioStreamData(stream, scratch.data(), int(frames * 2u * sizeof(float)));
}
#endif

}  // namespace

void InitLauncherSfx() {
    SfxRuntime& rt = Runtime();
    if (rt.active.load(std::memory_order_relaxed)) return;
    if (std::getenv("PS2HOST_AUDIO_MUTE") != nullptr || std::getenv("PS2HOST_LAUNCHER_DUMP") != nullptr) return;

#if AC2_LAUNCHER_SFX_HAS_SDL
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        std::fprintf(stderr, "[launcher] audio disabled: %s\n", SDL_GetError());
        return;
    }
    rt.sdl_audio_init = true;
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "256");
    SDL_AudioSpec spec{SDL_AUDIO_F32, 2, kLauncherSfxRate};
    rt.stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, SdlAudioCallback, &rt.mixer);
    if (!rt.stream) {
        std::fprintf(stderr, "[launcher] no audio device: %s\n", SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        rt.sdl_audio_init = false;
        return;
    }
    rt.mixer.Reset();
    SDL_ResumeAudioStreamDevice(rt.stream);
    rt.active.store(true, std::memory_order_release);
#endif
}

void ShutdownLauncherSfx() {
    SfxRuntime& rt = Runtime();
    rt.active.store(false, std::memory_order_release);
#if AC2_LAUNCHER_SFX_HAS_SDL
    if (rt.stream) {
        SDL_DestroyAudioStream(rt.stream);
        rt.stream = nullptr;
    }
    if (rt.sdl_audio_init) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        rt.sdl_audio_init = false;
    }
#endif
    rt.mixer.Reset();
}

bool LauncherSfxActive() {
    return Runtime().active.load(std::memory_order_acquire);
}

void PlayLauncherSfx(LauncherSfxCue cue) {
    SfxRuntime& rt = Runtime();
    if (!rt.active.load(std::memory_order_acquire)) return;
    const std::size_t idx = static_cast<std::size_t>(cue);
    if (idx >= LauncherSfxMixer::kCueCount) return;

    // Gentle cooldown on move/step prevents buzz during rapid mouse sweeps.
    if (cue == LauncherSfxCue::kMove || cue == LauncherSfxCue::kStep) {
        const auto now = std::chrono::steady_clock::now();
        if (rt.last_played[idx].time_since_epoch().count() != 0 &&
            now - rt.last_played[idx] < std::chrono::milliseconds(24)) {
            return;
        }
        rt.last_played[idx] = now;
    }

    int vol = 50;
#ifndef AC2_LAUNCHER_SFX_NO_HOST
    vol = std::atoi(ps2host::Setting("master_volume", "50").c_str());
#endif
    const float gain = LauncherSfxGainForVolume(vol);
    if (gain <= 0.0f) return;
    rt.mixer.Trigger(cue, gain);
}

void WaitLauncherSfxDrain(int max_ms) {
    SfxRuntime& rt = Runtime();
    if (!rt.active.load(std::memory_order_acquire) || max_ms <= 0) return;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_ms);
    while (rt.mixer.HasActiveVoices() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    // Brief tail so the last rendered buffer clears the audio device.
    const auto tail_end = std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(24));
    while (std::chrono::steady_clock::now() < tail_end) {
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
}

}  // namespace ac2::ui
