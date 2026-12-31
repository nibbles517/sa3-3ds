// The frame drawn with pmd-red-3ds's renderer (pmd/ppu.c, pmd/bgcache.c):
// line by line, with the VCount and HBlank interrupts and the HBlank DMAs in
// between, in the same order sa3's own renderer has them (ppu_sdl.c), and
// the renderer's frame setup first, as pmd-red-3ds's frame.c does it.
// Also: a frame not drawn (frame skip), and the drawing profile.

#include <stdint.h>
#include <string.h>
#include <stdio.h>

#include "global.h"
#include "core.h"
#include "gba/defines.h"
#include "gba/io_reg.h"
#include "platform/shared/dma.h"
#include "port.h"

extern IntrFunc gIntrTable[16];

// The drawing list (pmd/gpulist.h, pmd/listframe.c): see DrawSplit
int Ppu_ListLine(int line);
void Ppu_ListAffine(const int32_t x[2], const int32_t y[2]);
int Ppu_ListObjects(int lines);
int Ppu_ListObjectsStart(int lines, const uint8_t *regs, int helper, int *async); // (pmd/listframe.c)
void Ppu_ListObjectsWork(void);
void Ppu_ListObjectsHelp(void);
int Ppu_ListObjectsJoin(void);
int Ppu_ListClipObjects(void);
void Ppu_ListView(int oy, int gameH, int bars); // (pmd/ppu.c: sa3-3ds, the framed and letterboxed views)
int Ppu_ListRectOn(void);
int Ppu_ListClipView(void);
void Ppu_ListSetRect(int x0, int y0, int x1, int y1, uint16_t outside); // (pmd/listframe.c)
void Ppu_ListBegin(int w, int h);
void Ppu_ListDone(int listOk, const uint16_t *out, int outW, int outH);
extern int gPortListMode;
int gPortFrameListed; // (port.h: the frame was described, not drawn: Backend_PresentList)

// pmd/ppu.c's profile (pmd_glue.c): the renderer's parts, summed
extern uint64_t (*gPpuTicks)(void);
extern uint64_t gPpuProf[3];

extern uint32_t gPpuStat[STAT_COUNT];
extern uint64_t gPpuProfB[3]; // (pmd/ppu_b.c: the second core's copy)
extern uint32_t gPpuStatB[];

static uint64_t sProf[PROF_COUNT];

void Port_TakeStats(uint32_t out[STAT_COUNT])
{
    for (int i = 0; i < STAT_COUNT; i++) {
        out[i] = gPpuStat[i] + gPpuStatB[i]; // (both cores' lines)
        gPpuStat[i] = 0;
        gPpuStatB[i] = 0;
    }
}

void Port_SetProfiling(uint64_t (*ticks)(void))
{
    gPpuTicks = ticks;
}

void Port_TakeProfile(uint64_t out[PROF_COUNT])
{
    sProf[PROF_BG] = gPpuProf[0] + gPpuProfB[0]; // (both cores' time)
    sProf[PROF_OBJ] = gPpuProf[1] + gPpuProfB[1];
    sProf[PROF_COMPOSE] = gPpuProf[2] + gPpuProfB[2];
    for (int i = 0; i < PROF_COUNT; i++)
        out[i] = sProf[i];
    for (int i = 0; i < PROF_COUNT; i++)
        sProf[i] = 0;
    gPpuProf[0] = gPpuProf[1] = gPpuProf[2] = 0;
    gPpuProfB[0] = gPpuProfB[1] = gPpuProfB[2] = 0;
}

void BgCache_PaletteMidFrame(void); // (pmd/bgcache.c)
static int sDrawing; // (the frame drawn: Ppu_DrawFramePmd; 2: its interrupts run ahead of the drawing, DrawSplit)
static int sIntrRan; // (an interrupt ran since the palettes were last looked at: DrawSplit)
extern u8 gNumHBlankIntrs; // (core.c: the HBlank interrupt's functions)

// sa3-3ds: the VCount interrupt's function as it was when the frame began
// (platform.c: after the VBlank interrupt). On the GBA the frame is shown
// while the game's tasks run; a task changing the function (the water's,
// when the screen goes wholly under water) does so after the top lines are
// shown. Here the frame is drawn after them: with the new function, the
// frame the water's line left the top was drawn above water, a flash.
IntrFunc gPortVCountFn;

static inline void LineStart(int line)
{
    REG_VCOUNT = line;
    if (((REG_DISPSTAT >> 8) & 0xFF) == REG_VCOUNT) {
        REG_DISPSTAT |= INTR_FLAG_VCOUNT;
        if (REG_DISPSTAT & DISPSTAT_VCOUNT_INTR) {
            (gPortVCountFn ? gPortVCountFn : gIntrTable[INTR_INDEX_VCOUNT])();
            // (sa3-3ds: palettes changed there, e.g. the water's: the lines
            // below drawn with them, not the background cache's colours)
            if (sDrawing == 1)
                BgCache_PaletteMidFrame();
            sIntrRan = 1; // (DrawSplit: the palettes looked at)
        }
    }
}

