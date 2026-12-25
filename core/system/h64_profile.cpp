// LAIKA 64 - per-game settings built into the emulator (see h64_profile.h).

#include "h64_profile.h"
#include "h64_system.h"
#include "../common/h64_log.h"
#include <string.h>

struct GameProfile
{
    const char *code;   // game code without the region letter
    const char *name;
    u32 flags;
};

static const GameProfile s_profiles[] = {
    // Late display list parse: Conker's cutscenes 50 -> 60 VI/s. SM64, MK64
    // and Majora's Mask rewrite their display lists right after a task ends:
    // never on for a game without a console check.
    { "NFU", "Conker's Bad Fur Day", H64_GP_LATE_PARSE },
    // Each player's view is drawn with a scissor wider than the view: the
    // microcode's viewport rejection and guard band clipping keep them apart.
    // Its trackside screens (Luigi Raceway, Wario Stadium...) show the race:
    // the CPU copies part of the frame on screen into their texture, a frame
    // only the GPU held (a black rectangle). The shown frame goes back to RDRAM.
    { "NKT", "Mario Kart 64", H64_GP_VIEWPORT_CLIP | H64_GP_FRAME_TO_RDRAM },
    // Textures and palettes kept where small images were drawn earlier.
    { "NMQ", "Paper Mario", H64_GP_CPU_WRITTEN },
    // A null pointer read at boot with the HLE boot: the game stopped. Its
    // sprites and backgrounds use S2DEX 1.06 (LLE: ~11 VI/s on the console),
    // whose tasks start from the default other modes.
    // Also: when Yoshi moves, the scenery is redrawn every frame into three
    // 336-wide 8-bit images (16x16 texture tiles) then loaded ~200 times as
    // textures: drawn by the GPU, each load copied a piece back (~120 copy
    // backs a frame, 12-23 VI/s). The software RDP draws them in memory
    // instead (~38000 pixels a frame), nothing to copy back.
    { "NYS", "Yoshi's Story", H64_GP_IPL3_BOOT | H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT | H64_GP_SOFT_8BIT },
    // Relies on the microcode's default other modes (texture conversion):
    // grey courses. Keeps its course picture in a full-size image and copies the
    // frame into narrow strips: copying those strips back garbled the HUD,
    // and no copy back at all left the course black once the camera stops.
    { "NMF", "Mario Golf", H64_GP_OTHERMODE_INIT | H64_GP_COPY_BACK_FULL | H64_GP_FRAME_TO_RDRAM },
    // Missing players and net with copy backs; right without. Also: what it
    // draws into its depth image (0x400) as colour is left out (Xenos
    // colour_is_depth): ~100 changes of image a frame in matches, 20-33 VI/s.
    { "NM8", "Mario Tennis", H64_GP_NO_COPY_BACK },
    // Never sets the texture conversion either (F3DLX 1.23): its legal
    // screens' 32-bit letters were read as YUV, almost invisible.
    { "N22", "Ready 2 Rumble Boxing: Round 2", H64_GP_OTHERMODE_INIT },
    // Its map and menus are S2DEX2 2D objects: on the LLE RSP ~100 ms a frame.
    { "NSQ", "StarCraft 64", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT },
    // Its menus read the frame back in small pieces (~500 copy backs a
    // frame, 1-12 VI/s in Xenia): one whole copy instead, 60 VI/s.
    { "NBO", "Bottom of the 9th", H64_GP_COPY_BACK_WHOLE },
    // Loads its textures from memory where the intro's 640x480 frames were:
    // copying those old frames back over them drew the snow canyons black.
    { "NRS", "Star Wars: Rogue Squadron", H64_GP_COPY_BACK_SAME_WIDTH },
    // Never sets the texture conversion (F3DEX2 2.08): its textures were
    // read as YUV, a grey picture.
    { "NXO", "Cruis'n Exotica", H64_GP_OTHERMODE_INIT },
    // Its rink and crowd are 32-texel textures repeated over 512x512 masks:
    // ~35 textures of 1 MB a frame, more than the 24 MB texture arena holds,
    // so every frame decoded them again (~750 ms a frame in Xenia, 1 VI/s).
    { "NHO", "NHL Blades of Steel '99", H64_GP_BIG_TEX_POOL },
    // Copies its background into the frame's memory through 512-pixel
    // images with copy-mode rectangles, then draws in a 328-pixel frame at
    // the same address (one slot for both showed horizontal streaks).
    { "NRE", "Resident Evil 2", H64_GP_RDRAM_COPY | H64_GP_SLOT_BY_WIDTH },
    // Reads its background back six lines at a time (~40 copy backs a frame,
    // ~47 VI/s in a match): one whole copy instead, 60 VI/s. Draws the capsule
    // Mario throws into the frame with the CPU (H64_GP_CPU_SPRITES).
    { "NN6", "Dr. Mario 64", H64_GP_COPY_BACK_WHOLE | H64_GP_CPU_SPRITES },
    // The magnifying glass on the character select enlarges what is on
    // screen: it reads the frame shown with the CPU (empty without).
    // Both also need each task to start from the microcode's default other
    // modes: a 2D title card sets the depth source to the primitive's, the
    // real microcode drops it at the next task and the HLE kept it, so the
    // whole 3D was drawn at one depth (0x7FFF), a mesh of triangles through
    // the walls on the console until a state load reset the modes.
    { "ND3", "Castlevania", H64_GP_FRAME_TO_RDRAM | H64_GP_OTHERMODE_INIT },
    // Its intro fades compose the frame with the CPU in another image.
    { "ND4", "Castlevania: Legacy of Darkness", H64_GP_FRAME_TO_RDRAM | H64_GP_OTHERMODE_INIT },
    // Draws Link into a 64-pixel image at the start of its 320-pixel frame on
    // the pause screens and copies his pixels with the CPU (noise without;
    // one slot for both widths showed the pause screens small in a corner).
    { "CZL", "The Legend of Zelda: Ocarina of Time", H64_GP_SMALL_TO_RDRAM | H64_GP_SLOT_BY_WIDTH },
    { "NZL", "The Legend of Zelda: Ocarina of Time", H64_GP_SMALL_TO_RDRAM | H64_GP_SLOT_BY_WIDTH },
    // ROM hacks keep the game code. Some made on the old PC emulators DMA
    // from odd ROM addresses and expect the data from that byte (SM64 Last
    // Impact's MIO0 blocks: a black screen after the title). SM64 itself
    // never does. Some also run into enabled FPU exceptions the old
    // emulators never raised (Sunshine Secret Book 64: 0 times an infinite
    // distance at its star doors, the game stopped); SM64 itself never traps.
    // Super Mario 64 Land's own code leaves the stack only 4-byte aligned,
    // then saves FPU registers with SDC1 (an address error on the console;
    // the PC emulators it was made on write the two words): the game thread
    // stopped near 1-3's rail platforms (GitHub issue #8). Super Mario
    // Odyssey 64 adds two floats' bit patterns with ADD (0x802ACF8C) and
    // overflows: the game thread stopped in Cap Kingdom (GitHub issue #10).
    { "NSM", "Super Mario 64", H64_GP_PI_ODD_CART | H64_GP_FPU_NO_TRAPS | H64_GP_LAX_ALIGN64 | H64_GP_NO_OV_TRAP },
    // Fonts and palettes live in memory once drawn into as a colour image
    // (Vigilante 8: 360-wide image at 0x377EC0, palettes and fonts from
    // 0x397400; 2nd Offense: 320-wide at 0x3B6DC0, font at 0x3BD5C8). Loads
    // there copied the GPU's picture back over them: 2nd Offense's PRESS START
    // came out as dark stripes (GitHub issue #4). Vigilante 8's title text
    // and some picture tiles (YUV) are still missing for another reason.
    { "NV8", "Vigilante 8", H64_GP_COPY_BACK_SAME_WIDTH },
    { "NVG", "Vigilante 8: Second Offense", H64_GP_COPY_BACK_SAME_WIDTH },
    // A 10-pixel border around the picture: scissor x 10-309, the border
    // painted by fills from the edges. In 16:9 widescreen both moved towards
    // the centre and the scene stayed boxed at 4:3 (GitHub issue #2).
    // Swaps the VI to a buffer before the deferred renderer has drawn its
    // new frame there: every other VI showed that buffer's frame from two
    // frames before (shown order 600, 598, 602, 600...), the picture
    // jerking back while moving. Its camera reads the depth image with the
    // CPU (pc 80700BB8, around Kong) to tell whether he is hidden: the GPU
    // keeps the depth, RDRAM held stale values and the camera moved in and
    // out in a loop, even with Kong standing still; its depth clears now
    // fill RDRAM too.
    { "NDO", "Donkey Kong 64", H64_GP_WS_BORDER | H64_GP_NO_OLD_FRAME | H64_GP_DEPTH_FILL_RDRAM },
    // Its intro draws 560-wide 32-bit frames at 0x234A00 and 0x31A500; the
    // game then keeps textures there. Loads of them (1 texel wide) copied the
    // stale intro frame back over them: ~400 copy backs a frame in the attract
    // race (0.5 VI/s in Xenia) and a black screen.
    { "NRR", "Roadsters Trophy", H64_GP_COPY_BACK_SAME_WIDTH },
    // Keeps textures inside the guessed extent of a 640-wide image at
    // 0x2D4000: ~600 copy backs a frame once in game (1 VI/s in Xenia, the
    // first room's door and Mega Man black); without them 60 VI/s, textured.
    { "NM6", "Mega Man 64", H64_GP_COPY_BACK_SAME_WIDTH },
    // Smash Remix (a hack with the same code) loads character textures from
    // memory its intro screens drew into: copied back, the old frames
    // replaced them (Sonic dark with black stripes, his stock icons blue
    // bars) until a state load dropped the frames. The original game made
    // no copy back from its character select to a match.
    { "NAL", "Super Smash Bros.", H64_GP_COPY_BACK_SAME_WIDTH },
    // HAL's too, the same way: its battles' Pokemon textures lie where its
    // 640x480 menu frames were, and their loads copied those old frames back
    // over them (white models, 20-27 copy backs a frame: 30-48 VI/s). Its
    // small pictures are drawn by the software RDP (H64_GX_SOFT_SMALL), with
    // depth: the depth clears go to RDRAM too, where that RDP reads them.
    { "NPO", "Pokemon Stadium", H64_GP_COPY_BACK_SAME_WIDTH | H64_GP_DEPTH_FILL_RDRAM },
    // Calls osContInit before its timers exist: a cold boot with Count near
    // 0 armed a timer there and read a null pointer (nothing on screen).
    { "NBX", "BattleTanx", H64_GP_BOOT_TIME },
    // Same race: with Count near 0 its osContInit waits 0.5 s for the
    // controllers while another thread writes the EEPROM through libultra's
    // timer queue, which osContInit creates last: a null thread queue, the
    // game stopped after 16 frames (black screen).
    // Its 400-wide frames are 448 lines tall: the GPU renderer takes the
    // height from the scissor (only the top part showed, zoomed in).
    { "NIJ", "Indiana Jones and the Infernal Machine", H64_GP_BOOT_TIME | H64_GP_TALL_FRAME },
    // 6106: with the HLE boot only its sound ran, never a graphics task.
    { "NCW", "Cruis'n World", H64_GP_IPL3_BOOT },
    // With the HLE boot, whole parts of rooms were missing depending on the
    // camera (Banjo's house: rug, floor, bed and armchair gone towards the
    // fireplace; the LLE microcode drew the same, so the game chose them):
    // it relies on something the real IPL3 leaves behind. V1 (mupen64plus)
    // and the real IPL3 boot draw the whole room.
    { "NBK", "Banjo-Kazooie", H64_GP_IPL3_BOOT },
    // S2DEX2 2D objects (rectangles, sprites, texture loads) in the graphics
    // HLE with the S2DEX 1.x code; those tasks ran on the LLE RSP.
    { "NBV", "Bomberman 64: The Second Attack!", H64_GP_S2DEX1 },
    // Its dialogue boxes (G_OBJ_MOVEMEM) sent the tasks to the LLE RSP; the
    // same images with the HLE (h64test, 4000 frames from boot).
    { "NOB", "Ogre Battle 64: Person of Lordly Caliber", H64_GP_S2DEX1 },
    { "NDE", "Destruction Derby 64", H64_GP_S2DEX1 },
    // Never sets the texture filter and relies on the microcode's default
    // other modes at each task: from 0 its textures were read as YUV (dark,
    // black ground and trees).
    { "NSV", "Space Station Silicon Valley", H64_GP_OTHERMODE_INIT },
    // Same: grey textures in the levels (its HUD thermometer, banners).
    { "NTT", "Tonic Trouble", H64_GP_OTHERMODE_INIT },
    // Same (h64test --gameflags 10 against no profile, then the LLE RSP):
    // Gex's floors and HUD, Bust-A-Move 2's menu pictures, Clay Fighter's
    // ground, Doom 64's menu icons, Elmo's grey logos.
    { "NX2", "Gex 64: Enter the Gecko", H64_GP_OTHERMODE_INIT },
    { "NBU", "Bust-A-Move 2", H64_GP_OTHERMODE_INIT },
    { "NC2", "Clay Fighter: Sculptor's Cut", H64_GP_OTHERMODE_INIT },
    { "NDM", "Doom 64", H64_GP_OTHERMODE_INIT },
    { "NEL", "Elmo's Letter Adventure", H64_GP_OTHERMODE_INIT },
    { "NSP", "Superman", H64_GP_OTHERMODE_INIT },   // its title pictures came out grey
    // Sets the primitive depth source for a few draws and leaves it set at
    // the end of a task: with no reset, the next frames drew everything at
    // depth 0 and the first surface drawn won (Jim hidden on the Xbox, HUD
    // missing with the software RDP). GitHub issue #7.
    { "NJM", "Earthworm Jim 3D", H64_GP_OTHERMODE_INIT },
    // Relies on the default perspective-corrected textures: without them the
    // balls' round outline came out as squares.
    { "NVR", "Virtual Pool 64", H64_GP_OTHERMODE_INIT },
    // Copies the frame on screen with the CPU into another image the VI
    // shows while a level loads: that frame is only on the GPU (noise).
    { "NFF", "Fighting Force 64", H64_GP_KEEP_SHOWN },
    // Its animated 24x24 32-bit textures are declared with 256x256 masks: each
    // was decoded as 65536 texels and again every frame (30-35 VI/s in races).
    { "NML", "Mickey's Speedway USA", H64_GP_MASK_TO_TILE },
    // Its intro video is a 320 x 480 interlaced frame (the VI line steps two
    // image lines): its top half was shown stretched over the screen.
    { "NEP", "Star Wars Episode I: Racer", H64_GP_TALL_FRAME },
    // Its backgrounds and sprites are filtered rectangles drawn 1:1 with an
    // alpha test, over magenta transparent texels: the N64 samples whole
    // texels there, a higher resolution filtered magenta into their edges.
    // Started from the ROM list, its game background lies where its menu
    // frames were drawn: ~400 copy backs a second wrote those old frames
    // over it (stone menu texture in the scene, 14 VI/s in Xenia, sound
    // cuts); after a state load (slots dropped) it was right. It never
    // samples its frames: no copy backs, 60 VI/s.
    { "NRI", "The New Tetris", H64_GP_RECT_POINT | H64_GP_NO_COPY_BACK },
    // Its scene data goes where its 640x480 logo frames were: a texture load
    // from that data copied the old black frame back over it, a null object
    // list took the main thread down (address error at 80025984) and the RSP
    // waited for it for good: stuck after the logos. Its frames are 320 x 480
    // (scissor), shown through the VI's Y scale: see H64_GX_TALL_SCISSOR.
    { "NWO", "World Driver Championship", H64_GP_NO_COPY_BACK },
    // Fast3D with no name string (now drawn here, ~20 ms a frame on the LLE
    // RSP before): its tasks rely on the default other modes (texture
    // conversion), else its panels' texel alpha came out as YUV.
    { "NT6", "Tetris 64", H64_GP_OTHERMODE_INIT },
    // Alpha test against 0 with alpha = texel alpha * fog factor: the cars,
    // the road and near scenery (no fog) vanished on the Xbox. GitHub issue #7.
    { "NHW", "Hot Wheels Turbo Racing", H64_GP_ALPHA_REF0_PASS },
    // Stopped after its first logo with the graphics worker: a task that
    // keeps the RSP busy 200000 cycles or more (the worker's 400000) and the
    // game never starts another one (host: h64test --async 200000).
    { "NCS", "S.C.A.R.S.", H64_GP_SHORT_GFX_TASK },
    // Writes its display list while the RSP runs it: the list branches to
    // itself until the CPU writes more. The HLE ran into it and left every
    // such task to the LLE RSP (~12 M RSP instructions a second). The lists
    // are parsed on the CPU thread (~31 waits a frame in game) and each part
    // is drawn on the graphics worker (h64_hle.cpp stream_submit).
    { "NGX", "Gauntlet Legends", H64_GP_GFX_STREAM },
    // S2DEX 1.07 for its pictures and pieces (LLE before: garbled on the
    // console's renderer), tasks from the default other modes.
    { "NMT", "Magical Tetris Challenge", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT },
    // S2DEX2 2D objects (G_OBJ_LOADTXTR 05 and the rest) went to the LLE RSP:
    // Kirby's menus and stage screens 7-10 VI/s in Xenia (53-61 with this),
    // Command & Conquer's briefings 6-7 (35-60). V-Rally 99 (G_OBJ_MOVEMEM
    // DC) also keeps textures inside a 640-wide image's guessed extent:
    // ~40 copy backs a frame once its 2D objects are drawn here.
    { "NK4", "Kirby 64: The Crystal Shards", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT },
    { "NCC", "Command & Conquer", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT },
    { "NVL", "V-Rally Edition 99", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT | H64_GP_COPY_BACK_SAME_WIDTH },
    // S2DEX 1.07 (Puzzle League, Star Soldier) and 1.03 (GT 64) went to the
    // LLE RSP. Star Soldier also keeps textures inside a wide image's guessed
    // extent: ~600 copy backs a frame in its stages (dark garbled floor,
    // 12-20 VI/s in Xenia); without them right and 60 VI/s.
    { "NPN", "Pokemon Puzzle League", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT },
    { "NS6", "Star Soldier: Vanishing Earth", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT | H64_GP_COPY_BACK_SAME_WIDTH },
    { "NGC", "GT 64: Championship Edition", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT },
};

