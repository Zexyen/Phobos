/*
 * MODHSYN, Sony's CSL hardware synth, native (sound.h, spec §8): 16 ports of
 * MIDI and Sony's F9/FD SE messages, played on the SPU2's 48 voices.
 *
 * A port has 16 channels and 8 bank slots. A channel's Program Change picks a
 * program of the HD in its bank slot (CC0), and a note plays every split and
 * every sample of that program its key and velocity fall in - layers - each
 * on a voice of its own. A voice is in two lists at once: its core's (free;
 * active, keyed on; or pending, stolen and waiting for the old note's
 * envelope to fall before it keys on) and, while it sounds, its channel's
 * (A held, B held by the damper, C released). The lists' order decides which
 * voice a note gets and which one it steals, so it is the original's: a voice
 * joins a list at its head, the scans run from the tail.
 *
 * What reaches the SPU2 goes through libsd in the original's order and
 * values: a note's key-on at once (§8.5), every key-off rewriting KOFF with
 * all the core's key-offs since the tick began (§8.6), and at the end of each
 * tick the pending key-ons, then every active voice's pitch and volume,
 * written only when they changed. That is also the only place a voice's end
 * is seen, by polling ENVX and ENDX.
 *
 * Dropped, as AC2's 125 banks never use them (spec §4.3, §14): LFOs (and so
 * CC1/CC2, their depths), key and velocity cross-fades, velocity curves other
 * than the identity, exclusive groups, noise, surround pan, reserved voices
 * and user tables; and the 21 us wait between a key-on and a key-off of the
 * same voice, which the SPU2 model orders by call already.
 */

