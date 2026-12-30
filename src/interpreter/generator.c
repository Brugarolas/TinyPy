#include "tinypy/interpreter/generator.h"
#include "tinypy/interpreter/frame.h"
#include "tinypy/interpreter/regvm.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/bindings.h"
#include "tinypy/objects/base.h"
#include "tinypy/objects/exception.h"
#include "tinypy/tinypy.h"
#include <stdbool.h>
#include <stdio.h>
#include <assert.h>
#include <stddef.h>
#include <string.h>

typedef struct AwaitDriver {
    int state;
    int operation; /* 0: send, 1: throw, 2: close */
    bool claims; /* native await/asend owns the suspension; explicit wrappers do not */
} AwaitDriver;

void tinypy_newgenerator(py_Ref out, Function* fn, py_TValue* p0, py_TValue* argv, py_TValue* bound,
                         int frame_slots) {
    FuncType kind = fn->decl->type;
    py_Type type = kind == FuncType_COROUTINE ? tp_coroutine :
                   kind == FuncType_ASYNC_GENERATOR ? tp_async_generator : tp_generator;
    const int head = (int)(argv - p0);
    const int count = head + frame_slots;
    Generator* ud = py_newobject(out, type, TINYPY_GENERATOR_SAVED + count, sizeof(Generator));
    ud->awaited = false;
    ud->yielded = false;
    ud->run_ready = false;
    ud->finalizable = false;
    ud->stamp = 0;
    ud->resume_pc = 0;
    ud->count = count;
    ud->state = 0;
    /* The slots start empty (py_newobject). The frame lives there from now
     * on (FRAME_STORAGE_DETACHED): the object never moves, and is rescanned
     * while old, so its slots are written like any register. */
    py_TValue* slots = PyObject__slots(out->_obj);
    py_newnone(&slots[0]);
    py_newnone(&slots[1]);
    py_TValue* base = slots + TINYPY_GENERATOR_SAVED;
    assert(bound >= argv && bound - p0 <= count);
    memcpy(base, p0, (size_t)(bound - p0) * sizeof(py_TValue));
    Frame__init_detached(&ud->own, &fn->decl->code, base, fn->module, &fn->globals, base + head);
    ud->frame = &ud->own;
}

const py_TValue* Frame__detached_end(const py_Frame* self) {
    const PyObject* object = (const PyObject*)((const char*)(self->p0 - TINYPY_GENERATOR_SAVED) - offsetof(PyObject, flex));
    return self->p0 + (object->slots - TINYPY_GENERATOR_SAVED);
}

/* The frame is gone: nothing it referred to is kept. */
static void generator_drop_saved(py_Ref self, Generator* ud) {
    memset(PyObject__slots(self->_obj) + TINYPY_GENERATOR_SAVED, 0, (size_t)ud->count * sizeof(py_TValue));
}

void Generator__dtor(Generator* ud) {
    if(ud->frame) Frame__delete(ud->frame);
}

void tinypy_generator_stop_escaped(py_Type type, py_StackRef p0) {
    VM* vm = tinypy_current_vm;
    if(py_matchexc(tp_StopIteration) || (type == tp_async_generator && py_matchexc(tp_StopAsyncIteration))) {
        // PEP 479: a `StopIteration` escaping the body must not be mistaken
        // for the generator finishing normally
        py_TValue stop_iter = *py_retval();  // stashed there by py_matchexc
        py_clearexc(p0);
        // root it on the stack, `RuntimeError` below allocates
        py_StackRef inner = py_pushtmp();
        *inner = stop_iter;
        RuntimeError("%s raised %t", type == tp_coroutine ? "coroutine" : "generator", stop_iter.type);
        /* raised from it, as CPython does (_PyErr_FormatFromCause) */
        BaseException* exc = py_touserdata(&vm->unhandled_exc);
        exc->inner_exc = *inner;
        exc->cause = *inner;
        exc->suppress_context = true;
        py_pop();
    }
}