// Options with no bit left in the flags above, set by h64_apply_game_profile.
enum { H64_GX_SOFT_TINY = 1, H64_GX_TALL_SCISSOR = 2, H64_GX_SOFT_SMALL = 4, H64_GX_COPY_LATE = 8, H64_GX_COPY_SYNC = 16,
       H64_GX_DEPTH_DROP = 32, H64_GX_FILL_RAM = 64, H64_GX_RDRAM_BOOT = 128, H64_GX_NO_LOAD_COPY = 256,
       H64_GX_CPU_OVER_GPU = 512, H64_GX_WIDE_240 = 1024, H64_GX_RSP_FAST = 2048, H64_GX_LIBDRAGON_HLE = 4096 };
                                                       // options.gfxSoftTiny, gfxTallScissor, gfxSoftSmall, gfxCopyBackLate,
                                                       // gfxCopyBackSync, gfxDepthDrawDrop, gfxFillOnlyRam, gfxRdramAtBoot,
                                                       // gfxNoLoadCopy, gfxCpuOverGpu, gfxWide240, rspFast, libdragonHle
struct GameExtra { const char *code; u32 extra; };
static const GameExtra s_extras[] = {
    // Each character's shaded palette is drawn into a 16x1 image, then loaded
    // with LOAD_TLUT: drawn by the GPU, each load waited for the GPU and copied
    // it back (~10 a frame; Peach's castle in the prologue ran at ~20 VI/s).
    // The software RDP draws them in memory instead: nothing to copy back.
    { "NMQ", H64_GX_SOFT_TINY },
    // Draws 480 lines into its 320-wide frames and the VI shows them at half
    // scale: as 320 x 240 images, the bottom half of the screen was black.
    { "NWO", H64_GX_TALL_SCISSOR },
    // Draws its Pokemon's portraits (the boxes beside the HP), the Game Pak
    // Check's slots and the menu's pictures into small images (128 and 172
    // pixels wide) the CPU then reads: from the GPU, never copied for it, they
    // were noise; copied back each time it left them, 30 VI/s in battles.
    // The software RDP draws them in RDRAM, as the console.
    { "NPO", H64_GX_SOFT_SMALL },
    // Pokemon Snap draws 8 images 8 pixels wide each frame (21F1C0-21F4C0): with
    // its 2 frames, more than the GPU's 8 slots - the frame to show was dropped
    // and came out black (flicker). In RDRAM by the software RDP, as the console.
    { "NPF", H64_GX_SOFT_SMALL },
    // Conker's Bad Fur Day draws an 8-bit 64x240 image each frame (its
    // character's shadow, ~1300 triangles) and loads it as a texture. Copied
    // back, each load waited for the GPU to drain (~4 ms) and the CPU for the
    // graphics worker (~11 ms a frame, 36-40 VI/s in its levels). Its copy is
    // now the previous frame's, read without waiting. (The software RDP took
    // 16 ms a frame for it; with every image under 320 wide, its intro screens
    // too, ~139 ms a frame.)
    { "NFU", H64_GX_COPY_LATE },
    // Mario Golf keeps its course's background as a picture and its depth
    // (at 2EA000), and copies both in strips each frame: the depth into its
    // depth image, which waited for the GPU every frame for nothing (our depth
    // is the GPU's; ~40 VI/s while aiming). At a swing the CPU copies the
    // frame shown into the depth picture's memory, in 64x32 blocks, and turns it
    // over as a card: the GPU's copy of that image, only ever cleared, made the
    // card white. The frame shown goes to RDRAM (FRAME_TO_RDRAM above).
    { "NMF", H64_GX_DEPTH_DROP | H64_GX_FILL_RAM },
    // Its intro movie is decoded by an RSP task straight into the frames the VI
    // shows, with no RDP drawing: black for 600 VIs (~30 s at its speed there).
    // GitHub issue #11. In a match played from boot (right from a state loaded
    // at boot) its boards and background were black: their loads read GPU
    // images the renderer had only cleared. Without copy backs right, 60 VI/s
    // (not H64_GP_NO_COPY_BACK: it leaves out what is drawn while the colour
    // image is the depth image's, as this game's boards are).
    { "NPN", H64_GX_RDRAM_BOOT | H64_GX_NO_LOAD_COPY },
    // Killer Instinct Gold (GitHub issue #18): loads its arenas' backgrounds (strips of 240 x 8) into memory it drew
    // frames in before; those images were still taken as the GPU's, copied back over the backgrounds at every load -
    // the Helipad's city as lines of light, the jungle's sky grey or black - 1221 copies a second (the CPU at 99 %,
    // 55 VI/s even paused). Loading a state, which forgets the GPU's images, set it right. Its loads never read a picture
    // the GPU drew: no copy back for them (as Pokemon Puzzle League's; the CPU-over-GPU check of Halo 64 does not reach
    // the graphics worker's snapshots).
    { "NKI", H64_GX_NO_LOAD_COPY },
};

