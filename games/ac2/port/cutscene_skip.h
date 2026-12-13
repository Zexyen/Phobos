/*
 * Armored Core 2: skip in-game mission dialogue cutscenes by pressing Start.
 */

#ifndef AC2_PORT_CUTSCENE_SKIP_H
#define AC2_PORT_CUTSCENE_SKIP_H

namespace ac2 {

/* Registers host overrides that detect a Start press during an in-game
   scripted mission cutscene and fast-forward the simulation cleanly until
   player control returns (or the mission ends). */
void RegisterCutsceneSkipOverrides();

}  // namespace ac2

#endif  /* AC2_PORT_CUTSCENE_SKIP_H */
