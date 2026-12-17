#include "tinypy/tinypy.h"
#include "mimalloc.h"

#include <stdlib.h>

/* build/large_blocks.c */
void* tinypy_alloc(size_t size);
void* tinypy_realloc(void* ptr, size_t size);
void tinypy_free(void* ptr);

/*
 * Freed memory below 512 KB returns to the OS after this many milliseconds
 * unused (arena memory after four times as long: mi_option_arena_purge_mult).
 * mimalloc-pprof's scavenger thread purges while the program is idle: 300k
 * freed small dicts went from 102 MB to 14 MB within the second, where a 10 s
 * delay kept them for 40 s. No benchmark changed speed against 10 s.
 * (Large container buffers live in their own reservations, large_blocks.c,
 * and return their pages as soon as they are freed.)
 */
#define TINYPY_MI_PURGE_DELAY_MS 100

/*
 * The executable redirects py_initialize() to this function at compile time.
 * Install the allocation callbacks before the VM allocates its first object.
 * All three callbacks must use the same allocator for pointer ownership.
 */
void tinypy_initialize_mimalloc(void) {
    /* mimalloc reads its options when the process loads, before main():
     * mi_option_set_default() is too late here, so set the option unless
     * the environment chose (MIMALLOC_PURGE_DELAY, or its old name). */
    if(getenv("MIMALLOC_PURGE_DELAY") == NULL && getenv("MIMALLOC_RESET_DELAY") == NULL)
        mi_option_set(mi_option_purge_delay, TINYPY_MI_PURGE_DELAY_MS);
    py_AppCallbacks* callbacks = py_appcallbacks();
    /* Large buffers get their own address space reservations (large_blocks.c). */
    callbacks->malloc = tinypy_alloc;
    callbacks->realloc = tinypy_realloc;
    callbacks->free = tinypy_free;
    py_initialize();
}
