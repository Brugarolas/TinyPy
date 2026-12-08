#pragma once

#include <xxhash.h>
#include "tinypy/common/xxhash_config.h"

/* Capability bits independent of any OS's HWCAP definitions. */
#define PK_XXH_CAP_NEON 1u
#define PK_XXH_CAP_SVE  2u

unsigned pk_xxh_arm64_capabilities(void);
int pk_xxh_arm64_select(unsigned capabilities);
int pk_xxh_arm64_backend(void);
XXH64_hash_t pk_xxh3_arm64(const void* data, size_t size);
XXH64_hash_t pk_xxh3_arm64_seed(const void* data, size_t size, XXH64_hash_t seed);
XXH_errorcode pk_xxh3_arm64_update(XXH3_state_t* state, const void* data, size_t size);
XXH64_hash_t pk_xxh3_arm64_digest(const XXH3_state_t* state);

#define PK_XXH_DECLARE_VARIANT(name) \
    XXH64_hash_t pk_xxh3_##name(const void*, size_t, XXH64_hash_t); \
    XXH_errorcode pk_xxh3_##name##_update(XXH3_state_t*, const void*, size_t); \
    XXH64_hash_t pk_xxh3_##name##_digest(const XXH3_state_t*)
PK_XXH_DECLARE_VARIANT(neon);
#if PK_XXH_ARM64_SVE
PK_XXH_DECLARE_VARIANT(sve);
#endif
#undef PK_XXH_DECLARE_VARIANT
