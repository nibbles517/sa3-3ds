// Drawing list (gpulist.h): building it, and drawing it in software.
// (pmd-red-3ds's, for sa3-3ds: without its stereoscopic 3D)

#include <string.h>
#include <stdio.h>
#include "gpulist.h"
#include "bgcache.h"
// sa3-3ds: the water's colours (water_effects.c): the background colours its
// underwater ones were made from, as the game made them (Next) and as they
// are on the screen now (Src: Ok, written there), and its colour
uint16_t gPortWaterNext[256], gPortWaterSrc[256];
int gPortWaterSrcOk;
uint16_t gPortWaterMask;
// sa3-3ds: (ppu_frame.c) the palettes' changes down the screen whose
// colours the renderer's caches haven't made yet
int gPortPalVerDeferred;

// (port/core/port.h's; weak: the renderer's test has none)
void Backend_Log(const char *fmt, ...) __attribute__((weak, format(printf, 1, 2)));

GpuList gGpuList;
// (pmd-red-3ds's palette buffer says each entry's colour before its fade;
// sa3's doesn't: no entry is ever taken as one (gPortPalValue never a
// colour), so the base palette is the palettes as they are)
uint16_t gPortPalBase[512], gPortPalValue[512] = { [0 ... 511] = 0x8000 };
PortPalFade gPortPalFade[512];
uint16_t gGpuStrip[GPU_STRIP_ROWS][GPU_STRIP_W];
uint16_t gGpuObj[GPU_OBJ_H][GPU_OBJ_W];
uint8_t gGpuListAlpha;
uint8_t gGpuListPal;
int gPortPalBands = 1;

const char *const gGpuWhy[GPU_WHY_COUNT] = {
    "none", "blank", "mode", "window", "effect", "obj-change", "obj-affine", "obj-semi", "obj-mosaic", "full", "obj-window", "obj-full", "strip-full", "palette", "vram", "fade-semi", "fade-lines", "fade-obj", "zoom",
};

// Each layer's strip row for its line (the line: sStripLine)
static int sStripRow[5], sStripLine[5]; // (sa3-3ds: 4, the backdrop's: GpuList_BackdropLine)
// Each layer's rectangles its last line described added to or made taller
// (its line: sRecLine), for GpuList_RepeatLine and GpuList_RepeatLayer
#define REC_MAX 512
static uint16_t sRec[5][REC_MAX];
static int sRecN[5], sRecLine[5], sRecOver[5];
// sa3-3ds: repeated lazily: the rectangles' heights (and sDxStamp) are
// those of line sRecPhys, made those of sRecLine (the lines repeated since)
// when the layer is described again or the lines are done (RecMaterialize).
// Repeating a layer was most of describing a line (each of its rectangles
// touched, each line). sRecPhase: the rows of tiles' starts among them
// (bit (sy - dy) & 7), the lines a repeat must look at the next row's
// tiles; sRecNonBg: one isn't a background cache's (never repeated).
static int sRecPhys[5];
static uint8_t sRecPhase[5], sRecNonBg[5];
static inline void Record(int line, int bg, int quad)
{
    if (line != sRecLine[bg]) {
        sRecLine[bg] = line;
        sRecPhys[bg] = line;
        sRecN[bg] = 0;
        sRecOver[bg] = 0;
        sRecPhase[bg] = 0;
        sRecNonBg[bg] = 0;
    }
    const GpuQuad *q = &gGpuList.quads[quad];
    sRecPhase[bg] |= (uint8_t)(1u << ((q->sy - q->dy) & 7));
    sRecNonBg[bg] |= q->tex > GTEX_BG3;
    if (sRecN[bg] < REC_MAX)
        sRec[bg][sRecN[bg]++] = (uint16_t)quad;
    else
        sRecOver[bg] = 1;
}
static uint16_t sDxQuad[5][512];
static uint32_t sDxStamp[5][512];
static void RecMaterialize(int bg)
{
    GpuList *l = &gGpuList;
    int d = sRecLine[bg] - sRecPhys[bg];
    if (d <= 0)
        return;
    for (int i = 0; i < sRecN[bg]; i++) {
        GpuQuad *q = &l->quads[sRec[bg][i]];
        q->h = (int16_t)(q->h + d);
        if (q->dx >= 0 && q->dx < 512 && sDxQuad[bg][q->dx] == sRec[bg][i])
            sDxStamp[bg][q->dx] = l->frame << 10 | (uint32_t)sRecLine[bg];
    }
    sRecPhys[bg] = sRecLine[bg];
}

void GpuList_LinesDone(void)
{
    for (int b = 0; b < 5; b++)
        RecMaterialize(b);
}
// Each layer's rectangles by where they start on the screen (x): the one
// whose last line it is (stamp: the frame << 10 | that line): sDxQuad,
// sDxStamp above

void GpuList_Begin(int w, int h)
{
    GpuList *l = &gGpuList;
    l->w = w;
    l->h = h;
    l->backdrop = 0;
    l->bdSecond = 0;
    l->border = 0;
    l->rect[0] = l->rect[1] = 0;
    l->rect[2] = (int16_t)w;
    l->rect[3] = (int16_t)h;
    l->outside = 0;
    l->eva = 16;
    l->evb = 0;
    l->alphaN = 1;
    l->alphaEva[0] = 16;
    l->alphaEvb[0] = 0;
    gGpuListAlpha = 0;
    l->quadCount = 0;
    l->stripRows = 0;
    l->frame++;
    gGpuObjUsedN = 0;
    l->full = 0;
    l->fallback = 0;
    l->fadeOn = 0;
    l->palette = GPU_PAL_STEADY;
    l->objBanks = 0;
    l->hwFadeOn = 0;
    l->bdNoFade = 0;
    l->noFadeN = 0;
    l->affN = 0;
    l->objAffN = 0;
    l->palLine = h;
    l->backdrop1 = 0;
    l->palSrc[0] = l->palSrc[1] = NULL;
    l->zoom = 0;
    l->stretchBg = 0;
    l->decorOn = 0;
    gGpuListPal = 0;
    for (int b = 0; b < 5; b++) {
        sStripLine[b] = -1;
        sRecLine[b] = -2;
        sRecPhys[b] = -2;
    }
}

// --- sa3-3ds: affine backgrounds ---------------------------------------------------
//
// The plane (gpulist.h: GpuAffPlane) made from VRAM once a frame where its
// map's entries or the tiles they use changed (copies of both kept); the
// rectangles: one per piece of a line, the line before's a line taller
// where it is the same piece and the point moved on by (pb, pd).
GpuAffPlane gGpuAff[2];
static uint8_t sAffIdx[2][GPU_AFF_MAX * GPU_AFF_MAX];
static uint8_t sAffMap[2][(GPU_AFF_MAX / 8) * (GPU_AFF_MAX / 8)];
static uint8_t sAffChr[2][256 * 64];

static void AffCell(GpuAffPlane *p, int i, unsigned charBase, int cx, int cy)
{
    unsigned tile = sAffMap[i][cy * (p->size >> 3) + cx];
    uint8_t *o = &p->idx[(cy * 8) * p->size + cx * 8];
    const uint8_t *src = &sAffChr[i][tile * 64];
    (void)charBase;
    for (int r = 0; r < 8; r++, o += p->size, src += 8)
        memcpy(o, src, 8);
    p->dirty[cy][cx >> 5] |= 1u << (cx & 31);
}

