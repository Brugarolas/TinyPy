/*
 * Large blocks for the mimalloc build.
 *
 * Containers (lists, dict entries and indices, the GC's mark stacks) grow by
 * reallocation. Through mimalloc every growth step of a big buffer copies it
 * into a fresh region, and the freed old regions stay committed until a purge:
 * a 48 MB list peaked at 115 MB, a 2M-entry dict at 272 MB (106 MB with the
 * macOS allocator, which grows big blocks in place).
 *
 * Buffers of TP_LARGE_MIN bytes or more therefore live in their own virtual
 * memory reservation inside one address range (TP_LARGE_SPAN, aligned to its
 * size and reserved on the first large request: reserving costs process
 * startup/teardown time), so telling them apart on free/realloc is a mask:
 *   - A reservation has room for TP_LARGE_HEADROOM times the requested size.
 *     Growing within it touches new pages only (no copy, no extra residency).
 *   - Growing past it moves the block: on macOS the pages are remapped
 *     copy-on-write (no copy, no double residency); elsewhere they are copied.
 *   - Freeing returns the pages to the OS at once, except for a small cache of
 *     recently freed blocks (TP_LARGE_RETAIN bytes) reused without page faults.
 * When the range cannot be reserved (32-bit targets, other systems) or is
 * full, large requests fall back to mimalloc.
 *
 * Only mimalloc's public API is used (mi_malloc, mi_realloc, mi_free,
 * mi_usable_size), so any mimalloc version or fork works underneath.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "mimalloc.h"

#include <stdlib.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

void* tinypy_mimalloc_realloc(void* ptr, size_t size);

#if UINTPTR_MAX > 0xFFFFFFFFu && (defined(_WIN32) || defined(__APPLE__) || defined(__linux__))
#define TP_LARGE_ENABLED 1
#else
#define TP_LARGE_ENABLED 0
#endif

#if TP_LARGE_ENABLED

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif
#endif

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif

/*
 * Transparent huge pages (Linux). A huge page is 2 MB that become resident at
 * the first byte touched: 512 times fewer page faults for memory that gets
 * filled, and up to 2 MB that nobody uses for memory that does not. mimalloc
 * asks for them for its whole arena (MADV_HUGEPAGE), and where the system
 * gives them to every mapping (transparent_hugepage/enabled = always) they
 * need not be asked for: an empty program is resident in 10 MB instead of 5,
 * and any small one pays those megabytes. Turning them off for the process
 * (MIMALLOC_ALLOW_THP=0, which is prctl(PR_SET_THP_DISABLE)) gives them back
 * and takes 0.2 ms from every megabyte a big program touches (loop_4, 118 MB:
 * 49 -> 70 ms); and the process may not be ours to configure: TinyPy is a
 * library too. So the advice is given per mapping, and only for what TinyPy
 * itself maps:
 *
 *   - A large block of TP_LARGE_HUGE_MIN bytes or more gets huge pages; a
 *     smaller one, none. A block is filled from its start (container buffers
 *     grow by appending), so what a huge page can waste is the end of the
 *     last one: under a quarter of a block that big.
 *   - mimalloc's arena (everything below TP_LARGE_MIN: small buffers, with
 *     holes between them) gets none until the heap the collector sees reaches
 *     TP_ARENA_HUGE_AFTER bytes; from then on, all of it. The pages touched
 *     before that stay small.
 *
 * (The value stack is mapped by the interpreter: ImmixOs__map, no huge pages.
 * Immix chunks are 512 KB mappings, which never hold a huge page.)
 *
 * TINYPY_HUGE_PAGES_AFTER_MB in the environment replaces TP_ARENA_HUGE_AFTER,
 * to measure: 0 is the arena as mimalloc would have it.
 */
#if defined(__linux__) && defined(MADV_HUGEPAGE) && defined(MADV_NOHUGEPAGE)
#define TP_THP 1
#include <fcntl.h>
#else
#define TP_THP 0
#endif
#define TP_LARGE_HUGE_MIN ((size_t)8 << 20)
#define TP_ARENA_HUGE_AFTER ((size_t)32 << 20)

/* Smallest request served here; smaller ones stay in mimalloc. */
#define TP_LARGE_MIN ((size_t)512 << 10)
/* A reservation holds this many times its first request (at least
 * TP_LARGE_MIN_RESERVE): growth moves a block at most every 4x. */
