#include "tinypy/compiler/compiler.h"
#include "tinypy/interpreter/intops.h"
#include "tinypy/compiler/buffer.h"
#include "tinypy/compiler/hir_parser.h"
#include "tinypy/interpreter/memo.h"
#if TINYPY_HIR_PARSER_EAGER
#include "tinypy/interpreter/regvm.h"
#endif
#include "tinypy/interpreter/vm.h" /* vm->compile_roots */
#include "tinypy/common/vector.h"
#include "tinypy/common/small_map.h"
#include "tinypy/common/name.h"
#include "tinypy/compiler/lexer.h"
#include "tinypy/objects/base.h"
#include "tinypy/objects/codeobject.h"
#include "tinypy/objects/sourcedata.h"
#include "tinypy/common/sstream.h"
#include "tinypy/interpreter/pattern.h"
#include <assert.h>
#include <stdbool.h>

/* expr.h */
typedef struct Expr Expr;
typedef struct Ctx Ctx;

typedef struct ExprVt {
    /* emit */
    void (*emit_)(Expr*, Ctx*);
    bool (*emit_del)(Expr*, Ctx*);
    bool (*emit_store)(Expr*, Ctx*);
    void (*emit_inplace)(Expr*, Ctx*);
    bool (*emit_istore)(Expr*, Ctx*);
    /* reflections */
    bool is_literal;
    bool is_name;     // NameExpr
    bool is_tuple;    // TupleExpr
    bool is_attrib;   // AttribExpr
    bool is_subscr;   // SubscrExpr
    bool is_starred;  // StarredExpr
    bool is_binary;   // BinaryExpr
    bool is_ternary;  // TernaryExpr
} ExprVt;

#define vtcall(f, self, ctx) ((self)->vt->f((self), (ctx)))
#define vtemit_(self, ctx) vtcall(emit_, (self), (ctx))
#define vtemit_del(self, ctx) ((self)->vt->emit_del ? vtcall(emit_del, self, ctx) : false)
#define vtemit_store(self, ctx) ((self)->vt->emit_store ? vtcall(emit_store, self, ctx) : false)
#define vtemit_inplace(self, ctx)                                                                  \
    ((self)->vt->emit_inplace ? vtcall(emit_inplace, self, ctx) : vtemit_(self, ctx))
#define vtemit_istore(self, ctx)                                                                   \
    ((self)->vt->emit_istore ? vtcall(emit_istore, self, ctx) : vtemit_store(self, ctx))

#define EXPR_COMMON_HEADER                                                                         \
    const ExprVt* vt;                                                                              \
    int line;

typedef struct Expr {
    EXPR_COMMON_HEADER
} Expr;

/* context.h */
static uint64_t const_string_hash(const void* key, uint64_t seed) {
    const c11_sv* sv = key;
    return small_map_hash_bytes(sv->data, sv->size, seed);
}

static bool const_string_equal(const void* a, const void* b) {
    return c11__sveq(*(const c11_sv*)a, *(const c11_sv*)b);
}

SMALL_MAP_DEFINE_EX(ConstStringMap, c11_sv, int, 4, 16, const_string_hash, const_string_equal);

typedef struct FinallyClause {
    int block;
    int body;  // ':' token; the suite is replayed on non-local exits
} FinallyClause;

typedef struct Ctx {
    FrontendArena* arena;
    PyHirParser hir;
    CodeObject* co;  // 1 CodeEmitContext <=> 1 CodeObject*
    FuncDecl* func;  // optional, weakref
    py_Name n_self;
    int level;
    int curr_iblock;
    bool is_compiling_class;
    /* A module-level loop compiled as a synthetic function: every name stays global. */
    bool is_outline;
    bool is_genexpr;
    bool genexpr_lexical;
    bool genexpr_await;
    c11_vector /*T=Expr_p*/ s_expr;
    c11_smallmap_n2d global_names;
    ConstStringMap co_consts_string_dedup_map;  // constant index; keys live in the frontend arena
    c11_vector /*T=FinallyClause, arena-owned*/ finalizers;
    c11_smallmap_n2d capture_requests;  // arena-owned names requiring shared cells
    c11_smallmap_n2d walrus_targets;    // assignments to the enclosing scope
    c11_smallmap_n2d nonlocal_names;    // `nonlocal` declarations of this function
    /* Targets of the comprehensions being emitted inline, innermost last:
     * inside one, the name is the hidden local `slot` (comp_scope_push). */
    c11_vector /*T=CompVar, arena-owned*/ comp_vars;
    /* Result locals in use by inline comprehensions with several clauses. */
    int comp_acc;
    /* The names the class body being compiled has bound so far: inside a
     * function they are read from the class, not from the function. */
    c11_smallmap_n2d class_names;
} Ctx;

/* A name at the top level of exec/eval code lives in the frame's namespace
 * (LOAD_NAME: locals, then globals), unless the code declared it global. */
static bool Ctx__dynamic_name(const Ctx* self, py_Name name) {
    return self->co->src->is_dynamic && self->func == NULL &&
           !c11_smallmap_n2d__contains(&self->global_names, name);
}

/* The class body binds `name` (STORE_CLASS_ATTR). */
static void Ctx__emit_class_attr(Ctx* self, py_Name name, int line);

typedef struct CompVar {
    py_Name name;
    int slot;
} CompVar;

/* The hidden local of comprehension target `name` at this point, or -1. */
static int Ctx__comp_slot(const Ctx* self, py_Name name) {
    for(int i = self->comp_vars.length - 1; i >= 0; i--) {
        const CompVar* var = c11__at(CompVar, &self->comp_vars, i);
        if(var->name == name) return var->slot;
    }
    return -1;
}

typedef struct Expr Expr;

static void Ctx__ctor(Ctx* self, FrontendArena* arena, CodeObject* co, FuncDecl* func, int level, py_Name n_self);
static int Ctx__enter_block(Ctx* self, CodeBlockType type);
static void Ctx__exit_block(Ctx* self);
static int Ctx__emit_(Ctx* self, Opcode opcode, uint16_t arg, int line);
static int Ctx__count(const Ctx* self);
static int Ctx__emit_int(Ctx* self, int64_t value, int line);
static void bigint_literal(const TokenValue* value, bool negated, py_Ref out);
static int Ctx__emit_name(Ctx* self, py_Name name, int line);
static void Ctx__patch_jump(Ctx* self, int index);
static void Ctx__emit_jump(Ctx* self, int target, int line);
static int Ctx__add_varname(Ctx* self, py_Name name);
static int Ctx__add_name(Ctx* self, py_Name name);
static int Ctx__add_const(Ctx* self, py_Ref);
static int Ctx__add_const_string(Ctx* self, c11_sv);
static void Ctx__emit_store_name(Ctx* self, NameScope scope, py_Name name, int line);
static void Ctx__s_emit_top(Ctx*);     // emit top -> pop
static void Ctx__s_push(Ctx*, Expr*);  // push
static Expr* Ctx__s_top(Ctx*);         // top
static int Ctx__s_size(Ctx*);          // size
static void Ctx__s_pop(Ctx*);          // pop
static Expr* Ctx__s_popx(Ctx*);        // pop move
static void Ctx__s_emit_decorators(Ctx*, int count);
static void Ctx__emit_cond(Ctx* ctx, Expr* e, bool jump_if, c11_vector* patches);
static c11_vector Ctx__patches(void);
static void Ctx__patch_jumps(Ctx* ctx, const c11_vector* patches);

/* expr.c */
typedef struct NameExpr {
    EXPR_COMMON_HEADER
    py_Name name;
    NameScope scope;
} NameExpr;

void NameExpr__emit_(Expr* self_, Ctx* ctx) {
    NameExpr* self = (NameExpr*)self_;
    if(ctx->comp_vars.length) {
        int slot = Ctx__comp_slot(ctx, self->name);
        if(slot >= 0) {
            Ctx__emit_(ctx, OP_LOAD_FAST, slot, self->line);
            return;
        }
    }
    if(ctx->is_compiling_class && self->scope != NAME_GLOBAL &&
       c11_smallmap_n2d__contains(&ctx->class_names, self->name)) {
        /* A class body inside a function reads what it has bound itself. */
        Ctx__emit_(ctx, OP_LOAD_CLASS_GLOBAL, Ctx__add_name(ctx, self->name), self->line);
        return;
    }
    int index = c11_smallmap_n2d__get(&ctx->co->varnames_inv, self->name, -1);
    if(self->scope == NAME_LOCAL && index >= 0) {
        // we know this is a local variable
        Ctx__emit_(ctx, OP_LOAD_FAST, index, self->line);
    } else {
        Opcode op = ctx->level <= 1 ? OP_LOAD_GLOBAL : OP_LOAD_NONLOCAL;
        if(self->scope == NAME_GLOBAL) {
            if(ctx->is_genexpr) {
                op = OP_LOAD_GLOBAL;
            } else if(Ctx__dynamic_name(ctx, self->name)) {
                op = OP_LOAD_NAME;
            } else {
                if(ctx->is_compiling_class) {
                    // if we are compiling a class, we should use `OP_LOAD_CLASS_GLOBAL`
                    // this is for @property.setter
                    op = OP_LOAD_CLASS_GLOBAL;
                }
            }
        }
        Ctx__emit_(ctx, op, Ctx__add_name(ctx, self->name), self->line);
    }
}

bool NameExpr__emit_del(Expr* self_, Ctx* ctx) {
    NameExpr* self = (NameExpr*)self_;
    if(ctx->comp_vars.length) {
        int slot = Ctx__comp_slot(ctx, self->name);
        if(slot >= 0) {
            Ctx__emit_(ctx, OP_DELETE_FAST, slot, self->line);
            return true;
        }
    }
    switch(self->scope) {
        case NAME_LOCAL:
            Ctx__emit_(ctx, OP_DELETE_FAST, Ctx__add_varname(ctx, self->name), self->line);
            break;
        case NAME_GLOBAL: {
            Opcode op = Ctx__dynamic_name(ctx, self->name) ? OP_DELETE_NAME : OP_DELETE_GLOBAL;
            Ctx__emit_(ctx, op, Ctx__add_name(ctx, self->name), self->line);
            break;
        }
        case NAME_CLOSURE:
            /* An empty cell is an unbound name. */
            Ctx__emit_(ctx, OP_LOAD_NULL, BC_NOARG, self->line);
            Ctx__emit_(ctx, OP_STORE_CLOSURE, Ctx__add_name(ctx, self->name), self->line);
            break;
        default: c11__unreachable();
    }
    return true;
}

bool NameExpr__emit_store(Expr* self_, Ctx* ctx) {
    NameExpr* self = (NameExpr*)self_;
    if(ctx->comp_vars.length) {
        int slot = Ctx__comp_slot(ctx, self->name);
        if(slot >= 0) {
            Ctx__emit_(ctx, OP_STORE_FAST, slot, self->line);
            return true;
        }
    }
    if(ctx->is_compiling_class) {
        Ctx__emit_class_attr(ctx, self->name, self->line);
        return true;
    }
    Ctx__emit_store_name(ctx, self->scope, self->name, self->line);
    return true;
}

NameExpr* NameExpr__new(FrontendArena* arena, int line, py_Name name, NameScope scope) {
    const static ExprVt Vt = {.emit_ = NameExpr__emit_,
                              .emit_del = NameExpr__emit_del,
                              .emit_store = NameExpr__emit_store,
                              .is_name = true};
    NameExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(NameExpr));
    self->vt = &Vt;
    self->line = line;
    self->name = name;
    self->scope = scope;
    return self;
}

typedef struct StarredExpr {
    EXPR_COMMON_HEADER
    Expr* child;
    int level;
} StarredExpr;

void StarredExpr__emit_(Expr* self_, Ctx* ctx) {
    StarredExpr* self = (StarredExpr*)self_;
    vtemit_(self->child, ctx);
    Ctx__emit_(ctx, OP_UNARY_STAR, self->level, self->line);
}

bool StarredExpr__emit_store(Expr* self_, Ctx* ctx) {
    StarredExpr* self = (StarredExpr*)self_;
    if(self->level != 1) return false;
    // simply proxy to child
    return vtemit_store(self->child, ctx);
}

StarredExpr* StarredExpr__new(FrontendArena* arena, int line, Expr* child, int level) {
    const static ExprVt Vt = {.emit_ = StarredExpr__emit_,
                              .emit_store = StarredExpr__emit_store,
                              .is_starred = true};
    StarredExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(StarredExpr));
    self->vt = &Vt;
    self->line = line;
    self->child = child;
    self->level = level;
    return self;
}

// InvertExpr, NotExpr, NegatedExpr
// NOTE: NegatedExpr always contains a non-const child. Should not generate -1 or -0.1
typedef struct UnaryExpr {
    EXPR_COMMON_HEADER
    Expr* child;
    Opcode opcode;
} UnaryExpr;

static void UnaryExpr__emit_(Expr* self_, Ctx* ctx) {
    UnaryExpr* self = (UnaryExpr*)self_;
    vtemit_(self->child, ctx);
    Ctx__emit_(ctx, self->opcode, BC_NOARG, self->line);
}

UnaryExpr* UnaryExpr__new(FrontendArena* arena, int line, Expr* child, Opcode opcode) {
    const static ExprVt Vt = {.emit_ = UnaryExpr__emit_};
    UnaryExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(UnaryExpr));
    self->vt = &Vt;
    self->line = line;
    self->child = child;
    self->opcode = opcode;
    return self;
}

/* Module code (and its outlined loops): there is no coroutine to suspend. */
static bool Ctx__is_toplevel(const Ctx* ctx) { return ctx->func == NULL || ctx->is_outline; }

/* Waits for the awaitable on the stack and leaves its result. A coroutine
 * suspends on it (GET_AWAITABLE + AWAIT). Module code cannot suspend, so a
 * top-level await runs the awaitable to completion: the hidden builtin
 * `@await`, called on it. */
static void Ctx__emit_await(Ctx* ctx, int line) {
    if(!Ctx__is_toplevel(ctx)) {
        Ctx__emit_(ctx, OP_GET_AWAITABLE, BC_NOARG, line);
        Ctx__emit_(ctx, OP_AWAIT, BC_NOARG, line);
        return;
    }
    Ctx__emit_(ctx, OP_LOAD_GLOBAL, Ctx__add_name(ctx, py_name("@await")), line);  // [awaitable, f]
    Ctx__emit_(ctx, OP_ROT_TWO, BC_NOARG, BC_KEEPLINE);                            // [f, awaitable]
    Ctx__emit_(ctx, OP_LOAD_NULL, BC_NOARG, BC_KEEPLINE);                          // [f, awaitable, NULL]
    Ctx__emit_(ctx, OP_ROT_TWO, BC_NOARG, BC_KEEPLINE);                            // [f, NULL, awaitable]
    Ctx__emit_(ctx, OP_CALL, 1, BC_KEEPLINE);
}

/* `await child`, and the wait for an asynchronous comprehension's result. */
static void AwaitExpr__emit_(Expr* self_, Ctx* ctx) {
    UnaryExpr* self = (UnaryExpr*)self_;
    vtemit_(self->child, ctx);
    Ctx__emit_await(ctx, self->line);
}

static Expr* AwaitExpr__new(FrontendArena* arena, int line, Expr* child) {
    const static ExprVt Vt = {.emit_ = AwaitExpr__emit_};
    UnaryExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(UnaryExpr));
    self->vt = &Vt;
    self->line = line;
    self->child = child;
    self->opcode = OP_AWAIT;
    return (Expr*)self;
}

typedef struct FStringSpecExpr {
    EXPR_COMMON_HEADER
    Expr* child;
    c11_sv spec;
} FStringSpecExpr;

void FStringSpecExpr__emit_(Expr* self_, Ctx* ctx) {
    FStringSpecExpr* self = (FStringSpecExpr*)self_;
    vtemit_(self->child, ctx);
    int index = Ctx__add_const_string(ctx, self->spec);
    Ctx__emit_(ctx, OP_FORMAT_STRING, index, self->line);
}

/* `{child:spec}` where the specification is computed: `@format(child, spec)`. */
typedef struct FStringFieldExpr {
    EXPR_COMMON_HEADER
    Expr* child;
    Expr* spec;
} FStringFieldExpr;

static void FStringFieldExpr__emit_(Expr* self_, Ctx* ctx) {
    FStringFieldExpr* self = (FStringFieldExpr*)self_;
    Ctx__emit_(ctx, OP_LOAD_GLOBAL, Ctx__add_name(ctx, py_name("@format")), self->line);
    Ctx__emit_(ctx, OP_LOAD_NULL, BC_NOARG, BC_KEEPLINE);
    vtemit_(self->child, ctx);
    vtemit_(self->spec, ctx);
    Ctx__emit_(ctx, OP_CALL, 2, self->line);
}

static FStringFieldExpr* FStringFieldExpr__new(FrontendArena* arena, int line, Expr* child, Expr* spec) {
    const static ExprVt Vt = {.emit_ = FStringFieldExpr__emit_};
    FStringFieldExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(FStringFieldExpr));
    self->vt = &Vt;
    self->line = line;
    self->child = child;
    self->spec = spec;
    return self;
}

FStringSpecExpr* FStringSpecExpr__new(FrontendArena* arena, int line, Expr* child, c11_sv spec) {
    const static ExprVt Vt = {.emit_ = FStringSpecExpr__emit_};
    FStringSpecExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(FStringSpecExpr));
    self->vt = &Vt;
    self->line = line;
    self->child = child;
    self->spec = spec;
    return self;
}

typedef struct RawStringExpr {
    EXPR_COMMON_HEADER
    c11_sv value;
    Opcode opcode;
} RawStringExpr;

void RawStringExpr__emit_(Expr* self_, Ctx* ctx) {
    RawStringExpr* self = (RawStringExpr*)self_;
    int index = Ctx__add_const_string(ctx, self->value);
    Ctx__emit_(ctx, self->opcode, index, self->line);
}

RawStringExpr* RawStringExpr__new(FrontendArena* arena, int line, c11_sv value, Opcode opcode) {
    const static ExprVt Vt = {.emit_ = RawStringExpr__emit_};
    RawStringExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(RawStringExpr));
    self->vt = &Vt;
    self->line = line;
    self->value = value;
    self->opcode = opcode;
    return self;
}

typedef struct ImagExpr {
    EXPR_COMMON_HEADER
    double value;
} ImagExpr;

void ImagExpr__emit_(Expr* self_, Ctx* ctx) {
    ImagExpr* self = (ImagExpr*)self_;
    py_TValue value;
    py_newfloat(&value, self->value);
    int index = Ctx__add_const(ctx, &value);
    Ctx__emit_(ctx, OP_LOAD_CONST, index, self->line);
    Ctx__emit_(ctx, OP_BUILD_IMAG, BC_NOARG, self->line);
}

ImagExpr* ImagExpr__new(FrontendArena* arena, int line, double value) {
    const static ExprVt Vt = {.emit_ = ImagExpr__emit_};
    ImagExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(ImagExpr));
    self->vt = &Vt;
    self->line = line;
    self->value = value;
    return self;
}

typedef struct LiteralExpr {
    EXPR_COMMON_HEADER
    const TokenValue* value;
    bool negated;
} LiteralExpr;

void LiteralExpr__emit_(Expr* self_, Ctx* ctx) {
    LiteralExpr* self = (LiteralExpr*)self_;
    switch(self->value->index) {
        case TokenValue_I64: {
            py_i64 val = self->value->_i64;
            if(self->negated) val = -val;
            Ctx__emit_int(ctx, val, self->line);
            break;
        }
        case TokenValue_BIGINT: {
            py_TValue tmp;
            bigint_literal(self->value, self->negated, &tmp);
            if(tmp.type == tp_int) Ctx__emit_int(ctx, tmp._i64, self->line);
            else Ctx__emit_(ctx, OP_LOAD_CONST, Ctx__add_const(ctx, &tmp), self->line);
            break;
        }
        case TokenValue_F64: {
            py_TValue value;
            py_f64 val = self->value->_f64;
            if(self->negated) val = -val;
            py_newfloat(&value, val);
            int index = Ctx__add_const(ctx, &value);
            Ctx__emit_(ctx, OP_LOAD_CONST, index, self->line);
            break;
        }
        case TokenValue_STR: {
            assert(!self->negated);
            c11_sv sv = c11_string__sv(self->value->_str);
            int index = Ctx__add_const_string(ctx, sv);
            Ctx__emit_(ctx, OP_LOAD_CONST, index, self->line);
            break;
        }
        default: c11__unreachable();
    }
}

LiteralExpr* LiteralExpr__new(FrontendArena* arena, int line, const TokenValue* value) {
    const static ExprVt Vt = {.emit_ = LiteralExpr__emit_, .is_literal = true};
    LiteralExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(LiteralExpr));
    self->vt = &Vt;
    self->line = line;
    self->value = value;
    self->negated = false;
    return self;
}

typedef struct Literal0Expr {
    EXPR_COMMON_HEADER
    TokenIndex token;
} Literal0Expr;

void Literal0Expr__emit_(Expr* self_, Ctx* ctx) {
    Literal0Expr* self = (Literal0Expr*)self_;
    Opcode opcode;
    switch(self->token) {
        case TK_NONE: opcode = OP_LOAD_NONE; break;
        case TK_TRUE: opcode = OP_LOAD_TRUE; break;
        case TK_FALSE: opcode = OP_LOAD_FALSE; break;
        case TK_DOTDOTDOT: opcode = OP_LOAD_ELLIPSIS; break;
        default: c11__unreachable();
    }
    Ctx__emit_(ctx, opcode, BC_NOARG, self->line);
}

Literal0Expr* Literal0Expr__new(FrontendArena* arena, int line, TokenIndex token) {
    const static ExprVt Vt = {.emit_ = Literal0Expr__emit_};
    Literal0Expr* self = FrontendArena__alloc_or_abort(arena, sizeof(Literal0Expr));
    self->vt = &Vt;
    self->line = line;
    self->token = token;
    return self;
}

typedef struct LoadConstExpr {
    EXPR_COMMON_HEADER
    int index;
} LoadConstExpr;

void LoadConstExpr__emit_(Expr* self_, Ctx* ctx) {
    LoadConstExpr* self = (LoadConstExpr*)self_;
    Ctx__emit_(ctx, OP_LOAD_CONST, self->index, self->line);
}

LoadConstExpr* LoadConstExpr__new(FrontendArena* arena, int line, int index) {
    const static ExprVt Vt = {.emit_ = LoadConstExpr__emit_};
    LoadConstExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(LoadConstExpr));
    self->vt = &Vt;
    self->line = line;
    self->index = index;
    return self;
}

typedef struct SliceExpr {
    EXPR_COMMON_HEADER
    Expr* start;
    Expr* stop;
    Expr* step;
} SliceExpr;

void SliceExpr__emit_(Expr* self_, Ctx* ctx) {
    SliceExpr* self = (SliceExpr*)self_;
    if(self->start)
        vtemit_(self->start, ctx);
    else
        Ctx__emit_(ctx, OP_LOAD_NONE, BC_NOARG, self->line);
    if(self->stop)
        vtemit_(self->stop, ctx);
    else
        Ctx__emit_(ctx, OP_LOAD_NONE, BC_NOARG, self->line);
    if(self->step)
        vtemit_(self->step, ctx);
    else
        Ctx__emit_(ctx, OP_LOAD_NONE, BC_NOARG, self->line);
    Ctx__emit_(ctx, OP_BUILD_SLICE, BC_NOARG, self->line);
}

SliceExpr* SliceExpr__new(FrontendArena* arena, int line) {
    const static ExprVt Vt = {.emit_ = SliceExpr__emit_};
    SliceExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(SliceExpr));
    self->vt = &Vt;
    self->line = line;
    self->start = NULL;
    self->stop = NULL;
    self->step = NULL;
    return self;
}

typedef struct DictItemExpr {
    EXPR_COMMON_HEADER
    Expr* key;
    Expr* value;
} DictItemExpr;

static void DictItemExpr__emit_(Expr* self_, Ctx* ctx) {
    DictItemExpr* self = (DictItemExpr*)self_;
    vtemit_(self->key, ctx);
    vtemit_(self->value, ctx);
}

static DictItemExpr* DictItemExpr__new(FrontendArena* arena, int line) {
    const static ExprVt Vt = {.emit_ = DictItemExpr__emit_};
    DictItemExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(DictItemExpr));
    self->vt = &Vt;
    self->line = line;
    self->key = NULL;
    self->value = NULL;
    return self;
}

// ListExpr, DictExpr, SetExpr, TupleExpr
typedef struct SequenceExpr {
    EXPR_COMMON_HEADER
    Expr** items;
    int itemCount;
    Opcode opcode;
} SequenceExpr;

/*
 * Items pushed at once by a literal. The register VM maps every operand-stack
 * slot to one of 256 registers, so a large literal is built in chunks instead
 * of pushing all its items before a single BUILD_*.
 */
#define TINYPY_LITERAL_CHUNK 64

/* Pieces one call of a display builtin takes (see below). */
#define TINYPY_UNPACK_PIECES 32

/*
 * A display with `*x` / `**x` items is a call of a hidden builtin on its
 * pieces, in order: each starred value, and one tuple (one dict, in a dict
 * display) per run of plain items.
 *     [a, *b, c, d, *e]   ->  @list((a,), b, (c, d), e)
 *     {**a, 'k': v, **b}  ->  @dict(a, {'k': v}, b)
 * A call takes TINYPY_UNPACK_PIECES pieces; with more, the result so far is
 * the first piece of the next call.
 */
static void SequenceExpr__emit_unpacked(SequenceExpr* self, Ctx* ctx) {
    const bool is_dict = self->opcode == OP_BUILD_DICT;
    const int chunk = is_dict ? TINYPY_LITERAL_CHUNK / 2 : TINYPY_LITERAL_CHUNK;
    const char* builtin = self->opcode == OP_BUILD_LIST    ? "@list"
                          : self->opcode == OP_BUILD_TUPLE ? "@tuple"
                          : self->opcode == OP_BUILD_SET   ? "@set"
                                                           : "@dict";
    const int name = Ctx__add_name(ctx, py_name(builtin));
    int pieces = 0;
    for(int i = 0; i < self->itemCount; pieces++) {
        if(self->items[i]->vt->is_starred) {
            i++;
        } else {
            const int start = i;
            while(i < self->itemCount && !self->items[i]->vt->is_starred && i - start < chunk) i++;
        }
    }
    int calls = 1;
    for(int left = pieces - TINYPY_UNPACK_PIECES; left > 0; left -= TINYPY_UNPACK_PIECES - 1) calls++;
    for(int k = 0; k < calls; k++) {
        Ctx__emit_(ctx, OP_LOAD_GLOBAL, name, self->line);
        Ctx__emit_(ctx, OP_LOAD_NULL, BC_NOARG, BC_KEEPLINE);
    }
    int pending = 0; /* pieces pushed for the innermost open call */
    for(int i = 0; i < self->itemCount;) {
        if(pending == TINYPY_UNPACK_PIECES) {
            Ctx__emit_(ctx, OP_CALL, pending, self->line);
            pending = 1; /* its result */
        }
        if(self->items[i]->vt->is_starred) {
            vtemit_(((StarredExpr*)self->items[i])->child, ctx);
            i++;
        } else {
            const int start = i;
            while(i < self->itemCount && !self->items[i]->vt->is_starred && i - start < chunk) {
                vtemit_(self->items[i], ctx);
                i++;
            }
            Ctx__emit_(ctx, is_dict ? OP_BUILD_DICT : OP_BUILD_TUPLE, i - start, self->line);
        }
        pending++;
    }
    Ctx__emit_(ctx, OP_CALL, pending, self->line);
}

static void SequenceExpr__emit_(Expr* self_, Ctx* ctx) {
    SequenceExpr* self = (SequenceExpr*)self_;
    if(self->opcode != OP_BUILD_STRING) {
        for(int i = 0; i < self->itemCount; i++) {
            if(!self->items[i]->vt->is_starred) continue;
            SequenceExpr__emit_unpacked(self, ctx);
            return;
        }
    }
    /* A dict item pushes two values. */
    const int chunk = self->opcode == OP_BUILD_DICT ? TINYPY_LITERAL_CHUNK / 2 : TINYPY_LITERAL_CHUNK;
    if(self->itemCount <= chunk || self->opcode == OP_BUILD_STRING) {
        for(int i = 0; i < self->itemCount; i++) vtemit_(self->items[i], ctx);
        Ctx__emit_(ctx, self->opcode, self->itemCount, self->line);
        return;
    }
    if(self->opcode == OP_BUILD_TUPLE) {
        /* chunk_0 + chunk_1 + ...: tuples are immutable, concatenate the pieces. */
        for(int start = 0; start < self->itemCount; start += chunk) {
            int end = c11__min(start + chunk, self->itemCount);
            for(int i = start; i < end; i++) vtemit_(self->items[i], ctx);
            Ctx__emit_(ctx, OP_BUILD_TUPLE, end - start, self->line);
            if(start > 0) Ctx__emit_(ctx, OP_BINARY_ADD, BC_NOARG, self->line);
        }
        return;
    }
    /*
     * [container, NULL] has the layout of a comprehension ([container, iter]),
     * so each further item is added with the comprehension's opcode.
     */
    Opcode add_op = self->opcode == OP_BUILD_LIST  ? OP_LIST_APPEND
                    : self->opcode == OP_BUILD_SET ? OP_SET_ADD
                                                   : OP_DICT_ADD;
    for(int i = 0; i < chunk; i++) vtemit_(self->items[i], ctx);
    Ctx__emit_(ctx, self->opcode, chunk, self->line);
    Ctx__emit_(ctx, OP_LOAD_NULL, BC_NOARG, self->line);
    for(int i = chunk; i < self->itemCount; i++) {
        vtemit_(self->items[i], ctx);
        Ctx__emit_(ctx, add_op, BC_NOARG, self->line);
    }
    Ctx__emit_(ctx, OP_POP_TOP, BC_NOARG, self->line);
}

bool TupleExpr__emit_store(Expr* self_, Ctx* ctx) {
    SequenceExpr* self = (SequenceExpr*)self_;
    // TOS is an iterable
    // items may contain StarredExpr, we should check it
    int starred_i = -1;
    for(int i = 0; i < self->itemCount; i++) {
        Expr* e = self->items[i];
        if(e->vt->is_starred) {
            if(((StarredExpr*)e)->level > 0) {
                if(starred_i == -1)
                    starred_i = i;
                else
                    return false;  // multiple StarredExpr not allowed
            }
        }
    }

    if(starred_i == -1) {
        Ctx__emit_(ctx, OP_UNPACK_SEQUENCE, self->itemCount, self->line);
    } else {
        const int suffix = self->itemCount - starred_i - 1;
        if(starred_i > 255 || suffix > 255) return false;
        Ctx__emit_(ctx, OP_UNPACK_EX, starred_i | (suffix << 8), self->line);
    }
    // Unpacking puts the first item on top: stores have Python's left-to-right order.
    for(int i = 0; i < self->itemCount; i++) {
        Expr* e = self->items[i];
        bool ok = vtemit_store(e, ctx);
        if(!ok) return false;
    }
    return true;
}

bool TupleExpr__emit_del(Expr* self_, Ctx* ctx) {
    SequenceExpr* self = (SequenceExpr*)self_;
    for(int i = 0; i < self->itemCount; i++) {
        Expr* e = self->items[i];
        bool ok = vtemit_del(e, ctx);
        if(!ok) return false;
    }
    return true;
}

