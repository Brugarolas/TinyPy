#include "tinypy/tinypy.h"
#include <stdio.h>

#include "tinypy/common/utils.h"
#include "tinypy/objects/object.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/bindings.h"
#include "tinypy/objects/iterator.h"

bool tinypy_range__new__(int argc, py_Ref argv) {
    Range* ud = py_newobject(py_retval(), tp_range, 0, sizeof(Range));
    switch(argc - 1) {  // skip cls
        case 1: {
            PY_CHECK_ARG_TYPE(1, tp_int);
            ud->start = 0;
            ud->stop = py_toint(py_arg(1));
            ud->step = 1;
            break;
        }
        case 2:
            PY_CHECK_ARG_TYPE(1, tp_int);
            PY_CHECK_ARG_TYPE(2, tp_int);
            ud->start = py_toint(py_arg(1));
            ud->stop = py_toint(py_arg(2));
            ud->step = 1;
            break;
        case 3:
            PY_CHECK_ARG_TYPE(1, tp_int);
            PY_CHECK_ARG_TYPE(2, tp_int);
            PY_CHECK_ARG_TYPE(3, tp_int);
            ud->start = py_toint(py_arg(1));
            ud->stop = py_toint(py_arg(2));
            ud->step = py_toint(py_arg(3));
            break;
        default: return TypeError("range() expected at most 3 arguments, got %d", argc - 1);
    }
    if(ud->step == 0) return ValueError("range() step must not be zero");
    return true;
}

bool tinypy_range__iter__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    RangeIterator* ud = py_newobject(py_retval(), tp_range_iterator, 0, sizeof(RangeIterator));
    ud->range = *(Range*)py_touserdata(argv);
    ud->current = ud->range.start;
    return true;
}

/* A range as a sequence: its length, items, membership. */
static py_i64 range_length(const Range* r) {
    if(r->step > 0) return r->start < r->stop ? (py_i64)(((uint64_t)r->stop - (uint64_t)r->start - 1) / (uint64_t)r->step) + 1 : 0;
    return r->start > r->stop ? (py_i64)(((uint64_t)r->start - (uint64_t)r->stop - 1) / (0u - (uint64_t)r->step)) + 1 : 0;
}

/* reversed(range): the iterator of the same values, last first. */
static bool range__reversed__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    const Range r = *(Range*)py_touserdata(argv);
    const py_i64 n = range_length(&r);
    RangeIterator* ud = py_newobject(py_retval(), tp_range_iterator, 0, sizeof(RangeIterator));
    if(n == 0) {
        ud->range = (Range){0, 0, 1};
    } else {
        /* last = start + (n - 1) * step; it stops one step before the start. */
        const uint64_t last = (uint64_t)r.start + (uint64_t)(n - 1) * (uint64_t)r.step;
        ud->range.start = (py_i64)last;
        ud->range.step = (py_i64)(0u - (uint64_t)r.step);
        ud->range.stop = (py_i64)((uint64_t)r.start - (uint64_t)r.step);
        /* A stop beyond the ints (start is their first or last value): the
         * iterator ends at the limit, one value late; give it there. */
        if(r.step > 0 ? ud->range.stop > r.start : ud->range.stop < r.start)
            ud->range.stop = r.step > 0 ? INT64_MIN : INT64_MAX;
    }
    ud->current = ud->range.start;
    return true;
}

static bool range__len__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newint(py_retval(), range_length(py_touserdata(argv)));
    return true;
}

/* The position of `value` in the range, or -1. */
static py_i64 range_find(const Range* r, py_Ref value) {
    if(value->type != tp_int) return -1;
    const py_i64 v = py_toint(value);
    if(r->step > 0 ? (v < r->start || v >= r->stop) : (v > r->start || v <= r->stop)) return -1;
    const uint64_t distance = r->step > 0 ? (uint64_t)v - (uint64_t)r->start : (uint64_t)r->start - (uint64_t)v;
    const uint64_t step = r->step > 0 ? (uint64_t)r->step : 0u - (uint64_t)r->step;
    return distance % step == 0 ? (py_i64)(distance / step) : -1;
}

static bool range__contains__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_newbool(py_retval(), range_find(py_touserdata(argv), py_arg(1)) >= 0);
    return true;
}

static bool range_index(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    const py_i64 at = range_find(py_touserdata(argv), py_arg(1));
    if(at < 0) return ValueError("sequence.index(x): x not in sequence");
    py_newint(py_retval(), at);
    return true;
}

static bool range_count(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_newint(py_retval(), range_find(py_touserdata(argv), py_arg(1)) >= 0);
    return true;
}

