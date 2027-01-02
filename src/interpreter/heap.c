#include "tinypy/interpreter/generator.h"
#include "tinypy/interpreter/heap.h"
#include "tinypy/config.h"
#include "tinypy/interpreter/shape.h"
#include "tinypy/compiler/hir_source.h"
#include "tinypy/objects/codeobject.h"
#include "tinypy/interpreter/typeinfo.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/interpreter/regvm.h"
#include "tinypy/objects/base.h"
#include "tinypy/common/sstream.h"
#include "tinypy/tinypy.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <setjmp.h>
#include <string.h>
#include "tinypy/common/stack_bounds.h"
#include "tinypy/interpreter/perf.h"

static uint8_t encode_size_8b(int size, int* out_size) {
    int bit_length = c11__bit_length(size);
    int min_val = 1 << (bit_length - 1);
    int gap = min_val;
    float ratio = (float)(size - min_val) / gap;
    int ratio_3bit = (int)(ratio * 7.999f);
    *out_size = min_val + (int)(gap * ((float)ratio_3bit / 7.999f));
    return (uint8_t)((bit_length << 3) | ratio_3bit);
}

static int decode_size_8b(uint8_t byte) {
    int bit_length = byte >> 3;
    int ratio_3bit = byte & 0x07;
    int min_val = 1 << (bit_length - 1);
    int gap = min_val;
    float ratio = (float)ratio_3bit / 7.999f;
    return min_val + (int)(gap * ratio);
}

/*
 * How many attributes the __init__ methods of a class, its own and those of
 * its bases, store into self: every `self.x = ...` the compiler saw there
 * (OP_STORE_SELF_ATTR; an OP_STORE_ATTR right after the load of the first
 * local, which is what a first parameter of another name gives), each name
 * once. Read from the methods' source operations, at most as many as an
 * instance keeps in itself.
 */
TINYPY_REGVM_NOINLINE static unsigned type_init_fields(const py_TypeInfo* ti) {
    py_Name names[TINYPY_SHAPE_MAX_INLINE_CAPACITY];
    unsigned count = 0;
    const TypePointer* types = (const TypePointer*)tinypy_current_vm->types.data;
    for(int i = 0; i < ti->mro_count; i++) {
        py_TypeInfo* cls = types[ti->mro[i]].ti;
        if(!cls->is_python || !cls->self.is_ptr) continue;
        py_Ref init = py_getdict(&cls->self, __init__);
        if(init == NULL || init->type != tp_function) continue;
        const Function* fn = py_touserdata(init);
        if(fn->cfunc != NULL || fn->decl == NULL) continue;
        const CodeObject* co = &fn->decl->code;
        if(!co->source_packed) continue;
        const int32_t n = PyHirSource__count(co);
        bool self_loaded = false; /* the operation before pushed the first local */
        for(int32_t ip = 0; ip < n; ip++) {
            const PyHirSourceHeader h = PyHirSource__header(co, ip);
            const bool store = h.opcode == OP_STORE_SELF_ATTR || (h.opcode == OP_STORE_ATTR && self_loaded);
            self_loaded = h.opcode == OP_LOAD_FAST && h.immediate == 0;
            if(!store || h.immediate >= co->names.length) continue;
            const py_Name name = c11__getitem(py_Name, &co->names, h.immediate);
            unsigned k = 0;
            while(k < count && names[k] != name) k++;
            if(k < count) continue;
            if(count == TINYPY_SHAPE_MAX_INLINE_CAPACITY) return count;
            names[count++] = name;
        }
    }
    return count;
}

/*
 * Return the lazily created shape arena owned by the given Python type.
 * VM__dtor() releases these arenas after all heap objects are destroyed.
 *
 * It is made for the type's first instance, when its class statement is long
 * done: what its __init__ stores into self (or the fields it declares as a
 * dataclass) sizes the first instances (ShapeArena::first_capacity), so an
 * object that is the only one of its class, made before the class has seen
 * how many attributes its instances reach, has room for them from the start.
 */
/* A dataclass stores its fields from a loop over their names (dataclasses.py),
 * where no `self.x = ...` shows them: how many it declares. */
static unsigned type_dataclass_fields(py_TypeInfo* ti) {
    py_Ref fields = tinypy_tpfindname(ti, py_name("__dataclass_fields__"));
    if(fields == NULL || fields->type != tp_dict) return 0;
    const int count = py_dict_len(fields);
    return count < (int)TINYPY_SHAPE_MAX_INLINE_CAPACITY ? (unsigned)count : TINYPY_SHAPE_MAX_INLINE_CAPACITY;
}

TINYPY_REGVM_NOINLINE static ShapeArena* type_shape_arena_new(py_TypeInfo* typeinfo) {
    ShapeArena* arena = ShapeArena__new();
    unsigned fields = type_init_fields(typeinfo);
    const unsigned declared = type_dataclass_fields(typeinfo);
    if(declared > fields) fields = declared;
    if(fields > arena->first_capacity) arena->first_capacity = (uint16_t)fields;
    typeinfo->shape_arena = arena;
    return arena;
}

/* (Called for every instance made: the arena that is there, with no frame.) */
ShapeArena* tinypy_type_shape_arena(py_Type type) {
    py_TypeInfo* typeinfo = tinypy_typeinfo(type);
    ShapeArena* arena = typeinfo->shape_arena;
    if(arena != NULL) return arena;
    return type_shape_arena_new(typeinfo);
}

static void gc_debug_read_env(void);
#if TINYPY_USE_MIMALLOC && defined(__linux__)
void tinypy_mimalloc_heap_size(size_t bytes); /* build/large_blocks.c */
#endif
static size_t next_threshold(const ManagedHeap* self);
static int gc_parallel_workers(void);
/* TINYPY_GC_STRESS=N: collect every N * 64 bytes (about N typical allocations). */
static int gc_stress_threshold;
static int gc_trace_enabled; /* TINYPY_GC_TRACE=1: one line per collection */
/* TINYPY_GC_EVACUATE: 0 never, 1 opportunistic (default), all: every collection
 * is major and moves every movable object, and freed lines are poisoned. */
static int gc_evacuate_mode = 1;
/* TINYPY_GC_YOUNG_COPY: 0 never, 1 while few young objects survive (default),
 * all: every collection copies every movable young survivor (stress). */
static int gc_young_copy_mode = 1;
/*
 * major_growth is a bet that what gets promoted stays alive, won by the last
 * majors. A program that changes what it does loses it whole: merkletrees
 * builds two trees that stay (two majors find nothing dead, 37 MB alive,
 * growth 4) and then trees that die right after being promoted, 148 MB of
 * them before the next major looked. So the bet is only made up to this many
 * bytes: above them the budget is what the last major left alive, and the
 * heap a program can reach is twice its live data or this much over it.
 * What it costs is a major that finds nothing dead, in a heap that only
 * grows: DEVLOG.md ("The bet of the major budget") has the sizes where one
 * appears. TINYPY_GC_MAJOR_GROWTH_LIMIT=<megabytes> in the environment
 * replaces it (tests, measurements).
 */
#ifndef TINYPY_GC_MAJOR_GROWTH_LIMIT
#define TINYPY_GC_MAJOR_GROWTH_LIMIT ((size_t)64 << 20) /* bytes */
#endif
static size_t gc_major_growth_limit = TINYPY_GC_MAJOR_GROWTH_LIMIT;

/*
 * External accounting: containers (lists, dicts, native vectors) keep their
 * items in malloc'd buffers, not in the heap. Their growth counts toward the
 * next collection like heap allocation, or a loop building big temporary
 * lists would grow without bound between collections.
 */
static void gc_external_growth(size_t bytes) {
    VM* vm = tinypy_current_vm;
    if(vm == NULL || vm->heap.gc_collecting) return;
    vm->heap.gc_counter += bytes;
}

void ManagedHeap__ctor(ManagedHeap* self) {
    c11__vector_growth_hook = gc_external_growth;
    ImmixSpace__ctor(&self->immix);
    c11_vector__ctor(&self->large_objects, sizeof(PyObject*));
    c11_vector__ctor(&self->young_finalizers, sizeof(PyObject*));
    c11_vector__ctor(&self->old_finalizers, sizeof(PyObject*));
    c11_vector__ctor(&self->python_finalizers, sizeof(PythonFinalizer));
    c11_vector__ctor(&self->marker.stack, sizeof(PyObject*));
    c11_vector__ctor(&self->marker.rescan, sizeof(PyObject*));
    c11_vector__ctor(&self->marker.untracked, sizeof(PyObject*));
    self->marker.mark_state = 1;
    self->marker.line_epoch = self->immix.epoch;
    self->marker.special = 0;
    self->marker.marked = 0;
    self->marker.marked_bytes = 0;
    self->marker.external_bytes = 0;
    self->marker.seeds = 0;
    self->marker.scanning = NULL;
    self->marker.visited = NULL;
    self->marker.work = 0;
    self->marker.evacuated = 0;
    self->marker.evacuated_bytes = 0;
    self->marker.young_copied = 0;
    self->marker.worker = NULL;
    self->marker.parallel_hint = false;
    self->marker.parallel = false;
    self->total_parallel_marks = 0;
    const size_t rs_capacity = 4096;
    self->rs_data = py_malloc(rs_capacity * sizeof(PyObject*));
    if(self->rs_data == NULL) c11__abort("out of memory");
    self->rs_cursor = self->rs_data;
    self->rs_limit = self->rs_data + rs_capacity;
    self->rs_overflow = 0;
    self->live_bytes_at_last_major = 0;
    self->promoted_bytes_since_major = 0;
    self->large_bytes_at_last_gc = 0;
    self->major_growth = 1;
    self->last_minor_work = 0;
    self->last_major_work = 0;
    self->immix_bytes_since_gc = 0;
    self->objects_since_gc = 0;
    /* Assume most survive (no copying) until a minor collection measures it:
     * startup builds long-lived structures. */
    self->last_young_survival = 1024;
    self->young_growth = 1;
    self->promotes_garbage = false;
    self->total_evacuated_objects = 0;
    self->total_evacuated_bytes = 0;
    self->total_young_copied = 0;
    self->large_total_size = 0;
    self->live_objects = 0;
    self->marker.census = NULL;
    self->census_live = NULL;
    self->census_alloc = NULL;
    self->census_length = 0;

    for(int i = 0; i < (int)c11__count_array(self->freed_ma); i++) {
        self->freed_ma[i] = 0;
    }
    gc_debug_read_env();
    self->gc_threshold = next_threshold(self);
    self->gc_counter = 0;
    self->last_mark_work = 0;
    self->total_minor_collections = 0;
    self->total_major_collections = 0;
    self->total_objects_freed = 0;
    self->gc_enabled = true;
    self->gc_collecting = false;
    self->debug_callback = *py_None();
}

static void finalize_all(c11_vector* objects) {
    for(int i = 0; i < objects->length; i++) PyObject__dtor(c11__getitem(PyObject*, objects, i));
    c11_vector__dtor(objects);
}

