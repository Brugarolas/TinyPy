#include "tinypy/tinypy.h"
#include <stdio.h>

#include "tinypy/common/utils.h"
#include "tinypy/common/sstream.h"
#include "tinypy/objects/object.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/bindings.h"
#include "tinypy/interpreter/intops.h"
#include "tinypy/objects/iterator.h"

/*
 * range objects. A range whose start, stop and step fit in int64 keeps them
 * in its Range: the interpreter's and the JIT's range loops iterate the
 * RangeIterator made from it. CPython takes ints of any size: any other range
 * keeps its three ints in slots 0..2 and step 0 in its Range (no range has
 * it), and iterates with a longrange_iterator, a type the range loops do not
 * take (they iterate it the generic way).
 *
 * Everything that allocates (a bigint, a tuple, an iterator) may collect: the
 * ints a function works on are kept in rooted stack slots (tmps), never only
 * in C variables, and a range's userdata is read again after an allocation.
 */

#define IOP(op, out, a, b) tinypy_int_binary(TINYPY_IOP_##op, out, a, b)

static py_Type tp_longrange_iterator;

/* n rooted slots, nil; py_shrink(n) frees them. */
static py_StackRef tmps(int n) {
    py_StackRef first = py_pushtmp();
    for(int i = 1; i < n; i++) py_pushtmp();
    return first;
}

static bool range_big(py_Ref self) { return ((const Range*)py_touserdata(self))->step == 0; }

/* start, stop and step of any range into v[0..2] (rooted). */
static void range_values(py_Ref self, py_Ref v) {
    const Range* r = py_touserdata(self);
    if(r->step != 0) {
        py_newint(&v[0], r->start);
        py_newint(&v[1], r->stop);
        py_newint(&v[2], r->step);
    } else {
        for(int i = 0; i < 3; i++) v[i] = *py_getslot(self, i);
    }
}

/* A range of the ints start, stop, step (step not 0) into out. */
static void range_make(py_OutRef out, py_Ref start, py_Ref stop, py_Ref step) {
    if(start->type == tp_int && stop->type == tp_int && step->type == tp_int) {
        Range* r = py_newobject(out, tp_range, 0, sizeof(Range));
        r->start = start->_i64;
        r->stop = stop->_i64;
        r->step = step->_i64;
        return;
    }
    Range* r = py_newobject(out, tp_range, 3, sizeof(Range));
    *r = (Range){0, 0, 0};
    py_setslot(out, 0, start);
    py_setslot(out, 1, stop);
    py_setslot(out, 2, step);
}

/* The length of an int64 range: up to 2^64 - 1, which fits in uint64. */
static uint64_t range_length_u64(const Range* r) {
    if(r->step > 0) return r->start < r->stop ? ((uint64_t)r->stop - (uint64_t)r->start - 1) / (uint64_t)r->step + 1 : 0;
    return r->start > r->stop ? ((uint64_t)r->start - (uint64_t)r->stop - 1) / (0u - (uint64_t)r->step) + 1 : 0;
}

/* The number of values from v[0] to v[1] by v[2] (ints) into out. */
static bool range_count_values(py_Ref v, py_OutRef out) {
    const bool up = !tinypy_int_is_negative(&v[2]);
    py_Ref lo = up ? &v[0] : &v[1];
    py_Ref hi = up ? &v[1] : &v[0];
    if(tinypy_int_compare(lo, hi) >= 0) {
        py_newint(out, 0);
        return true;
    }
    py_StackRef t = tmps(3);
    py_TValue one;
    py_newint(&one, 1);
    bool ok = IOP(SUB, &t[0], hi, lo) && IOP(SUB, &t[1], &t[0], &one);
    if(ok) {
        if(up) t[2] = v[2];
        else ok = tinypy_int_neg(&t[2], &v[2]);
    }
    ok = ok && IOP(FLOORDIV, &t[0], &t[1], &t[2]) && IOP(ADD, out, &t[0], &one);
    py_shrink(3);
    return ok;
}

/* len(range) as an int of any size into out (rooted, not a slot this frees). */
static bool range_len_value(py_Ref self, py_OutRef out) {
    const Range* r = py_touserdata(self);
    if(r->step != 0) {
        const uint64_t n = range_length_u64(r);
        if(n <= (uint64_t)INT64_MAX) {
            py_newint(out, (py_i64)n);
            return true;
        }
    }
    py_StackRef v = tmps(3);
    range_values(self, v);
    const bool ok = range_count_values(v, out);
    py_shrink(3);
    return ok;
}

