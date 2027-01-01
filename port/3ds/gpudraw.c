// GPU Drawing (gpudraw.h): the drawing list (port/core/pmd/gpulist.h) on
// the GPU. pmd-red-3ds's (port/3ds/main.c, "GPU Drawing", docs/GPU.md), for
// sa3-3ds: one screen, no screen change fade (level 255), no stereo 3D.
//
// A frame the core could describe is drawn by the GPU straight onto the
// screen at the picture's place (scaled: into a canvas 1:1 first, then the
// canvas on the screen, bilinear): the backdrop, then the list's rectangles
// back to front. Its textures are in linear memory, written by the CPU in
// the GPU's own layout (8x8 tiles, the pixels of each in Z order), as
// RGBA5551 (alpha 0: transparent):
//   - one per background cache (512x512): only its tiles that changed (the
//     cache marks them, gpuDirty) and that the frame shows are written;
//   - the strip and sprite textures: only where the frame's rectangles read.
// They are written just before the GPU draws the frame (after
// C3D_FrameBegin: the GPU is done with the last one).
//
// Transparent texels are left out by the alpha test. Alpha blending, as the
// list says: the stencil buffer holds, per pixel, whether what is there is a
// second target (cleared to the backdrop's); a rectangle that isn't a first
// target covers what is there and sets it to whether it is a second target;
// one that is draws where it is 0 as it is, then where it is 1 blended with
// what is there (the blend colour: eva, evb), setting it to 0.
//
// Rows: texture coordinate v = y / 512 for the image's row y, which the GPU
// reads from memory row 511 - y: the rows are written bottom row first.

#include <math.h>
#include <3ds.h>
#include <citro3d.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "gpudraw.h"
#include "../core/pmd/gpulist.h"
#include "../core/pmd/bgcache.h"

void Backend_Log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define GL_WARM_TILES 96 // (sa3-3ds: a set's tiles decoded ahead written a frame, not shown: GlSetBg)
#define GL_TEX 512 // every list texture is 512x512 (sa3-3ds: but the sprites')
#define GL_OBJ_W GPU_OBJ_W // (sa3-3ds: the sprite texture's width; 512 high)
static C3D_Tex sGlBg[4], sGlStrip, sGlObj;
// sa3-3ds: the second palettes' band (the water's: gpulist.h, palLine): the
// backgrounds' and the sprites' textures again, coloured from them (3 MB);
// none: gPortPalBands 0, the frames with one not listed
static C3D_Tex sGlBg1[4], sGlObj1;
static bool sGlBands;
extern void (*gPortObjStage)(void); // (pmd/listframe.c: the other core, its sprites made: GpuDraw_StageObjs)
void GpuDraw_StageObjs(void);
typedef struct {
    C3D_Tex *bg[4], *obj;
    uint16_t lastBase[512];   // (the palettes its colours are from)
    bool lastOk;
    uint16_t lut[512];
    uint32_t tab16[256], tab256[256];
    uint16_t tileUse[4][64][64];
    // sa3-3ds: 16-colour layers: each tile's bank as last written, and the
    // tiles last written in each bank (GlSetPalette: only the changed
    // banks' tiles looked at, not every tile's entry and colours)
    uint8_t tileBank[4][64][64];
    uint32_t bankTiles[4][16][64][2];
    uint64_t bankRows[4][16];      // (sa3-3ds: the rows with some of a bank's tiles: GlNoteTile)
    uint32_t useTiles[4][16][64][2]; // (and the tiles whose tileUse has each bit)
    uint32_t dirty[4][64][2];      // (its tiles to write again when shown)
    uint32_t palPending[4][64][2]; // (... a palette animation's: a part a frame)
    bool palAny[4];
    uint32_t warm[4][64][2];       // (sa3-3ds: decoded ahead, the cache's warmed: written a part a frame though not shown)
    bool warmAny[4];
    int lastClass, framesSincePal;
    int bankSincePal[16];     // (sa3-3ds: each BG bank's frames since its colours changed)
    uint32_t objVer;          // (its sprites' colours: changed, a new number)
} GlSet;
static GlSet sGlSet[2];
static int sGlMap[2];         // (the frame's band k: drawn from set sGlMap[k])
// sa3-3ds: (gpulist.h: tint) band k's backgrounds drawn from set sGlMapBg[k],
// tinted where sGlTint[k] (the water's: all the backgrounds from one set,
// the frame's colours above it; its sprites from sGlMap's)
static int sGlMapBg[2];
static uint8_t sGlTint[2];
static uint16_t *sGlObjStage;          // (GL_OBJ_W x GL_TEX; NULL: none)
static C3D_Tex sGlAff[2]; // (sa3-3ds: the affine backgrounds' planes, gGpuAff: made at their size when shown)
static int sGlAffSize[2];
static const bool sGlFlip = true; // (the rows bottom first: see above)
static int sProjLoc;
static int sGlFrameW, sGlFrameH, sGlOx, sGlOy; // where the list goes in the frame (the frame: the list's own size)
// Scaled (the picture not 1:1 on the screen): the list is drawn 1:1 into the
// canvas, a texture the GPU draws into, which is then drawn on the screen
// scaled, bilinear (drawing the list's rectangles scaled, each texture's
// texels blended with their neighbours would blend in what is past each
// rectangle: the next tile, a sprite's transparent edge).
#define CANVAS_W 512
#define CANVAS_H 256
static C3D_Tex sCanvas;
static C3D_RenderTarget *sCanvasTarget;
static C3D_Mtx sProjCanvas;
static const bool sCanvasFlip = false;
static uint16_t sGlMorton[8][8];  // (y, x) in a tile -> its place in the tile
static uint8_t sGlPair[8][4];     // (y, x / 2) -> the place of texels x, x + 1 (together: Z order) in 32-bit words
static u64 sGlUploadTicks;        // the meter: writing the textures
static u64 sSumBg, sSumStrip, sSumObj, sSumFlush; // ... its parts, and the tiles written
static uint32_t sSumTiles, sSumObjTiles;
static uint32_t sSumBands, sSumTinted; // (sa3-3ds: frames with the water's line; ... and with the water's backgrounds tinted)
static u64 sGlFrameFlush;

// The CPU's writes to linear memory, out of its cache for the GPU (through
// the kernel, on this core; GSP's way waits for the system core)
static void GlFlushRange(const void *p, u32 size)
{
    if (R_FAILED(svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)p, size)))
        GSPGPU_FlushDataCache(p, size);
}

// The rectangles' vertices (x, y, z, u, v: as main.c's attributes), in
// linear memory for the GPU to read: one buffer a frame, two in turn (sent
// through the command buffer one attribute at a time, as citro3d's
// immediate drawing does, a frame's few hundred rectangles cost about a
// millisecond on an Old 3DS)
#define GL_VBO_VERTS (GPU_MAX_QUADS * 6 + 8192) // (sa3-3ds: rotated sprites' polygons: up to 18 a rectangle)
static float *sGlVbo[2];
static int sGlVboCur, sGlVboUsed;

