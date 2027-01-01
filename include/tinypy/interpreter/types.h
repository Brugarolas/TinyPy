#pragma once

#include "tinypy/common/vector.h"
#include "tinypy/objects/base.h"
#include <stdio.h>

/* No hash beside them: PyDict.c reads it off the key, or keeps 32 bits of it
 * after the entries (Dict::hashed). */
typedef struct {
    py_TValue key;
    py_TValue val;
} DictEntry;

/* The payload of a dict, a set or a frozenset (PyDict.c): 32 bytes. */
typedef struct {
    /* 2^index_bits slots of two bytes (index_bits < 16) or four, each the
     * number of an entry, or one of two sentinels. */
    void* indices;
    /* `used` entries, in insertion order, deleted ones (nil key) included;
     * room for `room`. */
    DictEntry* entries;
    int length; /* keys */
    int used;
    int room;
    uint8_t index_bits;
    /* `indices` is the start of one block that also holds the entries: the
     * storage of a dict with two to four keys. */
    bool joined;
    /* A uint32_t for each entry follows the room for entries: the hash of a
     * key that cannot be read off the key itself. */
    bool hashed;
    /* Pairs a literal said it will have, in a dict that owns nothing yet. */
    uint8_t planned;
} Dict;

/* Internal layout used by dict iteration and the native JIT fast step. */
typedef struct {
    Dict* dict; /* weak reference for slot 0 */
    Dict dict_backup;
    DictEntry* curr;
    DictEntry* end;
    int mode; /* 0: keys, 1: values, 2: items */
} DictIterator;

/* The vector prefix keeps length/data offsets shared with native list
 * iterators. Only general storage contains TValues; compact storage contains
 * exact bool/int/float payloads. Exposing a mutable C-API pointer permanently
 * selects general storage for this list.
 *
 * A list created with a known size keeps its items inside the object when
 * they fit: `data` points at `inline_buf`, whose capacity `inline_bytes` is
 * 0, 16 or 32 (TINYPY_LIST_INLINE_MAX) and is fixed at allocation. `[]` and
 * the C constructors of unknown size get no inline buffer and grow on the
 * heap as before (minimum capacity 4). A fresh list has `capacity` 0, so the
 * first append still selects the storage kind. The collector follows `data`
 * when it moves a list (heap.c: gc_copy). */
#define TINYPY_LIST_INLINE_MAX 32

typedef struct List {
    union {
        c11_vector vector;

        struct {
            void* data;
            int length;
            int capacity;
            int elem_size;
        };
    };

    py_Type item_type; /* 0: general, otherwise tp_bool/tp_int/tp_float */
    bool exposed;
    uint8_t inline_bytes; /* size of inline_buf: 0, 16 or 32 */
    /* The payload of an exact list object that is not registered for
     * finalization yet: it will be when its items leave the object (PyList.c). */
    bool lazy;
    _Alignas(8) char inline_buf[];
} List;

static inline bool List__is_inline(const List* self) { return self->data == (const void*)self->inline_buf; }

/* Storage management (PyList.c). Raw buffer work only: nothing here runs
 * Python code or collects. */
void List__ctor(List* self, int inline_bytes);     /* empty, general */
void List__dtor(List* self);                       /* frees a heap buffer */
void List__reserve(List* self, int capacity);      /* room for `capacity` items of the current kind */
void List__grow(List* self);                       /* room for one more item */
void List__extend_raw(List* self, const void* items, int count); /* append raw items of the current kind */
void List__release(List* self);                    /* back to empty storage; keeps the kind */
void List__move(List* dst, List* src);             /* dst (empty) takes src's items; src becomes empty */
/* A list object sized for `count` items of `elem_size` bytes (its inline buffer, if they fit). */
void tinypy_newlist_sized(py_OutRef out, int count, int elem_size);             /* dst takes src's items; src becomes empty */

