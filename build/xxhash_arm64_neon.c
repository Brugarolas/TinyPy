#if defined(__aarch64__) || defined(_M_ARM64)
/* Constrain the implementation to baseline NEON, even on an SVE host. */
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("arch=armv8-a+simd"))), apply_to=function)
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC target("arch=armv8-a+simd")
#endif

#undef XXH_VECTOR
#define XXH_VECTOR XXH_NEON
#define XXH_INLINE_ALL
#include <xxhash.h>

XXH64_hash_t tinypy_xxh3_neon(const void* data, size_t size, XXH64_hash_t seed) {
    return XXH3_64bits_withSeed(data, size, seed);
}
XXH_errorcode tinypy_xxh3_neon_update(XXH3_state_t* state, const void* data, size_t size) {
    return XXH3_64bits_update(state, data, size);
}
XXH64_hash_t tinypy_xxh3_neon_digest(const XXH3_state_t* state) {
    return XXH3_64bits_digest(state);
}

#if defined(__clang__)
#pragma clang attribute pop
#elif defined(__GNUC__)
#pragma GCC pop_options
#endif
#endif
