// LAIKA 64 - Xenos renderer (see h64_xenos.h).
//
// Combiner inputs, blender modes and texture addressing follow the RDP
// description in the n64brew wiki and ParaLLEl-RDP (as ported in core/rdp);
// the mapping of blender modes onto GPU blending is modelled on GLideN64's
// approach (GPL v2, studied, not copied).
#include "h64_xenos.h"

#include <xtl.h>
#include <xgraphics.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <string>
#include <vector>

#include "../../core/common/h64_endian.h"
#include "../../core/common/h64_log.h"
#include "../../core/rdp/h64_rdp.h"
#include "../../core/rdp/h64_rdp_state.h"
#include "../../core/system/h64_system.h"
#include "h64_hts.h"

// EDRAM layout (tiles of 5120 bytes, 80x16 pixels): the 1280x720 back
// buffer uses tiles 0..719, the 960x720 N64 colour target 720..1259 and its
// depth 1260..1799 (2048 in all). 960x720 is the 4:3 picture of the 720p
// output, so frames are shown 1:1.
// The N64 target is made at the internal resolution (rtW x rtH, create_targets).
// EDRAM holds 2048 tiles of 5120 bytes: the back buffer (720), the N64 colour
// target and its depth do not all fit, so the N64 colour target shares the
// back buffer's tiles: each present resolves it into its frame texture first,
// and the next draw restores it from there (select_framebuffer). Its depth
// follows both, then the copy-back target (240): a target of up to 904 tiles
// fits (1120x840, 1366x768). Frame textures are RT_WIDTH x RT_HEIGHT, the
// largest target; a smaller one uses their top-left part.
#define RT_WIDTH 1376
#define RT_HEIGHT 848
#define EDRAM_TILES 2048
#define EDRAM_N64_COLOR 0
#define EDRAM_BACK_TILES 720   // the 1280x720 back buffer
#define EDRAM_RB_TILES 240     // 640x480 colour: frames shrunk to the N64 size for copy-backs
static u32 edram_tiles(u32 w, u32 h) { return ((w + 79) / 80) * ((h + 15) / 16); }
#define RB_WIDTH 640
#define RB_HEIGHT 480
#define FB_SLOTS 8
#define MAX_TEXTURES 8000   // arena textures (4 KB each at least) are bounded by the arena
#define MAX_TEXTURE_BYTES (40u * 1024u * 1024u)
#define HTS_MAX_SIDE 1024u   // a pack replacement's texture, at most (4 MB; see lookup_texture)
#define HTS_MAX_SIDE_REPEAT 512u   // ... and one repeating its image (a floor drawn several times over)
#define HTS_TEXTURE_BYTES (64u * 1024u * 1024u)   // MAX_TEXTURE_BYTES while a pack is in use (its textures are larger)
// Texture arena: small textures get their D3D header (XGSetTextureHeader) over
// this physical memory instead of CreateTexture (~400 us each on the console:
// GoldenEye's gun-barrel intro made ~300 new small textures a frame, 110 ms).
// Used in chunks; re-entering a chunk evicts its textures after a GPU fence.
#define ARENA_BYTES (24u * 1024u * 1024u)
#define ARENA_CHUNK (1024u * 1024u)
#define ARENA_CHUNKS (ARENA_BYTES / ARENA_CHUNK)
#define MAX_POOL_BYTES (24u * 1024u * 1024u)
// Free physical memory under LOW_MEMORY_BYTES (checked once a present), at most every
// LOW_MEMORY_PRESENTS: the texture cache stops growing (its budget: what it holds, less
// an eighth), the pool is released and the HD pack's record cache halved (an hour of
// Smash Remix's 480p pack ran the console out of memory: textures failed, a quick save
// hung). Under CRITICAL_MEMORY_BYTES the texture cache is emptied at once. The budget
// comes back once memory is free again. Emptying the cache at every present while memory
// stayed low made both consoles of an online game slow down.
#define LOW_MEMORY_BYTES (40u * 1024u * 1024u)
#define CRITICAL_MEMORY_BYTES (20u * 1024u * 1024u)
#define LOW_MEMORY_PRESENTS 600
#define LOW_MEMORY_STEP (8u * 1024u * 1024u)
#define MIN_TEXTURE_BUDGET (8u * 1024u * 1024u)
#define BATCH_VERTICES 3000

// The colour as floats (0..1, clamped by the vertex shader): a D3DCOLOR took
// four float-to-integer conversions a vertex, each a load-hit-store stall on
// the Xbox 360's CPU.
struct XVtx
{
    float x, y, z, w;
    float col[4];
    float u0, v0, u1, v1;
};

struct FbSlot
{
    u32 addr;          // RDRAM colour image
    u32 width, height; // N64 pixels (height guessed from the width)
    u32 drawnH;        // lines the GPU drew into (scissor / fills): what a copy back may write
    u32 drawnAt;       // Xenos.presentCount when last selected for drawing
    u32 bytes;         // bytes per pixel (I4: 1, not copied back)
    int fmt;           // FB_*
    IDirect3DTexture9 *tex;   // resolved copy (RT_WIDTH x RT_HEIGHT)
    // The picture the VI still shows while the GPU draws the next frame into
    // this image (created when first needed): see select_framebuffer.
    IDirect3DTexture9 *front;
    int showFront;     // the VI shows `front` (until it shows another image)
    u32 splitAt;       // presentCount of the last swap of tex and front
    int valid;
    int gpuDirty;      // drawn by the GPU since the last copy back to RDRAM
    int ramFresh;      // RDRAM got its picture (frame_to_rdram) since it was last drawn into
    // Profile gfxCopyBackLate: its copy back of the frame before, read without waiting. One
    // per copy back of it in a frame (Conker draws its title text and its shadow into the
    // same image, one after the other): the k-th of a frame gets the k-th of the one before.
#define LATE_USES 4
    IDirect3DTexture9 *lateTex[LATE_USES];   // a resolve at that copy back (CPU-cached), lateFence ends it
    DWORD lateFence[LATE_USES];
    int latePending[LATE_USES];              // lateTex holds lines lateR0..lateR1 not read into lateBuf yet
    u32 lateR0[LATE_USES], lateR1[LATE_USES];
    u32 *lateBuf[LATE_USES];                 // the last copy read (lateW x RB_HEIGHT pixels), lateValid
    u32 lateW[LATE_USES];
    int lateValid[LATE_USES];
    u32 lateUse, lateUseAt;                  // copy backs of it in the present lateUseAt
    u32 copyRun, copyRunAt;                  // presents in a row it was copied back in (the last: copyRunAt)
    int lateTold;                            // its switch to the frame before's copy was logged
    int fillOnly;                            // only fills drew into it since it took this image (gfxFillOnlyRam)
    u32 cleanLo, cleanHi;   // while gpuDirty: the lines copied back since (a copy back of part of the image)
    int cleanSnap;          // they went into the RDRAM snapshot of job cleanGen only (not RDRAM)
    u32 cleanGen;
    u32 lastUse;
    // Profile gfxCpuOverGpu: a hash of each line of its RDRAM when the GPU started drawing into it (the GPU leaves
    // RDRAM as it was): a line changed since was written by the CPU (Halo 64's heap), not to be copied back over.
#define FB_SIG_ROWS 480
    u32 sig[FB_SIG_ROWS];
    u32 sigRowBytes, sigRows;
    int sigValid;
};

// A texture load kept for replay (resolve_loads).
struct LoadRec
{
    u32 w0, w1, op;
    int slot;          // a load from this GPU image, not copied back yet (-1: an ordinary load)
    H64RdpTile tile;   // the load tile's descriptor then
    u32 texAddr, texWidth;
    u8 texFmt, texSize;
};

struct TexEntry
{
    IDirect3DTexture9 *tex;
    u32 w, h;
    int chunk;         // arena chunk (-1: a CreateTexture texture)
    int dxt;           // a pack's DXT1/3/5 blocks uploaded as they are (1, 3, 5), 0: A8R8G8B8
    int hires;         // an HD pack's texture (TexBinding::hires)
    int htsDeferred;   // the N64 picture, shown while its pack replacement loads or waits for a frame with room (see hts_budget_ok)
    u64 htsKey;        // that replacement's pack key
};

struct TexBinding
{
    u32 w, h;          // decoded size (texels)
    s32 ox, oy;        // tile texel (before masking) at the decoded texture's origin (a window)
    int clampS, clampT, mirrorS, mirrorT, wrapS, wrapT;
    int hires;         // the texture is an HD pack's (its alpha test: set_alpha_test)
};

struct Xenos
{
    H64Renderer api;
    H64System *sys;
    u32 presentCount;  // VI presents so far (frame slots' age)
    IDirect3DDevice9 *dev;
    H64RdpState *st;

    IDirect3DSurface9 *backBuffer, *n64Color, *n64Depth;
    IDirect3DVertexDeclaration9 *decl;
    IDirect3DVertexShader9 *vs;
    IDirect3DPixelShader9 *psCopy, *psFill, *psFallback;
    IDirect3DPixelShader9 *psSmooth;   // edge smoothing at display (FXAA)
    int smooth;
    // Graphics settings (h64_xenos_set_options).
    u32 rtW, rtH;       // internal resolution: the N64 target's size (320x240 draws a 320-wide image 1:1)
    int targetsStale;   // the N64 target and depth are to be made again at rtW x rtH (bind_n64_target)
    float uMax, vMax;   // rtW / RT_WIDTH, rtH / RT_HEIGHT: that part in a frame texture
    int texFilter;      // 0 the N64's 3-point filter, 1 bilinear, 2 nearest
    int sharpen, blur, screen;  // display: sharpening 0-2, blur 0-2, screen effect (H64XenosOptions)
    int brightness;             // display: 0-4 (H64XenosOptions)
    float brightPower;          // display: the brightness bar's power (0: the step's)
    float sharpAmount, blurAmount;   // display: the bars' strength, 0..1 (prm3.z, prm3.w)
    int colorStyle;             // display: 0-7 (H64XenosOptions)
    int vsync, vsyncSet;        // display: V-Sync wanted (H64XenosOptions), and what the device has (-1: unknown)
    int viGamma;                // the VI's gamma bit at this present (VI_CONTROL bit 3)
    int aspect;                 // 0 4:3, 1 16:9 widescreen (wider 3D), 2 16:9 stretched
    int wsMain;                 // 16:9 widescreen applies to the current colour image (select_framebuffer)
    std::map<int, IDirect3DPixelShader9 *> psDisplay;   // display pass variants, compiled on use
    IDirect3DTexture9 *dummy;
    IDirect3DTexture9 *cpuFb[2];
    // Profile gfxRdramCopy: what the copy-mode rectangles wrote (see
    // rdram_copy_rect), kept in an RDRAM-sized shadow since the frame may be
    // drawn by a later job (another snapshot); the range not yet used.
    u8 *ramShadow;
    u32 ramCopyLo, ramCopyHi, ramCopyGen;
    int cpuFbNext;

    std::map<u64, IDirect3DPixelShader9 *> shaders;
    std::map<u64, int> shaderT1;   // per combiner shader: whether it samples t1 (unit 1)
    int usesT1;                    // the shader set by the last setup_combined
    std::map<u64, TexEntry> textures;
    u32 textureBytes;   // memory held by the texture cache
    // Free textures by size (w << 16 | h), for reuse: CreateTexture is slow on
    // the console, and OoT's backgrounds (S2DEX, LLE) load ~90 strips a frame.
    std::map<u32, std::vector<IDirect3DTexture9 *> > pool;
    u8 *arena;                              // ARENA_BYTES of physical memory (NULL: CreateTexture only)
    u32 arenaHead;                          // next free byte
    std::vector<u64> arenaKeys[ARENA_CHUNKS];          // cache keys of the textures in each chunk
    u32 arenaUse[ARENA_CHUNKS];             // the present in which a texture of each chunk was last used
    DWORD presentFence[8];                  // a fence after each of the last 8 presents (presentCount & 7)
    std::vector<IDirect3DTexture9 *> arenaHeaders[ARENA_CHUNKS];
    u32 poolBytes, poolCount;
    u32 texBudget;      // the cache's budget cut for low memory (0: none)
    u32 memCheckAt;     // presentCount at the last free-memory check
    u32 memTrimAt;      // ... and at the last time memory was low
    u32 memTrims;       // times memory ran low (see LOW_MEMORY_BYTES)
    u32 retires;        // times the texture cache was emptied (it unbinds both texture units)
    u64 combineRaw;

    // Batching: triangles with the same state go to one draw.
    // Triangles waiting for one draw call (written in place: a vector's
    // push_back copied each 48-byte vertex byte by byte, ~6000 a frame in Conker).
    XVtx batch[BATCH_VERTICES];
    u32 batchN;
    int stateDirty;     // an RDP command arrived since the state was last set up
    u32 batchFlags, batchTile;
    TexBinding batchTb0, batchTb1;
    float batchA[4], batchB[4];   // u0, v0, u1, v1 = s or t * A + B for the batch's tiles

    // Texture of each tile until TMEM or the tile changes.
    u32 tmemGen;
    // Texels loaded from an image the GPU drew (see fb_load / fb_rect_source):
    // rectangles that only show them sample that image directly.
    u32 tmemDataGen;   // TMEM loads so far
    struct
    {
        int valid, slot, block;
        u32 dataGen, slotAddr, slotUse;
        u32 tmemOff, stride;      // the load tile's TMEM offset and line stride (bytes)
        u32 startPix;             // LoadBlock: first texel's index in the image (y * width + x)
        u32 texels;               // LoadBlock: texels loaded
        u32 sl, tl, cols, rows;   // LoadTile: first texel and size of the area loaded
        u32 dxt;
    } fbLoad;
    // The last LOAD_TILE from an RDRAM image of 8-bit texels (ram_load, ram_rect_source).
    struct
    {
        int valid;
        u32 dataGen, addr, width, sl, tl, cols, rows, tmemOff, stride;
    } ramLoad;
    // Loads from a GPU image whose texels only rectangles sampling the image
    // itself use (fb_rect_source) need no copy back: they are logged with the
    // loads after them, and replayed after the copy back only if a texture
    // must be decoded from TMEM (resolve_loads). Majora's Mask redraws its
    // previous frame (motion blur) every frame: copy backs took 18 ms.
    std::vector<LoadRec> loadLog;
    const u8 *logRam;   // the RDRAM snapshot the logged loads read
    u32 logGen;         // and its job (H64RdpState.loadRamGen)
    u8 staleTmem[512];  // per 64-bit TMEM word: written by a logged load from a GPU image, not since by another
    u32 staleCount;     // words set in staleTmem
    IDirect3DTexture9 *fbTex;   // set: bind_texture puts this image on unit 0 instead of decoding the tile
    float fbTexels[2];          // its N64 texels across [0, 1] (3-point filter sizes)
    struct { u32 gen; u32 rasterFlags; IDirect3DTexture9 *tex; TexBinding b; } memo[8];

    FbSlot fb[FB_SLOTS];
    int curSlot;        // slot whose image is in the N64 render target (-1: none)
    int edramOwner;     // slot whose colour the N64 EDRAM target holds (-1: none)
    // The depth image (RDRAM address) the EDRAM depth holds (0xFFFFFFFF:
    // unknown). As on the N64, where the Z buffer is an RDRAM image, the
    // depth stays when the game draws into another colour image; it is
    // cleared only when a primitive uses another depth image. Clearing it at
    // each change of colour image let the characters inside Conker's pub
    // show through the closed door (it draws small images mid-frame).
    u32 edramDepthAddr;
    u32 lastDepthAddr;   // the depth image last drawn with (profile gfxCpuOverGpu: a fill there is a depth clear)
    std::vector<u32> copyBuf;
    IDirect3DSurface9 *rbSurf;     // EDRAM target at EDRAM_READBACK
    IDirect3DTexture9 *rbTex;      // its resolve, in CPU-cached memory (D3DUSAGE_CPU_CACHED_MEMORY)
    IDirect3DTexture9 *shotTex;    // screenshots: the shown frame resolved into CPU-cached memory (made on first use)
    int deflicker;                 // option: pictures mixed with the previous one (deflicker_pass)
    int zoom, offsetX, offsetY;    // option: picture size (percent) and position (output pixels)
    int gfxLog;                    // option: the graphics log of the developer mode (H64XenosOptions)
    IDirect3DTexture9 *dfTex[2];   // the last two pictures shown, before the mix (made on first use)
    int dfCur, dfValid;
    IDirect3DPixelShader9 *psMix;
    u32 copyBacks;
    u32 useCounter;
    int debug;
    u32 debugFrom;
    u32 tallW, tallH;   // profile gfxTallFrame: an image this wide is this tall (from the game's scissor)
    u32 dzPrim, dzHigh, dzTris, dzLastPrim;   // xenosdebug=15: triangles with prim depth / a vertex z >= 32767 / all, last prim depth
    float dzMin, dzMax;                        // xenosdebug=15: vertex z range (N64 units, 32767 = far)
    u64 dbgPresentT;   // xenosdebug=7: clock at the previous present
    u32 rspPictureSeen;   // H64System.rspPictureGen last handled
    u32 debugLines;    // xenosdebug=9: lines logged so far     // xenosdebug=8: the first of the two presents logged (xenosdebug=8000+N: present N)
    IDirect3DTexture9 *shown;   // texture shown at the last present
    int shownSlot;              // frame slot the VI showed at the last present (-1: none)
    u32 shownOrigin;            // the VI origin it showed there
    float shownU, shownV;
    int shownTiled;
    void (*overlay)(void *user, IDirect3DDevice9 *dev);   // front-end messages, drawn before each present
    void *overlayUser;
    int drewFrame;      // the RDP has drawn a colour image (until then RDRAM frames are not shown)
    u32 blankPresents;  // presents left black waiting for that
    int targetBound;    // the N64 target is bound (not the back buffer)

    std::vector<u32> decodeBuf;
    H64Hts *hts;             // hi-res texture pack (NULL: none)
    int hiTex;               // the pack is used (menu option)
    u32 htsHits, htsMisses, htsLookups, htsLogged, htsDetail, htsDeferredCount, htsBudgetFrame;
    s32 htsBudget;           // pixels of pack textures that may still be loaded this frame
    std::map<u64, int> htsMissLog;   // pack misses already logged (each checksum once)
    std::map<u64, int> htsHitLog;    // pack replacements already logged (graphics log: each once)
    std::map<u64, int> modeLog;   // xenosdebug=4
    int deferNotify;              // running on the graphics worker (h64_xenos_set_worker)
    u32 pendingLo, pendingHi;     // RDRAM written meanwhile (copy-backs), for the recompiler
    // Texels a rectangle samples on its tile (tile-relative, inclusive), so that
    // only that window is decoded: OoT's backgrounds (S2DEX, LLE) sample a strip
    // of tiles declared up to 1024x1024 (10 million texels decoded a frame).
    struct { int active; u32 tile; s32 s0, s1, t0, t1; } win;
    H64XenosStats stats;
};

static Xenos *X(H64Renderer *r) { return (Xenos *)r; }

// ---------------------------------------------------------------- shaders
static int s_logCompiles;   // xenosdebug=18: every pixel shader compile is logged first

static IDirect3DPixelShader9 *compile_ps(IDirect3DDevice9 *dev, const char *src)
{
    LPD3DXBUFFER code = NULL, err = NULL;
    IDirect3DPixelShader9 *ps = NULL;
    if (s_logCompiles) H64_WARN("[xenos] compile_ps (%u bytes): %.200s", (u32)strlen(src), src + (strlen(src) > 600 ? strlen(src) - 600 : 0));
    HRESULT hr = D3DXCompileShader(src, (UINT)strlen(src), NULL, NULL, "main", "ps_3_0", 0, &code, &err, NULL);
    if (FAILED(hr))
    {
        // The error and the source, line by line (the log sink takes one line at a time).
        char line[256];
        const char *p = src;
        H64_ERROR("[xenos] pixel shader compile failed (hr %08X): %s", (u32)hr,
                  err ? (const char *)err->GetBufferPointer() : "no message");
        while (*p)
        {
            size_t n = strcspn(p, "\n");
            if (n > sizeof(line) - 1) n = sizeof(line) - 1;
            memcpy(line, p, n);
            line[n] = 0;
            H64_ERROR("[xenos]   | %s", line);
            p += n;
            if (*p == '\n') p++;
        }
        if (err) err->Release();
        return NULL;
    }
    dev->CreatePixelShader((const DWORD *)code->GetBufferPointer(), &ps);
    code->Release();
    if (err) err->Release();
    return ps;
}

static IDirect3DVertexShader9 *compile_vs(IDirect3DDevice9 *dev, const char *src)
{
    LPD3DXBUFFER code = NULL, err = NULL;
    IDirect3DVertexShader9 *vs = NULL;
    if (FAILED(D3DXCompileShader(src, (UINT)strlen(src), NULL, NULL, "main", "vs_3_0", 0, &code, &err, NULL)))
    {
        H64_ERROR("[xenos] vertex shader compile failed: %s", err ? (const char *)err->GetBufferPointer() : "?");
        if (err) err->Release();
        return NULL;
    }
    dev->CreateVertexShader((const DWORD *)code->GetBufferPointer(), &vs);
    code->Release();
    if (err) err->Release();
    return vs;
}

// Vertex positions arrive in N64 pixels; c0 = (2 / fb width, -2 / fb height).
// The RDP interpolates shade linearly in screen space, the GPU perspective-
// correctly: the shade also goes out multiplied by w with w beside it, and the
// combiner divides, which gives the screen-linear value (texture coordinates
// stay perspective-correct, as the RDP's are). Fog in the shade alpha on large
// ground triangles (OoT's Kokiri paths) depends on it.
// Depth: the RDP clamps Z per pixel, the GPU clips a triangle at z = 0 and 1.
// The position's z is clamped here (nothing is clipped) and the real z goes
// along (lw.y / lw.x, screen-linear); triangles with a vertex out of range get
// a combiner variant (KEY_DEPTH) that writes the clamped per-pixel depth, with
// the decal bias of set_depth (c7) applied there.
static const char s_vsSource[] =
    "float4 scale : register(c0);\n"
    "struct VIN { float4 pos : POSITION; float4 col : COLOR0; float4 tc : TEXCOORD0; };\n"
    "struct VOUT { float4 pos : POSITION; float4 col : COLOR0; float4 tc : TEXCOORD0; float4 lcol : TEXCOORD1; float4 lw : TEXCOORD2; };\n"
    "VOUT main(VIN i) {\n"
    "  VOUT o; float w = i.pos.w;\n"
    "  o.pos = float4((i.pos.x * scale.x - 1.0) * w, (i.pos.y * scale.y + 1.0) * w, 0.0, w);\n"
    "  o.pos.z = saturate(i.pos.z) * w;\n"
    "  float4 c = saturate(i.col);\n"
    "  o.col = c; o.tc = i.tc; o.lcol = c * w; o.lw = float4(w, i.pos.z * w, o.pos.z, 0.0); return o; }\n";

// Anti-flicker: the average of two pictures.
static const char s_psMixSource[] =
    "sampler t0 : register(s0);\n"
    "sampler t1 : register(s1);\n"
    "float4 main(float4 col : COLOR0, float4 tc : TEXCOORD0) : COLOR { return (tex2D(t0, tc.xy) + tex2D(t1, tc.xy)) * 0.5; }\n";

static const char s_psCopySource[] =
    "sampler t0 : register(s0);\n"
    "float4 main(float4 col : COLOR0, float4 tc : TEXCOORD0) : COLOR { return tex2D(t0, tc.xy); }\n";

// Edge smoothing at display time, in place of the VI's anti-aliasing filter
// (all three games run the VI in "AA and resample" mode, which blends the
// edges of polygons with the background using the coverage the RDP stored;
// Xenos has no coverage). This is FXAA 2 (Timothy Lottes, public domain, as
// in NVIDIA's FXAA_PC_CONSOLE path): luma-based edge direction, then a blend
// of 2 or 4 taps along the edge, kept only when it stays within the local
// luma range. c0 = (1/width, 1/height) of the frame texture.
static const char s_psSmoothSource[] =
    "sampler t0 : register(s0);\n"
    "float4 rcp : register(c0);\n"
    "float luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }\n"
    "float4 main(float4 col : COLOR0, float4 tc : TEXCOORD0) : COLOR {\n"
    "  float2 uv = tc.xy;\n"
    "  float3 rgbM = tex2D(t0, uv).rgb;\n"
    "  float lNW = luma(tex2D(t0, uv + float2(-0.5, -0.5) * rcp.xy).rgb);\n"
    "  float lNE = luma(tex2D(t0, uv + float2( 0.5, -0.5) * rcp.xy).rgb);\n"
    "  float lSW = luma(tex2D(t0, uv + float2(-0.5,  0.5) * rcp.xy).rgb);\n"
    "  float lSE = luma(tex2D(t0, uv + float2( 0.5,  0.5) * rcp.xy).rgb);\n"
    "  float lM = luma(rgbM);\n"
    "  float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));\n"
    "  float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));\n"
    "  float2 dir = float2(-((lNW + lNE) - (lSW + lSE)), (lNW + lSW) - (lNE + lSE));\n"
    "  float reduce = max((lNW + lNE + lSW + lSE) * (0.25 / 8.0), 1.0 / 128.0);\n"
    "  float rcpMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);\n"
    "  dir = clamp(dir * rcpMin, -8.0, 8.0) * rcp.xy;\n"
    "  float3 a = 0.5 * (tex2D(t0, uv + dir * (1.0 / 3.0 - 0.5)).rgb + tex2D(t0, uv + dir * (2.0 / 3.0 - 0.5)).rgb);\n"
    "  float3 b = a * 0.5 + 0.25 * (tex2D(t0, uv - dir * 0.5).rgb + tex2D(t0, uv + dir * 0.5).rgb);\n"
    "  float lB = luma(b);\n"
    "  return float4((lB < lMin || lB > lMax) ? a : b, 1.0);\n"
    "}\n";

// Used when a combiner shader does not compile: texture times shade.
static const char s_psFallbackSource[] =
    "sampler t0 : register(s0);\n"
    "float4 main(float4 col : COLOR0, float4 tc : TEXCOORD0) : COLOR { return tex2D(t0, tc.xy) * col; }\n";

static const char s_psFillSource[] =
    "float4 fill : register(c0);\n"
    "float4 main(float4 col : COLOR0, float4 tc : TEXCOORD0) : COLOR { return fill; }\n";

// Combiner inputs. Constants: c0 primitive, c1 environment, c2 fog colour,
// c3 blend colour, c4 (prim LOD fraction, K4, K5, LOD fraction), c5 key centre, c6 key scale.
static const char *rgb_a(u32 s)
{
    static const char *t[16] = { "comb.rgb", "t0.rgb", "t1.rgb", "prim.rgb", "shade.rgb", "env.rgb", "1.0", "noise.rgb",
                                 "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0" };
    return t[s & 15];
}
static const char *rgb_b(u32 s)
{
    static const char *t[16] = { "comb.rgb", "t0.rgb", "t1.rgb", "prim.rgb", "shade.rgb", "env.rgb", "keyc.rgb", "misc.yyy",
                                 "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0" };
    return t[s & 15];
}
static const char *rgb_c(u32 s)
{
    static const char *t[32] = { "comb.rgb", "t0.rgb", "t1.rgb", "prim.rgb", "shade.rgb", "env.rgb", "keys.rgb", "comb.aaa",
                                 "t0.aaa", "t1.aaa", "prim.aaa", "shade.aaa", "env.aaa", "misc.www", "misc.xxx", "misc.zzz",
                                 "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0",
                                 "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0" };
    return t[s & 31];
}
static const char *rgb_d(u32 s)
{
    static const char *t[8] = { "comb.rgb", "t0.rgb", "t1.rgb", "prim.rgb", "shade.rgb", "env.rgb", "1.0", "0.0" };
    return t[s & 7];
}
static const char *a_abd(u32 s)
{
    static const char *t[8] = { "comb.a", "t0.a", "t1.a", "prim.a", "shade.a", "env.a", "1.0", "0.0" };
    return t[s & 7];
}
static const char *a_c(u32 s)
{
    static const char *t[8] = { "misc.w", "t0.a", "t1.a", "prim.a", "shade.a", "env.a", "misc.x", "0.0" };
    return t[s & 7];
}

enum { KEY_TWO_CYCLE = 1, KEY_FOG = 2, KEY_DEPTH = 4, KEY_3POINT = 8, KEY_BL_FOG = 16, KEY_BL_SHADEA = 32, KEY_ADITHER = 64, KEY_FOG_A = 128 };
#define TRI_ZOUT 0x100   // batch flag beside H64_TRI_*: a vertex Z outside the RDP range

// In the second cycle the RDP's TEXEL0 input is texel 1 and TEXEL1 is the next
// pixel's texel 0 (pipelining; ParaLLEl-RDP's shading follows it): t0 and t1
// swap there. OoT's Kokiri paths take their alpha from "TEXEL1" in cycle 2,
// i.e. from the I4 mask in tile 0: with t1 they came out opaque.
static void combiner_cycle(char *out, size_t len, const H64RdpCombiner *c, int second)
{
    char *p;
    const char *ra = rgb_a(c->rgbMulAdd), *rb = rgb_b(c->rgbMulSub), *rc = rgb_c(c->rgbMul), *rd = rgb_d(c->rgbAdd);
    // Only constants (0.0, 1.0) make a scalar, which the XDK's float3() does
    // not take: the shader did not compile and the fallback drew instead.
    int scalar = isdigit((u8)ra[0]) && isdigit((u8)rb[0]) && isdigit((u8)rc[0]) && isdigit((u8)rd[0]);
    sprintf_s(out, len,
              scalar ? "  comb = float4(saturate((%s - %s) * %s + %s).xxx, saturate((%s - %s) * %s + %s));\n"
                     : "  comb = float4(float3(saturate((%s - %s) * %s + %s)), saturate((%s - %s) * %s + %s));\n",
              ra, rb, rc, rd, a_abd(c->aMulAdd), a_abd(c->aMulSub), a_c(c->aMul), a_abd(c->aAdd));
    if (!second) return;
    for (p = out; *p; p++)
        if (p[0] == 't' && (p[1] == '0' || p[1] == '1') && p[2] == '.')
        {
            p[1] = p[1] == '0' ? '1' : '0';
            p += 2;
        }
}

// The RDP's bilinear filter is a 3-point one: of the 2x2 texels around the
// sample it blends the 3 of the triangle the sample falls in (the diagonal
// from the lower-left to the upper-right texel splits the square). Sampled
// with point filtering; tsize = (width, height, 1/width, 1/height).
static const char s_ps3PointSource[] =
    "float4 tex3p(sampler s, float2 uv, float4 tsize) {\n"
    "  float2 p = uv * tsize.xy - 0.5;\n"
    "  float2 f = frac(p);\n"
    "  float2 b = (floor(p) + 0.5) * tsize.zw;\n"
    "  float4 c00 = tex2D(s, b);\n"
    "  float4 c10 = tex2D(s, b + float2(tsize.z, 0.0));\n"
    "  float4 c01 = tex2D(s, b + float2(0.0, tsize.w));\n"
    "  float4 c11 = tex2D(s, b + tsize.zw);\n"
    "  return (f.x + f.y < 1.0) ? c00 + f.x * (c10 - c00) + f.y * (c01 - c00)\n"
    "                           : c11 + (1.0 - f.x) * (c01 - c11) + (1.0 - f.y) * (c10 - c11);\n"
    "}\n";

static IDirect3DPixelShader9 *combiner_shader(Xenos *x, u32 flags)
{
    u64 key = (x->combineRaw & 0x00FFFFFFFFFFFFFFull) | ((u64)flags << 56);
    std::map<u64, IDirect3DPixelShader9 *>::iterator it = x->shaders.find(key);
    char src[4096], c0[512], c1[512], dbg[256];
    IDirect3DPixelShader9 *ps;
    if (it != x->shaders.end())
    {
        x->usesT1 = x->shaderT1[key];
        return it->second;
    }
    combiner_cycle(c0, sizeof(c0), &x->st->combiner[0], 0);
    if (flags & KEY_TWO_CYCLE) combiner_cycle(c1, sizeof(c1), &x->st->combiner[1], 1);
    else c1[0] = 0;
    x->usesT1 = strstr(c0, "t1.") || strstr(c1, "t1.");
    x->shaderT1[key] = x->usesT1;
    if (x->debug == 1) { strcpy(c0, "  comb = float4(1.0, 0.0, 0.0, 1.0);\n"); c1[0] = 0; }
    if (x->debug == 2) { strcpy(c0, "  comb = float4(shade.rgb, 1.0);\n"); c1[0] = 0; }
    if (x->debug == 3) { strcpy(c0, "  comb = float4(t0.rgb, 1.0);\n"); c1[0] = 0; }
    // xenosdebug=13/14 (measuring tool): each pixel shows its depth, red the
    // value, green the value * 64 (fraction), blue 1 when the shader writes
    // the depth itself (KEY_DEPTH); 13 the N64 depth (screen-linear z), 14
    // the depth the GPU interpolates from the clamped vertex z.
    dbg[0] = 0;
    if (x->debug == 13 || x->debug == 14)
        sprintf_s(dbg, sizeof(dbg), "  { float zz = %s; o.c = float4(zz, frac(zz * 64.0), %s, 1.0) + t0 * zbias.w; }\n",
                  x->debug == 13 ? "lw.y / lw.x" : "lw.z / lw.x", (flags & KEY_DEPTH) ? "1.0" : "0.0");
    sprintf_s(src, sizeof(src),
              "sampler s0 : register(s0);\n"
              "sampler s1 : register(s1);\n"
              "float4 prim : register(c0);\n"
              "float4 env : register(c1);\n"
              "float4 fogc : register(c2);\n"
              "float4 blendc : register(c3);\n"
              "float4 misc : register(c4);\n"
              "float4 keyc : register(c5);\n"
              "float4 keys : register(c6);\n"
              "float4 zbias : register(c7);\n"
              "float4 tsize0 : register(c8);\n"
              "float4 tsize1 : register(c9);\n"
              "float4 nseed : register(c10);\n"
              "%s"
              "struct PSOUT { float4 c : COLOR; %s };\n"
              "PSOUT main(float4 col : COLOR0, float4 tc : TEXCOORD0, float4 lcol : TEXCOORD1, float4 lw : TEXCOORD2, float2 vpos : VPOS) {\n"
              "  PSOUT o;\n"
              "  float4 shade = saturate(lcol / lw.x);\n"
              "  float4 t0 = %s;\n"
              "  float4 t1 = %s;\n"
              "  float4 noise = frac(sin(dot(vpos, float2(12.9898, 78.233))) * 43758.5453);\n"
              "  float4 comb = float4(0.0, 0.0, 0.0, 0.0);\n"
              "%s%s%s%s%s"
              "  o.c = comb;\n"
              "%s%s%s"
              "  return o;\n"
              "}\n",
              (flags & KEY_3POINT) ? s_ps3PointSource : "",
              (flags & KEY_DEPTH) ? "float d : DEPTH;" : "",
              (flags & KEY_3POINT) ? "tex3p(s0, tc.xy, tsize0)" : "tex2D(s0, tc.xy)",
              (flags & KEY_3POINT) ? "tex3p(s1, tc.zw, tsize1)" : "tex2D(s1, tc.zw)",
              c0, c1, (flags & KEY_FOG) ? "  comb.rgb = lerp(comb.rgb, fogc.rgb, shade.a);\n" : (flags & KEY_FOG_A) ? "  comb.rgb = lerp(comb.rgb, fogc.rgb, fogc.a);\n" : "",
              // The blender's P is the fog colour (set_blend): the shader hands it over as its colour.
              (flags & KEY_BL_FOG) ? "  comb.rgb = fogc.rgb;\n" : "", (flags & KEY_BL_SHADEA) ? "  comb.a = shade.a;\n" : "",
              // Alpha compare against a random threshold, another each frame (RDP alpha dither):
              // Command & Conquer's briefing panels draw their static so.
              (flags & KEY_ADITHER) ? "  clip(o.c.a - frac(sin(dot(vpos + nseed.xy, float2(12.9898, 78.233))) * 43758.5453) - 0.002);\n" : "",
              // Xenos computes ddx/ddy with a texture unit: a shader whose
              // combiner reads no texture had no sampler left and failed to
              // compile (X3602, Banjo-Kazooie); t0 * zbias.w (always 0) keeps s0.
              (flags & KEY_DEPTH) ? "  float z = lw.y / lw.x;\n"
                                    "  o.d = saturate(z + zbias.x + zbias.y * max(abs(ddx(z)), abs(ddy(z))));\n"
                                    "  o.c += t0 * zbias.w;\n" : "", dbg);
    if (x->debug == 18)
    {
        // xenosdebug=18: the combiner part of each shader before it is compiled
        // (warnings reach the log file at once: a compile that crashes is seen).
        H64_WARN("[xenos] compiling shader %08X%08X flags %X:", (u32)(key >> 32), (u32)key, flags);
        H64_WARN("[xenos]   c0: %s", c0);
        H64_WARN("[xenos]   c1: %s", c1);
    }
    ps = compile_ps(x->dev, src);
    x->shaders[key] = ps;
    x->stats.shaderCompiles++;
    return ps;
}