void ManagedHeap__dtor(ManagedHeap* self) {
    c11_vector__dtor(&self->python_finalizers);
    finalize_all(&self->young_finalizers);
    finalize_all(&self->old_finalizers);
    for(int i = 0; i < self->large_objects.length; i++) {
        PyObject* obj = c11__getitem(PyObject*, &self->large_objects, i);
        PyObject__dtor(obj);
        py_free(obj);
    }
    c11_vector__dtor(&self->large_objects);
    c11_vector__dtor(&self->marker.stack);
    c11_vector__dtor(&self->marker.rescan);
    c11_vector__dtor(&self->marker.untracked);
    py_free(self->rs_data);
    py_free(self->census_live);
    py_free(self->census_alloc);
    ImmixSpace__dtor(&self->immix);
}

static void census_resize(ManagedHeap* self, int length) {
    if(length <= self->census_length) return;
    self->census_live = py_realloc(self->census_live, (size_t)length * sizeof(int));
    self->census_alloc = py_realloc(self->census_alloc, (size_t)length * sizeof(int));
    if(self->census_live == NULL || self->census_alloc == NULL) c11__abort("out of memory");
    const size_t added = (size_t)(length - self->census_length) * sizeof(int);
    memset(self->census_live + self->census_length, 0, added);
    memset(self->census_alloc + self->census_length, 0, added);
    self->census_length = length;
}

static void census_count_alloc(ManagedHeap* self, py_Type type) {
    if(type >= self->census_length) census_resize(self, type + 16);
    self->census_alloc[type]++;
}

size_t ManagedHeap__committed_bytes(const ManagedHeap* self) {
    return ImmixSpace__committed_bytes(&self->immix) + self->large_total_size;
}

static void ManagedHeap__fire_debug_callback_start(ManagedHeap* self) {
    py_push(&self->debug_callback);
    py_pushnil();
    py_newstr(py_pushtmp(), "start");
    py_newstr(py_pushtmp(), "");
    bool ok = py_vectorcall(2, 0);
    if(!ok) {
        char* msg = py_formatexc();
        c11__abort("gc_debug_callback error!!\n%s", msg);
    }
}

static void ManagedHeap__fire_debug_callback_stop(ManagedHeap* self,
                                                  ManagedHeapSwpetInfo* out_info) {
    assert(out_info != NULL);

    c11_sbuf buf;
    c11_sbuf__ctor(&buf);

    const int64_t NANOS_PER_MS = 1000000000 / 1000;
    const char* DIVIDER = "------------------------------------------------------------\n";

    int64_t mark_ms = (out_info->mark_end_ns - out_info->start_ns) / NANOS_PER_MS;
    int64_t swpet_ms = (out_info->swpet_end_ns - out_info->mark_end_ns) / NANOS_PER_MS;

    c11_sbuf__write_cstr(&buf, DIVIDER);
    tinypy_sprintf(&buf, "start:        %f\n", out_info->start_ns / 1e9);
    tinypy_sprintf(&buf, "mark_ms:      %i\n", (py_i64)mark_ms);
    tinypy_sprintf(&buf, "swpet_ms:     %i\n", (py_i64)swpet_ms);
    tinypy_sprintf(&buf, "total_ms:     %i\n", (py_i64)(mark_ms + swpet_ms));
    c11_sbuf__write_cstr(&buf, DIVIDER);
    tinypy_sprintf(&buf, "types_length: %d\n", out_info->types_length);
    tinypy_sprintf(&buf, "small_freed:  %d\n", out_info->small_freed);
    tinypy_sprintf(&buf, "large_freed:  %d\n", out_info->large_freed);
    c11_sbuf__write_cstr(&buf, DIVIDER);

    if(out_info->small_freed != 0 || out_info->large_freed != 0) {
        /* Per type: finalized Immix objects (others are reclaimed unvisited). */
        char line_buf[256];
        for(int i = 0; i < out_info->types_length; i++) {
            const char* type_name = py_tpname(i);
            int s_freed = out_info->small_types[i];
            int l_freed = out_info->large_types[i];
            if(s_freed == 0 && l_freed == 0) continue;
            snprintf(line_buf,
                     sizeof(line_buf),
                     "[%-24s] small: %6d  large: %6d\n",
                     type_name,
                     s_freed,
                     l_freed);
            c11_sbuf__write_cstr(&buf, line_buf);
        }
        c11_sbuf__write_cstr(&buf, DIVIDER);
    }

    tinypy_sprintf(&buf, "auto_thres.before:        %d\n", out_info->auto_thres.before);
    tinypy_sprintf(&buf, "auto_thres.after:         %d\n", out_info->auto_thres.after);
    tinypy_sprintf(&buf, "auto_thres.upper:         %d\n", out_info->auto_thres.upper);
    tinypy_sprintf(&buf, "auto_thres.lower:         %d\n", out_info->auto_thres.lower);
    tinypy_sprintf(&buf, "auto_thres.avg_freed:     %d\n", out_info->auto_thres.avg_freed);
    tinypy_sprintf(&buf, "auto_thres.free_ratio:    %f\n", out_info->auto_thres.free_ratio);
    c11_sbuf__write_cstr(&buf, DIVIDER);

    py_push(&self->debug_callback);
    py_pushnil();
    py_newstr(py_pushtmp(), "stop");
    py_StackRef arg = py_pushtmp();
    c11_sbuf__py_submit(&buf, arg);
    bool ok = py_vectorcall(2, 0);
    if(!ok) {
        char* msg = py_formatexc();
        c11__abort("gc_debug_callback error!!\n%s", msg);
    }
}

#ifndef TINYPY_GC_MAX_PACED_THRESHOLD
#define TINYPY_GC_MAX_PACED_THRESHOLD (256 << 20) /* bytes */
#endif

/* TINYPY_GC_STATS=1: time spent marking/sweeping, reported at VM shutdown. */
static int gc_stats_enabled = -1;
static int64_t gc_stats_ns[2][2]; /* [major][mark, sweep] */
static uint64_t gc_stats_count[2];
static uint64_t gc_stats_work[2];
static size_t gc_stats_peak_committed;

static void gc_stats_read_env(void) {
    if(gc_stats_enabled >= 0) return;
    const char* env = getenv("TINYPY_GC_STATS");
    gc_stats_enabled = env != NULL && env[0] != '\0' && env[0] != '0';
}

void ManagedHeap__report(ManagedHeap* self) {
    gc_stats_read_env();
    if(gc_stats_enabled != 1) return;
    for(int major = 0; major < 2; major++) {
        fprintf(stderr, "[TinyPy GC] %s: %llu collections, mark %.3f ms, sweep %.3f ms, mark work %llu\n",
                major ? "major" : "minor", (unsigned long long)gc_stats_count[major],
                gc_stats_ns[major][0] / 1e6, gc_stats_ns[major][1] / 1e6,
                (unsigned long long)gc_stats_work[major]);
    }
    fprintf(stderr,
            "[TinyPy GC] live objects %zu, rescanned %d, evacuated %llu objects (%llu KB, %llu young), "
            "immix %zu KB committed (peak %zu KB), large objects %d (%zu KB)\n",
            self->live_objects, self->marker.rescan.length, (unsigned long long)self->total_evacuated_objects,
            (unsigned long long)(self->total_evacuated_bytes / 1024),
            (unsigned long long)self->total_young_copied,
            ImmixSpace__committed_bytes(&self->immix) / 1024, gc_stats_peak_committed / 1024,
            self->large_objects.length, self->large_total_size / 1024);
    fprintf(stderr, "[TinyPy GC] parallel marking passes %llu (%d worker threads)\n",
            (unsigned long long)self->total_parallel_marks, gc_parallel_workers());
}

/* Run PyObject__dtor on the dead finalizable objects of `list`; survivors are
 * appended to `survivors` (which may be `list` itself). */
static int sweep_finalizers(ManagedHeap* self, c11_vector* list, c11_vector* survivors,
                            int* out_types) {
    const uint8_t state = self->marker.mark_state;
    PyObject** items = list->data;
    const int length = list->length;
    int kept = 0, freed = 0;
    if(survivors == list) {
        for(int i = 0; i < length; i++) {
            PyObject* obj = items[i];
            if(PyObject__is_forwarded(obj)) obj = PyObject__forwardee(obj);
            if(PyObject__gc_is_marked(obj, state)) {
                items[kept++] = obj;
            } else {
                if(out_types) out_types[obj->type]++;
                PyObject__dtor(obj);
                freed++;
            }
        }
        list->length = kept;
        return freed;
    }
    c11_vector__reserve(survivors, survivors->length + length);
    PyObject** out = (PyObject**)survivors->data + survivors->length;
    for(int i = 0; i < length; i++) {
        PyObject* obj = items[i];
        if(PyObject__is_forwarded(obj)) obj = PyObject__forwardee(obj);
        if(PyObject__gc_is_marked(obj, state)) {
            out[kept++] = obj;
        } else {
            if(out_types) out_types[obj->type]++;
            PyObject__dtor(obj);
            freed++;
        }
    }
    survivors->length += kept;
    list->length = 0;
    return freed;
}

static int sweep_large_objects(ManagedHeap* self, int* out_types) {
    const uint8_t state = self->marker.mark_state;
    int kept = 0;
    const int length = self->large_objects.length;
    PyObject** items = self->large_objects.data;
    for(int i = 0; i < length; i++) {
        PyObject* obj = items[i];
        if(PyObject__gc_is_marked(obj, state)) {
            items[kept++] = obj;
        } else {
            if(out_types) out_types[obj->type]++;
            self->large_total_size -= decode_size_8b(obj->size_8b);
            PyObject__dtor(obj);
            py_free(obj);
        }
    }
    self->large_objects.length = kept;
    return length - kept;
}

/* ------------------------------------------------------------------------- */
/* Remembered set                                                             */

void tinypy__gc_remember(PyObject* obj) {
    ManagedHeap* heap = &tinypy_current_vm->heap;
    obj->gc_marked &= (uint8_t)~TINYPY_GC_UNLOGGED;
    if(heap->rs_cursor == heap->rs_limit) {
        const size_t length = (size_t)(heap->rs_limit - heap->rs_data);
        PyObject** data = py_realloc(heap->rs_data, length * 2 * sizeof(PyObject*));
        if(data == NULL) c11__abort("out of memory");
        heap->rs_data = data;
        heap->rs_cursor = data + length;
        heap->rs_limit = data + length * 2;
    }
    *heap->rs_cursor++ = obj;
}

/* ------------------------------------------------------------------------- */
/* Census and verification traversals (side table, headers untouched)        */

typedef struct GcVisited {
    uintptr_t* slots;
    size_t capacity; /* power of two */
    size_t count;
} GcVisited;

static size_t gc_visited_hash(uintptr_t p) {
    uint64_t x = (uint64_t)p >> 3;
    x ^= x >> 33;
    x *= UINT64_C(0xff51afd7ed558ccd);
    x ^= x >> 33;
    return (size_t)x;
}