int GpuList_AffPrepare(int i, uint16_t cnt)
{
    GpuList *l = &gGpuList;
    GpuAffPlane *p = &gGpuAff[i];
    if (p->frame == l->frame && p->idx && p->cnt == cnt)
        return 1;
    if (p->frame == l->frame && p->idx) // (its BGxCNT changed down the screen)
        return 0;
    int size = 128 << ((cnt >> 14) & 3), cells = size >> 3;
    unsigned charBase = ((cnt >> 2) & 3) * 0x4000, screenBase = ((cnt >> 8) & 0x1F) * 0x800;
    int whole = !p->idx || p->size != size || ((p->cnt ^ cnt) & 0xFF0C) != 0; // (size, map or tiles' place)
    p->idx = sAffIdx[i];
    p->size = size;
    p->wrap = (cnt >> 13) & 1;
    p->cnt = cnt;
    p->frame = l->frame;
    // The tiles that changed (as many as the map can name: 256)
    static uint8_t tileCh[256];
    const uint8_t *vram = (const uint8_t *)gPortVram;
    int anyTile = 0;
    for (int t = 0; t < 256; t++) {
        unsigned a = charBase + (unsigned)t * 64;
        uint8_t tmp[64];
        const uint8_t *src = tmp;
        if (a + 64 <= 0x10000)
            src = &vram[a];
        else
            for (int k = 0; k < 64; k++)
                tmp[k] = a + k < 0x10000 ? vram[a + k] : 0;
        tileCh[t] = whole || memcmp(&sAffChr[i][t * 64], src, 64) != 0;
        if (tileCh[t]) {
            memcpy(&sAffChr[i][t * 64], src, 64);
            anyTile = 1;
        }
    }
    if (whole) {
        memset(p->dirty, 0, sizeof(p->dirty));
        p->all = 1;
    }
    for (int cy = 0; cy < cells; cy++) {
        // (sa3-3ds: a row of the map unchanged, and no tile changed: nothing
        // to do there; the Special Stage's floor: 128 rows of 128, every frame)
        unsigned rowOff = screenBase + (unsigned)(cy * cells);
        if (!whole && !anyTile && rowOff + (unsigned)cells <= 0x10000
            && memcmp(&sAffMap[i][cy * cells], &vram[rowOff], (size_t)cells) == 0)
            continue;
        for (int cx = 0; cx < cells; cx++) {
            unsigned off = screenBase + (unsigned)(cy * cells + cx);
            uint8_t e = off < 0x10000 ? vram[off] : 0;
            uint8_t *m = &sAffMap[i][cy * cells + cx];
            if (whole || *m != e || (anyTile && tileCh[e])) {
                *m = e;
                AffCell(p, i, charBase, cx, cy);
            }
        }
    }
    return 1;
}

static uint16_t sAffPrev[2][64], sAffCur[2][64];
static int sAffPrevN[2], sAffCurN[2], sAffLine[2] = { -2, -2 };
static uint32_t sAffFrame[2];

static void AffLineStart(int i, int line)
{
    GpuList *l = &gGpuList;
    if (sAffFrame[i] != l->frame) {
        sAffFrame[i] = l->frame;
        sAffLine[i] = -2;
        sAffCurN[i] = 0;
    }
    if (sAffLine[i] == line)
        return;
    if (sAffLine[i] == line - 1) {
        memcpy(sAffPrev[i], sAffCur[i], sizeof(sAffCur[i][0]) * (size_t)sAffCurN[i]);
        sAffPrevN[i] = sAffCurN[i];
    }
    else
        sAffPrevN[i] = 0;
    sAffCurN[i] = 0;
    sAffLine[i] = line;
}

void GpuList_AffLine(int line, int i, uint16_t key, int flags, int xa, int xb, int32_t x, int32_t y,
                     int16_t pa, int16_t pb, int16_t pc, int16_t pd)
{
    GpuList *l = &gGpuList;
    if (xb <= xa)
        return;
    if (gGpuListPal) { // (sa3-3ds: an affine plane's texture has the first palettes' colours only)
        l->full = 3;
        return;
    }
    AffLineStart(i, line);
    for (int k = 0; k < sAffPrevN[i]; k++) {
        GpuQuad *q = &l->quads[sAffPrev[i][k]];
        const GpuAffQuad *a = &l->aff[q->sx];
        if (q->dy + q->h == line && q->dx == xa && q->w == xb - xa && q->key == key && q->flags == flags
            && q->alpha == gGpuListAlpha
            && a->pa == pa && a->pb == pb && a->pc == pc && a->pd == pd
            && a->x + (int32_t)pb * q->h == x && a->y + (int32_t)pd * q->h == y) {
            q->h++;
            if (sAffCurN[i] < 64)
                sAffCur[i][sAffCurN[i]++] = sAffPrev[i][k];
            return;
        }
    }
    if (l->quadCount >= GPU_MAX_QUADS || l->affN >= GPU_MAX_AFF) {
        l->full = 1;
        return;
    }
    GpuAffQuad *a = &l->aff[l->affN];
    a->x = x; a->y = y; a->pa = pa; a->pb = pb; a->pc = pc; a->pd = pd;
    GpuQuad *q = &l->quads[l->quadCount];
    q->alpha = gGpuListAlpha;
    q->tex = (uint8_t)(GTEX_AFF2 + i);
    q->pal = 0;
    q->flags = (uint8_t)flags;
    q->key = key;
    q->dx = (int16_t)xa;
    q->dy = (int16_t)line;
    q->w = (int16_t)(xb - xa);
    q->h = 1;
    q->sx = (int16_t)l->affN++;
    q->sy = 0;
    if (sAffCurN[i] < 64)
        sAffCur[i][sAffCurN[i]++] = (uint16_t)l->quadCount;
    l->quadCount++;
}

void GpuList_AffRepeat(int line)
{
    GpuList *l = &gGpuList;
    for (int i = 0; i < 2; i++) {
        if (sAffFrame[i] != l->frame || sAffLine[i] != line - 1)
            continue;
        AffLineStart(i, line);
        for (int k = 0; k < sAffPrevN[i]; k++) {
            l->quads[sAffPrev[i][k]].h++;
            sAffCur[i][sAffCurN[i]++] = sAffPrev[i][k];
        }
    }
}

// sa3-3ds: a part of a line left unfaded (gpulist.h: noFade), the line
// before's rectangle made taller where it is the same part (the
// rectangles reaching the line before: sNfPrev; this line's: sNfCur)
static uint16_t sNfPrev[64], sNfCur[64];
static int sNfPrevN, sNfCurN, sNfLine = -2;

static void NoFadeLineStart(int line)
{
    if (sNfLine == line)
        return;
    if (sNfLine == line - 1 && gGpuList.noFadeN) {
        memcpy(sNfPrev, sNfCur, sizeof(sNfCur[0]) * (size_t)sNfCurN);
        sNfPrevN = sNfCurN;
    }
    else
        sNfPrevN = 0;
    sNfCurN = 0;
    sNfLine = line;
}

int GpuList_NoFadeLine(int line, int x0, int x1, int all)
{
    GpuList *l = &gGpuList;
    if (!l->noFadeN)
        sNfLine = -2; // (a new frame)
    NoFadeLineStart(line);
    if (sNfCurN == (int)(sizeof(sNfCur) / sizeof(sNfCur[0])))
        return 0;
    for (int k = 0; k < sNfPrevN; k++) {
        int i = sNfPrev[k];
        if (l->noFade[i].y1 == line && l->noFade[i].x0 == x0 && l->noFade[i].x1 == x1 && l->noFade[i].all == all) {
            l->noFade[i].y1 = (int16_t)(line + 1);
            sNfCur[sNfCurN++] = (uint16_t)i;
            return 1;
        }
    }
    if (l->noFadeN == GPU_MAX_NOFADE)
        return 0;
    l->noFade[l->noFadeN].x0 = (int16_t)x0;
    l->noFade[l->noFadeN].x1 = (int16_t)x1;
    l->noFade[l->noFadeN].y0 = (int16_t)line;
    l->noFade[l->noFadeN].y1 = (int16_t)(line + 1);
    l->noFade[l->noFadeN].all = (int16_t)all;
    sNfCur[sNfCurN++] = (uint16_t)l->noFadeN++;
    return 1;
}

