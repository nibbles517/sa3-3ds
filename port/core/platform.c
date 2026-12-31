// sa3-3ds platform core: what sa3's SDL layer (src/platform/pret_sdl/sdl2.c)
// does besides drawing, without SDL: the frame loop (VBlankIntrWait), the
// GBA BIOS calls, the sound hand-off and the save image. The BIOS functions
// are sdl2.c's (from Kurausukun's pokeemerald pc_port; "based on the VBA-M
// source code", ArcTan/Sqrt "taken from mGBA's source").

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "global.h"
#include "core.h"
#include "multi_sio.h"
#include "gba/defines.h"
#include "gba/io_reg.h"
#include "gba/types.h"
#include "lib/agb_flash/flash_internal.h"
#include "platform/shared/dma.h"
#include "platform/shared/audio/cgb_audio.h"
#include "task.h"
#include "game/sa3/stage/stage.h"
#include "port.h"

extern IntrFunc gIntrTable[16];
extern uint8_t FLASH_BASE[FLASH_ROM_SIZE_1M * SECTORS_PER_BANK];
extern void AgbMain(void);

// (a backend from another version of the repo fails to link: see port.h)
__attribute__((used)) static const int *const sBackendVersion = &Backend_Version8_UpdateRepoIfMissing;

static uint16_t sFrame[DISPLAY_WIDTH_MAX * DISPLAY_HEIGHT_MAX] __attribute__((aligned(64)));
static uint32_t sFrameCount;

int Port_LevelTime(void)
{
    // In a level while its entities manager runs; the time, as the HUD's
    return gStageData.taskEntitiesManager != NULL ? (int)gStageData.levelTimer : -1;
}

// sa3-3ds: the level being played (LEVEL_INDEX), -1 outside one
int Port_CurrentLevel(void)
{
    return gStageData.taskEntitiesManager != NULL ? (int)gStageData.currentLevel : -1;
}

// The picture's size: the game's screen, or the wide screen in the framed view (view.c)
int Port_DisplayWidth(void) { return (gPortFramedView && !gPortWideView) ? DISPLAY_WIDTH_VIEW : DISPLAY_WIDTH; }
int Port_DisplayHeight(void) { return ((gPortFramedView && !gPortWideView) || (gPortWideView && gPortLetterbox)) ? DISPLAY_HEIGHT_MAX : DISPLAY_HEIGHT; }
uint32_t Port_FrameCount(void) { return sFrameCount; }

void DoSoftReset(void) { }

// --- Diagnostics ----------------------------------------------------------------

// Which step of the frame the game is in (read by the backend's watchdog).
enum {
    STEP_BOOT,
    STEP_GAME, // the game's own code, between frames
    STEP_DRAW,
    STEP_PRESENT,
    STEP_VBLANK_INTR,
    STEP_END_FRAME,
};
static const char *const sStepNames[] = { "boot", "game", "draw", "present", "vblank-intr", "end-frame" };
static volatile int sStep = STEP_BOOT;

void Port_Describe(char *buf, int size)
{
    int step = sStep;
    struct Task *task = gCurTask;
    void *main = NULL;
    // gCurTask points into gTasks when valid
    if ((uintptr_t)task >= (uintptr_t)&gTasks[0] && (uintptr_t)task < (uintptr_t)&gTasks[MAX_TASK_NUM])
        main = (void *)task->main;
    snprintf(buf, size, "frame %lu step %s line %u task %p main %p tasks %ld flags %08lx",
             (unsigned long)sFrameCount, (step >= 0 && step <= STEP_END_FRAME) ? sStepNames[step] : "?",
             (unsigned)REG_VCOUNT, (void *)task, main, (long)gNumTasks, (unsigned long)gFlags);
}

// --- Saves --------------------------------------------------------------------
//
// The image is loaded at start and written back when it changed, checked
// once a second. (The game's flash chip is this memory: agb_flash.c,
// Port_IdentifyFlash; the decomp's own portable build had none.)

// The save: the first 128 KiB of FLASH_BASE (a 1 Mbit chip; sa3 declares
// FLASH_BASE as 16 banks, 2 MiB, which the first builds checked whole once a
// second: a 26-36 ms stall). Compared with a copy SAVE_STEP bytes a frame,
// so no frame pays for it; written after a pass that found a change.
#define SAVE_SIZE FLASH_ROM_SIZE_1M
#define SAVE_STEP 0x2000 // (16 frames a pass)
static uint8_t sSaveCopy[SAVE_SIZE];
static uint32_t sSavePos;
static bool sSaveChanged;

static void SaveInit(void)
{
    memset(FLASH_BASE, 0xFF, SAVE_SIZE);
    Backend_LoadSave(FLASH_BASE, SAVE_SIZE);
    memcpy(sSaveCopy, FLASH_BASE, SAVE_SIZE);
}