static bool gc_visited_insert(GcVisited* set, uintptr_t p) {
    if((set->count + 1) * 2 > set->capacity) {
        const size_t capacity = set->capacity ? set->capacity * 2 : 4096;
        uintptr_t* slots = py_malloc(capacity * sizeof(uintptr_t));
        if(slots == NULL) c11__abort("out of memory");
        memset(slots, 0, capacity * sizeof(uintptr_t));
        for(size_t i = 0; i < set->capacity; i++) {
            const uintptr_t q = set->slots[i];
            if(q == 0) continue;
            size_t j = gc_visited_hash(q) & (capacity - 1);
            while(slots[j] != 0) j = (j + 1) & (capacity - 1);
            slots[j] = q;
        }
        py_free(set->slots);
        set->slots = slots;
        set->capacity = capacity;
    }
    size_t i = gc_visited_hash(p) & (set->capacity - 1);
    while(set->slots[i] != 0) {
        if(set->slots[i] == p) return false;
        i = (i + 1) & (set->capacity - 1);
    }
    set->slots[i] = p;
    set->count++;
    return true;
}

/* ------------------------------------------------------------------------- */
/* Evacuation                                                                 */

#if TINYPY_GC_PARALLEL
#include "tinypy/common/threads.h"

/* A GC worker thread's marker and copy allocators. */
typedef struct GcWorker {
    PkGcMarker marker; /* must stay the first member */
    ImmixAllocator evac;
    ImmixAllocator evac_medium;
    c11_thrd_t thread;
    unsigned joined; /* the last parallel pass it took part in */
    char padding[128]; /* workers are adjacent: no shared cache lines */
} GcWorker;
#endif

static bool gc_evacuable_bits(const PyObject* obj, py_Type type, uint8_t bits) {
    if(bits & (TINYPY_GC_PINNED | TINYPY_GC_LARGE | TINYPY_GC_RESCAN)) return false;
    const c11_vector* types = &tinypy_current_vm->types;
    if(type >= types->length || !c11__at(TypePointer, types, type)->gc_movable) return false;
    /* Young: allocated since the last collection (mark state 0). */
    const bool young = (bits & TINYPY_GC_MARK_MASK) == 0;
    return ImmixSpace__can_evacuate(obj, (size_t)obj->size_8b << 3, young);
}

static bool gc_evacuable(const PyObject* obj) { return gc_evacuable_bits(obj, obj->type, obj->gc_marked); }

/* A copy of `obj` (of type `type`, header bits `bits`) outside the candidates. */
static PyObject* gc_copy(PyObject* obj, py_Type type, uint8_t bits, PkGcMarker* marker) {
    ImmixSpace* immix = &tinypy_current_vm->heap.immix;
    ImmixAllocator* evac = &immix->evac;
    ImmixAllocator* medium = &immix->evac_medium;
#if TINYPY_GC_PARALLEL
    if(marker->worker != NULL) {
        GcWorker* worker = marker->worker;
        evac = &worker->evac;
        medium = &worker->evac_medium;
    }
#endif
    const size_t size = (size_t)obj->size_8b << 3;
    PyObject* copy = ImmixSpace__alloc_evac(immix, evac, medium, size);
    memcpy(copy, obj, size);
    copy->type = type;
    /* (A shaped object's fields are in it, or in a block the copy now owns:
     * nothing to follow.) */
    if(type == tp_list) {
        /* A small list keeps its items inside the object (types.h): follow them. */
        const List* list = (const List*)obj->flex;
        if(List__is_inline(list)) ((List*)copy->flex)->data = ((List*)copy->flex)->inline_buf;
    }
    if((bits & TINYPY_GC_MARK_MASK) == 0) marker->young_copied++;
    marker->evacuated++;
    marker->evacuated_bytes += size;
    return copy;
}

/* Copy `obj` out of its candidate block and leave a forwarding address. */
static PyObject* gc_evacuate(PyObject* obj, PkGcMarker* marker) {
    PyObject* copy = gc_copy(obj, obj->type, obj->gc_marked, marker);
    obj->type = TINYPY_GC_FORWARDED_TYPE;
    *(PyObject**)obj->flex = copy;
    return copy;
}

#if TINYPY_GC_PARALLEL
/*
 * Parallel evacuation. Marking stays plain stores (two markers may both mark
 * and trace an object: idempotent), but only one may move it. The first four
 * bytes of the header (type, size, mark bits) are claimed as one word: the
 * mover swaps the type for TINYPY_GC_BUSY_TYPE, copies, writes the forwarding
 * address and only then publishes type 0 (forwarded); a marker that finds an
 * object busy waits for its forwarding address. Whether an object may move
 * depends only on state that is fixed during marking, so every marker treats
 * a given object the same way.
 */
typedef uint32_t __attribute__((may_alias)) gc_header_word;
#define TINYPY_GC_BUSY_TYPE ((py_Type)-1)
#define GC_WORD_TYPE(w) ((py_Type)(int16_t)(uint16_t)((w) & 0xffffu))
#define GC_WORD_BITS(w) ((uint8_t)((w) >> 24))
_Static_assert(offsetof(PyObject, type) == 0 && offsetof(PyObject, size_8b) == 2 &&
                   offsetof(PyObject, gc_marked) == 3,
               "the header word is type, size_8b, gc_marked");

static inline void gc_cpu_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

/* PyObject__gc_mark_lines, for lines other markers may write at once (the
 * same epoch: only the store itself must not tear). */
static size_t gc_mark_lines_shared(const PyObject* obj, uint8_t bits, uint8_t epoch) {
    if(bits & TINYPY_GC_LARGE) return 0;
    const uintptr_t addr = (uintptr_t)obj;
    const uintptr_t block = addr & ~(uintptr_t)(TINYPY_IMMIX_BLOCK_SIZE - 1);
    uint8_t* lines = (uint8_t*)block;
    const uintptr_t offset = addr - block;
    const uintptr_t size = (uintptr_t)obj->size_8b << 3;
    uintptr_t line = offset >> TINYPY_IMMIX_LINE_BITS;
    const uintptr_t last = (offset + size - 1) >> TINYPY_IMMIX_LINE_BITS;
    /* Neighbours share the table's cache line: write only when it changes. */
    do {
        if(__atomic_load_n(&lines[line], __ATOMIC_RELAXED) != epoch)
            __atomic_store_n(&lines[line], epoch, __ATOMIC_RELAXED);
    } while(++line <= last);
    return (size_t)size;
}

static void gc_parallel_mark_value(py_Ref val, PkGcMarker* marker) {
    PyObject* obj = val->_obj;
    gc_header_word* word = (gc_header_word*)obj;
    uint32_t w = __atomic_load_n(word, __ATOMIC_ACQUIRE);
    uint8_t bits;
    for(;;) {
        const py_Type type = GC_WORD_TYPE(w);
        if(type == TINYPY_GC_FORWARDED_TYPE) {
            val->_obj = PyObject__forwardee(obj); /* marked and queued by its mover */
            return;
        }
        if(type == TINYPY_GC_BUSY_TYPE) {
            gc_cpu_relax();
            w = __atomic_load_n(word, __ATOMIC_ACQUIRE);
            continue;
        }
        bits = GC_WORD_BITS(w);
        if((bits & TINYPY_GC_MARK_MASK) == marker->mark_state) return;
        const uint8_t unlogged = (bits & TINYPY_GC_RESCAN) ? 0 : TINYPY_GC_UNLOGGED;
        const uint8_t marked = (uint8_t)((bits & ~TINYPY_GC_MARK_MASK) | marker->mark_state | unlogged);
        if(!gc_evacuable_bits(obj, type, bits)) {
            /* Stays: mark it as a serial pass would. */
            __atomic_store_n(&obj->gc_marked, marked, __ATOMIC_RELAXED);
            break;
        }
        const uint32_t busy = (w & 0xffff0000u) | (uint16_t)TINYPY_GC_BUSY_TYPE;
        if(!__atomic_compare_exchange_n(word, &w, busy, false, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE)) continue;
        PyObject* copy = gc_copy(obj, type, bits, marker);
        copy->gc_marked = marked;
        *(PyObject**)obj->flex = copy;
        __atomic_store_n(word, (busy & 0xffff0000u) | (uint16_t)TINYPY_GC_FORWARDED_TYPE, __ATOMIC_RELEASE);
        val->_obj = copy;
        obj = copy;
        break;
    }
    /* Marked by this marker. */
    marker->marked_bytes += gc_mark_lines_shared(obj, bits, marker->line_epoch);
    marker->marked++;
    if(bits & TINYPY_GC_RESCAN) c11_vector__push(PyObject*, &marker->rescan, obj);
    if(!PyObject__gc_has_children(obj)) return;
    if(!(bits & TINYPY_GC_UNTRACKED)) {
        c11_vector__push(PyObject*, &marker->stack, obj);
    } else if(marker->special & TINYPY_GC_SPECIAL_EVACUATE) {
        c11_vector__push(PyObject*, &marker->untracked, obj);
    }
}
#endif

void tinypy__gc_mark_value_special(py_Ref val, PkGcMarker* marker) {
    PyObject* obj = val->_obj;
#if TINYPY_GC_PARALLEL
    if(marker->special & TINYPY_GC_SPECIAL_PARALLEL) {
        gc_parallel_mark_value(val, marker);
        return;
    }
#endif
    if(marker->special == TINYPY_GC_SPECIAL_FIXUP) {
        if(PyObject__is_forwarded(obj)) val->_obj = PyObject__forwardee(obj);
        return;
    }
    if(marker->special & TINYPY_GC_SPECIAL_VISITS) {
        if(PyObject__is_forwarded(obj)) {
            const PyObject* parent = marker->scanning;
            fprintf(stderr,
                    "[TinyPy GC] verification failed: a reference to an evacuated object was not "
                    "updated (referenced from %s %p)\n",
                    parent ? py_tpname(parent->type) : "a root", (void*)parent);
            c11__abort("GC verification failed");
        }
        if(tinypy__gc_visit_special(obj, marker) && !(obj->gc_marked & TINYPY_GC_UNTRACKED) &&
           PyObject__gc_has_children(obj))
            c11_vector__push(PyObject*, &marker->stack, obj);
        return;
    }
    if(marker->special & TINYPY_GC_SPECIAL_EVACUATE) {
        if(PyObject__is_forwarded(obj)) {
            val->_obj = PyObject__forwardee(obj); /* already marked and queued */
            return;
        }
        if(!PyObject__gc_is_marked(obj, marker->mark_state) && gc_evacuable(obj)) {
            obj = gc_evacuate(obj, marker);
            val->_obj = obj;
        }
    }
    if(!PyObject__gc_mark_plain(obj, marker)) return;
    if(marker->special & TINYPY_GC_SPECIAL_COUNT) marker->census[obj->type]++;
    if(!PyObject__gc_has_children(obj)) return;
    if(!(obj->gc_marked & TINYPY_GC_UNTRACKED)) {
        c11_vector__push(PyObject*, &marker->stack, obj);
    } else if(marker->special & TINYPY_GC_SPECIAL_EVACUATE) {
        /* Not traced, but its references may point to objects that move. */
        c11_vector__push(PyObject*, &marker->untracked, obj);
    }
}

