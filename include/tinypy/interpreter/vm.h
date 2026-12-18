#pragma once

#include "tinypy/common/memorypool.h"
#include "tinypy/common/name.h"
#include "tinypy/objects/codeobject.h"
#include "tinypy/objects/bintree.h"
#include "tinypy/objects/container.h"
#include "tinypy/tinypy.h"
#include "tinypy/interpreter/heap.h"
#include "tinypy/interpreter/frame.h"
#include "tinypy/interpreter/typeinfo.h"
#include "tinypy/interpreter/line_profiler.h"
#include <assert.h>
#include <time.h>

// TODO:
// 1. __eq__ and __ne__ fallbacks
// 2. un-cleared exception detection
// 3. super()
// 4. stack balance guanrantee
// 5. stack effect of each opcode
// 6. py_TypeInfo

typedef struct TraceInfo {
    SourceLocation prev_loc;
    py_TraceFunc func;
} TraceInfo;

typedef struct WatchdogInfo {
    clock_t max_reset_time;
} WatchdogInfo;

typedef struct TypePointer {
    py_TypeInfo* ti;
    py_Dtor dtor;
    /* Every store into its instances' references goes through the write
     * barrier (heap.h). Otherwise old instances are rescanned by every minor
     * collection. Python classes inherit it from their base. */
    bool gc_barriered;
    /* Evacuation may move its instances (heap.c). Python classes inherit it. */
    bool gc_movable;
} TypePointer;

struct RegJitHooks;

typedef struct py_ModuleInfo {
    c11_string* package;
    c11_string* path;
    py_GlobalRef self;  // weakref to the original module object
} py_ModuleInfo;

/*
 * Extra GC roots owned by an active native activation (the JIT's save area for
 * scalar-replaced objects). Pushed and popped strictly LIFO around the native
 * call; `frame` is the frame that activation runs, `owner` is backend data.
 */
typedef struct py_JitRoots {
    py_TValue* values;
    int count;
    struct py_JitRoots* prev;
    py_Frame* frame;
    void* owner;
} py_JitRoots;

typedef struct VM {
    py_Frame* top_frame;

    BinTree modules;
    c11_vector /*TypePointer*/ types;
    // Bumped on every write to a type's `__dict__`. `py_TypeInfo` caches the
    // resolution of `__new__`/`__init__` and re-resolves when this moves.
    uint64_t type_version;

    py_GlobalRef builtins;  // builtins module
    py_GlobalRef main;      // __main__ module

    py_Callbacks callbacks;

    py_TValue last_retval;
    py_TValue unhandled_exc;

    int recursion_depth;
    int max_recursion_depth;

    py_TValue reg[14];  // users' registers
    void* ctx;          // user-defined context

    CachedNames cached_names;

    py_StackRef curr_class;
    py_StackRef curr_function;
    
    TraceInfo trace_info;
    WatchdogInfo watchdog_info;
    LineProfiler line_profiler;
    py_TValue vectorcall_buffer[PK_MAX_CO_VARNAMES];

    /* Optional synchronous RegVM/JIT callbacks; neither pointer is owned by VM. */
    const struct RegJitHooks* regjit_hooks;
    void* regjit_userdata;
    py_JitRoots* jit_roots;

    FixedMemoryPool pool_frame;
    ManagedHeap heap;
    ValueStack stack;  // put `stack` at the end for better cache locality

    /*
     * Which builtin container methods (list/tuple/dict __getitem__, ...) are
     * still the canonical C implementations, valid while type_version equals
     * reg_builtin_version. Lets the register VM index exact builtins inline.
     * Kept after the value stack so the stack's offset (and the alignment of
     * every frame's registers) does not depend on these fields.
     */
    uint64_t reg_builtin_version;
    uint32_t reg_builtin_flags;
    /* Versioned range loops (hir_version.h) may enter their fast copy: exact
     * list and tuple subscripts are the builtin ones and no Python code runs
     * at GC safepoints. Recomputed (RegVM__refresh_versioned) only when the
     * list, tuple or object namespaces or the GC debug callback change, so
     * the loop guard reads one byte. */
    bool reg_versioned, reg_versioned_ready;
    /* Classes whose instances fast copies may keep virtual (hir_class.h,
     * regclass.c); NULL until a lowering registers one. */
    struct PyHirClassTable* hir_classes;

    /* Auto-memoization (interpreter/memo.h): every table this VM created, and
     * the builtins a memoized function may call, as they were at startup. */
    struct MemoTable* memo_tables;
    py_TValue memo_builtins[24];
    int memo_builtin_count;
} VM;

/*
 * Inline value-stack and return-value accessors for the interpreter and the
 * built-in modules (the exported functions remain, e.g. (py_push)(...)). Each
 * is a TLS load plus a pointer update instead of a cross-unit call.
 */
