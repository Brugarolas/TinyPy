#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/fastpath.h"
#include "tinypy/interpreter/intops.h"
#include "tinypy/common/sstream.h"
#include "tinypy/common/dmath.h"
#include "tinypy/common/floatconv.h"
#include "tinypy/tinypy.h"

/*
 * Numbers: int (int64 inline), bigint (its hidden extension, intops.h), float
 * and bool. Every int method accepts both int kinds as `self` and as the
 * other operand; int64 cases stay inline and promote on overflow.
 */

static bool try_castfloat(py_Ref self, double* out) {
    switch(self->type) {
        case tp_int: *out = (double)self->_i64; return true;
        case tp_bigint: return tinypy_int_to_double(self, out);
        case tp_float: *out = self->_f64; return true;
        default: return false;
    }
}

/* + - * of ints: inline when both fit and the result does, bigint otherwise, float with a float. */
static bool int_arith(enum tinypy_IntOp op, int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_Ref lhs = &argv[0], rhs = &argv[1];
    if(lhs->type == tp_int && rhs->type == tp_int) {
        int64_t r;
        const bool fits = op == TINYPY_IOP_ADD ? tinypy_i64_add(lhs->_i64, rhs->_i64, &r)
                          : op == TINYPY_IOP_SUB ? tinypy_i64_sub(lhs->_i64, rhs->_i64, &r)
                                                  : tinypy_i64_mul(lhs->_i64, rhs->_i64, &r);
        if(fits) {
            py_newint(py_retval(), r);
            return true;
        }
    }
    if(tinypy_isinteger(rhs)) return tinypy_int_binary(op, py_retval(), lhs, rhs);
    if(rhs->type == tp_float) {
        double l;
        if(!tinypy_int_to_double(lhs, &l)) return false;
        const double r = rhs->_f64;
        py_newfloat(py_retval(), op == TINYPY_IOP_ADD ? l + r : op == TINYPY_IOP_SUB ? l - r : l * r);
        return true;
    }
    py_newnotimplemented(py_retval());
    return true;
}

static bool int__add__(int argc, py_Ref argv) { return int_arith(TINYPY_IOP_ADD, argc, argv); }
static bool int__sub__(int argc, py_Ref argv) { return int_arith(TINYPY_IOP_SUB, argc, argv); }
static bool int__mul__(int argc, py_Ref argv) { return int_arith(TINYPY_IOP_MUL, argc, argv); }

enum { CMP_LT, CMP_LE, CMP_EQ, CMP_NE, CMP_GT, CMP_GE };

static bool cmp_result(int which, int c) {
    switch(which) {
        case CMP_LT: return c < 0;
        case CMP_LE: return c <= 0;
        case CMP_EQ: return c == 0;
        case CMP_NE: return c != 0;
        case CMP_GT: return c > 0;
        default: return c >= 0;
    }
}

static bool int_compare(int which, int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_Ref lhs = &argv[0], rhs = &argv[1];
    int c;
    if(tinypy_isinteger(rhs)) {
        c = tinypy_int_compare(lhs, rhs);
    } else if(rhs->type == tp_float) {
        c = tinypy_int_compare_double(lhs, rhs->_f64);
        if(c == 2) { /* NaN: only != holds */
            py_newbool(py_retval(), which == CMP_NE);
            return true;
        }
    } else {
        py_newnotimplemented(py_retval());
        return true;
    }
    py_newbool(py_retval(), cmp_result(which, c));
    return true;
}

static bool int__eq__(int argc, py_Ref argv) { return int_compare(CMP_EQ, argc, argv); }
static bool int__ne__(int argc, py_Ref argv) { return int_compare(CMP_NE, argc, argv); }
static bool int__lt__(int argc, py_Ref argv) { return int_compare(CMP_LT, argc, argv); }
static bool int__le__(int argc, py_Ref argv) { return int_compare(CMP_LE, argc, argv); }
static bool int__gt__(int argc, py_Ref argv) { return int_compare(CMP_GT, argc, argv); }
static bool int__ge__(int argc, py_Ref argv) { return int_compare(CMP_GE, argc, argv); }

#define DEF_FLOAT_BINARY_OP(name, op, rfloat)                                                      \
    static bool float##name(int argc, py_Ref argv) {                                               \
        PY_CHECK_ARGC(2);                                                                          \
        py_f64 lhs = py_tofloat(&argv[0]);                                                         \
        py_f64 rhs;                                                                                \
        if(try_castfloat(&argv[1], &rhs)) {                                                        \
            rfloat(py_retval(), lhs op rhs);                                                       \
        } else if(py_checkexc()) {                                                 \
            return false;                                                                          \
        } else {                                                                                   \
            py_newnotimplemented(py_retval());                                                     \
        }                                                                                          \
        return true;                                                                               \
    }

DEF_FLOAT_BINARY_OP(__add__, +, py_newfloat)
DEF_FLOAT_BINARY_OP(__sub__, -, py_newfloat)
DEF_FLOAT_BINARY_OP(__mul__, *, py_newfloat)

