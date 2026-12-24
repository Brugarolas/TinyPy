#include "tinypy/tinypy.h"
#include "tinypy/common/sstream.h"
#include "tinypy/objects/exception.h"
#include "tinypy/interpreter/vm.h"

static char* traceback_formatexc() {
    // A nested try body or a helper call must not hide the active handler.
    py_Ref exc = Frame__handled_exception(tinypy_current_vm->top_frame);
    return exc ? formatexc_internal(exc) : NULL;
}

static bool traceback_format_exc(int argc, py_Ref argv) {
    PY_CHECK_ARGC(0);
    char* res = traceback_formatexc();
    if(res) {
        py_newstr(py_retval(), res);
        py_free(res);
    } else {
        py_newnone(py_retval());
    }
    return true;
}

static bool traceback_print_exc(int argc, py_Ref argv) {
    PY_CHECK_ARGC(0);
    char* res = traceback_formatexc();
    if(res) {
        tinypy_current_vm->callbacks.print(res);
        tinypy_current_vm->callbacks.print("\n");
        py_free(res);
    }
    py_newnone(py_retval());
    return true;
}

/* The exception of `f(exc)` or the old `f(type, exc, tb)`; NULL with TypeError set. */
static py_Ref traceback_exception_arg(int argc, py_Ref argv) {
    if(argc != 1 && argc != 3) {
        TypeError("expected an exception, or (type, exception, traceback)");
        return NULL;
    }
    py_Ref exc = argc == 3 ? &argv[1] : &argv[0];
    if(!py_isinstance(exc, tp_BaseException)) {
        TypeError("expected an exception, not '%t'", exc->type);
        return NULL;
    }
    return exc;
}

/* format_exception(exc): the text print_exception writes, as a list of one string. */
static bool traceback_format_exception(int argc, py_Ref argv) {
    py_Ref exc = traceback_exception_arg(argc, argv);
    if(!exc) return false;
    char* res = formatexc_internal(exc);
    py_StackRef text = py_pushtmp();
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    c11_sbuf__write_cstr(&buf, res);
    c11_sbuf__write_char(&buf, '\n');
    py_free(res);
    c11_sbuf__py_submit(&buf, text);
    py_newlist(py_retval());
    py_list_append(py_retval(), text);
    py_pop();
    return true;
}

static bool traceback_print_exception(int argc, py_Ref argv) {
    py_Ref exc = traceback_exception_arg(argc, argv);
    if(!exc) return false;
    char* res = formatexc_internal(exc);
    tinypy_current_vm->callbacks.print(res);
    tinypy_current_vm->callbacks.print("\n");
    py_free(res);
    py_newnone(py_retval());
    return true;
}

static bool traceback_check_tb(py_Ref tb) {
    if(py_isnone(tb) || py_istype(tb, tp_traceback)) return true;
    return TypeError("expected a traceback or None, not '%t'", tb->type);
}

/* format_tb(tb): one string per frame, outermost first. */
static bool traceback_format_tb(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(!traceback_check_tb(argv)) return false;
    py_StackRef list = py_pushtmp();
    py_StackRef text = py_pushtmp();
    py_newlist(list);
    for(py_Ref tb = argv; !py_isnone(tb); tb = py_getslot(tb, 0)) {
        c11_sbuf buf;
        c11_sbuf__ctor(&buf);
        tinypy_traceback_write(tb, &buf);
        c11_sbuf__write_char(&buf, '\n');
        c11_sbuf__py_submit(&buf, text);
        py_list_append(list, text);
    }
    *py_retval() = *list;
    py_shrink(2);
    return true;
}

static bool traceback_print_tb(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(!traceback_check_tb(argv)) return false;
    for(py_Ref tb = argv; !py_isnone(tb); tb = py_getslot(tb, 0)) {
        c11_sbuf buf;
        c11_sbuf__ctor(&buf);
        tinypy_traceback_write(tb, &buf);
        c11_sbuf__write_char(&buf, '\n');
        c11_string* text = c11_sbuf__submit(&buf);
        tinypy_current_vm->callbacks.print(text->data);
        c11_string__delete(text);
    }
    py_newnone(py_retval());
    return true;
}

/* extract_tb(tb): (filename, lineno, name, line) per frame, outermost first. */
static bool traceback_extract_tb(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(!traceback_check_tb(argv)) return false;
    py_StackRef list = py_pushtmp();
    py_StackRef entry = py_pushtmp();
    py_StackRef item = py_pushtmp();
    py_newlist(list);
    for(py_Ref tb = argv; !py_isnone(tb); tb = py_getslot(tb, 0)) {
        const Traceback* record = py_touserdata(tb);
        py_newtuple(entry, 4);
        for(int i = 0; i < 4; i++) py_tuple_setitem(entry, i, py_None());
        py_newstr(item, record->src->filename->data);
        py_tuple_setitem(entry, 0, item);
        py_newint(item, record->lineno);
        py_tuple_setitem(entry, 1, item);
        py_Ref name = py_getslot(tb, 1);
        if(py_isstr(name)) *item = *name;
        else py_newstr(item, "<module>");
        py_tuple_setitem(entry, 2, item);
        const char *st = NULL, *ed = NULL;
        if(SourceData__get_line(record->src, record->lineno, &st, &ed)) {
            while(st < ed && (*st == ' ' || *st == '\t')) st++;
            while(ed > st && (ed[-1] == ' ' || ed[-1] == '\t' || ed[-1] == '\r' || ed[-1] == '\n')) ed--;
            py_newstrv(item, (c11_sv){st, (int)(ed - st)});
            py_tuple_setitem(entry, 3, item);
        }
        py_list_append(list, entry);
    }
    *py_retval() = *list;
    py_shrink(3);
    return true;
}

void tinypy__add_module_traceback() {
    py_Ref mod = py_newmodule("traceback");

    py_bindfunc(mod, "format_exc", traceback_format_exc);
    py_bindfunc(mod, "print_exc", traceback_print_exc);
    py_bindfunc(mod, "format_exception", traceback_format_exception);
    py_bindfunc(mod, "print_exception", traceback_print_exception);
    py_bindfunc(mod, "format_tb", traceback_format_tb);
    py_bindfunc(mod, "print_tb", traceback_print_tb);
    py_bindfunc(mod, "extract_tb", traceback_extract_tb);
}
