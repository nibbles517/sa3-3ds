// sa3-3ds: pmd-red-3ds's renderer (port/core/ppu.c at commit 9a79b39), unchanged
// but for the #undef before `#define gPortRegs sRegs`, the profile's timing
// in Ppu_RenderLine (gPpuTicks, gPpuProf: off unless set) and counts
// (gPpuStat), in Compose: effects that change nothing taken as none, and in
// RenderObjects: regular sprites a tile row at a time, rotated ones' texture
// position stepped rather than multiplied out; Compose keeps the top layer
// only when an effect needs it; RenderAffineBg reads the palette by
// halfwords (the same pixels: make test). Its wide view, HUD row
// and drawing list are never switched on here. Copy changes over from
// pmd-red-3ds as they come.

// Scanline renderer for GBA video state held in shadow memory.
//
// Renders one 240-pixel line at a time from the shadow registers, VRAM, palette
// and OAM, so mid-frame register changes (pmd-red's VCount callbacks and
// HBlank DMA) take effect on exactly the lines they do on hardware.
//
// Output is GBA BGR555 (bit 15 clear). Covers modes 0-2 (text and affine
// backgrounds), mode 3, regular and affine sprites, windows 0/1 and the object
// window, alpha blending, brighten/darken, and mosaic.
//
// Wide view (Ppu_SetView): the line is SCREEN_W (256 or 320) pixels, GBA x 0 drawn at
// screen x WIDE_OX, and lines past 159 are drawn too (up to SCREEN_H). The game
// only knows a 240x160 screen, so window edges at the screen's edges are
// stretched to the new edges, and backgrounds the game draws for the larger
// view (gPortWideBg) are read from wider maps kept outside VRAM.
//
// Speed matters here: this runs 160 times a frame on a 268 MHz CPU. Common
// cases take fast paths (whole tile rows decoded at once, layers painted back
// to front when no windows or alpha blending are active); everything else goes
// through the general per-pixel path. Text backgrounds are copied out of
// their maps kept decoded (bgcache.h) rather than decoded line by line.
// port/test/ppu_ref.c is the original
// straightforward version, and tools/test_ppu checks this file against it,
// byte for byte, on frames captured from the game.

#include <stdint.h>
#include <string.h>
#include "port.h"
#include "bgcache.h"
#include "gpulist.h"


#define W SCREEN_W_MAX // buffer size; the line drawn is sW pixels
static int sW = GBA_W, sOx = 0, sWide = 0;
// sa3-3ds: the framed view (Ppu_SetFramedView): a GBA-sized picture drawn in
// the middle of the wide screen, sOy lines down (the game's line = the
// screen's - sOy), its layers carried on past the GBA screen's edges
static int sOy = 0, sFramed = 0;
// ... and how each background (and, [4], the sprites) shows past the GBA
// screen's edges there: port_view.h, PORT_FRAME_*
#ifndef PPU_INSTANCE_B // (sa3-3ds: ppu_b.c, the second core's copy of this renderer: these are shared)
uint8_t gPortFramedBg[5];
uint16_t gPortFramedBgCnt[5]; // (... for the background while its BGxCNT is this, the sprites while BG0CNT is: port_view.h)
int16_t gPortFramedBgCopy[4][3];
int16_t gPortFramedBgClipAbove[4]; // (sa3-3ds: port_view.h) // (... flags [0]: port_view.h PORT_FRAME_SHIFT: from column [1] on, the line moved [2] columns right; PORT_FRAME_RCLAMP: its right edge carried on)
int16_t gPortFramedAffineSplit[2];
unsigned char gPortFramedBg2LinesOn; // (view.c: the Special Stage's floor lines, gPortFramedBg2Lines)
// (sa3-3ds: view.c's: the framed view's fill past the GBA screen; weak, for
// the renderer's tests, which have no view.c)
__attribute__((weak)) unsigned char gPortFramedFill;
#else
extern unsigned char gPortFramedBg2LinesOn;
extern unsigned char gPortFramedFill;
#endif

// The wide view's size (Ppu_SetView: SCREEN_W x SCREEN_H as they were then)
static int sViewW = 256, sViewH = 192, sViewOx = 8;
// Pixels per group (below): 8 (1 << 3), or 16 for lines over 256 pixels
static int sGs = 3;
// Sprite x (9 bits, GBA screen x) from which it counts as negative: 256, or
// 320 when the wide view reaches past GBA x 256 (Fit: up to 280)
static int sObjXWrap = 256;
struct PortWideBg gPortWideBg[4]; // (ppu_b.c: its own, from its lines' registers: Ppu_WideMapsFromRegs)
#ifndef PPU_INSTANCE_B
uint8_t gPortTileBg[4];
uint8_t gPortHudLines, gPortHudLeft;
uint32_t gPortHudBar[PORT_HUD_BAR_MAX]; // (PORT_HUD_BAR_MAX / 8 tiles of 8 rows)
#endif

// The I/O registers the renderer reads: the live ones, or a copy made as the
// line went by (Ppu_SetLineRegs: a frame described for the drawing list
// that has to be drawn here after all, frame.c).
static const uint8_t *sRegs = gPortRegs;

void Ppu_SetLineRegs(const uint8_t *regs)
{
    sRegs = regs ? regs : gPortRegs;
}
#undef gPortRegs // (sa3-3ds: pmd/port.h maps it to sa3's REG_BASE)
#define gPortRegs sRegs

// sa3-3ds: the palettes the renderer reads, likewise: the live ones, or a
// copy made where they changed during the frame (the lines drawn on two
// cores after the frame's interrupts all ran: ppu_frame.c), and which copy
// (0: the frame's first palettes; the background cache's colour tables)
static const unsigned char *sPltt = gPortPltt;
static int sPalVer;

void Ppu_SetLinePalette(const void *pltt, int ver)
{
    sPltt = pltt ? (const unsigned char *)pltt : gPortPltt;
    sPalVer = ver;
}
#undef gPortPltt
#define gPortPltt sPltt

// Drawing list (gpulist.h): while sListMode is set, a line of a background
// out of its cache is not copied but described (sDesc: the cache, its row,
// and its column at screen x 0, up to screen x sDesc.xb); sListXa: where the
// description starts (the wide view's text layers: their sides are not the
// map's), sListStrip: pieces of the line given as pixels (BG1's sides).
static int sListMode;
static struct { BgCache *c; int y, x, xb, have; } sDesc;
static int sListXa, sListStripN, sListStrip[2][2];
// ... BG1's sides (the wide view): its fill tile, repeated: the tile's
// texels in the cache from sListSideX, texel (x + sListSidePhase) & 7 at screen x
static int sListSide, sListSideX, sListSidePhase;

#define TILE_OY ((sViewH - GBA_H) / 2)
static int RenderTextBgVram(int bg, int line, uint16_t *out, uint16_t cnt);

void Ppu_SetView(int wide)
{
    sViewW = SCREEN_W;
    sViewH = SCREEN_H;
    sViewOx = WIDE_OX;
    sWide = wide;
    sW = wide ? sViewW : GBA_W;
    sOx = wide ? sViewOx : 0;
    sGs = sW > 256 ? 4 : 3;
    // (OAM x 0-511: at and past this, left of the screen; sa3-3ds: the game's
    // sprites reach the wide screen's right edge)
    sObjXWrap = PMD_WIDE_HACKS ? (sW > 320 ? 344 : sW > 256 ? 320 : 256) : (sW > 256 ? sW : 256);
    sOy = 0;
    sFramed = 0;
}

// sa3-3ds: the framed view, after Ppu_SetView(1) (SCREEN_W x SCREEN_H: the
// wide screen): GBA screen (0,0) at screen (ox, oy); sprites' x as the GBA's
void Ppu_SetFramedView(int ox, int oy)
{
    sViewOx = sOx = ox;
    sOy = oy;
    sFramed = 1;
    sObjXWrap = 256; // (Ppu_BeginFrame: 320 while a screen shows its sprites past the edges)
}
#define TRANSPARENT 0x8000u

enum { L_BG0, L_BG1, L_BG2, L_BG3, L_OBJ, L_BD };

// Per-line object buffer.
typedef struct {
    uint16_t color[W];   // BGR555 or TRANSPARENT
    uint8_t prio[W];     // 0-3, 4 = none
    uint8_t semi[W];     // semi-transparent (alpha) sprite pixel
    uint8_t win[W];      // inside the object window
} ObjLine;

static uint16_t sBg[4][W];
// Where each layer's line is read from: sBg, or (a text background out of
// its cache, unwrapped) straight from the cache, not copied (RenderCachedLine).
static const uint16_t *sBgSrc[4];
static const uint16_t *sLastSrc; // ... as the renderer left it
static int sWantPtr;             // the caller takes the line from sLastSrc (and does not change it)
static int sBgAny[4];               // layer has an opaque pixel on this line
// Which 8-pixel groups of the line (bit g: x 8g..8g+7) may hold an opaque
// pixel, per layer: compositing skips the others. Set by the renderers in
// sLastMask (all groups when a renderer does not track them).
static uint32_t sBgMask[4];
static uint32_t sLastMask;
// ... and which groups are opaque in all 8 pixels (0 when not tracked).
static uint32_t sBgFull[4];
static uint32_t sLastFull;
#define ALL_GROUPS 0xFFFFFFFFu

// Takes the next run of consecutive groups out of *m: x from *x0 to *x1
// (exclusive, within the line). Returns 0 when there is none left.
static inline int NextRun(uint32_t *m, int *x0, int *x1)
{
    if (*m == 0)
        return 0;
    int g = __builtin_ctz(*m);
    uint32_t rest = ~(*m >> g);
    int end = rest == 0 ? 32 : g + __builtin_ctz(rest);
    *x0 = g << sGs;
    *x1 = (end << sGs) > sW ? sW : end << sGs;
    *m = end >= 32 ? 0 : *m & (~0u << end);
    return 1;
}

// The groups covering x .. x+n-1 (n >= 1).
static inline uint32_t Groups(int x, int n)
{
    return (2u << ((x + n - 1) >> sGs)) - (1u << (x >> sGs));
}
static ObjLine sObj;
// sa3-3ds: drawing a letterbox bar's line (Ppu_RenderObjBarLine): only the
// sprites wholly outside the game's lines (0 to this) are drawn
static int sBarH;
static int sObjAny, sObjSemiAny, sObjWinAny;
static int sObjWinOnly; // (sa3-3ds: RenderObjects for the object window's shapes only: the drawing list's windows)
static int sVLimit = GBA_H;
static int sObjMinX = W, sObjMaxX = -1; // span sprites touched (this line)
static int sObjDirtyMin = 0, sObjDirtyMax = W - 1; // span to clear (last line)
static unsigned sObjPrioMask;       // priorities present among sprite pixels

// Affine backgrounds keep internal reference points that advance each line.
static int32_t sAffX[2], sAffY[2];
static uint32_t sAffLatchX[2], sAffLatchY[2];

static inline uint16_t R16(unsigned off) { return (uint16_t)(gPortRegs[off] | (gPortRegs[off + 1] << 8)); }
static inline uint32_t R32(unsigned off) { return R16(off) | ((uint32_t)R16(off + 2) << 16); }
static inline uint16_t Pal(unsigned index) { return (uint16_t)((gPortPltt[index * 2] | (gPortPltt[index * 2 + 1] << 8)) & 0x7FFF); }
#define PAL16 ((const uint16_t *)gPortPltt)

static int32_t Sext28(uint32_t v) { return (int32_t)(v << 4) >> 4; }

// The OAM entries that can show this frame (OAM is only written in VBlank).
static uint8_t sObjList[128];
static int sObjCount;

static int FramedMode(int b);

void Ppu_BeginFrame(void)
{
    // sa3-3ds: the framed view: sprites at x 256-319 shown past the GBA
    // screen's right edge only on a screen that asked for its sprites to be
    // shown past the edges (the main menu); elsewhere, as the GBA has them
    if (sFramed)
        sObjXWrap = FramedMode(4) != PORT_FRAME_CLIP ? 320 : 256;
    sObjCount = 0;
    for (int n = 0; n < 128; n++) {
        const uint8_t *o = &gPortOam[n * 8];
        uint16_t a0 = (uint16_t)(o[0] | (o[1] << 8));
        if (!((a0 >> 8) & 1) && (a0 & 0x200))
            continue; // disabled
        if (((a0 >> 14) & 3) == 3 || ((a0 >> 10) & 3) == 3)
            continue; // no such shape / mode
        sObjList[sObjCount++] = (uint8_t)n;
    }
    for (int i = 0; i < 2; i++) {
        sAffLatchX[i] = R32(0x28 + i * 0x10);
        sAffLatchY[i] = R32(0x2C + i * 0x10);
        sAffX[i] = Sext28(sAffLatchX[i]);
        sAffY[i] = Sext28(sAffLatchY[i]);
        // (sa3-3ds: the framed view's lines above the GBA screen's first)
        sAffX[i] -= sOy * (int16_t)R16(0x22 + i * 0x10);
        sAffY[i] -= sOy * (int16_t)R16(0x26 + i * 0x10);
    }
}

// A write to BGxX/BGxY mid-frame reloads the internal reference point.
static void AffineReloadIfWritten(int i)
{
    uint32_t x = R32(0x28 + i * 0x10), y = R32(0x2C + i * 0x10);
    if (x != sAffLatchX[i]) { sAffLatchX[i] = x; sAffX[i] = Sext28(x); }
    if (y != sAffLatchY[i]) { sAffLatchY[i] = y; sAffY[i] = Sext28(y); }
}

// sa3-3ds: the framed view's lines past the GBA screen's (ppu_frame.c,
// gPortFramedBg2Lines): an affine background's registers just set for one
// line, its reference point that line's own
void Ppu_ReloadAffine(int i)
{
    sAffLatchX[i] = R32(0x28 + i * 0x10);
    sAffLatchY[i] = R32(0x2C + i * 0x10);
    sAffX[i] = Sext28(sAffLatchX[i]);
    sAffY[i] = Sext28(sAffLatchY[i]);
}

// sa3-3ds: a line's affine reference points as they were when the frame's
// lines went by (ppu_frame.c: worked out there, with the latches its
// registers have, so the line's reload check finds nothing written)
void Ppu_SetAffineState(const int32_t x[2], const int32_t y[2], const uint32_t lx[2], const uint32_t ly[2])
{
    for (int i = 0; i < 2; i++) {
        sAffX[i] = x[i];
        sAffY[i] = y[i];
        sAffLatchX[i] = lx[i];
        sAffLatchY[i] = ly[i];
    }
}

// sa3-3ds: the wide view's level maps (screen blocks 32-63) from the line's
// registers (ppu_frame.c's SetWideMaps, for this renderer's own copy; none
// outside the wide view)
void Ppu_WideMapsFromRegs(int wide)
{
    uint16_t dispcnt = R16(0);
    int mode = dispcnt & 7;
    for (int bg = 0; bg < 4; bg++) {
        uint16_t cnt = R16(0x08 + bg * 2);
        int text = mode == 0 || (mode == 1 && bg < 2);
        int sb = (cnt >> 8) & 0x3F;
        struct PortWideBg *w = &gPortWideBg[bg];
        if (wide && text && sb >= 32) {
            w->map = (uint16_t *)&gPortVram[sb * 0x800];
            w->scrollX = R16(0x10 + bg * 4) & 0x1FF;
            w->scrollY = R16(0x12 + bg * 4) & 0x1FF;
        } else {
            w->map = NULL;
        }
    }
}

static void AffineAdvance(int i)
{
    sAffX[i] += (int16_t)R16(0x22 + i * 0x10); // PB
    sAffY[i] += (int16_t)R16(0x26 + i * 0x10); // PD
}

// --- Text backgrounds -------------------------------------------------------

// General per-pixel path, used only with mosaic.
static void RenderTextBgMosaic(int bg, int line, uint16_t *out)
{
    uint16_t cnt = R16(0x08 + bg * 2);
    unsigned charBase = ((cnt >> 2) & 3) * 0x4000;
    unsigned screenBase = ((cnt >> 8) & 0x1F) * 0x800;
    int color256 = (cnt >> 7) & 1;
    int size = (cnt >> 14) & 3;
    int widthPx = (size & 1) ? 512 : 256;
    int heightPx = (size & 2) ? 512 : 256;
    int hofs = R16(0x10 + bg * 4) & 0x1FF;
    int vofs = R16(0x12 + bg * 4) & 0x1FF;
    uint16_t m = R16(0x4C);
    int mosaicH = (m & 0xF) + 1;
    int mv = ((m >> 4) & 0xF) + 1;
    int y = line - (((line % mv) + mv) % mv);
    y = (y + vofs) & (heightPx - 1);

    int tileRow = y >> 3, inY = y & 7;
    for (int sx = 0; sx < sW; sx++) {
        int gx = sx - sOx;
        int px = gx - (((gx % mosaicH) + mosaicH) % mosaicH);
        int x = (px + hofs) & (widthPx - 1);
        unsigned block = 0;
        if (x >= 256) block += 1;
        if (y >= 256) block += (widthPx == 512) ? 2 : 1;
        unsigned mapOff = screenBase + block * 0x800 + ((tileRow & 31) * 32 + ((x >> 3) & 31)) * 2;
        if (mapOff + 1 >= 0x10000) { out[sx] = TRANSPARENT; continue; }
        uint16_t e = (uint16_t)(gPortVram[mapOff] | (gPortVram[mapOff + 1] << 8));
        int tx = x & 7, ty = inY;
        if (e & 0x400) tx = 7 - tx;
        if (e & 0x800) ty = 7 - ty;
        unsigned tile = e & 0x3FF;
        unsigned idx;
        if (color256) {
            unsigned a = charBase + tile * 64 + ty * 8 + tx;
            idx = (a < 0x10000) ? gPortVram[a] : 0;
            out[sx] = idx ? Pal(idx) : TRANSPARENT;
        }
        else {
            unsigned a = charBase + tile * 32 + ty * 4 + (tx >> 1);
            idx = (a < 0x10000) ? gPortVram[a] : 0;
            idx = (tx & 1) ? (idx >> 4) : (idx & 0xF);
            out[sx] = idx ? Pal((e >> 12) * 16 + idx) : TRANSPARENT;
        }
    }
}

// 16-colour palettes as decoding uses them: entry 0 TRANSPARENT, the others
// without bit 15. Built for a bank the first time a line uses it (palettes
// can change between lines).
static uint16_t sPalT[16][16];
static uint16_t sPalTBuilt; // bit per bank, for this line

static inline const uint16_t *PalT(unsigned bank)
{
    if (!(sPalTBuilt & (1u << bank))) {
        const uint16_t *pal = &PAL16[bank * 16];
        sPalT[bank][0] = TRANSPARENT;
        for (int i = 1; i < 16; i++)
            sPalT[bank][i] = pal[i] & 0x7FFF;
        sPalTBuilt |= (uint16_t)(1u << bank);
    }
    return sPalT[bank];
}

// Decodes one 8-pixel row of the tile named by map entry `e` into px[0..7].
// Returns 0 if all pixels are transparent, 2 if all are opaque, else 1.
#define HAS_ZERO_NIBBLE(v) ((((v) - 0x11111111u) & ~(v) & 0x88888888u) != 0)
#define HAS_ZERO_BYTE(v) ((((v) - 0x01010101u) & ~(v) & 0x80808080u) != 0)
static inline __attribute__((always_inline)) int DecodeTileRow(uint16_t e, unsigned charBase, int inY, int color256, uint16_t *px)
{
    int ty = (e & 0x800) ? 7 - inY : inY;
    unsigned tile = e & 0x3FF;
    int any = 0;
    if (color256) {
        unsigned a = charBase + tile * 64 + ty * 8;
        uint32_t lo = 0, hi = 0;
        if (a < 0x10000) {
            lo = *(const uint32_t *)&gPortVram[a];
            hi = *(const uint32_t *)&gPortVram[a + 4];
        }
        if ((lo | hi) == 0) {
            for (int i = 0; i < 8; i++) px[i] = TRANSPARENT;
            return 0;
        }
        for (int i = 0; i < 8; i++) {
            unsigned idx = (i < 4) ? (lo >> (8 * i)) & 0xFF : (hi >> (8 * (i - 4))) & 0xFF;
            px[i] = idx ? (PAL16[idx] & 0x7FFF) : TRANSPARENT;
        }
        any = (HAS_ZERO_BYTE(lo) || HAS_ZERO_BYTE(hi)) ? 1 : 2;
    }
    else {
        unsigned a = charBase + tile * 32 + ty * 4;
        uint32_t row = (a < 0x10000) ? *(const uint32_t *)&gPortVram[a] : 0; // 4-byte aligned by construction
        if (row == 0) {
            for (int i = 0; i < 8; i++) px[i] = TRANSPARENT;
            return 0;
        }
        const uint16_t *pal = PalT(e >> 12);
        any = HAS_ZERO_NIBBLE(row) ? 1 : 2;
        if (e & 0x400) { // horizontal flip
            px[7] = pal[row & 0xF];         px[6] = pal[(row >> 4) & 0xF];
            px[5] = pal[(row >> 8) & 0xF];  px[4] = pal[(row >> 12) & 0xF];
            px[3] = pal[(row >> 16) & 0xF]; px[2] = pal[(row >> 20) & 0xF];
            px[1] = pal[(row >> 24) & 0xF]; px[0] = pal[row >> 28];
            return any;
        }
        px[0] = pal[row & 0xF];         px[1] = pal[(row >> 4) & 0xF];
        px[2] = pal[(row >> 8) & 0xF];  px[3] = pal[(row >> 12) & 0xF];
        px[4] = pal[(row >> 16) & 0xF]; px[5] = pal[(row >> 20) & 0xF];
        px[6] = pal[(row >> 24) & 0xF]; px[7] = pal[row >> 28];
        return any;
    }
    if (e & 0x400) { // horizontal flip
        for (int i = 0; i < 4; i++) {
            uint16_t t = px[i];
            px[i] = px[7 - i];
            px[7 - i] = t;
        }
    }
    return any;
}