static void SaveTick(void)
{
    if (memcmp(&FLASH_BASE[sSavePos], &sSaveCopy[sSavePos], SAVE_STEP) != 0) {
        memcpy(&sSaveCopy[sSavePos], &FLASH_BASE[sSavePos], SAVE_STEP);
        sSaveChanged = true;
    }
    sSavePos += SAVE_STEP;
    if (sSavePos >= SAVE_SIZE) {
        sSavePos = 0;
        if (sSaveChanged) {
            sSaveChanged = false;
            Backend_StoreSave(FLASH_BASE, SAVE_SIZE);
        }
    }
}

void Platform_StoreSaveFile(void) { Backend_StoreSave(FLASH_BASE, SAVE_SIZE); }

// Set (before Port_Main) for no save chip at all, as the decomp's portable
// build had: the PC test runner without a save file, its recorded runs made so
int gPortNoSaveChip;

// --- Sound --------------------------------------------------------------------
//
// sa3's portable m4a mixer hands over each frame as 32-bit float stereo at
// 48 kHz (800 samples a frame); the 3DS's DSP takes 16-bit. (patches/sa3.patch
// makes it mix as the GBA does: m4a_sound_mixer.c.)

#define AUDIO_RATE 48000
static int16_t sPcm[2 * 1024];

void Platform_QueueAudio(const void *data, u32 numBytes)
{
    const float *in = data;
    int frames = (int)(numBytes / (2 * sizeof(float)));
    if (frames > 1024)
        frames = 1024;
    for (int i = 0; i < frames * 2; i++) {
        float s = in[i] * 32767.0f;
        if (s > 32767.0f)
            s = 32767.0f;
        else if (s < -32768.0f)
            s = -32768.0f;
        sPcm[i] = (int16_t)s;
    }
    Backend_QueueAudio(sPcm, frames, AUDIO_RATE);
}

// --- Sound on another core -------------------------------------------------------
//
// The game's m4aSoundMain (the music's sequencer and the mixing of a frame of
// sound) only notes a request here (patches/sa3.patch, m4a.c). The requests
// are run while the next frame is drawn, on another core when the backend
// has one (Backend_StartWorker), and waited for before the VBlank interrupt,
// whose m4aSoundVSync hands the mixed frame over: the same order as the
// game's own. The game's code doesn't run while a frame is drawn (but for
// its HBlank effects, which don't touch sound), so nothing else touches the
// sound's state meanwhile.

extern void SoundMain(void);
static int sSoundRequests;

void Port_SoundMainRequest(void) { sSoundRequests++; }

static void RunSound(void *arg)
{
    for (int n = (int)(intptr_t)arg; n > 0; n--)
        SoundMain();
}

// The worker's frame: the sound, then its part of the drawing (ppu_frame.c:
// the lines are drawn on both cores)
// (sa3-3ds: its time, for the log: gPortWorkTicks, 0 the sound; 1 the
// list's sprites, 2 lines drawn, 3 waiting for the main core: Ppu_SplitHelp)
uint64_t gPortWorkTicks[5]; // (sa3-3ds: 4, the background cache prepared: Ppu_FrameEarly)
extern uint64_t (*gPpuTicks)(void);
int Ppu_PrepareJobTake(void); // (ppu_frame.c)
void Ppu_FrameEarly(void);
static void WorkerFrame(void *arg)
{
    uint64_t (*ticks)(void) = gPpuTicks;
    uint64_t tp = ticks ? ticks() : 0;
    // (sa3-3ds: first the frame's background cache, if given: the main
    // core describes the lines once it's done, after the frame's interrupts)
    if (Ppu_PrepareJobTake() && ticks)
        gPortWorkTicks[4] += ticks() - tp;
    uint64_t t0 = ticks ? ticks() : 0;
    RunSound(arg);
    if (ticks)
        gPortWorkTicks[0] += ticks() - t0;
    Ppu_SplitHelp();
}

// --- The game's tasks, timed (sa3-3ds) -----------------------------------------
//
// Where the game's own frame goes: each task's function (an enemy kind, the
// player, an effect...) summed over the logged second, for the log's list of
// the costliest. A task function's time includes what it calls.

