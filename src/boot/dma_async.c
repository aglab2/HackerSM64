#include "dma_async.h"

#include "game/main.h"

#define DMA_ASYNC_BLOCK_SIZE 0x1000

static OSIoMesg sDmaAsyncIoMesgs[DMA_ASYNC_QUEUE_DEPTH];
static u32 sDmaAsyncIoMesgIndex;

// PI manager starts the next queued block by itself, so PI does not idle until this thread asks for more data
static void dma_async_ctx_fill_queue(struct DMAAsyncCtx* ctx) {
    while (ctx->size != 0 && ctx->pending < DMA_ASYNC_QUEUE_DEPTH) {
        u32 copySize = (ctx->size >= DMA_ASYNC_BLOCK_SIZE) ? DMA_ASYNC_BLOCK_SIZE : ctx->size;

        // Blocks are finished in order, so the oldest message is always free here
        OSIoMesg* ioMesg = &sDmaAsyncIoMesgs[sDmaAsyncIoMesgIndex];
        sDmaAsyncIoMesgIndex = (sDmaAsyncIoMesgIndex + 1) % DMA_ASYNC_QUEUE_DEPTH;
        osPiStartDma(ioMesg, OS_MESG_PRI_NORMAL, OS_READ, (uintptr_t) ctx->srcStart, ctx->dest, copySize, &gDmaMesgQueue);

        ctx->srcStart += copySize;
        ctx->dest += copySize;
        ctx->size -= copySize;
        ctx->pending++;
    }
}

void dma_async_ctx_init(struct DMAAsyncCtx* ctx, u8 *dest, u8 *srcStart, u8 *srcEnd) {
    u32 size = ALIGN16(srcEnd - srcStart);
    osInvalDCache(dest, size);

    ctx->srcStart = srcStart;
    ctx->dest = dest;
    ctx->size = size;
    ctx->ready = dest;
    ctx->pending = 0;
    dma_async_ctx_fill_queue(ctx);
}

void* dma_async_ctx_read(struct DMAAsyncCtx* ctx) {
    // wait for the oldest DMA issued
    osRecvMesg(&gDmaMesgQueue, &gMainReceivedMesg, OS_MESG_BLOCK);
    ctx->pending--;

    dma_async_ctx_fill_queue(ctx);
    if (ctx->pending == 0) {
        // we are done, return a dummy address that is so gigantic that we will never be called again
        return (void*) 0x80800000;
    }

    // only the last block can be smaller and it is handled above
    const u32 margin = 16;
    ctx->ready += DMA_ASYNC_BLOCK_SIZE;
    return ctx->ready - margin;
}
