#include "tinypy/tinypy.h"

#include "tinypy/common/utils.h"
#include "tinypy/common/xxhash.h"
#include "tinypy/common/sstream.h"
#include "tinypy/objects/object.h"
#include "tinypy/objects/iterator.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/types.h"
#include <limits.h>

py_ObjectRef py_newtuple(py_OutRef out, int n) {
    VM* vm = tinypy_current_vm;
    PyObject* obj = ManagedHeap__gcnew(&vm->heap, tp_tuple, n, 0);
    out->type = tp_tuple;
    out->is_ptr = true;
    out->_obj = obj;
    return PyObject__slots(obj);
}

py_Ref py_tuple_getitem(py_Ref self, int i) { return py_getslot(self, i); }

py_Ref py_tuple_data(py_Ref self) { return PyObject__slots(self->_obj); }

void py_tuple_setitem(py_Ref self, int i, py_Ref val) { py_setslot(self, i, val); }

int py_tuple_len(py_Ref self) { return self->_obj->slots; }

//////////////
static bool tuple__add__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!py_isinstance(py_arg(0), tp_tuple) || !py_isinstance(py_arg(1), tp_tuple)) {
        py_newnotimplemented(py_retval());
        return true;
    }
    int lhs_length = py_tuple_len(py_arg(0));
    int rhs_length = py_tuple_len(py_arg(1));
    py_Ref p = py_newtuple(py_retval(), lhs_length + rhs_length);
    for(int i = 0; i < lhs_length; i++) {
        p[i] = *py_tuple_getitem(py_arg(0), i);
    }
    for(int i = 0; i < rhs_length; i++) {
        p[lhs_length + i] = *py_tuple_getitem(py_arg(1), i);
    }
    return true;
}

static bool tuple__mul__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!py_checkinstance(py_arg(0), tp_tuple)) return false;
    py_Ref count = py_arg(1);
    py_i64 n;
    if(py_isint(count)) {
        n = py_toint(count);
    } else if(py_isbool(count)) {
        n = py_tobool(count);
    } else {
        py_newnotimplemented(py_retval());
        return true;
    }

    const int size = py_tuple_len(argv);
    if(size == 0 || n == 1) {
        py_assign(py_retval(), argv);
        return true;
    }
    if(n <= 0) {
        py_newtuple(py_retval(), 0);
        return true;
    }
    /* Large-object accounting uses signed int byte sizes. Check both the
     * element count and header/alignment before multiplying or allocating. */
    const size_t max_length = ((size_t)INT_MAX - sizeof(PyObject) - 7u) / sizeof(py_TValue);
    if((uint64_t)n > max_length / (unsigned)size)
        return ValueError("repeated tuple is too long");
    const int length = (int)n * size;
    py_Ref data = py_newtuple(py_retval(), length);
    /* Fetch the source after allocation. No calls that can run Python or
     * collect are made while copying the shallow element references. */
    memcpy(data, py_tuple_data(argv), (size_t)size * sizeof(py_TValue));
    int copied = size;
    while(copied < length) {
        const int chunk = copied < length - copied ? copied : length - copied;
        memcpy(data + copied, data, (size_t)chunk * sizeof(py_TValue));
        copied += chunk;
    }
    return true;
}

bool tinypy_tuple__len__(int argc, py_Ref argv) {
    py_newint(py_retval(), py_tuple_len(argv));
    return true;
}

static bool tuple__repr__(int argc, py_Ref argv) {
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    c11_sbuf__write_char(&buf, '(');
    int length = py_tuple_len(argv);
    for(int i = 0; i < length; i++) {
        py_TValue* val = py_getslot(argv, i);
        bool ok = py_repr(val);
        if(!ok) {
            c11_sbuf__dtor(&buf);
            return false;
        }
        c11_sbuf__write_sv(&buf, py_tosv(py_retval()));
        if(i != length - 1) c11_sbuf__write_cstr(&buf, ", ");
    }
    if(length == 1) c11_sbuf__write_char(&buf, ',');
    c11_sbuf__write_char(&buf, ')');
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

/* A tuple of `n` items whose type is `cls`, tuple or a class derived from it:
 * the same object, items in its slots (so it has no room for attributes). */
static py_ObjectRef tuple_alloc(py_OutRef out, py_Type cls, int n) {
    PyObject* obj = ManagedHeap__gcnew(&tinypy_current_vm->heap, cls, n, 0);
    out->type = cls;
    out->is_ptr = true;
    out->_obj = obj;
    return PyObject__slots(obj);
}

static bool tuple__new__(int argc, py_Ref argv) {
    const py_Type cls = py_totype(argv);
    if(argc == 1 + 0) {
        tuple_alloc(py_retval(), cls, 0);
        return true;
    }
    if(argc == 1 + 1) {
        bool ok = py_tpcall(tp_list, 1, py_arg(1));
        if(!ok) return false;
        py_Ref tmp = py_pushtmp();
        *tmp = *py_retval();  // backup the list
        int length = py_list_len(tmp);
        py_Ref p = tuple_alloc(py_retval(), cls, length);
        for(int i = 0; i < length; i++) {
            tinypy_list_read(tmp, i, &p[i]);
        }
        py_pop();
        return true;
    }
    return TypeError("tuple() takes at most 1 argument");
}

bool tinypy_tuple__getitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    int length = py_tuple_len(argv);
    py_Ref _1 = py_arg(1);
    if(_1->type == tp_int) {
        int index = py_toint(py_arg(1));
        if(!tinypy__normalize_index_of(&index, length, "tuple index")) return false;
        *py_retval() = *py_getslot(argv, index);
        return true;
    } else if(_1->type == tp_slice) {
        int start, stop, step;
        bool ok = tinypy__parse_int_slice(_1, length, &start, &stop, &step);
        if(!ok) return false;
        py_Ref tmp = py_pushtmp();
        py_newlist(tmp);
        TINYPY_SLICE_LOOP(i, start, stop, step) py_list_append(tmp, py_getslot(argv, i));
        // convert list to tuple
        py_Ref p = py_newtuple(py_retval(), py_list_len(tmp));
        for(int i = 0; i < py_tuple_len(py_retval()); i++) {
            tinypy_list_read(tmp, i, &p[i]);
        }
        py_pop();
        return true;
    } else {
        return TypeError("tuple indices must be integers");
    }
}

