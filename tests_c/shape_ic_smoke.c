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

    /* Adding a property transitions the shape and invalidates a monomorphic guard. */
    ShapeStorage__set(arena, &storage, y, &vy);
    assert(ShapeStorage__shape(storage) != cached_shape);

    Shape* new_shape = ShapeStorage__shape(storage);
    x_slot = Shape__lookup(new_shape, x);
    assert(x_slot >= 0);
    assert(ShapeStorage__del(storage, x));
    assert(ShapeStorage__shape(storage) == new_shape);
    assert(py_isnil(ShapeStorage__slot(storage, (uint16_t)x_slot)));

    ShapeStorage__delete(storage);
    ShapeArena__delete(arena);
    py_finalize();
    puts("shape IC smoke: ok");
    return 0;
}
