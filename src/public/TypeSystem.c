#include "tinypy/common/utils.h"
#include "tinypy/objects/base.h"
#include "tinypy/tinypy.h"

#include "tinypy/interpreter/vm.h"

py_Type py_newtype(const char* name, py_Type base, const py_GlobalRef module, void (*dtor)(void*)) {
    if(strlen(name) == 0) c11__abort("type name cannot be empty");
    py_Type type = tinypy_newtype(name, base, module, dtor, false, false);
    if(module) py_setdict(module, py_name(name), py_tpobject(type));
    return type;
}

bool(py_istype)(py_Ref self, py_Type type) { return self->type == type; }

py_Type(py_typeof)(py_Ref self) { return self->type; }

bool py_isinstance(py_Ref obj, py_Type type) { return py_issubclass(obj->type, type); }

bool py_issubclass(py_Type derived, py_Type base) {
    assert(derived != 0 && base != 0);
    py_TypeInfo* derived_ti = tinypy_typeinfo(derived);
    py_TypeInfo* base_ti = tinypy_typeinfo(base);
    do {
        if(derived_ti == base_ti) return true;
        derived_ti = derived_ti->base_ti;
    } while(derived_ti);
    return false;
}

py_Type py_gettype(const char* module, py_Name name) {
    py_Ref mod;
    if(module != NULL) {
        mod = py_getmodule(module);
        if(!mod) return tp_nil;
    } else {
        mod = tinypy_current_vm->builtins;
    }
    py_Ref object = py_getdict(mod, name);
    if(object && py_istype(object, tp_type)) return py_totype(object);
    return tp_nil;
}

bool py_checktype(py_Ref self, py_Type type) {
    if(self->type == type) return true;
    return TypeError("expected '%t', got '%t'", type, self->type);
}

bool py_checkinstance(py_Ref self, py_Type type) {
    if(py_isinstance(self, type)) return true;
    return TypeError("expected '%t' or its subclass, got '%t'", type, self->type);
}

TINYPY_DEPRECATED py_Ref py_tpgetmagic(py_Type type, py_Name name) {
    // assert(py_ismagicname(name));
    py_TypeInfo* ti = tinypy_typeinfo(type);
    py_Ref retval = py_getdict(&ti->self, name);
    return retval != NULL ? retval : py_NIL();
}

TINYPY_INLINE py_Ref py_tpfindmagic(py_Type type, py_Name name) {
    // assert(py_ismagicname(name));
    py_TypeInfo* ti = tinypy_typeinfo(type);
    return tinypy_tpfindmagic_cached(ti, name);
}

TINYPY_INLINE py_ItemRef py_tpfindname(py_Type type, py_Name name) {
    py_TypeInfo* ti = tinypy_typeinfo(type);
    return tinypy_tpfindname(ti, name);
}

TINYPY_INLINE py_Type py_tpbase(py_Type t) {
    assert(t);
    py_TypeInfo* ti = tinypy_typeinfo(t);
    return ti->base;
}

py_Ref py_tpobject(py_Type type) {
    assert(type);
    return &tinypy_typeinfo(type)->self;
}

const char* py_tpname(py_Type type) {
    if(!type) return "nil";
    py_Name name = tinypy_typeinfo(type)->name;
    return py_name2str(name);
}

void py_tpsetfinal(py_Type type) {
    assert(type);
    py_TypeInfo* ti = tinypy_typeinfo(type);
    ti->is_final = true;
}

void py_tphookattributes(py_Type type,
                         bool (*getattribute)(py_Ref self, py_Name name),
                         bool (*setattribute)(py_Ref self, py_Name name, py_Ref val),
                         bool (*delattribute)(py_Ref self, py_Name name),
                         bool (*getunboundmethod)(py_Ref self, py_Name name)) {
    assert(type);
    py_TypeInfo* ti = tinypy_typeinfo(type);
    ti->getattribute = getattribute;
    ti->setattribute = setattribute;
    ti->delattribute = delattribute;
    ti->getunboundmethod = getunboundmethod;
    // attribute/method inline caches (interpreter and JIT) assume no hooks
    tinypy_current_vm->type_version++;
}
