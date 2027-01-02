/* A shaped object is its own storage until it outgrows its allocation; then
 * its fields live in a block with the same layout (shape.h). The room each
 * kind reports, the move, and a walk over the attributes of an object that
 * moves in the middle of it. */
#include "tinypy/interpreter/shape.h"
#include "tinypy/interpreter/typeinfo.h"
#include "tinypy/objects/object.h"
#include "tinypy/tinypy.h"
#include <assert.h>
#include <stdio.h>

extern long tinypy__shape_blocks;

static py_Name names[300];

static py_Type class_of(const char* name) {
    py_Ref cls = py_getdict(py_getmodule("__main__"), py_name(name));
    assert(cls != NULL && cls->type == tp_type);
    return py_totype(cls);
}

static void set(py_Ref object, int i, py_i64 value) {
    py_TValue v;
    py_newint(&v, value);
    py_setdict(object, names[i], &v);
}

static void check(py_Ref object, int count) {
    for(int i = 0; i < count; i++) {
        py_Ref value = py_getdict(object, names[i]);
        assert(value != NULL && py_toint(value) == i * 3);
    }
    assert(py_getdict(object, names[count]) == NULL);
    assert(PyObject__namespace_length(object->_obj) == count);
}

typedef struct Walk {
    py_Ref object;
    int seen;
    int added;
} Walk;

/* Adds attributes to the object being walked: it moves its fields out. */
static bool walk_and_grow(py_Name name, py_Ref value, void* ctx) {
    Walk* walk = ctx;
    assert(name == names[walk->seen] && py_toint(value) == walk->seen * 3);
    walk->seen++;
    for(int i = 0; i < 12; i++, walk->added++) set(walk->object, 4 + walk->added, (4 + walk->added) * 3);
    return true;
}

