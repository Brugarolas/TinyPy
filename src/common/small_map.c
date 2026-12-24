#include "tinypy/common/small_map.h"

#include <limits.h>
#include <stdlib.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

/* Override both hooks together when compiling this translation unit.
 * The allocator must return storage aligned for max_align_t. By default,
 * TinyPy's (py_malloc may return NULL: the map then reports SMALL_MAP_OOM).
 */
#if !defined(SMALL_MAP_MALLOC) && !defined(SMALL_MAP_FREE)
#include "tinypy/tinypy.h"
#define SMALL_MAP_MALLOC py_malloc
#define SMALL_MAP_FREE py_free
#endif

#ifndef CLANK_ARCHITECTURE
#define CLANK_ARCHITECTURE ""
#endif
#define SM_STRINGIFY_IMPL(x) #x
#define SM_STRINGIFY(x) SM_STRINGIFY_IMPL(x)
#define SM_ARCH_STRING SM_STRINGIFY(CLANK_ARCHITECTURE)
#define SM_ARCH_IS(name) (strcmp(SM_ARCH_STRING, #name) == 0 || \
                          strcmp(SM_ARCH_STRING, "\"" #name "\"") == 0)

#ifndef CLANK_CPU_X86_AES
#define CLANK_CPU_X86_AES false
#endif
#ifndef CLANK_CPU_X86_AVX2
#define CLANK_CPU_X86_AVX2 false
#endif
#ifndef CLANK_CPU_ARM_AES
#define CLANK_CPU_ARM_AES false
#endif
#ifndef CLANK_CPU_ARM_NEON
#define CLANK_CPU_ARM_NEON true
#endif
#ifndef CLANK_CPU_ARM_SVE2
#define CLANK_CPU_ARM_SVE2 false
#endif

/* C's preprocessor cannot compare string literals. Compiler target macros
 * protect the architecture-specific headers; the Clank architecture string
 * gates actual use of those backends. Optimizing compilers fold the strcmp.
 */
#if defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64)
#define SM_X86 1
#else
#define SM_X86 0
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
#define SM_ARM 1
#else
#define SM_ARM 0
#endif

#define SM_X86_AES (SM_X86 && CLANK_CPU_X86_AES)
#define SM_AVX2 (SM_X86 && CLANK_CPU_X86_AVX2)
/* SSE2 is a baseline feature of x86-64. */
#define SM_SSE2 SM_X86
#define SM_ARM_AES (SM_ARM && CLANK_CPU_ARM_AES)
#define SM_NEON (SM_ARM && CLANK_CPU_ARM_NEON)
#define SM_SVE2 (SM_ARM && CLANK_CPU_ARM_SVE2)

#if SM_X86_AES || SM_AVX2 || SM_SSE2
#include <immintrin.h>
#endif
#if SM_ARM_AES || SM_NEON
#include <arm_neon.h>
#endif
#if SM_SVE2
#include <arm_sve.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
#define SM_TARGET_AES __attribute__((target("aes,sse2")))
#define SM_TARGET_AVX2 __attribute__((target("avx2")))
#define SM_TARGET_ARM_AES __attribute__((target("+aes")))
#define SM_TARGET_SVE2 __attribute__((target("+sve2")))
#else
#define SM_TARGET_AES
#define SM_TARGET_AVX2
#define SM_TARGET_ARM_AES
#define SM_TARGET_SVE2
#endif

_Static_assert(CHAR_BIT == 8, "SmallMap requires eight-bit bytes");

#define SM_EMPTY UINT8_C(0x80)
#define SM_DELETED UINT8_C(0xff)
#define SM_NONE SIZE_MAX
#define SM_HEAP_GROUP 16u
#define SM_MIN_SLOTS 8u

/* -------------------------- Seeded hashing -------------------------- */

SMALL_MAP_INLINE uint64_t sm_mix64(uint64_t x)
{
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

/* No syscalls, allocations or shared atomic counter. The address and TLS
 * sequence vary the internal seeds but are not cryptographic entropy.
 */
static uint64_t sm_new_seed(void)
{
#if defined(_MSC_VER) && !defined(__clang__)
    static __declspec(thread) uint64_t sequence;
#else
    static _Thread_local uint64_t sequence;
#endif
    sequence += UINT64_C(0x9e3779b97f4a7c15);
    uint64_t seed = sm_mix64(sequence ^ (uint64_t)(uintptr_t)&sequence);
    return seed ? seed : UINT64_C(0x6a09e667f3bcc909);
}

SMALL_MAP_INLINE void sm_ensure_seed(small_map_core *map)
{
    if (!map->seed) map->seed = sm_new_seed();
}

SMALL_MAP_INLINE uint64_t sm_scalar_hash(const uint8_t *p, size_t n,
                                         uint64_t seed)
{
    uint64_t h = seed ^ ((uint64_t)n * UINT64_C(0x9e3779b97f4a7c15));
    while (n >= 8) {
        uint64_t word;
        memcpy(&word, p, 8);
        h ^= word;
        h *= UINT64_C(0xd6e8feb86659fd93);
        h ^= h >> 32;
        p += 8;
        n -= 8;
    }
    if (n) {
        uint64_t tail = 0;
        memcpy(&tail, p, n);
        h ^= tail;
    }
    return sm_mix64(h);
}

/* One-shot adaptation of the Rust four-lane AES hash. Short inputs use one
 * lane; independent 64-byte stripes expose instruction-level parallelism.
 * ARM and x86 deliberately do not share hash outputs.
 */
#if SM_X86_AES
typedef __m128i sm_aes_vec;
#define SM_AES_ATTR SM_TARGET_AES
SMALL_MAP_INLINE SM_AES_ATTR sm_aes_vec sm_aes_pair(uint64_t lo, uint64_t hi)
{
    uint64_t lanes[2] = { lo, hi };
    return _mm_loadu_si128((const __m128i *)(const void *)lanes);
}
SMALL_MAP_INLINE SM_AES_ATTR sm_aes_vec sm_aes_load(const uint8_t *p)
{ return _mm_loadu_si128((const __m128i *)(const void *)p); }
SMALL_MAP_INLINE SM_AES_ATTR sm_aes_vec sm_aes_round(sm_aes_vec a, sm_aes_vec b)
{ return _mm_aesenc_si128(a, b); }
SMALL_MAP_INLINE SM_AES_ATTR sm_aes_vec sm_aes_last(sm_aes_vec a, sm_aes_vec b)
{ return _mm_aesenclast_si128(a, b); }
SMALL_MAP_INLINE SM_AES_ATTR sm_aes_vec sm_aes_xor(sm_aes_vec a, sm_aes_vec b)
{ return _mm_xor_si128(a, b); }
SMALL_MAP_INLINE SM_AES_ATTR uint64_t sm_aes_fold(sm_aes_vec a)
{ return (uint64_t)_mm_cvtsi128_si64(_mm_xor_si128(a, _mm_srli_si128(a, 8))); }
#elif SM_ARM_AES
typedef uint8x16_t sm_aes_vec;
#define SM_AES_ATTR SM_TARGET_ARM_AES
SMALL_MAP_INLINE SM_AES_ATTR sm_aes_vec sm_aes_pair(uint64_t lo, uint64_t hi)
{
    uint64_t lanes[2] = { lo, hi };
    return vreinterpretq_u8_u64(vld1q_u64(lanes));
}
SMALL_MAP_INLINE SM_AES_ATTR sm_aes_vec sm_aes_load(const uint8_t *p)
{ return vld1q_u8(p); }
SMALL_MAP_INLINE SM_AES_ATTR sm_aes_vec sm_aes_round(sm_aes_vec a, sm_aes_vec b)
{ return vaesmcq_u8(vaeseq_u8(a, b)); }
SMALL_MAP_INLINE SM_AES_ATTR sm_aes_vec sm_aes_last(sm_aes_vec a, sm_aes_vec b)
{ return vaeseq_u8(a, b); }
SMALL_MAP_INLINE SM_AES_ATTR sm_aes_vec sm_aes_xor(sm_aes_vec a, sm_aes_vec b)
{ return veorq_u8(a, b); }
SMALL_MAP_INLINE SM_AES_ATTR uint64_t sm_aes_fold(sm_aes_vec a)
{
    uint64x2_t lanes = vreinterpretq_u64_u8(a);
    return vgetq_lane_u64(lanes, 0) ^ vgetq_lane_u64(lanes, 1);
}
#endif

#if SM_X86_AES || SM_ARM_AES
static SM_AES_ATTR uint64_t sm_aes_hash(const uint8_t *p, size_t n,
                                        uint64_t seed)
{
    const size_t total = n;
    const uint64_t k1 = seed ^ UINT64_C(0xa0761d6478bd642f);
    sm_aes_vec a = sm_aes_pair(k1, seed);

    if (n >= 16) {
        if (n < 32) {
            a = sm_aes_round(a, sm_aes_load(p));
            p += 16;
            n -= 16;
        } else {
            sm_aes_vec b = sm_aes_pair(k1 ^ UINT64_C(0x13198a2e03707344),
                                       seed ^ UINT64_C(0x243f6a8885a308d3));
            sm_aes_vec c = sm_aes_pair(k1 ^ UINT64_C(0x082efa98ec4e6c89),
                                       seed ^ UINT64_C(0xa4093822299f31d0));
            sm_aes_vec d = sm_aes_pair(k1 ^ UINT64_C(0xbe5466cf34e90c6c),
                                       seed ^ UINT64_C(0x452821e638d01377));
            bool full_stripe = n >= 64;
            while (n >= 64) {
                a = sm_aes_round(a, sm_aes_load(p));
                b = sm_aes_round(b, sm_aes_load(p + 16));
                c = sm_aes_round(c, sm_aes_load(p + 32));
                d = sm_aes_round(d, sm_aes_load(p + 48));
                p += 64;
                n -= 64;
            }
            unsigned remaining_blocks = (unsigned)(n / 16);
            if (remaining_blocks >= 1) a = sm_aes_round(a, sm_aes_load(p));
            if (remaining_blocks >= 2) b = sm_aes_round(b, sm_aes_load(p + 16));
            if (remaining_blocks >= 3) c = sm_aes_round(c, sm_aes_load(p + 32));
            p += (size_t)remaining_blocks * 16;
            n %= 16;
            /* Initially n >= 32, so lane b was necessarily used. */
            a = sm_aes_round(a, b);
            if (full_stripe || remaining_blocks >= 3) a = sm_aes_round(a, c);
            if (full_stripe) a = sm_aes_round(a, d);
        }
    }

    if (n) {
        uint8_t tail[16] = { 0 };
        memcpy(tail, p, n);
        a = sm_aes_round(a, sm_aes_load(tail));
    }

    a = sm_aes_xor(a, sm_aes_pair((uint64_t)total, ~(uint64_t)total));
    const sm_aes_vec final = sm_aes_pair(UINT64_C(0xe43d7a0656954b6c),
                                         UINT64_C(0x8e51ef21fabb4522));
    a = sm_aes_round(a, final);
    a = sm_aes_round(a, final);
    return sm_aes_fold(sm_aes_last(a, final));
}
#endif

/* Keys of one machine word or less (names, pointers, ints, a pair of
 * 32-bit coordinates) are most of the maps: one folded 64x64->128 multiply
 * instead of the block hash, which spends four AES rounds on eight bytes.
 */
SMALL_MAP_INLINE uint64_t sm_word_hash(const uint8_t *p, size_t n, uint64_t seed)
{
    uint64_t word = 0;
    if (n == 8) {
        memcpy(&word, p, 8);
    } else if (n == 4) {
        uint32_t half;
        memcpy(&half, p, 4);
        word = half;
    } else {
        memcpy(&word, p, n);
    }
    const uint64_t a = word ^ UINT64_C(0x9e3779b97f4a7c15);
    const uint64_t b = seed ^ UINT64_C(0xa0761d6478bd642f) ^ ((uint64_t)n << 56);
#if defined(__SIZEOF_INT128__)
    const unsigned __int128 product = (unsigned __int128)a * b;
    return (uint64_t)product ^ (uint64_t)(product >> 64);
#elif defined(_MSC_VER) && defined(_M_X64)
    uint64_t high;
    const uint64_t low = _umul128(a, b, &high);
    return low ^ high;
#elif defined(_MSC_VER) && defined(_M_ARM64)
    return (a * b) ^ __umulh(a, b);
#else
    return sm_mix64(a ^ sm_mix64(b));
#endif
}

uint64_t small_map_hash_bytes(const void *data, size_t size, uint64_t seed)
{
    const uint8_t *p = data;
    if (size <= 8) return sm_word_hash(p, size, seed);
#if SM_X86_AES
    if (SM_ARCH_IS(x86_64))
        return sm_aes_hash(p, size, seed);
#elif SM_ARM_AES
    if (SM_ARCH_IS(arm64))
        return sm_aes_hash(p, size, seed);
#endif
    return sm_scalar_hash(p, size, seed);
}

SMALL_MAP_INLINE uint64_t sm_hash(const small_map_core *map,
                                  const small_map_layout *layout,
                                  const void *key)
{
    return layout->hash ? layout->hash(key, map->seed)
                        : small_map_hash_bytes(key, layout->key_size, map->seed);
}

/* Key equality inside this file, where the key size is not a compile-time
 * constant as it is in the typed wrappers: word keys skip the memcmp call.
 */
SMALL_MAP_INLINE bool sm_equal(const small_map_layout *layout,
                               const void *a, const void *b)
{
    if (layout->equal) return layout->equal(a, b);
    if (layout->key_size == 8) {
        uint64_t x, y;
        memcpy(&x, a, 8);
        memcpy(&y, b, 8);
        return x == y;
    }
    return memcmp(a, b, layout->key_size) == 0;
}

/* ---------------------- Fingerprint matching ---------------------- */

/* Exact SWAR equality, unlike the usual zero-byte test (whose borrow can
 * create false matches). The high bit of each matching byte is then packed.
 */
SMALL_MAP_INLINE uint64_t sm_load_le64(const uint8_t *p)
{
    uint64_t x;
    memcpy(&x, p, 8);
    const uint16_t one = 1;
    if (*(const unsigned char *)&one == 0) {
        x = ((x & UINT64_C(0x00ff00ff00ff00ff)) << 8) |
            ((x >> 8) & UINT64_C(0x00ff00ff00ff00ff));
        x = ((x & UINT64_C(0x0000ffff0000ffff)) << 16) |
            ((x >> 16) & UINT64_C(0x0000ffff0000ffff));
        x = (x << 32) | (x >> 32);
    }
    return x;
}

SMALL_MAP_INLINE uint32_t sm_pack8(uint64_t x)
{
    return (uint32_t)(((x & UINT64_C(0x8080808080808080)) *
                       UINT64_C(0x0002040810204081)) >> 56);
}

SMALL_MAP_INLINE uint32_t sm_match_scalar(const uint8_t *ctrl, size_t n,
                                           uint8_t tag)
{
    uint32_t mask = 0;
    size_t i = 0;
    const uint64_t repeated = UINT64_C(0x0101010101010101) * tag;
    while (n - i >= 8) {
        uint64_t x = sm_load_le64(ctrl + i) ^ repeated;
        uint64_t high = ~(((x & UINT64_C(0x7f7f7f7f7f7f7f7f)) +
                           UINT64_C(0x7f7f7f7f7f7f7f7f)) | x);
        mask |= sm_pack8(high) << i;
        i += 8;
    }
    for (; i < n; ++i)
        if (ctrl[i] == tag) mask |= UINT32_C(1) << i;
    return mask;
}

#if SM_AVX2
static SM_TARGET_AVX2 uint32_t sm_match_avx2(const uint8_t *ctrl, uint8_t tag)
{
    __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)ctrl);
    return (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v,
                                             _mm256_set1_epi8((char)tag)));
}
#endif

