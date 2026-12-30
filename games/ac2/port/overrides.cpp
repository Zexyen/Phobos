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
#include "fast_save.h"
#include "hd_fonts.h"
#include "high_fps.h"
#include "launcher.h"
#include "prompts.h"
#include "save_import.h"
#include "settings_panel.h"
#include "spatial_audio.h"
#include "widescreen.h"
#include "sound/sound.h"

#include "ps2host/host.h"
#include "ps2host/iop_vm.h"
#include "ps2host/memory.h"
#include "ps2host/native_video.h"
#include "ps2host/run.h"
#include "ps2host/settings.h"
#include "ps2host/texture_pack.h"

extern void F_00260360(lifted::Context& c);
extern void F_0026B320(lifted::Context& c);

namespace {

/* The FMV player's vblank handler (0x0026B350) kicks one GIF chain per field
   through 0x0026B320; each draws the 640x448 movie frame into a 224-line
   field. The odd field's sprite samples one source line lower (V 1.5, the even
   field's 0.5), which a TV cancels by showing that field half a line lower.
   Shown progressively both fields land on the same lines, so the movie shook a
   line every field. The odd field's sprite now samples the even field's lines. */
constexpr u32 kFmvOddFieldReturn = 0x0026B450u;     // the odd field's call
constexpr u32 kFmvOddSpriteUv = 0x1A4A0u;           // its chain (buffer + 0x40) to the sprite's UV; end UV 0x20 on
constexpr u32 kFieldLine = 16u << 16;               // one source line in UV's V (1/16 texel)

void FmvFieldKickOverride(lifted::Context& c) {
    // When native MPEG-2 video HLE is active, progressive 640x448 YUV420 frames
    // are presented directly to the GPU texture (Display::PresentYuv420), so
    // skip the 107 KB per-macroblock GIF upload and 224-line interlaced field
    // sprite kick entirely, while still signaling GIF DMA channel 2 completion
    // so AC2's DMAC2 handler (0x0026B470) pops voBuf and paces decoding at
    // 29.97 fps. Falls back to the emulated IPU + UV fix path when
    // PS2HOST_NATIVE_VIDEO=0 is set.
    if (ps2host::SceMpegNativeActive()) {
        ps2host::DmaChannelEnded(2);
        return;
    }
    if (u32(c.r[31]) == kFmvOddFieldReturn) {
        ps2host::Memory& mem = ps2host::GuestMemory();
        const u32 uv = u32(c.r[4]) + kFmvOddSpriteUv;
        // Only the packet as the player builds it (V 0x18 to 0x1C18): nothing else is touched.
        const u32 start = u32(mem.Read(uv, 4)), end = u32(mem.Read(uv + 0x20, 4));
        if (start >> 16 == 0x18 && end >> 16 == 0x1C18) {
            mem.Write(uv, start - kFieldLine, 4);
            mem.Write(uv + 0x20, end - kFieldLine, 4);
        }
    }
    F_0026B320(c);
}

/* The OPTION screen (0x00260360) stops BGM VOLUME at 1, which is still about
   5% of full scale for the streamed music. Pressing left at 1 now goes to 0,
   which the game's own volume maths turns into silence (#104). */
void OptionScreenOverride(lifted::Context& c) {
    ps2host::Memory& mem = ps2host::GuestMemory();
    const u32 gp = u32(c.r[28]);
    const u32 menu = u32(mem.Read(gp + 0xFFFFBCACu, 4));
    const u32 bgm_volume = u32(mem.Read(gp + 0xFFFFBB38u, 4)) + 0x201u;
    const bool left_at_one = mem.Read(bgm_volume, 1) == 1 && (mem.Read(0x003F8630u, 4) & 0x80) != 0 &&
                             mem.Read(menu + 0x3u, 1) == 0 && mem.Read(menu + 0x4325u, 1) == 0;  // not closing, no sub-screen
    F_00260360(c);
    if (!left_at_one || mem.Read(bgm_volume, 1) != 1) return;
    const u32 row = u32(mem.Read(menu + 0x4322u, 2));  // from 1; the item ids follow it
    if (mem.Read(menu + 0x4326u + row, 1) == 8) mem.Write(bgm_volume, 0, 1);  // 8 = BGM VOLUME
}

}  // namespace

