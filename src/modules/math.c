#include "tinypy/tinypy.h"
#include "tinypy/interpreter/intops.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/common/dmath.h"
#include "tinypy/interpreter/vm.h"

#define ONE_ARG_FUNC(name, func)                                                                   \
    static bool math_##name(int argc, py_Ref argv) {                                               \
        PY_CHECK_ARGC(1);                                                                          \
        double x;                                                                                  \
        if(!py_castfloat(py_arg(0), &x)) return false;                                             \
        py_newfloat(py_retval(), func(x));                                                         \
        return true;                                                                               \
    }

#define ONE_ARG_ROUND_FUNC(name, func)                                                             \
    static bool math_##name(int argc, py_Ref argv) {                                               \
        PY_CHECK_ARGC(1);                                                                          \
        if(tinypy_isinteger(py_arg(0))) {                                                          \
            py_assign(py_retval(), py_arg(0));                                                     \
            return true;                                                                          \
        }                                                                                         \
        double x;                                                                                  \
        if(!py_castfloat(py_arg(0), &x)) return false;                                             \
        double rounded = func(x);                                                                 \
        /* Keep integer results when representable; never cast NaN/Inf or an out-of-range value. */ \
        if(rounded >= -0x1p63 && rounded < 0x1p63)                                                 \
            py_newint(py_retval(), (py_i64)rounded);                                               \
        else                                                                                      \
            py_newfloat(py_retval(), rounded);                                                    \
        return true;                                                                               \
    }

#define ONE_ARG_BOOL_FUNC(name, func)                                                              \
    static bool math_##name(int argc, py_Ref argv) {                                               \
        PY_CHECK_ARGC(1);                                                                          \
        double x;                                                                                  \
        if(!py_castfloat(py_arg(0), &x)) return false;                                             \
        py_newbool(py_retval(), func(x));                                                          \
        return true;                                                                               \
    }

#define TWO_ARG_FUNC(name, func)                                                                   \
    static bool math_##name(int argc, py_Ref argv) {                                               \
        PY_CHECK_ARGC(2);                                                                          \
        double x, y;                                                                               \
        if(!py_castfloat(py_arg(0), &x)) return false;                                             \
        if(!py_castfloat(py_arg(1), &y)) return false;                                             \
        py_newfloat(py_retval(), func(x, y));                                                      \
        return true;                                                                               \
    }

ONE_ARG_ROUND_FUNC(ceil, dmath_ceil)
ONE_ARG_ROUND_FUNC(floor, dmath_floor)
ONE_ARG_ROUND_FUNC(trunc, dmath_trunc)
ONE_ARG_FUNC(fabs, dmath_fabs)

static bool math_fsum(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_list);
    py_Ref list = py_arg(0);
    double sum = 0;
    double c = 0;
    for(int i = 0; i < py_list_len(list); i++) {
        py_TValue item;
        tinypy_list_read(list, i, &item);
        double x;
        if(!py_castfloat(&item, &x)) return false;
        double y = x - c;
        double t = sum + y;
        c = (t - sum) - y;
        sum = t;
    }
    py_newfloat(py_retval(), sum);
    return true;
}

static bool math_gcd(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(0, tp_int);
    PY_CHECK_ARG_TYPE(1, tp_int);
    py_i64 a = py_toint(py_arg(0));
    py_i64 b = py_toint(py_arg(1));
    if(a < 0) a = -a;
    if(b < 0) b = -b;
    while(b != 0) {
        py_i64 t = b;
        b = a % b;
        a = t;
    }
    py_newint(py_retval(), a);
    return true;
}

/* hypot(*coordinates): the Euclidean norm, scaled by the largest magnitude. */
static bool math_hypot(int argc, py_Ref argv) {
    double largest = 0, sum = 0;
    for(int i = 0; i < argc; i++) {
        double x;
        if(!py_castfloat(py_arg(i), &x)) return false;
        x = dmath_fabs(x);
        if(x > largest) largest = x;
    }
    if(largest == 0 || largest - largest != 0) {
        py_newfloat(py_retval(), largest);
        return true;
    }
    for(int i = 0; i < argc; i++) {
        double x;
        if(!py_castfloat(py_arg(i), &x)) return false;
        x /= largest;
        sum += x * x;
    }
    py_newfloat(py_retval(), largest * dmath_sqrt(sum));
    return true;
}

