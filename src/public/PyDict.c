#include "tinypy/tinypy.h"

#include <string.h>

#include "tinypy/common/utils.h"
#include "tinypy/common/sstream.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/bindings.h"

/*
 * The index table has a power-of-two capacity and stores raw hashes (an int's
 * hash is its value, as in CPython). The slot folds the bits above the table
 * size into the index: keys below the capacity keep their natural order, so
 * consecutive ints fill consecutive slots and entries (no cache misses while
 * building or probing such dicts), while strided or pointer-like hashes still
 * spread through their high bits. No 64-bit division is needed.
 */
#define Dict__step(x) (((x) + 1) & mask)
/* Eight index slots hold up to three entries (the 2/5 load limit of short
 * indices): most small dicts (records, trie nodes, kwargs) never rebuild. */
#define Dict__INITIAL_CAPACITY 8
/* Empty dictionaries share a read-only index table and allocate entries only
 * on insertion. Keep the usual capacity/sentinels so all lookup paths work
 * without an extra empty-dictionary branch. */
static const uint16_t Dict__empty_indices[Dict__INITIAL_CAPACITY] = {
    UINT16_MAX, UINT16_MAX, UINT16_MAX, UINT16_MAX,
    UINT16_MAX, UINT16_MAX, UINT16_MAX, UINT16_MAX,
};
#define Dict__LARGE_CAPACITY (UINT32_C(1) << 18)
#define Dict__MAX_RESERVE_CAPACITY (UINT32_C(1) << 21)

static TINYPY_INLINE unsigned Dict__log2(uint32_t pow2) {
#if defined(__GNUC__) || defined(__clang__)
    return (unsigned)__builtin_ctz(pow2);
#else
    unsigned n = 0;
    while((pow2 >>= 1) != 0) n++;
    return n;
#endif
}

static TINYPY_INLINE uint32_t Dict__slot(uint64_t hash, uint32_t mask) {
    hash ^= hash >> 32;
    hash ^= hash >> Dict__log2(mask + 1);
    return (uint32_t)hash & mask;
}

static uint32_t Dict__next_cap(uint32_t cap) {
    if(cap >= UINT32_C(0x80000000)) c11__abort("dict is too large");
    return cap * 2;
}

// Allocate an empty index array for the given capacity. `entries` is not touched.
static bool Dict__try_alloc_indices(Dict* self, uint32_t capacity) {
    bool is_short = capacity < UINT16_MAX;
    size_t indices_size = (size_t)capacity * (is_short ? sizeof(uint16_t) : sizeof(uint32_t));
    void* indices = py_malloc(indices_size);
    if(indices == NULL) return false;
    if(c11__vector_growth_hook != NULL) c11__vector_growth_hook(indices_size); /* GC pacing */
    self->capacity = capacity;
    self->index_is_short = is_short;
    self->null_index_value = is_short ? UINT16_MAX : UINT32_MAX;
    self->indices = indices;
    memset(self->indices, -1, indices_size);
    return true;
}

static void Dict__alloc_indices(Dict* self, uint32_t capacity) {
    if(!Dict__try_alloc_indices(self, capacity)) c11__abort("dict index allocation failed");
}

static void Dict__ctor(Dict* self) {
    self->length = 0;
    self->capacity = Dict__INITIAL_CAPACITY;
    self->index_is_short = true;
    self->null_index_value = UINT16_MAX;
    self->indices = (void*)Dict__empty_indices;
    c11_vector__ctor(&self->entries, sizeof(DictEntry));
}

static void Dict__dtor(Dict* self) {
    self->length = 0;
    self->capacity = 0;
    if(self->indices != Dict__empty_indices) py_free(self->indices);
    c11_vector__dtor(&self->entries);
}

static uint32_t Dict__get_index(Dict* self, uint32_t index) {
    if(self->index_is_short) {
        uint16_t* indices = self->indices;
        return indices[index];
    } else {
        uint32_t* indices = self->indices;
        return indices[index];
    }
}

/*
 * Deleted index slots hold a tombstone (one below the empty marker), as in
 * CPython: deletion is O(1) and never has to shift a probe cluster. Lookups skip
 * tombstones, insertions reuse the first one they pass, and every rebuild
 * (growth or compaction) drops them. Entry indices always stay below it.
 */
#define Dict__dummy_index(self) ((self)->null_index_value - 1u)
static void Dict__set_index(Dict* self, uint32_t index, uint32_t value) {
    if(self->index_is_short) {
        uint16_t* indices = self->indices;
        indices[index] = (uint16_t)value;
    } else {
        uint32_t* indices = self->indices;
        indices[index] = value;
    }
}

/* Two strings are equal (pointer and length: no c11_sv aggregates, whose
 * by-value passing stalls store forwarding in hot probes). */
