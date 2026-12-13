/*
 * Armored Core 2 (Phobos): In-game settings panel powered by Affogato's
 * launcher/settings.json catalog and themed to match Armored Core 2's HUD
 * and the Affogato SYSTEM screen (Orbitron + Rajdhani, chamfered cyan/navy
 * panels, hexagonal tunnel backdrop, live aspect ratio preview).
 */

#ifndef AC2_PORT_SETTINGS_PANEL_H
#define AC2_PORT_SETTINGS_PANEL_H

#include <string>
#include <vector>

#include "ps2rt/types.h"

namespace ac2 {

/* Registers AC2's custom Affogato-themed in-game settings panel with the host
   in place of ps2host's generic pc_menu.cpp panel (F9 / L3+R3). */
void RegisterSettingsPanel();

/* Renders the panel at the given pixel dimensions (up to 1280x720) into BGRA
   pixels (0xFFRRGGBB). Primarily for automated testing and visual inspection. */
bool RenderSettingsPanel(int width, int height, std::vector<u32>* out_pixels);

/* Test helpers to drive panel state without a live window. */
int SettingsPanelTabCount();
std::string SettingsPanelTabTitle(int tab);
void SettingsPanelSelectForTest(int tab, int row, bool binding = false, const std::string& flash = "",
                                bool flash_bad = false);

}  // namespace ac2

#endif  /* AC2_PORT_SETTINGS_PANEL_H */
