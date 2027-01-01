#pragma once

#define TINYPY_VERSION				"0.8.1"
#define TINYPY_VERSION_MAJOR            0
#define TINYPY_VERSION_MINOR            8
#define TINYPY_VERSION_PATCH            1

/*************** feature settings ***************/
#ifndef TINYPY_ENABLE_OS
#define TINYPY_ENABLE_OS                1
#endif

#ifndef TINYPY_ENABLE_THREADS
#define TINYPY_ENABLE_THREADS           0
#endif

#ifndef TINYPY_ENABLE_DLL
#define TINYPY_ENABLE_DLL               0
#endif

#ifndef TINYPY_ENABLE_DETERMINISM
#define TINYPY_ENABLE_DETERMINISM       0
#endif

#ifndef TINYPY_ENABLE_WATCHDOG
#define TINYPY_ENABLE_WATCHDOG          0
#endif

#ifndef TINYPY_ENABLE_CUSTOM_SNAME
#define TINYPY_ENABLE_CUSTOM_SNAME      0
#endif

// Bytes allocated between two (minor) collections, at least
#ifndef TINYPY_GC_YOUNG_BYTES
    #define TINYPY_GC_YOUNG_BYTES       (2 << 20)
#endif

// This is the maximum size of the value stack in py_TValue units
// The actual size in bytes equals `sizeof(py_TValue) * TINYPY_VM_STACK_SIZE`
// Where the OS commits memory as it is touched (64-bit, mmap or VirtualAlloc)
// the stack is reserved large: its size no longer ends a recursion before
// the recursion limit does. Elsewhere it is allocated whole.
#ifndef TINYPY_VM_STACK_SIZE
    #if (defined(_WIN64) || defined(__LP64__)) && !defined(__EMSCRIPTEN__)
        #define TINYPY_VM_STACK_SIZE    (1 << 18)
    #else
        #define TINYPY_VM_STACK_SIZE    16384
    #endif
#endif

// This is how deep generators may resume one another (RecursionError beyond)
#ifndef TINYPY_MAX_GENERATOR_DEPTH
#define TINYPY_MAX_GENERATOR_DEPTH      100000
#endif

// This is the maximum number of local variables in a function
// (not recommended to change this)
#ifndef TINYPY_MAX_CO_VARNAMES
#define TINYPY_MAX_CO_VARNAMES          64
#endif

/*************** internal settings ***************/
// This is the maximum character length of a module path
#define TINYPY_MAX_MODULE_PATH_LEN      63

// Hash table load factor (smaller ones mean less collision but more memory)
// For class instance
#define TINYPY_INST_ATTR_LOAD_FACTOR    0.67f
// For class itself
#define TINYPY_TYPE_ATTR_LOAD_FACTOR    0.5f

#ifdef _WIN32
    #define TINYPY_PLATFORM_SEP '\\'
#else
    #define TINYPY_PLATFORM_SEP '/'
#endif

#ifdef __cplusplus
    #ifndef restrict
        #define restrict
    #endif
#endif

#if TINYPY_ENABLE_THREADS
    #define TINYPY_THREAD_LOCAL _Thread_local
#else
    #define TINYPY_THREAD_LOCAL
#endif

/* Parallel garbage collection: GC worker threads (heap.c), with GCC/Clang
 * atomic builtins on object headers. Elsewhere collections are serial. */
#ifndef TINYPY_GC_PARALLEL
    #if TINYPY_ENABLE_THREADS && (defined(__GNUC__) || defined(__clang__))
        #define TINYPY_GC_PARALLEL 1
    #else
        #define TINYPY_GC_PARALLEL 0
    #endif
#endif
