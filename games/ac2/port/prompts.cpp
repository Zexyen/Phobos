/*
 * Armored Core 2: Dynamic platform button prompts (PlayStation, Xbox,
 * Nintendo Switch, and live-rebindable Keyboard keycaps).
 *
 * AC2 renders menu button prompts across all menus (Difficulty, Pilot Name,
 * Garage, Assembly, Shop, Optional Parts, Paint, Emblem Editor, Depository,
 * Mail, Arena, Mission Briefing, System, Option, Key Assign, Save/Load, VS)
 * from a single 64x64 PSMT4 sprite atlas:
 *   54d45c3933f86c95-3501a0753e54416f-00001994
 *
 * Layout (4x4 grid of 16x16 texel cells):
 *   Row 0 (y= 0..16): [0] Cross, [1] Circle, [2] Triangle, [3] Square
 *   Row 1 (y=16..32): [0] L1,    [1] L2,     [2] R1,       [3] R2
 *   Row 2 (y=32..48): [0] Up,    [1] Down,   [2] Left,     [3] Right
 *   Row 3 (y=48..64): palette swatch (not sampled by UI)
 *
 * Separately, the Key Assign screen (F_00262520) reads 14 button-label string
 * pointers from 0x00428138..0x0042816C pointing to 8-byte string slots at
 * 0x00441080 down to 0x00441018, drawn using menu font e2c555095d413d0 where
 * 'a'..'d' are arrows (up/down/left/right) and 'e'..'h' are PS face icons
 * (circle/cross/triangle/square), alongside uppercase A-Z and digits 0-9.
 */

#include "prompts.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "ps2host/bindings.h"
#include "ps2host/memory.h"
#include "ps2host/platform.h"
#include "ps2host/prompt_art.h"
#include "ps2host/run.h"
#include "ps2host/settings.h"
#include "ps2host/texture_pack.h"

