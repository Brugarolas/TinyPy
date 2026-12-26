/*
 * malloc, calloc, realloc and free are mimalloc's in every file of TinyPy.
 *
 * The build includes this file before each source of the engine and of the
 * libraries inside it (tinypy.build.ts, --allocator mimalloc), so no source
 * needs to know: a plain malloc() is served by mimalloc, and so are the default
 * callbacks of py_malloc(). `--allocator system` leaves it out.
 *
 * It is done when compiling, not by replacing the process's malloc symbol:
 * that depends on the platform (on Windows it needs mimalloc-redirect.dll and
 * the dynamic C runtime) and on how the host program loads the library.
 *
 * The names are plain macros, not function-like ones: fields with these names
 * (py_AppCallbacks, struct hashmap) are renamed the same way everywhere.
 *
 * Memory the C library allocates by itself (strdup, getline, realpath with a
 * NULL buffer...) is NOT mimalloc's and must not reach free() here.
 */
#ifndef TINYPY_BUILD_MIMALLOC_OVERRIDE_H
#define TINYPY_BUILD_MIMALLOC_OVERRIDE_H

/* This is the first header of the file: a source that asks for the GNU
 * extensions (stack_bounds.c) would do it too late. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
    #define _GNU_SOURCE
#endif

/* The real declarations first, under their own names. */
#include <stddef.h>
#include <stdlib.h>

/* build/large_blocks.c */
void* tinypy_alloc(size_t size);
void* tinypy_calloc(size_t count, size_t size);
void* tinypy_realloc(void* ptr, size_t size);
void tinypy_free(void* ptr);

#define malloc tinypy_alloc
#define calloc tinypy_calloc
#define realloc tinypy_realloc
#define free tinypy_free

#endif