static TINYPY_INLINE bool Dict__str_equal(const c11_string* entry, const char* data, int size) {
    return entry->size == size && memcmp(entry->data, data, (size_t)size) == 0;
}
// Dict__probe won't raise exception for string keys
static bool Dict__probe(Dict* self,
                        py_TValue* key,
                        uint64_t* p_hash,
                        uint32_t* p_idx,
                        DictEntry** p_entry,
                        bool primitive_only) {
    const bool key_str = py_isstr(key);
    const c11_string* key_text = key_str ? tinypy_tostr(key) : NULL;
    if(key->type == tp_int) {
        // fast path: `int.__hash__` is the identity, so skip the generic dispatch
        *p_hash = (uint64_t)key->_i64;
    } else if(key_str) {
        *p_hash = c11__hash_bytes(key_text->data, key_text->size);
    } else {
        if(primitive_only) return false;
        py_i64 h_user;
        if(!py_hash(key, &h_user)) return false;
        *p_hash = (uint64_t)h_user;
    }
    uint32_t mask = self->capacity - 1;
    uint32_t idx = Dict__slot(*p_hash, mask);
    const uint32_t dummy = Dict__dummy_index(self);
    uint32_t first_dummy = UINT32_MAX;
    while(true) {
        uint32_t idx2 = Dict__get_index(self, idx);
        if(idx2 == self->null_index_value) break;
        if(idx2 == dummy) {
            if(first_dummy == UINT32_MAX) first_dummy = idx;
            idx = Dict__step(idx);
            continue;
        }
        DictEntry* entry = c11__at(DictEntry, &self->entries, idx2);
        if(entry->hash == (*p_hash)) {
            if(key->type == tp_int && entry->key.type == tp_int) {
                /* int == int never dispatches; distinct ints may share a hash */
                if(entry->key._i64 == key->_i64) {
                    *p_idx = idx;
                    *p_entry = entry;
                    return true;
                }
            } else if(key_str && py_isstr(&entry->key)) {
                if(Dict__str_equal(tinypy_tostr(&entry->key), key_text->data, key_text->size)) {
                    *p_idx = idx;
                    *p_entry = entry;
                    return true;
                }
            } else {
                if(primitive_only) return false;
                int res = py_equal(&entry->key, key);
                if(res == 1) {
                    *p_idx = idx;
                    *p_entry = entry;
                    return true;
                }
                if(res == -1) return false;  // error
            }
        }
        // try next index
        idx = Dict__step(idx);
    }
    // not found: an insertion reuses the first tombstone on the probe path
    *p_idx = first_dummy != UINT32_MAX ? first_dummy : idx;
    *p_entry = NULL;
    return true;
}

static bool Dict__try_get(Dict* self, py_TValue* key, DictEntry** out) {
    uint64_t hash;
    uint32_t idx;
    return Dict__probe(self, key, &hash, &idx, out, false);
}


bool tinypy_dict_lookup_primitive(py_Ref object, py_Ref key, DictEntry** out) {
    uint64_t hash;
    const char* data = NULL;
    int size = 0;
    if(key->type == tp_int) hash = (uint64_t)key->_i64;
    else if(key->type == tp_str) {
        const c11_string* str = tinypy_tostr(key);
        data = str->data;
        size = str->size;
        hash = c11__hash_bytes(data, size);
    } else return false;
    Dict* self = py_touserdata(object);
    const uint32_t mask = self->capacity - 1;
    const uint32_t dummy = Dict__dummy_index(self);
    uint32_t index = Dict__slot(hash, mask);
    for(;; index = Dict__step(index)) {
        const uint32_t slot = Dict__get_index(self, index);
        if(slot == self->null_index_value) { *out = NULL; return true; }
        if(slot == dummy) continue;
        DictEntry* entry = c11__at(DictEntry, &self->entries, slot);
        if(entry->hash != hash) continue;
        /* Even a primitive query can collide with a user-defined stored key.
         * Do not call __eq__ here: the ordinary lookup owns all Python effects. */
        if(entry->key.type != key->type) return false;
        const bool equal = key->type == tp_int ? entry->key._i64 == key->_i64
                                               : Dict__str_equal(tinypy_tostr(&entry->key), data, size);
        if(equal) { *out = entry; return true; }
    }
}

static void Dict__clear(Dict* self) {
    size_t indices_size = self->index_is_short ? self->capacity * sizeof(uint16_t)
                                               : self->capacity * sizeof(uint32_t);
    if(self->indices != Dict__empty_indices) memset(self->indices, -1, indices_size);
    c11_vector__clear(&self->entries);
    self->length = 0;
}

/* Squeeze deleted entries out (keeping order) and rebuild the index at `new_capacity`. */
static void Dict__rebuild(Dict* self, uint32_t new_capacity, bool reserve_more) {
    // squeeze out deleted entries in place; the old indices are discarded anyway
    if(self->length != self->entries.length) {
        int n = 0;
        for(int i = 0; i < self->entries.length; i++) {
            DictEntry* entry = c11__at(DictEntry, &self->entries, i);
            if(py_isnil(&entry->key)) continue;  // skip deleted
            if(i != n) *c11__at(DictEntry, &self->entries, n) = *entry;
            n++;
        }
        assert(n == self->length);
        self->entries.length = n;
    }

    // `entries` is already dense, so it keeps its buffer and its layout;
    // only the index array has to be rebuilt for the new capacity
    if(new_capacity == self->capacity && !reserve_more) {
        /* Compaction keeps the index width and capacity. Reuse its buffer. */
        memset(self->indices, -1, (size_t)new_capacity *
               (self->index_is_short ? sizeof(uint16_t) : sizeof(uint32_t)));
    } else {
        if(self->indices != Dict__empty_indices) py_free(self->indices);
        if(reserve_more && Dict__try_alloc_indices(self, new_capacity * 2)) {
            new_capacity *= 2;
        } else {
            Dict__alloc_indices(self, new_capacity);
        }
    }
    uint32_t mask = new_capacity - 1;
    for(int i = 0; i < self->entries.length; i++) {
        DictEntry* entry = c11__at(DictEntry, &self->entries, i);
        uint32_t idx = Dict__slot(entry->hash, mask);
        while(Dict__get_index(self, idx) != self->null_index_value) {
            idx = Dict__step(idx);  // try next index
        }
        Dict__set_index(self, idx, i);
    }
}
/* owner is the dict object: probing may run Python (__hash__/__eq__) and a
 * collection, so the write barrier comes after it, right before the store. */
