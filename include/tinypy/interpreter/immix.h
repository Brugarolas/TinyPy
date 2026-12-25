#pragma once

/*
 * Immix space (Blackburn & McKinley, "Immix: a mark-region garbage collector
 * with space efficiency, fast collection, and mutator performance", 2008).
 *
 * Objects up to TINYPY_IMMIX_MAX_OBJECT bytes are bump-allocated into the free
 * lines ("holes") of 32 KB blocks. Marking records live lines in each block's
 * line table (immix_layout.h, object.h); sweeping only reads those tables, so
 * the cost of a collection does not depend on how many objects died. Blocks
 * come from the OS in chunks and are returned when whole chunks are free.
 *
 * Allocation order: holes of recyclable blocks, then free blocks. A medium
 * object (larger than a line) that does not fit the current hole goes to a
 * separate overflow allocator working on free blocks, so it never makes the
 * small-object allocator skip the rest of a block.
 */

#include "tinypy/common/vector.h"
#include "tinypy/interpreter/immix_layout.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ImmixBlock ImmixBlock;

typedef struct ImmixAllocator {
    char* cursor;
    char* limit;
    ImmixBlock* block;
    int line; /* where the search for the next hole in `block` resumes */
} ImmixAllocator;

typedef struct ImmixSpace {
    ImmixAllocator small;
    ImmixAllocator overflow;
    ImmixAllocator evac;        /* copies of evacuated objects */
    ImmixAllocator evac_medium; /* copies larger than a line (free blocks) */
    c11_vector /* ImmixChunk* */ chunks;
    ImmixBlock* recyclable; /* blocks with holes, filled by the last sweep */
    ImmixBlock* free_blocks;
    int block_count;
    int free_count;
    int recyclable_count;
    int blocks_taken; /* by the allocators since the last sweep */
    int decommitted_count; /* free blocks whose memory went back to the OS */
    c11_vector /* ImmixBlock* */ used_blocks; /* taken since the last sweep */
    size_t live_bytes_estimate; /* live lines * line size, after the last sweep */
    /* Lines are live when they hold this epoch (1..255); see Immix__sweep. */
    uint8_t epoch;
    bool poison; /* overwrite the lines evacuation freed (stress testing) */
    /* Line tables are valid during the collection (minor: same epoch), so
     * copies may fill the holes of recyclable blocks. */
    bool evac_into_holes;
    /* Parallel marking: several threads copy at once, each with its own
     * allocators; taking a block from the lists needs this lock. */
    bool shared;
    int lock;
} ImmixSpace;

void ImmixSpace__ctor(ImmixSpace* self);
/* Releases every chunk; objects needing destructors must be finalized first. */
void ImmixSpace__dtor(ImmixSpace* self);

void* ImmixSpace__alloc_slow(ImmixSpace* self, size_t size);

/* `size` is a multiple of 8, at most TINYPY_IMMIX_MAX_OBJECT. Never fails. */
static inline void* ImmixSpace__alloc(ImmixSpace* self, size_t size) {
    char* cursor = self->small.cursor;
    if((size_t)(self->small.limit - cursor) >= size) {
        self->small.cursor = cursor + size;
        return cursor;
    }
    return ImmixSpace__alloc_slow(self, size);
}

/* Start of a collection: the epoch that marking writes into live lines. */
uint8_t ImmixSpace__begin_collection(ImmixSpace* self);
/* After marking: rebuild the recyclable/free block lists from the line tables
 * and return surplus free chunks to the OS, keeping at least keep_free_blocks. */
void ImmixSpace__sweep(ImmixSpace* self, int keep_free_blocks);
/* After a minor collection: only the blocks taken since the last sweep can
 * have changed (young objects live there). */
void ImmixSpace__sweep_minor(ImmixSpace* self);

size_t ImmixSpace__committed_bytes(const ImmixSpace* self);

/* `bytes` of zeroed memory from the OS, page aligned and committed as it is
 * touched where the OS can (malloc elsewhere); NULL when there is none. */
void* ImmixOs__map(size_t bytes);
void ImmixOs__unmap(void* memory, size_t bytes);

/* Evacuation: choose candidate blocks (major collections: the sparse recyclable
 * blocks, or every non-free one when `all`), pin lines, ask whether an object
 * may move, and allocate its copy. */
int ImmixSpace__select_evacuation(ImmixSpace* self, bool all);
/* Any collection: the blocks taken since the last sweep, for their young objects. */
int ImmixSpace__select_young(ImmixSpace* self);
/* Pin the candidate lines that the words in [from, to) point into. */
void ImmixSpace__pin_words(ImmixSpace* self, const void* from, const void* to);
bool ImmixSpace__can_evacuate(const void* object, size_t size, bool young);
/* A copy's memory, from `evac` (or `medium`, for copies larger than a line):
 * the space's own allocators, or a parallel marker's. Never fails. */
void* ImmixSpace__alloc_evac(ImmixSpace* self, ImmixAllocator* evac, ImmixAllocator* medium, size_t size);
