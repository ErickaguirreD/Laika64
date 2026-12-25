// LAIKA 64 - front-end menus (Xbox 360): a generic list panel, the ROM
// browser shown at start-up and the settings screen.
#ifndef XB_MENU_H
#define XB_MENU_H

#include <xtl.h>

#include "xb_config.h"

#define UI_MENU_MAX 24

struct UiMenu
{
    char title[128];
    char label[UI_MENU_MAX][96];   // UTF-8 (xb_lang.h)
    char value[UI_MENU_MAX][64];   // shown right-aligned ("< 250 ms >"), empty for actions
    int count, sel;
    char footer[192];
    int page;                      // UI_PAGE_*: how UiMenuDraw shows it
    unsigned char icon[UI_MENU_MAX];   // UI_ICON_*: a small white symbol left of the label (0: none)
    float rowMax;                  // the side bar's row height at most (0: 48)
};
enum { UI_PAGE_LIST = 0, UI_PAGE_CONTROLS, UI_PAGE_VOLUME, UI_PAGE_CALIB, UI_PAGE_FX, UI_PAGE_WALL, UI_PAGE_BORDER, UI_PAGE_PERF, UI_PAGE_HOTKEYS, UI_PAGE_EDGES, UI_PAGE_RUMBLE };
enum { UI_ICON_NONE = 0, UI_ICON_SYSTEM, UI_ICON_GRAPHICS, UI_ICON_SCREEN, UI_ICON_SOUND, UI_ICON_CONTROLS,
       UI_ICON_INTERFACE, UI_ICON_SAVE, UI_ICON_PLAY, UI_ICON_STATES, UI_ICON_GEAR, UI_ICON_RESET, UI_ICON_LIST,
       UI_ICON_POWER, UI_ICON_SLOT, UI_ICON_LOAD, UI_ICON_BATTERY, UI_ICON_SLIDERS, UI_ICON_TEXTURE, UI_ICON_HD,
       UI_ICON_SMOOTH, UI_ICON_SHARP, UI_ICON_BLUR, UI_ICON_CHART, UI_ICON_STRETCH, UI_ICON_CROSSHAIR, UI_ICON_SUN,
       UI_ICON_VSYNC, UI_ICON_EYE, UI_ICON_SCANLINES, UI_ICON_FRAME, UI_ICON_ARROWS_H, UI_ICON_ARROWS_V, UI_ICON_CLOCK,
       UI_ICON_PALETTE, UI_ICON_GLOBE, UI_ICON_LAYOUT, UI_ICON_MUSIC, UI_ICON_SPEAKERS, UI_ICON_PLUS, UI_ICON_TRASH, UI_ICON_INFO,
       UI_ICON_FRIENDS, UI_ICON_CHAT, UI_ICON_PERSON, UI_ICON_PLANE, UI_ICON_HEART, UI_ICON_TROPHY };
// Sets the icons of a menu's rows in order (n of them, from row 0).
void UiMenuIcons(UiMenu *m, const unsigned char *icons, int n);