// A line of a background out of its cache (bgcache.h): y the map's row, x the
// map's column at the line's first pixel. Tiles not decoded yet are decoded
// first; a group is marked opaque-somewhere / opaque-all from the row bits of
// the tile columns it covers.
static inline uint64_t CacheRowBits(const uint32_t w[2], int tilesW, int tx0)
{
    // The tile columns from tx0 on, wrapping (a 32-column map: twice over)
    uint64_t v = w[0] | ((uint64_t)(tilesW == 64 ? w[1] : w[0]) << 32);
    return tx0 ? (v >> tx0) | (v << (64 - tx0)) : v;
}

// The even bits of v, packed (bit 2i to bit i).
static inline uint32_t EvenBits(uint64_t v)
{
    v &= 0x5555555555555555ull;
    v = (v | (v >> 1)) & 0x3333333333333333ull;
    v = (v | (v >> 2)) & 0x0F0F0F0F0F0F0F0Full;
    v = (v | (v >> 4)) & 0x00FF00FF00FF00FFull;
    v = (v | (v >> 8)) & 0x0000FFFF0000FFFFull;
    return (uint32_t)(v | (v >> 16));
}

#ifndef PPU_INSTANCE_B
int gPort3DMargin; // (sa3-3ds: the 3DS's 3D picture: a line's cache pieces at the screen's edges described this far past them, a layer moved by its depth showing them)
#else
extern int gPort3DMargin;
#endif

static int RenderCachedLine(BgCache *c, int y, int x, uint16_t *out)
{
    const int wPx = c->tilesW * 8;
    const int tx0 = x >> 3, skip = x & 7, ty = y >> 3;
    const int k = (skip + sW + 7) >> 3; // tile columns the line covers (at most 42)
    const uint64_t cols = (1ull << k) - 1;
    // (sa3-3ds: the tiles to decode: with gPort3DMargin, those past the edges too)
    const int dm = sListMode ? gPort3DMargin : 0;
    const int xd = (x - dm) & (wPx - 1), tx0d = xd >> 3;
    int kd = ((xd & 7) + sW + 2 * dm + 7) >> 3;
    if (kd > c->tilesW)
        kd = c->tilesW;
    const uint64_t colsd = dm ? (kd >= 64 ? ~0ull : (1ull << kd) - 1) : cols;
    const int tx0u = dm ? tx0d : tx0;

    uint64_t todo = CacheRowBits(c->todo[ty], c->tilesW, tx0u) & colsd;
    if (__builtin_expect(c == gBgCacheHelp, 0)) {
        // (sa3-3ds: the other core helping with this cache's tiles: each taken
        // by clearing its bit (whoever clears it decodes it); then those it
        // took on the line, waited for: bgcache.c, BgCache_Help)
        while (todo) {
            uint32_t lo32 = (uint32_t)todo;
            int i = lo32 ? __builtin_ctz(lo32) : 32 + __builtin_ctz((uint32_t)(todo >> 32));
            todo &= todo - 1;
            int tx = (tx0u + i) & (c->tilesW - 1);
            uint32_t bit = 1u << (tx & 31);
            if (__atomic_fetch_and(&c->todo[ty][tx >> 5], ~bit, __ATOMIC_ACQ_REL) & bit)
                BgCache_Decode(c, tx, ty);
        }
        for (;;) {
            uint32_t b2[2] = { __atomic_load_n(&gBgCacheHelpBusy[ty][0], __ATOMIC_ACQUIRE),
                               __atomic_load_n(&gBgCacheHelpBusy[ty][1], __ATOMIC_ACQUIRE) };
            if (!(CacheRowBits(b2, c->tilesW, tx0u) & colsd))
                break;
        }
    }
    while (todo) {
        uint32_t lo32 = (uint32_t)todo; // (the lowest bit: 32-bit ctz, no library call)
        int i = lo32 ? __builtin_ctz(lo32) : 32 + __builtin_ctz((uint32_t)(todo >> 32));
        todo &= todo - 1;
        BgCache_Decode(c, (tx0u + i) & (c->tilesW - 1), ty);
    }
    // (sa3-3ds: tiles the other core decoded: their pixels seen after their bits)
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint64_t any = CacheRowBits(c->any[y], c->tilesW, tx0) & cols;
    uint64_t full = CacheRowBits(c->full[y], c->tilesW, tx0) & cols;

    if (sListMode) {
        // described, not copied: the list's textures are coloured from the
        // colour numbers (so stale colours don't matter), but for a cache
        // without them (its colours made first where they are stale)
        uint64_t stale = c->indexOk ? 0 : CacheRowBits(c->recolor[ty], c->tilesW, tx0u) & colsd;
        while (stale) {
            uint32_t lo32 = (uint32_t)stale;
            int i = lo32 ? __builtin_ctz(lo32) : 32 + __builtin_ctz((uint32_t)(stale >> 32));
            stale &= stale - 1;
            BgCache_Recolor(c, (tx0u + i) & (c->tilesW - 1), ty);
        }
        sDesc.c = c;
        sDesc.y = y;
        sDesc.x = x;
        sDesc.xb = sW;
        sDesc.have = 1;
        return any != 0;
    }

    if ((sPalVer > 0 && c->indexOk) || (c->byIndex && (CacheRowBits(c->recolor[ty], c->tilesW, tx0) & cols))) {
        // the palettes are fading (or just stopped, and these colours are
        // not made yet): the colours looked up from the numbers (sa3-3ds:
        // and after the palettes changed during the frame, from theirs)
        const uint8_t *row = &c->idx[y * BGC_STRIDE];
        const uint16_t *table = sPalVer > 0 ? c->tableV[sPalVer - 1] : c->table;
        for (int sx = 0, cx = x; sx < sW;) {
            int n = wPx - cx;
            if (n > sW - sx) n = sW - sx;
            const uint8_t *s8 = &row[cx];
            uint16_t *d = &out[sx];
            int i = 0;
            for (; i + 4 <= n; i += 4) {
                d[i] = table[s8[i]];
                d[i + 1] = table[s8[i + 1]];
                d[i + 2] = table[s8[i + 2]];
                d[i + 3] = table[s8[i + 3]];
            }
            for (; i < n; i++)
                d[i] = table[s8[i]];
            sx += n;
            cx = 0;
        }
    }
    else {
        uint64_t stale = CacheRowBits(c->recolor[ty], c->tilesW, tx0) & cols;
        while (stale) { // (colours not made since the palettes last changed)
            uint32_t lo32 = (uint32_t)stale;
            int i = lo32 ? __builtin_ctz(lo32) : 32 + __builtin_ctz((uint32_t)(stale >> 32));
            stale &= stale - 1;
            BgCache_Recolor(c, (tx0 + i) & (c->tilesW - 1), ty);
        }
        const uint16_t *row = &c->px[y * BGC_STRIDE];
        if (sWantPtr && x + sW <= wPx) { // (one piece: read where it is)
            sLastSrc = &row[x];
            goto copied;
        }
        for (int sx = 0, cx = x; sx < sW;) {
            int n = wPx - cx;
            if (n > sW - sx) n = sW - sx;
            memcpy(&out[sx], &row[cx], n * sizeof(uint16_t));
            sx += n;
            cx = 0;
        }
    }
copied:;

    uint32_t mask = 0, opaque = 0;
    const int gs = sGs, groups = (sW + (1 << gs) - 1) >> gs;
    if (any) {
        if (gs == 3) { // 8-pixel groups: one or two tile columns each
            uint64_t m = skip ? any | (any >> 1) : any;
            uint64_t f = skip ? full & (full >> 1) : full;
            uint32_t keep = groups >= 32 ? ALL_GROUPS : (1u << groups) - 1;
            mask = (uint32_t)m & keep;
            opaque = (uint32_t)f & keep;
        }
        else if (gs == 4) { // 16-pixel groups: two or three tile columns each
            uint64_t m = skip ? any | (any >> 1) | (any >> 2) : any | (any >> 1);
            uint64_t f = skip ? full & (full >> 1) & (full >> 2) : full & (full >> 1);
            uint32_t keep = groups >= 32 ? ALL_GROUPS : (1u << groups) - 1;
            mask = EvenBits(m) & keep;
            opaque = EvenBits(f) & keep;
        }
        else {
            for (int g = 0; g < groups; g++) {
                int p0 = g << gs, p1 = p0 + (1 << gs);
                if (p1 > sW) p1 = sW;
                int lo = (p0 + skip) >> 3, hi = (p1 - 1 + skip) >> 3;
                uint64_t cm = ((2ull << (hi - lo)) - 1) << lo;
                if (any & cm) mask |= 1u << g;
                if ((full & cm) == cm) opaque |= 1u << g;
            }
        }
    }
    sLastMask = mask;
    sLastFull = opaque;
    return any != 0;
}

// A background the game draws for the wide view: a 64x64-entry map in RAM,
// scrolled by gPortWideBg (not by the BG registers). PORT_WIDE_BLACK entries
// are opaque black (outside the map).
static int RenderWideBg(int bg, int line, uint16_t *out)
{
    const struct PortWideBg *wb = &gPortWideBg[bg];
    uint16_t cnt = R16(0x08 + bg * 2);
    unsigned charBase = ((cnt >> 2) & 3) * 0x4000;
    int color256 = (cnt >> 7) & 1;
    int y = (line + wb->scrollY) & 511;
    int inY = y & 7;
    const uint16_t *row = &wb->map[(y >> 3) * 64];
    int any = 0;
    uint32_t mask = 0, notFull = 0;
    int x = (wb->scrollX - sOx) & 511;
    BgCache *c = &gBgCache[bg];
    if (c->valid && c->wideMap == wb->map && c->charBase == charBase && c->color256 == color256)
        return RenderCachedLine(c, y, x, out);

    for (int sx = 0; sx < sW;) {
        uint16_t e = row[x >> 3];
        int skip = x & 7;
        int n = 8 - skip;
        uint16_t px[8];
        int got;
        if (n > sW - sx) n = sW - sx;
        if (PMD_WIDE_HACKS && e == PORT_WIDE_BLACK) {
            for (int i = 0; i < n; i++) out[sx + i] = 0;
            any = 1;
            mask |= Groups(sx, n);
        }
        else if (n == 8) {
            if ((got = DecodeTileRow(e, charBase, inY, color256, &out[sx])) != 0) {
                any = 1;
                mask |= Groups(sx, 8);
            }
            if (got != 2)
                notFull |= Groups(sx, 8);
        }
        else if (notFull |= Groups(sx, n), DecodeTileRow(e, charBase, inY, color256, px)) {
            for (int i = 0; i < n; i++) {
                out[sx + i] = px[skip + i];
                any |= !(px[skip + i] & TRANSPARENT);
            }
            mask |= Groups(sx, n);
        }
        else {
            for (int i = 0; i < n; i++) out[sx + i] = TRANSPARENT;
        }
        sx += n;
        x = (x + n) & 511;
    }
    sLastMask = mask;
    sLastFull = mask & ~notFull;
    return any;
}

// The text system puts this tile (a black line on its left) down the GBA
// screen's left edge, in column 0 of BG0. The wide view shows what is left of
// that edge, where the line would stand out: it is left out there.
#define EDGE_TILE 0xF279

static int RenderTextBg(int bg, int line, uint16_t *out);

// Wide view, gPortTileBg: the background's GBA-sized picture repeated, with
// one copy in the middle of the screen (full-screen move effects).
// A tiled background's line found clear from its cache's row (RenderTiledBg):
// the cache and row (Ppu_ListLine: whether the next line is clear too)
static BgCache *sTiledClearC;
static int sTiledClearY;

static int RenderTiledBg(int bg, int line, uint16_t *out)
{
    static uint16_t gbaLine[GBA_W];
    int gy = ((line - TILE_OY) % GBA_H + GBA_H) % GBA_H;
    int any, list = sListMode;
    // (its cache's row clear all along, and decoded: nothing to draw, without drawing the line)
    BgCache *c = &gBgCache[bg];
    uint16_t cnt = R16(0x08 + bg * 2);
    if (c->valid && !c->wideMap && !c->edge && c->charBase == ((cnt >> 2) & 3) * 0x4000u
        && c->screenBase == ((cnt >> 8) & 0x1F) * 0x800u && c->color256 == ((cnt >> 7) & 1) && c->size == ((cnt >> 14) & 3)
        && !(cnt & 0x40) && !((c->todo[gy >> 3][0] | c->any[gy][0]) & ((1u << (GBA_W / 8)) - 1))) { // (unscrolled: columns 0-29)
        sTiledClearC = c;
        sTiledClearY = gy;
        sLastMask = 0; sLastFull = 0;
        return 0;
    }

    sWide = 0; sW = GBA_W; sOx = 0; sListMode = 0; // (pixels: repeated below)
    any = RenderTextBg(bg, gy, gbaLine);
    sWide = 1; sW = sViewW; sOx = sViewOx; sListMode = list;
    sLastMask = ALL_GROUPS; sLastFull = 0;
    if (!any)
        return 0; // nothing to show: compositing skips the layer
    int gx = ((-sOx) % GBA_W + GBA_W) % GBA_W;
    for (int sx = 0; sx < sW; sx++) {
        out[sx] = gbaLine[gx];
        if (++gx == GBA_W)
            gx = 0;
    }
    sLastMask = ALL_GROUPS; sLastFull = 0;
    return any;
}

// Wide view, gPortHudLines set: BG0's top row (the dungeon's floor, level
// and HP; `line` is the row's own, 0-7), gPortHudLeft further left than the
// GBA screen's, its HP bar (8 pixels per tile from column 18, shown while
// the row holds it) longer: gPortHudBar's.
static int RenderHud(int line, uint16_t *out, uint16_t cnt)
{
    int ox = sOx - gPortHudLeft;
    int saveOx = sOx, list = sListMode;
    sOx = ox;
    sW = ox + GBA_W;
    sListMode = 0; // (pixels: changed below)
    int any = RenderTextBgVram(0, line, out, cnt);
    sListMode = list;
    sOx = saveOx;
    sW = sViewW;
    for (int x = 0; x < ox; x++) out[x] = TRANSPARENT;
    for (int x = ox + GBA_W; x < sW; x++) out[x] = TRANSPARENT;

    int hofs = R16(0x10) & 0x1FF, vofs = R16(0x12) & 0x1FF;
    unsigned screenBase = ((cnt >> 8) & 0x1F) * 0x800;
    uint16_t e = *(const uint16_t *)&gPortVram[screenBase + (((vofs >> 3) & 31) * 32 + ((18 + (hofs >> 3)) & 31)) * 2];
    if (e == 0xF2CC) { // the bar is shown
        int x0 = ox + 18 * 8;
        for (int i = 0; i < PORT_HUD_BAR_MAX && x0 + i < sW; i++) {
            uint32_t row = gPortHudBar[(i >> 3) * 8 + line];
            unsigned n = (row >> ((i & 7) * 4)) & 0xF;
            out[x0 + i] = n ? Pal(0xF0 + n) : TRANSPARENT;
            any |= n != 0;
        }
    }
    sLastMask = ALL_GROUPS; sLastFull = 0;
    return any;
}

// Returns nonzero if the line has any opaque pixel.
static int RenderTextBg(int bg, int line, uint16_t *out)
{
    uint16_t cnt = R16(0x08 + bg * 2);
    sLastMask = ALL_GROUPS; sLastFull = 0;
    if (sWide && gPortWideBg[bg].map)
        return RenderWideBg(bg, line, out); // (sets sLastMask)
    if (sWide && gPortTileBg[bg] && R16(0x10 + bg * 4) == 0 && R16(0x12 + bg * 4) == 0) {
        sWantPtr = 0; // (these change the line after: in sBg)
        return RenderTiledBg(bg, line, out);
    }
    if (PMD_WIDE_HACKS && sWide && bg < 2) {
        sWantPtr = 0;
        // BG0/BG1 hold the text windows: in the wide view they reach the
        // screen's bottom (the game moves them down, text_1.c), but stay
        // within the GBA screen's width; what the maps hold to the sides is
        // left over, so not drawn. Column 0 of BG1 is always the text
        // system's fill tile, which in dungeons is the darkness (blended over
        // the floor): to the sides BG1 is that tile, so the darkness reaches
        // the edges.
        if (bg == 0 && gPortHudLines && line < 8 + gPortHudLines) {
            // the top row, gPortHudLines lower
            if (line < gPortHudLines) {
                for (int x = 0; x < sW; x++) out[x] = TRANSPARENT;
                sLastMask = 0; sLastFull = 0;
                return 0;
            }
            return RenderHud(line - gPortHudLines, out, cnt);
        }
        sW = sOx + GBA_W;
        int any = RenderTextBgVram(bg, line, out, cnt);
        sW = sViewW;
        uint32_t centerMask = sLastMask, centerFull = sLastFull;
        if (sDesc.have)
            sListXa = sOx; // (the sides: none, or the pattern below)
        if (bg == 0 && sListMode && sDesc.have)
            return any; // (described: nothing to the sides)
        if (bg == 1 && sListMode && sDesc.have && sDesc.c->tilesH == 32) {
            // described: the fill tile (in the cache's first 32 columns, on
            // this row: decoded, and coloured, as the middle's columns were)
            int hofs = R16(0x14) & 0x1FF;
            BgCache *c = sDesc.c;
            int cx = (hofs >> 3) & 31;
            if ((c->any[sDesc.y][0] >> cx) & 1) {
                sListSide = 1;
                sListSideX = cx * 8;
                sListSidePhase = hofs - sOx;
            }
            return any | 1;
        }
        if (bg == 0) {
            for (int x = 0; x < sOx; x++) out[x] = TRANSPARENT;
            for (int x = sOx + GBA_W; x < sW; x++) out[x] = TRANSPARENT;
            // the sides are not opaque, whatever the map held there
            sLastFull &= ~(Groups(0, sOx) | Groups(sOx + GBA_W, sW - sOx - GBA_W));
            return any;
        }
        int hofs = R16(0x14) & 0x1FF, vofs = R16(0x16) & 0x1FF;
        int gy = line + vofs;
        unsigned screenBase = ((cnt >> 8) & 0x1F) * 0x800;
        unsigned mapOff = screenBase + ((gy >> 3) & 31) * 64 + ((hofs >> 3) & 31) * 2;
        uint16_t e = *(const uint16_t *)&gPortVram[mapOff];
        uint16_t px[8];
        int fill = DecodeTileRow(e, ((cnt >> 2) & 3) * 0x4000, gy & 7, (cnt >> 7) & 1, px);
        uint16_t pat[8]; // (screen x & 7 -> the tile's pixel there)
        for (int i = 0; i < 8; i++) pat[i] = px[(i - sOx + hofs) & 7];
        for (int x = 0; x < sOx; x++) out[x] = pat[x & 7];
        for (int x = sOx + GBA_W; x < sW; x++) out[x] = pat[x & 7];
        if (sDesc.have && fill) { // (described: the sides as pixels)
            sListStrip[0][0] = 0; sListStrip[0][1] = sOx;
            sListStrip[1][0] = sOx + GBA_W; sListStrip[1][1] = sW;
            sListStripN = 2;
        }
        // The groups: the middle's as drawn (those wholly to the sides: the
        // side tile's), those taking in the sides opaque only if it is.
        uint32_t sides = Groups(0, sOx) | Groups(sOx + GBA_W, sW - sOx - GBA_W);
        uint32_t middle = Groups(sOx, GBA_W);
        sLastMask = fill ? (centerMask | sides) : centerMask;
        sLastFull = (centerFull & ~sides) | (fill == 2 ? (sides & ~middle) | (centerFull & sides & middle) : 0);
        return any | fill;
    }
    return RenderTextBgVram(bg, line, out, cnt);
}

