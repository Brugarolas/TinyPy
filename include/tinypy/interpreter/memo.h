#pragma once

/*
 * Automatic memoization of pure functions (the same optimization as Napalm's
 * AutoMemoization).
 *
 * The parser classifies functions from source HIR; a legacy bytecode adapter
 * reconstructs the same summary on .pyc load. The summary records:
 *  - pure: only locals, constants, arithmetic/comparison, control flow,
 *    iteration, immutable tuples/subscripts/unpacking, asserts, and calls of
 *    values it reads from globals. No attribute access, no global/subscript
 *    stores, no mutable containers, no closures, no try/with/yield/import.
 *  - a memoization candidate: pure, 1 or 2 parameters it reads (no *args or
 *    **kwargs, immutable defaults), and worth a lookup: it loops, or calls a
 *    Python function (itself included; known at the first call, when the
 *    calls are resolved: builtins alone are cheaper than the lookup).
 *    Parameters it never reads are not part of the key.
 *
 * Methods: a first parameter the body only calls methods on (`self.m(...)`)
 * is the receiver, not part of the key. The table belongs to the receiver's
 * class at the first call: each `self.m` is resolved through that class's MRO
 * at run time and must be a pure function (bound to the same receiver) or a
 * staticmethod of one, and only receivers of exactly that class whose own
 * attributes do not shadow those names are looked up (others run normally).
 * `Global.m(...)` on a class read from globals (a recursive staticmethod)
 * resolves the same way, unbound. Classes overriding __getattribute__ are
 * left alone. A receiver read as a value (`self.x`, passing `self`) makes the
 * method impure, as before.
 *
 * Globals are checked at runtime, when a candidate is first called and again
 * whenever a namespace it depends on changes (type namespaces: whenever
 * VM::type_version moves): every global it (and,
 * transitively, every pure Python function it calls) reads must be a pure
 * Python function, one of a fixed set of builtins as they were at startup, or
 * an immutable scalar/str. Any rebinding of such a name clears the table.
 *
 * Calls are looked up only when every argument is None/bool/int/float, and
 * only None/bool/int/float results are kept, so a table never holds GC
 * references. Keys are hashed with XXH3. A table stops accepting new entries
 * at TINYPY_MEMO_MAX_ENTRIES (existing entries keep answering). Any write to a
 * type's namespace (type_version) clears every entry.
 *
 * Memoization is on from the first call. A table is switched off for good only
 * when 2048 calls (with or without cacheable arguments) produced no hit at all.
 * Until a table has its first hit, the JIT postpones compiling the functions
 * that call it (bounded by TINYPY_MEMO_JIT_DEFER), because it cannot inline a
 * callee that is memoized when the caller is compiled, and does not recompile
 * the caller later.
 *
 * While a function is memoized, the JIT does not inline it, call it natively
 * or give it the self-recursive scalar tier, so every call (including its own
 * recursive calls) goes through the table. Its body is still compiled.
 *
 * TINYPY_MEMO=0 in the environment disables the optimization.
 */

#include "tinypy/objects/codeobject.h"

#include <stdbool.h>
#include <stdint.h>

#define TINYPY_MEMO_MAX_ENTRIES 65536

enum {
    MEMO_OFF = 0,     /* calls never consult a table */
    MEMO_PENDING = 1, /* candidate; its table is created on the first call */
    MEMO_ACTIVE = 2,
};

/* FuncDecl::memo_receiver */
enum {
    MEMO_RECEIVER_NONE = 0,
    MEMO_RECEIVER_CALLS = 1, /* the first parameter only receives method calls */
    MEMO_RECEIVER_READ = 2,  /* the first parameter is read as a value */
};

enum {
    MEMO_BYPASS = 0, /* run the call normally, do not store */
    MEMO_HIT = 1,    /* result in *out; do not run the call */
    MEMO_MISS = 2,   /* run the call, then Memo__store() its result */
};

typedef struct VM VM;
typedef struct MemoTable MemoTable;

typedef struct MemoCall {
    MemoTable* table;
    uint64_t hash;
    uint64_t a, b;
    uint32_t kinds;
    uint32_t epoch;
} MemoCall;

extern bool tinypy_memo_enabled;

struct PyHirSourceOp;
/* Classify a newly parsed function before its source HIR is discarded. */
void Memo__analyze_source(FuncDecl* decl, const struct PyHirSourceOp* ops, int count);
/* Classify unprocessed functions under `co` (recursively, including .pyc loads). */
void Memo__analyze_code(CodeObject* co);

/* Snapshot the builtins memoized functions may call; after builtins are set up. */
void Memo__init_vm(VM* vm);
/* After a GC mark phase: tables whose dependencies died are invalidated. */
void Memo__after_mark(VM* vm);
/* From FuncDecl's destructor. */
void Memo__release(FuncDecl* decl);

/*
 * `fn` is about to run with its parameters bound in `locals` (the frame's
 * first registers). Only called when fn->decl->memo_state != MEMO_OFF.
 */
int Memo__probe(VM* vm, const Function* fn, const py_TValue* locals, MemoCall* call, py_TValue* out);
/* The call probed as MEMO_MISS returned `result`. */
void Memo__store(const MemoCall* call, const py_TValue* result);

/*
 * Must the JIT keep every call of `decl` on the memo table (no inlining, no
 * native call)? Only once it got a cacheable call: until then every call
 * bypasses the table anyway, and bypassing it is always correct.
 */
bool Memo__guards_calls(const FuncDecl* decl);
size_t Memo__probes_offset(void);

/*
 * Should a compile request for `code` wait? True while one of its cached call
 * targets is memoized but not yet shown to pay off: compiled now, the caller
 * could never inline that function if its table is switched off later.
 */
#define TINYPY_MEMO_JIT_DEFER 2048u
bool Memo__defers_jit(const struct RegCode* code);

/* Statistics for TINYPY_MEMO_STATS=1, printed at VM shutdown. */
void Memo__report(VM* vm);
