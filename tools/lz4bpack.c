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
 *   varint   - 'literals length - 8', only if LLL is 0
 *   literals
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
#ifdef __GLIBC__
#include <malloc.h>
#endif

#define HEADER_SIZE 16
#define LITERALS_EX_MIN 8
#define NEAR_REACH 0xFF
#define FAR_REACH 0xFFFF

#define HASH_BITS 16
// Hashes are read by 8 bytes even if there are less of them
#define READ_PADDING 8

// Data unpacked recently is still in 8KB data cache
#define CACHED_REACH (0x2000 - 0x40)

// Matches longer than this are always taken in full
#define NICE_LENGTH 128

// Match finder gives up after this many positions with the same prefix. 256 makes data 0.06% smaller,
// but packing is 10% slower
#define MAX_DEPTH 32
_Static_assert(MAX_DEPTH <= UINT8_MAX, "depth is stored in a byte");
// Positions that are going to be searched later are loaded in cache this early
#define PREFETCH_DISTANCE 16

// Cheapest paths that are kept for each state of the parser, all with different offsets for the repeat matches.
// Path that is not the cheapest one yet can win later if its offsets are used again. Only the cheapest one starts
// matches with new offsets, others are only continued with literals and repeat matches. 4 makes data 0.1% smaller,
// loads take the same time on console and packing is 15% slower. Memory usage grows with it too
#define PATH_COUNT 3

#define OFFSET_SHIFT_COUNT 4
// Offset shift is picked by a quick parse of the last SAMPLE_SIZE bytes from each SAMPLE_PERIOD, then only the best one
// gets the full parse. Comparing the whole files took most of the time and makes data only 0.05% smaller. Many small
// samples are better than a few large ones
#define SAMPLE_SIZE 0x100
#define SAMPLE_PERIOD 0x1000
// Smaller files are parsed whole, there are not enough samples to pick the right shift
#define SAMPLE_MIN_SIZE 0x10000
#define SAMPLE_DEPTH 8

// Price is in 1/16 of a bit. Time to unpack is a part of the price too: CYCLE_PRICE is how much data is worth
// spending to save 1 CPU cycle, 0 gives the smallest output.
// Measured on console with all segments of the vanilla game: going from 2 to 3 makes data 0.7% larger and loads
// 0.8% faster, from 3 to 4 is 1.0% larger and only 0.3% faster (2 ms for the whole game), which is not worth it.
// Cycles are counted from the code in lz4b_fast.s and have to be updated with it, see 'match_cycles'
#define PRICE_BITS(bits) ((bits) * 16)
#define CYCLE_PRICE 3
#define PRICE_CYCLES(cycles) ((cycles) * CYCLE_PRICE)
#define CYCLES_LONG_LITERALS 17     // literals with varint...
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

// Paths that are more expensive than the cheapest one by this much are dropped, they almost never win later. Has to be
// below the price of a literal: going from 130 to 120 makes the parser 15% faster and data only 0.01% larger.
// Without this limit data is 0.06% smaller, but the parser is almost 2 times slower
#define PRICE_SLACK 120
// Matches without literals fit longer lengths in the token and are faster to unpack, this is how much it can save
#define PRICE_NO_LITERALS 170

struct Buffer {
    uint8_t *data;
    int size;
};

