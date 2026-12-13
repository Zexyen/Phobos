/*
 * FSIOPSND's ADS stream, native (sound.h, spec §10): music and briefing voice
 * by LSN from the disc, through core 1's sound-data input.
 *
 * A stream is a header sector ("SShd" ... "SSbd", its data size at +0x24),
 * then PCM16 stereo in 0x200-byte blocks of left then right - the core input's
 * own format, so the bytes go from the disc to the SPU2 as they are, at the
 * core's 48 kHz whatever the header's rate says (as on the PS2). The ring is
 * one IOP buffer the block transfer loops over; when the SPU2 crosses into one
 * half, the other is free and is refilled from the disc (OnHalf).
 *
 * The original does this on two threads: a setup thread that adsSync (0x30B0)
 * wakes for one step a call - header, preload, exit - and a refill thread the
 * transfer's half callback wakes. The disc reads here are instant, so both
 * are plain functions; what the EE sees is kept: Sync's 0, 0, 0, 1, volume at
 * the next half, the end two half events after the last refill.
 */

#include <algorithm>
#include <cstring>

#include "sound.h"

#include "ps2host/disc.h"
#include "ps2host/iop_sound.h"
#include "ps2host/iop_vm.h"

namespace ac2::sound::ads {

namespace {

using namespace ps2host::iop;

enum : u32 {  // §10.1's states; 0x10 = the setup thread owns the channel
    kClosed = 0, kReady = 2, kPlaying = 3, kStopped = 4, kPaused = 5,
    kHeaderPending = 0x11, kPreloadPending = 0x16,
};
enum : u32 {  // and flags (the original's 0x4 stop request is never seen: adsStop clears it at once)
    kPauseRequest = 0x1, kVolumeDirty = 0x2, kLoop = 0x80,
    kEnd = 0x100,        // the last data is in the ring
    kEndArmed = 0x8000,  // and the half before it has finished: the next event ends the stream
};
constexpr u32 kTransferLoop = 0x10, kTransferStop = 2;  // SdBlockTrans modes: WRITE|LOOP, STOP

struct Channel {
    u32 buffer = 0;            // the ring, in IOP RAM
    u32 half = 0;              // half the ring: a refill
    s32 position = 0;          // data bytes read into the ring so far
    u32 start_lsn = 0, lsn = 0;  // the data's first sector, the next one to read
    s32 data_size = 0;         // the header's
    u32 state = kClosed, flags = 0;
    u16 volume_l = 0x7FFF, volume_r = 0x7FFF;
};
Channel channels[2];
bool setup_alive = false;  // the original's setup thread, which each adsSync wakes for a step

void ReadSectors(u32 lsn, u32 count, u32 address) {
    u8* out = Iop(address, count * ps2host::kSectorSize);
    if (count && out && !ps2host::GuestDisc().Read(lsn, count, out)) std::memset(out, 0, count * ps2host::kSectorSize);
}

void StopCore(u32 ch) {
    SdBlockTrans(ch, kTransferStop, 0, 0);
    SdSetParam(0x0F80 | ch, 0);  // BVOLL, BVOLR
    SdSetParam(0x1080 | ch, 0);
}

// The transfer from the ring's start; the core input's volume with it, unless an effect change restarts it.
void Play(u32 ch, bool volume) {
    const Channel& a = channels[ch];
    SdBlockTrans(ch, kTransferLoop, a.buffer, a.half * 2);
    if (!volume) return;
    SdSetParam(0x0F80 | ch, a.volume_l);
    SdSetParam(0x1080 | ch, a.volume_r);
}

}  // namespace

void Reset() {
    for (Channel& a : channels) {
        if (a.buffer) Free(a.buffer);  // the original's are lost: the EE has closed them first anyway
        a = Channel{};
    }
    setup_alive = false;
}

int SetWithLsn(u32 ch, u32 lsn, u32 buffer_size) {
    ch &= 1;
    Channel& a = channels[ch];
    if (a.state != kClosed) return -1;
    // Each half must be whole sectors, as the refills read them (AC2's ring is 0x10000).
    if (!buffer_size || (buffer_size & 0xFFF)) return -1;
    a.buffer = Allocate(buffer_size);
    if (!a.buffer) return -1;
    a.half = buffer_size >> 1;
    a.start_lsn = a.lsn = lsn;
    ReadSectors(lsn, 1, a.buffer);  // the header, into the ring as the original reads it; Sync parses it
    a.state = kHeaderPending;
    a.position = 0;
    a.flags = 0;
    SdSetBlockHalfHandler(ch, OnHalf);
    setup_alive = true;
    return 0;
}

int Sync() {
    if (!setup_alive) return 1;
    // One step of the setup thread: each channel it owns moves on a state;
    // when it owns none it exits, and the call after that sees it gone.
    bool owned = false;
    for (Channel& a : channels) {
        if (a.state == kHeaderPending) {
            a.data_size = s32(IopU32(a.buffer + 0x24));
            a.lsn = ++a.start_lsn;  // the data starts at the next sector
            ReadSectors(a.lsn, a.half >> 10, a.buffer);  // the whole ring
            a.state = kPreloadPending;
            owned = true;
        } else if (a.state == kPreloadPending) {
            a.state = kReady;
            a.position = s32(a.half * 2);
            a.lsn += a.half >> 10;
            owned = true;
        }
    }
    if (!owned) setup_alive = false;
    return 0;
}

int Start(u32 ch, u32 loop) {
    ch &= 1;
    Channel& a = channels[ch];
    // From playing or stopped the original rewinds through the file API,
    // which an LSN stream has no file for: it hangs. Refuse instead.
    if (a.state != kReady && a.state != kPaused) return -1;
    Play(ch, true);
    a.state = kPlaying;
    if (loop == 1) a.flags |= kLoop;
    return 0;
}

int Stop(u32 ch) {
    ch &= 1;
    Channel& a = channels[ch];
    if (a.state >= 6) return 0;  // still setting up: nothing to stop
    if (a.state != kPlaying && a.state != kPaused) return -1;
    StopCore(ch);
    a.state = kStopped;
    a.flags = 0;
    return 0;
}

int Pause(u32 ch) {
    Channel& a = channels[ch & 1];
    if (a.state != kPlaying) return -1;
    a.flags |= kPauseRequest;  // at the next half, after its refill
    return 0;
}

int Close(u32 ch) {
    ch &= 1;
    Channel& a = channels[ch];
    SdSetParam(0x0F80 | ch, 0);
    SdSetParam(0x1080 | ch, 0);
    // The original waits for a playing stream to stop by itself - forever if
    // it loops - and frees the ring without forgetting it, so AC2's quit,
    // which closes channel 1 twice, frees it twice. Stop it, forget it.
    if (a.state == kPlaying) SdBlockTrans(ch, kTransferStop, 0, 0);
    if (a.buffer) Free(a.buffer);
    a.buffer = 0;
    a.state = kClosed;
    if (channels[0].state == kClosed && channels[1].state == kClosed) setup_alive = false;
    return 0;
}

int Volume(u32 ch, u16 left, u16 right) {
    Channel& a = channels[ch & 1];
    a.volume_l = left;
    a.volume_r = right;
    if (a.state == kPlaying) a.flags |= kVolumeDirty;  // at the next half; otherwise at Start
    return 0;
}

u32 State(u32 ch) { return channels[ch & 1].state; }

void Restart(u32 ch, bool volume) {
    if (channels[ch & 1].state == kPlaying) Play(ch & 1, volume);
}

void OnHalf(u32 core) {
    core &= 1;
    Channel& a = channels[core];
    if (a.state != kPlaying) return;
    if (a.flags & kEnd) {
        // The last refill went into the half playing from this event on: stop
        // at the next one, when it has played (the original sleeps once more).
        if (!(a.flags & kEndArmed)) {
            a.flags |= kEndArmed;
            return;
        }
        StopCore(core);
        a.state = kStopped;
        a.flags = 0;
        return;
    }
    if (a.flags & kVolumeDirty) {
        SdSetParam(0x0F80 | core, a.volume_l);
        SdSetParam(0x1080 | core, a.volume_r);
        a.flags &= ~kVolumeDirty;
    }
    // The half just finished: the one the SPU2 isn't reading.
    const u32 dst = a.buffer + a.half * (1 - ((SdBlockTransStatus(core) >> 24) & 1));
    const s32 left = std::max(a.data_size - a.position, 0);  // never below 0: a stream shorter than the ring
    if (s32(a.half) < left) {
        ReadSectors(a.lsn, a.half >> 11, dst);
        a.lsn += a.half >> 11;
        a.position += s32(a.half);
    } else {
        ReadSectors(a.lsn, (u32(left) + 0x7FF) >> 11, dst);
        if (a.flags & kLoop) {  // the next half starts the data again, after this one's silence
            a.lsn = a.start_lsn;
            a.position = 0;
        } else {
            a.flags |= kEnd;
        }
        if (u8* tail = Iop(dst + u32(left), a.half - u32(left))) std::memset(tail, 0, a.half - u32(left));
    }
    if (a.flags & kPauseRequest) {
        StopCore(core);
        a.state = kPaused;
        a.flags &= ~kPauseRequest;
    }
}

/* The channel's life against a disc of one stream made here: header at LSN
   0, then 0x18400 bytes - the 0x10000 preload, a whole half, a 0x400 tail -
   each sector filled with its LSN. Replaces the guest disc: a test hook
   (AC2_SOUND_SELFCHECK), not for a run that goes on to play. */
bool SelfCheck() {
    constexpr u32 kData = 0x18400, kSectors = 1 + (kData + 0x7FF) / ps2host::kSectorSize;
    std::vector<u8> image(kSectors * ps2host::kSectorSize);
    for (u32 s = 1; s < kSectors; ++s) std::memset(&image[s * ps2host::kSectorSize], int(s), ps2host::kSectorSize);
    std::memcpy(image.data(), "SShd", 4);
    std::memcpy(&image[0x24], &kData, 4);
    ps2host::GuestDisc().Use(image);

    Reset();
    const Channel& a = channels[1];
    auto set_up = [&] {
        bool ok = SetWithLsn(1, 0, 0x10000) == 0 && SetWithLsn(1, 0, 0x10000) == -1;
        for (int expect : {0, 0, 0, 1}) ok = ok && Sync() == expect;  // header, preload, exit, gone
        return ok && a.state == kReady && a.data_size == s32(kData) && a.lsn == 33 && IopU8(a.buffer) == 1 &&
               IopU8(a.buffer + 0xFFFF) == 32;
    };
    auto finished = [&] { return a.buffer + a.half * (1 - ((SdBlockTransStatus(1) >> 24) & 1)); };

    bool ok = set_up() && Start(1, 0) == 0 && a.state == kPlaying;
    OnHalf(1);  // a whole half: sectors 33..48
    ok = ok && a.position == 0x18000 && a.lsn == 49;
    const u32 tail = finished();
    OnHalf(1);  // the tail: sector 49's 0x400 bytes, then silence
    ok = ok && (a.flags & kEnd) && IopU8(tail) == 49 && IopU8(tail + 0x3FF) == 49 && IopU8(tail + 0x400) == 0 &&
         IopU8(tail + 0x7FFF) == 0;
    OnHalf(1);  // the tail plays
    ok = ok && a.state == kPlaying;
    OnHalf(1);  // and has played
    ok = ok && a.state == kStopped && Start(1, 0) == -1;
    Close(1);
    ok = ok && a.state == kClosed && !a.buffer && Sync() == 1;

    ok = ok && set_up() && Start(1, 1) == 0;  // looping: the tail's half, then the data's start again
    OnHalf(1);
    OnHalf(1);
    ok = ok && a.position == 0 && a.lsn == 1 && !(a.flags & kEnd) && a.state == kPlaying;
    ok = ok && Volume(1, 0x1000, 0x1000) == 0 && (a.flags & kVolumeDirty);
    OnHalf(1);
    ok = ok && !(a.flags & kVolumeDirty) && a.position == 0x8000 && a.lsn == 17;
    ok = ok && Stop(1) == 0 && a.state == kStopped && Stop(1) == -1 && Close(1) == 0 && Close(1) == 0;
    return ok;
}

}  // namespace ac2::sound::ads
