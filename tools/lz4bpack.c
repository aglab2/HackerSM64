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
 *   00LLLMMM - literals, near match
 *   01LLLMMM - literals, repeat match: same offset as in the last match
 *   10LLLMMM - literals, far match
 *   110MMMMM - near match
 *   1110MMMM - far match
 *   1111MMMM - repeat match: offset that was used before the last one, they are swapped
 * Then goes:
 *   varint   - 'literals length - 8', only if LLL is 0
 *   literals
 *   offset   - x << offsetShift, 1 byte for near and 2 bytes for far. Far x=0 is the end of the stream
 *   varint   - rest of the match length, only if all bits of M are set
 * Match length is M + 2 for near, M + 3 for far, M + 1 for repeat with literals and M + 2 for repeat without them.
 * Varint is 7 bits per byte starting from the lowest, highest bit is set if there are more bytes.
 * Near and far matches always become the last offset, even if it is the same one.
 */

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HEADER_SIZE 16
#define LITERALS_EX_MIN 8
#define NEAR_REACH 0xFF
#define FAR_REACH 0xFFFF

#define HASH_BITS 16

// Data unpacked recently is still in 8KB data cache
#define CACHED_REACH (0x2000 - 0x40)

// Matches longer than this are always taken in full
#define NICE_LENGTH 512

// Price is in 1/16 of a bit. Time to unpack is a part of the price too: CYCLE_PRICE is how much data is worth
// spending to save 1 CPU cycle, 0 gives the smallest output.
// Measured on console with all segments of the vanilla game: going from 2 to 3 makes data 0.7% larger and loads
// 1.1% faster, from 3 to 4 is 0.6% larger and 0.4% faster, and loads get slower again after that.
// Cycles are counted from the code in lz4b_fast.s and have to be updated with it, see 'match_cycles'
#define PRICE_BITS(bits) ((bits) * 16)
#define CYCLE_PRICE 3
#define PRICE_CYCLES(cycles) ((cycles) * CYCLE_PRICE)
#define CYCLES_LONG_LITERALS 21     // literals with varint...
#define CYCLES_LITERALS_COPY 10     // ...and each 8 bytes of them
#define CYCLES_LONG_COPY 9          // each 8 bytes if match is longer than 8
#define CYCLES_FILL 22              // offsets 1, 2 and 4 if the match overlaps itself...
#define CYCLES_FILL_COPY 7          // ...and each 8 bytes of them
#define CYCLES_COPY_BYTE 9          // other small offsets are copied by byte if the match overlaps itself
#define CYCLES_CACHE_MISS 57        // each 16 byte line that is not in data cache
#define CYCLES_VARINT 7
#define PRICE_MAX (INT_MAX / 2)

struct Buffer {
    uint8_t *data;
    int size;
};

struct Match {
    int length;
    int offset;
};

// Longest matches for each position. Closer ones can be shorter, but they are smaller or faster to unpack
struct Matches {
    struct Match *near;
    struct Match *cached;
    struct Match *far;
};

static void fail(const char *message) {
    fprintf(stderr, "lz4bpack: %s\n", message);
    exit(1);
}

static void *allocate(size_t size) {
    void *ptr = calloc(1, size);
    if (!ptr) fail("out of memory");
    return ptr;
}

static int varint_size(int value) {
    int size = 1;
    while (value > 0x7F) {
        value >>= 7;
        size++;
    }
    return size;
}

// MARK: Match finder

// Finds the longest match for each position with offsets that are up to 'reach' and are multiples of 'align'
static struct Match *find_matches(const struct Buffer *src, int reach, int align, int minLength) {
    const uint8_t *data = src->data;
    int size = src->size;
    struct Match *matches = allocate((size + 1) * sizeof(*matches));
    int *heads = allocate((1 << HASH_BITS) * sizeof(*heads));
    int *prevs = allocate((size + 1) * sizeof(*prevs));
    memset(heads, -1, (1 << HASH_BITS) * sizeof(*heads));

