#include "tinypy/interpreter/memo.h"
#include "tinypy/compiler/hir_source.h"

#include "tinypy/interpreter/heap.h"
#include "tinypy/interpreter/perf.h"
#include "tinypy/interpreter/regbytecode.h"
#include "tinypy/interpreter/shape.h"
#include "tinypy/interpreter/typeinfo.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/objects/namedict.h"
#include "tinypy/objects/object.h"
#include "tinypy/tinypy.h"

#define XXH_INLINE_ALL
#include <xxhash.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------- */
/* Settings                                                                   */

bool tinypy_memo_enabled = true;
static int memo_settings_read = 0;
static bool memo_stats = false;

static void memo_read_settings(void) {
    if(memo_settings_read) return;
    memo_settings_read = 1;
    const char* enabled = getenv("TINYPY_MEMO");
    if(enabled != NULL && enabled[0] == '0') tinypy_memo_enabled = false;
    const char* stats = getenv("TINYPY_MEMO_STATS");
    memo_stats = stats != NULL && stats[0] != '\0' && stats[0] != '0';
}

/* ------------------------------------------------------------------------- */
/* Static analysis of source HIR (legacy adapter on load)                                 */

static bool memo_immutable_const(const py_TValue* v, int depth) {
    switch(v->type) {
        case tp_NoneType:
        case tp_bool:
        case tp_int:
        case tp_float:
        case tp_str:
        case tp_bytes:
        case tp_ellipsis: return true;
        case tp_tuple: {
            if(depth >= 4) return false;
            const PyObject* tuple = v->_obj;
            const py_TValue* items = (const py_TValue*)tuple->flex;
            for(int i = 0; i < tuple->slots; i++)
                if(!memo_immutable_const(&items[i], depth + 1)) return false;
            return true;
        }
        default: return false;
    }
}

/* Is `op` free of observable effects, given that every value the function can
 * reach is immutable? `worth` is set by work a cache hit can save (a call or a
 * loop), as opposed to straight-line arithmetic that is cheaper to redo. */
static bool memo_pure_opcode(Opcode op, bool* worth) {
    switch(op) {
        case OP_NO_OP:
        case OP_POP_TOP:
        case OP_DUP_TOP:
        case OP_DUP_TOP_TWO:
        case OP_ROT_TWO:
        case OP_ROT_THREE:
        case OP_LOAD_CONST:
        case OP_LOAD_NONE:
        case OP_LOAD_TRUE:
        case OP_LOAD_FALSE:
        case OP_LOAD_SMALL_INT:
        case OP_LOAD_NAME_AS_INT:
        case OP_LOAD_ELLIPSIS:
        case OP_LOAD_NULL:
        case OP_LOAD_FAST:
        case OP_LOAD_GLOBAL: /* validated at runtime */
        case OP_LOAD_NONLOCAL: /* = LOAD_GLOBAL in a non-nested function without closure */
        case OP_LOAD_SUBSCR:
        case OP_STORE_FAST:
        case OP_DELETE_FAST:
        case OP_BUILD_TUPLE:
        case OP_BUILD_SLICE:
        case OP_BINARY_ADD:
        case OP_BINARY_SUB:
        case OP_BINARY_MUL:
        case OP_BINARY_TRUEDIV:
        case OP_BINARY_FLOORDIV:
        case OP_BINARY_MOD:
        case OP_BINARY_POW:
        case OP_BINARY_LSHIFT:
        case OP_BINARY_RSHIFT:
        case OP_BINARY_AND:
        case OP_BINARY_OR:
        case OP_BINARY_XOR:
        case OP_COMPARE_LT:
        case OP_COMPARE_LE:
        case OP_COMPARE_EQ:
        case OP_COMPARE_NE:
        case OP_COMPARE_GT:
        case OP_COMPARE_GE:
        case OP_IS_OP:
        case OP_CONTAINS_OP:
        case OP_JUMP_FORWARD:
        case OP_POP_JUMP_IF_FALSE:
        case OP_POP_JUMP_IF_TRUE:
        case OP_JUMP_IF_TRUE_OR_POP:
        case OP_JUMP_IF_FALSE_OR_POP:
        case OP_SHORTCUT_IF_FALSE_OR_POP:
        case OP_LOOP_BREAK:
        case OP_RETURN_VALUE:
        case OP_UNARY_NEGATIVE:
        case OP_UNARY_NOT:
        case OP_UNARY_INVERT:
        case OP_UNARY_POSITIVE:
        case OP_GET_ITER:
        case OP_UNPACK_SEQUENCE:
        case OP_RAISE_ASSERT: return true;
        case OP_CALL: /* the callee is a value read from globals: validated */
        case OP_LOOP_CONTINUE:
        case OP_FOR_ITER: *worth = true; return true;
        default: return false;
    }
}

#define MEMO_MAX_DEPS 32

