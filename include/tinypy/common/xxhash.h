#pragma once

/* Internal streaming API. Keep xxHash types out of the embedding API. */
#define XXH_STATIC_LINKING_ONLY
#include <xxhash.h>

#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
#include "xxh_x86dispatch.h"
#elif defined(__aarch64__) || defined(_M_ARM64)
#include "tinypy/common/xxhash_arm64.h"
#define XXH3_64bits tinypy_xxh3_arm64
#define XXH3_64bits_withSeed tinypy_xxh3_arm64_seed
#define XXH3_64bits_update tinypy_xxh3_arm64_update
#define XXH3_64bits_digest tinypy_xxh3_arm64_digest
#endif
