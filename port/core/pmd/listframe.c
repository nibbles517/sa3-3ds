// The drawing list's frames (gpulist.h), for ppu_frame.c: begun, and done
// with (counted; on the host runner, checked against the renderer's picture).

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "gpulist.h"

void Backend_Log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int gPortListFrameLog; // (sa3-3ds: the host's SA3HOST_LISTFRAMES: each listed frame's quads and strips logged)

void Ppu_ListBegin(int w, int h)
{
    GpuList_Begin(w, h);
}

// The sprites described on the other core while this one describes the
// lines (they don't depend on each other, but for semi-transparent sprites:
// those are described first, here). Their rectangles go in the list's first
// OBJ_RESERVE, the lines' after; both done, the lines' are moved down to
// follow the sprites' (the order they had when described first).
// sObjJob: 0 none, 1 waiting, 2 being described, 3 done.
#define OBJ_RESERVE 256
int Ppu_ListObjectsRegs(int lines, const uint8_t *regs); // (pmd/ppu.c)
int Ppu_ListObjectsAsyncOk(const uint8_t *regs);
static uint8_t sObjJobRegs[0x60];
static int sObjJob, sObjJobLines, sObjJobOk, sObjJobCount, sObjJobStarted;
int gPortListObjAsync = -1; // (-1: when the other core helps; the host runner's SA3HOST_OBJJOB: 1, always)

// Line 0: the sprites, now (returns whether they could be listed) or on the
// other core (*async set: Ppu_ListObjectsJoin after the lines)
int Ppu_ListObjectsStart(int lines, const uint8_t *regs, int helper, int *async)
{
    GpuList *l = &gGpuList;
    *async = 0;
    int use = gPortListObjAsync >= 0 ? gPortListObjAsync : helper;
    if (!use || !Ppu_ListObjectsAsyncOk(regs))
        return Ppu_ListObjectsRegs(lines, regs);
    memcpy(sObjJobRegs, regs, sizeof(sObjJobRegs));
    sObjJobLines = lines;
    sObjJobCount = 0;
    sObjJobOk = 0;
    gGpuObjCount = &sObjJobCount;
    gGpuObjMax = OBJ_RESERVE;
    l->quadCount = OBJ_RESERVE; // (the lines' rectangles: after the sprites')
    sObjJobStarted = 1;
    __atomic_store_n(&sObjJob, 1, __ATOMIC_RELEASE);
    *async = 1;
    return 1;
}

// sa3-3ds: the backend's, on the other core after its sprites are made
// (the 3DS: GpuDraw_StageObjs, their texture colours made there, in its
// idle time while this core describes the lines); before the job is done,
// so no slot changes under it
void (*gPortObjStage)(void);

static void ObjJobRun(int helper)
{
    sObjJobOk = Ppu_ListObjectsRegs(sObjJobLines, sObjJobRegs);
    if (helper && sObjJobOk && gPortObjStage)
        gPortObjStage();
    __atomic_store_n(&sObjJob, 3, __ATOMIC_RELEASE);
}