/* Source operation `i` of a function: its parser HIR, or reconstructed. */
static bool memo_source_op(const CodeObject* co, const PyHirSourceOp* source, int count, int i, PyHirSourceOp* out) {
    if(i < 0 || i >= count) return false;
    if(source) {
        *out = source[i];
        return true;
    }
    return PyHirSource__get(co, i, out);
}

static bool memo_add_method(uint16_t* names, uint8_t* count, uint16_t name) {
    for(unsigned j = 0; j < *count; j++)
        if(names[j] == name) return true;
    if(*count == FUNCDECL_MEMO_METHODS) return false;
    names[(*count)++] = name;
    return true;
}

static bool memo_add_gmethod(FuncDecl* decl, uint16_t global, uint16_t name) {
    for(unsigned j = 0; j < decl->memo_gmethod_count; j++)
        if(decl->memo_gmethods[j][0] == global && decl->memo_gmethods[j][1] == name) return true;
    if(decl->memo_gmethod_count == FUNCDECL_MEMO_METHODS) return false;
    decl->memo_gmethods[decl->memo_gmethod_count][0] = global;
    decl->memo_gmethods[decl->memo_gmethod_count++][1] = name;
    return true;
}

static void memo_analyze_body(FuncDecl* decl, const PyHirSourceOp* source, int count, uint8_t* targets);

static void memo_analyze_decl(FuncDecl* decl, const PyHirSourceOp* source, int count) {
    if(decl->memo_analyzed || count <= 0) return;
    decl->memo_analyzed = 1;
    decl->memo_pure = 0;
    decl->memo_state = MEMO_OFF;
    decl->memo_receiver = MEMO_RECEIVER_NONE;
    decl->memo_loops = 0;
    decl->memo_method_count = 0;
    decl->memo_gmethod_count = 0;
    decl->memo_key_count = 0;
    if(decl->type != FuncType_SIMPLE && decl->type != FuncType_NORMAL) return;
    /* Nested functions read every free name through closures/LOAD_NONLOCAL. */
    if(decl->nested || decl->code.is_outline) return;
    c11__foreach(FuncDeclKwArg, &decl->kwargs, kv) {
        /* A shared mutable default would be hidden state; a default evaluated
         * at definition time differs per function object. */
        if(kv->dynamic || !memo_immutable_const(&kv->value, 0)) return;
    }
    /* Branch targets: a LOAD_METHOD one of them reaches may find any object
     * below it, not the receiver loaded right before. */
    uint8_t* targets = calloc((size_t)count, 1);
    if(targets == NULL) return; /* Optional optimization: fail closed. */
    memo_analyze_body(decl, source, count, targets);
    free(targets);
}

