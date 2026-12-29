/*
 * Unit tests for games/ac2/port/widescreen.cpp menu layout classification:
 *   - Closing split bottom footer bars (e.g. Shop 0..480) stretch horizontally
 *     past x=576 in F_001B5360/F_001B62C0/F_001B6C30; resting bounds (+0x10..+0x1C)
 *     keep them classified as kAnchorCentre so Credits text (y >= 192) never
 *     jumps to Anchor::kLeft (center of screen) while opening or closing Shop.
 *   - Opening split bottom footer bars whose animated Y overshoots above y=188
 *     still classify as kAnchorCentre from resting bounds.
 *   - Genuine full-width bottom footers (0..640) classify as kExtendBar across
 *     open, steady, and close animations, split 3-slice caps using live +0xA0/+0xB0,
 *     and keep left-aligned footer description text anchored kLeft.
 *   - Closing left body panels on 3D AC screens stay kLeft and do not inject a
 *     modal_rect when their closing animation stretches past x=360.
 *   - Edit Color Menu left-column panels (RGB header/body 40..316, 5th swatch
 *     264..316) and swatch bottom-right selection triangles/glows (up to x=320,
 *     y=198) all stay kLeft together instead of splitting to kCentre.
 *   - Assembly's warnings, drawn as two tiles (308..564 and 564..616), stay
 *     centred together, while other tiles from the same draw function don't.
 *
 * Build & run:
 *   clang++ -std=c++17 -Wall -Wextra -Werror \
 *       -Iengine/host/include -Iengine/runtime/include \
 *       games/ac2/port/widescreen.cpp games/ac2/port/test_widescreen.cpp \
 *       -o /tmp/test_widescreen && /tmp/test_widescreen
 */

#include "hd_fonts.h"
#include "high_fps.h"
#include "widescreen.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "ps2host/host.h"
#include "ps2host/hud.h"
#include "ps2host/memory.h"
#include "ps2host/native_video.h"
#include "ps2host/run.h"
#include "ps2host/settings.h"
#include "ps2rt/lifted.h"

