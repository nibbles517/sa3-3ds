// Drawing list: a frame of the main screen as rectangles for the GPU.
//
// Stage 1 of drawing on the GPU (docs/GPU.md). For a frame that only uses
// what the list can express, the renderer (ppu.c: Ppu_ListLine,
// Ppu_ListObjects) describes the frame instead of drawing it:
//   - the backgrounds as rectangles of their decoded maps (bgcache.h: each
//     layer's px, 512 pixels a row), one per run of lines that read the
//     same columns of consecutive rows (so a whole background is usually
//     one to four rectangles);
//   - what can't be read from a map that way (the wide view's HUD row, BG1's
//     side tiles, the full-screen tiled effects, lines decoded the slow way)
//     as line strips: those lines' pixels, copied into the strip texture;
//   - each sprite as one rectangle of the sprite texture, which holds its
//     pixels' colour numbers (flips are the rectangle's). A sprite keeps its
//     place in the texture from frame to frame (gGpuObjSlots) while its tiles
//     don't change, so it isn't made again (nor sent to the GPU again).
// Colours: the backgrounds' textures (from their caches' colour numbers),
// the sprites' and the backdrop are coloured from the list's base palette;
// the strips (and the backgrounds whose cache has no colour numbers) are
// pixels, already coloured (GQ_PREFADED). Fades: when every palette entry is
// the same fade of a colour of its own (port_view.h: gPortPalFade), the base
// palette is those colours and the fade is the list's (the GPU does it: the
// textures don't change during a fade); otherwise the base palette is the
// palettes as they are (no fade). Drawn in software, every colour is the
// palettes' as they are (the renderer's).
// Each rectangle has a key: what is in front of what (smaller: in front).
// Drawn back to front over the backdrop colour, with transparent texels
// (bit 15) left out, the rectangles make the picture the renderer would.
//
// Windows: a layer's pieces of a line are cut to where the windows show it.
// Alpha blending: each pixel keeps a flag (the GPU's stencil): whether what
// is there is a second target. A rectangle that is a first target (GQ_BLEND,
// where the windows allow the effect) blends with what is under it where the
// flag is set (eva/evb), else covers it; each rectangle sets the flag to
// whether it is a second target (GQ_SECOND). As the GBA blends a pixel's top
// layer with the one under it, this is exact while no layer is both a first
// and a second target (else the renderer draws the frame).
//
// GpuList_Draw draws a list in software (the test harness checks it against
// the renderer, frame by frame); the 3DS will hand it to the GPU.

#ifndef GPULIST_H
#define GPULIST_H

#include <stdint.h>
#include "port.h"

enum {
    GTEX_BG0, GTEX_BG1, GTEX_BG2, GTEX_BG3, // gBgCache[n].px (BGC_STRIDE pixels a row, 512 rows)
    GTEX_STRIP,                             // GPU_STRIP_W pixels a row, GPU_STRIP_ROWS rows
    GTEX_OBJ,                               // GPU_OBJ_W x GPU_OBJ_H
    GTEX_AFF2, GTEX_AFF3, // (sa3-3ds) an affine background's plane (gGpuAff): sx is its GpuAffQuad's index
    GTEX_OBJAFF, // (sa3-3ds) a rotated sprite: its picture, unrotated, on a slot of the sprite
                 // texture, read through its matrix: sx is its GpuObjAff's index
};
#define GPU_STRIP_W 512
#define GPU_STRIP_ROWS 512
#define GPU_MAX_NOFADE 512
#define GPU_OBJ_W 1024 // (sa3-3ds: twice as wide: the Options screen's rows filled the 32s)
#define GPU_OBJ_H 512
#define GPU_MAX_QUADS 4096
#define GPU_MAX_AFF 1024

enum { GQ_HFLIP = 1, GQ_VFLIP = 2, GQ_BLEND = 4, GQ_SECOND = 8, GQ_PREFADED = 16,
       GQ_STRETCH = 32 }; // (sa3-3ds: one texel column (sx) all along the rectangle)