    struct Match best = { 0, 0 };
    for (int i = 0; i + minLength <= size; i++) {
        uint32_t key = (data[i] << 8) | data[i + 1];
        if (minLength > 2) key = (key << 8) | data[i + 2];
        // Aligned matches always have the same low bits of the position
        uint32_t hash = ((key * 8 + (i & (align - 1))) * 2654435761u) >> (32 - HASH_BITS);

        // Continue the long match from the previous position, otherwise search takes forever on repeating data
        if (best.length > NICE_LENGTH) {
            best.length--;
        } else {
            best.length = 0;
            for (int pos = heads[hash]; pos >= 0 && i - pos <= reach; pos = prevs[pos]) {
                if ((i - pos) & (align - 1)) continue;
                if (i + best.length >= size) break;
                if (data[pos + best.length] != data[i + best.length]) continue;

                int length = 0;
                while (i + length < size && data[pos + length] == data[i + length]) length++;
                if (length > best.length) {
                    best.length = length;
                    best.offset = i - pos;
                    if (length > NICE_LENGTH) break;
                }
            }
        }

        if (best.length >= minLength) matches[i] = best;
        prevs[i] = heads[hash];
        heads[hash] = i;
    }

    free(heads);
    free(prevs);
    return matches;
}

static struct Matches find_all_matches(const struct Buffer *src, int offsetShift, int nearReach, int nearMin,
                                       int farReach, int farMin) {
    int align = 1 << offsetShift;
    int reach = farReach << offsetShift;
    return (struct Matches) {
        .near = find_matches(src, nearReach << offsetShift, align, nearMin),
        .cached = find_matches(src, reach < CACHED_REACH ? reach : CACHED_REACH, align, farMin),
        .far = find_matches(src, reach, align, farMin),
    };
}

static void free_matches(struct Matches *matches) {
    free(matches->near);
    free(matches->cached);
    free(matches->far);
}

// MARK: Optimal parser

static int long_literals_price(int length) {
    return PRICE_CYCLES(CYCLES_LONG_LITERALS + CYCLES_LITERALS_COPY * length / 8);
}

enum MatchKind {
    MATCH_NEAR,
    MATCH_REPEAT,
    MATCH_FAR,
    MATCH_COUNT,
};

enum State {
    STATE_ANY,      // start of the token
    STATE_LITERALS, // after literals, match with the same token is next
    STATE_COUNT,
};

struct MatchType {
    int token;
    int min;
    int limit;  // code that is followed by varint
    int cycles; // whole token with the match up to 8 bytes, literals up to 7 bytes are included
};

static const struct MatchType matchTypes[STATE_COUNT][MATCH_COUNT] = {
    [STATE_ANY] = { [MATCH_NEAR] = { 0xC0, 2, 31, 24 }, [MATCH_REPEAT] = { 0xF0, 2, 15, 28 }, [MATCH_FAR] = { 0xE0, 3, 15, 31 } },
    [STATE_LITERALS] = { [MATCH_NEAR] = { 0x00, 2, 7, 30 }, [MATCH_REPEAT] = { 0x40, 1, 7, 28 }, [MATCH_FAR] = { 0x80, 3, 7, 37 } },
};

static int match_cycles(const struct MatchType *type, int offset, int length) {
    int copies = (length + 7) / 8;
    int cycles = type->cycles;
    if (offset < length && offset < 8) {
        bool isFill = offset == 1 || offset == 2 || offset == 4;
        cycles += CYCLES_FILL + (isFill ? CYCLES_FILL_COPY * copies : CYCLES_COPY_BYTE * length);
    } else if (length > 8) {
        cycles += CYCLES_LONG_COPY * copies;
    }
    if (offset > CACHED_REACH) cycles += CYCLES_CACHE_MISS * (1 + length / 16);
    return cycles;
}

static const int offsetSizes[MATCH_COUNT] = { [MATCH_NEAR] = 1, [MATCH_REPEAT] = 0, [MATCH_FAR] = 2 };

struct Node {
    int price;
    int from;
    int offset;     // last offset
    int prevOffset; // offset before the last one
    enum MatchKind match;
    enum State fromState;
};

static void relax_literals(struct Node (*nodes)[STATE_COUNT], int from, int to, int price) {
    struct Node *node = &nodes[to][STATE_LITERALS];
    if (price >= node->price) return;

    *node = nodes[from][STATE_ANY];
    node->price = price;
    node->from = from;
}

