// Debug jumps for the headless runner, compiled with sa3's own headers
// (tools/host/build.sh). Called between frames, outside the task loop.
#include <stdio.h>
#include <stdlib.h>
#include "global.h"
#include "core.h"
#include "task.h"
#include "game/sa3/stage/stage.h"
#include "game/shared/stage/player.h"
#include "game/shared/stage/player_callbacks.h"
#include "constants/zones.h"
#include "game/shared/stage/entity.h"
#include "game/shared/stage/camera.h"

extern void sub_8001E58(void);
extern void sub_8003D2C(void);
extern void sub_80B1AF4(s16 character, s16 zone, u8 collectedEmeralds);
#include "game/shared/stage/intro.h"

// What code_1_3.c does after the final boss: the cutscene before the credits
// (which 1: the true ending, after the Extra Boss)
extern void CreatePreCreditsCutscene(u8);
void HostDebug_StartEnding(int which)
{
    sub_8003D2C();
    TasksDestroyAll();
    PAUSE_BACKGROUNDS_QUEUE();
    gBgSpritesCount = 0;
    PAUSE_GRAPHICS_QUEUE();
    CreatePreCreditsCutscene((u8)which);
}

// What a zone's warp to Route 99 does (code_1_3.c's Task_Fade_80569B4)
extern void sub_8003D04(u8 zone);
extern void sub_8056168(void);
void HostDebug_StartWarpHub(int zone)
{
    if (zone < 0) { // (-1: with the fade a zone hub's warp ring starts: sub_800EAEC; -2: two of them, as
                    //  when both players reach the ring)
        sub_8056168();
        if (zone == -2)
            sub_8056168();
        return;
    }
    sub_8003D2C();
    TasksDestroyAll();
    PAUSE_BACKGROUNDS_QUEUE();
    gBgSpritesCount = 0;
    PAUSE_GRAPHICS_QUEUE();
    gStageData.warpId = 1;
    sub_8003D04((u8)zone);
}

// WarpToMap as the game calls it from a stage (code_1_3.c: Altar Emerald to
// Nonaggression is level 72)
extern void WarpToMap(s16 level, s16 warpId);
void HostDebug_WarpToMap(int level)
{
    sub_8003D2C();
    TasksDestroyAll();
    PAUSE_BACKGROUNDS_QUEUE();
    gBgSpritesCount = 0;
    PAUSE_GRAPHICS_QUEUE();
    gStageData.unkBA = 0;
    WarpToMap((s16)level, 0);
}

// The opening shown when a new save is made (new_game_opening.c)
extern void CreateNewGamesaveOpening(void);
void HostDebug_StartNewGameOpening(void) // (from a menu: not in a stage)
{
    TasksDestroyAll();
    PAUSE_BACKGROUNDS_QUEUE();
    gBgSpritesCount = 0;
    PAUSE_GRAPHICS_QUEUE();
    CreateNewGamesaveOpening();
}

// The game's intro, as after a Game Over (game_over.c: LaunchGameIntro)
extern void LaunchGameIntro(void);
void HostDebug_StartIntro(void)
{
    TasksDestroyAll();
    PAUSE_BACKGROUNDS_QUEUE();
    gBgSpritesCount = 0;
    PAUSE_GRAPHICS_QUEUE();
    LaunchGameIntro();
}

// What a boss act's goal ring does (goal_ring_impl.c): the boss clear scene
extern void sub_8053128(s16 character1, s16 character2);
void HostDebug_StartBossClear(void)
{
    Player *p = &gPlayers[gStageData.playerIndex];
    Player *p2 = &gPlayers[p->charFlags.partnerIndex];
    s16 character1 = p->charFlags.character, character2 = p2->charFlags.character;

    sub_8003D2C();
    TasksDestroyAll();
    PAUSE_BACKGROUNDS_QUEUE();
    gBgSpritesCount = 0;
    PAUSE_GRAPHICS_QUEUE();
    sub_8053128(character1, character2);
}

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

// What a zone warp does (zone_warp.c), for any zone's hub (act 2); other acts
// (constants/zones.h: 3-5 acts 1-3, 7 the boss) as an Act Ring does, from a
// stage already running (jump to the zone's hub first).
void HostDebug_StartStage(int zone, int act)
{
    if (act != ACT_HUB) {
        // What an Act Ring does (act_ring.c): needs a stage running, e.g. a hub
        gStageData.zone = zone;
        gStageData.nextMapIndex = LEVEL_INDEX(zone, act);
        gStageData.unkC = 0;
        gStageData.warpId = 0; // (an act's start: a hub's warp number is past its spawn points)
        SetPlayerCallback(&gPlayers[gStageData.playerIndex], Player_800AD24);
        return;
    }
    gStageData.zone = zone;
    gStageData.act = act;
    gStageData.currentLevel = LEVEL_INDEX(zone, act);
    gStageData.nextMapIndex = LEVEL_INDEX(zone, act);
    gStageData.unkC = 0;
    sub_8003D2C();
    TasksDestroyAll();
    PAUSE_BACKGROUNDS_QUEUE();
    gBgSpritesCount = 0;
    PAUSE_GRAPHICS_QUEUE();
    StageIntro_ShowZoneName(gStageData.zone, 0, 0);
}