static int RenderTextBgVram(int bg, int line, uint16_t *out, uint16_t cnt)
{
    if (cnt & 0x40) {
        gPpuStat[PPU_ST_BG_MOSAIC]++; // (sa3-3ds: the profile)
        RenderTextBgMosaic(bg, line, out);
        sLastMask = ALL_GROUPS; sLastFull = 0;
        return 1;
    }
    unsigned charBase = ((cnt >> 2) & 3) * 0x4000;
    unsigned screenBase = ((cnt >> 8) & 0x1F) * 0x800;
    int color256 = (cnt >> 7) & 1;
    int size = (cnt >> 14) & 3;
    int widthPx = (size & 1) ? 512 : 256;
    int heightPx = (size & 2) ? 512 : 256;
    int hofs = R16(0x10 + bg * 4) & 0x1FF;
    int vofs = R16(0x12 + bg * 4) & 0x1FF;
    int y = (line + vofs) & (heightPx - 1);
    BgCache *c = &gBgCache[bg];
    if (c->valid && !c->wideMap && c->charBase == charBase && c->screenBase == screenBase
        && c->color256 == color256 && c->size == size && c->edge == (PMD_WIDE_HACKS && sWide)) {
        gPpuStat[PPU_ST_BG_CACHED]++;
        return RenderCachedLine(c, y, (hofs - sOx) & (widthPx - 1), out);
    }
    gPpuStat[PPU_ST_BG_DIRECT]++;
    int inY = y & 7;
    unsigned rowBlock = (y >= 256) ? ((widthPx == 512) ? 2 : 1) : 0;
    unsigned rowOff = screenBase + rowBlock * 0x800 + ((y >> 3) & 31) * 64;
    int any = 0;
    uint32_t mask = 0, notFull = 0;

    int sx = 0;
    int x = (hofs - sOx) & (widthPx - 1);
    while (sx < sW) {
        unsigned mapOff = rowOff + ((x >= 256) ? 0x800 : 0) + ((x >> 3) & 31) * 2;
        int skip = x & 7;
        int n = 8 - skip;
        if (n > sW - sx) n = sW - sx;
        if (mapOff + 1 >= 0x10000) {
            for (int i = 0; i < n; i++) out[sx + i] = TRANSPARENT;
            notFull |= Groups(sx, n);
        }
        else {
            uint16_t e = *(const uint16_t *)&gPortVram[mapOff]; // map entries are 2-byte aligned
            if (PMD_WIDE_HACKS && sWide && e == EDGE_TILE)
                e = 0; // see EDGE_TILE
            if (n == 8) {
                int got = DecodeTileRow(e, charBase, inY, color256, &out[sx]);
                if (got) {
                    any = 1;
                    mask |= Groups(sx, 8);
                }
                if (got != 2)
                    notFull |= Groups(sx, 8);
            }
            else {
                uint16_t px[8];
                notFull |= Groups(sx, n);
                if (DecodeTileRow(e, charBase, inY, color256, px)) {
                    for (int i = 0; i < n; i++) {
                        out[sx + i] = px[skip + i];
                        any |= !(px[skip + i] & TRANSPARENT);
                    }
                    mask |= Groups(sx, n);
                }
                else {
                    for (int i = 0; i < n; i++) out[sx + i] = TRANSPARENT;
                }
            }
        }
        sx += n;
        x = (x + n) & (widthPx - 1);
    }
    sLastMask = mask;
    sLastFull = mask & ~notFull;
    return any;
}

// --- Affine backgrounds and mode 3 (rare: per-pixel) -----------------------

static void RenderAffineBg(int bg, uint16_t *out)
{
    gPpuStat[PPU_ST_BG_AFFINE]++; // (sa3-3ds: the profile)
    int i = bg - 2;
    uint16_t cnt = R16(0x08 + bg * 2);
    unsigned charBase = ((cnt >> 2) & 3) * 0x4000;
    unsigned screenBase = ((cnt >> 8) & 0x1F) * 0x800;
    int sizePx = 128 << ((cnt >> 14) & 3);
    int wrap = (cnt >> 13) & 1;
    int16_t pa = (int16_t)R16(0x20 + i * 0x10);
    int16_t pc = (int16_t)R16(0x24 + i * 0x10);
    int32_t fx = sAffX[i] - sOx * pa, fy = sAffY[i] - sOx * pc;
    int mosaicH = (cnt & 0x40) ? (R16(0x4C) & 0xF) + 1 : 1;

    for (int sx = 0; sx < sW; sx++, fx += pa, fy += pc) {
        int32_t sampleX = fx, sampleY = fy;
        if (mosaicH > 1) {
            int back = sx % mosaicH;
            sampleX -= pa * back;
            sampleY -= pc * back;
        }
        int x = sampleX >> 8, y = sampleY >> 8;
        if (wrap) { x &= sizePx - 1; y &= sizePx - 1; }
        else if (x < 0 || y < 0 || x >= sizePx || y >= sizePx) { out[sx] = TRANSPARENT; continue; }
        unsigned mapOff = screenBase + (y >> 3) * (sizePx >> 3) + (x >> 3);
        unsigned tile = mapOff < 0x10000 ? gPortVram[mapOff] : 0;
        unsigned a = charBase + tile * 64 + (y & 7) * 8 + (x & 7);
        unsigned idx = a < 0x10000 ? gPortVram[a] : 0;
        out[sx] = idx ? (PAL16[idx] & 0x7FFF) : TRANSPARENT; // (sa3-3ds: as Pal(idx), a halfword read)
    }
}

static void RenderMode3(int line, uint16_t *out)
{
    for (int x = 0; x < sW; x++) {
        int gx = x - sOx;
        if (gx < 0 || gx >= GBA_W || line < 0 || line >= GBA_H) { out[x] = TRANSPARENT; continue; }
        unsigned a = (line * GBA_W + gx) * 2;
        out[x] = (uint16_t)((gPortVram[a] | (gPortVram[a + 1] << 8)) & 0x7FFF);
    }
}

// --- Objects ---------------------------------------------------------------

static const uint8_t sObjW[3][4] = { { 8, 16, 32, 64 }, { 16, 32, 32, 64 }, { 8, 8, 16, 32 } };
static const uint8_t sObjH[3][4] = { { 8, 16, 32, 64 }, { 8, 8, 16, 32 }, { 16, 32, 32, 64 } };

static inline unsigned ObjTexel(unsigned tile, int tx, int ty, int color256)
{
    if (color256) {
        unsigned a = 0x10000 + ((tile & 0x3FF) * 32) + (ty & 7) * 8 + (tx & 7);
        return a < 0x18000 ? gPortVram[a] : 0;
    }
    unsigned a = 0x10000 + ((tile & 0x3FF) * 32) + (ty & 7) * 4 + ((tx & 7) >> 1);
    unsigned idx = a < 0x18000 ? gPortVram[a] : 0;
    return (tx & 1) ? (idx >> 4) : (idx & 0xF);
}

// A sprite tile's row ty (0-7): its 8 colour numbers (as ObjTexel's)
static inline void ObjTileRow(unsigned tile, int ty, int color256, uint8_t *out)
{
    unsigned a = 0x10000 + ((tile & 0x3FF) * 32) + (ty & 7) * (color256 ? 8 : 4);
    if (color256) {
        for (int i = 0; i < 8; i++)
            out[i] = a + i < 0x18000 ? gPortVram[a + i] : 0;
        return;
    }
    const uint8_t *v = &gPortVram[a]; // (a 4-colour tile's row: never past 0x18000)
    for (int i = 0; i < 4; i++) {
        out[2 * i] = v[i] & 0xF;
        out[2 * i + 1] = v[i] >> 4;
    }
}

static inline void ObjPlot(int sx, unsigned idx, int mode, int prio, int color256, unsigned palBank)
{
    if (sx < sObjMinX) sObjMinX = sx;
    if (sx > sObjMaxX) sObjMaxX = sx;
    if (mode == 2) { // object window: shape only
        sObj.win[sx] = 1;
        sObjWinAny = 1;
        return;
    }
    if (prio < sObj.prio[sx]) {
        sObj.color[sx] = PAL16[256 + (color256 ? idx : palBank * 16 + idx)] & 0x7FFF;
        sObj.prio[sx] = (uint8_t)prio;
        sObj.semi[sx] = (mode == 1);
        sObjAny = 1;
        sObjPrioMask |= 1u << prio;
        if (mode == 1) sObjSemiAny = 1;
    }
}

static void RenderObjects(int line, uint16_t dispcnt)
{
    int oneD = (dispcnt >> 6) & 1;
    int bitmapMode = (dispcnt & 7) >= 3;
    uint16_t mosaic = R16(0x4C);
    int mosH = ((mosaic >> 8) & 0xF) + 1, mosV = ((mosaic >> 12) & 0xF) + 1;

    if (sObjDirtyMax >= sObjDirtyMin) {
        int n = sObjDirtyMax - sObjDirtyMin + 1;
        memset(&sObj.color[sObjDirtyMin], 0x80, n * sizeof(uint16_t)); // 0x8080: TRANSPARENT bit set
        memset(&sObj.prio[sObjDirtyMin], 4, n);
        memset(&sObj.semi[sObjDirtyMin], 0, n);
        memset(&sObj.win[sObjDirtyMin], 0, n);
    }
    sObjAny = sObjSemiAny = sObjWinAny = 0;
    sObjMinX = sW;
    sObjMaxX = -1;
    sObjPrioMask = 0;
    if (!(dispcnt & 0x1000))
        return;

    for (int k = 0; k < sObjCount; k++) {
        const uint8_t *o = &gPortOam[sObjList[k] * 8];
        uint16_t a0 = (uint16_t)(o[0] | (o[1] << 8));
        int affine = (a0 >> 8) & 1;
        if (!affine && (a0 & 0x200))
            continue; // disabled
        int shape = (a0 >> 14) & 3;
        if (shape == 3)
            continue;
        uint16_t a1 = (uint16_t)(o[2] | (o[3] << 8));
        int size = (a1 >> 14) & 3;
        int w = sObjW[shape][size], h = sObjH[shape][size];
        int boundW = w, boundH = h;
        if (affine && (a0 & 0x200)) { boundW *= 2; boundH *= 2; }

        int y = a0 & 0xFF;
        int wholeY = gPortOamY[sObjList[k]];
        if (sWide && (wholeY & 0xFF) == y)
            y = wholeY; // the game's y, whole (port_view.h)
        else if (y + boundH > 256) y -= 256;
        if (line < y || line >= y + boundH)
            continue;
        if (sBarH && (!gPortOamHud[sObjList[k]] || ((y + boundH > 0) && (y < sBarH))))
            continue;
        gPpuStat[PPU_ST_OBJ_ROWS]++; // (sa3-3ds: the profile)
        gPpuStat[PPU_ST_OBJ_PIXELS] += (uint32_t)boundW;
        if (affine)
            gPpuStat[PPU_ST_OBJ_AFFINE_ROWS]++;
        int ly = line;
        int objMosaic = (a0 >> 12) & 1;
        if (objMosaic) ly -= ((ly % mosV) + mosV) % mosV;
        int row = ly - y;
        if (row < 0)
            continue;

        int mode = (a0 >> 10) & 3;
        if (mode == 3 || (sObjWinOnly && mode != 2))
            continue;
        uint16_t a2 = (uint16_t)(o[4] | (o[5] << 8));
        int color256 = (a0 >> 13) & 1;
        unsigned tileNum = a2 & 0x3FF;
        if (bitmapMode && tileNum < 512)
            continue;
        int x = a1 & 0x1FF;
        if (x >= sObjXWrap) x -= 512;
        x += sOx;
        if (x >= sW || x + boundW <= 0)
            continue;
        int prio = (a2 >> 10) & 3;
        unsigned palBank = (a2 >> 12) & 0xF;
        unsigned rowStride = oneD ? (unsigned)(w >> 3) * (color256 ? 2 : 1) : 32;
        unsigned tileStep = color256 ? 2 : 1;

        if (affine) {
            unsigned p = ((a1 >> 9) & 0x1F) * 32;
            int16_t pa = (int16_t)(gPortOam[p + 6] | (gPortOam[p + 7] << 8));
            int16_t pb = (int16_t)(gPortOam[p + 14] | (gPortOam[p + 15] << 8));
            int16_t pc = (int16_t)(gPortOam[p + 22] | (gPortOam[p + 23] << 8));
            int16_t pd = (int16_t)(gPortOam[p + 30] | (gPortOam[p + 31] << 8));
            if (!objMosaic) {
                // sa3-3ds: the same sums stepped by pa and pc along the row
                // rather than multiplied out at each pixel (the same pixels)
                int bx0 = x < 0 ? -x : 0;
                int bx1 = (x + boundW > sW) ? sW - x : boundW;
                int cy = row - boundH / 2;
                int fx = pa * (bx0 - boundW / 2) + pb * cy;
                int fy = pc * (bx0 - boundW / 2) + pd * cy;
                for (int bx = bx0; bx < bx1; bx++, fx += pa, fy += pc) {
                    int tx = (fx >> 8) + w / 2;
                    int ty = (fy >> 8) + h / 2;
                    if ((unsigned)tx >= (unsigned)w || (unsigned)ty >= (unsigned)h)
                        continue;
                    unsigned tile = tileNum + (ty >> 3) * rowStride + (tx >> 3) * tileStep;
                    unsigned idx = ObjTexel(tile, tx, ty, color256);
                    if (idx)
                        ObjPlot(x + bx, idx, mode, prio, color256, palBank);
                }
                continue;
            }
            for (int bx = 0; bx < boundW; bx++) {
                int sx = x + bx;
                if (sx < 0 || sx >= sW)
                    continue;
                int col = bx;
                if (objMosaic) col -= ((sx - sOx) % mosH + mosH) % mosH;
                int cx = col - boundW / 2, cy = row - boundH / 2;
                int tx = ((pa * cx + pb * cy) >> 8) + w / 2;
                int ty = ((pc * cx + pd * cy) >> 8) + h / 2;
                if (tx < 0 || ty < 0 || tx >= w || ty >= h)
                    continue;
                unsigned tile = tileNum + (ty >> 3) * rowStride + (tx >> 3) * tileStep;
                unsigned idx = ObjTexel(tile, tx, ty, color256);
                if (idx)
                    ObjPlot(sx, idx, mode, prio, color256, palBank);
            }
            continue;
        }

        int hflip = (a1 >> 12) & 1;
        int vflip = (a1 >> 13) & 1;
        int ty = vflip ? h - 1 - row : row;
        unsigned rowTile = tileNum + (ty >> 3) * rowStride;
        int bx0 = x < 0 ? -x : 0;
        int bx1 = (x + boundW > sW) ? sW - x : boundW;
        if (objMosaic) {
            for (int bx = bx0; bx < bx1; bx++) {
                int sx = x + bx;
                int col = bx - (((sx - sOx) % mosH + mosH) % mosH);
                int tx = hflip ? w - 1 - col : col;
                if (tx < 0 || tx >= w) continue;
                unsigned idx = ObjTexel(rowTile + (tx >> 3) * tileStep, tx, ty, color256);
                if (idx)
                    ObjPlot(sx, idx, mode, prio, color256, palBank);
            }
            continue;
        }
        // sa3-3ds: a tile's row (8 pixels) read at once, and skipped
        // when it is all transparent; the pixels plotted as ObjPlot does
        // (the same pixels).
        const uint16_t *pal = PAL16 + 256 + (color256 ? 0 : palBank * 16);
        const int tyIn = ty & 7;
        const int semi = (mode == 1);
        int minX = sObjMinX, maxX = sObjMaxX, wrote = 0;
        for (int bx = bx0; bx < bx1;) {
            int tx = hflip ? w - 1 - bx : bx;
            int n = hflip ? (tx & 7) + 1 : 8 - (tx & 7); // this tile's pixels from here on, in screen order
            if (n > bx1 - bx)
                n = bx1 - bx;
            unsigned tile = (rowTile + (tx >> 3) * tileStep) & 0x3FF;
            uint32_t lo, hi = 0;
            if (color256) {
                unsigned a = 0x10000 + tile * 32 + tyIn * 8;
                lo = a < 0x18000 ? *(const uint32_t *)&gPortVram[a] : 0;
                hi = a < 0x18000 ? *(const uint32_t *)&gPortVram[a + 4] : 0;
            } else {
                unsigned a = 0x10000 + tile * 32 + tyIn * 4;
                lo = a < 0x18000 ? *(const uint32_t *)&gPortVram[a] : 0;
            }
            if (lo | hi) {
                int t = tx & 7;
                for (int i = 0; i < n; i++, t += hflip ? -1 : 1) {
                    unsigned idx = color256 ? (((t < 4 ? lo : hi) >> ((t & 3) * 8)) & 0xFF) : ((lo >> (t * 4)) & 0xF);
                    if (!idx)
                        continue;
                    int sx = x + bx + i;
                    if (sx < minX) minX = sx;
                    if (sx > maxX) maxX = sx;
                    if (mode == 2) {
                        sObj.win[sx] = 1;
                        sObjWinAny = 1;
                    } else if (prio < sObj.prio[sx]) {
                        sObj.color[sx] = pal[idx] & 0x7FFF;
                        sObj.prio[sx] = (uint8_t)prio;
                        sObj.semi[sx] = (uint8_t)semi;
                        wrote = 1;
                    }
                }
            }
            bx += n;
        }
        sObjMinX = minX;
        sObjMaxX = maxX;
        if (wrote) {
            sObjAny = 1;
            sObjPrioMask |= 1u << prio;
            if (semi)
                sObjSemiAny = 1;
        }
    }
}

// --- Compositing -----------------------------------------------------------

// The three channels at once: red in bits 0-9, blue 10-20 and green 21-31 of
// a word leave each channel's sum (at most 31 * 16 * 2) room to not carry
// into the next; channels past 31 are clamped as the hardware does.
static inline uint32_t Spread(uint16_t c) { return (c & 0x7C1Fu) | ((uint32_t)(c & 0x3E0u) << 16); }

static inline uint16_t Blend(uint16_t a, uint16_t b, int eva, int evb)
{
    uint32_t x = (Spread(a) * (uint32_t)eva + Spread(b) * (uint32_t)evb) >> 4;
    uint32_t over = x & ((1u << 5) | (1u << 15) | (1u << 26)); // channel >= 32
    x |= over - (over >> 5);                                    // then 31
    return (uint16_t)((x & 0x7C1Fu) | ((x >> 16) & 0x3E0u));
}

// ... with eva + evb <= 16, where no channel can pass 31: no clamping
static inline uint16_t BlendNoClamp(uint32_t aTimesEva, uint16_t b, int evb)
{
    uint32_t x = (aTimesEva + Spread(b) * (uint32_t)evb) >> 4;
    return (uint16_t)((x & 0x7C1Fu) | ((x >> 16) & 0x3E0u));
}

// n copies of v from p
static inline void Fill16(uint16_t *p, uint16_t v, int n)
{
    if (n > 0 && ((uintptr_t)p & 2)) { *p++ = v; n--; }
    uint32_t v2 = v | ((uint32_t)v << 16);
    uint32_t *q = (uint32_t *)p;
    for (; n >= 2; n -= 2) *q++ = v2;
    if (n) *(uint16_t *)q = v;
}

static inline uint16_t Brighten(uint16_t c, int evy)
{
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    r += ((31 - r) * evy) >> 4;
    g += ((31 - g) * evy) >> 4;
    b += ((31 - b) * evy) >> 4;
    return (uint16_t)(r | (g << 5) | (b << 10));
}

static inline uint16_t Darken(uint16_t c, int evy)
{
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    r -= (r * evy) >> 4;
    g -= (g * evy) >> 4;
    b -= (b * evy) >> 4;
    return (uint16_t)(r | (g << 5) | (b << 10));
}

// Wide view: window edges in GBA coordinates to screen coordinates. Edges at
// the GBA screen's edges move to the wide screen's edges.
static void WideWindowX(int *lo, int *hi)
{
    if (*lo == 1 && *hi == 0) { *lo = 0; *hi = sW; return; } // "x >= 1 or x < 0": whole line
    *lo = (*lo == 0) ? 0 : (*lo >= GBA_W) ? sW : *lo + sOx;
    *hi = (*hi == 0) ? 0 : (*hi >= GBA_W) ? sW : *hi + sOx;
}

static int InWindowRange(int v, int lo, int hi, int limit)
{
    if (hi > limit || lo > hi) {
        // Hardware treats out-of-range or inverted bounds as a wrapped window.
        if (hi > limit && lo <= hi) hi = limit;
        else return v >= lo || v < hi;
    }
    return v >= lo && v < hi;
}

// Fills [lo, hi) of a window span (screen x), with the hardware's
// wrap-around rules (same as InWindowRange, but for a whole line at once).
static void FillSpanScreen(uint8_t *wm, int lo, int hi, uint8_t value)
{
    if (hi > sW || lo > hi) {
        if (hi > sW && lo <= hi) hi = sW;
        else { // wrapped: x >= lo or x < hi
            if (hi > 0) memset(wm, value, hi > sW ? sW : hi);
            if (lo < sW) memset(wm + (lo < 0 ? 0 : lo), value, sW - (lo < 0 ? 0 : lo));
            return;
        }
    }
    for (int x = lo; x < hi; x++) wm[x] = value;
}

