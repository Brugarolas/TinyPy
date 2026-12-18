#include "tinypy/interpreter/typeinfo.h"
#include "tinypy/interpreter/bindings.h"
#include "tinypy/interpreter/vm.h"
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

bool py_binarylshift(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __lshift__, 0); }

bool py_binaryrshift(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __rshift__, 0); }

bool py_binaryand(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __and__, 0); }

bool py_binaryor(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __or__, 0); }

bool py_binaryxor(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __xor__, 0); }

bool py_binarymatmul(py_Ref lhs, py_Ref rhs) { return py_binaryop(lhs, rhs, __matmul__, 0); }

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
        case tp_float: return val->_f64 != 0;
        case tp_NoneType: return 0;
        default: {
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
    py_TypeInfo* ti = tinypy_typeinfo(val->type);
    do {
        py_Ref slot_hash = py_getdict(&ti->self, __hash__);
        if(slot_hash && py_isnone(slot_hash)) break;
        py_Ref slot_eq = py_getdict(&ti->self, __eq__);
        if(slot_eq) {
            if(!slot_hash) break;
            if(!py_call(slot_hash, 1, val)) return false;
            if(!py_checkint(py_retval())) return false;
            *out = py_toint(py_retval());
            return true;
        }
        ti = ti->base_ti;
    } while(ti);
    return TypeError("unhashable type: '%t'", val->type);
}

bool py_iter(py_Ref val) {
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
    if(!tmp) return py_repr(val);
    return py_call(tmp, 1, val);
}

bool py_repr(py_Ref val) { return tinypy_callmagic(__repr__, 1, val); }

bool py_len(py_Ref val) { return tinypy_callmagic(__len__, 1, val); }

/* Root every argument before invoking Python. Resolve special methods on the
 * descriptor's type, never on its instance dictionary. */
static bool call_descr_get(py_Ref method, py_Ref descriptor, py_Ref instance, py_Ref owner);

bool tinypy_call_descriptor(py_Ref method, py_Ref descriptor, py_Ref instance, py_Ref extra) {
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
            py_push(instance);
            if(extra != NULL) py_push(extra);
            bool ok = call_descr_get(getter, method, descriptor, py_tpobject(descriptor->type));
            if(ok) {
                py_push(py_retval());
                py_pushnil();
                py_push(args);
                if(extra != NULL) py_push(args + 1);
                ok = py_vectorcall(extra != NULL ? 2 : 1, 0);
            }
            py_shrink(extra != NULL ? 2 : 1);
            return ok;
        }
        py_push(method);
        py_pushnil();
    }
    py_push(instance);
    if(extra != NULL) py_push(extra);
    return py_vectorcall(extra != NULL ? 2 : 1, 0);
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
    py_TValue receiver_copy = *receiver;
    receiver = &receiver_copy;
    py_Ref instance = class_access ? py_None() : receiver;
    py_Ref owner = class_access ? receiver : py_tpobject(receiver->type);
    if(call_descr_get(method, descriptor, instance, owner)) return true;
    /* A descriptor's AttributeError can be handled by the receiver's __getattr__. */
    py_Ref fallback = py_tpfindmagic(receiver->type, __getattr__);
    if(fallback == NULL || !py_matchexc(tp_AttributeError)) return false;
    py_clearexc(NULL);
    py_push(fallback);
    py_push(receiver);
    py_push(py_name2ref(name));
    return py_vectorcall(1, 0);
}

static bool super_getattr(py_Ref self, py_Name name) {
    py_Type start = *(py_Type*)py_touserdata(self);
    py_Ref instance = py_getslot(self, 0);
    py_Ref owner = py_tpobject(instance->type);
    py_Ref attr = tinypy_tpfindname(tinypy_typeinfo(start), name);
    if(attr == NULL) return AttributeError(self, name);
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

bool py_getattr(py_Ref self, py_Name name) {
    if(self->type == tp_super) return super_getattr(self, name);
    // https://docs.python.org/3/howto/descriptor.html#invocation-from-an-instance
    py_TypeInfo* ti = tinypy_typeinfo(self->type);
    if(ti->getattribute) return ti->getattribute(self, name);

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
            return tinypy_descriptor_get(descr_get, cls_var, self, false, name);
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
                    return tinypy_descriptor_get(getter, res, self, true, name);
                py_assign(py_retval(), res);
                return true;
            }
        }
    }

    if(cls_var) {
        if(descr_get != NULL)
            return tinypy_descriptor_get(descr_get, cls_var, self, false, name);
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

    py_Ref fallback = tinypy_tpfindmagic(ti, __getattr__);
    if(fallback) {
        py_push(fallback);
        py_push(self);
        py_assign(py_pushtmp(), py_name2ref(name));
        return py_vectorcall(1, 0);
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

    return AttributeError(self, name);
}

bool py_setattr(py_Ref self, py_Name name, py_Ref val) {
    py_TypeInfo* ti = tinypy_typeinfo(self->type);
    if(ti->setattribute) return ti->setattribute(self, name, val);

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

    return TypeError("cannot set attribute");
}

bool py_delattr(py_Ref self, py_Name name) {
    py_TypeInfo* ti = tinypy_typeinfo(self->type);
    if(ti->delattribute) return ti->delattribute(self, name);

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
