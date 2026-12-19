#include "tinypy/interpreter/types.h"
#include "tinypy/interpreter/vm.h"

#include <assert.h>
#include <stdio.h>

static void exec(const char* source) {
    if(!py_exec(source, "list_storage_smoke.py", EXEC_MODE, NULL)) {
        py_printexc();
        assert(false);
    }
}

static py_Ref global(const char* name) {
    py_Ref value = py_getglobal(py_name(name));
    assert(value != NULL && value->type == tp_list);
    return value;
}

static void storage(const char* name, py_Type type, int width) {
    List* list = py_touserdata(global(name));
    assert(list->item_type == type && list->elem_size == width);
}

int main(void) {
    py_initialize();
    exec(
        "flags = [False] * 10000\n"
        "ints = list(range(100))\n"
        "floats = [1.0, -0.0, 3.5]\n"
        "mixed = [1, True, 2.0]\n"
        "assert flags[9999] is False and ints[-1] == 99\n"
        "assert sum(ints) == 4950 and tuple(floats) == (1.0, -0.0, 3.5)\n"
        "copy = ints.copy()\n"
        "copy.extend(copy)\n"
        "copy.reverse()\n"
        "copy.sort()\n"
        "del copy[100:]\n"
        "ints.append(100)\n"
        "floats.insert(0, 2.0)\n"
        "flags[1] = True\n");
    storage("flags", tp_bool, 1);
    storage("ints", tp_int, 8);
    storage("floats", tp_float, 8);
    storage("copy", tp_int, 8);
    storage("mixed", 0, sizeof(py_TValue));
    assert(((List*)py_touserdata(global("flags")))->capacity == 10000);

    exec(
        "import gc\n"
        "gc.collect()\n"
        "flags.append([])\n"
        "ints[0] = 0.5\n"
        "floats.extend([True])\n"
        "gc.collect_minor()\n"
        "assert flags[1] is True and flags[-1] == []\n"
        "assert type(ints[0]) is float and type(ints[1]) is int\n"
        "assert floats[-1] is True\n");
    storage("flags", 0, sizeof(py_TValue));
    storage("ints", 0, sizeof(py_TValue));
    storage("floats", 0, sizeof(py_TValue));

    /* A pointer exposed after promotion must keep tracing subsequent raw
     * writes too, even when no further C-API accessor runs. */
    py_gc_collect();
    py_Ref ref = global("copy");
    py_ItemRef data = py_list_data(ref);
    storage("copy", 0, sizeof(py_TValue));
    py_newlist(&data[0]);
    ManagedHeap__collect_minor(&tinypy_current_vm->heap);
    py_TValue number;
    py_newint(&number, 42);
    py_list_append(&data[0], &number);
    py_newlist(&data[1]);
    ManagedHeap__collect_minor(&tinypy_current_vm->heap);
    assert(py_list_len(&data[0]) == 1 && py_list_len(&data[1]) == 0);
    exec("copy.clear()\ncopy.append(1)\nassert copy == [1]\n");
    storage("copy", 0, sizeof(py_TValue));

    /* A destination alias of its source range must not overwrite an input. */
    py_TValue values[3];
    for(int i = 0; i < 3; i++)
        py_newint(&values[i], i + 10);
    tinypy_list_from_values(&values[0], values, 3);
    py_TValue item;
    tinypy_list_read(&values[0], 0, &item);
    assert(py_toint(&item) == 10);
    tinypy_list_read(&values[0], 2, &item);
    assert(py_toint(&item) == 12);
    py_finalize();
    puts("list storage smoke: ok");
    return 0;
}