int gPortTaskTiming;
// sa3-3ds: debug.txt there (the 3DS's main.c; the host: on unless SA3HOST_RELEASE): the log, the status text,
// the test keys and cheats, Route 99's test ring, the boot straight to the title screen; without it, as released
int gPortDebug = 1;
int gPortCheats; // (sa3-3ds: the backend's testing cheats, pressed this frame: player.c, Port_StageCheats)
uint64_t gPortGameTicks[GT_COUNT]; // (the BIOS's copies and decompression, DMA now: wherever called)
#define TIMED(k, call) do { uint64_t (*tk_)(void) = gPortTaskTiming ? gPpuTicks : NULL; uint64_t t0_ = tk_ ? tk_() : 0; call; if (tk_) gPortGameTicks[k] += tk_() - t0_; } while (0)
void Port_DmaNow(void) { TIMED(GT_DMA, RunDMAs(DMA_NOW)); }
void Port_TakeGameTicks(uint64_t out[GT_COUNT])
{
    for (int i = 0; i < GT_COUNT; i++) {
        out[i] = gPortGameTicks[i];
        gPortGameTicks[i] = 0;
    }
}
#define TASK_TIMES 256 // (open addressing by the function: more kinds than that, the rest uncounted)
static PortTaskTime sTaskTimes[TASK_TIMES];
static uint64_t sTaskTotal;

void Port_RunTask(void (*fn)(void))
{
    uint64_t (*ticks)(void) = gPpuTicks;
    if (!gPortTaskTiming || !ticks) {
        fn();
        return;
    }
    uint64_t t = ticks();
    fn();
    t = ticks() - t;
    sTaskTotal += t;
    uint32_t h = ((uint32_t)(uintptr_t)fn >> 2) * 2654435761u;
    for (int i = 0; i < 8; i++) {
        PortTaskTime *e = &sTaskTimes[((h >> 24) + i) & (TASK_TIMES - 1)];
        if (e->fn == fn || e->fn == NULL) {
            e->fn = fn;
            e->ticks += t;
            e->calls++;
            if (t > e->most)
                e->most = (uint32_t)t;
            return;
        }
    }
}

int Port_TakeTaskTimes(PortTaskTime *out, int max, uint64_t *total)
{
    int n = 0;
    for (int i = 0; i < TASK_TIMES; i++) {
        PortTaskTime e = sTaskTimes[i];
        if (e.fn == NULL)
            continue;
        int k = n < max ? n++ : max; // (insert in order of time, the costliest first)
        if (k == max && (max == 0 || e.ticks <= out[max - 1].ticks))
            continue;
        if (k == max)
            k = max - 1;
        while (k > 0 && out[k - 1].ticks < e.ticks) {
            out[k] = out[k - 1];
            k--;
        }
        out[k] = e;
    }
    if (total)
        *total = sTaskTotal;
    memset(sTaskTimes, 0, sizeof(sTaskTimes));
    sTaskTotal = 0;
    return n;
}

// --- Frame loop ---------------------------------------------------------------

// The game waits here for the next frame: draw this one (running the
// HBlank/VCount interrupts line by line), show it, then the VBlank
// interrupt, as sdl2.c does at a fixed 60 frames a second.
void VBlankIntrWait(void)
{
    REG_KEYINPUT = KEYS_MASK ^ Backend_PollKeys();

    int sound = sSoundRequests;
    sSoundRequests = 0;
    Ppu_SplitBegin();
    // (sa3-3ds: whether the frame is drawn decided before the worker starts
    // (it waits for the last frame's GPU job, which the worker does before
    // anything new): a drawing-list frame's background cache is then given
    // to the worker to prepare first, Ppu_FrameEarly)
    sStep = STEP_DRAW;
    bool draw = Backend_ShouldDraw();
    if (draw) {
        Backend_DrawStart();
        gPortListMode = Backend_GpuListMode();
        Ppu_FrameEarly();
    }
    bool soundAsync = Backend_StartWorker(WorkerFrame, (void *)(intptr_t)sound);
    gPortSplitHelper = soundAsync; // (the worker draws lines too)
    if (sound > 0 && !soundAsync)
        RunSound((void *)(intptr_t)sound); // (no other core: here, as the game would)

    if (draw) {
        Ppu_DrawFramePmd(sFrame);
        REG_VCOUNT = DISPLAY_HEIGHT + 1; // in VBlank
        sStep = STEP_PRESENT;
        if (gPortFrameListed) // (GPU Drawing: the frame's list, drawn by the backend)
            Backend_PresentList(Port_DisplayWidth(), Port_DisplayHeight());
        else
            Backend_Present(sFrame, Port_DisplayWidth(), Port_DisplayHeight());
    } else {
        Backend_Mark(MARK_GAME);
        Ppu_RunFrameUndrawn();
        REG_VCOUNT = DISPLAY_HEIGHT + 1;
        Backend_Mark(MARK_UNDRAWN);
    }
    if (soundAsync) {
        Ppu_SplitNone(); // (a frame not drawn on both cores: the worker told)
        Backend_WaitWorker(); // (before m4aSoundVSync, in the VBlank interrupt)
    }

    sStep = STEP_VBLANK_INTR;
    REG_DISPSTAT |= INTR_FLAG_VBLANK;
    RunDMAs(DMA_VBLANK);
    if (REG_DISPSTAT & DISPSTAT_VBLANK_INTR)
        gIntrTable[INTR_INDEX_VBLANK]();
    REG_DISPSTAT &= ~INTR_FLAG_VBLANK;
    {
        extern IntrFunc gPortVCountFn; // (ppu_frame.c: the next frame's, as it begins)
        gPortVCountFn = gIntrTable[INTR_INDEX_VCOUNT];
    }
    Backend_Mark(MARK_VBLANK);

    sFrameCount++;
    if (sFrameCount <= 30 || sFrameCount % 600 == 0)
        Backend_Log("frame %lu done", (unsigned long)sFrameCount);
    sStep = STEP_END_FRAME;
    SaveTick();
    Backend_Mark(MARK_SAVE);
    Backend_EndFrame();
    sStep = STEP_GAME;
}

