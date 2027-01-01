#include "tinypy/interpreter/types.h"
#include "tinypy/tinypy.h"

#include <assert.h>
#include <stdio.h>

static void exec(const char* source) {
    if(!py_exec(source, "dict_reserve_smoke.py", EXEC_MODE, NULL)) {
        py_printexc();
        assert(false);
    }
}

static Dict* dict(const char* name) {
    py_Ref value = py_getglobal(py_name(name));
    assert(value != NULL && value->type == tp_dict);
    return py_touserdata(value);
}

int main(void) {
    py_initialize();
    exec("one = {0: []}\n"
         "two = {0: [], 1: []}\n"
         "three = {0: [], 1: [], 2: []}\n"
         "four = {0: [], 1: [], 2: [], 3: []}\n"
         "duplicate = {0: [], 0: []}\n"
         "empty = {}\n"
         "dynamic = {}\n"
         "dynamic[0] = []\n"
         "comprehension = {i: [] for i in range(1)}\n"
         "pair = {}\n"
         "pair[0] = []\n"
         "pair[1] = []\n"
         "quad = {i: [] for i in range(4)}\n"
         "five = {i: [] for i in range(5)}\n"
         "gone = {}\n"
         "gone[0] = []\n"
         "del gone[0]\n");

    /* A literal has the entries of its pair count, and an index of its own
     * from two pairs on. */
    assert(dict("one")->entries.capacity == 1);
    assert(dict("two")->entries.capacity == 2 && !dict("two")->joined);
    assert(dict("three")->entries.capacity == 3);
    assert(dict("four")->entries.capacity == 4 && !dict("four")->joined);
    assert(dict("duplicate")->length == 1 && dict("duplicate")->entries.capacity == 2);
    assert(dict("empty")->entries.capacity == 0);
    /* A dict filled by stores: one entry for its first key (it had four
     * until the storage of small dicts was given its shapes), a block with
     * its index and four entries from the second, buffers of its own from
     * the fifth. */
    assert(dict("dynamic")->entries.capacity == 1 && !dict("dynamic")->joined);
    assert(dict("comprehension")->entries.capacity == 1);
    assert(dict("pair")->entries.capacity == 4 && dict("pair")->joined && dict("pair")->capacity == 16);
    assert(dict("quad")->entries.capacity == 4 && dict("quad")->joined);
    assert(dict("five")->entries.capacity == 8 && !dict("five")->joined && dict("five")->capacity == 16);
    /* Its only key deleted: the entry stays, deleted, and the buffer full. */
    assert(dict("gone")->length == 0 && dict("gone")->entries.capacity == 1 && dict("gone")->entries.length == 1);

    /* Repeated reservation neither shrinks nor rounds a small known size. */
    py_Ref empty = py_getglobal(py_name("empty"));
    tinypy_dict_reserve(empty, 2);
    tinypy_dict_reserve(empty, 1);
    assert(dict("empty")->entries.capacity == 2);

    /* Small reserved buffers must grow safely, preserving order and GC edges. */
    py_gc_collect();
    exec("import gc\n"
         "for d in [one, two, three, four, duplicate, empty, dynamic, comprehension, pair, quad, five, gone]:\n"
         "    for i in range(64):\n"
         "        d[i] = [i]\n"
         "    gc.collect()\n"
         "    assert list(d) == list(range(64))\n"
         "    for i in range(64):\n"
         "        assert d[i] == [i]\n"
         "    for i in range(64):\n"
         "        del d[i]\n"
         "    assert len(d) == 0\n"
         "    d[99] = [99]\n"
         "    gc.collect()\n"
         "    assert list(d.items()) == [(99, [99])]\n");
    py_finalize();
    puts("dict reserve smoke: ok");
    return 0;
}
