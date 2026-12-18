#include "tinypy/common/hash.h"
#include "tinypy/common/xxhash.h"

uint64_t tinypy_hash_bytes(const void* data, size_t size) {
    return XXH3_64bits(data, size);
}

uint64_t tinypy_hash_bytes_seed(const void* data, size_t size, uint64_t seed) {
    return XXH3_64bits_withSeed(data, size, seed);
}

uint64_t tinypy_hash_uint64(uint64_t value) {
    XXH64_canonical_t bytes;
    XXH64_canonicalFromHash(&bytes, value);
    return tinypy_hash_bytes(&bytes, sizeof(bytes));
}
