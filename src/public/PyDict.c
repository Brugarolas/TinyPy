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
/*
 * The storage of a dict, by the keys it has held at once:
 *
 *   none   nothing: the index is a shared read-only table, all empty.
 *   one    a block with that entry (40 bytes). The index is still a shared
 *          read-only table: one of the eight that hold entry 0 in one slot.
 *   2-4    one block with an index of 16 slots and four entries (192 bytes).
 *   more   an index and an entries buffer of their own, each growing by
 *          doubling; so is a literal, which knows how many pairs it has.
 *
 * A program with many dicts has most of them empty or with one key (the
 * children of a trie node, a sparse record): primes keeps 607,000, of which
 * 319,000 are empty and 180,000 hold one key. Four entries for the first key
 * (160 bytes, and 16 of index) left it 29 MB of entries never used. Fewer
 * entries in the first buffer would be paid by every dict that goes on
 * growing, with a reallocation a step (a dict of three keys built by stores:
 * 22 % more instructions with buffers of 1, 2 and 4 entries); these shapes
 * ask the allocator for no more blocks than an index and a buffer of four did
 * (one fewer for a single key).
 *
 * The shared tables keep the usual capacity and sentinels, so every lookup
 * works on them without a branch. Nothing may write one: a dict has a shared
 * table exactly when its entries buffer has room for at most one entry, and
 * then that buffer is full (entries.length == entries.capacity), which is
 * what sends native code's inline insertion to Dict__store.
 */
#define DictE UINT16_MAX
static const uint16_t Dict__shared_indices[1 + Dict__INITIAL_CAPACITY][Dict__INITIAL_CAPACITY] = {
    {DictE, DictE, DictE, DictE, DictE, DictE, DictE, DictE},
    {0, DictE, DictE, DictE, DictE, DictE, DictE, DictE},
    {DictE, 0, DictE, DictE, DictE, DictE, DictE, DictE},
    {DictE, DictE, 0, DictE, DictE, DictE, DictE, DictE},
    {DictE, DictE, DictE, 0, DictE, DictE, DictE, DictE},
    {DictE, DictE, DictE, DictE, 0, DictE, DictE, DictE},
    {DictE, DictE, DictE, DictE, DictE, 0, DictE, DictE},
    {DictE, DictE, DictE, DictE, DictE, DictE, 0, DictE},
    {DictE, DictE, DictE, DictE, DictE, DictE, DictE, 0},
};
#undef DictE
#define Dict__empty_indices ((void*)Dict__shared_indices[0])
/* The table whose slot `slot` holds entry 0. */
#define Dict__single_indices(slot) ((void*)Dict__shared_indices[1 + (slot)])
/* The joined block: an index of Dict__JOINED_SLOTS slots, then its entries.
 * Sixteen slots hold up to six entries under the 2/5 load limit, so the
 * entries fill up first and the block is left before its index is rebuilt. */
#define Dict__JOINED_SLOTS 16u
#define Dict__JOINED_ENTRIES 4
#define Dict__JOINED_INDEX_BYTES (Dict__JOINED_SLOTS * sizeof(uint16_t))
#define Dict__JOINED_BYTES (Dict__JOINED_INDEX_BYTES + Dict__JOINED_ENTRIES * sizeof(DictEntry))

/* The index is one of the shared read-only tables. */
static TINYPY_INLINE bool Dict__index_is_shared(const Dict* self) {
    const bool shared = self->entries.capacity <= 1;
    assert(shared == ((const char*)self->indices >= (const char*)Dict__shared_indices &&
                      (const char*)self->indices < (const char*)Dict__shared_indices + sizeof(Dict__shared_indices)));
    assert(!shared || self->entries.length == self->entries.capacity);
    return shared;
}

/* Every block of a dict or a set is allocated and freed here. Where asserts
 * are compiled in they are counted: gc.stats()['dict_blocks'], for tests that
 * look for leaks (a block no change of shape and no destructor frees). */
#ifndef NDEBUG
long tinypy__dict_blocks;
#define Dict__COUNT_BLOCKS(n) (tinypy__dict_blocks += (n))
#else
#define Dict__COUNT_BLOCKS(n) ((void)0)
#endif

static TINYPY_INLINE void* Dict__malloc(size_t bytes) {
    void* p = py_malloc(bytes);
    if(p != NULL) Dict__COUNT_BLOCKS(1);
    return p;
}

static TINYPY_INLINE void Dict__free(void* p) {
    if(p == NULL) return;
    Dict__COUNT_BLOCKS(-1);
    py_free(p);
}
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
    void* indices = Dict__malloc(indices_size);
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
    self->joined = false;
    self->null_index_value = UINT16_MAX;
    self->indices = Dict__empty_indices;
    c11_vector__ctor(&self->entries, sizeof(DictEntry));
}

