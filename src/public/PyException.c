#include "tinypy/objects/error.h"
#include "tinypy/tinypy.h"

#include "tinypy/common/utils.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/common/sstream.h"
#include "tinypy/objects/exception.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/interpreter/typeinfo.h"
#include "tinypy/interpreter/bindings.h"
#include "tinypy/interpreter/generator.h"
#include "tinypy/compiler/hir_source.h"

/*
 * Inside a generator expression run inline (compiler.c FusedCallExpr) an
 * exception was raised in the generator CPython would have run: its
 * `<genexpr>` entry comes first, at the line raised; a StopIteration becomes
 * the RuntimeError a generator makes of it; and the code around it is at the
 * line of the call. Not inside what the consumer does with an item
 * (CodeBlockType_INLINE_CONSUMER), which CPython runs in the builtin, called
 * by the code around that generator. That code may be a generator expression
 * run inline too (one in the element of another): an entry for each, from
 * the innermost. Returns the line of the frame's own entry.
 */
static int traceback_inline_genexpr(py_Frame* frame, py_Ref exc, int lineno) {
    const CodeObject* co = frame->co;
    if(frame->ip < 0) return lineno;
    int index = PyHirSource__location(co, frame->ip).iblock;
    while(index > 0) {
        const CodeBlock* block = c11__at(CodeBlock, &co->blocks, index);
        if(block->type == CodeBlockType_INLINE_CONSUMER) {
            /* the builtin runs in the code around its generator */
            while(index > 0 && c11__at(CodeBlock, &co->blocks, index)->type != CodeBlockType_INLINE_GENEXPR)
                index = c11__at(CodeBlock, &co->blocks, index)->parent;
            if(index > 0) index = c11__at(CodeBlock, &co->blocks, index)->parent;
            continue;
        }
        if(block->type == CodeBlockType_INLINE_GENEXPR) {
            py_BaseException__stpush(NULL, exc, co->src, lineno, "<genexpr>");
            tinypy_generator_stop_escaped(tp_generator, tinypy_current_vm->stack.sp);
            lineno = block->end2;
        }
        index = block->parent;
    }
    return lineno;
}

void py_BaseException__stpush(py_Frame* frame,
                              py_Ref self,
                              SourceData_ src,
                              int lineno,
                              const char* func_name) {
    if(frame != NULL && frame->co->has_inline_genexpr && src == frame->co->src)
        lineno = traceback_inline_genexpr(frame, self, lineno);
    BaseException* ud = py_touserdata(self);
    /*
     * An outlined module loop runs in a synthetic frame called by the module
     * frame. Report it as the module frame itself (no function name) and drop
     * the caller's entry, which unwinding records right after it.
     */
    if(frame != NULL && frame->co->is_outline) {
        func_name = NULL;
        ud->skip_caller_frame = true;
    } else if(ud->skip_caller_frame) {
        ud->skip_caller_frame = false;
        return;
    }
    int max_frame_dumps = py_debugger_status() == 1 ? 31 : 7;
    if(ud->stacktrace.length >= max_frame_dumps) return;
    BaseExceptionFrame* frame_dump = c11_vector__emplace(&ud->stacktrace);
    // `locals` and `globals` are only filled in when the debugger is attached, but the GC
    // walks them unconditionally; nil them out before anything below can allocate
    py_newnil(&frame_dump->locals);
    py_newnil(&frame_dump->globals);
    TINYPY_INCREF(src);
    frame_dump->src = src;
    frame_dump->lineno = lineno;
    frame_dump->name = func_name ? c11_string__new(func_name) : NULL;

    if(py_debugger_status() == 1) {
        if(frame != NULL) {
            py_Frame_newlocals(frame, &frame_dump->locals);
            py_Frame_newglobals(frame, &frame_dump->globals);
        } else {
            py_newdict(&frame_dump->locals);
            py_newdict(&frame_dump->globals);
        }
    }
}

static void exception_release_frames(c11_vector* frames) {
    c11__foreach(BaseExceptionFrame, frames, it) {
        TINYPY_DECREF(it->src);
        if(it->name) c11_string__delete(it->name);
    }
    c11_vector__dtor(frames);
}

static void BaseException__dtor(void* ud) {
    BaseException* self = (BaseException*)ud;
    exception_release_frames(&self->stacktrace);
}

/* --- attributes of instances without a namespace (exception.h) --- */

py_Ref tinypy_exception_attr(py_Ref exc, py_Name name) {
    BaseException* ud = py_touserdata(exc);
    return py_isnil(&ud->attrs) ? NULL : py_getdict(&ud->attrs, name);
}

/* The hidden object holding them, created on demand; `exc` is rooted. */
static py_Ref exception_attrs(py_Ref exc) {
    BaseException* ud = py_touserdata(exc);
    if(py_isnil(&ud->attrs)) {
        py_StackRef holder = py_pushtmp();
        py_newobject(holder, tp_object, -1, 0);
        ud = py_touserdata(exc);
        ud->attrs = *holder;
        py_pop();
    }
    return &ud->attrs;
}

