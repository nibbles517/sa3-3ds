// sa3-3ds: a second copy of the renderer (ppu.c), for the second core: the
// frame's lines are drawn by both cores at once (ppu_frame.c), each copy
// with its own line buffers and state (ppu.c's statics: one set per file).
// What the game sets for the frame (the framed view's modes, the HUD bar,
// ...) is shared, defined in ppu.c; the copies' functions and own globals
// are renamed here.

#define PPU_INSTANCE_B 1

#define Ppu_SetLineRegs PpuB_SetLineRegs
#define Ppu_SetLinePalette PpuB_SetLinePalette
#define Ppu_SetView PpuB_SetView
#define Ppu_SetFramedView PpuB_SetFramedView
#define Ppu_BeginFrame PpuB_BeginFrame
#define Ppu_ReloadAffine PpuB_ReloadAffine
#define Ppu_SetAffineState PpuB_SetAffineState
#define Ppu_WideMapsFromRegs PpuB_WideMapsFromRegs
#define Ppu_RenderLine PpuB_RenderLine
#define Ppu_ListLine PpuB_ListLine
#define Ppu_ListAffine PpuB_ListAffine
#define Ppu_ListObjects PpuB_ListObjects
#define Ppu_ListObjectsRegs PpuB_ListObjectsRegs
#define Ppu_ListObjectsAsyncOk PpuB_ListObjectsAsyncOk
#define Ppu_ListView PpuB_ListView
#define Ppu_ListRectOn PpuB_ListRectOn
#define Ppu_ListClipView PpuB_ListClipView
#define gListObjHidden gListObjHiddenB
#define Ppu_RenderObjBarLine PpuB_RenderObjBarLine
#define gPortWideBg gPortWideBgB
#define gPpuProf gPpuProfB
#define gPpuStat gPpuStatB
#define gPortRenderNoObj gPortRenderNoObjB

#include "ppu.c"

uint64_t gPpuProfB[3];
uint32_t gPpuStatB[PPU_ST_COUNT];
int gPortRenderNoObjB;