// ... and all of the line before's, the line repeating it
void GpuList_NoFadeRepeat(int line)
{
    GpuList *l = &gGpuList;
    if (!l->noFadeN || sNfLine != line - 1)
        return;
    NoFadeLineStart(line);
    for (int k = 0; k < sNfPrevN; k++) {
        l->noFade[sNfPrev[k]].y1 = (int16_t)(line + 1);
        sNfCur[sNfCurN++] = sNfPrev[k];
    }
}

// Adds a rectangle one line tall, or makes one of the line before's taller
static void Add(int line, int bg, int tex, uint16_t key, int flags, int dx, int w, int sx, int sy)
{
    GpuList *l = &gGpuList;
    RecMaterialize(bg); // (sa3-3ds: its repeated lines' heights, for the look below)
    // The rectangle of the line before at the same screen x (a piece can
    // only continue one that starts where it starts): one look, instead of
    // searching the line before's (a dungeon's lines, cut in many pieces by
    // the light's window and most not continuing one, took a fifth of the
    // time describing a frame, searching)
    if (dx >= 0 && dx < 512 && sDxStamp[bg][dx] == (l->frame << 10 | (uint32_t)(line - 1))) {
        GpuQuad *q = &l->quads[sDxQuad[bg][dx]];
        if (q->sx == sx && q->w == w && q->tex == tex && q->key == key && q->flags == flags && q->dy + q->h == line
            && q->sy + q->h == sy && q->alpha == gGpuListAlpha && q->pal == gGpuListPal) {
            q->h++;
            sDxStamp[bg][dx] = l->frame << 10 | (uint32_t)line;
            Record(line, bg, sDxQuad[bg][dx]);
            return;
        }
    }
    if (l->quadCount >= GPU_MAX_QUADS) {
        l->full = 1;
        return;
    }
    if (gGpuListPal && tex <= GTEX_BG3 && !gBgCache[tex].indexOk) {
        l->full = 3; // (sa3-3ds: its pixels have the first palettes' colours, no colour numbers to colour again)
        return;
    }
    GpuQuad *q = &l->quads[l->quadCount];
    q->alpha = gGpuListAlpha;
    q->pal = gGpuListPal;
    q->tex = (uint8_t)tex;
    q->flags = (uint8_t)flags;
    q->key = key;
    q->dx = (int16_t)dx;
    q->dy = (int16_t)line;
    q->w = (int16_t)w;
    q->h = 1;
    q->sx = (int16_t)sx;
    q->sy = (int16_t)sy;
    if (dx >= 0 && dx < 512) {
        sDxQuad[bg][dx] = (uint16_t)l->quadCount;
        sDxStamp[bg][dx] = l->frame << 10 | (uint32_t)line;
    }
    Record(line, bg, l->quadCount);
    l->quadCount++;
}

// Whether tiles tx0..tx1 of row ty of cache c are still to be decoded
static int GpuList_RowTodo(const BgCache *c, int ty, int tx0, int tx1)
{
    for (int w = tx0 >> 5; w <= tx1 >> 5; w++) {
        uint32_t range = ~0u;
        if (w == tx0 >> 5) range &= ~0u << (tx0 & 31);
        if (w == tx1 >> 5 && (tx1 & 31) != 31) range &= (2u << (tx1 & 31)) - 1;
        if (c->todo[ty][w] & range)
            return 1;
    }
    return 0;
}

// Whether layer bg's rectangles of the line before can each be a line
// taller: a background's pieces ending on the line before, whose next row
// is in the same row of tiles (decoded with the one before), or in the next
// one already decoded (the map's row past the cache's bottom: not, the line
// wraps to its top). (Describing a line again at each row of tiles was most
// of describing a frame: a scrolled background's rows of tiles don't start
// where the screen's do.)
static int CanRepeat(int line, int bg)
{
    GpuList *l = &gGpuList;
    if (sRecLine[bg] != line - 1)
        return 1; // (nothing on the line before)
    if (sRecOver[bg] || sRecNonBg[bg])
        return 0;
    if (sRecN[bg] && l->quads[sRec[bg][0]].pal != gGpuListPal)
        return 0; // (sa3-3ds: the palettes changed: this line's rectangles are new)
    if (!((sRecPhase[bg] >> ((-line) & 7)) & 1))
        return 1; // (sa3-3ds: none starts a row of tiles on this line)
    for (int i = 0; i < sRecN[bg]; i++) {
        const GpuQuad *q = &l->quads[sRec[bg][i]];
        int y2 = q->sy + (line - q->dy); // (its row on this line: its height lags, RecMaterialize)
        if ((y2 & 7) == 0) {
            const BgCache *c = &gBgCache[q->tex - GTEX_BG0];
            if (y2 >= c->tilesH * 8 || GpuList_RowTodo(c, y2 >> 3, q->sx >> 3, (q->sx + GpuQuadTexW(q) - 1) >> 3))
                return 0;
        }
    }
    return 1;
}

static void Repeat(int line, int bg)
{
    if (sRecLine[bg] != line - 1)
        return;
    sRecLine[bg] = line; // (the heights later: RecMaterialize)
}

// The line before again, a row further down: all its layers (or none)
int GpuList_RepeatLine(int line)
{
    for (int b = 0; b < 5; b++)
        if (!CanRepeat(line, b))
            return 0;
    for (int b = 0; b < 5; b++)
        Repeat(line, b);
    return 1;
}

// ... one layer's (the others' registers changed: a layer scrolled line by
// line, as Route 99's buildings, needn't describe the others again)
int GpuList_RepeatLayer(int line, int bg)
{
    if (sRecLine[bg] != line - 1 || !CanRepeat(line, bg))
        return 0;
    Repeat(line, bg);
    return 1;
}

void GpuList_BgLine(int line, int bg, uint16_t key, int flags, int y, int x0, int wPx, int xa, int xb)
{
    int x = x0;
    for (int sx = xa; sx < xb;) {
        int n = wPx - x;
        if (n > xb - sx) n = xb - sx;
        Add(line, bg, GTEX_BG0 + bg, key, flags, sx, n, x, y);
        sx += n;
        x = 0;
    }
}

void GpuList_BgStretch(int line, int bg, uint16_t key, int flags, int y, int x0, int xa, int xb)
{
    if (xb > xa)
        Add(line, bg, GTEX_BG0 + bg, key, flags | GQ_STRETCH, xa, xb - xa, x0, y);
}

// sa3-3ds: the backdrop in its colour as it is, xa..xb of the line, behind
// everything: where the windows leave the brightening or darkening out (the
// list's backdrop is faded)
void GpuList_BackdropLine(int line, uint16_t color, int xa, int xb)
{
    static uint16_t row[GPU_STRIP_W];
    static uint16_t rowColor = 0xFFFF;
    if (rowColor != color) {
        for (int x = 0; x < GPU_STRIP_W; x++)
            row[x] = color;
        rowColor = color;
    }
    GpuList_StripLine(line, 4, 1023, GQ_PREFADED, row, xa, xb);
}

void GpuList_StripLine(int line, int bg, uint16_t key, int flags, const uint16_t *px, int xa, int xb)
{
    GpuList *l = &gGpuList;
    if (xb <= xa)
        return;
    if (gGpuListPal && gPortPalVerDeferred) { // (sa3-3ds: the renderer's colours for the second palettes not made: drawn there)
        l->full = 3;
        return;
    }
    // One strip row per layer and line (each of its pieces at its own x)
    int row = sStripLine[bg] == line ? sStripRow[bg] : -1;
    if (row < 0) {
        if (l->stripRows >= GPU_STRIP_ROWS) {
            l->full = 2;
            return;
        }
        row = l->stripRows++;
        sStripLine[bg] = line;
        sStripRow[bg] = row;
    }
    memcpy(&gGpuStrip[row][xa], &px[xa], (xb - xa) * sizeof(uint16_t));
    Add(line, bg, GTEX_STRIP, key, flags, xa, xb - xa, xa, row);
}

