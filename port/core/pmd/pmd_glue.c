// What pmd-red-3ds's renderer and background cache need from the rest of its
// core, for sa3-3ds.

#include <stdint.h>
#include <string.h>
#include "port.h"
#include "bgcache.h"
#include "gpulist.h"

void Backend_Fatal(const char *msg) __attribute__((noreturn));

int gPortScreenW = GBA_W, gPortScreenH = GBA_H;
uint64_t (*gPpuTicks)(void);
uint64_t gPpuProf[3];
uint32_t gPpuStat[PPU_ST_COUNT];
int16_t gPortOamY[128];
uint8_t gPortOamHud[128]; // (the HUD's sprites, drawn in the letterboxed view's bars: sprite.c)
struct PortWinX gPortWin1X[SCREEN_H_MAX];
struct PortWinX gPortWin0X[SCREEN_H_MAX];
int16_t gPortBgLineEnd[4];      // (wide view: a text background not drawn from this line down, 0: off...
uint16_t gPortBgLineEndCnt[4];  // (... while its BGxCNT is this)
uint8_t gPortMode1Bg3;          // (mode 1: BG3 drawn too, as a text background)
int16_t gPortGameH;             // (the game's lines this frame, 0: unknown: ppu_frame.c)

// sa3-3ds: window 0's edges of a line in screen x (game patches: lines the
// game works out for the wide screen, which WIN0H's 8 bits cannot hold)
void Port_SetWin0X(int line, uint16_t reg, int lo, int hi)
{
    if (line < 0 || line >= SCREEN_H_MAX)
        return;
    gPortWin0X[line].reg = reg;
    gPortWin0X[line].valid = 1;
    gPortWin0X[line].lo = (int16_t)lo;
    gPortWin0X[line].hi = (int16_t)hi;
}

// (window 1's: the Omochao's message box, wider than WIN1H's 8 bits reach)
void Port_SetWin1X(int line, uint16_t reg, int lo, int hi)
{
    if (line < 0 || line >= SCREEN_H_MAX)
        return;
    gPortWin1X[line].reg = reg;
    gPortWin1X[line].valid = 1;
    gPortWin1X[line].lo = (int16_t)lo;
    gPortWin1X[line].hi = (int16_t)hi;
}

void Port_ClearWin0X(void)
{
    memset(gPortWin0X, 0, sizeof(gPortWin0X));
    memset(gPortWin1X, 0, sizeof(gPortWin1X));
}

// (the drawing list: gpulist.c)
