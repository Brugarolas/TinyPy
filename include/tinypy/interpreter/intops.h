#pragma once

#include "tinypy/tinypy.h"
#include "tinypy/common/bigint.h"
#include "tinypy/common/sstream.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Python ints of any size. A value in [INT64_MIN, INT64_MAX] is always a
 * `tp_int` with its payload inline; anything else is a `tp_bigint` object
 * (a hidden subtype of int, so `isinstance(x, int)` holds and `type(x)` is
 * int). The split keeps every `tp_int` fast path exact: a bigint has another
 * type tag, so it takes the generic paths, which handle both.
 *
 * Promotion happens in C, never through Python-visible dispatch: the
 * interpreter's int fast paths detect overflow (tinypy_i64_*) and call
 * tinypy_int_binary directly, so the HIR's "dispatch-free integer
 * arithmetic" reasoning stays valid.
 */
typedef struct BigInt {
    int32_t n;   /* limbs in use; at least 2 (the value does not fit in int64) */
    int32_t neg; /* 1 for a negative value */
    bi_limb limbs[];
} BigInt;

enum tinypy_IntOp {
    TINYPY_IOP_ADD,
    TINYPY_IOP_SUB,
    TINYPY_IOP_MUL,
    TINYPY_IOP_FLOORDIV,
    TINYPY_IOP_MOD,
    TINYPY_IOP_LSHIFT,
    TINYPY_IOP_RSHIFT,
    TINYPY_IOP_AND,
    TINYPY_IOP_OR,
    TINYPY_IOP_XOR,
};

static inline bool tinypy_isinteger(py_Ref v) { return v->type == tp_int || v->type == tp_bigint; }
static inline BigInt* tinypy_tobigint(py_Ref v) { return (BigInt*)py_touserdata(v); }

/* a and b are ints or bigints. The result is canonical (int when it fits).
 * False with an exception set: ZeroDivisionError, ValueError (negative
 * shift), OverflowError or MemoryError (absurd sizes). */
bool tinypy_int_binary(enum tinypy_IntOp op, py_OutRef out, py_Ref a, py_Ref b);
/* out = (a // b, a % b) as a tuple. */
bool tinypy_int_divmod(py_OutRef out, py_Ref a, py_Ref b);
/* base ** exp for an integer exp >= 0. */
bool tinypy_int_pow(py_OutRef out, py_Ref base, py_Ref exp);
bool tinypy_int_neg(py_OutRef out, py_Ref a);
bool tinypy_int_abs(py_OutRef out, py_Ref a);
bool tinypy_int_invert(py_OutRef out, py_Ref a);
/* -1, 0 or 1. */
int tinypy_int_compare(py_Ref a, py_Ref b);
/* -1, 0, 1, or 2 when d is NaN. Exact: no rounding of either side. */
int tinypy_int_compare_double(py_Ref a, double d);
/* OverflowError when the value exceeds the double range. */
bool tinypy_int_to_double(py_Ref a, double* out);
/* Truncates toward zero. ValueError for NaN, OverflowError for infinities. */
bool tinypy_int_from_double(py_OutRef out, double v);
/* Optional sign, optional 0x/0o/0b prefix (base 16/8/2, or any with base 0),
 * underscores between digits, surrounding whitespace. ValueError otherwise. */
bool tinypy_int_from_text(py_OutRef out, c11_sv text, int base);
/* '-' for negatives, then the digits in `base` (2..36), no prefix. */
bool tinypy_int_write(c11_sbuf* buf, py_Ref a, int base, bool upper);
int64_t tinypy_int_hash(py_Ref a);
int64_t tinypy_int_bit_length(py_Ref a);
bool tinypy_int_is_negative(py_Ref a);
/* The hash of an integral double outside the int64 range (bigint rules). */
int64_t tinypy_int_hash_of_double(double v);

/* Overflow-checked int64 arithmetic for the fast paths: false means the
 * exact result needs a bigint (or, for shifts, the slow path's checks). */
#if defined(__GNUC__) || defined(__clang__)
static inline bool tinypy_i64_add(int64_t a, int64_t b, int64_t* r) { return !__builtin_add_overflow(a, b, r); }
static inline bool tinypy_i64_sub(int64_t a, int64_t b, int64_t* r) { return !__builtin_sub_overflow(a, b, r); }
static inline bool tinypy_i64_mul(int64_t a, int64_t b, int64_t* r) { return !__builtin_mul_overflow(a, b, r); }
#else
static inline bool tinypy_i64_add(int64_t a, int64_t b, int64_t* r) {
    uint64_t u = (uint64_t)a + (uint64_t)b;
    *r = (int64_t)u;
    return !(((a ^ *r) & (b ^ *r)) < 0);
}
static inline bool tinypy_i64_sub(int64_t a, int64_t b, int64_t* r) {
    uint64_t u = (uint64_t)a - (uint64_t)b;
    *r = (int64_t)u;
    return !(((a ^ b) & (a ^ *r)) < 0);
}
static inline bool tinypy_i64_mul(int64_t a, int64_t b, int64_t* r) {
    if(a == 0 || b == 0) {
        *r = 0;
        return true;
    }
    uint64_t ua = a < 0 ? (uint64_t)0 - (uint64_t)a : (uint64_t)a;
    uint64_t ub = b < 0 ? (uint64_t)0 - (uint64_t)b : (uint64_t)b;
    if(ua > UINT64_MAX / ub) return false;
    uint64_t p = ua * ub;
    bool neg = (a < 0) != (b < 0);
    if(neg ? p > (uint64_t)INT64_MAX + 1u : p > (uint64_t)INT64_MAX) return false;
    *r = neg ? (int64_t)((uint64_t)0 - p) : (int64_t)p;
    return true;
}
#endif
/* a << b when no bit is lost and 0 <= b < 64. */
static inline bool tinypy_i64_shl(int64_t a, int64_t b, int64_t* r) {
    if((uint64_t)b >= 64) return false;
    const int64_t v = (int64_t)((uint64_t)a << b);
    if((v >> b) != a) return false;
    *r = v;
    return true;
}
/* a >> b for 0 <= b < 64 (larger counts and negative ones: slow path). */
static inline bool tinypy_i64_shr(int64_t a, int64_t b, int64_t* r) {
    if((uint64_t)b >= 64) return false;
    *r = a >> b;
    return true;
}
/* Floor division and modulo without the INT64_MIN // -1 overflow case. */
static inline bool tinypy_i64_floordiv(int64_t a, int64_t b, int64_t* r) {
    if(b == 0 || (b == -1 && a == INT64_MIN)) return false;
    int64_t q = a / b;
    if(a % b != 0 && ((a < 0) != (b < 0))) q--;
    *r = q;
    return true;
}
static inline bool tinypy_i64_mod(int64_t a, int64_t b, int64_t* r) {
    if(b == 0) return false;
    if(b == -1) {
        *r = 0;
        return true;
    }
    int64_t m = a % b;
    if(m != 0 && ((m < 0) != (b < 0))) m += b;
    *r = m;
    return true;
}

#ifdef __cplusplus
}
#endif