static bool math_dist(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_TValue *p, *q;
    const int n = tinypy_arrayview(py_arg(0), &p), m = tinypy_arrayview(py_arg(1), &q);
    if(n < 0 || m < 0) return TypeError("dist() arguments must be sequences of coordinates");
    if(n != m) return ValueError("both points must have the same number of dimensions");
    double sum = 0;
    for(int i = 0; i < n; i++) {
        double a, b;
        if(!py_castfloat(&p[i], &a) || !py_castfloat(&q[i], &b)) return false;
        sum += (a - b) * (a - b);
    }
    py_newfloat(py_retval(), dmath_sqrt(sum));
    return true;
}

static double math__sinh(double x) {
    if(dmath_fabs(x) < 1e-4) return x + x * x * x / 6;
    return (dmath_exp(x) - dmath_exp(-x)) / 2;
}
static double math__cosh(double x) { return (dmath_exp(x) + dmath_exp(-x)) / 2; }
static double math__tanh(double x) {
    if(x > 20) return 1.0;
    if(x < -20) return -1.0;
    if(dmath_fabs(x) < 1e-4) return x - x * x * x / 3;
    const double a = dmath_exp(x), b = dmath_exp(-x);
    return (a - b) / (a + b);
}
static double math__asinh(double x) {
    const double a = dmath_fabs(x);
    const double r = a < 1e-4 ? a - a * a * a / 6 : dmath_log(a + dmath_sqrt(a * a + 1));
    return x < 0 ? -r : r;
}
static double math__acosh(double x) { return dmath_log(x + dmath_sqrt(x * x - 1)); }
static double math__atanh(double x) {
    if(dmath_fabs(x) < 1e-4) return x + x * x * x / 3;
    return 0.5 * dmath_log((1 + x) / (1 - x));
}
ONE_ARG_FUNC(sinh, math__sinh)
ONE_ARG_FUNC(cosh, math__cosh)
ONE_ARG_FUNC(tanh, math__tanh)
ONE_ARG_FUNC(asinh, math__asinh)
ONE_ARG_FUNC(acosh, math__acosh)
ONE_ARG_FUNC(atanh, math__atanh)

/* prod(iterable, start=1) */
static bool math_prod(int argc, py_Ref argv) {
    if(argc != 1 && argc != 2) return TypeError("prod() takes 1 or 2 arguments (%d given)", argc);
    py_StackRef product = py_pushtmp();
    if(argc == 2) *product = *py_arg(1);
    else py_newint(product, 1);
    if(!py_iter(py_arg(0))) return false;
    py_StackRef iterator = py_pushtmp();
    *iterator = *py_retval();
    while(true) {
        int status = py_next(iterator);
        if(status < 0) return false;
        if(status == 0) break;
        py_StackRef item = py_pushtmp();
        *item = *py_retval();
        bool ok = py_binarymul(product, item);
        py_pop();
        if(!ok) return false;
        *product = *py_retval();
    }
    py_assign(py_retval(), product);
    py_shrink(2);
    return true;
}

/* n * (n - 1) * ... over `count` factors, divided by i at each step when
 * `divide` (the binomial coefficient): exact, of any size. */
static bool math_falling(py_i64 n, py_i64 count, bool divide) {
    py_StackRef result = py_pushtmp();
    py_newint(result, 1);
    py_StackRef factor = py_pushtmp();
    for(py_i64 i = 1; i <= count; i++) {
        py_newint(factor, n - count + i);
        if(!py_binarymul(result, factor)) return false;
        *result = *py_retval();
        if(divide) {
            py_newint(factor, i);
            if(!py_binaryfloordiv(result, factor)) return false;
            *result = *py_retval();
        }
    }
    py_assign(py_retval(), result);
    py_shrink(2);
    return true;
}