void Port_Main(void)
{
    Port_LoadRomData(); // (a shared build: the ROM's data, before anything uses it)
    SaveInit();

    // As sdl2.c: no multiplayer screen (see core.c, EngineInit), keys up.
    REG_RCNT = 0x8000;
    REG_KEYINPUT = KEYS_MASK ^ Backend_PollKeys();
#if ENABLE_AUDIO
    // (the Game Boy channels' pitches as a GBA's running at 60 frames a
    // second, as the mixed sound's: m4a.c, SampleFreqSet. 800 samples a
    // frame are made, the 800 a GBA frame of 1/59.73 s would have.)
    cgb_audio_init((u32)(AUDIO_RATE * 597275ull / 600000));
#endif

    Backend_Log("sa3-3ds: %dx%d", DISPLAY_WIDTH, DISPLAY_HEIGHT);
    sStep = STEP_GAME;
    AgbMain();
    Backend_Fatal("AgbMain returned");
}

// --- GBA BIOS -------------------------------------------------------------------

// BIOS function implementations are based on the VBA-M source code.

static uint32_t CPUReadMemory(const void *src) { return *(uint32_t *)src; }

static void CPUWriteMemory(void *dest, uint32_t val) { *(uint32_t *)dest = val; }

static uint16_t CPUReadHalfWord(const void *src) { return *(uint16_t *)src; }

static void CPUWriteHalfWord(void *dest, uint16_t val) { *(uint16_t *)dest = val; }

static uint8_t CPUReadByte(const void *src) { return *(uint8_t *)src; }

static void CPUWriteByte(void *dest, uint8_t val) { *(uint8_t *)dest = val; }

static void CpuSetImpl(const void *src, void *dst, u32 cnt)
{
    if (dst == NULL) {
        Backend_Log("CpuSet to NULL");
        return;
    }

    int count = cnt & 0x1FFFFF;

    const u8 *source = src;
    u8 *dest = dst;

    // 32-bit ?
    if ((cnt >> 26) & 1) {
        // assert(((uintptr_t)src & ~3) == (uintptr_t)src);
        // assert(((uintptr_t)dst & ~3) == (uintptr_t)dst);

        // needed for 32-bit mode!
        // source = (u8 *)((uint32_t )source & ~3);
        // dest = (u8 *)((uint32_t )dest & ~3);

        // fill ?
        if ((cnt >> 24) & 1) {
            uint32_t value = CPUReadMemory(source);
            while (count) {
                CPUWriteMemory(dest, value);
                dest += 4;
                count--;
            }
        } else {
            // copy
            while (count) {
                CPUWriteMemory(dest, CPUReadMemory(source));
                source += 4;
                dest += 4;
                count--;
            }
        }
    } else {
        // No align on 16-bit fill?
        // assert(((uintptr_t)src & ~1) == (uintptr_t)src);
        // assert(((uintptr_t)dst & ~1) == (uintptr_t)dst);

        // 16-bit fill?
        if ((cnt >> 24) & 1) {
            uint16_t value = CPUReadHalfWord(source);
            while (count) {
                CPUWriteHalfWord(dest, value);
                dest += 2;
                count--;
            }
        } else {
            // copy
            while (count) {
                CPUWriteHalfWord(dest, CPUReadHalfWord(source));
                source += 2;
                dest += 2;
                count--;
            }
        }
    }
}

