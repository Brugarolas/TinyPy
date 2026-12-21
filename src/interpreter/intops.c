#include "tinypy/interpreter/intops.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "tinypy/common/dmath.h"
#include "tinypy/interpreter/vm.h"

/* Beyond this many limbs a result is treated as an error rather than a
 * memory exhaustion (about 2^31 bits). */
#define INT_MAX_LIMBS (64 * 1024 * 1024)

/* ---- operands ------------------------------------------------------------ */

/* A sign-magnitude view of an int or bigint; `small` backs the int case. */
typedef struct IntMag {
    const bi_limb* d;
    int n;
    bool neg;
    bi_limb small[2];
} IntMag;

static void mag_of(py_Ref v, IntMag* m) {
    if(v->type == tp_int) {
        const int64_t x = v->_i64;
        m->neg = x < 0;
        const uint64_t u = m->neg ? (uint64_t)0 - (uint64_t)x : (uint64_t)x;
        m->n = bi_from_u64(m->small, u);
        m->d = m->small;
    } else {
        const BigInt* b = tinypy_tobigint(v);
        m->d = b->limbs;
        m->n = b->n;
        m->neg = b->neg != 0;
    }
}

/* Scratch limbs: on the stack when small. */
typedef struct Tmp {
    bi_limb* p;
    bool heap;
    bi_limb stack[96];
} Tmp;

static bi_limb* tmp_get(Tmp* t, int n) {
    if(n <= (int)(sizeof(t->stack) / sizeof(t->stack[0]))) {
        t->heap = false;
        t->p = t->stack;
    } else {
        t->p = (bi_limb*)malloc((size_t)n * sizeof(bi_limb));
        t->heap = t->p != NULL;
    }
    return t->p;
}

static void tmp_free(Tmp* t) {
    if(t->heap) free(t->p);
}

/* ---- results ------------------------------------------------------------- */

/* Canonical form: an int when the value fits, a bigint object otherwise. */
static void int_result(py_OutRef out, const bi_limb* d, int n, bool neg) {
    uint64_t u;
    if(n <= 2 && bi_to_u64(d, n, &u)) {
        if(!neg && u <= (uint64_t)INT64_MAX) {
            py_newint(out, (int64_t)u);
            return;
        }
        if(neg && u <= (uint64_t)INT64_MAX + 1u) {
            py_newint(out, (int64_t)((uint64_t)0 - u));
            return;
        }
    }
    BigInt* b = py_newobject(out, tp_bigint, 0, (int)(sizeof(BigInt) + (size_t)n * sizeof(bi_limb)));
    b->n = n;
    b->neg = neg;
    memcpy(b->limbs, d, (size_t)n * sizeof(bi_limb));
}

static bool int_memory_error(void) { return MemoryError("int result too large"); }

/* ---- signed helpers ------------------------------------------------------ */

/* out = a + b with signs; out has max(na, nb) + 1 limbs. */
static int mag_add_signed(bi_limb* out, bool* out_neg, const IntMag* a, const IntMag* b) {
    if(a->neg == b->neg) {
        *out_neg = a->neg;
        return bi_add(out, a->d, a->n, b->d, b->n);
    }
    const int c = bi_cmp(a->d, a->n, b->d, b->n);
    if(c == 0) {
        *out_neg = false;
        return 0;
    }
    if(c > 0) {
        *out_neg = a->neg;
        return bi_sub(out, a->d, a->n, b->d, b->n);
    }
    *out_neg = b->neg;
    return bi_sub(out, b->d, b->n, a->d, a->n);
}

/*
 * Floor division: q = floor(a / b), r = a - q * b (the remainder takes the
 * divisor's sign). Magnitude division first, then the sign fix-up.
 * q: max(na - nb + 1, 1) + 1 limbs, r: nb + 1 limbs.
 */
static bool mag_floordivmod(bi_limb* q, int* nq, bool* qneg, bi_limb* r, int* nr, bool* rneg,
                            const IntMag* a, const IntMag* b) {
    if(!bi_divmod(q, nq, r, nr, a->d, a->n, b->d, b->n)) return false;
    *qneg = a->neg != b->neg;
    *rneg = a->neg;
    if(*qneg && *nr != 0) {
        /* truncated toward zero with a remainder: one more step down */
        bi_limb one = 1;
        *nq = bi_add(q, q, *nq, &one, 1);
        /* r = b - r (magnitudes), sign of b */
        *nr = bi_sub(r, b->d, b->n, r, *nr);
        *rneg = b->neg;
    }
    if(*nq == 0) *qneg = false;
    if(*nr == 0) *rneg = false;
    return true;
}