#include "mixer.h"
#include "sound.h"
#include "spatial.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace ac2::sound::syn {
namespace {

using namespace hd;

constexpr u16 kPortaUp = 2, kPortaDown = 4, kPending = 8, kDamped = 0x100, kHeld = 0x200;  // Voice::flags
constexpr u32 kTickMs88 = (kTickUs << 8) / 1000;  // the tick in ms, 8.8 fixed: portamento's unit

struct Voice;
/* A voice list, head first. */
struct List {
    std::vector<Voice*> v;
    bool empty() const { return v.empty(); }
};

/* A bank slot: the IOP addresses of its HD's chunks (0: empty) and its BD in
   SPU RAM. */
struct Bank {
    u32 head = 0, prog = 0, sset = 0, smpl = 0, vagi = 0, spu = 0;
};

struct Channel {
    List a, b, c;                    // held, held by the damper, released
    u32 prog = 0;                    // the program, in IOP RAM (0: none)
    const Bank* bank_entry = nullptr;  // its slot: the HD's other chunks are read from it at every note
    u16 porta_time = 0;              // CC5 * 20 ms
    s16 bend = 0;                    // -0x2000..0x1FFF
    u16 next_bend = 0xFFFF;          // the F9 one-shots for the next note (0xFFFF, 0xFF: none)
    u8 next_expr = 0xFF, next_pan = 0xFF;
    u8 bank = 0;                     // CC0
    u8 vol = 0x80, expr = 0x80;      // CC7, CC11, as 0..128
    s8 pan = 0;                      // CC10 - 64, -63..63
    u8 damper = 0;                   // CC64
    u8 porta_src = 0xFF;             // the key portamento starts from: 0xFF off, 0x80 none yet
    u8 nrpn_msb = 0xFF, nrpn_lsb = 0xFF;
};

struct Port {
    u8 prio = 0, max_voices = 48;    // added to the samples' priorities; polyphony
    u8 owned = 0;                    // voices it holds
    u16 master = 0x100;              // 0x100 unity
    Bank bank[8];
    Channel ch[16];
};

struct Voice {
    u8 core = 0, vn = 0;
    List* core_list = nullptr;       // free, active or pending
    List* ch_list = nullptr;         // its channel's A, B or C while it sounds
    Port* port = nullptr;
    Channel* ch = nullptr;
    u32 prog = 0, split = 0, smpl = 0, vagi = 0;  // what it plays, in IOP RAM
    u32 spu = 0;                     // its bank's BD
    u16 flags = 0;
    u16 envx = 0;                    // ENVX at the last scan: who to steal among equals
    u16 prio = 0;
    u16 note_vol = 0, vol = 0;       // program * split * sample * velocity; that by CC7 and expression
    u16 last_l = 0, last_r = 0;      // the VOLL/VOLR written
    u16 last_mono = 0xFFFF;          // un-panned mono volume for 3D spatializer
    u16 bend_ovr = 0;                // the channel's one-shots at its note-on
    u8 expr_ovr = 0, pan_ovr = 0;
    s32 pan_base = 0;
    s32 bend = 0, porta = 0;         // pitch offsets, 1/128 semitone
    s32 last_pitch = 0;
    u16 porta_step = 0;
    u32 rate = 0;                    // the sample's rate / 48000, 16.16
    u8 key = 0, id = 0, vel = 0, expr = 0;
    u8 grace = 0;                    // ticks after its key-on its ENDX is not believed
    u8 gain_l = 0, gain_r = 0;       // pan, 0..0x80
};

Port ports[kPorts];
Voice pool[2][24];
List free_list[2], active[2], pending[2];
u32 koff[2];       // the voices keyed off on each core since the tick's key-ons
bool mono;
bool scan_token;   // an ENVX scan may still free voices this tick
u8 status[kVoiceStatusSize];
struct {
    u32 size;
    u8 data[kStreamSize];
} streams[kPorts];

/* libsd's sceSdNote2Pitch tables: 2^(n/12) for the semitones and 2^(n/1536)
   for the 128ths of one, as 1.15 fixed, rounded down. */
const struct PitchTables {
    u16 semitone[12], fine[128];
    PitchTables() {
        for (int i = 0; i < 12; i++) semitone[i] = u16(std::floor(32768 * std::exp2(i / 12.0)));
        for (int i = 0; i < 128; i++) fine[i] = u16(std::floor(32768 * std::exp2(i / 1536.0)));
    }
} kPitch;

/* sceSdNote2Pitch(center, 0, note, fine) as libsd computes it - the engine's
   float version differs in the last bits. 4096 at the centre note; 0x3FFF,
   the most, from 24 semitones above it, before the sample's rate applies. */
u16 Note2Pitch(u16 center, u16 note, s16 fine) {
    s32 q = fine / 128, fp = fine - q * 128;
    const s16 n = s16(note + q - center);
    s32 o = n / 12, s = n - 12 * o, shift = o - 2;
    if (s < 0 || (s == 0 && fp < 0)) {
        s += 12;
        shift = o - 3;
    }
    if (fp < 0) {  // libsd's, right only above -128; the synth's fine is never negative
        s = s - 1 + q;
        fp += (q + 1) * 128;
    }
    if (s < 0 || s > 11 || fp < 0 || fp > 127) return 0x3FFF;  // guard: past libsd's tables
    const u32 p = (u32(kPitch.semitone[s]) * kPitch.fine[fp]) >> 16;
    if (shift >= 0) return 0x3FFF;
    return u16((p + (1u << ((-shift - 1) & 31))) >> (-shift & 31));  // the MIPS shifts take 5 bits
}

s8 S8(u32 address) { return s8(IopU8(address)); }
s8 Pan(u8 value) { return std::max<s8>(s8(value - 0x40), -63); }
u8 Scale(u8 value) { return u8(value * 128 / 127); }  // 0..127 to 0..128

u32 Bit(const Voice* v) { return 1u << v->vn; }
u8& State(const Voice* v) { return status[8 + v->core * 24 + v->vn]; }
void SetState(const Voice* v, u8 state) { State(v) = (State(v) & 0x8F) | state; }

void PushHead(List& list, List*& slot, Voice* v) {
    list.v.insert(list.v.begin(), v);
    slot = &list;
}
void Unlink(List*& slot, Voice* v) {
    if (!slot) return;
    slot->v.erase(std::find(slot->v.begin(), slot->v.end(), v));
    slot = nullptr;
}
template <typename F>
void ForVoices(Channel& ch, F f) {
    for (List* list : {&ch.a, &ch.b, &ch.c})
        for (Voice* v : list->v) f(v);
}

/* The voice back to its core's free list. No libsd call: it is silent, or
   on its way to it. */
void Free(Voice* v) {
    Unlink(v->ch_list, v);
    v->flags = 0;
    if (v->port->owned) v->port->owned--;
    Unlink(v->core_list, v);
    PushHead(free_list[v->core], v->core_list, v);
    State(v) &= 0x8F;
}

void KeyOff(const Voice* v) {
    koff[v->core] |= Bit(v);
    mixer::KeyOff(v->core, koff[v->core]);
}

/* A voice off its channel's A or B list (unlinked, held flags cleared): a
   stolen one that never keyed on is freed, the others released into C. */
void Release(Channel& ch, Voice* v) {
    if (v->flags & kPending) return Free(v);
    KeyOff(v);
    PushHead(ch.c, v->ch_list, v);
    SetState(v, 0x30);
}

u16 CalcVol(const Voice* v) { return u16((v->ch->vol * v->expr * v->note_vol) >> 14); }

void WriteVolume(Voice* v) {
    const s32 base = s32(u32(v->vol) * v->port->master) / 256;  // the original's signed product
    const u32 vol = u32(std::max(0, base));
    const u32 mono_vol = std::min<u32>(vol, 0x3FFF);
    if (mono_vol != v->last_mono) {
        v->last_mono = u16(mono_vol);
        mixer::SetVoiceMonoVolume(v->core, v->vn, u16(mono_vol));
    }
    const u32 l = std::min<u32>((v->gain_l * vol) >> 7, 0x3FFF), r = std::min<u32>((v->gain_r * vol) >> 7, 0x3FFF);
    if (l == v->last_l && r == v->last_r) return;
    v->last_l = u16(l);
    v->last_r = u16(r);
    mixer::SetVoiceVolume(v->core, v->vn, u16(l), u16(r));
}

/* Linear pan: the far side's gain falls from 0x80 at the centre to 0 at 63. */
void SetPan(Voice* v, s8 pan) {
    v->gain_l = v->gain_r = 0x80;
    if (mono) return;
    const s32 x = pan + v->pan_base - 0x40;
    if (x > 0) v->gain_l = u8(x >= 63 ? 0 : ((63 - x) << 7) / 63);
    else if (x < 0) v->gain_r = u8(x <= -63 ? 0 : ((x + 63) << 7) / 63);
}

void SetBend(Voice* v, s16 bend) {
    const s32 range = IopU16(v->split + (bend < 0 ? split::kBendDown : split::kBendUp));
    v->bend = range * bend / 8192;
}

void UpdatePitch(Voice* v) {
    const s32 offset = v->bend + v->porta;
    if (offset == v->last_pitch) return;
    v->last_pitch = offset;
    s32 note = v->key + S8(v->prog + prog::kTranspose) + S8(v->split + split::kTranspose);
    s32 fine = offset + S8(v->prog + prog::kDetune) + S8(v->smpl + smpl::kDetune) + S8(v->split + split::kDetune);
    if (fine < 0) {  // to a lower note and a positive fine
        const s32 q = (fine + 127) >> 7;
        note += q;
        fine -= q << 7;
        if (fine) {
            fine += 128;
            note--;
        }
    }
    const u32 pitch = Note2Pitch(IopU8(v->smpl + smpl::kBaseNote), u16(note), s16(fine));
    mixer::SetVoicePitch(v->core, v->vn, u16((pitch * v->rate) >> 16));
}

/* An ADSR field moved by how far the key is from a centre: the sample's
   key-follow pair (amount, centre) at `follow`. */
u16 KeyFollow(u16 adsr, u8 key, u32 follow, u32 mask, u32 shift) {
    const s32 d = S8(follow) * (key - IopU8(follow + 1)) / 12;
    if (!d) return adsr;
    const s32 field = std::clamp(s32(adsr >> shift & mask) + d, 0, s32(mask));
    return u16((adsr & ~(mask << shift)) | u32(field) << shift);
}

/* §8.5, in its libsd order. */
void KeyOn(Voice* v) {
    const Channel& ch = *v->ch;
    const u32 core = v->core, vn = v->vn, sm = v->smpl;
    const u32 product = IopU8(v->prog + prog::kVolume) * IopU8(v->split + split::kVolume) *
                        IopU8(sm + smpl::kVolume) * u32(v->vel);
    v->note_vol = u16(s32(product) / 16384);
    const s32 key_follow = ((v->key - IopU8(v->split + split::kPanCentreKey)) * S8(v->split + split::kPanKeyFollow) +
                            (v->key - IopU8(v->prog + prog::kPanCentreKey)) * S8(v->prog + prog::kPanKeyFollow)) /
                           12;
    v->pan_base = std::clamp(std::abs(S8(v->prog + prog::kPan)) - 0x80 + std::abs(S8(v->split + split::kPan)) +
                                 std::abs(S8(sm + smpl::kPan)) + key_follow,
                             0, 0x7F);
    SetPan(v, v->pan_ovr & 0x80 ? ch.pan : Pan(v->pan_ovr));
    v->expr = v->expr_ovr == 0xFF ? ch.expr : v->expr_ovr;
    v->vol = CalcVol(v);
    v->last_l = v->last_r = 0xFFFF;
    v->last_mono = 0xFFFF;
    if (v->id < spatial::kSeSlotCount) {
        const spatial::SeSlotInfo slot = spatial::GetSlot(v->id);
        mixer::SetVoiceSpatial(core, vn, slot.is_3d, v->id, slot.generation,
                               slot.pos_ac2.x, slot.pos_ac2.y, slot.pos_ac2.z);
    } else {
        mixer::SetVoiceSpatial(core, vn, false, 0xFF, 0, 0.0f, 0.0f, 0.0f);
    }
    WriteVolume(v);
    v->last_pitch = 0x7FFFFFFF;
    v->rate = u32((u64(IopU16(v->vagi + vagi::kRate)) << 16) * 0x057619F1 >> 42);  // rate * 65536 / 48000
    SetBend(v, v->bend_ovr & 0x8000 ? ch.bend : s16(v->bend_ovr - 0x2000));
    UpdatePitch(v);
    mixer::SetVoiceSample(core, vn, v->spu + IopU32(v->vagi + vagi::kBdOffset));
    const u8 key = v->key;
    const u32 kf = sm + smpl::kAdsrKeyFollow;  // pairs for AR, DR, SR, RR, SL
    const u16 adsr1 = KeyFollow(KeyFollow(KeyFollow(IopU16(sm + smpl::kAdsr1), key, kf, 0x7F, 8), key, kf + 2, 0xF, 4),
                                key, kf + 8, 0xF, 0);
    const u16 adsr2 = KeyFollow(KeyFollow(IopU16(sm + smpl::kAdsr2), key, kf + 4, 0x7F, 6), key, kf + 6, 0x1F, 0);
    mixer::SetVoiceAdsr(core, vn, adsr1, adsr2);
    mixer::SetNoiseMask(core, 0);  // NON: no noise voices
    const u8 attr = IopU8(sm + smpl::kSpuAttr);
    mixer::SetVoiceRouting(core, vn, (attr & 1) != 0, (attr & 2) != 0, (attr & 4) != 0, (attr & 8) != 0);
    mixer::KeyOn(core, vn);
    v->grace = 3;
    v->flags &= ~kPending;
    SetState(v, 0x20);
}

/* Whether a voice has fallen silent: released, once its envelope is down; held
   (a one-shot sample), once it has also reached its end - but not while its
   grace lasts (3 ticks, or until ENDX clears: the bit may be the last note's),
   when `envx` reads 0x7FFF. */
bool Silent(Voice* v, u32 endx, u16& envx) {
    const bool ended = endx >> v->vn & 1;
    if (!(v->flags & (kHeld | kDamped))) return envx == 0;
    if (v->grace) {
        v->grace = ended ? u8(v->grace - 1) : 0;
        envx = 0x7FFF;
        return false;
    }
    return ended && envx == 0;
}

/* Once a tick at most, when a note finds no free voice: free the silent ones. */
bool ScanAndFree() {
    bool freed = false;
    for (u32 core = 0; core < 2; core++) {
        const u32 endx = mixer::GetCoreEndMask(core);
        for (size_t i = active[core].v.size(); i-- > 0;) {
            Voice* v = active[core].v[i];
            v->envx = mixer::GetVoiceEnv(core, v->vn);
            if (Silent(v, endx, v->envx)) {
                Free(v);
                freed = true;
            }
        }
    }
    return freed;
}

/* A free voice, from the core the sample asks for, else the one with more. */
Voice* AllocFree(u8 attr) {
    const u32 core = (attr & 0x30) == 0x10 ? 0 : (attr & 0x30) == 0x20 ? 1 : free_list[0].v.size() < free_list[1].v.size();
    if (free_list[core].empty()) return nullptr;
    Voice* v = free_list[core].v.back();
    Unlink(v->core_list, v);
    return v;
}

/* The sounding voice to give up: released before damped before held, then
   the lowest priority (no higher than the new note's), then the quietest at
   the last scan. It is keyed off; the new note keys on once it has faded. */
Voice* StealActive(u16 prio, u8 attr) {
    if (!(attr & 0x30)) attr = 0x30;
    Voice* best = nullptr;
    u16 best_state = 0x300, best_prio = prio, best_envx = 0xFFFF;
    for (s32 core = 1; core >= 0; core--) {
        if (!(attr & 0x10 << core)) continue;
        for (size_t i = active[core].v.size(); i-- > 0;) {
            Voice* v = active[core].v[i];
            const u16 state = v->flags & (kHeld | kDamped);
            if (state < best_state) {
                if (v->prio > prio) continue;
            } else if (state != best_state || (v->prio == best_prio ? v->envx >= best_envx : v->prio > best_prio)) {
                continue;
            }
            best = v;
            best_state = state;
            best_prio = v->prio;
            best_envx = v->envx;
        }
    }
    if (!best) return nullptr;
    KeyOff(best);
    if (best->port->owned) best->port->owned--;
    Unlink(best->ch_list, best);
    Unlink(best->core_list, best);
    best->flags = 0;
    return best;
}

/* A stolen voice still waiting, of the lowest priority no higher than the
   new note's. */
Voice* StealPending(u16 prio, u8 attr) {
    if (!(attr & 0x30)) attr = 0x30;
    Voice* best = nullptr;
    u16 bound = u16(prio + 1);
    for (s32 core = 1; core >= 0; core--) {
        if (!(attr & 0x10 << core)) continue;
        for (size_t i = pending[core].v.size(); i-- > 0;) {
            if (pending[core].v[i]->prio < bound) {
                best = pending[core].v[i];
                bound = best->prio;
            }
        }
    }
    if (!best) return nullptr;
    if (best->port->owned) best->port->owned--;
    Unlink(best->ch_list, best);
    Unlink(best->core_list, best);
    best->flags = 0;
    return best;
}

/* The port's polyphony is full: cut its last released voice, else its last
   held one, at once (fast release). */
bool StealInPort(Port& port) {
    Voice* victim = nullptr;
    for (Channel& ch : port.ch)
        if (!ch.c.empty()) victim = ch.c.v.back();
    if (!victim) {
        for (Channel& ch : port.ch) {
            if (!ch.a.empty()) victim = ch.a.v.back();
            if (!ch.b.empty()) victim = ch.b.v.back();
        }
    }
    if (!victim) return false;
    KeyOff(victim);
    mixer::SetVoiceAdsr2(victim->core, victim->vn, 0xC021);
    Free(victim);
    return true;
}

void PortaInit(Voice* v) {
    const s32 distance = (v->ch->porta_src - v->key) << 7;
    v->porta = distance;
    v->flags |= distance < 0 ? kPortaUp : kPortaDown;
    v->porta_step = u16(u32(std::abs(distance)) * kTickMs88 / v->ch->porta_time >> 8);
}

/* §8.4: a voice for every split and sample the key and velocity select. */
void NoteOn(u32 port_index, Channel& ch, u8 key, u8 vel, u8 id) {
    Port& port = ports[port_index];
    const u32 program = ch.prog;
    if (!program) return;
    const Bank& be = *ch.bank_entry;
    const u32 splits = program + IopU32(program + prog::kSplits);
    for (u32 k = 0, n = IopU8(program + prog::kSplitCount); k < n; k++) {
        const u32 sp = splits + split::kStride * k;
        if (key < (IopU8(sp + split::kKeyLow) & 0x7F) || key > (IopU8(sp + split::kKeyHigh) & 0x7F)) continue;
        const u32 set_index = IopU16(sp + split::kSset);
        if (set_index > MaxIndex(be.sset)) continue;
        const u32 ss = be.sset + Offset(be.sset, set_index);
        if (vel < IopU8(ss + sset::kVelLow) || vel > IopU8(ss + sset::kVelHigh)) continue;
        for (u32 j = 0, m = IopU8(ss + sset::kSampleCount); j < m; j++) {
            const u32 sample_index = IopU16(ss + sset::kSamples + 2 * j);
            if (sample_index > MaxIndex(be.smpl)) continue;
            const u32 sm = be.smpl + Offset(be.smpl, sample_index);
            if (vel < (IopU8(sm + smpl::kVelLow) & 0x7F) || vel > (IopU8(sm + smpl::kVelHigh) & 0x7F)) continue;
            const u32 vag_index = IopU16(sm + smpl::kVagi);
            // shortcut: a noise sample (VAG index past the last; none in AC2) is skipped, not played as noise
            if (vag_index > MaxIndex(be.vagi)) continue;
            const u32 vg = be.vagi + Offset(be.vagi, vag_index);
            if (IopU32(vg + vagi::kBdOffset) == 0xFFFFFFFF) continue;
            if (port.owned >= port.max_voices && !StealInPort(port)) return;  // the whole note
            const u16 prio = u16(IopU8(sm + smpl::kPriority) + port.prio);
            const u8 attr = IopU8(sm + smpl::kSpuAttr);
            bool direct = true;
            Voice* v = AllocFree(attr);
            if (!v && scan_token) {
                scan_token = false;
                if (ScanAndFree()) v = AllocFree(attr);
            }
            if (!v) {
                direct = false;
                v = StealActive(prio, attr);
            }
            if (!v) v = StealPending(prio, attr);
            if (!v) continue;
            v->flags = kHeld | kPending;
            v->port = &port;
            v->ch = &ch;
            v->prog = program;
            v->split = sp;
            v->smpl = sm;
            v->vagi = vg;
            v->spu = be.spu;
            v->envx = 0;
            v->porta = 0;
            v->prio = prio;
            v->key = key;
            v->id = id;
            v->vel = vel;
            v->bend_ovr = ch.next_bend;
            v->expr_ovr = ch.next_expr;
            v->pan_ovr = ch.next_pan;
            ch.next_bend = 0xFFFF;
            ch.next_expr = ch.next_pan = 0xFF;
            port.owned++;
            PushHead(ch.a, v->ch_list, v);
            if (!(ch.porta_src & 0x80) && ch.porta_time) PortaInit(v);
            if (direct) {
                KeyOn(v);
                PushHead(active[v->core], v->core_list, v);
                State(v) = u8(0xA0 | port_index);
            } else {
                PushHead(pending[v->core], v->core_list, v);
                State(v) = u8(0x90 | port_index);
            }
        }
    }
}

/* id 0xFF: any. */
void NoteOff(Channel& ch, u8 key, u8 id) {
    if (ch.porta_src <= 0x80) ch.porta_src = key;
    for (size_t i = ch.a.v.size(); i-- > 0;) {
        Voice* v = ch.a.v[i];
        if (v->key != key || (id != 0xFF && v->id != id)) continue;
        Unlink(v->ch_list, v);
        v->flags &= ~(kHeld | kDamped);
        if (ch.damper) {
            v->flags |= kDamped;
            PushHead(ch.b, v->ch_list, v);
        } else {
            Release(ch, v);
        }
    }
}

void Damper(Channel& ch, u8 value) {
    if (value) {
        ch.damper = value;
        return;
    }
    if (!ch.damper) return;
    ch.damper = 0;
    while (!ch.b.empty()) {
        Voice* v = ch.b.v.front();
        Unlink(v->ch_list, v);
        v->flags &= ~(kHeld | kDamped);
        Release(ch, v);
    }
}

void AllNotesOff(Channel& ch) {
    for (List* list : {&ch.a, &ch.b}) {
        while (!list->empty()) {
            Voice* v = list->v.back();
            Unlink(v->ch_list, v);
            v->flags &= ~(kHeld | kDamped);
            Release(ch, v);
        }
    }
}

void AllSoundOff(Channel& ch) {
    for (List* list : {&ch.a, &ch.b, &ch.c}) {
        while (!list->empty()) {
            Voice* v = list->v.back();
            KeyOff(v);
            mixer::SetVoiceAdsr2(v->core, v->vn, 0xC021);
            Free(v);
        }
    }
}

void Bend(Channel& ch, u8 msb, u8 lsb) {
    const s16 bend = s16((msb << 7) + lsb - 0x2000);
    if (bend == ch.bend) return;
    ch.bend = bend;
    ForVoices(ch, [&](Voice* v) { SetBend(v, bend); });
}

/* NRPN 2 and 3 (spec §8.3; AC2's songs use NRPN 0 and 1 for their loops): the
   reverb's type, depth, delay and feedback, on the core `lsb` bit 4 says. */
void ReverbType(u8 lsb, u8 value) {
    if (value >= 10 || (lsb != 0 && lsb != 0x10)) return;
    u32 e[6];
    mixer::GetEffect(lsb >> 4 & 1, e);
    mixer::SetEffect(lsb >> 4 & 1, value | 0x100u, s16(e[2]), s16(e[3]), e[4], e[5]);
}
void ReverbParam(u8 lsb, u8 value) {
    if (lsb & 0xE0) return;
    u32 e[6];
    mixer::GetEffect(lsb >> 4 & 1, e);
    switch (lsb & 0xF) {
    case 0: e[2] = e[3] = u32(s16(value << 8)); break;
    case 1: e[2] = e[3] = u32(s16(-(value << 8))); break;
    case 2: e[4] = value; break;
    case 3: e[5] = value; break;
    }
    mixer::SetEffect(lsb >> 4 & 1, e[1], s16(e[2]), s16(e[3]), e[4], e[5]);
}

void ResetControllers(Channel& ch);

void ControlChange(Channel& ch, u8 cc, u8 value) {
    switch (cc) {
    case 0: ch.bank = value; break;
    case 5: ch.porta_time = u16(value * 20); break;
    case 6:
        if (ch.nrpn_lsb != 0xFF && ch.nrpn_msb == 2) ReverbType(ch.nrpn_lsb, value);
        if (ch.nrpn_lsb != 0xFF && ch.nrpn_msb == 3) ReverbParam(ch.nrpn_lsb, value);
        ch.nrpn_msb = ch.nrpn_lsb = 0xFF;  // a whole CC99, CC98, CC6 every time
        break;
    case 7:
        if (Scale(value) == ch.vol) break;
        ch.vol = Scale(value);
        ForVoices(ch, [](Voice* v) { v->vol = CalcVol(v); });
        break;
    case 10:
        if (Pan(value) == ch.pan) break;
        ch.pan = Pan(value);
        ForVoices(ch, [&](Voice* v) { SetPan(v, ch.pan); });
        break;
    case 11:
        if (Scale(value) == ch.expr) break;
        ch.expr = Scale(value);
        ForVoices(ch, [&](Voice* v) {
            v->expr = ch.expr;
            v->vol = CalcVol(v);
        });
        break;
    case 64: Damper(ch, value); break;
    case 65:
        if (!value) ch.porta_src = 0xFF;
        else if (ch.porta_src == 0xFF) ch.porta_src = 0x80;
        break;
    case 98: ch.nrpn_lsb = value; break;
    case 99:
        ch.nrpn_msb = value;
        ch.nrpn_lsb = 0xFF;
        break;
    case 120: AllSoundOff(ch); break;
    case 121: ResetControllers(ch); break;
    case 123: AllNotesOff(ch); break;
    }
}

void ResetControllers(Channel& ch) {
    Damper(ch, 0);
    Bend(ch, 0x40, 0);
    ControlChange(ch, 7, 127);
    ControlChange(ch, 10, 64);
    ControlChange(ch, 11, 127);
    ControlChange(ch, 65, 0);
}

/* Bank and program must both be valid; voices playing keep theirs. */
void ProgramChange(Port& port, Channel& ch, u8 number) {
    const Bank* be = ch.bank < 8 ? &port.bank[ch.bank] : nullptr;
    u32 program = 0;
    if (be && be->prog && number <= MaxIndex(be->prog)) {  // guard: an empty slot's chunk is at 0
        const u32 offset = Offset(be->prog, number);
        if (offset != 0xFFFFFFFF && IopU8(be->prog + offset + prog::kSplitCount)) program = be->prog + offset;
    }
    ch.prog = program;
    ch.bank_entry = program ? be : nullptr;
}

void ChannelMessage(u32 port_index, u8 status_byte, u8 d1, u8 d2) {
    Channel& ch = ports[port_index].ch[status_byte & 0xF];
    switch (status_byte & 0xF0) {
    case 0x80: NoteOff(ch, d1, 0xFF); break;
    case 0x90: d2 ? NoteOn(port_index, ch, d1, d2, 0xFF) : NoteOff(ch, d1, 0xFF); break;
    case 0xB0: ControlChange(ch, d1, d2); break;
    case 0xC0: ProgramChange(ports[port_index], ch, d1); break;
    case 0xE0: Bend(ch, d2, d1); break;
    }
}

/* Sony's SE messages (§8.3): F9 sets the next note's expression, pan or bend;
   FD changes the sounding notes a key and id select, or plays a note with an
   id. */
void SonyMessage(u32 port_index, u8 status_byte, const u8* c) {
    Channel& ch = ports[port_index].ch[c[1] & 0xF];
    if (status_byte == 0xF9) {
        if (c[0] == 0) ch.next_expr = c[2];
        else if (c[0] == 1) ch.next_pan = c[2];
        else if (c[0] == 2) ch.next_bend = u16(c[2] + c[3] * 0x80);
        return;
    }
    const u8 key = c[2] | (c[1] & 0x10 ? 0x80 : 0), id = c[3];  // key bit 7: any key; id 0x7F: any id
    const auto matching = [&](auto f) {
        ForVoices(ch, [&](Voice* v) {
            if ((id == 0x7F || v->id == id) && (key & 0x80 || v->key == key)) f(v);
        });
    };
    switch (c[0]) {
    case 0:
        matching([&](Voice* v) {
            v->expr = Scale(c[4]);
            v->vol = CalcVol(v);
        });
        break;
    case 1: matching([&](Voice* v) { SetPan(v, Pan(c[4])); }); break;
    case 2: matching([&](Voice* v) { SetBend(v, s16((c[5] << 7) + c[4] - 0x2000)); }); break;
    case 0x10: c[4] ? NoteOn(port_index, ch, key & 0x7F, c[4], id) : NoteOff(ch, key & 0x7F, id); break;
    }
}

/* A port's stream: whole messages, no running status (§4.2). A message cut
   short ends it. */
void Parse(u32 port_index, const u8* p, const u8* end) {
    static const bool kTwoDataBytes[7] = {false, true, true, true, false, false, true};  // 8n..En
    while (p < end) {
        const u8 b = *p++;
        if (b < 0x80) continue;  // a stray data byte
        if (b < 0xF0) {
            if (p >= end) return;
            const u8 d1 = *p++;
            u8 d2 = 0;
            if (kTwoDataBytes[(b >> 4) - 8]) {
                if (p >= end) return;
                d2 = *p++;
            }
            ChannelMessage(port_index, b, d1, d2);
        } else if (b == 0xF0) {
            while (p < end && *p++ != 0xF7) {}  // sysex: skipped
        } else if (b == 0xF9 || b == 0xFD) {
            const u32 n = b == 0xF9 ? 4 : 6;
            if (u32(end - p) < n) return;
            SonyMessage(port_index, b, p);
            p += n;
        }  // any other F1..FF: one byte, ignored
    }
}

/* Stolen voices whose old note has faded below 1000 key on now. */
u32 StartPendingVoices() {
    koff[0] = koff[1] = 0;
    u32 waiting = 0;
    for (u32 core = 0; core < 2; core++) {
        for (size_t i = pending[core].v.size(); i-- > 0;) {
            Voice* v = pending[core].v[i];
            if (mixer::GetVoiceEnv(core, v->vn) >= 1000) {
                waiting++;
                continue;
            }
            KeyOn(v);
            Unlink(v->core_list, v);
            PushHead(active[core], v->core_list, v);
        }
    }
    return waiting;
}

/* Every active voice: freed if silent, else portamento, pitch and volume. */
u32 UpdateVoices() {
    u32 n = 0;
    for (u32 core = 0; core < 2; core++) {
        const u32 endx = mixer::GetCoreEndMask(core);
        for (size_t i = active[core].v.size(); i-- > 0;) {
            Voice* v = active[core].v[i];
            if (scan_token) {
                u16 envx = mixer::GetVoiceEnv(core, v->vn);
                if (Silent(v, endx, envx)) {
                    Free(v);
                    continue;
                }
                std::memcpy(status + 0x38 + (core * 24 + v->vn) * 2, &envx, 2);
            }
            if (v->flags & kPortaUp) {
                v->porta += v->porta_step;
                if (v->porta >= 0) {
                    v->porta = 0;
                    v->flags &= ~kPortaUp;
                }
            } else if (v->flags & kPortaDown) {
                v->porta -= v->porta_step;
                if (v->porta <= 0) {
                    v->porta = 0;
                    v->flags &= ~kPortaDown;
                }
            }
            UpdatePitch(v);
            WriteVolume(v);
            n++;
        }
    }
    scan_token = true;
    return n;
}

}  // namespace

