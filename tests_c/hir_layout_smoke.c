/* Standalone allocation probe. Counts requested arena capacity, including
 * block headers and the thread-local cache, but not libc allocator overhead. */
#include "tinypy/compiler/hir_ssa.h"
#include "tinypy/compiler/arena.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <time.h>

typedef union AllocationHeader {
    max_align_t align;
    size_t bytes;
} AllocationHeader;
static size_t active, peak, allocations, reallocations;
static void record(size_t bytes) {
    active += bytes;
    if(active > peak) peak = active;
}
void* py_malloc(size_t n) {
    assert(n <= SIZE_MAX - sizeof(AllocationHeader));
    AllocationHeader* p = malloc(sizeof(*p) + n);
    if(!p) return NULL;
    p->bytes = n;
    ++allocations;
    record(n);
    return p + 1;
}
void* py_realloc(void* ptr, size_t n) {
    if(!ptr) return py_malloc(n);
    assert(n <= SIZE_MAX - sizeof(AllocationHeader));
    AllocationHeader* old = (AllocationHeader*)ptr - 1;
    size_t previous = old->bytes;
    AllocationHeader* p = realloc(old, sizeof(*p) + n);
    if(!p) return NULL;
    active -= previous;
    p->bytes = n;
    ++reallocations;
    record(n);
    return p + 1;
}
void py_free(void* ptr) {
    if(!ptr) return;
    AllocationHeader* p = (AllocationHeader*)ptr - 1;
    assert(active >= p->bytes);
    active -= p->bytes;
    free(p);
}

static size_t capacity(const FrontendArena* arena) {
    size_t bytes = 0;
    for(const FrontendArenaBlock* b = arena->head; b; b = b->next)
        bytes += sizeof(*b) + b->capacity;
    return bytes;
}

#define OP(name, arg) ((Bytecode){OP_##name, (uint16_t)(arg)})
typedef struct Measurement {
    unsigned n;
    int32_t blocks;
    uint32_t values;
    size_t cfg, ssa, peak, allocations, reallocations;
    double milliseconds;
} Measurement;

static Measurement measure_once(unsigned repetitions, bool branches, bool analyze, bool integers) {
    FrontendArena__trim_cache();
    assert(active == 0);
    peak = allocations = reallocations = 0;
    unsigned n = repetitions * (branches ? 7u : 2u) + 2u;
    Bytecode* code = malloc((size_t)n * sizeof(*code));
    assert(code);
    unsigned at = 0;
    for(unsigned i = 0; i < repetitions; ++i) {
        if(branches) {
            code[at++] = OP(LOAD_FAST, 0);
            code[at++] = OP(POP_JUMP_IF_FALSE, 3);
            code[at++] = integers ? OP(LOAD_SMALL_INT, 1) : OP(LOAD_TRUE, 0);
            code[at++] = OP(JUMP_FORWARD, 2);
            code[at++] = integers ? OP(LOAD_SMALL_INT, 2) : OP(LOAD_FALSE, 0);
            code[at++] = OP(UNARY_NOT, 0);
        } else code[at++] = OP(LOAD_SMALL_INT, i);
        code[at++] = OP(STORE_FAST, 1);
    }
    code[at++] = OP(LOAD_FAST, 1);
    code[at++] = OP(RETURN_VALUE, 0);
    assert(at == n);
    CodeObject co = {0};
    co.source_words = (c11_vector){code, (int)n, (int)n, sizeof(Bytecode)};
    co.nlocals = 2;
    FrontendArena cfg_arena = {0}, graph_arena = {0};
    PyHirCfg cfg; PyHirSsa graph; PyHirCfgError error;
    clock_t start = clock();
    assert(PyHirCfg__build(&cfg, &cfg_arena, &co, 1, &error));
    assert(PyHirSsa__build_structural(&graph, &graph_arena, &cfg));
    if(analyze) assert(PyHirSsa__analyze(&graph, &graph_arena));
    assert(PyHirCfg__verify(&cfg) && PyHirSsa__verify(&graph));
    clock_t end = clock();
    Measurement result = {n, cfg.block_count, graph.value_count, capacity(&cfg_arena), capacity(&graph_arena),
                          peak, allocations, reallocations,
                          1000.0 * (double)(end - start) / CLOCKS_PER_SEC};
    FrontendArena__destroy(&graph_arena);
    FrontendArena__destroy(&cfg_arena);
    FrontendArena__trim_cache();
    assert(active == 0);
    free(code);
    return result;
}

static int compare_time(const void* a, const void* b) {
    double x = *(const double*)a, y = *(const double*)b;
    return (x > y) - (x < y);
}

static void measure(const char* label, unsigned repetitions, bool branches, bool analyze, bool integers) {
    enum { RUNS = 21 };
    double elapsed[RUNS];
    Measurement result = measure_once(repetitions, branches, analyze, integers);
    for(unsigned i = 0; i < RUNS; ++i) {
        result = measure_once(repetitions, branches, analyze, integers);
        elapsed[i] = result.milliseconds;
    }
    qsort(elapsed, RUNS, sizeof(*elapsed), compare_time);
    printf("%s: ops=%u blocks=%d values=%u cfg=%zu ssa=%zu peak=%zu allocs=%zu reallocs=%zu median_cpu_ms=%.3f\n",
           label, result.n, result.blocks, result.values, result.cfg, result.ssa, result.peak,
           result.allocations, result.reallocations, elapsed[RUNS/2]);
}

int main(void) {
    printf("layout: op=%zu cfg_block=%zu cfg_edge=%zu ssa_block=%zu ssa_edge=%zu fact=%zu\n",
           sizeof(PyHirSsaOp), sizeof(PyHirBlock), sizeof(PyHirEdge), sizeof(PyHirSsaBlock),
           sizeof(PyHirSsaEdge), sizeof(PyHirFact));
    measure("small", 1, true, true, true);
    measure("branching", 1000, true, true, true);
    measure("branching_without_integers", 1000, true, true, false);
    measure("large_linear", 50000, false, false, true);
    return 0;
}
