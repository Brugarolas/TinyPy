/* Lookup/build microbenchmark; link against a release libtinypy and its dependencies.
 * Example flags and libraries are the same as tests_c/run_regvm_tests.sh.
 * Run serially. Output is CSV; use repeated runs for timings below a microsecond.
 * The end-to-end workloads are in small_map_compare.py.
 */
#define _POSIX_C_SOURCE 200809L
#include "tinypy/tinypy.h"
#include "tinypy/common/smallmap.h"
#include "tinypy/common/small_map.h"
#include "tinypy/common/name.h"
#include "tinypy/objects/namedict.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static uint64_t string_hash(const void* p, uint64_t seed) {
    const c11_sv* s = p;
    return small_map_hash_bytes(s->data, s->size, seed);
}

static bool string_equal(const void* a, const void* b) {
    return c11__sveq(*(const c11_sv*)a, *(const c11_sv*)b);
}

SMALL_MAP_DEFINE(BenchNameMap, py_Name, int, 4);
SMALL_MAP_DEFINE(BenchIntMap, int, int, 4);
SMALL_MAP_DEFINE(BenchPointerMap, void*, py_i64, 4);
SMALL_MAP_DEFINE_EX(BenchStringMap, c11_sv, int, 4, 16, string_hash, string_equal);
SMALL_MAP_DEFINE(BenchNameValues, py_Name, py_TValue, 4);

typedef struct ScopeIndex { int locals_ref, globals_ref; } ScopeIndex;
#define SMALLMAP_T__HEADER
#define SMALLMAP_T__SOURCE
#define K int
#define V ScopeIndex
#define NAME BenchOldScope
#include "tinypy/xmacros/smallmap.h"
#undef SMALLMAP_T__SOURCE
#undef SMALLMAP_T__HEADER
SMALL_MAP_DEFINE(BenchScope, int, ScopeIndex, 4);

static volatile long sink;

#define BENCH(LABEL, OLD, NEW, KEY) do {                                             \
    OLD old;                                                                        \
    NEW fresh;                                                                      \
    OLD##__ctor(&old);                                                               \
    NEW##_init(&fresh);                                                              \
    double start = now();                                                           \
    for(int i = 0; i < n; i++) {                                                     \
        int k = ((unsigned)i * 4051u) & (n - 1);                                                \
        OLD##__set(&old, KEY, k);                                                    \
    }                                                                               \
    double old_build = (now() - start) * 1e6;                                        \
    start = now();                                                                  \
    for(int i = 0; i < n; i++) {                                                     \
        int k = ((unsigned)i * 4051u) & (n - 1);                                                \
        if(NEW##_insert(&fresh, KEY, k, NULL) == SMALL_MAP_OOM) abort();              \
    }                                                                               \
    double new_build = (now() - start) * 1e6;                                        \
    long sum = 0;                                                                   \
    start = now();                                                                  \
    for(int i = 0; i < lookups; i++) {                                               \
        int k = ((unsigned)i * 4051u) & (n - 1);                                                \
        sum += OLD##__get(&old, KEY, -1);                                            \
    }                                                                               \
    double old_get = (now() - start) * 1e9 / lookups;                                 \
    sink = sum;                                                                     \
    sum = 0;                                                                        \
    start = now();                                                                  \
    for(int i = 0; i < lookups; i++) {                                               \
        int k = ((unsigned)i * 4051u) & (n - 1);                                                \
        const NEW##_value* value = NEW##_get(&fresh, KEY);                           \
        if(!value) abort();                                                         \
        sum += *value;                                                              \
    }                                                                               \
    double new_get = (now() - start) * 1e9 / lookups;                                 \
    sink = sum;                                                                     \
    printf("%s,%d,%.2f,%.2f,%.2f,%.2f,%zu\n", LABEL, n, old_build, new_build,        \
           old_get, new_get, sizeof(fresh));                                         \
    OLD##__dtor(&old);                                                               \
    NEW##_destroy(&fresh);                                                          \
} while(0)

