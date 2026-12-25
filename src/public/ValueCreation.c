#include "tinypy/common/str.h"
#include "tinypy/common/vector.h"
#include "tinypy/tinypy.h"

#include "tinypy/common/utils.h"
#include "tinypy/objects/object.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/compiler/compiler.h"

void(py_newint)(py_OutRef out, py_i64 val) {
    out->type = tp_int;
    out->is_ptr = false;
    out->_i64 = val;
}

void py_newtrivial(py_OutRef out, py_Type type, void* data, int size) {
    assert(size <= (int)sizeof(out->_chars));
    // A trivial value is kept, compared and pickled as its raw bytes, so all of
    // them are set: zero first, which leaves `is_ptr` false and covers the padding
    // after it, `extra` and whatever of the 8 bytes payload `data` does not fill.
    // Only what is not zero is assigned after that. A caller that tags the value
    // through `extra` sets it after this call.
    memset(out, 0, sizeof(py_TValue));
    out->type = type;
    memcpy(&out->_chars, data, size);
}

void(py_newfloat)(py_OutRef out, py_f64 val) {
    out->type = tp_float;
    out->is_ptr = false;
    out->_f64 = val;
}

void(py_newbool)(py_OutRef out, bool val) {
    out->type = tp_bool;
    out->is_ptr = false;
    out->_bool = val;
}

void py_newstr(py_OutRef out, const char* data) { py_newstrv(out, (c11_sv){data, strlen(data)}); }

char* py_newstrn(py_OutRef out, int size) {
    if(size <= TINYPY_INLINE_STR_MAX) {
        out->type = tp_str;
        out->is_ptr = false;
        c11_string* ud = (c11_string*)(&out->extra);
        c11_string__ctor3(ud, size);
        return ud->data;
    }
    ManagedHeap* heap = &tinypy_current_vm->heap;
    int total_size = TINYPY_HEAP_STR_PREFIX + (int)sizeof(c11_string) + size + 1;
    PyObject* obj = ManagedHeap__gcnew(heap, tp_str, 0, total_size);
    int32_t* length = PyObject__userdata(obj);
    *length = TINYPY_STR_LENGTH_UNKNOWN;
    c11_string* ud = (c11_string*)((char*)length + TINYPY_HEAP_STR_PREFIX);
    c11_string__ctor3(ud, size);
    out->type = tp_str;
    out->is_ptr = true;
    out->_obj = obj;
    return ud->data;
}

void py_newstrv(py_OutRef out, c11_sv sv) {
    char* data = py_newstrn(out, sv.size);
    memcpy(data, sv.data, sv.size);
}

void py_newfstr(py_OutRef out, const char* fmt, ...) {
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    va_list args;
    va_start(args, fmt);
    tinypy_vsprintf(&buf, fmt, args);
    va_end(args);
    c11_sbuf__py_submit(&buf, out);
}

unsigned char* py_newbytes(py_OutRef out, int size) {
    ManagedHeap* heap = &tinypy_current_vm->heap;
    // 4 bytes size + data
    PyObject* obj = ManagedHeap__gcnew(heap, tp_bytes, 0, sizeof(c11_bytes) + size);
    c11_bytes* ud = PyObject__userdata(obj);
    ud->size = size;
    out->type = tp_bytes;
    out->is_ptr = true;
    out->_obj = obj;
    return ud->data;
}

void(py_newnone)(py_OutRef out) {
    out->type = tp_NoneType;
    out->is_ptr = false;
}

void py_newnotimplemented(py_OutRef out) {
    out->type = tp_NotImplementedType;
    out->is_ptr = false;
}

void py_newellipsis(py_OutRef out) {
    out->type = tp_ellipsis;
    out->is_ptr = false;
}

void(py_newnil)(py_OutRef out) {
    out->type = tp_nil;
    out->is_ptr = false;
}

void py_newnativefunc(py_OutRef out, py_CFunction f) {
    out->type = tp_nativefunc;
    out->is_ptr = false;
    out->_cfunc = f;
}