static bool tuple__eq__(int argc, py_Ref argv) {
    return tinypy_wrapper__arrayequal(tp_tuple, argc, argv);
}

static bool tuple__ne__(int argc, py_Ref argv) {
    if(!tuple__eq__(argc, argv)) return false;
    if(py_isbool(py_retval())) {
        bool res = py_tobool(py_retval());
        py_newbool(py_retval(), !res);
    }
    return true;
}

static bool tuple__lt__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!py_isinstance(py_arg(1), tp_tuple)) {
        py_newnotimplemented(py_retval());
        return true;
    }
    py_TValue *p0, *p1;
    int lhs_length = py_tuple_len(py_arg(0));
    int rhs_length = py_tuple_len(py_arg(1));
    p0 = py_tuple_data(py_arg(0));
    p1 = py_tuple_data(py_arg(1));
    int length = lhs_length < rhs_length ? lhs_length : rhs_length;
    for(int i = 0; i < length; i++) {
        int res_lt = py_less(p0 + i, p1 + i);
        if(res_lt == -1) return false;
        if(res_lt) {
            py_newbool(py_retval(), true);
            return true;
        } else {
            int res_eq = py_equal(p0 + i, p1 + i);
            if(res_eq == -1) return false;
            if(!res_eq) {
                py_newbool(py_retval(), false);
                return true;
            }
        }
    }
    py_newbool(py_retval(), lhs_length < rhs_length);
    return true;
}

bool tinypy_tuple__iter__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    tuple_iterator* ud = py_newobject(py_retval(), tp_tuple_iterator, 1, sizeof(tuple_iterator));
    ud->p = py_tuple_data(argv);
    ud->length = py_tuple_len(argv);
    ud->index = 0;
    py_setslot(py_retval(), 0, argv);  // keep a reference to the object
    return true;
}

static bool tuple__contains__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    return tinypy_arraycontains(py_arg(0), py_arg(1));
}

static bool tuple_index(int argc, py_Ref argv) {
    // index(value, start=0, stop=len)
    if(argc < 2 || argc > 4) return TypeError("index() takes 1 to 3 arguments (%d given)", argc - 1);
    int length = py_tuple_len(argv);
    int start = 0, stop = length;
    for(int i = 2; i < argc; i++) {
        PY_CHECK_ARG_TYPE(i, tp_int);
        py_i64 bound = py_toint(py_arg(i));
        if(bound < 0) bound += length;
        if(bound < 0) bound = 0;
        if(bound > length) bound = length;
        if(i == 2) start = (int)bound;
        else stop = (int)bound;
    }
    for(int i = start; i < stop && i < py_tuple_len(argv); i++) {
        int equal = py_equal(py_tuple_getitem(argv, i), py_arg(1));
        if(equal < 0) return false;
        if(equal) {
            py_newint(py_retval(), i);
            return true;
        }
    }
    return ValueError("tuple.index(x): x not in tuple");
}

static bool tuple_count(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    int count = 0;
    for(int i = 0; i < py_tuple_len(argv); i++) {
        int equal = py_equal(py_tuple_getitem(argv, i), py_arg(1));
        if(equal < 0) return false;
        count += equal;
    }
    py_newint(py_retval(), count);
    return true;
}

static bool tuple__hash__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    int length = py_tuple_len(argv);
    py_TValue* data = py_tuple_data(argv);
    XXH3_state_t state;
    XXH3_INITSTATE(&state);
    XXH3_64bits_reset(&state);
    for(int i = 0; i < length; i++) {
        py_i64 y;
        if(!py_hash(&data[i], &y)) return false;
        XXH64_canonical_t bytes;
        XXH64_canonicalFromHash(&bytes, (uint64_t)y);
        XXH3_64bits_update(&state, &bytes, sizeof(bytes));
    }
    py_newint(py_retval(), (py_i64)XXH3_64bits_digest(&state));
    return true;
}

py_Type tinypy_tuple__register() {
    py_Type type = tinypy_newtype("tuple", tp_object, NULL, NULL, false, false);

    py_bindmagic(type, __add__, tuple__add__);
    py_bindmagic(type, __mul__, tuple__mul__);
    py_bindmagic(type, __rmul__, tuple__mul__);
    py_bindmagic(type, __len__, tinypy_tuple__len__);
    py_bindmagic(type, __repr__, tuple__repr__);
    py_bindmagic(type, __new__, tuple__new__);
    py_bindmagic(type, __getitem__, tinypy_tuple__getitem__);
    py_bindmagic(type, __eq__, tuple__eq__);
    py_bindmagic(type, __ne__, tuple__ne__);
    py_bindmagic(type, __lt__, tuple__lt__);
    py_bindmagic(type, __iter__, tinypy_tuple__iter__);
    py_bindmagic(type, __contains__, tuple__contains__);
    py_bindmagic(type, __hash__, tuple__hash__);
    py_bindmethod(type, "index", tuple_index);
    py_bindmethod(type, "count", tuple_count);
    return type;
}
