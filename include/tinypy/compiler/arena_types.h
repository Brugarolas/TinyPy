#pragma once

#include <stddef.h>

typedef struct FrontendArenaBlock FrontendArenaBlock;

/*
 * Bump allocator for data that dies together (one compilation stage).
 * Zero-initialize it (`FrontendArena arena = {0};`); set minimum_capacity
 * before the first allocation to size the first block.
 */
typedef struct FrontendArena {
    unsigned char* cur;      /* next free byte of the current block */
    unsigned char* end;      /* end of the current block */
    FrontendArenaBlock* head; /* current block; oversized blocks are linked after it */
    size_t minimum_capacity; /* first block size (0: FRONTEND_ARENA_DEFAULT_BLOCK) */
} FrontendArena;
