// sa3-3ds: pmd-red-3ds's background cache (port/core/bgcache.c at commit 9a79b39),
// unchanged but for a C SameBlocks for builds that aren't for ARM (the test).

// Background cache (see bgcache.h).

#include <string.h>
#include "port.h"
#include "bgcache.h"

#define TRANSPARENT 0x8000u
#define EDGE_TILE 0xF279 // as ppu.c
#define PAL16 ((const uint16_t *)gPortPltt)
#define HAS_ZERO_NIBBLE(v) ((((v) - 0x11111111u) & ~(v) & 0x88888888u) != 0)
#define HAS_ZERO_BYTE(v) ((((v) - 0x01010101u) & ~(v) & 0x80808080u) != 0)

BgCache gBgCache[4];

static uint32_t sCharCopy[0x10000 / 4];  // VRAM's tile data at the last Prepare
static uint8_t sCharChanged[0x10000 / 32]; // per 32 bytes: changed since then
static uint16_t sPalCopy[256];           // the background palettes, likewise
static int sCharFirst, sCharLast;        // the first and last changed 32 bytes (none: first > last)

// A byte of 16-colour tile data (two pixels) as their two colour numbers
// (0, or the bank's), for each bank
static uint16_t sNibPair[16][256];
static int sNibPairReady;
static void MakeNibPair(void)
{
    for (int bank = 0; bank < 16; bank++)
        for (int b = 0; b < 256; b++) {
            unsigned n0 = b & 15, n1 = b >> 4;
            sNibPair[bank][b] = (uint16_t)((n0 ? bank << 4 | n0 : 0) | ((n1 ? bank << 4 | n1 : 0) << 8));
        }
    sNibPairReady = 1;
}

// The map entry of tile (tx, ty), or -1 for one outside VRAM (drawn clear).
static inline int MapEntry(const BgCache *c, int tx, int ty)
{
    if (c->wideMap)
        return c->wideMap[ty * 64 + tx];
    unsigned block = ((ty >= 32) ? ((c->tilesW == 64) ? 2 : 1) : 0) + ((tx >= 32) ? 1 : 0);
    unsigned off = c->screenBase + block * 0x800 + (ty & 31) * 64 + (tx & 31) * 2;
    if (off + 1 >= 0x10000)
        return -1;
    return *(const uint16_t *)&gPortVram[off];
}

// (sa3-3ds: a bit of a word shared with the other core's lines; release:
// what was written before it is seen first)
#define BIT_SET(p, b) __atomic_fetch_or((p), (b), __ATOMIC_RELEASE)
#define BIT_CLEAR(p, b) __atomic_fetch_and((p), ~(b), __ATOMIC_RELEASE)

// sa3-3ds: while a frame to be listed is described (gBgCacheDeferPal: by
// one core), the tiles decoded this frame with colour numbers, by their map
// entry (DEC_SAME slots per cache, another generation's empty): one of the
// same entry is the same picture (the same tile data, VRAM as it is this
// frame), copied from it. Cyber Track's tile animations had a few hundred
// tiles a frame decoded again, mostly a few kinds repeated.
#define DEC_SAME 128
// (sa3-3ds: [4], the other core's while it helps, BgCache_Help: each
// core's copies from its own tiles only)
static struct { uint32_t gen; uint16_t entry, pos; } sDecSame[5][DEC_SAME];
static uint32_t sDecSameGen = 1;

static void DecodeTile(BgCache *c, int tx, int ty, int tab);
void BgCache_Decode(BgCache *c, int tx, int ty)
{
    DecodeTile(c, tx, ty, (int)(c - gBgCache));
}

