// Debug jumps for the headless runner, compiled with sa3's own headers
// (tools/host/build.sh). Called between frames, outside the task loop.
#include "global.h"
#include "core.h"
#include "task.h"
#include "game/sa3/stage/stage.h"
#include "game/shared/stage/player.h"

extern void sub_8001E58(void);
extern void sub_8003D2C(void);
extern void sub_80B1AF4(s16 character, s16 zone, u8 collectedEmeralds);

// What the game does on entering a Special Stage (code_1_3.c), for zone 0-6.
void HostDebug_StartSpecialStage(int zone)
{
    Player *p;

    sub_8001E58();
    sub_8003D2C();
    TasksDestroyAll();
    PAUSE_BACKGROUNDS_QUEUE();
    gBgSpritesCount = 0;
    PAUSE_GRAPHICS_QUEUE();
    gStageData.unkD = 0;
    p = &gPlayers[gStageData.playerIndex];
    sub_80B1AF4(p->charFlags.character, zone, 0);
}
