#pragma once

/*
 * Immix heap geometry, shared by the allocator (immix.c) and the marker
 * (object.h). Blocks are TINYPY_IMMIX_BLOCK_SIZE bytes, aligned to their size, and
 * divided into lines. A block starts with its line mark table (one byte per
 * line, holding the epoch of the collection that last found a live object
 * there), so the marker reaches it from any object address with a mask.
 */
#define TINYPY_IMMIX_BLOCK_BITS 15
#define TINYPY_IMMIX_BLOCK_SIZE (1u << TINYPY_IMMIX_BLOCK_BITS) /* 32 KB */
#define TINYPY_IMMIX_LINE_BITS 7
#define TINYPY_IMMIX_LINE_SIZE (1u << TINYPY_IMMIX_LINE_BITS) /* 128 B */
#define TINYPY_IMMIX_LINES (TINYPY_IMMIX_BLOCK_SIZE / TINYPY_IMMIX_LINE_SIZE)

/* Largest object allocated in Immix blocks: its size in 8-byte units must fit
 * PyObject::size_8b. Larger objects go to the large object space. */
#define TINYPY_IMMIX_MAX_OBJECT (255u * 8u)
