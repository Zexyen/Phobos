/*
 * Native host audio mixer for Armored Core 2 (mixer.h).
 *
 * Replaces the software-emulated SPU2 hardware model (spu2.cpp) with a host
 * 48 kHz stereo mixer tailored to AC2's native sound driver:
 *   - Pre-decoded VAG/ADPCM sample cache with 3-sample Gaussian history and
 *     steady-state loop buffers (no per-block nibble decoding in the mix loop,
 *     no 2 MiB SPU2 RAM capture/IRQA emulation).
 *   - Active-voice bitmask iteration across both logical cores (48 voices).
 *   - Exact 4-point Gaussian interpolation and PS2 ADSR envelopes (ENVX/ENDX).
 *   - Direct zero-copy PCM streaming from IOP ring buffers for ADS music/voices
 *     (core 1) and SDR movie audio (core 0), with exact half-buffer callbacks.
 *   - Dedicated host s16 delay-buffer 24 kHz reverb with 39-tap half-band FIR
 *     resampling, bypassed when disabled.
 *
 * Set AC2_SOUND_SPU2=1 to route the same mixer API through ps2host::iop::Sd*
 * into the emulated SPU2 as an A/B reference.
 */

#include "mixer.h"
#include "sound.h"
#include "spatial.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace ac2::sound::mixer {
namespace {

constexpr u32 kSampleRate = 48000;
constexpr u32 kBankSize = 2u << 20;
constexpr u32 kBankMask = kBankSize - 1;
constexpr u32 kSamplesPerBlock = 28;
constexpr u32 kBlockBytes = 16;

inline s32 Clamp16(s32 v) { return std::min(32767, std::max(-32768, v)); }

inline u32 TrailingZeros(u32 mask) {
#ifdef _MSC_VER
    unsigned long idx = 0;
    _BitScanForward(&idx, mask);
    return u32(idx);
#else
    return u32(__builtin_ctz(mask));
#endif
}

inline s32 FixedVolume(u32 reg) {
    if (reg & 0x8000) return 0x7FFF;
    return s32(s16(u16(reg << 1)));
}

inline s32 Signed16(u32 reg) { return s32(s16(u16(reg))); }

/* Standard 4-point Gaussian interpolation table (512 entries, psx-spx). */
const s16 kGauss[512] = {
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 3, 3,
    3, 4, 4, 5, 5, 6, 7, 7, 8, 9, 9, 10, 11, 12, 13, 14,
    15, 16, 17, 18, 19, 21, 22, 24, 25, 27, 28, 30, 32, 33, 35, 37,
    39, 41, 44, 46, 48, 51, 53, 56, 58, 61, 64, 67, 70, 73, 77, 80,
    84, 87, 91, 95, 99, 103, 107, 111, 116, 120, 125, 130, 135, 140, 145, 150,
    156, 161, 167, 173, 179, 186, 192, 199, 205, 212, 219, 227, 234, 242, 250, 257,
    266, 274, 283, 291, 300, 309, 319, 328, 338, 348, 358, 369, 379, 390, 401, 412,
    424, 436, 448, 460, 473, 485, 498, 512, 525, 539, 553, 567, 582, 597, 612, 627,
    643, 659, 675, 692, 708, 726, 743, 761, 779, 797, 816, 835, 854, 874, 894, 914,
    935, 956, 977, 999, 1020, 1043, 1066, 1089, 1112, 1136, 1160, 1184, 1209, 1234, 1260, 1286,
    1312, 1339, 1366, 1394, 1422, 1450, 1479, 1508, 1537, 1567, 1598, 1628, 1660, 1691, 1723, 1756,
    1789, 1822, 1856, 1890, 1924, 1959, 1995, 2031, 2067, 2104, 2141, 2179, 2217, 2256, 2295, 2334,
    2374, 2415, 2456, 2497, 2539, 2582, 2624, 2668, 2712, 2756, 2801, 2846, 2892, 2938, 2985, 3032,
    3079, 3128, 3176, 3225, 3275, 3325, 3376, 3427, 3479, 3531, 3584, 3637, 3691, 3745, 3799, 3855,
    3910, 3967, 4023, 4081, 4138, 4197, 4255, 4315, 4374, 4435, 4495, 4557, 4619, 4681, 4744, 4807,
    4871, 4935, 5000, 5065, 5131, 5197, 5264, 5332, 5399, 5468, 5536, 5606, 5676, 5746, 5817, 5888,
    5959, 6032, 6104, 6177, 6251, 6325, 6400, 6475, 6550, 6626, 6702, 6779, 6856, 6934, 7012, 7091,
    7170, 7249, 7329, 7409, 7490, 7571, 7653, 7735, 7817, 7900, 7983, 8066, 8150, 8234, 8319, 8404,
    8489, 8575, 8661, 8748, 8834, 8922, 9009, 9097, 9185, 9273, 9362, 9451, 9541, 9630, 9720, 9811,
    9901, 9992, 10083, 10174, 10266, 10358, 10450, 10542, 10635, 10727, 10820, 10913, 11007, 11100, 11194, 11288,
    11382, 11476, 11571, 11665, 11760, 11855, 11950, 12045, 12140, 12236, 12331, 12427, 12522, 12618, 12714, 12809,
    12905, 13001, 13097, 13193, 13289, 13385, 13481, 13577, 13673, 13769, 13865, 13961, 14056, 14152, 14248, 14343,
    14439, 14534, 14630, 14725, 14820, 14915, 15010, 15104, 15199, 15293, 15387, 15481, 15575, 15669, 15762, 15855,
    15948, 16041, 16133, 16226, 16317, 16409, 16500, 16592, 16682, 16773, 16863, 16953, 17042, 17131, 17220, 17308,
    17396, 17484, 17571, 17658, 17744, 17830, 17916, 18001, 18086, 18170, 18254, 18337, 18420, 18502, 18584, 18665,
    18746, 18826, 18905, 18985, 19063, 19141, 19219, 19295, 19372, 19447, 19522, 19597, 19671, 19744, 19816, 19888,
    19959, 20030, 20100, 20169, 20238, 20306, 20373, 20439, 20505, 20570, 20634, 20698, 20760, 20822, 20884, 20944,
    21004, 21063, 21121, 21178, 21235, 21290, 21345, 21399, 21452, 21505, 21556, 21607, 21657, 21706, 21754, 21801,
    21848, 21893, 21938, 21982, 22025, 22066, 22107, 22148, 22187, 22225, 22262, 22299, 22334, 22369, 22402, 22435,
    22467, 22498, 22527, 22556, 22584, 22611, 22637, 22662, 22686, 22709, 22731, 22752, 22772, 22791, 22809, 22826,
    22842, 22857, 22872, 22885, 22897, 22908, 22918, 22927, 22935, 22942, 22948, 22953, 22957, 22960, 22962, 22963
};

/* Reverb presets (SD_EFFECT_MODE_OFF .. PIPE, ps2sdk libsd). */
const u32 kEffectSizes[10] = {0x1, 0x26C, 0x1F4, 0x484, 0x6FE, 0xADE, 0xF6C, 0x1804, 0x1804, 0x3C0};
const u32 kEffectParams[10][16] = {
    {0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00010001, 0x00000000, 0x00000000,
     0x00000000, 0x00010001, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000},
    {0x005B007D, 0x54B86D80, 0x0000BED0, 0xBA800000, 0x53005800, 0x033304D6, 0x022703F0, 0x01EF0374,
     0x01B70336, 0x01B60335, 0x01B50334, 0x01B50334, 0x01B50334, 0x013601B4, 0x005C00B8, 0x80008000},
    {0x00250033, 0x4FA870F0, 0x4410BCE0, 0x9C00C0F0, 0x4EC05280, 0x031B03E4, 0x02AF03A4, 0x02660372,
     0x025D031C, 0x018E025C, 0x0135022F, 0x00B701D2, 0x00B5018F, 0x008000B4, 0x0026004C, 0x80008000},
    {0x007F00B1, 0x4FA870F0, 0x4510BCE0, 0xB4C0BEF0, 0x4EC05280, 0x076B0904, 0x065F0824, 0x061607A2,
     0x05ED076C, 0x042E05EC, 0x0305050F, 0x02B70462, 0x0265042F, 0x01B20264, 0x00800100, 0x80008000},
    {0x00A900E3, 0x4FA86F60, 0x4510BCE0, 0xA680BEF0, 0x52C05680, 0x0B580DFB, 0x0A3C0D09, 0x09730BD9,
     0x08DA0B59, 0x05E908D9, 0x04B007EC, 0x03D206EF, 0x031D05EA, 0x0238031C, 0x00AA0154, 0x80008000},
    {0x013901A5, 0x50006000, 0xB8004C00, 0xC000BC00, 0x5C006000, 0x11BB15BA, 0x10BD14C2, 0x0DC111BC,
     0x0DC311C0, 0x09C10DC0, 0x07C10BC4, 0x06CD0A00, 0x05C109C2, 0x041A05C0, 0x013A0274, 0x80008000},
    {0x0231033D, 0x50007E00, 0xB000B400, 0xB0004C00, 0x54006000, 0x1A311ED6, 0x183B1D14, 0x16B21BC2,
     0x15EF1A32, 0x105515EE, 0x0F2D1334, 0x0C5D11F6, 0x0AE11056, 0x07A20AE0, 0x02320464, 0x80008000},
    {0x00030003, 0x7FFF7FFF, 0x00000000, 0x81000000, 0x00000000, 0x0FFD1FFD, 0x00091009, 0x00000000,
     0x00091009, 0x1FFF1FFF, 0x1FFE1FFE, 0x1FFE1FFE, 0x1FFE1FFE, 0x10041008, 0x00041008, 0x80008000},
    {0x00030003, 0x7FFF7FFF, 0x00000000, 0x00000000, 0x00000000, 0x0FFD1FFD, 0x00091009, 0x00000000,
     0x00091009, 0x1FFF1FFF, 0x1FFE1FFE, 0x1FFE1FFE, 0x1FFE1FFE, 0x10041008, 0x00041008, 0x80008000},
    {0x00130017, 0x4FA870F0, 0x4510BCE0, 0x8500BEF0, 0x54C05F80, 0x02AF0371, 0x01DF02E5, 0x01D702B0,
     0x026A0358, 0x011E01D6, 0x00B1012D, 0x0059011F, 0x00E301A0, 0x00400058, 0x00140028, 0x80008000},
};

enum ReverbReg : int {
    kDApf1 = 0, kDApf2 = 1, kVIir = 2, kVComb1 = 3, kVComb2 = 4, kVComb3 = 5, kVComb4 = 6, kVWall = 7,
    kVApf1 = 8, kVApf2 = 9, kMLSame = 10, kMRSame = 11, kMLComb1 = 12, kMRComb1 = 13, kMLComb2 = 14,
    kMRComb2 = 15, kDLSame = 16, kDRSame = 17, kMLDiff = 18, kMRDiff = 19, kMLComb3 = 20, kMRComb3 = 21,
    kMLComb4 = 22, kMRComb4 = 23, kDLDiff = 24, kDRDiff = 25, kMLApf1 = 26, kMRApf1 = 27, kMLApf2 = 28,
    kMRApf2 = 29, kVLIn = 30, kVRIn = 31
};

/* 39-tap half-band FIR for 48 kHz <-> 24 kHz reverb resampling (psx-spx). */
const s32 kReverbFir[20] = {
    0x4000, 0x2806, 0, -0x0B90, 0, 0x0534, 0, -0x0268, 0, 0x010A,
    0, -0x0067, 0, 0x0023, 0, -0x000A, 0, 0x0002, 0, -0x0001
};

inline s32 ReverbFir(const s32* ring, u32 at) {
    const u32 mid = at - 19;
    s64 sum = s64(ring[mid & 63]) * kReverbFir[0];
    for (u32 k = 1; k < 20; k += 2)
        sum += s64(ring[(mid - k) & 63] + ring[(mid + k) & 63]) * kReverbFir[k];
    return s32(sum >> 15);
}

inline s32 ReverbMul(s32 a, u16 coeff) {
    return s32((s64(a) * s16(coeff)) >> 15);
}

void DecodeAdpcmBlock(const u8* block, s16 out[kSamplesPerBlock], s32& older, s32& old) {
    static const s32 kF0[5] = {0, 60, 115, 98, 122};
    static const s32 kF1[5] = {0, 0, -52, -55, -60};
    u32 shift = block[0] & 15u;
    if (shift > 12) shift = 9;
    const u32 filter = std::min<u32>((block[0] >> 4) & 7u, 4u);
    const s32 f0 = kF0[filter], f1 = kF1[filter];
    for (u32 i = 0; i < kSamplesPerBlock; ++i) {
        const u32 nibble = (block[2 + (i >> 1)] >> ((i & 1) * 4)) & 15u;
        s32 s = s32(s16(u16(nibble << 12))) >> shift;
        s += (old * f0 + older * f1 + 32) >> 6;
        s = Clamp16(s);
        older = old;
        old = s;
        out[i] = s16(s);
    }
}

/* Pre-decoded VAG waveform: flat s16 PCM with 3-sample Gaussian wrap history. */
struct DecodedSample {
    std::vector<s16> first;   // [0..2] = {0,0,0}, [3..3+total_samples-1] = intro + first pass
    std::vector<s16> loop;    // [0..2] = last 3 of loop, [3..3+loop_samples-1] = steady-state loop
    u32 total_samples = 0;
    u32 loop_samples = 0;
    u32 byte_start = 0;       // lowest raw bank byte touched
    u32 byte_end = 0;         // highest raw bank byte touched (exclusive)
    bool loops = false;
};

/* Host volume level: fixed 15-bit signed or SPU2 sweep (bit 15 set). */
struct Level {
    u32 reg = 0;
    s32 now = 0;
    u32 counter = 0;
    Level() = default;
    explicit Level(u32 value) { Set(value); }
    bool Sweeping() const { return (reg & 0x8000u) != 0; }
    void Set(u32 value) {
        reg = value & 0xFFFFu;
        if (!(reg & 0x8000u)) now = FixedVolume(reg);
        counter = 0;
    }
    void Step() {
        if (reg & 0x8000u) Sweep();
    }
    void Sweep() {
        const u32 rate = reg & 0x7Fu;
        if (rate == 0x7Fu) return;
        const bool exp = (reg & 0x4000u) != 0, dec = (reg & 0x2000u) != 0, neg = (reg & 0x1000u) != 0;
        s32 mag = now < 0 ? -now : now;
        const u32 shift = rate >> 2;
        s32 step = dec ? -8 + s32(rate & 3u) : 7 - s32(rate & 3u);
        if (shift < 11) step <<= 11 - shift;
        u32 inc = shift > 11 ? (shift - 11 >= 16 ? 0u : 0x8000u >> (shift - 11)) : 0x8000u;
        if (exp) {
            if (dec) {
                step = s32((s64(step) * mag) >> 15);
            } else if (mag >= 0x6000) {
                if (shift < 10) step >>= 2;
                else if (shift >= 11) inc >>= 2;
                else { step >>= 1; inc >>= 1; }
            }
        }
        counter += inc;
        if (counter < 0x8000u) return;
        counter = 0;
        mag = std::min(0x7FFF, std::max(0, mag + step));
        now = neg ? -mag : mag;
    }
};

enum class Phase : u8 { Off, Attack, Decay, Sustain, Release };

struct Voice {
    u32 pitch = 0;
    u32 sample_addr = 0;
    u32 adsr1 = 0, adsr2 = 0;
    u32 voll = 0, volr = 0;
    u16 mono_vol = 0;
    Level left, right;

