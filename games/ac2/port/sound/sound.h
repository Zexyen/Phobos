/*
 * Armored Core 2's sound driver, native.
 *
 * The game loads four IOP modules for sound: Sony's CSL MIDI sequencer
 * (MODMIDI) and hardware synth (MODHSYN), the sdr driver (SDRDRV), and From
 * Software's FSIOPSND, which drives the first two and streams the ADS music
 * from the disc. This is all four as host code, the same from the EE's side:
 * the same RPC servers answering the same procedures with the same replies,
 * backed by a native host audio mixer (mixer.h/mixer.cpp) that plays cached
 * decoded VAG voices, ADS/SDR PCM streams and reverb directly at 48 kHz.
 * Setting AC2_SOUND_SPU2=1 routes the same driver through libsd/Spu2 as an A/B
 * reference (supporting PS2HOST_SD_LOG); AC2_SOUND_VM=1 runs the original IRX
 * modules in the IOP interpreter.
 *
 *   EE --SIF RPC 0x1010------> fs::Rpc       FSIOPSND's protocol (fs.cpp)
 *   EE --SIF RPC 0x80000701--> sdr::Rpc      Sony's sdr, movie PCM (sdr.cpp)
 *   iop::Run / SoundCatchUp:   the SPU2 advances to each tick's time, firing
 *                              block-half events (ads::OnHalf refills the
 *                              stream) and, every 66 HBLANKs, fs::Tick:
 *       seq::Tick   4 players read their SQ, write MIDI into ports 0..3's streams
 *       syn::Tick   16 ports' streams -> notes -> voices -> libsd
 *       then FSIOPSND's BGM bookkeeping (end of track, loops)
 *
 * Everything runs on the EE host thread: no locks, no driver threads. A host
 * RPC server isn't followed by iop::Run as the VM's are, so every handler
 * calls iop::SoundCatchUp() first - the IOP would have run everything owed up
 * to now before it served the request.
 *
 * The data path is the EE's: it allocates IOP heap and uploads HD and SQ
 * itself, through our staging packet, and BD to SPU RAM through VoiceTrans.
 * The driver reads HD and SQ where they lie in IOP RAM, on every use, as the
 * original's raw pointers did - a bank the EE has freed reads as whatever now
 * lives there - so every read goes through the bounds-checked helpers below.
 *
 * Who owns what: fs.cpp the RPC protocol, the tick and BGM state; ads.cpp the
 * stream; sdr.cpp its server; seq.cpp the players; syn.cpp the ports, their
 * input streams, the voices and the voice status. Each keeps its state to
 * itself; this header is all they say to each other. Section numbers (§) are
 * the spec's: SPEC.md of the reverse engineering, kept out of the repository
 * (it quotes the original modules) in games/ac2/build/sound-re/.
 */

#ifndef AC2_PORT_SOUND_H
#define AC2_PORT_SOUND_H

#include <cstring>
#include <vector>

#include "ps2host/memory.h"
#include "ps2rt/types.h"