// ---------------------------------------------------------------- textures
// A texture's memory and its pool slot: A8R8G8B8, or a pack's DXT blocks (TexEntry::dxt).
static u32 tex_bytes(u32 w, u32 h, int dxt) { return dxt ? ((w + 3) / 4) * ((h + 3) / 4) * (dxt == 1 ? 8 : 16) : w * h * 4; }
static u32 tex_pool_key(u32 w, u32 h, int dxt) { return (w << 16) | h | (u32)dxt << 29; }

static void retire_all_textures(Xenos *x)
{
    std::map<u64, TexEntry>::iterator it;
    x->dev->SetTexture(0, x->dummy);
    x->dev->SetTexture(1, x->dummy);
    x->dev->BlockUntilIdle();
    // The GPU is idle: the textures can go back to the pool (or be released).
    for (it = x->textures.begin(); it != x->textures.end(); ++it)
    {
        TexEntry *e = &it->second;
        if (!e->tex || e->chunk >= 0) continue;   // arena headers: freed below
        if (x->poolBytes + tex_bytes(e->w, e->h, e->dxt) <= MAX_POOL_BYTES)
        {
            x->pool[tex_pool_key(e->w, e->h, e->dxt)].push_back(e->tex);
            x->poolBytes += tex_bytes(e->w, e->h, e->dxt);
            x->poolCount++;
        }
        else
            e->tex->Release();
    }
    x->textures.clear();
    x->textureBytes = 0;
    {
        u32 c, k;
        for (c = 0; c < ARENA_CHUNKS; c++)
        {
            for (k = 0; k < x->arenaHeaders[c].size(); k++) delete x->arenaHeaders[c][k];
            x->arenaHeaders[c].clear();
            x->arenaKeys[c].clear();
        }
        x->arenaHead = 0;
    }
    x->tmemGen++;   // the memos point at released textures
    x->retires++;
}

// The pool's textures back to the system (they are not bound: retire_all_textures put them there).
static void release_pool(Xenos *x)
{
    std::map<u32, std::vector<IDirect3DTexture9 *> >::iterator pit;
    size_t k;
    for (pit = x->pool.begin(); pit != x->pool.end(); ++pit)
        for (k = 0; k < pit->second.size(); k++) pit->second[k]->Release();
    x->pool.clear();
    x->poolBytes = x->poolCount = 0;
}

// Once a present: free physical memory low -> texture budget cut, pool released, HD record
// cache halved; critical -> texture cache emptied too; plenty again -> the budget is back
// (see LOW_MEMORY_BYTES). Returns the texture cache's budget now.
static u32 texture_budget(Xenos *x)
{
    u32 limit = x->hts && x->hiTex ? HTS_TEXTURE_BYTES : MAX_TEXTURE_BYTES;
    if (x->memCheckAt != x->presentCount)
    {
        MEMORYSTATUS ms;
        x->memCheckAt = x->presentCount;
        GlobalMemoryStatus(&ms);
        if (ms.dwAvailPhys < LOW_MEMORY_BYTES && (!x->memTrims || x->presentCount - x->memTrimAt >= LOW_MEMORY_PRESENTS))
        {
            int critical = ms.dwAvailPhys < CRITICAL_MEMORY_BYTES, shrunk = x->hts && h64_hts_shrink(x->hts);
            u32 pool = x->poolBytes, cut = x->textureBytes - x->textureBytes / 8;
            // Already cut: cut again only while memory keeps going down (each cut empties the cache once).
            if (!x->texBudget || ms.dwAvailPhys < LOW_MEMORY_BYTES - LOW_MEMORY_STEP)
            {
                if (x->texBudget && x->texBudget < cut) cut = x->texBudget - x->texBudget / 8;
                x->texBudget = cut < MIN_TEXTURE_BUDGET ? MIN_TEXTURE_BUDGET : cut;
            }
            release_pool(x);
            if (critical) retire_all_textures(x);
            H64_WARN("[mem] low: %u KB free; texture budget %u KB, pool %u KB released%s%s", (u32)(ms.dwAvailPhys / 1024), x->texBudget / 1024,
                     pool / 1024, shrunk ? ", HD record cache halved" : "", critical ? ", texture cache emptied" : "");
            x->memTrimAt = x->presentCount;
            x->memTrims++;
        }
        else if (x->texBudget && ms.dwAvailPhys > 2 * LOW_MEMORY_BYTES + limit)
            x->texBudget = 0;
    }
    return x->texBudget && x->texBudget < limit ? x->texBudget : limit;
}

static u64 fnv64(u64 h, const u8 *p, u32 n)
{
    u32 i;
    for (i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
    return h;
}

// Hash of TMEM bytes for the texture cache key: 8 bytes at a time in four
// independent lanes (the multiplies overlap on the in-order Xenon), instead of
// FNV byte by byte (up to 4 KB per lookup: 3-6 ms a frame in OoT).
static u64 mem_hash(u64 h, const u8 *p, u32 n)
{
    u64 a = h ^ 0x9E3779B97F4A7C15ull, b = h + 0xC2B2AE3D27D4EB4Full, c = h ^ 0x165667B19E3779F9ull, d = h - 0x85EBCA77C2B2AE63ull;
    u32 i = 0;
    for (; i + 32 <= n; i += 32)
    {
        u64 w0, w1, w2, w3;
        memcpy(&w0, p + i, 8); memcpy(&w1, p + i + 8, 8); memcpy(&w2, p + i + 16, 8); memcpy(&w3, p + i + 24, 8);
        a = (a ^ w0) * 0x100000001B3ull; b = (b ^ w1) * 0x100000001B3ull;
        c = (c ^ w2) * 0x100000001B3ull; d = (d ^ w3) * 0x100000001B3ull;
    }
    for (; i + 8 <= n; i += 8)
    {
        u64 w;
        memcpy(&w, p + i, 8);
        a = (a ^ w) * 0x100000001B3ull;
    }
    for (; i < n; i++) b = (b ^ p[i]) * 0x100000001B3ull;
    h = a ^ (b << 1) ^ (c << 2) ^ (d << 3) ^ n;
    h ^= h >> 31;
    h *= 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 29);
}

static u32 tile_extent(u32 lo, u32 hi)
{
    s32 n = (s32)((hi >> 2) - (lo >> 2)) + 1;
    return n < 1 ? 1 : n > 1024 ? 1024 : (u32)n;
}

// Decoded texture size and addressing for one tile.
static void tile_layout(const H64RdpTile *t, TexBinding *b, int copy, int maskToTile)
{
    u32 tw = tile_extent(t->slo, t->shi), th = tile_extent(t->tlo, t->thi);
    u32 ms = t->maskS ? 1u << (t->maskS > 10 ? 10 : t->maskS) : 0, mt = t->maskT ? 1u << (t->maskT > 10 ? 10 : t->maskT) : 0;
    b->ox = b->oy = 0;
    b->clampS = (t->flags & TILE_CLAMP_S) || !ms;
    b->clampT = (t->flags & TILE_CLAMP_T) || !mt;
    b->mirrorS = !b->clampS && (t->flags & TILE_MIRROR_S);
    b->mirrorT = !b->clampT && (t->flags & TILE_MIRROR_T);
    b->wrapS = !b->clampS && !b->mirrorS;
    b->wrapT = !b->clampT && !b->mirrorT;
    // Clamped: the whole tile (wrapped inside by the mask, if any). Wrapped or
    // mirrored: one period of the mask.
    b->w = b->clampS ? tw : ms;
    b->h = b->clampT ? th : mt;
    // Profile gfxMaskToTile: a wrapped axis whose mask is wider than the tile
    // repeats the tile itself. Mickey's Speedway declares 24x24 32-bit
    // textures (animated, 6 images) with 256x256 masks: each was decoded as
    // 65536 texels, its key hashing nearly all TMEM, so again every frame
    // (~3 a frame, 11-15 ms in a race). The same where the game samples the
    // tile's texels only.
    if (maskToTile && b->wrapS && ms > tw) b->w = tw;
    if (maskToTile && b->wrapT && mt > th) b->h = th;
    // A clamped tile can be declared far larger than TMEM holds (S2DEX strips:
    // up to 1024 texels a side): past the texels TMEM has, the sampler would
    // read the same words again. Decode at most what the tile can address.
    {
        u32 stride = t->stride ? t->stride : 8;
        // 32-bit: split halves (2 bytes a texel in each); YUV: one luma byte a
        // texel in the upper half (cut at half its width, Vigilante 8's
        // pictures repeated their middle column).
        int yuv = t->fmt == 1 && t->size == 2;
        u32 rowTexels = yuv ? stride : t->size == 0 ? stride * 2 : t->size == 1 ? stride : stride / 2;
        u32 rows = (yuv || t->size == 3 || (t->fmt == 2 && t->size <= 1)) ? 2048 / stride : 4096 / stride;
        if (rowTexels < 1) rowTexels = 1;
        if (rows < 1) rows = 1;
        // Not with a mask: the decode then wraps or mirrors inside it, and a
        // clamped, mirrored tile is wider than the TMEM rows (Smash Bros.'
        // Mario: half a face and half the cap's M, mirrored over 64 texels,
        // were cut at 32).
        if (b->clampS && !ms && b->w > rowTexels) b->w = rowTexels;
        if (b->clampT && !mt && b->h > rows) b->h = rows;
        // Copy mode does not clamp (ParaLLEl-RDP's copy sampling, the
        // software RDP): without a mask the texels run on past the tile's
        // size, over the TMEM rows. Tonic Trouble's menu draws 64x32 copy
        // rectangles with a 16x8 tile: blocks of the first texels.
        if (copy && !ms && b->w < rowTexels) b->w = rowTexels;
        if (copy && !mt && b->h < rows) b->h = rows;
        // Wrapped in T over more lines than TMEM holds: line y reads the same
        // TMEM words as line y mod (TMEM bytes / stride), so one such period is
        // the whole texture (a power of two dividing the mask; at least 2 for
        // the odd-line word swap).
        {
            u32 bytes = (t->size == 3 || (t->fmt == 2 && t->size <= 1)) ? 2048 : 4096;
            if (b->wrapT && stride && bytes % stride == 0)
            {
                u32 p = bytes / stride;
                if (p < 2) p = 2;
                if ((p & (p - 1)) == 0 && b->h > p && b->h % p == 0) b->h = p;
            }
        }
    }
}

static s32 mask_coord(u32 mask, int mirror, s32 v)
{
    if (mask)
    {
        s32 m = 1 << mask;
        if (mirror && (v & m)) v = ~v;
        v &= m - 1;
    }
    return v;
}

static IDirect3DTexture9 *lookup_texture(Xenos *x, u32 tileIndex, TexBinding *b);

// The texture of a tile, from the memo while neither TMEM nor the tile changed.
static IDirect3DTexture9 *get_texture(Xenos *x, u32 tileIndex, TexBinding *b)
{
    u32 t = tileIndex & 7, rf = x->st->rasterFlags & (RS_TLUT | RS_TLUT_TYPE);
    if (x->win.active && x->win.tile == t) return lookup_texture(x, t, b);
    if (x->memo[t].gen == x->tmemGen && x->memo[t].rasterFlags == rf && x->memo[t].tex)
    {
        *b = x->memo[t].b;
        return x->memo[t].tex;
    }
    x->memo[t].tex = lookup_texture(x, t, b);
    x->memo[t].b = *b;
    x->memo[t].gen = x->tmemGen;
    x->memo[t].rasterFlags = rf;
    return x->memo[t].tex;
}

// Makes room for `size` bytes at arenaHead (moving to the next chunk when it
// does not fit), evicting what an earlier lap left in a chunk entered.
static int arena_alloc(Xenos *x, u32 size, u32 *offset)
{
    u32 c;
    if (!x->arena || size > ARENA_CHUNK) return 0;
    if (x->arenaHead / ARENA_CHUNK != (x->arenaHead + size - 1) / ARENA_CHUNK || x->arenaHead % ARENA_CHUNK == 0)
    {
        u32 next = x->arenaHead % ARENA_CHUNK == 0 ? x->arenaHead : (x->arenaHead / ARENA_CHUNK + 1) * ARENA_CHUNK;
        if (next >= ARENA_BYTES) next = 0;
        x->arenaHead = next;
        c = next / ARENA_CHUNK;
        if (!x->arenaKeys[c].empty())
        {
            // The GPU may still read this chunk's textures. Used in this present:
            // unbind, wait for everything issued so far. Last used in an earlier
            // one: wait only for that present's fence, long passed (Yoshi's Story
            // reuses 2-3 chunks a frame for its scrolling strips: each full wait
            // cost ~2 ms).
            u32 k, last = x->arenaUse[c];
            x->dev->SetTexture(0, x->dummy);
            x->dev->SetTexture(1, x->dummy);
            if (last >= x->presentCount || x->presentCount < 8)
                x->dev->BlockOnFence(x->dev->InsertFence());
            else
                x->dev->BlockOnFence(x->presentFence[(x->presentCount - last <= 7 ? last : x->presentCount - 7) & 7]);
            for (k = 0; k < x->arenaKeys[c].size(); k++)
            {
                std::map<u64, TexEntry>::iterator it = x->textures.find(x->arenaKeys[c][k]);
                if (it != x->textures.end() && it->second.chunk == (int)c) x->textures.erase(it);
            }
            for (k = 0; k < x->arenaHeaders[c].size(); k++) delete x->arenaHeaders[c][k];
            x->arenaKeys[c].clear();
            x->arenaHeaders[c].clear();
            x->dev->InvalidateGpuCache(x->arena + (size_t)c * ARENA_CHUNK, ARENA_CHUNK, 0);
            x->tmemGen++;      // memos may point at the dropped textures
            x->retires++;      // both units now hold the dummy: rebind (setup_combined)
            x->stats.arenaEvictions++;
        }
    }
    *offset = x->arenaHead;
    x->arenaHead += (size + 4095) & ~4095u;
    return 1;
}

static void resolve_loads(Xenos *x);

// ---- Hi-res texture packs (.hts) ----
// The replacement for the texture a tile shows, or NULL. The pack identifies a
// texture by the Rice checksum of its texels in RDRAM, which the software RDP
// remembers per TMEM range (H64RdpLoadSrc). On success *hw x *hh is the
// replacement's size (any size) and *realW x *realH the N64 texture's real size.
// Reading and unpacking a pack texture takes a while (disk, zlib), and a scene change
// asks for hundreds at once: a long stall. Each frame may load only so many pixels
// of them; a texture that finds the budget spent is shown as the N64 picture for now
// (marked htsDeferred) and replaced by the pack's one in a later frame. 150K pixels
// (~1 ms): with 500K, Smash Remix's graphics worker, already near 16.7 ms a frame,
// spent 3-6 ms on new pack textures and fell to 47-54 FPS when they appeared.
#ifndef HTS_PIXELS_PER_FRAME
#define HTS_PIXELS_PER_FRAME 150000
#endif
static int hts_budget_ok(Xenos *x)
{
    if (x->htsBudgetFrame != x->presentCount) { x->htsBudgetFrame = x->presentCount; x->htsBudget = HTS_PIXELS_PER_FRAME; }
    return x->htsBudget > 0;
}

// A put-off replacement can be swapped in: loaded and (unless shown before) a frame with room; or it failed.
static int hts_retry_ok(Xenos *x, u64 key)
{
    int r = h64_hts_ready(x->hts, key);
    return r == 2 || r < 0 || (r == 1 && hts_budget_ok(x));
}

static const u32 *hts_replacement(Xenos *x, const H64RdpTile *t, const TexBinding *b, u32 *hw, u32 *hh, u32 *realW, u32 *realH, int *deferred,
                                  u64 *pendingKey)
{
    const H64RdpState *st = x->st;
    const u8 *ram = st->loadRam ? st->loadRam : x->sys->rdram;
    const H64RdpLoadSrc *ls = NULL;
    const u16 *pal = NULL;
    const u32 *px;
    u32 n, tw = tile_extent(t->slo, t->shi), th = tile_extent(t->tlo, t->thi), cw, chh, rowBytes, pw, ph;
    u32 ms = t->maskS ? 1u << (t->maskS > 10 ? 10 : t->maskS) : 0, mt = t->maskT ? 1u << (t->maskT > 10 ? 10 : t->maskT) : 0;
    int ci = 0;
    u64 crc;
    for (n = 0; n < 16; n++)
        if (st->loadSrc[n].valid && st->loadSrc[n].tmemOff == (t->offset & 0xFFF)) { ls = &st->loadSrc[n]; break; }
    if (++x->htsLookups % 500 == 0) H64_INFO("[hts] lookups %u, hits %u, misses %u, put off %u", x->htsLookups, x->htsHits, x->htsMisses, x->htsDeferredCount);
    if (!ls || ls->addr >= H64_RDRAM_SIZE)
    {
        if (x->htsLogged < 40)
        {
            x->htsLogged++;
            H64_INFO("[hts] no load source: tile offset %X fmt %u size %u %ux%u; loads known: %X-%X %X-%X %X-%X %X-%X (valid %d%d%d%d)",
                     t->offset, t->fmt, t->size, tw, th,
                     st->loadSrc[0].tmemOff, st->loadSrc[0].tmemEnd, st->loadSrc[1].tmemOff, st->loadSrc[1].tmemEnd,
                     st->loadSrc[2].tmemOff, st->loadSrc[2].tmemEnd, st->loadSrc[3].tmemOff, st->loadSrc[3].tmemEnd,
                     st->loadSrc[0].valid, st->loadSrc[1].valid, st->loadSrc[2].valid, st->loadSrc[3].valid);
        }
        return NULL;
    }
    // hts_fix5 tried making this match tile_layout's b->w/b->h (mask only shrinks a
    // wrapped/mirrored axis, not a clamped one). Reverted: a log taken with that
    // change showed a texture that used to hit (deformed) now missing outright, so
    // the pack's checksum really is taken over ms x mt regardless of clamp - this
    // line matched it correctly all along. The deformation is below instead: a
    // clamped tile with a mask smaller than its extent repeats its ms x mt texels
    // over the rest of the tile (the TMEM address wraps), which hts_fill did not.
    if (ms && ms < tw) tw = ms;   // the size the game uses (verify against GlideN64 on odd sizes)
    if (x->debug == 25 && (b->w != tw || b->h != th) && !b->ox && !b->oy) return NULL;   // 25: only plain cases (decoded size = image size)
    if (mt && mt < th) th = mt;
    // The area the checksum covers, as GLideN64 (TextureCache::_loadHiresTexture)
    // takes it - the packs are made with it. A LOAD_TILE texture is the area
    // loaded (not the render tile's: OoT's sky is loaded in parts, and most of its
    // panels missed); a LOAD_BLOCK one the mask, unless the axis is clamped (a tile
    // without a mask counts as clamped) and at most 256 texels. tw x th stays the
    // N64 texture's size the replacement is scaled to. xenosdebug=27: the old area.
    cw = tw; chh = th;
    if (x->debug == 27) rowBytes = ls->block ? ((tw << t->size) + 1) >> 1 : ls->rowBytes;
    else if (!ls->block)
    {
        cw = ls->w < ls->imgWidth ? ls->w : ls->imgWidth;
        if (ls->size > t->size) cw <<= ls->size - t->size;
        chh = ls->h;
        rowBytes = ls->rowBytes;
    }
    else
    {
        u32 fullW = tile_extent(t->slo, t->shi), fullH = tile_extent(t->tlo, t->thi);
        u32 maskW = ms ? ms : fullW, maskH = mt ? mt : fullH;
        int clampS = (t->flags & TILE_CLAMP_S) || !t->maskS, clampT = (t->flags & TILE_CLAMP_T) || !t->maskT;
        cw = clampS && fullW <= 256 ? (maskW < fullW ? maskW : fullW) : maskW;
        chh = (clampT && fullH <= 256) || maskH > 256 ? (maskH < fullH ? maskH : fullH) : maskH;
        rowBytes = t->stride ? (t->size == 3 ? t->stride * 2 : t->stride) : ((cw << t->size) + 1) >> 1;
    }
    if (!cw || !chh || !rowBytes || (u64)ls->addr + (u64)(chh - 1) * rowBytes + (((cw << t->size) + 1) >> 1) > H64_RDRAM_SIZE)
    {
        if (x->htsLogged < 40)
        {
            x->htsLogged++;
            H64_INFO("[hts] source out of range: addr %06X rowBytes %u %ux%u size %u block %d", ls->addr, rowBytes, cw, chh, t->size, ls->block);
        }
        return NULL;
    }
    if (t->size <= 1 && (x->debug == 27 ? t->fmt == 2 && (st->rasterFlags & RS_TLUT)
                                          : t->fmt == 2 || (st->rasterFlags & RS_TLUT)))   // GLideN64: a TLUT or a CI format
    {
        ci = t->size == 0 ? 4 : 8;
        pal = st->tlutEntries + (t->size == 0 ? (t->palette & 15) * 16 : 0);
    }
    // A wrapped axis whose tile is narrower than its mask (a background scrolled through a tile
    // one row high, the mask repeating it - Smash Remix's Raid Blue: 64x1 with mask 64x64):
    // the checksum - and so the pack's picture - is the mask's whole area, and the picture is
    // mapped on that, not on the tile's one row (each row of it was the picture's first: streaks).
    if (ms && tw < ms && cw == ms) tw = ms;
    if (mt && th < mt && chh == mt) th = mt;
    crc = h64_hts_checksum(ram + ls->addr, cw, chh, t->size, rowBytes, pal, ci);
    px = NULL;
    {
        u64 use = 0;
        if (crc && h64_hts_has(x->hts, crc)) use = crc;
        else if (pal && h64_hts_has(x->hts, crc & 0xFFFFFFFFull)) use = crc & 0xFFFFFFFFull;   // packs made without the palette checksum
        // The texels match but not the palette: games animate palette colours (Smash
        // Remix's stages: one texture came with 4 palette checksums in a match, none
        // the pack's), and the pack holds the one the dumper saw - HD only on the frames
        // that matched it, flickering. Taken when the pack has that texture with a
        // single palette (OoT's sky has 4, by time of day: left alone). xenosdebug=27: not.
        else if (pal && x->debug != 27) use = h64_hts_by_texture(x->hts, (u32)crc);
        if (use)
        {
            // Read and unpacked on the pack's worker threads (h64_hts_request): the N64
            // picture is drawn until it is ready, then swapped in a frame with room. One
            // shown before (palette animation, the cache dropped it) needs no room.
            int got = h64_hts_take(x->hts, use, hts_budget_ok(x), &px, &pw, &ph);
            if (got == 0)
            {
                h64_hts_request(x->hts, use);
                x->htsDeferredCount++; *deferred = 1; *pendingKey = use;
                // A palette that animates asks for one pack texture after another: until
                // this one is in, the one shown for the previous colours stands in (the
                // N64 picture between them flickered). Only small enough to land in the
                // arena: those are swapped for the right one later (see e.htsDeferred).
                if (!(pal && h64_hts_take_alike(x->hts, (u32)use, use, &px, &pw, &ph) && pw * ph * 4 <= ARENA_CHUNK / 2)) return NULL;
            }
            else if (got == 1) x->htsBudget -= (s32)(pw * ph);
            else if (got < 0) px = NULL;
            if (got > 0) *pendingKey = use;   // the key taken: its DXT blocks (lookup_texture), not a put-off one (*deferred is 0)
        }
    }
    if (!px)
    {
        x->htsMisses++;
        // Each checksum once, for the first 300: the first 40 lines alone were
        // gone before the game reached the textures that matter (OoT's sky).
        if (x->htsMissLog.size() < (x->gfxLog ? 3000u : 300u) && x->htsMissLog.insert(std::make_pair(crc, 1)).second)
        {
            H64_INFO("[hts] miss %016llX: %ux%u (tile %ux%u) fmt %u size %u rowBytes %u src %06X %s%s; load %ux%u size %u img %u, tmem %X", (unsigned long long)crc,
                     cw, chh, tw, th, t->fmt, t->size, rowBytes, ls->addr, ls->block ? "block" : "tile", pal ? " (palette)" : "",
                     ls->w, ls->h, ls->size, ls->imgWidth, t->offset);
            if (pal)
                H64_INFO("[hts]   palette %u (cimax %u): %04X %04X %04X %04X %04X %04X %04X %04X %04X %04X %04X %04X %04X %04X %04X %04X",
                         t->palette, h64_hts_cimax(ram + ls->addr, cw, chh, t->size, rowBytes, ci), pal[0], pal[1], pal[2], pal[3], pal[4], pal[5],
                         pal[6], pal[7], pal[8], pal[9], pal[10], pal[11], pal[12], pal[13], pal[14], pal[15]);
        }
        return NULL;
    }
    if (pw > 4096 || ph > 4096)   // packs may use any size (not a multiple of the N64 texture's); past HTS_MAX_SIDE scaled down
    {
        H64_INFO("[hts] %016llX: replacement %ux%u is too large, ignored", (unsigned long long)crc, pw, ph);
        return NULL;
    }
    if ((u64)pw * ph < (u64)tw * th)
    {
        // Fewer texels than the N64's own picture (a pack's low-resolution variant: Smash Remix
        // Ultimate 480p gives Raid Blue's 300x6 sky strips 204x1, the sky drawn as streaks):
        // the N64's is the better one. Not when it is wholly transparent: that one is the
        // pack hiding the part on purpose (its menus' strips, drawn by other pictures).
        u32 k, n = pw * ph;
        int seen = 0;
        for (k = 0; k < n && !seen; k++) seen = (px[k] >> 24) != 0;
        if (seen)
        {
            if (x->htsLogged < 40)
            {
                x->htsLogged++;
                H64_INFO("[hts] %016llX: replacement %ux%u smaller than the N64's %ux%u, the N64's kept", (unsigned long long)crc, pw, ph, tw, th);
            }
            return NULL;
        }
    }
    x->htsHits++;
    if (x->htsHits <= 10) H64_INFO("[hts] hit %016llX: %ux%u -> %ux%u", (unsigned long long)crc, tw, th, pw, ph);
    else if (x->gfxLog && x->htsHitLog.size() < 3000 && x->htsHitLog.insert(std::make_pair(crc, 1)).second)
    {
        // Graphics log: every replacement once - the N64 texture, how it is drawn, how much of
        // the pack's picture is opaque (a part of a scene missing with packs on: its texture).
        u32 k, opaque = 0, n = pw * ph;
        for (k = 0; k < n; k++) opaque += (px[k] >> 24) >= 0x80;
        H64_INFO("[hts] used %016llX: N64 %ux%u fmt %u size %u%s, pack %ux%u, %u%% opaque, %s%s%s, blend alpha %u",
                 (unsigned long long)crc, tw, th, t->fmt, t->size, pal ? " (palette)" : "", pw, ph, n ? opaque * 100 / n : 0,
                 (st->rasterFlags & RS_COPY) ? "copy" : x->win.active ? "rectangle" : "triangles",
                 (st->rasterFlags & RS_ALPHA_TEST) ? ", alpha test" : "", (st->rasterFlags & RS_CVG_TIMES_ALPHA) ? ", cvg x alpha" : "",
                 st->blendColor & 0xFF);
    }
    *hw = pw; *hh = ph; *realW = tw; *realH = th;
    (void)b;
    return px;
}

// The replacement (pw x ph) for an N64 texture of tw x th real texels, into
// dst (uw x uh) for the b->w x b->h the tile addresses: a mask can make the N64
// texture wider than its image, and the tile's own addressing continues there.
//
// "continues there" is a repeat, not a hold: a clamped tile with a mask smaller
// than its declared extent (tw/th here, from the checksummed region) still reads
// TMEM through that mask, so the same ms x mt texels repeat across the rest of
// the tile - the N64 and the pack's dump tool both see that repeat. Folding a
// clamped axis to n-1 instead of wrapping stretched the replacement to its last
// column/row for the part past the first repeat (deformed faces, shields), so a
// clamped axis is never held at the edge here, only wrapped or mirrored.
//
// The position is folded whole (texel and the part inside it): folding only the
// texel turned a mirrored period's texels around but left the pack's pixels inside
// each one in their forward order - in the mirrored half every N64 texel's block
// of pack pixels came out backwards, a saw-tooth that tore Smash Remix's Mario
// (the right half of the face, the cap's M).
static float hts_fold(float v, u32 n, int mirror)
{
    float fn = (float)n, m;
    if (v < fn) return v;
    if (mirror)
    {
        m = fmodf(v, 2.0f * fn);
        return m < fn ? m : 2.0f * fn - m;
    }
    return fmodf(v, fn);
}

// mirrorS/mirrorT: the tile's real TILE_MIRROR_S/T bits (not b->mirrorS/b->mirrorT,
// which tile_layout already forces false whenever the axis is clamped - clamp and
// mirror are independent RDP bits: clamp governs addressing past the declared tile,
// mirror governs the TMEM pattern inside a mask, and a tile can set both at once
// (clamp for the outer edge, mask+mirror to mirror half a texture into the other -
// a common trick for symmetric faces/emblems, e.g. Mario's cap/shield). Folding with
// the already-cleared b->mirrorS repeated the first half instead of mirroring it:
// same position as the left half, not a reflection (the right-half regression after
// the first wrap fix).
static void hts_fill(u32 *dst, u32 uw, u32 uh, const u32 *src, u32 pw, u32 ph, const TexBinding *b, u32 tw, u32 th,
                      int mirrorS, int mirrorT)
{
    // b->ox, b->oy: the decoded picture is a window of the tile starting there (flat objects
    // drawn as rectangles); the window lies inside the tile (the caller checks), so only
    // the plain mapping and the padding past the image of a masked tile remain.
    static std::vector<u32> colmap;
    u32 X, Y;
    if (!b->ox && !b->oy && uw == pw && uh == ph && b->w == tw && b->h == th) { memcpy(dst, src, (size_t)pw * ph * 4); return; }
    colmap.resize(uw);
    for (X = 0; X < uw; X++)   // computed once per column, not per pixel
    {
        float fx = (float)b->ox + ((float)X + 0.5f) * (float)b->w / (float)uw;   // in N64 texels, the pixel's centre (exact under a mirror)
        u32 sx;
        fx = hts_fold(fx, tw, mirrorS);   // a clamped axis repeats past tw (see hts_fold), never holds the edge
        sx = (u32)(fx * (float)pw / (float)tw);
        colmap[X] = sx >= pw ? pw - 1 : sx;
    }
    for (Y = 0; Y < uh; Y++)
    {
        float fy = (float)b->oy + ((float)Y + 0.5f) * (float)b->h / (float)uh;
        u32 sy;
        const u32 *row;
        u32 *out = dst + (size_t)Y * uw;
        fy = hts_fold(fy, th, mirrorT);   // a clamped axis repeats past th (see hts_fold), never holds the edge
        sy = (u32)(fy * (float)ph / (float)th);
        row = src + (size_t)(sy >= ph ? ph - 1 : sy) * pw;
        for (X = 0; X < uw; X++) out[X] = row[colmap[X]];
    }
}

// Power of two at or above v (at most 2048): wrapped or mirrored axes of a linear
// texture are kept to powers of two, as every texture the renderer made before
// packs was (the mask size). Rounded up so no detail of the pack is lost.
static u32 hts_pow2(u32 v)
{
    u32 p = 1;
    while (p < v && p < 2048) p *= 2;
    return p;
}