bool GpuDraw_Init(int projLoc)
{
    sProjLoc = projLoc;
    for (int i = 0; i < 2; i++) {
        sGlVbo[i] = (float *)linearAlloc(GL_VBO_VERTS * 5 * sizeof(float));
        if (sGlVbo[i] == NULL) {
            Backend_Log("gpu drawing: not available (no memory for its vertices)");
            if (i)
                linearFree(sGlVbo[0]);
            sGlVbo[0] = NULL;
            return false;
        }
    }
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++)
            sGlMorton[y][x] = (uint16_t)((x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3));
    for (int y = 0; y < 8; y++)
        for (int k = 0; k < 4; k++)
            sGlPair[y][k] = (uint8_t)(sGlMorton[y][2 * k] >> 1);
    C3D_Tex *all[6] = { &sGlBg[0], &sGlBg[1], &sGlBg[2], &sGlBg[3], &sGlStrip, &sGlObj };
    for (int i = 0; i < 6; i++) {
        int texW = all[i] == &sGlObj ? GL_OBJ_W : GL_TEX;
        if (!C3D_TexInit(all[i], texW, GL_TEX, GPU_RGBA5551)) { // (linear memory)
            Backend_Log("gpu drawing: not available (no memory for its textures)");
            for (int k = 0; k < i; k++)
                C3D_TexDelete(all[k]);
            return false;
        }
        memset(all[i]->data, 0, (size_t)texW * GL_TEX * 2);
        GlFlushRange(all[i]->data, texW * GL_TEX * 2);
        C3D_TexSetFilter(all[i], GPU_NEAREST, GPU_NEAREST);
        C3D_TexSetWrap(all[i], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    }
    { // (sa3-3ds: the second palettes' band's textures)
        C3D_Tex *band[5] = { &sGlBg1[0], &sGlBg1[1], &sGlBg1[2], &sGlBg1[3], &sGlObj1 };
        int i;
        for (i = 0; i < 5; i++) {
            int texW = band[i] == &sGlObj1 ? GL_OBJ_W : GL_TEX;
            if (!C3D_TexInit(band[i], texW, GL_TEX, GPU_RGBA5551))
                break;
            memset(band[i]->data, 0, (size_t)texW * GL_TEX * 2);
            GlFlushRange(band[i]->data, texW * GL_TEX * 2);
            C3D_TexSetFilter(band[i], GPU_NEAREST, GPU_NEAREST);
            C3D_TexSetWrap(band[i], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        }
        sGlBands = i == 5;
        if (!sGlBands) {
            for (int k = 0; k < i; k++)
                C3D_TexDelete(band[k]);
            Backend_Log("gpu drawing: no second palettes' band (no memory): the water's line drawn by the CPU");
        }
        gPortPalBands = sGlBands;
    }
    for (int k = 0; k < 2; k++) { // (sa3-3ds: the texture sets: GlSet)
        GlSet *gs = &sGlSet[k];
        for (int b = 0; b < 4; b++)
            gs->bg[b] = k ? &sGlBg1[b] : &sGlBg[b];
        gs->obj = k ? &sGlObj1 : &sGlObj;
        memset(gs->dirty, 0xFF, sizeof(gs->dirty)); // (their textures empty: every tile shown written)
        gs->lastClass = -1;
        gs->framesSincePal = 1 << 20;
        for (int b = 0; b < 16; b++)
            gs->bankSincePal[b] = 1 << 20;
    }
    sGlMap[0] = 0;
    sGlMap[1] = 1;
    sGlObjStage = (uint16_t *)malloc((size_t)GL_OBJ_W * GL_TEX * 2); // (NULL: sprites coloured when written, as before)
    if (sGlObjStage)
        gPortObjStage = GpuDraw_StageObjs;
    // The canvas (in VRAM, as the screen's buffers; with a stencil buffer)
    if (C3D_TexInitVRAM(&sCanvas, CANVAS_W, CANVAS_H, GPU_RGBA8)) {
        sCanvasTarget = C3D_RenderTargetCreateFromTex(&sCanvas, GPU_TEXFACE_2D, 0, GPU_RB_DEPTH24_STENCIL8);
        if (sCanvasTarget == NULL)
            C3D_TexDelete(&sCanvas);
    }
    if (sCanvasTarget != NULL) {
        C3D_TexSetFilter(&sCanvas, GPU_LINEAR, GPU_LINEAR);
        C3D_TexSetWrap(&sCanvas, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        // Its pixels, y down (as citro2d draws into a texture): row y is at v = 1 - y / CANVAS_H
        Mtx_Ortho(&sProjCanvas, 0.0f, CANVAS_W, CANVAS_H, 0.0f, 1.0f, -1.0f, true);
    }
    else
        Backend_Log("gpu drawing: no canvas (scaled: each rectangle scaled)");
    Backend_Log("gpu drawing: ready");
    return true;
}

// GBA BGR555 (bit 15: transparent) -> RGBA5551
static inline uint16_t To5551(uint16_t c)
{
    if (c & 0x8000)
        return 0;
    return (uint16_t)(((c & 0x1F) << 11) | ((c & 0x3E0) << 1) | ((c >> 9) & 0x3E) | 1);
}

// Two pixels at once (the low half: the left one), as To5551
static inline uint32_t To5551x2(uint32_t p)
{
    uint32_t clear = ((p >> 15) & 0x00010001u) * 0xFFFFu; // (bit 15: transparent)
    uint32_t c = ((p & 0x001F001Fu) << 11) | ((p & 0x03E003E0u) << 1) | ((p >> 9) & 0x003E003Eu) | 0x00010001u;
    return c & ~clear;
}

// Texel (x, y) of a list texture: not needed here
// The rows of a texture written since the last flush (in memory order)
static int sGlLo, sGlHi;
static void GlTouch(int y0, int y1) // (image rows y0 .. y1 - 1)
{
    int a = sGlFlip ? GL_TEX - y1 : y0, b = sGlFlip ? GL_TEX - y0 : y1;
    a &= ~7;
    b = (b + 7) & ~7;
    if (a < sGlLo) sGlLo = a;
    if (b > sGlHi) sGlHi = b;
}
static void GlFlush(C3D_Tex *t)
{
    if (sGlHi > sGlLo) {
        u64 t0 = svcGetSystemTick();
        GlFlushRange((uint16_t *)t->data + sGlLo * t->width, (sGlHi - sGlLo) * t->width * 2);
        sGlFrameFlush += svcGetSystemTick() - t0;
    }
    sGlLo = GL_TEX;
    sGlHi = 0;
}


// The list's textures. Colours come from a base palette (as RGBA5551: a
// set's lut), so during a fade (only its amount changes) nothing is written
// again. Backgrounds: their tiles that the frame's rectangles show and that
// changed: decoded again (the cache's gpuDirty, collected each frame into
// every set's marks) or using a palette bank whose base colours changed
// (added to the set's marks here); the others stay marked until they're
// shown. Then the strips (pixels) and the sprites (colour numbers) where
// the rectangles read.
//
// sa3-3ds: two sets of the background and sprite textures (the second:
// sGlBands), each coloured from the palettes it last had. A frame's band
// of palettes (gpulist.h: palLine, the water's line) is drawn from the set
// whose colours are nearest its palettes: under the water and above it,
// each its own set; the whole screen under water, the underwater set,
// nothing coloured again (it was the whole screen's tiles at once: a
// stutter, and a flash of the old colours while they were spread).

// A tile's 64 texels are together in the texture, in Z order. They're made
// in a buffer first and copied whole: the texture's memory isn't in the
// cache, and 64 scattered 2-byte writes to it cost far more than one copy.
static inline uint16_t *GlTile(uint16_t *tex, int tx, int ty)
{
    return tex + (((sGlFlip ? GL_TEX / 8 - 1 - ty : ty) * (GL_TEX / 8) + tx) << 6);
}
// (sa3-3ds: ... of the sprite texture, GL_OBJ_W wide)
static inline uint16_t *GlObjTile(uint16_t *tex, int tx, int ty)
{
    return tex + (((sGlFlip ? GL_TEX / 8 - 1 - ty : ty) * (GL_OBJ_W / 8) + tx) << 6);
}

// A set's tileUse: the colours each background tile in its textures uses
// (made when it is written): 16 colours a bank, bit n: colour n of its bank
// (not 0); 256 colours, bit n: one of colours 16n..16n+15 (not 0). A
// palette change writes again only the tiles using a changed colour.
// Its tab16/tab256: each colour number's texel (low half) and its bit of
// tileUse (high half): a texel is one look-up.

// A tile of colour numbers (8 rows, BGC_STRIDE apart) into buf32 in the
// texture's layout; returns the colours it uses (tileUse)
static inline unsigned GlMakeIdx(const uint8_t *idx, const uint32_t *tab, uint32_t *buf32)
{
    uint32_t use = 0;
    for (int r = 0; r < 8; r++, idx += BGC_STRIDE) {
        int y = sGlFlip ? 7 - r : r;
        uint32_t *o = buf32 + ((y & 1) | ((y & 2) << 1) | ((y & 4) << 2)); // (texels x, x + 1: o[0], o[2], o[8], o[10])
        uint32_t w0, w1;
        memcpy(&w0, idx, 4);
        memcpy(&w1, idx + 4, 4);
        uint32_t e0 = tab[w0 & 0xFF], e1 = tab[(w0 >> 8) & 0xFF], e2 = tab[(w0 >> 16) & 0xFF], e3 = tab[w0 >> 24];
        uint32_t e4 = tab[w1 & 0xFF], e5 = tab[(w1 >> 8) & 0xFF], e6 = tab[(w1 >> 16) & 0xFF], e7 = tab[w1 >> 24];
        o[0] = (e0 & 0xFFFF) | (e1 << 16);
        o[2] = (e2 & 0xFFFF) | (e3 << 16);
        o[8] = (e4 & 0xFFFF) | (e5 << 16);
        o[10] = (e6 & 0xFFFF) | (e7 << 16);
        use |= e0 | e1 | e2 | e3 | e4 | e5 | e6 | e7;
    }
    return use >> 16;
}

// sa3-3ds: the tiles written in this layer's texture since GlSetBg began it,
// by their map entry (GL_SAME slots, those of another generation empty). A
// colour-numbered tile (indexOk) is the same picture wherever its entry is
// (decoded from the same data, coloured by the same table): copied from the
// one written. Cyber Track's palette animations rewrote hundreds of tiles a
// frame, about 10 microseconds each on an Old 3DS (it ran at half speed):
// a few kinds of tile repeated (263 a frame, 25 different).
// (the tile's colours and bank noted: GlSet's tileUse, useTiles and bankTiles)
// (sa3-3ds: only what changed written: an animation's tile again, its
// colours and bank as they were, the usual case, writes none; bankRows: the
// rows with some tile in a bank, for GlSetPalette)
static inline void GlNoteTile(GlSet *s, const BgCache *c, int layer, int tx, int ty, unsigned e, unsigned use)
{
    use &= 0xFFFF;
    unsigned diff = s->tileUse[layer][ty][tx] ^ use;
    if (diff) {
        s->tileUse[layer][ty][tx] = (uint16_t)use;
        for (; diff; diff &= diff - 1)
            s->useTiles[layer][__builtin_ctz(diff)][ty][tx >> 5] ^= 1u << (tx & 31);
    }
    if (c->color256)
        return;
    unsigned nb = (e >> 12) & 15;
    uint32_t bit = 1u << (tx & 31), *nw = &s->bankTiles[layer][nb][ty][tx >> 5];
    if (*nw & bit)
        return; // (in that bank already)
    unsigned ob = s->tileBank[layer][ty][tx];
    uint32_t *ow = s->bankTiles[layer][ob][ty];
    ow[tx >> 5] &= ~bit;
    if (!(ow[0] | ow[1]))
        s->bankRows[layer][ob] &= ~(1ull << ty);
    *nw |= bit;
    s->bankRows[layer][nb] |= 1ull << ty;
    s->tileBank[layer][ty][tx] = (uint8_t)nb;
}

#define GL_SAME 128
// (sa3-3ds: each one's texels and colours kept too, the copies made from
// these: reading them back from the texture was most of a copy's time)
static struct { uint32_t gen; uint16_t entry, use; } sGlSame[GL_SAME];
static uint32_t sGlSameBuf[GL_SAME][32] __attribute__((aligned(32)));
static uint32_t sGlSameGen = 1;
static void GlBgTile(GlSet *s, BgCache *c, int layer, uint16_t *tex, int tx, int ty)
{
    uint32_t buf32[32];
    int x0 = tx * 8, y0 = ty * 8;
    if (c->indexOk) { // (colour numbers: 0 is clear, as their pixels say)
        uint16_t e = c->entry[ty * 64 + tx];
        unsigned h = ((e * 0x9E37u) >> 9) & (GL_SAME - 1);
        // (only tiles decoded as they are now: one still to decode again, its
        // tile data changed since, isn't the same picture; 0xFFFF: also a
        // tile outside VRAM, Decode)
        bool fresh = !(c->todo[ty][tx >> 5] & (1u << (tx & 31))) && e != 0xFFFF;
        int slot = -1;
        for (int n = 0; n < 8 && fresh; n++, h = (h + 1) & (GL_SAME - 1)) {
            if (sGlSame[h].gen != sGlSameGen) { // (not yet: made below, then kept here)
                slot = (int)h;
                break;
            }
            if (sGlSame[h].entry == e) {
                GlNoteTile(s, c, layer, tx, ty, e, sGlSame[h].use);
                memcpy(GlTile(tex, tx, ty), sGlSameBuf[h], sizeof(sGlSameBuf[h]));
                GlTouch(y0, y0 + 8);
                return;
            }
        }
        uint32_t *out = slot >= 0 ? sGlSameBuf[slot] : buf32;
        unsigned use = GlMakeIdx(&c->idx[y0 * BGC_STRIDE + x0], c->color256 ? s->tab256 : s->tab16, out);
        GlNoteTile(s, c, layer, tx, ty, e, use);
        if (slot >= 0) {
            sGlSame[slot].gen = sGlSameGen;
            sGlSame[slot].entry = e;
            sGlSame[slot].use = (uint16_t)use;
        }
        memcpy(GlTile(tex, tx, ty), out, sizeof(buf32));
        GlTouch(y0, y0 + 8);
        return;
    } else {
        const uint16_t *px = &c->px[y0 * BGC_STRIDE + x0];
        for (int r = 0; r < 8; r++, px += BGC_STRIDE) {
            const uint8_t *m = sGlPair[sGlFlip ? 7 - r : r];
            for (int k = 0; k < 4; k++)
                buf32[m[k]] = To5551x2(px[2 * k] | ((uint32_t)px[2 * k + 1] << 16));
        }
    }
    memcpy(GlTile(tex, tx, ty), buf32, sizeof(buf32));
    GlTouch(y0, y0 + 8);
}

// A sprite slot's tiles into a texture (or the staging copy: same layout),
// coloured from lut
static void GlObjSlotTiles(const GpuObjSlot *o, uint16_t *dst, const uint16_t *lut)
{
    int ox = o->x + o->ux, oy = o->y + o->uy; // (sa3-3ds: the part sent: a rotated sprite's picture and border)
    for (int ty = oy >> 3; ty < (oy + o->h) >> 3; ty++) // (slots are whole tiles)
        for (int tx = ox >> 3; tx < (ox + o->w) >> 3; tx++) {
            uint32_t buf32[32];
            for (int r = 0; r < 8; r++) {
                const uint16_t *src = &gGpuObj[ty * 8 + r][tx * 8];
                const uint8_t *m = sGlPair[sGlFlip ? 7 - r : r];
                for (int k = 0; k < 4; k++) {
                    unsigned a = src[2 * k], b = src[2 * k + 1];
                    uint32_t ta = (a & 0x8000) ? 0 : lut[256 + (a & 0xFF)];
                    uint32_t tb = (b & 0x8000) ? 0 : lut[256 + (b & 0xFF)];
                    buf32[m[k]] = ta | (tb << 16);
                }
            }
            memcpy(GlObjTile(dst, tx, ty), buf32, sizeof(buf32));
        }
}

// sa3-3ds: sprites made ready early. The slots the other core makes while
// this one describes the lines (listframe.c: Ppu_ListObjectsWork, then
// GpuDraw_StageObjs there, in its idle time) are coloured into a copy laid
// out as the texture, from the set their band was drawn from last frame;
// when that set's sprite colours haven't changed since, writing the slot
// into the texture is a copy (colouring them was most of the sprites' time,
// 2-3 ms a frame when many new ones show at once).
static uint32_t sGlStagedBuilt[GPU_OBJ_SLOTS], sGlStagedVer[GPU_OBJ_SLOTS];
static uint8_t sGlStagedSet[GPU_OBJ_SLOTS]; // (+1; 0: none)
static int sGlStageSet = -1;           // (the set to stage for: last frame's band 0's)

void GpuDraw_StageObjs(void)
{
    int si = sGlStageSet;
    if (!sGlObjStage || si < 0)
        return;
    const GlSet *s = &sGlSet[si];
    uint32_t frame = gGpuList.frame;
    for (int n = 0; n < gGpuObjUsedN; n++) { // (sa3-3ds: the slots shown: those made this frame among them)
        int i = gGpuObjUsed[n];
        const GpuObjSlot *o = &gGpuObjSlots[i];
        if (!o->look || o->built != frame || !((o->gpuDirty >> si) & 1))
            continue;
        if (sGlStagedSet[i] == si + 1 && sGlStagedBuilt[i] == frame && sGlStagedVer[i] == s->objVer)
            continue;
        GlObjSlotTiles(o, sGlObjStage, s->lut);
        sGlStagedBuilt[i] = frame;
        sGlStagedVer[i] = s->objVer;
        sGlStagedSet[i] = (uint8_t)(si + 1);
    }
}

static bool sGlNoBudget;
static int sGlFramePalTiles; // (... of which a palette animation's)
static int sGlFrameTiles; // (the slow frame lines: this frame's texture writing)
static u64 sGlFrameBg, sGlFrameStrip, sGlFrameObj;

// sa3-3ds: the affine backgrounds' planes (gGpuAff) shown this frame: their
// cells made again (dirty) or using a changed colour, into a texture their
// size (RGBA5551, cells as tiles: Z order, rows bottom first; outside it
// clear unless it repeats). Colours 256, as tab256 (0 clear): the first
// band's set's, the colours changed since the planes last had them.
static uint16_t sGlAffUse[2][GPU_AFF_MAX / 8][GPU_AFF_MAX / 8];
static uint16_t sGlAffLastBase[2][256]; // (each plane's colours: from these)
static bool sGlAffLastOk[2];
static void GlAffUpload(const GpuList *l, const uint32_t *tab256)
{
    int shown[2] = { 0, 0 };
    for (int i = 0; i < l->quadCount; i++)
        if (l->quads[i].tex == GTEX_AFF2 || l->quads[i].tex == GTEX_AFF3)
            shown[l->quads[i].tex - GTEX_AFF2] = 1;
    for (int i = 0; i < 2; i++) {
        GpuAffPlane *p = &gGpuAff[i];
        if (!shown[i] || !p->idx)
            continue;
        uint16_t changed256 = 0; // (sa3-3ds: the colours changed since this plane had them)
        for (int n = 1; n < 256; n++)
            if (!sGlAffLastOk[i] || l->base[n] != sGlAffLastBase[i][n])
                changed256 |= (uint16_t)(1u << (n >> 4));
        memcpy(sGlAffLastBase[i], l->base, sizeof(sGlAffLastBase[i]));
        sGlAffLastOk[i] = true;
        int S = p->size, cells = S >> 3;
        C3D_Tex *t = &sGlAff[i];
        if (sGlAffSize[i] != S) {
            if (sGlAffSize[i])
                C3D_TexDelete(t);
            sGlAffSize[i] = 0;
            if (!C3D_TexInit(t, (u16)S, (u16)S, GPU_RGBA5551))
                continue; // (no memory: not shown)
            C3D_TexSetFilter(t, GPU_NEAREST, GPU_NEAREST);
            sGlAffSize[i] = S;
            p->all = 1;
        }
        t->border = 0;
        C3D_TexSetWrap(t, p->wrap ? GPU_REPEAT : GPU_CLAMP_TO_BORDER, p->wrap ? GPU_REPEAT : GPU_CLAMP_TO_BORDER);
        uint16_t *tex = (uint16_t *)t->data;
        // sa3-3ds: the cells to write: all (a new plane), those whose
        // colours changed, else only those marked (a few a frame: the
        // Special Stage's floor, 16384 cells, ~20 marked); and the data
        // cache flushed for each written row's span only (the rows between
        // the first and the last written: up to the whole 2 MB plane, ~5 ms
        // a frame on an Old 3DS)
        int scanAll = p->all || changed256 != 0;
        int words = (cells + 31) >> 5;
        for (int cy = 0; cy < cells; cy++) {
            int my = sGlFlip ? cells - 1 - cy : cy;
            int rowLo = cells, rowHi = -1;
            for (int w = 0; w < words; w++) {
                uint32_t bits = p->dirty[cy][w];
                if (!scanAll && !bits)
                    continue;
                int c0 = w * 32, c1 = c0 + 32 > cells ? cells : c0 + 32;
                for (int cx = c0; cx < c1; cx++) {
                    int dirty = p->all || ((bits >> (cx & 31)) & 1) || (sGlAffUse[i][cy][cx] & changed256);
                    if (!dirty)
                        continue;
                    uint32_t buf32[32];
                    const uint8_t *idx = &p->idx[(cy * 8) * S + cx * 8];
                    uint32_t use = 0;
                    for (int r = 0; r < 8; r++, idx += S) {
                        int y = sGlFlip ? 7 - r : r;
                        uint32_t *o = buf32 + ((y & 1) | ((y & 2) << 1) | ((y & 4) << 2));
                        uint32_t e[8];
                        for (int k = 0; k < 8; k++) {
                            e[k] = tab256[idx[k]];
                            use |= e[k];
                        }
                        o[0] = (e[0] & 0xFFFF) | (e[1] << 16);
                        o[2] = (e[2] & 0xFFFF) | (e[3] << 16);
                        o[8] = (e[4] & 0xFFFF) | (e[5] << 16);
                        o[10] = (e[6] & 0xFFFF) | (e[7] << 16);
                    }
                    sGlAffUse[i][cy][cx] = (uint16_t)(use >> 16);
                    memcpy(tex + ((my * cells + cx) << 6), buf32, sizeof(buf32));
                    sGlFrameTiles++;
                    if (cx < rowLo) rowLo = cx;
                    if (cx > rowHi) rowHi = cx;
                }
            }
            if (rowHi >= rowLo)
                GlFlushRange(tex + ((my * cells + rowLo) << 6), (size_t)(rowHi - rowLo + 1) * 64 * 2);
        }
        memset(p->dirty, 0, sizeof(p->dirty));
        p->all = 0;
    }
}

// How many of a set's colours differ from palettes p (513: none yet)
static int GlSetDiff(const GlSet *s, const uint16_t *p)
{
    if (!s->lastOk)
        return 513;
    int n = 0;
    for (int i = 0; i < 512; i++)
        n += s->lastBase[i] != p[i];
    return n;
}

// sa3-3ds: ... of its colours lo .. hi - 1 from p's (p: those colours)
static int GlSetDiffPart(const GlSet *s, const uint16_t *p, int lo, int hi)
{
    if (!s->lastOk)
        return 513;
    int n = 0;
    for (int i = lo; i < hi; i++)
        n += s->lastBase[i] != p[i - lo];
    return n;
}

// A set's colours from palettes base (the list's class: l->palette), its
// tiles using a changed colour marked. Returns the sprite banks changed.
static unsigned GlSetPalette(GlSet *s, const GpuList *l, const uint16_t *base, int cls)
{
    // The base palette's colours; the BG and OBJ banks whose colours changed
    // (and which BG colours: a palette animation changes a few of a bank's)
    uint8_t changedEntry[256];
    unsigned changedBanks = 0, changedObj = 0;
    for (int i = 0; i < 512; i++) {
        uint16_t b = base[i];
        int changed = !s->lastOk || b != s->lastBase[i];
        if (i < 256)
            changedEntry[i] = (uint8_t)changed;
        if (changed) {
            if (i < 256)
                changedBanks |= 1u << (i >> 4);
            else
                changedObj |= 1u << ((i - 256) >> 4);
            s->lastBase[i] = b;
            s->lut[i] = (uint16_t)(To5551(b) | 1);
        }
    }
    s->lastOk = true;
    if (changedObj)
        s->objVer++;
    // Which colours changed, as tileUse has them: 16 colours a bank (each
    // bank's colours 1-15), 256 colours (the groups of 16)
    uint16_t changed16[16] = { 0 }, changed256 = 0;
    int changedCount = 0;
    for (int i = 0; changedBanks && i < 256; i++)
        if (changedEntry[i]) {
            changedCount++;
            if (i & 15)
                changed16[i >> 4] |= (uint16_t)(1u << (i & 15));
            if (i)
                changed256 |= (uint16_t)(1u << (i >> 4));
        }
    if (changedBanks) {
        for (int n = 0; n < 256; n++) {
            uint32_t c16 = n == 0 ? 0 : n == 0x10 ? 1 : s->lut[n]; // (colour 0 of a bank: clear, or the wide map's black)
            uint32_t c256 = n ? s->lut[n] : 0;
            s->tab16[n] = c16 | ((n & 15) ? 1u << (16 + (n & 15)) : 0);
            s->tab256[n] = c256 | (n ? 1u << (16 + (n >> 4)) : 0);
        }
    }
    // The tiles using a changed colour: written again when shown (a tile
    // already marked will be written anyway, and its tileUse is old).
    // A palette animation (the base colours changing, steady or under a
    // fade) can change hundreds of tiles every few frames, a few
    // microseconds each on an Old 3DS: those are written a part a frame
    // (palPending), a tile a frame or two late at most. (A new scene's
    // tiles are decoded again: dirty, not spread.)
    // (Not when the base colours change meaning: from or to the palettes as
    // they are (GPU_PAL_OTHER), or after a black or held frame: every tile
    // changes then. Nor when most colours change at once: a scene writing
    // its palette over, not animating it. Nor when the colours change again
    // within a few frames: an animation changing them every frame or two
    // never caught up.) sa3-3ds: that last by bank, for a 16-colour layer:
    // Cyber Track's backdrop steps every 4 or 5 frames (hundreds of tiles)
    // while other banks change every frame
    bool recent = s->framesSincePal < 4;
    if (changedCount > 0)
        s->framesSincePal = 0;
    else if (s->framesSincePal < (1 << 20))
        s->framesSincePal++;
    bool bankSpread[16];
    for (int k = 0; k < 16; k++) {
        bankSpread[k] = s->bankSincePal[k] >= 3; // (unchanged the 3 frames before: steps 4 frames apart or more)
        if (changedBanks & (1u << k))
            s->bankSincePal[k] = 0;
        else if (s->bankSincePal[k] < (1 << 20))
            s->bankSincePal[k]++;
    }
    bool spreadable = cls != GPU_PAL_OTHER && s->lastClass >= 0 && s->lastClass != GPU_PAL_OTHER && changedCount <= 96; // (sa3-3ds: 48 before; Cyber Track changes up to 50 at once animating)
    bool spread = spreadable && !recent;
    s->lastClass = (l->quadCount == 0 || sGlNoBudget) ? -1 : cls;
    for (int b = 0; !spreadable && b < 4; b++) // (tiles still waiting from a palette animation: now, whole)
        if (s->palAny[b]) {
            for (int ty = 0; ty < 64; ty++)
                for (int w = 0; w < 2; w++) {
                    s->dirty[b][ty][w] |= s->palPending[b][ty][w];
                    s->palPending[b][ty][w] = 0;
                }
            s->palAny[b] = false;
        }
    for (int b = 0; changedBanks && b < 4; b++) {
        BgCache *c = &gBgCache[b];
        if (!c->valid || !c->indexOk)
            continue; // (no colour numbers: their pixels, marked by the cache)
        int anySpread = 0;
        // (the tiles in a changed bank, or any tile for 256 colours, with a
        // changed colour: bankTiles and useTiles, a word of tiles at a time)
        for (int k = c->color256 ? -1 : 0; k < (c->color256 ? 0 : 16); k++) {
            unsigned ch = k < 0 ? changed256 : changed16[k];
            if (!ch)
                continue;
            bool spreadK = k < 0 ? spread : spreadable && bankSpread[k];
            // (sa3-3ds: a bank's rows only: bankRows)
            uint64_t rows = k < 0 ? ~0ull : s->bankRows[b][k];
            if (c->tilesH < 64)
                rows &= (1ull << c->tilesH) - 1;
            for (; rows; rows &= rows - 1) {
                int ty = __builtin_ctzll(rows);
                for (int w = 0; w * 32 < c->tilesW; w++) {
                    uint32_t m = k < 0 ? ~0u : s->bankTiles[b][k][ty][w];
                    if (!m)
                        continue;
                    if (c->tilesW < (w + 1) * 32)
                        m &= (1u << (c->tilesW - w * 32)) - 1;
                    uint32_t u = 0;
                    for (unsigned d = ch; d; d &= d - 1)
                        u |= s->useTiles[b][__builtin_ctz(d)][ty][w];
                    if (m & u) {
                        (spreadK ? s->palPending[b][ty] : s->dirty[b][ty])[w] |= m & u;
                        anySpread |= spreadK;
                    }
                }
            }
        }
        if (anySpread)
            s->palAny[b] = true;
    }
    return changedObj;
}

// A set's background tiles that band k's rectangles show and that are marked
static void GlSetBg(GlSet *s, const GpuList *l, int k)
{
    // While a fade has the screen black (or nearly), little shows: a scene's
    // new tiles (which come with its new palette, on the first frame of its
    // fade in) are written a part a frame instead of all at once; one not
    // written yet shows its old tile at that brightness
    int dark = l->fadeOn && !(l->fade.add[0] | l->fade.add[1] | l->fade.add[2]);
    int budget = dark && l->fade.mul == 0 ? 400 : 1 << 30;
    int palBudget = 250;
    if (sGlNoBudget) // (Backend_UploadList: the screen is black, nothing to keep on time)
        budget = palBudget = 1 << 30;
    sGlLo = GL_TEX;
    sGlHi = 0;
    // (sa3-3ds: the tiles the band's rectangles show, per layer, from one
    // pass over them: a frame has a few hundred, mostly a line or two high
    // and over the same tile rows; going through each of them, for each
    // layer, was most of this)
    static uint32_t need[4][64][2];
    int needLo[4] = { 64, 64, 64, 64 }, needHi[4] = { -1, -1, -1, -1 };
    memset(need, 0, sizeof(need));
    for (int i = 0; i < l->quadCount; i++) {
        const GpuQuad *q = &l->quads[i];
        int b = q->tex;
        if (b < 0 || b > 3 || (k >= 0 && q->pal != k)) // (sa3-3ds: k -1: every band's)
            continue;
        int tx0 = q->sx >> 3, tx1 = (q->sx + GpuQuadTexW(q) - 1) >> 3;
        int ty0 = q->sy >> 3, ty1 = (q->sy + q->h - 1) >> 3;
        if (ty1 > 63) ty1 = 63;
        if (ty0 > ty1)
            continue;
        if (needLo[b] > ty0) needLo[b] = ty0;
        if (needHi[b] < ty1) needHi[b] = ty1;
        // (the two words' columns at once: most rectangles a line high)
        uint32_t r0 = 0, r1 = 0;
        if (tx0 < 32)
            r0 = (~0u << tx0) & (tx1 >= 31 ? ~0u : (2u << tx1) - 1);
        if (tx1 >= 32 && tx0 < 64)
            r1 = (tx0 <= 32 ? ~0u : ~0u << (tx0 - 32)) & (tx1 >= 63 ? ~0u : (2u << (tx1 - 32)) - 1);
        for (int ty = ty0; ty <= ty1; ty++) {
            need[b][ty][0] |= r0;
            need[b][ty][1] |= r1;
        }
    }
    for (int b = 0; b < 4; b++) {
        BgCache *c = &gBgCache[b];
        bool palLeft = false;
        uint16_t *tex = (uint16_t *)s->bg[b]->data;
        if (++sGlSameGen == 0) { // (GlBgTile: none written yet in this layer)
            memset(sGlSame, 0, sizeof(sGlSame));
            sGlSameGen = 1;
        }
        {
            for (int ty = needLo[b]; ty <= needHi[b]; ty++)
                for (int w = 0; w < 2; w++) {
                // (a word of the marks at a time: most of a frame's tiles have none)
                uint32_t range = need[b][ty][w];
                for (uint32_t bits = (s->dirty[b][ty][w] | s->palPending[b][ty][w]) & range; bits; bits &= bits - 1) {
                    int tx = w * 32 + __builtin_ctz(bits);
                    uint32_t bit = 1u << (tx & 31);
                    uint32_t *dirty = &s->dirty[b][ty][w], *pal = &s->palPending[b][ty][w];
                    if (*dirty & bit) {
                        if (budget <= 0)
                            continue;
                        budget--;
                    } else if (*pal & bit) {
                        if (palBudget <= 0) {
                            palLeft = true;
                            continue;
                        }
                        palBudget--;
                        sGlFramePalTiles++;
                    } else {
                        continue;
                    }
                    *dirty &= ~bit;
                    *pal &= ~bit;
                    GlBgTile(s, c, b, tex, tx, ty);
                    sGlFrameTiles++;
                }
                }
        }
        // (sa3-3ds: the tiles decoded ahead and not shown, a part a frame:
        // shown first later, they'd all be written in that frame; not
        // while the screen is dark, a scene's new tiles have the frame then)
        if (s->warmAny[b] && budget > (1 << 29)) {
            int warmBudget = GL_WARM_TILES;
            bool left = false;
            for (int ty = 0; ty < 64 && !left; ty++)
                for (int w = 0; w < 2; w++) {
                    uint32_t *wm = &s->warm[b][ty][w], *dirty = &s->dirty[b][ty][w];
                    for (uint32_t bits = *wm; bits; bits &= bits - 1) {
                        int tx = w * 32 + __builtin_ctz(bits);
                        uint32_t bit = 1u << (tx & 31);
                        if (*dirty & bit) {
                            if (warmBudget <= 0) {
                                left = true;
                                break;
                            }
                            warmBudget--;
                            *dirty &= ~bit;
                            s->palPending[b][ty][w] &= ~bit;
                            GlBgTile(s, c, b, tex, tx, ty);
                            sGlFrameTiles++;
                        }
                        *wm &= ~bit;
                    }
                    if (left)
                        break;
                }
            if (!left)
                s->warmAny[b] = false;
        }
        if (!palLeft && s->palAny[b]) { // (those not shown: written when they are, whole: as if decoded again)
            for (int ty = 0; ty < 64; ty++)
                for (int w = 0; w < 2; w++) {
                    s->dirty[b][ty][w] |= s->palPending[b][ty][w];
                    s->palPending[b][ty][w] = 0;
                }
            s->palAny[b] = false;
        }
        GlFlush(s->bg[b]);
    }
}

// A set's sprites: the slots band k shows (shows: per slot, bit k) that were
// made again, or whose bank's colours changed in it (those not shown: later)
static void GlSetObj(GlSet *s, int si, const GpuList *l, unsigned changedObj, const uint8_t *shows, int k)
{
    uint16_t *obj = (uint16_t *)s->obj->data;
    uint8_t bit = (uint8_t)(1u << si);
    sGlLo = GL_TEX;
    sGlHi = 0;
    // (sa3-3ds: every slot only to mark those of a bank whose colours
    // changed; then only those shown (gGpuObjUsed): going through all
    // 1448, more than once a frame with the water's line, cost 0.3 ms each
    // on an Old 3DS)
    if (changedObj)
        for (int i = 0; i < GPU_OBJ_SLOTS; i++) {
            GpuObjSlot *o = &gGpuObjSlots[i];
            if (o->look && (o->bank == 0xFFFF || ((changedObj >> o->bank) & 1)))
                o->gpuDirty |= bit;
        }
    for (int n = 0; n < gGpuObjUsedN; n++) {
        int i = gGpuObjUsed[n];
        GpuObjSlot *o = &gGpuObjSlots[i];
        if (!o->look)
            continue;
        if (!(o->gpuDirty & bit) || o->used != l->frame || (shows && !((shows[i] >> k) & 1)))
            continue;
        o->gpuDirty &= (uint8_t)~bit;
        int oy = o->y + o->uy;
        if (sGlObjStage && sGlStagedSet[i] == si + 1 && sGlStagedBuilt[i] == o->built && sGlStagedVer[i] == s->objVer) {
            int ox = o->x + o->ux; // (made early: GpuDraw_StageObjs; a row of a slot's tiles is together)
            for (int ty = oy >> 3; ty < (oy + o->h) >> 3; ty++)
                memcpy(GlObjTile(obj, ox >> 3, ty), GlObjTile(sGlObjStage, ox >> 3, ty), (size_t)(o->w >> 3) * 128);
        } else {
            GlObjSlotTiles(o, obj, s->lut);
        }
        sSumObjTiles += (uint32_t)((o->w >> 3) * (o->h >> 3));
        GlTouch(oy, oy + o->h);
    }
    GlFlush(s->obj);
}

static void GpuListUpload(const GpuList *l)
{
    u64 start = svcGetSystemTick();
    sGlFrameTiles = 0;
    sGlFramePalTiles = 0;
    sGlFrameFlush = 0;
    const int nSets = sGlBands ? 2 : 1;
    const bool band = sGlBands && l->palLine < l->h;
    // The caches' marks (tiles decoded again), into every set's: each set
    // clears its own as it writes them (sa3-3ds: the second set kept the
    // cache's marks it never cleared, and wrote its tiles every frame)
    // (sa3-3ds: only a cache that marked some: gpuAny, warmedAny)
    for (int b = 0; b < 4; b++) {
        BgCache *c = &gBgCache[b];
        for (int ty = 0; c->gpuAny && ty < 64; ty++)
            for (int w = 0; w < 2; w++) {
                uint32_t m = c->gpuDirty[ty][w];
                if (!m)
                    continue;
                for (int si = 0; si < nSets; si++)
                    sGlSet[si].dirty[b][ty][w] |= m;
                c->gpuDirty[ty][w] = 0;
            }
        c->gpuAny = 0;
        // (sa3-3ds: the tiles decoded ahead, BgCache_Warm: GlSetBg)
        for (int ty = 0; c->warmedAny && ty < 64; ty++)
            for (int w = 0; w < 2; w++) {
                uint32_t m = c->warmed[ty][w];
                if (!m)
                    continue;
                for (int si = 0; si < nSets; si++) {
                    sGlSet[si].warm[b][ty][w] |= m;
                    sGlSet[si].warmAny[b] = true;
                }
                c->warmed[ty][w] = 0;
            }
        c->warmedAny = 0;
    }
    // sa3-3ds: the water's (gpulist.h: tint): the backgrounds from one set,
    // coloured as above the water (bgBase), the GPU tinting them below it;
    // the sprites as each band's. (Else each band from a set of its own.)
    const bool tint = band ? l->tint[1] : l->tint[0];
    sGlTint[0] = sGlTint[1] = 0;
    unsigned changedObj[2] = { 0, 0 };
    if (tint) {
        const uint16_t *obj0 = &l->base[256], *obj1 = band ? &l->base1[256] : obj0;
        if (!sGlBands) {
            sGlMap[0] = sGlMap[1] = 0;
        } else if (!band) {
            int d0 = GlSetDiffPart(&sGlSet[0], obj0, 256, 512), d1 = GlSetDiffPart(&sGlSet[1], obj0, 256, 512);
            sGlMap[0] = d1 < d0 ? 1 : d0 < d1 ? 0 : sGlMap[0];
            sGlMap[1] = 1 - sGlMap[0];
        } else {
            int a = GlSetDiffPart(&sGlSet[0], obj0, 256, 512) + GlSetDiffPart(&sGlSet[1], obj1, 256, 512);
            int b = GlSetDiffPart(&sGlSet[1], obj0, 256, 512) + GlSetDiffPart(&sGlSet[0], obj1, 256, 512);
            sGlMap[0] = b < a ? 1 : 0;
            sGlMap[1] = 1 - sGlMap[0];
        }
        int bgSet = 0;
        if (sGlBands) {
            int d0 = GlSetDiffPart(&sGlSet[0], l->bgBase, 0, 256), d1 = GlSetDiffPart(&sGlSet[1], l->bgBase, 0, 256);
            bgSet = d1 < d0 ? 1 : d0 < d1 ? 0 : sGlMapBg[0];
        }
        sGlMapBg[0] = sGlMapBg[1] = bgSet;
        sGlTint[0] = l->tint[0];
        sGlTint[1] = l->tint[1];
        // (each set's colours: the backgrounds' bgBase in the background
        // set, each band's sprites' in its; the rest as they were)
        for (int si = 0; si < (sGlBands ? 2 : 1); si++) {
            bool isBg = si == bgSet, isObj0 = si == sGlMap[0], isObj1 = band && si == sGlMap[1];
            if (!isBg && !isObj0 && !isObj1)
                continue;
            GlSet *st = &sGlSet[si];
            static uint16_t comp[512];
            for (int i = 0; i < 256; i++)
                comp[i] = isBg || !st->lastOk ? l->bgBase[i] : st->lastBase[i];
            for (int i = 0; i < 256; i++)
                comp[256 + i] = isObj0 ? obj0[i] : isObj1 ? obj1[i] : st->lastOk ? st->lastBase[256 + i] : obj0[i];
            unsigned ch = GlSetPalette(st, l, comp, GPU_PAL_STEADY); // (the palettes as they are, as a frame's without bands)
            if (isObj0)
                changedObj[0] = ch;
            if (isObj1)
                changedObj[1] = ch;
        }
        GlSetBg(&sGlSet[bgSet], l, -1);
        GlAffUpload(l, sGlSet[bgSet].tab256);
    } else {
    // Which set each band draws from: the nearest colours (a set that had
    // the palettes: none written again)
    if (!sGlBands) {
        sGlMap[0] = sGlMap[1] = 0;
    } else if (!band) {
        int d0 = GlSetDiff(&sGlSet[0], l->base), d1 = GlSetDiff(&sGlSet[1], l->base);
        sGlMap[0] = d1 < d0 ? 1 : d0 < d1 ? 0 : sGlMap[0];
        sGlMap[1] = 1 - sGlMap[0];
    } else {
        int a = GlSetDiff(&sGlSet[0], l->base) + GlSetDiff(&sGlSet[1], l->base1);
        int b = GlSetDiff(&sGlSet[1], l->base) + GlSetDiff(&sGlSet[0], l->base1);
        sGlMap[0] = b < a ? 1 : 0;
        sGlMap[1] = 1 - sGlMap[0];
    }
    changedObj[0] = GlSetPalette(&sGlSet[sGlMap[0]], l, l->base, l->palette);
    if (band)
        changedObj[1] = GlSetPalette(&sGlSet[sGlMap[1]], l, l->base1, l->palette);
    GlSetBg(&sGlSet[sGlMap[0]], l, 0);
    if (band)
        GlSetBg(&sGlSet[sGlMap[1]], l, 1);
    GlAffUpload(l, sGlSet[sGlMap[0]].tab256);
    sGlMapBg[0] = sGlMap[0];
    sGlMapBg[1] = sGlMap[1];
    }
    u64 t1 = svcGetSystemTick();
    sGlFrameBg = t1 - start;
    // The strips (pixels): the tiles their rectangles read, each once and
    // whole (gGpuStrip has this frame's rows; texels of a tile no rectangle
    // reads are never shown)
    static uint32_t stripTiles[GL_TEX / 8][GL_TEX / 8 / 32];
    int stripTy0 = GL_TEX / 8, stripTy1 = 0;
    for (int i = 0; i < l->quadCount; i++) {
        const GpuQuad *q = &l->quads[i];
        if (q->tex != GTEX_STRIP || q->w <= 0 || q->h <= 0)
            continue;
        int ty0 = q->sy >> 3, ty1 = (q->sy + q->h - 1) >> 3;
        for (int ty = ty0; ty <= ty1; ty++)
            for (int tx = q->sx >> 3; tx <= (q->sx + q->w - 1) >> 3; tx++)
                stripTiles[ty][tx >> 5] |= 1u << (tx & 31);
        if (ty0 < stripTy0) stripTy0 = ty0;
        if (ty1 + 1 > stripTy1) stripTy1 = ty1 + 1;
    }
    sGlLo = GL_TEX;
    sGlHi = 0;
    uint16_t *strip = (uint16_t *)sGlStrip.data;
    for (int ty = stripTy0; ty < stripTy1; ty++) {
        for (int w = 0; w < GL_TEX / 8 / 32; w++)
            for (uint32_t bits = stripTiles[ty][w]; bits; bits &= bits - 1) {
                int tx = w * 32 + __builtin_ctz(bits);
                uint32_t buf32[32];
                for (int r = 0; r < 8; r++) {
                    const uint16_t *src = &gGpuStrip[ty * 8 + r][tx * 8];
                    const uint8_t *m = sGlPair[sGlFlip ? 7 - r : r];
                    for (int k = 0; k < 4; k++)
                        buf32[m[k]] = To5551x2(src[2 * k] | ((uint32_t)src[2 * k + 1] << 16));
                }
                memcpy(GlTile(strip, tx, ty), buf32, sizeof(buf32));
            }
        memset(stripTiles[ty], 0, sizeof(stripTiles[ty]));
        GlTouch(ty * 8, ty * 8 + 8);
    }
    GlFlush(&sGlStrip);
    u64 t2 = svcGetSystemTick();
    sGlFrameStrip = t2 - t1;
    // The sprites: with two bands, each set only the slots its band shows
    // (a slot found by its rectangle's texels: a map of the texture's tiles)
    static uint8_t shows[GPU_OBJ_SLOTS];
    if (band) {
        static int16_t cellSlot[GL_TEX / 8][GL_OBJ_W / 8];
        for (int n = 0; n < gGpuObjUsedN; n++) { // (sa3-3ds: only the slots shown)
            int i = gGpuObjUsed[n];
            const GpuObjSlot *o = &gGpuObjSlots[i];
            shows[i] = 0;
            if (!o->look || o->used != l->frame)
                continue;
            int ox = o->x + o->ux, oy = o->y + o->uy;
            for (int ty = oy >> 3; ty < (oy + o->h) >> 3; ty++)
                for (int tx = ox >> 3; tx < (ox + o->w) >> 3; tx++)
                    cellSlot[ty][tx] = (int16_t)i;
        }
        for (int i = 0; i < l->quadCount; i++) {
            const GpuQuad *q = &l->quads[i];
            int u, v;
            if (q->tex == GTEX_OBJ) {
                u = q->sx;
                v = q->sy;
            } else if (q->tex == GTEX_OBJAFF) {
                u = l->objAff[q->sx].tu;
                v = l->objAff[q->sx].tv;
            } else {
                continue;
            }
            if (u < 0 || v < 0 || u >= GL_OBJ_W || v >= GL_TEX)
                continue;
            int si = cellSlot[v >> 3][u >> 3];
            const GpuObjSlot *o = &gGpuObjSlots[si];
            if (o->used == l->frame && u >= o->x + o->ux && v >= o->y + o->uy
                && u < o->x + o->ux + o->w && v < o->y + o->uy + o->h)
                shows[si] |= (uint8_t)(1u << q->pal);
        }
    }
    GlSetObj(&sGlSet[sGlMap[0]], sGlMap[0], l, changedObj[0], band ? shows : NULL, 0);
    if (band)
        GlSetObj(&sGlSet[sGlMap[1]], sGlMap[1], l, changedObj[1], shows, 1);
    sGlStageSet = sGlMap[0]; // (next frame's new sprites: made ready for this one)
#ifdef GL_SIM_CHECK
    { // (tools/host/gpusim.c: every sprite rectangle's tiles in its band's set as they should be)
        extern long gGlSimChecked, gGlSimBad;
        for (int i = 0; i < l->quadCount; i++) {
            const GpuQuad *q = &l->quads[i];
            if (q->tex != GTEX_OBJ)
                continue;
            GlSet *st = &sGlSet[sGlMap[q->pal & 1]];
            for (int ty = q->sy >> 3; ty < (q->sy + q->h + 7) >> 3; ty++)
                for (int tx = q->sx >> 3; tx < (q->sx + q->w + 7) >> 3; tx++) {
                    uint32_t buf32[32];
                    for (int r = 0; r < 8; r++) {
                        const uint16_t *src = &gGpuObj[ty * 8 + r][tx * 8];
                        const uint8_t *m = sGlPair[sGlFlip ? 7 - r : r];
                        for (int k = 0; k < 4; k++) {
                            unsigned a = src[2 * k], b = src[2 * k + 1];
                            uint32_t ta = (a & 0x8000) ? 0 : st->lut[256 + (a & 0xFF)];
                            uint32_t tb = (b & 0x8000) ? 0 : st->lut[256 + (b & 0xFF)];
                            buf32[m[k]] = ta | (tb << 16);
                        }
                    }
                    gGlSimChecked++;
                    if (memcmp(GlObjTile((uint16_t *)st->obj->data, tx, ty), buf32, sizeof(buf32)))
                        gGlSimBad++;
                }
        }
    }
#endif
    u64 t3 = svcGetSystemTick();
    sGlFrameObj = t3 - t2;
    sGlUploadTicks += t3 - start;
    sSumBg += sGlFrameBg;
    sSumStrip += sGlFrameStrip;
    sSumObj += sGlFrameObj;
    sSumFlush += sGlFrameFlush;
    sSumTiles += (uint32_t)sGlFrameTiles;
    sSumBands += band;
    sSumTinted += tint;
}

// A texture coordinate: v at the top edge of image row y (v = 0: the top row,
// as the picture textures; where the row is in memory is GlTexel's)
static inline float GlV(int y)
{
    return (float)y / GL_TEX;
}

static int sGlState = -1; // (the last GlSetBlend's, -1: unknown)
static void GlSetBlend(bool blend, int stencilRef, GPU_TESTFUNC test, GPU_STENCILOP pass)
{
    int state = (blend ? 1 : 0) | (stencilRef << 1) | ((int)test << 3) | ((int)pass << 7);
    if (state == sGlState)
        return;
    sGlState = state;
    if (blend)
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_CONSTANT_COLOR, GPU_CONSTANT_ALPHA, GPU_ONE, GPU_ZERO);
    else
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    C3D_StencilTest(true, test, stencilRef, 0x01, 0xFF); // (bit 0 tested: a second target; bit 1: to be faded, sa3-3ds)
    C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, pass);
}