#if SM_SSE2
SMALL_MAP_INLINE uint32_t sm_match_sse2(const uint8_t *ctrl, uint8_t tag)
{
    __m128i v = _mm_loadu_si128((const __m128i *)(const void *)ctrl);
    return (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(v,
                                           _mm_set1_epi8((char)tag)));
}
#endif

#if SM_NEON
SMALL_MAP_INLINE uint32_t sm_match_neon16(const uint8_t *ctrl, uint8_t tag)
{
    uint8_t bytes[16];
    vst1q_u8(bytes, vceqq_u8(vld1q_u8(ctrl), vdupq_n_u8(tag)));
    return sm_pack8(sm_load_le64(bytes)) |
           (sm_pack8(sm_load_le64(bytes + 8)) << 8);
}
SMALL_MAP_INLINE uint32_t sm_match_neon8(const uint8_t *ctrl, uint8_t tag)
{
    uint8_t bytes[8];
    vst1_u8(bytes, vceq_u8(vld1_u8(ctrl), vdup_n_u8(tag)));
    return sm_pack8(sm_load_le64(bytes));
}
#endif

#if SM_SVE2
/* Predicated, vector-length-agnostic loads: never read past n, even for
 * physical vector lengths above or below the 32-byte logical group.
 */
SMALL_MAP_INLINE SM_TARGET_SVE2 uint32_t sm_match_sve2(const uint8_t *ctrl, size_t n,
                                        uint8_t tag)
{
    uint8_t bytes[32] = { 0 };
    size_t width = svcntb();
    for (size_t i = 0; i < n; i += width) {
        svbool_t pg = svwhilelt_b8_u64((uint64_t)i, (uint64_t)n);
        svuint8_t v = svld1_u8(pg, ctrl + i);
        svbool_t match = svcmpeq_n_u8(pg, v, tag);
        if (svptest_any(pg, match))
            svst1_u8(pg, bytes + i, svdup_n_u8_z(match, 0x80));
    }
    return sm_pack8(sm_load_le64(bytes)) |
           (sm_pack8(sm_load_le64(bytes + 8)) << 8) |
           (sm_pack8(sm_load_le64(bytes + 16)) << 16) |
           (sm_pack8(sm_load_le64(bytes + 24)) << 24);
}
#endif

