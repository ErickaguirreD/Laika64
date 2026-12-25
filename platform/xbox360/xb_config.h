// LAIKA 64 - front-end configuration (Xbox 360).
//
// Read in layers: defaults, game:\laika64dev.ini (developer keys and
// scripted runs), then the menu's files: <drive>:\config\settings.ini (all
// games) and <drive>:\config\<game folder>.ini (one game's profile).
#ifndef XB_CONFIG_H
#define XB_CONFIG_H

#define CONFIG_STATE_SLOTS 18   // the save state slots (1 to 18)

#include "../../core/common/h64_types.h"
#include "../../core/pif/h64_input_script.h"
#include "../../core/pif/h64_padmap.h"

// The in-game shortcuts (Config::hotkey): each a combination of up to 3 buttons.
enum { HK_SAVE = 0, HK_LOAD, HK_SLOT_PREV, HK_SLOT_NEXT, HK_SHOT, HK_COUNT };
#define HK_LT (1u << 16)   // a trigger past half way
#define HK_RT (1u << 17)
#define CONFIG_VIEWS 12        // browser layouts that keep their own settings (xb_menu.cpp BD_COUNT and some room)
#define CONFIG_VIEW_FIELDS 9

struct Config
{
    char mode[32];      // mode=play|jittest
    char cpu[32];       // cpu=dynarec|interp
    char rom[256];      // rom=PATH: run this ROM directly (no ROM browser)
    char lastRom[256];  // lastrom=PATH: the ROM browser's selection (written by the menu)
    char lastVersion[16];   // lastver=1.3: the version whose news were shown (a newer one shows its news once)
    char updateSeen[16];    // updseen=3.1: the newer release already offered at a start (offered once a version)
    int hle;            // hle=0: RSP tasks on the LLE RSP
    int softRenderer;   // renderer=soft: the software RDP draws into RDRAM, Xenos only shows RDRAM (diagnosis)
    int xenosDebug;     // xenosdebug=1..4: renderer debug output (h64_xenos_set_debug)
    u32 pauseAt;        // pauseat=N: hold the frame shown at VI N for 20 s (window captures in Xenia)
    H64InputScript input;   // input=SCRIPT: scripted controller 1 (h64test --input syntax) instead of the pad
    u32 shots[64];      // shots=f1,f2,...: save the frame shown at these VIs (debug, scripted runs)
    int shotCount;
    u32 exitAfter;      // exitafter=N: return to the dashboard after N VIs (scripted runs)
    u32 trace, traceStep;   // trace=N tracestep=C: log N state hashes every C cycles (h64test --trace-frames)
    int fpuFlags;       // fpuflags=0: never read the host FPU flags (FPSCR)
    int jitFpu;         // jitfpu=0: the recompiler leaves COP1 arithmetic to the interpreter
    int regCache;       // regcache=0: no MIPS registers kept in host registers (diagnosis)
    int fpCache;        // fpcache=0: no COP1 registers kept in host FPRs (diagnosis)
    int strict;         // strict=1: no ROM hack tolerance (the console's exact CPU and PI behaviour)
    int statusFast;     // statusfast=0: MTC0 Status always in the interpreter (A/B check)
    int fullExits;      // fullexits=1: the dynarec's older inline linked exits (A/B check)
    int superblocks;    // superblocks=0: blocks end at every branch (A/B check)
    int fastFpu;        // fastfpu=0: exact COP1 (FCR31 cause/flag bits kept); 1 by default
    int smooth;         // smooth=0: no edge smoothing when frames are shown
    // res43=N, res169=N, reswide=0|1: the internal resolution, one of each list
    // (ConfigResSize; 16:9 1366x768 by default) and which list is on. Older files'
    // resolution=1..4 (320x240, 640x480, 960x720, 1280x720 16:9) are read into them.
    int res43, res169, resWide;
    int hiTex;          // hirestex=0|1: use a hi-res texture pack (.hts) of the game when there is one (default 1)
    char hiTexFile[64]; // hirestexfile=NAME: which .hts under game:\hires_texture\<rom>\ (empty: the first one found)
    int texFilter;      // texfilter=0|1|2: N64 3-point, bilinear (default), nearest
    int sharpen;        // sharpen=0|1|2: contrast-adaptive sharpening (off, low, high)
    int blur;           // blur=0|1|2: blur (off, soft, strong)
    int screen;         // screen=0..4: none, scanlines, CRT, curved CRT, LCD grid (crt=1: curved CRT)
    int brightness;     // brightness=0|1|2: as the console, lighter, much lighter
    int vsync;          // vsync=0|2: off (default), or every frame waits for the TV's refresh (V-Sync on; 1, the old "normal", reads as 2)
    int frameReserve;   // reserveframe=-1|0|1: with V-Sync, the game runs a frame ahead of the TV, its picture held for its refresh (a slow
                        // frame does not stutter); -1 (default): as the game's profile (h64_game_frame_reserve)
    int deflicker;      // deflicker=0|1: each picture shown mixed with the previous one (default 0)
    int zoom;           // zoom=N: picture size in percent (default 100)
    int offsetX, offsetY;   // posx=, posy=: picture position in output pixels (default 0)
    int devMode;        // devmode=1: the developer options show (Settings > System > Developer mode)
    int audioCheck;     // audiocheck=1 (diagnosis, e.g. in a game's profile): audio tasks on the LLE RSP, the HLE
                        // run beside on a copy and the two compared in the log (HLE audio that sounds wrong)
    int gfxLog;         // gfxlog=1: with devmode, the renderer logs what it draws with and what it cannot match (graphics errors)
    int texR3;          // texr3=1 (default): a double click of the right stick (R3) turns the HD textures on or off in game
    u32 hotkey[HK_COUNT];   // hk_save= hk_load= hk_slotprev= hk_slotnext= hk_shot= (hex): the in-game shortcuts (HK_*), XInput button
                        // bits plus HK_LT/HK_RT; 0: none. Settings > Controls > Button shortcuts
    int stretch;        // stretch=0|1: the 4:3 picture stretched to 16:9 by software, with either resolution list (no wider 3D)
    int wsNative;       // wsnative=0|1: a game's own 16:9 used (h64_game_widescreen: stretched, Mario Kart 64's code)
    int showFps;        // showfps=1: frames shown per second in a corner; 2: also CPU and RAM; 3: and the resolution; 4: and the GPU (graphics worker) load
                        // (read from older files into perfItems; written as 1 when anything is shown)
    int perfItems;      // perfitems=BITS: what the performance box shows (CONFIG_PERF_*; 0: no box)
    int perfPos;        // perfpos=0..4: where - top left, top centre, top right (default), bottom left, bottom right
    int perfSize;       // perfsize=0..3: its text - small, normal (default), big, bigger
    int perfColor;      // perfcolor=0..13: its text's colour - white (0), or xb_menu.cpp's swatches
    int perfBox;        // perfbox=0..100: its body's opacity in % (default 75)
    int perfFahrenheit; // perffahrenheit=1: temperatures in degrees F, not C
    int colorStyle;     // colorstyle=0..7: the picture's colours - as they are, saturated, vivid, black and white, sepia, warm, cool, green
    // Settings > Paths: the folders the emulator uses ("": the usual one, ConfigPath): roms=, musicdir=,
    // sounddir= (the user's own interface sounds), walldir=, savedir= (saves and save states), shotdir=,
    // texdir= (the hi-res texture packs: <texdir>\<ROM's internal name>\*.hts).
    char path[7][128];
    int uiFont;         // uifont=0..5: the menus' letters - Inter (0), or xb_ui_fonts.h's (Roboto, the default; Montserrat, ...)
    int artKind;        // artkind=0..4: the games' picture in the ROM list - the box, the box in 3D, a picture from the game,
                        // the title screen, the logo (CONFIG_ART_*)
    int logCpu;         // logcpu=N: hardware thread of the log writer (5)
    int gameFlags;      // gameflags=HEX: the game's profile flags instead of the table's (checks; -1: the table)
    int updateCheck;    // updatecheck=0: do not ask GitHub for a newer release (xb_update.cpp); 2: as if running 0.0.0 (testing)
    int artExtras;      // artextras=1 (default): with artdownload, the pictures from the game, title screens and logos are downloaded too (0: the box art only)
    int artBox3dSs;     // artbox3d=0 (default): the 3D boxes and single game views draw each box from its box art; 1: ScreenScraper's 3D boxes where there are
    int artBackground;  // artbg=1: the downloads of every game go on while a game is played (0, default: they wait for the list)
    int previewVideo;   // previewvideo=1 (default): the ROM list's card plays the selected game's video (xb_preview.cpp)
    int gameMusic;      // gamemusic=1: only the sound of the selected game's video plays (its music), the video not shown - not
                        // with the preview videos on (default 0)
    int artCycle;       // artcycle=1 (default): the selected game's pictures take turns (box, from the game, title, logo) - after its
                        // video's round when it has one; not in the cartridges view
    int previewSound;   // previewsound=1 (default): with its sound (0: silent, the menus' music goes on)
    char ssUser[64];    // ssuser=NAME / sspass=PASSWORD: the user's own ScreenScraper account for the
    char ssPass[64];    // preview videos (its quota and speed); empty: the anonymous access
    int artDownload;    // artdownload=0: the ROM browser uses only the box art and game information already in
                        // <drive>:\art\games\ (xb_art.cpp); 1 (default): it downloads what is missing; 2: also in Xenia
    int browserDemo;    // browserdemo=N: the ROM browser moves its selection down every N ms (captures in Xenia)
    char browserSel[128]; // browsersel=FILE: the ROM browser starts on that file name (console checks), over lastrom=
    int artAll;         // artall=1: the ROM browser starts "Get box art for all games" by itself (checks)
    int homeView;       // homeview=0..3: the main menu's look - its classic cards (0), a dock of tiles (1), a list (2), Xbox 360 (3, the default); BACK there
    int browserDesign;  // browserdesign=0..9: the ROM browser's layout, the list+card of old (0), a covers grid (1), big covers (2), a carousel (3),
                        // mosaic (4), spotlight (5), cartridges (6), cinema (7), 3D boxes (8), single game (9)
    int bgEffect;       // bgeffect=0..75: the ROM browser's animated background, none (0), the waves (1, default) ... (xb_menu.cpp BGFX_*)
    int fxColor[3];     // fxcolor1..3=0..13: the effect's colours, from xb_menu.cpp's palette; fxcolor1=0: the effect's own, 2 and 3 = 0: unused
    int fxOpacity;      // fxopacity=10..200: how strongly the effect shows, in % (default 100)
    int fxSpeed;        // fxspeed=25..300: how fast it moves, in % (default 100)
    int selColor;       // selcolor=0..8: the menus' selection colour (xb_menu.cpp s_selColors; 0: light blue)
    int wallCustom;     // wallcustom=1: the pictures of game:\wallpapers\ (and its folders) behind the menus, in turn
    char wallFile[128]; // wallfile=NAME: the wallpaper shown (under game:\wallpapers\, "folder\pic.jpg" too), the others after it
    int wallInterval;   // wallinterval=SECONDS: how long each wallpaper shows (default 30; 0: it never changes)
    int wallTransition; // walltransition=0..5: fade, slide, zoom, wipe, blinds, random (xb_ui.h UI_TRANS_*)
    int wallDim;        // walldim=0..80: how much the wallpaper is darkened, in % (default 40)
    int wallFit;        // wallfit=0..4: fill, fit, stretch, centre, tile (xb_ui.h UI_FIT_*)
    int wallShuffle;    // wallshuffle=1: the wallpapers at random, not in name order
    int descTranslate;  // desctr=0|1: the games' descriptions in the menus' language when there is one (default 1)
    int gameBackdrop;   // gamebg=0|1: a picture from the selected game behind the game list, in every view (default 0)
    int videoBackdrop;  // videobg=0|1: the selected game's preview video there instead of over its picture (default 0; not with gamebg)
    int hideHints;      // hidehints=0|1: the ROM list without its button prompts at the bottom (default 0)
    int videoFx;        // videofx=0..6: the background video's filter - none, saturated, CRT, black and white, sepia, VHS, scanlines (3.6.9)
    int videoOpacity;   // videoop=0..3: its opacity 25, 50, 75, 100 % (default 3)
    // Each view's own settings (3.6.9: one view's changes no longer change the others): view<N>=<artKind>,<videoBackdrop>,
    // <gameBackdrop>,<previewVideo>,<artCycle>,<hideHints>,<gameMusic> for browserDesign N; viewHave[N] once it has some.
    int viewSet[CONFIG_VIEWS][CONFIG_VIEW_FIELDS];
    int viewHave[CONFIG_VIEWS];
    int notify;         // notify=bits: the online news shown (1 new rooms, 2 friends online, 4 messages) and 8 the controller
                        // vibrating with them (default 15: all)
    int wallRecommend;  // wallrec=1: the background shows one of your games at a time, its big cover and what it is about
    int borderColor;    // bordercolor=0..13: the menus' edges - the selection's colour (0), or xb_menu.cpp's swatches
    int borderOpacity;  // borderopacity=30..100: how strong the edges are, in % (default 100; not under 30 since 12-25)
    int borderWidth;    // borderwidth=0..4: the panels' own edge in pixels (0: none; default 1)
    int borderGlow;     // borderglow=0|1|2: the glow around the menus - pulsing, steady, none
    int panelOpacity;   // panelopacity=0..100: how solid the panels are, in % (default 30)
    int panelColor;     // panelcolor=0..13: the panels' body - the interface's own (0), or a tint of xb_menu.cpp's swatches
    int statsShare;     // statsshare=-1|0|1: anonymous statistics on leaving a game (xb_stats.cpp) - not asked yet (-1), no, yes
    int showNews;       // shownews=1 (default): the main menu's news ticker (Interface > Show news)
    int uiZoom;         // uizoom=80..110: the whole interface scaled around the screen's middle, in % (Interface > Zoom; TVs that cut the edges)
    int viewLock;       // viewlock=0|1: the views locked (Interface > Lock views): BACK changes neither the main menu's view nor the list's
    int startScreen;    // startscreen=0..2: when LAIKA opens, the main menu (0, default), the game list (1) or Online play (2)
    int intro;          // intro=0|1: the LAIKA 64 logo when the emulator starts (Interface > Welcome intro; default 1)
    int sharpLevel;     // sharplevel=0..100: sharpening as a bar (0 off); from sharpen= (1: 50, 2: 100) when a file has none
    int blurLevel;      // blurlevel=0..100: blur as a bar (0 off); from blur= likewise. Only one of the two is above 0
    int brightLevel;    // brightlevel=0..100: the picture's brightness as a bar (50 as the console; under it darker, over it
                        // lighter); from brightness= when a file has no brightlevel
    int panelRound;     // panelround=0..3: the panels' corners - square, soft, round (default), rounder
    int uiSoundStyle;   // uisoundstyle=0..3: the interface sounds' style - glass, soft, retro, digital (xb_audio.h XB_SFX_STYLE_*)
    int saverMode;      // savermode=0..4: the screen saver - none, the background effect, the wallpapers, the logo, a clock
    int saverTime;      // savertime=MINUTES: idle time in the ROM list before it starts (default 5)
    char skinName[64];  // skin=NAME: folder under game:\skins\<NAME>\ for the logo/background/music override (empty: none)
    int volumeGame;     // volumegame=0..100: the game's audio (default 100)
    int volumeMusic;    // volumemusic=0..100: the menus' music, game:\music\ (default 100)
    int volumeSfx;      // volumesfx=0..100: the menus' button sounds (default 100)
    int audioMono;      // audiomono=0|1: the game's and the music's sound mixed into both speakers (default 0: stereo)
    int musicMode;      // musicmode=0|1|2|3: game:\music\ in name order, at random, musictrack over and over, or none
    char musicTrack[96];    // musictrack=FILE: the track of musicmode=2 (a file name in game:\music\)
    int asyncGfx;       // asyncgfx=0: graphics tasks and presents on the CPU thread
    int netBlackhole;   // netblackhole=1: every connection goes to an address that never answers (a network that
                        // resolves names but reaches nothing, as a user's console did with 3.4)
    int p2pDrop;        // p2pdrop=<port> (laika64dev.ini): online, that port's direct packets dropped here - a way that does
                        // not open, to try the host as the bridge (main.cpp NetP2pSetup) with consoles that all reach each other
    int netChatShow;    // netchat=0: online, the others' messages not shown beside the game (the online window)
    int netPlayersShow; // netplayers=0: online, the players and their pings not shown down the right edge
    int parseWorker;    // parseworker=0: display lists parsed on the graphics worker too (no second worker)
    int asyncAudio;     // asyncaudio=0: audio HLE tasks on the CPU thread
    u32 audioCycles;    // audiocycles=N: CPU cycles an asynchronous audio task keeps the RSP busy
    u32 gfxCycles;      // gfxcycles=N: CPU cycles an asynchronous graphics task keeps the RSP busy
    int gfxTiming;      // gfxtiming=1: graphics tasks last the real microcode's estimated time (at least gfxcycles)
    int lateParse;      // lateparse=0/1: graphics tasks end without waiting for their parse (experimental; -1: per game)
    int cpi;            // cpi=N: CPU cycles per instruction (2 by default; mupen64plus's CountPerOp N is 2N)
    int audioMs;        // audioms=N: audio queue target in ms (pacing threshold)
    int stateSlot;      // stateslot=N: save state slot at start (1..CONFIG_STATE_SLOTS)
    int loadState;      // loadstate=1: load the slot's state at start (scripted runs)
    u32 saveStateAt;    // savestateat=N: save a state at VI N (scripted runs)
    u32 menuAt;         // menuat=N: open the in-game menu at VI N (remote checks; does not skip the ROM browser)
    u32 aboutAt;        // aboutat=N: the same, showing the About panel
    int controlsTest;   // controlstest=N: the ROM list opens Settings > Controls on item N; 100+N: also
                        // waiting for an input, again and again; 200+N: the Settings page on item N
                        // (remote checks of the drawing; -1: off)
    int autoStart;      // autostart=N: the ROM browser starts N games by itself, the last selection then the
                        // next ones in the list (remote checks of game changes)
    int autoIndex;      // games the browser started by itself so far
    u32 browserAt;      // browserat=N: back to the ROM list at VI N (as the menu's "Back to the ROM list")
    int xenia;          // xenia=1: running in Xenia (no FPSCR access, no return to the dashboard)
    char lang[8];       // lang=en|es|de|fr|ar|pt|ru|it|zh-cn|zh-tw: the menus' language (settings.ini; empty: not chosen yet)
    char uiLang[8];     // uilang=CODE (laika64dev.ini, checks): this language whatever settings.ini says, no language list
    int langPick;       // langpick=1: the language list at start even when a language is set (checks); 2..8: on LANG_* N-2
    int langAuto;       // langauto=MS: the language list confirms its selection by itself after MS ms (checks)
    int rumble;         // rumble=0..100: the Rumble Pak's strength in % (0: off; default 100; an older file's 1 is 100)
    int padLoss;        // padloss=0|1|2: a controller unplugged during a game saves a state (autosaveslot) and
                        // pauses (1), or only pauses (2); 0: nothing (default)
    int autoSaveSlot;   // autosaveslot=1..CONFIG_STATE_SLOTS: that save's slot (the last by default), kept for it while padloss=1
    int batteryWarn;    // batterywarn=0|10|25|50: a message when a wireless controller's battery is at or under
                        // that percent (0: off, the default)
    int uiSounds;       // uisounds=0|1: the menus' button sounds (default 1)
    int startRomMode;   // startrommode=0|1|2: when the emulator starts, the ROM list (0), the last game played (1)
                        // or startrom (2) - BACK held at start skips it
    char startRom[256]; // startrom=PATH: the game of startrommode=2
    H64PadMap padMap[4];    // controls of N64 ports 1-4 (map_a=xa,... ; p2_map_a=... for port 2; core/pif/h64_padmap.h)
    int shotBtn1, shotBtn2; // shotbtn1=, shotbtn2=: H64_SRC_* source held together to take a screenshot (-1: not set)
};