    // 3D spatialization binding (captured on KeyOn from EE SE slot).
    bool spatial_3d = false;
    u8 se_slot = 0xFF;
    u32 se_gen = 0;
    spatial::Vec3 world_pos_ac2{};

    std::shared_ptr<const DecodedSample> decoded;
    const s16* buf = nullptr;   // active waveform buffer (first or loop)
    u32 buf_len = 0;            // samples in active buffer (excluding 3-sample prefix)
    u64 pos = 0;                // fixed-point 52.12 sample cursor into buf
    bool in_loop = false;

    Phase phase = Phase::Off;
    s32 level = 0;
    u32 env_counter = 0;
    u64 rate_key = ~0ull;
    s32 rate_step = 0;
    u32 rate_inc = 0, rate_shift = 0;
    bool rate_dec = false, rate_exp = false;
};

struct ReverbEngine {
    bool enabled = false;
    u32 mode = 0, delay = 0, feedback = 0;
    s32 depth_left = 0, depth_right = 0;
    u32 evoll = 0, evolr = 0;
    u16 regs[32] = {};

    std::vector<s16> buf;       // host delay buffer, sample-indexed
    u32 size = 0;               // delay buffer length in samples
    u32 pos = 0;                // current write/read origin in samples

    // Precomputed sample offsets (modulo size) for the 24 kHz step.
    u32 t_ml_same = 0, t_ml_same_prev = 0, t_mr_same = 0, t_mr_same_prev = 0;
    u32 t_dl_same = 0, t_dr_same = 0;
    u32 t_ml_diff = 0, t_ml_diff_prev = 0, t_mr_diff = 0, t_mr_diff_prev = 0;
    u32 t_dl_diff = 0, t_dr_diff = 0;
    u32 t_ml_comb[4] = {}, t_mr_comb[4] = {};
    u32 t_ml_apf1 = 0, t_ml_apf1_d = 0, t_mr_apf1 = 0, t_mr_apf1_d = 0;
    u32 t_ml_apf2 = 0, t_ml_apf2_d = 0, t_mr_apf2 = 0, t_mr_apf2_d = 0;

    s32 out_left = 0, out_right = 0;
    s32 fir_in[2][64] = {}, fir_up[2][64] = {};
    u32 fir_at = 0;
    u32 fir_clean = 64;         // >= 64 means fir_up strictly alternates zeros
    u32 fir_last_odd = 2;       // last (sample & 1) seen while enabled (2 = none)

    int Configure(u32 new_mode, s32 dl, s32 dr, u32 dly, u32 fb) {
        const bool clear = (new_mode & 0x100u) != 0;
        new_mode &= ~0x100u;
        if (new_mode > 9) return -1;
        u16 data[32];
        std::memcpy(data, kEffectParams[new_mode], sizeof data);
        mode = new_mode;
        depth_left = dl;
        depth_right = dr;
        delay = (new_mode == 7 || new_mode == 8) ? 0x80u : 0u;
        feedback = (new_mode == 7) ? 0x80u : 0u;
        if (new_mode == 7 || new_mode == 8) {
            const u16 d = u16((dly + 1) << 5);
            data[7] = u16((((fb << 7) + fb) << 1));
            data[10] = u16((d << 1) - data[0]);
            data[11] = u16(d - data[1]);
            data[16] = u16(data[17] + d);
            data[12] = u16(data[13] + d);
            data[27] = u16(data[29] + d);
            data[26] = u16(data[28] + d);
        }
        std::memcpy(regs, data, sizeof data);
        evoll = u32(dl) & 0xFFFFu;
        evolr = u32(dr) & 0xFFFFu;

        // Each 16-byte unit holds 8 s16 samples.
        const u32 new_size = kEffectSizes[new_mode] * 8u;
        if (buf.size() != new_size) {
            buf.assign(new_size, 0);
        } else if (clear) {
            std::fill(buf.begin(), buf.end(), s16(0));
        }
        size = new_size;
        pos = 0;
        if (clear) {
            out_left = out_right = 0;
            std::memset(fir_in, 0, sizeof fir_in);
            std::memset(fir_up, 0, sizeof fir_up);
            fir_clean = 64;
            fir_last_odd = 2;
        }

        // Precompute every sample tap offset once (register units = 8 bytes = 4 samples).
        auto at = [&](int reg) -> u32 { return size ? (u32(regs[reg]) * 4u) % size : 0u; };
        auto prev = [&](int reg) -> u32 { return size ? (at(reg) + size - 1u) % size : 0u; };
        auto delayed = [&](int reg, u32 by) -> u32 { return size ? (at(reg) + size - by) % size : 0u; };

        t_ml_same = at(kMLSame);       t_ml_same_prev = prev(kMLSame);
        t_mr_same = at(kMRSame);       t_mr_same_prev = prev(kMRSame);
        t_dl_same = at(kDLSame);       t_dr_same = at(kDRSame);
        t_ml_diff = at(kMLDiff);       t_ml_diff_prev = prev(kMLDiff);
        t_mr_diff = at(kMRDiff);       t_mr_diff_prev = prev(kMRDiff);
        t_dl_diff = at(kDLDiff);       t_dr_diff = at(kDRDiff);
        t_ml_comb[0] = at(kMLComb1);   t_mr_comb[0] = at(kMRComb1);
        t_ml_comb[1] = at(kMLComb2);   t_mr_comb[1] = at(kMRComb2);
        t_ml_comb[2] = at(kMLComb3);   t_mr_comb[2] = at(kMRComb3);
        t_ml_comb[3] = at(kMLComb4);   t_mr_comb[3] = at(kMRComb4);
        const u32 apf1 = at(kDApf1), apf2 = at(kDApf2);
        t_ml_apf1 = at(kMLApf1);       t_ml_apf1_d = delayed(kMLApf1, apf1);
        t_mr_apf1 = at(kMRApf1);       t_mr_apf1_d = delayed(kMRApf1, apf1);
        t_ml_apf2 = at(kMLApf2);       t_ml_apf2_d = delayed(kMLApf2, apf2);
        t_mr_apf2 = at(kMRApf2);       t_mr_apf2_d = delayed(kMRApf2, apf2);
        return 0;
    }

