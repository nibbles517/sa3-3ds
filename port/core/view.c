// The size of the game's screen: the GBA's 240x160, or the 3DS top screen's
// 400x240 (the wide view) in some areas.
//
// sa3's portable build has the size compiled in (DISPLAY_WIDTH/HEIGHT); for
// sa3-3ds they are these variables (patches/sa3.patch, gba/defines.h). The
// size only changes while nothing of the game is on screen: everything is
// set back to the GBA's when all tasks are destroyed (task.c, between any two
// screens), and a stage picks its own when it starts (game_over.c,
// sub_80026BC), before it creates anything that places itself by the size.
//
// The wide view: in every single-player area of a stage (hubs, acts, bosses,
// bonus games, the Chao Playground, the final zones); multiplayer stays at
// the GBA's size.
// Toggled with X (port/3ds/main.c): from the next area on.

#include <string.h>

#include "global.h"
#include "constants/zones.h"
#include "game/game.h"
#include "port.h"

int gPortDisplayWidth = 240, gPortDisplayHeight = 160;
unsigned char gPortWideView;
// The wide view's width: the 3DS top screen's 400, or Fit's 320 (the
// Settings' screen size: code_0_0.c), drawn in the middle of the screen with
// black at its sides. The framed view's picture is centered in it.
int gPortViewW = DISPLAY_WIDTH_MAX;
// The letterboxed wide view: 400x168 (the game's lines, ending where the
// GBA's 160 would end centred, line 200; the wide view's 240 drawn with black
// above and below them, but for the stage's HUD there:
// stage_ui.c, ppu_frame.c). Only Cyber Track's boss, whose arena is laid out
// for the GBA's height.
unsigned char gPortLetterbox;
// While set, DisplaySprite keeps sprites up to 40 lines past the game's top
// and bottom (the HUD in the letterboxed view: stage_ui.c, sprite.c)
unsigned char gPortHudOutside;
// The framed view: wherever the game keeps the GBA's size (menus, cutscenes,
// Special Stages...) while the wide view is wanted, its picture is drawn in
// the middle of the wide screen with its backgrounds, sprites and windows
// carried on past the GBA screen's edges (ppu_frame.c, pmd/ppu.c); the game
// itself still has the GBA's size. Not in multiplayer stages (their level
// maps are drawn only as far as the GBA screen).
unsigned char gPortFramedView = 1;
int gPortFramedOy = -1;
// ... a thin picture frame drawn around a part of the GBA screen (x, y, w, h)
// while set (a picture with black around it: the credits')
unsigned char gPortFramedDecor;
short gPortFramedDecorRect[4];
unsigned short gPortFramedDecorCnt; // (... while BG0 is on with this BG0CNT: the picture's)
// ... a part of the GBA screen (x, y, w, h) drawn this many times as big in
// the middle of the wide screen while BG0CNT is gPortFramedZoomCnt (the
// credits' pictures)
unsigned char gPortFramedZoom;
short gPortFramedZoomRect[4];
unsigned short gPortFramedZoomCnt;
// Where a scene laid out for the GBA's screen is drawn in the wide view
// (centered: Port_ChooseCenteredSceneView), added to sprites' positions by
// DisplaySprite (sprite.c). 0 in every other view.
int gPortSceneOffsetX, gPortSceneOffsetY;
short gPortSprMarginX; // (DisplaySprite: sprites kept past the screen's sides, gba/defines.h)
int gPortHoldFrames; // (frames not drawn: the last one shown again; ppu_frame.c)
unsigned int gPortSceneCuts; // (sa3-3ds: scenes cut, TasksDestroyAll: camera.c, Port_BgWideMirror)
void Port_HoldFrame(void) { gPortHoldFrames = 3; gPortSceneCuts++; } // (the next scene's first frames: often still setting up)
// sa3-3ds: the Settings' screen: 0 the game on the top screen, 1 on the bottom one (the 3DS backend's: main.c,
// ScreenFollow); and the whole picture darkened, 0-16, as the game switches it (options_menu.c)
uint8_t gPortScreenBottom;
int gPortScreenDim;
int gPortBlackFrames; // (frames drawn wholly black: a scene's first frame, drawn before its registers are latched; ppu_frame.c)
// The framed view: the area past the GBA screen filled with its backdrop's
// colour, with the colour effect (a fade of a screen with nothing in it yet
// across the whole wide screen: ppu_frame.c). Set again by each scene.
unsigned char gPortFramedFill;
// The framed view: BG2's affine registers for the wide screen's lines past
// the GBA screen's (above and below it), while gPortFramedBg2LinesOn (set by
// the game each frame: the Special Stage's floor and sky; ppu_frame.c)
struct PortAffineLine gPortFramedBg2Lines[DISPLAY_HEIGHT_MAX];
extern unsigned char gPortFramedBg2LinesOn; // (defined in pmd/ppu.c, which reads it)

