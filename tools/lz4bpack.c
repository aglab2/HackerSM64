// Written by aglab2

/**
 * LZ4B block format, all values are big endian. Every token is a byte: copy literals and then copy a match.
 *
 * Header, 16 bytes:
 *   u8  magic[4]     "LZ4B"
 *   u32 size         decompressed size
 *   u8  offsetShift  all match offsets are multiples of '1 << offsetShift'
 *   u8  unused[7]
 *
 * Tokens, LLL is the length of literals and M is the code for the length of the match:
 *   00MMMLLL - literals, near match
 *   01MMMLLL - literals, repeat match: same offset as in the last match
 *   10MMMLLL - literals, far match
 *   110MMMMM - near match
 *   1110MMMM - far match
 *   1111MMMM - repeat match: offset that was used before the last one, they are swapped
 * Then goes:
 *   offset   - x << offsetShift, 1 byte for near and 2 bytes for far. Far x=0 is the end of the stream,
 *              it goes after the literals of this token are copied
 *   literals - all of them if LLL is not 0, first 8 otherwise
 *   varint   - 'literals length - 8', only if LLL is 0
 *   literals - the rest of them, only if LLL is 0
 *   varint   - rest of the match length, only if all bits of M are set
 * Match length is M + 2 for near, M + 3 for far, M + 1 for repeat with literals and M + 2 for repeat without them.
 * Varint is 7 bits per byte starting from the lowest, highest bit is set if there are more bytes.
 * Near and far matches always become the last offset, even if it is the same one.
 */

// steps[i] is the cheapest known way to unpack the first 'i' bytes that ends with a match. Go over all positions from
// the start to the end, and from each one try to add a token: '0 or more literals, then a match'. Every match gives
// a price for the position where it ends, and only the cheapest one is kept. Path is then restored from the end.

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esa_matchfinder.h"

#define HEADER_SIZE 16
#define END_TOKEN_SIZE 16 // more than enough, it is a token with varint and offset
#define MIN_LENGTH 2     // shortest match to look for
#define MAX_LENGTH 1024  // longer matches are split, this is the limit of the match finder
#define NICE_LENGTH 128  // shorter lengths are not tried for matches longer than this
#define OFFSET_SHIFT_COUNT 4
#define MAX_ALIGN (1 << (OFFSET_SHIFT_COUNT - 1))
// Offset shift is picked by the price of the last SAMPLE_SIZE bytes from each SAMPLE_PERIOD
#define SAMPLE_SIZE 0x100
#define SAMPLE_PERIOD 0x1000
#define SAMPLE_MIN_SIZE 0x4000 // smaller files are parsed whole

#define LITERALS_EX_MIN 8 // this many literals and more need a varint, it goes after the first LITERALS_EX_MIN of them
#define LITERALS_BITS 3   // of the token, after them goes the length of the match
#define NEAR_REACH 0xFF   // offsets that fit in 1 byte...
#define FAR_REACH 0xFFFF  // ...and in 2 bytes
#define VARINT_BITS 7
#define VARINT_MAX 0x7F
#define VARINT_MORE 0x80  // there are more bytes after this one

enum { NEAR, REPEAT, FAR };

// Data unpacked recently is still in 8KB data cache
#define CACHED_REACH (0x2000 - 0x40)

// Price is in 1/16 of a bit: size of the token and also the time to unpack it, 1 CPU cycle is worth 3/16 of a bit.
// Cycles are counted from the code in lz4b_fast.s and have to be updated with it, cache miss is measured on console
#define CYCLE_PRICE 3
#define PRICE_BITS(bits) ((bits) * 16)
#define PRICE_BYTES(bytes) PRICE_BITS(8 * (bytes))
#define PRICE_CYCLES(cycles) ((cycles) * CYCLE_PRICE)
#define CYCLES_LONG_LITERALS 16     // literals with varint...
#define CYCLES_LITERALS_COPY 10     // ...and each 8 bytes of them
#define CYCLES_LONG_COPY 9          // each 8 bytes if match is longer than 8
#define CYCLES_FILL 22              // offsets 1, 2 and 4 if the match overlaps itself...
#define CYCLES_FILL_COPY 7          // ...and each 8 bytes of them
#define CYCLES_COPY_BYTE 9          // other small offsets are copied by byte if the match overlaps itself
#define CYCLES_CACHE_MISS 75        // each 16 byte line that is not in data cache
#define CYCLES_VARINT 7
#define COPY_SIZE 8                 // bytes that are copied at once
#define CACHE_LINE_SIZE 16