// sa3-3ds: where the windows leave the fade out (the list's noFade, of the
// kind `all`): the stencil's bit 1 cleared, the colours kept (blended:
// none of the drawing's own)
static void GlNoFade(const GpuList *l, int all, float px, float py, float sx, float sy)
{
    int any = 0, n = 0; // (n: the rectangles in the vertex buffer)
    for (int i = 0; i < l->noFadeN; i++) {
        if (l->noFade[i].all != all)
            continue;
        if (!any) {
            C3D_TexEnv *ne = C3D_GetTexEnv(0);
            C3D_TexEnvInit(ne);
            C3D_TexEnvSrc(ne, C3D_Both, GPU_CONSTANT, GPU_CONSTANT, GPU_CONSTANT);
            C3D_TexEnvFunc(ne, C3D_Both, GPU_REPLACE);
            C3D_TexEnvInit(C3D_GetTexEnv(1));
            C3D_TexEnvInit(C3D_GetTexEnv(2));
            C3D_AlphaTest(false, GPU_ALWAYS, 0);
            C3D_StencilTest(true, GPU_ALWAYS, 0, 0x00, 0x02);
            C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_REPLACE);
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ZERO, GPU_ONE, GPU_ZERO, GPU_ONE);
            sGlState = -1;
            any = 1;
        }
        int nx0 = l->noFade[i].x0, ny0 = l->noFade[i].y0, nx1 = l->noFade[i].x1, ny1 = l->noFade[i].y1;
        if (l->zoom > 1) { // (sa3-3ds: the zoom's part of it, made bigger as the picture is: gpulist.h, zoom)
            if (nx0 < l->zoomSrc[0]) nx0 = l->zoomSrc[0];
            if (ny0 < l->zoomSrc[1]) ny0 = l->zoomSrc[1];
            if (nx1 > l->zoomSrc[2]) nx1 = l->zoomSrc[2];
            if (ny1 > l->zoomSrc[3]) ny1 = l->zoomSrc[3];
            if (nx0 >= nx1 || ny0 >= ny1)
                continue;
            nx0 = l->zoomDst[0] + (nx0 - l->zoomSrc[0]) * l->zoom;
            nx1 = l->zoomDst[0] + (nx1 - l->zoomSrc[0]) * l->zoom;
            ny0 = l->zoomDst[1] + (ny0 - l->zoomSrc[1]) * l->zoom;
            ny1 = l->zoomDst[1] + (ny1 - l->zoomSrc[1]) * l->zoom;
        }
        float x0 = px + nx0 * sx, y0 = py + ny0 * sy;
        float x1 = px + nx1 * sx, y1 = py + ny1 * sy;
        // (sa3-3ds: into the vertex buffer, all drawn at once below: one
        // drawn at a time, a line's each (Nonaggression's beams, a window a
        // line), cost up to 9 ms a frame on an Old 3DS)
        if (sGlVboUsed + 6 <= GL_VBO_VERTS) {
            float *v = sGlVbo[sGlVboCur] + (sGlVboUsed + n * 6) * 5;
            if (sGlVboUsed + (n + 1) * 6 <= GL_VBO_VERTS) {
                const float c[6][2] = { { x0, y0 }, { x1, y0 }, { x0, y1 }, { x1, y0 }, { x1, y1 }, { x0, y1 } };
                for (int k = 0; k < 6; k++, v += 5) {
                    v[0] = c[k][0]; v[1] = c[k][1]; v[2] = 0.5f; v[3] = 0.0f; v[4] = 0.0f;
                }
                n++;
                continue;
            }
        }
        C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
        C3D_ImmSendAttrib(x0, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x1, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x0, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x1, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmDrawEnd();
    }
    if (n) {
        C3D_DrawArrays(GPU_TRIANGLES, sGlVboUsed, n * 6);
        sGlVboUsed += n * 6;
    }
}

