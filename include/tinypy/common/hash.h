#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* XXH3-64, deterministic across the scalar and SIMD implementations. */
uint64_t tinypy_hash_bytes(const void* data, size_t size);
uint64_t tinypy_hash_bytes_seed(const void* data, size_t size, uint64_t seed);
/* Hash a canonical byte representation, independent of host endianness. */
uint64_t tinypy_hash_uint64(uint64_t value);

#ifdef __cplusplus
}
#endif