static bool math_comb(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(0, tp_int);
    PY_CHECK_ARG_TYPE(1, tp_int);
    py_i64 n = py_toint(py_arg(0)), k = py_toint(py_arg(1));
    if(n < 0 || k < 0) return ValueError("n and k must be non-negative integers");
    if(k > n) {
        py_newint(py_retval(), 0);
        return true;
    }
    if(k > n - k) k = n - k;
    return math_falling(n, k, true);
}

static bool math_perm(int argc, py_Ref argv) {
    if(argc != 1 && argc != 2) return TypeError("perm() takes 1 or 2 arguments (%d given)", argc);
    PY_CHECK_ARG_TYPE(0, tp_int);
    py_i64 n = py_toint(py_arg(0)), k = n;
    if(argc == 2 && !py_isnone(py_arg(1))) {
        PY_CHECK_ARG_TYPE(1, tp_int);
        k = py_toint(py_arg(1));
    }
    if(n < 0 || k < 0) return ValueError("n and k must be non-negative integers");
    if(k > n) {
        py_newint(py_retval(), 0);
        return true;
    }
    return math_falling(n, k, false);
}

static bool math_isqrt(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_int);
    const py_i64 n = py_toint(py_arg(0));
    if(n < 0) return ValueError("isqrt() argument must be nonnegative");
    py_i64 root = (py_i64)dmath_sqrt((double)n);
    while(root > 0 && root > n / root) root--;
    while((root + 1) <= n / (root + 1)) root++;
    py_newint(py_retval(), root);
    return true;
}

static bool math_lcm(int argc, py_Ref argv) {
    py_i64 result = 1;
    for(int i = 0; i < argc; i++) {
        PY_CHECK_ARG_TYPE(i, tp_int);
        py_i64 a = result, b = py_toint(py_arg(i));
        if(b < 0) b = -b;
        if(b == 0) {
            py_newint(py_retval(), 0);
            return true;
        }
        py_i64 x = a, y = b;
        while(y != 0) {
            py_i64 t = y;
            y = x % y;
            x = t;
        }
        if(a / x > INT64_MAX / b) return OverflowError("lcm() result does not fit in 64 bits");
        result = a / x * b;
    }
    py_newint(py_retval(), result);
    return true;
}

ONE_ARG_BOOL_FUNC(isfinite, dmath_isfinite)
ONE_ARG_BOOL_FUNC(isinf, dmath_isinf)
ONE_ARG_BOOL_FUNC(isnan, dmath_isnan)

static bool math_isclose(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    double a, b;
    if(!py_castfloat(py_arg(0), &a)) return false;
    if(!py_castfloat(py_arg(1), &b)) return false;
    py_newbool(py_retval(), dmath_fabs(a - b) < 1e-9);
    return true;
}

// Overflow deliberately returns signed infinity instead of raising an exception.
ONE_ARG_FUNC(exp, dmath_exp)

static bool math_log(int argc, py_Ref argv) {
    if(argc != 1 && argc != 2) return TypeError("log() takes 1 or 2 arguments");
    double x;
    if(!py_castfloat(py_arg(0), &x)) return false;
    if(argc == 1) {
        py_newfloat(py_retval(), dmath_log(x));
    } else {
        double base;
        if(!py_castfloat(py_arg(1), &base)) return false;
        py_newfloat(py_retval(), dmath_log_base(x, base));
    }
    return true;
}

ONE_ARG_FUNC(log2, dmath_log2)
ONE_ARG_FUNC(log10, dmath_log10)
TWO_ARG_FUNC(pow, dmath_pow)
ONE_ARG_FUNC(sqrt, dmath_sqrt)
ONE_ARG_FUNC(cbrt, dmath_cbrt)

ONE_ARG_FUNC(acos, dmath_acos)
ONE_ARG_FUNC(asin, dmath_asin)
ONE_ARG_FUNC(atan, dmath_atan)

ONE_ARG_FUNC(cos, dmath_cos)
ONE_ARG_FUNC(sin, dmath_sin)
ONE_ARG_FUNC(tan, dmath_tan)

TWO_ARG_FUNC(atan2, dmath_atan2)

static bool math_degrees(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    double x;
    if(!py_castfloat(py_arg(0), &x)) return false;
    py_newfloat(py_retval(), x * DMATH_RAD2DEG);
    return true;
}

