#pragma once

#include "tinypy/common/vector.h"
#include "tinypy/objects/base.h"
#include <stdio.h>

typedef struct {
    uint64_t hash;
    py_TValue key;
    py_TValue val;
} DictEntry;

typedef struct {
    int length;
    uint32_t capacity;
    uint32_t null_index_value;
    bool index_is_short;
    void* indices;
    c11_vector /*T=DictEntry*/ entries;
} Dict;

/* Internal layout used by dict iteration and the native JIT fast step. */
typedef struct {
    Dict* dict; /* weak reference for slot 0 */
    Dict dict_backup;
    DictEntry* curr;
    DictEntry* end;
    int mode; /* 0: keys, 1: values, 2: items */
} DictIterator;

typedef c11_vector List;

/* Canonical methods, also used to guard the JIT's builtin fast paths. */
bool tinypy_int__neg__(int argc, py_Ref argv);
bool tinypy_float__neg__(int argc, py_Ref argv);
/* True only while all exact-number floor/mod dispatch methods are canonical. */
bool tinypy_number_divmod_native(bool modulo);
bool tinypy_list__getitem__(int argc, py_Ref argv);
bool tinypy_list__setitem__(int argc, py_Ref argv);
bool tinypy_tuple__getitem__(int argc, py_Ref argv);
bool tinypy_list__len__(int argc, py_Ref argv);
bool tinypy_tuple__len__(int argc, py_Ref argv);
/* Builtin functions the JIT recognizes by their C function. */
bool tinypy_builtins_len(int argc, py_Ref argv);
bool tinypy_builtins_abs(int argc, py_Ref argv);
bool tinypy_builtins_min(int argc, py_Ref argv); /* min(*args, key=None), bound with a signature */
bool tinypy_builtins_max(int argc, py_Ref argv);
/* Exact homogeneous numbers only; false means use normal min/max dispatch. */
bool tinypy_builtins_minmax2(py_Ref a, py_Ref b, bool is_max);
bool tinypy_int__abs__(int argc, py_Ref argv);
bool tinypy_float__abs__(int argc, py_Ref argv);
bool tinypy_list__iter__(int argc, py_Ref argv);
bool tinypy_tuple__iter__(int argc, py_Ref argv);
bool tinypy_range__new__(int argc, py_Ref argv);
bool tinypy_range__iter__(int argc, py_Ref argv);

bool tinypy_dict__getitem__(int argc, py_Ref argv);
bool tinypy_dict__setitem__(int argc, py_Ref argv);
bool tinypy_dict__contains__(int argc, py_Ref argv);
bool tinypy_dict__delitem__(int argc, py_Ref argv);
bool tinypy_dict__contains__(int argc, py_Ref argv);
/* No allocation, Python callbacks or errors. False means generic comparison is
 * required; true writes either the found entry or NULL for a missing key.
 * The returned pointer is valid only until the dictionary is mutated. */
bool tinypy_dict_lookup_primitive(py_Ref self, py_Ref key, DictEntry** out);
/* Exact dict mutations with primitive comparisons only. False has no effects
 * and requires ordinary dispatch (including KeyError for a missing deletion).
 * May resize buffers and pace GC, but never collect, call Python or raise. */
bool tinypy_dict_setitem_primitive(py_Ref self, py_Ref key, py_Ref value);
/* An empty exact dict about to receive `count` keys (a literal): reserve that
 * known entry count without the minimum used for unknown-size growth, and size
 * its indices once. Never shrinks an existing entry buffer. No effect on a
 * non-empty dict. */
void tinypy_dict_reserve(py_Ref self, int count);
bool tinypy_dict_delitem_primitive(py_Ref self, py_Ref key);

void c11_chunked_array2d__mark(void* ud, c11_vector* p_stack);
void function__gc_mark(void* ud, c11_vector* p_stack);

typedef struct {
    FILE* file;
    const char* path;
    const char* mode;
} io_FileIO;
