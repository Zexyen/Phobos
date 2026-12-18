/*
 * 3D spatial audio and surround sound engine for Armored Core 2 (Steam Audio).
 * See spatial.h for overview and coordinate conventions.
 */

#include "spatial.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <phonon.h>

#include "ps2host/run.h"
#include "ps2host/settings.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace ac2::sound::spatial {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kInvSqrt2 = 0.7071067811865475f;

// ---------------------------------------------------------------------------
// Dynamic loader for Steam Audio (libphonon.so / phonon.dll)
// ---------------------------------------------------------------------------
struct SteamAudioApi {
    using FnContextCreate = IPLerror(IPLCALL*)(IPLContextSettings*, IPLContext*);
    using FnContextRelease = void(IPLCALL*)(IPLContext*);
    using FnHRTFCreate = IPLerror(IPLCALL*)(IPLContext, IPLAudioSettings*, IPLHRTFSettings*, IPLHRTF*);
    using FnHRTFRelease = void(IPLCALL*)(IPLHRTF*);
    using FnBinauralCreate = IPLerror(IPLCALL*)(IPLContext, IPLAudioSettings*, IPLBinauralEffectSettings*,
                                                IPLBinauralEffect*);
    using FnBinauralRelease = void(IPLCALL*)(IPLBinauralEffect*);
    using FnBinauralReset = void(IPLCALL*)(IPLBinauralEffect);
    using FnBinauralApply = IPLAudioEffectState(IPLCALL*)(IPLBinauralEffect, IPLBinauralEffectParams*, IPLAudioBuffer*,
                                                          IPLAudioBuffer*);
    using FnPanningCreate = IPLerror(IPLCALL*)(IPLContext, IPLAudioSettings*, IPLPanningEffectSettings*,
                                               IPLPanningEffect*);
    using FnPanningRelease = void(IPLCALL*)(IPLPanningEffect*);
    using FnPanningReset = void(IPLCALL*)(IPLPanningEffect);
    using FnPanningApply = IPLAudioEffectState(IPLCALL*)(IPLPanningEffect, IPLPanningEffectParams*, IPLAudioBuffer*,
                                                         IPLAudioBuffer*);

    void* handle = nullptr;
    bool attempted = false;
    bool loaded = false;

    FnContextCreate ContextCreate = nullptr;
    FnContextRelease ContextRelease = nullptr;
    FnHRTFCreate HRTFCreate = nullptr;
    FnHRTFRelease HRTFRelease = nullptr;
    FnBinauralCreate BinauralCreate = nullptr;
    FnBinauralRelease BinauralRelease = nullptr;
    FnBinauralReset BinauralReset = nullptr;
    FnBinauralApply BinauralApply = nullptr;
    FnPanningCreate PanningCreate = nullptr;
    FnPanningRelease PanningRelease = nullptr;
    FnPanningReset PanningReset = nullptr;
    FnPanningApply PanningApply = nullptr;

    static std::string ExecutableDir() {
#ifdef _WIN32
        wchar_t buf[MAX_PATH] = {};
        const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) return {};
        std::wstring ws(buf, len);
        const std::size_t slash = ws.find_last_of(L"\\/");
        if (slash == std::wstring::npos) return {};
        ws.resize(slash);
        int utf8_len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), int(ws.size()), nullptr, 0, nullptr, nullptr);
        if (utf8_len <= 0) return {};
        std::string out(std::size_t(utf8_len), '\0');
        WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), int(ws.size()), out.data(), utf8_len, nullptr, nullptr);
        return out;
#else
        char buf[4096] = {};
        const ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (len <= 0) return {};
        std::string s(buf, std::size_t(len));
        const std::size_t slash = s.find_last_of('/');
        return slash == std::string::npos ? std::string() : s.substr(0, slash);
#endif
    }

    static void* OpenLib(const std::string& path) {
#ifdef _WIN32
        int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), int(path.size()), nullptr, 0);
        if (wlen <= 0) return nullptr;
        std::wstring ws(std::size_t(wlen), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), int(path.size()), ws.data(), wlen);
        return reinterpret_cast<void*>(LoadLibraryW(ws.c_str()));
