// GPU Drawing (gpudraw.c): the drawing list (port/core/pmd/gpulist.h) drawn
// by the GPU, for main.c.

#ifndef GPUDRAW_H
#define GPUDRAW_H

#include <stdbool.h>
#include <stdint.h>
#include <citro3d.h>

// Once citro3d is up (a render target with a stencil buffer; the shader
// bound, its projection at projLoc, attributes: position (3), texcoord (2)).
// false: no memory for its textures (the CPU draws every frame).
bool GpuDraw_Init(int projLoc);

// The list of the frame just described, onto target (inside a frame begun
// with C3D_FrameBegin): at (x, y), w x h on it (its own size: 1:1; else
// scaled, bilinear, through a canvas). Its textures are written first.
void GpuDraw_List(C3D_RenderTarget *target, const C3D_Mtx *proj, int x, int y, int w, int h);
// sa3-3ds: the 3D picture's eye: each layer moved sideways by this times its
// depth (GlDepth: the GBA priority's; behind the screen positive), 0 for the
// flat picture
extern float gGlEye;
extern float gGlDepthBg[4], gGlDepthObj[4]; // (each priority's depth: backgrounds', sprites')
extern const float gGlDepthBgDefault[4], gGlDepthObjDefault[4];
void GpuDraw_ListAgain(C3D_RenderTarget *target, const C3D_Mtx *proj, int x, int y, int w, int h);

// The meter (port.log): the time writing the textures took since the last
// call, ms per drawn list (parts: where it went, as text)
float GpuDraw_TakeUploadMs(uint32_t lists, char *parts, int size);

#endif