static bool math_radians(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    double x;
    if(!py_castfloat(py_arg(0), &x)) return false;
    py_newfloat(py_retval(), x * DMATH_DEG2RAD);
    return true;
}

TWO_ARG_FUNC(copysign, dmath_copysign)
TWO_ARG_FUNC(fmod, dmath_fmod)

static bool math_modf(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    double x;
    if(!py_castfloat(py_arg(0), &x)) return false;
    double i;
    double f = dmath_modf(x, &i);
    py_Ref p = py_newtuple(py_retval(), 2);
    py_newfloat(&p[0], f);
    py_newfloat(&p[1], i);
    return true;
}

static bool math_factorial(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_int);
    py_i64 n = py_toint(py_arg(0));
    if(n < 0) return ValueError("factorial() not defined for negative values");
    py_i64 r = 1;
    for(py_i64 i = 2; i <= n; i++)
        r *= i;
    py_newint(py_retval(), r);
    return true;
}

void tinypy__add_module_math() {
    py_Ref mod = py_newmodule("math");

    py_newfloat(py_emplacedict(mod, py_name("pi")), DMATH_PI);
    py_newfloat(py_emplacedict(mod, py_name("e")), DMATH_E);
    py_newfloat(py_emplacedict(mod, py_name("inf")), DMATH_INFINITY);
    py_newfloat(py_emplacedict(mod, py_name("nan")), DMATH_NAN);

    py_bindfunc(mod, "ceil", math_ceil);
    py_bindfunc(mod, "fabs", math_fabs);
    py_bindfunc(mod, "floor", math_floor);
    py_bindfunc(mod, "trunc", math_trunc);

    py_bindfunc(mod, "fsum", math_fsum);
    py_bindfunc(mod, "gcd", math_gcd);

    py_bindfunc(mod, "isfinite", math_isfinite);
    py_bindfunc(mod, "isinf", math_isinf);
    py_bindfunc(mod, "isnan", math_isnan);
    py_bindfunc(mod, "isclose", math_isclose);

    py_bindfunc(mod, "exp", math_exp);
    py_bindfunc(mod, "log", math_log);
    py_bindfunc(mod, "log2", math_log2);
    py_bindfunc(mod, "log10", math_log10);

    py_bindfunc(mod, "pow", math_pow);
    py_bindfunc(mod, "sqrt", math_sqrt);
    py_bindfunc(mod, "cbrt", math_cbrt);

    py_bindfunc(mod, "acos", math_acos);
    py_bindfunc(mod, "asin", math_asin);
    py_bindfunc(mod, "atan", math_atan);

    py_bindfunc(mod, "cos", math_cos);
    py_bindfunc(mod, "sin", math_sin);
    py_bindfunc(mod, "tan", math_tan);

    py_bindfunc(mod, "atan2", math_atan2);

    py_bindfunc(mod, "degrees", math_degrees);
    py_bindfunc(mod, "radians", math_radians);

    py_bindfunc(mod, "fmod", math_fmod);
    py_bindfunc(mod, "modf", math_modf);
    py_bindfunc(mod, "copysign", math_copysign);
    py_bindfunc(mod, "factorial", math_factorial);

    py_bindfunc(mod, "hypot", math_hypot);
    py_bindfunc(mod, "dist", math_dist);
    py_bindfunc(mod, "sinh", math_sinh);
    py_bindfunc(mod, "cosh", math_cosh);
    py_bindfunc(mod, "tanh", math_tanh);
    py_bindfunc(mod, "asinh", math_asinh);
    py_bindfunc(mod, "acosh", math_acosh);
    py_bindfunc(mod, "atanh", math_atanh);
    py_bind(mod, "prod(iterable, start=1)", math_prod);
    py_bindfunc(mod, "comb", math_comb);
    py_bindfunc(mod, "perm", math_perm);
    py_bindfunc(mod, "isqrt", math_isqrt);
    py_bindfunc(mod, "lcm", math_lcm);
    py_newfloat(py_emplacedict(mod, py_name("tau")), 6.283185307179586);
}

#undef ONE_ARG_FUNC
#undef ONE_ARG_BOOL_FUNC
#undef ONE_ARG_ROUND_FUNC
#undef TWO_ARG_FUNC