void tinypy_exception_setattr(py_Ref exc, py_Name name, py_Ref value) {
    py_setdict(exception_attrs(exc), name, value);
}

bool tinypy_exception_delattr(py_Ref exc, py_Name name) {
    BaseException* ud = py_touserdata(exc);
    return !py_isnil(&ud->attrs) && py_deldict(&ud->attrs, name);
}

/* An attribute the instance itself holds, wherever it keeps them. */
static py_Ref exception_own_attr(py_Ref exc, py_Name name) {
    if(PyObject__has_namespace(exc->_obj)) return py_getdict(exc, name);
    return tinypy_exception_attr(exc, name);
}

/* Keep the constructor's arguments (exception.h); `exc` is rooted. */
static void exception_store_args(py_Ref exc, int count, py_Ref values) {
    BaseException* ud = py_touserdata(exc);
    ud->args_many = count > 1;
    if(count == 0) {
        py_newnil(&ud->args);
    } else if(count == 1) {
        ud->args = values[0];
    } else {
        py_StackRef tuple = py_pushtmp();
        py_TValue* items = py_newtuple(tuple, count);
        for(int i = 0; i < count; i++) items[i] = values[i];
        ud = py_touserdata(exc);
        ud->args = *tuple;
        py_pop();
    }
}

static bool _py_BaseException__new__(int argc, py_Ref argv) {
    py_Type cls = py_totype(argv);
    /* A class written in Python holds its instances' attributes in a
     * namespace; the builtin types stay bare, they are raised all the time. */
    const int slots = tinypy_typeinfo(cls)->class_statement ? -1 : 0;
    BaseException* ud = py_newobject(py_retval(), cls, slots, sizeof(BaseException));
    py_newnil(&ud->args);
    py_newnil(&ud->inner_exc);
    py_newnil(&ud->cause);
    py_newnil(&ud->attrs);
    c11_vector__ctor(&ud->stacktrace, sizeof(BaseExceptionFrame));
    ud->skip_caller_frame = false;
    ud->args_many = false;
    ud->suppress_context = false;
    /* A class written in Python may have an __init__ that never calls
     * super().__init__: its arguments are kept here. The builtin types get
     * them from __init__ alone. */
    if(slots == 0) return true;
    if(argc > 2) {
        py_StackRef self = py_pushtmp();
        *self = *py_retval();
        exception_store_args(self, argc - 1, argv + 1);
        *py_retval() = *self;
        py_pop();
    } else if(argc == 2) {
        ud->args = argv[1];
    }
    return true;
}

static bool _py_BaseException__init__(int argc, py_Ref argv) {
    exception_store_args(argv, argc - 1, argv + 1);
    py_newnone(py_retval());
    return true;
}

static bool _py_BaseException__repr__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    BaseException* ud = py_touserdata(argv);
    c11_sbuf ss;
    c11_sbuf__ctor(&ss);
    py_Ref args = &ud->args;
    if(ud->args_many) {
        /* the tuple's own repr: Type('a', 1) */
        tinypy_sprintf(&ss, "%t", argv->type);
        if(!py_repr(args)) {
            c11_sbuf__dtor(&ss);
            return false;
        }
        c11_sbuf__write_sv(&ss, py_tosv(py_retval()));
    } else {
        tinypy_sprintf(&ss, "%t(", argv->type);
        if(!py_isnil(args)) {
            if(!py_repr(args)) {
                c11_sbuf__dtor(&ss);
                return false;
            }
            c11_sbuf__write_sv(&ss, py_tosv(py_retval()));
        }
        c11_sbuf__write_char(&ss, ')');
    }
    c11_sbuf__py_submit(&ss, py_retval());
    return true;
}

static bool _py_BaseException__str__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    BaseException* ud = py_touserdata(argv);
    py_Ref args = &ud->args;
    if(py_isnil(args)) {
        py_newstr(py_retval(), "");
        return true;
    }
    /* A KeyError shows its key quoted; several arguments show as the tuple. */
    if(!ud->args_many && py_isinstance(argv, tp_KeyError)) return py_repr(args);
    return py_str(args);
}

static bool BaseException_args(int argc, py_Ref argv) {
    BaseException* ud = py_touserdata(argv);
    PY_CHECK_ARGC(1);
    py_Ref args = &ud->args;
    if(ud->args_many) {
        *py_retval() = *args;
    } else if(!py_isnil(args)) {
        py_Ref p = py_newtuple(py_retval(), 1);
        p[0] = *args;
    } else {
        py_newtuple(py_retval(), 0);
    }
    return true;
}

