/*
 * str: UTF-8 text. Short strings (TINYPY_INLINE_STR_MAX bytes) live inside
 * the py_TValue; longer ones are heap objects that cache their code-point
 * count (str.h). Indices in the Python API are code points: with the cached
 * count an ASCII string indexes and slices in O(1), other strings in one
 * scan. Besides Python's methods the type offers JavaScript's names
 * (includes, indexOf, padStart, at, slice, ...) with their semantics.
 */
#include "tinypy/common/str.h"
#include "tinypy/interpreter/intops.h"
#include "tinypy/common/hash.h"
#include "tinypy/objects/base.h"
#include "tinypy/tinypy.h"

#include "tinypy/objects/object.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/common/sstream.h"
#include "tinypy/interpreter/bindings.h"
#include <stdbool.h>
#include <limits.h>

c11_string* (tinypy_tostr)(py_Ref self) {
    assert(self->type == tp_str);
    if(!self->is_ptr) {
        return (c11_string*)(&self->extra);
    } else {
        return (c11_string*)((char*)PyObject__userdata(self->_obj) + TINYPY_HEAP_STR_PREFIX);
    }
}

int tinypy_str_length(py_Ref self) {
    const c11_string* str = tinypy_tostr(self);
    if(!self->is_ptr) return c11__byte_index_to_unicode(str->data, str->size);
    int32_t* cache = PyObject__userdata(self->_obj);
    int32_t length = *cache;
    if(length < 0) {
        length = c11__byte_index_to_unicode(str->data, str->size);
        *cache = length;
    }
    return length;
}

/* A string with its code-point length: the unit of every index computation. */
typedef struct StrView {
    c11_sv sv;
    int length;
} StrView;

static StrView str_view(py_Ref s) {
    StrView v;
    v.sv = py_tosv(s);
    v.length = tinypy_str_length(s);
    return v;
}

#define STR_ASCII(v) ((v).length == (v).sv.size)

/* Byte offset of code point `i` (0 <= i <= length). */
static int str_offset(const StrView* v, int i) { return c11_sv__u8_offset(v->sv, v->length, i); }

/* Code point index of byte offset `b`. */
static int str_char_index(const StrView* v, int b) {
    return STR_ASCII(*v) ? b : c11__byte_index_to_unicode(v->sv.data, b);
}

static int clamp_index(py_i64 i, int length) {
    if(i < 0) {
        i += length;
        if(i < 0) i = 0;
    }
    if(i > length) i = length;
    return (int)i;
}

/* Python's optional start/end (ints or None) as a byte range [b0, b1) and
 * the code point index c0 of b0. Errors on a non-int. */
static bool
    str_range(const StrView* v, py_Ref start, py_Ref end, int* b0, int* b1, int* c0, int* c1) {
    int s = 0, e = v->length;
    if(start != NULL && !py_isnone(start)) {
        if(!py_checkint(start)) return false;
        s = clamp_index(py_toint(start), v->length);
    }
    if(end != NULL && !py_isnone(end)) {
        if(!py_checkint(end)) return false;
        e = clamp_index(py_toint(end), v->length);
    }
    if(e < s) e = s;
    *c0 = s;
    *c1 = e;
    *b0 = str_offset(v, s);
    *b1 = e == s ? *b0 : str_offset(v, e);
    return true;
}

/* Python: a start index past the end finds nothing, even for '' (unlike slicing). */
static bool start_beyond(const StrView* v, int argc, py_Ref argv, int at) {
    if(argc <= at || py_isnone(&argv[at]) || !py_isint(&argv[at])) return false;
    py_i64 start = py_toint(&argv[at]);
    if(start < 0) start += v->length;
    return start > v->length;
}

static const c11_sv STR_WHITESPACE = {" \t\n\r\v\f", 6};

static bool is_ascii_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

////////////////////////////////
static bool str__new__(int argc, py_Ref argv) {
    assert(argc >= 1);
    if(argc == 1) {
        py_newstr(py_retval(), "");
        return true;
    }
    if(argc > 2) return TypeError("str() takes at most 1 argument");
    return py_str(py_arg(1));
}

static bool str__hash__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    uint64_t res = c11_sv__hash(py_tosv(argv));
    py_newint(py_retval(), (py_i64)res);
    return true;
}

static bool str_translate(int argc, py_Ref argv);
static bool str_maketrans(int argc, py_Ref argv);
static bool bytes_fromhex(int argc, py_Ref argv);

static bool str__len__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newint(py_retval(), tinypy_str_length(argv));
    return true;
}

/* The first `chars` characters of UTF-8 text. */
static c11_sv str_prefix(c11_sv sv, int chars) {
    int i = 0;
    for(; i < sv.size && chars > 0; chars--) {
        i++;
        while(i < sv.size && ((unsigned char)sv.data[i] & 0xC0) == 0x80) i++;
    }
    return (c11_sv){sv.data, i};
}

/*
 * printf-style formatting: %[(key)][flags][width][.precision]type with the
 * flags `-`, `0`, `+`, space and `#`, `*` for a width or precision taken from
 * the arguments, and the conversions d i u o x X e E f F g G c s r a.
 * `(key)` takes the value from a dict on the right-hand side.
 */
static bool str__mod__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    c11_string* self = tinypy_tostr(&argv[0]);
    py_TValue* args;
    int args_count;
    if(py_istype(&argv[1], tp_tuple)) {
        args_count = py_tuple_len(&argv[1]);
        args = py_tuple_data(&argv[1]);
    } else {
        args_count = 1;
        args = &argv[1];
    }
    const bool mapping = py_isinstance(&argv[1], tp_dict);

    int arg_index = 0;
    const char* p = self->data;
    const char* p_end = self->data + self->size;

    c11_sbuf buf, text;
    c11_sbuf__ctor(&buf);
    c11_sbuf__ctor(&text);
    py_StackRef value = py_pushtmp(); /* the argument of the conversion at hand */
    py_newnone(value);
    bool ok = false;
#define FORMAT_FAIL(...) do { __VA_ARGS__; goto done; } while(0)
#define FORMAT_NEXT(out)                                                                           \
    do {                                                                                           \
        if(arg_index >= args_count)                                                                \
            FORMAT_FAIL(TypeError("not enough arguments for format string (got %d)", args_count)); \
        *(out) = args[arg_index++];                                                                \
    } while(0)

    while(p < p_end) {
        if(*p != '%') {
            const char* start = p;
            while(p < p_end && *p != '%') p++;
            c11_sbuf__write_cstrn(&buf, start, (int)(p - start));
            continue;
        }
        const char* start = p++;
        if(p >= p_end) FORMAT_FAIL(ValueError("incomplete format"));
        if(*p == '%') {
            c11_sbuf__write_char(&buf, '%');
            p++;
            continue;
        }
        bool keyed = false;
        if(*p == '(') {
            const char* key = ++p;
            int depth = 1;
            while(p < p_end && depth) {
                if(*p == '(') depth++;
                else if(*p == ')') depth--;
                p++;
            }
            if(depth) FORMAT_FAIL(ValueError("incomplete format key"));
            if(!mapping) FORMAT_FAIL(TypeError("format requires a mapping"));
            py_newstrv(value, (c11_sv){key, (int)(p - 1 - key)});
            int found = py_dict_getitem(&argv[1], value);
            if(found < 0) goto done;
            if(found == 0) FORMAT_FAIL(KeyError(value));
            *value = *py_retval();
            keyed = true;
        }
        bool left = false, zero = false, plus = false, space = false, alternate = false;
        for(; p < p_end; p++) {
            if(*p == '-') left = true;
            else if(*p == '0') zero = true;
            else if(*p == '+') plus = true;
            else if(*p == ' ') space = true;
            else if(*p == '#') alternate = true;
            else break;
        }
        int width = 0, precision = -1;
        if(p < p_end && *p == '*') {
            py_TValue star;
            FORMAT_NEXT(&star);
            if(star.type != tp_int) FORMAT_FAIL(TypeError("* wants int"));
            width = (int)py_toint(&star);
            if(width < 0) { left = true; width = -width; }
            p++;
        } else {
            while(p < p_end && *p >= '0' && *p <= '9') {
                if(width > 100000000) FORMAT_FAIL(ValueError("width too big"));
                width = width * 10 + (*p++ - '0');
            }
        }
        if(p < p_end && *p == '.') {
            p++;
            precision = 0;
            if(p < p_end && *p == '*') {
                py_TValue star;
                FORMAT_NEXT(&star);
                if(star.type != tp_int) FORMAT_FAIL(TypeError("* wants int"));
                precision = (int)py_toint(&star);
                if(precision < 0) precision = 0;
                p++;
            } else {
                while(p < p_end && *p >= '0' && *p <= '9') {
                    if(precision > 100000000) FORMAT_FAIL(ValueError("precision too big"));
                    precision = precision * 10 + (*p++ - '0');
                }
            }
        }
        while(p < p_end && (*p == 'h' || *p == 'l' || *p == 'L')) p++;
        if(p >= p_end) FORMAT_FAIL(ValueError("incomplete format"));
        const char spec = *p++;
        if(!keyed) FORMAT_NEXT(value);

        /* The conversion as text: `sign` and `body`; zeros go between them.
         * (`text` is scratch space, never submitted: no string header.) */
        text.data.length = 0;
        char sign = 0;
        bool numeric = true;
        switch(spec) {
            case 's': case 'r': case 'a': {
                if(!(spec == 's' ? py_str(value) : py_repr(value))) goto done;
                c11_sv sv = py_tosv(py_retval());
                if(precision >= 0) sv = str_prefix(sv, precision);
                c11_sbuf__write_sv(&text, sv);
                numeric = false;
                break;
            }
            case 'c': {
                if(py_isstr(value)) {
                    c11_sv sv = py_tosv(value);
                    if(c11_sv__u8_length(sv) != 1) FORMAT_FAIL(TypeError("%%c requires an int or a unicode character, not a string of length %d", c11_sv__u8_length(sv)));
                    c11_sbuf__write_sv(&text, sv);
                } else if(value->type == tp_int) {
                    py_i64 code = py_toint(value);
                    if(code < 0 || code > 0x10FFFF) FORMAT_FAIL(OverflowError("%%c arg not in range(0x110000)"));
                    char utf8[4];
                    int n = c11__u32_to_u8((uint32_t)code, utf8);
                    c11_sbuf__write_cstrn(&text, utf8, n);
                } else FORMAT_FAIL(TypeError("%%c requires an int or a unicode character, not %t", value->type));
                numeric = false;
                break;
            }
            case 'd': case 'i': case 'u': case 'o': case 'x': case 'X': {
                if(value->type == tp_bool) py_newint(value, py_tobool(value));
                else if(value->type == tp_float && (spec == 'd' || spec == 'i' || spec == 'u')) {
                    py_TValue truncated;
                    if(!tinypy_int_from_double(&truncated, py_tofloat(value))) goto done;
                    *value = truncated;
                }
                if(!tinypy_isinteger(value)) {
                    if(spec == 'd' || spec == 'i' || spec == 'u')
                        FORMAT_FAIL(TypeError("format argument: %%%c requires a real number, not %t", spec, value->type));
                    FORMAT_FAIL(TypeError("format argument: %%%c requires an integer, not %t", spec, value->type));
                }
                c11_sbuf digits;
                c11_sbuf__ctor(&digits);
                const int base = spec == 'o' ? 8 : spec == 'x' || spec == 'X' ? 16 : 10;
                if(!tinypy_int_write(&digits, value, base, spec == 'X')) {
                    c11_sbuf__dtor(&digits);
                    goto done;
                }
                const char* d = (const char*)digits.data.data + sizeof(c11_string);
                int n = digits.data.length - (int)sizeof(c11_string);
                if(n > 0 && d[0] == '-') { sign = '-'; d++; n--; }
                if(alternate && base != 10) {
                    c11_sbuf__write_char(&text, '0');
                    c11_sbuf__write_char(&text, spec == 'o' ? 'o' : spec);
                }
                if(precision > n) c11_sbuf__write_pad(&text, precision - n, '0');
                c11_sbuf__write_cstrn(&text, d, n);
                c11_sbuf__dtor(&digits);
                if(precision >= 0) zero = false;
                break;
            }
            case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': {
                py_f64 number;
                if(value->type == tp_float) number = py_tofloat(value);
                else if(value->type == tp_bool) number = py_tobool(value);
                else if(tinypy_isinteger(value)) {
                    if(!tinypy_int_to_double(value, &number)) goto done;
                } else FORMAT_FAIL(TypeError("format argument: %%%c requires a real number, not %t", spec, value->type));
                char format[8], small[64];
                snprintf(format, sizeof(format), alternate ? "%%#.*%c" : "%%.*%c", spec);
                const int digits = precision < 0 ? 6 : precision;
                int n = snprintf(small, sizeof(small), format, digits, number);
                char* out = small;
                if(n >= (int)sizeof(small)) {
                    out = py_malloc((size_t)n + 1);
                    snprintf(out, (size_t)n + 1, format, digits, number);
                }
                const char* d = out;
                if(n > 0 && d[0] == '-') { sign = '-'; d++; n--; }
                c11_sbuf__write_cstrn(&text, d, n);
                if(out != small) py_free(out);
                break;
            }
            default:
                FORMAT_FAIL(ValueError("unsupported format %%%c at position %d", spec, (int)(start - self->data)));
        }
        if(numeric && !sign) sign = plus ? '+' : space ? ' ' : 0;
        const c11_sv body = {text.data.data, text.data.length};
        const int length = c11_sv__u8_length(body) + (sign ? 1 : 0);
        const int pad = width > length ? width - length : 0;
        if(pad && !left && !(zero && numeric)) c11_sbuf__write_pad(&buf, pad, ' ');
        if(sign) c11_sbuf__write_char(&buf, sign);
        if(pad && !left && zero && numeric) {
            /* A base prefix stays in front of the zeros. */
            int prefix = alternate && (spec == 'o' || spec == 'x' || spec == 'X') ? 2 : 0;
            c11_sbuf__write_cstrn(&buf, body.data, prefix);
            c11_sbuf__write_pad(&buf, pad, '0');
            c11_sbuf__write_cstrn(&buf, body.data + prefix, body.size - prefix);
        } else c11_sbuf__write_sv(&buf, body);
        if(pad && left) c11_sbuf__write_pad(&buf, pad, ' ');
    }

    if(arg_index != args_count && !mapping)
        FORMAT_FAIL(TypeError("not all arguments converted during string formatting (required %d, got %d)",
                              arg_index, args_count));
    ok = true;
