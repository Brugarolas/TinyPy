#include "tinypy/common/sstream.h"
#include "tinypy/interpreter/intops.h"
#include "tinypy/common/str.h"
#include "tinypy/common/floatconv.h"
#include "tinypy/common/utils.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/typeinfo.h"
#include "tinypy/objects/error.h"
#include "tinypy/tinypy.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>

/* Operator helpers shared by the register VM, the C-API and builtins. */
const char* tinypy_op2str(py_Name op) {
    if(__eq__ == op) return "==";
    if(__ne__ == op) return "!=";
    if(__lt__ == op) return "<";
    if(__le__ == op) return "<=";
    if(__gt__ == op) return ">";
    if(__ge__ == op) return ">=";
    if(__add__ == op) return "+";
    if(__sub__ == op) return "-";
    if(__mul__ == op) return "*";
    if(__truediv__ == op) return "/";
    if(__floordiv__ == op) return "//";
    if(__mod__ == op) return "%";
    if(__pow__ == op) return "**";
    if(__lshift__ == op) return "<<";
    if(__rshift__ == op) return ">>";
    if(__and__ == op) return "&";
    if(__or__ == op) return "|";
    if(__xor__ == op) return "^";
    if(__neg__ == op) return "-";
    if(__pos__ == op) return "+";
    if(__invert__ == op) return "~";
    if(__matmul__ == op) return "@";
    return py_name2str(op);
}

bool tinypy_unary_op(py_Name op, py_Ref value) {
    py_Ref magic = py_tpfindmagic(value->type, op);
    if(magic == NULL) return TypeError("bad operand type for unary %s: '%t'", tinypy_op2str(op), value->type);
    return py_call(magic, 1, value);
}

bool tinypy_stack_binaryop(VM* self, py_Name op, py_Name rop) {
    // [a, b]
    py_Ref magic = py_tpfindmagic((self->stack.sp - 2)->type, op);
    if(magic) {
        bool ok = py_call(magic, 2, (self->stack.sp - 2));
        if(!ok) return false;
        if(self->last_retval.type != tp_NotImplementedType) return true;
    }
    // try reverse operation
    if(rop) {
        // [a, b] -> [b, a]
        py_TValue tmp = *(self->stack.sp - 1);
        *(self->stack.sp - 1) = *(self->stack.sp - 2);
        *(self->stack.sp - 2) = tmp;
        magic = py_tpfindmagic((self->stack.sp - 2)->type, rop);
        if(magic) {
            bool ok = py_call(magic, 2, (self->stack.sp - 2));
            if(!ok) return false;
            if(self->last_retval.type != tp_NotImplementedType) return true;
        }
    }
    // eq/ne op never fails
    bool res = py_isidentical((self->stack.sp - 2), (self->stack.sp - 1));
    if(op == __eq__) {
        py_newbool(py_retval(), res);
        return true;
    }
    if(op == __ne__) {
        py_newbool(py_retval(), !res);
        return true;
    }

    py_Type lhs_t = rop ? (self->stack.sp - 1)->type : (self->stack.sp - 2)->type;
    py_Type rhs_t = rop ? (self->stack.sp - 2)->type : (self->stack.sp - 1)->type;
    return TypeError("unsupported operand type(s) for '%s': '%t' and '%t'",
                     tinypy_op2str(op),
                     lhs_t,
                     rhs_t);
}

/* A format specification: [[fill]align][sign][z][#][0][width][grouping][.precision][type] */
typedef struct FormatSpec {
    c11_sv fill; /* one character */
    char align;  /* '<', '>', '=', '^', or 0: the default of the value's kind */
    char sign;   /* '+', '-', ' ', or 0 */
    bool alternate, zero;
    int width, precision; /* -1: not given */
    char grouping;        /* ',', '_', or 0 */
    char type;            /* 0: not given */
} FormatSpec;