void UiMenuClear(UiMenu *m, const char *title, const char *footer);
// The frame in reserve the game being played has from its profile when left to it (main.cpp; 0 in the ROM list).
int FrameReserveAuto(void);
// A game just left: its time added to the ROM list's "Most played" (<drive>:\config\playtime.txt).
void PlaytimeAdd(const char *romPath, int seconds);
int UiMenuAdd(UiMenu *m, const char *label, const char *value);   // returns the item's index
// A side bar down the left over whatever is on the target (the frozen game frame in game).
void UiMenuDraw(const UiMenu *m);   // between UiBegin and UiEnd
// After UiMenuDraw: a picture under its rows, framed like the selected cover
// (the States page's slot picture); NULL tex: an empty box with emptyText.
void UiMenuThumb(const UiMenu *m, IDirect3DTexture9 *tex, const char *emptyText);
// The pause menu's main page, under its rows: "NOW PLAYING", the game's name
// and its picture (tex NULL: the name alone), framed like the selected cover.
void UiMenuNowPlaying(const UiMenu *m, IDirect3DTexture9 *tex, int texW, int texH, const char *title, int box);
// The game's name for it (its title in the game information, else the file's
// name as the list shows it) and its picture (RGBA, free() it; NULL when none).
void NowPlayingLoad(const char *romPath, char *title, int titleSize, u8 **rgba, int *w, int *h, int *box);   // box: it is the game's box (3D then)
// Up/down move the selection (wrapping).
void UiMenuNavigate(UiMenu *m, WORD down);
// A button was pressed on the selected row: its highlight shows it for a moment.
void UiMenuPress(void);
// A yes/no question over what is drawn (the in-game menu's): `title` (T_*, -1:
// none), the question and its prompts, centred. Between UiBegin and UiEnd.
void UiConfirmDraw(int title, int question, int footer);
// A game's pause menu (main.cpp): leaving to the dashboard asked by Laika, angry, as in the main menu. Called each
// frame with `open` while the question is up (her pictures loaded as it opens, freed once it closes).
void UiQuitLaikaDraw(IDirect3DDevice9 *dev, int open);
// A game's pause menu's Back to online (its online game ended: the player put out, the connection lost): the ROM
// list, as the game ends, opens Online play.
void UiRequestOnline(void);
// The online players' avatars and countries' flags, for a game's pause menu (its Players online page): loaded as it
// opens, freed as it closes. UiOnlineFlag: the flag of a country's code at x (its middle at cy, h high), its width.
void UiOnlinePicsLoad(IDirect3DDevice9 *dev);
// The menus' icons (UI_ICON_*), and the selection's colour as the player chose it (dark 0: its light one).
void UiIcon(int icon, float cx, float cy, D3DCOLOR c);
// The panels' border glow as the player chose it (Interface > Borders), round a panel about to be drawn (UiPanel).
void UiEdgeGlow(float x, float y, float w, float h, float r);
// The game running, for Settings' pages in it (their side bar's header): its box (or picture), its name, a hack.
void UiSetGameHeader(IDirect3DTexture9 *tex, int w, int h, const char *title, int hack);
// The Settings page's row `i`: what its section holds now; what a row (by its label) is for ("": nothing said).
const char *UiSettingsSub(int i);
const char *UiRowDesc(const char *label);
D3DCOLOR UiSelColor(int dark, int alpha);
void UiOnlinePicsFree(IDirect3DDevice9 *dev);
void UiOnlineAvatar(float cx, float cy, float r, int avatar, const char *tag);
float UiOnlineFlag(float x, float cy, float h, const char *country);

// ---- Settings (cpu, hle, audio margin, FPS display, the Graphics and Controls pages) ----
enum { SET_NONE = 0, SET_CHANGED, SET_BACK, SET_SAVE_ALL, SET_SAVE_GAME, SET_ART_ASK, SET_LANGUAGE, SET_PREVIEW, SET_SAVER, SET_WIZARD, SET_PICK_PATH, SET_EXPLORER, SET_ABOUT,
       SET_PATH_RESET, SET_HIRES_DL, SET_HIRES_PNG, SET_HIRES_HUB, SET_REPORT, SET_ONLINE, SET_SS_ACCOUNT, SET_UPDATE };
// A question with a few answers in a list: D-pad (or the left stick) up/down, A picks one; B
// returns -1 when `canSkip` (else B does nothing). `text` may be "" (no paragraph).
int ChoiceScreen(IDirect3DDevice9 *dev, const char *title, const char *text, const char *const *labels, int n, int sel,
                 const char *footer, int canSkip);