    void Step24k(s32 in_left, s32 in_right) {
        if (!size) return;
        s16* d = buf.data();
        const u32 p = pos, sz = size;
        auto rd = [&](u32 tap) -> s32 {
            u32 idx = p + tap;
            if (idx >= sz) idx -= sz;
            return s32(d[idx]);
        };
        auto wr = [&](u32 tap, s32 val) {
            u32 idx = p + tap;
            if (idx >= sz) idx -= sz;
            d[idx] = s16(Clamp16(val));
        };

        const u16* r = regs;
        const s32 lin = ReverbMul(in_left, r[kVLIn]);
        const s32 rin = ReverbMul(in_right, r[kVRIn]);

        const s32 ml_same_prev = rd(t_ml_same_prev);
        const s32 mr_same_prev = rd(t_mr_same_prev);
        const s32 ml_diff_prev = rd(t_ml_diff_prev);
        const s32 mr_diff_prev = rd(t_mr_diff_prev);

        const s32 lsame = ReverbMul(lin + ReverbMul(rd(t_dl_same), r[kVWall]) - ml_same_prev, r[kVIir]) + ml_same_prev;
        const s32 rsame = ReverbMul(rin + ReverbMul(rd(t_dr_same), r[kVWall]) - mr_same_prev, r[kVIir]) + mr_same_prev;
        const s32 ldiff = ReverbMul(lin + ReverbMul(rd(t_dr_diff), r[kVWall]) - ml_diff_prev, r[kVIir]) + ml_diff_prev;
        const s32 rdiff = ReverbMul(rin + ReverbMul(rd(t_dl_diff), r[kVWall]) - mr_diff_prev, r[kVIir]) + mr_diff_prev;
        wr(t_ml_same, lsame);
        wr(t_mr_same, rsame);
        wr(t_ml_diff, ldiff);
        wr(t_mr_diff, rdiff);

        s32 lout = ReverbMul(rd(t_ml_comb[0]), r[kVComb1]) + ReverbMul(rd(t_ml_comb[1]), r[kVComb2]) +
                   ReverbMul(rd(t_ml_comb[2]), r[kVComb3]) + ReverbMul(rd(t_ml_comb[3]), r[kVComb4]);
        s32 rout = ReverbMul(rd(t_mr_comb[0]), r[kVComb1]) + ReverbMul(rd(t_mr_comb[1]), r[kVComb2]) +
                   ReverbMul(rd(t_mr_comb[2]), r[kVComb3]) + ReverbMul(rd(t_mr_comb[3]), r[kVComb4]);

        const s32 apf1_ld = rd(t_ml_apf1_d);
        lout = Clamp16(lout - ReverbMul(apf1_ld, r[kVApf1]));
        wr(t_ml_apf1, lout);
        lout = ReverbMul(lout, r[kVApf1]) + apf1_ld;

        const s32 apf1_rd = rd(t_mr_apf1_d);
        rout = Clamp16(rout - ReverbMul(apf1_rd, r[kVApf1]));
        wr(t_mr_apf1, rout);
        rout = ReverbMul(rout, r[kVApf1]) + apf1_rd;

        const s32 apf2_ld = rd(t_ml_apf2_d);
        lout = Clamp16(lout - ReverbMul(apf2_ld, r[kVApf2]));
        wr(t_ml_apf2, lout);
        lout = ReverbMul(lout, r[kVApf2]) + apf2_ld;

        const s32 apf2_rd = rd(t_mr_apf2_d);
        rout = Clamp16(rout - ReverbMul(apf2_rd, r[kVApf2]));
        wr(t_mr_apf2, rout);
        rout = ReverbMul(rout, r[kVApf2]) + apf2_rd;

        out_left = Clamp16(lout);
        out_right = Clamp16(rout);
        pos = (p + 1u == sz) ? 0u : p + 1u;
    }
};

struct StreamChannel {
    const u8* data = nullptr;   // planar 16-bit stereo PCM in IOP RAM (0x200 L, 0x200 R per block)
    u32 iop_addr = 0;
    u32 size = 0;
    u32 frames = 0;             // (size / 0x400) * 256
    u32 sample_pos = 0;
    std::function<void(u32 core)> half_handler;

    u32 Half() const {
        if (!data || frames < 2) return 0;
        return sample_pos >= frames / 2 ? 1u : 0u;
    }
};

struct Core {
    Voice voices[24];
    u32 active_mask = 0;        // voices with phase != Phase::Off
    u32 sweep_mask = 0;         // voices with bit 15 set in voll or volr
    u32 endx = 0;
    u32 vmix_l = 0, vmix_r = 0, vmix_el = 0, vmix_er = 0;
    u32 mmix = 0xFFF;
    u32 avoll = 0x7FFF, avolr = 0x7FFF;
    u32 bvoll = 0x7FFF, bvolr = 0x7FFF;
    u32 mvoll = 0x3FFF, mvolr = 0x3FFF;
    Level main_left{0x3FFF}, main_right{0x3FFF};
    s32 input_gain = 65536, input_gain_target = 65536;
    u32 input_gain_remaining = 0;
    StreamChannel stream;
    ReverbEngine reverb;
};

class HostAudioMixer final : public ps2host::iop::NativeAudioMixer {
public:
    HostAudioMixer() { Reset(); }

    void Reset() {
        for (Core& c : cores_) c = Core{};
        cores_[0].mmix = 0xFF0;
        cores_[1].mmix = 0xFFC;
        raw_banks_.clear();
        uploaded_end_ = 0;
        sample_cache_.clear();
        start_us_ = 0;
        clock_ = 0;
        mixed_.clear();
        last_spatial_mode_ = spatial::AudioMode::Stereo;
        ResetSpatialBuffers();
        spatial_proc_.ResetAll();
    }

    void InitCores() {
        for (Core& c : cores_) {
            c.vmix_l = c.vmix_r = c.vmix_el = c.vmix_er = 0xFFFFFFu;
        }
    }

    void SetOutput(Output output) override { output_ = std::move(output); }
    void SetOutputFloat(OutputFloat output) override { output_float_ = std::move(output); }

    void SetInputVolume(u32 core, u32 percent) override {
        Core& c = cores_[core & 1u];
        const s32 target = s32(std::min<u32>(percent, 200u) * 65536u / 100u);
        if (target == c.input_gain_target) return;
        c.input_gain_target = target;
        c.input_gain_remaining = 240;  // 5 ms click-free ramp at 48 kHz
    }

    u64 PlayedUs() const override { return start_us_ + clock_ * 1000000ull / kSampleRate; }

    u32 UploadSampleData(u32 mode, u32 iop_address, u32 bank_address, u32 size) {
        mode &= 0xFFFFu;
        u8* data = size ? Iop(iop_address, size) : nullptr;
        const u32 dir = mode & 3u;
        if (dir == 0 && data && size) {
            if (raw_banks_.empty()) raw_banks_.assign(kBankSize, 0);
            const u32 dst = bank_address & kBankMask;
            const u32 first = std::min(size, kBankSize - dst);
            std::memcpy(raw_banks_.data() + dst, data, first);
            if (size > first) {
                const u32 rest = std::min(size - first, kBankSize);
                std::memcpy(raw_banks_.data(), data + first, rest);
                uploaded_end_ = kBankSize;
                InvalidateCache(0, rest);
            }
            uploaded_end_ = std::max(uploaded_end_, dst + first);
            InvalidateCache(dst, dst + first);
        } else if (dir == 1 && data && size) {
            if (raw_banks_.empty()) {
                std::memset(data, 0, size);
            } else {
                const u32 src = bank_address & kBankMask;
                const u32 first = std::min(size, kBankSize - src);
                std::memcpy(data, raw_banks_.data() + src, first);
                if (size > first) {
                    const u32 rest = std::min(size - first, kBankSize);
                    std::memcpy(data + first, raw_banks_.data(), rest);
                }
            }
        }
        // AC2 (PS2 SDK 1.6) libsd returns the unrounded transfer byte count
        // (0 for IO mode). AC2's EE sound bank loader (0x00278EF8, 0x002791B4,
        // 0x00279268, 0x002795A8) compares RPC 0x90's return value against the
        // exact chunk size, which is 16-byte ADPCM aligned (not 64-byte).
        return (mode & 8u) ? 0u : size;
    }

    void SetCoreMainVolume(u32 core, u16 left, u16 right) {
        Core& c = cores_[core & 1u];
        c.mvoll = left;
        c.main_left.Set(left);
        c.mvolr = right;
        c.main_right.Set(right);
    }

    void SetCoreMix(u32 core, u32 mmix) {
        cores_[core & 1u].mmix = mmix & ((core & 1u) ? 0xFFFu : 0xFF0u);
    }

    void SetCoreExtVolume(u32 core, u16 left, u16 right) {
        Core& c = cores_[core & 1u];
        c.avoll = left;
        c.avolr = right;
    }

    void SetCoreStreamVolume(u32 core, u16 left, u16 right) {
        Core& c = cores_[core & 1u];
        c.bvoll = left;
        c.bvolr = right;
    }

    void SetCoreEffectVolume(u32 core, u16 left, u16 right) {
        Core& c = cores_[core & 1u];
        c.reverb.evoll = left;
        c.reverb.evolr = right;
    }

    void SetCoreEffectEnabled(u32 core, bool enabled) {
        cores_[core & 1u].reverb.enabled = enabled;
    }

    int SetEffect(u32 core, u32 mode, s32 depth_l, s32 depth_r, u32 delay, u32 feedback) {
        return cores_[core & 1u].reverb.Configure(mode, depth_l, depth_r, delay, feedback);
    }

    void GetEffect(u32 core, u32 out[6]) const {
        const ReverbEngine& r = cores_[core & 1u].reverb;
        out[0] = core & 1u;
        out[1] = r.mode;
        out[2] = u32(r.depth_left);
        out[3] = u32(r.depth_right);
        out[4] = r.delay;
        out[5] = r.feedback;
    }

    void SetVoiceVolume(u32 core, u32 voice, u16 left, u16 right) {
        Core& c = cores_[core & 1u];
        const u32 vn = voice % 24u;
        Voice& v = c.voices[vn];
        v.voll = left;
        v.left.Set(left);
        v.volr = right;
        v.right.Set(right);
        const u32 bit = 1u << vn;
        if (v.left.Sweeping() || v.right.Sweeping()) c.sweep_mask |= bit;
        else c.sweep_mask &= ~bit;
    }

    void SetVoiceMonoVolume(u32 core, u32 voice, u16 mono_vol) {
        cores_[core & 1u].voices[voice % 24u].mono_vol = mono_vol & 0x3FFFu;
    }

    void SetVoiceSpatial(u32 core, u32 voice, bool is_3d, u8 se_slot, u32 se_gen, float x, float y, float z) {
        Voice& v = cores_[core & 1u].voices[voice % 24u];
        v.spatial_3d = is_3d;
        v.se_slot = se_slot;
        v.se_gen = se_gen;
        v.world_pos_ac2 = {x, y, z};
    }

    void SetVoicePitch(u32 core, u32 voice, u16 pitch) {
        cores_[core & 1u].voices[voice % 24u].pitch = pitch & 0x3FFFu;
    }

    void SetVoiceSample(u32 core, u32 voice, u32 sample_address) {
        cores_[core & 1u].voices[voice % 24u].sample_addr = sample_address & kBankMask;
    }

    void SetVoiceAdsr(u32 core, u32 voice, u16 adsr1, u16 adsr2) {
        Voice& v = cores_[core & 1u].voices[voice % 24u];
        v.adsr1 = adsr1;
        v.adsr2 = adsr2;
    }

    void SetVoiceAdsr2(u32 core, u32 voice, u16 adsr2) {
        cores_[core & 1u].voices[voice % 24u].adsr2 = adsr2;
    }

    void SetCoreVoiceMasks(u32 core, u32 l, u32 r, u32 el, u32 er) {
        Core& c = cores_[core & 1u];
        c.vmix_l = l & 0xFFFFFFu;
        c.vmix_r = r & 0xFFFFFFu;
        c.vmix_el = el & 0xFFFFFFu;
        c.vmix_er = er & 0xFFFFFFu;
    }

    void KeyOn(u32 core, u32 voice) {
        Core& c = cores_[core & 1u];
        const u32 vn = voice % 24u;
        Voice& v = c.voices[vn];
        v.decoded = GetOrDecode(v.sample_addr);
        v.buf = v.decoded ? v.decoded->first.data() : nullptr;
        v.buf_len = v.decoded ? v.decoded->total_samples : 0;
        v.pos = 0;
        v.in_loop = false;
        v.phase = Phase::Attack;
        v.level = 0;
        v.env_counter = 0;
        v.rate_key = ~0ull;
        c.endx &= ~(1u << vn);
        c.active_mask |= (1u << vn);
        spatial_proc_.ResetVoice((core & 1u) * 24u + vn);
    }

