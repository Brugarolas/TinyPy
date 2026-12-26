#pragma once

#include "tinypy/interpreter/frame.h"
#include "tinypy/tinypy.h"
#include "tinypy/objects/object.h"
#include "tinypy/interpreter/types.h"

/*
 * Generators, coroutines and async generators: a register-VM frame that
 * lives in the object. The frame itself is `own`, and its registers (from the
 * callable slot to the end of the register window: `count` values) are the
 * object's slots from TINYPY_GENERATOR_SAVED on, running or suspended: a
 * suspension copies nothing and allocates nothing (FRAME_STORAGE_DETACHED,
 * frame.h). Slot 1 roots the value being sent in. The objects never move.
 */
#define TINYPY_GENERATOR_SAVED 2
#define TINYPY_GENERATOR_RUN_WORDS 28
typedef struct Generator{
    py_Frame* frame; /* its frame, until that ends (running or suspended) */
    int state; /* 0 created, 1 suspended, 2 closed, 3 running */
    bool awaited;  /* a native await/asend currently drives it */
    bool yielded;  /* last suspension was a YIELD (not an AWAIT inside the body) */
    bool run_ready; /* `run` holds what never changes (regvm.c, reg_gen_prepare) */
    int32_t resume_pc; /* register-bytecode pc to resume at */
    int32_t count;     /* values of the saved window (its slots hold as many) */
    /* The interpreter's state while it runs this frame inside the activation
     * that resumed it (regvm.c, RegGenExec): written at each entry. */
    void* run[TINYPY_GENERATOR_RUN_WORDS];
    py_Frame own; /* what `frame` points to */
} Generator;

/* The generator for a call of `fn`: [p0, bound) holds the callable, the
 * receiver's place and the values bound so far, with the parameters from
 * `argv`; the rest of the `frame_slots` registers start empty. */
void tinypy_newgenerator(py_Ref out, Function* fn, py_TValue* p0, py_TValue* argv, py_TValue* bound,
                         int frame_slots);

void Generator__dtor(Generator* ud);
py_Type tinypy_coroutine__register(void);
py_Type tinypy_coroutine_wrapper__register(void);
py_Type tinypy_async_generator__register(void);
py_Type tinypy_async_generator_asend__register(void);
bool tinypy_getawaitable(py_Ref value);
int tinypy_resume_iterator(py_Ref iterator, py_Ref sent, bool throwing);

/* The Generator of a generator, coroutine or async generator object: after
 * its slots, without the cases PyObject__userdata() has to tell apart. */
static inline Generator* Generator__of(PyObject* object) {
    return (Generator*)(object->flex + (size_t)object->slots * sizeof(py_TValue));
}

/*
 * Awaiting a coroutine, or the next value of an async generator, without the
 * driver object (coroutine_wrapper, async_generator_asend) that only exists
 * to be resumed by the AWAIT that follows: the interpreter keeps, in the
 * register the driver would be in, the source object itself under the
 * driver's type (the value's type is the driver's, the object's header says
 * what it is), with the driver's state in `extra` (0 created, 1 started). No
 * other instruction reads that register. An exception thrown into the await
 * turns it into the real driver first (tinypy_direct_materialize), so that
 * path stays the one it was.
 */
static inline bool tinypy_is_direct(const py_TValue* v) {
    return (v->type == tp_coroutine_wrapper || v->type == tp_async_generator_asend) && v->is_ptr &&
           ((const PyObject*)v->_obj)->type != v->type;
}
static inline void tinypy_direct_new(py_TValue* out, const py_TValue* source) {
    out->type = source->type == tp_coroutine ? tp_coroutine_wrapper : tp_async_generator_asend;
    out->is_ptr = true;
    out->extra = 0;
    out->_obj = source->_obj;
}
/* What AWAIT does with one, not throwing: like tinypy_resume_iterator. */
int tinypy_direct_await(py_Ref direct, py_Ref sent);
/* Its first part: the checks of a driver that starts (0, or -1 raising). */
int tinypy_direct_begin(py_Ref direct, py_Ref sent);
/* PEP 479 for a frame that ended with the exception in flight: a
 * StopIteration (StopAsyncIteration for an async generator) leaving the body
 * becomes a RuntimeError. `p0`: the stack top the frame was resumed at. */
void tinypy_generator_stop_escaped(py_Type type, py_StackRef p0);
/* Replace it by the driver object it stands for. */
void tinypy_direct_materialize(py_Ref direct);