// "How did the game run?" and, with "Bad", what went wrong (B skips): *vote and *reason get the
// statistics form's words ("" when not answered). Returns 0 when the first question was skipped.
int VoteScreen(IDirect3DDevice9 *dev, const char *game, const char **vote, const char **reason);
// Fills the menu from *c; `perGame` adds "Save for this game".
void SettingsBuild(UiMenu *m, const Config *c, int perGame);
// Applies one input to *c and the menu; returns SET_*. The Language row
// changes the language at once (and keeps it in the file given to
// SettingsSetLangFile); from the ROM list, A on it returns SET_LANGUAGE (the
// list with the flags).
int SettingsInput(UiMenu *m, Config *c, int perGame, WORD down);
// The performance box's place, text size and colour, opacity, from *c (UiSetPerfStyle).
void PerfStyleApply(const Config *c);
// The menu settings file where a language change is kept (lang=); "" for none.
void SettingsSetLangFile(const char *path);
// The game is played online: the settings that would set this console apart are not shown.
void SettingsSetOnline(int on);
// The game played has a native 16:9 (h64_game_widescreen): 1, 0 not (no "Native 16:9" row), -1 no game;
// `hintText`: the text (T_*) on that row for this game.
void SettingsSetWsGame(int ws, int hintText);
// The Controls page alone, from an online game's window (over the running game: nobody's game stops): its buttons
// only - no calibration, screenshot combo or vibration. Then SettingsInput and UiMenuDraw each frame; B leaves its page.
void ControlsOnlineOpen(UiMenu *m, Config *c);

// A folder chosen among the drives' (game:, Hdd1:, Usb0: ...), opened at `start`: 1 and its
// path in `out` ("Usb0:\\Games\\N64") when one is taken (Y), 0 when left (B).
int FolderPicker(IDirect3DDevice9 *dev, const char *start, char *out, int outSize);

// ---- Welcome ----
// The first start: the LAIKA 64 logo (`splash`), then a short set-up
// (language, controller, picture, colour, borders and panels, wallpaper,
// background effect; Y skips it) into *c - the menu's settings, to be
// written by the caller. System > Setup assistant opens it without the logo.
void WelcomeScreen(IDirect3DDevice9 *dev, Config *c, int splash);
// The goodbye before the dashboard: the stars, the logo shrinking away into them.
void OutroScreen(IDirect3DDevice9 *dev);

// ---- Language ----
// The list of languages with their flags, full screen: returns the language
// chosen with A (LANG_*), or -1 when B leaves it (never on the first start,
// `firstStart`, where a language must be chosen). Starts on `initial`.
int LanguageScreen(IDirect3DDevice9 *dev, int initial, int firstStart);
// Checks (ini langauto=): the list confirms its selection by itself after `ms` ms (0: never).
void LanguageScreenAuto(int ms);

// Reads a ROM file, or the first N64 ROM inside a .zip. Returns a malloc'd
// buffer, or NULL.
u8 *RomFileLoad(const char *path, u32 *size);

// The header of a ROM file (plain or zipped) in *rom (free with h64_rom_free).
// Returns the ROM size, 0 when it is not an N64 ROM. Any thread.
struct H64Rom;
u32 RomReadHeader(const char *path, H64Rom *rom);

// The game's save/profile folder name (h64_save_folder_name) from the ROM
// file's header. Returns 0 when the file is not an N64 ROM.
int RomFolderName(const char *path, char *out, size_t size);

// ---- About ----
// The credits panel (centred, over a veil), and a full screen showing it until B.
void AboutDraw(void);   // between UiBegin and UiEnd
// The About page's buttons: LB/RB (and left/right) its tabs (About, Credits); 1 when it closes (B).
int AboutInput(WORD down);
void AboutScreen(IDirect3DDevice9 *dev);