static IDirect3DTexture9 *lookup_texture(Xenos *x, u32 tileIndex, TexBinding *b)
{
    const H64RdpState *st = x->st;
    const H64RdpTile *t = &st->tiles[tileIndex & 7];
    int tlut = (st->rasterFlags & RS_TLUT) != 0, tlutType = (st->rasterFlags & RS_TLUT_TYPE) != 0;
    u64 key = 0xCBF29CE484222325ull;
    u32 rowBytes, rows, i, y;
    std::map<u64, TexEntry>::iterator it;
    TexEntry e;
    D3DLOCKED_RECT lr;
    tile_layout(t, b, (st->rasterFlags & RS_COPY) != 0, x->sys->options.gfxMaskToTile);
    b->hires = 0;
    if (x->win.active && x->win.tile == (tileIndex & 7))
    {
        // Per axis, decode only the texels sampled, when that is at most half
        // the texture. A clamped axis keeps the clamp (window inside [0, w)); a
        // wrapped or mirrored one is decoded through its mask over any range
        // (OoT's backgrounds: 1024x1024 mirrored tiles sampled by narrow strips)
        // and the window is then clamped.
        // A clamped axis without a mask spans the whole tile here, also past
        // what TMEM holds (tile_layout cuts the full decode there): its texels
        // read TMEM again from the start, as the RDP does. Knife Edge's font
        // (64x160 I4 tiles, 32-byte rows) showed glyphs below row 128 as bars
        // of the last row.
        s32 lo = x->win.s0, hi = x->win.s1;
        s32 fullS = b->clampS && !t->maskS ? (s32)tile_extent(t->slo, t->shi) : (s32)b->w;
        s32 fullT = b->clampT && !t->maskT ? (s32)tile_extent(t->tlo, t->thi) : (s32)b->h;
        if (b->clampS) { if (lo < 0) lo = 0; if (hi > fullS - 1) hi = fullS - 1; }
        if (lo <= hi && (u32)(hi - lo + 1) * 2 <= (u32)fullS)
        {
            b->ox = lo; b->w = (u32)(hi - lo + 1);
            b->clampS = 1; b->mirrorS = b->wrapS = 0;
        }
        lo = x->win.t0; hi = x->win.t1;
        if (b->clampT) { if (lo < 0) lo = 0; if (hi > fullT - 1) hi = fullT - 1; }
        if (lo <= hi && (u32)(hi - lo + 1) * 2 <= (u32)fullT)
        {
            b->oy = lo; b->h = (u32)(hi - lo + 1);
            b->clampT = 1; b->mirrorT = b->wrapT = 0;
        }
    }
    // Key: what the decode depends on (not the tile's position: the same texels
    // loaded for another place would be decoded again; GoldenEye's intro made
    // ~300 small new textures a frame), the TMEM rows it covers and the palette.
    {
        u32 k[5];
        k[0] = t->offset;
        k[1] = t->stride;
        k[2] = (u32)t->fmt | (u32)t->size << 8 | (u32)t->palette << 16;
        k[3] = (u32)t->maskS | (u32)t->maskT << 8 | (u32)t->flags << 16;
        k[4] = 0;
        if (t->fmt == 1 && t->size == 2)
            k[4] = 0x80000000u | (st->rasterFlags & RS_BILERP0 ? 1u : 0u) |
                   ((u32)(st->convert[0] & 0x3FF) << 1) ^ ((u32)(st->convert[1] & 0x3FF) << 11) ^ ((u32)(st->convert[2] & 0x3FF) << 21) ^
                   ((u32)(st->convert[3] & 0x3FF) << 7);
        key = fnv64(key, (const u8 *)k, sizeof(k));
    }
    key = fnv64(key, (const u8 *)&b->w, sizeof(b->w));
    key = fnv64(key, (const u8 *)&b->h, sizeof(b->h));
    key = fnv64(key, (const u8 *)&b->ox, sizeof(b->ox));
    key = fnv64(key, (const u8 *)&b->oy, sizeof(b->oy));
    i = (u32)(tlut | tlutType << 1);
    key = fnv64(key, (const u8 *)&i, sizeof(i));
    rowBytes = t->stride ? t->stride : 8;
    {
        // The TMEM rows the decode reads: [oy, oy + h] (+1: bilinear), or with
        // a T mask the masked rows from 0. Hashing all of TMEM for every
        // windowed rectangle cost GoldenEye ~30 ms per frame.
        u32 firstRow = 0;
        u64 h0 = h64_prof_now(x->sys);
        // A clamped axis never samples row h: hashing it made the key change
        // with whatever an earlier load left there (Quake II's paused frame,
        // 80 strips of 320x3: every strip decoded again every frame).
        if (t->maskT && b->h >= (1u << t->maskT)) rows = 1u << t->maskT;
        else if (t->maskT) rows = b->h + 1;   // gfxMaskToTile: the tile's rows (+1: bilinear)
        else { firstRow = b->oy; rows = b->h + (b->clampT ? 0 : 1); }
        if (rowBytes * rows > 4096) { rows = 4096 / rowBytes; firstRow = 0; }
        {
            // The rows are contiguous in TMEM (wrapping at 4 KB): one or two ranges.
            u32 off = (t->offset + firstRow * rowBytes) & 0xFFF, n = rows * rowBytes, first = n;
            if (off + first > 4096) first = 4096 - off;
            key = mem_hash(key, st->tmem + off, first);
            if (first < n) key = mem_hash(key, st->tmem, n - first);
            if (t->size == 3 && t->fmt == 0)
            {
                // 32-bit textures: the other half of each texel is 2 KB further.
                for (y = firstRow; y < firstRow + rows; y++)
                {
                    u32 o = (t->offset + y * rowBytes) & 0xFFF, m = rowBytes;
                    if (o + m > 4096) m = 4096 - o;
                    key = mem_hash(key, st->tmem + ((o | 0x800) & 0xFFF), m);
                }
            }
        }
        x->stats.tHash += h64_prof_now(x->sys) - h0;
    }
    if (tlut)
    {
        // Only the palette the texture can use: 16 entries (4-bit, palette
        // number from the tile) or 256; each entry is written 4 times (8 bytes).
        if (t->size == 0) key = mem_hash(key, st->tmem + 0x800 + ((t->palette & 15) << 7), 128);
        else key = mem_hash(key, st->tmem + 0x800, 0x800);
    }
    it = x->textures.find(key);
    // A put-off replacement whose loaded pixels were dropped untaken (HTS_READY_BYTES) is asked for again.
    if (it != x->textures.end() && it->second.htsDeferred && x->hts && x->hiTex) h64_hts_request(x->hts, it->second.htsKey);
    if (it != x->textures.end() && x->debug != 12 &&   // xenosdebug=12: every texture decoded again (diagnosis)
        !(it->second.htsDeferred && x->hts && x->hiTex && hts_retry_ok(x, it->second.htsKey)))   // a put-off replacement that can come now
    {
        b->hires = it->second.hires;
        if (it->second.chunk >= 0) x->arenaUse[it->second.chunk] = x->presentCount;
        return it->second.tex;
    }
    if (it != x->textures.end()) x->textures.erase(it);
    if (x->debug == 8 && x->presentCount >= x->debugFrom && x->presentCount < x->debugFrom + 2)
    {
        // xenosdebug=8: every texture decoded during two frames (cache misses).
        u32 th = 0, k;
        for (k = 0; k < 4096; k += 4) th = th * 31 + h64_load_be32(st->tmem + k);
        H64_INFO("[xtex] miss at present %u: tile %u fmt %u size %u tlut %d/%d pal %u off %03X stride %u mask %u/%u flags %X "
                 "%ux%u at %d,%d win %d | last image %06X | key %08X%08X tmem %08X", x->presentCount, tileIndex & 7, t->fmt, t->size,
                 tlut, tlutType, t->palette, t->offset, t->stride, t->maskS, t->maskT, t->flags, b->w, b->h, b->ox, b->oy,
                 x->win.active && x->win.tile == (tileIndex & 7), st->texAddr, (u32)(key >> 32), (u32)key, th);
    }

    u32 uw = b->w, uh = b->h, hrW = 0, hrH = 0, hrRealW = 1, hrRealH = 1;
    int hrDeferred = 0;
    u64 hrKey = 0;
    const u32 *hires = NULL;
    if (x->hts && x->hiTex && !(t->fmt == 1 && t->size == 2) &&
        !(x->debug == 26 && (x->win.active || b->ox || b->oy)) &&         // 26: none for flat objects (rectangles)
        !(x->debug == 22 && (st->rasterFlags & RS_COPY)) &&              // xenosdebug=22: no packs in copy mode
        !(x->debug == 24 && (b->wrapS || b->mirrorS || b->wrapT || b->mirrorT)))   // 24: none on wrapped or mirrored axes
    {
        hires = hts_replacement(x, t, b, &hrW, &hrH, &hrRealW, &hrRealH, &hrDeferred, &hrKey);
        // A window (a rectangle samples part of the tile) must lie inside the image: past it the tile's own
        // addressing would apply, which the plain mapping does not reproduce.
        if (hires && (b->ox < 0 || b->oy < 0 || (u32)b->ox + b->w > hrRealW || (u32)b->oy + b->h > hrRealH) && (b->ox || b->oy)) hires = NULL;
        if (hires)
        {
            uw = (b->w * hrW + hrRealW / 2) / hrRealW; uh = (b->h * hrH + hrRealH / 2) / hrRealH;
            // A tile repeating its image (a mask, a wide extent) repeats the pack's too: at
            // the pack's scale a 32x32 floor drawn 10 times over came to 2560x2560, and a
            // few of those filled the texture memory every frame (Smash Bros.' stages,
            // 1 fps; at 1024 still 3). Past the side allowed the scale comes down, never
            // under the N64's: a repeated image has its detail spread over the repeats.
            u32 side = b->w > hrRealW || b->h > hrRealH ? HTS_MAX_SIDE_REPEAT : HTS_MAX_SIDE;
            if (uw > side || uh > side)
            {
                float f = (float)side / (float)(uw > uh ? uw : uh);
                uw = (u32)(uw * f); uh = (u32)(uh * f);
                if (uw < b->w) uw = b->w;
                if (uh < b->h) uh = b->h;
            }
            if (uw < 1) uw = 1;
            if (uh < 1) uh = 1;
            if (b->wrapS || b->mirrorS) uw = hts_pow2(uw);
            if (b->wrapT || b->mirrorT) uh = hts_pow2(uh);
            if (uw > 4096 || uh > 4096) { hires = NULL; uw = b->w; uh = b->h; }
            else if (x->htsDetail < (x->gfxLog ? 1000u : 60u) && (hrW >= 200 || hrH >= 200 || b->w != hrRealW || b->h != hrRealH))
            {
                // What a replacement does to a texture whose shape is not the plain case (stretching, backgrounds).
                x->htsDetail++;
                H64_INFO("[hts] use fmt %u size %u: N64 image %ux%u, decoded %ux%u, pack %ux%u -> %ux%u, mask %u/%u clamp %d/%d mirror %d/%d tile mirror %d/%d copy %d rect %d stride %u",
                         t->fmt, t->size, hrRealW, hrRealH, b->w, b->h, hrW, hrH, uw, uh, t->maskS, t->maskT, b->clampS, b->clampT,
                         b->mirrorS, b->mirrorT, (t->flags & TILE_MIRROR_S) != 0, (t->flags & TILE_MIRROR_T) != 0,
                         (st->rasterFlags & RS_COPY) != 0, x->win.active, t->stride);
            }
        }
    }
    // A replacement used as it is (no window, no repeat, no rescale) whose record is DXT: its
    // blocks go to the GPU as they are, which reads DXT itself - no unpacking or copying of
    // A8R8G8B8 here, 4 to 8 times less to upload and to hold (GoldenEye's stutters on new
    // areas: ~40 ms a frame making textures). xenosdebug=28: never.
    int dxt = 0;
    const u8 *dxtBlocks = NULL;
    u32 dxtSize = 0;
    // Any size: the record's blocks cover the edge blocks of a size that is not a multiple
    // of 4, and Xenos samples only the texture's own texels (Smash Remix Ultimate's 480p
    // pack: 10264 of its 13434 DXT textures, 86x39 and the like, were unpacked by the CPU).
    if (hires && !hrDeferred && hrKey && x->debug != 28 && !b->ox && !b->oy && uw == hrW && uh == hrH && b->w == hrRealW && b->h == hrRealH)
    {
        dxt = h64_hts_take_dxt(x->hts, hrKey, &dxtBlocks, &dxtSize);
        if (dxt && dxtSize < tex_bytes(uw, uh, dxt)) dxt = 0;
    }
    if (x->textures.size() >= MAX_TEXTURES || x->textureBytes + tex_bytes(uw, uh, dxt) > texture_budget(x))
    {
        retire_all_textures(x);
        x->stats.retires++;
    }
    u64 d0 = h64_prof_now(x->sys);
    e.tex = NULL;
    e.htsDeferred = 0;
    e.htsKey = 0;
    e.w = uw;
    e.h = uh;
    e.chunk = -1;
    e.dxt = dxt;
    e.hires = hires != NULL;
    b->hires = e.hires;
    if (dxt)
    {
        // The blocks as they are, each 16-bit word big-endian (the DXT formats read memory 8in16).
        std::map<u32, std::vector<IDirect3DTexture9 *> >::iterator pit = x->pool.find(tex_pool_key(uw, uh, dxt));
        u32 rowBytes = ((uw + 3) / 4) * (dxt == 1 ? 8 : 16), rows = (uh + 3) / 4, xx;
        if (pit != x->pool.end() && !pit->second.empty())
        {
            e.tex = pit->second.back();
            pit->second.pop_back();
            x->poolBytes -= tex_bytes(uw, uh, dxt);
            x->poolCount--;
        }
        else
        {
            u64 c0 = h64_prof_now(x->sys);
            D3DFORMAT f = dxt == 1 ? D3DFMT_LIN_DXT1 : dxt == 3 ? D3DFMT_LIN_DXT3 : D3DFMT_LIN_DXT5;
            if (FAILED(x->dev->CreateTexture(uw, uh, 1, 0, f, D3DPOOL_DEFAULT, &e.tex, NULL)) || !e.tex) e.tex = NULL;
            else x->stats.textureCreates++;
            x->stats.tCreate += h64_prof_now(x->sys) - c0;
        }
        if (e.tex)
        {
            u64 l0 = h64_prof_now(x->sys);
            if (SUCCEEDED(e.tex->LockRect(0, &lr, NULL, 0)))
            {
                for (y = 0; y < rows; y++)
                {
                    const u8 *src = dxtBlocks + y * rowBytes;
                    u8 *dst = (u8 *)lr.pBits + y * lr.Pitch;
                    for (xx = 0; xx < rowBytes; xx += 2) { dst[xx] = src[xx + 1]; dst[xx + 1] = src[xx]; }
                }
                e.tex->UnlockRect(0);
            }
            x->stats.tLock += h64_prof_now(x->sys) - l0;
            x->textureBytes += tex_bytes(uw, uh, dxt);
            x->stats.htsDxt++;
            e.htsDeferred = 0;
            e.htsKey = hrKey;
            x->textures[key] = e;
            x->stats.tDecode += h64_prof_now(x->sys) - d0;
            x->stats.textureUploads++;
            x->stats.texelsDecoded += b->w * b->h;
            return e.tex;
        }
        e.dxt = dxt = 0;   // no texture: the pixels then, as before
    }
    {
        // Decode into a cached buffer first: texture memory is write-combined.
        u32 count = uw * uh, xx, ciPal[256];
        u64 f0 = h64_prof_now(x->sys);
        // CI4/CI8 through a palette: its entries converted once, then a table per texel.
        int ci = !hires && tlut && h64_rdp_ci_palette(st, t, tlutType, ciPal);
        if (x->decodeBuf.size() < count) x->decodeBuf.resize(count);
        if (hires) hts_fill(&x->decodeBuf[0], uw, uh, hires, hrW, hrH, b, hrRealW, hrRealH,
                             (t->flags & TILE_MIRROR_S) != 0, (t->flags & TILE_MIRROR_T) != 0);
        else for (y = 0; y < uh; y++)
        {
            s32 ty = mask_coord(t->maskT, (t->flags & TILE_MIRROR_T) != 0, (s32)y + b->oy);
            if (ci) { h64_rdp_fetch_row_ci(st, t, (u32)b->ox, (u32)ty, uw, ciPal, &x->decodeBuf[y * uw]); continue; }
            if (h64_rdp_fetch_row_argb(st, t, (u32)b->ox, (u32)ty, uw, tlut, &x->decodeBuf[y * uw])) continue;
            if (t->fmt == 1 && t->size == 2 && !tlut)
            {
                // YUV: converted to RGB as the texture filter does without
                // bilinear filtering (SETCONVERT K0..K3; the combiner applies
                // K4/K5). Raw u/v/y showed Vigilante 8's menu green and pink.
                // With the filter on, the RDP blends first: same conversion.
                for (xx = 0; xx < uw; xx++)
                {
                    H64RdpTexel yuv, rgb;
                    s32 sx = mask_coord(t->maskS, (t->flags & TILE_MIRROR_S) != 0, (s32)xx + b->ox), c[3], i;
                    h64_rdp_fetch_yuv(st, t, (u32)sx, (u32)ty, &yuv);
                    yuv.c[0] &= 0x1FF; yuv.c[1] &= 0x1FF;   // 9-bit as the filter passes them
                    h64_rdp_texture_convert(&yuv, st->convert, &rgb);
                    for (i = 0; i < 3; i++) c[i] = rgb.c[i] < 0 ? 0 : rgb.c[i] > 255 ? 255 : rgb.c[i];
                    x->decodeBuf[y * uw + xx] = 0xFF000000u | ((u32)c[0] << 16) | ((u32)c[1] << 8) | (u32)c[2];
                }
                continue;
            }
            for (xx = 0; xx < uw; xx++)
            {
                H64RdpTexel tx;
                s32 sx = mask_coord(t->maskS, (t->flags & TILE_MIRROR_S) != 0, (s32)xx + b->ox);
                h64_rdp_fetch_texel(st, t, (u32)sx, (u32)ty, tlut, tlutType, &tx);
                if (t->fmt == 2 && !tlut) tx.c[3] = tx.c[0];   // CI without TLUT: index as intensity
                x->decodeBuf[y * uw + xx] = ((u32)(tx.c[3] & 0xFF) << 24) | ((u32)(tx.c[0] & 0xFF) << 16) |
                                             ((u32)(tx.c[1] & 0xFF) << 8) | (u32)(tx.c[2] & 0xFF);
            }
        }
        x->stats.tFill += h64_prof_now(x->sys) - f0;
        if (x->debug == 17 && x->debugLines < 60)
        {
            // xenosdebug=17: the first texels of each texture decoded (diagnosis).
            x->debugLines++;
            H64_INFO("[xtex] decoded tile %u fmt %u size %u tlut %d %ux%u at %d,%d: %08X %08X %08X %08X | mid %08X", tileIndex & 7, t->fmt,
                     t->size, tlut, uw, uh, b->ox, b->oy, x->decodeBuf[0], x->decodeBuf[1 % count], x->decodeBuf[2 % count],
                     x->decodeBuf[3 % count], x->decodeBuf[count / 2]);
        }
    }
    {
        // Linear textures: rows 256-byte aligned, data 4 KB aligned.
        u32 pitch = (uw * 4 + 255) & ~255u, offset;
        if (!(x->sys->options.gfxBigTexPool && pitch * uh > ARENA_CHUNK / 2) && arena_alloc(x, pitch * uh, &offset))
        {
            u64 c0 = h64_prof_now(x->sys);
            IDirect3DTexture9 *t9 = new D3DTexture;
            u8 *dst = x->arena + offset;
            XGSetTextureHeader(uw, uh, 1, 0, D3DFMT_LIN_A8R8G8B8, (D3DPOOL)0, 0, XGHEADER_CONTIGUOUS_MIP_OFFSET, pitch, t9, NULL, NULL);
            XGOffsetResourceAddress(t9, dst);
            for (y = 0; y < uh; y++) memcpy(dst + y * pitch, &x->decodeBuf[y * uw], uw * 4);
            __sync();   // out of the write-combining buffers before the GPU reads it
            e.tex = t9;
            e.chunk = (int)(offset / ARENA_CHUNK);
            x->arenaUse[e.chunk] = x->presentCount;
            x->arenaKeys[e.chunk].push_back(key);
            x->arenaHeaders[e.chunk].push_back(t9);
            x->stats.arenaTextures++;
            x->stats.tCreate += h64_prof_now(x->sys) - c0;
        }
    }
    if (!e.tex)
    {
        std::map<u32, std::vector<IDirect3DTexture9 *> >::iterator pit = x->pool.find((uw << 16) | uh);
        if (pit != x->pool.end() && !pit->second.empty())
        {
            e.tex = pit->second.back();
            pit->second.pop_back();
            x->poolBytes -= uw * uh * 4;
            x->poolCount--;
        }
        else
        {
            u64 c0 = h64_prof_now(x->sys);
            if (FAILED(x->dev->CreateTexture(uw, uh, 1, 0, D3DFMT_LIN_A8R8G8B8, D3DPOOL_DEFAULT, &e.tex, NULL)) || !e.tex)
                return x->dummy;
            x->stats.textureCreates++;
            x->stats.tCreate += h64_prof_now(x->sys) - c0;
        }
        {
            u64 l0 = h64_prof_now(x->sys);
            if (SUCCEEDED(e.tex->LockRect(0, &lr, NULL, 0)))
            {
                for (y = 0; y < uh; y++)
                    memcpy((u8 *)lr.pBits + y * lr.Pitch, &x->decodeBuf[y * uw], uw * 4);
                e.tex->UnlockRect(0);
            }
            x->stats.tLock += h64_prof_now(x->sys) - l0;
        }
        x->textureBytes += e.w * e.h * 4;
    }
    e.htsDeferred = hrDeferred && e.chunk >= 0;   // only arena pictures can be dropped safely when the replacement is ready
    e.htsKey = hrKey;
    x->textures[key] = e;
    x->stats.tDecode += h64_prof_now(x->sys) - d0;
    x->stats.textureUploads++;
    x->stats.texelsDecoded += b->w * b->h;
    if (b->w * b->h >= 65536) x->stats.bigCount++;
    if (b->w * b->h > x->stats.bigW * x->stats.bigH)
    {
        x->stats.bigW = b->w; x->stats.bigH = b->h;
        x->stats.bigFmt = t->fmt; x->stats.bigSize = t->size; x->stats.bigStride = t->stride;
        x->stats.bigMaskS = t->maskS; x->stats.bigMaskT = t->maskT; x->stats.bigFlags = t->flags;
        x->stats.bigRect = x->win.active;
    }
    return e.tex;
}

static void bind_texture(Xenos *x, u32 stage, u32 tile, TexBinding *b)
{
    u64 t0 = h64_prof_now(x->sys);
    IDirect3DTexture9 *tex;
    if (stage == 0 && x->fbTex)
    {
        // A frame the GPU drew, sampled directly (fb_rect_source).
        memset(b, 0, sizeof(*b));
        b->w = (u32)x->fbTexels[0];
        b->h = (u32)x->fbTexels[1];
        b->clampS = b->clampT = 1;
        tex = x->fbTex;
    }
    else
        tex = get_texture(x, tile, b);
    x->stats.tTexture += h64_prof_now(x->sys) - t0;
    // YUV pictures are tiled in small blocks: filtered across their edges
    // they showed a green grid (Vigilante 8's menus); point sampled.
    DWORD filter = (x->st->rasterFlags & (RS_SAMPLE_QUAD)) && !(x->st->rasterFlags & RS_COPY) && (x->texFilter == 1 || (x->texFilter == 0 && x->hts && x->hiTex)) &&
                   x->st->tiles[tile & 7].fmt != 1 ? D3DTEXF_LINEAR : D3DTEXF_POINT;
    float sz[4];
    sz[0] = (float)(b->w ? b->w : 1);
    sz[1] = (float)(b->h ? b->h : 1);
    sz[2] = 1.0f / sz[0];
    sz[3] = 1.0f / sz[1];
    if (stage == 0 && x->fbTex)
    {
        sz[0] = x->fbTexels[0];
        sz[1] = x->fbTexels[1];
        sz[2] = 1.0f / sz[0];
        sz[3] = 1.0f / sz[1];
    }
    x->dev->SetPixelShaderConstantF(8 + stage, sz, 1);   // tsize0/tsize1 (3-point filter)
    x->dev->SetTexture(stage, tex ? tex : x->dummy);
    x->dev->SetSamplerState(stage, D3DSAMP_ADDRESSU, b->clampS ? D3DTADDRESS_CLAMP : b->mirrorS ? D3DTADDRESS_MIRROR : D3DTADDRESS_WRAP);
    x->dev->SetSamplerState(stage, D3DSAMP_ADDRESSV, b->clampT ? D3DTADDRESS_CLAMP : b->mirrorT ? D3DTADDRESS_MIRROR : D3DTADDRESS_WRAP);
    x->dev->SetSamplerState(stage, D3DSAMP_MINFILTER, filter);
    x->dev->SetSamplerState(stage, D3DSAMP_MAGFILTER, filter);
    x->dev->SetSamplerState(stage, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
}

// Texture coordinate (s10.5 units) to normalised coordinates of the decoded tile.
static float tex_coord(float s, u32 shift, s32 lo, u32 size)
{
    float v = s / 32.0f;
    if (shift > 10) v *= (float)(1 << (16 - shift));
    else if (shift) v /= (float)(1 << shift);
    v -= (float)lo / 4.0f;
    return (v + 0.5f) / (float)size;
}

// tex_coord(s, shift, lo, size) = s * A + B.
static void tc_affine(u32 shift, s32 lo, u32 size, float *a, float *b)
{
    float scale = shift > 10 ? (float)(1 << (16 - shift)) : shift ? 1.0f / (float)(1 << shift) : 1.0f;
    float sz = (float)(size ? size : 1);
    *a = scale / 32.0f / sz;
    *b = (0.5f - (float)lo / 4.0f) / sz;
}

// ---------------------------------------------------------------- framebuffers
// The height of a colour image, guessed from its width (4:3); profile
// gfxTallFrame: the height the game's scissor gave an image of that width
// (Indiana Jones: 400 x 448, shown as its top 300 lines, zoomed in).
static u32 fb_height(const Xenos *x, u32 width)
{
    // gfxTallFrame: a VI line twice the image's width steps two image lines
    // (an interlaced 480-line frame; Star Wars Racer's intro, 320 x 480,
    // showed its top half stretched over the screen).
    if (x->sys->options.gfxTallFrame && width <= 320 && (x->sys->vi.regs[2] & 0xFFF) == width * 2) return 480;
    if (x->tallH && width == x->tallW) return x->tallH;
    if (x->sys->options.gfxWide240 && width > 320 && !(x->sys->vi.regs[0] & 0x40)) return 240;   // VI not interlaced
    return width <= 320 ? 240 : width * 3 / 4;
}

// The N64 colour target, its depth and the copy-back target in EDRAM at the
// internal resolution (EDRAM layout above). What EDRAM held is gone: the
// image is restored from its frame texture (select_framebuffer; one frame at
// the previous size). 0 when they do not fit or could not be made.
static int create_targets(Xenos *x)
{
    D3DSURFACE_PARAMETERS sp;
    u32 t = edram_tiles(x->rtW, x->rtH), depthBase = t > EDRAM_BACK_TILES ? t : EDRAM_BACK_TILES;
    if (depthBase + t + EDRAM_RB_TILES > EDRAM_TILES) return 0;
    x->dev->SetRenderTarget(0, x->backBuffer);
    x->dev->SetDepthStencilSurface(NULL);
    if (x->n64Color) { x->n64Color->Release(); x->n64Color = NULL; }
    if (x->n64Depth) { x->n64Depth->Release(); x->n64Depth = NULL; }
    if (x->rbSurf) { x->rbSurf->Release(); x->rbSurf = NULL; }
    memset(&sp, 0, sizeof(sp));
    sp.Base = EDRAM_N64_COLOR;
    sp.HierarchicalZBase = 0xFFFFFFFF;
    x->dev->CreateRenderTarget(x->rtW, x->rtH, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &x->n64Color, &sp);
    sp.Base = depthBase;
    sp.HierarchicalZBase = 0;
    x->dev->CreateDepthStencilSurface(x->rtW, x->rtH, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &x->n64Depth, &sp);
    sp.Base = depthBase + t;
    sp.HierarchicalZBase = 0xFFFFFFFF;
    if (FAILED(x->dev->CreateRenderTarget(RB_WIDTH, RB_HEIGHT, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &x->rbSurf, &sp))) x->rbSurf = NULL;
    x->edramOwner = -1;
    x->edramDepthAddr = 0xFFFFFFFF;
    x->targetBound = 0;
    x->targetsStale = 0;
    H64_INFO("[xenos] N64 target %ux%u (%u EDRAM tiles, depth at %u, copy-back at %u)", x->rtW, x->rtH, t, depthBase, depthBase + t);
    return x->n64Color && x->n64Depth;
}

static void bind_n64_target(Xenos *x)
{
    D3DVIEWPORT9 vp;
    if (x->targetsStale) create_targets(x);
    if (x->targetBound) return;
    x->dev->SetRenderTarget(0, x->n64Color);
    x->dev->SetDepthStencilSurface(x->n64Depth);
    // The internal resolution: the frame is drawn in the top-left rtW x rtH of the target.
    vp.X = 0; vp.Y = 0; vp.Width = x->rtW; vp.Height = x->rtH; vp.MinZ = 0.0f; vp.MaxZ = 1.0f;
    x->dev->SetViewport(&vp);
    x->targetBound = 1;
}

// Draws `tex` (its [0, u1] x [0, v1] part) over the rectangle (x0, y0, w, h)
// of a target of tw x th pixels.
static void draw_textured_ps(Xenos *x, IDirect3DPixelShader9 *ps, IDirect3DTexture9 *tex, float u1, float v1, float x0,
                             float y0, float w, float h, float tw, float th);

static void draw_textured(Xenos *x, IDirect3DTexture9 *tex, float u1, float v1, float x0, float y0, float w, float h,
                          float tw, float th)
{
    draw_textured_ps(x, x->psCopy, tex, u1, v1, x0, y0, w, h, tw, th);
}

static void draw_textured_uv(Xenos *x, IDirect3DPixelShader9 *ps, IDirect3DTexture9 *tex, float u0, float v0, float u1,
                             float v1, float x0, float y0, float w, float h, float tw, float th);

static void draw_textured_ps(Xenos *x, IDirect3DPixelShader9 *ps, IDirect3DTexture9 *tex, float u1, float v1, float x0,
                             float y0, float w, float h, float tw, float th)
{
    draw_textured_uv(x, ps, tex, 0.0f, 0.0f, u1, v1, x0, y0, w, h, tw, th);
}

// Draws the [u0, u1] x [v0, v1] part of `tex` over the rectangle (x0, y0, w, h)
// of a target of tw x th pixels.
static void draw_textured_uv(Xenos *x, IDirect3DPixelShader9 *ps, IDirect3DTexture9 *tex, float u0, float v0, float u1,
                             float v1, float x0, float y0, float w, float h, float tw, float th)
{
    XVtx q[4];
    float c[4];
    int i;
    c[0] = 2.0f / tw; c[1] = -2.0f / th; c[2] = 0; c[3] = 0;
    for (i = 0; i < 4; i++)
    {
        q[i].x = x0 + ((i & 1) ? w : 0.0f);
        q[i].y = y0 + ((i & 2) ? h : 0.0f);
        q[i].z = 0;
        q[i].w = 1;
        q[i].col[0] = q[i].col[1] = q[i].col[2] = q[i].col[3] = 1.0f;
        q[i].u0 = (i & 1) ? u1 : u0;
        q[i].v0 = (i & 2) ? v1 : v0;
        q[i].u1 = q[i].v1 = 0;
    }
    x->dev->SetVertexShaderConstantF(0, c, 1);
    x->dev->SetPixelShader(ps ? ps : x->psCopy);
    x->dev->SetTexture(0, tex);
    x->dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    x->dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    x->dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    x->dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    x->dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    x->dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(XVtx));
}

