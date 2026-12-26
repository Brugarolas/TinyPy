#pragma once

#include "tinypy/common/vector.h"
#include "tinypy/objects/object.h"

typedef struct ShapeArena ShapeArena;

#define TINYPY_MAGIC_CACHE_SIZE 8

typedef struct py_MagicCacheEntry {
    py_Name name;
    py_ItemRef value;
    uint64_t version;
} py_MagicCacheEntry;

typedef struct py_TypeInfo {
    py_Name name;
    py_Type index;
    py_Type base;               /* the first base: instance layout, destructor */
    struct py_TypeInfo* base_ti;
    /* Method resolution order (C3), mro[0] == index; and the direct bases.
     * Name lookup, issubclass and super() walk the MRO; with one base it is
     * the old base chain. Both arrays are malloc'd and freed with the VM. */
    py_Type* mro;
    int mro_count;
    py_Type* bases;
    int base_count;

    py_TValue self;
    py_GlobalRef module;

    bool is_python;  // is it a python class? (not derived from c object)
    bool is_final;  // can it be subclassed?
    /* While constructing its instances can be deferred (hir_class.h): its id
     * in the VM's registry; else 0. */
    uint8_t virtual_id;
    bool has_del;
    /* Made by a `class` statement: instances whose layout is a native type's
     * (exceptions) carry a namespace for their attributes. */
    bool class_statement;
    /* A BaseException subclass (its layout base is one). */
    bool is_exception;
    /* Its class statement (or type() call) is still filling the namespace: no
     * program can hold the class yet, so nothing has looked a name up through
     * it and its namespace changes without moving VM::type_version (which
     * every compiled guard and inline cache of the running program checks).
     * tinypy_type_built() ends it. */
    bool building;
    /* A pure Python class (is_python) of which some instance is NOT
     * shape-backed: one made through a native type's __new__
     * (`list.__new__(P)`, which TinyPy accepts) or by C code giving
     * py_newobject other slots. While it is false, an instance's type alone
     * says it is a heap object with a ShapeStorage, and compiled code checks
     * no more than the type before reading the shape (native.c,
     * emit_object_slots). ManagedHeap__gcnew sets it and moves
     * VM::type_version, which that code is checked against. */
    bool unshaped_instance;

    bool (*getattribute)(py_Ref self, py_Name name) PY_RAISE PY_RETURN;
    bool (*setattribute)(py_Ref self, py_Name name, py_Ref val) PY_RAISE;
    bool (*delattribute)(py_Ref self, py_Name name) PY_RAISE;
    bool (*getunboundmethod)(py_Ref self, py_Name name) PY_RETURN;

    // Resolved `__new__`/`__init__`, valid while `magics_version` matches
    // `vm->type_version`. `cached_init` is nil when the type has no `__init__`.
    py_TValue cached_new;
    py_TValue cached_init;
    uint64_t magics_version;

    /* Lazily allocated transition tree for Python-instance attributes. */
    ShapeArena* shape_arena;

    /*
     * Small direct-mapped cache for magic-method resolution.
     *
     * Entries point directly into a type NameDict. Any write to any type dict
     * increments VM::type_version, invalidating all cached pointers before a
     * potentially reallocating dictionary mutation can make them observable.
     * Misses are cached by storing value == NULL.
     */
    py_MagicCacheEntry magic_cache[TINYPY_MAGIC_CACHE_SIZE];

    /* Descriptor slots, including absent slots, resolved together. Pointers
     * into class dictionaries are only valid at descriptor_version. */
    uint64_t descriptor_version;
    py_ItemRef descr_get;
    py_ItemRef descr_set;
    py_ItemRef descr_delete;

    /* What `==` / `!=` with one of its instances on the left runs
     * (TINYPY_EQUALITY_*), valid at equality_version. */
    uint64_t equality_version;
    uint8_t equality;
    /* Its instances are true without a call (no __bool__, no __len__), valid
     * at truth_version. */
    uint8_t always_true;
    uint64_t truth_version;

    py_TValue annotations;
    py_Dtor dtor;  // destructor for this type, NULL if no dtor
    void (*on_end_subclass)(struct py_TypeInfo*);  // backdoor for enum module
} py_TypeInfo;

py_TypeInfo* tinypy_typeinfo(py_Type type);

/*
 * How `==` and `!=` resolve for a type, so that the common comparisons need
 * no call: IDENTITY when both are object's own (the answer is `is`); BUILTIN
 * for the exact builtin types, whose native methods answer NotImplemented to
 * a None; OTHER when a class says what equality is.
 */
enum {
    TINYPY_EQUALITY_OTHER = 0,
    TINYPY_EQUALITY_IDENTITY = 1,
    TINYPY_EQUALITY_BUILTIN = 2,
};
bool tinypy_object__eq__(int argc, py_Ref argv);
bool tinypy_object__ne__(int argc, py_Ref argv);
int tinypy_type_equality_resolve(py_TypeInfo* ti);
bool tinypy_type_truth_resolve(py_TypeInfo* ti);
/* The class is complete: from now on a write to its namespace is a change. */
void tinypy_type_built(py_TypeInfo* ti);
py_ItemRef tinypy_tpfindname(py_TypeInfo* ti, py_Name name);
/* The name along ti's MRO starting at position `from` (super() lookups). */
py_ItemRef tinypy_tpfindname_from(const py_TypeInfo* ti, int from, py_Name name);
/* Position of `cls` in ti's MRO, or -1. */
int tinypy_mro_index(const py_TypeInfo* ti, py_Type cls);
/* Give a freshly created type several direct bases: its MRO becomes the C3
 * linearization. False (no exception set) when no consistent order exists. */
bool tinypy_type_set_bases(py_TypeInfo* ti, const py_Type* bases, int count);
/* Whether these bases have a consistent C3 order (checked before creating the type). */
bool tinypy_mro_check(const py_Type* bases, int count);
py_ItemRef tinypy_tpfindmagic_cached(py_TypeInfo* ti, py_Name name);
/// Re-resolve `cached_new`/`cached_init` against the current `type_version`.
void tinypy_tpresolvemagics(py_TypeInfo* ti);
py_TypeInfo* tinypy_descrtype(py_Ref descriptor);
bool tinypy_is_data_descriptor(py_Ref descriptor);
bool tinypy_call_descriptor(py_Ref method, py_Ref descriptor, py_Ref instance, py_Ref extra);
bool tinypy_descriptor_get(py_Ref method, py_Ref descriptor, py_Ref receiver, bool class_access, py_Name name);
bool tinypy_object_getattr(py_Ref self, py_Name name);
bool tinypy_object_setattr(py_Ref self, py_Name name, py_Ref value);
bool tinypy_object_delattr(py_Ref self, py_Name name);
bool tinypy__object_getattribute(int argc, py_Ref argv);
bool tinypy__object_setattr(int argc, py_Ref argv);
bool tinypy__object_delattr(int argc, py_Ref argv);
void tinypy_type_update_hooks(py_Type type);
ShapeArena* tinypy_type_shape_arena(py_Type type);
#define tinypy_tpfindmagic tinypy_tpfindmagic_cached

py_Type tinypy_newtype(const char* name,
                   py_Type base,
                   const py_GlobalRef module,
                   void (*dtor)(void*),
                   bool is_python,
                   bool is_final);

py_Type tinypy_newtypewithmode(py_Name name,
                           py_Type base,
                           const py_GlobalRef module,
                           void (*dtor)(void*),
                           bool is_python,
                           bool is_final,
                           enum py_CompileMode mode);