done:
#undef FORMAT_FAIL
#undef FORMAT_NEXT
    c11_sbuf__dtor(&text);
    py_pop();
    if(!ok) {
        c11_sbuf__dtor(&buf);
        return false;
    }
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

static bool str__add__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    c11_string* self = tinypy_tostr(&argv[0]);
    if(py_arg(1)->type != tp_str) {
        py_newnotimplemented(py_retval());
    } else {
        c11_string* other = tinypy_tostr(&argv[1]);
        char* p = py_newstrn(py_retval(), self->size + other->size);
        memcpy(p, self->data, self->size);
        memcpy(p + self->size, other->data, other->size);
    }
    return true;
}

/* `self` repeated `n` times (n <= 0: empty). Doubles the filled prefix. */
static bool str_repeat_into(py_Ref self_ref, py_i64 n) {
    c11_string* self = tinypy_tostr(self_ref);
    if(n <= 0 || self->size == 0) {
        py_newstr(py_retval(), "");
        return true;
    }
    if(n > INT_MAX / self->size) return ValueError("repeated string is too long");
    const int total = (int)n * self->size;
    char* p = py_newstrn(py_retval(), total);
    memcpy(p, self->data, self->size);
    int copied = self->size;
    while(copied < total) {
        const int chunk = copied < total - copied ? copied : total - copied;
        memcpy(p + copied, p, (size_t)chunk);
        copied += chunk;
    }
    return true;
}

/* The count a str or bytes is repeated by: an int, or a bool (an int in Python). */
static bool repeat_count(py_Ref value, py_i64* n) {
    if(value->type == tp_int) *n = py_toint(value);
    else if(value->type == tp_bool) *n = py_tobool(value) ? 1 : 0;
    else return false;
    return true;
}

static bool str__mul__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_i64 n;
    if(!repeat_count(py_arg(1), &n)) {
        py_newnotimplemented(py_retval());
        return true;
    }
    return str_repeat_into(&argv[0], n);
}

static bool str__rmul__(int argc, py_Ref argv) { return str__mul__(argc, argv); }

static bool str__contains__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(py_arg(1)->type != tp_str) {
        py_newnotimplemented(py_retval());
    } else {
        py_newbool(py_retval(), c11_sv__index2(py_tosv(&argv[0]), py_tosv(&argv[1]), 0) != -1);
    }
    return true;
}

static bool str__str__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    *py_retval() = argv[0];
    return true;
}

static bool str__repr__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    /* Single quotes, unless the text has them and no double quote. */
    const c11_sv text = py_tosv(&argv[0]);
    const bool single = memchr(text.data, '\'', (size_t)text.size) != NULL;
    const bool dbl = single && memchr(text.data, '"', (size_t)text.size) != NULL;
    c11_sbuf__write_quoted(&buf, text, single && !dbl ? '"' : '\'');
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

static bool str__iter__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    int* ud = py_newobject(py_retval(), tp_str_iterator, 1, sizeof(int));
    *ud = 0;
    py_setslot(py_retval(), 0, argv);  // keep a reference to the string
    return true;
}

/* The code point at index `i` (in range) as a one-character string. */
static void str_char_at(const StrView* v, int i, py_OutRef out) {
    if(STR_ASCII(*v)) {
        py_newstrv(out, (c11_sv){v->sv.data + i, 1});
        return;
    }
    const int b = str_offset(v, i);
    py_newstrv(out, (c11_sv){v->sv.data + b, c11__u8_header(v->sv.data[b], false)});
}

/* The code points [start, stop) with `step` as a new string. */
static void str_slice_into(const StrView* v, int start, int stop, int step, py_OutRef out) {
    if(step == 1) {
        if(stop <= start) {
            py_newstr(out, "");
            return;
        }
        const int b0 = str_offset(v, start);
        const int b1 = str_offset(v, stop);
        py_newstrv(out, (c11_sv){v->sv.data + b0, b1 - b0});
        return;
    }
    if(STR_ASCII(*v)) {
        int count = 0;
        TINYPY_SLICE_LOOP(i, start, stop, step) count++;
        char* p = py_newstrn(out, count);
        TINYPY_SLICE_LOOP(i, start, stop, step) *p++ = v->sv.data[i];
        return;
    }
    c11_string* res = c11_sv__u8_slice(v->sv, start, stop, step);
    py_newstrv(out, (c11_sv){res->data, res->size});
    c11_string__delete(res);
}

static bool str__getitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    StrView v = str_view(&argv[0]);
    py_Ref _1 = py_arg(1);
    if(_1->type == tp_int) {
        py_i64 index = py_toint(_1);
        if(index < 0) index += v.length;
        if((uint64_t)index >= (uint64_t)v.length) return IndexError("string index out of range");
        str_char_at(&v, (int)index, py_retval());
        return true;
    } else if(_1->type == tp_slice) {
        int start, stop, step;
        if(!tinypy__parse_int_slice(_1, v.length, &start, &stop, &step)) return false;
        str_slice_into(&v, start, stop, step, py_retval());
        return true;
    } else if(_1->type == tp_bigint) {
        return IndexError("cannot fit 'int' into an index-sized integer");
    } else {
        return TypeError("string indices must be integers");
    }
}

#define DEF_STR_CMP_OP(op, __f, __cond)                                                            \
    static bool str##op(int argc, py_Ref argv) {                                                   \
        PY_CHECK_ARGC(2);                                                                          \
        c11_string* self = tinypy_tostr(&argv[0]);                                                 \
        if(py_arg(1)->type != tp_str) {                                                            \
            py_newnotimplemented(py_retval());                                                     \
        } else {                                                                                   \
            c11_string* other = tinypy_tostr(&argv[1]);                                            \
            int res = __f(c11_string__sv(self), c11_string__sv(other));                            \
            py_newbool(py_retval(), __cond);                                                       \
        }                                                                                          \
        return true;                                                                               \
    }

DEF_STR_CMP_OP(__eq__, c11__sveq, res)
DEF_STR_CMP_OP(__ne__, c11__sveq, !res)
DEF_STR_CMP_OP(__lt__, c11_sv__cmp, res < 0)
DEF_STR_CMP_OP(__le__, c11_sv__cmp, res <= 0)
DEF_STR_CMP_OP(__gt__, c11_sv__cmp, res > 0)
DEF_STR_CMP_OP(__ge__, c11_sv__cmp, res >= 0)