// The sprite slots: class c (64, 32, 16, 8 pixels) takes a quarter of the
// texture (sa3-3ds: 1024 x 512): 64s at (0,0) 512 x 256, 32s at (512,0)
// 512 x 256, 16s at (0,256) 256 x 256, 8s at (256,256) 256 x 256, 128s at
// (512,256) 512 x 256; its slots in rows of the part's width / size.
GpuObjSlot gGpuObjSlots[GPU_OBJ_SLOTS];
uint16_t gGpuObjUsed[GPU_OBJ_SLOTS];
int gGpuObjUsedN;
uint32_t gGpuObjCheck;
static const int sClassFirst[5] = { 0, 32, 160, 416, 1440 }, sClassCount[5] = { 32, 128, 256, 1024, 8 };
static const int sClassSize[5] = { 64, 32, 16, 8, 128 }, sClassX[5] = { 0, 512, 0, 256, 512 }, sClassY[5] = { 0, 0, 256, 256, 256 };
static const int sClassW[5] = { 512, 512, 256, 256, 512 };
// A hash of looks to slots (index + 1; stale ones are skipped by comparing
// the look); made again when too full of stale ones
#define OBJ_HASH 4096
static uint16_t sObjHash[OBJ_HASH];
static int sObjHashAdds;

static unsigned ObjHashOf(uint32_t look)
{
    return (look * 2654435761u) >> 20; // (12 bits)
}

static void ObjHashAdd(uint32_t look, int slot)
{
    if (++sObjHashAdds > OBJ_HASH / 2) { // remade from the slots
        memset(sObjHash, 0, sizeof(sObjHash));
        sObjHashAdds = 1;
        for (int i = 0; i < GPU_OBJ_SLOTS; i++)
            if (gGpuObjSlots[i].look && i != slot) {
                unsigned h = ObjHashOf(gGpuObjSlots[i].look);
                while (sObjHash[h]) h = (h + 1) & (OBJ_HASH - 1);
                sObjHash[h] = (uint16_t)(i + 1);
                sObjHashAdds++;
            }
    }
    unsigned h = ObjHashOf(look);
    while (sObjHash[h]) h = (h + 1) & (OBJ_HASH - 1);
    sObjHash[h] = (uint16_t)(slot + 1);
}

static int ObjFind(uint32_t look)
{
    for (unsigned h = ObjHashOf(look); sObjHash[h]; h = (h + 1) & (OBJ_HASH - 1)) {
        int i = sObjHash[h] - 1;
        if (gGpuObjSlots[i].look == look)
            return i;
    }
    return -1;
}

uint32_t gGpuObjTileChanged[1024];
static uint32_t sObjVram[1024][8]; // (the copy)

int SameBlocks(const uint32_t *a, const uint32_t *b, int n); // (bgcache.c: the 3DS's with ldm)

void GpuList_ObjTiles(const uint8_t *objVram)
{
    // (sa3-3ds: the runs of tiles the same skipped as the background
    // cache's VRAM is, 8 words a step: most frames few tiles change)
    const uint32_t *v = (const uint32_t *)objVram;
    for (int t = 0; t < 1024;) {
        t += SameBlocks(sObjVram[t], v + t * 8, 1024 - t);
        if (t >= 1024)
            break;
        memcpy(sObjVram[t], v + t * 8, 32);
        gGpuObjTileChanged[t] = gGpuList.frame;
        t++;
    }
}

// sa3-3ds: a stretched background (gpulist.h: stretchBg): the first of the
// n pixels whose middles are at or past its texel k of m: the pixel X shows
// texel floor((2X + 1) * m / 2n), as the GPU's nearest texel
static int StretchFirst(int k, int n, int m)
{
    int a = 2 * k * n - m, b = 2 * m;
    return a >= 0 ? (a + b - 1) / b : -((-a) / b);
}

// Whether sprite rectangles a and b (quads of the sprite texture) have a
// shown pixel in the same place: the GBA shows one sprite's pixel there (the
// front one's), the list draws both (a blended one over the other would blend
// with it, not with what is under the sprites).
int GpuList_ObjOverlap(const GpuQuad *a, const GpuQuad *b)
{
    int x0 = a->dx > b->dx ? a->dx : b->dx, x1 = a->dx + a->w < b->dx + b->w ? a->dx + a->w : b->dx + b->w;
    int y0 = a->dy > b->dy ? a->dy : b->dy, y1 = a->dy + a->h < b->dy + b->h ? a->dy + a->h : b->dy + b->h;
    for (int y = y0; y < y1; y++) {
        int ja = y - a->dy, jb = y - b->dy;
        const uint16_t *ra = gGpuObj[a->sy + ((a->flags & GQ_VFLIP) ? a->h - 1 - ja : ja)];
        const uint16_t *rb = gGpuObj[b->sy + ((b->flags & GQ_VFLIP) ? b->h - 1 - jb : jb)];
        for (int x = x0; x < x1; x++) {
            int ia = x - a->dx, ib = x - b->dx;
            if (!(ra[a->sx + ((a->flags & GQ_HFLIP) ? a->w - 1 - ia : ia)] & 0x8000)
                && !(rb[b->sx + ((b->flags & GQ_HFLIP) ? b->w - 1 - ib : ib)] & 0x8000))
                return 1;
        }
    }
    return 0;
}

// Where GpuList_Obj adds the sprites' rectangles: the list's end, or (the
// sprites described on the other core while the lines are: ppu_frame.c)
// the list's first gGpuObjMax, the lines' after them
int *gGpuObjCount = &gGpuList.quadCount;
int gGpuObjMax = GPU_MAX_QUADS;

// (the slot GpuList_Obj last gave pixels to make: GpuList_ObjForget)
static int sObjLastMade = -1;
int gGpuObjLastSlot = -1; // (sa3-3ds: the slot GpuList_Obj or GpuList_ObjAff last gave a quad)

// The slot for a look of size class c (found, else a free one, else the one
// shown longest ago, not this frame): its index, -1 none; *build: whether
// its pixels are to be made
static int ObjSlot(int c, uint32_t look, uint32_t changed, int w, int h, int *build)
{
    GpuList *l = &gGpuList;
    int slot = ObjFind(look);
    if (slot >= 0 && (slot < sClassFirst[c] || slot >= sClassFirst[c] + sClassCount[c])) {
        // Its slot is another size's: a blended sprite's copy (its look is
        // its place in front, not its size), the place's sprite now larger.
        // Made in it, it ran over the slots beside it, whose sprites then
        // showed others' pixels (until their tiles next changed). A slot
        // of its own size instead.
        static int sLogged;
        if (sLogged++ < 20 && Backend_Log)
            Backend_Log("gpu-list: sprite %08lx in a slot of another size (%dx%d)", (unsigned long)look, w, h);
#ifndef GPU_OBJ_SIZE_BUG
        gGpuObjSlots[slot].look = 0;
        slot = -1;
#endif
    }
    if (slot >= 0 && gGpuObjSlots[slot].check != gGpuObjCheck) { // (sa3-3ds: a content look's hash met another's)
        gGpuObjSlots[slot].look = 0;
        slot = -1;
    }
    *build = slot < 0 || changed > gGpuObjSlots[slot].built;
    if (slot < 0) { // a slot of its class: a free one, else the one shown longest ago (not this frame)
        uint32_t oldest = 0xFFFFFFFF;
        for (int i = sClassFirst[c]; i < sClassFirst[c] + sClassCount[c]; i++) {
            GpuObjSlot *s = &gGpuObjSlots[i];
            if (!s->look) { slot = i; break; }
            if (s->used != l->frame && s->used < oldest) { oldest = s->used; slot = i; }
        }
        if (slot < 0)
            return -1;
        GpuObjSlot *s = &gGpuObjSlots[slot];
        int k = slot - sClassFirst[c], perRow = sClassW[c] / sClassSize[c];
        s->look = look;
        s->check = gGpuObjCheck;
        s->x = (uint16_t)(sClassX[c] + (k % perRow) * sClassSize[c]);
        s->y = (uint16_t)(sClassY[c] + (k / perRow) * sClassSize[c]);
        ObjHashAdd(look, slot);
    }
    return slot;
}

