#include "tinypy/interpreter/regvm.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/common/sstream.h"
#include "tinypy/common/hash.h"
#include "tinypy/objects/object.h"
#include "tinypy/tinypy.h"

bool tinypy__object_new(int argc, py_Ref argv) {
    if(argc == 0) return TypeError("object.__new__(): not enough arguments");
    py_TypeInfo* ti = py_touserdata(argv);
    py_Type cls = ti->index;
    if(!ti->is_python) {
        return TypeError("object.__new__(%t) is not safe, use %t.__new__() instead", cls, cls);
    }
    /* Instance attributes live in shape-backed storage (see shape.h). */
    py_newobject(py_retval(), cls, TINYPY_OBJ_SHAPED_SLOTS, 0);
    return true;
}

bool tinypy__object_getattribute(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!py_checkstr(py_arg(1))) return false;
    return tinypy_object_getattr(argv, py_name(py_tostr(py_arg(1))));
}

bool tinypy__object_setattr(int argc, py_Ref argv) {
    PY_CHECK_ARGC(3);
    if(!py_checkstr(py_arg(1))) return false;
    if(!tinypy_object_setattr(argv, py_name(py_tostr(py_arg(1))), py_arg(2))) return false;
    py_newnone(py_retval());
    return true;
}

bool tinypy__object_delattr(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!py_checkstr(py_arg(1))) return false;
    if(!tinypy_object_delattr(argv, py_name(py_tostr(py_arg(1))))) return false;
    py_newnone(py_retval());
    return true;
}

static bool object__hash__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    assert(argv->is_ptr);
    /* The hash is the address: the object must never move from now on. */
    PyObject__pin(argv->_obj);
    py_newint(py_retval(), (py_i64)tinypy_hash_uint64((uint64_t)(uintptr_t)argv->_obj));
    return true;
}

bool tinypy_object__eq__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    bool res = py_isidentical(py_arg(0), py_arg(1));
    py_newbool(py_retval(), res);
    return true;
}

/* object.__ne__: the negation of the class's __eq__ (NotImplemented stays
 * NotImplemented), whenever that is defined or redefined; identity while
 * __eq__ is object's own. */
bool tinypy_object__ne__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_Ref eq = py_tpfindmagic(argv->type, __eq__);
    if(eq != NULL && !(eq->type == tp_nativefunc && eq->_cfunc == tinypy_object__eq__)) {
        if(!py_call(eq, 2, argv)) return false;
        if(py_retval()->type == tp_NotImplementedType) return true;
        py_TValue result = *py_retval();
        int truth = py_bool(&result);
        if(truth < 0) return false;
        py_newbool(py_retval(), !truth);
        return true;
    }
    bool res = py_isidentical(py_arg(0), py_arg(1));
    py_newbool(py_retval(), !res);
    return true;
}

/* object.__str__: repr(self). py_str() recognizes it and skips the call. */
bool tinypy__object_str(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return py_repr(argv);
}

static bool object__repr__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    if(argv->is_ptr) {
        tinypy_sprintf(&buf, "<%t object at %p>", argv->type, argv->_obj);
    } else {
        tinypy_sprintf(&buf, "<%t trivial object>", argv->type);
    }
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

static bool object__dict__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(argv->is_ptr && PyObject__has_namespace(argv->_obj)) {
        tinypy_mappingproxy__namedict(py_retval(), argv);
    } else {
        py_newnone(py_retval());
    }
    return true;
}

static bool type__repr__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    tinypy_sprintf(&buf, "<class '%t'>", py_totype(argv));
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

static bool type__new__(int argc, py_Ref argv) {
    if(argc == 4) {
        // type(name, bases, namespace)
        PY_CHECK_ARG_TYPE(1, tp_str);
        PY_CHECK_ARG_TYPE(2, tp_tuple);
        if(!py_checkinstance(py_arg(3), tp_dict)) return false;
        return RegVM__make_class(py_namev(py_tosv(py_arg(1))), py_arg(2), py_arg(3), py_retval());
    }
    if(argc != 2) return TypeError("type() takes 1 or 3 arguments");
    py_Type type = py_typeof(py_arg(1));
    if(type == tp_bigint) type = tp_int; /* one Python type for every int size */
    py_assign(py_retval(), py_tpobject(type));
    return true;
}

/* `obj.__class__`: its type. An object's type cannot change here (every
 * reference carries it): assigning `__class__` only records the value in the
 * object's namespace, and reading gives it back, as it always did. */
static bool object__set_class__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!argv->is_ptr || !PyObject__has_namespace(argv->_obj)) return TypeError("__class__ assignment is not supported for '%t'", argv->type);
    py_setdict(argv, py_name("__class__"), py_arg(1));
    py_newnone(py_retval());
    return true;
}

