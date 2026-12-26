#pragma once

#include "tinypy/objects/codeobject.h"
#include "tinypy/objects/namedict.h"
#include "tinypy/tinypy.h"

void FastLocals__to_dict(py_TValue* locals, const CodeObject* co) PY_RETURN;

typedef struct ValueStack {
    py_TValue* sp;
    py_TValue* end;
    /* TINYPY_VM_STACK_SIZE values (plus TINYPY_MAX_CO_VARNAMES past `end`, which
     * keep `sp` valid while an overflow is detected), in a mapping of their
     * own (ImmixOs__map: page aligned, and only the pages a program reaches
     * are ever committed). */
    py_TValue* begin;
} ValueStack;

#define TINYPY_VM_STACK_BYTES ((size_t)(TINYPY_VM_STACK_SIZE + TINYPY_MAX_CO_VARNAMES) * sizeof(py_TValue))

/*
 * One active `try` region of a frame. `handler` is the register-bytecode pc of
 * the handler entry (its RBC_HANDLE_EXCEPTION). `exc` stays nil while the try
 * body runs; RBC_HANDLE_EXCEPTION moves the caught exception into it, after
 * which the entry no longer catches (an exception raised from the handler goes
 * to the next outer entry).
 */
typedef struct FrameExcInfo {
    int32_t handler;
    py_TValue exc;
} FrameExcInfo;

typedef enum FrameStorageKind {
    FRAME_STORAGE_POOL = 0,   /* exec/eval frames */
    /* A generator's: the frame is part of the generator object
     * (Generator::own) and its registers (p0, locals) are that object's
     * slots for as long as it lives, never the value stack. Resuming it
     * copies nothing; what it calls is laid out on the value stack above
     * whoever resumed it (reg_run() takes the stack top for its limit), and
     * popping it leaves the stack pointer alone. */
    FRAME_STORAGE_DETACHED = 1,
    FRAME_STORAGE_NATIVE = 2, /* owned by an active C/JIT call, never a generator */
} FrameStorageKind;

typedef struct py_Frame {
    struct py_Frame* f_back;
    const CodeObject* co;
    py_StackRef p0;
    py_GlobalRef module;
    py_Ref globals;
    py_Ref locals;
    bool is_locals_special;
    int ip;
    uint8_t storage_kind;
    c11_vector /*T=FrameExcInfo*/ exc_stack;
} py_Frame;

typedef struct SourceLocation {
    SourceData_ src;
    int lineno;
} SourceLocation;

py_Frame* Frame__new(const CodeObject* co,
                     py_StackRef p0,
                     py_GlobalRef module,
                     py_Ref globals,
                     py_Ref locals,
                     bool is_locals_special);
void Frame__delete(py_Frame* self);

/*
 * A function frame owned by the C activation that runs the call to completion
 * (FRAME_STORAGE_NATIVE): no allocator round trip. VM__pop_frame() only drops
 * its exception vector. Never for generators, whose frames outlive the call.
 */
static inline void Frame__init_native(py_Frame* self, const CodeObject* co, py_StackRef p0,
                                      py_GlobalRef module, py_Ref globals, py_Ref locals) {
    self->f_back = NULL;
    self->co = co;
    self->p0 = p0;
    self->module = module;
    self->globals = globals;
    self->locals = locals;
    self->is_locals_special = false;
    self->ip = -1;
    self->storage_kind = (uint8_t)FRAME_STORAGE_NATIVE;
    self->exc_stack.data = NULL;
    self->exc_stack.length = 0;
    self->exc_stack.capacity = 0;
    self->exc_stack.elem_size = (int)sizeof(FrameExcInfo);
}

/* One past the registers of a FRAME_STORAGE_DETACHED frame (generator.h: its
 * p0 is slot TINYPY_GENERATOR_SAVED of the generator object). */
const py_TValue* Frame__detached_end(const py_Frame* self);

/* A generator's frame, inside the generator object (FRAME_STORAGE_DETACHED). */
static inline void Frame__init_detached(py_Frame* self, const CodeObject* co, py_StackRef p0,
                                        py_GlobalRef module, py_Ref globals, py_Ref locals) {
    Frame__init_native(self, co, p0, module, globals, locals);
    self->storage_kind = (uint8_t)FRAME_STORAGE_DETACHED;
}

int Frame__lineno(const py_Frame* self);
int Frame__iblock(const py_Frame* self);

int Frame__getglobal(py_Frame* self, py_Name name) PY_RAISE PY_RETURN;
bool Frame__setglobal(py_Frame* self, py_Name name, py_TValue* val) PY_RAISE;
int Frame__delglobal(py_Frame* self, py_Name name) PY_RAISE;

py_Ref Frame__getclosure(py_Frame* self, py_Name name);

/* `extra` of a tp_locals value (exec/eval on a function's locals) whose stack
 * slot has, two slots below, the dict of the names the code itself creates:
 * they are not variables of the function and do not outlive the call. */
#define TINYPY_LOCALS_OVERFLOW 1
py_StackRef Frame__getlocal_noproxy(py_Frame* self, py_Name name);

/* Handler pc for the in-flight exception `exc`, or -1 (entries already handling are dropped). */
int32_t Frame__find_handler(py_Frame* self, py_Ref exc);
void Frame__begin_try(py_Frame* self, int32_t handler);
FrameExcInfo* Frame__top_exc_info(py_Frame* self);
/* Innermost handled exception in this frame or its callers, ignoring active
 * try guards. Used by bare raise and implicit exception chaining. */
py_Ref Frame__handled_exception(const py_Frame* self);

void Frame__gc_mark(py_Frame* self, c11_vector* p_stack);
SourceLocation Frame__source_location(py_Frame* self);