// The list on its screen: picture (x, y, w, h) on the screen is the frame
// The list on `target`: the frame at (fx, fy), fw x fh
// sa3-3ds: a batch's rectangles in the order they're sent (perm): a blended
// layer's grouped by their blending's amounts (the same layer's don't
// overlap: any order), each group a run (its alpha, its vertices); else as
// they came, one run. Returns the runs.
static int GlAlphaRuns(const GpuList *l, int blend, const uint8_t *alpha, int n, uint8_t *perm, uint8_t *runA, uint16_t *runV)
{
    if (!blend) {
        for (int k = 0; k < n; k++)
            perm[k] = (uint8_t)k;
        runA[0] = alpha[0];
        runV[0] = (uint16_t)(n * 6);
        return 1;
    }
    static uint8_t done[128];
    memset(done, 0, (size_t)n);
    int runs = 0, t = 0;
    for (int k = 0; k < n; k++) {
        if (done[k])
            continue;
        unsigned ea = l->alphaEva[alpha[k]], eb = l->alphaEvb[alpha[k]];
        runA[runs] = alpha[k];
        runV[runs] = 0;
        for (int j = k; j < n; j++)
            if (!done[j] && l->alphaEva[alpha[j]] == ea && l->alphaEvb[alpha[j]] == eb) {
                done[j] = 1;
                perm[t++] = (uint8_t)j;
                runV[runs] += 6;
            }
        runs++;
    }
    return runs;
}