uint16_t *GpuList_Obj(int x, int y, int w, int h, int flags, uint16_t key, uint32_t look, uint32_t changed,
                      uint16_t bank, int *made)
{
    GpuList *l = &gGpuList;
    *made = 0;
    if (*gGpuObjCount >= gGpuObjMax) {
        l->full = 1;
        return NULL;
    }
    int big = w > h ? w : h, c = big > 32 ? 0 : big > 16 ? 1 : big > 8 ? 2 : 3;
    int build;
    int slot = ObjSlot(c, look, changed, w, h, &build);
    if (slot < 0) {
        l->full = 1;
        return NULL;
    }
    GpuObjSlot *s = &gGpuObjSlots[slot];
    gGpuObjLastSlot = slot;
    if (s->used != l->frame)
        gGpuObjUsed[gGpuObjUsedN++] = (uint16_t)slot;
    s->used = l->frame;
    s->w = (uint16_t)w;
    s->h = (uint16_t)h;
    s->ux = s->uy = 0;
    s->bank = bank;
    GpuQuad *q = &l->quads[(*gGpuObjCount)++];
    q->tex = GTEX_OBJ;
    q->alpha = 0; // (sa3-3ds: the lines' later, Ppu_ListClipView)
    q->pal = 0; // (... their palettes: GpuList_PalSplit)
    q->flags = (uint8_t)flags;
    q->key = key;
    q->dx = (int16_t)x;
    q->dy = (int16_t)y;
    q->w = (int16_t)w;
    q->h = (int16_t)h;
    q->sx = (int16_t)s->x;
    q->sy = (int16_t)s->y;
    if (!build) {
        *made = 1;
        return NULL;
    }
    s->built = l->frame;
    s->gpuDirty = 3; // (sa3-3ds: both the backend's textures: bit 1 the second palettes')
    sObjLastMade = slot;
    return &gGpuObj[s->y][s->x];
}

uint16_t *GpuList_ObjAff(int x, int y, int bw, int bh, int flags, uint16_t key, uint32_t look, uint32_t changed,
                         uint16_t bank, int *made, int size, int w, int h, int32_t X0, int32_t Y0,
                         int16_t pa, int16_t pb, int16_t pc, int16_t pd)
{
    GpuList *l = &gGpuList;
    *made = 0;
    if (*gGpuObjCount >= gGpuObjMax || l->objAffN >= GPU_MAX_OBJAFF) {
        l->full = 1;
        return NULL;
    }
    int c = size > 64 ? 4 : size > 32 ? 0 : size > 16 ? 1 : size > 8 ? 2 : 3;
    int build;
    int slot = ObjSlot(c, look, changed, size, size, &build);
    if (slot < 0) {
        *made = -1;
        return NULL;
    }
    GpuObjSlot *s = &gGpuObjSlots[slot];
    gGpuObjLastSlot = slot;
    if (s->used != l->frame)
        gGpuObjUsed[gGpuObjUsedN++] = (uint16_t)slot;
    s->used = l->frame;
    { // (sa3-3ds: only the picture and its border sent: GpuObjAffPart)
        int x0, y0, x1, y1;
        GpuObjAffPart(size, w, h, &x0, &y0, &x1, &y1);
        s->ux = (uint8_t)x0;
        s->uy = (uint8_t)y0;
        s->w = (uint16_t)(x1 - x0);
        s->h = (uint16_t)(y1 - y0);
    }
    s->bank = bank;
    GpuObjAff *a = &l->objAff[l->objAffN];
    a->x = X0; a->y = Y0;
    a->pa = pa; a->pb = pb; a->pc = pc; a->pd = pd;
    a->ox = (int16_t)x; a->oy = (int16_t)y;
    a->tu = (uint16_t)(s->x + (size - w) / 2);
    a->tv = (uint16_t)(s->y + (size - h) / 2);
    a->w = (uint8_t)w; a->h = (uint8_t)h;
    GpuQuad *q = &l->quads[(*gGpuObjCount)++];
    q->tex = GTEX_OBJAFF;
    q->alpha = 0;
    q->pal = 0;
    q->flags = (uint8_t)(flags & ~(GQ_HFLIP | GQ_VFLIP));
    q->key = key;
    q->dx = (int16_t)x;
    q->dy = (int16_t)y;
    q->w = (int16_t)bw;
    q->h = (int16_t)bh;
    q->sx = (int16_t)l->objAffN++;
    q->sy = 0;
    if (!build) {
        *made = 1;
        return NULL;
    }
    s->built = l->frame;
    s->gpuDirty = 3; // (sa3-3ds: both the backend's textures: bit 1 the second palettes')
    sObjLastMade = slot;
    return &gGpuObj[s->y][s->x];
}

void GpuList_ObjForget(void)
{
    if (sObjLastMade >= 0)
        gGpuObjSlots[sObjLastMade].look = 0; // (free: its look made again when next shown)
    sObjLastMade = -1;
}

// The base palette and the fade: every entry the frame shows (the palette
// banks its background tiles and sprites use, and the backdrop) the same fade
// of its own colour, or black staying black under a darkening
static const PortPalFade sNoFade = { 256, { 0, 0, 0 }, { 0, 0, 0 } };

static int IsNoFade(const PortPalFade *f)
{
    return f->mul >= 256 && !f->add[0] && !f->add[1] && !f->add[2];
}

// The BG palette banks the frame's background rectangles show
static unsigned BgBanksUsed(const GpuList *l)
{
    unsigned banks = 1; // (the backdrop: entry 0)
    for (int i = 0; i < l->quadCount && banks != 0xFFFF; i++) {
        const GpuQuad *q = &l->quads[i];
        if (q->tex == GTEX_AFF2 || q->tex == GTEX_AFF3)
            return 0xFFFF; // (sa3-3ds: 256 colours)
        if (q->tex > GTEX_BG3)
            continue;
        const BgCache *c = &gBgCache[q->tex];
        if (!c->indexOk)
            continue; // (drawn as they are: GQ_PREFADED)
        if (c->color256)
            return 0xFFFF;
        for (int ty = q->sy >> 3; ty <= (q->sy + q->h - 1) >> 3; ty++)
            for (int tx = q->sx >> 3; tx <= (q->sx + GpuQuadTexW(q) - 1) >> 3; tx++) {
                unsigned bank = c->entry[ty * 64 + tx] >> 12, w = tx >> 5;
                uint32_t bit = 1u << (tx & 31);
                if ((banks >> bank) & 1)
                    continue;
                for (int r = 0; r < 8; r++) // (a tile with no opaque pixel shows no colour)
                    if (c->any[ty * 8 + r][w] & bit) {
                        banks |= 1u << bank;
                        break;
                    }
            }
    }
    return banks;
}

static int SameFade(const PortPalFade *a, const PortPalFade *b)
{
    return a->mul == b->mul && a->add[0] == b->add[0] && a->add[1] == b->add[1] && a->add[2] == b->add[2];
}