    void KeyOff(u32 core, u32 voice_mask) {
        Core& c = cores_[core & 1u];
        u32 mask = voice_mask & c.active_mask;
        while (mask) {
            const u32 vn = TrailingZeros(mask);
            mask &= mask - 1u;
            Voice& v = c.voices[vn];
            if (v.phase != Phase::Off) v.phase = Phase::Release;
        }
    }

    u16 GetVoiceEnv(u32 core, u32 voice) const {
        return u16(cores_[core & 1u].voices[voice % 24u].level);
    }

    u32 GetCoreEndMask(u32 core) const {
        return cores_[core & 1u].endx;
    }

    void SetStreamHalfHandler(u32 core, std::function<void(u32 core)> fn) {
        cores_[core & 1u].stream.half_handler = std::move(fn);
    }

    u32 StartStream(u32 core, u32 mode, u32 iop_address, u32 size) {
        Core& c = cores_[core & 1u];
        StreamChannel& st = c.stream;
        mode &= 0xFFFFu;
        if ((mode & 3u) == 2u) {
            st.data = nullptr;
            st.frames = 0;
            st.sample_pos = 0;
            return 0;
        }
        st.iop_addr = iop_address;
        st.size = size;
        st.sample_pos = 0;
        if ((mode & 3u) == 0u && size >= 0x400u) {
            st.data = Iop(iop_address, size);
            st.frames = st.data ? (size / 0x400u) * 256u : 0u;
        } else {
            st.data = nullptr;
            st.frames = 0;
        }
        return 0;
    }

    u32 StreamStatus(u32 core) const {
        const StreamChannel& st = cores_[core & 1u].stream;
        const u32 half = st.Half();
        const u32 address = (st.iop_addr + half * (st.size / 2u)) & 0xFFFFFFu;
        return (half << 24) | address;
    }

    void SetRawParam(u32 entry, u32 value) {
        Core& c = cores_[entry & 1u];
        const u32 vn = ((entry >> 1) & 0x1Fu) % 24u;
        Voice& v = c.voices[vn];
        const u32 val = value & 0xFFFFu;
        switch (entry >> 8) {
        case 0x00:
            v.voll = val;
            v.left.Set(val);
            if (v.left.Sweeping() || v.right.Sweeping()) c.sweep_mask |= (1u << vn);
            else c.sweep_mask &= ~(1u << vn);
            break;
        case 0x01:
            v.volr = val;
            v.right.Set(val);
            if (v.left.Sweeping() || v.right.Sweeping()) c.sweep_mask |= (1u << vn);
            else c.sweep_mask &= ~(1u << vn);
            break;
        case 0x02: v.pitch = val & 0x3FFFu; break;
        case 0x03: v.adsr1 = val; break;
        case 0x04: v.adsr2 = val; break;
        case 0x08: SetCoreMix(entry & 1u, val); break;
        case 0x09: c.mvoll = val; c.main_left.Set(val); break;
        case 0x0A: c.mvolr = val; c.main_right.Set(val); break;
        case 0x0B: c.reverb.evoll = val; break;
        case 0x0C: c.reverb.evolr = val; break;
        case 0x0D: c.avoll = val; break;
        case 0x0E: c.avolr = val; break;
        case 0x0F: c.bvoll = val; break;
        case 0x10: c.bvolr = val; break;
        default: break;
        }
    }

    void SetRawCoreAttr(u32 entry, u32 value) {
        if ((entry & ~1u) == 0x2u) {
            cores_[entry & 1u].reverb.enabled = (value != 0);
        }
    }