#else
        return dlopen(path.c_str(), RTLD_LAZY | RTLD_LOCAL);
#endif
    }

    static void* Sym(void* h, const char* name) {
#ifdef _WIN32
        return reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(h), name));
#else
        return dlsym(h, name);
#endif
    }

    static void CloseLib(void* h) {
        if (!h) return;
#ifdef _WIN32
        FreeLibrary(reinterpret_cast<HMODULE>(h));
#else
        dlclose(h);
#endif
    }

    bool EnsureLoaded() {
        if (attempted) return loaded;
        attempted = true;

        std::vector<std::string> candidates;
        if (const char* env = std::getenv("AC2_STEAM_AUDIO_LIB"); env && *env) {
            candidates.emplace_back(env);
        }
        const std::string exe_dir = ExecutableDir();
#ifdef _WIN32
        if (!exe_dir.empty()) candidates.push_back(exe_dir + "\\phonon.dll");
        candidates.emplace_back("phonon.dll");
#elif defined(__APPLE__)
        if (!exe_dir.empty()) candidates.push_back(exe_dir + "/libphonon.dylib");
        candidates.emplace_back("libphonon.dylib");
#else
        if (!exe_dir.empty()) {
            candidates.push_back(exe_dir + "/libphonon.so");
            candidates.push_back(exe_dir + "/../lib/libphonon.so");
        }
        candidates.emplace_back("libphonon.so");
        candidates.emplace_back("libphonon.so.4");
#endif

        std::string loaded_from;
        for (const std::string& path : candidates) {
            void* h = OpenLib(path);
            if (!h) continue;
            auto load_fn = [&](auto& dst, const char* name) -> bool {
                dst = reinterpret_cast<std::remove_reference_t<decltype(dst)>>(Sym(h, name));
                return dst != nullptr;
            };
            const bool ok =
                load_fn(ContextCreate, "iplContextCreate") && load_fn(ContextRelease, "iplContextRelease") &&
                load_fn(HRTFCreate, "iplHRTFCreate") && load_fn(HRTFRelease, "iplHRTFRelease") &&
                load_fn(BinauralCreate, "iplBinauralEffectCreate") &&
                load_fn(BinauralRelease, "iplBinauralEffectRelease") &&
                load_fn(BinauralReset, "iplBinauralEffectReset") && load_fn(BinauralApply, "iplBinauralEffectApply") &&
                load_fn(PanningCreate, "iplPanningEffectCreate") &&
                load_fn(PanningRelease, "iplPanningEffectRelease") &&
                load_fn(PanningReset, "iplPanningEffectReset") && load_fn(PanningApply, "iplPanningEffectApply");
            if (ok) {
                handle = h;
                loaded = true;
                loaded_from = path;
                break;
            }
            CloseLib(h);
        }

        if (loaded) {
            std::fprintf(stderr, "[sound] Steam Audio %d.%d.%d loaded (%s)\n", STEAMAUDIO_VERSION_MAJOR,
                         STEAMAUDIO_VERSION_MINOR, STEAMAUDIO_VERSION_PATCH, loaded_from.c_str());
        } else {
            std::fprintf(stderr, "[sound] Steam Audio runtime not found; using built-in 3D panner fallback\n");
        }
        return loaded;
    }
};

SteamAudioApi& Api() {
    static SteamAudioApi api;
    return api;
}

// ---------------------------------------------------------------------------
// Global mode, listener pose, and 63 EE SE slots
// ---------------------------------------------------------------------------
std::atomic<u8> g_mode{u8(AudioMode::Stereo)};
bool g_env_mode_locked = false;
ListenerPose g_listener{};
std::array<SeSlotInfo, kSeSlotCount> g_slots{};

// ---------------------------------------------------------------------------
// Built-in equal-power VBAP fallback panner (used only if libphonon is absent)
// ---------------------------------------------------------------------------
struct SpeakerSpec {
    u32 ch;
    float angle_rad;  // 0 = front, +pi/2 = right, -pi/2 = left, +/-pi = back
};

