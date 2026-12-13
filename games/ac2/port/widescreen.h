/*
 * Armored Core 2: Arbitrary aspect ratio scaling (Hor+ / Vert+) and HUD / UI
 * anchoring (4:3, 16:10, 16:9, 21:9, 32:9, and arbitrary window ratios).
 */

#ifndef AC2_PORT_WIDESCREEN_H
#define AC2_PORT_WIDESCREEN_H

namespace ac2 {

void RegisterWidescreenOverrides();

/* Re-applies AC2's HUD corner/centered anchor configuration after hud_layout
   changes live in-game. */
void ApplyHudLayout();

/* Called once per displayed frame (from the VSync swap hook) to keep 3D
   projection synced with live aspect changes / window resizes and to process
   the F10 HUD editor input. */
void WidescreenOnFrame();

}  // namespace ac2

#endif  // AC2_PORT_WIDESCREEN_H
