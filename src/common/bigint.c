#include "tinypy/common/bigint.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---- small helpers ------------------------------------------------------ */

static int bi_clz32(bi_limb x) {
#if defined(__GNUC__) || defined(__clang__)
    return x ? __builtin_clz(x) : 32;
#else
    int n = 0;
    if(x == 0) return 32;
    while(!(x & 0x80000000u)) {
        x <<= 1;
        n++;
    }
    return n;
#endif
}

int bi_normalize(const bi_limb* d, int n) {
    while(n > 0 && d[n - 1] == 0) n--;
    return n;
}

int bi_cmp(const bi_limb* a, int na, const bi_limb* b, int nb) {
    if(na != nb) return na < nb ? -1 : 1;
    for(int i = na - 1; i >= 0; i--) {
        if(a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    }
    return 0;
}

/* ---- addition, subtraction, multiplication ------------------------------ */

int bi_add(bi_limb* out, const bi_limb* a, int na, const bi_limb* b, int nb) {
    if(na < nb) {
        const bi_limb* t = a; a = b; b = t;
        int tn = na; na = nb; nb = tn;
    }
    uint64_t carry = 0;
    int i = 0;
    for(; i < nb; i++) {
        carry += (uint64_t)a[i] + b[i];
        out[i] = (bi_limb)carry;
        carry >>= 32;
    }
    for(; i < na; i++) {
        carry += a[i];
        out[i] = (bi_limb)carry;
        carry >>= 32;
    }
    out[i] = (bi_limb)carry;
    return bi_normalize(out, na + 1);
}

int bi_sub(bi_limb* out, const bi_limb* a, int na, const bi_limb* b, int nb) {
    int64_t borrow = 0;
    int i = 0;
    for(; i < nb; i++) {
        int64_t t = (int64_t)a[i] - b[i] - borrow;
        borrow = t < 0;
        out[i] = (bi_limb)t;
    }
    for(; i < na; i++) {
        int64_t t = (int64_t)a[i] - borrow;
        borrow = t < 0;
        out[i] = (bi_limb)t;
    }
    return bi_normalize(out, na);
}

int bi_mul(bi_limb* out, const bi_limb* a, int na, const bi_limb* b, int nb) {
    if(na == 0 || nb == 0) return 0;
    memset(out, 0, (size_t)(na + nb) * sizeof(bi_limb));
    for(int i = 0; i < na; i++) {
        uint64_t carry = 0;
        const uint64_t ai = a[i];
        if(ai == 0) continue;
        for(int j = 0; j < nb; j++) {
            carry += ai * b[j] + out[i + j];
            out[i + j] = (bi_limb)carry;
            carry >>= 32;
        }
        out[i + nb] = (bi_limb)carry;
    }
    return bi_normalize(out, na + nb);
}

int bi_mul_small(bi_limb* out, const bi_limb* a, int na, bi_limb m, bi_limb add) {
    uint64_t carry = add;
    for(int i = 0; i < na; i++) {
        carry += (uint64_t)a[i] * m;
        out[i] = (bi_limb)carry;
        carry >>= 32;
    }
    out[na] = (bi_limb)carry;
    return bi_normalize(out, na + 1);
}

/* ---- division ----------------------------------------------------------- */

bi_limb bi_divmod_small(bi_limb* q, int* nq, const bi_limb* a, int na, bi_limb d) {
    uint64_t rem = 0;
    for(int i = na - 1; i >= 0; i--) {
        uint64_t cur = (rem << 32) | a[i];
        q[i] = (bi_limb)(cur / d);
        rem = cur % d;
    }
    *nq = bi_normalize(q, na);
    return (bi_limb)rem;
}

/* Knuth's algorithm D (TAOCP 4.3.1) on 32-bit limbs with 64-bit arithmetic. */
bool bi_divmod(bi_limb* q, int* nq, bi_limb* r, int* nr, const bi_limb* a, int na, const bi_limb* b, int nb) {
    if(nb == 1) {
        if(na == 0) {
            *nq = 0; *nr = 0;
            return true;
        }
        bi_limb rem = bi_divmod_small(q, nq, a, na, b[0]);
        r[0] = rem;
        *nr = rem != 0;
        return true;
    }
    if(bi_cmp(a, na, b, nb) < 0) {
        memcpy(r, a, (size_t)na * sizeof(bi_limb));
        *nr = na;
        *nq = 0;
        return true;
    }
    const int s = bi_clz32(b[nb - 1]);
    bi_limb* un = (bi_limb*)malloc((size_t)(na + 1 + nb) * sizeof(bi_limb));
    if(un == NULL) return false;
    bi_limb* vn = un + na + 1;
    /* Normalize so the divisor's top limb has its high bit set. */
    if(s > 0) {
        for(int i = nb - 1; i > 0; i--) vn[i] = (b[i] << s) | (b[i - 1] >> (32 - s));
        vn[0] = b[0] << s;
        un[na] = a[na - 1] >> (32 - s);
        for(int i = na - 1; i > 0; i--) un[i] = (a[i] << s) | (a[i - 1] >> (32 - s));
        un[0] = a[0] << s;
    } else {
        memcpy(vn, b, (size_t)nb * sizeof(bi_limb));
        memcpy(un, a, (size_t)na * sizeof(bi_limb));
        un[na] = 0;
    }
    const uint64_t base = (uint64_t)1 << 32;
    const uint64_t vtop = vn[nb - 1], vnext = vn[nb - 2];
    for(int j = na - nb; j >= 0; j--) {
        uint64_t num = ((uint64_t)un[j + nb] << 32) | un[j + nb - 1];
        uint64_t qhat = num / vtop;
        uint64_t rhat = num % vtop;
        while(qhat >= base || qhat * vnext > ((rhat << 32) | un[j + nb - 2])) {
            qhat--;
            rhat += vtop;
            if(rhat >= base) break;
        }
        /* Multiply and subtract. */
        int64_t borrow = 0;
        uint64_t carry = 0;
        for(int i = 0; i < nb; i++) {
            carry += qhat * vn[i];
            int64_t t = (int64_t)un[i + j] - (int64_t)(bi_limb)carry - borrow;
            un[i + j] = (bi_limb)t;
            borrow = t < 0;
            carry >>= 32;
        }
        int64_t t = (int64_t)un[j + nb] - (int64_t)carry - borrow;
        un[j + nb] = (bi_limb)t;
        q[j] = (bi_limb)qhat;
        if(t < 0) {
            /* qhat was one too large: add the divisor back. */
            q[j]--;
            uint64_t c = 0;
            for(int i = 0; i < nb; i++) {
                c += (uint64_t)un[i + j] + vn[i];
                un[i + j] = (bi_limb)c;
                c >>= 32;
            }
            un[j + nb] = (bi_limb)((uint64_t)un[j + nb] + c);
        }
    }
    *nq = bi_normalize(q, na - nb + 1);
    /* Unnormalize the remainder. */
    if(s > 0) {
        for(int i = 0; i < nb - 1; i++) r[i] = (un[i] >> s) | (un[i + 1] << (32 - s));
        r[nb - 1] = un[nb - 1] >> s;
    } else {
        memcpy(r, un, (size_t)nb * sizeof(bi_limb));
    }
    *nr = bi_normalize(r, nb);
    free(un);
    return true;
}

/* ---- shifts ------------------------------------------------------------- */

int bi_shl(bi_limb* out, const bi_limb* a, int na, uint64_t bits) {
    if(na == 0) return 0;
    const int limbs = (int)(bits / 32);
    const int sh = (int)(bits % 32);
    memset(out, 0, (size_t)limbs * sizeof(bi_limb));
    if(sh == 0) {
        memcpy(out + limbs, a, (size_t)na * sizeof(bi_limb));
        return na + limbs;
    }
    bi_limb carry = 0;
    for(int i = 0; i < na; i++) {
        out[i + limbs] = (a[i] << sh) | carry;
        carry = a[i] >> (32 - sh);
    }
    out[na + limbs] = carry;
    return bi_normalize(out, na + limbs + 1);
}

int bi_shr(bi_limb* out, const bi_limb* a, int na, uint64_t bits) {
    if(bits >= (uint64_t)na * 32) return 0;
    const int limbs = (int)(bits / 32);
    const int sh = (int)(bits % 32);
    const int n = na - limbs;
    if(sh == 0) {
        memmove(out, a + limbs, (size_t)n * sizeof(bi_limb));
        return bi_normalize(out, n);
    }
    for(int i = 0; i < n; i++) {
        const bi_limb lo = a[i + limbs] >> sh;
        const bi_limb hi = i + limbs + 1 < na ? a[i + limbs + 1] << (32 - sh) : 0;
        out[i] = lo | hi;
    }
    return bi_normalize(out, n);
}

/* ---- conversions -------------------------------------------------------- */

int bi_from_u64(bi_limb* out, uint64_t v) {
    out[0] = (bi_limb)v;
    out[1] = (bi_limb)(v >> 32);
    return bi_normalize(out, 2);
}

bool bi_to_u64(const bi_limb* a, int na, uint64_t* out) {
    if(na > 2) return false;
    uint64_t v = 0;
    if(na >= 1) v = a[0];
    if(na == 2) v |= (uint64_t)a[1] << 32;
    *out = v;
    return true;
}

int64_t bi_bit_length(const bi_limb* a, int na) {
    if(na == 0) return 0;
    return (int64_t)na * 32 - bi_clz32(a[na - 1]);
}

double bi_to_double(const bi_limb* a, int na) {
    const int64_t bits = bi_bit_length(a, na);
    if(bits <= 64) {
        uint64_t v;
        bi_to_u64(a, na, &v);
        return (double)v; /* the hardware rounds to nearest even */
    }
    if(bits > 1024) return HUGE_VAL;
    /*
     * The top 64 bits, with every dropped bit folded into the lowest one
     * (sticky): converting them rounds exactly as the full value would, as
     * 64 bits exceed the 53-bit mantissa by more than the two rounding bits.
     */
    const uint64_t shift = (uint64_t)bits - 64;
    const int limbs = (int)(shift / 32);
    const int sh = (int)(shift % 32);
    uint64_t top;
    {
        const uint64_t l0 = limbs < na ? a[limbs] : 0;
        const uint64_t l1 = limbs + 1 < na ? a[limbs + 1] : 0;
        const uint64_t l2 = limbs + 2 < na ? a[limbs + 2] : 0;
        if(sh == 0) {
            top = l0 | (l1 << 32);
        } else {
            top = (l0 >> sh) | (l1 << (32 - sh)) | (l2 << (64 - sh));
        }
    }
    bool sticky = false;
    if(sh > 0 && (a[limbs] & (((bi_limb)1 << sh) - 1)) != 0) sticky = true;
    for(int i = 0; i < limbs && !sticky; i++) {
        if(a[i] != 0) sticky = true;
    }
    if(sticky) top |= 1;
    return ldexp((double)top, (int)shift);
}

int bi_from_double_cap(double v) {
    int e;
    (void)frexp(fabs(v), &e);
    if(e < 0) e = 0;
    return e / 32 + 2;
}

int bi_from_double(bi_limb* out, double v) {
    v = fabs(v);
    if(v < 1.0) return 0;
    int e;
    const double m = frexp(v, &e); /* v = m * 2^e, m in [0.5, 1) */
    const uint64_t mant = (uint64_t)ldexp(m, 53);  /* exact: 53 bits */
    bi_limb tmp[2];
    const int ntmp = bi_from_u64(tmp, mant);
    if(e >= 53) return bi_shl(out, tmp, ntmp, (uint64_t)(e - 53));
    return bi_shr(out, tmp, ntmp, (uint64_t)(53 - e));
}

/* ---- bitwise operations on signed values -------------------------------- */

/* t = two's complement of (neg ? -a : a) over len limbs (len > na). */
static void bi_twos_complement(bi_limb* t, int len, const bi_limb* a, int na, bool neg) {
    memcpy(t, a, (size_t)na * sizeof(bi_limb));
    memset(t + na, 0, (size_t)(len - na) * sizeof(bi_limb));
    if(!neg) return;
    /* negate: invert all limbs, then add one */
    uint64_t carry = 1;
    for(int i = 0; i < len; i++) {
        carry += (uint64_t)(bi_limb)~t[i];
        t[i] = (bi_limb)carry;
        carry >>= 32;
    }
}

bool bi_bitop(char op, bi_limb* out, int* nout, bool* out_neg,
              const bi_limb* a, int na, bool aneg, const bi_limb* b, int nb, bool bneg) {
    const int len = (na > nb ? na : nb) + 1;
    bi_limb stack[2 * 34];
    bi_limb* ta = stack;
    bool heap = false;
    if(len > 34) {
        ta = (bi_limb*)malloc((size_t)len * 2 * sizeof(bi_limb));
        if(ta == NULL) return false;
        heap = true;
    }
    bi_limb* tb = ta + len;
    bi_twos_complement(ta, len, a, na, aneg);
    bi_twos_complement(tb, len, b, nb, bneg);
    for(int i = 0; i < len; i++) {
        switch(op) {
            case '&': out[i] = ta[i] & tb[i]; break;
            case '|': out[i] = ta[i] | tb[i]; break;
            default: out[i] = ta[i] ^ tb[i]; break;
        }
    }
    const bool neg = (out[len - 1] & 0x80000000u) != 0;
    if(neg) {
        /* magnitude of a negative two's complement value: invert, add one */
        uint64_t carry = 1;
        for(int i = 0; i < len; i++) {
            carry += (uint64_t)(bi_limb)~out[i];
            out[i] = (bi_limb)carry;
            carry >>= 32;
        }
    }
    *out_neg = neg;
    *nout = bi_normalize(out, len);
    if(heap) free(ta);
    return true;
}

/* ---- text --------------------------------------------------------------- */

static int bi_digit_value(char c) {
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'z') return c - 'a' + 10;
    if(c >= 'A' && c <= 'Z') return c - 'A' + 10;
    return 99;
}