// ... in GBA x (the window registers)
static void FillSpan(uint8_t *wm, int lo, int hi, uint8_t value)
{
    if (sWide)
        WideWindowX(&lo, &hi);
    FillSpanScreen(wm, lo, hi, value);
}

// Lines a window can reach: 160, or the wide view's height. A window that
// reaches the GBA screen's bottom reaches the wide screen's bottom.
// (sa3-3ds: the game's wide view uses the screen's lines; only a bottom at
// the GBA screen's, which some code still writes as 160, is stretched)
static inline int WinBottom(int hi)
{
    if (PMD_WIDE_HACKS)
        return (sWide && hi >= GBA_H) ? sViewH : hi;
    // (sa3-3ds: the game's own height too: the letterboxed view's 164)
    return (sWide && (hi == GBA_H || (gPortGameH && hi == gPortGameH))) ? sViewH : hi;
}

// Whether a window's lines (WINxV: v) take in the line. sa3-3ds: in the
// framed view, in the screen's lines: a window from the GBA screen's top
// (bottom) reaches the wide screen's top (bottom).
static int WinLine(int line, uint16_t v)
{
    int lo = v >> 8, hi = v & 0xFF;
    if (!sOy)
        return InWindowRange(line, lo, WinBottom(hi), sVLimit);
    lo = (lo == 0) ? 0 : (lo >= GBA_H) ? sViewH : lo + sOy;
    hi = (hi == 0) ? 0 : (hi >= GBA_H) ? sViewH : hi + sOy;
    return InWindowRange(line + sOy, lo, hi, sViewH);
}

// The window mask of a line: per pixel (wm), bits 0-3 BG0-3, bit 4 OBJ,
// bit 5 colour effects. Returns the bits set everywhere on the line (the AND
// of every value the mask can hold), for which the per-pixel test can be
// skipped; *winout6: the outside's bits.
static unsigned WindowMask(int line, uint16_t dispcnt, uint8_t *wm, uint8_t *winout6)
{
    int win0 = (dispcnt >> 13) & 1, win1 = (dispcnt >> 14) & 1, winObj = (dispcnt >> 15) & 1;
    unsigned wmAll = 0x3F;
    *winout6 = 0x3F;
    if (!(win0 | win1 | winObj)) {
        memset(wm, 0x3F, W);
    }
    else {
        uint16_t winin = R16(0x48), winout = R16(0x4A);
        wmAll = winout & 0x3F;
        *winout6 = winout & 0x3F;
        if (winObj && sObjWinAny) wmAll &= (winout >> 8) & 0x3F;
        if (win1) wmAll &= (winin >> 8) & 0x3F;
        if (win0) wmAll &= winin & 0x3F;
        memset(wm, winout & 0x3F, W);
        if (winObj && sObjWinAny) {
            uint8_t v = (winout >> 8) & 0x3F;
            for (int x = sObjMinX; x <= sObjMaxX; x++)
                if (sObj.win[x]) wm[x] = v;
        }
        if (win1) {
            uint16_t h = R16(0x42), v = R16(0x46);
            if (WinLine(line, v)) {
                const struct PortWinX *e = &gPortWin1X[line < 0 ? 0 : line];
                if (sWide && !sOy && e->valid && e->reg == h)
                    FillSpanScreen(wm, e->lo, e->hi, (winin >> 8) & 0x3F);
                else
                    FillSpan(wm, h >> 8, h & 0xFF, (winin >> 8) & 0x3F);
            }
        }
        if (win0) { // window 0 has priority over window 1
            uint16_t h = R16(0x40), v = R16(0x44);
            if (WinLine(line, v)) {
                const struct PortWinX *e = &gPortWin0X[line < 0 ? 0 : line];
                if (sWide && !sOy && e->valid && e->reg == h)
                    FillSpanScreen(wm, e->lo, e->hi, winin & 0x3F);
                else
                    FillSpan(wm, h >> 8, h & 0xFF, winin & 0x3F);
            }
        }
    }

    return wmAll;
}

// sa3-3ds: a layer's opaque pixels over the line, x to x1: four at a time
// (all opaque: copied whole; all clear: skipped; else one by one)
static inline void CopyOpaque(uint16_t *dst, const uint16_t *src, int x, int x1)
{
    for (; x + 4 <= x1; x += 4) {
        uint32_t w0, w1;
        memcpy(&w0, &src[x], 4);
        memcpy(&w1, &src[x + 2], 4);
        uint32_t any = (w0 | w1) & 0x80008000u, all = (w0 & w1) & 0x80008000u;
        if (any == 0) {
            memcpy(&dst[x], &w0, 4);
            memcpy(&dst[x + 2], &w1, 4);
            continue;
        }
        if (all == 0x80008000u && any == all)
            continue;
        if (!(w0 & 0x8000u)) dst[x] = (uint16_t)w0;
        if (!(w0 & 0x80000000u)) dst[x + 1] = (uint16_t)(w0 >> 16);
        if (!(w1 & 0x8000u)) dst[x + 2] = (uint16_t)w1;
        if (!(w1 & 0x80000000u)) dst[x + 3] = (uint16_t)(w1 >> 16);
    }
    for (; x < x1; x++)
        if (!(src[x] & TRANSPARENT))
            dst[x] = src[x];
}

// Composites one line. Layers are painted back to front through the window
// mask, tracking each pixel's top two layers; then the colour effect (alpha,
// brighten or darken) is applied in one pass. Equivalent to the reference's
// per-pixel search for the top two visible layers, without the per-pixel work.
static void Compose(int line, uint16_t *dst, const int bgOn[4], const int bgPrio[4], uint16_t dispcnt)
{
    static uint8_t wm[W] __attribute__((aligned(4))), topL[W], secL[W];
    static uint16_t secC[W];

    uint16_t bldcnt = R16(0x50);
    uint16_t bldalpha = R16(0x52);
    int eva = bldalpha & 0x1F, evb = (bldalpha >> 8) & 0x1F;
    int evy = R16(0x54) & 0x1F;
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    if (evy > 16) evy = 16;
    int effect = (bldcnt >> 6) & 3;
    // sa3-3ds: effects that change nothing, as none (the same pixels: checked
    // by tools/test/test_renderer against the reference). sa3 keeps its
    // fade effect on at strength 0 when nothing fades.
    gPpuStat[PPU_ST_LINES]++;
    if (effect)
        gPpuStat[PPU_ST_EFFECT1 + effect - 1]++;
    if ((effect == 2 || effect == 3) && evy == 0) {
        effect = 0;
        gPpuStat[PPU_ST_EFFECT_NONE]++;
    }
    else if (effect == 1 && eva == 16 && evb == 0) {
        effect = 0;
        gPpuStat[PPU_ST_EFFECT_NONE]++;
    }

    uint8_t winout6;
    unsigned wmAll = WindowMask(line, dispcnt, wm, &winout6);
    if (wmAll != 0x3F)
        gPpuStat[PPU_ST_WINDOWS]++;
    if (sObjSemiAny)
        gPpuStat[PPU_ST_SEMI]++;

    // Per group, the window bits set in all its pixels / in some (groups
    // wholly inside or outside a window skip the per-pixel test below).
    // Mostly a group is all winout's: only the others are looked at closely.
    uint8_t gAll[32], gSome[32];
    const int groups = (sW + (1 << sGs) - 1) >> sGs;
    if (wmAll != 0x3F) {
        const int gs = sGs;
        const uint8_t out6 = winout6;
        const uint32_t rep4 = out6 * 0x01010101u;
        for (int g = 0; g < groups; g++) {
            int x0 = g << gs, x1 = x0 + (1 << gs);
            if (x1 > sW) x1 = sW;
            uint32_t a = 0xFFFFFFFFu, o = 0;
            int x = x0;
            for (; x + 4 <= x1; x += 4) { // (wm is 4-byte aligned, groups too)
                uint32_t w = *(const uint32_t *)&wm[x];
                a &= w;
                o |= w;
            }
            for (; x < x1; x++) { a &= wm[x] * 0x01010101u; o |= wm[x]; }
            if (a == rep4 && o == rep4) {
                gAll[g] = gSome[g] = out6;
                continue;
            }
            gAll[g] = (uint8_t)(a & (a >> 8) & (a >> 16) & (a >> 24));
            gSome[g] = (uint8_t)((o | (o >> 8) | (o >> 16) | (o >> 24)) & 0x3F);
        }
    }

    uint16_t backdrop = Pal(0);
    Fill16(dst, backdrop, sW);
    int needSec = (effect == 1) || sObjSemiAny;
    // sa3-3ds: which layer is on top is only looked at by the colour
    // effects below (and kept for the second layer with them): without an
    // effect or semi-transparent sprites, it isn't kept at all.
    const int needTop = effect != 0 || sObjSemiAny;
    if (needTop)
        memset(topL, L_BD, sizeof(topL));
    if (needSec) {
        memset(secL, L_BD, sizeof(secL));
        Fill16(secC, backdrop, sW);
    }

    // Back to front: within a priority, BG3..BG0, then sprites (a sprite beats
    // a background of the same priority, a lower BG index beats a higher one).
    for (int p = 3; p >= 0; p--) {
        for (int b = 3; b >= 0; b--) {
            if (!bgOn[b] || bgPrio[b] != p || !sBgAny[b])
                continue;
            const uint16_t *src = sBgSrc[b];
            uint8_t bit = (uint8_t)(1u << b);
            uint32_t inAll = ALL_GROUPS, inSome = ALL_GROUPS; // groups shown in all pixels / some
            if (!(wmAll & bit)) {
                inAll = inSome = 0;
                for (int g = 0; g < groups; g++) {
                    inAll |= (uint32_t)((gAll[g] >> b) & 1) << g;
                    inSome |= (uint32_t)((gSome[g] >> b) & 1) << g;
                }
            }
            uint32_t full = sBgFull[b] & inAll; // opaque and shown: copied whole
            uint32_t m = full;
            int x, x1;
            while (NextRun(&m, &x, &x1)) {
                int n = x1 - x;
                if (needSec) {
                    memcpy(&secC[x], &dst[x], n * sizeof(uint16_t));
                    memcpy(&secL[x], &topL[x], n);
                }
                memcpy(&dst[x], &src[x], n * sizeof(uint16_t));
                if (needTop)
                    memset(&topL[x], b, n);
            }
            uint32_t shown = sBgMask[b] & inAll & ~full; // shown: only transparency matters
            uint32_t part = sBgMask[b] & inSome & ~inAll; // shown in some pixels
            for (int pass = 0; pass < 2; pass++) {
              m = pass ? part : shown;
              while (NextRun(&m, &x, &x1)) {
                if (!pass) {
                    if (needSec) {
                        for (; x < x1; x++) {
                            if (!(src[x] & TRANSPARENT)) {
                                secC[x] = dst[x]; secL[x] = topL[x];
                                dst[x] = src[x]; topL[x] = (uint8_t)b;
                            }
                        }
                    }
                    else if (needTop) {
                        for (; x < x1; x++) {
                            if (!(src[x] & TRANSPARENT)) {
                                dst[x] = src[x]; topL[x] = (uint8_t)b;
                            }
                        }
                    }
                    else
                        CopyOpaque(dst, src, x, x1);
                }
                else if (needSec) {
                    for (; x < x1; x++) {
                        if (!(src[x] & TRANSPARENT) && (wm[x] & bit)) {
                            secC[x] = dst[x]; secL[x] = topL[x];
                            dst[x] = src[x]; topL[x] = (uint8_t)b;
                        }
                    }
                }
                else if (needTop) {
                    for (; x < x1; x++) {
                        if (!(src[x] & TRANSPARENT) && (wm[x] & bit)) {
                            dst[x] = src[x]; topL[x] = (uint8_t)b;
                        }
                    }
                }
                else {
                    for (; x < x1; x++) {
                        if (!(src[x] & TRANSPARENT) && (wm[x] & bit))
                            dst[x] = src[x];
                    }
                }
              }
            }
        }
        if (sObjAny && (sObjPrioMask & (1u << p))) {
            for (int x = sObjMinX; x <= sObjMaxX; x++) {
                if (sObj.prio[x] == p && !(sObj.color[x] & TRANSPARENT) && (wm[x] & 0x10)) {
                    if (needSec) { secC[x] = dst[x]; secL[x] = topL[x]; }
                    dst[x] = sObj.color[x];
                    if (needTop)
                        topL[x] = L_OBJ;
                }
            }
        }
    }

    // Colour effects, on the groups where the top layer can be a target.
    if (effect == 0 && !sObjSemiAny)
        return;
    uint32_t targets = ALL_GROUPS;
    if (!(bldcnt & 0x20)) { // the backdrop is not a first target
        targets = 0;
        for (int b = 0; b < 4; b++)
            if ((bldcnt >> b) & 1)
                targets |= sBgMask[b];
        if (sObjAny && ((bldcnt & 0x10) || sObjSemiAny))
            targets |= Groups(sObjMinX, sObjMaxX - sObjMinX + 1);
    }
    if (effect == 1 && !sObjSemiAny) { // alpha blending only (the usual case)
        unsigned first = bldcnt & 0x3F, second = (bldcnt >> 8) & 0x3F;
        uint32_t effAll = ALL_GROUPS, effSome = ALL_GROUPS;
        if (!(wmAll & 0x20)) {
            effAll = effSome = 0;
            for (int g = 0; g < groups; g++) {
                effAll |= (uint32_t)((gAll[g] >> 5) & 1) << g;
                effSome |= (uint32_t)((gSome[g] >> 5) & 1) << g;
            }
        }
        uint32_t m = targets & effAll; // (effects on in every pixel)
        int x0, x1;
        if (eva + evb <= 16) { // (the top colour is mostly the same one: its product kept)
            uint16_t lastTop = dst[0] ^ 0xFFFF;
            uint32_t lastProd = 0;
            while (NextRun(&m, &x0, &x1)) {
                for (int x = x0; x < x1; x++) {
                    if ((first >> topL[x]) & (second >> secL[x]) & 1) {
                        uint16_t t = dst[x];
                        if (t != lastTop) { lastTop = t; lastProd = Spread(t) * (uint32_t)eva; }
                        dst[x] = BlendNoClamp(lastProd, secC[x], evb);
                    }
                }
            }
        }
        while (NextRun(&m, &x0, &x1)) {
            for (int x = x0; x < x1; x++) {
                if ((first >> topL[x]) & (second >> secL[x]) & 1)
                    dst[x] = Blend(dst[x], secC[x], eva, evb);
            }
        }
        m = targets & effSome & ~effAll; // (in some)
        while (NextRun(&m, &x0, &x1)) {
            for (int x = x0; x < x1; x++) {
                if (((first >> topL[x]) & (second >> secL[x]) & 1) && (wm[x] & 0x20))
                    dst[x] = Blend(dst[x], secC[x], eva, evb);
            }
        }
        return;
    }
    uint32_t m = targets;
    int x0, x1;
    while (NextRun(&m, &x0, &x1)) {
      for (int x = x0; x < x1; x++) {
        int t = topL[x];
        if (needSec && t == L_OBJ && sObj.semi[x] && ((bldcnt >> (8 + secL[x])) & 1)) {
            dst[x] = Blend(dst[x], secC[x], eva, evb); // semi-transparent sprites always alpha blend
            continue;
        }
        if (!(wm[x] & 0x20) || !((bldcnt >> t) & 1))
            continue;
        if (effect == 1) {
            if ((bldcnt >> (8 + secL[x])) & 1)
                dst[x] = Blend(dst[x], secC[x], eva, evb);
        }
        else if (effect == 2) dst[x] = Brighten(dst[x], evy);
        else if (effect == 3) dst[x] = Darken(dst[x], evy);
      }
    }
}

// The mode a background (or the sprites, 4) has now
static int FramedMode(int b)
{
    if (R16(0x08 + (b < 4 ? b : 0) * 2) != gPortFramedBgCnt[b])
        return PORT_FRAME_CLIP;
    return gPortFramedBg[b];
}

// sa3-3ds: ... a text background's mode sideways on its GBA line gl
// (gPortFramedBgClipAbove: not shown past the sides on the lines before)
static int FramedHm(int b, int gl, int hm)
{
    if (gPortFramedBgClipAbove[b] && gl < gPortFramedBgClipAbove[b] && R16(0x08 + b * 2) == gPortFramedBgCnt[b])
        return PORT_FRAME_CLIP;
    return hm;
}

// ... a text background's line moved right from a column on, or its right
// edge carried on (gPortFramedBgCopy), after its modes: returns whether it
// has an opaque pixel
static int FramedCopy(int b, int any)
{
    const int16_t *c = gPortFramedBgCopy[b];
    if (!c[0] || R16(0x08 + b * 2) != gPortFramedBgCnt[b])
        return any;
    uint16_t *out = sBg[b];
    if (sBgSrc[b] != out)
        memcpy(out, sBgSrc[b], sW * sizeof(uint16_t));
    if (c[0] & PORT_FRAME_SHIFT) {
        int from = sOx + c[1];
        for (int x = sW - 1; x >= from; x--)
            out[x] = (x - c[2] >= from) ? out[x - c[2]] : TRANSPARENT;
    }
    if (c[0] & PORT_FRAME_RCLAMP)
        for (int x = sOx + GBA_W; x < sW; x++) out[x] = out[sOx + GBA_W - 1];
    any = 0;
    for (int x = 0; x < sW && !any; x++) any = !(out[x] & TRANSPARENT);
    sBgSrc[b] = out;
    sBgMask[b] = any ? ALL_GROUPS : 0;
    sBgFull[b] = 0;
    return any;
}

// sa3-3ds: the framed view, PORT_FRAME_STRETCH: the GBA line shown on game
// line `line` (screen line line + sOy of sViewH): the one whose part of the
// screen's height takes in that line's middle
static int StretchLine(int line)
{
    int y = line + sOy;
    if (y < 0) y = 0;
    if (y >= sViewH) y = sViewH - 1;
    return ((2 * y + 1) * GBA_H) / (2 * sViewH);
}

// sa3-3ds: the framed view: a text background's line (game line `line`) as
// its modes have it past the GBA screen's edges (PORT_FRAME_*: low 4 bits
// sideways, high 4 bits up and down, 0 there: as sideways). Returns whether
// it has an opaque pixel; the line is in sBg[b] (sBgSrc[b]).
static int FramedTextBg(int b, int line)
{
    int mode = FramedMode(b);
    int hm = mode & 15, vm = mode >> 4;
    int gy = line;
    uint16_t *out = sBg[b];
    if (hm == PORT_FRAME_STRETCH) {
        // (sa3-3ds: the GBA screen's 240x160 over the whole screen: each
        // screen pixel the GBA's whose part takes in its middle, as the
        // GPU's nearest texel)
        static uint16_t src[W];
        sWantPtr = 0;
        int any = RenderTextBg(b, StretchLine(line), src);
        if (any)
            for (int x = 0; x < sW; x++)
                out[x] = src[sOx + ((2 * x + 1) * GBA_W) / (2 * sW)];
        else
            for (int x = 0; x < sW; x++)
                out[x] = TRANSPARENT;
        sBgSrc[b] = out;
        sBgMask[b] = any ? ALL_GROUPS : 0;
        sBgFull[b] = 0;
        return any;
    }
    if (vm == 0)
        vm = hm;
    if (line < 0 || line >= GBA_H) {
        switch (vm) {
        case PORT_FRAME_CLIP:
            sBgSrc[b] = sBg[b];
            sBgMask[b] = sBgFull[b] = 0;
            return 0;
        case PORT_FRAME_CLAMP: gy = line < 0 ? 0 : GBA_H - 1; break;
        case PORT_FRAME_MIRROR: gy = line < 0 ? -1 - line : 2 * GBA_H - 1 - line; break;
        case PORT_FRAME_REPEAT: gy = ((line % GBA_H) + GBA_H) % GBA_H; break;
        default: break; // (PORT_FRAME_WRAP: the map's)
        }
    }
    hm = FramedHm(b, gy, hm);
    if (hm == PORT_FRAME_WRAP) {
        sLastSrc = sBg[b];
        sWantPtr = 1;
        int any = RenderTextBg(b, gy, sBg[b]);
        sWantPtr = 0;
        sBgSrc[b] = sLastSrc;
        sBgMask[b] = any ? sLastMask : 0;
        sBgFull[b] = any ? sLastFull : 0;
        return any;
    }
    sWantPtr = 0;
    int any = RenderTextBg(b, gy, out);
    int l = sOx, r = sOx + GBA_W; // (the GBA screen's columns)
    switch (hm) {
    case PORT_FRAME_CLAMP:
        for (int x = 0; x < l; x++) out[x] = out[l];
        for (int x = r; x < sW; x++) out[x] = out[r - 1];
        break;
    case PORT_FRAME_MIRROR:
        for (int x = 0; x < l; x++) out[x] = out[l + (l - 1 - x)];
        for (int x = r; x < sW; x++) out[x] = out[r - 1 - (x - r)];
        break;
    case PORT_FRAME_REPEAT:
        for (int x = 0; x < l; x++) out[x] = out[l + ((x - l) % GBA_W + GBA_W) % GBA_W];
        for (int x = r; x < sW; x++) out[x] = out[l + (x - l) % GBA_W];
        break;
    default: // PORT_FRAME_CLIP
        for (int x = 0; x < l; x++) out[x] = TRANSPARENT;
        for (int x = r; x < sW; x++) out[x] = TRANSPARENT;
        break;
    }
    any = 0;
    for (int x = 0; x < sW && !any; x++) any = !(out[x] & TRANSPARENT);
    sBgSrc[b] = out;
    sBgMask[b] = any ? ALL_GROUPS : 0;
    sBgFull[b] = 0;
    return any;
}