void ComputeFallbackSpeakerGains(AudioMode mode, Vec3 dir, float gains[kMaxChannels]) {
    std::fill(gains, gains + kMaxChannels, 0.0f);
    // Horizontal azimuth: +X right, -Z ahead => atan2(dir.x, -dir.z).
    const float horiz = std::sqrt(dir.x * dir.x + dir.z * dir.z);
    if (mode == AudioMode::Hrtf || mode == AudioMode::Stereo) {
        const float x = std::clamp(dir.x, -1.0f, 1.0f);
        const float pan = 0.5f * (x + 1.0f);  // 0 = left, 1 = right
        // Mild rear attenuation to give subtle front/back cue without HRTF.
        const float rear_scale = dir.z > 0.0f ? (1.0f - 0.15f * dir.z) : 1.0f;
        gains[0] = std::cos(pan * (kPi * 0.5f)) * rear_scale;
        gains[1] = std::sin(pan * (kPi * 0.5f)) * rear_scale;
        return;
    }

    // Speaker ring sorted ascending by azimuth in [-pi, +pi].
    // Channel indices match SMPTE / WASAPI / SDL3 / Steam Audio:
    //   5.1: 0=FL, 1=FR, 2=FC, 3=LFE, 4=BL, 5=BR
    //   7.1: 0=FL, 1=FR, 2=FC, 3=LFE, 4=BL, 5=BR, 6=SL, 7=SR
    constexpr SpeakerSpec kRing51[] = {
        {4, -110.0f * kPi / 180.0f},
        {0, -30.0f * kPi / 180.0f},
        {2, 0.0f},
        {1, 30.0f * kPi / 180.0f},
        {5, 110.0f * kPi / 180.0f},
    };
    constexpr SpeakerSpec kRing71[] = {
        {4, -135.0f * kPi / 180.0f},
        {6, -90.0f * kPi / 180.0f},
        {0, -30.0f * kPi / 180.0f},
        {2, 0.0f},
        {1, 30.0f * kPi / 180.0f},
        {7, 90.0f * kPi / 180.0f},
        {5, 135.0f * kPi / 180.0f},
    };
    const SpeakerSpec* ring = (mode == AudioMode::Surround71) ? kRing71 : kRing51;
    const u32 ring_n = (mode == AudioMode::Surround71) ? 7u : 5u;

    if (horiz < 1e-4f) {
        // Directly overhead/underfoot: distribute equally across non-LFE speakers.
        const float eq = 1.0f / std::sqrt(float(ring_n));
        for (u32 i = 0; i < ring_n; ++i) gains[ring[i].ch] = eq;
        return;
    }

    const float az = std::atan2(dir.x, -dir.z);  // [-pi, +pi]
    u32 idx_a = ring_n - 1;
    u32 idx_b = 0;
    float span = (ring[0].angle_rad + 2.0f * kPi) - ring[ring_n - 1].angle_rad;
    float offset = (az >= ring[ring_n - 1].angle_rad) ? (az - ring[ring_n - 1].angle_rad)
                                                      : (az + 2.0f * kPi - ring[ring_n - 1].angle_rad);
    for (u32 i = 0; i + 1 < ring_n; ++i) {
        if (az >= ring[i].angle_rad && az <= ring[i + 1].angle_rad) {
            idx_a = i;
            idx_b = i + 1;
            span = ring[i + 1].angle_rad - ring[i].angle_rad;
            offset = az - ring[i].angle_rad;
            break;
        }
    }
    const float t = span > 1e-5f ? std::clamp(offset / span, 0.0f, 1.0f) : 0.0f;
    gains[ring[idx_a].ch] = std::cos(t * (kPi * 0.5f));
    gains[ring[idx_b].ch] = std::sin(t * (kPi * 0.5f));
}

