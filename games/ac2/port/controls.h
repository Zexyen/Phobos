/*
 * Armored Core 2: controller layouts (Classic PS2, Classic + Analog,
 * Modern AC6-style, and AC4 / Nexus), native keyboard controls, and raw native mouse camera
 * look.
 */

#ifndef AC2_PORT_CONTROLS_H
#define AC2_PORT_CONTROLS_H

#include "ps2host/bindings.h"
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

/* Result of applying a raw mouse pixel delta directly to AC2's native AC
   yaw/pitch angles (in radians). */
struct MouseCameraDelta {
    float yaw = 0.0f;
    float pitch = 0.0f;
    float dyaw = 0.0f;
    float dpitch = 0.0f;
};

/* Tracks mouse wheel notches and pulses Change Weapon with a 1-frame gap so
   AC2's rising-edge detector (ac + 0xB8) registers consecutive scroll steps. */
struct MouseWheelState {
    float accum = 0.0f;
    int queued_pulses = 0;
    bool pulsed_last_frame = false;
};

/* Wraps an angle in radians into (-pi, +pi]. */
float WrapAnglePi(float angle);

/* Converts mouse_sensitivity setting (10..200 percent) into radians per raw
   mouse pixel. */
float MouseRadiansPerPixel(int sensitivity_percent);

/* Applies raw relative mouse pixel deltas (dx, dy) directly to AC2's native
   yaw (ac + 0x64) and pitch (ac + 0x30) angles without emulating sticks or
   digital turn/look buttons. */
MouseCameraDelta ApplyMouseLookDelta(float yaw, float pitch, float pitch_min, float pitch_max, float dx, float dy,
                                     float rad_per_px, bool invert_y);

/* One frame of an AC turning by `lead` radians from speed `vel` (updated), within
   its acceleration and top speed, without overshooting. */
float FollowStep(float lead, float& vel, float accel, float top);

/* Returns whether mouse camera movement may reset AC2's per-state frame
   counter (ac + 0xCE4). Only safe while standing idle (state 0, where
   F_0013B938 uses it as a 30 s idle timeout); active states use it to gate
   walk startup, boost, boost-stop, landing, and blade transitions. */
bool ShouldResetStateTimerOnMouseLook(u16 ac_state);

/* Returns whether Ac2KeyboardMapper() should stay in mission mode (emitting
   only Start/Select at the DBC pad level). AC2 keeps calling F_00138AB8 from
   F_00108338 / F_00109300 during mission_state 3, 4, and 5 (fade-out and
   post-battle screens), where gameplay buttons are zeroed and F_0012B600 /
   F_001306B4 poll raw menu buttons (Cross/Circle/Select for Arena/VS Retry,
   Exit, and Replay, and Cross/Circle in mode 0 state 5). */
bool ShouldUseMissionKeyboardMode(u8 mission_state);

/* Rotates AC2's 3rd-person camera prev_eye (cam + 0x10) around the camera
   pivot (prev_target - (0, height_off, 0)) by (dyaw, dpitch) so AC2's 0.13
   eye-follow smoothing keeps translational weight and wall raycast while
   eliminating angular lag during native mouse camera movement. */
void RotateThirdPersonPrevEye(float prev_eye[3], const float prev_target[3], float height_off, float dyaw,
                              float dpitch);

/* Default PC keyboard bindings for AC2 gameplay (context "play") and menus
   (context "game"). */
ps2host::bindings::Table DefaultGameplayKeys();
ps2host::bindings::Table DefaultMenuKeys();

/* Reload cached gameplay/menu keyboard bindings from pc_settings.ini and
   release relative mouse capture when settings change live in-game. */
void ReloadPlayKeys();
void ReloadMenuKeys();
void ReleaseMouseCapture();

/* Maps raw PC keyboard state into AC2's active-high gameplay ActionMasks
   using the rebindable "play" table (plus Arrow key camera fallback when not
   rebound). */
u16 MapNativeKeyboardGameplay(const ps2host::bindings::Table& play_keys, const ActionMasks& actions,
                              bool (*key_down)(int));

/* Maps raw PC keyboard state into DualShock 2 menu/system buttons depending on
   whether AC2 is in menus, the mission loop, the pause menu, or the map. */
u16 MapNativeKeyboardMenu(const ps2host::bindings::Table& menu_keys, const ps2host::bindings::Table& play_keys,
                          bool in_mission, bool in_pause, bool in_map, bool (*key_down)(int));

/* Maps mouse buttons and wheel notches into AC2's gameplay ActionMasks:
   LMB = fire weapon, RMB = blade/event, MMB = center camera, Wheel = swap. */
u16 MapNativeMouseButtons(u32 effective_buttons, float wheel, MouseWheelState& wheel_state,
                          const ActionMasks& actions);

/* Maps raw controller analog sticks into AC2's active-high PS2 button mask
   using AC2's live ActionMasks (Left Stick = move/strafe, Right Stick =
   turn/look). Used by both Classic + Analog (layered over in-game Key Config
   buttons), Modern and AC4 / Nexus. */
u16 MapControllerSticks(const ps2host::HostPadState& raw, const ActionMasks& actions, bool invert_look_y);

/* Share of AC2's top turn or look speed a right stick axis (0x80 centred) asks
   for: 0 inside the deadzone, 1 at full travel. */
float StickLookScale(u8 axis);

/* The left stick as a direction in AC2's own axes, relative to where the AC
   faces (-z forward, +x left), and the share of its top speed asked for:
   scale 0 inside the deadzone, 1 at full travel. */
struct StickMove {
    float x = 0.0f;
    float z = 0.0f;
    float scale = 0.0f;
};
StickMove StickMovement(u8 axis_x, u8 axis_y);

/* AC states the left stick steers: walk startup (1), walk (3), boost (5) and
   airborne (8). Blade, landing and the rest keep their own movement. */
bool StickMovesAcState(u16 ac_state);

/* Maps raw controller sticks/buttons into AC2's active-high PS2 button mask
   using the AC6-style Modern twin-stick layout. */
u16 MapModernController(const ps2host::HostPadState& raw, const ActionMasks& actions, bool invert_look_y);

/* Same as MapModernController, with the AC4 / Nexus button layout: weapons on
   the shoulders, boost and weapon change on the triggers. */
u16 MapNexusController(const ps2host::HostPadState& raw, const ActionMasks& actions, bool invert_look_y);

/* Registers the PC Settings CONTROLS & KEYBOARD options, keyboard mapper,
   controller capture filter, gameplay input override, and native mouse camera
   hooks. */
void RegisterControlOverrides();

}  // namespace ac2

#endif  /* AC2_PORT_CONTROLS_H */