// Every interactable placed in a level (zone * 10 + act): its type (the index
// into gSpriteInits_Interactables, entities_manager.c) and world position.
extern const RLCompressed *const gSpritePosData_interactables[];
extern const RLCompressed *const gSpritePosData_enemies[];
static void ListEntities(const RLCompressed *rl, const char *kind);

void HostDebug_ListInteractables(int level)
{
    ListEntities(gSpritePosData_interactables[level], "interactable");
    ListEntities(gSpritePosData_enemies[level], "enemy");
}

static void ListEntities(const RLCompressed *rl, const char *kind)
{
    u32 *buf = malloc(rl->size), *data;
    u32 regionsX, regionsY, rx, ry;

    RLUnCompWram(rl, buf);
    regionsX = buf[1]; // (buf[0]: the size)
    regionsY = buf[2];
    data = buf + 3;
    for (ry = 0; ry < regionsY; ry++) {
        for (rx = 0; rx < regionsX; rx++) {
            u32 start = data[regionsX * ry + rx];
            MapEntity *me;
            if (start == 0)
                continue;
            for (me = (MapEntity *)((u8 *)data + start - 8); (s8)me->x != -1; me++) {
                if ((s8)me->x < -2)
                    continue;
                printf("%s %3d at %5u,%5u data %d %d %d %d %d\n", kind, me->index, TO_WORLD_POS(me->x, rx),
                       TO_WORLD_POS(me->y, ry), me->d.sData[0], me->d.sData[1], me->d.sData[2], me->d.sData[3], me->d.sData[4]);
            }
        }
    }
    free(buf);
}

// Puts player 1 (and the camera after it) at a world position.
void HostDebug_MovePlayer(int x, int y)
{
    Player *p = &gPlayers[gStageData.playerIndex];
    p->qWorldX = Q(x);
    p->qWorldY = Q(y);
    p->qSpeedAirX = p->qSpeedAirY = p->qSpeedGround = 0;
    gCamera.x = x - DISPLAY_WIDTH / 2;
    gCamera.y = y - DISPLAY_HEIGHT / 2;
}

// The visible OAM entries (and their whole y for the wide view: sprite.c)
// The display registers and the framed view's modes (port/core/view.c)
void HostDebug_PrintRegs(void)
{
    int b;
    printf("dispcnt %04X wide %d framed %d oy %d zoom %d (%d,%d %dx%d) for cnt %04X decor %d\n", gDispCnt, gPortWideView,
           gPortFramedView, gPortFramedOy, gPortFramedZoom, gPortFramedZoomRect[0], gPortFramedZoomRect[1],
           gPortFramedZoomRect[2], gPortFramedZoomRect[3], gPortFramedZoomCnt, gPortFramedDecor);
    printf("player %d,%d partner %d,%d cam %d,%d unk6A %d level %d\n", I(gPlayers[gStageData.playerIndex].qWorldX),
           I(gPlayers[gStageData.playerIndex].qWorldY), I(gPlayers[gStageData.playerIndex ^ 1].qWorldX),
           I(gPlayers[gStageData.playerIndex ^ 1].qWorldY), gCamera.x, gCamera.y, gCamera.unk6A, gStageData.currentLevel);
    printf("  u50 %d cb %p ms %08x sx %d sy %d cam min %d max %d\n", gCamera.SA2_LABEL(unk50), (void *)gPlayers[gStageData.playerIndex].callback,
           (unsigned)gPlayers[gStageData.playerIndex].moveState, gPlayers[gStageData.playerIndex].qSpeedAirX,
           gPlayers[gStageData.playerIndex].qSpeedAirY, gCamera.minX, gCamera.maxX);
    for (b = 0; b < 4; b++) {
        printf("bg%d cnt %04X scroll %d,%d framed mode %02X for cnt %04X\n", b, gBgCntRegs[b], gBgScrollRegs[b][0],
               gBgScrollRegs[b][1], gPortFramedBg[b], gPortFramedBgCnt[b]);
    }
}

void HostDebug_PrintOam(void)
{
    extern s16 gPortOamY[128];
    int i;
    for (i = 0; i < 128; i++) {
        u16 *o = (u16 *)&((u8 *)OAM)[i * 8];
        if ((o[0] & 0x300) == 0x200)
            continue;
        printf("oam %3d y %3d affine %d shape %d x %3d size %d tile %4d prio %d whole %d\n", i, o[0] & 0xFF, (o[0] >> 8) & 3,
               o[0] >> 14, o[1] & 0x1FF, o[1] >> 14, o[2] & 0x3FF, (o[2] >> 10) & 3, gPortOamY[i]);
    }
}

