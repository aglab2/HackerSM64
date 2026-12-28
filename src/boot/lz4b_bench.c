// Temporary: compares variants of lz4b_unpack_fast on console, prints to IS-Viewer
#include <ultra64.h>
#include <stdio.h>
#include <string.h>
#include "lz4b.h"
#include "game/memory.h"
#include "game/main.h"
#include "sm64.h"
#include "buffers/framebuffers.h"
#include "debugger/crash_screen.h"
extern void crash_screen_print(s32 x, s32 y, const char *fmt, ...);
void dma_read(u8 *dest, u8 *srcStart, u8 *srcEnd);

typedef u8 *(*Unpack)(const u8 *, u8 *, struct DMAAsyncCtx *);
extern u8 *lz4b_bench_a(const u8 *, u8 *, struct DMAAsyncCtx *);
extern u8 *lz4b_bench_b(const u8 *, u8 *, struct DMAAsyncCtx *);
extern u8 *lz4b_bench_c(const u8 *, u8 *, struct DMAAsyncCtx *);
extern u8 *lz4b_bench_d(const u8 *, u8 *, struct DMAAsyncCtx *);
extern void micro_nop(void *, u32), micro_check(void *, u32), micro_create_same(void *, u32);
extern void micro_create(void *, u32), micro_store(void *, u32), micro_load(void *, u32);
extern u32 __osDisableInt(void);
extern void __osRestoreInt(u32);

#define VARIANTS 4
#define REPS 3
#define SCAN_STEP 0x1000
static const Unpack sUnpack[VARIANTS] = { lz4b_bench_a, lz4b_bench_d, lz4b_bench_b, lz4b_bench_c };
static const char *sNames[VARIANTS] = { "A current", "D no cache op", "B loops", "C always" };

void *bench_dma_read(struct DMAAsyncCtx *ctx) {
    return ctx ? dma_async_ctx_read(ctx) : (void *) 0x80800000;
}

#define ISV 0x13FF0000
static char sLog[0x1800];
static u32 sLogLen;
static char sLine[256];
#define LOG(...) do { sprintf(sLine, __VA_ARGS__); u32 l = strlen(sLine); \
    if (sLogLen + l < sizeof(sLog)) { bcopy(sLine, sLog + sLogLen, l); sLogLen += l; } } while (0)

static void isv_print(const char *s, u32 len) {
    u32 v;
    osPiReadIo(ISV, &v);
    if (v != 0x49533634) {
        osPiWriteIo(ISV + 0x04, 0);
        osPiWriteIo(ISV + 0x14, 0);
        osPiWriteIo(ISV, 0x49533634);
    }
    while (len) {
        // always from the start of the buffer, 4-byte aligned chunks padded with spaces
        u32 put, get;
        osPiReadIo(ISV + 0x14, &put);
        if (put >= 0xFF00 || (put & 3)) { put = 0; osPiWriteIo(ISV + 0x04, 0); osPiWriteIo(ISV + 0x14, 0); }
        u32 n = len > 128 ? 128 : len;
        u32 words = (n + 3) / 4;
        for (u32 i = 0; i < words; i++) {
            u32 w = 0;
            for (u32 j = 0; j < 4; j++) w = (w << 8) | (i * 4 + j < n ? (u8) s[i * 4 + j] : ' ');
            osPiWriteIo(ISV + 0x20 + (put + i * 4) % 0xFFE0, w);
        }
        put = (put + words * 4) % 0xFFE0;
        osPiWriteIo(ISV + 0x14, put);
        u32 start = osGetCount();
        do { osPiReadIo(ISV + 0x04, &get); } while (get != put && osGetCount() - start < 46875 * 200);
        s += n;
        len -= n;
    }
}

// Row of the screen and the same text to USB
static void show(s32 row, const char *s) {
    s32 y = 16 + row * 10;
    for (s32 i = y * SCREEN_WIDTH; i < (y + 10) * SCREEN_WIDTH; i++) gFramebuffers[1][i] = 1;
    crash_screen_print(16, y, "%s", s);
    osWritebackDCacheAll();
    isv_print(s, strlen(s));
    isv_print("\n", 1);
}
static char sRow[128];
#define SHOW(row, ...) do { sprintf(sRow, __VA_ARGS__); show(row, sRow); } while (0)

