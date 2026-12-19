/*
 * FSIOPSND, From Software's sound driver, native (sound.h, spec §3, §6, §9,
 * §11): the RPC server 0x1010, the tick, the BGM bookkeeping and the SE path.
 *
 * FSIOPSND is glue: it hands the EE's requests to the sequencer, the synth,
 * libsd and its ADS stream, and runs the tick. Its own state is small - the
 * tick's gate, each BGM player's state and loop count, core 1's master volume,
 * mono or stereo - and lives here.
 *
 * The tick: FSIOPSND's hard timer counts 66 HBLANKs, and each target wakes a
 * thread that runs the sequencer, the synth, then the BGM bookkeeping. It is
 * gated: no tick until "sound on" (0x40, which also runs one at once) or the
 * first SE flush, none after quit (0x20) until the next init (0x10).
 */

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "mixer.h"
#include "sound.h"
#include "spatial.h"

#include "ps2host/host.h"
#include "ps2host/iop_sound.h"
#include "ps2host/iop_vm.h"

namespace ac2::sound {

namespace fs {

namespace {

using namespace ps2host::iop;

// 66 lines at the engine's NTSC line rate: 4194.67 us, 238.4 Hz (the libraries are told 4167 us).
constexpr u64 kTickNs = u64(66 * 1e9 / 15734.25 + 0.5);
constexpr u32 kSeBufferSize = 0x400, kPacketSize = 0x4000;

u32 se_buffer = 0, packet = 0;  // IOP RAM the EE writes into; the original's are static, so these are allocated once
int tick_state = 0;             // 0 gated, 1 ticking, 2 quit
s32 loop_request[kPlayers];     // a BGM's plays left (0x2030): -1 none asked, 0 forever, n the last n
u8 bgm_state[kPlayers];         // low nibble: 0 none, 1 stopped, 2 playing, 3 paused; 0x10 = pan forced to the centre
u16 core1_volume = 0x3FFF;      // core 1's master volume (0x30)
u16 out_stereo = 1;             // 0 mono

void SetBgm(u32 player, u8 state) { bgm_state[player] = u8((bgm_state[player] & 0xF0) | state); }

void MasterVolume(u32 core) {
    const u16 volume = core ? core1_volume : 0x3FFF;
    mixer::SetCoreMainVolume(core, volume, volume);
}

void StartTicking() {
    tick_state = 1;
    SetSoundTicker(kTickNs, [](u64) { Tick(); });
}

s32 FsInit() {  // 0x10, fsSnd_Init (§9.1)
    mixer::Init();
    mixer::SetEffectEndAddr(1, 0x1FFFFF);  // core 1's effect area ends at the top of SPU RAM
    mixer::SetCoreMix(1, 0xFCF);           // core 1's MMIX: all but its sound-data input to the reverb
    for (u32 core = 0; core < 2; ++core) {
        mixer::SetCoreEffectVolume(core, 0, 0);
        mixer::SetCoreStreamVolume(core, 0, 0);
    }
    // (sceSdClearEffectWorkArea(1, 0, 7) is next; the engine's is a no-op.)
    core1_volume = 0x3FFF;
    for (u32 p = 0; p < kPlayers; ++p) {
        loop_request[p] = -1;
        bgm_state[p] = 0;
    }
    seq::Init();
    out_stereo = 1;
    syn::Init();
    for (u32 port = kPorts; port-- > 0;) {
        syn::SetVolume(port, 0x20F);
        syn::ResetAllControllers(port);
    }
    // Voices left sounding by the last instance keep sounding: the original stops none.
    ads::Reset();
    tick_state = 0;
    SetSoundTicker(0, nullptr);
    return se_buffer ? s32(se_buffer) : -1;
}

void SoundOn() {  // 0x40 (§9.2)
    for (u32 p = kPlayers; p-- > 0;)
        if ((bgm_state[p] & 0xF) == 2) seq::PlaySwitch(p, true);
    if (tick_state == 0) {
        StartTicking();
        Tick();  // the original wakes its tick thread, which outranks the RPC thread
    }
    for (u32 core = 2; core-- > 0;) {
        ads::Restart(core, true);
        MasterVolume(core);
    }
}

void SoundOff() {  // 0x50: silence, the ADS transfers stopped (core 0's movie one too); ticking goes on
    for (u32 core = 2; core-- > 0;) {
        mixer::SetCoreMainVolume(core, 0xFFFF, 0xFFFF);
        mixer::StopStream(core);
        mixer::SetCoreStreamVolume(core, 0, 0);
    }
    for (u32 p = kPlayers; p-- > 0;)
        if ((bgm_state[p] & 0xF) == 2) seq::PlaySwitch(p, false);
}

s32 EffectChange(const std::vector<u8>& data) {  // 0x40070: the effect struct is the whole request (§4.7, §9.5)
    for (u32 core = 2; core-- > 0;) {
        mixer::SetCoreMainVolume(core, 0, 0);
        mixer::StopStream(core);
    }
    u8 attr[0x18] = {};
    std::memcpy(attr, data.data(), std::min(data.size(), sizeof attr));
    const s32 ret = syn::SetEffectAttr(attr);
    for (u32 core = 2; core-- > 0;) {
        MasterVolume(core);
        ads::Restart(core, false);  // its input volume as it was
    }
    return ret;
}

/* A copy of a bank's HD with every pan centred (63) and the programs' pan
   key-follow off: the bank a mono player loads (§9.6). In IOP RAM, from the
   copy's own offsets as the original reads them. */
void MakeMonoHd(u32 dst, u32 src, u32 size) {
    u8* to = Iop(dst, size);
    const u8* from = Iop(src, size);
    if (!to || !from) return;
    std::memmove(to, from, size);
    auto set = [](u32 address, u8 value) {
        if (u8* p = Iop(address, 1)) *p = value;
    };
    const u32 prog = dst + IopU32(dst + hd::kProg), sset = dst + IopU32(dst + hd::kSset),
              smpl = dst + IopU32(dst + hd::kSmpl);
    // (i < size / 4: an index past what an HD of this size can hold is garbage, not a 4-billion-step loop.)
    for (u32 i = 0; i <= hd::MaxIndex(prog) && i < size / 4; ++i) {
        const u32 offset = hd::Offset(prog, i);
        if (offset == 0xFFFFFFFF) continue;
        const u32 program = prog + offset, splits = IopU8(program + hd::prog::kSplitCount);
        if (!splits) continue;
        set(program + hd::prog::kPan, 0x3F);
        set(program + hd::prog::kPanKeyFollow, 0);
        u32 split = program + IopU32(program + hd::prog::kSplits);
        for (u32 n = 0; n < splits; ++n, split += hd::split::kStride) {
            set(split + hd::split::kPan, 0x3F);
            const u32 set_index = IopU16(split + hd::split::kSset);
            if (set_index > hd::MaxIndex(sset)) continue;
            const u32 samples = sset + hd::Offset(sset, set_index);  // an absent set (-1) isn't checked: copied
            for (u32 k = 0; k < IopU8(samples + hd::sset::kSampleCount); ++k) {
                const u32 sample = IopU16(samples + hd::sset::kSamples + 2 * k);
                if (sample <= hd::MaxIndex(smpl)) set(smpl + hd::Offset(smpl, sample) + hd::smpl::kPan, 0x3F);
            }
        }
    }
}

void SeFlush() {  // 0x1080 (§11): the EE's records into the synth's streams, for its next tick
    const u32 count = std::min(IopU32(se_buffer), kSeBufferSize - 4);
    for (u32 p = se_buffer + 4, end = p + count; p < end;) {
        // A record: FF, port, length, the messages. Anything else, or a stream
        // full, drops the rest. (The original's full test lets a stream run 8
        // bytes past its end, and it takes any port byte.)
        const u32 port = IopU8(p + 1), size = IopU8(p + 2);
        const u8* bytes = Iop(p + 3, size);
        if (IopU8(p) != 0xFF || port >= kPorts || !bytes || !syn::StreamAppend(port, bytes, size)) break;
        p += 3 + size;
    }
    if (u8* word = Iop(se_buffer, 4)) std::memset(word, 0, 4);
    if (tick_state == 0) StartTicking();
}

s32 Call(u32 procedure, const std::vector<u8>& data) {
    auto w = [&](u32 word) { return Arg(data, word); };
    const u32 p = w(1);  // the player, for 0x2000..0x2070 (the original doesn't check it)
    switch (procedure & 0xFFFF0) {
    case 0x10: return FsInit();
    case 0x20:  // quit: the tick stops; voices, streams and ADS go on
        tick_state = 2;
        SetSoundTicker(0, nullptr);
        return 0;
    case 0x30:
        core1_volume = u16(w(1));
        MasterVolume(0);
        MasterVolume(1);
        return 0;
    case 0x40: SoundOn(); return 0;
    case 0x50: SoundOff(); return 0;
    case 0x80: return 1;  // VoiceTransStatus: a host VoiceTrans is done when it returns
    case 0x90: return s32(mixer::UploadSampleData(u16(w(1)), u16(w(2)), w(3), w(4), w(5)));  // the EE wants `size` back
    case 0xA0: return s32(packet);
    case 0xB0: {  // the upload packet to its place
        const u32 n = std::min(w(2), kPacketSize);
        u8* to = Iop(w(1), n);
        const u8* from = Iop(packet, n);
        if (to && from) std::memmove(to, from, n);
        return 0;
    }
    case 0xC0:
        out_stereo = u16(w(1));
        syn::SetOutputMode(out_stereo == 1 ? 1 : 0);
        return 0;
    case 0xD0: mixer::SetRawParam(u16(w(1)), u16(w(2))); return 0;
    case 0xE0: return s32(mixer::StartStream(u16(w(1)), u16(w(2)), w(3), w(4)));
    case 0xF0: return s32(mixer::StreamStatus(u16(w(1))));
    case 0x100: mixer::SetRawCoreAttr(u16(w(1)), u16(w(2))); return 0;
    case 0x1000: {
        const u32 expected = (w(4) + 63u) & ~63u;
        return mixer::UploadSampleData(u16(w(1)), 0, w(2), w(3), w(4)) == expected ? 0 : -1;  // sceHSyn_VoiceTrans
    }
    case 0x1010: return syn::Load(w(1), w(2), w(3), w(4));
    case 0x1030: return syn::AllNoteOff(w(1));
    case 0x1040: syn::SetPortPriority(w(1), u8(w(2))); return 0;
    case 0x1050: syn::SetPortMaxVoices(w(1), u8(w(2))); return 0;
    case 0x1060: {
        const s16 volume = s16(w(2));
        return syn::SetVolume(w(1), volume ? u16((volume << 1) | 0xF) : 0);
    }
    case 0x1070: MakeMonoHd(w(1), w(2), w(3)); return 0;
    case 0x1080: SeFlush(); return 0;
    case 0x2010: return p < kPlayers && (bgm_state[p] & 0xF) > 1;
    case 0x2000: case 0x2030: case 0x2040: case 0x2050: case 0x2060: case 0x2070: break;  // below
    case 0x3020: return ads::Start(w(1), w(2));
    case 0x3030: return ads::Close(w(1));
    case 0x3050: return ads::Stop(w(1));
    case 0x3060: return ads::Pause(w(1));
    case 0x3070: return ads::Volume(w(1), u16(w(2)), u16(w(3)));
    case 0x3080: mixer::SetCoreMix(procedure & 1, w(1) == 1 ? 0xFFF : 0xFCF); return 0;  // the stream to reverb, or not
    case 0x3090: {
        const u32 state = ads::State(w(1)) & 0xF;
        return (state >= 1 && state <= 3) || state == 5 || state == 6;
    }
    case 0x30B0: return ads::Sync();
    case 0x30C0: return ads::SetWithLsn(w(1), w(2), w(3));
    case 0x40070: return EffectChange(data);
    default:
        // Unknown, or ADS by file name (0x3000, 0x3010, 0x3040, 0x30A0), which AC2 never sends.
        std::fprintf(stderr, "[sound] FSIOPSND: procedure 0x%X not handled\n", unsigned(procedure));
        return -1;
    }

    // The BGM players (§9.4).
    if (p >= kPlayers) return 1;
    switch (procedure & 0xFFFF0) {
    case 0x2000:  // load
        syn::StreamClear(p);
        if (seq::Load(p, w(2)) || seq::SelectMidi(p, 0) || seq::SetLocation(p, 0)) return 1;
        bgm_state[p] = u8(1 | (out_stereo == 0 ? 0x10 : 0));
        return 0;
    case 0x2030: {  // play, w2 times (0 forever)
        loop_request[p] = s32(w(2));
        if (seq::Status(p) & (seq::kPlaying | seq::kEnded)) {
            seq::PlaySwitch(p, false);
            if (seq::SelectMidi(p, 0) || seq::SetLocation(p, 0)) return 1;
        }
        syn::ResetAllControllers(p);
        const s32 ret = seq::PlaySwitch(p, true);
        SetBgm(p, 2);
        return ret;
    }
    case 0x2040: {  // stop
        const s32 ret = seq::PlaySwitch(p, false);
        if (seq::SelectMidi(p, 0) || seq::SetLocation(p, 0)) return 1;
        SetBgm(p, 1);
        return ret;
    }
    case 0x2050: {  // pause
        const s32 ret = seq::PlaySwitch(p, false);
        SetBgm(p, 3);
        return ret;
    }
    case 0x2060: {  // resume
        const s32 ret = seq::PlaySwitch(p, true);
        SetBgm(p, 2);
        return ret;
    }
    default: {  // 0x2070: load a bank, and say whether this player's BGM is mono
        const s32 ret = syn::Load(p, w(2), w(3), w(4));
        bgm_state[p] = w(5) == 0 ? u8(bgm_state[p] | 0x10) : u8(bgm_state[p] & 0x0F);
        return ret;
    }
    }
}

}  // namespace

void Init() {
    spatial::SyncModeFromSettings();
    if (se_buffer) return;
    se_buffer = ps2host::iop::Allocate(kSeBufferSize);
    packet = ps2host::iop::Allocate(kPacketSize);
}

std::vector<u8> Rpc(u32 procedure, const std::vector<u8>& data) {
    ps2host::iop::SoundCatchUp();
    if ((procedure & 0xFFFF0) == 0x81020) {
        // The voice status, and the 8 bytes after it in the original's memory
        // (its manager's first word, 2, and a pointer). The EE never reads it.
        std::vector<u8> reply(0xA0);
        std::memcpy(reply.data(), syn::VoiceStatus(), kVoiceStatusSize);
        reply[kVoiceStatusSize] = 2;
        return reply;
    }
    return Reply(u32(Call(procedure, data)));
}

void Tick() {
    seq::Tick();
    syn::Tick();
    // The BGM bookkeeping (§9.3): a track that has ended plays again while it
    // has plays left, else its player is stopped - the EE's 0x2010 sees it.
    // (A restart's messages miss this tick's synth: the seam costs a tick.)
    for (u32 p = kPlayers; p-- > 0;) {
        if (!(seq::Status(p) & seq::kEnded)) continue;
        if (loop_request[p] == -1) {
            if ((bgm_state[p] & 0xF) == 2) SetBgm(p, 1);
        } else if (loop_request[p] == 1) {
            seq::PlaySwitch(p, false);
            SetBgm(p, 1);
            loop_request[p] = -1;
        } else {
            seq::SelectMidi(p, 0);
            seq::SetLocation(p, 0);
            seq::PlaySwitch(p, true);
            if (loop_request[p] >= 2) --loop_request[p];
        }
    }
}

u32 ChannelMessage(u32 player, u32 message) {
    // Pan (CC 10, any channel) to 63 when the output or this BGM is mono.
    if ((out_stereo == 0 || (bgm_state[player & 3] & 0x10)) && (message & 0xFFF0) == 0x0AB0)
        message = (message & 0xFFFF) | 0x3F0000;
    return message;
}

}  // namespace fs

void RegisterNativeSound() {
    mixer::InitBackendFromEnv();
    // AC2_SOUND_SELFCHECK=1: check the ADS stream against a disc of its own, then exit (0 when it passes).
    if (std::getenv("AC2_SOUND_SELFCHECK")) {
        const bool ok = ads::SelfCheck();
        std::fprintf(stderr, "[sound] self-check: %s\n", ok ? "ok" : "FAILED");
        std::exit(ok ? 0 : 1);
    }
    ps2host::RegisterRpcServer(0x00001010, fs::Rpc);
    ps2host::RegisterRpcServer(0x80000701, sdr::Rpc);
    ps2host::iop::EnableNativeSound(true);
    fs::Init();
}

}  // namespace ac2::sound
