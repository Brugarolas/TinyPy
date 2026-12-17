#include "tinypy/compiler/hir_source.h"
#include <limits.h>

/* Keep the codec in sync when an opcode is appended. */
enum { SOURCE_OPCODE_COUNT = 0
#define OPCODE(name) + 1
#include "tinypy/xmacros/opcodes.h"
#undef OPCODE
};

_Static_assert(SOURCE_OPCODE_COUNT <= 256, "packed source opcode overflow");
_Static_assert(sizeof(Bytecode) == sizeof(uint32_t), "source word width mismatch");

int32_t PyHirSource__count(const CodeObject* co) {
    if(!co || co->source_words.length < 0 || co->source_words.length > co->source_words.capacity ||
       co->source_locations.length < 0 || co->source_locations.length > co->source_locations.capacity) return -1;
    int32_t n = co->source_words.length;
    if(!n) return co->source_locations.length == 0 ? 0 : -1;
    if(!co->source_words.data || !co->source_locations.data ||
       co->source_words.elem_size != sizeof(uint32_t)) return -1;
    if(co->source_locations.elem_size == sizeof(PyHirLocationRun)) {
        return co->source_packed && co->source_locations.length > 0 &&
               co->source_locations.length <= n ? n : -1;
    }
    return co->source_locations.elem_size == sizeof(BytecodeEx) &&
           co->source_locations.length == n ? n : -1;
}

/* Lowering passes query locations in (nearly) ascending order, several times
 * per operation. The run hint stored in the CodeObject makes the lookup O(1)
 * amortized; the binary search only runs on a miss. The hint is validated
 * against the actual runs, so it can never produce a wrong location. */
BytecodeEx PyHirSource__location(const CodeObject* co, int32_t ip) {
    if(!co || ip < 0 || ip >= co->source_words.length || !co->source_locations.data)
        return (BytecodeEx){-1, -1};
    if(co->source_locations.elem_size != sizeof(PyHirLocationRun)) {
        if(ip >= co->source_locations.length) return (BytecodeEx){-1, -1};
        return c11__getitem(BytecodeEx, &co->source_locations, ip);
    }
    const PyHirLocationRun* runs = co->source_locations.data;
    const int32_t count = co->source_locations.length;
    if(count <= 0 || runs[0].start != 0) return (BytecodeEx){-1, -1};
    int32_t* hint = (int32_t*)&co->location_hint;
    const int32_t i = *hint;
    if((uint32_t)i < (uint32_t)count) {
        if(runs[i].start <= ip) {
            if(i + 1 >= count || ip < runs[i + 1].start) return runs[i].location;
            if(i + 2 >= count || ip < runs[i + 2].start) {
                *hint = i + 1;
                return runs[i + 1].location;
            }
        } else if(i > 0 && runs[i - 1].start <= ip) {
            *hint = i - 1;
            return runs[i - 1].location;
        }
    }
    int32_t lo = 0, hi = count;
    while(lo + 1 < hi) {
        int32_t mid = lo + (hi - lo) / 2;
        if(runs[mid].start <= ip) lo = mid;
        else hi = mid;
    }
    *hint = lo;
    return runs[lo].location;
}