namespace {

constexpr u32 kAddrMenuFrameStart = 0x001EC3A0u;
constexpr u32 kAddrMenuVifKick2 = 0x001ED288u;
constexpr u32 kAddrMenuVifKick1 = 0x001ED3C0u;
constexpr u32 kAddrMenuWin3Slice = 0x001B57D0u;
constexpr u32 kAddrMenuWinBorder = 0x001B6580u;
constexpr u32 kAddrMenuWinAlt = 0x001B6ED8u;
constexpr u32 kAddrMenuStringDraw = 0x001B9EE8u;
constexpr u32 kAddrMenuTileDraw = 0x001BBAD8u;
constexpr u32 kAddrMenuAcDraw = 0x001DFCB0u;
constexpr u32 kAddrArenaRankDraw = 0x00257710u;
constexpr u32 kArenaRankSingleTable = 0x00427CF8u;
constexpr u32 kArenaRankDoubleTable = 0x00427D20u;
constexpr u32 kMenuDmaStateAddr = 0x003F8650u;
constexpr u32 kMenuWinTableAddr = 0x01D1DA00u;
constexpr u32 kMenuTextCursorXAddr = 0x01D1DC30u;
constexpr u32 kMenuTileTableAddr = 0x01D1DDA0u;

constexpr int kOfxMainGs = 0x6C00;  // 1728 << 4
constexpr int kOfyMainGs = 0x7900;  // 1936 << 4
constexpr int kCenterXGs = 0x8000;  // 2048 << 4
constexpr int kHalfXFullGs = 0x1400;

ps2host::Memory g_mem;
std::map<u32, ps2host::GuestFunction> g_overrides;
std::function<void(u32*, u32, u32)> g_path2_filter;
std::function<bool()> g_path2_active;
float g_aspect = 16.0f / 9.0f;
std::map<std::string, std::string> g_settings;
int g_failures = 0;

// Simulated menu sprite write pointer in guest RAM at kMenuDmaStateAddr + 0x2C0.
u32 g_sprite_write_ptr = 0x01000000u;
float g_next_string_end_x = 0.0f;

u32 FloatToBits(float f) {
    u32 bits = 0;
    std::memcpy(&bits, &f, sizeof bits);
    return bits;
}

void WriteF32(u32 addr, float v) { g_mem.Write(addr, FloatToBits(v), 4); }
void WriteU32(u32 addr, u32 v) { g_mem.Write(addr, v, 4); }

void Check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

void CheckEq(int got, int want, const char* msg) {
    if (got != want) {
        std::fprintf(stderr, "FAIL: %s (got %d, want %d)\n", msg, got, want);
        ++g_failures;
    }
}

struct WindowSpec {
    u32 win_id = 0;
    u32 struct_addr = 0;
    float base_mid_x0 = 0.0f, base_y0_448 = 0.0f;
    float base_mid_x1 = 0.0f, base_y1_448 = 0.0f;
    float cur_mid_x0 = 0.0f, cur_y0_448 = 0.0f;
    float cur_mid_x1 = 0.0f, cur_y1_448 = 0.0f;
    float left_w = 16.0f, right_w = 16.0f;
};

void ResetMenuWinTable() {
    for (u32 i = 0; i < 128u; ++i) {
        WriteU32(kMenuWinTableAddr + i * 4u, 0u);
    }
}

void InstallWindow(u32 slot, const WindowSpec& w) {
    WriteU32(kMenuWinTableAddr + slot * 4u, w.struct_addr);
    WriteU32(w.struct_addr + 0x00u, w.win_id);
    WriteF32(w.struct_addr + 0x10u, w.base_mid_x0);
    WriteF32(w.struct_addr + 0x14u, w.base_y0_448);
    WriteF32(w.struct_addr + 0x18u, w.base_mid_x1);
    WriteF32(w.struct_addr + 0x1Cu, w.base_y1_448);
    WriteF32(w.struct_addr + 0x48u, w.left_w);
    WriteF32(w.struct_addr + 0x4Cu, w.right_w);
    WriteF32(w.struct_addr + 0xA0u, w.cur_mid_x0);
    WriteF32(w.struct_addr + 0xA4u, w.cur_y0_448);
    WriteF32(w.struct_addr + 0xB0u, w.cur_mid_x1);
    WriteF32(w.struct_addr + 0xB4u, w.cur_y1_448);
}

// Builds a minimal PACKED GIF packet with one textured sprite (2 XYZ2 vertices).
std::vector<u32> MakeSpritePacket(float x0, float y0, float x1, float y1) {
    // 1 GIFtag qword + 2 XYZ2 qwords (nloop=2, nreg=1, reg=0x5 XYZ2, pre=1, prim=sprite|textured=0x16).
    std::vector<u32> w(12, 0u);
    const u64 prim = 0x16ull;
    const u64 tag_lo = 2ull | (1ull << 46) | (prim << 47) | (1ull << 60);
    const u64 tag_hi = 0x5ull;
    w[0] = u32(tag_lo & 0xFFFFFFFFull);
    w[1] = u32(tag_lo >> 32);
    w[2] = u32(tag_hi & 0xFFFFFFFFull);
    w[3] = u32(tag_hi >> 32);

    const int gx0 = kOfxMainGs + int(std::lround(x0 * 16.0f));
    const int gy0 = kOfyMainGs + int(std::lround(y0 * 16.0f));
    const int gx1 = kOfxMainGs + int(std::lround(x1 * 16.0f));
    const int gy1 = kOfyMainGs + int(std::lround(y1 * 16.0f));
    w[4] = u32(gx0 & 0xFFFF);
    w[5] = u32(gy0 & 0xFFFF);
    w[8] = u32(gx1 & 0xFFFF);
    w[9] = u32(gy1 & 0xFFFF);
    return w;
}

int SpriteX0(const std::vector<u32>& pkt) { return int(pkt[4] & 0xFFFFu); }
int SpriteX1(const std::vector<u32>& pkt) { return int(pkt[8] & 0xFFFFu); }

void CallOverride(u32 addr, lifted::Context& c) {
    auto it = g_overrides.find(addr);
    Check(it != g_overrides.end(), "override registered");
    if (it != g_overrides.end()) it->second(c);
}

void BeginFrame() {
    g_sprite_write_ptr = 0x01000000u;
    WriteU32(kMenuDmaStateAddr + 0x2C0u, g_sprite_write_ptr);
    lifted::Context c{};
    CallOverride(kAddrMenuFrameStart, c);
}

u32 DrawWindow(u32 fn_addr, u32 win_id) {
    const u32 packet_addr = g_sprite_write_ptr;
    lifted::Context c{};
    c.r[4] = win_id;
    CallOverride(fn_addr, c);
    return packet_addr;
}

u32 DrawString(float start_x, float end_x) {
    const u32 arg_addr = 0x01800000u;
    WriteF32(arg_addr, start_x);
    g_next_string_end_x = end_x;
    const u32 packet_addr = g_sprite_write_ptr;
    lifted::Context c{};
    c.r[4] = arg_addr;
    CallOverride(kAddrMenuStringDraw, c);
    return packet_addr;
}

void DrawAc3D() {
    lifted::Context c{};
    CallOverride(kAddrMenuAcDraw, c);
}

void KickVif() {
    lifted::Context c{};
    CallOverride(kAddrMenuVifKick1, c);
    CallOverride(kAddrMenuVifKick2, c);
}

int ExpectedX(float x_px, ps2host::hud::Anchor anchor) {
    const float sx = (4.0f / 3.0f) / g_aspect;
    const int x_gs = kOfxMainGs + int(std::lround(x_px * 16.0f));
    return ps2host::hud::PlaceGs(x_gs, kCenterXGs, kHalfXFullGs, sx, anchor);
}

}  // namespace

// ---- Host and lifted stubs ----

