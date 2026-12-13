/*
 * Armored Core 2 controller layout options (Classic PS2 vs Modern AC6-style).
 */

#ifndef AC2_PORT_CONTROLS_H
#define AC2_PORT_CONTROLS_H

#include "ps2host/run.h"
#include "ps2rt/types.h"

namespace ac2 {

/* AC2's 14 gameplay action masks as stored at acStruct + 0x730..0x74A. */
struct ActionMasks {
    u16 forward = 0;
    u16 back = 0;
    u16 turn_left = 0;
    u16 turn_right = 0;
    u16 change_weapon = 0;
    u16 boost = 0;
    u16 fire_weapon = 0;
    u16 event_blade = 0;
    u16 strafe_left = 0;
    u16 strafe_right = 0;
    u16 look_up = 0;
    u16 look_down = 0;
    u16 extension = 0;
    u16 over_boost = 0;
};

/* Maps raw controller sticks/buttons into AC2's active-high PS2 button mask
   using the AC6-style Modern twin-stick layout. */
u16 MapModernController(const ps2host::HostPadState& raw, const ActionMasks& actions, bool invert_look_y);

/* Registers the PC Settings CONTROLS options, controller capture filter, and
   gameplay input override. */
void RegisterControlOverrides();

}  // namespace ac2

#endif  /* AC2_PORT_CONTROLS_H */
