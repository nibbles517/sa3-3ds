// A headless backend for sa3-3ds's core on the computer you build on: runs
// the game (built for this computer: tools/host/build.sh) as fast as it can,
// with no window and no sound, following a script of button presses, and
// saves pictures of frames (the 3DS renderer's own output) and frame dumps.
// For finding graphics bugs without a 3DS.
//
// usage: sa3host script.txt [output folder, default: host-out]
// script lines (frames count from 1; '#' starts a comment):
//   <frame> press <keys> [frames, default 6]   keys: A B START SELECT UP DOWN
//                                              LEFT RIGHT L R, joined with +
//   <frame> shot <name>        that frame's picture -> <folder>/<name>.ppm
//   <frame> dump <name>        a frame dump of the next frame -> <name>.bin
//   <frame> stage <zone> [act] jump to a zone (0-7) and act (default 2: its hub)
//   <frame> spstage <zone>     jump to zone 0-6's Special Stage
//   <frame> warp <level>       WarpToMap(level) from a stage (72: Nonaggression)
//   <frame> ending <0|1>       the cutscene before the credits (1: true ending)
//   <frame> warphub <zone>     to Route 99 (the zone warps' hub) from zone 0-6, as
//                              a zone's warp to it does (needs a stage running)
//                              (-1: as a zone hub's ring does, its fade first; -2: two at once)
//   <frame> newgame            the opening shown when a new save is made
//   <frame> intro              the game's intro (as after a Game Over)
//   <frame> bossclear          the scene after a boss (as its goal ring starts it)
//   <frame> entities <level>   list a level's (zone * 10 + act) interactables
//   <frame> move <x> <y>       put player 1 at a world position
//   <frame> regs               print the display registers and the framed view's modes
//   <frame> oam                print the visible OAM entries
//   <frame> wide <0|1>         the wide view wanted (as X): from the next area on
//   <frame> size <0|1|2>       the Settings' screen size (the 3DS's, Fit, the GBA's): from the next area on
//   <frame> actclear           the act clear results (in an act)
//   <frame> unlock <0-3>       the screen telling what's unlocked (1 the Sound Test, after the ending)
//   <frame> quit

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "../../port/core/port.h"
#include "../../port/core/pmd/gpulist.h"

const int Backend_Version8_UpdateRepoIfMissing = 1;

enum { CMD_CHEAT, CMD_PRESS, CMD_SHOT, CMD_DUMP, CMD_QUIT, CMD_SPSTAGE, CMD_STAGE, CMD_ENTITIES, CMD_MOVE, CMD_WIDE, CMD_OAM, CMD_ENDING, CMD_BOSSCLEAR, CMD_WARPHUB, CMD_REGS, CMD_NEWGAME,
    CMD_INTRO, CMD_WARP, CMD_TRS, CMD_RECTIME, CMD_SIZE, CMD_ACTCLEAR, CMD_UNLOCK };

void HostDebug_StartSpecialStage(int zone); // host_debug.c
void HostDebug_StartEnding(int which);
void HostDebug_StartBossClear(void);
void HostDebug_StartNewGameOpening(void);
void HostDebug_StartIntro(void);
void HostDebug_StartWarpHub(int zone);
void HostDebug_WarpToMap(int level);
void HostDebug_StartTimeRecord(int mode);
void HostDebug_StartStage(int zone, int act);
void HostDebug_ListInteractables(int level);
void HostDebug_MovePlayer(int x, int y);
void HostDebug_PrintOam(void);
void HostDebug_PrintRegs(void);
struct Cmd {
    uint32_t frame;
    int type;
    uint16_t keys;
    uint32_t frames;
    char name[64];
};
static struct Cmd sCmds[4096];
static int sCmdCount;
static const char *sOutDir = "host-out";
static char sDumpName[64];

// Keys held until frame sHeldUntil[i] (exclusive), per key bit
static uint32_t sHeldUntil[10];