/* An argument of range(): an int, or what its __index__ gives. */
static bool range_int_arg(py_Ref arg, py_OutRef out) {
    if(tinypy_isinteger(arg)) {
        *out = *arg;
        return true;
    }
    py_Ref index = py_tpfindmagic(arg->type, py_name("__index__"));
    if(index == NULL) return TypeError("'%t' object cannot be interpreted as an integer", arg->type);
    if(!py_call(index, 1, arg)) return false;
    if(!tinypy_isinteger(py_retval())) return TypeError("__index__ returned non-int (type %t)", py_retval()->type);
    *out = *py_retval();
    return true;
}

bool tinypy_range__new__(int argc, py_Ref argv) {
    const int n = argc - 1; /* skip cls */
    if(n < 1) return TypeError("range expected at least 1 argument, got %d", n);
    if(n > 3) return TypeError("range expected at most 3 arguments, got %d", n);
    if(py_arg(1)->type == tp_int && (n < 2 || py_arg(2)->type == tp_int) && (n < 3 || py_arg(3)->type == tp_int)) {
        /* The usual call: ints that fit in int64. */
        Range r = {0, py_toint(py_arg(1)), 1};
        if(n >= 2) {
            r.start = py_toint(py_arg(1));
            r.stop = py_toint(py_arg(2));
        }
        if(n == 3) r.step = py_toint(py_arg(3));
        if(r.step == 0) return ValueError("range() arg 3 must not be zero");
        *(Range*)py_newobject(py_retval(), tp_range, 0, sizeof(Range)) = r;
        return true;
    }
    py_StackRef v = tmps(3);
    bool ok;
    if(n == 1) {
        py_newint(&v[0], 0);
        ok = range_int_arg(py_arg(1), &v[1]);
    } else {
        ok = range_int_arg(py_arg(1), &v[0]) && range_int_arg(py_arg(2), &v[1]);
    }
    if(ok) {
        if(n == 3) ok = range_int_arg(py_arg(3), &v[2]);
        else py_newint(&v[2], 1);
    }
    if(ok && v[2].type == tp_int && v[2]._i64 == 0) ok = ValueError("range() arg 3 must not be zero");
    if(ok) range_make(py_retval(), &v[0], &v[1], &v[2]);
    py_shrink(3);
    return ok;
}

/* The iterator of a range of any ints into retval: its values from the first
 * (from the last, reversed), one step at a time. */
static bool range_iter_generic(py_Ref self, bool reversed) {
    py_StackRef v = tmps(5);
    range_values(self, v);
    bool ok = range_count_values(v, &v[3]);
    if(ok && reversed) {
        /* last = start + (count - 1) * step; then back by step. */
        py_TValue one;
        py_newint(&one, 1);
        ok = IOP(SUB, &v[4], &v[3], &one) && IOP(MUL, &v[1], &v[4], &v[2]) && IOP(ADD, &v[0], &v[0], &v[1]) &&
             tinypy_int_neg(&v[4], &v[2]);
        if(ok) v[2] = v[4];
    }
    if(ok) {
        py_newobject(py_retval(), tp_longrange_iterator, 3, 0);
        py_setslot(py_retval(), 0, &v[0]);
        py_setslot(py_retval(), 1, &v[2]);
        py_setslot(py_retval(), 2, &v[3]);
    }
    py_shrink(5);
    return ok;
}

bool tinypy_range__iter__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(range_big(argv)) return range_iter_generic(argv, false);
    RangeIterator* ud = py_newobject(py_retval(), tp_range_iterator, 0, sizeof(RangeIterator));
    ud->range = *(Range*)py_touserdata(argv);
    ud->current = ud->range.start;
    return true;
}

