#include "tinypy/tinypy.h"
#include "tinypy/interpreter/frame.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned events;
static void mutate_local(py_Frame* frame, enum py_TraceEvent event) {
    if(event != TRACE_EVENT_LINE || strcmp(frame->co->name->data,"probe_hir_local")) return;
    if(Frame__lineno(frame) != 2) return;
    py_Ref x = Frame__getlocal_noproxy(frame,py_name("x"));
    assert(x);
    if(events++ == 0) {
        /* Force a second callback on the same line after the assignment. */
        assert(py_isnil(x));
        py_sys_settrace(mutate_local,true);
    } else if(events == 2) {
        assert(py_isint(x) && py_toint(x) == 1);
        py_newint(x,0);
    }
}

static void execute(const char* source) {
    if(!py_exec(source,"hir_local_trace_smoke.py",EXEC_MODE,NULL)) {
        py_printexc();
        assert(false);
    }
}

int main(void) {
    py_initialize();
    execute("def probe_hir_local():\n"
            "    x = 1; return not x\n"
            "assert probe_hir_local() is False\n");
    py_sys_settrace(mutate_local,true);
    execute("assert probe_hir_local() is True\n");
    py_sys_settrace(NULL,true);
    assert(events == 2);
    execute("assert probe_hir_local() is False\n");
    py_finalize();
    puts("HIR local trace fallback: ok");
    return 0;
}