static void memo_analyze_body(FuncDecl* decl, const PyHirSourceOp* source, int count, uint8_t* targets) {
    const CodeObject* co = &decl->code;
    for(int i = 0; i < count; ++i) {
        PyHirSourceOp entry;
        if(!memo_source_op(co, source, count, i, &entry)) return;
        if(entry.target >= 0 && entry.target < count) targets[entry.target] = 1;
    }
    const int receiver = decl->args.length > 0 ? c11__getitem(int, &decl->args, 0) : -1;
    bool worth = false, receiver_calls = false, receiver_read = false;
    uint64_t read[4] = {0, 0, 0, 0}; /* locals LOAD_FAST reads (the first 256) */
    uint16_t globals[MEMO_MAX_DEPS];
    unsigned global_count = 0;
    for(int i = 0; i < count; ++i) {
        PyHirSourceOp entry, next;
        if(!memo_source_op(co, source, count, i, &entry)) return;
        const Opcode op = (Opcode)entry.opcode;
        const uint16_t arg = entry.immediate;
        /* A method called on the receiver or on a global (a class): the
         * LOAD_METHOD right after the load, which no branch reaches. */
        if(((op == OP_LOAD_FAST && (int)arg == receiver) || op == OP_LOAD_GLOBAL || op == OP_LOAD_NONLOCAL) &&
           memo_source_op(co, source, count, i + 1, &next) && next.opcode == OP_LOAD_METHOD && !targets[i + 1]) {
            if(next.immediate >= co->names.length) return;
            if(op == OP_LOAD_FAST) {
                if(!memo_add_method(decl->memo_methods, &decl->memo_method_count, next.immediate)) return;
                receiver_calls = true;
            } else {
                if(arg >= co->names.length || !memo_add_gmethod(decl, arg, next.immediate)) return;
            }
            worth = true; /* a call follows */
            ++i;
            continue;
        }
        if(!memo_pure_opcode(op, &worth)) return;
        if(op == OP_FOR_ITER || op == OP_LOOP_CONTINUE) decl->memo_loops = 1;
        if(op == OP_LOAD_CONST &&
           (arg >= co->consts.length ||
            !memo_immutable_const(c11__at(py_TValue, &co->consts, arg), 0))) return;
        if(op == OP_LOAD_GLOBAL || op == OP_LOAD_NONLOCAL) {
            if(arg >= co->names.length) return;
            unsigned j = 0;
            while(j < global_count && globals[j] != arg) ++j;
            if(j == global_count) {
                /* Every unique global needs at least one runtime dependency.
                 * Larger summaries cannot satisfy the existing resolver limit. */
                if(global_count == MEMO_MAX_DEPS) return;
                globals[global_count++] = arg;
            }
        }
        if(op == OP_LOAD_FAST) {
            if((int)arg == receiver) receiver_read = true;
            if(arg < 256) read[arg >> 6] |= UINT64_C(1) << (arg & 63u);
        }
        /* Rebinding the receiver makes later calls on it go elsewhere. */
        if((op == OP_STORE_FAST || op == OP_DELETE_FAST) && (int)arg == receiver) receiver_read = true;
    }
    /* Methods called on the receiver and the receiver read as a value besides:
     * its state is an input no key holds. */
    if(receiver_calls && receiver_read) return;
    if(global_count <= 4) {
        memcpy(decl->memo_globals.small, globals, global_count * sizeof(*globals));
    } else {
        uint16_t* stored = py_malloc(global_count * sizeof(*stored));
        if(!stored) return; /* Optional optimization: fail closed. */
        memcpy(stored, globals, global_count * sizeof(*stored));
        decl->memo_globals.large = stored;
    }
    decl->memo_global_count = (uint8_t)global_count;
    decl->memo_pure = 1;
    decl->memo_receiver = receiver_calls ? MEMO_RECEIVER_CALLS
                          : receiver_read ? MEMO_RECEIVER_READ : MEMO_RECEIVER_NONE;
    /* The key: the parameters the body reads, in order (not a receiver). */
    unsigned keys = 0;
    bool fits = true;
    for(int k = 0; k < decl->args.length + decl->kwargs.length && fits; k++) {
        const int index = k < decl->args.length ? c11__getitem(int, &decl->args, k)
                                                : c11__at(FuncDeclKwArg, &decl->kwargs, k - decl->args.length)->index;
        if(index == receiver && receiver_calls) continue;
        if(index < 0 || index >= 256) {
            fits = false;
            break;
        }
        if((read[index >> 6] & (UINT64_C(1) << (index & 63))) == 0) continue; /* never read */
        if(keys == 2) fits = false;
        else decl->memo_key[keys++] = (uint8_t)index;
    }
    decl->memo_key_count = (uint8_t)keys;
    if(tinypy_memo_enabled && worth && fits && keys >= 1 && decl->starred_arg == -1 && decl->starred_kwarg == -1)
        decl->memo_state = MEMO_PENDING;
}

void Memo__analyze_source(FuncDecl* decl, const PyHirSourceOp* ops, int count) {
    memo_read_settings();
    if(decl && ops && count > 0) memo_analyze_decl(decl, ops, count);
}

void Memo__analyze_code(CodeObject* co) {
    memo_read_settings();
    for(int i = 0; i < co->func_decls.length; i++) {
        FuncDecl* decl = c11__getitem(FuncDecl_, &co->func_decls, i);
        memo_analyze_decl(decl, NULL, PyHirSource__count(&decl->code));
        Memo__analyze_code(&decl->code);
    }
}

/* ------------------------------------------------------------------------- */
/* Runtime tables                                                             */

#define MEMO_MAX_FUNCS 16
/* Distinct names a method table's functions call on the receiver. */
#define MEMO_MAX_SELF_NAMES 8
#define MEMO_MIN_CAPACITY 64u
/* Calls (cacheable or not) after which a table that never hit is switched off. */
#define MEMO_WINDOW 2048u

enum { KIND_EMPTY = 0, KIND_NONE = 1, KIND_BOOL = 2, KIND_INT = 3, KIND_FLOAT = 4 };

typedef struct MemoDep {
    PyObject* owner; /* the module whose namespace `dict` is */
    NameDict* dict;
    uint64_t version;
    py_Name name;
    int32_t index; /* -1: only guards that `name` stays absent from `dict` */
    py_TValue value;
} MemoDep;

typedef struct MemoEntry {
    uint64_t a, b;
    uint64_t value;
    uint32_t hash;
    uint8_t kinds; /* KIND_* of argument 0 | argument 1 << 4; 0: empty slot */
    uint8_t vkind;
    uint16_t pad;
} MemoEntry;

struct MemoTable {
    MemoTable* next;
    VM* vm;
    FuncDecl* decl;
    NameDict* globals;
    MemoEntry* entries;
    uint32_t capacity, count;
    MemoDep* deps;
    int dep_count;
    uint32_t epoch;
    uint64_t type_version; /* entries were computed under these type namespaces */
    uint64_t probes, hits, bypasses;
    uint8_t nparams;
    uint8_t param_index[2];
    bool recursive, stale, disabled, full;
    /* A method's table (FuncDecl::memo_receiver): the receiver's local, and the
     * class its calls on it resolved in (the first receiver's). `types`: some
     * lookup went through a class namespace, redone when type_version moves. */
    bool receiver, types;
    uint8_t recv_index;
    py_Type owner;
    uint8_t self_name_count;
    py_Name self_names[MEMO_MAX_SELF_NAMES]; /* called on the receiver: its attributes must not shadow them */
    const Shape* clean_shape;                /* a receiver shape known to have none of them */
};