/* float against int, bigint or float: exact against a bigint (no rounding). */
static bool float_compare(int which, int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    const py_f64 lhs = py_tofloat(&argv[0]);
    py_Ref rhs = &argv[1];
    int c;
    if(rhs->type == tp_float) {
        const py_f64 r = rhs->_f64;
        c = lhs < r ? -1 : lhs > r ? 1 : lhs == r ? 0 : 2;
    } else if(tinypy_isinteger(rhs)) {
        c = tinypy_int_compare_double(rhs, lhs);
        if(c != 2) c = -c;
    } else {
        py_newnotimplemented(py_retval());
        return true;
    }
    if(c == 2) {
        py_newbool(py_retval(), which == CMP_NE);
        return true;
    }
    py_newbool(py_retval(), cmp_result(which, c));
    return true;
}

static bool float__eq__(int argc, py_Ref argv) { return float_compare(CMP_EQ, argc, argv); }
static bool float__ne__(int argc, py_Ref argv) { return float_compare(CMP_NE, argc, argv); }
static bool float__lt__(int argc, py_Ref argv) { return float_compare(CMP_LT, argc, argv); }
static bool float__le__(int argc, py_Ref argv) { return float_compare(CMP_LE, argc, argv); }
static bool float__gt__(int argc, py_Ref argv) { return float_compare(CMP_GT, argc, argv); }
static bool float__ge__(int argc, py_Ref argv) { return float_compare(CMP_GE, argc, argv); }

bool tinypy_int__neg__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(argv[0].type == tp_int && argv[0]._i64 != INT64_MIN) { /* the common case, no call */
        py_newint(py_retval(), -argv[0]._i64);
        return true;
    }
    return tinypy_int_neg(py_retval(), &argv[0]);
}

/* +x of an int (a bigint too) or a float: the number itself. */
bool tinypy_int__pos__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_assign(py_retval(), &argv[0]);
    return true;
}

bool tinypy_float__pos__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newfloat(py_retval(), py_tofloat(&argv[0]));
    return true;
}

bool tinypy_float__neg__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_f64 val = py_tofloat(&argv[0]);
    py_newfloat(py_retval(), -val);
    return true;
}

static bool int__truediv__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_f64 lhs, rhs;
    if(!tinypy_int_to_double(&argv[0], &lhs)) return false;
    if(try_castfloat(&argv[1], &rhs)) {
        if(rhs == 0.0) return ZeroDivisionError("division by zero");
        py_newfloat(py_retval(), lhs / rhs);
    } else if(py_checkexc()) {
        return false;
    } else {
        py_newnotimplemented(py_retval());
    }
    return true;
}

static bool float__truediv__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_f64 lhs = py_tofloat(&argv[0]);
    py_f64 rhs;
    if(try_castfloat(&argv[1], &rhs)) {
        if(rhs == 0.0) return ZeroDivisionError("float division by zero");
        py_newfloat(py_retval(), lhs / rhs);
    } else if(py_checkexc()) {
        return false;
    } else {
        py_newnotimplemented(py_retval());
    }
    return true;
}

static bool number__pow__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(tinypy_isinteger(&argv[0]) && tinypy_isinteger(&argv[1])) {
        if(tinypy_int_is_negative(&argv[1])) {
            if(argv[0].type == tp_int && argv[0]._i64 == 0)
                return ZeroDivisionError("0.0 cannot be raised to a negative power");
            py_f64 lhs, rhs;
            if(!tinypy_int_to_double(&argv[0], &lhs) || !tinypy_int_to_double(&argv[1], &rhs)) return false;
            py_newfloat(py_retval(), dmath_pow(lhs, rhs));
            return true;
        }
        if(argv[0].type == tp_int && argv[1].type == tp_int) {
            /* Square and multiply in int64 while it fits. */
            int64_t base = argv[0]._i64, e = argv[1]._i64, ret = 1;
            bool fits = true;
            while(fits) {
                if(e & 1) fits = tinypy_i64_mul(ret, base, &ret);
                e >>= 1;
                if(!e || !fits) break;
                fits = tinypy_i64_mul(base, base, &base);
            }
            if(fits) {
                py_newint(py_retval(), ret);
                return true;
            }
        }
        return tinypy_int_pow(py_retval(), &argv[0], &argv[1]);
    } else {
        py_f64 lhs, rhs;
        if(!py_castfloat(&argv[0], &lhs)) return false;
        if(try_castfloat(&argv[1], &rhs)) {
            py_newfloat(py_retval(), dmath_pow(lhs, rhs));
        } else if(py_checkexc()) {
            return false;
        } else {
            py_newnotimplemented(py_retval());
        }
    }
    return true;
}

py_i64 cpy312__int_floordiv(py_i64 a, py_i64 b) {
    assert(b != 0);
    return tinypy_int_floordiv(a, b);
}

py_i64 cpy312__int_mod(py_i64 a, py_i64 b) {
    assert(b != 0);
    return tinypy_int_mod(a, b);
}