    void Advance(u64 now_us) override {
        if (!start_us_) start_us_ = now_us;
        if (!start_us_) return;
        const u64 due = (now_us - std::min(now_us, start_us_)) * kSampleRate / 1000000ull;
        if (due <= clock_) return;
        if (due - clock_ > kSampleRate) clock_ = due - kSampleRate;
        const u32 total = u32(due - clock_);
        const u64 first_sample = clock_;

        const spatial::AudioMode mode = spatial::ActiveMode();
        if (mode != spatial::AudioMode::Stereo) {
            AdvanceSpatial(mode, total, first_sample);
            return;
        }
        if (last_spatial_mode_ != spatial::AudioMode::Stereo) {
            ResetSpatialBuffers();
            last_spatial_mode_ = spatial::AudioMode::Stereo;
        }

        static const bool no_reverb = std::getenv("PS2HOST_SPU_NO_REVERB") != nullptr;
        constexpr u32 kChunk = 64;

        mixed_.resize(std::size_t(total) * 2u);
        s16* out = mixed_.data();
        bool stop = false;
        u32 done = 0;

        auto samples_until_half = [](const StreamChannel& st) -> u32 {
            if (!st.data || st.frames < 2u || !st.half_handler) return kChunk;
            const u32 half = st.frames >> 1;
            const u32 rem = half - (st.sample_pos % half);
            // rem == 1 means this very sample crosses the half boundary.
            return rem;
        };

        while (done < total && !stop) {
            u32 chunk = std::min(total - done, kChunk);
            for (u32 c = 0; c < 2u; ++c) {
                const u32 rem = samples_until_half(cores_[c].stream);
                if (rem < chunk) chunk = rem;
            }
            const u64 chunk_sample = first_sample + done;

            s32 ext_l[kChunk] = {};
            s32 ext_r[kChunk] = {};

            for (u32 core = 0; core < 2u; ++core) {
                Core& c = cores_[core];
                s32 dry_l[kChunk] = {};
                s32 dry_r[kChunk] = {};
                s32 wet_l[kChunk] = {};
                s32 wet_r[kChunk] = {};

                // Step any sweeping voice volumes (rare in AC2).
                if (c.sweep_mask) {
                    u32 sm = c.sweep_mask;
                    while (sm) {
                        const u32 i = TrailingZeros(sm);
                        sm &= sm - 1u;
                        Voice& v = c.voices[i];
                        if (!(c.active_mask & (1u << i))) {
                            for (u32 k = 0; k < chunk; ++k) {
                                v.left.Step();
                                v.right.Step();
                            }
                        }
                    }
                }

                // Mix active voices in a tight per-voice chunk loop.
                u32 am = c.active_mask;
                while (am) {
                    const u32 i = TrailingZeros(am);
                    am &= am - 1u;
                    Voice& v = c.voices[i];
                    const u32 bit = 1u << i;
                    const bool sweeping = (c.sweep_mask & bit) != 0;
                    const u32 pitch = v.pitch;
                    if (!pitch) {
                        if (sweeping) {
                            for (u32 k = 0; k < chunk; ++k) {
                                v.left.Step();
                                v.right.Step();
                            }
                        }
                        continue;
                    }
                    const bool to_dl = (c.vmix_l & bit) != 0;
                    const bool to_dr = (c.vmix_r & bit) != 0;
                    const bool to_wl = (c.vmix_el & bit) != 0;
                    const bool to_wr = (c.vmix_er & bit) != 0;
                    const bool any_route = to_dl || to_dr || to_wl || to_wr;
                    const s16* buf = v.buf;
                    u32 buf_len = v.buf_len;
                    u64 pos = v.pos;

                    for (u32 k = 0; k < chunk; ++k) {
                        if (sweeping) {
                            v.left.Step();
                            v.right.Step();
                        }
                        if (v.phase == Phase::Off) continue;

                        if (any_route && v.level && buf && (v.left.now || v.right.now)) {
                            const s16* s = buf + (pos >> 12);
                            const u32 f = u32(pos >> 4) & 0xFFu;
                            const s32 sample = ((kGauss[0x0FF - f] * s32(s[0])) >> 15) +
                                               ((kGauss[0x1FF - f] * s32(s[1])) >> 15) +
                                               ((kGauss[0x100 + f] * s32(s[2])) >> 15) +
                                               ((kGauss[f] * s32(s[3])) >> 15);
                            const s32 shaped = (sample * v.level) >> 15;
                            const s32 sl = (shaped * v.left.now) >> 15;
                            const s32 sr = (shaped * v.right.now) >> 15;
                            if (to_dl) dry_l[k] += sl;
                            if (to_dr) dry_r[k] += sr;
                            if (to_wl) wet_l[k] += sl;
                            if (to_wr) wet_r[k] += sr;
                        }

                        StepEnvelope(v);
                        if (v.phase == Phase::Off) c.active_mask &= ~bit;

                        pos += pitch;
                        if (buf_len && (pos >> 12) >= buf_len) {
                            c.endx |= bit;
                            if (!v.decoded || !v.decoded->loops || !v.decoded->loop_samples) {
                                v.phase = Phase::Off;
                                v.level = 0;
                                c.active_mask &= ~bit;
                            } else {
                                pos -= u64(buf_len) << 12;
                                v.in_loop = true;
                                buf = v.decoded->loop.data();
                                buf_len = v.decoded->loop_samples;
                                const u64 loop_span = u64(buf_len) << 12;
                                while (pos >= loop_span) pos -= loop_span;
                            }
                        }
                    }
                    v.buf = buf;
                    v.buf_len = buf_len;
                    v.pos = pos;
                }

                // Gate voice sums by MMIX bits 11..8.
                const u32 mix = c.mmix;
                if (mix & 0x800u) {
                    for (u32 k = 0; k < chunk; ++k) dry_l[k] = Clamp16(dry_l[k]);
                } else {
                    std::memset(dry_l, 0, chunk * sizeof(s32));
                }
                if (mix & 0x400u) {
                    for (u32 k = 0; k < chunk; ++k) dry_r[k] = Clamp16(dry_r[k]);
                } else {
                    std::memset(dry_r, 0, chunk * sizeof(s32));
                }
                if (mix & 0x200u) {
                    for (u32 k = 0; k < chunk; ++k) wet_l[k] = Clamp16(wet_l[k]);
                } else {
                    std::memset(wet_l, 0, chunk * sizeof(s32));
                }
                if (mix & 0x100u) {
                    for (u32 k = 0; k < chunk; ++k) wet_r[k] = Clamp16(wet_r[k]);
                } else {
                    std::memset(wet_r, 0, chunk * sizeof(s32));
                }

                // Core 0 output feeds Core 1 external input at AVOL.
                if (core == 1u && (mix & 0xFu)) {
                    const s32 avl = Signed16(c.avoll), avr = Signed16(c.avolr);
                    for (u32 k = 0; k < chunk; ++k) {
                        const s32 in_l = (ext_l[k] * avl) >> 15;
                        const s32 in_r = (ext_r[k] * avr) >> 15;
                        if (mix & 0x8u) dry_l[k] += in_l;
                        if (mix & 0x4u) dry_r[k] += in_r;
                        if (mix & 0x2u) wet_l[k] += in_l;
                        if (mix & 0x1u) wet_r[k] += in_r;
                    }
                }

                // Direct PCM stream (SDR movie audio on core 0, ADS music/voice on core 1).
                StreamChannel& st = c.stream;
                if (st.data && st.frames) {
                    for (u32 k = 0; k < chunk; ++k) {
                        if (c.input_gain_remaining) {
                            c.input_gain += (c.input_gain_target - c.input_gain) / s32(c.input_gain_remaining);
                            --c.input_gain_remaining;
                        }
                        const u32 at = st.sample_pos;
                        const u8* blk = st.data + (at >> 8) * 0x400u + (at & 0xFFu) * 2u;
                        s16 raw_l = 0, raw_r = 0;
                        std::memcpy(&raw_l, blk, 2);
                        std::memcpy(&raw_r, blk + 0x200, 2);
                        st.sample_pos = (at + 1u == st.frames) ? 0u : at + 1u;
                        if (st.frames >= 2u && (st.sample_pos == 0u || st.sample_pos == st.frames / 2u)) {
                            if (st.half_handler) {
                                const auto fn = st.half_handler;
                                fn(core);
                                stop = true;
                            }
                        }
                        s32 sl = (s32(raw_l) * Signed16(c.bvoll)) >> 15;
                        s32 sr = (s32(raw_r) * Signed16(c.bvolr)) >> 15;
                        if (c.input_gain != 65536) {
                            sl = s32((s64(sl) * c.input_gain) >> 16);
                            sr = s32((s64(sr) * c.input_gain) >> 16);
                        }
                        if (mix & 0x80u) dry_l[k] += sl;
                        if (mix & 0x40u) dry_r[k] += sr;
                        if (mix & 0x20u) wet_l[k] += sl;
                        if (mix & 0x10u) wet_r[k] += sr;
                    }
                } else if (c.input_gain_remaining) {
                    const u32 steps = std::min(chunk, c.input_gain_remaining);
                    for (u32 k = 0; k < steps; ++k) {
                        c.input_gain += (c.input_gain_target - c.input_gain) / s32(c.input_gain_remaining);
                        --c.input_gain_remaining;
                    }
                }

                // Reverb (24 kHz with 39-tap half-band FIR resampling), bypassed when disabled.
                ReverbEngine& rv = c.reverb;
                if (rv.enabled && !no_reverb && rv.size) {
                    const s32 evl = FixedVolume(rv.evoll), evr = FixedVolume(rv.evolr);
                    for (u32 k = 0; k < chunk; ++k) {
                        const u32 odd = u32((chunk_sample + k) & 1u);
                        if (rv.fir_last_odd == odd) rv.fir_clean = 0;
                        else if (rv.fir_clean < 64u) ++rv.fir_clean;
                        rv.fir_last_odd = odd;

                        const u32 at = ++rv.fir_at;
                        rv.fir_in[0][at & 63u] = Clamp16(wet_l[k]);
                        rv.fir_in[1][at & 63u] = Clamp16(wet_r[k]);
                        if (odd) {
                            rv.Step24k(Clamp16(ReverbFir(rv.fir_in[0], at)), Clamp16(ReverbFir(rv.fir_in[1], at)));
                            rv.fir_up[0][at & 63u] = rv.out_left;
                            rv.fir_up[1][at & 63u] = rv.out_right;
                        } else {
                            rv.fir_up[0][at & 63u] = 0;
                            rv.fir_up[1][at & 63u] = 0;
                        }
                        s32 wo_l = 0, wo_r = 0;
                        if (rv.fir_clean >= 64u) {
                            if (odd) {
                                const u32 mid = at - 19u;
                                s64 sum_l = 0, sum_r = 0;
                                for (u32 j = 1; j < 20; j += 2) {
                                    sum_l += s64(rv.fir_up[0][(mid - j) & 63u] + rv.fir_up[0][(mid + j) & 63u]) * kReverbFir[j];
                                    sum_r += s64(rv.fir_up[1][(mid - j) & 63u] + rv.fir_up[1][(mid + j) & 63u]) * kReverbFir[j];
                                }
                                wo_l = Clamp16(s32(sum_l >> 15) * 2);
                                wo_r = Clamp16(s32(sum_r >> 15) * 2);
                            } else {
                                const u32 mid = (at - 19u) & 63u;
                                wo_l = Clamp16((rv.fir_up[0][mid] >> 1) * 2);
                                wo_r = Clamp16((rv.fir_up[1][mid] >> 1) * 2);
                            }
                        } else {
                            wo_l = Clamp16(ReverbFir(rv.fir_up[0], at) * 2);
                            wo_r = Clamp16(ReverbFir(rv.fir_up[1], at) * 2);
                        }
                        dry_l[k] += (wo_l * evl) >> 15;
                        dry_r[k] += (wo_r * evr) >> 15;
                    }
                }

                // Core main volume and output handoff.
                if (c.main_left.Sweeping() || c.main_right.Sweeping()) {
                    for (u32 k = 0; k < chunk; ++k) {
                        c.main_left.Step();
                        c.main_right.Step();
                        const s32 ol = (Clamp16(dry_l[k]) * c.main_left.now) >> 15;
                        const s32 or_ = (Clamp16(dry_r[k]) * c.main_right.now) >> 15;
                        if (core == 0u) {
                            ext_l[k] = ol;
                            ext_r[k] = or_;
                        } else {
                            out[2u * (done + k)] = s16(Clamp16(ol));
                            out[2u * (done + k) + 1u] = s16(Clamp16(or_));
                        }
                    }
                } else {
                    const s32 ml = c.main_left.now, mr = c.main_right.now;
                    if (core == 0u) {
                        for (u32 k = 0; k < chunk; ++k) {
                            ext_l[k] = (Clamp16(dry_l[k]) * ml) >> 15;
                            ext_r[k] = (Clamp16(dry_r[k]) * mr) >> 15;
                        }
                    } else {
                        for (u32 k = 0; k < chunk; ++k) {
                            out[2u * (done + k)] = s16(Clamp16((Clamp16(dry_l[k]) * ml) >> 15));
                            out[2u * (done + k) + 1u] = s16(Clamp16((Clamp16(dry_r[k]) * mr) >> 15));
                        }
                    }
                }
            }

            done += chunk;
        }

        clock_ += done;
        if (output_ && done) output_(out, done);
    }

private:
    static void StepEnvelope(Voice& v) {
        if (v.phase == Phase::Off) return;
        if (v.phase == Phase::Decay && v.level <= std::min(0x7FFF, s32(((v.adsr1 & 15u) + 1u) * 0x800u))) {
            v.phase = Phase::Sustain;
            return;
        }
        const u64 key = u64(v.phase) | (u64(v.adsr1 & 0xFFFFu) << 8) | (u64(v.adsr2 & 0xFFFFu) << 24);
        if (key != v.rate_key) {
            u32 shift = 0, step_bits = 0;
            bool dec = false, exp = false;
            switch (v.phase) {
            case Phase::Attack: {
                const u32 rate = (v.adsr1 >> 8) & 0x7Fu;
                shift = rate >> 2;
                step_bits = rate & 3u;
                dec = false;
                exp = (v.adsr1 & 0x8000u) != 0;
                break;
            }
            case Phase::Decay:
                shift = (v.adsr1 >> 4) & 15u;
                step_bits = 0;
                dec = true;
                exp = true;
                break;
            case Phase::Sustain: {
                const u32 rate = (v.adsr2 >> 6) & 0x7Fu;
                shift = rate >> 2;
                step_bits = rate & 3u;
                dec = (v.adsr2 & 0x4000u) != 0;
                exp = (v.adsr2 & 0x8000u) != 0;
                break;
            }
            case Phase::Release:
                shift = v.adsr2 & 0x1Fu;
                step_bits = 0;
                dec = true;
                exp = (v.adsr2 & 0x20u) != 0;
                break;
            default: break;
            }
            const s32 base = dec ? -8 + s32(step_bits) : 7 - s32(step_bits);
            v.rate_step = shift < 11 ? (base << (11 - shift)) : base;
            v.rate_inc = shift > 11 ? (shift - 11 >= 16 ? 0u : 0x8000u >> (shift - 11)) : 0x8000u;
            v.rate_shift = shift;
            v.rate_dec = dec;
            v.rate_exp = exp;
            v.rate_key = key;
        }
        s32 step = v.rate_step;
        u32 inc = v.rate_inc;
        if (v.rate_exp) {
            if (v.rate_dec) {
                step = s32((s64(step) * v.level) >> 15);
            } else if (v.level >= 0x6000) {
                if (v.rate_shift < 10) step >>= 2;
                else if (v.rate_shift >= 11) inc >>= 2;
                else { step >>= 1; inc >>= 1; }
            }
        }
        v.env_counter += inc;
        if (v.env_counter < 0x8000u) return;
        v.env_counter = 0;
        v.level = std::min(0x7FFF, std::max(0, v.level + step));
        switch (v.phase) {
        case Phase::Attack:
            if (v.level >= 0x7FFF) v.phase = Phase::Decay;
            break;
        case Phase::Decay: {
            const s32 sustain = std::min(0x7FFF, s32(((v.adsr1 & 15u) + 1u) * 0x800u));
            if (v.level <= sustain) v.phase = Phase::Sustain;
            break;
        }
        case Phase::Release:
            if (v.level == 0) v.phase = Phase::Off;
            break;
        default: break;
        }
    }