// Homebrew built with libdragon keeps its generic game code ("NED"): told apart by the start of the header's name.
struct NamedExtra { const char *code; const char *name; u32 extra; };
static const NamedExtra s_namedExtras[] = {
    // Halo 64 (github.com/JackTulli/halo-64; its multiplayer, campaign, Custom Edition and online cartridges): puts
    // its frames and then its heap and HUD sprites in the same memory. A sprite loaded from where a frame was drawn
    // copied that old frame back over them: malloc's headers became pixels (a crash at every map's start).
    // Its matches show a 640 x 240 display (not interlaced): as 640 x 480 images, the top half of the screen only.
    // Everything on the RSP is LLE (libdragon, tiny3d): ~460 ms a frame in a match with the pipeline model.
    { "NED", "HALO ", H64_GX_CPU_OVER_GPU | H64_GX_WIDE_240 | H64_GX_RSP_FAST | H64_GX_LIBDRAGON_HLE },
};

static void apply_idle_yield(H64System *sys);

u32 h64_game_profile(const char *gameCode, const char **name)
{
    u32 i;
    if (name) *name = NULL;
    if (!gameCode) return 0;
    for (i = 0; i < sizeof(s_profiles) / sizeof(s_profiles[0]); i++)
        if (!memcmp(gameCode, s_profiles[i].code, 3))
        {
            if (name) *name = s_profiles[i].name;
            return s_profiles[i].flags;
        }
    return 0;
}