static SequenceExpr* SequenceExpr__new(FrontendArena* arena, int line, const ExprVt* vt, int count, Opcode opcode) {
    SequenceExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(SequenceExpr));
    self->vt = vt;
    self->line = line;
    self->opcode = opcode;
    self->items = FrontendArena__alloc_or_abort(arena, sizeof(Expr*) * (size_t)count);
    self->itemCount = count;
    return self;
}

SequenceExpr* FStringExpr__new(FrontendArena* arena, int line, int count) {
    const static ExprVt ListExprVt = {.emit_ = SequenceExpr__emit_};
    return SequenceExpr__new(arena, line, &ListExprVt, count, OP_BUILD_STRING);
}

SequenceExpr* ListExpr__new(FrontendArena* arena, int line, int count) {
    const static ExprVt ListExprVt = {.emit_ = SequenceExpr__emit_,
                                    .emit_store = TupleExpr__emit_store,
                                    .emit_del = TupleExpr__emit_del};
    return SequenceExpr__new(arena, line, &ListExprVt, count, OP_BUILD_LIST);
}

SequenceExpr* DictExpr__new(FrontendArena* arena, int line, int count) {
    const static ExprVt DictExprVt = {.emit_ = SequenceExpr__emit_};
    return SequenceExpr__new(arena, line, &DictExprVt, count, OP_BUILD_DICT);
}

SequenceExpr* SetExpr__new(FrontendArena* arena, int line, int count) {
    const static ExprVt SetExprVt = {
        .emit_ = SequenceExpr__emit_,
    };
    return SequenceExpr__new(arena, line, &SetExprVt, count, OP_BUILD_SET);
}

SequenceExpr* TupleExpr__new(FrontendArena* arena, int line, int count) {
    const static ExprVt TupleExprVt = {.emit_ = SequenceExpr__emit_,
                                       .is_tuple = true,
                                       .emit_store = TupleExpr__emit_store,
                                       .emit_del = TupleExpr__emit_del};
    return SequenceExpr__new(arena, line, &TupleExprVt, count, OP_BUILD_TUPLE);
}

/* One `for target in iter [if filter]...` clause of a comprehension. */
typedef struct GeneratorClause {
    Expr *target, *iter;
    c11_vector /*T=Expr*, arena-owned*/ filters;
    bool asynchronous;
} GeneratorClause;

/* A list/set/dict comprehension emitted inline in its function. */
typedef struct CompExpr {
    EXPR_COMMON_HEADER
    Expr* expr;  // what each iteration adds (a DictItemExpr for a dict)
    c11_vector /*T=GeneratorClause, arena-owned*/ clauses;
    Opcode op0;
    Opcode op1;
} CompExpr;

bool GroupedExpr__emit_store(Expr* self_, Ctx* ctx);
static Expr* GroupedExpr__child(Expr* self_);

/*
 * The names a clause of an inline comprehension binds live in hidden locals
 * of their own (`.x`; `..x` when an enclosing comprehension already has a
 * target `x`): the loop neither reads nor clobbers a variable `x` of the
 * function, and nothing of it is left behind under that name.
 */
static void comp_scope_push(Ctx* ctx, Expr* target) {
    if(target->vt->is_name) {
        py_Name name = ((NameExpr*)target)->name;
        int dots = 1;
        c11__foreach(CompVar, &ctx->comp_vars, var) if(var->name == name) dots++;
        c11_sv sv = py_name2sv(name);
        char* hidden = FrontendArena__alloc_or_abort(ctx->arena, (size_t)sv.size + (size_t)dots);
        memset(hidden, '.', (size_t)dots);
        memcpy(hidden + dots, sv.data, (size_t)sv.size);
        CompVar var = {name, Ctx__add_varname(ctx, py_namev((c11_sv){hidden, sv.size + dots}))};
        FrontendArena__push(CompVar, ctx->arena, &ctx->comp_vars, var);
    } else if(target->vt->emit_store == GroupedExpr__emit_store) {
        comp_scope_push(ctx, GroupedExpr__child(target));
    } else if(target->vt->is_starred) {
        comp_scope_push(ctx, ((StarredExpr*)target)->child);
    } else if(target->vt->emit_store == TupleExpr__emit_store) {
        SequenceExpr* tuple = (SequenceExpr*)target;
        for(int i = 0; i < tuple->itemCount; i++) comp_scope_push(ctx, tuple->items[i]);
    }
}

/* The local holding the result of a comprehension with several clauses. */
static int comp_acc_slot(Ctx* ctx) {
    char name[16];
    snprintf(name, sizeof(name), ".%d", ++ctx->comp_acc);
    return Ctx__add_varname(ctx, py_name(name));
}

/*
 * The loops of a comprehension or generator expression, clause `index`
 * inwards. `scoped`: the body of a function of its own, whose argument is the
 * first iterator and whose targets are its plain locals; otherwise inline,
 * with hidden targets. One clause keeps the result on the stack under the
 * iterator, where LIST_APPEND/SET_ADD/DICT_ADD expect it; with several, the
 * result lives in the local `acc` and is pushed again for every element.
 */
typedef struct CompEmit {
    const c11_vector* clauses; /* T=GeneratorClause */
    Expr* element;
    Opcode add; /* OP_YIELD_VALUE for a generator expression */
    int acc;
    bool scoped;
} CompEmit;

static void emit_comp_clause(Ctx* context, const CompEmit* e, int index) {
    const GeneratorClause* clause = c11__at(GeneratorClause, e->clauses, index);
    if(index == 0 && e->scoped) Ctx__emit_(context, OP_LOAD_FAST, 0, clause->target->line);
    else {
        vtemit_(clause->iter, context);
        Ctx__emit_(context, clause->asynchronous ? OP_GET_AITER : OP_GET_ITER, 0, BC_KEEPLINE);
    }
    int loop = Ctx__enter_block(context, CodeBlockType_FOR_LOOP);
    int start = Ctx__count(context);
    if(clause->asynchronous) {
        Ctx__enter_block(context, CodeBlockType_TRY);
        Ctx__emit_(context, OP_BEGIN_TRY, 0, BC_KEEPLINE);
        Ctx__emit_(context, OP_GET_ANEXT, 0, BC_KEEPLINE);
        Ctx__emit_(context, OP_GET_AWAITABLE, 0, BC_KEEPLINE);
        Ctx__emit_(context, OP_AWAIT, 0, BC_KEEPLINE);
        Ctx__emit_(context, OP_END_TRY, 0, BC_KEEPLINE);
        int body = Ctx__emit_(context, OP_JUMP_FORWARD, 0, BC_KEEPLINE);
        Ctx__exit_block(context);
        Ctx__emit_(context, OP_HANDLE_EXCEPTION, 0, BC_KEEPLINE);
        Ctx__emit_(context, OP_END_ASYNC_FOR, loop, BC_KEEPLINE);
        Ctx__patch_jump(context, body);
    } else Ctx__emit_(context, OP_FOR_ITER, loop, BC_KEEPLINE);
    if(!e->scoped) comp_scope_push(context, clause->target);
    bool stored = vtemit_store(clause->target, context);
    assert(stored);
    (void)stored;
    c11_vector skip = Ctx__patches();
    c11__foreach(Expr*, &clause->filters, filter) Ctx__emit_cond(context, *filter, false, &skip);
    if(index + 1 < e->clauses->length) emit_comp_clause(context, e, index + 1);
    else if(e->add == OP_YIELD_VALUE) {
        vtemit_(e->element, context);
        Ctx__emit_(context, OP_YIELD_VALUE, 0, BC_KEEPLINE);
        Ctx__emit_(context, OP_YIELD_RESUME, 0, BC_KEEPLINE);
        Ctx__emit_(context, OP_POP_TOP, 0, BC_KEEPLINE);
    } else if(e->acc < 0) {
        vtemit_(e->element, context);
        Ctx__emit_(context, e->add, BC_NOARG, BC_KEEPLINE);
    } else {
        Ctx__emit_(context, OP_LOAD_FAST, e->acc, BC_KEEPLINE);
        Ctx__emit_(context, OP_DUP_TOP, BC_NOARG, BC_KEEPLINE); /* where the iterator would be */
        vtemit_(e->element, context);
        Ctx__emit_(context, e->add, BC_NOARG, BC_KEEPLINE);
        Ctx__emit_(context, OP_POP_TOP, BC_NOARG, BC_KEEPLINE);
        Ctx__emit_(context, OP_POP_TOP, BC_NOARG, BC_KEEPLINE);
    }
    Ctx__patch_jumps(context, &skip);
    Ctx__emit_jump(context, start, BC_KEEPLINE);
    Ctx__exit_block(context);
}

void CompExpr__emit_(Expr* self_, Ctx* ctx) {
    CompExpr* self = (CompExpr*)self_;
    CompEmit e = {&self->clauses, self->expr, self->op1, -1, false};
    const int scope = ctx->comp_vars.length;
    Ctx__emit_(ctx, self->op0, 0, self->line);
    if(self->clauses.length > 1) {
        e.acc = comp_acc_slot(ctx);
        Ctx__emit_(ctx, OP_STORE_FAST, e.acc, self->line);
    }
    emit_comp_clause(ctx, &e, 0);
    ctx->comp_vars.length = scope;
    if(e.acc >= 0) {
        ctx->comp_acc--;
        Ctx__emit_(ctx, OP_LOAD_FAST, e.acc, BC_KEEPLINE);
        Ctx__emit_(ctx, OP_LOAD_NONE, BC_NOARG, BC_KEEPLINE); /* the local keeps nothing alive */
        Ctx__emit_(ctx, OP_STORE_FAST, e.acc, BC_KEEPLINE);
    }
}

CompExpr* CompExpr__new(FrontendArena* arena, int line, Opcode op0, Opcode op1) {
    const static ExprVt Vt = {.emit_ = CompExpr__emit_};
    CompExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(CompExpr));
    self->vt = &Vt;
    self->line = line;
    self->op0 = op0;
    self->op1 = op1;
    self->expr = NULL;
    c11_vector__ctor(&self->clauses, sizeof(GeneratorClause));
    return self;
}

typedef struct LambdaExpr {
    EXPR_COMMON_HEADER
    int index;
    Expr** defaults; /* keyword defaults evaluated at definition time */
    int ndefaults;
} LambdaExpr;

/* The function value for declaration `index`: LOAD_FUNCTION, or, when some
 * keyword defaults are expressions, `@defaults(function, (values...))`,
 * a builtin that stores the values in the new function object and returns it. */
static void emit_function_value(Ctx* ctx, int index, Expr** defaults, int ndefaults, int line) {
    if(ndefaults == 0) {
        Ctx__emit_(ctx, OP_LOAD_FUNCTION, index, line);
        return;
    }
    Ctx__emit_(ctx, OP_LOAD_GLOBAL, Ctx__add_name(ctx, py_name("@defaults")), line);
    Ctx__emit_(ctx, OP_LOAD_NULL, BC_NOARG, BC_KEEPLINE);
    Ctx__emit_(ctx, OP_LOAD_FUNCTION, index, line);
    for(int i = 0; i < ndefaults; i++)
        vtemit_(defaults[i], ctx);
    Ctx__emit_(ctx, OP_BUILD_TUPLE, ndefaults, line);
    Ctx__emit_(ctx, OP_CALL, 2, line);
}

typedef struct GeneratorExpr {
    EXPR_COMMON_HEADER
    int index;
    Expr* outer_iter;
    bool asynchronous;
    /* A generator expression (not a comprehension of its own scope), in
     * tokens [first, end): what fuse_generator_call parses again. */
    bool generator;
    int first, end;
} GeneratorExpr;

static void GeneratorExpr__emit_(Expr* self_, Ctx* ctx) {
    GeneratorExpr* self = (GeneratorExpr*)self_;
    Ctx__emit_(ctx, OP_LOAD_FUNCTION, self->index, self->line);
    Ctx__emit_(ctx, OP_LOAD_NULL, 0, self->line);
    vtemit_(self->outer_iter, ctx);
    Ctx__emit_(ctx, self->asynchronous ? OP_GET_AITER : OP_GET_ITER, 0, self->line);
    Ctx__emit_(ctx, OP_CALL, 1, self->line);
}

static const ExprVt GeneratorExpr__vt = {.emit_ = GeneratorExpr__emit_};

static void LambdaExpr__emit_(Expr* self_, Ctx* ctx) {
    LambdaExpr* self = (LambdaExpr*)self_;
    emit_function_value(ctx, self->index, self->defaults, self->ndefaults, self->line);
}

LambdaExpr* LambdaExpr__new(FrontendArena* arena, int line, int index) {
    const static ExprVt Vt = {.emit_ = LambdaExpr__emit_};
    LambdaExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(LambdaExpr));
    self->vt = &Vt;
    self->line = line;
    self->index = index;
    self->defaults = NULL;
    self->ndefaults = 0;
    return self;
}

// AndExpr, OrExpr
typedef struct LogicBinaryExpr {
    EXPR_COMMON_HEADER
    Expr* lhs;
    Expr* rhs;
    Opcode opcode;
} LogicBinaryExpr;

void LogicBinaryExpr__emit_(Expr* self_, Ctx* ctx) {
    LogicBinaryExpr* self = (LogicBinaryExpr*)self_;
    vtemit_(self->lhs, ctx);
    int patch = Ctx__emit_(ctx, self->opcode, BC_NOARG, self->line);
    vtemit_(self->rhs, ctx);
    Ctx__patch_jump(ctx, patch);
}

LogicBinaryExpr* LogicBinaryExpr__new(FrontendArena* arena, int line, Opcode opcode) {
    const static ExprVt Vt = {.emit_ = LogicBinaryExpr__emit_};
    LogicBinaryExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(LogicBinaryExpr));
    self->vt = &Vt;
    self->line = line;
    self->lhs = NULL;
    self->rhs = NULL;
    self->opcode = opcode;
    return self;
}

typedef struct GroupedExpr {
    EXPR_COMMON_HEADER
    Expr* child;
} GroupedExpr;

void GroupedExpr__emit_(Expr* self_, Ctx* ctx) {
    GroupedExpr* self = (GroupedExpr*)self_;
    vtemit_(self->child, ctx);
}

static Expr* GroupedExpr__child(Expr* self_) {
    return ((GroupedExpr*)self_)->child;
}

/* Jumps to patch to one target (Ctx__emit_cond), in the frontend arena. */
static c11_vector Ctx__patches(void) {
    c11_vector patches;
    c11_vector__ctor(&patches, sizeof(int));
    return patches;
}
static void Ctx__patch_jumps(Ctx* ctx, const c11_vector* patches) {
    for(int i = 0; i < patches->length; i++) Ctx__patch_jump(ctx, c11__getitem(int, patches, i));
}

/*
 * A condition (if/elif, while, a ternary's test, a comprehension's filter):
 * `and`, `or` and `not` become chains of conditional jumps, as in CPython,
 * instead of a value (JUMP_IF_*_OR_POP keeps it on the stack) tested again
 * afterwards. Control reaches the jumps appended to `patches` when `e` has
 * truth `jump_if` and falls through otherwise; each operand's truth is still
 * tested once, in order. Saves dispatches, and register code then compares
 * and branches without a value in a stack slot.
 */
static void Ctx__emit_cond(Ctx* ctx, Expr* e, bool jump_if, c11_vector* patches) {
    while(e->vt->emit_ == GroupedExpr__emit_) e = ((GroupedExpr*)e)->child;
    if(e->vt->emit_ == UnaryExpr__emit_ && ((UnaryExpr*)e)->opcode == OP_UNARY_NOT) {
        Ctx__emit_cond(ctx, ((UnaryExpr*)e)->child, !jump_if, patches);
        return;
    }
    if(e->vt->emit_ == LogicBinaryExpr__emit_) {
        LogicBinaryExpr* logic = (LogicBinaryExpr*)e;
        const bool is_and = logic->opcode == OP_JUMP_IF_FALSE_OR_POP;
        if(is_and != jump_if) {
            /* `a and b` false (`a or b` true) when either operand is. */
            Ctx__emit_cond(ctx, logic->lhs, jump_if, patches);
            Ctx__emit_cond(ctx, logic->rhs, jump_if, patches);
        } else {
            /* `a and b` true only if a is; a false a falls through. */
            c11_vector skip = Ctx__patches();
            Ctx__emit_cond(ctx, logic->lhs, !jump_if, &skip);
            Ctx__emit_cond(ctx, logic->rhs, jump_if, patches);
            Ctx__patch_jumps(ctx, &skip);
        }
        return;
    }
    vtemit_(e, ctx);
    const int patch = Ctx__emit_(ctx, jump_if ? OP_POP_JUMP_IF_TRUE : OP_POP_JUMP_IF_FALSE, BC_NOARG, e->line);
    FrontendArena__push(int, ctx->arena, patches, patch);
}

bool GroupedExpr__emit_del(Expr* self_, Ctx* ctx) {
    GroupedExpr* self = (GroupedExpr*)self_;
    return vtemit_del(self->child, ctx);
}

bool GroupedExpr__emit_store(Expr* self_, Ctx* ctx) {
    GroupedExpr* self = (GroupedExpr*)self_;
    return vtemit_store(self->child, ctx);
}

GroupedExpr* GroupedExpr__new(FrontendArena* arena, int line, Expr* child) {
    const static ExprVt Vt = {.emit_ = GroupedExpr__emit_,
                              .emit_del = GroupedExpr__emit_del,
                              .emit_store = GroupedExpr__emit_store};
    GroupedExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(GroupedExpr));
    self->vt = &Vt;
    self->line = line;
    self->child = child;
    return self;
}

// NamedExpr: walrus operator (x := expr)
typedef struct NamedExpr {
    EXPR_COMMON_HEADER
    NameExpr* name;
    Expr* rhs;
} NamedExpr;

static void NamedExpr__emit_(Expr* self_, Ctx* ctx) {
    NamedExpr* self = (NamedExpr*)self_;
    vtemit_(self->rhs, ctx);                            // [value]
    Ctx__emit_(ctx, OP_DUP_TOP, BC_NOARG, self->line);  // [value, value]
    vtemit_store((Expr*)self->name, ctx);               // [value]
}

static NamedExpr* NamedExpr__new(FrontendArena* arena, int line, NameExpr* name, Expr* rhs) {
    const static ExprVt Vt = {.emit_ = NamedExpr__emit_};
    NamedExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(NamedExpr));
    self->vt = &Vt;
    self->line = line;
    self->name = name;
    self->rhs = rhs;
    return self;
}

typedef struct BinaryExpr {
    EXPR_COMMON_HEADER
    Expr* lhs;
    Expr* rhs;
    TokenIndex op;
    bool inplace;
} BinaryExpr;

static Opcode cmp_token2op(TokenIndex token) {
    switch(token) {
        case TK_LT: return OP_COMPARE_LT;
        case TK_LE: return OP_COMPARE_LE;
        case TK_EQ: return OP_COMPARE_EQ;
        case TK_NE: return OP_COMPARE_NE;
        case TK_GT: return OP_COMPARE_GT;
        case TK_GE: return OP_COMPARE_GE;
        default: return 0;
    }
}

#define is_compare_expr(e) ((e)->vt->is_binary && cmp_token2op(((BinaryExpr*)(e))->op))

static void _emit_compare(BinaryExpr* self, Ctx* ctx, c11_vector* jmps) {
    if(is_compare_expr(self->lhs)) {
        _emit_compare((BinaryExpr*)self->lhs, ctx, jmps);
    } else {
        vtemit_(self->lhs, ctx);  // [a]
    }
    vtemit_(self->rhs, ctx);                              // [a, b]
    Ctx__emit_(ctx, OP_DUP_TOP, BC_NOARG, self->line);    // [a, b, b]
    Ctx__emit_(ctx, OP_ROT_THREE, BC_NOARG, self->line);  // [b, a, b]
    Ctx__emit_(ctx, cmp_token2op(self->op), BC_NOARG, self->line);
    // [b, RES]
    int index = Ctx__emit_(ctx, OP_SHORTCUT_IF_FALSE_OR_POP, BC_NOARG, self->line);
    FrontendArena__push(int, ctx->arena, jmps, index);
}

static void BinaryExpr__emit_(Expr* self_, Ctx* ctx) {
    BinaryExpr* self = (BinaryExpr*)self_;
    c11_vector /*T=int*/ jmps;
    c11_vector__ctor(&jmps, sizeof(int));
    if(cmp_token2op(self->op) && is_compare_expr(self->lhs)) {
        // (a < b) < c
        BinaryExpr* e = (BinaryExpr*)self->lhs;
        _emit_compare(e, ctx, &jmps);
        // [b, RES]
    } else {
        // (1 + 2) < c
        if(self->inplace) {
            vtemit_inplace(self->lhs, ctx);
        } else {
            vtemit_(self->lhs, ctx);
        }
    }

    vtemit_(self->rhs, ctx);

    Opcode opcode;
    uint16_t arg = BC_NOARG;

    switch(self->op) {
        case TK_ADD: opcode = OP_BINARY_ADD; break;
        case TK_SUB: opcode = OP_BINARY_SUB; break;
        case TK_MUL: opcode = OP_BINARY_MUL; break;
        case TK_DIV: opcode = OP_BINARY_TRUEDIV; break;
        case TK_FLOORDIV: opcode = OP_BINARY_FLOORDIV; break;
        case TK_MOD: opcode = OP_BINARY_MOD; break;
        case TK_POW: opcode = OP_BINARY_POW; break;

        case TK_LT: opcode = OP_COMPARE_LT; break;
        case TK_LE: opcode = OP_COMPARE_LE; break;
        case TK_EQ: opcode = OP_COMPARE_EQ; break;
        case TK_NE: opcode = OP_COMPARE_NE; break;
        case TK_GT: opcode = OP_COMPARE_GT; break;
        case TK_GE: opcode = OP_COMPARE_GE; break;

        case TK_IN:
            opcode = OP_CONTAINS_OP;
            arg = 0;
            break;
        case TK_NOT_IN:
            opcode = OP_CONTAINS_OP;
            arg = 1;
            break;
        case TK_IS:
            opcode = OP_IS_OP;
            arg = 0;
            break;
        case TK_IS_NOT:
            opcode = OP_IS_OP;
            arg = 1;
            break;

        case TK_LSHIFT: opcode = OP_BINARY_LSHIFT; break;
        case TK_RSHIFT: opcode = OP_BINARY_RSHIFT; break;
        case TK_AND: opcode = OP_BINARY_AND; break;
        case TK_OR: opcode = OP_BINARY_OR; break;
        case TK_XOR: opcode = OP_BINARY_XOR; break;
        case TK_DECORATOR: opcode = OP_BINARY_MATMUL; break;
        default: c11__unreachable();
    }

    if(self->inplace) arg = BC_INPLACE;
    Ctx__emit_(ctx, opcode, arg, self->line);

    for(int i = 0; i < jmps.length; i++) {
        Ctx__patch_jump(ctx, c11__getitem(int, &jmps, i));
    }
}

BinaryExpr* BinaryExpr__new(FrontendArena* arena, int line, TokenIndex op, bool inplace) {
    const static ExprVt Vt = {.emit_ = BinaryExpr__emit_,
                              .is_binary = true};
    BinaryExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(BinaryExpr));
    self->vt = &Vt;
    self->line = line;
    self->lhs = NULL;
    self->rhs = NULL;
    self->op = op;
    self->inplace = inplace;
    return self;
}

typedef struct TernaryExpr {
    EXPR_COMMON_HEADER
    Expr* cond;
    Expr* true_expr;
    Expr* false_expr;
} TernaryExpr;

void TernaryExpr__emit_(Expr* self_, Ctx* ctx) {
    TernaryExpr* self = (TernaryExpr*)self_;
    c11_vector otherwise = Ctx__patches();
    Ctx__emit_cond(ctx, self->cond, false, &otherwise);
    vtemit_(self->true_expr, ctx);
    int patch_2 = Ctx__emit_(ctx, OP_JUMP_FORWARD, BC_NOARG, self->true_expr->line);
    Ctx__patch_jumps(ctx, &otherwise);
    vtemit_(self->false_expr, ctx);
    Ctx__patch_jump(ctx, patch_2);
}

TernaryExpr* TernaryExpr__new(FrontendArena* arena, int line) {
    const static ExprVt Vt = {
        .emit_ = TernaryExpr__emit_,
        .is_ternary = true,
    };
    TernaryExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(TernaryExpr));
    self->vt = &Vt;
    self->line = line;
    self->cond = NULL;
    self->true_expr = NULL;
    self->false_expr = NULL;
    return self;
}

typedef struct SubscrExpr {
    EXPR_COMMON_HEADER
    Expr* lhs;
    Expr* rhs;
} SubscrExpr;

void SubscrExpr__emit_(Expr* self_, Ctx* ctx) {
    SubscrExpr* self = (SubscrExpr*)self_;
    vtemit_(self->lhs, ctx);
    vtemit_(self->rhs, ctx);
    Ctx__emit_(ctx, OP_LOAD_SUBSCR, BC_NOARG, self->line);
}

bool SubscrExpr__emit_store(Expr* self_, Ctx* ctx) {
    SubscrExpr* self = (SubscrExpr*)self_;
    vtemit_(self->lhs, ctx);
    vtemit_(self->rhs, ctx);
    Ctx__emit_(ctx, OP_STORE_SUBSCR, BC_NOARG, self->line);
    return true;
}

void SubscrExpr__emit_inplace(Expr* self_, Ctx* ctx) {
    SubscrExpr* self = (SubscrExpr*)self_;
    vtemit_(self->lhs, ctx);
    vtemit_(self->rhs, ctx);
    Ctx__emit_(ctx, OP_DUP_TOP_TWO, BC_NOARG, self->line);
    Ctx__emit_(ctx, OP_LOAD_SUBSCR, BC_NOARG, self->line);
}

bool SubscrExpr__emit_istore(Expr* self_, Ctx* ctx) {
    SubscrExpr* self = (SubscrExpr*)self_;
    // [a, b, val] -> [val, a, b]
    Ctx__emit_(ctx, OP_ROT_THREE, BC_NOARG, self->line);
    Ctx__emit_(ctx, OP_STORE_SUBSCR, BC_NOARG, self->line);
    return true;
}

bool SubscrExpr__emit_del(Expr* self_, Ctx* ctx) {
    SubscrExpr* self = (SubscrExpr*)self_;
    vtemit_(self->lhs, ctx);
    vtemit_(self->rhs, ctx);
    Ctx__emit_(ctx, OP_DELETE_SUBSCR, BC_NOARG, self->line);
    return true;
}

SubscrExpr* SubscrExpr__new(FrontendArena* arena, int line) {
    const static ExprVt Vt = {
        .emit_ = SubscrExpr__emit_,
        .emit_store = SubscrExpr__emit_store,
        .emit_inplace = SubscrExpr__emit_inplace,
        .emit_istore = SubscrExpr__emit_istore,
        .emit_del = SubscrExpr__emit_del,
        .is_subscr = true,
    };
    SubscrExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(SubscrExpr));
    self->vt = &Vt;
    self->line = line;
    self->lhs = NULL;
    self->rhs = NULL;
    return self;
}

typedef struct AttribExpr {
    EXPR_COMMON_HEADER
    Expr* child;
    py_Name name;
} AttribExpr;

static bool is_self_xxx(Expr* child, Ctx* ctx) {
    if(child->vt->is_name) {
        NameExpr* ne = (NameExpr*)child;
        if(ne->scope == NAME_LOCAL && ne->name == ctx->n_self) {
            if(ctx->comp_vars.length && Ctx__comp_slot(ctx, ne->name) >= 0) return false;
            int index = c11_smallmap_n2d__get(&ctx->co->varnames_inv, ne->name, -1);
            if(index == 0) return true;
        }
    }
    return false;
}

void AttribExpr__emit_(Expr* self_, Ctx* ctx) {
    AttribExpr* self = (AttribExpr*)self_;
    if(is_self_xxx(self->child, ctx)) {
        Ctx__emit_(ctx, OP_LOAD_SELF_ATTR, Ctx__add_name(ctx, self->name), self->line);
        return;
    }
    vtemit_(self->child, ctx);
    Ctx__emit_(ctx, OP_LOAD_ATTR, Ctx__add_name(ctx, self->name), self->line);
}

bool AttribExpr__emit_del(Expr* self_, Ctx* ctx) {
    AttribExpr* self = (AttribExpr*)self_;
    vtemit_(self->child, ctx);
    Ctx__emit_(ctx, OP_DELETE_ATTR, Ctx__add_name(ctx, self->name), self->line);
    return true;
}

bool AttribExpr__emit_store(Expr* self_, Ctx* ctx) {
    AttribExpr* self = (AttribExpr*)self_;
    if(is_self_xxx(self->child, ctx)) {
        Ctx__emit_(ctx, OP_STORE_SELF_ATTR, Ctx__add_name(ctx, self->name), self->line);
        return true;
    }
    vtemit_(self->child, ctx);
    Ctx__emit_(ctx, OP_STORE_ATTR, Ctx__add_name(ctx, self->name), self->line);
    return true;
}

void AttribExpr__emit_inplace(Expr* self_, Ctx* ctx) {
    AttribExpr* self = (AttribExpr*)self_;
    vtemit_(self->child, ctx);
    Ctx__emit_(ctx, OP_DUP_TOP, BC_NOARG, self->line);
    Ctx__emit_(ctx, OP_LOAD_ATTR, Ctx__add_name(ctx, self->name), self->line);
}

bool AttribExpr__emit_istore(Expr* self_, Ctx* ctx) {
    // [a, val] -> [val, a]
    AttribExpr* self = (AttribExpr*)self_;
    Ctx__emit_(ctx, OP_ROT_TWO, BC_NOARG, self->line);
    Ctx__emit_(ctx, OP_STORE_ATTR, Ctx__add_name(ctx, self->name), self->line);
    return true;
}

AttribExpr* AttribExpr__new(FrontendArena* arena, int line, Expr* child, py_Name name) {
    const static ExprVt Vt = {.emit_ = AttribExpr__emit_,
                              .emit_del = AttribExpr__emit_del,
                              .emit_store = AttribExpr__emit_store,
                              .emit_inplace = AttribExpr__emit_inplace,
                              .emit_istore = AttribExpr__emit_istore,
                              .is_attrib = true};
    AttribExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(AttribExpr));
    self->vt = &Vt;
    self->line = line;
    self->child = child;
    self->name = name;
    return self;
}

typedef struct CallExprKwArg {
    py_Name key;
    Expr* val;
} CallExprKwArg;

typedef struct CallExpr {
    EXPR_COMMON_HEADER
    Expr* callable;
    c11_vector /*T=Expr* */ args;
    // **a will be interpreted as a special keyword argument: {{0}: a}
    c11_vector /*T=CallExprKwArg */ kwargs;
} CallExpr;

/* The arguments and the CALL, the callee and its self slot on the stack. */
static void CallExpr__emit_arguments(CallExpr* self, Ctx* ctx) {
    bool vargs = false;    // whether there is *args as input
    bool vkwargs = false;  // whether there is **kwargs as input
    c11__foreach(Expr*, &self->args, e) {
        if((*e)->vt->is_starred) vargs = true;
    }
    c11__foreach(CallExprKwArg, &self->kwargs, e) {
        if(e->val->vt->is_starred) vkwargs = true;
    }

    Opcode opcode = OP_CALL;
    if(vargs || vkwargs) {
        // in this case, there is at least one *args or **kwargs as StarredExpr
        // OP_CALL_VARGS needs to unpack them via vectorcall_buffer
        opcode = OP_CALL_VARGS;
    }

    c11__foreach(Expr*, &self->args, e) { vtemit_(*e, ctx); }
    c11__foreach(CallExprKwArg, &self->kwargs, e) {
        if(e->key == 0) {
            // special key for **kwargs
            Ctx__emit_int(ctx, 0, self->line);
        } else {
            Ctx__emit_name(ctx, e->key, self->line);
        }
        vtemit_(e->val, ctx);
    }
    int KWARGC = self->kwargs.length;
    int ARGC = self->args.length;
    assert(KWARGC < 256 && ARGC < 256);
    Ctx__emit_(ctx, opcode, (KWARGC << 8) | ARGC, self->line);
}