/* reversed(range): the iterator of the same values, last first. */
static bool range__reversed__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(range_big(argv)) return range_iter_generic(argv, true);
    const Range r = *(Range*)py_touserdata(argv);
    const uint64_t n = range_length_u64(&r);
    py_i64 stop;
    /* It stops one step before the start: beyond the ints when the start is
     * one of their ends, then the generic iterator gives the values. */
    if(n != 0 && __builtin_sub_overflow(r.start, r.step, &stop)) return range_iter_generic(argv, true);
    RangeIterator* ud = py_newobject(py_retval(), tp_range_iterator, 0, sizeof(RangeIterator));
    if(n == 0) {
        ud->range = (Range){0, 0, 1};
    } else {
        /* last = start + (n - 1) * step, between start and stop. */
        ud->range.start = (py_i64)((uint64_t)r.start + (n - 1) * (uint64_t)r.step);
        ud->range.step = (py_i64)(0u - (uint64_t)r.step);
        ud->range.stop = stop;
    }
    ud->current = ud->range.start;
    return true;
}

static bool range__len__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_StackRef n = tmps(1);
    bool ok = range_len_value(argv, n);
    if(ok && n->type != tp_int) ok = OverflowError("Python int too large to convert to C ssize_t");
    if(ok) *py_retval() = *n;
    py_shrink(1);
    return ok;
}

/* A range is true when it has values (its length may not fit in len()). */
static bool range__bool__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    const Range* r = py_touserdata(argv);
    bool any;
    if(r->step != 0) {
        any = r->step > 0 ? r->start < r->stop : r->start > r->stop;
    } else {
        const int c = tinypy_int_compare(py_getslot(argv, 0), py_getslot(argv, 1));
        any = tinypy_int_is_negative(py_getslot(argv, 2)) ? c > 0 : c < 0;
    }
    py_newbool(py_retval(), any);
    return true;
}

/* Where the int `value` is in the range: 1 with its position in pos, 0 when
 * it is not one of the values, -1 on an error. */
static int range_position(py_Ref self, py_Ref value, py_OutRef pos) {
    const Range* r = py_touserdata(self);
    if(r->step != 0) {
        if(value->type != tp_int) return 0; /* beyond int64: beyond the range */
        const py_i64 v = value->_i64;
        if(r->step > 0 ? (v < r->start || v >= r->stop) : (v > r->start || v <= r->stop)) return 0;
        const uint64_t distance = r->step > 0 ? (uint64_t)v - (uint64_t)r->start : (uint64_t)r->start - (uint64_t)v;
        const uint64_t step = r->step > 0 ? (uint64_t)r->step : 0u - (uint64_t)r->step;
        if(distance % step != 0) return 0;
        if(distance / step <= (uint64_t)INT64_MAX) {
            py_newint(pos, (py_i64)(distance / step));
            return 1;
        }
    }
    py_StackRef v = tmps(5);
    range_values(self, v);
    const bool up = !tinypy_int_is_negative(&v[2]);
    const int from_start = tinypy_int_compare(value, &v[0]);
    const int from_stop = tinypy_int_compare(value, &v[1]);
    int result = 0;
    if(up ? (from_start >= 0 && from_stop < 0) : (from_start <= 0 && from_stop > 0)) {
        /* (value - start) % step == 0, then the position (value - start) // step. */
        if(!IOP(SUB, &v[3], value, &v[0]) || !IOP(MOD, &v[4], &v[3], &v[2])) result = -1;
        else if(v[4].type == tp_int && v[4]._i64 == 0) result = IOP(FLOORDIV, pos, &v[3], &v[2]) ? 1 : -1;
    }
    py_shrink(5);
    return result;
}

enum { RANGE_SEARCH_CONTAINS, RANGE_SEARCH_COUNT, RANGE_SEARCH_INDEX };

/* What is not an int is looked for value by value, with ==, as CPython does:
 * 1 (found: the position, or the count, in *out), 0 (not found), -1. */
static int range_search(py_Ref self, py_Ref value, int mode, py_i64* out) {
    py_StackRef t = tmps(2);
    if(!py_iter(self)) {
        py_shrink(2);
        return -1;
    }
    t[0] = *py_retval();
    py_i64 index = 0, count = 0;
    int result = 0;
    while(true) {
        const int next = py_next(&t[0]);
        if(next <= 0) {
            if(next < 0) result = -1;
            break;
        }
        t[1] = *py_retval();
        const int eq = py_equal(&t[1], value);
        if(eq < 0) {
            result = -1;
            break;
        }
        if(eq) {
            count++;
            if(mode != RANGE_SEARCH_COUNT) {
                result = 1;
                break;
            }
        }
        index++;
    }
    py_shrink(2);
    if(result < 0) return -1;
    if(mode == RANGE_SEARCH_COUNT) {
        *out = count;
        return 1;
    }
    *out = index;
    return result;
}