static void Dict__store(PyObject* owner, Dict* self, py_TValue* key, py_TValue* val,
                        uint64_t hash, uint32_t idx, DictEntry* entry) {
    if(key->is_ptr || val->is_ptr) PyObject__write_barrier(owner);
    if(entry) {
        // update existing entry
        entry->val = *val;
        return;
    }
    // insert new entry
    if(self->indices == Dict__empty_indices) Dict__alloc_indices(self, Dict__INITIAL_CAPACITY);
    DictEntry* new_entry = c11_vector__emplace(&self->entries);
    new_entry->hash = hash;
    new_entry->key = *key;
    new_entry->val = *val;
    Dict__set_index(self, idx, self->entries.length - 1);
    self->length++;
    /*
     * Occupied index slots are at most entries.length (live entries plus the
     * tombstones of deleted ones still in `entries`), so bounding it keeps an
     * empty slot on every probe path. Grow only if live entries need it.
     */
    /* Compare the 2/5 (short) or 1/2 load limits with integer arithmetic;
     * a floating-point division on every insertion is unnecessary. */
    const uint32_t max_entries = self->index_is_short ? self->capacity * 2 / 5 : self->capacity / 2;
    if((uint32_t)self->entries.length > max_entries) {
        bool grow = (uint32_t)self->length >
                    (self->index_is_short ? self->capacity / 5 : self->capacity / 4);
        /* Bound speculative memory and avoid it for tombstone-heavy dicts. */
        bool reserve_more = grow && self->length == self->entries.length &&
                            self->capacity >= Dict__LARGE_CAPACITY &&
                            self->capacity <= Dict__MAX_RESERVE_CAPACITY;
        uint32_t capacity = grow ? Dict__next_cap(self->capacity) : self->capacity;
        Dict__rebuild(self, capacity, reserve_more);
    }
}

static bool Dict__set(PyObject* owner, Dict* self, py_TValue* key, py_TValue* val) {
    uint64_t hash;
    uint32_t idx;
    DictEntry* entry;
    if(!Dict__probe(self, key, &hash, &idx, &entry, false)) return false;
    Dict__store(owner, self, key, val, hash, idx, entry);
    return true;
}

static void Dict__erase(Dict* self, uint32_t idx, DictEntry* entry) {
    // found the entry, delete and return it
    py_assign(py_retval(), &entry->val);
    /* A tombstone is needed only if a later probe may cross this slot. At
     * the end of a cluster, empty it and any preceding tombstones instead.
     * Each tombstone is cleared at most once, without shifting live entries. */
    const uint32_t mask = self->capacity - 1;
    if(Dict__get_index(self, Dict__step(idx)) == self->null_index_value) {
        Dict__set_index(self, idx, self->null_index_value);
        idx = (idx - 1) & mask;
        while(Dict__get_index(self, idx) == Dict__dummy_index(self)) {
            Dict__set_index(self, idx, self->null_index_value);
            idx = (idx - 1) & mask;
        }
    } else {
        Dict__set_index(self, idx, Dict__dummy_index(self));
    }
    py_newnil(&entry->key);
    py_newnil(&entry->val);
    self->length--;

    // compact entries (and drop tombstones) when most of them are deleted
    if(self->length == 0) {
        /* Cluster-tail cleanup has removed every index tombstone. Retain the
         * buffers without scanning a potentially large, already empty table. */
        c11_vector__clear(&self->entries);
    } else if(self->entries.length > 16 && (self->length < self->entries.length >> 1)) {
        Dict__rebuild(self, self->capacity, false);
    }
}

/// Delete an entry from the dict.
/// -1: error, 0: not found, 1: found and deleted
static int Dict__pop(Dict* self, py_Ref key) {
    uint64_t hash;
    uint32_t idx;
    DictEntry* entry;
    if(!Dict__probe(self, key, &hash, &idx, &entry, false)) return -1;
    if(!entry) return 0;
    Dict__erase(self, idx, entry);
    return 1;
}

bool tinypy_dict_setitem_primitive(py_Ref object, py_Ref key, py_Ref value) {
    Dict* self = py_touserdata(object);
    uint64_t hash;
    uint32_t idx;
    DictEntry* entry;
    if(!Dict__probe(self, key, &hash, &idx, &entry, true)) return false;
    Dict__store(object->_obj, self, key, value, hash, idx, entry);
    return true;
}