void CallExpr__emit_(Expr* self_, Ctx* ctx) {
    CallExpr* self = (CallExpr*)self_;
    // if callable is a AttrExpr, we should try to use `fast_call` instead of use `boundmethod`
    if(self->callable->vt->is_attrib) {
        AttribExpr* p = (AttribExpr*)self->callable;
        vtemit_(p->child, ctx);
        Ctx__emit_(ctx, OP_LOAD_METHOD, Ctx__add_name(ctx, p->name), p->line);
    } else {
        vtemit_(self->callable, ctx);
        Ctx__emit_(ctx, OP_LOAD_NULL, BC_NOARG, BC_KEEPLINE);
    }
    CallExpr__emit_arguments(self, ctx);
}

CallExpr* CallExpr__new(FrontendArena* arena, int line, Expr* callable) {
    const static ExprVt Vt = {.emit_ = CallExpr__emit_};
    CallExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(CallExpr));
    self->vt = &Vt;
    self->line = line;
    self->callable = callable;
    c11_vector__ctor(&self->args, sizeof(Expr*));
    c11_vector__ctor(&self->kwargs, sizeof(CallExprKwArg));
    return self;
}

/*
 * A builtin consumer called with a generator expression as its only argument,
 * `sum(x * x for x in xs)`: while the name still means the builtin (the
 * callee is compared with the copy kept under `@=sum`, vm.c) the
 * expression's loops run inline, on hidden locals as an inline
 * comprehension's do (comp_scope_push), and each item goes straight to what
 * the builtin does with it; otherwise the call runs as written. No generator
 * object is made, so nothing can see one, and the builtin sees nothing else
 * of its argument than the items. What the generator would have run itself
 * (each next() of the outer iterator, the inner clauses, the filters, the
 * element) sits in a CodeBlockType_INLINE_GENEXPR block and the builtin's own
 * work on an item in a CodeBlockType_INLINE_CONSUMER one: an exception raised
 * in the first is reported from a `<genexpr>` frame, as CPython reports it,
 * and a StopIteration there becomes the RuntimeError leaving a generator
 * makes of it (RegVM__push_traceback).
 */
typedef enum FusedKind {
    FUSED_SUM,
    FUSED_ANY,
    FUSED_ALL,
    FUSED_MIN,
    FUSED_MAX,
    FUSED_LIST,
    FUSED_TUPLE,
    FUSED_SET,
    FUSED_SORTED,
    FUSED_JOIN, /* `sep.join(...)`: str.join() makes a list of its argument first */
} FusedKind;

/* The names vm.c also keeps under `@=name` (and str.join under `@=str.join`). */
static const struct {
    const char* name;
    FusedKind kind;
} fused_consumers[] = {
    {"sum", FUSED_SUM},   {"any", FUSED_ANY},     {"all", FUSED_ALL}, {"min", FUSED_MIN},       {"max", FUSED_MAX},
    {"list", FUSED_LIST}, {"tuple", FUSED_TUPLE}, {"set", FUSED_SET}, {"sorted", FUSED_SORTED},
};

typedef struct FusedCallExpr {
    EXPR_COMMON_HEADER
    CallExpr* call;  /* as written: the callee and the generator expression */
    Expr* element;   /* the generator expression parsed again, in this scope */
    c11_vector /*T=GeneratorClause, arena-owned*/ clauses;
    FusedKind kind;
    py_Name builtin; /* `@=sum` */
    /* The arguments after the generator expression: sum()'s start (name 0),
     * min()/max()'s key= and default=, sorted()'s key= and reverse=. The
     * caller evaluates them once the generator is made (after the outer
     * iterable's iter()), in their order, into hidden locals. */
    struct FusedExtra {
        Expr* expr;
        py_Name name;
        int slot;
    } extras[2];
    int extra_count;
    /* While emitting: hidden locals (or -1), and the jumps of any()/all() to
     * their early result. */
    int acc, best, item, seen, item_key, best_key;
    c11_vector /*T=int, arena-owned*/ found;
} FusedCallExpr;

/* The hidden local holding the extra argument `name`, or -1. */
static int fused_extra(const FusedCallExpr* self, const char* name) {
    for(int i = 0; i < self->extra_count; i++)
        if(self->extras[i].name == (name ? py_name(name) : 0)) return self->extras[i].slot;
    return -1;
}

/* What the builtin does with one item, `iterators` loops deep. */
static void fused_item(Ctx* ctx, FusedCallExpr* self, int iterators) {
    const int line = self->line;
    switch(self->kind) {
        case FUSED_SUM:
            /* acc = acc + item, as sum() adds: the operator, not in place */
            Ctx__emit_(ctx, OP_LOAD_FAST, self->acc, BC_KEEPLINE);
            vtemit_(self->element, ctx);
            Ctx__enter_block(ctx, CodeBlockType_INLINE_CONSUMER);
            Ctx__emit_(ctx, OP_BINARY_ADD, BC_NOARG, line);
            Ctx__emit_(ctx, OP_STORE_FAST, self->acc, line);
            Ctx__exit_block(ctx);
            break;
        case FUSED_ANY:
        case FUSED_ALL: {
            vtemit_(self->element, ctx);
            Ctx__enter_block(ctx, CodeBlockType_INLINE_CONSUMER);
            const int next =
                Ctx__emit_(ctx, self->kind == FUSED_ANY ? OP_POP_JUMP_IF_FALSE : OP_POP_JUMP_IF_TRUE, BC_NOARG, line);
            for(int i = 0; i < iterators; i++) Ctx__emit_(ctx, OP_POP_TOP, BC_NOARG, line);
            FrontendArena__push(int, ctx->arena, &self->found, Ctx__emit_(ctx, OP_JUMP_FORWARD, BC_NOARG, line));
            Ctx__exit_block(ctx);
            Ctx__patch_jump(ctx, next);
            break;
        }
        case FUSED_MIN:
        case FUSED_MAX: {
            /* An item replaces the best one only when it compares strictly
             * lower (min) or higher (max): the first wins ties (builtins.c). */
            vtemit_(self->element, ctx);
            Ctx__enter_block(ctx, CodeBlockType_INLINE_CONSUMER);
            Ctx__emit_(ctx, OP_STORE_FAST, self->item, line);
            const int key = fused_extra(self, "key");
            if(key >= 0) {
                /* key(item), unless key= was None */
                Ctx__emit_(ctx, OP_LOAD_FAST, key, line);
                Ctx__emit_(ctx, OP_LOAD_NONE, BC_NOARG, line);
                Ctx__emit_(ctx, OP_IS_OP, 0, line);
                const int plain = Ctx__emit_(ctx, OP_POP_JUMP_IF_TRUE, BC_NOARG, line);
                Ctx__emit_(ctx, OP_LOAD_FAST, key, line);
                Ctx__emit_(ctx, OP_LOAD_NULL, BC_NOARG, line);
                Ctx__emit_(ctx, OP_LOAD_FAST, self->item, line);
                Ctx__emit_(ctx, OP_CALL, 1, line);
                Ctx__emit_(ctx, OP_STORE_FAST, self->item_key, line);
                const int keyed = Ctx__emit_(ctx, OP_JUMP_FORWARD, BC_NOARG, line);
                Ctx__patch_jump(ctx, plain);
                Ctx__emit_(ctx, OP_LOAD_FAST, self->item, line);
                Ctx__emit_(ctx, OP_STORE_FAST, self->item_key, line);
                Ctx__patch_jump(ctx, keyed);
            }
            const int item_key = key >= 0 ? self->item_key : self->item, best_key = key >= 0 ? self->best_key : self->best;
            Ctx__emit_(ctx, OP_LOAD_FAST, self->seen, line);
            const int first = Ctx__emit_(ctx, OP_POP_JUMP_IF_FALSE, BC_NOARG, line);
            Ctx__emit_(ctx, OP_LOAD_FAST, item_key, line);
            Ctx__emit_(ctx, OP_LOAD_FAST, best_key, line);
            Ctx__emit_(ctx, self->kind == FUSED_MAX ? OP_COMPARE_GT : OP_COMPARE_LT, BC_NOARG, line);
            const int keep = Ctx__emit_(ctx, OP_POP_JUMP_IF_FALSE, BC_NOARG, line);
            Ctx__emit_(ctx, OP_LOAD_FAST, self->item, line);
            Ctx__emit_(ctx, OP_STORE_FAST, self->best, line);
            if(key >= 0) {
                Ctx__emit_(ctx, OP_LOAD_FAST, self->item_key, line);
                Ctx__emit_(ctx, OP_STORE_FAST, self->best_key, line);
            }
            const int done = Ctx__emit_(ctx, OP_JUMP_FORWARD, BC_NOARG, line);
            Ctx__patch_jump(ctx, first);
            Ctx__emit_(ctx, OP_LOAD_FAST, self->item, line);
            Ctx__emit_(ctx, OP_STORE_FAST, self->best, line);
            if(key >= 0) {
                Ctx__emit_(ctx, OP_LOAD_FAST, self->item_key, line);
                Ctx__emit_(ctx, OP_STORE_FAST, self->best_key, line);
            }
            Ctx__emit_(ctx, OP_LOAD_TRUE, BC_NOARG, line);
            Ctx__emit_(ctx, OP_STORE_FAST, self->seen, line);
            Ctx__patch_jump(ctx, keep);
            Ctx__patch_jump(ctx, done);
            Ctx__exit_block(ctx);
            break;
        }
        default: {
            /* Into the list (or set) under the iterator, as a comprehension's
             * item; with several clauses it lives in `acc` (emit_comp_clause). */
            const Opcode add = self->kind == FUSED_SET ? OP_SET_ADD : OP_LIST_APPEND;
            if(self->acc >= 0) {
                Ctx__emit_(ctx, OP_LOAD_FAST, self->acc, BC_KEEPLINE);
                Ctx__emit_(ctx, OP_DUP_TOP, BC_NOARG, BC_KEEPLINE);
            }
            vtemit_(self->element, ctx);
            Ctx__enter_block(ctx, CodeBlockType_INLINE_CONSUMER);
            Ctx__emit_(ctx, add, BC_NOARG, line);
            Ctx__exit_block(ctx);
            if(self->acc >= 0) {
                Ctx__emit_(ctx, OP_POP_TOP, BC_NOARG, BC_KEEPLINE);
                Ctx__emit_(ctx, OP_POP_TOP, BC_NOARG, BC_KEEPLINE);
            }
            break;
        }
    }
}

/* The loops of clause `index` inwards (emit_comp_clause, inline). */
static void fused_clause(Ctx* ctx, FusedCallExpr* self, int index) {
    const GeneratorClause* clause = c11__at(GeneratorClause, &self->clauses, index);
    vtemit_(clause->iter, ctx);
    Ctx__emit_(ctx, OP_GET_ITER, BC_NOARG, BC_KEEPLINE);
    /* The caller calls iter() on the outer iterable, to make the generator
     * with it, then evaluates the arguments after it: everything after runs
     * in the generator. */
    if(index == 0) {
        for(int i = 0; i < self->extra_count; i++) {
            vtemit_(self->extras[i].expr, ctx);
            Ctx__emit_(ctx, OP_STORE_FAST, self->extras[i].slot, BC_KEEPLINE);
        }
        const Expr* start = self->kind == FUSED_SUM && self->extra_count ? self->extras[0].expr : NULL;
        if(start && !(start->vt->is_literal && ((const LiteralExpr*)start)->value->index != TokenValue_STR)) {
            /* sum((), start): start itself, or the error sum() gives for it
             * (a str) before it takes any item */
            Ctx__emit_(ctx, OP_LOAD_GLOBAL, Ctx__add_name(ctx, self->builtin), self->line);
            Ctx__emit_(ctx, OP_LOAD_NULL, BC_NOARG, self->line);
            Ctx__emit_(ctx, OP_BUILD_TUPLE, 0, self->line);
            Ctx__emit_(ctx, OP_LOAD_FAST, self->acc, self->line);
            Ctx__emit_(ctx, OP_CALL, 2, self->line);
            Ctx__emit_(ctx, OP_STORE_FAST, self->acc, self->line);
        }
        const int scope = Ctx__enter_block(ctx, CodeBlockType_INLINE_GENEXPR);
        c11__at(CodeBlock, &ctx->co->blocks, scope)->end2 = self->line;
        ctx->co->has_inline_genexpr = true;
    }
    const int loop = Ctx__enter_block(ctx, CodeBlockType_FOR_LOOP);
    const int start = Ctx__emit_(ctx, OP_FOR_ITER, loop, BC_KEEPLINE);
    comp_scope_push(ctx, clause->target);
    bool stored = vtemit_store(clause->target, ctx);
    assert(stored);
    (void)stored;
    c11_vector skip = Ctx__patches();
    c11__foreach(Expr*, &clause->filters, filter) Ctx__emit_cond(ctx, *filter, false, &skip);
    if(index + 1 < self->clauses.length) fused_clause(ctx, self, index + 1);
    else fused_item(ctx, self, self->clauses.length);
    Ctx__patch_jumps(ctx, &skip);
    Ctx__emit_jump(ctx, start, BC_KEEPLINE);
    Ctx__exit_block(ctx);
    if(index == 0) Ctx__exit_block(ctx);
}

static void FusedCallExpr__emit_(Expr* self_, Ctx* ctx) {
    FusedCallExpr* self = (FusedCallExpr*)self_;
    const int line = self->line;
    const int scope = ctx->comp_vars.length;
    const int acc_depth = ctx->comp_acc;
    const bool method = self->kind == FUSED_JOIN;
    if(method) {
        /* [func, self] as CallExpr__emit_ leaves them, func compared */
        AttribExpr* attrib = (AttribExpr*)self->call->callable;
        vtemit_(attrib->child, ctx);
        Ctx__emit_(ctx, OP_LOAD_METHOD, Ctx__add_name(ctx, attrib->name), attrib->line);
        Ctx__emit_(ctx, OP_DUP_TOP_TWO, BC_NOARG, line);
        Ctx__emit_(ctx, OP_POP_TOP, BC_NOARG, line);                            // [func, self, func]
    } else {
        vtemit_(self->call->callable, ctx);                                     // [f]
        Ctx__emit_(ctx, OP_DUP_TOP, BC_NOARG, line);                            // [f, f]
    }
    Ctx__emit_(ctx, OP_LOAD_GLOBAL, Ctx__add_name(ctx, self->builtin), line);  // [.., builtin]
    Ctx__emit_(ctx, OP_IS_OP, 0, line);
    const int generic = Ctx__emit_(ctx, OP_POP_JUMP_IF_FALSE, BC_NOARG, line);  // [f] or [func, self]
    self->acc = self->best = self->item = self->seen = self->item_key = self->best_key = -1;
    self->found = Ctx__patches();
    switch(self->kind) {
        case FUSED_SUM:
            self->acc = comp_acc_slot(ctx);
            if(self->extra_count) {
                self->extras[0].slot = self->acc; /* start: the sum so far */
            } else {
                Ctx__emit_int(ctx, 0, line);
                Ctx__emit_(ctx, OP_STORE_FAST, self->acc, line);
            }
            break;
        case FUSED_MIN:
        case FUSED_MAX:
            self->best = comp_acc_slot(ctx);
            self->item = comp_acc_slot(ctx);
            self->seen = comp_acc_slot(ctx);
            for(int i = 0; i < self->extra_count; i++) self->extras[i].slot = comp_acc_slot(ctx);
            if(fused_extra(self, "key") >= 0) {
                self->item_key = comp_acc_slot(ctx);
                self->best_key = comp_acc_slot(ctx);
            }
            Ctx__emit_(ctx, OP_LOAD_FALSE, BC_NOARG, line);
            Ctx__emit_(ctx, OP_STORE_FAST, self->seen, line);
            break;
        case FUSED_ANY:
        case FUSED_ALL: break;
        default:
            /* tuple() and sorted() are called with the list */
            for(int i = 0; i < self->extra_count; i++) self->extras[i].slot = comp_acc_slot(ctx);
            if(self->kind == FUSED_TUPLE || self->kind == FUSED_SORTED) {
                Ctx__emit_(ctx, OP_DUP_TOP, BC_NOARG, line);
                Ctx__emit_(ctx, OP_LOAD_NULL, BC_NOARG, line);
            }
            Ctx__emit_(ctx, self->kind == FUSED_SET ? OP_BUILD_SET : OP_BUILD_LIST, 0, line);
            if(self->clauses.length > 1) {
                self->acc = comp_acc_slot(ctx);
                Ctx__emit_(ctx, OP_STORE_FAST, self->acc, line);
            }
            break;
    }
    fused_clause(ctx, self, 0);
    ctx->comp_vars.length = scope;
    switch(self->kind) {
        case FUSED_SUM: Ctx__emit_(ctx, OP_LOAD_FAST, self->acc, line); break;
        case FUSED_ANY:
        case FUSED_ALL: {
            Ctx__emit_(ctx, self->kind == FUSED_ANY ? OP_LOAD_FALSE : OP_LOAD_TRUE, BC_NOARG, line);
            const int done = Ctx__emit_(ctx, OP_JUMP_FORWARD, BC_NOARG, line);
            Ctx__patch_jumps(ctx, &self->found);
            Ctx__emit_(ctx, self->kind == FUSED_ANY ? OP_LOAD_TRUE : OP_LOAD_FALSE, BC_NOARG, line);
            Ctx__patch_jump(ctx, done);
            break;
        }
        case FUSED_MIN:
        case FUSED_MAX: {
            Ctx__emit_(ctx, OP_LOAD_FAST, self->seen, line);
            const int empty = Ctx__emit_(ctx, OP_POP_JUMP_IF_FALSE, BC_NOARG, line);
            Ctx__emit_(ctx, OP_LOAD_FAST, self->best, line);
            const int done = Ctx__emit_(ctx, OP_JUMP_FORWARD, BC_NOARG, line);
            Ctx__patch_jump(ctx, empty);
            const int fallback = fused_extra(self, "default");
            if(fallback >= 0) {
                Ctx__emit_(ctx, OP_LOAD_FAST, fallback, line);
            } else {
                /* No item: the builtin's own error, given an empty iterable. */
                Ctx__emit_(ctx, OP_DUP_TOP, BC_NOARG, line);
                Ctx__emit_(ctx, OP_LOAD_NULL, BC_NOARG, line);
                Ctx__emit_(ctx, OP_BUILD_TUPLE, 0, line);
                Ctx__emit_(ctx, OP_CALL, 1, line);
            }
            Ctx__patch_jump(ctx, done);
            break;
        }
        default:
            if(self->acc >= 0) Ctx__emit_(ctx, OP_LOAD_FAST, self->acc, line);
            if(self->kind == FUSED_TUPLE || self->kind == FUSED_SORTED || method) {
                /* sorted()'s keywords as they were given */
                for(int i = 0; i < self->extra_count; i++) {
                    Ctx__emit_name(ctx, self->extras[i].name, line);
                    Ctx__emit_(ctx, OP_LOAD_FAST, self->extras[i].slot, line);
                }
                Ctx__emit_(ctx, OP_CALL, (uint16_t)((self->extra_count << 8) | 1), line);
            }
            break;
    }
    /* The hidden locals keep nothing alive. */
    int held[8] = {self->acc, self->best, self->item, self->item_key, self->best_key, -1, -1, -1};
    for(int i = 0; i < self->extra_count; i++) held[5 + i] = self->extras[i].slot;
    for(int i = 0; i < 8; i++) {
        if(held[i] < 0 || (i >= 5 && held[i] == self->acc)) continue;
        Ctx__emit_(ctx, OP_LOAD_NONE, BC_NOARG, line);
        Ctx__emit_(ctx, OP_STORE_FAST, held[i], line);
    }
    ctx->comp_acc = acc_depth;
    if(!method) {
        Ctx__emit_(ctx, OP_ROT_TWO, BC_NOARG, line);  // [result, f]
        Ctx__emit_(ctx, OP_POP_TOP, BC_NOARG, line);  // [result]
    }
    const int end = Ctx__emit_(ctx, OP_JUMP_FORWARD, BC_NOARG, line);
    /* The call as written, the callee already evaluated (CallExpr__emit_). */
    Ctx__patch_jump(ctx, generic);
    if(!method) Ctx__emit_(ctx, OP_LOAD_NULL, BC_NOARG, BC_KEEPLINE);
    CallExpr__emit_arguments(self->call, ctx);
    Ctx__patch_jump(ctx, end);
}

static FusedCallExpr* FusedCallExpr__new(FrontendArena* arena, CallExpr* call, FusedKind kind, py_Name builtin) {
    const static ExprVt Vt = {.emit_ = FusedCallExpr__emit_};
    FusedCallExpr* self = FrontendArena__alloc_or_abort(arena, sizeof(FusedCallExpr));
    self->vt = &Vt;
    self->line = call->line;
    self->call = call;
    self->element = NULL;
    c11_vector__ctor(&self->clauses, sizeof(GeneratorClause));
    self->kind = kind;
    self->builtin = builtin;
    self->acc = self->best = self->item = self->seen = self->item_key = self->best_key = -1;
    self->extra_count = 0;
    c11_vector__ctor(&self->found, sizeof(int));
    return self;
}

/* context.c */
static void Ctx__ctor(Ctx* self, FrontendArena* arena, CodeObject* co, FuncDecl* func, int level, py_Name n_self) {
    self->arena = arena;
    PyHirParser__init(&self->hir, TINYPY_HIR_PARSER_EAGER && func &&
                      strcmp(co->src->filename->data, "<bind>") != 0);
    self->co = co;
    self->func = func;
    self->n_self = n_self;
    self->level = level;
    self->curr_iblock = 0;
    self->is_compiling_class = false;
    self->is_outline = false;
    self->is_genexpr = false;
    self->genexpr_lexical = false;
    self->genexpr_await = false;
    c11_vector__ctor(&self->s_expr, sizeof(Expr*));
    c11_vector__ctor(&self->global_names, sizeof(c11_smallmap_n2d_KV));
    ConstStringMap_init(&self->co_consts_string_dedup_map);
    c11_vector__ctor(&self->finalizers, sizeof(FinallyClause));
    c11_vector__ctor(&self->capture_requests, sizeof(c11_smallmap_n2d_KV));
    c11_vector__ctor(&self->walrus_targets, sizeof(c11_smallmap_n2d_KV));
    c11_vector__ctor(&self->nonlocal_names, sizeof(c11_smallmap_n2d_KV));
    c11_vector__ctor(&self->comp_vars, sizeof(CompVar));
    self->comp_acc = 0;
    c11_vector__ctor(&self->class_names, sizeof(c11_smallmap_n2d_KV));
}


static int Ctx__enter_block(Ctx* self, CodeBlockType type) {
    CodeBlock block = {type, self->curr_iblock, Ctx__count(self), -1, -1};
    c11_vector__push(CodeBlock, &self->co->blocks, block);
    self->curr_iblock = self->co->blocks.length - 1;
    return self->curr_iblock;
}

static void Ctx__exit_block(Ctx* self) {
    CodeBlock* block = c11__at(CodeBlock, &self->co->blocks, self->curr_iblock);
    block->end = Ctx__count(self);
    self->curr_iblock = block->parent;
    assert(self->curr_iblock >= 0);
}

static void Ctx__s_emit_decorators(Ctx* self, int count) {
    if(count == 0) return;
    assert(Ctx__s_size(self) >= count);
    // [obj]
    for(int i = 0; i < count; i++) {
        Expr* deco = Ctx__s_popx(self);
        vtemit_(deco, self);                                    // [obj, f]
        Ctx__emit_(self, OP_ROT_TWO, BC_NOARG, deco->line);     // [f, obj]
        Ctx__emit_(self, OP_LOAD_NULL, BC_NOARG, BC_KEEPLINE);  // [f, obj, NULL]
        Ctx__emit_(self, OP_ROT_TWO, BC_NOARG, BC_KEEPLINE);    // [obj, NULL, f]
        Ctx__emit_(self, OP_CALL, 1, deco->line);               // [obj]

    }
}

static int Ctx__count(const Ctx* self) {
    return self->hir.ops.length;
}

static int Ctx__emit_(Ctx* self, Opcode opcode, uint16_t arg, int line) {
    return PyHirParser__emit(&self->hir, opcode, arg, line, self->curr_iblock);
}

/* An int literal the lexer could not hold in int64 (TokenValue_BIGINT): the
 * constant is built from its text; negated it may fit int64 again. */
static void bigint_literal(const TokenValue* value, bool negated, py_Ref out) {
    assert(value->index == TokenValue_BIGINT);
    if(!tinypy_int_from_text(out, c11_string__sv(value->_str), 0)) c11__abort("int literal: out of memory");
    if(negated) {
        py_TValue positive = *out;
        if(!tinypy_int_neg(out, &positive)) c11__abort("int literal: out of memory");
    }
}

static int Ctx__emit_int(Ctx* self, int64_t value, int line) {
    if(INT16_MIN <= value && value <= INT16_MAX) {
        return Ctx__emit_(self, OP_LOAD_SMALL_INT, (uint16_t)value, line);
    } else {
        py_TValue tmp;
        py_newint(&tmp, value);
        return Ctx__emit_(self, OP_LOAD_CONST, Ctx__add_const(self, &tmp), line);
    }
}

static int Ctx__emit_name(Ctx* self, py_Name name, int line) {
    int index = Ctx__add_name(self, name);
    assert(index <= UINT16_MAX);
    return Ctx__emit_(self, OP_LOAD_NAME_AS_INT, (uint16_t)index, line);
}

static void Ctx__patch_to(Ctx* self, int index, int target) {
    PyHirParser__patch(&self->hir, index, target);
}

static void Ctx__patch_jump(Ctx* self, int index) {
    Ctx__patch_to(self, index, Ctx__count(self));
}

static void Ctx__emit_jump(Ctx* self, int target, int line) {
    int index = Ctx__emit_(self, OP_JUMP_FORWARD, BC_NOARG, line);
    Ctx__patch_to(self, index, target);
}

static int Ctx__add_varname(Ctx* self, py_Name name) {
    // TINYPY_MAX_CO_VARNAMES will be checked when pop_context(), not here
    return CodeObject__add_varname(self->co, name);
}

static int Ctx__add_name(Ctx* self, py_Name name) {
    assert(name != 0);
    return CodeObject__add_name(self->co, name);
}

static int Ctx__add_const_string(Ctx* self, c11_sv key) {
    if(key.size > 100) {
        py_Ref tmp = c11_vector__emplace(&self->co->consts);
        py_newstrv(tmp, key);
        int index = self->co->consts.length - 1;
        return index;
    }
    const int* val = ConstStringMap_get(&self->co_consts_string_dedup_map, key);
    if(val) {
        return *val;
    } else {
        py_Ref tmp = c11_vector__emplace(&self->co->consts);
        py_newstrv(tmp, key);
        int index = self->co->consts.length - 1;
        // dedup
        char* new_buf = FrontendArena__alloc_or_abort(self->arena, (size_t)key.size + 1);
        memcpy(new_buf, key.data, key.size);
        new_buf[key.size] = 0;
        if(ConstStringMap_insert(&self->co_consts_string_dedup_map,
                                 (c11_sv){new_buf, key.size}, index, NULL) == SMALL_MAP_OOM)
            c11__abort("constant string map: out of memory");
        return index;
    }
}

static int Ctx__add_const(Ctx* self, py_Ref v) {
    assert(v->type != tp_str);
    c11_vector__push(py_TValue, &self->co->consts, *v);
    return self->co->consts.length - 1;
}

static void Ctx__emit_class_attr(Ctx* self, py_Name name, int line) {
    FrontendArena__ensure_spare(self->arena, &self->class_names);
    c11_smallmap_n2d__set(&self->class_names, name, 1);
    Ctx__emit_(self, OP_STORE_CLASS_ATTR, Ctx__add_name(self, name), line);
}

static void Ctx__emit_store_name(Ctx* self, NameScope scope, py_Name name, int line) {
    switch(scope) {
        case NAME_LOCAL:
            Ctx__emit_(self, OP_STORE_FAST, Ctx__add_varname(self, name), line);
            break;
        case NAME_CLOSURE: Ctx__emit_(self, OP_STORE_CLOSURE, Ctx__add_name(self, name), line); break;
        case NAME_GLOBAL: {
            Opcode op = Ctx__dynamic_name(self, name) ? OP_STORE_NAME : OP_STORE_GLOBAL;
            Ctx__emit_(self, op, Ctx__add_name(self, name), line);
        } break;
        default: c11__unreachable();
    }
}

// emit top -> pop
static void Ctx__s_emit_top(Ctx* self) {
    assert(self->s_expr.length);
    Expr* top = c11_vector__back(Expr*, &self->s_expr);
    vtemit_(top, self);

    c11_vector__pop(&self->s_expr);
}

// push
static void Ctx__s_push(Ctx* self, Expr* expr) { FrontendArena__push(Expr*, self->arena, &self->s_expr, expr); }

// top
static Expr* Ctx__s_top(Ctx* self) {
    assert(self->s_expr.length);
    return c11_vector__back(Expr*, &self->s_expr);
}

// size
static int Ctx__s_size(Ctx* self) { return self->s_expr.length; }

// pop
static void Ctx__s_pop(Ctx* self) {
    assert(self->s_expr.length);
    c11_vector__pop(&self->s_expr);
}

// pop move
static Expr* Ctx__s_popx(Ctx* self) {
    assert(self->s_expr.length);
    Expr* top = c11_vector__back(Expr*, &self->s_expr);
    c11_vector__pop(&self->s_expr);
    return top;
}

/* compiler.c */
typedef struct Compiler Compiler;
typedef Error* (*PrattCallback)(Compiler* self);

typedef struct PrattRule {
    PrattCallback prefix;
    PrattCallback infix;
    enum Precedence precedence;
} PrattRule;

const static PrattRule rules[TK__COUNT__];

typedef struct Compiler {
    SourceData_ src;  // weakref
    FrontendArena* arena;

    Token* tokens;
    int tokens_length;
    py_Name n_self;

    int i;  // current token index
    int comprehension_iter;
    /* Inside the later alternatives of an or-pattern: the first capture the
     * alternatives share (they bind the same names); else -1. */
    int pattern_reuse;
    int star_handlers; /* try statements with `except*` so far: their hidden names */
    c11_vector /*T=CodeEmitContext*/ contexts;
} Compiler;

static void Compiler__ctor(Compiler* self, SourceData_ src, FrontendArena* arena, Token* tokens, int tokens_length) {
    self->src = src;
    self->arena = arena;
    self->tokens = tokens;
    self->tokens_length = tokens_length;
    self->n_self = py_name("self");
    self->i = 0;
    self->comprehension_iter = 0;
    self->pattern_reuse = -1;
    self->star_handlers = 0;
    c11_vector__ctor(&self->contexts, sizeof(Ctx));
}


/**************************************/
#define tk(i) (&self->tokens[i])
#define prev() (&self->tokens[self->i - 1])
#define curr() (&self->tokens[self->i])
#define next() (&self->tokens[self->i + 1])

#define advance() self->i++
#define mode() self->src->mode
#define ctx() (&c11_vector__back(Ctx, &self->contexts))

#define match_newlines() match_newlines_impl(self)

#define consume(expected)                                                                          \
    if(!match(expected))                                                                           \
        return SyntaxError(self,                                                                   \
                           "expected '%s', got '%s'",                                              \
                           TokenSymbols[expected],                                                 \
                           TokenSymbols[curr()->type]);
