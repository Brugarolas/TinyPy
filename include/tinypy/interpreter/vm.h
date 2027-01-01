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
    /* Mirrored here so allocation need not dereference the type's metadata. */
    bool has_del;
    /* A pure Python class (py_TypeInfo::is_python): its instances are
     * shape-backed, which compiled code relies on (py_TypeInfo::unshaped_instance). */
    bool python_layout;
    /* An instance created without slots owns no memory outside the heap
     * until its own code says so (ManagedHeap__register_finalizer): it is not
     * registered for finalization when it is created. An empty dict, a list
     * whose items are inside the object. Not inherited. */
    bool lazy_dtor;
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

/* A code object under compilation: its constants and nested declarations
 * are precise roots until tinypy_compile returns (vm.c: ManagedHeap__mark). */
typedef struct py_CompileRoot {
    struct CodeObject* co;
    struct py_CompileRoot* prev;
} py_CompileRoot;

typedef struct VM {
    py_Frame* top_frame;
    py_CompileRoot* compile_roots;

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
    /* How many exc_stack entries hold an exception: the handlers running in
     * any frame (suspended generators included). While it is 0 nothing is
     * being handled, and Frame__handled_exception() answers without walking
     * the frames (every raise asks it, for the exception's __context__). */
    int handled_exceptions;

    int recursion_depth;
    int max_recursion_depth;
    /* Generator, coroutine and async generator frames running now, each
     * resumed by the one before or by what that one calls. They are not
     * counted as calls (a chain of generators each waiting for the next may
     * be far deeper than the recursion limit allows calls to be), but a
     * generator that resumes a new one of itself without end must stop
     * somewhere: TINYPY_MAX_GENERATOR_DEPTH. */
    int generator_depth;
    /* The native stack of the thread running this VM: Python calls nest on
     * it, so a recursion ends (RecursionError) when it would go below
     * `c_stack_limit`, whatever the recursion limit says. `c_stack_span` is
     * the distance from that limit to the stack's top; 0, UINTPTR_MAX: not
     * known, nothing is checked. */
    uintptr_t c_stack_limit;
    uintptr_t c_stack_span;

    py_TValue reg[14];  // users' registers
    void* ctx;          // user-defined context

    CachedNames cached_names;

    /* The class whose body is running (a register of that frame), and the
     * classes whose bodies it interrupted: a class inside a class, or one
     * defined by code a class body calls. */
    py_StackRef curr_class;
    py_StackRef outer_classes[15];
    int outer_class_count;
    py_StackRef curr_function;
    
    TraceInfo trace_info;
    WatchdogInfo watchdog_info;
    LineProfiler line_profiler;
    py_TValue vectorcall_buffer[TINYPY_MAX_CO_VARNAMES];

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
    /* NEG and POS take an exact int or float in line: int's and float's
     * __neg__ and __pos__ are the C ones (a program may replace them, and the
     * replacement is called). Recomputed with reg_versioned, when the int or
     * float namespace changes; false until the builtins are complete. */
    bool reg_numeric_unary;
    /* Classes whose instances fast copies may keep virtual (hir_class.h,
     * regclass.c); NULL until a lowering registers one. */
    struct PyHirClassTable* hir_classes;

    /* Auto-memoization (interpreter/memo.h): every table this VM created, and
     * the builtins a memoized function may call, as they were at startup. */
    struct MemoTable* memo_tables;
    py_TValue memo_builtins[24];
    int memo_builtin_count;
    /* Bit i: memo_builtins[i] walks an iterable (sum, all, any): a hit saves a loop. */
    uint32_t memo_builtin_loops;
    /* The "<bind>" source every native function bound by a signature shares
     * (py_newfunction); made with the first, released with the VM. Cold
     * fields go here, after the stack: the hot ones above keep their places. */
    void* bind_source;
    /* Counts suspensions of generators inside try regions (Generator::stamp). */
    uint64_t suspend_clock;
} VM;