void Init() {
    for (Port& port : ports) port = Port{};
    for (u32 core = 0; core < 2; core++) {
        free_list[core].v.clear();
        active[core].v.clear();
        pending[core].v.clear();
        for (u32 vn = 0; vn < 24; vn++) {
            Voice& v = pool[core][vn];
            v = Voice{};
            v.core = u8(core);
            v.vn = u8(vn);
            free_list[core].v.push_back(&v);  // at the tail: the first handed out is voice 23
            v.core_list = &free_list[core];
        }
        koff[core] = 0;
    }
    mixer::ResetVoiceRouting();
    mono = false;
    scan_token = true;
    for (auto& stream : streams) stream.size = 0;
}

int Load(u32 port, u32 spu_address, u32 hd, u32 bank) {
    if (port >= kPorts || bank >= 8) return -1;
    Bank& e = ports[port].bank[bank];
    e = {};
    if (!spu_address || !hd) return 0;
    const Bank b{hd + 0x10,          hd + IopU32(hd + kProg), hd + IopU32(hd + kSset),
                 hd + IopU32(hd + kSmpl), hd + IopU32(hd + kVagi), spu_address};
    if (!IopMagic(hd, "IECSsreV") || !IopMagic(b.head, "IECSdaeH") || !IopMagic(b.prog, "IECSgorP") ||
        !IopMagic(b.sset, "IECStesS") || !IopMagic(b.smpl, "IECSlpmS") || !IopMagic(b.vagi, "IECSigaV"))
        return -1;
    e = b;
    return 0;
}