static bool8 sWideWanted = TRUE;

static void SetView(bool8 wide)
{
    gPortWideView = wide;
    gPortLetterbox = 0;
    gPortFramedView = !wide && sWideWanted;
    memset(gPortFramedBg, PORT_FRAME_CLIP, sizeof(gPortFramedBg));
    memset(gPortFramedBgCopy, 0, sizeof(gPortFramedBgCopy));
    memset(gPortFramedBgClipAbove, 0, sizeof(gPortFramedBgClipAbove));
    gPortFramedAffineSplit[0] = gPortFramedAffineSplit[1] = 0;
    gPortFramedOy = -1;
    gPortFramedDecor = 0;
    gPortFramedZoom = 0;
    gPortFramedFill = 0;
    gPortFramedBg2LinesOn = 0;
    gPortDisplayWidth = wide ? gPortViewW : 240;
    gPortDisplayHeight = wide ? DISPLAY_HEIGHT_MAX : 160;
    gPortSceneOffsetX = gPortSceneOffsetY = 0;
    Port_ClearWin0X();
    memset(gPortBgLineEnd, 0, sizeof(gPortBgLineEnd));
    gPortMode1Bg3 = 0;
}

void Port_ResetView(void) { SetView(FALSE); }

static bool8 WideArea(int zone, int act, int gameMode) // (zone, act: every one is wide now)
{
    if (GAME_MODE_IS_MULTI_PLAYER(gameMode)) {
        return FALSE;
    }
    return TRUE;
}

void Port_ChooseStageView(int zone, int act, int gameMode)
{
    SetView(sWideWanted && WideArea(zone, act, gameMode));
    if (gPortWideView && (zone == ZONE_6) && (act == ACT_BOSS)) {
        gPortLetterbox = 1;
        gPortDisplayHeight = 168; // (Eggman's balls at their highest: boss_6.c)
    }
    if (GAME_MODE_IS_MULTI_PLAYER(gameMode)) {
        gPortFramedView = FALSE;
    }
}

// A scene that keeps the GBA's layout, centered in the wide view (the boss
// clear scene: code_1_3.c), unless that isn't wanted or it's multiplayer
void Port_ChooseCenteredSceneView(int gameMode)
{
    SetView(sWideWanted && !GAME_MODE_IS_MULTI_PLAYER(gameMode));
    gPortSceneOffsetX = (gPortDisplayWidth - 240) / 2;
    gPortSceneOffsetY = (gPortDisplayHeight - 160) / 2;
}

// The framed view turned off (on: 0) and on again within a scene: the
// Special Stage's play at the GBA's size (its rings and objects are laid out
// for the GBA's screen, its floor carried on past it showed them appearing
// from nowhere), its "SPECIAL STAGE!" and results framed (special_stage.c)
void Port_FramedPictureOff(int off)
{
    if (gPortWideView)
        return;
    gPortFramedView = !off && sWideWanted;
}

void Port_ClearSceneOffset(void) { gPortSceneOffsetX = gPortSceneOffsetY = 0; }

bool Port_ToggleWideView(void)
{
    sWideWanted = !sWideWanted;
    return sWideWanted;
}

bool Port_WideViewWanted(void) { return sWideWanted; }
void Port_SetFitView(int fit) { gPortViewW = fit ? 320 : DISPLAY_WIDTH_MAX; } // (from the next area on, as Port_SetWideViewWanted)
void Port_SetWideViewWanted(int wide) { sWideWanted = wide ? TRUE : FALSE; } // (from the next area on: the Settings' screen size, code_0_0.c)
bool Port_WideViewOn(void) { return gPortWideView != 0 || gPortFramedView != 0; }