static void CpuFastSetImpl(const void *src, void *dst, u32 cnt)
{
    if (dst == NULL) {
        Backend_Log("CpuFastSet to NULL");
        return;
    }

    int count = cnt & 0x1FFFFF;

    const u8 *source = src;
    u8 *dest = dst;

    // source = (u8 *)((uint32_t )source & ~3);
    // dest = (u8 *)((uint32_t )dest & ~3);

    // fill?
    if ((cnt >> 24) & 1) {
        uint32_t value = CPUReadMemory(source);
        while (count > 0) {
            // BIOS always transfers 32 bytes at a time
            for (int i = 0; i < 8; i++) {
                CPUWriteMemory(dest, value);
                dest += 4;
            }
            count -= 8;
        }
    } else {
        // copy
        while (count > 0) {
            // BIOS always transfers 32 bytes at a time
            for (int i = 0; i < 8; i++) {
                uint32_t value = CPUReadMemory(source);
                CPUWriteMemory(dest, value);
                source += 4;
                dest += 4;
            }
            count -= 8;
        }
    }
}

static void LZ77UnCompVramImpl(const void *src_, void *dest_)
{
    const u8 *src = (const u8 *)src_;
    u8 *dest = dest_;
    int destSize = (src[3] << 16) | (src[2] << 8) | src[1];
    int srcPos = 4;
    int destPos = 0;

    for (;;) {
        unsigned char flags = src[srcPos++];

        for (int i = 0; i < 8; i++) {
            if (flags & 0x80) {
                int blockSize = (src[srcPos] >> 4) + 3;
                int blockDistance = (((src[srcPos] & 0xF) << 8) | src[srcPos + 1]) + 1;

                srcPos += 2;

                int blockPos = destPos - blockDistance;

                // Some Ruby/Sapphire tilesets overflow.
                if (destPos + blockSize > destSize) {
                    blockSize = destSize - destPos;
                    // fprintf(stderr, "Destination buffer overflow.\n");
                    Backend_Log("LZ77UnCompVram: destination overflow");
                }

                if (blockPos < 0)
                    goto fail;

                for (int j = 0; j < blockSize; j++)
                    dest[destPos++] = dest[blockPos + j];
            } else {
                if (destPos >= destSize)
                    goto fail;

                dest[destPos++] = src[srcPos++];
            }

            if (destPos == destSize) {
                return;
            }

            flags <<= 1;
        }
    }

fail:
    Backend_Log("LZ77UnCompVram: bad data");
}

static void LZ77UnCompWramImpl(const void *src, void *dst)
{
    const uint8_t *source = src;
    uint8_t *dest = dst;

    uint32_t header = CPUReadMemory(source);
    source += 4;

    int len = header >> 8;

    while (len > 0) {
        uint8_t d = CPUReadByte(source++);

        if (d) {
            for (int i = 0; i < 8; i++) {
                if (d & 0x80) {
                    uint16_t data = CPUReadByte(source++) << 8;
                    data |= CPUReadByte(source++);
                    int length = (data >> 12) + 3;
                    int offset = (data & 0x0FFF);
                    uint8_t *windowOffset = dest - offset - 1;
                    for (int i2 = 0; i2 < length; i2++) {
                        CPUWriteByte(dest++, CPUReadByte(windowOffset++));
                        len--;
                        if (len == 0)
                            return;
                    }
                } else {
                    CPUWriteByte(dest++, CPUReadByte(source++));
                    len--;
                    if (len == 0)
                        return;
                }
                d <<= 1;
            }
        } else {
            for (int i = 0; i < 8; i++) {
                CPUWriteByte(dest++, CPUReadByte(source++));
                len--;
                if (len == 0)
                    return;
            }
        }
    }
}

static void RLUnCompWramImpl(const void *src, void *dest)
{
    int remaining = CPUReadMemory(src) >> 8;
    int blockHeader;
    int block;
    src += 4;
    while (remaining > 0) {
        blockHeader = CPUReadByte(src);
        src++;
        if (blockHeader & 0x80) // Compressed?
        {
            blockHeader &= 0x7F;
            blockHeader += 3;
            block = CPUReadByte(src);
            src++;
            while (blockHeader-- && remaining) {
                remaining--;
                CPUWriteByte(dest, block);
                dest++;
            }
        } else // Uncompressed
        {
            blockHeader++;
            while (blockHeader-- && remaining) {
                remaining--;
                u8 byte = CPUReadByte(src);
                src++;
                CPUWriteByte(dest, byte);
                dest++;
            }
        }
    }
}