static uint16_t ParseKeys(const char *s)
{
    static const char *const names[10] = { "A", "B", "SELECT", "START", "RIGHT", "LEFT", "UP", "DOWN", "R", "L" };
    uint16_t k = 0;
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", s);
    for (char *t = strtok(buf, "+"); t; t = strtok(NULL, "+")) {
        int found = 0;
        for (int i = 0; i < 10; i++)
            if (strcmp(t, names[i]) == 0) {
                k |= (uint16_t)(1 << i);
                found = 1;
            }
        if (!found) {
            fprintf(stderr, "script: unknown key %s\n", t);
            exit(1);
        }
    }
    return k;
}

static void LoadScript(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        perror(path);
        exit(1);
    }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *hash = strchr(line, '#');
        if (hash)
            *hash = 0;
        char what[32] = "", arg[128] = "";
        unsigned frame, n = 6;
        int got = sscanf(line, "%u %31s %127s %u", &frame, what, arg, &n);
        if (got < 2)
            continue;
        struct Cmd *c = &sCmds[sCmdCount++];
        memset(c, 0, sizeof(*c));
        c->frame = frame;
        if (strcmp(what, "press") == 0) {
            c->type = CMD_PRESS;
            c->keys = ParseKeys(arg);
            c->frames = got >= 4 ? n : 6;
        } else if (strcmp(what, "cheat") == 0) { // (the 3DS's testing cheats: 1 magnet, 2 invincibility, 4 lives and rings)
            c->type = CMD_CHEAT;
            c->frames = (uint32_t)atoi(arg);
        } else if (strcmp(what, "shot") == 0) {
            c->type = CMD_SHOT;
            snprintf(c->name, sizeof(c->name), "%s", arg);
        } else if (strcmp(what, "dump") == 0) {
            c->type = CMD_DUMP;
            snprintf(c->name, sizeof(c->name), "%s", arg);
        } else if (strcmp(what, "quit") == 0) {
            c->type = CMD_QUIT;
        } else if (strcmp(what, "oam") == 0) {
            c->type = CMD_OAM;
        } else if (strcmp(what, "regs") == 0) {
            c->type = CMD_REGS;
        } else if (strcmp(what, "unlock") == 0) { // (unlock <0-3>: the screen telling what was unlocked, sub_80AB120)
            c->type = CMD_UNLOCK;
            c->frames = (uint32_t)atoi(arg);
        } else if (strcmp(what, "actclear") == 0) { // (actclear: the act clear results, as an act's goal starts them)
            c->type = CMD_ACTCLEAR;
        } else if (strcmp(what, "size") == 0) { // (size 0/1/2: the Settings' screen size, the 3DS's, Fit, the GBA's)
            c->type = CMD_SIZE;
            c->frames = (uint32_t)atoi(arg);
        } else if (strcmp(what, "wide") == 0) {
            c->type = CMD_WIDE;
            c->frames = (uint32_t)atoi(arg);
        } else if (strcmp(what, "move") == 0) {
            c->type = CMD_MOVE;
            c->frames = (uint32_t)atoi(arg) * 65536 + n;
        } else if (strcmp(what, "entities") == 0) {
            c->type = CMD_ENTITIES;
            c->frames = (uint32_t)atoi(arg);
        } else if (strcmp(what, "stage") == 0) {
            c->type = CMD_STAGE;
            c->frames = (uint32_t)atoi(arg) * 16 + (got >= 4 ? n : 2);
        } else if (strcmp(what, "ending") == 0) {
            c->type = CMD_ENDING;
            c->frames = (uint32_t)atoi(arg);
        } else if (strcmp(what, "warphub") == 0) {
            c->type = CMD_WARPHUB;
            c->frames = (uint32_t)atoi(arg);
        } else if (strcmp(what, "newgame") == 0) {
            c->type = CMD_NEWGAME;
        } else if (strcmp(what, "intro") == 0) {
            c->type = CMD_INTRO;
        } else if (strcmp(what, "bossclear") == 0) {
            c->type = CMD_BOSSCLEAR;
        } else if (strcmp(what, "warp") == 0) {
            c->type = CMD_WARP;
            c->frames = (uint32_t)atoi(arg);
        } else if (strcmp(what, "rectime") == 0) { // (rectime <stage> <frames>: a Time Attack finish recorded)
            c->type = CMD_RECTIME;
            c->frames = (uint32_t)atoi(arg) * 100000u + (uint32_t)(got >= 4 ? n : 0);
        } else if (strcmp(what, "records") == 0) { // (the time records screen: 1 Time Attack, 2 Boss Time Attack)
            c->type = CMD_TRS;
            c->frames = (uint32_t)atoi(arg);
        } else if (strcmp(what, "spstage") == 0) {
            c->type = CMD_SPSTAGE;
            c->frames = (uint32_t)atoi(arg);
        } else {
            fprintf(stderr, "script: unknown command %s\n", what);
            exit(1);
        }
    }
    fclose(f);
}

