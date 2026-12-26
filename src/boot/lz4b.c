#ifdef LZ4B

#include "lz4b.h"

#include "macros.h"

// 'dma_async_ctx_read' will wait for the current DMA request and fire the next DMA request
static inline void lz4b_dma_check(const uint8_t* check, const uint8_t** dmaLimit, struct DMAAsyncCtx* ctx)
{
    if (check > *dmaLimit)
    {
        *dmaLimit = dma_async_ctx_read(ctx);
    }
}

static inline int lz4b_load_varint(const uint8_t* restrict* inbuf)
{
    int value = 0;
    int shift = 0;
    int8_t next;
    do
    {
        next = *(int8_t*) (*inbuf);
        (*inbuf)++;
        value |= (next & 0x7f) << shift;
        shift += 7;
    } while (next < 0);
    return value;
}

// Same values as in the tokens with literals
enum { MATCH_NEAR, MATCH_REPEAT, MATCH_FAR };

// Format is described in tools/lz4bpack.c
OPTIMIZE_OS void lz4b_unpack_slow(const uint8_t* restrict inbuf, uint8_t* restrict dst, struct DMAAsyncCtx* ctx)
{
    int offsetShift = *(int8_t*) (inbuf + 8);
    int matchOffset = 0;
    int prevOffset = 0;
    const uint8_t* dmaLimit = inbuf;
    inbuf += 16;
    while (1)
    {
        // DMA margin covers everything but long literals, they are checked separately
        lz4b_dma_check(inbuf, &dmaLimit, ctx);

        int token = *inbuf;
        int matchCode = token;
        inbuf++;

        // Repeat matches without literals use the offset before the last one
        int repeatOffset = prevOffset;
        int repeatMin = 2;
        int matchLim;
        if (token < 0xC0)
        {
            repeatOffset = matchOffset;
            repeatMin = 1;
            matchLim = 7;

            matchCode >>= 3;
            int len = token & 7;
            if (len)
            {
                const uint64_t data = GET_UNALIGNED8(inbuf);
                inbuf += len;
                PUT_UNALIGNED8(data, dst);
                dst += len;
            }
            else
            {
                len = 8 + lz4b_load_varint(&inbuf);
                const uint8_t* copySrc = inbuf;
                inbuf += len;
                do
                {
                    lz4b_dma_check(copySrc, &dmaLimit, ctx);
                    const uint64_t data = GET_UNALIGNED8(copySrc);
                    copySrc += 8;
                    PUT_UNALIGNED8(data, dst);
                    dst += 8;
                    len -= 8;
                } while (len > 0);
                dst += len;
                lz4b_dma_check(inbuf, &dmaLimit, ctx);
            }
            token >>= 6;
        }
        else
        {
            matchLim = token < 0xE0 ? 31 : 15;
            token = token < 0xE0 ? MATCH_NEAR : token < 0xF0 ? MATCH_FAR : MATCH_REPEAT;
        }

        int matchLen = matchCode & matchLim;
        int hasVarint = matchLen == matchLim;
        if (token == MATCH_REPEAT)
        {
            // The last offset stays the same with literals, otherwise it is swapped with the previous one
            if (repeatMin == 2)
                prevOffset = matchOffset;

            matchOffset = repeatOffset;
            matchLen += repeatMin;
        }
        else
        {
            prevOffset = matchOffset;
            matchOffset = *inbuf;
            inbuf++;
            if (token == MATCH_FAR)
            {
                matchOffset = (matchOffset << 8) | *inbuf;
                inbuf++;
                if (!matchOffset)
                    return;

                matchLen += 3;
            }
            else
            {
                matchLen += 2;
            }
            matchOffset <<= offsetShift;
        }

        if (hasVarint)
        {
            matchLen += lz4b_load_varint(&inbuf);
        }

        const uint8_t* copySrc = dst - matchOffset;
        if (matchOffset > matchLen || matchOffset >= 8)
        {
            do
            {
                const uint64_t data = GET_UNALIGNED8(copySrc);
                copySrc += 8;
                PUT_UNALIGNED8(data, dst);
                dst += 8;
                matchLen -= 8;
            } while (matchLen > 0);
            dst += matchLen;
        }
        else
        {
            if (1 == matchOffset)
            {
                // I could use 64 bit integer here but generated code is disgusting
                uint32_t data = *copySrc;
                data |= data << 8;
                data |= data << 16;
                do
                {
                    PUT_UNALIGNED4(data, dst);
                    dst += 4;
                    matchLen -= 4;
                } while (matchLen > 0);
                dst += matchLen;            
            }
            else
            {
                do
                {
                    uint8_t data = *copySrc;
                    copySrc++;
                    *dst = data;
                    dst++;
                    matchLen--;
                } while (matchLen > 0);
            }
        }

        // repeat the loop...
    }
}

#endif