// https://github.com/python/cpython/blob/3.11/Objects/floatobject.c#L677
void cpy312__float_divmod(double vx, double wx, double *floordiv, double *mod)
{
    double div;
    *mod = dmath_fmod(vx, wx);
    /* fmod is typically exact, so vx-mod is *mathematically* an
       exact multiple of wx.  But this is fp arithmetic, and fp
       vx - mod is an approximation; the result is that div may
       not be an exact integral value after the division, although
       it will always be very close to one.
    */
    div = (vx - *mod) / wx;
    if (*mod) {
        /* ensure the remainder has the same sign as the denominator */
        if ((wx < 0) != (*mod < 0)) {
            *mod += wx;
            div -= 1.0;
        }
    }
    else {
        /* the remainder is zero, and in the presence of signed zeroes
           fmod returns different results across platforms; ensure
           it has the same sign as the denominator. */
        *mod = dmath_copysign(0.0, wx);
    }
    /* snap quotient to nearest integral value */
    if (div) {
        *floordiv = dmath_floor(div);
        if (div - *floordiv > 0.5) {
            *floordiv += 1.0;
        }
    }
    else {
        /* div is zero - get the same sign as the true quotient */
        *floordiv = dmath_copysign(0.0, vx / wx); /* zero w/ sign of vx/wx */
    }
}

static bool int_divmod_op(enum tinypy_IntOp op, const char* zero_message, int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_Ref lhs = &argv[0], rhs = &argv[1];
    if(!tinypy_isinteger(rhs)) {
        py_newnotimplemented(py_retval());
        return true;
    }
    if(rhs->type == tp_int) {
        if(rhs->_i64 == 0) return ZeroDivisionError("%s", zero_message);
        if(lhs->type == tp_int) {
            int64_t r;
            const bool fits = op == TINYPY_IOP_FLOORDIV ? tinypy_i64_floordiv(lhs->_i64, rhs->_i64, &r)
                                                        : tinypy_i64_mod(lhs->_i64, rhs->_i64, &r);
            if(fits) {
                py_newint(py_retval(), r);
                return true;
            }
        }
    }
    return tinypy_int_binary(op, py_retval(), lhs, rhs);
}

static bool int__floordiv__(int argc, py_Ref argv) {
    return int_divmod_op(TINYPY_IOP_FLOORDIV, "integer division by zero", argc, argv);
}

static bool int__mod__(int argc, py_Ref argv) {
    return int_divmod_op(TINYPY_IOP_MOD, "integer modulo by zero", argc, argv);
}

static bool float__floordiv__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_f64 lhs = py_tofloat(&argv[0]);
    py_f64 rhs;
    if(try_castfloat(&argv[1], &rhs)) {
        if(rhs == 0.0) return ZeroDivisionError("float modulo by zero");
        double q, r;
        cpy312__float_divmod(lhs, rhs, &q, &r);
        py_newfloat(py_retval(), q);
        return true;
    }
    if(py_checkexc()) return false;
    py_newnotimplemented(py_retval());
    return true;
}

static bool float__rfloordiv__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_f64 rhs = py_tofloat(&argv[0]);
    py_f64 lhs;
    if(try_castfloat(&argv[1], &lhs)) {
        if(rhs == 0.0) return ZeroDivisionError("float modulo by zero");
        double q, r;
        cpy312__float_divmod(lhs, rhs, &q, &r);
        py_newfloat(py_retval(), q);
        return true;
    }
    if(py_checkexc()) return false;
    py_newnotimplemented(py_retval());
    return true;
}

static bool float__mod__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_f64 lhs = py_tofloat(&argv[0]);
    py_f64 rhs;
    if(try_castfloat(&argv[1], &rhs)) {
        if(rhs == 0.0) return ZeroDivisionError("float modulo by zero");
        double q, r;
        cpy312__float_divmod(lhs, rhs, &q, &r);
        py_newfloat(py_retval(), r);
        return true;
    }
    if(py_checkexc()) return false;
    py_newnotimplemented(py_retval());
    return true;
}

static bool float__rmod__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_f64 rhs = py_tofloat(&argv[0]);
    py_f64 lhs;
    if(try_castfloat(&argv[1], &lhs)) {
        if(rhs == 0.0) return ZeroDivisionError("float modulo by zero");
        double q, r;
        cpy312__float_divmod(lhs, rhs, &q, &r);
        py_newfloat(py_retval(), r);
        return true;
    }
    if(py_checkexc()) return false;
    py_newnotimplemented(py_retval());
    return true;
}

/* float ** float still runs the builtin method (the JIT calls dmath_pow directly). */
bool tinypy_number_pow_native(void) {
    py_ItemRef method = tinypy_tpfindmagic(tinypy_typeinfo(tp_float), __pow__);
    return method != NULL && method->type == tp_nativefunc && method->_cfunc == number__pow__;
}

