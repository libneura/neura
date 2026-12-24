/* SHA-256 and CRC-32 kernels (neura_digest.h), following
 * stdlib/std/digest/sha256.nra and crc32.nra. */
#include "neura_digest.h"

#include <string.h>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(_MSC_VER)
#include <cpuid.h>
#include <immintrin.h>
#define NEURA_SHA_X86 1
#endif

static const uint32_t sha256_round_constants[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static const uint32_t sha256_initial[8] = {
    0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
};

static uint32_t rotr(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }

static uint32_t load_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t load_le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void store_le32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint64_t load_le64(const uint8_t* p) {
    return (uint64_t)load_le32(p) | ((uint64_t)load_le32(p + 4) << 32);
}

static void store_le64(uint8_t* p, uint64_t v) {
    store_le32(p, (uint32_t)v);
    store_le32(p + 4, (uint32_t)(v >> 32));
}

/* Clears working memory that held a key or what was computed from one. The
 * barrier makes the zeros look used, so the compiler keeps the stores. (Not
 * explicit_bzero: kernels call nothing outside the four memory functions,
 * scripts/check-kernels.sh.) */
static void wipe(void* memory, size_t size) {
#if defined(__GNUC__) || defined(__clang__)
    memset(memory, 0, size);
    __asm__ __volatile__("" : : "r"(memory) : "memory");
#else
    volatile uint8_t* p = (volatile uint8_t*)memory;
    while (size-- > 0) {
        *p++ = 0;
    }
#endif
}

#if defined(_MSC_VER) && !defined(__clang__)
#define NEURA_OUT_OF_LINE __declspec(noinline)
#define NEURA_ON_THE_STACK
#else
#define NEURA_OUT_OF_LINE __attribute__((noinline))
/* AddressSanitizer moves the arrays of the functions it checks elsewhere. */
#define NEURA_ON_THE_STACK __attribute__((no_sanitize_address))
#endif

/* What a compiler leaves in registers of its own accord is cleared where it can be asked to. Clang says it
 * can for WebAssembly too, but fails on it there, and no caller could read the registers of that machine. */
#if defined(__has_attribute) && !defined(__wasm__)
#if __has_attribute(zero_call_used_regs)
#define NEURA_CLEAR_REGISTERS __attribute__((zero_call_used_regs("all")))
#endif
#endif
#ifndef NEURA_CLEAR_REGISTERS
#define NEURA_CLEAR_REGISTERS
#endif

/* More than the frames of hmac_sha256 and of what it calls take together:
 * about 1.3 KiB optimized, 2.3 KiB not, and 3 KiB with sanitizers. */
enum { HMAC_STACK = 4096 };

/* Sha256.compress: one 64-byte block. The message schedule `w` belongs to the
 * caller, so that a caller with a secret message can clear it once at its end
 * instead of after every block. */
static void sha256_compress(uint32_t h[8], uint32_t w[64], const uint8_t* block) {
    for (unsigned t = 0; t < 16; t++) {
        w[t] = load_be32(block + 4 * t);
    }
    for (unsigned t = 16; t < 64; t++) {
        uint32_t x = w[t - 15];
        uint32_t y = w[t - 2];
        uint32_t s0 = rotr(x, 7) ^ rotr(x, 18) ^ (x >> 3);
        uint32_t s1 = rotr(y, 17) ^ rotr(y, 19) ^ (y >> 10);
        w[t] = w[t - 16] + s0 + w[t - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (unsigned t = 0; t < 64; t++) {
        uint32_t big_s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        uint32_t choose = (e & f) ^ (~e & g);
        uint32_t t1 = hh + big_s1 + choose + sha256_round_constants[t] + w[t];
        uint32_t big_s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        hh = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + big_s0 + majority;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
}

/* The compressors, one of which every hash here runs on. Not static, and in
 * no header: tests/kernels/kernel_tests.cpp declares them to check each one,
 * whichever the processor would choose. */
void neura_digest_blocks_portable(uint32_t h[8], uint32_t w[64], const uint8_t* bytes, uint64_t blocks);
int neura_digest_blocks_accelerated(uint32_t h[8], const uint8_t* bytes, uint64_t blocks);

void neura_digest_blocks_portable(uint32_t h[8], uint32_t w[64], const uint8_t* bytes, uint64_t blocks) {
    for (; blocks; --blocks, bytes += 64) {
        sha256_compress(h, w, bytes);
    }
}

#ifdef NEURA_SHA_X86
/* Whether the processor has the SHA extensions. CPUID leaves a virtual
 * machine, which costs more than hashing a short message, so the answer is
 * kept: 0 is not asked yet, 1 no, 2 yes. Both compressors compute the same
 * function, so neither the answer nor a race to store it can be observed in
 * a result. */
static int sha256_accelerated(void) {
    static int known;
    int answer = __atomic_load_n(&known, __ATOMIC_RELAXED);
    if (answer == 0) {
        unsigned a, b, c, d;
        answer = __get_cpuid(1, &a, &b, &c, &d) && (c & bit_SSSE3) &&
                 __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & bit_SHA) ? 2 : 1;
        __atomic_store_n(&known, answer, __ATOMIC_RELAXED);
    }
    return answer == 2;
}

__attribute__((target("sha,ssse3")))
static void sha256_blocks_x86(uint32_t h[8], const uint8_t* bytes, uint64_t blocks) {
    const __m128i swap = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
    const __m128i badc = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i*)h), 0xb1);
    const __m128i fehg = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i*)(h + 4)), 0xb1);
    /* SHA256RNDS2 expects ABEF and CDGH, most significant word first. */
    __m128i abef = _mm_unpacklo_epi64(fehg, badc);
    __m128i cdgh = _mm_unpackhi_epi64(fehg, badc);
    for (; blocks; --blocks, bytes += 64) {
        const __m128i initial_abef = abef, initial_cdgh = cdgh;
        __m128i w[4];
        for (unsigned t = 0; t < 16; ++t) {
            const unsigned i = t & 3;
            if (t < 4) {
                w[i] = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(bytes + 16 * i)), swap);
            } else {
                /* W[t-7] straddles the last two vectors. */
                const __m128i last = w[(i + 3) & 3];
                const __m128i middle = _mm_alignr_epi8(last, w[(i + 2) & 3], 4);
                const __m128i first = _mm_sha256msg1_epu32(w[i], w[(i + 1) & 3]);
                w[i] = _mm_sha256msg2_epu32(_mm_add_epi32(first, middle), last);
            }
            const __m128i k = _mm_loadu_si128((const __m128i*)(sha256_round_constants + 4 * t));
            const __m128i wk = _mm_add_epi32(w[i], k);
            cdgh = _mm_sha256rnds2_epu32(cdgh, abef, wk);
            abef = _mm_sha256rnds2_epu32(abef, cdgh, _mm_shuffle_epi32(wk, 0xee));
        }
        abef = _mm_add_epi32(abef, initial_abef);
        cdgh = _mm_add_epi32(cdgh, initial_cdgh);
    }
    _mm_storeu_si128((__m128i*)h, _mm_shuffle_epi32(_mm_unpackhi_epi64(abef, cdgh), 0xb1));
    _mm_storeu_si128((__m128i*)(h + 4), _mm_shuffle_epi32(_mm_unpacklo_epi64(abef, cdgh), 0xb1));
}
#endif

