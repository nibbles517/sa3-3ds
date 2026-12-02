// The frame drawn with pmd-red-3ds's renderer (pmd/ppu.c, pmd/bgcache.c):
// line by line, with the VCount and HBlank interrupts and the HBlank DMAs in
// between, in the same order sa3's own renderer has them (ppu_sdl.c), and
// the renderer's frame setup first, as pmd-red-3ds's frame.c does it.
// Also: a frame not drawn (frame skip), and the drawing profile.

#include <stdint.h>
#include <string.h>

#include "global.h"
#include "core.h"
#include "gba/defines.h"
#include "gba/io_reg.h"
#include "platform/shared/dma.h"
#include "port.h"

extern IntrFunc gIntrTable[16];

// pmd/ppu.c's profile (pmd_glue.c): the renderer's parts, summed
extern uint64_t (*gPpuTicks)(void);
extern uint64_t gPpuProf[3];

extern uint32_t gPpuStat[STAT_COUNT];

static uint64_t sProf[PROF_COUNT];

void Port_TakeStats(uint32_t out[STAT_COUNT])
{
    for (int i = 0; i < STAT_COUNT; i++) {
        out[i] = gPpuStat[i];
        gPpuStat[i] = 0;
    }
}

void Port_SetProfiling(uint64_t (*ticks)(void))
{
    gPpuTicks = ticks;
}

void Port_TakeProfile(uint64_t out[PROF_COUNT])
{
    sProf[PROF_BG] = gPpuProf[0];
    sProf[PROF_OBJ] = gPpuProf[1];
    sProf[PROF_COMPOSE] = gPpuProf[2];
    for (int i = 0; i < PROF_COUNT; i++)
        out[i] = sProf[i];
    for (int i = 0; i < PROF_COUNT; i++)
        sProf[i] = 0;
    gPpuProf[0] = gPpuProf[1] = gPpuProf[2] = 0;
}

static inline void LineStart(int line)
{
    REG_VCOUNT = line;
    if (((REG_DISPSTAT >> 8) & 0xFF) == REG_VCOUNT) {
        REG_DISPSTAT |= INTR_FLAG_VCOUNT;
        if (REG_DISPSTAT & DISPSTAT_VCOUNT_INTR)
            gIntrTable[INTR_INDEX_VCOUNT]();
    }
}

static inline void LineEnd(void)
{
    REG_DISPSTAT |= INTR_FLAG_HBLANK;
    RunDMAs(DMA_HBLANK);
    if (REG_DISPSTAT & DISPSTAT_HBLANK_INTR)
        gIntrTable[INTR_INDEX_HBLANK]();
    REG_DISPSTAT &= ~INTR_FLAG_HBLANK;
    REG_DISPSTAT &= ~INTR_FLAG_VCOUNT;
}

void Ppu_RunFrameUndrawn(void)
{
    for (int line = 0; line < DISPLAY_HEIGHT; line++) {
        LineStart(line);
        LineEnd();
    }
}

// --- Frame dump (port.h) ----------------------------------------------------------

#define DUMP_VRAM 0x18000
struct Dump {
    char magic[4];
    uint32_t version, width, height;
    uint8_t vram[DUMP_VRAM];
    uint8_t pltt[0x400];
    uint8_t oam[0x400];
    uint8_t regs[160][DUMP_REGS]; // (the GBA-sized picture's: no dumps of the wide view)
    uint8_t plttEnd[0x400];
};
static struct Dump sDump;
static bool sDumpWanted;

void Port_RequestDump(void) { sDumpWanted = true; }

static void DumpBegin(void)
{
    memcpy(sDump.magic, "SA3D", 4);
    sDump.version = 1;
    sDump.width = DISPLAY_WIDTH;
    sDump.height = DISPLAY_HEIGHT;
    memcpy(sDump.vram, VRAM, DUMP_VRAM);
    memcpy(sDump.pltt, PLTT, 0x400);
    memcpy(sDump.oam, OAM, 0x400);
}

static void DumpEnd(void)
{
    memcpy(sDump.plttEnd, PLTT, 0x400);
    Backend_SaveDump(&sDump, sizeof(sDump));
}