static bool memo_same(const py_TValue* x, const py_TValue* y) {
    if(x->type != y->type) return false;
    switch(x->type) {
        case tp_NoneType: return true;
        case tp_bool: return x->_bool == y->_bool;
        default: return x->_i64 == y->_i64;
    }
}

static int memo_kind(const py_TValue* v, uint64_t* word) {
    switch(v->type) {
        case tp_int: *word = (uint64_t)v->_i64; return KIND_INT;
        case tp_float: memcpy(word, &v->_f64, sizeof(*word)); return KIND_FLOAT;
        case tp_bool: *word = v->_bool ? 1u : 0u; return KIND_BOOL;
        case tp_NoneType: *word = 0; return KIND_NONE;
        default: return KIND_EMPTY;
    }
}

static void memo_value(int kind, uint64_t word, py_TValue* out) {
    switch(kind) {
        case KIND_INT: py_newint(out, (py_i64)word); break;
        case KIND_FLOAT: {
            py_f64 f;
            memcpy(&f, &word, sizeof(f));
            py_newfloat(out, f);
            break;
        }
        case KIND_BOOL: py_newbool(out, word != 0); break;
        default: py_newnone(out); break;
    }
}

static void memo_clear(MemoTable* t) {
    t->epoch++;
    t->count = 0;
    t->full = false;
    if(t->entries != NULL) memset(t->entries, 0, (size_t)t->capacity * sizeof(MemoEntry));
}

static void memo_disable(MemoTable* t) {
    t->disabled = true;
    t->epoch++;
    t->decl->memo_state = MEMO_OFF;
    free(t->entries);
    t->entries = NULL;
    t->capacity = t->count = 0;
    free(t->deps);
    t->deps = NULL;
    t->dep_count = 0;
}

typedef struct MemoResolve {
    MemoDep deps[MEMO_MAX_DEPS];
    int count;
    const Function* funcs[MEMO_MAX_FUNCS];
    bool bound[MEMO_MAX_FUNCS]; /* called with the table's receiver as its first argument */
    int nfuncs;
    py_Name self_names[MEMO_MAX_SELF_NAMES];
    int self_name_count;
    bool recursive, types;
    bool loops; /* one of the builtins it calls walks an iterable */
} MemoResolve;

static bool memo_add_dep(MemoResolve* r, PyObject* owner, NameDict* dict, py_Name name, int index) {
    for(int i = 0; i < r->count; i++)
        if(r->deps[i].dict == dict && r->deps[i].name == name && r->deps[i].index == index) return true;
    if(r->count == MEMO_MAX_DEPS) return false;
    MemoDep* d = &r->deps[r->count++];
    d->owner = owner;
    d->dict = dict;
    d->version = dict->version;
    d->name = name;
    d->index = index;
    if(index >= 0) d->value = dict->items[index].value;
    else py_newnil(&d->value);
    return true;
}

/* Pure function `g` is reached (bound: with the receiver as its first
 * argument); its own globals and calls are resolved in turn. */
static bool memo_add_func(MemoResolve* r, const FuncDecl* root, const Function* g, bool bound) {
    if(g->decl == NULL || !g->decl->memo_pure || g->cfunc != NULL || g->closure != NULL ||
       g->globals.type != tp_module)
        return false;
    if(g->decl == root) r->recursive = true;
    for(int i = 0; i < r->nfuncs; i++)
        if(r->funcs[i] == g && r->bound[i] == bound) return true;
    if(r->nfuncs == MEMO_MAX_FUNCS) return false;
    r->bound[r->nfuncs] = bound;
    r->funcs[r->nfuncs++] = g;
    return true;
}

/* May a memoized function call or read this global value? */
static bool memo_allowed_value(VM* vm, MemoResolve* r, const FuncDecl* root, const py_TValue* v) {
    switch(v->type) {
        case tp_NoneType:
        case tp_bool:
        case tp_int:
        case tp_float:
        case tp_str: return true;
        default: break;
    }
    for(int i = 0; i < vm->memo_builtin_count; i++) {
        if(!memo_same(v, &vm->memo_builtins[i])) continue;
        if((vm->memo_builtin_loops >> i) & 1u) r->loops = true;
        return true;
    }
    if(v->type != tp_function) return false;
    return memo_add_func(r, root, py_touserdata((py_Ref)v), false);
}

/* May a memoized function call this class attribute? A pure function, bound to
 * the receiver when read from it (else unbound), or a staticmethod of one. */