static bool format_spec_parse(c11_sv spec, FormatSpec* out) {
    const char* p = spec.data;
    const char* const end = p + spec.size;
    *out = (FormatSpec){{" ", 1}, 0, 0, false, false, -1, -1, 0, 0};
    if(p < end) {
        int n = c11__u8_header((unsigned char)*p, true);
        if(n <= 0) n = 1;
        if(p + n < end && (p[n] == '<' || p[n] == '>' || p[n] == '=' || p[n] == '^')) {
            out->fill = (c11_sv){p, n};
            out->align = p[n];
            p += n + 1;
        } else if(*p == '<' || *p == '>' || *p == '=' || *p == '^') {
            out->align = *p++;
        }
    }
    if(p < end && (*p == '+' || *p == '-' || *p == ' ')) out->sign = *p++;
    if(p < end && *p == 'z') p++;
    if(p < end && *p == '#') {
        out->alternate = true;
        p++;
    }
    if(p < end && *p == '0') {
        out->zero = true;
        p++;
    }
    if(p < end && *p >= '0' && *p <= '9') {
        out->width = 0;
        while(p < end && *p >= '0' && *p <= '9') {
            if(out->width > 100000000) return ValueError("Too many decimal digits in format string");
            out->width = out->width * 10 + (*p++ - '0');
        }
    }
    if(p < end && (*p == ',' || *p == '_')) out->grouping = *p++;
    if(p < end && *p == '.') {
        p++;
        if(p >= end || *p < '0' || *p > '9') return ValueError("Format specifier missing precision");
        out->precision = 0;
        while(p < end && *p >= '0' && *p <= '9') {
            if(out->precision > 100000000) return ValueError("Too many decimal digits in format string");
            out->precision = out->precision * 10 + (*p++ - '0');
        }
    }
    if(p < end) out->type = *p++;
    if(p != end) return ValueError("Invalid format specifier");
    return true;
}

/* `digits` with a separator every `group` of them, counted from the right,
 * written at `out`: the number of bytes. */
static int format_grouped(char* out, const char* digits, int n, int zeros, int group, char separator) {
    int length = 0;
    const int total = zeros + n;
    for(int i = 0; i < total; i++) {
        if(i > 0 && separator && (total - i) % group == 0) out[length++] = separator;
        out[length++] = i < zeros ? '0' : digits[i - zeros];
    }
    return length;
}

/* Zero padding of a grouped number goes through the groups (`00,001,234`):
 * the leading zeros that bring `n` digits plus `other` characters to `width`. */
static int format_group_zeros(const FormatSpec* f, int n, int other, int group) {
    if(!f->grouping || !f->zero || f->align) return 0;
    int digits = n;
    while(digits + (digits - 1) / group + other < f->width) digits++;
    return digits - n;
}

/*
 * `format(val, spec)` without the `__format__` hook: the result goes to
 * py_retval(). Integers take the types b c d o x X n and, converted to float,
 * the float ones; floats take e E f F g G n %; anything else is formatted as
 * its str() (type s or none), which a precision truncates. The usual fields
 * are built in buffers on the C stack.
 */