static u32 differs(const u8 *a, const u8 *b, u32 size) {
    u32 i = 0;
    for (; i + 4 <= size; i += 4) if (*(const u32 *) (a + i) != *(const u32 *) (b + i)) return 1;
    for (; i < size; i++) if (a[i] != b[i]) return 1;
    return 0;
}

static u32 time_micro(void (*f)(void *, u32), u8 *buf, u32 loops) {
    u32 t = osGetCount();
    f(buf, loops);
    return osGetCount() - t;
}

static void micro(void) {
    static const struct { const char *name; void (*f)(void *, u32); s32 fresh; } tests[] = {
        { "nop", micro_nop, 0 }, { "check, not taken", micro_check, 0 },
        { "create, line already cached", micro_create_same, 0 }, { "create, new line", micro_create, 1 },
        { "store miss", micro_store, 1 }, { "load miss", micro_load, 1 },
    };
    u8 *buf = main_pool_alloc(0x4000, MEMORY_POOL_LEFT);
    for (u32 i = 0; i < ARRAY_COUNT(tests); i++) {
        u32 clean = ~0, dirty = ~0;
        for (s32 r = 0; r < 8; r++) {
            u32 s = __osDisableInt();
            osWritebackDCacheAll();
            osInvalDCache(buf, 0x4000);
            if (!tests[i].fresh) *(volatile u32 *) buf = 0;
            u32 t = time_micro(tests[i].f, buf, 32); // 8KB, 512 operations
            if (r && t < clean) clean = t;
            if (tests[i].fresh) {
                for (u32 k = 0; k < 0x2000; k += 16) *(volatile u32 *) (buf + k) = k; // everything is dirty
                t = time_micro(tests[i].f, buf + 0x2000, 32);
                if (r && t < dirty) dirty = t;
            }
            __osRestoreInt(s);
        }
        // count is half of the CPU clock
        LOG("%-28s x100 cycles: %5d", tests[i].name, (int) (clean * 200 / 512));
        if (tests[i].fresh) LOG(", evicting dirty: %5d", (int) (dirty * 200 / 512));
        LOG("\n");
        if (tests[i].fresh) SHOW(3 + i, "%s: %d, dirty %d", tests[i].name, (int) (clean * 200 / 512), (int) (dirty * 200 / 512));
        else SHOW(3 + i, "%s: %d", tests[i].name, (int) (clean * 200 / 512));
    }
    main_pool_free(buf);
}


static u8 sScan[SCAN_STEP + 16] __attribute__((aligned(16)));
static u32 sPos[256], sSizes[256], sCount, sSegment, sMaxSize;
static u8 *sIn, *sRef, *sOut;
static u32 sCpu[VARIANTS], sDma[VARIANTS], sSpread[VARIANTS], sBad[VARIANTS], sInTotal, sOutTotal;
static volatile u32 sHung[VARIANTS], sJobActive, sJobStart, sJobVariant;
static struct DMAAsyncCtx sCtx;
static OSThread sWorker;
static u64 sWorkerStack[0x400];

static u32 measure(u32 v, u32 dma, u32 size, u32 cap, u32 packed, u32 *used, u32 *spread) {
    u32 lo = ~0, hi = 0;
    u8 *rom = (u8 *) sPos[sSegment];
    SHOW(1, "%s, %s", sNames[v], dma ? "with DMA" : "from RAM");
    for (u32 r = 0; r < REPS; r++) {
        bzero(sOut, size);
        osWritebackDCacheAll();
        osInvalDCache(sOut, ALIGN16(size) + 64);
        osInvalDCache(sIn, cap);
        sJobVariant = v;
        sJobStart = osGetCount();
        sJobActive = 1;
        u32 t = osGetCount();
        if (dma) dma_async_ctx_init(&sCtx, sIn + 16, rom + 16, rom + ALIGN16(packed));
        u8 *end = sUnpack[v](sIn, sOut, dma ? &sCtx : NULL);
        t = osGetCount() - t;
        sJobActive = 0;
        if (dma) while (sCtx.pending) dma_async_ctx_read(&sCtx);
        *used = end - sIn;
        if (t < lo) lo = t;
        if (t > hi) hi = t;
        if (differs(sOut, sRef, size)) {
            if (!sBad[v]++) SHOW(2, "WRONG OUTPUT: %s", sNames[v]);
        }
    }
    *spread = hi - lo;
    return lo;
}