void h64_apply_game_profile(H64System *sys)
{
    const char *name;
    u32 f = h64_game_profile(sys->rom.gameCode, &name), i, extra = 0;
    h64_apply_profile_flags(sys, f);
    apply_idle_yield(sys);
    for (i = 0; i < sizeof(s_extras) / sizeof(s_extras[0]); i++)
        if (!memcmp(sys->rom.gameCode, s_extras[i].code, 3)) extra = s_extras[i].extra;
    for (i = 0; i < sizeof(s_namedExtras) / sizeof(s_namedExtras[0]); i++)
        if (!memcmp(sys->rom.gameCode, s_namedExtras[i].code, 3) &&
            !strncmp(sys->rom.name, s_namedExtras[i].name, strlen(s_namedExtras[i].name)))
        {
            extra = s_namedExtras[i].extra;
            if (!name) name = sys->rom.name;
        }
    sys->options.gfxSoftTiny = (extra & H64_GX_SOFT_TINY) != 0;
    sys->options.gfxTallScissor = (extra & H64_GX_TALL_SCISSOR) != 0;
    sys->options.gfxSoftSmall = (extra & H64_GX_SOFT_SMALL) != 0;
    sys->options.gfxCopyBackLate = (extra & H64_GX_COPY_LATE) != 0;
    sys->options.gfxCopyBackSync = (extra & H64_GX_COPY_SYNC) != 0;   // no copy of the frame before even when copied every frame
    sys->options.gfxDepthDrawDrop = (extra & H64_GX_DEPTH_DROP) != 0;
    sys->options.gfxFillOnlyRam = (extra & H64_GX_FILL_RAM) != 0;
    sys->options.gfxRdramAtBoot = (extra & H64_GX_RDRAM_BOOT) != 0;
    sys->options.gfxNoLoadCopy = (extra & H64_GX_NO_LOAD_COPY) != 0;
    sys->options.gfxCpuOverGpu = (extra & H64_GX_CPU_OVER_GPU) != 0;
    sys->options.gfxWide240 = (extra & H64_GX_WIDE_240) != 0;
    sys->options.rspFast = (extra & H64_GX_RSP_FAST) != 0;
    sys->options.libdragonHle = (extra & H64_GX_LIBDRAGON_HLE) != 0;
    if (name) H64_INFO("[profile] %s: flags %X%s", name, f, extra ? " (+ extra options)" : "");
}