bool StreamAppend(u32 port, const u8* bytes, u32 size) {
    if (port >= kPorts || size > kStreamSize - streams[port].size) return false;
    std::memcpy(streams[port].data + streams[port].size, bytes, size);
    streams[port].size += size;
    return true;
}
u32 StreamSpace(u32 port) { return port < kPorts ? kStreamSize - streams[port].size : 0; }
void StreamClear(u32 port) {
    if (port < kPorts) streams[port].size = 0;
}

void Tick() {
    for (u32 p = 0; p < kPorts; p++) {
        if (const u32 n = streams[p].size) {
            streams[p].size = 0;
            Parse(p, streams[p].data, streams[p].data + n);
        }
    }
    const u32 waiting = StartPendingVoices(), updated = UpdateVoices();
    std::memcpy(status, &waiting, 4);
    std::memcpy(status + 4, &updated, 4);
}

int AllNoteOff(u32 port) {
    if (port >= kPorts) return -1;
    for (Channel& ch : ports[port].ch) AllNotesOff(ch);
    return 0;
}

int ResetAllControllers(u32 port) {
    if (port >= kPorts) return -1;
    for (Channel& ch : ports[port].ch) ResetControllers(ch);
    return 0;
}

int SetVolume(u32 port, u16 volume) {
    if (port >= kPorts) return -1;
    ports[port].master = volume;
    return 0;
}