static void relax_matches(struct Node (*nodes)[STATE_COUNT], int pos, enum State state,
                               enum MatchKind match, int offset, int maxLength) {
    const struct Node *from = &nodes[pos][state];
    const struct MatchType *type = &matchTypes[state][match];
    if (maxLength < type->min) return;

    // Last offset only stays the same for repeat with literals
    bool keepOffsets = match == MATCH_REPEAT && state == STATE_LITERALS;
    struct Node next = {
        .from = pos,
        .offset = offset,
        .prevOffset = keepOffsets ? from->prevOffset : from->offset,
        .match = match,
        .fromState = state,
    };

    int base = from->price + PRICE_BITS(8 + 8 * offsetSizes[match]);
    int length = maxLength > NICE_LENGTH ? maxLength : type->min;
    for (; length <= maxLength; length++) {
        int rest = length - type->min - type->limit;
        next.price = base + PRICE_CYCLES(match_cycles(type, offset, length));
        if (rest >= 0) next.price += PRICE_BITS(8 * varint_size(rest)) + PRICE_CYCLES(CYCLES_VARINT);
        if (next.price < nodes[pos + length][STATE_ANY].price) nodes[pos + length][STATE_ANY] = next;
    }
}

static int repeat_length(const struct Buffer *src, int pos, int offset) {
    if (offset == 0) return 0;

    int length = 0;
    while (length < NICE_LENGTH && pos + length < src->size && src->data[pos + length] == src->data[pos + length - offset]) {
        length++;
    }
    return length;
}

static struct Node (*parse(const struct Buffer *src, const struct Matches *matches))[STATE_COUNT] {
    int size = src->size;
    struct Node (*nodes)[STATE_COUNT] = allocate((size + 1) * sizeof(*nodes));
    for (int i = 0; i <= size; i++) {
        nodes[i][STATE_ANY].price = PRICE_MAX;
        nodes[i][STATE_LITERALS].price = PRICE_MAX;
    }
    nodes[0][STATE_ANY].price = 0;

    // Literals with a single byte varint are all checked, for the longer ones only track the best start
    const int longLiterals = LITERALS_EX_MIN + 0x80;
    int longStart = -1;
    int longPrice = PRICE_MAX;

    for (int i = 0; i <= size; i++) {
        if (longStart >= 0) {
            longPrice += PRICE_BITS(8) + PRICE_CYCLES(CYCLES_LITERALS_COPY) / 8;
            int length = i - longStart - LITERALS_EX_MIN;
            if (varint_size(length) != varint_size(length - 1)) longPrice += PRICE_BITS(8);
        }
        if (i >= longLiterals) {
            int start = i - longLiterals;
            int base = nodes[start][STATE_ANY].price;
            int price = base + PRICE_BITS(16 + 8 * longLiterals) + long_literals_price(longLiterals);
            if (base < PRICE_MAX && price < longPrice) {
                longStart = start;
                longPrice = price;
            }
        }
        if (longStart >= 0) relax_literals(nodes, longStart, i, longPrice);

        int base = nodes[i][STATE_ANY].price;
        if (base < PRICE_MAX) {
            for (int length = 1; length < longLiterals && i + length <= size; length++) {
                int price = base + PRICE_BITS(8 * length);
                if (length >= LITERALS_EX_MIN) {
                    price += PRICE_BITS(8) + long_literals_price(length);
                }
                relax_literals(nodes, i, i + length, price);
            }
        }

        for (int state = 0; state < STATE_COUNT; state++) {
            const struct Node *node = &nodes[i][state];
            if (node->price >= PRICE_MAX) continue;

            relax_matches(nodes, i, state, MATCH_NEAR, matches->near[i].offset, matches->near[i].length);
            relax_matches(nodes, i, state, MATCH_FAR, matches->cached[i].offset, matches->cached[i].length);
            relax_matches(nodes, i, state, MATCH_FAR, matches->far[i].offset, matches->far[i].length);
            int offset = state == STATE_LITERALS ? node->offset : node->prevOffset;
            relax_matches(nodes, i, state, MATCH_REPEAT, offset, repeat_length(src, i, offset));
        }
    }

