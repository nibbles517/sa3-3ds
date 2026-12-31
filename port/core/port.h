// Interface between sa3-3ds's platform core and a backend.
//
// The core (this folder) is plain C built together with sa3's game code by
// sa3's own Makefile (PLATFORM=3ds): bootstrap.sh links this folder in as
// build/upstream/src/platform/n3ds. It replaces sa3's SDL layer
// (src/platform/pret_sdl/sdl2.c): the GBA BIOS calls, the renderer, the frame
// loop and the sound hand-off. It has no 3DS dependencies; a backend
// (port/3ds/main.c, built with devkitARM) supplies the Backend_* functions.

#ifndef SA3_3DS_PORT_H
#define SA3_3DS_PORT_H

#include <stdbool.h>
#include <stdint.h>

// GBA key bits, active high (A = bit 0 ... L = bit 9), as REG_KEYINPUT's
// inverse.
enum {
    PORT_KEY_A = 1 << 0,
    PORT_KEY_B = 1 << 1,
    PORT_KEY_SELECT = 1 << 2,
    PORT_KEY_START = 1 << 3,
    PORT_KEY_RIGHT = 1 << 4,
    PORT_KEY_LEFT = 1 << 5,
    PORT_KEY_UP = 1 << 6,
    PORT_KEY_DOWN = 1 << 7,
    PORT_KEY_R = 1 << 8,
    PORT_KEY_L = 1 << 9,
};

// --- Core (called by the backend) --------------------------------------------

// Sets up the core and runs the game; does not return.
void Port_Main(void) __attribute__((noreturn));
// The game's picture size (DISPLAY_WIDTH x DISPLAY_HEIGHT: 240x160, or
// 400x240 in the wide view: view.c).
int Port_DisplayWidth(void);
int Port_DisplayHeight(void);
uint32_t Port_FrameCount(void);
// The level's time (as the HUD shows it), in frames; -1 outside a level.
int Port_LevelTime(void);
// A line describing what the game is doing right now (frame, which step of
// the frame loop, scanline, the running task), for the backend's watchdog.
// Only reads memory: safe to call from another thread while the game hangs.
void Port_Describe(char *buf, int size);

// --- Renderer (ppu.c) ---------------------------------------------------------

// Draws a whole frame, line by line, running the HBlank/VCount interrupts
// and HBlank DMAs between lines as the GBA does. `out` is DISPLAY_WIDTH x
// DISPLAY_HEIGHT GBA colours (BGR555; bit 15 not meaningful).
// Ppu_DrawFramePmd: pmd-red-3ds's renderer (ppu_frame.c, pmd/), 240x160 only.
// Ppu_DrawFrameSdl: sa3's own (ppu_sdl.c), any size.
void Ppu_DrawFramePmd(uint16_t *out);
// GPU Drawing (pmd/gpulist.h): gPortListMode, as Backend_GpuListMode says
// (0 off; 3 the backend draws listed frames: the frame isn't drawn into out,
// gPortFrameListed is set, and Backend_PresentList is called instead of
// Backend_Present; the host runner's 1 and 2: listed frames counted, and
// checked against the renderer's picture)
extern int gPortListMode, gPortFrameListed;
// The meter: frames listed since the last call, and why the others weren't (text)
int Port_GpuListMeter(char *buf, int size, unsigned *notListed);
// The host runner: the last list drawn in software (GpuList_Draw)
void Port_GpuListDrawSoftware(uint16_t *dst, int stride);
void Ppu_DrawFrameSdl(uint16_t *out);
// A frame not drawn (frame skip): the same line-by-line interrupts and HBlank
// DMAs, so the game's mid-frame effects run as always, but no pixels.
void Ppu_RunFrameUndrawn(void);

// --- Profiling (only while switched on: it costs a little) ----------------------
// Where drawing time goes, summed since the last Port_TakeProfile: the parts
// below, in ticks of the function given.
enum { PROF_BG, PROF_OBJ, PROF_COMPOSE, PROF_PREPARE, PROF_LINES_OTHER, PROF_LIST, PROF_SNAPSHOT, PROF_COUNT };
// (PROF_LIST: describing frames for the drawing list; PROF_SNAPSHOT: the two-core drawing's copies of each line's registers)
void Port_SetProfiling(uint64_t (*ticks)(void)); // NULL: off
void Port_TakeProfile(uint64_t out[PROF_COUNT]);
// ... and the renderer's counts since the last call (same order as
// pmd/port.h's PPU_ST_*): lines; lines with alpha / brighten / darken; of
// those, effects that change nothing; lines with windows; with
// semi-transparent sprites; sprite rows, their pixels, rotated sprite rows.
enum {
    STAT_LINES, STAT_ALPHA, STAT_BRIGHTEN, STAT_DARKEN, STAT_NO_EFFECT, STAT_WINDOWS, STAT_SEMI,
    STAT_OBJ_ROWS, STAT_OBJ_PIXELS, STAT_OBJ_AFFINE_ROWS,
    STAT_BG_CACHED, STAT_BG_DIRECT, STAT_BG_MOSAIC, STAT_BG_AFFINE, STAT_COUNT
};
void Port_TakeStats(uint32_t out[STAT_COUNT]);