bool tinypy_number_divmod_native(bool modulo) {
    py_ItemRef integer = tinypy_tpfindmagic(tinypy_typeinfo(tp_int), modulo ? __mod__ : __floordiv__);
    py_ItemRef direct = tinypy_tpfindmagic(tinypy_typeinfo(tp_float), modulo ? __mod__ : __floordiv__);
    py_ItemRef reflected = tinypy_tpfindmagic(tinypy_typeinfo(tp_float), modulo ? __rmod__ : __rfloordiv__);
    return integer != NULL && integer->type == tp_nativefunc &&
           integer->_cfunc == (modulo ? int__mod__ : int__floordiv__) &&
           direct != NULL && direct->type == tp_nativefunc &&
           direct->_cfunc == (modulo ? float__mod__ : float__floordiv__) &&
           reflected != NULL && reflected->type == tp_nativefunc &&
           reflected->_cfunc == (modulo ? float__rmod__ : float__rfloordiv__);
}

static bool float__divmod__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_f64 lhs = py_tofloat(&argv[0]);
    py_f64 rhs;
    if(try_castfloat(&argv[1], &rhs)) {
        if(rhs == 0.0) return ZeroDivisionError("float modulo by zero");
        double q, r;
        cpy312__float_divmod(lhs, rhs, &q, &r);
        py_Ref p = py_newtuple(py_retval(), 2);
        py_newfloat(&p[0], q);
        py_newfloat(&p[1], r);
        return true;
    }
    if(py_checkexc()) return false;
    return TypeError("divmod() expects int or float as divisor");
}

static bool int__divmod__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!tinypy_isinteger(&argv[1])) return TypeError("expected 'int', got '%t'", argv[1].type);
    if(argv[0].type == tp_int && argv[1].type == tp_int) {
        const py_i64 lhs = argv[0]._i64, rhs = argv[1]._i64;
        if(rhs == 0) return ZeroDivisionError("integer division or modulo by zero");
        if(!(rhs == -1 && lhs == INT64_MIN)) {
            py_Ref p = py_newtuple(py_retval(), 2);
            py_newint(&p[0], cpy312__int_floordiv(lhs, rhs));
            py_newint(&p[1], cpy312__int_mod(lhs, rhs));
            return true;
        }
    }
    return tinypy_int_divmod(py_retval(), &argv[0], &argv[1]);
}

static bool int__invert__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return tinypy_int_invert(py_retval(), &argv[0]);
}

static bool int_bit_length(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newint(py_retval(), tinypy_int_bit_length(py_arg(0)));
    return true;
}

/* The number itself: `real`, `numerator`, `conjugate()`. */
static bool number_self(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_assign(py_retval(), py_arg(0));
    return true;
}

static bool int_imag(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newint(py_retval(), 0);
    return true;
}

static bool int_denominator(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newint(py_retval(), 1);
    return true;
}

static bool float_imag(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newfloat(py_retval(), 0.0);
    return true;
}

static bool float_is_integer(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_f64 value = py_tofloat(py_arg(0));
    py_newbool(py_retval(), value - value == 0 && value == (py_f64)(py_i64)value ? true :
                            value - value == 0 && (value >= 9.3e18 || value <= -9.3e18));
    return true;
}

/* int.to_bytes(length=1, byteorder='big', signed=False), through the hexadecimal text. */
static bool int_to_bytes(int argc, py_Ref argv) {
    PY_CHECK_ARG_TYPE(1, tp_int);
    PY_CHECK_ARG_TYPE(2, tp_str);
    PY_CHECK_ARG_TYPE(3, tp_bool);
    const py_i64 length = py_toint(py_arg(1));
    const bool little = c11__streq(py_tostr(py_arg(2)), "little");
    if(!little && !c11__streq(py_tostr(py_arg(2)), "big")) return ValueError("byteorder must be either 'little' or 'big'");
    if(length < 0 || length > 1 << 24) return ValueError("length argument must be non-negative");
    const bool negative = tinypy_int_is_negative(py_arg(0));
    if(negative && !py_tobool(py_arg(3))) return OverflowError("can't convert negative int to unsigned");
    py_StackRef value = py_pushtmp();
    *value = *py_arg(0);
    if(negative) {
        /* two's complement: value + 256 ** length */
        py_StackRef modulus = py_pushtmp();
        py_newint(modulus, 1);
        py_StackRef shift = py_pushtmp();
        py_newint(shift, 8 * length);
        bool ok = py_binaryop(modulus, shift, __lshift__, __rlshift__);
        if(ok) {
            *modulus = *py_retval();
            ok = py_binaryadd(value, modulus);
        }
        py_shrink(2);
        if(!ok) return false;
        *value = *py_retval();
        if(tinypy_int_is_negative(value)) {
            py_pop();
            return OverflowError("int too big to convert");
        }
    }
    c11_sbuf digits;
    c11_sbuf__ctor(&digits);
    if(!tinypy_int_write(&digits, value, 16, false)) {
        c11_sbuf__dtor(&digits);
        return false;
    }
    const char* d = (const char*)digits.data.data + sizeof(c11_string);
    const int n = digits.data.length - (int)sizeof(c11_string);
    /* A signed positive value needs a clear top bit; a negative one must have fit. */
    const bool top = n == 2 * length && d[0] >= '8';
    if((n + 1) / 2 > length || (py_tobool(py_arg(3)) && negative != top && n == 2 * length)) {
        c11_sbuf__dtor(&digits);
        py_pop();
        return OverflowError("int too big to convert");
    }
    unsigned char* out = py_newbytes(py_retval(), (int)length);
    memset(out, 0, (size_t)length);
    for(int i = 0; i < n; i++) {
        const char c = d[n - 1 - i];
        const int nibble = c <= '9' ? c - '0' : c - 'a' + 10;
        const py_i64 at = little ? i / 2 : length - 1 - i / 2;
        out[at] |= (unsigned char)(nibble << (4 * (i & 1)));
    }
    c11_sbuf__dtor(&digits);
    py_pop();
    return true;
}

