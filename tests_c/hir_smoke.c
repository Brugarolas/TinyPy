#include "tinypy/compiler/hir.h"

#include <assert.h>
#include <stdio.h>

#define OP(code, value) { PY_HIR_##code, value }
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static void test_unpack_inputs(void) {
    const PyHirInstruction code[] = {OP(TUPLE, 3), OP(UNPACK, 3)};
    PyHirPlan plan;
    assert(PyHir__plan(code, COUNT(code), 4, &plan));
    assert(plan.eliminated_allocations == 1 && plan.output_count == 4);
    assert(plan.outputs[0].index == 0 && !plan.outputs[0].snapshot);
    for(unsigned i = 1; i < 4; ++i) {
        assert(plan.outputs[i].kind == PY_HIR_OUTPUT_INPUT);
        assert(plan.outputs[i].snapshot);
        assert(plan.outputs[i].index == 4 - i);
    }
}

static void test_nested_and_dce(void) {
    const PyHirInstruction code[] = {
        OP(LITERAL, 0), OP(LITERAL, 0), OP(LIST, 2),
        OP(LITERAL, 0), OP(TUPLE, 2), OP(UNPACK, 2),
        OP(UNPACK, 2), OP(DROP, 0), OP(SWAP, 0),
    };
    PyHirPlan plan;
    assert(PyHir__plan(code, COUNT(code), 0, &plan));
    assert(plan.eliminated_allocations == 2 && plan.eliminated_literals == 1);
    assert(plan.output_count == 2);
    assert(plan.outputs[0].kind == PY_HIR_OUTPUT_LITERAL && plan.outputs[0].index == 1);
    assert(plan.outputs[1].kind == PY_HIR_OUTPUT_LITERAL && plan.outputs[1].index == 3);
}

static void test_aliases_and_drop(void) {
    const PyHirInstruction code[] = {
        OP(LIST, 2), OP(DUP, 0), OP(UNPACK, 2), OP(ROTATE_THREE, 0),
        OP(DROP, 0), OP(SWAP, 0), OP(DROP, 0), OP(DROP, 0),
    };
    PyHirPlan plan;
    assert(PyHir__plan(code, COUNT(code), 2, &plan));
    assert(plan.eliminated_allocations == 1 && plan.output_count == 0);
    const PyHirInstruction dup[] = {OP(LITERAL, 0), OP(DUP_TWO, 0), OP(DROP, 0)};
    assert(PyHir__plan(dup, COUNT(dup), 1, &plan));
    assert(plan.output_count == 3 && plan.outputs[2].index == 0);
    assert(plan.outputs[2].kind == PY_HIR_OUTPUT_INPUT);
}

static void test_rejections(void) {
    PyHirPlan plan;
    const PyHirInstruction escaping[] = {OP(TUPLE, 2)};
    const PyHirInstruction wrong_size[] = {OP(LIST, 2), OP(UNPACK, 1)};
    const PyHirInstruction dynamic[] = {OP(UNPACK, 2)};
    const PyHirInstruction underflow[] = {OP(DROP, 0)};
    const PyHirInstruction too_large[] = {OP(LIST, 256), OP(UNPACK, 256)};
    const PyHirInstruction invalid[] = {{(PyHirOpcode)999, 0}};
    assert(!PyHir__plan(escaping, COUNT(escaping), 2, &plan));
    assert(!PyHir__plan(wrong_size, COUNT(wrong_size), 2, &plan));
    assert(!PyHir__plan(dynamic, COUNT(dynamic), 1, &plan));
    assert(!PyHir__plan(underflow, COUNT(underflow), 0, &plan));
    assert(!PyHir__plan(too_large, COUNT(too_large), 256, &plan));
    assert(!PyHir__plan(invalid, COUNT(invalid), 0, &plan));
    assert(!PyHir__plan(NULL, 1, 0, &plan));
    assert(!PyHir__plan(invalid, 0, 0, &plan));
    assert(!PyHir__plan(invalid, 1, 0, NULL));
    assert(plan.output_count == 0);
}

static void test_limits(void) {
    PyHirPlan plan;
    const PyHirInstruction code[] = {OP(TUPLE, 255), OP(UNPACK, 255)};
    assert(PyHir__plan(code, COUNT(code), 255, &plan));
    assert(plan.output_count == 255 && plan.outputs[0].index == 254);
    assert(plan.outputs[254].index == 0);
    const PyHirInstruction repeated[] = {
        OP(TUPLE, 255), OP(UNPACK, 255), OP(TUPLE, 255), OP(UNPACK, 255),
    };
    assert(!PyHir__plan(repeated, COUNT(repeated), 255, &plan));
    const PyHirInstruction empty[] = {OP(TUPLE, 0), OP(UNPACK, 0)};
    assert(PyHir__plan(empty, COUNT(empty), 0, &plan));
    assert(plan.output_count == 0 && plan.eliminated_allocations == 1);
}

int main(void) {
    test_unpack_inputs();
    test_nested_and_dce();
    test_aliases_and_drop();
    test_rejections();
    test_limits();
    puts("HIR smoke tests: ok");
    return 0;
}
