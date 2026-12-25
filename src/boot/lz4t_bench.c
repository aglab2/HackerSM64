#ifdef LZ4T_BENCH

/**
 * LZ4T decompression benchmark. Build with 'make LZ4T_BENCH=1', it goes to its own build directory.
 * Boots straight into the benchmark instead of the game and never returns.
 *
 * Every LZ4T segment in the ROM is decompressed in the following ways:
 *  DMA    - only load the compressed data in 4KB chunks. Lower limit for any 'race' result.
 *  F.RACE - lz4t_unpack_fast racing the DMA, same as load_segment_decompress on console.
 *  F.RAM  - lz4t_unpack_fast with the data already in RDRAM, decoder speed only.
 *  S.RACE - lz4t_unpack_slow racing the DMA, same as load_segment_decompress on emulators.
 *
 * Before timing, both decoders are checked against a naive bytewise decoder kept in this file.
 * Do not optimize that one, it is the reference.
 *
 * On SummerCart64 a new ROM can be started with 'sc64deployer upload --reboot <ROM>'.
 */

#include <ultra64.h>
#include <string.h>

#include "sm64.h"
#include "dma_async.h"
#include "lz4t.h"
#include "lz4t_bench.h"
#include "buffers/framebuffers.h"
#include "debugger/crash_screen.h"
#include "game/emutest.h"
#include "game/main.h"
#include "game/memory.h"
#include "segment_symbols.h"
#include "segments.h"

// These are not exported by any header
extern struct FaultInfo gCrashScreen;
extern void crash_screen_print(s32 x, s32 y, const char *fmt, ...);
extern void dma_read(u8 *dest, u8 *srcStart, u8 *srcEnd);
extern void create_thread(OSThread *thread, OSId id, void (*entry)(void *), void *arg, void *sp, OSPri pri);

#define BENCH_RUNS   5
#define HEADER_SIZE  16
#define GUARD_SIZE   64
#define GUARD_BYTE   0xA5
// Decoders are allowed to write this many bytes past the end of the output
#define MAX_OVERSHOOT 8

enum BenchKind { KIND_ACTORS, KIND_LEVELS, KIND_TEXTURES, KIND_COUNT };
enum BenchMode { MODE_DMA, MODE_FAST_RACE, MODE_FAST_RAM, MODE_SLOW_RACE, MODE_COUNT };

typedef void (*UnpackFunc)(const uint8_t* restrict, uint8_t* restrict, struct DMAAsyncCtx*);

struct BenchSegment {
    const char *name;
    u8 *romStart;
    u8 *romEnd;
    u8 kind;
};

#define SEG(kind, name, sym) { name, _##sym##SegmentRomStart, _##sym##SegmentRomEnd, kind },
#define ACTOR(name)   SEG(KIND_ACTORS,   #name, name##_yay0)
#define LEVEL(name)   SEG(KIND_LEVELS,   #name, name##_segment_7)
#define TEXTURE(name) SEG(KIND_TEXTURES, #name, name##_yay0)

#define STUB_LEVEL(_0, _1, _2, _3, _4, _5, _6, _7, _8)
#define DEFINE_LEVEL(_0, _1, _2, folder, _4, _5, _6, _7, _8, _9, _10) LEVEL(folder)

static const struct BenchSegment sSegments[] = {
    ACTOR(common0) ACTOR(common1)
    ACTOR(group0)  ACTOR(group1)  ACTOR(group2)  ACTOR(group3)  ACTOR(group4)  ACTOR(group5)
    ACTOR(group6)  ACTOR(group7)  ACTOR(group8)  ACTOR(group9)  ACTOR(group10) ACTOR(group11)
    ACTOR(group12) ACTOR(group13) ACTOR(group14) ACTOR(group15) ACTOR(group16) ACTOR(group17)

    LEVEL(menu) LEVEL(intro)
#include "levels/level_defines.h"

    TEXTURE(segment2) TEXTURE(debug_level_select) TEXTURE(title_screen_bg)
    TEXTURE(water_skybox) TEXTURE(ccm_skybox) TEXTURE(clouds_skybox) TEXTURE(bitfs_skybox)
    TEXTURE(wdw_skybox) TEXTURE(cloud_floor_skybox) TEXTURE(ssl_skybox) TEXTURE(bbh_skybox)
    TEXTURE(bidw_skybox) TEXTURE(bits_skybox)
    TEXTURE(fire) TEXTURE(spooky) TEXTURE(generic) TEXTURE(water) TEXTURE(sky) TEXTURE(snow)
    TEXTURE(cave) TEXTURE(machine) TEXTURE(mountain) TEXTURE(grass) TEXTURE(outside)
    TEXTURE(inside) TEXTURE(effect)
};

