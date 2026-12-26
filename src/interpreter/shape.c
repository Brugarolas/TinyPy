#include "tinypy/common/utils.h"
#include "tinypy/interpreter/shape.h"

#include "tinypy/tinypy.h"
#include "tinypy/interpreter/vm.h"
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

static size_t storage_size(uint16_t capacity) {
    return sizeof(ShapeStorage) + (size_t)capacity * sizeof(py_TValue);
}

ShapeStorage* ShapeObject__storage(PyObject* object) {
    if(object == NULL || object->slots != TINYPY_OBJ_SHAPED_SLOTS) return NULL;
    return *(ShapeStorage**)object->flex;
}

ShapeStorage** ShapeObject__storage_ref(PyObject* object) {
    assert(object != NULL && object->slots == TINYPY_OBJ_SHAPED_SLOTS);
    return (ShapeStorage**)object->flex;
}

ShapeStorage* ShapeStorage__new(Shape* root) {
    assert(root != NULL && root->parent == NULL);
    ShapeStorage* storage = py_malloc(storage_size(SHAPE_INITIAL_CAPACITY));
    if(storage == NULL) c11__abort("ShapeStorage: out of memory");
    storage->shape = root;
    storage->capacity = SHAPE_INITIAL_CAPACITY;
    storage->is_inline = 0;
    memset(storage->values, 0, (size_t)storage->capacity * sizeof(py_TValue));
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

ShapeStorage* ShapeStorage__init_inline(void* block, Shape* root, uint16_t capacity) {
    assert(root != NULL && root->parent == NULL);
    ShapeStorage* storage = block;
    storage->shape = root;
    storage->capacity = capacity;
    storage->is_inline = 1;
    memset(storage->values, 0, (size_t)capacity * sizeof(py_TValue));
    return storage;
}

void ShapeStorage__delete(ShapeStorage* self) {
    if(self != NULL && !self->is_inline) py_free(self);
}

py_Ref ShapeStorage__try_get(ShapeStorage* self, py_Name name) {
    if(self == NULL) return NULL;
    int slot = Shape__lookup(self->shape, name);
    if(slot < 0) return NULL;
    py_Ref value = &self->values[slot];
    return py_isnil(value) ? NULL : value;
}

static ShapeStorage* storage_reserve(ShapeStorage* self, uint16_t required) {
    if(required <= self->capacity) return self;
    uint32_t capacity = self->capacity != 0 ? self->capacity : SHAPE_INITIAL_CAPACITY;
    while(capacity < required) {
        uint32_t next = capacity * 2u;
        if(next > UINT16_MAX) next = UINT16_MAX;
        if(next == capacity) c11__abort("too many shaped attributes");
        capacity = next;
    }

    uint16_t old_capacity = self->capacity;
    ShapeStorage* resized;
    if(self->is_inline) {
        /* The inline block belongs to the object: copy out of it instead. */
        resized = py_malloc(storage_size((uint16_t)capacity));
        if(resized == NULL) c11__abort("ShapeStorage: out of memory");
        memcpy(resized, self, storage_size(old_capacity));
        resized->is_inline = 0;
    } else {
        resized = py_realloc(self, storage_size((uint16_t)capacity));
        if(resized == NULL) c11__abort("ShapeStorage: out of memory");
    }
    resized->capacity = (uint16_t)capacity;
    memset(resized->values + old_capacity,
           0,
           (size_t)(resized->capacity - old_capacity) * sizeof(py_TValue));
    return resized;
}

void ShapeStorage__set(ShapeArena* arena,
                       ShapeStorage** self,
                       py_Name name,
                       py_Ref value) {
    assert(arena != NULL);
    assert(self != NULL && *self != NULL);
    assert(name != NULL && value != NULL);

    ShapeStorage* storage = *self;
    /* self is the ShapeStorage* starting the owner's flex (ShapeObject__storage_ref). */
    PyObject* owner = (PyObject*)((char*)self - offsetof(PyObject, flex));
    PyObject__write_barrier_value(owner, value);
    int slot = Shape__lookup(storage->shape, name);
    if(slot < 0) {
        Shape* next = ShapeArena__transition(arena, storage->shape, name);
        const bool was_inline = storage->is_inline;
        storage = storage_reserve(storage, next->slot_count);
        if(was_inline && !storage->is_inline) {
            /* The object now owns malloc'd storage: free it when it dies. */
            ManagedHeap__register_finalizer(&tinypy_current_vm->heap, owner);
        }
        storage->shape = next;
        slot = next->added_slot;
        *self = storage;
    }
    Shape* node = Shape__slot_node(storage->shape, (unsigned)slot);
    if(node != NULL) Shape__note_type(arena, node, value->type);
    storage->values[slot] = *value;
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

bool ShapeStorage__apply(ShapeStorage* self,
                         bool (*f)(py_Name name, py_Ref value, void* ctx),
                         void* ctx) {
    if(self == NULL || self->shape == NULL) return true;

    /*
     * A name occurs only once on a shape path, because setting an existing name
     * reuses its slot instead of creating a transition. The path is walked
     * oldest first: the order the attributes were first set in, which is what
     * `obj.__dict__` shows.
     */
    Shape* small[32];
    Shape** path = small;
    int count = 0;
    for(Shape* shape = self->shape; shape != NULL && shape->parent != NULL; shape = shape->parent) count++;
    if(count > 32) path = py_malloc((size_t)count * sizeof(Shape*));
    int at = count;
    for(Shape* shape = self->shape; shape != NULL && shape->parent != NULL; shape = shape->parent) path[--at] = shape;
    bool ok = true;
    for(int i = 0; ok && i < count; i++) {
        /* `f` may run code: the object can change shape, the path cannot. */
        if(path[i]->added_slot >= self->shape->slot_count) continue;
        py_Ref value = &self->values[path[i]->added_slot];
        if(py_isnil(value)) continue;
        ok = f(path[i]->added_name, value, ctx);
    }
    if(path != small) py_free(path);
    return ok;
}