static void Dict__dtor(Dict* self) {
    self->length = 0;
    self->capacity = 0;
    if(self->joined) {
        Dict__free(self->indices); /* the entries are in the same block */
        self->joined = false;
    } else {
        if(!Dict__index_is_shared(self)) Dict__free(self->indices);
        Dict__free(self->entries.data);
    }
    c11_vector__ctor(&self->entries, sizeof(DictEntry));
}

/* Exactly `capacity` entries of room, in a buffer of the entries' own.
 * c11_vector__reserve() never gives fewer than four. */
static void Dict__reserve_entries(Dict* self, int capacity) {
    assert(!self->joined);
    if(capacity <= self->entries.capacity) return;
    if(self->entries.data == NULL) Dict__COUNT_BLOCKS(1);
    self->entries.data = py_realloc(self->entries.data, (size_t)capacity * sizeof(DictEntry));
    if(self->entries.data == NULL) c11__abort("dict entries allocation failed");
    if(c11__vector_growth_hook != NULL) /* GC pacing */
        c11__vector_growth_hook((size_t)(capacity - self->entries.capacity) * sizeof(DictEntry));
    self->entries.capacity = capacity;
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

/* A dict with a shared index loses its only key: the index is the empty table
 * again. The entry stays in `entries` as a deleted one (nil key), so the
 * buffer is still full, and the next key takes its place (Dict__store). */
static void Dict__drop_single(Dict* self) {
    assert(Dict__index_is_shared(self));
    if(self->entries.length != 0) {
        DictEntry* entry = c11__at(DictEntry, &self->entries, 0);
        py_newnil(&entry->key);
        py_newnil(&entry->val);
    }
    self->indices = Dict__empty_indices;
    self->length = 0;
}

static void Dict__clear(Dict* self) {
    if(Dict__index_is_shared(self)) {
        Dict__drop_single(self);
        return;
    }
    size_t indices_size = self->index_is_short ? self->capacity * sizeof(uint16_t)
                                               : self->capacity * sizeof(uint32_t);
    memset(self->indices, -1, indices_size);
    c11_vector__clear(&self->entries);
    self->length = 0;
}

/* Squeeze deleted entries out (keeping order) and rebuild the index at `new_capacity`. */
static void Dict__rebuild(Dict* self, uint32_t new_capacity, bool reserve_more) {
    /* Only a dict with an index of its own: the smaller shapes never reach
     * the load limit, and they hold too few entries to be compacted. */
    assert(!self->joined && !Dict__index_is_shared(self));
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
        Dict__free(self->indices);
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
/* The first key of a dict without storage, or of one that lost its only key:
 * entry 0, and the shared table that has it in the key's slot. */
static void Dict__store_single(Dict* self, py_TValue* key, py_TValue* val, uint64_t hash) {
    assert(self->capacity == Dict__INITIAL_CAPACITY && self->length == 0);
    if(self->entries.capacity == 0) Dict__reserve_entries(self, 1);
    DictEntry* entry = c11__at(DictEntry, &self->entries, 0);
    entry->hash = hash;
    entry->key = *key;
    entry->val = *val;
    self->entries.length = 1;
    self->indices = Dict__single_indices(Dict__slot(hash, Dict__INITIAL_CAPACITY - 1));
    self->length = 1;
}

/* The second key of a dict: its entry moves to a joined block, where the new
 * one follows it. Returns the index slot for the new key, whose hash is `hash`. */
static uint32_t Dict__join(Dict* self, uint64_t hash) {
    assert(self->length == 1 && self->entries.length == 1 && self->entries.capacity == 1);
    char* block = Dict__malloc(Dict__JOINED_BYTES);
    if(block == NULL) c11__abort("dict allocation failed");
    DictEntry* entries = (DictEntry*)(block + Dict__JOINED_INDEX_BYTES);
    entries[0] = *c11__at(DictEntry, &self->entries, 0);
    Dict__free(self->entries.data);
    if(c11__vector_growth_hook != NULL) c11__vector_growth_hook(Dict__JOINED_BYTES - sizeof(DictEntry)); /* GC pacing */
    uint16_t* indices = (uint16_t*)block;
    memset(indices, -1, Dict__JOINED_INDEX_BYTES);
    const uint32_t mask = Dict__JOINED_SLOTS - 1;
    const uint32_t first = Dict__slot(entries[0].hash, mask);
    indices[first] = 0;
    uint32_t idx = Dict__slot(hash, mask);
    if(idx == first) idx = Dict__step(idx);
    self->capacity = Dict__JOINED_SLOTS;
    self->indices = indices;
    self->entries.data = entries;
    self->entries.capacity = Dict__JOINED_ENTRIES;
    self->joined = true;
    return idx;
}

/* Room for one more entry in a dict with an index that is not shared. A
 * joined block is left for an index and an entries buffer of their own. */
static void Dict__grow_entries(Dict* self) {
    const int capacity = c11_vector__nextcap(&self->entries);
    if(!self->joined) {
        Dict__reserve_entries(self, capacity);
        return;
    }
    char* block = self->indices;
    DictEntry* entries = Dict__malloc((size_t)capacity * sizeof(DictEntry));
    void* indices = Dict__malloc(Dict__JOINED_INDEX_BYTES);
    if(entries == NULL || indices == NULL) c11__abort("dict allocation failed");
    memcpy(entries, self->entries.data, (size_t)self->entries.length * sizeof(DictEntry));
    memcpy(indices, block, Dict__JOINED_INDEX_BYTES);
    Dict__free(block);
    if(c11__vector_growth_hook != NULL) /* GC pacing */
        c11__vector_growth_hook((size_t)(capacity - Dict__JOINED_ENTRIES) * sizeof(DictEntry));
    self->indices = indices;
    self->entries.data = entries;
    self->entries.capacity = capacity;
    self->joined = false;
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
    if(Dict__index_is_shared(self)) {
        if(self->length == 0) {
            Dict__store_single(self, key, val, hash);
            return;
        }
        idx = Dict__join(self, hash);
    } else if(self->entries.length == self->entries.capacity) {
        Dict__grow_entries(self);
    }
    DictEntry* new_entry = c11__at(DictEntry, &self->entries, self->entries.length++);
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
    if(Dict__index_is_shared(self)) {
        Dict__drop_single(self);
        return;
    }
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

/* dst (raw memory) becomes a copy of src, which is not empty: the same
 * entries, deleted ones included, in storage of the same shape. */
static void Dict__copy(Dict* dst, const Dict* src) {
    assert(src->length != 0);
    *dst = *src;
    if(src->joined) {
        char* block = Dict__malloc(Dict__JOINED_BYTES);
        if(block == NULL) c11__abort("dict allocation failed");
        if(c11__vector_growth_hook != NULL) c11__vector_growth_hook(Dict__JOINED_BYTES); /* GC pacing */
        memcpy(block, src->indices, Dict__JOINED_INDEX_BYTES + (size_t)src->entries.length * sizeof(DictEntry));
        dst->indices = block;
        dst->entries.data = block + Dict__JOINED_INDEX_BYTES;
        return;
    }
    c11_vector__ctor(&dst->entries, sizeof(DictEntry));
    Dict__reserve_entries(dst, src->entries.capacity);
    memcpy(dst->entries.data, src->entries.data, (size_t)src->entries.length * sizeof(DictEntry));
    dst->entries.length = src->entries.length;
    if(Dict__index_is_shared(src)) return; /* the same read-only table */
    const size_t indices_size = (size_t)src->capacity * (src->index_is_short ? sizeof(uint16_t) : sizeof(uint32_t));
    dst->indices = Dict__malloc(indices_size);
    if(dst->indices == NULL) c11__abort("dict index allocation failed");
    if(c11__vector_growth_hook != NULL) c11__vector_growth_hook(indices_size); /* GC pacing */
    memcpy(dst->indices, src->indices, indices_size);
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
    /* One pair: the first store gives it the storage of a single key. */
    if(count <= 1 || self->length != 0 || self->entries.length != 0 || self->joined) return;
    /* A literal already knows its pair count. Reserve exactly that many, and
     * an index of its own (the entries buffer has room, so the index must be
     * one that can be written). */
    const bool shared = Dict__index_is_shared(self);
    Dict__reserve_entries(self, count);
    /* Index slots for `count` keys under the short load limit (2/5). */
    uint32_t capacity = Dict__INITIAL_CAPACITY;
    while((uint32_t)count > capacity * 2 / 5 && capacity < (UINT32_C(1) << 15)) capacity *= 2;
    if(shared || capacity != self->capacity) {
        if(!shared) Dict__free(self->indices);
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
    Dict__copy(new_dict, self);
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
static bool set_build(py_Ref out, py_Type cls, py_Ref iterable);

static bool dict_view_as_set(py_Ref view, py_OutRef out) {
    if(view->type != tp_dict_iterator) {
        py_assign(out, view);
        return true;
    }
    DictIterator* iter = py_touserdata(view);
    py_StackRef fresh = py_pushtmp();
    DictIterator* ud = py_newobject(fresh, tp_dict_iterator, 1, sizeof(DictIterator));
    iter = py_touserdata(view);
    DictIterator__ctor(ud, iter->dict, iter->mode);
    py_setslot(fresh, 0, py_getslot(view, 0));
    py_StackRef made = py_pushtmp();
    bool ok = set_build(made, tp_set, fresh);
    if(ok) py_assign(out, made);
    py_shrink(2);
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

/* ------------------------------------------------------------------------- */
/* set and frozenset                                                          */
/*
 * A set is the keys of a Dict payload (the values stay None): the hashing,
 * probing, ordering and iteration are the dictionary's. Elements keep their
 * insertion order. Instances of the two types have no namespace; those of a
 * class derived from them do (as list's).
 */

static bool set_is(py_Ref v) {
    if(v->type == tp_set || v->type == tp_frozenset) return true;
    return v->is_ptr && (py_isinstance(v, tp_set) || py_isinstance(v, tp_frozenset));
}

/* The builtin type a result takes after `v`: set, or frozenset. */
static py_Type set_kind(py_Ref v) {
    return v->type == tp_set ? tp_set : py_isinstance(v, tp_frozenset) ? tp_frozenset : tp_set;
}

static Dict* set_alloc(py_OutRef out, py_Type cls) {
    const int slots = cls == tp_set || cls == tp_frozenset ? 0 : -1;
    Dict* ud = py_newobject(out, cls, slots, sizeof(Dict));
    Dict__ctor(ud);
    return ud;
}

void tinypy_set_new(py_OutRef out) { set_alloc(out, tp_set); }

/* Adds `key` (rooted by the caller) to the set in `set`, a stack slot. */
bool tinypy_set_add(py_Ref set, py_Ref key) {
    return Dict__set(set->_obj, py_touserdata(set), key, py_None());
}

/* 1 / 0 / -1 (error): is `key` in the set? */
static int set_has(py_Ref set, py_Ref key) {
    DictEntry* entry;
    if(!Dict__try_get(py_touserdata(set), key, &entry)) return -1;
    return entry != NULL;
}

/* The elements of `source` (any set or dict: its keys) are added to `set`.
 * Both are stack slots; the keys' __hash__ / __eq__ may run meanwhile. */
static bool set_add_keys(py_Ref set, py_Ref source) {
    py_StackRef key = py_pushtmp();
    for(int i = 0;; i++) {
        Dict* from = py_touserdata(source);
        if(i >= from->entries.length) break;
        const DictEntry* entry = c11__at(DictEntry, &from->entries, i);
        if(py_isnil(&entry->key)) continue;
        *key = entry->key;
        if(!tinypy_set_add(set, key)) {
            py_pop();
            return false;
        }
    }
    py_pop();
    return true;
}

/* The elements of any iterable are added to `set` (a stack slot). */
static bool set_extend(py_Ref set, py_Ref iterable) {
    if(set_is(iterable) || iterable->type == tp_dict) {
        py_StackRef source = py_pushtmp();
        *source = *iterable;
        const bool ok = set_add_keys(set, source);
        py_pop();
        return ok;
    }
    if(iterable->type == tp_list || iterable->type == tp_tuple) {
        /* by index (a list keeps its representation: no py_list_data) */
        py_StackRef source = py_pushtmp();
        *source = *iterable;
        py_StackRef key = py_pushtmp();
        const bool is_list = source->type == tp_list;
        for(int i = 0; i < (is_list ? py_list_len(source) : py_tuple_len(source)); i++) {
            if(is_list) tinypy_list_read(source, i, key);
            else *key = *py_tuple_getitem(source, i);
            if(!tinypy_set_add(set, key)) {
                py_shrink(2);
                return false;
            }
        }
        py_shrink(2);
        return true;
    }
    if(!py_iter(iterable)) return false;
    py_StackRef iterator = py_pushtmp();
    *iterator = *py_retval();
    py_StackRef key = py_pushtmp();
    while(true) {
        const int res = py_next(iterator);
        if(res <= 0) {
            py_shrink(2);
            return res == 0;
        }
        *key = *py_retval();
        if(!tinypy_set_add(set, key)) {
            py_shrink(2);
            return false;
        }
    }
}

/* A new set of class `cls` with the elements of `iterable` (NULL: none), in `out` (a stack slot). */
static bool set_build(py_Ref out, py_Type cls, py_Ref iterable) {
    if(iterable != NULL && set_is(iterable)) {
        /* a copy of the whole table: no hashing, no comparisons */
        Dict* self = py_touserdata(iterable);
        if(self->length == self->entries.length) {
            const int slots = cls == tp_set || cls == tp_frozenset ? 0 : -1;
            Dict* copy = py_newobject(out, cls, slots, sizeof(Dict));
            self = py_touserdata(iterable);
            if(self->length == 0) {
                Dict__ctor(copy);
                return true;
            }
            Dict__copy(copy, self);
            return true;
        }
    }
    set_alloc(out, cls);
    return iterable == NULL || set_extend(out, iterable);
}

bool tinypy_set_from(py_Ref out, py_Ref iterable) { return set_build(out, tp_set, iterable); }

/* `other` as a set in the stack slot `slot`: itself, or a set of its elements. */
static bool set_operand(py_StackRef slot, py_Ref other) {
    if(set_is(other)) {
        *slot = *other;
        return true;
    }
    return set_build(slot, tp_set, other);
}

static bool set__new__(int argc, py_Ref argv) {
    const py_Type cls = py_totype(argv);
    if(py_issubclass(cls, tp_frozenset)) {
        /* immutable: built here, whatever the class */
        if(argc > 2) return TypeError("frozenset expected at most 1 argument, got %d", argc - 1);
        if(argc == 2 && cls == tp_frozenset && py_arg(1)->type == tp_frozenset) {
            py_assign(py_retval(), py_arg(1));
            return true;
        }
        py_StackRef out = py_pushtmp();
        const bool ok = set_build(out, cls, argc == 2 ? py_arg(1) : NULL);
        if(ok) py_assign(py_retval(), out);
        py_pop();
        return ok;
    }
    if(cls != tp_set) {
        /* a subclass: empty; __init__ (set's or its own) gives it its elements */
        set_alloc(py_retval(), cls);
        return true;
    }
    if(argc > 2) return TypeError("set expected at most 1 argument, got %d", argc - 1);
    py_StackRef out = py_pushtmp();
    const bool ok = set_build(out, tp_set, argc == 2 ? py_arg(1) : NULL);
    if(ok) py_assign(py_retval(), out);
    py_pop();
    return ok;
}

/* set.__init__(self, iterable=()): for classes derived from set (set() itself is filled by __new__). */
static bool set__init__(int argc, py_Ref argv) {
    if(argc > 2) return TypeError("set expected at most 1 argument, got %d", argc - 1);
    Dict__clear(py_touserdata(argv));
    if(argc == 2 && !set_extend(argv, py_arg(1))) return false;
    py_newnone(py_retval());
    return true;
}

static bool set__len__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newint(py_retval(), ((Dict*)py_touserdata(argv))->length);
    return true;
}

static bool set__contains__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    const int found = set_has(argv, py_arg(1));
    if(found < 0) return false;
    py_newbool(py_retval(), found);
    return true;
}

static bool set__repr__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    const bool plain = argv->type == tp_set;
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    if(((Dict*)py_touserdata(argv))->length == 0) {
        c11_sbuf__write_cstr(&buf, py_tpname(argv->type));
        c11_sbuf__write_cstr(&buf, "()");
        c11_sbuf__py_submit(&buf, py_retval());
        return true;
    }
    if(!plain) {
        c11_sbuf__write_cstr(&buf, py_tpname(argv->type));
        c11_sbuf__write_char(&buf, '(');
    }
    c11_sbuf__write_char(&buf, '{');
    bool first = true;
    for(int i = 0;; i++) {
        Dict* self = py_touserdata(argv);
        if(i >= self->entries.length) break;
        DictEntry* entry = c11__at(DictEntry, &self->entries, i);
        if(py_isnil(&entry->key)) continue;
        if(!first) c11_sbuf__write_cstr(&buf, ", ");
        first = false;
        if(!py_repr(&entry->key)) {
            c11_sbuf__dtor(&buf);
            return false;
        }
        c11_sbuf__write_sv(&buf, py_tosv(py_retval()));
    }
    c11_sbuf__write_char(&buf, '}');
    if(!plain) c11_sbuf__write_char(&buf, ')');
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

/* Is every element of the set in `a` in the set in `b`? 1 / 0 / -1. Stack slots. */
static int set_subset(py_Ref a, py_Ref b) {
    py_StackRef key = py_pushtmp();
    for(int i = 0;; i++) {
        Dict* self = py_touserdata(a);
        if(i >= self->entries.length) break;
        const DictEntry* entry = c11__at(DictEntry, &self->entries, i);
        if(py_isnil(&entry->key)) continue;
        *key = entry->key;
        const int found = set_has(b, key);
        if(found <= 0) {
            py_pop();
            return found;
        }
    }
    py_pop();
    return 1;
}

typedef enum { SET_EQ, SET_NE, SET_LE, SET_LT, SET_GE, SET_GT } SetCompare;

static bool set_compare(py_Ref argv, SetCompare op) {
    if(!set_is(py_arg(1))) {
        py_newnotimplemented(py_retval());
        return true;
    }
    const int a = ((Dict*)py_touserdata(py_arg(0)))->length;
    const int b = ((Dict*)py_touserdata(py_arg(1)))->length;
    int result;
    switch(op) {
        case SET_EQ: case SET_NE:
            result = a != b ? 0 : set_subset(py_arg(0), py_arg(1));
            if(result >= 0 && op == SET_NE) result = !result;
            break;
        case SET_LE: result = a > b ? 0 : set_subset(py_arg(0), py_arg(1)); break;
        case SET_LT: result = a >= b ? 0 : set_subset(py_arg(0), py_arg(1)); break;
        case SET_GE: result = a < b ? 0 : set_subset(py_arg(1), py_arg(0)); break;
        default: result = a <= b ? 0 : set_subset(py_arg(1), py_arg(0)); break;
    }
    if(result < 0) return false;
    py_newbool(py_retval(), result);
    return true;
}

static bool set__eq__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return set_compare(argv, SET_EQ); }
static bool set__ne__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return set_compare(argv, SET_NE); }
static bool set__le__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return set_compare(argv, SET_LE); }
static bool set__lt__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return set_compare(argv, SET_LT); }
static bool set__ge__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return set_compare(argv, SET_GE); }
static bool set__gt__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return set_compare(argv, SET_GT); }