static bool BaseException_set_args(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_TValue* items;
    const int count = tinypy_arrayview(&argv[1], &items);
    if(count < 0) return TypeError("args must be a tuple or a list, not '%t'", argv[1].type);
    exception_store_args(argv, count, items);
    py_newnone(py_retval());
    return true;
}

static bool exception_field(py_Ref field) {
    if(py_isnil(field)) py_newnone(py_retval());
    else *py_retval() = *field;
    return true;
}

static bool BaseException_cause(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return exception_field(&((BaseException*)py_touserdata(argv))->cause);
}

static bool BaseException_set_cause(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!py_isnone(&argv[1]) && !py_isinstance(&argv[1], tp_BaseException))
        return TypeError("exception cause must be None or derive from BaseException");
    BaseException* ud = py_touserdata(argv);
    if(py_isnone(&argv[1])) py_newnil(&ud->cause);
    else ud->cause = argv[1];
    ud->suppress_context = true;
    py_newnone(py_retval());
    return true;
}

static bool BaseException_context(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return exception_field(&((BaseException*)py_touserdata(argv))->inner_exc);
}

static bool BaseException_suppress_context(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newbool(py_retval(), ((BaseException*)py_touserdata(argv))->suppress_context);
    return true;
}

static bool BaseException_dict(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    tinypy_mappingproxy__namedict(py_retval(),
                                  PyObject__has_namespace(argv->_obj) ? argv : exception_attrs(argv));
    return true;
}

/* add_note(note): append to the `__notes__` list, creating it. */
static bool BaseException_add_note(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!py_isstr(&argv[1])) return TypeError("note must be a str, not '%t'", argv[1].type);
    const py_Name name = py_name("__notes__");
    py_Ref notes = exception_own_attr(argv, name);
    if(notes == NULL) {
        py_StackRef list = py_pushtmp();
        py_newlist(list);
        py_list_append(list, &argv[1]);
        if(PyObject__has_namespace(argv->_obj)) py_setdict(argv, name, list);
        else tinypy_exception_setattr(argv, name, list);
        py_pop();
    } else {
        if(!py_islist(notes)) return TypeError("Cannot add note: __notes__ is not a list");
        py_list_append(notes, &argv[1]);
    }
    py_newnone(py_retval());
    return true;
}

/* --- traceback objects (exception.h) --- */

static void Traceback__dtor(void* ud) { TINYPY_DECREF(((Traceback*)ud)->src); }

/*
 * `__traceback__`: the frames recorded so far, as a chain from the frame that
 * caught (or last saw) the exception down to the one that raised it. None
 * before the exception was ever raised.
 */
bool tinypy_exception_traceback(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_StackRef head = py_pushtmp();
    py_StackRef tb = py_pushtmp();
    py_StackRef name = py_pushtmp();
    py_newnone(head);
    const int count = ((BaseException*)py_touserdata(argv))->stacktrace.length;
    /* stacktrace[0] is where it was raised; each later entry is its caller */
    for(int i = 0; i < count; i++) {
        Traceback* record = py_newobject(tb, tp_traceback, 2, sizeof(Traceback));
        BaseException* ud = py_touserdata(argv);
        const BaseExceptionFrame* frame = c11__at(BaseExceptionFrame, &ud->stacktrace, i);
        record->src = frame->src;
        record->lineno = frame->lineno;
        TINYPY_INCREF(frame->src);
        py_setslot(tb, 0, head);
        if(frame->name) py_newstr(name, frame->name->data);
        else py_newnone(name);
        py_setslot(tb, 1, name);
        *head = *tb;
    }
    *py_retval() = *head;
    py_shrink(3);
    return true;
}

/* Replace the recorded frames by those of `tb` (a traceback chain, or None). */
static bool exception_set_traceback(py_Ref exc, py_Ref tb) {
    if(!py_isnone(tb) && !py_istype(tb, tp_traceback))
        return TypeError("__traceback__ must be a traceback or None");
    c11_vector frames;
    c11_vector__ctor(&frames, sizeof(BaseExceptionFrame));
    for(py_Ref it = tb; !py_isnone(it); it = py_getslot(it, 0)) {
        const Traceback* record = py_touserdata(it);
        BaseExceptionFrame* frame = c11_vector__emplace(&frames);
        py_Ref name = py_getslot(it, 1);
        frame->src = record->src;
        frame->lineno = record->lineno;
        frame->name = py_isstr(name) ? c11_string__new(py_tostr(name)) : NULL;
        py_newnil(&frame->locals);
        py_newnil(&frame->globals);
        TINYPY_INCREF(record->src);
    }
    /* the chain runs outermost first; the exception keeps the raising frame first */
    BaseExceptionFrame* data = frames.data;
    for(int i = 0, j = frames.length - 1; i < j; i++, j--) {
        BaseExceptionFrame tmp = data[i];
        data[i] = data[j];
        data[j] = tmp;
    }
    BaseException* ud = py_touserdata(exc);
    exception_release_frames(&ud->stacktrace);
    ud->stacktrace = frames;
    ud->skip_caller_frame = false;
    return true;
}