typedef struct {
    uint8_t tex, flags; // GQ_*
    uint16_t key;      // in front: smaller (see GpuKeyBg / GpuKeyObj)
    int16_t dx, dy;    // where on the picture (sprites can start off it)
    int16_t w, h;
    int16_t sx, sy;    // the texture's texel at the rectangle's top left (before flips)
    uint8_t alpha;     // (sa3-3ds) its blending's amounts: the list's alphaEva/Evb[alpha]
    uint8_t pal;       // (sa3-3ds) its palettes: 0 the frame's first, 1 those from the list's palLine down
} GpuQuad;

// sa3-3ds: how many texel columns a rectangle reads (from sx): its width,
// but a stretched column's one (GQ_STRETCH). Its width there ran the tile
// ranges past the cache's 64 columns: the upload wrote the next row's
// first tiles a pixel row off, and cleared their marks (the main menu's
// glitched tiles, different each time it loaded).
static inline int GpuQuadTexW(const GpuQuad *q)
{
    return (q->flags & GQ_STRETCH) ? 1 : q->w;
}

// sa3-3ds: an affine background's rectangle: the plane's point (8 bits of
// fraction) at its top left pixel, and how it moves a pixel right (pa, pc)
// and a line down (pb, pd), as the GBA's
typedef struct {
    int32_t x, y;
    int16_t pa, pb, pc, pd;
} GpuAffQuad;

// sa3-3ds: a rotated (affine) sprite's rectangle (GTEX_OBJAFF): its
// picture's point (8 bits of fraction, in its pixels) at screen pixel
// (ox, oy), its bounding box's top left (the rectangle may be a part of the
// box: cut), and how it moves a pixel right (pa, pc) and down (pb, pd); the
// picture: w x h at texel (tu, tv) of the sprite texture, with clear texels
// around it (GPU_OBJAFF_BORDER), as the GBA reads it (outside: clear)
#define GPU_OBJAFF_BORDER 2
#define GPU_MAX_OBJAFF 256
typedef struct {
    int32_t x, y;
    int16_t pa, pb, pc, pd;
    int16_t ox, oy;
    uint16_t tu, tv;
    uint8_t w, h;
} GpuObjAff;

// sa3-3ds: an affine background's plane (BG2: 0, BG3: 1) as colour numbers
// (256 colours; 0 clear), made again where its map or tiles changed; the
// GPU's copy: its 8 x 8 cells marked (dirty) until it takes them
#define GPU_AFF_MAX 1024
typedef struct {
    int size, wrap;          // pixels square (128-1024); whether it repeats
    uint16_t cnt;            // the BGxCNT it was made with
    uint32_t frame;          // the list's frame it was made for
    int all;                 // all of it made again (the GPU's copy whole)
    uint32_t dirty[GPU_AFF_MAX / 8][GPU_AFF_MAX / 8 / 32];
    uint8_t *idx;            // size x size
} GpuAffPlane;
extern GpuAffPlane gGpuAff[2];

// Within a priority, sprites (lower OAM index in front) before BG0..BG3
static inline uint16_t GpuKeyObj(int prio, int oam) { return (uint16_t)(prio * 256 + oam); }
static inline uint16_t GpuKeyBg(int prio, int bg) { return (uint16_t)(prio * 256 + 128 + bg); }

