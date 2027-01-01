// Nintendo 3DS backend (libctru), stage 1.
//
// The game's picture goes on the top screen, copied by the CPU: 1:1 in the
// middle, or 1.5x to 360x240 (Y switches; 1.5x at first). In the wide view
// (some areas; X switches it from the next area on: core/view.c) the game's
// 400x240 picture fills the top screen 1:1. The bottom screen shows a short
// status text with the frame rate. Sound goes through the DSP (needs
// sdmc:/3ds/dspfirm.cdc, which most custom firmware setups already have).
//
// Files are in sdmc:/3ds/sa3-3ds/: the save (sa3.sav, a 128 KiB GBA flash
// image) and, if debug.txt is there, a log (port.log) with the time frames
// take.
//
// Based on pmd-red-3ds's backend (port/3ds/main.c), cut down to what sa3
// needs to boot.

#include <3ds.h>
#include <citro3d.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include "../core/port.h"
#include "gpudraw.h"

#define DATA_DIR "sdmc:/3ds/sa3-3ds"
#define SAVE_PATH DATA_DIR "/sa3.sav"
#define SAVE_TMP_PATH DATA_DIR "/sa3.sav.tmp"
#define LOG_PATH DATA_DIR "/port.log"
#define DEBUG_FLAG DATA_DIR "/debug.txt"
#define CPU_VIDEO_FLAG DATA_DIR "/cpu-video.txt" // the picture copied by the CPU, not the GPU
#define NOSYSCORE_FLAG DATA_DIR "/nosyscore.txt" // Old 3DS: the system core left alone (no worker)
#define NOGPUDRAW_FLAG DATA_DIR "/no-gpu-drawing.txt" // GPU Drawing off: the CPU draws every frame (gpudraw.c)

const int Backend_Version8_UpdateRepoIfMissing = 1;

// The main thread's stack (libctru's default is 32 KiB; PC builds have MBs).
u32 __stacksize__ = 1024 * 1024;

static PrintConsole sConsole;
static volatile int sLogWriterRun; // (the log's writer thread runs: Backend_Log)
static void LogWrite(void);
static int sAudioOn;
static int sScaled = 1; // 1.5x (Y switches to 1:1)
static int sSkipOn = 1; // frame skip (touching the bottom screen switches it)
// (sa3-3ds: a test switch, the bottom screen's bottom-left corner: 0 normal;
// 1 the background cache not prepared on core 1 (Ppu_FrameEarly); 2 every
// frame drawn by the CPU (no drawing list))
static int sDebugDraw;
extern int gPortEarlyPrepOff; // (ppu_frame.c)
static int sDumpNote;   // the status line about frame dumps: 1 asked for, 2 saved, 3 failed
static int sDumpNum;    // the last dump's number
static bool sGpu;       // the GPU puts the picture on the screen (else the CPU copies it)
static bool sGpuDraw;   // ... and draws the frames the core describes (GPU Drawing: gpudraw.c)
static int sWorkerCore = -1;    // the worker's core (the game's sound); -1: none
static volatile u64 sWorkTicks; // the work's time on its core (meter window)

// The CPU's writes out of its cache, for the GPU or the DSP: through the
// kernel, on this core. (GSPGPU_FlushDataCache / DSP_FlushDataCache ask a
// service on the system core, which waits for the system's share of that
// core: slow whenever an app has the core too. pmd-red-3ds does the same.)
static void FlushRange(const void *p, u32 size)
{
    if (R_FAILED(svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)p, size)))
        GSPGPU_FlushDataCache(p, size);
}

static void FlushScreen(gfxScreen_t screen)
{
    u16 w, h;
    void *fb = gfxGetFramebuffer(screen, GFX_LEFT, &w, &h);
    FlushRange(fb, (u32)w * h * 2); // (RGB565)
}

// --- Timing / performance meter ---------------------------------------------

#define FRAME_TICKS (SYSCLOCK_ARM11 / 60) // (the 3DS refreshes at ~59.83 Hz; close enough for now)
static u64 sDeadline;
static int sLate;

// Each part of a frame, in ticks, summed over the meter's window: the game's
// code; drawing and presenting (drawn frames); a frame not drawn's lines; the
// VBlank interrupt; the rest (save check and file, OS); waiting for the screen.
// And the parts of the window's slowest frame (sWorst).
// sa3-3ds: jobwait, the main core waiting for the worker's GPU job of the
// last frame before this one is drawn (it was counted as the game's)
enum { T_GAME, T_DRAW, T_PRESENT, T_UNDRAWN, T_SOUNDWAIT, T_VBLANK, T_OTHER, T_WAIT, T_JOBWAIT, T_COUNT };
static const char *const sPartNames[T_COUNT] = { "game", "draw", "present", "undrawn", "soundwait", "vblank", "other", "wait", "jobwait" };
static u64 sPartTicks[T_COUNT];
static u64 sFrameTicks[T_COUNT], sWorst[T_COUNT];
static u64 sMarkTick;
static u32 sMeterFrames, sMeterLate, sMeterDrawn, sMeterListed;
// sa3-3ds: GPU frames whose list the worker hadn't finished by the frame's
// end (its commands sent after the VBlank wait, not before: shown a VBlank
// later), and how long after the frame's end the worker finished them
static u32 sMeterHandoffLate;
static u64 sHandoffLateTicks, sHandoffLateWorst;
static u64 sHandoffMissTick;           // (when the frame's end found it unfinished)
static volatile u64 sPresentDoneTick;  // (when the worker finished the job)
static u64 sListDescribe, sListGpuWait, sListCmds, sListEnd; // (GPU Drawing: listed frames' describing (the draw part), waiting for the GPU)
static u64 sMeterStart;
static float sFps, sDrawnFps;
static u64 sProfTotal[PROF_COUNT];

static void Part(int part)
{
    u64 now = svcGetSystemTick();
    sPartTicks[part] += now - sMarkTick;
    sFrameTicks[part] += now - sMarkTick;
    sMarkTick = now;
}

void Backend_Mark(int what)
{
    switch (what) {
    case MARK_GAME: Part(T_GAME); break;
    case MARK_UNDRAWN: Part(T_UNDRAWN); break;
    case MARK_VBLANK: Part(T_VBLANK); break;
    default: Part(T_OTHER); break;
    }
}

// "level 1:23.45" (the HUD's time) or "" outside a level
static const char *LevelTimeText(void)
{
    static char buf[32];
    int t = Port_LevelTime();
    if (t < 0)
        return "";
    snprintf(buf, sizeof(buf), " level %d:%02d.%02d", t / 3600, (t / 60) % 60, (t % 60) * 100 / 60);
    return buf;
}

static float TicksToMs(u64 ticks, u32 frames);
static const char *CrashSym(u32 addr, u32 *off); // (the crash handler's function names: the log's task list)

// End of a frame's timing: the window's slowest frame (not counting the
// wait), and a line for a frame that took over SPIKE_MS (at most a few a
// window), with the level time, so it can be matched with what was on the
// screen.
#define SPIKE_MS 40
static int sSpikesLogged;
// The log: a plain file descriptor, written with write() by the writer
// thread (no stdio FILE, whose locks the console's printf could wait on
// while a slow SD write holds them). sLog: logging is on.
static int sLogFd = -1;
#define sLog (sLogFd >= 0)
static void FrameTimed(void)
{
    u64 busy = 0, worst = 0;
    for (int i = 0; i < T_COUNT; i++)
        if (i != T_WAIT) {
            busy += sFrameTicks[i];
            worst += sWorst[i];
        }
    if (busy > worst)
        memcpy(sWorst, sFrameTicks, sizeof(sWorst));
    if (sLog && TicksToMs(busy, 1) > SPIKE_MS && sSpikesLogged < 5) {
        sSpikesLogged++;
        char parts[160];
        int n = 0;
        for (int i = 0; i < T_COUNT && n < (int)sizeof(parts); i++)
            if (i != T_WAIT)
                n += snprintf(parts + n, sizeof(parts) - n, " %s %.1f", sPartNames[i], (double)TicksToMs(sFrameTicks[i], 1));
        Backend_Log("spike: frame %lu%s, %.1f ms:%s", (unsigned long)Port_FrameCount(), LevelTimeText(),
                    (double)TicksToMs(busy, 1), parts);
    }
    memset(sFrameTicks, 0, sizeof(sFrameTicks));
}

static float TicksToMs(u64 ticks, u32 frames)
{
    return frames ? (float)ticks * 1000.0f / (float)SYSCLOCK_ARM11 / (float)frames : 0.0f;
}

static void PrintStatus(void);
static void StatusTick(void);