static void DecodeTile(BgCache *c, int tx, int ty, int tab)
{
    int e = MapEntry(c, tx, ty);
    uint16_t *dst = &c->px[ty * 8 * BGC_STRIDE + tx * 8];
    uint8_t *dsti = &c->idx[ty * 8 * BGC_STRIDE + tx * 8];
    unsigned rows = 0; // 2 bits per row: 0 clear, 1 some, 2 opaque
    unsigned dPx = 0, dIdx = 0; // (whether the tile's pixels, colour numbers changed: the GPU's texture)
    int noPx = 0; // (below: the colours not made)

    if (gBgCacheDeferPal && c->indexOk && e >= 0 && !(PMD_WIDE_HACKS && c->wideMap && e == PORT_WIDE_BLACK)) {
        unsigned h = (((unsigned)e * 0x9E37u) >> 9) & (DEC_SAME - 1);
        int slot = -1;
        for (int n = 0; n < 8; n++, h = (h + 1) & (DEC_SAME - 1)) {
            if (sDecSame[tab][h].gen != sDecSameGen) {
                slot = (int)h;
                break;
            }
            if (sDecSame[tab][h].entry == (uint16_t)e
                && c->entry[sDecSame[tab][h].pos] == (uint16_t)e) { // (still that one's)
                int pos = sDecSame[tab][h].pos, sx = pos & 63, sy = pos >> 6;
                const uint16_t *spx = &c->px[sy * 8 * BGC_STRIDE + sx * 8];
                const uint8_t *sidx = &c->idx[sy * 8 * BGC_STRIDE + sx * 8];
                int sw = sx >> 5;
                uint32_t sbit = 1u << (sx & 31);
                for (int r = 0; r < 8; r++) {
                    uint32_t o0, o1, n0, n1;
                    memcpy(&o0, &dsti[r * BGC_STRIDE], 4);
                    memcpy(&o1, &dsti[r * BGC_STRIDE + 4], 4);
                    memcpy(&n0, &sidx[r * BGC_STRIDE], 4);
                    memcpy(&n1, &sidx[r * BGC_STRIDE + 4], 4);
                    dIdx |= (o0 ^ n0) | (o1 ^ n1);
                    memcpy(&dsti[r * BGC_STRIDE], &sidx[r * BGC_STRIDE], 8);
                    memcpy(&dst[r * BGC_STRIDE], &spx[r * BGC_STRIDE], 16);
                    int y = sy * 8 + r;
                    unsigned st = (c->full[y][sw] & sbit) ? 2 : (c->any[y][sw] & sbit) ? 1 : 0;
                    rows |= st << (r * 2);
                }
                // (as it was decoded: its colours made, or not)
                noPx = (c->recolor[sy][sw] & sbit) != 0;
                goto bits;
            }
        }
        if (slot >= 0) { // (noted: decoded below)
            sDecSame[tab][slot].gen = sDecSameGen;
            sDecSame[tab][slot].entry = (uint16_t)e;
            sDecSame[tab][slot].pos = (uint16_t)(ty * 64 + tx);
        }
    }

    if (e < 0 || (PMD_WIDE_HACKS && c->wideMap && e == PORT_WIDE_BLACK)) {
        uint16_t v = e < 0 ? TRANSPARENT : 0; // (the wide map's black: opaque)
        uint8_t n = e < 0 ? 0 : 0x10;
        for (int r = 0; r < 8; r++)
            for (int i = 0; i < 8; i++) {
                dPx |= dst[r * BGC_STRIDE + i] ^ v;
                dIdx |= dsti[r * BGC_STRIDE + i] ^ n;
                dst[r * BGC_STRIDE + i] = v;
                dsti[r * BGC_STRIDE + i] = n;
            }
        rows = e < 0 ? 0 : 0xAAAA;
    }
    else {
        uint16_t me = (uint16_t)e;
        if (c->edge && me == EDGE_TILE)
            me = 0;
        unsigned tile = me & 0x3FF;
        int hflip = (me & 0x400) != 0;
        // A row at a time: its 8 colour numbers as two words (pixels 0-3,
        // 4-7, in the screen's order), then their colours
        unsigned bank = (me >> 12) << 4;
        int vflip = (me & 0x800) != 0, cmpPx = !c->indexOk; // (the pixels only matter to the GPU without indexOk)
        // (sa3-3ds: a frame to be listed, colour numbers: only those made, the
        // GPU's textures are coloured from them; the lines, if this frame or
        // a later one is drawn here, look the colours up, byIndex, recolor,
        // until made again. Cyber Track's palette animations had most of a
        // frame's tiles decoded or recoloured just for colours not used.)
        noPx = c->indexOk && gBgCacheDeferPal;
        const int color256 = c->color256;
        const unsigned base = c->charBase + (color256 ? tile * 64 : tile * 32);
        const uint16_t *pair = sNibPair[bank >> 4]; // (16 colours: each byte, two pixels)
        const uint32_t *t32 = c->table32;
        for (int r = 0; r < 8; r++) {
            uint16_t *px = &dst[r * BGC_STRIDE];
            uint8_t *pi = &dsti[r * BGC_STRIDE];
            int ty8 = vflip ? 7 - r : r;
            unsigned st = 0;
            uint32_t lo, hi;
            if (color256) {
                unsigned a = base + ty8 * 8;
                lo = 0, hi = 0;
                if (a < 0x10000) {
                    lo = *(const uint32_t *)&gPortVram[a];
                    hi = *(const uint32_t *)&gPortVram[a + 4];
                }
                if (lo | hi)
                    st = (HAS_ZERO_BYTE(lo) || HAS_ZERO_BYTE(hi)) ? 1 : 2;
            }
            else {
                unsigned a = base + ty8 * 4;
                uint32_t row = (a < 0x10000) ? *(const uint32_t *)&gPortVram[a] : 0;
                if (row)
                    st = HAS_ZERO_NIBBLE(row) ? 1 : 2;
                lo = pair[row & 0xFF] | ((uint32_t)pair[(row >> 8) & 0xFF] << 16);
                hi = pair[(row >> 16) & 0xFF] | ((uint32_t)pair[row >> 24] << 16);
            }
            if (hflip) {
                uint32_t t = __builtin_bswap32(lo);
                lo = __builtin_bswap32(hi);
                hi = t;
            }
            uint32_t o0, o1;
            memcpy(&o0, pi, 4);
            memcpy(&o1, pi + 4, 4);
            dIdx |= (o0 ^ lo) | (o1 ^ hi);
            memcpy(pi, &lo, 4);
            memcpy(pi + 4, &hi, 4);
            rows |= st << (r * 2);
            if (noPx) { // (only which are clear, TRANSPARENT: the list's checks, gpulist.c)
                if (st != 1) {
                    uint32_t v = st ? 0 : TRANSPARENT * 0x10001u;
                    memcpy(px, &v, 4);
                    memcpy(px + 2, &v, 4);
                    memcpy(px + 4, &v, 4);
                    memcpy(px + 6, &v, 4);
                }
                else
                    for (int i = 0; i < 8; i++) {
                        unsigned n = (i < 4 ? lo >> (i * 8) : hi >> ((i - 4) * 8)) & 0xFF;
                        px[i] = n ? 0 : TRANSPARENT; // (a clear pixel's number: 0, sNibPair)
                    }
                continue;
            }
            uint32_t p0 = t32[lo & 0xFF] | (t32[(lo >> 8) & 0xFF] << 16);
            uint32_t p1 = t32[(lo >> 16) & 0xFF] | (t32[lo >> 24] << 16);
            uint32_t p2 = t32[hi & 0xFF] | (t32[(hi >> 8) & 0xFF] << 16);
            uint32_t p3 = t32[(hi >> 16) & 0xFF] | (t32[hi >> 24] << 16);
            if (cmpPx) {
                uint32_t q[4];
                memcpy(q, px, 16);
                dPx |= (q[0] ^ p0) | (q[1] ^ p1) | (q[2] ^ p2) | (q[3] ^ p3);
            }
            memcpy(px, &p0, 4);
            memcpy(px + 2, &p1, 4);
            memcpy(px + 4, &p2, 4);
            memcpy(px + 6, &p3, 4);
        }
    }
bits:
    // The row bits
    int w = tx >> 5;
    uint32_t bit = 1u << (tx & 31);
    // (sa3-3ds: atomically, with the pixels written first: the lines are
    // drawn on two cores, which can decode tiles of the same word's columns)
    for (int r = 0; r < 8; r++) {
        unsigned st = (rows >> (r * 2)) & 3;
        int y = ty * 8 + r;
        if (st) BIT_SET(&c->any[y][w], bit);
        else BIT_CLEAR(&c->any[y][w], bit);
        if (st == 2) BIT_SET(&c->full[y][w], bit);
        else BIT_CLEAR(&c->full[y][w], bit);
    }
    c->entry[ty * 64 + tx] = (uint16_t)e;
    if (noPx) { // (the colours made when not listing: PrepCatchUp, a pass over all)
        BIT_SET(&c->recolor[ty][w], bit);
        c->byIndex = 1;
        c->catchUp = 0;
    }
    else
        BIT_CLEAR(&c->recolor[ty][w], bit);
    BIT_CLEAR(&c->todo[ty][w], bit);
    // The GPU's texture: made from the colour numbers (indexOk), else the
    // pixels; a tile decoded again as it was (an animation rewriting the
    // tiles or map with what's there) isn't sent again
    if (c->indexOk ? dIdx : dPx) {
        BIT_SET(&c->gpuDirty[ty][w], bit);
        c->gpuAny = 1;
    }
}

