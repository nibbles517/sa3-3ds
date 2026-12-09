// The game's data from the player's own ROM (from pmd-red-3ds).
//
// A shared build (the cloud's .3dsx) has none of the ROM's data in it:
// tools/rom_scrub.py zeroed each stretch of the game's objects that is the
// ROM's own bytes and listed them in gPortRomData (where it goes, where it is
// in the ROM, how long), sorted by the ROM offset. At start they are copied
// back from sa3.gba (Sonic Advance 3, Europe), found next to the .3dsx or
// in the data folder (sdmc:/3ds/sa3-3ds/).
//
// A personal build (make prelink, with the ROM's data in it) has no table:
// these weak ones say so, and nothing is read.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "port.h"

// (romdata_table.s from rom_scrub.py; else romdata_none.c's weak empty ones,
// in a file of their own so the compiler can't take their values here).
// gPortRomData: per section, its address and (ULEB128) number of runs, then
// each run as ULEB128 bytes on from the last run's end, SLEB128 ROM offset
// from the last run's ROM end (the previous section's for its first), and
// ULEB128 length; each section's padded to 4 bytes.
extern const uint32_t gPortRomDataCount;
extern const uint32_t gPortRomDataSum;
extern const uint32_t gPortRomDataGroups;
extern const uint32_t gPortRomData[];
// gPortRomRest: the bytes of those sections that are not the ROM's and not
// zero (the sections take no room in the .3dsx: they are zeroed at load).
// Per section, its address and (ULEB128) number of pieces, then each piece
// as ULEB128 bytes on from the last one's end, ULEB128 length, its bytes;
// each section's padded to 4 bytes.
extern const uint32_t gPortRomRestGroups;
extern const uint32_t gPortRomRest[];
// gPortRomPtrs: the pointers in them, as pairs of where and what to.
extern const uint32_t gPortRomPtrCount;
extern const uint32_t gPortRomPtrs[];

static uint32_t Uleb(const uint8_t **p);

static void PutRest(void)
{
    const uint32_t *g = gPortRomRest;
    for (uint32_t gi = 0; gi < gPortRomRestGroups; gi++) {
        uint8_t *out = (uint8_t *)(uintptr_t)g[0];
        const uint8_t *p = (const uint8_t *)(g + 1);
        uint32_t pieces = Uleb(&p);
        for (uint32_t i = 0; i < pieces; i++) {
            out += Uleb(&p);
            uint32_t len = Uleb(&p);
            memcpy(out, p, len);
            out += len;
            p += len;
        }
        g = (const uint32_t *)(((uintptr_t)p + 3) & ~(uintptr_t)3);
    }
    for (uint32_t i = 0; i < gPortRomPtrCount; i++)
        *(uint32_t *)(uintptr_t)gPortRomPtrs[2 * i] = gPortRomPtrs[2 * i + 1];
}

typedef struct {
    uint8_t *dest;
    uint32_t rom, len;
} RomRun;

static int ByRom(const void *a, const void *b)
{
    uint32_t x = ((const RomRun *)a)->rom, y = ((const RomRun *)b)->rom;
    return x < y ? -1 : x > y;
}

static uint32_t Uleb(const uint8_t **p)
{
    uint32_t v = 0;
    int shift = 0;
    uint8_t b;
    do {
        b = *(*p)++;
        v |= (uint32_t)(b & 0x7F) << shift;
        shift += 7;
    } while (b & 0x80);
    return v;
}

static int32_t Sleb(const uint8_t **p)
{
    uint32_t v = 0;
    int shift = 0;
    uint8_t b;
    do {
        b = *(*p)++;
        v |= (uint32_t)(b & 0x7F) << shift;
        shift += 7;
    } while (b & 0x80);
    if (shift < 32 && (b & 0x40))
        v |= ~0u << shift;
    return (int32_t)v;
}

#define ROM_SIZE 0x1000000
#define WINDOW (256 * 1024)

static const char *const sRomNames[] = {
    "sa3.gba", "SA3.gba", "sonic3.gba", "Sonic Advance 3.gba", "baserom_sa3.gba",
};