/* n <= 32. All loads are within the initialized, live control range. */
SMALL_MAP_INLINE uint32_t sm_match(const uint8_t *ctrl, size_t n, uint8_t tag)
{
    uint32_t result = 0;
    size_t i = 0;
#if SM_AVX2
    if (n == 32 && SM_ARCH_IS(x86_64))
        return sm_match_avx2(ctrl, tag);
#endif
#if SM_SSE2
    if (SM_ARCH_IS(x86_64)) {
        while (n - i >= 16) {
            result |= sm_match_sse2(ctrl + i, tag) << i;
            i += 16;
        }
    }
#endif
#if SM_SVE2
    if (n >= 16 && SM_ARCH_IS(arm64))
        return sm_match_sve2(ctrl, n, tag);
#endif
#if SM_NEON
    if (SM_ARCH_IS(arm64)) {
        while (n - i >= 16) {
            result |= sm_match_neon16(ctrl + i, tag) << i;
            i += 16;
        }
        if (n - i >= 8) {
            result |= sm_match_neon8(ctrl + i, tag) << i;
            i += 8;
        }
    }
#endif
    /* Avoid shifting a 32-bit value by 32 on a complete SIMD group. */
    if (i < n) result |= sm_match_scalar(ctrl + i, n - i, tag) << i;
    return result;
}

