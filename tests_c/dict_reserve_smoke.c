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
    assert(dict("one")->room == 1);
    assert(dict("two")->room == 2 && !dict("two")->joined);
    assert(dict("three")->room == 3);
    assert(dict("four")->room == 4 && !dict("four")->joined);
    assert(dict("duplicate")->length == 1 && dict("duplicate")->room == 2);
    assert(dict("empty")->room == 0);
    /* A dict filled by stores: one entry for its first key (it had four
     * until the storage of small dicts was given its shapes), a block with
     * its index and four entries from the second, buffers of its own from
     * the fifth. */
    assert(dict("dynamic")->room == 1 && !dict("dynamic")->joined);
    assert(dict("comprehension")->room == 1);
    assert(dict("pair")->room == 4 && dict("pair")->joined && dict("pair")->index_bits == 4);
    assert(dict("quad")->room == 4 && dict("quad")->joined);
    assert(dict("five")->room == 8 && !dict("five")->joined && dict("five")->index_bits == 4);
    /* Its only key deleted: the entry stays, deleted, and the buffer full. */
    assert(dict("gone")->length == 0 && dict("gone")->room == 1 && dict("gone")->used == 1);

    /* A reservation on a dict that owns nothing is a note: the first key
     * takes the buffer, with hashes or without by what it is. A smaller one
     * after it changes nothing; a dict of ints keeps no hashes, one with any
     * other key does. */
    assert(!dict("one")->hashed && !dict("two")->hashed && !dict("pair")->hashed && !dict("five")->hashed);
    py_Ref empty = py_getglobal(py_name("empty"));
    tinypy_dict_reserve(empty, 2);
    assert(dict("empty")->room == 0 && dict("empty")->planned == 2);
    tinypy_dict_reserve(empty, 1);
    assert(dict("empty")->room == 0 && dict("empty")->planned == 2);
    exec("empty['k'] = []\n"
         "texts = {'a': 1, 'b': 2, 'c': 3}\n"
         "mixed = {1: 1, 2: 2, 3: 3}\n"
         "mixed['late'] = 4\n"
         "word = {}\n"
         "word['w'] = 1\n");
    assert(dict("empty")->room == 2 && dict("empty")->planned == 0 && dict("empty")->hashed && dict("empty")->length == 1);
    assert(dict("texts")->room == 3 && dict("texts")->hashed && !dict("texts")->joined);
    assert(dict("mixed")->hashed && dict("mixed")->length == 4);
    assert(dict("word")->room == 1 && dict("word")->hashed);
    exec("assert list(empty) == ['k'] and texts == {'a': 1, 'b': 2, 'c': 3} and mixed == {1: 1, 2: 2, 3: 3, 'late': 4}\n"
         "assert mixed[2] == 2 and mixed['late'] == 4 and 'a' not in mixed and 4 not in mixed\n"
         "del empty['k']\n");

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