/* int.from_bytes(bytes, byteorder='big', signed=False) */
static bool int_from_bytes(int argc, py_Ref argv) {
    PY_CHECK_ARG_TYPE(0, tp_bytes);
    PY_CHECK_ARG_TYPE(1, tp_str);
    PY_CHECK_ARG_TYPE(2, tp_bool);
    const bool little = c11__streq(py_tostr(py_arg(1)), "little");
    if(!little && !c11__streq(py_tostr(py_arg(1)), "big")) return ValueError("byteorder must be either 'little' or 'big'");
    int size;
    const unsigned char* data = py_tobytes(py_arg(0), &size);
    if(size == 0) {
        py_newint(py_retval(), 0);
        return true;
    }
    char* text = py_malloc((size_t)size * 2 + 1);
    for(int i = 0; i < size; i++) {
        const unsigned char byte = data[little ? size - 1 - i : i];
        text[2 * i] = TINYPY_HEX_TABLE[byte >> 4];
        text[2 * i + 1] = TINYPY_HEX_TABLE[byte & 15];
    }
    const bool negative = py_tobool(py_arg(2)) && text[0] >= '8';
    py_StackRef value = py_pushtmp();
    bool ok = tinypy_int_from_text(value, (c11_sv){text, size * 2}, 16);
    py_free(text);
    if(ok && negative) {
        py_StackRef modulus = py_pushtmp();
        py_newint(modulus, 1);
        py_StackRef shift = py_pushtmp();
        py_newint(shift, 8 * (py_i64)size);
        ok = py_binaryop(modulus, shift, __lshift__, __rlshift__);
        if(ok) {
            *modulus = *py_retval();
            ok = py_binarysub(value, modulus);
        }
        if(ok) *value = *py_retval();
        py_shrink(2);
    }
    if(ok) py_assign(py_retval(), value);
    py_pop();
    return ok;
}

static bool int_bitwise(enum tinypy_IntOp op, int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_Ref lhs = &argv[0], rhs = &argv[1];
    if(!tinypy_isinteger(rhs)) {
        py_newnotimplemented(py_retval());
        return true;
    }
    if(lhs->type == tp_int && rhs->type == tp_int) {
        const int64_t a = lhs->_i64, b = rhs->_i64;
        int64_t r;
        bool fits = true;
        switch(op) {
            case TINYPY_IOP_AND: r = a & b; break;
            case TINYPY_IOP_OR: r = a | b; break;
            case TINYPY_IOP_XOR: r = a ^ b; break;
            case TINYPY_IOP_LSHIFT: fits = tinypy_i64_shl(a, b, &r); break;
            default: fits = tinypy_i64_shr(a, b, &r); break;
        }
        if(fits) {
            py_newint(py_retval(), r);
            return true;
        }
    }
    return tinypy_int_binary(op, py_retval(), lhs, rhs);
}

static bool int__and__(int argc, py_Ref argv) { return int_bitwise(TINYPY_IOP_AND, argc, argv); }
static bool int__or__(int argc, py_Ref argv) { return int_bitwise(TINYPY_IOP_OR, argc, argv); }
static bool int__xor__(int argc, py_Ref argv) { return int_bitwise(TINYPY_IOP_XOR, argc, argv); }
static bool int__lshift__(int argc, py_Ref argv) { return int_bitwise(TINYPY_IOP_LSHIFT, argc, argv); }
static bool int__rshift__(int argc, py_Ref argv) { return int_bitwise(TINYPY_IOP_RSHIFT, argc, argv); }

static bool int__repr__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(argv[0].type == tp_int) {
        char buf[32];
        int size = c11__format_i64(buf, argv[0]._i64);
        py_newstrv(py_retval(), (c11_sv){buf, size});
        return true;
    }
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    if(!tinypy_int_write(&buf, &argv[0], 10, false)) {
        c11_sbuf__dtor(&buf);
        return false;
    }
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

