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
// The wide view: in each zone's hub, all acts, the hub with the zone warps,
// the enemies bonus game and the bosses of Zones 2-5 (other bosses, the capsule bonus
// game, Special Stages, menus and cutscenes stay at the GBA's size).
// Toggled with X (port/3ds/main.c): from the next area on.

#include "global.h"
#include "constants/zones.h"
#include "game/game.h"
#include "port.h"

int gPortDisplayWidth = 240, gPortDisplayHeight = 160;
unsigned char gPortWideView;
// Where a scene laid out for the GBA's screen is drawn in the wide view
// (centered: Port_ChooseCenteredSceneView), added to sprites' positions by
// DisplaySprite (sprite.c). 0 in every other view.
int gPortSceneOffsetX, gPortSceneOffsetY;

static bool8 sWideWanted = TRUE;

static void SetView(bool8 wide)
{
    gPortWideView = wide;
    gPortDisplayWidth = wide ? DISPLAY_WIDTH_MAX : 240;
    gPortDisplayHeight = wide ? DISPLAY_HEIGHT_MAX : 160;
    gPortSceneOffsetX = gPortSceneOffsetY = 0;
}

void Port_ResetView(void) { SetView(FALSE); }

static bool8 WideArea(int zone, int act, int gameMode)
{
    if (GAME_MODE_IS_MULTI_PLAYER(gameMode)) {
        return FALSE;
    }
    if (zone == ZONE_1 && act == 1) {
        return TRUE; // (the hub with the zone warps)
    }
    if (zone > ZONE_7) {
        return FALSE;
    }
    switch (act) {
        case ACT_HUB:
        case ACT_1:
        case ACT_2:
        case ACT_3:
        case ACT_BONUS_ENEMIES:
        case ACT_BONUS_CAPSULE:
            return TRUE;
        case ACT_BOSS:
            return zone <= ZONE_6; // (Zone 7's boss, the final ones and the extra one stay GBA-sized)
        default:
            return FALSE;
    }
}

void Port_ChooseStageView(int zone, int act, int gameMode)
{
    SetView(sWideWanted && WideArea(zone, act, gameMode));
}

// A scene that keeps the GBA's layout, centered in the wide view (the boss
// clear scene: code_1_3.c), unless that isn't wanted or it's multiplayer
void Port_ChooseCenteredSceneView(int gameMode)
{
    SetView(sWideWanted && !GAME_MODE_IS_MULTI_PLAYER(gameMode));
    gPortSceneOffsetX = (gPortDisplayWidth - 240) / 2;
    gPortSceneOffsetY = (gPortDisplayHeight - 160) / 2;
}

void Port_ClearSceneOffset(void) { gPortSceneOffsetX = gPortSceneOffsetY = 0; }

bool Port_ToggleWideView(void)
{
    sWideWanted = !sWideWanted;
    return sWideWanted;
}

bool Port_WideViewWanted(void) { return sWideWanted; }
bool Port_WideViewOn(void) { return gPortWideView != 0; }
