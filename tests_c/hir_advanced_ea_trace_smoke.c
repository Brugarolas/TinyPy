#include "tinypy/tinypy.h"
#include "tinypy/interpreter/frame.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/compiler/hir_ea.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned observed;
static void trace_frame(py_Frame* frame, enum py_TraceEvent event) {
    if(event != TRACE_EVENT_LINE) return;
    int line=Frame__lineno(frame);
    const char* name=frame->co->name->data;
    if((!strcmp(name,"ea_local") && line==3) ||
       (!strcmp(name,"ea_branch") && (line==10 || line==11))) {
        py_Ref obj=Frame__getlocal_noproxy(frame,py_name("obj"));
        assert(obj && py_istype(obj,tp_list));
        py_Ref replacement=py_getglobal(py_name("replacement"));
        assert(replacement);
        *obj=*replacement;
        ++observed;
        /* Checked dispatch must remain conservative even if tracing is disabled. */
        py_sys_settrace(NULL,true);
    }
}
static void execute(const char* source) {
    if(!py_exec(source,"hir_advanced_ea_trace_smoke.py",EXEC_MODE,NULL)) { py_printexc(); assert(false); }
}
static size_t count_calls(const char* name, bool branch, bool escape) {
    py_Ref fn=py_getglobal(py_name(name));
    assert(fn);
    size_t before=tinypy_current_vm->heap.objects_since_gc;
    for(unsigned i=0;i<1000;++i) {
        py_push(fn); py_pushnil();
        if(branch) { if(escape) py_pushnone(); else py_newbool(py_pushtmp(),false); }
        py_newint(py_pushtmp(),10); py_newint(py_pushtmp(),20);
        assert(py_vectorcall(branch?3:2,0));
        if(escape) assert(py_istype(py_retval(),tp_list));
        else assert(py_isint(py_retval()) && py_toint(py_retval())==10);
    }
    return tinypy_current_vm->heap.objects_since_gc-before;
}
int main(void) {
    py_initialize();
    execute("def ea_local(a, b):\n"
            "    obj = [a, b]\n"
            "    x, y = obj\n"
            "    return x\n"
            "\n"
            "def ea_branch(flag, a, b):\n"
            "    obj = [a, b]\n"
            "    if flag is None:\n"
            "        pass\n"
            "        return obj\n"
            "    x, y = obj\n"
            "    return x\n"
            "replacement = [31, 32]\n"
            "assert ea_local(10,20) == 10\n"
            "assert ea_branch(False,10,20) == 10\n"
            "assert ea_branch(None,10,20) == [10,20]\n");
    py_sys_settrace(trace_frame,true);
    execute("assert ea_local(10,20) == 31\n");
    py_sys_settrace(trace_frame,true);
    execute("assert ea_branch(False,10,20) == 31\n");
    py_sys_settrace(trace_frame,true);
    execute("assert ea_branch(None,10,20) is replacement\n");
    py_sys_settrace(NULL,true);
    assert(observed==3);
    execute("replacement = [31]\n");
    py_sys_settrace(trace_frame,true);
    execute("caught = False\n"
            "try:\n"
            "    ea_branch(False,10,20)\n"
            "except ValueError:\n"
            "    caught = True\n"
            "assert caught\n");
    py_sys_settrace(NULL,true);
    assert(observed==4);
    py_gc_collect();
    tinypy_current_vm->heap.gc_enabled=false;
    size_t local=count_calls("ea_local",false,false);
    size_t scalar=count_calls("ea_branch",true,false);
    size_t escaping=count_calls("ea_branch",true,true);
    tinypy_current_vm->heap.gc_enabled=true;
    printf("HIR advanced EA: trace ok, allocations/1000 calls: local=%zu partial=%zu escaping=%zu\n",local,scalar,escaping);
    assert(escaping==1000);
#if TINYPY_HIR_LOCAL_EA && TINYPY_HIR_ADVANCED_EA && TINYPY_HIR_GLOBAL_EA && TINYPY_ENABLE_HIR && TINYPY_HIR_DIRECT_LOWER && !TINYPY_ENABLE_WATCHDOG
    assert(local==0 && scalar==0);
#endif
    py_finalize();
    return 0;
}