static void MeterEndFrame(void)
{
    StatusTick(); // (sa3-3ds: the status's changed characters, a few a frame)
    gPortTaskTiming = sLog; // (the game's tasks timed while logging)
    sMeterFrames++;
    sMeterLate += sLate;
    u64 now = svcGetSystemTick();
    if (sMeterStart == 0)
        sMeterStart = now;
    if (now - sMeterStart < SYSCLOCK_ARM11) // once a second
        return;
    sFps = (float)sMeterFrames * (float)SYSCLOCK_ARM11 / (float)(now - sMeterStart);
    sDrawnFps = (float)sMeterDrawn * (float)SYSCLOCK_ARM11 / (float)(now - sMeterStart);
    PrintStatus();
    // (logged: a second in five, and every second the game's frame averaged
    // over 3 ms)
    bool heavy = TicksToMs(sPartTicks[T_GAME], sMeterFrames) > 3.0f;
    if (sLog && (Port_FrameCount() % 300 < 60 || heavy)) {
        // draw and present: per drawn frame; the rest per frame
        Backend_Log("frame %lu%s: %.1f fps (drawn %.1f), ms per frame: game %.2f sound %.2f (core %d, waited %.2f) vblank %.2f"
                    " undrawn %.2f other %.2f wait %.2f jobwait %.2f; per drawn frame: draw %.2f present %.2f; late %lu;"
                    " handoff late %lu (finished %.2f ms after, worst %.2f)",
                    (unsigned long)Port_FrameCount(), LevelTimeText(), (double)sFps, (double)sDrawnFps,
                    (double)TicksToMs(sPartTicks[T_GAME], sMeterFrames), (double)TicksToMs(sWorkTicks, sMeterFrames),
                    sWorkerCore < 0 ? 0 : sWorkerCore, (double)TicksToMs(sPartTicks[T_SOUNDWAIT], sMeterFrames),
                    (double)TicksToMs(sPartTicks[T_VBLANK], sMeterFrames),
                    (double)TicksToMs(sPartTicks[T_UNDRAWN], sMeterFrames), (double)TicksToMs(sPartTicks[T_OTHER], sMeterFrames),
                    (double)TicksToMs(sPartTicks[T_WAIT], sMeterFrames), (double)TicksToMs(sPartTicks[T_JOBWAIT], sMeterFrames),
                    (double)TicksToMs(sPartTicks[T_DRAW], sMeterDrawn), (double)TicksToMs(sPartTicks[T_PRESENT], sMeterDrawn),
                    (unsigned long)sMeterLate, (unsigned long)sMeterHandoffLate,
                    (double)TicksToMs(sHandoffLateTicks, sMeterHandoffLate ? sMeterHandoffLate : 1),
                    (double)TicksToMs(sHandoffLateWorst, 1));
        { // (the worker's time: what of it is the sound, the list's sprites, lines drawn, waiting for this core)
            extern uint64_t gPortWorkTicks[5];
            if (sWorkerCore >= 0)
                Backend_Log("  core %d, ms per frame: background cache %.2f sound %.2f sprites %.2f lines %.2f waiting %.2f (then the list's textures and commands: below)",
                            sWorkerCore, (double)TicksToMs(gPortWorkTicks[4], sMeterFrames), (double)TicksToMs(gPortWorkTicks[0], sMeterFrames), (double)TicksToMs(gPortWorkTicks[1], sMeterFrames),
                            (double)TicksToMs(gPortWorkTicks[2], sMeterFrames), (double)TicksToMs(gPortWorkTicks[3], sMeterFrames));
        }
        char worst[160];
        int n = 0;
        for (int i = 0; i < T_COUNT && n < (int)sizeof(worst); i++)
            n += snprintf(worst + n, sizeof(worst) - n, " %s %.1f", sPartNames[i], (double)TicksToMs(sWorst[i], 1));
        Backend_Log("  slowest frame, ms:%s", worst);
        uint64_t prof[PROF_COUNT];
        Port_TakeProfile(prof);
        Backend_Log("  drawing, ms per drawn frame: backgrounds %.2f sprites %.2f compose %.2f prepare %.2f interrupts %.2f"
                    " line copies %.2f describing %.2f",
                    (double)TicksToMs(prof[PROF_BG], sMeterDrawn), (double)TicksToMs(prof[PROF_OBJ], sMeterDrawn),
                    (double)TicksToMs(prof[PROF_COMPOSE], sMeterDrawn), (double)TicksToMs(prof[PROF_PREPARE], sMeterDrawn),
                    (double)TicksToMs(prof[PROF_LINES_OTHER], sMeterDrawn), (double)TicksToMs(prof[PROF_SNAPSHOT], sMeterDrawn),
                    (double)TicksToMs(prof[PROF_LIST], sMeterDrawn));
        uint32_t st[STAT_COUNT];
        Port_TakeStats(st);
        float lines = st[STAT_LINES] ? (float)st[STAT_LINES] : 1.0f, frames = sMeterDrawn ? (float)sMeterDrawn : 1.0f;
        Backend_Log("  lines with: alpha %.0f%% brighten %.0f%% darken %.0f%% (no change %.0f%%) windows %.0f%% semi-sprites %.0f%%;"
                    " per frame: sprite rows %.0f, pixels %.0f, rotated rows %.0f",
                    (double)(100.0f * st[STAT_ALPHA] / lines), (double)(100.0f * st[STAT_BRIGHTEN] / lines),
                    (double)(100.0f * st[STAT_DARKEN] / lines), (double)(100.0f * st[STAT_NO_EFFECT] / lines),
                    (double)(100.0f * st[STAT_WINDOWS] / lines), (double)(100.0f * st[STAT_SEMI] / lines),
                    (double)(st[STAT_OBJ_ROWS] / frames), (double)(st[STAT_OBJ_PIXELS] / frames),
                    (double)(st[STAT_OBJ_AFFINE_ROWS] / frames));
        Backend_Log("  background lines per frame: cached %.0f decoded %.0f mosaic %.0f rotated %.0f",
                    (double)(st[STAT_BG_CACHED] / frames), (double)(st[STAT_BG_DIRECT] / frames),
                    (double)(st[STAT_BG_MOSAIC] / frames), (double)(st[STAT_BG_AFFINE] / frames));
        { // (sa3-3ds: the game's frame, by task: the costliest kinds)
            PortTaskTime tt[6];
            uint64_t all;
            int n = Port_TakeTaskTimes(tt, 6, &all);
            char line[400];
            int m = snprintf(line, sizeof(line), "  game's tasks, ms per frame: all %.2f;", (double)TicksToMs(all, sMeterFrames));
            for (int i = 0; i < n && m < (int)sizeof(line); i++) {
                u32 off;
                const char *name = CrashSym((u32)(uintptr_t)tt[i].fn, &off);
                char addr[16];
                if (!name) {
                    snprintf(addr, sizeof(addr), "0x%08lx", (unsigned long)(uintptr_t)tt[i].fn);
                    name = addr;
                }
                m += snprintf(line + m, sizeof(line) - m, " %s %.2f (x%.1f, worst %.2f)", name,
                              (double)TicksToMs(tt[i].ticks, sMeterFrames), (double)tt[i].calls / (sMeterFrames ? sMeterFrames : 1),
                              (double)TicksToMs(tt[i].most, 1));
            }
            Backend_Log("%s", line);
            uint64_t gt[GT_COUNT];
            Port_TakeGameTicks(gt);
            float game = TicksToMs(sPartTicks[T_GAME], sMeterFrames), tasks = TicksToMs(all, sMeterFrames);
            Backend_Log("  game's frame, ms per frame: tasks %.2f, the rest %.2f; anywhere in the game's code: copies %.2f"
                        " decompression %.2f dma %.2f", (double)tasks, (double)(game > tasks ? game - tasks : 0),
                        (double)TicksToMs(gt[GT_COPY], sMeterFrames), (double)TicksToMs(gt[GT_DECOMP], sMeterFrames),
                        (double)TicksToMs(gt[GT_DMA], sMeterFrames));
        }
        if (sGpuDraw) {
            char why[300], parts[200];
            unsigned others;
            int listed = Port_GpuListMeter(why, sizeof(why), &others);
            float up = GpuDraw_TakeUploadMs((uint32_t)listed, parts, sizeof(parts));
            float cmds = TicksToMs(sListCmds, listed) - up;
            Backend_Log("  gpu drawing: %d of %lu drawn frames; per listed frame: describing %.2f ms, textures %.2f ms"
                        " (%s), commands %.2f ms, frame end %.2f ms, waiting for the GPU %.2f ms; not listed:%s",
                        listed, (unsigned long)sMeterDrawn, (double)TicksToMs(sListDescribe, listed), (double)up, parts,
                        (double)(cmds > 0 ? cmds : 0), (double)TicksToMs(sListEnd, listed),
                        (double)TicksToMs(sListGpuWait, listed), others ? why : " none");
        }
    } else if (sLog) {
        uint64_t prof[PROF_COUNT];
        uint32_t st[STAT_COUNT];
        Port_TakeProfile(prof); // (only the logged second's)
        Port_TakeStats(st);
        Port_TakeTaskTimes(NULL, 0, NULL);
        { uint64_t gt[GT_COUNT]; Port_TakeGameTicks(gt); }
        if (sGpuDraw) {
            char why[300];
            unsigned others;
            Port_GpuListMeter(why, sizeof(why), &others);
            GpuDraw_TakeUploadMs(0, why, sizeof(why));
        }
    }
    sListDescribe = sListGpuWait = sListCmds = sListEnd = 0;
    (void)sProfTotal;
    memset(sPartTicks, 0, sizeof(sPartTicks));
    memset(sWorst, 0, sizeof(sWorst));
    sWorkTicks = 0;
    { extern uint64_t gPortWorkTicks[5]; for (int k = 0; k < 5; k++) gPortWorkTicks[k] = 0; }
    sSpikesLogged = 0;
    sMeterFrames = sMeterLate = sMeterDrawn = sMeterListed = 0;
    sMeterHandoffLate = 0;
    sHandoffLateTicks = sHandoffLateWorst = 0;
    sMeterStart = now;
}

static void WaitForFrame(void)
{
    u64 now = svcGetSystemTick();
    if (sDeadline == 0)
        sDeadline = now + FRAME_TICKS;
    sLate = now > sDeadline;
    if (sLate && now - sDeadline > 2 * FRAME_TICKS)
        sDeadline = now; // too far behind to catch up: carry on from now
    if (sLate) {
        sDeadline += FRAME_TICKS;
        return;
    }
    gspWaitForVBlank();
    sDeadline = svcGetSystemTick() + FRAME_TICKS;
}

// --- Worker on another core (the game's sound, half the drawing) -----------------------
//
// New 3DS models: core 2, free for apps. Old ones: core 1, the system's,
// which an app may use up to a share of its time (APT_SetAppCpuTimeLimit:
// 75%; 80% made the Home Menu crawl in pmd-red-3ds). While an app has a
// share of it, the system's services there wait for the rest; the main
// core's calls to them are kept few (cache flushes through the kernel).
// With sdmc:/3ds/sa3-3ds/nosyscore.txt, Old 3DS models leave it alone: the
// main core runs everything itself. Each frame the worker mixes the sound,
// then draws lines with the main core (ppu_frame.c: Ppu_SplitHelp).