// sa3-3ds: the 3D picture (gpudraw.h: gGlEye), as M2's 3D Classics: a layer's
// depth by its GBA priority, the backmost background (3) furthest in, the
// one in front (0: the HUD's sprites) out of the screen; a sprite a little in
// front of the backgrounds of its priority. The stages (their layers'
// priorities): the backdrop (BG0 and BG3: 2) deep; the level's two layers
// (BG1: 0, BG2: 1) at one depth, just behind the screen (a loop's halves are
// one on each, the players passing between them: at their priorities'
// depths they stood apart); the players and objects (sprites, 1) at the
// screen; the HUD (sprites, 0) out of it.
float gGlEye;
const float gGlDepthBgDefault[4] = { -0.5f, -0.5f, 2.0f, 0.95f };
const float gGlDepthObjDefault[4] = { -0.5f, 0.0f, 0.0f, -0.5f };
float gGlDepthBg[4] = { -0.5f, -0.5f, 2.0f, 0.95f };   // (main.c's 3D menu, with debug.txt: changed there)
float gGlDepthObj[4] = { -0.5f, 0.0f, 0.0f, -0.5f };
static inline float GlDepth(uint16_t key)
{
    int prio = (key >> 8) & 3;
    return (key & 128) ? gGlDepthBg[prio] : gGlDepthObj[prio];
}

