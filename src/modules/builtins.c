#include "tinypy/interpreter/generator.h"
#include "tinypy/common/str.h"
#include "tinypy/interpreter/intops.h"
#include "tinypy/interpreter/regvm.h"
#include "tinypy/common/hash.h"
#include "tinypy/objects/base.h"
#include "tinypy/objects/codeobject.h"
#include "tinypy/tinypy.h"
#include "tinypy/common/utils.h"
#include "tinypy/common/dmath.h"
#include "tinypy/objects/object.h"
#include "tinypy/common/sstream.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/objects/exception.h"
#include "tinypy/interpreter/jitbridge.h"
#include "tinypy/interpreter/bindings.h"
#include "tinypy/common/_generated.h"

static bool builtins_set_defaults(int argc, py_Ref argv);
static bool builtins_unpack_list(int argc, py_Ref argv);
static bool builtins_unpack_tuple(int argc, py_Ref argv);
static bool builtins_unpack_set(int argc, py_Ref argv);
static bool builtins_unpack_dict(int argc, py_Ref argv);


/* exit(code=None), quit(code=None), sys.exit(code=None): raise SystemExit, so
 * `finally` suites and context managers run on the way out. The program that
 * embeds the VM decides what an unhandled SystemExit does (the command line
 * exits with its code: examples/main.c). */
bool tinypy_builtins_exit(int argc, py_Ref argv) {
    if(argc > 1) return TypeError("exit() takes at most 1 argument (%d given)", argc);
    if(argc == 1 && py_isnone(argv)) argc = 0;
    return py_tpcall(tp_SystemExit, argc, argv) && py_raise(py_retval());
}