struct Match {
    int length;
    int offset;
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

// Memory is not initialized
static void *allocate_raw(size_t size) {
    void *ptr = malloc(size);
    if (!ptr) fail("out of memory");
    return ptr;
}

static inline int min_int(int a, int b) {
    return a < b ? a : b;
}

static inline int max_int(int a, int b) {
    return a > b ? a : b;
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

// Longest matches for each position. Closer ones can be shorter, but they are smaller or faster to unpack
struct Matches {
    struct Match reaches[REACH_COUNT];
};

struct Entry {
    int pos;
    uint32_t tail; // last 4 bytes of the prefix, most of the wrong positions are skipped without looking at the data
};

// Positions with the same hash of the first 'bytes' bytes are next to each other in 'entries' from the first to the
// last, so search goes over the memory in order. Linked lists have a cache miss for each position
struct Chain {
    int enough; // longer matches are found by the previous chain, so search can be stopped after this length
    struct Entry *entries;
    int *indices; // index of the entry for each position
    uint8_t *depths; // how many entries to look at for each position
};

static uint32_t hash_bytes(const uint8_t *data, int bytes, int alignment) {
    // Aligned matches always have the same low bits of the position
    uint64_t value;
    memcpy(&value, data, 8);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    value <<= 64 - 8 * bytes;
    value >>= 64 - 8 * bytes;
#else
    value >>= 64 - 8 * bytes;
#endif
    uint64_t hash = ((alignment + 1) ^ value) * 0x9E3779B97F4A7C15ull;
    hash ^= hash >> 32;
    return hash * 0x9E3779B97F4A7C15ull >> (64 - HASH_BITS);
}

// Checks that both have the same 'bytes' bytes before the 'end'
static inline bool same_tail(const uint8_t *a, const uint8_t *b, int end, int bytes) {
    return !memcmp(a + end - bytes, b + end - bytes, bytes);
}

static int match_length(const uint8_t *a, const uint8_t *b, int limit) {
    int length = 0;
    while (length + 8 <= limit) {
        uint64_t valueA, valueB;
        memcpy(&valueA, a + length, 8);
        memcpy(&valueB, b + length, 8);
        if (valueA != valueB) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            return length + __builtin_ctzll(valueA ^ valueB) / 8;
#else
            break;
#endif
        }
        length += 8;
    }
    while (length < limit && a[length] == b[length]) length++;
    return length;
}

struct Range {
    int start;
    int end;
};

// First sample that starts at 'pos' or later. It is empty if there are no more of them
static struct Range next_sample(int pos, int size) {
    if (size < SAMPLE_MIN_SIZE) return (struct Range) { pos, size };
    int end = (pos / SAMPLE_PERIOD + 1) * SAMPLE_PERIOD;
    return (struct Range) { min_int(end - SAMPLE_SIZE, size), min_int(end, size) };
}

static inline uint32_t load_u32(const uint8_t *data) {
    uint32_t value;
    memcpy(&value, data, sizeof(value));
    return value;
}

static inline uint32_t prefix_tail(const uint8_t *data, int bytes) {
    return load_u32(data + bytes - 4);
}

static inline struct Chain create_chain(const struct Buffer *src, int bytes, int enough, int align) {
    const uint8_t *data = src->data;
    int count = max_int(src->size - bytes + 1, 0);
    struct Chain chain = {
        .enough = enough,
        .entries = allocate_raw((count + 1) * sizeof(*chain.entries)),
        .indices = allocate_raw((count + 1) * sizeof(*chain.indices)),
        .depths = allocate_raw((count + 1) * sizeof(*chain.depths)),
    };
    uint16_t *hashes = allocate_raw((count + 1) * sizeof(*hashes));
    int *ends = allocate((1 << HASH_BITS) * sizeof(*ends));
    uint8_t *depths = allocate((1 << HASH_BITS) * sizeof(*depths));

    for (int i = 0; i < count; i++) {
        hashes[i] = hash_bytes(data + i, bytes, i & (align - 1));
        ends[hashes[i]]++;
    }
    int total = 0;
    for (int i = 0; i < 1 << HASH_BITS; i++) {
        int bucketSize = ends[i];
        ends[i] = total;
        total += bucketSize;
    }
    for (int i = 0; i < count; i++) {
        int index = ends[hashes[i]]++;
        int depth = depths[hashes[i]];
        chain.entries[index] = (struct Entry) { i, prefix_tail(data + i, bytes) };
        chain.indices[i] = index;
        chain.depths[i] = depth;
        depths[hashes[i]] = depth + (depth < MAX_DEPTH);
    }

    free(hashes);
    free(ends);
    free(depths);
    return chain;
}

static void free_chain(struct Chain *chain) {
    free(chain->entries);
    free(chain->indices);
    free(chain->depths);
}

struct Search {
    const uint8_t *data;
    int limits[REACH_COUNT];  // largest offsets, sorted: every reach includes all matches of the previous one
    int align;
    int size;
};

// Fills 'best' for reaches that are pending, returns how many of them still have no match
static inline int search_chain(const struct Search *search, const struct Chain *chain, int bytes, int i,
                               struct Match *best, const struct Match *last, enum Reach *pending, int pendingCount) {
    const uint8_t *data = search->data;
    const struct Entry *entries = chain->entries;
    int limit = search->size - i;
    int index = chain->indices[i] - 1;
    int start = index + 1 - chain->depths[i];
    uint32_t prefixTail = prefix_tail(data + i, bytes);
    struct Match found = { 0, 0 };
    int missing = 0;

