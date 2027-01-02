#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "tinypy/objects/base.h"

#ifdef __cplusplus
extern "C" {
#endif

/* PyObject::slots of an instance whose attributes follow a shape: its fields
 * are in the object itself, or were moved to a block of their own (also in
 * object.h). */
#ifndef TINYPY_OBJ_SHAPED_SLOTS
#define TINYPY_OBJ_SHAPED_SLOTS (-2)
#endif
#define TINYPY_OBJ_MOVED_SLOTS (-3)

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
    /* The room the first instances get at least, while max_slot_count is
     * still being found out: TINYPY_SHAPE_INLINE_CAPACITY, or the number of
     * attributes the class's __init__ methods store into self (or that it
     * declares as a dataclass) when that is more (heap.c,
     * tinypy_type_shape_arena). */
    uint16_t first_capacity;
    /* Some instance outgrew its allocation and keeps its fields in a block
     * of their own (TINYPY_OBJ_MOVED_SLOTS). Never cleared. Compiled code
     * reads it when it is compiled (native.c, jit_class_moved): for a class
     * without such instances it takes the fields to be in the object, and
     * one that is not fails its shape check like an instance of another
     * shape; the code compiled that way is told when this is set
     * (RegJit__class_moved) and compiled again. */
    bool moved;
};

/*
 * Where the fields of an instance are: eight bytes of header, the shape, the
 * values.
 *
 * Almost always that is the object itself: a PyObject whose slots is
 * TINYPY_OBJ_SHAPED_SLOTS is a ShapeStorage (the shape is the first word
 * after the header, the values follow), with room for as many values as its
 * allocation has (PyObject::size_8b). One allocation per instance, 16 bytes
 * besides the fields, and a field is read from the object with one load.
 *
 * An instance that is given more attributes than fit (ShapeObject__set) moves
 * them to a block from malloc with the same layout, and stays that way: its
 * slots becomes TINYPY_OBJ_MOVED_SLOTS, the word after its header is the
 * address of the block, and it is registered to free the block when it dies.
 * The block's header has the layout of a PyObject's: `slots` holds its
 * capacity, and `size_8b` what an object of that capacity would have there
 * (at most TINYPY_SHAPE_ROOM_MAX), so that "is there room for slot i" is one
 * comparison of that byte in both cases (TINYPY_SHAPE_ROOM).
 *
 * The header is only read as a PyObject's (object.h: ShapeStorage__capacity).
 * Inline caches and compiled code guard the immutable Shape*, never the
 * address of a storage: an object's storage changes only when its shape does
 * (or when the collector moves the object, as for any other).
 */
struct ShapeStorage {
    uint64_t header;
    Shape* shape;
    py_TValue values[];
};

/* The classes some instance of which moved its fields out (ShapeArena::moved
 * set): gc.stats()['shape_moved_classes']. */
extern uint32_t tinypy__shape_moved_classes;

/* PyObject::size_8b of a storage with room for slot `slot`, at least. */
#define TINYPY_SHAPE_ROOM(slot) (2u * (uint32_t)(slot) + 4u)
/* What a block says of its room at most: slots from 126 on are reached
 * through its exact capacity (the generic store), never through this byte. */
#define TINYPY_SHAPE_ROOM_MAX 254u

/*
 * The capacity of a new instance follows its type: the most attributes any of
 * its instances has had (ShapeArena::max_slot_count), so a class whose
 * __init__ sets two attributes gets instances of 48 bytes. The first
 * TINYPY_SHAPE_WARMUP_INSTANCES instances get at least
 * ShapeArena::first_capacity while that maximum is still being discovered.
 * Shaped objects have no userdata (subclasses of native types use a
 * NameDict), so the object size may vary per type. Never more than
 * TINYPY_SHAPE_MAX_INLINE_CAPACITY: a shaped object is always an Immix
 * object, whose size_8b is exact.
 */
#define TINYPY_SHAPE_INLINE_CAPACITY 4u
#define TINYPY_SHAPE_MAX_INLINE_CAPACITY 32u
#define TINYPY_SHAPE_WARMUP_INSTANCES 8u
/* The bytes of a shaped object with `capacity` slots. */
#define TINYPY_SHAPE_OBJECT_SIZE(capacity) (sizeof(ShapeStorage) + (size_t)(capacity) * sizeof(py_TValue))

/* The inline capacity for a new instance of the arena's type (counts it). */
static inline uint16_t ShapeArena__inline_capacity(ShapeArena* self) {
    uint16_t capacity = self->max_slot_count;
    if(self->instances < TINYPY_SHAPE_WARMUP_INSTANCES) {
        self->instances++;
        if(capacity < self->first_capacity) capacity = self->first_capacity;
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

/* A storage of its own, in no object (tests): a block, as a moved instance's. */
ShapeStorage* ShapeStorage__new(Shape* root);
void ShapeStorage__delete(ShapeStorage* self);
/* Sets `name` in a storage of its own, which may move. */
void ShapeStorage__set(ShapeArena* arena, ShapeStorage** self, py_Name name, py_Ref value);
/* Sets attribute `name` of a shaped object (either kind); its fields move to
 * a block when they no longer fit. */
void ShapeObject__set(ShapeArena* arena, PyObject* object, py_Name name, py_Ref value);
/* Frees the block of an instance whose fields moved out (its destructor). */
void ShapeObject__release(PyObject* object);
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
bool ShapeStorage__del(ShapeArena* arena, ShapeStorage* self, py_Name name);
void ShapeStorage__clear(ShapeArena* arena, ShapeStorage* self);
bool ShapeStorage__apply(ShapeStorage* self,
                         bool (*f)(py_Name name, py_Ref value, void* ctx),
                         void* ctx);
/* The same over the attributes of the shaped object `self` refers to. `f`
 * may run code: the object is looked at again after each call (it may have
 * grown, its fields may have moved to a block, the collector may have moved
 * it: `self` must be a reference the collector keeps). */
bool ShapeObject__apply(py_Ref self, bool (*f)(py_Name name, py_Ref value, void* ctx), void* ctx);

#ifdef __cplusplus
}  // extern "C"
#endif
