#include "tinypy/common/xxhash_config.h"

#if TINYPY_XXH_ARM64_SVE
/* Only these functions require SVE. Callers remain baseline ARM64. */
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("arch=armv8-a+sve"))), apply_to=function)
#else
#pragma GCC push_options
#pragma GCC target("arch=armv8-a+sve")
#endif

/* Clang's target attribute does not alter preprocessor feature macros. */
#ifndef __ARM_FEATURE_SVE
#define __ARM_FEATURE_SVE 1
#endif
#undef XXH_VECTOR
#define XXH_VECTOR XXH_SVE
#define XXH_INLINE_ALL
#include <xxhash.h>

XXH64_hash_t tinypy_xxh3_sve(const void* data, size_t size, XXH64_hash_t seed) {
    return XXH3_64bits_withSeed(data, size, seed);
}
XXH_errorcode tinypy_xxh3_sve_update(XXH3_state_t* state, const void* data, size_t size) {
    return XXH3_64bits_update(state, data, size);
}
XXH64_hash_t tinypy_xxh3_sve_digest(const XXH3_state_t* state) {
    return XXH3_64bits_digest(state);
}

#if defined(__clang__)
#pragma clang attribute pop
#else
#pragma GCC pop_options
#endif
#endif
