/* Define this before including TinyPy when linking the Windows shared library. */
#define TINYPY_USE_SHARED 1
#include "tinypy.h"
#include <stdio.h>

int main(void) {
    py_initialize();
    void* memory = py_malloc(4096);
    if(memory == NULL) {
        py_finalize();
        return 1;
    }
    void* resized = py_realloc(memory, 8192);
    if(resized == NULL) {
        py_free(memory);
        py_finalize();
        return 1;
    }
    py_free(resized);
    const char* program =
        "import JSON, math\n"
        "def twice(x):\n"
        "    return x * 2\n"
        "total = 0\n"
        "for i in range(10000):\n"
        "    total += twice(i)\n"
        "assert total == 99990000\n"
        "assert JSON.parse('{\"answer\": 42}')[\"answer\"] == 42\n"
        "assert math.sqrt(81) == 9\n";
    bool ok = py_exec(program, "<embedding>", EXEC_MODE, NULL);
    if(!ok) py_printexc();
    py_gc_collect();
    py_finalize();
    if(ok) puts("TinyPy embedding OK");
    return ok ? 0 : 1;
}