static void GpuDrawList(C3D_RenderTarget *target, const C3D_Mtx *proj, const GpuList *l, const GpuQuad *quads,
                        int quadCount, unsigned level, int fx, int fy, int fw, int fh)
{
    const float sx = (float)fw / sGlFrameW, sy = (float)fh / sGlFrameH;
    const float px = fx + sGlOx * sx, py = fy + sGlOy * sy;
    const float pxBase = px; // (sa3-3ds: each quad's moved by its depth for the eye: gGlEye)
    C3D_Tex *texs[9] = { &sGlBg[0], &sGlBg[1], &sGlBg[2], &sGlBg[3], &sGlStrip, &sGlObj, &sGlAff[0], &sGlAff[1], &sGlObj };
    // (sa3-3ds: the second texture set's (GlSet; a band's: sGlMap); the strips and planes: the one)
    C3D_Tex *texsB[9] = { &sGlBg1[0], &sGlBg1[1], &sGlBg1[2], &sGlBg1[3], &sGlStrip, &sGlObj1, &sGlAff[0], &sGlAff[1], &sGlObj1 };
    static uint16_t order[GPU_MAX_QUADS], start[1024];

    // (sa3-3ds: the GBA's brightening or darkening, l->hwFadeOn: the picture
    // drawn as it is, each pixel's stencil bit 1 set where it is to be faded
    // (its top a first target of the fade: not GQ_PREFADED; not a
    // semi-transparent sprite blended with a second target, which the GBA
    // doesn't fade, nor what it blends with), the fade drawn over those last)
    const int hw = l->hwFadeOn;
    C3D_RenderTargetClear(target, C3D_CLEAR_ALL, 0x000000FF,
                          (u32)((l->bdSecond ? 1 : 0) | (hw && !l->bdNoFade ? 2 : 0)) << 24);
    C3D_FrameDrawOn(target);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, sProjLoc, proj);
    C3D_DepthTest(true, GPU_ALWAYS, GPU_WRITE_COLOR); // (no depth: the stencil's ops on "pass")
    sGlVboCur ^= 1;
    sGlVboUsed = 0;
    float *vbo = sGlVbo[sGlVboCur];
    C3D_BufInfo *bufInfo = C3D_GetBufInfo();
    BufInfo_Init(bufInfo);
    BufInfo_Add(bufInfo, vbo, 5 * sizeof(float), 2, 0x10);

    // The backdrop: the list's area in its colour (base entry 0, faded, and
    // as the screen change fades)
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    unsigned rgb[3];
    for (int k = 0; k < 3; k++) {
        unsigned c8 = ((l->base[0] >> (5 * k)) & 31) * 255 / 31;
        unsigned f = hw ? c8 : c8 * l->fade.mul / 256 + l->fade.add[k]; // (sa3-3ds: the GBA's fade: after)
        rgb[k] = (f > 255 ? 255 : f) * level / 255;
    }
    unsigned r = rgb[0], g = rgb[1], b = rgb[2];
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_CONSTANT, GPU_CONSTANT, GPU_CONSTANT);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    C3D_TexEnvColor(env, 0xFF000000 | (b << 16) | (g << 8) | r);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    if (l->border & 0x8000) {
        // The framed view's border in the picture's colour (gPortBorderFill):
        // the whole frame, the backdrop drawn over it
        unsigned c[3];
        for (int k = 0; k < 3; k++)
            c[k] = ((l->border >> (5 * k)) & 31) * 255 / 31 * level / 255;
        C3D_TexEnvColor(env, 0xFF000000 | (c[2] << 16) | (c[1] << 8) | c[0]);
        float x0 = (float)fx, y0 = (float)fy;
        float x1 = x0 + (float)fw, y1 = y0 + (float)fh;
        C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
        C3D_ImmSendAttrib(x0, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x1, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x0, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x1, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmDrawEnd();
        C3D_TexEnvColor(env, 0xFF000000 | (b << 16) | (g << 8) | r);
        C3D_DirtyTexEnv(env); // (sent again: the border's draw sent its colour)
    }
    // (sa3-3ds: the framed view, the letterboxed view: the backdrop only in
    // the list's rectangle; outside it the list's colour, unfaded, and not a
    // second target: its stencil bits cleared)
    const int rectPart = l->rect[0] > 0 || l->rect[1] > 0 || l->rect[2] < l->w || l->rect[3] < l->h;
    if (rectPart) {
        unsigned c[3];
        for (int k = 0; k < 3; k++)
            c[k] = ((l->outside >> (5 * k)) & 31) * 255 / 31 * level / 255;
        C3D_TexEnvColor(env, 0xFF000000 | (c[2] << 16) | (c[1] << 8) | c[0]);
        C3D_StencilTest(true, GPU_ALWAYS, 0, 0xFF, 0x03);
        C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_REPLACE);
        float x0 = px, y0 = py, x1 = px + l->w * sx, y1 = py + l->h * sy;
        C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
        C3D_ImmSendAttrib(x0, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x1, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x0, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x1, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmDrawEnd();
        C3D_TexEnvColor(env, 0xFF000000 | (b << 16) | (g << 8) | r);
        C3D_DirtyTexEnv(env);
        C3D_StencilTest(true, GPU_ALWAYS, (l->bdSecond ? 1 : 0) | (hw && !l->bdNoFade ? 2 : 0), 0xFF, 0x03);
    }
    {
        float x0 = px, y0 = py, x1 = px + l->w * sx, y1 = py + l->h * sy;
        if (rectPart) {
            x0 = px + l->rect[0] * sx; y0 = py + l->rect[1] * sy;
            x1 = px + l->rect[2] * sx; y1 = py + l->rect[3] * sy;
        }
        C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
        C3D_ImmSendAttrib(x0, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x1, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x0, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x1, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmDrawEnd();
        // (sa3-3ds: below the second palettes' line, their backdrop, over it)
        float yb = py + l->palLine * sy;
        if (sGlBands && l->palLine < l->h && yb < y1) {
            if (yb > y0)
                y0 = yb;
            unsigned cb[3];
            for (int k = 0; k < 3; k++) {
                unsigned c8 = ((l->backdrop1 >> (5 * k)) & 31) * 255 / 31;
                unsigned f = hw ? c8 : c8 * l->fade.mul / 256 + l->fade.add[k];
                cb[k] = (f > 255 ? 255 : f) * level / 255;
            }
            C3D_TexEnvColor(env, 0xFF000000 | (cb[2] << 16) | (cb[1] << 8) | cb[0]);
            C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
            C3D_ImmSendAttrib(x0, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
            C3D_ImmSendAttrib(x1, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
            C3D_ImmSendAttrib(x0, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
            C3D_ImmSendAttrib(x1, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
            C3D_ImmDrawEnd();
        }
        if (rectPart)
            C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
    }

    if (hw)
        GlNoFade(l, 0, px, py, sx, sy);

    // The rectangles: texel * mul + add (the list's fade: stages 0 and 1; not
    // for those already coloured, GQ_PREFADED), times the screen change
    // fade's grey (stage 2); transparent texels left out
    env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_CONSTANT, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env, C3D_RGB, GPU_MODULATE);
    C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
    C3D_TexEnv *env1 = C3D_GetTexEnv(1);
    C3D_TexEnvInit(env1);
    C3D_TexEnvSrc(env1, C3D_Both, GPU_PREVIOUS, GPU_CONSTANT, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env1, C3D_RGB, GPU_ADD);
    C3D_TexEnvFunc(env1, C3D_Alpha, GPU_REPLACE);
    C3D_TexEnv *env2 = C3D_GetTexEnv(2);
    C3D_TexEnvInit(env2);
    C3D_TexEnvSrc(env2, C3D_Both, GPU_PREVIOUS, GPU_CONSTANT, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env2, C3D_RGB, GPU_MODULATE);
    C3D_TexEnvFunc(env2, C3D_Alpha, GPU_REPLACE);
    C3D_TexEnvColor(env2, 0xFF000000 | (level << 16) | (level << 8) | level);
    unsigned mul = l->fade.mul >= 256 ? 255 : l->fade.mul;
    const u32 fadeMul = 0xFF000000 | (mul << 16) | (mul << 8) | mul;
    const u32 fadeAdd = 0xFF000000 | ((u32)l->fade.add[2] << 16) | ((u32)l->fade.add[1] << 8) | l->fade.add[0];
    // sa3-3ds: the water's tint (gpulist.h: tint): texel * 3/4 + the water's
    // colour / 4 (less a shade: the game's sum drops the low bits), then the
    // list's fade over it: one multiply and add, in the same two stages
    unsigned tintK[3];
    for (int k = 0; k < 3; k++) {
        int m8 = ((l->tintColor >> (5 * k)) & 31) * 255 / 31;
        int v = (m8 - 33) / 4; // (m / 4 - 255 / 31)
        tintK[k] = v < 0 ? 0 : (unsigned)v;
    }
    const unsigned tintMul = 191; // (3/4)
    u32 tintMulFade = 0xFF000000 | (mul * tintMul / 255) * 0x010101u, tintAddFade = 0xFF000000;
    for (int k = 0; k < 3; k++) {
        unsigned v = l->fade.add[k] + tintK[k] * mul / 255;
        tintAddFade |= (v > 255 ? 255 : v) << (8 * k);
    }
    const u32 tintMulOnly = 0xFF000000 | tintMul * 0x010101u;
    const u32 tintAddOnly = 0xFF000000 | (tintK[2] << 16) | (tintK[1] << 8) | tintK[0];
    int prefadedNow = -1;
    C3D_AlphaTest(true, GPU_GREATER, 0);
    sGlState = -1;
    int alphaNow = -1; // (sa3-3ds: the blending amounts set: the list's alphaEva/Evb[n])

    // Back to front: the keys from the largest down (each key's in the order added)
    memset(start, 0, sizeof(start));
    for (int i = 0; i < quadCount; i++)
        start[1023 - (quads[i].key & 1023)]++;
    for (int k = 0, sum = 0; k < 1024; k++) {
        int c = start[k];
        start[k] = (uint16_t)sum;
        sum += c;
    }
    for (int i = 0; i < quadCount; i++)
        order[start[1023 - (quads[i].key & 1023)]++] = (uint16_t)i;
    // sa3-3ds: a layer's (a key's) rectangles grouped by how they're drawn,
    // in the order each kind first comes: a layer's never overlap, nor a
    // sprite's pieces if none meet (checked). Cut by a window shaped line
    // by line (Nonaggression's beams: brightened in it, not out of it),
    // each line's pieces changed between the kinds: a batch each.
    for (int a = 0; a < quadCount;) {
        int b = a + 1;
        uint16_t key = quads[order[a]].key;
        while (b < quadCount && quads[order[b]].key == key)
            b++;
        int n = b - a, ok = n > 2;
        if (ok && !(key & 0x80)) { // (a sprite's: only if no two pieces meet)
            ok = n <= 64;
            for (int i = a; i < b && ok; i++)
                for (int j = i + 1; j < b && ok; j++) {
                    const GpuQuad *p = &quads[order[i]], *q = &quads[order[j]];
                    ok = p->dx + p->w <= q->dx || q->dx + q->w <= p->dx || p->dy + p->h <= q->dy || q->dy + q->h <= p->dy;
                }
        }
        if (ok) {
            uint32_t kinds[8];
            int kn = 0;
            static uint16_t tmp[GPU_MAX_QUADS];
            static uint8_t kindOf[GPU_MAX_QUADS];
            for (int i = a; i < b && ok; i++) {
                const GpuQuad *q = &quads[order[i]];
                uint32_t k = (uint32_t)(q->flags & (GQ_BLEND | GQ_SECOND | GQ_PREFADED)) | ((uint32_t)q->alpha << 8)
                             | ((uint32_t)q->tex << 16) | ((uint32_t)(q->pal & 1) << 24);
                int m = 0;
                while (m < kn && kinds[m] != k)
                    m++;
                if (m == kn) {
                    if (kn == 8)
                        ok = 0;
                    else
                        kinds[kn++] = k;
                }
                kindOf[i - a] = (uint8_t)m;
            }
            if (ok && kn > 1) {
                int t = 0;
                for (int m = 0; m < kn; m++)
                    for (int i = a; i < b; i++)
                        if (kindOf[i - a] == m)
                            tmp[t++] = order[i];
                memcpy(&order[a], tmp, (size_t)n * sizeof(tmp[0]));
            }
        }
        a = b;
    }
    // sa3-3ds: with the water's line, the first band's rectangles, then the
    // second's (each in its order): what's drawn above the line can't meet
    // what's below it, so only the order of those that can meet is kept;
    // in their order, the sprites changed texture set at each band's piece
    // (41 batches a frame, not 5). Only if every rectangle is in its band.
    if (l->palLine > 0 && l->palLine < l->h) {
        bool apart = true;
        for (int i = 0; i < quadCount && apart; i++) {
            const GpuQuad *q = &quads[i];
            apart = q->pal ? q->dy >= l->palLine : q->dy + q->h <= l->palLine;
        }
        if (apart) {
            static uint16_t second[GPU_MAX_QUADS];
            int n0 = 0, n1 = 0;
            for (int n = 0; n < quadCount; n++) {
                uint16_t i = order[n];
                if (quads[i].pal)
                    second[n1++] = i;
                else
                    order[n0++] = i;
            }
            memcpy(&order[n0], second, (size_t)n1 * sizeof(second[0]));
        }
    }

    // Batches: the rectangles in a row with the same texture and state go in
    // one draw (as triangles); a first target's (two passes) only with its
    // own layer's (the same key: they don't overlap, so each pass can take
    // them all), as overlapping ones must be drawn in their order
    typedef struct { float x0, y0, x1, y1, u0, v0, u1, v1, u2, v2; } GlRect; // (u2, v2: the bottom left's, u1, v1 the top right's: an affine plane's; else u0, v1 / u1, v0)
    static GlRect batch[128];
    // (sa3-3ds: each one's alpha: a blended layer's rectangles go in one
    // batch whatever their alphas (the credits' band: a line each, its own
    // alpha: 300 draws a frame, each two passes' state); the first pass
    // draws them all, the blended one a draw a run of the same alpha)
    static uint8_t batchAlpha[128];
    int runN = 0;
    static uint8_t runA[128], perm[128];
    int bMixed = 0;
    static int16_t batchBox[128][4]; // (sa3-3ds: each one's screen rectangle: another layer's (key) joins if it overlaps none)
    static uint16_t runV[128];
    int bn = 0, bTex = -1, bFlags = 0, bKey = -1, bAlpha = 0, boundTex = -1, bSet = 0, bTint = 0; // (bSet: the band's textures; bTint: the water's tint)
#define GL_BIND() do { int ti_ = bTex + (bSet ? 16 : 0); \
        if (ti_ != boundTex) { C3D_TexBind(0, bSet ? texsB[bTex] : texs[bTex]); boundTex = ti_; } } while (0)
#define GL_DRAW_PASSES(firstV, countV) do { \
            int passes = (bFlags & GQ_BLEND) ? 2 : 1; \
            for (int pass = 0; pass < passes; pass++) { \
                int prefaded = (hw || (bFlags & GQ_PREFADED)) ? 1 : 0; \
                int fadeBit = (hw && !(bFlags & GQ_PREFADED)) ? 2 : 0; \
                if ((prefaded | bTint << 1) != prefadedNow) { \
                    if (bTint) { \
                        C3D_TexEnvColor(env, prefaded ? tintMulOnly : tintMulFade); \
                        C3D_TexEnvColor(env1, prefaded ? tintAddOnly : tintAddFade); \
                    } else { \
                        C3D_TexEnvColor(env, prefaded ? 0xFFFFFFFF : fadeMul); \
                        C3D_TexEnvColor(env1, prefaded ? 0xFF000000 : fadeAdd); \
                    } \
                    C3D_DirtyTexEnv(env); \
                    C3D_DirtyTexEnv(env1); \
                    prefadedNow = prefaded | bTint << 1; \
                } \
                if (passes == 1) /* covers; the flag: whether it is a second target (and to be faded) */ \
                    GlSetBlend(false, ((bFlags & GQ_SECOND) ? 1 : 0) | fadeBit, GPU_ALWAYS, GPU_STENCIL_REPLACE); \
                else if (pass == 0) /* a first target over what isn't a second one: as it is (faded as it is) */ \
                    GlSetBlend(false, fadeBit, GPU_EQUAL, GPU_STENCIL_REPLACE); \
                else { /* ... over a second target: blended, and the flags cleared (not faded) */ \
                    GlSetBlend(true, 1, GPU_EQUAL, GPU_STENCIL_ZERO); \
                    for (int ru = 0, fv = (firstV); ru < runN; fv += runV[ru], ru++) { \
                        if (runA[ru] != alphaNow) { \
                            unsigned eva = l->alphaEva[runA[ru]] * 255 / 16, evb = l->alphaEvb[runA[ru]] * 255 / 16; \
                            C3D_BlendingColor((evb << 24) | (eva << 16) | (eva << 8) | eva); \
                            alphaNow = runA[ru]; \
                        } \
                        C3D_DrawArrays(GPU_TRIANGLES, fv, runV[ru]); \
                    } \
                    continue; \
                } \
                C3D_DrawArrays(GPU_TRIANGLES, firstV, countV); \
            } \
    } while (0)
#define GL_FLUSH_BATCH() do { \
        if (bn) { \
            GL_BIND(); \
            int first = sGlVboUsed; \
            float *v = vbo + first * 5; \
            runN = GlAlphaRuns(l, (bFlags & GQ_BLEND) != 0, batchAlpha, bn, perm, runA, runV); \
            for (int k = 0; k < bn; k++, v += 30) { \
                const GlRect *r = &batch[perm[k]]; \
                float trU = r->u1, trV = r->v0, blU = r->u0, blV = r->v1, brU = r->u1, brV = r->v1; \
                if (bTex >= GTEX_AFF2) { /* (sa3-3ds: a parallelogram of the plane) */ \
                    trV = r->v1; blU = r->u2; blV = r->v2; \
                    brU = r->u1 + r->u2 - r->u0; brV = r->v1 + r->v2 - r->v0; \
                } \
                v[0] = r->x0;  v[1] = r->y0;  v[2] = 0.5f;  v[3] = r->u0;  v[4] = r->v0; \
                v[5] = r->x1;  v[6] = r->y0;  v[7] = 0.5f;  v[8] = trU;    v[9] = trV; \
                v[10] = r->x0; v[11] = r->y1; v[12] = 0.5f; v[13] = blU;   v[14] = blV; \
                v[15] = r->x1; v[16] = r->y0; v[17] = 0.5f; v[18] = trU;   v[19] = trV; \
                v[20] = r->x1; v[21] = r->y1; v[22] = 0.5f; v[23] = brU;   v[24] = brV; \
                v[25] = r->x0; v[26] = r->y1; v[27] = 0.5f; v[28] = blU;   v[29] = blV; \
            } \
            sGlVboUsed += bn * 6; \
            GL_DRAW_PASSES(first, bn * 6); \
            bn = 0; \
            bMixed = 0; \
        } \
    } while (0)

    for (int n = 0; n < quadCount; n++) {
        const GpuQuad *q = &quads[order[n]];
        // (sa3-3ds: a whole number of pixels: a sprite at a fraction of one was
        // sampled between its texels (pieces seamed, the HUD's digits torn))
        const float shiftS = gGlEye != 0.0f ? roundf(gGlEye * GlDepth(q->key) * sx) : 0.0f;
        const float px = pxBase + shiftS;
        // Cut to the list's area (sprites can reach past it); sa3-3ds: a
        // zoomed one (gpulist.h: zoom) to the zoom's part, drawn zoom times
        // as big from zoomDst (its texels the cut's: each zoom x zoom pixels)
        const int zm = GpuQuadZoomed(l, q) ? l->zoom : 1;
        // (sa3-3ds: a stretched background's (gpulist.h: stretchBg): cut to
        // the GBA screen's part, drawn over the whole list)
        const int st = GpuQuadStretched(l, q);
        const int ax0 = st ? l->stretchSrc[0] : zm > 1 ? l->zoomSrc[0] : 0, ay0 = st ? l->stretchSrc[1] : zm > 1 ? l->zoomSrc[1] : 0;
        const int ax1 = st ? l->stretchSrc[2] : zm > 1 ? l->zoomSrc[2] : l->w, ay1 = st ? l->stretchSrc[3] : zm > 1 ? l->zoomSrc[3] : l->h;
        const float stX = st ? (float)l->w / (float)(ax1 - ax0) : 1.0f, stY = st ? (float)l->h / (float)(ay1 - ay0) : 1.0f;
        int dx0 = q->dx, dy0 = q->dy, dx1 = q->dx + q->w, dy1 = q->dy + q->h;
        // (sa3-3ds: in 3D, cut where it's to be once moved: the list's area on
        // the screen, the part past its edge (gPort3DMargin's, a sprite's) in)
        const int mvl = (!st && zm == 1 && shiftS != 0.0f) ? (int)roundf(shiftS / sx) : 0;
        const int cutL = ax0 - mvl, cutR = ax1 - mvl;
        int cx0 = dx0 < cutL ? cutL : dx0, cy0 = dy0 < ay0 ? ay0 : dy0;
        int cx1 = dx1 > cutR ? cutR : dx1, cy1 = dy1 > ay1 ? ay1 : dy1;
        if (cx0 >= cx1 || cy0 >= cy1)
            continue;
#define GL_ZX(c) (st ? (int)((float)((c) - ax0) * stX + 0.5f) : zm > 1 ? l->zoomDst[0] + ((c) - ax0) * zm : (c))
#define GL_ZY(c) (st ? (int)((float)((c) - ay0) * stY + 0.5f) : zm > 1 ? l->zoomDst[1] + ((c) - ay0) * zm : (c))
#define GL_FX(c) (st ? (float)((c) - ax0) * stX : (float)GL_ZX(c))
#define GL_FY(c) (st ? (float)((c) - ay0) * stY : (float)GL_ZY(c))
        if (q->tex == GTEX_OBJAFF) {
            // sa3-3ds: a rotated sprite: the part of its cut rectangle whose
            // pixels read its picture (half a texel more all round: clear
            // texels there), as a polygon, its texels through the matrix
            GL_FLUSH_BATCH();
            const GpuObjAff *a = &l->objAff[q->sx];
            // (the picture's point at a pixel's centre (cx + 0.5): the
            // GBA's at the pixel's corner, X = x + pa * (cx - ox) + ...)
            float ax = (float)a->x - (float)a->pa * (0.5f + a->ox) - (float)a->pb * (0.5f + a->oy);
            float ay = (float)a->y - (float)a->pc * (0.5f + a->ox) - (float)a->pd * (0.5f + a->oy);
            float poly[2][12][2];
            int pn = 4, cur = 0;
            poly[0][0][0] = cx0; poly[0][0][1] = cy0;
            poly[0][1][0] = cx1; poly[0][1][1] = cy0;
            poly[0][2][0] = cx1; poly[0][2][1] = cy1;
            poly[0][3][0] = cx0; poly[0][3][1] = cy1;
            // (kept: A * x + B * y + C >= 0: X >= -128, X <= w * 256 + 128, the same for Y)
            float hp[4][3] = {
                { a->pa, a->pb, ax + 128.0f },
                { -(float)a->pa, -(float)a->pb, (float)a->w * 256.0f + 128.0f - ax },
                { a->pc, a->pd, ay + 128.0f },
                { -(float)a->pc, -(float)a->pd, (float)a->h * 256.0f + 128.0f - ay },
            };
            for (int e = 0; e < 4 && pn > 0; e++) {
                int nn = 0;
                for (int k = 0; k < pn; k++) {
                    const float *P = poly[cur][k], *Q = poly[cur][(k + 1) % pn];
                    float fp = hp[e][0] * P[0] + hp[e][1] * P[1] + hp[e][2];
                    float fq = hp[e][0] * Q[0] + hp[e][1] * Q[1] + hp[e][2];
                    if (fp >= 0) {
                        poly[cur ^ 1][nn][0] = P[0]; poly[cur ^ 1][nn][1] = P[1]; nn++;
                    }
                    if ((fp >= 0) != (fq >= 0) && nn < 12) {
                        float t = fp / (fp - fq);
                        poly[cur ^ 1][nn][0] = P[0] + (Q[0] - P[0]) * t;
                        poly[cur ^ 1][nn][1] = P[1] + (Q[1] - P[1]) * t;
                        nn++;
                    }
                }
                pn = nn;
                cur ^= 1;
            }
            if (pn < 3 || sGlVboUsed + (pn - 2) * 3 > GL_VBO_VERTS)
                continue;
            bTex = GTEX_OBJAFF;
            bSet = sGlMap[q->pal & 1];
            bTint = 0;
            bFlags = q->flags & (GQ_BLEND | GQ_SECOND | GQ_PREFADED);
            bKey = q->key;
            bAlpha = q->alpha;
            GL_BIND();
            // (the point read, past the GBA's: +0.5, as the planes', a margin
            // for the GPU's rounding. sa3-3ds: but a matrix of whole texels a
            // pixel (unscaled: the title cards' act emblem, at rest) has
            // every pixel's point at the same place in its texel, often its
            // edge: there the GPU's rounding read the texel before for some
            // columns or rows, so read each texel's middle instead)
            float mU = 0.5f, mV = 0.5f;
            if (!((a->pa | a->pb) & 255))
                mU = 128.0f - (float)(a->x & 255);
            if (!((a->pc | a->pd) & 255))
                mV = 128.0f - (float)(a->y & 255);
            int first = sGlVboUsed;
            float *v = vbo + first * 5;
            for (int k = 1; k + 1 < pn; k++) {
                const int idx[3] = { 0, k, k + 1 };
                for (int m = 0; m < 3; m++, v += 5) {
                    float X = poly[cur][idx[m]][0], Y = poly[cur][idx[m]][1];
                    float U = ax + a->pa * X + a->pb * Y + mU, V = ay + a->pc * X + a->pd * Y + mV;
                    v[0] = px + X * sx;
                    v[1] = py + Y * sy;
                    v[2] = 0.5f;
                    v[3] = ((float)a->tu + U / 256.0f) / GL_OBJ_W;
                    v[4] = ((float)a->tv + V / 256.0f) / GL_TEX;
                }
            }
            sGlVboUsed += (pn - 2) * 3;
            runN = 1;
            runA[0] = (uint8_t)bAlpha;
            runV[0] = (uint16_t)((pn - 2) * 3);
            GL_DRAW_PASSES(first, (pn - 2) * 3);
            bTex = -1;
            continue;
        }
        // The texels at the cut rectangle's edges (flips: read from the other end)
        int u0, u1, t0, t1;
        if (q->flags & GQ_HFLIP) { u0 = q->sx + (dx1 - cx0); u1 = q->sx + (dx1 - cx1); }
        else                     { u0 = q->sx + (cx0 - dx0); u1 = q->sx + (cx1 - dx0); }
        if (q->flags & GQ_VFLIP) { t0 = q->sy + (dy1 - cy0); t1 = q->sy + (dy1 - cy1); }
        else                     { t0 = q->sy + (cy0 - dy0); t1 = q->sy + (cy1 - dy0); }
        int flags = q->flags & (GQ_BLEND | GQ_SECOND | GQ_PREFADED);
        // (sa3-3ds: its band's texture set; the backgrounds' the water's, tinted: sGlMapBg)
        int set = q->tex <= GTEX_BG3 ? sGlMapBg[q->pal & 1] : q->tex == GTEX_OBJ ? sGlMap[q->pal & 1] : 0;
        int tinted = q->tex <= GTEX_BG3 && sGlTint[q->pal & 1];
        int ox0 = GL_ZX(cx0), oy0 = GL_ZY(cy0), ox1 = GL_ZX(cx1), oy1 = GL_ZY(cy1);
        bool apart = false; // (sa3-3ds: another layer's or sprite's, but over none of the batch's: the order between them doesn't matter)
        if (bn && (flags & GQ_BLEND) && (q->key != bKey || bMixed) && q->tex == bTex && set == bSet && tinted == bTint && flags == bFlags) {
            apart = true;
            for (int k = 0; k < bn && apart; k++)
                apart = ox0 >= batchBox[k][2] || ox1 <= batchBox[k][0] || oy0 >= batchBox[k][3] || oy1 <= batchBox[k][1];
        }
        if (bn && (q->tex != bTex || set != bSet || tinted != bTint || flags != bFlags || ((flags & GQ_BLEND) && (q->key != bKey || bMixed) && !apart)
                   || bn == (int)(sizeof(batch) / sizeof(batch[0]))))
            GL_FLUSH_BATCH();
        else if (bn && (flags & GQ_BLEND) && q->key != bKey)
            bMixed = 1; // (more than one layer's: each one joining checked against all)
        bTex = q->tex;
        bSet = set;
        bTint = tinted;
        bAlpha = q->alpha;
        bFlags = flags;
        bKey = q->key;
        batchAlpha[bn] = (uint8_t)q->alpha;
        batchBox[bn][0] = (int16_t)ox0; batchBox[bn][1] = (int16_t)oy0;
        batchBox[bn][2] = (int16_t)ox1; batchBox[bn][3] = (int16_t)oy1;
        GlRect *r = &batch[bn++];
        r->x0 = px + GL_FX(cx0) * sx; r->y0 = py + GL_FY(cy0) * sy; r->x1 = px + GL_FX(cx1) * sx; r->y1 = py + GL_FY(cy1) * sy;
        if (q->tex >= GTEX_AFF2) {
            // (sa3-3ds: the plane's point at the cut rectangle's corners (its
            // pixels sampled at their centres, as the GBA at their corners:
            // half a pixel back), in texture units; a repeating plane's moved
            // by whole planes near 0, for the GPU's precision)
            const GpuAffQuad *a = &l->aff[q->sx];
            float S = (float)sGlAffSize[q->tex - GTEX_AFF2] * 256.0f;
            if (S <= 0.0f)
                { bn--; continue; }
            float ux = (float)(cx0 - dx0) - 0.5f, uy = (float)(cy0 - dy0) - 0.5f;
            float w = (float)(cx1 - cx0), h = (float)(cy1 - cy0);
            // (+0.5: half of the GBA's step, a margin for the GPU's rounding: its points are whole steps.
            // sa3-3ds: a matrix of whole texels a pixel: each texel's middle, as the rotated sprites' above)
            float mX = !((a->pa | a->pb) & 255) ? 128.0f - (float)(a->x & 255) : 0.5f;
            float mY = !((a->pc | a->pd) & 255) ? 128.0f - (float)(a->y & 255) : 0.5f;
            float X = (float)a->x + mX + a->pa * ux + a->pb * uy, Y = (float)a->y + mY + a->pc * ux + a->pd * uy;
            if (gGpuAff[q->tex - GTEX_AFF2].wrap) {
                X -= S * floorf(X / S);
                Y -= S * floorf(Y / S);
            }
            r->u0 = X / S;                     r->v0 = Y / S;
            r->u1 = (X + a->pa * w) / S;       r->v1 = (Y + a->pc * w) / S;
            r->u2 = (X + a->pb * h) / S;       r->v2 = (Y + a->pd * h) / S;
            continue;
        }
        float texW = q->tex == GTEX_OBJ ? (float)GL_OBJ_W : (float)GL_TEX; // (sa3-3ds: the sprites' is wider)
        r->u0 = (float)u0 / texW; r->u1 = (float)u1 / texW; r->v0 = GlV(t0); r->v1 = GlV(t1);
        if (q->flags & GQ_STRETCH) { // (sa3-3ds: one texel column all along: within it)
            r->u0 = ((float)q->sx + 0.25f) / GL_TEX;
            r->u1 = ((float)q->sx + 0.75f) / GL_TEX;
        }
    }
    GL_FLUSH_BATCH();
#undef GL_FLUSH_BATCH
#undef GL_BIND
#undef GL_ZX
#undef GL_ZY
#undef GL_FX
#undef GL_FY

    // sa3-3ds: the GBA's fade, where the stencil's bit 1 says: each channel
    // times mul / 256 (the blending's constant colour), plus add (the
    // screen change fade's grey on it, as the rectangles have)
    if (hw)
        GlNoFade(l, 1, px, py, sx, sy);
    if (hw) {
        unsigned m = l->fade.mul >= 256 ? 255 : l->fade.mul;
        unsigned a[3];
        for (int k = 0; k < 3; k++)
            a[k] = (unsigned)l->fade.add[k] * level / 255;
        // (C3D_GetTexEnv again: it marks the stages to be sent; the
        // pointers from before the rectangles' draws don't, and the GPU
        // would keep their texel stages: a brightening drawn as a darkening)
        env = C3D_GetTexEnv(0);
        C3D_TexEnvInit(env);
        C3D_TexEnvSrc(env, C3D_Both, GPU_CONSTANT, GPU_CONSTANT, GPU_CONSTANT);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
        C3D_TexEnvColor(env, 0xFF000000 | (a[2] << 16) | (a[1] << 8) | a[0]);
        C3D_TexEnvInit(C3D_GetTexEnv(1));
        C3D_TexEnvInit(C3D_GetTexEnv(2));
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
        C3D_StencilTest(true, GPU_EQUAL, 2, 0x02, 0x00);
        C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_KEEP);
        C3D_BlendingColor(0xFF000000 | (m << 16) | (m << 8) | m);
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_CONSTANT_COLOR, GPU_ONE, GPU_ZERO);
        float x0 = px, y0 = py, x1 = px + l->w * sx, y1 = py + l->h * sy;
        C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
        C3D_ImmSendAttrib(x0, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x1, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x0, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmSendAttrib(x1, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
        C3D_ImmDrawEnd();
    }
    // sa3-3ds: the framed view's picture frame (gpulist.h: decor), last,
    // its colours as they are (the screen change fade's grey on them)
    if (l->decorOn) {
        env = C3D_GetTexEnv(0);
        C3D_TexEnvInit(env);
        C3D_TexEnvSrc(env, C3D_Both, GPU_CONSTANT, GPU_CONSTANT, GPU_CONSTANT);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
        C3D_TexEnvInit(C3D_GetTexEnv(1));
        C3D_TexEnvInit(C3D_GetTexEnv(2));
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
        C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
        sGlState = -1;
        for (int i = 0; i < 5; i++) {
            unsigned c[3];
            for (int k = 0; k < 3; k++)
                c[k] = ((l->decorC[i] >> (5 * k)) & 31) * 255 / 31 * level / 255;
            C3D_TexEnvColor(env, 0xFF000000 | (c[2] << 16) | (c[1] << 8) | c[0]);
            C3D_DirtyTexEnv(env);
            // (the ring's pixels: columns l..r, rows t..b, one wide)
            int L = l->decor[0] - 5 + i, R = l->decor[2] + 4 - i, T = l->decor[1] - 5 + i, B = l->decor[3] + 4 - i;
            const int side[4][4] = { { L, T, R + 1, T + 1 }, { L, B, R + 1, B + 1 }, { L, T, L + 1, B + 1 }, { R, T, R + 1, B + 1 } };
            for (int e = 0; e < 4; e++) {
                int x0 = side[e][0] < 0 ? 0 : side[e][0], y0 = side[e][1] < 0 ? 0 : side[e][1];
                int x1 = side[e][2] > l->w ? l->w : side[e][2], y1 = side[e][3] > l->h ? l->h : side[e][3];
                if (x0 >= x1 || y0 >= y1)
                    continue;
                float fx0 = px + x0 * sx, fy0 = py + y0 * sy, fx1 = px + x1 * sx, fy1 = py + y1 * sy;
                C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
                C3D_ImmSendAttrib(fx0, fy0, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
                C3D_ImmSendAttrib(fx1, fy0, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
                C3D_ImmSendAttrib(fx0, fy1, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
                C3D_ImmSendAttrib(fx1, fy1, 0.5f, 0.0f); C3D_ImmSendAttrib(0.0f, 0.0f, 0.0f, 0.0f);
                C3D_ImmDrawEnd();
            }
        }
    }
    if (sGlVboUsed)
        GlFlushRange(vbo, sGlVboUsed * 5 * sizeof(float));

    // Back to how the pictures are drawn
    C3D_TexEnvInit(C3D_GetTexEnv(1));
    C3D_TexEnvInit(C3D_GetTexEnv(2));
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
}


// Scaled: the list 1:1 into the canvas, then the canvas on the screen,
// bilinear (the edges' pixels at the edges' texel centres: nothing past the
// frame blended in)
static void GpuDrawCanvas(C3D_RenderTarget *target, const C3D_Mtx *proj, const GpuList *l, const GpuQuad *quads,
                          int quadCount, unsigned level, int x, int y, int w, int h)
{
    GpuDrawList(sCanvasTarget, &sProjCanvas, l, quads, quadCount, level, 0, 0, sGlFrameW, sGlFrameH);
    float x0 = (float)x, y0 = (float)y;
    float x1 = (float)(x + w), y1 = (float)(y + h);
    float u0 = 0.5f / CANVAS_W, u1 = (sGlFrameW - 0.5f) / CANVAS_W;
    float v0 = 0.5f / CANVAS_H, v1 = (sGlFrameH - 0.5f) / CANVAS_H;
    if (!sCanvasFlip) {
        v0 = 1.0f - v0;
        v1 = 1.0f - v1;
    }
    C3D_RenderTargetClear(target, C3D_CLEAR_ALL, 0x000000FF, 0); // black borders
    C3D_FrameDrawOn(target);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, sProjLoc, proj);
    C3D_TexEnv *env = C3D_GetTexEnv(0); // (the screen change fade: in the canvas already)
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_TEXTURE0, GPU_TEXTURE0);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    C3D_TexBind(0, &sCanvas);
    C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
    C3D_ImmSendAttrib(x0, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(u0, v0, 0.0f, 0.0f);
    C3D_ImmSendAttrib(x1, y0, 0.5f, 0.0f); C3D_ImmSendAttrib(u1, v0, 0.0f, 0.0f);
    C3D_ImmSendAttrib(x0, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(u0, v1, 0.0f, 0.0f);
    C3D_ImmSendAttrib(x1, y1, 0.5f, 0.0f); C3D_ImmSendAttrib(u1, v1, 0.0f, 0.0f);
    C3D_ImmDrawEnd();
}


void GpuDraw_List(C3D_RenderTarget *target, const C3D_Mtx *proj, int x, int y, int w, int h)
{
    GpuListUpload(&gGpuList);
    GpuDraw_ListAgain(target, proj, x, y, w, h);
}

// sa3-3ds: the same list drawn again (the 3D picture's other eye): its textures already sent
void GpuDraw_ListAgain(C3D_RenderTarget *target, const C3D_Mtx *proj, int x, int y, int w, int h)
{
    const GpuList *l = &gGpuList;
    sGlFrameW = l->w;
    sGlFrameH = l->h;
    sGlOx = sGlOy = 0;
    bool direct = (w == l->w && h == l->h) || sCanvasTarget == NULL || l->w > CANVAS_W || l->h > CANVAS_H;
    // (sa3-3ds: the whole picture darkened, gPortScreenDim 0-16: Settings' screen switch, as the screen change
    // fade's level)
    extern int gPortScreenDim;
    int dim = gPortScreenDim < 0 ? 0 : gPortScreenDim > 16 ? 16 : gPortScreenDim;
    unsigned level = 255u * (unsigned)(16 - dim) / 16u;
    if (direct)
        GpuDrawList(target, proj, l, l->quads, l->quadCount, level, x, y, w, h);
    else
        GpuDrawCanvas(target, proj, l, l->quads, l->quadCount, level, x, y, w, h);
}

float GpuDraw_TakeUploadMs(uint32_t lists, char *parts, int size)
{
    float k = lists ? 1000.0f / SYSCLOCK_ARM11 / lists : 0.0f;
    float ms = (float)sGlUploadTicks * k;
    int n = snprintf(parts, size, "backgrounds %.2f (%lu tiles) strips %.2f sprites %.2f (%lu tiles), of which flushing %.2f",
                     (double)(sSumBg * k), (unsigned long)(lists ? sSumTiles / lists : 0), (double)(sSumStrip * k),
                     (double)(sSumObj * k), (unsigned long)(lists ? sSumObjTiles / lists : 0), (double)(sSumFlush * k));
    if ((sSumBands || sSumTinted) && n > 0 && n < size) // (sa3-3ds: the water's)
        snprintf(parts + n, size - n, "; water: line in %lu frames, tinted %lu", (unsigned long)sSumBands, (unsigned long)sSumTinted);
    sGlUploadTicks = sSumBg = sSumStrip = sSumObj = sSumFlush = 0;
    sSumTiles = sSumObjTiles = 0;
    sSumBands = sSumTinted = 0;
    return ms;
}
