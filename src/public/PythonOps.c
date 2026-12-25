#include "tinypy/interpreter/typeinfo.h"
#include "tinypy/interpreter/bindings.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/objects/base.h"
#include "tinypy/objects/object.h"
#include "tinypy/objects/exception.h"
#include "tinypy/tinypy.h"

bool py_binaryadd(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __add__, __radd__); }

bool py_binarysub(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __sub__, __rsub__); }

bool py_binarymul(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __mul__, __rmul__); }

bool py_binarytruediv(py_Ref lhs, py_Ref rhs) {
    return py_binaryop(lhs, rhs, __truediv__, __rtruediv__);
}

bool py_binaryfloordiv(py_Ref lhs, py_Ref rhs) {
    return py_binaryop(lhs, rhs, __floordiv__, __rfloordiv__);
}

bool py_binarymod(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __mod__, __rmod__); }

bool py_binarypow(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __pow__, __rpow__); }

bool py_binarylshift(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __lshift__, __rlshift__); }

bool py_binaryrshift(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __rshift__, __rrshift__); }

bool py_binaryand(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __and__, __rand__); }

bool py_binaryor(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __or__, __ror__); }

bool py_binaryxor(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __xor__, __rxor__); }

bool py_binarymatmul(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __matmul__, __rmatmul__); }

bool py_eq(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __eq__, __eq__); }

bool py_ne(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __ne__, __ne__); }

bool py_lt(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __lt__, __gt__); }

bool py_le(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __le__, __ge__); }

bool py_gt(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __gt__, __lt__); }

bool py_ge(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __ge__, __le__); }

bool py_isidentical(py_Ref lhs, py_Ref rhs) {
    if(lhs->type != rhs->type) return false;
    switch(lhs->type) {
        case tp_int: return lhs->_i64 == rhs->_i64;
        case tp_float: return lhs->_f64 == rhs->_f64;
        case tp_bool: return lhs->_bool == rhs->_bool;
        case tp_str: {
            if(lhs->is_ptr && rhs->is_ptr) {
                return lhs->_obj == rhs->_obj;
            } else {
                return strcmp(lhs->_chars, rhs->_chars) == 0;
            }
        }
        case tp_nativefunc: return lhs->_cfunc == rhs->_cfunc;
        case tp_NoneType: return true;
        case tp_NotImplementedType: return true;
        case tp_ellipsis: return true;
        // fallback to pointer comparison
        default: return lhs->is_ptr && rhs->is_ptr && lhs->_obj == rhs->_obj;
    }
}

int py_bool(py_Ref val) {
    switch(val->type) {
        case tp_bool: return val->_bool;
        case tp_int: return val->_i64 != 0;
        case tp_bigint: return 1; /* never zero: it would be an int */
        case tp_float: return val->_f64 != 0;
        case tp_NoneType: return 0;
        default: {
            /* Most classes define neither __bool__ nor __len__: known per type. */
            VM* vm = tinypy_current_vm;
            py_TypeInfo* ti = c11__at(TypePointer, &vm->types, val->type)->ti;
            if(ti->truth_version == vm->type_version ? ti->always_true : tinypy_type_truth_resolve(ti)) return 1;
            py_Ref tmp = py_tpfindmagic(val->type, __bool__);
            if(tmp) {
                if(!py_call(tmp, 1, val)) return -1;
                if(!py_checkbool(py_retval())) return -1;
                return py_tobool(py_retval());
            } else {
                tmp = py_tpfindmagic(val->type, __len__);
                if(tmp) {
                    if(!py_call(tmp, 1, val)) return -1;
                    if(!py_checkint(py_retval())) return -1;
                    return py_toint(py_retval());
                } else {
                    return 1;  // True
                }
            }
        }
    }
}

int py_equal(py_Ref lhs, py_Ref rhs) {
    if(py_isidentical(lhs, rhs)) return 1;
    if(!py_eq(lhs, rhs)) return -1;
    return py_bool(py_retval());
}