// ---- Hi-res texture packs (a game can have more than one .hts) ----
#define HIRES_PACKS_MAX 8
// Lists game:\hires_texture\<romName>\*.hts into a shared, static list the
// pause menu's HD textures page reads from. Call whenever the ROM in
// context changes: the browser's selection (rom_details) and HiresOpen
// (main.cpp, at launch) both call this, so the picker always matches
// whichever ROM is selected or running. Cheap - just a directory listing,
// no file is opened.
// A game whose folder holds no .hts (a hack, another region) takes another game's: the one
// its folder's link.txt names (Details > HD textures > Use another game's pack; "-": none),
// else the one of its cartridge code (`code`, the header's "NKTE": the original game, its
// pack used as it is - no file copied); else the original game whose name the ROM's file name
// (`romPath`) or its "hack of" name (game information) holds: "Mario Kart 64 Amped" -> MARIOKART64.
// HiresPackSource says where the packs came from.
void HiresScanPacks(const char *romName, const char *code = NULL, const char *romPath = NULL);
enum { HSRC_NONE = 0, HSRC_OWN, HSRC_LINK, HSRC_AUTO };
int HiresPackSource(void);
const char *HiresPackFolder(void);   // the folder (its name) the packs are in: the game's own or the other game's
// The game's pack in use as active.txt says it (1: its file in `file`; -1: none, HD off for it;
// 0: not chosen): its own folder's, then (another game's packs) that folder's.
int HiresActiveFor(char *file, size_t size);
// The HD pack an online game uses (the same on every console; Smash Remix's and Mario Kart 64's chosen): 1 when the
// game (`romName`, its header's; `code` and `romPath` as for HiresScanPacks) has one, its title, author and .hts file
// name, and whether this console has it where the game looks for its packs.
int MenuOnlineHdPack(const char *romName, const char *code, const char *romPath, const char **title, const char **author,
                     char *file, size_t fileSize, int *installed);
int HiresPackCount(void);
const char *HiresPackName(int i);   // i: 0..HiresPackCount()-1, just the .hts file name
const char *HiresPackPath(int i);   // the full <textures folder>\<rom>\... path, to open it
// The pause menu's HD textures page: pack k's authors when the catalog knows it (else NULL),
// the pack in use (-1: off), and choosing one (-1: off; its active.txt and the game's profile).
const char *HiresPackAuthor(int k);
int HiresActiveIndex(const Config *c);
void HiresSelect(Config *c, int k);
// The folder the packs are in (Settings > Paths > Textures; game:\hires_texture by default).
void HiresSetFolder(const char *folder);

// A preview of the pack in use (Config::hiTex/hiTexFile):
// one representative texture, decoded from the pack itself (packs carry no
// preview image of their own). Same split as the About panel: the ROM browser
// (which has its own IDirect3DDevice9*) uses the blocking HiresPreviewScreen;
// in-game (no dev of its own outside the renderer's overlay hook, which does
// not carry a Config*) calls HiresPreviewOpen once (when Y opens it) then sets
// a flag and calls HiresPreviewDraw() from the overlay hook - see main.cpp.
void HiresPreviewOpen(const Config *c);   // remembers which pack to show; decodes lazily on first draw
void HiresPreviewDraw(IDirect3DDevice9 *dev);   // between UiBegin and UiEnd
void HiresPreviewScreen(IDirect3DDevice9 *dev, const Config *c);

// ---- Skins (logo, background, menu music - see xb_ui.h and xb_audio.h) ----
#define SKINS_MAX 8
// Lists the folders under game:\skins\* into a shared, static list the
// Interface > Skins settings row reads from. Call once before that page is
// shown (settings_skins) - cheap, just a directory listing.
void SkinScan(void);
int SkinCount(void);
const char *SkinName(int i);   // i: 0..SkinCount()-1, just the folder name (also Config::skinName)

// ---- Low battery warning ----
// Every few seconds, when Config::batteryWarn is on: 1 with `msg` ("Controller
// 2: battery low") when a wireless controller is at or under that percent
// (said again after a few minutes while it stays low), else 0.
int BatteryCheck(const Config *c, char *msg, int size);

