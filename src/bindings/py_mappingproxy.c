#include "tinypy/tinypy.h"

#include "tinypy/objects/object.h"
#include "tinypy/interpreter/vm.h"
#include <stdbool.h>

void tinypy_mappingproxy__namedict(py_Ref out, py_Ref object) {
    py_newobject(out, tp_namedict, 1, 0);
    assert(object->is_ptr && PyObject__has_namespace(object->_obj));
    py_setslot(out, 0, object);
}

static bool namedict__getitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_str);
    py_Name name = py_namev(py_tosv(py_arg(1)));
    py_Ref res = py_getdict(py_getslot(argv, 0), name);
    if(!res) return KeyError(py_arg(1));
    py_assign(py_retval(), res);
    return true;
}

static bool namedict__get(int argc, py_Ref argv) {
    // get(key, default=None)
    if(argc != 2 && argc != 3) return TypeError("get() expected 1 or 2 arguments, got %d", argc - 1);
    PY_CHECK_ARG_TYPE(1, tp_str);
    py_Name name = py_namev(py_tosv(py_arg(1)));
    py_Ref res = py_getdict(py_getslot(argv, 0), name);
    if(res) {
        py_assign(py_retval(), res);
    } else if(argc == 3) {
        py_assign(py_retval(), py_arg(2));
    } else {
        py_newnone(py_retval());
    }
    return true;
}

static bool namedict__setitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(3);
    PY_CHECK_ARG_TYPE(1, tp_str);
    py_Name name = py_namev(py_tosv(py_arg(1)));
    py_setdict(py_getslot(argv, 0), name, py_arg(2));
    py_newnone(py_retval());
    return true;
}

static bool namedict__delitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_str);
    py_Name name = py_namev(py_tosv(py_arg(1)));
    if(!py_deldict(py_getslot(argv, 0), name)) return KeyError(py_arg(1));
    py_newnone(py_retval());
    return true;
}

static bool namedict__contains__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_str);
    py_Name name = py_namev(py_tosv(py_arg(1)));
    py_Ref res = py_getdict(py_getslot(argv, 0), name);
    py_newbool(py_retval(), res != NULL);
    return true;
}

static bool namedict_items_append(py_Name name, py_Ref value, void* ctx) {
    py_Ref list = ctx;
    py_Ref slot = py_list_emplace(list);
    py_Ref p = py_newtuple(slot, 2);
    p[0] = *py_name2ref(name);
    p[1] = *value;
    return true;
}

static bool namedict_items(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_Ref object = py_getslot(argv, 0);
    py_newlist(py_retval());
    py_applydict(object, namedict_items_append, py_retval());
    return true;
}

static bool namedict_keys_append(py_Name name, py_Ref value, void* ctx) {
    (void)value;
    py_list_append(ctx, py_name2ref(name));
    return true;
}

static bool namedict_values_append(py_Name name, py_Ref value, void* ctx) {
    (void)name;
    py_list_append(ctx, value);
    return true;
}

static bool namedict_keys(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newlist(py_retval());
    py_applydict(py_getslot(argv, 0), namedict_keys_append, py_retval());
    return true;
}

static bool namedict_values(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newlist(py_retval());
    py_applydict(py_getslot(argv, 0), namedict_values_append, py_retval());
    return true;
}

static bool namedict__iter__(int argc, py_Ref argv) {
    if(!namedict_keys(argc, argv)) return false;
    py_StackRef keys = py_pushtmp();
    *keys = *py_retval();
    bool ok = py_iter(keys);
    py_pop();
    return ok;
}

static bool namedict_count(py_Name name, py_Ref value, void* ctx) {
    (void)name;
    (void)value;
    ++*(int*)ctx;
    return true;
}

static bool namedict__len__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    int count = 0;
    py_applydict(py_getslot(argv, 0), namedict_count, &count);
    py_newint(py_retval(), count);
    return true;
}

static bool namedict_copy_item(py_Name name, py_Ref value, void* ctx) {
    return py_dict_setitem(ctx, py_name2ref(name), value);
}

/* A dict with the same items (`copy()`, and what comparing and printing use). */
static bool namedict_copy(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_StackRef dict = py_pushtmp();
    py_newdict(dict);
    bool ok = py_applydict(py_getslot(argv, 0), namedict_copy_item, dict);
    if(ok) *py_retval() = *dict;
    py_pop();
    return ok;
}

static bool namedict__repr__(int argc, py_Ref argv) {
    if(!namedict_copy(argc, argv)) return false;
    py_StackRef dict = py_pushtmp();
    *dict = *py_retval();
    bool ok = py_repr(dict);
    py_pop();
    return ok;
}