static bool object__class__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(argv->is_ptr && argv->type != tp_type && argv->type != tp_module && PyObject__has_namespace(argv->_obj)) {
        py_Ref assigned = py_getdict(argv, py_name("__class__"));
        if(assigned != NULL) {
            py_assign(py_retval(), assigned);
            return true;
        }
    }
    py_Type type = py_typeof(py_arg(0));
    if(type == tp_bigint) type = tp_int;
    py_assign(py_retval(), py_tpobject(type));
    return true;
}

static bool type__base__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_TypeInfo* ti = py_touserdata(argv);
    if(ti->base) {
        py_assign(py_retval(), &ti->base_ti->self);
    } else {
        py_newnone(py_retval());
    }
    return true;
}

static bool type__name__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_TypeInfo* ti = py_touserdata(argv);
    py_assign(py_retval(), py_name2ref(ti->name));
    return true;
}

/* `cls.__name__ = name`, for classes made by a class statement. */
static bool type__set_name__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_str);
    py_TypeInfo* ti = tinypy_typeinfo(py_totype(argv));
    if(!ti->class_statement) return TypeError("cannot set '__name__' attribute of immutable type '%n'", ti->name);
    ti->name = py_namev(py_tosv(py_arg(1)));
    py_newnone(py_retval());
    return true;
}

static bool type__getitem__(int argc, py_Ref argv) {
    py_assign(py_retval(), argv);
    return true;
}

static bool type__or__(int argc, py_Ref argv) {
    py_assign(py_retval(), argv);
    return true;
}

static bool type__module__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_TypeInfo* ti = py_touserdata(argv);
    if(py_isnil(ti->module)) {
        py_newnone(py_retval());
    } else {
        py_ModuleInfo* mi = py_touserdata(ti->module);
        py_newstrv(py_retval(), c11_string__sv(mi->path));
    }
    return true;
}

static bool type__annotations__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_TypeInfo* ti = py_touserdata(argv);
    if(py_isnil(&ti->annotations)) {
        py_newdict(py_retval());
    } else {
        py_assign(py_retval(), &ti->annotations);
    }
    return true;
}

static bool type__subclasses__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_TypeInfo* base_ti = py_touserdata(argv);
    py_newlist(py_retval());

    for(py_Type i = 1; i < tinypy_current_vm->types.length; i++) {
        py_TypeInfo* ti = tinypy_typeinfo(i);
        if(ti->building) continue; /* not a class yet: its body is running */
        for(int j = 0; j < ti->base_count; j++) {
            if(ti->bases[j] == base_ti->index) {
                py_list_append(py_retval(), &ti->self);
                break;
            }
        }
    }
    return true;
}

static bool type__bases__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_TypeInfo* ti = py_touserdata(argv);
    py_Ref items = py_newtuple(py_retval(), ti->base_count);
    for(int i = 0; i < ti->base_count; i++) items[i] = tinypy_typeinfo(ti->bases[i])->self;
    return true;
}

static bool type__mro__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_TypeInfo* ti = py_touserdata(argv);
    py_Ref items = py_newtuple(py_retval(), ti->mro_count);
    for(int i = 0; i < ti->mro_count; i++) items[i] = tinypy_typeinfo(ti->mro[i])->self;
    return true;
}

void tinypy_object__register() {
    py_bindmagic(tp_object, __new__, tinypy__object_new);
    py_bindmagic(tp_object, __getattribute__, tinypy__object_getattribute);
    py_bindmagic(tp_object, __setattr__, tinypy__object_setattr);
    py_bindmagic(tp_object, __delattr__, tinypy__object_delattr);

    py_bindmagic(tp_object, __hash__, object__hash__);
    py_bindmagic(tp_object, __eq__, tinypy_object__eq__);
    py_bindmagic(tp_object, __ne__, tinypy_object__ne__);
    py_bindmagic(tp_object, __repr__, object__repr__);
    py_bindmagic(tp_object, __str__, tinypy__object_str);

    py_bindmagic(tp_type, __repr__, type__repr__);
    py_bindmagic(tp_type, __new__, type__new__);
    py_bindmagic(tp_type, __getitem__, type__getitem__);
    py_bindmagic(tp_type, __or__, type__or__);
    py_bindproperty(tp_type, "__module__", type__module__, NULL);

    py_bindproperty(tp_type, "__base__", type__base__, NULL);
    py_bindproperty(tp_type, "__bases__", type__bases__, NULL);
    py_bindproperty(tp_type, "__mro__", type__mro__, NULL);
    py_bindproperty(tp_type, "__name__", type__name__, type__set_name__);
    py_bindproperty(tp_object, "__dict__", object__dict__, NULL);
    py_bindproperty(tp_object, "__class__", object__class__, object__set_class__);
    py_bindproperty(tp_type, "__annotations__", type__annotations__, NULL);
    py_bindmethod(tp_type, "__subclasses__", type__subclasses__);
}