// --- The frame -------------------------------------------------------------------

static uint16_t sFrame[400 * 240];
static int sW, sH;

static void SavePpm(const char *name)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.ppm", sOutDir, name);
    FILE *f = fopen(path, "wb");
    if (!f) {
        perror(path);
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", sW, sH);
    for (int i = 0; i < sW * sH; i++) {
        uint16_t c = sFrame[i];
        uint8_t rgb[3] = { (uint8_t)((c & 31) * 255 / 31), (uint8_t)(((c >> 5) & 31) * 255 / 31),
                           (uint8_t)(((c >> 10) & 31) * 255 / 31) };
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
}

bool Backend_ShouldDraw(void) { return true; }
#include <time.h>
static double sDrawT0;
static double NowMs(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
void Backend_DrawStart(void) { sDrawT0 = NowMs(); }
void Backend_Mark(int what) { (void)what; }
bool Backend_StartWorker(void (*fn)(void *), void *arg) { (void)fn; (void)arg; return false; }
void Backend_WaitWorker(void) { }
void Backend_HelperWait(void) { }
void Backend_HelperSignal(void) { }
void Backend_LinesDrawn(const uint16_t *frame, int width, int y0, int y1) { (void)frame; (void)width; (void)y0; (void)y1; }

// GPU Drawing (SA3HOST_LIST): 1 and 2 the core's counting and checking;
// 3 as the 3DS, the listed frames given here, drawn from their list in software
static int sListMode;
static int sMeanFrom;
int Backend_GpuListMode(void) { return sListMode; }
void HostGpuSim(int width, int height) __attribute__((weak)); // (an extra object: the 3DS's texture writing, simulated)
void Backend_PresentList(int width, int height)
{
    static uint16_t pic[400 * 240];
    if (HostGpuSim)
        HostGpuSim(width, height);
    if (getenv("SA3HOST_3D")) { // (sa3-3ds: the 3DS's 3D picture, as red and cyan: the eyes' move this, 5 the slider's top)
        extern void Port_GpuListDrawEye(uint16_t *dst, int stride, float eye);
        static uint16_t picR[400 * 240];
        float e = (float)atof(getenv("SA3HOST_3D"));
        Port_GpuListDrawEye(pic, width, -e);
        Port_GpuListDrawEye(picR, width, e);
        for (int i = 0; i < width * height; i++) {
            int l = pic[i], r = picR[i];
            int gl = ((l & 31) * 3 + ((l >> 5) & 31) * 6 + ((l >> 10) & 31)) / 10;
            int gr = ((r & 31) * 3 + ((r >> 5) & 31) * 6 + ((r >> 10) & 31)) / 10;
            pic[i] = (uint16_t)(gl | (gr << 5) | (gr << 10));
        }
    } else
        Port_GpuListDrawSoftware(pic, width);
    Backend_Present(pic, width, height);
}

void Backend_Present(const uint16_t *frame, int width, int height)
{
    static int timeOn = -1;
    if (timeOn < 0)
        timeOn = getenv("SA3HOST_TIME") != NULL;
    if (timeOn)
        fprintf(stderr, "drawtime %u %.3f\n", (unsigned)Port_FrameCount(), NowMs() - sDrawT0);
    sW = width;
    sH = height;
    memcpy(sFrame, frame, (size_t)width * height * 2);
    {
        extern int gPortScreenDim; // (sa3-3ds: the picture darkened as the 3DS's: Settings' screen switch)
        int dim = gPortScreenDim < 0 ? 0 : gPortScreenDim > 16 ? 16 : gPortScreenDim;
        if (dim) {
            int lv = 255 * (16 - dim) / 16;
            for (int i = 0; i < width * height; i++) {
                uint16_t c = sFrame[i];
                int r = (c & 31) * lv / 255, g = ((c >> 5) & 31) * lv / 255, b = ((c >> 10) & 31) * lv / 255;
                sFrame[i] = (uint16_t)(r | (g << 5) | (b << 10));
            }
        }
    }
}

uint16_t Backend_PollKeys(void)
{
    uint32_t f = Port_FrameCount() + 1; // (the frame about to be made)
    uint16_t k = 0;
    for (int i = 0; i < 10; i++)
        if (f < sHeldUntil[i])
            k |= (uint16_t)(1 << i);
    return k;
}

// (SA3HOST_TASKS=n: the game's costliest tasks every n frames, as the 3DS
// log's list; addresses for addr2line -f -e build/sa3host)
static uint64_t HostNs(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + t.tv_nsec; }
static int sTasksEvery;
static void HostTasks(uint32_t f)
{
    if (!sTasksEvery || f % sTasksEvery)
        return;
    PortTaskTime tt[8];
    uint64_t all;
    int n = Port_TakeTaskTimes(tt, 8, &all);
    fprintf(stderr, "tasks %u all %.3f", (unsigned)f, all / 1e6 / sTasksEvery);
    for (int i = 0; i < n; i++)
        fprintf(stderr, " %p %.3f x%.1f", (void *)tt[i].fn, tt[i].ticks / 1e6 / sTasksEvery, (double)tt[i].calls / sTasksEvery);
    fprintf(stderr, "\n");
}

void Backend_EndFrame(void)
{
    uint32_t f = Port_FrameCount(); // (just made)
    HostTasks(f);
    {
        static int weak = -1;
        if (weak < 0)
            weak = getenv("SA3HOST_WEAKBOSS") != NULL;
        if (weak) {
            extern void HostDebug_WeakBoss(void);
            HostDebug_WeakBoss();
        }
    }
    if (sMeanFrom && f >= (unsigned)sMeanFrom) { // (SA3HOST_MEAN=n: each frame's mean colour from frame n, for one-frame jumps)
        extern GpuList gGpuList;
        unsigned long r = 0, g = 0, b = 0;
        for (int i = 0; i < sW * sH; i++) {
            uint16_t c = sFrame[i];
            r += c & 31, g += (c >> 5) & 31, b += (c >> 10) & 31;
        }
        printf("mean %u %.3f %.3f %.3f pal %d tint %d%d fall %d quads %d\n", f, (double)r / (sW * sH), (double)g / (sW * sH), (double)b / (sW * sH),
               gGpuList.palLine, gGpuList.tint[0], gGpuList.tint[1], gGpuList.fallback, gGpuList.quadCount);
    }
    for (int i = 0; i < sCmdCount; i++) {
        struct Cmd *c = &sCmds[i];
        if (c->frame != f)
            continue;
        switch (c->type) {
        case CMD_PRESS:
            for (int b = 0; b < 10; b++)
                if (c->keys & (1 << b))
                    sHeldUntil[b] = f + 1 + c->frames;
            break;
        case CMD_SHOT:
            SavePpm(c->name);
            printf("frame %u: shot %s\n", f, c->name);
            break;
        case CMD_DUMP:
            snprintf(sDumpName, sizeof(sDumpName), "%s", c->name);
            Port_RequestDump();
            break;
        case CMD_REGS:
            HostDebug_PrintRegs();
            break;
        case CMD_OAM:
            HostDebug_PrintOam();
            break;
        case CMD_CHEAT: {
            extern int gPortCheats;
            gPortCheats = (int)c->frames;
        } break;
        case CMD_UNLOCK: {
            extern void HostDebug_Unlock(int n);
            HostDebug_Unlock((int)c->frames);
        } break;
        case CMD_ACTCLEAR: {
            extern void sub_8053284(int, int, int, int);
            sub_8053284(0, 0, 0, 0);
        } break;
        case CMD_SIZE: {
            extern unsigned char gPortScreenSize;
            extern void Port_ScreenSizeApply(void);
            gPortScreenSize = (unsigned char)c->frames;
            Port_ScreenSizeApply();
        } break;
        case CMD_WIDE:
            if (Port_WideViewWanted() != (c->frames != 0))
                Port_ToggleWideView();
            break;
        case CMD_MOVE:
            HostDebug_MovePlayer((int)(c->frames >> 16), (int)(c->frames & 0xFFFF));
            break;
        case CMD_ENTITIES:
            HostDebug_ListInteractables((int)c->frames);
            break;
        case CMD_STAGE:
            printf("frame %u: stage %u act %u\n", f, c->frames / 16, c->frames % 16);
            HostDebug_StartStage((int)(c->frames / 16), (int)(c->frames % 16));
            break;
        case CMD_ENDING:
            HostDebug_StartEnding((int)c->frames);
            break;
        case CMD_WARPHUB:
            HostDebug_StartWarpHub((int)c->frames);
            break;
        case CMD_WARP:
            HostDebug_WarpToMap((int)c->frames);
            break;
        case CMD_TRS:
            HostDebug_StartTimeRecord((int)c->frames);
            break;
        case CMD_RECTIME: {
            extern void HostDebug_RecordTime(int stage, int frames);
            HostDebug_RecordTime((int)(c->frames / 100000u), (int)(c->frames % 100000u));
        } break;
        case CMD_NEWGAME:
            HostDebug_StartNewGameOpening();
            break;
        case CMD_INTRO:
            HostDebug_StartIntro();
            break;
        case CMD_BOSSCLEAR:
            HostDebug_StartBossClear();
            break;
        case CMD_SPSTAGE:
            printf("frame %u: special stage %u\n", f, c->frames);
            HostDebug_StartSpecialStage((int)c->frames);
            break;
        case CMD_QUIT:
            printf("frame %u: quit\n", f);
            fflush(stdout);
            exit(0);
        }
    }
}

void Backend_SaveDump(const void *data, uint32_t size)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.bin", sOutDir, sDumpName[0] ? sDumpName : "dump");
    FILE *f = fopen(path, "wb");
    if (f) {
        fwrite(data, 1, size, f);
        fclose(f);
        printf("frame %u: dump %s\n", Port_FrameCount() + 1, path);
    }
}

// The sound, to a WAV file when SA3HOST_WAV names one (for checking the mixer)
static FILE *sWav;
static uint32_t sWavFrames, sWavRate;

static void WavFinish(void)
{
    if (sWav == NULL)
        return;
    uint32_t data = sWavFrames * 4, v;
    fseek(sWav, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, sWav);
    v = 36 + data; fwrite(&v, 4, 1, sWav);
    fwrite("WAVEfmt ", 1, 8, sWav);
    v = 16; fwrite(&v, 4, 1, sWav);
    uint16_t fmt[2] = {1, 2}; fwrite(fmt, 2, 2, sWav);
    fwrite(&sWavRate, 4, 1, sWav);
    v = sWavRate * 4; fwrite(&v, 4, 1, sWav);
    uint16_t align[2] = {4, 16}; fwrite(align, 2, 2, sWav);
    fwrite("data", 1, 4, sWav);
    fwrite(&data, 4, 1, sWav);
    fclose(sWav);
    sWav = NULL;
}

void Backend_QueueAudio(const int16_t *stereo, int count, int rate)
{
    if (sWav == NULL) {
        const char *path = getenv("SA3HOST_WAV");
        if (path == NULL || (sWav = fopen(path, "wb")) == NULL)
            return;
        fseek(sWav, 44, SEEK_SET);
        atexit(WavFinish);
    }
    sWavRate = (uint32_t)rate;
    fwrite(stereo, 4, (size_t)count, sWav);
    sWavFrames += (uint32_t)count;
}
// (SA3HOST_SAVE: a save file to load at start and write when the game saves;
// without it, every run starts with an empty chip)
bool Backend_LoadSave(uint8_t *data, uint32_t size)
{
    const char *path = getenv("SA3HOST_SAVE");
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f)
        return false;
    size_t n = fread(data, 1, size, f);
    fclose(f);
    return n == size;
}
void Backend_StoreSave(const uint8_t *data, uint32_t size)
{
    const char *path = getenv("SA3HOST_SAVE");
    FILE *f = path ? fopen(path, "wb") : NULL;
    if (!f)
        return;
    fwrite(data, 1, size, f);
    fclose(f);
    fprintf(stderr, "save: written\n");
}