/* The compressor of the processor's own instructions; 0, with nothing done,
 * where it has none. */
int neura_digest_blocks_accelerated(uint32_t h[8], const uint8_t* bytes, uint64_t blocks) {
#ifdef NEURA_SHA_X86
    if (sha256_accelerated()) {
        sha256_blocks_x86(h, bytes, blocks);
        return 1;
    }
#else
    (void)h;
    (void)bytes;
    (void)blocks;
#endif
    return 0;
}

/* Whole 64-byte blocks, in order. */
static void sha256_blocks(uint32_t h[8], uint32_t w[64], const uint8_t* bytes, uint64_t blocks) {
    if (!neura_digest_blocks_accelerated(h, bytes, blocks)) {
        neura_digest_blocks_portable(h, w, bytes, blocks);
    }
}

/* The unpacked form of the state bytes. */
typedef struct sha256_context {
    uint32_t h[8];
    uint64_t total;
    uint8_t pending[64];
    unsigned pending_length;
    unsigned finished;
    uint32_t schedule[64]; /* working memory of the portable compressor */
} sha256_context;

static void sha256_start(sha256_context* ctx) {
    for (unsigned i = 0; i < 8; i++) {
        ctx->h[i] = sha256_initial[i];
    }
    ctx->total = 0;
    for (unsigned i = 0; i < 64; i++) {
        ctx->pending[i] = 0;
    }
    ctx->pending_length = 0;
    ctx->finished = 0;
}