static void worker(UNUSED void *arg) {
    for (; sSegment < sCount; sSegment++) {
        u32 size = sSizes[sSegment], cap = ALIGN16(size + size / 8 + 128);
        u32 cpu[VARIANTS] = { 0 }, dma[VARIANTS] = { 0 }, spread[VARIANTS] = { 0 }, used = 0, packed = 0, unused;
        u8 *rom = (u8 *) sPos[sSegment];
        SHOW(0, "LZ4B bench: segment %d/%d, size %d", (int) sSegment + 1, (int) sCount, (int) size);
        dma_read(sIn, rom, rom + cap);
        dma_async_ctx_init(&sCtx, sIn + 16, rom + 16, rom + cap);
        lz4b_unpack_slow(sIn, sRef, &sCtx);
        while (sCtx.pending) dma_async_ctx_read(&sCtx);
        for (u32 v = 0; v < VARIANTS; v++) {
            if (sHung[v]) continue;
            cpu[v] = measure(v, 0, size, cap, 0, &used, &spread[v]);
            if (v == 0) packed = used;
        }
        for (u32 v = 0; v < VARIANTS; v++) {
            if (!sHung[v]) dma[v] = measure(v, 1, size, cap, packed, &used, &unused);
        }
        for (u32 v = 0; v < VARIANTS; v++) {
            sCpu[v] += cpu[v];
            sDma[v] += dma[v];
            sSpread[v] += spread[v];
        }
        sInTotal += packed;
        sOutTotal += size;
    }
    LOG("segments %d, packed %d, unpacked %d\n", (int) sCount, (int) sInTotal, (int) sOutTotal);
    SHOW(0, "LZ4B bench: DONE, %d segments", (int) sCount);
    SHOW(1, "us: from RAM / with DMA");
    for (u32 v = 0; v < VARIANTS; v++) {
        if (sHung[v]) {
            LOG("%-16s HUNG in segment %d\n", sNames[v], (int) sHung[v]);
            SHOW(12 + v, "%s: HUNG", sNames[v]);
            continue;
        }
        LOG("%-16s from RAM %6d us (spread %4d), with DMA %6d us, wrong outputs %d\n", sNames[v],
            (int) ((u64) sCpu[v] * 64 / 3000), (int) ((u64) sSpread[v] * 64 / 3000),
            (int) ((u64) sDma[v] * 64 / 3000), (int) sBad[v]);
        SHOW(12 + v, "%s: %d / %d, bad %d", sNames[v], (int) ((u64) sCpu[v] * 64 / 3000),
             (int) ((u64) sDma[v] * 64 / 3000), (int) sBad[v]);
    }
    LOG("=== END ===\n");
    while (TRUE) {
        isv_print(sLog, sLogLen);
        u32 t = osGetCount();
        while (osGetCount() - t < 46875 * 5000) {}
    }
}

static void start_worker(void) {
    osCreateThread(&sWorker, 21, worker, NULL, sWorkerStack + ARRAY_COUNT(sWorkerStack), 100);
    osStartThread(&sWorker);
}

// 'sc64deployer upload --reboot', see 'AUX' in docs/01_memory_map.md of SummerCart64
#define SC64_SCR 0x1FFF0000
#define SC64_ID  0x1FFF000C
#define SC64_KEY 0x1FFF0010
#define SC64_IRQ 0x1FFF0014
#define SC64_AUX 0x1FFF0018
extern u32 reboot_start[], reboot_size[];
extern void __osSetSR(u32);