static int generator_resume(py_Ref self, py_Ref sent, bool throwing) {
    Generator* ud = py_touserdata(self);
    VM* vm = tinypy_current_vm;
    if(!throwing) {
        /* The usual case, without a run of the interpreter set up for it. */
        const int direct = RegVM__resume_generator_direct(vm, self->_obj, sent);
        if(direct != REG_RESUME_NOT_TAKEN) return direct;
    }
    py_StackRef p0 = py_peek(0);
    if(ud->state == 3) {
        if(throwing) py_clearexc(NULL);
        py_exception(self->type == tp_generator ? tp_ValueError : tp_RuntimeError,
                     "suspended function is already executing");
        return -1;
    }
    if(ud->state == 2) {
        if(throwing) return -1;
        if(self->type == tp_coroutine) {
            RuntimeError("cannot reuse already awaited coroutine");
            return -1;
        }
        py_newnone(py_retval());
        return 0;
    }
    if(ud->state == 0 && !throwing && !py_isnone(sent)) {
        TypeError("can't send non-None value to a just-started suspended function");
        return -1;
    }
    py_TValue* const slots = PyObject__slots(self->_obj); /* generators never move */
    if(vm->stack.end - vm->stack.sp < TINYPY_MAX_CO_VARNAMES || vm->generator_depth >= TINYPY_MAX_GENERATOR_DEPTH) {
        if(throwing) py_clearexc(NULL);
        py_exception(tp_RecursionError, vm->generator_depth >= TINYPY_MAX_GENERATOR_DEPTH
                                            ? "maximum recursion depth exceeded"
                                            : "maximum stack depth exceeded");
        return -1;
    }
    slots[1] = throwing ? *py_None() : *sent;
    ud->state = 3;

    // push frame: its registers are where they always are (the slots)
    VM__push_frame(vm, ud->frame);

    RegResume resume = {
        .sent = &slots[1],
        .pc = ud->resume_pc,
        .throwing = throwing,
        .yielded = false,
    };
    /* A resumed frame is not a call: a chain of generators each waiting for
     * the next (a sieve of filters) may be deeper than the recursion limit
     * allows calls to be. What bounds it is the native stack, which the run
     * checks where its bounds are known (elsewhere the frame counts as a
     * call after all), and VM::generator_depth. */
    const bool uncounted = vm->c_stack_limit != 0;
    if(uncounted) vm->recursion_depth--;
    vm->generator_depth++;
    FrameResult res = RegVM__resume_generator(vm, &resume);
    vm->generator_depth--;
    py_newnone(&slots[1]);
    if(res != RES_YIELD) {
        vm->stack.sp = p0; /* popping a detached frame leaves the stack pointer, */
        ud->frame = NULL;  /* ends the frame for good */
        if(uncounted) vm->recursion_depth++; /* and counts one call less */
    }

    if(res == RES_ERROR) {
        ud->state = 2;  // end this generator immediately on error
        generator_drop_saved(self, ud);
        tinypy_generator_stop_escaped(self->type, p0);
        return -1;
    }

    if(res == RES_YIELD) {
        // backup the context
        assert(ud->frame == vm->top_frame);
        ud->resume_pc = resume.pc;
        ud->yielded = resume.yielded;
        vm->stack.sp = p0;
        vm->top_frame = vm->top_frame->f_back;
        if(!uncounted) vm->recursion_depth--;
        ud->state = 1;
        tinypy_generator_suspended(ud, &vm->suspend_clock);
        return 1;
    } else {
        assert(res == RES_RETURN);
        ud->state = 2;
        generator_drop_saved(self, ud);
        // `py_retval()` already holds the return value, which the caller turns
        // into `StopIteration(<retval>)` if it needs a real exception
        return 0;
    }
}

int generator__iternext(py_Ref self) { return generator_resume(self, py_None(), false); }