static bool builtins_input(int argc, py_Ref argv) {
    if(argc > 1) return TypeError("input() takes at most 1 argument");
    const char* prompt = "";
    if(argc == 1) {
        if(!py_checkstr(argv)) return false;
        prompt = py_tostr(argv);
    }
    py_callbacks()->print(prompt);

    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    while(true) {
        int c = py_callbacks()->getchr();
        if(c == '\n' || c == '\r') break;
        if(c == EOF) break;
        c11_sbuf__write_char(&buf, c);
    }
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

static bool builtins_repr(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return py_repr(argv);
}

bool tinypy_builtins_len(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return py_len(argv);
}

/*
 * min/max(*args, key=None) with CPython's rules: one argument is an iterable,
 * several are the candidates; an item replaces the current one only when it
 * compares strictly lower (min) or higher (max), so the first wins ties.
 */
bool tinypy_builtins_minmax2(py_Ref a, py_Ref b, bool is_max) {
    bool replace;
    if(a->type == tp_int && b->type == tp_int) {
        replace = is_max ? b->_i64 > a->_i64 : b->_i64 < a->_i64;
    } else if(a->type == tp_float && b->type == tp_float) {
        replace = is_max ? b->_f64 > a->_f64 : b->_f64 < a->_f64;
    } else {
        return false;
    }
    py_assign(py_retval(), replace ? b : a);
    return true;
}

static bool builtins_minmax(py_Ref argv, bool is_max) {
    const char* name = is_max ? "max" : "min";
    PY_CHECK_ARG_TYPE(0, tp_tuple);
    py_Ref args = py_arg(0);
    py_Ref key = py_arg(1);
    py_Ref fallback = py_arg(2); /* `default=`; Ellipsis when not given */
    const int n = py_tuple_len(args);
    py_TValue* items = py_tuple_data(args);
    const bool keyed = !py_isnone(key);
    if(n == 0) return TypeError("%s expected at least 1 argument, got 0", name);
    if(n == 2 && !keyed && tinypy_builtins_minmax2(&items[0], &items[1], is_max)) return true;
    /* Rooted temporaries: the iterator, the current item and both keys. */
    py_StackRef iter = py_pushtmp();
    py_newnil(iter);
    py_StackRef best = py_pushtmp();
    py_newnil(best);
    py_StackRef best_key = py_pushtmp();
    py_newnil(best_key);
    py_StackRef item = py_pushtmp();
    py_newnil(item);
    if(n == 1) {
        if(!py_iter(&items[0])) goto fail;
        py_assign(iter, py_retval());
    }
    for(int i = 0;; i++) {
        if(n == 1) {
            const int res = py_next(iter);
            if(res == -1) goto fail;
            if(res == 0) break;
            py_assign(item, py_retval());
        } else {
            if(i == n) break;
            py_assign(item, &items[i]);
        }
        if(keyed) {
            if(!py_call(key, 1, item)) goto fail;
        } else {
            py_assign(py_retval(), item);
        }
        if(py_isnil(best)) {
            py_assign(best, item);
            py_assign(best_key, py_retval());
            continue;
        }
        py_StackRef item_key = py_pushtmp();
        py_assign(item_key, py_retval());
        const bool ok = is_max ? py_gt(item_key, best_key) : py_lt(item_key, best_key);
        if(!ok) goto fail_key;
        const int replace = py_bool(py_retval());
        if(replace == -1) goto fail_key;
        if(replace) {
            py_assign(best, item);
            py_assign(best_key, item_key);
        }
        py_pop();
        continue;
    fail_key:
        py_pop();
        goto fail;
    }
    if(py_isnil(best)) {
        py_shrink(4);
        if(fallback->type != tp_ellipsis) {
            py_assign(py_retval(), fallback);
            return true;
        }
        return ValueError("%s() iterable argument is empty", name);
    }
    py_assign(py_retval(), best);
    py_shrink(4);
    return true;
fail:
    py_shrink(4);
    return false;
}

bool tinypy_builtins_min(int argc, py_Ref argv) { return builtins_minmax(argv, false); }

bool tinypy_builtins_max(int argc, py_Ref argv) { return builtins_minmax(argv, true); }

/* hex()/bin() of a bigint: sign, prefix, then the magnitude's digits. */
static bool builtins_bigint_base(py_Ref val, int base, const char* prefix) {
    py_TValue magnitude;
    if(!tinypy_int_abs(&magnitude, val)) return false;
    c11_sbuf ss;
    c11_sbuf__ctor(&ss);
    if(tinypy_int_is_negative(val)) c11_sbuf__write_char(&ss, '-');
    c11_sbuf__write_cstr(&ss, prefix);
    if(!tinypy_int_write(&ss, &magnitude, base, false)) {
        c11_sbuf__dtor(&ss);
        return false;
    }
    c11_sbuf__py_submit(&ss, py_retval());
    return true;
}

static bool builtins_hex(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(argv->type == tp_bigint) return builtins_bigint_base(argv, 16, "0x");
    PY_CHECK_ARG_TYPE(0, tp_int);

    py_i64 val = py_toint(argv);

    if(val == 0) {
        py_newstr(py_retval(), "0x0");
        return true;
    }

    c11_sbuf ss;
    c11_sbuf__ctor(&ss);

    if(val < 0) {
        c11_sbuf__write_char(&ss, '-');
        val = -val;
    }
    c11_sbuf__write_cstr(&ss, "0x");
    bool non_zero = true;
    for(int i = 56; i >= 0; i -= 8) {
        unsigned char cpnt = (val >> i) & 0xff;
        c11_sbuf__write_hex(&ss, cpnt, non_zero);
        if(cpnt != 0) non_zero = false;
    }

    c11_sbuf__py_submit(&ss, py_retval());
    return true;
}

static bool builtins_bin(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(argv->type == tp_bigint) return builtins_bigint_base(argv, 2, "0b");
    PY_CHECK_ARG_TYPE(0, tp_int);

    py_i64 val = py_toint(argv);

    if(val == 0) {
        py_newstr(py_retval(), "0b0");
        return true;
    }

    c11_sbuf ss;
    c11_sbuf__ctor(&ss);

    if(val < 0) {
        c11_sbuf__write_char(&ss, '-');
        val = -val;
    }
    c11_sbuf__write_cstr(&ss, "0b");
    bool non_zero = true;
    for(int i = 63; i >= 0; i--) {
        unsigned char bit = (val >> i) & 1;
        if(bit != 0) non_zero = false;
        if(!non_zero) c11_sbuf__write_char(&ss, bit ? '1' : '0');
    }

    c11_sbuf__py_submit(&ss, py_retval());
    return true;
}

static bool builtins_iter(int argc, py_Ref argv) {
    if(argc == 2) {
        if(!py_callable(argv)) return TypeError("iter(v, w): v must be callable");
        return tinypy_callable_iterator(argv, py_arg(1));
    }
    PY_CHECK_ARGC(1);
    return py_iter(argv);
}

static bool builtins_next(int argc, py_Ref argv) {
    if(argc == 0 || argc > 2) return TypeError("next() takes 1 or 2 arguments");
    int res = py_next(argv);
    if(res == -1) return false;
    if(res) return true;
    if(argc == 1) {
        // py_retval() holds the StopIteration value, or nil if there is none
        return tinypy__raise_stopiteration();
    } else {
        py_assign(py_retval(), py_arg(1));
        return true;
    }
}

static bool builtins_hash(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_i64 val;
    if(!py_hash(argv, &val)) return false;
    py_newint(py_retval(), val);
    return true;
}

bool tinypy_builtins_abs(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return tinypy_callmagic(__abs__, 1, argv);
}

static bool builtins_divmod(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    return tinypy_callmagic(__divmod__, 2, argv);
}

/* pow(base, exp[, mod]): `base ** exp`, or modular exponentiation of integers. */
static bool builtins_pow(int argc, py_Ref argv) {
    if(argc == 2 || (argc == 3 && py_isnone(py_arg(2)))) return py_binarypow(py_arg(0), py_arg(1));
    if(argc != 3) return TypeError("pow expected at most 3 arguments, got %d", argc);
    for(int i = 0; i < 3; i++) {
        if(py_arg(i)->type != tp_int && py_arg(i)->type != tp_bigint)
            return TypeError("unsupported operand type(s) for pow(): '%t', '%t', '%t'", py_arg(0)->type,
                             py_arg(1)->type, py_arg(2)->type);
    }
    if(py_arg(1)->type != tp_int) return OverflowError("pow() exponent too large");
    py_i64 exponent = py_toint(py_arg(1));
    if(exponent < 0) return ValueError("pow() 2nd argument cannot be negative when 3rd argument specified");
    if(py_arg(2)->type == tp_int && py_toint(py_arg(2)) == 0) return ValueError("pow() 3rd argument cannot be 0");
    py_StackRef result = py_pushtmp();
    py_newint(result, 1);
    py_StackRef base = py_pushtmp();
    *base = *py_arg(0);
    bool ok = py_binarymod(result, py_arg(2));
    if(ok) *result = *py_retval();
    ok = ok && py_binarymod(base, py_arg(2));
    if(ok) *base = *py_retval();
    for(; ok && exponent > 0; exponent >>= 1) {
        if(exponent & 1) {
            ok = py_binarymul(result, base) && (*result = *py_retval(), py_binarymod(result, py_arg(2)));
            if(ok) *result = *py_retval();
        }
        if(ok && exponent > 1) {
            ok = py_binarymul(base, base) && (*base = *py_retval(), py_binarymod(base, py_arg(2)));
            if(ok) *base = *py_retval();
        }
    }
    if(ok) py_assign(py_retval(), result);
    py_shrink(2);
    return ok;
}

static bool builtins_round(int argc, py_Ref argv) {
    py_i64 ndigits;

    if(argc == 1) {
        ndigits = -1;
    } else if(argc == 2) {
        PY_CHECK_ARG_TYPE(1, tp_int);
        ndigits = py_toint(py_arg(1));
        if(ndigits < 0) return ValueError("ndigits should be non-negative");
    } else {
        return TypeError("round() takes 1 or 2 arguments");
    }

    if(argv->type == tp_int || argv->type == tp_bigint) {
        py_assign(py_retval(), py_arg(0));
        return true;
    } else if(argv->type == tp_float) {
        py_f64 x = py_tofloat(py_arg(0));
        py_f64 offset = x >= 0 ? 0.5 : -0.5;
        if(ndigits == -1) {
            /* round half away from zero; beyond int64 the result is a bigint */
            return tinypy_int_from_double(py_retval(), dmath_trunc(x + offset));
        }
        // py_f64 factor = dmath_exp10(ndigits);
        py_f64 factor = 1.0;
        for(int i = 0; i < ndigits && i < 400; i++) factor *= 10.0;
        /* Scaled past 2^53 the value has no digit after that position left to
         * round (and the conversion below would overflow: round(2e114, 6) was
         * 9223372036854.775); so are inf and nan, and a scale that overflowed. */
        const py_f64 scaled = x * factor;
        if(!(scaled > -9007199254740992.0 && scaled < 9007199254740992.0)) {
            py_newfloat(py_retval(), x);
            return true;
        }
        py_newfloat(py_retval(), (py_i64)(scaled + offset) / factor);
        return true;
    }

    return tinypy_callmagic(__round__, argc, argv);
}

static bool builtins_print(int argc, py_Ref argv) {
    // print(*args, sep=' ', end='\n', file=None, flush=False)
    py_TValue* args = py_tuple_data(argv);
    int length = py_tuple_len(argv);
    c11_sv sep = {" ", 1}, end = {"\n", 1};
    if(!py_isnone(py_arg(1))) {
        PY_CHECK_ARG_TYPE(1, tp_str);
        sep = py_tosv(py_arg(1));
    }
    if(!py_isnone(py_arg(2))) {
        PY_CHECK_ARG_TYPE(2, tp_str);
        end = py_tosv(py_arg(2));
    }
    py_Ref file = py_arg(3);
    PY_CHECK_ARG_TYPE(4, tp_bool);
    bool flush = py_tobool(py_arg(4));
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    for(int i = 0; i < length; i++) {
        if(i > 0) c11_sbuf__write_sv(&buf, sep);
        if(!py_str(&args[i])) {
            c11_sbuf__dtor(&buf);
            return false;
        }
        c11_sbuf__write_sv(&buf, py_tosv(py_retval()));
    }
    c11_sbuf__write_sv(&buf, end);
    if(!py_isnone(file)) {
        /* file.write(text), and file.flush() when asked */
        py_StackRef text = py_pushtmp();
        c11_sbuf__py_submit(&buf, text);
        bool ok = py_getattr(file, py_name("write"));
        if(ok) {
            py_StackRef method = py_pushtmp();
            *method = *py_retval();
            ok = py_call(method, 1, text);
            py_pop();
        }
        if(ok && flush) {
            ok = py_getattr(file, py_name("flush"));
            if(ok) {
                py_StackRef method = py_pushtmp();
                *method = *py_retval();
                ok = py_call(method, 0, NULL);
                py_pop();
            }
        }
        py_pop();
        py_newnone(py_retval());
        return ok;
    }
    c11_string* res = c11_sbuf__submit(&buf);
    py_callbacks()->print(res->data);
    if(flush) py_callbacks()->flush();
    c11_string__delete(res);
    py_newnone(py_retval());
    return true;
}

static bool builtins_isinstance(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(py_istuple(py_arg(1))) {
        int length = py_tuple_len(py_arg(1));
        for(int i = 0; i < length; i++) {
            py_Ref item = py_tuple_getitem(py_arg(1), i);
            if(!py_checktype(item, tp_type)) return false;
            if(py_isinstance(py_arg(0), py_totype(item))) {
                py_newbool(py_retval(), true);
                return true;
            }
        }
        py_newbool(py_retval(), false);
        return true;
    }

    if(!py_checktype(py_arg(1), tp_type)) return false;
    py_newbool(py_retval(), py_isinstance(py_arg(0), py_totype(py_arg(1))));
    return true;
}

static bool builtins_issubclass(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!py_checktype(py_arg(0), tp_type)) return false;
    if(!py_checktype(py_arg(1), tp_type)) return false;
    py_newbool(py_retval(), py_issubclass(py_totype(py_arg(0)), py_totype(py_arg(1))));
    return true;
}