typedef struct {
    int w, h;          // the picture: w x h pixels
    uint16_t backdrop; // BGR555
    uint8_t bdSecond;  // the backdrop is a second target
    uint8_t eva, evb;  // alpha blending's amounts (0-16)
    // sa3-3ds: ... each rectangle's (GpuQuad.alpha: BLDALPHA changing down
    // the screen, the Options screen's rows); [0] eva, evb's
#define GPU_MAX_ALPHA 256 // (sa3-3ds: one a line at most; the credits' names fade in and out line by line: 16 not enough)
    int alphaN;
    uint8_t alphaEva[GPU_MAX_ALPHA], alphaEvb[GPU_MAX_ALPHA];
    uint16_t base[512];// the base palette (BGR555): what the textures are coloured from
    PortPalFade fade;  // ... and the fade on it (mul 256, add 0: none)
    int fadeOn;        // (the fade isn't none)
    int palette;       // GPU_PAL_* (the meter)
    uint16_t objBanks; // the OBJ palette banks the sprites use (bit n: bank n)
    uint32_t usedBanks;// the palette banks the frame shows (bits 0-15 BG, 16-31 OBJ: GpuList_Palette; sa3-3ds: all, unless a palette fade asked)
    int quadCount;
    GpuQuad quads[GPU_MAX_QUADS];
    int stripRows;
    uint32_t frame;    // (counts the listed frames: the sprite slots' ages)
    int full;          // something didn't fit: the list can't be used
    int fallback;      // why the renderer couldn't describe the frame (GPU_WHY_*), 0: it could
    uint16_t border;   // the framed view's border colour (BGR555) | 0x8000; 0: black (gPortBorderFill)
    // sa3-3ds: the GBA's brightening or darkening (BLDCNT effect 2, 3; the
    // game's fades), the same on every line: as the fade above, for the
    // rectangles of its first targets (the others: GQ_PREFADED) and the
    // backdrop if it is one (bdNoFade: not)
    int hwFadeOn;
    uint8_t hwEffect, hwEvy; // (2 brighten, 3 darken; 1-16)
    uint8_t bdNoFade;
    PortPalFade hwFade;
    // sa3-3ds: where the windows leave the fade out: the backdrop there not
    // faded (all 0: the GPU's stencil bit 1 cleared there before the
    // rectangles are drawn), or, on lines with sprites that are its first
    // targets, nothing there (all 1: cleared after them)
    int noFadeN;
    struct { int16_t x0, y0, x1, y1, all; } noFade[GPU_MAX_NOFADE];
    // sa3-3ds: the framed view, the letterboxed view: the backdrop only in
    // this rectangle (x0, y0, x1, y1); outside it the picture is `outside`
    // (BGR555), neither faded nor a second target, and nothing else is there
    // but what the rectangles put there (the sprites in the bars)
    int16_t rect[4];
    uint16_t outside;
    int affN; // (sa3-3ds: affine backgrounds' rectangles, GTEX_AFF2/3)
    GpuAffQuad aff[GPU_MAX_AFF];
    int objAffN; // (sa3-3ds: rotated sprites' rectangles, GTEX_OBJAFF)
    GpuObjAff objAff[GPU_MAX_OBJAFF];
    // sa3-3ds: the palettes changed down the screen, once (the water's line:
    // its interrupt writes the underwater palettes): from line palLine (h:
    // none) the rectangles are coloured from the second palettes (GpuQuad.pal
    // 1: base1, the backdrop backdrop1). Both as they are (no palette fade:
    // GPU_PAL_OTHER). palRaw: each's colours, as the software drawing's.
    int palLine;
    uint16_t backdrop1;
    uint16_t base1[512];
    uint16_t palRaw[2][512];
    const uint16_t *palSrc[2]; // (ppu_frame.c: the palettes as they were, for GpuList_Palette)
    // sa3-3ds: the water's underwater colours made by the GPU (GpuList_Palette):
    // tint[k], band k's backgrounds (GTEX_BG0-3) drawn from the colours
    // bgBase, each tinted towards tintColor as the game's underwater ones
    // (about 3/4 its colour, 1/4 the water's: within a shade of them), so
    // the backgrounds need only one set of textures. Their own colours
    // otherwise (and in the software drawing, always).
    uint8_t tint[2];
    uint16_t tintColor;
    uint16_t bgBase[256];
    // sa3-3ds: the framed view's zoom (view.c: gPortFramedZoom, the
    // credits' pictures): the rectangles in zoomSrc (x0, y0, x1, y1) drawn
    // zoom times as big, zoomSrc's top left at zoomDst (x, y); the
    // backgrounds', and the sprites' too where zoomObj (else at their own
    // size and place, over them). 0: none.
    int zoom;
    int16_t zoomSrc[4], zoomDst[2];
    uint8_t zoomObj;
    // sa3-3ds: the framed view's stretched backgrounds (PORT_FRAME_STRETCH,
    // bit n: BGn): their rectangles (all in stretchSrc, the GBA screen's
    // part) drawn over the whole list, each pixel the texel under its
    // middle (as the renderer's FramedTextBg); 0: none
    uint8_t stretchBg;
    int16_t stretchSrc[4];
    // sa3-3ds: the framed view's picture frame (gPortFramedDecor) around
    // the picture decor (x0, y0, x1, y1), drawn last, as it is (its colours
    // decorC, from the outside in, already faded as the screen); decorOn 0: none
    uint8_t decorOn;
    int16_t decor[4];
    uint16_t decorC[5];
} GpuList;

