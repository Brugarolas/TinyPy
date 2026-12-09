#pragma once

#include "tinypy/common/vector.h"
#include "tinypy/common/utils.h"
#include "tinypy/compiler/arena_types.h"
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/*
 * Allocations are 8-byte aligned (pointers, int64, double, py_TValue): nothing
 * stored in frontend or JIT arenas needs more, and 16-byte rounding wasted
 * space on every small node. Addresses stay stable until reset/destroy.
 *
 * Blocks grow geometrically from minimum_capacity up to
 * FRONTEND_ARENA_MAX_BLOCK; a request larger than a quarter of the next block
 * gets a block of its own, linked behind the current one so the current
 * block's free space is not abandoned. Freed blocks of up to
 * FRONTEND_ARENA_CACHE_BLOCK bytes are kept in a small per-thread cache, so
 * the many short-lived arenas (one per lowered function, per JIT pass) do not
 * go back to the system allocator each time.
 */
#define FRONTEND_ARENA_ALIGN 8u
#define FRONTEND_ARENA_DEFAULT_BLOCK ((size_t)16384)
#define FRONTEND_ARENA_MAX_BLOCK ((size_t)65536)
#define FRONTEND_ARENA_CACHE_BLOCK ((size_t)65536)

struct FrontendArenaBlock {
    struct FrontendArenaBlock* next;
    size_t capacity;
    size_t alone; /* holds a single oversized allocation (data) */
    unsigned char data[];
};

/* Smallest buffer worth looking up as the only content of its own block. */
#define FRONTEND_ARENA_ALONE_MIN ((size_t)512)

void* FrontendArena__alloc_slow(FrontendArena* arena, size_t size);
/* Grow `data`, the only content of its own block, with realloc (no copy left
 * behind); NULL when it is not such a buffer. */
void* FrontendArena__grow_alone(FrontendArena* arena, void* data, size_t new_bytes);
void FrontendArena__destroy(FrontendArena* arena);
void FrontendArena__reset_slow(FrontendArena* arena);
/* Return this thread's cached blocks to the system allocator. */
void FrontendArena__trim_cache(void);

static inline size_t FrontendArena__round(size_t size) {
    return (size + (FRONTEND_ARENA_ALIGN - 1)) & ~(size_t)(FRONTEND_ARENA_ALIGN - 1);
}

static inline void* FrontendArena__alloc(FrontendArena* arena, size_t size) {
    if(size - 1 >= SIZE_MAX - FRONTEND_ARENA_ALIGN) {
        if(size != 0) return NULL; /* overflow */
        size = FRONTEND_ARENA_ALIGN;
    }
    size = FrontendArena__round(size);
    if((size_t)(arena->end - arena->cur) >= size) {
        void* result = arena->cur;
        arena->cur += size;
        return result;
    }
    return FrontendArena__alloc_slow(arena, size);
}

static inline void* FrontendArena__alloc_or_abort(FrontendArena* arena, size_t size) {
    void* result = FrontendArena__alloc(arena, size);
    if(result == NULL) c11__abort("frontend arena: out of memory");
    return result;
}

static inline void* FrontendArena__calloc(FrontendArena* arena, size_t count, size_t size) {
    if(size != 0 && count > SIZE_MAX / size) return NULL;
    size_t bytes = count * size;
    void* result = FrontendArena__alloc(arena, bytes);
    if(result != NULL) memset(result, 0, bytes);
    return result;
}

/* Free everything but the current block, which becomes empty. */
static inline void FrontendArena__reset(FrontendArena* arena) {
    FrontendArenaBlock* head = arena->head;
    if(head == NULL) return;
    if(head->next != NULL) {
        FrontendArena__reset_slow(arena);
        return;
    }
    arena->cur = head->data;
}

/* Is [ptr, ptr + bytes) the most recent allocation (so it can grow or shrink in place)? */
static inline bool FrontendArena__is_last(const FrontendArena* arena, const void* ptr, size_t bytes) {
    return ptr != NULL && (const unsigned char*)ptr + FrontendArena__round(bytes) == arena->cur;
}

/* Give back the tail of the most recent allocation. */
static inline void FrontendArena__shrink_last(FrontendArena* arena, void* ptr, size_t old_bytes, size_t new_bytes) {
    if(FrontendArena__is_last(arena, ptr, old_bytes)) arena->cur = (unsigned char*)ptr + FrontendArena__round(new_bytes);
}

/*
 * Grow an arena buffer of old_bytes (keeping its first used_bytes) to
 * new_bytes: in place when it is the last allocation, by realloc when it is
 * alone in its own block (no copy left behind), else by copying. NULL when out
 * of memory.
 */
static inline void* FrontendArena__realloc(FrontendArena* arena, void* old, size_t old_bytes, size_t used_bytes,
                                           size_t new_bytes) {
    if(old != NULL && old_bytes != 0) {
        if(FrontendArena__is_last(arena, old, old_bytes)) {
            const size_t extra = FrontendArena__round(new_bytes) - FrontendArena__round(old_bytes);
            if((size_t)(arena->end - arena->cur) >= extra) {
                arena->cur += extra;
                return old;
            }
        }
        if(old_bytes >= FRONTEND_ARENA_ALONE_MIN) {
            void* grown = FrontendArena__grow_alone(arena, old, FrontendArena__round(new_bytes));
            if(grown != NULL) return grown;
        }
    }
    void* data = FrontendArena__alloc(arena, new_bytes);
    if(data != NULL && used_bytes != 0) memcpy(data, old, used_bytes);
    return data;
}

static inline void FrontendArena__reserve(FrontendArena* arena, c11_vector* vec, int capacity) {
    if(capacity < 4) capacity = 4;
    if(capacity <= vec->capacity) return;
    if(vec->elem_size <= 0 || (size_t)capacity > (SIZE_MAX - FRONTEND_ARENA_ALIGN) / (size_t)vec->elem_size)
        c11__abort("frontend arena: vector size overflow");
    const size_t elem = (size_t)vec->elem_size;
    void* data = FrontendArena__realloc(arena, vec->capacity > 0 ? vec->data : NULL, (size_t)vec->capacity * elem,
                                        (size_t)vec->length * elem, (size_t)capacity * elem);
    if(data == NULL) c11__abort("frontend arena: out of memory");
    vec->data = data;
    vec->capacity = capacity;
}

static inline void FrontendArena__ensure_spare(FrontendArena* arena, c11_vector* vec) {
    if(vec->length == vec->capacity) {
        int64_t next = (int64_t)vec->capacity * 2;
        if(vec->capacity == INT_MAX) c11__abort("frontend arena: vector capacity overflow");
        if(next > INT_MAX) next = INT_MAX;
        FrontendArena__reserve(arena, vec, (int)next);
    }
}

static inline void* FrontendArena__emplace(FrontendArena* arena, c11_vector* vec) {
    FrontendArena__ensure_spare(arena, vec);
    return c11_vector__emplace(vec);
}

#define FrontendArena__push(T, arena, vec, elem)                                                   \
    do {                                                                                           \
        FrontendArena__ensure_spare((arena), (vec));                                                \
        ((T*)(vec)->data)[(vec)->length++] = (elem);                                               \
    } while(0)