// ... an affine one: carried on (PORT_FRAME_WRAP) or not shown past them
static void FramedAffineClip(int b, int line)
{
    uint16_t *out = sBg[b];
    if ((FramedMode(b) & 15) == PORT_FRAME_WRAP) { // (affine: the sideways mode only)
        if (line < gPortFramedAffineSplit[b - 2]) { // (mirrored sideways)
            int l = sOx, r = sOx + GBA_W;
            for (int x = 0; x < l; x++) out[x] = out[l + (l - 1 - x)];
            for (int x = r; x < sW; x++) out[x] = out[r - 1 - (x - r)];
        } else if (b == 2 && gPortFramedBg2LinesOn) {
            // (sa3-3ds: the Special Stage's floor: its picture's see-through
            // edges, reached near the horizon only past the GBA screen's
            // sides, filled with its nearest pixel on the line)
            int l = 0, r = sW - 1;
            while (l < sW && out[l] == TRANSPARENT) l++;
            while (r > l && out[r] == TRANSPARENT) r--;
            if (l < sW) {
                for (int x = 0; x < l; x++) out[x] = out[l];
                for (int x = r + 1; x < sW; x++) out[x] = out[r];
            }
        }
        return;
    }
    if (line < 0 || line >= GBA_H) {
        for (int x = 0; x < sW; x++) out[x] = TRANSPARENT;
        return;
    }
    for (int x = 0; x < sOx; x++) out[x] = TRANSPARENT;
    for (int x = sOx + GBA_W; x < sW; x++) out[x] = TRANSPARENT;
}

// ... the sprites: not shown past them (unless PORT_FRAME_WRAP)
static void FramedObjClip(int line)
{
    if (gPortFramedBg[4] == PORT_FRAME_WRAP || !sObjAny)
        return;
    if (line < 0 || line >= GBA_H) {
        for (int x = sObjMinX; x <= sObjMaxX; x++) { sObj.color[x] = TRANSPARENT; sObj.prio[x] = 4; sObj.semi[x] = 0; sObj.win[x] = 0; }
        return;
    }
    for (int x = sObjMinX; x <= sObjMaxX; x++) {
        if (x >= sOx && x < sOx + GBA_W)
            continue;
        sObj.color[x] = TRANSPARENT; sObj.prio[x] = 4; sObj.semi[x] = 0; sObj.win[x] = 0;
    }
}

#ifndef PPU_INSTANCE_B
int gPortRenderNoObj; // (sa3-3ds: lines drawn without the sprites: ppu_frame.c's zoom; each copy its own)
#else
extern int gPortRenderNoObj;
#endif

void Ppu_RenderLine(int line, uint16_t *dst)
{
    uint16_t dispcnt = R16(0x00);
    if (gPortRenderNoObj)
        dispcnt &= ~0x1000;
    sPalTBuilt = 0;
    int mode = dispcnt & 7;

    sVLimit = sWide ? sViewH : GBA_H;

    if (dispcnt & 0x80) { // forced blank: white
        for (int x = 0; x < sW; x++) dst[x] = 0x7FFF;
        for (int i = 0; i < 2; i++) { AffineReloadIfWritten(i); AffineAdvance(i); }
        return;
    }

    for (int i = 0; i < 2; i++)
        AffineReloadIfWritten(i);

    uint64_t (*ticks)(void) = gPpuTicks; // (sa3-3ds: the profile)
    uint64_t t0 = ticks ? ticks() : 0;
    int bgOn[4] = { 0, 0, 0, 0 };
    switch (mode) {
    case 0:
        for (int b = 0; b < 4; b++)
            if (dispcnt & (0x100 << b)) {
                // (sa3-3ds: a layer the game ends at a line of the wide
                // screen, while its BGxCNT is the one that was set with)
                if (sWide && gPortBgLineEnd[b] && line >= gPortBgLineEnd[b] && R16(0x08 + b * 2) == gPortBgLineEndCnt[b])
                    continue;
                bgOn[b] = 1;
                if (sFramed) {
                    sBgAny[b] = FramedCopy(b, FramedTextBg(b, line));
                    continue;
                }
                sLastSrc = sBg[b];
                sWantPtr = 1;
                sBgAny[b] = RenderTextBg(b, line, sBg[b]);
                sWantPtr = 0;
                sBgSrc[b] = sLastSrc;
                sBgMask[b] = sBgAny[b] ? sLastMask : 0;
                sBgFull[b] = sBgAny[b] ? sLastFull : 0;
            }
        break;
    case 1:
        for (int b = 0; b < 2; b++)
            if (dispcnt & (0x100 << b)) {
                bgOn[b] = 1;
                if (sFramed) {
                    sBgAny[b] = FramedCopy(b, FramedTextBg(b, line));
                    continue;
                }
                sLastSrc = sBg[b];
                sWantPtr = 1;
                sBgAny[b] = RenderTextBg(b, line, sBg[b]);
                sWantPtr = 0;
                sBgSrc[b] = sLastSrc;
                sBgMask[b] = sBgAny[b] ? sLastMask : 0;
                sBgFull[b] = sBgAny[b] ? sLastFull : 0;
            }
        if (dispcnt & 0x400) { bgOn[2] = 1; sBgAny[2] = 1; sBgMask[2] = ALL_GROUPS; sBgFull[2] = 0; RenderAffineBg(2, sBg[2]); if (sFramed) FramedAffineClip(2, line); sBgSrc[2] = sBg[2]; }
        // (sa3-3ds: BG3 as a text background too, where the port adds one: port_view.h)
        if (gPortMode1Bg3 && !sFramed && (dispcnt & 0x800)) {
            bgOn[3] = 1;
            sLastSrc = sBg[3];
            sWantPtr = 1;
            sBgAny[3] = RenderTextBg(3, line, sBg[3]);
            sWantPtr = 0;
            sBgSrc[3] = sLastSrc;
            sBgMask[3] = sBgAny[3] ? sLastMask : 0;
            sBgFull[3] = sBgAny[3] ? sLastFull : 0;
        }
        break;
    case 2:
        if (dispcnt & 0x400) { bgOn[2] = 1; sBgAny[2] = 1; sBgMask[2] = ALL_GROUPS; sBgFull[2] = 0; RenderAffineBg(2, sBg[2]); if (sFramed) FramedAffineClip(2, line); sBgSrc[2] = sBg[2]; }
        if (dispcnt & 0x800) { bgOn[3] = 1; sBgAny[3] = 1; sBgMask[3] = ALL_GROUPS; sBgFull[3] = 0; RenderAffineBg(3, sBg[3]); if (sFramed) FramedAffineClip(3, line); sBgSrc[3] = sBg[3]; }
        break;
    case 3:
        if (dispcnt & 0x400) { bgOn[2] = 1; sBgAny[2] = 1; sBgMask[2] = ALL_GROUPS; sBgFull[2] = 0; RenderMode3(line, sBg[2]); sBgSrc[2] = sBg[2]; }
        break;
    default:
        break; // modes 4/5 are not used by pmd-red
    }

    uint64_t t1 = ticks ? ticks() : 0;
    RenderObjects(line, dispcnt);
    if (sFramed)
        FramedObjClip(line);
    sObjDirtyMin = sObjMinX;
    sObjDirtyMax = sObjMaxX;
    uint64_t t2 = ticks ? ticks() : 0;

    int bgPrio[4];
    for (int b = 0; b < 4; b++)
        bgPrio[b] = R16(0x08 + b * 2) & 3;
    Compose(line, dst, bgOn, bgPrio, dispcnt);
    if (sFramed) {
        // (nothing of the screen shown past the GBA screen's edges: black there)
        int k = 0;
        while (k < 5 && FramedMode(k) == PORT_FRAME_CLIP) k++;
        if (k == 5) {
            if (line < 0 || line >= GBA_H) {
                memset(dst, 0, sW * sizeof(uint16_t));
            } else {
                memset(dst, 0, sOx * sizeof(uint16_t));
                memset(dst + sOx + GBA_W, 0, (sW - sOx - GBA_W) * sizeof(uint16_t));
            }
        }
    }
    if (ticks) {
        uint64_t t3 = ticks();
        gPpuProf[0] += t1 - t0;
        gPpuProf[1] += t2 - t1;
        gPpuProf[2] += t3 - t2;
    }

    for (int i = 0; i < 2; i++)
        AffineAdvance(i);
}

// --- Drawing list (gpulist.h) -------------------------------------------------------

// Describes line `line` for the drawing list instead of drawing it: each
// background's line as a piece of its cache (or as pixels), cut to where the
// windows show it. Returns 0 (with gGpuList.fallback set) if the line uses
// what the list can't express; the frame is then drawn here after all.
static int sListSemi; // (the frame's sprites have semi-transparent ones: Ppu_ListObjects)
// Semi-transparent sprites that are second targets under first target
// backgrounds in front of them (Ppu_ListObjects): their quads, and those backgrounds
#define SEMI_MAX 16
static uint16_t sObjBankOf[128]; // the listed sprites' palette banks (Ppu_ListObjects)
static int16_t sObjSlotOf[128];  // (sa3-3ds: ... and slots: a blended one's copy known by what it's made of)
static int sSemiN;
static uint16_t sSemiQuad[SEMI_MAX];
static uint8_t sSemiBgs[SEMI_MAX];
static int RenderTextBg(int bg, int line, uint16_t *out);

// Whether, on this line, such a background has a pixel over one of such a
// sprite's (the background's line drawn as the renderer does, once)
static int SemiCovered(int line, int ol, uint16_t dispcnt, const int *runX, const uint8_t *runV, int runN)
{
    static uint16_t bgLine[4][W];
    unsigned drawn = 0;
    for (int i = 0; i < sSemiN; i++) {
        const GpuQuad *q = &gGpuList.quads[sSemiQuad[i]];
        if (ol < q->dy || ol >= q->dy + q->h)
            continue;
        int j = ol - q->dy;
        const uint16_t *row = gGpuObj[q->sy + ((q->flags & GQ_VFLIP) ? q->h - 1 - j : j)];
        for (int b = 0; b < 4; b++) {
            if (!((sSemiBgs[i] >> b) & 1) || !(dispcnt & (0x100 << b)))
                continue;
            if (!((drawn >> b) & 1)) {
                drawn |= 1u << b;
                sWantPtr = 0;
                if (!RenderTextBg(b, line, bgLine[b]))
                    memset(bgLine[b], 0xFF, sizeof(bgLine[b])); // (all clear: TRANSPARENT set)
                sWantPtr = 0;
            }
            int x0 = q->dx < 0 ? 0 : q->dx, x1 = q->dx + q->w > sW ? sW : q->dx + q->w;
            int r = 0;
            for (int x = x0; x < x1; x++) {
                while (r + 1 < runN && runX[r + 1] <= x) // (the windows: where the background is shown)
                    r++;
                int k = x - q->dx;
                if (!(row[q->sx + ((q->flags & GQ_HFLIP) ? q->w - 1 - k : k)] & 0x8000)
                    && !(bgLine[b][x] & TRANSPARENT) && ((runV[r] >> b) & 1))
                    return 1;
            }
        }
    }
    return 0;
}

// sa3-3ds: the lines a sprite may be on (as Ppu_ListObjects places them):
// only those need the sprites shown all along (the windows)
static uint8_t sObjOnLine[SCREEN_H_MAX + 1];
uint8_t gListObjHidden[SCREEN_H_MAX + 1]; // (the lines whose windows show no sprites: listframe.c)
static int sListOy; // (sa3-3ds: the output line of game line 0: the framed view's, the letterboxed view's)
static void ObjLinesMake(int lo, int hi)
{
    memset(sObjOnLine, 0, sizeof(sObjOnLine));
    for (int k = 0; k < sObjCount; k++) {
        int n = sObjList[k];
        const uint8_t *o = &gPortOam[n * 8];
        uint16_t a0 = (uint16_t)(o[0] | (o[1] << 8)), a1 = (uint16_t)(o[2] | (o[3] << 8));
        int shape = (a0 >> 14) & 3, size = (a1 >> 14) & 3;
        if (((a0 >> 10) & 3) == 2)
            continue; // (the object window's: not drawn)
        int h = sObjH[shape][size];
        if ((a0 & 0x100) && (a0 & 0x200))
            h *= 2;
        int y = a0 & 0xFF, wholeY = gPortOamY[n];
        if (sWide && (wholeY & 0xFF) == y)
            y = wholeY;
        else if (y + h > 256)
            y -= 256;
        for (int j = y < lo ? lo : y; j < y + h && j < hi && j + sListOy <= SCREEN_H_MAX; j++)
            sObjOnLine[j + sListOy] = 1;
    }
}

// sa3-3ds: the line's affine reference points for the list (ppu_frame.c:
// the line's, as the renderer's lines get them)
static int32_t sListAffX[2], sListAffY[2];
void Ppu_ListAffine(const int32_t x[2], const int32_t y[2])
{
    for (int i = 0; i < 2; i++) {
        sListAffX[i] = x[i];
        sListAffY[i] = y[i];
    }
}

// sa3-3ds: the framed view, the letterboxed view, for the drawing list
// (ppu_frame.c, each frame before its lines): game line 0 at output line
// oy, the game's gameH lines; bars: the letterbox's (above and below them,
// only the HUD's sprites: Ppu_ListClipView)
static int sListFirst, sListGameH = GBA_H, sListBars, sListRectOn;
#ifndef PPU_INSTANCE_B
int gPortObjAffOff; // (sa3-3ds: the rotated sprites made as pictures again: the host runner's SA3HOST_OBJAFF=0)
#else
extern int gPortObjAffOff;
#endif
static uint16_t sListAlphaReg[GPU_MAX_ALPHA]; // (BLDALPHA of the list's alphaEva/Evb entries)
static uint8_t gListLineAlpha[SCREEN_H_MAX + 1]; // (each output line's entry)
static int sListPrevGl[4];
static uint8_t sObjBar[128]; // (shown in the bars: a HUD sprite wholly outside the game's lines)
void Ppu_ListView(int oy, int gameH, int bars)
{
    sListOy = oy;
    sListGameH = gameH;
    sListBars = bars;
    sListFirst = 1;
}
// ... whether the framed view's picture is blank past the GBA screen (its
// fill, or nothing shown there: the list's rectangle)
int Ppu_ListRectOn(void)
{
    return sFramed && sListRectOn;
}

// sa3-3ds: an affine background's colour number at plane point (fx, fy)
// (8 bits of fraction), as RenderAffineBg reads it (no mosaic); 0: clear
static unsigned AffSample(int bg, int32_t fx, int32_t fy)
{
    uint16_t cnt = R16(0x08 + bg * 2);
    int sizePx = 128 << ((cnt >> 14) & 3);
    int x = fx >> 8, y = fy >> 8;
    if ((cnt >> 13) & 1) { x &= sizePx - 1; y &= sizePx - 1; }
    else if (x < 0 || y < 0 || x >= sizePx || y >= sizePx) return 0;
    unsigned mapOff = ((cnt >> 8) & 0x1F) * 0x800 + (y >> 3) * (sizePx >> 3) + (x >> 3);
    unsigned tile = mapOff < 0x10000 ? gPortVram[mapOff] : 0;
    unsigned a = ((cnt >> 2) & 3) * 0x4000 + tile * 64 + (y & 7) * 8 + (x & 7);
    return a < 0x10000 ? gPortVram[a] : 0;
}

#define GL_NONE (-9999)
// The framed view: the game line a text background shows on game line
// `line` (its mode up and down: FramedTextBg), GL_NONE: none
static int FramedGl(int b, int line, int rectOn)
{
    if (line >= 0 && line < GBA_H)
        return line;
    if (rectOn)
        return GL_NONE;
    int mode = FramedMode(b), vm = mode >> 4;
    if (vm == 0)
        vm = mode & 15;
    switch (vm) {
    case PORT_FRAME_CLIP: return GL_NONE;
    case PORT_FRAME_STRETCH: return GL_NONE; // (sa3-3ds: the GBA screen's part, stretched by the GPU: gpulist.h, stretchBg)
    case PORT_FRAME_CLAMP: return line < 0 ? 0 : GBA_H - 1;
    case PORT_FRAME_MIRROR: return line < 0 ? -1 - line : 2 * GBA_H - 1 - line;
    case PORT_FRAME_REPEAT: return ((line % GBA_H) + GBA_H) % GBA_H;
    default: return line;
    }
}