static void *OpenRom(char *path, size_t pathSize)
{
    const char *appDir = Backend_AppDir();
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < sizeof(sRomNames) / sizeof(sRomNames[0]); i++) {
            if (pass == 0) {
                if (appDir == NULL)
                    continue;
                snprintf(path, pathSize, "%s/%s", appDir, sRomNames[i]);
            } else {
                snprintf(path, pathSize, "%s", sRomNames[i]);
            }
            void *f = Backend_FileOpen(path);
            if (f != NULL)
                return f;
        }
    }
    return NULL;
}

bool Port_RomDataNeeded(void)
{
    return gPortRomDataCount != 0;
}

void Port_LoadRomData(void)
{
    if (!Port_RomDataNeeded())
        return;
    PutRest();
    char path[320];
    void *f = OpenRom(path, sizeof(path));
    if (f == NULL)
        Backend_Fatal("sa3.gba not found.\n\n"
                      "This port needs your own ROM of\n"
                      "Sonic Advance 3 (Europe), named\n"
                      "sa3.gba, in the same folder as\n"
                      "the .3dsx or in\n"
                      "sdmc:/3ds/sa3-3ds/");
    uint8_t header[0x10];
    if (Backend_FileSize(f) < ROM_SIZE || !Backend_FileRead(f, 0xA0, header, sizeof(header))
        || memcmp(header, "SONIC ADVANCB3SP", 16) != 0)
        Backend_Fatal("sa3.gba is not the right ROM.\n\n"
                      "Please use Sonic Advance 3\n"
                      "(Europe). The USA or Japanese\n"
                      "ROM, a hack or a trimmed ROM\n"
                      "will not work.");

    // The table's runs, in the order of where they are in the ROM, so it
    // is read once from start to end (in the table's own order, its
    // sections' runs jump about, and it was read many times over)
    uint32_t count = gPortRomDataCount, rom = 0, n = 0;
    RomRun *list = malloc(count * sizeof(RomRun));
    uint8_t *win = malloc(WINDOW);
    if (list == NULL || win == NULL)
        Backend_Fatal("Out of memory loading sa3.gba");
    const uint32_t *g = gPortRomData;
    for (uint32_t gi = 0; gi < gPortRomDataGroups; gi++) {
        uint8_t *out = (uint8_t *)(uintptr_t)g[0];
        const uint8_t *p = (const uint8_t *)(g + 1);
        uint32_t runs = Uleb(&p);
        for (uint32_t i = 0; i < runs; i++) {
            out += Uleb(&p);
            rom += (uint32_t)Sleb(&p);
            uint32_t len = Uleb(&p);
            if (n == count || rom > ROM_SIZE || len > ROM_SIZE - rom)
                Backend_Fatal("romdata: bad table");
            list[n++] = (RomRun){out, rom, len};
            out += len;
            rom += len;
        }
        g = (const uint32_t *)(((uintptr_t)p + 3) & ~(uintptr_t)3);
    }
    if (n != count)
        Backend_Fatal("romdata: bad table");
    qsort(list, count, sizeof(RomRun), ByRom);

    uint32_t winOff = 0, winLen = 0, sum = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint8_t *out = list[i].dest;
        uint32_t pos = list[i].rom, left = list[i].len, h = 2166136261u ^ pos;
        while (left > 0) {
            if (pos < winOff || pos >= winOff + winLen) {
                winOff = pos;
                winLen = ROM_SIZE - pos < WINDOW ? ROM_SIZE - pos : WINDOW;
                if (!Backend_FileRead(f, winOff, win, winLen))
                    Backend_Fatal("Could not read sa3.gba");
            }
            uint32_t k = winOff + winLen - pos;
            if (k > left)
                k = left;
            const uint8_t *src = win + (pos - winOff);
            for (uint32_t b = 0; b < k; b++)
                h = (h ^ src[b]) * 16777619u;
            memcpy(out, src, k);
            out += k;
            pos += k;
            left -= k;
        }
        sum += h;
    }
    free(list);
    free(win);
    Backend_FileClose(f);
    if (sum != gPortRomDataSum)
        Backend_Fatal("sa3.gba is not the right ROM.\n\n"
                      "Its data is not what this port\n"
                      "expects. Please use an unmodified\n"
                      "Sonic Advance 3 (Europe) ROM.");
    Backend_Log("romdata: %u runs from %s", (unsigned)gPortRomDataCount, path);
}
