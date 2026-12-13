/*
 * Armored Core 2's host implementations of guest functions.
 *
 * An override replaces the translated function at its address: the way a port
 * redirects code that drives hardware the host provides differently, and the
 * way the PC features hook in (a settings menu in the game's own menus,
 * widescreen, the mouse's targets). Register them here with
 * ps2host::Override(address, function, "why"); the original stays callable as
 * F_<ADDRESS>(c). See the engine's docs/PORTING.md and the ps2-port skill.
 *
 * Override as little as possible: the game's own code is the point.
 */

#include <cstdlib>

#include "controls.h"
#include "cutscene_skip.h"
#include "high_fps.h"
#include "prompts.h"
#include "settings_panel.h"
#include "widescreen.h"
#include "sound/sound.h"

#include "ps2host/host.h"
#include "ps2host/iop_vm.h"
#include "ps2host/run.h"
#include "ps2host/texture_pack.h"

void RegisterGameOverrides() {
    // The game's sound stack is four IOP modules: Sony's CSL MIDI sequencer
    // and hardware synth, the sdr driver, and From Software's FSIOPSND, which
    // drives them and streams the ADS music from the disc. They run natively
    // (sound/sound.h), the same to the EE; the game's SifLoadModule of them
    // then loads nothing. AC2_SOUND_VM=1 runs the originals in the IOP
    // interpreter instead (iop_vm.h), in the order the game loads them: the
    // reference for A/B runs of the native driver.
    if (std::getenv("AC2_SOUND_VM")) {
        ps2host::iop::RunModule("MODMIDI.IRX");
        ps2host::iop::RunModule("MODHSYN.IRX");
        ps2host::iop::RunModule("SDRDRV.IRX");
        ps2host::iop::RunModule("FSIOPSND.IRX");
    } else {
        ac2::sound::RegisterNativeSound();
    }

    // Compiled VU1 fast mode: drops dead MAC/STATUS flag tracking where no VU1
    // instruction can read it; checked byte-identical across all 47 mission frames
    // (--vu-exact keeps exact flags).
    ps2host::SetVuFastDefault(true);

    // Built-in HD texture pack mod: neural/edge-aware GPU upscaler (4x/2x) with
    // mipmaps and anisotropic filtering; Tab toggles in-game, custom packs override.
    ps2host::texture_pack::SetUpscaleAvailable(true);

    ac2::RegisterControlOverrides();
    ac2::RegisterPromptOverrides();
    ac2::RegisterCutsceneSkipOverrides();
    ac2::RegisterHighFpsOverrides();
    ac2::RegisterWidescreenOverrides();
    ac2::RegisterSettingsPanel();
}
