// sa3-3ds: the 3DS's GPU drawing (port/3ds/gpudraw.c) on this computer,
// with stand-ins for libctru and citro3d (tools/host/fake3ds): its texture
// writing run on each listed frame (SA3HOST_LIST=3) and timed, its drawing
// doing nothing. SA3HOST_GPUSIM=n: its numbers every n frames, as the 3DS's
// log has them (this computer's times: for what changes, not how long).
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "../../port/3ds/gpudraw.h"

extern void (*gPortObjStage)(void);
void GpuDraw_StageObjs(void);

long gGlSimChecked, gGlSimBad;
long gFakeImm, gFakeAttr, gFakeDraws, gFakeVerts, gFakeStencil; // (fake3ds/citro3d.h: the drawing calls) // (gpudraw.c, GL_SIM_CHECK: the sprites' tiles checked, and wrong)

void HostGpuSim(int width, int height)
{
    static int every = -1, n;
    static C3D_RenderTarget target;
    static C3D_Mtx proj;
    if (every < 0) {
        every = getenv("SA3HOST_GPUSIM") ? atoi(getenv("SA3HOST_GPUSIM")) : 0;
        if (every > 0) {
            if (!GpuDraw_Init(0)) {
                fprintf(stderr, "gpusim: GpuDraw_Init failed\n");
                every = 0;
            }
            gPortObjStage = GpuDraw_StageObjs;
        }
    }
    if (every <= 0)
        return;
    long i0 = gFakeImm, a0 = gFakeAttr, d0 = gFakeDraws, v0 = gFakeVerts, s0 = gFakeStencil;
    GpuDraw_List(&target, &proj, 0, 0, width, height);
    if (getenv("SA3HOST_GPUCALLS")) // (each frame's drawing calls)
        printf("gpucalls %d imm %ld attribs %ld draws %ld verts %ld stencil %ld\n", n, gFakeImm - i0, gFakeAttr - a0, gFakeDraws - d0, gFakeVerts - v0, gFakeStencil - s0);
    if (++n % every == 0) {
        char parts[300];
        float ms = GpuDraw_TakeUploadMs((uint32_t)every, parts, sizeof(parts));
        printf("gpusim: %d frames: textures %.3f ms (%s); sprite tiles checked %ld, wrong %ld\n", n, (double)ms, parts, gGlSimChecked, gGlSimBad);
    }
}