// Idle threads that call osYieldThread in a loop instead of spinning (found
// by their shape when not listed: auto_yield_loop, h64_jit_gen.cpp): when
// no other thread is ready, the recompiler lets the time pass up to the next
// event there (h64_jit.cpp). The loop's head and where __osRunQueue lives.
struct IdleYield { const char *code; u32 pc, runQueue; };
static const IdleYield s_idleYield[] = {
    // ~190 instructions a turn, 2700 turns a frame in its logos and menus
    // (COP0 moves, an ERET, MI_INTR_MASK writes): 34 VI/s on the console.
    { "NIJ", 0x40036DA0u, 0x000479F8u },
    // Quake 64's for (;;) osYieldThread(): every spare cycle went round
    // osYieldThread and the dispatcher (60% of the samples), the CPU at 99%
    // and 46 VI/s. The loop is at the same place in both; the queue is not.
    { "NQKE", 0x80048FF0u, 0x000706C8u },
    { "NQKP", 0x80048FF0u, 0x000706E8u },
};

// Loops that only read Count until enough time has passed (frame limiters)
// or poll a message queue: the recompiler moves time on there (h64_jit.cpp).
// The loop's head, the most CPU cycles skipped at a time (0: up to the next
// event), the physical address of the queue (skipped only while empty).
struct CountWait { const char *code; u32 pc, step, queue; };
static const CountWait s_countWait[] = {
    // while (osGetCount() - start < limit) {}: half of the CPU time in
    // game, 42-44 VI/s on the console.
    { "NFF", 0x80022948u, 4096, 0 },
    // Its intro and menus poll a queue with osRecvMesg(NOBLOCK) (interrupts
    // off and on each turn): 23 ms of CPU a frame, 42 VI/s on the console.
    { "NVR", 0x800062ACu, 0, 0x00271C78u },
};

