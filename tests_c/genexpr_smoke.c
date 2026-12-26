/* Selective closures, live cell tracing and serialized generator expressions. */
#include "tinypy/tinypy.h"
#include "tinypy/interpreter/frame.h"
#include "tinypy/interpreter/generator.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/objects/codeobject.h"
#include "tinypy/objects/base.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned observed;
static void trace_capture(py_Frame* frame, enum py_TraceEvent event) {
    if(event != TRACE_EVENT_LINE || strcmp(frame->co->name->data, "captured_outer") ||
       Frame__lineno(frame) != 6) return;
    py_Ref factor = Frame__getlocal_noproxy(frame, py_name("factor"));
    assert(factor && py_isint(factor) && py_toint(factor) == 3);
    py_gc_collect();
    assert(py_isint(factor) && py_toint(factor) == 3);
    py_newint(factor, 7);
    observed++;
}

static void execute(const char* source) {
    if(!py_exec(source, "genexpr_smoke.py", EXEC_MODE, NULL)) {
        py_printexc();
        assert(false);
    }
}

int main(void) {
    py_initialize();
    execute("def captured_outer():\n"
            "    unused = [0] * 10000\n"
            "    factor = 2\n"
            "    result = (factor * x for x in [1, 2])\n"
            "    factor = 3\n"
            "    return result\n");
    py_sys_settrace(trace_capture, true);
    execute("g = captured_outer()\n");
    py_sys_settrace(NULL, true);
    assert(observed == 1);
    py_Ref generator = py_getglobal(py_name("g"));
    assert(generator && py_istype(generator, tp_generator));
    /* The frame's registers are the object's slots; the first is the callable. */
    py_TValue callable = *py_getslot(generator, TINYPY_GENERATOR_SAVED);
    assert(py_istype(&callable, tp_function));
    Function* fn = py_touserdata(&callable);
    assert(fn->closure && fn->closure->length == 1);
    assert(!NameDict__contains(fn->closure, py_name("unused")));
    assert(!NameDict__contains(fn->closure, py_name("result")));
    py_Ref cell = NameDict__try_get(fn->closure, py_name("factor"));
    assert(cell && py_istype(cell, tp_cell) && py_toint(py_getslot(cell, 0)) == 7);
    execute("assert list(g) == [7, 14]\n");

    const char* source =
        "def make_serial():\n"
        "    last = -1\n"
        "    g = ((last := v) for v in [1, 2])\n"
        "    assert next(g) == 1\n"
        "    last = 4\n"
        "    return g, lambda: last\n"
        "g, read = make_serial()\n"
        "assert list(g) == [2]\n"
        "assert read() == 2\n";
    assert(py_compile(source, "genexpr_wire.py", EXEC_MODE, true));
    int size;
    void* data = CodeObject__dumps(py_touserdata(py_retval()), &size);
    assert(data && size > 0);
    if(!py_execo(data, size, "genexpr_wire.pyc", NULL)) {
        py_printexc();
        assert(false);
    }
    py_free(data);
    py_finalize();
    puts("generator expression closures, tracing and serialization: ok");
    return 0;
}
