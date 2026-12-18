/* Select by compiler target, including when cross-compiling. The upstream
 * dispatcher contains its own CPU + OS checks and per-function ISA targets.
 * Compile with baseline flags, never -march=native or a global -mavx*. */
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
#include "xxh_x86dispatch.c"

/* GCC/Clang use the upstream constructor. MSVC needs a CRT initializer so
 * concurrent first hashes cannot race in the upstream lazy initialization. */
#if defined(_MSC_VER) && XXH_DISPATCH_MAYBE_NULL
#pragma section(".CRT$XCU", read)
__declspec(allocate(".CRT$XCU")) void (__cdecl* const tinypy_xxh_init)(void) = XXH_setDispatch;
/* Retain the initializer even when /OPT:REF or LTCG removes unused data. */
#if defined(_M_IX86)
#pragma comment(linker, "/include:_tinypy_xxh_init")
#else
#pragma comment(linker, "/include:tinypy_xxh_init")
#endif
#endif
#endif
