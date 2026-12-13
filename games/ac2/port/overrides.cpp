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

#include "controls.h"
#include "cutscene_skip.h"
#include "widescreen.h"

#include "ps2host/host.h"
#include "ps2host/iop_vm.h"
#include "ps2host/run.h"

void RegisterGameOverrides() {
    // The game's sound stack runs as its own IOP modules (iop_vm.h): Sony's CSL
    // MIDI sequencer and hardware synth, the sdr driver, and From Software's
    // FSIOPSND, which drives them and streams the ADS music from the disc.
    // libsd itself is the host's. The game loads them in this order.
    ps2host::iop::RunModule("MODMIDI.IRX");
    ps2host::iop::RunModule("MODHSYN.IRX");
    ps2host::iop::RunModule("SDRDRV.IRX");
    ps2host::iop::RunModule("FSIOPSND.IRX");

    // Compiled VU1 fast mode: drops dead MAC/STATUS flag tracking where no VU1
    // instruction can read it; checked byte-identical across all 47 mission frames
    // (--vu-exact keeps exact flags).
    ps2host::SetVuFastDefault(true);

    ac2::RegisterControlOverrides();
    ac2::RegisterCutsceneSkipOverrides();
    ac2::RegisterWidescreenOverrides();
}