SMALL_MAP_INLINE unsigned sm_ctz(uint32_t x)
{
#if defined(__GNUC__) || defined(__clang__)
    return (unsigned)__builtin_ctz(x);
#elif defined(_MSC_VER)
    unsigned long index;
    _BitScanForward(&index, x);
    return (unsigned)index;
#else
    unsigned i = 0;
    while (!(x & 1u)) { x >>= 1; ++i; }
    return i;
#endif
}

SMALL_MAP_INLINE uint8_t sm_inline_tag(uint64_t hash)
{ return (uint8_t)(hash >> 56); }

SMALL_MAP_INLINE uint8_t sm_heap_tag(uint64_t hash)
{ return (uint8_t)(hash >> 57); }

/* -------------------------- Entry storage -------------------------- */

struct small_map_heap {
    size_t slots;
    size_t used; /* Full entries + tombstones. */
    uint8_t ctrl[];
};

SMALL_MAP_INLINE size_t sm_load_limit(size_t slots)
{ return slots - slots / 8; } /* 87.5%, with at least one empty bucket. */

SMALL_MAP_INLINE size_t sm_heap_offset(size_t slots)
{
    const size_t align = _Alignof(max_align_t);
    const size_t end = sizeof(struct small_map_heap) + slots;
    return end + (align - end % align) % align;
}

