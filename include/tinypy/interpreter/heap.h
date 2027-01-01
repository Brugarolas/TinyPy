#pragma once

#include "tinypy/objects/object.h"
#include "tinypy/interpreter/immix.h"
#include <time.h>

typedef struct PythonFinalizer {
    PyObject* object; /* weak, pinned; removed before its storage is reclaimed */
    bool finalized;
} PythonFinalizer;

/*
 * Mark-region heap (Immix, immix.h) plus a large object space.
 *
 * Objects up to TINYPY_IMMIX_MAX_OBJECT bytes live in Immix blocks; larger ones are
 * malloc'd individually (`large_objects`). Dead Immix objects are never
 * visited: reclaiming them only means their lines are free again. Objects that
 * own native resources (a type destructor, a NameDict, or a shape storage that
 * outgrew its inline block) are registered as finalizable, and the sweep runs
 * PyObject__dtor on the dead ones.
 *
 * Sticky Immix generations (object.h): a minor collection keeps the mark state,
 * so old objects are already marked and tracing stops at them; it starts from
 * the roots, the remembered set (old objects written since they were last
 * traced) and the old objects of types without write barriers (rescanned).
 * Old garbage waits for the next major collection, which advances the state.
 * There is no nursery space: young objects fill the free lines of the blocks.
 */
typedef struct ManagedHeap {
    ImmixSpace immix;
    c11_vector /* PyObject* */ large_objects;
    c11_vector /* PyObject* */ young_finalizers; /* registered since the last collection */
    c11_vector /* PyObject* */ old_finalizers;
    c11_vector /* PythonFinalizer */ python_finalizers;
    PkGcMarker marker;
    size_t large_total_size;
    size_t live_objects; /* marked by the last major collection plus promoted since */

    /*
     * Remembered set: a buffer of old objects logged by the write barrier.
     * Native code appends inline without growing it; when it is full it only
     * sets rs_overflow, and the next collection is a major one instead.
     */
    PyObject** rs_data;
    PyObject** rs_cursor;
    PyObject** rs_limit;
    uint8_t rs_overflow;

    /* Byte-based pacing: heap bytes (Immix + large objects). */
    size_t live_bytes_at_last_major;
    size_t promoted_bytes_since_major;
    size_t large_bytes_at_last_gc; /* large_total_size after the last collection */
    /* The next major waits for live_bytes_at_last_major * major_growth promoted
     * bytes (1..4): it doubles while majors find little old garbage. The
     * product stops at TINYPY_GC_MAJOR_GROWTH_LIMIT (heap.c). */
    unsigned major_growth;
    size_t last_minor_work;
    size_t last_major_work;
    size_t immix_bytes_since_gc; /* sizes the free blocks kept for the next cycle */
    size_t objects_since_gc;     /* allocations since the last collection */
    /* Young survivors of the last minor collection, per 1024 bytes allocated:
     * copying them only pays while few survive (see young_copy_wanted). */
    unsigned last_young_survival;
    /* The bytes allocated between collections are TINYPY_GC_YOUNG_BYTES times
     * this (1..TINYPY_GC_YOUNG_GROWTH_MAX): see young_pace(). */
    unsigned young_growth;
    /* The last automatic major found most of the old generation dead: minors
     * are promoting objects that die soon after. */
    bool promotes_garbage;

    /*
     * Per-type census, only while a GC debug callback is installed: dead
     * Immix objects are never visited, so deaths per type are computed as
     * live before + allocated - live after.
     */
    int* census_live;  /* per type, after the last collection */
    int* census_alloc; /* per type, since the last collection */
    int census_length;

    int freed_ma[3];
    /* Values traced by the last marking pass. */
    size_t last_mark_work;
    /* Bytes allocated since the last collection, and how many trigger the
     * next one. Native code compares them as machine words. */
    size_t gc_threshold;
    size_t gc_counter;
    bool gc_enabled;
    bool gc_collecting;
    py_TValue debug_callback;

    uint64_t total_minor_collections;
    uint64_t total_major_collections;
    uint64_t total_objects_freed;
    uint64_t total_evacuated_objects; /* copies made by evacuation */
    uint64_t total_evacuated_bytes;
    uint64_t total_young_copied; /* of which young objects (state 0) */
    uint64_t total_parallel_marks; /* marking passes that continued in parallel */
} ManagedHeap;

typedef struct {
    int64_t start_ns;
    int64_t mark_end_ns;
    int64_t swpet_end_ns;

    int types_length;
    int* small_types; /* finalized Immix objects per type */
    int* large_types;

    int small_freed;
    int large_freed;

    struct {
        int before;
        int after;
        int upper;
        int lower;
        int avg_freed;
        float free_ratio;
    } auto_thres;
} ManagedHeapSwpetInfo;