static bool memo_allowed_method(MemoResolve* r, const FuncDecl* root, py_Ref v, bool bound) {
    if(v->type == tp_staticmethod) {
        v = py_getslot(v, 0);
        bound = false;
    }
    if(v->type != tp_function) return false;
    return memo_add_func(r, root, py_touserdata(v), bound);
}

/* A Python class whose instances and class attributes are looked up as
 * tinypy_loadmethod does it for them, with no hook of its own. */
static bool memo_class_ok(const py_TypeInfo* ti) {
    return ti != NULL && ti->is_python && ti->getattribute == NULL && ti->getunboundmethod == NULL;
}

static bool memo_add_self_name(MemoResolve* r, py_Name name) {
    for(int i = 0; i < r->self_name_count; i++)
        if(r->self_names[i] == name) return true;
    if(r->self_name_count == MEMO_MAX_SELF_NAMES) return false;
    r->self_names[r->self_name_count++] = name;
    return true;
}

/* The global `name` as a function of module `owner` sees it (its namespace,
 * then builtins) into *out, with the dependencies that keep it so; *out NULL
 * when it is undefined (a NameError: such calls never return). */
static bool memo_lookup_global(MemoResolve* r, PyObject* owner, NameDict* dict, PyObject* builtins_owner,
                               NameDict* builtins, py_Name name, py_TValue** out) {
    *out = NULL;
    int index = NameDict__find_index(dict, name);
    if(index >= 0) {
        if(!memo_add_dep(r, owner, dict, name, index)) return false;
        *out = &dict->items[index].value;
        return true;
    }
    /* A builtin, as long as the module does not define the name. */
    if(!memo_add_dep(r, owner, dict, name, -1)) return false;
    index = NameDict__find_index(builtins, name);
    if(index < 0) return true;
    if(!memo_add_dep(r, builtins_owner, builtins, name, index)) return false;
    *out = &builtins->items[index].value;
    return true;
}

/* The dependencies of `fn`: every global read by it and by the pure functions
 * it reaches, and the methods they call, on the receiver (of class `owner`)
 * and on classes read from globals. False when one of them is not allowed. */
static bool memo_resolve(VM* vm, const Function* fn, py_Type owner, MemoResolve* r) {
    memset(r, 0, sizeof(*r));
    r->bound[0] = fn->decl->memo_receiver == MEMO_RECEIVER_CALLS;
    r->funcs[r->nfuncs++] = fn;
    PyObject* builtins_owner = vm->builtins->_obj;
    NameDict* builtins = PyObject__dict(builtins_owner);
    for(int f = 0; f < r->nfuncs; f++) {
        const Function* g = r->funcs[f];
        if(g->globals.type != tp_module) return false;
        PyObject* module = g->globals._obj;
        NameDict* dict = PyObject__dict(module);
        const FuncDecl* d = g->decl;
        const CodeObject* co = &d->code;
        if(!d->memo_analyzed || !d->memo_pure) return false;
        /* Bound to the receiver, a function may only call methods on it; called
         * unbound, none on its first argument (an arbitrary value then). */
        if(r->bound[f] ? d->memo_receiver == MEMO_RECEIVER_READ : d->memo_method_count > 0) return false;
        const uint16_t* globals = d->memo_global_count <= 4 ? d->memo_globals.small : d->memo_globals.large;
        for(unsigned j = 0; j < d->memo_global_count; ++j) {
            py_TValue* v;
            if(!memo_lookup_global(r, module, dict, builtins_owner, builtins,
                                   c11__getitem(py_Name, &co->names, globals[j]), &v) ||
               (v != NULL && !memo_allowed_value(vm, r, fn->decl, v)))
                return false;
        }
        if(r->bound[f] && d->memo_method_count > 0) {
            /* self.m(...): through the receiver's class, as tinypy_loadmethod. */
            py_TypeInfo* ti = owner > 0 ? tinypy_typeinfo(owner) : NULL;
            if(!memo_class_ok(ti)) return false;
            r->types = true;
            for(unsigned j = 0; j < d->memo_method_count; ++j) {
                const py_Name name = c11__getitem(py_Name, &co->names, d->memo_methods[j]);
                if(!memo_add_self_name(r, name)) return false;
                py_ItemRef v = tinypy_tpfindname(ti, name);
                if(v != NULL && !memo_allowed_method(r, fn->decl, v, true)) return false; /* NULL: AttributeError */
            }
        }
        for(unsigned j = 0; j < d->memo_gmethod_count; ++j) {
            /* Class.m(...) on a class read from globals: m unbound. */
            py_TValue* cls;
            if(!memo_lookup_global(r, module, dict, builtins_owner, builtins,
                                   c11__getitem(py_Name, &co->names, d->memo_gmethods[j][0]), &cls))
                return false;
            if(cls == NULL) continue; /* NameError */
            const py_Name name = c11__getitem(py_Name, &co->names, d->memo_gmethods[j][1]);
            /* A plain class (no metaclass of its own) that defines a name its
             * metaclass does not (whose data descriptors would come first). */
            if(cls->type != tp_type || tinypy_tpfindname(tinypy_typeinfo(tp_type), name) != NULL) return false;
            py_TypeInfo* ti = py_touserdata(cls);
            if(!memo_class_ok(ti)) return false;
            r->types = true;
            py_ItemRef v = tinypy_tpfindname(ti, name);
            if(v != NULL && !memo_allowed_method(r, fn->decl, v, false)) return false;
        }
    }
    return true;
}

