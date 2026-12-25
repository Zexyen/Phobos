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
- MASTER and BGM VOLUME are bytes at `+0x200` / `+0x201` of the player's
  config (0x003B8C80, stride 0x290, saved with the game). The OPTION screen
  (0x00260360) stops both at 1; the port lets BGM VOLUME go to 0. Briefing
  voices ignore it (always 0x5000).
- Movie audio is sdr (RPC 0x80000701) on core 0. The movie player busy-polls
  BlockTransStatus (0x8100) for its position.
- In the IOP interpreter, MIDI BGM ran 1.9% slow (the hard timer dropped
  ticks). Native runs at the right tempo.
- A/B: by default, the native driver runs on a dedicated host audio mixer
  (`port/sound/mixer.cpp`: pre-decoded VAG cache, active-voice Gaussian/ADSR
  mixing, zero-copy ADS/SDR PCM streams, host-buffer 24 kHz reverb) registered
  via `ps2host::iop::SetNativeAudioMixer`, bypassing the software-emulated
  SPU2. Set `AC2_SOUND_SPU2=1` to run the same native driver through `libsd`
  and the emulated SPU2 (`PS2HOST_SD_LOG=<file>` + `engine/tools/sdlogdiff.py`),
  or `AC2_SOUND_VM=1` to run the original IOP modules in the interpreter.
- 3D spatial / surround audio (`port/spatial_audio.cpp`, `port/sound/spatial.cpp`):
  - AC2 manages 63 active SE slots at `0x003E6B90` (stride `0x80`): `+0x00`
    active flag, `+0x01` mode (`0` = 2D/finished one-shot, `1` = 3D one-shot,
    `2` = 3D tracked, `0x64` = fade-out), `+0x04` live `vec3*` position pointer
    (or `slot+0x10` for inline static positions), `+0x08` max rolloff distance,
    `+0x10` inline `vec3`, `+0x36` SE handle ID (`0..62` == slot index, sent as
    the Sony `FD` message ID so `syn::Voice::id` maps 1:1 to the EE SE slot).
  - `F_00197EF8` allocates/starts SEs (reading request struct `*(gp-0x409C)`),
    `F_001985B8` starts 2D/UI SEs, `F_001979F0` updates tracked 3D SEs each
    frame via `F_0019F360` (distance attenuation, clamped `[20..108]` stereo
    pan, Doppler pitch bend), `F_00198A90` updates explicit slot positions,
    `F_00198708` / `F_00197E80` stop slots, and `F_001AA700` aggregates stage
    3D ambient point emitters (`0x01D09B20`, stride `0x20`).
  - AC2 world coordinates are right-handed Y-down (`+X` right, `+Y` down, `+Z`
    forward); converting `(x, y, z) -> (x, -y, -z)` maps directly into Steam
    Audio's right-handed Y-up space (`+X` right, `+Y` up, `-Z` ahead). Read-only
    EE hooks feed live 3D positions and camera listener pose into Steam Audio
    (`libphonon`, loaded dynamically) for Headphones (3D HRTF), 5.1 Surround,
    and 7.1 Surround while keeping Stereo (Original) bit-exact.

## Camera and Controls

AC2 separates menu input (`F_001ECF58`, `F_00235D00`, `F_00268EA0`, pause menu
`F_001030A0`, map overlay `F_00102AC8`) from live AC gameplay input, which
enters through `F_00138AB8(player, buttons)`.