// sa3-3ds: whether a rectangle is a stretched background's (the list's
// stretchBg: its key, GpuKeyBg's, says its layer)
static inline int GpuQuadStretched(const GpuList *l, const GpuQuad *q)
{
    return l->stretchBg && q->tex <= GTEX_STRIP && (q->key & 0xFC) == 0x80 && ((l->stretchBg >> (q->key & 3)) & 1);
}

// sa3-3ds: whether a rectangle is zoomed (the list's zoom)
static inline int GpuQuadZoomed(const GpuList *l, const GpuQuad *q)
{
    return l->zoom > 1 && (l->zoomObj || (q->tex != GTEX_OBJ && q->tex != GTEX_OBJAFF));
}


enum {
    GPU_WHY_NONE, GPU_WHY_BLANK, GPU_WHY_MODE, GPU_WHY_WINDOW, GPU_WHY_EFFECT, GPU_WHY_OBJ_CHANGE,
    GPU_WHY_OBJ_AFFINE, GPU_WHY_OBJ_SEMI, GPU_WHY_OBJ_MOSAIC, GPU_WHY_FULL, GPU_WHY_OBJ_WINDOW, GPU_WHY_OBJ_FULL, GPU_WHY_STRIP_FULL,
    GPU_WHY_PALETTE, GPU_WHY_VRAM, // (sa3-3ds: the palettes, or tiles or sprites, changed down the screen)
    GPU_WHY_FADE_SEMI, GPU_WHY_FADE_LINES, GPU_WHY_FADE_OBJ, // (sa3-3ds: a fade with semi-transparent sprites; changing down the screen; sprites partly in it)
    GPU_WHY_ZOOM, // (sa3-3ds: the framed view's zoom with what it can't take)
    GPU_WHY_COUNT
};
extern const char *const gGpuWhy[GPU_WHY_COUNT];

enum { GPU_PAL_STEADY, GPU_PAL_FADE, GPU_PAL_OTHER }; // the palettes: as their base; a fade of it; neither

extern GpuList gGpuList;
extern uint8_t gGpuListAlpha; // (sa3-3ds: the blending amounts' index for the rectangles the lines add now)
extern uint8_t gGpuListPal;   // (sa3-3ds: ... their palettes, GpuQuad.pal)
extern int gPortPalBands;     // (sa3-3ds: the backend can draw a second palettes' band (the 3DS: its textures))
// sa3-3ds: the sprites' rectangles cut at the list's palLine, those below
// it coloured from the second palettes; 0: no room
int GpuList_PalSplit(void);
extern uint16_t gGpuStrip[GPU_STRIP_ROWS][GPU_STRIP_W];
extern uint16_t gGpuObj[GPU_OBJ_H][GPU_OBJ_W]; // OBJ colour numbers (0-255), 0x8000: transparent

