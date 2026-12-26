#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/shape.h"
#include "tinypy/interpreter/typeinfo.h"
#include "tinypy/interpreter/regvm.h"

TINYPY_INLINE py_Ref py_getreg(int i) { return tinypy_current_vm->reg + i; }

TINYPY_INLINE void py_setreg(int i, py_Ref val) { tinypy_current_vm->reg[i] = *val; }

TINYPY_INLINE py_Ref(py_retval)() { return &tinypy_current_vm->last_retval; }

/*
 * Instance namespaces come in two representations: a NameDict (types, modules
 * and other dict-backed objects) or a ShapeStorage (instances of Python
 * classes, see shape.h). Every accessor below handles both.
 */

TINYPY_INLINE py_Ref py_getdict(py_Ref self, py_Name name) {
    assert(self && self->is_ptr);
    PyObject* obj = self->_obj;
    if(obj->slots == TINYPY_OBJ_SHAPED_SLOTS) return ShapeStorage__try_get(ShapeObject__storage(obj), name);
    return NameDict__try_get(PyObject__dict(obj), name);
}

/* After a write to a type's namespace: what `__new__`/`__init__` and the magic
 * methods resolve to may change, for this type and every subclass of it. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline, cold))
#endif
static void tinypy_type_namespace_changed(py_Ref type, py_Name name) {
    VM* vm = tinypy_current_vm;
    /* A class still being made is in nobody's hands (py_TypeInfo::building):
     * no lookup went through it, so no cache or compiled guard can be stale. */
    if(!((const py_TypeInfo*)py_touserdata(type))->building) vm->type_version++;
    if(name == NULL || name == __getattribute__ || name == __setattr__ || name == __delattr__ || name == __del__) {
        py_Type changed = py_totype(type);
        for(py_Type i = 1; i < vm->types.length; i++)
            if(py_issubclass(i, changed)) tinypy_type_update_hooks(i);
    }
    if(vm->reg_versioned_ready) RegVM__refresh_versioned(vm, py_totype(type));
    if(vm->hir_classes) RegVM__class_changed(vm, py_totype(type));
    if(name == __del__) ManagedHeap__refresh_python_finalizers(&vm->heap);
}

TINYPY_INLINE void py_setdict(py_Ref self, py_Name name, py_Ref val) {
    assert(self && self->is_ptr);
    PyObject* obj = self->_obj;
    if(obj->slots == TINYPY_OBJ_SHAPED_SLOTS) {
        ShapeStorage__set(tinypy_type_shape_arena(obj->type), ShapeObject__storage_ref(obj), name, val);
        return;
    }
    NameDict__set(PyObject__dict(obj), name, val);
    if(self->type == tp_type) tinypy_type_namespace_changed(self, name);
}

bool py_deldict(py_Ref self, py_Name name) {
    assert(self && self->is_ptr);
    PyObject* obj = self->_obj;
    if(obj->slots == TINYPY_OBJ_SHAPED_SLOTS)
        return ShapeStorage__del(tinypy_type_shape_arena(obj->type), ShapeObject__storage(obj), name);
    const bool found = NameDict__del(PyObject__dict(obj), name);
    if(self->type == tp_type) tinypy_type_namespace_changed(self, name);
    return found;
}

py_ItemRef py_emplacedict(py_Ref self, py_Name name) {
    py_setdict(self, name, py_NIL());
    PyObject* obj = self->_obj;
    if(obj->slots == TINYPY_OBJ_SHAPED_SLOTS) {
        /* try_get hides nil slots, so address the freshly created slot directly. */
        ShapeStorage* storage = ShapeObject__storage(obj);
        int slot = Shape__lookup(ShapeStorage__shape(storage), name);
        return slot < 0 ? NULL : ShapeStorage__slot(storage, (uint16_t)slot);
    }
    return py_getdict(self, name);
}

bool py_applydict(py_Ref self, bool (*f)(py_Name, py_Ref, void*), void* ctx) {
    assert(self && self->is_ptr);
    PyObject* obj = self->_obj;
    if(obj->slots == TINYPY_OBJ_SHAPED_SLOTS) return ShapeStorage__apply(ShapeObject__storage(obj), f, ctx);
    NameDict* dict = PyObject__dict(obj);
    for(int i = 0; i < dict->capacity; i++) {
        NameDict_KV* kv = &dict->items[i];
        if(kv->key == NULL) continue;
        bool ok = f(kv->key, &kv->value, ctx);
        if(!ok) return false;
    }
    return true;
}

void py_cleardict(py_Ref self) {
    assert(self && self->is_ptr);
    PyObject* obj = self->_obj;
    if(obj->slots == TINYPY_OBJ_SHAPED_SLOTS) {
        ShapeStorage__clear(tinypy_type_shape_arena(obj->type), ShapeObject__storage(obj));
        return;
    }
    NameDict* dict = PyObject__dict(obj);
    NameDict__clear(dict);
    if(self->type == tp_type) tinypy_type_namespace_changed(self, NULL);
}

py_Ref py_getslot(py_Ref self, int i) {
    assert(self && self->is_ptr);
    assert(i >= 0 && i < self->_obj->slots);
    return PyObject__slots(self->_obj) + i;
}

void py_setslot(py_Ref self, int i, py_Ref val) {
    assert(self && self->is_ptr);
    assert(i >= 0 && i < self->_obj->slots);
    PyObject__write_barrier_value(self->_obj, val);
    PyObject__slots(self->_obj)[i] = *val;
}

py_Ref py_getbuiltin(py_Name name) { return py_getdict(tinypy_current_vm->builtins, name); }

py_Ref py_getglobal(py_Name name) { return py_getdict(tinypy_current_vm->main, name); }

void py_setglobal(py_Name name, py_Ref val) { py_setdict(tinypy_current_vm->main, name, val); }
