#pragma once

#include "tinypy/common/vector.h"
#include "tinypy/objects/namedict.h"
#include "tinypy/objects/base.h"
#include "tinypy/interpreter/immix_layout.h"
#include "tinypy/interpreter/shape.h"

typedef struct PyObject {
    py_Type type;  // we have a duplicated type here for convenience
    /* Immix objects: exact size in 8-byte units. Large objects: a quantized
     * size for accounting (heap.c). */
    uint8_t size_8b;
    uint8_t gc_marked;  /* TINYPY_GC_* bits below */
    int slots;          // number of slots in the object
    char flex[];
} PyObject;

/*
 * PyObject::gc_marked. The low two bits hold the mark state: an object is
 * marked when they equal the current collection's state (1..3, cycling), so
 * a collection never has to clear the marks of the previous one, and new
 * objects (state 0) are unmarked whatever the cycle.
 */
#define TINYPY_GC_MARK_MASK UINT8_C(0x03)
#define TINYPY_GC_UNTRACKED UINT8_C(0x04) /* gc.untrack(): its references are not traced */
/* Its type has no write barriers: while old, every minor collection rescans it. */
#define TINYPY_GC_RESCAN UINT8_C(0x08)
#define TINYPY_GC_LARGE UINT8_C(0x10)     /* in the large object space, not in an Immix block */
#define TINYPY_GC_FINALIZE UINT8_C(0x20)  /* registered to run PyObject__dtor when it dies */
/*
 * Sticky Immix generations: marked objects stay marked between minor
 * collections, so they are "old". An old object of a barriered type carries
 * UNLOGGED until its first reference store, which records it in the heap's
 * remembered set (PyObject__write_barrier); minor collections trace from the
 * remembered and the rescanned old objects instead of the whole old heap.
 */
#define TINYPY_GC_UNLOGGED UINT8_C(0x40)
/* Never moved by evacuation: its address was exposed (hash()/id(), pickle's
 * memo, a code constant that native code may embed). */
#define TINYPY_GC_PINNED UINT8_C(0x80)

/* An evacuated object's old copy: type 0, then the address of the new copy. */
#define TINYPY_GC_FORWARDED_TYPE 0
static inline bool PyObject__is_forwarded(const PyObject* self) { return self->type == TINYPY_GC_FORWARDED_TYPE; }
static inline PyObject* PyObject__forwardee(const PyObject* self) { return *(PyObject* const*)self->flex; }

static inline void PyObject__pin(PyObject* self) { self->gc_marked |= TINYPY_GC_PINNED; }

/*
 * What a marking pass needs besides its worklist. Every marking function
 * receives `c11_vector* p_stack`, which always points to the `stack` member
 * of the heap's PkGcMarker: the state and epoch travel with it.
 */
typedef struct PkGcMarker {
    c11_vector stack; /* PyObject*; must stay the first member */
    uint8_t mark_state;
    uint8_t line_epoch;
    /* Nonzero: every mark goes through tinypy__gc_visit_special (heap.c): a census
     * or verification traversal through a side table that leaves headers
     * untouched, or ordinary marking that also counts objects per type. */
    uint8_t special;
    size_t marked;      /* objects marked by this pass */
    size_t marked_bytes; /* their bytes in Immix blocks (large objects excluded) */
    /* Buffers of the lists and dicts traced (seeds excluded): kept outside
     * the heap, they count toward the major collection pacing. */
    size_t external_bytes;
    /* Minor collections: old objects queued before marking (remembered and
     * rescanned) at the bottom of the stack, which are not promotions. */
    int seeds;
    c11_vector rescan;  /* PyObject*: old objects with TINYPY_GC_RESCAN */
    PyObject* scanning; /* the object whose references are being traced (diagnostics) */
    int* census;        /* per type, for the special modes that count */
    c11_vector untracked; /* PyObject*: untracked objects marked while evacuating */
    void* visited;      /* side table of the visiting modes */
    size_t work;        /* values traced by this pass */
    /* Copies this marker made (evacuation), and of those, young objects. */
    uint64_t evacuated;
    uint64_t evacuated_bytes;
    uint64_t young_copied;
    /* Parallel marking (heap.c): this marker's GC worker, NULL for the
     * collecting thread, which copies with the Immix space's own allocators. */
    void* worker;
    /* The previous pass of this kind was big: go parallel after the roots. */
    bool parallel_hint;
    /* Tracing with other markers (heap.c). Marking stays plain stores: two
     * markers may both mark (and trace) an object, which only repeats work.
     * Only moving needs a claim (TINYPY_GC_SPECIAL_PARALLEL). */
    bool parallel;
} PkGcMarker;