static bool builtins_callable(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    bool res = py_callable(py_arg(0));
    py_newbool(py_retval(), res);
    return true;
}

static bool builtins_getattr(int argc, py_Ref argv) {
    PY_CHECK_ARG_TYPE(1, tp_str);
    py_Name name = py_namev(py_tosv(py_arg(1)));
    if(argc == 2) {
        return py_getattr(py_arg(0), name);
    } else if(argc == 3) {
        bool ok = py_getattr(py_arg(0), name);
        if(!ok && py_matchexc(tp_AttributeError)) {
            py_clearexc(NULL);
            py_assign(py_retval(), py_arg(2));
            return true;  // default value
        }
        return ok;
    } else {
        return TypeError("getattr() expected 2 or 3 arguments");
    }
    return true;
}

static bool builtins_setattr(int argc, py_Ref argv) {
    PY_CHECK_ARGC(3);
    PY_CHECK_ARG_TYPE(1, tp_str);
    py_Name name = py_namev(py_tosv(py_arg(1)));
    py_newnone(py_retval());
    return py_setattr(py_arg(0), name, py_arg(2));
}

static bool builtins_hasattr(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_str);
    py_Name name = py_namev(py_tosv(py_arg(1)));
    bool ok = py_getattr(py_arg(0), name);
    if(ok) {
        py_newbool(py_retval(), true);
        return true;
    }
    if(py_matchexc(tp_AttributeError)) {
        py_clearexc(NULL);
        py_newbool(py_retval(), false);
        return true;
    }
    return false;
}