// Whether the frame shows a pixel of an odd entry: the backdrop, a shown
// background tile's opaque pixels (of the banks with odd entries), a sprite's
static int OddShown(const GpuList *l, const uint8_t *odd, uint32_t oddBanks)
{
    if (odd[0])
        return 1;
    for (int i = 0; i < l->quadCount; i++) {
        const GpuQuad *q = &l->quads[i];
        if (q->tex == GTEX_AFF2 || q->tex == GTEX_AFF3)
            return 1; // (sa3-3ds: an affine plane: taken as showing them)
        if (q->tex <= GTEX_BG3) {
            const BgCache *c = &gBgCache[q->tex];
            if (!c->indexOk)
                continue; // (drawn as they are: GQ_PREFADED)
            for (int ty = q->sy >> 3; ty <= (q->sy + q->h - 1) >> 3; ty++)
                for (int tx = q->sx >> 3; tx <= (q->sx + GpuQuadTexW(q) - 1) >> 3; tx++) {
                    if (!c->color256 && !((oddBanks >> (c->entry[ty * 64 + tx] >> 12)) & 1))
                        continue;
                    const uint16_t *px = &c->px[ty * 8 * BGC_STRIDE + tx * 8];
                    const uint8_t *idx = &c->idx[ty * 8 * BGC_STRIDE + tx * 8];
                    for (int r = 0; r < 8; r++, px += BGC_STRIDE, idx += BGC_STRIDE)
                        for (int x = 0; x < 8; x++)
                            if (!(px[x] & 0x8000) && odd[idx[x]] && (c->color256 || idx[x] != 0x10))
                                return 1;
                }
        }
        else if (q->tex == GTEX_OBJAFF && (oddBanks >> 16)) { // (sa3-3ds: its picture)
            const GpuObjAff *a = &l->objAff[q->sx];
            for (int j = 0; j < a->h; j++)
                for (int x = 0; x < a->w; x++) {
                    uint16_t n = gGpuObj[a->tv + j][a->tu + x];
                    if (!(n & 0x8000) && odd[256 + n])
                        return 1;
                }
        }
        else if (q->tex == GTEX_OBJ && (oddBanks >> 16)) {
            for (int j = 0; j < q->h; j++)
                for (int x = 0; x < q->w; x++) {
                    uint16_t n = gGpuObj[q->sy + j][q->sx + x];
                    if (!(n & 0x8000) && odd[256 + n])
                        return 1;
                }
        }
    }
    return 0;
}

// sa3-3ds: the sprites (described for the whole frame) cut at palLine: the
// part below it a rectangle of its own, coloured from the second palettes.
// In one pass, each second part right after its first (a key's rectangles
// are drawn in the order they're in: blended copies of a sprite overlap).
int GpuList_PalSplit(void)
{
    GpuList *l = &gGpuList;
    static GpuQuad out[GPU_MAX_QUADS];
    int L = l->palLine, n = 0;
    if (L >= l->h)
        return 1;
    for (int i = 0; i < l->quadCount; i++) {
        GpuQuad q = l->quads[i];
        if ((q.tex != GTEX_OBJ && q.tex != GTEX_OBJAFF) || q.h <= 0 || q.dy + q.h <= L) {
            out[n++] = q;
            continue;
        }
        if (q.dy >= L) {
            q.pal = 1;
            out[n++] = q;
            continue;
        }
        if (n + 2 > GPU_MAX_QUADS)
            return 0;
        GpuQuad top = q, bottom = q;
        int h1 = L - q.dy;
        top.h = (int16_t)h1;
        bottom.dy = (int16_t)L;
        bottom.h = (int16_t)(q.h - h1);
        bottom.pal = 1;
        if (q.tex == GTEX_OBJ) { // (a rotated sprite's rows: from its record and dy)
            if (q.flags & GQ_VFLIP)
                top.sy = (int16_t)(q.sy + q.h - h1);
            else
                bottom.sy = (int16_t)(q.sy + h1);
        }
        out[n++] = top;
        out[n++] = bottom;
    }
    memcpy(l->quads, out, (size_t)n * sizeof(GpuQuad));
    l->quadCount = n;
    return 1;
}

// sa3-3ds: the game's underwater colour of c (water_effects.c's
// WATER_MASK_PALETTE_CHUNK, a colour at a time)
static inline uint16_t WaterColor(uint16_t c, uint16_t m)
{
    uint32_t t = (uint32_t)c;
    return (uint16_t)((((t & 0x7BDE) + (((t & 0x739C) + (m & 0x739C)) >> 1)) >> 1) & 0x7FFF);
}

// sa3-3ds: whether background colours p (1-255) are the water's of src
static int IsWaterOf(const uint16_t *p, const uint16_t *src, uint16_t m)
{
    for (int i = 1; i < 256; i++)
        if ((p[i] & 0x7FFF) != WaterColor(src[i] & 0x7FFF, m))
            return 0;
    return 1;
}

// sa3-3ds: (gpulist.h: tint) band k's backgrounds from colours src, tinted,
// if theirs are the water's of them (not with affine planes: theirs are
// coloured as they are)
static void TintFrom(GpuList *l, int k, const uint16_t *p, const uint16_t *src)
{
    if (!gPortWaterSrcOk || l->affN || !IsWaterOf(p, src, gPortWaterMask))
        return;
    l->tint[k] = 1;
    l->tintColor = gPortWaterMask & 0x7FFF;
    for (int i = 0; i < 256; i++)
        l->bgBase[i] = src[i] & 0x7FFF;
}