// The shortcuts as they come: BACK + RB saves, BACK + LB loads, BACK + left/right change the slot, no screenshot.
void ConfigHotkeyDefaults(Config *c);

enum { PADLOSS_OFF = 0, PADLOSS_SAVE, PADLOSS_PAUSE, PADLOSS_COUNT };   // Config::padLoss: save and pause, pause

// The internal resolutions: how many in the 4:3 (wide 0) or 16:9 (wide 1) list,
// the size of one, and the one the settings choose (*wide: which list).
int ConfigResCount(int wide);
void ConfigResSize(int wide, int index, u32 *w, u32 *h);
void ConfigResCurrent(const Config *c, u32 *w, u32 *h, int *wide);

void ConfigDefaults(Config *c);
// The settings of the view shown (Config::browserDesign): kept in its own place (store), or that place's taken back (load:
// nothing when the view has none of its own yet - it starts with the ones of the view before).
void ConfigViewStore(Config *c);
void ConfigViewLoad(Config *c);
// Applies the key=value lines of a file over *c. Returns 0 when the file is missing.
int ConfigParseFile(Config *c, const char *path);
// What the performance box can show (Config::perfItems), in its order.
enum { CONFIG_PERF_FPS = 1, CONFIG_PERF_CPU = 2, CONFIG_PERF_RAM = 4, CONFIG_PERF_RES = 8, CONFIG_PERF_GPU = 16,
       CONFIG_PERF_TCPU = 32, CONFIG_PERF_TGPU = 64, CONFIG_PERF_TRAM = 128, CONFIG_PERF_ALL = 255 };