static bool builtins_delattr(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_str);
    py_Name name = py_namev(py_tosv(py_arg(1)));
    py_newnone(py_retval());
    return py_delattr(py_arg(0), name);
}

static bool builtins_chr(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_int);
    uint32_t val = py_toint(py_arg(0));
    // convert to utf-8
    char utf8[4];
    int len = c11__u32_to_u8(val, utf8);
    if(len == -1) return ValueError("invalid unicode code point: %d", val);
    py_newstrv(py_retval(), (c11_sv){utf8, len});
    return true;
}

static bool builtins_ord(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    c11_sv sv = py_tosv(py_arg(0));
    if(c11_sv__u8_length(sv) != 1) {
        return TypeError("ord() expected a character, but string of length %d found",
                         c11_sv__u8_length(sv));
    }
    int u8bytes = c11__u8_header(sv.data[0], true);
    if(u8bytes == 0) return ValueError("invalid utf-8 char: %c", sv.data[0]);
    int value = c11__u8_value(u8bytes, sv.data);
    py_newint(py_retval(), value);
    return true;
}

static bool builtins_id(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(argv->is_ptr) {
        PyObject__pin(argv->_obj); /* the id is the address: it must stay */
        py_newint(py_retval(), (intptr_t)argv->_obj);
    } else {
        py_newnone(py_retval());
    }
    return true;
}

static bool builtins_globals(int argc, py_Ref argv) {
    PY_CHECK_ARGC(0);
    py_newglobals(py_retval());
    return true;
}

static bool builtins_locals(int argc, py_Ref argv) {
    PY_CHECK_ARGC(0);
    py_newlocals(py_retval());
    return true;
}

static bool builtins_format(int argc, py_Ref argv) {
    // format(value, format_spec='')
    if(argc != 1 && argc != 2) return TypeError("format expected at most 2 arguments, got %d", argc);
    if(argc == 1) return tinypy_format_spec(py_arg(0), (c11_sv){"", 0});
    PY_CHECK_ARG_TYPE(1, tp_str);
    return tinypy_format_spec(py_arg(0), py_tosv(py_arg(1)));
}

/* `@format(value, spec)`: an f-string field whose specification has fields of
 * its own (`{x:{width}}`), built at run time; `spec` as FORMAT_STRING takes it. */
static bool builtins_format_field(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_str);
    return tinypy_format_object(tinypy_current_vm, py_arg(0), py_tosv(py_arg(1)));
}

static bool builtins_vars(int argc, py_Ref argv) {
    // vars() is locals(); vars(object) is object.__dict__
    if(argc == 0) return builtins_locals(argc, argv);
    PY_CHECK_ARGC(1);
    if(py_getattr(py_arg(0), py_name("__dict__"))) return true;
    py_clearexc(NULL);
    return TypeError("vars() argument must have __dict__ attribute");
}

static void tinypy_push_special_locals() {
    py_Frame* frame = tinypy_current_vm->top_frame;
    /* An outlined module loop evaluates like module code: names go to globals. */
    if(!frame || frame->co->is_outline) {
        py_pushnil();
        return;
    }
    if(frame->is_locals_special) {
        if(frame->locals->type == tp_locals && frame->locals->extra == TINYPY_LOCALS_OVERFLOW) {
            /* exec inside exec'd code: both share the names they create. */
            py_StackRef outer = frame->locals - 2;
            if(py_isnil(outer)) py_newdict(outer);
            *py_peek(-2) = *outer;
        }
        py_push(frame->locals);
    } else {
        /* eval/exec read and write this frame's locals by name from now on. */
        RegJit__force_frame(tinypy_current_vm, frame);
        RegVM__force_frame(tinypy_current_vm, frame);
        py_StackRef out = py_pushtmp();
        out->type = tp_locals;
        out->is_ptr = false;
        /* The slot two below holds the names the code creates (see reg_store_name). */
        out->extra = TINYPY_LOCALS_OVERFLOW;
        // this is a weak reference
        // which will expire when the frame is destroyed
        out->_ptr = frame;
    }
}