void Backend_Log(const char *fmt, ...)
{
    if (getenv("SA3HOST_QUIET"))
        return;
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

void Backend_Fatal(const char *msg)
{
    fprintf(stderr, "FATAL: %s\n", msg);
    exit(2);
}

// Files: the ROM for a shared build (romdata.c), from SA3HOST_ROMDIR or here
const char *Backend_AppDir(void)
{
    return getenv("SA3HOST_ROMDIR");
}

void *Backend_FileOpen(const char *name)
{
    return fopen(name, "rb");
}

uint32_t Backend_FileSize(void *file)
{
    FILE *f = file;
    if (f == NULL || fseek(f, 0, SEEK_END) != 0)
        return 0;
    return (uint32_t)ftell(f);
}

bool Backend_FileRead(void *file, uint32_t offset, void *dest, uint32_t size)
{
    FILE *f = file;
    return f && fseek(f, (long)offset, SEEK_SET) == 0 && fread(dest, 1, size, f) == size;
}

void Backend_FileClose(void *file)
{
    if (file)
        fclose(file);
}

int main(int argc, char **argv)
{
    { // (sa3-3ds: the other core's tile help, tried here before the lines: that many rows)
        extern int gPortHelpTest;
        const char *h = getenv("SA3HOST_HELPTEST");
        gPortHelpTest = h ? atoi(h) : 0;
    }
    if (argc < 2) {
        fprintf(stderr, "usage: %s script.txt [output folder]\n", argv[0]);
        return 1;
    }
    // (SA3HOST_SPLIT: the frames drawn as the 3DS does on two cores, both
    // renderer copies on this one in turn, to compare with line by line)
    if (getenv("SA3HOST_TASKS")) {
        sTasksEvery = atoi(getenv("SA3HOST_TASKS"));
        gPortTaskTiming = 1;
        Port_SetProfiling(HostNs);
    }
    if (getenv("SA3HOST_SPLIT"))
        gPortSplitTest = atoi(getenv("SA3HOST_SPLIT"));
    // (the drawing list: 1, the frames it takes counted; 2, also drawn from
    // it in software and checked against the renderer's picture)
    if (getenv("SA3HOST_OBJAFF")) { // (0: rotated sprites made as pictures, as before)
        extern int gPortObjAffOff;
        gPortObjAffOff = !atoi(getenv("SA3HOST_OBJAFF"));
    }
    if (getenv("SA3HOST_LIST"))
        sListMode = atoi(getenv("SA3HOST_LIST"));
    {
        extern int gPortDebug; // (sa3-3ds: SA3HOST_RELEASE: as the 3DS without debug.txt)
        gPortDebug = getenv("SA3HOST_RELEASE") == NULL;
        extern int gPort3DMargin; // (SA3HOST_3D: the backgrounds described past the edges, as the 3DS's in 3D)
        if (getenv("SA3HOST_3D"))
            gPort3DMargin = (int)(atof(getenv("SA3HOST_3D")) * 2.0 + 0.999) + 1;
    }
    {
        extern int gPortListFrameLog;
        gPortListFrameLog = getenv("SA3HOST_LISTFRAMES") != NULL;
    }
    // (1: the list's sprites described apart from its lines, as with the
    // 3DS's two cores (here after the lines, on this one): their merging)
    if (getenv("SA3HOST_OBJJOB")) {
        extern int gPortListObjAsync;
        gPortListObjAsync = atoi(getenv("SA3HOST_OBJJOB"));
    }
    if (getenv("SA3HOST_LISTSKIP")) { // (ppu_frame.c: every nth frame to be listed drawn by the renderer)
        extern int gPortListSkipEvery;
        gPortListSkipEvery = atoi(getenv("SA3HOST_LISTSKIP"));
    }
    if (getenv("SA3HOST_MEAN"))
        sMeanFrom = atoi(getenv("SA3HOST_MEAN"));
    LoadScript(argv[1]);
    if (argc > 2)
        sOutDir = argv[2];
    mkdir(sOutDir, 0777);
    {
        extern int gPortNoSaveChip; // (no save file: no chip, as the recorded runs were made)
        gPortNoSaveChip = getenv("SA3HOST_SAVE") == NULL;
    }
    Port_Main();
}