bool tinypy_generator_fuse_enter(py_Ref obj, const py_Frame* consumer, uint64_t serial, int32_t resume_pc,
                                 py_TValue* window, int nregs) {
    if(obj->type != tp_generator) return false;
    Generator* gen = py_touserdata(obj);
    const py_Frame* frame = gen->frame;
    if(gen->state != 1 || gen->awaited || frame == NULL || gen->resume_pc != resume_pc ||
       frame->storage_kind != FRAME_STORAGE_DETACHED || frame->exc_stack.length != 0)
        return false;
    const py_TValue* saved = PyObject__slots(obj->_obj) + TINYPY_GENERATOR_SAVED;
    if(saved[0].type != tp_function) return false;
    const Function* fn = PyObject__userdata((PyObject*)saved[0]._obj);
    const FuncDecl* decl = fn->decl;
    if(fn->cfunc != NULL || fn->closure != NULL || fn->module != consumer->module || consumer->globals == NULL ||
       fn->globals.type != consumer->globals->type || fn->globals._obj != consumer->globals->_obj ||
       decl->serial != serial || decl->regcode_state != REGCODE_READY ||
       &decl->code != frame->co || decl->regcode == NULL || decl->regcode->nregs != nregs ||
       (frame->locals - saved) + nregs != gen->count)
        return false;
    memcpy(window, frame->locals, (size_t)nregs * sizeof(py_TValue));
    return true;
}

void tinypy_generator_fuse_park(py_Ref obj, int32_t resume_pc, const py_TValue* window, int nregs) {
    Generator* gen = py_touserdata(obj);
    memcpy(gen->frame->locals, window, (size_t)nregs * sizeof(py_TValue));
    gen->resume_pc = resume_pc;
}
TINYPY_DEFINE_NEXT_WRAPPER(generator)

static bool resume_result(int result) {
    if(result < 0) return false;
    return result ? true : tinypy__raise_stopiteration();
}

static bool generator_send(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    return resume_result(generator_resume(argv, argv + 1, false));
}

static const char* generator_kind(py_Type type) {
    return type == tp_coroutine ? "coroutine" : type == tp_async_generator ? "async generator" : "generator";
}

/* Normalize an exception before injecting it into a suspended frame. */
static bool prepare_throw(py_Ref exception) {
    if(exception->type == tp_type && py_issubclass(py_totype(exception), tp_BaseException)) {
        if(!py_tpcall(py_totype(exception), 0, NULL)) return false;
        exception = py_retval();
    }
    if(!py_isinstance(exception, tp_BaseException))
        return TypeError("exceptions must derive from BaseException");
    py_raise(exception);
    return true;
}

static bool generator_throw(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!prepare_throw(argv + 1)) return false;
    return resume_result(generator_resume(argv, py_None(), true));
}

static bool generator_close(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    Generator* gen = py_touserdata(argv);
    if(gen->state == 0 || gen->state == 2) {
        if(gen->frame) { Frame__delete(gen->frame); gen->frame = NULL; }
        gen->state = 2;
        generator_drop_saved(argv, gen);
        py_newnone(py_retval());
        return true;
    }
    py_exception(tp_GeneratorExit, "");
    int result = generator_resume(argv, py_None(), true);
    if(result == 1) return RuntimeError("%s ignored GeneratorExit", generator_kind(argv->type));
    if(result < 0 && !py_matchexc(tp_GeneratorExit)) return false;
    if(result < 0) py_clearexc(NULL);
    py_newnone(py_retval());
    return true;
}

void tinypy_generator_register(Generator* gen) {
    VM* vm = tinypy_current_vm;
    PyObject* object = (PyObject*)((char*)(gen->own.p0 - TINYPY_GENERATOR_SAVED) - offsetof(PyObject, flex));
    assert(Generator__of(object) == gen);
    gen->finalizable = true;
    ManagedHeap__register_python_finalizer(&vm->heap, object);
}

uint64_t tinypy_generator_stamp(const PyObject* object) { return Generator__of((PyObject*)object)->stamp; }