static bool BaseException_set_traceback(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!exception_set_traceback(&argv[0], &argv[1])) return false;
    py_newnone(py_retval());
    return true;
}

static bool BaseException_with_traceback(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!exception_set_traceback(&argv[0], &argv[1])) return false;
    *py_retval() = argv[0];
    return true;
}

void tinypy_traceback_write(py_Ref tb, c11_sbuf* out) {
    const Traceback* record = py_touserdata(tb);
    py_Ref name = py_getslot(tb, 1);
    SourceData__snapshot(record->src, out, record->lineno, NULL, py_isstr(name) ? py_tostr(name) : NULL);
}

static bool traceback_tb_next(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    *py_retval() = *py_getslot(argv, 0);
    return true;
}

static bool traceback_tb_lineno(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newint(py_retval(), ((Traceback*)py_touserdata(argv))->lineno);
    return true;
}

/* tb_frame and f_code: one-slot views of the traceback entry. */
static bool traceback_view(py_Ref tb, py_Type type) {
    py_StackRef view = py_pushtmp();
    py_newobject(view, type, 1, 0);
    py_setslot(view, 0, tb);
    *py_retval() = *view;
    py_pop();
    return true;
}

static bool traceback_tb_frame(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return traceback_view(argv, tp_traceback_frame);
}

static bool traceback_frame_f_code(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return traceback_view(py_getslot(argv, 0), tp_traceback_code);
}

static bool traceback_frame_f_lineno(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return traceback_tb_lineno(1, py_getslot(argv, 0));
}

static bool traceback_code_co_filename(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    const Traceback* record = py_touserdata(py_getslot(argv, 0));
    py_newstr(py_retval(), record->src->filename->data);
    return true;
}

static bool traceback_code_co_name(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_Ref name = py_getslot(py_getslot(argv, 0), 1);
    if(py_isstr(name)) *py_retval() = *name;
    else py_newstr(py_retval(), "<module>");
    return true;
}

py_Type tinypy_traceback__register() {
    py_Type type = tinypy_newtype("traceback", tp_object, NULL, Traceback__dtor, false, true);
    py_bindproperty(type, "tb_next", traceback_tb_next, NULL);
    py_bindproperty(type, "tb_lineno", traceback_tb_lineno, NULL);
    py_bindproperty(type, "tb_frame", traceback_tb_frame, NULL);
    return type;
}

py_Type tinypy_traceback_frame__register() {
    py_Type type = tinypy_newtype("frame", tp_object, NULL, NULL, false, true);
    py_bindproperty(type, "f_lineno", traceback_frame_f_lineno, NULL);
    py_bindproperty(type, "f_code", traceback_frame_f_code, NULL);
    return type;
}

py_Type tinypy_traceback_code__register() {
    py_Type type = tinypy_newtype("code", tp_object, NULL, NULL, false, true);
    py_bindproperty(type, "co_filename", traceback_code_co_filename, NULL);
    py_bindproperty(type, "co_name", traceback_code_co_name, NULL);
    return type;
}

bool tinypy_exception_raise_from(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    /* argv[0]: the exception or its class; argv[1]: the cause, its class, or None */
    for(int i = 0; i < 2; i++) {
        if(!py_istype(&argv[i], tp_type)) continue;
        if(!py_tpcall(py_totype(&argv[i]), 0, NULL)) return false;
        argv[i] = *py_retval();
    }
    if(!py_isinstance(&argv[0], tp_BaseException)) return TypeError("exceptions must derive from BaseException");
    if(!py_isnone(&argv[1]) && !py_isinstance(&argv[1], tp_BaseException))
        return TypeError("exception causes must derive from BaseException");
    BaseException* ud = py_touserdata(&argv[0]);
    if(py_isnone(&argv[1])) py_newnil(&ud->cause);
    else ud->cause = argv[1];
    ud->suppress_context = true;
    *py_retval() = argv[0];
    return true;
}

/* SystemExit.code: None, the one argument, or the tuple of them. */
bool tinypy_SystemExit_code(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    BaseException* ud = py_touserdata(argv);
    if(py_isnil(&ud->args)) py_newnone(py_retval());
    else py_assign(py_retval(), &ud->args);
    return true;
}

static bool StopIteration_value(int argc, py_Ref argv) {
    BaseException* ud = py_touserdata(argv);
    PY_CHECK_ARGC(1);
    py_Ref args = &ud->args;
    if(py_isnil(args)) {
        py_newnone(py_retval());
    } else if(ud->args_many) {
        *py_retval() = *py_tuple_getitem(args, 0);
    } else {
        py_assign(py_retval(), args);
    }
    return true;
}