void GpuList_Palette(void)
{
    GpuList *l = &gGpuList;
    const uint16_t *pal = (const uint16_t *)gPortPltt;
    l->tint[0] = l->tint[1] = 0;
    if (l->palLine < l->h && l->palSrc[0] && l->palSrc[1]) {
        // sa3-3ds: two bands of palettes: each as it is (a fade of the
        // first wouldn't be one of the second), the GBA's fade the GPU's
        for (int i = 0; i < 512; i++) {
            l->base[i] = l->palRaw[0][i] = l->palSrc[0][i] & 0x7FFF;
            l->base1[i] = l->palRaw[1][i] = l->palSrc[1][i] & 0x7FFF;
        }
        l->fade = sNoFade;
        l->fadeOn = 0;
        if (l->hwFadeOn) {
            l->fade = l->hwFade;
            l->fadeOn = 1;
        }
        l->palette = GPU_PAL_OTHER;
        l->usedBanks = 0xFFFFFFFFu;
        // (sa3-3ds: the water's line: below it, the first band's colours
        // tinted, if the second's are the water's of them, or of those the
        // game made them from (a palette animation a frame on, below: shown
        // as above the line then))
        if (gPortWaterSrcOk && !l->affN
            && (IsWaterOf(l->palSrc[1], l->palSrc[0], gPortWaterMask) || IsWaterOf(l->palSrc[1], gPortWaterSrc, gPortWaterMask))) {
            l->tint[1] = 1;
            l->tintColor = gPortWaterMask & 0x7FFF;
            for (int i = 0; i < 256; i++)
                l->bgBase[i] = l->base[i];
        }
        return;
    }
    l->palLine = l->h;
    for (int i = 0; i < 512; i++)
        l->palRaw[0][i] = pal[i] & 0x7FFF;
    int changed = 0;
    for (int i = 0; i < 512; i++) {
        uint16_t v = pal[i] & 0x7FFF, base = v;
        if (gPortPalValue[i] == v) // (as the palette buffer made it)
            base = gPortPalBase[i] & 0x7FFF;
        l->base[i] = base;
        changed |= base != v;
    }
    l->fade = sNoFade;
    l->fadeOn = 0;
    if (l->hwFadeOn) { // (sa3-3ds: the GBA's brightening or darkening: Ppu_ListLine)
        l->fade = l->hwFade;
        l->fadeOn = 1;
    }
    l->palette = GPU_PAL_STEADY;
    if (!changed) {
        // (sa3-3ds: wholly under water: its backgrounds from the colours
        // the game made the water's from, tinted)
        TintFrom(l, 0, l->base, gPortWaterSrc);
        l->usedBanks = 0xFFFFFFFFu;
        return;
    }
    // (sa3-3ds: the banks shown, only for the fade below: going through
    // every background rectangle's tiles was 6% of describing a frame)
    uint32_t used = BgBanksUsed(l) | ((uint32_t)l->objBanks << 16);
    l->usedBanks = used;

    // The fade: the one most of the shown entries have
    PortPalFade cand[8];
    int candN = 0, candC[8] = { 0 };
    for (int i = 0; i < 512; i++) {
        if (!((used >> (i >> 4)) & 1) || ((i & 15) == 0 && i != 0))
            continue; // (a bank not shown, or a clear colour)
        uint16_t v = pal[i] & 0x7FFF;
        const PortPalFade *fd = gPortPalValue[i] == v ? &gPortPalFade[i] : &sNoFade;
        if (IsNoFade(fd))
            continue;
        int k;
        for (k = 0; k < candN; k++)
            if (SameFade(&cand[k], fd))
                break;
        if (k == candN && candN < 8)
            cand[candN++] = *fd;
        if (k < 8)
            candC[k]++;
    }
    if (candN > 0) {
        int best = 0;
        for (int k = 1; k < candN; k++)
            if (candC[k] > candC[best])
                best = k;
        PortPalFade f = cand[best];
        int addsColour = f.add[0] | f.add[1] | f.add[2];
        // The shown entries that don't follow it (black staying black under a
        // darkening does): are any of them on the screen?
        static uint8_t odd[512];
        uint32_t oddBanks = 0;
        for (int i = 0; i < 512; i++) {
            odd[i] = 0;
            if (!((used >> (i >> 4)) & 1) || ((i & 15) == 0 && i != 0))
                continue;
            uint16_t v = pal[i] & 0x7FFF;
            const PortPalFade *fd = gPortPalValue[i] == v ? &gPortPalFade[i] : &sNoFade;
            if (SameFade(fd, &f) || (IsNoFade(fd) && v == 0 && !addsColour))
                continue;
            odd[i] = 1;
            oddBanks |= 1u << (i >> 4);
        }
        if (!oddBanks || !OddShown(l, odd, oddBanks)) {
            l->fade = f;
            l->fadeOn = 1;
            l->palette = GPU_PAL_FADE;
            return;
        }
    }
    for (int i = 0; i < 512; i++) // (the palettes as they are)
        l->base[i] = pal[i] & 0x7FFF;
    l->palette = GPU_PAL_OTHER;
}

// --- Drawing in software ---------------------------------------------------------

// As the GBA (ppu.c): each channel (a * eva + b * evb) / 16, at most 31
static uint16_t Blend(uint16_t a, uint16_t b, int eva, int evb)
{
    int r = ((a & 31) * eva + (b & 31) * evb) >> 4;
    int g = (((a >> 5) & 31) * eva + ((b >> 5) & 31) * evb) >> 4;
    int bl = (((a >> 10) & 31) * eva + ((b >> 10) & 31) * evb) >> 4;
    if (r > 31) r = 31;
    if (g > 31) g = 31;
    if (bl > 31) bl = 31;
    return (uint16_t)(r | (g << 5) | (bl << 10));
}

// sa3-3ds: the windows' parts without the fade (all: those of either kind)
static void GpuList_NoFadeMark(const GpuList *l, uint8_t *fadeMark, int all)
{
    for (int i = 0; l->hwFadeOn && i < l->noFadeN; i++) {
        if (l->noFade[i].all != all)
            continue;
        for (int y = l->noFade[i].y0 < 0 ? 0 : l->noFade[i].y0; y < l->noFade[i].y1 && y < l->h; y++)
            for (int x = l->noFade[i].x0 < 0 ? 0 : l->noFade[i].x0; x < l->noFade[i].x1 && x < l->w; x++)
                fadeMark[y * l->w + x] = 0;
    }
}

// A texel as drawn: the palettes' colours as they are (the renderer's)
static inline uint16_t Texel(int tex, int x, int y, const uint16_t *pal)
{
    if (tex <= GTEX_BG3) { // (from its colour number, as the GPU's)
        const BgCache *c = &gBgCache[tex];
        uint16_t t = c->px[y * BGC_STRIDE + x];
        if ((t & 0x8000) || !c->indexOk)
            return t;
        uint8_t n = c->idx[y * BGC_STRIDE + x];
        return (!c->color256 && n == 0x10) ? 0 : (pal[n] & 0x7FFF);
    }
    if (tex == GTEX_STRIP)
        return gGpuStrip[y][x];
    uint16_t n = gGpuObj[y][x];
    return (n & 0x8000) ? 0x8000 : (pal[256 + n] & 0x7FFF);
}

// sa3-3ds: an affine background's texel (i, j) of its rectangle, as the
// renderer samples its plane (RenderAffineBg)
// sa3-3ds: a rotated sprite's texel at its rectangle's pixel (i, j), as the
// renderer reads it (outside its picture: clear)
static uint16_t ObjAffTexel(const GpuList *l, const GpuQuad *q, int i, int j)
{
    const GpuObjAff *a = &l->objAff[q->sx];
    int px = q->dx + i - a->ox, py = q->dy + j - a->oy;
    int32_t X = a->x + a->pa * px + a->pb * py, Y = a->y + a->pc * px + a->pd * py;
    int tx = X >> 8, ty = Y >> 8;
    if (tx < 0 || ty < 0 || tx >= a->w || ty >= a->h)
        return 0x8000;
    return Texel(GTEX_OBJ, a->tu + tx, a->tv + ty, l->palRaw[q->pal]);
}

static uint16_t AffTexel(const GpuList *l, const GpuQuad *q, int i, int j)
{
    const GpuAffQuad *a = &l->aff[q->sx];
    const GpuAffPlane *p = &gGpuAff[q->tex - GTEX_AFF2];
    int32_t fx = a->x + a->pa * i + a->pb * j, fy = a->y + a->pc * i + a->pd * j;
    int x = fx >> 8, y = fy >> 8;
    if (p->wrap) { x &= p->size - 1; y &= p->size - 1; }
    else if (x < 0 || y < 0 || x >= p->size || y >= p->size)
        return 0x8000;
    unsigned n = p->idx[y * p->size + x];
    return n ? l->palRaw[0][n] : 0x8000;
}

// sa3-3ds: the GBA's brightening or darkening of a colour (as ppu.c)
static uint16_t HwFade(const GpuList *l, uint16_t c)
{
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31, e = l->hwEvy;
    if (l->hwEffect == 2) {
        r += ((31 - r) * e) >> 4; g += ((31 - g) * e) >> 4; b += ((31 - b) * e) >> 4;
    } else {
        r -= (r * e) >> 4; g -= (g * e) >> 4; b -= (b * e) >> 4;
    }
    return (uint16_t)(r | (g << 5) | (b << 10));
}

void GpuList_Draw(const GpuList *l, uint16_t *dst, int stride)
{
    GpuList_DrawQuads(l, l->quads, l->quadCount, dst, stride);
}