int py_less(py_Ref lhs, py_Ref rhs) {
    if(!py_lt(lhs, rhs)) return -1;
    return py_bool(py_retval());
}

bool py_callable(py_Ref val) {
    switch(val->type) {
        case tp_nativefunc: return true;
        case tp_function: return true;
        case tp_type: return true;
        case tp_boundmethod: return true;
        case tp_staticmethod: return true;
        case tp_classmethod: return true;
        default: return py_tpfindmagic(val->type, __call__);
    }
}

bool py_hash(py_Ref val, int64_t* out) {
    const py_TypeInfo* owner = tinypy_typeinfo(val->type);
    for(int i = 0; i < owner->mro_count; i++) {
        py_TypeInfo* ti = tinypy_typeinfo(owner->mro[i]);
        /* The nearest class that says how: its own __hash__; none (None, or
         * an __eq__ without a __hash__ next to it) makes the type unhashable. */
        py_Ref slot_hash = py_getdict(&ti->self, __hash__);
        if(slot_hash == NULL) {
            if(py_getdict(&ti->self, __eq__) != NULL) break;
            continue;
        }
        if(py_isnone(slot_hash)) break;
        if(!py_call(slot_hash, 1, val)) return false;
        if(!py_checkint(py_retval())) return false;
        *out = py_toint(py_retval());
        return true;
    }
    return TypeError("unhashable type: '%t'", val->type);
}

bool py_iter(py_Ref val) {
    /* Exact lists and tuples: their iterator without the method lookup and call. */
    if(val->type == tp_list) return tinypy_list__iter__(1, val);
    if(val->type == tp_tuple) return tinypy_tuple__iter__(1, val);
    py_Ref tmp = py_tpfindmagic(val->type, __iter__);
    if(!tmp) return TypeError("'%t' object is not iterable", val->type);
    return py_call(tmp, 1, val);
}

int py_next(py_Ref val) {
    // builtin iterators signal exhaustion without constructing a `StopIteration`
    switch(val->type) {
        case tp_generator: return generator__iternext(val);
        case tp_array2d_like_iterator: return array2d_like_iterator__iternext(val);
        case tp_list_iterator: return list_iterator__iternext(val);
        case tp_tuple_iterator: return tuple_iterator__iternext(val);
        case tp_dict_iterator: return dict_items__iternext(val);
        case tp_range_iterator: return range_iterator__iternext(val);
        case tp_str_iterator: return str_iterator__iternext(val);
        case tp_enumerate: return enumerate__iternext(val);
        case tp_zip: return zip__iternext(val);
        case tp_map: return map__iternext(val);
        case tp_filter: return filter__iternext(val);
        case tp_reversed: return reversed__iternext(val);
        default: break;
    }

    VM* vm = tinypy_current_vm;
    py_Ref tmp = py_tpfindmagic(val->type, __next__);
    if(!tmp) {
        TypeError("'%t' object is not an iterator", val->type);
        return -1;
    }
    if(py_call(tmp, 1, val)) return 1;
    if(vm->unhandled_exc.type == tp_StopIteration) {
        // unwrap the value so callers never have to touch the exception object
        BaseException* ud = py_touserdata(&vm->unhandled_exc);
        py_TValue value = ud->args;
        py_clearexc(NULL);
        *py_retval() = value;
        return 0;
    }
    return -1;
}

bool py_str(py_Ref val) {
    if(val->type == tp_str) {
        py_assign(py_retval(), val);
        return true;
    }
    py_Ref tmp = py_tpfindmagic(val->type, __str__);
    /* object.__str__ is repr: go there directly */
    if(!tmp || (tmp->type == tp_nativefunc && tmp->_cfunc == tinypy__object_str)) return py_repr(val);
    return py_call(tmp, 1, val);
}

bool py_repr(py_Ref val) { return tinypy_callmagic(__repr__, 1, val); }

