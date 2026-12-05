#include "tinypy/tinypy.h"
#include "tinypy/interpreter/frame.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static int pushes, pops, lines;

static void trace_call(py_Frame* frame, enum py_TraceEvent event) {
    if(strncmp(frame->co->name->data, "probe_", 6) != 0) return;
    if(event == TRACE_EVENT_PUSH) pushes++;
    if(event == TRACE_EVENT_POP) pops++;
    if(event == TRACE_EVENT_LINE) lines++;
}

static void execute(const char* source) {
    if(!py_exec(source, "call_trace_smoke.py", EXEC_MODE, NULL)) {
        py_printexc();
        assert(false);
    }
}

int main(void) {
    py_initialize();
    execute("def probe_arg(x):\n    return x\n"
            "def probe_none(x):\n    pass\n"
            "def probe_const(x):\n    return 'constant'\n"
            "def exercise():\n"
            "    for i in range(40):\n"
            "        assert probe_arg(i) == i\n"
            "        assert probe_none(i) is None\n"
            "        assert probe_const(i) == 'constant'\n"
            "exercise()\n");
    /* Warm call caches first, then turn on tracing without rebuilding them. */
    py_sys_settrace(trace_call, true);
    execute("exercise()\n");
    py_sys_settrace(NULL, true);
    assert(pushes == 120 && pops == 120 && lines >= 80);
    execute("exercise()\n");
    assert(pushes == 120 && pops == 120);
    py_finalize();
    puts("call trace smoke: ok");
    return 0;
}