SMALL_MAP_INLINE uint8_t *sm_heap_entries(struct small_map_heap *heap)
{ return (uint8_t *)heap + sm_heap_offset(heap->slots); }

SMALL_MAP_INLINE const uint8_t *sm_heap_entries_const(const struct small_map_heap *heap)
{ return (const uint8_t *)heap + sm_heap_offset(heap->slots); }

SMALL_MAP_INLINE const uint8_t *sm_entry(const void *entries,
                                        const small_map_layout *layout, size_t i)
{ return (const uint8_t *)entries + i * layout->stride; }

SMALL_MAP_INLINE uint8_t *sm_entry_mut(void *entries,
                                       const small_map_layout *layout, size_t i)
{ return (uint8_t *)entries + i * layout->stride; }

static struct small_map_heap *sm_allocate(const small_map_layout *layout,
                                         size_t slots)
{
    /* Check every addition/multiplication before computing allocation size. */
    if (slots > SIZE_MAX - sizeof(struct small_map_heap) -
                           (_Alignof(max_align_t) - 1)) return NULL;
    const size_t offset = sm_heap_offset(slots);
    if (slots > (SIZE_MAX - offset) / layout->stride) return NULL;
    struct small_map_heap *heap = SMALL_MAP_MALLOC(offset + slots * layout->stride);
    if (!heap) return NULL;
    heap->slots = slots;
    heap->used = 0;
    memset(heap->ctrl, SM_EMPTY, slots);
    return heap;
}