static bool format_with_spec(py_Ref val, c11_sv spec) {
    FormatSpec f;
    if(!format_spec_parse(spec, &f)) return false;
    char stack[448], digits[400];
    char* heap = NULL;       /* owns `text` when it does not fit `stack` */
    const char* text = stack; /* prefix, digits or characters: what follows the sign */
    int n = 0, prefix = 0;   /* bytes of text; of those, the base prefix */
    char sign = 0;
    bool numeric = false, failed = false;
#define SPEC_FAIL(...) do { __VA_ARGS__; failed = true; goto done; } while(0)
    const bool integer = tinypy_isinteger(val) ||
                         (val->type == tp_bool && f.type && strchr("bcdoxXneEfFgG%", f.type) != NULL);
    const bool float_type = f.type && strchr("eEfFgG%", f.type) != NULL;
    if(integer && !float_type) {
        if(f.type && strchr("bcdoxXn", f.type) == NULL)
            SPEC_FAIL(ValueError("Unknown format code '%c' for object of type '%t'", f.type, val->type));
        if(f.precision >= 0) SPEC_FAIL(ValueError("Precision not allowed in integer format specifier"));
        numeric = true;
        if(f.type == 'c') {
            if(f.sign) SPEC_FAIL(ValueError("Sign not allowed with integer format specifier 'c'"));
            py_i64 code = val->type == tp_int ? py_toint(val) : val->type == tp_bool ? py_tobool(val) : -1;
            if(code < 0 || code > 0x10FFFF) SPEC_FAIL(OverflowError("%%c arg not in range(0x110000)"));
            n = c11__u32_to_u8((uint32_t)code, stack);
        } else {
            const int base = f.type == 'b' ? 2 : f.type == 'o' ? 8 : f.type == 'x' || f.type == 'X' ? 16 : 10;
            const char* d;
            int count;
            c11_sbuf big;
            bool big_used = false;
            if(val->type == tp_bigint) {
                c11_sbuf__ctor(&big);
                big_used = true;
                if(!tinypy_int_write(&big, val, base, f.type == 'X')) {
                    c11_sbuf__dtor(&big);
                    failed = true;
                    goto done;
                }
                d = (const char*)big.data.data + sizeof(c11_string);
                count = big.data.length - (int)sizeof(c11_string);
                if(count > 0 && d[0] == '-') {
                    sign = '-';
                    d++;
                    count--;
                }
            } else {
                const py_i64 value = val->type == tp_bool ? (py_i64)py_tobool(val) : py_toint(val);
                uint64_t magnitude = value < 0 ? (uint64_t)0 - (uint64_t)value : (uint64_t)value;
                if(value < 0) sign = '-';
                const char* symbols = f.type == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
                char* end = digits + 72;
                char* at = end;
                do {
                    *--at = symbols[magnitude % (unsigned)base];
                    magnitude /= (unsigned)base;
                } while(magnitude);
                d = at;
                count = (int)(end - at);
            }
            const int group = base == 10 ? 3 : 4;
            if(f.alternate && base != 10) prefix = 2;
            const int zeros = format_group_zeros(&f, count, prefix + (sign || f.sign == '+' || f.sign == ' '), group);
            const size_t need = (size_t)(count + zeros) * 2 + 4;
            char* out = stack;
            if(need > sizeof(stack)) out = heap = py_malloc(need);
            if(prefix) {
                out[0] = '0';
                out[1] = f.type;
            }
            n = prefix + format_grouped(out + prefix, d, count, zeros, group, f.grouping);
            text = out;
            if(big_used) c11_sbuf__dtor(&big);
        }
    } else if(integer || val->type == tp_float) {
        if(f.type && strchr("eEfFgGn%", f.type) == NULL)
            SPEC_FAIL(ValueError("Unknown format code '%c' for object of type '%t'", f.type, val->type));
        py_f64 x;
        if(val->type == tp_float) x = py_tofloat(val);
        else if(val->type == tp_bool) x = py_tobool(val);
        else if(!tinypy_int_to_double(val, &x)) {
            failed = true;
            goto done;
        }
        numeric = true;
        const bool finite = x - x == 0;
        if(f.type == '%') x *= 100;
        const char type = !f.type || f.type == 'n' ? 'g' : f.type == '%' ? 'f' : f.type;
        int count;
        char* wide = NULL; /* owns the digits when they do not fit `digits` */
        const char* d = digits;
        if(!f.type && f.precision < 0 && finite) {
            /* The shortest text that reads back, as str() gives it. */
            count = c11__f64_to_shortest(digits, sizeof(digits), x);
            if(memchr(digits, '.', (size_t)count) == NULL && memchr(digits, 'e', (size_t)count) == NULL) {
                digits[count++] = '.';
                digits[count++] = '0';
            }
        } else if((type == 'f' || type == 'F') && finite && !f.alternate &&
                  (f.precision < 0 ? 6 : f.precision) <= C11_F64_MAX_PRECISION &&
                  C11_F64_FIXED_BUF_SIZE(f.precision < 0 ? 6 : f.precision) <= (int)sizeof(digits)) {
            count = c11__f64_to_fixed(digits, sizeof(digits), x, f.precision < 0 ? 6 : f.precision);
        } else {
            char format[8];
            snprintf(format, sizeof(format), f.alternate ? "%%#.*%c" : "%%.*%c", type);
            const int precision = f.precision < 0 ? 6 : f.precision;
            count = snprintf(digits, sizeof(digits), format, precision, x);
            if(count + 3 >= (int)sizeof(digits)) {
                wide = py_malloc((size_t)count + 4);
                snprintf(wide, (size_t)count + 1, format, precision, x);
                d = wide;
            }
            /* Without a type a float still reads as one: `2.0`, not `2`. */
            if(!f.type && finite && strpbrk(d, ".e") == NULL) {
                char* tail = (wide ? wide : digits) + count;
                tail[0] = '.';
                tail[1] = '0';
                count += 2;
            }
        }
        if(count > 0 && d[0] == '-') {
            sign = '-';
            d++;
            count--;
        }
        int whole = 0;
        while(whole < count && d[whole] >= '0' && d[whole] <= '9') whole++;
        const int zeros = whole == 0 ? 0 : format_group_zeros(&f, whole, count - whole + (f.type == '%') +
                                                              (sign || f.sign == '+' || f.sign == ' '), 3);
        const size_t need = (size_t)(count + zeros) * 2 + 4;
        char* out = stack;
        if(need > sizeof(stack)) out = heap = py_malloc(need);
        n = format_grouped(out, d, whole, zeros, 3, f.grouping);
        memcpy(out + n, d + whole, (size_t)(count - whole));
        n += count - whole;
        if(f.type == '%') out[n++] = '%';
        text = out;
        if(wide != NULL) py_free(wide);
    } else {
        if(f.type && f.type != 's')
            SPEC_FAIL(ValueError("Unknown format code '%c' for object of type '%t'", f.type, val->type));
        if(f.sign) SPEC_FAIL(ValueError("Sign not allowed in string format specifier"));
        if(f.alternate) SPEC_FAIL(ValueError("Alternate form (#) not allowed in string format specifier"));
        if(f.grouping) SPEC_FAIL(ValueError("Cannot specify '%c' with 's'.", f.grouping));
        if(f.align == '=') SPEC_FAIL(ValueError("'=' alignment not allowed in string format specifier"));
        if(!py_str(val)) {
            failed = true;
            goto done;
        }
        /* The characters of the string in py_retval(): copied out below, before it is replaced. */
        c11_sv sv = py_tosv(py_retval());
        if(f.precision >= 0) {
            int bytes = 0;
            for(int chars = f.precision; bytes < sv.size && chars > 0; chars--) {
                bytes++;
                while(bytes < sv.size && ((unsigned char)sv.data[bytes] & 0xC0) == 0x80) bytes++;
            }
            sv.size = bytes;
        }
        text = sv.data;
        n = sv.size;
    }
    if(numeric && !sign) sign = f.sign == '+' ? '+' : f.sign == ' ' ? ' ' : 0;
    if(f.zero && !f.align) {
        f.fill = (c11_sv){"0", 1};
        f.align = numeric ? '=' : '<';
    }
    if(!f.align) f.align = numeric ? '>' : '<';
    {
        const int length = (numeric ? n : c11_sv__u8_length((c11_sv){text, n})) + (sign ? 1 : 0);
        const int pad = f.width > length ? f.width - length : 0;
        const int left = f.align == '>' ? pad : f.align == '^' ? pad / 2 : 0;
        const int inner = f.align == '=' ? pad : 0;
        const int right = pad - left - inner;
        const size_t total = (size_t)pad * (size_t)f.fill.size + (size_t)n + 1;
        char small[320];
        char* out = total <= sizeof(small) ? small : py_malloc(total);
        char* at = out;
        for(int i = 0; i < left; i++, at += f.fill.size) memcpy(at, f.fill.data, (size_t)f.fill.size);
        if(sign) *at++ = sign;
        memcpy(at, text, (size_t)prefix);
        at += prefix;
        for(int i = 0; i < inner; i++, at += f.fill.size) memcpy(at, f.fill.data, (size_t)f.fill.size);
        memcpy(at, text + prefix, (size_t)(n - prefix));
        at += n - prefix;
        for(int i = 0; i < right; i++, at += f.fill.size) memcpy(at, f.fill.data, (size_t)f.fill.size);
        py_newstrv(py_retval(), (c11_sv){out, (int)(at - out)});
        if(out != small) py_free(out);
    }
done:
#undef SPEC_FAIL
    if(heap != NULL) py_free(heap);
    return !failed;
}