// Anti-flicker (option): the picture just drawn on the back buffer is kept
// (resolved), then the back buffer becomes its average with the previous
// one. Games that draw an effect every other frame (Smash Remix's disc under
// the character being looked at, shadows) looked translucent on a CRT, whose
// glow lasts; on a modern screen they flicker. Before the menus and the FPS.
static void deflicker_pass(Xenos *x)
{
    D3DSURFACE_DESC d;
    IDirect3DTexture9 *cur, *prev;
    XVtx q[4];
    float c[4], bw, bh;
    int i;
    if (!x->deflicker || !x->psMix) return;
    x->backBuffer->GetDesc(&d);
    if (d.Width > RT_WIDTH || d.Height > RT_HEIGHT) return;
    for (i = 0; i < 2; i++)
        if (!x->dfTex[i] && FAILED(x->dev->CreateTexture(RT_WIDTH, RT_HEIGHT, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &x->dfTex[i], NULL)))
        {
            x->dfTex[i] = NULL;
            return;
        }
    cur = x->dfTex[x->dfCur];
    prev = x->dfTex[x->dfCur ^ 1];
    x->dev->Resolve(D3DRESOLVE_RENDERTARGET0, NULL, cur, NULL, 0, 0, NULL, 0.0f, 0, NULL);
    x->dfCur ^= 1;
    if (!x->dfValid) { x->dfValid = 1; return; }
    bw = (float)d.Width;
    bh = (float)d.Height;
    c[0] = 2.0f / bw; c[1] = -2.0f / bh; c[2] = 0; c[3] = 0;
    for (i = 0; i < 4; i++)
    {
        q[i].x = (i & 1) ? bw : 0.0f;
        q[i].y = (i & 2) ? bh : 0.0f;
        q[i].z = 0;
        q[i].w = 1;
        q[i].col[0] = q[i].col[1] = q[i].col[2] = q[i].col[3] = 1.0f;
        q[i].u0 = (i & 1) ? bw / RT_WIDTH : 0.0f;
        q[i].v0 = (i & 2) ? bh / RT_HEIGHT : 0.0f;
        q[i].u1 = q[i].v1 = 0;
    }
    x->dev->SetVertexShaderConstantF(0, c, 1);
    x->dev->SetPixelShader(x->psMix);
    x->dev->SetTexture(0, cur);
    x->dev->SetTexture(1, prev);
    for (i = 0; i < 2; i++)
    {
        x->dev->SetSamplerState(i, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        x->dev->SetSamplerState(i, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        x->dev->SetSamplerState(i, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        x->dev->SetSamplerState(i, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    }
    x->dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    x->dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(XVtx));
    // Both units back to the dummy: never leave one on a texture the next
    // Resolve writes (and the renderer binds its own before drawing).
    x->dev->SetTexture(0, x->dummy);
    x->dev->SetTexture(1, x->dummy);
    x->stateDirty = 1;
}

static void draw_fullscreen(Xenos *x, IDirect3DTexture9 *tex, float u1, float v1)
{
    draw_textured(x, tex, u1, v1, 0, 0, (float)RT_WIDTH, (float)RT_HEIGHT, (float)RT_WIDTH, (float)RT_HEIGHT);
}

// The display pass: the N64 picture on the back buffer, with the options of
// the menu's Graphics page, after what modern emulators offer (RetroArch's
// shader presets, GLideN64, ParaLLEl). One shader per combination, built on
// first use. Constants: c0 = (1/w, 1/h, w, h) of the frame texture; c1 = (u, v
// of the drawn part, N64 pixels across, N64 lines); c2 = (scanlines, 0, 0, 0).
// - Smoothing: FXAA 2 (as s_psSmoothSource).
// - Blur: a 3x3 Gaussian (1-2-1) over N64 pixels, 0.75 (soft) or 1.5
//   (strong) pixels apart: the soft picture of a composite cable.
// - Sharpening: contrast-adaptive, after the idea of AMD FidelityFX CAS (MIT):
//   the 4 neighbours subtracted with a weight that shrinks where the local
//   contrast is already high, so edges do not ring.
// - Screen: 1 scanlines, 5 light scanlines; 2 CRT and 3 curved CRT (without smoothing, blur or
//   sharpening), after Timothy Lottes's CRT
//   shader (public domain): each pixel is lit by the two nearest N64 lines
//   with a Gaussian beam that widens on bright colours, a horizontally soft
//   beam and a glow. No phosphor mask: the 1280x720 picture reaches the TV
//   scaled by the console (x1.5 for 1080p), and any mask finer than a few
//   pixels beat into coloured vertical bands (moire: the user saw them; 1-pixel
//   R/G/B columns and a smooth triad per N64 pixel alike, measured on the
//   console's front buffer), as modern CRT shaders advise at non-integer scales; 3 adds the tube's curvature, a
//   vignette and rounded corners; 4 LCD: dark gaps between the N64 pixels.
// Sampling is kept inside the drawn part (a column of the next frame bled in
// at the right edge).
static IDirect3DPixelShader9 *display_shader(Xenos *x)
{
    // The CRTs sample the picture itself, 6 times per pixel: smoothing,
    // sharpening or blur in each sample ran the Xenos microcode compiler out
    // of registers (20-40 s, then a failure: the console seemed frozen), and
    // the beam and mask would undo them anyway.
    int crt = x->screen == 2 || x->screen == 3;
    int smooth = crt ? 0 : x->smooth, sharpen = crt ? 0 : x->sharpen, blur = crt ? 0 : x->blur;
    int key = (smooth ? 1 : 0) | (sharpen << 1) | (blur << 3) | (x->screen << 5);
    std::map<int, IDirect3DPixelShader9 *>::iterator it = x->psDisplay.find(key);
    char head[160];
    std::string src;
    if (it != x->psDisplay.end()) return it->second;
    sprintf_s(head, sizeof(head), "#define SMOOTH %d\n#define SHARPEN %d\n#define BLUR %d\n#define SCREEN %d\n", smooth ? 1 : 0,
              sharpen, blur, x->screen);
    src = head;
    src +=
        "sampler t0 : register(s0);\n"
        "float4 rcp : register(c0);\n"
        "float4 prm : register(c1);\n"
        "float4 prm2 : register(c2);\n"
        "float4 prm3 : register(c3);\n"
        "float4 cm0 : register(c4);\n"   // the colour style: a 3x3 colour matrix, one row a register
        "float4 cm1 : register(c5);\n"
        "float4 cm2 : register(c6);\n"
        "float luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }\n"
        "float3 tap(float2 uv) { return tex2D(t0, clamp(uv, prm3.xy + 0.5 * rcp.xy, prm.xy - 0.5 * rcp.xy)).rgb; }\n"
        "float3 base(float2 uv) {\n"
        "#if SMOOTH\n"
        "  uv = clamp(uv, prm3.xy + 0.5 * rcp.xy, prm.xy - 0.5 * rcp.xy);\n"
        "  float3 rgbM = tex2D(t0, uv).rgb;\n"
        "  float lNW = luma(tap(uv + float2(-0.5, -0.5) * rcp.xy));\n"
        "  float lNE = luma(tap(uv + float2( 0.5, -0.5) * rcp.xy));\n"
        "  float lSW = luma(tap(uv + float2(-0.5,  0.5) * rcp.xy));\n"
        "  float lSE = luma(tap(uv + float2( 0.5,  0.5) * rcp.xy));\n"
        "  float lM = luma(rgbM);\n"
        "  float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));\n"
        "  float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));\n"
        "  float2 dir = float2(-((lNW + lNE) - (lSW + lSE)), (lNW + lSW) - (lNE + lSE));\n"
        "  float reduce = max((lNW + lNE + lSW + lSE) * (0.25 / 8.0), 1.0 / 128.0);\n"
        "  float rcpMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);\n"
        "  dir = clamp(dir * rcpMin, -8.0, 8.0) * rcp.xy;\n"
        "  float3 a = 0.5 * (tap(uv + dir * (1.0 / 3.0 - 0.5)) + tap(uv + dir * (2.0 / 3.0 - 0.5)));\n"
        "  float3 b = a * 0.5 + 0.25 * (tap(uv - dir * 0.5) + tap(uv + dir * 0.5));\n"
        "  float lB = luma(b);\n"
        "  return (lB < lMin || lB > lMax) ? a : b;\n"
        "#else\n"
        "  return tap(uv);\n"
        "#endif\n"
        "}\n"
        "float3 picture(float2 uv) {\n"
        "  float3 c = base(uv);\n"
        "#if BLUR\n"
        "  float2 d = (prm.xy - prm3.xy) / prm.zw * lerp(0.35, 1.8, prm3.w);\n"
        "  c = (4.0 * c + 2.0 * (tap(uv + float2(d.x, 0.0)) + tap(uv - float2(d.x, 0.0)) + tap(uv + float2(0.0, d.y)) + tap(uv - float2(0.0, d.y)))\n"
        "       + tap(uv + d) + tap(uv - d) + tap(uv + float2(d.x, -d.y)) + tap(uv + float2(-d.x, d.y))) / 16.0;\n"
        "#elif SHARPEN\n"
        "  float3 n = tap(uv - float2(0.0, rcp.y)), so = tap(uv + float2(0.0, rcp.y));\n"
        "  float3 w = tap(uv - float2(rcp.x, 0.0)), e = tap(uv + float2(rcp.x, 0.0));\n"
        "  float3 mn = min(c, min(min(n, so), min(w, e))), mx = max(c, max(max(n, so), max(w, e)));\n"
        "  float3 amp = sqrt(saturate(min(mn, 1.0 - mx) / max(mx, 0.0001)));\n"
        "  float3 wt = amp * -lerp(0.04, 0.24, prm3.z);\n"
        "  c = saturate((c + wt * (n + so + w + e)) / (1.0 + 4.0 * wt));\n"
        "#endif\n"
        "  return c;\n"
        "}\n"
        "float4 main(float4 col : COLOR0, float4 tc : TEXCOORD0, float2 vpos : VPOS) : COLOR {\n"
        "  float2 n = (tc.xy - prm3.xy) / (prm.xy - prm3.xy);\n"
        "#if SCREEN == 3\n"
        "  float2 cc = n * 2.0 - 1.0;\n"
        "  cc *= 1.0 + float2(0.045, 0.06) * (cc.yx * cc.yx);\n"
        "  n = cc * 0.5 + 0.5;\n"
        "  float2 edge = saturate((0.5 - abs(n - 0.5)) * float2(80.0, 60.0));\n"
        "  if (edge.x * edge.y <= 0.0) return float4(0.0, 0.0, 0.0, 1.0);\n"
        "#endif\n"
        "  float2 uv = prm3.xy + n * (prm.xy - prm3.xy);\n"
        "#if SCREEN == 2 || SCREEN == 3\n"
        "  float lines = prm2.x;\n"
        "  float y = n.y * lines - 0.5;\n"
        "  float y0 = floor(y), f = y - y0;\n"
        "  float2 px = float2((prm.x - prm3.x) / prm.z * 0.5, 0.0);\n"
        "  float2 uA = float2(uv.x, prm3.y + (y0 + 0.5) / lines * (prm.y - prm3.y));\n"
        "  float2 uB = float2(uv.x, prm3.y + (y0 + 1.5) / lines * (prm.y - prm3.y));\n"
        "  float3 cA = 0.25 * (tap(uA - px) + tap(uA + px)) + 0.5 * tap(uA);\n"
        "  float3 cB = 0.25 * (tap(uB - px) + tap(uB + px)) + 0.5 * tap(uB);\n"
        "  float kA = lerp(18.0, 6.0, luma(cA)), kB = lerp(18.0, 6.0, luma(cB));\n"
        "  float3 c = cA * exp(-f * f * kA) + cB * exp(-(1.0 - f) * (1.0 - f) * kB);\n"
        "  float3 glow = 0.25 * (tap(uv + float2(4.0, 0.0) * rcp.xy) + tap(uv - float2(4.0, 0.0) * rcp.xy) + tap(uv + float2(0.0, 4.0) * rcp.xy) + tap(uv - float2(0.0, 4.0) * rcp.xy));\n"
        "  c = c * 1.3 + glow * 0.12;\n"
        "#if SCREEN == 3\n"
        "  float2 v = n * (1.0 - n);\n"
        "  c *= pow(saturate(v.x * v.y * 24.0), 0.18) * edge.x * edge.y;\n"
        "#endif\n"
        "#elif SCREEN == 1\n"
        "  float3 c = picture(uv);\n"
        "  float d = frac(n.y * prm2.x) - 0.5;\n"
        "  c *= exp(-d * d * lerp(10.0, 4.0, luma(c))) * 1.3;\n"
        "#elif SCREEN == 5\n"
        "  float3 c = picture(uv);\n"
        "  float d = frac(n.y * prm2.x) - 0.5;\n"
        "  c *= lerp(0.78, 1.08, exp(-d * d * 8.0));\n"
        "#elif SCREEN == 4\n"
        "  float3 c = picture(uv);\n"
        "  float2 g = frac(n * prm.zw);\n"
        "  float2 gap = smoothstep(0.0, 0.18, g) * smoothstep(1.0, 0.82, g);\n"
        "  c *= lerp(0.55, 1.08, gap.x * gap.y);\n"
        // 6 vignette: the corners darkened, the middle as it is.
        "#elif SCREEN == 6\n"
        "  float3 c = picture(uv);\n"
        "  float2 v = n * (1.0 - n);\n"
        "  c *= pow(saturate(v.x * v.y * 16.0), 0.35) * 1.05;\n"
        // 7 aperture grille: a Trinitron's thin red, green and blue columns, 3 per output pixel trio.
        "#elif SCREEN == 7\n"
        "  float3 c = picture(uv);\n"
        "  float k = frac(vpos.x / 3.0) * 3.0;\n"
        "  float3 mask = k < 1.0 ? float3(1.0, 0.7, 0.7) : k < 2.0 ? float3(0.7, 1.0, 0.7) : float3(0.7, 0.7, 1.0);\n"
        "  c *= mask * 1.25;\n"
        // 8 dot matrix: each N64 pixel a round dot with a dark gap round it.
        "#elif SCREEN == 8\n"
        "  float3 c = picture(uv);\n"
        "  float2 g = frac(n * prm.zw) - 0.5;\n"
        "  c *= lerp(0.35, 1.12, smoothstep(0.5, 0.32, length(g)));\n"
        "#else\n"
        "  float3 c = picture(uv);\n"
        "#endif\n"
        // The VI's gamma (the N64 output brightens dark tones when the game
        // sets VI_CONTROL bit 3: square root, h64_vi_gamma_table) and the
        // Brightness setting, as one power: prm2.y.
        "  c = float3(dot(c, cm0.xyz), dot(c, cm1.xyz), dot(c, cm2.xyz));\n"
        "  return float4(pow(saturate(c), prm2.yyy), 1.0);\n"
        "}\n";
    x->psDisplay[key] = compile_ps(x->dev, src.c_str());
    return x->psDisplay[key];
}

// What the VI shows, as ParaLLEl-RDP's VI decodes its registers (as
// core/vi/h64_vi.cpp): the part of the output (640 x 240 NTSC, 288 PAL; [0, 1]
// fractions, dx/dy) covered by the picture (H_START/H_END, V_START/V_END) and
// the framebuffer area shown there (X/Y_START and X/Y_SCALE, in pixels from
// the origin). Showing the whole colour image instead put DK64's letterboxed
// cutscenes (fewer VI lines, centred by V_START) at the top of the screen.
struct ViGeom { float dx0, dy0, dx1, dy1, sx0, sy0, sx1, sy1; int lines, serrate; };

static int vi_geometry(const u32 *v, ViGeom *g)
{
    s32 vStart = (s32)((v[10] >> 16) & 0x3FF), vEnd = (s32)(v[10] & 0x3FF), vSync = (s32)(v[6] & 0x3FF);
    s32 yStart = (s32)((v[13] >> 16) & 0xFFF), yAdd = (s32)(v[13] & 0xFFF);
    s32 xStart = (s32)((v[12] >> 16) & 0xFFF), xAdd = (s32)(v[12] & 0xFFF);
    int isPal = vSync > 525 + 25;
    s32 vEndMax = isPal ? ((44 + 576) | 1) : ((34 + 480) | 1), vOffset = isPal ? 44 : 34, hOffset = isPal ? 128 : 108;
    s32 vRes, hStart, hEnd, outLines = isPal ? 288 : 240;
    if (vEnd > vEndMax) vEnd = vEndMax;
    if (vStart > vEndMax) vStart = vEndMax;
    vRes = (vEnd - vStart) >> 1;
    vStart = (vStart - vOffset) / 2;
    if (vStart < 0) { yStart -= yAdd * vStart; vStart = 0; }
    if (vRes > outLines - vStart) vRes = outLines - vStart;
    hStart = (s32)((v[9] >> 16) & 0x3FF) - hOffset;
    hEnd = (s32)(v[9] & 0x3FF) - hOffset;
    if (hStart < 0) { xStart -= xAdd * hStart; hStart = 0; }
    if (hEnd > 640) hEnd = 640;
    if (hEnd - hStart <= 0 || hStart >= 640 || vRes <= 0 || !xAdd || !yAdd) return 0;
    g->dx0 = hStart / 640.0f;
    g->dx1 = hEnd / 640.0f;
    g->dy0 = (float)vStart / outLines;
    g->dy1 = (float)(vStart + vRes) / outLines;
    g->sx0 = xStart / 1024.0f;
    g->sx1 = g->sx0 + (float)(hEnd - hStart) * xAdd / 1024.0f;
    g->sy0 = yStart / 1024.0f;
    g->sy1 = g->sy0 + (float)vRes * yAdd / 1024.0f;
    g->lines = vRes;
    g->serrate = (v[0] & 0x40) != 0;
    return 1;
}

// The N64 picture on the back buffer: 4:3 and centred, or the whole width
// (16:9 widescreen, whose 3D was drawn wider, or stretched). `g`: what the VI
// shows (NULL: the whole picture); ox/oy: the origin's offset in the image (N64
// pixels); u/v per N64 pixel and line of `tex`; `width`: N64 pixels across.
// Where the picture goes on the back buffer and which part of the texture it
// shows (draw_display's geometry). Returns the lines shown.
struct DisplayQuad { float bw, bh, u0, v0, u1, v1, px0, py0, pw, ph; };
static u32 display_quad(Xenos *x, const ViGeom *g, float ox, float oy, float uPer, float vPer, u32 width, u32 lines, DisplayQuad *q)
{
    D3DSURFACE_DESC d;
    float w, h;
    x->backBuffer->GetDesc(&d);
    q->bw = (float)d.Width;
    q->bh = (float)d.Height;
    h = q->bh;
    w = x->aspect ? q->bw : q->bh * 4.0f / 3.0f;
    if (w > q->bw) { w = q->bw; h = q->bw * 3.0f / 4.0f; }
    // The player's calibration (GitHub issue #11): size and position.
    w *= x->zoom / 100.0f;
    h *= x->zoom / 100.0f;
    if (!lines) lines = 240;
    if (!width) width = 320;
    if (g)
    {
        // A VI scanning past the image's width shows black there, not what follows the line in the texture:
        // Smash Remix's 4:3 menus in its widescreen mode (0.657 a pixel over 492: 323.4 pixels of 320 read,
        // strips of other pictures at the right edge). The picture ends where the image does.
        float sx1 = g->sx1, dx1 = g->dx1;
        if (g->sx1 + ox > (float)width && g->sx1 > g->sx0 && (float)width - ox > g->sx0)
        {
            float k = ((float)width - ox - g->sx0) / (g->sx1 - g->sx0);
            sx1 = g->sx0 + (g->sx1 - g->sx0) * k;
            dx1 = g->dx0 + (g->dx1 - g->dx0) * k;
        }
        q->u0 = (g->sx0 + ox) * uPer; q->u1 = (sx1 + ox) * uPer;
        q->v0 = (g->sy0 + oy) * vPer; q->v1 = (g->sy1 + oy) * vPer;
        q->px0 = (q->bw - w) / 2 + x->offsetX + g->dx0 * w; q->pw = (dx1 - g->dx0) * w;
        q->py0 = (q->bh - h) / 2 + x->offsetY + g->dy0 * h; q->ph = (g->dy1 - g->dy0) * h;
        lines = (u32)g->lines;
    }
    else
    {
        q->u0 = q->v0 = 0.0f;
        q->u1 = width * uPer; q->v1 = lines * vPer;
        q->px0 = (q->bw - w) / 2 + x->offsetX; q->pw = w;
        q->py0 = (q->bh - h) / 2 + x->offsetY; q->ph = h;
    }
    return lines;
}

static void draw_display(Xenos *x, IDirect3DTexture9 *tex, const ViGeom *g, float ox, float oy, float uPer, float vPer,
                         u32 width, u32 lines)
{
    DisplayQuad dq;
    float bw, bh, c[4], u0, v0, u1, v1, px0, py0, pw, ph;
    IDirect3DPixelShader9 *ps;
    if (!width) width = 320;
    lines = display_quad(x, g, ox, oy, uPer, vPer, width, lines, &dq);
    bw = dq.bw; bh = dq.bh; u0 = dq.u0; v0 = dq.v0; u1 = dq.u1; v1 = dq.v1;
    px0 = dq.px0; py0 = dq.py0; pw = dq.pw; ph = dq.ph;
    ps = display_shader(x);
    if (!ps) ps = x->smooth && x->psSmooth ? x->psSmooth : x->psCopy;
    c[0] = 1.0f / RT_WIDTH; c[1] = 1.0f / RT_HEIGHT; c[2] = (float)RT_WIDTH; c[3] = (float)RT_HEIGHT;
    x->dev->SetPixelShaderConstantF(0, c, 1);
    c[0] = u1; c[1] = v1; c[2] = (float)width; c[3] = (float)lines;
    x->dev->SetPixelShaderConstantF(1, c, 1);
    c[0] = (float)(lines > 300 ? lines / 2 : lines);
    {
        // A power on the picture: under 1 lifts the dark tones, over 1 deepens them (white stays white).
        static const float bright[5] = { 1.0f, 0.8f, 0.65f, 1.25f, 1.55f };
        c[1] = (x->viGamma ? 0.5f : 1.0f) * (x->brightPower > 0.0f ? x->brightPower : bright[x->brightness]);
    }
    c[2] = c[3] = 0;
    x->dev->SetPixelShaderConstantF(2, c, 1);
    {
        // The colour style's matrix (rows): saturation around the luma, sepia, warm and cool casts, a green screen.
        static const float lr = 0.299f, lg = 0.587f, lb = 0.114f;
        float m[12];
        int k;
        float sat = x->colorStyle == 1 ? 1.35f : x->colorStyle == 2 ? 1.7f : x->colorStyle == 3 || x->colorStyle == 7 ? 0.0f : 1.0f;
        for (k = 0; k < 3; k++)
        {
            m[k * 4 + 0] = (1 - sat) * lr + (k == 0 ? sat : 0);
            m[k * 4 + 1] = (1 - sat) * lg + (k == 1 ? sat : 0);
            m[k * 4 + 2] = (1 - sat) * lb + (k == 2 ? sat : 0);
            m[k * 4 + 3] = 0;
        }
        if (x->colorStyle == 4)
        {
            static const float sepia[12] = { 0.393f, 0.769f, 0.189f, 0, 0.349f, 0.686f, 0.168f, 0, 0.272f, 0.534f, 0.131f, 0 };
            memcpy(m, sepia, sizeof(m));
        }
        else if (x->colorStyle == 5 || x->colorStyle == 6 || x->colorStyle == 7)
        {
            static const float cast[3][3] = { { 1.08f, 1.0f, 0.86f }, { 0.88f, 0.98f, 1.12f }, { 0.62f, 0.78f, 0.36f } };
            const float *f = cast[x->colorStyle - 5];
            for (k = 0; k < 3; k++) { m[k * 4] *= f[k]; m[k * 4 + 1] *= f[k]; m[k * 4 + 2] *= f[k]; }
        }
        x->dev->SetPixelShaderConstantF(4, m, 3);
    }
    c[0] = u0; c[1] = v0; c[2] = x->sharpAmount; c[3] = x->blurAmount;
    x->dev->SetPixelShaderConstantF(3, c, 1);
    draw_textured_uv(x, ps, tex, u0, v0, u1, v1, px0, py0, pw, ph, bw, bh);
}

// 16:9 widescreen: N64 x coordinates of the 3D and of the small 2D elements
// move 3/4 of the way towards the centre, so the picture shown across 16:9
// keeps their proportions and shows more of the scene at the sides (what the
// game projects beyond the 4:3 screen, within the microcode's clip ratio; as
// GLideN64's widescreen hack, objects the game itself culls stay missing).
// As GLideN64 ("adjust" aspect ratio), only in the image the VI shows: other
// images (shadows, reflections, small pictures drawn for later) keep their
// geometry; and fills, rectangles, scissors and flat 2D triangles at least 90 %
// as wide as the image (backgrounds, a picture's border) stay full width.
static float ws_x(const Xenos *x, float px, float fbw)
{
    return x->wsMain ? fbw * 0.5f + (px - fbw * 0.5f) * 0.75f : px;
}

// Wide enough to stay full width in 16:9 widescreen.
static int ws_wide(float w, float fbw) { return w >= fbw * 0.9f; }


static int vi_geometry(const u32 *v, ViGeom *g);

// Whether 16:9 widescreen applies to the current colour image: one at least
// 98 % as wide as the picture the VI scans.
static int ws_on(const Xenos *x)
{
    ViGeom g;
    if (x->aspect != 1) return 0;
    if (!vi_geometry(x->sys->vi.regs, &g)) return 1;
    return (float)x->st->colorWidth >= (g.sx1 - g.sx0) * 0.98f;
}

static void resolve_current(Xenos *x)
{
    FbSlot *s;
    if (x->curSlot < 0 || !x->targetBound) return;
    s = &x->fb[x->curSlot];
    x->dev->Resolve(D3DRESOLVE_RENDERTARGET0, NULL, s->tex, NULL, 0, 0, NULL, 0.0f, 0, NULL);
    s->valid = 1;
    x->drewFrame = 1;
}

static IDirect3DTexture9 *upload_rdram(Xenos *x, u32 origin, u32 width, int bpp32);
static IDirect3DTexture9 *upload_mem(Xenos *x, const u8 *ram, u32 origin, u32 width, int bpp32);

static void copy_back_rows(Xenos *x, int slot, u32 r0, u32 r1);

// Profile gfxSmallToRdram: a small colour image (narrower than 320) the GPU
// just drew goes back to RDRAM itself when the RDP leaves it, because the
// CPU reads it (Ocarina of Time draws Link into a 64-pixel image on the
// equipment screen and copies his pixels with the CPU: noise without). From a
// deferred job the write lands a little late: the CPU may copy the previous
// frame's picture, never garbage.
static void small_image_to_rdram(Xenos *x, int slot)
{
    const u8 *keep = x->st->loadRam;
    FbSlot *s = &x->fb[slot];
    if (!x->sys->options.gfxSmallToRdram || slot < 0 || !s->gpuDirty || !s->drawnH || s->width >= 320 || s->bytes < 2) return;
    x->st->loadRam = 0;   // copy_back_rows writes RDRAM when there is no snapshot
    copy_back_rows(x, slot, 0, 0xFFFFFFFFu);
    x->st->loadRam = keep;
    s->gpuDirty = 1;      // the snapshot (if any) still lacks it: later loads copy it there too
    s->cleanLo = s->cleanHi = 0;
}

// Profile gfxFrameToRdram: at a full sync, the image just drawn goes back to
// RDRAM. Castlevania copies its frame with the CPU into another image the VI
// shows (the book's page turns); the parse makes the CPU wait for this
// task's rendering (h64_gfx_parse_task), so the copy is there before the
// game reads it. Done at the present, it came too late on the console: noise.
static void frame_to_rdram(Xenos *x, int slot)
{
    const u8 *keep = x->st->loadRam;
    FbSlot *s = &x->fb[slot];
    if (slot < 0 || !s->gpuDirty || !s->drawnH || s->bytes < 2) return;
    u64 t0 = h64_prof_now(x->sys);
    x->st->loadRam = 0;   // copy_back_rows writes RDRAM when there is no snapshot
    copy_back_rows(x, slot, 0, 0xFFFFFFFFu);
    x->st->loadRam = keep;
    s->ramFresh = 1;      // the present need not copy it again
    if (keep)
    {
        s->gpuDirty = 1;  // the snapshot still lacks it: later loads of this task copy it there too
        s->cleanLo = s->cleanHi = 0;
    }
    x->stats.tCopyBack += h64_prof_now(x->sys) - t0;
}

// Profile gfxCpuOverGpu: one line of an image's RDRAM, hashed (all of it: a malloc header is a few bytes).
static u32 fb_row_sig(const u8 *ram, u32 a, u32 rowBytes)
{
    u32 h = 0x811C9DC5u, i;
    for (i = 0; i + 4 <= rowBytes; i += 4) h = (h ^ h64_load_be32(ram + a + i)) * 16777619u;
    return h;
}

static void fb_sig_rows(Xenos *x, FbSlot *s, u32 r0, u32 r1)
{
    u32 y;
    for (y = r0; y < r1 && y < s->sigRows; y++) s->sig[y] = fb_row_sig(x->sys->rdram, s->addr + y * s->sigRowBytes, s->sigRowBytes);
}

static void fb_sig_take(Xenos *x, FbSlot *s)
{
    u32 rows = s->height ? s->height : 240, rowBytes = s->width * s->bytes;
    s->sigValid = 0;
    if (!rowBytes || rows > FB_SIG_ROWS || s->addr + rows * rowBytes > H64_RDRAM_SIZE) return;
    s->sigRowBytes = rowBytes;
    s->sigRows = rows;
    fb_sig_rows(x, s, 0, rows);
    s->sigValid = 1;
}

// Whether the CPU wrote over lines [r0, r1) of the image since the GPU started drawing into it.
static int fb_cpu_wrote(Xenos *x, const FbSlot *s, u32 r0, u32 r1)
{
    u32 y;
    if (!s->sigValid || s->sigRowBytes != s->width * s->bytes) return 0;
    for (y = r0; y < r1 && y < s->sigRows; y++)
        if (fb_row_sig(x->sys->rdram, s->addr + y * s->sigRowBytes, s->sigRowBytes) != s->sig[y]) return 1;
    return 0;
}

// Makes the N64 target hold the colour image the RDP draws to now.
static void select_framebuffer(Xenos *x)
{
    u32 addr = x->st->colorAddr & 0xFFFFFF, i;
    int best = -1, ramFresh;
    FbSlot *s;
    x->wsMain = ws_on(x);
    // Resident Evil 2 (profile gfxRdramCopy) copies its background into the
    // frame's memory through a wider image, then draws in the frame: the
    // frame starts from that memory, not from what the GPU last drew there.
    {
        u32 bytes = x->st->colorWidth * fb_height(x, x->st->colorWidth) * 2;
        ramFresh = x->ramShadow && x->ramCopyHi > x->ramCopyLo && addr < x->ramCopyHi && addr + bytes > x->ramCopyLo;
    }
    if (!ramFresh && x->curSlot >= 0 && x->fb[x->curSlot].addr == addr && x->targetBound &&
        (!x->sys->options.gfxSlotByWidth || x->fb[x->curSlot].width == x->st->colorWidth))
        return;
    if (x->curSlot >= 0 && (x->fb[x->curSlot].addr != addr || x->fb[x->curSlot].width != x->st->colorWidth))
        small_image_to_rdram(x, x->curSlot);
    resolve_current(x);
    bind_n64_target(x);
    x->stats.fbSwitches++;
    // Profile gfxSlotByWidth: images of different widths at one address keep
    // their own slots (Ocarina of Time draws Link into a 64-pixel image at the
    // start of its 320-pixel frame: one slot took the last width, and the VI
    // showed the frame as 64 pixels wide, small in a corner).
    for (i = 0; i < FB_SLOTS; i++)
        if (x->fb[i].tex && x->fb[i].addr == addr && x->fb[i].valid &&
            (!x->sys->options.gfxSlotByWidth || x->fb[i].width == x->st->colorWidth)) { best = (int)i; break; }
    if (best < 0)
    {
        // A colour image the GPU has not drawn yet: it starts black. (Loading
        // its RDRAM content made OoT, which switches between more images than
        // there were slots, wait for the GPU several times per frame.)
        u32 oldest = 0xFFFFFFFF;
        for (i = 0; i < FB_SLOTS; i++)
            if (x->fb[i].lastUse < oldest) { oldest = x->fb[i].lastUse; best = (int)i; }
        s = &x->fb[best];
        s->addr = addr;
        s->valid = 0;
        s->drawnH = 0;
        s->sigValid = 0;   // another image: its own lines are hashed below
        memset(s->latePending, 0, sizeof(s->latePending));   // another image: no copy of the frame before
        memset(s->lateValid, 0, sizeof(s->lateValid));
        s->copyRun = 0;
        s->lateTold = 0;
        s->fillOnly = 1;
        x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);   // Clear() keeps to the scissor
        x->stateDirty = 1;
        x->dev->Clear(0, NULL, D3DCLEAR_TARGET, x->debug == 1 ? 0xFF0000FF : 0xFF000000, 1.0f, 0);
    }
    else if (best != x->edramOwner)
    {
        // The EDRAM target holds another image: restore this one's colour
        // (the depth is the depth image's: kept, see edramDepthAddr).
        s = &x->fb[best];
        draw_fullscreen(x, s->tex, x->uMax, x->vMax);   // its rtW x rtH part onto the viewport
    }
    else
        s = &x->fb[best];   // still in EDRAM (presenting draws to the back buffer elsewhere in EDRAM)
    x->edramOwner = best;
    // The game starts the next frame in the image the VI still shows (DK64:
    // it swaps buffers when that frame's display list is done, and the real
    // RDP takes long enough for the VI to have moved on). Our GPU draws the
    // whole frame at once: the VI would show it a frame early, then the other
    // buffer's older frame (pictures back and forth: a "3D TV" shake). The
    // shown picture moves to `front` and the VI keeps showing it until it
    // shows another image; drawing goes on in a fresh texture. Once per
    // present (an image selected several times in a frame keeps one copy).
    if (best == x->shownSlot && s->valid && s->splitAt != x->presentCount + 1)
    {
        if (!s->front &&
            FAILED(x->dev->CreateTexture(RT_WIDTH, RT_HEIGHT, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &s->front, NULL)))
            s->front = NULL;
        if (s->front)
        {
            IDirect3DTexture9 *t = s->tex;
            s->tex = s->front;
            s->front = t;
            s->showFront = 1;
            s->splitAt = x->presentCount + 1;
        }
    }
    if (ramFresh)
    {
        u32 wdt = x->st->colorWidth;
        IDirect3DTexture9 *t = upload_mem(x, x->ramShadow, addr, wdt, x->st->colorFmt == FB_RGBA8888);
        if (t)
            draw_fullscreen(x, t, (float)wdt / RT_WIDTH, (float)fb_height(x, wdt) / RT_HEIGHT);
        x->ramCopyLo = x->ramCopyHi = 0;
        x->stateDirty = 1;
    }
    {
    const int wasDirty = s->gpuDirty;
    s->gpuDirty = 1;
    s->ramFresh = 0;
    s->cleanLo = s->cleanHi = 0;
    s->cleanSnap = 0;
    s->drawnAt = x->presentCount;
    s->width = x->st->colorWidth;
    s->height = fb_height(x, s->width);
    s->fmt = x->st->colorFmt;
    s->bytes = s->fmt == FB_RGBA8888 ? 4 : (s->fmt == FB_RGBA5551 || s->fmt == FB_IA88) ? 2 : 1;
    s->lastUse = ++x->useCounter;
    x->curSlot = best;
    if (x->sys->options.gfxCpuOverGpu && (!wasDirty || !s->sigValid)) fb_sig_take(x, s);   // RDRAM as the GPU starts on it
    }
}

// Writes a GPU frame back into RDRAM (scaled to the N64 size, in the colour
// image's format), so that the RDP or the CPU can read it.
static void flush_batch(Xenos *x);

// One copied-back pixel (c = 0x00RRGGBB) in the colour image's format. 8-bit
// images took two bytes a pixel before, writing past them (Conker froze).
static void store_pixel(u8 *p, int fmt, u32 c)
{
    u32 i = (((c >> 16) & 0xFF) + ((c >> 8) & 0xFF) + (c & 0xFF)) / 3;
    if (fmt == FB_RGBA8888) h64_store_be32(p, (c << 8) | 0xFF);
    else if (fmt == FB_RGBA5551) h64_store_be16(p, (u16)(((c >> 8) & 0xF800) | ((c >> 5) & 0x07C0) | ((c >> 2) & 0x003E) | 1));
    else if (fmt == FB_IA88) h64_store_be16(p, (u16)((i << 8) | 0xFF));
    else *p = (u8)i;   // I8
}

// Lines [r0, r1) of the image (all: 0, ~0): Majora's Mask reads a few lines
// of its previous frame as a texture several times a frame, and converting the
// whole frame each time took ~5 ms on the console.
static void copy_back_rows(Xenos *x, int slot, u32 r0, u32 r1)
{
    FbSlot *s = &x->fb[slot];
    D3DLOCKED_RECT lr;
    u32 y, xx, w = s->width ? s->width : 320, h = s->height ? s->height : 240, hc = h;
    // Deferred rendering (the graphics worker, after the CPU went on) reads a
    // snapshot of RDRAM: the copy goes there only. Written into RDRAM after
    // the task, it overwrote whatever the game had put there meanwhile:
    // Perfect Dark reuses its cutscene frames' memory when START skips the
    // cutscene, and hung for good. Without a snapshot: RDRAM.
    u8 *snap = (u8 *)x->st->loadRam;
    u8 *ram = snap ? NULL : x->sys->rdram;
    // Only the lines drawn (hc): an offscreen image (Conker's small render
    // targets) is not as tall as the guess h, which still sets the scale.
    if (s->drawnH && s->drawnH < h) hc = s->drawnH;
    if (s->fmt == FB_I4) { s->gpuDirty = 0; return; }   // 4-bit colour images: not copied back
    if (r1 > hc) r1 = hc;
    if (r0 >= r1) return;
    if (x->sys->options.gfxCpuOverGpu && !snap && fb_cpu_wrote(x, s, r0, r1))
    {
        // The CPU took this memory for something else since the GPU drew here: the GPU's picture is gone.
        static int s_told;
        if (s_told++ < 8)
            H64_INFO("[xenos] image %06X (%u wide): the CPU wrote over it since it was drawn, not copied back", s->addr, w);
        s->gpuDirty = 0;
        s->valid = 0;
        s->sigValid = 0;
        return;
    }
    flush_batch(x);
    if (slot == x->curSlot && x->targetBound) resolve_current(x);
    if (!s->tex || !s->valid) return;
    if (x->rbSurf && x->rbTex && w <= RB_WIDTH && h <= RB_HEIGHT)
    {
        // Shrink the frame to the N64 size on the GPU (one texel per N64 pixel,
        // sampled at its centre), resolve that into CPU-cached memory and read
        // it: 9 times less data than the whole 960x720 frame, and cached reads
        // instead of write-combined ones (Paper Mario's file-select transition
        // copied 7 frames back per frame: 6 FPS).
        u32 wa = (w + 31) & ~31u, ha = (h + 7) & ~7u, i, y1 = r0 & ~7u, y2 = (r1 + 7) & ~7u;
        D3DRECT r;
        RECT ur;
        D3DPOINT dp;
        POINT up;
        int late, k = 0;
        const u32 *from;
        // Copied back in every frame for half a second (a shadow, an effect drawn each frame):
        // from then on as it was a frame before, without waiting for the GPU - every game
        // (Conker: ~4 ms a copy back), unless its profile says not (gfxCopyBackSync).
        // In a row: at most one present apart (games running at 30 frames a second - Mario
        // Kart 64, Mario Golf - copy once every two presents: the run never grew).
        if (s->copyRunAt != x->presentCount)
        {
            s->copyRun = s->copyRunAt + 2 >= x->presentCount ? s->copyRun + 1 : 1;
            s->copyRunAt = x->presentCount;
        }
        // Small images only: a whole frame copied back is a picture of the moment (Mario Golf's
        // swing turns its frame over as a card: a frame-old copy of a triple-buffered frame, white).
        late = w < 320 && (x->sys->options.gfxCopyBackLate || (!x->sys->options.gfxCopyBackSync && s->copyRun >= 30));
        if (late && !s->lateTold && !x->sys->options.gfxCopyBackLate)
        {
            static int s_lateLogged;
            s->lateTold = 1;
            if (s_lateLogged++ < 8)
                H64_INFO("[xenos] image %06X (%u wide) copied back every frame: the frame before's copy now, no GPU wait", s->addr, w);
        }
        if (y2 > ha) y2 = ha;
        if (late)
        {
            // Which copy back of it this is in this frame.
            if (s->lateUseAt != x->presentCount) { s->lateUseAt = x->presentCount; s->lateUse = 0; }
            k = (int)s->lateUse++;
            if (k >= LATE_USES) late = 0;
        }
        if (late && !s->lateTex[k] &&
            FAILED(x->dev->CreateTexture(RB_WIDTH, RB_HEIGHT, 1, D3DUSAGE_CPU_CACHED_MEMORY, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &s->lateTex[k], NULL)))
            s->lateTex[k] = NULL;
        if (late && !s->lateBuf[k]) s->lateBuf[k] = (u32 *)calloc(RB_WIDTH * RB_HEIGHT, 4);
        if (late && (!s->lateTex[k] || !s->lateBuf[k])) late = 0;
        if (late && s->latePending[k])
        {
            // The resolve made at this copy back a frame ago: done by now, read (no wait in practice).
            RECT lur;
            POINT lup;
            x->dev->BlockOnFence(s->lateFence[k]);
            if (SUCCEEDED(s->lateTex[k]->LockRect(0, &lr, NULL, D3DLOCK_READONLY)))
            {
                for (i = 0; i < RB_WIDTH * RB_HEIGHT * 4; i += 128) __dcbf(i, lr.pBits);
                lur.left = 0; lur.top = (LONG)s->lateR0[k]; lur.right = (LONG)w; lur.bottom = (LONG)s->lateR1[k];
                lup.x = 0; lup.y = (LONG)s->lateR0[k];
                XGUntileSurface(s->lateBuf[k], w * 4, &lup, lr.pBits, RB_WIDTH, RB_HEIGHT, &lur, 4);
                s->lateTex[k]->UnlockRect(0);
                s->lateW[k] = w;
                s->lateValid[k] = 1;
            }
            s->latePending[k] = 0;
        }
        x->dev->SetRenderTarget(0, x->rbSurf);
        x->dev->SetDepthStencilSurface(NULL);
        x->targetBound = 0;     // the N64 target is bound again (its EDRAM content kept) at the next draw
        x->stateDirty = 1;
        draw_textured(x, s->tex, x->uMax, x->vMax, 0.0f, 0.0f, (float)w, (float)h, (float)RB_WIDTH, (float)RB_HEIGHT);
        r.x1 = 0; r.y1 = (LONG)y1; r.x2 = (LONG)wa; r.y2 = (LONG)y2;   // 32x8-aligned
        dp.x = 0; dp.y = (LONG)y1;
        if (late && s->lateValid[k] && s->lateW[k] == w)
        {
            // The picture of the frame before goes to RDRAM now; this one is resolved
            // for the same copy back of the next frame, read once the GPU got there (its fence).
            x->dev->Resolve(D3DRESOLVE_RENDERTARGET0, &r, s->lateTex[k], &dp, 0, 0, NULL, 0.0f, 0, NULL);
            s->lateFence[k] = x->dev->InsertFence();
            s->latePending[k] = 1;
            s->lateR0[k] = r0;
            s->lateR1[k] = r1;
            from = s->lateBuf[k];
        }
        else
        {
        x->dev->Resolve(D3DRESOLVE_RENDERTARGET0, &r, x->rbTex, &dp, 0, 0, NULL, 0.0f, 0, NULL);
        {
            u64 w0 = h64_prof_now(x->sys);
            x->dev->BlockUntilIdle();
            x->stats.tCopyBackWait += h64_prof_now(x->sys) - w0;
        }
        if (FAILED(x->rbTex->LockRect(0, &lr, NULL, D3DLOCK_READONLY))) return;
        // The GPU wrote behind the CPU caches: drop any stale line first.
        for (i = 0; i < RB_WIDTH * RB_HEIGHT * 4; i += 128) __dcbf(i, lr.pBits);
        if (x->copyBuf.size() < RB_WIDTH * RB_HEIGHT) x->copyBuf.resize(RB_WIDTH * RB_HEIGHT);
        ur.left = 0; ur.top = (LONG)r0; ur.right = (LONG)w; ur.bottom = (LONG)r1;
        up.x = 0; up.y = (LONG)r0;
        XGUntileSurface(&x->copyBuf[0], w * 4, &up, lr.pBits, RB_WIDTH, RB_HEIGHT, &ur, 4);
        x->rbTex->UnlockRect(0);
        from = &x->copyBuf[0];
        if (late)
        {
            // The first copy back of it waited: kept as the "frame before" of the next.
            memcpy(s->lateBuf[k] + r0 * w, from + r0 * w, (r1 - r0) * w * 4);
            s->lateW[k] = w;
            s->lateValid[k] = 1;
        }
        }
        for (y = r0; y < r1; y++)
        {
            const u32 *src = &from[y * w];
            for (xx = 0; xx < w; xx++)
            {
                u32 a = s->addr + (y * w + xx) * s->bytes;
                if (a + s->bytes > H64_RDRAM_SIZE) break;
                store_pixel(snap ? snap + a : ram + a, s->fmt, src[xx]);
            }
        }
    }
    else
    {
    x->dev->BlockUntilIdle();
    if (FAILED(s->tex->LockRect(0, &lr, NULL, D3DLOCK_READONLY))) return;
    if (x->copyBuf.size() < RT_WIDTH * RT_HEIGHT) x->copyBuf.resize(RT_WIDTH * RT_HEIGHT);
    XGUntileSurface(&x->copyBuf[0], RT_WIDTH * 4, NULL, lr.pBits, RT_WIDTH, RT_HEIGHT, NULL, 4);
    s->tex->UnlockRect(0);
    for (y = r0; y < r1; y++)
    {
        const u32 *src = &x->copyBuf[(y * x->rtH / h) * RT_WIDTH];
        for (xx = 0; xx < w; xx++)
        {
            u32 a = s->addr + (y * w + xx) * s->bytes;
            if (a + s->bytes > H64_RDRAM_SIZE) break;
            store_pixel(snap ? snap + a : ram + a, s->fmt, src[xx * x->rtW / w]);
        }
    }
    }
    if (snap)
        ;   // RDRAM unchanged: nothing for the recompiler
    else if (x->deferNotify)
    {
        // On the graphics worker: the recompiler is the CPU thread's; tell it later.
        u32 lo = s->addr + w * r0 * s->bytes, hi = s->addr + w * r1 * s->bytes;
        if (x->pendingHi <= x->pendingLo) { x->pendingLo = lo; x->pendingHi = hi; }
        else { if (lo < x->pendingLo) x->pendingLo = lo; if (hi > x->pendingHi) x->pendingHi = hi; }
    }
    else
        h64_jit_notify_write(x->sys, s->addr + w * r0 * s->bytes, w * (r1 - r0) * s->bytes);
    if (!snap && s->sigValid) fb_sig_rows(x, s, r0, r1);   // gfxCpuOverGpu: these lines hold our copy now
    // The lines copied back so far (one range: a separate one replaces it),
    // for this snapshot only if it went into one.
    if (s->cleanSnap != (snap != NULL) || (snap && s->cleanGen != x->st->loadRamGen)) s->cleanLo = s->cleanHi = 0;
    s->cleanSnap = snap != NULL;
    s->cleanGen = x->st->loadRamGen;
    if (s->cleanHi > s->cleanLo && r0 <= s->cleanHi && r1 >= s->cleanLo)
    {
        if (r0 < s->cleanLo) s->cleanLo = r0;
        if (r1 > s->cleanHi) s->cleanHi = r1;
    }
    else
    {
        s->cleanLo = r0;
        s->cleanHi = r1;
    }
    if (!snap && s->cleanLo == 0 && s->cleanHi >= hc) s->gpuDirty = 0;
    x->stats.copyBacks++;
}

static void copy_back(Xenos *x, int slot)
{
    copy_back_rows(x, slot, 0, 0xFFFFFFFFu);
}

// The RDRAM a texture load reads (rounded up), from the texture image.
static void load_rdram_range(const H64RdpState *st, const u32 *w, u32 op, u32 *lo, u32 *hi)
{
    u32 sl = (w[0] >> 12) & 0xFFF, tl = w[0] & 0xFFF, sh = (w[1] >> 12) & 0xFFF, th = w[1] & 0xFFF;
    u32 size = st->texSize ? st->texSize : 1, bpl = (st->texWidth << size) >> 1, addr = st->texAddr & 0xFFFFFF;
    if (op == 0x33)   // LOAD_BLOCK: texels from (sl, tl) on
    {
        *lo = addr + tl * bpl + ((sl << size) >> 1);
        *hi = *lo + ((((sh - sl + 1) & 0xFFF) << size) >> 1) + 16;
    }
    else              // LOAD_TILE, LOAD_TLUT: lines tl..th
    {
        *lo = addr + (tl >> 2) * bpl;
        *hi = addr + ((th >> 2) + 1) * bpl + 16;
    }
}

// No copy backs: xenosdebug=5 (diagnosis), or the game's profile (Mario
// Golf and Mario Tennis: their courses, players and HUD were garbled or
// missing with them, and come out right without; Golf's pause menu then
// has a black background; gfxNoLoadCopy: Pokemon Puzzle League's boards).
static int no_copy_back(const Xenos *x)
{
    return x->debug == 5 || x->sys->options.gfxNoCopyBack || x->sys->options.gfxNoLoadCopy;
}

// Copies back the lines of a GPU image a load reads, unless done since it was drawn.
static void copy_back_timed(Xenos *x, int slot);
static void copy_back_for_load(Xenos *x, int slot, const u32 *w, u32 op)
{
    FbSlot *s;
    u32 lo, hi, rb, r0, r1;
    if (slot < 0 || !x->fb[slot].gpuDirty) return;
    s = &x->fb[slot];
    rb = (s->width ? s->width : 320) * (s->bytes ? s->bytes : 2);
    load_rdram_range(x->st, w, op, &lo, &hi);
    if (hi <= s->addr || no_copy_back(x)) { copy_back_timed(x, slot); return; }
    r0 = lo > s->addr ? (lo - s->addr) / rb : 0;
    r1 = (hi - s->addr + rb - 1) / rb;
    // Profile: the whole image at the first load (Dr. Mario reads its
    // background back six lines at a time, ~40 loads a frame, each waiting
    // for the GPU).
    if (x->sys->options.gfxCopyBackWhole)
    {
        r0 = 0;
        r1 = s->height ? s->height : 240;
        if (s->drawnH && s->drawnH < r1) r1 = s->drawnH;   // as copy_back_rows clamps it
    }
    if (s->cleanHi > s->cleanLo && r0 >= s->cleanLo && r1 <= s->cleanHi &&
        (!s->cleanSnap || (x->st->loadRam && s->cleanGen == x->st->loadRamGen)))
        return;   // copied back already (into this job's snapshot, if it was one)
    {
        u64 t0 = h64_prof_now(x->sys);
        copy_back_rows(x, slot, r0, r1);
        x->stats.tCopyBack += h64_prof_now(x->sys) - t0;
    }
}

// Whether a load reads lines of a colour image the CPU wrote over since the GPU
// drew it (H64RdpState.cpuRanges): it reads the snapshot as it is then.
static int load_cpu_written(Xenos *x, const u32 *w, u32 op)
{
    const H64RdpState *st = x->st;
    u32 sl = (w[0] >> 12) & 0xFFF, tl = w[0] & 0xFFF, sh = (w[1] >> 12) & 0xFFF, th = w[1] & 0xFFF;
    u32 sz = st->texSize ? st->texSize : 1, width = st->texWidth, lo, hi, i;
    if (!st->loadRam || !st->cpuRangeCount) return 0;
    // The bytes read, exactly (the snapshot's ranges are rounded up: the
    // line after a 16x1 palette image may well hold the CPU's data).
    if (op == 0x33)
    {
        lo = (st->texAddr & 0xFFFFFF) + ((tl * width + sl) << (sz - 1));
        hi = lo + ((((sh - sl + 1) & 0xFFF) << sz) >> 1);
    }
    else
    {
        u32 lines = (th >> 2) >= (tl >> 2) ? (th >> 2) - (tl >> 2) + 1 : 1;
        u32 pixels = ((sh >> 2) - (sl >> 2) + 1) & 0xFFF;
        lo = (st->texAddr & 0xFFFFFF) + (((tl >> 2) * width + (sl >> 2)) << (sz - 1));
        hi = op == 0x30 ? lo + pixels * 2 : lo + (lines - 1) * (width << (sz - 1)) + (pixels << (sz - 1));
    }
    for (i = 0; i < st->cpuRangeCount; i++)
        if (lo < st->cpuRanges[2 * i + 1] && hi > st->cpuRanges[2 * i]) { x->stats.cpuWrittenLoads++; return 1; }
    return 0;
}

// The colour image (slot) a texture load reads, if the GPU drew it (-1: none).
static int find_texture_slot(Xenos *x)
{
    u32 a = x->st->texAddr & 0xFFFFFF, i;
    int found = -1;
    // The image holding the address that starts closest to it, as for the VI
    // (h64_xenos_present_vi): another image's guessed extent may cover it too.
    for (i = 0; i < FB_SLOTS; i++)
    {
        const FbSlot *s = &x->fb[i];
        if (s->tex && (s->valid || s->gpuDirty) && a >= s->addr && a < s->addr + s->width * s->height * s->bytes &&
            (found < 0 || s->addr > x->fb[found].addr ||
             (s->addr == x->fb[found].addr && s->lastUse > x->fb[found].lastUse)))
            found = (int)i;
    }
    return found;
}

static void copy_back_timed(Xenos *x, int slot)
{
    if (slot < 0 || !x->fb[slot].gpuDirty) return;
    {
        // Already copied whole into this job's snapshot.
        const FbSlot *s = &x->fb[slot];
        u32 h = s->height ? s->height : 240;
        if (s->drawnH && s->drawnH < h) h = s->drawnH;
        if (s->cleanSnap && x->st->loadRam && s->cleanGen == x->st->loadRamGen && s->cleanLo == 0 && s->cleanHi >= h) return;
    }
    if (!no_copy_back(x))
    {
        u64 t0 = h64_prof_now(x->sys);
        copy_back(x, slot);
        x->stats.tCopyBack += h64_prof_now(x->sys) - t0;
    }
    else x->fb[slot].gpuDirty = 0;
}

static void log_load(Xenos *x, const u32 *w, u32 op, int slot)
{
    LoadRec r;
    const H64RdpState *st = x->st;
    if (x->loadLog.empty()) { x->logRam = st->loadRam; x->logGen = st->loadRamGen; }
    r.w0 = w[0];
    r.w1 = w[1];
    r.op = op;
    r.slot = slot;
    r.tile = st->tiles[(w[1] >> 24) & 7];
    r.texAddr = st->texAddr;
    r.texWidth = st->texWidth;
    r.texFmt = st->texFmt;
    r.texSize = st->texSize;
    x->loadLog.push_back(r);
}

// The TMEM words a load writes: [*lo, *lo + *n) in 64-bit words (wrapping at 512).
static void load_range(const H64RdpState *st, const u32 *w, u32 op, u32 *lo, u32 *n)
{
    const H64RdpTile *t = &st->tiles[(w[1] >> 24) & 7];
    u32 sl = (w[0] >> 12) & 0xFFF, tl = w[0] & 0xFFF, sh = (w[1] >> 12) & 0xFFF, th = w[1] & 0xFFF, size = st->texSize;
    *lo = t->offset >> 3;
    if (op == 0x30)        // LOAD_TLUT: each entry four times (8 bytes)
        *n = ((sh >> 2) - (sl >> 2) + 1) & 0x3FF;
    else if (op == 0x33)   // LOAD_BLOCK
        *n = ((((sh - sl + 1) & 0xFFF) << size) + 15) >> 4;
    else                   // LOAD_TILE: lines of `stride` bytes
    {
        u32 lines = (th >> 2) >= (tl >> 2) ? (th >> 2) - (tl >> 2) + 1 : 1;
        *n = lines * (t->stride >> 3);
    }
    if (*n > 512) *n = 512;
}

static void stale_mark(Xenos *x, u32 lo, u32 n, int on)
{
    u32 i;
    for (i = 0; i < n; i++)
    {
        u8 *m = &x->staleTmem[(lo + i) & 511];
        if (*m != (u8)on) { *m = (u8)on; x->staleCount += on ? 1 : (u32)-1; }
    }
}

// Whether a tile (and its palette) reads TMEM words a logged load left stale.
static int tile_reads_stale(Xenos *x, u32 tileIndex)
{
    const H64RdpState *st = x->st;
    const H64RdpTile *t = &st->tiles[tileIndex & 7];
    // The rows of the tile's size (one more: bilinear), fewer if its T mask wraps sooner.
    u32 rows = (t->thi >> 2) >= (t->tlo >> 2) ? (t->thi >> 2) - (t->tlo >> 2) + 2 : 1;
    u32 n, lo = t->offset >> 3, i, p0, pn;
    if (!x->staleCount) return 0;
    if (t->maskT && rows > (1u << t->maskT)) rows = 1u << t->maskT;
    n = rows * ((t->stride ? t->stride : 8) >> 3);
    if (n > 512) n = 512;
    for (i = 0; i < n; i++)
        if (x->staleTmem[(lo + i) & 511]) return 1;
    if (st->rasterFlags & RS_TLUT)
    {
        // The palette the texture reads: 16 entries (4-bit) or 256, 8 bytes each.
        if (t->size == 0) { p0 = 256 + ((t->palette & 15) << 4); pn = 16; }
        else { p0 = 256; pn = 256; }
        for (i = 0; i < pn; i++)
            if (x->staleTmem[p0 + i]) return 1;
    }
    return 0;
}

// TMEM is about to be decoded: the images logged loads read are copied back
// and the loads run again, in order, as they were (tile descriptor and
// texture image of the time), then the descriptors are put back. A log from
// another task (another RDRAM snapshot) is dropped.
static void resolve_loads(Xenos *x)
{
    H64RdpState *st = x->sys->rdpState;
    H64RdpTile tiles[8];
    u32 texAddr, texWidth, i;
    u8 texFmt, texSize;
    if (x->loadLog.empty()) return;
    x->stats.loadResolves++;
    if (st->loadRam != x->logRam || st->loadRamGen != x->logGen)
    {
        x->loadLog.clear();
        memset(x->staleTmem, 0, sizeof(x->staleTmem));
        x->staleCount = 0;
        return;
    }
    for (i = 0; i < x->loadLog.size(); i++)
        if (x->loadLog[i].slot >= 0)
        {
            if (x->fb[x->loadLog[i].slot].gpuDirty) x->stats.resolveCopyBacks++;
            copy_back_timed(x, x->loadLog[i].slot);
        }
    memcpy(tiles, st->tiles, sizeof(tiles));
    texAddr = st->texAddr; texWidth = st->texWidth; texFmt = st->texFmt; texSize = st->texSize;
    for (i = 0; i < x->loadLog.size(); i++)
    {
        const LoadRec *r = &x->loadLog[i];
        u32 t = (r->w1 >> 24) & 7;
        st->tiles[t] = r->tile;
        st->texAddr = r->texAddr; st->texWidth = r->texWidth; st->texFmt = r->texFmt; st->texSize = r->texSize;
        h64_rdp_load(x->sys, t, (r->w0 >> 12) & 0xFFF, r->w0 & 0xFFF, (r->w1 >> 12) & 0xFFF, r->w1 & 0xFFF,
                     r->op == 0x34 ? 0 : r->op == 0x30 ? 1 : 2);
    }
    memcpy(st->tiles, tiles, sizeof(tiles));
    st->texAddr = texAddr; st->texWidth = texWidth; st->texFmt = texFmt; st->texSize = texSize;
    x->loadLog.clear();
    memset(x->staleTmem, 0, sizeof(x->staleTmem));
    x->staleCount = 0;
    x->tmemGen++;
}

// ---------------------------------------------------------------- render states
// The current colour image was drawn down to line `bottom`.
static void note_drawn(Xenos *x, u32 bottom)
{
    if (x->curSlot >= 0 && x->fb[x->curSlot].drawnH < bottom) x->fb[x->curSlot].drawnH = bottom;
}

static void set_scissor(Xenos *x, float sx, float sy)
{
    RECT r;
    float xlo = (float)(x->st->scissorXlo >> 2), xhi = (float)(x->st->scissorXhi >> 2);
    float fbw = (float)(x->st->colorWidth ? x->st->colorWidth : 320);
    if ((x->sys->options.gfxTallFrame && x->st->colorWidth > 320) || (x->sys->options.gfxTallScissor && x->st->colorWidth))
    {
        // A scissor taller than the 4:3 guess (up to 1.25 times the width;
        // gfxTallScissor: 1.5 times at 320 or less, World Driver Championship's
        // 320 x 480): the image's real height, kept for that width.
        u32 w = x->st->colorWidth, h = (x->st->scissorYhi + 3) >> 2;
        if (h > fb_height(x, w) && h <= (w > 320 ? w * 5 / 4 : w * 3 / 2))
        {
            x->tallW = w;
            x->tallH = h;
            H64_INFO("[xenos] %u-wide images are %u lines tall (scissor)", w, h);
        }
    }
    note_drawn(x, (x->st->scissorYhi + 3) >> 2);
    if (!ws_wide(xhi - xlo, fbw) && !(x->sys->options.gfxWsBorder && xlo <= 16 && xhi >= fbw - 16))
    {
        xlo = ws_x(x, xlo, fbw);
        xhi = ws_x(x, xhi, fbw);
    }
    r.left = (LONG)(xlo * sx);
    r.top = (LONG)((x->st->scissorYlo >> 2) * sy);
    r.right = (LONG)(xhi * sx);
    r.bottom = (LONG)((x->st->scissorYhi >> 2) * sy);
    if (r.right > (LONG)x->rtW) r.right = (LONG)x->rtW;
    if (r.bottom > (LONG)x->rtH) r.bottom = (LONG)x->rtH;
    if (r.left < 0) r.left = 0;
    if (r.top < 0) r.top = 0;
    if (r.right <= r.left || r.bottom <= r.top) { r.left = r.top = 0; r.right = r.bottom = 1; }
    x->dev->SetScissorRect(&r);
    x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
}

static void set_color_const(Xenos *x, u32 reg, u32 rgba)
{
    float c[4];
    c[0] = (float)(rgba >> 24) / 255.0f;
    c[1] = (float)((rgba >> 16) & 0xFF) / 255.0f;
    c[2] = (float)((rgba >> 8) & 0xFF) / 255.0f;
    c[3] = (float)(rgba & 0xFF) / 255.0f;
    x->dev->SetPixelShaderConstantF(reg, c, 1);
}

// Blender: the last cycle's (P * A + M * B) mapped to GPU blending.
// Returns whether it blends (set_alpha_test: an HD texture's cut).
static int set_blend(Xenos *x, int lastCycle)
{
    const H64RdpState *st = x->st;
    const u8 *b = st->blend[lastCycle];
    int force = (st->depthBlendFlags & DB_FORCE_BLEND) != 0;
    // P: 0 in, 1 mem, 2 blend colour, 3 fog; A: 0 combined alpha, 1 fog alpha, 2 shade alpha, 3 zero;
    // M: as P; B: 0 one minus A, 1 memory alpha, 2 one, 3 zero.
    // P = fog over memory blends as P = in: the shader's colour is the fog colour then (KEY_BL_FOG).
    // Banjo-Kazooie tints the screen under water with a full-screen rectangle blended so; drawn
    // opaque, with the combiner's colour (0), the screen went black.
    // P * 0 + mem * 1 (A zero, B one minus A or one): memory unchanged, whatever P is - only
    // the depth is written. OoT's Lens of Truth masks the depth so (P the blend colour, Z from
    // the primitive): drawn opaque, the combiner's grey covered the lens circle.
    if (force && b[1] == 3 && b[2] == 1 && (b[3] == 0 || b[3] == 2))
    {
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ZERO);
        x->dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
        return 1;
    }
    if (force && (b[0] == 0 || b[0] == 3) && b[2] == 1 && (b[1] == 0 || b[1] == 2) && b[3] == 0)
    {
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        x->dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        return 1;
    }
    else if (force && (b[0] == 0 || b[0] == 3) && b[2] == 1 && b[3] == 0 && (b[1] == 1 || b[1] == 3))
    {
        // in * A + mem * (1 - A) with A the fog colour's alpha (or zero): a
        // constant blend factor. Bomberman 64 fades its title with a
        // full-screen rectangle blended so; drawn opaque, the title was black.
        u32 a = b[1] == 1 ? (st->fogColor & 0xFF) : 0;
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_BLENDFACTOR);
        x->dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVBLENDFACTOR);
        x->dev->SetRenderState(D3DRS_BLENDFACTOR, D3DCOLOR_ARGB(a, a, a, a));
        return 1;
    }
    else if (force && b[0] == 0 && b[2] == 1 && b[3] == 2)
    {
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_SRCBLEND, b[1] == 3 ? D3DBLEND_ZERO : D3DBLEND_SRCALPHA);
        x->dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
        return 1;
    }
    else if (force && b[0] == 1 && b[2] == 0 && b[3] == 0)
    {
        // mem * A + in * (1 - A)
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_INVSRCALPHA);
        x->dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCALPHA);
        return 1;
    }
    x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    return 0;
}