static neura_status sha256_unpack(const neura_state* state, sha256_context* ctx) {
    if (state->len != NEURA_SHA256_STATE_SIZE) {
        return NEURA_TRAP_INVALID_STATE;
    }
    const uint8_t* p = state->data;
    if (p[104] >= 64 || p[105] > 1) {
        return NEURA_TRAP_INVALID_STATE;
    }
    for (unsigned i = 40u + p[104]; i < 104; i++) {
        if (p[i] != 0) {
            return NEURA_TRAP_INVALID_STATE;
        }
    }
    for (unsigned i = 106; i < NEURA_SHA256_STATE_SIZE; i++) {
        if (p[i] != 0) {
            return NEURA_TRAP_INVALID_STATE;
        }
    }
    for (unsigned i = 0; i < 8; i++) {
        ctx->h[i] = load_le32(p + 4 * i);
    }
    ctx->total = load_le64(p + 32);
    for (unsigned i = 0; i < 64; i++) {
        ctx->pending[i] = p[40 + i];
    }
    ctx->pending_length = p[104];
    ctx->finished = p[105];
    return NEURA_OK;
}

static void sha256_pack(const sha256_context* ctx, neura_state* state) {
    uint8_t* p = state->data;
    for (unsigned i = 0; i < 8; i++) {
        store_le32(p + 4 * i, ctx->h[i]);
    }
    store_le64(p + 32, ctx->total);
    for (unsigned i = 0; i < 64; i++) {
        /* Bytes past the pending ones are kept zero, so equal digests have
         * equal states. */
        p[40 + i] = i < ctx->pending_length ? ctx->pending[i] : 0;
    }
    p[104] = (uint8_t)ctx->pending_length;
    p[105] = (uint8_t)ctx->finished;
    for (unsigned i = 106; i < NEURA_SHA256_STATE_SIZE; i++) {
        p[i] = 0;
    }
}

/* Sha256.update: the pending block first, then whole blocks in place. The
 * byte count wraps modulo 2^64 where Neura's checked addition would trap;
 * no list reaches that length. */
static void sha256_add(sha256_context* ctx, const uint8_t* bytes, uint64_t count) {
    ctx->total += count;
    uint64_t i = 0;
    if (ctx->pending_length > 0) {
        while (i < count && ctx->pending_length < 64) {
            ctx->pending[ctx->pending_length++] = bytes[i++];
        }
        if (ctx->pending_length < 64) {
            return;
        }
        sha256_blocks(ctx->h, ctx->schedule, ctx->pending, 1);
        ctx->pending_length = 0;
    }
    if (count - i >= 64) {
        const uint64_t blocks = (count - i) / 64;
        sha256_blocks(ctx->h, ctx->schedule, bytes + i, blocks);
        i += blocks * 64;
    }
    while (i < count) {
        ctx->pending[ctx->pending_length++] = bytes[i++];
    }
}

/* Sha256.finish: 0x80, zeros to 56 mod 64, the bit count big-endian. */
static void sha256_end(sha256_context* ctx, uint8_t digest[32]) {
    ctx->finished = 1;
    uint64_t bits = ctx->total * 8u;
    uint8_t tail[128];
    unsigned length = ctx->pending_length;
    for (unsigned i = 0; i < length; i++) {
        tail[i] = ctx->pending[i];
    }
    ctx->pending_length = 0;
    tail[length++] = 0x80;
    while (length % 64 != 56) {
        tail[length++] = 0;
    }
    for (int shift = 56; shift >= 0; shift -= 8) {
        tail[length++] = (uint8_t)(bits >> shift);
    }
    sha256_blocks(ctx->h, ctx->schedule, tail, length / 64);
    wipe(tail, sizeof tail);
    for (unsigned i = 0; i < 8; i++) {
        digest[4 * i] = (uint8_t)(ctx->h[i] >> 24);
        digest[4 * i + 1] = (uint8_t)(ctx->h[i] >> 16);
        digest[4 * i + 2] = (uint8_t)(ctx->h[i] >> 8);
        digest[4 * i + 3] = (uint8_t)ctx->h[i];
    }
}

