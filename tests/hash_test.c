/* Compare TinyPy's runtime dispatch with upstream's scalar implementation.
 * Run with: bun run build/tinypy.build.ts --hash-test --release --run */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tinypy/common/hash.h"
#include "tinypy/common/hashmap.h"
#include "tinypy/common/str.h"
#include "tinypy/common/threads.h"

#define XXH_STATIC_LINKING_ONLY
#include <xxhash.h>
static uint64_t reference(const void* data, size_t size, uint64_t seed) {
    return XXH3_64bits_withSeed(data, size, seed);
}
/* Apply runtime dispatch only after defining the scalar reference above. */
#include "tinypy/common/xxhash.h"
#include "tinypy/common/xxhash_config.h"

static unsigned char input[8192 + 64];

static void check_stream(const void* data, size_t size, uint64_t seed) {
    XXH3_state_t state;
    XXH3_INITSTATE(&state);
    assert(XXH3_64bits_reset_withSeed(&state, seed) == XXH_OK);
    size_t pos = 0;
    while(pos < size) {
        size_t chunk = (pos % 137) + 1;
        if(chunk > size - pos) chunk = size - pos;
        assert(XXH3_64bits_update(&state, (const unsigned char*)data + pos, chunk) == XXH_OK);
        pos += chunk;
    }
    assert(XXH3_64bits_digest(&state) == reference(data, size, seed));
}

#if TINYPY_ENABLE_THREADS
static c11_thrd_retval_t hash_thread(void* unused) {
    (void)unused;
    for(int i = 0; i < 200; i++) {
        assert(tinypy_hash_bytes(input, 8192) == reference(input, 8192, 0));
        check_stream(input + 1, 4097, (uint64_t)i);
    }
    return 0;
}
#endif

int main(int argc, char** argv) {
    for(size_t i = 0; i < sizeof(input); i++) input[i] = (unsigned char)(i * 131 + i / 7);

    /* Exercise simultaneous first use before any dispatched call in main. */
#if TINYPY_ENABLE_THREADS
    c11_thrd_t threads[8];
    for(int i = 0; i < 8; i++) assert(c11_thrd__create(&threads[i], hash_thread, NULL));
    for(int i = 0; i < 8; i++) c11_thrd__join(threads[i]);
#endif

    assert(tinypy_hash_bytes(NULL, 0) == UINT64_C(0x2d06800538d394c2));
    assert(tinypy_hash_bytes("hello", 5) == UINT64_C(0x9555e8555c62dcfd));
    for(size_t offset = 0; offset < 16; offset++) {
        for(size_t size = 0; size <= 8192; size = size < 260 ? size + 1 : size + 127) {
            const void* data = input + offset;
            const uint64_t seeds[] = {0, 1, UINT64_C(0x123456789abcdef0), UINT64_MAX};
            for(size_t s = 0; s < sizeof(seeds) / sizeof(seeds[0]); s++) {
                uint64_t expected = reference(data, size, seeds[s]);
                assert(tinypy_hash_bytes_seed(data, size, seeds[s]) == expected);
                assert(hashmap_xxhash3(data, size, seeds[s], 42) == expected);
                assert(hashmap_sip(data, size, seeds[s], 42) == expected);
                assert(hashmap_murmur(data, size, seeds[s], 42) == expected);
                check_stream(data, size, seeds[s]);
#if TINYPY_XXH_ARM64
                unsigned caps = tinypy_xxh_arm64_capabilities();
                if(caps & TINYPY_XXH_CAP_NEON) assert(tinypy_xxh3_neon(data, size, seeds[s]) == expected);
#if TINYPY_XXH_ARM64_SVE
                if(caps & TINYPY_XXH_CAP_SVE) assert(tinypy_xxh3_sve(data, size, seeds[s]) == expected);
#endif
#endif
            }
            assert(tinypy_hash_bytes(data, size) == reference(data, size, 0));
            /* Short strings hash with an inlined XXH3 (str.c); it must match
             * the dispatched one, or str.__hash__ and dict probes disagree. */
            assert(c11__hash_bytes((const char*)data, (int)size) == reference(data, size, 0));
        }
    }
    const unsigned char canonical[] = {1, 2, 3, 4, 5, 6, 7, 8};
    assert(tinypy_hash_uint64(UINT64_C(0x0102030405060708)) == reference(canonical, 8, 0));
#if TINYPY_XXH_ARM64
    assert(tinypy_xxh_arm64_select(0) == XXH_SCALAR);
    assert(tinypy_xxh_arm64_select(TINYPY_XXH_CAP_NEON) == XXH_NEON);
#if TINYPY_XXH_ARM64_SVE
    assert(tinypy_xxh_arm64_select(TINYPY_XXH_CAP_NEON | TINYPY_XXH_CAP_SVE) == XXH_SVE);
#else
    assert(tinypy_xxh_arm64_select(TINYPY_XXH_CAP_NEON | TINYPY_XXH_CAP_SVE) == XXH_NEON);
#endif
    printf("ARM64 backend: %d (0=scalar, 4=NEON, 6=SVE)\n", tinypy_xxh_arm64_backend());
    if(argc == 2) assert(tinypy_xxh_arm64_backend() == atoi(argv[1]));
#elif defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
    printf("x86 backend: %d (0=scalar, 1=SSE2, 2=AVX2, 3=AVX-512)\n", XXH_featureTest());
    if(argc == 2) assert(XXH_featureTest() == atoi(argv[1]));
#else
    (void)argc;
    (void)argv;
#endif
    puts("xxHash dispatch, streaming, seeds, alignment and concurrency: OK");
    return 0;
}