/* out (an empty set in a stack slot) += the elements of `a` that are (`keep`) or are not in `b`. */
static bool set_select(py_Ref out, py_Ref a, py_Ref b, bool keep) {
    py_StackRef key = py_pushtmp();
    for(int i = 0;; i++) {
        Dict* self = py_touserdata(a);
        if(i >= self->entries.length) break;
        const DictEntry* entry = c11__at(DictEntry, &self->entries, i);
        if(py_isnil(&entry->key)) continue;
        *key = entry->key;
        const int found = set_has(b, key);
        if(found < 0 || (found == (int)keep && !tinypy_set_add(out, key))) {
            py_pop();
            return false;
        }
    }
    py_pop();
    return true;
}

typedef enum { SET_AND, SET_OR, SET_SUB, SET_XOR } SetOp;

/* a OP b for two sets (stack slots), as a new set of a's kind in `out` (a stack slot). */
static bool set_combine(py_Ref out, py_Ref a, py_Ref b, SetOp op) {
    const py_Type kind = set_kind(a);
    switch(op) {
        case SET_OR: return set_build(out, kind, a) && set_add_keys(out, b);
        case SET_AND: set_alloc(out, kind); return set_select(out, a, b, true);
        case SET_SUB: set_alloc(out, kind); return set_select(out, a, b, false);
        default: set_alloc(out, kind); return set_select(out, a, b, false) && set_select(out, b, a, false);
    }
}