/* Barrier slow path (heap.c): record `obj` in the remembered set. */
void tinypy__gc_remember(PyObject* obj);

/*
 * Call before storing a reference into `obj` (a field, slot, item or entry it
 * owns), after anything that may run a collection. Free for young objects and
 * for objects already remembered since the last collection.
 */
static inline void PyObject__write_barrier(PyObject* obj) {
    if(obj->gc_marked & TINYPY_GC_UNLOGGED) tinypy__gc_remember(obj);
}

static inline void py__write_barrier(py_Ref owner) {
    if(owner->is_ptr) PyObject__write_barrier(owner->_obj);
}

/* Storing `value` into `obj`: only a heap reference can create an old-to-young
 * edge, so scalar stores (ints, floats, bools, None) never log the object. */
static inline void PyObject__write_barrier_value(PyObject* obj, const py_TValue* value) {
    if(value->is_ptr) PyObject__write_barrier(obj);
}

// slots >= 0, allocate N slots
// slots == -1 (TINYPY_OBJ_DICT_SLOTS), allocate a dict (types, modules, ...)
// slots == -2 (TINYPY_OBJ_SHAPED_SLOTS), an instance of a Python class: its shape, then its fields
// slots == -3 (TINYPY_OBJ_MOVED_SLOTS), the same once it outgrew its allocation: the block its fields moved to

// | HEADER | <N slots>     | <userdata>
// | HEADER | <dict>        | <userdata>
// | HEADER | Shape*        | <fields>            (shape.h: the object is its own ShapeStorage)
// | HEADER | ShapeStorage* | <unused>

#define TINYPY_OBJ_DICT_SLOTS (-1)
#ifndef TINYPY_OBJ_SHAPED_SLOTS
#define TINYPY_OBJ_SHAPED_SLOTS (-2)
#endif

py_TValue* PyObject__slots(PyObject* self);
NameDict* PyObject__dict(PyObject* self);
void* PyObject__userdata(PyObject* self);

/* An instance whose attributes follow a shape, wherever its fields are
 * (the two values below TINYPY_OBJ_DICT_SLOTS: one comparison). */
static inline bool PyObject__is_shaped(const PyObject* self) { return self->slots <= TINYPY_OBJ_SHAPED_SLOTS; }

/* The fields of a shaped object: the object itself, or the block they moved
 * to. NULL for any other object. */
static inline ShapeStorage* ShapeObject__storage(PyObject* self) {
    if(self->slots == TINYPY_OBJ_SHAPED_SLOTS) return (ShapeStorage*)self;
    if(self->slots == TINYPY_OBJ_MOVED_SLOTS) return *(ShapeStorage**)self->flex;
    return NULL;
}

/* The same for an object that is shaped (PyObject__is_shaped). */
static inline ShapeStorage* ShapeObject__fields(PyObject* self) {
    return self->slots == TINYPY_OBJ_SHAPED_SLOTS ? (ShapeStorage*)self : *(ShapeStorage**)self->flex;
}

/* How many values fit in a storage (an object's own, or a block). */
static inline uint32_t ShapeStorage__capacity(const ShapeStorage* self) {
    const PyObject* header = (const PyObject*)self;
    return header->slots == TINYPY_OBJ_SHAPED_SLOTS ? ((uint32_t)header->size_8b - 2u) >> 1 : (uint32_t)header->slots;
}

