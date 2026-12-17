#include "tinypy/compiler/hir_cfg.h"
#include "tinypy/compiler/arena.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

/* The real compiler arena, with only the runtime's allocator ABI substituted. */
void* py_malloc(size_t size) { return malloc(size); }
void* py_realloc(void* ptr, size_t size) { return realloc(ptr, size); }
void py_free(void* ptr) { free(ptr); }

#define OP(op, arg) {OP_##op, (uint16_t)(arg)}
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(i) (UINT64_C(1) << (i))

static CodeObject source(Bytecode* code, size_t count) {
    CodeObject co = {0};
    co.source_words = (c11_vector){code, (int)count, (int)count, sizeof(Bytecode)};
    co.nlocals = 2;
    return co;
}

static void diamond(void) {
    Bytecode code[] = {
        OP(LOAD_FAST, 0), OP(POP_JUMP_IF_FALSE, 4),
        OP(LOAD_SMALL_INT, 1), OP(STORE_FAST, 1), OP(JUMP_FORWARD, 3),
        OP(LOAD_SMALL_INT, 2), OP(STORE_FAST, 1),
        OP(LOAD_FAST, 1), OP(RETURN_VALUE, BC_NOARG),
    };
    CodeObject co = source(code, COUNT(code));
    FrontendArena arena = {0};
    PyHirCfg cfg;
    PyHirCfgError error;
    assert(PyHirCfg__build(&cfg, &arena, &co, BIT(0), &error));
    assert(PyHirCfg__verify(&cfg));
    assert(cfg.block_count == 4);
    assert(cfg.blocks[0].start == 0 && cfg.blocks[0].end == 2);
    assert(cfg.blocks[0].successor_count == 2);
    assert(cfg.blocks[0].successors[0].block == 1);
    assert(cfg.blocks[0].successors[1].block == 2);
    assert(cfg.blocks[1].successors[0].block == 3);
    assert(cfg.blocks[2].successors[0].block == 3);
    assert(PyHirCfg__read_bound(&cfg, 7));
    /* The verifier must reject malformed graph edges. */
    cfg.blocks[2].successors[0].block = 0;
    assert(!PyHirCfg__verify(&cfg));
    FrontendArena__reset(&arena);
    code[6].op = OP_POP_TOP;
    assert(PyHirCfg__build(&cfg, &arena, &co, BIT(0), &error));
    assert(!PyHirCfg__read_bound(&cfg, 7));
    FrontendArena__destroy(&arena);
}

static void loop_and_short_circuit(void) {
    Bytecode loop[] = {
        OP(LOAD_FAST, 0), OP(POP_JUMP_IF_FALSE, 3),
        OP(DELETE_FAST, 1), OP(LOOP_CONTINUE, -3),
        OP(LOAD_FAST, 1), OP(RETURN_VALUE, BC_NOARG),
    };
    CodeObject co = source(loop, COUNT(loop));
    FrontendArena arena = {0};
    PyHirCfg cfg;
    PyHirCfgError error;
    assert(PyHirCfg__build(&cfg, &arena, &co, BIT(0) | BIT(1), &error));
    assert(PyHirCfg__read_bound(&cfg, 0));
    assert(!PyHirCfg__read_bound(&cfg, 4));
    assert(cfg.blocks[1].successors[0].block == 0);
    FrontendArena__reset(&arena);
    Bytecode short_circuit[] = {
        OP(LOAD_FAST, 0), OP(JUMP_IF_TRUE_OR_POP, 2),
        OP(LOAD_FALSE, 0), OP(RETURN_VALUE, BC_NOARG),
    };
    co = source(short_circuit, COUNT(short_circuit));
    assert(PyHirCfg__build(&cfg, &arena, &co, BIT(0), &error));
    assert(cfg.blocks[1].parameter_count == 0);
    assert(cfg.blocks[2].parameter_count == 1);
    assert(cfg.max_canonical_stack == 1);
    FrontendArena__destroy(&arena);
}

static void handler_and_dead_code(void) {
    Bytecode code[] = {
        OP(BEGIN_TRY, 0), OP(LOAD_SMALL_INT, 3), OP(STORE_FAST, 1), OP(END_TRY, 0),
        OP(JUMP_FORWARD, 4), OP(HANDLE_EXCEPTION, 0), OP(LOAD_FAST, 1),
        OP(RETURN_VALUE, BC_NOARG), OP(RETURN_VALUE, BC_RETURN_VIRTUAL),
        {UINT16_MAX, 0}, /* Unreachable operations are not executed or emitted. */
    };
    BytecodeEx locations[COUNT(code)] = {0};
    CodeBlock handler = {CodeBlockType_TRY, -1, 0, 5, -1};
    CodeObject co = source(code, COUNT(code));
    co.source_locations = (c11_vector){locations, (int)COUNT(locations), (int)COUNT(locations), sizeof(BytecodeEx)};
    co.blocks = (c11_vector){&handler, 1, 1, sizeof(CodeBlock)};
    FrontendArena arena = {0};
    PyHirCfg cfg;
    PyHirCfgError error;
    assert(PyHirCfg__build(&cfg, &arena, &co, BIT(0), &error));
    assert(cfg.has_handlers);
    assert(cfg.blocks[0].successors[1].kind == PY_HIR_EDGE_HANDLER_ENTRY);
    assert(!PyHirCfg__read_bound(&cfg, 6));
    assert(cfg.depth[9] == PY_HIR_DEPTH_UNKNOWN);
    FrontendArena__reset(&arena);
    code[1].op = OP_DELETE_FAST;
    code[2].op = OP_NO_OP;
    assert(PyHirCfg__build(&cfg, &arena, &co, BIT(0), &error));
    assert(!PyHirCfg__read_bound(&cfg, 6));
    FrontendArena__reset(&arena);
    locations[0].iblock = 99;
    assert(!PyHirCfg__build(&cfg, &arena, &co, BIT(0), &error));
    assert(error.ip == 0 && error.status == PY_HIR_CFG_UNSUPPORTED);
    FrontendArena__destroy(&arena);
}

