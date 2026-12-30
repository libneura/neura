/* Sorting kernels (neura_sort.h). Each element becomes a key, a uint64 whose
 * unsigned order is the comparator's and which gives the element back. Two
 * elements that compare equal then have the same bits, but for NaNs, which
 * are set aside in their order first. So the sorted list is one list, whatever
 * algorithm finds it: none here needs to be stable, and each is chosen for
 * its time. The work grows with the length by at most the charged n log n. */
#include "neura_sort.h"

/* The words of a list of any of the three types, and halves of them. */
#if defined(__GNUC__)
typedef uint64_t __attribute__((may_alias)) word;
typedef uint32_t __attribute__((may_alias)) short_word;
#else
typedef uint64_t word;
typedef uint32_t short_word;
#endif

#if defined(_MSC_VER)
#define NEURA_OUT_OF_LINE __declspec(noinline)
#elif defined(__GNUC__)
#define NEURA_OUT_OF_LINE __attribute__((noinline))
#else
#define NEURA_OUT_OF_LINE
#endif

/* A few keys are sorted in so little time that where the code lies shows. */
#if defined(__GNUC__)
#define NEURA_ALIGNED __attribute__((aligned(64)))
#else
#define NEURA_ALIGNED
#endif

#define SIGN (UINT64_C(1) << 63)
#define INFINITY_BITS UINT64_C(0x7FF0000000000000)

/* Blocks of this length are sorted by insertion before merging. */
#define BLOCK 8u
/* From this length counting the bytes of the keys costs less than merging. */
#define RADIX_FROM 160u

enum order { ORDER_U64, ORDER_I64, ORDER_F64 };

static inline uint64_t to_key(enum order order, uint64_t bits) {
    switch (order) {
    case ORDER_I64: return bits ^ SIGN;
    /* The order of the magnitudes, turned round below zero. */
    case ORDER_F64: return bits ^ ((0 - (bits >> 63)) | SIGN);
    default: return bits;
    }
}

static inline uint64_t from_key(enum order order, uint64_t key) {
    switch (order) {
    case ORDER_I64: return key ^ SIGN;
    case ORDER_F64: return key ^ (((key >> 63) - 1) | SIGN);
    default: return key;
    }
}

static void copy_words(const word* from, word* to, uint64_t count) {
    for (uint64_t i = 0; i < count; i++) {
        to[i] = from[i];
    }
}

static void insertion_sort(word* keys, uint64_t count) {
    for (uint64_t i = 1; i < count; i++) {
        uint64_t key = keys[i];
        uint64_t k = i;
        while (k > 0 && keys[k - 1] > key) {
            keys[k] = keys[k - 1];
            k--;
        }
        keys[k] = key;
    }
}

/* Merges source[0, middle) and source[middle, count) from both ends at once,
 * without a branch on a key. The shorter run has as many keys as each end takes
 * steps, so neither end can pass the far end of a run, and what the two take is
 * the least and the greatest keys, never the same one. */
static void merge(const word* source, uint64_t middle, uint64_t count, word* to) {
    const word* left = source;
    const word* right = source + middle;
    const word* left_end = right;
    const word* right_end = source + count;
    word* to_end = to + count;
    for (uint64_t k = middle < count - middle ? middle : count - middle; k > 0; k--) {
        uint64_t a = *left;
        uint64_t b = *right;
        uint64_t take_right = b < a;
        *to++ = take_right ? b : a;
        right += take_right;
        left += 1 - take_right;
        uint64_t c = left_end[-1];
        uint64_t d = right_end[-1];
        uint64_t take_left = d < c;
        *--to_end = take_left ? c : d;
        left_end -= take_left;
        right_end -= 1 - take_left;
    }
    while (left < left_end && right < right_end) {
        uint64_t a = *left;
        uint64_t b = *right;
        uint64_t take_right = b < a;
        *to++ = take_right ? b : a;
        right += take_right;
        left += 1 - take_right;
    }
    copy_words(left, to, (uint64_t)(left_end - left));
    copy_words(right, to + (left_end - left), (uint64_t)(right_end - right));
}

static void merge_sort(word* keys, word* scratch, uint64_t count) {
    for (uint64_t at = 0; at < count; at += BLOCK) {
        insertion_sort(keys + at, count - at > BLOCK ? BLOCK : count - at);
    }
    word* from = keys;
    word* to = scratch;
    for (uint64_t width = BLOCK; width < count; width = width > count / 2 ? count : width * 2) {
        uint64_t left = 0;
        while (left < count) {
            uint64_t middle = width > count - left ? count : left + width;
            uint64_t end = width > count - middle ? count : middle + width;
            if (middle == end || from[middle - 1] <= from[middle]) {
                copy_words(from + left, to + left, end - left);
            } else {
                merge(from + left, middle - left, end - left, to + left);
            }
            left = end;
        }
        word* other = from;
        from = to;
        to = other;
    }
    if (from != keys) {
        copy_words(from, keys, count);
    }
}