static bool set_binary(py_Ref argv, SetOp op) {
    if(!set_is(py_arg(1))) {
        py_newnotimplemented(py_retval());
        return true;
    }
    py_StackRef out = py_pushtmp();
    const bool ok = set_combine(out, py_arg(0), py_arg(1), op);
    if(ok) py_assign(py_retval(), out);
    py_pop();
    return ok;
}

static bool set__and__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return set_binary(argv, SET_AND); }
static bool set__or__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return set_binary(argv, SET_OR); }
static bool set__sub__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return set_binary(argv, SET_SUB); }
static bool set__xor__(int argc, py_Ref argv) { PY_CHECK_ARGC(2); return set_binary(argv, SET_XOR); }

/* The set in `self` takes the elements of the set in `result` (both stack
 * slots), which keeps the old ones until it is collected. */
static void set_take(py_Ref self, py_Ref result) {
    Dict* a = py_touserdata(self);
    Dict* b = py_touserdata(result);
    const Dict saved = *a;
    *a = *b;
    *b = saved;
    PyObject__write_barrier(self->_obj);
    PyObject__write_barrier(result->_obj);
}

/* self OP= each of the others (any iterables), in place; `argv[0]` is self. */
static bool set_update_with(int argc, py_Ref argv, SetOp op) {
    for(int i = 1; i < argc; i++) {
        if(op == SET_OR) {
            if(!set_extend(argv, py_arg(i))) return false;
            continue;
        }
        py_StackRef other = py_pushtmp();
        py_StackRef out = py_pushtmp();
        const bool ok = set_operand(other, py_arg(i)) && set_combine(out, argv, other, op);
        if(ok) set_take(argv, out);
        py_shrink(2);
        if(!ok) return false;
    }
    return true;
}

