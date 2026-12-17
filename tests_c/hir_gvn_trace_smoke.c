#include "tinypy/tinypy.h"
#include "tinypy/interpreter/frame.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned loop_events, gvn_events;
static void mutate_local(py_Frame* frame, enum py_TraceEvent event) {
    if(event != TRACE_EVENT_LINE) return;
    const char* name=frame->co->name->data;
    if(!strcmp(name,"probe_hir_licm") && Frame__lineno(frame)==4) {
        py_Ref x=Frame__getlocal_noproxy(frame,py_name("x"));
        assert(x && py_isint(x));
        if(loop_events++==0) py_newint(x,10);
    } else if(!strcmp(name,"probe_hir_gvn") && Frame__lineno(frame)==8) {
        py_Ref x=Frame__getlocal_noproxy(frame,py_name("x"));
        assert(x && py_isint(x));
        ++gvn_events;
        py_newint(x,17);
    }
}
static void execute(const char* source) {
    if(!py_exec(source,"hir_gvn_trace_smoke.py",EXEC_MODE,NULL)) {
        py_printexc();
        assert(false);
    }
}
int main(void) {
    py_initialize();
    execute("def probe_hir_licm(n):\n"
            "    x = 0\n"
            "    for i in range(n):\n"
            "        x = x + 1000\n"
            "        x = x + 1000\n"
            "    return x\n"
            "def probe_hir_gvn(x):\n"
            "    return (1000, x + 1000)\n"
            "assert probe_hir_licm(3) == 6000\n"
            "assert probe_hir_gvn(7) == (1000, 1007)\n");
    py_sys_settrace(mutate_local,true);
    execute("assert probe_hir_licm(3) == 6010\n"
            "assert probe_hir_gvn(7) == (1000, 1017)\n");
    py_sys_settrace(NULL,true);
    assert(loop_events==3 && gvn_events==1);
    py_finalize();
    puts("HIR GVN/LICM tracing: ok");
    return 0;
}