py_Type tinypy_BaseException__register() {
    py_Type type = tinypy_newtype("BaseException", tp_object, NULL, BaseException__dtor, false, false);
    tinypy_typeinfo(type)->is_exception = true;

    py_bindmagic(type, __new__, _py_BaseException__new__);
    py_bindmagic(type, __init__, _py_BaseException__init__);
    py_bindmagic(type, __repr__, _py_BaseException__repr__);
    py_bindmagic(type, __str__, _py_BaseException__str__);
    py_bindproperty(type, "args", BaseException_args, BaseException_set_args);
    py_bindproperty(type, "__cause__", BaseException_cause, BaseException_set_cause);
    py_bindproperty(type, "__context__", BaseException_context, NULL);
    py_bindproperty(type, "__suppress_context__", BaseException_suppress_context, NULL);
    py_bindproperty(type, "__traceback__", tinypy_exception_traceback, BaseException_set_traceback);
    py_bindproperty(type, "__dict__", BaseException_dict, NULL);
    py_bindmethod(type, "with_traceback", BaseException_with_traceback);
    py_bindmethod(type, "add_note", BaseException_add_note);
    return type;
}

py_Type tinypy_Exception__register() {
    py_Type type = tinypy_newtype("Exception", tp_BaseException, NULL, NULL, false, false);
    return type;
}

py_Type tinypy_StopIteration__register() {
    py_Type type = tinypy_newtype("StopIteration", tp_Exception, NULL, NULL, false, false);
    py_bindproperty(type, "value", StopIteration_value, NULL);
    return type;
}


/* ------------------------------------------------------------------------- */
/* Exception groups (PEP 654)                                                 */
/*
 * BaseExceptionGroup(message, exceptions) and ExceptionGroup, which is also
 * an Exception. Their arguments are kept as (message, tuple of exceptions).
 * `except*` calls the builtin `_eg_split` once per clause.
 */

static py_Ref group_message(py_Ref group) {
    return py_tuple_getitem(&((BaseException*)py_touserdata(group))->args, 0);
}

static py_Ref group_exceptions(py_Ref group) {
    return py_tuple_getitem(&((BaseException*)py_touserdata(group))->args, 1);
}

/* A group built by anything but __init__ (a subclass that skips it) has no such pair. */
static bool group_check(py_Ref group) {
    BaseException* ud = py_touserdata(group);
    if(ud->args_many && py_tuple_len(&ud->args) == 2 && py_tuple_getitem(&ud->args, 1)->type == tp_tuple) return true;
    return TypeError("exception group was not initialized");
}

static bool ExceptionGroup__init__(int argc, py_Ref argv) {
    if(argc != 3) return TypeError("BaseExceptionGroup.__new__() takes exactly 2 arguments (%d given)", argc - 1);
    py_StackRef pair = py_pushtmp();
    *pair = *py_arg(1);
    py_newnone(py_pushtmp());
    if(!py_tpcall(tp_tuple, 1, py_arg(2))) {
        py_shrink(2);
        return false;
    }
    pair[1] = *py_retval();
    exception_store_args(argv, 2, pair);
    const bool empty = py_tuple_len(&pair[1]) == 0;
    py_shrink(2);
    if(empty) return ValueError("second argument (exceptions) must be a non-empty sequence");
    py_newnone(py_retval());
    return true;
}

static bool ExceptionGroup_message(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(!group_check(argv)) return false;
    py_assign(py_retval(), group_message(argv));
    return true;
}

static bool ExceptionGroup_exceptions(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(!group_check(argv)) return false;
    py_assign(py_retval(), group_exceptions(argv));
    return true;
}

static bool ExceptionGroup__str__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(!group_check(argv)) return false;
    const int count = py_tuple_len(group_exceptions(argv));
    if(!py_str(group_message(argv))) return false;
    c11_sbuf ss;
    c11_sbuf__ctor(&ss);
    c11_sbuf__write_sv(&ss, py_tosv(py_retval()));
    tinypy_sprintf(&ss, " (%d sub-exception%s)", count, count == 1 ? "" : "s");
    c11_sbuf__py_submit(&ss, py_retval());
    return true;
}

static bool ExceptionGroup__repr__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(!group_check(argv)) return false;
    c11_sbuf ss;
    c11_sbuf__ctor(&ss);
    tinypy_sprintf(&ss, "%t(", argv->type);
    bool ok = py_repr(group_message(argv));
    if(ok) {
        c11_sbuf__write_sv(&ss, py_tosv(py_retval()));
        c11_sbuf__write_cstr(&ss, ", ");
        py_StackRef list = py_pushtmp();
        ok = py_tpcall(tp_list, 1, group_exceptions(argv));
        if(ok) {
            *list = *py_retval();
            ok = py_repr(list);
        }
        py_pop();
    }
    if(!ok) {
        c11_sbuf__dtor(&ss);
        return false;
    }
    c11_sbuf__write_sv(&ss, py_tosv(py_retval()));
    c11_sbuf__write_char(&ss, ')');
    c11_sbuf__py_submit(&ss, py_retval());
    return true;
}