static bool set_inplace(int argc, py_Ref argv, SetOp op) {
    PY_CHECK_ARGC(2);
    if(!set_is(py_arg(1))) {
        py_newnotimplemented(py_retval());
        return true;
    }
    if(!set_update_with(argc, argv, op)) return false;
    py_assign(py_retval(), argv);
    return true;
}

static bool set__iand__(int argc, py_Ref argv) { return set_inplace(argc, argv, SET_AND); }
static bool set__ior__(int argc, py_Ref argv) { return set_inplace(argc, argv, SET_OR); }
static bool set__isub__(int argc, py_Ref argv) { return set_inplace(argc, argv, SET_SUB); }
static bool set__ixor__(int argc, py_Ref argv) { return set_inplace(argc, argv, SET_XOR); }

static bool set_update_method(int argc, py_Ref argv, SetOp op) {
    if(!set_update_with(argc, argv, op)) return false;
    py_newnone(py_retval());
    return true;
}

static bool set_update(int argc, py_Ref argv) { return set_update_method(argc, argv, SET_OR); }
static bool set_intersection_update(int argc, py_Ref argv) { return set_update_method(argc, argv, SET_AND); }
static bool set_difference_update(int argc, py_Ref argv) { return set_update_method(argc, argv, SET_SUB); }
static bool set_symmetric_difference_update(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    return set_update_method(argc, argv, SET_XOR);
}

