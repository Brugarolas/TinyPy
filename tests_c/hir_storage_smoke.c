/* Exercise packed persistent HIR with real frontend output. Link to TinyPy. */
#include "tinypy/compiler/compiler.h"
#include "tinypy/compiler/hir_source.h"
#include "tinypy/tinypy.h"
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct StorageStats {
    uint64_t bodies, operations, compressed, dense;
    uint64_t legacy_words, legacy_locations, packed_words, packed_locations;
} StorageStats;

static void walk(const CodeObject* co, StorageStats* stats) {
    int32_t n = PyHirSource__count(co);
    assert(n > 0 && co->source_packed);
    assert(co->source_words.elem_size == sizeof(uint32_t));
    assert(co->source_words.capacity == n);
    assert(co->source_locations.capacity == co->source_locations.length);
    bool compact = co->source_locations.elem_size == sizeof(PyHirLocationRun);
    if(compact) {
        const PyHirLocationRun* runs = co->source_locations.data;
        assert(runs[0].start == 0);
        for(int32_t i = 1; i < co->source_locations.length; ++i) {
            assert(runs[i - 1].start < runs[i].start && runs[i].start < n);
            assert(runs[i - 1].location.lineno != runs[i].location.lineno ||
                   runs[i - 1].location.iblock != runs[i].location.iblock);
        }
        ++stats->compressed;
    } else {
        assert(co->source_locations.elem_size == sizeof(BytecodeEx));
        assert(co->source_locations.length == n);
        ++stats->dense;
    }
    for(int32_t ip = 0; ip < n; ++ip) {
        PyHirSourceOp op, decoded;
        Bytecode legacy;
        BytecodeEx location;
        assert(PyHirSource__get(co, ip, &op));
        assert(PyHirSource__encode(&op, ip, n, &legacy, &location));
        assert(PyHirSource__decode(&decoded, legacy, location, ip, n));
        assert(decoded.opcode == op.opcode && decoded.immediate == op.immediate &&
               decoded.target == op.target && decoded.line == op.line && decoded.region == op.region);
        Bytecode projected = PyHirSource__word(co, ip);
        assert(projected.op == legacy.op && projected.arg == legacy.arg);
        uint32_t packed = c11__getitem(uint32_t, &co->source_words, ip);
        assert((packed & 255u) == op.opcode);
        assert((packed >> 8) == (op.target >= 0 ? (uint32_t)op.target : op.immediate));
    }
    ++stats->bodies;
    stats->operations += (uint64_t)n;
    stats->legacy_words += (uint64_t)n * sizeof(Bytecode);
    stats->legacy_locations += (uint64_t)n * sizeof(BytecodeEx);
    stats->packed_words += (uint64_t)co->source_words.capacity * co->source_words.elem_size;
    stats->packed_locations += (uint64_t)co->source_locations.capacity * co->source_locations.elem_size;
    for(int i = 0; i < co->func_decls.length; ++i) {
        const FuncDecl* decl = c11__getitem(FuncDecl*, &co->func_decls, i);
        walk(&decl->code, stats);
    }
}

static bool compile(const char* source, const char* filename, StorageStats* stats, bool roundtrip) {
    SourceData_ src = SourceData__rcnew(source, filename, EXEC_MODE, false);
    CodeObject co;
    Error* error = tinypy_compile(src, &co);
    TINYPY_DECREF(src);
    if(error) {
        fprintf(stderr, "%s: %s\n", filename, error->msg);
        TINYPY_DECREF(error->src);
        py_free(error);
        return false;
    }
    walk(&co, stats);
    if(!roundtrip) {
        CodeObject__dtor(&co);
        return true;
    }
    int size;
    void* bytes = CodeObject__dumps(&co, &size);
    CodeObject__dtor(&co);
    char* failure = CodeObject__loads(bytes, size, filename, &co);
    if(failure) {
        fprintf(stderr, "%s: %s\n", filename, failure);
        py_free(failure);
        py_free(bytes);
        return false;
    }
    StorageStats loaded = {0};
    walk(&co, &loaded);
    assert(loaded.bodies == stats->bodies && loaded.operations == stats->operations &&
           loaded.packed_locations == stats->packed_locations && loaded.packed_words == stats->packed_words);
    int size2;
    void* bytes2 = CodeObject__dumps(&co, &size2);
    assert(size == size2 && !memcmp(bytes, bytes2, (size_t)size));
    py_free(bytes2);
    py_free(bytes);
    CodeObject__dtor(&co);
    return true;
}

int main(int argc, char** argv) {
    py_initialize();
    StorageStats sample = {0};
    if(!compile("def f(x):\n"
                "    if x:\n"
                "        return (1 + 2 + 3 + 4 + 5 + 6 + 7 + 8)\n"
                "    return 0\n"
                "def g(x):\n"
                "    try:\n"
                "        yield x\n"
                "    except ValueError:\n"
                "        yield 2\n", "packed_source_smoke.py", &sample, true)) return 1;
    assert(sample.compressed > 0);
    StorageStats stats = {0};
    for(int i = 1; i < argc; ++i) {
        FILE* file = fopen(argv[i], "rb");
        if(!file || fseek(file, 0, SEEK_END)) return 1;
        long n = ftell(file);
        if(n < 0 || fseek(file, 0, SEEK_SET)) return 1;
        char* source = malloc((size_t)n + 1);
        if(!source || fread(source, 1, (size_t)n, file) != (size_t)n) return 1;
        fclose(file);
        source[n] = '\0';
        bool ok = compile(source, argv[i], &stats, false);
        free(source);
        if(!ok) return 1;
    }
    if(argc == 1) stats = sample;
    py_finalize();
    printf("bodies=%" PRIu64 " operations=%" PRIu64 " compressed=%" PRIu64 " dense=%" PRIu64 "\n",
           stats.bodies, stats.operations, stats.compressed, stats.dense);
    printf("legacy_words=%" PRIu64 " legacy_locations=%" PRIu64 " packed_words=%" PRIu64
           " packed_locations=%" PRIu64 "\n", stats.legacy_words, stats.legacy_locations,
           stats.packed_words, stats.packed_locations);
    return 0;
}