bool tinypy_dict_delitem_primitive(py_Ref object, py_Ref key) {
    Dict* self = py_touserdata(object);
    uint64_t hash;
    uint32_t idx;
    DictEntry* entry;
    if(!Dict__probe(self, key, &hash, &idx, &entry, true) || entry == NULL) return false;
    Dict__erase(self, idx, entry);
    return true;
}

static void DictIterator__ctor(DictIterator* self, Dict* dict, int mode) {
    assert(mode >= 0 && mode <= 2);
    self->dict = dict;
    self->dict_backup = *dict;  // backup the dict
    self->curr = dict->entries.data;
    self->end = self->curr;
    if(dict->entries.length != 0) self->end += dict->entries.length;
    self->mode = mode;
}

static DictEntry* DictIterator__next(DictIterator* self) {
    DictEntry* retval;
    do {
        if(self->curr == self->end) return NULL;
        retval = self->curr++;
    } while(py_isnil(&retval->key));
    return retval;
}

static bool DictIterator__modified(DictIterator* self) {
    return memcmp(self->dict, &self->dict_backup, sizeof(Dict)) != 0;
}

///////////////////////////////
static bool dict__new__(int argc, py_Ref argv) {
    py_Type cls = py_totype(argv);
    int slots = cls == tp_dict ? 0 : -1;
    Dict* ud = py_newobject(py_retval(), cls, slots, sizeof(Dict));
    Dict__ctor(ud);
    return true;
}

void tinypy_dict_reserve(py_Ref object, int count) {
    Dict* self = py_touserdata(object);
    if(count <= 0 || self->length != 0 || self->entries.length != 0) return;
    /* A literal already knows its pair count. Reserve exactly that many;
     * insertion into a dict of unknown size still starts with four entries. */
    if(count > self->entries.capacity) {
        self->entries.data = py_realloc(self->entries.data, (size_t)count * sizeof(DictEntry));
        if(self->entries.data == NULL) c11__abort("dict entries allocation failed");
        if(c11__vector_growth_hook != NULL)
            c11__vector_growth_hook((size_t)(count - self->entries.capacity) * sizeof(DictEntry));
        self->entries.capacity = count;
    }
    /* Index slots for `count` keys under the short load limit (2/5). */
    uint32_t capacity = Dict__INITIAL_CAPACITY;
    while((uint32_t)count > capacity * 2 / 5 && capacity < (UINT32_C(1) << 15)) capacity *= 2;
    if(capacity != self->capacity) {
        if(self->indices != Dict__empty_indices) py_free(self->indices);
        Dict__alloc_indices(self, capacity);
    }
}

void py_newdict(py_OutRef out) {
    Dict* ud = py_newobject(out, tp_dict, 0, sizeof(Dict));
    Dict__ctor(ud);
}

/* One (key, value) element of an iterable passed to dict() / update(): any
 * iterable of two values. `pair` is a stack slot. */
static bool dict_set_pair(py_Ref self, py_StackRef pair, int index) {
    if(!py_istuple(pair) && !py_islist(pair)) {
        if(!py_tpcall(tp_list, 1, pair)) return false;
        *pair = *py_retval();
    }
    const int length = py_istuple(pair) ? py_tuple_len(pair) : py_list_len(pair);
    if(length != 2) {
        return ValueError("dictionary update sequence element #%d has length %d; 2 is required",
                          index,
                          length);
    }
    py_TValue key, val;
    if(py_istuple(pair)) {
        key = *py_tuple_getitem(pair, 0);
        val = *py_tuple_getitem(pair, 1);
    } else {
        tinypy_list_read(pair, 0, &key);
        tinypy_list_read(pair, 1, &val);
    }
    return py_dict_setitem(self, &key, &val);
}

/*
 * dict(source) / d.update(source) / `{**source}`: the items of a dict, or of
 * an iterable of (key, value) pairs unless `mapping_only`. Both are rooted.
 */
bool tinypy_dict_merge(py_Ref self, py_Ref source, bool mapping_only) {
    if(py_isinstance(source, tp_dict)) {
        if(self->_obj == source->_obj) return true;
        Dict* other = py_touserdata(source);
        for(int i = 0; i < other->entries.length; i++) {
            DictEntry* entry = c11__at(DictEntry, &other->entries, i);
            if(py_isnil(&entry->key)) continue;
            /* Copies: a key's __eq__ may run code that resizes `source`. */
            py_TValue key = entry->key, val = entry->val;
            if(!Dict__set(self->_obj, py_touserdata(self), &key, &val)) return false;
            other = py_touserdata(source);
        }
        return true;
    }
    /* Any other mapping: an object with keys(); its items are source[key]. */
    if(py_tpfindname(source->type, py_name("keys")) != NULL) {
        if(!py_getattr(source, py_name("keys"))) return false;
        py_StackRef keys = py_pushtmp();
        *keys = *py_retval();
        if(!py_call(keys, 0, NULL) || (*keys = *py_retval(), !py_iter(keys))) {
            py_pop();
            return false;
        }
        *keys = *py_retval();
        py_StackRef key = py_pushtmp();
        py_newnone(key);
        while(true) {
            int res = py_next(keys);
            if(res == 0) break;
            if(res > 0) {
                *key = *py_retval();
                res = py_getitem(source, key) && py_dict_setitem(self, key, py_retval()) ? 1 : -1;
            }
            if(res < 0) {
                py_shrink(2);
                return false;
            }
        }
        py_shrink(2);
        return true;
    }
    if(mapping_only) return TypeError("'%t' object is not a mapping", source->type);
    if(!py_iter(source)) return false;
    py_StackRef iter = py_pushtmp();
    *iter = *py_retval();
    py_StackRef pair = py_pushtmp();
    py_newnone(pair);
    for(int index = 0;; index++) {
        int res = py_next(iter);
        if(res == 0) break;
        if(res == -1) {
            py_shrink(2);
            return false;
        }
        *pair = *py_retval();
        if(!dict_set_pair(self, pair, index)) {
            py_shrink(2);
            return false;
        }
    }
    py_shrink(2);
    return true;
}