#undef STUB_LEVEL
#undef DEFINE_LEVEL

static OSThread sBenchThread;
static u64 sBenchStack[0x2000 / sizeof(u64)];

// Reports decoders that never return. Costs nothing while the benchmark runs, only a single timer is armed.
#define WATCHDOG_SECONDS 10
static OSThread sWatchdogThread;
static u64 sWatchdogStack[0x1000 / sizeof(u64)];
static OSTimer sWatchdogTimer;
static OSMesgQueue sWatchdogQueue;
static OSMesg sWatchdogMesg;
static const char *sCurrentName;
static enum BenchMode sCurrentMode;

// Sums of the fastest and the slowest run of each segment, in osGetCount units
static u64 sBest[KIND_COUNT][MODE_COUNT];
static u64 sWorst[KIND_COUNT][MODE_COUNT];
static u32 sCompSize[KIND_COUNT];
static u32 sOrigSize[KIND_COUNT];
static u32 sSegmentCount[KIND_COUNT];

static s32 reference_length(const u8 **in) {
    s32 len = 0;
    s32 shift = 0;
    u8 next;
    do {
        next = *(*in)++;
        len |= (next & 0x7F) << shift;
        shift += 7;
    } while (next & 0x80);
    return len;
}

static u32 reference_u32(const u8 *in) {
    return (in[0] << 24) | (in[1] << 16) | (in[2] << 8) | in[3];
}

// Returns the amount of bytes written
static u32 reference_unpack(const u8 *in, u8 *dst) {
    const u8 *dstStart = dst;
    s32 isShortOffset = in[8];
    s32 matchMin = in[9];
    u32 nibbles = reference_u32(&in[12]);
    in += 16;

    while (TRUE) {
        s32 matchLim = 7;
        if (nibbles == 0) {
            nibbles = reference_u32(in);
            if (nibbles == 0) break;
            in += 4;
        }

        s32 len = nibbles >> 28;
        if (len & 8) {
            s32 isFull = (len == 15);
            len &= 7;
            if (len == 0) len = reference_length(&in) + 22;
            while (len-- > 0) *dst++ = *in++;
            nibbles <<= 4;
            if (isFull) continue;

            matchLim = 15;
            if (nibbles == 0) {
                nibbles = reference_u32(in);
                if (nibbles == 0) break;
                in += 4;
            }
            len = nibbles >> 28;
        }

        u32 offset = (in[0] << 8) | in[1];
        in += 2;
        if (isShortOffset) {
            nibbles = (nibbles & 0x0FFFFFFF) | ((offset >> 12) << 28);
            offset &= 0xFFF;
        } else {
            nibbles <<= 4;
        }

        s32 isExtended = (len == matchLim);
        len += matchMin;
        if (isExtended) len += reference_length(&in);

        const u8 *src = dst - offset - 1;
        while (len-- > 0) *dst++ = *src++;
    }

    return dst - dstStart;
}

static void flush_dcache(void) {
    osWritebackDCacheAll();
    osInvalDCache((void *) K0BASE, DCACHE_SIZE);
}

static u32 bench_run(const struct BenchSegment *seg, enum BenchMode mode, u8 *comp, u8 *out) {
    UnpackFunc unpack = (mode == MODE_SLOW_RACE) ? lz4t_unpack_slow : lz4t_unpack_fast;
    struct DMAAsyncCtx ctx;
    u32 start;

    flush_dcache();

    if (mode == MODE_FAST_RAM) {
        // Pretend that the last DMA has just completed, so the decoder never waits
        ctx.srcStart = NULL;
        ctx.dest = NULL;
        ctx.size = 0;
        osSendMesg(&gDmaMesgQueue, NULL, OS_MESG_NOBLOCK);
        start = osGetCount();
    } else {
        start = osGetCount();
        dma_read(comp, seg->romStart, seg->romStart + HEADER_SIZE);
        dma_async_ctx_init(&ctx, comp + HEADER_SIZE, seg->romStart + HEADER_SIZE, seg->romEnd);
        if (mode == MODE_DMA) {
            while (dma_async_ctx_read(&ctx) != (void *) 0x80800000) { }
            return osGetCount() - start;
        }
    }

    unpack(comp, out, &ctx);
    return osGetCount() - start;
}