static bool range__contains__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_Ref value = py_arg(1);
    if(tinypy_isinteger(value)) {
        py_StackRef pos = tmps(1);
        const int found = range_position(argv, value, pos);
        py_shrink(1);
        if(found < 0) return false;
        py_newbool(py_retval(), found);
        return true;
    }
    py_i64 at;
    const int found = range_search(argv, value, RANGE_SEARCH_CONTAINS, &at);
    if(found < 0) return false;
    py_newbool(py_retval(), found);
    return true;
}

static bool range_index(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_Ref value = py_arg(1);
    if(tinypy_isinteger(value)) {
        py_StackRef pos = tmps(1);
        const int found = range_position(argv, value, pos);
        if(found > 0) *py_retval() = *pos;
        py_shrink(1);
        if(found < 0) return false;
        if(found == 0) return ValueError("range.index(x): x not in range");
        return true;
    }
    py_i64 at;
    const int found = range_search(argv, value, RANGE_SEARCH_INDEX, &at);
    if(found < 0) return false;
    if(found == 0) return ValueError("sequence.index(x): x not in sequence");
    py_newint(py_retval(), at);
    return true;
}

static bool range_count(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_Ref value = py_arg(1);
    if(tinypy_isinteger(value)) {
        py_StackRef pos = tmps(1);
        const int found = range_position(argv, value, pos);
        py_shrink(1);
        if(found < 0) return false;
        py_newint(py_retval(), found);
        return true;
    }
    py_i64 count;
    if(range_search(argv, value, RANGE_SEARCH_COUNT, &count) < 0) return false;
    py_newint(py_retval(), count);
    return true;
}

/* range[index] for an int index of any size. */
static bool range_item(py_Ref self, py_Ref key) {
    py_StackRef v = tmps(5);
    range_values(self, v);
    bool ok = range_count_values(v, &v[3]);
    v[4] = *key;
    if(ok && tinypy_int_is_negative(&v[4])) ok = IOP(ADD, &v[4], key, &v[3]);
    if(ok && (tinypy_int_is_negative(&v[4]) || tinypy_int_compare(&v[4], &v[3]) >= 0))
        ok = IndexError("range object index out of range");
    /* start + index * step */
    ok = ok && IOP(MUL, &v[1], &v[4], &v[2]) && IOP(ADD, py_retval(), &v[0], &v[1]);
    py_shrink(5);
    return ok;
}

/* A part of a slice: an int, None (false, nothing written), or an error. */
static int slice_part(py_Ref part, py_OutRef out) {
    if(py_isnone(part)) return 0;
    if(tinypy_isinteger(part)) {
        *out = *part;
        return 1;
    }
    py_Ref index = py_tpfindmagic(part->type, py_name("__index__"));
    if(index == NULL) {
        TypeError("slice indices must be integers or None or have an __index__ method");
        return -1;
    }
    if(!py_call(index, 1, part)) return -1;
    if(!tinypy_isinteger(py_retval())) {
        TypeError("__index__ returned non-int (type %t)", py_retval()->type);
        return -1;
    }
    *out = *py_retval();
    return 1;
}

/* Clamps v[i] (a slice's start or stop, `given` or not) as CPython's
 * compute_slice does; v[3] is the length, lower/upper the bounds. */
static bool slice_clamp(py_Ref value, int given, py_Ref fallback, py_Ref length, py_Ref lower, py_Ref upper) {
    if(!given) {
        *value = *fallback;
        return true;
    }
    if(tinypy_int_is_negative(value)) {
        if(!IOP(ADD, value, value, length)) return false;
        if(tinypy_int_compare(value, lower) < 0) *value = *lower;
    } else if(tinypy_int_compare(value, upper) > 0) {
        *value = *upper;
    }
    return true;
}

/* range[slice]: the range of the selected values (CPython's compute_slice),
 * for ints of any size. */