static bool _builtins_execdyn(const char* title, int argc, py_Ref argv, enum py_CompileMode mode) {
    /* Below the globals: the dict of the names exec'd code creates when its
     * locals are a function's (nil until the first one). */
    py_pushnil();
    switch(argc) {
        case 1: {
            py_newglobals(py_pushtmp());
            tinypy_push_special_locals();
            break;
        }
        case 2: {
            // globals
            if(py_isnone(py_arg(1))) {
                py_newglobals(py_pushtmp());
            } else {
                py_push(py_arg(1));
            }
            // locals
            py_pushnil();
            break;
        }
        case 3: {
            // globals
            if(py_isnone(py_arg(1))) {
                py_newglobals(py_pushtmp());
            } else {
                py_push(py_arg(1));
            }
            // locals
            if(py_isnone(py_arg(2))) {
                py_pushnil();
            } else {
                py_push(py_arg(2));
            }
            break;
        }
        default: return TypeError("%s() takes at most 3 arguments", title);
    }

    if(py_isstr(argv)) {
        bool ok = py_compile(py_tostr(argv), "<string>", mode, true);
        if(!ok) return false;
        py_push(py_retval());
    } else if(py_istype(argv, tp_code)) {
        py_push(argv);
    } else {
        return TypeError("%s() expected 'str' or 'code', got '%t'", title, argv->type);
    }

    py_Frame* frame = tinypy_current_vm->top_frame;
    // [globals, locals, code]
    CodeObject* code = py_touserdata(py_peek(-1));
    if(code->src->is_dynamic) {
        bool ok = tinypy_execdyn(code, frame ? frame->module : NULL, py_peek(-3), py_peek(-2));
        py_shrink(4);
        return ok;
    } else {
        if(argc != 1) {
            return ValueError(
                "code object is not dynamic, `globals` and `locals` must not be specified");
        }
        bool ok = tinypy_exec(code, frame ? frame->module : NULL);
        py_shrink(4);
        return ok;
    }
}

static bool builtins_exec(int argc, py_Ref argv) {
    bool ok = _builtins_execdyn("exec", argc, argv, EXEC_MODE);
    py_newnone(py_retval());
    return ok;
}

static bool builtins_eval(int argc, py_Ref argv) {
    return _builtins_execdyn("eval", argc, argv, EVAL_MODE);
}

static bool builtins_compile(int argc, py_Ref argv) {
    PY_CHECK_ARGC(3);
    for(int i = 0; i < 3; i++) {
        if(!py_checktype(py_arg(i), tp_str)) return false;
    }
    const char* source = py_tostr(py_arg(0));
    const char* filename = py_tostr(py_arg(1));
    const char* mode = py_tostr(py_arg(2));

    enum py_CompileMode compile_mode;
    if(strcmp(mode, "exec") == 0) {
        compile_mode = EXEC_MODE;
    } else if(strcmp(mode, "eval") == 0) {
        compile_mode = EVAL_MODE;
    } else if(strcmp(mode, "single") == 0) {
        compile_mode = SINGLE_MODE;
    } else {
        return ValueError("compile() mode must be 'exec', 'eval', or 'single'");
    }
    return py_compile(source, filename, compile_mode, true);
}

static bool builtins__import__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    const char* path = py_tostr(py_arg(0));
    if(path[0] == '.') return ValueError("relative import not allowed here");
    int res = py_import(path);
    if(res == -1) return false;
    if(res) return true;
    return ImportError("module '%s' not found", path);
}

static bool NoneType__repr__(int argc, py_Ref argv) {
    py_newstr(py_retval(), "None");
    return true;
}

static bool NoneType__hash__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_NoneType);
    // None is an immediate singleton, so its hash must not depend on an address.
    py_newint(py_retval(), (py_i64)tinypy_hash_bytes("None", 4));
    return true;
}

static bool NoneType__eq__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(0, tp_NoneType);
    if(py_isnone(py_arg(1))) {
        py_newbool(py_retval(), true);
    } else {
        py_newnotimplemented(py_retval());
    }
    return true;
}

static bool NoneType__ne__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(0, tp_NoneType);
    if(py_isnone(py_arg(1))) {
        py_newbool(py_retval(), false);
    } else {
        py_newnotimplemented(py_retval());
    }
    return true;
}

static bool ellipsis__repr__(int argc, py_Ref argv) {
    py_newstr(py_retval(), "...");
    return true;
}

static bool NotImplementedType__repr__(int argc, py_Ref argv) {
    py_newstr(py_retval(), "NotImplemented");
    return true;
}

/* @await(awaitable): a top-level `await` (and the waits of `async for` / `async
 * with` in module code). Module code is no coroutine, so nothing can suspend:
 * the awaitable runs to completion here, resumed with None whenever it yields. */
