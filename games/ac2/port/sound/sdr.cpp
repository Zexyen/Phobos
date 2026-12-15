/*
 * SDRDRV, Sony's sdr server, native (sound.h, spec §3.4): the libsd calls the
 * EE makes remotely, which AC2 uses for its movies' PCM on core 0.
 *
 * Of sdr's table AC2 sends three: SetParam, BlockTrans (start and stop of the
 * movie's ring) and BlockTransStatus, which the movie player busy-polls for
 * its play position - so the SPU2 is caught up to now first, and the position
 * moves on with IOP time while the EE polls. No IOP-to-EE callbacks: AC2
 * never asks for them (0xE620).
 */

#include <cstdio>

#include "mixer.h"
#include "sound.h"

#include "ps2host/iop_sound.h"

namespace ac2::sound::sdr {

namespace {
u32 result = 0;  // sdr's reply word: a procedure without a result leaves the last one's
}

std::vector<u8> Rpc(u32 procedure, const std::vector<u8>& data) {
    ps2host::iop::SoundCatchUp();
    switch (procedure & 0xFFF0) {
    case 0x8010: mixer::SetRawParam(u16(Arg(data, 1)), u16(Arg(data, 2))); break;
    case 0x80E0: result = mixer::StartStream(u16(Arg(data, 1)), u16(Arg(data, 2)), Arg(data, 3), Arg(data, 4)); break;
    case 0x8100: result = mixer::StreamStatus(u16(Arg(data, 1))); break;  // (half << 24) | address
    default: std::fprintf(stderr, "[sound] sdr: procedure 0x%X not handled\n", unsigned(procedure)); break;
    }
    return Reply(result);
}

}  // namespace ac2::sound::sdr