bool tinypy_generator_finalizable(const PyObject* object) {
    const Generator* gen = Generator__of((PyObject*)object);
    return gen->state == 1 && gen->frame != NULL && gen->frame->exc_stack.length > 0;
}

/* Close a generator nothing refers to any more. Nobody is there to receive
 * what goes wrong: it is reported and dropped, as for __del__. */
void tinypy_generator_finalize(py_Ref self) {
    if(!tinypy_generator_finalizable(self->_obj)) return; /* finished or closed since */
    Generator* gen = Generator__of(self->_obj);
    py_push(self);
    py_StackRef root = py_peek(-1);
    py_exception(tp_GeneratorExit, "");
    int result = generator_resume(root, py_None(), true);
    gen->awaited = false;
    if(result == 1) RuntimeError("%s ignored GeneratorExit", generator_kind(root->type));
    if(result != 0 && py_checkexc()) {
        if(result < 0 && py_matchexc(tp_GeneratorExit)) {
            py_clearexc(NULL);
        } else {
            fprintf(stderr, "Exception ignored while closing generator <%s object at %p>:\n",
                    py_tpname(root->type), (void*)root->_obj);
            py_printexc();
            py_clearexc(NULL);
        }
    }
    py_pop();
}

static void new_driver(py_Ref source, py_Type type, int operation, py_Ref value) {
    AwaitDriver* driver = py_newobject(py_retval(), type, 2, sizeof(AwaitDriver));
    driver->state = 0;
    driver->operation = operation;
    driver->claims = type == tp_async_generator_asend;
    py_assign(py_getslot(py_retval(), 0), source);
    py_assign(py_getslot(py_retval(), 1), value);
}

static bool coroutine_await(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    new_driver(argv, tp_coroutine_wrapper, 0, py_None());
    return true;
}

static bool async_generator_next(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    new_driver(argv, tp_async_generator_asend, 0, py_None());
    return true;
}

static bool async_generator_send(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    new_driver(argv, tp_async_generator_asend, 0, argv + 1);
    return true;
}

static bool async_generator_throw(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    new_driver(argv, tp_async_generator_asend, 1, argv + 1);
    return true;
}

static bool async_generator_close(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    new_driver(argv, tp_async_generator_asend, 2, py_None());
    return true;
}

static bool driver_resume(py_Ref self, py_Ref value, bool throwing) {
    AwaitDriver* driver = py_touserdata(self);
    py_Ref source = py_getslot(self, 0);
    Generator* gen = py_touserdata(source);
    bool asyncgen = source->type == tp_async_generator;
    if(driver->state == 2) {
        if(throwing) py_clearexc(NULL);
        return RuntimeError("cannot reuse already awaited object");
    }
    if(driver->state == 0) {
        if(driver->claims && gen->awaited) {
            if(throwing) py_clearexc(NULL);
            return RuntimeError("suspended function is already being awaited");
        }
        if(asyncgen && !throwing && !py_isnone(value))
            return TypeError("can't send non-None value to a just-started await iterator");
        if(!throwing && driver->operation == 1) {
            if(!prepare_throw(py_getslot(self, 1))) return false;
            throwing = true;
        } else if(!throwing && driver->operation == 2) {
            if(gen->state == 0 || gen->state == 2) {
                driver->state = 2;
                if(!generator_close(1, source)) return false;
                return tinypy__raise_stopiteration();
            }
            py_exception(tp_GeneratorExit, "");
            throwing = true;
        }
        /* Exception normalization may call Python and start another operation. */
        if(driver->claims && gen->awaited) {
            if(throwing) py_clearexc(NULL);
            return RuntimeError("suspended function is already being awaited");
        }
        if(asyncgen) value = py_getslot(self, 1);
        driver->state = 1;
        if(driver->claims) gen->awaited = true;
    }
    int result = generator_resume(source, value, throwing);
    if(result == 1 && (!asyncgen || !gen->yielded)) return true;
    driver->state = 2;
    if(driver->claims) gen->awaited = false;
    if(result < 0) {
        if(driver->operation != 2 ||
           (!py_matchexc(tp_GeneratorExit) && !py_matchexc(tp_StopAsyncIteration))) return false;
        py_clearexc(NULL);
        py_newnone(py_retval());
        return tinypy__raise_stopiteration();
    }
    if(asyncgen && driver->operation == 2 && result == 1)
        return RuntimeError("async generator ignored GeneratorExit");
    if(asyncgen && driver->operation != 2 && result == 0)
        return py_exception(tp_StopAsyncIteration, "");
    return tinypy__raise_stopiteration();
}

