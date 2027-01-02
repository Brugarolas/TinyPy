#include "tinypy/interpreter/shape.h"
#include "tinypy/tinypy.h"
#include "tinypy/interpreter/vm.h"

static bool gc_enable(int argc, py_Ref argv) {
    PY_CHECK_ARGC(0);
    ManagedHeap* heap = &tinypy_current_vm->heap;
    heap->gc_enabled = true;
    py_newnone(py_retval());
    return true;
}

static bool gc_disable(int argc, py_Ref argv) {
    PY_CHECK_ARGC(0);
    ManagedHeap* heap = &tinypy_current_vm->heap;
    heap->gc_enabled = false;
    py_newnone(py_retval());
    return true;
}

static bool gc_isenabled(int argc, py_Ref argv) {
    PY_CHECK_ARGC(0);
    ManagedHeap* heap = &tinypy_current_vm->heap;
    py_newbool(py_retval(), heap->gc_enabled);
    return true;
}

static bool gc_collect(int argc, py_Ref argv) {
    PY_CHECK_ARGC(0);
    ManagedHeap* heap = &tinypy_current_vm->heap;
    int freed = ManagedHeap__collect(heap);
    py_newint(py_retval(), freed);
    return true;
}

static bool gc_collect_minor(int argc, py_Ref argv) {
    PY_CHECK_ARGC(0);
    int freed = ManagedHeap__collect_minor(&tinypy_current_vm->heap);
    py_newint(py_retval(), freed);
    return true;
}

static bool gc_collect_hint(int argc, py_Ref argv) {
    PY_CHECK_ARGC(0);
    ManagedHeap* heap = &tinypy_current_vm->heap;
    int freed = ManagedHeap__collect_hint(heap);
    py_newint(py_retval(), freed);
    return true;
}

static bool gc_setup_debug_callback(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    ManagedHeap* heap = &tinypy_current_vm->heap;
    ManagedHeap__set_debug_callback(heap, argv);
    py_newnone(py_retval());
    return true;
}

/* Return a snapshot; do not expose internal bookkeeping memory to Python. */
static bool gc_stats(int argc, py_Ref argv) {
    PY_CHECK_ARGC(0);
    ManagedHeap* heap = &tinypy_current_vm->heap;
    py_newdict(py_retval());
    py_TValue number;

#define GC_STAT(name, value) do { \
    py_newint(&number, (py_i64)(value)); \
    if(!py_dict_setitem_by_str(py_retval(), (name), &number)) return false; \
} while(0)
    GC_STAT("minor_collections", heap->total_minor_collections);
    GC_STAT("major_collections", heap->total_major_collections);
    GC_STAT("objects_freed", heap->total_objects_freed);
    GC_STAT("live_objects", heap->live_objects);
    GC_STAT("immix_blocks", heap->immix.block_count);
    GC_STAT("immix_free_blocks", heap->immix.free_count);
    GC_STAT("immix_recyclable_blocks", heap->immix.recyclable_count);
    GC_STAT("python_finalizers", heap->python_finalizers.length);
    GC_STAT("finalizable_objects", heap->young_finalizers.length + heap->old_finalizers.length);
    GC_STAT("large_objects", heap->large_objects.length);
    /* What the last major collection left alive, and what minors have promoted
     * since: heap objects and the buffers of containers, in bytes. */
    GC_STAT("live_bytes", heap->live_bytes_at_last_major);
    GC_STAT("promoted_bytes", heap->promoted_bytes_since_major);
#ifndef NDEBUG
    /* Blocks held by dicts and sets (PyDict.c): only where asserts are compiled in. */
    extern long tinypy__dict_blocks;
    GC_STAT("dict_blocks", tinypy__dict_blocks);
    /* And by lists (PyList.c). */
    extern long tinypy__list_blocks;
    GC_STAT("list_blocks", tinypy__list_blocks);
#endif
    /* Blocks that hold the fields of instances that outgrew their allocation (shape.c). */
    extern long tinypy__shape_blocks;
    GC_STAT("shape_blocks", tinypy__shape_blocks);
    /* And the classes that have had such an instance (ShapeArena::moved). */
    GC_STAT("shape_moved_classes", tinypy__shape_moved_classes);
    /* Allocations that surely trigger a collection (the threshold is in bytes). */
    GC_STAT("threshold", ManagedHeap__threshold_allocations(heap));
    GC_STAT("evacuated_objects", heap->total_evacuated_objects);
    GC_STAT("young_copied", heap->total_young_copied);
    /* Marking passes that continued with GC worker threads. */
    GC_STAT("parallel_marks", heap->total_parallel_marks);
#undef GC_STAT
    return true;
}

static bool gc_is_tracked(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(!argv->is_ptr) {
        py_newbool(py_retval(), false);
        return true;
    }
    bool res = !(argv->_obj->gc_marked & TINYPY_GC_UNTRACKED);
    py_newbool(py_retval(), res);
    return true;
}

static bool gc_track(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(!argv->is_ptr) return TypeError("gc.track() only accepts objects");
    /* Preserve generation/age metadata when changing tracking state. */
    argv->_obj->gc_marked &= (uint8_t)~TINYPY_GC_UNTRACKED;
    py_newnone(py_retval());
    return true;
}

static bool gc_untrack(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(!argv->is_ptr) return TypeError("gc.untrack() only accepts objects");
    argv->_obj->gc_marked |= TINYPY_GC_UNTRACKED;
    py_newnone(py_retval());
    return true;
}

void tinypy__add_module_gc() {
    py_Ref mod = py_newmodule("gc");

    py_bindfunc(mod, "enable", gc_enable);
    py_bindfunc(mod, "disable", gc_disable);
    py_bindfunc(mod, "isenabled", gc_isenabled);

    py_bindfunc(mod, "collect", gc_collect);
    py_bindfunc(mod, "collect_minor", gc_collect_minor);
    py_bindfunc(mod, "stats", gc_stats);
    py_bindfunc(mod, "collect_hint", gc_collect_hint);
    py_bindfunc(mod, "setup_debug_callback", gc_setup_debug_callback);

    py_bindfunc(mod, "is_tracked", gc_is_tracked);
    py_bindfunc(mod, "track", gc_track);
    py_bindfunc(mod, "untrack", gc_untrack);
}