void BgCache_Warm(int budget)
{
    for (int bg = 0; bg < 4 && budget > 0; bg++) {
        BgCache *c = &gBgCache[bg];
        if (!c->valid || !c->warmOn)
            continue;
        while (budget > 0 && c->warmRow < c->tilesH) {
            int ty = c->warmRow;
            for (int w = 0; w * 32 < c->tilesW && budget > 0; w++) {
                uint32_t bits = c->todo[ty][w];
                for (; bits && budget > 0; bits &= bits - 1) {
                    int tx = w * 32 + __builtin_ctz(bits);
                    BgCache_Decode(c, tx, ty);
                    c->warmed[ty][w] |= 1u << (tx & 31);
                    c->warmedAny = 1;
                    budget--;
                }
            }
            if (budget > 0) // (the row done)
                c->warmRow++;
        }
        if (c->warmRow >= c->tilesH)
            c->warmOn = 0;
    }
}

// sa3-3ds: the other core's help with one cache's tiles (Cyber Track's
// backdrop, its tile animations: ppu_frame.c arms it), while the lines are
// described: it takes them from the bottom row up, the lines' core from the
// top as it needs them; a tile is taken by clearing its todo bit (whoever
// clears it decodes it), gBgCacheHelpBusy's bit set first and cleared once
// it's decoded (the lines' core waits for those, ppu.c).
BgCache *gBgCacheHelp;
uint32_t gBgCacheHelpBusy[64][2];
static int sHelpState; // (0 none, 1 armed, 2 done, 3 not taken, 4 helping)
// (sa3-3ds: a new screen's first frame's help: rows sHelpTop on, sHelpRows
// of them (0: Cyber Track's, all of them from the bottom), from the last up;
// stopped (sHelpStop) once the lines are described, the rest left as the
// lines' core leaves those it didn't need)
static int sHelpTop, sHelpRows, sHelpStop;

void BgCache_HelpArmRows(int bg, int top, int rows)
{
    gBgCacheHelp = NULL;
    __atomic_store_n(&sHelpState, 0, __ATOMIC_RELAXED);
    if (bg < 0 || !gBgCache[bg].valid)
        return;
    gBgCacheHelp = &gBgCache[bg];
    sHelpTop = top;
    sHelpRows = rows > gBgCacheHelp->tilesH ? gBgCacheHelp->tilesH : rows;
    __atomic_store_n(&sHelpStop, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&sHelpState, 1, __ATOMIC_RELEASE);
}

void BgCache_HelpArm(int bg)
{
    BgCache_HelpArmRows(bg, 0, 0);
}

