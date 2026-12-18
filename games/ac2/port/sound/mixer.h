/*
 * Native host audio mixer backend for Armored Core 2's sound driver.
 *
 * Replaces the software-emulated PS2 SPU2 hardware model (spu2.cpp) with a
 * clean host-side 48 kHz stereo mixer:
 *   - Pre-decoded, cached VAG/ADPCM waveforms with 3-sample Gaussian wrap
 *     history (no on-the-fly nibble decoding or 2 MiB SPU2 RAM simulation).
 *   - Active-voice-only mixing across both logical cores (48 voices total),
 *     exact 4-point Gaussian interpolation and PS2 ADSR envelopes (ENVX/ENDX).
 *   - Zero-copy host PCM streaming for ADS music/voices (core 1) and SDR movie
 *     audio (core 0) with sample-accurate half-buffer callbacks and status.
 *   - Dedicated host-memory 24 kHz reverb delay buffers (presets 0..9 + half-
 *     band FIR resampling), bypassed when reverb is disabled.
 *
 * Preserves the emulated SPU2 as a selectable A/B reference: set
 * AC2_SOUND_SPU2=1 to route the same native driver through libsd/Spu2
 * (supporting PS2HOST_SD_LOG / sdlogdiff.py), or AC2_SOUND_VM=1 to run the
 * original IOP modules in the interpreter.
 */

#ifndef AC2_PORT_SOUND_MIXER_H
#define AC2_PORT_SOUND_MIXER_H

#include <functional>

#include "ps2host/iop_sound.h"
#include "ps2rt/types.h"

namespace ac2::sound::mixer {

enum class Backend { Native, Spu2 };

/* Select the active backend (Native or Spu2) and bind/unbind NativeAudioMixer
   in ps2host::iop. InitBackendFromEnv checks AC2_SOUND_SPU2. */
void InitBackend(Backend backend);
void InitBackendFromEnv();
Backend ActiveBackend();

/* Direct access for tests and parity tooling. */
ps2host::iop::NativeAudioMixer* NativeInstance();
void ResetForTest();

/* Core & mixer lifecycle (replaces sceSdInit / core parameters). */
void Init();
void SetCoreMainVolume(u32 core, u16 left, u16 right);
void SetCoreMix(u32 core, u32 mmix);
void SetCoreExtVolume(u32 core, u16 left, u16 right);
void SetCoreStreamVolume(u32 core, u16 left, u16 right);
void SetCoreEffectVolume(u32 core, u16 left, u16 right);
void SetCoreEffectEnabled(u32 core, bool enabled);
void SetEffectEndAddr(u32 core, u32 eea);
int  SetEffect(u32 core, u32 mode, s32 depth_l, s32 depth_r, u32 delay, u32 feedback);
void GetEffect(u32 core, u32 out[6]);

/* Sample bank upload / readback (replaces sceSdVoiceTrans). */
u32  UploadSampleData(u32 ch, u32 mode, u32 iop_address, u32 bank_address, u32 size);

/* Voice controls (core 0..1, voice 0..23). */
void ResetVoiceRouting();
void SetVoiceVolume(u32 core, u32 voice, u16 left, u16 right);
void SetVoiceMonoVolume(u32 core, u32 voice, u16 mono_vol);
void SetVoiceSpatial(u32 core, u32 voice, bool is_3d, u8 se_slot, u32 se_gen, float x, float y, float z);
void SetVoicePitch(u32 core, u32 voice, u16 pitch);
void SetVoiceSample(u32 core, u32 voice, u32 sample_address);
void SetVoiceAdsr(u32 core, u32 voice, u16 adsr1, u16 adsr2);
void SetVoiceAdsr2(u32 core, u32 voice, u16 adsr2);
void SetVoiceRouting(u32 core, u32 voice, bool dry_l, bool dry_r, bool wet_l, bool wet_r);
void SetNoiseMask(u32 core, u32 mask);
void KeyOn(u32 core, u32 voice);
void KeyOff(u32 core, u32 voice_mask);
u16  GetVoiceEnv(u32 core, u32 voice);
u32  GetCoreEndMask(u32 core);

/* PCM streaming (core 0: SDR movie PCM; core 1: ADS music & briefing voices). */
void SetStreamHalfHandler(u32 core, std::function<void(u32 core)> fn);
u32  StartStream(u32 core, u32 mode, u32 iop_address, u32 size);
u32  StopStream(u32 core);
u32  StreamStatus(u32 core);

/* Raw libsd register pass-throughs (FSIOPSND 0xD0/0x100 and SDRDRV 0x8010). */
void SetRawParam(u32 entry, u32 value);
void SetRawCoreAttr(u32 entry, u32 value);

}  // namespace ac2::sound::mixer

#endif  /* AC2_PORT_SOUND_MIXER_H */
