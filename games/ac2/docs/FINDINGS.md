# Armored Core 2: findings

What the binary revealed, as it is learned - the compiler (the ELF's
`.comment` section), middleware (RCS `$Id:` strings), the SDK version, the VU
regions, and then each subsystem the port had to understand (its menus, its
camera, its streaming, ...), with the addresses and how they were found.

## Sound

The game loads four IOP modules for sound: Sony's CSL MIDI sequencer
(MODMIDI) and hardware synth (MODHSYN), the sdr remote libsd (SDRDRV), and
From Software's FSIOPSND (`fslibsnd_driver`, with its symbol table left in).
The port runs its own version of all four (`port/sound`).

- FSIOPSND serves RPC 0x1010. The EE's wrapper is at 0x00278130, and every
  call blocks: 0x40 bytes out and 0x10 back. Exceptions: 0x40070 sends its
  struct, and 0x81020 receives 0xA0 bytes of voice status at 0x0042F780,
  which the EE never reads. The game sends 27 procedures, 0x1080 (flush the
  frame's sound effects) every frame.
- Sound effects are MIDI-like records (`FF port len bytes`) that the EE DMAs
  into a 0x400-byte IOP buffer each frame. Sony's `FD` messages carry a
  sound's volume, pan and pitch.
- A tick of 66 HBLANKs (4194.67 us) runs the sequencer, the synth, then the
  BGM's end-of-track bookkeeping. The libraries are told 4167 us.
- MIDI BGM: the EE uploads the HD and SQ itself through a staging buffer
  (0xA0/0xB0). The driver reads them where they lie in IOP RAM. The EE polls
  0x2010 every frame and replays the track (0x2030) when it ends. BGM start
  is 0x001970A0. A new game never reaches it before mission 1 is cleared.
- ADS music and briefing voices: `ADS/*.ADX` are SShd/SSbd 16-bit PCM, not
  CRI ADX. They stream by LSN into a 64 KiB ring on core 1's sound-data
  input. The rate in the header is ignored: ADS0019 is 44.1 kHz and would
  play 8.8% fast, as on the console.
- Movie audio is sdr (RPC 0x80000701) on core 0. The movie player busy-polls
  BlockTransStatus (0x8100) for its position.
- In the IOP interpreter, MIDI BGM ran 1.9% slow (the hard timer dropped
  ticks). Native runs at the right tempo.
- A/B: `AC2_SOUND_VM=1` runs the original modules; `PS2HOST_SD_LOG=<file>`
  logs every libsd call either way, and `engine/tools/sdlogdiff.py` compares
  two logs.

## Camera and Controls

AC2 separates menu input (`F_001ECF58`, `F_00235D00`, `F_00268EA0`, pause menu
`F_001030A0`, map overlay `F_00102AC8`) from live AC gameplay input, which
enters through `F_00138AB8(player, buttons)`.

- AC struct array: `0x002BB8F0 + player * 0x38E0`:
  - `+0x04` `s32` AP (`<= 0` when destroyed)
  - `+0x24` `s32` center-camera pitch lockout timer (27 frames from `0x004299C8`)
  - `+0x30` `f32` vertical look pitch angle in radians (clamped to `[-1.1781, +1.1781]`, i.e. ±67.5°, positive looks up)
  - `+0x40` `f32` vertical look pitch angular velocity
  - `+0x64` `f32` AC horizontal yaw angle in radians (increasing turns right; wrapped to `(-pi, +pi]` in `F_00139050`)
  - `+0xA8` `f32` AC horizontal yaw angular velocity (updated in `F_00140AF8`)
  - `+0xCE4` `s32` idle animation timer
  - `+0x730..0x74A` 14 active-high PS2 button masks populated from Key Config (`F_00145180`)
- Inside `F_00138AB8`, `F_0013E9D0(ac)` runs after `prev_rot` is saved and
  before `F_00139050` (movement vector `F_00140BB8`, turning `F_00140AF8`,
  FCS lock-on `F_001396B8`, model matrix) and `F_00154630` (camera update).
- Camera struct array: `0x002B6080 + player * 0x100` (mode function table at `0x003C9070`):
  - `+0x00` `u8` camera mode (`0` = 3rd-person `F_00154C00`, `1` = 1st-person `F_001552F8`, `2..4` = scripted/cutscene cameras)
  - `+0x08` `u32` camera frame count
  - `+0x10` `vec3` `prev_eye`, `+0x30` `vec3` `prev_target`, `+0x50` `f32` distance, `+0x54` `f32` height offset
  - `F_00154C00` computes `desired_eye` from `ac->yaw + pi` and `ac->pitch`,
    runs wall collision raycast `F_0014E4A8`, then lerps `eye` from `prev_eye`
    by `0.13` (`0x0043DD38`) and `target` from `prev_target` by `0.207` (`0x0043DD3C`).
- Native mouse camera (`port/controls.cpp`) hooks `F_0013E9D0` to apply raw
  relative mouse deltas directly to `ac->yaw` and `ac->pitch` without emulating
  sticks or digital buttons, and rotates `cam->prev_eye` around
  `prev_target - (0, height_off, 0)` by `(dyaw, dpitch)` in mode 0 so AC2 keeps
  its translational smoothing and wall raycast with zero angular lag.
