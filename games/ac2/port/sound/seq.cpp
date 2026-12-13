/*
 * MODMIDI, Sony's CSL MIDI sequencer, native (sound.h, spec §7), as AC2 uses
 * it: 4 players of SQ sequences, player p writing into the synth's stream p.
 *
 * An SQ's MIDI is a standard MIDI track with Sony's economies (§4.5): a
 * note-off is 2 bytes, no velocity, and an event whose last data byte has bit
 * 7 set has no delta after it - the next event is at the same tick (the bit is
 * stripped from what is sent). A player reads it where it lies in IOP RAM,
 * its cursor an IOP address, as modmidi's pointer was.
 *
 * Time is modmidi's integer arithmetic, so a song keeps its exact phase
 * against the tick: each tick adds kTickUs to an accumulator in 1/128 us, and
 * every whole MIDI tick (tickLen, the quarter note's us over the division, in
 * the same unit) it holds moves the position on by one, playing every event up
 * to it.
 *
 * Loops are NRPN markers (§7.4): CC99 0 then CC6 id marks a loop start; CC99
 * 1, CC6 id, CC38 count jumps back to it, count more times (0: forever). AC2's
 * second SQ loops forever so; the other three end with FF 2F, which FSIOPSND's
 * bookkeeping sees as kEnded.
 *
 * Left out, as AC2 never uses them (§14): song mode, sysex output, the
 * compression table, the meta/sysex/repeat callbacks, and the volume and tempo
 * exports - so the volume scales stay at unity (CC7 goes out as it came in)
 * and the relative tempo at 0x100.
 */

#include "sound.h"

#include <algorithm>
#include <cstring>