bool py_len(py_Ref val) {
    py_Ref method = py_tpfindmagic(val->type, __len__);
    if(method == NULL) return TypeError("object of type '%t' has no len()", val->type);
    if(!py_call(method, 1, val)) return false;
    py_Ref result = py_retval();
    if(result->type != tp_int) {
        /* A length is an integer: what __len__ gave, through its __index__. */
        if(result->type == tp_bool) {
            py_newint(result, result->_bool);
            return true;
        }
        py_Ref index = py_tpfindmagic(result->type, py_name("__index__"));
        if(index == NULL) return TypeError("'%t' object cannot be interpreted as an integer", result->type);
        py_TValue given = *result;
        if(!py_call(index, 1, &given)) return false;
        if(result->type != tp_int) return TypeError("__index__ returned non-int (type %t)", result->type);
    }
    if(result->_i64 < 0) return ValueError("__len__() should return >= 0");
    return true;
}

/* Root every argument before invoking Python. Resolve special methods on the
 * descriptor's type, never on its instance dictionary. */
static bool call_descr_get(py_Ref method, py_Ref descriptor, py_Ref instance, py_Ref owner);

bool tinypy_call_descriptor(py_Ref method, py_Ref descriptor, py_Ref instance, py_Ref extra) {
    int argc = (instance != NULL) + (extra != NULL);
    if(method->type == tp_function || method->type == tp_nativefunc) {
        py_push(method);
        py_push(descriptor);
    } else if(method->type == tp_staticmethod) {
        py_push(py_getslot(method, 0));
        py_pushnil();
    } else if(method->type == tp_classmethod) {
        py_push(py_getslot(method, 0));
        py_push(py_tpobject(descriptor->type));
    } else {
        py_Ref getter = tinypy_descrtype(method)->descr_get;
        if(getter != NULL) {
            /* A descriptor may itself supply the __set__/__delete__ method.
             * Keep the operation's arguments rooted across this binding. */
            py_StackRef args = py_peek(0);
            if(instance != NULL) py_push(instance);
            if(extra != NULL) py_push(extra);
            bool ok = call_descr_get(getter, method, descriptor, py_tpobject(descriptor->type));
            if(ok) {
                py_push(py_retval());
                py_pushnil();
                if(instance != NULL) py_push(args);
                if(extra != NULL) py_push(args + (instance != NULL));
                ok = py_vectorcall(argc, 0);
            }
            py_shrink(argc);
            return ok;
        }
        py_push(method);
        py_pushnil();
    }
    if(instance != NULL) py_push(instance);
    if(extra != NULL) py_push(extra);
    return py_vectorcall(argc, 0);
}

static bool call_descr_get(py_Ref method, py_Ref descriptor, py_Ref instance, py_Ref owner) {
    /* __get__ is called as type(descriptor).__get__(descriptor, obj, owner).
     * Unlike the setter, its slot does not bind the method to descriptor. */
    py_push(method->type == tp_staticmethod ? py_getslot(method, 0) : method);
    py_pushnil();
    py_push(descriptor);
    py_push(instance);
    py_push(owner);
    return py_vectorcall(3, 0);
}

bool tinypy_descriptor_get(py_Ref method, py_Ref descriptor, py_Ref receiver, bool class_access, py_Name name) {
    /* Public callers may pass py_retval(), which the getter overwrites. */
    py_push(receiver);
    receiver = py_peek(-1);
    py_Ref instance = class_access ? py_None() : receiver;
    py_Ref owner = class_access ? receiver : py_tpobject(receiver->type);
    bool ok = call_descr_get(method, descriptor, instance, owner);
    /* A descriptor's AttributeError can be handled by the receiver's __getattr__. */
    if(!ok && py_matchexc(tp_AttributeError)) {
        py_Ref fallback = py_tpfindmagic(receiver->type, __getattr__);
        if(fallback) {
            py_clearexc(NULL);
            ok = tinypy_call_descriptor(fallback, receiver, py_name2ref(name), NULL);
        }
    }
    py_pop();
    return ok;
}