/*
 * The declaration of a native function's signature, read here when it has the
 * plain form the bindings use: `name(a, b=1, /, *rest, c, d='x', **kw)` with
 * defaults that are None, True, False, `...`, a number or a quoted string.
 * A VM binds dozens of these when it starts, and each was a run of the whole
 * compiler on `def <sig>: pass`. NULL for any other form: the compiler reads it.
 */
static bool sig_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static const char* sig_spaces(const char* p) {
    while(*p == ' ') p++;
    return p;
}

/* A default value at `p`; NULL when it is not one of the plain literals. */
static const char* sig_literal(const char* p, py_TValue* out) {
    if(*p == '\'' || *p == '"') {
        const char quote = *p++;
        char text[64];
        int n = 0;
        while(*p != quote) {
            if(*p == '\0' || n == (int)sizeof(text) - 1) return NULL;
            char c = *p++;
            if(c == '\\') {
                c = *p++;
                if(c == 'n') c = '\n';
                else if(c == 't') c = '\t';
                else if(c == 'r') c = '\r';
                else if(c != '\\' && c != '\'' && c != '"') return NULL;
            }
            text[n++] = c;
        }
        py_newstrv(out, (c11_sv){text, n});
        return p + 1;
    }
    if(strncmp(p, "...", 3) == 0) {
        py_newellipsis(out);
        return p + 3;
    }
    if((*p >= '0' && *p <= '9') || (*p == '-' && p[1] >= '0' && p[1] <= '9')) {
        char* end;
        const long long whole = strtoll(p, &end, 10);
        if(*end == '.' || *end == 'e' || *end == 'E') {
            py_newfloat(out, strtod(p, &end));
        } else if(sig_ident_char(*end)) {
            return NULL; /* 0x10, 1_000...: the compiler's business */
        } else {
            py_newint(out, whole);
        }
        return end;
    }
    const char* end = p;
    while(sig_ident_char(*end)) end++;
    const size_t length = (size_t)(end - p);
    if(length == 4 && memcmp(p, "None", 4) == 0) py_newnone(out);
    else if(length == 4 && memcmp(p, "True", 4) == 0) py_newbool(out, true);
    else if(length == 5 && memcmp(p, "False", 5) == 0) py_newbool(out, false);
    else return NULL;
    return end;
}