void BgCache_Help(int rowsMax)
{
    int expect = 1;
    if (!__atomic_compare_exchange_n(&sHelpState, &expect, 4, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    BgCache *c = gBgCacheHelp;
    int rows = sHelpRows, last = sHelpTop + sHelpRows - 1;
    if (rows > 0)
        rowsMax = rows;
    for (int n = 0; n < rowsMax && n < c->tilesH; n++) {
        int ty = rows > 0 ? (last - n) & (c->tilesH - 1) : c->tilesH - 1 - n;
        for (int w = 0; w * 32 < c->tilesW; w++) {
            uint32_t bits = __atomic_load_n(&c->todo[ty][w], __ATOMIC_ACQUIRE);
            for (; bits; bits &= bits - 1) {
                if (rows > 0 && __atomic_load_n(&sHelpStop, __ATOMIC_ACQUIRE))
                    goto done;
                uint32_t bit = bits & -bits;
                __atomic_fetch_or(&gBgCacheHelpBusy[ty][w], bit, __ATOMIC_RELAXED);
                if (__atomic_fetch_and(&c->todo[ty][w], ~bit, __ATOMIC_ACQ_REL) & bit)
                    DecodeTile(c, w * 32 + __builtin_ctz(bit), ty, 4);
                __atomic_fetch_and(&gBgCacheHelpBusy[ty][w], ~bit, __ATOMIC_RELEASE);
            }
        }
    }
done:
    __atomic_store_n(&sHelpState, 2, __ATOMIC_RELEASE);
}

// sa3-3ds: each cache's tiles still to be decoded (n[4]; 0: not made):
// a new screen's first frame is told by how many more there are than after
// the last frame's lines (ppu_frame.c: ColdFrame)
void BgCache_TodoCount(int n[4])
{
    for (int bg = 0; bg < 4; bg++) {
        BgCache *c = &gBgCache[bg];
        n[bg] = 0;
        if (!c->valid)
            continue;
        for (int ty = 0; ty < c->tilesH; ty++)
            for (int w = 0; w * 32 < c->tilesW; w++)
                n[bg] += __builtin_popcount(c->todo[ty][w]);
    }
}

void BgCache_HelpFinish(void)
{
    int expect = 1;
    if (!__atomic_compare_exchange_n(&sHelpState, &expect, 3, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (expect == 4)
            __atomic_store_n(&sHelpStop, 1, __ATOMIC_RELEASE); // (a new screen's: no more needed)
        while (expect == 4 && (expect = __atomic_load_n(&sHelpState, __ATOMIC_ACQUIRE)) == 4)
            ; // (its last tiles: moments)
    }
    gBgCacheHelp = NULL;
}

void BgCache_Recolor(BgCache *c, int tx, int ty)
{
    uint16_t *dst = &c->px[ty * 8 * BGC_STRIDE + tx * 8];
    const uint8_t *src = &c->idx[ty * 8 * BGC_STRIDE + tx * 8];
    const uint32_t *t32 = c->table32;
    for (int r = 0; r < 8; r++, dst += BGC_STRIDE, src += BGC_STRIDE) {
        uint32_t lo, hi;
        memcpy(&lo, src, 4);
        memcpy(&hi, src + 4, 4);
        uint32_t p0 = t32[lo & 0xFF] | (t32[(lo >> 8) & 0xFF] << 16);
        uint32_t p1 = t32[(lo >> 16) & 0xFF] | (t32[lo >> 24] << 16);
        uint32_t p2 = t32[hi & 0xFF] | (t32[(hi >> 8) & 0xFF] << 16);
        uint32_t p3 = t32[(hi >> 16) & 0xFF] | (t32[hi >> 24] << 16);
        memcpy(dst, &p0, 4);
        memcpy(dst + 2, &p1, 4);
        memcpy(dst + 4, &p2, 4);
        memcpy(dst + 6, &p3, 4);
    }
    BIT_CLEAR(&c->recolor[ty][tx >> 5], 1u << (tx & 31));
    if (!c->indexOk) { // (the GPU's textures: from the colour numbers, but for these)
        BIT_SET(&c->gpuDirty[ty][tx >> 5], 1u << (tx & 31));
        c->gpuAny = 1;
    }
}

// The colour of each colour number, from the palettes as they are now
static void BuildTableFrom(const BgCache *c, uint16_t *table, const uint16_t *pal)
{
    for (int n = 0; n < 256; n++)
        table[n] = pal[n] & 0x7FFF;
    if (c->color256) {
        table[0] = TRANSPARENT;
    }
    else {
        for (int n = 0; n < 256; n += 16)
            table[n] = TRANSPARENT;
        table[0x10] = 0; // (the wide map's black)
    }
}

// sa3-3ds: the palettes and wide maps BgCache_PrepareFrom works from (the
// frame's start's, while the main core's interrupts may change them)
static const uint16_t *sPrepPal = PAL16;
static const struct PortWideBg *sPrepWide = gPortWideBg;

static void BuildTable(BgCache *c)
{
    BuildTableFrom(c, c->table, sPrepPal);
    for (int n = 0; n < 256; n++)
        c->table32[n] = c->table[n];
}

// Tile data or palette of entry e changed since the last Prepare.
static inline int EntryChanged(const BgCache *c, unsigned e, unsigned palChanged)
{
    if (PMD_WIDE_HACKS && c->wideMap && e == PORT_WIDE_BLACK)
        return 0;
    if (c->edge && e == EDGE_TILE)
        e = 0;
    unsigned tile = e & 0x3FF;
    if (c->indexOk)
        palChanged = 0; // (only the tile data matters: the colours are looked up again)
    if (c->color256) {
        unsigned a = c->charBase + tile * 64;
        return palChanged != 0 || (a < 0x10000 && (sCharChanged[a >> 5] | sCharChanged[(a >> 5) + 1]));
    }
    unsigned a = c->charBase + tile * 32;
    return ((palChanged >> (e >> 12)) & 1) || (a < 0x10000 && sCharChanged[a >> 5]);
}

// How many 32-byte blocks from the start of a and b are the same (of n, n > 0).
// (Most frames hardly any of VRAM's 64 KB changes: 8 words a step with ldm.)
int SameBlocks(const uint32_t *a, const uint32_t *b, int n);
#if !defined(__arm__)
// (sa3-3ds: the same in C, for tools/test/test_renderer on the build computer)
int SameBlocks(const uint32_t *a, const uint32_t *b, int n)
{
    int i = 0;
    for (; i < n; i++, a += 8, b += 8) {
        uint32_t d = 0;
        for (int k = 0; k < 8; k++)
            d |= a[k] ^ b[k];
        if (d)
            break;
    }
    return i;
}
#else
__asm__(
    "    .pushsection .text.SameBlocks, \"ax\", %progbits\n"
    "    .arm\n"
    "    .align 2\n"
    "    .global SameBlocks\n"
    "    .type SameBlocks, %function\n"
    "SameBlocks:\n"
    "    push {r4-r11, lr}\n"
    "    mov lr, r2\n"              // lr: blocks left
    "1:  ldmia r0!, {r3-r6}\n"
    "    ldmia r1!, {r7-r10}\n"
    "    eor r3, r3, r7\n"
    "    eor r4, r4, r8\n"
    "    eor r5, r5, r9\n"
    "    eor r6, r6, r10\n"
    "    orr r11, r3, r4\n"
    "    orr r11, r11, r5\n"
    "    orr r11, r11, r6\n"
    "    ldmia r0!, {r3-r6}\n"
    "    ldmia r1!, {r7-r10}\n"
    "    eor r3, r3, r7\n"
    "    eor r4, r4, r8\n"
    "    eor r5, r5, r9\n"
    "    eor r6, r6, r10\n"
    "    orr r11, r11, r3\n"
    "    orr r11, r11, r4\n"
    "    orr r11, r11, r5\n"
    "    orrs r11, r11, r6\n"
    "    bne 2f\n"
    "    subs lr, lr, #1\n"
    "    bne 1b\n"
    "2:  sub r0, r2, lr\n"         // blocks the same
    "    pop {r4-r11, pc}\n"
    "    .size SameBlocks, .-SameBlocks\n"
    "    .popsection\n");
#endif

// 32 entries (64 bytes, word aligned) the same?
static inline int Same64(const uint32_t *a, const uint32_t *b)
{
    uint32_t d = 0;
    for (int i = 0; i < 16; i++)
        d |= a[i] ^ b[i];
    return d == 0;
}

// sa3-3ds: palette animations (a few colours of a bank changing, most
// frames in some zones) mark the tiles of the banks that changed to have
// their colours made again (recolor), each entry of each map looked at.
// The GPU's drawing doesn't use those colours (its textures are coloured
// from the numbers): a frame to be listed only notes the banks
// (gBgCacheDeferPal, ppu_frame.c), and the tiles are marked when a frame is
// drawn here again (BgCache_ApplyPending: the next one, or this one if its
// list failed).
int gBgCacheDeferPal;
static unsigned sPendingPal[4];

static void MarkBanks(BgCache *c, unsigned banks)
{
    for (int ty = 0; ty < c->tilesH; ty++) {
        const uint16_t *entry = &c->entry[ty * 64];
        for (int tx = 0; tx < c->tilesW; tx++)
            if (!(c->todo[ty][tx >> 5] & (1u << (tx & 31))) && ((banks >> (entry[tx] >> 12)) & 1))
                c->recolor[ty][tx >> 5] |= 1u << (tx & 31); // (to be decoded: coloured then)
    }
}

void BgCache_ApplyPending(void)
{
    for (int bg = 0; bg < 4; bg++)
        if (sPendingPal[bg]) {
            if (gBgCache[bg].valid && gBgCache[bg].indexOk)
                MarkBanks(&gBgCache[bg], sPendingPal[bg]);
            sPendingPal[bg] = 0;
        }
}

void BgCache_Prepare(const uint8_t *regs, int wide)
{
    BgCache_PrepareFrom(regs, wide, PAL16, gPortWideBg);
}

// sa3-3ds: as BgCache_Prepare, from copies of the palettes and wide maps
// (ppu_frame.c: on the other core, while this one runs the frame's
// interrupts; VRAM read as it is: a write there then is seen next frame)
//
// In parts both cores can take (BgCache_PrepareWork): the comparing is
// mostly memory read (VRAM's 64 KB and its copy, each map and its decoded
// entries: about 190 KB a frame, the ice zone's four wide maps the most),
// and the core that draws the frame used to wait for it after its
// interrupts. First VRAM's tile data compared, in PREP_CHUNKS parts; the
// last to finish one does what needs them all (the palettes, each
// background's settings: PrepMerge); then each background's map marked, in
// PREP_PARTS parts of its tile rows (the rows are separate: todo, recolor).
#define PREP_CHUNKS 8
#define PREP_PARTS 2
#define PREP_UNITS (PREP_CHUNKS + 4 * PREP_PARTS)
#define PREP_BLOCKS (0x10000 / 32)
static struct {
    const uint8_t *regs;
    int wide;
} sPrep;
static int sChunkFirst[PREP_CHUNKS], sChunkLast[PREP_CHUNKS];
static int sPrepOldFirst, sPrepOldLast; // (the last time's marks, cleared by the parts)
static unsigned sPrepPalChanged;
static struct {
    int on; // (valid and not made again this frame: its map compared)
    int palette, fade, byBank, palSlow, slow;
    unsigned tileLo, tileSpan;
} sPrepBg[4];
static int sUnitNext, sChunksDone, sMerged, sUnitsDone, sPartsDone[4]; // (atomics)

// sa3-3ds: the BG part of VRAM written since its last comparing, by 32
// bytes: by the DMAs, CpuSet, CpuFastSet and the decompressions into VRAM,
// and the port's own map changes (Port_VramWritten, from src/platform and
// the game's files); only those compared (Cyber Track: about 1.7 ms a frame
// comparing all 64 KB, both cores). Code that writes VRAM itself and can't
// say where: Port_VramWrittenAll, all compared next time. And in case a
// write isn't noted, a sixteenth of it compared anyway each time (in 16
// frames, all of it), and all of it when a scene is cut.
// (A mark is cleared before its 32 bytes are compared: one written while
// they are, the other core running the game, compared next time.)
#ifdef PORT_VRAM_CHECK
#include <stdio.h>
uint32_t Port_FrameCount(void);
#endif
uint8_t gPortVramWritten[PREP_BLOCKS] __attribute__((aligned(4)));
static volatile int sVramAll = 1;
static unsigned sVramCuts, sSweep;
static int sSweepLo, sSweepHi, sCompareAll; // (this time's)
void Port_VramWritten(const void *dst, uint32_t bytes)
{
    uintptr_t a = (uintptr_t)dst - (uintptr_t)gPortVram;
    if (a >= 0x10000 || bytes == 0)
        return;
    uintptr_t z = a + bytes - 1;
    if (z >= 0x10000)
        z = 0xFFFF;
    memset(&gPortVramWritten[a >> 5], 1, (z >> 5) - (a >> 5) + 1);
}
void Port_VramWrittenAll(void) { sVramAll = 1; }
#ifdef PORT_VRAM_CHECK
long gPortVramMissed; // (tools/host: blocks changed and not noted, found by the full comparing)
#endif

static void PrepChunk(int k)
{
    const uint32_t *v = (const uint32_t *)gPortVram;
    uint32_t *copy = sCharCopy;
    int lo = k * (PREP_BLOCKS / PREP_CHUNKS), hi = lo + PREP_BLOCKS / PREP_CHUNKS;
    // (only the marks of the last time need clearing)
    int a = sPrepOldFirst > lo ? sPrepOldFirst : lo, z = sPrepOldLast < hi - 1 ? sPrepOldLast : hi - 1;
    if (a <= z)
        memset(&sCharChanged[a], 0, (size_t)(z - a + 1));
    int first = PREP_BLOCKS, last = -1;
#ifndef PORT_VRAM_CHECK
    int all = sCompareAll;
#else
    int all = 1; // (all compared, to find what wasn't noted)
#endif
    for (int b = lo; b < hi; b++) {
        if (!all && !(b >= sSweepLo && b < sSweepHi)) {
            // (the noted blocks only: 4 marks at a time)
            while (b < hi && (b & 3) == 0 && b + 4 <= hi && *(const uint32_t *)&gPortVramWritten[b] == 0
                   && !(b + 4 > sSweepLo && b < sSweepHi))
                b += 4;
            if (b >= hi)
                break;
            if (!gPortVramWritten[b])
                continue;
        }
#ifdef PORT_VRAM_CHECK
        int noted = gPortVramWritten[b] || sCompareAll;
#endif
        gPortVramWritten[b] = 0;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        int n = all ? SameBlocks(v + b * 8, copy + b * 8, hi - b) : SameBlocks(v + b * 8, copy + b * 8, 1);
        if (all) {
            for (int i = 0; i < n; i++) // (the marks of those the same: cleared too)
                gPortVramWritten[b + i] = 0;
            b += n;
            if (b >= hi)
                break;
#ifdef PORT_VRAM_CHECK
            if (n) {
                noted = gPortVramWritten[b] || sCompareAll;
                gPortVramWritten[b] = 0;
            }
#else
            gPortVramWritten[b] = 0;
#endif
        } else if (n) {
            continue;
        }
        memcpy(copy + b * 8, v + b * 8, 32);
        sCharChanged[b] = 1;
        if (first > b) first = b;
        last = b;
#ifdef PORT_VRAM_CHECK
        if (!noted && Port_FrameCount() > 1 && gPortVramMissed++ < 50)
            printf("VRAMMISS frame %u block %d (VRAM %05x)\n", (unsigned)Port_FrameCount(), b, b * 32);
#endif
    }
    sChunkFirst[k] = first;
    sChunkLast[k] = last;
}

// (all of VRAM compared: the palettes, and each background's settings)
static void PrepMerge(void)
{
    const uint8_t *regs = sPrep.regs;
    int wide = sPrep.wide;
    sCharFirst = PREP_BLOCKS;
    sCharLast = -1;
    for (int k = 0; k < PREP_CHUNKS; k++) {
        if (sCharFirst > sChunkFirst[k]) sCharFirst = sChunkFirst[k];
        if (sCharLast < sChunkLast[k]) sCharLast = sChunkLast[k];
    }
    if (!gBgCacheDeferPal)
        BgCache_ApplyPending();
    if (!sNibPairReady)
        MakeNibPair();
    unsigned palChanged = 0;
    for (int bank = 0; bank < 16; bank++) {
        if (memcmp(&sPalCopy[bank * 16], &sPrepPal[bank * 16], 32) != 0) {
            memcpy(&sPalCopy[bank * 16], &sPrepPal[bank * 16], 32);
            palChanged |= 1u << bank;
        }
    }
    sPrepPalChanged = palChanged;

    uint16_t dispcnt = (uint16_t)(regs[0] | (regs[1] << 8));
    int mode = dispcnt & 7;
    for (int bg = 0; bg < 4; bg++) {
        BgCache *c = &gBgCache[bg];
        sPrepBg[bg].on = 0;
        uint16_t cnt = (uint16_t)(regs[0x08 + bg * 2] | (regs[0x09 + bg * 2] << 8));
        int text = (mode == 0 || (mode == 1 && (bg < 2 || (bg == 3 && gPortMode1Bg3)))) && (dispcnt & (0x100 << bg)) && !(cnt & 0x40);
        if (text) {
            // The settings the lines will look for (ppu.c: RenderWideBg, RenderTextBgVram)
            BgCache want;
            want.charBase = ((cnt >> 2) & 3) * 0x4000;
            want.color256 = (cnt >> 7) & 1;
            if (wide && sPrepWide[bg].map) {
                want.wideMap = sPrepWide[bg].map;
                want.screenBase = 0;
                want.size = 3;
                want.edge = 0;
            }
            else {
                int hofs = (regs[0x10 + bg * 4] | (regs[0x11 + bg * 4] << 8)) & 0x1FF;
                int vofs = (regs[0x12 + bg * 4] | (regs[0x13 + bg * 4] << 8)) & 0x1FF;
                want.wideMap = NULL;
                want.screenBase = ((cnt >> 8) & 0x1F) * 0x800;
                want.size = (cnt >> 14) & 3;
                // (gPortTileBg: drawn as in the GBA view, while unscrolled)
                want.edge = PMD_WIDE_HACKS && wide && !(gPortTileBg[bg] && hofs == 0 && vofs == 0);
            }
            if (!c->valid || c->wideMap != want.wideMap || c->charBase != want.charBase
                || c->screenBase != want.screenBase || c->color256 != want.color256
                || c->size != want.size || c->edge != want.edge) {
                c->valid = 1;
                c->wideMap = want.wideMap;
                c->charBase = want.charBase;
                c->screenBase = want.screenBase;
                c->color256 = want.color256;
                c->size = want.size;
                c->edge = want.edge;
                c->tilesW = (want.size & 1) ? 64 : 32;
                c->tilesH = (want.size & 2) ? 64 : 32;
                c->indexOk = !(want.color256 && want.wideMap);
                c->byIndex = 0;
                c->catchUp = 0;
                BuildTable(c);
                memset(c->todo, 0xFF, sizeof(c->todo));
                memset(c->recolor, 0, sizeof(c->recolor));
                memset(c->gpuDirty, 0xFF, sizeof(c->gpuDirty)); // (whatever Decode finds)
                c->gpuAny = 1;
                c->warmOn = 1;
                c->warmRow = 0;
                memset(c->warmed, 0, sizeof(c->warmed));
                sPendingPal[bg] = 0;
                continue;
            }
        }
        if (!c->valid)
            continue;
        // Mark the tiles whose entry, tile data or palette changed. (A
        // background off this frame is kept up too: what changed now is
        // not seen again later.) Unless some of its tile data or palettes
        // changed, only the entries need comparing, two at a time.
        int lastBlock = (int)((c->charBase + (c->color256 ? 0x10000 : 0x8000)) >> 5) - 1;
        // The palettes changed: the colours of the tiles using them are made
        // again from their numbers (4bpp: the tiles of the banks that changed;
        // 256 colours: all), not decoded again.
        // Most of them (the game's fades: all, every frame): no colours made
        // this frame, the lines look them up from the numbers instead.
        int palette = palChanged != 0;
        int fade = palette && c->indexOk && (c->color256 || __builtin_popcount(palChanged) >= 8);
        if (fade) {
            c->byIndex = 1;
            c->catchUp = 0;
            // (after it, the rows on the screen are done first)
            int top = c->wideMap ? sPrepWide[bg].scrollY
                                 : (regs[0x12 + bg * 4] | (regs[0x13 + bg * 4] << 8));
            c->catchStart = ((top & 511) >> 3) & (c->tilesH - 1);
        }
        int byBank = palette && c->indexOk && !fade; // (per tile: its bank)
        if (byBank && gBgCacheDeferPal) { // (noted, the tiles marked later)
            sPendingPal[bg] |= palChanged;
            byBank = 0;
        }
        if (palette) {
            BuildTable(c);
            if (fade || (c->indexOk && c->color256))
                memset(c->recolor, 0xFF, sizeof(c->recolor));
        }
        int palSlow = palette && !c->indexOk;
        int slow = palSlow || (sCharFirst <= lastBlock && sCharLast >= (int)(c->charBase >> 5));
        // (the tile numbers whose data may have changed: tileLo + 0..tileSpan)
        unsigned tileLo = 0, tileSpan = 0;
        if (slow && !palSlow) {
            int shift = c->color256 ? 6 : 5;
            int lo = sCharFirst * 32 - (int)c->charBase, hi = sCharLast * 32 + 31 - (int)c->charBase;
            if (lo < 0) lo = 0;
            tileLo = (unsigned)(lo >> shift);
            tileSpan = (unsigned)(hi >> shift) - tileLo;
        }
        sPrepBg[bg].on = 1;
        sPrepBg[bg].palette = palette;
        sPrepBg[bg].fade = fade;
        sPrepBg[bg].byBank = byBank;
        sPrepBg[bg].palSlow = palSlow;
        sPrepBg[bg].slow = slow;
        sPrepBg[bg].tileLo = tileLo;
        sPrepBg[bg].tileSpan = tileSpan;
    }
}

// Background bg's tile rows y0 to y1 - 1 marked
static void PrepRows(int bg, int y0, int y1)
{
    BgCache *c = &gBgCache[bg];
    unsigned palChanged = sPrepPalChanged;
    int byBank = sPrepBg[bg].byBank, palSlow = sPrepBg[bg].palSlow, slow = sPrepBg[bg].slow;
    unsigned tileLo = sPrepBg[bg].tileLo, tileSpan = sPrepBg[bg].tileSpan;
    for (int ty = y0; ty < y1; ty++) {
        uint32_t *todo = c->todo[ty], *recolor = c->recolor[ty];
        const uint16_t *entry = &c->entry[ty * 64];
        for (int tx = 0; tx < c->tilesW; tx += 2) {
            // 32 entries at a time first: when they are the same, only
            // the tiles whose data changed (if any) need marking
            if (!(tx & 31) && !byBank && !palSlow) {
                if (todo[tx >> 5] == 0xFFFFFFFFu) { // (all to be decoded already)
                    tx += 30;
                    continue;
                }
                const uint16_t *src;
                if (c->wideMap)
                    src = &c->wideMap[ty * 64 + tx];
                else {
                    unsigned block = ((ty >= 32) ? ((c->tilesW == 64) ? 2 : 1) : 0) + ((tx >= 32) ? 1 : 0);
                    unsigned off = c->screenBase + block * 0x800 + (ty & 31) * 64;
                    src = off + 64 <= 0x10000 ? (const uint16_t *)&gPortVram[off] : NULL;
                }
                // (sa3-3ds: VRAM's 64 bytes there unchanged since the last time,
                // as compared (PrepChunk): its entries as the cache has them)
                int same = src && !c->wideMap && !sCharChanged[(src - (const uint16_t *)gPortVram) >> 4]
                           && !sCharChanged[((src - (const uint16_t *)gPortVram) >> 4) + 1];
                if (src && (same || Same64((const uint32_t *)src, (const uint32_t *)&entry[tx]))) {
                    if (slow) {
                        for (int k = 0; k < 32; k++) {
                            unsigned e = src[k];
                            unsigned tile = (c->edge && e == EDGE_TILE) ? 0 : (e & 0x3FF);
                            if (tile - tileLo <= tileSpan && EntryChanged(c, e, palChanged))
                                todo[(tx + k) >> 5] |= 1u << ((tx + k) & 31);
                        }
                    }
                    tx += 30;
                    continue;
                }
            }
            int e0, e1;
            if (c->wideMap) {
                e0 = c->wideMap[ty * 64 + tx];
                e1 = c->wideMap[ty * 64 + tx + 1];
            }
            else {
                unsigned block = ((ty >= 32) ? ((c->tilesW == 64) ? 2 : 1) : 0) + ((tx >= 32) ? 1 : 0);
                unsigned off = c->screenBase + block * 0x800 + (ty & 31) * 64 + (tx & 31) * 2;
                if (off >= 0x10000)
                    continue; // (outside VRAM: stays clear)
                uint32_t two = *(const uint32_t *)&gPortVram[off];
                if (!slow && !byBank && two == *(const uint32_t *)&entry[tx])
                    continue;
                e0 = two & 0xFFFF;
                e1 = two >> 16;
            }
            if (!slow && !byBank && e0 == entry[tx] && e1 == entry[tx + 1])
                continue;
            uint32_t bit = 1u << (tx & 31);
            uint32_t *w = &todo[tx >> 5];
            if (!(*w & bit) && (e0 != entry[tx] || (slow && EntryChanged(c, (unsigned)e0, palChanged))))
                *w |= bit;
            if (!(*w & (bit << 1)) && (e1 != entry[tx + 1] || (slow && EntryChanged(c, (unsigned)e1, palChanged))))
                *w |= bit << 1;
            if (byBank) {
                if (!(*w & bit) && ((palChanged >> (entry[tx] >> 12)) & 1))
                    recolor[tx >> 5] |= bit;
                if (!(*w & (bit << 1)) && ((palChanged >> (entry[tx + 1] >> 12)) & 1))
                    recolor[tx >> 5] |= bit << 1;
            }
        }
    }
}

// (all of background bg's rows marked)
static void PrepCatchUp(int bg)
{
    BgCache *c = &gBgCache[bg];
    // After a fade: the colours made again a few tile rows a frame (not
    // all on the first frame after it); the lines look them up until then.
    // (sa3-3ds: not while frames are listed: the colours aren't used, the
    // lines, for a frame drawn here, look them up)
    if (c->byIndex && !sPrepBg[bg].fade && !gBgCacheDeferPal) {
        int budget = 128; // tiles a frame (no more than a fade frame costs)
        while (budget > 0 && c->catchUp < c->tilesH) {
            int ty = (c->catchStart + c->catchUp++) & (c->tilesH - 1);
            for (int w = 0; w < 2; w++) {
                uint32_t stale = w * 32 < c->tilesW ? c->recolor[ty][w] & ~c->todo[ty][w] : 0;
                while (stale) {
                    int b = __builtin_ctz(stale);
                    stale &= stale - 1;
                    BgCache_Recolor(c, w * 32 + b, ty);
                    budget--;
                }
                c->recolor[ty][w] = 0; // (tiles still to decode get their colours then)
            }
        }
        if (c->catchUp >= c->tilesH)
            c->byIndex = 0;
    }
}

static void PrepUnit(int u)
{
    if (u < PREP_CHUNKS) {
        PrepChunk(u);
        if (__atomic_add_fetch(&sChunksDone, 1, __ATOMIC_ACQ_REL) == PREP_CHUNKS) {
            PrepMerge();
            __atomic_store_n(&sMerged, 1, __ATOMIC_RELEASE);
        }
    }
    else {
        while (!__atomic_load_n(&sMerged, __ATOMIC_ACQUIRE))
            ; // (the other core's last part of VRAM: a few tens of microseconds)
        int bg = (u - PREP_CHUNKS) / PREP_PARTS, part = (u - PREP_CHUNKS) % PREP_PARTS;
        if (sPrepBg[bg].on) {
            int h = gBgCache[bg].tilesH;
            PrepRows(bg, h * part / PREP_PARTS, h * (part + 1) / PREP_PARTS);
            if (__atomic_add_fetch(&sPartsDone[bg], 1, __ATOMIC_ACQ_REL) == PREP_PARTS)
                PrepCatchUp(bg);
        }
    }
    __atomic_add_fetch(&sUnitsDone, 1, __ATOMIC_ACQ_REL);
}

// sa3-3ds: a frame's preparing begun (the other core and this one then
// take its parts: BgCache_PrepareWork; BgCache_PrepareWait: all done)
void BgCache_PrepareBegin(const uint8_t *regs, int wide, const uint16_t *pal, const struct PortWideBg *wbg)
{
    if (++sDecSameGen == 0) { // (BgCache_Decode: none decoded yet this frame)
        memset(sDecSame, 0, sizeof(sDecSame));
        sDecSameGen = 1;
    }
    sPrepPal = pal;
    sPrepWide = wbg;
    sPrep.regs = regs;
    sPrep.wide = wide;
    sPrepOldFirst = sCharFirst;
    sPrepOldLast = sCharLast;
    { // (this time's comparing: Port_VramWritten)
        extern unsigned int gPortSceneCuts __attribute__((weak)); // (view.c; not in tools/test)
        unsigned cuts = &gPortSceneCuts ? gPortSceneCuts : 0;
        sCompareAll = sVramAll || sVramCuts != cuts;
        sVramAll = 0;
        sVramCuts = cuts;
        sSweepLo = (int)(sSweep++ & 15) * (PREP_BLOCKS / 16);
        sSweepHi = sSweepLo + PREP_BLOCKS / 16;
    }
    for (int bg = 0; bg < 4; bg++)
        sPartsDone[bg] = 0;
    sChunksDone = 0;
    sMerged = 0;
    sUnitsDone = 0;
    __atomic_store_n(&sUnitNext, 0, __ATOMIC_RELEASE);
}

// (the parts not yet taken done here)
void BgCache_PrepareWork(void)
{
    for (;;) {
        int u = __atomic_fetch_add(&sUnitNext, 1, __ATOMIC_ACQ_REL);
        if (u >= PREP_UNITS)
            break;
        PrepUnit(u);
    }
}

// (by the core that draws the frame: after its own BgCache_PrepareWork)
void BgCache_PrepareWait(void)
{
    while (__atomic_load_n(&sUnitsDone, __ATOMIC_ACQUIRE) != PREP_UNITS)
        ;
    sPrepPal = PAL16;
    sPrepWide = gPortWideBg;
}

void BgCache_PrepareFrom(const uint8_t *regs, int wide, const uint16_t *pal, const struct PortWideBg *wbg)
{
    BgCache_PrepareBegin(regs, wide, pal, wbg);
    BgCache_PrepareWork();
    BgCache_PrepareWait();
}

// sa3-3ds: the background palettes changed during the frame (the water's
// VCount interrupt puts in its underwater colours at the water's line:
// ppu_frame.c). The lines below look the colours up from the palettes as
// they are now, as after a fade (byIndex), not the colours made at the
// frame's start; caches without colour numbers drawn from VRAM instead,
// made again next frame.
void BgCache_PaletteMidFrame(void)
{
    unsigned palChanged = 0;
    for (int bank = 0; bank < 16; bank++) {
        if (memcmp(&sPalCopy[bank * 16], &PAL16[bank * 16], 32) != 0) {
            memcpy(&sPalCopy[bank * 16], &PAL16[bank * 16], 32);
            palChanged |= 1u << bank;
        }
    }
    if (!palChanged)
        return;
    for (int bg = 0; bg < 4; bg++) {
        BgCache *c = &gBgCache[bg];
        if (!c->valid)
            continue;
        if (!c->indexOk) {
            c->valid = 0;
            continue;
        }
        BuildTable(c);
        c->byIndex = 1;
        c->catchUp = 0;
        c->catchStart = 0;
        memset(c->recolor, 0xFF, sizeof(c->recolor));
    }
}

// sa3-3ds: (bgcache.h) the palettes as they are after change number ver of
// the frame. Caches without colour numbers can't look colours up: drawn from
// VRAM this frame (each line with its palettes), made again next frame.
void BgCache_PaletteVersion(int ver, const uint16_t *pal)
{
    if (ver < 1 || ver > BGC_PAL_VERSIONS)
        return;
    for (int bg = 0; bg < 4; bg++) {
        BgCache *c = &gBgCache[bg];
        if (!c->valid)
            continue;
        if (!c->indexOk) {
            c->valid = 0;
            continue;
        }
        BuildTableFrom(c, c->tableV[ver - 1], pal);
        c->byIndex = 1;
        c->catchUp = 0;
        c->catchStart = 0;
        memset(c->recolor, 0xFF, sizeof(c->recolor));
    }
    // (sa3-3ds: sPalCopy kept: the colours the caches were made with, the
    // frame's first palettes. Set to these, a frame starting with them (the
    // screen gone wholly under water, its line at the top the frame before)
    // looked unchanged: two frames drawn with the colours above the water.)
}