namespace ps2host {

Memory::Memory() : rdram_(kRdramSize, 0u) {}

u8* Memory::Translate(u32 address, u32 size) {
    if (address >= 0x70000000u && address < 0x70004000u) {
        const u32 off = address - 0x70000000u;
        return off + size <= scratchpad_.size() ? scratchpad_.data() + off : nullptr;
    }
    const u32 off = address & 0x01FFFFFFu;
    return off + size <= rdram_.size() ? rdram_.data() + off : nullptr;
}

u64 Memory::Read(u32 address, u32 size) {
    const u8* p = Translate(address, size);
    if (!p) return 0;
    u64 v = 0;
    std::memcpy(&v, p, size);
    return v;
}

void Memory::Write(u32 address, u64 value, u32 size) {
    if (u8* p = Translate(address, size)) std::memcpy(p, &value, size);
}

Memory& GuestMemory() { return g_mem; }

void Override(u32 addr, GuestFunction fn, const char*) { g_overrides[addr] = fn; }

void SetPath2Filter(std::function<void(u32*, u32, u32)> filter) { g_path2_filter = std::move(filter); }
void SetPath2FilterActive(std::function<bool()> active) { g_path2_active = std::move(active); }

void Vif1Run(std::function<void()> command) {
    if (command) command();
}

float PictureAspect() { return g_aspect; }
void SetWindowAspect(const std::string&) {}
void RunWindowAspect(const std::string&) {}
void OnFmvPlaybackEnd() {}

std::string Setting(const std::string& key, const std::string& fallback) {
    auto it = g_settings.find(key);
    return it != g_settings.end() ? it->second : fallback;
}
void SetSetting(const std::string& key, const std::string& value) { g_settings[key] = value; }
void AddPortOptions(const std::vector<PortOption>&) {}

namespace hud {
void SetGame(const Game&) {}
Anchor AnchorOf(const ElementId&) { return Anchor::kCentre; }
float Place(float x, float centre, float half, float k, Anchor anchor) {
    switch (anchor) {
        case Anchor::kLeft: return centre - half + (x - (centre - half)) * k;
        case Anchor::kRight: return centre + half - ((centre + half) - x) * k;
        case Anchor::kCentre: return centre + (x - centre) * k;
        case Anchor::kStretch: return x;
    }
    return x;
}
int PlaceGs(int x, int centre, int half, float k, Anchor anchor) {
    return int(std::lround(Place(float(x), float(centre), float(half), k, anchor)));
}
void CellOf(float, float, char cell[3]) {
    cell[0] = 'M';
    cell[1] = 'C';
    cell[2] = 0;
}
void EditorInput() {}
void Seen(const ElementId&) {}
bool Hidden(const ElementId&) { return false; }
}  // namespace hud

}  // namespace ps2host

namespace ac2 {
void SyncHdFontsFromSettings() {}
bool HdFontsInDynamicText() { return false; }
bool HdFontsNeedsMenuAtlas() { return false; }
void HdFontsObserveHudTex0(u64) {}
void HdFontsEnsureMsgBox() {}
bool HighFpsOnLockReticleMain(lifted::Context&) { return false; }
void HighFpsOnLockReticleProject(u32, u32, u32) {}
}  // namespace ac2

#define STUB_FN(name) void name(lifted::Context&) {}
STUB_FN(F_0028AD48)
STUB_FN(F_001B3D90)
STUB_FN(F_001AB6E0)
STUB_FN(F_0010A980)
STUB_FN(F_00232688)
STUB_FN(F_00232440)
STUB_FN(F_00248778)
STUB_FN(F_002425B0)
STUB_FN(F_00242ED8)
STUB_FN(F_001EC3A0)
STUB_FN(F_001ED288)
STUB_FN(F_001ED3C0)
STUB_FN(F_001FEAE0)
STUB_FN(F_001FECA0)
STUB_FN(F_001DFCB0)
STUB_FN(F_00115250)
STUB_FN(F_001153F0)
STUB_FN(F_00115460)
STUB_FN(F_0011EA18)
STUB_FN(F_00123CC8)
STUB_FN(F_00159080)
STUB_FN(F_001595D0)
STUB_FN(F_00159C30)
STUB_FN(F_00198D80)
STUB_FN(F_00199098)
STUB_FN(F_001036E0)
STUB_FN(F_00107410)
STUB_FN(F_00106B40)
STUB_FN(F_0019EDE0)
STUB_FN(F_00269500)
STUB_FN(F_0010D5A8)
STUB_FN(F_001144A0)
STUB_FN(F_001146D8)
STUB_FN(F_00114800)
STUB_FN(F_00114A98)
STUB_FN(F_0019ECE0)
STUB_FN(F_001A0008)
STUB_FN(F_00232B90)

u8 g_observed_arena_w0 = 0;
u8 g_observed_arena_w1 = 0;

void F_00257710(lifted::Context& c) {
    const s32 rank = s32(u32(c.r[4]));
    if (rank >= 0 && rank < 10) {
        g_observed_arena_w0 = u8(g_mem.Read(kArenaRankSingleTable + u32(rank) * 4u + 2u, 1));
        g_observed_arena_w1 = 0;
    } else if (rank >= 10 && rank < 100) {
        g_observed_arena_w0 = u8(g_mem.Read(kArenaRankDoubleTable + u32(rank / 10) * 4u + 2u, 1));
        g_observed_arena_w1 = u8(g_mem.Read(kArenaRankDoubleTable + u32(rank % 10) * 4u + 2u, 1));
    } else {
        g_observed_arena_w0 = 0;
        g_observed_arena_w1 = 0;
    }
}
STUB_FN(F_00115CA8)
STUB_FN(F_001160E0)
STUB_FN(F_001164E0)
STUB_FN(F_00116908)
STUB_FN(F_00116E30)
STUB_FN(F_00117258)
STUB_FN(F_001173E0)
STUB_FN(F_00117D80)
STUB_FN(F_00118050)
STUB_FN(F_001182E0)
STUB_FN(F_00118568)
STUB_FN(F_00119438)
STUB_FN(F_00119780)
STUB_FN(F_00119990)
STUB_FN(F_00119BA8)
STUB_FN(F_0011A130)
STUB_FN(F_0011A498)
STUB_FN(F_0011AAF8)
STUB_FN(F_0011B160)
STUB_FN(F_0011B5C0)
STUB_FN(F_00117B30)
STUB_FN(F_00117550)
STUB_FN(F_00117938)
STUB_FN(F_0011C5C8)
STUB_FN(F_0011C9E0)
STUB_FN(F_0011CEA0)
STUB_FN(F_0011D3D0)
STUB_FN(F_0011D838)
STUB_FN(F_0011DBD8)
STUB_FN(F_0011DE08)
STUB_FN(F_0011E070)
STUB_FN(F_0011E308)
STUB_FN(F_0011E5C0)
STUB_FN(F_0011B7D0)
STUB_FN(F_0011F8E8)
STUB_FN(F_0011FA50)
STUB_FN(F_00120358)
STUB_FN(F_001206C8)
STUB_FN(F_00120998)
STUB_FN(F_00120AD0)
STUB_FN(F_00120C38)
STUB_FN(F_00120ED0)
STUB_FN(F_00121060)
STUB_FN(F_001212A8)
STUB_FN(F_00121690)
STUB_FN(F_00121888)
STUB_FN(F_00121E38)
#undef STUB_FN

