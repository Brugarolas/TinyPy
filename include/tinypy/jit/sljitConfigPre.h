#pragma once

#include <stddef.h>

void* tinypy_sljit_alloc(size_t size, void* allocator_data);
void tinypy_sljit_free(void* ptr, void* allocator_data);

#define SLJIT_MALLOC(size, allocator_data) tinypy_sljit_alloc((size), (allocator_data))
#define SLJIT_FREE(ptr, allocator_data) tinypy_sljit_free((ptr), (allocator_data))
