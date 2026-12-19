#include "tinypy/objects/namedict.h"
#include "tinypy/tinypy.h"
#include <assert.h>
#include <stdio.h>

/* NameDict's version changes on every mutation that can move or remove a
 * cached slot (inline caches guard on it), and only then: rebinding an
 * existing name keeps its slot (caches read values live). */
static py_TValue integer(py_i64 value) {
    py_TValue v;
    py_newint(&v, value);
    return v;
}

int main(void) {
    py_initialize();
    NameDict dict;
    NameDict__ctor(&dict, 0.66f);
    assert(dict.version != 0);
    uint64_t version = dict.version;

    py_Name k1 = py_name("k1"), k2 = py_name("k2"), missing = py_name("missing");
    py_TValue v1 = integer(10), v2 = integer(20);

    NameDict__set(&dict, k1, &v1);
    assert(dict.version != version);
    version = dict.version;
    assert(py_toint(NameDict__try_get(&dict, k1)) == 10);
    assert(NameDict__find_index(&dict, k1) >= 0);

    const int slot = NameDict__find_index(&dict, k1);
    v1 = integer(11);
    NameDict__set(&dict, k1, &v1);
    assert(dict.version == version);
    assert(NameDict__find_index(&dict, k1) == slot);
    assert(py_toint(&dict.items[slot].value) == 11);

    NameDict__set(&dict, k2, &v2);
    assert(dict.version != version);
    version = dict.version;
    assert(!NameDict__del(&dict, missing));
    assert(dict.version == version);
    assert(NameDict__del(&dict, k1));
    assert(dict.version != version);
    assert(NameDict__try_get(&dict, k1) == NULL);
    assert(py_toint(NameDict__try_get(&dict, k2)) == 20);

    version = dict.version;
    NameDict__clear(&dict);
    assert(dict.version != version);
    assert(dict.length == 0);

    NameDict__dtor(&dict);
    py_finalize();
    puts("namedict smoke: ok");
    return 0;
}
