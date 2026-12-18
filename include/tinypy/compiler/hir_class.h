#pragma once

#include "tinypy/objects/codeobject.h"

#include <stdbool.h>
#include <stdint.h>

/*
 * Classes whose instances the lowering may keep virtual (scalar banks,
 * hir_ea.c). A class qualifies when constructing it runs no code that can be
 * observed: object.__new__ (shape-backed instances), then an __init__(self,
 * a, b, ...) whose body only stores its arguments or scalar constants into
 * attributes of self, each argument into at most one attribute, with no data
 * descriptor for those attributes and no native attribute hooks. Deferring
 * such a construction, or calling the class again later with the attributes'
 * current values, gives the same object.
 *
 * The VM registers a class when a lowering speculates on it (the class a
 * global name holds while the function is lowered). While it keeps
 * qualifying, its TypeInfo's virtual_id is its id and the builtin
 * `__vclass_<id>__` is the class: a guard (OP_GUARD_CTOR) is `LOAD_GLOBAL`
 * of that name and `IS`, with no instruction of its own in the dispatch
 * loop. Every change to the namespace of the class or of a base rechecks it
 * (RegVM__class_changed); a class that stops qualifying (the builtin becomes
 * None) never does again. Ids are never reused.
 */
#define PY_HIR_CLASS_MAX 255u
#define PY_HIR_CLASS_MAX_ARGS 6u   /* a bank holds the class, a nil slot and the arguments */
#define PY_HIR_CLASS_MAX_FIELDS 8u

/* OP_GUARD_CTOR's immediate (13 bits): the class id, and how it is checked.
 * A plain guard checks the class right before a construction loads it. In a
 * loop that runs no code (no call, no store to that global) one entry guard,
 * between the numeric guards and the range guard, checks it for the whole
 * fast copy: its constructions' guards are covered, and SCCP proves each one
 * (no call or global store since that entry guard on any path), after which
 * they emit nothing. `slot` (0..7) pairs them within a function. */
#define PY_HIR_CTOR_ID(immediate) ((uint8_t)((immediate) & 255u))
#define PY_HIR_CTOR_ENTRY 0x100u
#define PY_HIR_CTOR_COVERED 0x200u
#define PY_HIR_CTOR_SLOT(immediate) (((unsigned)(immediate) >> 10) & 7u)
#define PY_HIR_CTOR_SLOTS 8u

typedef struct PyHirClassField {
    py_Name name;
    int8_t component;   /* argument index (0: the first after self), or -1 */
    py_TValue constant; /* component -1: an int, float, bool or None */
} PyHirClassField;

typedef struct PyHirClass {
    py_Type type;
    uint8_t id, argc, field_count;
    PyHirClassField fields[PY_HIR_CLASS_MAX_FIELDS]; /* in __init__'s first-store order */
    struct FuncDecl* init;                           /* referenced */
} PyHirClass;

/* The VM's registry (interpreter/regclass.c), installed at startup. */
typedef struct PyHirClassHooks {
    uint8_t (*speculate)(const CodeObject* co, uint16_t load_opcode, uint16_t name, unsigned argc);
    const PyHirClass* (*get)(uint8_t id);
    py_Name (*guard_name)(uint8_t id);
} PyHirClassHooks;
void PyHirClass__install(const PyHirClassHooks* hooks);

/* While lowering the code of `co` (a function's): the id of the class that
 * `LOAD_GLOBAL|LOAD_NONLOCAL co->names[name]` holds now if it qualifies for a
 * construction with `argc` positional arguments, else 0. */
uint8_t PyHirClass__speculate(const CodeObject* co, uint16_t load_opcode, uint16_t name, unsigned argc);
/* A registered class (whether it still qualifies or not), or NULL. */
const PyHirClass* PyHirClass__get(uint8_t id);
/* The builtin a guard of class `id` compares with, and its index in
 * co->names (appended if missing: call before any view of co exists), or -1. */
py_Name PyHirClass__guard_name(uint8_t id);
int PyHirClass__guard_index(CodeObject* co, uint8_t id);
/* The index of the field `name`, or -1. */
int PyHirClass__field(const PyHirClass* c, py_Name name);
