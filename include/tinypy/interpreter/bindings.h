#pragma once

#include "tinypy/tinypy.h"

/* Exception-free `__next__` of the builtin iterators. `py_next()` calls these
 * directly so that exhausting a builtin iterator does not construct a
 * `StopIteration` object.
 *   1: a value was produced into `py_retval()`
 *   0: the iterator is exhausted; `py_retval()` holds the `StopIteration`
 *      value, or `nil` if there is none
 *  -1: an error occurred and an exception was set */
int generator__iternext(py_Ref self);
int array2d_like_iterator__iternext(py_Ref self);
int list_iterator__iternext(py_Ref self);
int tuple_iterator__iternext(py_Ref self);
int dict_items__iternext(py_Ref self);
/* An items() iterator writes the next key and value to out[0], out[1] without a
 * tuple: 1 = item, 0 = exhausted, -1 = error, -2 = not an items() iterator. */
int dict_items__iternext2(py_Ref self, py_Ref out);
int range_iterator__iternext(py_Ref self);
int enumerate__iternext(py_Ref self);
int zip__iternext(py_Ref self);
int map__iternext(py_Ref self);
int filter__iternext(py_Ref self);
int reversed__iternext(py_Ref self);
bool tinypy_pair_type_canonical(py_Type type);
/* enumerate, or a zip of two: the next pair to out[0], out[1] without a tuple
 * (1 = pair, 0 = exhausted, -1 = error, -2 = not such an iterator). */
int tinypy_pair_iternext2(py_Ref self, py_Ref out);
/* iter(callable, sentinel) */
bool tinypy_callable_iterator(py_Ref callable, py_Ref sentinel);
void tinypy_builtins_native__register_types(py_Type expected);
void tinypy_builtins_native__register(py_Ref builtins);
bool tinypy_list_sort(int argc, py_Ref argv);
int str_iterator__iternext(py_Ref self);

/// Raise `StopIteration` for an `__iternext` result of `0`.
/// `py_retval()` must hold the value to carry, or `nil` for no value.
bool tinypy__raise_stopiteration() PY_RAISE;
bool tinypy_builtins_exit(int argc, py_Ref argv) PY_RAISE;
bool tinypy_SystemExit_code(int argc, py_Ref argv);

/// Define the `__next__` magic method as the exception-based wrapper of
/// `name##__iternext`. Only the owning type binds it, so it stays file-local.
#define TINYPY_DEFINE_NEXT_WRAPPER(name)                                                               \
    static bool name##__next__(int argc, py_Ref argv) {                                            \
        PY_CHECK_ARGC(1);                                                                          \
        int res = name##__iternext(argv);                                                          \
        if(res == -1) return false;                                                                \
        if(res == 0) return tinypy__raise_stopiteration();                                             \
        return true;                                                                               \
    }