/* ---- public: binary operations ------------------------------------------- */

static bool int_shift(enum tinypy_IntOp op, py_OutRef out, py_Ref a, py_Ref b) {
    if(tinypy_int_is_negative(b)) return ValueError("negative shift count");
    IntMag x;
    mag_of(a, &x);
    if(x.n == 0) {
        py_newint(out, 0);
        return true;
    }
    if(b->type != tp_int) {
        /* A count that does not fit in int64. */
        if(op == TINYPY_IOP_LSHIFT) return int_memory_error();
        py_newint(out, x.neg ? -1 : 0);
        return true;
    }
    const int64_t count = b->_i64;
    if(op == TINYPY_IOP_LSHIFT) {
        if(count / 32 + x.n + 1 > INT_MAX_LIMBS) return int_memory_error();
        Tmp t;
        const int cap = x.n + (int)(count / 32) + 1;
        if(tmp_get(&t, cap) == NULL) return int_memory_error();
        const int n = bi_shl(t.p, x.d, x.n, (uint64_t)count);
        int_result(out, t.p, n, x.neg);
        tmp_free(&t);
        return true;
    }
    /* a >> count rounds toward -inf: for a negative a, -((|a| - 1) >> count) - 1. */
    Tmp t;
    if(tmp_get(&t, x.n + 1) == NULL) return int_memory_error();
    int n;
    if(!x.neg) {
        n = bi_shr(t.p, x.d, x.n, (uint64_t)count);
        int_result(out, t.p, n, false);
    } else {
        bi_limb one = 1;
        n = bi_sub(t.p, x.d, x.n, &one, 1);
        n = bi_shr(t.p, t.p, n, (uint64_t)count);
        n = bi_add(t.p, t.p, n, &one, 1);
        int_result(out, t.p, n, true);
    }
    tmp_free(&t);
    return true;
}

bool tinypy_int_binary(enum tinypy_IntOp op, py_OutRef out, py_Ref a, py_Ref b) {
    if(op == TINYPY_IOP_LSHIFT || op == TINYPY_IOP_RSHIFT) return int_shift(op, out, a, b);
    IntMag x, y;
    mag_of(a, &x);
    mag_of(b, &y);
    Tmp t;
    switch(op) {
        case TINYPY_IOP_ADD:
        case TINYPY_IOP_SUB: {
            const int cap = (x.n > y.n ? x.n : y.n) + 1;
            if(tmp_get(&t, cap) == NULL) return int_memory_error();
            if(op == TINYPY_IOP_SUB) y.neg = !y.neg;
            bool neg;
            const int n = mag_add_signed(t.p, &neg, &x, &y);
            int_result(out, t.p, n, neg);
            tmp_free(&t);
            return true;
        }
        case TINYPY_IOP_MUL: {
            if(x.n + y.n > INT_MAX_LIMBS) return int_memory_error();
            if(tmp_get(&t, x.n + y.n + 1) == NULL) return int_memory_error();
            const int n = bi_mul(t.p, x.d, x.n, y.d, y.n);
            int_result(out, t.p, n, n != 0 && (x.neg != y.neg));
            tmp_free(&t);
            return true;
        }
        case TINYPY_IOP_FLOORDIV:
        case TINYPY_IOP_MOD: {
            if(y.n == 0) return ZeroDivisionError("integer division or modulo by zero");
            const int qcap = (x.n >= y.n ? x.n - y.n + 1 : 1) + 1;
            if(tmp_get(&t, qcap + y.n + 1) == NULL) return int_memory_error();
            bi_limb* q = t.p;
            bi_limb* r = t.p + qcap;
            int nq, nr;
            bool qneg, rneg;
            if(!mag_floordivmod(q, &nq, &qneg, r, &nr, &rneg, &x, &y)) {
                tmp_free(&t);
                return int_memory_error();
            }
            if(op == TINYPY_IOP_FLOORDIV) int_result(out, q, nq, qneg);
            else int_result(out, r, nr, rneg);
            tmp_free(&t);
            return true;
        }
        case TINYPY_IOP_AND:
        case TINYPY_IOP_OR:
        case TINYPY_IOP_XOR: {
            const int cap = (x.n > y.n ? x.n : y.n) + 1;
            if(tmp_get(&t, cap) == NULL) return int_memory_error();
            int n;
            bool neg;
            const char c = op == TINYPY_IOP_AND ? '&' : op == TINYPY_IOP_OR ? '|' : '^';
            if(!bi_bitop(c, t.p, &n, &neg, x.d, x.n, x.neg, y.d, y.n, y.neg)) {
                tmp_free(&t);
                return int_memory_error();
            }
            int_result(out, t.p, n, neg);
            tmp_free(&t);
            return true;
        }
        default: return TypeError("unsupported int operation");
    }
}