// Window and string draw stubs advance the simulated VIF1 sprite write pointer.
void F_001B57D0(lifted::Context&) {
    g_sprite_write_ptr += 0x100u;
    WriteU32(kMenuDmaStateAddr + 0x2C0u, g_sprite_write_ptr);
}
void F_001B6580(lifted::Context&) {
    g_sprite_write_ptr += 0x100u;
    WriteU32(kMenuDmaStateAddr + 0x2C0u, g_sprite_write_ptr);
}
void F_001B6ED8(lifted::Context&) {
    g_sprite_write_ptr += 0x100u;
    WriteU32(kMenuDmaStateAddr + 0x2C0u, g_sprite_write_ptr);
}
void F_001BBAD8(lifted::Context&) {
    g_sprite_write_ptr += 0x100u;
    WriteU32(kMenuDmaStateAddr + 0x2C0u, g_sprite_write_ptr);
}
void F_001B9EE8(lifted::Context&) {
    WriteF32(kMenuTextCursorXAddr, g_next_string_end_x);
    g_sprite_write_ptr += 0x80u;
    WriteU32(kMenuDmaStateAddr + 0x2C0u, g_sprite_write_ptr);
}

// ---- Test cases ----

void TestShopClosingSplitFooterDoesNotShiftCredits() {
    using ps2host::hud::Anchor;
    ResetMenuWinTable();

    // Shop left footer (win_id 0x12, resting full_x = 0..480, y = 204..212)
    // mid-close in F_001B5360: animated mid_x0 stretched < 16 and mid_x1
    // stretched > 560 (so animated full_x = -80..620 >= 576!), y collapsed to 208.
    WindowSpec shop_left_footer;
    shop_left_footer.win_id = 0x12u;
    shop_left_footer.struct_addr = 0x01900000u;
    shop_left_footer.base_mid_x0 = 16.0f;
    shop_left_footer.base_y0_448 = 408.0f;
    shop_left_footer.base_mid_x1 = 464.0f;
    shop_left_footer.base_y1_448 = 424.0f;
    shop_left_footer.cur_mid_x0 = -64.0f;
    shop_left_footer.cur_y0_448 = 416.0f;
    shop_left_footer.cur_mid_x1 = 604.0f;
    shop_left_footer.cur_y1_448 = 416.0f;
    InstallWindow(0, shop_left_footer);

    // Shop Credits box (win_id 0xAA, resting full_x = 456..640, y = 200..212),
    // still open at rest while transitioning Shop <-> Buy/Sell.
    WindowSpec credits_box;
    credits_box.win_id = 0xAAu;
    credits_box.struct_addr = 0x01900200u;
    credits_box.base_mid_x0 = 472.0f;
    credits_box.base_y0_448 = 400.0f;
    credits_box.base_mid_x1 = 624.0f;
    credits_box.base_y1_448 = 424.0f;
    credits_box.cur_mid_x0 = 472.0f;
    credits_box.cur_y0_448 = 400.0f;
    credits_box.cur_mid_x1 = 624.0f;
    credits_box.cur_y1_448 = 424.0f;
    InstallWindow(1, credits_box);

    // Credits box drawn via F_001B6ED8 while opening (animated Y overshoots above 188,
    // animated X starts narrow at center) must still classify as kAnchorCentre from
    // resting bounds rather than kBodyBox.
    WindowSpec opening_credits_box;
    opening_credits_box.win_id = 0xABu;
    opening_credits_box.struct_addr = 0x01900300u;
    opening_credits_box.base_mid_x0 = 472.0f;
    opening_credits_box.base_y0_448 = 400.0f;
    opening_credits_box.base_mid_x1 = 624.0f;
    opening_credits_box.base_y1_448 = 424.0f;
    opening_credits_box.cur_mid_x0 = 540.0f;
    opening_credits_box.cur_y0_448 = 320.0f;
    opening_credits_box.cur_mid_x1 = 556.0f;
    opening_credits_box.cur_y1_448 = 504.0f;
    InstallWindow(2, opening_credits_box);

    BeginFrame();
    DrawAc3D();
    const u32 win_left_from = DrawWindow(kAddrMenuWin3Slice, 0x12u);
    DrawWindow(kAddrMenuWin3Slice, 0xAAu);
    const u32 win_open_from = DrawWindow(kAddrMenuWinAlt, 0xABu);
    const u32 label_from = DrawString(476.0f, 532.0f);   // "CREDITS"
    const u32 num_from = DrawString(555.0f, 603.0f);     // "50000"
    const u32 unit_from = DrawString(604.0f, 612.0f);    // "c"
    KickVif();

    // Closing split left footer must stay kAnchorCentre (not flip to kExtendBar).
    auto win_pkt = MakeSpritePacket(16.0f, 208.0f, 604.0f, 208.0f);
    g_path2_filter(win_pkt.data(), u32(win_pkt.size()), win_left_from);
    CheckEq(SpriteX0(win_pkt), ExpectedX(16.0f, Anchor::kCentre), "closing split footer x0 stays kCentre");
    CheckEq(SpriteX1(win_pkt), ExpectedX(604.0f, Anchor::kCentre), "closing split footer x1 stays kCentre");

    // Opening Credits box must stay kAnchorCentre even on a 3D AC screen when cur_y0 < 188.
    auto open_pkt = MakeSpritePacket(524.0f, 160.0f, 572.0f, 252.0f);
    g_path2_filter(open_pkt.data(), u32(open_pkt.size()), win_open_from);
    CheckEq(SpriteX0(open_pkt), ExpectedX(524.0f, Anchor::kCentre), "opening Credits box stays kCentre");

    // Credits label, amount, and "c" must all stay kAnchorCentre (never jump to kLeft).
    auto label_pkt = MakeSpritePacket(476.0f, 202.5f, 484.0f, 210.5f);
    g_path2_filter(label_pkt.data(), u32(label_pkt.size()), label_from);
    CheckEq(SpriteX0(label_pkt), ExpectedX(476.0f, Anchor::kCentre), "CREDITS label stays kCentre during Shop transition");

    auto num_pkt = MakeSpritePacket(555.0f, 202.5f, 563.0f, 210.5f);
    g_path2_filter(num_pkt.data(), u32(num_pkt.size()), num_from);
    CheckEq(SpriteX0(num_pkt), ExpectedX(555.0f, Anchor::kCentre), "Credits number stays kCentre during Shop transition");

    auto unit_pkt = MakeSpritePacket(604.0f, 205.0f, 612.0f, 213.0f);
    g_path2_filter(unit_pkt.data(), u32(unit_pkt.size()), unit_from);
    CheckEq(SpriteX0(unit_pkt), ExpectedX(604.0f, Anchor::kCentre), "Credits 'c' unit stays kCentre during Shop transition");
}

