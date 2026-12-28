#include "tinypy/tinypy.h"

#include "tinypy/common/utils.h"
#include "tinypy/objects/object.h"
#include "tinypy/interpreter/vm.h"

/* staticmethod */

static bool staticmethod__new__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_newobject(py_retval(), tp_staticmethod, 1, 0);
    py_setslot(py_retval(), 0, py_arg(1));
    return true;
}

/* `__func__` of a staticmethod or classmethod: the function it wraps. */
static bool wrapper__func__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_assign(py_retval(), py_getslot(argv, 0));
    return true;
}

py_Type tinypy_staticmethod__register() {
    py_Type type = tinypy_newtype("staticmethod", tp_object, NULL, NULL, false, true);

    py_bindmagic(type, __new__, staticmethod__new__);
    py_bindproperty(type, "__func__", wrapper__func__, NULL);
    return type;
}

/* classmethod */
static bool classmethod__new__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_newobject(py_retval(), tp_classmethod, 1, 0);
    py_setslot(py_retval(), 0, py_arg(1));
    return true;
}

py_Type tinypy_classmethod__register() {
    py_Type type = tinypy_newtype("classmethod", tp_object, NULL, NULL, false, true);

    py_bindmagic(type, __new__, classmethod__new__);
    py_bindproperty(type, "__func__", wrapper__func__, NULL);
    return type;
}

/* boundmethod */
static bool boundmethod__self__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_assign(py_retval(), py_getslot(argv, 0));
    return true;
}

static bool boundmethod__func__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_assign(py_retval(), py_getslot(argv, 1));
    return true;
}

/* What a bound method says of its name and documentation is its function's. */
static bool boundmethod_forward(py_Ref argv, const char* name) {
    py_TValue func = *py_getslot(argv, 1);
    return py_getattr(&func, py_name(name));
}

static bool boundmethod__name__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return boundmethod_forward(argv, "__name__");
}

static bool boundmethod__qualname__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return boundmethod_forward(argv, "__qualname__");
}

static bool boundmethod__doc__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return boundmethod_forward(argv, "__doc__");
}

static bool boundmethod__eq__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!py_istype(py_arg(1), tp_boundmethod)) {
        py_newbool(py_retval(), false);
        return true;
    }
    for(int i = 0; i < 2; i++) {
        int res = py_equal(py_getslot(&argv[0], i), py_getslot(&argv[1], i));
        if(res == -1) return false;
        if(!res) {
            py_newbool(py_retval(), false);
            return true;
        }
    }
    py_newbool(py_retval(), true);
    return true;
}

static bool boundmethod__ne__(int argc, py_Ref argv) {
    bool ok = boundmethod__eq__(argc, argv);
    if(!ok) return false;
    bool res = py_tobool(py_retval());
    py_newbool(py_retval(), !res);
    return true;
}

py_Type tinypy_boundmethod__register() {
    py_Type type = tinypy_newtype("boundmethod", tp_object, NULL, NULL, false, true);
    py_bindproperty(type, "__self__", boundmethod__self__, NULL);
    py_bindproperty(type, "__func__", boundmethod__func__, NULL);
    py_bindproperty(type, "__name__", boundmethod__name__, NULL);
    py_bindproperty(type, "__qualname__", boundmethod__qualname__, NULL);
    py_bindproperty(type, "__doc__", boundmethod__doc__, NULL);
    py_bindmagic(type, __eq__, boundmethod__eq__);
    py_bindmagic(type, __ne__, boundmethod__ne__);
    return type;
}