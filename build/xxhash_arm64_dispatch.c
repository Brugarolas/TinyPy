#include "tinypy/common/xxhash_arm64.h"

#if TINYPY_XXH_ARM64
#include <stdatomic.h>

#if defined(__linux__)
#include <sys/auxv.h>
#include <asm/hwcap.h>
#elif defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/types.h>
#include <sys/sysctl.h>
#endif

unsigned tinypy_xxh_arm64_capabilities(void) {
    unsigned capabilities = 0;
#if defined(__linux__)
    unsigned long hwcap = getauxval(AT_HWCAP);
    if(hwcap & HWCAP_ASIMD) capabilities |= TINYPY_XXH_CAP_NEON;
#ifdef HWCAP_SVE
    if(hwcap & HWCAP_SVE) capabilities |= TINYPY_XXH_CAP_SVE;
#endif
#elif defined(_WIN32)
    if(IsProcessorFeaturePresent(PF_ARM_NEON_INSTRUCTIONS_AVAILABLE))
        capabilities |= TINYPY_XXH_CAP_NEON;
#ifdef PF_ARM_SVE_INSTRUCTIONS_AVAILABLE
    if(IsProcessorFeaturePresent(PF_ARM_SVE_INSTRUCTIONS_AVAILABLE))
        capabilities |= TINYPY_XXH_CAP_SVE;
#endif
#elif defined(__APPLE__)
    int supported = 0;
    size_t size = sizeof(supported);
    if(sysctlbyname("hw.optional.neon", &supported, &size, NULL, 0) == 0 && supported)
        capabilities |= TINYPY_XXH_CAP_NEON;
    supported = 0;
    size = sizeof(supported);
    if(sysctlbyname("hw.optional.arm.FEAT_SVE", &supported, &size, NULL, 0) == 0 && supported)
        capabilities |= TINYPY_XXH_CAP_SVE;
#endif
    return capabilities;
}

int tinypy_xxh_arm64_select(unsigned capabilities) {
#if TINYPY_XXH_ARM64_SVE
    if(capabilities & TINYPY_XXH_CAP_SVE) return XXH_SVE;
#endif
    if(capabilities & TINYPY_XXH_CAP_NEON) return XXH_NEON;
    return XXH_SCALAR;
}

typedef struct {
    int backend;
    XXH64_hash_t (*hash)(const void*, size_t, XXH64_hash_t);
    XXH_errorcode (*update)(XXH3_state_t*, const void*, size_t);
    XXH64_hash_t (*digest)(const XXH3_state_t*);
} tinypy_xxh_dispatch;

/* xxhash_scalar.c compiles the upstream API with XXH_VECTOR=XXH_SCALAR. */
static const tinypy_xxh_dispatch scalar = {
    XXH_SCALAR, XXH3_64bits_withSeed, XXH3_64bits_update, XXH3_64bits_digest
};
static const tinypy_xxh_dispatch neon = {
    XXH_NEON, tinypy_xxh3_neon, tinypy_xxh3_neon_update, tinypy_xxh3_neon_digest
};
#if TINYPY_XXH_ARM64_SVE
static const tinypy_xxh_dispatch sve = {
    XXH_SVE, tinypy_xxh3_sve, tinypy_xxh3_sve_update, tinypy_xxh3_sve_digest
};
#endif

static _Atomic(const tinypy_xxh_dispatch*) selected = NULL;

static const tinypy_xxh_dispatch* get_dispatch(void) {
    const tinypy_xxh_dispatch* result = atomic_load_explicit(&selected, memory_order_acquire);
    if(result) return result;
    /* Concurrent first callers may probe twice but publish immutable tables;
     * no partially initialized state, locking or spin loop is needed. */
    int backend = tinypy_xxh_arm64_select(tinypy_xxh_arm64_capabilities());
    result = &scalar;
    if(backend == XXH_NEON) result = &neon;
#if TINYPY_XXH_ARM64_SVE
    if(backend == XXH_SVE) result = &sve;
#endif
    atomic_store_explicit(&selected, result, memory_order_release);
    return result;
}

int tinypy_xxh_arm64_backend(void) { return get_dispatch()->backend; }
XXH64_hash_t tinypy_xxh3_arm64(const void* data, size_t size) {
    return get_dispatch()->hash(data, size, 0);
}
XXH64_hash_t tinypy_xxh3_arm64_seed(const void* data, size_t size, XXH64_hash_t seed) {
    return get_dispatch()->hash(data, size, seed);
}
XXH_errorcode tinypy_xxh3_arm64_update(XXH3_state_t* state, const void* data, size_t size) {
    return get_dispatch()->update(state, data, size);
}
XXH64_hash_t tinypy_xxh3_arm64_digest(const XXH3_state_t* state) {
    return get_dispatch()->digest(state);
}
#endif