/* A group of class `type` with `message` and the exceptions in `list` (stack slots). */
static bool group_make(py_Type type, py_Ref message, py_Ref list) {
    py_StackRef args = py_pushtmp();
    *args = *message;
    py_push(list);
    const bool ok = py_tpcall(type, 2, args);
    py_shrink(2);
    return ok;
}

/* derive(exceptions): an ExceptionGroup when all of them are Exceptions, else a BaseExceptionGroup. */
static bool ExceptionGroup_derive(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!group_check(argv)) return false;
    py_StackRef list = py_pushtmp();
    if(!py_tpcall(tp_list, 1, py_arg(1))) {
        py_pop();
        return false;
    }
    *list = *py_retval();
    py_Type type = tp_ExceptionGroup;
    const int count = py_list_len(list);
    for(int i = 0; i < count; i++) {
        py_TValue item;
        tinypy_list_read(list, i, &item);
        if(!py_isinstance(&item, tp_Exception)) type = tp_BaseExceptionGroup;
    }
    py_StackRef message = py_pushtmp();
    *message = *group_message(argv);
    const bool ok = group_make(type, message, list);
    py_shrink(2);
    return ok;
}

/* Does `condition` (a type, a tuple of types, or a callable) take `exc`? 1 / 0 / -1. */
static int group_matches(py_Ref condition, py_Ref exc) {
    if(condition->type == tp_type) return py_isinstance(exc, py_totype(condition));
    if(condition->type == tp_tuple) {
        for(int i = 0; i < py_tuple_len(condition); i++) {
            py_Ref item = py_tuple_getitem(condition, i);
            if(item->type != tp_type) {
                TypeError("expected an exception type, a tuple of exception types, or a callable (other than a class)");
                return -1;
            }
            if(py_isinstance(exc, py_totype(item))) return 1;
        }
        return 0;
    }
    if(!py_call(condition, 1, exc)) return -1;
    py_StackRef verdict = py_pushtmp();
    *verdict = *py_retval();
    const int truth = py_bool(verdict);
    py_pop();
    return truth;
}

/* self.derive(list), or None for an empty list; into `out`. */
static bool group_derive_into(py_Ref group, py_Ref list, py_OutRef out) {
    if(py_list_len(list) == 0) {
        py_newnone(out);
        return true;
    }
    py_push(group);
    if(!py_pushmethod(py_name("derive"))) {
        py_pop();
        return AttributeError(group, py_name("derive"));
    }
    py_push(list);
    if(!py_vectorcall(1, 0)) return false;
    *out = *py_retval();
    return true;
}

/* split(condition) -> (the part the condition takes or None, the rest or None), into out[0], out[1]. */
static bool group_split(py_Ref group, py_Ref condition, py_Ref out) {
    if(!group_check(group)) return false;
    const int whole = group_matches(condition, group);
    if(whole < 0) return false;
    if(whole) {
        out[0] = *group;
        py_newnone(&out[1]);
        return true;
    }
    py_StackRef matched = py_pushtmp();
    py_newlist(matched);
    py_StackRef rest = py_pushtmp();
    py_newlist(rest);
    py_StackRef item = py_pushtmp();
    py_StackRef inner = py_pushtmp();
    py_newnone(inner);
    py_newnone(py_pushtmp());
    bool ok = true;
    const int count = py_tuple_len(group_exceptions(group));
    for(int i = 0; ok && i < count; i++) {
        *item = *py_tuple_getitem(group_exceptions(group), i);
        if(py_isinstance(item, tp_BaseExceptionGroup)) {
            ok = group_split(item, condition, inner);
            if(ok && !py_isnone(&inner[0])) py_list_append(matched, &inner[0]);
            if(ok && !py_isnone(&inner[1])) py_list_append(rest, &inner[1]);
            continue;
        }
        const int takes = group_matches(condition, item);
        ok = takes >= 0;
        if(ok) py_list_append(takes ? matched : rest, item);
    }
    ok = ok && group_derive_into(group, matched, &out[0]) && group_derive_into(group, rest, &out[1]);
    py_shrink(5);
    return ok;
}

static bool ExceptionGroup_split(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_StackRef parts = py_pushtmp();
    py_newnone(parts);
    py_newnone(py_pushtmp());
    const bool ok = group_split(argv, py_arg(1), parts);
    if(ok) {
        py_Ref pair = py_newtuple(py_retval(), 2);
        pair[0] = parts[0];
        pair[1] = parts[1];
    }
    py_shrink(2);
    return ok;
}

static bool ExceptionGroup_subgroup(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_StackRef parts = py_pushtmp();
    py_newnone(parts);
    py_newnone(py_pushtmp());
    const bool ok = group_split(argv, py_arg(1), parts);
    if(ok) py_assign(py_retval(), &parts[0]);
    py_shrink(2);
    return ok;
}

