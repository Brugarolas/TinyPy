#include "tinypy/tinypy.h"
#include "tinypy/interpreter/frame.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned lines, repeated;
static void trace_frame(py_Frame* frame, enum py_TraceEvent event) {
    if(event != TRACE_EVENT_LINE) return;
    const char* name=frame->co->name->data;
    int line=Frame__lineno(frame);
    if(!strcmp(name,"trace_lines")) {
        py_Ref x=Frame__getlocal_noproxy(frame,py_name("x"));
        assert(x);
        if(line==2) { assert(py_isnil(x)); lines|=1; }
        else if(line==3) { assert(py_isint(x)&&py_toint(x)==1); lines|=2; }
        else if(line==4) { assert(py_isint(x)&&py_toint(x)==1); lines|=4; }
        else if(line==5) { assert(py_isint(x)&&py_toint(x)==3); lines|=8; }
        else assert(false);
    } else if(!strcmp(name,"trace_repeated") && line==8) {
        py_Ref x=Frame__getlocal_noproxy(frame,py_name("x"));
        assert(x);
        if(repeated==0) assert(py_isnil(x));
        else if(repeated==1) assert(py_isint(x)&&py_toint(x)==1);
        else if(repeated==2) assert(py_isint(x)&&py_toint(x)==2);
        else if(repeated==3) assert(py_isint(x)&&py_toint(x)==3);
        else assert(false);
        ++repeated;
        if(repeated<4) py_sys_settrace(trace_frame,true);
    } else if(!strcmp(name,"trace_truth") && line==15) {
        py_Ref x=Frame__getlocal_noproxy(frame,py_name("x"));
        assert(x && py_isint(x));
        py_newint(x,0);
    }
}
static void execute(const char* source) {
    if(!py_exec(source,"hir_frame_trace_smoke.py",EXEC_MODE,NULL)) { py_printexc(); assert(false); }
}
int main(void) {
    py_initialize();
    execute("def trace_lines():\n"   /* 1 */
            "    x = 1\n"
            "    y = 2\n"
            "    x = 3\n"
            "    return x, y\n"
            "\n"
            "def trace_repeated():\n" /* 7 */
            "    x = 1; x = 2; x = 3; return x\n"
            "\n"
            "def trace_truth(flag):\n" /* 10 */
            "    if flag:\n"
            "        x = 1\n"
            "    else:\n"
            "        x = 2\n"
            "    return not x\n"
            "assert trace_lines() == (3, 2)\n"
            "assert trace_repeated() == 3\n"
            "assert trace_truth(True) is False\n");
    py_sys_settrace(trace_frame,true);
    execute("assert trace_lines() == (3, 2)\n"
            "assert trace_repeated() == 3\n"
            "assert trace_truth(True) is True\n"
            "assert trace_truth(False) is True\n");
    py_sys_settrace(NULL,true);
    assert(lines==15 && repeated==4);
    execute("assert trace_truth(True) is False\n");
    py_finalize();
    puts("HIR frame DSE trace replay: ok");
    return 0;
}