bool tinypy_int_divmod(py_OutRef out, py_Ref a, py_Ref b) {
    IntMag x, y;
    mag_of(a, &x);
    mag_of(b, &y);
    if(y.n == 0) return ZeroDivisionError("integer division or modulo by zero");
    const int qcap = (x.n >= y.n ? x.n - y.n + 1 : 1) + 1;
    Tmp t;
    if(tmp_get(&t, qcap + y.n + 1) == NULL) return int_memory_error();
    int nq, nr;
    bool qneg, rneg;
    if(!mag_floordivmod(t.p, &nq, &qneg, t.p + qcap, &nr, &rneg, &x, &y)) {
        tmp_free(&t);
        return int_memory_error();
    }
    /* Each item may allocate: build them in rooted temporaries first. */
    py_StackRef q = py_pushtmp();
    py_StackRef r = py_pushtmp();
    int_result(q, t.p, nq, qneg);
    int_result(r, t.p + qcap, nr, rneg);
    tmp_free(&t);
    py_newtuple(out, 2);
    py_tuple_setitem(out, 0, q);
    py_tuple_setitem(out, 1, r);
    py_shrink(2);
    return true;
}

bool tinypy_int_pow(py_OutRef out, py_Ref base, py_Ref exp) {
    IntMag b;
    mag_of(base, &b);
    if(exp->type != tp_int) {
        /* An exponent beyond int64: only trivial bases have a result. */
        if(b.n == 0) {
            py_newint(out, 0);
            return true;
        }
        if(b.n == 1 && b.d[0] == 1) {
            const bool odd = (tinypy_tobigint(exp)->limbs[0] & 1u) != 0;
            py_newint(out, b.neg && odd ? -1 : 1);
            return true;
        }
        return OverflowError("exponent too large");
    }
    int64_t e = exp->_i64;
    if(e == 0) {
        py_newint(out, 1);
        return true;
    }
    if(b.n == 0) {
        py_newint(out, 0);
        return true;
    }
    const bool neg = b.neg && (e & 1);
    if(b.n == 1 && b.d[0] == 1) {
        py_newint(out, neg ? -1 : 1);
        return true;
    }
    /* The result has about bit_length(base) * e bits. */
    const int64_t bits = bi_bit_length(b.d, b.n);
    if(bits > 0 && e > (int64_t)INT_MAX_LIMBS * 32 / bits) return int_memory_error();
    const int cap = (int)((bits * e) / 32) + 2;
    /* result and the running square each need `cap` limbs; products need 2 * cap. */
    bi_limb* buf = (bi_limb*)malloc((size_t)cap * 4 * sizeof(bi_limb));
    if(buf == NULL) return int_memory_error();
    bi_limb* res = buf;
    bi_limb* sq = buf + cap;
    bi_limb* prod = buf + 2 * cap;
    int nres = 1, nsq = b.n;
    res[0] = 1;
    memcpy(sq, b.d, (size_t)b.n * sizeof(bi_limb));
    while(true) {
        if(e & 1) {
            nres = bi_mul(prod, res, nres, sq, nsq);
            memcpy(res, prod, (size_t)nres * sizeof(bi_limb));
        }
        e >>= 1;
        if(e == 0) break;
        nsq = bi_mul(prod, sq, nsq, sq, nsq);
        memcpy(sq, prod, (size_t)nsq * sizeof(bi_limb));
    }
    int_result(out, res, nres, neg);
    free(buf);
    return true;
}

/* ---- unary -------------------------------------------------------------- */

bool tinypy_int_neg(py_OutRef out, py_Ref a) {
    if(a->type == tp_int && a->_i64 != INT64_MIN) {
        py_newint(out, -a->_i64);
        return true;
    }
    IntMag x;
    mag_of(a, &x);
    Tmp t;
    if(tmp_get(&t, x.n) == NULL) return int_memory_error();
    memcpy(t.p, x.d, (size_t)x.n * sizeof(bi_limb)); /* not from the object across an allocation */
    int_result(out, t.p, x.n, x.n != 0 && !x.neg);
    tmp_free(&t);
    return true;
}