int Ppu_ListLine(int line)
{
    static uint8_t wm[W] __attribute__((aligned(4)));
    static uint16_t sBld0; // (the sprites were listed with line 0's)
    uint16_t dispcnt = R16(0x00);
    GpuList *l = &gGpuList;
    sPalTBuilt = 0;
    sVLimit = sWide ? sViewH : GBA_H;
    // (sa3-3ds: `line` the game's; ol the output's: the framed view's,
    // letterboxed view's lines below the top)
    int ol = line + sListOy, firstLine = sListFirst;
    sListFirst = 0;
    if (dispcnt & 0x80) { l->fallback = GPU_WHY_BLANK; return 0; }
    int mode = dispcnt & 7;
    if (mode > 2) { l->fallback = GPU_WHY_MODE; return 0; }
    // sa3-3ds: the palettes changed down the screen (the water's line): from
    // this line on, the second band's (once; Ppu_SetLinePalette has them)
    if (sPalVer != gGpuListPal) {
        if (sPalVer != 1 || gGpuListPal != 0 || !gPortPalBands) { l->fallback = GPU_WHY_PALETTE; return 0; }
        gGpuListPal = 1;
        l->palLine = ol;
        l->backdrop1 = Pal(0);
    }
    // sa3-3ds: the framed view: whether nothing shows past the GBA screen
    // (all its modes PORT_FRAME_CLIP: black, as Ppu_RenderLine; its fill:
    // ppu_frame.c), the same on every line; each text background's game line
    int rectOn = 0, glNow[4], framedContig = 1, contig[4] = { 1, 1, 1, 1 };
    if (sFramed) {
        int k = 0;
        while (k < 5 && FramedMode(k) == PORT_FRAME_CLIP) k++;
        rectOn = k == 5 || gPortFramedFill;
        if (firstLine)
            sListRectOn = rectOn;
        else if (rectOn != sListRectOn) { l->fallback = GPU_WHY_MODE; return 0; }
        if (sSemiN) { l->fallback = GPU_WHY_OBJ_SEMI; return 0; } // (SemiCovered: the GBA screen's lines only)
        for (int b = 0; b < 4; b++) {
            glNow[b] = FramedGl(b, line, rectOn);
            int prev = sListPrevGl[b];
            contig[b] = !firstLine && ((glNow[b] == GL_NONE && prev == GL_NONE) || (glNow[b] != GL_NONE && prev != GL_NONE && glNow[b] == prev + 1));
            if (gPortFramedBgClipAbove[b] && glNow[b] == gPortFramedBgClipAbove[b])
                contig[b] = 0; // (sa3-3ds: its mode sideways changes there)
            framedContig &= contig[b];
            sListPrevGl[b] = glNow[b];
        }
        if (gPortFramedBg2LinesOn) // (the floor's ends filled on some lines: each line its own)
            framedContig = 0;
    }
    // sa3-3ds: the object window: its sprites' shapes on the line, found as
    // the renderer finds them (only those sprites), for WindowMask's runs;
    // each line its own (not the line before's windows)
    int objWin = (dispcnt & 0x8000) != 0;
    if (objWin) {
        if (sListBars) { l->fallback = GPU_WHY_WINDOW; return 0; }
        sObjWinOnly = 1;
        RenderObjects(line, dispcnt);
        if (sFramed)
            FramedObjClip(line);
        sObjWinOnly = 0;
        sObjDirtyMin = sObjMinX;
        sObjDirtyMax = sObjMaxX;
    }
    uint16_t bldcnt = R16(0x50), bldalpha = R16(0x52);
    int effect = (bldcnt >> 6) & 3;
    unsigned first = effect == 1 ? bldcnt & 0x3F : 0, second = (bldcnt >> 8) & 0x3F;
    if (effect >= 2 && (R16(0x54) & 0x1F) == 0) // (sa3-3ds: brightening/darkening by 0 changes nothing)
        effect = 0;
    // sa3-3ds: blending's targets that change nothing: the backdrop as a
    // first target (nothing is under it); a lone first-target layer also a
    // second target (nothing that blends can be above it: no other first
    // target, and no semi-transparent sprites, unless it is the sprites',
    // whose pixels never blend with each other). The intro's and the new
    // game opening's (BG0 alone, all second targets: drawn by the CPU).
    if (effect == 1) {
        first &= ~0x20u;
        if ((first & second) && (first & (first - 1)) == 0 && (first == 0x10 || !sListSemi))
            second &= ~first;
    }
    if ((first & second) || (first & 0x20)) { l->fallback = GPU_WHY_EFFECT; return 0; }
    // sa3-3ds: brightening or darkening (the game's fades): the GPU's fade,
    // for its first targets (the others: GQ_PREFADED), the same on every
    // line, shown everywhere (the windows' effect bit), no semi-transparent
    // sprites
    int fade = effect >= 2, evy = R16(0x54) & 0x1F;
    if (evy > 16)
        evy = 16;
    static int sFade0, sEvy0;
    // (semi-transparent sprites: the GBA blends one with the second target
    // under it, neither faded, and fades it elsewhere if the sprites are a
    // first target: as the list draws them, the fade after, where the
    // pixels' marks say)
    
    if (firstLine) {
        sFade0 = fade;
        sEvy0 = evy;
        if (fade) {
            l->hwFadeOn = 1;
            l->hwEffect = (uint8_t)effect;
            l->hwEvy = (uint8_t)evy;
            l->bdNoFade = !(bldcnt & 0x20);
            l->hwFade.mul = (uint16_t)((16 - evy) * 16);
            uint8_t add = effect == 2 ? (uint8_t)((255 * evy + 8) / 16) : 0;
            l->hwFade.add[0] = l->hwFade.add[1] = l->hwFade.add[2] = add;
        }
    }
    else if (fade != sFade0 || (fade && evy != sEvy0)) { l->fallback = GPU_WHY_FADE_LINES; return 0; }
    static uint16_t sObjBits;
    if (firstLine) {
        int eva = bldalpha & 0x1F, evb = (bldalpha >> 8) & 0x1F;
        l->backdrop = Pal(0); // (the palettes don't change during a frame)
        l->bdSecond = (second >> 5) & 1;
        l->eva = (uint8_t)(eva > 16 ? 16 : eva);
        l->evb = (uint8_t)(evb > 16 ? 16 : evb);
        l->alphaEva[0] = l->eva;
        l->alphaEvb[0] = l->evb;
        l->alphaN = 1;
        sListAlphaReg[0] = bldalpha;
        gGpuListAlpha = 0;
        memset(gListLineAlpha, 0, sizeof(gListLineAlpha));
        sObjBits = dispcnt & 0x1040;
        sBld0 = bldcnt;
    }
    else if ((dispcnt & 0x1040) != sObjBits) { l->fallback = GPU_WHY_OBJ_CHANGE; return 0; }
    else if (bldcnt != sBld0) { l->fallback = GPU_WHY_EFFECT; return 0; }
    else if ((effect == 1 || sListSemi) && bldalpha != sListAlphaReg[gGpuListAlpha]) {
        // (sa3-3ds: the blending's amounts changed down the screen: the
        // rectangles from here on with these, an entry of the list's table)
        int k = 0;
        while (k < l->alphaN && sListAlphaReg[k] != bldalpha) k++;
        if (k == l->alphaN) {
            if (k == GPU_MAX_ALPHA) { l->fallback = GPU_WHY_EFFECT; return 0; }
            int eva = bldalpha & 0x1F, evb = (bldalpha >> 8) & 0x1F;
            l->alphaEva[k] = (uint8_t)(eva > 16 ? 16 : eva);
            l->alphaEvb[k] = (uint8_t)(evb > 16 ? 16 : evb);
            sListAlphaReg[k] = bldalpha;
            l->alphaN++;
        }
        gGpuListAlpha = (uint8_t)k;
    }
    if (ol >= 0 && ol <= SCREEN_H_MAX)
        gListLineAlpha[ol] = gGpuListAlpha; // (the sprites' pieces: Ppu_ListClipView)

    // The line's window mask, as runs of the same value (the last line's,
    // when what makes the mask is the same)
    static int runX[W / 2 + 2], runN;
    static uint8_t runV[W / 2 + 2];
    static struct {
        uint16_t win, in, out, h0, h1, wide;
        uint8_t in0, in1;
        struct PortWinX x1;
    } sWinKey, key;
    memset(&key, 0, sizeof(key));
    key.win = dispcnt & 0xE000;
    if (key.win) {
        uint16_t v0 = R16(0x44), v1 = R16(0x46);
        key.in = R16(0x48); key.out = R16(0x4A);
        key.h0 = R16(0x40); key.h1 = R16(0x42);
        key.wide = (uint16_t)(sWide | (sW << 1));
        key.in0 = (dispcnt & 0x2000) && WinLine(line, v0); // (sa3-3ds: as WindowMask: the framed view's lines too)
        key.in1 = (dispcnt & 0x4000) && WinLine(line, v1);
        if (key.in1 && sWide && !sOy && line >= 0 && gPortWin1X[line].valid)
            key.x1 = gPortWin1X[line];
    }
    else
        key.wide = (uint16_t)(sWide | (sW << 1));
    // The same registers as the line before and the same windows: the line
    // before again, a row further down (its rectangles a line taller;
    // describing each line took most of the main core's time on a frame)
    static uint8_t sPrevRegs[0x56];
    static int sPrevLine = -2;
    // Each layer clear all along the line before: 1, with its cache and row
    // (to see this row is too); 2, not known whether this row is
    static int sClear[4];
    static const BgCache *sClearC[4];
    static int sClearY[4];
    static uint32_t sClearM[4][2]; // (the tile columns that count: a 32-column map's second word means nothing)
    int sameWin = !firstLine && !objWin && memcmp(&key, &sWinKey, sizeof(key)) == 0;
    // (not DISPSTAT, VCOUNT: they change every line, and the picture doesn't follow them)
    int clearOkB[4];
    for (int i = 0; i < 4; i++) { // (a layer clear before: its next row clear all along too)
        int ok = sClear[i] != 2;
        if (sClear[i] == 1) {
            int y2 = sClearY[i] + 1;
            const BgCache *c = sClearC[i];
            if ((y2 & 7) == 0) // (the next row of tiles: decoded already, as GpuList_RepeatLine)
                ok = y2 < c->tilesH * 8 && !((c->todo[y2 >> 3][0] & sClearM[i][0]) | (c->todo[y2 >> 3][1] & sClearM[i][1]));
            ok = ok && !((c->any[y2][0] & sClearM[i][0]) | (c->any[y2][1] & sClearM[i][1]));
        }
        clearOkB[i] = ok;
    }
    int lineEnds = 0; // (a layer's last line was the line before: sa3-3ds, as Ppu_RenderLine)
    for (int i = 0; sWide && i < 4; i++)
        if (gPortBgLineEnd[i] && line == gPortBgLineEnd[i])
            lineEnds = 1;
    int sameBase = sameWin && sPrevLine == line - 1 && !sSemiN && !lineEnds && memcmp(sPrevRegs, gPortRegs, 4) == 0;
    // (the registers but the layers' scrolling: each layer whose own is the same can repeat alone)
    int sameButScroll = sameBase && memcmp(sPrevRegs + 8, gPortRegs + 8, 8) == 0
                        && memcmp(sPrevRegs + 0x20, gPortRegs + 0x20, sizeof(sPrevRegs) - 0x20) == 0;
    if (sameButScroll && memcmp(sPrevRegs + 0x10, gPortRegs + 0x10, 0x10) == 0
        && sObjOnLine[ol] == sObjOnLine[ol - 1] // (sa3-3ds: the sprites' checks with the windows made again)
        && framedContig // (sa3-3ds: the framed view: each background a row further down, or none still)
        && clearOkB[0] && clearOkB[1] && clearOkB[2] && clearOkB[3] && GpuList_RepeatLine(ol)) {
        GpuList_NoFadeRepeat(ol); // (sa3-3ds: the line before's unfaded parts)
        GpuList_AffRepeat(ol); // (sa3-3ds: its affine backgrounds' rectangles)
        gListObjHidden[ol] = gListObjHidden[ol - 1]; // (sa3-3ds: its windows the same: its sprites hidden as there)
        sPrevLine = line;
        for (int i = 0; i < 4; i++)
            if (sClear[i] == 1)
                sClearY[i]++;
        return 1;
    }
    int layerSame[4];
    for (int i = 0; i < 4; i++)
        layerSame[i] = sameButScroll && contig[i] && memcmp(sPrevRegs + 0x10 + 4 * i, gPortRegs + 0x10 + 4 * i, 4) == 0;
    memcpy(sPrevRegs, gPortRegs, sizeof(sPrevRegs));
    sPrevLine = line;
    if (!sameWin) {
        memcpy(&sWinKey, &key, sizeof(key));
        uint8_t winout6;
        unsigned wmAll = WindowMask(line, dispcnt, wm, &winout6);
        runN = 0;
        if (wmAll == 0x3F) {
            runX[0] = 0; runV[0] = 0x3F; runN = 1;
        }
        else {
            for (int x = 0; x < sW; x++)
                if (x == 0 || wm[x] != wm[x - 1]) {
                    if (runN >= W / 2 + 1) { l->fallback = GPU_WHY_WINDOW; return 0; } // (sa3-3ds: the object window's shapes: too many runs)
                    runX[runN] = x;
                    runV[runN++] = wm[x];
                }
        }
        runX[runN] = sW;
    }
    unsigned shown = 0; // (the layers shown somewhere on the line)
    for (int r = 0; r < runN; r++)
        shown |= runV[r];
    if (sSemiN && SemiCovered(line, ol, dispcnt, runX, runV, runN)) { l->fallback = GPU_WHY_OBJ_SEMI; return 0; }
    // (sa3-3ds: where the windows leave the fade out (the game's iris and
    // band transitions): the layers there not faded (their flags below),
    // the backdrop drawn there in its colour; sprites must be faded all
    // along, or not shown)
    if (firstLine) { // (sa3-3ds: the game lines sprites show on: the framed view's, letterboxed view's)
        if (sFramed && !sListRectOn && gPortFramedBg[4] == PORT_FRAME_WRAP)
            ObjLinesMake(-sListOy, l->h - sListOy);
        else if (sFramed)
            ObjLinesMake(0, GBA_H);
        else if (sListBars)
            ObjLinesMake(0, sListGameH);
        else
            ObjLinesMake(0, sVLimit);
    }
    int objHere = (dispcnt & 0x1000) && sObjOnLine[ol];
    // (sa3-3ds: the framed view, its picture blank past the GBA screen: what
    // the lines show only in its columns, none on the lines past it)
    int visA = 0, visB = sW;
    if (rectOn) {
        visA = sOx;
        visB = sOx + GBA_W;
        if (line < 0 || line >= GBA_H)
            visB = visA;
    }
    for (int r = 0; fade && r < runN; r++)
        if (!(runV[r] & 0x20)) {
            int ra = runX[r] < visA ? visA : runX[r], rb = runX[r + 1] > visB ? visB : runX[r + 1];
            if (ra >= rb)
                continue;
            // (that part unfaded: a rectangle where the fade's stencil bit is
            // cleared (the backdrop, sprites there), no texture; too many:
            // the backdrop as a strip, sprites there can't be)
            int objNeed = objHere && (runV[r] & 0x10) && (bldcnt & 0x10);
            if ((objNeed || !l->bdNoFade) && !GpuList_NoFadeLine(ol, ra, rb, objNeed)) {
                if (objNeed) { l->fallback = GPU_WHY_FADE_OBJ; return 0; }
                GpuList_BackdropLine(ol, Pal(0), ra, rb); // (sa3-3ds: the line's palettes')
            }
        }
    // Sprites are whole rectangles: they must be shown (and their effect
    // allowed, if they are a first target) all along the line (sa3-3ds:
    // a line that has some)
    if (firstLine)
        memset(gListObjHidden, 0, sizeof(gListObjHidden));
    if (objHere) {
        unsigned need = 0x10 | ((first & 0x10) ? 0x20 : 0), none = 1;
        for (int r = 0; r < runN; r++)
            none &= !(runV[r] & 0x10);
        if (none) // (sa3-3ds: none shown on the line: their rectangles cut there, Ppu_ListClipObjects)
            gListObjHidden[ol] = 1;
        else
            for (int r = 0; r < runN; r++)
                if ((runV[r] & need) != need) { l->fallback = GPU_WHY_OBJ_WINDOW; return 0; }
    }

    for (int b = 0; b < 4; b++) {
        // (sa3-3ds: modes 1 and 2: BG2 (and BG3 in mode 2) affine; BG3 not
        // shown in mode 1, unless the port adds it as a text one: port_view.h)
        int affine = (mode == 1 && b == 2) || (mode == 2 && b >= 2);
        int off = (mode == 1 && b == 3 && (!gPortMode1Bg3 || sFramed)) || (mode == 2 && b < 2);
        if (off || !(dispcnt & (0x100 << b)) || !(shown & (1u << b))) {
            sClear[b] = 0; // (nothing: the same next line, its registers the same)
            continue;
        }
        if (affine) {
            sClear[b] = 0;
            int i = b - 2;
            uint16_t cnt = R16(0x08 + b * 2);
            if ((cnt & 0x40) && (R16(0x4C) & 0xF)) { l->fallback = GPU_WHY_MODE; return 0; } // (mosaic)
            if (!GpuList_AffPrepare(i, cnt)) { l->fallback = GPU_WHY_MODE; return 0; }
            uint16_t key = GpuKeyBg(cnt & 3, b);
            int16_t pa = (int16_t)R16(0x20 + i * 0x10), pb = (int16_t)R16(0x22 + i * 0x10);
            int16_t pc = (int16_t)R16(0x24 + i * 0x10), pd = (int16_t)R16(0x26 + i * 0x10);
            int affA = visA, affB = visB, mirror = 0, fillL = -1, fillR = -1;
            if (sFramed) { // (sa3-3ds: as FramedAffineClip)
                if (rectOn && (line < 0 || line >= GBA_H))
                    continue;
                if ((FramedMode(b) & 15) == PORT_FRAME_WRAP) {
                    if (line < gPortFramedAffineSplit[i])
                        mirror = !rectOn; // (mirrored sideways at the GBA screen's edges)
                    else if (b == 2 && gPortFramedBg2LinesOn) {
                        // (the Special Stage's floor: its see-through ends
                        // filled with the line's nearest pixel)
                        int32_t fx = sListAffX[i] - sOx * pa, fy = sListAffY[i] - sOx * pc;
                        int x0 = 0, x1 = sW - 1;
                        while (x0 < sW && !AffSample(b, fx + x0 * pa, fy + x0 * pc)) x0++;
                        if (x0 == sW)
                            continue; // (all clear)
                        while (x1 > x0 && !AffSample(b, fx + x1 * pa, fy + x1 * pc)) x1--;
                        if (x0 > 0 || x1 < sW - 1) {
                            uint16_t c0 = PAL16[AffSample(b, fx + x0 * pa, fy + x0 * pc)] & 0x7FFF;
                            uint16_t c1 = PAL16[AffSample(b, fx + x1 * pa, fy + x1 * pc)] & 0x7FFF;
                            for (int x = 0; x < x0; x++) sBg[b][x] = c0;
                            for (int x = x1 + 1; x < sW; x++) sBg[b][x] = c1;
                            fillL = x0;
                            fillR = x1 + 1;
                        }
                    }
                }
                else if (line < 0 || line >= GBA_H)
                    continue;
                else {
                    affA = sOx;
                    affB = sOx + GBA_W;
                }
            }
            for (int r = 0; r < runN; r++) {
                uint8_t v = runV[r];
                if (!(v & (1u << b)))
                    continue;
                int flags = (((first >> b) & 1) && (v & 0x20) ? GQ_BLEND : 0) | ((second >> b) & 1 ? GQ_SECOND : 0)
                            | ((fade && (!((bldcnt >> b) & 1) || !(v & 0x20))) ? GQ_PREFADED : 0);
                int a = runX[r] < affA ? affA : runX[r], e = runX[r + 1] > affB ? affB : runX[r + 1];
                if (a >= e)
                    continue;
                if (fillL >= 0) { // (sa3-3ds: the filled ends as the line's strip, the rest as the plane)
                    if (a < fillL)
                        GpuList_StripLine(ol, b, key, flags, sBg[b], a, e < fillL ? e : fillL);
                    if (e > fillR)
                        GpuList_StripLine(ol, b, key, flags, sBg[b], a > fillR ? a : fillR, e);
                    if (a < fillL) a = fillL;
                    if (e > fillR) e = fillR;
                    if (a >= e)
                        continue;
                }
                if (mirror) {
                    // (sa3-3ds: screen x past an edge E shows the plane's
                    // point at 2E - 1 - x: the plane stepped backwards)
                    int L = sOx, R = sOx + GBA_W;
                    for (int part = 0; part < 3; part++) {
                        int pa0 = part == 0 ? 0 : part == 1 ? L : R, pb0 = part == 0 ? L : part == 1 ? R : sW;
                        int a2 = a > pa0 ? a : pa0, e2 = e < pb0 ? e : pb0;
                        if (a2 >= e2)
                            continue;
                        if (part == 1)
                            GpuList_AffLine(ol, i, key, flags, a2, e2, sListAffX[i] + (a2 - sOx) * pa,
                                            sListAffY[i] + (a2 - sOx) * pc, pa, pb, pc, pd);
                        else {
                            int m = 2 * (part == 0 ? L : R) - 1 - a2;
                            GpuList_AffLine(ol, i, key, flags, a2, e2, sListAffX[i] + (m - sOx) * pa,
                                            sListAffY[i] + (m - sOx) * pc, (int16_t)-pa, pb, (int16_t)-pc, pd);
                        }
                    }
                    continue;
                }
                GpuList_AffLine(ol, i, key, flags, a, e, sListAffX[i] + (a - sOx) * pa,
                                sListAffY[i] + (a - sOx) * pc, pa, pb, pc, pd);
            }
            continue;
        }
        if (sWide && gPortBgLineEnd[b] && line >= gPortBgLineEnd[b] && R16(0x08 + b * 2) == gPortBgLineEndCnt[b]) {
            sClear[b] = 0;
            continue; // (sa3-3ds: as Ppu_RenderLine)
        }
        // sa3-3ds: the framed view: its game line (none: nothing on this
        // line), its mode sideways, its pixels moved (gPortFramedBgCopy)
        int gl = line, hm = PORT_FRAME_WRAP, copyF = 0;
        if (sFramed) {
            gl = glNow[b];
            if (gl == GL_NONE) {
                sClear[b] = 0;
                continue;
            }
            hm = rectOn ? PORT_FRAME_CLIP : FramedHm(b, gl, FramedMode(b) & 15);
            if (hm == PORT_FRAME_STRETCH) {
                // (sa3-3ds: the GBA screen's part as its cache's pieces, drawn
                // stretched over the whole screen: gpulist.h, stretchBg)
                hm = PORT_FRAME_CLIP;
                l->stretchBg |= (uint8_t)(1 << b);
                l->stretchSrc[0] = (int16_t)sOx;
                l->stretchSrc[1] = (int16_t)sOy;
                l->stretchSrc[2] = (int16_t)(sOx + GBA_W);
                l->stretchSrc[3] = (int16_t)(sOy + GBA_H);
            }
            if (gPortFramedBgCopy[b][0] && R16(0x08 + b * 2) == gPortFramedBgCnt[b])
                copyF = gPortFramedBgCopy[b][0];
        }
        if (layerSame[b]) { // (its line before again, a row further down)
            if (sClear[b] ? clearOkB[b] : GpuList_RepeatLayer(ol, b)) {
                if (sClear[b] == 1)
                    sClearY[b]++;
                continue;
            }
        }
        sClear[b] = 0;
        uint16_t key = GpuKeyBg(R16(0x08 + b * 2) & 3, b);
        sDesc.have = 0;
        sTiledClearC = NULL;
        sListXa = 0;
        sListStripN = 0;
        sListSide = 0;
        sListMode = 1;
        sWantPtr = 0;
        int any = RenderTextBg(b, gl, sBg[b]);
        sListMode = 0;
        if (!any) {
            if (sDesc.have) { // (from its cache: whether the next row is clear too can be seen)
                sClear[b] = 1;
                sClearC[b] = sDesc.c;
                sClearY[b] = sDesc.y;
                sClearM[b][0] = 0xFFFFFFFFu;
                sClearM[b][1] = sDesc.c->tilesW == 64 ? 0xFFFFFFFFu : 0;
            }
            else if (sTiledClearC) { // (a tiled background, from its cache's row)
                sClear[b] = 1;
                sClearC[b] = sTiledClearC;
                sClearY[b] = sTiledClearY;
                sClearM[b][0] = (1u << (GBA_W / 8)) - 1; // (unscrolled: columns 0-29)
                sClearM[b][1] = 0;
            }
            else
                sClear[b] = 2;
            continue;
        }
        // What the layer's line is made of: a piece of its cache, pixels
        // (sa3-3ds: the framed view's past the GBA screen's sides: its
        // middle's cache mirrored or repeated, or the renderer's pixels)
        enum { PK_DESC, PK_SIDE, PK_STRIP, PK_MIRROR, PK_SHIFT, PK_STRETCH, PK_PIX };
        int pa[7], pb[7], pk[7], pd[7], pn = 0, descAt = -1, sideAt = -1;
        if (sDesc.have) {
            descAt = pn;
            pa[pn] = sListXa; pb[pn++] = sDesc.xb;
            for (int i = 0; i < sListStripN; i++) {
                pa[pn] = sListStrip[i][0]; pb[pn++] = sListStrip[i][1];
            }
            if (sListSide) {
                sideAt = pn;
                pa[pn] = 0; pb[pn++] = sOx;
                pa[pn] = sOx + GBA_W; pb[pn++] = sW;
            }
        }
        else {
            pa[pn] = 0; pb[pn++] = sW;
        }
        for (int k = 0; k < pn; k++)
            pk[k] = k == descAt ? PK_DESC : (sideAt >= 0 && k >= sideAt) ? PK_SIDE : PK_STRIP;
        int wPx = sDesc.have ? sDesc.c->tilesW * 8 : 0;
        if (copyF) {
            // (sa3-3ds: the framed view's line moved, or its right edge
            // carried on, as FramedCopy: its cache's piece moved, or its
            // column stretched; else the renderer's pixels)
            if (!(pn == 1 && descAt == 0 && pa[0] <= 0 && pb[0] >= sW && (hm == PORT_FRAME_WRAP || hm == PORT_FRAME_CLIP))) {
                pn = 1;
                pa[0] = 0; pb[0] = sW; pk[0] = PK_PIX;
            }
            else {
                const int16_t *c = gPortFramedBgCopy[b];
                int from = sOx + c[1], by = c[2], R = sOx + GBA_W;
                pn = 0;
                if (copyF & PORT_FRAME_SHIFT) {
                    pa[pn] = 0; pb[pn] = from; pk[pn++] = PK_DESC;
                    pa[pn] = from + by; pb[pn] = sW; pd[pn] = -by; pk[pn++] = PK_SHIFT;
                }
                else {
                    pa[pn] = 0; pb[pn] = sW; pk[pn++] = PK_DESC;
                }
                if (hm == PORT_FRAME_CLIP) // (sa3-3ds: none of it past the GBA screen's sides, moved or not)
                    for (int k = 0; k < pn; k++) {
                        int by2 = pk[k] == PK_SHIFT ? -pd[k] : 0;
                        if (pa[k] < sOx + by2) pa[k] = sOx + by2;
                        if (pb[k] > R + by2) pb[k] = R + by2;
                    }
                if (copyF & PORT_FRAME_RCLAMP) {
                    for (int k = 0; k < pn; k++)
                        if (pb[k] > R)
                            pb[k] = R;
                    int d = R - 1, show = 1;
                    if ((copyF & PORT_FRAME_SHIFT) && R - 1 >= from) {
                        d = R - 1 - by;
                        show = R - 1 >= from + by;
                    }
                    if (show) {
                        pa[pn] = R; pb[pn] = sW; pd[pn] = d; pk[pn++] = PK_STRETCH;
                    }
                }
            }
        }
        if (hm != PORT_FRAME_WRAP && !copyF) {
            int L = sOx, R = sOx + GBA_W;
            // the middle: one piece of the cache all along it (mirrored or
            // repeated from it), else the renderer's pixels to the sides
            int whole = pn == 1 && descAt == 0 && pa[0] <= L && pb[0] >= R;
            for (int k = 0; k < pn; k++) {
                if (pa[k] < L) pa[k] = L;
                if (pb[k] > R) pb[k] = R;
            }
            if (hm != PORT_FRAME_CLIP) {
                int kind = (whole && hm == PORT_FRAME_MIRROR) ? PK_MIRROR : (whole && hm == PORT_FRAME_REPEAT) ? PK_SHIFT
                         : (whole && hm == PORT_FRAME_CLAMP) ? PK_STRETCH : PK_PIX; // (sa3-3ds: an edge column carried on)
                pa[pn] = 0; pb[pn] = L; pd[pn] = kind == PK_STRETCH ? L : GBA_W; pk[pn++] = kind;
                pa[pn] = R; pb[pn] = sW; pd[pn] = kind == PK_STRETCH ? R - 1 : -GBA_W; pk[pn++] = kind;
            }
        }
        if (visA > 0 || visB < sW) // (the framed view's picture blank past the GBA screen)
            for (int k = 0; k < pn; k++) {
                if (pa[k] < visA) pa[k] = visA;
                if (pb[k] > visB) pb[k] = visB;
            }
        // (sa3-3ds: the 3D picture: the cache's pieces at the screen's edges
        // carried on past them, gPort3DMargin: a layer moved by its depth
        // shows them, not the backdrop; not the renderer's pixels, the strips)
        const int m3 = gPort3DMargin;
        if (m3 > 0)
            for (int k = 0; k < pn; k++)
                if (pk[k] == PK_DESC || pk[k] == PK_SHIFT || pk[k] == PK_STRETCH) {
                    if (pa[k] == 0 && visA == 0) pa[k] = -m3;
                    if (pb[k] == sW && visB == sW) pb[k] = sW + m3;
                }
        int pixDone = 0, anyPix = 0;
        for (int k = 0; k < pn; k++)
            anyPix |= pk[k] == PK_PIX;
        // (the renderer's pixels last: they take sBg[b], the strips' pixels)
        for (int pass = 0; pass < 1 + anyPix; pass++)
        for (int r = 0; r < runN; r++) {
            uint8_t v = runV[r];
            if (!(v & (1u << b)))
                continue;
            int flags = (((first >> b) & 1) && (v & 0x20) ? GQ_BLEND : 0) | ((second >> b) & 1 ? GQ_SECOND : 0)
                        | ((fade && (!((bldcnt >> b) & 1) || !(v & 0x20))) ? GQ_PREFADED : 0); // (sa3-3ds: not faded)
            // (sa3-3ds: no palette fades, so a cache's colours, numbers or
            // not, are the palettes' as they are: faded as the layer is)
            int cacheFlags = flags;
            for (int k = 0; k < pn; k++) {
                int ra = (r == 0 && m3 > 0) ? -m3 : runX[r], rb = (r == runN - 1 && m3 > 0) ? sW + m3 : runX[r + 1];
                int a = pa[k] > ra ? pa[k] : ra;
                int e = pb[k] < rb ? pb[k] : rb;
                if (a >= e || (pk[k] == PK_PIX) != pass)
                    continue;
                if (pk[k] == PK_DESC)
                    GpuList_BgLine(ol, b, key, cacheFlags, sDesc.y, (sDesc.x + a) & (wPx - 1), wPx, a, e);
                else if (pk[k] == PK_SIDE) {
                    for (int x = a; x < e;) { // (a piece of the tile, then whole tiles)
                        int t = (x + sListSidePhase) & 7, n = 8 - t;
                        if (n > e - x) n = e - x;
                        GpuList_BgLine(ol, b, key, cacheFlags, sDesc.y, sListSideX + t, wPx, x, x + n);
                        x += n;
                    }
                }
                else if (pk[k] == PK_SHIFT) // (sa3-3ds: columns pd over: the GBA screen's repeated, a line moved)
                    GpuList_BgLine(ol, b, key, cacheFlags, sDesc.y, (sDesc.x + a + pd[k]) & (wPx - 1), wPx, a, e);
                else if (pk[k] == PK_STRETCH) // (sa3-3ds: a column carried on)
                    GpuList_BgStretch(ol, b, key, cacheFlags, sDesc.y, (sDesc.x + pd[k]) & (wPx - 1), a, e);
                else if (pk[k] == PK_MIRROR) {
                    // (sa3-3ds: mirrored at the GBA screen's edge: screen x
                    // shows its cache column base - 1 - x, flipped pieces)
                    int base = sDesc.x + 2 * (a < sOx ? sOx : sOx + GBA_W);
                    for (int x1 = e; x1 > a;) {
                        int sx = (base - x1) & (wPx - 1), n = x1 - a;
                        if (n > wPx - sx) n = wPx - sx;
                        GpuList_BgLine(ol, b, key, cacheFlags | GQ_HFLIP, sDesc.y, sx, wPx, x1 - n, x1);
                        x1 -= n;
                    }
                }
                else if (pk[k] == PK_PIX) { // (sa3-3ds: the renderer's, as Ppu_RenderLine)
                    if (!pixDone) {
                        sWantPtr = 0;
                        int pany = FramedTextBg(b, line);
                        if (copyF)
                            FramedCopy(b, pany);
                        pixDone = 1;
                    }
                    GpuList_StripLine(ol, b, key, flags, sBgSrc[b], a, e);
                }
                else
                    GpuList_StripLine(ol, b, key, flags, sBg[b], a, e); // (sa3-3ds: its pixels the palettes' colours: faded as the layer)
            }
        }
    }
    if (l->full) { l->fallback = l->full == 3 ? GPU_WHY_PALETTE : l->full == 2 ? GPU_WHY_STRIP_FULL : GPU_WHY_FULL; return 0; }
    return 1;
}