// Games that keep the CPU busy every frame (no idle loop to skip): fewer
// instructions a frame, so the emulator keeps 60 VI/s and the sound its pitch,
// the game's own frame rate a little lower in its busiest moments.
struct GameCpi { const char *code; u32 cpi; };
static const GameCpi s_gameCpi[] = {
    // Every sample spread over its own code (no loop above 3%), 781k
    // instructions a frame, 70k triangles a second: 46-48 VI/s at cpi 2.
    { "NPD", 3 },
    // Perfect Dark's engine: 620k instructions a frame, 200k triangles a second, 55-58 VI/s at cpi 2.
    { "NGE", 3 },
    // Its battles step once a drawn frame: 765k instructions a frame (no idle
    // loop), a new frame every VI at cpi 2 - about twice the console's speed
    // (GitHub issue #11). At 4: 390k a VI, a frame every second VI.
    { "NCC", 4 },
};

// Dinosaur Planet: 12.5 ms a frame, some of 18-20 ms - each shown a refresh late and the next 4 ms after it
// (20-51 of them in 2 s, a stutter at 60 FPS); with a frame in reserve, none.
static const char *const s_frameReserve[] = { "NDP" };

int h64_game_frame_reserve(const char *gameCode)
{
    u32 i;
    if (!gameCode) return 0;
    for (i = 0; i < sizeof(s_frameReserve) / sizeof(s_frameReserve[0]); i++)
        if (!memcmp(gameCode, s_frameReserve[i], 3)) return 1;
    return 0;
}

// Games with a 16:9 option of their own (LaunchBox's N64 widescreen list),
// only those that keep it in their save: one that forgets it each start
// (Donkey Kong 64, The World Is Not Enough) stays with the player's choice,
// and letterbox modes (Turok 2/3, South Park...) are not anamorphic.
static const char *const s_wsOwnCode[] = {
    "NGE",   // GoldenEye 007: pause, 4th watch screen, Ratio 16:9, Screen Full
    "NPD",   // Perfect Dark: Options > Video, Ratio 16:9, Screen Full
    "NB7",   // Banjo-Tooie: Settings, Wide-Screen Mode on
    "NJF",   // Jet Force Gemini: Options, the <--> icon
};

// The same by CRC (header 0x10/0x14, Project64.rdb): games whose code the
// table above cannot be sure of, and ROM hacks patched to 16:9.
struct WsCrc { u32 crc1, crc2; };
static const WsCrc s_wsOwnCrc[] = {
    { 0xFA8C4571, 0xBBE7F9C0 }, { 0xDED0DD9A, 0xE78225A7 },   // Mickey's Speedway USA (U), (E): Options, Wide-Screen [16:9]
    { 0x94EDA5B8, 0x8673E903 }, { 0xD89E0E55, 0xB17AA99A },   // Starshot (U), (E): pause > Video Settings, 16/9 Ratio
    { 0x6C287C1D, 0x509D5897 },   // Super Mario 64 (U) (Widescreen Patch)
    { 0x8E3C1049, 0xBD8DB4B6 },   // Super Mario 64 (Widescreen Hack by gamemasterplc) (U)
    { 0x85A772F1, 0xD5E7CDCA },   // Super Mario 64 60FPS V2 Widescreen (U)
    { 0xC40C4337, 0x9CFD8808 },   // Super Mario 64 - Arguably Better Edition R3.1 (Widescreen)
    { 0x53F8977C, 0x56468F88 }, { 0x8EDD2B56, 0xF86B3A6A },   // Another Mario Adventure v1.7, v1.10 (Widescreen)
    { 0x8A7C1B38, 0xA127C514 }, { 0xE28731A3, 0x46891D21 }, { 0xE2873C43, 0x0CCDB9AC },   // Super Show 64 v1.0-1.2 (Widescreen)
};

// Mario Kart 64 (U): the perspective's aspect at 0x80150148 (float, high
// half), TASVideos' "16:9 Anamorphic Widescreen" code: 4:3 (1.33, 1/3/4
// players) to 1.75, the 2-player views (2.67) to 3.5. Written only over the
// 4:3 value (and back only over the 16:9 one), so another use of that word is left alone.
#define MK64U_CRC1 0x3E5055B6u
#define MK64U_CRC2 0x2E92DA52u
#define MK64U_ASPECT 0x150148u