#undef DEF_STR_CMP_OP

/*============================================================================
 * case (ASCII letters; other bytes pass through unchanged)
 *==========================================================================*/

static char ascii_lower(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static char ascii_upper(char c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }
static bool ascii_isalpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static bool ascii_isdigit(char c) { return c >= '0' && c <= '9'; }

static bool str_lower(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    c11_string* self = tinypy_tostr(&argv[0]);
    char* p = py_newstrn(py_retval(), self->size);
    for(int i = 0; i < self->size; i++)
        p[i] = ascii_lower(self->data[i]);
    return true;
}

static bool str_upper(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    c11_string* self = tinypy_tostr(&argv[0]);
    char* p = py_newstrn(py_retval(), self->size);
    for(int i = 0; i < self->size; i++)
        p[i] = ascii_upper(self->data[i]);
    return true;
}

static bool str_swapcase(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    c11_string* self = tinypy_tostr(&argv[0]);
    char* p = py_newstrn(py_retval(), self->size);
    for(int i = 0; i < self->size; i++) {
        char c = self->data[i];
        p[i] = c >= 'a' && c <= 'z' ? c - 32 : c >= 'A' && c <= 'Z' ? c + 32 : c;
    }
    return true;
}

static bool str_capitalize(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    c11_string* self = tinypy_tostr(&argv[0]);
    char* p = py_newstrn(py_retval(), self->size);
    for(int i = 0; i < self->size; i++)
        p[i] = i == 0 ? ascii_upper(self->data[i]) : ascii_lower(self->data[i]);
    return true;
}

static bool str_title(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    c11_string* self = tinypy_tostr(&argv[0]);
    char* p = py_newstrn(py_retval(), self->size);
    bool in_word = false;
    for(int i = 0; i < self->size; i++) {
        char c = self->data[i];
        if(ascii_isalpha(c)) {
            p[i] = in_word ? ascii_lower(c) : ascii_upper(c);
            in_word = true;
        } else {
            p[i] = c;
            if((unsigned char)c < 0x80) in_word = false; /* other scripts keep the word going */
        }
    }
    return true;
}

/*============================================================================
 * searching
 *==========================================================================*/

/* find/rfind/index/rindex(self, sub, start=0, end=None): a code point index or -1. */
static bool str_find_impl(int argc, py_Ref argv, bool reverse, bool raise) {
    PY_CHECK_ARG_TYPE(1, tp_str);
    StrView v = str_view(&argv[0]);
    c11_sv sub = py_tosv(&argv[1]);
    int b0, b1, c0, c1;
    if(!str_range(&v, argc > 2 ? &argv[2] : NULL, argc > 3 ? &argv[3] : NULL, &b0, &b1, &c0, &c1))
        return false;
    int res = -1;
    if(start_beyond(&v, argc, argv, 2)) {
        /* nothing */
    } else if(sub.size <= b1 - b0) {
        c11_sv window = {v.sv.data + b0, b1 - b0};
        int found = reverse ? c11_sv__rindex2(window, sub, window.size) : c11_sv__index2(window, sub, 0);
        if(found != -1) res = str_char_index(&v, b0 + found);
    } else if(sub.size == 0 && c0 <= v.length) {
        res = reverse ? c1 : c0;
    }
    if(res == -1 && raise) return ValueError("substring not found");
    py_newint(py_retval(), res);
    return true;
}

static bool str_find(int argc, py_Ref argv) { return str_find_impl(argc, argv, false, false); }
static bool str_rfind(int argc, py_Ref argv) { return str_find_impl(argc, argv, true, false); }
static bool str_index(int argc, py_Ref argv) { return str_find_impl(argc, argv, false, true); }
static bool str_rindex(int argc, py_Ref argv) { return str_find_impl(argc, argv, true, true); }

/* JS lastIndexOf(sub, fromIndex=None): the last match starting at or before fromIndex. */
static bool str_lastIndexOf(int argc, py_Ref argv) {
    PY_CHECK_ARG_TYPE(1, tp_str);
    StrView v = str_view(&argv[0]);
    c11_sv sub = py_tosv(&argv[1]);
    int from = v.length;
    if(argc > 2 && !py_isnone(&argv[2])) {
        if(!py_checkint(&argv[2])) return false;
        from = clamp_index(py_toint(&argv[2]), v.length);
    }
    const int sub_length = c11_sv__u8_length(sub);
    int end = from + sub_length;
    if(end > v.length) end = v.length;
    int found = c11_sv__rindex2(v.sv, sub, str_offset(&v, end));
    py_newint(py_retval(), found == -1 ? -1 : str_char_index(&v, found));
    return true;
}

static bool str_count(int argc, py_Ref argv) {
    PY_CHECK_ARG_TYPE(1, tp_str);
    StrView v = str_view(&argv[0]);
    c11_sv sub = py_tosv(&argv[1]);
    int b0, b1, c0, c1;
    if(!str_range(&v, argc > 2 ? &argv[2] : NULL, argc > 3 ? &argv[3] : NULL, &b0, &b1, &c0, &c1))
        return false;
    int res;
    if(start_beyond(&v, argc, argv, 2)) {
        res = 0;
    } else if(sub.size == 0) {
        res = c1 - c0 + 1;
    } else {
        c11_sv window = {v.sv.data + b0, b1 - b0};
        res = c11_sv__count(window, sub);
    }
    py_newint(py_retval(), res);
    return true;
}

static bool str_includes(int argc, py_Ref argv) {
    PY_CHECK_ARG_TYPE(1, tp_str);
    StrView v = str_view(&argv[0]);
    int b0, b1, c0, c1;
    if(!str_range(&v, argc > 2 ? &argv[2] : NULL, NULL, &b0, &b1, &c0, &c1)) return false;
    c11_sv window = {v.sv.data + b0, b1 - b0};
    py_newbool(py_retval(), c11_sv__index2(window, py_tosv(&argv[1]), 0) != -1);
    return true;
}

/* startswith/endswith(self, affix, start=0, end=None); the affix may be a tuple. */
static bool str_affix_impl(int argc, py_Ref argv, bool suffix) {
    StrView v = str_view(&argv[0]);
    int b0, b1, c0, c1;
    if(!str_range(&v, argc > 2 ? &argv[2] : NULL, argc > 3 ? &argv[3] : NULL, &b0, &b1, &c0, &c1))
        return false;
    c11_sv window = {v.sv.data + b0, b1 - b0};
    py_Ref affix = &argv[1];
    py_TValue* items = affix;
    int count = 1;
    if(affix->type == tp_tuple) {
        items = py_tuple_data(affix);
        count = py_tuple_len(affix);
    } else if(affix->type != tp_str) {
        return TypeError("%s first arg must be str or a tuple of str, not '%t'",
                         suffix ? "endswith" : "startswith",
                         affix->type);
    }
    for(int i = 0; i < count; i++) {
        if(!py_checkstr(&items[i])) return false;
        c11_sv a = py_tosv(&items[i]);
        if(suffix ? c11_sv__endswith(window, a) : c11_sv__startswith(window, a)) {
            py_newbool(py_retval(), true);
            return true;
        }
    }
    py_newbool(py_retval(), false);
    return true;
}

static bool str_startswith(int argc, py_Ref argv) { return str_affix_impl(argc, argv, false); }
static bool str_endswith(int argc, py_Ref argv) { return str_affix_impl(argc, argv, true); }

/* JS endsWith(suffix, end=None): the text up to `end`. */
static bool str_endswith_js(int argc, py_Ref argv) {
    py_TValue args[4];
    args[0] = argv[0];
    args[1] = argv[1];
    py_newnone(&args[2]);
    if(argc > 2) args[3] = argv[2];
    else py_newnone(&args[3]);
    return str_affix_impl(4, args, true);
}

/*============================================================================
 * building
 *==========================================================================*/

static bool str_join(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    c11_sv self = py_tosv(argv);

    /* A list or tuple of strings: measure, then one allocation and copies. */
    py_TValue* items;
    int count = tinypy_arrayview(py_arg(1), &items);
    if(count != -1) {
        size_t total = 0;
        for(int i = 0; i < count; i++) {
            if(items[i].type != tp_str) {
                return TypeError("sequence item %d: expected str instance, %t found", i, items[i].type);
            }
            total += (size_t)py_tosv(&items[i]).size;
        }
        if(count > 1) total += (size_t)self.size * (size_t)(count - 1);
        if(total > (size_t)INT_MAX) return ValueError("join result is too long");
        char* p = py_newstrn(py_retval(), (int)total);
        for(int i = 0; i < count; i++) {
            if(i != 0 && self.size) {
                memcpy(p, self.data, (size_t)self.size);
                p += self.size;
            }
            c11_sv item = py_tosv(&items[i]);
            memcpy(p, item.data, (size_t)item.size);
            p += item.size;
        }
        return true;
    }

    if(!py_iter(py_arg(1))) return false;
    py_push(py_retval());  // iter

    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    bool first = true;
    while(true) {
        int res = py_next(py_peek(-1));
        if(res == -1) {
            c11_sbuf__dtor(&buf);
            return false;
        }

        if(res == 0) break;

        if(!first) c11_sbuf__write_sv(&buf, self);
        if(!py_checkstr(py_retval())) {
            c11_sbuf__dtor(&buf);
            return false;
        }
        c11_string* item = tinypy_tostr(py_retval());
        c11_sbuf__write_cstrn(&buf, item->data, item->size);
        first = false;
    }

    py_pop();  // iter
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

/* replace(self, old, new, count=-1); replaceAll(self, old, new) binds the same. */
static bool str_replace(int argc, py_Ref argv) {
    PY_CHECK_ARG_TYPE(1, tp_str);
    PY_CHECK_ARG_TYPE(2, tp_str);
    c11_sv self = py_tosv(&argv[0]);
    c11_sv old = py_tosv(&argv[1]);
    c11_sv new_ = py_tosv(&argv[2]);
    py_i64 limit = -1;
    if(argc > 3) {
        PY_CHECK_ARG_TYPE(3, tp_int);
        limit = py_toint(&argv[3]);
    }
    if(limit == 0 || (old.size > 0 && c11_sv__index2(self, old, 0) == -1)) {
        *py_retval() = argv[0]; /* nothing to replace: the same string */
        return true;
    }
    if(old.size == 0) {
        /* new_ before every code point and at the end */
        c11_sbuf buf;
        c11_sbuf__ctor(&buf);
        int i = 0;
        py_i64 done = 0;
        while(i < self.size) {
            int n = c11__u8_header(self.data[i], false);
            if(limit < 0 || done < limit) {
                c11_sbuf__write_sv(&buf, new_);
                done++;
            }
            c11_sbuf__write_sv(&buf, (c11_sv){self.data + i, n});
            i += n;
        }
        if(limit < 0 || done < limit) c11_sbuf__write_sv(&buf, new_);
        c11_sbuf__py_submit(&buf, py_retval());
        return true;
    }
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    int start = 0;
    py_i64 done = 0;
    while(limit < 0 || done < limit) {
        int i = c11_sv__index2(self, old, start);
        if(i == -1) break;
        c11_sbuf__write_cstrn(&buf, self.data + start, i - start);
        c11_sbuf__write_sv(&buf, new_);
        start = i + old.size;
        done++;
    }
    c11_sbuf__write_cstrn(&buf, self.data + start, self.size - start);
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

/* concat(self, *values): the values converted with str() and appended. */
static bool str_concat(int argc, py_Ref argv) {
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    c11_sbuf__write_sv(&buf, py_tosv(&argv[0]));
    for(int i = 1; i < argc; i++) {
        if(argv[i].type == tp_str) {
            c11_sbuf__write_sv(&buf, py_tosv(&argv[i]));
        } else {
            if(!py_str(&argv[i])) {
                c11_sbuf__dtor(&buf);
                return false;
            }
            c11_sbuf__write_sv(&buf, py_tosv(py_retval()));
        }
    }
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

static bool str_repeat(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_int);
    py_i64 n = py_toint(&argv[1]);
    if(n < 0) return ValueError("repeat count must be non-negative");
    return str_repeat_into(&argv[0], n);
}

/* str.fromCharCode(*codes) / str.fromCodePoint(*codes) */
static bool str_fromCharCode(int argc, py_Ref argv) {
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    for(int i = 0; i < argc; i++) {
        if(!py_checkint(&argv[i])) {
            c11_sbuf__dtor(&buf);
            return false;
        }
        py_i64 code = py_toint(&argv[i]);
        char utf8[4];
        int n = code < 0 || code > 0x10FFFF ? -1 : c11__u32_to_u8((uint32_t)code, utf8);
        if(n == -1) {
            c11_sbuf__dtor(&buf);
            return ValueError("invalid code point: %d", (int)code);
        }
        c11_sbuf__write_cstrn(&buf, utf8, n);
    }
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

/*============================================================================
 * splitting
 *==========================================================================*/

static void str_split_emit(py_Ref list, const char* data, int size) {
    py_newstrv(py_list_emplace(list), (c11_sv){data, size});
}

/* split/rsplit(self, sep=None, maxsplit=-1) */
static bool str_split_impl(int argc, py_Ref argv, bool reverse) {
    c11_sv self = py_tosv(&argv[0]);
    py_i64 maxsplit = -1;
    if(argc > 2) {
        PY_CHECK_ARG_TYPE(2, tp_int);
        maxsplit = py_toint(&argv[2]);
    }
    py_Ref list = py_retval();
    py_newlist(list);
    if(argc == 1 || py_isnone(&argv[1])) {
        /* runs of whitespace separate; leading/trailing runs produce nothing */
        const char* p = self.data;
        const char* end = self.data + self.size;
        if(!reverse) {
            while(p < end) {
                while(p < end && is_ascii_space(*p))
                    p++;
                if(p >= end) break;
                if(maxsplit >= 0 && py_list_len(list) >= maxsplit) {
                    str_split_emit(list, p, (int)(end - p)); /* the rest, as it is */
                    return true;
                }
                const char* q = p;
                while(q < end && !is_ascii_space(*q))
                    q++;
                str_split_emit(list, p, (int)(q - p));
                p = q;
            }
            return true;
        }
        while(end > p) {
            while(end > p && is_ascii_space(end[-1]))
                end--;
            if(end <= p) break;
            if(maxsplit >= 0 && py_list_len(list) >= maxsplit) {
                str_split_emit(list, p, (int)(end - p)); /* the rest, as it is */
                break;
            }
            const char* q = end;
            while(q > p && !is_ascii_space(q[-1]))
                q--;
            str_split_emit(list, q, (int)(end - q));
            end = q;
        }
        /* the pieces were found from the end: reverse them */
        const int n = py_list_len(list);
        for(int i = 0; i < n / 2; i++)
            py_list_swap(list, i, n - 1 - i);
        return true;
    }
    PY_CHECK_ARG_TYPE(1, tp_str);
    c11_sv sep = py_tosv(&argv[1]);
    if(sep.size == 0) return ValueError("empty separator");
    if(!reverse) {
        int start = 0;
        while(maxsplit < 0 || py_list_len(list) < maxsplit) {
            int i = c11_sv__index2(self, sep, start);
            if(i == -1) break;
            str_split_emit(list, self.data + start, i - start);
            start = i + sep.size;
        }
        str_split_emit(list, self.data + start, self.size - start);
        return true;
    }
    int end = self.size;
    while(maxsplit < 0 || py_list_len(list) < maxsplit) {
        int i = c11_sv__rindex2(self, sep, end);
        if(i == -1) break;
        str_split_emit(list, self.data + i + sep.size, end - i - sep.size);
        end = i;
    }
    str_split_emit(list, self.data, end);
    const int n = py_list_len(list);
    for(int i = 0; i < n / 2; i++)
        py_list_swap(list, i, n - 1 - i);
    return true;
}

static bool str_split(int argc, py_Ref argv) { return str_split_impl(argc, argv, false); }
static bool str_rsplit(int argc, py_Ref argv) { return str_split_impl(argc, argv, true); }

static bool str_splitlines(int argc, py_Ref argv) {
    c11_sv self = c11_string__sv(tinypy_tostr(&argv[0]));
    c11_vector res;
    bool keepends = false;
    if(argc > 2) return TypeError("splitlines() takes at most 2 arguments");
    if(argc == 2) {
        if(!py_checkbool(&argv[1])) return false;
        keepends = py_tobool(&argv[1]);
    }
    res = c11_sv__splitlines(self, keepends);
    tinypy_newlist_sized(py_retval(), res.length, (int)sizeof(py_TValue));
    for(int i = 0; i < res.length; i++) {
        c11_sv part = c11__getitem(c11_sv, &res, i);
        py_newstrv(py_list_emplace(py_retval()), part);
    }
    c11_vector__dtor(&res);
    return true;
}

/* partition/rpartition(self, sep): (head, sep, tail) */
static bool str_partition_impl(int argc, py_Ref argv, bool reverse) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_str);
    c11_sv self = py_tosv(&argv[0]);
    c11_sv sep = py_tosv(&argv[1]);
    if(sep.size == 0) return ValueError("empty separator");
    int i = reverse ? c11_sv__rindex2(self, sep, self.size) : c11_sv__index2(self, sep, 0);
    py_Ref tuple = py_retval();
    py_newtuple(tuple, 3);
    if(i == -1) {
        if(reverse) {
            py_newstr(py_tuple_getitem(tuple, 0), "");
            py_newstr(py_tuple_getitem(tuple, 1), "");
            py_tuple_setitem(tuple, 2, &argv[0]);
        } else {
            py_tuple_setitem(tuple, 0, &argv[0]);
            py_newstr(py_tuple_getitem(tuple, 1), "");
            py_newstr(py_tuple_getitem(tuple, 2), "");
        }
        return true;
    }
    py_newstrv(py_tuple_getitem(tuple, 0), (c11_sv){self.data, i});
    py_tuple_setitem(tuple, 1, &argv[1]);
    py_newstrv(py_tuple_getitem(tuple, 2), (c11_sv){self.data + i + sep.size, self.size - i - sep.size});
    return true;
}

static bool str_partition(int argc, py_Ref argv) { return str_partition_impl(argc, argv, false); }
static bool str_rpartition(int argc, py_Ref argv) { return str_partition_impl(argc, argv, true); }

/*============================================================================
 * stripping, padding and slicing helpers
 *==========================================================================*/

/* strip/lstrip/rstrip(self, chars=None); trim/trimStart/trimEnd(self) */
static bool str__strip_impl(bool left, bool right, int argc, py_Ref argv) {
    c11_sv self = py_tosv(&argv[0]);
    c11_sv chars = STR_WHITESPACE;
    if(argc == 2 && !py_isnone(&argv[1])) {
        if(!py_checkstr(&argv[1])) return false;
        chars = py_tosv(&argv[1]);
    } else if(argc > 2) {
        return TypeError("strip() takes at most 2 arguments");
    }
    c11_sv res = c11_sv__strip(self, chars, left, right);
    if(res.size == self.size) {
        *py_retval() = argv[0];
        return true;
    }
    py_newstrv(py_retval(), res);
    return true;
}

static bool str_strip(int argc, py_Ref argv) { return str__strip_impl(true, true, argc, argv); }
static bool str_lstrip(int argc, py_Ref argv) { return str__strip_impl(true, false, argc, argv); }
static bool str_rstrip(int argc, py_Ref argv) { return str__strip_impl(false, true, argc, argv); }

static bool str_removeprefix(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_str);
    c11_sv self = py_tosv(&argv[0]);
    c11_sv prefix = py_tosv(&argv[1]);
    if(prefix.size > 0 && c11_sv__startswith(self, prefix)) {
        py_newstrv(py_retval(), (c11_sv){self.data + prefix.size, self.size - prefix.size});
    } else {
        *py_retval() = argv[0];
    }
    return true;
}

static bool str_removesuffix(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_str);
    c11_sv self = py_tosv(&argv[0]);
    c11_sv suffix = py_tosv(&argv[1]);
    if(suffix.size > 0 && c11_sv__endswith(self, suffix)) {
        py_newstrv(py_retval(), (c11_sv){self.data, self.size - suffix.size});
    } else {
        *py_retval() = argv[0];
    }
    return true;
}

