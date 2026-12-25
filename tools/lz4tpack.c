// Written by aglab2

/**
 * LZ4T block format, all values are big endian
 *
 * Header, 16 bytes:
 *   u8  magic[4]     "LZT2"
 *   u32 size         decompressed size
 *   u8  offsetShift  all match offsets are multiples of '1 << offsetShift'
 *   u8  farMatchMin  shortest far match minus 1
 *   u8  unused[2]
 *   u32 nibbles      first 8 tokens
 *
 * Tokens are nibbles, 8 of them are packed in u32 starting from the highest. The next pack is placed in the stream
 * at the point where decompressor runs out of tokens, pack of 0 is the end of the stream.
 *   1xxx - literals. xxx is the length, if it is 0 then 'length - 22' follows as varint. Then goes the data.
 *          After 1-6 or 22+ literals the next token is always a match and uses all 4 bits for the length.
 *   0xxx - match. Offset follows and then the rest of the length as varint if xxx is 7 (15 if all 4 bits are used).
 *          Length is 'matchMin + xxx', where matchMin is 1 for near matches and farMatchMin for far. xxx is never 0.
 * Offset:
 *   0xxxxxxx          - near, (x + 1) << offsetShift
 *   1xxxxxxx xxxxxxxx - far,  (x + 1) << offsetShift
 * Varint is 7 bits per byte starting from the lowest, highest bit is set if there are more bytes.
 */

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HEADER_SIZE 16
#define LITERALS_MAX 7
#define LITERALS_EX_MIN 22
#define MATCH_LIMIT 7
#define MATCH_LIMIT_EX 15
#define NEAR_MATCH_MIN 1
#define NEAR_REACH 0x80
#define FAR_REACH 0x8000

// Matches longer than this are always taken in full
#define NICE_LENGTH 512

#define HASH_BITS 16

// Price is in 1/16 of a bit. Every token takes time to unpack, so it is only worth it if it saves enough data.
// Value is picked with LZ4T_BENCH on console: going from 1 to 75 makes data 4% larger but unpacks 10% faster,
// 75-100 have the same speed.
#define PRICE_BITS(bits) ((bits) * 16)
#define PRICE_TOKEN 75
#define PRICE_MAX (INT_MAX / 2)

struct Buffer {
    uint8_t *data;
    int size;
};

struct Match {
    int length;
    int offset;
};

struct Params {
    int offsetShift;
    int farMatchMin;
};

enum State {
    STATE_ANY,   // next token is either literals or a match
    STATE_MATCH, // next token is a match with an extended limit
    STATE_COUNT,
};

// The cheapest way to get to the position. If offset is 0, it was reached with literals
struct Node {
    int price;
    int from;
    int offset;
    enum State fromState;
};