// The games' picture in the ROM list (Config::artKind).
enum { CONFIG_ART_BOX = 0, CONFIG_ART_BOX3D, CONFIG_ART_SNAP, CONFIG_ART_TITLE, CONFIG_ART_LOGO, CONFIG_ART_CART, CONFIG_ART_COUNT };

// The folders of Config::path, and each one's file key.
enum { CONFIG_PATH_ROMS = 0, CONFIG_PATH_MUSIC, CONFIG_PATH_SOUNDS, CONFIG_PATH_WALLS, CONFIG_PATH_SAVES, CONFIG_PATH_SHOTS, CONFIG_PATH_TEXTURES,
       CONFIG_PATH_COUNT };
// The folder in use for `which`: the one chosen, else the usual one on `drive`
// ("game", or "cache" in Xenia for saves and screenshots), as "drive:\name".
const char *ConfigPath(const Config *c, int which, const char *drive);

// Writes the keys the menu edits (cpu, hle, audioms, showfps, the graphics
// keys, the controls, and lastrom and lang when `withLastRom`). Returns 0 on failure.
int ConfigWriteMenuKeys(const Config *c, const char *path, int withLastRom);
// Sets lang= in the menu's settings file (the other lines stay; the file is
// made when missing). Returns 0 on failure.
int ConfigWriteLang(const char *path, const char *code);
// One key=value line of a settings file the menu wrote: replaced, or added; the other lines kept. 1 when written.
int ConfigWriteKey(const char *path, const char *key, const char *value);

#endif