static bool str_zfill(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_int);
    StrView v = str_view(&argv[0]);
    py_i64 width = py_toint(py_arg(1));
    if(width <= v.length) {
        *py_retval() = argv[0];
        return true;
    }
    const int delta = (int)width - v.length;
    char* p = py_newstrn(py_retval(), v.sv.size + delta);
    const char* src = v.sv.data;
    int size = v.sv.size;
    // a leading sign is kept in front; the padding goes after it
    if(size > 0 && (src[0] == '+' || src[0] == '-')) {
        *p++ = src[0];
        src++;
        size--;
    }
    memset(p, '0', (size_t)delta);
    memcpy(p + delta, src, (size_t)size);
    return true;
}

/* `fill` repeated to `count` code points, truncated (JS padStart/padEnd rule;
 * Python's single-character fill is the special case). */
static void write_fill(c11_sbuf* buf, const StrView* fill, int count) {
    if(fill->length == 1) {
        for(int i = 0; i < count; i++)
            c11_sbuf__write_sv(buf, fill->sv);
        return;
    }
    while(count >= fill->length) {
        c11_sbuf__write_sv(buf, fill->sv);
        count -= fill->length;
    }
    if(count > 0) c11_sbuf__write_cstrn(buf, fill->sv.data, str_offset(fill, count));
}