bool PyHirSource__publish(CodeObject* co, int32_t n, PyHirSourceReader read, const void* ctx) {
    if(!co || !read || n < 0 || n > INT32_C(0x1000000) ||
       co->source_words.length || co->source_locations.length) return false;
    int32_t runs = 0;
    BytecodeEx previous = {-1, -1};
    for(int32_t ip = 0; ip < n; ++ip) {
        PyHirSourceOp op;
        Bytecode legacy;
        BytecodeEx ex;
        if(!read(ctx, ip, &op) || !PyHirSource__encode(&op, ip, n, &legacy, &ex)) return false;
        if(ip == 0 || ex.lineno != previous.lineno || ex.iblock != previous.iblock) ++runs;
        previous = ex;
    }
    size_t dense_bytes = (size_t)n * sizeof(BytecodeEx);
    size_t run_bytes = (size_t)runs * sizeof(PyHirLocationRun);
    bool compact = run_bytes < dense_bytes;
    c11_vector words = {0}, locations = {0};
    words.elem_size = sizeof(uint32_t);
    locations.elem_size = compact ? sizeof(PyHirLocationRun) : sizeof(BytecodeEx);
    /* Exact-size arrays avoid retaining the geometric growth slack of the parser. */
    if(n) {
        words.data = py_malloc((size_t)n * sizeof(uint32_t));
        locations.data = py_malloc(compact ? (size_t)runs * sizeof(PyHirLocationRun) :
                                             (size_t)n * sizeof(BytecodeEx));
        if(!words.data || !locations.data) { py_free(words.data); py_free(locations.data); return false; }
    }
    words.length = words.capacity = n;
    locations.capacity = compact ? runs : n;
    for(int32_t ip = 0; ip < n; ++ip) {
        PyHirSourceOp op;
        if(!read(ctx, ip, &op)) goto fail;
        uint32_t payload = op.target >= 0 ? (uint32_t)op.target : op.immediate;
        c11__setitem(uint32_t, &words, ip, (payload << 8) | op.opcode);
        BytecodeEx ex = {op.line, op.region};
        if(!compact) {
            c11__setitem(BytecodeEx, &locations, locations.length++, ex);
        } else if(ip == 0 || ex.lineno != previous.lineno || ex.iblock != previous.iblock) {
            if(locations.length >= locations.capacity) goto fail;
            PyHirLocationRun run = {ip, ex};
            c11__setitem(PyHirLocationRun, &locations, locations.length++, run);
        }
        previous = ex;
    }
    if(locations.length != locations.capacity) goto fail;
    if(co->source_words.data) py_free(co->source_words.data);
    if(co->source_locations.data) py_free(co->source_locations.data);
    co->source_words = words;
    co->source_locations = locations;
    co->source_packed = true;
    if(c11__vector_growth_hook && n)
        c11__vector_growth_hook((size_t)n * sizeof(uint32_t) + (compact ? run_bytes : dense_bytes));
    return true;
fail:
    py_free(words.data);
    py_free(locations.data);
    return false;
}

bool PyHirSource__decode(PyHirSourceOp* out, Bytecode code, BytecodeEx ex,
                         int32_t ip, int32_t count) {
    if(!out || ip < 0 || ip >= count || code.op >= SOURCE_OPCODE_COUNT) return false;
    int32_t target = -1;
    if(PyHirSource__is_branch((Opcode)code.op)) {
        int64_t t = (int64_t)ip + (int16_t)code.arg;
        if(t < 0 || t >= count) return false;
        target = (int32_t)t;
    }
    *out = (PyHirSourceOp){code.op, target < 0 ? code.arg : 0, target, ex.lineno, ex.iblock};
    return true;
}

bool PyHirSource__encode(const PyHirSourceOp* op, int32_t ip, int32_t count,
                         Bytecode* code, BytecodeEx* ex) {
    if(!op || !code || !ex || ip < 0 || ip >= count || op->opcode >= SOURCE_OPCODE_COUNT) return false;
    uint16_t arg = op->immediate;
    if(PyHirSource__is_branch((Opcode)op->opcode)) {
        int64_t delta = (int64_t)op->target - ip;
        if(op->target < 0 || op->target >= count || delta < INT16_MIN || delta > INT16_MAX)
            return false;
        arg = (uint16_t)(int16_t)delta;
    } else if(op->target != -1) return false;
    *code = (Bytecode){op->opcode, arg};
    *ex = (BytecodeEx){op->line, op->region};
    return true;
}

bool PyHirSource__get(const CodeObject* co, int32_t ip, PyHirSourceOp* out) {
    const int32_t count = PyHirSource__count(co);
    if(ip < 0 || ip >= count) return false;
    if(!out) return false;
    BytecodeEx ex = PyHirSource__location(co, ip);
    if(!co->source_packed) return PyHirSource__decode(out, PyHirSource__word(co, ip), ex, ip, count);
    uint32_t word = c11__getitem(uint32_t, &co->source_words, ip);
    uint16_t opcode = (uint16_t)(word & 255u);
    uint32_t payload = word >> 8;
    if(opcode >= SOURCE_OPCODE_COUNT) return false;
    bool branch = PyHirSource__is_branch((Opcode)opcode);
    if(branch ? payload >= (uint32_t)count : payload > UINT16_MAX) return false;
    *out = (PyHirSourceOp){opcode, branch ? 0 : (uint16_t)payload,
                           branch ? (int32_t)payload : -1, ex.lineno, ex.iblock};
    return true;
}

bool PyHirSource__matches(const CodeObject* co, const PyHirSourceOp* source, int32_t count) {
    if(!source || count < 0 || count != PyHirSource__count(co)) return false;
    for(int32_t ip = 0; ip < count; ++ip) {
        PyHirSourceOp actual;
        const PyHirSourceOp* expected = &source[ip];
        if(!PyHirSource__get(co, ip, &actual) || actual.opcode != expected->opcode ||
           actual.target != expected->target || actual.line != expected->line ||
           actual.region != expected->region ||
           (actual.target < 0 && actual.immediate != expected->immediate)) return false;
    }
    return true;
}