static const char *bench_verify(const struct BenchSegment *seg, enum BenchMode mode, u8 *comp, u32 compSize,
                                u8 *out, const u8 *ref, u32 size) {
    if (mode != MODE_FAST_RAM) {
        // Otherwise a decoder that outruns the DMA would read good data left from the previous run
        bzero(comp, compSize);
    }
    memset(out - GUARD_SIZE, GUARD_BYTE, size + 2 * GUARD_SIZE);
    bench_run(seg, mode, comp, out);

    if (gDmaMesgQueue.validCount != 0) return "DMA message left";
    for (u32 i = 0; i < size; i++) {
        if (out[i] != ref[i]) return "wrong output";
    }
    for (u32 i = 1; i <= GUARD_SIZE; i++) {
        if (out[-i] != GUARD_BYTE) return "wrote before start";
    }
    for (u32 i = size + MAX_OVERSHOOT; i < size + GUARD_SIZE; i++) {
        if (out[i] != GUARD_BYTE) return "wrote past end";
    }
    return NULL;
}

static void clear_screen(void) {
    // Black with the coverage bit set, otherwise VI antialiasing smears the text
    for (u32 i = 0; i < SCREEN_WIDTH * SCREEN_HEIGHT; i++) {
        gFramebuffer0[i] = 1;
    }
    osWritebackDCacheAll();
}

static void bench_fail(const char *name, enum BenchMode mode, const char *error) {
    static const char *modeNames[] = { "DMA", "F.RACE", "F.RAM", "S.RACE" };
    clear_screen();
    crash_screen_print(16, 20, "LZ4T BENCH FAILED");
    crash_screen_print(16, 40, "Segment: %s", name);
    crash_screen_print(16, 52, "Mode: %s", modeNames[mode]);
    crash_screen_print(16, 64, "Error: %s", error);
    osSyncPrintf("LZ4T_BENCH FAILED %s %s: %s\n", name, modeNames[mode], error);
    while (TRUE) bench_poll_reload();
}

static void watchdog_thread(UNUSED void *arg) {
    osRecvMesg(&sWatchdogQueue, NULL, OS_MESG_BLOCK);
    bench_fail(sCurrentName, sCurrentMode, "hang");
}

static void bench_segment(const struct BenchSegment *seg) {
    // Same placement as in load_segment_decompress, compressed data is on the right and output is on the left
    u8 *poolStart = (u8 *) ALIGN16((uintptr_t) SEG_POOL_START) + 0x100;
    u8 *poolEnd = (u8 *) OS_PHYSICAL_TO_K0(MIN((u32) osMemSize, TOTAL_RAM_SIZE)) - 0x100;
    u32 compSize = ALIGN16(seg->romEnd - seg->romStart);
    u8 *comp = poolEnd - compSize;
    u8 *out = poolStart;

    dma_read(comp, seg->romStart, seg->romEnd);
    if (comp[0] != 'L' || comp[1] != 'Z') bench_fail(seg->name, MODE_DMA, "not LZ4T");

    u32 size = *(u32 *) (comp + 4);
    u8 *ref = out + ALIGN16(size) + 2 * GUARD_SIZE;
    if (ref + size > comp) bench_fail(seg->name, MODE_DMA, "not enough RAM");
    if (reference_unpack(comp, ref) != size) bench_fail(seg->name, MODE_DMA, "bad reference size");

    u32 best[MODE_COUNT];
    for (s32 mode = 0; mode < MODE_COUNT; mode++) {
        sCurrentMode = mode;
        if (mode != MODE_DMA) {
            const char *error = bench_verify(seg, mode, comp, compSize, out, ref, size);
            if (error != NULL) bench_fail(seg->name, mode, error);
        }

        u32 worst = 0;
        best[mode] = 0xFFFFFFFF;
        for (s32 i = 0; i < BENCH_RUNS; i++) {
            u32 time = bench_run(seg, mode, comp, out);
            best[mode] = MIN(best[mode], time);
            worst = MAX(worst, time);
        }
        sBest[seg->kind][mode] += best[mode];
        sWorst[seg->kind][mode] += worst;
    }

    sCompSize[seg->kind] += compSize;
    sOrigSize[seg->kind] += size;
    sSegmentCount[seg->kind]++;

    osSyncPrintf("LZ4T_BENCH,%s,%d,%d,%d,%d,%d,%d\n", seg->name, compSize, size,
                 (u32) OS_CYCLES_TO_USEC(best[MODE_DMA]), (u32) OS_CYCLES_TO_USEC(best[MODE_FAST_RACE]),
                 (u32) OS_CYCLES_TO_USEC(best[MODE_FAST_RAM]), (u32) OS_CYCLES_TO_USEC(best[MODE_SLOW_RACE]));
}

static void print_row(s32 y, const char *name, const u64 *times) {
    crash_screen_print(16, y, "%s", name);
    for (s32 mode = 0; mode < MODE_COUNT; mode++) {
        crash_screen_print(82 + mode * 54, y, "%7d", (u32) OS_CYCLES_TO_USEC(times[mode]));
    }
}

