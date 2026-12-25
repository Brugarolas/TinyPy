#include "tinypy/tinypy.h"
#include "tinypy/objects/object.h"
#include "tinypy/objects/iterator.h"
#include "tinypy/interpreter/bindings.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/types.h"

int tinypy_arrayview(py_Ref self, py_TValue** p) {
    if(self->type == tp_list) {
        *p = py_list_data(self);
        return py_list_len(self);
    }
    if(self->type == tp_tuple) {
        *p = PyObject__slots(self->_obj);
        return py_tuple_len(self);
    }
    /* Classes derived from list or tuple keep their layout. */
    if(self->is_ptr && tinypy_typeinfo(self->type)->class_statement) {
        if(py_isinstance(self, tp_list)) {
            *p = py_list_data(self);
            return py_list_len(self);
        }
        if(py_isinstance(self, tp_tuple)) {
            *p = PyObject__slots(self->_obj);
            return py_tuple_len(self);
        }
    }
    return -1;
}

bool tinypy_wrapper__arrayequal(py_Type type, int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!py_isinstance(py_arg(1), type)) {
        py_newnotimplemented(py_retval());
        return true;
    }
    int lhs_length = type == tp_list ? py_list_len(py_arg(0)) : py_tuple_len(py_arg(0));
    int rhs_length = type == tp_list ? py_list_len(py_arg(1)) : py_tuple_len(py_arg(1));
    assert(lhs_length != -1 && rhs_length != -1);
    if(lhs_length != rhs_length) {
        py_newbool(py_retval(), false);
        return true;
    }
    for(int i = 0; i < lhs_length; i++) {
        py_TValue a, b;
        if(type == tp_list) {
            tinypy_list_read(py_arg(0), i, &a);
            tinypy_list_read(py_arg(1), i, &b);
        } else {
            a = *py_tuple_getitem(py_arg(0), i);
            b = *py_tuple_getitem(py_arg(1), i);
        }
        int res = py_equal(&a, &b);
        if(res == -1) return false;
        if(!res) {
            py_newbool(py_retval(), false);
            return true;
        }
    }
    py_newbool(py_retval(), true);
    return true;
}

/* Lexicographic order of two lists or two tuples: the first pair of items
 * that differ decides, else the lengths. `op`: 0 <, 1 <=, 2 >, 3 >=. */
bool tinypy_wrapper__arraycompare(py_Type type, int op, int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!py_isinstance(py_arg(1), type)) {
        py_newnotimplemented(py_retval());
        return true;
    }
    for(int i = 0;; i++) {
        /* Reloaded each time: comparing items runs code that may resize a list. */
        const int lhs_length = type == tp_list ? py_list_len(py_arg(0)) : py_tuple_len(py_arg(0));
        const int rhs_length = type == tp_list ? py_list_len(py_arg(1)) : py_tuple_len(py_arg(1));
        if(i >= lhs_length || i >= rhs_length) {
            py_newbool(py_retval(), op == 0 ? lhs_length < rhs_length : op == 1 ? lhs_length <= rhs_length :
                                    op == 2 ? lhs_length > rhs_length : lhs_length >= rhs_length);
            return true;
        }
        py_StackRef pair = py_pushtmp();
        py_newnone(py_pushtmp());
        if(type == tp_list) {
            tinypy_list_read(py_arg(0), i, &pair[0]);
            tinypy_list_read(py_arg(1), i, &pair[1]);
        } else {
            pair[0] = *py_tuple_getitem(py_arg(0), i);
            pair[1] = *py_tuple_getitem(py_arg(1), i);
        }
        int equal = py_equal(&pair[0], &pair[1]);
        bool ok = equal >= 0;
        if(ok && !equal) {
            ok = op == 0 ? py_lt(&pair[0], &pair[1]) : op == 1 ? py_le(&pair[0], &pair[1]) :
                 op == 2 ? py_gt(&pair[0], &pair[1]) : py_ge(&pair[0], &pair[1]);
            py_shrink(2);
            return ok;
        }
        py_shrink(2);
        if(!ok) return false;
    }
}

bool tinypy_arraycontains(py_Ref self, py_Ref val) {
    bool list = self->type == tp_list || (self->type != tp_tuple && py_isinstance(self, tp_list));
    if(!list && self->type != tp_tuple && !py_isinstance(self, tp_tuple))
        return TypeError("expected list or tuple, got %t", self->type);
    int length = list ? py_list_len(self) : py_tuple_len(self);
    for(int i = 0; i < length; i++) {
        py_TValue value;
        if(list)
            tinypy_list_read(self, i, &value);
        else
            value = *py_tuple_getitem(self, i);
        int res = py_equal(&value, val);
        if(res == -1) return false;
        if(res) {
            py_newbool(py_retval(), true);
            return true;
        }
    }
    py_newbool(py_retval(), false);
    return true;
}

TINYPY_DEFINE_NEXT_WRAPPER(list_iterator)

int list_iterator__iternext(py_Ref self) {
    list_iterator* ud = py_touserdata(self);
    if(ud->index < ud->vec->length) {
        List__load((List*)ud->vec, ud->index, py_retval());
        ud->index++;
        return 1;
    }
    py_newnil(py_retval());
    return 0;
}

TINYPY_DEFINE_NEXT_WRAPPER(tuple_iterator)

int tuple_iterator__iternext(py_Ref self) {
    tuple_iterator* ud = py_touserdata(self);
    if(ud->index < ud->length) {
        py_assign(py_retval(), ud->p + ud->index);
        ud->index++;
        return 1;
    }
    py_newnil(py_retval());
    return 0;
}

py_Type tinypy_list_iterator__register() {
    py_Type type = tinypy_newtype("list_iterator", tp_object, NULL, NULL, false, true);
    py_bindmagic(type, __iter__, tinypy_wrapper__self);
    py_bindmagic(type, __next__, list_iterator__next__);
    return type;
}

py_Type tinypy_tuple_iterator__register() {
    py_Type type = tinypy_newtype("tuple_iterator", tp_object, NULL, NULL, false, true);
    py_bindmagic(type, __iter__, tinypy_wrapper__self);
    py_bindmagic(type, __next__, tuple_iterator__next__);
    return type;
}