static bool builtins_await_toplevel(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(!tinypy_getawaitable(argv)) return false;
    py_StackRef iterator = py_pushtmp();
    *iterator = *py_retval();
    py_StackRef sent = py_pushtmp();
    py_newnone(sent);
    while(true) {
        const int result = tinypy_resume_iterator(iterator, sent, false);
        if(result < 0) return false;
        if(result == 0) break;
    }
    if(py_isnil(py_retval())) py_newnone(py_retval());
    py_shrink(2);
    return true;
}

py_GlobalRef tinypy_builtins__register() {
    py_GlobalRef builtins = py_newmodule("builtins");
    py_bindfunc(builtins, "exit", tinypy_builtins_exit);
    py_bindfunc(builtins, "quit", tinypy_builtins_exit);
    py_bindfunc(builtins, "@defaults", builtins_set_defaults);
    py_bindfunc(builtins, "@await", builtins_await_toplevel);
    py_bindfunc(builtins, "@built", RegVM__class_built);
    py_bindfunc(builtins, "@raise_from", tinypy_exception_raise_from);
    py_bindfunc(builtins, "@list", builtins_unpack_list);
    py_bindfunc(builtins, "@tuple", builtins_unpack_tuple);
    py_bindfunc(builtins, "@set", builtins_unpack_set);
    py_bindfunc(builtins, "@dict", builtins_unpack_dict);
    py_bindfunc(builtins, "input", builtins_input);
    py_bindfunc(builtins, "repr", builtins_repr);
    py_bindfunc(builtins, "len", tinypy_builtins_len);
    py_bindfunc(builtins, "hex", builtins_hex);
    py_bindfunc(builtins, "bin", builtins_bin);
    py_bindfunc(builtins, "iter", builtins_iter);
    py_bindfunc(builtins, "next", builtins_next);
    py_bindfunc(builtins, "hash", builtins_hash);
    py_bindfunc(builtins, "abs", tinypy_builtins_abs);
    py_bind(builtins, "min(*args, key=None, default=...)", tinypy_builtins_min);
    py_bind(builtins, "max(*args, key=None, default=...)", tinypy_builtins_max);
    py_bindfunc(builtins, "divmod", builtins_divmod);
    py_bindfunc(builtins, "pow", builtins_pow);
    py_bindfunc(builtins, "round", builtins_round);

    py_bind(builtins, "print(*args, sep=' ', end='\\n', file=None, flush=False)", builtins_print);

    py_bindfunc(builtins, "isinstance", builtins_isinstance);
    py_bindfunc(builtins, "issubclass", builtins_issubclass);
    py_bindfunc(builtins, "callable", builtins_callable);

    py_bindfunc(builtins, "getattr", builtins_getattr);
    py_bindfunc(builtins, "setattr", builtins_setattr);
    py_bindfunc(builtins, "hasattr", builtins_hasattr);
    py_bindfunc(builtins, "delattr", builtins_delattr);

    py_bindfunc(builtins, "chr", builtins_chr);
    py_bindfunc(builtins, "ord", builtins_ord);
    py_bindfunc(builtins, "id", builtins_id);

    py_bindfunc(builtins, "globals", builtins_globals);
    py_bindfunc(builtins, "locals", builtins_locals);
    py_bindfunc(builtins, "vars", builtins_vars);
    py_bindfunc(builtins, "format", builtins_format);
    py_bindfunc(builtins, "@format", builtins_format_field);
    py_bindfunc(builtins, "exec", builtins_exec);
    py_bindfunc(builtins, "eval", builtins_eval);
    py_bindfunc(builtins, "compile", builtins_compile);

    py_bindfunc(builtins, "__import__", builtins__import__);

    // some patches
    py_bindmagic(tp_NoneType, __repr__, NoneType__repr__);
    py_bindmagic(tp_NoneType, __hash__, NoneType__hash__);
    py_bindmagic(tp_NoneType, __eq__, NoneType__eq__);
    py_bindmagic(tp_NoneType, __ne__, NoneType__ne__);
    py_bindmagic(tp_ellipsis, __repr__, ellipsis__repr__);
    py_setdict(py_tpobject(tp_ellipsis), __hash__, py_None());
    py_bindmagic(tp_NotImplementedType, __repr__, NotImplementedType__repr__);
    py_setdict(py_tpobject(tp_NotImplementedType), __hash__, py_None());
    /* `__builtins__` is this module, wherever it is read. */
    py_setdict(builtins, py_name("__builtins__"), builtins);
    return builtins;
}

/*
 * `@defaults(function, values)`: the compiler emits this call after
 * LOAD_FUNCTION for a `def`/lambda whose keyword defaults are not literals;
 * `values` holds the evaluated expressions in declaration order. The function
 * gets a full tuple (one entry per keyword parameter, literals copied in) and
 * is returned, so the call sits where the function value was.
 */
