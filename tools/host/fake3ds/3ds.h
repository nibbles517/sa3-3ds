// sa3-3ds: just enough of libctru for port/3ds/gpudraw.c on this computer
// (tools/host: SA3HOST_GPUSIM): its texture writing run and timed here,
// its drawing calls doing nothing
#ifndef FAKE3DS_3DS_H
#define FAKE3DS_3DS_H
#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>
#include <time.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;
typedef s32 Result;
typedef u32 Handle;

#define R_FAILED(r) ((r) < 0)
#define CUR_PROCESS_HANDLE 0xFFFF8001
#define SYSCLOCK_ARM11 268111856ULL

// (this computer's clock, in the 3DS's ticks)
static inline u64 svcGetSystemTick(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * SYSCLOCK_ARM11 + (u64)ts.tv_nsec * SYSCLOCK_ARM11 / 1000000000ULL;
}
static inline Result svcFlushProcessDataCache(Handle h, u32 a, u32 s) { (void)h; (void)a; (void)s; return 0; }
static inline Result GSPGPU_FlushDataCache(const void *p, u32 s) { (void)p; (void)s; return 0; }
static inline void *linearAlloc(size_t n) { return calloc(1, n); }
static inline void linearFree(void *p) { free(p); }

#endif