/* A new set of self's kind: self OP each of the others (any iterables). */
static bool set_method(int argc, py_Ref argv, SetOp op) {
    py_StackRef out = py_pushtmp();
    bool ok = set_build(out, set_kind(argv), argv);
    for(int i = 1; ok && i < argc; i++) {
        if(op == SET_OR) {
            ok = set_extend(out, py_arg(i));
            continue;
        }
        py_StackRef other = py_pushtmp();
        py_StackRef next = py_pushtmp();
        ok = set_operand(other, py_arg(i)) && set_combine(next, out, other, op);
        if(ok) *out = *next;
        py_shrink(2);
    }
    if(ok) py_assign(py_retval(), out);
    py_pop();
    return ok;
}

static bool set_union(int argc, py_Ref argv) { return set_method(argc, argv, SET_OR); }
static bool set_intersection(int argc, py_Ref argv) { return set_method(argc, argv, SET_AND); }
static bool set_difference(int argc, py_Ref argv) { return set_method(argc, argv, SET_SUB); }
static bool set_symmetric_difference(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    return set_method(argc, argv, SET_XOR);
}

static bool set_copy(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(argv->type == tp_frozenset) {
        py_assign(py_retval(), argv);
        return true;
    }
    py_StackRef out = py_pushtmp();
    const bool ok = set_build(out, set_kind(argv), argv);
    if(ok) py_assign(py_retval(), out);
    py_pop();
    return ok;
}