static bool range_slice(py_Ref self, py_Ref slice) {
    /* 0 start, 1 stop, 2 step, 3 length, 4..6 the slice's start, stop, step,
     * 7 lower, 8 upper, 9..11 the new range */
    py_StackRef v = tmps(12);
    range_values(self, v);
    bool ok = range_count_values(v, &v[3]);
    /* step, start, stop: CPython's order (each may call __index__) */
    static const int order[3] = {2, 0, 1};
    int given[3] = {0, 0, 0};
    for(int k = 0; ok && k < 3; k++) {
        const int i = order[k];
        given[i] = slice_part(py_getslot(slice, i), &v[4 + i]);
        if(given[i] < 0) ok = false;
    }
    if(ok && !given[2]) py_newint(&v[6], 1);
    if(ok && v[6].type == tp_int && v[6]._i64 == 0) ok = ValueError("slice step cannot be zero");
    bool backwards = ok && tinypy_int_is_negative(&v[6]);
    if(ok) {
        py_TValue minus_one;
        py_newint(&minus_one, -1);
        if(backwards) {
            py_newint(&v[7], -1);
            ok = IOP(ADD, &v[8], &v[3], &minus_one);
        } else {
            py_newint(&v[7], 0);
            v[8] = v[3];
        }
    }
    ok = ok && slice_clamp(&v[4], given[0], backwards ? &v[8] : &v[7], &v[3], &v[7], &v[8]) &&
         slice_clamp(&v[5], given[1], backwards ? &v[7] : &v[8], &v[3], &v[7], &v[8]);
    /* start + i * step for the new ends, step * the slice's step */
    ok = ok && IOP(MUL, &v[9], &v[4], &v[2]) && IOP(ADD, &v[10], &v[0], &v[9]) && IOP(MUL, &v[9], &v[5], &v[2]) &&
         IOP(ADD, &v[11], &v[0], &v[9]) && IOP(MUL, &v[9], &v[2], &v[6]);
    if(ok) range_make(py_retval(), &v[10], &v[11], &v[9]);
    py_shrink(12);
    return ok;
}

static bool range__getitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_Ref key = py_arg(1);
    if(key->type == tp_int && !range_big(argv)) {
        const Range r = *(const Range*)py_touserdata(argv);
        const uint64_t length = range_length_u64(&r);
        if(length <= (uint64_t)INT64_MAX) {
            py_i64 index = py_toint(key);
            if(index < 0) index += (py_i64)length;
            if(index < 0 || (uint64_t)index >= length) return IndexError("range object index out of range");
            py_newint(py_retval(), (py_i64)((uint64_t)r.start + (uint64_t)index * (uint64_t)r.step));
            return true;
        }
    }
    if(tinypy_isinteger(key)) return range_item(argv, key);
    if(key->type == tp_slice) return range_slice(argv, key);
    return TypeError("range indices must be integers or slices, not %t", key->type);
}

static bool range__repr__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    const Range* r = py_touserdata(argv);
    if(r->step != 0) {
        char text[96];
        if(r->step == 1) snprintf(text, sizeof(text), "range(%lld, %lld)", (long long)r->start, (long long)r->stop);
        else snprintf(text, sizeof(text), "range(%lld, %lld, %lld)", (long long)r->start, (long long)r->stop, (long long)r->step);
        py_newstr(py_retval(), text);
        return true;
    }
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    c11_sbuf__write_cstr(&buf, "range(");
    bool ok = true;
    const bool unit = py_getslot(argv, 2)->type == tp_int && py_getslot(argv, 2)->_i64 == 1;
    for(int i = 0; ok && i < (unit ? 2 : 3); i++) {
        if(i > 0) c11_sbuf__write_cstr(&buf, ", ");
        ok = tinypy_int_write(&buf, py_getslot(argv, i), 10, false);
    }
    c11_sbuf__write_char(&buf, ')');
    if(!ok) {
        c11_sbuf__dtor(&buf);
        return false;
    }
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

/* Equal ranges give the same items. */
static bool range__eq__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(py_arg(1)->type != tp_range) {
        py_newnotimplemented(py_retval());
        return true;
    }
    if(!range_big(argv) && !range_big(py_arg(1))) {
        const Range* a = py_touserdata(argv);
        const Range* b = py_touserdata(py_arg(1));
        const uint64_t n = range_length_u64(a);
        py_newbool(py_retval(), n == range_length_u64(b) && (n == 0 || (a->start == b->start && (n == 1 || a->step == b->step))));
        return true;
    }
    /* 0..2 and 3..5: the ranges' values, 6 and 7 their lengths */
    py_StackRef v = tmps(8);
    range_values(argv, &v[0]);
    range_values(py_arg(1), &v[3]);
    bool ok = range_count_values(&v[0], &v[6]) && range_count_values(&v[3], &v[7]);
    if(ok) {
        bool same = tinypy_int_compare(&v[6], &v[7]) == 0;
        if(same && !(v[6].type == tp_int && v[6]._i64 == 0)) {
            same = tinypy_int_compare(&v[0], &v[3]) == 0 &&
                   ((v[6].type == tp_int && v[6]._i64 == 1) || tinypy_int_compare(&v[2], &v[5]) == 0);
        }
        py_newbool(py_retval(), same);
    }
    py_shrink(8);
    return ok;
}

