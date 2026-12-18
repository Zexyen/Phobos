/*
 * Armored Core 2: Dynamic platform button prompts (PlayStation, Xbox,
 * Nintendo Switch, and live-rebindable Keyboard keycaps).
 *
 * Overrides AC2's 64x64 menu button icon atlas (54d45c3933f86c95-3501a0753e54416f-00001994)
 * via ps2host::texture_pack::SetOverride with high-resolution procedural art
 * drawn through ps2host::prompt_art, and updates AC2's Key Assign button label
 * strings (0x00441018..0x00441080) to match the active input device or chosen
 * prompt style.
 */

#ifndef AC2_PORT_PROMPTS_H
#define AC2_PORT_PROMPTS_H

#include <cstdint>
#include <string>
#include <vector>

#include "ps2host/bindings.h"
#include "ps2host/run.h"

namespace ac2 {

/* Resolved visual button prompt style currently shown on the UI. */
enum class PromptStyle : u8 {
    kPlayStation = 0,
    kXbox = 1,
    kSwitch = 2,
    kKeyboard = 3,
};

/* User-configured "button_prompts" setting value. */
enum class PromptMode : u8 {
    kAuto = 0,
    kPlayStation = 1,
    kXbox = 2,
    kSwitch = 3,
    kKeyboard = 4,
};

/* PCSX2 texture pack hash of AC2's 64x64 menu button prompt atlas. */
constexpr const char* kButtonAtlasTextureName = "54d45c3933f86c95-3501a0753e54416f-00001994";

/* Parses the "button_prompts" setting string ("auto", "playstation", "xbox",
   "switch", "keyboard"). Unrecognized values fall back to kAuto. */
PromptMode ParsePromptMode(const std::string& value);
const char* PromptModeSettingValue(PromptMode mode);

/* Maps an SDL controller family and product name to PlayStation, Xbox, or
   Nintendo Switch prompt art. Generic unknown PC pads default to Xbox. */
PromptStyle DetectControllerStyle(ps2host::ControllerFamily family, const std::string& name);

/* Resolves which prompt style should be displayed given the setting mode,
   last active input device, connected/active controller style, and whether an
   interactive game window is open. Headless/scripted runs with no window and
   no user input stay on PlayStation so regression captures remain unchanged. */
PromptStyle ResolvePromptStyle(PromptMode mode, ps2host::InputDevice last_device, bool has_controller,
                               PromptStyle controller_style, bool window_open);

/* Renders AC2's 64x64 button icon atlas at `scale`x resolution (default 8x =
   512x512 RGBA8, GS alpha 0x80 = opaque) for the given platform style and
   current menu keyboard bindings. */
std::vector<std::uint32_t> RenderButtonAtlasPixels(PromptStyle style, const ps2host::bindings::Table& menu_keys,
                                                   int scale = 8);

/* Formats a compact (1..3 char) label compatible with AC2's Key Assign font
   (e2c555095d413d0) for a given Win32 virtual key code. */
std::string FormatKeyAssignKeyLabel(int vk);

/* Returns the 14 Key Assign button labels in AC2's table order:
   [0..3] Up/Down/Left/Right, [4..7] L1/R1/L2/R2, [8..11] Circle/Cross/Triangle/Square,
   [12..13] L3/R3. */
std::vector<std::string> BuildKeyAssignLabels(PromptStyle style, const ps2host::bindings::Table& menu_keys);

/* Called from controls.cpp, launcher.cpp, and settings_panel.cpp when the user
   interacts via keyboard/mouse or a controller, or rebinds menu keys. */
void NotifyKeyboardMouseActivity();
void NotifyControllerActivity(const ps2host::HostPadState& pad);
void NotifyMenuKeysChanged(const ps2host::bindings::Table& menu_keys);

/* Resolves the active visual button prompt style from the "button_prompts"
   setting, recent input device activity, and connected controllers. Safe to
   call from the native launcher, in-game F9 settings panel, and in-game HUD. */
PromptStyle CurrentPromptStyle();

/* Updates the active button atlas override and Key Assign strings if the
   effective prompt style or keyboard bindings changed. Safe to call once per
   frame from Ac2KeyboardMapper(). */
void UpdateButtonPrompts(const ps2host::bindings::Table& menu_keys);

/* Registers the BUTTON PROMPTS PC Settings option. */
void RegisterPromptOverrides();

}  // namespace ac2

#endif  /* AC2_PORT_PROMPTS_H */