void GpuList_Begin(int w, int h);
// The base palette and the fade (once the frame is listed: from the palette
// banks it uses; the palettes don't change during a frame)
void GpuList_Palette(void);
void Port_GpuListCounts(uint32_t *listed, uint32_t why[GPU_WHY_COUNT]); // (frame.c)

// A background's line (ppu.c): screen x xa..xb-1 read from cache layer bg's
// row y, from column x0 at screen x xa (wrapping at the map's width wPx);
// key: its place in front; flags: GQ_BLEND, GQ_SECOND.
void GpuList_BgLine(int line, int bg, uint16_t key, int flags, int y, int x0, int wPx, int xa, int xb);
// Line `line` is the line before's again, a row further down each
// background (frame.c: its registers and windows the same): the line
// before's rectangles made a line taller. 0: not possible (described anew).
extern int *gGpuObjCount, gGpuObjMax; // (GpuList_Obj's rectangles: ppu_frame.c)
int GpuList_RepeatLine(int line);
int GpuList_RepeatLayer(int line, int bg);
void GpuList_LinesDone(void); // (sa3-3ds: after a frame's last line: the repeated lines' heights)
void GpuList_BackdropLine(int line, uint16_t color, int xa, int xb); // (sa3-3ds)
// (sa3-3ds) ... a column of it (x0) carried on, screen x xa..xb-1
void GpuList_BgStretch(int line, int bg, uint16_t key, int flags, int y, int x0, int xa, int xb);
int GpuList_NoFadeLine(int line, int x0, int x1, int all); // (sa3-3ds: 0: too many)
void GpuList_NoFadeRepeat(int line);
int GpuList_AffPrepare(int i, uint16_t cnt); // (sa3-3ds: the plane, once a frame; 0: can't)
void GpuList_AffLine(int line, int i, uint16_t key, int flags, int xa, int xb, int32_t x, int32_t y,
                     int16_t pa, int16_t pb, int16_t pc, int16_t pd);
void GpuList_AffRepeat(int line); // (the line before's rectangles a line taller: a line repeating it)
// ... or its pixels (px: the line's, screen x 0 on), xa..xb-1 of them
void GpuList_StripLine(int line, int bg, uint16_t key, int flags, const uint16_t *px, int xa, int xb);
// A sprite at (x, y), w x h, whose look is `look` (its tiles, size, colours,
// palette bank: GpuObjLook): its rectangle, on its slot of the sprite texture.
// Returns where its pixels go (GPU_OBJ_W a row) if they must be made (a new
// slot, or its tiles changed since: changed, the frame they last did), else
// NULL with *made set; NULL with gGpuList.full set: no room. bank: its
// palette bank (0xFFFF: 256 colours).
uint16_t *GpuList_Obj(int x, int y, int w, int h, int flags, uint16_t key, uint32_t look, uint32_t changed,
                      uint16_t bank, int *made);
// The OBJ tiles (sprite VRAM, 1024 of 32 bytes): the frame each last changed
// (GpuList_ObjTiles compares them with a copy: once a frame, before the sprites)
extern uint32_t gGpuObjTileChanged[1024];
int GpuList_ObjOverlap(const GpuQuad *a, const GpuQuad *b);
void GpuList_ObjTiles(const uint8_t *objVram);
// sa3-3ds: a rotated sprite (bounding box at (x, y), bw x bh; its picture
// w x h, its point at the box's top left (X0, Y0), its matrix): its
// rectangle (GTEX_OBJAFF), its picture on a slot of the texture's size
// class `size` (at least its larger side and twice GPU_OBJAFF_BORDER); look:
// the picture's, not the matrix's (made once while it turns). Returns the
// slot's top left (all of it to be made: clear, the picture at
// ((size - w) / 2, (size - h) / 2)) as GpuList_Obj does; NULL with *made
// -1: no slot free (not the list's failure: the sprite made the old way).
uint16_t *GpuList_ObjAff(int x, int y, int bw, int bh, int flags, uint16_t key, uint32_t look, uint32_t changed,
                         uint16_t bank, int *made, int size, int w, int h, int32_t X0, int32_t Y0,
                         int16_t pa, int16_t pb, int16_t pc, int16_t pd);
