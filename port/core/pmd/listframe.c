// The drawing list's frames (gpulist.h), for ppu_frame.c: begun, and done
// with (counted; on the host runner, checked against the renderer's picture).

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "gpulist.h"

void Backend_Log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

void Ppu_ListBegin(int w, int h)
{
    GpuList_Begin(w, h);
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
    if (sListStats.frames % 300 == 0) {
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

