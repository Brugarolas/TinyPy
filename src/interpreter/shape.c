#include "tinypy/common/utils.h"
#include "tinypy/interpreter/shape.h"

#include "tinypy/tinypy.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/jitbridge.h"
#include "tinypy/interpreter/perf.h"
#include "tinypy/objects/object.h"

#include <assert.h>
#include <limits.h>
#include <stddef.h>
#include <string.h>

#define SHAPE_INITIAL_CAPACITY 4u
/* Lookups that walk a wide shape's chain before it gets a table. */
#define SHAPE_TABLE_LOOKUPS 8u

/*
 * name -> slot for every attribute on a shape's chain: open addressing over
 * the interned name pointers, at most half full, never changed once built
 * (shapes are immutable).
 */
typedef struct ShapeTable {
    uint32_t mask;
    uint32_t shift;
    uint16_t* slots; /* after the keys, in the same block */
    py_Name keys[];
} ShapeTable;

/*
 * A shape with more than TINYPY_SHAPE_TABLE_MIN_SLOTS slots is allocated with
 * this tail. `table` may belong to a shape further down the chain: slots are
 * handed out in order, so a descendant's table holds this shape's names too,
 * the ones with a slot below its slot_count. One table then serves a whole
 * chain of wide shapes, not one each.
 */
typedef struct WideShape {
    Shape shape;
    const ShapeTable* table;
    ShapeTable* owned; /* the table this shape allocated, if any */
    uint32_t lookups;
} WideShape;

static bool shape_is_wide(const Shape* shape) {
    return shape->slot_count > TINYPY_SHAPE_TABLE_MIN_SLOTS;
}

static uint32_t shape_table_index(const ShapeTable* table, py_Name name) {
    return (uint32_t)(((uint64_t)(uintptr_t)name * UINT64_C(0x9e3779b97f4a7c15)) >> table->shift);
}

static int shape_table_find(const ShapeTable* table, py_Name name) {
    for(uint32_t i = shape_table_index(table, name);; i = (i + 1) & table->mask) {
        const py_Name key = table->keys[i];
        if(key == name) return (int)table->slots[i];
        if(key == NULL) return -1;
    }
}

static ShapeTable* shape_table_new(const Shape* leaf) {
    uint32_t capacity = 64, bits = 6;
    while(capacity < 2u * leaf->slot_count) {
        capacity *= 2;
        bits++;
    }
    const size_t size = sizeof(ShapeTable) + capacity * (sizeof(py_Name) + sizeof(uint16_t));
    ShapeTable* table = py_malloc(size);
    if(table == NULL) c11__abort("ShapeArena: out of memory");
    memset(table, 0, size);
    table->mask = capacity - 1;
    table->shift = 64 - bits;
    table->slots = (uint16_t*)(table->keys + capacity);
    for(const Shape* p = leaf; p->parent != NULL; p = p->parent) {
        uint32_t i = shape_table_index(table, p->added_name);
        while(table->keys[i] != NULL) i = (i + 1) & table->mask;
        table->keys[i] = p->added_name;
        table->slots[i] = p->added_slot;
    }
    return table;
}

/* `wide` reached SHAPE_TABLE_LOOKUPS: the table goes to the deepest shape
 * below it (down the newest children), and every wide shape from there up
 * that has none shares it. */
static const ShapeTable* shape_table_attach(WideShape* wide) {
    Shape* leaf = &wide->shape;
    while(leaf->first_child != NULL) leaf = leaf->first_child;
    WideShape* owner = (WideShape*)leaf;
    if(owner->owned == NULL) owner->owned = shape_table_new(leaf);
    for(Shape* p = leaf; p != NULL && shape_is_wide(p); p = p->parent) {
        WideShape* w = (WideShape*)p;
        if(w->table == NULL) w->table = owner->owned;
    }
    return wide->table;
}

static Shape* shape_new(ShapeArena* arena,
                        Shape* parent,
                        py_Name added_name,
                        uint16_t added_slot) {
    /* slot_count is the parent's plus one: known before the node exists */
    const bool wide = parent != NULL && parent->slot_count >= TINYPY_SHAPE_TABLE_MIN_SLOTS;
    const size_t size = wide ? sizeof(WideShape) : sizeof(Shape);
    Shape* shape = py_malloc(size);
    if(shape == NULL) c11__abort("ShapeArena: out of memory");
    memset(shape, 0, size);
    shape->parent = parent;
    shape->added_name = added_name;
    shape->added_slot = added_slot;
    shape->field_type = TINYPY_FIELD_EMPTY;
    shape->slot_count = parent == NULL ? 0 : (uint16_t)(parent->slot_count + 1u);
    if(shape->slot_count > arena->max_slot_count) arena->max_slot_count = shape->slot_count;
    shape->id = arena->next_id++;
    shape->next_alloc = arena->all_shapes;
    arena->all_shapes = shape;
    arena->shape_count++;
    return shape;
}