static bool driver_next(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return driver_resume(argv, py_None(), false);
}
static bool driver_send(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    return driver_resume(argv, argv + 1, false);
}
static bool driver_throw(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!prepare_throw(argv + 1)) return false;
    return driver_resume(argv, py_None(), true);
}
static bool driver_close(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    AwaitDriver* driver = py_touserdata(argv);
    py_Ref source = py_getslot(argv, 0);
    if(source->type == tp_coroutine || driver->state == 1) {
        if(!generator_close(1, source)) return false;
        if(driver->claims) ((Generator*)py_touserdata(source))->awaited = false;
    }
    driver->state = 2;
    py_newnone(py_retval());
    return true;
}

int tinypy_direct_begin(py_Ref direct, py_Ref sent) {
    if(direct->extra != 0) return 0;
    Generator* gen = PyObject__userdata((PyObject*)direct->_obj);
    if(gen->awaited) {
        RuntimeError("suspended function is already being awaited");
        return -1;
    }
    if(((const PyObject*)direct->_obj)->type == tp_async_generator && !py_isnone(sent)) {
        TypeError("can't send non-None value to a just-started await iterator");
        return -1;
    }
    direct->extra = 1;
    gen->awaited = true;
    return 0;
}

int tinypy_direct_await(py_Ref direct, py_Ref sent) {
    /* driver_resume() for a send, with the state in the value. */
    py_TValue source = *direct;
    source.type = ((const PyObject*)direct->_obj)->type;
    Generator* gen = py_touserdata(&source);
    const bool asyncgen = source.type == tp_async_generator;
    if(tinypy_direct_begin(direct, sent) < 0) return -1;
    const int result = generator_resume(&source, sent, false);
    if(result == 1 && (!asyncgen || !gen->yielded)) return 1; /* it awaits something itself */
    gen->awaited = false;
    if(result < 0) return -1;
    if(asyncgen && result == 0) {
        py_exception(tp_StopAsyncIteration, "");
        return -1;
    }
    return 0; /* the value yielded, or the coroutine's result, in py_retval() */
}

void tinypy_direct_materialize(py_Ref direct) {
    py_TValue source = *direct;
    source.type = ((const PyObject*)direct->_obj)->type;
    const py_Type type = direct->type;
    const int state = direct->extra;
    AwaitDriver* driver = py_newobject(direct, type, 2, sizeof(AwaitDriver));
    driver->state = state;
    driver->operation = 0;
    driver->claims = true;
    py_assign(py_getslot(direct, 0), &source);
    py_newnone(py_getslot(direct, 1));
}

bool tinypy_getawaitable(py_Ref value) {
    if(tinypy_is_direct(value)) { /* its own awaitable, as the driver it stands for is */
        *py_retval() = *value;
        return true;
    }
    if(value->type == tp_coroutine) {
        coroutine_await(1, value);
        ((AwaitDriver*)py_touserdata(py_retval()))->claims = true;
        return true;
    }
    py_Ref method = py_tpfindmagic(value->type, __await__);
    if(method == NULL) return TypeError("object %t can't be used in 'await' expression", value->type);
    if(!py_call(method, 1, value)) return false;
    py_Ref iterator = py_retval();
    if(iterator->type == tp_coroutine || py_tpfindmagic(iterator->type, __next__) == NULL)
        return TypeError("__await__() returned a non-iterator of type %t", iterator->type);
    return true;
}