int main(void) {
    py_initialize();
    char text[16];
    for(int i = 0; i < 300; i++) {
        snprintf(text, sizeof(text), "f%d", i);
        names[i] = py_name(text);
    }
    if(!py_exec("class Plain: pass\n"
                "class Walked: pass\n"
                "class Forty: pass\n"
                "class Other: pass\n"
                "class Six:\n"
                "    def __init__(self):\n"
                "        other = Other()\n"
                "        other.p = 1; other.q = 2; other.r = 3\n"
                "        self.a = 1; self.b = 2; self.c = 3\n"
                "        self.d = 4; self.e = 5; self.f = 6\n"
                "        self.a = 7\n"
                "        self.f.real\n"
                "six = Six()\n",
                "shape_object_smoke.py", EXEC_MODE, NULL)) {
        py_printexc();
        assert(false);
    }

    /* In the object: it is its storage, with the room its allocation has. */
    const py_Type plain = class_of("Plain");
    py_Ref object = py_getreg(0);
    py_newobject(object, plain, TINYPY_OBJ_SHAPED_SLOTS, 0);
    PyObject* o = object->_obj;
    ShapeArena* arena = tinypy_type_shape_arena(plain);
    assert(o->slots == TINYPY_OBJ_SHAPED_SLOTS && PyObject__is_shaped(o));
    assert((void*)ShapeObject__storage(o) == (void*)o);
    assert(ShapeObject__storage(o)->shape == ShapeArena__root(arena));
    assert(ShapeStorage__capacity(ShapeObject__storage(o)) == TINYPY_SHAPE_INLINE_CAPACITY);
    assert((size_t)o->size_8b * 8 == TINYPY_SHAPE_OBJECT_SIZE(TINYPY_SHAPE_INLINE_CAPACITY));
    const long blocks = tinypy__shape_blocks;
    const uint32_t classes = tinypy__shape_moved_classes;
    for(int i = 0; i < (int)TINYPY_SHAPE_INLINE_CAPACITY; i++) set(object, i, i * 3);
    check(object, TINYPY_SHAPE_INLINE_CAPACITY);
    assert(o->slots == TINYPY_OBJ_SHAPED_SLOTS && tinypy__shape_blocks == blocks && !arena->moved);
    assert(ShapeStorage__has_room(ShapeObject__storage(o), TINYPY_SHAPE_INLINE_CAPACITY - 1));
    assert(!ShapeStorage__has_room(ShapeObject__storage(o), TINYPY_SHAPE_INLINE_CAPACITY));

    /* One more: the fields move to a block, the values with them. */
    set(object, TINYPY_SHAPE_INLINE_CAPACITY, TINYPY_SHAPE_INLINE_CAPACITY * 3);
    assert(o == object->_obj && o->slots == TINYPY_OBJ_MOVED_SLOTS && PyObject__is_shaped(o));
    ShapeStorage* block = ShapeObject__storage(o);
    assert((void*)block != (void*)o && tinypy__shape_blocks == blocks + 1);
    assert(arena->moved && tinypy__shape_moved_classes == classes + 1);
    assert(ShapeStorage__capacity(block) > TINYPY_SHAPE_INLINE_CAPACITY);
    check(object, TINYPY_SHAPE_INLINE_CAPACITY + 1);

    /* A block grows; what its size byte says stops at TINYPY_SHAPE_ROOM_MAX,
     * never more than the room there is. */
    for(int i = TINYPY_SHAPE_INLINE_CAPACITY + 1; i < 260; i++) {
        set(object, i, i * 3);
        block = ShapeObject__storage(o);
        const uint32_t capacity = ShapeStorage__capacity(block);
        assert(capacity > (uint32_t)i && block->shape->slot_count == i + 1);
        for(uint32_t slot = 0; slot < 300; slot++)
            assert(!ShapeStorage__has_room(block, slot) || slot < capacity);
        assert(ShapeStorage__has_room(block, capacity < 126 ? capacity - 1 : 125));
        assert(!ShapeStorage__has_room(block, 126));
    }
    check(object, 260);
    assert(tinypy__shape_blocks == blocks + 1 && tinypy__shape_moved_classes == classes + 1);
    /* A second one of the class moves too, and the class is counted once. */
    py_Ref second = py_getreg(1);
    py_newobject(second, plain, TINYPY_OBJ_SHAPED_SLOTS, 0);
    assert(ShapeStorage__capacity(ShapeObject__storage(second->_obj)) == TINYPY_SHAPE_MAX_INLINE_CAPACITY);
    for(int i = 0; i < 40; i++) set(second, i, i * 3);
    check(second, 40);
    assert(second->_obj->slots == TINYPY_OBJ_MOVED_SLOTS);
    assert(tinypy__shape_blocks == blocks + 2 && tinypy__shape_moved_classes == classes + 1);
    /* Twice the room it had (the deepest instance of the class is further than that). */
    assert(ShapeStorage__capacity(ShapeObject__storage(second->_obj)) == 64);

    /* A class whose instances reach 40 attributes: the block of one that
     * moves at its 33rd has room for the 40, not for twice the 32 it had. */
    const py_Type forty = class_of("Forty");
    py_Ref wide = py_getreg(3);
    for(int round = 0; round < 2; round++) {
        py_newobject(wide, forty, TINYPY_OBJ_SHAPED_SLOTS, 0);
        for(int i = 0; i < (round == 0 ? 40 : 33); i++) set(wide, i, i * 3);
    }
    assert(wide->_obj->slots == TINYPY_OBJ_MOVED_SLOTS);
    assert(ShapeStorage__capacity(ShapeObject__storage(wide->_obj)) == 40);
    check(wide, 33);

    /* The attributes of an object that grows while they are walked: every one
     * it had is seen once, in order, whatever became of its storage. */
    const py_Type walked = class_of("Walked");
    py_Ref grower = py_getreg(2);
    py_newobject(grower, walked, TINYPY_OBJ_SHAPED_SLOTS, 0);
    for(int i = 0; i < 4; i++) set(grower, i, i * 3);
    assert(grower->_obj->slots == TINYPY_OBJ_SHAPED_SLOTS);
    Walk walk = {grower, 0, 0};
    assert(py_applydict(grower, walk_and_grow, &walk));
    assert(walk.seen == 4 && walk.added == 48);
    assert(grower->_obj->slots == TINYPY_OBJ_MOVED_SLOTS);
    check(grower, 52);

    /* The first instances of a class get room for what its __init__ stores
     * into self (six names, one of them twice; what it stores into another
     * object is not counted). */
    const py_Type six = class_of("Six");
    ShapeArena* six_arena = tinypy_type_shape_arena(six);
    assert(six_arena->first_capacity == 6 && !six_arena->moved && six_arena->max_slot_count == 6);
    py_Ref made = py_getdict(py_getmodule("__main__"), py_name("six"));
    assert(made != NULL && made->_obj->slots == TINYPY_OBJ_SHAPED_SLOTS);
    assert(ShapeStorage__capacity(ShapeObject__storage(made->_obj)) == 6);

    py_finalize();
    assert(tinypy__shape_blocks == 0);
    puts("shape object smoke: ok");
    return 0;
}
