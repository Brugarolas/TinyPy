/*
 * Virtual classes (hir_class.h): the compiler's side. The registry lives in
 * the VM (interpreter/regclass.c), which installs its lookups here; without
 * it (the HIR on its own) no class is virtual.
 */
#include "tinypy/compiler/hir_class.h"

#include <stddef.h>

static const PyHirClassHooks* hooks;

void PyHirClass__install(const PyHirClassHooks* h) { hooks = h; }

uint8_t PyHirClass__speculate(const CodeObject* co, uint16_t load_opcode, uint16_t name, unsigned argc) {
    return hooks ? hooks->speculate(co, load_opcode, name, argc) : 0;
}

const PyHirClass* PyHirClass__get(uint8_t id) { return hooks ? hooks->get(id) : NULL; }

py_Name PyHirClass__guard_name(uint8_t id) { return hooks && id ? hooks->guard_name(id) : NULL; }

int PyHirClass__guard_index(CodeObject* co, uint8_t id) {
    const py_Name name = PyHirClass__guard_name(id);
    if(!name) return -1;
    for(int i = 0; i < co->names.length; ++i)
        if(c11__getitem(py_Name, &co->names, i) == name) return i;
    if(co->names.length >= 0x7ff0) return -1;
    c11_vector__push(py_Name, &co->names, name);
    return co->names.length - 1;
}

int PyHirClass__field(const PyHirClass* c, py_Name name) {
    for(unsigned i = 0; c && i < c->field_count; ++i)
        if(c->fields[i].name == name) return (int)i;
    return -1;
}