static void memo_adopt(MemoTable* t, const MemoResolve* r) {
    free(t->deps);
    t->deps = NULL;
    t->dep_count = r->count;
    if(r->count > 0) {
        t->deps = malloc((size_t)r->count * sizeof(MemoDep));
        if(t->deps == NULL) c11__abort("memo: out of memory");
        memcpy(t->deps, r->deps, (size_t)r->count * sizeof(MemoDep));
    }
    t->recursive = r->recursive;
    t->types = r->types;
    t->self_name_count = (uint8_t)r->self_name_count;
    memcpy(t->self_names, r->self_names, sizeof(py_Name) * (size_t)r->self_name_count);
    t->clean_shape = NULL;
    t->stale = false;
}

static bool memo_deps_current(const MemoTable* t) {
    if(t->stale) return false;
    for(int i = 0; i < t->dep_count; i++) {
        const MemoDep* d = &t->deps[i];
        if(d->dict->version != d->version) return false;
        if(d->index >= 0 && !memo_same(&d->dict->items[d->index].value, &d->value)) return false;
    }
    return true;
}

/* A namespace changed: keep the entries only if every dependency still holds
 * the same value. */
static TINYPY_REGVM_NOINLINE bool memo_refresh(VM* vm, MemoTable* t, const Function* fn) {
    MemoResolve r;
    if(!memo_resolve(vm, fn, t->owner, &r)) {
        memo_disable(t);
        return false;
    }
    bool same = !t->stale && r.count == t->dep_count;
    for(int i = 0; same && i < r.count; i++) {
        const MemoDep *x = &r.deps[i], *y = &t->deps[i];
        same = x->dict == y->dict && x->name == y->name && (x->index < 0) == (y->index < 0) &&
               (x->index < 0 || memo_same(&x->value, &y->value));
    }
    if(!same) memo_clear(t);
    memo_adopt(t, &r);
    return true;
}

static TINYPY_REGVM_NOINLINE MemoTable* memo_activate(VM* vm, const Function* fn, const py_TValue* locals) {
    FuncDecl* decl = fn->decl;
    MemoTable* t = calloc(1, sizeof(MemoTable));
    if(t == NULL) c11__abort("memo: out of memory");
    t->vm = vm;
    t->decl = decl;
    t->next = vm->memo_tables;
    vm->memo_tables = t;
    decl->memo = t;
    decl->memo_state = MEMO_ACTIVE;

    for(int i = 0; i < decl->memo_key_count && i < 2; i++) t->param_index[i] = decl->memo_key[i];
    t->nparams = decl->memo_key_count < 2 ? decl->memo_key_count : 2;
    if(decl->memo_receiver == MEMO_RECEIVER_CALLS) {
        /* A method: its table is for the class of this first receiver. */
        t->receiver = true;
        t->recv_index = (uint8_t)c11__getitem(int, &decl->args, 0);
        t->owner = locals[t->recv_index].type;
    }

    MemoResolve r;
    /* Without a loop, a hit saves only calls: worth it when one goes to a
     * Python function (itself included), not when all are builtins (abs, min,
     * a constructor), cheaper than the lookup. */
    if(fn->globals.type != tp_module || !memo_resolve(vm, fn, t->owner, &r) ||
       (!decl->memo_loops && !r.recursive && r.nfuncs <= 1 && !r.loops)) {
        memo_disable(t);
        return t;
    }
    t->globals = PyObject__dict(fn->globals._obj);
    memo_adopt(t, &r);
    return t;
}

/* MEMO_WINDOW calls without a single hit: the table only costs time. */
static bool memo_never_hits(const MemoTable* t) {
    return t->hits == 0 && t->probes + t->bypasses >= MEMO_WINDOW;
}

static int memo_bypass(MemoTable* t) {
    t->bypasses++;
    if(memo_never_hits(t)) memo_disable(t);
    return MEMO_BYPASS;
}

/* A method's receiver: of the table's class, with no attribute of its own
 * named like a method called on it (an instance attribute shadows those). */
static bool memo_receiver_ok(MemoTable* t, const py_TValue* recv) {
    if(recv->type != t->owner) return false;
    if(t->self_name_count == 0 || !recv->is_ptr) return true;
    PyObject* obj = recv->_obj;
    if(obj->slots == TINYPY_OBJ_SHAPED_SLOTS) {
        /* Shapes are immutable: one without the names stays without them. */
        const Shape* shape = ShapeStorage__shape(ShapeObject__storage(obj));
        if(shape == t->clean_shape) return true;
        for(int i = 0; shape != NULL && i < t->self_name_count; i++)
            if(Shape__lookup(shape, t->self_names[i]) >= 0) return false;
        t->clean_shape = shape;
        return true;
    }
    if(obj->slots == TINYPY_OBJ_DICT_SLOTS) {
        for(int i = 0; i < t->self_name_count; i++)
            if(py_getdict((py_Ref)recv, t->self_names[i]) != NULL) return false;
    }
    return true;
}