#define consume_end_stmt()                                                                         \
    if(!match_end_stmt(self)) return SyntaxError(self, "expected statement end")

#define check(B)                                                                                   \
    if((err = B)) return err

static NameScope name_scope(Compiler* self) {
    if(self->contexts.length <= 1 || ctx()->is_outline) return NAME_GLOBAL;
    return NAME_LOCAL;
}

/* The scope a statement binds `name` in (def, import, except/with ... as):
 * the current one unless the function declared the name global or nonlocal. */
static NameScope binding_scope(Compiler* self, py_Name name) {
    if(c11_smallmap_n2d__contains(&ctx()->global_names, name)) return NAME_GLOBAL;
    if(ctx()->nonlocal_names.length && c11_smallmap_n2d__contains(&ctx()->nonlocal_names, name))
        return NAME_CLOSURE;
    return name_scope(self);
}

/* True inside a real function body (module code and outlined module loops are not). */
static bool in_function(Compiler* self) {
    return self->contexts.length > 1 && !ctx()->is_outline;
}

static bool in_async_function(Compiler* self) {
    return in_function(self) && !ctx()->is_compiling_class &&
           (ctx()->func->type == FuncType_COROUTINE ||
            (ctx()->is_genexpr && ctx()->genexpr_await));
}

/* Where `await`, `async for` and `async with` may stand: an async function,
 * or module code (top-level await, Ctx__emit_await), but no class body. */
static bool can_await(Compiler* self) {
    return in_async_function(self) || (!in_function(self) && !ctx()->is_compiling_class);
}

Error* SyntaxError(Compiler* self, const char* fmt, ...) {
    Error* err = py_malloc(sizeof(Error));
    err->src = self->src;
    TINYPY_INCREF(self->src);
    Token* t = self->i == self->tokens_length ? prev() : curr();
    err->lineno = t->line;
    va_list args;
    va_start(args, fmt);
    vsnprintf(err->msg, sizeof(err->msg), fmt, args);
    va_end(args);
    return err;
}

/* Matchers */
static bool is_expression(Compiler* self, bool allow_slice) {
    PrattCallback prefix = rules[curr()->type].prefix;
    return prefix && (allow_slice || curr()->type != TK_COLON);
}

#define match(expected) (curr()->type == expected ? (++self->i) : 0)

static bool match_id_by_str(Compiler* self, const char* name) {
    if(curr()->type == TK_ID) {
        bool ok = c11__sveq2(Token__sv(curr()), name);
        if(ok) advance();
        return ok;
    }
    return false;
}

static bool match_newlines_impl(Compiler* self) {
    bool consumed = false;
    if(curr()->type == TK_EOL) {
        while(curr()->type == TK_EOL)
            advance();
        consumed = true;
    }
    return consumed;
}

static bool match_end_stmt(Compiler* self) {
    if(match(TK_SEMICOLON)) {
        match_newlines();
        return true;
    }
    if(match_newlines() || curr()->type == TK_EOF) return true;
    if(curr()->type == TK_DEDENT) return true;
    return false;
}

/* Expression */

/// Parse an expression and push it onto the stack.
static Error* parse_expression(Compiler* self, int precedence, bool allow_slice) {
    PrattCallback prefix = rules[curr()->type].prefix;
    if(!prefix || (curr()->type == TK_COLON && !allow_slice)) {
        return SyntaxError(self, "expected an expression, got %s", TokenSymbols[curr()->type]);
    }
    advance();
    Error* err;
    check(prefix(self));
    while(rules[curr()->type].precedence >= precedence &&
          (allow_slice || curr()->type != TK_COLON)) {
        TokenIndex op = curr()->type;
        advance();
        PrattCallback infix = rules[op].infix;
        if(infix == NULL) {
            return SyntaxError(self, "expected an infix operator, got %s", TokenSymbols[op]);
        }
        check(infix(self));
    }
    return NULL;
}

/* `**x`: an item of dict displays and calls only. */
static bool is_double_starred(const Expr* e) {
    return e->vt->is_starred && ((const StarredExpr*)e)->level == 2;
}

static Error* EXPR_TUPLE_ALLOW_SLICE(Compiler* self, bool allow_slice) {
    Error* err;
    check(parse_expression(self, PREC_LOWEST + 1, allow_slice));
    if(!match(TK_COMMA)) return NULL;
    // tuple expression     // (a, )
    int count = 1;
    do {
        if(!is_expression(self, allow_slice)) break;
        check(parse_expression(self, PREC_LOWEST + 1, allow_slice));
        count += 1;
    } while(match(TK_COMMA));
    // pop `count` expressions from the stack and merge them into a TupleExpr
    SequenceExpr* e = TupleExpr__new(self->arena, prev()->line, count);
    for(int i = count - 1; i >= 0; i--) {
        e->items[i] = Ctx__s_popx(ctx());
        if(is_double_starred(e->items[i])) return SyntaxError(self, "cannot use ** in a tuple");
    }
    Ctx__s_push(ctx(), (Expr*)e);
    return NULL;
}

/// Parse a simple expression.
static Error* EXPR(Compiler* self) { return parse_expression(self, PREC_LOWEST + 1, false); }

/// Parse a simple expression or a tuple of expressions.
static Error* EXPR_TUPLE(Compiler* self) { return EXPR_TUPLE_ALLOW_SLICE(self, false); }

static bool valid_assignment_target(Expr* target, bool allow_star) {
    if(target->vt->emit_store == GroupedExpr__emit_store)
        return valid_assignment_target(((GroupedExpr*)target)->child, allow_star);
    if(target->vt->is_starred)
        return allow_star && ((StarredExpr*)target)->level == 1 &&
               valid_assignment_target(((StarredExpr*)target)->child, false);
    if(target->vt->emit_store == TupleExpr__emit_store) {
        SequenceExpr* seq = (SequenceExpr*)target;
        int stars = 0;
        for(int i = 0; i < seq->itemCount; i++) {
            if(seq->items[i]->vt->is_starred && ++stars > 1) return false;
            if(!valid_assignment_target(seq->items[i], true)) return false;
        }
        return true;
    }
    return target->vt->emit_store != NULL;
}

// special case for `for loop` and `comp`
static Error* EXPR_VARS(Compiler* self) {
    Error* err;
    int count = 0;
    bool tuple = false;
    do {
        if(curr()->type == TK_IN && count > 0) break;
        check(parse_expression(self, PREC_COMPARISION + 1, false));
        count += 1;
        if(!match(TK_COMMA)) break;
        tuple = true;
    } while(true);
    if(tuple) {
        SequenceExpr* e = TupleExpr__new(self->arena, prev()->line, count);
        for(int i = count - 1; i >= 0; i--) {
            e->items[i] = Ctx__s_popx(ctx());
        }
        Ctx__s_push(ctx(), (Expr*)e);
    }
    if(!valid_assignment_target(Ctx__s_top(ctx()), false))
        return SyntaxError(self, "invalid assignment target");
    return NULL;
}

/* Misc */
static void push_global_context(Compiler* self, CodeObject* co) {
    co->start_line = self->i == 0 ? 1 : prev()->line;
    Ctx* ctx = FrontendArena__emplace(self->arena, &self->contexts);
    Ctx__ctor(ctx, self->arena, co, NULL, self->contexts.length, self->n_self);
}

/* What the functions nested in a scope do with one of its names. */
#define CAPTURE_READ 1
#define CAPTURE_WRITE 2

static void request_capture(Ctx* context, py_Name name, int flags) {
    int old = c11_smallmap_n2d__get(&context->capture_requests, name, 0);
    if((old | flags) == old) return;
    FrontendArena__ensure_spare(context->arena, &context->capture_requests);
    c11_smallmap_n2d__set(&context->capture_requests, name, old | flags);
}

/* `name` reaches no function scope from `decl`: there, and in the functions
 * nested in it that do not bind the name, it is a global. A function has a
 * capture for every free name it or its descendants read, so one without it
 * has nothing to patch. */
static void child_uses_global(FuncDecl* decl, py_Name name) {
    CodeObject* co = &decl->code;
    int at = -1;
    for(int i = 0; i < decl->captures.length; i++) {
        if(c11__at(FuncCapture, &decl->captures, i)->name == name) { at = i; break; }
    }
    if(at < 0) return;
    c11_vector__erase(FuncCapture, &decl->captures, at);
    for(int i = 0; i < co->source_words.length; i++) {
        PyHirSourceHeader h = PyHirSource__header(co, i);
        if((h.opcode == OP_LOAD_NONLOCAL || h.opcode == OP_STORE_CLOSURE) &&
           c11__getitem(py_Name, &co->names, h.immediate) == name) {
            Opcode replacement = h.opcode == OP_STORE_CLOSURE ? OP_STORE_GLOBAL : OP_LOAD_GLOBAL;
            if(co->source_packed) {
                uint32_t* word = c11__at(uint32_t, &co->source_words, i);
                *word = (*word & ~UINT32_C(255)) | replacement;
            } else c11__at(Bytecode, &co->source_words, i)->op = replacement;
        }
    }
    c11__foreach(FuncDecl_, &co->func_decls, child) child_uses_global(*child, name);
}

/* Does the code, or a function defined in it, read (or delete) the global `name`? */
static bool underscore_read(const CodeObject* co, py_Name name) {
    int index = c11_smallmap_n2d__get(&co->names_inv, name, -1);
    for(int i = 0; index >= 0 && i < co->source_words.length; i++) {
        PyHirSourceHeader h = PyHirSource__header(co, i);
        if(h.immediate != index) continue;
        switch(h.opcode) {
            case OP_LOAD_GLOBAL: case OP_LOAD_NONLOCAL: case OP_LOAD_NAME: case OP_LOAD_CLASS_GLOBAL:
            case OP_DELETE_GLOBAL: case OP_DELETE_NAME: return true;
            default: break;
        }
    }
    c11__foreach(FuncDecl_, &co->func_decls, child)
        if(underscore_read(&(*child)->code, name)) return true;
    return false;
}

static void underscore_discard(CodeObject* co, py_Name name) {
    int index = c11_smallmap_n2d__get(&co->names_inv, name, -1);
    for(int i = 0; index >= 0 && co->source_packed && i < co->source_words.length; i++) {
        PyHirSourceHeader h = PyHirSource__header(co, i);
        if(h.immediate == index && (h.opcode == OP_STORE_GLOBAL || h.opcode == OP_STORE_NAME))
            *c11__at(uint32_t, &co->source_words, i) = (uint32_t)OP_POP_TOP;
    }
    c11__foreach(FuncDecl_, &co->func_decls, child) underscore_discard(&(*child)->code, name);
}

/* The start of the outermost loop around the operation at `at`, or `at`:
 * nothing before that point runs again once the operation has. */
static int outermost_loop_start(const CodeObject* co, const PyHirSourceOp* ops, int at) {
    int start = at;
    for(int b = ops[at].region; b >= 0;) {
        const CodeBlock* block = c11__at(CodeBlock, &co->blocks, b);
        if(block->type == CodeBlockType_FOR_LOOP || block->type == CodeBlockType_WHILE_LOOP)
            start = block->start;
        b = block->parent;
    }
    return start;
}

/*
 * Lexical scoping, decided when a scope ends (every binding of it is known
 * only then, and so is every name the functions nested in it left free).
 *
 * A name bound anywhere in a function is local in all of it: a read compiled
 * before the first binding came out as LOAD_NONLOCAL and becomes the local,
 * so it sees the value a loop assigned, or raises UnboundLocalError.
 *
 * The other LOAD_NONLOCALs of a nested function are its free names. Each is
 * requested from the enclosing scope, which answers when it ends: a local of
 * it (FuncCapture::slot), a name it must itself receive from further out
 * (FUNC_CAPTURE_OUTER), or, when no function scope binds it, a global: the
 * nested code is patched to LOAD_GLOBAL and keeps its inline cache.
 *
 * A captured local needs a shared cell when a nested function assigns it
 * (`nonlocal`) or when it can be rebound after some function captured it;
 * every access here then goes through the cell (the *_DEREF operations) and
 * this function is opaque to the optimizer. The common captures are of names
 * whose bindings all come before the first capture and outside any loop
 * around it (parameters, values computed once): the value itself is copied
 * into the new function and this one keeps plain fast locals. A plain `def`
 * that calls itself captures the function being created.
 */
static Error* finish_captures(Compiler* self) {
    Ctx* context = ctx();
    CodeObject* co = context->co;
    FuncDecl* func = context->func;
    /* Fast locals belong to functions: module code, class bodies and outlined
     * module loops bind globals. */
    const bool real = func != NULL && !context->is_outline;
    const bool nested = real && func->nested;
    PyHirSourceOp* ops = context->hir.ops.data;
    int count = context->hir.ops.length;
    bool changed = false;
    if(real) {
        for(int i = 0; i < count; i++) {
            if(ops[i].opcode == OP_LOAD_NONLOCAL) {
                py_Name name = c11__getitem(py_Name, &co->names, ops[i].immediate);
                if(c11_smallmap_n2d__contains(&context->global_names, name)) {
                    if(nested) { ops[i].opcode = OP_LOAD_GLOBAL; changed = true; }
                    continue;
                }
                int local = c11_smallmap_n2d__get(&co->varnames_inv, name, -1);
                if(local >= 0) {
                    ops[i].opcode = OP_LOAD_FAST;
                    ops[i].immediate = (uint16_t)local;
                    changed = true;
                } else if(nested) request_capture(context, name, CAPTURE_READ);
            } else if(ops[i].opcode == OP_STORE_CLOSURE && nested) {
                request_capture(context, c11__getitem(py_Name, &co->names, ops[i].immediate), CAPTURE_WRITE);
            }
        }
    }
    uint8_t* captured = NULL;
    c11__foreach(c11_smallmap_n2d_KV, &context->capture_requests, entry) {
        py_Name name = entry->key;
        const bool global = c11_smallmap_n2d__contains(&context->global_names, name);
        int local = global || !real ? -1 : c11_smallmap_n2d__get(&co->varnames_inv, name, -1);
        if(local >= 0) {
            if(!captured) captured = FrontendArena__calloc(self->arena, (size_t)co->nlocals, 1);
            if(!captured) c11__abort("captures: out of memory");
            captured[local] |= (uint8_t)entry->value;
        } else if(nested && !global) {
            Ctx* parent = c11__at(Ctx, &self->contexts, self->contexts.length - 2);
            request_capture(parent, name, entry->value);
            FuncCapture capture = {name, FUNC_CAPTURE_OUTER};
            c11_vector__push(FuncCapture, &func->captures, capture);
        } else {
            if(!global && (entry->value & CAPTURE_WRITE))
                return SyntaxError(self, "no binding for nonlocal '%s' found", py_name2str(name));
            c11__foreach(FuncDecl_, &co->func_decls, child) child_uses_global(*child, name);
        }
    }
    if(context->genexpr_lexical) {
        Ctx__emit_(context, OP_CAPTURE_SCOPE, 0, BC_KEEPLINE);
        ops = context->hir.ops.data;
        count = context->hir.ops.length;
    }
    /* `_` (and a comprehension target `_`) that nothing reads: its stores
     * only discard the value. */
    for(int local = 0; real && local < co->nlocals; local++) {
        const char* name = py_name2str(c11__getitem(py_Name, &co->varnames, local));
        while(*name == '.') name++;
        if(name[0] != '_' || name[1] != '\0' || (captured && captured[local])) continue;
        if(func->starred_arg == local || func->starred_kwarg == local) continue;
        bool read = false, stored = false;
        c11__foreach(int32_t, &func->args, arg) read |= *arg == local;
        c11__foreach(FuncDeclKwArg, &func->kwargs, kw) read |= kw->index == local;
        for(int i = 0; !read && i < count; i++) {
            if(ops[i].immediate != local) continue;
            read = ops[i].opcode == OP_LOAD_FAST || ops[i].opcode == OP_DELETE_FAST;
            stored |= ops[i].opcode == OP_STORE_FAST;
        }
        if(read || !stored) continue;
        for(int i = 0; i < count; i++) {
            if(ops[i].opcode != OP_STORE_FAST || ops[i].immediate != local) continue;
            ops[i].opcode = OP_POP_TOP;
            ops[i].immediate = BC_NOARG;
        }
        changed = true;
    }
    if(changed) context->hir.linear.active = false;
    if(!captured) return NULL;

    /* The first function created with each local among its captures. */
    int32_t* first = FrontendArena__alloc_or_abort(self->arena, (size_t)co->nlocals * sizeof(int32_t));
    for(int i = 0; i < co->nlocals; i++) first[i] = INT32_MAX;
    for(int i = 0; i < count; i++) {
        if(ops[i].opcode != OP_LOAD_FUNCTION) continue;
        FuncDecl* child = c11__getitem(FuncDecl_, &co->func_decls, ops[i].immediate);
        c11__foreach(FuncCapture, &child->captures, capture) {
            if(capture->slot != FUNC_CAPTURE_OUTER) continue;
            int local = c11_smallmap_n2d__get(&co->varnames_inv, capture->name, -1);
            if(local < 0 || !captured[local]) continue; /* from further out */
            capture->slot = local;
            if(first[local] > i) first[local] = i;
        }
    }
    uint8_t* cells = FrontendArena__calloc(self->arena, (size_t)co->nlocals, 1);
    if(!cells) c11__abort("captures: out of memory");
    int ncells = 0;
    for(int local = 0; local < co->nlocals; local++) {
        if(!captured[local] || first[local] == INT32_MAX) continue;
        const int site = first[local], loop = outermost_loop_start(co, ops, site);
        bool cell = (captured[local] & CAPTURE_WRITE) != 0, recursive = false;
        for(int i = loop; !cell && i < count; i++) {
            if((ops[i].opcode != OP_STORE_FAST && ops[i].opcode != OP_DELETE_FAST) || ops[i].immediate != local)
                continue;
            if(i == site + 1 && loop == site && ops[i].opcode == OP_STORE_FAST) recursive = true;
            else cell = true;
        }
        if(cell) {
            cells[local] = 1;
            ncells++;
        } else if(recursive) {
            FuncDecl* child = c11__getitem(FuncDecl_, &co->func_decls, ops[site].immediate);
            c11__foreach(FuncCapture, &child->captures, capture)
                if(capture->slot == local) capture->slot = FUNC_CAPTURE_SELF;
        }
    }
    if(!ncells) return NULL;

    for(int i = 0; i < count; i++) {
        PyHirSourceOp* op = &ops[i];
        if((op->opcode == OP_LOAD_FAST || op->opcode == OP_STORE_FAST || op->opcode == OP_DELETE_FAST) &&
           cells[op->immediate]) {
            op->opcode = op->opcode == OP_LOAD_FAST ? OP_LOAD_DEREF :
                         op->opcode == OP_STORE_FAST ? OP_STORE_DEREF : OP_DELETE_DEREF;
        }
    }
    int32_t* positions = FrontendArena__alloc_or_abort(&context->hir.arena,
                                                       ((size_t)count + 1) * sizeof(int32_t));
    int length = ncells;
    for(int i = 0; i < count; i++) {
        positions[i] = length++;
        if(cells[0] && (ops[i].opcode == OP_LOAD_SELF_ATTR || ops[i].opcode == OP_STORE_SELF_ATTR)) length++;
    }
    positions[count] = length;
    c11_vector prefixed;
    c11_vector__ctor(&prefixed, sizeof(PyHirSourceOp));
    FrontendArena__reserve(&context->hir.arena, &prefixed, length);
    for(int i = 0; i < co->nlocals; i++) if(cells[i]) {
        PyHirSourceOp op = {OP_MAKE_CELL, (uint16_t)i, -1, co->start_line, 0};
        c11_vector__push(PyHirSourceOp, &prefixed, op);
    }
    for(int i = 0; i < count; i++) {
        PyHirSourceOp op = ops[i];
        if(op.target >= 0) op.target = positions[op.target];
        if(cells[0] && (op.opcode == OP_LOAD_SELF_ATTR || op.opcode == OP_STORE_SELF_ATTR)) {
            PyHirSourceOp receiver = {OP_LOAD_DEREF, 0, -1, op.line, op.region};
            c11_vector__push(PyHirSourceOp, &prefixed, receiver);
            op.opcode = op.opcode == OP_LOAD_SELF_ATTR ? OP_LOAD_ATTR : OP_STORE_ATTR;
        }
        c11_vector__push(PyHirSourceOp, &prefixed, op);
    }
    c11__foreach(CodeBlock, &co->blocks, block) {
        block->start = positions[block->start];
        if(block->end >= 0) block->end = positions[block->end];
        if(block->end2 >= 0) block->end2 = positions[block->end2];
    }
    c11__at(CodeBlock, &co->blocks, 0)->start = 0;
    context->hir.ops = prefixed;
    context->hir.linear.active = false;
    return NULL;
}

static Error* pop_context(Compiler* self, bool extract_docstring) {
    // add a `return None` in the end as a guard
    // previously, we only do this if the last opcode is not a return
    // however, this is buggy...since there may be a jump to the end (out of bound) even if the last
    // opcode is a return
    Ctx__emit_(ctx(), OP_RETURN_VALUE, BC_RETURN_VIRTUAL, BC_KEEPLINE);

    CodeObject* co = ctx()->co;
    // find the last valid token
    int j = self->i - 1;
    while(tk(j)->type == TK_EOL || tk(j)->type == TK_DEDENT || tk(j)->type == TK_EOF)
        j--;
    co->end_line = tk(j)->line;

    // some check here
    if(co->nlocals > TINYPY_MAX_CO_VARNAMES) {
        return SyntaxError(self, "maximum number of local variables exceeded");
    }
    if(co->consts.length > 65530) {
        return SyntaxError(self, "maximum number of constants exceeded");
    }
    // Classify functions from source operations, before compatibility projection.
    FuncDecl* func = ctx()->func;
    PyHirSourceOp* source_ops = ctx()->hir.ops.data;
#define SOURCE_OPCODE(i) (source_ops[i].opcode)
#define SOURCE_ARG(i) (source_ops[i].immediate)
    int codes_length = Ctx__count(ctx());
    if(func) {
        for(int i = 0; i < codes_length; i++) {
            if(SOURCE_OPCODE(i) == OP_YIELD_VALUE || SOURCE_OPCODE(i) == OP_FOR_ITER_YIELD_VALUE ||
               SOURCE_OPCODE(i) == OP_YIELD_FROM) {
                func->type = func->type == FuncType_COROUTINE
                                 ? FuncType_ASYNC_GENERATOR : FuncType_GENERATOR;
                break;
            }
        }
        if(func->type == FuncType_ASYNC_GENERATOR) {
            for(int i = 0; i < codes_length; i++)
                if(SOURCE_OPCODE(i) == OP_RETURN_VALUE && SOURCE_ARG(i) == 0)
                    return SyntaxError(self, "'return' with value in async generator");
        }

        if(func->type == FuncType_UNSET) {
            bool is_simple = true;
            if(func->kwargs.length > 0) is_simple = false;
            if(func->starred_arg >= 0) is_simple = false;
            if(func->starred_kwarg >= 0) is_simple = false;

            if(is_simple) {
                func->type = FuncType_SIMPLE;
            } else {
                func->type = FuncType_NORMAL;
            }
        }

        assert(func->type != FuncType_UNSET);
    }
    if(extract_docstring && func && codes_length >= 2 &&
       SOURCE_OPCODE(0) == OP_LOAD_CONST && SOURCE_OPCODE(1) == OP_POP_TOP) {
        py_TValue* c = c11__at(py_TValue, &co->consts, SOURCE_ARG(0));
        if(py_isstr(c)) {
            func->docstring = c11_strdup(py_tostr(c));
            SOURCE_OPCODE(0) = OP_NO_OP;
            SOURCE_OPCODE(1) = OP_NO_OP;
            ctx()->hir.linear.active = false;
        }
    }
#undef SOURCE_OPCODE
#undef SOURCE_ARG

    Error* capture_error = finish_captures(self);
    if(capture_error) return capture_error;
    source_ops = ctx()->hir.ops.data;
    codes_length = Ctx__count(ctx());
    if(!PyHirParser__project(&ctx()->hir, co))
        return SyntaxError(self, "invalid or out-of-range control flow in code object");
    if(func) Memo__analyze_source(func, source_ops, codes_length);
#if TINYPY_HIR_PARSER_EAGER
    if(func && !co->is_outline && strcmp(co->src->filename->data, "<bind>") != 0)
        RegVM__try_parser_code(func, &ctx()->hir);
#endif
    PyHirParser__destroy(&ctx()->hir);
    ConstStringMap_destroy(&ctx()->co_consts_string_dedup_map);
    c11_vector__pop(&self->contexts);
    return NULL;
}

/* Expression Callbacks */
static Error* exprLiteral(Compiler* self) {
    const TokenValue* value = &prev()->value;
    int line = prev()->line;
    if(value->index == TokenValue_STR && curr()->type == TK_STR) {
        /* Adjacent string literals are one literal. */
        int size = value->_str->size;
        for(int i = self->i; tk(i)->type == TK_STR; i++) size += tk(i)->value._str->size;
        c11_string* joined = FrontendArena__alloc_or_abort(self->arena, sizeof(c11_string) + (size_t)size + 1);
        joined->size = 0;
        for(const Token* part = prev(); part == prev() || part->type == TK_STR; part++) {
            memcpy(joined->data + joined->size, part->value._str->data, (size_t)part->value._str->size);
            joined->size += part->value._str->size;
        }
        joined->data[joined->size] = '\0';
        while(curr()->type == TK_STR) advance();
        TokenValue* whole = FrontendArena__alloc_or_abort(self->arena, sizeof(TokenValue));
        *whole = *value;
        whole->_str = joined;
        value = whole;
    }
    LiteralExpr* e = LiteralExpr__new(self->arena, line, value);
    Ctx__s_push(ctx(), (Expr*)e);
    return NULL;
}

static Error* exprBytes(Compiler* self) {
    c11_sv sv = c11_string__sv(prev()->value._str);
    Ctx__s_push(ctx(), (Expr*)RawStringExpr__new(self->arena, prev()->line, sv, OP_BUILD_BYTES));
    return NULL;
}

static Error* exprFString(Compiler* self) {
    // @fstr-begin, [@fstr-cpnt | <expr>]*, @fstr-end
    int count = 0;
    int line = prev()->line;
    while(true) {
        if(match(TK_FSTR_END)) {
            SequenceExpr* e = FStringExpr__new(self->arena, line, count);
            for(int i = count - 1; i >= 0; i--) {
                e->items[i] = Ctx__s_popx(ctx());
            }
            Ctx__s_push(ctx(), (Expr*)e);
            return NULL;
        } else if(match(TK_FSTR_CPNT)) {
            // OP_LOAD_CONST
            LiteralExpr* e = LiteralExpr__new(self->arena, prev()->line, &prev()->value);
            Ctx__s_push(ctx(), (Expr*)e);
            count++;
        } else {
            // {a!r:.2f}
            Error* err = EXPR(self);
            if(err) return err;
            count++;

            if(match(TK_FSTR_DEBUG)) {
                /* `{expr=}`: its text, then its repr() unless a conversion or
                 * a format follows. */
                Expr* value = Ctx__s_popx(ctx());
                Ctx__s_push(ctx(), (Expr*)LiteralExpr__new(self->arena, prev()->line, &prev()->value));
                count++;
                if(curr()->type != TK_FSTR_SPEC)
                    value = (Expr*)FStringSpecExpr__new(self->arena, prev()->line, value, (c11_sv){"!r", 2});
                Ctx__s_push(ctx(), value);
            }
            if(curr()->type == TK_FSTR_SPEC && curr()->value.index != TokenValue_I64) {
                advance();
                c11_sv spec = Token__sv(prev());
                // ':.2f}' -> ':.2f'
                spec.size--;
                Expr* child = Ctx__s_popx(ctx());
                FStringSpecExpr* e = FStringSpecExpr__new(self->arena, prev()->line, child, spec);
                Ctx__s_push(ctx(), (Expr*)e);
            } else if(curr()->type == TK_FSTR_SPEC) {
                /* A specification with fields of its own, `{x:{width}.{digits}f}`:
                 * its pieces and expressions make a string, formatted at run time. */
                int spec_line = curr()->line, parts = 0;
                while(true) {
                    if(curr()->type != TK_FSTR_SPEC) return SyntaxError(self, "f-string: invalid format specification");
                    advance();
                    const bool partial = prev()->value.index == TokenValue_I64;
                    c11_sv text = Token__sv(prev());
                    text.size--;
                    if(text.size > 0) {
                        c11_string* piece = FrontendArena__alloc_or_abort(self->arena, sizeof(c11_string) + (size_t)text.size + 1);
                        piece->size = text.size;
                        memcpy(piece->data, text.data, (size_t)text.size);
                        piece->data[text.size] = '\0';
                        TokenValue* value = FrontendArena__alloc_or_abort(self->arena, sizeof(TokenValue));
                        *value = (TokenValue){TokenValue_STR, ._str = piece};
                        Ctx__s_push(ctx(), (Expr*)LiteralExpr__new(self->arena, spec_line, value));
                        parts++;
                    }
                    if(!partial) break;
                    err = EXPR(self);
                    if(err) return err;
                    parts++;
                }
                SequenceExpr* spec = FStringExpr__new(self->arena, spec_line, parts);
                for(int i = parts - 1; i >= 0; i--) spec->items[i] = Ctx__s_popx(ctx());
                Expr* child = Ctx__s_popx(ctx());
                Ctx__s_push(ctx(), (Expr*)FStringFieldExpr__new(self->arena, spec_line, child, (Expr*)spec));
            }
        }
    }
}

static Error* exprImag(Compiler* self) {
    Ctx__s_push(ctx(), (Expr*)ImagExpr__new(self->arena, prev()->line, prev()->value._f64));
    return NULL;
}

static FuncDecl_ push_f_context(Compiler* self, c11_sv name, int* out_index);
static FuncDecl_ new_f_decl(Compiler* self, c11_sv name, int* out_index);
static void push_f_ctx(Compiler* self, FuncDecl_ decl);
static Error* _compile_f_args(Compiler* self, FuncDecl* decl, bool is_lambda);

/* Pop the `n` default expressions `_compile_f_args` left on the enclosing
 * context's stack, in declaration order. */
static Expr** take_dynamic_defaults(Compiler* self, int n) {
    if(n == 0) return NULL;
    Expr** defaults = FrontendArena__alloc_or_abort(self->arena, (size_t)n * sizeof(Expr*));
    for(int i = n - 1; i >= 0; i--)
        defaults[i] = Ctx__s_popx(ctx());
    return defaults;
}

static Error* exprLambda(Compiler* self) {
    Error* err;
    int line = prev()->line;
    int decl_index;
    /* The parameters (and their default expressions) belong to the enclosing scope. */
    FuncDecl_ decl = new_f_decl(self, (c11_sv){"<lambda>", 8}, &decl_index);
    if(!match(TK_COLON)) {
        check(_compile_f_args(self, decl, true));
        consume(TK_COLON);
    }
    push_f_ctx(self, decl);
    // https://github.com/tinypy/tinypy/issues/37
    check(parse_expression(self, PREC_LAMBDA + 1, false));
    Ctx__s_emit_top(ctx());
    Ctx__emit_(ctx(), OP_RETURN_VALUE, BC_NOARG, BC_KEEPLINE);
    check(pop_context(self, false));
    LambdaExpr* e = LambdaExpr__new(self->arena, line, decl_index);
    e->ndefaults = FuncDecl__dynamic_defaults(decl);
    e->defaults = take_dynamic_defaults(self, e->ndefaults);
    Ctx__s_push(ctx(), (Expr*)e);
    return NULL;
}

