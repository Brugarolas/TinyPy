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

static bool count_cb(py_Name name, py_Ref value, void* ctx) {
    (void)name;
    assert(value->type != 0);
    (*(int*)ctx)++;
    return true;
}

int main(void) {
    py_initialize();
    py_Name a=py_name("a"), b=py_name("b"), c=py_name("c"), d=py_name("d"), e=py_name("e");
    ShapeArena* arena = ShapeArena__new();
    ShapeStorage* s1 = ShapeStorage__new(ShapeArena__root(arena));
    ShapeStorage* s2 = ShapeStorage__new(ShapeArena__root(arena));
    py_TValue va=integer(10), vb=integer(20), vc=integer(30), vd=integer(40), ve=integer(50);

    ShapeStorage__set(arena, &s1, a, &va);
    ShapeStorage__set(arena, &s1, b, &vb);
    ShapeStorage__set(arena, &s2, a, &va);
    ShapeStorage__set(arena, &s2, b, &vb);
    assert(ShapeStorage__shape(s1) == ShapeStorage__shape(s2));
    assert(py_toint(ShapeStorage__try_get(s1, a)) == 10);
    assert(py_toint(ShapeStorage__try_get(s1, b)) == 20);

    /* Force storage growth while keeping the object-level Shape* contract stable. */
    ShapeStorage__set(arena, &s1, c, &vc);
    ShapeStorage__set(arena, &s1, d, &vd);
    ShapeStorage__set(arena, &s1, e, &ve);
    assert(ShapeStorage__slot_count(s1) == 5);
    assert(py_toint(ShapeStorage__try_get(s1, e)) == 50);

    assert(ShapeStorage__del(arena, s1, c));
    assert(ShapeStorage__try_get(s1, c) == NULL);
    ShapeStorage__set(arena, &s1, c, &vc);
    assert(py_toint(ShapeStorage__try_get(s1, c)) == 30);

    int count=0;
    assert(ShapeStorage__apply(s1, count_cb, &count));
    assert(count == 5);
    ShapeStorage__clear(arena, s1);
    count=0;
    assert(ShapeStorage__apply(s1, count_cb, &count));
    assert(count == 0);

    ShapeStorage__delete(s1);
    ShapeStorage__delete(s2);
    ShapeArena__delete(arena);
    py_finalize();
    puts("shape smoke: ok");
    return 0;
}