/* Moves the keys by each of their bytes, the lowest first, each time keeping
 * the order of equal bytes. A byte that all keys share moves nothing. */
static void radix_sort(word* keys, word* scratch, uint64_t count) {
    uint32_t places[8][256] = {{0}};
    for (uint64_t i = 0; i < count; i++) {
        uint64_t key = keys[i];
        for (unsigned byte = 0; byte < 8; byte++) {
            places[byte][(key >> (8 * byte)) & 255]++;
        }
    }
    word* from = keys;
    word* to = scratch;
    for (unsigned byte = 0; byte < 8; byte++) {
        uint32_t* place = places[byte];
        unsigned shift = 8 * byte;
        if (place[(from[0] >> shift) & 255] == count) {
            continue;
        }
        uint32_t next = 0;
        for (unsigned value = 0; value < 256; value++) {
            uint32_t found = place[value];
            place[value] = next;
            next += found;
        }
        for (uint64_t i = 0; i < count; i++) {
            uint64_t key = from[i];
            to[place[(key >> shift) & 255]++] = key;
        }
        word* other = from;
        from = to;
        to = other;
    }
    if (from != keys) {
        copy_words(from, keys, count);
    }
}

/* Writes what each key is above the least and counts the values of its lowest
 * bytes. */
static inline void count_bytes(const word* keys, short_word* offsets, uint64_t count, uint64_t least,
                               uint32_t places[4][256], unsigned bytes) {
    for (uint64_t i = 0; i < count; i++) {
        uint32_t key = (uint32_t)(keys[i] - least);
        offsets[i] = key;
        for (unsigned byte = 0; byte < bytes; byte++) {
            places[byte][(key >> (8 * byte)) & 255]++;
        }
    }
}

/* As radix_sort where the greatest key is less than 2^32 above the least: what
 * each key is above the least is sorted in half the space, from one half of
 * the scratch space to the other and at last back to the list. Returns 0 at
 * the first key too far from another, with the list as it was. */
static int radix_sort_close(word* keys, word* scratch, uint64_t count) {
    uint64_t least = keys[0];
    uint64_t greatest = keys[0];
    for (uint64_t i = 1; i < count; i++) {
        uint64_t key = keys[i];
        least = key < least ? key : least;
        greatest = key > greatest ? key : greatest;
        if (greatest - least > UINT32_MAX) {
            return 0;
        }
    }
    /* The bytes above the greatest key's are 0 in every key. */
    unsigned bytes = 1;
    while (bytes < 4 && (greatest - least) >> (8 * bytes) != 0) {
        bytes++;
    }
    uint32_t places[4][256] = {{0}};
    short_word* from = (short_word*)scratch;
    short_word* to = from + count;
    switch (bytes) {
    case 1: count_bytes(keys, from, count, least, places, 1); break;
    case 2: count_bytes(keys, from, count, least, places, 2); break;
    case 3: count_bytes(keys, from, count, least, places, 3); break;
    default: count_bytes(keys, from, count, least, places, 4); break;
    }
    for (unsigned byte = 0; byte < bytes; byte++) {
        uint32_t* place = places[byte];
        unsigned shift = 8 * byte;
        uint32_t next = 0;
        for (unsigned value = 0; value < 256; value++) {
            uint32_t found = place[value];
            place[value] = next;
            next += found;
        }
        if (byte + 1 == bytes) {
            for (uint64_t i = 0; i < count; i++) {
                uint32_t key = from[i];
                keys[place[key >> shift]++] = least + key;
            }
            break;
        }
        for (uint64_t i = 0; i < count; i++) {
            uint32_t key = from[i];
            to[place[(key >> shift) & 255]++] = key;
        }
        short_word* other = from;
        from = to;
        to = other;
    }
    return 1;
}

static void sort_keys(word* keys, word* scratch, uint64_t count) {
    if (count >= RADIX_FROM && count <= UINT32_MAX) {
        if (!radix_sort_close(keys, scratch, count)) {
            radix_sort(keys, scratch, count);
        }
    } else {
        merge_sort(keys, scratch, count);
    }
}

/* Sorts a list that is in order but for a few keys: those are set aside,
 * sorted and merged back. Returns 0 once one key in 8 would be set aside,
 * soon in a list in no order; the list then holds the same keys. */