static void fail(const char *message) {
    fprintf(stderr, "lz4tpack: %s\n", message);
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

// MARK: Optimal parser

static void relax(struct Node *node, int price, int from, enum State fromState, int offset) {
    if (price < node->price) {
        node->price = price;
        node->from = from;
        node->fromState = fromState;
        node->offset = offset;
    }
}

static void relax_matches(struct Node (*nodes)[STATE_COUNT], int pos, const struct Match *match, int offsetBits, int matchMin) {
    if (match->length <= matchMin) return;

    for (int state = 0; state < STATE_COUNT; state++) {
        int base = nodes[pos][state].price;
        if (base >= PRICE_MAX) continue;

        base += PRICE_TOKEN + PRICE_BITS(4 + offsetBits);
        int limit = state == STATE_MATCH ? MATCH_LIMIT_EX : MATCH_LIMIT;
        int length = match->length > NICE_LENGTH ? match->length : matchMin + 1;
        for (; length <= match->length; length++) {
            int rest = length - matchMin - limit;
            int price = base + (rest >= 0 ? PRICE_BITS(8 * varint_size(rest)) : 0);
            relax(&nodes[pos + length][STATE_ANY], price, pos, state, match->offset);
        }
    }
}

static struct Node (*parse(const struct Buffer *src, const struct Match *nears, const struct Match *fars,
                           const struct Params *params))[STATE_COUNT] {
    int size = src->size;
    struct Node (*nodes)[STATE_COUNT] = allocate((size + 1) * sizeof(*nodes));
    for (int i = 0; i <= size; i++) {
        nodes[i][STATE_ANY].price = PRICE_MAX;
        nodes[i][STATE_MATCH].price = PRICE_MAX;
    }
    nodes[0][STATE_ANY].price = 0;

    // Literals with a single byte varint are all checked, for the longer ones only track the best start
    const int longLiterals = LITERALS_EX_MIN + 0x80;
    int longStart = -1;
    int longPrice = PRICE_MAX;

    for (int i = 0; i <= size; i++) {
        if (longStart >= 0) {
            longPrice += PRICE_BITS(8);
            int length = i - longStart - LITERALS_EX_MIN;
            if (varint_size(length) != varint_size(length - 1)) longPrice += PRICE_BITS(8);
        }
        if (i >= longLiterals) {
            int start = i - longLiterals;
            int base = nodes[start][STATE_ANY].price;
            int price = base + PRICE_TOKEN + PRICE_BITS(4 + 16 + 8 * longLiterals);
            if (base < PRICE_MAX && price < longPrice) {
                longStart = start;
                longPrice = price;
            }
        }
        if (longStart >= 0) relax(&nodes[i][STATE_MATCH], longPrice, longStart, STATE_ANY, 0);

        int base = nodes[i][STATE_ANY].price;
        if (base < PRICE_MAX) {
            base += PRICE_TOKEN + PRICE_BITS(4);
            for (int length = 1; length <= LITERALS_MAX && i + length <= size; length++) {
                enum State state = length == LITERALS_MAX ? STATE_ANY : STATE_MATCH;
                relax(&nodes[i + length][state], base + PRICE_BITS(8 * length), i, STATE_ANY, 0);
            }
            for (int length = LITERALS_EX_MIN; length < longLiterals && i + length <= size; length++) {
                relax(&nodes[i + length][STATE_MATCH], base + PRICE_BITS(8 * length + 8), i, STATE_ANY, 0);
            }
        }

        relax_matches(nodes, i, &nears[i], 8, NEAR_MATCH_MIN);
        relax_matches(nodes, i, &fars[i], 16, params->farMatchMin);
    }

    return nodes;
}

// MARK: Encoder

struct Encoder {
    uint8_t *out;
    int pos;
    int nibblesPos;
    int nibblesLeft;
    uint32_t nibbles;
};

static void store_u32(uint8_t *out, uint32_t value) {
    out[0] = value >> 24;
    out[1] = value >> 16;
    out[2] = value >> 8;
    out[3] = value;
}

static void push_nibble(struct Encoder *enc, uint32_t nibble) {
    if (enc->nibblesLeft == 0) {
        store_u32(enc->out + enc->nibblesPos, enc->nibbles);
        enc->nibblesPos = enc->pos;
        enc->pos += 4;
        enc->nibbles = 0;
        enc->nibblesLeft = 8;
    }
    enc->nibblesLeft--;
    enc->nibbles |= nibble << (enc->nibblesLeft * 4);
}

static void push_varint(struct Encoder *enc, int value) {
    while (value > 0x7F) {
        enc->out[enc->pos++] = 0x80 | (value & 0x7F);
        value >>= 7;
    }
    enc->out[enc->pos++] = value;
}

static void push_literals(struct Encoder *enc, const uint8_t *data, int length) {
    if (length <= LITERALS_MAX) {
        push_nibble(enc, 8 | length);
    } else {
        push_nibble(enc, 8);
        push_varint(enc, length - LITERALS_EX_MIN);
    }
    memcpy(enc->out + enc->pos, data, length);
    enc->pos += length;
}

static void push_match(struct Encoder *enc, const struct Params *params, enum State state, int offset, int length,
                       bool isNear) {
    int limit = state == STATE_MATCH ? MATCH_LIMIT_EX : MATCH_LIMIT;
    int code = length - (isNear ? NEAR_MATCH_MIN : params->farMatchMin);
    int offsetCode = (offset >> params->offsetShift) - 1;

    push_nibble(enc, code < limit ? code : limit);
    if (isNear) {
        enc->out[enc->pos++] = offsetCode;
    } else {
        enc->out[enc->pos++] = 0x80 | (offsetCode >> 8);
        enc->out[enc->pos++] = offsetCode;
    }
    if (code >= limit) push_varint(enc, code - limit);
}

static struct Buffer encode(const struct Buffer *src, const struct Params *params, struct Node (*nodes)[STATE_COUNT]) {
    int size = src->size;
    // The worst case is 7 literals per token
    struct Encoder enc = { .out = allocate(HEADER_SIZE + size + size / 8 + 64) };
    memcpy(enc.out, "LZT2", 4);
    store_u32(enc.out + 4, size);
    enc.out[8] = params->offsetShift;
    enc.out[9] = params->farMatchMin;
    enc.pos = HEADER_SIZE;
    enc.nibblesPos = 12;
    enc.nibblesLeft = 8;

    // Nodes are linked from the end to the start, collect them first
    struct Node *path = allocate((size + 1) * sizeof(*path));
    int count = 0;
    int pos = size;
    enum State state = nodes[size][STATE_ANY].price <= nodes[size][STATE_MATCH].price ? STATE_ANY : STATE_MATCH;
    while (pos > 0) {
        const struct Node *node = &nodes[pos][state];
        path[count++] = *node;
        pos = node->from;
        state = node->fromState;
    }

    while (count-- > 0) {
        const struct Node *node = &path[count];
        int end = count ? path[count - 1].from : size;
        int length = end - node->from;
        if (node->offset) {
            // Near is always cheaper: offset is 1 byte shorter and NEAR_MATCH_MIN <= farMatchMin only costs
            // more for the lengths where varint appears, in the worst case it is the same size
            bool isNear = node->offset <= (NEAR_REACH << params->offsetShift);
            push_match(&enc, params, node->fromState, node->offset, length, isNear);
        } else {
            push_literals(&enc, src->data + node->from, length);
        }
    }
    free(path);

    store_u32(enc.out + enc.nibblesPos, enc.nibbles);
    store_u32(enc.out + enc.pos, 0);
    enc.pos += 4;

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
    int farMatchMin = read_bytes(&in, 1);
    read_bytes(&in, 2);
    uint32_t nibbles = read_bytes(&in, 4);
    if (size != src->size) fail("verifier: wrong size in the header");

    uint8_t *out = allocate(size + 1);
    int pos = 0;
    bool afterLiterals = false;
    while (true) {
        if (!nibbles) nibbles = read_bytes(&in, 4);
        if (!nibbles) break;
        int code = nibbles >> 28;
        nibbles <<= 4;

        if (!afterLiterals && (code & 8)) {
            int length = code & 7;
            if (!length) length = read_varint(&in) + LITERALS_EX_MIN;
            if (pos + length > size) fail("verifier: too many literals");
            for (int i = 0; i < length; i++) out[pos++] = read_bytes(&in, 1);
            afterLiterals = length != LITERALS_MAX;
            continue;
        }

        if (!code) fail("verifier: invalid match token");
        int limit = afterLiterals ? MATCH_LIMIT_EX : MATCH_LIMIT;
        int offset = read_bytes(&in, 1);
        int length = code + NEAR_MATCH_MIN;
        if (offset & 0x80) {
            offset = ((offset & 0x7F) << 8) | read_bytes(&in, 1);
            length = code + farMatchMin;
        }
        offset = (offset + 1) << offsetShift;
        if (code == limit) length += read_varint(&in);
        if (offset > pos) fail("verifier: match before the start");
        if (pos + length > size) fail("verifier: match is too long");
        for (int i = 0; i < length; i++, pos++) out[pos] = out[pos - offset];
        afterLiterals = false;
    }

    if (pos != size || in.pos != in.size) fail("verifier: wrong decompressed size");
    if (memcmp(out, src->data, size)) fail("verifier: wrong decompressed data");
    free(out);
}

// MARK: Tool

static struct Buffer compress(const struct Buffer *src) {
    struct Buffer best = { NULL, INT_MAX };

    for (int offsetShift = 0; offsetShift <= 3; offsetShift++) {
        int align = 1 << offsetShift;
        struct Match *nears = find_matches(src, NEAR_REACH << offsetShift, align, NEAR_MATCH_MIN + 1);
        struct Match *fars = find_matches(src, FAR_REACH << offsetShift, align, 3);

        for (int farMatchMin = 2; farMatchMin <= 3; farMatchMin++) {
            struct Params params = { offsetShift, farMatchMin };
            struct Node (*nodes)[STATE_COUNT] = parse(src, nears, fars, &params);
            struct Buffer packed = encode(src, &params, nodes);
            free(nodes);

            verify(src, &packed);
            if (packed.size < best.size) {
                free(best.data);
                best = packed;
            } else {
                free(packed.data);
            }
        }

        free(nears);
        free(fars);
    }

    return best;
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