/*
 * Inline value-stack and return-value accessors for the interpreter and the
 * built-in modules (the exported functions remain, e.g. (py_push)(...)). Each
 * is a TLS load plus a pointer update instead of a cross-unit call.
 */
#ifndef TINYPY_NO_INLINE_STACK_OPS
static inline py_Ref tinypy__peek(int i) { return tinypy_current_vm->stack.sp + i; }
static inline void tinypy__push(py_Ref src) {
    VM* vm = tinypy_current_vm;
    *vm->stack.sp++ = *src;
}
/* The slot is empty until the caller fills it: the collector traces every
 * slot below the stack pointer, and a caller may run Python code (which may
 * collect) before it stores there; what an earlier call left in the slot may
 * be gone by then. */
static inline py_Ref tinypy__pushtmp(void) {
    py_Ref slot = tinypy_current_vm->stack.sp++;
    py_newnil(slot);
    return slot;
}
static inline void tinypy__pushnil(void) { py_newnil(tinypy_current_vm->stack.sp++); }
static inline void tinypy__pushnone(void) { py_newnone(tinypy_current_vm->stack.sp++); }
static inline void tinypy__pop(void) { tinypy_current_vm->stack.sp--; }
static inline void tinypy__shrink(int n) { tinypy_current_vm->stack.sp -= n; }
static inline py_Ref tinypy__retval(void) { return &tinypy_current_vm->last_retval; }
#define py_peek(i) tinypy__peek(i)
#define py_push(src) tinypy__push(src)
#define py_pushtmp() tinypy__pushtmp()
#define py_pushnil() tinypy__pushnil()
#define py_pushnone() tinypy__pushnone()
#define py_pop() tinypy__pop()
#define py_shrink(n) tinypy__shrink(n)
#define py_retval() tinypy__retval()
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

/* Drops the frame's innermost try entry (its exception, when a handler was running). */
static inline void VM__pop_exc_info(VM* self, py_Frame* frame) {
    assert(frame->exc_stack.length > 0);
    const int top = --frame->exc_stack.length;
    self->handled_exceptions -= !py_isnil(&((const FrameExcInfo*)frame->exc_stack.data)[top].exc);
}

static inline void VM__pop_frame(VM* self) {
    assert(self->top_frame);
    py_Frame* frame = self->top_frame;
    if(self->trace_info.func) self->trace_info.func(frame, TRACE_EVENT_POP);
    self->top_frame = frame->f_back;
    if(frame->storage_kind == FRAME_STORAGE_NATIVE) {
        // reset stack pointer
        self->stack.sp = frame->p0;
        /* A C-stack frame owns nothing unless a try region allocated its vector. */
        if(frame->exc_stack.data != NULL) Frame__delete(frame);
    } else {
        /* A generator's registers are not on the stack: whoever resumed it
         * knows where the stack was (generator_resume, reg_gen_leave). */
        if(frame->storage_kind != FRAME_STORAGE_DETACHED) self->stack.sp = frame->p0;
        Frame__delete(frame);
    }
    self->recursion_depth--;
}

bool tinypy__parse_int_slice(py_Ref slice,
                         int length,
                         int* restrict start,
                         int* restrict stop,
                         int* restrict step);
/* An int index (int64: a caller must not narrow it first) into [0, length). */
bool tinypy__normalize_index(py_i64* index, int length);
bool tinypy__normalize_index_of(py_i64* index, int length, const char* what);

bool tinypy__object_new(int argc, py_Ref argv);
bool tinypy__object_str(int argc, py_Ref argv);

bool tinypy_wrapper__self(int argc, py_Ref argv);

const char* tinypy_op2str(py_Name op);
/* `-x`, `+x` or `~x` (op: __neg__, __pos__ or __invert__) by the operand type's method, or
 * CPython's TypeError when it has none. Result in py_retval(). */
bool tinypy_unary_op(py_Name op, py_Ref value);

typedef enum FrameResult {
    RES_ERROR = 0,
    RES_RETURN = 1,
    RES_YIELD = 3,
} FrameResult;