int tinypy_resume_iterator(py_Ref iterator, py_Ref sent, bool throwing) {
    if(tinypy_is_direct(iterator)) {
        if(!throwing) return tinypy_direct_await(iterator, sent);
        tinypy_direct_materialize(iterator); /* an exception thrown in goes the driver's way */
    }
    if(!throwing && py_isnone(sent)) return py_next(iterator);
    py_StackRef base = py_peek(0);
    bool ok;
    if(throwing) {
        py_push(&tinypy_current_vm->unhandled_exc);
        py_clearexc(NULL);
        bool closing = py_isinstance(base, tp_GeneratorExit);
        if(!py_getattr(iterator, py_name(closing ? "close" : "throw"))) {
            if(py_matchexc(tp_AttributeError)) {
                py_clearexc(NULL);
                py_raise(base);
            }
            tinypy_current_vm->stack.sp = base;
            return -1;
        }
        ok = py_call(py_retval(), closing ? 0 : 1, base);
        if(ok && closing) ok = py_raise(base);
    } else {
        ok = py_getattr(iterator, py_name("send")) && py_call(py_retval(), 1, sent);
    }
    tinypy_current_vm->stack.sp = base;
    if(ok) return 1;
    if(!py_matchexc(tp_StopIteration)) return -1;
    BaseException* exception = py_touserdata(py_retval());
    py_TValue value = exception->args;
    py_clearexc(NULL);
    if(py_isnil(&value)) py_newnone(&value);
    *py_retval() = value;
    return 0;
}

static void bind_resume_methods(py_Type type) {
    py_bindmethod(type, "send", generator_send);
    py_bindmethod(type, "throw", generator_throw);
    py_bindmethod(type, "close", generator_close);
}

py_Type tinypy_generator__register() {
    py_Type type = tinypy_newtype("generator", tp_object, NULL, (py_Dtor)Generator__dtor, false, true);
    py_bindmagic(type, __iter__, tinypy_wrapper__self);
    py_bindmagic(type, __next__, generator__next__);
    bind_resume_methods(type);
    return type;
}

py_Type tinypy_coroutine__register(void) {
    py_Type type = tinypy_newtype("coroutine", tp_object, NULL, (py_Dtor)Generator__dtor, false, true);
    py_bindmagic(type, __await__, coroutine_await);
    bind_resume_methods(type);
    return type;
}

static void bind_driver_methods(py_Type type) {
    py_bindmagic(type, __iter__, tinypy_wrapper__self);
    py_bindmagic(type, __next__, driver_next);
    py_bindmethod(type, "send", driver_send);
    py_bindmethod(type, "throw", driver_throw);
    py_bindmethod(type, "close", driver_close);
}

py_Type tinypy_coroutine_wrapper__register(void) {
    py_Type type = tinypy_newtype("coroutine_wrapper", tp_object, NULL, NULL, false, true);
    bind_driver_methods(type);
    return type;
}

py_Type tinypy_async_generator__register(void) {
    py_Type type = tinypy_newtype("async_generator", tp_object, NULL, (py_Dtor)Generator__dtor, false, true);
    py_bindmagic(type, __aiter__, tinypy_wrapper__self);
    py_bindmagic(type, __anext__, async_generator_next);
    py_bindmethod(type, "asend", async_generator_send);
    py_bindmethod(type, "athrow", async_generator_throw);
    py_bindmethod(type, "aclose", async_generator_close);
    return type;
}

py_Type tinypy_async_generator_asend__register(void) {
    py_Type type = tinypy_newtype("async_generator_asend", tp_object, NULL, NULL, false, true);
    py_bindmagic(type, __await__, tinypy_wrapper__self);
    bind_driver_methods(type);
    return type;
}