inline float NearFieldBlend(float distance) {
    // Smoothly transition from omnidirectional/front-centered at the camera
    // eye (0..0.5) to full 3D directionality (>= 3.0 world units).
    return std::clamp((distance - 0.5f) / 2.5f, 0.0f, 1.0f);
}

}  // namespace

// ---------------------------------------------------------------------------
// Mode helpers & settings synchronization
// ---------------------------------------------------------------------------
AudioMode ParseAudioMode(const std::string& value) {
    if (value == "hrtf" || value == "headphones" || value == "binaural") return AudioMode::Hrtf;
    if (value == "surround_51" || value == "5.1" || value == "51") return AudioMode::Surround51;
    if (value == "surround_71" || value == "7.1" || value == "71") return AudioMode::Surround71;
    return AudioMode::Stereo;
}

const char* AudioModeName(AudioMode mode) {
    switch (mode) {
    case AudioMode::Hrtf: return "hrtf";
    case AudioMode::Surround51: return "surround_51";
    case AudioMode::Surround71: return "surround_71";
    case AudioMode::Stereo:
    default: return "stereo";
    }
}

u32 OutputChannelsForMode(AudioMode mode) {
    switch (mode) {
    case AudioMode::Surround51: return 6;
    case AudioMode::Surround71: return 8;
    case AudioMode::Hrtf:
    case AudioMode::Stereo:
    default: return 2;
    }
}

void InitFromSettings() {
    if (const char* env = std::getenv("AC2_AUDIO_MODE"); env && *env) {
        g_env_mode_locked = true;
        SetAudioMode(ParseAudioMode(env));
        return;
    }
    g_env_mode_locked = false;
    SetAudioMode(ParseAudioMode(ps2host::Setting("audio_mode", "stereo")));
}

AudioMode ActiveMode() { return AudioMode(g_mode.load(std::memory_order_acquire)); }

void SetAudioMode(AudioMode mode) {
    g_mode.store(u8(mode), std::memory_order_release);
    ps2host::SetAudioOutputChannels(OutputChannelsForMode(mode));
    if (mode != AudioMode::Stereo) Api().EnsureLoaded();
}

void SyncModeFromSettings() {
    if (g_env_mode_locked) return;
    const AudioMode want = ParseAudioMode(ps2host::Setting("audio_mode", "stereo"));
    if (want != ActiveMode()) SetAudioMode(want);
}

bool SteamAudioLoaded() { return Api().EnsureLoaded(); }

// ---------------------------------------------------------------------------
// Listener pose & EE SE slot tracking
// ---------------------------------------------------------------------------
void ResetSceneState() {
    g_listener = ListenerPose{};
    for (SeSlotInfo& s : g_slots) {
        const u32 next_gen = s.generation + 1;
        s = SeSlotInfo{};
        s.generation = next_gen;
    }
}

void UpdateListener(const ListenerPose& pose) { g_listener = pose; }

void UpdateListenerFromAc2Camera(Vec3 eye_ac2, float yaw_rad, float pitch_rad, bool valid) {
    if (!valid || !std::isfinite(eye_ac2.x) || !std::isfinite(eye_ac2.y) || !std::isfinite(eye_ac2.z) ||
        !std::isfinite(yaw_rad) || !std::isfinite(pitch_rad)) {
        g_listener.valid = false;
        return;
    }
    const float sy = std::sin(yaw_rad);
    const float cy = std::cos(yaw_rad);
    const float sp = std::sin(pitch_rad);
    const float cp = std::cos(pitch_rad);

    // AC2 world coordinates: +X right, +Y down (-Y up), +Z forward at yaw=0.
    ListenerPose pose{};
    pose.origin_ac2 = eye_ac2;
    pose.ahead_ac2 = {cp * sy, -sp, cp * cy};
    pose.right_ac2 = {cy, 0.0f, -sy};
    pose.up_ac2 = {-sp * sy, -cp, -sp * cy};
    pose.valid = true;
    g_listener = pose;
}

ListenerPose CurrentListener() { return g_listener; }