/* Bits needed per digit of `base`, rounded up. */
static int bi_bits_per_digit_ceil(int base) {
    int bits = 0;
    while((1 << bits) < base) bits++;
    return bits;
}

/* The largest k with base^k < 2^32, and base^k itself. */
static int bi_chunk(int base, bi_limb* power) {
    int k = 0;
    uint64_t p = 1;
    while(p * (uint64_t)base < ((uint64_t)1 << 32)) {
        p *= (uint64_t)base;
        k++;
    }
    *power = (bi_limb)p;
    return k;
}

int bi_from_text_cap(int ndigits, int base) {
    const int64_t bits = (int64_t)ndigits * bi_bits_per_digit_ceil(base);
    return (int)(bits / 32) + 2;
}

int bi_from_text(bi_limb* out, const char* s, int len, int base) {
    int n = 0;
    bi_limb power;
    const int k = bi_chunk(base, &power);
    int i = 0;
    while(i < len) {
        const int take = len - i < k ? len - i : k;
        bi_limb chunk = 0, mult = 1;
        for(int j = 0; j < take; j++) {
            const int d = bi_digit_value(s[i + j]);
            if(d >= base) return -1;
            chunk = chunk * (bi_limb)base + (bi_limb)d;
            mult *= (bi_limb)base;
        }
        n = bi_mul_small(out, out, n, mult, chunk);
        i += take;
    }
    return n;
}