static bool builtins_set_defaults(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(0, tp_function);
    PY_CHECK_ARG_TYPE(1, tp_tuple);
    Function* fn = py_touserdata(argv);
    const FuncDecl* decl = fn->decl;
    const int count = decl->kwargs.length;
    if(py_tuple_len(&argv[1]) != FuncDecl__dynamic_defaults(decl))
        return RuntimeError("@defaults: unexpected number of values");
    py_StackRef tuple = py_pushtmp();
    py_TValue* items = py_newtuple(tuple, count);
    const py_TValue* values = py_tuple_data(&argv[1]);
    int k = 0;
    for(int j = 0; j < count; j++) {
        const FuncDeclKwArg* kv = c11__at(FuncDeclKwArg, &decl->kwargs, j);
        items[j] = kv->dynamic ? values[k++] : kv->value;
    }
    fn = py_touserdata(argv); /* the tuple allocation may have collected */
    fn->defaults = *tuple;
    PyObject__write_barrier(argv->_obj);
    py_pop();
    *py_retval() = argv[0];
    return true;
}

/*
 * `@list(...)`, `@tuple(...)`, `@set(...)`, `@dict(...)`: what a display with
 * `*x` / `**x` items compiles to (SequenceExpr__emit_unpacked). Each argument
 * is one piece of the display, in order: an iterable whose items are taken
 * (a starred value, or the tuple holding a run of plain items); for `@dict`,
 * a mapping to merge (a `**` value, or the dict of a run of plain items).
 */
static bool builtins_unpack_list(int argc, py_Ref argv) {
    /* [result, piece]: the arguments of list.extend, rooted */
    py_StackRef args = py_pushtmp();
    py_newnone(args);
    py_pushnone();
    py_newlist(&args[0]);
    for(int i = 0; i < argc; i++) {
        args[1] = argv[i];
        if(!tinypy_list_extend(2, args)) {
            py_shrink(2);
            return false;
        }
    }
    *py_retval() = args[0];
    py_shrink(2);
    return true;
}

static bool builtins_unpack_tuple(int argc, py_Ref argv) {
    if(!builtins_unpack_list(argc, argv)) return false;
    py_StackRef list = py_pushtmp();
    *list = *py_retval();
    const int length = py_list_len(list);
    py_TValue* items = py_newtuple(py_retval(), length);
    for(int i = 0; i < length; i++)
        tinypy_list_read(list, i, &items[i]);
    py_pop();
    return true;
}

static bool builtins_unpack_set(int argc, py_Ref argv) {
    if(!builtins_unpack_list(argc, argv)) return false;
    py_StackRef list = py_pushtmp();
    *list = *py_retval();
    py_StackRef set = py_pushtmp();
    const bool ok = tinypy_set_from(set, list);
    if(ok) py_assign(py_retval(), set);
    py_shrink(2);
    return ok;
}

static bool builtins_unpack_dict(int argc, py_Ref argv) {
    py_StackRef dict = py_pushtmp();
    py_newnone(dict);
    py_newdict(dict);
    for(int i = 0; i < argc; i++) {
        if(!tinypy_dict_merge(dict, &argv[i], true)) {
            py_pop();
            return false;
        }
    }
    *py_retval() = *dict;
    py_pop();
    return true;
}

void function__gc_mark(void* ud, c11_vector* p_stack) {
    Function* func = ud;
    tinypy__mark_value(&func->globals);
    tinypy__mark_value(&func->defaults);
    if(func->closure) {
        NameDict* dict = func->closure;
        for(int i = 0; i < dict->capacity; i++) {
            NameDict_KV* kv = &dict->items[i];
            if(kv->key == NULL) continue;
            tinypy__mark_value(&kv->value);
        }
    }
    if(func->attrs) {
        NameDict* dict = func->attrs;
        for(int i = 0; i < dict->capacity; i++) {
            NameDict_KV* kv = &dict->items[i];
            if(kv->key == NULL) continue;
            tinypy__mark_value(&kv->value);
        }
    }
    FuncDecl__gc_mark(func->decl, p_stack);
}

static py_Ref function_own(py_Ref self, const char* name);

static bool function__doc__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    Function* func = py_touserdata(py_arg(0));
    py_Ref own = function_own(py_arg(0), "__doc__");
    if(own != NULL) {
        py_assign(py_retval(), own);
    } else if(func->decl->docstring) {
        py_newstr(py_retval(), func->decl->docstring);
    } else {
        py_newnone(py_retval());
    }
    return true;
}

/* An attribute the program gave the function (`f.__name__ = ...`, wraps). */
static py_Ref function_own(py_Ref self, const char* name) {
    Function* func = py_touserdata(self);
    return func->attrs != NULL ? NameDict__try_get(func->attrs, py_name(name)) : NULL;
}

static bool function__name__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    Function* func = py_touserdata(py_arg(0));
    py_Ref own = function_own(py_arg(0), "__name__");
    if(own != NULL) py_assign(py_retval(), own);
    else py_newstr(py_retval(), func->decl->code.name->data);
    return true;
}

static bool function__set_name__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_str);
    Function__setattr(py_arg(0), py_name("__name__"), py_arg(1));
    py_newnone(py_retval());
    return true;
}

static bool function__set_doc__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    Function__setattr(py_arg(0), py_name("__doc__"), py_arg(1));
    py_newnone(py_retval());
    return true;
}

static bool function__module__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    Function* func = py_touserdata(py_arg(0));
    py_Ref own = function_own(py_arg(0), "__module__");
    py_Ref name = own == NULL && func->module != NULL ? py_getdict(func->module, __name__) : NULL;
    if(own != NULL) py_assign(py_retval(), own);
    else if(name != NULL) py_assign(py_retval(), name);
    else py_newstr(py_retval(), "builtins");
    return true;
}

