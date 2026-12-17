/* Hash kernels (neura_hash.h). */
#include "neura_hash.h"
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(_MSC_VER)
#include <cpuid.h>
#include <immintrin.h>
#define NEURA_HASH_AVX2 1
#endif

static uint64_t f64_bits(double x) {
    union {
        double f;
        uint64_t u;
    } pun;
    pun.f = x;
    return pun.u;
}

static uint32_t fold64(uint64_t v) { return (uint32_t)(v ^ (v >> 32)); }

static uint32_t f64_hash(double x) {
    /* Every NaN hashes as the canonical NaN. */
    return fold64(x != x ? UINT64_C(0x7FF8000000000000) : f64_bits(x));
}

#ifdef NEURA_HASH_AVX2
/* Check OS support for saving both XMM and YMM state before using AVX.
 * Avoid a runtime CPU model table in the freestanding kernel archive. */
__attribute__((target("xsave")))
static int ymm_enabled(void) { return (_xgetbv(0) & 6) == 6; }

static int hash_avx2(void) {
    unsigned a, b, c, d;
    return __get_cpuid(1, &a, &b, &c, &d) && (c & bit_AVX) && (c & bit_OSXSAVE) && ymm_enabled() &&
           __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & bit_AVX2);
}

/* Eight independent polynomials modulo 2^32, each advancing by 31^8.
 * Folding the lanes left to right restores the original byte order.
 * The seed occupies the last lane so it receives no extra factor of 31. */
__attribute__((target("avx2")))
static uint32_t hash_blocks(const uint8_t* data, uint64_t length, uint32_t seed) {
    const __m256i stride = _mm256_set1_epi32(-1807454463); /* 31^8 mod 2^32 */
    __m256i lanes = _mm256_set_epi32((int)seed, 0, 0, 0, 0, 0, 0, 0);
    for (uint64_t i = 0; i < length; i += 8) {
        const __m128i bytes = _mm_loadl_epi64((const __m128i*)(data + i));
        lanes = _mm256_add_epi32(_mm256_mullo_epi32(lanes, stride), _mm256_cvtepu8_epi32(bytes));
    }
    uint32_t words[8];
    _mm256_storeu_si256((__m256i*)words, lanes);
    uint32_t h = 0;
    for (unsigned j = 0; j < 8; ++j) h = h * 31u + words[j];
    return h;
}
#endif

static uint32_t hash_bytes(const uint8_t* data, uint64_t length, uint32_t h) {
    uint64_t i = 0;
#ifdef NEURA_HASH_AVX2
    if (length >= 4096 && hash_avx2()) {
        i = length - length % 8;
        h = hash_blocks(data, i, h);
    }
#endif
    for (; i < length; ++i) h = h * 31u + data[i];
    return h;
}

neura_u32 neura_k_hash_string(neura_text s) { return hash_bytes(s.data, s.len, 0); }

neura_u32 neura_k_hash_combine(neura_u32 seed, neura_u32 value) { return seed * 31u + value; }

neura_u32 neura_k_hash_spread(neura_u32 hash) { return hash ^ (hash >> 16); }

neura_u32 neura_k_hash_i64(neura_i64 value) { return fold64((uint64_t)value); }

neura_u32 neura_k_hash_u64(neura_u64 value) { return fold64(value); }

neura_u32 neura_k_hash_f64(neura_f64 value) { return f64_hash(value); }

neura_u32 neura_k_hash_list_u8(neura_view_u8 items) {
    return hash_bytes(items.data, items.len, 1);
}

neura_u32 neura_k_hash_list_i64(neura_view_i64 items) {
    uint32_t h = 1;
    for (uint64_t i = 0; i < items.len; i++) {
        h = h * 31u + fold64((uint64_t)items.data[i]);
    }
    return h;
}

neura_u32 neura_k_hash_list_u64(neura_view_u64 items) {
    uint32_t h = 1;
    for (uint64_t i = 0; i < items.len; i++) {
        h = h * 31u + fold64(items.data[i]);
    }
    return h;
}

neura_u32 neura_k_hash_list_f64(neura_view_f64 items) {
    uint32_t h = 1;
    for (uint64_t i = 0; i < items.len; i++) {
        h = h * 31u + f64_hash(items.data[i]);
    }
    return h;
}
