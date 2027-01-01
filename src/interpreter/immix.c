/* Anonymous mappings and madvise are extensions hidden by strict C/POSIX
 * modes. Feature-test macros must precede every system header (including
 * those reached through our own headers). */
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE 1
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "tinypy/interpreter/immix.h"

#include "tinypy/config.h"
#include "tinypy/common/utils.h"
#include "tinypy/tinypy.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#if !defined(MAP_ANONYMOUS) && defined(MAP_ANON)
#define MAP_ANONYMOUS MAP_ANON
#endif
#if defined(MAP_ANONYMOUS)
#define IMMIX_MMAP 1
#endif
#endif

#define IMMIX_CHUNK_BLOCKS 16 /* 512 KB per OS allocation */
#define IMMIX_CHUNK_SIZE ((size_t)IMMIX_CHUNK_BLOCKS * TINYPY_IMMIX_BLOCK_SIZE)

enum { BLOCK_FREE = 0, BLOCK_RECYCLABLE = 1, BLOCK_IN_USE = 2 };
/* ImmixBlock::evacuate: every object may move (defragmentation), or only the
 * young ones (a block allocated into since the last collection). */
enum { IMMIX_EVACUATE_NONE = 0, IMMIX_EVACUATE_ALL = 1, IMMIX_EVACUATE_YOUNG = 2 };

struct ImmixBlock {
    uint8_t lines[TINYPY_IMMIX_LINES]; /* must start the block: see object.h */
    ImmixBlock* next;
    uint16_t live_lines;
    uint8_t state;
    /* Evacuation candidate of the current collection (IMMIX_EVACUATE_*); its
     * lines that a conservative root points into are pinned (objects there stay). */
    uint8_t evacuate;
    uint8_t pinned[TINYPY_IMMIX_LINES / 8];
};

_Static_assert(offsetof(ImmixBlock, lines) == 0, "the line table must start the block");

/* Lines covered by the block header are never handed out. */
#define IMMIX_FIRST_LINE ((int)((sizeof(ImmixBlock) + TINYPY_IMMIX_LINE_SIZE - 1) / TINYPY_IMMIX_LINE_SIZE))
#define IMMIX_USABLE_LINES (TINYPY_IMMIX_LINES - IMMIX_FIRST_LINE)

typedef struct ImmixChunk {
    void* raw;    /* what the OS (or malloc) returned */
    char* blocks; /* first block, aligned to TINYPY_IMMIX_BLOCK_SIZE */
    /* Bit i: block i was returned to the OS; its header must not be read. */
    uint32_t decommitted;
} ImmixChunk;

/* ------------------------------------------------------------------------- */
/* Chunks                                                                     */

