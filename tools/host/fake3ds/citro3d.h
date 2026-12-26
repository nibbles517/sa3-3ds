// sa3-3ds: just enough of citro3d for port/3ds/gpudraw.c on this computer
// (tools/host: SA3HOST_GPUSIM): textures are memory, drawing does nothing
#ifndef FAKE3DS_CITRO3D_H
#define FAKE3DS_CITRO3D_H
#include "3ds.h"

typedef enum { GPU_RGBA8 = 0, GPU_RGBA5551 = 2 } GPU_TEXCOLOR;
typedef enum { GPU_NEAREST, GPU_LINEAR } GPU_TEXTURE_FILTER_PARAM;
typedef enum { GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_BORDER, GPU_REPEAT } GPU_TEXTURE_WRAP_PARAM;
typedef enum { GPU_TEXFACE_2D } GPU_TEXFACE;
typedef enum { GPU_RB_DEPTH24_STENCIL8 } GPU_DEPTHBUF;
typedef enum { GPU_NEVER, GPU_ALWAYS, GPU_EQUAL, GPU_NOTEQUAL, GPU_LESS, GPU_LEQUAL, GPU_GREATER, GPU_GEQUAL } GPU_TESTFUNC;
typedef enum { GPU_STENCIL_KEEP, GPU_STENCIL_ZERO, GPU_STENCIL_REPLACE } GPU_STENCILOP;
typedef enum { GPU_BLEND_ADD } GPU_BLENDEQUATION;
typedef enum { GPU_ZERO, GPU_ONE, GPU_CONSTANT_COLOR = 10, GPU_CONSTANT_ALPHA = 12 } GPU_BLENDFACTOR;
typedef enum { GPU_PRIMARY_COLOR = 0, GPU_TEXTURE0 = 3, GPU_CONSTANT = 14, GPU_PREVIOUS = 15 } GPU_TEVSRC;
typedef enum { GPU_REPLACE = 0, GPU_MODULATE = 1, GPU_ADD = 2 } GPU_COMBINEFUNC;
typedef enum { GPU_TRIANGLES, GPU_TRIANGLE_STRIP } GPU_Primitive_t;
typedef enum { GPU_VERTEX_SHADER } GPU_SHADER_TYPE;
#define GPU_WRITE_COLOR 0x0F
#define C3D_RGB 1
#define C3D_Alpha 2
#define C3D_Both 3
#define C3D_CLEAR_ALL 3

typedef struct {
    void *data;
    u16 width, height;
    GPU_TEXCOLOR fmt;
    u32 border;
} C3D_Tex;
typedef struct { int dummy; } C3D_RenderTarget;
typedef struct { float m[16]; } C3D_Mtx;
typedef struct { u32 color; } C3D_TexEnv;
typedef struct { int dummy; } C3D_BufInfo;

static inline bool C3D_TexInit(C3D_Tex *t, u16 w, u16 h, GPU_TEXCOLOR f)
{
    t->width = w;
    t->height = h;
    t->fmt = f;
    t->data = calloc((size_t)w * h, f == GPU_RGBA8 ? 4 : 2);
    return t->data != NULL;
}
static inline bool C3D_TexInitVRAM(C3D_Tex *t, u16 w, u16 h, GPU_TEXCOLOR f) { return C3D_TexInit(t, w, h, f); }
static inline void C3D_TexDelete(C3D_Tex *t) { free(t->data); t->data = NULL; }
static inline C3D_RenderTarget *C3D_RenderTargetCreateFromTex(C3D_Tex *t, GPU_TEXFACE f, int l, GPU_DEPTHBUF d)
{
    static C3D_RenderTarget r;
    (void)t; (void)f; (void)l; (void)d;
    return &r;
}
static inline C3D_TexEnv *C3D_GetTexEnv(int i) { static C3D_TexEnv e[6]; return &e[i]; }
static inline C3D_BufInfo *C3D_GetBufInfo(void) { static C3D_BufInfo b; return &b; }
static inline void Mtx_Ortho(C3D_Mtx *m, float l, float r, float b, float t, float n, float f, bool z)
{
    (void)m; (void)l; (void)r; (void)b; (void)t; (void)n; (void)f; (void)z;
}
#define C3D_TexEnvInit(...) ((void)0)
#define C3D_TexEnvSrc(...) ((void)0)
#define C3D_TexEnvFunc(...) ((void)0)
#define C3D_TexEnvColor(...) ((void)0)
#define C3D_DirtyTexEnv(...) ((void)0)
#define C3D_TexSetFilter(...) ((void)0)
#define C3D_TexSetWrap(...) ((void)0)
#define C3D_TexBind(...) ((void)0)
#define C3D_AlphaTest(...) ((void)0)
#define C3D_AlphaBlend(...) ((void)0)
#define C3D_BlendingColor(...) ((void)0)
#define C3D_StencilTest(...) ((void)gFakeStencil++)
#define C3D_StencilOp(...) ((void)0)
#define C3D_DepthTest(...) ((void)0)
// (counted: tools/host/gpusim.c)
extern long gFakeImm, gFakeAttr, gFakeDraws, gFakeVerts, gFakeStencil;
#define C3D_ImmDrawBegin(...) ((void)gFakeImm++)
#define C3D_ImmSendAttrib(...) ((void)gFakeAttr++)
#define C3D_ImmDrawEnd(...) ((void)0)
#define C3D_DrawArrays(p, first, n) ((void)(gFakeDraws++, gFakeVerts += (n)))
#define C3D_FrameDrawOn(...) ((void)0)
#define C3D_FrameBegin(...) ((void)0)
#define C3D_RenderTargetClear(...) ((void)0)
#define C3D_FVUnifMtx4x4(...) ((void)0)
#define BufInfo_Init(...) ((void)0)
#define BufInfo_Add(...) ((void)0)

#endif