static bool set_isdisjoint(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_StackRef other = py_pushtmp();
    py_StackRef key = py_pushtmp();
    int found = set_operand(other, py_arg(1)) ? 0 : -1;
    /* stop at the first common element */
    for(int i = 0; found == 0; i++) {
        Dict* self = py_touserdata(other);
        if(i >= self->entries.length) break;
        const DictEntry* entry = c11__at(DictEntry, &self->entries, i);
        if(py_isnil(&entry->key)) continue;
        *key = entry->key;
        found = set_has(argv, key);
    }
    py_shrink(2);
    if(found < 0) return false;
    py_newbool(py_retval(), found == 0);
    return true;
}

static bool set_issubset(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_StackRef other = py_pushtmp();
    int result = set_operand(other, py_arg(1)) ? set_subset(argv, other) : -1;
    py_pop();
    if(result < 0) return false;
    py_newbool(py_retval(), result);
    return true;
}

static bool set_issuperset(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_StackRef other = py_pushtmp();
    int result = set_operand(other, py_arg(1)) ? set_subset(other, argv) : -1;
    py_pop();
    if(result < 0) return false;
    py_newbool(py_retval(), result);
    return true;
}

static bool set_add(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!tinypy_set_add(argv, py_arg(1))) return false;
    py_newnone(py_retval());
    return true;
}

static bool set_discard(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(Dict__pop(py_touserdata(argv), py_arg(1)) < 0) return false;
    py_newnone(py_retval());
    return true;
}

static bool set_remove(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    const int found = Dict__pop(py_touserdata(argv), py_arg(1));
    if(found < 0) return false;
    if(found == 0) return KeyError(py_arg(1));
    py_newnone(py_retval());
    return true;
}

static bool set_pop(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    Dict* self = py_touserdata(argv);
    for(int i = 0; i < self->entries.length; i++) {
        DictEntry* entry = c11__at(DictEntry, &self->entries, i);
        if(py_isnil(&entry->key)) continue;
        py_StackRef key = py_pushtmp();
        *key = entry->key;
        const int found = Dict__pop(self, key);
        if(found > 0) py_assign(py_retval(), key);
        py_pop();
        return found > 0;
    }
    return py_exception(tp_KeyError, "pop from an empty set");
}

static bool set_clear(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    Dict__clear(py_touserdata(argv));
    py_newnone(py_retval());
    return true;
}