    return nodes;
}

// MARK: Encoder

struct Encoder {
    uint8_t *out;
    int pos;
};

static void store_u32(uint8_t *out, uint32_t value) {
    out[0] = value >> 24;
    out[1] = value >> 16;
    out[2] = value >> 8;
    out[3] = value;
}

static void push_varint(struct Encoder *enc, int value) {
    while (value > 0x7F) {
        enc->out[enc->pos++] = 0x80 | (value & 0x7F);
        value >>= 7;
    }
    enc->out[enc->pos++] = value;
}

static struct Buffer encode(const struct Buffer *src, int offsetShift, struct Node (*nodes)[STATE_COUNT]) {
    int size = src->size;
    // Every token removes at least as much as it adds except for the literals with varint
    struct Encoder enc = { .out = allocate(HEADER_SIZE + size + size / 8 + 64) };
    memcpy(enc.out, "LZ4B", 4);
    store_u32(enc.out + 4, size);
    enc.out[8] = offsetShift;
    enc.pos = HEADER_SIZE;

    // Ends of matches, from the end to the start
    int *ends = allocate((size + 1) * sizeof(*ends));
    int count = 0;
    int pos = size;
    enum State state = nodes[size][STATE_ANY].price < nodes[size][STATE_LITERALS].price
                         ? STATE_ANY : STATE_LITERALS;
    int lastLiterals = 0;
    if (state == STATE_LITERALS) {
        pos = nodes[size][state].from;
        lastLiterals = size - pos;
    }
    while (pos > 0) {
        ends[count++] = pos;
        const struct Node *node = &nodes[pos][STATE_ANY];
        pos = node->fromState == STATE_LITERALS ? nodes[node->from][STATE_LITERALS].from : node->from;
    }

    while (count >= 0) {
        // Far match with offset 0 is the end of the stream
        enum MatchKind match = MATCH_FAR;
        int literals = lastLiterals;
        int offsetCode = 0;
        int code = 0;
        int end = size;
        if (count > 0) {
            end = ends[count - 1];
            const struct Node *node = &nodes[end][STATE_ANY];
            match = node->match;
            literals = node->from - pos;
            offsetCode = node->offset >> offsetShift;
            code = end - node->from - matchTypes[node->fromState][match].min;
        }
        count--;

        const struct MatchType *type = &matchTypes[literals ? STATE_LITERALS : STATE_ANY][match];
        int token = type->token | (code < type->limit ? code : type->limit);
        if (literals && literals < LITERALS_EX_MIN) token |= literals << 3;
        enc.out[enc.pos++] = token;
        if (literals >= LITERALS_EX_MIN) push_varint(&enc, literals - LITERALS_EX_MIN);
        memcpy(enc.out + enc.pos, src->data + pos, literals);
        enc.pos += literals;
        if (match == MATCH_NEAR) {
            enc.out[enc.pos++] = offsetCode;
        } else if (match == MATCH_FAR) {
            enc.out[enc.pos++] = offsetCode >> 8;
            enc.out[enc.pos++] = offsetCode;
        }
        if (code >= type->limit) push_varint(&enc, code - type->limit);
        pos = end;
    }
    free(ends);

    return (struct Buffer) { enc.out, enc.pos };
}

// MARK: Verifier

struct Reader {
    const uint8_t *data;
    int size;
    int pos;
};

static uint32_t read_bytes(struct Reader *in, int count) {
    uint32_t value = 0;
    while (count-- > 0) {
        if (in->pos >= in->size) fail("verifier: read past the end of compressed data");
        value = (value << 8) | in->data[in->pos++];
    }
    return value;
}

static int read_varint(struct Reader *in) {
    int value = 0;
    int shift = 0;
    uint32_t next;
    do {
        if (shift > 21) fail("verifier: varint is too long");
        next = read_bytes(in, 1);
        value |= (next & 0x7F) << shift;
        shift += 7;
    } while (next & 0x80);
    return value;
}

