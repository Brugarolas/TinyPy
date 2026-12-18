#include "tinypy/interpreter/generator.h"
#include "tinypy/interpreter/frame.h"
#include "tinypy/interpreter/regvm.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/bindings.h"
#include "tinypy/objects/base.h"
#include "tinypy/objects/exception.h"
#include "tinypy/tinypy.h"
#include <stdbool.h>
#include <assert.h>

typedef struct AwaitDriver {
    int state;
    int operation; /* 0: send, 1: throw, 2: close */
    bool claims; /* native await/asend owns the suspension; explicit wrappers do not */
} AwaitDriver;

void tinypy_newgenerator(py_Ref out, py_Frame* frame, py_TValue* begin, py_TValue* end) {
    FuncType kind = ((Function*)py_touserdata(begin))->decl->type;
    py_Type type = kind == FuncType_COROUTINE ? tp_coroutine :
                   kind == FuncType_ASYNC_GENERATOR ? tp_async_generator : tp_generator;
    Generator* ud = py_newobject(out, type, 2, sizeof(Generator));
    ud->awaited = false;
    ud->yielded = false;
    ud->resume_pc = 0;
    py_newnone(py_getslot(out, 1));
    ud->frame = frame;
    ud->state = 0;
    py_Ref tmp = py_getslot(out, 0);
    py_newlist(tmp);
    for(py_TValue* p = begin; p != end; p++) {
        py_list_append(tmp, p);
    }
}

void Generator__dtor(Generator* ud) {
    if(ud->frame) Frame__delete(ud->frame);
}

static int generator_resume(py_Ref self, py_Ref sent, bool throwing) {
    Generator* ud = py_touserdata(self);
    py_StackRef p0 = py_peek(0);
    VM* vm = tinypy_current_vm;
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
    py_Ref backup = py_getslot(self, 0);
    int length = py_list_len(backup);
    if(vm->stack.end - vm->stack.sp < length + TINYPY_MAX_CO_VARNAMES) {
        if(throwing) py_clearexc(NULL);
        py_exception(tp_RecursionError, "maximum stack depth exceeded");
        return -1;
    }
    py_assign(py_getslot(self, 1), throwing ? py_None() : sent);
    ud->state = 3;

    // reset frame->p0
    assert(!ud->frame->is_locals_special);
    int locals_offset = ud->frame->locals - ud->frame->p0;
    ud->frame->p0 = py_peek(0);
    ud->frame->locals = ud->frame->p0 + locals_offset;
    
    // restore the context
    py_TValue* p = py_list_data(backup);
    for(int i = 0; i < length; i++)
        py_push(&p[i]);
    py_list_clear(backup);

    // push frame
    VM__push_frame(vm, ud->frame);
    ud->frame = NULL;

    RegResume resume = {
        .sent = py_getslot(self, 1),
        .pc = ud->resume_pc,
        .throwing = throwing,
        .yielded = false,
    };
    FrameResult res = RegVM__resume_generator(vm, &resume);
    py_newnone(py_getslot(self, 1));

    if(res == RES_ERROR) {
        ud->state = 2;  // end this generator immediately on error
        if(py_matchexc(tp_StopIteration) ||
           (self->type == tp_async_generator && py_matchexc(tp_StopAsyncIteration))) {
            // PEP 479: a `StopIteration` escaping the body must not be mistaken
            // for the generator finishing normally
            py_TValue stop_iter = *py_retval();  // stashed there by py_matchexc
            py_clearexc(p0);
            // root it on the stack, `RuntimeError` below allocates
            py_StackRef inner = py_pushtmp();
            *inner = stop_iter;
            RuntimeError("%s raised %t", self->type == tp_coroutine ? "coroutine" : "generator", stop_iter.type);
            BaseException* exc = py_touserdata(&vm->unhandled_exc);
            exc->inner_exc = *inner;
            py_pop();
        }
        return -1;
    }

    if(res == RES_YIELD) {
        // backup the context
        ud->frame = vm->top_frame;
        ud->resume_pc = resume.pc;
        ud->yielded = resume.yielded;
        for(py_StackRef p = ud->frame->p0; p != vm->stack.sp; p++) {
            py_list_append(backup, p);
        }
        vm->stack.sp = ud->frame->p0;
        vm->top_frame = vm->top_frame->f_back;
        vm->recursion_depth--;
        ud->state = 1;
        return 1;
    } else {
        assert(res == RES_RETURN);
        ud->state = 2;
        // `py_retval()` already holds the return value, which the caller turns
        // into `StopIteration(<retval>)` if it needs a real exception
        return 0;
    }
}

int generator__iternext(py_Ref self) { return generator_resume(self, py_None(), false); }
TINYPY_DEFINE_NEXT_WRAPPER(generator)

static bool resume_result(int result) {
    if(result < 0) return false;
    return result ? true : tinypy__raise_stopiteration();
}

static bool generator_send(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    return resume_result(generator_resume(argv, argv + 1, false));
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
        py_list_clear(py_getslot(argv, 0));
        py_newnone(py_retval());
        return true;
    }
    py_exception(tp_GeneratorExit, "");
    int result = generator_resume(argv, py_None(), true);
    if(result == 1) return RuntimeError("suspended function ignored GeneratorExit");
    if(result < 0 && !py_matchexc(tp_GeneratorExit)) return false;
    if(result < 0) py_clearexc(NULL);
    py_newnone(py_retval());
    return true;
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

bool tinypy_getawaitable(py_Ref value) {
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