static Error* exprOr(Compiler* self) {
    Error* err;
    int line = prev()->line;
    check(parse_expression(self, PREC_LOGICAL_OR + 1, false));
    LogicBinaryExpr* e = LogicBinaryExpr__new(self->arena, line, OP_JUMP_IF_TRUE_OR_POP);
    e->rhs = Ctx__s_popx(ctx());
    e->lhs = Ctx__s_popx(ctx());
    Ctx__s_push(ctx(), (Expr*)e);
    return NULL;
}

static Error* exprAnd(Compiler* self) {
    Error* err;
    int line = prev()->line;
    check(parse_expression(self, PREC_LOGICAL_AND + 1, false));
    LogicBinaryExpr* e = LogicBinaryExpr__new(self->arena, line, OP_JUMP_IF_FALSE_OR_POP);
    e->rhs = Ctx__s_popx(ctx());
    e->lhs = Ctx__s_popx(ctx());
    Ctx__s_push(ctx(), (Expr*)e);
    return NULL;
}

static Error* exprWalrus(Compiler* self) {
    Error* err;
    int line = prev()->line;
    if(self->comprehension_iter) return SyntaxError(self, "assignment expression in comprehension iterable");
    // LHS is on the stack; verify it's a simple name
    Expr* lhs = Ctx__s_top(ctx());
    if(!lhs->vt->is_name) { return SyntaxError(self, "':=' target must be a simple name"); }
    check(parse_expression(self, PREC_NAMED_EXPR + 1, false));
    Expr* rhs = Ctx__s_popx(ctx());
    NameExpr* name = (NameExpr*)Ctx__s_popx(ctx());
    if(ctx()->is_genexpr) {
        int parent_index = self->contexts.length - 2;
        while(parent_index > 0 && c11__at(Ctx, &self->contexts, parent_index)->is_genexpr) parent_index--;
        Ctx* parent = c11__at(Ctx, &self->contexts, parent_index);
        if(parent->is_compiling_class)
            return SyntaxError(self, "assignment expression in comprehension in class body");
        bool global = parent_index == 0 || parent->is_outline ||
                      c11_smallmap_n2d__contains(&parent->global_names, name->name);
        name->scope = global ? NAME_GLOBAL : NAME_CLOSURE;
        if(!global) {
            Ctx__add_varname(parent, name->name);
            request_capture(parent, name->name, CAPTURE_WRITE);
        }
        for(int i = parent_index + 1; i < self->contexts.length; i++) {
            Ctx* context = c11__at(Ctx, &self->contexts, i);
            FrontendArena__ensure_spare(self->arena, &context->walrus_targets);
            c11_smallmap_n2d__set(&context->walrus_targets, name->name, 1);
            if(global) {
                FrontendArena__ensure_spare(self->arena, &context->global_names);
                c11_smallmap_n2d__set(&context->global_names, name->name, 1);
            } else request_capture(context, name->name, CAPTURE_WRITE);
        }
    }
    NamedExpr* e = NamedExpr__new(self->arena, line, name, rhs);
    Ctx__s_push(ctx(), (Expr*)e);
    return NULL;
}

static Error* exprTernary(Compiler* self) {
    // [true_expr]
    Error* err;
    int line = prev()->line;
    check(parse_expression(self, PREC_TERNARY + 1, false));  // [true_expr, cond]
    consume(TK_ELSE);
    /* `a if x else b if y else c` chains to the right. */
    check(parse_expression(self, PREC_TERNARY, false));  // [true_expr, cond, false_expr]
    TernaryExpr* e = TernaryExpr__new(self->arena, line);
    e->false_expr = Ctx__s_popx(ctx());
    e->cond = Ctx__s_popx(ctx());
    e->true_expr = Ctx__s_popx(ctx());
    Ctx__s_push(ctx(), (Expr*)e);
    return NULL;
}

static Error* exprBinaryOp(Compiler* self) {
    Error* err;
    int line = prev()->line;
    TokenIndex op = prev()->type;
    int precedence = rules[op].precedence;
    if(op != TK_POW) {
        // if not right associative, increase precedence
        precedence += 1;
    }
    check(parse_expression(self, precedence, false));
    BinaryExpr* e = BinaryExpr__new(self->arena, line, op, false);
    if(op == TK_IN || op == TK_NOT_IN) {
        e->lhs = Ctx__s_popx(ctx());
        e->rhs = Ctx__s_popx(ctx());
    } else {
        e->rhs = Ctx__s_popx(ctx());
        e->lhs = Ctx__s_popx(ctx());
    }
    Ctx__s_push(ctx(), (Expr*)e);
    return NULL;
}

/* Await binds tighter than exponentiation, but includes calls/attributes. */
static Error* exprAwait(Compiler* self) {
    Error* err;
    int line = prev()->line;
    if(!can_await(self))
        return SyntaxError(self, "'await' outside async function");
    if(ctx()->is_genexpr) ctx()->func->type = FuncType_COROUTINE;
    check(parse_expression(self, PREC_PRIMARY, false));
    Ctx__s_push(ctx(), AwaitExpr__new(self->arena, line, Ctx__s_popx(ctx())));
    return NULL;
}

static Error* exprYield(Compiler* self) {
    Error* err;
    int line = prev()->line;
    if(ctx()->is_genexpr) return SyntaxError(self, "'yield' inside generator expression");
    if(!in_function(self)) return SyntaxError(self, "'yield' outside function");
    if(is_expression(self, false)) {
        check(EXPR_TUPLE(self));
    } else {
        Ctx__s_push(ctx(), (Expr*)Literal0Expr__new(self->arena, line, TK_NONE));
    }
    Expr* child = (Expr*)UnaryExpr__new(self->arena, line, Ctx__s_popx(ctx()), OP_YIELD_VALUE);
    Ctx__s_push(ctx(), (Expr*)UnaryExpr__new(self->arena, line, child, OP_YIELD_RESUME));
    return NULL;
}

static Error* exprYieldFrom(Compiler* self) {
    Error* err;
    if(ctx()->is_genexpr) return SyntaxError(self, "'yield from' inside generator expression");
    int line = prev()->line;
    if(!in_function(self)) return SyntaxError(self, "'yield from' outside function");
    if(ctx()->func->type == FuncType_COROUTINE)
        return SyntaxError(self, "'yield from' inside async function");
    check(EXPR(self));
    Expr* child = (Expr*)UnaryExpr__new(self->arena, line, Ctx__s_popx(ctx()), OP_GET_ITER);
    Ctx__s_push(ctx(), (Expr*)UnaryExpr__new(self->arena, line, child, OP_YIELD_FROM));
    return NULL;
}

static Error* exprNot(Compiler* self) {
    Error* err;
    int line = prev()->line;
    check(parse_expression(self, PREC_LOGICAL_NOT + 1, false));
    UnaryExpr* e = UnaryExpr__new(self->arena, line, Ctx__s_popx(ctx()), OP_UNARY_NOT);
    Ctx__s_push(ctx(), (Expr*)e);
    return NULL;
}

static Error* exprUnaryOp(Compiler* self) {
    Error* err;
    int line = prev()->line;
    TokenIndex op = prev()->type;
    check(parse_expression(self, PREC_UNARY + 1, false));
    Expr* e = Ctx__s_popx(ctx());
    switch(op) {
        case TK_SUB: {
            // constant fold: a number only (`-'abc'` is the str's negation, a TypeError),
            // and `- -3` is 3
            LiteralExpr* le = e->vt->is_literal ? (LiteralExpr*)e : NULL;
            if(le != NULL && (le->value->index == TokenValue_I64 || le->value->index == TokenValue_F64 ||
                              le->value->index == TokenValue_BIGINT)) {
                le->negated = !le->negated;
                Ctx__s_push(ctx(), e);
            } else {
                Ctx__s_push(ctx(), (Expr*)UnaryExpr__new(self->arena, line, e, OP_UNARY_NEGATIVE));
            }
            break;
        }
        case TK_ADD: {
            // constant fold: `+5` is 5 (and `+'abc'` a TypeError, when it runs)
            const LiteralExpr* le = e->vt->is_literal ? (const LiteralExpr*)e : NULL;
            if(le != NULL && (le->value->index == TokenValue_I64 || le->value->index == TokenValue_F64 ||
                              le->value->index == TokenValue_BIGINT)) {
                Ctx__s_push(ctx(), e);
            } else {
                Ctx__s_push(ctx(), (Expr*)UnaryExpr__new(self->arena, line, e, OP_UNARY_POSITIVE));
            }
            break;
        }
        case TK_INVERT: Ctx__s_push(ctx(), (Expr*)UnaryExpr__new(self->arena, line, e, OP_UNARY_INVERT)); break;
        case TK_MUL: Ctx__s_push(ctx(), (Expr*)StarredExpr__new(self->arena, line, e, 1)); break;
        case TK_POW: Ctx__s_push(ctx(), (Expr*)StarredExpr__new(self->arena, line, e, 2)); break;
        default: assert(false);
    }
    return NULL;
}

/* Parentheses/call arguments only: a for at this bracket depth introduces a
 * generator expression. Commas before it belong to ordinary tuples/arguments. */
static bool generator_ahead(Compiler* self, bool* asynchronous) {
    int depth = 0;
    bool found = false;
    *asynchronous = false;
    for(int i = self->i; i < self->tokens_length; i++) {
        TokenIndex type = tk(i)->type;
        if(depth == 0) {
            if(type == TK_RPAREN || type == TK_RBRACKET || type == TK_RBRACE ||
               type == TK_EOF || type == TK_EOL || type == TK_SEMICOLON ||
               (type == TK_COMMA && !found)) break;
            if(type == TK_FOR) found = true;
            if(type == TK_ASYNC && i + 1 < self->tokens_length && tk(i + 1)->type == TK_FOR)
                *asynchronous = true;
        }
        if(type == TK_LPAREN || type == TK_LBRACKET || type == TK_LBRACE) depth++;
        else if(type == TK_RPAREN || type == TK_RBRACKET || type == TK_RBRACE) depth--;
    }
    return found;
}

static void generator_target_names(Ctx* context, Expr* target) {
    if(target->vt->is_name) {
        Ctx__add_varname(context, ((NameExpr*)target)->name);
    } else if(target->vt->emit_store == GroupedExpr__emit_store) {
        generator_target_names(context, ((GroupedExpr*)target)->child);
    } else if(target->vt->is_starred) {
        generator_target_names(context, ((StarredExpr*)target)->child);
    } else if(target->vt->emit_store == TupleExpr__emit_store) {
        SequenceExpr* tuple = (SequenceExpr*)target;
        for(int i = 0; i < tuple->itemCount; i++) generator_target_names(context, tuple->items[i]);
    }
}

typedef struct CompAhead {
    bool found;        /* a `for` at this bracket depth: a comprehension */
    bool asynchronous; /* `async for` */
    bool closure;      /* creates functions: a lambda, a generator expression in parentheses */
    bool dict;         /* `key: value for ...` */
} CompAhead;

/* Just after an opening `[` or `{`: is this a comprehension, and of which
 * kind? A comma before the first `for` makes it a display (a lambda's
 * parameter list has commas of its own). */
static CompAhead comprehension_ahead(Compiler* self) {
    CompAhead r = {false, false, false, false};
    TokenIndex open[32];
    int depth = 0, lambdas = 0;
    for(int i = self->i; i < self->tokens_length; i++) {
        TokenIndex type = tk(i)->type;
        if(type == TK_EOF) break;
        if(type == TK_LPAREN || type == TK_LBRACKET || type == TK_LBRACE) {
            if(depth < 32) open[depth] = type;
            else r.closure = true;
            depth++;
        } else if(type == TK_RPAREN || type == TK_RBRACKET || type == TK_RBRACE) {
            if(depth == 0) break;
            depth--;
        } else if(type == TK_LAMBDA) {
            r.closure = true;
            if(depth == 0) lambdas++;
        } else if(depth > 0) {
            if(type == TK_FOR && depth <= 32 && open[depth - 1] == TK_LPAREN) r.closure = true;
        } else if(type == TK_COLON) {
            if(lambdas) lambdas--;
            else if(!r.found) r.dict = true;
        } else if(type == TK_COMMA) {
            if(!lambdas && !r.found) break;
        } else if(type == TK_FOR) {
            r.found = true;
        } else if(type == TK_ASYNC && i + 1 < self->tokens_length && tk(i + 1)->type == TK_FOR) {
            r.asynchronous = true;
        }
    }
    return r;
}

/*
 * A comprehension compiled as a function of its own, called with the first
 * iterator: a generator expression (`build` OP_NO_OP), or a list/set/dict
 * comprehension that cannot run inline: at module or class level (there are
 * no fast locals for its targets, and they must not leak into the namespace)
 * or one that creates functions (they capture its targets through cells of
 * this scope, and the enclosing function keeps its plain locals).
 */
static Error* compile_scoped_comp(Compiler* self, int line, Opcode build, bool asynchronous) {
    Error* err;
    int decl_index;
    const bool generator = build == OP_NO_OP;
    const char* name = generator ? "<genexpr>" : build == OP_BUILD_LIST ? "<listcomp>" :
                       build == OP_BUILD_SET ? "<setcomp>" : "<dictcomp>";
    /* In an async function a comprehension may await: its function is then a
     * coroutine, awaited where the comprehension stands. */
    const bool awaitable = generator || can_await(self);
    FuncDecl_ decl = push_f_context(self, (c11_sv){name, (int)strlen(name)}, &decl_index);
    decl->code.start_line = line;
    ctx()->is_genexpr = ctx()->genexpr_lexical = true;
    ctx()->genexpr_await = awaitable;
    if(asynchronous) decl->type = FuncType_COROUTINE;
    FuncDecl__add_arg(decl, py_name(".0"));
    const int first = self->i;
    check(EXPR(self));
    Expr* element = Ctx__s_popx(ctx());
    if(element->vt->is_starred)
        return SyntaxError(self, generator ? "iterable unpacking in generator expression"
                                           : "iterable unpacking cannot be used in comprehension");
    if(build == OP_BUILD_DICT) {
        consume(TK_COLON);
        check(EXPR(self));
        DictItemExpr* item = DictItemExpr__new(self->arena, prev()->line);
        item->value = Ctx__s_popx(ctx());
        item->key = element;
        element = (Expr*)item;
    }
    c11_vector clauses;
    c11_vector__ctor(&clauses, sizeof(GeneratorClause));
    Expr* outer_iter = NULL;
    bool outer_async = false;
    do {
        GeneratorClause clause = {0};
        c11_vector__ctor(&clause.filters, sizeof(Expr*));
        clause.asynchronous = match(TK_ASYNC);
        consume(TK_FOR);
        if(clause.asynchronous) decl->type = FuncType_COROUTINE;
        check(EXPR_VARS(self));
        clause.target = Ctx__s_popx(ctx());
        consume(TK_IN);
        if(clauses.length == 0) {
            /* Parse the outer iterable in the enclosing lexical scope. Moving
             * the context transfers ownership of its HIR/string-map storage. */
            Ctx generator_context = *ctx();
            c11_vector__pop(&self->contexts);
            self->comprehension_iter++;
            err = parse_expression(self, PREC_TERNARY + 1, false);
            self->comprehension_iter--;
            if(err) {
                PyHirParser__destroy(&generator_context.hir);
                ConstStringMap_destroy(&generator_context.co_consts_string_dedup_map);
                return err;
            }
            outer_iter = Ctx__s_popx(ctx());
            outer_async = clause.asynchronous;
            FrontendArena__push(Ctx, self->arena, &self->contexts, generator_context);
        } else {
            self->comprehension_iter++;
            err = parse_expression(self, PREC_TERNARY + 1, false);
            self->comprehension_iter--;
            if(err) return err;
            clause.iter = Ctx__s_popx(ctx());
        }
        while(match(TK_IF)) {
            check(parse_expression(self, PREC_TERNARY + 1, false));
            Expr* filter = Ctx__s_popx(ctx());
            FrontendArena__push(Expr*, self->arena, &clause.filters, filter);
        }
        generator_target_names(ctx(), clause.target);
        FrontendArena__push(GeneratorClause, self->arena, &clauses, clause);
    } while(curr()->type == TK_FOR || curr()->type == TK_ASYNC);
    c11__foreach(c11_smallmap_n2d_KV, &ctx()->walrus_targets, target) {
        if(c11_smallmap_n2d__contains(&ctx()->co->varnames_inv, target->key))
            return SyntaxError(self, "assignment expression rebinds comprehension iteration variable");
    }
    CompEmit e = {&clauses, element, OP_YIELD_VALUE, -1, true};
    if(!generator) {
        e.add = build == OP_BUILD_LIST ? OP_LIST_APPEND : build == OP_BUILD_SET ? OP_SET_ADD : OP_DICT_ADD;
        Ctx__emit_(ctx(), build, 0, line);
        if(clauses.length > 1) {
            e.acc = comp_acc_slot(ctx());
            Ctx__emit_(ctx(), OP_STORE_FAST, e.acc, line);
        }
    }
    emit_comp_clause(ctx(), &e, 0);
    if(!generator) {
        if(e.acc >= 0) Ctx__emit_(ctx(), OP_LOAD_FAST, e.acc, BC_KEEPLINE);
        Ctx__emit_(ctx(), OP_RETURN_VALUE, BC_NOARG, BC_KEEPLINE);
    }
    const int end = self->i;
    check(pop_context(self, false));
    GeneratorExpr* result = FrontendArena__alloc_or_abort(self->arena, sizeof(*result));
    *result = (GeneratorExpr){.vt=&GeneratorExpr__vt,.line=line,.index=decl_index,
                             .outer_iter=outer_iter,.asynchronous=outer_async,
                             .generator=generator,.first=first,.end=end};
    Expr* value = (Expr*)result;
    if(!generator && decl->type == FuncType_COROUTINE) value = AwaitExpr__new(self->arena, line, value);
    Ctx__s_push(ctx(), value);
    return NULL;
}

static Error* compile_generator_expr(Compiler* self, int line, bool asynchronous) {
    return compile_scoped_comp(self, line, OP_NO_OP, asynchronous);
}

/* A comprehension inside a function that creates no functions: its loops run
 * inline (CompExpr), on hidden locals of the enclosing function. */
static Error* compile_inline_comp(Compiler* self, int line, Opcode build) {
    Error* err;
    check(EXPR(self));
    Expr* element = Ctx__s_popx(ctx());
    if(element->vt->is_starred) return SyntaxError(self, "iterable unpacking cannot be used in comprehension");
    if(build == OP_BUILD_DICT) {
        consume(TK_COLON);
        check(EXPR(self));
        DictItemExpr* item = DictItemExpr__new(self->arena, prev()->line);
        item->value = Ctx__s_popx(ctx());
        item->key = element;
        element = (Expr*)item;
    }
    CompExpr* ce = CompExpr__new(self->arena, line, build,
                                 build == OP_BUILD_LIST ? OP_LIST_APPEND :
                                 build == OP_BUILD_SET ? OP_SET_ADD : OP_DICT_ADD);
    ce->expr = element;
    do {
        GeneratorClause clause = {0};
        c11_vector__ctor(&clause.filters, sizeof(Expr*));
        consume(TK_FOR);
        check(EXPR_VARS(self));
        clause.target = Ctx__s_popx(ctx());
        consume(TK_IN);
        self->comprehension_iter++;
        err = parse_expression(self, PREC_TERNARY + 1, false);
        self->comprehension_iter--;
        if(err) return err;
        clause.iter = Ctx__s_popx(ctx());
        while(match(TK_IF)) {
            check(parse_expression(self, PREC_TERNARY + 1, false));
            Expr* filter = Ctx__s_popx(ctx());
            FrontendArena__push(Expr*, self->arena, &clause.filters, filter);
        }
        FrontendArena__push(GeneratorClause, self->arena, &ce->clauses, clause);
    } while(curr()->type == TK_FOR);
    Ctx__s_push(ctx(), (Expr*)ce);
    return NULL;
}

/* The bracket closing the one opened at token `i`, before `end`, or -1. */
static int closing_bracket(Compiler* self, int i, int end) {
    int depth = 0;
    for(; i < end; i++) {
        switch(tk(i)->type) {
            case TK_LPAREN:
            case TK_LBRACKET:
            case TK_LBRACE: depth++; break;
            case TK_RPAREN:
            case TK_RBRACKET:
            case TK_RBRACE:
                if(--depth == 0) return i;
                break;
            default: break;
        }
    }
    return -1;
}

/* The first token in [lo, hi), outside brackets, of type `a` or `b`; or hi. */
static int top_level_token(Compiler* self, int lo, int hi, TokenIndex a, TokenIndex b) {
    int depth = 0;
    for(int i = lo; i < hi; i++) {
        const TokenIndex type = tk(i)->type;
        if(depth == 0 && (type == a || type == b)) return i;
        if(type == TK_LPAREN || type == TK_LBRACKET || type == TK_LBRACE) depth++;
        else if(type == TK_RPAREN || type == TK_RBRACKET || type == TK_RBRACE) depth--;
    }
    return hi;
}

/* Is a function made in [lo, hi): a lambda or a generator expression? Then a
 * comprehension around it has a scope of its own (comprehension_ahead). */
static bool makes_function(Compiler* self, int lo, int hi) {
    TokenIndex open[32];
    int depth = 0;
    for(int i = lo; i < hi; i++) {
        const TokenIndex type = tk(i)->type;
        if(type == TK_LPAREN || type == TK_LBRACKET || type == TK_LBRACE) {
            if(depth >= 32) return true;
            open[depth++] = type;
        } else if(type == TK_RPAREN || type == TK_RBRACKET || type == TK_RBRACE) {
            if(depth == 0) return true;
            depth--;
        } else if(type == TK_LAMBDA || (type == TK_FOR && depth > 0 && open[depth - 1] == TK_LPAREN)) {
            return true;
        }
    }
    return false;
}

/* What the generator expression to run inline binds: the names among its
 * targets (the tokens between each `for` of its own and the `in` after it). */
typedef struct FusedTargets {
    py_Name names[16];
    int count;
} FusedTargets;

/*
 * May tokens [lo, hi) of a generator expression to run inline stay as they
 * are? Not when they bind names of this scope (`:=`), suspend, or use what
 * depends on the frame they run in (eval, exec, locals, vars, dir, super);
 * nor a lambda. A generator expression inside (or a comprehension with one
 * inside, a scope of its own) is a function: its first iterable is evaluated
 * here, but the rest of it (`nested`) must not read a target of the inline
 * one, a hidden local here that the function could not capture. `depth`
 * counts the functions around: each level inlined doubles the code of what it
 * holds, so two are enough.
 */
static bool fusable_region(Compiler* self, const FusedTargets* targets, int lo, int hi, bool nested, int depth) {
    for(int i = lo; i < hi; i++) {
        const Token* t = tk(i);
        switch(t->type) {
            case TK_LAMBDA:
            case TK_WALRUS:
            case TK_AWAIT:
            case TK_ASYNC:
            case TK_YIELD:
            case TK_YIELD_FROM:
            case TK_RPAREN:
            case TK_RBRACKET:
            case TK_RBRACE: return false;
            case TK_ID: {
                static const char* const frame_names[] = {"eval", "exec", "locals", "vars", "dir", "super"};
                const c11_sv name = Token__sv(t);
                for(size_t k = 0; k < sizeof(frame_names) / sizeof(frame_names[0]); k++) {
                    if(c11__sveq2(name, frame_names[k])) return false;
                }
                if(nested) {
                    const py_Name n = py_namev(name);
                    for(int k = 0; k < targets->count; k++) {
                        if(targets->names[k] == n) return false;
                    }
                }
                break;
            }
            case TK_LPAREN:
            case TK_LBRACKET:
            case TK_LBRACE: {
                const int close = closing_bracket(self, i, hi);
                if(close < 0) return false;
                const int loop = top_level_token(self, i + 1, close, TK_FOR, TK_FOR);
                const bool function = loop < close && (t->type == TK_LPAREN || makes_function(self, i + 1, close));
                if(!function) {
                    if(!fusable_region(self, targets, i + 1, close, nested, depth)) return false;
                } else {
                    if(depth >= 2) return false;
                    const int in = top_level_token(self, loop + 1, close, TK_IN, TK_IN);
                    if(in == close) return false;
                    const int iter_end = top_level_token(self, in + 1, close, TK_FOR, TK_IF);
                    if(!fusable_region(self, targets, i + 1, loop, true, depth + 1) ||
                       !fusable_region(self, targets, loop + 1, in, true, depth + 1) ||
                       !fusable_region(self, targets, in + 1, iter_end, nested, depth) ||
                       !fusable_region(self, targets, iter_end, close, true, depth + 1))
                        return false;
                }
                i = close;
                break;
            }
            default: break;
        }
    }
    return true;
}

/* May the generator expression in tokens [first, end) run inline in this
 * scope? (fusable_region) */
static bool fusable_tokens(Compiler* self, int first, int end) {
    FusedTargets targets = {.count = 0};
    for(int i = first; i < end;) {
        const int loop = top_level_token(self, i, end, TK_FOR, TK_FOR);
        if(loop == end) break;
        const int in = top_level_token(self, loop + 1, end, TK_IN, TK_IN);
        for(int k = loop + 1; k < in; k++) {
            if(tk(k)->type != TK_ID) continue;
            if(targets.count == 16) return false;
            targets.names[targets.count++] = py_namev(Token__sv(tk(k)));
        }
        i = in + 1;
    }
    return fusable_region(self, &targets, first, end, false, 0);
}

/* The arguments of `call` after its generator expression, as a fused call of
 * `kind` takes them (into fused->extras), or false. */
static bool fused_extras(FusedCallExpr* fused, const CallExpr* call, FusedKind kind) {
    for(int i = 1; i < call->args.length; i++) {
        if(c11__getitem(Expr*, &call->args, i)->vt->is_starred) return false;
    }
    const int positional = call->args.length - 1;
    if(positional > 1 || positional + call->kwargs.length > 2) return false;
    if(positional > 0 && kind != FUSED_SUM) return false;
    if(positional == 1) {
        if(call->kwargs.length) return false; /* sum(g, s, start=t): its own error */
        fused->extras[fused->extra_count++] = (struct FusedExtra){c11__getitem(Expr*, &call->args, 1), 0, -1};
        return true;
    }
    const char* allowed[2] = {NULL, NULL};
    switch(kind) {
        case FUSED_SUM: allowed[0] = "start"; break;
        case FUSED_MIN:
        case FUSED_MAX: allowed[0] = "key", allowed[1] = "default"; break;
        case FUSED_SORTED: allowed[0] = "key", allowed[1] = "reverse"; break;
        default: break;
    }
    c11__foreach(CallExprKwArg, &call->kwargs, kw) {
        if(kw->key == 0 || kw->val->vt->is_starred) return false; /* **kwargs */
        const bool known = (allowed[0] && kw->key == py_name(allowed[0])) ||
                           (allowed[1] && kw->key == py_name(allowed[1]));
        if(!known) return false; /* (exprCall refuses a repeated one) */
        /* sum() names its start 0 here, as when it is positional */
        const py_Name name = kind == FUSED_SUM ? 0 : kw->key;
        fused->extras[fused->extra_count++] = (struct FusedExtra){kw->val, name, -1};
    }
    return true;
}

/* `call` (at the top of the expression stack, its arguments all parsed) is a
 * call of a builtin consumer whose first argument is a generator expression:
 * parse the expression again, inline, and stand for the call with both
 * (FusedCallExpr). */
static Error* fuse_generator_call(Compiler* self, CallExpr* call) {
    Error* err;
    /* Where a comprehension may run inline (compile_comprehension). */
    if(ctx()->func == NULL || ctx()->is_compiling_class) return NULL;
    const GeneratorExpr* generator = (const GeneratorExpr*)c11__getitem(Expr*, &call->args, 0);
    FusedKind kind;
    char hidden[16];
    if(call->callable->vt->is_name) {
        const py_Name name = ((NameExpr*)call->callable)->name;
        int which = -1;
        for(int k = 0; k < (int)(sizeof(fused_consumers) / sizeof(fused_consumers[0])); k++) {
            if(py_name(fused_consumers[k].name) == name) which = k;
        }
        if(which < 0) return NULL;
        kind = fused_consumers[which].kind;
        snprintf(hidden, sizeof(hidden), "@=%s", fused_consumers[which].name);
    } else if(call->callable->vt->is_attrib && ((AttribExpr*)call->callable)->name == py_name("join")) {
        kind = FUSED_JOIN;
        snprintf(hidden, sizeof(hidden), "@=str.join");
    } else {
        return NULL;
    }
    const int first = generator->first, end = generator->end;
    if(!fusable_tokens(self, first, end)) return NULL;
    FusedCallExpr* fused = FusedCallExpr__new(self->arena, call, kind, py_name(hidden));
    if(!fused_extras(fused, call, kind)) return NULL;
    const int resume = self->i;
    self->i = first;
    check(EXPR(self));
    fused->element = Ctx__s_popx(ctx());
    do {
        GeneratorClause clause = {0};
        c11_vector__ctor(&clause.filters, sizeof(Expr*));
        consume(TK_FOR);
        check(EXPR_VARS(self));
        clause.target = Ctx__s_popx(ctx());
        consume(TK_IN);
        self->comprehension_iter++;
        err = parse_expression(self, PREC_TERNARY + 1, false);
        self->comprehension_iter--;
        if(err) return err;
        clause.iter = Ctx__s_popx(ctx());
        while(match(TK_IF)) {
            check(parse_expression(self, PREC_TERNARY + 1, false));
            Expr* filter = Ctx__s_popx(ctx());
            FrontendArena__push(Expr*, self->arena, &clause.filters, filter);
        }
        FrontendArena__push(GeneratorClause, self->arena, &fused->clauses, clause);
    } while(curr()->type == TK_FOR);
    if(self->i != end) return SyntaxError(self, "generator expression parsed differently inline");
    self->i = resume;
    Expr* top = Ctx__s_popx(ctx());
    assert(top == (Expr*)call);
    (void)top;
    Ctx__s_push(ctx(), (Expr*)fused);
    return NULL;
}

static Error* compile_comprehension(Compiler* self, int line, Opcode build, const CompAhead* ahead) {
    if(ahead->asynchronous) {
        if(!can_await(self))
            return SyntaxError(self, "asynchronous comprehension outside of an asynchronous function");
        return compile_scoped_comp(self, line, build, true);
    }
    if(ahead->closure || ctx()->func == NULL || ctx()->is_compiling_class)
        return compile_scoped_comp(self, line, build, false);
    return compile_inline_comp(self, line, build);
}

static Error* exprGroup(Compiler* self) {
    Error* err;
    int line = prev()->line;
    if(match(TK_RPAREN)) {
        // empty tuple
        Ctx__s_push(ctx(), (Expr*)TupleExpr__new(self->arena, line, 0));
        return NULL;
    }
    bool asynchronous;
    if(generator_ahead(self, &asynchronous)) {
        check(compile_generator_expr(self, line, asynchronous));
        consume(TK_RPAREN);
        return NULL;
    }
    check(EXPR_TUPLE(self));  // () is just for change precedence
    consume(TK_RPAREN);
    if(Ctx__s_top(ctx())->vt->is_tuple) return NULL;
    GroupedExpr* g = GroupedExpr__new(self->arena, line, Ctx__s_popx(ctx()));
    Ctx__s_push(ctx(), (Expr*)g);
    return NULL;
}