static Thread sWorker;
static LightEvent sWorkStart, sWorkDone, sHelper;
static void (*volatile sWorkFn)(void *);
static void *volatile sWorkArg;
static void CrashHandler(ERRF_ExceptionInfo *excep, CpuRegisters *regs);
static u8 sWorkerCrashStack[0x4000] __attribute__((aligned(8)));
// GPU Drawing: the frame's list drawn by the GPU (its textures written, its
// commands made and sent: about 3 ms an Old 3DS frame) on the worker, after
// its part of the frame, while this core goes on to the VBlank interrupt and
// the game's next frame; waited for before anything here uses the GPU or
// the drawing's caches again (PresentJobWait: before the next frame is
// drawn). 0: none, 1: given, 2: being done, 3: done.
static volatile int sPresentJob;
static int sJobOx, sJobOy, sJobW, sJobH; // (Backend_PresentList's: where the list's picture goes)
static void PresentJobRun(void);
static void PresentJobTake(void) // (the worker: the job, if this core hasn't taken it back)
{
    int expect = 1;
    if (__atomic_compare_exchange_n(&sPresentJob, &expect, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        PresentJobRun();
        sPresentDoneTick = svcGetSystemTick();
        __atomic_store_n(&sPresentJob, 3, __ATOMIC_RELEASE);
    }
}
static int sPresentEndPending; // (the job done: its frame to end here, C3D_FrameEnd)
static void PresentJobEnd(void);
// The job done (taken back and done here if the worker never got to it);
// then its frame ended here: citro3d's frame end (the GPU's commands sent,
// through the system core's GSP) took 5 ms on the worker's core, 0.7 here.
// block 0: only if already done.
static void PresentJobFinish(int block)
{
    int st = __atomic_load_n(&sPresentJob, __ATOMIC_ACQUIRE);
    if (st == 0)
        return;
    if (!block && st != 3)
        return;
    int expect = 1;
    if (__atomic_compare_exchange_n(&sPresentJob, &expect, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        PresentJobRun(); // (the worker never got to it: here)
        sPresentDoneTick = svcGetSystemTick();
        __atomic_store_n(&sPresentJob, 3, __ATOMIC_RELEASE);
    }
    while (__atomic_load_n(&sPresentJob, __ATOMIC_ACQUIRE) == 2)
        svcSleepThread(50000); // (the worker's: done within a few milliseconds)
    __atomic_store_n(&sPresentJob, 0, __ATOMIC_RELAXED);
    if (sHandoffMissTick) { // (missed the frame's end: how much later it was done)
        u64 d = sPresentDoneTick > sHandoffMissTick ? sPresentDoneTick - sHandoffMissTick : 0;
        sHandoffLateTicks += d;
        if (d > sHandoffLateWorst)
            sHandoffLateWorst = d;
        sHandoffMissTick = 0;
    }
    PresentJobEnd();
}
static void PresentJobWait(void) { PresentJobFinish(1); }

static void WorkerMain(void *unused)
{
    // (the drawing helper thread gets the crash handler too)
    threadOnException(CrashHandler, sWorkerCrashStack + sizeof(sWorkerCrashStack), WRITE_DATA_TO_HANDLER_STACK);
    for (;;) {
        LightEvent_Wait(&sWorkStart);
        u64 t0 = svcGetSystemTick();
        sWorkFn(sWorkArg);
        sWorkTicks += svcGetSystemTick() - t0;
        LightEvent_Signal(&sWorkDone);
        PresentJobTake(); // (GPU Drawing: the frame's list, given by Backend_PresentList)
    }
}

static void WorkerInit(void)
{
    LightEvent_Init(&sWorkStart, RESET_ONESHOT);
    LightEvent_Init(&sWorkDone, RESET_ONESHOT);
    LightEvent_Init(&sHelper, RESET_ONESHOT);
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    if (n3ds) {
        sWorker = threadCreate(WorkerMain, NULL, 64 * 1024, 0x20, 2, true);
        if (sWorker)
            sWorkerCore = 2;
    }
    FILE *flag = n3ds ? NULL : fopen(NOSYSCORE_FLAG, "r");
    if (flag)
        fclose(flag);
    if (sWorkerCore < 0 && !n3ds && !flag && R_SUCCEEDED(APT_SetAppCpuTimeLimit(75))) {
        sWorker = threadCreate(WorkerMain, NULL, 64 * 1024, 0x20, 1, true);
        if (sWorker)
            sWorkerCore = 1;
    }
    if (sWorkerCore < 0)
        Backend_Log("worker: none (sound and drawing on the main core)");
    else
        Backend_Log("worker: core %d (sound, half the drawing)", sWorkerCore);
}

bool Backend_StartWorker(void (*fn)(void *), void *arg)
{
    if (sWorkerCore < 0)
        return false;
    sWorkFn = fn;
    sWorkArg = arg;
    LightEvent_Signal(&sWorkStart);
    return true;
}

void Backend_HelperWait(void) { LightEvent_Wait(&sHelper); }
void Backend_HelperSignal(void) { LightEvent_Signal(&sHelper); }

void Backend_WaitWorker(void)
{
    LightEvent_Wait(&sWorkDone);
    Part(T_SOUNDWAIT);
}

// --- Frame skip -----------------------------------------------------------------------
//
// The game always runs every frame (so it plays and sounds at full speed);
// drawing a frame is left out when, at the time drawing has been taking (an
// average), it would end more than a frame past this frame's deadline. A
// frame drawn late is made up by the one(s) after it not being drawn: with
// drawing at 20-33 ms, every other frame is drawn (30 a second). Never more
// than MAX_SKIP frames in a row (15 drawn a second at worst).

//
// Even pacing: where that rule leaves out frames often (a fifth of the last
// 30), every other frame is drawn instead, steadily (30 a second, evenly
// apart, rather than an uneven mix of 60 and 30). Back to every frame once
// a drawn frame's work (the game and its drawing) has fit well within one
// frame for two thirds of a second of drawn frames. The rule above still applies when
// even that falls behind.

#define MAX_SKIP 3
static u64 sDrawCost = FRAME_TICKS / 2; // ticks: drawing and presenting a frame (average)
static u64 sDrawStartTick;
static int sSkipRun;
static u32 sSkipHistory;  // bit per frame (the last 30): left out
static int sHalf;         // even pacing: every other frame drawn
static int sHalfParity;   // ... this frame's turn (1: drawn)
static int sHalfFits;     // drawn frames in a row whose work fit well within a frame
// sa3-3ds: ... how many needed to go back to every frame: 20 (two thirds of
// a second), twice as many each time it came straight back (within 5 s:
// flipping 60 / 30 / 60, a hitch each time; the menus did), up to 90 (3 s:
// 240, 8 s, held boosting at 30 long after it fit again); 20 again after
// 10 s at every frame
static int sHalfNeed = 20;
static u64 sHalfExitTick;
// sa3-3ds: ... and every so often anyway (a drawn frame at 30 a second has
// two frames' changes to draw: in Cyber Track it never fit, and stayed at
// 30 the rest of the act): after sHalfTry seconds at 30, every frame tried
// again; twice as long each time it came straight back (within 5 s), up to
// 32 s; 4 again as sHalfNeed is 20 again
static int sHalfTry = 4;
static u64 sHalfEnterTick;
// (sa3-3ds: the drawn frames the CPU drew (not listed: a fallback, the
// credits' zoomed fade), a bit each, the last 8; at 30 a second because of
// those (sHalfCpu), every frame again as soon as a few listed ones fit, the
// back-off not grown: the scene after the fade waited 40 drawn frames)
static uint8_t sUnlistedHistory;
static int sHalfCpu, sHalfListedFits;
static u64 sFrameStartTick, sWorkTick; // (this frame's work: from the wait's end to the next wait)
static int sThisDrawn;

bool Backend_ShouldDraw(void)
{
    Part(T_GAME);
    PresentJobWait(); // (the last list's frame ended before the next: shown in turn)
    Part(T_JOBWAIT);
    u64 now = svcGetSystemTick();
    bool behind = sDeadline != 0 && now + sDrawCost > sDeadline + FRAME_TICKS;
    bool skip;
    { // (sa3-3ds: a new scene (a level starting or ending, its timer back):
      // the back-off from 20 again; the credits' flips had it at 90, and
      // the demos after them stayed at 30 a second)
        static int sLastLevelT = -1;
        int t = Port_LevelTime();
        if ((t < 0) != (sLastLevelT < 0) || t < sLastLevelT) {
            sHalfNeed = 20;
            sHalfTry = 4;
            sHalfExitTick = 0;
        }
        sLastLevelT = t;
    }
    if (sSkipOn && sHalf) {
        int turn = sHalfParity; // (1: this frame's turn to be drawn)
        sHalfParity ^= 1;
        skip = !turn;
        if (!skip && behind) { // (behind even so: this one left out too, the next drawn)
            skip = true;
            sHalfParity = 1;
        }
        if (skip && sSkipRun >= MAX_SKIP)
            skip = false;
    } else {
        skip = sSkipOn && behind && sSkipRun < MAX_SKIP;
    }
    sSkipRun = skip ? sSkipRun + 1 : 0;
    bool counted;
    { // (sa3-3ds: a new screen: a cut between scenes (TasksDestroyAll), or a
      // frame with most of its backgrounds' tiles to decode (a menu's next
      // page: ppu_frame.c ColdFrame): the frames its first drawn one makes
      // late left out, but not counted towards every other frame (one
      // hitch, not two thirds of a second at 30 a second after it)
        extern unsigned int gPortColdFrames, gPortSceneCuts;
        static unsigned int sColdSeen, sCutsSeen;
        static int sNewAge = 99;
        if (gPortColdFrames != sColdSeen || gPortSceneCuts != sCutsSeen) {
            if (gPortSceneCuts != sCutsSeen)
                sNewAge = -4; // (its first frames held: ppu_frame.c)
            else
                sNewAge = 0;
            sColdSeen = gPortColdFrames;
            sCutsSeen = gPortSceneCuts;
        } else if (sNewAge < 99) {
            sNewAge++;
        }
        counted = skip && sNewAge >= 8;
    }
    sSkipHistory = ((sSkipHistory << 1) | (counted ? 1 : 0)) & ((1u << 30) - 1);
    if (sSkipOn && !sHalf && __builtin_popcount(sSkipHistory) >= 6) {
        sHalf = 1;
        sHalfParity = 1;
        sHalfFits = sHalfListedFits = 0;
        sHalfCpu = __builtin_popcount(sUnlistedHistory) >= 3;
        if (sHalfCpu) {
            // (the back-off as it was)
        } else if (sHalfExitTick && now - sHalfExitTick < 5 * SYSCLOCK_ARM11) {
            sHalfNeed = sHalfNeed * 2 > 90 ? 90 : sHalfNeed * 2;
            sHalfTry = sHalfTry * 2 > 32 ? 32 : sHalfTry * 2;
        }
        else if (!sHalfExitTick || now - sHalfExitTick >= 10 * SYSCLOCK_ARM11) {
            sHalfNeed = 20;
            sHalfTry = 4;
        }
        sHalfEnterTick = now;
        Backend_Log("pacing: every other frame (back after %d drawn frames that fit)", sHalfNeed);
    }
    sThisDrawn = !skip;
    return !skip;
}

// (at each frame's end, before its wait: how long its work took)
static void PacingFrameEnd(void)
{
    u64 now = svcGetSystemTick();
    sWorkTick = sFrameStartTick ? now - sFrameStartTick : 0;
    extern int gPortFrameListed;
    if (sThisDrawn)
        sUnlistedHistory = (uint8_t)((sUnlistedHistory << 1) | (sGpuDraw && !gPortFrameListed));
    if (!sHalf || !sThisDrawn)
        return;
    if (sWorkTick && sWorkTick < FRAME_TICKS * 85 / 100) {
        sHalfFits++;
        sHalfListedFits = gPortFrameListed ? sHalfListedFits + 1 : 0;
    } else {
        sHalfFits = sHalfListedFits = 0;
    }
    bool tryAgain = now - sHalfEnterTick >= (u64)sHalfTry * SYSCLOCK_ARM11;
    if (sHalfFits >= sHalfNeed || (sHalfCpu && sHalfListedFits >= 4) || !sSkipOn || tryAgain) { // (two thirds of a second of drawn frames at 30 a second, or more: sHalfNeed)
        sHalf = 0;
        sSkipHistory = 0;
        sHalfExitTick = now;
        Backend_Log(tryAgain && sHalfFits < sHalfNeed ? "pacing: every frame (tried again after %d s)" : "pacing: every frame", sHalfTry);
    }
}

// --- Video (GPU) ------------------------------------------------------------------------
//
// From pmd-red-3ds (port/3ds/main.c, "GPU"): the CPU converts the picture to
// the 3DS's colours (RGB565) into a plain buffer, which the GPU's transfer
// engine copies into a texture (in the GPU's tiled layout); a rectangle with
// that texture is then drawn on the top screen, scaled by the GPU (bilinear).
// With sdmc:/3ds/sa3-3ds/cpu-video.txt (or if citro3d won't start), the CPU
// copies the picture to the screen instead, as before.

#include "present_shbin.h"

#define TEX_W 512 // the texture: wide and high enough for 400x240
#define TEX_H 256
#define TEX_TRANSFER_FLAGS                                                                  \
    (GX_TRANSFER_FLIP_VERT(1) | GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_RAW_COPY(0) |        \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))
#define SCREEN_TRANSFER_FLAGS                                                               \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |        \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

static C3D_RenderTarget *sTargetTop;
static C3D_Mtx sProjTop;
// sa3-3ds: the game on the bottom screen instead (Settings: gPortScreenBottom,
// view.c), the top one black then; the status text back on the bottom one
// when it's on the top again (GPU video only)
static C3D_RenderTarget *sTargetBot;
// sa3-3ds: the 3D picture, while the 3D slider's up (the game on the top
// screen): the right eye's drawn too, each layer moved by its depth
// (gpudraw.c: GlDepth), the sprites and backgrounds of a frame not drawn
// from its list both as the left eye's
static C3D_RenderTarget *sTargetTopR;
static int s3D;
static float sEye; // (each eye's move at the deepest layer, in pixels: the slider's)
#define EYE_MAX_DEFAULT 8.0f
static float sEyeMax = EYE_MAX_DEFAULT; // (the 3D menu's strength, with debug.txt)
static int sLastFrameListed; // (the last frame shown was drawn from its list: the 3D menu draws it again)
static int sFreezeWanted;  // (with debug.txt: SELECT+X+Y, the game held and the 3D menu shown: FreezeMenu)
static volatile int sSuspended; // in the Home Menu or asleep (or held by the 3D menu): no frames, and that's fine
static C3D_Mtx sProjBot;
static C3D_RenderTarget *sTarget; // (the game's screen's)
static C3D_Mtx *sProj;
static gfxScreen_t sScreen = GFX_TOP;
static int sScrW = 400;     // (its width)
static int sTopBlank;       // (frames the top screen is still to be cleared on: both its buffers)
static gfxScreen_t sConsScreen = GFX_BOTTOM; // (the status text's: the top one while the game's on the bottom, with debug.txt)
extern int gPortDebug;      // (platform.c: debug.txt there: the log, the status text, the test keys and cheats)
extern uint8_t gPortScreenBottom;
extern int gPortScreenDim;  // (view.c: 0-16, the whole picture darkened: Settings' screen switch)
static DVLB_s *sShaderDvlb;
static shaderProgram_s sShader;
static int sProjLoc;
static C3D_Tex sTex;
static uint16_t *sStage; // the converted picture, TEX_W pixels a row (linear memory)
static void *sCopiedTo;  // the top screen's buffer the last copy went into (GpuWaitForSwap)

// (the HOME menu, sleep or closing: citro3d's own hook, called after this
// one, takes the GPU; the worker's list drawing done first)
static aptHookCookie sJobHook;
static void JobAptHook(APT_HookType hook, void *param)
{
    (void)param;
    if (hook != APTHOOK_ONRESTORE && hook != APTHOOK_ONWAKEUP)
        PresentJobWait();
}

static void GpuInit(void)
{
    FILE *flag = fopen(CPU_VIDEO_FLAG, "r");
    if (flag != NULL) {
        fclose(flag);
        Backend_Log("video: CPU (cpu-video.txt)");
        return;
    }
    if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 8)) { // (room for GPU Drawing's rectangles)
        Backend_Log("video: CPU (citro3d did not start)");
        return;
    }
    sTargetTop = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
    sTargetBot = C3D_RenderTargetCreate(240, 320, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
    sTargetTopR = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
    sShaderDvlb = DVLB_ParseFile(sPresentShader, PRESENT_SHADER_SIZE);
    sStage = linearAlloc(TEX_W * TEX_H * 2);
    if (sTargetTop == NULL || sTargetBot == NULL || sShaderDvlb == NULL || sStage == NULL || !C3D_TexInitVRAM(&sTex, TEX_W, TEX_H, GPU_RGB565)) {
        Backend_Log("video: CPU (GPU setup failed)");
        C3D_Fini();
        return;
    }
    memset(sStage, 0, TEX_W * TEX_H * 2);
    aptHook(&sJobHook, JobAptHook, NULL);
    C3D_TexSetFilter(&sTex, GPU_LINEAR, GPU_LINEAR); // (bilinear when scaled; 1:1, each pixel as it is)
    C3D_TexSetWrap(&sTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    C3D_RenderTargetSetOutput(sTargetTop, GFX_TOP, GFX_LEFT, SCREEN_TRANSFER_FLAGS);
    C3D_RenderTargetSetOutput(sTargetBot, GFX_BOTTOM, GFX_LEFT, SCREEN_TRANSFER_FLAGS); // (drawn only while the game's there)
    if (sTargetTopR)
        C3D_RenderTargetSetOutput(sTargetTopR, GFX_TOP, GFX_RIGHT, SCREEN_TRANSFER_FLAGS); // (only in 3D)

    shaderProgramInit(&sShader);
    shaderProgramSetVsh(&sShader, &sShaderDvlb->DVLE[0]);
    C3D_BindProgram(&sShader);
    sProjLoc = shaderInstanceGetUniformLocation(sShader.vertexShader, "projection");
    C3D_AttrInfo *attr = C3D_GetAttrInfo();
    AttrInfo_Init(attr);
    AttrInfo_AddLoader(attr, 0, GPU_FLOAT, 3); // v0: position
    AttrInfo_AddLoader(attr, 1, GPU_FLOAT, 2); // v1: texture coordinates
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_TEXTURE0, GPU_TEXTURE0);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    // Screen pixels, y downwards (the 3DS's screens are turned sideways)
    Mtx_OrthoTilt(&sProjTop, 0.0f, 400.0f, 240.0f, 0.0f, 1.0f, -1.0f, true);
    Mtx_OrthoTilt(&sProjBot, 0.0f, 320.0f, 240.0f, 0.0f, 1.0f, -1.0f, true);
    sTarget = sTargetTop;
    sProj = &sProjTop;
    sGpu = true;
    Backend_Log("video: GPU");
    flag = fopen(NOGPUDRAW_FLAG, "r");
    if (flag != NULL) {
        fclose(flag);
        Backend_Log("gpu drawing: off (no-gpu-drawing.txt)");
    }
    else
        sGpuDraw = GpuDraw_Init(sProjLoc);
}