static void set_depth(Xenos *x, int hasDepth)
{
    const H64RdpState *st = x->st;
    int test = hasDepth && (st->depthBlendFlags & DB_DEPTH_TEST) && x->debug != 10;   // xenosdebug=10: no depth (diagnosis)
    int update = hasDepth && (st->depthBlendFlags & DB_DEPTH_UPDATE) && x->debug != 10;
    if ((test || update) && (st->depthAddr & 0xFFFFFF) != x->edramDepthAddr)
    {
        // Another depth image than the one in EDRAM: its content is unknown.
        // (The scissor is set after this, see setup_combined.)
        x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        x->dev->Clear(0, NULL, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
        x->edramDepthAddr = st->depthAddr & 0xFFFFFF;
    }
    if (test || update) x->lastDepthAddr = st->depthAddr & 0xFFFFFF;
    x->dev->SetRenderState(D3DRS_ZENABLE, test || update ? TRUE : FALSE);
    x->dev->SetRenderState(D3DRS_ZFUNC, test ? D3DCMP_LESSEQUAL : D3DCMP_ALWAYS);
    x->dev->SetRenderState(D3DRS_ZWRITEENABLE, update && st->zMode != 3 ? TRUE : FALSE);
    if (st->zMode == 3 || st->zMode == 2)
    {
        // Decal: the N64 passes a pixel whose depth is within the surface's
        // own slope (dz) of the stored one. Translucent surfaces (Z mode XLU)
        // also pass within dz: OoT draws its paths as translucent layers on
        // the ground mesh (Kokiri forest). A bias of a few depth slopes (the
        // N64 pixel is 3 render-target pixels wide) plus a constant keeps
        // them on their surface instead of fighting with it (Mario's shadow,
        // the paths appearing and vanishing as the camera moved).
        float bias = -0.0001f, slope = -6.0f, c[4] = { -0.0001f, -6.0f, 0.0f, 0.0f };
        x->dev->SetRenderState(D3DRS_DEPTHBIAS, *(DWORD *)&bias);
        x->dev->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, *(DWORD *)&slope);
        x->dev->SetPixelShaderConstantF(7, c, 1);   // the same bias where the shader writes the depth (KEY_DEPTH)
    }
    else
    {
        float c[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        x->dev->SetRenderState(D3DRS_DEPTHBIAS, 0);
        x->dev->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, 0);
        x->dev->SetPixelShaderConstantF(7, c, 1);
    }
}

// hires: the texture is an HD pack's, drawn without blending (a cut-out). Its "transparent"
// texels are seldom 0 - soft edges, upscaling, filtering and DXT leave small alphas - where
// the N64's own were 0 or 255 (one bit): against 0 they passed, the items of Smash Remix
// drawn in a square of noise. Cut at half instead, as that one bit did. Not when it blends:
// a pack's half-transparent pictures are meant so there (the series emblems behind the
// damage, ~30% alpha, vanished under the half cut).
#define HD_ALPHA_REF 0x80
// Alpha compare against the RDP's random threshold (ALPHA_COMPARE dither): the
// combiner shader drops those pixels itself (KEY_ADITHER). Not where the RDP
// compares the coverage instead (see set_alpha_test), nor in copy mode.
static int alpha_dither(const H64RdpState *st)
{
    u32 f = st->rasterFlags;
    return (f & (RS_ALPHA_TEST | RS_ALPHA_TEST_DITHER)) == (RS_ALPHA_TEST | RS_ALPHA_TEST_DITHER) &&
           (f & (RS_ALPHA_CVG_SELECT | RS_CVG_TIMES_ALPHA)) != RS_ALPHA_CVG_SELECT && !(f & RS_COPY);
}

static void set_alpha_test(Xenos *x, int hires)
{
    const H64RdpState *st = x->st;
    if (alpha_dither(st))
    {
        x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        return;
    }
    // Alpha from coverage (ALPHA_CVG_SELECT) without coverage times alpha: the RDP compares the
    // coverage, full inside a triangle, not the combiner's alpha - nothing is dropped. Army Men:
    // Air Combat draws its ground so (anti-aliased opaque surface, alpha compare on) with palette
    // texels of alpha 0: all of it was dropped, a black ground under the units. Copy mode
    // compares the texel's alpha whatever these bits say.
    if ((st->rasterFlags & (RS_ALPHA_CVG_SELECT | RS_CVG_TIMES_ALPHA | RS_COPY)) == RS_ALPHA_CVG_SELECT)
        x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    else if ((st->rasterFlags & RS_ALPHA_TEST) && hires && (st->blendColor & 0xFF) < HD_ALPHA_REF)
    {
        x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATEREQUAL);
        x->dev->SetRenderState(D3DRS_ALPHAREF, HD_ALPHA_REF);
    }
    else if (st->rasterFlags & RS_ALPHA_TEST)
    {
        // The RDP drops a pixel whose alpha is below the blend colour's
        // alpha. Against 0 nothing is dropped; dropping alpha 0 there is the
        // default, profile gfxAlphaRef0Pass keeps it (Hot Wheels Turbo Racing
        // draws with alpha = texel alpha * fog factor: unfogged surfaces vanished).
        u32 ref = st->blendColor & 0xFF;
        x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_ALPHAFUNC, ref || x->sys->options.gfxAlphaRef0Pass ? D3DCMP_GREATEREQUAL : D3DCMP_GREATER);
        x->dev->SetRenderState(D3DRS_ALPHAREF, ref);
    }
    else if (st->rasterFlags & RS_CVG_TIMES_ALPHA)
    {
        // Coverage times alpha: the RDP's coverage becomes alpha * 8 / 256
        // subsamples and only a pixel left with none is dropped (colour and
        // depth): alpha below 32 (one half dropped parts of Conker's pub door).
        x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATEREQUAL);
        x->dev->SetRenderState(D3DRS_ALPHAREF, hires ? HD_ALPHA_REF : 0x20);   // an HD texture: as above
    }
    else
        x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
}