static void bench_scope(int n, int lookups) {
    BenchOldScope old;
    BenchScope fresh;
    BenchOldScope__ctor(&old);
    BenchScope_init(&fresh);
    for(int k = 0; k < n; k++) {
        ScopeIndex value = {k, k + 1};
        BenchOldScope__set(&old, k, value);
        if(BenchScope_insert(&fresh, k, value, NULL) == SMALL_MAP_OOM) abort();
    }
    long sum = 0;
    double start = now();
    for(int i = 0; i < lookups; i++) {
        ScopeIndex* value = BenchOldScope__try_get(&old, ((unsigned)i * 4051u) & (n - 1));
        sum += value->locals_ref;
    }
    double old_get = (now() - start) * 1e9 / lookups;
    sink = sum;
    sum = 0;
    start = now();
    for(int i = 0; i < lookups; i++) {
        const ScopeIndex* value = BenchScope_get(&fresh, ((unsigned)i * 4051u) & (n - 1));
        sum += value->locals_ref;
    }
    double new_get = (now() - start) * 1e9 / lookups;
    sink = sum;
    printf("scope,%d,,,%.2f,%.2f,%zu\n", n, old_get, new_get, sizeof(fresh));
    BenchOldScope__dtor(&old);
    BenchScope_destroy(&fresh);
}

static void bench_namedict(int n, int lookups, py_Name* names) {
    NameDict old;
    BenchNameValues fresh;
    NameDict__ctor(&old, TINYPY_INST_ATTR_LOAD_FACTOR);
    BenchNameValues_init(&fresh);
    for(int k = 0; k < n; k++) {
        py_TValue value;
        py_newint(&value, k);
        NameDict__set(&old, names[k], &value);
        if(BenchNameValues_insert(&fresh, names[k], value, NULL) == SMALL_MAP_OOM) abort();
    }
    long sum = 0;
    double start = now();
    for(int i = 0; i < lookups; i++) {
        py_TValue* value = NameDict__try_get(&old, names[((unsigned)i * 4051u) & (n - 1)]);
        sum += py_toint(value);
    }
    double old_get = (now() - start) * 1e9 / lookups;
    sink = sum;
    sum = 0;
    start = now();
    for(int i = 0; i < lookups; i++) {
        const py_TValue* value = BenchNameValues_get(&fresh, names[((unsigned)i * 4051u) & (n - 1)]);
        sum += py_toint((py_Ref)value);
    }
    double new_get = (now() - start) * 1e9 / lookups;
    sink = sum;
    printf("namedict,%d,,,%.2f,%.2f,%zu\n", n, old_get, new_get, sizeof(fresh));
    NameDict__dtor(&old);
    BenchNameValues_destroy(&fresh);
}

int main(void) {
    enum { MAX = 16384, LOOKUPS = 2000000 };
    char strings[MAX][24];
    c11_sv keys[MAX];
    py_Name names[MAX];
    py_initialize();
    for(int k = 0; k < MAX; k++) {
        int length = snprintf(strings[k], sizeof(strings[k]), "constant-%08d", k);
        keys[k] = (c11_sv){strings[k], length};
        names[k] = py_name(strings[k]);
    }
    puts("kind,n,old_build_us,new_build_us,old_get_ns,new_get_ns,new_size");
    for(int n = 1; n <= MAX; n *= 4) {
        int lookups = LOOKUPS;
        BENCH("name", c11_smallmap_n2d, BenchNameMap, names[k]);
        BENCH("int", c11_smallmap_d2d, BenchIntMap, k);
        BENCH("pointer", c11_smallmap_p2i, BenchPointerMap, (void*)names[k]);
        BENCH("string", c11_smallmap_v2d, BenchStringMap, keys[k]);
        bench_scope(n, lookups);
        bench_namedict(n, lookups, names);
    }
    py_finalize();
    return 0;
}