/* ljust/rjust/center(self, width, fillchar=' ') and padEnd/padStart(self, width, fill=' ').
 * `exact` demands a single fill character (Python). */
static bool str_pad_impl(int argc, py_Ref argv, int where, bool exact) {
    if(argc > 3) return TypeError("expected at most 2 arguments");
    PY_CHECK_ARG_TYPE(1, tp_int);
    StrView fill = {{" ", 1}, 1};
    if(argc == 3 && !py_isnone(&argv[2])) {
        if(!py_checkstr(&argv[2])) return false;
        fill = str_view(&argv[2]);
        if(exact && fill.length != 1)
            return TypeError("The fill character must be exactly one character long");
    }
    StrView v = str_view(&argv[0]);
    py_i64 width = py_toint(py_arg(1));
    if(width <= v.length || fill.length == 0) {
        *py_retval() = argv[0];
        return true;
    }
    const int delta = (int)width - v.length;
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    if(where < 0) { /* pad on the left */
        write_fill(&buf, &fill, delta);
        c11_sbuf__write_sv(&buf, v.sv);
    } else if(where > 0) { /* pad on the right */
        c11_sbuf__write_sv(&buf, v.sv);
        write_fill(&buf, &fill, delta);
    } else { /* center: Python puts the extra character on the left for odd widths of even strings */
        int left = delta / 2 + (delta & width & 1);
        write_fill(&buf, &fill, left);
        c11_sbuf__write_sv(&buf, v.sv);
        write_fill(&buf, &fill, delta - left);
    }
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

static bool str_ljust(int argc, py_Ref argv) { return str_pad_impl(argc, argv, 1, true); }
static bool str_rjust(int argc, py_Ref argv) { return str_pad_impl(argc, argv, -1, true); }
static bool str_center(int argc, py_Ref argv) { return str_pad_impl(argc, argv, 0, true); }
static bool str_padEnd(int argc, py_Ref argv) { return str_pad_impl(argc, argv, 1, false); }
static bool str_padStart(int argc, py_Ref argv) { return str_pad_impl(argc, argv, -1, false); }

static bool str_expandtabs(int argc, py_Ref argv) {
    py_i64 tabsize = 8;
    if(argc > 1) {
        PY_CHECK_ARG_TYPE(1, tp_int);
        tabsize = py_toint(&argv[1]);
    }
    c11_sv self = py_tosv(&argv[0]);
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    int column = 0;
    for(int i = 0; i < self.size; i++) {
        char c = self.data[i];
        if(c == '\t') {
            if(tabsize > 0) {
                int spaces = (int)(tabsize - column % tabsize);
                c11_sbuf__write_pad(&buf, spaces, ' ');
                column += spaces;
            }
        } else {
            c11_sbuf__write_char(&buf, c);
            if(c == '\n' || c == '\r') column = 0;
            else if(((unsigned char)c & 0xC0) != 0x80) column++;
        }
    }
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

/* at(self, i): the character at a possibly negative index, None out of range. */
static bool str_at(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_int);
    StrView v = str_view(&argv[0]);
    py_i64 i = py_toint(&argv[1]);
    if(i < 0) i += v.length;
    if(i < 0 || i >= v.length) {
        py_newnone(py_retval());
        return true;
    }
    str_char_at(&v, (int)i, py_retval());
    return true;
}

/* charAt(self, i=0): '' out of range (no negative indexing, as in JS). */
static bool str_charAt(int argc, py_Ref argv) {
    StrView v = str_view(&argv[0]);
    py_i64 i = 0;
    if(argc > 1) {
        PY_CHECK_ARG_TYPE(1, tp_int);
        i = py_toint(&argv[1]);
    }
    if(i < 0 || i >= v.length) {
        py_newstr(py_retval(), "");
        return true;
    }
    str_char_at(&v, (int)i, py_retval());
    return true;
}

/* codePointAt/charCodeAt(self, i=0): the code point at i, None out of range. */
static bool str_codePointAt(int argc, py_Ref argv) {
    StrView v = str_view(&argv[0]);
    py_i64 i = 0;
    if(argc > 1) {
        PY_CHECK_ARG_TYPE(1, tp_int);
        i = py_toint(&argv[1]);
    }
    if(i < 0 || i >= v.length) {
        py_newnone(py_retval());
        return true;
    }
    const int b = str_offset(&v, (int)i);
    const int n = c11__u8_header(v.sv.data[b], false);
    py_newint(py_retval(), c11__u8_value(n, v.sv.data + b));
    return true;
}

/* slice(self, start=0, end=None): JS semantics (negatives from the end, clamped). */
static bool str_slice(int argc, py_Ref argv) {
    StrView v = str_view(&argv[0]);
    int b0, b1, c0, c1;
    if(!str_range(&v, argc > 1 ? &argv[1] : NULL, argc > 2 ? &argv[2] : NULL, &b0, &b1, &c0, &c1))
        return false;
    py_newstrv(py_retval(), (c11_sv){v.sv.data + b0, b1 - b0});
    return true;
}

/* substring(self, start=0, end=None): JS semantics (negatives are 0, bounds swap). */
static bool str_substring(int argc, py_Ref argv) {
    StrView v = str_view(&argv[0]);
    py_i64 s = 0, e = v.length;
    if(argc > 1 && !py_isnone(&argv[1])) {
        PY_CHECK_ARG_TYPE(1, tp_int);
        s = py_toint(&argv[1]);
    }
    if(argc > 2 && !py_isnone(&argv[2])) {
        PY_CHECK_ARG_TYPE(2, tp_int);
        e = py_toint(&argv[2]);
    }
    if(s < 0) s = 0;
    if(e < 0) e = 0;
    if(s > v.length) s = v.length;
    if(e > v.length) e = v.length;
    if(s > e) {
        py_i64 t = s;
        s = e;
        e = t;
    }
    str_slice_into(&v, (int)s, (int)e, 1, py_retval());
    return true;
}

static bool str_localeCompare(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_str);
    int res = c11_sv__cmp(py_tosv(&argv[0]), py_tosv(&argv[1]));
    py_newint(py_retval(), res < 0 ? -1 : res > 0 ? 1 : 0);
    return true;
}

/*============================================================================
 * predicates: ASCII classes; without Unicode category tables, every code
 * point outside ASCII counts as a letter (isalpha, isalnum, isidentifier).
 *==========================================================================*/

typedef bool (*ByteClass)(unsigned char c);

static bool class_space(unsigned char c) { return is_ascii_space((char)c); }
static bool class_digit(unsigned char c) { return c >= '0' && c <= '9'; }
static bool class_alpha(unsigned char c) { return ascii_isalpha((char)c); }
static bool class_alnum(unsigned char c) { return class_alpha(c) || class_digit(c); }
static bool class_printable(unsigned char c) { return c >= 0x20 && c < 0x7F; }

/* Every code point satisfies `cls` (multibyte ones through `wide`), and there is one. */
static bool str_all_of(py_Ref s, ByteClass cls, bool (*wide)(int)) {
    c11_sv sv = py_tosv(s);
    if(sv.size == 0) return false;
    int i = 0;
    while(i < sv.size) {
        unsigned char c = (unsigned char)sv.data[i];
        if(c < 0x80) {
            if(!cls(c)) return false;
            i++;
        } else {
            int n = c11__u8_header(c, false);
            if(wide == NULL || !wide(c11__u8_value(n, sv.data + i))) return false;
            i += n;
        }
    }
    return true;
}

static bool wide_true(int c) { (void)c; return true; }

#define DEF_STR_PREDICATE(name, cls, wide)                                                         \
    static bool str_##name(int argc, py_Ref argv) {                                                \
        PY_CHECK_ARGC(1);                                                                          \
        py_newbool(py_retval(), str_all_of(&argv[0], cls, wide));                                  \
        return true;                                                                               \
    }

DEF_STR_PREDICATE(isspace, class_space, NULL)
DEF_STR_PREDICATE(isdigit, class_digit, NULL)
DEF_STR_PREDICATE(isalpha, class_alpha, wide_true)
DEF_STR_PREDICATE(isalnum, class_alnum, wide_true)
#undef DEF_STR_PREDICATE

static bool str_isprintable(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    c11_sv sv = py_tosv(&argv[0]);
    for(int i = 0; i < sv.size; i++) {
        unsigned char c = (unsigned char)sv.data[i];
        if(c < 0x80 && !class_printable(c)) {
            py_newbool(py_retval(), false);
            return true;
        }
    }
    py_newbool(py_retval(), true);
    return true;
}

static bool str_isascii(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    StrView v = str_view(&argv[0]);
    py_newbool(py_retval(), STR_ASCII(v));
    return true;
}

/* isupper/islower: at least one cased character and no cased character of the other case. */
static bool str_case_impl(int argc, py_Ref argv, bool upper) {
    PY_CHECK_ARGC(1);
    c11_sv sv = py_tosv(&argv[0]);
    bool cased = false;
    for(int i = 0; i < sv.size; i++) {
        char c = sv.data[i];
        if(c >= 'a' && c <= 'z') {
            if(upper) {
                py_newbool(py_retval(), false);
                return true;
            }
            cased = true;
        } else if(c >= 'A' && c <= 'Z') {
            if(!upper) {
                py_newbool(py_retval(), false);
                return true;
            }
            cased = true;
        }
    }
    py_newbool(py_retval(), cased);
    return true;
}

static bool str_isupper(int argc, py_Ref argv) { return str_case_impl(argc, argv, true); }
static bool str_islower(int argc, py_Ref argv) { return str_case_impl(argc, argv, false); }