void OnSlotTriggered(u32 slot, bool is_3d, bool tracked, u32 pos_ptr, Vec3 pos_ac2, float max_dist) {
    if (slot >= kSeSlotCount) return;
    SeSlotInfo& s = g_slots[slot];
    s.is_3d = is_3d;
    s.tracked = tracked;
    s.pos_ptr = pos_ptr;
    s.pos_ac2 = pos_ac2;
    s.max_dist = max_dist;
    ++s.generation;
}

void OnSlotUpdated(u32 slot, Vec3 pos_ac2) {
    if (slot >= kSeSlotCount) return;
    g_slots[slot].pos_ac2 = pos_ac2;
}

void OnSlotStopped(u32 slot) {
    if (slot >= kSeSlotCount) return;
    SeSlotInfo& s = g_slots[slot];
    s.is_3d = false;
    s.tracked = false;
    s.pos_ptr = 0;
    ++s.generation;
}

void OnAllSlotsStopped() {
    for (u32 i = 0; i < kSeSlotCount; ++i) OnSlotStopped(i);
}

SeSlotInfo GetSlot(u32 slot) {
    if (slot >= kSeSlotCount) return SeSlotInfo{};
    return g_slots[slot];
}

Vec3 ComputeRelativeDirection(const ListenerPose& listener, Vec3 source_ac2, float& out_distance) {
    const float dx = source_ac2.x - listener.origin_ac2.x;
    const float dy = source_ac2.y - listener.origin_ac2.y;
    const float dz = source_ac2.z - listener.origin_ac2.z;

    // Project onto listener basis into Steam Audio listener-relative space:
    //   +X = right, +Y = up, -Z = ahead.
    const float rx = dx * listener.right_ac2.x + dy * listener.right_ac2.y + dz * listener.right_ac2.z;
    const float ry = dx * listener.up_ac2.x + dy * listener.up_ac2.y + dz * listener.up_ac2.z;
    const float rz = -(dx * listener.ahead_ac2.x + dy * listener.ahead_ac2.y + dz * listener.ahead_ac2.z);

    const float dist = std::sqrt(rx * rx + ry * ry + rz * rz);
    out_distance = dist;
    if (!std::isfinite(dist) || dist < 1e-4f) return {0.0f, 0.0f, -1.0f};
    const float inv = 1.0f / dist;
    return {rx * inv, ry * inv, rz * inv};
}

// ---------------------------------------------------------------------------
// SpatialProcessor (Steam Audio per-voice HRTF / 5.1 / 7.1 + LFE filter)
// ---------------------------------------------------------------------------
struct SpatialProcessor::Impl {
    IPLContext ctx = nullptr;
    IPLHRTF hrtf = nullptr;
    std::array<IPLBinauralEffect, kVoiceCount> binaural{};
    std::array<IPLPanningEffect, kVoiceCount> panning{};
    AudioMode panning_mode = AudioMode::Stereo;
    bool initialized = false;

    // Reusable scratch buffers for single-voice Steam Audio apply calls.
    float tmp_out[kMaxChannels][kFrameSize] = {};
    float zero_in[kFrameSize] = {};

    ~Impl() { Shutdown(); }

    void Shutdown() {
        SteamAudioApi& api = Api();
        if (!api.loaded) return;
        ReleasePanning();
        for (auto& fx : binaural) {
            if (fx) api.BinauralRelease(&fx);
            fx = nullptr;
        }
        if (hrtf) api.HRTFRelease(&hrtf);
        hrtf = nullptr;
        if (ctx) api.ContextRelease(&ctx);
        ctx = nullptr;
        initialized = false;
    }

    void ReleasePanning() {
        SteamAudioApi& api = Api();
        if (!api.loaded) return;
        for (auto& fx : panning) {
            if (fx) api.PanningRelease(&fx);
            fx = nullptr;
        }
        panning_mode = AudioMode::Stereo;
    }

