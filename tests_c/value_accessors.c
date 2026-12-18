#include "tinypy/common/str.h"
#include "tinypy/objects/object.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Parenthesized names call the exported ABI; ordinary calls exercise the
 * internal inline accessors. Build without NDEBUG so assertions execute. */
int main(void) {
    py_initialize();
    py_Ref value = py_r0();
    const py_i64 integers[] = {INT64_MIN, -1, 0, 1, INT64_MAX};
    for(size_t i = 0; i < sizeof(integers) / sizeof(*integers); i++) {
        py_newint(value, integers[i]);
        assert(py_toint(value) == integers[i]);
        assert((py_toint)(value) == py_toint(value));
    }
    py_newfloat(value, -1.25);
    assert(py_tofloat(value) == -1.25);
    assert((py_tofloat)(value) == py_tofloat(value));
    for(int i = 0; i < 2; i++) {
        py_newbool(value, i != 0);
        assert(py_tobool(value) == (i != 0));
        assert((py_tobool)(value) == py_tobool(value));
    }
    const char* strings[] = {"", "small", "a string too long to fit inside a TValue"};
    for(size_t i = 0; i < sizeof(strings) / sizeof(*strings); i++) {
        py_newstr(value, strings[i]);
        c11_sv a = py_tosv(value), b = (py_tosv)(value);
        assert(a.data == b.data && a.size == b.size);
        assert(a.size == (int)strlen(strings[i]));
        assert(memcmp(a.data, strings[i], (size_t)a.size) == 0);
        assert(tinypy_tostr(value) == (tinypy_tostr)(value));
    }
    const int slots[] = {0, 3, TINYPY_OBJ_DICT_SLOTS, TINYPY_OBJ_SHAPED_SLOTS};
    for(size_t i = 0; i < sizeof(slots) / sizeof(*slots); i++) {
        void* data = py_newobject(value, tp_object, slots[i], sizeof(uint64_t));
        assert(data == py_touserdata(value));
        assert(data == (py_touserdata)(value));
        assert(data == PyObject__userdata(value->_obj));
        assert(data == (PyObject__userdata)(value->_obj));
        uint64_t marker = UINT64_C(0x123456789abcdef0);
        memcpy(data, &marker, sizeof(marker));
        uint64_t observed;
        memcpy(&observed, (py_touserdata)(value), sizeof(observed));
        assert(observed == marker);
    }
    py_finalize();
    puts("value accessors: inline and exported ABI agree");
    return 0;
}