static bool float__repr__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_f64 val = py_tofloat(&argv[0]);
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    c11_sbuf__write_f64(&buf, val, -1);
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

static bool int__hash__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newint(py_retval(), tinypy_int_hash(argv));
    return true;
}

static bool float__hash__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_f64 val = py_tofloat(&argv[0]);
    /* Equal numbers hash alike: an integral float hashes as the int it equals
     * (int.__hash__ is the identity in int64, the bigint rule beyond). */
    if(val == dmath_floor(val) && val - val == 0.0) {
        if(val >= -9223372036854775808.0 && val < 9223372036854775808.0) {
            py_newint(py_retval(), (py_i64)val);
        } else {
            py_newint(py_retval(), tinypy_int_hash_of_double(val));
        }
        return true;
    }
    py_i64 h_user;
    memcpy(&h_user, &val, sizeof(py_f64));
    py_newint(py_retval(), h_user);
    return true;
}

bool tinypy_int__abs__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(argv[0].type == tp_int && argv[0]._i64 != INT64_MIN) {
        py_newint(py_retval(), argv[0]._i64 < 0 ? -argv[0]._i64 : argv[0]._i64);
        return true;
    }
    return tinypy_int_abs(py_retval(), &argv[0]);
}

bool tinypy_float__abs__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_f64 val = py_tofloat(&argv[0]);
    py_newfloat(py_retval(), dmath_fabs(val));
    return true;
}

static bool int__new__(int argc, py_Ref argv) {
    if(argc == 1 + 0) {
        // int() == 0
        py_newint(py_retval(), 0);
        return true;
    }
    // 1 arg
    if(argc == 1 + 1) {
        switch(argv[1].type) {
            case tp_float: return tinypy_int_from_double(py_retval(), py_tofloat(&argv[1]));
            case tp_int:
            case tp_bigint: {
                *py_retval() = argv[1];
                return true;
            }
            case tp_bool: {
                // int(True) == 1
                py_newint(py_retval(), (py_i64)py_tobool(&argv[1]));
                return true;
            }
            case tp_str: break;  // leave to the next block
            default: return TypeError("int() argument must be a string, number or boolean");
        }
    }
    // 2+ args -> error
    if(argc > 1 + 2) return TypeError("int() takes at most 2 arguments");
    // 1 or 2 args with str
    int base = 10;
    if(argc == 1 + 2) {
        PY_CHECK_ARG_TYPE(2, tp_int);
        const py_i64 b = py_toint(py_arg(2));
        if(b != 0 && (b < 2 || b > 36)) return ValueError("int() base must be >= 2 and <= 36, or 0");
        base = (int)b;
    }

    PY_CHECK_ARG_TYPE(1, tp_str);
    return tinypy_int_from_text(py_retval(), py_tosv(py_arg(1)), base);
}

static bool float__new__(int argc, py_Ref argv) {
    if(argc == 1 + 0) {
        // float() == 0.0
        py_newfloat(py_retval(), 0.0);
        return true;
    }
    if(argc > 1 + 1) return TypeError("float() takes at most 1 argument");
    // 1 arg
    switch(argv[1].type) {
        case tp_int: {
            // float(1) == 1.0
            py_newfloat(py_retval(), py_toint(&argv[1]));
            return true;
        }
        case tp_bigint: {
            py_f64 v;
            if(!tinypy_int_to_double(&argv[1], &v)) return false;
            py_newfloat(py_retval(), v);
            return true;
        }
        case tp_float: {
            // float(1.1) == 1.1
            *py_retval() = argv[1];
            return true;
        }
        case tp_bool: {
            // float(True) == 1.0
            py_newfloat(py_retval(), py_tobool(&argv[1]));
            return true;
        }
        case tp_str: {
            // str to float
            c11_sv sv = py_tosv(py_arg(1));
            // like CPython, surrounding whitespace is ignored
            c11_sv text = c11_sv__strip(sv, (c11_sv){" \t\n\r\f\v", 6}, true, true);
            if(text.size == 0) return ValueError("invalid literal for float(): %q", sv);
            sv = text;

            if(c11__sveq2(sv, "inf")) {
                py_newfloat(py_retval(), DMATH_INFINITY);
                return true;
            }
            if(c11__sveq2(sv, "-inf")) {
                py_newfloat(py_retval(), -DMATH_INFINITY);
                return true;
            }

            char* p_end;
            py_f64 float_out = strtod1(sv.data, &p_end);
            if(p_end != sv.data + sv.size) return ValueError("invalid literal for float(): %q", sv);
            py_newfloat(py_retval(), float_out);
            return true;
        }
        default: return TypeError("float() argument must be a string or a real number");
    }
}

// tp_bool
static bool bool__new__(int argc, py_Ref argv) {
    assert(argc > 0);
    if(argc == 1) {
        py_newbool(py_retval(), false);
        return true;
    }
    if(argc == 2) {
        int res = py_bool(py_arg(1));
        if(res == -1) return false;
        py_newbool(py_retval(), res);
        return true;
    }
    return TypeError("bool() takes at most 1 argument");
}