static TINYPY_REGVM_COLD void register_python_finalizer(ManagedHeap* self, PyObject* obj) {
    PyObject__pin(obj);
    PythonFinalizer entry = {obj, false};
    c11_vector__push(PythonFinalizer, &self->python_finalizers, entry);
}

bool tinypy__gc_visit_special(PyObject* obj, PkGcMarker* marker) {
    if(marker->special == TINYPY_GC_SPECIAL_VERIFY &&
       (obj->type <= 0 || obj->type >= tinypy_current_vm->types.length)) {
        /* Not an object: one that was freed, its memory used again or
         * overwritten since (TINYPY_GC_EVACUATE=all). Almost always a
         * reference nothing traced for a while: marking took it for an
         * object all the same, and what it wrote there is anyone's guess. */
        const PyObject* parent = marker->scanning;
        fprintf(stderr,
                "[TinyPy GC] verification failed: a reference to %p, which is not an object "
                "(type %d; referenced from %s %p)\n",
                (void*)obj, (int)obj->type, parent ? py_tpname(parent->type) : "a root", (void*)parent);
        c11__abort("GC verification failed");
    }
    if(!gc_visited_insert(marker->visited, (uintptr_t)obj)) return false;
    if(marker->special == TINYPY_GC_SPECIAL_FINALIZERS) {
        if(tinypy_typeinfo(obj->type)->has_del) {
            ManagedHeap* heap = &tinypy_current_vm->heap;
            GcVisited* registered = (GcVisited*)marker->visited + 1;
            if(gc_visited_insert(registered, (uintptr_t)obj)) register_python_finalizer(heap, obj);
        }
    } else if(marker->special == TINYPY_GC_SPECIAL_CENSUS) {
        marker->census[obj->type]++;
    } else if(!PyObject__gc_is_marked(obj, marker->mark_state)) {
        /* A reachable object the collection did not mark: it is about to be
         * reclaimed. Almost always a reference store without a write barrier
         * into the object being scanned. */
        const PyObject* parent = marker->scanning;
        fprintf(stderr,
                "[TinyPy GC] verification failed: reachable %s object %p is not marked "
                "(referenced from %s %p%s)\n",
                py_tpname(obj->type), (void*)obj, parent ? py_tpname(parent->type) : "a root",
                (void*)parent,
                parent && (parent->gc_marked & TINYPY_GC_RESCAN) ? ", rescanned type" : "");
        c11__abort("GC verification failed");
    }
    return true;
}

/* Trace everything reachable in a side-table mode (census or verification). */
static void gc_special_traversal(ManagedHeap* self, uint8_t mode, int* census) {
    GcVisited visited[2] = {{0}};
    if(mode == TINYPY_GC_SPECIAL_FINALIZERS) {
        c11__foreach(PythonFinalizer, &self->python_finalizers, entry)
            gc_visited_insert(&visited[1], (uintptr_t)entry->object);
    }
    PkGcMarker saved = self->marker;
    const size_t work = self->last_mark_work;
    c11_vector rescan_unused;
    c11_vector__ctor(&rescan_unused, sizeof(PyObject*));
    self->marker.rescan = rescan_unused;
    self->marker.special = mode;
    self->marker.census = census;
    self->marker.visited = visited;
    ManagedHeap__mark(self);
    c11_vector__dtor(&self->marker.rescan);
    saved.stack = self->marker.stack; /* the worklist may have grown */
    self->marker = saved;
    self->last_mark_work = work;
    py_free(visited[0].slots);
    py_free(visited[1].slots);
}

void ManagedHeap__refresh_python_finalizers(ManagedHeap* self) {
    /* A class may acquire __del__ after its instances already exist. Only
     * this rare namespace mutation needs a full traversal; allocation and
     * ordinary collections inspect the registered types/instances only. */
    bool collecting = self->gc_collecting;
    self->gc_collecting = true;
    gc_special_traversal(self, TINYPY_GC_SPECIAL_FINALIZERS, NULL);
    self->gc_collecting = collecting;
}

void ManagedHeap__register_python_finalizer(ManagedHeap* self, PyObject* obj) {
    register_python_finalizer(self, obj);
}

/* A registered object that died: is there anything to run for it? A
 * generator only while it is suspended inside a try region. */
static bool python_finalizer_due(const PyObject* obj) {
    return !tinypy_generator_type(obj->type) || tinypy_generator_finalizable(obj);
}

static void call_python_finalizer(PyObject* obj) {
    VM* vm = tinypy_current_vm;
    const bool generator = tinypy_generator_type(obj->type);
    py_Ref method = generator ? NULL : py_tpfindmagic(obj->type, __del__);
    if(method == NULL && !generator) return;
    py_TValue receiver = {.type = obj->type, .is_ptr = true, ._obj = obj};
    py_push(&vm->last_retval);
    py_push(&vm->unhandled_exc);
    py_newnil(&vm->unhandled_exc);
    if(generator) {
        tinypy_generator_finalize(&receiver);
    } else if(!tinypy_call_descriptor(method, &receiver, NULL, NULL)) {
        fprintf(stderr, "Exception ignored in __del__ of %s:\n", py_tpname(obj->type));
        py_printexc();
        py_clearexc(NULL);
    }
    vm->unhandled_exc = *py_peek(-1);
    vm->last_retval = *py_peek(-2);
    py_shrink(2);
}

static int later_suspended_first(const void* a, const void* b) {
    const uint64_t x = tinypy_generator_stamp(*(PyObject* const*)a);
    const uint64_t y = tinypy_generator_stamp(*(PyObject* const*)b);
    return x > y ? -1 : x < y ? 1 : 0;
}

/* Finalize `objects` (PyObject*, in registration order): generators first,
 * the last suspended first, so that a consumer is closed before its sources
 * (generator.h); then the instances with __del__, in their order. */
static void call_python_finalizers(c11_vector* objects) {
    PyObject** items = (PyObject**)objects->data;
    const int count = objects->length;
    /* Generators to the front, the rest keeping their order behind them. */
    int generators = 0;
    for(int i = 0; i < count; i++) generators += tinypy_generator_type(items[i]->type);
    if(generators > 0 && generators < count) {
        PyObject** others = py_malloc((size_t)(count - generators) * sizeof(PyObject*));
        if(others == NULL) c11__abort("out of memory");
        int g = 0, o = 0;
        for(int i = 0; i < count; i++) {
            if(tinypy_generator_type(items[i]->type)) items[g++] = items[i];
            else others[o++] = items[i];
        }
        memcpy(items + g, others, (size_t)o * sizeof(PyObject*));
        py_free(others);
    }
    if(generators > 1) qsort(items, (size_t)generators, sizeof(PyObject*), later_suspended_first);
    for(int i = 0; i < count; i++) call_python_finalizer(items[i]);
}

void ManagedHeap__finalize_python(ManagedHeap* self) {
    /* Shutdown runs while modules, types, JIT code and shape arenas still
     * exist. A destructor may allocate, so process a bounded snapshot. */
    self->gc_collecting = true;
    c11_vector pending;
    c11_vector__ctor(&pending, sizeof(PyObject*));
    int count = self->python_finalizers.length;
    for(int i = 0; i < count; i++) {
        PythonFinalizer* entry = c11__at(PythonFinalizer, &self->python_finalizers, i);
        if(entry->finalized) continue;
        entry->finalized = true;
        c11_vector__push(PyObject*, &pending, entry->object);
    }
    call_python_finalizers(&pending);
    c11_vector__dtor(&pending);
}

/* ------------------------------------------------------------------------- */
/* Parallel marking                                                           */

bool tinypy__gc_parallel_eager;
bool tinypy__gc_stack_poison;

/* Values traced by the previous pass of a kind (minor, major) above which the
 * next one starts parallel. */
#ifndef TINYPY_GC_PARALLEL_HINT_WORK
#define TINYPY_GC_PARALLEL_HINT_WORK (256u * 1024u)
#endif

#ifndef TINYPY_GC_DEFAULT_THREADS
#define TINYPY_GC_DEFAULT_THREADS 8
#endif
#define TINYPY_GC_MAX_THREADS 64

/* TINYPY_GC_THREADS=N: markers per collection, the collecting thread
 * included (1: always serial). Default: the processors, at most
 * TINYPY_GC_DEFAULT_THREADS. */
static int gc_threads_setting;

static int gc_thread_count(void) {
    if(gc_threads_setting == 0) {
        const char* env = getenv("TINYPY_GC_THREADS");
        int n = env != NULL ? atoi(env) : 0;
        if(n <= 0) {
            n = c11_cpu_count();
            if(n > TINYPY_GC_DEFAULT_THREADS) n = TINYPY_GC_DEFAULT_THREADS;
        }
        if(n > TINYPY_GC_MAX_THREADS) n = TINYPY_GC_MAX_THREADS;
        gc_threads_setting = n < 1 ? 1 : n;
    }
    return gc_threads_setting;
}

#if TINYPY_GC_PARALLEL
/* Work handed between markers: objects to trace (seeds, in a minor
 * collection, are counted apart), or a range of a container's references. */
#define GC_PACKET_ITEMS 128
enum { GC_PACKET_OBJECTS, GC_PACKET_SEEDS, GC_PACKET_RANGE };

typedef struct GcPacket {
    struct GcPacket* next;
    int kind;
    int count;
    PkGcRange range;
    PyObject* items[GC_PACKET_ITEMS];
} GcPacket;

/* The GC worker threads, shared by every VM of the process: a collection
 * that finds them busy (another VM collecting) traces alone. */
static struct {
    int workers;
    GcWorker* worker;
    c11_mutex_t mutex;
    c11_cond_t job_cond;      /* workers: a parallel pass started */
    c11_cond_t work_cond;     /* markers: packets were offered, or the pass is over */
    c11_cond_t finished_cond; /* collecting thread: every worker left the pass */
    unsigned job;
    VM* vm;
    PkGcMarker setup; /* mark state, epoch and flags of the pass */
    GcPacket* pool;   /* offered packets */
    GcPacket* free_packets;
    int idle; /* markers out of work */
    /* Taking part in the pass: the collecting thread and the workers that
     * woke up before it was over. Nobody waits for a worker still asleep. */
    int markers;
    bool done;   /* every marker was out of work with nothing offered */
    int waiting; /* idle, read without the lock by markers deciding to share */
    int finished; /* workers that took part and left */
    int busy;     /* a collection is using the workers */
    int64_t first_join_ns; /* TINYPY_GC_TRACE */
} gc_par;
/* 0: not started, 1: running, 2: starting, -1: unavailable. */
static int gc_par_state;

static void gc_parallel_loop(PkGcMarker* marker);