// The picture's drawing: its texture as it is (GPU Drawing changes these)
static void GpuPictureState(void)
{
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_TEXTURE0, GPU_TEXTURE0);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    C3D_TexEnvInit(C3D_GetTexEnv(1));
    C3D_TexEnvInit(C3D_GetTexEnv(2));
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
}

// GBA BGR555 to RGB565, two pixels at a time (as ToRgb565)
static void GpuConvert(const uint16_t *src, int w, int h)
{
    for (int y = 0; y < h; y++) {
        const uint32_t *s = (const uint32_t *)(src + y * w);
        uint32_t *d = (uint32_t *)(sStage + y * TEX_W);
        for (int x = 0; x < w / 2; x++) {
            uint32_t c = s[x];
            d[x] = ((c & 0x001F001F) << 11) | ((c & 0x03E003E0) << 1) | ((c >> 4) & 0x00200020) | ((c >> 10) & 0x001F001F);
        }
    }
}

// The screen's swap (asked for when the GPU finished copying the picture to
// the framebuffer) happens at its next VBlank; until then it still shows the
// other buffer, the one the next copy goes into: wait for that swap first,
// or the screen tears (pmd-red-3ds, GpuWaitForSwap).
static void GpuWaitForSwap(void)
{
    if (sCopiedTo == NULL)
        return;
    u64 giveUp = svcGetSystemTick() + SYSCLOCK_ARM11 / 30;
    while (gspIsPresentPending(sScreen) && svcGetSystemTick() < giveUp)
        gspWaitForAnyEvent();
    sCopiedTo = NULL;
}

// The picture's lines converted as they were drawn (Backend_LinesDrawn: on
// both cores, the drawing split between them): how many, for which picture
static volatile int sConvertedRows;
static const uint16_t *volatile sConvertedFrame;
static volatile int sConvertedW;

void Backend_LinesDrawn(const uint16_t *frame, int width, int y0, int y1)
{
    if (!sGpu || width > TEX_W || y1 > TEX_H)
        return;
    for (int y = y0; y < y1; y++) {
        const uint32_t *s = (const uint32_t *)(frame + y * width);
        uint32_t *d = (uint32_t *)(sStage + y * TEX_W);
        for (int x = 0; x < width / 2; x++) {
            uint32_t c = s[x];
            d[x] = ((c & 0x001F001F) << 11) | ((c & 0x03E003E0) << 1) | ((c >> 4) & 0x00200020) | ((c >> 10) & 0x001F001F);
        }
    }
    sConvertedFrame = frame;
    sConvertedW = width;
    __atomic_fetch_add(&sConvertedRows, y1 - y0, __ATOMIC_RELEASE);
}

// sa3-3ds: while the game's on the bottom screen, the top one cleared to black
// (in the frame being drawn: its two buffers, a frame each)
static void TopBlank(void)
{
    if (sTopBlank <= 0)
        return;
    sTopBlank--;
    C3D_RenderTargetClear(sTargetTop, C3D_CLEAR_ALL, 0x000000FF, 0);
    C3D_FrameDrawOn(sTargetTop);
}

static void ResetStatusShown(void);

// sa3-3ds: the game to the screen Settings chose (between frames: the last
// one's drawing done and on its screen)
static void ScreenFollow(void)
{
    gfxScreen_t want = (sGpu && gPortScreenBottom) ? GFX_BOTTOM : GFX_TOP;
    if (want == sScreen)
        return;
    GpuWaitForSwap();
    {
        u64 giveUp = svcGetSystemTick() + SYSCLOCK_ARM11 / 30;
        while (gspIsPresentPending(sScreen) && svcGetSystemTick() < giveUp)
            gspWaitForAnyEvent();
    }
    sScreen = want;
    if (want == GFX_BOTTOM) {
        gfxSetDoubleBuffering(GFX_BOTTOM, true); // (drawn by the GPU each frame now)
        sTarget = sTargetBot;
        sProj = &sProjBot;
        sScrW = 320;
        if (gPortDebug) { // (the status text on the top screen meanwhile: single-buffered there, cleared)
            consoleInit(GFX_TOP, &sConsole);
            sConsScreen = GFX_TOP;
            ResetStatusShown();
        } else
            sTopBlank = 2;
    } else {
        sTarget = sTargetTop;
        sProj = &sProjTop;
        sScrW = 400;
        gfxSetDoubleBuffering(GFX_TOP, true); // (the GPU's again)
        consoleInit(GFX_BOTTOM, &sConsole); // (single-buffered again, cleared: the status drawn again)
        sConsScreen = GFX_BOTTOM;
        ResetStatusShown();
    }
    PrintStatus();
}

// sa3-3ds: the 3D picture on or off as the slider goes (between frames, as ScreenFollow)
static void Stereo3DFollow(void)
{
    float slider = osGet3DSliderState();
    int want = sGpu && sTargetTopR != NULL && sScreen == GFX_TOP && slider > 0.0f;
    sEye = want ? slider * sEyeMax : 0.0f;
    if (want == s3D)
        return;
    GpuWaitForSwap();
    {
        u64 giveUp = svcGetSystemTick() + SYSCLOCK_ARM11 / 30;
        while (gspIsPresentPending(GFX_TOP) && svcGetSystemTick() < giveUp)
            gspWaitForAnyEvent();
    }
    gfxSet3D(want != 0);
    s3D = want;
    PrintStatus();
}

// The status text back on the bottom screen (a crash's or the watchdog's)
static void ConsoleBack(void)
{
    if (sScreen != GFX_BOTTOM)
        return;
    sScreen = GFX_TOP;
    sTarget = sTargetTop;
    sProj = &sProjTop;
    sScrW = 400;
    gfxSetDoubleBuffering(GFX_TOP, true);
    consoleInit(GFX_BOTTOM, &sConsole);
    sConsScreen = GFX_BOTTOM;
}

static bool sListedLast; // (the last frame was drawn from its list: GPU Drawing's state left)