static void RLUnCompVramImpl(const void *src, void *dest)
{
    int remaining = CPUReadMemory(src) >> 8;
    int padding = (4 - remaining) & 0x3;
    int blockHeader;
    int block;
    int halfWord = 0;
    src += 4;
    while (remaining > 0) {
        blockHeader = CPUReadByte(src);
        src++;
        if (blockHeader & 0x80) // Compressed?
        {
            blockHeader &= 0x7F;
            blockHeader += 3;
            block = CPUReadByte(src);
            src++;
            while (blockHeader-- && remaining) {
                remaining--;
                if ((uintptr_t)dest & 1) {
                    halfWord |= block << 8;
                    CPUWriteHalfWord((void *)((uintptr_t)dest ^ 1), halfWord);
                } else
                    halfWord = block;
                dest++;
            }
        } else // Uncompressed
        {
            blockHeader++;
            while (blockHeader-- && remaining) {
                remaining--;
                u8 byte = CPUReadByte(src);
                src++;
                if ((uintptr_t)dest & 1) {
                    halfWord |= byte << 8;
                    CPUWriteHalfWord((void *)((uintptr_t)dest ^ 1), halfWord);
                } else
                    halfWord = byte;
                dest++;
            }
        }
    }
    if ((uintptr_t)dest & 1) {
        padding--;
        dest++;
    }
    for (; padding > 0; padding -= 2, dest += 2)
        CPUWriteHalfWord(dest, 0);
}

const s16 sineTable[256]
    = { (s16)0x0000, (s16)0x0192, (s16)0x0323, (s16)0x04B5, (s16)0x0645, (s16)0x07D5, (s16)0x0964, (s16)0x0AF1, (s16)0x0C7C, (s16)0x0E05,
        (s16)0x0F8C, (s16)0x1111, (s16)0x1294, (s16)0x1413, (s16)0x158F, (s16)0x1708, (s16)0x187D, (s16)0x19EF, (s16)0x1B5D, (s16)0x1CC6,
        (s16)0x1E2B, (s16)0x1F8B, (s16)0x20E7, (s16)0x223D, (s16)0x238E, (s16)0x24DA, (s16)0x261F, (s16)0x275F, (s16)0x2899, (s16)0x29CD,
        (s16)0x2AFA, (s16)0x2C21, (s16)0x2D41, (s16)0x2E5A, (s16)0x2F6B, (s16)0x3076, (s16)0x3179, (s16)0x3274, (s16)0x3367, (s16)0x3453,
        (s16)0x3536, (s16)0x3612, (s16)0x36E5, (s16)0x37AF, (s16)0x3871, (s16)0x392A, (s16)0x39DA, (s16)0x3A82, (s16)0x3B20, (s16)0x3BB6,
        (s16)0x3C42, (s16)0x3CC5, (s16)0x3D3E, (s16)0x3DAE, (s16)0x3E14, (s16)0x3E71, (s16)0x3EC5, (s16)0x3F0E, (s16)0x3F4E, (s16)0x3F84,
        (s16)0x3FB1, (s16)0x3FD3, (s16)0x3FEC, (s16)0x3FFB, (s16)0x4000, (s16)0x3FFB, (s16)0x3FEC, (s16)0x3FD3, (s16)0x3FB1, (s16)0x3F84,
        (s16)0x3F4E, (s16)0x3F0E, (s16)0x3EC5, (s16)0x3E71, (s16)0x3E14, (s16)0x3DAE, (s16)0x3D3E, (s16)0x3CC5, (s16)0x3C42, (s16)0x3BB6,
        (s16)0x3B20, (s16)0x3A82, (s16)0x39DA, (s16)0x392A, (s16)0x3871, (s16)0x37AF, (s16)0x36E5, (s16)0x3612, (s16)0x3536, (s16)0x3453,
        (s16)0x3367, (s16)0x3274, (s16)0x3179, (s16)0x3076, (s16)0x2F6B, (s16)0x2E5A, (s16)0x2D41, (s16)0x2C21, (s16)0x2AFA, (s16)0x29CD,
        (s16)0x2899, (s16)0x275F, (s16)0x261F, (s16)0x24DA, (s16)0x238E, (s16)0x223D, (s16)0x20E7, (s16)0x1F8B, (s16)0x1E2B, (s16)0x1CC6,
        (s16)0x1B5D, (s16)0x19EF, (s16)0x187D, (s16)0x1708, (s16)0x158F, (s16)0x1413, (s16)0x1294, (s16)0x1111, (s16)0x0F8C, (s16)0x0E05,
        (s16)0x0C7C, (s16)0x0AF1, (s16)0x0964, (s16)0x07D5, (s16)0x0645, (s16)0x04B5, (s16)0x0323, (s16)0x0192, (s16)0x0000, (s16)0xFE6E,
        (s16)0xFCDD, (s16)0xFB4B, (s16)0xF9BB, (s16)0xF82B, (s16)0xF69C, (s16)0xF50F, (s16)0xF384, (s16)0xF1FB, (s16)0xF074, (s16)0xEEEF,
        (s16)0xED6C, (s16)0xEBED, (s16)0xEA71, (s16)0xE8F8, (s16)0xE783, (s16)0xE611, (s16)0xE4A3, (s16)0xE33A, (s16)0xE1D5, (s16)0xE075,
        (s16)0xDF19, (s16)0xDDC3, (s16)0xDC72, (s16)0xDB26, (s16)0xD9E1, (s16)0xD8A1, (s16)0xD767, (s16)0xD633, (s16)0xD506, (s16)0xD3DF,
        (s16)0xD2BF, (s16)0xD1A6, (s16)0xD095, (s16)0xCF8A, (s16)0xCE87, (s16)0xCD8C, (s16)0xCC99, (s16)0xCBAD, (s16)0xCACA, (s16)0xC9EE,
        (s16)0xC91B, (s16)0xC851, (s16)0xC78F, (s16)0xC6D6, (s16)0xC626, (s16)0xC57E, (s16)0xC4E0, (s16)0xC44A, (s16)0xC3BE, (s16)0xC33B,
        (s16)0xC2C2, (s16)0xC252, (s16)0xC1EC, (s16)0xC18F, (s16)0xC13B, (s16)0xC0F2, (s16)0xC0B2, (s16)0xC07C, (s16)0xC04F, (s16)0xC02D,
        (s16)0xC014, (s16)0xC005, (s16)0xC000, (s16)0xC005, (s16)0xC014, (s16)0xC02D, (s16)0xC04F, (s16)0xC07C, (s16)0xC0B2, (s16)0xC0F2,
        (s16)0xC13B, (s16)0xC18F, (s16)0xC1EC, (s16)0xC252, (s16)0xC2C2, (s16)0xC33B, (s16)0xC3BE, (s16)0xC44A, (s16)0xC4E0, (s16)0xC57E,
        (s16)0xC626, (s16)0xC6D6, (s16)0xC78F, (s16)0xC851, (s16)0xC91B, (s16)0xC9EE, (s16)0xCACA, (s16)0xCBAD, (s16)0xCC99, (s16)0xCD8C,
        (s16)0xCE87, (s16)0xCF8A, (s16)0xD095, (s16)0xD1A6, (s16)0xD2BF, (s16)0xD3DF, (s16)0xD506, (s16)0xD633, (s16)0xD767, (s16)0xD8A1,
        (s16)0xD9E1, (s16)0xDB26, (s16)0xDC72, (s16)0xDDC3, (s16)0xDF19, (s16)0xE075, (s16)0xE1D5, (s16)0xE33A, (s16)0xE4A3, (s16)0xE611,
        (s16)0xE783, (s16)0xE8F8, (s16)0xEA71, (s16)0xEBED, (s16)0xED6C, (s16)0xEEEF, (s16)0xF074, (s16)0xF1FB, (s16)0xF384, (s16)0xF50F,
        (s16)0xF69C, (s16)0xF82B, (s16)0xF9BB, (s16)0xFB4B, (s16)0xFCDD, (s16)0xFE6E };