// The frame's sprites for the drawing list (at its first line, from the
// registers then: dispcnt, its OBJ bits, which the other lines must keep).
// Returns 0 (gGpuList.fallback set) for sprites the list can't express.
// sa3-3ds: a sprite's bounding box as Ppu_ListObjectsRegs places it (0:
// not shown)
static int ObjListBox(int n, int lines, int *bx, int *by, int *bw, int *bh)
{
    const uint8_t *o = &gPortOam[n * 8];
    uint16_t a0 = (uint16_t)(o[0] | (o[1] << 8));
    int affine = (a0 >> 8) & 1;
    if (!affine && (a0 & 0x200))
        return 0;
    int shape = (a0 >> 14) & 3, mode = (a0 >> 10) & 3;
    if (shape == 3 || mode == 3)
        return 0;
    uint16_t a1 = (uint16_t)(o[2] | (o[3] << 8));
    int size = (a1 >> 14) & 3;
    int boundW = sObjW[shape][size], boundH = sObjH[shape][size];
    if (affine && (a0 & 0x200)) { boundW *= 2; boundH *= 2; }
    int y = a0 & 0xFF;
    int wholeY = gPortOamY[n];
    if (sWide && (wholeY & 0xFF) == y)
        y = wholeY;
    else if (y + boundH > 256) y -= 256;
    y += sListOy;
    if (y >= lines || y + boundH <= 0)
        return 0;
    int x = a1 & 0x1FF;
    if (x >= sObjXWrap) x -= 512;
    x += sOx;
    if (x >= sW || x + boundW <= 0)
        return 0;
    *bx = x; *by = y; *bw = boundW; *bh = boundH;
    return 1;
}