// [has literals][kind of the match], 'cycles' are for the whole token with up to 7 literals and a match up to 8 bytes
static const struct { int token, minLength, maxCode, cycles; } types[2][3] = {
    { [NEAR] = { 0xC0, 2, 31, 24 }, [REPEAT] = { 0xF0, 2, 15, 28 }, [FAR] = { 0xE0, 3, 15, 31 } },
    { [NEAR] = { 0x00, 2, 7, 28 }, [REPEAT] = { 0x40, 1, 7, 27 }, [FAR] = { 0x80, 3, 7, 35 } },
};

// The last token on the path: literals from 'start' and then a match
struct Step {
    int price;
    int start;
    int literals;
    int kind;
    int offset;     // of this match
    int prevOffset; // of the match before it
};

static int min_int(int a, int b) {
    return a < b ? a : b;
}

static int max_int(int a, int b) {
    return a > b ? a : b;
}

static int varint_size(int value) {
    int size = 1;
    while (value >>= VARINT_BITS) size++;
    return size;
}

// MARK: Prices

static int literals_price(int count) {
    if (count < LITERALS_EX_MIN) return PRICE_BYTES(count);
    return PRICE_BYTES(count + varint_size(count - LITERALS_EX_MIN)) + PRICE_CYCLES(CYCLES_LONG_LITERALS + CYCLES_LITERALS_COPY * count / COPY_SIZE);
}

static int match_price(int hasLiterals, int kind, int offset, int length) {
    static const int offsetSizes[] = { [NEAR] = 1, [REPEAT] = 0, [FAR] = 2 };
    int bytes = 1 + offsetSizes[kind];
    int cycles = types[hasLiterals][kind].cycles;
    int copies = (length + COPY_SIZE - 1) / COPY_SIZE;

    int rest = length - types[hasLiterals][kind].minLength - types[hasLiterals][kind].maxCode;
    if (rest >= 0) {
        bytes += varint_size(rest);
        cycles += CYCLES_VARINT;
    }
    if (offset < length && offset < COPY_SIZE) { // overlaps itself
        int isFill = offset == 1 || offset == 2 || offset == 4;
        cycles += CYCLES_FILL + (isFill ? CYCLES_FILL_COPY * copies : CYCLES_COPY_BYTE * length);
    } else if (length > COPY_SIZE) {
        cycles += CYCLES_LONG_COPY * copies;
    }
    if (offset > CACHED_REACH) cycles += CYCLES_CACHE_MISS * (1 + length / CACHE_LINE_SIZE);
    return PRICE_BYTES(bytes) + PRICE_CYCLES(cycles);
}

// MARK: Parser

static int match_length(const uint8_t *data, int end, int pos, int offset) {
    int length = 0;
    int limit = min_int(end - pos, MAX_LENGTH);
    while (length < limit && data[pos + length] == data[pos + length - offset]) length++;
    return length;
}

// Token has literals from 'start' to 'pos' and then a match, try all of its lengths.
// Lengths up to 'covered' are skipped, there is a closer match for them
static void try_match(struct Step *steps, int start, int pos, int kind, int offset, int covered, int maxLength) {
    int literals = pos - start;
    int price = steps[start].price + literals_price(literals);
    int length = maxLength > NICE_LENGTH ? maxLength : max_int(covered + 1, types[literals > 0][kind].minLength);
    // Repeat after literals is the only match that does not change the offsets
    int prevOffset = literals > 0 && kind == REPEAT ? steps[start].prevOffset : steps[start].offset;
    for (; length <= maxLength; length++) {
        struct Step step = { price + match_price(literals > 0, kind, offset, length), start, literals, kind, offset, prevOffset };
        if (step.price < steps[pos + length].price) steps[pos + length] = step;
    }
}

