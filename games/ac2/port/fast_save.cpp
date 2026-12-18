/*
 * Armored Core 2: fast memory card save/load operations.
 *
 * AC2's Save/Load UI (F_00264280 -> F_001AE350(1) -> F_001AE468 -> F_001AFD08)
 * drives From Software's memory card wrapper (F_0027D7E8) one state transition
 * per 60 Hz video frame. Both the checksummed save writer (F_0027AFB0, op 5,
 * 0x7430 bytes for game saves / 0x4420 for emblems) and the raw file writer
 * (F_0027BEF8, op 7, 0x8494 / 0x9240 bytes for icons + 0x3C4 for icon.sys)
 * split every transfer into 1 KB (0x3FF / 0x400) chunks taking 3 frames each
 * (prepare chunk -> sceMcWrite -> sceMcSync), turning a ~64 KB save on an
 * instantaneous host filesystem into ~260 video frames (~4.3 seconds) and
 * slowing save-slot scanning/loading (F_0027B7D0, op 6) by ~110 frames per
 * slot as well.
 *
 * Because ps2host's mcserv completes every RPC synchronously during SifSetDma
 * and delivers the SIF0 RPC-end interrupt on the next lifted::Tick() (the very
 * first statement of F_0027D7E8), pumping F_0027D7E8 until the active operation
 * finishes lets each file write/read complete in a single frame while executing
 * 100% of AC2's original checksum, alignment, retry, and error-handling code.
 * AC2's outer save state machine (F_001AFD08) still steps its 10 states across
 * 10 frames (~0.17s), allowing the "Saving data..." dialog's 6-frame open
 * animation to finish cleanly before transitioning to "Save complete.".
 *
 * Set AC2_FAST_SAVE=0 in the environment to restore original 1-step-per-frame
 * PS2 memory card pacing.
 */

#include "fast_save.h"

#include <atomic>
#include <cstdlib>
#include <cstring>

#include "ps2host/host.h"
#include "ps2host/memory.h"
#include "ps2host/run.h"

extern void F_0027D7E8(lifted::Context& c);

namespace ac2 {
namespace {

constexpr u32 kAddrMcStep = 0x0027D7E8u;

// From Software's memory card wrapper state block (0x01D70000 + 0xFFFFA200).
constexpr u32 kMcStateBase = 0x01D6A200u;
constexpr u32 kMcOpOffset = 0x88u;        // active op (0 = idle, 3..13 = active)
constexpr u32 kMcStateOffset = 0x8Cu;     // primary state index (0..102)
constexpr u32 kMcSubStateOffset = 0x90u;  // inner GetInfo helper state (F_0027AA58)
constexpr u32 kMcRetryOffset = 0x9Cu;     // per-step retry counter (0..2)

// Largest AC2 file transfer is the emblem icon (~37 KB -> ~136 state steps);
// 2048 comfortably covers any valid transfer while guaranteeing bounded work.
constexpr int kMaxStepsPerCall = 2048;

// If an operation makes zero state progress across this many consecutive steps
// (e.g. a delayed non-mcserv IOP reply is ahead in the SIF queue), yield back
// to the game loop so normal scheduling advances the clock.
constexpr int kMaxStalledSteps = 2;

struct McProgress {
    s32 op;
    s32 state;
    s32 substate;
    s32 retry;

    bool operator==(const McProgress& other) const {
        return op == other.op && state == other.state &&
               substate == other.substate && retry == other.retry;
    }
};

McProgress ReadMcProgress(ps2host::Memory& mem) {
    return {
        s32(mem.Read(kMcStateBase + kMcOpOffset, 4)),
        s32(mem.Read(kMcStateBase + kMcStateOffset, 4)),
        s32(mem.Read(kMcStateBase + kMcSubStateOffset, 4)),
        s32(mem.Read(kMcStateBase + kMcRetryOffset, 4)),
    };
}

bool g_in_mc_step = false;

void McStepOverride(lifted::Context& c) {
    if (g_in_mc_step) {
        F_0027D7E8(c);
        return;
    }

    g_in_mc_step = true;
    const u64 saved_ra = c.r[31];
    ps2host::Memory& mem = ps2host::GuestMemory();

    int stalled = 0;
    for (int iter = 0; iter < kMaxStepsPerCall; ++iter) {
        const McProgress before = ReadMcProgress(mem);
        c.r[31] = saved_ra;
        F_0027D7E8(c);

        // Return value in $v0: <= 0 means the MC op finished (0) or errored (< 0).
        if (s32(c.r[2]) <= 0) break;
        if (ps2host::StopRequested().load(std::memory_order_relaxed)) break;

        const McProgress after = ReadMcProgress(mem);
        if (after == before) {
            if (++stalled >= kMaxStalledSteps) break;
        } else {
            stalled = 0;
        }
    }

    c.r[31] = saved_ra;
    g_in_mc_step = false;
}

}  // namespace

void RegisterFastSaveOverrides() {
    const char* env = std::getenv("AC2_FAST_SAVE");
    if (env && std::strcmp(env, "0") == 0) return;

    ps2host::Override(
        kAddrMcStep, McStepOverride,
        "AC2 fast memory card I/O: step MC state machine to completion without 1 KB/3-frame stalls");
}

}  // namespace ac2