static bool range__ne__(int argc, py_Ref argv) {
    if(!range__eq__(argc, argv)) return false;
    if(py_isbool(py_retval())) py_newbool(py_retval(), !py_tobool(py_retval()));
    return true;
}

/* Equal ranges hash alike: the hash of (length, start, step), with None for
 * what does not tell them apart (CPython's range_hash). */
static bool range__hash__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_StackRef v = tmps(5);
    range_values(argv, v);
    bool ok = range_count_values(v, &v[3]);
    py_i64 hash = 0;
    if(ok) {
        const bool empty = v[3].type == tp_int && v[3]._i64 == 0;
        const bool single = v[3].type == tp_int && v[3]._i64 == 1;
        py_newtuple(&v[4], 3);
        py_tuple_setitem(&v[4], 0, &v[3]);
        py_tuple_setitem(&v[4], 1, empty ? py_None() : &v[0]);
        py_tuple_setitem(&v[4], 2, empty || single ? py_None() : &v[2]);
        ok = py_hash(&v[4], &hash);
    }
    py_shrink(5);
    if(!ok) return false;
    py_newint(py_retval(), hash);
    return true;
}

static bool range_part(py_Ref self, int i) {
    const Range* r = py_touserdata(self);
    if(r->step == 0) *py_retval() = *py_getslot(self, i);
    else py_newint(py_retval(), i == 0 ? r->start : i == 1 ? r->stop : r->step);
    return true;
}

static bool range_start(int argc, py_Ref argv) { return range_part(argv, 0); }

static bool range_stop(int argc, py_Ref argv) { return range_part(argv, 1); }

static bool range_step(int argc, py_Ref argv) { return range_part(argv, 2); }

py_Type tinypy_range__register() {
    py_Type type = tinypy_newtype("range", tp_object, NULL, NULL, false, true);

    py_bindmagic(type, __new__, tinypy_range__new__);
    py_bindmagic(type, __iter__, tinypy_range__iter__);
    py_bindmagic(type, __len__, range__len__);
    py_bindmagic(type, __bool__, range__bool__);
    py_bindmagic(type, __contains__, range__contains__);
    py_bindmagic(type, __getitem__, range__getitem__);
    py_bindmagic(type, __repr__, range__repr__);
    py_bindmagic(type, __eq__, range__eq__);
    py_bindmagic(type, __ne__, range__ne__);
    py_bindmagic(type, __hash__, range__hash__);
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
    if(range_big(py_arg(1))) return range_iter_generic(py_arg(1), false);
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

/* The iterator of a range of any ints: slots 0 the next value, 1 the step,
 * 2 how many values are left. */
static int longrange_iterator__iternext(py_Ref self) {
    const py_Ref left = py_getslot(self, 2);
    if(left->type == tp_int && left->_i64 <= 0) {
        py_newnil(py_retval());
        return 0;
    }
    py_StackRef t = tmps(3);
    t[0] = *py_getslot(self, 0);
    py_TValue one;
    py_newint(&one, 1);
    const bool ok = IOP(ADD, &t[1], &t[0], py_getslot(self, 1)) && IOP(SUB, &t[2], py_getslot(self, 2), &one);
    if(ok) {
        py_setslot(self, 0, &t[1]);
        py_setslot(self, 2, &t[2]);
        *py_retval() = t[0];
    }
    py_shrink(3);
    return ok ? 1 : -1;
}

TINYPY_DEFINE_NEXT_WRAPPER(longrange_iterator)

void tinypy_longrange_iterator__register() {
    tp_longrange_iterator = tinypy_newtype("longrange_iterator", tp_object, NULL, NULL, false, true);
    py_bindmagic(tp_longrange_iterator, __iter__, tinypy_wrapper__self);
    py_bindmagic(tp_longrange_iterator, __next__, longrange_iterator__next__);
}
