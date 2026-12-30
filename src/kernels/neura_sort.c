/* Sorting kernels (neura_sort.h). Each element becomes a key, a word whose
 * unsigned order is the comparator's and which gives the element back. Two
 * elements that compare equal then have the same bits, but for NaNs, which
 * are set aside in their order first. So the sorted list is one list, whatever
 * algorithm finds it: none here needs to be stable, and each is chosen for
 * its time. The work grows with the length by at most the charged n log n. */
#include "neura_sort.h"

/* The words of a list, by their width. */
#if defined(__GNUC__)
typedef uint64_t __attribute__((may_alias)) word_64;
typedef uint32_t __attribute__((may_alias)) word_32;
#else
typedef uint64_t word_64;
typedef uint32_t word_32;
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

enum order { ORDER_UNSIGNED, ORDER_SIGNED, ORDER_FLOAT };

/* The most sorted runs that are merged as they are. */
#define RUNS 8u

/* The furthest a key is moved by sort_nearby. */
#define NEARBY 8u

/* Up to this length a list is sorted by insertion at once. */
#define SHORT 16u

/* From this length a falling run is turned round. */
#define FALLING 8u

#define JOINED(name, bits) name##_##bits
#define WITH_BITS(name, bits) JOINED(name, bits)
#define SIZED(name) WITH_BITS(name, WORD_BITS)

#define WORD_BITS 64
#include "neura_sort_words.inc"
#undef WORD_BITS

#define WORD_BITS 32
#include "neura_sort_words.inc"
#undef WORD_BITS

NEURA_ALIGNED neura_status neura_k_sort_i64(neura_mut_i64 items, neura_mut_i64 scratch) {
    return sort_words_64((word_64*)items.data, items.len, (word_64*)scratch.data, scratch.len, ORDER_SIGNED);
}

NEURA_ALIGNED neura_status neura_k_sort_u64(neura_mut_u64 items, neura_mut_u64 scratch) {
    return sort_words_64((word_64*)items.data, items.len, (word_64*)scratch.data, scratch.len, ORDER_UNSIGNED);
}

NEURA_ALIGNED neura_status neura_k_sort_f64(neura_mut_f64 items, neura_mut_f64 scratch) {
    return sort_words_64((word_64*)items.data, items.len, (word_64*)scratch.data, scratch.len, ORDER_FLOAT);
}

NEURA_ALIGNED neura_status neura_k_sort_i32(neura_mut_i32 items, neura_mut_i32 scratch) {
    return sort_words_32((word_32*)items.data, items.len, (word_32*)scratch.data, scratch.len, ORDER_SIGNED);
}

NEURA_ALIGNED neura_status neura_k_sort_u32(neura_mut_u32 items, neura_mut_u32 scratch) {
    return sort_words_32((word_32*)items.data, items.len, (word_32*)scratch.data, scratch.len, ORDER_UNSIGNED);
}
