Armored Core 2 (Phobos) - PC port, version {version}
====================================================

An unofficial, fan-made native PC port of Armored Core 2 (PS2, NTSC-U,
SLUS-200.14). The game's PS2 program was statically recompiled to C++ and
compiled for modern PCs; it runs natively on your machine, not in an emulator.

This download contains NO game assets or disc data. You need your own copy of
the game: an ISO disc image you dumped from your own Armored Core 2 (USA) disc
(SLUS_200.14). Nothing of the game - no textures, models, sounds, music, movies
or disc files - is included, and none is downloaded.

Not affiliated with, endorsed by or sponsored by FromSoftware or Sony
Interactive Entertainment. Armored Core is a trademark of FromSoftware, Inc.
and all other trademarks belong to their owners.

This is an EARLY PREVIEW / ALPHA build: expect bugs and incomplete features.


What you need
-------------

* Windows 10/11 (64-bit) or Linux (x86-64)
* A 64-bit CPU with AVX2 (an SSE4.1 fallback binary, ac2-sse4, is included
  and started automatically on older CPUs)
* A GPU with Vulkan 1.1 or later
* Your own disc image of Armored Core 2 (USA), SLUS_200.14 (.iso, .chd,
  or .cue/.bin)


Getting started
---------------

1. Extract this archive somewhere writable (on Windows, avoid Program Files):
   the port keeps its settings, saves and logs beside the executable. On Linux,
   if the install folder is read-only (or when running the .AppImage), player
   files go in ~/.local/share/ac2.
2. Run ac2.exe (Windows), ./ac2 (Linux .tar.gz), or mark the AppImage
   executable and launch it (chmod +x AC2-PC-*.AppImage && ./AC2-PC-*.AppImage).
   On first launch, choose your Armored Core 2 (USA) disc image (or place it
   beside the executable / .AppImage); the port verifies SLUS_200.14 before
   booting and remembers the path in pc_settings.ini.

Shortcuts:
  F9 (or L3 + R3)   Open the in-game PC settings panel
  F1                Toggle FPS counter
  Alt+Enter         Toggle fullscreen


Controls
--------

A game controller works as a DualShock 2 (with rumble), with an optional modern
layout in the PC settings panel. Default keyboard bindings:
  Arrow keys        D-pad
  X / C / Z / V     Cross / Circle / Square / Triangle
  Enter / Backspace Start / Select
  Q / E             L1 / R1
  1 / 3             L2 / R2

All keyboard bindings, resolution scaling (up to 6x / 4K), aspect ratio, audio
and texture pack options can be configured in the F9 panel or pc_settings.ini.


Files beside the executable
---------------------------

  pc_settings.ini   Your settings and the path to your disc image
  memcard/          Virtual PS2 memory card (game saves)
                    To bring over PS2 saves, copy a card image (.mcd, .mc2, .ps2)
                    or a .psu in here and start the game (USA saves only)
  memcard-imported/ The files your imported saves came from
  texture pack/     Optional HD texture replacement pack folder
  ac2.log           Last run log (attach this when reporting bugs)
  ac2.prev.log      Previous run log (preserved if a run crashes or hangs)


Known issues
------------

* Early preview: expect bugs and rough edges, especially in later missions and
  garage edge cases.
* VU0 and VU1 microprograms execute natively via ahead-of-time compilation
  (discovered from your ELF and/or recorded manifests) and the runtime x86-64
  JIT for any unrecorded or dynamically loaded microcode; set PS2HOST_VU_JIT=0
  or pass --vu-interpret to compare against the interpreter.
* Sound runs through a native host reimplementation of AC2's IOP sound stack
  and a native 48 kHz host audio mixer; set AC2_SOUND_SPU2=1 to route through
  the emulated SPU2 or AC2_SOUND_VM=1 to run the original IOP modules in the VM.


Source and bug reports
----------------------

Source code (original engine and port code only, no game material):
  https://github.com/Zexyen/Phobos


Licences
--------

Third-party licences are in THIRD-PARTY-NOTICES.txt.
