#pragma once

#include "tinypy/objects/sourcedata.h"
#include "tinypy/objects/base.h"

typedef struct BaseExceptionFrame {
    SourceData_ src;
    int lineno;
    c11_string* name;
    py_TValue locals;   // for debugger only
    py_TValue globals;  // for debugger only
} BaseExceptionFrame;

typedef struct BaseException {
    /* The constructor's arguments: nil for none, the argument itself for one
     * (what C code raises with, and what StopIteration carries), a tuple of
     * them when `args_many`. */
    py_TValue args;
    py_TValue inner_exc; /* __context__: the exception being handled when this one was raised */
    py_TValue cause;     /* __cause__: set by `raise ... from`, else nil */
    /* Attributes stored on an instance of a builtin exception type, which has
     * no namespace of its own (`err.code = 3`, `add_note`): nil until the
     * first store, then a hidden object holding them. Instances of classes
     * written in Python keep theirs in the object's namespace instead. */
    py_TValue attrs;
    c11_vector /*T=BaseExceptionFrame*/ stacktrace;
    /* The last entry came from an outlined module loop: its caller's entry is the same frame. */
    bool skip_caller_frame;
    bool args_many;
    bool suppress_context; /* `raise ... from`: the traceback shows the cause, not the context */
} BaseException;

/* `raise exc from cause`, as the hidden builtin the compiler calls: returns
 * the exception instance with its cause set. */
bool tinypy_exception_raise_from(int argc, py_Ref argv);

/*
 * The attributes of an exception instance without a namespace (see `attrs`).
 * Attribute access reaches them last, so they never shadow what the type
 * defines. `tinypy_exception_attr` is NULL when the instance has no such name.
 */
py_Ref tinypy_exception_attr(py_Ref exc, py_Name name);
void tinypy_exception_setattr(py_Ref exc, py_Name name, py_Ref value);
bool tinypy_exception_delattr(py_Ref exc, py_Name name);

/*
 * A `traceback` object: one frame of an exception's stack trace, copied from
 * it when `__traceback__` is read. Slot 0 is `tb_next` (the frame it called,
 * or None), slot 1 the function's name (None at module level). Its `tb_frame`
 * and that one's `f_code` are views of the same record.
 */
typedef struct Traceback {
    SourceData_ src;
    int lineno;
} Traceback;

/* `exc.__traceback__` into py_retval(): the outermost frame, or None. */
bool tinypy_exception_traceback(int argc, py_Ref argv);
/* Write one traceback entry as the interpreter prints it (no final newline). */
void tinypy_traceback_write(py_Ref tb, c11_sbuf* out);

char* safe_stringify_exception(py_Ref exc);
char* formatexc_internal(py_Ref exc);