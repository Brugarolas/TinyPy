#include "tinypy/compiler/hir_parser.h"
#include "tinypy/compiler/arena.h"
#include <limits.h>

static bool structured(Opcode op) {
    return op == OP_LOOP_CONTINUE || op == OP_LOOP_BREAK || op == OP_FOR_ITER ||
           op == OP_FOR_ITER_YIELD_VALUE || op == OP_END_ASYNC_FOR;
}

static bool relative(Opcode op) {
    return (op >= OP_JUMP_FORWARD && op <= OP_LOOP_BREAK) || structured(op);
}

void PyHirParser__init(PyHirParser* p, bool record_ssa) {
    *p = (PyHirParser){0};
    /* Most nested functions are small. Avoid a 16 KiB block for every context. */
    p->arena.minimum_capacity = 512;
    c11_vector__ctor(&p->ops, sizeof(PyHirSourceOp));
    PyHirLinear__init(&p->linear, record_ssa);
}

void PyHirParser__destroy(PyHirParser* p) {
    FrontendArena__destroy(&p->arena);
    *p = (PyHirParser){0};
}

int32_t PyHirParser__emit(PyHirParser* p, Opcode opcode, uint16_t immediate,
                          int32_t line, int32_t region) {
    const int32_t ip = p->ops.length;
    if(line == BC_KEEPLINE)
        line = ip ? c11_vector__back(PyHirSourceOp, &p->ops).line : 1;
    PyHirSourceOp op = {(uint16_t)opcode, immediate, -1, line, region};
    FrontendArena__push(PyHirSourceOp, &p->arena, &p->ops, op);
    PyHirLinear__emit(&p->linear, &p->arena, opcode, immediate);
    return ip;
}

void PyHirParser__patch(PyHirParser* p, int32_t ip, int32_t target) {
    assert(ip >= 0 && ip < p->ops.length);
    PyHirSourceOp* op = c11__at(PyHirSourceOp, &p->ops, ip);
    assert(relative((Opcode)op->opcode) && !structured((Opcode)op->opcode));
    op->target = target;
    p->linear.active = false;
}

static bool read_parser(const void* ctx, int32_t ip, PyHirSourceOp* out) {
    *out = ((const PyHirSourceOp*)ctx)[ip];
    return true;
}

bool PyHirParser__project(PyHirParser* p, CodeObject* co) {
    if(co->source_words.length || co->source_locations.length) return false;
    const int32_t n = p->ops.length;
    PyHirSourceOp* ops = p->ops.data;
    for(int32_t ip = 0; ip < n; ++ip) {
        PyHirSourceOp* op = &ops[ip];
        if(structured((Opcode)op->opcode)) {
            if(op->immediate >= co->blocks.length) return false;
            const CodeBlock* block = c11__at(CodeBlock, &co->blocks, op->immediate);
            op->target = op->opcode == OP_LOOP_CONTINUE ? block->start :
                op->opcode == OP_LOOP_BREAK && block->end2 != -1 ? block->end2 : block->end;
        }
    }
    return PyHirSource__publish(co, n, read_parser, ops);
}
