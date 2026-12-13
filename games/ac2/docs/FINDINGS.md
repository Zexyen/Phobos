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