static void reboot(void) {
    __osDisableInt();
    while (!(IO_READ(SP_STATUS_REG) & SP_STATUS_HALT)) {}
    IO_WRITE(SP_STATUS_REG, SP_CLR_SIG7 | SP_CLR_SIG6 | SP_CLR_SIG5 | SP_CLR_SIG4 | SP_CLR_SIG3 | SP_CLR_SIG2 |
             SP_CLR_SIG1 | SP_CLR_SIG0 | SP_CLR_INTR_BREAK | SP_CLR_SSTEP | SP_CLR_INTR | SP_CLR_BROKE | SP_SET_HALT);
    IO_WRITE(SP_SEMAPHORE_REG, 0);
    IO_WRITE(SP_PC_REG, 0);
    while (IO_READ(SP_DMA_BUSY_REG)) {}
    while (IO_READ(PI_STATUS_REG) & (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY)) {}
    IO_WRITE(PI_STATUS_REG, PI_STATUS_CLR_INTR | PI_STATUS_RESET);
    IO_WRITE(SI_STATUS_REG, 0);
    while (IO_READ(VI_CURRENT_REG) & ~1) {}
    IO_WRITE(VI_INTR_REG, 0x3FF);
    IO_WRITE(VI_H_START_REG, 0);
    IO_WRITE(VI_CURRENT_REG, 0);
    IO_WRITE(AI_DRAM_ADDR_REG, 0);
    IO_WRITE(AI_LEN_REG, 0);
    for (u32 i = 0; i < (u32) reboot_size / 4; i++) IO_WRITE(SP_IMEM_START + i * 4, reboot_start[i]);
    for (u32 i = 16; i < 1024; i++) {
        while (IO_READ(PI_STATUS_REG) & (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY)) {}
        IO_WRITE(SP_DMEM_START + i * 4, IO_READ(0x10000000 + i * 4));
    }
    __osSetSR(0x34000000);
    register u32 device asm("s3") = 0;
    register u32 tv asm("s4") = osTvType;
    register u32 reset asm("s5") = 0;
    register u32 seed asm("s6") = 0x3F; // CIC 6102
    register u32 version asm("s7") = osTvType == OS_TV_PAL ? 6 : osTvType == OS_TV_NTSC ? 1 : 4;
    asm volatile("la $t3, reboot\n jr $t3\n nop\n" ::"r"(device), "r"(tv), "r"(reset), "r"(seed), "r"(version) : "t3");
    while (TRUE) {}
}

static u32 sLastAux;

static void poll_sc64(void) {
    static u32 halted;
    u32 scr, aux;
    osPiReadIo(SC64_SCR, &scr);
    osPiReadIo(SC64_AUX, &aux);
    if (!(scr & (1 << 23)) && aux == sLastAux) return;
    sLastAux = aux;
    osPiWriteIo(SC64_IRQ, 1 << 28);
    if (aux < 0xFF000000 || aux > 0xFF000002) return;
    if (aux != 0xFF000000 && !halted) {
        halted = 1;
        osStopThread(&sWorker);
        sJobActive = 0;
    }
    osPiWriteIo(SC64_AUX, aux);
    if (aux == 0xFF000002) reboot();
}

// One 'create dirty exclusive' at each offset of a line that already has data in cache. Nothing else is touched
static u8 sProbeLine[32] __attribute__((aligned(16)));
static volatile u32 sProbeDone;

static void probe_thread(void *arg) {
    asm volatile("cache 0x0D, 0(%0)" ::"r"(arg) : "memory");
    sProbeDone = 1;
    osStopThread(NULL);
}

static void probe_alignment(void) {
    static OSThread thread;
    static u64 stack[0x100];
    for (u32 off = 0; off < 16; off++) {
        for (u32 i = 0; i < 16; i++) ((volatile u8 *) sProbeLine)[i] = 0xA0 + i;
        sProbeDone = 0;
        osCreateThread(&thread, 22, probe_thread, sProbeLine + off, stack + ARRAY_COUNT(stack), 120);
        osStartThread(&thread); // higher priority, so it is finished or crashed after this
        u32 kept = 1;
        for (u32 i = 0; i < 16; i++) if (((volatile u8 *) sProbeLine)[i] != 0xA0 + i) kept = 0;
        SHOW(20, "cache at +%d: %s, exc %d, badvaddr-line %d, data %s", (int) off, sProbeDone ? "ok" : "FAULT",
             (int) (sProbeDone ? 0 : (thread.context.cause >> 2) & 31),
             (int) (sProbeDone ? 0 : thread.context.badvaddr - (u32) sProbeLine), kept ? "kept" : "LOST");
        osDestroyThread(&thread);
    }
}