static bool super_getattr(py_Ref self, py_Name name) {
    const py_Type start = *(py_Type*)py_touserdata(self);
    py_Ref instance = py_getslot(self, 0);
    /* super() in a classmethod: the receiver is the class itself. */
    const bool class_receiver = instance->type == tp_type;
    py_Ref owner = class_receiver ? instance : py_tpobject(instance->type);
    /* The classes after `start` in the receiver's MRO (cooperative super). */
    const py_TypeInfo* owner_ti = tinypy_typeinfo(class_receiver ? py_totype(instance) : instance->type);
    const int at = tinypy_mro_index(owner_ti, start);
    py_Ref attr = at < 0 ? NULL : tinypy_tpfindname_from(owner_ti, at + 1, name);
    if(attr == NULL) return AttributeError(self, name);
    if(class_receiver) {
        switch(attr->type) {
            case tp_classmethod: py_newboundmethod(py_retval(), owner, py_getslot(attr, 0)); return true;
            case tp_staticmethod: py_assign(py_retval(), py_getslot(attr, 0)); return true;
            default: py_assign(py_retval(), attr); return true; /* functions stay unbound */
        }
    }
    if(attr->type == tp_property) return py_call(py_getslot(attr, 0), 1, instance);
    py_Ref getter = tinypy_descrtype(attr)->descr_get;
    if(getter != NULL) return call_descr_get(getter, attr, instance, owner);
    switch(attr->type) {
        case tp_function:
        case tp_nativefunc:
            if(name == __new__) break;
            py_newboundmethod(py_retval(), instance, attr);
            return true;
        case tp_staticmethod:
            py_assign(py_retval(), py_getslot(attr, 0));
            return true;
        case tp_classmethod:
            py_newboundmethod(py_retval(), owner, py_getslot(attr, 0));
            return true;
        default: break;
    }
    py_assign(py_retval(), attr);
    return true;
}

/* Python hooks occupy the existing native hook slots, so cache hits for
 * ordinary classes need no extra lookup or branch. Namespace mutation eagerly
 * refreshes these slots for the class and its descendants. */
static bool python_getattribute(py_Ref self, py_Name name) {
    return tinypy_call_descriptor(py_tpfindmagic(self->type, __getattribute__), self, py_name2ref(name), NULL);
}

static bool python_setattr(py_Ref self, py_Name name, py_Ref value) {
    return tinypy_call_descriptor(py_tpfindmagic(self->type, __setattr__), self, py_name2ref(name), value);
}

static bool python_delattr(py_Ref self, py_Name name) {
    return tinypy_call_descriptor(py_tpfindmagic(self->type, __delattr__), self, py_name2ref(name), NULL);
}

static bool overrides_object(py_TypeInfo* ti, py_Name name, py_CFunction default_method) {
    py_Ref method = tinypy_tpfindname(ti, name);
    return method && (method->type != tp_nativefunc || method->_cfunc != default_method);
}

void tinypy_type_update_hooks(py_Type type) {
    py_TypeInfo* ti = tinypy_typeinfo(type);
    if(__getattribute__ == NULL) return; /* VM bootstrap */
    if(ti->getattribute == NULL || ti->getattribute == python_getattribute)
        ti->getattribute = overrides_object(ti, __getattribute__, tinypy__object_getattribute) ? python_getattribute : NULL;
    if(ti->setattribute == NULL || ti->setattribute == python_setattr)
        ti->setattribute = overrides_object(ti, __setattr__, tinypy__object_setattr) ? python_setattr : NULL;
    if(ti->delattribute == NULL || ti->delattribute == python_delattr)
        ti->delattribute = overrides_object(ti, __delattr__, tinypy__object_delattr) ? python_delattr : NULL;
    ti->has_del = tinypy_tpfindname(ti, __del__) != NULL;
    c11__at(TypePointer, &tinypy_current_vm->types, type)->has_del = ti->has_del;
}