static bool range__getitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    const Range r = *(const Range*)py_touserdata(argv);
    const py_i64 length = range_length(&r);
    if(py_arg(1)->type == tp_int) {
        py_i64 index = py_toint(py_arg(1));
        if(index < 0) index += length;
        if(index < 0 || index >= length) return IndexError("range object index out of range");
        py_newint(py_retval(), r.start + index * r.step);
        return true;
    }
    if(py_arg(1)->type == tp_slice) {
        if(length > INT32_MAX) return OverflowError("range too long to slice");
        int start, stop, step;
        if(!tinypy__parse_int_slice(py_arg(1), (int)length, &start, &stop, &step)) return false;
        Range* out = py_newobject(py_retval(), tp_range, 0, sizeof(Range));
        out->start = r.start + (py_i64)start * r.step;
        out->stop = r.start + (py_i64)stop * r.step;
        out->step = r.step * step;
        return true;
    }
    return TypeError("range indices must be integers or slices, not %t", py_arg(1)->type);
}

static bool range__repr__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    const Range* r = py_touserdata(argv);
    char text[96];
    if(r->step == 1) snprintf(text, sizeof(text), "range(%lld, %lld)", (long long)r->start, (long long)r->stop);
    else snprintf(text, sizeof(text), "range(%lld, %lld, %lld)", (long long)r->start, (long long)r->stop, (long long)r->step);
    py_newstr(py_retval(), text);
    return true;
}

/* Equal ranges give the same items. */
static bool range__eq__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(py_arg(1)->type != tp_range) {
        py_newnotimplemented(py_retval());
        return true;
    }
    const Range* a = py_touserdata(argv);
    const Range* b = py_touserdata(py_arg(1));
    const py_i64 n = range_length(a);
    py_newbool(py_retval(), n == range_length(b) && (n == 0 || (a->start == b->start && (n == 1 || a->step == b->step))));
    return true;
}

static bool range__ne__(int argc, py_Ref argv) {
    if(!range__eq__(argc, argv)) return false;
    if(py_isbool(py_retval())) py_newbool(py_retval(), !py_tobool(py_retval()));
    return true;
}

static bool range_start(int argc, py_Ref argv) {
    py_newint(py_retval(), ((const Range*)py_touserdata(argv))->start);
    return true;
}

static bool range_stop(int argc, py_Ref argv) {
    py_newint(py_retval(), ((const Range*)py_touserdata(argv))->stop);
    return true;
}

static bool range_step(int argc, py_Ref argv) {
    py_newint(py_retval(), ((const Range*)py_touserdata(argv))->step);
    return true;
}

py_Type tinypy_range__register() {
    py_Type type = tinypy_newtype("range", tp_object, NULL, NULL, false, true);

    py_bindmagic(type, __new__, tinypy_range__new__);
    py_bindmagic(type, __iter__, tinypy_range__iter__);
    py_bindmagic(type, __len__, range__len__);
    py_bindmagic(type, __contains__, range__contains__);
    py_bindmagic(type, __getitem__, range__getitem__);
    py_bindmagic(type, __repr__, range__repr__);
    py_bindmagic(type, __eq__, range__eq__);
    py_bindmagic(type, __ne__, range__ne__);
    py_bindmethod(type, "__reversed__", range__reversed__);
    py_bindmethod(type, "index", range_index);
    py_bindmethod(type, "count", range_count);
    py_bindproperty(type, "start", range_start, NULL);
    py_bindproperty(type, "stop", range_stop, NULL);
    py_bindproperty(type, "step", range_step, NULL);
    return type;
}

static bool range_iterator__new__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_range);
    RangeIterator* ud = py_newobject(py_retval(), tp_range_iterator, 0, sizeof(RangeIterator));
    ud->range = *(Range*)py_touserdata(py_arg(1));
    ud->current = ud->range.start;
    return true;
}

TINYPY_DEFINE_NEXT_WRAPPER(range_iterator)

int range_iterator__iternext(py_Ref self) {
    RangeIterator* ud = py_touserdata(self);
    bool exhausted = ud->range.step > 0 ? ud->current >= ud->range.stop
                                        : ud->current <= ud->range.stop;
    if(exhausted) {
        py_newnil(py_retval());
        return 0;
    }
    py_newint(py_retval(), ud->current);
    ud->current = RangeIterator__advance(ud, ud->current);
    return 1;
}

py_Type tinypy_range_iterator__register() {
    py_Type type = tinypy_newtype("range_iterator", tp_object, NULL, NULL, false, true);

    py_bindmagic(type, __new__, range_iterator__new__);
    py_bindmagic(type, __iter__, tinypy_wrapper__self);
    py_bindmagic(type, __next__, range_iterator__next__);
    return type;
}