namespace ac2 {
namespace {

namespace art = ps2host::prompt_art;

constexpr int kAtlasSize = 64;
constexpr int kAtlasScale = 8;  // 512x512 RGBA8 with mipmaps

// AC2 Key Assign pointer table & 14 8-byte label slots in guest RAM.
constexpr u32 kKeyAssignPtrTable = 0x00428138u;
constexpr u32 kKeyAssignSlotAddrs[14] = {
    0x00441080u,  // [ 0] Up
    0x00441078u,  // [ 1] Down
    0x00441070u,  // [ 2] Left
    0x00441068u,  // [ 3] Right
    0x00441060u,  // [ 4] L1
    0x00441058u,  // [ 5] R1
    0x00441050u,  // [ 6] L2
    0x00441048u,  // [ 7] R2
    0x00441040u,  // [ 8] Circle
    0x00441038u,  // [ 9] Cross
    0x00441030u,  // [10] Triangle
    0x00441028u,  // [11] Square
    0x00441020u,  // [12] L3
    0x00441018u,  // [13] R3
};

// Palette tailored to Armored Core 2's dark sci-fi metallic UI header bars.
constexpr art::Colour kDiscRimXbox{126, 132, 140};
constexpr art::Colour kDiscFaceDark{36, 40, 46};
constexpr art::Colour kDiscRimSwitch{194, 200, 210};
constexpr art::Colour kDiscFaceSwitch{40, 44, 52};

constexpr art::Colour kXboxGreen{92, 224, 96};
constexpr art::Colour kXboxRed{248, 92, 92};
constexpr art::Colour kXboxYellow{248, 214, 72};
constexpr art::Colour kXboxBlue{88, 170, 255};

constexpr art::Colour kSwitchText{250, 252, 255};

constexpr art::Colour kBadgeRim{168, 176, 186};
constexpr art::Colour kBadgeFace{44, 48, 56};
constexpr art::Colour kTriggerRim{184, 192, 204};
constexpr art::Colour kTriggerFace{36, 40, 48};
constexpr art::Colour kBadgeText{246, 248, 252};

constexpr art::Colour kKeyOuter{168, 176, 188};
constexpr art::Colour kKeyLip{92, 98, 110};
constexpr art::Colour kKeyFaceDark{38, 42, 50};
constexpr art::Colour kKeyLegend{250, 252, 255};

constexpr art::Colour kArrowOuter{160, 166, 174};
constexpr art::Colour kArrowInner{72, 76, 84};

// Runtime state tracking active input device & cached prompt images.
bool g_initialized = false;
PromptStyle g_applied_style = PromptStyle::kPlayStation;
ps2host::bindings::Table g_applied_menu_keys{};
bool g_applied_has_keys = false;

bool g_has_active_controller_style = false;
PromptStyle g_active_controller_style = PromptStyle::kXbox;
ps2host::InputDevice g_override_device = ps2host::InputDevice::kNone;
u64 g_override_device_frame = 0;

std::shared_ptr<const ps2host::texture_pack::Image> g_xbox_image;
std::shared_ptr<const ps2host::texture_pack::Image> g_switch_image;
std::shared_ptr<const ps2host::texture_pack::Image> g_keyboard_image;
ps2host::bindings::Table g_keyboard_image_keys{};
bool g_keyboard_image_valid = false;

bool g_force_refresh = false;

std::string ToLowerAscii(const std::string& s) {
    std::string out = s;
    for (char& ch : out) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

bool ContainsAny(const std::string& haystack, std::initializer_list<const char*> needles) {
    for (const char* n : needles) {
        if (haystack.find(n) != std::string::npos) return true;
    }
    return false;
}

bool TableUsesKey(const ps2host::bindings::Table& table, int vk) {
    for (int i = 0; i < ps2host::bindings::kInputs; ++i) {
        if (table.physical[i] == vk) return true;
    }
    return false;
}

art::Box CellBox(int col, int row, float pad = 0.0f) {
    const float x0 = float(col * 16) + pad;
    const float y0 = float(row * 16) + pad;
    return {x0, y0, x0 + 16.0f - 2.0f * pad, y0 + 16.0f - 2.0f * pad};
}

void DrawCircleDisc(art::Canvas& c, const art::Box& cell, art::Colour rim, art::Colour face) {
    const float cx = cell.Cx();
    const float cy = cell.Cy();
    const float r = std::min(cell.W(), cell.H()) * 0.5f;
    c.Shape(cell.x0, cell.y0, cell.x1, cell.y1, rim,
            [&](float x, float y) { return std::hypot(x - cx, y - cy) - r; });
    const float inner = std::max(1.0f, r - 0.85f);
    c.Shape(cell.x0, cell.y0, cell.x1, cell.y1, face,
            [&](float x, float y) { return std::hypot(x - cx, y - cy) - inner; });
}

void DrawShoulderBadge(art::Canvas& c, const art::Box& cell, const char* label, bool trigger) {
    const float x0 = cell.x0 + (trigger ? 0.3f : 0.05f);
    const float x1 = cell.x1 - (trigger ? 0.3f : 0.05f);
    const float y0 = cell.y0 + (trigger ? 0.25f : 1.3f);
    const float y1 = cell.y1 - (trigger ? 0.25f : 1.3f);
    const float rad = trigger ? 2.3f : 2.6f;
    const art::Colour rim = trigger ? kTriggerRim : kBadgeRim;
    const art::Colour face = trigger ? kTriggerFace : kBadgeFace;
    c.RoundedBox(x0, y0, x1, y1, rad, rim);
    c.RoundedBox(x0 + 0.78f, y0 + 0.78f, x1 - 0.78f, y1 - 0.78f, std::max(0.7f, rad - 0.75f), face);
    art::Text(c, label, x0 + 1.15f, y0 + 1.15f, x1 - 1.15f, y1 - 1.15f, kBadgeText, 0.74f, 0.88f);
}

void DrawDirectionIcon(art::Canvas& c, const art::Box& cell, int way) {
    // Draw a crisp metallic directional arrow matching AC2's row-2 indicators.
    const art::Box outer = cell.Square(0.92f);
    const art::Box inner = cell.Square(0.68f);
    art::ArrowMark(c, outer, way, kArrowOuter);
    art::ArrowMark(c, inner, way, kArrowInner);
}

void DrawKeycapCell(art::Canvas& c, const art::Box& cell, int vk, int fallback_slot,
                    const ps2host::bindings::Table& menu_keys) {
    const float x0 = cell.x0 + 0.1f;
    const float y0 = cell.y0 + 0.1f;
    const float x1 = cell.x1 - 0.1f;
    const float y1 = cell.y1 - 0.1f;

    // 3D beveled keycap: bright top/side rim, slightly darker bottom lip, dark face.
    c.RoundedBox(x0, y0, x1, y1, 2.2f, kKeyLip);
    c.RoundedBox(x0, y0, x1, y1 - 0.85f, 2.0f, kKeyOuter);
    c.RoundedBox(x0 + 0.78f, y0 + 0.72f, x1 - 0.78f, y1 - 1.62f, 1.25f, kKeyFaceDark);

    const art::Box legend{x0 + 1.3f, y0 + 1.2f, x1 - 1.3f, y1 - 2.05f};
    const float stroke = 1.05f;

    if (vk == 0) {
        // Fallback labels matching MapNativeKeyboardMenu conveniences.
        if (fallback_slot == ps2host::bindings::kCircle) {
            art::Text(c, "ESC", legend.x0, legend.y0, legend.x1, legend.y1, kKeyLegend, 0.68f, 0.95f);
            return;
        }
        if (fallback_slot == ps2host::bindings::kCross && !TableUsesKey(menu_keys, VK_SPACE)) {
            art::SpaceMark(c, legend, kKeyLegend, stroke);
            return;
        }
        art::Text(c, "-", legend.x0, legend.y0, legend.x1, legend.y1, kKeyLegend, 0.7f, stroke);
        return;
    }

    if (vk == VK_BACK) {
        // BackspaceMark draws 1.19x of min(W, H) wide; inset so it stays inside the keycap face.
        const art::Box inset{legend.x0 + 1.2f, legend.y0 + 1.0f, legend.x1 - 1.2f, legend.y1 - 1.0f};
        art::BackspaceMark(c, inset, kKeyLegend, stroke);
        return;
    }
    if (vk == VK_ESCAPE) {
        art::Text(c, "ESC", legend.x0, legend.y0, legend.x1, legend.y1, kKeyLegend, 0.68f, 0.95f);
        return;
    }
    if (vk == VK_TAB) {
        art::Text(c, "TAB", legend.x0, legend.y0, legend.x1, legend.y1, kKeyLegend, 0.68f, 0.95f);
        return;
    }

    art::KeyCap(c, legend, vk, art::Tint::kKey, stroke);
}

void DrawPlayStationAtlas(art::Canvas& c) {
    // Row 0: Cross, Circle, Triangle, Square.
    struct Face {
        int col;
        int button;
    };
    const Face faces[4] = {
        {0, art::kCross},
        {1, art::kCircle},
        {2, art::kTriangle},
        {3, art::kSquare},
    };
    for (const Face& f : faces) {
        const art::Box cell = CellBox(f.col, 0, 0.75f);
        DrawCircleDisc(c, cell, kDiscRimXbox, kDiscFaceDark);
        const art::Box inner{cell.x0 + 2.5f, cell.y0 + 2.5f, cell.x1 - 2.5f, cell.y1 - 2.5f};
        art::Button(c, inner, f.button, ps2host::bindings::Style::kPlayStation, art::Tint::kOwn, 1.3f);
    }
    DrawShoulderBadge(c, CellBox(0, 1, 0.75f), "L1", false);
    DrawShoulderBadge(c, CellBox(1, 1, 0.75f), "L2", true);
    DrawShoulderBadge(c, CellBox(2, 1, 0.75f), "R1", false);
    DrawShoulderBadge(c, CellBox(3, 1, 0.75f), "R2", true);
    DrawDirectionIcon(c, CellBox(0, 2, 0.75f), 0);
    DrawDirectionIcon(c, CellBox(1, 2, 0.75f), 2);
    DrawDirectionIcon(c, CellBox(2, 2, 0.75f), 3);
    DrawDirectionIcon(c, CellBox(3, 2, 0.75f), 1);
}

void DrawXboxAtlas(art::Canvas& c) {
    // Row 0: PS2 Cross->A, Circle->B, Triangle->Y, Square->X.
    struct Face {
        int col;
        const char* label;
        art::Colour colour;
    };
    const Face faces[4] = {
        {0, "A", kXboxGreen},
        {1, "B", kXboxRed},
        {2, "Y", kXboxYellow},
        {3, "X", kXboxBlue},
    };
    for (const Face& f : faces) {
        const art::Box cell = CellBox(f.col, 0, 0.75f);
        DrawCircleDisc(c, cell, kDiscRimXbox, kDiscFaceDark);
        const art::Box inner{cell.x0 + 2.0f, cell.y0 + 2.1f, cell.x1 - 2.0f, cell.y1 - 1.9f};
        art::Text(c, f.label, inner.x0, inner.y0, inner.x1, inner.y1, f.colour, 0.82f, 1.12f);
    }
    // Row 1: L1->LB, L2->LT, R1->RB, R2->RT.
    DrawShoulderBadge(c, CellBox(0, 1, 0.75f), "LB", false);
    DrawShoulderBadge(c, CellBox(1, 1, 0.75f), "LT", true);
    DrawShoulderBadge(c, CellBox(2, 1, 0.75f), "RB", false);
    DrawShoulderBadge(c, CellBox(3, 1, 0.75f), "RT", true);
    // Row 2: D-pad Up, Down, Left, Right.
    DrawDirectionIcon(c, CellBox(0, 2, 0.75f), 0);
    DrawDirectionIcon(c, CellBox(1, 2, 0.75f), 2);
    DrawDirectionIcon(c, CellBox(2, 2, 0.75f), 3);
    DrawDirectionIcon(c, CellBox(3, 2, 0.75f), 1);
}

void DrawSwitchAtlas(art::Canvas& c) {
    // Row 0: SDL positional mapping -> South (Cross)=B, East (Circle)=A,
    // North (Triangle)=X, West (Square)=Y.
    struct Face {
        int col;
        const char* label;
    };
    const Face faces[4] = {
        {0, "B"},
        {1, "A"},
        {2, "X"},
        {3, "Y"},
    };
    for (const Face& f : faces) {
        const art::Box cell = CellBox(f.col, 0, 0.75f);
        DrawCircleDisc(c, cell, kDiscRimSwitch, kDiscFaceSwitch);
        const art::Box inner{cell.x0 + 2.0f, cell.y0 + 2.1f, cell.x1 - 2.0f, cell.y1 - 1.9f};
        art::Text(c, f.label, inner.x0, inner.y0, inner.x1, inner.y1, kSwitchText, 0.82f, 1.12f);
    }
    // Row 1: L1->L, L2->ZL, R1->R, R2->ZR.
    DrawShoulderBadge(c, CellBox(0, 1, 0.75f), "L", false);
    DrawShoulderBadge(c, CellBox(1, 1, 0.75f), "ZL", true);
    DrawShoulderBadge(c, CellBox(2, 1, 0.75f), "R", false);
    DrawShoulderBadge(c, CellBox(3, 1, 0.75f), "ZR", true);
    // Row 2: D-pad Up, Down, Left, Right.
    DrawDirectionIcon(c, CellBox(0, 2, 0.75f), 0);
    DrawDirectionIcon(c, CellBox(1, 2, 0.75f), 2);
    DrawDirectionIcon(c, CellBox(2, 2, 0.75f), 3);
    DrawDirectionIcon(c, CellBox(3, 2, 0.75f), 1);
}

void DrawKeyboardAtlas(art::Canvas& c, const ps2host::bindings::Table& menu_keys) {
    using namespace ps2host::bindings;
    struct CellSlot {
        int col, row, input;
    };
    const CellSlot slots[12] = {
        {0, 0, kCross},    {1, 0, kCircle}, {2, 0, kTriangle}, {3, 0, kSquare},
        {0, 1, kL1},       {1, 1, kL2},     {2, 1, kR1},       {3, 1, kR2},
        {0, 2, kUp},       {1, 2, kDown},   {2, 2, kLeft},     {3, 2, kRight},
    };
    for (const CellSlot& s : slots) {
        const art::Box cell = CellBox(s.col, s.row, 0.75f);
        DrawKeycapCell(c, cell, menu_keys.physical[s.input], s.input, menu_keys);
    }
}

PromptMode CurrentPromptMode() {
    return ParsePromptMode(ps2host::Setting("button_prompts", "auto"));
}

/* Scans currently connected controllers to detect a specific device's platform,
   preferring any controller that has active input right now (so switching
   between an Xbox pad and a Nintendo Switch pad works immediately). */
bool QueryConnectedControllerStyle(PromptStyle* out_style) {
    const std::vector<ps2host::HostDevice> controllers = ps2host::WindowControllers();
    if (controllers.empty()) return false;

    for (const ps2host::HostDevice& dev : controllers) {
        ps2host::HostPadState st{};
        if (!ps2host::WindowControllerPad(dev.id, &st)) continue;
        bool active = st.buttons != 0 || st.l2 > 64 || st.r2 > 64;
        for (int i = 0; i < 4 && !active; ++i) {
            if (std::abs(int(st.sticks[i]) - 0x80) > 0x30) active = true;
        }
        if (active) {
            *out_style = DetectControllerStyle(dev.family, dev.name);
            return true;
        }
    }

    *out_style = DetectControllerStyle(controllers.front().family, controllers.front().name);
    return true;
}

bool IsSupportedKeyAssignChar(char ch) {
    // Exact 47-entry glyph table at 0x00427210 (F_00249698 loops infinitely on
    // any character not in this set) plus space ' '.
    return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'h') || ch == '/' ||
           ch == '%' || ch == '-' || ch == ' ';
}

void WriteKeyAssignLabelsToGuest(PromptStyle style, const ps2host::bindings::Table& menu_keys) {
    ps2host::Memory& mem = ps2host::GuestMemory();
    // Guard: ensure the executable's Key Assign pointer table is loaded in RAM.
    if (u32(mem.Read(kKeyAssignPtrTable, 4)) != kKeyAssignSlotAddrs[0]) return;

    const std::vector<std::string> labels = BuildKeyAssignLabels(style, menu_keys);
    if (labels.size() != 14) return;

    for (std::size_t i = 0; i < 14; ++i) {
        const u32 addr = kKeyAssignSlotAddrs[i];
        const std::string& label = labels[i];
        const std::size_t len = std::min<std::size_t>(label.size(), 7);
        for (std::size_t b = 0; b < 8; ++b) {
            u8 ch = 0u;
            if (b < len) {
                const char c = label[b];
                ch = static_cast<u8>(IsSupportedKeyAssignChar(c) ? c : '-');
            }
            mem.Write(addr + u32(b), ch, 1);
        }
    }
}

void ApplyPromptStyle(PromptStyle style, const ps2host::bindings::Table& menu_keys) {
    using namespace ps2host::texture_pack;

    if (style == PromptStyle::kPlayStation) {
        // Restore authentic original PS2 button art (and allow user texture packs).
        SetOverride(kButtonAtlasTextureName, std::shared_ptr<const Image>{});
    } else if (style == PromptStyle::kXbox) {
        if (!g_xbox_image) {
            g_xbox_image = MakeImage(RenderButtonAtlasPixels(PromptStyle::kXbox, menu_keys, kAtlasScale),
                                     kAtlasSize * kAtlasScale, kAtlasSize * kAtlasScale);
        }
        SetOverride(kButtonAtlasTextureName, g_xbox_image);
    } else if (style == PromptStyle::kSwitch) {
        if (!g_switch_image) {
            g_switch_image = MakeImage(RenderButtonAtlasPixels(PromptStyle::kSwitch, menu_keys, kAtlasScale),
                                       kAtlasSize * kAtlasScale, kAtlasSize * kAtlasScale);
        }
        SetOverride(kButtonAtlasTextureName, g_switch_image);
    } else {
        if (!g_keyboard_image_valid || !ps2host::bindings::Same(g_keyboard_image_keys, menu_keys)) {
            g_keyboard_image = MakeImage(RenderButtonAtlasPixels(PromptStyle::kKeyboard, menu_keys, kAtlasScale),
                                         kAtlasSize * kAtlasScale, kAtlasSize * kAtlasScale);
            g_keyboard_image_keys = menu_keys;
            g_keyboard_image_valid = true;
        }
        SetOverride(kButtonAtlasTextureName, g_keyboard_image);
    }

    WriteKeyAssignLabelsToGuest(style, menu_keys);

    g_applied_style = style;
    g_applied_menu_keys = menu_keys;
    g_applied_has_keys = true;
    g_initialized = true;
}

}  // namespace

PromptMode ParsePromptMode(const std::string& value) {
    const std::string lower = ToLowerAscii(value);
    if (lower == "playstation" || lower == "ps" || lower == "ps2" || lower == "dualshock") {
        return PromptMode::kPlayStation;
    }
    if (lower == "xbox") return PromptMode::kXbox;
    if (lower == "switch" || lower == "nintendo") return PromptMode::kSwitch;
    if (lower == "keyboard" || lower == "kb" || lower == "kbm") return PromptMode::kKeyboard;
    return PromptMode::kAuto;
}

const char* PromptModeSettingValue(PromptMode mode) {
    switch (mode) {
        case PromptMode::kPlayStation: return "playstation";
        case PromptMode::kXbox: return "xbox";
        case PromptMode::kSwitch: return "switch";
        case PromptMode::kKeyboard: return "keyboard";
        default: return "auto";
    }
}

PromptStyle DetectControllerStyle(ps2host::ControllerFamily family, const std::string& name) {
    if (family == ps2host::ControllerFamily::kPlayStation) return PromptStyle::kPlayStation;
    if (family == ps2host::ControllerFamily::kXbox) return PromptStyle::kXbox;

    const std::string lower = ToLowerAscii(name);
    if (ContainsAny(lower, {"nintendo", "switch", "joy-con", "joycon", "pro controller", "ns pro", "pokken",
                            "gamecube", "wii"})) {
        return PromptStyle::kSwitch;
    }
    if (ContainsAny(lower, {"playstation", "dualshock", "dualsense", "sony", "ps1", "ps2", "ps3", "ps4", "ps5"})) {
        return PromptStyle::kPlayStation;
    }
    if (ContainsAny(lower, {"xbox", "x-box", "xinput", "microsoft"})) {
        return PromptStyle::kXbox;
    }
    return PromptStyle::kXbox;
}

PromptStyle ResolvePromptStyle(PromptMode mode, ps2host::InputDevice last_device, bool has_controller,
                               PromptStyle controller_style, bool window_open) {
    switch (mode) {
        case PromptMode::kPlayStation: return PromptStyle::kPlayStation;
        case PromptMode::kXbox: return PromptStyle::kXbox;
        case PromptMode::kSwitch: return PromptStyle::kSwitch;
        case PromptMode::kKeyboard: return PromptStyle::kKeyboard;
        case PromptMode::kAuto: break;
    }

    if (last_device == ps2host::InputDevice::kKeyboard) return PromptStyle::kKeyboard;
    if (last_device == ps2host::InputDevice::kController) {
        return has_controller ? controller_style : PromptStyle::kXbox;
    }

    // Before the first human input (InputDevice::kNone):
    if (has_controller) return controller_style;
    if (window_open) return PromptStyle::kKeyboard;
    return PromptStyle::kPlayStation;
}

std::vector<std::uint32_t> RenderButtonAtlasPixels(PromptStyle style, const ps2host::bindings::Table& menu_keys,
                                                   int scale) {
    art::Canvas canvas(kAtlasSize, kAtlasSize, std::max(1, scale));
    switch (style) {
        case PromptStyle::kPlayStation: DrawPlayStationAtlas(canvas); break;
        case PromptStyle::kXbox: DrawXboxAtlas(canvas); break;
        case PromptStyle::kSwitch: DrawSwitchAtlas(canvas); break;
        case PromptStyle::kKeyboard: DrawKeyboardAtlas(canvas, menu_keys); break;
    }
    return canvas.Pixels();
}

std::string FormatKeyAssignKeyLabel(int vk) {
    if (vk == 0) return "-";
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, char(vk));
    if (vk >= VK_F1 && vk <= VK_F12) return "F" + std::to_string(vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return "N" + std::to_string(vk - VK_NUMPAD0);

    switch (vk) {
        // AC2's Key Assign font uses 'a'..'d' for Up/Down/Left/Right arrows.
        case VK_UP: return "a";
        case VK_DOWN: return "b";
        case VK_LEFT: return "c";
        case VK_RIGHT: return "d";
        case VK_SPACE: return "SPC";
        case VK_RETURN: return "ENT";
        case VK_BACK: return "BS";
        case VK_ESCAPE: return "ESC";
        case VK_TAB: return "TAB";
        case VK_LSHIFT:
        case VK_RSHIFT: return "SHF";
        case VK_LCONTROL:
        case VK_RCONTROL: return "CTL";
        case VK_LMENU:
        case VK_RMENU: return "ALT";
        case VK_CAPITAL: return "CAP";
        case VK_INSERT: return "INS";
        case VK_DELETE: return "DEL";
        case VK_HOME: return "HOM";
        case VK_END: return "END";
        case VK_PRIOR: return "PGU";
        case VK_NEXT: return "PGD";
        case VK_ADD:
        case VK_OEM_PLUS: return "PLS";
        case VK_SUBTRACT:
        case VK_OEM_MINUS: return "-";
        case VK_MULTIPLY: return "MUL";
        case VK_DIVIDE:
        case VK_OEM_2: return "/";
        case VK_DECIMAL:
        case VK_OEM_PERIOD: return "DOT";
        case VK_OEM_COMMA: return "COM";
        case VK_OEM_1: return "SEM";
        case VK_OEM_3: return "GRV";
        case VK_OEM_4: return "LBR";
        case VK_OEM_5: return "BSL";
        case VK_OEM_6: return "RBR";
        case VK_OEM_7: return "QOT";
        default: return "-";
    }
}

std::vector<std::string> BuildKeyAssignLabels(PromptStyle style, const ps2host::bindings::Table& menu_keys) {
    using namespace ps2host::bindings;
    switch (style) {
        case PromptStyle::kPlayStation:
            return {"a", "b", "c", "d", "L1", "R1", "L2", "R2", "e", "f", "g", "h", "L3", "R3"};
        case PromptStyle::kXbox:
            return {"a", "b", "c", "d", "LB", "RB", "LT", "RT", "B", "A", "Y", "X", "LS", "RS"};
        case PromptStyle::kSwitch:
            return {"a", "b", "c", "d", "L", "R", "ZL", "ZR", "A", "B", "X", "Y", "LS", "RS"};
        case PromptStyle::kKeyboard: {
            const int order[14] = {kUp,     kDown,  kLeft,     kRight, kL1, kR1, kL2,
                                   kR2,     kCircle, kCross,   kTriangle, kSquare, kL3, kR3};
            std::vector<std::string> out;
            out.reserve(14);
            for (int input : order) {
                int vk = menu_keys.physical[input];
                if (vk == 0 && input == kCircle) vk = VK_ESCAPE;
                else if (vk == 0 && input == kCross && !TableUsesKey(menu_keys, VK_SPACE)) vk = VK_SPACE;
                out.push_back(FormatKeyAssignKeyLabel(vk));
            }
            return out;
        }
    }
    return {"a", "b", "c", "d", "L1", "R1", "L2", "R2", "e", "f", "g", "h", "L3", "R3"};
}

void NotifyKeyboardMouseActivity() {
    g_override_device = ps2host::InputDevice::kKeyboard;
    g_override_device_frame = ps2host::FrameNumber();
}

void NotifyControllerActivity(const ps2host::HostPadState& pad) {
    bool active = pad.buttons != 0 || pad.l2 > 64 || pad.r2 > 64;
    for (int i = 0; i < 4 && !active; ++i) {
        if (std::abs(int(pad.sticks[i]) - 0x80) > 0x30) active = true;
    }
    if (!active) return;

    PromptStyle detected = PromptStyle::kXbox;
    if (QueryConnectedControllerStyle(&detected)) {
        g_active_controller_style = detected;
        g_has_active_controller_style = true;
    } else {
        g_active_controller_style = DetectControllerStyle(pad.family, "");
        g_has_active_controller_style = true;
    }
    g_override_device = ps2host::InputDevice::kController;
    g_override_device_frame = ps2host::FrameNumber();
}

void NotifyMenuKeysChanged(const ps2host::bindings::Table& menu_keys) {
    g_force_refresh = true;
    if (g_initialized && g_applied_style == PromptStyle::kKeyboard) {
        ApplyPromptStyle(PromptStyle::kKeyboard, menu_keys);
        g_force_refresh = false;
    }
}

PromptStyle CurrentPromptStyle() {
    const PromptMode mode = CurrentPromptMode();

    u64 dbc_frame = 0;
    ps2host::InputDevice last_device = ps2host::LastInputDevice(&dbc_frame);
    if (g_override_device != ps2host::InputDevice::kNone && g_override_device_frame >= dbc_frame) {
        last_device = g_override_device;
    }

    PromptStyle connected_style = g_active_controller_style;
    bool has_controller = g_has_active_controller_style;
    if (mode == PromptMode::kAuto) {
        PromptStyle live_style = PromptStyle::kXbox;
        if (QueryConnectedControllerStyle(&live_style)) {
            connected_style = live_style;
            has_controller = true;
            g_active_controller_style = live_style;
            g_has_active_controller_style = true;
        } else if (last_device != ps2host::InputDevice::kController) {
            has_controller = false;
            if (last_device == ps2host::InputDevice::kNone) {
                if (const char* rl_pad = std::getenv("RECOMPLAUNCHER_PAD"); rl_pad && *rl_pad) {
                    const std::string lower = ToLowerAscii(rl_pad);
                    if (lower == "playstation") {
                        connected_style = PromptStyle::kPlayStation;
                        has_controller = true;
                    } else if (lower == "xbox") {
                        connected_style = PromptStyle::kXbox;
                        has_controller = true;
                    } else if (lower == "switch") {
                        connected_style = PromptStyle::kSwitch;
                        has_controller = true;
                    }
                }
            }
        }
    }

    return ResolvePromptStyle(mode, last_device, has_controller, connected_style, ps2host::WindowOpen());
}

void UpdateButtonPrompts(const ps2host::bindings::Table& menu_keys) {
    const PromptStyle desired = CurrentPromptStyle();

    const bool keys_changed =
        desired == PromptStyle::kKeyboard && (!g_applied_has_keys || !ps2host::bindings::Same(g_applied_menu_keys, menu_keys));

    if (!g_initialized || g_force_refresh || desired != g_applied_style || keys_changed) {
        g_force_refresh = false;
        ApplyPromptStyle(desired, menu_keys);
    }
}

void RegisterPromptOverrides() {
    ps2host::PortOption prompts_opt;
    prompts_opt.page = "CONTROLS";
    prompts_opt.name = "BUTTON PROMPTS";
    prompts_opt.help =
        "Which button icons appear in menus and Key Assign. AUTO switches live between Keyboard, PlayStation, Xbox, "
        "and Nintendo Switch as you use them.";
    prompts_opt.values = {"AUTO", "PLAYSTATION", "XBOX", "SWITCH", "KEYBOARD"};
    prompts_opt.now = [] { return int(CurrentPromptMode()); };
    prompts_opt.set = [](int i) {
        const int clamped = std::clamp(i, 0, 4);
        ps2host::SetSetting("button_prompts", PromptModeSettingValue(static_cast<PromptMode>(clamped)));
        g_force_refresh = true;
    };
    ps2host::AddPortOptions({prompts_opt});
}

}  // namespace ac2