void TestFullFooterOpensAndClosesAsExtendBar() {
    using ps2host::hud::Anchor;
    ResetMenuWinTable();

    // Genuine full-width bottom footer (resting full_x = 0..640, y = 204..212)
    // mid-open: animated mid_x = 200..440 and y0 overshooting above 188.
    WindowSpec full_footer;
    full_footer.win_id = 0x24u;
    full_footer.struct_addr = 0x01900400u;
    full_footer.base_mid_x0 = 16.0f;
    full_footer.base_y0_448 = 408.0f;
    full_footer.base_mid_x1 = 624.0f;
    full_footer.base_y1_448 = 424.0f;
    full_footer.cur_mid_x0 = 200.0f;
    full_footer.cur_y0_448 = 340.0f;
    full_footer.cur_mid_x1 = 440.0f;
    full_footer.cur_y1_448 = 492.0f;
    InstallWindow(0, full_footer);

    BeginFrame();
    const u32 bar_from = DrawWindow(kAddrMenuWin3Slice, 0x24u);
    const u32 desc_from = DrawString(24.0f, 260.0f);
    KickVif();

    // Left cap [184..200] anchors kLeft, right cap [440..456] anchors kRight,
    // and middle [200..440] bridges kLeft -> kRight using live +0xA0/+0xB0.
    auto left_cap = MakeSpritePacket(184.0f, 170.0f, 200.0f, 246.0f);
    g_path2_filter(left_cap.data(), u32(left_cap.size()), bar_from);
    CheckEq(SpriteX0(left_cap), ExpectedX(184.0f, Anchor::kLeft), "opening full footer left cap x0 -> kLeft");
    CheckEq(SpriteX1(left_cap), ExpectedX(200.0f, Anchor::kLeft), "opening full footer left cap x1 -> kLeft");

    auto mid_bar = MakeSpritePacket(200.0f, 170.0f, 440.0f, 246.0f);
    g_path2_filter(mid_bar.data(), u32(mid_bar.size()), bar_from);
    CheckEq(SpriteX0(mid_bar), ExpectedX(200.0f, Anchor::kLeft), "opening full footer mid x0 -> kLeft");
    CheckEq(SpriteX1(mid_bar), ExpectedX(440.0f, Anchor::kRight), "opening full footer mid x1 -> kRight");

    auto right_cap = MakeSpritePacket(440.0f, 170.0f, 456.0f, 246.0f);
    g_path2_filter(right_cap.data(), u32(right_cap.size()), bar_from);
    CheckEq(SpriteX0(right_cap), ExpectedX(440.0f, Anchor::kRight), "opening full footer right cap x0 -> kRight");
    CheckEq(SpriteX1(right_cap), ExpectedX(456.0f, Anchor::kRight), "opening full footer right cap x1 -> kRight");

    // Description text inside the opening full-width footer anchors kLeft.
    auto desc_pkt = MakeSpritePacket(24.0f, 204.0f, 32.0f, 212.0f);
    g_path2_filter(desc_pkt.data(), u32(desc_pkt.size()), desc_from);
    CheckEq(SpriteX0(desc_pkt), ExpectedX(24.0f, Anchor::kLeft), "full footer description text stays kLeft during open");
}