static inline void LineEnd(void)
{
    REG_DISPSTAT |= INTR_FLAG_HBLANK;
    RunDMAs(DMA_HBLANK);
    if (REG_DISPSTAT & DISPSTAT_HBLANK_INTR) {
        gIntrTable[INTR_INDEX_HBLANK]();
        if (gNumHBlankIntrs)
            sIntrRan = 1;
    }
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
extern int gBgCacheDeferPal;
void BgCache_ApplyPending(void);
void BgCache_PaletteVersion(int ver, const uint16_t *pal);
#define BGC_PAL_VERSIONS 3 // (pmd/bgcache.h)
// The renderer's two copies (pmd/ppu.c, pmd/ppu_b.c): the frame's lines drawn
// on two cores at once (DrawSplit below)
void Ppu_SetLineRegs(const uint8_t *regs);
void Ppu_SetLinePalette(const void *pltt, int ver);
void Ppu_SetAffineState(const int32_t x[2], const int32_t y[2], const uint32_t lx[2], const uint32_t ly[2]);
void Ppu_WideMapsFromRegs(int wide);
void PpuB_SetLineRegs(const uint8_t *regs);
void PpuB_SetLinePalette(const void *pltt, int ver);
void PpuB_SetAffineState(const int32_t x[2], const int32_t y[2], const uint32_t lx[2], const uint32_t ly[2]);
void PpuB_WideMapsFromRegs(int wide);
void PpuB_BeginFrame(void);
void PpuB_RenderLine(int line, uint16_t *dst);
void PpuB_RenderObjBarLine(int line, uint16_t *dst, int gameH);
void PpuB_SetView(int wide);
void PpuB_SetFramedView(int ox, int oy);
extern int gPortScreenW, gPortScreenH;
struct PortWideBg {
    uint16_t *map;
    int32_t scrollX, scrollY;
};
extern struct PortWideBg gPortWideBg[4];

// The wide view's level maps (screen blocks 32-63: 512x512, rows of 64
// entries, as sa3's widescreen build lays them out; background.c) drawn
// through the renderer's wide-map path, scrolled by the line's registers.
static void SetWideMapsFrom(const u8 *regs) // (sa3-3ds: from a line's saved registers too)
{
    u16 dispcnt = *(const u16 *)&regs[0];
    int mode = dispcnt & 7;
    for (int bg = 0; bg < 4; bg++) {
        u16 cnt = *(const u16 *)&regs[0x08 + bg * 2];
        int text = mode == 0 || (mode == 1 && bg < 2);
        int sb = (cnt >> 8) & 0x3F;
        struct PortWideBg *w = &gPortWideBg[bg];
        if (gPortWideView && text && sb >= 32) {
            w->map = (uint16_t *)&VRAM[sb * 0x800];
            w->scrollX = *(const u16 *)&regs[0x10 + bg * 4] & 0x1FF;
            w->scrollY = *(const u16 *)&regs[0x12 + bg * 4] & 0x1FF;
        } else {
            w->map = NULL;
        }
    }
}
static void SetWideMaps(void) { SetWideMapsFrom(REG_BASE); }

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

// (from the outside in: dark edge, light gold, gold, gold, dark edge)
static void DecorColors(uint16_t *c)
{
    c[0] = DecorColor(7, 5, 2);
    c[1] = DecorColor(30, 26, 14);
    c[2] = DecorColor(25, 19, 8);
    c[3] = DecorColor(21, 15, 6);
    c[4] = DecorColor(6, 4, 2);
}

static void DrawDecor(uint16_t *out, int outW, int outH, int ox, int oy)
{
    // (from the outside in: dark edge, light gold, gold, gold, dark edge)
    uint16_t c[5];
    DecorColors(c);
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
    static uint16_t col[DISPLAY_WIDTH_MAX]; // (the source column of each screen column; 0xFFFF: black)
    int n = gPortFramedZoom;
    int sx = ox + gPortFramedZoomRect[0], sy = oy + gPortFramedZoomRect[1];
    int sw = gPortFramedZoomRect[2], sh = gPortFramedZoomRect[3];
    int dw = sw * n, dh = sh * n, dx = (outW - dw) / 2, dy = (outH - dh) / 2;
    const uint16_t *from = noObj ? noObj : out;
    for (int y = 0; y < sh; y++)
        memcpy(&src[y * sw], &from[(sy + y) * outW + sx], sw * sizeof(uint16_t));
    for (int x = 0; x < outW; x++)
        col[x] = (x >= dx && x < dx + dw) ? (uint16_t)((x - dx) / n) : 0xFFFF;
    for (int y = 0; y < outH; y++) {
        uint16_t *d = &out[y * outW];
        const uint16_t *no = noObj ? &noObj[y * outW] : NULL;
        int in = y >= dy && y < dy + dh;
        const uint16_t *s = in ? &src[((y - dy) / n) * sw] : NULL;
        for (int x = 0; x < outW; x++) {
            if (no && d[x] != no[x])
                continue; // (a sprite: kept at its own size and place)
            unsigned c = col[x];
            d[x] = (in && c != 0xFFFF) ? s[c] : 0;
        }
    }
}

// --- The frame's lines on two cores ------------------------------------------------
//
// The interrupts and HBlank DMAs of all the frame's lines are run first, on
// the main core, each line's registers copied as they are when the line is
// drawn (as Ppu_RenderLine would read them), with its affine backgrounds'
// reference points (worked out as the renderer does), and the palettes
// copied wherever they changed (the water's colours, from its line down).
// Then the lines are drawn by both cores at once, eight at a time, each with
// its own copy of the renderer (pmd/ppu.c, pmd/ppu_b.c); the background
// cache's tiles are decoded by whichever gets to them first (bgcache.c).
//
// A frame whose interrupts write VRAM or OAM (seen through the DMAs: the
// lines drawn after all of them would see the writes too early) is drawn
// that way once, then the next frames line by line on one core.

#define SPLIT_REGS 0x60
#define SPLIT_CHUNK 8

// sa3-3ds: a drawing-list frame's background cache prepared on the other
// core (before its sound) while this one runs the frame's interrupts, from
// copies of the frame's start's registers, palettes and wide maps
// (Ppu_FrameEarly); the lines then described from their saved registers
// (DrawSplit). Its parts are taken by both cores (bgcache.c,
// BgCache_PrepareWork): the other one's first, then this one's too once its
// interrupts are done (PrepareJobFinish). sPrepJob: 0 none, 1 given, 2 the
// other core on it, 3 it's left, 4 done here alone (it can't start then).
#define WARM_TILES 192 // (a frame's; a 64x64 map in about 20 frames)
void BgCache_Warm(int budget);
void BgCache_HelpArm(int bg); // (sa3-3ds: the other core's help, pmd/bgcache.c)
void BgCache_Help(int rowsMax);
void BgCache_HelpFinish(void);
void BgCache_HelpArm(int bg);
void BgCache_HelpArmRows(int bg, int top, int rows);
void BgCache_TodoCount(int n[4]);
extern struct BgCache *gBgCacheHelp;

// sa3-3ds: a new screen's first frame (many more of its backgrounds' tiles
// to be decoded than after the last frame's lines; not one of a run of such
// frames, as Cyber Track's tile animations make every few frames): the
// other core helps with the cache with the most, its rows on the screen
// (bgcache.c: BgCache_HelpArmRows; after it lists the sprites), and the
// frame pacing doesn't count the frames it makes late towards every other
// frame (3ds/main.c: gPortColdFrames)
#define COLD_TILES 300
unsigned int gPortColdFrames;
static int sTodoAfter[4]; // (each cache's, after the last drawn frame's lines and warming)
static void ColdFrame(const uint8_t *regs, int oy, int outH)
{
    static uint32_t sLastBig = 0x80000000u;
    int n[4], all = 0, bg = -1, most = 0;
    BgCache_TodoCount(n);
    for (int b = 0; b < 4; b++) {
        int d = n[b] - sTodoAfter[b];
        if (d <= 0)
            continue;
        all += d;
        if (d > most)
            most = d, bg = b;
    }
    if (all < COLD_TILES)
        return;
    uint32_t f = Port_FrameCount(), last = sLastBig;
    sLastBig = f;
    if (f - last <= 30)
        return; // (a run of them)
    gPortColdFrames++;
    if (gBgCacheHelp != NULL || !gBgCacheDeferPal || most < COLD_TILES / 2)
        return;
    uint16_t dispcnt, vofs16;
    memcpy(&dispcnt, &regs[0], 2);
    memcpy(&vofs16, &regs[0x12 + 4 * bg], 2);
    int mode = dispcnt & 7;
    int affine = (mode == 1 && bg == 2) || (mode == 2 && bg >= 2);
    int vofs = vofs16 & 0x1FF;
    if (affine)
        BgCache_HelpArmRows(bg, 0, 64);
    else
        BgCache_HelpArmRows(bg, (vofs - oy) >> 3, outH / 8 + 2);
}
int gPortHelpTest; // (sa3-3ds: the host's: BgCache_Help here, that many rows, before the lines are described)
void BgCache_PrepareBegin(const uint8_t *regs, int wide, const uint16_t *pal, const struct PortWideBg *wbg);
void BgCache_PrepareWork(void);
void BgCache_PrepareWait(void);
static volatile int sPrepJob;
static uint8_t sPrepRegs[SPLIT_REGS];
static uint16_t sPrepPal[256];
static struct PortWideBg sPrepWide[4];
static int sPrepWideOn;
int Ppu_PrepareJobTake(void) // (the other core, platform.c: before its sound)
{
    int expect = 1;
    if (!__atomic_compare_exchange_n(&sPrepJob, &expect, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return 0;
    BgCache_PrepareWork();
    __atomic_store_n(&sPrepJob, 3, __ATOMIC_RELEASE);
    return 1;
}
static void PrepareJobFinish(void) // (here: the parts left done, and the other core's waited for)
{
    if (__atomic_load_n(&sPrepJob, __ATOMIC_ACQUIRE) == 0)
        return;
    int expect = 1;
    __atomic_compare_exchange_n(&sPrepJob, &expect, 4, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    BgCache_PrepareWork();
    BgCache_PrepareWait();
    int state;
    while ((state = __atomic_load_n(&sPrepJob, __ATOMIC_ACQUIRE)) == 2)
        ; // (its last part done, the other core leaving the parts: moments)
    __atomic_store_n(&sPrepJob, 0, __ATOMIC_RELAXED);
}
struct LineJob {
    uint8_t regs[SPLIT_REGS];
    int32_t affX[2], affY[2];
    uint32_t latchX[2], latchY[2];
    int16_t gameLine;
    uint8_t palVer, bar;
};
static struct LineJob sJobs[DISPLAY_HEIGHT_MAX];
static uint8_t sPalV[BGC_PAL_VERSIONS + 1][PLTT_SIZE] __attribute__((aligned(4)));
static uint8_t sPostRegs[SPLIT_REGS];
static uint16_t sPostBackdrop;
static uint16_t *sSplitOut;
static int sSplitOutW, sSplitN;
static volatile int sSplitNext; // (the next chunk of lines to draw)
static volatile int sSplitDone; // (chunks drawn)
static int sSplitPost;          // (the lines changed after: the framed view's fill, frame, black, zoom)
static uint16_t *sSplitNoObj;   // (the zoom's lines without the sprites, or NULL)
static int sSplitZoom;          // (the frame is zoomed after: DrawZoom)
extern int gPortRenderNoObj, gPortRenderNoObjB;
static int sSplitSeqFrames;     // frames to draw on one core (VRAM/OAM written mid-frame)
volatile int gPortDmaVideo;     // (shared/dma.c: DMAs into the palettes 1, VRAM or OAM 2)
int gPortSplitHelper;           // (platform.c: the other core helps draw this frame)
int gPortSplitTest;             // (the host runner: both copies used on one core, to test them)
static volatile int sSplitReady; // 1: lines to draw, 2: none (DrawSplit / Ppu_SplitNone), 3: the list's sprites (then 1 or 2)

// The affine reference points as the renderer keeps them (pmd/ppu.c:
// BeginFrame, AffineReloadIfWritten, AffineAdvance)
static int32_t sTrX[2], sTrY[2];
static uint32_t sTrLX[2], sTrLY[2];
static inline uint32_t Rg32(const uint8_t *r, unsigned o) { uint32_t v; memcpy(&v, &r[o], 4); return v; }
static inline int16_t Rg16s(const uint8_t *r, unsigned o) { int16_t v; memcpy(&v, &r[o], 2); return v; }
static inline uint16_t Rg16(const uint8_t *r, unsigned o) { uint16_t v; memcpy(&v, &r[o], 2); return v; }
static inline int32_t Sx28(uint32_t v) { return (int32_t)(v << 4) >> 4; }

static void TrackStart(const uint8_t *r, int oy)
{
    for (int i = 0; i < 2; i++) {
        sTrLX[i] = Rg32(r, 0x28 + i * 0x10);
        sTrLY[i] = Rg32(r, 0x2C + i * 0x10);
        sTrX[i] = Sx28(sTrLX[i]) - oy * Rg16s(r, 0x22 + i * 0x10);
        sTrY[i] = Sx28(sTrLY[i]) - oy * Rg16s(r, 0x26 + i * 0x10);
    }
}

static void TrackLine(struct LineJob *j, int force)
{
    for (int i = 0; i < 2; i++) {
        uint32_t x = Rg32(j->regs, 0x28 + i * 0x10), y = Rg32(j->regs, 0x2C + i * 0x10);
        if (force || x != sTrLX[i]) { sTrLX[i] = x; sTrX[i] = Sx28(x); }
        if (force || y != sTrLY[i]) { sTrLY[i] = y; sTrY[i] = Sx28(y); }
        j->affX[i] = sTrX[i];
        j->affY[i] = sTrY[i];
        j->latchX[i] = sTrLX[i];
        j->latchY[i] = sTrLY[i];
        sTrX[i] += Rg16s(j->regs, 0x22 + i * 0x10);
        sTrY[i] += Rg16s(j->regs, 0x26 + i * 0x10);
    }
}

static void JobAffineOverride(struct LineJob *j, int s)
{
    memcpy(&j->regs[0x20], gPortFramedBg2Lines[s].p, 8);
    memcpy(&j->regs[0x28], &gPortFramedBg2Lines[s].x, 4);
    memcpy(&j->regs[0x2C], &gPortFramedBg2Lines[s].y, 4);
}

// Draws chunks of lines until none are left, with one copy of the renderer
static void DrawJobs(int b, int s0, int s1);
static void DrawChunks(int b)
{
    for (;;) {
        int k = __atomic_fetch_add(&sSplitNext, 1, __ATOMIC_ACQ_REL);
        int s0 = k * SPLIT_CHUNK;
        if (s0 >= sSplitN)
            return;
        int s1 = s0 + SPLIT_CHUNK > sSplitN ? sSplitN : s0 + SPLIT_CHUNK;
        if (gPortSplitTest)
            b = gPortSplitTest == 2 ? 0 : k & 1; // (one core, both copies: in turn; 2: the first only)
        DrawJobs(b, s0, s1);
        if (!sSplitPost)
            Backend_LinesDrawn(sSplitOut, sSplitOutW, s0, s1); // (converted for the screen there, by this core)
        __atomic_fetch_add(&sSplitDone, 1, __ATOMIC_RELEASE);
    }
}

static void DrawJobs(int b, int s0, int s1)
{
    {
        for (int s = s0; s < s1; s++) {
            struct LineJob *j = &sJobs[s];
            uint16_t *dst = &sSplitOut[s * sSplitOutW];
            const void *pal = sPalV[j->palVer];
            // (the zoom's lines without the sprites too: mode 0, so drawing
            // a line twice changes nothing)
            int noObj = sSplitNoObj && !j->bar && j->gameLine >= 0 && j->gameLine < DISPLAY_HEIGHT;
            if (!b) {
                Ppu_SetLineRegs(j->regs);
                Ppu_SetLinePalette(pal, j->palVer);
                Ppu_SetAffineState(j->affX, j->affY, j->latchX, j->latchY);
                Ppu_WideMapsFromRegs(gPortWideView);
                if (j->bar)
                    Ppu_RenderObjBarLine(j->gameLine, dst, DISPLAY_HEIGHT);
                else
                    Ppu_RenderLine(j->gameLine, dst);
                if (noObj) {
                    gPortRenderNoObj = 1;
                    Ppu_RenderLine(j->gameLine, &sSplitNoObj[s * sSplitOutW]);
                    gPortRenderNoObj = 0;
                }
            } else {
                PpuB_SetLineRegs(j->regs);
                PpuB_SetLinePalette(pal, j->palVer);
                PpuB_SetAffineState(j->affX, j->affY, j->latchX, j->latchY);
                PpuB_WideMapsFromRegs(gPortWideView);
                if (j->bar)
                    PpuB_RenderObjBarLine(j->gameLine, dst, DISPLAY_HEIGHT);
                else
                    PpuB_RenderLine(j->gameLine, dst);
                if (noObj) {
                    gPortRenderNoObjB = 1;
                    PpuB_RenderLine(j->gameLine, &sSplitNoObj[s * sSplitOutW]);
                    gPortRenderNoObjB = 0;
                }
            }
        }
    }
}

// The other core's part (platform.c: after the frame's sound): waits until
// the main core has run the frame's interrupts, then draws chunks of lines
// with the second copy (or nothing, the frame not drawn that way)
extern uint64_t gPortWorkTicks[5]; // (platform.c: the worker's time, for the log)
void Ppu_SplitHelp(void)
{
    uint64_t (*ticks)(void) = gPpuTicks;
    uint64_t t = ticks ? ticks() : 0, t1;
#define WORK_SPENT(k) do { if (ticks) { t1 = ticks(); gPortWorkTicks[k] += t1 - t; t = t1; } } while (0)
    for (;;) {
        int r;
        while (!(r = __atomic_load_n(&sSplitReady, __ATOMIC_ACQUIRE)))
            Backend_HelperWait();
        WORK_SPENT(3);
        if (r == 3) { // (the drawing list's sprites, while the lines are described: then what comes next)
            Ppu_ListObjectsHelp();
            WORK_SPENT(1);
            BgCache_Help(64); // (sa3-3ds: armed only in Cyber Track: bgcache.c)
            WORK_SPENT(4);
            while (__atomic_load_n(&sSplitReady, __ATOMIC_ACQUIRE) == 3)
                Backend_HelperWait();
            WORK_SPENT(3);
            continue;
        }
        if (r == 1) {
            DrawChunks(1);
            WORK_SPENT(2);
        }
        return;
    }
#undef WORK_SPENT
}

// A new frame: nothing for the other core yet (platform.c, before starting it)
void Ppu_SplitBegin(void) { __atomic_store_n(&sSplitReady, 0, __ATOMIC_RELEASE); }

// No lines for the other core this frame (not drawn, or drawn on one core)
void Ppu_SplitNone(void)
{
    int r = __atomic_load_n(&sSplitReady, __ATOMIC_ACQUIRE);
    if (gPortSplitHelper && (r == 0 || r == 3)) { // (3: the list's sprites done, ppu_frame.c)
        __atomic_store_n(&sSplitReady, 2, __ATOMIC_RELEASE);
        Backend_HelperSignal();
    }
}

int SameBlocks(const uint32_t *a, const uint32_t *b, int n); // (pmd/bgcache.c: 32 bytes a step, ldm on the 3DS)
// sa3-3ds: the palettes' changes down the screen whose colours the caches
// haven't made yet (BgCache_PaletteVersion: their colour tables, every row
// coloured again on the other core after): a frame the GPU draws doesn't
// use them. Made when it's drawn here after all (DrawSplit). (gpulist.c,
// where it is: a strip row (pixels the renderer makes) under the change:
// not listed.)
extern int gPortPalVerDeferred;
int gPortListSkipEvery; // (sa3-3ds: the host's test, SA3HOST_LISTSKIP: every nth frame to be listed drawn here instead)
static unsigned sListSkipN;

static int SplitPalCheck(int *ver)
{
    // (after each line whose interrupts ran: every line, where a background
    // scrolls line by line; memcmp a byte or word at a time took most of
    // half a millisecond a frame on an Old 3DS)
    if (SameBlocks((const uint32_t *)PLTT, (const uint32_t *)sPalV[*ver], PLTT_SIZE / 32) == PLTT_SIZE / 32)
        return 1;
    if (*ver >= BGC_PAL_VERSIONS)
        return 0; // (more changes than kept apart: the last kept for the rest)
    (*ver)++;
    memcpy(sPalV[*ver], PLTT, PLTT_SIZE);
    if (gBgCacheDeferPal) { // (sa3-3ds: a frame to be listed: the caches' colours for them only if it's drawn here after all, DrawSplit)
        gPortPalVerDeferred = *ver;
        return 1;
    }
    PrepareJobFinish(); // (sa3-3ds: the caches prepared first, if the other core's on it)
    BgCache_PaletteVersion(*ver, (const uint16_t *)sPalV[*ver]);
    return 1;
}

static int sListOk; // (the frame is being described for the drawing list: Ppu_DrawFramePmd, DrawSplit)
void Ppu_ListFail(int why); // (pmd/listframe.c: the frame not listed, and why)
int Ppu_ListPalBands(const void *pal0, const void *pal1); // (pmd/listframe.c: the palettes as they were)
int Ppu_ListZoom(int n, int x, int y, int w, int h, int zoomObj); // (pmd/listframe.c: the framed view's zoom)
void Ppu_ListDecor(int x0, int y0, int x1, int y1, const uint16_t *c); // (... its picture frame)
enum { LIST_WHY_PALETTE = 100, LIST_WHY_VRAM };

static void DrawSplit(uint16_t *out, int framed, int bars, int outW, int outH, int oy, int bg2Lines, uint16_t *noObj)
{
    PpuB_SetLineRegs(NULL); // (the frame's setup from the live registers, as the first copy's)
    PpuB_SetLinePalette(NULL, 0);
    if (framed)
        PpuB_SetView(1), PpuB_SetFramedView((outW - DISPLAY_WIDTH) / 2, oy);
    else
        PpuB_SetView(gPortWideView);
    PpuB_BeginFrame();
    // (sa3-3ds: the cache given to the other core: the lines described after
    // the interrupts, from their saved registers; else as they run)
    int twoPhase = __atomic_load_n(&sPrepJob, __ATOMIC_ACQUIRE) != 0 && sListOk;
    if (!twoPhase) {
        PrepareJobFinish();
        ColdFrame((const uint8_t *)REG_BASE, framed || bars ? oy : 0, outH);
    }
    // (sa3-3ds: the framed and letterboxed views' lines, the GBA screen's
    // and those above and below it: described after, from their registers)
    int describeAfter = sListOk && (twoPhase || framed || bars);
    if (sListOk)
        Ppu_ListView(oy, DISPLAY_HEIGHT, bars);

    int ver = 0, ok = 1;
    gPortPalVerDeferred = 0;
    memcpy(sPalV[0], PLTT, PLTT_SIZE);
    gPortDmaVideo = 0;
    sIntrRan = 0;
    sDrawing = 2;

    // The frame's interrupts, each line's registers (the lines above the
    // game's: its first registers; below: its last)
    TrackStart(REG_BASE, framed ? oy : 0);
    for (int s = 0; s < oy; s++) {
        struct LineJob *j = &sJobs[s];
        memcpy(j->regs, REG_BASE, SPLIT_REGS);
        j->gameLine = s - oy;
        j->palVer = 0;
        j->bar = bars;
        if (bg2Lines)
            JobAffineOverride(j, s);
        if (!bars)
            TrackLine(j, bg2Lines);
    }
    if (bg2Lines && oy > 0) {
        struct LineJob tmp;
        memcpy(tmp.regs, REG_BASE, SPLIT_REGS);
        for (int i = 0; i < 2; i++) { // (line 0's put back: a reload)
            sTrLX[i] = Rg32(tmp.regs, 0x28 + i * 0x10);
            sTrLY[i] = Rg32(tmp.regs, 0x2C + i * 0x10);
            sTrX[i] = Sx28(sTrLX[i]);
            sTrY[i] = Sx28(sTrLY[i]);
        }
    }
    uint64_t (*ticks)(void) = gPpuTicks; // (the profile: debug.txt)
    uint64_t tIntr = 0, tSnap = 0, tList = 0;
    for (int line = 0; line < DISPLAY_HEIGHT; line++) {
        uint64_t ta = ticks ? ticks() : 0;
        LineStart(line);
        uint64_t tb = ticks ? ticks() : 0;
        tIntr += tb - ta;
        if (sIntrRan || (gPortDmaVideo & 1)) {
            sIntrRan = 0;
            gPortDmaVideo &= ~1;
            ok &= SplitPalCheck(&ver);
        }
        struct LineJob *j = &sJobs[line + oy];
        memcpy(j->regs, REG_BASE, SPLIT_REGS);
        j->gameLine = line;
        j->palVer = ver;
        j->bar = 0;
        TrackLine(j, 0);
        uint64_t tc = ticks ? ticks() : 0;
        tSnap += tc - tb;
        if (sListOk && !describeAfter) { // (the drawing list: the line described, from the live registers)
            if (ver > 1) {
                Ppu_ListFail(LIST_WHY_PALETTE); // (the palettes changed down the screen more than once)
                sListOk = 0;
            }
            else {
                Ppu_SetLinePalette(NULL, ver); // (sa3-3ds: the live palettes, and which: the second band's from 1)
                if (gPortWideView)
                    SetWideMaps();
                if (line == 0) { // (the sprites: on the other core, if it can, while the lines are described here)
                    int async;
                    sListOk = Ppu_ListObjectsStart(outH, (const uint8_t *)REG_BASE, gPortSplitHelper, &async);
                    if (async && gPortSplitHelper) {
                        __atomic_store_n(&sSplitReady, 3, __ATOMIC_RELEASE);
                        Backend_HelperSignal();
                    }
                }
                if (sListOk) {
                    Ppu_ListAffine(j->affX, j->affY); // (sa3-3ds: its affine backgrounds' points, as TrackLine has them)
                    sListOk = Ppu_ListLine(line);
                }
                Ppu_SetLinePalette(NULL, 0);
            }
        }
        uint64_t td = ticks ? ticks() : 0;
        tList += td - tc;
        if (line == DISPLAY_HEIGHT - 1) {
            for (int s = DISPLAY_HEIGHT + oy; s < outH; s++) {
                struct LineJob *b = &sJobs[s];
                memcpy(b->regs, REG_BASE, SPLIT_REGS);
                b->gameLine = s - oy;
                b->palVer = ver;
                b->bar = bars;
                if (bg2Lines)
                    JobAffineOverride(b, s);
                if (!bars)
                    TrackLine(b, bg2Lines);
            }
            memcpy(sPostRegs, REG_BASE, SPLIT_REGS);
            sPostBackdrop = PLTT[0];
        }
        uint64_t te = ticks ? ticks() : 0;
        LineEnd();
        if (ticks)
            tIntr += ticks() - te;
    }
    if (describeAfter) { // (sa3-3ds: the cache prepared (waited for: the other core's), the lines described)
        uint64_t tw = ticks ? ticks() : 0;
        if (twoPhase) {
            PrepareJobFinish();
            ColdFrame(sPrepRegs, framed || bars ? oy : 0, outH);
        }
        if (gPortHelpTest) // (the host's test: the other core's help, here first)
            BgCache_Help(gPortHelpTest);
        uint64_t tx = ticks ? ticks() : 0;
        sProf[PROF_PREPARE] += tx - tw;
        // (the framed view: every line of the output; the letterbox: the game's)
        int s0 = framed ? 0 : oy, s1 = framed ? outH : oy + DISPLAY_HEIGHT;
        for (int s = s0; s < s1 && sListOk; s++) {
            struct LineJob *j = &sJobs[s];
            if (j->palVer > 1) {
                Ppu_ListFail(LIST_WHY_PALETTE); // (the palettes changed down the screen more than once)
                sListOk = 0;
                break;
            }
            Ppu_SetLineRegs(j->regs);
            Ppu_SetLinePalette(sPalV[j->palVer], j->palVer); // (sa3-3ds: its palettes, as they were: the live ones are the frame's last)
            if (gPortWideView)
                SetWideMapsFrom(j->regs);
            if (s == s0) { // (the sprites: on the other core, if it can, while the lines are described here)
                int async;
                sListOk = Ppu_ListObjectsStart(outH, j->regs, gPortSplitHelper, &async);
                if (async && gPortSplitHelper) {
                    __atomic_store_n(&sSplitReady, 3, __ATOMIC_RELEASE);
                    Backend_HelperSignal();
                }
            }
            if (sListOk) {
                Ppu_ListAffine(j->affX, j->affY);
                sListOk = Ppu_ListLine(j->gameLine);
            }
        }
        Ppu_SetLineRegs(NULL);
        Ppu_SetLinePalette(NULL, 0);
        if (gPortWideView)
            SetWideMaps();
        tList += (ticks ? ticks() : 0) - tx;
    }
    {
        uint64_t tj = ticks ? ticks() : 0;
        if (!Ppu_ListObjectsJoin() && sListOk) // (always: started, it's done before going on)
            sListOk = 0;
        if (sListOk && !Ppu_ListClipObjects()) // (sa3-3ds: where the windows hide the sprites)
            sListOk = 0;
        if (sListOk && !Ppu_ListClipView()) // (sa3-3ds: where the framed and letterboxed views show them)
            sListOk = 0;
        if (sListOk && !Ppu_ListPalBands(sPalV[0], sPalV[1])) // (sa3-3ds: the palettes' bands: the sprites cut at the second's line)
            sListOk = 0;
        if (sListOk && (bars || (framed && Ppu_ListRectOn()))) {
            // (sa3-3ds: the backdrop only on the game's part; past it black,
            // or the framed view's fill, unfaded, as drawn here below)
            int ox = framed ? (outW - DISPLAY_WIDTH) / 2 : 0;
            uint16_t outside = 0;
            if (framed && gPortFramedFill) {
                uint16_t bd = sPostBackdrop;
                outside = DecorColor(bd & 31, (bd >> 5) & 31, (bd >> 10) & 31);
            }
            Ppu_ListSetRect(ox, oy, ox + DISPLAY_WIDTH, oy + DISPLAY_HEIGHT, outside);
        }
        // (sa3-3ds: the framed view's picture frame, as drawn below, from
        // the last line's registers; then its zoom: the GPU draws them too)
        if (sListOk && framed && gPortFramedDecor && (Rg16(sPostRegs, 0) & 0x100) && Rg16(sPostRegs, 0x08) == gPortFramedDecorCnt) {
            uint8_t live[SPLIT_REGS];
            memcpy(live, REG_BASE, SPLIT_REGS);
            memcpy(REG_BASE, sPostRegs, SPLIT_REGS);
            uint16_t c[5];
            DecorColors(c);
            memcpy(REG_BASE, live, SPLIT_REGS);
            int ox = (outW - DISPLAY_WIDTH) / 2;
            Ppu_ListDecor(ox + gPortFramedDecorRect[0], oy + gPortFramedDecorRect[1],
                          ox + gPortFramedDecorRect[0] + gPortFramedDecorRect[2], oy + gPortFramedDecorRect[1] + gPortFramedDecorRect[3], c);
        }
        if (sListOk && sSplitZoom
            && !Ppu_ListZoom(gPortFramedZoom, (outW - DISPLAY_WIDTH) / 2 + gPortFramedZoomRect[0], oy + gPortFramedZoomRect[1],
                             gPortFramedZoomRect[2], gPortFramedZoomRect[3], noObj == NULL))
            sListOk = 0;
        if (ticks)
            tList += ticks() - tj;
    }
    sProf[PROF_LINES_OTHER] += tIntr;
    sProf[PROF_SNAPSHOT] += tSnap;
    sProf[PROF_LIST] += tList;
    if (gPortDmaVideo & 2) {
        ok = 0;
        if (sListOk) {
            Ppu_ListFail(LIST_WHY_VRAM); // (tiles or sprites changed down the screen)
            sListOk = 0;
        }
    }
    if (!ok) {
        sSplitSeqFrames = 60; // (VRAM/OAM written, or too many palette changes: one core for a while)
        static unsigned sFallbacks;
        if (++sFallbacks <= 20 || sFallbacks % 100 == 0)
            Backend_Log("split: one core for 60 frames (%s mid-frame; %u times)",
                        (gPortDmaVideo & 2) ? "VRAM/OAM written" : "palettes changed too often", sFallbacks);
    }

    if (sListOk && gPortListSkipEvery > 0 && ++sListSkipN % gPortListSkipEvery == 0) { // (the host's test: drawn here after all)
        Ppu_ListFail(LIST_WHY_PALETTE);
        sListOk = 0;
    }
    if (!sListOk && gBgCacheDeferPal) { // (drawn here after all: the palette animations' marks; the changes' colours)
        BgCache_ApplyPending();
        if (gPortPalVerDeferred)
            PrepareJobFinish();
        for (int v = 1; v <= gPortPalVerDeferred; v++)
            BgCache_PaletteVersion(v, (const uint16_t *)sPalV[v]);
    }
    gPortPalVerDeferred = 0;
    gBgCacheDeferPal = 0;

    // GPU Drawing: a frame described is drawn by the backend, not here
    if (sListOk && gPortListMode == 3) {
        memcpy(sPostRegs, REG_BASE, SPLIT_REGS);
        sDrawing = 0;
        Ppu_SetLineRegs(NULL);
        Ppu_SetLinePalette(NULL, 0);
        return; // (the worker told: Ppu_SplitNone, platform.c)
    }

    // The lines, on both cores
    sSplitOut = out;
    sSplitOutW = outW;
    sSplitN = outH;
    sSplitNoObj = noObj;
    sSplitPost = (framed && (gPortFramedFill || gPortFramedDecor)) || sSplitZoom
                 || gPortBlackFrames > 0;
    __atomic_store_n(&sSplitDone, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&sSplitNext, 0, __ATOMIC_RELEASE);
    if (gPortSplitHelper) {
        __atomic_store_n(&sSplitReady, 1, __ATOMIC_RELEASE);
        Backend_HelperSignal();
    }
    DrawChunks(0);
    int chunks = (outH + SPLIT_CHUNK - 1) / SPLIT_CHUNK;
    while (__atomic_load_n(&sSplitDone, __ATOMIC_ACQUIRE) < chunks)
        ; // (the other core's last lines: at most a chunk)
    sDrawing = 0;
    Ppu_SetLineRegs(NULL);
    Ppu_SetLinePalette(NULL, 0);

    // What the last line's registers decide (the framed view's fill and
    // picture frame), with them
    uint8_t live[SPLIT_REGS];
    memcpy(live, REG_BASE, SPLIT_REGS);
    memcpy(REG_BASE, sPostRegs, SPLIT_REGS);
    if (framed && gPortFramedFill) {
        uint16_t bd = sPostBackdrop;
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
    memcpy(REG_BASE, live, SPLIT_REGS);
}

// sa3-3ds: whether the drawing list can take the view (the framed view's
// zoom, Special Stage floor lines and picture frame: not), as
// Ppu_DrawFramePmd decides it, from the live registers
static int ListableView(void)
{
    if (!gPortFramedView || gPortWideView)
        return 1;
    return 1; // (sa3-3ds: the zoom and the picture frame too, now: gpulist.h)
}

// sa3-3ds: before the other core starts its frame (platform.c), a frame to
// be drawn: if the drawing list will be tried, its background cache given
// to the other core (as Ppu_DrawFramePmd would prepare it; the same tests)
int gPortEarlyPrepOff; // (sa3-3ds: the 3DS's test switch: the cache prepared on this core)
__attribute__((weak)) int Port_CurrentLevel(void); // (platform.c: LEVEL_INDEX, -1 outside a level)
void Ppu_FrameEarly(void)
{
    extern int gPortHoldFrames, gPortBlackFrames;
    PrepareJobFinish(); // (one given and not drawn: done now, the other core out of it)
    if (gPortHoldFrames > 0 || gPortBlackFrames > 0 || sDumpWanted || !gPortListMode || sSplitSeqFrames != 0)
        return;
    if (!ListableView() || gPortEarlyPrepOff)
        return; // (not listed)
    SetWideMaps();
    memcpy(sPrepRegs, REG_BASE, SPLIT_REGS);
    memcpy(sPrepPal, PLTT, sizeof(sPrepPal));
    memcpy(sPrepWide, gPortWideBg, sizeof(sPrepWide));
    sPrepWideOn = gPortWideView;
    gBgCacheDeferPal = gPortListMode == 3; // (as Ppu_DrawFramePmd)
    BgCache_PrepareBegin(sPrepRegs, sPrepWideOn, sPrepPal, sPrepWide);
    // (sa3-3ds: Cyber Track's acts 1-3 (not its boss): its backdrop's tiles,
    // most of its tile animations' decoding, helped with by the other core
    // once its sprites are listed: bgcache.c, BgCache_Help)
    int lvl = Port_CurrentLevel ? Port_CurrentLevel() : -1;
    BgCache_HelpArm(gBgCacheDeferPal && lvl >= 53 && lvl <= 55 ? 3 : -1);
    __atomic_store_n(&sPrepJob, 1, __ATOMIC_RELEASE);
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
    int outW = framed ? DISPLAY_WIDTH_VIEW : DISPLAY_WIDTH; // (sa3-3ds: the wide view's: 400, or Fit's 320)
    int outH = (framed || bars) ? DISPLAY_HEIGHT_MAX : DISPLAY_HEIGHT;
    int oy = bars ? (outH + 160) / 2 - DISPLAY_HEIGHT : !framed ? 0 : (gPortFramedOy >= 0) ? gPortFramedOy : (outH - DISPLAY_HEIGHT) / 2;
    gPortScreenW = outW;
    gPortScreenH = outH;
    Ppu_SetView(gPortWideView || framed);
    if (framed)
        Ppu_SetFramedView((outW - DISPLAY_WIDTH) / 2, oy);
    gPortGameH = DISPLAY_HEIGHT; // (ppu.c: WinBottom)
    SetWideMaps();
    // (a frame the GPU will draw, if its list works out: the palette
    // animations' marks for this renderer's colours later, bgcache.c)
    if (__atomic_load_n(&sPrepJob, __ATOMIC_ACQUIRE) == 0) {
        gBgCacheDeferPal = !dump && gPortListMode == 3 && sSplitSeqFrames == 0 && ListableView()
                           && gPortBlackFrames <= 0;
        BgCache_Prepare(REG_BASE, gPortWideView); // (before the first line)
    }
    // (else given to the other core, Ppu_FrameEarly: done before the lines are described, DrawSplit)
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
    // (the drawing list: described as the frame's interrupts run ahead of
    // the drawing, DrawSplit; the frames it can take so far, the wide
    // view's and the GBA-sized one's)
    int listMode = dump ? 0 : gPortListMode;
    if (!dump && (gPortSplitHelper || gPortSplitTest || listMode) && sSplitSeqFrames == 0) {
        sSplitZoom = zoom;
        sListOk = listMode && gPortBlackFrames <= 0; // (sa3-3ds: the zoom and picture frame too: DrawSplit)
        if (listMode)
            Ppu_ListBegin(outW, outH);
        DrawSplit(out, framed, bars, outW, outH, oy, bg2Lines, zoomNoObj ? sNoObj : NULL);
        BgCache_HelpFinish(); // (sa3-3ds: the other core's help done)
        if (zoom && !(sListOk && listMode == 3)) // (sa3-3ds: listed: the GPU's, nothing drawn here)
            DrawZoom(out, outW, outH, (outW - DISPLAY_WIDTH) / 2, oy, zoomNoObj ? sNoObj : NULL);
        if (listMode)
            Ppu_ListDone(sListOk, out, outW, outH);
        gPortFrameListed = listMode == 3 && sListOk;
        goto end;
    }
    PrepareJobFinish(); // (sa3-3ds: given, but drawn here: prepared first)
    if (sSplitSeqFrames > 0)
        sSplitSeqFrames--;
    gPortFrameListed = 0;
    if (listMode) { // (not described: drawn on one core, below)
        Ppu_ListBegin(outW, outH);
        Ppu_ListDone(0, out, outW, outH);
    }
    Ppu_SplitNone();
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
end:
    // (sa3-3ds: the lines done, on either core: the caches' tiles not on
    // the screen decoded ahead, a part a frame, bgcache.c: BgCache_Warm)
    BgCache_HelpFinish();
    if (!dump)
        BgCache_Warm(WARM_TILES);
    BgCache_TodoCount(sTodoAfter); // (ColdFrame's, next frame)
    if (gPortBlackFrames > 0) {
        gPortBlackFrames--;
        memset(out, 0, (size_t)outW * outH * sizeof(*out));
    }
    if (dump)
        DumpEnd();
}