bool tinypy_int_abs(py_OutRef out, py_Ref a) {
    if(a->type == tp_int && a->_i64 != INT64_MIN) {
        py_newint(out, a->_i64 < 0 ? -a->_i64 : a->_i64);
        return true;
    }
    IntMag x;
    mag_of(a, &x);
    Tmp t;
    if(tmp_get(&t, x.n) == NULL) return int_memory_error();
    memcpy(t.p, x.d, (size_t)x.n * sizeof(bi_limb));
    int_result(out, t.p, x.n, false);
    tmp_free(&t);
    return true;
}

bool tinypy_int_invert(py_OutRef out, py_Ref a) {
    if(a->type == tp_int) {
        py_newint(out, ~a->_i64);
        return true;
    }
    /* ~x = -x - 1: for x >= 0 the magnitude grows by one, for x < 0 it shrinks. */
    IntMag x;
    mag_of(a, &x);
    Tmp t;
    if(tmp_get(&t, x.n + 1) == NULL) return int_memory_error();
    bi_limb one = 1;
    int n;
    if(!x.neg) {
        n = bi_add(t.p, x.d, x.n, &one, 1);
        int_result(out, t.p, n, true);
    } else {
        n = bi_sub(t.p, x.d, x.n, &one, 1);
        int_result(out, t.p, n, false);
    }
    tmp_free(&t);
    return true;
}

/* ---- comparisons ---------------------------------------------------------- */

int tinypy_int_compare(py_Ref a, py_Ref b) {
    if(a->type == tp_int && b->type == tp_int) {
        return a->_i64 < b->_i64 ? -1 : a->_i64 > b->_i64;
    }
    IntMag x, y;
    mag_of(a, &x);
    mag_of(b, &y);
    if(x.neg != y.neg) return x.neg ? -1 : 1;
    const int c = bi_cmp(x.d, x.n, y.d, y.n);
    return x.neg ? -c : c;
}

int tinypy_int_compare_double(py_Ref a, double d) {
    if(d != d) return 2;
    if(a->type == tp_int) {
        const int64_t x = a->_i64;
        /* Exact when the double is within the int64 range: compare as doubles
         * only when x converts exactly, otherwise through the floor. */
        if(d >= 9223372036854775808.0) return -1;
        if(d < -9223372036854775808.0) return 1;
        const double f = floor(d);
        const int64_t fi = (int64_t)f; /* exact: f is integral and in range */
        if(x < fi) return -1;
        if(x > fi) return 1;
        return d > f ? -1 : 0;
    }
    IntMag x;
    mag_of(a, &x);
    if(isinf(d)) return d > 0 ? -1 : 1;
    const bool dneg = d < 0;
    if(x.neg != dneg) return x.neg ? -1 : 1;
    /* Both on the same side of zero; |a| >= 2^63 here. */
    const double f = floor(fabs(d));
    int c;
    if(f < 9223372036854775808.0) {
        c = 1; /* |a| is beyond int64, |d| is not */
    } else {
        Tmp t;
        if(tmp_get(&t, bi_from_double_cap(f)) == NULL) return 2;
        const int n = bi_from_double(t.p, f);
        c = bi_cmp(x.d, x.n, t.p, n);
        tmp_free(&t);
        if(c == 0 && fabs(d) > f) c = -1; /* |a| == floor(|d|) < |d| */
    }
    return x.neg ? -c : c;
}

bool tinypy_int_is_negative(py_Ref a) {
    if(a->type == tp_int) return a->_i64 < 0;
    return tinypy_tobigint(a)->neg != 0;
}

/* ---- conversions ---------------------------------------------------------- */

bool tinypy_int_to_double(py_Ref a, double* out) {
    if(a->type == tp_int) {
        *out = (double)a->_i64;
        return true;
    }
    const BigInt* b = tinypy_tobigint(a);
    const double m = bi_to_double(b->limbs, b->n);
    if(isinf(m)) return OverflowError("int too large to convert to float");
    *out = b->neg ? -m : m;
    return true;
}

bool tinypy_int_from_double(py_OutRef out, double v) {
    if(v != v) return ValueError("cannot convert float NaN to integer");
    if(isinf(v)) return OverflowError("cannot convert float infinity to integer");
    if(v > -9223372036854775808.0 && v < 9223372036854775808.0) {
        py_newint(out, (int64_t)v);
        return true;
    }
    Tmp t;
    if(tmp_get(&t, bi_from_double_cap(v)) == NULL) return int_memory_error();
    const int n = bi_from_double(t.p, v);
    int_result(out, t.p, n, v < 0);
    tmp_free(&t);
    return true;
}