    for (int next = 0; next < pendingCount; next++) {
        enum Reach reach = pending[next];
        int minPos = i - search->limits[reach];
        int need = max_int(found.length + 1, bytes);
        // Last match without the first byte is here too if it is not too deep, so shorter ones are not interesting
        int known = min_int(last[reach].length - 1, chain->enough);
        if (known > need && chain->indices[i - last[reach].offset] >= start) need = known;

        for (; index >= start && entries[index].pos >= minPos; index--) {
            if (entries[index].tail != prefixTail) continue;
            int pos = entries[index].pos;
            if (need > bytes && !same_tail(data + pos, data + i, need, 4)) continue;
            if ((i - pos) & (search->align - 1)) continue;
            int length = match_length(data + pos, data + i, limit);
            if (length < need) continue;
            found = (struct Match) { length, i - pos };
            if (length >= chain->enough || length == limit) {
                while (next < pendingCount) best[pending[next++]] = found;
                return missing;
            }
            need = length + 1;
        }

        if (found.length) {
            best[reach] = found;
        } else {
            pending[missing++] = reach;
        }
    }
    return missing;
}

static struct Search create_search(const struct Buffer *src, int offsetShift) {
    int farReach = FAR_REACH << offsetShift;
    return (struct Search) {
        .data = src->data,
        .limits = {
            [REACH_NEAR] = NEAR_REACH << offsetShift,
            [REACH_CACHED] = min_int(farReach, CACHED_REACH),
            [REACH_FAR] = farReach,
        },
        .align = 1 << offsetShift,
        .size = src->size,
    };
}

// Continue long matches from the previous position, otherwise search takes forever on repeating data.
// Returns how many reaches still have to be searched
static inline int continue_matches(struct Match *best, enum Reach *pending) {
    int pendingCount = 0;
    for (int reach = 0; reach < REACH_COUNT; reach++) {
        if (best[reach].length > NICE_LENGTH) {
            best[reach].length--;
        } else {
            best[reach] = (struct Match) { 0, 0 };
            pending[pendingCount++] = reach;
        }
    }
    return pendingCount;
}

// Low 16 bits of the last position for each pair of bytes and alignment, only near matches can be that short
static inline uint16_t *find_pair(uint16_t *pairs, const uint8_t *data, int i, int offsetShift) {
    return &pairs[((data[i] << 8 | data[i + 1]) << offsetShift) | (i & ((1 << offsetShift) - 1))];
}

static inline void match_pair(const struct Search *search, uint16_t *pair, int i, struct Match *best) {
    const uint8_t *data = search->data;
    int offset = (uint16_t) (i - *pair);
    *pair = i;
    if (best[REACH_NEAR].length) return;
    // Position can be too old or not set at all, then there is no match with this offset
    if (!offset || offset > search->limits[REACH_NEAR] || offset > i || offset & (search->align - 1)) return;
    if (data[i - offset] == data[i] && data[i - offset + 1] == data[i + 1]) best[REACH_NEAR] = (struct Match) { 2, offset };
}

static struct Matches *allocate_matches(int size) {
    struct Matches *matches = allocate_raw((size + 2) * sizeof(*matches));
    // There are no matches in the last byte and after the end
    memset(&matches[max_int(size - 1, 0)], 0, 2 * sizeof(*matches));
    return matches;
}

// Linked lists are slower to search, but faster to build. They are used for the samples, where most of the positions are
// only added and not searched, and for the shortest prefix, where the first match is always enough
struct List {
    int *heads;
    int *prevs;
};

static struct List create_list(int size) {
    struct List list = {
        .heads = allocate_raw((1 << HASH_BITS) * sizeof(int)),
        .prevs = allocate_raw((size + 1) * sizeof(int)),
    };
    memset(list.heads, -1, (1 << HASH_BITS) * sizeof(int));
    return list;
}

static void free_list(struct List *list) {
    free(list->heads);
    free(list->prevs);
}

static inline void push_positions(const struct Buffer *src, struct List *list, int bytes, int align, int start, int end) {
    int *heads = list->heads;
    int *prevs = list->prevs;
    end = min_int(end, src->size - bytes + 1);
    for (int i = start; i < end; i++) {
        uint32_t hash = hash_bytes(src->data + i, bytes, i & (align - 1));
        prevs[i] = heads[hash];
        heads[hash] = i;
    }
}

// Same as 'search_chain', position 'i' has to be the last one in the list
static inline int search_list(const struct Search *search, const struct List *list, int bytes, int enough,
                              int depth, int i, struct Match *best, enum Reach *pending, int pendingCount) {
    const uint8_t *data = search->data;
    int limit = search->size - i;
    int pos = list->prevs[i];
    struct Match found = { 0, 0 };
    int missing = 0;

    for (int next = 0; next < pendingCount; next++) {
        enum Reach reach = pending[next];
        int minPos = max_int(i - search->limits[reach], 0);
        for (; pos >= minPos && depth > 0; pos = list->prevs[pos], depth--) {
            if ((i - pos) & (search->align - 1)) continue;
            int length = match_length(data + pos, data + i, limit);
            if (length < bytes || length <= found.length) continue;
            found = (struct Match) { length, i - pos };
            if (length >= enough || length == limit) {
                while (next < pendingCount) best[pending[next++]] = found;
                return missing;
            }
        }

        if (found.length) {
            best[reach] = found;
        } else {
            pending[missing++] = reach;
        }
    }
    return missing;
}

// Finds the longest and then the closest match for each position with offsets that are multiples of
// '1 << offsetShift'. Chains go from the longest to the shortest prefix. Only reaches without a match look at the next
// chain, which has much more positions
static struct Matches *find_matches(const struct Buffer *src, int offsetShift) {
    const uint8_t *data = src->data;
    int size = src->size;
    struct Search search = create_search(src, offsetShift);
    struct Matches *matches = allocate_matches(size);
    struct Chain chain8 = create_chain(src, 8, NICE_LENGTH + 1, search.align);
    struct Chain chain4 = create_chain(src, 4, 7, search.align);
    struct List list3 = create_list(size);
    push_positions(src, &list3, 3, search.align, 0, size);
    uint16_t *pairs = allocate((0x10000 << offsetShift) * sizeof(*pairs));

    struct Match best[REACH_COUNT] = { { 0, 0 } };
    for (int i = 0; i + 2 <= size; i++) {
        int limit = size - i;
        if (limit > 8 + PREFETCH_DISTANCE) {
            __builtin_prefetch(&chain8.entries[chain8.indices[i + PREFETCH_DISTANCE] - 1]);
            __builtin_prefetch(&chain4.entries[chain4.indices[i + PREFETCH_DISTANCE] - 1]);
        }

        struct Match last[REACH_COUNT];
        memcpy(last, best, sizeof(last));
        enum Reach pending[REACH_COUNT];
        int pendingCount = continue_matches(best, pending);

        // Size of the prefix is a constant for each chain, this way comparisons are inlined
        if (pendingCount && limit >= 8) pendingCount = search_chain(&search, &chain8, 8, i, best, last, pending, pendingCount);
        if (pendingCount && limit >= 4) pendingCount = search_chain(&search, &chain4, 4, i, best, last, pending, pendingCount);
        if (pendingCount && limit >= 3) search_list(&search, &list3, 3, 3, MAX_DEPTH, i, best, pending, pendingCount);
        match_pair(&search, find_pair(pairs, data, i, offsetShift), i, best);
        memcpy(matches[i].reaches, best, sizeof(best));
    }

