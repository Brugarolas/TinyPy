/* Shutdown must run Python before destroying native/JIT/type resources. */
#include "tinypy/tinypy.h"
#include "tinypy/objects/codeobject.h"
#include <assert.h>
#include <stdio.h>

static int finalized;

static bool record(int argc, py_Ref argv) {
    assert(argc == 1 && py_isint(argv));
    finalized += (int)py_toint(argv);
    py_newnone(py_retval());
    return true;
}

static void execute(const char* source) {
    if(!py_exec(source, "python_finalizers_smoke.py", EXEC_MODE, NULL)) {
        py_printexc();
        assert(false);
    }
}

int main(void) {
    py_initialize();
    for(int round = 0; round < 2; round++) {
        py_bindfunc(py_getmodule("__main__"), "record", record);
        execute("import gc\n"
                "class Resource:\n"
                "    def __init__(self, value):\n"
                "        self.value = value\n"
                "    def __del__(self):\n"
                "        scratch = [i for i in range(100)]\n"
                "        record(self.value + len(scratch) - 100)\n"
                "def drop():\n"
                "    obj = Resource(1)\n"
                "drop()\n"
                "gc.collect()\n"
                "gc.collect()\n"
                "live = Resource(10)\n");
        assert(finalized == round * 11 + 1);
        const char* source =
            "class Number:\n"
            "    def __iadd__(self, value):\n"
            "        return value + 100\n"
            "    def __add__(self, value):\n"
            "        return -1\n"
            "n = Number()\n"
            "n += 3\n"
            "assert n == 103\n";
        assert(py_compile(source, "inplace_wire.py", EXEC_MODE, true));
        int size;
        void* data = CodeObject__dumps(py_touserdata(py_retval()), &size);
        assert(data && size > 0);
        if(!py_execo(data, size, "inplace_wire.pyc", NULL)) {
            py_printexc();
            assert(false);
        }
        py_free(data);
        if(round == 0) py_resetvm();
        else py_finalize();
        assert(finalized == (round + 1) * 11);
    }
    puts("Python finalization and shutdown: ok");
    return 0;
}
