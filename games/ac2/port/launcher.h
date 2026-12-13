/*
 * Armored Core 2 (Phobos): Native in-window Affogato Launcher.
 *
 * Boots directly inside ac2's native window before the PS2 guest starts,
 * providing the full Phobos / Affogato experience (TITLE with animated hex
 * tunnel, ASSEMBLY disc image setup & SHA-256 verification, PARTS HD/custom
 * texture mods, and SYSTEM settings) and transitioning seamlessly into the
 * game in that exact same window on SORTIE.
 */

#ifndef AC2_PORT_LAUNCHER_H
#define AC2_PORT_LAUNCHER_H

#include <string>
#include <vector>

#include "ps2rt/types.h"

namespace ac2 {

/* Registers AC2's native Affogato launcher with ps2host so launching ac2
   opens the Affogato UI inside the game window first. */
void RegisterLauncher();

}  // namespace ac2

#endif  /* AC2_PORT_LAUNCHER_H */