/* Run the top frame (a function, module, class-body or exec/eval frame) in the register VM. */
FrameResult VM__run_top_frame(VM* self);

/* Call [callable, self-or-nil, args..., kwargs...] on the value stack to completion. */
FrameResult VM__vectorcall(VM* self, uint16_t argc, uint16_t kwargc);

const char* tinypy_opname(Opcode op);

int tinypy_arrayview(py_Ref self, py_TValue** p);
bool tinypy_wrapper__arrayequal(py_Type type, int argc, py_Ref argv);
bool tinypy_wrapper__arraycompare(py_Type type, int op, int argc, py_Ref argv);
bool tinypy_arraycontains(py_Ref self, py_Ref val);

bool tinypy_loadmethod(py_StackRef self, py_Name name);
bool tinypy_callmagic(py_Name name, int argc, py_Ref argv);

/* The bounds of the calling thread's native stack, into `self`. */
void VM__c_stack_bounds(VM* self);
/* Out of line: `sp` is outside the bounds `self` has. True when the native
 * stack is nearly used up (after reading the bounds again, if another thread
 * runs the VM now). */
bool VM__c_stack_exhausted(VM* self, uintptr_t sp);
/* May native code nest another Python call? One comparison when it may. */
static inline bool VM__c_stack_low(VM* self) {
    char here;
    const uintptr_t sp = (uintptr_t)&here;
    if(sp - self->c_stack_limit <= self->c_stack_span) return false;
    return VM__c_stack_exhausted(self, sp);
}

bool tinypy_exec(CodeObject* co, py_Ref module);
bool tinypy_execdyn(CodeObject* co, py_Ref module, py_Ref globals, py_Ref locals);

/// Assumes [a, b] are on the stack, performs a binary op.
/// The result is stored in `self->last_retval`.
/// The stack remains unchanged.
bool tinypy_stack_binaryop(VM* self, py_Name op, py_Name rop);

bool tinypy_format_object(VM* self, py_Ref val, c11_sv spec);
/* format(val, spec): the result goes to py_retval(). */
bool tinypy_format_spec(py_Ref val, c11_sv spec);

// type registration
void tinypy_object__register();
void tinypy_number__register();
py_Type tinypy_str__register();
void tinypy_str__register_late(void);
py_Type tinypy_str_iterator__register();
py_Type tinypy_bytes__register();
py_Type tinypy_bytes_iterator__register();
py_Type tinypy_dict__register();
py_Type tinypy_dict_items__register();
py_Type tinypy_set__register();
py_Type tinypy_frozenset__register();
py_Type tinypy_bytearray__register();
void tinypy_ExceptionGroup__register(py_Ref builtins);
py_Type tinypy_list__register();
py_Type tinypy_tuple__register();
py_Type tinypy_list_iterator__register();
py_Type tinypy_tuple_iterator__register();
py_Type tinypy_slice__register();
py_Type tinypy_function__register();
py_Type tinypy_nativefunc__register();
py_Type tinypy_boundmethod__register();
py_Type tinypy_range__register();
py_Type tinypy_range_iterator__register();
/* The iterator of a range beyond int64 (no fixed type id: registered last). */
void tinypy_longrange_iterator__register();
py_Type tinypy_module__register();
py_Type tinypy_BaseException__register();
py_Type tinypy_Exception__register();
py_Type tinypy_StopIteration__register();
py_Type tinypy_traceback__register();
py_Type tinypy_traceback_frame__register();
py_Type tinypy_traceback_code__register();
py_Type tinypy_super__register();
py_Type tinypy_property__register();
py_Type tinypy_staticmethod__register();
py_Type tinypy_classmethod__register();
py_Type tinypy_generator__register();
py_Type tinypy_namedict__register();
py_Type tinypy_code__register();

py_GlobalRef tinypy_builtins__register();

/* mappingproxy */
void tinypy_mappingproxy__namedict(py_Ref out, py_Ref object);
