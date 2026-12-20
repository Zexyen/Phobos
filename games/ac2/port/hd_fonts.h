/*
 * Armored Core 2 (Phobos): Built-in HD UI & HUD Font Package ("Phobos Type").
 *
 * Uses our original clean-room TrueType font family (Phobos UI Regular,
 * Phobos Wide Light, Phobos Display Bold, Phobos HUD Heavy) closely mimicking AC2's original
 * mecha-industrial typography to replace AC2's low-resolution PS2 font atlases
 * and per-glyph dynamic text caches at runtime via ps2host::texture_pack.
 *
 * Upgraded in-game text systems:
 *   1. Main Menu Font Atlas (e2c555095d413d0, 4x = 1024x1024):
 *      large 12x16 menu labels, compact 12x8 headers, small 8x8 text, and
 *      metallic 3D-beveled main menu banners (GARAGE, ARENA, SHOP, SYSTEM,
 *      MAIL, MISSION, VS MODE, END).
 *   2. Dynamic Menu Body Text (F_00234630 & F_002487C8, 8x = 256x256/glyph):
 *      all menu descriptions, Garage/Assembly/Shop specs, Mail, Briefings,
 *      dialog prompts, and Pilot Name character grid (ASCII, Roman, Greek).
 *   3. Dynamic Mission Dialogue / Subtitles (F_00198D80, 8x = 256x256/pair):
 *      all in-mission MESSAGE box dialogue text.
 *   4. Mission HUD Atlases (4x = 1024x1024, hybrid compositing preserving
 *      non-text HUD art & dynamic weapon silhouettes):
 *      - HUD Sheet #1 (16d76c889260a345): Giant AP digits, medium/small digits,
 *        weapon slot bars, PLAYER / ENEMY / Km/h. / MISSION TIME labels.
 *      - HUD Sheet #2 (7ac66965... any loadout): ammo digits 0-9∞, HUD alphabet,
 *        HIT / DAMAGE / CHARGING / ARMOR LOW / SYSTEM ERROR / OVER BOOST /
 *        LIMITER RELEASE / LOCKED / LEAVING AREA / EXTENSION OPERATING banners.
 *      - HUD Sheet #4 (722c11bc0edd2e61): PAUSE, PUSH SELECT TO QUIT MISSION,
 *        QUIT VERSUS, REPLAY, YES / NO, MESSAGE, OPERATING, CAMERA / AREMP.
 *
 * Controlled live by the `hd_fonts` setting (default: on).
 */

#ifndef AC2_PORT_HD_FONTS_H
#define AC2_PORT_HD_FONTS_H

#include "ps2rt/types.h"

namespace ac2 {

/* Returns whether the built-in Phobos HD UI Font Package is enabled. */
bool HdFontsEnabled();

/* Live toggle (called from F9 settings panel, Affogato launcher, and startup). */
void SetHdFontsEnabled(bool on);

/* Syncs HdFontsEnabled() with ps2host::SettingOn("hd_fonts", true). Called once
   per frame so pc_settings.ini, --setting hd_fonts=off, --setting-at, and
   launcher edits take effect automatically. */
void SyncHdFontsFromSettings();

/* Registers AC2 font-renderer hooks and initial static font overrides. */
void RegisterHdFontOverrides();

/* Called from widescreen.cpp's MsgTextDrawOverride before F_00198D80 runs so
   all 47 mission-dialogue glyph pairs are registered once the font buffer is loaded. */
void HdFontsEnsureMsgBox();

/* Called from widescreen.cpp's HudTexSetupOverride / RewriteGifStream so mission HUD
   atlases (including dynamic weapon-loadout HUD Sheet #2) and the main menu font atlas
   (e2c555095d413d0) are upgraded via hybrid VRAM compositing on first sight. */
void HdFontsObserveHudTex0(u64 tex0);

/* Returns true when HD fonts are enabled and the main menu atlas (e2c555095d413d0)
   has not yet been observed in live GS memory. */
bool HdFontsNeedsMenuAtlas();

/* Returns true while inside F_00234630 or F_002487C8 so widescreen.cpp's GIF
   stream rewriter narrows TEX0_1 for TBP 0x2D40 from 256x256 to 32x32, making
   every dynamic menu glyph hash cleanly without adjacent VRAM garbage. */
bool HdFontsInDynamicText();

/* TEX0_1 values for AC2's dynamic menu glyph scratch slot (TBP=0x2D40). */
constexpr u64 kMenuDynFontTex0Orig = 0x800790A621412D40ull;
constexpr u64 kMenuDynFontTex0Patched = 0x800790A555406D40ull;

}  // namespace ac2

#endif  /* AC2_PORT_HD_FONTS_H */