int Ppu_ListObjectsRegs(int lines, const uint8_t *regs)
{
#define LR16(off) ((uint16_t)(regs[(off)] | (regs[(off) + 1] << 8))) // (the registers it was given: line 0's)
    GpuList *l = &gGpuList;
    uint16_t dispcnt = LR16(0x00);
    sListSemi = 0;
    sSemiN = 0;
    if (!(dispcnt & 0x1000))
        return 1;
    int oneD = (dispcnt >> 6) & 1;
    int firstQuad = (*gGpuObjCount), anyBlend = 0;
    uint16_t mosaic = LR16(0x4C);
    uint16_t bldcnt = LR16(0x50);
    int objFlags = ((((bldcnt >> 6) & 3) == 1 && (bldcnt & 0x10)) ? GQ_BLEND : 0) | ((bldcnt & 0x1000) ? GQ_SECOND : 0);
    int objFade = ((bldcnt >> 6) & 3) >= 2 && (LR16(0x54) & 0x1F); // (sa3-3ds: brightening or darkening: Ppu_ListLine)
    if (objFade && !(bldcnt & 0x10))
        objFlags |= GQ_PREFADED; // (not a first target: not faded)
    GpuList_ObjTiles(&gPortVram[0x10000]); // (which tiles changed: the sprites made again)
    // sa3-3ds: rotated sprites drawn by the GPU through their matrix
    // (GTEX_OBJAFF): not blended sprites, nor sprites a blended one's box
    // overlaps (the copies below read the sprites' pixels as rectangles);
    // not at all when every sprite blends (objFlags)
    int objAffFrame = !(objFlags & GQ_BLEND) && !gPortObjAffOff;
    static int16_t semiBox[128][4];
    int semiBoxN = 0;
    for (int k = 0; objAffFrame && k < sObjCount; k++)
        if (((gPortOam[sObjList[k] * 8 + 1] >> 2) & 3) == 1) {
            int bx, by, bw, bh;
            if (ObjListBox(sObjList[k], lines, &bx, &by, &bw, &bh) && semiBoxN < 128) {
                semiBox[semiBoxN][0] = (int16_t)bx; semiBox[semiBoxN][1] = (int16_t)by;
                semiBox[semiBoxN][2] = (int16_t)(bx + bw); semiBox[semiBoxN][3] = (int16_t)(by + bh);
                semiBoxN++;
            }
        }

    for (int k = 0; k < sObjCount; k++) {
        int n = sObjList[k];
        const uint8_t *o = &gPortOam[n * 8];
        uint16_t a0 = (uint16_t)(o[0] | (o[1] << 8));
        int affine = (a0 >> 8) & 1;
        if (!affine && (a0 & 0x200))
            continue; // disabled
        int shape = (a0 >> 14) & 3;
        int mode = (a0 >> 10) & 3;
        if (shape == 3 || mode == 3)
            continue;
        uint16_t a1 = (uint16_t)(o[2] | (o[3] << 8));
        int size = (a1 >> 14) & 3;
        int w = sObjW[shape][size], h = sObjH[shape][size];
        int boundW = w, boundH = h;
        if (affine && (a0 & 0x200)) { boundW *= 2; boundH *= 2; }
        int y = a0 & 0xFF;
        int wholeY = gPortOamY[n];
        if (sWide && (wholeY & 0xFF) == y)
            y = wholeY;
        else if (y + boundH > 256) y -= 256;
        // (sa3-3ds: the letterboxed view: shown in the bars, a HUD sprite
        // wholly outside the game's lines, as Ppu_RenderObjBarLine; the
        // output's lines: the framed and letterboxed views' below the top)
        sObjBar[n] = sListBars && gPortOamHud[n] && (y + boundH <= 0 || y >= sListGameH);
        y += sListOy;
        if (y >= lines || y + boundH <= 0)
            continue;
        int x = a1 & 0x1FF;
        if (x >= sObjXWrap) x -= 512;
        x += sOx;
        if (x >= sW || x + boundW <= 0)
            continue;
        if (mode == 2)
            continue; // object window: only with windows (not listed)
        // sa3-3ds: an affine sprite's pixels as the renderer samples them,
        // made into a slot its bounding box's size (64 at most: the texture's
        // largest slots), its look the matrix's too
        // (larger: in pieces of 64 x 64 at most, each its own slot: the
        // title cards' and the act clear's zoomed letters, sa3-3ds)
        // Semi-transparent: always a first target, alpha blending (whatever
        // the effect, and the windows' effect bit). Also a second target:
        // a first target background in front of it would blend with it (the
        // GPU's stencil is cleared where a first target blended), so where
        // such a background's pixels cover its pixels the frame can't be
        // listed: the lines check (SemiCovered).
        
        unsigned semiBgs = 0;
        if (mode == 1 && (bldcnt & 0x1000) && ((bldcnt >> 6) & 3) == 1) {
            int objPrio = (o[5] >> 2) & 3;
            for (int b = 0; b < 4; b++)
                if (((bldcnt >> b) & 1) && (dispcnt & (0x100 << b)) && (LR16(0x08 + b * 2) & 3) < objPrio)
                    semiBgs |= 1u << b;
        }
        if (((a0 >> 12) & 1) && (mosaic & 0xFF00)) { l->fallback = GPU_WHY_OBJ_MOSAIC; return 0; }

        uint16_t a2 = (uint16_t)(o[4] | (o[5] << 8));
        int color256 = (a0 >> 13) & 1;
        unsigned tileNum = a2 & 0x3FF;
        int prio = (a2 >> 10) & 3;
        unsigned palBank = (a2 >> 12) & 0xF;
        unsigned rowStride = oneD ? (unsigned)(w >> 3) * (color256 ? 2 : 1) : 32;
        unsigned tileStep = color256 ? 2 : 1;
        int flags = objFlags | (mode == 1 ? GQ_BLEND : 0) | (((a1 >> 12) & 1) ? GQ_HFLIP : 0) | (((a1 >> 13) & 1) ? GQ_VFLIP : 0);
        if (mode == 1)
            sListSemi = 1;
        if (flags & GQ_BLEND)
            anyBlend = 1;
        // The last frame its tiles changed (its slot's pixels are made again after it)
        uint32_t changed = 0;
        for (int ty = 0; ty < h; ty += 8)
            for (int tx = 0; tx < w; tx += 8) {
                unsigned t = (tileNum + (ty >> 3) * rowStride + (tx >> 3) * tileStep) & 0x3FF;
                uint32_t c = gGpuObjTileChanged[t];
                if (color256 && gGpuObjTileChanged[(t + 1) & 0x3FF] > c)
                    c = gGpuObjTileChanged[(t + 1) & 0x3FF];
                if (c > changed)
                    changed = c;
            }
        int made;
        uint32_t look = GpuObjLook(tileNum, shape, size, color256, palBank, oneD);
        // sa3-3ds: tiles that changed lately (animation: frames copied into
        // the same tiles; the boost's afterimages, the player's last frames
        // again and again): the picture known by its tiles' contents, so a
        // frame that comes back finds its slot (by the tiles' place, each
        // change made it again, and sent to the GPU)
        uint32_t chash = 0;
        gGpuObjCheck = 0;
        if (changed && changed + 120 > l->frame) {
            uint32_t h1 = 2166136261u, h2 = 0x9E3779B9u ^ ((uint32_t)shape << 8 | (uint32_t)size << 4 | (uint32_t)color256 << 2);
            h1 ^= (uint32_t)(shape << 8 | size << 4 | color256 << 2) | (palBank << 12);
            h2 += palBank * 0x85EBCA6Bu;
            for (int ty = 0; ty < h; ty += 8)
                for (int tx = 0; tx < w; tx += 8) {
                    unsigned t = (tileNum + (ty >> 3) * rowStride + (tx >> 3) * tileStep) & 0x3FF;
                    for (unsigned k = 0; k < tileStep; k++) {
                        const uint32_t *v = (const uint32_t *)&gPortVram[0x10000 + ((t + k) & 0x3FF) * 32];
                        for (int i = 0; i < 8; i++) {
                            h1 = (h1 ^ v[i]) * 16777619u;
                            h2 = (h2 + v[i]) * 0xC2B2AE35u;
                            h2 ^= h2 >> 15;
                        }
                    }
                }
            chash = h1 ? h1 : 1;
            gGpuObjCheck = h2 | 1;
            look = 0xC0000000u | (chash & 0x3FFFFFFFu);
            changed = 0; // (its contents: never out of date)
        }
        int16_t pa = 0, pb = 0, pc = 0, pd = 0;
        if (affine) {
            unsigned p = ((a1 >> 9) & 0x1F) * 32;
            pa = (int16_t)(gPortOam[p + 6] | (gPortOam[p + 7] << 8));
            pb = (int16_t)(gPortOam[p + 14] | (gPortOam[p + 15] << 8));
            pc = (int16_t)(gPortOam[p + 22] | (gPortOam[p + 23] << 8));
            pd = (int16_t)(gPortOam[p + 30] | (gPortOam[p + 31] << 8));
            uint32_t hsh = 2166136261u; // (FNV-1a of the look and the matrix)
            uint32_t parts[5] = { look | (((a0 >> 9) & 1u) << 20), (uint16_t)pa, (uint16_t)pb, (uint16_t)pc, (uint16_t)pd };
            for (int i = 0; i < 5; i++)
                for (int k2 = 0; k2 < 4; k2++) { hsh ^= (parts[i] >> (k2 * 8)) & 0xFF; hsh *= 16777619u; }
            look = 0x20000000u | (hsh & 0x1FFFFFFFu);
            flags &= ~(GQ_HFLIP | GQ_VFLIP); // (the matrix flips: the bits mean its number)
            // sa3-3ds: its picture, unrotated, on a slot with clear texels
            // around it, the GPU reading it through the matrix: made once
            // while it turns (each angle was a new picture made here, and
            // sent to the GPU: the main menu's turning letters)
            int big = w > h ? w : h, slotSz = 8;
            while (slotSz < big + 2 * GPU_OBJAFF_BORDER)
                slotSz *= 2;
            int objAffOk = objAffFrame && mode != 1;
            for (int sb = 0; objAffOk && sb < semiBoxN; sb++)
                if (x < semiBox[sb][2] && x + boundW > semiBox[sb][0] && y < semiBox[sb][3] && y + boundH > semiBox[sb][1])
                    objAffOk = 0;
            if (objAffOk && slotSz <= 128) {
                int sc = slotSz == 128 ? 4 : slotSz == 64 ? 0 : slotSz == 32 ? 1 : slotSz == 16 ? 2 : 3;
                uint32_t plook = chash ? 0x08000000u | ((unsigned)sc << 24) | (chash & 0xFFFFFFu) // (sa3-3ds: by its contents, above)
                                       : 0x10000000u | ((unsigned)sc << 20) | (GpuObjLook(tileNum, shape, size, color256, palBank, oneD) & 0xFFFFFu);
                int32_t X0 = pa * (-boundW / 2) + pb * (-boundH / 2) + ((w / 2) << 8);
                int32_t Y0 = pc * (-boundW / 2) + pd * (-boundH / 2) + ((h / 2) << 8);
                uint16_t bank = color256 ? 0xFFFF : (uint16_t)palBank;
                int made;
                uint16_t *d = GpuList_ObjAff(x, y, boundW, boundH, flags, GpuKeyObj(prio, n), plook, changed, bank, &made,
                                             slotSz, w, h, X0, Y0, pa, pb, pc, pd);
                if (made < 0) // (no slot of its size free: made the old way)
                    goto objAffOld;
                l->objBanks |= color256 ? 0xFFFF : (uint16_t)(1u << palBank);
                if ((made || d != NULL) && (*gGpuObjCount) - 1 - firstQuad < 128)
                    sObjBankOf[(*gGpuObjCount) - 1 - firstQuad] = bank, sObjSlotOf[(*gGpuObjCount) - 1 - firstQuad] = -1; // (a rotated one's quad: no slot's picture as such)
                if (made)
                    continue;
                if (d == NULL) { l->fallback = (*gGpuObjCount) >= gGpuObjMax ? GPU_WHY_FULL : GPU_WHY_OBJ_FULL; return 0; }
                unsigned bankBase = color256 ? 0 : palBank * 16;
                static uint8_t ppix[64][64];
                for (int ty = 0; ty < h; ty++) {
                    unsigned rowTile = tileNum + (ty >> 3) * rowStride;
                    for (int tx = 0; tx < w; tx += 8)
                        ObjTileRow(rowTile + (tx >> 3) * tileStep, ty, color256, &ppix[ty][tx]);
                }
                int offX = (slotSz - w) / 2, offY = (slotSz - h) / 2;
                int px0, py0, px1, py1; // (only the part sent to the GPU: GpuObjAffPart)
                GpuObjAffPart(slotSz, w, h, &px0, &py0, &px1, &py1);
                for (int row = py0; row < py1; row++) {
                    uint16_t *dr = d + row * GPU_OBJ_W;
                    int ty = row - offY;
                    for (int col = px0; col < px1; col++) {
                        int tx = col - offX;
                        unsigned idx = (ty >= 0 && ty < h && tx >= 0 && tx < w) ? ppix[ty][tx] : 0;
                        dr[col] = idx ? (uint16_t)(bankBase + idx) : TRANSPARENT;
                    }
                }
                continue;
            }
        objAffOld:
            if (boundW > 64 || boundH > 64) {
                if (semiBgs) { l->fallback = GPU_WHY_OBJ_AFFINE; return 0; } // (the semi checks: one quad a sprite)
                int pixReady = 0;
                unsigned bankBase = color256 ? 0 : palBank * 16;
                uint16_t bank = color256 ? 0xFFFF : (uint16_t)palBank;
                l->objBanks |= color256 ? 0xFFFF : (uint16_t)(1u << palBank);
                for (int py0 = 0; py0 < boundH; py0 += 64)
                    for (int px0 = 0; px0 < boundW; px0 += 64) {
                        int pw = boundW - px0 < 64 ? boundW - px0 : 64, ph = boundH - py0 < 64 ? boundH - py0 : 64;
                        if (x + px0 >= sW || x + px0 + pw <= 0 || y + py0 >= lines || y + py0 + ph <= 0)
                            continue; // (this piece not on the screen)
                        uint32_t ph2 = hsh;
                        unsigned piece = (unsigned)((py0 >> 6) * 4 + (px0 >> 6)) + 1;
                        for (int k2 = 0; k2 < 4; k2++) { ph2 ^= (piece >> (k2 * 8)) & 0xFF; ph2 *= 16777619u; }
                        int made;
                        uint16_t *pd2 = GpuList_Obj(x + px0, y + py0, pw, ph, flags, GpuKeyObj(prio, n),
                                                    0x20000000u | (ph2 & 0x1FFFFFFFu), changed, bank, &made);
                        if ((made || pd2 != NULL) && (*gGpuObjCount) - 1 - firstQuad < 128)
                            sObjBankOf[(*gGpuObjCount) - 1 - firstQuad] = bank, sObjSlotOf[(*gGpuObjCount) - 1 - firstQuad] = -1;
                        if (made)
                            continue;
                        if (pd2 == NULL) { l->fallback = (*gGpuObjCount) >= gGpuObjMax ? GPU_WHY_FULL : GPU_WHY_OBJ_FULL; return 0; }
                        static uint8_t bpix[64][64];
                        if (!pixReady) {
                            for (int ty = 0; ty < h; ty++) {
                                unsigned rowTile = tileNum + (ty >> 3) * rowStride;
                                for (int tx = 0; tx < w; tx += 8)
                                    ObjTileRow(rowTile + (tx >> 3) * tileStep, ty, color256, &bpix[ty][tx]);
                            }
                            pixReady = 1;
                        }
                        for (int row = 0; row < ph; row++, pd2 += GPU_OBJ_W) {
                            int cy = py0 + row - boundH / 2;
                            int cx = px0 - boundW / 2;
                            int fx = pa * cx + pb * cy, fy = pc * cx + pd * cy;
                            for (int bx = 0; bx < pw; bx++, fx += pa, fy += pc) {
                                int tx = (fx >> 8) + w / 2, ty = (fy >> 8) + h / 2;
                                unsigned idx = 0;
                                if ((unsigned)tx < (unsigned)w && (unsigned)ty < (unsigned)h)
                                    idx = bpix[ty][tx];
                                pd2[bx] = idx ? (uint16_t)(bankBase + idx) : TRANSPARENT;
                            }
                        }
                    }
                continue;
            }
        }
        uint16_t *dst = GpuList_Obj(x, y, boundW, boundH, flags, GpuKeyObj(prio, n), look, changed,
                                    color256 ? 0xFFFF : (uint16_t)palBank, &made);
        if (semiBgs && (made || dst != NULL)) {
            if (sSemiN == SEMI_MAX) { l->fallback = GPU_WHY_OBJ_SEMI; return 0; }
            sSemiQuad[sSemiN] = (uint16_t)((*gGpuObjCount) - 1);
            sSemiBgs[sSemiN++] = (uint8_t)semiBgs;
        }
        l->objBanks |= color256 ? 0xFFFF : (uint16_t)(1u << palBank);
        if ((*gGpuObjCount) - 1 - firstQuad < 128 && (made || dst != NULL))
            sObjBankOf[(*gGpuObjCount) - 1 - firstQuad] = color256 ? 0xFFFF : (uint16_t)palBank,
            sObjSlotOf[(*gGpuObjCount) - 1 - firstQuad] = (int16_t)gGpuObjLastSlot;
        if (made)
            continue; // (its slot has it)
        if (dst == NULL) { l->fallback = (*gGpuObjCount) >= gGpuObjMax ? GPU_WHY_FULL : GPU_WHY_OBJ_FULL; return 0; }
        unsigned bankBase = color256 ? 0 : palBank * 16; // (colour numbers: the list colours them)
        // Its colour numbers, a tile's row at a time (a texel at a time, the
        // sprites made again each frame (their tiles changed: animation) cost
        // a fifth of describing a frame)
        static uint8_t pix[64][64];
        for (int ty = 0; ty < h; ty++) {
            unsigned rowTile = tileNum + (ty >> 3) * rowStride;
            for (int tx = 0; tx < w; tx += 8)
                ObjTileRow(rowTile + (tx >> 3) * tileStep, ty, color256, &pix[ty][tx]);
        }
        if (affine) {
            for (int row = 0; row < boundH; row++, dst += GPU_OBJ_W) {
                int cy = row - boundH / 2;
                int fx = pa * (-boundW / 2) + pb * cy, fy = pc * (-boundW / 2) + pd * cy;
                for (int bx = 0; bx < boundW; bx++, fx += pa, fy += pc) {
                    int tx = (fx >> 8) + w / 2, ty = (fy >> 8) + h / 2;
                    unsigned idx = 0;
                    if ((unsigned)tx < (unsigned)w && (unsigned)ty < (unsigned)h)
                        idx = pix[ty][tx];
                    dst[bx] = idx ? (uint16_t)(bankBase + idx) : TRANSPARENT;
                }
            }
            continue;
        }
        for (int ty = 0; ty < h; ty++, dst += GPU_OBJ_W)
            for (int tx = 0; tx < w; tx++) {
                unsigned idx = pix[ty][tx];
                dst[tx] = idx ? (uint16_t)(bankBase + idx) : TRANSPARENT;
            }
    }
    gGpuObjCheck = 0; // (sa3-3ds: the copies below: their looks are places, not contents)
    // A blended sprite's shown pixels over another sprite's (one drawn before
    // it: behind): the GBA shows only the front one's pixel there, so it
    // blends with what is under the sprites; the list would draw both, and
    // blend it with the one behind. That one is drawn from a copy of its
    // pixels without those (its own slot, made again each frame it is so).
    int objEnd = (*gGpuObjCount);
    if (anyBlend)
        for (int j = firstQuad; j < objEnd; j++) {
            GpuQuad *b = &l->quads[j];
            uint16_t *dst = NULL;
            // (sa3-3ds: the blended ones in front of it first: its copy known
            // by what it's made of (its slot's picture, theirs and where they
            // are from it), found again while they stay so (made and sent to
            // the GPU each frame: the Settings' panels, as they fly in too)
            static int16_t over[64];
            int overN = 0, byLook = j - firstQuad < 128;
            for (int i = firstQuad; i < objEnd; i++) {
                const GpuQuad *a = &l->quads[i];
                if (i == j || !(a->flags & GQ_BLEND) || (b->key & 1023) < (a->key & 1023)
                    || ((b->key & 1023) == (a->key & 1023) && j > i))
                    continue; // (not a blended one in front of it)
                if (!(b->dx < a->dx + a->w && a->dx < b->dx + b->w && b->dy < a->dy + a->h && a->dy < b->dy + b->h)
                    || !GpuList_ObjOverlap(a, b))
                    continue;
                if (overN == 64) { byLook = 0; break; }
                over[overN++] = (int16_t)i;
                if (i - firstQuad >= 128 || sObjSlotOf[i - firstQuad] < 0)
                    byLook = 0;
            }
            if (overN == 0)
                continue;
            if (byLook && sObjSlotOf[j - firstQuad] < 0)
                byLook = 0;
            uint32_t look = 0x40000000u | (b->key & 1023), changedC = l->frame;
            gGpuObjCheck = 0;
            if (byLook) {
                uint32_t h1 = 2166136261u, h2 = 0x7F4A7C15u;
#define CH(v) do { uint32_t v_ = (uint32_t)(v); h1 = (h1 ^ v_) * 16777619u; h2 = (h2 + v_) * 0xC2B2AE35u; h2 ^= h2 >> 15; } while (0)
                const GpuObjSlot *sb = &gGpuObjSlots[sObjSlotOf[j - firstQuad]];
                CH(sb->look); CH(sb->built); CH(b->sx | (b->sy << 16)); CH(b->w | (b->h << 8) | (b->flags << 16)); CH(sObjBankOf[j - firstQuad]);
                for (int k = 0; k < overN; k++) {
                    const GpuQuad *a = &l->quads[over[k]];
                    const GpuObjSlot *sa = &gGpuObjSlots[sObjSlotOf[over[k] - firstQuad]];
                    CH(sa->look); CH(sa->built); CH(a->w | (a->h << 8) | (a->flags << 16));
                    CH((uint16_t)(a->dx - b->dx) | ((uint32_t)(uint16_t)(a->dy - b->dy) << 16)); CH(a->sx | (a->sy << 16)); CH(a->tex);
                }
#undef CH
                look = 0x40000000u | (h1 & 0x3FFFFFFFu);
                gGpuObjCheck = h2 | 1;
                changedC = 0;
            }
            for (int k = 0; k < overN; k++) {
                const GpuQuad *a = &l->quads[over[k]];
                if (dst == NULL) { // (its copy: a slot of its own)
                    int made;
                    GpuQuad old = *b;
                    dst = GpuList_Obj(b->dx, b->dy, b->w, b->h, b->flags, b->key, look, changedC, sObjBankOf[j - firstQuad], &made);
                    if (dst == NULL && !made) { gGpuObjCheck = 0; l->fallback = (*gGpuObjCount) >= gGpuObjMax ? GPU_WHY_FULL : GPU_WHY_OBJ_FULL; return 0; }
                    b->sx = l->quads[(*gGpuObjCount) - 1].sx; // (the quad drawn where it was, from the copy)
                    b->sy = l->quads[(*gGpuObjCount) - 1].sy;
                    (*gGpuObjCount)--;
                    if (j - firstQuad < 128) // (its picture now the copy's: for those behind it)
                        sObjSlotOf[j - firstQuad] = (int16_t)gGpuObjLastSlot;
                    if (dst == NULL) // (made before: its slot has it)
                        break;
                    for (int ty = 0; ty < b->h; ty++)
                        memcpy(&dst[ty * GPU_OBJ_W], &gGpuObj[old.sy + ty][old.sx], (size_t)b->w * 2);
                }
                int y0 = a->dy > b->dy ? a->dy : b->dy, y1 = a->dy + a->h < b->dy + b->h ? a->dy + a->h : b->dy + b->h;
                int x0 = a->dx > b->dx ? a->dx : b->dx, x1 = a->dx + a->w < b->dx + b->w ? a->dx + a->w : b->dx + b->w;
                for (int y = y0; y < y1; y++) {
                    int ja = y - a->dy, jb = y - b->dy;
                    const uint16_t *ra = gGpuObj[a->sy + ((a->flags & GQ_VFLIP) ? a->h - 1 - ja : ja)];
                    uint16_t *rb = &dst[((b->flags & GQ_VFLIP) ? b->h - 1 - jb : jb) * GPU_OBJ_W];
                    for (int x = x0; x < x1; x++) {
                        int ia = x - a->dx, ib = x - b->dx;
                        if (!(ra[a->sx + ((a->flags & GQ_HFLIP) ? a->w - 1 - ia : ia)] & 0x8000))
                            rb[(b->flags & GQ_HFLIP) ? b->w - 1 - ib : ib] = TRANSPARENT;
                    }
                }
            }
        }
    gGpuObjCheck = 0;
    return 1;
#undef LR16
}

int Ppu_ListObjects(int lines) { return Ppu_ListObjectsRegs(lines, gPortRegs); }

// Whether the sprites can be described apart from the lines (listframe.c):
// not with a semi-transparent one (the lines check those: SemiCovered)
// sa3-3ds: the sprites' rectangles cut to where the view shows them: the
// framed view's GBA screen (unless its sprites are shown past it), the
// letterboxed view's game lines (but the HUD's in the bars). Returns whether
// they fitted (cutting doesn't add any: 1).
int Ppu_ListClipView(void)
{
    GpuList *l = &gGpuList;
    int framedClip = sFramed && (sListRectOn || gPortFramedBg[4] != PORT_FRAME_WRAP);
    if (l->alphaN > 1) {
        // (blended sprites: in pieces where the lines' blending amounts
        // change, each piece with its lines')
        int n = l->quadCount;
        for (int i = 0; i < n; i++) {
            GpuQuad *q = &l->quads[i];
            if (q->tex != GTEX_OBJ || !(q->flags & GQ_BLEND) || q->h <= 0)
                continue;
            GpuQuad whole = *q;
            int y0 = whole.dy < 0 ? 0 : whole.dy, y1 = whole.dy + whole.h > l->h ? l->h : whole.dy + whole.h;
            if (y0 >= y1)
                continue;
            int first = 1;
            for (int a = y0; a < y1;) {
                int b = a + 1;
                while (b < y1 && gListLineAlpha[b] == gListLineAlpha[a])
                    b++;
                GpuQuad *p = q;
                if (!first) {
                    if (l->quadCount >= GPU_MAX_QUADS)
                        return 0;
                    p = &l->quads[l->quadCount++];
                }
                *p = whole;
                // (the first piece from the rectangle's top, the last to its bottom: off the picture too)
                int pa = first ? whole.dy : a, pb = b == y1 ? whole.dy + whole.h : b;
                p->dy = (int16_t)pa;
                p->h = (int16_t)(pb - pa);
                p->sy = (int16_t)((whole.flags & GQ_VFLIP) ? whole.sy + (whole.dy + whole.h) - pb : whole.sy + (pa - whole.dy));
                p->alpha = gListLineAlpha[a];
                first = 0;
                a = b;
            }
        }
    }
    if (!framedClip && !sListBars)
        return 1;
    for (int i = 0; i < l->quadCount; i++) {
        GpuQuad *q = &l->quads[i];
        if ((q->tex != GTEX_OBJ && q->tex != GTEX_OBJAFF) || q->h <= 0)
            continue;
        int x0 = 0, x1 = l->w, y0 = sListOy, y1 = sListOy + sListGameH;
        if (framedClip) {
            x0 = sOx;
            x1 = sOx + GBA_W;
            y1 = sListOy + GBA_H;
        }
        else if (sObjBar[q->key & 127])
            continue;
        int cl = x0 - q->dx, cr = q->dx + q->w - x1, ct = y0 - q->dy, cb = q->dy + q->h - y1;
        if (cl < 0) cl = 0;
        if (cr < 0) cr = 0;
        if (ct < 0) ct = 0;
        if (cb < 0) cb = 0;
        if (cl + cr >= q->w || ct + cb >= q->h) {
            q->h = 0;
            continue;
        }
        if (q->tex == GTEX_OBJ) { // (sa3-3ds: a rotated sprite's: its record has its box)
            q->sx = (int16_t)(q->sx + ((q->flags & GQ_HFLIP) ? cr : cl));
            q->sy = (int16_t)(q->sy + ((q->flags & GQ_VFLIP) ? cb : ct));
        }
        q->dx = (int16_t)(q->dx + cl);
        q->dy = (int16_t)(q->dy + ct);
        q->w = (int16_t)(q->w - cl - cr);
        q->h = (int16_t)(q->h - ct - cb);
    }
    return 1;
}

int Ppu_ListObjectsAsyncOk(const uint8_t *regs)
{
    if (!((regs[1] << 8) & 0x1000))
        return 0; // (none shown: nothing to do anyway)
    for (int k = 0; k < sObjCount; k++) {
        const uint8_t *o = &gPortOam[sObjList[k] * 8];
        if (((o[1] >> 2) & 3) == 1)
            return 0;
    }
    sListSemi = 0; // (as the sprites will find: before the lines read them)
    sSemiN = 0;
    return 1;
}

// sa3-3ds: a line of the letterboxed wide view's bars (port/core/view.c),
// above or below the game's gameH lines: black, with the sprites wholly
// outside the game's lines (the HUD: stage_ui.c) and the screen's fade
// (brightness) on them
void Ppu_RenderObjBarLine(int line, uint16_t *dst, int gameH)
{
    uint16_t dispcnt = R16(0x00);
    uint16_t bldcnt = R16(0x50);
    int effect = (bldcnt >> 6) & 3, evy = R16(0x54) & 0x1F;
    int fade = (bldcnt & 0x10) && (effect == 2 || effect == 3);

    memset(dst, 0, sW * sizeof(uint16_t));
    if ((dispcnt & 0x80) || !(dispcnt & 0x1000))
        return;
    if (evy > 16)
        evy = 16;
    sBarH = gameH;
    RenderObjects(line, dispcnt);
    sBarH = 0;
    sObjDirtyMin = sObjMinX;
    sObjDirtyMax = sObjMaxX;
    for (int x = sObjMinX; x <= sObjMaxX; x++) {
        uint16_t c = sObj.color[x];
        if (c & TRANSPARENT)
            continue;
        if (fade)
            c = (effect == 2) ? Brighten(c, evy) : Darken(c, evy);
        dst[x] = c;
    }
}