static int sort_nearly_sorted(word* keys, word* scratch, uint64_t count) {
    uint64_t limit = count / 8;
    uint64_t kept = 1;
    uint64_t aside = 0;
    for (uint64_t i = 1; i < count; i++) {
        uint64_t key = keys[i];
        if (key >= keys[kept - 1]) {
            keys[kept++] = key;
            continue;
        }
        if (aside == limit) {
            copy_words(scratch, keys + kept, aside);
            return 0;
        }
        if (kept == 1 || key >= keys[kept - 2]) {
            /* The key before is the one out of place. */
            scratch[aside++] = keys[kept - 1];
            keys[kept - 1] = key;
        } else {
            scratch[aside++] = key;
        }
    }
    sort_keys(scratch, scratch + aside, aside);
    for (uint64_t to = count; aside > 0;) {
        if (kept > 0 && keys[kept - 1] > scratch[aside - 1]) {
            keys[--to] = keys[--kept];
        } else {
            keys[--to] = scratch[--aside];
        }
    }
    return 1;
}

/* Merges the sorted keys[0, middle) and keys[middle, count), by way of the
 * scratch space. */
static void merge_in_place(word* keys, uint64_t middle, uint64_t count, word* scratch) {
    /* What is in its place already at either end stays. */
    uint64_t low = 0;
    for (uint64_t high = middle; low < high;) {
        uint64_t half = low + (high - low) / 2;
        if (keys[half] <= keys[middle]) {
            low = half + 1;
        } else {
            high = half;
        }
    }
    if (low == middle) {
        return;
    }
    uint64_t end = middle;
    for (uint64_t high = count; end < high;) {
        uint64_t half = end + (high - end) / 2;
        if (keys[half] < keys[middle - 1]) {
            end = half + 1;
        } else {
            high = half;
        }
    }
    copy_words(keys + low, scratch, end - low);
    merge(scratch, middle - low, end - low, keys + low);
}

/* The most sorted runs that are merged as they are. */
#define RUNS 8u

/* Merges the runs that start at starts[0, runs) and end at the next start,
 * the last at starts[runs]. */
static void merge_runs(word* keys, word* scratch, uint64_t* starts, unsigned runs) {
    while (runs > 1) {
        unsigned kept = 0;
        for (unsigned run = 0; run < runs; run += 2) {
            uint64_t start = starts[run];
            if (run + 1 < runs) {
                merge_in_place(keys + start, starts[run + 1] - start, starts[run + 2] - start, scratch);
            }
            starts[kept++] = start;
        }
        starts[kept] = starts[runs];
        runs = kept;
    }
}

/* The furthest a key is moved by sort_nearby. */
#define NEARBY 8u

/* Sorts a list whose keys are all near their places. Returns 0 at the first
 * key that is not, soon in a list in no order; the list then holds the same
 * keys. */
static int sort_nearby(word* keys, uint64_t count) {
    uint64_t moved = 0; /* how many keys in a row went before a greater one */
    for (uint64_t i = 1; i < count; i++) {
        uint64_t key = keys[i];
        if (keys[i - 1] <= key) {
            moved = 0;
            continue;
        }
        if (moved++ == NEARBY || (i > NEARBY && keys[i - 1 - NEARBY] > key)) {
            return 0;
        }
        uint64_t k = i;
        do {
            keys[k] = keys[k - 1];
            k--;
        } while (k > 0 && keys[k - 1] > key);
        keys[k] = key;
    }
    return 1;
}

/* Up to this length a list is sorted by insertion at once. */
#define SHORT 16u

static inline void sort_short(word* items, uint64_t count, enum order order) {
    for (uint64_t i = 1; i < count; i++) {
        uint64_t item = items[i];
        uint64_t key = to_key(order, item);
        uint64_t k = i;
        while (k > 0 && to_key(order, items[k - 1]) > key) {
            items[k] = items[k - 1];
            k--;
        }
        items[k] = item;
    }
}

/* Finds the list's sorted runs, up to RUNS of them: their number, with their
 * starts and the list's end, or 0 when there are more. */
static inline unsigned find_runs(const word* items, uint64_t count, enum order order, uint64_t* starts) {
    unsigned runs = 1;
    starts[0] = 0;
    for (uint64_t i = 1; i < count; i++) {
        if (to_key(order, items[i - 1]) > to_key(order, items[i])) {
            if (runs == RUNS) {
                return 0;
            }
            starts[runs++] = i;
        }
    }
    starts[runs] = count;
    return runs;
}

/* From this length a falling run is turned round. */
#define FALLING 8u

/* As find_runs for the keys of a list, with a falling run turned round and
 * counted as a sorted one. */