static size_t sm_slots_for(size_t total)
{
    size_t slots = SM_MIN_SLOTS;
    while (total > sm_load_limit(slots)) {
        if (slots > SIZE_MAX / 2) return 0;
        slots *= 2;
    }
    return slots;
}

/* Probe groups in triangular order over a power-of-two group count. All
 * control bytes in each group are checked before considering an empty slot.
 * Tombstones do not terminate a lookup. On insertion, remember the earliest
 * tombstone but continue searching for an existing equal key.
 */
typedef struct sm_probe_result {
    size_t found;
    size_t insert;
} sm_probe_result;

static sm_probe_result sm_probe(const struct small_map_heap *heap,
                                 const small_map_layout *layout,
                                 const void *key, uint64_t hash, bool inserting)
{
    const size_t width = heap->slots < SM_HEAP_GROUP ? heap->slots : SM_HEAP_GROUP;
    const size_t groups = heap->slots / width;
    size_t group = (size_t)hash & (groups - 1);
    const uint8_t tag = sm_heap_tag(hash);
    const uint8_t *entries = sm_heap_entries_const(heap);
    size_t tombstone = SM_NONE;
    for (size_t step = 0; step < groups; ++step) {
        const size_t base = group * width;
        const uint8_t *ctrl = heap->ctrl + base;
        uint32_t matches = sm_match(ctrl, width, tag);
        while (matches) {
            size_t i = base + sm_ctz(matches);
            if (sm_equal(layout, sm_entry(entries, layout, i), key))
                return (sm_probe_result){ i, SM_NONE };
            matches &= matches - 1;
        }
        if (inserting && tombstone == SM_NONE) {
            uint32_t deleted = sm_match(ctrl, width, SM_DELETED);
            if (deleted) tombstone = base + sm_ctz(deleted);
        }
        uint32_t empty = sm_match(ctrl, width, SM_EMPTY);
        if (empty)
            return (sm_probe_result){ SM_NONE, !inserting ? SM_NONE :
                (tombstone != SM_NONE ? tombstone : base + sm_ctz(empty)) };
        group = (group + step + 1) & (groups - 1);
    }
    return (sm_probe_result){ SM_NONE, tombstone };
}

/* Insert a known-unique entry into a fresh/grown table. No equality checks. */
static void sm_place_unique(struct small_map_heap *heap,
                            const small_map_layout *layout,
                            const void *entry, uint64_t hash)
{
    const size_t width = heap->slots < SM_HEAP_GROUP ? heap->slots : SM_HEAP_GROUP;
    const size_t groups = heap->slots / width;
    size_t group = (size_t)hash & (groups - 1);
    for (size_t step = 0;; ++step) {
        size_t base = group * width;
        uint32_t empty = sm_match(heap->ctrl + base, width, SM_EMPTY);
        if (empty) {
            size_t i = base + sm_ctz(empty);
            memcpy(sm_entry_mut(sm_heap_entries(heap), layout, i), entry,
                   layout->stride);
            heap->ctrl[i] = sm_heap_tag(hash);
            ++heap->used;
            return;
        }
        group = (group + step + 1) & (groups - 1);
    }
}

static bool sm_rebuild(small_map_core *map, const small_map_layout *layout,
                        const void *inline_entries, size_t slots)
{
    struct small_map_heap *next = sm_allocate(layout, slots);
    if (!next) return false;
    sm_ensure_seed(map);
    struct small_map_heap *old = map->heap;
    if (old) {
        const uint8_t *entries = sm_heap_entries_const(old);
        for (size_t i = 0; i < old->slots; ++i) {
            if (old->ctrl[i] < SM_EMPTY) {
                const void *e = sm_entry(entries, layout, i);
                sm_place_unique(next, layout, e, sm_hash(map, layout, e));
            }
        }
        SMALL_MAP_FREE(old);
    } else {
        for (size_t i = 0; i < map->len; ++i) {
            const void *e = sm_entry(inline_entries, layout, i);
            sm_place_unique(next, layout, e, sm_hash(map, layout, e));
        }
    }
    map->heap = next;
    return true;
}

/* --------------------------- Inline map --------------------------- */

void small_map__init_tags(small_map_core *map, const small_map_layout *layout,
                          const void *entries, uint8_t *ctrl)
{
    sm_ensure_seed(map);
    for (size_t i = 0; i < map->len; ++i)
        ctrl[i] = sm_inline_tag(sm_hash(map, layout, sm_entry(entries, layout, i)));
}

