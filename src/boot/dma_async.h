#pragma once

#include "types.h"

// Blocks that are requested ahead. 'gDmaMesgBuf' must have space for all of them, otherwise messages are lost
#define DMA_ASYNC_QUEUE_DEPTH 2

struct DMAAsyncCtx {
    u8* srcStart;
    u8* dest;
    u32 size;    // not requested yet
    u8* ready;   // end of the loaded data
    u32 pending; // blocks that are requested but not received
};

// Starts to DMA the first blocks
void dma_async_ctx_init(struct DMAAsyncCtx* ctx, u8 *dest, u8 *srcStart, u8 *srcEnd);

// Waits for the oldest requested block and requests the next one
void* dma_async_ctx_read(struct DMAAsyncCtx* ctx);