void BgAffineSet(struct BgAffineSrcData *src, struct BgAffineDstData *dest, s32 count)
{
    for (s32 i = 0; i < count; i++) {
        s32 cx = src[i].texX;
        s32 cy = src[i].texY;
        s16 dispx = src[i].scrX;
        s16 dispy = src[i].scrY;
        s16 rx = src[i].sx;
        s16 ry = src[i].sy;
        u16 theta = src[i].alpha >> 8;
        s32 a = sineTable[(theta + 0x40) & 255];
        s32 b = sineTable[theta];

        s16 dx = (rx * a) >> 14;
        s16 dmx = (rx * b) >> 14;
        s16 dy = (ry * b) >> 14;
        s16 dmy = (ry * a) >> 14;

        dest[i].pa = dx;
        dest[i].pb = -dmx;
        dest[i].pc = dy;
        dest[i].pd = dmy;

        s32 startx = cx - dx * dispx + dmx * dispy;
        s32 starty = cy - dy * dispx - dmy * dispy;

        dest[i].dx = startx;
        dest[i].dy = starty;
    }
}

void ObjAffineSet(struct ObjAffineSrcData *src, void *dest, s32 count, s32 offset)
{
    for (s32 i = 0; i < count; i++) {
        s16 rx = src[i].xScale;
        s16 ry = src[i].yScale;
        u16 theta = src[i].rotation >> 8;

        s32 a = (s32)sineTable[(theta + 64) & 255];
        s32 b = (s32)sineTable[theta];

        s16 dx = ((s32)rx * a) >> 14;
        s16 dmx = ((s32)rx * b) >> 14;
        s16 dy = ((s32)ry * b) >> 14;
        s16 dmy = ((s32)ry * a) >> 14;

        CPUWriteHalfWord(dest, dx);
        dest += offset;
        CPUWriteHalfWord(dest, -dmx);
        dest += offset;
        CPUWriteHalfWord(dest, dy);
        dest += offset;
        CPUWriteHalfWord(dest, dmy);
        dest += offset;
    }
}

