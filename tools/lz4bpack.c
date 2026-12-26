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
#define NICE_LENGTH 128

// Match finder gives up after this many positions with the same prefix. Without the limit packing is 20% slower
// and data is only 0.01% smaller
#define MAX_DEPTH 256

// Cheapest paths that are kept for each state of the parser, all with different offsets for the repeat matches.
// Path that is not the cheapest one yet can win later if its offsets are used again. 1 makes data 0.9% larger and
// loads 0.4% slower, 8 is only 0.1% better in both. Memory usage and time to pack grow with it
#define PATH_COUNT 4

#define OFFSET_SHIFT_COUNT 4
// Offset shifts are compared with a quick parse first, only the ones within 1/QUICK_MARGIN of the best get the full one
#define QUICK_MARGIN 200

// Price is in 1/16 of a bit. Time to unpack is a part of the price too: CYCLE_PRICE is how much data is worth
// spending to save 1 CPU cycle, 0 gives the smallest output.
// Measured on console with all segments of the vanilla game: going from 2 to 3 makes data 0.7% larger and loads
// 0.8% faster, from 3 to 4 is 1.0% larger and only 0.3% faster (2 ms for the whole game), which is not worth it.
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
#define CYCLES_CACHE_MISS 75        // each 16 byte line that is not in data cache, measured (see below)
#define CYCLES_VARINT 7
// Cache miss cannot be counted from the code, it is picked by load times on console. For the vanilla game going from
// 57 to 75 makes data 0.3% larger and loads 0.4% faster. It is multiplied by CYCLE_PRICE, so measure both together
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

enum Reach {
    REACH_NEAR,
    REACH_CACHED,
    REACH_FAR,
    REACH_COUNT,
};

// Positions with the same hash of the first 'bytes' bytes, from the last to the first
struct Chain {
    int bytes;
    int enough; // longer matches are found by the previous chain, so search can be stopped after this length
    int *heads;
    int *prevs;
};

static uint32_t hash_bytes(const uint8_t *data, int bytes, int alignment) {
    // Aligned matches always have the same low bits of the position
    uint64_t hash = alignment + 1;
    for (int i = 0; i < bytes; i += 8) {
        uint64_t value = 0;
        memcpy(&value, data + i, bytes - i < 8 ? bytes - i : 8);
        hash = (hash ^ value) * 0x9E3779B97F4A7C15ull;
        hash ^= hash >> 32;
    }
    return hash * 0x9E3779B97F4A7C15ull >> (64 - HASH_BITS);
}

static int match_length(const uint8_t *a, const uint8_t *b, int limit) {
    int length = 0;
    while (length + 8 <= limit && !memcmp(a + length, b + length, 8)) length += 8;
    while (length < limit && a[length] == b[length]) length++;
    return length;
}

// Finds the longest and then the closest match for each position with offsets that are multiples of 'align'.
// Chains go from the longest to the shortest prefix. Only reaches without a match look at the next chain,
// which is much longer
static struct Matches find_matches(const struct Buffer *src, int offsetShift) {
    const uint8_t *data = src->data;
    int size = src->size;
    int align = 1 << offsetShift;
    int farReach = FAR_REACH << offsetShift;
    // Sorted, every reach includes all matches of the previous one
    const int reaches[REACH_COUNT] = {
        [REACH_NEAR] = NEAR_REACH << offsetShift,
        [REACH_CACHED] = farReach < CACHED_REACH ? farReach : CACHED_REACH,
        [REACH_FAR] = farReach,
    };

    struct Match *matches[REACH_COUNT];
    for (int i = 0; i < REACH_COUNT; i++) matches[i] = allocate((size + 1) * sizeof(**matches));

    struct Chain chains[] = {
        { .bytes = 32, .enough = NICE_LENGTH + 1 },
        { .bytes = 8, .enough = 31 },
        { .bytes = 4, .enough = 7 },
        { .bytes = 3, .enough = 3 },
    };
    const int chainCount = sizeof(chains) / sizeof(*chains);
    for (int i = 0; i < chainCount; i++) {
        chains[i].heads = allocate((1 << HASH_BITS) * sizeof(int));
        chains[i].prevs = allocate((size + 1) * sizeof(int));
        memset(chains[i].heads, -1, (1 << HASH_BITS) * sizeof(int));
    }
    // Last position + 1 for each pair of bytes and alignment, only near matches can be that short
    int *pairs = allocate((0x10000 << offsetShift) * sizeof(*pairs));