    free_chain(&chain8);
    free_chain(&chain4);
    free_list(&list3);
    free(pairs);
    return matches;
}

// Less precise and only for the positions from the samples, others are left uninitialized
static struct Matches *find_sample_matches(const struct Buffer *src, int offsetShift) {
    const uint8_t *data = src->data;
    int size = src->size;
    struct Search search = create_search(src, offsetShift);
    struct Matches *matches = allocate_matches(size);
    struct List list4 = create_list(size);
    struct List list3 = create_list(size);
    uint16_t *pairs = allocate((0x10000 << offsetShift) * sizeof(*pairs));

    int start = 0;
    while (start < size) {
        struct Range sample = next_sample(start, size);
        // Only remember the positions before the sample
        push_positions(src, &list4, 4, search.align, start, sample.start);
        push_positions(src, &list3, 3, search.align, start, sample.start);
        int pairsEnd = min_int(sample.start, size - 1);
        for (int i = max_int(start, sample.start - search.limits[REACH_NEAR]); i < pairsEnd; i++) {
            *find_pair(pairs, data, i, offsetShift) = i;
        }

        struct Match best[REACH_COUNT] = { { 0, 0 } };
        for (int i = sample.start; i < sample.end && i + 2 <= size; i++) {
            enum Reach pending[REACH_COUNT];
            int pendingCount = continue_matches(best, pending);
            push_positions(src, &list4, 4, search.align, i, i + 1);
            push_positions(src, &list3, 3, search.align, i, i + 1);
            if (pendingCount && i + 4 <= size) pendingCount = search_list(&search, &list4, 4, 7, SAMPLE_DEPTH, i, best, pending, pendingCount);
            if (pendingCount && i + 3 <= size) search_list(&search, &list3, 3, 3, SAMPLE_DEPTH, i, best, pending, pendingCount);
            match_pair(&search, find_pair(pairs, data, i, offsetShift), i, best);
            memcpy(matches[i].reaches, best, sizeof(best));
        }
        start = sample.end;
    }