static bool str_isidentifier(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    c11_sv sv = py_tosv(&argv[0]);
    bool ok = sv.size > 0;
    int i = 0;
    while(ok && i < sv.size) {
        unsigned char c = (unsigned char)sv.data[i];
        if(c < 0x80) {
            ok = c == '_' || ascii_isalpha((char)c) || (i > 0 && class_digit(c));
            i++;
        } else {
            i += c11__u8_header(c, false); /* a letter of another script */
        }
    }
    py_newbool(py_retval(), ok);
    return true;
}

static bool str_encode(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    int size;
    const char* data = py_tostrn(argv, &size);
    unsigned char* p = py_newbytes(py_retval(), size);
    memcpy(p, data, size);
    return true;
}

/* The arguments of one str.format() call and its field numbering. */
typedef struct FormatArgs {
    py_Ref args;
    int count;
    py_Ref keywords; /* a dict, or any mapping when `mapping` (format_map) */
    bool mapping;
    int automatic; /* last automatic index, -1 before the first */
    bool manual;
} FormatArgs;

static bool sv_is_digits(c11_sv sv) {
    if(sv.size == 0) return false;
    for(int i = 0; i < sv.size; i++)
        if(sv.data[i] < '0' || sv.data[i] > '9') return false;
    return true;
}

/*
 * One replacement field, `name.attr[key]!conversion:specification`, appended
 * to `out`. The name is empty (the next positional argument), a number, or a
 * keyword; a specification may itself contain fields (one level).
 */
static bool str_format_field(FormatArgs* fa, c11_sv field, c11_sbuf* out, int depth) {
    const char* const end = field.data + field.size;
    const char* p = field.data;
    for(int brackets = 0; p < end && (brackets || (*p != '!' && *p != ':')); p++) {
        if(*p == '[') brackets++;
        else if(*p == ']') brackets--;
    }
    c11_sv name = {field.data, (int)(p - field.data)};
    char conversion = 0;
    if(p < end && *p == '!') {
        if(p + 1 >= end) return ValueError("end of string while looking for conversion specifier");
        conversion = p[1];
        p += 2;
        if(p < end && *p != ':') return ValueError("expected ':' after conversion specifier");
    }
    c11_sv spec = {"", 0};
    if(p < end && *p == ':') spec = (c11_sv){p + 1, (int)(end - p - 1)};

    const char* const name_end = name.data + name.size;
    const char* q = name.data;
    while(q < name_end && *q != '.' && *q != '[') q++;
    c11_sv first = {name.data, (int)(q - name.data)};
    py_StackRef value = py_pushtmp();
    py_newnone(value);
    bool ok = false, nested = false;
    c11_sbuf expanded; /* the specification with its own fields replaced: only when it has any */
#define FIELD_FAIL(...) do { __VA_ARGS__; goto done; } while(0)
    if(first.size == 0 || sv_is_digits(first)) {
        py_i64 index;
        if(first.size == 0) {
            if(fa->manual)
                FIELD_FAIL(ValueError("cannot switch from manual field specification to automatic field numbering"));
            index = ++fa->automatic;
        } else {
            if(fa->automatic >= 0)
                FIELD_FAIL(ValueError("cannot switch from automatic field numbering to manual field specification"));
            fa->manual = true;
            if(c11__parse_uint(first, &index, 10) != IntParsing_SUCCESS)
                FIELD_FAIL(ValueError("Too many decimal digits in format string"));
        }
        if(index >= fa->count)
            FIELD_FAIL(IndexError("Replacement index %i out of range for positional args tuple", index));
        *value = fa->args[index];
    } else {
        py_newstrv(value, first);
        if(fa->mapping) {
            if(!py_getitem(fa->keywords, value)) goto done;
        } else {
            int found = fa->keywords != NULL ? py_dict_getitem(fa->keywords, value) : 0;
            if(found < 0) goto done;
            if(found == 0) FIELD_FAIL(KeyError(value));
        }
        *value = *py_retval();
    }
    while(q < name_end) {
        if(*q == '.') {
            const char* start = ++q;
            while(q < name_end && *q != '.' && *q != '[') q++;
            if(q == start) FIELD_FAIL(ValueError("Empty attribute in format string"));
            if(!py_getattr(value, py_namev((c11_sv){start, (int)(q - start)}))) goto done;
        } else if(*q == '[') {
            const char* start = ++q;
            while(q < name_end && *q != ']') q++;
            if(q >= name_end) FIELD_FAIL(ValueError("Missing ']' in format string"));
            c11_sv key_sv = {start, (int)(q - start)};
            q++;
            py_StackRef key = py_pushtmp();
            py_i64 number;
            if(sv_is_digits(key_sv) && c11__parse_uint(key_sv, &number, 10) == IntParsing_SUCCESS) py_newint(key, number);
            else py_newstrv(key, key_sv);
            bool found = py_getitem(value, key);
            py_pop();
            if(!found) goto done;
        } else {
            FIELD_FAIL(ValueError("Only '.' or '[' may follow ']' in format field specifier"));
        }
        *value = *py_retval();
    }
    if(conversion) {
        if(conversion != 'r' && conversion != 's' && conversion != 'a')
            FIELD_FAIL(ValueError("Unknown conversion specifier %c", conversion));
        if(!(conversion == 's' ? py_str(value) : py_repr(value))) goto done;
        *value = *py_retval();
    }
    if(memchr(spec.data, '{', (size_t)spec.size) != NULL) {
        if(depth > 0) FIELD_FAIL(ValueError("Max string recursion exceeded"));
        c11_sbuf__ctor(&expanded);
        nested = true;
        for(const char* c = spec.data; c < end;) {
            if(*c != '{') {
                c11_sbuf__write_char(&expanded, *c++);
                continue;
            }
            const char* start = ++c;
            while(c < end && *c != '}') c++;
            if(c >= end) FIELD_FAIL(ValueError("expected '}' before end of string"));
            if(!str_format_field(fa, (c11_sv){start, (int)(c - start)}, &expanded, depth + 1)) goto done;
            c++;
        }
        spec = (c11_sv){(const char*)expanded.data.data + sizeof(c11_string),
                        expanded.data.length - (int)sizeof(c11_string)};
    }
    if(!tinypy_format_spec(value, spec)) goto done;
    c11_sbuf__write_sv(out, py_tosv(py_retval()));
    ok = true;
done:
#undef FIELD_FAIL
    if(nested) c11_sbuf__dtor(&expanded);
    py_pop();
    return ok;
}

