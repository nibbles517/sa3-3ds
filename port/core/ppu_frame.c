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

void BgCache_PaletteMidFrame(void); // (pmd/bgcache.c)
static int sDrawing; // (the frame drawn: Ppu_DrawFramePmd)

static inline void LineStart(int line)
{
    REG_VCOUNT = line;
    if (((REG_DISPSTAT >> 8) & 0xFF) == REG_VCOUNT) {
        REG_DISPSTAT |= INTR_FLAG_VCOUNT;
        if (REG_DISPSTAT & DISPSTAT_VCOUNT_INTR) {
            gIntrTable[INTR_INDEX_VCOUNT]();
            // (sa3-3ds: palettes changed there, e.g. the water's: the lines
            // below drawn with them, not the background cache's colours)
            if (sDrawing)
                BgCache_PaletteMidFrame();
        }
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

extern int gPortBlackFrames;
extern unsigned char gPortFramedFill;
void Ppu_ReloadAffine(int i); // (pmd/ppu.c)
static void Ppu_SetAffineLine(int i, const int16_t *p4, int32_t x, int32_t y)
{
    memcpy(&REG_BASE[0x20 + i * 0x10], p4, 8);
    memcpy(&REG_BASE[0x28 + i * 0x10], &x, 4);
    memcpy(&REG_BASE[0x2C + i * 0x10], &y, 4);
    Ppu_ReloadAffine(i);
}

void Ppu_RunFrameUndrawn(void)
{
    if (gPortBlackFrames > 0)
        gPortBlackFrames--;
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
extern int16_t gPortGameH; // (pmd/port_view.h)
void Ppu_RenderLine(int line, uint16_t *dst);
void Ppu_RenderObjBarLine(int line, uint16_t *dst, int gameH);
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

// The framed view's picture frame (view.c, gPortFramedDecor): a thin gold
// frame drawn just outside a part of the GBA screen (GBA coordinates), with
// the colour effect the backdrop has (the game's fades)
static uint16_t DecorColor(int r, int g, int b)
{
    uint16_t cnt = *(u16 *)&REG_BASE[0x50];
    int effect = (cnt >> 6) & 3, evy = *(u16 *)&REG_BASE[0x54] & 0x1F;
    if (evy > 16)
        evy = 16;
    if ((cnt & 0x20) && effect == 2) { // brighter
        r += ((31 - r) * evy) >> 4; g += ((31 - g) * evy) >> 4; b += ((31 - b) * evy) >> 4;
    } else if ((cnt & 0x20) && effect == 3) { // darker
        r -= (r * evy) >> 4; g -= (g * evy) >> 4; b -= (b * evy) >> 4;
    }
    return (uint16_t)(r | (g << 5) | (b << 10));
}

static void DrawDecor(uint16_t *out, int outW, int outH, int ox, int oy)
{
    // (from the outside in: dark edge, light gold, gold, gold, dark edge)
    uint16_t c[5] = { DecorColor(7, 5, 2), DecorColor(30, 26, 14), DecorColor(25, 19, 8),
                      DecorColor(21, 15, 6), DecorColor(6, 4, 2) };
    int x0 = ox + gPortFramedDecorRect[0], y0 = oy + gPortFramedDecorRect[1];
    int x1 = x0 + gPortFramedDecorRect[2], y1 = y0 + gPortFramedDecorRect[3]; // (the picture: [x0, x1) x [y0, y1))
    for (int i = 0; i < 5; i++) {
        int l = x0 - 5 + i, r = x1 + 4 - i, t = y0 - 5 + i, b = y1 + 4 - i;
        for (int x = l; x <= r; x++) {
            if (x < 0 || x >= outW)
                continue;
            if (t >= 0 && t < outH) out[t * outW + x] = c[i];
            if (b >= 0 && b < outH) out[b * outW + x] = c[i];
        }
        for (int y = t; y <= b; y++) {
            if (y < 0 || y >= outH)
                continue;
            if (l >= 0 && l < outW) out[y * outW + l] = c[i];
            if (r >= 0 && r < outW) out[y * outW + r] = c[i];
        }
    }
}

// The framed view's zoom (view.c, gPortFramedZoom): a part of the GBA
// screen (GBA coordinates) drawn that many times as big in the middle of the
// wide screen, black around it. With the GBA screen's lines drawn without
// the sprites (noObj: in mode 0), only the backgrounds are made bigger: the
// sprites (the credits' names) are put back at their own size and place.
extern int gPortRenderNoObj;
static uint16_t sNoObj[DISPLAY_WIDTH_MAX * DISPLAY_HEIGHT_MAX];

static void DrawZoom(uint16_t *out, int outW, int outH, int ox, int oy, const uint16_t *noObj)
{
    static uint16_t src[DISPLAY_WIDTH_MAX * DISPLAY_HEIGHT_MAX];
    static uint16_t obj[DISPLAY_WIDTH_MAX * DISPLAY_HEIGHT_MAX];
    static uint8_t objAt[DISPLAY_WIDTH_MAX * DISPLAY_HEIGHT_MAX];
    int n = gPortFramedZoom;
    int sx = ox + gPortFramedZoomRect[0], sy = oy + gPortFramedZoomRect[1];
    int sw = gPortFramedZoomRect[2], sh = gPortFramedZoomRect[3];
    int dw = sw * n, dh = sh * n, dx = (outW - dw) / 2, dy = (outH - dh) / 2;
    const uint16_t *from = noObj ? noObj : out;
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++)
            src[y * sw + x] = from[(sy + y) * outW + sx + x];
    if (noObj) {
        for (int i = 0; i < outW * outH; i++) {
            objAt[i] = out[i] != noObj[i];
            obj[i] = out[i];
        }
    }
    memset(out, 0, outW * outH * sizeof(uint16_t));
    for (int y = 0; y < dh; y++) {
        int oyy = dy + y;
        if (oyy < 0 || oyy >= outH)
            continue;
        const uint16_t *s = &src[(y / n) * sw];
        uint16_t *d = &out[oyy * outW];
        for (int x = 0; x < dw; x++) {
            int oxx = dx + x;
            if (oxx >= 0 && oxx < outW)
                d[oxx] = s[x / n];
        }
    }
    if (noObj)
        for (int i = 0; i < outW * outH; i++)
            if (objAt[i])
                out[i] = obj[i];
}

void Ppu_DrawFramePmd(uint16_t *out)
{
    extern int gPortHoldFrames, gPortBlackFrames;
    if (gPortHoldFrames > 0) {
        // (the frame after a cut between scenes (TasksDestroyAll): the last
        // one shown again, not the new one's VRAM with the old registers)
        gPortHoldFrames--;
        if (gPortBlackFrames <= 0) {
            Ppu_RunFrameUndrawn();
            return;
        }
    }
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
    // (the letterboxed wide view: the game's lines in the middle, the lines
    // above and below black but for sprites wholly there: view.c)
    int bars = gPortWideView && gPortLetterbox;
    int outW = framed ? DISPLAY_WIDTH_MAX : DISPLAY_WIDTH;
    int outH = (framed || bars) ? DISPLAY_HEIGHT_MAX : DISPLAY_HEIGHT;
    int oy = bars ? (outH + 160) / 2 - DISPLAY_HEIGHT : !framed ? 0 : (gPortFramedOy >= 0) ? gPortFramedOy : (outH - DISPLAY_HEIGHT) / 2;
    gPortScreenW = outW;
    gPortScreenH = outH;
    Ppu_SetView(gPortWideView || framed);
    if (framed)
        Ppu_SetFramedView((outW - DISPLAY_WIDTH) / 2, oy);
    gPortGameH = DISPLAY_HEIGHT; // (ppu.c: WinBottom)
    SetWideMaps();
    BgCache_Prepare(REG_BASE, gPortWideView); // (before the first line)
    sDrawing = 1;
    Ppu_BeginFrame();
    uint64_t t1 = ticks ? ticks() : 0;
    sProf[PROF_PREPARE] += t1 - t0;

    // (the zoom, decided by the frame's first registers; without the
    // sprites only in mode 0: a line drawn twice there changes nothing)
    int zoom = framed && gPortFramedZoom > 1 && *(u16 *)&REG_BASE[0x08] == gPortFramedZoomCnt;
    int zoomNoObj = zoom && (*(u16 *)&REG_BASE[0] & 7) == 0;
    if (zoomNoObj)
        memset(sNoObj, 0, sizeof(sNoObj));
    // (the framed view's lines past the GBA screen's: BG2's registers the
    // game's, gPortFramedBg2Lines, line 0's put back after the lines above)
    int bg2Lines = framed && gPortFramedBg2LinesOn;
    struct PortAffineLine bg2Line0;
    if (bg2Lines) {
        memcpy(bg2Line0.p, &REG_BASE[0x20], 8);
        memcpy(&bg2Line0.x, &REG_BASE[0x28], 4);
        memcpy(&bg2Line0.y, &REG_BASE[0x2C], 4);
    }
    for (int s = 0; s < oy; s++) {
        if (bg2Lines)
            Ppu_SetAffineLine(0, gPortFramedBg2Lines[s].p, gPortFramedBg2Lines[s].x, gPortFramedBg2Lines[s].y);
        if (bars)
            Ppu_RenderObjBarLine(s - oy, &out[s * outW], DISPLAY_HEIGHT);
        else
            Ppu_RenderLine(s - oy, &out[s * outW]);
    }
    if (bg2Lines && oy > 0)
        Ppu_SetAffineLine(0, bg2Line0.p, bg2Line0.x, bg2Line0.y);
    for (int line = 0; line < DISPLAY_HEIGHT; line++) {
        uint64_t a = ticks ? ticks() : 0;
        LineStart(line);
        uint64_t b = ticks ? ticks() : 0;
        if (dump)
            memcpy(sDump.regs[line], REG_BASE, DUMP_REGS);
        if (gPortWideView)
            SetWideMaps();
        if (zoomNoObj) {
            gPortRenderNoObj = 1;
            Ppu_RenderLine(line, &sNoObj[(line + oy) * outW]);
            gPortRenderNoObj = 0;
        }
        Ppu_RenderLine(line, &out[(line + oy) * outW]);
        if (line == DISPLAY_HEIGHT - 1) {
            for (int s = DISPLAY_HEIGHT + oy; s < outH; s++) {
                if (bg2Lines)
                    Ppu_SetAffineLine(0, gPortFramedBg2Lines[s].p, gPortFramedBg2Lines[s].x, gPortFramedBg2Lines[s].y);
                if (bars)
                    Ppu_RenderObjBarLine(s - oy, &out[s * outW], DISPLAY_HEIGHT);
                else
                    Ppu_RenderLine(s - oy, &out[s * outW]);
            }
            // (the framed view's fill: view.c, gPortFramedFill)
            if (framed && gPortFramedFill) {
                uint16_t bd = PLTT[0];
                uint16_t fill = DecorColor(bd & 31, (bd >> 5) & 31, (bd >> 10) & 31);
                int ox = (outW - DISPLAY_WIDTH) / 2;
                for (int y = 0; y < outH; y++) {
                    uint16_t *row = &out[y * outW];
                    int inside = y >= oy && y < oy + DISPLAY_HEIGHT;
                    for (int x = 0; x < outW; x++)
                        if (!inside || x < ox || x >= ox + DISPLAY_WIDTH)
                            row[x] = fill;
                }
            }
            if (framed && gPortFramedDecor && (*(u16 *)&REG_BASE[0] & 0x100) && *(u16 *)&REG_BASE[0x08] == gPortFramedDecorCnt)
                DrawDecor(out, outW, outH, (outW - DISPLAY_WIDTH) / 2, oy);
            if (zoom)
                DrawZoom(out, outW, outH, (outW - DISPLAY_WIDTH) / 2, oy, zoomNoObj ? sNoObj : NULL);
        }
        uint64_t c = ticks ? ticks() : 0;
        LineEnd();
        uint64_t d = ticks ? ticks() : 0;
        sProf[PROF_LINES_OTHER] += (b - a) + (d - c); // the interrupts and DMAs
    }
    sDrawing = 0;
    if (gPortBlackFrames > 0) {
        gPortBlackFrames--;
        memset(out, 0, (size_t)outW * outH * sizeof(*out));
    }
    if (dump)
        DumpEnd();
}