static bool int_text_error(c11_sv text, int base) {
    return ValueError("invalid literal for int() with base %d: %q", base, text);
}

bool tinypy_int_from_text(py_OutRef out, c11_sv text, int base) {
    const c11_sv original = text;
    const int shown_base = base <= 0 ? (base == 0 ? 0 : 10) : base;
    text = c11_sv__strip(text, (c11_sv){" \t\n\r\f\v", 6}, true, true);
    bool neg = false;
    if(text.size > 0 && (text.data[0] == '+' || text.data[0] == '-')) {
        neg = text.data[0] == '-';
        text = c11_sv__slice(text, 1);
    }
    if(text.size >= 2 && text.data[0] == '0') {
        const char p = (char)(text.data[1] | 0x20);
        const int prefixed = p == 'x' ? 16 : p == 'o' ? 8 : p == 'b' ? 2 : 0;
        if(prefixed != 0 && (base <= 0 || base == prefixed)) {
            base = prefixed;
            text = c11_sv__slice(text, 2);
        }
    }
    if(base <= 0) base = 10;
    if(base < 2 || base > 36) return ValueError("int() base must be >= 2 and <= 36, or 0");
    if(text.size == 0) return int_text_error(original, shown_base);
    /* Underscores are allowed between digits only. */
    char stack[128];
    char* digits = stack;
    bool heap = false;
    if(text.size > (int)sizeof(stack)) {
        digits = (char*)malloc((size_t)text.size);
        if(digits == NULL) return int_memory_error();
        heap = true;
    }
    int len = 0;
    bool ok = true;
    for(int i = 0; i < text.size; i++) {
        const char c = text.data[i];
        if(c == '_') {
            if(i == 0 || i == text.size - 1 || text.data[i - 1] == '_') {
                ok = false;
                break;
            }
            continue;
        }
        digits[len++] = c;
    }
    bool result = false;
    if(ok) {
        Tmp t;
        if(tmp_get(&t, bi_from_text_cap(len, base)) == NULL) {
            if(heap) free(digits);
            return int_memory_error();
        }
        const int n = bi_from_text(t.p, digits, len, base);
        if(n < 0) {
            ok = false;
        } else {
            int_result(out, t.p, n, neg);
            result = true;
        }
        tmp_free(&t);
    }
    if(heap) free(digits);
    if(!ok) return int_text_error(original, shown_base);
    return result;
}

bool tinypy_int_write(c11_sbuf* buf, py_Ref a, int base, bool upper) {
    if(a->type == tp_int && base == 10) {
        c11_sbuf__write_i64(buf, a->_i64);
        return true;
    }
    IntMag x;
    mag_of(a, &x);
    if(x.neg) c11_sbuf__write_char(buf, '-');
    const int cap = bi_to_text_cap(x.n, base);
    char stack[256];
    char* text = stack;
    bool heap = false;
    if(cap > (int)sizeof(stack)) {
        text = (char*)malloc((size_t)cap);
        if(text == NULL) return int_memory_error();
        heap = true;
    }
    const int len = bi_to_text(text, x.d, x.n, base, upper);
    if(len < 0) {
        if(heap) free(text);
        return int_memory_error();
    }
    c11_sbuf__write_cstrn(buf, text, len);
    if(heap) free(text);
    return true;
}

int64_t tinypy_int_hash(py_Ref a) {
    if(a->type == tp_int) return a->_i64;
    const BigInt* b = tinypy_tobigint(a);
    const int64_t h = (int64_t)bi_hash61(b->limbs, b->n);
    return b->neg ? -h : h;
}

int64_t tinypy_int_hash_of_double(double v) {
    /* v is integral and outside the int64 range. */
    Tmp t;
    const double m = fabs(v);
    if(tmp_get(&t, bi_from_double_cap(m)) == NULL) return 0;
    const int n = bi_from_double(t.p, m);
    const int64_t h = (int64_t)bi_hash61(t.p, n);
    tmp_free(&t);
    return v < 0 ? -h : h;
}

int64_t tinypy_int_bit_length(py_Ref a) {
    IntMag x;
    mag_of(a, &x);
    return bi_bit_length(x.d, x.n);
}