static bool str_format_with(c11_sv self, FormatArgs* fa) {
    const char* p = self.data;
    const char* const p_end = self.data + self.size;
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    while(p < p_end) {
        if(*p == '{') {
            if(p + 1 < p_end && p[1] == '{') {
                c11_sbuf__write_char(&buf, '{');
                p += 2;
                continue;
            }
            const char* start = ++p;
            /* A field ends at its own `}`: a specification may hold nested fields. */
            for(int depth = 0; p < p_end && (depth || *p != '}'); p++) {
                if(*p == '{') depth++;
                else if(*p == '}') depth--;
            }
            if(p >= p_end) {
                c11_sbuf__dtor(&buf);
                return ValueError(start >= p_end ? "Single '{' encountered in format string"
                                                 : "expected '}' before end of string");
            }
            if(!str_format_field(fa, (c11_sv){start, (int)(p - start)}, &buf, 0)) {
                c11_sbuf__dtor(&buf);
                return false;
            }
            p++;
        } else if(*p == '}') {
            if(p + 1 < p_end && p[1] == '}') {
                c11_sbuf__write_char(&buf, '}');
                p += 2;
            } else {
                c11_sbuf__dtor(&buf);
                return ValueError("Single '}' encountered in format string");
            }
        } else {
            const char* start = p;
            while(p < p_end && *p != '{' && *p != '}') p++;
            c11_sbuf__write_cstrn(&buf, start, (int)(p - start));
        }
    }
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

static bool str_format(int argc, py_Ref argv) {
    // format(self, *args, **kwargs)
    FormatArgs fa = {py_tuple_data(&argv[1]), py_tuple_len(&argv[1]), &argv[2], false, -1, false};
    return str_format_with(py_tosv(argv), &fa);
}

static bool str_format_map(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    FormatArgs fa = {NULL, 0, &argv[1], true, -1, false};
    return str_format_with(py_tosv(argv), &fa);
}

py_Type tinypy_str__register() {
    py_Type type = tinypy_newtype("str", tp_object, NULL, NULL, false, true);
    // no need to dtor because the memory is controlled by the object
    py_Ref t = py_tpobject(type);

    py_bindmagic(tp_str, __new__, str__new__);
    py_bindmagic(tp_str, __hash__, str__hash__);
    py_bindmagic(tp_str, __len__, str__len__);
    py_bindmagic(tp_str, __mod__, str__mod__);
    py_bindmagic(tp_str, __add__, str__add__);
    py_bindmagic(tp_str, __mul__, str__mul__);
    py_bindmagic(tp_str, __rmul__, str__rmul__);
    py_bindmagic(tp_str, __contains__, str__contains__);
    py_bindmagic(tp_str, __str__, str__str__);
    py_bindmagic(tp_str, __repr__, str__repr__);
    py_bindmagic(tp_str, __iter__, str__iter__);
    py_bindmagic(tp_str, __getitem__, str__getitem__);

    py_bindmagic(tp_str, __eq__, str__eq__);
    py_bindmagic(tp_str, __ne__, str__ne__);
    py_bindmagic(tp_str, __lt__, str__lt__);
    py_bindmagic(tp_str, __le__, str__le__);
    py_bindmagic(tp_str, __gt__, str__gt__);
    py_bindmagic(tp_str, __ge__, str__ge__);

    /* Python */
    py_bindmethod(tp_str, "lower", str_lower);
    py_bindmethod(tp_str, "upper", str_upper);
    py_bindmethod(tp_str, "casefold", str_lower);
    py_bindmethod(tp_str, "swapcase", str_swapcase);
    py_bindmethod(tp_str, "capitalize", str_capitalize);
    py_bindmethod(tp_str, "title", str_title);
    py_bind(t, "startswith(self, prefix, start=None, end=None)", str_startswith);
    py_bind(t, "endswith(self, suffix, start=None, end=None)", str_endswith);
    py_bindmethod(tp_str, "join", str_join);
    py_bindmethod(tp_str, "translate", str_translate);
    py_bind(t, "replace(self, old, new, count=-1)", str_replace);
    py_bind(t, "split(self, sep=None, maxsplit=-1)", str_split);
    py_bind(t, "rsplit(self, sep=None, maxsplit=-1)", str_rsplit);
    py_bindmethod(tp_str, "splitlines", str_splitlines);
    py_bindmethod(tp_str, "partition", str_partition);
    py_bindmethod(tp_str, "rpartition", str_rpartition);
    py_bind(t, "count(self, sub, start=None, end=None)", str_count);
    py_bind(t, "strip(self, chars=None)", str_strip);
    py_bind(t, "lstrip(self, chars=None)", str_lstrip);
    py_bind(t, "rstrip(self, chars=None)", str_rstrip);
    py_bindmethod(tp_str, "removeprefix", str_removeprefix);
    py_bindmethod(tp_str, "removesuffix", str_removesuffix);
    py_bindmethod(tp_str, "zfill", str_zfill);
    py_bind(t, "ljust(self, width, fillchar=' ')", str_ljust);
    py_bind(t, "rjust(self, width, fillchar=' ')", str_rjust);
    py_bind(t, "center(self, width, fillchar=' ')", str_center);
    py_bind(t, "expandtabs(self, tabsize=8)", str_expandtabs);
    py_bind(t, "find(self, sub, start=None, end=None)", str_find);
    py_bind(t, "rfind(self, sub, start=None, end=None)", str_rfind);
    py_bind(t, "index(self, sub, start=None, end=None)", str_index);
    py_bind(t, "rindex(self, sub, start=None, end=None)", str_rindex);
    py_bindmethod(tp_str, "isspace", str_isspace);
    py_bindmethod(tp_str, "isdigit", str_isdigit);
    py_bindmethod(tp_str, "isdecimal", str_isdigit);
    py_bindmethod(tp_str, "isnumeric", str_isdigit);
    py_bindmethod(tp_str, "isalpha", str_isalpha);
    py_bindmethod(tp_str, "isalnum", str_isalnum);
    py_bindmethod(tp_str, "isupper", str_isupper);
    py_bindmethod(tp_str, "islower", str_islower);
    py_bindmethod(tp_str, "isascii", str_isascii);
    py_bindmethod(tp_str, "isprintable", str_isprintable);
    py_bindmethod(tp_str, "isidentifier", str_isidentifier);
    py_bindmethod(tp_str, "encode", str_encode);
    py_bind(py_tpobject(tp_str), "format(self, *args, **kwargs)", str_format);
    py_bindmethod(tp_str, "format_map", str_format_map);

    /* JavaScript */
    py_bind(t, "includes(self, sub, start=None)", str_includes);
    py_bind(t, "indexOf(self, sub, start=None)", str_find);
    py_bind(t, "lastIndexOf(self, sub, fromIndex=None)", str_lastIndexOf);
    py_bind(t, "startsWith(self, prefix, start=None)", str_startswith);
    py_bind(t, "endsWith(self, suffix, end=None)", str_endswith_js);
    py_bind(t, "padStart(self, width, fill=' ')", str_padStart);
    py_bind(t, "padEnd(self, width, fill=' ')", str_padEnd);
    py_bindmethod(tp_str, "trim", str_strip);
    py_bindmethod(tp_str, "trimStart", str_lstrip);
    py_bindmethod(tp_str, "trimEnd", str_rstrip);
    py_bindmethod(tp_str, "repeat", str_repeat);
    py_bindmethod(tp_str, "at", str_at);
    py_bind(t, "charAt(self, index=0)", str_charAt);
    py_bind(t, "charCodeAt(self, index=0)", str_codePointAt);
    py_bind(t, "codePointAt(self, index=0)", str_codePointAt);
    py_bind(t, "slice(self, start=None, end=None)", str_slice);
    py_bind(t, "substring(self, start=None, end=None)", str_substring);
    py_bindmethod(tp_str, "toUpperCase", str_upper);
    py_bindmethod(tp_str, "toLowerCase", str_lower);
    py_bindmethod(tp_str, "replaceAll", str_replace);
    py_bindmethod(tp_str, "concat", str_concat);
    py_bindmethod(tp_str, "localeCompare", str_localeCompare);
    return type;
}

/* Bindings that need types registered after str (staticmethod). */
void tinypy_str__register_late(void) {
    py_bindstaticmethod(tp_str, "fromCharCode", str_fromCharCode);
    py_bindstaticmethod(tp_str, "maketrans", str_maketrans);
    py_bindstaticmethod(tp_bytes, "fromhex", bytes_fromhex);
    py_bindstaticmethod(tp_str, "fromCodePoint", str_fromCharCode);
}

TINYPY_DEFINE_NEXT_WRAPPER(str_iterator)

int str_iterator__iternext(py_Ref self) {
    int* ud = py_touserdata(self);
    int size;
    const char* data = py_tostrn(py_getslot(self, 0), &size);
    if(*ud == size) {
        py_newnil(py_retval());
        return 0;
    }
    int start = *ud;
    int len = c11__u8_header(data[*ud], false);
    *ud += len;
    py_newstrv(py_retval(), (c11_sv){data + start, len});
    return 1;
}

py_Type tinypy_str_iterator__register() {
    py_Type type = tinypy_newtype("str_iterator", tp_object, NULL, NULL, false, true);

    py_bindmagic(type, __iter__, tinypy_wrapper__self);
    py_bindmagic(type, __next__, str_iterator__next__);
    return type;
}

static bool bytes__new__(int argc, py_Ref argv) {
    if(argc == 1) {
        py_newbytes(py_retval(), 0);
        return true;
    }
    if(argc == 3 && py_isstr(&argv[1])) {
        // bytes(text, encoding): the text is UTF-8 already
        c11_sv sv = py_tosv(&argv[1]);
        memcpy(py_newbytes(py_retval(), sv.size), sv.data, (size_t)sv.size);
        return true;
    }
    if(argc > 2) return TypeError("bytes() takes at most 1 argument");
    if(argv[1].type == tp_bytes) {
        py_assign(py_retval(), &argv[1]);
        return true;
    }
    if(argv[1].type == tp_int) {
        // bytes(n): n zero bytes
        const py_i64 n = py_toint(&argv[1]);
        if(n < 0 || n > INT32_MAX) return ValueError("negative count");
        memset(py_newbytes(py_retval(), (int)n), 0, (size_t)n);
        return true;
    }
    if(py_isstr(&argv[1])) return TypeError("string argument without an encoding");
    py_TValue* p;
    int length = tinypy_arrayview(&argv[1], &p);
    if(length == -1) {
        /* an object with __bytes__, or any iterable of ints */
        py_Ref convert = py_tpfindname(argv[1].type, py_name("__bytes__"));
        if(convert != NULL) {
            if(!py_call(convert, 1, &argv[1])) return false;
            if(py_retval()->type != tp_bytes) return TypeError("__bytes__ returned non-bytes");
            return true;
        }
        if(!py_tpcall(tp_list, 1, &argv[1])) return false;
        argv[1] = *py_retval();
        length = tinypy_arrayview(&argv[1], &p);
    }
    unsigned char* data = py_newbytes(py_retval(), length);
    length = tinypy_arrayview(&argv[1], &p);
    for(int i = 0; i < length; i++) {
        if(!py_checktype(&p[i], tp_int)) return false;
        py_i64 v = py_toint(&p[i]);
        if(v < 0 || v > 255) return ValueError("bytes must be in range(0, 256)");
        data[i] = v;
    }
    return true;
}

static bool bytes__repr__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    c11_bytes* self = py_touserdata(&argv[0]);
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    /* Every byte outside printable ASCII is \xNN (bytes are not text); double
     * quotes only when there is a ' and no ". */
    const bool single = memchr(self->data, '\'', (size_t)self->size) == NULL ||
                        memchr(self->data, '"', (size_t)self->size) != NULL;
    const char quote = single ? '\'' : '"';
    c11_sbuf__write_char(&buf, 'b');
    c11_sbuf__write_char(&buf, quote);
    for(int i = 0; i < self->size; i++) {
        const unsigned char c = self->data[i];
        if(c == quote || c == '\\') {
            c11_sbuf__write_char(&buf, '\\');
            c11_sbuf__write_char(&buf, (char)c);
        } else if(c == '\n') c11_sbuf__write_cstrn(&buf, "\\n", 2);
        else if(c == '\r') c11_sbuf__write_cstrn(&buf, "\\r", 2);
        else if(c == '\t') c11_sbuf__write_cstrn(&buf, "\\t", 2);
        else if(c < 0x20 || c >= 0x7f) {
            c11_sbuf__write_cstrn(&buf, "\\x", 2);
            c11_sbuf__write_char(&buf, TINYPY_HEX_TABLE[c >> 4]);
            c11_sbuf__write_char(&buf, TINYPY_HEX_TABLE[c & 0xf]);
        } else c11_sbuf__write_char(&buf, (char)c);
    }
    c11_sbuf__write_char(&buf, quote);
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

static bool bytes__getitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    int size;
    unsigned char* data = py_tobytes(&argv[0], &size);
    py_Ref _1 = py_arg(1);
    if(_1->type == tp_int) {
        py_i64 index = py_toint(_1);
        if(!tinypy__normalize_index(&index, size)) return false;
        py_newint(py_retval(), data[index]);
        return true;
    } else if(_1->type == tp_slice) {
        int start, stop, step;
        bool ok = tinypy__parse_int_slice(_1, size, &start, &stop, &step);
        if(!ok) return false;
        c11_vector res;
        c11_vector__ctor(&res, sizeof(unsigned char));
        for(int i = start; step > 0 ? i < stop : i > stop; i += step) {
            c11_vector__push(unsigned char, &res, data[i]);
        }
        unsigned char* p = py_newbytes(py_retval(), res.length);
        memcpy(p, res.data, res.length);
        c11_vector__dtor(&res);
        return true;
    } else if(_1->type == tp_bigint) {
        return IndexError("cannot fit 'int' into an index-sized integer");
    } else {
        return TypeError("bytes indices must be integers");
    }
}

static bool bytes__eq__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    c11_bytes* self = py_touserdata(&argv[0]);
    if(!py_istype(&argv[1], tp_bytes)) {
        py_newnotimplemented(py_retval());
    } else {
        c11_bytes* other = py_touserdata(&argv[1]);
        py_newbool(py_retval(), c11_bytes__eq(self, other));
    }
    return true;
}