static bool bool__hash__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    bool res = py_tobool(argv);
    py_newint(py_retval(), res);
    return true;
}

static bool bool__repr__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    bool res = py_tobool(argv);
    py_newstr(py_retval(), res ? "True" : "False");
    return true;
}

/* bool with a bigint: as the int 0 or 1 (int handles the promotion). */
static bool bool_bigint_op(enum tinypy_IntOp op, py_Ref self, py_Ref other, bool reflected) {
    py_TValue as_int;
    py_newint(&as_int, py_tobool(self));
    return reflected ? tinypy_int_binary(op, py_retval(), other, &as_int)
                     : tinypy_int_binary(op, py_retval(), &as_int, other);
}

static bool bool_try_cast_i64(py_Ref arg, py_i64* out) {
    if (arg->type == tp_int) {
        *out = py_toint(arg);
        return true;
    } else if (arg->type == tp_bool) {
        *out = py_tobool(arg);
        return true;
    } else {
        return false;
    }
}

static bool bool__eq__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_i64 lhs = (py_i64)py_tobool(&argv[0]);
    py_i64 rhs;
    if(bool_try_cast_i64(py_arg(1), &rhs)) {
        py_newbool(py_retval(), lhs == rhs);
    } else {
        py_newnotimplemented(py_retval());
    }
    return true;
}

static bool bool__ne__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_i64 lhs = (py_i64)py_tobool(&argv[0]);
    py_i64 rhs;
    if(bool_try_cast_i64(py_arg(1), &rhs)) {
        py_newbool(py_retval(), lhs != rhs);
    } else {
        py_newnotimplemented(py_retval());
    }
    return true;
}

#define DEF_BOOL_BITWISE(name, op)                                                                 \
    static bool bool##name(int argc, py_Ref argv) {                                                \
        PY_CHECK_ARGC(2);                                                                          \
        bool lhs = py_tobool(&argv[0]);                                                            \
        if(argv[1].type == tp_bool) {                                                              \
            bool rhs = py_tobool(&argv[1]);                                                        \
            py_newbool(py_retval(), lhs op rhs);                                                   \
        } else {                                                                                   \
            py_newnotimplemented(py_retval());                                                     \
        }                                                                                          \
        return true;                                                                               \
    }

DEF_BOOL_BITWISE(__and__, &&)
DEF_BOOL_BITWISE(__or__, ||)
DEF_BOOL_BITWISE(__xor__, !=)

static bool bool__add__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(argv[1].type == tp_bigint) return bool_bigint_op(TINYPY_IOP_ADD, &argv[0], &argv[1], false);
    py_i64 lhs = py_tobool(py_arg(0));
    py_i64 rhs;
    if (bool_try_cast_i64(py_arg(1), &rhs)) {
        py_newint(py_retval(), lhs + rhs);
    } else {
        py_newnotimplemented(py_retval());
    }
    return true;
}

static bool bool__sub__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(argv[1].type == tp_bigint) return bool_bigint_op(TINYPY_IOP_SUB, &argv[0], &argv[1], false);
    py_i64 lhs = py_tobool(py_arg(0));
    py_i64 rhs;
    if (bool_try_cast_i64(py_arg(1), &rhs)) {
        py_newint(py_retval(), lhs - rhs);
    } else {
        py_newnotimplemented(py_retval());
    }
    return true;
}

static bool bool__rsub__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(argv[1].type == tp_bigint) return bool_bigint_op(TINYPY_IOP_SUB, &argv[0], &argv[1], true);
    py_i64 lhs = py_tobool(py_arg(0));
    py_i64 rhs;
    if (bool_try_cast_i64(py_arg(1), &rhs)) {
        py_newint(py_retval(), rhs - lhs);
    } else {
        py_newnotimplemented(py_retval());
    }
    return true;
}

static bool bool__mul__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(argv[1].type == tp_bigint) return bool_bigint_op(TINYPY_IOP_MUL, &argv[0], &argv[1], false);
    py_i64 lhs = py_tobool(py_arg(0));
    py_i64 rhs;
    if (bool_try_cast_i64(py_arg(1), &rhs)) {
        py_newint(py_retval(), lhs * rhs);
    } else {
        py_newnotimplemented(py_retval());
    }
    return true;
}