/* Is there room for slot `slot` in the storage? Never true by mistake; false
 * for the slots from 126 on of a block (TINYPY_SHAPE_ROOM_MAX), which the
 * generic store reaches. What a cached transition asks before it writes. */
static inline bool ShapeStorage__has_room(const ShapeStorage* self, uint32_t slot) {
    return (uint32_t)((const PyObject*)self)->size_8b >= TINYPY_SHAPE_ROOM(slot);
}

/* True when the object has a per-instance attribute namespace (dict or shape). */
#define PyObject__has_namespace(self) ((self)->slots == TINYPY_OBJ_DICT_SLOTS || PyObject__is_shaped(self))

/* Number of live attributes in an object's namespace (0 when it has none). */
int PyObject__namespace_length(PyObject* self);

/* Shaped objects have no userdata: what follows the header of the others. */
#define TINYPY_OBJ_SLOTS_SIZE(slots)                                                                   \
    ((slots) >= 0 ? sizeof(py_TValue) * (slots)                                                    \
                  : (slots) == TINYPY_OBJ_DICT_SLOTS ? sizeof(NameDict) : sizeof(void*))

#ifndef TINYPY_NO_INLINE_ACCESSORS
static inline void* tinypy__inline_userdata(PyObject* self) {
    return self->flex + TINYPY_OBJ_SLOTS_SIZE(self->slots);
}
static inline void* tinypy__inline_touserdata(py_Ref self) {
    assert(self && self->is_ptr);
    return tinypy__inline_userdata(self->_obj);
}
#define PyObject__userdata(self) tinypy__inline_userdata((self))
#define py_touserdata(self) tinypy__inline_touserdata((self))
#endif

void PyObject__dtor(PyObject* self);

/* Exact immutable byte/string payloads cannot contain Python references.
 * Keep tracking flags unchanged: gc.track() and objects with C-API slots retain
 * their existing behavior. Subclasses may have attributes and are never skipped.
 */
static inline bool PyObject__gc_has_children(const PyObject* self) {
    return self->slots != 0 || (self->type != tp_str && self->type != tp_bytes);
}

static inline bool PyObject__gc_is_marked(const PyObject* self, uint8_t mark_state) {
    return (self->gc_marked & TINYPY_GC_MARK_MASK) == mark_state;
}

/* Record that the lines an Immix object spans are live in this collection;
 * returns its size (0 for a large object, which has no lines). */
static inline size_t PyObject__gc_mark_lines(const PyObject* self, uint8_t epoch) {
    if(self->gc_marked & TINYPY_GC_LARGE) return 0;
    const uintptr_t addr = (uintptr_t)self;
    const uintptr_t block = addr & ~(uintptr_t)(TINYPY_IMMIX_BLOCK_SIZE - 1);
    uint8_t* lines = (uint8_t*)block; /* the line table starts the block */
    const uintptr_t offset = addr - block;
    const uintptr_t size = (uintptr_t)self->size_8b << 3;
    uintptr_t line = offset >> TINYPY_IMMIX_LINE_BITS;
    const uintptr_t last = (offset + size - 1) >> TINYPY_IMMIX_LINE_BITS;
    /* Parallel markers share the table's cache line: write only on change. */
    do {
        if(lines[line] != epoch) lines[line] = epoch;
    } while(++line <= last);
    return (size_t)size;
}

/*
 * Marking a reference reads (and writes) the object's header, rarely cached.
 * Loops over arrays of references prefetch the header TINYPY_GC_PREFETCH_DISTANCE
 * items ahead: 32 measured best (gc_live_heap marking -28%, a shuffled heap
 * -7%; 8 and 16 hid too little latency, 64 was no better). Prefetching the
 * block's line-table entry too did not help: blocks share it. Prefetches never
 * fault; scalars are skipped so their bits never look like addresses.
 */
#if(defined(__GNUC__) || defined(__clang__)) && !defined(TINYPY_GC_NO_PREFETCH)
#define TINYPY_GC_PREFETCH(p) __builtin_prefetch((const void*)(p), 1, 3)
#else
#define TINYPY_GC_PREFETCH(p) ((void)0)
#endif
#ifndef TINYPY_GC_PREFETCH_DISTANCE
#define TINYPY_GC_PREFETCH_DISTANCE 32
#endif