bool tinypy_dict__init__(int argc, py_Ref argv) {
    if(argc > 2) return TypeError("dict expected at most 1 argument, got %d", argc - 1);
    if(argc == 2 && !tinypy_dict_merge(argv, py_arg(1), false)) return false;
    py_newnone(py_retval());
    return true;
}

bool tinypy_dict__getitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    Dict* self = py_touserdata(argv);
    DictEntry* entry;
    if(!Dict__try_get(self, py_arg(1), &entry)) return false;
    if(entry) {
        *py_retval() = entry->val;
        return true;
    }
    // try __missing__
    py_Ref missing = py_tpfindmagic(argv->type, __missing__);
    if(missing) return py_call(missing, argc, argv);
    return KeyError(py_arg(1));
}

bool tinypy_dict__setitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(3);
    Dict* self = py_touserdata(argv);
    bool ok = Dict__set(argv->_obj, self, py_arg(1), py_arg(2));
    if(ok) py_newnone(py_retval());
    return ok;
}

bool tinypy_dict__delitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    Dict* self = py_touserdata(argv);
    int res = Dict__pop(self, py_arg(1));
    if(res == 1) {
        py_newnone(py_retval());
        return true;
    }
    if(res == 0) return KeyError(py_arg(1));
    return false;
}

bool tinypy_dict__contains__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    Dict* self = py_touserdata(argv);
    DictEntry* entry;
    if(!Dict__try_get(self, py_arg(1), &entry)) return false;
    py_newbool(py_retval(), entry != NULL);
    return true;
}

static bool dict__len__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    Dict* self = py_touserdata(argv);
    py_newint(py_retval(), self->length);
    return true;
}

static bool dict__repr__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    Dict* self = py_touserdata(argv);
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    c11_sbuf__write_char(&buf, '{');
    bool is_first = true;
    for(int i = 0; i < self->entries.length; i++) {
        DictEntry* entry = c11__at(DictEntry, &self->entries, i);
        if(py_isnil(&entry->key)) continue;
        if(!is_first) c11_sbuf__write_cstr(&buf, ", ");
        if(!py_repr(&entry->key)) return false;
        c11_sbuf__write_sv(&buf, py_tosv(py_retval()));
        c11_sbuf__write_cstr(&buf, ": ");
        if(!py_repr(&entry->val)) return false;
        c11_sbuf__write_sv(&buf, py_tosv(py_retval()));
        is_first = false;
    }
    c11_sbuf__write_char(&buf, '}');
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

static bool dict__eq__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    Dict* self = py_touserdata(py_arg(0));
    if(!py_isinstance(py_arg(1), tp_dict)) {
        py_newnotimplemented(py_retval());
        return true;
    }
    Dict* other = py_touserdata(py_arg(1));
    if(self->length != other->length) {
        py_newbool(py_retval(), false);
        return true;
    }
    DictIterator iter;
    DictIterator__ctor(&iter, self, 2);
    // for each self key
    while(1) {
        DictEntry* entry = DictIterator__next(&iter);
        if(!entry) break;
        DictEntry* other_entry;
        if(!Dict__try_get(other, &entry->key, &other_entry)) return false;
        if(!other_entry) {
            py_newbool(py_retval(), false);
            return true;
        }
        if(entry->hash != other_entry->hash) {
            py_newbool(py_retval(), false);
            return true;
        }
        int res = py_equal(&entry->val, &other_entry->val);
        if(res == 0) {
            py_newbool(py_retval(), false);
            return true;
        }
        if(res == -1) return false;  // error
    }
    py_newbool(py_retval(), true);
    return true;
}

/* d | other: a new dict with the items of both; d |= other updates d. */
static bool dict__or__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!py_isinstance(py_arg(1), tp_dict)) {
        py_newnotimplemented(py_retval());
        return true;
    }
    py_StackRef out = py_pushtmp();
    py_newdict(out);
    bool ok = tinypy_dict_merge(out, py_arg(0), true) && tinypy_dict_merge(out, py_arg(1), true);
    if(ok) py_assign(py_retval(), out);
    py_pop();
    return ok;
}

static bool dict__ior__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!tinypy_dict_merge(py_arg(0), py_arg(1), false)) return false;
    py_assign(py_retval(), py_arg(0));
    return true;
}

static bool dict__ne__(int argc, py_Ref argv) {
    if(!dict__eq__(argc, argv)) return false;
    if(py_isbool(py_retval())) {
        bool res = py_tobool(py_retval());
        py_newbool(py_retval(), !res);
    }
    return true;
}

static bool dict_clear(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    Dict* self = py_touserdata(argv);
    Dict__clear(self);
    py_newnone(py_retval());
    return true;
}