static Error* exprName(Compiler* self) {
    py_Name name = py_namev(Token__sv(prev()));
    NameScope scope = name_scope(self);
    // promote this name to global scope if needed
    if(c11_smallmap_n2d__contains(&ctx()->global_names, name)) {
        scope = NAME_GLOBAL;
    } else if(ctx()->nonlocal_names.length && c11_smallmap_n2d__contains(&ctx()->nonlocal_names, name)) {
        scope = NAME_CLOSURE;
    }
    NameExpr* e = NameExpr__new(self->arena, prev()->line, name, scope);
    Ctx__s_push(ctx(), (Expr*)e);
    return NULL;
}

static Error* exprAttrib(Compiler* self) {
    consume(TK_ID);
    py_Name name = py_namev(Token__sv(prev()));
    AttribExpr* e = AttribExpr__new(self->arena, prev()->line, Ctx__s_popx(ctx()), name);
    Ctx__s_push(ctx(), (Expr*)e);
    return NULL;
}

static Error* exprLiteral0(Compiler* self) {
    Literal0Expr* e = Literal0Expr__new(self->arena, prev()->line, prev()->type);
    Ctx__s_push(ctx(), (Expr*)e);
    return NULL;
}

static Error* exprList(Compiler* self) {
    Error* err;
    int line = prev()->line;
    int count = 0;
    CompAhead ahead = comprehension_ahead(self);
    if(ahead.found) {
        check(compile_comprehension(self, line, OP_BUILD_LIST, &ahead));
        consume(TK_RBRACKET);
        return NULL;
    }
    do {
        if(curr()->type == TK_RBRACKET) break;
        check(EXPR(self));
        if(is_double_starred(Ctx__s_top(ctx()))) return SyntaxError(self, "cannot use ** in a list");
        count += 1;
    } while(match(TK_COMMA));
    consume(TK_RBRACKET);
    SequenceExpr* e = ListExpr__new(self->arena, line, count);
    for(int i = count - 1; i >= 0; i--) {
        e->items[i] = Ctx__s_popx(ctx());
    }
    Ctx__s_push(ctx(), (Expr*)e);
    return NULL;
}

static Error* exprMap(Compiler* self) {
    Error* err;
    int line = prev()->line;
    bool parsing_dict = false;  // {...} may be dict or set
    int count = 0;
    CompAhead ahead = comprehension_ahead(self);
    if(ahead.found) {
        check(compile_comprehension(self, line, ahead.dict ? OP_BUILD_DICT : OP_BUILD_SET, &ahead));
        consume(TK_RBRACE);
        return NULL;
    }
    do {
        if(curr()->type == TK_RBRACE) break;
        check(EXPR(self));  // [key]
        if(is_double_starred(Ctx__s_top(ctx()))) {
            /* `**mapping`: a dict display, also when it is the only item */
            if(count > 0 && !parsing_dict) return SyntaxError(self, "cannot use ** in a set");
            parsing_dict = true;
            count += 1;
            continue;
        }
        if(curr()->type == TK_COLON) { parsing_dict = true; }
        if(parsing_dict) {
            if(Ctx__s_top(ctx())->vt->is_starred) return SyntaxError(self, "cannot use * in a dict");
            consume(TK_COLON);
            check(EXPR(self));  // [key, value] -> [item]
            DictItemExpr* item = DictItemExpr__new(self->arena, prev()->line);
            item->value = Ctx__s_popx(ctx());
            item->key = Ctx__s_popx(ctx());
            Ctx__s_push(ctx(), (Expr*)item);
        }
        count += 1;  // key-value pair count
    } while(match(TK_COMMA));
    consume(TK_RBRACE);

    SequenceExpr* se;
    if(count == 0 || parsing_dict) {
        se = DictExpr__new(self->arena, line, count);
    } else {
        se = SetExpr__new(self->arena, line, count);
    }
    for(int i = count - 1; i >= 0; i--) {
        se->items[i] = Ctx__s_popx(ctx());
    }
    Ctx__s_push(ctx(), (Expr*)se);
    return NULL;
}

static Error* read_literal(Compiler* self, py_Ref out);

static Error* exprCall(Compiler* self) {
    Error* err;
    Expr* callable = Ctx__s_popx(ctx());
    int line = prev()->line;

    CallExpr* e = CallExpr__new(self->arena, line, callable);
    Ctx__s_push(ctx(), (Expr*)e);  // push onto the stack in advance
    do {
        if(curr()->type == TK_RPAREN) break;
        bool asynchronous;
        if(generator_ahead(self, &asynchronous)) {
            if(e->args.length || e->kwargs.length)
                return SyntaxError(self, "generator expression must be parenthesized");
            check(compile_generator_expr(self, line, asynchronous));
            FrontendArena__push(Expr*, self->arena, &e->args, Ctx__s_popx(ctx()));
            if(curr()->type != TK_RPAREN)
                return SyntaxError(self, "generator expression must be parenthesized");
            break;
        }
        if(curr()->type == TK_ID && next()->type == TK_ASSIGN) {
            consume(TK_ID);
            py_Name key = py_namev(Token__sv(prev()));
            consume(TK_ASSIGN);
            c11__foreach(CallExprKwArg, &e->kwargs, other) {
                if(other->key == key) return SyntaxError(self, "keyword argument repeated: %s", py_name2str(key));
            }
            check(EXPR(self));
            CallExprKwArg kw = {key, Ctx__s_popx(ctx())};
            FrontendArena__push(CallExprKwArg, self->arena, &e->kwargs, kw);
        } else {
            check(EXPR(self));
            int star_level = 0;
            Expr* top = Ctx__s_top(ctx());
            if(top->vt->is_starred) star_level = ((StarredExpr*)top)->level;
            if(star_level == 2) {
                // **kwargs
                CallExprKwArg kw = {0, Ctx__s_popx(ctx())};
                FrontendArena__push(CallExprKwArg, self->arena, &e->kwargs, kw);
            } else {
                // positional argument
                if(e->kwargs.length > 0) {
                    return SyntaxError(self, "positional argument follows keyword argument");
                }
                FrontendArena__push(Expr*, self->arena, &e->args, Ctx__s_popx(ctx()));
            }
        }
    } while(match(TK_COMMA));
    consume(TK_RPAREN);
    /* f(<genexpr>) and f((<genexpr>), ...) */
    if(e->args.length) {
        const Expr* first = c11__getitem(Expr*, &e->args, 0);
        if(first->vt == &GeneratorExpr__vt && ((const GeneratorExpr*)first)->generator &&
           !((const GeneratorExpr*)first)->asynchronous)
            check(fuse_generator_call(self, e));
    }
    return NULL;
}

static Error* exprSlice0(Compiler* self) {
    Error* err;
    SliceExpr* slice = SliceExpr__new(self->arena, prev()->line);
    Ctx__s_push(ctx(), (Expr*)slice);  // push onto the stack in advance
    if(is_expression(self, false)) {   // :<stop>
        check(EXPR(self));
        slice->stop = Ctx__s_popx(ctx());
        // try optional step
        if(match(TK_COLON)) {  // :<stop>:<step>
            check(EXPR(self));
            slice->step = Ctx__s_popx(ctx());
        }
    } else if(match(TK_COLON)) {
        if(is_expression(self, false)) {  // ::<step>
            check(EXPR(self));
            slice->step = Ctx__s_popx(ctx());
        }  // else ::
    }  // else :
    return NULL;
}

static Error* exprSlice1(Compiler* self) {
    Error* err;
    SliceExpr* slice = SliceExpr__new(self->arena, prev()->line);
    slice->start = Ctx__s_popx(ctx());
    Ctx__s_push(ctx(), (Expr*)slice);  // push onto the stack in advance
    if(is_expression(self, false)) {   // <start>:<stop>
        check(EXPR(self));
        slice->stop = Ctx__s_popx(ctx());
        // try optional step
        if(match(TK_COLON)) {  // <start>:<stop>:<step>
            check(EXPR(self));
            slice->step = Ctx__s_popx(ctx());
        }
    } else if(match(TK_COLON)) {  // <start>::<step>
        check(EXPR(self));
        slice->step = Ctx__s_popx(ctx());
    }  // else <start>:
    return NULL;
}

static Error* exprSubscr(Compiler* self) {
    Error* err;
    int line = prev()->line;
    check(EXPR_TUPLE_ALLOW_SLICE(self, true));
    consume(TK_RBRACKET);  // [lhs, rhs]
    SubscrExpr* e = SubscrExpr__new(self->arena, line);
    e->rhs = Ctx__s_popx(ctx());  // [lhs]
    e->lhs = Ctx__s_popx(ctx());  // []
    Ctx__s_push(ctx(), (Expr*)e);
    return NULL;
}

////////////////
static Error* consume_type_hints(Compiler* self) {
    Error* err;
    check(EXPR(self));
    Ctx__s_pop(ctx());
    return NULL;
}

static Error* consume_type_hints_sv(Compiler* self, c11_sv* out) {
    Error* err;
    const char* start = curr()->start;
    check(EXPR(self));
    const char* end = prev()->start + prev()->length;
    *out = (c11_sv){start, end - start};
    Ctx__s_pop(ctx());
    return NULL;
}

static Error* compile_stmt(Compiler* self);

static Error* compile_block_body(Compiler* self) {
    Error* err;
    consume(TK_COLON);

    if(curr()->type != TK_EOL && curr()->type != TK_EOF) {
        while(true) {
            check(compile_stmt(self));
            bool possible = curr()->type != TK_EOL && curr()->type != TK_EOF;
            if(prev()->type != TK_SEMICOLON || !possible) break;
        }
        return NULL;
    }

    bool consumed = match_newlines();
    if(!consumed) return SyntaxError(self, "expected a new line after ':'");

    consume(TK_INDENT);
    while(curr()->type != TK_DEDENT) {
        match_newlines();
        check(compile_stmt(self));
        match_newlines();
    }
    consume(TK_DEDENT);
    return NULL;
}

static Error* compile_if_stmt(Compiler* self) {
    Error* err;
    check(EXPR(self));  // condition
    c11_vector otherwise = Ctx__patches();
    Ctx__emit_cond(ctx(), Ctx__s_popx(ctx()), false, &otherwise);
    err = compile_block_body(self);
    if(err) return err;
    if(match(TK_ELIF)) {
        int exit_patch = Ctx__emit_(ctx(), OP_JUMP_FORWARD, BC_NOARG, prev()->line);
        Ctx__patch_jumps(ctx(), &otherwise);
        check(compile_if_stmt(self));
        Ctx__patch_jump(ctx(), exit_patch);
    } else if(match(TK_ELSE)) {
        int exit_patch = Ctx__emit_(ctx(), OP_JUMP_FORWARD, BC_NOARG, prev()->line);
        Ctx__patch_jumps(ctx(), &otherwise);
        check(compile_block_body(self));
        Ctx__patch_jump(ctx(), exit_patch);
    } else {
        Ctx__patch_jumps(ctx(), &otherwise);
    }
    return NULL;
}

typedef struct MatchPattern {
    PkPatternKind kind;
    int line, index;
    Expr* value;
    c11_vector children; /* MatchPattern* */
    c11_vector keys;     /* Expr* */
} MatchPattern;

static bool pattern_literal(const Expr* expr, py_OutRef out);

static MatchPattern* pattern_new(Compiler* self, PkPatternKind kind) {
    MatchPattern* p = FrontendArena__alloc_or_abort(self->arena, sizeof(*p));
    *p = (MatchPattern){.kind = kind, .line = curr()->line, .index = -1};
    c11_vector__ctor(&p->children, sizeof(MatchPattern*));
    c11_vector__ctor(&p->keys, sizeof(Expr*));
    return p;
}

static Error* pattern_capture(Compiler* self, c11_vector* captures, NameExpr* name, int* index) {
    if(c11__streq(py_name2str(name->name), "_")) return SyntaxError(self, "cannot capture '_' here");
    for(int i = 0; i < captures->length; i++) {
        if(c11__getitem(NameExpr*, captures, i)->name != name->name) continue;
        if(self->pattern_reuse < 0 || i < self->pattern_reuse)
            return SyntaxError(self, "multiple captures of the same name in a pattern");
        *index = i; /* the same name in another alternative */
        return NULL;
    }
    *index = captures->length;
    FrontendArena__push(NameExpr*, self->arena, captures, name);
    return NULL;
}

static Error* parse_pattern(Compiler* self, c11_vector* captures, bool nested, int depth, MatchPattern** out);

/* What a value pattern may be besides a dotted name: a literal, signed or
 * complex (`-1`, `1 + 2j`). */
static bool pattern_value_literal(const Expr* e) {
    if(e->vt->is_literal || e->vt->emit_ == RawStringExpr__emit_ || e->vt->emit_ == ImagExpr__emit_) return true;
    if(e->vt->emit_ == Literal0Expr__emit_) return ((const Literal0Expr*)e)->token != TK_DOTDOTDOT;
    if(e->vt->is_binary) {
        const BinaryExpr* b = (const BinaryExpr*)e;
        return (b->op == TK_ADD || b->op == TK_SUB) && b->lhs->vt->is_literal &&
               b->rhs->vt->emit_ == ImagExpr__emit_;
    }
    return false;
}

/* One alternative: a literal or dotted name (compared by value), a name
 * (captures the subject), `_`, `Class(...)`, a sequence or a mapping. */
static Error* parse_closed_pattern(Compiler* self, c11_vector* captures, bool nested, int depth, MatchPattern** out) {
    Error* err;
    if(depth > 64) return SyntaxError(self, "pattern nesting is too deep");
    MatchPattern* p;
    if(curr()->type == TK_LBRACKET || curr()->type == TK_LPAREN) {
        bool paren = curr()->type == TK_LPAREN;
        TokenIndex close = paren ? TK_RPAREN : TK_RBRACKET;
        advance();
        p = pattern_new(self, TINYPY_PATTERN_SEQUENCE);
        bool comma = false;
        while(curr()->type != close) {
            bool star = match(TK_MUL);
            if(star && p->index >= 0) return SyntaxError(self, "multiple starred names in sequence pattern");
            if(star) p->index = p->children.length;
            MatchPattern* child;
            check(parse_pattern(self, captures, true, depth + 1, &child));
            if(star && child->kind != TINYPY_PATTERN_CAPTURE && child->kind != TINYPY_PATTERN_WILDCARD)
                return SyntaxError(self, "starred pattern must be a name or '_'");
            FrontendArena__push(MatchPattern*, self->arena, &p->children, child);
            if(!match(TK_COMMA)) break;
            comma = true;
        }
        consume(close);
        if(paren && !comma && p->children.length == 1) {
            if(p->index >= 0) return SyntaxError(self, "starred pattern must be in a sequence");
            p = c11__getitem(MatchPattern*, &p->children, 0);
        }
    } else if(match(TK_LBRACE)) {
        p = pattern_new(self, TINYPY_PATTERN_MAPPING);
        while(curr()->type != TK_RBRACE) {
            if(match(TK_POW)) {
                consume(TK_ID);
                check(exprName(self));
                check(pattern_capture(self, captures, (NameExpr*)Ctx__s_popx(ctx()), &p->index));
                match(TK_COMMA);
                if(curr()->type != TK_RBRACE) return SyntaxError(self, "mapping rest must be last");
                break;
            }
            check(parse_expression(self, PREC_TERNARY + 1, false));
            Expr* key = Ctx__s_popx(ctx());
            if(pattern_literal(key, NULL)) {
                py_Ref first = py_pushtmp();
                py_Ref second = py_pushtmp();
                pattern_literal(key, first);
                bool duplicate = false;
                for(int i = 0; i < p->keys.length && !duplicate; i++) {
                    Expr* previous = c11__getitem(Expr*, &p->keys, i);
                    if(pattern_literal(previous, second)) duplicate = py_equal(first, second) == 1;
                }
                py_shrink(2);
                if(duplicate) return SyntaxError(self, "duplicate key in mapping pattern");
            }
            consume(TK_COLON);
            MatchPattern* child;
            check(parse_pattern(self, captures, true, depth + 1, &child));
            FrontendArena__push(Expr*, self->arena, &p->keys, key);
            FrontendArena__push(MatchPattern*, self->arena, &p->children, child);
            if(!match(TK_COMMA)) break;
        }
        consume(TK_RBRACE);
    } else if(match_id_by_str(self, "_")) {
        p = pattern_new(self, TINYPY_PATTERN_WILDCARD);
    } else {
        const int start = self->i, exprs = Ctx__s_size(ctx());
        TokenIndex after = TK_EOF;
        bool dotted = false;
        if(curr()->type == TK_ID) {
            advance();
            check(exprName(self));
            while(match(TK_DOT)) {
                check(exprAttrib(self));
                dotted = true;
            }
            after = curr()->type;
        }
        if(after == TK_LPAREN) {
            /* Class(positional..., name=pattern...) */
            advance();
            p = pattern_new(self, TINYPY_PATTERN_CLASS);
            p->value = Ctx__s_popx(ctx());
            p->index = 0;
            while(curr()->type != TK_RPAREN) {
                MatchPattern* child;
                if(curr()->type == TK_ID && next()->type == TK_ASSIGN) {
                    advance();
                    check(exprName(self));
                    Expr* key = Ctx__s_popx(ctx());
                    for(int i = 0; i < p->keys.length; i++)
                        if(((NameExpr*)c11__getitem(Expr*, &p->keys, i))->name == ((NameExpr*)key)->name)
                            return SyntaxError(self, "attribute name repeated in class pattern");
                    advance();
                    check(parse_pattern(self, captures, true, depth + 1, &child));
                    FrontendArena__push(Expr*, self->arena, &p->keys, key);
                } else {
                    if(p->keys.length) return SyntaxError(self, "positional patterns follow keyword patterns");
                    check(parse_pattern(self, captures, true, depth + 1, &child));
                    p->index++;
                }
                FrontendArena__push(MatchPattern*, self->arena, &p->children, child);
                if(!match(TK_COMMA)) break;
            }
            consume(TK_RPAREN);
        } else if(after == TK_COLON || after == TK_COMMA || after == TK_RPAREN || after == TK_RBRACKET ||
                  after == TK_RBRACE || after == TK_OR || after == TK_AS || after == TK_IF) {
            Expr* value = Ctx__s_popx(ctx());
            p = pattern_new(self, dotted ? TINYPY_PATTERN_VALUE : TINYPY_PATTERN_CAPTURE);
            p->value = value;
            if(!dotted) check(pattern_capture(self, captures, (NameExpr*)value, &p->index));
        } else {
            /* A literal: a number, a string, bytes, None, True or False. */
            while(Ctx__s_size(ctx()) > exprs) Ctx__s_pop(ctx());
            self->i = start;
            check(parse_expression(self, PREC_BITWISE_OR + 1, false));
            Expr* value = Ctx__s_popx(ctx());
            if(!pattern_value_literal(value)) return SyntaxError(self, "invalid pattern");
            p = pattern_new(self, TINYPY_PATTERN_VALUE);
            p->value = value;
            /* None, True and False match by identity. */
            if(value->vt->emit_ == Literal0Expr__emit_) p->kind = TINYPY_PATTERN_SINGLETON;
        }
    }
    *out = p;
    return NULL;
}

/* alternative | alternative ... [as name] */
static Error* parse_pattern(Compiler* self, c11_vector* captures, bool nested, int depth, MatchPattern** out) {
    Error* err;
    MatchPattern* p;
    const int first = captures->length;
    check(parse_closed_pattern(self, captures, nested || curr()->type == TK_OR, depth, &p));
    if(curr()->type == TK_OR) {
        MatchPattern* alternatives = pattern_new(self, TINYPY_PATTERN_OR);
        FrontendArena__push(MatchPattern*, self->arena, &alternatives->children, p);
        const int reuse = self->pattern_reuse;
        self->pattern_reuse = first;
        while(match(TK_OR)) {
            check(parse_closed_pattern(self, captures, true, depth + 1, &p));
            FrontendArena__push(MatchPattern*, self->arena, &alternatives->children, p);
        }
        self->pattern_reuse = reuse;
        p = alternatives;
    }
    if(match(TK_AS)) {
        MatchPattern* alias = pattern_new(self, TINYPY_PATTERN_AS);
        consume(TK_ID);
        check(exprName(self));
        check(pattern_capture(self, captures, (NameExpr*)Ctx__s_popx(ctx()), &alias->index));
        FrontendArena__push(MatchPattern*, self->arena, &alias->children, p);
        p = alias;
    }
    if(p->children.length > 100 || captures->length > 100)
        return SyntaxError(self, "too many pattern elements");
    *out = p;
    return NULL;
}

/* Most patterns contain only literals and capture indices. Keep their recipe
 * in the code constants so interpreter and JIT do no per-match tuple building. */
static bool pattern_literal(const Expr* expr, py_OutRef out) {
    if(expr->vt->is_literal) {
        const LiteralExpr* lit = (const LiteralExpr*)expr;
        if(out == NULL) return true;
        switch(lit->value->index) {
            case TokenValue_I64:
                py_newint(out, lit->negated ? (py_i64)(0u - (uint64_t)lit->value->_i64) : lit->value->_i64);
                return true;
            case TokenValue_F64: py_newfloat(out, lit->negated ? -lit->value->_f64 : lit->value->_f64); return true;
            case TokenValue_BIGINT: bigint_literal(lit->value, lit->negated, out); return true;
            case TokenValue_STR: py_newstrv(out, c11_string__sv(lit->value->_str)); return true;
            default: return false;
        }
    }
    if(expr->vt->emit_ == Literal0Expr__emit_) {
        const TokenIndex token = ((const Literal0Expr*)expr)->token;
        if(token != TK_NONE && token != TK_TRUE && token != TK_FALSE) return false;
        if(out != NULL) {
            if(token == TK_NONE) py_newnone(out);
            else py_newbool(out, token == TK_TRUE);
        }
        return true;
    }
    return false;
}

static bool constant_pattern(const MatchPattern* p, py_OutRef out) {
    if(out == NULL) {
        if(p->kind == TINYPY_PATTERN_CLASS) return false; /* the class is looked up at run time */
        if((p->kind == TINYPY_PATTERN_VALUE || p->kind == TINYPY_PATTERN_SINGLETON) && !pattern_literal(p->value, NULL)) return false;
        for(int i = 0; i < p->children.length; i++) {
            if(p->kind == TINYPY_PATTERN_MAPPING && !pattern_literal(c11__getitem(Expr*, &p->keys, i), NULL)) return false;
            if(!constant_pattern(c11__getitem(MatchPattern*, &p->children, i), NULL)) return false;
        }
        return true;
    }
    int count = p->kind == TINYPY_PATTERN_WILDCARD ? 1 : 2;
    count += p->children.length * (p->kind == TINYPY_PATTERN_MAPPING ? 2 : 1);
    py_newtuple(out, count);
    py_Ref item = py_pushtmp();
    py_newint(item, p->kind);
    py_tuple_setitem(out, 0, item);
    if(p->kind == TINYPY_PATTERN_VALUE || p->kind == TINYPY_PATTERN_SINGLETON) {
        pattern_literal(p->value, item);
        py_tuple_setitem(out, 1, item);
    } else if(p->kind != TINYPY_PATTERN_WILDCARD) {
        py_newint(item, p->index);
        py_tuple_setitem(out, 1, item);
        int at = 2;
        for(int i = 0; i < p->children.length; i++) {
            if(p->kind == TINYPY_PATTERN_MAPPING) {
                pattern_literal(c11__getitem(Expr*, &p->keys, i), item);
                py_tuple_setitem(out, at++, item);
            }
            constant_pattern(c11__getitem(MatchPattern*, &p->children, i), item);
            py_tuple_setitem(out, at++, item);
        }
    }
    py_pop();
    return true;
}

static void emit_pattern(Ctx* context, const MatchPattern* p) {
    Ctx__emit_int(context, p->kind, p->line);
    int count = 1;
    if(p->kind == TINYPY_PATTERN_VALUE || p->kind == TINYPY_PATTERN_SINGLETON) {
        vtemit_(p->value, context);
        count++;
    } else if(p->kind == TINYPY_PATTERN_CLASS) {
        /* (kind, positional count, class, positional patterns..., then name, pattern...) */
        Ctx__emit_int(context, p->index, p->line);
        vtemit_(p->value, context);
        count += 2;
        for(int i = 0; i < p->children.length; i++) {
            if(i >= p->index) {
                NameExpr* key = (NameExpr*)c11__getitem(Expr*, &p->keys, i - p->index);
                Ctx__emit_(context, OP_LOAD_CONST, Ctx__add_const_string(context, py_name2sv(key->name)), p->line);
                count++;
            }
            emit_pattern(context, c11__getitem(MatchPattern*, &p->children, i));
            count++;
        }
    } else if(p->kind != TINYPY_PATTERN_WILDCARD) {
        Ctx__emit_int(context, p->index, p->line);
        count++;
        for(int i = 0; i < p->children.length; i++) {
            if(p->kind == TINYPY_PATTERN_MAPPING) {
                vtemit_(c11__getitem(Expr*, &p->keys, i), context);
                count++;
            }
            emit_pattern(context, c11__getitem(MatchPattern*, &p->children, i));
            count++;
        }
    }
    Ctx__emit_(context, OP_BUILD_TUPLE, count, p->line);
}

static Error* compile_match_case(Compiler* self, c11_vector* patches) {
    Error* err;
    bool is_case_default = false;
    py_Name irrefutable = 0; /* the bare name of the case that matches anything */

    check(EXPR(self));  // condition
    Ctx__s_emit_top(ctx());

    consume(TK_COLON);

    bool consumed = match_newlines();
    if(!consumed) return SyntaxError(self, "expected a new line after ':'");

    consume(TK_INDENT);
    while(curr()->type != TK_DEDENT) {
        match_newlines();

        if(match_id_by_str(self, "case")) {
            if(is_case_default) {
                if(irrefutable)
                    return SyntaxError(self, "name capture '%s' makes remaining patterns unreachable",
                                       py_name2str(irrefutable));
                return SyntaxError(self, "wildcard makes remaining patterns unreachable");
            }
            c11_vector captures;
            c11_vector__ctor(&captures, sizeof(NameExpr*));
            MatchPattern* pattern;
            check(parse_pattern(self, &captures, false, 0, &pattern));
            bool guard = match(TK_IF);
            /* `_` and a bare name match anything. */
            is_case_default = (pattern->kind == TINYPY_PATTERN_WILDCARD ||
                               pattern->kind == TINYPY_PATTERN_CAPTURE) && !guard;
            irrefutable = pattern->kind == TINYPY_PATTERN_CAPTURE ? ((NameExpr*)pattern->value)->name : 0;
            int failed = -1, guard_failed = -1;
            if(pattern->kind == TINYPY_PATTERN_CAPTURE) {
                Ctx__emit_(ctx(), OP_DUP_TOP, BC_NOARG, prev()->line);
                vtemit_store(pattern->value, ctx());
            } else if(pattern->kind == TINYPY_PATTERN_VALUE) {
                /* A value compared with ==, without a recipe. */
                Ctx__emit_(ctx(), OP_DUP_TOP, BC_NOARG, prev()->line);
                vtemit_(pattern->value, ctx());
                failed = Ctx__emit_(ctx(), OP_POP_JUMP_IF_NOT_MATCH, BC_NOARG, prev()->line);
            } else if(pattern->kind != TINYPY_PATTERN_WILDCARD) {
                Ctx__emit_(ctx(), OP_DUP_TOP, BC_NOARG, prev()->line);
                if(constant_pattern(pattern, NULL)) {
                    py_Ref recipe = py_pushtmp();
                    py_newtuple(recipe, 2);
                    py_Ref item = py_pushtmp();
                    py_newint(item, captures.length);
                    py_tuple_setitem(recipe, 0, item);
                    constant_pattern(pattern, item);
                    py_tuple_setitem(recipe, 1, item);
                    Ctx__emit_(ctx(), OP_LOAD_CONST, Ctx__add_const(ctx(), recipe), pattern->line);
                    py_shrink(2);
                } else {
                    Ctx__emit_int(ctx(), captures.length, pattern->line);
                    emit_pattern(ctx(), pattern);
                    Ctx__emit_(ctx(), OP_BUILD_TUPLE, 2, pattern->line);
                }
                Ctx__emit_(ctx(), OP_MATCH_PATTERN, 0, pattern->line);
                Ctx__emit_(ctx(), OP_DUP_TOP, 0, pattern->line);
                Ctx__emit_(ctx(), OP_LOAD_NONE, 0, pattern->line);
                Ctx__emit_(ctx(), OP_IS_OP, 0, pattern->line);
                failed = Ctx__emit_(ctx(), OP_POP_JUMP_IF_TRUE, 0, pattern->line);
                Ctx__emit_(ctx(), OP_UNPACK_SEQUENCE, captures.length, pattern->line);
                for(int i = 0; i < captures.length; i++)
                    vtemit_store((Expr*)c11__getitem(NameExpr*, &captures, i), ctx());
            }
            if(guard) {
                check(EXPR(self));
                Ctx__s_emit_top(ctx());
                guard_failed = Ctx__emit_(ctx(), OP_POP_JUMP_IF_FALSE, 0, prev()->line);
            }
            check(compile_block_body(self));
            int done = Ctx__emit_(ctx(), OP_JUMP_FORWARD, 0, prev()->line);
            FrontendArena__push(int, self->arena, patches, done);
            if(failed >= 0) {
                Ctx__patch_jump(ctx(), failed);
                if(pattern->kind != TINYPY_PATTERN_VALUE)
                    Ctx__emit_(ctx(), OP_POP_TOP, 0, pattern->line); /* unmatched None */
            }
            if(guard_failed >= 0) Ctx__patch_jump(ctx(), guard_failed);
        } else {
            return SyntaxError(self, "expected 'case', got '%s'", TokenSymbols[curr()->type]);
        }

        match_newlines();
    }
    consume(TK_DEDENT);

    for(int i = 0; i < patches->length; i++) {
        int patch = c11__getitem(int, patches, i);
        Ctx__patch_jump(ctx(), patch);
    }
    Ctx__emit_(ctx(), OP_POP_TOP, BC_NOARG, prev()->line);
    return NULL;
}

static Error* compile_while_loop(Compiler* self) {
    Error* err;
    int block = Ctx__enter_block(ctx(), CodeBlockType_WHILE_LOOP);
    int block_start = c11__at(CodeBlock, &ctx()->co->blocks, block)->start;
    check(EXPR(self));  // condition
    c11_vector done = Ctx__patches();
    Ctx__emit_cond(ctx(), Ctx__s_popx(ctx()), false, &done);
    check(compile_block_body(self));
    Ctx__emit_jump(ctx(), block_start, BC_KEEPLINE);
    Ctx__patch_jumps(ctx(), &done);
    Ctx__exit_block(ctx());
    // optional else clause
    if(match(TK_ELSE)) {
        check(compile_block_body(self));
        CodeBlock* p_block = c11__at(CodeBlock, &ctx()->co->blocks, block);
        p_block->end2 = Ctx__count(ctx());
    }
    return NULL;
}

static Error* compile_for_loop(Compiler* self) {
    Error* err;
    check(EXPR_VARS(self));  // [vars]
    consume(TK_IN);
    check(EXPR_TUPLE(self));  // [vars, iter]
    Ctx__s_emit_top(ctx());   // [vars]
    Ctx__emit_(ctx(), OP_GET_ITER, BC_NOARG, BC_KEEPLINE);
    int block = Ctx__enter_block(ctx(), CodeBlockType_FOR_LOOP);
    int block_start = Ctx__emit_(ctx(), OP_FOR_ITER, block, BC_KEEPLINE);
    Expr* vars = Ctx__s_popx(ctx());
    bool ok = vtemit_store(vars, ctx());

    if(!ok) {
        // this error occurs in `vars` instead of this line, but...nevermind
        return SyntaxError(self, "invalid syntax");
    }
    check(compile_block_body(self));
    Ctx__emit_jump(ctx(), block_start, BC_KEEPLINE);
    Ctx__exit_block(ctx());
    // optional else clause
    if(match(TK_ELSE)) {
        check(compile_block_body(self));
        CodeBlock* p_block = c11__at(CodeBlock, &ctx()->co->blocks, block);
        p_block->end2 = Ctx__count(ctx());
    }
    return NULL;
}

