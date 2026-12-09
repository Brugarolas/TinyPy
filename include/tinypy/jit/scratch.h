#pragma once

#include "tinypy/compiler/arena.h"

static inline void* jit_scratch_emplace(FrontendArena* arena, c11_vector* vec) {
    return arena != NULL ? FrontendArena__emplace(arena, vec) : c11_vector__emplace(vec);
}

static inline void jit_scratch_extend(FrontendArena* arena, c11_vector* vec, const void* data, int count) {
    if(arena == NULL) {
        c11_vector__extend(vec, data, count);
        return;
    }
    if(count <= 0) return;
    if(count > INT_MAX - vec->length) c11__abort("JIT scratch vector size overflow");
    int capacity = vec->length + count;
    if(capacity > vec->capacity) {
        int64_t next = (int64_t)vec->capacity * 2;
        if(next > INT_MAX) next = INT_MAX;
        if(next > capacity) capacity = (int)next;
        FrontendArena__reserve(arena, vec, capacity);
    }
    memcpy((char*)vec->data + (size_t)vec->length * (size_t)vec->elem_size,
           data, (size_t)count * (size_t)vec->elem_size);
    vec->length += count;
}

#define jit_scratch_push(T, arena, vec, value)                                                     \
    do {                                                                                           \
        if((arena) != NULL) FrontendArena__push(T, (arena), (vec), (value));                         \
        else c11_vector__push(T, (vec), (value));                                                   \
    } while(0)

#define jit_scratch_insert(T, arena, vec, index, value)                                             \
    do {                                                                                           \
        if((arena) != NULL) FrontendArena__ensure_spare((arena), (vec));                            \
        c11_vector__insert(T, (vec), (index), (value));                                             \
    } while(0)