// ---- Rumble ----
// main.cpp: the menus set the controllers' motors themselves; the game's Rumble Pak sends its own again next frame.
void RumbleForget(void);
void MenuInGame(int on);
void MenuOnlineGameName(const char *romPath, u32 crc1, u32 crc2, char *out, size_t size);   // online play's name of a game (a hack's with its version)
int MenuTakeResume(void);   // main.cpp, as a game starts: the state slot to load (the main menu's "Continue"), once; 0 none   // main.cpp: a game runs (the right stick is the game's: no music volume or track then)
void OnlineGameAvatar(float cx, float cy, float r, int avatar, const char *tag);   // between UiBegin and UiEnd
void AppBeforeRelaunch(void);   // main.cpp: before XLaunchNewImage of the new version (the updater): the log and stats closed

// ---- ROM browser ----
// Lists game:\roms\ (.z64 .n64 .v64 .zip). Returns 1 with the chosen path, 0 when
// the user leaves to the dashboard. Y opens the settings for all games,
// saved to `settingsPath` (also where the last selection is kept).
int RomBrowser(IDirect3DDevice9 *dev, Config *c, const char *settingsPath, char *path, size_t pathSize);
// A game played: its time (seconds), once more, online or not - the detailed view's "Your activity" (playtime.txt
// beside settingsPath). Under 10 seconds: not counted (it did not start).
void PlayStatsAdd(const char *settingsPath, const char *romPath, int seconds, int online);

// ---- The on-screen keyboard (the online play's names, codes and chats; main.cpp's quick chat) ----
// The D-pad moves over the keys, A types, X deletes, Y changes the case (RB a space in a message);
// kbd_input returns 1 when START takes the text (minLen characters at least).
enum { KBD_NAME = 0, KBD_DIGITS, KBD_CHAT };
struct OnlineKbd
{
    char *out;
    int minLen, maxLen, mode, row, col, lower;
    int emoji;   // a message's keyboard (KBD_CHAT) showing the emojis instead of the letters (kbd_toggle_emoji: LT)
    int enter;   // Enter pressed on the Chatpad (12-25): the caller sends, as with RT, and clears it
};
void kbd_toggle_emoji(OnlineKbd *k);
// The keys, keyW x keyH each (a message's space bar six wide), centred on cx from y; kbd_draw_keys: square ones.
void kbd_draw_keys_wh(const OnlineKbd *k, float cx, float y, float keyW, float keyH, float gap);
// A message's keyboard's two tabs (ABC, the emojis) from (x, cy), the one shown lit; its width.
float kbd_draw_tabs(const OnlineKbd *k, float x, float cy);
// The emojis of the online chats (xb_emojis.h, main.cpp): each one's picture (made when first wanted), how many.
IDirect3DTexture9 *EmojiTex(int k);
int EmojiCount(void);
// An emoji drawn s x s from (x, y): its animation (xb_emojis_anim.h: Fluent Emoji Animated) when it has one, else its
// picture (EmojiTex); colour's alpha applied. How many emojis there are in all (3.6: 22; xb_emojis.h's 14 first).
void EmojiDraw(int k, float x, float y, float s, D3DCOLOR color);
int EmojiAllCount(void);
// A message's text with its emojis in it ("@eNN": two digits; a message "@eN" alone: that emoji), from x on cy, words
// wrapped at maxW over maxLines lines 1.35 x size apart (the last one cut with "..." when more is left). draw 0: only
// measured. Returns the lines; *widest (or NULL) the widest one's width.
int RichText(int font, float size, float x, float cy, float maxW, int maxLines, D3DCOLOR color, const char *text, int draw, float *widest);
void kbd_init(OnlineKbd *k, char *out, int minLen, int maxLen, int mode);
int kbd_input(OnlineKbd *k, WORD down);
void kbd_draw_text(const OnlineKbd *k, float cx, float y, float w, float h, float size);   // between UiBegin and UiEnd
void kbd_draw_keys(const OnlineKbd *k, float cx, float y, float key, float gap);

#endif