static c11_thrd_retval_t gc_worker_main(void* arg) {
    GcWorker* self = arg;
    PkGcMarker* marker = &self->marker;
    unsigned seen = 0;
    c11_mutex__lock(&gc_par.mutex);
    for(;;) {
        while(gc_par.job == seen) c11_cond__wait(&gc_par.job_cond, &gc_par.mutex);
        seen = gc_par.job;
        if(gc_par.done) continue; /* woke up too late: that pass is over */
        gc_par.markers++;
        if(gc_par.first_join_ns == 0) gc_par.first_join_ns = time_ns();
        self->joined = seen;
        VM* vm = gc_par.vm;
        marker->mark_state = gc_par.setup.mark_state;
        marker->line_epoch = gc_par.setup.line_epoch;
        marker->special = gc_par.setup.special;
        c11_mutex__unlock(&gc_par.mutex);
        tinypy_current_vm = vm; /* type tables, heap */
        marker->marked = 0;
        marker->marked_bytes = 0;
        marker->external_bytes = 0;
        marker->work = 0;
        marker->evacuated = 0;
        marker->evacuated_bytes = 0;
        marker->young_copied = 0;
        marker->seeds = 0;
        gc_parallel_loop(marker);
        tinypy_current_vm = NULL;
        c11_mutex__lock(&gc_par.mutex);
        /* The pass is over (done): no other worker joins it any more. */
        if(++gc_par.finished == gc_par.markers - 1) c11_cond__signal(&gc_par.finished_cond);
    }
    return 0;
}

/* Start the worker threads (once per process); false when there are none. */
static bool gc_par_start(void) {
    int state = __atomic_load_n(&gc_par_state, __ATOMIC_ACQUIRE);
    if(state == 1) return true;
    if(state != 0 || !__atomic_compare_exchange_n(&gc_par_state, &state, 2, false, __ATOMIC_ACQ_REL,
                                                  __ATOMIC_ACQUIRE))
        return false;
    const int workers = gc_thread_count() - 1;
    c11_mutex__ctor(&gc_par.mutex);
    c11_cond__ctor(&gc_par.job_cond);
    c11_cond__ctor(&gc_par.work_cond);
    c11_cond__ctor(&gc_par.finished_cond);
    gc_par.worker = py_malloc(sizeof(GcWorker) * (size_t)(workers > 0 ? workers : 1));
    if(gc_par.worker == NULL) c11__abort("out of memory");
    memset(gc_par.worker, 0, sizeof(GcWorker) * (size_t)(workers > 0 ? workers : 1));
    int started = 0;
    for(int i = 0; i < workers; i++) {
        GcWorker* worker = &gc_par.worker[i];
        c11_vector__ctor(&worker->marker.stack, sizeof(PyObject*));
        c11_vector__ctor(&worker->marker.rescan, sizeof(PyObject*));
        c11_vector__ctor(&worker->marker.untracked, sizeof(PyObject*));
        worker->marker.worker = worker;
        worker->marker.parallel = true;
        /* Started before gc_par.workers counts it: it waits for the first job. */
        if(!c11_thrd__create(&worker->thread, gc_worker_main, worker)) break;
        started++;
    }
    gc_par.workers = started;
    __atomic_store_n(&gc_par_state, started > 0 ? 1 : -1, __ATOMIC_RELEASE);
    return started > 0;
}

static GcPacket* gc_packet_new_locked(void) {
    GcPacket* packet = gc_par.free_packets;
    if(packet != NULL) {
        gc_par.free_packets = packet->next;
        return packet;
    }
    packet = py_malloc(sizeof(GcPacket));
    if(packet == NULL) c11__abort("out of memory");
    return packet;
}

static void gc_offer_locked(GcPacket* packet) {
    packet->next = gc_par.pool;
    gc_par.pool = packet;
    if(gc_par.idle > 0) c11_cond__signal(&gc_par.work_cond);
}

static void gc_packet_free(GcPacket* packet) {
    c11_mutex__lock(&gc_par.mutex);
    packet->next = gc_par.free_packets;
    gc_par.free_packets = packet;
    c11_mutex__unlock(&gc_par.mutex);
}

/* Next offered packet; NULL once every marker is out of work. */
static GcPacket* gc_take(void) {
    GcPacket* packet = NULL;
    c11_mutex__lock(&gc_par.mutex);
    for(;;) {
        packet = gc_par.pool;
        if(packet != NULL) {
            gc_par.pool = packet->next;
            break;
        }
        if(gc_par.done) break;
        /* Eager mode (testing) waits for every worker, so they really interleave. */
        const bool all_joined = !tinypy__gc_parallel_eager || gc_par.markers == gc_par.workers + 1;
        if(++gc_par.idle == gc_par.markers && all_joined) {
            gc_par.done = true;
            c11_cond__broadcast(&gc_par.work_cond);
            break;
        }
        __atomic_store_n(&gc_par.waiting, gc_par.idle, __ATOMIC_RELAXED);
        c11_cond__wait(&gc_par.work_cond, &gc_par.mutex);
        gc_par.idle--;
        __atomic_store_n(&gc_par.waiting, gc_par.idle, __ATOMIC_RELAXED);
    }
    c11_mutex__unlock(&gc_par.mutex);
    return packet;
}

void tinypy__gc_share(PkGcMarker* marker) {
    if(__atomic_load_n(&gc_par.waiting, __ATOMIC_RELAXED) == 0) return;
    c11_vector* stack = &marker->stack;
    const int length = stack->length;
    if(length < 2) return;
    int count = length / 2;
    if(count > GC_PACKET_ITEMS) count = GC_PACKET_ITEMS;
    /* From the top; seeds (at the bottom) only when nothing else is left. */
    int kind = GC_PACKET_OBJECTS;
    const int floor = marker->seeds;
    if(length - count < floor) {
        if(length > floor) {
            count = length - floor;
        } else {
            kind = GC_PACKET_SEEDS;
            marker->seeds = length - count;
        }
    }
    c11_mutex__lock(&gc_par.mutex);
    GcPacket* packet = gc_packet_new_locked();
    packet->kind = kind;
    packet->count = count;
    memcpy(packet->items, (PyObject**)stack->data + (length - count), (size_t)count * sizeof(PyObject*));
    stack->length = length - count;
    gc_offer_locked(packet);
    c11_mutex__unlock(&gc_par.mutex);
}

void tinypy__gc_publish_range(PkGcMarker* marker, PyObject* owner, int kind, int start, int end) {
    (void)marker;
    c11_mutex__lock(&gc_par.mutex);
    GcPacket* packet = gc_packet_new_locked();
    packet->kind = GC_PACKET_RANGE;
    packet->count = 0;
    packet->range.owner = owner;
    packet->range.kind = kind;
    packet->range.start = start;
    packet->range.end = end;
    gc_offer_locked(packet);
    c11_mutex__unlock(&gc_par.mutex);
}

static void gc_parallel_loop(PkGcMarker* marker) {
    for(;;) {
        tinypy__gc_drain(marker);
        GcPacket* packet = gc_take();
        if(packet == NULL) return;
        if(packet->kind == GC_PACKET_RANGE) {
            PkGcRange range = packet->range;
            gc_packet_free(packet);
            /* Halve it, offering the upper halves, down to a chunk. */
            while(range.end - range.start > 2 * TINYPY_GC_RANGE_CHUNK) {
                const int mid = range.start + (range.end - range.start) / 2;
                tinypy__gc_publish_range(marker, range.owner, range.kind, mid, range.end);
                range.end = mid;
            }
            tinypy__gc_scan_range(marker, &range);
        } else {
            c11_vector__reserve(&marker->stack, packet->count);
            memcpy(marker->stack.data, packet->items, (size_t)packet->count * sizeof(PyObject*));
            marker->stack.length = packet->count;
            marker->seeds = packet->kind == GC_PACKET_SEEDS ? packet->count : 0;
            gc_packet_free(packet);
        }
    }
}

bool tinypy__gc_parallel_ready(const PkGcMarker* marker) {
    if(marker->parallel || (marker->special & ~TINYPY_GC_SPECIAL_EVACUATE) != 0) return false;
    if(gc_thread_count() < 2) return false;
    const VM* vm = tinypy_current_vm;
    if(marker != &vm->heap.marker || !vm->heap.gc_collecting) return false;
    return __atomic_load_n(&gc_par_state, __ATOMIC_RELAXED) >= 0 &&
           __atomic_load_n(&gc_par.busy, __ATOMIC_RELAXED) == 0;
}

static void gc_append(c11_vector* to, c11_vector* from) {
    if(from->length == 0) return;
    c11_vector__reserve(to, to->length + from->length);
    memcpy((PyObject**)to->data + to->length, from->data, (size_t)from->length * sizeof(PyObject*));
    to->length += from->length;
    from->length = 0;
}