- AC struct array: `0x002BB8F0 + player * 0x38E0`:
  - `+0x04` `s32` AP (`<= 0` when destroyed)
  - `+0x0C` `u16` current AC state ID (`0` = standing idle; `1` = walk startup, `5` = ground boost, `6` = boost stop, `8` = airborne, `9` = landing, `11`/`12`/`13` = blade)
  - `+0x24` `s32` center-camera pitch lockout timer (27 frames from `0x004299C8`)
  - `+0x30` `f32` vertical look pitch angle in radians (clamped to `[-1.1781, +1.1781]`, i.e. ±67.5°, positive looks up)
  - `+0x40` `f32` vertical look pitch angular velocity
  - `+0x64` `f32` AC horizontal yaw angle in radians (increasing turns right; wrapped to `(-pi, +pi]` in `F_00139050`)
  - `+0xA8` `f32` AC horizontal yaw angular velocity (updated in `F_00140AF8`)
  - `+0xCE4` `s32` per-state frame counter (incremented in `F_0013F8D8`, reset in `F_0013F960`; acts as the 30 s idle timeout in `F_0013B938` only when state `+0x0C == 0`)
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
- Mouse free camera (`port/controls.cpp`, off by default): the mouse moves only the
  camera, up to 90 degrees ahead of the AC. The lead is added to `ac->yaw` and
  `ac->pitch` only while `F_00154630` runs. The port holds AC2's turn button so the
  AC enters its own turn states, and replaces `F_00140AF8`'s step to stop on the
  target; AC2 acts on that button for a few frames after its release. Lock-on
  (`F_001396B8`) and the FCS box (`F_00159788`) use the AC's own angles, so the box
  shows where the AC really aims while it catches up. Forward stays the AC's forward.