static void GpuPresent(const uint16_t *frame, int w, int h, int x, int y, int outW, int outH)
{
    // (unless its lines were all converted as they were drawn)
    if (!(sConvertedFrame == frame && sConvertedW == w && __atomic_load_n(&sConvertedRows, __ATOMIC_ACQUIRE) == h))
        GpuConvert(frame, w, h);
    sConvertedRows = 0;
    sConvertedFrame = NULL;
    if (R_FAILED(svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)sStage, TEX_W * h * 2)))
        GSPGPU_FlushDataCache(sStage, TEX_W * h * 2);

    C3D_FrameBegin(0); // (waits for the last frame's copies)
    // The copy into the texture: in the frame's queue, before its drawing
    C3D_SyncDisplayTransfer((u32 *)sStage, GX_BUFFER_DIM(TEX_W, TEX_H), (u32 *)sTex.data, GX_BUFFER_DIM(TEX_W, TEX_H),
                            TEX_TRANSFER_FLAGS);
    GpuWaitForSwap();

    // The picture's first row is at v = 0, its last at v = h / TEX_H
    float x0 = (float)x, y0 = (float)y, x1 = (float)(x + outW), y1 = (float)(y + outH);
    float u0 = 0.0f, u1 = (float)w / TEX_W, v0 = 0.0f, v1 = (float)h / TEX_H;
    if (outW != w || outH != h) {
        // Scaled (bilinear): the edges' pixels at the edges' texel centres
        u0 = 0.5f / TEX_W; u1 = (w - 0.5f) / TEX_W;
        v0 = 0.5f / TEX_H; v1 = (h - 0.5f) / TEX_H;
    }
    TopBlank();
    sLastFrameListed = 0;
    C3D_RenderTargetClear(sTarget, C3D_CLEAR_ALL, 0x000000FF, 0); // black borders
    C3D_FrameDrawOn(sTarget);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, sProjLoc, sProj);
    if (sListedLast)
        GpuPictureState(); // (after a list: as the picture is drawn)
    sListedLast = false;
    if (gPortScreenDim > 0) { // (sa3-3ds: darkened, as the list's level)
        unsigned lv = 255u * (unsigned)(16 - (gPortScreenDim > 16 ? 16 : gPortScreenDim)) / 16u;
        C3D_TexEnv *env = C3D_GetTexEnv(0);
        C3D_TexEnvInit(env);
        C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_CONSTANT, GPU_TEXTURE0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
        C3D_TexEnvColor(env, 0xFF000000 | (lv << 16) | (lv << 8) | lv);
        sListedLast = true; // (the picture's own state again next time)
    }
    C3D_TexBind(0, &sTex);
    C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
    C3D_ImmSendAttrib(x0, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(u0, v0, 0.0f, 0.0f);
    C3D_ImmSendAttrib(x1, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(u1, v0, 0.0f, 0.0f);
    C3D_ImmSendAttrib(x0, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(u0, v1, 0.0f, 0.0f);
    C3D_ImmSendAttrib(x1, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(u1, v1, 0.0f, 0.0f);
    C3D_ImmDrawEnd();
    if (s3D) { // (sa3-3ds: no layers here: the right eye's the same, flat)
        C3D_RenderTargetClear(sTargetTopR, C3D_CLEAR_ALL, 0x000000FF, 0);
        C3D_FrameDrawOn(sTargetTopR);
        C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
        C3D_ImmSendAttrib(x0, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(u0, v0, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x1, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(u1, v0, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x0, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(u0, v1, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x1, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(u1, v1, 0.0f, 0.0f);
        C3D_ImmDrawEnd();
    }
    sCopiedTo = gfxGetFramebuffer(sScreen, GFX_LEFT, NULL, NULL);
    C3D_FrameEnd(GX_CMDLIST_FLUSH); // (only the command list: the picture was flushed)
}

// --- Video (CPU copy) -----------------------------------------------------------
//
// The top screen's framebuffer is 240 pixels per column, columns left to
// right, each column from the bottom of the screen up: pixel (x, y) is at
// fb[x * 240 + 239 - y]. RGB565.

#define TOP_W 400
#define TOP_H 240

static inline uint16_t ToRgb565(uint16_t c)
{
    return (uint16_t)(((c & 0x1F) << 11) | ((c & 0x3E0) << 1) | ((c >> 4) & 0x20) | ((c >> 10) & 0x1F));
}

static uint16_t sScaleX[TOP_W], sScaleY[TOP_H]; // output pixel -> source pixel (1.5x)

static void BuildScaleMaps(void)
{
    for (int i = 0; i < TOP_W; i++)
        sScaleX[i] = (uint16_t)(i * 2 / 3);
    for (int i = 0; i < TOP_H; i++)
        sScaleY[i] = (uint16_t)(i * 2 / 3);
}

static void ClearTop(void)
{
    if (sGpu)
        return; // (the GPU clears around the picture every frame)
    for (int i = 0; i < 2; i++) {
        memset(gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL), 0, TOP_W * TOP_H * 2);
        gfxScreenSwapBuffers(GFX_TOP, false);
    }
}

void Backend_DrawStart(void)
{
    Part(T_GAME);
    PresentJobWait(); // (the last frame's list drawn: its textures and the caches free)
    ScreenFollow(); // (sa3-3ds: the game's screen, Settings' choice)
    Stereo3DFollow(); // (... and the 3D slider)
    { // (the backgrounds described past the screen's edges as far as the deepest moves: ppu.c)
        extern int gPort3DMargin;
        float most = 0.0f;
        for (int k = 0; k < 4; k++) {
            float d = fabsf(gGlDepthBg[k]);
            if (d > most) most = d;
        }
        int m = s3D ? (int)ceilf(sEye * most) + 1 : 0;
        gPort3DMargin = m > 48 ? 48 : m;
    }
    Part(T_JOBWAIT);
    sDrawStartTick = sMarkTick;
}

// The last picture shown, for the crash handler's screenshot
static const uint16_t *sShotFrame;
static int sShotW, sShotH;

void Backend_Present(const uint16_t *frame, int width, int height)
{
    static int lastW, lastH;
    PresentJobWait();
    sShotFrame = frame;
    sShotW = width;
    sShotH = height;
    Part(T_DRAW);
    sMeterDrawn++;
    if (width != lastW || height != lastH) {
        // (the wide view on or off: view.c) the old picture's borders cleared
        lastW = width;
        lastH = height;
        if (!sGpu)
            ClearTop();
        PrintStatus();
    }
    int scaled = sScaled && width * 3 / 2 <= sScrW && height * 3 / 2 <= TOP_H;
    int outW = scaled ? width * 3 / 2 : width;
    int outH = scaled ? height * 3 / 2 : height;
    if (outW > sScrW) { // (sa3-3ds: the 3DS size's 400 on the bottom screen: made smaller to fit)
        outH = outH * sScrW / outW;
        outW = sScrW;
    }
    if (outH > TOP_H)
        outH = TOP_H;
    int ox = (sScrW - outW) / 2;
    int oy = (TOP_H - outH) / 2;

    if (sGpu) {
        GpuPresent(frame, width, height, ox, oy, outW, outH);
        Part(T_PRESENT);
        sDrawCost = (sDrawCost * 7 + (sMarkTick - sDrawStartTick)) / 8;
        return;
    }

    uint16_t *fb = (uint16_t *)gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
    for (int x = 0; x < outW; x++) {
        int sx = scaled ? sScaleX[x] : x;
        // column x + ox, from screen row oy + outH - 1 (bottom) up to oy
        uint16_t *col = fb + (x + ox) * TOP_H + (TOP_H - 1 - (oy + outH - 1));
        const uint16_t *src = frame + sx;
        if (scaled) {
            for (int y = outH - 1; y >= 0; y--)
                *col++ = ToRgb565(src[sScaleY[y] * width]);
        } else {
            for (int y = outH - 1; y >= 0; y--)
                *col++ = ToRgb565(src[y * width]);
        }
    }
    FlushScreen(GFX_TOP);
    gfxScreenSwapBuffers(GFX_TOP, false); // (shown at the next VBlank)
    Part(T_PRESENT);
    sDrawCost = (sDrawCost * 7 + (sMarkTick - sDrawStartTick)) / 8;
}

// --- GPU Drawing (gpudraw.c) ------------------------------------------------------

int Backend_GpuListMode(void)
{
    return sGpu && sGpuDraw && sDebugDraw != 2 ? 3 : 0;
}

// The frame's drawing list (width x height), drawn by the GPU where the
// picture would be (Backend_Present's place and scale)
void Backend_PresentList(int width, int height)
{
    static int lastW, lastH;
    sShotFrame = NULL; // (the crash handler's screenshot: no picture in memory)
    Part(T_DRAW);
    sMeterDrawn++;
    sMeterListed++;
    if (width != lastW || height != lastH) {
        lastW = width;
        lastH = height;
        PrintStatus();
    }
    int scaled = sScaled && width * 3 / 2 <= sScrW && height * 3 / 2 <= TOP_H;
    int outW = scaled ? width * 3 / 2 : width;
    int outH = scaled ? height * 3 / 2 : height;
    if (outW > sScrW) { // (sa3-3ds: the 3DS size's 400 on the bottom screen: made smaller to fit)
        outH = outH * sScrW / outW;
        outW = sScrW;
    }
    if (outH > TOP_H)
        outH = TOP_H;
    int ox = (sScrW - outW) / 2;
    int oy = (TOP_H - outH) / 2;
    sListDescribe += sMarkTick - sDrawStartTick;
    sJobOx = ox;
    sJobOy = oy;
    sJobW = outW;
    sJobH = outH;
    sListedLast = true;
    sLastFrameListed = 1;
    if (sWorkerCore >= 0) // (on the worker, after its part of this frame: PresentJobTake)
        __atomic_store_n(&sPresentJob, 1, __ATOMIC_RELEASE);
    else {
        PresentJobRun();
        PresentJobEnd();
    }
    Part(T_PRESENT);
    sDrawCost = (sDrawCost * 7 + (sMarkTick - sDrawStartTick)) / 8;
}

static void PresentJobRun(void)
{
    u64 w0 = svcGetSystemTick();
    C3D_FrameBegin(0); // (waits for the last frame: the GPU is done with the textures)
    sListGpuWait += svcGetSystemTick() - w0;
    u64 w1 = svcGetSystemTick();
    TopBlank();
    if (s3D) { // (sa3-3ds: the two eyes', each layer moved by its depth: behind the screen apart, in front crossed)
        gGlEye = -sEye;
        GpuDraw_List(sTarget, sProj, sJobOx, sJobOy, sJobW, sJobH);
        gGlEye = sEye;
        GpuDraw_ListAgain(sTargetTopR, sProj, sJobOx, sJobOy, sJobW, sJobH);
        gGlEye = 0.0f;
    } else
        GpuDraw_List(sTarget, sProj, sJobOx, sJobOy, sJobW, sJobH);
    u64 w2 = svcGetSystemTick();
    sListCmds += w2 - w1; // (the textures' part: taken off, the meter)
    sPresentEndPending = 1;
}

static void PresentJobEnd(void)
{
    if (!sPresentEndPending)
        return;
    sPresentEndPending = 0;
    // (the last picture shown before this one's copy to the screen, which
    // the frame end starts: waited for here, not on the worker, where it
    // kept the main core waiting for the worker until the screen's swap)
    u64 w0 = svcGetSystemTick();
    GpuWaitForSwap();
    u64 w = svcGetSystemTick();
    sListGpuWait += w - w0;
    sCopiedTo = gfxGetFramebuffer(sScreen, GFX_LEFT, NULL, NULL);
    C3D_FrameEnd(GX_CMDLIST_FLUSH); // (only the command list: the textures were flushed)
    sListEnd += svcGetSystemTick() - w;
}

// --- Bottom screen: status text ---------------------------------------------------

// sa3-3ds: the bottom screen's status, cheaply. It was printed whole once a
// second (about 600 characters through printf, each drawn pixel by pixel:
// ~20 ms on an Old 3DS, a frame lost every second, the fps bouncing 57-61).
// Now PrintStatus only writes the wanted text here; StatusTick draws the
// characters that differ from what is on the screen, a few a frame, and
// flushes only their columns.
#define ST_ROWS 30
#define ST_COLS 40
#define ST_PER_FRAME 12
static char sStWant[ST_ROWS][ST_COLS], sStHave[ST_ROWS][ST_COLS];
static uint8_t sStWantAttr[ST_ROWS], sStHaveAttr[ST_ROWS]; // (0 plain, 1 bold, 2 red, 3 yellow)
static int sStDirty; // (something may differ)
static int sStRow; // (PrintStatus: the next row)

static void StLine(int attr, const char *fmt, ...)
{
    if (sStRow >= ST_ROWS)
        return;
    char buf[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    int n = (int)strlen(buf);
    for (int c = 0; c < ST_COLS; c++)
        sStWant[sStRow][c] = c < n ? buf[c] : ' ';
    sStWantAttr[sStRow] = (uint8_t)attr;
    sStRow++;
}

static void StatusTick(void)
{
    if (!sStDirty || !gPortDebug || sScreen == sConsScreen) // (sa3-3ds: with debug.txt only; not over the game)
        return;
    static const char *const attrs[4] = { "\x1b[0m", "\x1b[0m\x1b[1m", "\x1b[0m\x1b[31m", "\x1b[0m\x1b[33m" };
    int budget = ST_PER_FRAME, minCol = ST_COLS, maxCol = -1, left = 0;
    consoleSelect(&sConsole);
    for (int r = 0; r < ST_ROWS; r++) {
        if (sStWantAttr[r] != sStHaveAttr[r]) { // (a line's colour changed: all of it again)
            memset(sStHave[r], 0, ST_COLS);
            sStHaveAttr[r] = sStWantAttr[r];
        }
        for (int c = 0; c < ST_COLS; c++) {
            if (sStWant[r][c] == sStHave[r][c])
                continue;
            if (budget == 0) {
                left = 1;
                break;
            }
            // (a run of differing characters on the row, drawn with one printf)
            int e = c;
            while (e < ST_COLS && e - c < budget && sStWant[r][e] != sStHave[r][e])
                e++;
            if (r == ST_ROWS - 1 && e == ST_COLS)
                e--; // (the screen's last character: printing it would scroll the console)
            if (e <= c)
                continue;
            printf("\x1b[%d;%dH%s%.*s\x1b[0m", r + 1, c + 1, attrs[sStWantAttr[r]], e - c, &sStWant[r][c]);
            memcpy(&sStHave[r][c], &sStWant[r][c], (size_t)(e - c));
            budget -= e - c;
            if (c < minCol) minCol = c;
            if (e - 1 > maxCol) maxCol = e - 1;
            c = e - 1;
        }
        if (left)
            break;
    }
    sStDirty = left;
    if (maxCol >= minCol) { // (the bottom screen's framebuffer is in columns: 8 of them a character)
        u16 w, h;
        uint8_t *fb = gfxGetFramebuffer(sConsScreen, GFX_LEFT, &w, &h);
        // (w: the column's height in pixels (240), h: the screen's width (320, the top's 400))
        FlushRange(fb + (size_t)minCol * 8 * w * 2, (u32)(maxCol - minCol + 1) * 8 * w * 2);
    }
}

static void ResetStatusShown(void)
{
    memset(sStHave, ' ', sizeof(sStHave)); // (the console cleared: spaces there)
    memset(sStHaveAttr, 0, sizeof(sStHaveAttr));
}

static void PrintStatus(void)
{
    static int sStInit;
    if (!sStInit) { // (the console starts cleared: spaces there)
        memset(sStHave, ' ', sizeof(sStHave));
        sStInit = 1;
    }
    sStRow = 0;
    StLine(1, "Sonic Advance 3");
    StLine(0, "sa3-3ds (early test build)");
    StLine(0, "");
    StLine(0, "Picture: %dx%d %s", Port_DisplayWidth(), Port_DisplayHeight(),
           (sScaled && Port_DisplayWidth() * 3 / 2 <= TOP_W) ? "1.5x" : "1:1 ");
    StLine(0, "Video  : %s%s", !sGpu ? "CPU" : sGpuDraw ? "GPU (drawing)" : "GPU", s3D ? ", 3D" : "");
    if (sWorkerCore < 0)
        StLine(0, "Sound  : main core");
    else
        StLine(0, "Sound  : core %d", sWorkerCore);
    StLine(0, "Y      : 1:1 / 1.5x");
    StLine(0, "X      : wide view %s", Port_WideViewWanted() ? "on " : "off");
    if (Port_WideViewWanted() != Port_WideViewOn() && Port_WideViewWanted())
        StLine(0, "         (in the next area that has it)");
    else if (Port_WideViewWanted() != Port_WideViewOn())
        StLine(0, "         (from the next area)");
    else
        StLine(0, "");
    StLine(0, "Touch  : frame skip %s", sSkipOn ? "on " : "off");
    if (sDumpNote == 1)
        StLine(0, "Corner : dumping the next frame...");
    else if (sDumpNote == 2)
        StLine(0, "Corner : saved dump-%03d.bin", sDumpNum);
    else if (sDumpNote == 3)
        StLine(2, "Corner : couldn't save the dump");
    else
        StLine(0, "Corner : frame dump (bottom right)");
    StLine(0, "Test   : %s (bottom left)", sDebugDraw == 0 ? "normal" : sDebugDraw == 1 ? "cache: main core" : "CPU drawing");
    StLine(0, "HOME   : exit");
    StLine(0, "");
    StLine(0, "Speed  : %5.1f fps", (double)sFps);
    StLine(0, "Drawn  : %5.1f fps", (double)sDrawnFps);
    if (!sAudioOn) {
        StLine(0, "");
        StLine(3, "No sound: sdmc:/3ds/dspfirm.cdc missing.");
    }
    if (sLog) {
        StLine(0, "");
        StLine(0, "Logging to %s", LOG_PATH);
    }
    // (the rows below: blank)
    for (int r = sStRow; r < ST_ROWS; r++) {
        memset(sStWant[r], ' ', ST_COLS);
        sStWantAttr[r] = 0;
    }
    sStDirty = 1;
}

// --- Input -------------------------------------------------------------------------

uint16_t Backend_PollKeys(void)
{
    hidScanInput();
    u32 down = hidKeysDown();
    { // sa3-3ds: testing cheats (player.c: Port_StageCheats): L+X the magnetic
      // shield, L+Y invincibility on/off, L+R 5 lives and 50 rings, L+SELECT
      // moon jump on/off. With L held, X, Y and SELECT are only these.
        extern int gPortCheats;
        u32 held = hidKeysHeld();
        int cheat = 0;
        // (sa3-3ds: SELECT+X+Y, with debug.txt: the game held at the frame's end, the 3D menu)
        if (gPortDebug && (held & (KEY_SELECT | KEY_X | KEY_Y)) == (KEY_SELECT | KEY_X | KEY_Y)
            && (down & (KEY_SELECT | KEY_X | KEY_Y))) {
            sFreezeWanted = 1;
            down &= ~(u32)(KEY_SELECT | KEY_X | KEY_Y);
        }
        if (gPortDebug && (held & KEY_SELECT))
            down &= ~(u32)(KEY_X | KEY_Y); // (on the way to it: not the view's or the zoom's)
        if ((held & KEY_L) && gPortDebug) { // (sa3-3ds: with debug.txt only)
            if (down & KEY_X) cheat |= 1;
            if (down & KEY_Y) cheat |= 2;
            if ((held & KEY_R) && (down & (KEY_L | KEY_R))) cheat |= 4;
            if (down & KEY_SELECT) cheat |= 16;
            down &= ~(u32)(KEY_X | KEY_Y);
        }
        gPortCheats = cheat;
    }
    if (down & KEY_Y) {
        sScaled = !sScaled;
        ClearTop();
        PrintStatus();
    }
    if ((down & KEY_X) && gPortDebug) { // (sa3-3ds: testing only; Settings' screen size otherwise)
        Port_ToggleWideView(); // (from the next area on: view.c)
        PrintStatus();
    }
    if ((down & KEY_TOUCH) && gPortDebug) { // (sa3-3ds: the test switch and dumps, with debug.txt only)
        touchPosition t;
        hidTouchRead(&t);
        if (t.px < 80 && t.py >= 180) { // the bottom-left corner: the test switch
            sDebugDraw = (sDebugDraw + 1) % 3;
            gPortEarlyPrepOff = sDebugDraw == 1;
            Backend_Log("test switch: %s", sDebugDraw == 0 ? "normal" : sDebugDraw == 1 ? "cache on main core" : "CPU drawing");
        } else if (t.px >= 240 && t.py >= 180) {
            Port_RequestDump(); // the bottom-right corner: a frame dump
            sDumpNote = 1;
        } else {
            sSkipOn = !sSkipOn;
        }
        PrintStatus();
    }
    u32 h = hidKeysHeld();
    uint16_t k = 0;
    if (h & KEY_A) k |= PORT_KEY_A;
    if (h & KEY_B) k |= PORT_KEY_B;
    if ((h & KEY_SELECT) && !((h & KEY_L) && gPortDebug)) k |= PORT_KEY_SELECT; // (L+SELECT: the moon jump cheat's)
    if (h & KEY_START) k |= PORT_KEY_START;
    if (h & KEY_RIGHT) k |= PORT_KEY_RIGHT; // (KEY_RIGHT etc. cover the D-pad and the Circle Pad)
    if (h & KEY_LEFT) k |= PORT_KEY_LEFT;
    if (h & KEY_UP) k |= PORT_KEY_UP;
    if (h & KEY_DOWN) k |= PORT_KEY_DOWN;
    if (h & (KEY_R | KEY_ZR)) k |= PORT_KEY_R;
    if (h & (KEY_L | KEY_ZL)) k |= PORT_KEY_L;
    // The GBA can't press opposite directions together; the game may not expect it.
    if ((k & (PORT_KEY_LEFT | PORT_KEY_RIGHT)) == (PORT_KEY_LEFT | PORT_KEY_RIGHT))
        k &= ~(PORT_KEY_LEFT | PORT_KEY_RIGHT);
    if ((k & (PORT_KEY_UP | PORT_KEY_DOWN)) == (PORT_KEY_UP | PORT_KEY_DOWN))
        k &= ~(PORT_KEY_UP | PORT_KEY_DOWN);
    return k;
}

// --- Audio -------------------------------------------------------------------------

#define AUDIO_BUFS 16
#define AUDIO_MAX_SAMPLES 1024
// A little sound kept queued ahead (in game frames' worth): the game hands
// over a frame of sound per frame, and a frame drawn late (30 ms and more on
// an Old 3DS: drawn frames take turns with quick undrawn ones) would
// otherwise leave the DSP with nothing to play until it comes, a gap every
// other frame (a buzz over long sounds, like the spin dash's). After a gap
// (and at start) some silence goes in first, to build the lead up again.
// The 3DS refreshes at ~59.83 Hz, a little slower than the 48 kHz played
// out takes 800 samples a frame: the rate it is played at follows how much
// is queued, slowly (over a couple of seconds) and by 0.4% at most, to keep
// the lead about the same. (Following it faster, by up to 1%, bent the
// pitch audibly up and down around slowdowns.) Far too much queued (the
// game caught up after a slowdown): a frame's sound is left out.
#define AUDIO_LEAD 4

static int sAudioRate;
static float sAudioPlayRate;
static float sAudioQueued = AUDIO_LEAD; // (the buffers queued, on average)
static ndspWaveBuf sWave[AUDIO_BUFS];
static int16_t *sWaveData;

static void AudioInit(void)
{
    if (R_FAILED(ndspInit()))
        return; // no dspfirm.cdc: run silently
    sWaveData = linearAlloc(AUDIO_BUFS * AUDIO_MAX_SAMPLES * 2 * sizeof(int16_t));
    if (!sWaveData) {
        ndspExit();
        return;
    }
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    float mix[12] = { 1.0f, 1.0f };
    ndspChnSetMix(0, mix);
    memset(sWave, 0, sizeof(sWave));
    for (int i = 0; i < AUDIO_BUFS; i++) {
        sWave[i].data_pcm16 = sWaveData + i * AUDIO_MAX_SAMPLES * 2;
        sWave[i].status = NDSP_WBUF_DONE;
    }
    sAudioOn = 1;
}

// Queues count samples (silence if stereo is NULL); false: no buffer free
static bool AudioAdd(const int16_t *stereo, int count)
{
    for (int i = 0; i < AUDIO_BUFS; i++) {
        ndspWaveBuf *wb = &sWave[i];
        if (wb->status != NDSP_WBUF_DONE && wb->status != NDSP_WBUF_FREE)
            continue;
        if (stereo)
            memcpy(wb->data_pcm16, stereo, (size_t)count * 4);
        else
            memset(wb->data_pcm16, 0, (size_t)count * 4);
        wb->nsamples = (u32)count;
        FlushRange(wb->data_pcm16, (u32)count * 4);
        ndspChnWaveBufAdd(0, wb);
        return true;
    }
    return false;
}

void Backend_QueueAudio(const int16_t *stereo, int count, int rate)
{
    if (!sAudioOn || count <= 0)
        return;
    if (count > AUDIO_MAX_SAMPLES)
        count = AUDIO_MAX_SAMPLES;
    int queued = 0;
    for (int i = 0; i < AUDIO_BUFS; i++)
        if (sWave[i].status == NDSP_WBUF_QUEUED || sWave[i].status == NDSP_WBUF_PLAYING)
            queued++;
    if (queued == 0) { // (at start, or after a gap: the lead built up again)
        for (int i = 0; i < AUDIO_LEAD - 1; i++)
            AudioAdd(NULL, count);
        queued = AUDIO_LEAD - 1;
        sAudioQueued = AUDIO_LEAD;
    }
    if (queued >= AUDIO_LEAD + 6)
        return; // (far ahead: this frame's left out)
    sAudioQueued += ((float)queued - sAudioQueued) / 128.0f;
    float adjust = 1.0f + 0.002f * (sAudioQueued - (AUDIO_LEAD - 0.5f));
    if (adjust < 0.996f)
        adjust = 0.996f;
    else if (adjust > 1.004f)
        adjust = 1.004f;
    float playRate = (float)rate * adjust;
    float change = playRate - sAudioPlayRate;
    if (rate != sAudioRate || change > 2.0f || change < -2.0f) {
        sAudioRate = rate;
        sAudioPlayRate = playRate;
        ndspChnSetRate(0, playRate);
    }
    AudioAdd(stereo, count);
}

// --- Saves -------------------------------------------------------------------------

static const uint8_t *sSaveData;
static uint32_t sSaveSize;
static int sSaveDirty;

bool Backend_LoadSave(uint8_t *data, uint32_t size)
{
    FILE *f = fopen(SAVE_PATH, "rb");
    if (!f)
        f = fopen(SAVE_TMP_PATH, "rb"); // (cut off between FlushSave's remove and rename)
    if (!f)
        return false;
    size_t n = fread(data, 1, size, f);
    fclose(f);
    Backend_Log("save: loaded %u bytes", (unsigned)n);
    return n == size;
}

void Backend_StoreSave(const uint8_t *data, uint32_t size)
{
    // Written at the end of the frame, once.
    sSaveData = data;
    sSaveSize = size;
    sSaveDirty = 1;
}

static void WriteSave(const uint8_t *data, uint32_t size)
{
    // Write a new file and swap it in, so a power cut can't leave half a save.
    FILE *f = fopen(SAVE_TMP_PATH, "wb");
    if (!f) {
        Backend_Log("save: can't write %s", SAVE_TMP_PATH);
        return;
    }
    size_t n = fwrite(data, 1, size, f);
    fclose(f);
    if (n != size) {
        Backend_Log("save: short write");
        return;
    }
    remove(SAVE_PATH);
    rename(SAVE_TMP_PATH, SAVE_PATH);
    Backend_Log("save: written");
}

// sa3-3ds: written by a thread of its own, from a copy (the SD card took
// 120-180 ms, the game held meanwhile: a hitch at each save, as Settings'
// changes are kept)
static uint8_t *sSaveCopy;
static volatile int sSaveBusy; // (the thread writing sSaveCopy)
static LightEvent sSaveEvent;
static volatile int sSaveThreadOn;

static void SaveWriter(void *arg)
{
    (void)arg;
    for (;;) {
        LightEvent_Wait(&sSaveEvent);
        if (!sSaveThreadOn)
            break;
        WriteSave(sSaveCopy, sSaveSize);
        __atomic_store_n(&sSaveBusy, 0, __ATOMIC_RELEASE);
    }
}

static void SaveWriterStart(void)
{
    LightEvent_Init(&sSaveEvent, RESET_ONESHOT);
    sSaveCopy = malloc(128 * 1024);
    sSaveThreadOn = sSaveCopy != NULL && threadCreate(SaveWriter, NULL, 16 * 1024, 0x3E, -2, true) != NULL;
}

static void SaveWait(void)
{
    while (__atomic_load_n(&sSaveBusy, __ATOMIC_ACQUIRE))
        svcSleepThread(2 * 1000 * 1000LL);
}

static void FlushSave(void)
{
    if (!sSaveDirty)
        return;
    if (!sSaveThreadOn || sSaveSize > 128 * 1024) {
        sSaveDirty = 0;
        WriteSave(sSaveData, sSaveSize);
        return;
    }
    if (__atomic_load_n(&sSaveBusy, __ATOMIC_ACQUIRE))
        return; // (the last still being written: this one after it)
    sSaveDirty = 0;
    memcpy(sSaveCopy, sSaveData, sSaveSize);
    __atomic_store_n(&sSaveBusy, 1, __ATOMIC_RELEASE);
    LightEvent_Signal(&sSaveEvent);
}

// --- Frame dump ----------------------------------------------------------------------
//
// sdmc:/3ds/sa3-3ds/dump-NNN.bin, the next free number: the video state of a
// frame (port.h), for tools/test/render_dump. It holds the game's graphics:
// keep it to yourself.

void Backend_SaveDump(const void *data, uint32_t size)
{
    char path[64];
    for (int n = 1; n < 1000; n++) {
        snprintf(path, sizeof(path), DATA_DIR "/dump-%03d.bin", n);
        struct stat st;
        if (stat(path, &st) == 0)
            continue;
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        bool ok = fd >= 0 && write(fd, data, size) == (ssize_t)size;
        if (fd >= 0)
            close(fd);
        sDumpNum = n;
        sDumpNote = ok ? 2 : 3;
        Backend_Log("dump: %s %s (frame %lu%s)", path, ok ? "saved" : "FAILED", (unsigned long)Port_FrameCount(),
                    LevelTimeText());
        PrintStatus();
        return;
    }
    sDumpNote = 3;
    PrintStatus();
}

// --- Frame end, log, errors ---------------------------------------------------------

static void Shutdown(void)
{
    SaveWait(); // (sa3-3ds: the one being written finished, the last written here)
    sSaveThreadOn = 0;
    FlushSave();
    if (sAudioOn) {
        ndspExit();
        linearFree(sWaveData);
    }
    if (sGpu) {
        PresentJobWait();
        C3D_Fini();
    }
    sLogWriterRun = 0;
    LogWrite();
    if (sLog)
        close(sLogFd);
    gfxExit();
}

static void FreezeMenu(void);

void Backend_EndFrame(void)
{
    FlushSave();
    // (the bottom screen's text is flushed where it's written: PrintStatus)
    Part(T_OTHER);
    PresentJobFinish(0); // (the list drawn on the worker: its frame ended as soon as it's done)
    if (__atomic_load_n(&sPresentJob, __ATOMIC_ACQUIRE) != 0) { // (not done: sent after the wait)
        sMeterHandoffLate++;
        sHandoffMissTick = svcGetSystemTick();
    }
    PacingFrameEnd();
    WaitForFrame();
    PresentJobFinish(0);
    sFrameStartTick = svcGetSystemTick();
    Part(T_WAIT);
    FrameTimed();
    MeterEndFrame();
    if (!aptMainLoop()) {
        Shutdown();
        exit(0);
    }
    if (sFreezeWanted)
        FreezeMenu();
}

// sa3-3ds: the 3D menu (debug.txt: SELECT+X+Y): the game held on its last
// frame, drawn again each refresh with the depths being changed, the menu on
// the status text's screen. Up and Down choose, Left and Right change (Y and
// X: by ten steps), SELECT the one chosen back to its default, B, START or
// SELECT+X+Y again: on with the game. The values kept till the game's
// closed, and logged.
static void FreezeMenu(void)
{
    static const char *const names[9] = { "Strength (px)", "BG prio 0", "BG prio 1", "BG prio 2", "BG prio 3",
                                          "Sprite prio 0", "Sprite prio 1", "Sprite prio 2", "Sprite prio 3" };
    int sel = 0, redraw = 1;
    sFreezeWanted = 0;
    PresentJobWait();
    sSuspended = 1; // (the watchdog: no frames meanwhile, and that's fine)
    consoleSelect(&sConsole);
    consoleClear();
    hidSetRepeatParameters(18, 4);
    // (the keys of SELECT+X+Y let go first)
    while (aptMainLoop()) {
        hidScanInput();
        if (!(hidKeysHeld() & (KEY_SELECT | KEY_X | KEY_Y)))
            break;
        gspWaitForVBlank();
    }
    while (aptMainLoop()) {
        hidScanInput();
        u32 down = hidKeysDown(), rep = hidKeysDownRepeat(), held = hidKeysHeld();
        if ((down & (KEY_B | KEY_START))
            || ((held & (KEY_SELECT | KEY_X | KEY_Y)) == (KEY_SELECT | KEY_X | KEY_Y) && (down & (KEY_SELECT | KEY_X | KEY_Y))))
            break;
        if (rep & KEY_DOWN) { sel = (sel + 1) % 9; redraw = 1; }
        if (rep & KEY_UP) { sel = (sel + 8) % 9; redraw = 1; }
        float *v = sel == 0 ? &sEyeMax : sel <= 4 ? &gGlDepthBg[sel - 1] : &gGlDepthObj[sel - 5];
        float step = sel == 0 ? 0.5f : 0.05f;
        int steps = ((rep & KEY_RIGHT) ? 1 : 0) - ((rep & KEY_LEFT) ? 1 : 0) + ((rep & KEY_X) ? 10 : 0) - ((rep & KEY_Y) ? 10 : 0);
        if (steps && !(held & KEY_SELECT)) {
            *v += step * (float)steps;
            if (sel == 0)
                *v = *v < 0.0f ? 0.0f : *v > 20.0f ? 20.0f : *v;
            else
                *v = *v < -3.0f ? -3.0f : *v > 3.0f ? 3.0f : *v;
            *v = roundf(*v / step) * step; // (no float drift)
            redraw = 1;
        }
        if ((down & KEY_SELECT) && !(held & (KEY_X | KEY_Y))) {
            *v = sel == 0 ? EYE_MAX_DEFAULT : sel <= 4 ? gGlDepthBgDefault[sel - 1] : gGlDepthObjDefault[sel - 5];
            redraw = 1;
        }
        float slider = osGet3DSliderState();
        Stereo3DFollow();
        static float lastSlider = -1.0f;
        if (slider != lastSlider) {
            lastSlider = slider;
            redraw = 1;
        }
        if (redraw) {
            redraw = 0;
            printf("\x1b[1;1H\x1b[0m\x1b[1m3D depths (game held)\x1b[0m                  \n\n");
            printf("3D slider %3d%%  %s                \n", (int)(slider * 100.0f + 0.5f),
                   !sLastFrameListed ? "(this frame: flat)" : s3D ? "(3D on)" : "(slider down: flat)");
            printf("Depth: + behind the screen, - out\n");
            printf("Moved per eye: depth x strength x slider\n\n");
            for (int i = 0; i < 9; i++) {
                float val = i == 0 ? sEyeMax : i <= 4 ? gGlDepthBg[i - 1] : gGlDepthObj[i - 5];
                float px = i == 0 ? sEye : roundf(sEye * val);
                printf("%s%c %-14s %6.2f   %+5.1f px\x1b[0m   \n", i == sel ? "\x1b[33m" : "", i == sel ? '>' : ' ',
                       names[i], (double)val, (double)px);
                if (i == 0 || i == 4)
                    printf("\n");
            }
            printf("\nUp/Down: choose  Left/Right: change\n");
            printf("Y/X: by ten  SELECT: default\n");
            printf("B, START or SELECT+X+Y: carry on\n");
            // (the frame again, with these depths)
            if (sLastFrameListed && sGpu) {
                PresentJobRun();
                PresentJobEnd();
            }
        }
        gspWaitForVBlank();
    }
    Backend_Log("3D depths: strength %.2f, BG %.2f %.2f %.2f %.2f, sprites %.2f %.2f %.2f %.2f", (double)sEyeMax,
                (double)gGlDepthBg[0], (double)gGlDepthBg[1], (double)gGlDepthBg[2], (double)gGlDepthBg[3],
                (double)gGlDepthObj[0], (double)gGlDepthObj[1], (double)gGlDepthObj[2], (double)gGlDepthObj[3]);
    // (the keys let go before the game has them again; the status text back)
    while (aptMainLoop()) {
        hidScanInput();
        if (!(hidKeysHeld() & (KEY_SELECT | KEY_X | KEY_Y | KEY_B | KEY_START)))
            break;
        gspWaitForVBlank();
    }
    consoleClear();
    ResetStatusShown();
    PrintStatus();
    sSuspended = 0;
    sDeadline = 0; // (the pacing from now)
}

static LightLock sLogLock;

// The log's lines are kept in memory and written to the SD card by a thread
// of the lowest priority (it runs while the game waits for the screen), so
// the game doesn't stop for the card (50-60 ms a write). If the buffer
// fills before the thread gets to it, the line is written right away.
#define LOG_BUF 16384
static char sLogBuf[LOG_BUF];
static int sLogLen;

static void LogWrite(void)
{
    static char out[LOG_BUF];
    LightLock_Lock(&sLogLock);
    int n = sLogLen;
    memcpy(out, sLogBuf, n);
    sLogLen = 0;
    LightLock_Unlock(&sLogLock);
    if (n > 0 && sLog)
        write(sLogFd, out, (size_t)n);
}

static void LogWriter(void *arg)
{
    while (sLogWriterRun) {
        svcSleepThread(500 * 1000 * 1000LL);
        LogWrite();
    }
}

void Backend_Log(const char *fmt, ...)
{
    char buf[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    svcOutputDebugString(buf, (s32)strlen(buf));
    if (sLog) {
        int len = (int)strlen(buf);
        LightLock_Lock(&sLogLock);
        bool full = sLogLen + len + 1 > LOG_BUF;
        if (!full) {
            memcpy(sLogBuf + sLogLen, buf, len);
            sLogBuf[sLogLen + len] = '\n';
            sLogLen += len + 1;
        }
        LightLock_Unlock(&sLogLock);
        if (full) {
            LogWrite();
            LightLock_Lock(&sLogLock);
            if (sLogLen + len + 1 <= LOG_BUF) {
                memcpy(sLogBuf + sLogLen, buf, len);
                sLogBuf[sLogLen + len] = '\n';
                sLogLen += len + 1;
            }
            LightLock_Unlock(&sLogLock);
        }
        if (!sLogWriterRun)
            LogWrite(); // (no writer thread: at once)
    }
}

// --- Watchdog -------------------------------------------------------------------------
//
// A higher-priority thread that notices when frames stop coming. Then it
// shows on the bottom screen (and logs) what the game was doing, sampled a
// few times so a loop between several tasks shows up, and lets START+SELECT
// quit, since HOME can't work while the main thread is stuck.

static volatile int sWatchdogRun = 1;
static aptHookCookie sAptHook;

static void OnApt(APT_HookType hook, void *param)
{
    if (hook == APTHOOK_ONSUSPEND || hook == APTHOOK_ONSLEEP) {
        sSuspended = 1;
        // (sa3-3ds: an Old 3DS's system core given back while the game's away, as pmd-red-3ds does: the HOME
        // Menu and what's opened from it slowed otherwise; the worker has nothing to do meanwhile)
        if (sWorkerCore == 1)
            APT_SetAppCpuTimeLimit(5);
    } else if (hook == APTHOOK_ONRESTORE || hook == APTHOOK_ONWAKEUP) {
        if (sWorkerCore == 1)
            APT_SetAppCpuTimeLimit(75);
        sSuspended = 0;
    }
}

static void Watchdog(void *arg)
{
    u32 lastFrame = Port_FrameCount();
    u64 lastChange = svcGetSystemTick();
    int reported = 0;
    while (sWatchdogRun) {
        svcSleepThread(250 * 1000 * 1000LL); // 0.25 s
        u32 frame = Port_FrameCount();
        u64 now = svcGetSystemTick();
        if (frame != lastFrame || sSuspended) {
            lastFrame = frame;
            lastChange = now;
            reported = 0;
            continue;
        }
        if (now - lastChange < 3ULL * SYSCLOCK_ARM11)
            continue;

        // Stuck for 3 s or more. Report once, then again every 10 s.
        if (!reported || now - lastChange > (u64)(3 + 10 * reported) * SYSCLOCK_ARM11) {
            char line[160];
            ConsoleBack(); // (sa3-3ds: the game's picture off the bottom screen)
            consoleSelect(&sConsole);
            printf("\x1b[18;1H\x1b[31mNo frame for %lu s:\x1b[0m        \n",
                   (unsigned long)((now - lastChange) / SYSCLOCK_ARM11));
            Backend_Log("watchdog: no frame for %lu s", (unsigned long)((now - lastChange) / SYSCLOCK_ARM11));
            for (int i = 0; i < 4; i++) {
                Port_Describe(line, sizeof(line));
                printf("%s\n", line);
                Backend_Log("watchdog: %s", line);
                svcSleepThread(50 * 1000 * 1000LL);
            }
            printf("\nSTART+SELECT: quit\n");
            FlushScreen(GFX_BOTTOM);
            reported++;
        }
        hidScanInput();
        if ((hidKeysHeld() & (KEY_START | KEY_SELECT)) == (KEY_START | KEY_SELECT)) {
            Backend_Log("watchdog: quit");
            LogWrite();
            if (sLog)
                close(sLogFd);
            svcExitProcess();
        }
    }
}

void Backend_Fatal(const char *msg)
{
    Backend_Log("FATAL: %s", msg);
    ConsoleBack(); // (sa3-3ds: the game's picture off the bottom screen)
    consoleSelect(&sConsole);
    consoleClear();
    printf("\x1b[31msa3-3ds stopped:\x1b[0m\n%s\n\nPress START to exit.\n", msg);
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START)
            break;
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
    }
    Shutdown();
    exit(1);
}

// --- Files (romdata.c reads the player's ROM with these) ----------------------


// --- Crash handler -------------------------------------------------------------
// When the game thread crashes, this runs instead of Luma3DS's error screen:
// it saves the last picture shown (crash_N.bmp) and the same details Luma's
// crash dump has (crash_N.txt: registers, the stack, what the game was doing)
// in sdmc:/3ds/sa3-3ds/. It uses the FS service directly and no malloc, since
// the heap may be what is broken.
static u8 sCrashStack[0x4000] __attribute__((aligned(8)));
static char sCrashText[16384];
static u8 sCrashRow[400 * 3];

static Handle CrashCreate(const char *path)
{
    Handle h = 0;
    FS_Path empty = fsMakePath(PATH_EMPTY, "");
    if (R_FAILED(FSUSER_OpenFileDirectly(&h, ARCHIVE_SDMC, empty, fsMakePath(PATH_ASCII, path),
                                         FS_OPEN_WRITE | FS_OPEN_CREATE, 0)))
        return 0;
    FSFILE_SetSize(h, 0);
    return h;
}

static int CrashExists(const char *path)
{
    Handle h = 0;
    FS_Path empty = fsMakePath(PATH_EMPTY, "");
    if (R_FAILED(FSUSER_OpenFileDirectly(&h, ARCHIVE_SDMC, empty, fsMakePath(PATH_ASCII, path), FS_OPEN_READ, 0)))
        return 0;
    FSFILE_Close(h);
    return 1;
}

static void Put32(u8 *p, u32 v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static int CrashSaveShot(const char *path)
{
    const uint16_t *f = sShotFrame;
    int w = sShotW, h = sShotH;
    if (f == NULL || w <= 0 || h <= 0 || w > 400 || h > 240)
        return 0;
    Handle fh = CrashCreate(path);
    if (!fh)
        return 0;
    u32 rowBytes = (u32)w * 3, pos = 0, done;
    u8 hdr[54] = { 'B', 'M' };
    Put32(hdr + 2, 54 + rowBytes * h);
    Put32(hdr + 10, 54);
    Put32(hdr + 14, 40);
    Put32(hdr + 18, w);
    Put32(hdr + 22, h);
    hdr[26] = 1;
    hdr[28] = 24;
    Put32(hdr + 34, rowBytes * h);
    FSFILE_Write(fh, &done, pos, hdr, sizeof(hdr), 0);
    pos += sizeof(hdr);
    for (int y = h - 1; y >= 0; y--) { // (BMP rows go bottom to top)
        const uint16_t *src = f + y * w;
        for (int x = 0; x < w; x++) {
            uint16_t c = src[x]; // BGR555
            sCrashRow[x * 3 + 0] = ((c >> 10) & 31) << 3; // blue
            sCrashRow[x * 3 + 1] = ((c >> 5) & 31) << 3;
            sCrashRow[x * 3 + 2] = (c & 31) << 3;
        }
        FSFILE_Write(fh, &done, pos, sCrashRow, rowBytes, 0);
        pos += rowBytes;
    }
    FSFILE_Close(fh);
    return 1;
}

// Function names (tools/crash_syms.py, linked in by the Makefile's second
// link; weak, so the first link and other builds work without them)
extern const u32 gPortSymCount __attribute__((weak));
extern const u32 gPortSymAddrs[] __attribute__((weak));
extern const u32 gPortSymSizes[] __attribute__((weak));
extern const u32 gPortSymNames[] __attribute__((weak));
extern const char gPortSymStr[] __attribute__((weak));

static const char *CrashSym(u32 addr, u32 *off)
{
    if (&gPortSymCount == NULL || gPortSymCount == 0)
        return NULL;
    u32 lo = 0, hi = gPortSymCount;
    while (hi - lo > 1) { // (the last function starting at or before addr)
        u32 mid = (lo + hi) / 2;
        if (gPortSymAddrs[mid] <= addr)
            lo = mid;
        else
            hi = mid;
    }
    u32 start = gPortSymAddrs[lo], size = gPortSymSizes[lo];
    if (addr < start || addr - start >= (size ? size : 0x1000))
        return NULL;
    *off = addr - start;
    return gPortSymStr + gPortSymNames[lo];
}

#ifndef PORT_BUILD
#define PORT_BUILD "?"
#endif

static void CrashHandler(ERRF_ExceptionInfo *excep, CpuRegisters *regs)
{
    static const char *const kinds[] = { "prefetch abort", "data abort", "undefined instruction", "VFP" };
    char shot[64], text[64];
    int n = 0, num;

    sWatchdogRun = 0;
    for (num = 1; num < 1000; num++) {
        snprintf(text, sizeof(text), "/3ds/sa3-3ds/crash_%03d.txt", num);
        if (!CrashExists(text))
            break;
    }
    snprintf(shot, sizeof(shot), "/3ds/sa3-3ds/crash_%03d.bmp", num);
    int shotOk = CrashSaveShot(shot);

#define CRASH_PRINT(...) \
    if (n < (int)sizeof(sCrashText)) \
        n += snprintf(sCrashText + n, sizeof(sCrashText) - n, __VA_ARGS__)
    CRASH_PRINT("sa3-3ds crash (build %s)\n", PORT_BUILD);
    CRASH_PRINT("%s\n", (unsigned)excep->type < 4 ? kinds[excep->type] : "exception");
    CRASH_PRINT("pc   %08lx  lr   %08lx  sp   %08lx  cpsr %08lx\n", (unsigned long)regs->pc, (unsigned long)regs->lr,
                (unsigned long)regs->sp, (unsigned long)regs->cpsr);
    CRASH_PRINT("far  %08lx  fsr  %08lx\n", (unsigned long)excep->far, (unsigned long)excep->fsr);
    for (int i = 0; i < 13; i++) {
        CRASH_PRINT("r%-2d  %08lx%s", i, (unsigned long)regs->r[i], (i % 4 == 3) ? "\n" : "  ");
    }
    CRASH_PRINT("\n");
    {
        char line[160];
        Port_Describe(line, sizeof(line));
        CRASH_PRINT("%s\n", line);
    }
    {
        u32 off;
        const char *name;
        if ((name = CrashSym(regs->pc, &off)) != NULL)
            CRASH_PRINT("pc in %s+0x%lx\n", name, (unsigned long)off);
        if ((name = CrashSym(regs->lr, &off)) != NULL)
            CRASH_PRINT("lr in %s+0x%lx\n", name, (unsigned long)off);
    }
    CRASH_PRINT("stack:\n");
    u32 sp = regs->sp & ~3u;
    int words = 0; // (only as far as the stack's memory goes)
    {
        MemInfo mi;
        PageInfo pi;
        if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, sp)) && mi.state != MEMSTATE_FREE && sp >= mi.base_addr) {
            u32 left = (mi.base_addr + mi.size - sp) / 4;
            words = left < 256 ? (int)left : 256;
        }
    }
    if (words > 0) {
        for (int i = 0; i < words && i < 64; i++) {
            CRASH_PRINT("%08lx%s", (unsigned long)((const u32 *)sp)[i], (i % 8 == 7) ? "\n" : " ");
        }
        // Words on the stack that point into code: most are return addresses,
        // i.e. the calls that led here (some are left over from older calls)
        CRASH_PRINT("code addresses on the stack:\n");
        for (int i = 0; i < words; i++) {
            u32 v = ((const u32 *)sp)[i], off;
            const char *name = CrashSym(v, &off);
            if (name != NULL)
                CRASH_PRINT("  sp+%03x %08lx %s+0x%lx\n", i * 4, (unsigned long)v, name, (unsigned long)off);
        }
    }
#undef CRASH_PRINT

    Handle fh = CrashCreate(text);
    if (fh) {
        u32 done;
        FSFILE_Write(fh, &done, 0, sCrashText, (u32)strlen(sCrashText), 0);
        FSFILE_Close(fh);
    }

    ConsoleBack(); // (sa3-3ds: the game's picture off the bottom screen)
    consoleSelect(&sConsole);
    consoleClear();
    printf("\x1b[31mThe game crashed\x1b[0m (%s)\n\n", (unsigned)excep->type < 4 ? kinds[excep->type] : "exception");
    printf("pc %08lx  lr %08lx\nfar %08lx\n", (unsigned long)regs->pc, (unsigned long)regs->lr,
           (unsigned long)excep->far);
    {
        u32 off;
        const char *name = CrashSym(regs->pc, &off);
        printf("%.38s\n\n", name ? name : "");
    }
    printf("Saved in sdmc:\n%s\n%s\n\n", fh ? text : "(could not save the details)",
           shotOk ? shot : "(no screenshot)");
    printf("Please send those files.\n\nPress START to quit.\n");
    FlushScreen(GFX_BOTTOM);
    for (;;) {
        hidScanInput();
        if (hidKeysDown() & KEY_START)
            break;
        gspWaitForVBlank();
    }
    svcExitProcess();
}

static char sAppDir[256];
const char *Backend_AppDir(void)
{
    return sAppDir[0] ? sAppDir : NULL;
}

// The .3dsx's folder, from the path the Homebrew Launcher gives (argv[0])
static void SetAppDir(int argc, char **argv)
{
    if (argc < 1 || argv == NULL || argv[0] == NULL)
        return;
    const char *p = argv[0];
    if (strncmp(p, "sdmc:", 5) == 0)
        p += 5;
    const char *slash = strrchr(p, '/');
    if (p[0] != '/' || slash == NULL || (size_t)(slash - p) >= sizeof(sAppDir))
        return;
    memcpy(sAppDir, p, (size_t)(slash - p));
    sAppDir[slash - p] = 0;
    if (sAppDir[0] == 0)
        strcpy(sAppDir, "/."); // (the SD card's root)
}

typedef struct {
    FILE *f;
    uint32_t size;
} PortFile;

// A name starting with / is a path on the SD card; else a file of DATA_DIR.
void *Backend_FileOpen(const char *name)
{
    char path[320];
    if (name[0] == '/')
        snprintf(path, sizeof(path), "sdmc:%s", name);
    else
        snprintf(path, sizeof(path), DATA_DIR "/%s", name);
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return NULL;
    PortFile *pf = calloc(1, sizeof(*pf));
    long size;
    if (pf == NULL || fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < 0) {
        free(pf);
        fclose(f);
        return NULL;
    }
    pf->f = f;
    pf->size = (uint32_t)size;
    return pf;
}

uint32_t Backend_FileSize(void *file)
{
    return file ? ((PortFile *)file)->size : 0;
}

bool Backend_FileRead(void *file, uint32_t offset, void *dest, uint32_t size)
{
    PortFile *pf = file;
    if (pf == NULL || offset > pf->size || size > pf->size - offset)
        return false;
    return fseek(pf->f, (long)offset, SEEK_SET) == 0 && fread(dest, 1, size, pf->f) == size;
}

void Backend_FileClose(void *file)
{
    PortFile *pf = file;
    if (pf == NULL)
        return;
    fclose(pf->f);
    free(pf);
}

int main(int argc, char **argv)
{
    SetAppDir(argc, argv);
    gfxInitDefault();
    osSetSpeedupEnable(true); // 804 MHz and the L2 cache on New 3DS models
    gfxSetScreenFormat(GFX_TOP, GSP_RGB565_OES);
    gfxSetDoubleBuffering(GFX_TOP, true);
    consoleInit(GFX_BOTTOM, &sConsole);

    mkdir("sdmc:/3ds", 0777);
    mkdir(DATA_DIR, 0777);
    FILE *flag = fopen(DEBUG_FLAG, "r");
    gPortDebug = flag != NULL; // (sa3-3ds: without it, as released: no log, status text, test keys or cheats)
    if (flag) {
        fclose(flag);
        sLogFd = open(LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    }

    LightLock_Init(&sLogLock);
    aptHook(&sAptHook, OnApt, NULL);
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (!threadCreate(Watchdog, NULL, 16 * 1024, prio - 1, -2, true))
        Backend_Log("watchdog: could not start");

    if (sLog) {
        Port_SetProfiling(svcGetSystemTick); // (the drawing profile in port.log)
        sLogWriterRun = 1;
        if (!threadCreate(LogWriter, NULL, 16 * 1024, 0x3F, -2, true))
            sLogWriterRun = 0;
    }
    threadOnException(CrashHandler, sCrashStack + sizeof(sCrashStack), WRITE_DATA_TO_HANDLER_STACK);
    SaveWriterStart();
    GpuInit();
    WorkerInit();
    BuildScaleMaps();
    ClearTop();
    AudioInit();
    PrintStatus();
    sMarkTick = svcGetSystemTick();

    Port_Main();
}
