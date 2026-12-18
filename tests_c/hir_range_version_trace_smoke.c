/*
 * Range loop versioning (hir_version.h) against tracing: a call inside the
 * fast copy enables tracing, and the trace callback rewrites a local that
 * holds a constant. The frame enters slow mode when the call returns, so
 * from then on every line event may rebind any local and SCCP must drop
 * local facts at line boundaries. A frame traced from its entry must run the
 * generic copy. A tuple kept in registers (scalar banks) is materialized
 * before a call that enables tracing.
 */
#include "tinypy/tinypy.h"
#include "tinypy/interpreter/frame.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned rewrites, tuples, peeks;

/* Scalar banks (hir_ea.c): once a call enabled tracing, `p` must be the real
 * tuple, materialized before the call. */
static void check_tuple(py_Frame* frame) {
    if(Frame__lineno(frame) != 7) return;
    py_Ref p = Frame__getlocal_noproxy(frame, py_name("p"));
    py_Ref i = Frame__getlocal_noproxy(frame, py_name("i"));
    assert(p && i && py_istuple(p) && py_isint(i) && py_tuple_len(p) == 2);
    assert(py_toint(py_tuple_getitem(p, 0)) == py_toint(i));
    assert(py_toint(py_tuple_getitem(p, 1)) == py_toint(i) + 1);
    ++tuples;
}

static void rewrite_k(py_Frame* frame, enum py_TraceEvent event) {
    if(event != TRACE_EVENT_LINE) return;
    if(!strcmp(frame->co->name->data, "probe_tuple")) {
        check_tuple(frame);
        return;
    }
    if(strcmp(frame->co->name->data, "probe_range")) return;
    if(Frame__lineno(frame) != 6 || rewrites) return;
    py_Ref k = Frame__getlocal_noproxy(frame, py_name("k"));
    assert(k && py_isint(k) && py_toint(k) == 5);
    py_newint(k, 100);
    ++rewrites;
}

/* peek(x): native code inspects its caller (still the top frame) while the
 * caller's p is a scalar bank: it must see the real tuple, and when x == 2 it
 * rebinds p, which the caller must then use. */
static bool peek(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_Frame* frame = py_inspect_currentframe();
    py_Ref p = Frame__getlocal_noproxy(frame, py_name("p"));
    py_Ref i = Frame__getlocal_noproxy(frame, py_name("i"));
    assert(p && i && py_istuple(p) && py_isint(i) && py_tuple_len(p) == 2);
    assert(py_toint(py_tuple_getitem(p, 0)) == py_toint(i));
    assert(py_toint(py_tuple_getitem(p, 1)) == py_toint(i) + 1);
    ++peeks;
    if(py_toint(py_arg(0)) == 2) {
        py_TValue* items = py_newtuple(p, 2);
        py_newint(&items[0], 100);
        py_newint(&items[1], 200);
    }
    py_newnone(py_retval());
    return true;
}

/* enable(x): turns tracing on when x == 1. */
static bool enable(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(py_isint(py_arg(0)) && py_toint(py_arg(0)) == 1) py_sys_settrace(rewrite_k, true);
    py_newnone(py_retval());
    return true;
}

static void execute(const char* source) {
    if(!py_exec(source, "hir_range_version_trace_smoke.py", EXEC_MODE, NULL)) {
        py_printexc();
        assert(false);
    }
}

int main(void) {
    py_initialize();
    py_bindfunc(py_getmodule("__main__"), "enable", enable);
    py_bindfunc(py_getmodule("__main__"), "peek", peek);
    /* k = 5 is a constant fact assigned after the call: once the call has
     * enabled tracing, the line event before line 6 may rebind it. */
    execute("def probe_range(n, base):\n"   /* line 1 */
            "    t = 0\n"                   /* line 2 */
            "    for i in range(n):\n"      /* line 3 */
            "        enable(i + base)\n"    /* line 4 */
            "        k = 5\n"               /* line 5 */
            "        t = t + k * 2\n"       /* line 6 */
            "    return t\n"
            "assert probe_range(4, 10) == 40\n");

    /* The call in the second iteration enables tracing: k = 100 once. */
    execute("assert probe_range(4, 0) == 230\n");
    py_sys_settrace(NULL, true);
    assert(rewrites == 1);

    /* Traced from entry: the guards fail and the generic copy sees the
     * rewrite at the first line-6 event. */
    rewrites = 0;
    py_sys_settrace(rewrite_k, true);
    execute("assert probe_range(4, 10) == 230\n");
    py_sys_settrace(NULL, true);
    assert(rewrites == 1);

    /* Untraced again: the fast copy. */
    execute("assert probe_range(4, 10) == 40\n");

    /* p lives in registers until the call on the exit path materializes it. */
    execute("def probe_tuple(n, stop):\n"      /* line 1 */
            "    t = 0\n"                      /* line 2 */
            "    for i in range(n):\n"         /* line 3 */
            "        p = (i, i + 1)\n"         /* line 4 */
            "        if i == stop:\n"          /* line 5 */
            "            enable(1)\n"          /* line 6 */
            "            return t + p[0] + p[1]\n" /* line 7 */
            "        t = t + p[0] + p[1]\n"    /* line 8 */
            "    return t\n"
            "assert probe_tuple(4, 9) == 16\n"
            "assert probe_tuple(4, 2) == 9\n");
    py_sys_settrace(NULL, true);
    assert(tuples == 1);

    /* p stays a scalar bank across the call; peek sees and rebinds it. */
    execute("def probe_peek(n):\n"
            "    t = 0\n"
            "    for i in range(n):\n"
            "        p = (i, i + 1)\n"
            "        peek(i)\n"
            "        t = t + p[0] + p[1]\n"
            "    return t\n"
            "assert probe_peek(4) == 1 + 3 + 300 + 7\n"
            "assert probe_peek(2) == 1 + 3\n");
    assert(peeks == 6);
    py_finalize();
    puts("HIR range versioning trace: ok");
    return 0;
}