// sa3-3ds: a rotated sprite's slot (size) for a w x h picture: the part
// of it made and sent to the GPU (its offsets, whole tiles): the picture,
// at ((size - w) / 2, (size - h) / 2), and its clear border; the rest is
// never read (a 64-pixel picture: 9 x 9 tiles of the slot's 16 x 16)
static inline void GpuObjAffPart(int size, int w, int h, int *x0, int *y0, int *x1, int *y1)
{
    int ox = (size - w) / 2, oy = (size - h) / 2;
    *x0 = (ox - GPU_OBJAFF_BORDER) & ~7;
    *y0 = (oy - GPU_OBJAFF_BORDER) & ~7;
    *x1 = (ox + w + GPU_OBJAFF_BORDER + 7) & ~7;
    *y1 = (oy + h + GPU_OBJAFF_BORDER + 7) & ~7;
}
// The pixels GpuList_Obj last asked for won't be made after all (the frame
// isn't listed): its slot forgotten, so it isn't taken as made later
void GpuList_ObjForget(void);
extern int gGpuObjLastSlot; // (sa3-3ds: the slot GpuList_Obj or GpuList_ObjAff last gave a quad)
static inline uint32_t GpuObjLook(unsigned tile, int shape, int size, int color256, unsigned bank, int oneD)
{
    return 0x80000000u | (tile & 0x3FF) | ((unsigned)shape << 10) | ((unsigned)size << 12) | ((unsigned)color256 << 14)
         | ((bank & 15) << 15) | ((unsigned)oneD << 19);
}

// The sprite texture's slots: size classes (64, 32, 16, 8 pixels), a part
// of the texture each (sa3-3ds: 1024 x 512: 32, 128, 256 and 1024 slots;
// and 8 of 128, for rotated sprites' 64-pixel pictures: GpuList_ObjAff)
#define GPU_OBJ_SLOTS (32 + 128 + 256 + 1024 + 8)
typedef struct {
    uint32_t look;     // (0: free)
    uint32_t used;     // the frame it was last shown
    uint32_t built;    // the frame its pixels were made
    uint16_t x, y;     // its place in the sprite texture
    uint16_t w, h;     // (sa3-3ds: the part sent to the GPU: from (x + ux, y + uy))
    uint8_t ux, uy;
    uint32_t check;    // (sa3-3ds: a content look's second hash: gGpuObjCheck)
    uint16_t bank;     // its palette bank (0xFFFF: 256 colours)
    uint8_t gpuDirty;  // made since the GPU's texture last had it
} GpuObjSlot;
extern GpuObjSlot gGpuObjSlots[GPU_OBJ_SLOTS];
// sa3-3ds: the slots this frame's list shows, each once (gGpuObjUsedN of
// them): the backend's look at them without going through them all
extern uint16_t gGpuObjUsed[GPU_OBJ_SLOTS];
extern int gGpuObjUsedN;
// sa3-3ds: for the next GpuList_Obj / GpuList_ObjAff: a content look's
// second hash (its slot found only if it has the same), 0 otherwise
extern uint32_t gGpuObjCheck;

// Draws the list in software: dst holds the picture (stride pixels a row)
void GpuList_Draw(const GpuList *l, uint16_t *dst, int stride);
// ... with these rectangles instead of its own
void GpuList_DrawQuads(const GpuList *l, const GpuQuad *quads, int count, uint16_t *dst, int stride);

#endif