static bool function__set_module__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    Function__setattr(py_arg(0), py_name("__module__"), py_arg(1));
    py_newnone(py_retval());
    return true;
}

/* The defaults of the parameters that may be passed by position, or None. */
static bool function__defaults__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    Function* func = py_touserdata(py_arg(0));
    const FuncDecl* decl = func->decl;
    const int count = decl->kw_positional;
    if(count == 0) {
        py_newnone(py_retval());
        return true;
    }
    py_StackRef out = py_pushtmp();
    py_Ref items = py_newtuple(out, count);
    func = py_touserdata(py_arg(0));
    for(int i = 0; i < count; i++) {
        const FuncDeclKwArg* kw = c11__at(FuncDeclKwArg, &func->decl->kwargs, i);
        if(kw->dynamic && !py_isnil(&func->defaults)) items[i] = *py_tuple_getitem(&func->defaults, i);
        else items[i] = kw->value;
    }
    py_assign(py_retval(), out);
    py_pop();
    return true;
}

static bool function__repr__(int argc, py_Ref argv) {
    // <function f at 0x10365b9c0>
    PY_CHECK_ARGC(1);
    Function* func = py_touserdata(py_arg(0));
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    c11_sbuf__write_cstr(&buf, "<function ");
    c11_sbuf__write_cstr(&buf, func->decl->code.name->data);
    c11_sbuf__write_cstr(&buf, " at ");
    c11_sbuf__write_ptr(&buf, func);
    c11_sbuf__write_char(&buf, '>');
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

py_Type tinypy_function__register() {
    py_Type type =
        tinypy_newtype("function", tp_object, NULL, (void (*)(void*))Function__dtor, false, true);
    py_bindproperty(type, "__doc__", function__doc__, function__set_doc__);
    py_bindproperty(type, "__name__", function__name__, function__set_name__);
    py_bindproperty(type, "__qualname__", function__name__, function__set_name__);
    py_bindproperty(type, "__module__", function__module__, function__set_module__);
    py_bindproperty(type, "__defaults__", function__defaults__, NULL);
    py_bindmagic(type, __repr__, function__repr__);
    return type;
}

static bool nativefunc__repr__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newstr(py_retval(), "<nativefunc object>");
    return true;
}

py_Type tinypy_nativefunc__register() {
    py_Type type = tinypy_newtype("nativefunc", tp_object, NULL, NULL, false, true);
    py_bindmagic(type, __repr__, nativefunc__repr__);
    return type;
}

static bool super__new__(int argc, py_Ref argv) {
    py_Type class_arg = 0;
    py_Frame* frame = tinypy_current_vm->top_frame;
    py_Ref self_arg = NULL;
    if(argc == 1) {
        // super()
        if(!frame->is_locals_special) {
            py_TValue* callable = frame->p0;
            if(callable->type == tp_boundmethod) callable = py_getslot(frame->p0, 1);
            if(callable->type == tp_function) {
                Function* func = py_touserdata(callable);
                if(func->clazz != NULL) {
                    class_arg = ((py_TypeInfo*)PyObject__userdata(func->clazz))->index;
                    if(frame->co->nlocals > 0) { self_arg = &frame->locals[0]; }
                }
            }
        }
        if(class_arg == 0 || self_arg == NULL) return RuntimeError("super(): no arguments");
        if(self_arg->type == tp_type) {
            // f(cls, ...): a proxy bound to the class; classmethods rebind to it
            const py_TypeInfo* owner = tinypy_typeinfo(py_totype(self_arg));
            if(tinypy_mro_index(owner, class_arg) < 0) return RuntimeError("super(): base class is invalid");
        }
    } else if(argc == 3) {
        // super(type[T], obj)
        PY_CHECK_ARG_TYPE(1, tp_type);
        class_arg = py_totype(py_arg(1));
        self_arg = py_arg(2);
        /* An instance of the class, or a class derived from it (`super(C, cls)`
         * in a __new__ or a classmethod: a proxy bound to that class). */
        const bool subtype = self_arg->type == tp_type &&
                             tinypy_mro_index(tinypy_typeinfo(py_totype(self_arg)), class_arg) >= 0;
        if(!subtype && !py_isinstance(self_arg, class_arg)) {
            if(self_arg->type == tp_type)
                return TypeError("super(type, obj): obj (type %t) is not an instance or subtype of type (%t).",
                                 py_totype(self_arg), class_arg);
            return TypeError("super(type, obj): obj (instance of %t) is not an instance or subtype of type (%t).",
                             self_arg->type, class_arg);
        }
    } else {
        return TypeError("super() takes 0 or 2 arguments");
    }

    if(tinypy_typeinfo(class_arg)->base == 0) return RuntimeError("super(): base class is invalid");

    /* The proxy remembers the class; lookups continue after it in the
     * instance's MRO (super_getattr, tinypy_loadmethod). */
    py_Type* p_class_arg = py_newobject(py_retval(), tp_super, 1, sizeof(py_Type));
    *p_class_arg = class_arg;
    py_setslot(py_retval(), 0, self_arg);
    return true;
}

py_Type tinypy_super__register() {
    py_Type type = tinypy_newtype("super", tp_object, NULL, NULL, false, true);
    py_bindmagic(type, __new__, super__new__);
    return type;
}