void TestClosingLeftBodyPanelDoesNotCreateModalRect() {
    using ps2host::hud::Anchor;
    ResetMenuWinTable();

    // Left body panel (resting full_x = 0..212, y = 28..160) mid-close on a 3D AC screen:
    // animated cur_mid_x1 stretches past 360 to 420.
    WindowSpec left_panel;
    left_panel.win_id = 0x10u;
    left_panel.struct_addr = 0x01900600u;
    left_panel.base_mid_x0 = 16.0f;
    left_panel.base_y0_448 = 56.0f;
    left_panel.base_mid_x1 = 196.0f;
    left_panel.base_y1_448 = 320.0f;
    left_panel.cur_mid_x0 = -120.0f;
    left_panel.cur_y0_448 = 180.0f;
    left_panel.cur_mid_x1 = 420.0f;
    left_panel.cur_y1_448 = 196.0f;
    InstallWindow(0, left_panel);

    BeginFrame();
    DrawAc3D();
    const u32 panel_from = DrawWindow(kAddrMenuWinBorder, 0x10u);
    const u32 left_text_from = DrawString(28.0f, 120.0f);
    KickVif();

    auto panel_pkt = MakeSpritePacket(16.0f, 90.0f, 420.0f, 98.0f);
    g_path2_filter(panel_pkt.data(), u32(panel_pkt.size()), panel_from);
    CheckEq(SpriteX0(panel_pkt), ExpectedX(16.0f, Anchor::kLeft), "closing left panel stays kLeft");

    auto text_pkt = MakeSpritePacket(28.0f, 90.0f, 36.0f, 98.0f);
    g_path2_filter(text_pkt.data(), u32(text_pkt.size()), left_text_from);
    CheckEq(SpriteX0(text_pkt), ExpectedX(28.0f, Anchor::kLeft), "left panel text stays kLeft during panel close");
}