    free_list(&list4);
    free_list(&list3);
    free(pairs);
    return matches;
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
    [STATE_LITERALS] = { [MATCH_NEAR] = { 0x00, 2, 7, 29 }, [MATCH_REPEAT] = { 0x40, 1, 7, 28 }, [MATCH_FAR] = { 0x80, 3, 7, 36 } },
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

// Prices of all matches up to NICE_LENGTH by the kind of their offset: 1-7 can overlap and have their own price,
// all of the others only depend on the cache
enum {
    OFFSET_CACHED = 8,
    OFFSET_MISSED,
    OFFSET_KINDS,
};
static int matchPrices[STATE_COUNT][MATCH_COUNT][OFFSET_KINDS][NICE_LENGTH + 1 + 8]; // they are read in blocks

static const int offsetSizes[MATCH_COUNT] = { [MATCH_NEAR] = 1, [MATCH_REPEAT] = 0, [MATCH_FAR] = 2 };

static int match_price(enum State state, enum MatchKind match, int offset, int length) {
    const struct MatchType *type = &matchTypes[state][match];
    int rest = length - type->min - type->limit;
    int price = PRICE_BITS(8 + 8 * offsetSizes[match]) + PRICE_CYCLES(match_cycles(type, offset, length));
    if (rest >= 0) price += PRICE_BITS(8 * varint_size(rest)) + PRICE_CYCLES(CYCLES_VARINT);
    return price;
}

static void init_match_prices(void) {
    for (int state = 0; state < STATE_COUNT; state++) {
        for (int match = 0; match < MATCH_COUNT; match++) {
            for (int kind = 1; kind < OFFSET_KINDS; kind++) {
                int offset = kind == OFFSET_MISSED ? CACHED_REACH + 1 : kind == OFFSET_CACHED ? CACHED_REACH : kind;
                for (int length = matchTypes[state][match].min; length <= NICE_LENGTH; length++) {
                    matchPrices[state][match][kind][length] = match_price(state, match, offset, length);
                }
            }
        }
    }
}

typedef int IntVector __attribute__((vector_size(16)));
typedef long long LongVector __attribute__((vector_size(16)));
typedef IntVector NodeBits;

// Nodes are created and moved as one vector, writing separate fields and reading them together is slow
union Node {
    struct {
        int price;
        int from; // start of the match or of the literals
        // Offsets are stored without the low bits that are always 0, same as in the file. This way they fit in 16 bits
        uint32_t offsets; // last offset >> offsetShift, offset before the last one is in the high 16 bits
        uint32_t origin;  // see 'pack_origin'
    };
    NodeBits bits;
};

// Path that is continued by the node, and for matches also their kind and the length of literals before them
#define ORIGIN_PATH_BITS 4
#define ORIGIN_MATCH_BITS 2
// Length has 26 bits, which is more than the largest ROM
static inline uint32_t pack_origin(int path, enum MatchKind match, int literals) {
    return path | match << ORIGIN_PATH_BITS | (uint32_t) literals << (ORIGIN_PATH_BITS + ORIGIN_MATCH_BITS);
}

static inline int origin_literals(uint32_t origin) {
    return origin >> (ORIGIN_PATH_BITS + ORIGIN_MATCH_BITS);
}

// Paths are sorted by price, unused ones are at the end with PRICE_MAX
struct Paths {
    union Node nodes[PATH_COUNT];
    union Node inserted; // only used by 'insert_path'
};

// Where to take each path from after the insert: [path that is replaced][paths that are not more expensive]
static uint8_t insertSources[PATH_COUNT][PATH_COUNT + 1][PATH_COUNT];

static void init_insert_sources(void) {
    for (int replaced = 0; replaced < PATH_COUNT; replaced++) {
        for (int rank = 0; rank <= PATH_COUNT; rank++) {
            for (int i = 0; i < PATH_COUNT; i++) {
                bool isMoved = rank <= replaced && i >= rank && i <= replaced;
                insertSources[replaced][rank][i] = !isMoved ? i : i == rank ? PATH_COUNT : i - 1;
            }
        }
    }
}

// Replaces the path with the same offsets, otherwise the most expensive one. Does nothing if they are cheaper.
// Results of comparisons are random, so there are no branches
static inline void insert_path(struct Paths *paths, int pathCount, NodeBits bits) {
    union Node *nodes = paths->nodes;
    union Node node = { .bits = bits };
    int rank = 0;
    for (int i = 0; i < pathCount; i++) rank += nodes[i].price <= node.price;
    int replaced = pathCount - 1;
    for (int i = pathCount - 2; i >= 0; i--) replaced = nodes[i].offsets == node.offsets ? i : replaced;

    const uint8_t *sources = insertSources[replaced][rank];
    paths->inserted = node;
    NodeBits sorted[PATH_COUNT];
    for (int i = 0; i < pathCount; i++) sorted[i] = nodes[sources[i]].bits;
    for (int i = 0; i < pathCount; i++) nodes[i].bits = sorted[i];
}

// Adds literals from position 'from' to the paths, 'limit' is the price that is already too expensive
static inline void relax_literals(struct Paths *to, int pathCount, const struct Paths *paths, int from, int price, int limit) {
    for (int i = 0; i < pathCount; i++) {
        const union Node *node = &paths->nodes[i];
        // Paths are sorted by price, the rest of them is not going to be inserted either
        if (node->price + price >= min_int(limit, to->nodes[pathCount - 1].price)) break;
        insert_path(to, pathCount, (NodeBits) { node->price + price, from, node->offsets, i });
    }
}

#define PRICE_BLOCK 8

// Most of the prices are too high, so they are compared in blocks. Returns a bit for each 'base + prices[i] < limits[i]'
static inline unsigned int cheaper_prices(const int *prices, int base, const int *limits) {
    IntVector lowPrices, highPrices, lowLimits, highLimits;
    memcpy(&lowPrices, prices, sizeof(lowPrices));
    memcpy(&highPrices, prices + 4, sizeof(highPrices));
    memcpy(&lowLimits, limits, sizeof(lowLimits));
    memcpy(&highLimits, limits + 4, sizeof(highLimits));

    // Comparison sets all bits of the element, only keep the one for its index and then merge all of them
    IntVector low = (lowPrices + base < lowLimits) & (IntVector) { 1 << 0, 1 << 1, 1 << 2, 1 << 3 };
    IntVector high = (highPrices + base < highLimits) & (IntVector) { 1 << 4, 1 << 5, 1 << 6, 1 << 7 };
    LongVector bits = (LongVector) (low | high);
    uint64_t mask = bits[0] | bits[1];
    return (uint32_t) (mask | mask >> 32);
}

static inline void clear_paths(struct Paths *paths, int pathCount) {
    for (int path = 0; path < pathCount; path++) paths->nodes[path].bits = (NodeBits) { PRICE_MAX, 0, 0, 0 };
}

struct Parser {
    struct Paths *positions; // paths that end with a match for each position
    int offsetShift;
    int clearedCount; // positions are cleared right before they are used, separate pass over all of them is slow
    int *limits;      // paths with this price or more are not inserted, for each position
    int *prices;      // price of the cheapest path, only for the positions that are already parsed
};

static inline void clear_positions(struct Parser *parser, int pathCount, int count) {
    for (; parser->clearedCount < count; parser->clearedCount++) {
        clear_paths(&parser->positions[parser->clearedCount], pathCount);
        parser->limits[parser->clearedCount] = PRICE_MAX;
    }
}

// Price has to be below the limit
static inline void insert_match(const struct Parser *parser, int pos, int pathCount, NodeBits node) {
    struct Paths *paths = &parser->positions[pos];
    insert_path(paths, pathCount, node);
    parser->limits[pos] = min_int(paths->nodes[pathCount - 1].price, paths->nodes[0].price + PRICE_SLACK);
}

// Lengths up to 'covered' are skipped, there is a match that is better for them
static inline void relax_matches(struct Parser *parser, int pathCount, int pos, enum State state, const union Node *from,
                                 int path, enum MatchKind match, int offset, int covered, int maxLength) {
    const struct MatchType *type = &matchTypes[state][match];
    int minLength = covered < type->min ? type->min : covered + 1;
    if (maxLength < minLength) return;

    // Last offset only stays the same for repeat with literals
    bool keepOffsets = match == MATCH_REPEAT && state == STATE_LITERALS;
    uint32_t offsets = keepOffsets ? from->offsets : from->offsets << 16 | offset >> parser->offsetShift;
    uint32_t origin = state == STATE_LITERALS ? pack_origin(from->origin, match, pos - from->from) : pack_origin(path, match, 0);
    NodeBits next = { from->price, pos, offsets, origin };
    const int *limits = &parser->limits[pos];

    if (maxLength > NICE_LENGTH) {
        clear_positions(parser, pathCount, pos + maxLength + 1);
        int price = match_price(state, match, offset, maxLength);
        if (from->price + price < limits[maxLength]) {
            insert_match(parser, pos + maxLength, pathCount, next + (NodeBits) { price, 0, 0, 0 });
        }
        return;
    }

    int kind = offset > CACHED_REACH ? OFFSET_MISSED : offset < 8 ? offset : OFFSET_CACHED;
    const int *prices = matchPrices[state][match][kind];
    for (int start = minLength; start <= maxLength; start += PRICE_BLOCK) {
        unsigned int mask = cheaper_prices(&prices[start], from->price, &limits[start]);
        if (maxLength - start < PRICE_BLOCK - 1) mask &= (2u << (maxLength - start)) - 1;
        for (; mask; mask &= mask - 1) {
            int length = start + __builtin_ctz(mask);
            insert_match(parser, pos + length, pathCount, next + (NodeBits) { prices[length], 0, 0, 0 });
        }
    }
}

static int repeat_length(const struct Buffer *src, int pos, int end, int offset) {
    if (offset == 0) return 0;

    const uint8_t *data = src->data + pos;
    int limit = end - pos < NICE_LENGTH ? end - pos : NICE_LENGTH;
    return match_length(data - offset, data, limit);
}

// Closer matches are never worse for the same length unless they are copied by byte
static int covered_length(const struct Match *closer) {
    return closer->offset >= 8 ? closer->length : 0;
}

static struct Match clip_match(const struct Match *match, int limit) {
    return (struct Match) { match->length < limit ? match->length : limit, match->offset };
}

// Price of adding one more byte to the literals with varint
static int literalSteps[0x100];

static inline int literals_step(int length) {
    if (length < (int) (sizeof(literalSteps) / sizeof(*literalSteps))) return literalSteps[length];
    return literals_price(length) - literals_price(length - 1);
}

static void init_literal_steps(void) {
    for (int length = LITERALS_EX_MIN + 1; length < (int) (sizeof(literalSteps) / sizeof(*literalSteps)); length++) {
        literalSteps[length] = literals_price(length) - literals_price(length - 1);
    }
}

// Moves paths that end with the literals with varint to the next position 'pos' and adds the ones that start there
static inline void extend_literals(struct Paths *longPaths, int pathCount, const struct Paths *positions, int pos) {
    union Node *nodes = longPaths->nodes;
    for (int path = 0; path < pathCount && nodes[path].price < PRICE_MAX; path++) {
        union Node node = nodes[path];
        node.bits += (NodeBits) { literals_step(pos - node.from), 0, 0, 0 };
        int to = path;
        for (; to > 0 && nodes[to - 1].price > node.price; to--) nodes[to] = nodes[to - 1];
        nodes[to] = node;
    }
    int from = pos - LITERALS_EX_MIN;
    relax_literals(longPaths, pathCount, &positions[from], from, literals_price(LITERALS_EX_MIN), PRICE_MAX);
}

struct Parsed {
    struct Paths *positions;  // paths that end with a match for each position
    union Node lastLiterals; // the cheapest path that ends with literals for the last position
};

// Positions are relative to the 'start'
static inline struct Parsed parse_paths(const struct Buffer *src, const struct Matches *matches, int offsetShift,
                                        int start, int end, int pathCount) {
    int size = end - start;
    struct Paths *positions = allocate_raw((size + 1) * sizeof(*positions));
    // Prices are accessed in blocks that can start before the first position or end after the last one
    int *prices = allocate_raw((2 * size + 2 + 3 * PRICE_BLOCK) * sizeof(int));
    struct Parser parser = {
        .positions = positions,
        .offsetShift = offsetShift,
        .limits = prices,
        .prices = prices + size + 1 + 2 * PRICE_BLOCK,
    };
    for (int i = 1; i <= PRICE_BLOCK; i++) {
        parser.limits[size + i] = PRICE_MAX;
        parser.prices[-i] = PRICE_MAX;
    }
    clear_positions(&parser, pathCount, 1);
    positions[0].nodes[0].price = 0;

    // Cheapest paths to the current position that end with the literals with varint. Price of these is almost linear,
    // so a path that is cheaper now stays cheaper later and there is no need to check all of the lengths
    struct Paths longPaths;
    clear_paths(&longPaths, pathCount);
    // They are rarely cheap enough to be used, so they are only updated to the current position when it is possible
    const int longLiterals = literals_price(LITERALS_EX_MIN);
    int longPrice = PRICE_MAX;           // price of the cheapest one is not lower than this
    int longStart = LITERALS_EX_MIN;     // paths from the positions before this one are not needed
    int longEnd = LITERALS_EX_MIN - 1;   // last position they are updated to

    // Negative prices of literals without varint, from the longest to the shortest
    int shortLiterals[PRICE_BLOCK];
    for (int i = 0; i < PRICE_BLOCK; i++) shortLiterals[i] = -literals_price(PRICE_BLOCK - i);

    struct Paths literalPaths;
    for (int i = 0; i <= size; i++) {
        clear_positions(&parser, pathCount, min_int(i + NICE_LENGTH, size) + 1);
        clear_paths(&literalPaths, pathCount);
        int anyPrice = positions[i].nodes[0].price;
        parser.prices[i] = anyPrice;
        // Some of the literals that are going to be added, paths that are too expensive after that can be skipped now
        int knownPrice = anyPrice;
        for (int length = 1; length <= 4; length++) {
            knownPrice = min_int(knownPrice, parser.prices[i - length] - shortLiterals[PRICE_BLOCK - length]);
        }
        // Path with the price of exactly PRICE_SLACK more is still used
        int limit = min_int(PRICE_MAX, min_int(anyPrice + PRICE_SLACK, knownPrice + PRICE_SLACK + 1));
        if (i >= LITERALS_EX_MIN) {
            const union Node *nodes = positions[i - LITERALS_EX_MIN].nodes;
            // Each byte of literals adds at least its own size
            longPrice = min_int(longPrice + PRICE_BITS(8), PRICE_MAX);
            // All of the old paths are replaced by the new ones
            if (nodes[pathCount - 1].price + longLiterals < longPrice) longStart = i;
            longPrice = min_int(longPrice, nodes[0].price + longLiterals);
        }
        if (longPrice < limit) {
            if (longStart > longEnd) {
                clear_paths(&longPaths, pathCount);
                longEnd = longStart - 1;
            }
            while (longEnd < i) extend_literals(&longPaths, pathCount, positions, ++longEnd);
            for (int path = 0; path < pathCount && longPaths.nodes[path].price < limit; path++) {
                insert_path(&literalPaths, pathCount, longPaths.nodes[path].bits);
                limit = min_int(limit, literalPaths.nodes[0].price + PRICE_SLACK);
            }
        }
        // From the shortest length to the longest, the last bit is for the length of 1.
        // 'price + literals < limit' is the same as 'price - limit < -literals'
        unsigned int mask = cheaper_prices(&parser.prices[i - PRICE_BLOCK], -limit, shortLiterals) & 0xFE;
        while (mask) {
            int bit = 31 - __builtin_clz(mask);
            int from = i - PRICE_BLOCK + bit;
            mask ^= 1u << bit;
            relax_literals(&literalPaths, pathCount, &positions[from], from, -shortLiterals[bit], limit);
            limit = min_int(limit, literalPaths.nodes[0].price + PRICE_SLACK);
        }

        struct Match near = clip_match(&matches[start + i].reaches[REACH_NEAR], size - i);
        struct Match cached = clip_match(&matches[start + i].reaches[REACH_CACHED], size - i);
        struct Match far = clip_match(&matches[start + i].reaches[REACH_FAR], size - i);
        // Cheapest prices of the other state. If it is cheaper, new matches from this one almost never win
        int literalsPrice = literalPaths.nodes[0].price;
        const int otherPrices[STATE_COUNT] = {
            [STATE_ANY] = literalsPrice + PRICE_NO_LITERALS,
            [STATE_LITERALS] = anyPrice,
        };
        limit = min_int(anyPrice, literalsPrice) + PRICE_SLACK;
        int lastRepeat = 0;
        int lastRepeatLength = 0;
        for (int state = 0; state < STATE_COUNT; state++) {
            const struct Paths *paths = state == STATE_ANY ? &positions[i] : &literalPaths;
            for (int path = 0; path < pathCount; path++) {
                const union Node *node = &paths->nodes[path];
                if (node->price > limit) break;

                int repeat = (state == STATE_LITERALS ? node->offsets & 0xFFFF : node->offsets >> 16) << offsetShift;
                if (repeat != lastRepeat) {
                    lastRepeat = repeat;
                    lastRepeatLength = repeat_length(src, start + i, end, repeat);
                }
                if (path == 0 && node->price < otherPrices[state]) {
                    relax_matches(&parser, pathCount, i, state, node, path, MATCH_NEAR, near.offset, 0, near.length);
                    relax_matches(&parser, pathCount, i, state, node, path, MATCH_FAR, cached.offset, covered_length(&near), cached.length);
                    relax_matches(&parser, pathCount, i, state, node, path, MATCH_FAR, far.offset, covered_length(&cached), far.length);
                }
                relax_matches(&parser, pathCount, i, state, node, path, MATCH_REPEAT, repeat, 0, lastRepeatLength);
            }
        }
    }

    free(prices);
    return (struct Parsed) { positions, literalPaths.nodes[0] };
}

static int parsed_price(const struct Parsed *parsed, int size) {
    return min_int(parsed->positions[size].nodes[0].price, parsed->lastLiterals.price);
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

static struct Buffer encode(const struct Buffer *src, int offsetShift, const struct Parsed *parsed) {
    int size = src->size;
    // Every token removes at least as much as it adds except for the literals with varint
    struct Encoder enc = { .out = allocate(HEADER_SIZE + size + size / 8 + 64) };
    memcpy(enc.out, "LZ4B", 4);
    store_u32(enc.out + 4, size);
    enc.out[8] = offsetShift;
    enc.pos = HEADER_SIZE;

    // Matches and their ends, from the end to the start
    const union Node **steps = allocate_raw((size + 1) * sizeof(*steps));
    int *ends = allocate_raw((size + 1) * sizeof(*ends));
    int count = 0;
    int pos = size;
    int path = 0;
    int lastLiterals = 0;
    if (parsed->positions[size].nodes[0].price >= parsed->lastLiterals.price) {
        pos = parsed->lastLiterals.from;
        path = parsed->lastLiterals.origin;
        lastLiterals = size - pos;
    }
    while (pos > 0) {
        const union Node *node = &parsed->positions[pos].nodes[path];
        steps[count] = node;
        ends[count++] = pos;
        pos = node->from - origin_literals(node->origin);
        path = node->origin & ((1 << ORIGIN_PATH_BITS) - 1);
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
            const union Node *node = steps[count - 1];
            match = node->origin >> ORIGIN_PATH_BITS & ((1 << ORIGIN_MATCH_BITS) - 1);
            literals = node->from - pos;
            offsetCode = node->offsets & 0xFFFF;
            code = end - node->from - matchTypes[literals ? STATE_LITERALS : STATE_ANY][match].min;
        }
        count--;

        const struct MatchType *type = &matchTypes[literals ? STATE_LITERALS : STATE_ANY][match];
        int token = min_int(code, type->limit);
        if (literals) token = token << 3 | (literals < LITERALS_EX_MIN ? literals : 0);
        token |= type->token;
        enc.out[enc.pos++] = token;
        if (match == MATCH_NEAR) {
            enc.out[enc.pos++] = offsetCode;
        } else if (match == MATCH_FAR) {
            enc.out[enc.pos++] = offsetCode >> 8;
            enc.out[enc.pos++] = offsetCode;
        }
        if (literals >= LITERALS_EX_MIN) push_varint(&enc, literals - LITERALS_EX_MIN);
        memcpy(enc.out + enc.pos, src->data + pos, literals);
        enc.pos += literals;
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
            length = (token >> 3) & 7;
            limit = 7;
        } else {
            match = token < 0xE0 ? MATCH_NEAR : token < 0xF0 ? MATCH_FAR : MATCH_REPEAT;
            limit = match == MATCH_NEAR ? 31 : 15;
            length = token & limit;
        }

        int offset = 0;
        if (match != MATCH_REPEAT) offset = read_bytes(&in, match == MATCH_NEAR ? 1 : 2);
        if (hasLiterals) {
            int literals = token & 7;
            if (!literals) literals = read_varint(&in) + LITERALS_EX_MIN;
            if (pos + literals > size) fail("verifier: too many literals");
            for (int i = 0; i < literals; i++) out[pos++] = read_bytes(&in, 1);
        }

        bool hasVarint = length == limit;
        if (match == MATCH_REPEAT) {
            offset = hasLiterals ? last : prev;
            length += hasLiterals ? 1 : 2;
            if (!hasLiterals) prev = last;
        } else {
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

// Only keeps the cheapest path. Its price is higher, but it is good enough to compare the offset shifts
static int64_t sampled_price(const struct Buffer *src, int offsetShift) {
    struct Matches *matches = find_sample_matches(src, offsetShift);
    int64_t price = 0;
    int start = 0;
    while (start < src->size) {
        struct Range sample = next_sample(start, src->size);
        if (sample.start < sample.end) {
            struct Parsed parsed = parse_paths(src, matches, offsetShift, sample.start, sample.end, 1);
            price += parsed_price(&parsed, sample.end - sample.start);
            free(parsed.positions);
        }
        start = sample.end;
    }
    free(matches);
    return price;
}

static struct Buffer compress(const struct Buffer *src) {
#ifdef __GLIBC__
    // Reuse the memory after it is freed, otherwise all of its pages are mapped and cleared again each time
    mallopt(M_MMAP_THRESHOLD, 1 << 30);
    mallopt(M_TRIM_THRESHOLD, INT_MAX);
    mallopt(M_TOP_PAD, 1 << 24);
#endif
    init_match_prices();
    init_insert_sources();
    init_literal_steps();

    int bestShift = 0;
    int64_t bestPrice = INT64_MAX;
    for (int shift = 0; shift < OFFSET_SHIFT_COUNT; shift++) {
        int64_t price = sampled_price(src, shift);
        if (price < bestPrice) {
            bestPrice = price;
            bestShift = shift;
        }
    }

    struct Matches *matches = find_matches(src, bestShift);
    struct Parsed parsed = parse_paths(src, matches, bestShift, 0, src->size, PATH_COUNT);
    struct Buffer packed = encode(src, bestShift, &parsed);
    free(parsed.positions);
    free(matches);

    verify(src, &packed);
    return packed;
}

static struct Buffer read_file(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file) fail("cannot open input file");
    fseek(file, 0, SEEK_END);
    int size = ftell(file);
    fseek(file, 0, SEEK_SET);

    struct Buffer buffer = { allocate(size + READ_PADDING), size };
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
