#include "tinypy/tinypy.h"
#include "tinypy/objects/object.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/common/_generated.h"

static bool inspect_isgeneratorfunction(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_Ref obj = argv;
    if(py_istype(argv, tp_boundmethod)) {
        py_TValue* slots = PyObject__slots(argv->_obj);
        obj = &slots[1];  // callable
    }
    if(py_istype(obj, tp_function)) {
        Function* fn = py_touserdata(obj);
        py_newbool(py_retval(), fn->decl->type == FuncType_GENERATOR);
    } else {
        py_newbool(py_retval(), false);
    }
    return true;
}

static bool inspect_is_user_defined_type(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_type);
    py_TypeInfo* ti = py_touserdata(argv);
    py_newbool(py_retval(), ti->is_python);
    return true;
}

/* One (name, kind[, default]) entry; `kind` is an inspect.Parameter kind. */
static void signature_entry(py_TValue* out, py_Name name, int kind, const py_TValue* value) {
    py_TValue* entry = py_newtuple(out, value ? 3 : 2);
    py_newstr(&entry[0], py_name2str(name));
    py_newint(&entry[1], kind);
    if(value) entry[2] = *value;
}

// Returns a tuple of (name, kind[, default]) entries, in declaration order.
static bool inspect__signature_data(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(!py_istype(argv, tp_function)) {
        return ValueError("no signature found for '%t' object", argv->type);
    }
    Function* fn = py_touserdata(argv);
    FuncDecl* decl = fn->decl;
    const CodeObject* co = &decl->code;

    bool has_starred_arg = decl->starred_arg != -1;
    bool has_starred_kwarg = decl->starred_kwarg != -1;
    int total = decl->args.length + decl->kwargs.length + (int)has_starred_arg +
                (int)has_starred_kwarg;

    py_TValue* items = py_newtuple(py_retval(), total);
    int j = 0;
    int position = 0; /* parameters before `/` are positional-only (0) */
    for(int i = 0; i < decl->args.length; i++) {
        int32_t index = c11__getitem(int32_t, &decl->args, i);
        signature_entry(&items[j++],
                        c11__getitem(py_Name, &co->varnames, index),
                        position++ < decl->posonly ? 0 : 1,
                        NULL);
    }
    for(int i = 0; i < decl->kwargs.length; i++) {
        if(i == decl->kw_positional && has_starred_arg) {
            signature_entry(&items[j++],
                            c11__getitem(py_Name, &co->varnames, decl->starred_arg),
                            2,
                            NULL);
        }
        FuncDeclKwArg kv = c11__getitem(FuncDeclKwArg, &decl->kwargs, i);
        const py_TValue* value =
            kv.required ? NULL
                        : fn->defaults.type == tp_tuple ? &py_tuple_data(&fn->defaults)[i] : &kv.value;
        // the ones declared after `*` can only be passed by keyword (3)
        int kind = i >= decl->kw_positional ? 3 : position++ < decl->posonly ? 0 : 1;
        signature_entry(&items[j++], kv.key, kind, value);
    }
    if(has_starred_arg && decl->kw_positional == decl->kwargs.length) {
        signature_entry(&items[j++],
                        c11__getitem(py_Name, &co->varnames, decl->starred_arg),
                        2,
                        NULL);
    }
    if(has_starred_kwarg) {
        signature_entry(&items[j++],
                        c11__getitem(py_Name, &co->varnames, decl->starred_kwarg),
                        4,
                        NULL);
    }
    return true;
}

void tinypy__add_module_inspect() {
    py_Ref mod = py_newmodule("inspect");

    py_bindfunc(mod, "isgeneratorfunction", inspect_isgeneratorfunction);
    py_bindfunc(mod, "is_user_defined_type", inspect_is_user_defined_type);
    py_bindfunc(mod, "_signature_data", inspect__signature_data);

    if(!py_exec(kPythonLibs_inspect, "inspect.py", EXEC_MODE, mod)) {
        py_printexc();
        c11__abort("failed to execute inspect.py");
    }
}
