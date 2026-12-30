#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "tinypy/common/vector.h"
#include "tinypy/common/smallmap.h"
#include "tinypy/objects/base.h"
#include "tinypy/objects/sourcedata.h"
#include "tinypy/objects/namedict.h"
#include "tinypy/tinypy.h"

#define BC_NOARG 0
/* BINARY_* immediate: augmented assignment, with __i*__ dispatch. */
#define BC_INPLACE 1
#define BC_KEEPLINE -1
#define BC_RETURN_VIRTUAL 5

typedef enum FuncType {
    FuncType_UNSET,
    FuncType_NORMAL,
    FuncType_SIMPLE,
    FuncType_GENERATOR,
    FuncType_COROUTINE,
    FuncType_ASYNC_GENERATOR,
} FuncType;

typedef enum NameScope {
    NAME_LOCAL,
    NAME_GLOBAL,
    NAME_CLOSURE,
} NameScope;

typedef enum CodeBlockType {
    CodeBlockType_NO_BLOCK,
    CodeBlockType_WHILE_LOOP,
    CodeBlockType_TRY,
    /* context blocks (stack-based) */
    CodeBlockType_FOR_LOOP,
    CodeBlockType_WITH,
    /* context blocks (flag-based) */
    CodeBlockType_EXCEPT,
    CodeBlockType_ASYNC_WITH,
    /* Compiler cleanup regions; BEGIN_TRY still owns the runtime handler. */
    CodeBlockType_FINALLY_TRY,
    CodeBlockType_FINALLY_RETURN,
    /* A generator expression run inline by the call it is the argument of
     * (compiler.c FusedCallExpr): an exception raised in it is reported as
     * raised in a `<genexpr>` frame of its own, and a StopIteration becomes a
     * RuntimeError, as leaving a generator (RegVM__push_traceback). `end2` is
     * the line of the call. */
    CodeBlockType_INLINE_GENEXPR,
    /* Inside one, what the consumer itself does with each item (sum()'s `+`,
     * min()'s comparison, any()'s truth test, a set's insertion): no frame of
     * the generator expression. */
    CodeBlockType_INLINE_CONSUMER,
} CodeBlockType;

typedef enum Opcode {

#define OPCODE(name) OP_##name,
#include "tinypy/xmacros/opcodes.h"
#undef OPCODE
} Opcode;

typedef struct Bytecode {
    uint16_t op;
    uint16_t arg;
} Bytecode;

typedef struct BytecodeEx {
    int32_t lineno;
    int32_t iblock;
} BytecodeEx;

typedef struct CodeBlock {
    int32_t type;
    int32_t parent;
    int32_t start;
    int32_t end;
    int32_t end2;
} CodeBlock;

typedef struct CodeObject {
    SourceData_ src;
    c11_string* name;

    c11_vector /*T=uint32_t*/ source_words;
    c11_vector /*T=BytecodeEx or PyHirLocationRun*/ source_locations;

    c11_vector /*T=py_TValue*/ consts;
    c11_vector /*T=py_Name*/ varnames;
    c11_vector /*T=py_Name*/ names;
    int nlocals;

    c11_smallmap_n2d varnames_inv;
    c11_smallmap_n2d names_inv;

    c11_vector /*T=CodeBlock*/ blocks;
    c11_vector /*T=FuncDecl_*/ func_decls;

    int start_line;
    int end_line;
    /* Synthetic function holding a module-level loop; presented as the module frame. */
    bool is_outline;
    /* False only for synthetic fixtures using the compatibility projection. */
    bool source_packed;
    /* Some block is a CodeBlockType_INLINE_GENEXPR: what the traceback of an
     * exception unwinding this code asks before looking at the blocks. */
    bool has_inline_genexpr;
    /* Last run index returned by PyHirSource__location. A hint only: every
     * use is bounds-checked and validated against the run array, so a stale
     * or concurrently written value merely costs a binary search. */
    int32_t location_hint;
    /*
     * Lazily lowered register bytecode when this code runs as a module, class
     * body or exec/eval frame; never serialized. Function bodies use
     * FuncDecl::regcode instead (lowered with their argument binding).
     */
    struct RegCode* exec_regcode;
} CodeObject;

void CodeObject__ctor(CodeObject* self, SourceData_ src, c11_sv name);
void CodeObject__dtor(CodeObject* self);
int CodeObject__add_varname(CodeObject* self, py_Name name);
int CodeObject__add_name(CodeObject* self, py_Name name);
void CodeObject__gc_mark(const CodeObject* self, c11_vector* p_stack);
/* Pin every heap constant of the code and its nested declarations: native
 * code and inline caches embed their addresses, so they must never move. */
void CodeObject__pin_constants(const CodeObject* self);

// Serialization
void* CodeObject__dumps(const CodeObject* co, int* size);
char* CodeObject__loads(const void* data, int size, const char* filename, CodeObject* out);

typedef struct FuncDeclKwArg {
    int index;
    py_Name key;
    py_TValue value; /* the literal default; None when `dynamic` or `required` */
    /* The default is an expression evaluated when the `def` runs; the value
     * lives in the function object's `defaults` tuple (Function). */
    bool dynamic;
    /* A keyword-only parameter without a default: every call must name it. */
    bool required;
} FuncDeclKwArg;

typedef struct RegCode RegCode;

/*
 * A free name of a nested function and where its binding comes from when the
 * function object is created (LOAD_FUNCTION): a local slot of the defining
 * frame (the value, or the cell the slot holds when the name is rebound
 * after a capture), the defining function's own closure, or the new function
 * itself (a plain `def` that calls itself). The compiler resolves every
 * entry when the defining function ends; names that reach no function scope
 * are globals and have no entry.
 */