/* _eg_split(exc, types) -> (match, rest): one `except*` clause. What it takes
 * of the raised exception (a group, or a lone exception it wraps), and what is left. */
static bool builtins_eg_split(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_StackRef parts = py_pushtmp();
    py_newnone(parts);
    py_newnone(py_pushtmp());
    bool ok = true;
    if(py_isnone(argv)) {
        /* nothing left to take */
    } else if(py_isinstance(argv, tp_BaseExceptionGroup)) {
        ok = group_split(argv, py_arg(1), parts);
    } else {
        const int takes = group_matches(py_arg(1), argv);
        ok = takes >= 0;
        if(ok && takes) {
            py_StackRef list = py_pushtmp();
            py_newlistn(list, 1);
            py_list_data(list)[0] = *argv;
            py_StackRef message = py_pushtmp();
            py_newstr(message, "");
            ok = group_make(py_isinstance(argv, tp_Exception) ? tp_ExceptionGroup : tp_BaseExceptionGroup, message, list);
            if(ok) parts[0] = *py_retval();
            py_shrink(2);
        } else if(ok) {
            parts[1] = *argv;
        }
    }
    if(ok) {
        py_Ref pair = py_newtuple(py_retval(), 2);
        pair[0] = parts[0];
        pair[1] = parts[1];
    }
    py_shrink(2);
    return ok;
}

/* The two classes (ids tp_BaseExceptionGroup, tp_ExceptionGroup), their names and `_eg_split` into `builtins`. */
void tinypy_ExceptionGroup__register(py_Ref builtins) {
    py_Type base = tinypy_newtype("BaseExceptionGroup", tp_BaseException, builtins, NULL, false, false);
    if(base != tp_BaseExceptionGroup) c11__abort("BaseExceptionGroup: unexpected type id");
    py_bindmagic(base, __init__, ExceptionGroup__init__);
    py_bindmagic(base, __str__, ExceptionGroup__str__);
    py_bindmagic(base, __repr__, ExceptionGroup__repr__);
    py_bindproperty(base, "message", ExceptionGroup_message, NULL);
    py_bindproperty(base, "exceptions", ExceptionGroup_exceptions, NULL);
    py_bindmethod(base, "derive", ExceptionGroup_derive);
    py_bindmethod(base, "split", ExceptionGroup_split);
    py_bindmethod(base, "subgroup", ExceptionGroup_subgroup);
    py_setdict(builtins, py_name("BaseExceptionGroup"), py_tpobject(base));

    py_Type group = tinypy_newtype("ExceptionGroup", tp_BaseExceptionGroup, builtins, NULL, false, false);
    if(group != tp_ExceptionGroup) c11__abort("ExceptionGroup: unexpected type id");
    const py_Type bases[2] = {tp_BaseExceptionGroup, tp_Exception};
    if(!tinypy_type_set_bases(tinypy_typeinfo(group), bases, 2)) c11__abort("ExceptionGroup: no MRO");
    tinypy_type_update_hooks(group);
    py_setdict(builtins, py_name("ExceptionGroup"), py_tpobject(group));
    py_bindfunc(builtins, "_eg_split", builtins_eg_split);
}

static void c11_sbuf__write_exc(c11_sbuf* self, py_Ref exc) {
    c11_sbuf__write_cstr(self, "Traceback (most recent call last):\n");
    BaseException* ud = py_touserdata(exc);

    for(int i = ud->stacktrace.length - 1; i >= 0; i--) {
        BaseExceptionFrame* frame = c11__at(BaseExceptionFrame, &ud->stacktrace, i);
        SourceData__snapshot(frame->src,
                             self,
                             frame->lineno,
                             NULL,
                             frame->name ? frame->name->data : NULL);
        c11_sbuf__write_char(self, '\n');
    }

    const char* name = py_tpname(exc->type);
    char* message = safe_stringify_exception(exc);

    c11_sbuf__write_cstr(self, name);
    c11_sbuf__write_cstr(self, ": ");
    c11_sbuf__write_cstr(self, message);

    py_free(message);

    /* add_note(): each note on its own line, after the message */
    py_Ref notes = exception_own_attr(exc, py_name("__notes__"));
    if(notes != NULL && py_islist(notes)) {
        for(int i = 0; i < py_list_len(notes); i++) {
            py_Ref note = py_list_getitem(notes, i);
            if(!py_isstr(note)) continue;
            c11_sbuf__write_char(self, '\n');
            c11_sbuf__write_sv(self, py_tosv(note));
        }
    }
}

