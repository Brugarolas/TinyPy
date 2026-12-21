#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Arbitrary-precision magnitudes for Python ints that do not fit in 64 bits.
 *
 * A magnitude is a little-endian array of 32-bit limbs, normalized: no
 * leading zero limb, and zero has n == 0. Signs are the caller's. Results go
 * to caller-provided arrays whose capacity each function states; the return
 * value is the normalized length. Only bi_divmod, bi_bitop and the text
 * conversions allocate (scratch, freed before returning).
 */
typedef uint32_t bi_limb;

int bi_normalize(const bi_limb* d, int n);
int bi_cmp(const bi_limb* a, int na, const bi_limb* b, int nb);

/* out: max(na, nb) + 1 limbs; out may be a. */
int bi_add(bi_limb* out, const bi_limb* a, int na, const bi_limb* b, int nb);
/* a >= b; out: na limbs; out may be a. */
int bi_sub(bi_limb* out, const bi_limb* a, int na, const bi_limb* b, int nb);
/* out: na + nb limbs; out must not overlap a or b. */
int bi_mul(bi_limb* out, const bi_limb* a, int na, const bi_limb* b, int nb);
/* out = a * m + add; out: na + 1 limbs; out may be a. */
int bi_mul_small(bi_limb* out, const bi_limb* a, int na, bi_limb m, bi_limb add);
/* q = a / d (d != 0), returns a % d; q: na limbs; q may be a. */
bi_limb bi_divmod_small(bi_limb* q, int* nq, const bi_limb* a, int na, bi_limb d);
/*
 * q = a // b, r = a % b (magnitudes, b != 0). q: max(na - nb + 1, 1) limbs,
 * r: nb limbs; neither may overlap a or b. False when scratch memory ran out.
 */
bool bi_divmod(bi_limb* q, int* nq, bi_limb* r, int* nr, const bi_limb* a, int na, const bi_limb* b, int nb);
/* out: na + bits / 32 + 1 limbs; out must not overlap a. */
int bi_shl(bi_limb* out, const bi_limb* a, int na, uint64_t bits);
/* out: na limbs; out may be a. */
int bi_shr(bi_limb* out, const bi_limb* a, int na, uint64_t bits);

/* out: 2 limbs. */
int bi_from_u64(bi_limb* out, uint64_t v);
bool bi_to_u64(const bi_limb* a, int na, uint64_t* out);
int64_t bi_bit_length(const bi_limb* a, int na);
/* Round half to even; HUGE_VAL when the value exceeds the double range. */
double bi_to_double(const bi_limb* a, int na);
/* |v| of a finite double; out: bi_from_double_cap(v) limbs. */
int bi_from_double_cap(double v);
int bi_from_double(bi_limb* out, double v);

/*
 * Bitwise and/or/xor ('&', '|', '^') of two signed values with Python's
 * infinite two's-complement semantics. out: max(na, nb) + 1 limbs; the
 * result's sign goes to *out_neg. False when scratch memory ran out.
 */
bool bi_bitop(char op, bi_limb* out, int* nout, bool* out_neg,
              const bi_limb* a, int na, bool aneg, const bi_limb* b, int nb, bool bneg);

/* Digits only (no sign, no prefix), base 2..36, letters in either case. */
int bi_from_text_cap(int ndigits, int base);
/* Returns the length, or -1 on a character that is not a digit of the base. */
int bi_from_text(bi_limb* out, const char* s, int len, int base);
int bi_to_text_cap(int n, int base);
/* Writes the digits without a terminator and returns their count, or -1 when
 * scratch memory ran out. */
int bi_to_text(char* out, const bi_limb* a, int na, int base, bool upper);

/* The value modulo 2^61 - 1 (CPython's hash modulus). */
uint64_t bi_hash61(const bi_limb* a, int na);

#ifdef __cplusplus
}
#endif