typedef struct FuncCapture {
    py_Name name;
    int32_t slot;
} FuncCapture;

#define FUNC_CAPTURE_OUTER (-1)
#define FUNC_CAPTURE_SELF (-2)

/* Methods a memoized function may call on its receiver, and `Global.m(...)`
 * calls, each (interpreter/memo.h). */
#define FUNCDECL_MEMO_METHODS 4

typedef struct FuncDecl {
    RefCounted rc;
    CodeObject code;

    /*
     * Parameters, as `def f(a, b=1, /, c=2, *rest, d, e=3, **kw)` declares
     * them: `args` are the positional ones without a default (a); `kwargs`
     * holds the ones with a default and the keyword-only ones, in order
     * (b, c, d, e). Its first `kw_positional` entries (b, c) were declared
     * before `*` / `*rest`: positional values fill them after `args`; the
     * rest (d, e) are keyword-only. `posonly` counts the parameters before
     * `/` (a, b: `args` first, then the positional `kwargs`); a keyword
     * never binds those, so `kw_to_index` leaves them out.
     */
    c11_vector /*T=int32_t*/ args;
    c11_vector /*T=FuncDeclKwArg*/ kwargs;
    int kw_positional;
    int posonly;

    int starred_arg;
    int starred_kwarg;
    bool nested;
    c11_vector /*T=FuncCapture*/ captures;

    char* docstring;

    FuncType type;
    c11_smallmap_n2d kw_to_index;

    /* Lazily generated register bytecode; never serialized. */
    RegCode* regcode;
    uint8_t regcode_state;
    /* A number no other declaration of the process has had. Machine code that
     * calls a function directly compares it instead of the declaration's
     * address, which a later declaration may get: it holds no reference. */
    uint64_t serial;

    /*
     * Auto-memoization (interpreter/memo.h), computed from parser HIR or
     * reconstructed on load; never serialized. memo_pure: the body has no
     * observable effects besides calling its globals. memo_state: nonzero
     * while calls must go through the memo table (MEMO_PENDING/MEMO_ACTIVE).
     */
    uint8_t memo_pure;
    uint8_t memo_state;
    uint8_t memo_analyzed;
    uint8_t memo_global_count;
    /* Unique indexes into code.names. Typical summaries need no allocation. */
    union {
        uint16_t small[4];
        uint16_t* large;
    } memo_globals;
    /* The memo key: the parameters the body reads (local indexes), the
     * receiver excepted. memo_receiver: MEMO_RECEIVER_CALLS when the first
     * parameter is read only as the receiver of method calls (`self.m(...)`,
     * resolved through its class at run time, not part of the key),
     * MEMO_RECEIVER_READ when it is read as a value. memo_methods: the names
     * called on it; memo_gmethods: `Global.m(...)` calls as (global, name)
     * pairs. Indexes into code.names. */
    uint8_t memo_key_count;
    uint8_t memo_key[2];
    uint8_t memo_receiver;
    uint8_t memo_loops; /* the body loops (else only calls can make a hit pay) */
    uint8_t memo_method_count;
    uint8_t memo_gmethod_count;
    uint16_t memo_methods[FUNCDECL_MEMO_METHODS];
    uint16_t memo_gmethods[FUNCDECL_MEMO_METHODS][2];
    struct MemoTable* memo;
} FuncDecl;

typedef FuncDecl* FuncDecl_;

uint64_t FuncDecl__next_serial(void);
FuncDecl_ FuncDecl__rcnew(SourceData_ src, c11_sv name);
bool FuncDecl__is_duplicated_arg(const FuncDecl* self, py_Name name);
void FuncDecl__add_arg(FuncDecl* self, py_Name name);
/* A parameter with a default, or (`required`, keyword-only) one that every
 * call must name. `kwonly`: declared after `*` / `*args`. */
void FuncDecl__add_kwarg(FuncDecl* self, py_Name name, const py_TValue* value, bool dynamic,
                         bool kwonly, bool required);
/* `/`: every parameter declared so far is positional-only. */
void FuncDecl__seal_positional_only(FuncDecl* self);
/* Number of keyword parameters whose default is evaluated at definition time. */
int FuncDecl__dynamic_defaults(const FuncDecl* self);
void FuncDecl__add_starred_arg(FuncDecl* self, py_Name name);
void FuncDecl__add_starred_kwarg(FuncDecl* self, py_Name name);
void FuncDecl__gc_mark(const FuncDecl* self, c11_vector* p_stack);
void FuncDecl__dtor(void* p);

typedef struct Function {
    FuncDecl_ decl;
    py_GlobalRef module;
    py_TValue globals;
    /* nil, or a tuple with one value per keyword parameter (decl->kwargs
     * order) when any default is evaluated at definition time. */
    py_TValue defaults;
    NameDict* closure;
    PyObject* clazz;
    py_CFunction cfunc;
    /* Attributes the program set on the function (`f.calls = 0`,
     * functools.wraps); NULL until the first one. */
    NameDict* attrs;
} Function;

/* `f.name = value` on a function object. */
void Function__setattr(py_Ref self, py_Name name, py_Ref value);

void Function__ctor(Function* self, FuncDecl_ decl, py_GlobalRef module, py_Ref globals);
void Function__dtor(Function* self);

// https://github.com/tinypy/tinypy/issues/456
// Function may be created from `execdyn` and return
// Weakrefs like `.globals` and `.clazz` may invalidate