static bool dict_copy(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    Dict* self = py_touserdata(argv);
    Dict* new_dict = py_newobject(py_retval(), tp_dict, 0, sizeof(Dict));
    if(self->length == 0) {
        Dict__ctor(new_dict);
        return true;
    }
    new_dict->length = self->length;
    new_dict->capacity = self->capacity;
    new_dict->null_index_value = self->null_index_value;
    new_dict->index_is_short = self->index_is_short;
    // copy entries
    new_dict->entries = c11_vector__copy(&self->entries);
    // copy indices
    size_t indices_size = self->index_is_short ? self->capacity * sizeof(uint16_t)
                                               : self->capacity * sizeof(uint32_t);
    new_dict->indices = py_malloc(indices_size);
    if(new_dict->indices == NULL) c11__abort("dict index allocation failed");
    if(c11__vector_growth_hook != NULL) c11__vector_growth_hook(indices_size); /* GC pacing */
    memcpy(new_dict->indices, self->indices, indices_size);
    return true;
}

bool tinypy_dict_update(int argc, py_Ref argv) {
    if(argc > 2) return TypeError("update expected at most 1 argument, got %d", argc - 1);
    if(argc == 2 && !tinypy_dict_merge(argv, py_arg(1), false)) return false;
    py_newnone(py_retval());
    return true;
}

static bool dict_get(int argc, py_Ref argv) {
    Dict* self = py_touserdata(argv);
    if(argc > 3) return TypeError("get() takes at most 3 arguments (%d given)", argc);
    py_Ref default_val = argc == 3 ? py_arg(2) : py_None();
    DictEntry* entry;
    if(!Dict__try_get(self, py_arg(1), &entry)) return false;
    *py_retval() = entry ? entry->val : *default_val;
    return true;
}

static bool dict_pop(int argc, py_Ref argv) {
    Dict* self = py_touserdata(argv);
    if(argc < 2 || argc > 3) return TypeError("pop() takes 1 or 2 arguments (%d given)", argc - 1);
    py_Ref default_val = argc == 3 ? py_arg(2) : py_None();
    int res = Dict__pop(self, py_arg(1));
    if(res == -1) return false;
    if(res == 0) {
        if(argc == 2) return KeyError(py_arg(1));
        py_assign(py_retval(), default_val);
    }
    return true;
}

static bool dict_setdefault(int argc, py_Ref argv) {
    // setdefault(key, default=None)
    if(argc < 2 || argc > 3) return TypeError("setdefault() takes 1 or 2 arguments (%d given)", argc - 1);
    Dict* self = py_touserdata(argv);
    DictEntry* entry;
    if(!Dict__try_get(self, py_arg(1), &entry)) return false;
    if(entry != NULL) {
        *py_retval() = entry->val;
        return true;
    }
    py_Ref value = argc == 3 ? py_arg(2) : py_None();
    if(!py_dict_setitem(argv, py_arg(1), value)) return false;
    py_assign(py_retval(), value);
    return true;
}

static bool dict_popitem(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    Dict* self = py_touserdata(argv);
    for(int i = self->entries.length - 1; i >= 0; i--) {
        DictEntry* entry = c11__at(DictEntry, &self->entries, i);
        if(py_isnil(&entry->key)) continue;
        py_Ref p = py_newtuple(py_pushtmp(), 2);
        p[0] = entry->key;
        p[1] = entry->val;
        int res = Dict__pop(self, &p[0]);
        c11__rtassert(res == 1);
        py_assign(py_retval(), py_peek(-1));
        py_pop();
        return true;
    }
    return KeyError(py_None());
}

bool tinypy_dict_keys(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    Dict* self = py_touserdata(argv);
    DictIterator* ud = py_newobject(py_retval(), tp_dict_iterator, 1, sizeof(DictIterator));
    DictIterator__ctor(ud, self, 0);
    py_setslot(py_retval(), 0, argv);  // keep a reference to the dict
    return true;
}

bool tinypy_dict_values(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    Dict* self = py_touserdata(argv);
    DictIterator* ud = py_newobject(py_retval(), tp_dict_iterator, 1, sizeof(DictIterator));
    DictIterator__ctor(ud, self, 1);
    py_setslot(py_retval(), 0, argv);  // keep a reference to the dict
    return true;
}

bool tinypy_dict_items(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    Dict* self = py_touserdata(argv);
    DictIterator* ud = py_newobject(py_retval(), tp_dict_iterator, 1, sizeof(DictIterator));
    DictIterator__ctor(ud, self, 2);
    py_setslot(py_retval(), 0, argv);  // keep a reference to the dict
    return true;
}

