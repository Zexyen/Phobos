/*
 * Unit tests for games/ac2/port/launcher_sfx.cpp.
 *
 * Build & run:
 *   clang++ -std=c++17 -Wall -Wextra -Werror \
 *       -DAC2_LAUNCHER_SFX_NO_DEVICE -DAC2_LAUNCHER_SFX_NO_HOST \
 *       -Iengine/runtime/include -Igames/ac2/port \
 *       games/ac2/port/launcher_sfx.cpp games/ac2/port/test_launcher_sfx.cpp \
 *       -o /tmp/test_launcher_sfx && /tmp/test_launcher_sfx
 */

#include "launcher_sfx.h"

#include <cmath>
#include <cstdio>
#include <vector>

namespace {

int g_failures = 0;

void Expect(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define EXPECT(x) Expect(static_cast<bool>(x), #x, __LINE__)

void TestAllCuesSynthesizeCleanly() {
    using ac2::ui::LauncherSfxCue;
    using ac2::ui::kLauncherSfxRate;

    for (u8 i = 0; i < static_cast<u8>(LauncherSfxCue::kCount); ++i) {
        const auto cue = static_cast<LauncherSfxCue>(i);
        std::vector<float> pcm;
        ac2::ui::SynthesizeLauncherSfx(cue, &pcm);

        EXPECT(!pcm.empty());
        EXPECT((pcm.size() % 2u) == 0u);

        const std::size_t frames = pcm.size() / 2u;
        // Every UI cue should be short and snappy (20 ms to 350 ms).
        EXPECT(frames >= std::size_t(kLauncherSfxRate * 20 / 1000));
        EXPECT(frames <= std::size_t(kLauncherSfxRate * 350 / 1000));

        // Endpoints must be exact zero (no click/pop on start or stop).
        EXPECT(pcm[0] == 0.0f && pcm[1] == 0.0f);
        EXPECT(pcm[pcm.size() - 2u] == 0.0f && pcm[pcm.size() - 1u] == 0.0f);

        float peak = 0.0f;
        double sum_sq = 0.0;
        double sum_dc = 0.0;
        bool all_finite = true;
        for (float s : pcm) {
            if (!std::isfinite(s)) all_finite = false;
            peak = std::max(peak, std::fabs(s));
            sum_sq += double(s) * double(s);
            sum_dc += double(s);
        }
        const double rms = std::sqrt(sum_sq / double(pcm.size()));
        const double dc = std::fabs(sum_dc / double(pcm.size()));
        EXPECT(all_finite);
        EXPECT(peak >= 0.60f && peak <= 0.90f);
        EXPECT(rms >= 0.08 && rms <= 0.35);
        EXPECT(dc < 0.01);
    }
}

void TestVolumeCurve() {
    EXPECT(ac2::ui::LauncherSfxGainForVolume(-10) == 0.0f);
    EXPECT(ac2::ui::LauncherSfxGainForVolume(0) == 0.0f);
    EXPECT(std::fabs(ac2::ui::LauncherSfxGainForVolume(50) - 0.25f) < 1e-6f);
    EXPECT(std::fabs(ac2::ui::LauncherSfxGainForVolume(100) - 1.0f) < 1e-6f);
    EXPECT(std::fabs(ac2::ui::LauncherSfxGainForVolume(150) - 1.0f) < 1e-6f);
}

void TestMixerPlaybackAndDrain() {
    ac2::ui::LauncherSfxMixer mixer;
    EXPECT(!mixer.HasActiveVoices());

    std::vector<float> buf(512 * 2, 1.0f);
    mixer.Render(buf.data(), 512);
    float silent_peak = 0.0f;
    for (float s : buf) silent_peak = std::max(silent_peak, std::fabs(s));
    EXPECT(silent_peak == 0.0f);
    EXPECT(!mixer.HasActiveVoices());

    // Trigger a move cue and render through completion.
    mixer.Trigger(ac2::ui::LauncherSfxCue::kMove, 0.5f);
    EXPECT(mixer.HasActiveVoices());

    float max_rendered = 0.0f;
    int blocks = 0;
    while (mixer.HasActiveVoices() && blocks < 100) {
        mixer.Render(buf.data(), 256);
        for (float s : buf) max_rendered = std::max(max_rendered, std::fabs(s));
        ++blocks;
    }
    EXPECT(!mixer.HasActiveVoices());
    EXPECT(blocks > 1 && blocks < 20);
    EXPECT(max_rendered > 0.20f && max_rendered <= 0.50f);
}

void TestPolyphonySoftLimiterAndVoiceStealing() {
    ac2::ui::LauncherSfxMixer mixer;
    // Queue more voices than kMaxVoices at full gain to test voice stealing & soft limiting.
    for (int i = 0; i < 12; ++i) {
        mixer.Trigger(ac2::ui::LauncherSfxCue::kConfirm, 1.0f);
    }
    std::vector<float> buf(512 * 2, 0.0f);
    mixer.Render(buf.data(), 512);
    float peak = 0.0f;
    bool all_finite = true;
    for (float s : buf) {
        if (!std::isfinite(s)) all_finite = false;
        peak = std::max(peak, std::fabs(s));
    }
    EXPECT(all_finite);
    EXPECT(peak > 0.80f && peak <= 1.0f);

    mixer.Reset();
    EXPECT(!mixer.HasActiveVoices());
}

void TestZeroGainIgnored() {
    ac2::ui::LauncherSfxMixer mixer;
    mixer.Trigger(ac2::ui::LauncherSfxCue::kMove, 0.0f);
    EXPECT(!mixer.HasActiveVoices());
}

}  // namespace

int main() {
    TestAllCuesSynthesizeCleanly();
    TestVolumeCurve();
    TestMixerPlaybackAndDrain();
    TestPolyphonySoftLimiterAndVoiceStealing();
    TestZeroGainIgnored();
    if (g_failures == 0) {
        std::printf("test_launcher_sfx: all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "test_launcher_sfx: %d failure(s)\n", g_failures);
    return 1;
}