int Memo__probe(VM* vm, const Function* fn, const py_TValue* locals, MemoCall* call, py_TValue* out) {
    MemoTable* t = fn->decl->memo;
    if(t == NULL) t = memo_activate(vm, fn, locals);
    if(t->disabled || t->vm != vm || vm->trace_info.func != NULL) return MEMO_BYPASS;
    if(fn->closure != NULL || fn->cfunc != NULL || fn->globals.type != tp_module ||
       PyObject__dict(fn->globals._obj) != t->globals)
        return memo_bypass(t);

    uint64_t words[2] = {0, 0};
    uint32_t kinds = 0;
    for(int i = 0; i < t->nparams; i++) {
        const int kind = memo_kind(&locals[t->param_index[i]], &words[i]);
        if(kind == KIND_EMPTY) return memo_bypass(t);
        kinds |= (uint32_t)kind << (4 * i);
    }
    if(!memo_deps_current(t) && !memo_refresh(vm, t, fn)) return MEMO_BYPASS;
    /* Any write to a type's namespace may change what an operator, subscript or
     * builtin does on these values (e.g. tuple.__getitem__ replaced), and what
     * the method calls find. */
    if(TINYPY_REGVM_UNLIKELY(t->type_version != vm->type_version)) {
        if(t->types && !memo_refresh(vm, t, fn)) return MEMO_BYPASS;
        memo_clear(t);
        t->type_version = vm->type_version;
    }
    if(t->receiver && !memo_receiver_ok(t, &locals[t->recv_index])) return memo_bypass(t);

    const uint64_t key[3] = {words[0], words[1], kinds};
    const uint64_t hash = XXH3_64bits(key, sizeof(key));
    t->probes++;
    if(t->count != 0) {
        const uint32_t mask = t->capacity - 1;
        for(uint32_t i = (uint32_t)hash & mask;; i = (i + 1) & mask) {
            const MemoEntry* e = &t->entries[i];
            if(e->kinds == KIND_EMPTY) break;
            if(e->kinds == kinds && e->a == words[0] && e->b == words[1]) {
                t->hits++;
                memo_value(e->vkind, e->value, out);
                return MEMO_HIT;
            }
        }
    }
    if(memo_never_hits(t)) {
        memo_disable(t);
        return MEMO_BYPASS;
    }
    call->table = t;
    call->hash = hash;
    call->a = words[0];
    call->b = words[1];
    call->kinds = kinds;
    call->epoch = t->epoch;
    return MEMO_MISS;
}

/* Return whether this is a new key, so storing a result probes only once. */
static bool memo_insert(MemoEntry* entries, uint32_t capacity, const MemoEntry* entry) {
    const uint32_t mask = capacity - 1;
    for(uint32_t i = entry->hash & mask;; i = (i + 1) & mask) {
        MemoEntry* e = &entries[i];
        if(e->kinds == KIND_EMPTY || (e->kinds == entry->kinds && e->a == entry->a && e->b == entry->b)) {
            const bool added = e->kinds == KIND_EMPTY;
            *e = *entry;
            return added;
        }
    }
}

void Memo__store(const MemoCall* call, const py_TValue* result) {
    MemoTable* t = call->table;
    /* Disabled, cleared or invalidated while the call ran. */
    if(t->disabled || t->epoch != call->epoch) return;
    uint64_t word;
    const int vkind = memo_kind(result, &word);
    if(vkind == KIND_EMPTY) return; /* only GC-free results are kept */
    if(t->count >= TINYPY_MEMO_MAX_ENTRIES) {
        t->full = true; /* stop memoizing new arguments */
        return;
    }
    if((t->count + 1) * 2 > t->capacity) {
        const uint32_t capacity = t->capacity == 0 ? MEMO_MIN_CAPACITY : t->capacity * 2;
        MemoEntry* entries = calloc(capacity, sizeof(MemoEntry));
        if(entries == NULL) return;
        for(uint32_t i = 0; i < t->capacity; i++)
            if(t->entries[i].kinds != KIND_EMPTY) memo_insert(entries, capacity, &t->entries[i]);
        free(t->entries);
        t->entries = entries;
        t->capacity = capacity;
    }
    const MemoEntry entry = {call->a, call->b, word, (uint32_t)call->hash, (uint8_t)call->kinds,
                             (uint8_t)vkind, 0};
    /* Count only new keys (a nested call may have stored this one already). */
    t->count += memo_insert(t->entries, t->capacity, &entry) ? 1u : 0u;
}