static bool namedict__eq__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_StackRef sides = py_pushtmp();
    py_newnone(py_pushtmp());
    if(!namedict_copy(1, argv)) return false;
    sides[0] = *py_retval();
    sides[1] = argv[1];
    if(argv[1].type == tp_namedict) {
        if(!namedict_copy(1, &argv[1])) return false;
        sides[1] = *py_retval();
    }
    int equal = py_equal(&sides[0], &sides[1]);
    py_shrink(2);
    if(equal < 0) return false;
    py_newbool(py_retval(), equal == 1);
    return true;
}

static bool namedict_update_item(py_Ref key, py_Ref value, void* ctx) {
    if(!py_checkstr(key)) return false;
    py_setdict(ctx, py_namev(py_tosv(key)), value);
    return true;
}

static bool namedict_update(int argc, py_Ref argv) {
    // update(other): a mapping or an iterable of pairs
    PY_CHECK_ARGC(2);
    py_StackRef other = py_pushtmp();
    *other = argv[1];
    if(argv[1].type == tp_namedict) {
        if(!namedict_copy(1, &argv[1])) return false;
        *other = *py_retval();
    } else if(!py_isinstance(other, tp_dict)) {
        if(!py_tpcall(tp_dict, 1, other)) return false;
        *other = *py_retval();
    }
    bool ok = py_dict_apply(other, namedict_update_item, py_getslot(argv, 0));
    py_pop();
    py_newnone(py_retval());
    return ok;
}

static bool namedict_pop(int argc, py_Ref argv) {
    // pop(key[, default])
    if(argc != 2 && argc != 3) return TypeError("pop() expected 1 or 2 arguments, got %d", argc - 1);
    PY_CHECK_ARG_TYPE(1, tp_str);
    py_Name name = py_namev(py_tosv(py_arg(1)));
    py_Ref res = py_getdict(py_getslot(argv, 0), name);
    if(res == NULL) {
        if(argc == 2) return KeyError(py_arg(1));
        py_assign(py_retval(), py_arg(2));
        return true;
    }
    py_assign(py_retval(), res);
    py_deldict(py_getslot(argv, 0), name);
    return true;
}

static bool namedict_setdefault(int argc, py_Ref argv) {
    // setdefault(key, default=None)
    if(argc != 2 && argc != 3) return TypeError("setdefault() expected 1 or 2 arguments, got %d", argc - 1);
    PY_CHECK_ARG_TYPE(1, tp_str);
    py_Name name = py_namev(py_tosv(py_arg(1)));
    py_Ref res = py_getdict(py_getslot(argv, 0), name);
    if(res == NULL) {
        if(argc == 3) py_assign(py_retval(), py_arg(2));
        else py_newnone(py_retval());
        py_StackRef value = py_pushtmp();
        *value = *py_retval();
        py_setdict(py_getslot(argv, 0), name, value);
        py_assign(py_retval(), value);
        py_pop();
        return true;
    }
    py_assign(py_retval(), res);
    return true;
}

static bool namedict_clear(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_Ref object = py_getslot(argv, 0);
    py_cleardict(object);
    py_newnone(py_retval());
    return true;
}

py_Type tinypy_namedict__register() {
    py_Type type = tinypy_newtype("namedict", tp_object, NULL, NULL, false, true);

    py_bindmagic(type, __getitem__, namedict__getitem__);
    py_bindmagic(type, __setitem__, namedict__setitem__);
    py_bindmagic(type, __delitem__, namedict__delitem__);
    py_bindmagic(type, __contains__, namedict__contains__);
    py_setdict(py_tpobject(type), __hash__, py_None());
    py_bindmagic(type, __iter__, namedict__iter__);
    py_bindmagic(type, __len__, namedict__len__);
    py_bindmagic(type, __eq__, namedict__eq__);
    py_bindmagic(type, __repr__, namedict__repr__);
    py_bindmethod(type, "items", namedict_items);
    py_bindmethod(type, "keys", namedict_keys);
    py_bindmethod(type, "values", namedict_values);
    py_bindmethod(type, "copy", namedict_copy);
    py_bindmethod(type, "update", namedict_update);
    py_bindmethod(type, "pop", namedict_pop);
    py_bindmethod(type, "setdefault", namedict_setdefault);
    py_bindmethod(type, "clear", namedict_clear);
    py_bindmethod(type, "get", namedict__get);
    return type;
}
