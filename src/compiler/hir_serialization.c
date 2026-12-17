#include "tinypy/compiler/hir_serialization.h"
#include <limits.h>
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(Bytecode) == 4, "legacy instruction wire size");
_Static_assert(sizeof(BytecodeEx) == 8, "legacy source location wire size");

/* Keep the exact native-endian 1.1 layout for compatibility. Encode in small
 * batches rather than retaining a second instruction vector in memory. */
void PyHirWire__write(c11_serializer* s, const CodeObject* co) {
    enum { CHUNK = 128 };
    int32_t n = PyHirSource__count(co);
    c11__rtassert(n >= 0 && n <= INT_MAX / (int)sizeof(BytecodeEx));
    Bytecode code[CHUNK];
    BytecodeEx locations[CHUNK];
    c11_serializer__write_i32(s, n);
    c11_serializer__write_mark(s, '[');
    for(int32_t base = 0; base < n;) {
        int32_t length = n - base < CHUNK ? n - base : CHUNK;
        for(int32_t i = 0; i < length; ++i) {
            PyHirSourceOp op;
            c11__rtassert(PyHirSource__get(co, base + i, &op));
            c11__rtassert(PyHirSource__encode(&op, base + i, n, &code[i], &locations[i]));
        }
        c11_serializer__write_bytes(s, code, length * (int)sizeof(*code));
        base += length;
    }
    c11_serializer__write_mark(s, ']');
    c11_serializer__write_i32(s, n);
    c11_serializer__write_mark(s, '[');
    for(int32_t base = 0; base < n;) {
        int32_t length = n - base < CHUNK ? n - base : CHUNK;
        for(int32_t i = 0; i < length; ++i) {
            PyHirSourceOp op;
            c11__rtassert(PyHirSource__get(co, base + i, &op));
            locations[i] = (BytecodeEx){op.line, op.region};
        }
        c11_serializer__write_bytes(s, locations, length * (int)sizeof(*locations));
        base += length;
    }
    c11_serializer__write_mark(s, ']');
}

/* Read a complete bounded section before allocating. The final checksum is
 * outside the payload, and the raw byte arrays need not be aligned. */
static bool read_section(c11_deserializer* d, size_t width, int32_t* count,
                         const uint8_t** bytes) {
    if(d->size < 4 || d->index < 0 || d->index > d->size - 4 ||
       d->size - 4 - d->index < 6) return false;
    const uint8_t* p = d->data + d->index;
    int32_t n;
    memcpy(&n, p, sizeof(n));
    size_t available = (size_t)(d->size - 4 - d->index - 6);
    if(n < 0 || (size_t)n > available / width || p[4] != '[') return false;
    size_t size = (size_t)n * width;
    if(p[5 + size] != ']') return false;
    *count = n;
    *bytes = p + 5;
    d->index += (int)(size + 6);
    return true;
}

typedef struct WireSource {
    const uint8_t *words, *locations;
    int32_t count;
} WireSource;

static bool read_wire(const void* ctx, int32_t ip, PyHirSourceOp* out) {
    const WireSource* wire = ctx;
    Bytecode word;
    BytecodeEx ex;
    memcpy(&word, wire->words + (size_t)ip * sizeof(word), sizeof(word));
    memcpy(&ex, wire->locations + (size_t)ip * sizeof(ex), sizeof(ex));
    return PyHirSource__decode(out, word, ex, ip, wire->count);
}

bool PyHirWire__read(c11_deserializer* d, CodeObject* co) {
    int32_t n, locations_count;
    const uint8_t *code, *locations;
    if(co->source_words.length || co->source_locations.length ||
       !read_section(d, sizeof(Bytecode), &n, &code) ||
       !read_section(d, sizeof(BytecodeEx), &locations_count, &locations) ||
       n != locations_count) {
        snprintf(d->error_msg, sizeof(d->error_msg), "invalid HIR operation sections");
        return false;
    }
    WireSource wire = {code, locations, n};
    if(!PyHirSource__publish(co, n, read_wire, &wire)) {
        snprintf(d->error_msg, sizeof(d->error_msg), "invalid HIR operation storage");
        return false;
    }
    return true;
}