/* Where native code reads a table's probe count (Memo__guards_calls in line). */
size_t Memo__probes_offset(void) {
    _Static_assert(sizeof(((MemoTable*)0)->probes) == sizeof(uint64_t), "probes is read as a word");
    return offsetof(MemoTable, probes);
}

bool Memo__guards_calls(const FuncDecl* decl) {
    if(decl->memo_state == MEMO_OFF) return false;
    const MemoTable* t = decl->memo;
    /* Never called yet, or called with cacheable arguments at least once. */
    return t == NULL || (!t->disabled && t->probes > 0);
}

/* Memoized calls happened, without a hit yet, and the table is still on. */
static bool memo_undecided(const FuncDecl* decl) {
    const MemoTable* t = decl->memo;
    if(decl->memo_state != MEMO_ACTIVE || t == NULL || t->disabled || t->probes == 0) return false;
    return t->hits == 0 && t->probes + t->bypasses < MEMO_WINDOW;
}

bool Memo__defers_jit(const RegCode* code) {
    for(int i = 0; i < code->inline_caches.length; i++) {
        const RegInlineCache* cache = c11__at(RegInlineCache, &code->inline_caches, i);
        if(cache->kind == REG_IC_KIND_CALL && cache->variant == REG_CALL_CACHE_PY_SIMPLE &&
           cache->guard1 != 0 && memo_undecided((const FuncDecl*)cache->guard1))
            return true;
    }
    return false;
}

/* ------------------------------------------------------------------------- */
/* VM integration                                                             */

void Memo__init_vm(VM* vm) {
    memo_read_settings();
    /* sum, all and any were pure Python functions of builtins.py before they were native. */
    static const char* names[] = {"abs",   "min", "max",   "len",   "hash",  "divmod",
                                  "round", "chr", "ord",   "pow",   "int",   "float",
                                  "bool",  "str", "tuple", "range", "isinstance",
                                  "sum",   "all", "any"};
    NameDict* builtins = PyObject__dict(vm->builtins->_obj);
    vm->memo_builtin_count = 0;
    vm->memo_builtin_loops = 0;
    for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        py_TValue* v = NameDict__try_get(builtins, py_name(names[i]));
        if(v == NULL || vm->memo_builtin_count == (int)c11__count_array(vm->memo_builtins)) continue;
        if(strcmp(names[i], "sum") == 0 || strcmp(names[i], "all") == 0 || strcmp(names[i], "any") == 0)
            vm->memo_builtin_loops |= UINT32_C(1) << vm->memo_builtin_count;
        vm->memo_builtins[vm->memo_builtin_count++] = *v;
    }
}

static bool memo_alive(const VM* vm, const PyObject* obj) {
    return PyObject__gc_is_marked(obj, vm->heap.marker.mark_state);
}

void Memo__after_mark(VM* vm) {
    for(MemoTable* t = vm->memo_tables; t != NULL; t = t->next) {
        if(t->disabled || t->stale) continue;
        for(int i = 0; i < t->dep_count; i++) {
            MemoDep* d = &t->deps[i];
            /* Evacuation moved it: follow (the old copy is freed by the sweep). */
            if(PyObject__is_forwarded(d->owner)) d->owner = PyObject__forwardee(d->owner);
            if(d->value.is_ptr && PyObject__is_forwarded(d->value._obj))
                d->value._obj = PyObject__forwardee(d->value._obj);
            /* A dead dependency means its binding changed; its address may be
             * reused, so identity comparisons are no longer meaningful. */
            if(!memo_alive(vm, d->owner) || (d->value.is_ptr && !memo_alive(vm, d->value._obj))) {
                t->stale = true;
                memo_clear(t);
                break;
            }
        }
    }
}

void Memo__release(FuncDecl* decl) {
    if(decl->memo_global_count > 4) py_free(decl->memo_globals.large);
    memset(&decl->memo_globals, 0, sizeof(decl->memo_globals));
    decl->memo_global_count = 0;
    MemoTable* t = decl->memo;
    if(t == NULL) return;
    decl->memo = NULL;
    decl->memo_state = MEMO_OFF;
    VM* vm = t->vm;
    for(MemoTable** link = &vm->memo_tables; *link != NULL; link = &(*link)->next) {
        if(*link == t) {
            *link = t->next;
            break;
        }
    }
    free(t->entries);
    free(t->deps);
    free(t);
}

void Memo__report(VM* vm) {
    if(!memo_stats) return;
    for(MemoTable* t = vm->memo_tables; t != NULL; t = t->next) {
        fprintf(stderr,
                "[memo] %s: %s%s%s probes=%llu hits=%llu bypasses=%llu entries=%u%s\n",
                t->decl->code.name->data, t->disabled ? "off" : "on",
                t->recursive ? " recursive" : "", t->receiver ? " method" : "", (unsigned long long)t->probes,
                (unsigned long long)t->hits, (unsigned long long)t->bypasses, t->count,
                t->full ? " (full)" : "");
    }
}
