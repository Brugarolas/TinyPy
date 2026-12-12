#pragma once

#include "tinypy/objects/base.h"
#include "tinypy/common/vector.h"

typedef struct tuple_iterator {
    py_TValue* p;
    int length;
    int index;
} tuple_iterator;

typedef struct list_iterator {
    c11_vector* vec;
    int index;
} list_iterator;

/* Userdata of `range` objects. */
typedef struct Range {
    py_i64 start;
    py_i64 stop;
    py_i64 step;
} Range;

/* Userdata of `range_iterator` objects (allocated with zero slots). The native
 * JIT iterates it in place, so keep this layout in sync with src/jit/native.c. */
typedef struct RangeIterator {
    Range range;
    py_i64 current;
} RangeIterator;

/* The current once `current` has been produced. A step that overflows lands
 * beyond every int, so beyond the stop too: the iterator is then exhausted
 * (it stays at the stop) instead of wrapping around and going on. The native
 * JIT does the same on its overflow flag. */
static inline py_i64 RangeIterator__advance(const RangeIterator* it, py_i64 current) {
    const py_i64 step = it->range.step;
    const py_i64 next = (py_i64)((uint64_t)current + (uint64_t)step);
    return (step > 0 ? next < current : next > current) ? it->range.stop : next;
}
