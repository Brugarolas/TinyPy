/* Genuine scalar fallback on ARM64: prevent the optimizer from introducing
 * NEON/SVE into the scalar algorithm. This also supplies the common XXH API. */
#if defined(__aarch64__) || defined(_M_ARM64)
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("arch=armv8-a+nosimd"))), apply_to=function)
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC target("arch=armv8-a+nosimd")
#pragma GCC optimize("no-tree-vectorize")
#endif
#endif

#undef XXH_VECTOR
#define XXH_VECTOR XXH_SCALAR
#include "xxhash.c"

#if defined(__aarch64__) || defined(_M_ARM64)
#if defined(__clang__)
#pragma clang attribute pop
#elif defined(__GNUC__)
#pragma GCC pop_options
#endif
#endif