static FuncDecl_ signature_decl(const char* sig) {
    const char* p = sig_spaces(sig);
    const char* name = p;
    while(sig_ident_char(*p)) p++;
    if(p == name || *p != '(') return NULL;
    VM* vm = tinypy_current_vm;
    if(vm->bind_source == NULL) vm->bind_source = SourceData__rcnew(NULL, "<bind>", EXEC_MODE, false);
    FuncDecl_ decl = FuncDecl__rcnew(vm->bind_source, (c11_sv){name, (int)(p - name)});
    bool has_default = false, has_star = false, bare_star = false, has_slash = false, has_kwargs = false;
    p = sig_spaces(p + 1);
    while(*p != ')') {
        if(has_kwargs) goto reject;
        if(*p == '/') {
            if(has_slash || has_star || decl->args.length + decl->kwargs.length == 0) goto reject;
            has_slash = true;
            FuncDecl__seal_positional_only(decl);
            p = sig_spaces(p + 1);
        } else {
            bool starred = false;
            if(p[0] == '*' && p[1] == '*') {
                if(bare_star) goto reject;
                has_kwargs = true;
                p += 2;
            } else if(*p == '*') {
                if(has_star) goto reject;
                has_star = true;
                p = sig_spaces(p + 1);
                if(sig_ident_char(*p)) starred = true;
                else bare_star = true;
            }
            if(!bare_star || has_kwargs || sig_ident_char(*p)) {
                const char* start = p;
                while(sig_ident_char(*p)) p++;
                if(p == start || (*start >= '0' && *start <= '9')) goto reject;
                const py_Name param = py_namev((c11_sv){start, (int)(p - start)});
                if(FuncDecl__is_duplicated_arg(decl, param)) goto reject;
                p = sig_spaces(p);
                if(*p == ':') {
                    /* an annotation: nothing keeps it */
                    int depth = 0;
                    for(p++; *p != '\0' && (depth > 0 || (*p != ',' && *p != '=' && *p != ')')); p++) {
                        if(*p == '[' || *p == '(') depth++;
                        else if(*p == ']' || *p == ')') depth--;
                        else if(*p == '\'' || *p == '"') goto reject;
                    }
                }
                if(starred) {
                    FuncDecl__add_starred_arg(decl, param);
                } else if(has_kwargs) {
                    FuncDecl__add_starred_kwarg(decl, param);
                } else if(*p == '=') {
                    py_TValue value;
                    p = sig_literal(sig_spaces(p + 1), &value);
                    if(p == NULL) goto reject;
                    if(!has_star) has_default = true;
                    bare_star = false;
                    FuncDecl__add_kwarg(decl, param, &value, false, has_star, false);
                } else if(has_star) {
                    bare_star = false;
                    py_TValue none;
                    py_newnone(&none);
                    FuncDecl__add_kwarg(decl, param, &none, false, true, true);
                } else {
                    if(has_default) goto reject;
                    FuncDecl__add_arg(decl, param);
                }
                p = sig_spaces(p);
            }
        }
        if(*p == ',') p = sig_spaces(p + 1);
        else if(*p != ')') goto reject;
    }
    if(bare_star || *sig_spaces(p + 1) != '\0') goto reject;
    decl->type = decl->kwargs.length > 0 || decl->starred_arg >= 0 || decl->starred_kwarg >= 0 ? FuncType_NORMAL
                                                                                                : FuncType_SIMPLE;
    decl->memo_analyzed = 1; /* nothing to analyze: there is no body */
    return decl;
reject:
    TINYPY_DECREF(decl);
    return NULL;
}

py_Name py_newfunction(py_OutRef out,
                       const char* sig,
                       py_CFunction f,
                       const char* docstring,
                       int slots) {
    FuncDecl_ decl = signature_decl(sig);
    CodeObject code;
    SourceData_ source = NULL;
    if(decl == NULL) {
        char buffer[256];
        snprintf(buffer, sizeof(buffer), "def %s: pass", sig);
        // fn(a, b, *c, d=1) -> None
        source = SourceData__rcnew(buffer, "<bind>", EXEC_MODE, false);
        Error* err = tinypy_compile(source, &code);
        if(err || code.func_decls.length != 1) {
            c11__abort("py_newfunction(): invalid signature '%s'", sig);
        }
        decl = c11__getitem(FuncDecl_, &code.func_decls, 0);
    }
    if(docstring) decl->docstring = c11_strdup(docstring);
    // construct the function
    Function* ud = py_newobject(out, tp_function, slots, sizeof(Function));
    Function__ctor(ud, decl, NULL, NULL);
    ud->cfunc = f;
    if(source != NULL) {
        CodeObject__dtor(&code);
        TINYPY_DECREF(source);
    } else {
        TINYPY_DECREF(decl); /* the function holds it now */
    }
    assert(decl->rc.count == 1);
    py_Name decl_name = py_name(ud->decl->code.name->data);
    if(decl_name == __new__ || decl_name == __init__) {
        if(ud->decl->args.length == 0) {
            c11__abort("%s() should have at least one positional argument", py_name2str(decl_name));
        }
    }
    return decl_name;
}

void py_newboundmethod(py_OutRef out, py_Ref self, py_Ref func) {
    py_newobject(out, tp_boundmethod, 2, 0);
    py_setslot(out, 0, self);
    py_setslot(out, 1, func);
}

void* py_newobject(py_OutRef out, py_Type type, int slots, int udsize) {
    ManagedHeap* heap = &tinypy_current_vm->heap;
    PyObject* obj = ManagedHeap__gcnew(heap, type, slots, udsize);
    out->type = type;
    out->is_ptr = true;
    out->_obj = obj;
    return PyObject__userdata(obj);
}