/* `format(val, spec)`: a class's own `__format__`, else the specification
 * above (an empty one is str()). The result goes to py_retval(). */
bool tinypy_format_spec(py_Ref val, c11_sv spec) {
    py_TypeInfo* ti = tinypy_typeinfo(val->type);
    if(ti->is_python || ti->class_statement) {
        static py_Name format_name;
        if(format_name == 0) format_name = py_name("__format__");
        py_Ref hook = tinypy_tpfindmagic_cached(ti, format_name);
        if(hook != NULL) {
            py_StackRef args = py_pushtmp();
            *args = *val;
            py_newstrv(py_pushtmp(), spec);
            bool ok = py_call(hook, 2, args);
            py_shrink(2);
            if(ok && !py_isstr(py_retval()))
                return TypeError("__format__ must return a str, not %t", py_retval()->type);
            return ok;
        }
    }
    if(spec.size == 0) return py_str(val);
    return format_with_spec(val, spec);
}

/* An f-string field `{val!r:spec}`: `spec` is the text after the expression,
 * an optional conversion (`!r`, `!s`, `!a`) and an optional `:specification`. */
bool tinypy_format_object(VM* self, py_Ref val, c11_sv spec) {
    (void)self;
    if(spec.size == 0) return py_str(val);
    if(spec.data[0] != '!') {
        if(spec.data[0] == ':') spec = c11_sv__slice(spec, 1);
        return tinypy_format_spec(val, spec);
    }
    if(spec.size < 2 || (spec.data[1] != 'r' && spec.data[1] != 's' && spec.data[1] != 'a'))
        return ValueError("f-string: invalid conversion character: expected 's', 'r', or 'a'");
    if(!(spec.data[1] == 's' ? py_str(val) : py_repr(val))) return false;
    spec = c11_sv__slice(spec, 2);
    if(spec.size == 0) return true;
    if(spec.data[0] == ':') spec = c11_sv__slice(spec, 1);
    py_StackRef converted = py_pushtmp();
    *converted = *py_retval();
    bool ok = tinypy_format_spec(converted, spec);
    py_pop();
    return ok;
}
