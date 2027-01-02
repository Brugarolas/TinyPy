#include "tinypy/objects/object.h"
#include "tinypy/interpreter/shape.h"
#include "tinypy/tinypy.h"
#include <assert.h>

_Static_assert(TINYPY_OBJ_SHAPED_SLOTS == -2, "object.h and shape.h disagree on the shaped sentinel");
_Static_assert(TINYPY_OBJ_DICT_SLOTS == -1 && TINYPY_OBJ_MOVED_SLOTS == TINYPY_OBJ_SHAPED_SLOTS - 1,
               "the two kinds of shaped object are the values of PyObject::slots below the dict's (PyObject__is_shaped)");

static bool count_live(py_Name name, py_Ref value, void* ctx) {
    (void)name;
    (void)value;
    (*(int*)ctx)++;
    return true;
}

int PyObject__namespace_length(PyObject* self) {
    if(self->slots == TINYPY_OBJ_DICT_SLOTS) return ((NameDict*)self->flex)->length;
    if(!PyObject__is_shaped(self)) return 0;
    int count = 0;
    ShapeStorage__apply(ShapeObject__fields(self), count_live, &count);
    return count;
}

TINYPY_INLINE void* (PyObject__userdata)(PyObject* self) {
    return self->flex + TINYPY_OBJ_SLOTS_SIZE(self->slots);
}

TINYPY_INLINE NameDict* PyObject__dict(PyObject* self) {
    assert(self->slots == -1);
    return (NameDict*)(self->flex);
}

TINYPY_INLINE py_TValue* PyObject__slots(PyObject* self) {
    assert(self->slots >= 0);
    return (py_TValue*)(self->flex);
}