// The other core: the sprites, if this one hasn't taken them yet
void Ppu_ListObjectsWork(void)
{
    int expect = 1;
    if (__atomic_compare_exchange_n(&sObjJob, &expect, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        ObjJobRun(0);
}
void Ppu_ListObjectsHelp(void) // (sa3-3ds: the other core's: Ppu_SplitHelp)
{
    int expect = 1;
    if (__atomic_compare_exchange_n(&sObjJob, &expect, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        ObjJobRun(1);
}

// After the lines: the sprites done (here, if the other core hadn't begun
// them), their rectangles first; returns whether they could be listed
int Ppu_ListObjectsJoin(void)
{
    GpuList *l = &gGpuList;
    GpuList_LinesDone(); // (sa3-3ds: before the rectangles move)
    if (!sObjJobStarted)
        return 1;
    sObjJobStarted = 0;
    Ppu_ListObjectsWork();
    while (__atomic_load_n(&sObjJob, __ATOMIC_ACQUIRE) != 3)
        ; // (the other core's: a millisecond or two at most)
    __atomic_store_n(&sObjJob, 0, __ATOMIC_RELAXED);
    gGpuObjCount = &l->quadCount;
    gGpuObjMax = GPU_MAX_QUADS;
    int objN = sObjJobCount, bgN = l->quadCount - OBJ_RESERVE;
    if (bgN < 0)
        bgN = 0;
    memmove(&l->quads[objN], &l->quads[OBJ_RESERVE], (size_t)bgN * sizeof(GpuQuad));
    l->quadCount = objN + bgN;
    return sObjJobOk;
}

// sa3-3ds: the sprites' rectangles cut where the lines' windows show no
// sprites (Ppu_ListLine: the game's iris transitions, sprites hidden
// above and below a band); the pieces in between added at the list's end
// (their keys put them in their place). Returns whether they fitted.
extern uint8_t gListObjHidden[];
int Ppu_ListClipObjects(void)
{
    GpuList *l = &gGpuList;
    int n = l->quadCount;
    for (int i = 0; i < n; i++) {
        GpuQuad *q = &l->quads[i];
        if (q->tex != GTEX_OBJ && q->tex != GTEX_OBJAFF)
            continue;
        int y0 = q->dy < 0 ? 0 : q->dy, y1 = q->dy + q->h > l->h ? l->h : q->dy + q->h, any = 0;
        for (int y = y0; y < y1 && !any; y++)
            any = gListObjHidden[y];
        if (!any)
            continue;
        GpuQuad whole = *q;
        int first = 1;
        for (int a = y0; a < y1;) {
            while (a < y1 && gListObjHidden[a])
                a++;
            int b = a;
            while (b < y1 && !gListObjHidden[b])
                b++;
            if (a >= y1)
                break;
            GpuQuad *p;
            if (first)
                p = q;
            else {
                if (l->quadCount >= GPU_MAX_QUADS)
                    return 0;
                p = &l->quads[l->quadCount++];
            }
            *p = whole;
            p->dy = (int16_t)a;
            p->h = (int16_t)(b - a);
            if (whole.tex == GTEX_OBJ) // (sa3-3ds: a rotated sprite's: its record has its box)
                p->sy = (int16_t)((whole.flags & GQ_VFLIP) ? whole.sy + (whole.dy + whole.h) - b : whole.sy + (a - whole.dy));
            first = 0;
            a = b;
        }
        if (first) // (none of it shown: an empty rectangle)
            q->h = 0;
    }
    return 1;
}

// sa3-3ds: the framed view's zoom (gpulist.h: zoom): the list's part
// (x, y, w, h) drawn n times as big in the middle of the picture, black
// around it. 0: not with what the list has (left to the renderer).
int Ppu_ListZoom(int n, int x, int y, int w, int h, int zoomObj)
{
    GpuList *l = &gGpuList;
    // (sa3-3ds: where the windows leave the fade out: those of the zoom's
    // part made bigger with it, gpudraw.c GlNoFade; the credits' fades)
    if (l->palLine < l->h || l->decorOn) {
        l->fallback = GPU_WHY_ZOOM;
        return 0;
    }
    l->zoom = n;
    l->zoomObj = (uint8_t)zoomObj;
    l->zoomSrc[0] = (int16_t)x;
    l->zoomSrc[1] = (int16_t)y;
    l->zoomSrc[2] = (int16_t)(x + w);
    l->zoomSrc[3] = (int16_t)(y + h);
    l->zoomDst[0] = (int16_t)((l->w - w * n) / 2);
    l->zoomDst[1] = (int16_t)((l->h - h * n) / 2);
    for (int i = 0; i < l->quadCount; i++) { // (an affine plane's or rotated sprite's texels made bigger: not as the renderer's)
        const GpuQuad *q = &l->quads[i];
        if ((q->tex == GTEX_AFF2 || q->tex == GTEX_AFF3 || q->tex == GTEX_OBJAFF) && GpuQuadZoomed(l, q)) {
            l->zoom = 0;
            l->fallback = GPU_WHY_ZOOM;
            return 0;
        }
    }
    l->rect[0] = l->zoomDst[0];
    l->rect[1] = l->zoomDst[1];
    l->rect[2] = (int16_t)(l->zoomDst[0] + w * n);
    l->rect[3] = (int16_t)(l->zoomDst[1] + h * n);
    // (past it: the colour Ppu_ListSetRect gave, the framed view's fill
    // (black without it), as the renderer's fill after its zoom: the fade
    // after Nonaggression's clear, the whole screen's, not a GBA-sized
    // picture's)
    return 1;
}

// sa3-3ds: the framed view's picture frame around (x0, y0, x1, y1), its colours c
void Ppu_ListDecor(int x0, int y0, int x1, int y1, const uint16_t *c)
{
    GpuList *l = &gGpuList;
    l->decorOn = 1;
    l->decor[0] = (int16_t)x0;
    l->decor[1] = (int16_t)y0;
    l->decor[2] = (int16_t)x1;
    l->decor[3] = (int16_t)y1;
    memcpy(l->decorC, c, sizeof(l->decorC));
}

// sa3-3ds: the backdrop only in this rectangle, `outside` past it (gpulist.h)
void Ppu_ListSetRect(int x0, int y0, int x1, int y1, uint16_t outside)
{
    GpuList *l = &gGpuList;
    l->rect[0] = (int16_t)x0;
    l->rect[1] = (int16_t)y0;
    l->rect[2] = (int16_t)x1;
    l->rect[3] = (int16_t)y1;
    l->outside = outside;
}

// sa3-3ds: the palettes as they were in each band (the frame's first; after
// their change down the screen), for GpuList_Palette; the sprites cut at the
// second band's line. 0: no room.
int Ppu_ListPalBands(const void *pal0, const void *pal1)
{
    gGpuList.palSrc[0] = (const uint16_t *)pal0;
    gGpuList.palSrc[1] = (const uint16_t *)pal1;
    return GpuList_PalSplit();
}

// (ppu_frame.c: 100 the palettes, 101 tiles or sprites, changed down the screen)
void Ppu_ListFail(int why)
{
    gGpuList.fallback = why == 100 ? GPU_WHY_PALETTE : GPU_WHY_VRAM;
}

// gPortListMode (port.h): 1, each frame the list can take is described as
// it's drawn (the counts below); 2, also drawn from its list in software and
// checked against the renderer's picture, pixel by pixel (the host runner).
int gPortListMode;
static struct {
    uint32_t frames, listed, bad, notView, why[GPU_WHY_COUNT];
    uint64_t quads, strips;
} sListStats;

void Port_GpuListCounts(uint32_t *listed, uint32_t why[GPU_WHY_COUNT])
{
    *listed = sListStats.listed;
    memcpy(why, sListStats.why, sizeof(sListStats.why));
}

void Ppu_ListDone(int listOk, const uint16_t *out, int outW, int outH)
{
    GpuList *l = &gGpuList;
    sListStats.frames++;
    if (listOk) {
        GpuList_Palette();
        sListStats.listed++;
        sListStats.quads += l->quadCount;
        sListStats.strips += l->stripRows;
        if (gPortListFrameLog) // (the host's SA3HOST_LISTFRAMES: each frame's)
            Backend_Log("gpu-list frame %lu: %d quads, %d strip rows", (unsigned long)sListStats.frames, l->quadCount, l->stripRows);
        if (gPortListMode == 2) {
            static uint16_t pic[SCREEN_W_MAX * SCREEN_H_MAX];
            GpuList_Draw(l, pic, outW);
            int bad = 0, first = -1;
            for (int i = 0; i < outW * outH; i++)
                if ((pic[i] & 0x7FFF) != (out[i] & 0x7FFF)) {
                    if (first < 0)
                        first = i;
                    bad++;
                }
            // (the host runner: SA3HOST_LISTDUMP=<frame> writes both pictures of a frame that differs)
            if (bad && getenv("SA3HOST_LISTDUMP") && (unsigned long)atoi(getenv("SA3HOST_LISTDUMP")) == sListStats.frames) {
                for (int k = 0; k < 2; k++) {
                    FILE *f = fopen(k ? "listdump-list.ppm" : "listdump-renderer.ppm", "wb");
                    fprintf(f, "P6 %d %d 255\n", outW, outH);
                    for (int i = 0; i < outW * outH; i++) { uint16_t c = k ? pic[i] : out[i]; fputc((c & 31) << 3, f); fputc(((c >> 5) & 31) << 3, f); fputc(((c >> 10) & 31) << 3, f); }
                    fclose(f);
                }
            }
            if (bad) {
                sListStats.bad++;
                if (sListStats.bad <= 40)
                    Backend_Log("gpu-list: frame %lu: %d pixels differ, first at %d,%d (list %04x, renderer %04x); %d quads",
                                (unsigned long)sListStats.frames, bad, first % outW, first / outW, pic[first],
                                out[first], l->quadCount);
            }
        }
    }
    else {
        GpuList_ObjForget();
        if (l->fallback == 0)
            sListStats.notView++;
        else
            sListStats.why[l->fallback]++;
    }
    if (gPortListMode != 3 && sListStats.frames % 300 == 0) { // (the host runner; the 3DS: its meter, Port_GpuListMeter)
        char why[256];
        int n = snprintf(why, sizeof(why), " view %lu", (unsigned long)sListStats.notView);
        for (int i = 1; i < GPU_WHY_COUNT; i++)
            if (sListStats.why[i])
                n += snprintf(why + n, sizeof(why) - n, " %s %lu", gGpuWhy[i], (unsigned long)sListStats.why[i]);
        Backend_Log("gpu-list: %lu frames, %lu listed (%lu differ), %lu quads and %lu strip rows a frame; others:%s",
                    (unsigned long)sListStats.frames, (unsigned long)sListStats.listed, (unsigned long)sListStats.bad,
                    (unsigned long)(sListStats.listed ? sListStats.quads / sListStats.listed : 0),
                    (unsigned long)(sListStats.listed ? sListStats.strips / sListStats.listed : 0), why);
    }
}


// The meter (port.h): frames listed since the last call; why the others weren't
int Port_GpuListMeter(char *buf, int size, unsigned *notListed)
{
    static uint32_t lastListed, lastWhy[GPU_WHY_COUNT], lastView;
    int n = 0;
    unsigned other = 0;
    buf[0] = 0;
    if (sListStats.notView != lastView) {
        n += snprintf(buf + n, size - n, " view %lu", (unsigned long)(sListStats.notView - lastView));
        other += sListStats.notView - lastView;
        lastView = sListStats.notView;
    }
    for (int i = 1; i < GPU_WHY_COUNT && n < size; i++)
        if (sListStats.why[i] != lastWhy[i]) {
            n += snprintf(buf + n, size - n, " %s %lu", gGpuWhy[i], (unsigned long)(sListStats.why[i] - lastWhy[i]));
            other += sListStats.why[i] - lastWhy[i];
            lastWhy[i] = sListStats.why[i];
        }
    int listed = (int)(sListStats.listed - lastListed);
    lastListed = sListStats.listed;
    *notListed = other;
    return listed;
}

void Port_GpuListDrawSoftware(uint16_t *dst, int stride)
{
    GpuList_Draw(&gGpuList, dst, stride);
}

// sa3-3ds: the host's look at the 3DS's 3D picture (SA3HOST_3D): an eye's,
// each layer moved by eye times its depth (as gpudraw.c's GlDepth), rounded
void Port_GpuListDrawEye(uint16_t *dst, int stride, float eye)
{
    static GpuQuad q[GPU_MAX_QUADS];
    static const float bg[4] = { -0.5f, -0.5f, 2.0f, 0.95f };
    static const float obj[4] = { -0.5f, 0.0f, 0.0f, -0.5f };
    int n = gGpuList.quadCount;
    memcpy(q, gGpuList.quads, (size_t)n * sizeof(q[0]));
    for (int i = 0; i < n; i++) {
        int prio = (q[i].key >> 8) & 3;
        float d = (q[i].key & 128) ? bg[prio] : obj[prio];
        float m = eye * d;
        q[i].dx = (int16_t)(q[i].dx + (int)(m < 0 ? m - 0.5f : m + 0.5f));
    }
    GpuList_DrawQuads(&gGpuList, q, n, dst, stride);
}