// Common setup of a combined (1/2-cycle) primitive. Returns the scales from
// N64 pixels to the render target.
// xenosdebug=4: log each new drawing mode once (combiner, other modes, depth,
// tiles), up to 300 lines, to find what a scene draws with (diagnosis).
static void log_mode(Xenos *x, int hasDepth, u32 tile)
{
    const H64RdpState *st = x->st;
    const H64RdpTile *a = &st->tiles[tile & 7], *b = &st->tiles[(tile + 1) & 7];
    u64 key = 0xCBF29CE484222325ull;
    u32 v[8];
    if (x->modeLog.size() >= (x->gfxLog ? 3000u : 300u)) return;
    v[0] = (u32)x->combineRaw; v[1] = (u32)(x->combineRaw >> 32); v[2] = st->rasterFlags; v[3] = st->depthBlendFlags;
    v[4] = st->zMode | (hasDepth << 4) | (tile << 8); v[5] = st->blend[0][0] | st->blend[0][1] << 4 | st->blend[0][2] << 8 | st->blend[0][3] << 12 |
                                       st->blend[1][0] << 16 | st->blend[1][1] << 20 | st->blend[1][2] << 24 | st->blend[1][3] << 28;
    v[6] = a->fmt | a->size << 4 | a->maskS << 8 | a->maskT << 12 | a->shiftS << 16 | a->shiftT << 20 | a->flags << 24;
    v[7] = b->fmt | b->size << 4 | b->maskS << 8 | b->maskT << 12 | b->shiftS << 16 | b->shiftT << 20 | b->flags << 24;
    key = fnv64(key, (const u8 *)v, sizeof(v));
    if (x->modeLog.find(key) != x->modeLog.end()) return;
    x->modeLog[key] = 1;
    H64_INFO("[mode] cc %08X%08X rf %08X db %08X z %u depth %d tile %u blend %08X t0 %07X t1 %07X prim %08X env %08X primlod %u",
             v[1], v[0], v[2], v[3], st->zMode, hasDepth, tile, v[5], v[6], v[7], st->primColor, st->envColor, st->primLodFrac);
}

static void setup_combined(Xenos *x, int hasDepth, TexBinding *tb0, TexBinding *tb1, u32 tile, int zOut)
{
    if (x->debug == 4 || x->gfxLog) log_mode(x, hasDepth, tile);
    const H64RdpState *st = x->st;
    int two = (st->rasterFlags & RS_MULTI_CYCLE) != 0, blended;
    u32 flags = two ? KEY_TWO_CYCLE : 0;
    float c[4], fbw = (float)(st->colorWidth ? st->colorWidth : 320), fbh = (float)fb_height(x, st->colorWidth);
    const u8 *b0 = st->blend[0], *bl = st->blend[two ? 1 : 0];
    IDirect3DPixelShader9 *ps;
    if (two && b0[0] == 3 && b0[1] == 2 && b0[2] == 0 && b0[3] == 0) flags |= KEY_FOG;
    if (!two && b0[0] == 3 && b0[1] == 2 && b0[2] == 0 && b0[3] == 0) flags |= KEY_FOG;
    // Fog colour * fog alpha + in * (1 - A) (G_RM_FOG_PRIM_A): the fog colour laid over by a strength of its own - Smash
    // Bros.' flashes (a fighter come back, stunned by a broken shield) were ignored, the fighter as ever (12-25).
    if (b0[0] == 3 && b0[1] == 1 && b0[2] == 0 && b0[3] == 0) flags |= KEY_FOG_A;
    if ((st->depthBlendFlags & DB_FORCE_BLEND) && bl[0] == 3 && bl[2] == 1 && bl[3] == 0)
    {
        // Fog colour * A + memory * (1 - A) (set_blend); A = shade alpha comes from the shader too.
        flags |= KEY_BL_FOG;
        if (bl[1] == 2) flags |= KEY_BL_SHADEA;
    }
    if (zOut && hasDepth && (st->depthBlendFlags & (DB_DEPTH_TEST | DB_DEPTH_UPDATE))) flags |= KEY_DEPTH;
    if (x->texFilter == 0 && !(x->hts && x->hiTex) && (st->rasterFlags & RS_SAMPLE_QUAD) && !(st->rasterFlags & RS_COPY)) flags |= KEY_3POINT;
    if (alpha_dither(st)) flags |= KEY_ADITHER;
    ps = combiner_shader(x, flags);
    x->dev->SetPixelShader(ps ? ps : x->psFallback);
    set_color_const(x, 0, st->primColor);
    set_color_const(x, 1, st->envColor);
    set_color_const(x, 2, st->fogColor);
    set_color_const(x, 3, st->blendColor);
    c[0] = st->primLodFrac / 255.0f;
    c[1] = (float)st->convert[4] / 255.0f;
    c[2] = (float)st->convert[5] / 255.0f;
    c[3] = 0;
    x->dev->SetPixelShaderConstantF(4, c, 1);
    c[0] = st->keyCenter[0] / 255.0f; c[1] = st->keyCenter[1] / 255.0f; c[2] = st->keyCenter[2] / 255.0f; c[3] = 0;
    x->dev->SetPixelShaderConstantF(5, c, 1);
    c[0] = st->keyScale[0] / 255.0f; c[1] = st->keyScale[1] / 255.0f; c[2] = st->keyScale[2] / 255.0f; c[3] = 0;
    x->dev->SetPixelShaderConstantF(6, c, 1);
    if (flags & KEY_ADITHER)
    {
        c[0] = (float)((x->presentCount * 37u) % 997u); c[1] = (float)((x->presentCount * 91u) % 991u); c[2] = c[3] = 0;
        x->dev->SetPixelShaderConstantF(10, c, 1);
    }
    c[0] = 2.0f / fbw; c[1] = -2.0f / fbh; c[2] = 0; c[3] = 0;
    x->dev->SetVertexShaderConstantF(0, c, 1);
    {
        // A full cache is emptied while a texture is looked up, which puts the
        // dummy (white) texture on both units: if that happened for unit 1,
        // unit 0 must be bound again (OoT's title logo: one white strip for a frame).
        u32 retires = x->retires;
        bind_texture(x, 0, tile, tb0);
        if (x->usesT1)
            bind_texture(x, 1, (tile + 1) & 7, tb1);
        else
        {
            // Tile + 1 is not sampled: not decoded (PD's cutscene strips: one
            // useless texture each, filling the texture arena).
            *tb1 = *tb0;
            x->dev->SetTexture(1, x->dummy);
        }
        if (x->retires != retires) bind_texture(x, 0, tile, tb0);
    }
    blended = set_blend(x, two ? 1 : 0);
    set_depth(x, hasDepth);
    set_alpha_test(x, tb0->hires && !blended);
    set_scissor(x, x->rtW / fbw, x->rtH / fbh);
    x->dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
}


// ---------------------------------------------------------------- primitives
static void flush_batch(Xenos *x)
{
    u64 t0;
    if (!x->batchN) return;
    t0 = h64_prof_now(x->sys);
    x->dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, x->batchN / 3, x->batch, sizeof(XVtx));
    x->stats.tDraw += h64_prof_now(x->sys) - t0;
    x->stats.draws++;
    x->batchN = 0;
}

// Profile gfxSoftSmall: the colour image now is one the software RDP draws
// (16 bits, narrower than 320; xenos_rdp).
static int soft_small(const Xenos *x)
{
    const H64RdpState *st = x->st;
    return x->sys->options.gfxSoftSmall && st->colorWidth && st->colorWidth < 320 && (st->colorFmt == FB_RGBA5551 || st->colorFmt == FB_IA88);
}

static void xenos_rdp(void *user, const u64 *words, u32 count);   // below

// Profile gfxNoCopyBack: a triangle or rectangle drawn with the depth image
// as the colour image is left out. Our depth is the EDRAM's, apart from any
// colour image: drawn, it went into a colour slot of its own that is never
// shown, read as a texture or copied back, and each change to it and back
// cost a whole-target resolve and restore. Mario Tennis alternates its frame
// and its depth image (0x400) up to ~100 times a frame in matches: 20-33
// VI/s. Depth fills stay depth clears (fill_rect).
static int colour_is_depth(const Xenos *x)
{
    const H64RdpState *st = x->st;
    return (x->sys->options.gfxNoCopyBack || x->sys->options.gfxDepthDrawDrop) &&
           (st->colorAddr & 0xFFFFFF) == (st->depthAddr & 0xFFFFFF);
}

static void xenos_triangle(void *user, const H64RenderVertex *a, const H64RenderVertex *b, const H64RenderVertex *c,
                           u32 flags, u32 tile, u32 levels)
{
    Xenos *x = (Xenos *)user;
    const H64RdpState *st = x->st;
    const H64RenderVertex *v[3];
    const H64RdpTile *t0 = &st->tiles[tile & 7], *t1 = &st->tiles[(tile + 1) & 7];
    XVtx *q;
    int i, persp = (st->rasterFlags & RS_PERSPECTIVE) != 0, wsFull;
    if (colour_is_depth(x)) return;
    if (soft_small(x) || (x->sys->options.gfxSoft8bit && st->colorFmt == FB_I8))
    {
        // An image the software RDP draws (profiles gfxSoftSmall, gfxSoft8bit - Conker's
        // 64-pixel 8-bit image, copied back each frame from the GPU): as an RDP triangle command.
        u64 w[22];
        u32 n = h64_rdp_build_triangle(a, b, c, flags, tile, levels, w);
        xenos_rdp(user, w, n);
        return;
    }
    (void)levels;
    if (st->rasterFlags & (RS_FILL | RS_COPY)) return;
    if (!st->usePrimDepth)
        for (i = 0; i < 3; i++)
        {
            const H64RenderVertex *vv = i == 0 ? a : i == 1 ? b : c;
            if (vv->z < 0.0f || vv->z > 32767.0f) flags |= TRI_ZOUT;
        }
    if (x->debug == 15)
    {
        // xenosdebug=15 (measuring tool): the depths the triangles bring.
        x->dzTris++;
        if (st->usePrimDepth) { x->dzPrim++; x->dzLastPrim = st->primDepth; }
        else
            for (i = 0; i < 3; i++)
            {
                const H64RenderVertex *vv = i == 0 ? a : i == 1 ? b : c;
                if (vv->z >= 32767.0f) { x->dzHigh++; break; }
            }
        for (i = 0; i < 3 && !st->usePrimDepth; i++)
        {
            float vz = (i == 0 ? a : i == 1 ? b : c)->z;
            if (x->dzTris == 1 && i == 0) x->dzMin = x->dzMax = vz;
            if (vz < x->dzMin) x->dzMin = vz;
            if (vz > x->dzMax) x->dzMax = vz;
        }
    }
    if (x->stateDirty || flags != x->batchFlags || tile != x->batchTile || x->batchN + 3 > BATCH_VERTICES)
    {
        flush_batch(x);
        // TMEM as the loads left it (copy backs put off) before a texture is decoded from it.
        if (x->staleCount && (tile_reads_stale(x, tile) || tile_reads_stale(x, tile + 1)))
            resolve_loads(x);
        select_framebuffer(x);
        if (x->curSlot >= 0) x->fb[x->curSlot].fillOnly = 0;
        setup_combined(x, (flags & H64_TRI_ZBUFFER) != 0, &x->batchTb0, &x->batchTb1, tile, (flags & TRI_ZOUT) != 0);
        x->batchFlags = flags;
        x->batchTile = tile;
        x->stateDirty = 0;
        // tex_coord as s * A + B, once a batch (it took int-to-float
        // conversions and divisions, four times a vertex).
        tc_affine(t0->shiftS, (s32)t0->slo, x->batchTb0.w, &x->batchA[0], &x->batchB[0]);
        tc_affine(t0->shiftT, (s32)t0->tlo, x->batchTb0.h, &x->batchA[1], &x->batchB[1]);
        tc_affine(t1->shiftS, (s32)t1->slo, x->batchTb1.w, &x->batchA[2], &x->batchB[2]);
        tc_affine(t1->shiftT, (s32)t1->tlo, x->batchTb1.h, &x->batchA[3], &x->batchB[3]);
    }
    v[0] = a; v[1] = b; v[2] = c;
    wsFull = 1;
    if (x->wsMain)
    {
        // 16:9 widescreen: a triangle from one screen edge exactly to the
        // other is a 2D background (MK64's sky gradient), stretched like the
        // full-width rectangles instead of narrowed; so is a flat one (w = 1,
        // an orthographic projection) at least 90 % as wide.
        float fbw = (float)(st->colorWidth ? st->colorWidth : 320), lo = v[0]->x, hi = v[0]->x;
        int flat = v[0]->invw == 1.0f && v[1]->invw == 1.0f && v[2]->invw == 1.0f;
        for (i = 1; i < 3; i++) { if (v[i]->x < lo) lo = v[i]->x; if (v[i]->x > hi) hi = v[i]->x; }
        wsFull = (lo > -0.6f && lo < 0.6f && hi > fbw - 0.6f && hi < fbw + 0.6f) || (flat && ws_wide(hi - lo, fbw));
    }
    q = &x->batch[x->batchN];
    x->batchN += 3;
    for (i = 0; i < 3; i++)
    {
        float w = persp && v[i]->invw > 0 ? 1.0f / v[i]->invw : 1.0f;
        float z = st->usePrimDepth ? (float)(st->primDepth >> 16) : v[i]->z;
        q[i].x = wsFull ? v[i]->x : ws_x(x, v[i]->x, (float)(st->colorWidth ? st->colorWidth : 320));
        q[i].y = v[i]->y;
        q[i].z = z / 32767.0f;
        q[i].w = w;
        if (flags & H64_TRI_SHADE)
        {
            q[i].col[0] = v[i]->r * (1.0f / 255.0f);
            q[i].col[1] = v[i]->g * (1.0f / 255.0f);
            q[i].col[2] = v[i]->b * (1.0f / 255.0f);
            q[i].col[3] = v[i]->a * (1.0f / 255.0f);
        }
        else
            q[i].col[0] = q[i].col[1] = q[i].col[2] = q[i].col[3] = 0.0f;
        q[i].u0 = v[i]->s * x->batchA[0] + x->batchB[0];
        q[i].v0 = v[i]->t * x->batchA[1] + x->batchB[1];
        q[i].u1 = v[i]->s * x->batchA[2] + x->batchB[2];
        q[i].v1 = v[i]->t * x->batchA[3] + x->batchB[3];
    }
    x->stats.triangles++;
}

// Profile gfxDepthFillToRdram: a depth clear also fills the depth image in
// RDRAM, where the game reads it with the CPU (DK64's camera checks whether
// Kong is hidden; with the GPU's depth only, it read stale values).
static void depth_fill_rdram(Xenos *x, u32 x0, u32 x1, u32 y0, u32 y1)
{
    const H64RdpState *st = x->st;
    u32 w = st->colorWidth ? st->colorWidth : 320, base = st->depthAddr & 0xFFFFFE, y, xx, lo, hi;
    u8 *ram = x->sys->rdram;
    if (x1 >= w) x1 = w - 1;
    if (x0 > x1 || y0 > y1) return;
    for (y = y0; y <= y1; y++)
        for (xx = x0; xx <= x1; xx++)
        {
            u32 a = base + (y * w + xx) * 2;
            if (a + 2 > H64_RDRAM_SIZE) return;
            h64_store_be16(ram + a, (u16)((xx & 1) ? st->fillColor : st->fillColor >> 16));
        }
    lo = base + (y0 * w + x0) * 2;
    hi = base + (y1 * w + x1) * 2 + 2;
    if (x->deferNotify)
    {
        // On the graphics worker: the recompiler is the CPU thread's; tell it later.
        if (x->pendingHi <= x->pendingLo) { x->pendingLo = lo; x->pendingHi = hi; }
        else { if (lo < x->pendingLo) x->pendingLo = lo; if (hi > x->pendingHi) x->pendingHi = hi; }
    }
    else
        h64_jit_notify_write(x->sys, lo, hi - lo);
}

static void fill_rect(Xenos *x, const u32 *w)
{
    const H64RdpState *st = x->st;
    float fbw = (float)(st->colorWidth ? st->colorWidth : 320), fbh = (float)fb_height(x, st->colorWidth);
    float sx = x->rtW / fbw, sy = x->rtH / fbh;
    u32 xh = (w[0] >> 12) & 0xFFF, yh = w[0] & 0xFFF, xl = (w[1] >> 12) & 0xFFF, yl = w[1] & 0xFFF;
    D3DRECT r;
    float fx1 = (float)(xl >> 2), fx2 = (float)((xh >> 2) + 1);
    // Full width, or (profile gfxWsBorder) touching an edge: in place.
    if (!ws_wide(fx2 - fx1, fbw) && !(x->sys->options.gfxWsBorder && ((xl >> 2) == 0 || fx2 >= fbw)))
    {
        fx1 = ws_x(x, fx1, fbw);
        fx2 = ws_x(x, fx2, fbw);
    }
    r.x1 = (LONG)(fx1 * sx);
    r.y1 = (LONG)((yl >> 2) * sy);
    r.x2 = (LONG)(fx2 * sx);
    r.y2 = (LONG)(((yh >> 2) + 1) * sy);
    if (r.x2 > (LONG)x->rtW) r.x2 = (LONG)x->rtW;
    if (r.y2 > (LONG)x->rtH) r.y2 = (LONG)x->rtH;
    if (r.x1 >= r.x2 || r.y1 >= r.y2) return;
    x->stats.fills++;
    // Profile gfxCpuOverGpu (Halo 64, libdragon's rdpq_attach(zbuf, NULL)): its depth clear is a fill with the depth
    // image as the colour image and no depth image set again, so it is told by the depth image last drawn with.
    if ((st->colorAddr & 0xFFFFFF) == (st->depthAddr & 0xFFFFFF) ||
        (x->sys->options.gfxCpuOverGpu && x->lastDepthAddr && (st->colorAddr & 0xFFFFFF) == x->lastDepthAddr))
    {
        // Filling the depth image: a depth clear of the frame being drawn.
        // Whatever colour image the EDRAM target holds (the depth is separate
        // EDRAM): it is bound again first (unbound after a present or a copy
        // back, which used to skip the clear; harmless while every change of
        // colour image cleared the depth too).
        // Clear() keeps to the scissor of the last draw: Mario Kart 64
        // clears each player's view after drawing the one beside it, and the
        // top-right view kept the previous frame's depth (holes in its walls).
        // A colour image the GPU drew at the depth image's address is overwritten
        // by this fill, as in RDRAM: its slot is dropped. Conker's pause keeps its
        // last frame in the depth image's memory; the slot stayed, and each later
        // load of depth rows copied that old frame back over them.
        u32 i, depth = (st->colorAddr & 0xFFFFFF) == (st->depthAddr & 0xFFFFFF) ? st->depthAddr & 0xFFFFFF : x->lastDepthAddr;
        for (i = 0; i < FB_SLOTS; i++)
        {
            FbSlot *s = &x->fb[i];
            if (!s->tex || s->addr != depth) continue;
            s->valid = 0;
            s->gpuDirty = 0;
            s->addr = 0xFFFFFFFFu;
            if (x->edramOwner == (int)i) x->edramOwner = -1;
            if (x->curSlot == (int)i) x->curSlot = -1;
        }
        flush_batch(x);
        bind_n64_target(x);
        x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        x->stateDirty = 1;
        x->dev->Clear(1, &r, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
        x->edramDepthAddr = depth;
        if (x->sys->options.gfxDepthFillToRdram) depth_fill_rdram(x, xl >> 2, xh >> 2, yl >> 2, yh >> 2);
        return;
    }
    if (st->scissorXhi || st->scissorYhi)
    {
        // A colour fill keeps to the scissor, as the RDP's spans do (scissor
        // rounding as set_scissor). Star Fox 64 draws its stars as 1-pixel
        // fills, also outside its scissor: they piled up in the border the
        // game leaves alone, a dotted blue frame around the picture.
        float cx1 = (float)(xl >> 2), cx2 = (float)((xh >> 2) + 1);
        float sxlo = (float)(st->scissorXlo >> 2), sxhi = (float)(st->scissorXhi >> 2);
        u32 cy1 = yl >> 2, cy2 = (yh >> 2) + 1, sylo = st->scissorYlo >> 2, syhi = st->scissorYhi >> 2;
        if (cx1 < sxlo) cx1 = sxlo;
        if (cx2 > sxhi) cx2 = sxhi;
        if (cy1 < sylo) cy1 = sylo;
        if (cy2 > syhi) cy2 = syhi;
        if (cx1 >= cx2 || cy1 >= cy2) return;
        if (cx1 > (float)(xl >> 2) || cx2 < (float)((xh >> 2) + 1))
        {
            fx1 = cx1; fx2 = cx2;
            if (!ws_wide(fx2 - fx1, fbw) && !(x->sys->options.gfxWsBorder && (cx1 <= 0.0f || fx2 >= fbw)))
            {
                fx1 = ws_x(x, fx1, fbw);
                fx2 = ws_x(x, fx2, fbw);
            }
            r.x1 = (LONG)(fx1 * sx);
            r.x2 = (LONG)(fx2 * sx);
        }
        r.y1 = (LONG)(cy1 * sy);
        r.y2 = (LONG)(cy2 * sy);
        if (r.x2 > (LONG)x->rtW) r.x2 = (LONG)x->rtW;
        if (r.y2 > (LONG)x->rtH) r.y2 = (LONG)x->rtH;
        if (r.x1 >= r.x2 || r.y1 >= r.y2) return;
    }
    select_framebuffer(x);
    {
        u32 bottom = (yh >> 2) + 1, sb = (st->scissorYhi + 3) >> 2;
        note_drawn(x, bottom < sb ? bottom : sb);
    }
    {
        u32 c = st->fillColor, argb;
        if (st->colorFmt == FB_RGBA8888)
            argb = ((c & 0xFF) << 24) | (c >> 8);
        else
        {
            u32 p = c >> 16, R = (p >> 11) & 31, G = (p >> 6) & 31, B = (p >> 1) & 31;
            argb = 0xFF000000u | ((R << 3 | R >> 2) << 16) | ((G << 3 | G >> 2) << 8) | (B << 3 | B >> 2);
        }
        x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        x->dev->Clear(1, &r, D3DCLEAR_TARGET, x->debug == 1 ? 0xFF00FF00 : argb, 1.0f, 0);
    }
}

// A texture load from a colour image the GPU drew (same texel size and
// width): where its texels came from, for fb_rect_source. Perfect Dark's
// cutscenes blend the previous frame over the new one, one LoadBlock and one
// rectangle per line: decoding those ~180 strips a frame on the CPU (after
// copying the frame back) took ~25 ms; the GPU samples its own frame instead.
static void fb_load(Xenos *x, const u32 *w, int block)
{
    const H64RdpState *st = x->st;
    const H64RdpTile *lt = &st->tiles[(w[1] >> 24) & 7];
    u32 a = st->texAddr & 0xFFFFFF, i, bytes = st->texSize == 2 ? 2 : st->texSize == 3 ? 4 : 0;
    u32 sl = (w[0] >> 12) & 0xFFF, tl = w[0] & 0xFFF, sh = (w[1] >> 12) & 0xFFF, th = w[1] & 0xFFF;
    int found = -1;
    if (!bytes || st->texFmt != 0 || x->debug == 5 || x->sys->options.gfxNoLoadCopy) return;
    for (i = 0; i < FB_SLOTS; i++)
    {
        const FbSlot *s = &x->fb[i];
        // Profile gfxNoCopyBack: whole frames only, sampled on the GPU (no
        // RDRAM write). Mario Tennis's pause menu draws over its last frame:
        // from RDRAM, never written, black with stripes of old HUD letters.
        // Narrow images only when drawn since the last present (rendered to
        // a texture this frame: its replay zooms on the ball through 64-pixel
        // images, a square of noise from RDRAM); older ones keep reading
        // RDRAM, which the CPU may have rewritten (players and net, see profile).
        if (no_copy_back(x) && s->width < 320 && s->drawnAt != x->presentCount) continue;
        if (s->valid && s->tex && s->bytes == bytes && s->width == st->texWidth && a >= s->addr &&
            a < s->addr + s->width * s->height * s->bytes && (found < 0 || s->addr > x->fb[found].addr))
            found = (int)i;
    }
    if (found < 0 || ((a - x->fb[found].addr) % bytes)) return;
    x->fbLoad.slot = found;
    x->fbLoad.slotAddr = x->fb[found].addr;
    x->fbLoad.slotUse = x->fb[found].lastUse;
    x->fbLoad.block = block;
    x->fbLoad.tmemOff = lt->offset;
    x->fbLoad.stride = lt->stride;
    if (block)
    {
        x->fbLoad.startPix = (a - x->fb[found].addr) / bytes + tl * st->texWidth + sl;
        x->fbLoad.texels = (sh - sl + 1) & 0xFFF;
        x->fbLoad.dxt = th;
    }
    else
    {
        x->fbLoad.startPix = (a - x->fb[found].addr) / bytes;
        x->fbLoad.sl = sl >> 2;
        x->fbLoad.tl = tl >> 2;
        x->fbLoad.cols = ((sh >> 2) - (sl >> 2) + 1) & 0xFFF;
        x->fbLoad.rows = (th >> 2) - (tl >> 2) + 1;
        x->fbLoad.dxt = 0;
    }
    x->fbLoad.dataGen = x->tmemDataGen;
    x->fbLoad.valid = 1;
}

// Whether a rectangle on `tile` shows texels of the last fb_load, mapped
// straight onto the source image (no flip, no shift, no palette, no wrap,
// one image row per tile row). If so, binds that image for bind_texture
// and gives map[0..1] = the source pixel of tile texel (0, 0), map[2..3] =
// texture units per source pixel.
static int fb_rect_source(Xenos *x, const H64RdpTile *t, int flip, float s, float tc, float dsdx, float dtdy, float spanX,
                          float spanY, float *map)
{
    const H64RdpState *st = x->st;
    const FbSlot *fs;
    float s0, s1, t0, t1;
    s32 rel, rb, row, xb, yb, width;
    int single, multi;
    if (!x->fbLoad.valid || x->fbLoad.dataGen != x->tmemDataGen || flip || dsdx <= 0.0f || dtdy < 0.0f) return 0;
    fs = &x->fb[x->fbLoad.slot];
    if (!fs->valid || !fs->tex || fs->addr != x->fbLoad.slotAddr || fs->lastUse != x->fbLoad.slotUse ||
        x->fbLoad.slot == x->curSlot)
        return 0;
    if (t->fmt != 0 || t->size != (fs->bytes == 2 ? 2 : 3) || (st->rasterFlags & RS_TLUT) || t->shiftS || t->shiftT) return 0;
    width = (s32)fs->width;
    s0 = s / 32.0f - t->slo / 4.0f;
    t0 = tc / 32.0f - t->tlo / 4.0f;
    s1 = s0 + spanX * dsdx;
    t1 = t0 + spanY * dtdy;
    if (s0 < 0.0f || t0 < 0.0f) return 0;
    if (t->maskS && s1 > (float)(1 << t->maskS)) return 0;
    if (t->maskT && t1 > (float)(1 << t->maskT)) return 0;
    row = (s32)floorf(t0);
    single = (s32)floorf(t1 - 0.001f) == row;   // one tile row
    rel = (s32)t->offset - (s32)x->fbLoad.tmemOff;
    if (rel < 0 || (rel & 1)) return 0;
    rb = single ? row : 0;
    if (x->fbLoad.block)
    {
        // Linear texels from startPix. Odd tile rows are read with swapped
        // words: only right when the load swapped them too (dxt).
        s32 p;
        multi = !single;
        if ((multi || (row & 1)) && !x->fbLoad.dxt) return 0;
        if (multi && t->stride != (u32)width * 2) return 0;
        p = rel / 2 + rb * (s32)t->stride / 2;
        if (p + (s32)ceilf(s1) > (s32)x->fbLoad.texels + (multi ? (s32)(t1 + 1.0f) * width : 0)) return 0;
        p += (s32)x->fbLoad.startPix;
        xb = p % width;
        yb = p / width;
    }
    else
    {
        // Lines of `cols` texels, `stride` bytes apart in TMEM, from (sl, tl).
        s32 r, c, b = rel + rb * (s32)t->stride, ls = (s32)x->fbLoad.stride;
        if (!ls) return 0;
        if (!single && t->stride != (u32)ls) return 0;
        r = b / ls;
        c = (b % ls) / 2;
        if (((r ^ rb) & 1) || c + (s32)ceilf(s1) > (s32)x->fbLoad.cols || r + (single ? 1 : (s32)ceilf(t1)) > (s32)x->fbLoad.rows)
            return 0;
        xb = (s32)(x->fbLoad.startPix % (u32)width) + (s32)x->fbLoad.sl + c;
        yb = (s32)(x->fbLoad.startPix / (u32)width) + (s32)x->fbLoad.tl + r;
    }
    if (xb + s1 > (float)width + 0.001f) return 0;   // a row of the tile must stay on one image row
    map[0] = (float)xb;
    map[1] = (float)(yb - rb);
    map[2] = x->uMax / (float)width;
    map[3] = x->vMax / (float)(fs->height ? fs->height : 240);
    x->fbTex = fs->tex;
    x->fbTexels[0] = (float)width / x->uMax;
    x->fbTexels[1] = (float)(fs->height ? fs->height : 240) / x->vMax;
    return 1;
}

// The LOAD_TILE just made, when it reads an RDRAM image of 8-bit texels (ram_rect_source).
static void ram_load(Xenos *x, const u32 *w)
{
    const H64RdpState *st = x->st;
    const H64RdpTile *lt = &st->tiles[(w[1] >> 24) & 7];
    u32 sl = ((w[0] >> 12) & 0xFFF) >> 2, tl = (w[0] & 0xFFF) >> 2, sh = ((w[1] >> 12) & 0xFFF) >> 2, th = (w[1] & 0xFFF) >> 2;
    if (st->texSize != 1 || !st->texWidth || sh < sl || th < tl || x->debug == 5 || x->sys->options.gfxNoLoadCopy) return;
    x->ramLoad.addr = st->texAddr & 0xFFFFFF;
    x->ramLoad.width = st->texWidth;
    x->ramLoad.sl = sl;
    x->ramLoad.tl = tl;
    x->ramLoad.cols = sh - sl + 1;
    x->ramLoad.rows = th - tl + 1;
    x->ramLoad.tmemOff = lt->offset;
    x->ramLoad.stride = lt->stride;
    x->ramLoad.dataGen = x->tmemDataGen;
    x->ramLoad.valid = 1;
}

// As fb_rect_source for the last ram_load: a CI8 rectangle (RGBA16 palette) showing only
// texels of that load, mapped straight onto the image (no flip, shift or wrap), samples
// the band of image rows the load read, at the image's whole width, from a texture kept
// in the texture cache by those rows' bytes and the palette. A background drawn in strips
// whose first column moves as it scrolls sideways (Yoshi's Story: ~40 CI8 strips of 322x6
// a frame from one 336-wide image) then finds its strips again instead of decoding them.
static int ram_rect_source(Xenos *x, const H64RdpTile *t, int flip, float s, float tc, float dsdx, float dtdy, float spanX,
                           float spanY, float *map)
{
    const H64RdpState *st = x->st;
    const u8 *mem = st->loadRam ? st->loadRam : x->sys->rdram;
    float s0, s1, t0, t1;
    s32 rel, rb, row, b, ls, r, c, xb, yb;
    u32 y, k, pal[256], width = x->ramLoad.width, rows = x->ramLoad.rows, pitch, offset, kk[4];
    u64 key;
    int single;
    const u8 *band;
    std::map<u64, TexEntry>::iterator it;
    if (!x->ramLoad.valid || x->ramLoad.dataGen != x->tmemDataGen || flip || dsdx <= 0.0f || dtdy < 0.0f) return 0;
    if (t->fmt != 2 || t->size != 1 || !(st->rasterFlags & RS_TLUT) || (st->rasterFlags & RS_TLUT_TYPE) || t->shiftS || t->shiftT) return 0;
    s0 = s / 32.0f - t->slo / 4.0f;
    t0 = tc / 32.0f - t->tlo / 4.0f;
    s1 = s0 + spanX * dsdx;
    t1 = t0 + spanY * dtdy;
    if (s0 < 0.0f || t0 < 0.0f) return 0;
    if (t->maskS && s1 > (float)(1 << t->maskS)) return 0;
    if (t->maskT && t1 > (float)(1 << t->maskT)) return 0;
    row = (s32)floorf(t0);
    single = (s32)floorf(t1 - 0.001f) == row;
    rel = (s32)t->offset - (s32)x->ramLoad.tmemOff;
    ls = (s32)x->ramLoad.stride;
    if (rel < 0 || !ls || (!single && t->stride != (u32)ls)) return 0;
    rb = single ? row : 0;
    b = rel + rb * (s32)t->stride;
    r = b / ls;   // the load's row at tile row rb
    c = b % ls;   // and its column (8-bit texels: a byte each)
    if (((r ^ rb) & 1) || c + (s32)ceilf(s1) > (s32)x->ramLoad.cols || r + (single ? 1 : (s32)ceilf(t1)) > (s32)rows) return 0;
    xb = (s32)x->ramLoad.sl + c;   // the image column of tile column 0
    yb = r - rb;                   // the band row of tile row 0
    if (xb + s1 > (float)width + 0.001f) return 0;
    if (x->ramLoad.addr + (x->ramLoad.tl + rows) * width > H64_RDRAM_SIZE || width > 1024 || rows > 256) return 0;
    if (!h64_rdp_ci_palette(st, t, 0, pal)) return 0;
    band = mem + x->ramLoad.addr + x->ramLoad.tl * width;
    kk[0] = 0x52414D42u;   // "RAMB": apart from the TMEM keys
    kk[1] = width;
    kk[2] = rows;
    kk[3] = 0;
    key = mem_hash(0xCBF29CE484222325ull, (const u8 *)kk, sizeof(kk));
    key = mem_hash(key, band, rows * width);
    key = mem_hash(key, (const u8 *)pal, sizeof(pal));
    it = x->textures.find(key);
    if (it == x->textures.end() || !it->second.tex)
    {
        // Decoded once: the band at the whole image width, through the palette.
        TexEntry e;
        IDirect3DTexture9 *t9;
        u8 *dst;
        pitch = (width * 4 + 255) & ~255u;
        if (x->decodeBuf.size() < width * rows) x->decodeBuf.resize(width * rows);
        for (y = 0; y < rows; y++)
            for (k = 0; k < width; k++) x->decodeBuf[y * width + k] = pal[band[y * width + k]];
        if (!arena_alloc(x, pitch * rows, &offset)) return 0;
        t9 = new D3DTexture;
        dst = x->arena + offset;
        XGSetTextureHeader(width, rows, 1, 0, D3DFMT_LIN_A8R8G8B8, (D3DPOOL)0, 0, XGHEADER_CONTIGUOUS_MIP_OFFSET, pitch, t9, NULL, NULL);
        XGOffsetResourceAddress(t9, dst);
        for (y = 0; y < rows; y++) memcpy(dst + y * pitch, &x->decodeBuf[y * width], width * 4);
        __sync();
        memset(&e, 0, sizeof(e));
        e.tex = t9;
        e.w = width;
        e.h = rows;
        e.chunk = (int)(offset / ARENA_CHUNK);
        x->arenaKeys[e.chunk].push_back(key);
        x->arenaHeaders[e.chunk].push_back(t9);
        x->textures[key] = e;
        x->stats.textureUploads++;
        x->stats.texelsDecoded += width * rows;
        it = x->textures.find(key);
    }
    if (it->second.chunk >= 0) x->arenaUse[it->second.chunk] = x->presentCount;
    map[0] = (float)xb;
    map[1] = (float)yb;
    map[2] = 1.0f / (float)width;
    map[3] = 1.0f / (float)rows;
    x->fbTex = it->second.tex;
    x->fbTexels[0] = (float)width;
    x->fbTexels[1] = (float)rows;
    return 1;
}

// Profile gfxRdramCopy: a copy-mode rectangle drawing 16-bit texels 1:1 into
// a 16-bit image moves memory, as the RDP does: from the texture image
// (SETTIMG; the load used the same coordinates) to the colour image, in the
// job's snapshot (deferred rendering) or RDRAM. Resident Evil 2 copies its
// background and its depth this way through 512-pixel images and then draws
// in a 328-pixel frame at the same address (select_framebuffer). 0: not such
// a rectangle.
static int rdram_copy_rect(Xenos *x, const u32 *w)
{
    const H64RdpState *st = x->st;
    const H64RdpTile *t = &st->tiles[(w[1] >> 24) & 7];
    u32 ulx = ((w[1] >> 12) & 0xFFF) >> 2, uly = (w[1] & 0xFFF) >> 2, lrx = ((w[0] >> 12) & 0xFFF) >> 2, lry = (w[0] & 0xFFF) >> 2;
    s32 s0 = (s16)(w[2] >> 16) >> 5, t0 = (s16)w[2] >> 5;
    u32 src = st->texAddr & 0xFFFFFF, dst = st->colorAddr & 0xFFFFFF, tw = st->texWidth, cw = st->colorWidth, xx, yy, lo, hi;
    u8 *mem = st->loadRam ? (u8 *)st->loadRam : x->sys->rdram;
    if (!x->sys->options.gfxRdramCopy || !(st->rasterFlags & RS_COPY)) return 0;
    if (!x->ramShadow)
    {
        x->ramShadow = (u8 *)malloc(H64_RDRAM_SIZE);
        if (!x->ramShadow) return 0;
        memset(x->ramShadow, 0, H64_RDRAM_SIZE);
    }
    if ((u16)(w[3] >> 16) != 0x1000 || (u16)w[3] != 0x0400) return 0;   // 1:1 only
    if (st->texSize != 2 || t->size != 2 || (st->colorFmt != FB_RGBA5551 && st->colorFmt != FB_IA88)) return 0;
    if (lrx < ulx || lry < uly || s0 < 0 || t0 < 0) return 0;
    flush_batch(x);
    lo = dst + (uly * cw + ulx) * 2;
    hi = dst + (lry * cw + lrx) * 2 + 2;
    for (yy = uly; yy <= lry; yy++)
        for (xx = ulx; xx <= lrx; xx++)
        {
            u32 sa = src + (((u32)t0 + yy - uly) * tw + (u32)s0 + xx - ulx) * 2, da = dst + (yy * cw + xx) * 2;
            if (sa + 2 > H64_RDRAM_SIZE || da + 2 > H64_RDRAM_SIZE) continue;
            mem[da] = x->ramShadow[da] = mem[sa];
            mem[da + 1] = x->ramShadow[da + 1] = mem[sa + 1];
        }
    if (!st->loadRam)
    {
        if (x->deferNotify)
        {
            if (x->pendingHi <= x->pendingLo) { x->pendingLo = lo; x->pendingHi = hi; }
            else { if (lo < x->pendingLo) x->pendingLo = lo; if (hi > x->pendingHi) x->pendingHi = hi; }
        }
        else
            h64_jit_notify_write(x->sys, lo, hi - lo);
    }
    if (x->ramCopyHi <= x->ramCopyLo) { x->ramCopyLo = lo; x->ramCopyHi = hi; }
    else { if (lo < x->ramCopyLo) x->ramCopyLo = lo; if (hi > x->ramCopyHi) x->ramCopyHi = hi; }
    x->ramCopyGen = st->loadRamGen;
    // The depth image was written in memory: what EDRAM holds is stale (its
    // contents are not uploaded: cleared at the next draw with depth).
    if (lo < x->edramDepthAddr + 0x40000 && hi > x->edramDepthAddr) x->edramDepthAddr = 0xFFFFFFFFu;
    return 1;
}

static void tex_rect(Xenos *x, const u32 *w, int flip)
{
    int fullWidth = 0;   // set below: a rectangle across the whole image (a background) stays full width
    const H64RdpState *st = x->st;
    int copy = (st->rasterFlags & RS_COPY) != 0;
    u32 tile = (w[1] >> 24) & 7;
    const H64RdpTile *t0 = &st->tiles[tile], *t1 = &st->tiles[(tile + 1) & 7];
    float xh = ((w[0] >> 12) & 0xFFF) / 4.0f, yh = (w[0] & 0xFFF) / 4.0f;
    float xl = ((w[1] >> 12) & 0xFFF) / 4.0f, yl = (w[1] & 0xFFF) / 4.0f;
    float s = (float)(s16)(w[2] >> 16), t = (float)(s16)w[2];
    float dsdx = (float)(s16)(w[3] >> 16) / 1024.0f, dtdy = (float)(s16)w[3] / 1024.0f;
    if (colour_is_depth(x)) return;
    float z = st->usePrimDepth ? (float)(st->primDepth >> 16) / 32767.0f : 0.0f;
    TexBinding tb0, tb1;
    XVtx q[4];
    int i, fbSrc;
    float fbMap[4];
    if (copy)
    {
        dsdx /= 4.0f;
        xh += 1.0f;
        yh += 1.0f;
    }
    else
    {
        // 1/2-cycle: every line and column the rectangle touches is drawn
        // (partial coverage still writes the pixel). GoldenEye draws its gun
        // barrel and blood screen as one-line rectangles 0.75 high: at 3x
        // they covered 2 rows of 3 (horizontal stripes).
        xh = ceilf(xh);
        yh = ceilf(yh);
    }
    if (xh <= xl || yh <= yl) return;
    select_framebuffer(x);
    if (x->curSlot >= 0) x->fb[x->curSlot].fillOnly = 0;
    x->win.active = 0;
    fbSrc = fb_rect_source(x, t0, flip, s, t, dsdx, dtdy, xh - xl, yh - yl, fbMap);
    if (!fbSrc && !x->staleCount) fbSrc = ram_rect_source(x, t0, flip, s, t, dsdx, dtdy, xh - xl, yh - yl, fbMap);
    if (!fbSrc && x->staleCount && (tile_reads_stale(x, tile) || tile_reads_stale(x, tile + 1)))
    {
        // Texels decoded from TMEM: the copy backs put off happen now, and
        // the target (unbound by them) is bound again.
        resolve_loads(x);
        select_framebuffer(x);
    }
    if (!fbSrc && !t0->shiftS && !t0->shiftT)
    {
        // The texels sampled, tile-relative, with a texel of margin (bilinear).
        float spanS = flip ? yh - yl : xh - xl, spanT = flip ? xh - xl : yh - yl;
        float sa = s / 32.0f - 0.5f * dsdx, sb = s / 32.0f + (spanS - 0.5f) * dsdx;
        float ta = t / 32.0f - 0.5f * dtdy, tb = t / 32.0f + (spanT - 0.5f) * dtdy;
        if (sa > sb) { float k = sa; sa = sb; sb = k; }
        if (ta > tb) { float k = ta; ta = tb; tb = k; }
        x->win.s0 = (s32)floorf(sa - t0->slo / 4.0f) - 1;
        x->win.s1 = (s32)floorf(sb - t0->slo / 4.0f) + 1;
        x->win.t0 = (s32)floorf(ta - t0->tlo / 4.0f) - 1;
        x->win.t1 = (s32)floorf(tb - t0->tlo / 4.0f) + 1;
        x->win.tile = tile;
        x->win.active = 1;
    }
    if (copy)
    {
        float c[4];
        float fbw = (float)(st->colorWidth ? st->colorWidth : 320), fbh = (float)fb_height(x, st->colorWidth);
        x->dev->SetPixelShader(x->psCopy);
        bind_texture(x, 0, tile, &tb0);
        tb1 = tb0;
        c[0] = 2.0f / fbw; c[1] = -2.0f / fbh; c[2] = 0; c[3] = 0;
        x->dev->SetVertexShaderConstantF(0, c, 1);
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        x->dev->SetRenderState(D3DRS_ZENABLE, FALSE);
        x->dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        if (st->rasterFlags & RS_ALPHA_TEST)
        {
            x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
            x->dev->SetRenderState(D3DRS_ALPHAFUNC, tb0.hires ? D3DCMP_GREATEREQUAL : D3DCMP_GREATER);
            x->dev->SetRenderState(D3DRS_ALPHAREF, tb0.hires ? HD_ALPHA_REF : 0);   // an HD texture: see set_alpha_test
        }
        else
            x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        set_scissor(x, x->rtW / fbw, x->rtH / fbh);
    }
    else
    {
        // Profile gfxRectPoint: a rectangle drawn 1:1 samples whole texels on
        // the N64, so its filter never blends; point sampled here (The New
        // Tetris: magenta transparent texels filtered into sprite edges).
        int filter = x->texFilter;
        if (x->sys->options.gfxRectPoint && !fbSrc && (dsdx == 1.0f || dsdx == -1.0f) && (dtdy == 1.0f || dtdy == -1.0f))
            x->texFilter = 2;
        setup_combined(x, 1, &tb0, &tb1, tile, 0);
        x->texFilter = filter;
        if ((st->rasterFlags & RS_SAMPLE_QUAD) && !flip && !t0->shiftS && !t0->shiftT)
        {
            // Bilinear rectangles that stay inside their tile (MK64's title is
            // 2-line strips of a 320x240 picture, wrapped on a 2-line mask):
            // the N64 samples at whole texels there, so wrapping never shows;
            // at a higher resolution it would blend in the strip's other line.
            float s0 = s / 32.0f, t0v = t / 32.0f;
            float s1 = s0 + (xh - xl - 1.0f) * dsdx, t1v = t0v + (yh - yl - 1.0f) * dtdy;
            if (s0 >= t0->slo / 4.0f && s1 <= t0->shi / 4.0f && dsdx > 0)
                x->dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
            if (t0v >= t0->tlo / 4.0f && t1v <= t0->thi / 4.0f && dtdy > 0)
                x->dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        }
    }
    fullWidth = ws_wide(xh - xl, (float)(st->colorWidth ? st->colorWidth : 320));
    for (i = 0; i < 4; i++)
    {
        // Texture coordinates half a pixel back: the N64 samples a pixel at its
        // top-left corner, the GPU at the centre of each (smaller) pixel, so the
        // middle of each N64 pixel gets exactly the N64's texel.
        float px = (i & 1) ? xh : xl, py = (i & 2) ? yh : yl;
        float ds = (px - xl - 0.5f) * dsdx, dt = (py - yl - 0.5f) * dtdy;
        float ss, tt;
        if (flip) { ss = s + (py - yl - 0.5f) * dsdx * 32.0f; tt = t + (px - xl - 0.5f) * dtdy * 32.0f; }
        else { ss = s + ds * 32.0f; tt = t + dt * 32.0f; }
        q[i].x = fullWidth ? px : ws_x(x, px, (float)(st->colorWidth ? st->colorWidth : 320));
        q[i].y = py;
        q[i].z = z;
        q[i].w = 1.0f;
        q[i].col[0] = q[i].col[1] = q[i].col[2] = q[i].col[3] = 0.0f;
        q[i].u0 = tex_coord(ss, t0->shiftS, (s32)t0->slo + 4 * tb0.ox, tb0.w);
        q[i].v0 = tex_coord(tt, t0->shiftT, (s32)t0->tlo + 4 * tb0.oy, tb0.h);
        q[i].u1 = tex_coord(ss, t1->shiftS, t1->slo, tb1.w);
        q[i].v1 = tex_coord(tt, t1->shiftT, t1->tlo, tb1.h);
        if (fbSrc)
        {
            // Tile texel -> pixel of the source image -> its texture.
            q[i].u0 = (fbMap[0] + ss / 32.0f - t0->slo / 4.0f) * fbMap[2];
            q[i].v0 = (fbMap[1] + tt / 32.0f - t0->tlo / 4.0f) * fbMap[3];
        }
    }
    if (x->debug == 17 && x->debugLines < 120)
    {
        x->debugLines++;
        H64_INFO("[xtex] rect %.0f,%.0f-%.0f,%.0f tile %u fbSrc %d copy %d uv %.3f,%.3f-%.3f,%.3f tex %ux%u+%d,%d z %.3f image %06X", xl, yl, xh, yh,
                 tile, fbSrc, copy, q[0].u0, q[0].v0, q[3].u0, q[3].v0, tb0.w, tb0.h, tb0.ox, tb0.oy, z, st->colorAddr & 0xFFFFFF);
    }
    x->win.active = 0;
    x->fbTex = NULL;
    x->dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(XVtx));
    x->stats.rects++;
    x->stats.draws++;
    if (fbSrc) x->stats.fbTexRects++;
}

