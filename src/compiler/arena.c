#include "tinypy/compiler/arena.h"

#include "tinypy/tinypy.h"

/*
 * Per-thread cache of freed blocks. Frontend and JIT arenas are short-lived
 * and many (one per lowered function, per JIT pass, per compile()), so a block
 * freed by one is usually needed again by the next one moments later.
 */
#define FRONTEND_ARENA_CACHE_SLOTS 2

static _Thread_local FrontendArenaBlock* arena_cache[FRONTEND_ARENA_CACHE_SLOTS];

static FrontendArenaBlock* block_take_cached(size_t capacity) {
    int best = -1;
    for(int i = 0; i < FRONTEND_ARENA_CACHE_SLOTS; i++) {
        FrontendArenaBlock* block = arena_cache[i];
        if(block != NULL && block->capacity >= capacity &&
           (best < 0 || block->capacity < arena_cache[best]->capacity)) best = i;
    }
    if(best < 0) return NULL;
    FrontendArenaBlock* block = arena_cache[best];
    arena_cache[best] = NULL;
    return block;
}

static void block_release(FrontendArenaBlock* block) {
    if(block->capacity <= FRONTEND_ARENA_CACHE_BLOCK) {
        /* Keep the largest blocks: they serve every smaller request. */
        int slot = -1;
        for(int i = 0; i < FRONTEND_ARENA_CACHE_SLOTS; i++) {
            if(arena_cache[i] == NULL) {
                slot = i;
                break;
            }
            if(slot < 0 || arena_cache[i]->capacity < arena_cache[slot]->capacity) slot = i;
        }
        FrontendArenaBlock* evicted = arena_cache[slot];
        if(evicted == NULL || evicted->capacity < block->capacity) {
            arena_cache[slot] = block;
            block = evicted;
        }
    }
    if(block != NULL) py_free(block);
}

static FrontendArenaBlock* block_new(size_t capacity, bool alone) {
    FrontendArenaBlock* block = block_take_cached(capacity);
    if(block == NULL) {
        if(capacity > SIZE_MAX - sizeof(FrontendArenaBlock)) return NULL;
        block = py_malloc(sizeof(FrontendArenaBlock) + capacity);
        if(block == NULL) return NULL;
        block->capacity = capacity;
    }
    block->alone = alone;
    return block;
}

void* FrontendArena__alloc_slow(FrontendArena* arena, size_t size) {
    const size_t base = arena->minimum_capacity != 0 ? FrontendArena__round(arena->minimum_capacity)
                                                     : FRONTEND_ARENA_DEFAULT_BLOCK;
    size_t next = base;
    if(arena->head != NULL) {
        next = arena->head->capacity * 2;
        if(next > FRONTEND_ARENA_MAX_BLOCK) next = FRONTEND_ARENA_MAX_BLOCK;
        if(next < base) next = base;
    }
    if(arena->head != NULL && size > next / 4) {
        /* Oversized: a block of its own behind the current one, which keeps serving. */
        FrontendArenaBlock* block = block_new(size, true);
        if(block == NULL) return NULL;
        block->next = arena->head->next;
        arena->head->next = block;
        return block->data;
    }
    FrontendArenaBlock* block = block_new(size > next ? size : next, false);
    if(block == NULL) return NULL;
    block->next = arena->head;
    arena->head = block;
    arena->cur = block->data + size;
    arena->end = block->data + block->capacity;
    return block->data;
}

void* FrontendArena__grow_alone(FrontendArena* arena, void* data, size_t new_bytes) {
    if(arena->head == NULL) return NULL;
    /* Blocks of their own are linked after the current block. */
    FrontendArenaBlock** link = &arena->head->next;
    for(FrontendArenaBlock* block = *link; block != NULL; link = &block->next, block = *link) {
        if(!block->alone || block->data != data) continue;
        if(new_bytes <= block->capacity) return data;
        if(new_bytes > SIZE_MAX - sizeof(FrontendArenaBlock)) return NULL;
        FrontendArenaBlock* grown = py_realloc(block, sizeof(FrontendArenaBlock) + new_bytes);
        if(grown == NULL) c11__abort("frontend arena: out of memory");
        grown->capacity = new_bytes;
        *link = grown;
        return grown->data;
    }
    return NULL;
}

void FrontendArena__destroy(FrontendArena* arena) {
    FrontendArenaBlock* block = arena->head;
    while(block != NULL) {
        FrontendArenaBlock* next = block->next;
        block_release(block);
        block = next;
    }
    arena->head = NULL;
    arena->cur = arena->end = NULL;
}

void FrontendArena__reset_slow(FrontendArena* arena) {
    FrontendArenaBlock* head = arena->head;
    FrontendArenaBlock* block = head->next;
    while(block != NULL) {
        FrontendArenaBlock* next = block->next;
        block_release(block);
        block = next;
    }
    head->next = NULL;
    arena->cur = head->data;
    arena->end = head->data + head->capacity;
}

void FrontendArena__trim_cache(void) {
    for(int i = 0; i < FRONTEND_ARENA_CACHE_SLOTS; i++) {
        if(arena_cache[i] != NULL) py_free(arena_cache[i]);
        arena_cache[i] = NULL;
    }
}