static inline void tinypy__gc_prefetch_value(const py_TValue* val) {
    if(val->is_ptr) TINYPY_GC_PREFETCH(val->_obj);
}

/* Census/verification visit (heap.c): true the first time it sees `obj`. */
bool tinypy__gc_visit_special(PyObject* obj, PkGcMarker* marker);

/*
 * Mark `obj`: set its mark state and its lines, and queue it for tracing when
 * it may hold references. Returns false when it was already marked. A marked
 * object of a barriered type becomes UNLOGGED (old, not yet remembered); one
 * of a rescanned type joins the rescan list.
 */
static inline bool PyObject__gc_mark_plain(PyObject* obj, PkGcMarker* marker) {
    const uint8_t bits = obj->gc_marked;
    if((bits & TINYPY_GC_MARK_MASK) == marker->mark_state) return false;
    const uint8_t unlogged = (bits & TINYPY_GC_RESCAN) ? 0 : TINYPY_GC_UNLOGGED;
    obj->gc_marked = (uint8_t)((bits & ~TINYPY_GC_MARK_MASK) | marker->mark_state | unlogged);
    marker->marked_bytes += PyObject__gc_mark_lines(obj, marker->line_epoch);
    marker->marked++;
    if(bits & TINYPY_GC_RESCAN) c11_vector__push(PyObject*, &marker->rescan, obj);
    return true;
}

/* PkGcMarker::special: flags for ordinary marking, or one visiting mode. */
#define TINYPY_GC_SPECIAL_COUNT 0x01    /* also count marked objects per type */
#define TINYPY_GC_SPECIAL_EVACUATE 0x02 /* move objects out of evacuation candidate blocks */
/* Several markers evacuate at once (heap.c): moving an object is claimed with
 * an atomic operation on its header. Combines with EVACUATE only. */
#define TINYPY_GC_SPECIAL_PARALLEL 0x04
#define TINYPY_GC_SPECIAL_CENSUS 0x10   /* side-table visit: count reachable objects per type */
#define TINYPY_GC_SPECIAL_VERIFY 0x20   /* side-table visit: every reachable object must be marked */
/* After evacuation: only redirect references to moved objects (in untracked
 * objects, whose references marking does not trace). */
#define TINYPY_GC_SPECIAL_FIXUP 0x40
#define TINYPY_GC_SPECIAL_FINALIZERS 0x80 /* register live instances after __del__ is added */
#define TINYPY_GC_SPECIAL_VISITS (TINYPY_GC_SPECIAL_CENSUS | TINYPY_GC_SPECIAL_VERIFY | TINYPY_GC_SPECIAL_FINALIZERS)

/* Marking an object reached without a reference to update (never moves it). */
static inline bool PyObject__gc_mark(PyObject* obj, c11_vector* p_stack) {
    PkGcMarker* marker = (PkGcMarker*)p_stack;
    if(marker->special & TINYPY_GC_SPECIAL_VISITS) return tinypy__gc_visit_special(obj, marker);
    return PyObject__gc_mark_plain(obj, marker);
}

/* The special modes, from a reference (heap.c): evacuation updates it. */
void tinypy__gc_mark_value_special(py_Ref val, PkGcMarker* marker);

static inline void tinypy__gc_mark_value(py_Ref val, c11_vector* p_stack) {
    PkGcMarker* marker = (PkGcMarker*)p_stack;
    if(marker->special) {
        tinypy__gc_mark_value_special(val, marker);
        return;
    }
    PyObject* obj = val->_obj;
    if(PyObject__gc_mark_plain(obj, marker) && !(obj->gc_marked & TINYPY_GC_UNTRACKED) &&
       PyObject__gc_has_children(obj))
        c11_vector__push(PyObject*, p_stack, obj);
}

/* Mark the object al references (updating al if the object moves). */
#define tinypy__mark_value(val)                                                                        \
    if((val)->is_ptr) tinypy__gc_mark_value((val), p_stack)