static int digest_fits(neura_out_bytes* out) {
    if (out->cap < 32) {
        out->len = 32;
        return 0;
    }
    return 1;
}

static void digest_write(neura_out_bytes* out, const uint8_t digest[32]) {
    for (unsigned i = 0; i < 32; i++) {
        out->data[i] = digest[i];
    }
    out->len = 32;
}

neura_status neura_k_digest_sha256(neura_bytes bytes, neura_out_bytes* out) {
    if (!digest_fits(out)) {
        return NEURA_NEED_CAPACITY;
    }
    sha256_context ctx;
    uint8_t digest[32];
    sha256_start(&ctx);
    sha256_add(&ctx, bytes.data, bytes.len);
    sha256_end(&ctx, digest);
    digest_write(out, digest);
    return NEURA_OK;
}

/* One of the two keyed hashes of RFC 2104: the key block with every byte
 * exclusive-or'd with `mask`, then the bytes. */
static void hmac_sha256_pass(const uint8_t key_block[64], uint8_t mask, const uint8_t* bytes, uint64_t count,
                             uint8_t digest[32]) {
    sha256_context ctx;
    uint8_t pad[64];
    for (unsigned i = 0; i < 64; i++) {
        pad[i] = (uint8_t)(key_block[i] ^ mask);
    }
    sha256_start(&ctx);
    sha256_add(&ctx, pad, 64);
    sha256_add(&ctx, bytes, count);
    sha256_end(&ctx, digest);
    wipe(pad, sizeof pad);
    wipe(&ctx, sizeof ctx);
}

/* HMAC-SHA-256 into out->data, which has room. Out of line, so that what the
 * compiler spills of the compression lies in this frame or below it. */
static NEURA_OUT_OF_LINE void hmac_sha256(neura_bytes key, neura_bytes message, neura_out_bytes* out) {
    uint8_t key_block[64] = {0};
    if (key.len > 64) {
        sha256_context ctx;
        sha256_start(&ctx);
        sha256_add(&ctx, key.data, key.len);
        sha256_end(&ctx, key_block);
        wipe(&ctx, sizeof ctx);
    } else {
        for (uint64_t i = 0; i < key.len; i++) {
            key_block[i] = key.data[i];
        }
    }
    uint8_t digest[32];
    hmac_sha256_pass(key_block, 0x36, message.data, message.len, digest);
    hmac_sha256_pass(key_block, 0x5c, digest, 32, digest);
    digest_write(out, digest);
    wipe(key_block, sizeof key_block);
    wipe(digest, sizeof digest);
}

/* Clears the stack the call before this one used, down to HMAC_STACK bytes:
 * the wipes above reach named variables, not the copies of message schedule
 * and state that the compiler spilled between rounds. */
static NEURA_OUT_OF_LINE NEURA_ON_THE_STACK void wipe_called_stack(void) {
    uint8_t frames[HMAC_STACK];
    wipe(frames, sizeof frames);
}

NEURA_CLEAR_REGISTERS neura_status neura_k_digest_hmac_sha256(neura_bytes key, neura_bytes message, neura_out_bytes* out) {
    if (!digest_fits(out)) {
        return NEURA_NEED_CAPACITY;
    }
    hmac_sha256(key, message, out);
    wipe_called_stack();
    return NEURA_OK;
}

neura_status neura_k_digest_sha256_state(neura_out_bytes* out) {
    if (out->cap < NEURA_SHA256_STATE_SIZE) {
        out->len = NEURA_SHA256_STATE_SIZE;
        return NEURA_NEED_CAPACITY;
    }
    sha256_context ctx;
    neura_state state = {out->data, NEURA_SHA256_STATE_SIZE};
    sha256_start(&ctx);
    sha256_pack(&ctx, &state);
    out->len = NEURA_SHA256_STATE_SIZE;
    return NEURA_OK;
}

neura_status neura_k_digest_sha256_init(neura_state* state) {
    if (state->len != NEURA_SHA256_STATE_SIZE) {
        return NEURA_TRAP_INVALID_STATE;
    }
    sha256_context ctx;
    sha256_start(&ctx);
    sha256_pack(&ctx, state);
    return NEURA_OK;
}