/* The elements as a list: what rebuilds the set (pickle). */
static bool set__reduce__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_StackRef list = py_pushtmp();
    py_newlist(list);
    Dict* self = py_touserdata(argv);
    for(int i = 0; i < self->entries.length; i++) {
        DictEntry* entry = c11__at(DictEntry, &self->entries, i);
        if(!py_isnil(&entry->key)) py_list_append(list, &entry->key);
        self = py_touserdata(argv);
    }
    py_StackRef args = py_pushtmp();
    py_newtuple(args, 1)[0] = *list;
    py_Ref pair = py_newtuple(py_retval(), 2);
    pair[0] = *py_tpobject(argv->type);
    pair[1] = *args;
    py_shrink(2);
    return true;
}

/* Order-independent, as CPython's: the same elements hash alike whatever their order. */
static bool frozenset__hash__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    const uint64_t mask = UINT64_C(0xFFFFFFFFFFFF);
    uint64_t h = UINT64_C(1927868237) * (uint64_t)(((Dict*)py_touserdata(argv))->length + 1);
    py_StackRef key = py_pushtmp();
    for(int i = 0;; i++) {
        Dict* self = py_touserdata(argv);
        if(i >= self->entries.length) break;
        const DictEntry* entry = c11__at(DictEntry, &self->entries, i);
        if(py_isnil(&entry->key)) continue;
        *key = entry->key;
        py_i64 item;
        if(!py_hash(key, &item)) {
            py_pop();
            return false;
        }
        const uint64_t x = (uint64_t)item;
        h ^= ((x ^ (x << 16) ^ UINT64_C(89869747)) * UINT64_C(3644798167)) & mask;
    }
    py_pop();
    py_newint(py_retval(), (py_i64)(h & mask));
    return true;
}

static void set_bind_shared(py_Type type) {
    py_bindmagic(type, __new__, set__new__);
    py_bindmagic(type, __len__, set__len__);
    py_bindmagic(type, __contains__, set__contains__);
    py_bindmagic(type, __iter__, tinypy_dict_keys);
    py_bindmagic(type, __repr__, set__repr__);
    py_bindmagic(type, __eq__, set__eq__);
    py_bindmagic(type, __ne__, set__ne__);
    py_bindmagic(type, __le__, set__le__);
    py_bindmagic(type, __lt__, set__lt__);
    py_bindmagic(type, __ge__, set__ge__);
    py_bindmagic(type, __gt__, set__gt__);
    py_bindmagic(type, __and__, set__and__);
    py_bindmagic(type, __or__, set__or__);
    py_bindmagic(type, __sub__, set__sub__);
    py_bindmagic(type, __xor__, set__xor__);
    py_bindmagic(type, __reduce__, set__reduce__);
    py_bindmethod(type, "copy", set_copy);
    py_bindmethod(type, "union", set_union);
    py_bindmethod(type, "intersection", set_intersection);
    py_bindmethod(type, "difference", set_difference);
    py_bindmethod(type, "symmetric_difference", set_symmetric_difference);
    py_bindmethod(type, "isdisjoint", set_isdisjoint);
    py_bindmethod(type, "issubset", set_issubset);
    py_bindmethod(type, "issuperset", set_issuperset);
    /* Every store into the payload goes through Dict__store or set_take. */
    c11__at(TypePointer, &tinypy_current_vm->types, type)->gc_barriered = true;
}

py_Type tinypy_set__register() {
    py_Type type = tinypy_newtype("set", tp_object, NULL, (void (*)(void*))Dict__dtor, false, false);
    set_bind_shared(type);
    py_bindmagic(type, __init__, set__init__);
    py_bindmagic(type, __iand__, set__iand__);
    py_bindmagic(type, __ior__, set__ior__);
    py_bindmagic(type, __isub__, set__isub__);
    py_bindmagic(type, __ixor__, set__ixor__);
    py_bindmethod(type, "add", set_add);
    py_bindmethod(type, "discard", set_discard);
    py_bindmethod(type, "remove", set_remove);
    py_bindmethod(type, "pop", set_pop);
    py_bindmethod(type, "clear", set_clear);
    py_bindmethod(type, "update", set_update);
    py_bindmethod(type, "intersection_update", set_intersection_update);
    py_bindmethod(type, "difference_update", set_difference_update);
    py_bindmethod(type, "symmetric_difference_update", set_symmetric_difference_update);
    py_setdict(py_tpobject(type), __hash__, py_None());
    return type;
}

py_Type tinypy_frozenset__register() {
    py_Type type = tinypy_newtype("frozenset", tp_object, NULL, (void (*)(void*))Dict__dtor, false, false);
    set_bind_shared(type);
    py_bindmagic(type, __hash__, frozenset__hash__);
    return type;
}