// Super Smash Bros. (U): Smash Remix's Widescreen.asm (Danny_SsB's) on the
// original, in its matches only: the camera's aspect stored at a match's
// start (lw t4,0xC(t3) at 0x8010D8D0, read from a 4:3 table) set to 1.82
// (lui t4,0x3FE9), and the 4:3 value stored over it later (swc1 f10,0x24(s1)
// at 0x8010D9B4) left out. That code runs once, right after a match loads it
// from the cartridge: patched in the ROM (as Smash Remix does: every load
// brings it) and in RDRAM when it is there. Written over the original
// instructions only (back over the patched ones); the recompiler told.
#define SSBU_CRC1 0x916B8B5Bu
#define SSBU_CRC2 0x780B85A4u
struct WsWord { u32 addr, rom, orig, patched; };
static const WsWord s_ssbWide[] = {
    { 0x10D8D0, 0x890D0, 0x8D6C000C, 0x3C0C3FE9 },
    { 0x10D9B4, 0x891B4, 0xE62A0024, 0x00000000 },
};

// Replaces the word at `p` (big-endian) when it is `from`: 1 if it was.
static int ws_word(u8 *p, u32 from, u32 to)
{
    if (((u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]) != from) return 0;
    p[0] = (u8)(to >> 24); p[1] = (u8)(to >> 16); p[2] = (u8)(to >> 8); p[3] = (u8)to;
    return 1;
}

int h64_game_widescreen(const H64System *sys)
{
    u32 i;
    if (sys->rom.crc1 == MK64U_CRC1 && sys->rom.crc2 == MK64U_CRC2) return H64_WS_CODE;
    if (sys->rom.crc1 == SSBU_CRC1 && sys->rom.crc2 == SSBU_CRC2) return H64_WS_CODE;
    for (i = 0; i < sizeof(s_wsOwnCode) / sizeof(s_wsOwnCode[0]); i++)
        if (!memcmp(sys->rom.gameCode, s_wsOwnCode[i], 3)) return H64_WS_OWN;
    // Smash Remix (any version, "SMASH REMIX" / "REMIX EXTRA" on Super Smash Bros.' code): its own Widescreen
    // toggle (Widescreen.asm: the matches' camera wider, the menus kept at 4:3), saved with its settings.
    if (!memcmp(sys->rom.gameCode, "NAL", 3) && strstr(sys->rom.name, "REMIX")) return H64_WS_OWN;
    for (i = 0; i < sizeof(s_wsOwnCrc) / sizeof(s_wsOwnCrc[0]); i++)
        if (sys->rom.crc1 == s_wsOwnCrc[i].crc1 && sys->rom.crc2 == s_wsOwnCrc[i].crc2) return H64_WS_OWN;
    return H64_WS_NONE;
}

int h64_game_widescreen_hint(const H64System *sys)
{
    static const struct { const char *code; int hint; } byCode[] = {
        { "NGE", H64_WSH_GOLDENEYE }, { "NPD", H64_WSH_PERFECT_DARK }, { "NB7", H64_WSH_BANJO_TOOIE }, { "NJF", H64_WSH_JET_FORCE }
    };
    const u32 c1 = sys->rom.crc1;
    u32 i;
    if (!h64_game_widescreen(sys)) return H64_WSH_NONE;
    if (c1 == MK64U_CRC1) return H64_WSH_MK64;
    if (c1 == SSBU_CRC1) return H64_WSH_SSB;
    if (!memcmp(sys->rom.gameCode, "NAL", 3)) return H64_WSH_REMIX;
    for (i = 0; i < sizeof(byCode) / sizeof(byCode[0]); i++)
        if (!memcmp(sys->rom.gameCode, byCode[i].code, 3)) return byCode[i].hint;
    if (c1 == 0xFA8C4571 || c1 == 0xDED0DD9A) return H64_WSH_MICKEY;
    if (c1 == 0x94EDA5B8 || c1 == 0xD89E0E55) return H64_WSH_STARSHOT;
    return H64_WSH_ROM;   // a ROM patched to 16:9
}

void h64_widescreen_frame(H64System *sys, int on)
{
    static u32 s_logged;
    u8 *p;
    u32 from, to, i;
    if (sys->rom.crc1 == SSBU_CRC1 && sys->rom.crc2 == SSBU_CRC2)
    {
        for (i = 0; i < sizeof(s_ssbWide) / sizeof(s_ssbWide[0]); i++)
        {
            const WsWord *w = &s_ssbWide[i];
            from = on ? w->orig : w->patched;
            to = on ? w->patched : w->orig;
            if (w->rom + 4 <= sys->rom.size && ws_word(sys->rom.data + w->rom, from, to) && !i)
                H64_INFO("[ws] Super Smash Bros.: widescreen %s (ROM)", on ? "on" : "off");
            if (ws_word(sys->rdram + w->addr, from, to))
            {
                h64_jit_notify_write(sys, w->addr, 4);
                if (!i) H64_INFO("[ws] Super Smash Bros.: widescreen %s (RDRAM)", on ? "on" : "off");
            }
        }
        return;
    }
    if (sys->rom.crc1 != MK64U_CRC1 || sys->rom.crc2 != MK64U_CRC2) return;
    p = sys->rdram + MK64U_ASPECT;
    from = (u32)p[0] << 8 | p[1];
    if (on) to = from == 0x3FAA ? 0x3FDF : from == 0x402A ? 0x4060 : 0;
    else to = from == 0x3FDF ? 0x3FAA : from == 0x4060 ? 0x402A : 0;
    if (!to) return;
    p[0] = (u8)(to >> 8);
    p[1] = (u8)to;
    if (s_logged != from) H64_INFO("[ws] Mario Kart 64: aspect %04X -> %04X", from, to);
    s_logged = from;
}

