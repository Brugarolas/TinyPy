#include "mimalloc.h"

/* Keep bulk copies in the allocator's compilation context. With LTO/PGO,
 * inlining mi_realloc into the interpreter otherwise applies its small-value
 * string-operation tuning to copies of multi-megabyte container buffers. */
#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
void* tinypy_mimalloc_realloc(void* ptr, size_t size) {
    return mi_realloc(ptr, size);
}