static size_t sm_find_inline(const small_map_core *map,
                             const small_map_layout *layout, const void *entries,
                             const uint8_t *ctrl, const void *key,
                             uint64_t *hash, bool *hashed)
{
    if (map->len < layout->linear_threshold) {
        for (size_t i = 0; i < map->len; ++i)
            if (sm_equal(layout, sm_entry(entries, layout, i), key))
                return i;
        return SM_NONE;
    }
    *hash = sm_hash(map, layout, key);
    *hashed = true;
    const uint8_t tag = sm_inline_tag(*hash);
    size_t base = 0;
    while (base < map->len) {
        size_t n = map->len - base;
        if (n > 32) n = 32;
        uint32_t matches = sm_match(ctrl + base, n, tag);
        while (matches) {
            size_t i = base + sm_ctz(matches);
            if (sm_equal(layout, sm_entry(entries, layout, i), key))
                return i;
            matches &= matches - 1;
        }
        base += n;
    }
    return SM_NONE;
}

const void *small_map__find(const small_map_core *map,
                            const small_map_layout *layout,
                            const void *entries, const uint8_t *ctrl,
                            const void *key)
{
    if (map->heap) {
        uint64_t hash = sm_hash(map, layout, key);
        size_t i = sm_probe(map->heap, layout, key, hash, false).found;
        return i == SM_NONE ? NULL :
            sm_entry(sm_heap_entries_const(map->heap), layout, i);
    }
    uint64_t hash = 0;
    bool hashed = false;
    size_t i = sm_find_inline(map, layout, entries, ctrl, key, &hash, &hashed);
    return i == SM_NONE ? NULL : sm_entry(entries, layout, i);
}

SMALL_MAP_INLINE void sm_update(const small_map_layout *layout, uint8_t *dst,
                                const uint8_t *src, void *old_value)
{
    dst += layout->value_offset;
    src += layout->value_offset;
    if (old_value) memcpy(old_value, dst, layout->value_size);
    memcpy(dst, src, layout->value_size);
}

small_map_result small_map__insert(small_map_core *map,
                                  const small_map_layout *layout,
                                  void *entries, uint8_t *ctrl,
                                  const void *entry, void *old_value)
{
    uint64_t hash = 0;
    bool hashed = false;
    if (!map->heap) {
        size_t i = sm_find_inline(map, layout, entries, ctrl, entry, &hash, &hashed);
        if (i != SM_NONE) {
            sm_update(layout, sm_entry_mut(entries, layout, i), entry, old_value);
            return SMALL_MAP_UPDATED;
        }
        if (map->len < layout->inline_capacity) {
            memcpy(sm_entry_mut(entries, layout, map->len), entry, layout->stride);
            if (hashed) ctrl[map->len] = sm_inline_tag(hash);
            ++map->len;
            if (!hashed && map->len == layout->linear_threshold)
                small_map__init_tags(map, layout, entries, ctrl);
            return SMALL_MAP_INSERTED;
        }
        if (map->len == SIZE_MAX) return SMALL_MAP_OOM;
        size_t target = map->len + 1;
        if (map->len / 2 <= SIZE_MAX - target) target += map->len / 2;
        size_t slots = sm_slots_for(target);
        if (!slots || !sm_rebuild(map, layout, entries, slots)) return SMALL_MAP_OOM;
        if (!hashed) hash = sm_hash(map, layout, entry);
        sm_place_unique(map->heap, layout, entry, hash);
        ++map->len;
        return SMALL_MAP_INSERTED;
    }

    struct small_map_heap *heap = map->heap;
    hash = sm_hash(map, layout, entry);
    sm_probe_result probe = sm_probe(heap, layout, entry, hash, true);
    if (probe.found != SM_NONE) {
        sm_update(layout, sm_entry_mut(sm_heap_entries(heap), layout, probe.found),
                  entry, old_value);
        return SMALL_MAP_UPDATED;
    }

    if (probe.insert == SM_NONE ||
        (heap->ctrl[probe.insert] == SM_EMPTY &&
         heap->used >= sm_load_limit(heap->slots))) {
        size_t slots = heap->slots;
        if (map->len >= sm_load_limit(slots)) {
            if (slots > SIZE_MAX / 2) return SMALL_MAP_OOM;
            slots *= 2;
        }
        /* Same-size rebuild purges tombstones; otherwise grow. */
        if (!sm_rebuild(map, layout, entries, slots)) return SMALL_MAP_OOM;
        sm_place_unique(map->heap, layout, entry, hash);
    } else {
        size_t i = probe.insert;
        memcpy(sm_entry_mut(sm_heap_entries(heap), layout, i), entry, layout->stride);
        if (heap->ctrl[i] == SM_EMPTY) ++heap->used;
        heap->ctrl[i] = sm_heap_tag(hash);
    }
    ++map->len;
    return SMALL_MAP_INSERTED;
}