// pmd/port.h and pmd/bgcache.h (not included: they're plain stdint C, and
// sa3's headers name the same memory differently)
void Ppu_BeginFrame(void);
void Ppu_RenderLine(int line, uint16_t *dst);
void Ppu_SetView(int wide);
void Ppu_SetFramedView(int ox, int oy);
void BgCache_Prepare(const uint8_t *regs, int wide);
extern int gPortScreenW, gPortScreenH;
struct PortWideBg {
    uint16_t *map;
    int32_t scrollX, scrollY;
};
extern struct PortWideBg gPortWideBg[4];

// The wide view's level maps (screen blocks 32-63: 512x512, rows of 64
// entries, as sa3's widescreen build lays them out; background.c) drawn
// through the renderer's wide-map path, scrolled by the line's registers.
static void SetWideMaps(void)
{
    u16 dispcnt = *(u16 *)&REG_BASE[0];
    int mode = dispcnt & 7;
    for (int bg = 0; bg < 4; bg++) {
        u16 cnt = *(u16 *)&REG_BASE[0x08 + bg * 2];
        int text = mode == 0 || (mode == 1 && bg < 2);
        int sb = (cnt >> 8) & 0x3F;
        struct PortWideBg *w = &gPortWideBg[bg];
        if (gPortWideView && text && sb >= 32) {
            w->map = (uint16_t *)&VRAM[sb * 0x800];
            w->scrollX = *(u16 *)&REG_BASE[0x10 + bg * 4] & 0x1FF;
            w->scrollY = *(u16 *)&REG_BASE[0x12 + bg * 4] & 0x1FF;
        } else {
            w->map = NULL;
        }
    }
}

void Ppu_DrawFramePmd(uint16_t *out)
{
    uint64_t (*ticks)(void) = gPpuTicks;
    uint64_t t0 = ticks ? ticks() : 0;
    bool dump = sDumpWanted && !gPortWideView;
    sDumpWanted = false;
    if (dump)
        DumpBegin();
    // (the framed view: the GBA-sized picture in the middle of the wide
    // screen, view.c; the lines above and below it drawn with its first's
    // and last's registers)
    int framed = gPortFramedView && !gPortWideView;
    int outW = framed ? DISPLAY_WIDTH_MAX : DISPLAY_WIDTH;
    int outH = framed ? DISPLAY_HEIGHT_MAX : DISPLAY_HEIGHT;
    int oy = !framed ? 0 : (gPortFramedOy >= 0) ? gPortFramedOy : (outH - DISPLAY_HEIGHT) / 2;
    gPortScreenW = outW;
    gPortScreenH = outH;
    Ppu_SetView(gPortWideView || framed);
    if (framed)
        Ppu_SetFramedView((outW - DISPLAY_WIDTH) / 2, oy);
    SetWideMaps();
    BgCache_Prepare(REG_BASE, gPortWideView); // (before the first line)
    Ppu_BeginFrame();
    uint64_t t1 = ticks ? ticks() : 0;
    sProf[PROF_PREPARE] += t1 - t0;

    for (int s = 0; s < oy; s++)
        Ppu_RenderLine(s - oy, &out[s * outW]);
    for (int line = 0; line < DISPLAY_HEIGHT; line++) {
        uint64_t a = ticks ? ticks() : 0;
        LineStart(line);
        uint64_t b = ticks ? ticks() : 0;
        if (dump)
            memcpy(sDump.regs[line], REG_BASE, DUMP_REGS);
        if (gPortWideView)
            SetWideMaps();
        Ppu_RenderLine(line, &out[(line + oy) * outW]);
        if (line == DISPLAY_HEIGHT - 1)
            for (int s = DISPLAY_HEIGHT + oy; s < outH; s++)
                Ppu_RenderLine(s - oy, &out[s * outW]);
        uint64_t c = ticks ? ticks() : 0;
        LineEnd();
        uint64_t d = ticks ? ticks() : 0;
        sProf[PROF_LINES_OTHER] += (b - a) + (d - c); // the interrupts and DMAs
    }
    if (dump)
        DumpEnd();
}