static void compact_frames(void) {
    Bytecode straight[] = {
        OP(LOAD_FAST, 0), OP(LOAD_FAST, 1), OP(LOAD_SMALL_INT, 3),
        OP(BUILD_TUPLE, 3), OP(RETURN_VALUE, BC_NOARG),
    };
    CodeObject co = source(straight, COUNT(straight));
    FrontendArena arena = {0};
    PyHirCfg cfg;
    PyHirCfgError error;
    assert(PyHirCfg__build(&cfg, &arena, &co, BIT(0) | BIT(1), &error));
    assert(cfg.block_count == 1);
    assert(cfg.max_stack == 3 && cfg.max_canonical_stack == 0);
    FrontendArena__reset(&arena);
    Bytecode cls[] = {OP(LOAD_NONE, 0), OP(BEGIN_CLASS, 0), OP(END_CLASS, 0), OP(RETURN_VALUE, BC_RETURN_VIRTUAL)};
    co = source(cls, COUNT(cls));
    assert(PyHirCfg__build(&cfg, &arena, &co, 0, &error));
    assert(cfg.max_canonical_stack == 1);
    cfg.max_canonical_stack = 0;
    assert(!PyHirCfg__verify(&cfg));
    FrontendArena__destroy(&arena);
}

/* The packed result must preserve the tracked-local boundary and implicit self. */
static void bound_read_bitmap(void) {
    Bytecode code[] = {
        OP(LOAD_FAST, 63), OP(POP_TOP, 0), OP(LOAD_FAST, 64), OP(POP_TOP, 0),
        OP(LOAD_SELF_ATTR, 0), OP(POP_TOP, 0), OP(DELETE_FAST, 0),
        OP(LOAD_SELF_ATTR, 0), OP(POP_TOP, 0), OP(LOAD_NONE, 0), OP(STORE_FAST, 0),
        OP(LOAD_NONE, 0), OP(STORE_SELF_ATTR, 0), OP(RETURN_VALUE, BC_RETURN_VIRTUAL),
    };
    CodeObject co = source(code, COUNT(code));
    co.nlocals = 65;
    FrontendArena arena = {0};
    PyHirCfg cfg;
    PyHirCfgError error;
    assert(PyHirCfg__build(&cfg, &arena, &co, BIT(0) | BIT(63), &error));
    for(int32_t i = 0; i < (int32_t)COUNT(code); ++i)
        assert(PyHirCfg__read_bound(&cfg, i) == (i == 0 || i == 4 || i == 12));
    FrontendArena__destroy(&arena);
}

static void rejected(void) {
    Bytecode underflow[] = {OP(LOAD_SMALL_INT, 1), OP(BINARY_ADD, 0), OP(RETURN_VALUE, BC_NOARG)};
    Bytecode mismatch[] = {OP(LOAD_TRUE, 0), OP(JUMP_IF_TRUE_OR_POP, 2), OP(NO_OP, 0), OP(RETURN_VALUE, BC_RETURN_VIRTUAL)};
    Bytecode bad_target[] = {OP(JUMP_FORWARD, -1)};
    Bytecode bad_rotate[] = {OP(ROT_TWO, 0), OP(RETURN_VALUE, BC_RETURN_VIRTUAL)};
    Bytecode bad_return[] = {OP(RETURN_VALUE, BC_NOARG)};
    Bytecode* cases[] = {underflow, mismatch, bad_target, bad_rotate, bad_return};
    const size_t lengths[] = {COUNT(underflow), COUNT(mismatch), COUNT(bad_target), COUNT(bad_rotate), COUNT(bad_return)};
    FrontendArena arena = {0};
    PyHirCfg cfg;
    PyHirCfgError error;
    for(size_t i = 0; i < COUNT(cases); ++i) {
        CodeObject co = source(cases[i], lengths[i]);
        assert(!PyHirCfg__build(&cfg, &arena, &co, 0, &error));
        assert(error.status == (i == 2 ? PY_HIR_CFG_INVALID : PY_HIR_CFG_STACK_MISMATCH));
        assert(cfg.blocks == NULL);
        FrontendArena__reset(&arena);
    }
    FrontendArena__destroy(&arena);
}

static void large_graph(void) {
    enum { N = 12000 };
    Bytecode* code = malloc((N + 1u) * sizeof(*code));
    assert(code != NULL);
    for(int i = 0; i < N; ++i) code[i] = (Bytecode)OP(JUMP_FORWARD, 1);
    code[N] = (Bytecode)OP(RETURN_VALUE, BC_RETURN_VIRTUAL);
    CodeObject co = source(code, N + 1u);
    FrontendArena arena = {0};
    PyHirCfg cfg;
    PyHirCfgError error;
    assert(PyHirCfg__build(&cfg, &arena, &co, BIT(0), &error));
    assert(cfg.block_count == N + 1 && !PyHirCfg__read_bound(&cfg, N));
    FrontendArena__destroy(&arena);
    free(code);
}

int main(void) {
    diamond();
    loop_and_short_circuit();
    handler_and_dead_code();
    compact_frames();
    bound_read_bitmap();
    rejected();
    large_graph();
    FrontendArena__trim_cache();
    puts("HIR CFG smoke tests: ok");
    return 0;
}