    void InvalidateCache(u32 range_start, u32 range_end) {
        for (auto it = sample_cache_.begin(); it != sample_cache_.end();) {
            const DecodedSample& s = *it->second;
            if (s.byte_start < range_end && range_start < s.byte_end) {
                it = sample_cache_.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::shared_ptr<const DecodedSample> GetOrDecode(u32 raw_addr) {
        const u32 start = raw_addr & kBankMask & ~15u;
        const auto found = sample_cache_.find(start);
        if (found != sample_cache_.end()) return found->second;

        auto sample = std::make_shared<DecodedSample>();
        sample->first.assign(3, 0);  // 3-sample Gaussian initial history
        sample->byte_start = start;
        sample->byte_end = start + kBlockBytes;

        if (raw_banks_.empty() || start >= uploaded_end_) {
            // Uninitialized bank address: 1 silent block so playback terminates cleanly.
            sample->first.resize(3 + kSamplesPerBlock, 0);
            sample->total_samples = kSamplesPerBlock;
            sample_cache_.emplace(start, sample);
            return sample;
        }

        s32 older = 0, old = 0;
        u32 addr = start;
        u32 loop_start = start;
        bool saw_loop_start = false;
        bool repeats = false;
        u32 end_addr = start;
        constexpr u32 kMaxBlocks = kBankSize / kBlockBytes;

        for (u32 b = 0; b < kMaxBlocks; ++b) {
            const u8* blk = raw_banks_.data() + addr;
            const u8 flags = blk[1];
            if (flags & 4u) {
                loop_start = addr;
                saw_loop_start = true;
            }
            s16 decoded[kSamplesPerBlock];
            DecodeAdpcmBlock(blk, decoded, older, old);
            sample->first.insert(sample->first.end(), decoded, decoded + kSamplesPerBlock);
            sample->byte_start = std::min(sample->byte_start, addr);
            sample->byte_end = std::max(sample->byte_end, addr + kBlockBytes);
            end_addr = addr;

            if (flags & 1u) {
                repeats = (flags & 2u) != 0;
                break;
            }
            const u32 next = (addr + kBlockBytes) & kBankMask;
            if (next >= uploaded_end_ && next > addr) {
                // Past uploaded bank without an end marker: stop safely.
                break;
            }
            addr = next;
        }

        sample->total_samples = u32(sample->first.size() - 3u);

        if (repeats && sample->total_samples >= 3u) {
            if (!saw_loop_start) loop_start = start;
            sample->loops = true;
            // Prepend the last 3 samples of the first pass as Gaussian wrap history.
            const std::size_t n = sample->first.size();
            sample->loop.push_back(sample->first[n - 3u]);
            sample->loop.push_back(sample->first[n - 2u]);
            sample->loop.push_back(sample->first[n - 1u]);

            // Decode the steady-state loop pass starting from (older, old) at loop end.
            u32 laddr = loop_start;
            for (u32 b = 0; b < kMaxBlocks; ++b) {
                const u8* blk = raw_banks_.data() + laddr;
                s16 decoded[kSamplesPerBlock];
                DecodeAdpcmBlock(blk, decoded, older, old);
                sample->loop.insert(sample->loop.end(), decoded, decoded + kSamplesPerBlock);
                sample->byte_start = std::min(sample->byte_start, laddr);
                sample->byte_end = std::max(sample->byte_end, laddr + kBlockBytes);
                if (laddr == end_addr || (blk[1] & 1u)) break;
                laddr = (laddr + kBlockBytes) & kBankMask;
            }
            sample->loop_samples = u32(sample->loop.size() - 3u);
        }

        sample_cache_.emplace(start, sample);
        return sample;
    }

    static inline float SoftLimit(float x) {
        const float ax = std::fabs(x);
        if (ax <= 0.95f) return x;
        const float y = 0.95f + 0.05f * std::tanh((ax - 0.95f) * 20.0f);
        return x < 0.0f ? -y : y;
    }

    void ResetSpatialBuffers() {
        spatial_pos_ = 0;
        spatial_voice_mask_ = 0;
        std::memset(nonspatial_l_, 0, sizeof nonspatial_l_);
        std::memset(nonspatial_r_, 0, sizeof nonspatial_r_);
        std::memset(reverb_l_, 0, sizeof reverb_l_);
        std::memset(reverb_r_, 0, sizeof reverb_r_);
    }

    void FlushSpatialBlock(spatial::AudioMode mode, const spatial::ListenerPose& listener) {
        constexpr u32 kN = spatial::kFrameSize;
        const u32 out_ch = spatial::OutputChannelsForMode(mode);

        float out_planar[spatial::kMaxChannels][kN] = {};
        float lfe_bus[kN] = {};

        // 1. Mix 2D / non-spatial voices, ADS music/briefings, and SDR movies onto FL/FR.
        for (u32 i = 0; i < kN; ++i) {
            out_planar[0][i] = nonspatial_l_[i];
            out_planar[1][i] = nonspatial_r_[i];
            if (out_ch >= 6) {
                // Subtle bass feed from music/2D explosions into the LFE low-pass bus.
                lfe_bus[i] = 0.25f * (nonspatial_l_[i] + nonspatial_r_[i]);
            }
        }

        // 2. Route stage reverb: stereo on headphones, enveloped across surrounds on 5.1/7.1.
        if (out_ch == 2) {
            for (u32 i = 0; i < kN; ++i) {
                out_planar[0][i] += reverb_l_[i];
                out_planar[1][i] += reverb_r_[i];
            }
        } else if (out_ch == 6) {
            for (u32 i = 0; i < kN; ++i) {
                const float rl = reverb_l_[i];
                const float rr = reverb_r_[i];
                out_planar[0][i] += rl * 0.78f;
                out_planar[1][i] += rr * 0.78f;
                // Cross-coupled rear reverb bed for spatial envelopment.
                out_planar[4][i] += rr * 0.55f;
                out_planar[5][i] += rl * 0.55f;
            }
        } else if (out_ch == 8) {
            for (u32 i = 0; i < kN; ++i) {
                const float rl = reverb_l_[i];
                const float rr = reverb_r_[i];
                out_planar[0][i] += rl * 0.74f;
                out_planar[1][i] += rr * 0.74f;
                out_planar[4][i] += rr * 0.45f;
                out_planar[5][i] += rl * 0.45f;
                out_planar[6][i] += rl * 0.45f;
                out_planar[7][i] += rr * 0.45f;
            }
        }

        // 3. Spatialize every 3D voice active in this block (or draining an HRTF tail).
        for (u32 v_idx = 0; v_idx < spatial::kVoiceCount; ++v_idx) {
            const bool active_in_block = (spatial_voice_mask_ & (1ull << v_idx)) != 0;
            if (!active_in_block) {
                if (spatial_proc_.HasTail(v_idx)) {
                    spatial_proc_.DrainVoiceTail(v_idx, out_planar);
                }
                continue;
            }
            Voice& v = cores_[v_idx / 24u].voices[v_idx % 24u];
            if (v.se_slot < spatial::kSeSlotCount) {
                const spatial::SeSlotInfo slot = spatial::GetSlot(v.se_slot);
                if (slot.is_3d && slot.generation == v.se_gen) {
                    v.world_pos_ac2 = slot.pos_ac2;
                }
            }
            float dist = 10.0f;
            const spatial::Vec3 dir = spatial::ComputeRelativeDirection(listener, v.world_pos_ac2, dist);
            spatial_proc_.ProcessVoice(v_idx, spatial_voice_buf_[v_idx], dir, dist, out_planar, lfe_bus);
        }

        // 4. LFE 95 Hz Butterworth low-pass filter on 5.1 / 7.1.
        if (out_ch >= 6) {
            spatial_proc_.FilterLfe(lfe_bus, out_planar[3]);
        }

        // 5. Soft-limit and interleave output frames.
        spatial_interleaved_.resize(std::size_t(kN) * out_ch);
        for (u32 i = 0; i < kN; ++i) {
            float* dst = spatial_interleaved_.data() + std::size_t(i) * out_ch;
            for (u32 c = 0; c < out_ch; ++c) dst[c] = SoftLimit(out_planar[c][i]);
        }

        if (output_float_) {
            output_float_(spatial_interleaved_.data(), kN, out_ch);
        } else if (output_) {
            // Legacy stereo s16 sink fallback (e.g. unit tests registering only SetOutput).
            constexpr float kInvSqrt2 = 0.70710678f;
            mixed_.resize(std::size_t(kN) * 2u);
            for (u32 i = 0; i < kN; ++i) {
                float l = out_planar[0][i];
                float r = out_planar[1][i];
                if (out_ch >= 6) {
                    l += kInvSqrt2 * (out_planar[2][i] + out_planar[4][i]) + 0.25f * out_planar[3][i];
                    r += kInvSqrt2 * (out_planar[2][i] + out_planar[5][i]) + 0.25f * out_planar[3][i];
                    if (out_ch == 8) {
                        l += kInvSqrt2 * out_planar[6][i];
                        r += kInvSqrt2 * out_planar[7][i];
                    }
                }
                mixed_[2u * i] = s16(Clamp16(s32(std::lrint(SoftLimit(l) * 32767.0f))));
                mixed_[2u * i + 1u] = s16(Clamp16(s32(std::lrint(SoftLimit(r) * 32767.0f))));
            }
            output_(mixed_.data(), kN);
        }

        spatial_pos_ = 0;
        spatial_voice_mask_ = 0;
    }

    void AdvanceSpatial(spatial::AudioMode mode, u32 total, u64 first_sample) {
        if (last_spatial_mode_ != mode) {
            ResetSpatialBuffers();
            spatial_proc_.Configure(mode);
            last_spatial_mode_ = mode;
        }

        static const bool no_reverb = std::getenv("PS2HOST_SPU_NO_REVERB") != nullptr;
        constexpr u32 kChunk = 64;
        const spatial::ListenerPose listener = spatial::CurrentListener();

        bool stop = false;
        u32 done = 0;

        auto samples_until_half = [](const StreamChannel& st) -> u32 {
            if (!st.data || st.frames < 2u || !st.half_handler) return kChunk;
            const u32 half = st.frames >> 1;
            return half - (st.sample_pos % half);
        };

        while (done < total && !stop) {
            u32 chunk = std::min({total - done, kChunk, spatial::kFrameSize - spatial_pos_});
            for (u32 c = 0; c < 2u; ++c) {
                const u32 rem = samples_until_half(cores_[c].stream);
                if (rem < chunk) chunk = rem;
            }
            const u64 chunk_sample = first_sample + done;

            s32 ext_l[kChunk] = {};
            s32 ext_r[kChunk] = {};
            s32 ext_rv_l[kChunk] = {};
            s32 ext_rv_r[kChunk] = {};

            const float c1_main_f = float(cores_[1].main_left.now) * (1.0f / 32768.0f);
            const float c0_to_c1_f = (float(cores_[0].main_left.now) * (1.0f / 32768.0f)) *
                                     (float(Signed16(cores_[1].avoll)) * (1.0f / 32768.0f)) * c1_main_f;

            for (u32 core = 0; core < 2u; ++core) {
                Core& c = cores_[core];
                s32 dry_l[kChunk] = {};
                s32 dry_r[kChunk] = {};
                s32 wet_l[kChunk] = {};
                s32 wet_r[kChunk] = {};
                s32 rv_out_l[kChunk] = {};
                s32 rv_out_r[kChunk] = {};

                if (c.sweep_mask) {
                    u32 sm = c.sweep_mask;
                    while (sm) {
                        const u32 i = TrailingZeros(sm);
                        sm &= sm - 1u;
                        Voice& v = c.voices[i];
                        if (!(c.active_mask & (1u << i))) {
                            for (u32 k = 0; k < chunk; ++k) {
                                v.left.Step();
                                v.right.Step();
                            }
                        }
                    }
                }

                const bool core_voice_dry = ((c.mmix & 0xC00u) != 0) && (core == 1u || (cores_[1].mmix & 0xCu) != 0);
                const float voice_3d_scale = (core == 0u) ? c0_to_c1_f : c1_main_f;

                u32 am = c.active_mask;
                while (am) {
                    const u32 i = TrailingZeros(am);
                    am &= am - 1u;
                    Voice& v = c.voices[i];
                    const u32 bit = 1u << i;
                    const bool sweeping = (c.sweep_mask & bit) != 0;
                    const u32 pitch = v.pitch;
                    if (!pitch) {
                        if (sweeping) {
                            for (u32 k = 0; k < chunk; ++k) {
                                v.left.Step();
                                v.right.Step();
                            }
                        }
                        continue;
                    }
                    const bool to_dl = (c.vmix_l & bit) != 0;
                    const bool to_dr = (c.vmix_r & bit) != 0;
                    const bool to_wl = (c.vmix_el & bit) != 0;
                    const bool to_wr = (c.vmix_er & bit) != 0;
                    const bool any_route = to_dl || to_dr || to_wl || to_wr;
                    const bool is_3d = v.spatial_3d && listener.valid && core_voice_dry && (to_dl || to_dr);
                    const u32 v_idx = core * 24u + i;
                    float* vbuf = nullptr;
                    if (is_3d) {
                        const u64 vbit = 1ull << v_idx;
                        if (!(spatial_voice_mask_ & vbit)) {
                            std::memset(spatial_voice_buf_[v_idx], 0, spatial::kFrameSize * sizeof(float));
                            spatial_voice_mask_ |= vbit;
                        }
                        vbuf = spatial_voice_buf_[v_idx] + spatial_pos_;
                    }

                    const s16* buf = v.buf;
                    u32 buf_len = v.buf_len;
                    u64 pos = v.pos;

                    for (u32 k = 0; k < chunk; ++k) {
                        if (sweeping) {
                            v.left.Step();
                            v.right.Step();
                        }
                        if (v.phase == Phase::Off) continue;

                        if (any_route && v.level && buf) {
                            const s16* s = buf + (pos >> 12);
                            const u32 f = u32(pos >> 4) & 0xFFu;
                            const s32 sample = ((kGauss[0x0FF - f] * s32(s[0])) >> 15) +
                                               ((kGauss[0x1FF - f] * s32(s[1])) >> 15) +
                                               ((kGauss[0x100 + f] * s32(s[2])) >> 15) +
                                               ((kGauss[f] * s32(s[3])) >> 15);
                            const s32 shaped = (sample * v.level) >> 15;
                            if (is_3d) {
                                // Use un-panned mono voice amplitude so Steam Audio owns 3D directionality.
                                const s32 mono_lvl = v.mono_vol ? s32(v.mono_vol) << 1 : std::max(std::abs(v.left.now), std::abs(v.right.now));
                                const s32 ms = (shaped * mono_lvl) >> 15;
                                vbuf[k] = float(ms) * (1.0f / 32768.0f) * voice_3d_scale;
                                if (to_wl) wet_l[k] += (shaped * v.left.now) >> 15;
                                if (to_wr) wet_r[k] += (shaped * v.right.now) >> 15;
                            } else if (v.left.now || v.right.now) {
                                const s32 sl = (shaped * v.left.now) >> 15;
                                const s32 sr = (shaped * v.right.now) >> 15;
                                if (to_dl) dry_l[k] += sl;
                                if (to_dr) dry_r[k] += sr;
                                if (to_wl) wet_l[k] += sl;
                                if (to_wr) wet_r[k] += sr;
                            }
                        }

                        StepEnvelope(v);
                        if (v.phase == Phase::Off) c.active_mask &= ~bit;

                        pos += pitch;
                        if (buf_len && (pos >> 12) >= buf_len) {
                            c.endx |= bit;
                            if (!v.decoded || !v.decoded->loops || !v.decoded->loop_samples) {
                                v.phase = Phase::Off;
                                v.level = 0;
                                c.active_mask &= ~bit;
                            } else {
                                pos -= u64(buf_len) << 12;
                                v.in_loop = true;
                                buf = v.decoded->loop.data();
                                buf_len = v.decoded->loop_samples;
                                const u64 loop_span = u64(buf_len) << 12;
                                while (pos >= loop_span) pos -= loop_span;
                            }
                        }
                    }
                    v.buf = buf;
                    v.buf_len = buf_len;
                    v.pos = pos;
                }

                const u32 mix = c.mmix;
                if (mix & 0x800u) {
                    for (u32 k = 0; k < chunk; ++k) dry_l[k] = Clamp16(dry_l[k]);
                } else {
                    std::memset(dry_l, 0, chunk * sizeof(s32));
                }
                if (mix & 0x400u) {
                    for (u32 k = 0; k < chunk; ++k) dry_r[k] = Clamp16(dry_r[k]);
                } else {
                    std::memset(dry_r, 0, chunk * sizeof(s32));
                }
                if (mix & 0x200u) {
                    for (u32 k = 0; k < chunk; ++k) wet_l[k] = Clamp16(wet_l[k]);
                } else {
                    std::memset(wet_l, 0, chunk * sizeof(s32));
                }
                if (mix & 0x100u) {
                    for (u32 k = 0; k < chunk; ++k) wet_r[k] = Clamp16(wet_r[k]);
                } else {
                    std::memset(wet_r, 0, chunk * sizeof(s32));
                }

                if (core == 1u && (mix & 0xFu)) {
                    const s32 avl = Signed16(c.avoll), avr = Signed16(c.avolr);
                    for (u32 k = 0; k < chunk; ++k) {
                        const s32 in_l = (ext_l[k] * avl) >> 15;
                        const s32 in_r = (ext_r[k] * avr) >> 15;
                        const s32 in_rv_l = (ext_rv_l[k] * avl) >> 15;
                        const s32 in_rv_r = (ext_rv_r[k] * avr) >> 15;
                        if (mix & 0x8u) {
                            dry_l[k] += in_l;
                            rv_out_l[k] += in_rv_l;
                        }
                        if (mix & 0x4u) {
                            dry_r[k] += in_r;
                            rv_out_r[k] += in_rv_r;
                        }
                        if (mix & 0x2u) wet_l[k] += in_l + in_rv_l;
                        if (mix & 0x1u) wet_r[k] += in_r + in_rv_r;
                    }
                }

                StreamChannel& st = c.stream;
                if (st.data && st.frames) {
                    for (u32 k = 0; k < chunk; ++k) {
                        if (c.input_gain_remaining) {
                            c.input_gain += (c.input_gain_target - c.input_gain) / s32(c.input_gain_remaining);
                            --c.input_gain_remaining;
                        }
                        const u32 at = st.sample_pos;
                        const u8* blk = st.data + (at >> 8) * 0x400u + (at & 0xFFu) * 2u;
                        s16 raw_l = 0, raw_r = 0;
                        std::memcpy(&raw_l, blk, 2);
                        std::memcpy(&raw_r, blk + 0x200, 2);
                        st.sample_pos = (at + 1u == st.frames) ? 0u : at + 1u;
                        if (st.frames >= 2u && (st.sample_pos == 0u || st.sample_pos == st.frames / 2u)) {
                            if (st.half_handler) {
                                const auto fn = st.half_handler;
                                fn(core);
                                stop = true;
                            }
                        }
                        s32 sl = (s32(raw_l) * Signed16(c.bvoll)) >> 15;
                        s32 sr = (s32(raw_r) * Signed16(c.bvolr)) >> 15;
                        if (c.input_gain != 65536) {
                            sl = s32((s64(sl) * c.input_gain) >> 16);
                            sr = s32((s64(sr) * c.input_gain) >> 16);
                        }
                        if (mix & 0x80u) dry_l[k] += sl;
                        if (mix & 0x40u) dry_r[k] += sr;
                        if (mix & 0x20u) wet_l[k] += sl;
                        if (mix & 0x10u) wet_r[k] += sr;
                    }
                } else if (c.input_gain_remaining) {
                    const u32 steps = std::min(chunk, c.input_gain_remaining);
                    for (u32 k = 0; k < steps; ++k) {
                        c.input_gain += (c.input_gain_target - c.input_gain) / s32(c.input_gain_remaining);
                        --c.input_gain_remaining;
                    }
                }

                ReverbEngine& rv = c.reverb;
                if (rv.enabled && !no_reverb && rv.size) {
                    const s32 evl = FixedVolume(rv.evoll), evr = FixedVolume(rv.evolr);
                    for (u32 k = 0; k < chunk; ++k) {
                        const u32 odd = u32((chunk_sample + k) & 1u);
                        if (rv.fir_last_odd == odd) rv.fir_clean = 0;
                        else if (rv.fir_clean < 64u) ++rv.fir_clean;
                        rv.fir_last_odd = odd;

                        const u32 at = ++rv.fir_at;
                        rv.fir_in[0][at & 63u] = Clamp16(wet_l[k]);
                        rv.fir_in[1][at & 63u] = Clamp16(wet_r[k]);
                        if (odd) {
                            rv.Step24k(Clamp16(ReverbFir(rv.fir_in[0], at)), Clamp16(ReverbFir(rv.fir_in[1], at)));
                            rv.fir_up[0][at & 63u] = rv.out_left;
                            rv.fir_up[1][at & 63u] = rv.out_right;
                        } else {
                            rv.fir_up[0][at & 63u] = 0;
                            rv.fir_up[1][at & 63u] = 0;
                        }
                        s32 wo_l = 0, wo_r = 0;
                        if (rv.fir_clean >= 64u) {
                            if (odd) {
                                const u32 mid = at - 19u;
                                s64 sum_l = 0, sum_r = 0;
                                for (u32 j = 1; j < 20; j += 2) {
                                    sum_l += s64(rv.fir_up[0][(mid - j) & 63u] + rv.fir_up[0][(mid + j) & 63u]) * kReverbFir[j];
                                    sum_r += s64(rv.fir_up[1][(mid - j) & 63u] + rv.fir_up[1][(mid + j) & 63u]) * kReverbFir[j];
                                }
                                wo_l = Clamp16(s32(sum_l >> 15) * 2);
                                wo_r = Clamp16(s32(sum_r >> 15) * 2);
                            } else {
                                const u32 mid = (at - 19u) & 63u;
                                wo_l = Clamp16((rv.fir_up[0][mid] >> 1) * 2);
                                wo_r = Clamp16((rv.fir_up[1][mid] >> 1) * 2);
                            }
                        } else {
                            wo_l = Clamp16(ReverbFir(rv.fir_up[0], at) * 2);
                            wo_r = Clamp16(ReverbFir(rv.fir_up[1], at) * 2);
                        }
                        rv_out_l[k] += (wo_l * evl) >> 15;
                        rv_out_r[k] += (wo_r * evr) >> 15;
                    }
                }

                if (c.main_left.Sweeping() || c.main_right.Sweeping()) {
                    for (u32 k = 0; k < chunk; ++k) {
                        c.main_left.Step();
                        c.main_right.Step();
                        const s32 ol = (Clamp16(dry_l[k]) * c.main_left.now) >> 15;
                        const s32 or_ = (Clamp16(dry_r[k]) * c.main_right.now) >> 15;
                        const s32 rl = (Clamp16(rv_out_l[k]) * c.main_left.now) >> 15;
                        const s32 rr = (Clamp16(rv_out_r[k]) * c.main_right.now) >> 15;
                        if (core == 0u) {
                            ext_l[k] = ol;
                            ext_r[k] = or_;
                            ext_rv_l[k] = rl;
                            ext_rv_r[k] = rr;
                        } else {
                            nonspatial_l_[spatial_pos_ + k] = float(ol) * (1.0f / 32768.0f);
                            nonspatial_r_[spatial_pos_ + k] = float(or_) * (1.0f / 32768.0f);
                            reverb_l_[spatial_pos_ + k] = float(rl) * (1.0f / 32768.0f);
                            reverb_r_[spatial_pos_ + k] = float(rr) * (1.0f / 32768.0f);
                        }
                    }
                } else {
                    const s32 ml = c.main_left.now, mr = c.main_right.now;
                    if (core == 0u) {
                        for (u32 k = 0; k < chunk; ++k) {
                            ext_l[k] = (Clamp16(dry_l[k]) * ml) >> 15;
                            ext_r[k] = (Clamp16(dry_r[k]) * mr) >> 15;
                            ext_rv_l[k] = (Clamp16(rv_out_l[k]) * ml) >> 15;
                            ext_rv_r[k] = (Clamp16(rv_out_r[k]) * mr) >> 15;
                        }
                    } else {
                        for (u32 k = 0; k < chunk; ++k) {
                            nonspatial_l_[spatial_pos_ + k] = float((Clamp16(dry_l[k]) * ml) >> 15) * (1.0f / 32768.0f);
                            nonspatial_r_[spatial_pos_ + k] = float((Clamp16(dry_r[k]) * mr) >> 15) * (1.0f / 32768.0f);
                            reverb_l_[spatial_pos_ + k] = float((Clamp16(rv_out_l[k]) * ml) >> 15) * (1.0f / 32768.0f);
                            reverb_r_[spatial_pos_ + k] = float((Clamp16(rv_out_r[k]) * mr) >> 15) * (1.0f / 32768.0f);
                        }
                    }
                }
            }

            spatial_pos_ += chunk;
            done += chunk;
            if (spatial_pos_ >= spatial::kFrameSize) {
                FlushSpatialBlock(mode, listener);
            }
        }

        clock_ += done;
    }

    Core cores_[2];
    std::vector<u8> raw_banks_;
    u32 uploaded_end_ = 0;
    std::unordered_map<u32, std::shared_ptr<DecodedSample>> sample_cache_;
    u64 start_us_ = 0;
    u64 clock_ = 0;
    Output output_;
    OutputFloat output_float_;
    std::vector<s16> mixed_;

    // Spatial audio staging state (active only when AudioMode != Stereo).
    spatial::SpatialProcessor spatial_proc_;
    spatial::AudioMode last_spatial_mode_ = spatial::AudioMode::Stereo;
    u32 spatial_pos_ = 0;
    u64 spatial_voice_mask_ = 0;
    float spatial_voice_buf_[spatial::kVoiceCount][spatial::kFrameSize] = {};
    float nonspatial_l_[spatial::kFrameSize] = {};
    float nonspatial_r_[spatial::kFrameSize] = {};
    float reverb_l_[spatial::kFrameSize] = {};
    float reverb_r_[spatial::kFrameSize] = {};
    std::vector<float> spatial_interleaved_;
};

HostAudioMixer& M() {
    static HostAudioMixer mixer;
    return mixer;
}

Backend g_backend = Backend::Native;
// MODHSYN's per-core voice mix shadow masks (start at 0 on syn::Init, so the
// first voice write clears unused bits just like the original driver).
u32 g_vmix[4][2] = {};

inline bool UseNative() { return g_backend == Backend::Native; }

}  // namespace

void InitBackend(Backend backend) {
    g_backend = backend;
    if (backend == Backend::Native) {
        ps2host::iop::SetNativeAudioMixer(&M());
    } else {
        ps2host::iop::SetNativeAudioMixer(nullptr);
    }
}

void InitBackendFromEnv() {
    const char* env = std::getenv("AC2_SOUND_SPU2");
    const bool spu2 = env && *env && std::strcmp(env, "0") != 0;
    InitBackend(spu2 ? Backend::Spu2 : Backend::Native);
}

Backend ActiveBackend() { return g_backend; }

ps2host::iop::NativeAudioMixer* NativeInstance() { return &M(); }

void ResetForTest() {
    M().Reset();
    std::memset(g_vmix, 0, sizeof g_vmix);
}

void Init() {
    if (UseNative()) {
        M().InitCores();
    } else {
        ps2host::iop::SdInit();
    }
}

void SetCoreMainVolume(u32 core, u16 left, u16 right) {
    core &= 1u;
    if (UseNative()) {
        M().SetCoreMainVolume(core, left, right);
    } else {
        ps2host::iop::SdSetParam(0x0980u | core, left);
        ps2host::iop::SdSetParam(0x0A80u | core, right);
    }
}

void SetCoreMix(u32 core, u32 mmix) {
    core &= 1u;
    if (UseNative()) {
        M().SetCoreMix(core, mmix);
    } else {
        ps2host::iop::SdSetParam(0x0800u | core, mmix);
    }
}

void SetCoreExtVolume(u32 core, u16 left, u16 right) {
    core &= 1u;
    if (UseNative()) {
        M().SetCoreExtVolume(core, left, right);
    } else {
        ps2host::iop::SdSetParam(0x0D80u | core, left);
        ps2host::iop::SdSetParam(0x0E80u | core, right);
    }
}

void SetCoreStreamVolume(u32 core, u16 left, u16 right) {
    core &= 1u;
    if (UseNative()) {
        M().SetCoreStreamVolume(core, left, right);
    } else {
        ps2host::iop::SdSetParam(0x0F80u | core, left);
        ps2host::iop::SdSetParam(0x1080u | core, right);
    }
}

void SetCoreEffectVolume(u32 core, u16 left, u16 right) {
    core &= 1u;
    if (UseNative()) {
        M().SetCoreEffectVolume(core, left, right);
    } else {
        ps2host::iop::SdSetParam(0x0B80u | core, left);
        ps2host::iop::SdSetParam(0x0C80u | core, right);
    }
}

void SetCoreEffectEnabled(u32 core, bool enabled) {
    core &= 1u;
    if (UseNative()) {
        M().SetCoreEffectEnabled(core, enabled);
    } else {
        ps2host::iop::SdSetCoreAttr(core | 2u, enabled ? 1u : 0u);
    }
}

void SetEffectEndAddr(u32 core, u32 eea) {
    if (!UseNative()) {
        ps2host::iop::SdSetAddr(0x1D00u | (core & 1u), eea);
    }
}

int SetEffect(u32 core, u32 mode, s32 depth_l, s32 depth_r, u32 delay, u32 feedback) {
    core &= 1u;
    if (UseNative()) {
        return M().SetEffect(core, mode, depth_l, depth_r, delay, feedback);
    }
    return ps2host::iop::SdSetEffectAttr(core, mode, depth_l, depth_r, delay, feedback);
}

void GetEffect(u32 core, u32 out[6]) {
    core &= 1u;
    if (UseNative()) {
        M().GetEffect(core, out);
    } else {
        ps2host::iop::SdGetEffectAttr(core, out);
    }
}

u32 UploadSampleData(u32 ch, u32 mode, u32 iop_address, u32 bank_address, u32 size) {
    if (UseNative()) {
        return M().UploadSampleData(mode, iop_address, bank_address, size);
    }
    // Engine's SdVoiceTrans returns the SDK 2.1 64-byte-aligned DMA count;
    // AC2 (PS2 SDK 1.6) expects the unrounded transfer byte count (0 for IO mode).
    const u32 transferred = ps2host::iop::SdVoiceTrans(ch, mode, iop_address, bank_address, size);
    if (mode & 8u) return transferred;
    return transferred == ((size + 63u) & ~63u) ? size : transferred;
}

void ResetVoiceRouting() {
    std::memset(g_vmix, 0, sizeof g_vmix);
}

void SetVoiceVolume(u32 core, u32 voice, u16 left, u16 right) {
    core &= 1u;
    const u32 vn = voice % 24u;
    if (UseNative()) {
        M().SetVoiceVolume(core, vn, left, right);
    } else {
        const u32 vreg = core | (vn << 1);
        ps2host::iop::SdSetParam(vreg, left);
        ps2host::iop::SdSetParam(vreg | 0x100u, right);
    }
}

void SetVoiceMonoVolume(u32 core, u32 voice, u16 mono_vol) {
    if (UseNative()) {
        M().SetVoiceMonoVolume(core & 1u, voice % 24u, mono_vol);
    }
}

void SetVoiceSpatial(u32 core, u32 voice, bool is_3d, u8 se_slot, u32 se_gen, float x, float y, float z) {
    if (UseNative()) {
        M().SetVoiceSpatial(core & 1u, voice % 24u, is_3d, se_slot, se_gen, x, y, z);
    }
}

void SetVoicePitch(u32 core, u32 voice, u16 pitch) {
    core &= 1u;
    const u32 vn = voice % 24u;
    if (UseNative()) {
        M().SetVoicePitch(core, vn, pitch);
    } else {
        ps2host::iop::SdSetParam((core | (vn << 1)) | 0x200u, pitch);
    }
}

void SetVoiceSample(u32 core, u32 voice, u32 sample_address) {
    core &= 1u;
    const u32 vn = voice % 24u;
    if (UseNative()) {
        M().SetVoiceSample(core, vn, sample_address);
    } else {
        ps2host::iop::SdSetAddr((core | (vn << 1)) | 0x2040u, sample_address);
    }
}

void SetVoiceAdsr(u32 core, u32 voice, u16 adsr1, u16 adsr2) {
    core &= 1u;
    const u32 vn = voice % 24u;
    if (UseNative()) {
        M().SetVoiceAdsr(core, vn, adsr1, adsr2);
    } else {
        const u32 vreg = core | (vn << 1);
        ps2host::iop::SdSetParam(vreg | 0x300u, adsr1);
        ps2host::iop::SdSetParam(vreg | 0x400u, adsr2);
    }
}

void SetVoiceAdsr2(u32 core, u32 voice, u16 adsr2) {
    core &= 1u;
    const u32 vn = voice % 24u;
    if (UseNative()) {
        M().SetVoiceAdsr2(core, vn, adsr2);
    } else {
        ps2host::iop::SdSetParam((core | (vn << 1)) | 0x400u, adsr2);
    }
}

void SetVoiceRouting(u32 core, u32 voice, bool dry_l, bool dry_r, bool wet_l, bool wet_r) {
    core &= 1u;
    const u32 bit = 1u << (voice % 24u);
    const bool flags[4] = {dry_l, dry_r, wet_l, wet_r};
    for (u32 k = 0; k < 4u; ++k) {
        g_vmix[k][core] = flags[k] ? (g_vmix[k][core] | bit) : (g_vmix[k][core] & ~bit);
    }
    if (UseNative()) {
        M().SetCoreVoiceMasks(core, g_vmix[0][core], g_vmix[1][core], g_vmix[2][core], g_vmix[3][core]);
    } else {
        ps2host::iop::SdSetSwitch(core | 0x1800u, g_vmix[0][core]);
        ps2host::iop::SdSetSwitch(core | 0x1A00u, g_vmix[1][core]);
        ps2host::iop::SdSetSwitch(core | 0x1900u, g_vmix[2][core]);
        ps2host::iop::SdSetSwitch(core | 0x1B00u, g_vmix[3][core]);
    }
}

void SetNoiseMask(u32 core, u32 mask) {
    if (!UseNative()) {
        ps2host::iop::SdSetSwitch((core & 1u) | 0x1400u, mask);
    }
}

void KeyOn(u32 core, u32 voice) {
    core &= 1u;
    const u32 vn = voice % 24u;
    if (UseNative()) {
        M().KeyOn(core, vn);
    } else {
        ps2host::iop::SdSetSwitch(core | 0x1500u, 1u << vn);
    }
}

void KeyOff(u32 core, u32 voice_mask) {
    core &= 1u;
    if (UseNative()) {
        M().KeyOff(core, voice_mask);
    } else {
        ps2host::iop::SdSetSwitch(core | 0x1600u, voice_mask);
    }
}

u16 GetVoiceEnv(u32 core, u32 voice) {
    core &= 1u;
    const u32 vn = voice % 24u;
    if (UseNative()) {
        return M().GetVoiceEnv(core, vn);
    }
    return u16(ps2host::iop::SdGetParam((core | (vn << 1)) | 0x500u));
}

u32 GetCoreEndMask(u32 core) {
    core &= 1u;
    if (UseNative()) {
        return M().GetCoreEndMask(core);
    }
    return ps2host::iop::SdGetSwitch(core | 0x1700u);
}

void SetStreamHalfHandler(u32 core, std::function<void(u32 core)> fn) {
    core &= 1u;
    if (UseNative()) {
        M().SetStreamHalfHandler(core, std::move(fn));
    } else {
        ps2host::iop::SdSetBlockHalfHandler(core, std::move(fn));
    }
}

u32 StartStream(u32 core, u32 mode, u32 iop_address, u32 size) {
    core &= 1u;
    if (UseNative()) {
        return M().StartStream(core, mode, iop_address, size);
    }
    return ps2host::iop::SdBlockTrans(core, mode, iop_address, size);
}

u32 StopStream(u32 core) {
    return StartStream(core, 2u, 0u, 0u);
}

u32 StreamStatus(u32 core) {
    core &= 1u;
    if (UseNative()) {
        return M().StreamStatus(core);
    }
    return ps2host::iop::SdBlockTransStatus(core);
}

void SetRawParam(u32 entry, u32 value) {
    if (UseNative()) {
        M().SetRawParam(entry & 0xFFFFu, value & 0xFFFFu);
    } else {
        ps2host::iop::SdSetParam(entry & 0xFFFFu, value & 0xFFFFu);
    }
}

void SetRawCoreAttr(u32 entry, u32 value) {
    if (UseNative()) {
        M().SetRawCoreAttr(entry & 0xFFFFu, value & 0xFFFFu);
    } else {
        ps2host::iop::SdSetCoreAttr(entry & 0xFFFFu, value & 0xFFFFu);
    }
}

}  // namespace ac2::sound::mixer