    struct Match best[REACH_COUNT] = { { 0, 0 } };
    for (int i = 0; i + 2 <= size; i++) {
        int limit = size - i;
        int alignment = i & (align - 1);

        // Continue long matches from the previous position, otherwise search takes forever on repeating data
        enum Reach pending[REACH_COUNT];
        int pendingCount = 0;
        for (int reach = 0; reach < REACH_COUNT; reach++) {
            if (best[reach].length > NICE_LENGTH) {
                best[reach].length--;
            } else {
                best[reach].length = 0;
                pending[pendingCount++] = reach;
            }
        }

        for (int c = 0; c < chainCount; c++) {
            struct Chain *chain = &chains[c];
            if (limit < chain->bytes) continue;

            uint32_t hash = hash_bytes(data + i, chain->bytes, alignment);
            int pos = chain->heads[hash];
            chain->prevs[i] = pos;
            chain->heads[hash] = i;

            struct Match found = { 0, 0 };
            int missing = 0;
            int next = 0;
            int depth = MAX_DEPTH;
            for (; next < pendingCount; pos = chain->prevs[pos]) {
                // Everything in this reach is checked, or it is taking too long
                while (next < pendingCount && (pos < 0 || depth <= 0 || i - pos > reaches[pending[next]])) {
                    if (found.length) {
                        best[pending[next]] = found;
                    } else {
                        pending[missing++] = pending[next];
                    }
                    next++;
                }
                if (next == pendingCount) break;
                depth--;

                if ((i - pos) & (align - 1)) continue;
                if (data[pos + found.length] != data[i + found.length]) continue;
                int length = match_length(data + pos, data + i, limit);
                if (length < chain->bytes || length <= found.length) continue;
                found = (struct Match) { length, i - pos };
                if (length >= chain->enough || length == limit) {
                    while (next < pendingCount) best[pending[next++]] = found;
                    break;
                }
            }
            pendingCount = missing;
        }

        int *pair = &pairs[((data[i] << 8 | data[i + 1]) << offsetShift) | alignment];
        if (!best[REACH_NEAR].length && *pair && i - (*pair - 1) <= reaches[REACH_NEAR]) {
            best[REACH_NEAR] = (struct Match) { 2, i - (*pair - 1) };
        }
        *pair = i + 1;

        for (int reach = 0; reach < REACH_COUNT; reach++) {
            if (best[reach].length) matches[reach][i] = best[reach];
        }
    }

    for (int i = 0; i < chainCount; i++) {
        free(chains[i].heads);
        free(chains[i].prevs);
    }
    free(pairs);
    return (struct Matches) { matches[REACH_NEAR], matches[REACH_CACHED], matches[REACH_FAR] };
}

static void free_matches(struct Matches *matches) {
    free(matches->near);
    free(matches->cached);
    free(matches->far);
}

// MARK: Optimal parser

static int literals_price(int length) {
    int price = PRICE_BITS(8 * length);
    if (length >= LITERALS_EX_MIN) {
        price += PRICE_BITS(8 * varint_size(length - LITERALS_EX_MIN));
        price += PRICE_CYCLES(CYCLES_LONG_LITERALS + CYCLES_LITERALS_COPY * length / 8);
    }
    return price;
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
    uint8_t fromPath;
    uint8_t match;     // enum MatchKind
    uint8_t fromState; // enum State
};

// Paths are sorted by price, unused ones are at the end with PRICE_MAX
struct Position {
    struct Node paths[STATE_COUNT][PATH_COUNT];
};

static inline void insert_path(struct Node *paths, int pathCount, const struct Node *node) {
    if (node->price >= paths[pathCount - 1].price) return;

    // Replace the path with the same offsets, otherwise the most expensive one
    int i = 0;
    while (i < pathCount - 1 && (paths[i].offset != node->offset || paths[i].prevOffset != node->prevOffset)) i++;
    if (node->price >= paths[i].price) return;

    for (; i > 0 && paths[i - 1].price > node->price; i--) paths[i] = paths[i - 1];
    paths[i] = *node;
}