py_Type tinypy_dict__register() {
    py_Type type = tinypy_newtype("dict", tp_object, NULL, (void (*)(void*))Dict__dtor, false, false);

    py_bindmagic(type, __new__, dict__new__);
    py_bindmagic(type, __init__, tinypy_dict__init__);
    py_bindmagic(type, __getitem__, tinypy_dict__getitem__);
    py_bindmagic(type, __setitem__, tinypy_dict__setitem__);
    py_bindmagic(type, __delitem__, tinypy_dict__delitem__);
    py_bindmagic(type, __contains__, tinypy_dict__contains__);
    py_bindmagic(type, __len__, dict__len__);
    py_bindmagic(type, __repr__, dict__repr__);
    py_bindmagic(type, __eq__, dict__eq__);
    py_bindmagic(type, __ne__, dict__ne__);
    py_bindmagic(type, __or__, dict__or__);
    py_bindmagic(type, __ior__, dict__ior__);
    py_bindmagic(type, __iter__, tinypy_dict_keys);

    py_bindmethod(type, "clear", dict_clear);
    py_bindmethod(type, "copy", dict_copy);
    py_bindmethod(type, "update", tinypy_dict_update);
    py_bindmethod(type, "get", dict_get);
    py_bindmethod(type, "pop", dict_pop);
    py_bindmethod(type, "setdefault", dict_setdefault);
    py_bindmethod(type, "popitem", dict_popitem);
    py_bindmethod(type, "keys", tinypy_dict_keys);
    py_bindmethod(type, "values", tinypy_dict_values);
    py_bindmethod(type, "items", tinypy_dict_items);

    py_setdict(py_tpobject(type), __hash__, py_None());
    return type;
}

//////////////////////////
TINYPY_DEFINE_NEXT_WRAPPER(dict_items)

int dict_items__iternext(py_Ref self) {
    DictIterator* iter = py_touserdata(self);
    if(DictIterator__modified(iter)) {
        RuntimeError("dictionary modified during iteration");
        return -1;
    }
    DictEntry* entry = (DictIterator__next(iter));
    if(entry) {
        switch(iter->mode) {
            case 0:  // keys
                py_assign(py_retval(), &entry->key);
                return 1;
            case 1:  // values
                py_assign(py_retval(), &entry->val);
                return 1;
            case 2:  // items
            {
                py_Ref p = py_newtuple(py_retval(), 2);
                p[0] = entry->key;
                p[1] = entry->val;
                return 1;
            }
            default: c11__unreachable();
        }
    }
    py_newnil(py_retval());
    return 0;
}

int dict_items__iternext2(py_Ref self, py_Ref out) {
    DictIterator* iter = py_touserdata(self);
    if(iter->mode != 2) return -2;
    if(DictIterator__modified(iter)) {
        RuntimeError("dictionary modified during iteration");
        return -1;
    }
    DictEntry* entry = DictIterator__next(iter);
    if(entry == NULL) return 0;
    out[0] = entry->key;
    out[1] = entry->val;
    return 1;
}

bool dict_items__len__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    DictIterator* iter = py_touserdata(py_arg(0));
    py_newint(py_retval(), iter->dict->length);
    return true;
}

/* What keys(), values() and items() return iterates once, but it also answers
 * as the view it stands for: membership, and the set operations, computed on
 * a set of the dict's current keys or items (the object itself is not
 * consumed by them). */
static bool dict_view_as_set(py_Ref view, py_OutRef out) {
    if(view->type != tp_dict_iterator) {
        py_assign(out, view);
        return true;
    }
    DictIterator* iter = py_touserdata(view);
    py_Ref set_type = py_getbuiltin(py_name("set"));
    if(set_type == NULL || set_type->type != tp_type) return RuntimeError("set is not available");
    py_StackRef fresh = py_pushtmp();
    DictIterator* ud = py_newobject(fresh, tp_dict_iterator, 1, sizeof(DictIterator));
    iter = py_touserdata(view);
    DictIterator__ctor(ud, iter->dict, iter->mode);
    py_setslot(fresh, 0, py_getslot(view, 0));
    bool ok = py_tpcall(py_totype(set_type), 1, fresh);
    if(ok) py_assign(out, py_retval());
    py_pop();
    return ok;
}

static bool dict_view_binary(py_Ref argv, py_Name op, py_Name rop) {
    py_StackRef sides = py_pushtmp();
    py_newnone(sides);
    py_newnone(py_pushtmp());
    bool ok = dict_view_as_set(&argv[0], &sides[0]) && dict_view_as_set(&argv[1], &sides[1]) &&
              py_binaryop(&sides[0], &sides[1], op, rop);
    py_shrink(2);
    return ok;
}

static bool dict_view__and__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return dict_view_binary(argv, __and__, __rand__); }
static bool dict_view__or__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return dict_view_binary(argv, __or__, __ror__); }
static bool dict_view__sub__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return dict_view_binary(argv, __sub__, __rsub__); }
static bool dict_view__xor__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return dict_view_binary(argv, __xor__, __rxor__); }
static bool dict_view__le__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return dict_view_binary(argv, __le__, __ge__); }
static bool dict_view__ge__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return dict_view_binary(argv, __ge__, __le__); }
static bool dict_view__lt__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return dict_view_binary(argv, __lt__, __gt__); }
static bool dict_view__gt__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return dict_view_binary(argv, __gt__, __lt__); }
static bool dict_view__eq__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return dict_view_binary(argv, __eq__, __eq__); }
static bool dict_view__ne__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return dict_view_binary(argv, __ne__, __ne__); }