namespace ac2::sound {

constexpr u32 kPorts = 16;              // synth ports, each with its input stream
constexpr u32 kPlayers = 4;             // sequencer players; player p plays into port p
constexpr u32 kStreamSize = 0x400;      // a port's stream: the messages one tick consumes
constexpr u32 kTickUs = 4167;           // the tick the libraries are told; the timer's is 4194.67 us
constexpr u32 kVoiceStatusSize = 0x98;  // the 0x81020 reply's voice status (§4.8)

/* IOP RAM: `size` bytes at IOP address `address` (masked to the 2 MB, as the
   IOP's own pointers are), or null if they run past its end. */
inline u8* Iop(u32 address, u32 size) {
    address &= 0x1FFFFF;
    if (u64{address} + size > ps2host::kIopRamSize) return nullptr;
    return ps2host::GuestMemory().Translate(ps2host::kIopRamBase + address, size);
}
/* Little-endian reads from IOP RAM; 0 past its end (the EE can hand over a
   freed bank whose offsets point anywhere). */
inline u32 IopRead(u32 address, u32 size) {
    u32 value = 0;
    if (const u8* p = Iop(address, size)) std::memcpy(&value, p, size);
    return value;
}
inline u8 IopU8(u32 address) { return u8(IopRead(address, 1)); }
inline u16 IopU16(u32 address) { return u16(IopRead(address, 2)); }
inline u32 IopU32(u32 address) { return IopRead(address, 4); }
/* A chunk's 8-byte magic: Sony's "SCEI" + tag, stored byte-reversed
   ("IECSdaeH" for Head). */
inline bool IopMagic(u32 address, const char* magic) {
    const u8* p = Iop(address, 8);
    return p && std::memcmp(p, magic, 8) == 0;
}

/* RPC requests and replies (§3.1): word 0 of a request is the EE's buffer
   address, the arguments follow from word 1 (0 past the end of what was sent);
   a reply is 16 bytes with the result in word 0. */
inline u32 Arg(const std::vector<u8>& data, u32 word) {
    u32 value = 0;
    if (data.size() >= (word + 1) * 4) std::memcpy(&value, data.data() + word * 4, 4);
    return value;
}
inline std::vector<u8> Reply(u32 ret) {
    std::vector<u8> reply(16);
    std::memcpy(reply.data(), &ret, 4);
    return reply;
}

/* The HD, a Sony sound bank's header (§4.3), as byte offsets: read in place,
   with IopU8/U16/U32 at chunk + offset. The synth plays from it; FSIOPSND's
   makeMonoHD (0x1070) rewrites its pans. */
namespace hd {
// Words from the HD's start: each chunk's offset from the HD's start.
constexpr u32 kProg = 0x24, kSset = 0x28, kSmpl = 0x2C, kVagi = 0x30;
// An indexed chunk (Prog, Sset, Smpl, Vagi): its highest index, then an
// offset per index from the chunk's start (0xFFFFFFFF: none).
constexpr u32 kMaxIndex = 0x0C, kOffsets = 0x10;
inline u32 MaxIndex(u32 chunk) { return IopU32(chunk + kMaxIndex); }
inline u32 Offset(u32 chunk, u32 index) { return IopU32(chunk + kOffsets + index * 4); }

namespace prog {  // 0x24 bytes, then its splits
constexpr u32 kSplits = 0x00, kSplitCount = 0x04, kVolume = 0x06, kPan = 0x07, kTranspose = 0x08,
              kDetune = 0x09, kPanKeyFollow = 0x0A, kPanCentreKey = 0x0B, kAttr = 0x0C;
}
namespace split {  // 0x14 bytes each
constexpr u32 kStride = 0x14;
constexpr u32 kSset = 0x00, kKeyLow = 0x02, kKeyFade = 0x03, kKeyHigh = 0x04, kBendDown = 0x06,
              kBendUp = 0x08, kPanKeyFollow = 0x0E, kPanCentreKey = 0x0F, kVolume = 0x10, kPan = 0x11,
              kTranspose = 0x12, kDetune = 0x13;
}
namespace sset {
constexpr u32 kVelCurve = 0x00, kVelLow = 0x01, kVelHigh = 0x02, kSampleCount = 0x03, kSamples = 0x04;  // u16 each
}
namespace smpl {
constexpr u32 kVagi = 0x00, kVelLow = 0x02, kVelFade = 0x03, kVelHigh = 0x04, kBaseNote = 0x0B,
              kDetune = 0x0C, kPan = 0x0D, kGroup = 0x0E, kPriority = 0x0F, kVolume = 0x10, kAdsr1 = 0x12,
              kAdsr2 = 0x14, kAdsrKeyFollow = 0x16, kSpuAttr = 0x29;
}
namespace vagi {  // 8 bytes each
constexpr u32 kBdOffset = 0x00, kRate = 0x04;
}
}  // namespace hd

/* MODHSYN: the synth (§8). 16 ports; a port has 8 bank slots and 16 MIDI
   channels and plays what its input stream holds at the next tick. */
namespace syn {
/* sceHSyn_Init plus FsInit's per-port setup: banks cleared, channels reset,
   master volume 0x100, every voice free, every stream empty. The voice status
   keeps its contents (the original's buffer is never cleared). */
void Init();
/* sceHSyn_Load: bank slot `bank` (0..7) of `port` plays HD `hd` (IOP) with its
   BD at `spu_address`; either 0 empties the slot. 0, or -1 (bad port or bank,
   or a chunk's magic is wrong). */
int Load(u32 port, u32 spu_address, u32 hd, u32 bank);
/* A port's input stream (the CSL's sceCslMidiStream, §4.2): complete messages,
   status byte and all. Append is all or nothing: false, and nothing written,
   when the bytes don't fit in what's left. */
bool StreamAppend(u32 port, const u8* bytes, u32 size);
u32 StreamSpace(u32 port);
void StreamClear(u32 port);
/* sceHSyn_ATick (§8.1): every stream consumed, pending voices keyed on,
   active voices updated, the voice status written. */
void Tick();
int AllNoteOff(u32 port);
int ResetAllControllers(u32 port);  // sceHSyn_ResetAllControler
int SetVolume(u32 port, u16 volume);  // the port's master, 0x100 unity
int SetOutputMode(u32 mode);  // 0 mono, 1 stereo; -1 otherwise
int SetPortPriority(u32 port, u8 priority);  // RPC 0x1040, never sent by AC2
int SetPortMaxVoices(u32 port, u8 voices);  // RPC 0x1050, never sent by AC2
/* sceHSyn_SetEffectAttr: the 0x18-byte struct of §4.7 (RPC 0x40070's data). */
int SetEffectAttr(const u8* attr);
/* The voice status (§4.8), kVoiceStatusSize bytes. */
const u8* VoiceStatus();
}  // namespace syn

/* MODMIDI: the sequencer (§7), as AC2 uses it: 4 players of SQ files, player p
   writing into syn's stream p. */
namespace seq {
constexpr u32 kLoaded = 1, kPlaying = 2, kEnded = 4;  // Status bits
/* sceMidi_Init plus FsInit's: the tick unit, every player unloaded and routed
   to its own port. */
void Init();
/* sceMidi_Load: player plays the SQ at IOP address `sq` (0: unload). 0 or -1. */
int Load(u32 player, u32 sq);
int SelectMidi(u32 player, u32 midi);
int PlaySwitch(u32 player, bool on);
int SetLocation(u32 player, u32 tick);
/* sceMidi_ATick: each playing player advances one tick, writing its events. */
void Tick();
u32 Status(u32 player);
}  // namespace seq

/* FSIOPSND: the RPC server 0x1010, the tick and its BGM bookkeeping, the SE
   path (§3, §6, §9, §11). */
namespace fs {
/* At port startup: the IOP buffers the EE writes into (the SE records and the
   upload packet), allocated once - the original's are static, the EE asks
   for them again at every re-init and gets the same addresses. */
void Init();
std::vector<u8> Rpc(u32 procedure, const std::vector<u8>& data);
/* One tick: seq::Tick, syn::Tick, then the BGM bookkeeping (§6, §9.3). */
void Tick();
/* FSIOPSND's channel-message callback, which the sequencer calls with every
   message it sends (status | d1 << 8 | d2 << 16): forces pan to 63 when the
   output is mono or the player's BGM is. The message to send; 0 drops it. */
u32 ChannelMessage(u32 player, u32 message);
}  // namespace fs

/* FSIOPSND's ADS stream (§10): PCM16 stereo by LSN from the disc into an IOP
   ring that a block transfer plays through a core's sound-data input, refilled
   a half at a time. `ch` is the core. */
namespace ads {
/* FsInit's: both channels closed (their buffers freed), the setup idle. */
void Reset();
int SetWithLsn(u32 ch, u32 lsn, u32 buffer_size);  // 0x30C0
int Sync();  // 0x30B0: 0 while setting up (a step per call), 1 when ready
int Start(u32 ch, u32 loop);  // 0x3020
int Stop(u32 ch);  // 0x3050
int Pause(u32 ch);  // 0x3060
int Close(u32 ch);  // 0x3030
int Volume(u32 ch, u16 left, u16 right);  // 0x3070
u32 State(u32 ch);  // §10.1's state: 0x3090 asks it
/* If ch is playing, its transfer restarted from the buffer's start, as sound
   on (0x40, with its volume) and an effect change (0x40070, without) do. */
void Restart(u32 ch, bool volume);
/* The block-half event: a half finished playing, refill it (§10.5). */
void OnHalf(u32 core);
/* Test hook: the stream's states, Sync's pacing and the refills against a
   disc it makes (it replaces the guest disc). True when all hold. */
bool SelfCheck();
}  // namespace ads

/* SDRDRV: Sony's sdr server 0x80000701, the movies' PCM (§3.4). */
namespace sdr {
std::vector<u8> Rpc(u32 procedure, const std::vector<u8>& data);
}

/* Called from RegisterGameOverrides: both servers registered, native sound
   on, fs::Init. */
void RegisterNativeSound();

}  // namespace ac2::sound

#endif  /* AC2_PORT_SOUND_H */