static void supervisor(UNUSED void *arg) {
    static OSMesgQueue queue, faults;
    static OSMesg mesg, fault;
    static OSTimer timer;
    extern u8 _assetsSegmentRomStart[];
    u32 id;

    osCreateMesgQueue(&faults, &fault, 1);
    osSetEventMesg(OS_EVENT_FAULT, &faults, NULL); // crashes of variants are reported below
    osCreateMesgQueue(&queue, &mesg, 1);
    osPiWriteIo(SC64_KEY, 0);
    osPiWriteIo(SC64_KEY, 0x5F554E4C);
    osPiWriteIo(SC64_KEY, 0x4F434B5F);
    osPiReadIo(SC64_ID, &id);
    osPiReadIo(SC64_AUX, &sLastAux); // old message stays there after the reboot
    osPiWriteIo(SC64_IRQ, 1 << 28);

    bzero(gFramebuffers[1], sizeof(gFramebuffers[1]));
    osWritebackDCacheAll();
    osViSwapBuffer(gFramebuffers[1]);
    osViBlack(FALSE);
    SHOW(0, "LZ4B bench: single operations, SC64 %s", id == 0x53437632 ? "found" : "NOT FOUND");
    SHOW(2, "CPU cycles x100");
    micro();
    probe_alignment();
    for (u32 rom = 0; rom < (u32) _assetsSegmentRomStart; rom += SCAN_STEP) {
        dma_read(sScan, (u8 *) rom, (u8 *) rom + sizeof(sScan));
        for (u32 i = 0; i < SCAN_STEP; i += 4) {
            u32 *h = (u32 *) (sScan + i);
            if (h[0] == 0x4C5A3442 && h[1] - 1 < 0x200000 && (h[2] >> 24) < 4 && sCount < 256) {
                sPos[sCount] = rom + i;
                sSizes[sCount++] = h[1];
                if (h[1] > sMaxSize) sMaxSize = h[1];
            }
        }
    }
    sIn = main_pool_alloc(ALIGN16(sMaxSize + sMaxSize / 8 + 256), MEMORY_POOL_LEFT);
    sRef = main_pool_alloc(ALIGN16(sMaxSize) + 64, MEMORY_POOL_LEFT);
    sOut = main_pool_alloc(ALIGN16(sMaxSize) + 64, MEMORY_POOL_LEFT);
    if (sIn && sRef && sOut) start_worker();
    else SHOW(1, "ERROR: not enough memory for %d", (int) sMaxSize);

    osSetTimer(&timer, OS_USEC_TO_CYCLES(100000), OS_USEC_TO_CYCLES(100000), &queue, NULL);
    while (TRUE) {
        osRecvMesg(&queue, NULL, OS_MESG_BLOCK);
        poll_sc64();
        if (sJobActive && osGetCount() - sJobStart > 46875 * 1500) {
            u32 v = sJobVariant;
            __OSThreadContext *c = &sWorker.context;
            osStopThread(&sWorker);
            sHung[v] = sSegment + 1;
            sJobActive = 0;
            sprintf(sRow, "%s %s seg %d pc+%x cause %x", (sWorker.flags & OS_FLAG_FAULT) ? "CRASH" : "HANG", sNames[v],
                    (int) sSegment + 1, (unsigned) (c->pc - (u32) sUnpack[v]), (unsigned) c->cause);
            show(20, sRow);
            sprintf(sRow, "in+%x out+%x len %x off %x mlen %x bad %x", (unsigned) ((u32) c->s0 - (u32) sIn),
                    (unsigned) ((u32) c->s2 - (u32) sOut), (unsigned) c->s4, (unsigned) c->s6, (unsigned) c->t7,
                    (unsigned) c->badvaddr);
            show(21, sRow);
            osDestroyThread(&sWorker);
            osCreateMesgQueue(&gDmaMesgQueue, gDmaMesgBuf, ARRAY_COUNT(gDmaMesgBuf));
            start_worker(); // this segment is measured again without the broken variant
        }
    }
}

// Main thread has a tiny stack
void lz4b_bench(void) {
    static OSThread thread;
    static u64 stack[0x400];
    static OSMesgQueue queue;
    static OSMesg mesg;
    osCreateMesgQueue(&queue, &mesg, 1);
    osCreateThread(&thread, 20, supervisor, NULL, stack + ARRAY_COUNT(stack), 110);
    osStartThread(&thread);
    osRecvMesg(&queue, NULL, OS_MESG_BLOCK);
}