void SoftReset(u32 resetFlags) { }

void SoftResetExram(u32 resetFlags) { }

u8 BinToBcd(u8 bin)
{
    int placeCounter = 1;
    u8 out = 0;
    do {
        out |= (bin % 10) * placeCounter;
        placeCounter *= 16;
    } while ((bin /= 10) > 0);

    return out;
}

// Following functions taken from mGBA's source
u16 ArcTan(s16 i)
{
    s32 a = -((i * i) >> 14);
    s32 b = ((0xA9 * a) >> 14) + 0x390;
    b = ((b * a) >> 14) + 0x91C;
    b = ((b * a) >> 14) + 0xFB6;
    b = ((b * a) >> 14) + 0x16AA;
    b = ((b * a) >> 14) + 0x2081;
    b = ((b * a) >> 14) + 0x3651;
    b = ((b * a) >> 14) + 0xA2F9;

    return (i * b) >> 16;
}

u16 ArcTan2(s16 x, s16 y)
{
    if (!y) {
        if (x >= 0)
            return 0;
        return 0x8000;
    }
    if (!x) {
        if (y >= 0)
            return 0x4000;
        return 0xC000;
    }
    if (y >= 0) {
        if (x >= 0) {
            if (x >= y)
                return ArcTan((y << 14) / x);
        } else if (-x >= y)
            return ArcTan((y << 14) / x) + 0x8000;
        return 0x4000 - ArcTan((x << 14) / y);
    } else {
        if (x <= 0) {
            if (-x > -y)
                return ArcTan((y << 14) / x) + 0x8000;
        } else if (x >= -y)
            return ArcTan((y << 14) / x) + 0x10000;
        return 0xC000 - ArcTan((x << 14) / y);
    }
}

u16 Sqrt(u32 num)
{
    if (!num)
        return 0;
    u32 lower;
    u32 upper = num;
    u32 bound = 1;
    while (bound < upper) {
        upper >>= 1;
        bound <<= 1;
    }
    while (1) {
        upper = num;
        u32 accum = 0;
        lower = bound;
        while (1) {
            u32 oldLower = lower;
            if (lower <= upper >> 1)
                lower <<= 1;
            if (oldLower >= upper >> 1)
                break;
        }
        while (1) {
            accum <<= 1;
            if (upper >= lower) {
                ++accum;
                upper -= lower;
            }
            if (lower == bound)
                break;
            lower >>= 1;
        }
        u32 oldBound = bound;
        bound += accum;
        bound >>= 1;
        if (bound >= oldBound) {
            bound = oldBound;
            break;
        }
    }
    return bound;
}

int MultiBoot(struct MultiBootParam *mp) { return 0; }

// sa3-3ds: the BIOS calls timed (Port_TakeGameTicks), while logging
// (sa3-3ds: what they write of VRAM noted: bgcache.c, Port_VramWritten)
void Port_VramWritten(const void *dst, uint32_t bytes);
#define CPUSET_BYTES(cnt) (((cnt) & 0x1FFFFF) * (((cnt) >> 26) & 1 ? 4 : 2))
void CpuSet(const void *src, void *dst, u32 cnt) { Port_VramWritten(dst, CPUSET_BYTES(cnt)); TIMED(GT_COPY, CpuSetImpl(src, dst, cnt)); }
void CpuFastSet(const void *src, void *dst, u32 cnt) { Port_VramWritten(dst, ((cnt & 0x1FFFFF) + 7) / 8 * 32); TIMED(GT_COPY, CpuFastSetImpl(src, dst, cnt)); }
void LZ77UnCompVram(const void *src_, void *dest_) { Port_VramWritten(dest_, CPUReadMemory(src_) >> 8); TIMED(GT_DECOMP, LZ77UnCompVramImpl(src_, dest_)); }
void LZ77UnCompWram(const void *src, void *dst) { Port_VramWritten(dst, CPUReadMemory(src) >> 8); TIMED(GT_DECOMP, LZ77UnCompWramImpl(src, dst)); }
void RLUnCompWram(const void *src, void *dest) { Port_VramWritten(dest, CPUReadMemory(src) >> 8); TIMED(GT_DECOMP, RLUnCompWramImpl(src, dest)); }
void RLUnCompVram(const void *src, void *dest) { Port_VramWritten(dest, (CPUReadMemory(src) >> 8) + 3); TIMED(GT_DECOMP, RLUnCompVramImpl(src, dest)); }