#define TP_LARGE_HEADROOM 4u
#define TP_LARGE_MIN_RESERVE ((size_t)4 << 20)
/* Freed blocks whose pages stay resident for reuse, in total. */
#define TP_LARGE_RETAIN ((size_t)16 << 20)
/* Data starts this far into its reservation, after the header. */
#define TP_LARGE_HEADER 64u
/* The address range for all large blocks (a power of two). */
#define TP_LARGE_SPAN ((uintptr_t)64 << 30)
/* Reservation classes: 2^TP_LARGE_MIN_CLASS .. 2^TP_LARGE_MAX_CLASS bytes. */
#define TP_LARGE_MIN_CLASS 22
#define TP_LARGE_MAX_CLASS 34
#define TP_LARGE_CLASSES (TP_LARGE_MAX_CLASS - TP_LARGE_MIN_CLASS + 1)

typedef struct LargeHeader {
    size_t reserved;  /* bytes of address space, a power of two */
    size_t committed; /* bytes from the start that are readable/writable */
    size_t size;      /* the request (data bytes) */
} LargeHeader;

/* A free reservation: cold (committed == 0, no pages) or warm (pages kept). */
typedef struct LargeFree {
    char* base;
    size_t committed;
} LargeFree;

typedef struct LargeFreeList {
    LargeFree* items;
    int length;
    int capacity;
} LargeFreeList;

/* The range's address; written once (under the lock), read lock-free. Until
 * then UINTPTR_MAX, which no masked address equals. A thread can only hold a
 * large block after the allocation that published it. */
static uintptr_t large_base = UINTPTR_MAX;
static bool large_unavailable; /* the range could not be reserved */
static size_t large_page;

static char* large_next; /* bump pointer for new reservations */
static size_t large_warm; /* bytes committed in warm free reservations */
static LargeFreeList large_free[TP_LARGE_CLASSES];

#if defined(_WIN32)
static SRWLOCK large_lock = SRWLOCK_INIT;
static void large_acquire(void) { AcquireSRWLockExclusive(&large_lock); }
static void large_release(void) { ReleaseSRWLockExclusive(&large_lock); }
#else
static pthread_mutex_t large_lock = PTHREAD_MUTEX_INITIALIZER;
static void large_acquire(void) { pthread_mutex_lock(&large_lock); }
static void large_release(void) { pthread_mutex_unlock(&large_lock); }
#endif

static inline bool large_owns(const void* p) {
    return ((uintptr_t)p & ~(TP_LARGE_SPAN - 1)) == __atomic_load_n(&large_base, __ATOMIC_RELAXED);
}

static size_t round_up(size_t n, size_t to) { return (n + to - 1) & ~(to - 1); }

static int class_of(size_t bytes) {
    int k = TP_LARGE_MIN_CLASS;
    while(k <= TP_LARGE_MAX_CLASS && ((size_t)1 << k) < bytes) k++;
    return k;
}

/* --- OS primitives --------------------------------------------------------- */