// sa3-3ds: the game's tasks, timed (task.c: TasksExec runs each through
// Port_RunTask). gPortTaskTiming: on (the backend's: while logging).
// Port_TakeTaskTimes: the costliest since the last call, most first (up to
// max), and all tasks' time; then starts over.
typedef struct { void (*fn)(void); uint64_t ticks; uint32_t calls, most; } PortTaskTime;
extern int gPortTaskTiming;
void Port_RunTask(void (*fn)(void));
int Port_TakeTaskTimes(PortTaskTime *out, int max, uint64_t *total);
// The BIOS's copies (CpuSet, CpuFastSet), its decompression (LZ77, RL),
// DMA run at once: their time while timing (gPortTaskTiming), wherever called
enum { GT_COPY, GT_DECOMP, GT_DMA, GT_COUNT };
void Port_TakeGameTicks(uint64_t out[GT_COUNT]);

// --- Frame dump ------------------------------------------------------------------
// The next drawn frame's video state, for tools/test/render_dump on the
// computer: Backend_SaveDump gets it when the frame is drawn. Layout (all
// little-endian): "SA3D", u32 version (1), u32 width, u32 height, then VRAM
// (0x18000), the palette (0x400) and OAM (0x400) as the frame began, the
// display registers (the first 0x60 bytes of the I/O registers) as each line
// was drawn (height x 0x60), and the palette as the frame ended (0x400: the
// game may change it during the frame).
#define DUMP_REGS 0x60
void Port_RequestDump(void);
void Backend_SaveDump(const void *data, uint32_t size);

// --- Backend (implemented once per platform) ------------------------------------

// The frame's drawing starts now (the performance meter: game logic until
// here, drawing from here to Backend_Present).
void Backend_DrawStart(void);
// The performance meter's other marks: what ran since the last mark.
enum {
    MARK_GAME,     // the game's code (a frame not drawn: Backend_DrawStart isn't called)
    MARK_UNDRAWN,  // a frame not drawn: its lines' interrupts and DMAs
    MARK_VBLANK,   // the VBlank interrupt (the game's handler) and VBlank DMAs
    MARK_SAVE,     // the save image's check
};
void Backend_Mark(int what);
// Runs fn(arg) on another core, if there is one for it: false if not (the
// caller then runs it itself). Backend_WaitWorker waits for it to end.
bool Backend_StartWorker(void (*fn)(void *), void *arg);
void Backend_WaitWorker(void);
// The worker waiting during its run for the main core (the frame's lines
// ready to draw on both cores: ppu_frame.c), and the main core waking it.
void Backend_HelperWait(void);
void Backend_HelperSignal(void);
// Lines y0 to y1 of the picture being drawn are done (the picture: width
// pixels a row), on whichever core drew them: the backend may convert them
// for the screen there (while they're in that core's cache). Not called for
// every frame: Backend_Present gets the whole picture either way.
void Backend_LinesDrawn(const uint16_t *frame, int width, int y0, int y1);
// The drawing on two cores (ppu_frame.c): the worker's part, after the
// frame's sound; a frame with nothing for it; set before the worker starts
void Ppu_SplitHelp(void);
void Ppu_SplitNone(void);
void Ppu_SplitBegin(void);
extern int gPortSplitHelper, gPortSplitTest;
// Whether to draw this frame (frame skip): asked before each frame; when
// not, Backend_DrawStart and Backend_Present are not called for it.
bool Backend_ShouldDraw(void);
// The finished picture: width x height GBA colours (BGR555).
void Backend_Present(const uint16_t *frame, int width, int height);
// GPU Drawing: 3 if the backend draws the frames the core can describe as a
// drawing list (gpulist.h), else 0 (asked before each frame); a described
// frame (width x height) is then given to Backend_PresentList (the list:
// pmd/gpulist.h's gGpuList), not drawn.
int Backend_GpuListMode(void);
void Backend_PresentList(int width, int height);
uint16_t Backend_PollKeys(void); // PORT_KEY_* bits, active high
// End of a frame: shows it, waits for the screen's refresh, services the OS
// (may exit the program).
void Backend_EndFrame(void);
// One frame of sound: `count` interleaved 16-bit stereo samples at `rate` Hz.
void Backend_QueueAudio(const int16_t *stereo, int count, int rate);
// The GBA's flash save image (128 KiB).
bool Backend_LoadSave(uint8_t *data, uint32_t size);
void Backend_StoreSave(const uint8_t *data, uint32_t size);
void Backend_Log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void Backend_Fatal(const char *msg) __attribute__((noreturn));

// Files, for reading the player's ROM (romdata.c): Backend_AppDir is the
// .3dsx's folder (NULL if unknown); a name starting with / is a path on the
// SD card, else a file in sdmc:/3ds/sa3-3ds/.
const char *Backend_AppDir(void);
void *Backend_FileOpen(const char *name); // NULL: not there
uint32_t Backend_FileSize(void *file);
bool Backend_FileRead(void *file, uint32_t offset, void *dest, uint32_t size);
void Backend_FileClose(void *file);

// A shared build (the cloud's .3dsx) has none of the ROM's data: it is
// copied in from the player's sa3.gba at start (romdata.c).
bool Port_RomDataNeeded(void);
void Port_LoadRomData(void);

// Renamed whenever the backend and the core must change together: linking an
// old port/3ds/main.c with a newer sa3-game.o fails naming this symbol.
// The game's screen size (view.c): 240x160, or 400x240 in the wide view
// (some areas, while wanted; X toggles it: from the next area on).
bool Port_ToggleWideView(void); // returns whether it is now wanted
bool Port_WideViewWanted(void);
void Port_SetWideViewWanted(int wide);
void Port_SetFitView(int fit);
bool Port_WideViewOn(void);

extern const int Backend_Version8_UpdateRepoIfMissing;

// sa3-3ds: the water's colours (pmd/gpulist.c; water_effects.c)
extern uint16_t gPortWaterNext[256], gPortWaterSrc[256];
extern int gPortWaterSrcOk;
extern uint16_t gPortWaterMask;

#endif