bool py_getattr(py_Ref self, py_Name name) {
    if(self->type == tp_super) return super_getattr(self, name);
    py_TypeInfo* ti = tinypy_typeinfo(self->type);
    /* The receiver can alias last_retval, which Python overwrites. */
    py_push(self);
    py_Ref receiver = py_peek(-1);
    bool ok = ti->getattribute ? ti->getattribute(receiver, name) : tinypy_object_getattr(receiver, name);
    if(!ok && py_matchexc(tp_AttributeError)) {
        py_Ref fallback = tinypy_tpfindmagic(ti, __getattr__);
        if(fallback) {
            py_clearexc(NULL);
            ok = tinypy_call_descriptor(fallback, receiver, py_name2ref(name), NULL);
        }
    }
    py_pop();
    return ok;
}

bool py_setattr(py_Ref self, py_Name name, py_Ref value) {
    py_TypeInfo* ti = tinypy_typeinfo(self->type);
    return ti->setattribute ? ti->setattribute(self, name, value) : tinypy_object_setattr(self, name, value);
}

bool py_delattr(py_Ref self, py_Name name) {
    py_TypeInfo* ti = tinypy_typeinfo(self->type);
    return ti->delattribute ? ti->delattribute(self, name) : tinypy_object_delattr(self, name);
}

bool tinypy_object_getattr(py_Ref self, py_Name name) {
    // https://docs.python.org/3/howto/descriptor.html#invocation-from-an-instance
    py_TypeInfo* ti = tinypy_typeinfo(self->type);

    py_Ref cls_var = tinypy_tpfindname(ti, name);
    py_Ref descr_get = NULL;
    if(cls_var) {
        // handle descriptor
        if(py_istype(cls_var, tp_property)) {
            py_Ref getter = py_getslot(cls_var, 0);
            return py_call(getter, 1, self);
        }
        py_TypeInfo* dt = tinypy_descrtype(cls_var);
        descr_get = dt->descr_get;
        if(descr_get != NULL && (dt->descr_set != NULL || dt->descr_delete != NULL))
            return call_descr_get(descr_get, cls_var, self, &ti->self);
    }
    // handle instance __dict__
    if(self->is_ptr && PyObject__has_namespace(self->_obj)) {
        if(!py_istype(self, tp_type)) {
            py_Ref res = py_getdict(self, name);
            if(res) {
                py_assign(py_retval(), res);
                return true;
            }
        } else {
            // self is a type object
            py_TypeInfo* inner_type = py_touserdata(self);
            py_Ref res = tinypy_tpfindname(inner_type, name);
            if(res) {
                if(py_istype(res, tp_staticmethod)) {
                    res = py_getslot(res, 0);
                    py_assign(py_retval(), res);
                    return true;
                } else if(py_istype(res, tp_classmethod)) {
                    res = py_getslot(res, 0);
                    py_newboundmethod(py_retval(), self, res);
                    return true;
                }
                py_Ref getter = tinypy_descrtype(res)->descr_get;
                if(getter != NULL)
                    return call_descr_get(getter, res, py_None(), self);
                py_assign(py_retval(), res);
                return true;
            }
        }
    }

    if(cls_var) {
        if(descr_get != NULL)
            return call_descr_get(descr_get, cls_var, self, &ti->self);
        // bound method is non-data descriptor
        switch(cls_var->type) {
            case tp_function: {
                if(name == __new__) goto __STATIC_NEW;
                py_newboundmethod(py_retval(), self, cls_var);
                return true;
            }
            case tp_nativefunc: {
                if(name == __new__) goto __STATIC_NEW;
                py_newboundmethod(py_retval(), self, cls_var);
                return true;
            }
            case tp_staticmethod: {
                py_assign(py_retval(), py_getslot(cls_var, 0));
                return true;
            }
            case tp_classmethod: {
                py_newboundmethod(py_retval(), &ti->self, py_getslot(cls_var, 0));
                return true;
            }
            default: {
            __STATIC_NEW:
                py_assign(py_retval(), cls_var);
                return true;
            }
        }
    }

    if(self->type == tp_module) {
        py_ModuleInfo* mi = py_touserdata(self);
        c11_sbuf buf;
        c11_sbuf__ctor(&buf);
        tinypy_sprintf(&buf, "%v.%n", c11_string__sv(mi->path), name);
        c11_string* new_path = c11_sbuf__submit(&buf);
        int res = py_import(new_path->data);
        c11_string__delete(new_path);
        if(res == -1) {
            return false;
        } else if(res == 1) {
            return true;
        }
    }

    /* A builtin exception instance: the attributes it was given (exception.h). */
    if(ti->is_exception && self->_obj->slots == 0) {
        py_Ref res = tinypy_exception_attr(self, name);
        if(res) {
            py_assign(py_retval(), res);
            return true;
        }
    }
    /* A function: the attributes the program set on it. */
    if(self->type == tp_function) {
        Function* func = py_touserdata(self);
        py_Ref res = func->attrs != NULL ? NameDict__try_get(func->attrs, name) : NULL;
        if(res) {
            py_assign(py_retval(), res);
            return true;
        }
    }

    return AttributeError(self, name);
}