// Offsets have to be multiples of 'align', so the finder number N only knows about positions N, N + align, ...
// They all have an extra byte before the data, because the first position is never found
static void rewind_finders(void **finders, int align, int size) {
    for (int i = 0; i < align && i < size; i++) {
        esa_matchfinder_rewind(finders[i], 0);
        esa_matchfinder_skip(finders[i], 1 + i);
    }
}

// Has to be called once for each position in order, and then the finder has to be moved by 1 byte
static void *finder_at(void **finders, int pos, int shift) {
    int align = 1 << shift;
    void *finder = finders[pos % align];
    if (pos >= align) esa_matchfinder_skip(finder, align - 1);
    return finder;
}

// Finds the cheapest path from 'begin' to 'end' and returns its price. Matches can still copy the data before 'begin'.
// 'steps[end]' can also be the end token, it has literals but no match
static int parse(const uint8_t *data, int begin, int end, int shift, void **finders, struct Step *steps) {
    for (int i = begin + 1; i <= end; i++) steps[i].price = INT_MAX;
    steps[begin] = (struct Step) { 0 };

    int start = begin; // literals that end at 'pos' are the cheapest if they start here
    for (int pos = begin; pos <= end; pos++) {
        if (pos > begin && steps[pos - 1].price < INT_MAX
            && steps[pos - 1].price + literals_price(1) <= steps[start].price + literals_price(pos - start)) start = pos - 1;
        if (pos == end) break;

        // Next match goes after the literals from 'start', or right after the match that ends here if there is one
        int starts[2] = { start, pos };
        int startCount = start == pos || steps[pos].price == INT_MAX ? 1 : 2;

        for (int i = 0; i < startCount; i++) {
            const struct Step *step = &steps[starts[i]];
            int offset = starts[i] < pos ? step->offset : step->prevOffset;
            if (offset) try_match(steps, starts[i], pos, REPEAT, offset, 0, match_length(data, end, pos, offset));
        }

        ESA_MATCHFINDER_MATCH matches[MAX_LENGTH];
        void *finder = finder_at(finders, pos, shift);
        int count = esa_matchfinder_find_all_matches_in_window(finder, matches, (FAR_REACH << shift) + 1) - matches;
        for (int m = 0; m < count; m++) { // from the longest and farthest to the shortest and closest
            int covered = m + 1 < count ? matches[m + 1].length : 0;
            int length = min_int(matches[m].length, end - pos);
            int offset = pos + 1 - matches[m].offset; // finder returns the position of the match
            int kind = offset <= NEAR_REACH << shift ? NEAR : FAR;
            for (int i = 0; i < startCount; i++) try_match(steps, starts[i], pos, kind, offset, covered, length);
        }
    }

    int price = steps[start].price + literals_price(end - start);
    if (end > begin && steps[end].price <= price) return steps[end].price;
    steps[end] = (struct Step) { price, start, end - start, FAR, 0, 0 };
    return price;
}

// Price of the samples only, it is enough to compare the shifts
static int sampled_price(const uint8_t *data, int size, int shift, void **finders, struct Step *steps) {
    rewind_finders(finders, 1 << shift, size);
    if (size < SAMPLE_MIN_SIZE) return parse(data, 0, size, shift, finders, steps);

    int price = 0;
    int pos = 0;
    for (int end = SAMPLE_PERIOD; end <= size; end += SAMPLE_PERIOD) {
        // Data between the samples is not parsed, but it has to be known to the finders
        for (; pos < end - SAMPLE_SIZE; pos++) esa_matchfinder_advance(finder_at(finders, pos, shift), 1);
        price += parse(data, pos, end, shift, finders, steps);
        pos = end;
    }
    return price;
}

// MARK: Encoder

static uint8_t *put_varint(uint8_t *out, int value) {
    for (; value > VARINT_MAX; value >>= VARINT_BITS) *out++ = VARINT_MORE | (value & VARINT_MAX);
    *out++ = value;
    return out;
}