void GpuList_DrawQuads(const GpuList *l, const GpuQuad *quads, int count, uint16_t *dst, int stride)
{
    // Back to front: the keys from the largest down (each key's in the order added)
    static uint16_t order[GPU_MAX_QUADS], start[1024];
    memset(start, 0, sizeof(start));
    for (int i = 0; i < count; i++)
        start[1023 - (quads[i].key & 1023)]++;
    for (int k = 0, sum = 0; k < 1024; k++) {
        int c = start[k];
        start[k] = (uint16_t)sum;
        sum += c;
    }
    for (int i = 0; i < count; i++)
        order[start[1023 - (quads[i].key & 1023)]++] = (uint16_t)i;

    static uint8_t second[SCREEN_W_MAX * SCREEN_H_MAX]; // (the GPU's stencil)
    // (sa3-3ds: the GBA's fade after, where each pixel's mark says, as the GPU's stencil)
    static uint8_t fadeMark[SCREEN_W_MAX * SCREEN_H_MAX];
    memset(fadeMark, l->hwFadeOn && !l->bdNoFade, (size_t)l->w * l->h);
    for (int y = 0; y < l->h; y++) // (sa3-3ds: below palLine, the second palettes' backdrop)
        for (int x = 0; x < l->w; x++)
            dst[y * stride + x] = y >= l->palLine ? l->backdrop1 : l->backdrop;
    memset(second, l->bdSecond, (size_t)l->w * l->h);
    for (int y = 0; y < l->h; y++) // (sa3-3ds: outside the backdrop's rectangle)
        for (int x = 0; x < l->w; x++)
            if (x < l->rect[0] || x >= l->rect[2] || y < l->rect[1] || y >= l->rect[3]) {
                dst[y * stride + x] = l->outside;
                fadeMark[y * l->w + x] = 0;
                second[y * l->w + x] = 0;
            }
    GpuList_NoFadeMark(l, fadeMark, 0);

    for (int n = 0; n < count; n++) {
        const GpuQuad *q = &quads[order[n]];
        // (sa3-3ds: a zoomed rectangle (gpulist.h: zoom): its pixels in the
        // zoom's part, each zoom x zoom as big, from zoomDst, as the GPU's;
        // the sprites, unless zoomObj, at their own size and place, over
        // them in their order, blended with what is there: the zoomed
        // picture. (The renderer's DrawZoom keeps the pixels a sprite changed
        // in the frame as drawn: blended with what was under it there, and
        // not where it changed nothing, a black edge over black: that can't
        // be drawn this way, and looks no better.)
        const int zm = GpuQuadZoomed(l, q) ? l->zoom : 1;
        if (GpuQuadStretched(l, q)) {
            // (sa3-3ds: a stretched background's (gpulist.h: stretchBg): each
            // texel over the pixels whose middles it is under, as the GPU's)
            const int sx0 = l->stretchSrc[0], sy0 = l->stretchSrc[1];
            const int sw = l->stretchSrc[2] - sx0, sh = l->stretchSrc[3] - sy0;
            for (int j = 0; j < q->h; j++) {
                int y = q->dy + j;
                if (y < sy0 || y >= sy0 + sh)
                    continue;
                int ty = q->sy + ((q->flags & GQ_VFLIP) ? q->h - 1 - j : j);
                int Y0 = StretchFirst(y - sy0, l->h, sh), Y1 = StretchFirst(y - sy0 + 1, l->h, sh);
                for (int i = 0; i < q->w; i++) {
                    int x = q->dx + i;
                    if (x < sx0 || x >= sx0 + sw)
                        continue;
                    uint16_t t = Texel(q->tex, q->sx + ((q->flags & GQ_STRETCH) ? 0 : (q->flags & GQ_HFLIP) ? q->w - 1 - i : i), ty,
                                       l->palRaw[q->pal]);
                    if (t & 0x8000)
                        continue;
                    int X0 = StretchFirst(x - sx0, l->w, sw), X1 = StretchFirst(x - sx0 + 1, l->w, sw);
                    for (int Y = Y0; Y < Y1 && Y < l->h; Y++)
                        for (int X = X0; X < X1 && X < l->w; X++) {
                            uint16_t *d = dst + Y * stride;
                            uint8_t *sec = second + Y * l->w;
                            if ((q->flags & GQ_BLEND) && sec[X]) {
                                d[X] = Blend(t, d[X], l->alphaEva[q->alpha], l->alphaEvb[q->alpha]);
                                fadeMark[Y * l->w + X] = 0;
                            } else {
                                d[X] = t;
                                fadeMark[Y * l->w + X] = l->hwFadeOn && !(q->flags & GQ_PREFADED);
                            }
                            sec[X] = (q->flags & GQ_SECOND) ? 1 : 0;
                        }
                }
            }
            continue;
        }
        for (int j = 0; j < q->h; j++) {
            int y = q->dy + j;
            if (y < 0 || y >= l->h)
                continue;
            if (zm > 1 && (y < l->zoomSrc[1] || y >= l->zoomSrc[3]))
                continue;
            int ty = q->sy + ((q->flags & GQ_VFLIP) ? q->h - 1 - j : j);
            uint8_t mark = (q->flags & GQ_SECOND) ? 1 : 0;
            for (int i = 0; i < q->w; i++) {
                int x = q->dx + i;
                if (x < 0 || x >= l->w)
                    continue;
                if (zm > 1 && (x < l->zoomSrc[0] || x >= l->zoomSrc[2]))
                    continue;
                uint16_t t = q->tex == GTEX_OBJAFF ? ObjAffTexel(l, q, i, j)
                           : q->tex >= GTEX_AFF2 ? AffTexel(l, q, i, j)
                                                 : Texel(q->tex, q->sx + ((q->flags & GQ_STRETCH) ? 0 : (q->flags & GQ_HFLIP) ? q->w - 1 - i : i), ty,
                                                         l->palRaw[q->pal]);
                if (t & 0x8000)
                    continue;
                int X0 = x, Y0 = y;
                if (zm > 1) {
                    X0 = l->zoomDst[0] + (x - l->zoomSrc[0]) * zm;
                    Y0 = l->zoomDst[1] + (y - l->zoomSrc[1]) * zm;
                }
                for (int b = 0; b < zm; b++) {
                    int Y = Y0 + b;
                    if (Y < 0 || Y >= l->h)
                        continue;
                    uint16_t *d = dst + Y * stride;
                    uint8_t *sec = second + Y * l->w;
                    for (int a = 0; a < zm; a++) {
                        int X = X0 + a;
                        if (X < 0 || X >= l->w)
                            continue;
                        if ((q->flags & GQ_BLEND) && sec[X]) {
                            d[X] = Blend(t, d[X], l->alphaEva[q->alpha], l->alphaEvb[q->alpha]);
                            fadeMark[Y * l->w + X] = 0; // (sa3-3ds: blended: not faded, as the GBA)
                        } else {
                            d[X] = t;
                            fadeMark[Y * l->w + X] = l->hwFadeOn && !(q->flags & GQ_PREFADED);
                        }
                        sec[X] = mark;
                    }
                }
            }
        }
    }
    GpuList_NoFadeMark(l, fadeMark, 1);
    for (int y = 0; l->hwFadeOn && y < l->h; y++)
        for (int x = 0; x < l->w; x++)
            if (fadeMark[y * l->w + x])
                dst[y * stride + x] = HwFade(l, dst[y * stride + x]);
    for (int i = 0; l->decorOn && i < 5; i++) { // (sa3-3ds: the picture frame, last: ppu_frame.c's DrawDecor)
        int x0 = l->decor[0] - 5 + i, x1 = l->decor[2] + 4 - i, y0 = l->decor[1] - 5 + i, y1 = l->decor[3] + 4 - i;
        for (int x = x0; x <= x1; x++) {
            if (x < 0 || x >= l->w)
                continue;
            if (y0 >= 0 && y0 < l->h) dst[y0 * stride + x] = l->decorC[i];
            if (y1 >= 0 && y1 < l->h) dst[y1 * stride + x] = l->decorC[i];
        }
        for (int y = y0; y <= y1; y++) {
            if (y < 0 || y >= l->h)
                continue;
            if (x0 >= 0 && x0 < l->w) dst[y * stride + x0] = l->decorC[i];
            if (x1 >= 0 && x1 < l->w) dst[y * stride + x1] = l->decorC[i];
        }
    }
}