int bi_to_text_cap(int n, int base) {
    /* base 2 is the worst case: one digit per bit. */
    int bits_per_digit = 1;
    while((1 << (bits_per_digit + 1)) <= base) bits_per_digit++;
    return (int)(((int64_t)n * 32) / bits_per_digit) + 2;
}

int bi_to_text(char* out, const bi_limb* a, int na, int base, bool upper) {
    const char* digits = upper ? "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ" : "0123456789abcdefghijklmnopqrstuvwxyz";
    if(na == 0) {
        out[0] = '0';
        return 1;
    }
    int len = 0;
    if((base & (base - 1)) == 0) {
        /* power of two: read the bits from the top */
        int shift = 0;
        while((1 << shift) < base) shift++;
        const int64_t bits = bi_bit_length(a, na);
        int64_t pos = ((bits + shift - 1) / shift) * shift; /* first digit's top bit, exclusive */
        bool started = false;
        while(pos > 0) {
            pos -= shift;
            bi_limb d = 0;
            for(int b = shift - 1; b >= 0; b--) {
                const int64_t bit = pos + b;
                const int idx = (int)(bit / 32);
                const bi_limb v = idx < na ? (a[idx] >> (bit % 32)) & 1u : 0;
                d = (d << 1) | v;
            }
            if(d != 0 || started || pos == 0) {
                out[len++] = digits[d];
                started = true;
            }
        }
        return len;
    }
    bi_limb power;
    const int k = bi_chunk(base, &power);
    bi_limb* tmp = (bi_limb*)malloc((size_t)na * sizeof(bi_limb));
    if(tmp == NULL) return -1;
    memcpy(tmp, a, (size_t)na * sizeof(bi_limb));
    int n = na;
    /* least significant chunk first, then reverse */
    while(n > 0) {
        bi_limb rem = bi_divmod_small(tmp, &n, tmp, n, power);
        const int fill = n > 0 ? k : 0; /* inner chunks keep their leading zeros */
        int wrote = 0;
        do {
            out[len++] = digits[rem % (bi_limb)base];
            rem /= (bi_limb)base;
            wrote++;
        } while(rem != 0 || wrote < fill);
    }
    free(tmp);
    for(int i = 0, j = len - 1; i < j; i++, j--) {
        const char c = out[i];
        out[i] = out[j];
        out[j] = c;
    }
    return len;
}

/* ---- hash --------------------------------------------------------------- */

uint64_t bi_hash61(const bi_limb* a, int na) {
    const uint64_t P = ((uint64_t)1 << 61) - 1;
    uint64_t h = 0;
    for(int i = na - 1; i >= 0; i--) {
        /* h = (h * 2^32 + limb) mod P, with h < 2^61: split h = hi * 2^29 + lo */
        const uint64_t hi = h >> 29, lo = h & (((uint64_t)1 << 29) - 1);
        /* h * 2^32 = hi * 2^61 + lo * 2^32 ≡ hi + lo * 2^32 (mod P) */
        uint64_t t = hi + (lo << 32);
        t = (t & P) + (t >> 61);
        t += a[i];
        t = (t & P) + (t >> 61);
        if(t >= P) t -= P;
        h = t;
    }
    return h;
}