ShapeArena* ShapeArena__new(void) {
    ShapeArena* arena = py_malloc(sizeof(ShapeArena));
    if(arena == NULL) c11__abort("ShapeArena: out of memory");
    memset(arena, 0, sizeof(*arena));
    arena->next_id = 1;
    arena->first_capacity = TINYPY_SHAPE_INLINE_CAPACITY;
    arena->root = shape_new(arena, NULL, NULL, 0);
    return arena;
}

void ShapeArena__delete(ShapeArena* self) {
    if(self == NULL) return;
    Shape* shape = self->all_shapes;
    while(shape != NULL) {
        Shape* next = shape->next_alloc;
        if(shape_is_wide(shape) && ((WideShape*)shape)->owned != NULL) py_free(((WideShape*)shape)->owned);
        py_free(shape);
        shape = next;
    }
    py_free(self);
}

Shape* ShapeArena__root(ShapeArena* self) {
    assert(self != NULL);
    return self->root;
}

static inline int shape_lookup_chain(const Shape* shape, py_Name name) {
    for(const Shape* p = shape; p != NULL && p->parent != NULL; p = p->parent) {
        if(p->added_name == name) return (int)p->added_slot;
    }
    return -1;
}

/* Out of line: the narrow lookup stays the bare walk. */
static TINYPY_REGVM_NOINLINE int shape_lookup_wide(const Shape* shape, py_Name name) {
    /* the newest attribute is the one the walk finds at once */
    if(shape->added_name == name) return (int)shape->added_slot;
    /* the table is a cache beside the immutable node */
    WideShape* wide = (WideShape*)shape;
    const ShapeTable* table = wide->table;
    if(table == NULL) {
        if(++wide->lookups < SHAPE_TABLE_LOOKUPS) return shape_lookup_chain(shape, name);
        table = shape_table_attach(wide);
    }
    const int slot = shape_table_find(table, name);
    return slot < (int)shape->slot_count ? slot : -1;
}

int Shape__lookup(const Shape* shape, py_Name name) {
    if(shape != NULL && shape_is_wide(shape)) return shape_lookup_wide(shape, name);
    return shape_lookup_chain(shape, name);
}

Shape* ShapeArena__transition(ShapeArena* self, Shape* from, py_Name name) {
    assert(self != NULL);
    assert(from != NULL);
    assert(name != NULL);

    int existing = Shape__lookup(from, name);
    if(existing >= 0) return from;

    for(Shape* child = from->first_child; child != NULL; child = child->next_sibling) {
        if(child->added_name == name) return child;
    }

    if(from->slot_count == UINT16_MAX) c11__abort("too many shaped attributes");
    Shape* child = shape_new(self, from, name, from->slot_count);
    child->next_sibling = from->first_child;
    from->first_child = child;
    return child;
}

_Static_assert(sizeof(ShapeStorage) == 16 && offsetof(ShapeStorage, shape) == offsetof(PyObject, flex) &&
                   offsetof(ShapeStorage, values) == 16,
               "a shaped object is its own storage: the shape is the first word after its header, the values follow");

static size_t storage_size(uint32_t capacity) {
    return sizeof(ShapeStorage) + (size_t)capacity * sizeof(py_TValue);
}

/* The blocks that hold the fields of instances that outgrew their allocation
 * (and the storages of their own): gc.stats()['shape_blocks'], for the tests
 * that an instance moved its fields out, or did not, and that the block is
 * given back when it dies. */
long tinypy__shape_blocks;
/* How many classes have had an instance do that (ShapeArena::moved). */
uint32_t tinypy__shape_moved_classes;

/* A block with room for `capacity` values (shape.h). */
static ShapeStorage* block_new(uint32_t capacity) {
    ShapeStorage* block = py_malloc(storage_size(capacity));
    if(block == NULL) c11__abort("ShapeStorage: out of memory");
    block->header = 0;
    tinypy__shape_blocks++;
    return block;
}

static void block_free(ShapeStorage* block) {
    tinypy__shape_blocks--;
    py_free(block);
}

static void block_set_capacity(ShapeStorage* block, uint32_t capacity) {
    PyObject* header = (PyObject*)block;
    const uint32_t room = 2u + 2u * capacity;
    header->slots = (int)capacity;
    header->size_8b = (uint8_t)(room < TINYPY_SHAPE_ROOM_MAX ? room : TINYPY_SHAPE_ROOM_MAX);
}

