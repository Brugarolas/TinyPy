/* Finalizers preserve pending returns under tracing; serialized code keeps
 * finally handler targets and the runtime bare-raise operation. */
#include "tinypy/tinypy.h"
#include "tinypy/interpreter/frame.h"
#include "tinypy/objects/codeobject.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned observed;
static void trace_finally(py_Frame* frame, enum py_TraceEvent event) {
    if(event != TRACE_EVENT_LINE || strcmp(frame->co->name->data, "traced_finally") ||
       Frame__lineno(frame) != 8) return;
    py_Ref value = Frame__getlocal_noproxy(frame, py_name("value"));
    assert(value && py_isint(value));
    py_newint(value, 99);
    observed++;
}

static void execute(const char* source) {
    if(!py_exec(source, "finally_smoke.py", EXEC_MODE, NULL)) {
        py_printexc();
        assert(false);
    }
}

int main(void) {
    py_initialize();
    execute("def traced_finally(log, fail):\n"
            "    value = 7\n"
            "    try:\n"
            "        if fail:\n"
            "            raise pending\n"
            "        return value\n"
            "    finally:\n"
            "        log.append(value)\n"
            "pending = ValueError('pending')\n");
    py_sys_settrace(trace_finally, true);
    execute("log = []\n"
            "assert traced_finally(log, False) == 7\n"
            "assert log == [99]\n"
            "try:\n"
            "    traced_finally(log, True)\n"
            "except ValueError as exc:\n"
            "    assert exc is pending\n"
            "assert log == [99, 99]\n");
    py_sys_settrace(NULL, true);
    assert(observed == 2);

    const char* source =
        "def roundtrip_finally(log, fail):\n"
        "    try:\n"
        "        if fail:\n"
        "            raise ValueError('wire')\n"
        "        return [7]\n"
        "    finally:\n"
        "        log.append('finally')\n"
        "        if fail:\n"
        "            raise\n"
        "log = []\n"
        "assert roundtrip_finally(log, False) == [7]\n"
        "try:\n"
        "    roundtrip_finally(log, True)\n"
        "except ValueError as exc:\n"
        "    assert str(exc) == 'wire'\n"
        "assert log == ['finally', 'finally']\n";
    assert(py_compile(source, "finally_wire.py", EXEC_MODE, true));
    int size;
    void* data = CodeObject__dumps(py_touserdata(py_retval()), &size);
    assert(data && size > 0);
    if(!py_execo(data, size, "finally_wire.pyc", NULL)) {
        py_printexc();
        assert(false);
    }
    py_free(data);
    py_finalize();
    puts("finally tracing and code serialization: ok");
    return 0;
}