void TestEditColorMenuPanelsAndSwatchesStayLeft() {
    using ps2host::hud::Anchor;
    const float saved_aspect = g_aspect;
    g_aspect = 21.0f / 9.0f;
    ResetMenuWinTable();

    // Edit Color Menu (F_001D5008):
    // - BASE COLOR header bar: full_x = 40..316, y448 = 276..292 (y224 = 138..146), caps = 16, 16.
    WindowSpec rgb_header;
    rgb_header.win_id = 0x1Bu;
    rgb_header.struct_addr = 0x01900800u;
    rgb_header.base_mid_x0 = 56.0f;
    rgb_header.base_y0_448 = 276.0f;
    rgb_header.base_mid_x1 = 300.0f;
    rgb_header.base_y1_448 = 292.0f;
    rgb_header.cur_mid_x0 = 56.0f;
    rgb_header.cur_y0_448 = 276.0f;
    rgb_header.cur_mid_x1 = 300.0f;
    rgb_header.cur_y1_448 = 292.0f;
    rgb_header.left_w = 16.0f;
    rgb_header.right_w = 16.0f;
    InstallWindow(0, rgb_header);

    // - RGB slider body panel: full_x = 40..316, y448 = 292..348 (y224 = 146..174), caps = 32, 52.
    WindowSpec rgb_body;
    rgb_body.win_id = 0x1Cu;
    rgb_body.struct_addr = 0x01900A00u;
    rgb_body.base_mid_x0 = 72.0f;
    rgb_body.base_y0_448 = 292.0f;
    rgb_body.base_mid_x1 = 264.0f;
    rgb_body.base_y1_448 = 348.0f;
    rgb_body.cur_mid_x0 = 72.0f;
    rgb_body.cur_y0_448 = 292.0f;
    rgb_body.cur_mid_x1 = 264.0f;
    rgb_body.cur_y1_448 = 348.0f;
    rgb_body.left_w = 32.0f;
    rgb_body.right_w = 52.0f;
    InstallWindow(1, rgb_body);

    // - 5th color swatch frame: full_x = 264..316, y448 = 352..392 (y224 = 176..196), caps = 16, 16.
    WindowSpec swatch4;
    swatch4.win_id = 0x21u;
    swatch4.struct_addr = 0x01900C00u;
    swatch4.base_mid_x0 = 280.0f;
    swatch4.base_y0_448 = 352.0f;
    swatch4.base_mid_x1 = 300.0f;
    swatch4.base_y1_448 = 392.0f;
    swatch4.cur_mid_x0 = 280.0f;
    swatch4.cur_y0_448 = 352.0f;
    swatch4.cur_mid_x1 = 300.0f;
    swatch4.cur_y1_448 = 392.0f;
    swatch4.left_w = 16.0f;
    swatch4.right_w = 16.0f;
    InstallWindow(2, swatch4);

    // - Right-column body panel starting at x=320 must still anchor kRight.
    WindowSpec right_panel;
    right_panel.win_id = 0x30u;
    right_panel.struct_addr = 0x01900E00u;
    right_panel.base_mid_x0 = 336.0f;
    right_panel.base_y0_448 = 112.0f;
    right_panel.base_mid_x1 = 608.0f;
    right_panel.base_y1_448 = 320.0f;
    right_panel.cur_mid_x0 = 336.0f;
    right_panel.cur_y0_448 = 112.0f;
    right_panel.cur_mid_x1 = 608.0f;
    right_panel.cur_y1_448 = 320.0f;
    right_panel.left_w = 16.0f;
    right_panel.right_w = 16.0f;
    InstallWindow(3, right_panel);

    BeginFrame();
    DrawAc3D();
    const u32 rgb_hdr_from = DrawWindow(kAddrMenuWin3Slice, 0x1Bu);
    const u32 rgb_body_from = DrawWindow(kAddrMenuWin3Slice, 0x1Cu);
    const u32 swatch4_from = DrawWindow(kAddrMenuWin3Slice, 0x21u);
    const u32 right_from = DrawWindow(kAddrMenuWin3Slice, 0x30u);
    const u32 rgb_num_from = DrawString(291.0f, 307.0f);  // e.g. "46" right-aligned at 307
    KickVif();

    auto hdr_pkt = MakeSpritePacket(40.0f, 138.0f, 316.0f, 146.0f);
    g_path2_filter(hdr_pkt.data(), u32(hdr_pkt.size()), rgb_hdr_from);
    CheckEq(SpriteX0(hdr_pkt), ExpectedX(40.0f, Anchor::kLeft), "Edit Color BASE COLOR header x0 -> kLeft");
    CheckEq(SpriteX1(hdr_pkt), ExpectedX(316.0f, Anchor::kLeft), "Edit Color BASE COLOR header x1 -> kLeft");

    auto body_pkt = MakeSpritePacket(40.0f, 146.0f, 316.0f, 174.0f);
    g_path2_filter(body_pkt.data(), u32(body_pkt.size()), rgb_body_from);
    CheckEq(SpriteX0(body_pkt), ExpectedX(40.0f, Anchor::kLeft), "Edit Color RGB body panel x0 -> kLeft");
    CheckEq(SpriteX1(body_pkt), ExpectedX(316.0f, Anchor::kLeft), "Edit Color RGB body panel x1 -> kLeft");

    auto sw4_pkt = MakeSpritePacket(264.0f, 176.0f, 316.0f, 196.0f);
    g_path2_filter(sw4_pkt.data(), u32(sw4_pkt.size()), swatch4_from);
    CheckEq(SpriteX0(sw4_pkt), ExpectedX(264.0f, Anchor::kLeft), "Edit Color 5th swatch box x0 -> kLeft");
    CheckEq(SpriteX1(sw4_pkt), ExpectedX(316.0f, Anchor::kLeft), "Edit Color 5th swatch box x1 -> kLeft");

    auto right_pkt = MakeSpritePacket(320.0f, 56.0f, 624.0f, 160.0f);
    g_path2_filter(right_pkt.data(), u32(right_pkt.size()), right_from);
    CheckEq(SpriteX0(right_pkt), ExpectedX(320.0f, Anchor::kRight), "Right body panel at x=320 stays kRight");

    auto num_pkt = MakeSpritePacket(291.0f, 150.0f, 307.0f, 158.0f);
    g_path2_filter(num_pkt.data(), u32(num_pkt.size()), rgb_num_from);
    CheckEq(SpriteX0(num_pkt), ExpectedX(291.0f, Anchor::kLeft), "Edit Color RGB readout stays kLeft");

    // Unspanned sprites (F_001D7690): swatch 0 & swatch 4 bottom-right corner
    // selection triangles (y224 = 190..196) and outer glows (y224 = 188..198,
    // swatch 4 glow reaches x = 320).
    const u32 unspanned = 0x01700000u;
    auto sw0_tri = MakeSpritePacket(80.0f, 190.0f, 92.0f, 196.0f);
    g_path2_filter(sw0_tri.data(), u32(sw0_tri.size()), unspanned);
    CheckEq(SpriteX0(sw0_tri), ExpectedX(80.0f, Anchor::kLeft), "Swatch 0 bottom-right triangle -> kLeft");

    auto sw0_glow = MakeSpritePacket(76.0f, 188.0f, 96.0f, 198.0f);
    g_path2_filter(sw0_glow.data(), u32(sw0_glow.size()), unspanned);
    CheckEq(SpriteX0(sw0_glow), ExpectedX(76.0f, Anchor::kLeft), "Swatch 0 bottom-right triangle glow -> kLeft");

    auto sw4_tri = MakeSpritePacket(304.0f, 190.0f, 316.0f, 196.0f);
    g_path2_filter(sw4_tri.data(), u32(sw4_tri.size()), unspanned);
    CheckEq(SpriteX0(sw4_tri), ExpectedX(304.0f, Anchor::kLeft), "Swatch 4 bottom-right triangle -> kLeft");

    auto sw4_glow = MakeSpritePacket(300.0f, 188.0f, 320.0f, 198.0f);
    g_path2_filter(sw4_glow.data(), u32(sw4_glow.size()), unspanned);
    CheckEq(SpriteX0(sw4_glow), ExpectedX(300.0f, Anchor::kLeft), "Swatch 4 bottom-right triangle glow -> kLeft");
    CheckEq(SpriteX1(sw4_glow), ExpectedX(320.0f, Anchor::kLeft), "Swatch 4 bottom-right triangle glow x1 -> kLeft");

    g_aspect = saved_aspect;
}