    bool EnsureContext() {
        if (initialized) return ctx != nullptr;
        initialized = true;
        SteamAudioApi& api = Api();
        if (!api.EnsureLoaded()) return false;

        IPLContextSettings settings{};
        settings.version = STEAMAUDIO_VERSION;
        settings.simdLevel = IPL_SIMDLEVEL_AVX2;
        if (api.ContextCreate(&settings, &ctx) != IPL_STATUS_SUCCESS || !ctx) {
            std::fprintf(stderr, "[sound] Steam Audio iplContextCreate failed; using fallback panner\n");
            ctx = nullptr;
            return false;
        }
        return true;
    }

    bool EnsureMode(AudioMode mode) {
        if (mode == AudioMode::Stereo) return false;
        if (!EnsureContext()) return false;

        SteamAudioApi& api = Api();
        IPLAudioSettings audio_settings{};
        audio_settings.samplingRate = kSampleRate;
        audio_settings.frameSize = kFrameSize;

        if (mode == AudioMode::Hrtf) {
            if (!hrtf) {
                IPLHRTFSettings hs{};
                hs.type = IPL_HRTFTYPE_DEFAULT;
                hs.volume = 1.0f;
                hs.normType = IPL_HRTFNORMTYPE_RMS;
                if (api.HRTFCreate(ctx, &audio_settings, &hs, &hrtf) != IPL_STATUS_SUCCESS || !hrtf) {
                    std::fprintf(stderr, "[sound] Steam Audio iplHRTFCreate failed; using fallback panner\n");
                    return false;
                }
            }
            for (auto& fx : binaural) {
                if (!fx) {
                    IPLBinauralEffectSettings bs{};
                    bs.hrtf = hrtf;
                    if (api.BinauralCreate(ctx, &audio_settings, &bs, &fx) != IPL_STATUS_SUCCESS) {
                        fx = nullptr;
                    }
                }
            }
            return hrtf != nullptr && binaural[0] != nullptr;
        }

        if (mode == AudioMode::Surround51 || mode == AudioMode::Surround71) {
            if (panning_mode != mode) {
                ReleasePanning();
                IPLPanningEffectSettings ps{};
                ps.speakerLayout.type = (mode == AudioMode::Surround71) ? IPL_SPEAKERLAYOUTTYPE_SURROUND_7_1
                                                                        : IPL_SPEAKERLAYOUTTYPE_SURROUND_5_1;
                for (auto& fx : panning) {
                    if (api.PanningCreate(ctx, &audio_settings, &ps, &fx) != IPL_STATUS_SUCCESS) {
                        fx = nullptr;
                    }
                }
                panning_mode = mode;
            }
            return panning[0] != nullptr;
        }
        return false;
    }
};

SpatialProcessor::SpatialProcessor() : impl_(new Impl()) {}
SpatialProcessor::~SpatialProcessor() { delete impl_; }

void SpatialProcessor::Configure(AudioMode mode) {
    if (mode != mode_) {
        mode_ = mode;
        tail_active_.fill(false);
        panning_primed_.fill(false);
        lfe_z1_ = lfe_z2_ = 0.0;
    }
    if (mode != AudioMode::Stereo) impl_->EnsureMode(mode);
}

void SpatialProcessor::ResetVoice(u32 voice_index) {
    if (voice_index >= kVoiceCount) return;
    tail_active_[voice_index] = false;
    panning_primed_[voice_index] = false;
    last_dir_[voice_index] = {0.0f, 0.0f, -1.0f};
    last_blend_[voice_index] = 1.0f;
    SteamAudioApi& api = Api();
    if (!api.loaded) return;
    if (impl_->binaural[voice_index]) api.BinauralReset(impl_->binaural[voice_index]);
    if (impl_->panning[voice_index]) api.PanningReset(impl_->panning[voice_index]);
}

void SpatialProcessor::ResetAll() {
    for (u32 i = 0; i < kVoiceCount; ++i) ResetVoice(i);
    lfe_z1_ = lfe_z2_ = 0.0f;
}

bool SpatialProcessor::UsingSteamAudio() const {
    if (mode_ == AudioMode::Stereo || !impl_ || !impl_->ctx) return false;
    if (mode_ == AudioMode::Hrtf) return impl_->hrtf != nullptr && impl_->binaural[0] != nullptr;
    return impl_->panning_mode == mode_ && impl_->panning[0] != nullptr;
}