void tinypy__gc_go_parallel(PkGcMarker* marker) {
    VM* vm = tinypy_current_vm;
    ManagedHeap* heap = &vm->heap;
    if(!gc_par_start()) return; /* no workers: the caller traces on alone */
    int free_workers = 0;
    if(!__atomic_compare_exchange_n(&gc_par.busy, &free_workers, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return;
    marker->parallel = true;
    if(marker->special & TINYPY_GC_SPECIAL_EVACUATE) marker->special |= TINYPY_GC_SPECIAL_PARALLEL;
    heap->immix.shared = true;
    c11_mutex__lock(&gc_par.mutex);
    gc_par.setup.mark_state = marker->mark_state;
    gc_par.setup.line_epoch = marker->line_epoch;
    gc_par.setup.special = marker->special;
    gc_par.vm = vm;
    gc_par.idle = 0;
    gc_par.markers = 1;
    gc_par.done = false;
    gc_par.finished = 0;
    gc_par.waiting = 0;
    gc_par.first_join_ns = 0;
    const int64_t t0 = gc_trace_enabled ? time_ns() : 0;
    const unsigned job = ++gc_par.job;
    c11_cond__broadcast(&gc_par.job_cond);
    c11_mutex__unlock(&gc_par.mutex);

    gc_parallel_loop(marker);
    const int64_t t1 = gc_trace_enabled ? time_ns() : 0;

    c11_mutex__lock(&gc_par.mutex);
    while(gc_par.finished < gc_par.markers - 1) c11_cond__wait(&gc_par.finished_cond, &gc_par.mutex);
    c11_mutex__unlock(&gc_par.mutex);
    if(gc_trace_enabled) {
        fprintf(stderr, "[TinyPy GC]   work:");
        for(int i = 0; i < gc_par.workers; i++)
            if(gc_par.worker[i].joined == job) fprintf(stderr, " %zu", gc_par.worker[i].marker.work);
        fprintf(stderr, " (main %zu so far)\n", marker->work);
        fprintf(stderr, "[TinyPy GC]   parallel pass: %d markers, first join %.1f us, traced %.1f us, workers left %.1f us\n",
                gc_par.markers, gc_par.first_join_ns ? (gc_par.first_join_ns - t0) / 1e3 : -1.0, (t1 - t0) / 1e3,
                (time_ns() - t1) / 1e3);
    }
    for(int i = 0; i < gc_par.workers; i++) {
        GcWorker* worker = &gc_par.worker[i];
        if(worker->joined != job) continue;
        PkGcMarker* w = &worker->marker;
        marker->marked += w->marked;
        marker->marked_bytes += w->marked_bytes;
        marker->external_bytes += w->external_bytes;
        marker->work += w->work;
        marker->evacuated += w->evacuated;
        marker->evacuated_bytes += w->evacuated_bytes;
        marker->young_copied += w->young_copied;
        gc_append(&marker->rescan, &w->rescan);
        gc_append(&marker->untracked, &w->untracked);
        /* Their blocks are in the used list: the sweep takes them from here. */
        memset(&worker->evac, 0, sizeof(worker->evac));
        memset(&worker->evac_medium, 0, sizeof(worker->evac_medium));
    }
    marker->special &= (uint8_t)~TINYPY_GC_SPECIAL_PARALLEL;
    marker->parallel = false;
    heap->immix.shared = false;
    heap->total_parallel_marks++;
    __atomic_store_n(&gc_par.busy, 0, __ATOMIC_RELEASE);
}

static int gc_parallel_workers(void) {
    return __atomic_load_n(&gc_par_state, __ATOMIC_ACQUIRE) == 1 ? gc_par.workers : 0;
}
#else
void tinypy__gc_share(PkGcMarker* marker) { (void)marker; }

void tinypy__gc_publish_range(PkGcMarker* marker, PyObject* owner, int kind, int start, int end) {
    PkGcRange range = {owner, kind, start, end};
    tinypy__gc_scan_range(marker, &range);
}

bool tinypy__gc_parallel_ready(const PkGcMarker* marker) {
    (void)marker;
    return false;
}

void tinypy__gc_go_parallel(PkGcMarker* marker) { (void)marker; }

static int gc_parallel_workers(void) { return 0; }
#endif

/* ------------------------------------------------------------------------- */
/* Conservative native roots                                                  */

/*
 * C frames (the interpreter, builtins, native JIT frames) may hold raw
 * addresses of objects or into them across a collection. They are not roots:
 * everything live is also reachable precisely. But such objects must not
 * move, so every stack word and callee-saved register that points into a
 * candidate block pins its line. False when the stack is unknown.
 */
static TINYPY_REGVM_NOINLINE bool gc_pin_native_roots(ManagedHeap* self) {
    void* top;
    if(!c11_thread_stack_top(&top)) return false;
    jmp_buf registers; /* setjmp spills the callee-saved registers here */
    setjmp(registers);
    ImmixSpace__pin_words(&self->immix, &registers, top);
    return true;
}

static int gc_verify_enabled = -1;
static int gc_stress_threshold = 0;

static void gc_debug_read_env(void) {
    if(gc_verify_enabled >= 0) return;
    const char* verify = getenv("TINYPY_GC_VERIFY");
    gc_verify_enabled = verify != NULL && verify[0] != '\0' && verify[0] != '0';
    const char* trace = getenv("TINYPY_GC_TRACE");
    gc_trace_enabled = trace != NULL && trace[0] != '\0' && trace[0] != '0';
    const char* evacuate = getenv("TINYPY_GC_EVACUATE");
    gc_evacuate_mode = 1;
    if(evacuate != NULL && evacuate[0] == '0') gc_evacuate_mode = 0;
    if(evacuate != NULL && strcmp(evacuate, "all") == 0) gc_evacuate_mode = 2;
    const char* young = getenv("TINYPY_GC_YOUNG_COPY");
    gc_young_copy_mode = 1;
    if(young != NULL && young[0] == '0') gc_young_copy_mode = 0;
    if(young != NULL && strcmp(young, "all") == 0) gc_young_copy_mode = 2;
    const char* stress = getenv("TINYPY_GC_STRESS");
    gc_stress_threshold = stress != NULL ? atoi(stress) : 0;
    if(gc_stress_threshold < 0) gc_stress_threshold = 0;
    const char* parallel = getenv("TINYPY_GC_PARALLEL");
    tinypy__gc_parallel_eager = parallel != NULL && strcmp(parallel, "eager") == 0;
    const char* limit = getenv("TINYPY_GC_MAJOR_GROWTH_LIMIT");
    if(limit != NULL && limit[0] != '\0') gc_major_growth_limit = (size_t)strtoull(limit, NULL, 10) << 20;
    const char* stack = getenv("TINYPY_GC_STACK");
    tinypy__gc_stack_poison = stack != NULL && strcmp(stack, "poison") == 0;
}

/* ------------------------------------------------------------------------- */
/* Collections                                                                */

/*
 * Bytes allocated before the next (minor) collection. Tracing survivors pays
 * for itself (each object is promoted once); what is paid again by every minor
 * is the roots and the rescanned old objects, so pace by those.
 */
static size_t next_threshold(const ManagedHeap* self) {
    if(gc_stress_threshold > 0) return (size_t)gc_stress_threshold * 64u;
    size_t next = (size_t)TINYPY_GC_YOUNG_BYTES * self->young_growth;
    const size_t paced = (size_t)self->marker.rescan.length * 4096u;
    if(next < paced) next = paced;
    if(next > (size_t)TINYPY_GC_MAX_PACED_THRESHOLD) next = (size_t)TINYPY_GC_MAX_PACED_THRESHOLD;
    return next;
}

/*
 * How much to allocate before the next minor, from what this one found. A
 * program that builds a structure for a while and then drops it (a tree per
 * iteration) has minors that find nearly everything alive: they free nothing
 * and promote objects that die right after, as old garbage only a major
 * reclaims. Collecting later lets those objects die young. That is the case
 * when minors find most of the young alive and the last major found most of
 * the old dead; only then does the budget double, and it stays within the
 * size of the old generation. When the old generation is live data (a table
 * growing for good) a larger budget would only mark the same objects later,
 * out of the cache: primes lost 5% with it.
 */
#ifndef TINYPY_GC_YOUNG_GROWTH_MAX
#define TINYPY_GC_YOUNG_GROWTH_MAX 16u
#endif

static void young_pace(ManagedHeap* self, size_t survived, size_t allocated) {
    const size_t survival = survived * 1024u / allocated;
    if(survival > 512u && self->promotes_garbage) {
        const size_t old = self->live_bytes_at_last_major + self->promoted_bytes_since_major + survived;
        if(self->young_growth < TINYPY_GC_YOUNG_GROWTH_MAX &&
           (size_t)TINYPY_GC_YOUNG_BYTES * self->young_growth * 2u <= old)
            self->young_growth *= 2u;
    } else if(survival < 128u && self->young_growth > 1u) {
        self->young_growth /= 2u;
    }
}

int ManagedHeap__threshold_allocations(const ManagedHeap* self) {
    /* Every object takes at least 16 bytes. */
    const size_t n = (self->gc_threshold + 15u) / 16u;
    return n > (size_t)INT_MAX ? INT_MAX : (int)n;
}

/*
 * Young copying (Sticky Immix): a collection may move the young survivors out
 * of the blocks allocated since the last one, so those blocks come back whole
 * and the survivors end up dense, in tracing order. It pays while few survive;
 * when most of what was allocated survives, copying it only costs.
 */
#ifndef TINYPY_GC_YOUNG_COPY_SURVIVAL
#define TINYPY_GC_YOUNG_COPY_SURVIVAL 256 /* per 1024 bytes allocated */
#endif

static bool young_copy_wanted(const ManagedHeap* self) {
    if(gc_young_copy_mode == 2) return true;
    return gc_young_copy_mode == 1 && self->last_young_survival < TINYPY_GC_YOUNG_COPY_SURVIVAL;
}

/* Minor seeds: old objects that may point to young ones. An untracked one is
 * not traced, but evacuation must redirect its references. */
static void seed_old_object(PkGcMarker* marker, PyObject* obj, bool evacuating) {
    if(!PyObject__gc_has_children(obj)) return;
    if(!(obj->gc_marked & TINYPY_GC_UNTRACKED)) c11_vector__push(PyObject*, &marker->stack, obj);
    else if(evacuating) c11_vector__push(PyObject*, &marker->untracked, obj);
}

static int ManagedHeap__run_collection(ManagedHeap* self, bool major, bool automatic) {
    /* Finalizers/debug callbacks must not re-enter a half-finished sweep. */
    if(self->gc_collecting) return 0;
    self->gc_collecting = true;
    gc_stats_read_env();
    gc_debug_read_env();
    if(gc_stats_enabled) {
        const size_t committed = ManagedHeap__committed_bytes(self);
        if(committed > gc_stats_peak_committed) gc_stats_peak_committed = committed;
    }
    /* Native code could not grow the remembered set: trace everything. */
    if(self->rs_overflow) major = true;
    const int64_t stats_t0 = gc_stats_enabled ? time_ns() : 0;
    const size_t before = self->gc_threshold;
    const size_t allocated = self->objects_since_gc;
    const size_t immix_allocated = self->immix_bytes_since_gc;
    /* Large objects and external buffers (container growth). */
    const size_t other_allocated = self->gc_counter > immix_allocated ? self->gc_counter - immix_allocated : 0;
    self->gc_counter = 0;
    self->objects_since_gc = 0;
    self->immix_bytes_since_gc = 0;

    ManagedHeapSwpetInfo* out_info = NULL;
    if(!py_isnone(&self->debug_callback)) {
        out_info = ManagedHeapSwpetInfo__new();
        ManagedHeap__fire_debug_callback_start(self);
    }

    const size_t commit0 = gc_trace_enabled ? c11_process_commit_bytes() : 0;
    PkGcMarker* marker = &self->marker;
    marker->marked = 0;
    marker->marked_bytes = 0;
    marker->external_bytes = 0;
    marker->seeds = 0;
    marker->scanning = NULL;
    /* Stress modes: the lines evacuation frees are overwritten. */
    self->immix.poison = gc_evacuate_mode == 2 || gc_young_copy_mode == 2;
    /* A major collection rebuilds the line tables: copies go to free blocks. */
    self->immix.evac_into_holes = !major;
    if(major) {
        /* New mark state and line epoch: everything is unmarked again; the
         * remembered set and the rescan list are rebuilt by marking. */
        marker->mark_state = marker->mark_state == 3 ? 1 : (uint8_t)(marker->mark_state + 1);
        marker->line_epoch = ImmixSpace__begin_collection(&self->immix);
        marker->rescan.length = 0;
        self->rs_cursor = self->rs_data;
        self->rs_overflow = 0;
    }
    /*
     * Evacuation candidates: in a major collection the sparse recyclable
     * blocks (every object), in any collection the blocks allocated since the
     * last one (their young objects). Without the native stack bounds nothing
     * may move.
     */
    bool evacuating = false;
    int candidates = 0;
    const uint64_t evacuated_before = self->total_evacuated_objects;
    void* stack_top;
    if(gc_evacuate_mode != 0 && c11_thread_stack_top(&stack_top)) {
        if(major) candidates = ImmixSpace__select_evacuation(&self->immix, gc_evacuate_mode == 2);
        if(young_copy_wanted(self)) candidates += ImmixSpace__select_young(&self->immix);
        if(candidates > 0) {
            gc_pin_native_roots(self);
            marker->special |= TINYPY_GC_SPECIAL_EVACUATE;
            evacuating = true;
        }
    }
    if(!major) {
        /* Sticky marks: old objects stay marked, so tracing stops at them.
         * Start from the old objects that may point to young ones. */
        for(PyObject** p = self->rs_data; p < self->rs_cursor; p++) {
            PyObject* obj = *p;
            obj->gc_marked |= TINYPY_GC_UNLOGGED; /* traced now: log it again on its next store */
            seed_old_object(marker, obj, evacuating);
        }
        self->rs_cursor = self->rs_data;
        const int rescans = marker->rescan.length;
        for(int i = 0; i < rescans; i++)
            seed_old_object(marker, c11__getitem(PyObject*, &marker->rescan, i), evacuating);
        marker->seeds = marker->stack.length;
    }
    int* census_now = NULL;
    if(self->census_alloc != NULL) {
        census_resize(self, tinypy_current_vm->types.length);
        census_now = py_malloc((size_t)self->census_length * sizeof(int));
        if(census_now == NULL) c11__abort("out of memory");
        memset(census_now, 0, (size_t)self->census_length * sizeof(int));
        marker->special |= TINYPY_GC_SPECIAL_COUNT;
        marker->census = census_now;
    }
    /* A pass as big as the last one of its kind is worth all the markers at once. */
    /* A minor's work is spread thin (roots, the remembered set, short chains
     * of young objects): the workers cost it more than they give until it is
     * several times what starts a major in parallel (primes: 8 minors of 320k
     * values took 24.6 ms with them, 11.1 ms without). */
    marker->parallel_hint = major ? self->last_major_work >= TINYPY_GC_PARALLEL_HINT_WORK
                                  : self->last_minor_work >= TINYPY_GC_PARALLEL_HINT_WORK * 8u;
    ManagedHeap__mark(self);
    c11_vector pending_python;
    c11_vector__ctor(&pending_python, sizeof(PyObject*));
    const int python_count = self->python_finalizers.length;
    for(int i = 0; i < python_count; i++) {
        PythonFinalizer* entry = c11__at(PythonFinalizer, &self->python_finalizers, i);
        if(!entry->finalized && !PyObject__gc_is_marked(entry->object, marker->mark_state) &&
           python_finalizer_due(entry->object)) {
            entry->finalized = true;
            c11_vector__push(PyObject*, &pending_python, entry->object);
        }
    }
    /* Preserve all candidates and their referents before sweeping anything.
     * Python runs after the sweep, when allocations and resurrection are safe.
     * Finalized objects are reclaimed by a later collection if still dead. */
    if(pending_python.length) {
        c11_vector* p_stack = &marker->stack;
        c11__foreach(PyObject*, &pending_python, object) {
            py_TValue value = {.type = (*object)->type, .is_ptr = true, ._obj = *object};
            tinypy__mark_value(&value);
        }
        ManagedHeap__mark(self);
    }
    int kept_python = 0;
    for(int i = 0; i < self->python_finalizers.length; i++) {
        PythonFinalizer entry = c11__getitem(PythonFinalizer, &self->python_finalizers, i);
        if(PyObject__gc_is_marked(entry.object, marker->mark_state))
            c11__getitem(PythonFinalizer, &self->python_finalizers, kept_python++) = entry;
    }
    self->python_finalizers.length = kept_python;
    marker->parallel_hint = false;
    const size_t commit1 = gc_trace_enabled ? c11_process_commit_bytes() : 0;
    if(evacuating && marker->untracked.length > 0) {
        /* Redirect the references held by untracked objects to moved copies. */
        marker->special = TINYPY_GC_SPECIAL_FIXUP;
        for(int i = 0; i < marker->untracked.length; i++)
            c11_vector__push(PyObject*, &marker->stack, c11__getitem(PyObject*, &marker->untracked, i));
        const size_t work = self->last_mark_work;
        ManagedHeap__mark(self);
        self->last_mark_work = work;
    }
    self->total_evacuated_objects += marker->evacuated;
    self->total_evacuated_bytes += marker->evacuated_bytes;
    self->total_young_copied += marker->young_copied;
    marker->evacuated = marker->evacuated_bytes = marker->young_copied = 0;
    marker->untracked.length = 0;
    marker->special = 0;
    marker->census = NULL;
    if(major) self->last_major_work = self->last_mark_work;
    else self->last_minor_work = self->last_mark_work;
    /* TINYPY_GC_VERIFY=1: every reachable object must have been marked. */
    if(gc_verify_enabled && (!major || evacuating)) gc_special_traversal(self, TINYPY_GC_SPECIAL_VERIFY, NULL);
    if(out_info) out_info->mark_end_ns = time_ns();
    const int64_t stats_t1 = gc_stats_enabled ? time_ns() : 0;

    /* With a census, deaths per type come from it (below), not from finalization. */
    int* small_types = out_info && census_now == NULL ? out_info->small_types : NULL;
    int* large_types = out_info ? out_info->large_types : NULL;
    if(major) sweep_finalizers(self, &self->old_finalizers, &self->old_finalizers, small_types);
    sweep_finalizers(self, &self->young_finalizers, &self->old_finalizers, small_types);
    const int large_freed = sweep_large_objects(self, large_types);
    if(automatic && !major && immix_allocated >= (size_t)TINYPY_GC_YOUNG_BYTES / 8) young_pace(self, marker->marked_bytes, immix_allocated);
    if(automatic || gc_stress_threshold > 0) self->gc_threshold = next_threshold(self);
    /* Keep the free blocks the next cycle should need: its share of Immix
     * allocation (the rest goes to large objects and external buffers) of the
     * bytes allowed before the next collection. */
    const double total = (double)immix_allocated + (double)other_allocated;
    const double next_immix = total > 0 ? (double)self->gc_threshold * (double)immix_allocated / total : 0.0;
    const double expected = next_immix / (double)TINYPY_IMMIX_BLOCK_SIZE;
    const int keep_blocks = expected > (double)INT_MAX ? INT_MAX : (int)expected + 1;
    if(major) ImmixSpace__sweep(&self->immix, keep_blocks);
    else ImmixSpace__sweep_minor(&self->immix);

    /* Every allocation is counted, so the dead are what was not marked. A
     * minor collection only marks (and can only free) young objects. */
    const size_t marked = marker->marked;
    size_t dead;
    if(major) {
        const size_t population = self->live_objects + allocated;
        dead = population > marked ? population - marked : 0;
        self->live_objects = marked;
        const size_t live_bytes = marker->marked_bytes + self->large_total_size + marker->external_bytes;
        /* Old garbage this major found: what was old before it minus what lives. */
        const size_t old_bytes = self->live_bytes_at_last_major + self->promoted_bytes_since_major;
        const size_t old_dead = old_bytes > live_bytes ? old_bytes - live_bytes : 0;
        if(automatic) {
            if(old_dead * 4 < old_bytes) {
                if(self->major_growth < 4) self->major_growth *= 2; /* growing with live data */
                self->promotes_garbage = false;
                self->young_growth = 1;
            } else if(old_dead * 2 > old_bytes) {
                self->major_growth = 1;
                self->promotes_garbage = true;
            }
        }
        self->live_bytes_at_last_major = live_bytes;
        self->promoted_bytes_since_major = 0;
    } else {
        dead = allocated > marked ? allocated - marked : 0;
        self->live_objects += marked;
        const size_t large_promoted = self->large_total_size > self->large_bytes_at_last_gc
                                          ? self->large_total_size - self->large_bytes_at_last_gc
                                          : 0;
        /* Promoted containers' buffers too: old garbage holding them waits for a major. */
        self->promoted_bytes_since_major += marker->marked_bytes + large_promoted + marker->external_bytes;
        /* A cycle that allocated little in Immix (large objects mostly) says
         * nothing about young survival: keep the previous estimate. */
        if(immix_allocated >= (size_t)TINYPY_GC_YOUNG_BYTES / 8) {
            const size_t survival = marker->marked_bytes * 1024u / immix_allocated;
            self->last_young_survival = survival > 1024u ? 1024u : (unsigned)survival;
        }
    }
    self->large_bytes_at_last_gc = self->large_total_size;
    const int freed = dead > (size_t)INT_MAX ? INT_MAX : (int)dead;
    if(out_info) {
        out_info->swpet_end_ns = time_ns();
        out_info->small_freed = freed - large_freed;
        out_info->large_freed = large_freed;
    }
    if(census_now != NULL) {
        const int types = out_info ? out_info->types_length : 0;
        for(int t = 0; t < self->census_length; t++) {
            int died;
            if(major) {
                died = self->census_live[t] + self->census_alloc[t] - census_now[t];
                self->census_live[t] = census_now[t];
            } else {
                died = self->census_alloc[t] - census_now[t];
                self->census_live[t] += census_now[t];
            }
            if(t < types) out_info->small_types[t] = died - out_info->large_types[t];
            self->census_alloc[t] = 0;
        }
        py_free(census_now);
    }
    if(gc_trace_enabled) {
        fprintf(stderr, "[TinyPy GC] %s: allocated %zu (%zu KB), marked %zu (%zu KB), freed %d, candidates %d, evacuated %llu, blocks %d (free %d, recyclable %d, decommitted %d), committed %zu KB\n",
                major ? "major" : "minor", allocated, (immix_allocated + other_allocated) / 1024, marked,
                marker->marked_bytes / 1024, freed, candidates,
                (unsigned long long)(self->total_evacuated_objects - evacuated_before), self->immix.block_count,
                self->immix.free_count, self->immix.recyclable_count, self->immix.decommitted_count,
                ManagedHeap__committed_bytes(self) / 1024);
        fprintf(stderr, "[TinyPy GC]   process commit: %zu KB before, %zu KB after marking, %zu KB after sweeping; "
                "remembered capacity %zu, mark stack capacity %d, finalizers %d+%d (cap %d)\n",
                commit0 / 1024, commit1 / 1024, c11_process_commit_bytes() / 1024,
                (size_t)(self->rs_limit - self->rs_data), marker->stack.capacity, self->young_finalizers.length,
                self->old_finalizers.length, self->old_finalizers.capacity);
    }
    if(gc_stats_enabled) {
        gc_stats_ns[major][0] += stats_t1 - stats_t0;
        gc_stats_ns[major][1] += time_ns() - stats_t1;
        gc_stats_count[major]++;
        gc_stats_work[major] += self->last_mark_work;
    }

    if(major) self->total_major_collections++;
    else self->total_minor_collections++;
    self->total_objects_freed += (uint64_t)freed;

    if(automatic) {
        self->freed_ma[0] = self->freed_ma[1];
        self->freed_ma[1] = self->freed_ma[2];
        self->freed_ma[2] = freed;
    }

    if(out_info) {
        const int avg = (int)(((int64_t)self->freed_ma[0] + self->freed_ma[1] +
                               self->freed_ma[2]) / 3);
        /* Thresholds in bytes; the ratio is of this cycle's allocations. */
        out_info->auto_thres.before = before > (size_t)INT_MAX ? INT_MAX : (int)before;
        out_info->auto_thres.after = self->gc_threshold > (size_t)INT_MAX ? INT_MAX : (int)self->gc_threshold;
        out_info->auto_thres.lower = TINYPY_GC_YOUNG_BYTES;
        out_info->auto_thres.upper = TINYPY_GC_MAX_PACED_THRESHOLD;
        out_info->auto_thres.avg_freed = avg;
        out_info->auto_thres.free_ratio = allocated > 0 ? (float)freed / (float)allocated : 0.0f;
        ManagedHeap__fire_debug_callback_stop(self, out_info);
        ManagedHeapSwpetInfo__delete(out_info);
    }
#if TINYPY_USE_MIMALLOC && defined(__linux__)
    /* Huge pages for the allocator's arena once the heap is big (build/large_blocks.c). */
    tinypy_mimalloc_heap_size(self->live_bytes_at_last_major + self->promoted_bytes_since_major);
#endif
    call_python_finalizers(&pending_python);
    c11_vector__dtor(&pending_python);
    self->gc_collecting = false;
    return freed;
}

int ManagedHeap__collect_hint(ManagedHeap* self) {
    if(!self->gc_enabled || self->gc_counter < self->gc_threshold) return 0;
    gc_debug_read_env();
    /*
     * A major collection once the bytes promoted since the last one reach
     * what it left alive (old garbage is only reclaimed by majors), so
     * full tracing stays proportional to heap growth.
     */
    size_t budget = self->live_bytes_at_last_major * self->major_growth;
    /* A big array is one object but much tracing work (its items live outside
     * the heap): pace by the values traced too. */
    const size_t traced = self->last_major_work * sizeof(py_TValue) * self->major_growth;
    if(budget < traced) budget = traced;
    const size_t limit = self->live_bytes_at_last_major > gc_major_growth_limit
                             ? self->live_bytes_at_last_major
                             : gc_major_growth_limit;
    if(budget > limit) budget = limit;
    if(budget < (size_t)TINYPY_GC_YOUNG_BYTES * 4) budget = (size_t)TINYPY_GC_YOUNG_BYTES * 4;
    const bool major = self->promoted_bytes_since_major >= budget || gc_evacuate_mode == 2;
    return ManagedHeap__run_collection(self, major, true);
}

int ManagedHeap__collect(ManagedHeap* self) {
    return ManagedHeap__run_collection(self, true, false);
}

int ManagedHeap__collect_minor(ManagedHeap* self) {
    return ManagedHeap__run_collection(self, false, false);
}

/*
 * Count the live objects per type without collecting or touching any header:
 * no sweep, no counter or pacing changes, so a pending collection still
 * happens where it would have.
 */
static void census_start(ManagedHeap* self) {
    census_resize(self, tinypy_current_vm->types.length);
    memset(self->census_live, 0, (size_t)self->census_length * sizeof(int));
    memset(self->census_alloc, 0, (size_t)self->census_length * sizeof(int));
    self->gc_collecting = true;
    gc_special_traversal(self, TINYPY_GC_SPECIAL_CENSUS, self->census_live);
    self->gc_collecting = false;
}

/* Types whose every reference store is barriered (audited); the others keep
 * TINYPY_GC_RESCAN. Must run before Python classes are created (they inherit). */
void ManagedHeap__init_barriered_types(void) {
    static const py_Type types[] = {
        tp_object, tp_int, tp_float, tp_bool, tp_str, tp_str_iterator, tp_list, tp_tuple,
        tp_list_iterator, tp_tuple_iterator, tp_slice, tp_range, tp_range_iterator, tp_function,
        tp_nativefunc, tp_boundmethod, tp_super, tp_bytes, tp_bytes_iterator, tp_namedict, tp_code,
        tp_dict, tp_dict_iterator, tp_property, tp_star_wrapper, tp_staticmethod, tp_classmethod,
        tp_NoneType, tp_NotImplementedType, tp_ellipsis,
    };
    c11_vector* all = &tinypy_current_vm->types;
    for(size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        if(types[i] < all->length) c11__at(TypePointer, all, types[i])->gc_barriered = true;
    }
    /* Objects evacuation may move: every reference to them is a traced py_TValue,
     * or a raw pointer the marker recomputes (iterators). Strings and bytes
     * stay (C code keeps raw char pointers), as do functions, types, modules and
     * code objects (inline caches and native code embed their addresses). */
    static const py_Type movable[] = {
        tp_object, tp_list, tp_tuple, tp_dict, tp_slice, tp_range, tp_boundmethod, tp_star_wrapper,
        tp_list_iterator, tp_tuple_iterator, tp_dict_iterator, tp_range_iterator,
    };
    for(size_t i = 0; i < sizeof(movable) / sizeof(movable[0]); i++) {
        if(movable[i] < all->length) c11__at(TypePointer, all, movable[i])->gc_movable = true;
    }
    /* Types whose code registers an instance for finalization when it takes
     * its first block (PyList.c, PyDict.c; set and frozenset say so where
     * they are registered). */
    static const py_Type lazy[] = {tp_list, tp_dict};
    for(size_t i = 0; i < sizeof(lazy) / sizeof(lazy[0]); i++) {
        if(lazy[i] < all->length) c11__at(TypePointer, all, lazy[i])->lazy_dtor = true;
    }
}

static void register_finalizer(ManagedHeap* self, PyObject* obj) {
    obj->gc_marked |= TINYPY_GC_FINALIZE;
    c11_vector__push(PyObject*, &self->young_finalizers, obj);
}

void ManagedHeap__set_debug_callback(ManagedHeap* self, py_Ref callback) {
    if(py_isnone(callback)) {
        py_free(self->census_live);
        py_free(self->census_alloc);
        self->census_live = self->census_alloc = NULL;
        self->census_length = 0;
        self->debug_callback = *callback;
    } else {
        if(self->census_alloc == NULL && !self->gc_collecting) census_start(self);
        self->debug_callback = *callback;
    }
    /* Python code at GC safepoints keeps versioned loops in their generic copy. */
    if(tinypy_current_vm && &tinypy_current_vm->heap == self) RegVM__refresh_versioned(tinypy_current_vm, 0);
}

void ManagedHeap__register_finalizer(ManagedHeap* self, PyObject* obj) {
    if(obj->gc_marked & (TINYPY_GC_FINALIZE | TINYPY_GC_LARGE)) return;
    register_finalizer(self, obj);
}

void ManagedHeap__first_block(PyObject* owner, size_t bytes) {
    ManagedHeap* self = &tinypy_current_vm->heap;
    if(!self->gc_collecting) self->gc_counter += bytes;
    if(!(owner->gc_marked & (TINYPY_GC_FINALIZE | TINYPY_GC_LARGE))) register_finalizer(self, owner);
}

PyObject* ManagedHeap__gcnew(ManagedHeap* self, py_Type type, int slots, int udsize) {
    assert(slots >= 0 || slots == -1 || slots == TINYPY_OBJ_SHAPED_SLOTS);
    // Header + slots/shapes/dict + native userdata.
    size_t size;
    ShapeArena* arena = NULL;
    uint16_t inline_capacity = 0;
    if(slots == TINYPY_OBJ_SHAPED_SLOTS) {
        /* Sized for its type's attributes (shape.h); shaped objects have no userdata. */
        assert(udsize == 0);
        arena = tinypy_type_shape_arena(type);
        inline_capacity = ShapeArena__inline_capacity(arena);
        size = TINYPY_SHAPE_OBJECT_SIZE(inline_capacity);
    } else {
        size = sizeof(PyObject) + TINYPY_OBJ_SLOTS_SIZE(slots) + (size_t)udsize;
    }
    /* At least 16 bytes: an evacuated copy leaves its forwarding address after the header. */
    size_t rounded = (size + 7u) & ~(size_t)7u;
    if(rounded < 16u) rounded = 16u;
    PyObject* obj;
    size_t charged = rounded; /* bytes toward the next collection */
    if(rounded <= TINYPY_IMMIX_MAX_OBJECT) {
        obj = ImmixSpace__alloc(&self->immix, rounded);
        self->immix_bytes_since_gc += rounded;
        obj->size_8b = (uint8_t)(rounded >> 3);
        obj->gc_marked = 0;
    } else {
        obj = py_malloc(size);
        if(obj == NULL) c11__abort("out of memory");
        int quantized_size;
        obj->size_8b = encode_size_8b((int)size, &quantized_size);
        obj->gc_marked = TINYPY_GC_LARGE;
        self->large_total_size += quantized_size;
        c11_vector__push(PyObject*, &self->large_objects, obj);
    }
    self->gc_counter += charged;
    self->objects_since_gc++;
    obj->type = type;
    obj->slots = slots;

    // initialize slots or dict
    if(slots >= 0) {
        memset(obj->flex, 0, slots * sizeof(py_TValue));
    } else if(slots == -1) {
        float load_factor = (type == tp_type || type == tp_module) ? TINYPY_TYPE_ATTR_LOAD_FACTOR
                                                                   : TINYPY_INST_ATTR_LOAD_FACTOR;
        NameDict__ctor((void*)obj->flex, load_factor);
    } else {
        /* The object is its own storage: the root shape, no value yet. */
        ShapeStorage* storage = (ShapeStorage*)obj;
        storage->shape = ShapeArena__root(arena);
        memset(storage->values, 0, (size_t)inline_capacity * sizeof(py_TValue));
    }

    /*
     * The memory may hold bytes of a dead object. Initialize type userdata
     * before py_TypeInfo__common_init() fills it in, so lazy shape arenas are
     * always NULL for newly created type objects.
     */
    if(type == tp_type && udsize >= (int)sizeof(py_TypeInfo)) {
        memset(obj->flex + TINYPY_OBJ_SLOTS_SIZE(slots), 0, (size_t)udsize);
    }

    /* A type's own object may be created before its TypePointer exists (bootstrap). */
    const c11_vector* types = &tinypy_current_vm->types;
    const TypePointer* tp = type < types->length ? c11__at(TypePointer, types, type) : NULL;
    /* An instance of a pure Python class that is not shape-backed: compiled
     * code that took the type for a promise of a shape is stale from here
     * (py_TypeInfo::unshaped_instance). */
    if(slots != TINYPY_OBJ_SHAPED_SLOTS && tp != NULL && tp->python_layout && !tp->ti->unshaped_instance) {
        tp->ti->unshaped_instance = true;
        tinypy_current_vm->type_version++;
    }
    /* Namespace dicts are written everywhere without barriers: rescanned. */
    if(slots == TINYPY_OBJ_DICT_SLOTS || tp == NULL || !tp->gc_barriered) obj->gc_marked |= TINYPY_GC_RESCAN;
    /* Native resources: run PyObject__dtor when it dies. Large objects are
     * finalized by their own sweep. An instance of a type with lazy_dtor
     * registers itself when it comes to own something: half the dicts of a
     * program that has many never do, and each would take a place in the
     * finalizer tables and a look from every collection it lives through. */
    if(!(obj->gc_marked & TINYPY_GC_LARGE) &&
       (slots == TINYPY_OBJ_DICT_SLOTS || (tp != NULL && tp->dtor != NULL && !(tp->lazy_dtor && slots == 0))))
        register_finalizer(self, obj);

    if(tp != NULL && tp->has_del) register_python_finalizer(self, obj);
    if(self->census_alloc != NULL) census_count_alloc(self, type);
    return obj;
}
