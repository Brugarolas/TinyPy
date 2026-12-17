/* Exercise optimized exception paths after tracing is enabled on live code. */
#include "tinypy/tinypy.h"
#include "tinypy/interpreter/frame.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned observed;
static void trace_exception(py_Frame* frame, enum py_TraceEvent event) {
    if(event != TRACE_EVENT_LINE) return;
    int line=Frame__lineno(frame);
    const char* name=frame->co->name->data;
    if(!strcmp(name,"trace_guarded")) {
        if(line==4 && !(observed&1u)) {
            py_Ref flag=Frame__getlocal_noproxy(frame,py_name("flag"));
            assert(flag && py_isbool(flag));
            py_newbool(flag,true);
            observed|=1u;
            /* Reset line tracking once, without changing the trace callback. */
            py_sys_settrace(trace_exception,true);
        } else if(line==9) {
            py_Ref x=Frame__getlocal_noproxy(frame,py_name("x"));
            assert(x && py_isint(x) && py_toint(x)==3);
            py_newint(x,77);
            observed|=2u;
        }
    } else if(!strcmp(name,"trace_suspended") && line==15) {
        py_Ref value=Frame__getlocal_noproxy(frame,py_name("value"));
        assert(value && py_isint(value));
        py_newint(value,99);
        observed|=4u;
    }
}

static void execute(const char* source) {
    if(!py_exec(source,"hir_exception_trace_smoke.py",EXEC_MODE,NULL)) {
        py_printexc();
        assert(false);
    }
}

int main(void) {
    py_initialize();
    execute("def trace_guarded(flag):\n" /* 1 */
            "    x = 1\n"
            "    try:\n"
            "        if flag:\n"
            "            raise ValueError('taken')\n"
            "        return not 0, x\n"
            "    except ValueError:\n"
            "        x = 3\n"
            "        return not 1, x\n"
            "\n"
            "def trace_suspended(value):\n" /* 11 */
            "    try:\n"
            "        yield value, (yield 17), not 0\n"
            "    except ValueError:\n"
            "        yield value, not 1\n"
            "assert trace_guarded(False) == (True, 1)\n"
            "g = trace_suspended(7)\n"
            "assert next(g) == 17\n");
    py_sys_settrace(trace_exception,true);
    execute("assert trace_guarded(False) == (False, 77)\n"
            "assert g.throw(ValueError('injected')) == (99, False)\n"
            "g.close()\n");
    py_sys_settrace(NULL,true);
    assert(observed==7u);
    execute("assert trace_guarded(False) == (True, 1)\n");
    py_finalize();
    puts("HIR exceptional tracing and suspended frame recovery: ok");
    return 0;
}