// Uses only the values from the header
static void verify(const struct Buffer *src, const struct Buffer *packed) {
    struct Reader in = { packed->data, packed->size, 0 };
    read_bytes(&in, 4);
    int size = read_bytes(&in, 4);
    int offsetShift = read_bytes(&in, 1);
    in.pos = HEADER_SIZE;
    if (size != src->size) fail("verifier: wrong size in the header");

    uint8_t *out = allocate(size + 1);
    int pos = 0;
    int last = 0;
    int prev = 0;
    while (true) {
        int token = read_bytes(&in, 1);
        enum MatchKind match;
        int length, limit;
        bool hasLiterals = token < 0xC0;
        if (hasLiterals) {
            match = token >> 6;
            length = token & 7;
            limit = 7;
            int literals = (token >> 3) & 7;
            if (!literals) literals = read_varint(&in) + LITERALS_EX_MIN;
            if (pos + literals > size) fail("verifier: too many literals");
            for (int i = 0; i < literals; i++) out[pos++] = read_bytes(&in, 1);
        } else {
            match = token < 0xE0 ? MATCH_NEAR : token < 0xF0 ? MATCH_FAR : MATCH_REPEAT;
            limit = match == MATCH_NEAR ? 31 : 15;
            length = token & limit;
        }

        bool hasVarint = length == limit;
        int offset;
        if (match == MATCH_REPEAT) {
            offset = hasLiterals ? last : prev;
            length += hasLiterals ? 1 : 2;
            if (!hasLiterals) prev = last;
        } else {
            offset = read_bytes(&in, match == MATCH_NEAR ? 1 : 2);
            if (!offset && match == MATCH_FAR) break;
            offset <<= offsetShift;
            length += match == MATCH_NEAR ? 2 : 3;
            prev = last;
        }
        last = offset;
        if (hasVarint) length += read_varint(&in);
        if (!offset || offset > pos) fail("verifier: match before the start");
        if (pos + length > size) fail("verifier: match is too long");
        for (int i = 0; i < length; i++, pos++) out[pos] = out[pos - offset];
    }

    if (pos != size || in.pos != in.size) fail("verifier: wrong decompressed size");
    if (memcmp(out, src->data, size)) fail("verifier: wrong decompressed data");
    free(out);
}

// MARK: Tool

struct Candidate {
    struct Buffer packed;
    int price;
};

static void take_cheaper(struct Candidate *best, struct Buffer packed, int price) {
    if (price < best->price) {
        free(best->packed.data);
        *best = (struct Candidate) { packed, price };
    } else {
        free(packed.data);
    }
}

static struct Buffer compress(const struct Buffer *src) {
    struct Candidate best = { .price = INT_MAX };

    for (int offsetShift = 0; offsetShift <= 3; offsetShift++) {
        struct Matches matches = find_all_matches(src, offsetShift, NEAR_REACH, 2, FAR_REACH, 3);
        struct Node (*nodes)[STATE_COUNT] = parse(src, &matches);
        int anyPrice = nodes[src->size][STATE_ANY].price;
        int literalsPrice = nodes[src->size][STATE_LITERALS].price;
        struct Buffer packed = encode(src, offsetShift, nodes);
        free(nodes);
        free_matches(&matches);

        verify(src, &packed);
        take_cheaper(&best, packed, anyPrice < literalsPrice ? anyPrice : literalsPrice);
    }

    return best.packed;
}

static struct Buffer read_file(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file) fail("cannot open input file");
    fseek(file, 0, SEEK_END);
    int size = ftell(file);
    fseek(file, 0, SEEK_SET);

    struct Buffer buffer = { allocate(size + 1), size };
    if (size && fread(buffer.data, size, 1, file) != 1) fail("cannot read input file");
    fclose(file);
    return buffer;
}

static void write_file(const char *path, const struct Buffer *buffer) {
    FILE *file = fopen(path, "wb");
    if (!file) fail("cannot create output file");
    if (fwrite(buffer->data, buffer->size, 1, file) != 1 || fclose(file)) fail("cannot write output file");
}

int main(int argc, char *argv[]) {
    if (argc < 3) {
        printf("Usage: %s [SRC_PATH] [DST_PATH]\n", argv[0]);
        return 1;
    }

    struct Buffer src = read_file(argv[1]);
    struct Buffer packed = compress(&src);
    write_file(argv[2], &packed);
    free(packed.data);
    free(src.data);
    return 0;
}
