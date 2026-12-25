#pragma once

#include "tinypy/interpreter/bindings.h"
#include "tinypy/objects/base.h"
#include "tinypy/tinypy.h"

#if defined(__GNUC__) || defined(__clang__)
#define TINYPY_CEVAL_LIKELY(x) __builtin_expect(!!(x), 1)
#define TINYPY_CEVAL_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define TINYPY_CEVAL_COLD __attribute__((cold, noinline))
#define TINYPY_CEVAL_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define TINYPY_CEVAL_LIKELY(x) (!!(x))
#define TINYPY_CEVAL_UNLIKELY(x) (!!(x))
#define TINYPY_CEVAL_COLD __declspec(noinline)
#define TINYPY_CEVAL_NOINLINE __declspec(noinline)
#else
#define TINYPY_CEVAL_LIKELY(x) (!!(x))
#define TINYPY_CEVAL_UNLIKELY(x) (!!(x))
#define TINYPY_CEVAL_COLD
#define TINYPY_CEVAL_NOINLINE
#endif

/*
 * Python floor division and modulo on int64 (b != 0): one hardware division
 * plus a sign fix-up. INT64_MIN // -1 wraps to INT64_MIN (and % -1 is 0), as
 * TinyPy has no big integers; dividing it in hardware would trap instead.
 */
static TINYPY_INLINE py_i64 tinypy_int_floordiv(py_i64 a, py_i64 b) {
    if(b == -1) return (py_i64)(0 - (uint64_t)a);
    py_i64 q = a / b;
    if(a % b != 0 && ((a < 0) != (b < 0))) q--;
    return q;
}

static TINYPY_INLINE py_i64 tinypy_int_mod(py_i64 a, py_i64 b) {
    if(b == -1) return 0;
    py_i64 r = a % b;
    if(r != 0 && ((r < 0) != (b < 0))) r += b;
    return r;
}

/*
 * Fast truthiness path for interpreter branches.
 *
 * These four types cover the cheap cases already handled by py_bool(). Keeping
 * them inline in the interpreter avoids a C call on branch-heavy numeric code while the
 * fallback preserves the complete Python protocol (__bool__, then __len__).
 */
static TINYPY_INLINE int tinypy_ceval_bool(py_Ref val) {
    switch(val->type) {
        case tp_bool: return val->_bool;
        case tp_int: return val->_i64 != 0;
        case tp_float: return val->_f64 != 0.0;
        case tp_NoneType: return 0;
        default: return py_bool(val);
    }
}

/*
 * Fast iterator dispatch for FOR_ITER.
 *
 * Built-in iterators already have non-allocating exhaustion paths. Dispatching
 * them directly from the interpreter removes the extra py_next() call/switch layer. The
 * fallback handles user-defined iterators and preserves StopIteration semantics.
 */
static TINYPY_INLINE int tinypy_ceval_next(py_Ref val) {
    switch(val->type) {
        case tp_generator: return generator__iternext(val);
        case tp_array2d_like_iterator: return array2d_like_iterator__iternext(val);
        case tp_list_iterator: return list_iterator__iternext(val);
        case tp_tuple_iterator: return tuple_iterator__iternext(val);
        case tp_dict_iterator: return dict_items__iternext(val);
        case tp_range_iterator: return range_iterator__iternext(val);
        case tp_str_iterator: return str_iterator__iternext(val);
        case tp_enumerate: return enumerate__iternext(val);
        case tp_zip: return zip__iternext(val);
        case tp_map: return map__iternext(val);
        case tp_filter: return filter__iternext(val);
        case tp_reversed: return reversed__iternext(val);
        default: return py_next(val);
    }
}