- Analog right stick (`port/controls.cpp`): AC2 only reads turn/look as buttons,
  so the stick still holds those buttons and its travel scales the top speed they
  build up to: `f13` of `F_00140AF8(ac, acceleration, top speed)`, which every AC
  state turns through, and the pitch top speed at `0x004299D4` (0.027 rad/frame,
  shared by all ACs, so only changed around the player's own `F_0013E9D0`).
  Full travel is AC2's own top speed.
- Analog left stick: AC2 picks one of 8 directions (`F_0013FA68`, unit vectors at
  `0x003C7F90`, `-z` forward, `+x` left). `F_00140D18(ac, world acceleration,
  top speed)` then moves the AC in states `1`/`3` (walk), `5` (boost) and `8`
  (airborne) on every leg type: through `F_00140BB8` with the leg's own speeds, or
  for biped walking through `F_00144A40`, whose vector is the animation's step.
  The port turns that vector to the stick's angle and scales the top speed by its
  travel. The walk animation keeps its speed: its frames are whole numbers and
  footsteps (`F_001448D8`) fire on exact ones.
- Post-battle / mission-ending states (`0x002B67D0 + 0x11D` in `{3, 4, 5}`):
  `F_00108338` and `F_00109300` keep calling `F_00138AB8` with zeroed gameplay
  buttons (`0x0010897C..0x0010898C`) while `F_0012B600` (`0x0012B9C4..0x0012BBA4`)
  and `F_001306B4` (`0x0013073C..0x001307A4`) display HUD slot 26 (`F_0011D3D0`
  -> `F_0011D0D8`, Arena/VS Retry/Exit/Replay prompt) in state `5` and poll raw
  pad buttons (`-0x4e08($gp)`): Cross (`0x4000`) = Retry, Circle (`0x2000`) =
  Exit, Select (`0x0001`) = Replay (and `0x6000` Cross|Circle in mode 0 state 5).
  `AcInputUpdateOverride` clears mission keyboard mode while `mission_state` is
  in `{3, 4, 5}` (`ShouldUseMissionKeyboardMode`) so `Ac2KeyboardMapper` emits
  regular menu keys (`X`/`Space`, `C`/`Esc`, `Backspace`) on post-battle prompts.
- Pause menu (`F_001030A0`): copies the displayed 640x224 framebuffer into the
  Z-buffer's VRAM at `0x1180` (`fbp=0x8C`) via local-to-local BITBLT
  (`F_001129A8` -> `F_00129B68`), redraws it dimmed (`F_001036E0` -> `F_0010C950`,
  `TEX0` `tbp=0x1180` `1024x256` `CLAMP=0`), and draws the `PAUSE` banner
  (`F_00102D88`). On the pause screen (`$s6 == 0`), `Start` (`0x0008`) resumes
  and `Select` (`0x0001`) quits immediately in Arena/VS (`game_mode != 0`) or
  opens the `"Do you want to abort?"` confirmation (`F_00199810` / `F_00199D00`,
  `$s6 == 1`) in missions, where `Cross` (`0x4000`) confirms and `Circle`
  (`0x2000`) cancels after a 144-frame (`0x90`) wait. `MapNativeKeyboardMenu`
  accepts both gameplay Select (`M`) and menu Select (`Backspace`) in `in_pause`.
- Over Boost and Limiter Release (`F_00141B20`): checks held buttons (`ac+0xB4`)
  against `look_down` (`ac+0x746`, default L2) and `look_up` (`ac+0x744`,
  default R2) alongside a rising edge (`ac+0xB8`) on `over_boost` (`ac+0x74A`,
  default R3). When the core has Limiter Release capability (`*(u64*)(ac+0x7A0)
  & 0x200000`), is not overheated (`ac+0xEA <= 0`), and has not already expended
  it (`!(ac+0x10 & 0x4)`), `F_00141B20` loads the core's OB Limit duration from
  `ac+0x81E` into `ob_state+0x18` and suppresses normal Over Boost activation on
  that frame. `MapNativeKeyboardGameplay` binds Limiter Release to `play.r1`
  (`X` by default), emitting `look_up | look_down | over_boost` from the live
  `ActionMasks`. `MapModernController` and `MapNexusController` do the same on
  D-pad Down, because L3 + R3 opens the settings overlay.

## Button Prompts & Key Assign UI

- Menu button icons across all AC2 menus (Difficulty, Pilot Name, Garage,
  Assembly, Shop, Optional Parts, Color/Emblem Editor, Depository, Mail, Arena,
  System, Option, Key Assign, VS) come from a single 64x64 PSMT4 sprite sheet
  (`54d45c3933f86c95-3501a0753e54416f-00001994`), laid out as a 4x4 grid of
  16x16 cells:
  - Row 0 (`y = 0..16`): Cross, Circle, Triangle, Square
  - Row 1 (`y = 16..32`): L1, L2, R1, R2
  - Row 2 (`y = 32..48`): D-Pad Up, Down, Left, Right
  - Row 3 (`y = 48..64`): palette strip (not drawn)
- Both header bar prompt widgets (`0x00229E60`, reading table `0x00425FA8` and
  sprite descriptors `0x00426328`, entries 5/6/7/8/44/53) and inline `0x8E 0xBx`
  text prompt escapes sample this atlas.
- The Key Assign screen (`F_00262520`) draws its 14 button-name labels via a
  pointer table at `0x00428138..0x0042816C` referencing 14 8-byte C-string
  slots at `0x00441080` down to `0x00441018` (Up, Down, Left, Right, L1, R1,
  L2, R2, Circle, Cross, Triangle, Square, L3, R3), rendered by `F_00249698`
  with menu font `e2c555095d413d0` using the 47-entry glyph table at
  `0x00427210` (`A-Z`, `0-9`, `a..d` arrows, `e..h` PS face shapes, `/`, `%`,
  `-`, plus space; `F_00249698` loops infinitely on any character outside that
  table, so `port/prompts.cpp` sanitizes all labels to that exact set).
- `port/prompts.cpp` dynamically overrides the 64x64 atlas (at 8x = 512x512 via
  `ps2host::prompt_art` + `texture_pack::SetOverride`) and updates the 14 Key
  Assign strings for PlayStation, Xbox, Nintendo Switch, and live-rebindable
  Keyboard keycaps, with automatic input-device detection (`button_prompts=auto`).

## High frame rate

AC2 runs a fixed 60 Hz (59.94 Hz NTSC) simulation in its mission/Arena/replay
loop (`F_00108338`), waiting for one VBlank (`F_0010A8B8` -> `F_00281BA0(0)`)
per iteration (`games/ac2/port/high_fps.cpp`).

- `gp+0xFFFFB214` (freeze-step counter) sets `s6 = 0` inside `F_00108338` and
  bypasses every simulation step (AC input/physics `F_00138AB8`, targeting
  `F_0015A198`, visibility `F_0012C388`, effects `F_00124BB8`, stage objects
  `F_0015A778`, enemies/AI `F_001A7CC0`, particles `F_001A1A88`, projectiles
  `F_00187A40`, collision `F_0014F260`, mission hook `F_0015B198`, event VM
  `F_001A82A0`, and the step/replay counters). Holding it at `1` on non-step
  pictures (while skipping `F_00277438`/`F_00101F10`/`F_00108C88`/sound ticks,
  passing `a0 = 1` to `F_0012B600` so enemies/ACs/shadows still draw, and
  preserving fade, HUD slot `0x003C2AA0`, and message box `0x003E8C80` timers)
  keeps simulation speed at exact 60 Hz at 120, 144, display, and unlocked FPS.
- Camera: `F_00154630` -> `F_00157428` builds the orthonormal View matrix at
  `0x002B5A00` (`V[3,:3] = -(eye @ R)`), its inverse rotation at `0x002B5A80`
  (`R^T`), and the View-Projection matrix at `0x002B5C00` (`VP = V @ P`, with
  `P` at `0x002B5880`), copied to `0x002B5D80` for terrain (`F_0012CA78`),
  dynamic objects (`F_0012DEF0`), and enemies (`F_0012E668`). Interpolating the
  extracted world eye position and orthonormal rotation, then rebuilding
  `V`, `R^T`, and `V @ P`, keeps camera motion perspective-exact and honors
  arbitrary aspect ratio projections in `0x002B5880`.
- World transforms: ACs (`0x002C2B00`), AC parts (`0x002CE400`), dynamic scene
  objects (`*(gp+0xFFFFB2C0)`), and enemies (`*(gp+0xFFFFB2C8)`) all use
  `0x180`-byte structs with position at `+0x10`, root 4x4 matrix at `+0x40`,
  and a bone array (`*(obj+0xA0)`, count `*(u16*)(obj+0x04)`, stride `0x100`)
  whose current 4x4 matrix sits at `bone+0x40`. Active particles and
  projectiles live in `0x003C1780` (count `*(gp+0xFFFFB354)`) with world
  positions at `+0x80` and `+0x60`, rotation at `+0x90`, and scale at `+0xA0`.
  Matrix-driven effects with `flags (+0x0C) & 0x80` (AC main/leg/side booster
  flames built by `F_0014B580` via `F_001880E0`, and attached OB/weapon effects
  via `F_00188230`) or `flags & 0x40` (parent-matrix effects in `F_00111B88`)
  instead read an external 4x4 (possibly scaled or zero-scale) world matrix at
  `*(entry+0x20)` directly in `F_00111FF0`; `high_fps.cpp` snapshots and blends
  these with orthonormal rotation + linear axis-scale/translation interpolation
  so booster flames stay attached to the AC nozzle and scale cleanly on
  ignition/shutdown.
- Lock-on and FCS HUD (`F_00158F50` -> `F_00159788` / `F_001595D0` /
  `F_00159080`): `F_00159788` (3D FCS lock box) and `F_001595D0` (primary aim
  diamond) read the player AC struct (`0x002BB8F0`, stride `0x38E0`, up to 2
  ACs) for position (`+0x50`), pitch (`+0x30`), yaw (`+0x64`), FCS aim/base
  angles (`+0x108/+0x10C/+0x110/+0x114`), FCS origin (`+0x120`), and 12 lock-on
  slots (`+0x130`, stride `0x80`: world pos `+0x30`, relative angles
  `+0x40/+0x44`, keyed by target pointer `+0x00`). All of these are
  interpolated alongside the camera and restored after `F_0012B600`.
  Additionally, `F_00159080` checks `gp+0xFFFFB214` (freeze counter) to gate
  its 25% exponential reticle smoothing (`slot+0x70/+0x74`): when zero (step
  frames) it smooths and draws at the smoothed position, whereas when non-zero
  (non-step frames) it skips smoothing and draws at the raw projected position,
  which previously caused lock-on reticles to snap back and forth across step
  boundaries. `widescreen.cpp`'s `0x00159080` and `0x00123CC8` overrides call
  into `HighFpsOnLockReticleMain` / `HighFpsOnLockReticleProject` so canonical
  `slot+0x70/+0x74` advances once per 60 Hz step from canonical `ViewProj` +
  target position while every rendered frame draws at the `t`-interpolated
  smoothed GS coordinate (keeping widescreen's reticle pivot aligned).
- Deferring the primary VIF1 build (`F_0012CA78` at `0x00108494`, which copies
  `bone+0x40` -> `bone+0x00` and builds the VIF1 chain for terrain, enemies,
  ACs, and all 6 AC part tables `0x002CE400..0x002CF5FF`, then kicks via
  `F_0010E1B0`) and dynamic object build (`F_0012B5D0` at `0x00108ADC`) until
  `F_0012B600` ensures collision (`F_0014F260`) always reads canonical RAM,
  every 3D pass (including ACs, AC parts, and enemies) renders from
  interpolated `bone+0x00` at the same factor `t`, and canonical RAM is
  restored right after `F_0012B600` before the event VM runs. Non-step message
  box rendering (`HighFpsOnMsgRender`) dispatches `0x00199098` / `0x00198D80`
  through `lifted::Call` so `widescreen.cpp`'s `MsgBoxDrawOverride` and
  `MsgTextDrawOverride` (aspect scaling + `/255` ST UV fix) apply identically
  on step and non-step frames.
- Per-stage fullscreen weather overlays (`F_0015B198`, function table at
  `0x003CA170` indexed by stage ID `*(gp+0xFFFFB1E4)`): `F_00108338` gates
  `F_0015B198` on `$s6 != 0` (`0x00108B04`). Most stage hooks animate persistent
  GS VRAM textures (`F_00129B68` / `F_00129CC8` / `F_00129F00` / `F_0012A1B8`)
  and must stay at 60 Hz, but stages 30 (`F_0015B4F8`) and 31 (`F_0015B830`,
  snow) draw two-layer scrolling fullscreen translucent sprites directly to the
  framebuffer via `F_0010C950` driven by the stage frame counter
  `*(gp+0xFFFFB1D0)` (`-0x4E30($gp)`, incremented at `0x00108BB0` after
  `F_0015B198`). `high_fps.cpp` invokes `F_0015B4F8` / `F_0015B830` on non-step
  pictures (after `F_0012B600` + fade restore when not genuinely frozen) so
  weather never flickers out, snapshots `gp+0xFFFFB1D0` per step, and overrides
  `F_0010C950` solely for those four weather call sites (`0x0015B6B4`,
  `0x0015B80C`, `0x0015B9FC`, `0x0015BB5C`) to smoothly interpolate the 28.4 GS
  scroll coordinates at `t` without an off-by-one jump across step boundaries.

## VU0 and VU1 Microcode

AC2 runs VU1 microprograms via VIF1 (`MSCAL`/`MSCNT`) and VU0 micro mode via
`vcallmsr` in `F_002885D0`. Keeping the repository clean-room means no
game-derived `vu_programs.txt` is committed; instead, native VU0/VU1 execution
is layered in the engine:

- **Static ELF discovery (`engine/tools/vudiscover.py`)**: `port.py` scans the
  player's extracted `SLUS_200.14` for `.vutext` and VIF `MPG` uploads
  (stitching multi-chunk >256-pair uploads) into gitignored
  `games/ac2/build/vu_discovered.txt`, merging it with any recorded
  `games/ac2/build/vu_programs.txt` before running `vurecomp.py`.
- **AOT fallback elimination (`vurecomp.py`, `vu.cpp`)**: `vurecomp.py` emits
  `safe_blocks` / `fast_safe_blocks` for `entry_clean` (`knows[]`) blocks, and
  `Vu::RunCompiled` indexes all block starts (`CompiledByBlock`), so indirect
  `JR`/`JALR` jumps and mid-program entries (`MSCNT`/`vcallmsr`) stay in
  compiled code instead of falling back to `Vu::Interpret`.
- **Runtime native x86-64 JIT (`engine/host/src/vu_jit.cpp`)**: Any VU0 or VU1
  program not covered by AOT (fresh local builds without `vu_programs.txt`,
  disc-loaded or modified microcode, or unrecorded `vcallmsr`/`MSCAL` targets)
  compiles on first run to W^X native x86-64 SSE4.1 machine code (exact to the
  cycle, with `--vu-fast` dead-flag skipping). Pass `--vu-interpret` or
  `PS2HOST_VU_JIT=0` for interpreter A/B checks.
- **GPU-native VU1/VU0 overrides (`ps2host::RegisterVuNative`)**: Now supports
  both VU1 (`unit = 1`) and VU0 (`unit = 0`). Adding AC2 GPU-native vertex
  shaders requires capturing an AC2 `--vu-snapshot` locally from a disc image,
  deriving per-vertex GLSL via `engine/tools/vutrans/translate.py`, registering
  via `RegisterVuNative`, and verifying bit-for-bit with `PS2HOST_VU_NATIVE=check`.

## FMVs (MPEG-2 / IPU)

AC2's FMV player (`F_00269500`) follows Sony PS2 SDK `mpegstr`:

- Video streams are MPEG-2 MP@ML 4:2:0 (`640x448` at 29.97 fps) inside `.PSS`
  Program Streams, decoded through Sony's `libmpeg` (`sceMpeg*`), while movie
  audio streams 48 kHz 16-bit stereo PCM over `SDRDRV` (RPC `0x80000701`) on
  SPU2 Core 0 (`SdBlockTrans` / `SdBlockTransStatus`).
- Its VBlank handler (`0x0026B350`) reads `GS_CSR.FIELD` and calls `0x0026B320`
  to kick a ~107 KB GIF DMA chain (`0x1A4A0` bytes to the trailing sprite UV =
  1,120 16x16 macroblock `IMAGE` transfers + a `640x224` field sprite). In the
  emulated IPU path, `FmvFieldKickOverride` (`port/overrides.cpp`) patches the
  odd field's sprite UV (`return 0x0026B450`, V `0x18..0x1C18` -> `0x08..0x1C08`)
  to prevent 1-line vertical shake on progressive displays.
- Native video path (`ps2host/native_video.h`): clean-room ISO/IEC 13818-2
  decoder + `.PSS` demuxer + GPU YUV420 compute shader (`video_yuv.comp` /
  `Display::PresentYuv420`). AC2's SDK 1.6 `libmpeg` functions are registered
  in `port/overrides.cpp` (`sceMpegInit` `0x0028EA78`, `sceMpegCreate`
  `0x0028EAC8`, `sceMpegDelete` `0x0028ED08`, `sceMpegGetPicture` `0x0028ED48`,
  `sceMpegGetPictureRAW8` `0x0028ED90`, `sceMpegSetDecodeMode` `0x0028EE28`,
  `sceMpegIsEnd` `0x0028EE60`, `sceMpegIsRefIErr` `0x0028EE70`, `sceMpegReset`
  `0x0028EE80`, `sceMpegAddCallback` `0x0028EF28`), while lifted
  `sceMpegDemuxPssRing` (`0x0028DF48`) and `sceMpegAddStrCallback`
  (`0x0028E238`) continue feeding `SDRDRV` Core 0 PCM and `viBuf` -> DMA ch4
  (drained natively via `IpuDrainToChannel`). When `sceMpeg` HLE is active
  (`SceMpegNativeActive()`), `FmvFieldKickOverride` skips the 107 KB GIF field
  kick while signaling `DmaChannelEnded(2)` so AC2's DMAC2 handler
  (`0x0026B470`) pops `voBuf` and paces decoding at 29.97 fps, presenting full
  progressive `640x448` frames directly on the GPU.
- A/B toggle: `PS2HOST_NATIVE_VIDEO=0`
  reverts cleanly to emulated `ipu.cpp` + `FmvFieldKickOverride`;
  `PS2HOST_NATIVE_VIDEO_NEAREST=1` forces PS2-style nearest chroma for pixel
  comparison.