// A raw RDP triangle (LLE graphics): drawn from its rebuilt vertices.
static void raw_triangle(Xenos *x, const u32 *w, u32 op)
{
    H64RenderVertex v[12];
    u32 n = h64_rdp_decode_polygon(w, (x->st->rasterFlags & RS_PERSPECTIVE) != 0, v), i;
    for (i = 0; i < n; i++)
        xenos_triangle(x, &v[3 * i], &v[3 * i + 1], &v[3 * i + 2], op & 7, (w[0] >> 16) & 7, ((w[0] >> 19) & 7) + 1);
}

// A save state was loaded: the frames and the N64 target describe the old
// RDRAM. Textures stay (their keys hash the texels they were made from).
static void xenos_reset(void *user)
{
    Xenos *x = (Xenos *)user;
    u32 i;
    x->batchN = 0;
    for (i = 0; i < FB_SLOTS; i++)
    {
        x->fb[i].valid = 0;
        x->fb[i].gpuDirty = 0;   // never copy the old frame back over the loaded RDRAM
    }
    x->curSlot = -1;
    x->edramOwner = -1;
    x->edramDepthAddr = 0xFFFFFFFFu;
    x->shownSlot = -1;
    x->targetBound = 0;
    x->tmemGen++;
    x->fbLoad.valid = 0;
    x->loadLog.clear();
    memset(x->staleTmem, 0, sizeof(x->staleTmem));
    x->staleCount = 0;
    x->stateDirty = 1;
}

static void xenos_rdp(void *user, const u64 *words, u32 count)
{
    Xenos *x = (Xenos *)user;
    u32 w[44], i, op;
    u64 t0, tStart = h64_prof_now(x->sys);
    for (i = 0; i < count && i < 22; i++)
    {
        w[i * 2] = (u32)(words[i] >> 32);
        w[i * 2 + 1] = (u32)words[i];
    }
    op = (w[0] >> 24) & 0x3F;
    // A command that changes nothing (the same tile, image, colour, combiner, or the palette
    // TMEM holds again, not from an image the GPU drew): the batch and the memos stay.
    if ((op == 0x3C && words[0] == x->combineRaw) ||
        (((op >= 0x32 && op <= 0x3D && op != 0x33 && op != 0x34 && op != 0x36 && op != 0x3C) ||
          (op == 0x30 && !x->staleCount && find_texture_slot(x) < 0)) && h64_rdp_command_noop(x->sys, words)))
    {
        x->stats.tRdp += h64_prof_now(x->sys) - tStart;
        return;
    }
    if (op != 0x26 && op != 0x27 && op != 0x28 && op != 0x29 && op != 0x00)
    {
        flush_batch(x);
        x->stateDirty = 1;
        // TMEM, tiles or the TLUT mode change: the tile memos are stale.
        if (op == 0x30 || op == 0x32 || op == 0x33 || op == 0x34 || op == 0x35 || op == 0x2F || op == 0x2C) x->tmemGen++;
    }
    if (op == 0x3C) x->combineRaw = words[0];
    // Loads from a colour image the GPU drew: copied back first (palettes
    // too: Paper Mario draws its characters' shaded palette into a 16x1 image
    // and loads it with LOAD_TLUT; they were black silhouettes at night),
    // unless only rectangles sampling the image itself may use them (logged
    // instead, see loadLog).
    if (op == 0x30 || op == 0x33 || op == 0x34)
    {
        int slot = find_texture_slot(x);
        if (slot >= 0 && load_cpu_written(x, w, op)) slot = -1;
        // Profile: only full-width images are copied back (Mario Golf keeps
        // its course picture in one; its narrow strips garbled the HUD).
        if (slot >= 0 && x->sys->options.gfxCopyBackFull && x->fb[slot].width < 320) slot = -1;
        // Profile: only loads as wide as the image read its picture (Vigilante
        // 8 keeps fonts and palettes in memory once drawn into).
        if (slot >= 0 && x->sys->options.gfxCopyBackSameWidth && x->st->texWidth != x->fb[slot].width) slot = -1;
        // Profile: what is drawn into the depth image is left out (colour_is_depth): its
        // textures need no copy back.
        if (slot >= 0 && x->sys->options.gfxDepthDrawDrop && colour_is_depth(x)) slot = -1;
        // Profile: an image the GPU only filled is read as the CPU left it in RDRAM.
        if (slot >= 0 && x->sys->options.gfxFillOnlyRam && x->fb[slot].fillOnly) slot = -1;
        x->tmemDataGen++;
        x->fbLoad.valid = 0;
        if (op != 0x30) fb_load(x, w, op == 0x33);
        x->ramLoad.valid = 0;
        if (op == 0x34 && slot < 0 && !x->fbLoad.valid) ram_load(x, w);
        u32 lo, n;
        load_range(x->st, w, op, &lo, &n);
        if (!x->loadLog.empty() && (x->st->loadRam != x->logRam || x->st->loadRamGen != x->logGen))
        {
            x->loadLog.clear();   // another task's
            memset(x->staleTmem, 0, sizeof(x->staleTmem));
            x->staleCount = 0;
        }
        if (slot >= 0 && x->fb[slot].gpuDirty && op != 0x30 && x->fbLoad.valid && x->fbLoad.slot == slot && !no_copy_back(x) &&
            x->loadLog.size() < 64)
        {
            log_load(x, w, op, slot);
            stale_mark(x, lo, n, 1);
        }
        else
        {
            if (x->loadLog.size() >= 64) resolve_loads(x);
            if (x->debug == 9 && slot >= 0 && x->fb[slot].gpuDirty && x->debugLines < 40 && x->presentCount >= x->debugFrom)
            {
                // xenosdebug=9: why a load copies a GPU image back (three presents).
                const FbSlot *fs = &x->fb[slot];
                H64_INFO("[xenos] copy back for load %02X: image %06X width %u size %u fmt %u | slot %d addr %06X %ux%u bytes %u valid %d | "
                         "fbLoad valid %d slot %d", op, x->st->texAddr, x->st->texWidth, x->st->texSize, x->st->texFmt, slot, fs->addr,
                         fs->width, fs->height, fs->bytes, fs->valid, x->fbLoad.valid, x->fbLoad.slot);
                x->debugLines++;
            }
            if (slot >= 0) copy_back_for_load(x, slot, w, op);
            if (!x->loadLog.empty())
            {
                log_load(x, w, op, -1);
                stale_mark(x, lo, n, 0);
                if (!x->staleCount) x->loadLog.clear();   // every stale word written again: nothing to replay
            }
        }
    }
    int tiny = x->sys->options.gfxSoftTiny && x->st->scissorXhi > x->st->scissorXlo && x->st->scissorXhi - x->st->scissorXlo <= 16 * 4 &&
               x->st->scissorYhi > x->st->scissorYlo && x->st->scissorYhi - x->st->scissorYlo <= 16 * 4;
    if (((x->sys->options.gfxSoft8bit && x->st->colorFmt == FB_I8) || tiny || soft_small(x)) &&
        (op == 0x24 || op == 0x25 || op == 0x36 || (op >= 0x08 && op <= 0x0F)))
    {
        // (Profile gfxSoftTiny: the same for drawing within a scissor of at
        // most 16x16 pixels: Paper Mario draws each shaded palette as a 16x1
        // rectangle into its scratch image, then loads it as a TLUT. Profile
        // gfxSoftSmall: for 16-bit images narrower than 320, which Pokemon
        // Stadium's CPU reads - its portraits and menu pictures.)
        // Profile gfxSoft8bit: drawing into an 8-bit colour image is done by
        // the software RDP, in the job's snapshot (where this job's loads
        // read) and in RDRAM (later jobs); the GPU never holds the image, so
        // loads of it copy nothing back. Yoshi's Story redraws its scenery
        // tiles so each frame while Yoshi moves.
        H64RdpState *st = x->sys->rdpState;
        u32 lo = st->colorAddr & 0xFFFFFF, hi = lo + (st->colorWidth ? st->colorWidth : 320) * (tiny ? (st->scissorYhi >> 2) + 1 : 240) *
                                               (st->colorFmt == FB_RGBA8888 ? 4 : st->colorFmt >= FB_RGBA5551 ? 2 : 1);
        t0 = h64_prof_now(x->sys);
        st->softDraw = 1;
        st->drawRam = (u8 *)st->loadRam;
        st->drawRam2 = st->loadRam ? x->sys->rdram : NULL;
        h64_rdp_command(x->sys, words, count);
        st->softDraw = 0;
        st->drawRam = st->drawRam2 = NULL;
        if (hi > H64_RDRAM_SIZE) hi = H64_RDRAM_SIZE;
        if (x->deferNotify)
        {
            if (x->pendingHi <= x->pendingLo) { x->pendingLo = lo; x->pendingHi = hi; }
            else { if (lo < x->pendingLo) x->pendingLo = lo; if (hi > x->pendingHi) x->pendingHi = hi; }
        }
        else
            h64_jit_notify_write(x->sys, lo, hi - lo);
        x->stats.tState += h64_prof_now(x->sys) - t0;
        x->stats.tRdp += h64_prof_now(x->sys) - tStart;
        return;
    }
    // State and TMEM: the software RDP (state only).
    t0 = h64_prof_now(x->sys);
    h64_rdp_command(x->sys, words, count);
    x->stats.tState += h64_prof_now(x->sys) - t0;
    if (op == 0x30 || op == 0x33 || op == 0x34) x->stats.tLoads += h64_prof_now(x->sys) - t0;
    switch (op)
    {
    case 0x24: if (!rdram_copy_rect(x, w)) tex_rect(x, w, 0); break;
    case 0x25: tex_rect(x, w, 1); break;
    case 0x36:
        if (x->st->rasterFlags & RS_FILL) fill_rect(x, w);
        else
        {
            // A combined rectangle: drawn as an untextured rect.
            u32 r[4];
            r[0] = w[0]; r[1] = w[1]; r[2] = 0; r[3] = 0;
            tex_rect(x, r, 0);
        }
        break;
    case 0x29:
        if (x->sys->options.gfxFrameToRdram && x->curSlot >= 0) frame_to_rdram(x, x->curSlot);
        break;
    default:
        if (op >= 0x08 && op <= 0x0F) raw_triangle(x, w, op);
        break;
    }
    x->stats.tRdp += h64_prof_now(x->sys) - tStart;
}

// ---------------------------------------------------------------- presentation
// Decodes an RDRAM colour image into one of the two CPU frame textures.
static IDirect3DTexture9 *upload_rdram(Xenos *x, u32 origin, u32 width, int bpp32)
{
    return upload_mem(x, x->sys->rdram, origin, width, bpp32);
}

// An image in `ram` (RDRAM or a job's snapshot) as a texture.
static IDirect3DTexture9 *upload_mem(Xenos *x, const u8 *ram, u32 origin, u32 width, int bpp32)
{
    IDirect3DTexture9 *tex = x->cpuFb[x->cpuFbNext];
    D3DLOCKED_RECT lr;
    u32 h = fb_height(x, width), y, xx;
    x->cpuFbNext ^= 1;
    if (!tex || width == 0 || width > RT_WIDTH) return NULL;
    tex->BlockUntilNotBusy();
    if (FAILED(tex->LockRect(0, &lr, NULL, 0))) return NULL;
    for (y = 0; y < h && y < RT_HEIGHT; y++)
    {
        u32 *row = (u32 *)((u8 *)lr.pBits + y * lr.Pitch);
        for (xx = 0; xx < width; xx++)
        {
            u32 a = origin + (y * width + xx) * (bpp32 ? 4 : 2), c;
            if (a + 4 > H64_RDRAM_SIZE) { row[xx] = 0; continue; }
            if (bpp32)
            {
                c = h64_load_be32(ram + a);
                row[xx] = 0xFF000000u | (c >> 8);
            }
            else
            {
                u32 p = h64_load_be16(ram + a), R = (p >> 11) & 31, G = (p >> 6) & 31, B = (p >> 1) & 31;
                row[xx] = 0xFF000000u | ((R << 3 | R >> 2) << 16) | ((G << 3 | G >> 2) << 8) | (B << 3 | B >> 2);
            }
        }
    }
    tex->UnlockRect(0);
    return tex;
}

// Profile gfxCpuSprites: the pixels of the 16-bit frame on screen that the
// CPU changed in RDRAM since its graphics task was parsed (H64System.cpuSprite),
// drawn over the GPU's picture with the N64's pixel size. Dr. Mario draws its
// thrown capsules into the frame with the CPU once the RDP is done: the GPU's
// picture never had them (the capsule vanished from Mario's hand and appeared
// in the bottle).
static void cpu_sprite_overlay(Xenos *x, const u32 *vi, u32 origin, u32 width)
{
    const H64CpuSprite *c = 0;
    const u8 *ram = x->sys->rdram;
    IDirect3DTexture9 *tex;
    D3DLOCKED_RECT lr;
    DisplayQuad q;
    ViGeom g;
    u32 k, y, xx, h, rowBytes = width * 2, first = 0xFFFFFFFFu;
    for (k = 0; k < 4; k++)
    {
        const H64CpuSprite *s = &x->sys->cpuSprite[k];
        if (s->bytes && s->data && origin >= s->addr && origin < s->addr + s->bytes) c = s;
    }
    if (!c || !width || width > 640) return;
    h = (c->addr + c->bytes - origin) / rowBytes;
    if (h > 480) h = 480;
    for (y = 0; y < h && first == 0xFFFFFFFFu; y++)
        if (memcmp(ram + origin + y * rowBytes, c->data + (origin - c->addr) + y * rowBytes, rowBytes)) first = y;
    if (first == 0xFFFFFFFFu) return;   // the CPU drew nothing: the usual case
    tex = x->cpuFb[x->cpuFbNext];
    x->cpuFbNext ^= 1;
    if (!tex) return;
    tex->BlockUntilNotBusy();
    if (FAILED(tex->LockRect(0, &lr, NULL, 0))) return;
    for (y = 0; y < h; y++)
    {
        u32 *row = (u32 *)((u8 *)lr.pBits + y * lr.Pitch);
        const u8 *now = ram + origin + y * rowBytes, *was = c->data + (origin - c->addr) + y * rowBytes;
        if (y < first || !memcmp(now, was, rowBytes))
        {
            memset(row, 0, width * 4);
            continue;
        }
        for (xx = 0; xx < width; xx++)
        {
            u32 p = h64_load_be16(now + xx * 2), R, G, B;
            if (p == h64_load_be16(was + xx * 2)) { row[xx] = 0; continue; }
            R = (p >> 11) & 31; G = (p >> 6) & 31; B = (p >> 1) & 31;
            row[xx] = 0xFF000000u | ((R << 3 | R >> 2) << 16) | ((G << 3 | G >> 2) << 8) | (B << 3 | B >> 2);
        }
    }
    tex->UnlockRect(0);
    x->stats.cpuSprites++;
    // As show_rdram_frame places an RDRAM frame, blended, texel for texel.
    display_quad(x, vi_geometry(vi, &g) ? &g : NULL, 0.0f, 0.0f, 1.0f / RT_WIDTH, 1.0f / RT_HEIGHT, width, h, &q);
    {
        XVtx v[4];
        float cst[4];
        int i;
        cst[0] = 2.0f / q.bw; cst[1] = -2.0f / q.bh; cst[2] = 0; cst[3] = 0;
        for (i = 0; i < 4; i++)
        {
            v[i].x = q.px0 + ((i & 1) ? q.pw : 0.0f);
            v[i].y = q.py0 + ((i & 2) ? q.ph : 0.0f);
            v[i].z = 0;
            v[i].w = 1;
            v[i].col[0] = v[i].col[1] = v[i].col[2] = v[i].col[3] = 1.0f;
            v[i].u0 = (i & 1) ? q.u1 : q.u0;
            v[i].v0 = (i & 2) ? q.v1 : q.v0;
            v[i].u1 = v[i].v1 = 0;
        }
        x->dev->SetVertexShaderConstantF(0, cst, 1);
        x->dev->SetPixelShader(x->psCopy);
        x->dev->SetTexture(0, tex);
        x->dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        x->dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        x->dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        x->dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        x->dev->SetRenderState(D3DRS_ZENABLE, FALSE);
        x->dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        x->dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        x->dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        x->dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
        x->dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(XVtx));
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        x->dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        x->dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    }
}

static void show_rdram_frame(Xenos *x, const u32 *vi, u32 origin, u32 width, int bpp32)
{
    u32 h = fb_height(x, width);
    ViGeom g;
    IDirect3DTexture9 *tex = upload_rdram(x, origin, width, bpp32);
    if (!tex) return;
    // The upload starts at the origin: no offset.
    draw_display(x, tex, vi_geometry(vi, &g) ? &g : NULL, 0.0f, 0.0f, 1.0f / RT_WIDTH, 1.0f / RT_HEIGHT, width, h);
    x->shown = tex;
    x->shownTiled = 0;
    x->shownU = (float)width / RT_WIDTH;
    x->shownV = (float)h / RT_HEIGHT;
}

void h64_xenos_present(H64Renderer *r)
{
    h64_xenos_present_vi(r, X(r)->sys->vi.regs);
}