NEURA_OUT_OF_LINE
static unsigned find_turned_runs(word* keys, uint64_t count, uint64_t* starts) {
    unsigned runs = 0;
    for (uint64_t start = 0; start < count;) {
        uint64_t end = start + 1;
        while (end < count && keys[end - 1] > keys[end]) {
            end++;
        }
        if (end - start >= FALLING) {
            for (uint64_t low = start, high = end - 1; low < high; low++, high--) {
                uint64_t key = keys[low];
                keys[low] = keys[high];
                keys[high] = key;
            }
        } else {
            end = start + 1;
        }
        while (end < count && keys[end - 1] <= keys[end]) {
            end++;
        }
        if (runs == RUNS) {
            return 0;
        }
        starts[runs++] = start;
        start = end;
    }
    starts[runs] = count;
    return runs;
}

/* Whether find_runs, which found too many, ended in a falling run of a good
 * part of the list: the last runs it found are of one key each. */
static inline int found_falling(const word* keys, uint64_t count, const uint64_t* starts) {
    if (starts[RUNS - 1] - starts[RUNS / 2] != RUNS - 1 - RUNS / 2) {
        return 0;
    }
    uint64_t end = starts[RUNS - 1] + 1;
    while (end < count && keys[end - 1] > keys[end]) {
        end++;
    }
    return end - starts[RUNS / 2] >= count / 4;
}

/* Whether the runs, two or more, end only at single keys out of place: past
 * the last key of a run or the first of the next, the list goes on in order. */
static int single_keys(const word* keys, const uint64_t* starts, unsigned runs) {
    for (unsigned run = 1; run < runs; run++) {
        uint64_t start = starts[run];
        int before = start < 2 || keys[start] >= keys[start - 2];
        int after = start + 1 == starts[runs] || keys[start + 1] >= keys[start - 1];
        if (!before && !after) {
            return 0;
        }
    }
    return 1;
}

/* Whether the list was in the reverse order, and is sorted now. */
static inline int was_reversed(word* items, uint64_t count, enum order order) {
    for (uint64_t i = 1; i < count; i++) {
        if (to_key(order, items[i - 1]) < to_key(order, items[i])) {
            return 0;
        }
    }
    for (uint64_t low = 0, high = count - 1; low < high; low++, high--) {
        uint64_t item = items[low];
        items[low] = items[high];
        items[high] = item;
    }
    return 1;
}

static inline neura_status sort_words(word* items, uint64_t count, word* scratch, uint64_t room, enum order order) {
    if (room < count) {
        return NEURA_TRAP_SCRATCH_TOO_SMALL;
    }
    if (order == ORDER_F64) {
        uint64_t numbers = 0;
        uint64_t nans = 0;
        for (uint64_t i = 0; i < count; i++) {
            uint64_t item = items[i];
            if ((item & ~SIGN) > INFINITY_BITS) {
                scratch[nans++] = item;
            } else {
                items[numbers++] = item;
            }
        }
        copy_words(scratch, items + numbers, nans);
        count = numbers;
    }
    if (count <= SHORT) {
        sort_short(items, count, order);
        return NEURA_OK;
    }
    uint64_t starts[RUNS + 1];
    unsigned runs = find_runs(items, count, order, starts);
    if (runs == 1 || (runs == 0 && was_reversed(items, count, order))) {
        return NEURA_OK;
    }
    for (uint64_t i = 0; i < count; i++) {
        items[i] = to_key(order, items[i]);
    }
    int falling = runs == 0 && found_falling(items, count, starts);
    if (falling) {
        runs = find_turned_runs(items, count, starts);
    }
    if (falling && runs == 0) {
        /* Too many keys are out of place for the ways below. */
        sort_keys(items, scratch, count);
    } else if (runs != 0 && !single_keys(items, starts, runs)) {
        merge_runs(items, scratch, starts, runs);
    } else if ((runs != 0 || !sort_nearby(items, count)) && !sort_nearly_sorted(items, scratch, count)) {
        sort_keys(items, scratch, count);
    }
    for (uint64_t i = 0; i < count; i++) {
        items[i] = from_key(order, items[i]);
    }
    return NEURA_OK;
}

NEURA_ALIGNED neura_status neura_k_sort_i64(neura_mut_i64 items, neura_mut_i64 scratch) {
    return sort_words((word*)items.data, items.len, (word*)scratch.data, scratch.len, ORDER_I64);
}

NEURA_ALIGNED neura_status neura_k_sort_u64(neura_mut_u64 items, neura_mut_u64 scratch) {
    return sort_words((word*)items.data, items.len, (word*)scratch.data, scratch.len, ORDER_U64);
}

NEURA_ALIGNED neura_status neura_k_sort_f64(neura_mut_f64 items, neura_mut_f64 scratch) {
    return sort_words((word*)items.data, items.len, (word*)scratch.data, scratch.len, ORDER_F64);
}