#ifndef PK_NO_INLINE_STACK_OPS
static inline py_Ref pk__peek(int i) { return pk_current_vm->stack.sp + i; }
static inline void pk__push(py_Ref src) {
    VM* vm = pk_current_vm;
    *vm->stack.sp++ = *src;
}
static inline py_Ref pk__pushtmp(void) { return pk_current_vm->stack.sp++; }
static inline void pk__pushnil(void) { py_newnil(pk_current_vm->stack.sp++); }
static inline void pk__pushnone(void) { py_newnone(pk_current_vm->stack.sp++); }
static inline void pk__pop(void) { pk_current_vm->stack.sp--; }
static inline void pk__shrink(int n) { pk_current_vm->stack.sp -= n; }
static inline py_Ref pk__retval(void) { return &pk_current_vm->last_retval; }
#define py_peek(i) pk__peek(i)
#define py_push(src) pk__push(src)
#define py_pushtmp() pk__pushtmp()
#define py_pushnil() pk__pushnil()
#define py_pushnone() pk__pushnone()
#define py_pop() pk__pop()
#define py_shrink(n) pk__shrink(n)
#define py_retval() pk__retval()
#endif

void VM__ctor(VM* self);
void VM__dtor(VM* self);
int VM__index(VM* self);

/*
 * Frame push/pop run on every Python call: inline, with tracing hooks and the
 * release of anything but an empty C-stack frame kept out of line.
 */
static inline void VM__push_frame(VM* self, py_Frame* frame) {
    frame->f_back = self->top_frame;
    self->top_frame = frame;
    self->recursion_depth++;
    if(self->trace_info.func) self->trace_info.func(frame, TRACE_EVENT_PUSH);
}

static inline void VM__pop_frame(VM* self) {
    assert(self->top_frame);
    py_Frame* frame = self->top_frame;
    if(self->trace_info.func) self->trace_info.func(frame, TRACE_EVENT_POP);
    // reset stack pointer
    self->stack.sp = frame->p0;
    self->top_frame = frame->f_back;
    /* A C-stack frame owns nothing unless a try region allocated its vector. */
    if(frame->storage_kind != FRAME_STORAGE_NATIVE || frame->exc_stack.data != NULL)
        Frame__delete(frame);
    self->recursion_depth--;
}

bool pk__parse_int_slice(py_Ref slice,
                         int length,
                         int* restrict start,
                         int* restrict stop,
                         int* restrict step);
bool pk__normalize_index(int* index, int length);

bool pk__object_new(int argc, py_Ref argv);

bool pk_wrapper__self(int argc, py_Ref argv);

const char* pk_op2str(py_Name op);

typedef enum FrameResult {
    RES_ERROR = 0,
    RES_RETURN = 1,
    RES_YIELD = 3,
} FrameResult;

/* Run the top frame (a function, module, class-body or exec/eval frame) in the register VM. */
FrameResult VM__run_top_frame(VM* self);

/* Call [callable, self-or-nil, args..., kwargs...] on the value stack to completion. */
FrameResult VM__vectorcall(VM* self, uint16_t argc, uint16_t kwargc);

const char* pk_opname(Opcode op);

int pk_arrayview(py_Ref self, py_TValue** p);
bool pk_wrapper__arrayequal(py_Type type, int argc, py_Ref argv);
bool pk_arraycontains(py_Ref self, py_Ref val);

bool pk_loadmethod(py_StackRef self, py_Name name);
bool pk_callmagic(py_Name name, int argc, py_Ref argv);

bool pk_exec(CodeObject* co, py_Ref module);
bool pk_execdyn(CodeObject* co, py_Ref module, py_Ref globals, py_Ref locals);

/// Assumes [a, b] are on the stack, performs a binary op.
/// The result is stored in `self->last_retval`.
/// The stack remains unchanged.
bool pk_stack_binaryop(VM* self, py_Name op, py_Name rop);

bool pk_format_object(VM* self, py_Ref val, c11_sv spec);

// type registration
void pk_object__register();
void pk_number__register();
py_Type pk_str__register();
py_Type pk_str_iterator__register();
py_Type pk_bytes__register();
py_Type pk_bytes_iterator__register();
py_Type pk_dict__register();
py_Type pk_dict_items__register();
py_Type pk_list__register();
py_Type pk_tuple__register();
py_Type pk_list_iterator__register();
py_Type pk_tuple_iterator__register();
py_Type pk_slice__register();
py_Type pk_function__register();
py_Type pk_nativefunc__register();
py_Type pk_boundmethod__register();
py_Type pk_range__register();
py_Type pk_range_iterator__register();
py_Type pk_module__register();
py_Type pk_BaseException__register();
py_Type pk_Exception__register();
py_Type pk_StopIteration__register();
py_Type pk_super__register();
py_Type pk_property__register();
py_Type pk_staticmethod__register();
py_Type pk_classmethod__register();
py_Type pk_generator__register();
py_Type pk_namedict__register();
py_Type pk_code__register();

py_GlobalRef pk_builtins__register();

/* mappingproxy */
void pk_mappingproxy__namedict(py_Ref out, py_Ref object);