void tinypy_number__register() {
    /****** tp_int & tp_float ******/
    py_bindmagic(tp_int, __add__, int__add__);
    py_bindmagic(tp_float, __add__, float__add__);
    py_bindmagic(tp_int, __sub__, int__sub__);
    py_bindmagic(tp_float, __sub__, float__sub__);
    py_bindmagic(tp_int, __mul__, int__mul__);
    py_bindmagic(tp_float, __mul__, float__mul__);

    py_bindmagic(tp_int, __eq__, int__eq__);
    py_bindmagic(tp_float, __eq__, float__eq__);
    py_bindmagic(tp_int, __ne__, int__ne__);
    py_bindmagic(tp_float, __ne__, float__ne__);
    py_bindmagic(tp_int, __lt__, int__lt__);
    py_bindmagic(tp_float, __lt__, float__lt__);
    py_bindmagic(tp_int, __le__, int__le__);
    py_bindmagic(tp_float, __le__, float__le__);
    py_bindmagic(tp_int, __gt__, int__gt__);
    py_bindmagic(tp_float, __gt__, float__gt__);
    py_bindmagic(tp_int, __ge__, int__ge__);
    py_bindmagic(tp_float, __ge__, float__ge__);

    // __neg__
    py_bindmagic(tp_int, __neg__, tinypy_int__neg__);
    py_bindmagic(tp_float, __neg__, tinypy_float__neg__);
    py_bindmagic(tp_int, __pos__, tinypy_int__pos__);
    py_bindmagic(tp_float, __pos__, tinypy_float__pos__);

    // __repr__
    py_bindmagic(tp_int, __repr__, int__repr__);
    py_bindmagic(tp_float, __repr__, float__repr__);

    // __hash__
    py_bindmagic(tp_int, __hash__, int__hash__);
    py_bindmagic(tp_float, __hash__, float__hash__);

    // __abs__
    py_bindmagic(tp_int, __abs__, tinypy_int__abs__);
    py_bindmagic(tp_float, __abs__, tinypy_float__abs__);

    // __new__
    py_bindmagic(tp_int, __new__, int__new__);
    py_bindmagic(tp_float, __new__, float__new__);

    // __truediv__
    py_bindmagic(tp_int, __truediv__, int__truediv__);
    py_bindmagic(tp_float, __truediv__, float__truediv__);

    // __pow__
    py_bindmagic(tp_int, __pow__, number__pow__);
    py_bindmagic(tp_float, __pow__, number__pow__);

    // __floordiv__ & __mod__ & __divmod__
    py_bindmagic(tp_int, __floordiv__, int__floordiv__);
    py_bindmagic(tp_int, __mod__, int__mod__);
    py_bindmagic(tp_int, __divmod__, int__divmod__);

    // fmod
    py_bindmagic(tp_float, __floordiv__, float__floordiv__);
    py_bindmagic(tp_float, __rfloordiv__, float__rfloordiv__);
    py_bindmagic(tp_float, __mod__, float__mod__);
    py_bindmagic(tp_float, __rmod__, float__rmod__);
    py_bindmagic(tp_float, __divmod__, float__divmod__);

    // int.__invert__ & int.<BITWISE OP>
    py_bindmagic(tp_int, __invert__, int__invert__);

    py_bindmagic(tp_int, __and__, int__and__);
    py_bindmagic(tp_int, __or__, int__or__);
    py_bindmagic(tp_int, __xor__, int__xor__);
    py_bindmagic(tp_int, __lshift__, int__lshift__);
    py_bindmagic(tp_int, __rshift__, int__rshift__);

    // int.bit_length
    py_bindmethod(tp_int, "bit_length", int_bit_length);
    py_bind(py_tpobject(tp_int), "to_bytes(self, length=1, byteorder='big', signed=False)", int_to_bytes);
    py_bind(py_tpobject(tp_int), "from_bytes(bytes, byteorder='big', signed=False)", int_from_bytes);

    // the numeric tower's attributes
    py_bindproperty(tp_int, "real", number_self, NULL);
    py_bindproperty(tp_int, "imag", int_imag, NULL);
    py_bindproperty(tp_int, "numerator", number_self, NULL);
    py_bindproperty(tp_int, "denominator", int_denominator, NULL);
    py_bindmethod(tp_int, "conjugate", number_self);
    py_bindproperty(tp_float, "real", number_self, NULL);
    py_bindproperty(tp_float, "imag", float_imag, NULL);
    py_bindmethod(tp_float, "conjugate", number_self);
    py_bindmethod(tp_float, "is_integer", float_is_integer);

    /* tp_bool */
    py_bindmagic(tp_bool, __new__, bool__new__);
    py_bindmagic(tp_bool, __hash__, bool__hash__);
    py_bindmagic(tp_bool, __repr__, bool__repr__);
    py_bindmagic(tp_bool, __eq__, bool__eq__);
    py_bindmagic(tp_bool, __ne__, bool__ne__);
    py_bindmagic(tp_bool, __and__, bool__and__);
    py_bindmagic(tp_bool, __or__, bool__or__);
    py_bindmagic(tp_bool, __xor__, bool__xor__);
    py_bindmagic(tp_bool, __add__, bool__add__);
    py_bindmagic(tp_bool, __sub__, bool__sub__);
    py_bindmagic(tp_bool, __mul__, bool__mul__);
    py_bindmagic(tp_bool, __radd__, bool__add__);
    py_bindmagic(tp_bool, __rsub__, bool__rsub__);
    py_bindmagic(tp_bool, __rmul__, bool__mul__);
}

#undef DEF_FLOAT_BINARY_OP
#undef DEF_BOOL_BITWISE
