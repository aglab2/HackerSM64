#pragma once

#include "dma_async.h"
#include "game/emutest.h"

// Output buffer must be aligned to 16 and have this many extra bytes after the output size aligned to 16.
// 'lz4b_unpack_fast' creates cache lines past the end of the output, which fills them with garbage.
#define LZ4B_OUTPUT_PADDING 32

extern void lz4b_unpack_slow(const uint8_t* restrict inbuf, uint8_t* restrict dst, struct DMAAsyncCtx* ctx);
extern void lz4b_unpack_fast(const uint8_t* restrict inbuf, uint8_t* restrict dst, struct DMAAsyncCtx* ctx);

static inline void lz4b_unpack(const uint8_t* restrict inbuf, uint8_t* restrict dst, struct DMAAsyncCtx* ctx)
{
    if (gIsConsole)
    {
        return lz4b_unpack_fast(inbuf, dst, ctx);
    }
    else
    {
        return lz4b_unpack_slow(inbuf, dst, ctx);
    }
}