static Error* compile_async_for(Compiler* self) {
    Error* err;
    check(EXPR_VARS(self));
    consume(TK_IN);
    check(EXPR_TUPLE(self));
    Ctx__s_emit_top(ctx());
    Ctx__emit_(ctx(), OP_GET_AITER, 0, BC_KEEPLINE);
    int loop = Ctx__enter_block(ctx(), CodeBlockType_FOR_LOOP);
    int start = Ctx__count(ctx());
    Ctx__enter_block(ctx(), CodeBlockType_TRY);
    Ctx__emit_(ctx(), OP_BEGIN_TRY, 0, BC_KEEPLINE);
    Ctx__emit_(ctx(), OP_GET_ANEXT, 0, BC_KEEPLINE);
    Ctx__emit_await(ctx(), BC_KEEPLINE);
    Ctx__emit_(ctx(), OP_END_TRY, 0, BC_KEEPLINE);
    int body = Ctx__emit_(ctx(), OP_JUMP_FORWARD, 0, BC_KEEPLINE);
    Ctx__exit_block(ctx());
    Ctx__emit_(ctx(), OP_HANDLE_EXCEPTION, 0, BC_KEEPLINE);
    Ctx__emit_(ctx(), OP_END_ASYNC_FOR, loop, BC_KEEPLINE);
    Ctx__patch_jump(ctx(), body);
    Expr* vars = Ctx__s_popx(ctx());
    bool ok = vtemit_store(vars, ctx());

    if(!ok) return SyntaxError(self, "invalid async for target");
    check(compile_block_body(self));
    Ctx__emit_jump(ctx(), start, BC_KEEPLINE);
    Ctx__exit_block(ctx());
    if(match(TK_ELSE)) {
        check(compile_block_body(self));
        c11__at(CodeBlock, &ctx()->co->blocks, loop)->end2 = Ctx__count(ctx());
    }
    return NULL;
}

/*
 * `with` and `async with` share their shape. WITH_ENTER leaves the bound exit
 * method, the manager and the result of entering on the stack; the body is a
 * try region whose handler calls the exit method with the exception being
 * handled and re-raises unless it answered true; the normal path calls it
 * with None. `async with` awaits both calls. ASYNC_WITH_ENTER's argument
 * chooses the protocol: 0 `__aenter__`/`__aexit__`, 1 `__enter__`/`__exit__`.
 */
static void emit_with_exit(Ctx* context, bool asynchronous, int flags, int line) {
    Ctx__emit_(context, OP_ASYNC_WITH_EXIT, flags, line);
    if(asynchronous) Ctx__emit_await(context, line);
}

/* `with (a as x, b as y):` or `with (a, b):`: the parenthesis closes right before the colon. */
static bool with_is_parenthesized(Compiler* self) {
    if(curr()->type != TK_LPAREN) return false;
    int depth = 0;
    for(int i = self->i; i + 1 < self->tokens_length; i++) {
        const TokenIndex type = tk(i)->type;
        if(type == TK_LPAREN || type == TK_LBRACKET || type == TK_LBRACE) depth++;
        else if((type == TK_RPAREN || type == TK_RBRACKET || type == TK_RBRACE) && --depth == 0)
            return tk(i + 1)->type == TK_COLON;
    }
    return false;
}

static Error* compile_with(Compiler* self, bool parenthesized, bool asynchronous) {
    Error* err;
    check(EXPR(self));
    Ctx__s_emit_top(ctx());
    Ctx__emit_(ctx(), OP_ASYNC_WITH_ENTER, asynchronous ? 0 : 1, BC_KEEPLINE);
    if(asynchronous) Ctx__emit_await(ctx(), BC_KEEPLINE);
    Ctx__enter_block(ctx(), asynchronous ? CodeBlockType_ASYNC_WITH : CodeBlockType_WITH);
    // Include assignment to the 'as' target in the protected region.
    Ctx__emit_(ctx(), OP_BEGIN_TRY, 1, BC_KEEPLINE);
    if(match(TK_AS)) {
        check(EXPR(self));
        Expr* target = Ctx__s_popx(ctx());
        bool ok = vtemit_store(target, ctx());

        if(!ok) return SyntaxError(self, asynchronous ? "invalid async with target" : "invalid with target");
    } else {
        Ctx__emit_(ctx(), OP_POP_TOP, 0, BC_KEEPLINE);
    }
    if(match(TK_COMMA) && !(parenthesized && curr()->type == TK_RPAREN)) {
        check(compile_with(self, parenthesized, asynchronous));
    } else {
        if(parenthesized) consume(TK_RPAREN);
        check(compile_block_body(self));
    }
    Ctx__emit_(ctx(), OP_END_TRY, 0, BC_KEEPLINE);
    int normal = Ctx__emit_(ctx(), OP_JUMP_FORWARD, 0, BC_KEEPLINE);
    Ctx__exit_block(ctx());
    Ctx__emit_(ctx(), OP_HANDLE_EXCEPTION, 0, BC_KEEPLINE);
    emit_with_exit(ctx(), asynchronous, 1, BC_KEEPLINE);
    int propagate = Ctx__emit_(ctx(), OP_POP_JUMP_IF_FALSE, 0, BC_KEEPLINE);
    Ctx__emit_(ctx(), OP_END_TRY, 0, BC_KEEPLINE);
    int suppressed = Ctx__emit_(ctx(), OP_JUMP_FORWARD, 0, BC_KEEPLINE);
    Ctx__patch_jump(ctx(), propagate);
    Ctx__emit_(ctx(), OP_RE_RAISE, 0, BC_KEEPLINE);
    Ctx__patch_jump(ctx(), normal);
    emit_with_exit(ctx(), asynchronous, 0, BC_KEEPLINE);
    Ctx__emit_(ctx(), OP_POP_TOP, 0, BC_KEEPLINE);
    Ctx__patch_jump(ctx(), suppressed);
    return NULL;
}

/* A finally suite is emitted outside its own protected region. A pending
 * return lives on the operand stack and survives calls, GC and suspension;
 * the marker makes an overriding return/break/continue discard that value. */
static Error* emit_finally_suite(Compiler* self, int block, bool returning) {
    Error* err;
    int body = -1;
    c11__foreach(FinallyClause, &ctx()->finalizers, clause) {
        if(clause->block == block) { body = clause->body; break; }
    }
    assert(body >= 0);
    int saved_token = self->i;
    int saved_block = ctx()->curr_iblock;
    ctx()->curr_iblock = c11__getitem(CodeBlock, &ctx()->co->blocks, block).parent;
    if(returning) Ctx__enter_block(ctx(), CodeBlockType_FINALLY_RETURN);
    self->i = body;
    err = compile_block_body(self);
    if(!err && returning) Ctx__exit_block(ctx());
    ctx()->curr_iblock = saved_block;
    self->i = saved_token;
    return err;
}

static bool needs_return_cleanup(const Ctx* context) {
    for(int i = context->curr_iblock; i >= 0;) {
        const CodeBlock* block = c11__at(CodeBlock, &context->co->blocks, i);
        if(block->type == CodeBlockType_FINALLY_TRY ||
           block->type == CodeBlockType_FINALLY_RETURN ||
           block->type == CodeBlockType_ASYNC_WITH || block->type == CodeBlockType_WITH)
            return true;
        i = block->parent;
    }
    return false;
}

/* Run lexical cleanups from the exit site outwards. For loop exits, stop at
 * the first enclosing loop; a return unwinds through every region. */
static Error* emit_exit_cleanup(Compiler* self, int line, bool returning,
                                bool breaking, int* loop) {
    Error* err;
    if(loop) *loop = -1;
    for(int index = ctx()->curr_iblock; index >= 0;) {
        /* Replaying a suite can grow blocks/contexts, so retain no pointers. */
        CodeBlock block = c11__getitem(CodeBlock, &ctx()->co->blocks, index);
        switch(block.type) {
            case CodeBlockType_WHILE_LOOP:
            case CodeBlockType_FOR_LOOP:
                if(!returning) {
                    if(breaking && block.type == CodeBlockType_FOR_LOOP)
                        Ctx__emit_(ctx(), OP_POP_TOP, 0, line);
                    *loop = index;
                    return NULL;
                }
                if(block.type == CodeBlockType_FOR_LOOP) {
                    Ctx__emit_(ctx(), OP_ROT_TWO, 0, line);
                    Ctx__emit_(ctx(), OP_POP_TOP, 0, line);
                }
                break;
            case CodeBlockType_FINALLY_RETURN:
                if(returning) Ctx__emit_(ctx(), OP_ROT_TWO, 0, line);
                Ctx__emit_(ctx(), OP_POP_TOP, 0, line);
                break;
            case CodeBlockType_FINALLY_TRY:
                Ctx__emit_(ctx(), OP_END_TRY, 0, line);
                check(emit_finally_suite(self, index, returning));
                break;
            case CodeBlockType_TRY: case CodeBlockType_EXCEPT:
                Ctx__emit_(ctx(), OP_END_TRY, 0, line);
                break;
            case CodeBlockType_ASYNC_WITH:
            case CodeBlockType_WITH:
                Ctx__emit_(ctx(), OP_END_TRY, 0, line);
                emit_with_exit(ctx(), block.type == CodeBlockType_ASYNC_WITH, returning ? 2 : 0, line);
                Ctx__emit_(ctx(), OP_POP_TOP, 0, line);
                break;
            default: break;
        }
        index = block.parent;
    }
    return NULL;
}

static Error* compile_yield_from(Compiler* self, int kw_line) {
    Error* err;
    if(!in_function(self)) return SyntaxError(self, "'yield from' outside function");
    check(EXPR_TUPLE(self));
    Ctx__s_emit_top(ctx());
    if(ctx()->func->type == FuncType_COROUTINE)
        return SyntaxError(self, "'yield from' inside async function");
    Ctx__emit_(ctx(), OP_GET_ITER, 0, kw_line);
    Ctx__emit_(ctx(), OP_YIELD_FROM, 0, kw_line);
    return NULL;
}

Error* try_compile_assignment(Compiler* self, bool* is_assign) {
    Error* err;
    switch(curr()->type) {
        case TK_IADD:
        case TK_ISUB:
        case TK_IMUL:
        case TK_IDIV:
        case TK_IFLOORDIV:
        case TK_IMOD:
        case TK_ILSHIFT:
        case TK_IRSHIFT:
        case TK_IAND:
        case TK_IOR:
        case TK_IPOW:
        case TK_IMATMUL:
        case TK_IXOR: {
            if(Ctx__s_top(ctx())->vt->is_starred)
                return SyntaxError(self, "can't use inplace operator with starred expression");
            advance();
            // a[x] += 1;   a and x should be evaluated only once
            // a.x += 1;    a should be evaluated only once
            // -1 to remove =; inplace=true
            int line = prev()->line;
            TokenIndex op = prev()->type == TK_IMATMUL ? TK_DECORATOR : (TokenIndex)(prev()->type - 1);
            // [lhs]
            check(EXPR_TUPLE(self));  // [lhs, rhs]
            if(Ctx__s_top(ctx())->vt->is_starred)
                return SyntaxError(self, "can't use starred expression here");
            BinaryExpr* e = BinaryExpr__new(self->arena, line, op, true);
            e->rhs = Ctx__s_popx(ctx());  // [lhs]
            e->lhs = Ctx__s_popx(ctx());  // []
            vtemit_((Expr*)e, ctx());
            bool ok = vtemit_istore(e->lhs, ctx());

            if(!ok) return SyntaxError(self, "invalid syntax");
            *is_assign = true;
            return NULL;
        }
        case TK_ASSIGN: {
            consume(TK_ASSIGN);
            int n = 0;  // assignment count

            if(match(TK_YIELD_FROM)) {
                check(compile_yield_from(self, prev()->line));
                n = 1;
            } else {
                do {
                    check(EXPR_TUPLE(self));
                    n += 1;
                } while(match(TK_ASSIGN));

                // stack size is n+1
                Ctx__s_emit_top(ctx());
                for(int j = 1; j < n; j++)
                    Ctx__emit_(ctx(), OP_DUP_TOP, BC_NOARG, BC_KEEPLINE);
            }

            for(int j = 0; j < n; j++) {
                Expr* e = c11__getitem(Expr*, &ctx()->s_expr, Ctx__s_size(ctx()) - n + j);
                if(e->vt->is_starred)
                    return SyntaxError(self, "can't use starred expression here");
                bool ok = vtemit_store(e, ctx());
                if(!ok) return SyntaxError(self, "invalid syntax");
            }
            for(int j = 0; j < n; j++) Ctx__s_pop(ctx());
            *is_assign = true;
            return NULL;
        }
        default: *is_assign = false;
    }
    return NULL;
}

/* A function declaration registered in the enclosing code object. */
static FuncDecl_ new_f_decl(Compiler* self, c11_sv name, int* out_index) {
    FuncDecl_ decl = FuncDecl__rcnew(self->src, name);
    decl->code.start_line = self->i == 0 ? 1 : prev()->line;
    decl->nested = name_scope(self) == NAME_LOCAL;
    Ctx* top_ctx = ctx();
    c11_vector__push(FuncDecl_, &top_ctx->co->func_decls, decl);
    *out_index = top_ctx->co->func_decls.length - 1;
    return decl;
}

/* Enter the declaration's body context. */
static void push_f_ctx(Compiler* self, FuncDecl_ decl) {
    Ctx* top_ctx = ctx();
    bool genexpr_lexical = top_ctx->genexpr_lexical;
    /* An outlined module loop has level 1, so its functions are module-level functions. */
    int level = top_ctx->level + 1;
    top_ctx = FrontendArena__emplace(self->arena, &self->contexts);
    Ctx__ctor(top_ctx, self->arena, &decl->code, decl, level, self->n_self);
    top_ctx->genexpr_lexical = genexpr_lexical;
}

static FuncDecl_ push_f_context(Compiler* self, c11_sv name, int* out_index) {
    FuncDecl_ decl = new_f_decl(self, name, out_index);
    push_f_ctx(self, decl);
    return decl;
}

/*
 * Module-level loops run in a synthetic function so the register VM and the JIT
 * (which only handle function frames) execute them. The body is compiled
 * exactly like module code: every name is global (LOAD_GLOBAL / STORE_GLOBAL),
 * functions and classes defined inside are module-level ones, and `return` /
 * `yield` stay syntax errors. CodeObject.is_outline lets the runtime present
 * the frame as the module frame (tracebacks, locals(), eval/exec).
 */
static bool can_outline_loop(Compiler* self) {
    return self->contexts.length == 1 && !ctx()->is_compiling_class && mode() == EXEC_MODE &&
           !self->src->is_dynamic;
}

static Error* compile_outlined_loop(Compiler* self, bool is_for) {
    Error* err;
    int line = prev()->line;
    int decl_index;
    FuncDecl_ decl = push_f_context(self, (c11_sv){"<module>", 8}, &decl_index);
    decl->code.start_line = line;
    decl->code.is_outline = true;
    ctx()->is_outline = true;
    ctx()->level = 1;
    check(is_for ? compile_for_loop(self) : compile_while_loop(self));
    check(pop_context(self, false));
    Ctx__emit_(ctx(), OP_LOAD_FUNCTION, decl_index, line);
    Ctx__emit_(ctx(), OP_LOAD_NULL, BC_NOARG, line);
    Ctx__emit_(ctx(), OP_CALL, 0, line);
    Ctx__emit_(ctx(), OP_POP_TOP, BC_NOARG, line);
    return NULL;
}

static Error* read_literal(Compiler* self, py_Ref out) {
    Error* err;
    advance();
    const TokenValue* value = &prev()->value;
    bool negated = false;
    switch(prev()->type) {
        case TK_SUB:
            consume(TK_NUM);
            value = &prev()->value;
            negated = true;
        case TK_NUM: {
            if(value->index == TokenValue_I64) {
                py_newint(out, negated ? -value->_i64 : value->_i64);
            } else if(value->index == TokenValue_BIGINT) {
                bigint_literal(value, negated, out);
            } else if(value->index == TokenValue_F64) {
                py_newfloat(out, negated ? -value->_f64 : value->_f64);
            } else {
                c11__unreachable();
            }
            return NULL;
        }
        case TK_STR: py_newstr(out, value->_str->data); return NULL;
        case TK_TRUE: py_newbool(out, true); return NULL;
        case TK_FALSE: py_newbool(out, false); return NULL;
        case TK_NONE: py_newnone(out); return NULL;
        case TK_DOTDOTDOT: py_newellipsis(out); return NULL;
        case TK_LPAREN: {
            py_TValue cpnts[4];
            int count = 0;
            while(true) {
                if(count == 4)
                    return SyntaxError(self, "default argument tuple exceeds 4 elements");
                check(read_literal(self, &cpnts[count]));
                count += 1;
                if(curr()->type == TK_RPAREN) break;
                consume(TK_COMMA);
                if(curr()->type == TK_RPAREN) break;
            }
            consume(TK_RPAREN);
            py_Ref p = py_newtuple(out, count);
            for(int i = 0; i < count; i++) {
                p[i] = cpnts[i];
            }
            return NULL;
        }
        default: {
            return SyntaxError(self, "expected a literal, got '%s'", TokenSymbols[prev()->type]);
        }
    }
}

/* Is the default that starts at the current token a literal (kept in the
 * declaration, shared by every function object) or an expression? */
static bool literal_token(TokenIndex type) {
    return type == TK_NUM || type == TK_STR || type == TK_TRUE || type == TK_FALSE ||
           type == TK_NONE || type == TK_DOTDOTDOT;
}

static bool default_is_literal(Compiler* self, bool is_lambda) {
    int j = self->i;
    if(tk(j)->type == TK_LPAREN) {
        /* a tuple of up to four literals, as read_literal accepts */
        int count = 0;
        j++;
        while(true) {
            if(tk(j)->type == TK_SUB && tk(j + 1)->type == TK_NUM) j++;
            if(!literal_token(tk(j)->type) || ++count > 4) return false;
            j++;
            if(tk(j)->type == TK_RPAREN) break;
            if(tk(j)->type != TK_COMMA) return false;
            j++;
            if(tk(j)->type == TK_RPAREN) break;
        }
        j++;
    } else {
        if(tk(j)->type == TK_SUB) {
            if(tk(j + 1)->type != TK_NUM) return false;
            j++;
        }
        if(!literal_token(tk(j)->type)) return false;
        j++;
    }
    const TokenIndex after = tk(j)->type;
    return after == TK_COMMA || after == TK_RPAREN || (is_lambda && after == TK_COLON);
}

static Error* _compile_f_args(Compiler* self, FuncDecl* decl, bool is_lambda) {
    /* In order: the positional parameters (those with a default last), `/`
     * after any of them, `*name` or a bare `*`, the keyword-only parameters
     * (a default is optional there) and `**name`. */
    bool has_default = false; /* a positional parameter with a default */
    bool has_slash = false;
    bool has_star = false;
    bool bare_star = false; /* a bare `*` still waits for its first parameter */
    bool has_kwargs = false;
    Error* err;
    do {
        // allow trailing comma
        if(!is_lambda && curr()->type == TK_RPAREN) break;

        if(has_kwargs) return SyntaxError(self, "**kwargs should be the last argument");
        if(match(TK_DIV)) {
            if(has_slash) return SyntaxError(self, "/ may appear only once");
            if(has_star) return SyntaxError(self, "/ must be ahead of *");
            if(decl->args.length + decl->kwargs.length == 0)
                return SyntaxError(self, "at least one argument must precede /");
            has_slash = true;
            FuncDecl__seal_positional_only(decl);
            continue;
        }
        bool starred = false;
        if(match(TK_MUL)) {
            if(has_star) return SyntaxError(self, "* argument may appear only once");
            has_star = true;
            if(curr()->type != TK_ID) {
                bare_star = true;
                continue;
            }
            starred = true;
        } else if(match(TK_POW)) {
            if(bare_star) break; /* reported below */
            has_kwargs = true;
        }
        consume(TK_ID);
        py_Name name = py_namev(Token__sv(prev()));

        // check duplicate argument name
        if(FuncDecl__is_duplicated_arg(decl, name)) {
            return SyntaxError(self, "duplicate argument name");
        }

        // eat type hints
        if(!is_lambda && match(TK_COLON)) check(consume_type_hints(self));
        if(starred) {
            FuncDecl__add_starred_arg(decl, name);
        } else if(has_kwargs) {
            FuncDecl__add_starred_kwarg(decl, name);
        } else if(match(TK_ASSIGN)) {
            if(!has_star) has_default = true;
            bare_star = false;
            if(default_is_literal(self, is_lambda)) {
                py_TValue value;
                check(read_literal(self, &value));
                FuncDecl__add_kwarg(decl, name, &value, false, has_star, false);
            } else {
                /* Any expression, evaluated where the def runs: parsed in
                 * the enclosing context (the one active here) and left on
                 * its stack for emit_function_value. */
                check(EXPR(self));
                py_TValue none;
                py_newnone(&none);
                FuncDecl__add_kwarg(decl, name, &none, true, has_star, false);
            }
        } else if(has_star) {
            /* keyword-only, no default: every call names it */
            bare_star = false;
            py_TValue none;
            py_newnone(&none);
            FuncDecl__add_kwarg(decl, name, &none, false, true, true);
        } else {
            if(has_default)
                return SyntaxError(self, "parameter without a default follows parameter with a default");
            FuncDecl__add_arg(decl, name);
        }
    } while(match(TK_COMMA));
    if(bare_star) return SyntaxError(self, "named arguments must follow bare *");
    return NULL;
}

static Error* consume_pep695_py312(Compiler* self) {
    // https://peps.python.org/pep-0695/
    Error* err;
    if(match(TK_LBRACKET)) {
        do {
            if(match(TK_POW)) {
                // **P
                consume(TK_ID);
            } else {
                // T: int
                consume(TK_ID);
                if(match(TK_COLON)) check(consume_type_hints(self));
            }
        } while(match(TK_COMMA));
        consume(TK_RBRACKET);
    }
    return NULL;
}

static Error* compile_function(Compiler* self, int decorators, bool is_async) {
    Error* err;
    int def_line = prev()->line;
    consume(TK_ID);
    c11_sv decl_name_sv = Token__sv(prev());
    int decl_index;
    /* The parameters (and their default expressions) belong to the enclosing scope. */
    FuncDecl_ decl = new_f_decl(self, decl_name_sv, &decl_index);
    if(is_async) decl->type = FuncType_COROUTINE;
    consume_pep695_py312(self);
    consume(TK_LPAREN);
    if(!match(TK_RPAREN)) {
        check(_compile_f_args(self, decl, false));
        consume(TK_RPAREN);
    }
    if(match(TK_ARROW)) check(consume_type_hints(self));
    push_f_ctx(self, decl);
    check(compile_block_body(self));
    check(pop_context(self, true));

    const int ndefaults = FuncDecl__dynamic_defaults(decl);
    Expr** defaults = take_dynamic_defaults(self, ndefaults);
    emit_function_value(ctx(), decl_index, defaults, ndefaults, def_line);
    Ctx__s_emit_decorators(ctx(), decorators);

    py_Name decl_name = py_namev(decl_name_sv);
    if(ctx()->is_compiling_class) {
        if(decl_name == __new__ || decl_name == __init__) {
            if(decl->args.length == 0) {
                return SyntaxError(self,
                                   "%s() should have at least one positional argument",
                                   py_name2str(decl_name));
            }
        }

        Ctx__emit_class_attr(ctx(), decl_name, def_line);
    } else {
        NameExpr* e = NameExpr__new(self->arena, def_line, decl_name, binding_scope(self, decl_name));
        vtemit_store((Expr*)e, ctx());

    }
    return NULL;
}

static Error* compile_class(Compiler* self, int decorators) {
    Error* err;
    consume(TK_ID);
    py_Name name = py_namev(Token__sv(prev()));
    const int class_line = prev()->line;
    int base_count = 0;
    consume_pep695_py312(self);
    if(match(TK_LPAREN)) {
        if(is_expression(self, false)) {
            check(EXPR(self));
            base_count = 1;  // [base]
            while(match(TK_COMMA)) {
                if(curr()->type == TK_RPAREN) break; /* trailing comma */
                check(EXPR(self));
                base_count++;
            }
        }
        consume(TK_RPAREN);
    }
    if(base_count == 0) {
        Ctx__emit_(ctx(), OP_LOAD_NONE, BC_NOARG, prev()->line);
    } else if(base_count == 1) {
        Ctx__s_emit_top(ctx());  // []
    } else {
        /* Several bases: a tuple, in source order. */
        if(base_count > 16) return SyntaxError(self, "too many base classes");
        Expr* bases[16];
        for(int i = base_count - 1; i >= 0; i--) bases[i] = Ctx__s_popx(ctx());
        for(int i = 0; i < base_count; i++) vtemit_(bases[i], ctx());
        Ctx__emit_(ctx(), OP_BUILD_TUPLE, base_count, prev()->line);
    }
    Ctx__emit_(ctx(), OP_BEGIN_CLASS, Ctx__add_name(ctx(), name), BC_KEEPLINE);

    /* The body runs inline in the enclosing code, its bindings going to the
     * class (STORE_CLASS_ATTR). A class inside a class or inside a function
     * works the same; only where the finished class is bound differs. */
    const bool in_class = ctx()->is_compiling_class;
    const c11_smallmap_n2d outer_names = ctx()->class_names;
    c11_vector__ctor(&ctx()->class_names, sizeof(c11_smallmap_n2d_KV));
    ctx()->is_compiling_class = true;
    const int body = Ctx__count(ctx());
    check(compile_block_body(self));
    ctx()->is_compiling_class = in_class;
    /* A name the body binds anywhere is the class's in all of the body: a read
     * placed before the binding does not see the enclosing function's. */
    if(ctx()->class_names.length) {
        PyHirSourceOp* ops = ctx()->hir.ops.data;
        CodeObject* co = ctx()->co;
        for(int i = body; i < Ctx__count(ctx()); i++) {
            py_Name read;
            if(ops[i].opcode == OP_LOAD_FAST) read = c11__getitem(py_Name, &co->varnames, ops[i].immediate);
            else if(ops[i].opcode == OP_LOAD_NONLOCAL) read = c11__getitem(py_Name, &co->names, ops[i].immediate);
            else continue;
            if(!c11_smallmap_n2d__contains(&ctx()->class_names, read)) continue;
            ops[i].opcode = OP_LOAD_CLASS_GLOBAL;
            ops[i].immediate = (uint16_t)Ctx__add_name(ctx(), read);
            ctx()->hir.linear.active = false;
        }
    }
    ctx()->class_names = outer_names;

    if(decorators > 0) {
        /* A decorator is the first program to hold the class: its namespace
         * is complete from here (`@built`, py_TypeInfo::building). */
        Ctx__emit_(ctx(), OP_LOAD_GLOBAL, Ctx__add_name(ctx(), py_name("@built")), BC_KEEPLINE);
        Ctx__emit_(ctx(), OP_ROT_TWO, BC_NOARG, BC_KEEPLINE);
        Ctx__emit_(ctx(), OP_LOAD_NULL, BC_NOARG, BC_KEEPLINE);
        Ctx__emit_(ctx(), OP_ROT_TWO, BC_NOARG, BC_KEEPLINE);
        Ctx__emit_(ctx(), OP_CALL, 1, BC_KEEPLINE);
    }
    Ctx__s_emit_decorators(ctx(), decorators);
    const NameScope scope = binding_scope(self, name);
    if(!in_class && scope == NAME_GLOBAL) {
        Ctx__emit_(ctx(), OP_END_CLASS, Ctx__add_name(ctx(), name), BC_KEEPLINE);
        return NULL;
    }
    /* END_CLASS with the name `@`: finish the class, bind nothing. */
    Ctx__emit_(ctx(), OP_DUP_TOP, BC_NOARG, BC_KEEPLINE);
    Ctx__emit_(ctx(), OP_END_CLASS, Ctx__add_name(ctx(), py_name("@")), BC_KEEPLINE);
    if(in_class) Ctx__emit_class_attr(ctx(), name, class_line);
    else Ctx__emit_store_name(ctx(), scope, name, class_line);
    return NULL;
}

static Error* compile_decorated(Compiler* self) {
    Error* err;
    int count = 0;
    do {
        check(EXPR(self));
        count += 1;
        if(!match_newlines()) return SyntaxError(self, "expected a newline after '@'");
    } while(match(TK_DECORATOR));

    if(match(TK_CLASS)) {
        check(compile_class(self, count));
    } else {
        bool is_async = match(TK_ASYNC);
        consume(TK_DEF);
        check(compile_function(self, count, is_async));
    }
    return NULL;
}

// import a [as b]
// import a [as b], c [as d]
static Error* compile_normal_import(Compiler* self, FrontendBuffer* buf) {
    do {
        consume(TK_ID);
        c11_sv name = Token__sv(prev());
        FrontendBuffer__write_sv(buf, name);
        bool has_sub_cpnt = false;

        while(match(TK_DOT)) {
            has_sub_cpnt = true;
            consume(TK_ID);
            FrontendBuffer__write_char(buf, '.');
            FrontendBuffer__write_sv(buf, Token__sv(prev()));
        }

        c11_string* path = FrontendBuffer__submit(buf);
        FrontendBuffer__ctor(buf, self->arena);

        int path_index = Ctx__add_const_string(ctx(), c11_string__sv(path));

        Ctx__emit_(ctx(), OP_IMPORT_PATH, path_index, prev()->line);
        // [module <path>]

        if(!has_sub_cpnt) {
            if(match(TK_AS)) {
                // import a as x
                consume(TK_ID);
                name = Token__sv(prev());
            } else {
                // import a
            }
        } else {
            if(match(TK_AS)) {
                // import a.b as x
                consume(TK_ID);
                name = Token__sv(prev());
            } else {
                // import a.b
                Ctx__emit_(ctx(), OP_POP_TOP, BC_NOARG, BC_KEEPLINE);
                int index = Ctx__add_const_string(ctx(), name);
                Ctx__emit_(ctx(), OP_IMPORT_PATH, index, BC_KEEPLINE);
            }
        }
        Ctx__emit_store_name(ctx(), binding_scope(self, py_namev(name)), py_namev(name), BC_KEEPLINE);
    } while(match(TK_COMMA));
    consume_end_stmt();
    return NULL;
}