void RegisterGameOverrides() {
    ps2host::Override(0x0026B320u, FmvFieldKickOverride, "AC2 FMV: both fields from the same lines (no shake)");
    ps2host::Override(0x00260360u, OptionScreenOverride, "AC2 options: BGM VOLUME goes down to 0");

    // Native MPEG-2 video HLE for AC2's Sony PS2 SDK 1.6 libmpeg (mpegstr):
    // AC2 keeps its own lifted sceMpegDemuxPssRing (0x0028DF48) + callbacks to
    // feed SDR Core 0 PCM and viBuf -> DMA ch4, while sceMpegGetPicture drains
    // DMA ch4 directly into the native Mpeg2Decoder and presents progressive
    // 640x448 YUV420 on the GPU. Always enabled for AC2 (PS2HOST_NATIVE_VIDEO=0
    // delegates every hook back to the lifted original + emulated ipu.cpp).
    ps2host::SessionSetting("native_video", "on");
    ps2host::RegisterSceMpegFunction("sceMpegInit", 0x0028EA78u);
    ps2host::RegisterSceMpegFunction("sceMpegCreate", 0x0028EAC8u);
    ps2host::RegisterSceMpegFunction("sceMpegDelete", 0x0028ED08u);
    ps2host::RegisterSceMpegFunction("sceMpegGetPicture", 0x0028ED48u);
    ps2host::RegisterSceMpegFunction("sceMpegGetPictureRAW8", 0x0028ED90u);
    ps2host::RegisterSceMpegFunction("sceMpegSetDecodeMode", 0x0028EE28u);
    ps2host::RegisterSceMpegFunction("sceMpegIsEnd", 0x0028EE60u);
    ps2host::RegisterSceMpegFunction("sceMpegIsRefIErr", 0x0028EE70u);
    ps2host::RegisterSceMpegFunction("sceMpegReset", 0x0028EE80u);
    ps2host::RegisterSceMpegFunction("sceMpegAddCallback", 0x0028EF28u);

    // The game's sound stack is four IOP modules: Sony's CSL MIDI sequencer
    // and hardware synth, the sdr driver, and From Software's FSIOPSND, which
    // drives them and streams the ADS music from the disc. They run natively
    // (sound/sound.h) on a native 48 kHz host audio mixer (sound/mixer.cpp),
    // the same to the EE; the game's SifLoadModule of them then loads nothing.
    // AC2_SOUND_SPU2=1 routes the native driver through the emulated SPU2 as an
    // A/B reference; AC2_SOUND_VM=1 runs the originals in the IOP interpreter
    // instead (iop_vm.h), in the order the game loads them.
    if (std::getenv("AC2_SOUND_VM")) {
        ps2host::iop::RunModule("MODMIDI.IRX");
        ps2host::iop::RunModule("MODHSYN.IRX");
        ps2host::iop::RunModule("SDRDRV.IRX");
        ps2host::iop::RunModule("FSIOPSND.IRX");
    } else {
        ac2::sound::RegisterNativeSound();
    }

    // Vulkan is the sole supported graphics backend for AC2 (ignores any legacy
    // renderer= entry in pc_settings.ini; PS2HOST_RENDERER still overrides for tests).
    ps2host::SessionSetting("renderer", "vulkan");

    // Fast disc loading is always enabled for AC2 (skips PS2 DVD seek/read pacing
    // in normal play; --virtual-time regression runs still keep console timing).
    ps2host::SetFastLoadingDefault(true);
    ps2host::SessionSetting("fast_loading", "on");

    // Compiled VU1 fast mode: drops dead MAC/STATUS flag tracking where no VU1
    // instruction can read it; checked byte-identical across all 47 mission frames
    // (--vu-exact keeps exact flags). Always enabled regardless of pc_settings.ini.
    ps2host::SetVuFastDefault(true);
    ps2host::SessionSetting("vu_fast", "on");

    // Built-in HD texture pack mod: neural/edge-aware GPU upscaler (4x/2x) with
    // mipmaps and anisotropic filtering; Tab toggles in-game, custom packs override.
    ps2host::texture_pack::SetUpscaleAvailable(true);

    ac2::RegisterControlOverrides();
    ac2::RegisterPromptOverrides();
    ac2::RegisterHdFontOverrides();
    ac2::RegisterCutsceneSkipOverrides();
    ac2::RegisterFastSaveOverrides();
    ac2::RegisterSaveImport();
    ac2::RegisterHighFpsOverrides();
    ac2::RegisterSpatialAudioOverrides();
    ac2::RegisterWidescreenOverrides();
    ac2::RegisterSettingsPanel();
    ac2::RegisterLauncher();
}
