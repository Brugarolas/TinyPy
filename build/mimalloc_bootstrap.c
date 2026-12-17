#include "tinypy/tinypy.h"
#include "mimalloc.h"

/* build/large_blocks.c */
void* tinypy_alloc(size_t size);
void* tinypy_realloc(void* ptr, size_t size);
void tinypy_free(void* ptr);

/*
 * The executable redirects py_initialize() to this function at compile time.
 * Install the allocation callbacks before the VM allocates its first object.
 * All three callbacks must use the same allocator for pointer ownership.
 */
void tinypy_initialize_mimalloc(void) {
    /*
     * Keep freed memory committed instead of returning it to the OS: every
     * newly committed page costs a kernel page fault on first touch. This only
     * concerns blocks below 512 KB. Large container buffers (lists, dict
     * entries) live in their own reservations (large_blocks.c), which grow in
     * place and return their pages when freed: through mimalloc, a growing
     * buffer was copied into fresh regions while the old ones stayed resident
     * (a 2M-entry dict peaked at 272 MB instead of 107 MB).
     * MIMALLOC_PURGE_DELAY still overrides this default.
     */
    mi_option_set_default(mi_option_purge_delay, -1);
    py_AppCallbacks* callbacks = py_appcallbacks();
    /* Large buffers get their own address space reservations (large_blocks.c). */
    callbacks->malloc = tinypy_alloc;
    callbacks->realloc = tinypy_realloc;
    callbacks->free = tinypy_free;
    py_initialize();
}
