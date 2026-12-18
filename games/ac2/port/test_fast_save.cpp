/*
 * Unit tests for games/ac2/port/fast_save.cpp (fast memory card state machine).
 *
 * Build & run:
 *   clang++ -std=c++17 -Wall -Wextra -Werror \
 *       -Iengine/host/include -Iengine/runtime/include \
 *       games/ac2/port/fast_save.cpp games/ac2/port/test_fast_save.cpp \
 *       -o /tmp/test_fast_save && /tmp/test_fast_save
 */

#include "fast_save.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>

#include "ps2host/host.h"
#include "ps2host/memory.h"
#include "ps2host/run.h"

namespace {

constexpr u32 kAddrMcStep = 0x0027D7E8u;
constexpr u32 kMcStateBase = 0x01D6A200u;
constexpr u32 kMcOpOffset = 0x88u;
constexpr u32 kMcStateOffset = 0x8Cu;
constexpr u32 kMcSubStateOffset = 0x90u;
constexpr u32 kMcRetryOffset = 0x9Cu;

ps2host::Memory g_mem;
std::map<u32, ps2host::GuestFunction> g_overrides;
std::atomic<bool> g_stop_requested{false};
std::function<void(lifted::Context&)> g_mc_step_impl;
int g_mc_step_calls = 0;
int g_failures = 0;

void Expect(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define EXPECT(x) Expect(static_cast<bool>(x), #x, __LINE__)

void WriteMcState(s32 op, s32 state, s32 substate = 0, s32 retry = 0) {
    g_mem.Write(kMcStateBase + kMcOpOffset, u32(op), 4);
    g_mem.Write(kMcStateBase + kMcStateOffset, u32(state), 4);
    g_mem.Write(kMcStateBase + kMcSubStateOffset, u32(substate), 4);
    g_mem.Write(kMcStateBase + kMcRetryOffset, u32(retry), 4);
}

void ResetTestState() {
    g_stop_requested.store(false, std::memory_order_relaxed);
    g_mc_step_calls = 0;
    g_mc_step_impl = nullptr;
    WriteMcState(0, 0, 0, 0);
}

}  // namespace

void F_0027D7E8(lifted::Context& c) {
    ++g_mc_step_calls;
    if (g_mc_step_impl) g_mc_step_impl(c);
}

namespace ps2host {

Memory::Memory() : rdram_(kRdramSize, 0u) {}

u64 Memory::Read(u32 address, u32 size) {
    const u32 phys = address & 0x01FFFFFFu;
    u64 v = 0;
    if (phys + size <= rdram_.size()) std::memcpy(&v, rdram_.data() + phys, size);
    return v;
}

void Memory::Write(u32 address, u64 value, u32 size) {
    const u32 phys = address & 0x01FFFFFFu;
    if (phys + size <= rdram_.size()) std::memcpy(rdram_.data() + phys, &value, size);
}

Memory& GuestMemory() { return g_mem; }

void Override(u32 address, GuestFunction function, const char*) {
    g_overrides[address] = std::move(function);
}

std::atomic<bool>& StopRequested() { return g_stop_requested; }

}  // namespace ps2host

namespace {

void TestIdleCallsOnce() {
    ResetTestState();
    g_mc_step_impl = [](lifted::Context& c) { c.r[2] = 0; };

    lifted::Context c{};
    c.r[31] = 0x001AFD8Cu;
    g_overrides.at(kAddrMcStep)(c);

    EXPECT(g_mc_step_calls == 1);
    EXPECT(s32(c.r[2]) == 0);
    EXPECT(u32(c.r[31]) == 0x001AFD8Cu);
}

void TestChunkedWriteCompletesInSingleCall() {
    ResetTestState();
    // Simulate F_0027AFB0 writing 30 x 1 KB chunks (states 19 -> 20 -> 21 loop).
    WriteMcState(5, 19);
    int chunks_left = 30;
    g_mc_step_impl = [&](lifted::Context& c) {
        const s32 state = s32(g_mem.Read(kMcStateBase + kMcStateOffset, 4));
        if (state == 19) {
            if (chunks_left == 0) {
                WriteMcState(0, 0);
                c.r[2] = 0;
                return;
            }
            WriteMcState(5, 20);
        } else if (state == 20) {
            WriteMcState(5, 21);
        } else if (state == 21) {
            --chunks_left;
            WriteMcState(5, 19);
        }
        c.r[2] = 5;
    };

    lifted::Context c{};
    c.r[31] = 0x001AFFD8u;
    g_overrides.at(kAddrMcStep)(c);

    EXPECT(chunks_left == 0);
    EXPECT(g_mc_step_calls == 30 * 3 + 1);
    EXPECT(s32(c.r[2]) == 0);
    EXPECT(u32(c.r[31]) == 0x001AFFD8u);
}

void TestSingleTickReplyDelayStillCompletes() {
    ResetTestState();
    WriteMcState(7, 10);
    int sync_polls = 0;
    g_mc_step_impl = [&](lifted::Context& c) {
        const s32 state = s32(g_mem.Read(kMcStateBase + kMcStateOffset, 4));
        if (state == 10) {
            WriteMcState(7, 11);
            c.r[2] = 7;
        } else if (state == 11) {
            // First poll sees RPC still pending; next tick delivers reply and completes.
            if (++sync_polls == 1) {
                c.r[2] = 7;
            } else {
                WriteMcState(0, 0);
                c.r[2] = 0;
            }
        }
    };

    lifted::Context c{};
    c.r[31] = 0x001B00B8u;
    g_overrides.at(kAddrMcStep)(c);

    EXPECT(sync_polls == 2);
    EXPECT(g_mc_step_calls == 3);
    EXPECT(s32(c.r[2]) == 0);
}

void TestPersistentStallYieldsCleanly() {
    ResetTestState();
    WriteMcState(5, 21);
    g_mc_step_impl = [](lifted::Context& c) {
        // State never advances (e.g. blocked behind a delayed IOP reply).
        c.r[2] = 5;
    };

    lifted::Context c{};
    c.r[31] = 0x001AFFD8u;
    g_overrides.at(kAddrMcStep)(c);

    EXPECT(g_mc_step_calls == 2);
    EXPECT(s32(c.r[2]) == 5);
}

void TestErrorStopsImmediately() {
    ResetTestState();
    WriteMcState(5, 4);
    g_mc_step_impl = [](lifted::Context& c) {
        WriteMcState(0, 0);
        c.r[2] = u64(s64(-5));
    };

    lifted::Context c{};
    c.r[31] = 0x001AFFD8u;
    g_overrides.at(kAddrMcStep)(c);

    EXPECT(g_mc_step_calls == 1);
    EXPECT(s32(c.r[2]) == -5);
}

void TestStopRequestedBreaksLoop() {
    ResetTestState();
    WriteMcState(5, 19);
    g_mc_step_impl = [](lifted::Context& c) {
        const s32 state = s32(g_mem.Read(kMcStateBase + kMcStateOffset, 4));
        WriteMcState(5, state + 1);
        if (g_mc_step_calls == 3) g_stop_requested.store(true, std::memory_order_relaxed);
        c.r[2] = 5;
    };

    lifted::Context c{};
    g_overrides.at(kAddrMcStep)(c);

    EXPECT(g_mc_step_calls == 3);
    EXPECT(s32(c.r[2]) == 5);
}

void TestEnvVarDisable() {
    g_overrides.clear();
    setenv("AC2_FAST_SAVE", "0", 1);
    ac2::RegisterFastSaveOverrides();
    EXPECT(g_overrides.count(kAddrMcStep) == 0);

    unsetenv("AC2_FAST_SAVE");
    ac2::RegisterFastSaveOverrides();
    EXPECT(g_overrides.count(kAddrMcStep) == 1);
}

}  // namespace

int main() {
    TestEnvVarDisable();
    TestIdleCallsOnce();
    TestChunkedWriteCompletesInSingleCall();
    TestSingleTickReplyDelayStillCompletes();
    TestPersistentStallYieldsCleanly();
    TestErrorStopsImmediately();
    TestStopRequestedBreaksLoop();

    if (g_failures != 0) {
        std::fprintf(stderr, "test_fast_save: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("test_fast_save: all tests passed\n");
    return 0;
}