void h64_xenos_present_vi(H64Renderer *r, const u32 *vi)
{
    Xenos *x = X(r);
    flush_batch(x);
    x->stateDirty = 1;
    u32 origin = vi[1] & 0xFFFFFF, width = vi[2] & 0xFFF, type = vi[0] & 3, i;
    x->viGamma = (vi[0] & 8) != 0;
    int found = -1;
    if (x->curSlot >= 0 && x->targetBound) resolve_current(x);
    if (x->sys->rspPictureGen != x->rspPictureSeen)
    {
        // An HLE task wrote a picture into RDRAM (H64System.rspPictureGen): the
        // GPU frames there are dropped, as at a state load, and the VI shows
        // RDRAM. Pokemon Puzzle League's story movies play in the frames the
        // RDP drew the title screen into: that stayed on screen, with their voices.
        u32 lo = x->sys->rspPictureLo, hi = x->sys->rspPictureHi;
        x->rspPictureSeen = x->sys->rspPictureGen;
        for (i = 0; i < FB_SLOTS; i++)
        {
            FbSlot *s = &x->fb[i];
            u32 end = s->addr + (s->width ? s->width : 320) * (s->height ? s->height : 240) * (s->bytes ? s->bytes : 2);
            if (!s->tex || !s->valid || hi <= s->addr || lo >= end) continue;
            s->valid = 0;
            s->gpuDirty = 0;   // never copied back over the picture
            if (x->curSlot == (int)i) x->curSlot = -1;
        }
    }
    // The image holding the origin that starts closest to it (the most recently
    // drawn one at equal addresses): another image's guessed extent can cover
    // it too. DK64's stale 640x480 intro buffers span its 320x240 ones; the
    // first match showed a black frame every other game frame. Conker's
    // buffers are closer than a guessed 240 lines: the most recently drawn
    // one, which covered the other, gave the same black frames.
    // Only images of the VI's pixel size: Resident Evil 2's intro video, 32-bit
    // pixels the CPU writes, lies where a 16-bit logo frame was drawn earlier,
    // and the old frame (black) was shown instead of RDRAM.
    for (i = 0; i < FB_SLOTS; i++)
    {
        const FbSlot *s = &x->fb[i];
        if (s->valid && s->tex && s->bytes == (type == 3 ? 4u : 2u) && origin >= s->addr &&
            origin < s->addr + s->width * s->height * s->bytes &&
            (found < 0 || s->addr > x->fb[found].addr ||
             (s->addr == x->fb[found].addr && s->lastUse > x->fb[found].lastUse)))
            found = (int)i;
    }
    if (x->sys->options.gfxSlotByWidth && found >= 0 && x->fb[found].width != width)
    {
        // Profile gfxSlotByWidth: at the same address, the image as wide as the VI line.
        for (i = 0; i < FB_SLOTS; i++)
        {
            const FbSlot *s = &x->fb[i];
            if (s->valid && s->tex && s->addr == x->fb[found].addr && s->width == width) { found = (int)i; break; }
        }
    }
    if (x->sys->options.gfxKeepShown && found < 0 && x->shownSlot >= 0 && x->fb[x->shownSlot].valid && x->fb[x->shownSlot].tex)
    {
        // Profile gfxKeepShown: the VI went to an image no frame slot holds,
        // one the CPU fills by copying the frame on screen (Fighting Force's
        // loading screens: noise, as that frame is only on the GPU). The
        // frame on screen stays, which is what the copy shows.
        found = x->shownSlot;
        origin = x->shownOrigin;
    }
    if (x->sys->options.gfxNoOldFrame && found >= 0 && x->shownSlot >= 0 && found != x->shownSlot &&
        x->fb[x->shownSlot].valid && x->fb[x->shownSlot].tex &&
        x->fb[found].drawnAt < x->fb[x->shownSlot].drawnAt && x->fb[x->shownSlot].drawnAt - x->fb[found].drawnAt <= 8)
    {
        // Profile gfxNoOldFrame: the VI went to a buffer whose new frame the
        // graphics worker has not drawn yet (it renders a little after the
        // CPU): its content is older than the frame on screen. The frame on
        // screen stays one more VI, as a 30 FPS game shows each frame twice.
        // A frame drawn long ago (a still menu) is shown as asked.
        origin = x->fb[x->shownSlot].addr + (origin - x->fb[found].addr);
        found = x->shownSlot;
    }
    if (x->debug == 7 && x->presentCount >= 600 && x->presentCount < 1000)
    {
        // xenosdebug=7: every present for a moment (frames shown out of order).
        u64 now = h64_prof_now(x->sys);
        H64_INFO("[xenos] present %u: origin %06X -> slot %d (addr %06X, last drawn at present %u, use %u), cur slot %d, vi %u, dt %u, vi regs %08X %08X %08X %08X %08X",
                 x->presentCount, origin, found, found >= 0 ? x->fb[found].addr : 0, found >= 0 ? x->fb[found].drawnAt : 0,
                 found >= 0 ? x->fb[found].lastUse : 0, x->curSlot, x->sys->vi.frames, (u32)(now - x->dbgPresentT), vi[9], vi[10], vi[12], vi[13], vi[2]);
        x->dbgPresentT = now;
    }
    if (x->debug == 15 && (x->presentCount % 60) == 0)
    {
        H64_INFO("[xenos] depth: %u triangles, %u with prim depth (last %08X), %u with a vertex at z >= 32767, vertex z %.1f..%.1f, "
                 "z source prim %d, z image %06X",
                 x->dzTris, x->dzPrim, x->dzLastPrim, x->dzHigh, x->dzMin, x->dzMax, x->st->usePrimDepth, x->st->depthAddr & 0xFFFFFF);
        x->dzTris = x->dzPrim = x->dzHigh = 0;
    }
    if (x->debug == 6 && (x->presentCount % 60) == 0)
    {
        // xenosdebug=6: what the VI shows, once a second.
        H64_INFO("[xenos] VI origin %06X width %u type %u -> slot %d", origin, width, type, found);
        for (i = 0; i < FB_SLOTS; i++)
            if (x->fb[i].tex)
                H64_INFO("[xenos]   slot %u: addr %06X %ux%u bytes %u valid %d drawnH %u lastUse %u", i, x->fb[i].addr, x->fb[i].width,
                         x->fb[i].height, x->fb[i].bytes, x->fb[i].valid, x->fb[i].drawnH, x->fb[i].lastUse);
    }
    if (x->sys->options.gfxFrameToRdram && !x->st->loadRam)
    {
        // The picture shown, or else the last one drawn: Castlevania copies
        // its frame with the CPU into another image the VI then shows (the
        // book's page turns: noise without).
        int src = found;
        if (src < 0)
            for (i = 0; i < FB_SLOTS; i++)
                if (x->fb[i].valid && x->fb[i].tex && x->fb[i].gpuDirty && (src < 0 || x->fb[i].lastUse > x->fb[src].lastUse)) src = (int)i;
        // The VI shows a picture no frame slot holds: the CPU made it from a frame
        // (the page turns). Each task waits for its copy for a while (h64_gfx_package).
        if (found < 0) x->sys->frameSyncUntil = x->sys->vi.frames + 180;
        if (src >= 0 && x->fb[src].gpuDirty && !x->fb[src].ramFresh)
        {
        // Profile: the picture shown goes back to RDRAM, where the CPU reads it
        // (Castlevania's magnifying glass on the character select enlarges
        // what is on screen; it showed an empty frame).
            u64 t0 = h64_prof_now(x->sys);
            copy_back(x, src);
            x->stats.tCopyBack += h64_prof_now(x->sys) - t0;
        }
    }
    x->dev->SetRenderTarget(0, x->backBuffer);
    x->dev->SetDepthStencilSurface(NULL);
    x->targetBound = 0;
    x->dev->Clear(0, NULL, D3DCLEAR_TARGET, 0xFF000000, 1.0f, 0);
    x->edramOwner = -1;   // the back buffer shares the N64 target's EDRAM tiles (EDRAM_N64_COLOR)
    if (type < 2)
        ;
    else if (((vi[9] >> 16) & 0x3FF) >= (vi[9] & 0x3FF) || ((vi[10] >> 16) & 0x3FF) >= (vi[10] & 0x3FF))
        ;   // H_VIDEO or V_VIDEO empty: the VI shows no picture (black). Command & Conquer
            // clears H_VIDEO between its screens; the whole 640x480 image shown instead
            // squeezed its 240 lines into the top of the screen. GitHub issue #11.
    else if (found >= 0)
    {
        const FbSlot *fs = &x->fb[found];
        ViGeom g;
        u32 bpr = (fs->width ? fs->width : 320) * (fs->bytes ? fs->bytes : 2), off = origin - fs->addr;
        float oy = (float)(off / bpr), ox = (float)((off % bpr) / (fs->bytes ? fs->bytes : 2));
        int haveGeom = vi_geometry(vi, &g);
        // The VI reads memory line after line: an origin in the second half
        // of a line is the next line, a few pixels to the left. Resident
        // Evil 2's origin is 324 pixels into its 328-pixel lines; read from
        // pixel 324 of one line, the picture became horizontal streaks.
        if (fs->width && ox > fs->width / 2) { ox -= (float)fs->width; oy += 1.0f; }
        if (haveGeom && fs->width && width > fs->width && width % fs->width == 0)
        {
            // The VI's line stride is several image lines (DK64's interlaced
            // 640x480 intro: VI width 1280, each field every other line): its
            // lines step that many lines of the image. Shown one line per VI
            // line, the top half of the picture filled the screen and the
            // logos sat at the bottom.
            float k = (float)(width / fs->width);
            g.sy0 *= k;
            g.sy1 *= k;
        }
        if (haveGeom && g.serrate) oy = (float)((u32)oy & ~1u);   // interlaced: both fields are in the image
        draw_display(x, fs->showFront && fs->front ? fs->front : fs->tex, haveGeom ? &g : NULL, ox, oy,
                     x->uMax / (fs->width ? fs->width : 320), x->vMax / (fs->height ? fs->height : 240), fs->width, fs->height);
        if (x->sys->options.gfxCpuSprites && fs->bytes == 2) cpu_sprite_overlay(x, vi, origin, width);
        x->shown = fs->showFront && fs->front ? fs->front : fs->tex;
        x->shownU = x->uMax;
        x->shownV = x->vMax;
        x->shownTiled = 1;
    }
    else if (x->drewFrame || x->sys->options.gfxRdramAtBoot || ++x->blankPresents > 600)
        show_rdram_frame(x, vi, origin, width, type == 3);
    // else: at boot the VI often shows RDRAM the game still uses for other data
    // (noise); stay black until the RDP draws a frame, or for 600 VIs at most
    // (games that draw their first images with the CPU; DK64 draws its first
    // frame after more than 300: a second of noise at boot).
    {
        // The VI moved to another image: the slots it left show their newest picture again.
        u32 k;
        for (k = 0; k < FB_SLOTS; k++)
            if ((int)k != found) x->fb[k].showFront = 0;
        x->shownSlot = found;
        x->shownOrigin = origin;
    }
    deflicker_pass(x);
    if (x->overlay)
    {
        // The front end draws with its own shaders, declaration and texture:
        // the renderer's are bound again (they are set only once otherwise).
        x->overlay(x->overlayUser, x->dev);
        x->dev->SetVertexDeclaration(x->decl);
        x->dev->SetVertexShader(x->vs);
        x->dev->SetTexture(0, x->dummy);
        x->dev->SetTexture(1, x->dummy);
    }
    if (x->vsyncSet != x->vsync)
    {
        // V-Sync: a frame on time waits for the TV's refresh (no tearing); a
        // late one goes at once (adaptive: a tear on that frame only). The
        // front end paces frames on the TV's refreshes, so few are late (on
        // its clock, out of step with the TV, many were, and every present
        // waited). Aggressive (vsync=2): every frame waits for the refresh,
        // never a tear, but a game a little under 60 can drop to 30 (Mario
        // Tennis's busy moments 27-43 VI/s).
        x->dev->SetRenderState(D3DRS_PRESENTINTERVAL, x->vsync ? D3DPRESENT_INTERVAL_ONE : D3DPRESENT_INTERVAL_IMMEDIATE);
        x->dev->SetRenderState(D3DRS_PRESENTIMMEDIATETHRESHOLD, x->vsync == 2 ? 0 : 100);
        x->vsyncSet = x->vsync;
    }
    x->dev->Present(NULL, NULL, NULL, NULL);
    x->presentFence[x->presentCount & 7] = x->dev->InsertFence();
    x->stats.presents++;
    x->presentCount++;
    // The next draw rebinds the N64 target and restores its content.
    x->curSlot = -1;
}

void h64_xenos_set_overlay(H64Renderer *r, void (*fn)(void *user, IDirect3DDevice9 *dev), void *user)
{
    Xenos *x = X(r);
    x->overlay = fn;
    x->overlayUser = user;
}

// ---------------------------------------------------------------- creation
static IDirect3DTexture9 *make_dummy(IDirect3DDevice9 *dev)
{
    IDirect3DTexture9 *t = NULL;
    D3DLOCKED_RECT lr;
    int y;
    if (FAILED(dev->CreateTexture(4, 4, 1, 0, D3DFMT_LIN_A8R8G8B8, D3DPOOL_DEFAULT, &t, NULL)) || !t) return NULL;
    if (SUCCEEDED(t->LockRect(0, &lr, NULL, 0)))
    {
        for (y = 0; y < 4; y++) memset((u8 *)lr.pBits + y * lr.Pitch, 0xFF, 16);
        t->UnlockRect(0);
    }
    return t;
}

H64Renderer *h64_xenos_create(H64System *sys, IDirect3DDevice9 *dev)
{
    static const D3DVERTEXELEMENT9 decl[] = {
        { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
        { 0, 16, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0 },
        { 0, 32, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
        D3DDECL_END()
    };
    Xenos *x = new Xenos;
    int i;
    x->lastDepthAddr = 0;
    memset(x->arenaUse, 0, sizeof(x->arenaUse));
    memset(x->presentFence, 0, sizeof(x->presentFence));
    memset(&x->ramLoad, 0, sizeof(x->ramLoad));
    x->api.user = x;
    x->api.rdp = xenos_rdp;
    x->api.triangle = xenos_triangle;
    x->api.reset = xenos_reset;
    x->sys = sys;
    x->dev = dev;
    sys->options.rdpStateOnly = 1;
    x->st = h64_rdp_state(sys);
    x->combineRaw = 0;
    x->textureBytes = 0;
    x->hts = NULL;
    x->hiTex = 1;
    x->htsHits = x->htsMisses = x->htsLookups = x->htsLogged = x->htsDetail = x->htsDeferredCount = 0;
    x->htsBudgetFrame = 0xFFFFFFFFu;
    x->htsBudget = 0;
    x->poolBytes = x->poolCount = 0;
    x->texBudget = x->memCheckAt = x->memTrimAt = x->memTrims = 0;
    x->retires = 0;
    x->presentCount = 0;
    x->tallW = x->tallH = 0;
    x->arenaHead = 0;
    x->arena = (u8 *)XPhysicalAlloc(ARENA_BYTES, MAXULONG_PTR, 4096, PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (!x->arena) H64_WARN("[xenos] no texture arena (%u MB): CreateTexture for every texture", ARENA_BYTES >> 20);
    x->stateDirty = 1;
    x->batchFlags = x->batchTile = 0xFFFFFFFF;
    x->tmemGen = 1;
    x->tmemDataGen = 0;
    memset(x->staleTmem, 0, sizeof(x->staleTmem));
    x->staleCount = 0;
    x->ramCopyLo = x->ramCopyHi = x->ramCopyGen = 0;
    x->ramShadow = NULL;
    memset(&x->fbLoad, 0, sizeof(x->fbLoad));
    x->fbTex = NULL;
    x->usesT1 = 1;
    memset(x->memo, 0, sizeof(x->memo));
    x->batchN = 0;
    x->curSlot = -1;
    x->edramOwner = -1;
    x->edramDepthAddr = 0xFFFFFFFFu;
    x->shownSlot = -1;
    x->drewFrame = 0;
    x->blankPresents = 0;
    x->overlay = NULL;
    x->overlayUser = NULL;
    x->copyBacks = 0;
    x->useCounter = 0;
    x->debug = 0;
    x->targetBound = 0;
    x->cpuFbNext = 0;
    x->shown = NULL;
    x->shownU = x->shownV = 0;
    memset(&x->stats, 0, sizeof(x->stats));
    memset(x->fb, 0, sizeof(x->fb));

    dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &x->backBuffer);
    x->n64Color = NULL;
    x->n64Depth = NULL;
    x->rbSurf = NULL;
    x->rbTex = NULL;
    x->shotTex = NULL;
    x->rtW = 960;
    x->rtH = 720;
    create_targets(x);
    if (FAILED(dev->CreateTexture(RB_WIDTH, RB_HEIGHT, 1, D3DUSAGE_CPU_CACHED_MEMORY, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &x->rbTex, NULL)))
        x->rbTex = NULL;
    dev->CreateVertexDeclaration(decl, &x->decl);
    x->vs = compile_vs(dev, s_vsSource);
    x->psCopy = compile_ps(dev, s_psCopySource);
    x->psMix = compile_ps(dev, s_psMixSource);
    x->deflicker = x->dfCur = x->dfValid = 0;
    x->dfTex[0] = x->dfTex[1] = NULL;
    x->psSmooth = compile_ps(dev, s_psSmoothSource);
    x->smooth = 1;
    x->uMax = (float)x->rtW / RT_WIDTH;
    x->vMax = (float)x->rtH / RT_HEIGHT;
    x->texFilter = 1;
    x->sharpen = x->blur = x->screen = x->aspect = x->wsMain = 0;
    x->brightness = x->viGamma = 0;
    x->brightPower = 0.0f;
    x->sharpAmount = x->blurAmount = 0.5f;
    x->colorStyle = 0;
    x->gfxLog = 0;
    x->vsync = 0;
    x->vsyncSet = -1;
    x->deferNotify = 0;
    x->pendingLo = x->pendingHi = 0;
    x->psFill = compile_ps(dev, s_psFillSource);
    x->psFallback = compile_ps(dev, s_psFallbackSource);
    x->dummy = make_dummy(dev);
    for (i = 0; i < 2; i++)
        if (FAILED(dev->CreateTexture(RT_WIDTH, RT_HEIGHT, 1, 0, D3DFMT_LIN_A8R8G8B8, D3DPOOL_DEFAULT, &x->cpuFb[i], NULL)))
            x->cpuFb[i] = NULL;
    // Frame textures are tiled: Resolve writes the tiled layout, and the GPU
    // reads them back the same way (a linear destination came out scrambled).
    for (i = 0; i < FB_SLOTS; i++)
        if (FAILED(dev->CreateTexture(RT_WIDTH, RT_HEIGHT, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &x->fb[i].tex, NULL)))
            x->fb[i].tex = NULL;
    if (!x->n64Color || !x->n64Depth || !x->decl || !x->vs || !x->psCopy || !x->psFill || !x->psFallback || !x->dummy)
    {
        H64_ERROR("[xenos] initialisation failed (target %p depth %p decl %p vs %p ps %p/%p)", (void *)x->n64Color,
                  (void *)x->n64Depth, (void *)x->decl, (void *)x->vs, (void *)x->psCopy, (void *)x->psFill);
        delete x;
        return NULL;
    }
    dev->SetVertexDeclaration(x->decl);
    dev->SetVertexShader(x->vs);
    dev->SetTexture(0, x->dummy);
    dev->SetTexture(1, x->dummy);
    dev->SetRenderState(D3DRS_HALFPIXELOFFSET, TRUE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    H64_INFO("[xenos] renderer ready (EDRAM target %ux%u)", RT_WIDTH, RT_HEIGHT);
    return &x->api;
}

void h64_xenos_free(H64Renderer *r)
{
    Xenos *x = X(r);
    std::map<u64, IDirect3DPixelShader9 *>::iterator it;
    int i;
    if (!x) return;
    if (x->hts) { h64_hts_close(x->hts); x->hts = NULL; }
    x->dev->SetRenderTarget(0, x->backBuffer);
    x->dev->SetDepthStencilSurface(NULL);
    retire_all_textures(x);   // waits for the GPU
    // Nothing of this renderer may stay bound to the device once released (the
    // 360 device keeps no reference): the next game's renderer, created on the
    // same device, crashed at its first draws.
    x->dev->SetTexture(0, NULL);
    x->dev->SetTexture(1, NULL);
    x->dev->SetPixelShader(NULL);
    x->dev->SetVertexShader(NULL);
    x->dev->SetVertexDeclaration(NULL);
    x->dev->BlockUntilIdle();
    {
        std::map<u32, std::vector<IDirect3DTexture9 *> >::iterator pit;
        size_t k;
        for (pit = x->pool.begin(); pit != x->pool.end(); ++pit)
            for (k = 0; k < pit->second.size(); k++) pit->second[k]->Release();
        x->pool.clear();
    }
    {
        u32 c, k;
        for (c = 0; c < ARENA_CHUNKS; c++)
            for (k = 0; k < x->arenaHeaders[c].size(); k++) delete x->arenaHeaders[c][k];
        if (x->arena) XPhysicalFree(x->arena);
        x->arena = NULL;
    }
    for (it = x->shaders.begin(); it != x->shaders.end(); ++it)
        if (it->second) it->second->Release();
    for (i = 0; i < FB_SLOTS; i++)
    {
        if (x->fb[i].tex) x->fb[i].tex->Release();
        if (x->fb[i].front) x->fb[i].front->Release();
    }
    for (i = 0; i < 2; i++)
        if (x->cpuFb[i]) x->cpuFb[i]->Release();
    if (x->dummy) x->dummy->Release();
    if (x->psCopy) x->psCopy->Release();
    if (x->psFill) x->psFill->Release();
    if (x->psFallback) x->psFallback->Release();
    if (x->psSmooth) x->psSmooth->Release();
    {
        std::map<int, IDirect3DPixelShader9 *>::iterator d;
        for (d = x->psDisplay.begin(); d != x->psDisplay.end(); ++d) if (d->second) d->second->Release();
        x->psDisplay.clear();
    }
    if (x->vs) x->vs->Release();
    if (x->decl) x->decl->Release();
    if (x->n64Color) x->n64Color->Release();
    if (x->n64Depth) x->n64Depth->Release();
    if (x->rbSurf) x->rbSurf->Release();
    if (x->rbTex) x->rbTex->Release();
    for (int k = 0; k < FB_SLOTS; k++)
        for (int u = 0; u < LATE_USES; u++)
        {
            if (x->fb[k].lateTex[u]) x->fb[k].lateTex[u]->Release();
            free(x->fb[k].lateBuf[u]);
        }
    if (x->shotTex) x->shotTex->Release();
    if (x->dfTex[0]) x->dfTex[0]->Release();
    if (x->dfTex[1]) x->dfTex[1]->Release();
    if (x->psMix) x->psMix->Release();
    if (x->backBuffer) x->backBuffer->Release();
    x->sys->options.rdpStateOnly = 0;
    free(x->ramShadow);
    delete x;
}

// Writes 0xAARRGGBB rows (bits/pitch, w x h, as locked from a texture) as a
// 24-bit BMP. Shared by h64_xenos_save_frame and h64_xenos_save_backbuffer.
static int write_argb_bmp(const char *path, const u8 *bits, u32 pitch, u32 w, u32 h)
{
    u32 rowBytes = (w * 3 + 3) & ~3u, y, xx;
    u8 header[54], *row;
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    memset(header, 0, sizeof(header));
    header[0] = 'B'; header[1] = 'M';
    #define PUT32(o, v) do { header[o] = (u8)(v); header[o + 1] = (u8)((v) >> 8); header[o + 2] = (u8)((v) >> 16); header[o + 3] = (u8)((v) >> 24); } while (0)
    PUT32(2, 54 + rowBytes * h);
    PUT32(10, 54);
    PUT32(14, 40);
    PUT32(18, w);
    PUT32(22, h);
    header[26] = 1;
    header[28] = 24;
    PUT32(34, rowBytes * h);
    #undef PUT32
    fwrite(header, 1, sizeof(header), f);
    row = (u8 *)malloc(rowBytes);
    for (y = 0; y < h; y++)
    {
        // Bottom-up rows; the texture holds 0xAARRGGBB words.
        const u32 *src = (const u32 *)(bits + (h - 1 - y) * pitch);
        memset(row, 0, rowBytes);
        for (xx = 0; xx < w; xx++)
        {
            u32 c = src[xx];
            row[xx * 3] = (u8)c;
            row[xx * 3 + 1] = (u8)(c >> 8);
            row[xx * 3 + 2] = (u8)(c >> 16);
        }
        fwrite(row, 1, rowBytes, f);
    }
    free(row);
    fclose(f);
    return 0;
}

// The frame on screen as packed 0xAARRGGBB words (malloc'd, *pw x *ph), or NULL.
// Shared by h64_xenos_save_frame and h64_xenos_grab_frame.
static u32 *shown_pixels(Xenos *x, u32 *pw, u32 *ph)
{
    D3DLOCKED_RECT lr;
    u32 w, h, yy;
    const u8 *bits;
    u32 pitch;
    u32 *untiled = NULL, *out;
    if (!x->shown) return NULL;
    IDirect3DTexture9 *src = x->shown;
    w = (u32)(x->shownU * RT_WIDTH);
    h = (u32)(x->shownV * RT_HEIGHT);
    if (!w || !h || w > RT_WIDTH || h > RT_HEIGHT) return NULL;
    if (x->shownTiled)
    {
        // Read through a copy in CPU-cached memory: the frame textures are
        // write-combined, which Xenia (d3d12_readback_resolve_skip_write_
        // combined) no longer reads back from the GPU. Taken after the
        // present: the N64 target is restored at the next draw.
        if (!x->shotTex && FAILED(x->dev->CreateTexture(RT_WIDTH, RT_HEIGHT, 1, D3DUSAGE_CPU_CACHED_MEMORY, D3DFMT_A8R8G8B8,
                                                        D3DPOOL_DEFAULT, &x->shotTex, NULL)))
            x->shotTex = NULL;
        if (x->shotTex)
        {
            x->dev->SetRenderTarget(0, x->n64Color);
            x->edramOwner = -1;
            x->dev->SetDepthStencilSurface(NULL);
            x->targetBound = 0;
            x->stateDirty = 1;
            x->curSlot = -1;
            {
                // The shown w x h part 1:1 onto the target's top-left, in a
                // viewport of that size: the present's viewport was left set,
                // and the shot came out squeezed into ~540 lines over garbage.
                D3DVIEWPORT9 vp;
                vp.X = 0; vp.Y = 0; vp.Width = w < x->rtW ? w : x->rtW; vp.Height = h < x->rtH ? h : x->rtH; vp.MinZ = 0.0f; vp.MaxZ = 1.0f;
                x->dev->SetViewport(&vp);
                w = vp.Width;
                h = vp.Height;
                draw_textured(x, x->shown, (float)w / RT_WIDTH, (float)h / RT_HEIGHT, 0.0f, 0.0f, (float)w, (float)h, (float)w, (float)h);
            }
            x->dev->Resolve(D3DRESOLVE_RENDERTARGET0, NULL, x->shotTex, NULL, 0, 0, NULL, 0.0f, 0, NULL);
            src = x->shotTex;
        }
    }
    x->dev->BlockUntilIdle();
    if (FAILED(src->LockRect(0, &lr, NULL, D3DLOCK_READONLY))) return NULL;
    bits = (const u8 *)lr.pBits;
    pitch = lr.Pitch;
    if (src == x->shotTex)
    {
        u32 i;
        for (i = 0; i < RT_WIDTH * RT_HEIGHT * 4; i += 128) __dcbf(i, lr.pBits);   // the GPU wrote behind the caches
    }
    if (x->shownTiled)
    {
        untiled = (u32 *)malloc(RT_WIDTH * RT_HEIGHT * 4);
        if (!untiled) { src->UnlockRect(0); return NULL; }
        XGUntileSurface(untiled, RT_WIDTH * 4, NULL, lr.pBits, RT_WIDTH, RT_HEIGHT, NULL, 4);
        bits = (const u8 *)untiled;
        pitch = RT_WIDTH * 4;
    }
    out = (u32 *)malloc(w * h * 4);
    if (out)
        for (yy = 0; yy < h; yy++) memcpy(out + yy * w, bits + yy * pitch, w * 4);
    free(untiled);
    src->UnlockRect(0);
    *pw = w;
    *ph = h;
    return out;
}

int h64_xenos_save_frame(H64Renderer *r, const char *path)
{
    u32 w, h;
    u32 *px = shown_pixels(X(r), &w, &h);
    int ok;
    if (!px) return -1;
    ok = write_argb_bmp(path, (const u8 *)px, w * 4, w, h);
    free(px);
    return ok;
}

u8 *h64_xenos_grab_frame(H64Renderer *r, int *w, int *h)
{
    u32 pw, ph, i;
    u32 *px = shown_pixels(X(r), &pw, &ph);
    u8 *b = (u8 *)px;
    if (!px) return NULL;
    // In place: each 0xAARRGGBB word becomes the bytes R, G, B, A (opaque).
    for (i = 0; i < pw * ph; i++)
    {
        u32 c = px[i];
        b[i * 4] = (u8)(c >> 16);
        b[i * 4 + 1] = (u8)(c >> 8);
        b[i * 4 + 2] = (u8)c;
        b[i * 4 + 3] = 255;
    }
    *w = (int)pw;
    *h = (int)ph;
    return b;
}

// Captures whatever is bound as render target 0 right now (normally the
// back buffer, with the front end's own UI already drawn on it) to a 24-bit
// BMP. Unlike h64_xenos_save_frame above, this needs no H64Renderer - just
// the device - for the UI's own L3+R3 screenshot (see xb_ui.cpp).
int h64_xenos_save_backbuffer(IDirect3DDevice9 *dev, const char *path)
{
    static IDirect3DTexture9 *s_cap;
    static u32 s_capW, s_capH;
    D3DLOCKED_RECT lr;
    IDirect3DSurface9 *bb;
    D3DSURFACE_DESC d;
    u32 *untiled;
    u32 i;
    int ok;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return -1;
    bb->GetDesc(&d);
    bb->Release();
    if (!s_cap || s_capW != d.Width || s_capH != d.Height)
    {
        if (s_cap) { s_cap->Release(); s_cap = NULL; }
        if (FAILED(dev->CreateTexture(d.Width, d.Height, 1, D3DUSAGE_CPU_CACHED_MEMORY, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &s_cap, NULL)))
            return -1;
        s_capW = d.Width;
        s_capH = d.Height;
    }
    dev->Resolve(D3DRESOLVE_RENDERTARGET0, NULL, s_cap, NULL, 0, 0, NULL, 0.0f, 0, NULL);
    dev->BlockUntilIdle();
    if (FAILED(s_cap->LockRect(0, &lr, NULL, D3DLOCK_READONLY))) return -1;
    for (i = 0; i < d.Width * d.Height * 4; i += 128) __dcbf(i, lr.pBits);   // the GPU wrote behind the caches
    untiled = (u32 *)malloc(d.Width * d.Height * 4);
    if (!untiled) { s_cap->UnlockRect(0); return -1; }
    XGUntileSurface(untiled, d.Width * 4, NULL, lr.pBits, d.Width, d.Height, NULL, 4);
    s_cap->UnlockRect(0);
    ok = write_argb_bmp(path, (const u8 *)untiled, d.Width * 4, d.Width, d.Height);
    free(untiled);
    return ok;
}

void h64_xenos_set_worker(H64Renderer *r, int on)
{
    Xenos *x = X(r);
    x->deferNotify = on;
    if (!on && x->pendingHi > x->pendingLo)
    {
        h64_jit_notify_write(x->sys, x->pendingLo, x->pendingHi - x->pendingLo);
        x->pendingLo = x->pendingHi = 0;
    }
}

int h64_xenos_load_hts(H64Renderer *r, const char *path)
{
    Xenos *x = X(r);
    if (x->hts) { h64_hts_close(x->hts); x->hts = NULL; }
    x->htsHits = x->htsMisses = x->htsLookups = x->htsLogged = x->htsDetail = x->htsDeferredCount = 0;
    x->htsMissLog.clear();
    x->htsHitLog.clear();
    x->htsBudgetFrame = 0xFFFFFFFFu;
    x->htsBudget = 0;
    if (!path || !path[0]) return 0;
    x->hts = h64_hts_open(path);
    if (!x->hts) return 0;
    // The cache holds the textures decoded without a pack (it was off): they are
    // decoded again, now with it. Only the memos were dropped before, so turning
    // the packs back on in game (the menu, R3) left the N64 textures showing.
    retire_all_textures(x);
    x->tmemGen++;   // memos may hold textures decoded without the pack
    return (int)h64_hts_count(x->hts);
}

void h64_xenos_set_smooth(H64Renderer *r, int on)
{
    X(r)->smooth = on;
}

void h64_xenos_set_options(H64Renderer *r, const H64XenosOptions *o)
{
    Xenos *x = X(r);
    u32 rw = o->resW, rh = o->resH;
    // Within the frame textures and the EDRAM's room (create_targets); else 960x720.
    if (rw < 320 || rh < 240 || rw > RT_WIDTH || rh > RT_HEIGHT ||
        (edram_tiles(rw, rh) > EDRAM_BACK_TILES ? edram_tiles(rw, rh) : EDRAM_BACK_TILES) + edram_tiles(rw, rh) + EDRAM_RB_TILES > EDRAM_TILES)
    {
        rw = 960;
        rh = 720;
    }
    if ((o->hiTex != 0) != x->hiTex)
    {
        // Textures are cached by their TMEM contents: replaced and original ones share keys, so start over.
        x->hiTex = o->hiTex != 0;
        if (x->hts) { retire_all_textures(x); x->tmemGen++; }
    }
    x->smooth = o->smooth;
    x->sharpen = o->sharpen < 0 || o->sharpen > 2 ? 0 : o->sharpen;
    x->blur = o->blur < 0 || o->blur > 2 ? 0 : o->blur;
    x->screen = o->screen < 0 || o->screen > 8 ? 0 : o->screen;
    x->brightness = o->brightness < 0 || o->brightness > 4 ? 0 : o->brightness;
    x->brightPower = o->brightPower > 0.2f && o->brightPower < 3.0f ? o->brightPower : 0.0f;
    x->sharpAmount = o->sharpAmount < 0.0f ? 0.0f : o->sharpAmount > 1.0f ? 1.0f : o->sharpAmount;
    x->blurAmount = o->blurAmount < 0.0f ? 0.0f : o->blurAmount > 1.0f ? 1.0f : o->blurAmount;
    x->colorStyle = o->colorStyle < 0 || o->colorStyle > 7 ? 0 : o->colorStyle;
    x->vsync = o->vsync;
    if (!o->deflicker) x->dfValid = 0;
    x->deflicker = o->deflicker != 0;
    x->zoom = o->zoom < 50 || o->zoom > 200 ? 100 : o->zoom;
    if (o->gfxLog && !x->gfxLog) H64_INFO("[gfx] graphics error log on (developer mode): drawing modes, pack misses and replacements");
    x->gfxLog = o->gfxLog != 0;
    x->offsetX = o->offsetX;
    x->offsetY = o->offsetY;
    if (o->aspect != x->aspect) x->stateDirty = 1;   // the scissor moves in widescreen
    x->aspect = o->aspect < 0 || o->aspect > 2 ? 0 : o->aspect;
    if (o->texFilter != x->texFilter)
    {
        x->texFilter = o->texFilter < 0 || o->texFilter > 2 ? 1 : o->texFilter;
        x->stateDirty = 1;
    }
    if (rw != x->rtW || rh != x->rtH)
    {
        // The target is made again at the new size when it is next bound,
        // on the thread that draws (bind_n64_target).
        x->rtW = rw;
        x->rtH = rh;
        x->uMax = (float)x->rtW / RT_WIDTH;
        x->vMax = (float)x->rtH / RT_HEIGHT;
        x->targetsStale = 1;
        x->targetBound = 0;
        x->stateDirty = 1;
    }
}

void h64_xenos_internal_size(H64Renderer *r, u32 *w, u32 *h)
{
    Xenos *x = X(r);
    *w = x->rtW;
    *h = x->rtH;
}

void h64_xenos_set_debug(H64Renderer *r, int mode)
{
    Xenos *x = X(r);
    x->debugFrom = 2500;
    x->debugLines = 0;
    x->dzPrim = x->dzHigh = x->dzTris = x->dzLastPrim = 0;
    x->dzMin = x->dzMax = 0.0f;
    if (mode >= 9000) { x->debugFrom = (u32)(mode - 9000); mode = 9; }   // 9000 + N: copy-backs from present N
    else if (mode >= 8000) { x->debugFrom = (u32)(mode - 8000); mode = 8; }
    else if (mode == 9) x->debugFrom = 0;
    x->debug = mode;
    s_logCompiles = mode == 18;
    x->shaders.clear();   // leaks the compiled shaders: debug only
    x->shaderT1.clear();
}

void h64_xenos_stats(H64Renderer *r, H64XenosStats *out, int reset)
{
    Xenos *x = X(r);
    *out = x->stats;
    if (reset) memset(&x->stats, 0, sizeof(x->stats));
    out->texBytes = x->textureBytes;
    out->texCount = (u32)x->textures.size();
    out->poolBytes = x->poolBytes;
    out->poolCount = x->poolCount;
    out->texBudget = x->texBudget;
    out->memTrims = x->memTrims;
    out->shaders = (u32)x->shaders.size();
    out->htsCacheKB = out->htsReadyKB = 0;
    if (x->hts) h64_hts_mem(x->hts, &out->htsCacheKB, &out->htsReadyKB);
}

void h64_xenos_trim_memory(H64Renderer *r)
{
    Xenos *x = X(r);
    H64_INFO("[mem] trim: texture cache %u KB, pool %u KB released", x->textureBytes / 1024, x->poolBytes / 1024);
    retire_all_textures(x);
    release_pool(x);
    if (x->hts) h64_hts_shrink(x->hts);
}