bool small_map__remove(small_map_core *map, const small_map_layout *layout,
                       void *entries, uint8_t *ctrl, const void *key,
                       void *old_key, void *old_value)
{
    struct small_map_heap *heap = map->heap;
    size_t i;
    if (heap) {
        i = sm_probe(heap, layout, key, sm_hash(map, layout, key), false).found;
        if (i == SM_NONE) return false;
        entries = sm_heap_entries(heap);
    } else {
        uint64_t hash = 0;
        bool hashed = false;
        i = sm_find_inline(map, layout, entries, ctrl, key, &hash, &hashed);
        if (i == SM_NONE) return false;
    }

    uint8_t *e = sm_entry_mut(entries, layout, i);
    if (old_key) memcpy(old_key, e, layout->key_size);
    if (old_value) memcpy(old_value, e + layout->value_offset, layout->value_size);

    size_t last = --map->len;
    if (heap) {
        /* If the group already contains an empty slot, no probe sequence
         * needs to pass it. This deletion may therefore create another empty
         * slot without breaking lookup. Otherwise preserve a tombstone.
         */
        size_t width = heap->slots < SM_HEAP_GROUP ? heap->slots : SM_HEAP_GROUP;
        size_t base = i & ~(width - 1);
        if (sm_match(heap->ctrl + base, width, SM_EMPTY)) {
            heap->ctrl[i] = SM_EMPTY;
            --heap->used;
        } else {
            heap->ctrl[i] = SM_DELETED;
        }
        if (!map->len) {
            memset(heap->ctrl, SM_EMPTY, heap->slots);
            heap->used = 0;
        }
    } else if (i != last) {
        memcpy(e, sm_entry(entries, layout, last), layout->stride);
        if (last >= layout->linear_threshold)
            ctrl[i] = ctrl[last];
    }
    return true;
}

bool small_map__reserve(small_map_core *map, const small_map_layout *layout,
                        const void *entries, size_t total)
{
    if (total <= small_map__capacity(map, layout)) return true;
    size_t slots = sm_slots_for(total);
    if (!slots) return false;
    /* Reserve promises growth without a further allocation, so purge
     * tombstones if necessary, without shrinking an existing heap. */
    if (map->heap && slots < map->heap->slots) slots = map->heap->slots;
    return sm_rebuild(map, layout, entries, slots);
}

bool small_map__shrink_inline(small_map_core *map, const small_map_layout *layout,
                              void *entries, uint8_t *ctrl)
{
    struct small_map_heap *heap = map->heap;
    if (!heap) return true;
    if (map->len > layout->inline_capacity) return false;
    const void *src = sm_heap_entries_const(heap);
    size_t j = 0;
    for (size_t i = 0; i < heap->slots; ++i) {
        if (heap->ctrl[i] < SM_EMPTY) {
            memcpy(sm_entry_mut(entries, layout, j), sm_entry(src, layout, i),
                   layout->stride);
            ++j;
        }
    }
    SMALL_MAP_FREE(heap);
    map->heap = NULL;
    if (map->len >= layout->linear_threshold)
        small_map__init_tags(map, layout, entries, ctrl);
    return true;
}

size_t small_map__capacity(const small_map_core *map, const small_map_layout *layout)
{
    return map->heap ? map->len + (sm_load_limit(map->heap->slots) -
                                    map->heap->used)
                     : layout->inline_capacity;
}

void small_map__clear(small_map_core *map)
{
    map->len = 0;
    if (map->heap) {
        memset(map->heap->ctrl, SM_EMPTY, map->heap->slots);
        map->heap->used = 0;
    }
}

void small_map__destroy(small_map_core *map)
{
    if (map->heap) SMALL_MAP_FREE(map->heap);
    map->heap = NULL;
    map->len = 0;
    map->seed = 0;
}

const void *small_map__next(const small_map_core *map,
                            const small_map_layout *layout,
                            const void *entries, size_t *cursor)
{
    if (!map->heap) {
        if (*cursor >= map->len) return NULL;
        return sm_entry(entries, layout, (*cursor)++);
    }
    const struct small_map_heap *heap = map->heap;
    while (*cursor < heap->slots) {
        size_t i = (*cursor)++;
        if (heap->ctrl[i] < SM_EMPTY)
            return sm_entry(sm_heap_entries_const(heap), layout, i);
    }
    return NULL;
}