static bool dict_view__contains__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    DictIterator* iter = py_touserdata(argv);
    py_Ref dict = py_getslot(argv, 0);
    if(iter->mode == 0) {
        int found = py_dict_getitem(dict, py_arg(1));
        if(found < 0) return false;
        py_newbool(py_retval(), found == 1);
        return true;
    }
    if(iter->mode == 2) {
        /* (key, value): the dict has the key with an equal value */
        if(!py_istuple(py_arg(1)) || py_tuple_len(py_arg(1)) != 2) {
            py_newbool(py_retval(), false);
            return true;
        }
        int found = py_dict_getitem(dict, py_tuple_getitem(py_arg(1), 0));
        if(found < 0) return false;
        if(found == 1) {
            py_StackRef value = py_pushtmp();
            *value = *py_retval();
            found = py_equal(value, py_tuple_getitem(py_arg(1), 1));
            py_pop();
            if(found < 0) return false;
        }
        py_newbool(py_retval(), found == 1);
        return true;
    }
    /* values: a scan of the dict as it is now */
    Dict* self = py_touserdata(dict);
    for(int i = 0; i < self->entries.length; i++) {
        DictEntry* entry = c11__at(DictEntry, &self->entries, i);
        if(py_isnil(&entry->key)) continue;
        py_TValue value = entry->val;
        int equal = py_equal(&value, py_arg(1));
        if(equal < 0) return false;
        if(equal) {
            py_newbool(py_retval(), true);
            return true;
        }
        self = py_touserdata(dict);
    }
    py_newbool(py_retval(), false);
    return true;
}

py_Type tinypy_dict_items__register() {
    py_Type type = tinypy_newtype("dict_iterator", tp_object, NULL, NULL, false, true);
    py_bindmagic(type, __and__, dict_view__and__);
    py_bindmagic(type, __or__, dict_view__or__);
    py_bindmagic(type, __sub__, dict_view__sub__);
    py_bindmagic(type, __xor__, dict_view__xor__);
    py_bindmagic(type, __le__, dict_view__le__);
    py_bindmagic(type, __ge__, dict_view__ge__);
    py_bindmagic(type, __lt__, dict_view__lt__);
    py_bindmagic(type, __gt__, dict_view__gt__);
    py_bindmagic(type, __eq__, dict_view__eq__);
    py_bindmagic(type, __ne__, dict_view__ne__);
    py_bindmagic(type, __contains__, dict_view__contains__);
    py_bindmagic(type, __iter__, tinypy_wrapper__self);
    py_bindmagic(type, __next__, dict_items__next__);
    py_bindmagic(type, __len__, dict_items__len__);
    return type;
}

//////////////////////////

int py_dict_getitem(py_Ref self, py_Ref key) {
    assert(py_isinstance(self, tp_dict)); /* a subclass: its native storage */
    Dict* ud = py_touserdata(self);
    DictEntry* entry;
    if(!Dict__try_get(ud, key, &entry)) return -1;
    if(entry) {
        py_assign(py_retval(), &entry->val);
        return 1;
    }
    return 0;
}

bool py_dict_setitem(py_Ref self, py_Ref key, py_Ref val) {
    assert(py_isinstance(self, tp_dict)); /* a subclass: its native storage */
    Dict* ud = py_touserdata(self);
    return Dict__set(self->_obj, ud, key, val);
}

int py_dict_delitem(py_Ref self, py_Ref key) {
    assert(py_isinstance(self, tp_dict)); /* a subclass: its native storage */
    Dict* ud = py_touserdata(self);
    return Dict__pop(ud, key);
}

int py_dict_getitem_by_str(py_Ref self, const char* key) {
    py_Ref tmp = py_pushtmp();
    py_newstr(tmp, key);
    int res = py_dict_getitem(self, tmp);
    py_pop();
    return res;
}

bool py_dict_setitem_by_str(py_Ref self, const char* key, py_Ref val) {
    py_Ref tmp = py_pushtmp();
    py_newstr(tmp, key);
    bool res = py_dict_setitem(self, tmp, val);
    py_pop();
    return res;
}

int py_dict_delitem_by_str(py_Ref self, const char* key) {
    py_Ref tmp = py_pushtmp();
    py_newstr(tmp, key);
    int res = py_dict_delitem(self, tmp);
    py_pop();
    return res;
}

int py_dict_getitem_by_int(py_Ref self, py_i64 key) {
    py_TValue tmp;
    py_newint(&tmp, key);
    return py_dict_getitem(self, &tmp);
}

bool py_dict_setitem_by_int(py_Ref self, py_i64 key, py_Ref val) {
    py_TValue tmp;
    py_newint(&tmp, key);
    return py_dict_setitem(self, &tmp, val);
}

int py_dict_delitem_by_int(py_Ref self, py_i64 key) {
    py_TValue tmp;
    py_newint(&tmp, key);
    return py_dict_delitem(self, &tmp);
}

int py_dict_len(py_Ref self) {
    assert(py_isinstance(self, tp_dict)); /* a subclass: its native storage */
    Dict* ud = py_touserdata(self);
    return ud->length;
}

bool py_dict_apply(py_Ref self, bool (*f)(py_Ref, py_Ref, void*), void* ctx) {
    Dict* ud = py_touserdata(self);
    for(int i = 0; i < ud->entries.length; i++) {
        DictEntry* entry = c11__at(DictEntry, &ud->entries, i);
        if(py_isnil(&entry->key)) continue;
        if(!f(&entry->key, &entry->val, ctx)) return false;
    }
    return true;
}

#undef Dict__step