bool SpatialProcessor::HasTail(u32 voice_index) const {
    return voice_index < kVoiceCount && tail_active_[voice_index];
}

bool SpatialProcessor::ProcessVoice(u32 voice_index, const float* mono_in, Vec3 dir, float distance,
                                    float out_planar[kMaxChannels][kFrameSize], float lfe_accum[kFrameSize]) {
    if (voice_index >= kVoiceCount || mode_ == AudioMode::Stereo) return false;

    const u32 out_ch = OutputChannelsForMode(mode_);
    const float blend = NearFieldBlend(distance);
    last_dir_[voice_index] = dir;
    last_blend_[voice_index] = blend;

    // Accumulate mono signal for LFE bass management in 5.1 / 7.1.
    if (out_ch >= 6) {
        for (u32 i = 0; i < kFrameSize; ++i) lfe_accum[i] += mono_in[i];
    }

    SteamAudioApi& api = Api();
    if (mode_ == AudioMode::Hrtf && impl_->binaural[voice_index] && impl_->hrtf && api.loaded) {
        float* in_ptrs[1] = {const_cast<float*>(mono_in)};
        float* out_ptrs[2] = {impl_->tmp_out[0], impl_->tmp_out[1]};
        IPLAudioBuffer in_buf{1, IPLint32(kFrameSize), in_ptrs};
        IPLAudioBuffer out_buf{2, IPLint32(kFrameSize), out_ptrs};
        IPLBinauralEffectParams params{};
        params.direction = {dir.x, dir.y, dir.z};
        params.interpolation = IPL_HRTFINTERPOLATION_BILINEAR;
        params.spatialBlend = blend;
        params.hrtf = impl_->hrtf;
        params.peakDelays = nullptr;
        const IPLAudioEffectState state = api.BinauralApply(impl_->binaural[voice_index], &params, &in_buf, &out_buf);
        for (u32 i = 0; i < kFrameSize; ++i) {
            out_planar[0][i] += impl_->tmp_out[0][i];
            out_planar[1][i] += impl_->tmp_out[1][i];
        }
        tail_active_[voice_index] = (state == IPL_AUDIOEFFECTSTATE_TAILREMAINING);
        return tail_active_[voice_index];
    }

    if ((mode_ == AudioMode::Surround51 || mode_ == AudioMode::Surround71) && impl_->panning_mode == mode_ &&
        impl_->panning[voice_index] && api.loaded) {
        float* in_ptrs[1] = {const_cast<float*>(mono_in)};
        float* out_ptrs[kMaxChannels];
        for (u32 c = 0; c < out_ch; ++c) out_ptrs[c] = impl_->tmp_out[c];
        IPLAudioBuffer in_buf{1, IPLint32(kFrameSize), in_ptrs};
        IPLAudioBuffer out_buf{IPLint32(out_ch), IPLint32(kFrameSize), out_ptrs};
        IPLPanningEffectParams params{};
        params.direction = {dir.x, dir.y, dir.z};
        if (!panning_primed_[voice_index]) {
            // Prime Steam Audio's 1-block panning crossfade with silence at the
            // initial direction so newly keyed-on sounds never flash on FL.
            float* zero_ptrs[1] = {impl_->zero_in};
            IPLAudioBuffer zero_buf{1, IPLint32(kFrameSize), zero_ptrs};
            api.PanningApply(impl_->panning[voice_index], &params, &zero_buf, &out_buf);
            panning_primed_[voice_index] = true;
        }
        api.PanningApply(impl_->panning[voice_index], &params, &in_buf, &out_buf);

        const float near_fill = (1.0f - blend) * kInvSqrt2;
        for (u32 c = 0; c < out_ch; ++c) {
            if (c == 3) continue;  // LFE handled by dedicated low-pass bus
            for (u32 i = 0; i < kFrameSize; ++i) out_planar[c][i] += impl_->tmp_out[c][i] * blend;
        }
        if (near_fill > 1e-5f) {
            for (u32 i = 0; i < kFrameSize; ++i) {
                const float nf = mono_in[i] * near_fill;
                out_planar[0][i] += nf;
                out_planar[1][i] += nf;
            }
        }
        tail_active_[voice_index] = false;
        return false;
    }

    // Fallback equal-power VBAP / stereo panning when Steam Audio runtime is absent.
    float gains[kMaxChannels];
    ComputeFallbackSpeakerGains(mode_, dir, gains);
    const float near_fill = (1.0f - blend) * kInvSqrt2;
    for (u32 c = 0; c < out_ch; ++c) {
        if (out_ch >= 6 && c == 3) continue;
        const float g = gains[c] * blend + ((c < 2) ? near_fill : 0.0f);
        if (g == 0.0f) continue;
        for (u32 i = 0; i < kFrameSize; ++i) out_planar[c][i] += mono_in[i] * g;
    }
    tail_active_[voice_index] = false;
    return false;
}