char* safe_stringify_exception(py_Ref exc) {
    VM* vm = tinypy_current_vm;

    const char* message = "<exception str() failed>";

    py_Ref tmp = py_pushtmp();
    py_Ref old_unhandled_exc = py_pushtmp();
    *tmp = *exc;
    *old_unhandled_exc = vm->unhandled_exc;
    py_newnil(&vm->unhandled_exc);

    py_StackRef p0 = py_peek(0);
    bool ok = py_str(tmp);
    if(ok) {
        if(py_isstr(py_retval())) message = py_tostr(py_retval());
    } else {
        py_clearexc(p0);
    }

    vm->unhandled_exc = *old_unhandled_exc;
    py_shrink(2);
    return c11_strdup(message);
}

//////////////////////////////////////////////////
bool py_checkexc() {
    VM* vm = tinypy_current_vm;
    return !py_isnil(&vm->unhandled_exc);
}

bool py_matchexc(py_Type type) {
    VM* vm = tinypy_current_vm;
    if(py_isnil(&vm->unhandled_exc)) return false;
    bool ok = py_issubclass(vm->unhandled_exc.type, type);
    if(ok) vm->last_retval = vm->unhandled_exc;
    return ok;
}

void py_clearexc(py_StackRef p0) {
    VM* vm = tinypy_current_vm;
    py_newnil(&vm->unhandled_exc);
    if(p0) {
        c11__rtassert(p0 >= vm->stack.begin && p0 <= vm->stack.sp);
        vm->stack.sp = p0;
    }
}

void py_printexc() {
    char* msg = py_formatexc();
    if(!msg) return;
    tinypy_current_vm->callbacks.print(msg);
    tinypy_current_vm->callbacks.print("\n");
    py_free(msg);
}

char* py_formatexc() {
    VM* vm = tinypy_current_vm;
    if(py_isnil(&vm->unhandled_exc)) return NULL;
    char* res = formatexc_internal(&vm->unhandled_exc);
    if(py_debugger_status() == 1) py_debugger_exceptionbreakpoint(&vm->unhandled_exc);
    return res;
}

char* formatexc_internal(py_Ref exc) {
    c11__rtassert(exc != NULL);
    c11__rtassert(py_issubclass(exc->type, tp_BaseException));

    c11_sbuf ss;
    c11_sbuf__ctor(&ss);

    BaseException* ud = py_touserdata(exc);
    py_Ref inner = &ud->inner_exc;
    if(!py_isnil(&ud->cause)) {
        c11_sbuf__write_exc(&ss, &ud->cause);
        c11_sbuf__write_cstr(
            &ss,
            "\n\nThe above exception was the direct cause of the following exception:\n\n");
        c11_sbuf__write_exc(&ss, exc);
    } else if(py_isnil(inner) || ud->suppress_context) {
        c11_sbuf__write_exc(&ss, exc);
    } else {
        c11_sbuf__write_exc(&ss, inner);
        c11_sbuf__write_cstr(
            &ss,
            "\n\nDuring handling of the above exception, another exception occurred:\n\n");
        c11_sbuf__write_exc(&ss, exc);
    }

    c11_string* res = c11_sbuf__submit(&ss);
    char* dup = py_malloc(res->size + 1);
    memcpy(dup, res->data, res->size);
    dup[res->size] = '\0';
    c11_string__delete(res);
    return dup;
}

bool py_exception(py_Type type, const char* fmt, ...) {
#ifndef NDEBUG
    if(py_checkexc()) {
        const char* name = py_tpname(tinypy_current_vm->unhandled_exc.type);
        c11__abort("py_exception(): `%s` was already set!", name);
    }
#endif

    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    va_list args;
    va_start(args, fmt);
    tinypy_vsprintf(&buf, fmt, args);
    va_end(args);

    py_Ref message = py_pushtmp();
    c11_sbuf__py_submit(&buf, message);

    bool ok = py_tpcall(type, 1, message);
    if(!ok) return false;
    py_pop();

    return py_raise(py_retval());
}

bool py_raise(py_Ref exc) {
    assert(py_isinstance(exc, tp_BaseException));
    VM* vm = tinypy_current_vm;
    if(vm->top_frame) {
        py_Ref handled = Frame__handled_exception(vm->top_frame);
        if(handled && !py_isidentical(exc, handled)) {
            BaseException* ud = py_touserdata(exc);
            ud->inner_exc = *handled;
        }
    }
    assert(py_isnil(&vm->unhandled_exc));
    vm->unhandled_exc = *exc;
    return false;
}

bool KeyError(py_Ref key) {
    bool ok = py_tpcall(tp_KeyError, 1, key);
    if(!ok) return false;
    return py_raise(py_retval());
}

bool StopIteration() {
    bool ok = py_tpcall(tp_StopIteration, 0, NULL);
    if(!ok) return false;
    return py_raise(py_retval());
}

bool tinypy__raise_stopiteration() {
    if(py_isnil(py_retval())) return StopIteration();
    // carry the value, e.g. `StopIteration(<generator return value>)`
    if(!py_tpcall(tp_StopIteration, 1, py_retval())) return false;
    return py_raise(py_retval());
}