static bool bytes__ne__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    c11_bytes* self = py_touserdata(&argv[0]);
    if(!py_istype(&argv[1], tp_bytes)) {
        py_newnotimplemented(py_retval());
    } else {
        c11_bytes* other = py_touserdata(&argv[1]);
        py_newbool(py_retval(), !c11_bytes__eq(self, other));
    }
    return true;
}

static bool bytes__hash__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    c11_bytes* self = py_touserdata(&argv[0]);
    uint64_t res = tinypy_hash_bytes(self->data, (size_t)self->size);
    py_newint(py_retval(), res);
    return true;
}

static bool bytes__add__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    c11_bytes* self = py_touserdata(&argv[0]);
    if(py_arg(1)->type != tp_bytes) {
        py_newnotimplemented(py_retval());
    } else {
        c11_bytes* other = py_touserdata(&argv[1]);
        unsigned char* p = py_newbytes(py_retval(), self->size + other->size);
        memcpy(p, self->data, self->size);
        memcpy(p + self->size, other->data, other->size);
    }
    return true;
}

/* bytes * n, n * bytes: the bytes n times over (n <= 0: none). */
static bool bytes__mul__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_i64 n;
    if(!repeat_count(py_arg(1), &n)) {
        py_newnotimplemented(py_retval());
        return true;
    }
    c11_bytes* self = py_touserdata(&argv[0]);
    const int size = self->size;
    if(n <= 0 || size == 0) {
        (void)py_newbytes(py_retval(), 0);
        return true;
    }
    if(n > INT_MAX / size) return ValueError("repeated bytes are too long");
    const int total = (int)n * size;
    unsigned char* p = py_newbytes(py_retval(), total);
    self = py_touserdata(&argv[0]);
    memcpy(p, self->data, (size_t)size);
    int copied = size;
    while(copied < total) {
        const int chunk = copied < total - copied ? copied : total - copied;
        memcpy(p + copied, p, (size_t)chunk);
        copied += chunk;
    }
    return true;
}

static bool bytes_decode(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    int size;
    unsigned char* data = py_tobytes(&argv[0], &size);
    py_newstrv(py_retval(), (c11_sv){(const char*)data, size});
    return true;
}

static bool bytes_hex(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    int size;
    unsigned char* data = py_tobytes(&argv[0], &size);
    char* text = py_malloc((size_t)size * 2 + 1);
    for(int i = 0; i < size; i++) {
        text[2 * i] = TINYPY_HEX_TABLE[data[i] >> 4];
        text[2 * i + 1] = TINYPY_HEX_TABLE[data[i] & 15];
    }
    py_newstrv(py_retval(), (c11_sv){text, size * 2});
    py_free(text);
    return true;
}

static int hex_digit(char c) {
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool bytes_fromhex(int argc, py_Ref argv) {
    // bytes.fromhex(text): pairs of hex digits, spaces between the bytes allowed
    py_Ref text = py_arg(argc - 1);
    if(!py_checkstr(text)) return false;
    c11_sv sv = py_tosv(text);
    unsigned char* out = py_malloc((size_t)sv.size / 2 + 1);
    int n = 0;
    for(int i = 0; i < sv.size;) {
        if(sv.data[i] == ' ' || sv.data[i] == '\t' || sv.data[i] == '\n') {
            i++;
            continue;
        }
        const int high = hex_digit(sv.data[i]), low = i + 1 < sv.size ? hex_digit(sv.data[i + 1]) : -1;
        if(high < 0 || low < 0) {
            py_free(out);
            return ValueError("non-hexadecimal number found in fromhex() arg at position %d", high < 0 ? i : i + 1);
        }
        out[n++] = (unsigned char)(high * 16 + low);
        i += 2;
    }
    memcpy(py_newbytes(py_retval(), n), out, (size_t)n);
    py_free(out);
    return true;
}

/* str.translate(table): each character through table[ord(c)]; a missing key
 * keeps it, None deletes it, an int is a code point, a str replaces it. */
static bool str_translate(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    py_StackRef key = py_pushtmp();
    py_newnone(key);
    c11_sv self = py_tosv(py_arg(0));
    for(int i = 0; i < self.size;) {
        const int n = c11__u8_header((unsigned char)self.data[i], false);
        const int code = c11__u8_value(n, self.data + i);
        py_newint(key, code);
        py_StackRef p0 = py_peek(0);
        if(!py_getitem(py_arg(1), key)) {
            if(!py_matchexc(tp_LookupError)) {
                c11_sbuf__dtor(&buf);
                return false;
            }
            py_clearexc(p0);
            self = py_tosv(py_arg(0));
            c11_sbuf__write_cstrn(&buf, self.data + i, n);
        } else if(py_isstr(py_retval())) {
            c11_sbuf__write_sv(&buf, py_tosv(py_retval()));
        } else if(py_retval()->type == tp_int) {
            char utf8[4];
            const py_i64 mapped = py_toint(py_retval());
            if(mapped < 0 || mapped > 0x10FFFF) {
                c11_sbuf__dtor(&buf);
                return ValueError("character mapping must be in range(0x110000)");
            }
            c11_sbuf__write_cstrn(&buf, utf8, c11__u32_to_u8((uint32_t)mapped, utf8));
        } else if(!py_isnone(py_retval())) {
            c11_sbuf__dtor(&buf);
            return TypeError("character mapping must return integer, None or str");
        }
        self = py_tosv(py_arg(0));
        i += n;
    }
    py_pop();
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

/* str.maketrans(mapping) / str.maketrans(from, to[, delete]) */
static bool str_maketrans(int argc, py_Ref argv) {
    if(argc < 1 || argc > 3) return TypeError("maketrans() takes 1 to 3 arguments (%d given)", argc);
    py_StackRef table = py_pushtmp();
    py_newdict(table);
    py_StackRef key = py_pushtmp();
    py_newnone(key);
    py_StackRef value = py_pushtmp();
    py_newnone(value);
    bool ok = true;
    if(argc == 1) {
        /* keys that are one-character strings become code points */
        if(!py_checkinstance(py_arg(0), tp_dict)) ok = false;
        if(ok && (ok = py_iter(py_arg(0)))) {
            py_StackRef iterator = py_pushtmp();
            *iterator = *py_retval();
            while(ok) {
                int status = py_next(iterator);
                if(status <= 0) {
                    ok = status == 0;
                    break;
                }
                *key = *py_retval();
                if((ok = py_getitem(py_arg(0), key))) {
                    *value = *py_retval();
                    if(py_isstr(key)) {
                        c11_sv sv = py_tosv(key);
                        if(c11_sv__u8_length(sv) != 1) ok = ValueError("string keys in translate table must be of length 1");
                        else py_newint(key, c11__u8_value(c11__u8_header((unsigned char)sv.data[0], false), sv.data));
                    }
                    ok = ok && py_dict_setitem(table, key, value);
                }
            }
            py_pop();
        }
    } else {
        ok = py_checkstr(py_arg(0)) && py_checkstr(py_arg(1)) && (argc < 3 || py_checkstr(py_arg(2)));
        if(ok && c11_sv__u8_length(py_tosv(py_arg(0))) != c11_sv__u8_length(py_tosv(py_arg(1))))
            ok = ValueError("the first two maketrans arguments must have equal length");
        if(ok) {
            c11_sv from = py_tosv(py_arg(0)), to = py_tosv(py_arg(1));
            for(int i = 0, j = 0; ok && i < from.size;) {
                const int n = c11__u8_header((unsigned char)from.data[i], false);
                const int m = c11__u8_header((unsigned char)to.data[j], false);
                py_newint(key, c11__u8_value(n, from.data + i));
                py_newint(value, c11__u8_value(m, to.data + j));
                ok = py_dict_setitem(table, key, value);
                i += n;
                j += m;
            }
        }
        if(ok && argc == 3) {
            c11_sv gone = py_tosv(py_arg(2));
            py_newnone(value);
            for(int i = 0; ok && i < gone.size;) {
                const int n = c11__u8_header((unsigned char)gone.data[i], false);
                py_newint(key, c11__u8_value(n, gone.data + i));
                ok = py_dict_setitem(table, key, value);
                i += n;
            }
        }
    }
    if(ok) py_assign(py_retval(), table);
    py_shrink(3);
    return ok;
}

static bool bytes__len__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    c11_bytes* self = py_touserdata(&argv[0]);
    py_newint(py_retval(), self->size);
    return true;
}


static bool bytes__iter__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    int* ud = py_newobject(py_retval(), tp_bytes_iterator, 1, sizeof(int));
    *ud = 0;
    py_setslot(py_retval(), 0, argv);  
    return true;
}

bool bytes_iterator__next__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);

    int* index = py_touserdata(&argv[0]);

    int size;
    unsigned char* data =
        py_tobytes(py_getslot(argv,0), &size);

    if(*index == size)
        return StopIteration();

    py_newint(py_retval(), data[*index]);
    (*index)++;

    return true;
}

py_Type tinypy_bytes_iterator__register() {
    py_Type type =
        tinypy_newtype("bytes_iterator", tp_object, NULL, NULL, false, true);

    py_bindmagic(type, __iter__, tinypy_wrapper__self);
    py_bindmagic(type, __next__, bytes_iterator__next__);

    return type;
}


py_Type tinypy_bytes__register() {
    py_Type type = tinypy_newtype("bytes", tp_object, NULL, NULL, false, true);
    // no need to dtor because the memory is controlled by the object

    py_bindmagic(tp_bytes, __new__, bytes__new__);
    py_bindmagic(tp_bytes, __repr__, bytes__repr__);
    py_bindmagic(tp_bytes, __getitem__, bytes__getitem__);
    py_bindmagic(tp_bytes, __eq__, bytes__eq__);
    py_bindmagic(tp_bytes, __ne__, bytes__ne__);
    py_bindmagic(tp_bytes, __add__, bytes__add__);
    py_bindmagic(tp_bytes, __mul__, bytes__mul__);
    py_bindmagic(tp_bytes, __rmul__, bytes__mul__);
    py_bindmagic(tp_bytes, __hash__, bytes__hash__);
    py_bindmagic(tp_bytes, __len__, bytes__len__);
    py_bindmagic(tp_bytes, __iter__, bytes__iter__);


    py_bindmethod(tp_bytes, "decode", bytes_decode);
    py_bindmethod(tp_bytes, "hex", bytes_hex);
    return type;
}

#undef DEF_STR_CMP_OP