// Adds literals from position 'from' to the paths
static inline void relax_literals(struct Node *to, int pathCount, const struct Node *paths, int from, int price) {
    for (int i = 0; i < pathCount && paths[i].price < PRICE_MAX; i++) {
        // Paths are sorted by price, the rest of them is not going to be inserted either
        if (paths[i].price + price >= to[pathCount - 1].price) break;
        struct Node next = paths[i];
        next.price += price;
        next.from = from;
        next.fromPath = i;
        insert_path(to, pathCount, &next);
    }
}

// Lengths up to 'covered' are skipped, there is a match that is better for them
static inline void relax_matches(struct Position *positions, int pathCount, int pos, enum State state, int path,
                                 enum MatchKind match, int offset, int covered, int maxLength) {
    const struct Node *from = &positions[pos].paths[state][path];
    const struct MatchType *type = &matchTypes[state][match];
    int minLength = covered < type->min ? type->min : covered + 1;
    if (maxLength < minLength) return;

    // Last offset only stays the same for repeat with literals
    bool keepOffsets = match == MATCH_REPEAT && state == STATE_LITERALS;
    struct Node next = {
        .from = pos,
        .fromPath = path,
        .offset = offset,
        .prevOffset = keepOffsets ? from->prevOffset : from->offset,
        .match = match,
        .fromState = state,
    };

    int base = from->price + PRICE_BITS(8 + 8 * offsetSizes[match]);
    int length = maxLength > NICE_LENGTH ? maxLength : minLength;
    for (; length <= maxLength; length++) {
        int rest = length - type->min - type->limit;
        next.price = base + PRICE_CYCLES(match_cycles(type, offset, length));
        if (rest >= 0) next.price += PRICE_BITS(8 * varint_size(rest)) + PRICE_CYCLES(CYCLES_VARINT);
        insert_path(positions[pos + length].paths[STATE_ANY], pathCount, &next);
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

// Closer matches are never worse for the same length unless they are copied by byte
static int covered_length(const struct Match *closer) {
    return closer->offset >= 8 ? closer->length : 0;
}

static inline struct Position *parse_paths(const struct Buffer *src, const struct Matches *matches, int pathCount) {
    int size = src->size;
    struct Position *positions = allocate((size + 1) * sizeof(*positions));
    for (int i = 0; i <= size; i++) {
        for (int path = 0; path < PATH_COUNT; path++) {
            positions[i].paths[STATE_ANY][path].price = PRICE_MAX;
            positions[i].paths[STATE_LITERALS][path].price = PRICE_MAX;
        }
    }
    positions[0].paths[STATE_ANY][0].price = 0;

    // Cheapest paths to the current position that end with the literals with varint. Price of these is almost linear,
    // so a path that is cheaper now stays cheaper later and there is no need to check all of the lengths
    struct Node longPaths[PATH_COUNT];
    for (int path = 0; path < PATH_COUNT; path++) longPaths[path].price = PRICE_MAX;

    for (int i = 0; i <= size; i++) {
        struct Node *literalPaths = positions[i].paths[STATE_LITERALS];
        if (i >= LITERALS_EX_MIN) {
            for (int path = 0; path < pathCount && longPaths[path].price < PRICE_MAX; path++) {
                struct Node node = longPaths[path];
                int length = i - node.from;
                node.price += literals_price(length) - literals_price(length - 1);
                int to = path;
                for (; to > 0 && longPaths[to - 1].price > node.price; to--) longPaths[to] = longPaths[to - 1];
                longPaths[to] = node;
            }
            int start = i - LITERALS_EX_MIN;
            relax_literals(longPaths, pathCount, positions[start].paths[STATE_ANY], start, literals_price(LITERALS_EX_MIN));
            for (int path = 0; path < pathCount && longPaths[path].price < PRICE_MAX; path++) {
                insert_path(literalPaths, pathCount, &longPaths[path]);
            }
        }
        for (int length = 1; length < LITERALS_EX_MIN && length <= i; length++) {
            relax_literals(literalPaths, pathCount, positions[i - length].paths[STATE_ANY], i - length, literals_price(length));
        }

        for (int state = 0; state < STATE_COUNT; state++) {
            for (int path = 0; path < pathCount; path++) {
                const struct Node *node = &positions[i].paths[state][path];
                if (node->price >= PRICE_MAX) break;

                const struct Match *near = &matches->near[i];
                const struct Match *cached = &matches->cached[i];
                const struct Match *far = &matches->far[i];
                int repeat = state == STATE_LITERALS ? node->offset : node->prevOffset;
                relax_matches(positions, pathCount, i, state, path, MATCH_NEAR, near->offset, 0, near->length);
                relax_matches(positions, pathCount, i, state, path, MATCH_FAR, cached->offset, covered_length(near), cached->length);
                relax_matches(positions, pathCount, i, state, path, MATCH_FAR, far->offset, covered_length(cached), far->length);
                relax_matches(positions, pathCount, i, state, path, MATCH_REPEAT, repeat, 0, repeat_length(src, i, repeat));
            }
        }
    }

    return positions;
}

// Quick one only keeps the cheapest path. Its price is higher, but it is good enough to compare the offset shifts
static struct Position *parse(const struct Buffer *src, const struct Matches *matches, bool isQuick) {
    return isQuick ? parse_paths(src, matches, 1) : parse_paths(src, matches, PATH_COUNT);
}

static int parsed_price(const struct Position *positions, int size) {
    int anyPrice = positions[size].paths[STATE_ANY][0].price;
    int literalsPrice = positions[size].paths[STATE_LITERALS][0].price;
    return anyPrice < literalsPrice ? anyPrice : literalsPrice;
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

static struct Buffer encode(const struct Buffer *src, int offsetShift, const struct Position *positions) {
    int size = src->size;
    // Every token removes at least as much as it adds except for the literals with varint
    struct Encoder enc = { .out = allocate(HEADER_SIZE + size + size / 8 + 64) };
    memcpy(enc.out, "LZ4B", 4);
    store_u32(enc.out + 4, size);
    enc.out[8] = offsetShift;
    enc.pos = HEADER_SIZE;

    // Matches and their ends, from the end to the start
    const struct Node **steps = allocate((size + 1) * sizeof(*steps));
    int *ends = allocate((size + 1) * sizeof(*ends));
    int count = 0;
    int pos = size;
    int path = 0;
    const struct Node *lastAny = &positions[size].paths[STATE_ANY][0];
    const struct Node *lastLiteral = &positions[size].paths[STATE_LITERALS][0];
    int lastLiterals = 0;
    if (lastAny->price >= lastLiteral->price) {
        pos = lastLiteral->from;
        path = lastLiteral->fromPath;
        lastLiterals = size - pos;
    }
    while (pos > 0) {
        const struct Node *node = &positions[pos].paths[STATE_ANY][path];
        steps[count] = node;
        ends[count++] = pos;
        if (node->fromState == STATE_LITERALS) node = &positions[node->from].paths[STATE_LITERALS][node->fromPath];
        pos = node->from;
        path = node->fromPath;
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
            const struct Node *node = steps[count - 1];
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
    free(steps);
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

static struct Buffer compress(const struct Buffer *src) {
    struct Matches matches[OFFSET_SHIFT_COUNT];
    int quickPrices[OFFSET_SHIFT_COUNT];
    int quickBest = PRICE_MAX;
    for (int shift = 0; shift < OFFSET_SHIFT_COUNT; shift++) {
        matches[shift] = find_matches(src, shift);
        struct Position *positions = parse(src, &matches[shift], true);
        quickPrices[shift] = parsed_price(positions, src->size);
        if (quickPrices[shift] < quickBest) quickBest = quickPrices[shift];
        free(positions);
    }

    struct Buffer best = { NULL, 0 };
    int bestPrice = PRICE_MAX;
    for (int shift = 0; shift < OFFSET_SHIFT_COUNT; shift++) {
        if (quickPrices[shift] <= quickBest + quickBest / QUICK_MARGIN) {
            struct Position *positions = parse(src, &matches[shift], false);
            int price = parsed_price(positions, src->size);
            if (price < bestPrice) {
                free(best.data);
                best = encode(src, shift, positions);
                bestPrice = price;
            }
            free(positions);
        }
        free_matches(&matches[shift]);
    }

    verify(src, &best);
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