static inline TINYPY_ALWAYS_INLINE void List__load(const List* self, int index, py_TValue* out) {
    switch(self->item_type) {
        case tp_bool: py_newbool(out, ((const uint8_t*)self->data)[index] != 0); break;
        case tp_int: py_newint(out, ((const int64_t*)self->data)[index]); break;
        case tp_float: py_newfloat(out, ((const double*)self->data)[index]); break;
        default: *out = ((const py_TValue*)self->data)[index]; break;
    }
}

/* No allocation or Python callbacks. False means generalization is needed. */
inline static bool List__store(List* self, int index, const py_TValue* value) {
    if(self->item_type == 0) {
        ((py_TValue*)self->data)[index] = *value;
        return true;
    }
    if(value->type != self->item_type || value->is_ptr) return false;
    if(self->item_type == tp_bool)
        ((uint8_t*)self->data)[index] = value->_bool;
    else
        memcpy((char*)self->data + (size_t)index * 8, &value->_i64, 8);
    return true;
}

void tinypy_list_read(py_Ref self, int index, py_OutRef out);
void tinypy_list_from_values(py_OutRef out, const py_TValue* values, int count);
void tinypy_list_generalize(List* self);

/* Canonical methods, also used to guard the JIT's builtin fast paths. */
bool tinypy_int__neg__(int argc, py_Ref argv);
bool tinypy_float__neg__(int argc, py_Ref argv);
bool tinypy_int__pos__(int argc, py_Ref argv);
bool tinypy_float__pos__(int argc, py_Ref argv);
/* True only while all exact-number floor/mod dispatch methods are canonical. */
bool tinypy_number_divmod_native(bool modulo);
bool tinypy_number_pow_native(void);
bool tinypy_list__getitem__(int argc, py_Ref argv);
/* list.extend(self, iterable); the two arguments must be rooted. */
bool tinypy_list_extend(int argc, py_Ref argv);
bool tinypy_list__init__(int argc, py_Ref argv);
bool tinypy_list__setitem__(int argc, py_Ref argv);
bool tinypy_tuple__getitem__(int argc, py_Ref argv);
bool tinypy_list__len__(int argc, py_Ref argv);
bool tinypy_tuple__len__(int argc, py_Ref argv);
/* Builtin functions the JIT recognizes by their C function. */
bool tinypy_builtins_len(int argc, py_Ref argv);
/* list.append: native code recognizes the method by this function. */
bool tinypy_list_append(int argc, py_Ref argv);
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
/* dict.keys/values/items (and dict.__iter__ == keys): a dict_iterator over the dict. */
/* set: a new empty one; an element added (the set in a stack slot, the key
 * rooted); a new one with the elements of an iterable (out: a stack slot). */
void tinypy_set_new(py_OutRef out);
bool tinypy_set_add(py_Ref set, py_Ref key);
bool tinypy_set_from(py_Ref out, py_Ref iterable);
bool tinypy_dict_keys(int argc, py_Ref argv);
bool tinypy_dict_values(int argc, py_Ref argv);
bool tinypy_dict_items(int argc, py_Ref argv);

bool tinypy_dict__getitem__(int argc, py_Ref argv);
/* dict.__init__ and dict.update: keywords given to them are items too
 * (VM__vectorcall). */
bool tinypy_dict__init__(int argc, py_Ref argv);
bool tinypy_dict_update(int argc, py_Ref argv);
/* The items of `source` into the dict `self`: a dict, or an iterable of
 * (key, value) pairs unless `mapping_only`. Both must be rooted. */
bool tinypy_dict_merge(py_Ref self, py_Ref source, bool mapping_only);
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
    char* path;   /* owned copy */
    char mode[8]; /* as given to open() */
    bool binary;
    /* Text files are binary streams too: `newline` decides what is translated
     * (io_Newline; the platform's C text mode never is). */
    uint8_t newline;
    /* 'r' or 'w' after a read or a write: a stream opened for update needs a
     * seek between the two (C11 7.21.5.3). */
    char last_op;
} io_FileIO;