void ManagedHeap__ctor(ManagedHeap* self);
void ManagedHeap__dtor(ManagedHeap* self);

ManagedHeapSwpetInfo* ManagedHeapSwpetInfo__new();
void ManagedHeapSwpetInfo__delete(ManagedHeapSwpetInfo* self);

int ManagedHeap__collect_hint(ManagedHeap* self);
/* Allocations that surely reach the threshold from an empty counter (gc.stats()). */
int ManagedHeap__threshold_allocations(const ManagedHeap* self);
/* Major collection (gc.collect()). */
int ManagedHeap__collect(ManagedHeap* self);
/* Minor collection: the young objects only (gc.collect_minor()). */
int ManagedHeap__collect_minor(ManagedHeap* self);
/* TINYPY_GC_STATS=1: print collection times (VM shutdown). */
void ManagedHeap__report(ManagedHeap* self);
/* Bytes held by the heap: committed Immix chunks plus large objects. */
size_t ManagedHeap__committed_bytes(const ManagedHeap* self);

#define ManagedHeap__new(self, type, slots, udsize)                                                \
    ManagedHeap__gcnew((self), (type), (slots), (udsize))
PyObject* ManagedHeap__gcnew(ManagedHeap* self, py_Type type, int slots, int udsize);

/* Install (or, with None, remove) the GC debug callback. Installing one runs a
 * collection first, to start the per-type census from a known population. */
void ManagedHeap__set_debug_callback(ManagedHeap* self, py_Ref callback);

/* `obj` acquired a native resource after allocation (a shape storage moved out
 * of its inline block): run PyObject__dtor when it dies. */
void ManagedHeap__register_finalizer(ManagedHeap* self, PyObject* obj);
/* `owner`, an object of the current VM, took its first block outside the
 * heap, of `bytes`: they count toward the next collection (what
 * c11__vector_growth_hook does for the later ones) and the object is
 * registered for finalization. */
void ManagedHeap__first_block(PyObject* owner, size_t bytes);
void ManagedHeap__refresh_python_finalizers(ManagedHeap* self);
/* `obj` has Python code to run when it is found unreachable: __del__, or a
 * generator to close (generator.h). It is pinned, kept through the collection
 * that finds it dead, and finalized once, after that collection's sweep. */
void ManagedHeap__register_python_finalizer(ManagedHeap* self, PyObject* obj);
void ManagedHeap__finalize_python(ManagedHeap* self);

/* Trace from the roots and whatever is already on the mark stack. */
void ManagedHeap__mark(ManagedHeap* self);

/*
 * Parallel marking (heap.c). The collecting thread traces alone until its
 * worklist shows enough work, then GC worker threads join: each traces from
 * its own stack and hands work to idle ones as packets of objects, or of index
 * ranges of a big container's references.
 */
typedef struct PkGcRange {
    PyObject* owner;
    int kind; /* TINYPY_GC_RANGE_* */
    int start, end;
} PkGcRange;
#define TINYPY_GC_RANGE_SLOTS 0 /* owner's slots */
#define TINYPY_GC_RANGE_LIST 1  /* items of a list */
#define TINYPY_GC_RANGE_DICT 2  /* entries of a dict */
/* References scanned before the rest of a container is offered to others. */
#define TINYPY_GC_RANGE_CHUNK 2048

/* Trace everything reachable from the marker's stack (vm.c). */
void tinypy__gc_drain(PkGcMarker* marker);
/* Trace the references in a range of a container (vm.c). */
void tinypy__gc_scan_range(PkGcMarker* marker, const PkGcRange* range);
/* Offer the range to other markers (parallel marking only). */
void tinypy__gc_publish_range(PkGcMarker* marker, PyObject* owner, int kind, int start, int end);
/* Parallel marking: give part of the stack to idle markers, if any wait. */
void tinypy__gc_share(PkGcMarker* marker);
/* Serial marking: whether this pass should continue in parallel now. */
bool tinypy__gc_parallel_ready(const PkGcMarker* marker);
/* Continue this pass in parallel; returns when everything is traced. */
void tinypy__gc_go_parallel(PkGcMarker* marker);
/* TINYPY_GC_PARALLEL=eager (testing): every pass with work goes parallel. */
extern bool tinypy__gc_parallel_eager;
/* TINYPY_GC_STACK=poison (testing): every collection fills the value stack
 * above what it clears with a mark that is no value, and stops the program
 * when it finds one below the stack pointer: a slot the stack pointer rose
 * over without anything being written there (VM__clear_dead_stack). */
extern bool tinypy__gc_stack_poison;
/* Mark the audited core types as barriered (VM__ctor, before Python classes). */
void ManagedHeap__init_barriered_types(void);