bool SpatialProcessor::DrainVoiceTail(u32 voice_index, float out_planar[kMaxChannels][kFrameSize]) {
    if (voice_index >= kVoiceCount || !tail_active_[voice_index]) return false;
    SteamAudioApi& api = Api();
    if (mode_ != AudioMode::Hrtf || !impl_->binaural[voice_index] || !impl_->hrtf || !api.loaded) {
        tail_active_[voice_index] = false;
        return false;
    }
    float* in_ptrs[1] = {impl_->zero_in};
    float* out_ptrs[2] = {impl_->tmp_out[0], impl_->tmp_out[1]};
    IPLAudioBuffer in_buf{1, IPLint32(kFrameSize), in_ptrs};
    IPLAudioBuffer out_buf{2, IPLint32(kFrameSize), out_ptrs};
    IPLBinauralEffectParams params{};
    const Vec3 d = last_dir_[voice_index];
    params.direction = {d.x, d.y, d.z};
    params.interpolation = IPL_HRTFINTERPOLATION_BILINEAR;
    params.spatialBlend = last_blend_[voice_index];
    params.hrtf = impl_->hrtf;
    params.peakDelays = nullptr;
    const IPLAudioEffectState state = api.BinauralApply(impl_->binaural[voice_index], &params, &in_buf, &out_buf);
    for (u32 i = 0; i < kFrameSize; ++i) {
        out_planar[0][i] += impl_->tmp_out[0][i];
        out_planar[1][i] += impl_->tmp_out[1][i];
    }
    tail_active_[voice_index] = (state == IPL_AUDIOEFFECTSTATE_TAILREMAINING);
    return tail_active_[voice_index];
}

void SpatialProcessor::FilterLfe(const float lfe_in[kFrameSize], float lfe_out[kFrameSize]) {
    // 2nd-order Butterworth LPF at fc = 95 Hz, fs = 48000 Hz, Q = 1/sqrt(2),
    // Direct Form II Transposed in double precision.
    constexpr double kB0 = 3.8322764778365186e-5;
    constexpr double kB1 = 7.664552955673037e-5;
    constexpr double kB2 = 3.8322764778365186e-5;
    constexpr double kA1 = -1.982414035703289;
    constexpr double kA2 = 0.9825673267624023;
    constexpr double kLfeGain = 0.45;

    double z1 = lfe_z1_;
    double z2 = lfe_z2_;
    for (u32 i = 0; i < kFrameSize; ++i) {
        const double x = double(lfe_in[i]);
        const double y = kB0 * x + z1;
        z1 = kB1 * x - kA1 * y + z2;
        z2 = kB2 * x - kA2 * y;
        lfe_out[i] = float(y * kLfeGain);
    }
    // Flush denormals.
    lfe_z1_ = (std::fabs(z1) < 1e-24) ? 0.0 : z1;
    lfe_z2_ = (std::fabs(z2) < 1e-24) ? 0.0 : z2;
}

}  // namespace ac2::sound::spatial