ShapeStorage* ShapeStorage__new(Shape* root) {
    assert(root != NULL && root->parent == NULL);
    ShapeStorage* storage = block_new(SHAPE_INITIAL_CAPACITY);
    block_set_capacity(storage, SHAPE_INITIAL_CAPACITY);
    storage->shape = root;
    memset(storage->values, 0, (size_t)SHAPE_INITIAL_CAPACITY * sizeof(py_TValue));
    return storage;
}

void Shape__retype(ShapeArena* arena, Shape* node, int type) {
    if(node->field_type == TINYPY_FIELD_ANY) return;
    if(node->field_type == TINYPY_FIELD_EMPTY && type != tp_nil) {
        node->field_type = (int16_t)type;
        return;
    }
    /* Another type, or nil (a deleted attribute reads as missing): nothing
     * can be said of the slot any more. Code that relied on the type leaves
     * at its next entry. */
    node->field_type = TINYPY_FIELD_ANY;
    if(arena != NULL) arena->field_epoch++;
}

void ShapeStorage__delete(ShapeStorage* self) {
    if(self != NULL && ((const PyObject*)self)->slots != TINYPY_OBJ_SHAPED_SLOTS) block_free(self);
}

void ShapeObject__release(PyObject* object) {
    if(object->slots == TINYPY_OBJ_MOVED_SLOTS) block_free(*(ShapeStorage**)object->flex);
}

py_Ref ShapeStorage__try_get(ShapeStorage* self, py_Name name) {
    if(self == NULL) return NULL;
    int slot = Shape__lookup(self->shape, name);
    if(slot < 0) return NULL;
    py_Ref value = &self->values[slot];
    return py_isnil(value) ? NULL : value;
}

/* The capacity a storage of `capacity` values grows to for `required`. */
static uint32_t grown_capacity(uint32_t capacity, uint32_t required) {
    if(capacity == 0) capacity = SHAPE_INITIAL_CAPACITY;
    while(capacity < required) {
        uint32_t next = capacity * 2u;
        if(next > UINT16_MAX) next = UINT16_MAX;
        if(next == capacity) c11__abort("too many shaped attributes");
        capacity = next;
    }
    return capacity;
}

/* A block grown to hold `required` values (it may move). */
static ShapeStorage* block_reserve(ShapeStorage* block, uint32_t required) {
    const uint32_t old_capacity = ShapeStorage__capacity(block);
    if(required <= old_capacity) return block;
    const uint32_t capacity = grown_capacity(old_capacity, required);
    block = py_realloc(block, storage_size(capacity));
    if(block == NULL) c11__abort("ShapeStorage: out of memory");
    block_set_capacity(block, capacity);
    memset(block->values + old_capacity, 0, (size_t)(capacity - old_capacity) * sizeof(py_TValue));
    return block;
}

/*
 * The fields of `object` no longer fit in it: they move to a block with room
 * for `required` values, which the object owns from here (it frees the block
 * when it dies). The values left in the object are dead: nothing reads them
 * again, and the collector traces the block's.
 */
TINYPY_REGVM_NOINLINE static ShapeStorage* object_move_out(ShapeArena* arena, PyObject* object, uint32_t required) {
    assert(object->slots == TINYPY_OBJ_SHAPED_SLOTS);
    const ShapeStorage* own = (const ShapeStorage*)object;
    const uint32_t old_capacity = ShapeStorage__capacity(own);
    /* Twice the room, or just what the class's instances are known to reach
     * when that is less (and it is `required` at least: the shape asking for
     * the room exists): a class of 40 attributes gets blocks of 40. */
    uint32_t capacity = grown_capacity(old_capacity, required);
    if(arena->max_slot_count < capacity) capacity = arena->max_slot_count;
    assert(capacity >= required);
    ShapeStorage* block = block_new(capacity);
    block_set_capacity(block, capacity);
    block->shape = own->shape;
    memcpy(block->values, own->values, (size_t)old_capacity * sizeof(py_TValue));
    memset(block->values + old_capacity, 0, (size_t)(capacity - old_capacity) * sizeof(py_TValue));
    /* The word that held the shape is the block's address from here (written
     * as bytes: it is read back as a pointer of another type). */
    memcpy(object->flex, &block, sizeof(block));
    object->slots = TINYPY_OBJ_MOVED_SLOTS;
    if(!arena->moved) {
        /* The first of its class: compiled code took the class for one
         * without such instances (native.c, jit_class_moved). */
        arena->moved = true;
        tinypy__shape_moved_classes++;
        RegJit__class_moved(tinypy_current_vm, arena);
    }
    ManagedHeap__register_finalizer(&tinypy_current_vm->heap, object);
    return block;
}