bool tinypy_object_setattr(py_Ref self, py_Name name, py_Ref val) {
    py_TypeInfo* ti = tinypy_typeinfo(self->type);

    py_Ref cls_var = tinypy_tpfindname(ti, name);
    if(cls_var) {
        // handle descriptor
        if(py_istype(cls_var, tp_property)) {
            py_Ref setter = py_getslot(cls_var, 1);
            if(!py_isnone(setter)) {
                py_push(setter);
                py_push(self);
                py_push(val);
                return py_vectorcall(1, 0);
            } else {
                return TypeError("readonly attribute: '%n'", name);
            }
        }
        py_TypeInfo* dt = tinypy_descrtype(cls_var);
        if(dt->descr_set != NULL)
            return tinypy_call_descriptor(dt->descr_set, cls_var, self, val);
        if(dt->descr_delete != NULL) return AttributeError(cls_var, __set__);
    }

    // handle instance __dict__
    if(self->is_ptr && PyObject__has_namespace(self->_obj)) {
        py_setdict(self, name, val);
        return true;
    }
    if(ti->is_exception && self->_obj->slots == 0) {
        tinypy_exception_setattr(self, name, val);
        return true;
    }
    if(self->type == tp_function) {
        Function__setattr(self, name, val);
        return true;
    }

    return TypeError("cannot set attribute");
}

bool tinypy_object_delattr(py_Ref self, py_Name name) {
    py_TypeInfo* ti = tinypy_typeinfo(self->type);

    py_Ref cls_var = tinypy_tpfindname(ti, name);
    if(cls_var != NULL && tinypy_is_data_descriptor(cls_var)) {
        py_Ref deleter = tinypy_descrtype(cls_var)->descr_delete;
        if(deleter == NULL) return AttributeError(cls_var, __delete__);
        return tinypy_call_descriptor(deleter, cls_var, self, NULL);
    }

    if(self->is_ptr && PyObject__has_namespace(self->_obj)) {
        if(py_deldict(self, name)) return true;
        return AttributeError(self, name);
    }
    if(ti->is_exception && self->_obj->slots == 0) {
        if(tinypy_exception_delattr(self, name)) return true;
        return AttributeError(self, name);
    }
    if(self->type == tp_function) {
        Function* func = py_touserdata(self);
        if(func->attrs != NULL && NameDict__del(func->attrs, name)) return true;
        return AttributeError(self, name);
    }
    return TypeError("cannot delete attribute");
}

bool py_getitem(py_Ref self, py_Ref key) {
    py_push(self);
    py_push(key);
    bool ok = tinypy_callmagic(__getitem__, 2, py_peek(-2));
    py_shrink(2);
    return ok;
}

bool py_setitem(py_Ref self, py_Ref key, py_Ref val) {
    py_push(self);
    py_push(key);
    py_push(val);
    bool ok = tinypy_callmagic(__setitem__, 3, py_peek(-3));
    py_shrink(3);
    return ok;
}

bool py_delitem(py_Ref self, py_Ref key) {
    py_push(self);
    py_push(key);
    bool ok = tinypy_callmagic(__delitem__, 2, py_peek(-2));
    py_shrink(2);
    return ok;
}