neura_status neura_k_digest_sha256_update(neura_state* state, neura_bytes bytes) {
    sha256_context ctx;
    neura_status status = sha256_unpack(state, &ctx);
    if (status != NEURA_OK) {
        return status;
    }
    if (ctx.finished) {
        return NEURA_TRAP_DIGEST_FINISHED;
    }
    sha256_add(&ctx, bytes.data, bytes.len);
    sha256_pack(&ctx, state);
    return NEURA_OK;
}

neura_status neura_k_digest_sha256_finish(neura_state* state, neura_out_bytes* out) {
    sha256_context ctx;
    neura_status status = sha256_unpack(state, &ctx);
    if (status != NEURA_OK) {
        return status;
    }
    if (ctx.finished) {
        return NEURA_TRAP_DIGEST_FINISHED;
    }
    if (!digest_fits(out)) {
        return NEURA_NEED_CAPACITY;
    }
    uint8_t digest[32];
    sha256_end(&ctx, digest);
    sha256_pack(&ctx, state);
    digest_write(out, digest);
    return NEURA_OK;
}

static const uint32_t crc32_table[256] = {
    0x00000000u, 0x77073096u, 0xEE0E612Cu, 0x990951BAu, 0x076DC419u, 0x706AF48Fu,
    0xE963A535u, 0x9E6495A3u, 0x0EDB8832u, 0x79DCB8A4u, 0xE0D5E91Eu, 0x97D2D988u,
    0x09B64C2Bu, 0x7EB17CBDu, 0xE7B82D07u, 0x90BF1D91u, 0x1DB71064u, 0x6AB020F2u,
    0xF3B97148u, 0x84BE41DEu, 0x1ADAD47Du, 0x6DDDE4EBu, 0xF4D4B551u, 0x83D385C7u,
    0x136C9856u, 0x646BA8C0u, 0xFD62F97Au, 0x8A65C9ECu, 0x14015C4Fu, 0x63066CD9u,
    0xFA0F3D63u, 0x8D080DF5u, 0x3B6E20C8u, 0x4C69105Eu, 0xD56041E4u, 0xA2677172u,
    0x3C03E4D1u, 0x4B04D447u, 0xD20D85FDu, 0xA50AB56Bu, 0x35B5A8FAu, 0x42B2986Cu,
    0xDBBBC9D6u, 0xACBCF940u, 0x32D86CE3u, 0x45DF5C75u, 0xDCD60DCFu, 0xABD13D59u,
    0x26D930ACu, 0x51DE003Au, 0xC8D75180u, 0xBFD06116u, 0x21B4F4B5u, 0x56B3C423u,
    0xCFBA9599u, 0xB8BDA50Fu, 0x2802B89Eu, 0x5F058808u, 0xC60CD9B2u, 0xB10BE924u,
    0x2F6F7C87u, 0x58684C11u, 0xC1611DABu, 0xB6662D3Du, 0x76DC4190u, 0x01DB7106u,
    0x98D220BCu, 0xEFD5102Au, 0x71B18589u, 0x06B6B51Fu, 0x9FBFE4A5u, 0xE8B8D433u,
    0x7807C9A2u, 0x0F00F934u, 0x9609A88Eu, 0xE10E9818u, 0x7F6A0DBBu, 0x086D3D2Du,
    0x91646C97u, 0xE6635C01u, 0x6B6B51F4u, 0x1C6C6162u, 0x856530D8u, 0xF262004Eu,
    0x6C0695EDu, 0x1B01A57Bu, 0x8208F4C1u, 0xF50FC457u, 0x65B0D9C6u, 0x12B7E950u,
    0x8BBEB8EAu, 0xFCB9887Cu, 0x62DD1DDFu, 0x15DA2D49u, 0x8CD37CF3u, 0xFBD44C65u,
    0x4DB26158u, 0x3AB551CEu, 0xA3BC0074u, 0xD4BB30E2u, 0x4ADFA541u, 0x3DD895D7u,
    0xA4D1C46Du, 0xD3D6F4FBu, 0x4369E96Au, 0x346ED9FCu, 0xAD678846u, 0xDA60B8D0u,
    0x44042D73u, 0x33031DE5u, 0xAA0A4C5Fu, 0xDD0D7CC9u, 0x5005713Cu, 0x270241AAu,
    0xBE0B1010u, 0xC90C2086u, 0x5768B525u, 0x206F85B3u, 0xB966D409u, 0xCE61E49Fu,
    0x5EDEF90Eu, 0x29D9C998u, 0xB0D09822u, 0xC7D7A8B4u, 0x59B33D17u, 0x2EB40D81u,
    0xB7BD5C3Bu, 0xC0BA6CADu, 0xEDB88320u, 0x9ABFB3B6u, 0x03B6E20Cu, 0x74B1D29Au,
    0xEAD54739u, 0x9DD277AFu, 0x04DB2615u, 0x73DC1683u, 0xE3630B12u, 0x94643B84u,
    0x0D6D6A3Eu, 0x7A6A5AA8u, 0xE40ECF0Bu, 0x9309FF9Du, 0x0A00AE27u, 0x7D079EB1u,
    0xF00F9344u, 0x8708A3D2u, 0x1E01F268u, 0x6906C2FEu, 0xF762575Du, 0x806567CBu,
    0x196C3671u, 0x6E6B06E7u, 0xFED41B76u, 0x89D32BE0u, 0x10DA7A5Au, 0x67DD4ACCu,
    0xF9B9DF6Fu, 0x8EBEEFF9u, 0x17B7BE43u, 0x60B08ED5u, 0xD6D6A3E8u, 0xA1D1937Eu,
    0x38D8C2C4u, 0x4FDFF252u, 0xD1BB67F1u, 0xA6BC5767u, 0x3FB506DDu, 0x48B2364Bu,
    0xD80D2BDAu, 0xAF0A1B4Cu, 0x36034AF6u, 0x41047A60u, 0xDF60EFC3u, 0xA867DF55u,
    0x316E8EEFu, 0x4669BE79u, 0xCB61B38Cu, 0xBC66831Au, 0x256FD2A0u, 0x5268E236u,
    0xCC0C7795u, 0xBB0B4703u, 0x220216B9u, 0x5505262Fu, 0xC5BA3BBEu, 0xB2BD0B28u,
    0x2BB45A92u, 0x5CB36A04u, 0xC2D7FFA7u, 0xB5D0CF31u, 0x2CD99E8Bu, 0x5BDEAE1Du,
    0x9B64C2B0u, 0xEC63F226u, 0x756AA39Cu, 0x026D930Au, 0x9C0906A9u, 0xEB0E363Fu,
    0x72076785u, 0x05005713u, 0x95BF4A82u, 0xE2B87A14u, 0x7BB12BAEu, 0x0CB61B38u,
    0x92D28E9Bu, 0xE5D5BE0Du, 0x7CDCEFB7u, 0x0BDBDF21u, 0x86D3D2D4u, 0xF1D4E242u,
    0x68DDB3F8u, 0x1FDA836Eu, 0x81BE16CDu, 0xF6B9265Bu, 0x6FB077E1u, 0x18B74777u,
    0x88085AE6u, 0xFF0F6A70u, 0x66063BCAu, 0x11010B5Cu, 0x8F659EFFu, 0xF862AE69u,
    0x616BFFD3u, 0x166CCF45u, 0xA00AE278u, 0xD70DD2EEu, 0x4E048354u, 0x3903B3C2u,
    0xA7672661u, 0xD06016F7u, 0x4969474Du, 0x3E6E77DBu, 0xAED16A4Au, 0xD9D65ADCu,
    0x40DF0B66u, 0x37D83BF0u, 0xA9BCAE53u, 0xDEBB9EC5u, 0x47B2CF7Fu, 0x30B5FFE9u,
    0xBDBDF21Cu, 0xCABAC28Au, 0x53B39330u, 0x24B4A3A6u, 0xBAD03605u, 0xCDD70693u,
    0x54DE5729u, 0x23D967BFu, 0xB3667A2Eu, 0xC4614AB8u, 0x5D681B02u, 0x2A6F2B94u,
    0xB40BBE37u, 0xC30C8EA1u, 0x5A05DF1Bu, 0x2D02EF8Du,
};

neura_u32 neura_k_digest_crc32_update(neura_u32 register_value, neura_bytes bytes) {
    uint32_t c = register_value;
    for (uint64_t i = 0; i < bytes.len; i++) {
        c = crc32_table[(c ^ bytes.data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c;
}

neura_u32 neura_k_digest_crc32(neura_bytes bytes) {
    return neura_k_digest_crc32_update(0xFFFFFFFFu, bytes) ^ 0xFFFFFFFFu;
}
