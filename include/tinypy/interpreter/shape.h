#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "tinypy/objects/base.h"

#ifdef __cplusplus
extern "C" {
#endif

/* PyObject::slots sentinel for shape-backed dynamic attributes (also in object.h). */
#ifndef TINYPY_OBJ_SHAPED_SLOTS
#define TINYPY_OBJ_SHAPED_SLOTS (-2)
#endif

typedef struct PyObject PyObject;
typedef struct Shape Shape;
typedef struct ShapeArena ShapeArena;
typedef struct ShapeStorage ShapeStorage;

/*
 * Shapes are immutable transition nodes shared by instances of one Python type.
 * A node records the attribute introduced by that transition and its fixed slot.
 *
 * Looking a name up walks the chain towards the root, one node per attribute.
 * A shape with more than TINYPY_SHAPE_TABLE_MIN_SLOTS slots that keeps being
 * looked up gets a name -> slot hash table instead (shape.c, WideShape): the
 * walk costs about 0.9 ns per attribute once the inline caches are missed,
 * the table 3 ns whatever the width. Narrow shapes have neither the table nor
 * room for its pointer.
 */
#define TINYPY_SHAPE_TABLE_MIN_SLOTS 16u
struct Shape {
    Shape* parent;
    Shape* first_child;
    Shape* next_sibling;
    Shape* next_alloc;
    py_Name added_name;
    uint16_t added_slot;
    uint16_t slot_count;
    uint32_t id;
    /*
     * What has been stored in the slot this node adds, in every instance that
     * has it (descendants share the node): TINYPY_FIELD_EMPTY until the first
     * store, then the py_Type of every value stored so far, then
     * TINYPY_FIELD_ANY once a value of another type (or nil: a `del`) was.
     * It only moves forward. Every store into a shaped slot keeps it
     * (Shape__note_type): compiled code that found "always float" here reads
     * the slot without checking the type, behind the class's
     * ShapeArena::field_epoch.
     */
    int16_t field_type;
};

#define TINYPY_FIELD_EMPTY (-1)
#define TINYPY_FIELD_ANY (-2)

struct ShapeArena {
    Shape* root;
    Shape* all_shapes;
    uint32_t shape_count;
    uint32_t next_id;
    /* Most attributes any instance has had (the deepest shape's slot_count). */
    uint16_t max_slot_count;
    /* Instances created so far, saturating at TINYPY_SHAPE_WARMUP_INSTANCES. */
    uint16_t instances;
    /* Moves when a field of the class stops being of one type (a node goes
     * from a type to TINYPY_FIELD_ANY): what compiled code that relied on a
     * field's type compares on entry. Not the VM's type_version: only code
     * that reads this class's fields without checks is concerned. */
    uint32_t field_epoch;
};

/*
 * The PyObject itself never moves. Only this auxiliary storage may be realloc'd
 * when an instance grows. ICs guard the immutable Shape* rather than this pointer.
 */
struct ShapeStorage {
    Shape* shape;
    uint16_t capacity;
    uint16_t is_inline; /* lives inside its PyObject's allocation: never freed or realloc'd */
    py_TValue values[];
};

/*
 * Every shaped object is allocated with room for a first ShapeStorage right
 * after its ShapeStorage* (one allocation per instance, fields next to the
 * header). Growing past it moves the values to a heap storage (and registers a
 * finalizer to free it); the inline block then stays unused.
 *
 * The inline capacity follows the type: the most attributes any of its
 * instances has had (ShapeArena::max_slot_count), so a class whose __init__
 * sets two attributes gets instances with two slots. The first
 * TINYPY_SHAPE_WARMUP_INSTANCES instances get at least TINYPY_SHAPE_INLINE_CAPACITY
 * while that maximum is still being discovered. Shaped objects have no
 * userdata (subclasses of native types use a NameDict), so the object size
 * may vary per type.
 */
#define TINYPY_SHAPE_INLINE_CAPACITY 4u
#define TINYPY_SHAPE_MAX_INLINE_CAPACITY 32u
#define TINYPY_SHAPE_WARMUP_INSTANCES 8u
#define TINYPY_SHAPE_INLINE_BYTES (sizeof(ShapeStorage) + TINYPY_SHAPE_INLINE_CAPACITY * sizeof(py_TValue))

/* The inline capacity for a new instance of the arena's type (counts it). */
static inline uint16_t ShapeArena__inline_capacity(ShapeArena* self) {
    uint16_t capacity = self->max_slot_count;
    if(self->instances < TINYPY_SHAPE_WARMUP_INSTANCES) {
        self->instances++;
        if(capacity < TINYPY_SHAPE_INLINE_CAPACITY) capacity = TINYPY_SHAPE_INLINE_CAPACITY;
    }
    return capacity < TINYPY_SHAPE_MAX_INLINE_CAPACITY ? capacity : TINYPY_SHAPE_MAX_INLINE_CAPACITY;
}

ShapeArena* ShapeArena__new(void);
void ShapeArena__delete(ShapeArena* self);
Shape* ShapeArena__root(ShapeArena* self);
Shape* ShapeArena__transition(ShapeArena* self, Shape* from, py_Name name);
int Shape__lookup(const Shape* shape, py_Name name);

/* The node that adds `slot` on the path of `shape` (its own, or an ancestor's). */
static inline Shape* Shape__slot_node(Shape* shape, unsigned slot) {
    while(shape != NULL && shape->parent != NULL && shape->added_slot != slot) shape = shape->parent;
    return shape != NULL && shape->parent != NULL ? shape : NULL;
}
/* A value of `type` is stored in the node's slot when the node says otherwise. */
void Shape__retype(ShapeArena* arena, Shape* node, int type);
/* Every store into a shaped slot: the node's type stays true. */
static inline void Shape__note_type(ShapeArena* arena, Shape* node, int type) {
    if(node->field_type != (int16_t)type) Shape__retype(arena, node, type);
}

ShapeStorage* ShapeStorage__new(Shape* root);
/* Initialize the inline storage block (`capacity` slots) of a freshly allocated
 * shaped object. */
ShapeStorage* ShapeStorage__init_inline(void* block, Shape* root, uint16_t capacity);
ShapeStorage* ShapeObject__storage(PyObject* object);
ShapeStorage** ShapeObject__storage_ref(PyObject* object);
void ShapeStorage__delete(ShapeStorage* self);
static inline Shape* ShapeStorage__shape(const ShapeStorage* self) {
    return self != NULL ? self->shape : NULL;
}
static inline uint16_t ShapeStorage__slot_count(const ShapeStorage* self) {
    return self != NULL && self->shape != NULL ? self->shape->slot_count : 0;
}
static inline py_Ref ShapeStorage__slot(ShapeStorage* self, uint16_t slot) {
    if(self == NULL || self->shape == NULL || slot >= self->shape->slot_count) return NULL;
    return &self->values[slot];
}
py_Ref ShapeStorage__try_get(ShapeStorage* self, py_Name name);
void ShapeStorage__set(ShapeArena* arena, ShapeStorage** self, py_Name name, py_Ref value);
bool ShapeStorage__del(ShapeArena* arena, ShapeStorage* self, py_Name name);
void ShapeStorage__clear(ShapeArena* arena, ShapeStorage* self);
bool ShapeStorage__apply(ShapeStorage* self,
                         bool (*f)(py_Name name, py_Ref value, void* ctx),
                         void* ctx);

#ifdef __cplusplus
}  // extern "C"
#endif