u32 h64_game_cpi(const char *gameCode, u32 cpi)
{
    u32 i;
    if (cpi != 2 || !gameCode) return cpi;   // a value of the user's own is kept
    for (i = 0; i < sizeof(s_gameCpi) / sizeof(s_gameCpi[0]); i++)
        if (!memcmp(gameCode, s_gameCpi[i].code, 3)) return s_gameCpi[i].cpi;
    return cpi;
}

static void apply_idle_yield(H64System *sys)
{
    u32 i;
    sys->options.idleYieldPc = sys->options.idleRunQueue = 0;
    sys->options.countWaitPc = sys->options.countWaitStep = sys->options.countWaitQueue = 0;
    for (i = 0; i < sizeof(s_countWait) / sizeof(s_countWait[0]); i++)
        if (!memcmp(sys->rom.gameCode, s_countWait[i].code, 3))
        {
            sys->options.countWaitPc = s_countWait[i].pc;
            sys->options.countWaitStep = s_countWait[i].step;
            sys->options.countWaitQueue = s_countWait[i].queue;
        }
    for (i = 0; i < sizeof(s_idleYield) / sizeof(s_idleYield[0]); i++)
        if (!memcmp(sys->rom.gameCode, s_idleYield[i].code, strlen(s_idleYield[i].code)))
        {
            sys->options.idleYieldPc = s_idleYield[i].pc;
            sys->options.idleRunQueue = s_idleYield[i].runQueue;
        }
}

void h64_apply_profile_flags(H64System *sys, u32 f)
{
    sys->options.gfxLateParse = (f & H64_GP_LATE_PARSE) != 0;
    sys->options.gfxViewportClip = (f & H64_GP_VIEWPORT_CLIP) != 0;
    sys->options.gfxCpuWritten = (f & H64_GP_CPU_WRITTEN) != 0;
    sys->options.gfxOtherModeInit = (f & H64_GP_OTHERMODE_INIT) != 0;
    sys->options.gfxNoCopyBack = (f & H64_GP_NO_COPY_BACK) != 0;
    sys->options.gfxS2dex1 = (f & H64_GP_S2DEX1) != 0;
    sys->options.gfxCopyBackFull = (f & H64_GP_COPY_BACK_FULL) != 0;
    sys->options.gfxRdramCopy = (f & H64_GP_RDRAM_COPY) != 0;
    sys->options.gfxCopyBackWhole = (f & H64_GP_COPY_BACK_WHOLE) != 0;
    sys->options.gfxFrameToRdram = (f & H64_GP_FRAME_TO_RDRAM) != 0;
    sys->options.gfxSmallToRdram = (f & H64_GP_SMALL_TO_RDRAM) != 0;
    sys->options.gfxSlotByWidth = (f & H64_GP_SLOT_BY_WIDTH) != 0;
    sys->options.piOddCart = (f & H64_GP_PI_ODD_CART) != 0;
    sys->options.gfxWsBorder = (f & H64_GP_WS_BORDER) != 0;
    sys->options.gfxCopyBackSameWidth = (f & H64_GP_COPY_BACK_SAME_WIDTH) != 0;
    sys->options.gfxShortTask = (f & H64_GP_SHORT_GFX_TASK) != 0;
    sys->options.gfxBigTexPool = (f & H64_GP_BIG_TEX_POOL) != 0;
    sys->options.gfxStream = (f & H64_GP_GFX_STREAM) != 0;
    sys->options.gfxNoOldFrame = (f & H64_GP_NO_OLD_FRAME) != 0;
    sys->options.gfxSoft8bit = (f & H64_GP_SOFT_8BIT) != 0;
    sys->options.gfxDepthFillToRdram = (f & H64_GP_DEPTH_FILL_RDRAM) != 0;
    sys->options.gfxAlphaRef0Pass = (f & H64_GP_ALPHA_REF0_PASS) != 0;
    sys->options.gfxTallFrame = (f & H64_GP_TALL_FRAME) != 0;
    sys->options.gfxRectPoint = (f & H64_GP_RECT_POINT) != 0;
    sys->options.gfxCpuSprites = (f & H64_GP_CPU_SPRITES) != 0;
    sys->options.gfxKeepShown = (f & H64_GP_KEEP_SHOWN) != 0;
    sys->options.gfxMaskToTile = (f & H64_GP_MASK_TO_TILE) != 0;
    if (f & H64_GP_FPU_NO_TRAPS) sys->cpu.fpuNoTraps = 1;
    sys->cpu.laxAlign64 = (f & H64_GP_LAX_ALIGN64) != 0;
    sys->cpu.noOvTrap = (f & H64_GP_NO_OV_TRAP) != 0;
    if (!sys->options.strictCpu)
    {
        // ROM hacks are made on PC emulators (Project64, mupen64plus) that
        // let through what stops the console: a ROM DMA from an odd address,
        // FPU exceptions, doubleword accesses 4 bytes off, integer overflows.
        // Games made for the console never do these (they would stop there),
        // so every game gets that tolerance; strictCpu keeps the console's way.
        sys->options.piOddCart = 1;
        sys->cpu.fpuNoTraps = 1;
        sys->cpu.laxAlign64 = 1;
        sys->cpu.noOvTrap = 1;
    }
}
