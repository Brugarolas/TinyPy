#include "tinypy/tinypy.h"
#include "tinypy/interpreter/frame.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned line_events;
static void trace_hir(py_Frame* frame, enum py_TraceEvent event) {
    if(event != TRACE_EVENT_LINE || strcmp(frame->co->name->data, "probe_hir_trace")) return;
    int line = Frame__lineno(frame);
    py_Ref x = Frame__getlocal_noproxy(frame, py_name("x"));
    assert(x != NULL);
    if(line == 2) { assert(py_isnil(x)); line_events |= 1u; }
    else if(line == 3) { assert(py_isint(x) && py_toint(x) == 1); line_events |= 2u; }
    else if(line == 4) { assert(py_isint(x) && py_toint(x) == 3); line_events |= 4u; }
    else assert(false);
}

static void execute(const char* source) {
    if(!py_exec(source, "hir_trace_smoke.py", EXEC_MODE, NULL)) {
        py_printexc();
        assert(false);
    }
}

int main(void) {
    py_initialize();
    execute("def probe_hir_trace():\n"
            "    x = 1\n"
            "    x = 2; x = 3\n"
            "    return not (1 if True else 0)\n"
            "assert probe_hir_trace() is False\n");
    /* The function is already lowered. Trace activation must not require
     * rebuilding code, and the next line must see the final binding. */
    py_sys_settrace(trace_hir, true);
    execute("assert probe_hir_trace() is False\n");
    py_sys_settrace(NULL, true);
    assert(line_events == 7u);
    py_finalize();
    puts("HIR trace smoke: ok");
    return 0;
}