/* Reserve TP_LARGE_SPAN bytes aligned to TP_LARGE_SPAN; 0 on failure. */
static uintptr_t os_reserve(void) {
    const size_t span = TP_LARGE_SPAN;
#if defined(_WIN32)
    for(int attempt = 0; attempt < 8; attempt++) {
        char* p = VirtualAlloc(NULL, 2 * span, MEM_RESERVE, PAGE_NOACCESS);
        if(p == NULL) return 0;
        const uintptr_t aligned = ((uintptr_t)p + span - 1) & ~(span - 1);
        VirtualFree(p, 0, MEM_RELEASE);
        /* Another thread may take the address meanwhile: then retry. */
        if(VirtualAlloc((void*)aligned, span, MEM_RESERVE, PAGE_NOACCESS) != NULL) return aligned;
    }
    return 0;
#else
    char* p = mmap(NULL, 2 * span, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if(p == MAP_FAILED) return 0;
    const uintptr_t aligned = ((uintptr_t)p + span - 1) & ~(span - 1);
    if(aligned > (uintptr_t)p) munmap(p, aligned - (uintptr_t)p);
    const uintptr_t end = (uintptr_t)p + 2 * span;
    if(end > aligned + span) munmap((void*)(aligned + span), end - (aligned + span));
    return aligned;
#endif
}

/* Make [base + from, base + to) readable and writable. */
static bool os_commit(char* base, size_t from, size_t to) {
    if(to <= from) return true;
#if defined(_WIN32)
    return VirtualAlloc(base + from, to - from, MEM_COMMIT, PAGE_READWRITE) != NULL;
#else
    return mprotect(base + from, to - from, PROT_READ | PROT_WRITE) == 0;
#endif
}

/* Return the pages of [base, base + bytes) to the OS and make them
 * inaccessible again. The range stays reserved (no hole another mapping could
 * take). */
static void os_decommit(char* base, size_t bytes) {
    if(bytes == 0) return;
#if defined(_WIN32)
    VirtualFree(base, bytes, MEM_DECOMMIT);
#else
    mmap(base, bytes, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
#endif
}

#if TP_THP
/* Huge pages, or none, for a whole reservation: the advice is the mapping's,
 * and stays with the pages committed later. Given again each time a
 * reservation is taken: os_decommit() leaves a mapping without advice. */
static void os_huge_pages(char* base, size_t bytes, bool on) {
    madvise(base, bytes, on ? MADV_HUGEPAGE : MADV_NOHUGEPAGE);
}
#endif

/* Move the first `bytes` (page multiple) of `from` to `to`, whose range is
 * committed. True when the pages were remapped instead of copied. */
static bool os_move(char* to, char* from, size_t bytes) {
    /* TP_LARGE_NO_REMAP: always copy. macOS counts remapped pages in the
     * footprint only once written, so measurements use it as an upper bound. */
#if defined(__APPLE__) && !defined(TP_LARGE_NO_REMAP)
    mach_vm_address_t dst = (mach_vm_address_t)(uintptr_t)to;
    vm_prot_t cur, max;
    if(mach_vm_remap(mach_task_self(), &dst, bytes, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                     mach_task_self(), (mach_vm_address_t)(uintptr_t)from, TRUE, &cur, &max,
                     VM_INHERIT_DEFAULT) == KERN_SUCCESS &&
       dst == (mach_vm_address_t)(uintptr_t)to)
        return true;
#endif
    memcpy(to, from, bytes);
    return false;
}

/* --- Reservations ----------------------------------------------------------- */

static bool free_list_push(LargeFreeList* list, char* base, size_t committed) {
    if(list->length == list->capacity) {
        int capacity = list->capacity ? list->capacity * 2 : 16;
        LargeFree* items = mi_realloc(list->items, (size_t)capacity * sizeof(LargeFree));
        if(items == NULL) return false;
        list->items = items;
        list->capacity = capacity;
    }
    list->items[list->length].base = base;
    list->items[list->length].committed = committed;
    list->length++;
    return true;
}

/* A reservation of class `k` with at least `need` bytes committed, or NULL.
 * Called with the lock held. */
static LargeHeader* reservation_take(int k, size_t need) {
    const size_t reserved = (size_t)1 << k;
    LargeFreeList* list = &large_free[k - TP_LARGE_MIN_CLASS];
    char* base = NULL;
    size_t committed = 0;
    /* Prefer the most recent warm block (LIFO), else any cold one. */
    for(int i = list->length - 1; i >= 0; i--) {
        if(list->items[i].committed != 0 || i == 0) {
            base = list->items[i].base;
            committed = list->items[i].committed;
            list->items[i] = list->items[--list->length];
            break;
        }
    }
    if(base == NULL) {
        if((size_t)(large_next - (char*)large_base) > TP_LARGE_SPAN - reserved) return NULL;
        base = large_next;
        large_next += reserved;
    }
    large_warm -= committed;
#if TP_THP
    /* Before the header, below, touches the first page. */
    os_huge_pages(base, reserved, need >= TP_LARGE_HUGE_MIN);
#endif
    if(committed < need) {
        /* Commit geometrically: a growing block crosses few boundaries. */
        size_t target = committed * 2 > need ? committed * 2 : need;
        if(target > reserved) target = reserved;
        if(!os_commit(base, committed, target)) {
            os_decommit(base, committed);
            free_list_push(list, base, 0);
            return NULL;
        }
        committed = target;
    }
    LargeHeader* header = (LargeHeader*)base;
    header->reserved = reserved;
    header->committed = committed;
    header->size = 0;
    return header;
}

/* Called with the lock held. `keep_pages`: the block may stay warm. */
static void reservation_give(LargeHeader* header, bool keep_pages) {
    char* base = (char*)header;
    size_t committed = header->committed;
    const int k = class_of(header->reserved);
    if(!keep_pages || large_warm + committed > TP_LARGE_RETAIN) {
        os_decommit(base, committed);
        committed = 0;
    }
    if(!free_list_push(&large_free[k - TP_LARGE_MIN_CLASS], base, committed)) {
        /* No memory for the free list: drop the pages, leak the address range. */
        if(committed != 0) os_decommit(base, committed);
        return;
    }
    large_warm += committed;
}

static size_t reservation_for(size_t size) {
    size_t want = (size + TP_LARGE_HEADER) * TP_LARGE_HEADROOM;
    return want < TP_LARGE_MIN_RESERVE ? TP_LARGE_MIN_RESERVE : want;
}

static size_t commit_for(size_t size) { return round_up(size + TP_LARGE_HEADER, large_page); }

static void large_init(void);

static void* large_alloc(size_t size) {
    const int k = class_of(reservation_for(size));
    if(k > TP_LARGE_MAX_CLASS) return NULL;
    large_acquire();
    if(large_base == UINTPTR_MAX) large_init();
    if(large_unavailable) {
        large_release();
        return NULL;
    }
    LargeHeader* header = reservation_take(k, commit_for(size));
    large_release();
    if(header == NULL) return NULL;
    header->size = size;
    return (char*)header + TP_LARGE_HEADER;
}

static void large_free_block(void* p, bool keep_pages) {
    LargeHeader* header = (LargeHeader*)((char*)p - TP_LARGE_HEADER);
    large_acquire();
    reservation_give(header, keep_pages);
    large_release();
}

/* Resize a large block; NULL (and `p` unchanged) on failure. */
static void* large_resize(void* p, size_t size) {
    LargeHeader* header = (LargeHeader*)((char*)p - TP_LARGE_HEADER);
    const size_t need = commit_for(size);
    if(size < TP_LARGE_MIN / 4) {
        /* Shrunk far below the threshold: back to mimalloc. */
        void* q = mi_malloc(size);
        if(q == NULL) return NULL;
        memcpy(q, p, size);
        large_free_block(p, true);
        return q;
    }
    if(need <= header->reserved) {
        if(need > header->committed) {
            size_t target = header->committed * 2 > need ? header->committed * 2 : need;
            if(target > header->reserved) target = header->reserved;
            if(!os_commit((char*)header, header->committed, target)) return NULL;
            header->committed = target;
        }
#if TP_THP
        if((need >= TP_LARGE_HUGE_MIN) != (commit_for(header->size) >= TP_LARGE_HUGE_MIN))
            os_huge_pages((char*)header, header->reserved, need >= TP_LARGE_HUGE_MIN);
#endif
        header->size = size;
        return p;
    }
    /* Past the reservation: move to a bigger one. */
    const int k = class_of(reservation_for(size));
    LargeHeader* moved = NULL;
    if(k <= TP_LARGE_MAX_CLASS) {
        large_acquire();
        moved = reservation_take(k, need);
        large_release();
    }
    if(moved == NULL) {
        /* The range is full: continue in mimalloc. */
        void* q = mi_malloc(size);
        if(q == NULL) return NULL;
        memcpy(q, p, header->size);
        large_free_block(p, true);
        return q;
    }
    const size_t reserved = moved->reserved, committed = moved->committed;
    const size_t used = round_up(header->size + TP_LARGE_HEADER, large_page);
    const bool remapped = os_move((char*)moved, (char*)header, used);
    /* The header moved with the pages: rewrite it. */
    moved->reserved = reserved;
    moved->committed = committed;
    moved->size = size;
    /* Remapped pages are copy-on-write shared with the old range until it is
     * released, so it never stays warm. */
    large_free_block(p, !remapped);
    return (char*)moved + TP_LARGE_HEADER;
}

/* The first large request (with the lock held): reserve the range. Address
 * space only, nothing is committed until a block uses it. */
static void large_init(void) {
    if(large_unavailable) return;
#if defined(_WIN32)
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    large_page = info.dwPageSize;
#else
    long page = sysconf(_SC_PAGESIZE);
    large_page = page > 0 ? (size_t)page : 4096;
#endif
    const uintptr_t base = os_reserve();
    if(base == 0) {
        __atomic_store_n(&large_unavailable, true, __ATOMIC_RELAXED);
        return;
    }
    large_next = (char*)base;
    __atomic_store_n(&large_base, base, __ATOMIC_RELEASE);
}

#endif /* TP_LARGE_ENABLED */

/* --- Allocation callbacks ---------------------------------------------------- */


void* tinypy_alloc(size_t size) {
#if TP_LARGE_ENABLED
    if(size >= TP_LARGE_MIN && !__atomic_load_n(&large_unavailable, __ATOMIC_RELAXED)) {
        void* p = large_alloc(size);
        if(p != NULL) return p;
    }
#endif
    return mi_malloc(size);
}

/* Always mimalloc's: a reused large block is not zeroed. */
void* tinypy_calloc(size_t count, size_t size) { return mi_calloc(count, size); }

void tinypy_free(void* p) {
#if TP_LARGE_ENABLED
    if(large_owns(p)) {
        large_free_block(p, true);
        return;
    }
#endif
    mi_free(p);
}

void* tinypy_realloc(void* p, size_t size) {
#if TP_LARGE_ENABLED
    if(large_owns(p)) {
        if(size == 0) size = 1;
        return large_resize(p, size);
    }
    if(size >= TP_LARGE_MIN && !__atomic_load_n(&large_unavailable, __ATOMIC_RELAXED)) {
        void* q = large_alloc(size);
        if(q != NULL) {
            if(p != NULL) {
                size_t old = mi_usable_size(p);
                memcpy(q, p, old < size ? old : size);
                mi_free(p);
            }
            return q;
        }
    }
#endif
    return tinypy_mimalloc_realloc(p, size);
}

/* --- Options ------------------------------------------------------------------ */

/*
 * Freed memory below 512 KB returns to the OS after this many milliseconds
 * unused (arena memory after four times as long: mi_option_arena_purge_mult).
 * mimalloc-pprof's scavenger thread purges while the program is idle: 300k
 * freed small dicts went from 102 MB to 14 MB within the second, where a 10 s
 * delay kept them for 40 s. No benchmark changed speed against 10 s.
 * (Large container buffers live in their own reservations, above, and return
 * their pages as soon as they are freed.)
 */
#define TINYPY_MI_PURGE_DELAY_MS 100

#if TP_THP
/* mimalloc's first arena, reserved here so that its address is known. */
static char* arena_base;
static size_t arena_bytes;
static size_t arena_huge_after = TP_ARENA_HUGE_AFTER;
static bool arena_is_huge;
static bool arena_tried;

/* Whether the system gives out memory it has not committed (mimalloc's own
 * test): only then does mimalloc map an arena readable and writable at once,
 * which is what makes it ask for huge pages. */
static bool os_overcommits(void) {
    char mode = '0';
    const int fd = open("/proc/sys/vm/overcommit_memory", O_RDONLY | O_CLOEXEC);
    if(fd >= 0) {
        if(read(fd, &mode, 1) != 1) mode = '0';
        close(fd);
    }
    return mode == '0' || mode == '1';
}

/*
 * The arena mimalloc would reserve at its first allocation, reserved now and
 * without the request for huge pages (allow_large = false), then advised
 * against them. Same size, same kind of memory; mimalloc goes on to reserve
 * the next ones by itself, as always, when this one is full (1 GiB).
 * py_initialize() runs before TinyPy allocates anything, so this is the first
 * arena. If it is not (an embedder's earlier mi_malloc), this one is simply
 * the second and the first keeps mimalloc's advice.
 */
static void arena_reserve(void) {
    if(arena_tried) return;
    arena_tried = true;
    const char* after = getenv("TINYPY_HUGE_PAGES_AFTER_MB");
    if(after != NULL && after[0] != '\0') arena_huge_after = (size_t)strtoull(after, NULL, 10) << 20;
    if(getenv("MIMALLOC_ALLOW_THP") != NULL || !os_overcommits()) return; /* the user's choice; no request to undo */
    const size_t bytes = mi_option_get_size(mi_option_arena_reserve);
    mi_arena_id_t id;
    if(bytes == 0 || mi_reserve_os_memory_ex(bytes, true, false, false, &id) != 0) return;
    size_t size = 0;
    char* start = mi_arena_area(id, &size);
    if(start == NULL || size == 0) return;
    if(arena_huge_after == 0) {
        madvise(start, size, MADV_HUGEPAGE);
        return;
    }
    if(madvise(start, size, MADV_NOHUGEPAGE) != 0) return;
    arena_bytes = size;
    __atomic_store_n(&arena_base, start, __ATOMIC_RELEASE);
}

/* Called by the collector after each collection with the bytes it knows
 * alive (heap objects and the buffers of containers). */
void tinypy_mimalloc_heap_size(size_t bytes) {
    if(bytes < arena_huge_after || arena_base == NULL) return;
    if(__atomic_exchange_n(&arena_is_huge, true, __ATOMIC_ACQ_REL)) return;
    madvise(arena_base, arena_bytes, MADV_HUGEPAGE);
}
#else
void tinypy_mimalloc_heap_size(size_t bytes) { (void)bytes; }
#endif

/* Called by py_initialize(). */
void tinypy_mimalloc_configure(void) {
    /* mimalloc reads its options when the process loads, before main():
     * mi_option_set_default() is too late here, so set the option unless
     * the environment chose (MIMALLOC_PURGE_DELAY, or its old name). */
    if(getenv("MIMALLOC_PURGE_DELAY") == NULL && getenv("MIMALLOC_RESET_DELAY") == NULL)
        mi_option_set(mi_option_purge_delay, TINYPY_MI_PURGE_DELAY_MS);
#if TP_THP
    arena_reserve();
#endif
}