namespace ac2::sound::seq {

namespace {

constexpr u32 kTickUnit = kTickUs << 7;  // sceMidi_Init's: a tick in 1/128 us

/* The controllers a player keeps per channel, in the order PlaySwitch(1)
   resends them; kProgram, which no controller number can equal, is the program
   change, resent second. */
constexpr u16 kProgram = 0x100;
constexpr u16 kSaved[] = {0, kProgram, 1, 2, 5, 7, 10, 11, 64, 65};
constexpr u32 kSavedCount = sizeof kSaved / sizeof kSaved[0];

struct Loop {  // an NRPN loop start
    u8 id = 0xFF;         // 0xFF: free
    u8 remaining = 0xFF;  // jumps left; 0xFF: not counting yet
    u8 runningStatus;
    u32 tick, cur;        // where to jump back to: the loop start's tick, the byte after it
};

struct Player {
    u32 midi;       // the SQ's Midi chunk (IOP), from Load
    s32 midiNum;    // the selected block, -1 none
    u32 status;     // kLoaded, kPlaying, kEnded
    u32 position;   // the MIDI tick being played
    u16 outPort[16];  // per channel, the ports (bits) its messages go to
    u32 dataStart, cur;  // the block's events, the next one (IOP)
    u32 nextTick;   // the next event's tick
    u32 acc, tickLen, division, usecPerQN;
    u8 runningStatus, noDelta, nrpnMsb, dataEntry;
    u16 chUsed;     // channels sent to since the last all-notes-off
    u8 saved[16][kSavedCount];  // kSaved's values, 0xFF unset
    u16 bend[16];   // d1 | d2 << 8 as read (d2's bit 7 kept); bit 7 of either: unset
    Loop loops[8];
};

Player players[kPlayers];

u32 Vlq(Player& pl) {
    u32 value = 0;
    u8 b;
    do {
        b = IopU8(pl.cur++);
        value = value << 7 | (b & 0x7F);
    } while (b & 0x80);
    return value;
}

void ReadDelta(Player& pl) {
    if (pl.noDelta) pl.noDelta = 0;
    else pl.nextTick += Vlq(pl);
}

/* calcTickLen, the relative tempo 0x100. Guard: a division or tempo of 0 trapped
   the IOP (and a tickLen of 0 would never let a tick end); they give the
   shortest MIDI tick instead. */
void CalcTickLen(Player& pl) {
    pl.tickLen = std::max(1u, (((pl.usecPerQN << 7) / std::max(1u, pl.division)) << 8) / 0x100);
}

void Rewind(Player& pl) {
    pl.position = pl.nextTick = pl.acc = 0;
    pl.runningStatus = pl.noDelta = 0;
    pl.nrpnMsb = pl.dataEntry = 0xFF;
    pl.cur = pl.dataStart;
    std::memset(pl.saved, 0xFF, sizeof pl.saved);
    std::memset(pl.bend, 0xFF, sizeof pl.bend);
    CalcTickLen(pl);
    ReadDelta(pl);
}

/* sendChMsg: through FSIOPSND's callback (which may rewrite it, or drop it with
   0), then to every port the channel routes to. When seeking (out false) the
   callback still sees it and the channel still counts as used. */
void Send(u32 p, u32 msg, u32 len, bool out) {
    Player& pl = players[p];
    msg = fs::ChannelMessage(p, msg & 0x7F7FFF);  // the no-delta bits stripped
    if (!msg) return;
    pl.chUsed |= 1 << (msg & 0xF);
    if (!out) return;
    const u8 bytes[3] = {u8(msg), u8(msg >> 8), u8(msg >> 16)};
    for (u32 port = 0; port < kPlayers; port++)  // modmidi's output group: ports 0..3
        if (pl.outPort[msg & 0xF] >> port & 1) syn::StreamAppend(port, bytes, len);  // no room: dropped
}

void AllNotesOff(u32 p) {
    for (u32 ch = 0; ch < 16; ch++) {
        if (!(players[p].chUsed >> ch & 1)) continue;
        Send(p, 0x40B0 | ch, 3, true);  // sustain off
        Send(p, 0x7BB0 | ch, 3, true);  // all notes off
    }
    players[p].chUsed = 0;
}

/* restoreChState: the channels' saved controllers resent. CC7 only goes out if
   the player is already playing - PlaySwitch(1) calls this before it sets
   kPlaying, so a fresh start leaves the volumes to the track (copy). */
void Restore(u32 p) {
    Player& pl = players[p];
    for (u32 ch = 0; ch < 16; ch++) {
        for (u32 i = 0; i < kSavedCount; i++) {
            const u32 value = pl.saved[ch][i];
            if (value & 0x80 || (kSaved[i] == 7 && !(pl.status & kPlaying))) continue;
            if (kSaved[i] == kProgram) Send(p, 0xC0 | ch | value << 8, 2, true);
            else Send(p, 0xB0 | ch | kSaved[i] << 8 | value << 16, 3, true);
        }
        if (!(pl.bend[ch] & 0x8080)) Send(p, 0xE0 | ch | pl.bend[ch] << 8, 3, true);
    }
}

Loop* FindLoop(Player& pl, u8 id) {
    for (Loop& loop : pl.loops)
        if (loop.id == id) return &loop;
    return nullptr;
}

/* ctrlNrpnLoop (§7.4). A loop end jumps by resetting the cursor to just after
   the loop start: the caller then reads the delta that followed it. */
void NrpnLoop(Player& pl, u32 cc, u8 value, bool out) {
    if (cc == 99) {
        pl.nrpnMsb = value;
        pl.dataEntry = 0xFF;
    } else if (cc == 6) {
        pl.dataEntry = value;
        if (pl.nrpnMsb != 0) return;
        Loop* loop = FindLoop(pl, value);
        if (!loop) loop = FindLoop(pl, 0xFF);
        // Guard: with all 8 taken the original writes a ninth entry past its
        // table, over the next player's state.
        if (!loop) return;
        *loop = {value, 0xFF, pl.runningStatus, pl.nextTick, pl.cur};
    } else if (cc == 38 && pl.nrpnMsb == 1 && pl.dataEntry != 0xFF && out) {
        Loop* loop = FindLoop(pl, pl.dataEntry);
        if (!loop) return;
        if (loop->remaining == 0xFF) loop->remaining = value;  // the first time through
        if (value == 0 || loop->remaining != 0) {
            pl.cur = loop->cur;
            pl.position = pl.nextTick = loop->tick;
            pl.runningStatus = loop->runningStatus;
            if (value) loop->remaining--;
        } else {
            loop->remaining = 0xFF;  // done: the next pass counts afresh
        }
    }
    // CC98 (NRPN LSB) plays no part.
}

/* playEvents: every event due at the position. False when the track stops:
   at its end (kEnded) or on an error (not kEnded, so FSIOPSND never restarts
   it - copy). */
bool PlayEvents(u32 p, bool out) {
    Player& pl = players[p];
    // Guard: a zero-length loop, or an SQ freed under a playing player, spun
    // the IOP here forever; no real tick holds anything like this many events.
    for (u32 budget = 1 << 20; pl.nextTick <= pl.position; budget--) {
        if (!budget) return false;
        u32 status = IopU8(pl.cur), d1;
        if (status & 0x80) {
            d1 = IopU8(pl.cur + 1);
            pl.cur += 2;
        } else {
            d1 = status;
            status = pl.runningStatus;
            pl.cur++;
            if (!status) return false;
        }
        if (status < 0xF0) {
            const u32 ch = status & 0xF, type = status & 0xF0;
            const u32 len = type == 0x80 || type == 0xC0 || type == 0xD0 ? 2 : 3;
            const u32 d2 = len == 3 ? IopU8(pl.cur++) : 0;
            pl.runningStatus = u8(status);
            if (type == 0xB0) {
                for (u32 i = 0; i < kSavedCount; i++)
                    if (kSaved[i] == d1) pl.saved[ch][i] = d2 & 0x7F;
                if (d1 == 32) pl.outPort[ch] = u16(1 << (d2 & 0xF));
                if (d1 == 6 || d1 == 38 || d1 == 98 || d1 == 99) NrpnLoop(pl, d1, d2 & 0x7F, out);
            } else if (type == 0xC0) {
                pl.saved[ch][1] = d1 & 0x7F;
            } else if (type == 0xE0) {
                pl.bend[ch] = u16(d1 | d2 << 8);
            }
            Send(p, status | d1 << 8 | d2 << 16, len, out);
            pl.noDelta = (d1 | d2) & 0x80;
        } else {
            pl.noDelta = 0;
            if (status == 0xF7) {  // the byte taken as d1 starts the length
                pl.cur--;
                pl.cur += Vlq(pl);
            } else if (status == 0xF0) {  // the byte after F0 is skipped (copy)
                pl.cur += Vlq(pl);
            } else if (status == 0xFF) {  // meta: d1 the type
                const u32 len = Vlq(pl);
                if (d1 == 0x2F) {
                    pl.status |= kEnded;
                    return false;
                }
                if (d1 == 0x51) {  // tempo, us per quarter note, big-endian
                    if (len != 3) return false;
                    pl.usecPerQN = IopU8(pl.cur) << 16 | IopU8(pl.cur + 1) << 8 | IopU8(pl.cur + 2);
                    CalcTickLen(pl);
                }
                pl.cur += len;
            } else {
                return false;
            }
        }
        ReadDelta(pl);
    }
    return true;
}

/* midiTick: a tick's worth of MIDI ticks. tickLen is read afresh each time, as
   a tempo event changes it mid-tick; acc is not rescaled. */
void MidiTick(u32 p) {
    Player& pl = players[p];
    u32 acc = pl.acc + kTickUnit;
    while (PlayEvents(p, true)) {
        if (acc < pl.tickLen) {
            pl.acc = acc;
            return;
        }
        acc -= pl.tickLen;
        pl.position++;
    }
    pl.status &= ~kPlaying;
    AllNotesOff(p);
    pl.acc = 0;
}

}  // namespace

void Init() {
    for (u32 p = 0; p < kPlayers; p++) {
        Load(p, 0);
        std::fill(std::begin(players[p].outPort), std::end(players[p].outPort), u16(1 << p));
        syn::StreamClear(p);
    }
}

int Load(u32 player, u32 sq) {
    if (player >= kPlayers) return -1;
    Player& pl = players[player];
    pl.midiNum = -1;
    pl.position = pl.status = pl.midi = 0;
    pl.chUsed = 0;
    if (!sq || !IopMagic(sq, "IECSsreV")) return -1;
    const u32 sequ = sq + IopU32(sq + 0x08);
    if (!IopMagic(sequ, "IECSuqeS")) return -1;
    const u32 midi = IopU32(sequ + 0x14);  // +0x10, the Song chunk, is song mode's
    if (midi == 0xFFFFFFFF || !IopMagic(sq + midi, "IECSidiM")) return -1;
    pl.midi = sq + midi;
    pl.status = kLoaded;
    return 0;
}

int SelectMidi(u32 player, u32 midi) {
    if (player >= kPlayers) return -1;
    Player& pl = players[player];
    if (pl.status & kPlaying) PlaySwitch(player, false);
    const bool loaded = pl.status & kLoaded;
    pl.status &= ~(kPlaying | kEnded);
    pl.midiNum = -1;
    if (!loaded || !pl.midi || IopU32(pl.midi + 0x0C) < midi) return -1;
    const u32 block = pl.midi + IopU32(pl.midi + 0x10 + midi * 4);  // -1 isn't checked (copy)
    for (Loop& loop : pl.loops) loop.id = loop.remaining = 0xFF;
    pl.dataStart = block + IopU32(block);
    pl.division = IopU16(block + 4);
    pl.usecPerQN = 500000;  // 120 bpm until the track's tempo event
    Rewind(pl);
    pl.midiNum = s32(midi);
    return 0;
}

int PlaySwitch(u32 player, bool on) {
    if (player >= kPlayers) return -1;
    Player& pl = players[player];
    if (!on) {
        if (pl.status & kPlaying) {
            AllNotesOff(player);
            pl.status &= ~kPlaying;
        }
        return 0;
    }
    if ((pl.status & (kLoaded | kEnded)) != kLoaded || pl.midiNum == -1) return -1;
    Restore(player);
    pl.status |= kPlaying;
    return 0;
}

/* A seek: the events up to `tick` played without output, so the channels'
   state and the tempo are right there. Loop ends aren't followed. */
int SetLocation(u32 player, u32 tick) {
    if (player >= kPlayers) return -1;
    Player& pl = players[player];
    if (tick < pl.position) Rewind(pl);
    while (tick > pl.position) {
        if (pl.status & kEnded) return -1;
        if (tick <= pl.nextTick) {
            pl.position = tick;
            break;
        }
        pl.position = pl.nextTick;
        if (!PlayEvents(player, false)) break;
    }
    return pl.position == tick ? 0 : -1;
}

void Tick() {
    for (u32 p = 0; p < kPlayers; p++)
        if (players[p].status & kPlaying) MidiTick(p);
}

u32 Status(u32 player) { return player < kPlayers ? players[player].status : 0; }

}  // namespace ac2::sound::seq