static ImmixChunk immix_chunk_map(void) {
    ImmixChunk chunk = {NULL, NULL, 0};
#if defined(_WIN32)
    /* VirtualAlloc returns allocation-granularity (64 KB) aligned memory. */
    chunk.raw = VirtualAlloc(NULL, IMMIX_CHUNK_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    chunk.blocks = chunk.raw;
#elif defined(IMMIX_MMAP)
    const size_t mapped = IMMIX_CHUNK_SIZE + TINYPY_IMMIX_BLOCK_SIZE;
    char* raw = mmap(NULL, mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if(raw == MAP_FAILED) return chunk;
    char* aligned = (char*)(((uintptr_t)raw + TINYPY_IMMIX_BLOCK_SIZE - 1) & ~(uintptr_t)(TINYPY_IMMIX_BLOCK_SIZE - 1));
    if(aligned > raw) munmap(raw, (size_t)(aligned - raw));
    char* end = raw + mapped;
    char* chunk_end = aligned + IMMIX_CHUNK_SIZE;
    if(end > chunk_end) munmap(chunk_end, (size_t)(end - chunk_end));
    chunk.raw = aligned;
    chunk.blocks = aligned;
#else
    char* raw = py_malloc(IMMIX_CHUNK_SIZE + TINYPY_IMMIX_BLOCK_SIZE);
    if(raw == NULL) return chunk;
    chunk.raw = raw;
    chunk.blocks = (char*)(((uintptr_t)raw + TINYPY_IMMIX_BLOCK_SIZE - 1) & ~(uintptr_t)(TINYPY_IMMIX_BLOCK_SIZE - 1));
    for(int i = 0; i < IMMIX_CHUNK_BLOCKS; i++)
        memset(chunk.blocks + (size_t)i * TINYPY_IMMIX_BLOCK_SIZE, 0, sizeof(ImmixBlock));
#endif
    return chunk;
}

static void immix_chunk_unmap(ImmixChunk* chunk) {
#if defined(_WIN32)
    VirtualFree(chunk->raw, 0, MEM_RELEASE);
#elif defined(IMMIX_MMAP)
    munmap(chunk->raw, IMMIX_CHUNK_SIZE);
#else
    py_free(chunk->raw);
#endif
}

void* ImmixOs__map(size_t bytes) {
#if defined(_WIN32)
    return VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#elif defined(IMMIX_MMAP)
    void* memory = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if(memory == MAP_FAILED) return NULL;
#if defined(__linux__) && defined(MADV_NOHUGEPAGE)
    /* Only the pages a program reaches should be resident (the value stack:
     * 4 MB of which a program uses the first kilobytes): where the system
     * gives huge pages to every mapping, the first one touched would be 2 MB. */
    madvise(memory, bytes, MADV_NOHUGEPAGE);
#endif
    return memory;
#else
    return py_malloc(bytes);
#endif
}

void ImmixOs__unmap(void* memory, size_t bytes) {
    if(memory == NULL) return;
#if defined(_WIN32)
    (void)bytes;
    VirtualFree(memory, 0, MEM_RELEASE);
#elif defined(IMMIX_MMAP)
    munmap(memory, bytes);
#else
    (void)bytes;
    py_free(memory);
#endif
}

static ImmixBlock* immix_block_at(const ImmixChunk* chunk, int i) {
    return (ImmixBlock*)(chunk->blocks + (size_t)i * TINYPY_IMMIX_BLOCK_SIZE);
}

static bool immix_is_decommitted(const ImmixChunk* chunk, int i) { return (chunk->decommitted >> i) & 1u; }

static int immix_popcount16(uint32_t x) {
    int n = 0;
    for(; x != 0; x &= x - 1) n++;
    return n;
}

/* Return a free block's memory to the OS (the address range stays reserved). */
static bool immix_decommit(ImmixSpace* self, ImmixChunk* chunk, int i) {
    void* block = immix_block_at(chunk, i);
#if defined(_WIN32)
    if(!VirtualFree(block, TINYPY_IMMIX_BLOCK_SIZE, MEM_DECOMMIT)) return false;
#elif defined(IMMIX_MMAP) && defined(MADV_DONTNEED)
    if(madvise(block, TINYPY_IMMIX_BLOCK_SIZE, MADV_DONTNEED) != 0) return false;
#else
    (void)block;
    return false; /* Retain the block when the platform cannot discard it. */
#endif
    chunk->decommitted |= 1u << i;
    self->decommitted_count++;
    return true;
}

/* A decommitted block, committed again: zeroed, so every line is free. */
static ImmixBlock* immix_recommit(ImmixSpace* self) {
    for(int c = 0; c < self->chunks.length; c++) {
        ImmixChunk* chunk = c11__getitem(ImmixChunk*, &self->chunks, c);
        if(chunk->decommitted == 0) continue;
        int i = 0;
        while(!immix_is_decommitted(chunk, i)) i++;
        void* block = immix_block_at(chunk, i);
#if defined(_WIN32)
        if(VirtualAlloc(block, TINYPY_IMMIX_BLOCK_SIZE, MEM_COMMIT, PAGE_READWRITE) == NULL) return NULL;
#endif
        chunk->decommitted &= ~(1u << i);
        self->decommitted_count--;
        return (ImmixBlock*)block;
    }
    return NULL;
}
static void immix_push_free(ImmixSpace* self, ImmixBlock* block) {
    block->state = BLOCK_FREE;
    block->live_lines = 0;
    block->next = self->free_blocks;
    self->free_blocks = block;
    self->free_count++;
}

static void immix_grow(ImmixSpace* self) {
    ImmixChunk* chunk = py_malloc(sizeof(ImmixChunk));
    if(chunk == NULL) c11__abort("immix: out of memory");
    *chunk = immix_chunk_map();
    if(chunk->blocks == NULL) c11__abort("immix: out of memory");
    /* Sorted by address: conservative roots are looked up by binary search. */
    int at = self->chunks.length;
    while(at > 0 && c11__getitem(ImmixChunk*, &self->chunks, at - 1)->blocks > chunk->blocks) at--;
    c11_vector__insert(ImmixChunk*, &self->chunks, at, chunk);
    self->block_count += IMMIX_CHUNK_BLOCKS;
    /* Fresh OS pages are zeroed: every line is free (epoch 0 never marks). */
    for(int i = IMMIX_CHUNK_BLOCKS - 1; i >= 0; i--) immix_push_free(self, immix_block_at(chunk, i));
}

static ImmixBlock* immix_take_free(ImmixSpace* self) {
    self->blocks_taken++;
    if(self->free_blocks == NULL && self->decommitted_count > 0) {
        ImmixBlock* block = immix_recommit(self);
        if(block != NULL) immix_push_free(self, block);
    }
    if(self->free_blocks == NULL) immix_grow(self);
    ImmixBlock* block = self->free_blocks;
    self->free_blocks = block->next;
    self->free_count--;
    block->state = BLOCK_IN_USE;
    c11_vector__push(ImmixBlock*, &self->used_blocks, block);
    return block;
}

/* Take the next recyclable block for an allocator (its holes are free lines). */
static ImmixBlock* immix_take_recyclable(ImmixSpace* self) {
    ImmixBlock* block = self->recyclable;
    if(block == NULL) return NULL;
    self->blocks_taken++;
    self->recyclable = block->next;
    self->recyclable_count--;
    block->state = BLOCK_IN_USE;
    c11_vector__push(ImmixBlock*, &self->used_blocks, block);
    return block;
}

/* ------------------------------------------------------------------------- */
/* Allocation                                                                 */

void ImmixSpace__ctor(ImmixSpace* self) {
    memset(self, 0, sizeof(*self));
    c11_vector__ctor(&self->chunks, sizeof(ImmixChunk*));
    c11_vector__ctor(&self->used_blocks, sizeof(ImmixBlock*));
    self->epoch = 1;
}

void ImmixSpace__dtor(ImmixSpace* self) {
    for(int i = 0; i < self->chunks.length; i++) {
        ImmixChunk* chunk = c11__getitem(ImmixChunk*, &self->chunks, i);
        immix_chunk_unmap(chunk);
        py_free(chunk);
    }
    c11_vector__dtor(&self->chunks);
    c11_vector__dtor(&self->used_blocks);
    memset(self, 0, sizeof(*self));
}

/* Move `a` to the next run of free lines of its block; false at the block end. */
static bool immix_next_hole(const ImmixSpace* self, ImmixAllocator* a) {
    const ImmixBlock* block = a->block;
    const uint8_t epoch = self->epoch;
    int line = a->line;
    while(line < TINYPY_IMMIX_LINES && block->lines[line] == epoch) line++;
    if(line >= TINYPY_IMMIX_LINES) return false;
    int end = line + 1;
    while(end < TINYPY_IMMIX_LINES && block->lines[end] != epoch) end++;
    a->cursor = (char*)block + (size_t)line * TINYPY_IMMIX_LINE_SIZE;
    a->limit = (char*)block + (size_t)end * TINYPY_IMMIX_LINE_SIZE;
    a->line = end;
    return true;
}

void* ImmixSpace__alloc_slow(ImmixSpace* self, size_t size) {
    assert(size % 8 == 0 && size <= TINYPY_IMMIX_MAX_OBJECT);
    if(size > TINYPY_IMMIX_LINE_SIZE) {
        /* Medium object that missed the current hole: overflow allocation. */
        ImmixAllocator* o = &self->overflow;
        if((size_t)(o->limit - o->cursor) < size) {
            ImmixBlock* block = immix_take_free(self);
            o->block = block;
            o->cursor = (char*)block + (size_t)IMMIX_FIRST_LINE * TINYPY_IMMIX_LINE_SIZE;
            o->limit = (char*)block + TINYPY_IMMIX_BLOCK_SIZE;
            o->line = TINYPY_IMMIX_LINES;
        }
        char* result = o->cursor;
        o->cursor += size;
        return result;
    }
    ImmixAllocator* a = &self->small;
    for(;;) {
        /* A small object fits any hole: holes are whole lines. */
        if(a->block != NULL && immix_next_hole(self, a)) {
            char* result = a->cursor;
            a->cursor += size;
            return result;
        }
        ImmixBlock* block = immix_take_recyclable(self);
        if(block == NULL) block = immix_take_free(self);
        a->block = block;
        a->line = IMMIX_FIRST_LINE;
    }
}

/* ------------------------------------------------------------------------- */
/* Evacuation                                                                 */

/* Parallel marking: the block lists are shared by the markers' allocators. */
static void immix_lock(ImmixSpace* self) {
#if TINYPY_GC_PARALLEL
    if(!self->shared) return;
    while(__atomic_exchange_n(&self->lock, 1, __ATOMIC_ACQUIRE)) {
        while(__atomic_load_n(&self->lock, __ATOMIC_RELAXED)) {
#if defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_pause();
#endif
        }
    }
#else
    (void)self;
#endif
}

static void immix_unlock(ImmixSpace* self) {
#if TINYPY_GC_PARALLEL
    if(self->shared) __atomic_store_n(&self->lock, 0, __ATOMIC_RELEASE);
#else
    (void)self;
#endif
}

static ImmixBlock* immix_take_free_locked(ImmixSpace* self) {
    immix_lock(self);
    ImmixBlock* block = immix_take_free(self);
    immix_unlock(self);
    return block;
}

void* ImmixSpace__alloc_evac(ImmixSpace* self, ImmixAllocator* e, ImmixAllocator* medium, size_t size) {
    if((size_t)(e->limit - e->cursor) >= size) {
        char* result = e->cursor;
        e->cursor += size;
        return result;
    }
    /*
     * Never into a candidate. With valid line tables (minor collections) small
     * copies fill the holes of recyclable blocks, as allocation does: survivors
     * of each minor collection must not take a free block of their own, which
     * the dead among them would keep from being free until the next major.
     * A block taken by an allocator is its own: no other marker writes copies
     * there, and a minor collection marks no line of a recyclable block.
     */
    if(self->evac_into_holes && size <= TINYPY_IMMIX_LINE_SIZE) {
        for(;;) {
            if(e->block != NULL && immix_next_hole(self, e)) {
                char* result = e->cursor;
                e->cursor += size;
                return result;
            }
            immix_lock(self);
            ImmixBlock* block = immix_take_recyclable(self);
            if(block == NULL) block = immix_take_free(self);
            immix_unlock(self);
            e->block = block;
            e->line = IMMIX_FIRST_LINE;
        }
    }
    ImmixAllocator* m = size <= TINYPY_IMMIX_LINE_SIZE ? e : medium;
    if((size_t)(m->limit - m->cursor) < size) {
        ImmixBlock* block = immix_take_free_locked(self);
        m->block = block;
        m->cursor = (char*)block + (size_t)IMMIX_FIRST_LINE * TINYPY_IMMIX_LINE_SIZE;
        m->limit = (char*)block + TINYPY_IMMIX_BLOCK_SIZE;
        m->line = TINYPY_IMMIX_LINES;
    }
    char* result = m->cursor;
    m->cursor += size;
    return result;
}

static int immix_compare_live(const void* a, const void* b) {
    const ImmixBlock* x = *(ImmixBlock* const*)a;
    const ImmixBlock* y = *(ImmixBlock* const*)b;
    return (int)x->live_lines - (int)y->live_lines;
}

static void immix_make_candidate(ImmixBlock* block, uint8_t kind) {
    block->evacuate = kind;
    memset(block->pinned, 0, sizeof(block->pinned));
}

int ImmixSpace__select_young(ImmixSpace* self) {
    int count = 0;
    for(int i = 0; i < self->used_blocks.length; i++) {
        ImmixBlock* block = c11__getitem(ImmixBlock*, &self->used_blocks, i);
        if(block->evacuate != IMMIX_EVACUATE_NONE) continue;
        immix_make_candidate(block, IMMIX_EVACUATE_YOUNG);
        count++;
    }
    return count;
}

int ImmixSpace__select_evacuation(ImmixSpace* self, bool all) {
    int count = 0;
    if(all) {
        for(int c = 0; c < self->chunks.length; c++) {
            ImmixChunk* chunk = c11__getitem(ImmixChunk*, &self->chunks, c);
            for(int i = 0; i < IMMIX_CHUNK_BLOCKS; i++) {
                if(immix_is_decommitted(chunk, i)) continue;
                ImmixBlock* block = immix_block_at(chunk, i);
                if(block->state == BLOCK_FREE) continue;
                immix_make_candidate(block, IMMIX_EVACUATE_ALL);
                count++;
            }
        }
        return count;
    }
    /*
     * Opportunistic defragmentation (Immix): the recyclable blocks untouched
     * since the last sweep, sparsest first, as long as their live lines fit
     * in the free blocks we already have, and only when their holes are a
     * noticeable part of the heap.
     */
    if(self->recyclable_count == 0) return 0;
    ImmixBlock** blocks = py_malloc((size_t)self->recyclable_count * sizeof(ImmixBlock*));
    if(blocks == NULL) return 0;
    int n = 0;
    size_t hole_lines = 0;
    for(ImmixBlock* b = self->recyclable; b != NULL && n < self->recyclable_count; b = b->next) {
        if(b->live_lines * 2 > IMMIX_USABLE_LINES) continue; /* at least half empty */
        blocks[n++] = b;
        hole_lines += (size_t)(IMMIX_USABLE_LINES - b->live_lines);
    }
    const size_t total_lines = (size_t)self->block_count * IMMIX_USABLE_LINES;
    if(n == 0 || hole_lines * 10 < total_lines) {
        py_free(blocks);
        return 0;
    }
    qsort(blocks, (size_t)n, sizeof(ImmixBlock*), immix_compare_live);
    /* Copies go to free blocks (growing the heap if needed); each candidate is at
     * most half full, so this costs at most half of what it frees. Bound the
     * temporary growth to a quarter of the heap per collection. */
    int budget_blocks = self->block_count / 4;
    if(budget_blocks < self->free_count) budget_blocks = self->free_count;
    if(budget_blocks < IMMIX_CHUNK_BLOCKS) budget_blocks = IMMIX_CHUNK_BLOCKS;
    size_t budget = (size_t)budget_blocks * IMMIX_USABLE_LINES;
    for(int i = 0; i < n; i++) {
        if(blocks[i]->live_lines > budget) break;
        budget -= blocks[i]->live_lines;
        immix_make_candidate(blocks[i], IMMIX_EVACUATE_ALL);
        count++;
    }
    py_free(blocks);
    return count;
}

static void immix_pin_address(ImmixSpace* self, uintptr_t address) {
    int lo = 0, hi = self->chunks.length - 1;
    while(lo <= hi) {
        const int mid = (lo + hi) >> 1;
        const ImmixChunk* chunk = c11__getitem(ImmixChunk*, &self->chunks, mid);
        const uintptr_t start = (uintptr_t)chunk->blocks;
        if(address < start) {
            hi = mid - 1;
        } else if(address >= start + IMMIX_CHUNK_SIZE) {
            lo = mid + 1;
        } else {
            const int index = (int)((address - start) / TINYPY_IMMIX_BLOCK_SIZE);
            if(immix_is_decommitted(chunk, index)) return;
            ImmixBlock* block = (ImmixBlock*)(address & ~(uintptr_t)(TINYPY_IMMIX_BLOCK_SIZE - 1));
            if(!block->evacuate) return;
            const unsigned line = (unsigned)((address - (uintptr_t)block) >> TINYPY_IMMIX_LINE_BITS);
            block->pinned[line >> 3] |= (uint8_t)(1u << (line & 7u));
            return;
        }
    }
}

/* Scans whole native stack frames, including AddressSanitizer's redzones. */
#if defined(__clang__) || defined(__GNUC__)
__attribute__((no_sanitize("address")))
#endif
void ImmixSpace__pin_words(ImmixSpace* self, const void* from, const void* to) {
    if(self->chunks.length == 0) return;
    /* Most words are not heap addresses: filter by the heap's address range. */
    const uintptr_t heap_lo = (uintptr_t)c11__getitem(ImmixChunk*, &self->chunks, 0)->blocks;
    const uintptr_t heap_hi =
        (uintptr_t)c11__getitem(ImmixChunk*, &self->chunks, self->chunks.length - 1)->blocks + IMMIX_CHUNK_SIZE;
    uintptr_t p = ((uintptr_t)from + sizeof(void*) - 1) & ~(uintptr_t)(sizeof(void*) - 1);
    for(; p + sizeof(void*) <= (uintptr_t)to; p += sizeof(void*)) {
        const uintptr_t word = *(const uintptr_t*)p;
        if(word - heap_lo < heap_hi - heap_lo) immix_pin_address(self, word);
    }
}

bool ImmixSpace__can_evacuate(const void* object, size_t size, bool young) {
    const uintptr_t addr = (uintptr_t)object;
    const ImmixBlock* block = (const ImmixBlock*)(addr & ~(uintptr_t)(TINYPY_IMMIX_BLOCK_SIZE - 1));
    if(block->evacuate == IMMIX_EVACUATE_NONE) return false;
    if(block->evacuate == IMMIX_EVACUATE_YOUNG && !young) return false;
    const unsigned first = (unsigned)((addr - (uintptr_t)block) >> TINYPY_IMMIX_LINE_BITS);
    const unsigned last = (unsigned)((addr - (uintptr_t)block + size - 1) >> TINYPY_IMMIX_LINE_BITS);
    for(unsigned line = first; line <= last; line++)
        if(block->pinned[line >> 3] & (1u << (line & 7u))) return false;
    return true;
}

/* ------------------------------------------------------------------------- */
/* Collection                                                                 */

uint8_t ImmixSpace__begin_collection(ImmixSpace* self) {
    self->epoch = self->epoch == 255 ? 1 : (uint8_t)(self->epoch + 1);
    return self->epoch;
}

/* Stress modes: the old copies of evacuated objects must never be read again. */
static void immix_poison_free_lines(ImmixBlock* block, uint8_t epoch) {
    for(int l = IMMIX_FIRST_LINE; l < TINYPY_IMMIX_LINES; l++)
        if(block->lines[l] != epoch) memset((char*)block + (size_t)l * TINYPY_IMMIX_LINE_SIZE, 0xDB, TINYPY_IMMIX_LINE_SIZE);
}

static int immix_sweep_block(ImmixBlock* block, uint8_t epoch) {
    int live = 0;
    /* Normalize while counting: dead lines go back to 0, so an epoch that
     * wraps around can never find a stale mark equal to itself. */
    for(int i = IMMIX_FIRST_LINE; i < TINYPY_IMMIX_LINES; i++) {
        const bool is_live = block->lines[i] == epoch;
        live += is_live;
        block->lines[i] = is_live ? epoch : 0;
    }
    return live;
}

void ImmixSpace__sweep_minor(ImmixSpace* self) {
    /*
     * Only young objects were marked, and they live in the blocks the
     * allocators took since the last sweep: every other block, and its place
     * in the free/recyclable lists, is unchanged.
     */
    const uint8_t epoch = self->epoch;
    memset(&self->small, 0, sizeof(self->small));
    memset(&self->overflow, 0, sizeof(self->overflow));
    memset(&self->evac, 0, sizeof(self->evac));
    memset(&self->evac_medium, 0, sizeof(self->evac_medium));
    for(int i = 0; i < self->used_blocks.length; i++) {
        ImmixBlock* block = c11__getitem(ImmixBlock*, &self->used_blocks, i);
        if(block->evacuate != IMMIX_EVACUATE_NONE) {
            if(self->poison) immix_poison_free_lines(block, epoch);
            block->evacuate = IMMIX_EVACUATE_NONE;
        }
        const int live = immix_sweep_block(block, epoch);
        block->live_lines = (uint16_t)live;
        if(live == 0) {
            immix_push_free(self, block);
        } else if(live < IMMIX_USABLE_LINES) {
            block->state = BLOCK_RECYCLABLE;
            block->next = self->recyclable;
            self->recyclable = block;
            self->recyclable_count++;
        } else {
            block->state = BLOCK_IN_USE;
        }
    }
    self->used_blocks.length = 0;
    self->blocks_taken = 0;
}

void ImmixSpace__sweep(ImmixSpace* self, int keep_free_blocks) {
    const uint8_t epoch = self->epoch;
    self->used_blocks.length = 0;
    memset(&self->small, 0, sizeof(self->small));
    memset(&self->overflow, 0, sizeof(self->overflow));
    memset(&self->evac, 0, sizeof(self->evac));
    memset(&self->evac_medium, 0, sizeof(self->evac_medium));
    self->recyclable = NULL;
    self->free_blocks = NULL;
    self->recyclable_count = 0;
    self->free_count = 0;

    size_t live_lines = 0;
    int committed_free = 0;
    for(int c = 0; c < self->chunks.length; c++) {
        ImmixChunk* chunk = c11__getitem(ImmixChunk*, &self->chunks, c);
        for(int i = 0; i < IMMIX_CHUNK_BLOCKS; i++) {
            if(immix_is_decommitted(chunk, i)) continue;
            ImmixBlock* block = immix_block_at(chunk, i);
            if(block->evacuate != IMMIX_EVACUATE_NONE && self->poison) immix_poison_free_lines(block, epoch);
            block->evacuate = IMMIX_EVACUATE_NONE;
            const int live = immix_sweep_block(block, epoch);
            block->live_lines = (uint16_t)live;
            live_lines += (size_t)live;
            if(live == 0) {
                block->state = BLOCK_FREE;
                committed_free++;
            } else if(live < IMMIX_USABLE_LINES) {
                block->state = BLOCK_RECYCLABLE;
                block->next = self->recyclable;
                self->recyclable = block;
                self->recyclable_count++;
            } else {
                block->state = BLOCK_IN_USE;
            }
        }
    }
    self->live_bytes_estimate = live_lines * TINYPY_IMMIX_LINE_SIZE;
    self->blocks_taken = 0;

    /*
     * Keep enough committed free blocks for the next cycle (re-committing
     * them would page-fault every cycle): what the heap expects to allocate
     * before the next collection, a quarter of the live blocks, and at least
     * one chunk. Whole free chunks beyond that go back to the OS; single free
     * blocks beyond it are decommitted.
     */
    const int used_blocks = (int)((live_lines + IMMIX_USABLE_LINES - 1) / IMMIX_USABLE_LINES);
    int keep_free = used_blocks / 4;
    if(keep_free < keep_free_blocks) keep_free = keep_free_blocks;
    if(keep_free < IMMIX_CHUNK_BLOCKS) keep_free = IMMIX_CHUNK_BLOCKS;
    for(int c = 0; c < self->chunks.length;) {
        ImmixChunk* chunk = c11__getitem(ImmixChunk*, &self->chunks, c);
        int free_here = 0;
        bool empty = true;
        for(int i = 0; i < IMMIX_CHUNK_BLOCKS && empty; i++) {
            if(immix_is_decommitted(chunk, i)) continue;
            if(immix_block_at(chunk, i)->state != BLOCK_FREE) empty = false;
            else free_here++;
        }
        if(empty && committed_free - free_here >= keep_free) {
            self->decommitted_count -= immix_popcount16(chunk->decommitted);
            immix_chunk_unmap(chunk);
            py_free(chunk);
            c11_vector__erase(ImmixChunk*, &self->chunks, c);
            self->block_count -= IMMIX_CHUNK_BLOCKS;
            committed_free -= free_here;
            continue;
        }
        c++;
    }
    /* Lowest addresses stay committed (and are reused first): allocation
     * stays compact, and the rest of the free blocks are decommitted. */
    int kept = 0;
    for(int c = 0; c < self->chunks.length; c++) {
        ImmixChunk* chunk = c11__getitem(ImmixChunk*, &self->chunks, c);
        for(int i = 0; i < IMMIX_CHUNK_BLOCKS; i++) {
            if(immix_is_decommitted(chunk, i)) continue;
            ImmixBlock* block = immix_block_at(chunk, i);
            if(block->state != BLOCK_FREE) continue;
            if(kept < keep_free || !immix_decommit(self, chunk, i)) kept++;
        }
    }
    for(int c = self->chunks.length - 1; c >= 0; c--) {
        ImmixChunk* chunk = c11__getitem(ImmixChunk*, &self->chunks, c);
        for(int i = IMMIX_CHUNK_BLOCKS - 1; i >= 0; i--) {
            if(immix_is_decommitted(chunk, i)) continue;
            ImmixBlock* block = immix_block_at(chunk, i);
            if(block->state == BLOCK_FREE) immix_push_free(self, block);
        }
    }
}
size_t ImmixSpace__committed_bytes(const ImmixSpace* self) {
    return (size_t)self->chunks.length * IMMIX_CHUNK_SIZE - (size_t)self->decommitted_count * TINYPY_IMMIX_BLOCK_SIZE;
}
