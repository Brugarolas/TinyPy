#pragma once

#include "tinypy/objects/namedict.h"
#include "tinypy/objects/base.h"
#include "tinypy/interpreter/shape.h"

typedef struct PyObject {
    py_Type type;  // we have a duplicated type here for convenience
    uint8_t size_8b;
    uint8_t gc_marked;  // lsb (self is marked), 2nd lsb (no recursively mark)
    int slots;          // number of slots in the object
    char flex[];
} PyObject;

// slots >= 0, allocate N slots
// slots == -1 (PK_OBJ_DICT_SLOTS), allocate a dict (types, modules, ...)
// slots == -2 (PK_OBJ_SHAPED_SLOTS), a ShapeStorage* (instances of Python classes)

// | HEADER | <N slots>     | <userdata>
// | HEADER | <dict>        | <userdata>
// | HEADER | ShapeStorage* | <inline ShapeStorage> | <userdata>

#define PK_OBJ_DICT_SLOTS (-1)
#ifndef PK_OBJ_SHAPED_SLOTS
#define PK_OBJ_SHAPED_SLOTS (-2)
#endif

py_TValue* PyObject__slots(PyObject* self);
NameDict* PyObject__dict(PyObject* self);
void* PyObject__userdata(PyObject* self);

/* True when the object has a per-instance attribute namespace (dict or shape). */
#define PyObject__has_namespace(self)                                                              \
    ((self)->slots == PK_OBJ_DICT_SLOTS || (self)->slots == PK_OBJ_SHAPED_SLOTS)

/* Number of live attributes in an object's namespace (0 when it has none). */
int PyObject__namespace_length(PyObject* self);

#define PK_OBJ_SLOTS_SIZE(slots)                                                                   \
    ((slots) >= 0 ? sizeof(py_TValue) * (slots)                                                    \
                  : (slots) == PK_OBJ_DICT_SLOTS ? sizeof(NameDict)                             \
                                                 : sizeof(void*) + PK_SHAPE_INLINE_BYTES)

#ifndef PK_NO_INLINE_ACCESSORS
static inline void* pk__inline_userdata(PyObject* self) {
    return self->flex + PK_OBJ_SLOTS_SIZE(self->slots);
}
static inline void* pk__inline_touserdata(py_Ref self) {
    assert(self && self->is_ptr);
    return pk__inline_userdata(self->_obj);
}
#define PyObject__userdata(self) pk__inline_userdata((self))
#define py_touserdata(self) pk__inline_touserdata((self))
#endif

void PyObject__dtor(PyObject* self);

/* Exact immutable byte/string payloads cannot contain Python references.
 * Keep tracking flags unchanged: gc.track() and objects with C-API slots retain
 * their existing behavior. Subclasses may have attributes and are never skipped.
 */
static inline bool PyObject__gc_has_children(const PyObject* self) {
    return self->slots != 0 || (self->type != tp_str && self->type != tp_bytes);
}

#define pk__mark_value(val)                                                                        \
    if((val)->is_ptr) {                                                                            \
        PyObject* obj = (val)->_obj;                                                               \
        if(!(obj->gc_marked & 0b01)) {                                                             \
            obj->gc_marked |= 0b01;                                                                \
            if(!(obj->gc_marked & 0b10) && PyObject__gc_has_children(obj)) {                       \
                c11_vector__push(PyObject*, p_stack, obj);                                        \
            }                                                                                    \
        }                                                                                          \
    }