static void print_results(void) {
    static const char *kindNames[] = { "ACTORS", "LEVELS", "TEXTURES" };
    u64 best[MODE_COUNT] = { 0 };
    u64 worst[MODE_COUNT] = { 0 };
    u64 perByte[MODE_COUNT];
    u32 compSize = 0, origSize = 0, count = 0;

    clear_screen();
    crash_screen_print(16, 16, "LZ4T BENCH  %s", gIsConsole ? "CONSOLE" : "EMULATOR - TIMES ARE NOT REAL");
    crash_screen_print(16, 34, "TIME IN US");
    crash_screen_print(82, 34, "    DMA");
    crash_screen_print(136, 34, " F.RACE");
    crash_screen_print(190, 34, "  F.RAM");
    crash_screen_print(244, 34, " S.RACE");

    for (s32 kind = 0; kind < KIND_COUNT; kind++) {
        print_row(50 + kind * 12, kindNames[kind], sBest[kind]);
        for (s32 mode = 0; mode < MODE_COUNT; mode++) {
            best[mode] += sBest[kind][mode];
            worst[mode] += sWorst[kind][mode];
        }
        compSize += sCompSize[kind];
        origSize += sOrigSize[kind];
        count += sSegmentCount[kind];
    }

    print_row(92, "TOTAL", best);
    print_row(104, "WORST", worst);

    // CPU runs at twice the rate of osGetCount
    for (s32 mode = 0; mode < MODE_COUNT; mode++) {
        perByte[mode] = best[mode] * 2 * 100 / origSize;
        crash_screen_print(82 + mode * 54, 122, "%4d.%02d", (u32) perByte[mode] / 100, (u32) perByte[mode] % 100);
    }
    crash_screen_print(16, 122, "CYC/BYTE");

    crash_screen_print(16, 146, "SEGMENTS %d  RUNS %d", count, BENCH_RUNS);
    crash_screen_print(16, 158, "COMPRESSED %d  ORIGINAL %d", compSize, origSize);
    crash_screen_print(16, 170, "OUTPUT VERIFIED  ROM %08X", bench_rom_checksum());

    osSyncPrintf("LZ4T_BENCH,TOTAL,%d,%d,%d,%d,%d,%d\n", compSize, origSize,
                 (u32) OS_CYCLES_TO_USEC(best[MODE_DMA]), (u32) OS_CYCLES_TO_USEC(best[MODE_FAST_RACE]),
                 (u32) OS_CYCLES_TO_USEC(best[MODE_FAST_RAM]), (u32) OS_CYCLES_TO_USEC(best[MODE_SLOW_RACE]));
    osSyncPrintf("LZ4T_BENCH DONE\n");
}

static void bench_thread(UNUSED void *arg) {
    gCrashScreen.framebuffer = gFramebuffer0;
    gCrashScreen.width = SCREEN_WIDTH;
    gCrashScreen.height = SCREEN_HEIGHT;
    clear_screen();
    osViSwapBuffer(gFramebuffer0);
    osViBlack(FALSE);

    osSyncPrintf("LZ4T_BENCH,name,compressed,original,dma_us,fast_race_us,fast_ram_us,slow_race_us\n");
    for (u32 i = 0; i < ARRAY_COUNT(sSegments); i++) {
        clear_screen();
        crash_screen_print(16, 20, "LZ4T BENCH %d/%d %s", i + 1, ARRAY_COUNT(sSegments), sSegments[i].name);
        sCurrentName = sSegments[i].name;
        osSetTimer(&sWatchdogTimer, OS_USEC_TO_CYCLES((u64) WATCHDOG_SECONDS * 1000000), 0, &sWatchdogQueue, NULL);
        bench_segment(&sSegments[i]);
        osStopTimer(&sWatchdogTimer);
        bench_poll_reload();
    }

    print_results();
    while (TRUE) bench_poll_reload();
}

void lz4t_bench_start(void) {
    osCreateMesgQueue(&sWatchdogQueue, &sWatchdogMesg, 1);
    create_thread(&sWatchdogThread, THREAD_4_SOUND, watchdog_thread, NULL,
                  (u8 *) sWatchdogStack + sizeof(sWatchdogStack), 110);
    osStartThread(&sWatchdogThread);

    // Nothing else runs: audio and game threads are not created yet and the caller is stopped.
    create_thread(&sBenchThread, THREAD_5_GAME_LOOP, bench_thread, NULL,
                  (u8 *) sBenchStack + sizeof(sBenchStack), 100);
    osStartThread(&sBenchThread);
    osStopThread(NULL);
}

#endif