void TestAssemblyWarningTilesStayTogether() {
    using ps2host::hud::Anchor;
    struct Tile {
        u32 slot;
        float x0, x1;
        Anchor want;
    };
    // The last two are a left-column arrow and an arrow right of centre.
    const Tile tiles[] = {{0x12u, 308.0f, 564.0f, Anchor::kCentre},
                          {0x13u, 564.0f, 616.0f, Anchor::kCentre},
                          {0x14u, 284.0f, 300.0f, Anchor::kLeft},
                          {0x15u, 484.0f, 500.0f, Anchor::kRight}};
    BeginFrame();
    DrawAc3D();
    u32 from[4] = {};
    for (u32 i = 0; i < 4u; ++i) {
        const u32 obj = 0x01901000u + i * 0x80u;
        WriteU32(kMenuTileTableAddr + (i + 1u) * 4u, obj);  // entry 0 stays empty
        WriteF32(obj + 0x10u, tiles[i].x0);
        WriteU32(obj + 0x64u, tiles[i].slot);
        from[i] = DrawWindow(kAddrMenuTileDraw, tiles[i].slot);
    }
    KickVif();
    for (u32 i = 0; i < 4u; ++i) {
        auto pkt = MakeSpritePacket(tiles[i].x0, 57.0f, tiles[i].x1, 73.0f);
        g_path2_filter(pkt.data(), u32(pkt.size()), from[i]);
        CheckEq(SpriteX0(pkt), ExpectedX(tiles[i].x0, tiles[i].want), "Assembly tile x0");
        CheckEq(SpriteX1(pkt), ExpectedX(tiles[i].x1, tiles[i].want), "Assembly tile x1");
    }
}

void TestArenaRankDigitsTrimPlusOneBleedWidth() {
    // Populate AC2's original Arena rank {u, v, w, h} tables in guest RAM.
    for (u32 i = 0; i < 10u; ++i) {
        g_mem.Write(kArenaRankSingleTable + i * 4u + 2u, 21u, 1);
        g_mem.Write(kArenaRankDoubleTable + i * 4u + 2u, 17u, 1);
    }

    // Single-digit ranks (0..9): w patched 21 -> 20 during F_00257710 and restored.
    for (u32 rank = 0; rank < 10u; ++rank) {
        lifted::Context c{};
        c.r[4] = rank;
        g_observed_arena_w0 = 0;
        CallOverride(kAddrArenaRankDraw, c);
        CheckEq(g_observed_arena_w0, 20, "single-digit Arena rank sees w=20 during draw");
        CheckEq(int(g_mem.Read(kArenaRankSingleTable + rank * 4u + 2u, 1)), 21,
                "single-digit Arena rank restores w=21 after draw");
    }

    // Double-digit rank with distinct digits (e.g. 43): both digits see w=16 and restore to 17.
    {
        lifted::Context c{};
        c.r[4] = 43u;
        g_observed_arena_w0 = g_observed_arena_w1 = 0;
        CallOverride(kAddrArenaRankDraw, c);
        CheckEq(g_observed_arena_w0, 16, "double-digit Arena rank tens digit sees w=16");
        CheckEq(g_observed_arena_w1, 16, "double-digit Arena rank ones digit sees w=16");
        CheckEq(int(g_mem.Read(kArenaRankDoubleTable + 4u * 4u + 2u, 1)), 17, "tens digit restores w=17");
        CheckEq(int(g_mem.Read(kArenaRankDoubleTable + 3u * 4u + 2u, 1)), 17, "ones digit restores w=17");
    }

    // Double-digit rank with repeated digits (e.g. 33): patched once, sees w=16, restores to 17.
    {
        lifted::Context c{};
        c.r[4] = 33u;
        g_observed_arena_w0 = g_observed_arena_w1 = 0;
        CallOverride(kAddrArenaRankDraw, c);
        CheckEq(g_observed_arena_w0, 16, "repeated-digit Arena rank tens digit sees w=16");
        CheckEq(g_observed_arena_w1, 16, "repeated-digit Arena rank ones digit sees w=16");
        CheckEq(int(g_mem.Read(kArenaRankDoubleTable + 3u * 4u + 2u, 1)), 17, "repeated digit restores w=17");
    }

    // Unexpected width byte or out-of-range rank must be left untouched.
    {
        g_mem.Write(kArenaRankSingleTable + 5u * 4u + 2u, 19u, 1);
        lifted::Context c{};
        c.r[4] = 5u;
        CallOverride(kAddrArenaRankDraw, c);
        CheckEq(g_observed_arena_w0, 19, "unexpected w byte is not modified");
        CheckEq(int(g_mem.Read(kArenaRankSingleTable + 5u * 4u + 2u, 1)), 19, "unexpected w byte stays 19");
        g_mem.Write(kArenaRankSingleTable + 5u * 4u + 2u, 21u, 1);
    }
    {
        lifted::Context c{};
        c.r[4] = u64(-1);
        CallOverride(kAddrArenaRankDraw, c);
        c.r[4] = 100u;
        CallOverride(kAddrArenaRankDraw, c);
        CheckEq(int(g_mem.Read(kArenaRankSingleTable + 2u, 1)), 21, "out-of-range rank leaves single table intact");
        CheckEq(int(g_mem.Read(kArenaRankDoubleTable + 2u, 1)), 17, "out-of-range rank leaves double table intact");
    }
}

int main() {
    g_settings["menu_layout"] = "extended";
    g_settings["hud_layout"] = "corners";
    ac2::RegisterWidescreenOverrides();

    TestShopClosingSplitFooterDoesNotShiftCredits();
    TestFullFooterOpensAndClosesAsExtendBar();
    TestClosingLeftBodyPanelDoesNotCreateModalRect();
    TestEditColorMenuPanelsAndSwatchesStayLeft();
    TestAssemblyWarningTilesStayTogether();
    TestArenaRankDigitsTrimPlusOneBleedWidth();

    if (g_failures != 0) {
        std::fprintf(stderr, "test_widescreen: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("PASS: test_widescreen\n");
    return 0;
}