// from a import b [as c], d [as e]
// from a.b import c [as d]
// from . import a [as b]
// from .a import b [as c]
// from ..a import b [as c]
// from .a.b import c [as d]
// from xxx import *
static Error* compile_from_import(Compiler* self, FrontendBuffer* buf) {
    int dots = 0;

    while(true) {
        switch(curr()->type) {
            case TK_DOT: dots += 1; break;
            case TK_DOTDOT: dots += 2; break;
            case TK_DOTDOTDOT: dots += 3; break;
            default: goto __EAT_DOTS_END;
        }
        advance();
    }
__EAT_DOTS_END:
    for(int i = 0; i < dots; i++) {
        FrontendBuffer__write_char(buf, '.');
    }

    if(dots > 0) {
        // @id is optional if dots > 0
        if(match(TK_ID)) {
            FrontendBuffer__write_sv(buf, Token__sv(prev()));
            while(match(TK_DOT)) {
                consume(TK_ID);
                FrontendBuffer__write_char(buf, '.');
                FrontendBuffer__write_sv(buf, Token__sv(prev()));
            }
        }
    } else {
        // @id is required if dots == 0
        consume(TK_ID);
        FrontendBuffer__write_sv(buf, Token__sv(prev()));
        while(match(TK_DOT)) {
            consume(TK_ID);
            FrontendBuffer__write_char(buf, '.');
            FrontendBuffer__write_sv(buf, Token__sv(prev()));
        }
    }

    c11_string* path = FrontendBuffer__submit(buf);
    Ctx__emit_(ctx(),
               OP_IMPORT_PATH,
               Ctx__add_const_string(ctx(), c11_string__sv(path)),
               prev()->line);
    consume(TK_IMPORT);

    if(match(TK_MUL)) {
        if(name_scope(self) != NAME_GLOBAL)
            return SyntaxError(self, "from <module> import * can only be used in global scope");
        // pop the module and import __all__
        Ctx__emit_(ctx(), OP_POP_IMPORT_STAR, BC_NOARG, prev()->line);
        consume_end_stmt();
        return NULL;
    }

    bool has_bracket = match(TK_LPAREN);
    do {
        Ctx__emit_(ctx(), OP_DUP_TOP, BC_NOARG, BC_KEEPLINE);
        consume(TK_ID);
        c11_sv name = Token__sv(prev());
        Ctx__emit_(ctx(), OP_LOAD_ATTR, Ctx__add_name(ctx(), py_namev(name)), prev()->line);
        if(match(TK_AS)) {
            consume(TK_ID);
            name = Token__sv(prev());
        }
        Ctx__emit_store_name(ctx(), binding_scope(self, py_namev(name)), py_namev(name), prev()->line);
    } while(match(TK_COMMA));
    if(has_bracket) { consume(TK_RPAREN); }
    Ctx__emit_(ctx(), OP_POP_TOP, BC_NOARG, BC_KEEPLINE);
    consume_end_stmt();
    return NULL;
}

/* Locate clause boundaries without compiling their suites. The lexer already
 * folds physical newlines inside brackets; INDENT/DEDENT delimit nested suites.
 * This lets an early return emit a finally suite that appears later in source. */
static int suite_end(const Compiler* self, int token) {
    while(token < self->tokens_length && self->tokens[token].type != TK_EOL &&
          self->tokens[token].type != TK_EOF) token++;
    while(token < self->tokens_length && self->tokens[token].type == TK_EOL) token++;
    if(token < self->tokens_length && self->tokens[token].type == TK_INDENT) {
        int depth = 1;
        token++;
        while(token < self->tokens_length && depth) {
            TokenIndex type = self->tokens[token++].type;
            if(type == TK_INDENT) depth++;
            else if(type == TK_DEDENT) depth--;
            else if(type == TK_EOF) break;
        }
        while(token < self->tokens_length && self->tokens[token].type == TK_EOL) token++;
    }
    return token < self->tokens_length ? token : self->tokens_length - 1;
}

static Error* compile_try_except(Compiler* self) {
    Error* err;
    int after_body = suite_end(self, self->i);
    bool has_except = tk(after_body)->type == TK_EXCEPT;
    int clause = after_body;
    while(tk(clause)->type == TK_EXCEPT) clause = suite_end(self, clause);
    if(tk(clause)->type == TK_ELSE) {
        if(!has_except) return SyntaxError(self, "else requires an except clause");
        clause = suite_end(self, clause);
    }
    int finally_body = tk(clause)->type == TK_FINALLY ? clause + 1 : -1;
    if(!has_except && finally_body < 0)
        return SyntaxError(self, "expected except or finally after try");

    int cleanup = -1;
    if(finally_body >= 0) {
        cleanup = Ctx__enter_block(ctx(), CodeBlockType_FINALLY_TRY);
        FinallyClause finalizer = {cleanup, finally_body};
        FrontendArena__push(FinallyClause, self->arena, &ctx()->finalizers, finalizer);
        Ctx__emit_(ctx(), OP_BEGIN_TRY, 0, prev()->line);
    }

    if(has_except) {
        c11_vector handled = Ctx__patches();
        Ctx__enter_block(ctx(), CodeBlockType_TRY);
        Ctx__emit_(ctx(), OP_BEGIN_TRY, 0, prev()->line);
        check(compile_block_body(self));
        Ctx__emit_(ctx(), OP_END_TRY, 0, BC_KEEPLINE);
        int normal = Ctx__emit_(ctx(), OP_JUMP_FORWARD, 0, BC_KEEPLINE);
        Ctx__exit_block(ctx());
        /* Clause expressions run with the original exception saved, so their
         * own failures propagate outside this handler and still run finally. */
        Ctx__emit_(ctx(), OP_HANDLE_EXCEPTION, 0, BC_KEEPLINE);
        bool bare = false;
        if(tk(self->i + 1)->type == TK_MUL) {
            /*
             * except* handlers: what was raised (a lone exception counts as a
             * group of one) is split by each handler's types in turn,
             *     match, rest = _eg_split(rest, types)
             * the handler runs if something matched, and what no handler
             * took is raised again. `rest` and an unnamed match live in
             * hidden names of this try statement.
             */
            char hidden[24];
            snprintf(hidden, sizeof(hidden), ".eg%d", ++self->star_handlers);
            const py_Name rest_name = py_name(hidden);
            snprintf(hidden, sizeof(hidden), ".egm%d", self->star_handlers);
            const py_Name match_name = py_name(hidden);
            NameExpr* rest = NameExpr__new(self->arena, prev()->line, rest_name, name_scope(self));
            Ctx__emit_(ctx(), OP_PUSH_EXCEPTION, 0, BC_KEEPLINE);
            vtemit_store((Expr*)rest, ctx());
            Ctx__enter_block(ctx(), CodeBlockType_EXCEPT);
            do {
                consume(TK_EXCEPT);
                if(!match(TK_MUL))
                    return SyntaxError(self, "cannot have both 'except' and 'except*' on the same 'try'");
                int line = prev()->line;
                Ctx__emit_(ctx(), OP_LOAD_GLOBAL, Ctx__add_name(ctx(), py_name("_eg_split")), line);
                Ctx__emit_(ctx(), OP_LOAD_NULL, BC_NOARG, BC_KEEPLINE);
                vtemit_((Expr*)rest, ctx());
                check(EXPR(self));
                Ctx__s_emit_top(ctx());
                Ctx__emit_(ctx(), OP_CALL, 2, line);
                py_Name as_name = match_name;
                if(match(TK_AS)) {
                    consume(TK_ID);
                    as_name = py_namev(Token__sv(prev()));
                }
                NameExpr* matched = NameExpr__new(self->arena, line, as_name,
                                                  as_name == match_name ? name_scope(self) : binding_scope(self, as_name));
                Ctx__emit_(ctx(), OP_UNPACK_SEQUENCE, 2, line);
                vtemit_store((Expr*)matched, ctx());
                vtemit_store((Expr*)rest, ctx());
                vtemit_((Expr*)matched, ctx());
                Ctx__emit_(ctx(), OP_LOAD_NONE, BC_NOARG, BC_KEEPLINE);
                Ctx__emit_(ctx(), OP_IS_OP, 0, BC_KEEPLINE);
                int skip = Ctx__emit_(ctx(), OP_POP_JUMP_IF_TRUE, 0, BC_KEEPLINE);
                check(compile_block_body(self));
                Ctx__patch_jump(ctx(), skip);
                /* The name does not outlive its clause. */
                Ctx__emit_(ctx(), OP_LOAD_NONE, BC_NOARG, BC_KEEPLINE);
                vtemit_store((Expr*)matched, ctx());
                vtemit_del((Expr*)matched, ctx());
            } while(curr()->type == TK_EXCEPT);
            vtemit_((Expr*)rest, ctx());
            Ctx__emit_(ctx(), OP_LOAD_NONE, BC_NOARG, BC_KEEPLINE);
            Ctx__emit_(ctx(), OP_IS_OP, 0, BC_KEEPLINE);
            int all_handled = Ctx__emit_(ctx(), OP_POP_JUMP_IF_TRUE, 0, BC_KEEPLINE);
            vtemit_((Expr*)rest, ctx());
            Ctx__emit_(ctx(), OP_RAISE, BC_NOARG, BC_KEEPLINE);
            Ctx__patch_jump(ctx(), all_handled);
            vtemit_del((Expr*)rest, ctx());
            Ctx__exit_block(ctx());
            Ctx__emit_(ctx(), OP_END_TRY, 0, BC_KEEPLINE);
            int done = Ctx__emit_(ctx(), OP_JUMP_FORWARD, 0, BC_KEEPLINE);
            FrontendArena__push(int, self->arena, &handled, done);
        } else do {
            if(bare) return SyntaxError(self, "default except must be last");
            py_Name as_name = 0;
            consume(TK_EXCEPT);
            if(is_expression(self, false)) {
                check(EXPR(self));
                Ctx__s_emit_top(ctx());
                Ctx__emit_(ctx(), OP_EXCEPTION_MATCH, 0, prev()->line);
                if(match(TK_AS)) {
                    consume(TK_ID);
                    as_name = py_namev(Token__sv(prev()));
                }
            } else {
                bare = true;
                Ctx__emit_(ctx(), OP_LOAD_TRUE, 0, BC_KEEPLINE);
            }
            int next_handler = Ctx__emit_(ctx(), OP_POP_JUMP_IF_FALSE, 0, BC_KEEPLINE);
            if(as_name) {
                Ctx__emit_(ctx(), OP_PUSH_EXCEPTION, 0, BC_KEEPLINE);
                Ctx__emit_store_name(ctx(), binding_scope(self, as_name), as_name, BC_KEEPLINE);
            }
            Ctx__enter_block(ctx(), CodeBlockType_EXCEPT);
            check(compile_block_body(self));
            Ctx__exit_block(ctx());
            Ctx__emit_(ctx(), OP_END_TRY, 0, BC_KEEPLINE);
            if(as_name && !ctx()->is_compiling_class) {
                /* The name does not outlive its handler (`e = None; del e`). */
                NameExpr* bound = NameExpr__new(self->arena, prev()->line, as_name, binding_scope(self, as_name));
                Ctx__emit_(ctx(), OP_LOAD_NONE, BC_NOARG, BC_KEEPLINE);
                vtemit_store((Expr*)bound, ctx());
                vtemit_del((Expr*)bound, ctx());
            }
            int done = Ctx__emit_(ctx(), OP_JUMP_FORWARD, 0, BC_KEEPLINE);
            FrontendArena__push(int, self->arena, &handled, done);
            Ctx__patch_jump(ctx(), next_handler);
        } while(curr()->type == TK_EXCEPT);
        Ctx__emit_(ctx(), OP_RE_RAISE, 0, BC_KEEPLINE);
        Ctx__patch_jump(ctx(), normal);
        /* Only normal completion of the try enters else. It is outside the
         * except region, but inside the outer finally guard when present. */
        if(match(TK_ELSE)) check(compile_block_body(self));
        Ctx__patch_jumps(ctx(), &handled);
    } else {
        check(compile_block_body(self));
    }

    if(cleanup >= 0) {
        Ctx__emit_(ctx(), OP_END_TRY, 0, BC_KEEPLINE);
        int normal = Ctx__emit_(ctx(), OP_JUMP_FORWARD, 0, BC_KEEPLINE);
        Ctx__exit_block(ctx());
        Ctx__emit_(ctx(), OP_HANDLE_EXCEPTION, 0, BC_KEEPLINE);
        consume(TK_FINALLY);
        /* The exceptional copy retains the saved exception across nested
         * calls/handlers and yields. A normal end re-raises that exception. */
        Ctx__enter_block(ctx(), CodeBlockType_EXCEPT);
        check(compile_block_body(self));
        Ctx__exit_block(ctx());
        Ctx__emit_(ctx(), OP_RE_RAISE, 0, BC_KEEPLINE);
        Ctx__patch_jump(ctx(), normal);
        check(emit_finally_suite(self, cleanup, false));
    }
    return NULL;
}

static Error* compile_stmt(Compiler* self) {
    Error* err;
    if(match(TK_CLASS)) {
        check(compile_class(self, 0));
        return NULL;
    }
    advance();
    int kw_line = prev()->line;  // backup line number
    switch(prev()->type) {
        case TK_BREAK: {
            int curr_loop_block;
            check(emit_exit_cleanup(self, kw_line, false, true, &curr_loop_block));
            if(curr_loop_block < 0) return SyntaxError(self, "'break' outside loop");
            Ctx__emit_(ctx(), OP_LOOP_BREAK, curr_loop_block, kw_line);
            consume_end_stmt();
            break;
        }
        case TK_CONTINUE: {
            int curr_loop_block;
            check(emit_exit_cleanup(self, kw_line, false, false, &curr_loop_block));
            if(curr_loop_block < 0) return SyntaxError(self, "'continue' not properly in loop");
            Ctx__emit_(ctx(), OP_LOOP_CONTINUE, curr_loop_block, kw_line);
            consume_end_stmt();
            break;
        }
        case TK_YIELD:
            if(!in_function(self)) return SyntaxError(self, "'yield' outside function");
            if(match_end_stmt(self)) {
                Ctx__emit_(ctx(), OP_YIELD_VALUE, 1, kw_line);
            } else {
                check(EXPR_TUPLE(self));
                Ctx__s_emit_top(ctx());
                Ctx__emit_(ctx(), OP_YIELD_VALUE, 0, kw_line);
                consume_end_stmt();
            }
            Ctx__emit_(ctx(), OP_YIELD_RESUME, 0, kw_line);
            Ctx__emit_(ctx(), OP_POP_TOP, 0, kw_line);
            break;
        case TK_YIELD_FROM:
            check(compile_yield_from(self, kw_line));
            Ctx__emit_(ctx(), OP_POP_TOP, BC_NOARG, kw_line);
            consume_end_stmt();
            break;
        case TK_RETURN:
            if(!in_function(self) || ctx()->is_compiling_class)
                return SyntaxError(self, "'return' outside function");
            if(match_end_stmt(self)) {
                bool cleanup = needs_return_cleanup(ctx());
                if(cleanup) {
                    Ctx__emit_(ctx(), OP_LOAD_NONE, 0, kw_line);
                    Ctx__emit_(ctx(), OP_SAVE_RETURN, 0, kw_line);
                    check(emit_exit_cleanup(self, kw_line, true, false, NULL));
                }
                Ctx__emit_(ctx(), OP_RETURN_VALUE, cleanup ? 0 : 1, kw_line);
            } else {
                check(EXPR_TUPLE(self));
                Ctx__s_emit_top(ctx());
                consume_end_stmt();
                if(needs_return_cleanup(ctx())) {
                    Ctx__emit_(ctx(), OP_SAVE_RETURN, 0, kw_line);
                    check(emit_exit_cleanup(self, kw_line, true, false, NULL));
                }
                Ctx__emit_(ctx(), OP_RETURN_VALUE, BC_NOARG, kw_line);
            }
            break;
        /*************************************************/
        case TK_IF: check(compile_if_stmt(self)); break;
        case TK_MATCH: {
            c11_vector patches;
            c11_vector__ctor(&patches, sizeof(int));
            check(compile_match_case(self, &patches));
            break;
        }
        case TK_WHILE: {
            bool outline = can_outline_loop(self);
            check(outline ? compile_outlined_loop(self, false) : compile_while_loop(self));
            break;
        }
        case TK_FOR: {
            bool outline = can_outline_loop(self);
            check(outline ? compile_outlined_loop(self, true) : compile_for_loop(self));
            break;
        }
        case TK_IMPORT: {
            FrontendBuffer buf;
            FrontendBuffer__ctor(&buf, self->arena);
            err = compile_normal_import(self, &buf);
            if(err) return err;
            break;
        }
        case TK_FROM: {
            FrontendBuffer buf;
            FrontendBuffer__ctor(&buf, self->arena);
            err = compile_from_import(self, &buf);
            if(err) return err;
            break;
        }
        case TK_DEF: check(compile_function(self, 0, false)); break;
        case TK_ASYNC:
            if(match(TK_DEF)) {
                check(compile_function(self, 0, true));
            } else {
                if(!can_await(self))
                    return SyntaxError(self, "async for/with outside async function");
                if(match(TK_FOR)) { check(compile_async_for(self)); }
                else if(match(TK_WITH)) {
                    const bool parenthesized = with_is_parenthesized(self);
                    if(parenthesized) advance();
                    check(compile_with(self, parenthesized, true));
                }
                else return SyntaxError(self, "expected def, for or with after async");
            }
            break;
        case TK_DECORATOR: check(compile_decorated(self)); break;
        case TK_TRY: check(compile_try_except(self)); break;
        case TK_PASS: consume_end_stmt(); break;
        /*************************************************/
        case TK_ASSERT: {
            check(EXPR(self));  // condition
            Ctx__s_emit_top(ctx());
            int index = Ctx__emit_(ctx(), OP_POP_JUMP_IF_TRUE, BC_NOARG, kw_line);
            int has_msg = 0;
            if(match(TK_COMMA)) {
                check(EXPR(self));  // message
                Ctx__s_emit_top(ctx());
                has_msg = 1;
            }
            Ctx__emit_(ctx(), OP_RAISE_ASSERT, has_msg, kw_line);
            Ctx__patch_jump(ctx(), index);
            consume_end_stmt();
            break;
        }
        case TK_GLOBAL:
            do {
                consume(TK_ID);
                py_Name name = py_namev(Token__sv(prev()));
                FrontendArena__ensure_spare(self->arena, &ctx()->global_names);
                c11_smallmap_n2d__set(&ctx()->global_names, name, 0);
            } while(match(TK_COMMA));
            consume_end_stmt();
            break;
        case TK_NONLOCAL:
            if(!in_function(self) || ctx()->is_compiling_class)
                return SyntaxError(self, "nonlocal declaration not allowed at module level");
            do {
                consume(TK_ID);
                py_Name name = py_namev(Token__sv(prev()));
                if(c11_smallmap_n2d__contains(&ctx()->co->varnames_inv, name))
                    return SyntaxError(self, "name '%s' is assigned to before nonlocal declaration",
                                       py_name2str(name));
                if(c11_smallmap_n2d__contains(&ctx()->global_names, name))
                    return SyntaxError(self, "name '%s' is nonlocal and global", py_name2str(name));
                if(!ctx()->func->nested)
                    return SyntaxError(self, "no binding for nonlocal '%s' found", py_name2str(name));
                FrontendArena__ensure_spare(self->arena, &ctx()->nonlocal_names);
                c11_smallmap_n2d__set(&ctx()->nonlocal_names, name, 1);
            } while(match(TK_COMMA));
            consume_end_stmt();
            break;
        case TK_RAISE: {
            if(is_expression(self, false)) {
                /* `raise X from Y` raises `@raise_from(X, Y)`: the builtin
                 * returns the instance of X with Y as its cause. */
                int from = -1;
                int depth = 0;
                for(int j = self->i; tk(j)->type != TK_EOL && tk(j)->type != TK_EOF && tk(j)->type != TK_SEMICOLON; j++) {
                    const TokenIndex type = tk(j)->type;
                    if(type == TK_LPAREN || type == TK_LBRACKET || type == TK_LBRACE) depth++;
                    else if(type == TK_RPAREN || type == TK_RBRACKET || type == TK_RBRACE) depth--;
                    else if(type == TK_FROM && depth == 0) {
                        from = j;
                        break;
                    }
                }
                if(from >= 0) {
                    Ctx__emit_(ctx(), OP_LOAD_GLOBAL, Ctx__add_name(ctx(), py_name("@raise_from")), kw_line);
                    Ctx__emit_(ctx(), OP_LOAD_NULL, BC_NOARG, BC_KEEPLINE);
                }
                check(EXPR(self));
                Ctx__s_emit_top(ctx());
                if(from >= 0) {
                    consume(TK_FROM);
                    check(EXPR(self));
                    Ctx__s_emit_top(ctx());
                    Ctx__emit_(ctx(), OP_CALL, 2, kw_line);
                }
                Ctx__emit_(ctx(), OP_RAISE, BC_NOARG, kw_line);
            } else {
                Ctx__emit_(ctx(), OP_RAISE_CURRENT, BC_NOARG, kw_line);
            }
            consume_end_stmt();
        } break;
        case TK_DEL: {
            check(EXPR_TUPLE(self));
            Expr* e = Ctx__s_top(ctx());
            if(!vtemit_del(e, ctx())) return SyntaxError(self, "invalid syntax");
            Ctx__s_pop(ctx());
            consume_end_stmt();
        } break;
        case TK_WITH: {
            const bool parenthesized = with_is_parenthesized(self);
            if(parenthesized) advance();
            check(compile_with(self, parenthesized, false));
        } break;
        /*************************************************/
        // handle dangling expression or assignment
        default: {
            // do revert since we have pre-called advance() at the beginning
            --self->i;

            check(EXPR_TUPLE(self));

            bool is_typed_name = false;  // e.g. x: int
            // eat variable's type hint if it is a single name
            const ExprVt* top_vt = Ctx__s_top(ctx())->vt;
            if(top_vt->is_name || top_vt->is_attrib) {
                if(match(TK_COLON)) {
                    c11_sv type_hint;
                    check(consume_type_hints_sv(self, &type_hint));
                    is_typed_name = true;

                    if(ctx()->is_compiling_class && top_vt->is_name) {
                        NameExpr* ne = (NameExpr*)Ctx__s_top(ctx());
                        int index = Ctx__add_const_string(ctx(), type_hint);
                        Ctx__emit_(ctx(), OP_LOAD_CONST, index, BC_KEEPLINE);
                        Ctx__emit_(ctx(),
                                   OP_ADD_CLASS_ANNOTATION,
                                   Ctx__add_name(ctx(), ne->name),
                                   BC_KEEPLINE);
                    }
                }
            }
            bool is_assign = false;
            check(try_compile_assignment(self, &is_assign));
            if(!is_assign) {
                if(Ctx__s_size(ctx()) > 0 && Ctx__s_top(ctx())->vt->is_starred) {
                    return SyntaxError(self, "can't use starred expression here");
                }
                if(!is_typed_name) {
                    Ctx__s_emit_top(ctx());
                    if((mode() == SINGLE_MODE) && name_scope(self) == NAME_GLOBAL) {
                        Ctx__emit_(ctx(), OP_PRINT_EXPR, BC_NOARG, BC_KEEPLINE);
                    } else {
                        Ctx__emit_(ctx(), OP_POP_TOP, BC_NOARG, BC_KEEPLINE);
                    }
                } else {
                    Ctx__s_pop(ctx());
                }
            }
            consume_end_stmt();
            break;
        }
    }
    return NULL;
}

/////////////////////////////////////////////////////////////////

Error* Compiler__compile(Compiler* self, CodeObject* out) {
    // make sure it is the first time to compile
    assert(self->i == 0);
    // make sure the first token is @sof
    assert(tk(0)->type == TK_SOF);

    push_global_context(self, out);

    advance();         // skip @sof, so prev() is always valid
    match_newlines();  // skip possible leading '\n'

    Error* err;
    if(mode() == EVAL_MODE) {
        check(EXPR_TUPLE(self));
        Ctx__s_emit_top(ctx());
        consume(TK_EOF);
        Ctx__emit_(ctx(), OP_RETURN_VALUE, BC_NOARG, BC_KEEPLINE);
        check(pop_context(self, false));
        return NULL;
    }

    while(!match(TK_EOF)) {
        check(compile_stmt(self));
        match_newlines();
    }
    check(pop_context(self, false));
    /* A module that never reads its global `_` only discards what it stores
     * there (`for _ in range(n)` at module level). */
    if(mode() == EXEC_MODE && !self->src->is_dynamic && !underscore_read(out, py_name("_")))
        underscore_discard(out, py_name("_"));
    return NULL;
}

/* `match` is a keyword only where it starts a match statement: first in a
 * logical line that ends with `:` and is followed by an indented `case`.
 * Anywhere else it is an ordinary name. */
static void soften_match(Token* tokens, int length) {
    for(int i = 1; i < length; i++) {
        if(tokens[i].type != TK_MATCH) continue;
        const TokenIndex before = tokens[i - 1].type;
        bool statement = before == TK_SOF || before == TK_EOL || before == TK_INDENT || before == TK_DEDENT ||
                         before == TK_SEMICOLON;
        if(statement) {
            int j = i + 1;
            while(j < length && tokens[j].type != TK_EOL && tokens[j].type != TK_EOF) j++;
            statement = j > i + 2 && tokens[j - 1].type == TK_COLON;
            while(j < length && tokens[j].type == TK_EOL) j++;
            statement = statement && j + 1 < length && tokens[j].type == TK_INDENT &&
                        tokens[j + 1].type == TK_ID && tokens[j + 1].length == 4 &&
                        memcmp(tokens[j + 1].start, "case", 4) == 0;
        }
        if(!statement) tokens[i].type = TK_ID;
    }
}

Error* tinypy_compile(SourceData_ src, CodeObject* out) {
    FrontendArena arena = {0};
    Token* tokens;
    int tokens_length;
    Error* err = Lexer__process(src, &arena, &tokens, &tokens_length);
    if(err) {
        FrontendArena__destroy(&arena);
        return err;
    }

#if 0
    Token* data = (Token*)tokens.data;
    printf("%s\n", src->filename->data);
    for(int i = 0; i < tokens.length; i++) {
        Token* t = data + i;
        c11_string* tmp = c11_string__new2(t->start, t->length);
        if(t->value.index == TokenValue_STR) {
            const char* value_str = t->value._str->data;
            printf("[%d] %s: %s (value._str=%s)\n",
                   t->line,
                   TokenSymbols[t->type],
                   tmp->data,
                   value_str);
        } else {
            printf("[%d] %s: %s\n", t->line, TokenSymbols[t->type], tmp->data);
        }
        c11_string__delete(tmp);
    }
#endif

    soften_match(tokens, tokens_length);
    Compiler compiler;
    Compiler__ctor(&compiler, src, &arena, tokens, tokens_length);
    CodeObject__ctor(out, src, c11_string__sv(src->filename));
    /* Constants created while compiling (strings, tuples, match recipes) are
     * referenced from `out`'s vectors only: make them precise roots, so a
     * collection during compilation neither frees nor loses track of them. */
    py_CompileRoot root = {out, tinypy_current_vm->compile_roots};
    tinypy_current_vm->compile_roots = &root;
    err = Compiler__compile(&compiler, out);
    tinypy_current_vm->compile_roots = root.prev;
    /* The JIT embeds constant values (object addresses included) in native
     * code: constants never move. */
    if(!err) CodeObject__pin_constants(out);
    if(err) {
        for(int i=0; i<compiler.contexts.length; ++i) {
            Ctx* context = c11__at(Ctx, &compiler.contexts, i);
            PyHirParser__destroy(&context->hir);
            ConstStringMap_destroy(&context->co_consts_string_dedup_map);
        }
        // dispose the code object if error occurs
        CodeObject__dtor(out);
    }
    FrontendArena__destroy(&arena);
    return err;
}

// clang-format off
const static PrattRule rules[TK__COUNT__] = {
// http://journal.stuffwithstuff.com/2011/03/19/pratt-parsers-expression-parsing-made-easy/
    [TK_DOT] =         { NULL,          exprAttrib,         PREC_PRIMARY    },
    [TK_LPAREN] =      { exprGroup,     exprCall,           PREC_PRIMARY    },
    [TK_LBRACKET] =    { exprList,      exprSubscr,         PREC_PRIMARY    },
    [TK_MOD] =         { NULL,          exprBinaryOp,       PREC_FACTOR     },
    [TK_ADD] =         { exprUnaryOp,   exprBinaryOp,       PREC_TERM       },
    [TK_SUB] =         { exprUnaryOp,   exprBinaryOp,       PREC_TERM       },
    [TK_MUL] =         { exprUnaryOp,   exprBinaryOp,       PREC_FACTOR     },
    [TK_INVERT] =      { exprUnaryOp,   NULL,               PREC_UNARY      },
    [TK_DIV] =         { NULL,          exprBinaryOp,       PREC_FACTOR     },
    [TK_FLOORDIV] =    { NULL,          exprBinaryOp,       PREC_FACTOR     },
    [TK_POW] =         { exprUnaryOp,   exprBinaryOp,       PREC_EXPONENT   },
    [TK_GT] =          { NULL,          exprBinaryOp,       PREC_COMPARISION },
    [TK_LT] =          { NULL,          exprBinaryOp,       PREC_COMPARISION },
    [TK_EQ] =          { NULL,          exprBinaryOp,       PREC_COMPARISION },
    [TK_NE] =          { NULL,          exprBinaryOp,       PREC_COMPARISION },
    [TK_GE] =          { NULL,          exprBinaryOp,       PREC_COMPARISION },
    [TK_LE] =          { NULL,          exprBinaryOp,       PREC_COMPARISION },
    [TK_IN] =          { NULL,          exprBinaryOp,       PREC_COMPARISION },
    [TK_IS] =          { NULL,          exprBinaryOp,       PREC_COMPARISION },
    [TK_LSHIFT] =      { NULL,          exprBinaryOp,       PREC_BITWISE_SHIFT },
    [TK_RSHIFT] =      { NULL,          exprBinaryOp,       PREC_BITWISE_SHIFT },
    [TK_AND] =         { NULL,          exprBinaryOp,       PREC_BITWISE_AND   },
    [TK_OR] =          { NULL,          exprBinaryOp,       PREC_BITWISE_OR    },
    [TK_XOR] =         { NULL,          exprBinaryOp,       PREC_BITWISE_XOR   },
    [TK_DECORATOR] =   { NULL,          exprBinaryOp,       PREC_FACTOR        },
    [TK_IF] =          { NULL,          exprTernary,        PREC_TERNARY       },
    [TK_NOT_IN] =      { NULL,          exprBinaryOp,       PREC_COMPARISION   },
    [TK_IS_NOT] =      { NULL,          exprBinaryOp,       PREC_COMPARISION   },
    [TK_AND_KW ] =     { NULL,          exprAnd,            PREC_LOGICAL_AND   },
    [TK_OR_KW] =       { NULL,          exprOr,             PREC_LOGICAL_OR    },
    [TK_AWAIT] = { exprAwait, NULL, PREC_PRIMARY },
    [TK_YIELD] = { exprYield, NULL, PREC_LOWEST },
    [TK_YIELD_FROM] = { exprYieldFrom, NULL, PREC_LOWEST },
    [TK_NOT_KW] =      { exprNot,       NULL,               PREC_LOGICAL_NOT   },
    [TK_WALRUS] =      { NULL,          exprWalrus,         PREC_NAMED_EXPR    },
    [TK_TRUE] =        { exprLiteral0 },
    [TK_FALSE] =       { exprLiteral0 },
    [TK_NONE] =        { exprLiteral0 },
    [TK_DOTDOTDOT] =   { exprLiteral0 },
    [TK_LAMBDA] =      { exprLambda,  },
    [TK_ID] =          { exprName,    },
    [TK_NUM] =         { exprLiteral, },
    [TK_STR] =         { exprLiteral, },
    [TK_FSTR_BEGIN] =  { exprFString, },
    [TK_IMAG] =        { exprImag,    },
    [TK_BYTES] =       { exprBytes,   },
    [TK_LBRACE] =      { exprMap      },
    [TK_COLON] =       { exprSlice0,    exprSlice1,      PREC_PRIMARY }
};
// clang-format on

#undef vtcall
#undef vtemit_
#undef vtemit_del
#undef vtemit_store
#undef vtemit_inplace
#undef vtemit_istore
#undef EXPR_COMMON_HEADER
#undef is_compare_expr
#undef tk
#undef prev
#undef curr
#undef next
#undef advance
#undef mode
#undef ctx
#undef match_newlines
#undef consume
#undef consume_end_stmt
#undef check
#undef match