// Token without a match is the end of the stream, it is a far one with offset 0
static uint8_t *put_token(uint8_t *out, const uint8_t *data, const struct Step *step, int length, int shift) {
    int hasLiterals = step->literals > 0;
    int maxCode = types[hasLiterals][step->kind].maxCode;
    int code = step->offset ? length - types[hasLiterals][step->kind].minLength : 0;
    int offset = step->offset >> shift;

    int token = min_int(code, maxCode);
    if (hasLiterals) token = token << LITERALS_BITS | (step->literals < LITERALS_EX_MIN ? step->literals : 0);
    *out++ = types[hasLiterals][step->kind].token | token;
    if (step->kind == FAR) *out++ = offset >> 8;
    if (step->kind != REPEAT) *out++ = offset;
    int first = min_int(step->literals, LITERALS_EX_MIN);
    int rest = step->literals - first;
    memcpy(out, data + step->start, first);
    out += first;
    if (step->literals >= LITERALS_EX_MIN) out = put_varint(out, rest);
    memcpy(out, data + step->start + first, rest);
    out += rest;
    if (code >= maxCode) out = put_varint(out, code - maxCode);
    return out;
}

static uint8_t *encode(uint8_t *out, const uint8_t *data, int size, int shift, const struct Step *steps) {
    const uint8_t header[HEADER_SIZE] = { 'L', 'Z', '4', 'B', size >> 24, size >> 16, size >> 8, size, shift };
    memcpy(out, header, HEADER_SIZE);
    out += HEADER_SIZE;

    // Steps only know where they start, so collect the ends of them from the last one to the first
    int *ends = malloc((size + 1) * sizeof(*ends));
    int count = 0;
    for (int end = size; end > 0; end = steps[end].start) ends[count++] = end;

    int hasEnd = 0;
    while (count-- > 0) {
        const struct Step *step = &steps[ends[count]];
        out = put_token(out, data, step, ends[count] - step->start - step->literals, shift);
        hasEnd = step->offset == 0;
    }
    if (!hasEnd) out = put_token(out, data, &(struct Step) { .kind = FAR }, 0, shift);
    free(ends);
    return out;
}

// MARK: Tool

int main(int argc, char *argv[]) {
    if (argc < 3) {
        printf("Usage: %s [SRC_PATH] [DST_PATH]\n", argv[0]);
        return 1;
    }

    FILE *file = fopen(argv[1], "rb");
    if (!file) return perror(argv[1]), 1;
    fseek(file, 0, SEEK_END);
    int size = ftell(file);
    rewind(file);
    uint8_t *block = calloc(1, size + 1); // extra byte is for the match finders
    uint8_t *data = block + 1;
    struct Step *steps = malloc((size + 1) * sizeof(*steps));
    uint8_t *packed = malloc(HEADER_SIZE + 2 * size + END_TOKEN_SIZE);
    if (!block || !steps || !packed) return fprintf(stderr, "out of memory\n"), 1;
    if (fread(data, 1, size, file) != (size_t) size) return perror(argv[1]), 1;
    fclose(file);

    // Largest shift needs the most finders, the others only use some of them
    void *finders[MAX_ALIGN];
    finders[0] = esa_matchfinder_create(size + 1, MIN_LENGTH, MAX_LENGTH);
    if (!finders[0] || esa_matchfinder_parse(finders[0], block, size + 1)) return fprintf(stderr, "match finder failed\n"), 1;
    for (int i = 1; i < MAX_ALIGN; i++) {
        finders[i] = esa_matchfinder_copy(finders[0]); // all of them have the same data, so it is parsed only once
        if (!finders[i]) return fprintf(stderr, "out of memory\n"), 1;
    }

    // Offsets are multiples of '1 << shift'. Take the cheapest shift and only then parse the whole file
    int bestShift = 0;
    int bestPrice = INT_MAX;
    for (int shift = 0; shift < OFFSET_SHIFT_COUNT; shift++) {
        int price = sampled_price(data, size, shift, finders, steps);
        if (price < bestPrice) {
            bestPrice = price;
            bestShift = shift;
        }
    }
    rewind_finders(finders, 1 << bestShift, size);
    parse(data, 0, size, bestShift, finders, steps);
    uint8_t *end = encode(packed, data, size, bestShift, steps);

    file = fopen(argv[2], "wb");
    if (!file || fwrite(packed, 1, end - packed, file) != (size_t) (end - packed) || fclose(file)) return perror(argv[2]), 1;
    return 0;
}