/* Playing voices keep their gains until their pan is set again. */
int SetOutputMode(u32 mode) {
    if (mode > 1) return -1;
    mono = mode == 0;
    return 0;
}

int SetPortPriority(u32 port, u8 priority) {
    if (port >= kPorts) return -1;
    ports[port].prio = priority;
    return 0;
}

int SetPortMaxVoices(u32 port, u8 voices) {
    if (port >= kPorts) return -1;
    ports[port].max_voices = voices;
    return 0;
}

int SetEffectAttr(const u8* attr) {
    const auto word = [&](u32 offset) {
        u32 x;
        std::memcpy(&x, attr + offset, 4);
        return x;
    };
    const auto half = [&](u32 offset) {
        s16 x;
        std::memcpy(&x, attr + offset, 2);
        return x;
    };
    const u32 core = word(0), mode = word(4), type = (mode & 0xF) <= 10 ? mode & 0xF : 0;
    mixer::SetEffect(core, type | (mode & 0x100), half(8), half(0xA), word(0xC), word(0x10));
    mixer::SetCoreEffectEnabled(core, type != 0);
    mixer::SetCoreEffectVolume(core, u16(half(0x14)), u16(half(0x16)));
    return 0;
}

const u8* VoiceStatus() { return status; }

}  // namespace ac2::sound::syn