/* Stores `value` under `name` in `storage` (of `owner`, or of nobody), which
 * has its shape changed and is grown or moved as needed. Returns the storage. */
static TINYPY_ALWAYS_INLINE ShapeStorage* storage_set(ShapeArena* arena, PyObject* owner, ShapeStorage* storage,
                                                      py_Name name, py_Ref value) {
    int slot = Shape__lookup(storage->shape, name);
    if(slot < 0) {
        Shape* next = ShapeArena__transition(arena, storage->shape, name);
        if(next->slot_count > ShapeStorage__capacity(storage)) {
            if(owner != NULL && owner->slots == TINYPY_OBJ_SHAPED_SLOTS) {
                storage = object_move_out(arena, owner, next->slot_count);
            } else {
                storage = block_reserve(storage, next->slot_count);
                if(owner != NULL) memcpy(owner->flex, &storage, sizeof(storage));
            }
        }
        storage->shape = next;
        slot = next->added_slot;
    }
    Shape* node = Shape__slot_node(storage->shape, (unsigned)slot);
    if(node != NULL) Shape__note_type(arena, node, value->type);
    storage->values[slot] = *value;
    return storage;
}

void ShapeObject__set(ShapeArena* arena, PyObject* object, py_Name name, py_Ref value) {
    assert(arena != NULL && object != NULL && PyObject__is_shaped(object));
    assert(name != NULL && value != NULL);
    PyObject__write_barrier_value(object, value);
    (void)storage_set(arena, object, ShapeObject__fields(object), name, value);
}

void ShapeStorage__set(ShapeArena* arena, ShapeStorage** self, py_Name name, py_Ref value) {
    assert(arena != NULL);
    assert(self != NULL && *self != NULL);
    assert(name != NULL && value != NULL);
    *self = storage_set(arena, NULL, *self, name, value);
}

bool ShapeStorage__del(ShapeArena* arena, ShapeStorage* self, py_Name name) {
    if(self == NULL) return false;
    int slot = Shape__lookup(self->shape, name);
    if(slot < 0 || py_isnil(&self->values[slot])) return false;
    /* The slot stays (the shape does not change) and holds nil from here. */
    Shape* node = Shape__slot_node(self->shape, (unsigned)slot);
    if(node != NULL) Shape__note_type(arena, node, tp_nil);
    py_newnil(&self->values[slot]);
    return true;
}

void ShapeStorage__clear(ShapeArena* arena, ShapeStorage* self) {
    if(self == NULL || self->shape == NULL) return;
    for(Shape* node = self->shape; node != NULL && node->parent != NULL; node = node->parent)
        Shape__note_type(arena, node, tp_nil);
    for(uint16_t i = 0; i < self->shape->slot_count; i++) py_newnil(&self->values[i]);
}

/*
 * A name occurs only once on a shape path, because setting an existing name
 * reuses its slot instead of creating a transition. The path is walked oldest
 * first: the order the attributes were first set in, which is what
 * `obj.__dict__` shows. `f` may run code: the storage is asked for again
 * after each call (`object` NULL: it is `fixed`), and it can change shape;
 * the path cannot.
 */
static bool storage_apply(ShapeStorage* fixed, py_Ref object, bool (*f)(py_Name name, py_Ref value, void* ctx), void* ctx) {
    ShapeStorage* self = object != NULL ? ShapeObject__storage(object->_obj) : fixed;
    if(self == NULL || self->shape == NULL) return true;
    Shape* small[32];
    Shape** path = small;
    int count = 0;
    for(Shape* shape = self->shape; shape != NULL && shape->parent != NULL; shape = shape->parent) count++;
    if(count > 32) path = py_malloc((size_t)count * sizeof(Shape*));
    int at = count;
    for(Shape* shape = self->shape; shape != NULL && shape->parent != NULL; shape = shape->parent) path[--at] = shape;
    bool ok = true;
    for(int i = 0; ok && i < count; i++) {
        if(object != NULL) self = ShapeObject__storage(object->_obj);
        if(self == NULL || path[i]->added_slot >= self->shape->slot_count) continue;
        py_Ref value = &self->values[path[i]->added_slot];
        if(py_isnil(value)) continue;
        ok = f(path[i]->added_name, value, ctx);
    }
    if(path != small) py_free(path);
    return ok;
}

bool ShapeStorage__apply(ShapeStorage* self, bool (*f)(py_Name name, py_Ref value, void* ctx), void* ctx) {
    return storage_apply(self, NULL, f, ctx);
}

bool ShapeObject__apply(py_Ref self, bool (*f)(py_Name name, py_Ref value, void* ctx), void* ctx) {
    assert(self != NULL && self->is_ptr);
    return storage_apply(NULL, self, f, ctx);
}
