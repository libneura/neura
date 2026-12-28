/* Sorting kernels (neura_sort.h). Each element becomes a key, a uint64 whose
 * unsigned order is the comparator's and which gives the element back. Two
 * elements that compare equal then have the same bits, but for NaNs, which
 * are set aside in their order first. So the sorted list is one list, whatever
 * algorithm finds it: none here needs to be stable, and each is chosen for
 * its time. The work grows with the length by at most the charged n log n. */
#include "neura_sort.h"

/* The words of a list of any of the three types. */
#if defined(__GNUC__)
typedef uint64_t __attribute__((may_alias)) word;
#else
typedef uint64_t word;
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

/* Merges two adjacent runs of `width` from both ends at once: the lower half
 * of the result needs `width` steps and so does the upper, neither run can
 * end before, and no step branches on a key. */
static void merge_equal(const word* source, uint64_t width, word* to) {
    const word* left = source;
    const word* right = source + width;
    const word* left_end = right - 1;
    const word* right_end = right + width - 1;
    word* to_end = to + 2 * width - 1;
    for (uint64_t k = 0; k < width; k++) {
        uint64_t a = *left;
        uint64_t b = *right;
        uint64_t take_right = b < a;
        *to++ = take_right ? b : a;
        right += take_right;
        left += 1 - take_right;
        uint64_t c = *left_end;
        uint64_t d = *right_end;
        uint64_t take_left = d < c;
        *to_end-- = take_left ? c : d;
        left_end -= take_left;
        right_end -= 1 - take_left;
    }
}

/* Merges source[0, middle) and source[middle, count). */
static void merge_uneven(const word* source, uint64_t middle, uint64_t count, word* to) {
    uint64_t i = 0;
    uint64_t j = middle;
    uint64_t k = 0;
    while (i < middle && j < count) {
        uint64_t a = source[i];
        uint64_t b = source[j];
        uint64_t take_right = b < a;
        to[k++] = take_right ? b : a;
        j += take_right;
        i += 1 - take_right;
    }
    while (i < middle) {
        to[k++] = source[i++];
    }
    while (j < count) {
        to[k++] = source[j++];
    }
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
            } else if (end - middle == width) {
                merge_equal(from + left, width, to + left);
            } else {
                merge_uneven(from + left, middle - left, end - left, to + left);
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

static void sort_keys(word* keys, word* scratch, uint64_t count) {
    if (count >= RADIX_FROM && count <= UINT32_MAX) {
        radix_sort(keys, scratch, count);
    } else {
        merge_sort(keys, scratch, count);
    }
}

/* Sorts a list that is in order but for a few keys: those are set aside,
 * sorted and merged back. Returns 0 once one key in 16 would be set aside,
 * soon in a list in no order; the list then holds the same keys. */
static int sort_nearly_sorted(word* keys, word* scratch, uint64_t count) {
    uint64_t limit = count / 16;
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

/* Whether the list was in order or in the reverse order, and is sorted now. */
static inline int one_run(word* items, uint64_t count, enum order order) {
    uint64_t i = 1;
    while (i < count && to_key(order, items[i - 1]) <= to_key(order, items[i])) {
        i++;
    }
    if (i >= count) {
        return 1;
    }
    if (i > 1) {
        return 0;
    }
    while (i < count && to_key(order, items[i - 1]) >= to_key(order, items[i])) {
        i++;
    }
    if (i < count) {
        return 0;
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
    if (one_run(items, count, order)) {
        return NEURA_OK;
    }
    for (uint64_t i = 0; i < count; i++) {
        items[i] = to_key(order, items[i]);
    }
    if (!sort_nearly_sorted(items, scratch, count)) {
        sort_keys(items, scratch, count);
    }
    for (uint64_t i = 0; i < count; i++) {
        items[i] = from_key(order, items[i]);
    }
    return NEURA_OK;
}

neura_status neura_k_sort_i64(neura_mut_i64 items, neura_mut_i64 scratch) {
    return sort_words((word*)items.data, items.len, (word*)scratch.data, scratch.len, ORDER_I64);
}

neura_status neura_k_sort_u64(neura_mut_u64 items, neura_mut_u64 scratch) {
    return sort_words((word*)items.data, items.len, (word*)scratch.data, scratch.len, ORDER_U64);
}

neura_status neura_k_sort_f64(neura_mut_f64 items, neura_mut_f64 scratch) {
    return sort_words((word*)items.data, items.len, (word*)scratch.data, scratch.len, ORDER_F64);
}
