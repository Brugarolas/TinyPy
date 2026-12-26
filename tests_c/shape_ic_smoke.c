#include "tinypy/interpreter/shape.h"
#include "tinypy/tinypy.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

static py_TValue integer(py_i64 value) {
    py_TValue v;
    py_newint(&v, value);
    return v;
}

int main(void) {
    py_initialize();
    py_Name x=py_name("x"), y=py_name("y");
    ShapeArena* arena = ShapeArena__new();
    ShapeStorage* storage = ShapeStorage__new(ShapeArena__root(arena));
    py_TValue v1=integer(11), v2=integer(22), vy=integer(33);

    ShapeStorage__set(arena, &storage, x, &v1);
    Shape* cached_shape = ShapeStorage__shape(storage);
    int x_slot = Shape__lookup(cached_shape, x);
    assert(x_slot >= 0);
    assert(py_toint(ShapeStorage__slot(storage, (uint16_t)x_slot)) == 11);

    /* Value updates keep the shape and therefore preserve the fixed-slot IC. */
    ShapeStorage__set(arena, &storage, x, &v2);
    assert(ShapeStorage__shape(storage) == cached_shape);
    assert(py_toint(ShapeStorage__slot(storage, (uint16_t)x_slot)) == 22);

    /* The node that adds x knows what was stored in its slot: ints so far
     * (Shape::field_type), and the class's epoch has not moved. */
    Shape* x_node = Shape__slot_node(cached_shape, (unsigned)x_slot);
    assert(x_node != NULL && x_node->field_type == tp_int);
    const uint32_t epoch = arena->field_epoch;

    /* Adding a property transitions the shape and invalidates a monomorphic guard. */
    ShapeStorage__set(arena, &storage, y, &vy);
    assert(ShapeStorage__shape(storage) != cached_shape);

    Shape* new_shape = ShapeStorage__shape(storage);
    x_slot = Shape__lookup(new_shape, x);
    assert(x_slot >= 0);
    /* The shape with y shares x's node; y's own node knows ints too. */
    assert(Shape__slot_node(new_shape, (unsigned)x_slot) == x_node);
    assert(Shape__slot_node(new_shape, (unsigned)Shape__lookup(new_shape, y))->field_type == tp_int);
    assert(arena->field_epoch == epoch);
    assert(ShapeStorage__del(arena, storage, x));
    assert(ShapeStorage__shape(storage) == new_shape);
    assert(py_isnil(ShapeStorage__slot(storage, (uint16_t)x_slot)));
    /* A deleted attribute leaves nil in the slot: the node knows no type any
     * more, for good, and whoever relied on it is told through the epoch. */
    assert(x_node->field_type == TINYPY_FIELD_ANY && arena->field_epoch != epoch);
    ShapeStorage__set(arena, &storage, x, &v1);
    assert(x_node->field_type == TINYPY_FIELD_ANY);
    /* A value of another type does the same to y. */
    py_TValue vf;
    py_newfloat(&vf, 0.5);
    const uint32_t before = arena->field_epoch;
    ShapeStorage__set(arena, &storage, y, &vf);
    assert(Shape__slot_node(new_shape, (unsigned)Shape__lookup(new_shape, y))->field_type == TINYPY_FIELD_ANY);
    assert(arena->field_epoch != before);

    ShapeStorage__delete(storage);
    ShapeArena__delete(arena);
    py_finalize();
    puts("shape IC smoke: ok");
    return 0;
}