// The time records screen (time_record_screen.c) as Time Attack (1) or Boss
// Time Attack (2) opens it after the character select: every zone unlocked
#include "game/save.h"
#include "game/game.h"
extern void CreateTimeRecordScreen(u8 arg0);
void HostDebug_StartTimeRecord(int mode)
{
    TasksDestroyAll();
    PAUSE_BACKGROUNDS_QUEUE();
    gBgSpritesCount = 0;
    PAUSE_GRAPHICS_QUEUE();
    LOADED_SAVE->unlockedZones = 9;
    for (int i = 0; i < 9; i++)
        LOADED_SAVE->unlockedStages[i] = 0x3F;
    LOADED_SAVE->unlockFlags |= UNLOCK_FLAG__BOSS_TIME_ATTACK;
    CURRENT_GAME_MODE = mode == 2 ? GAME_MODE_BOSS_TIME_ATTACK : GAME_MODE_TIME_ATTACK;
    gStageData.playerIndex = PLAYER_1; // (as the character select leaves them: Sonic and Tails)
    gPlayers[PLAYER_1].callback = NULL;
    gPlayers[PLAYER_1].charFlags.partnerIndex = 1;
    gPlayers[PLAYER_1].charFlags.character = 0;
    gPlayers[PLAYER_1].charFlags.someIndex = 1;
    gPlayers[PLAYER_2].callback = NULL;
    gPlayers[PLAYER_2].charFlags.partnerIndex = 0;
    gPlayers[PLAYER_2].charFlags.character = 1;
    gPlayers[PLAYER_2].charFlags.someIndex = 2;
    gPlayers[PLAYER_3].callback = NULL;
    gPlayers[PLAYER_3].charFlags.someIndex = 0;
    gPlayers[PLAYER_4].callback = NULL;
    gPlayers[PLAYER_4].charFlags.someIndex = 0;
    CreateTimeRecordScreen((u8)mode);
}

// SA3HOST_WEAKBOSS: Altar Emerald's bosses (Gemerl, then Hyper Eggrobo) down
// to their last hit, for testing what follows their defeat
#include "game/sa3/bosses/gemerl.h"
#include "game/sa3/bosses/boss_extra.h"
extern void TaskDestructor_Gemerl(Task *t);
extern void TaskDestructor_HyperEggRobo(Task *t);
extern void sub_8067590(Gemerl *gemerl);
extern void sub_8068AAC(Gemerl *gemerl);
extern void sub_807F434(void *boss);
void HostDebug_WeakBoss(void) // (each boss, 400 frames after it is made: its last hit)
{
    static Task *seen;
    static TaskDestructor seenDtor;
    static int age;
    Task *t = gStageData.taskBoss;
    if (t == NULL || t != seen || t->dtor != seenDtor) {
        seen = t;
        seenDtor = t ? t->dtor : NULL;
        age = 0;
        return;
    }
    ++age;
    if (t->dtor == TaskDestructor_Gemerl && age == 400) {
        Gemerl *g = TASK_DATA(t);
        g->unk20 = 1;
        g->unk21 = 0;
        printf("weakboss: Gemerl hit\n");
        sub_8068AAC(g);
        sub_8067590(g);
    } else if (t->dtor == TaskDestructor_878_8081D64 && age == 900) { // (Nonaggression: its last hit)
        UltimateGemerl *b = TASK_DATA(t);
        b->lives = 1;
        printf("weakboss: Ultimate Gemerl hit\n");
        sub_878_80854B8(b, 1);
    } else if (t->dtor == TaskDestructor_HyperEggRobo && age == 1500) { // (once in its fight)
        u8 *lives = TASK_DATA(t); // (HyperEggRobo's first field)
        *lives = 1;
        printf("weakboss: Hyper Eggrobo hit\n");
        sub_807F434(TASK_DATA(t));
    }
}

// A Time Attack finish recorded as the game does it (game.c, sub_8000538):
// stage <stage>'s time <frames>, Sonic and Tails
extern void sub_8000538(u16 stageId);
void HostDebug_RecordTime(int stage, int frames)
{
    gStageData.levelTimer = frames;
    gPlayers[PLAYER_1].charFlags.character = 0;
    gPlayers[PLAYER_2].charFlags.character = 1;
    sub_8000538((u16)stage);
}

// The screen telling what was unlocked (sub_80AB120: 1 the Sound Test, 2 ...), as the ending starts it
extern void sub_80AB120(u8 param0);
void HostDebug_Unlock(int n)
{
    TasksDestroyAll();
    PAUSE_BACKGROUNDS_QUEUE();
    gBgSpritesCount = 0;
    PAUSE_GRAPHICS_QUEUE();
    sub_80AB120((u8)n);
}
