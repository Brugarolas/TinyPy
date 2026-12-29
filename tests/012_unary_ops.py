"""-x, +x and ~x: the interpreter takes exact numbers in line
(VM::reg_numeric_unary); everything else goes through the operand type's
method, or CPython's TypeError. Every case runs cold (the interpreter) and hot
(a loop a JIT compiles)."""
import gc
import math

TINYPY = hasattr(gc, 'setup_debug_callback')
INT64_MIN = -9223372036854775807 - 1
INT64_MAX = 9223372036854775807


def neg(x):
    return -x


def inv(x):
    return ~x


def pos(x):
    return +x


def neg_in_place(x):
    x = -x
    return x


def both_ways(f, x, key=None):
    """f(x) cold, then hot: both must agree (by `key` of the result, if given)."""
    first = f(x)
    for i in range(300):
        again = f(x)
    a, b = (first, again) if key is None else (key(first), key(again))
    assert type(again) is type(first) and (a == b or (a != a and b != b)), (x, first, again)
    return first


def raises(f, x, kind, message):
    for i in range(300):
        try:
            f(x)
            assert False, (x, 'no exception')
        except kind as e:
            assert str(e) == message, (str(e), message)


def sign(x):
    return math.copysign(1.0, x)


# int: in line, but for INT64_MIN, whose negation needs more than 64 bits.
for x in [0, 1, -1, 7, -7, INT64_MAX, -INT64_MAX]:
    assert both_ways(neg, x) == 0 - x
    assert both_ways(neg_in_place, x) == 0 - x
assert both_ways(neg, INT64_MIN) == 9223372036854775808
assert both_ways(neg, INT64_MIN) - 1 == INT64_MAX
assert both_ways(neg_in_place, INT64_MIN) == 9223372036854775808
assert both_ways(neg, both_ways(neg, INT64_MIN)) == INT64_MIN
assert int.__neg__(INT64_MIN) == 9223372036854775808
assert type(neg(5)) is int and type(neg(INT64_MIN)) is int

# float: -x, not 0.0 - x (the sign of zero), nan stays nan.
assert sign(both_ways(neg, 0.0)) == -1.0
assert sign(both_ways(neg, -0.0)) == 1.0
assert sign(both_ways(neg_in_place, 0.0)) == -1.0
assert both_ways(neg, 1.5) == -1.5
assert both_ways(neg, float('inf')) == -float('inf')
assert both_ways(neg, -float('inf')) == float('inf')
assert both_ways(neg, 5e-324) == -5e-324
nan = float('nan')
assert math.isnan(both_ways(neg, nan))
assert sign(neg(nan)) == -sign(nan) and sign(neg(neg(nan))) == sign(nan)
assert type(neg(2.5)) is float

# Literals: a negated number is folded; anything else is negated when it runs.
assert - -3 == 3 and -(-3) == 3 and -(-(-3)) == -3 and - - -3 == -3
assert - -2.5 == 2.5 and sign(- -0.0) == 1.0 and sign(-0.0) == -1.0
assert - - 9223372036854775807 == INT64_MAX and -(-9223372036854775808) == 9223372036854775808
try:
    -'abc'
    assert False
except TypeError as e:
    assert str(e) == "bad operand type for unary -: 'str'"

# ~x
for x in [0, -1, 1, 5, INT64_MAX, INT64_MIN]:
    assert both_ways(inv, x) == -x - 1
assert both_ways(inv, INT64_MIN) == INT64_MAX and both_ways(inv, INT64_MAX) == INT64_MIN

# What has no __neg__ / __invert__: CPython's TypeError, cold and hot.
raises(neg, 'text', TypeError, "bad operand type for unary -: 'str'")
raises(neg, None, TypeError, "bad operand type for unary -: 'NoneType'")
raises(neg, [], TypeError, "bad operand type for unary -: 'list'")
raises(inv, 1.5, TypeError, "bad operand type for unary ~: 'float'")
raises(inv, 'text', TypeError, "bad operand type for unary ~: 'str'")

# bool: CPython's is an int; TinyPy's is not, so it has no arithmetic.
if TINYPY:
    raises(neg, True, TypeError, "bad operand type for unary -: 'bool'")
    raises(neg, False, TypeError, "bad operand type for unary -: 'bool'")
    raises(inv, True, TypeError, "bad operand type for unary ~: 'bool'")
else:
    assert both_ways(neg, True) == -1 and both_ways(neg, False) == 0


# A class with its own __neg__, a class that inherits it, one that overrides it.
events = []


class Number:
    def __init__(self, v):
        self.v = v

    def __neg__(self):
        events.append('neg')
        return Number(-self.v)

    def __invert__(self):
        return 'inverted %d' % self.v


class Derived(Number):
    pass


class Override(Number):
    def __neg__(self):
        return 'override'


class Failing:
    def __neg__(self):
        raise ValueError('negation failed')


assert both_ways(neg, Number(4), lambda n: n.v).v == -4
assert events.count('neg') == 301
assert both_ways(neg, Derived(5), lambda n: n.v).v == -5 and type(neg(Derived(5))) is Number
assert both_ways(neg, Override(6)) == 'override'
assert both_ways(inv, Derived(7)) == 'inverted 7'
for i in range(300):
    try:
        neg(Failing())
        assert False
    except ValueError as e:
        assert str(e) == 'negation failed'


# The type's method, not the instance's; given to the class later, taken away.
class Later:
    pass


thing = Later()
thing.__neg__ = lambda: 'instance'
raises(neg, thing, TypeError, "bad operand type for unary -: 'Later'")
Later.__neg__ = lambda self: 'class'
assert both_ways(neg, thing) == 'class'
del Later.__neg__
raises(neg, thing, TypeError, "bad operand type for unary -: 'Later'")

# A subclass of int (CPython; TinyPy's int has none): its own __neg__, or int's.
try:
    class Small(int):
        def __neg__(self):
            return 'small'

    class Plain(int):
        pass
except TypeError:
    Small = Plain = None
if Small is not None:
    assert both_ways(neg, Small(3)) == 'small'
    assert both_ways(neg, Plain(3)) == -3 and type(neg(Plain(3))) is int

# TinyPy lets a program replace a builtin's methods: -x calls the new one.
if TINYPY:
    original_int, original_float = int.__neg__, float.__neg__
    int.__neg__ = lambda self: 'int patched'
    assert both_ways(neg, 8) == 'int patched' and neg(INT64_MIN) == 'int patched'
    assert both_ways(neg, 1.5) == -1.5
    float.__neg__ = lambda self: 'float patched'
    assert both_ways(neg, 1.5) == 'float patched'
    int.__neg__ = original_int
    assert both_ways(neg, 8) == -8 and both_ways(neg, 1.5) == 'float patched'
    float.__neg__ = original_float
    assert both_ways(neg, 8) == -8 and both_ways(neg, 1.5) == -1.5
    assert sign(both_ways(neg, 0.0)) == -1.0

# +x: a number is itself (its sign too), anything else its type's __pos__.
for x in [0, 1, -1, INT64_MAX, INT64_MIN, 2 ** 70, -2 ** 70]:
    assert both_ways(pos, x) == x and type(pos(x)) is int
for x in [0.0, 1.5, -2.5, float('inf'), -float('inf'), 5e-324]:
    assert both_ways(pos, x) == x and type(pos(x)) is float
assert sign(both_ways(pos, -0.0)) == -1.0 and sign(both_ways(pos, 0.0)) == 1.0
assert math.isnan(both_ways(pos, nan)) and sign(pos(-nan)) == -sign(nan)
assert (7).__pos__() == 7 and (2.5).__pos__() == 2.5 and int.__pos__(4) == 4
assert both_ways(pos, 1 + 2j) == 1 + 2j and type(pos(1 + 2j)) is type(1 + 2j) and -(1 + 2j) == -1 - 2j
# Literals and precedence: `+5` is 5; unary + binds as unary -.
assert +5 == 5 and +-5 == -5 and -+5 == -5 and + +5 == 5 and - - +5 == 5 and +2.5 == 2.5
assert +(-9223372036854775808) == INT64_MIN and +9223372036854775808 == 2 ** 63
assert +2 ** 2 == 4 and -2 ** 2 == -4 and 2 * +3 == 6 and 2 - +3 == -1 and 2++3 == 5 and 2-+3 == -1
assert [+3, +(-2.5)] == [3, -2.5] and (lambda v: +v)(4) == 4 and sign(+-0.0) == -1.0
plain = 3
plain = +plain
assert plain == 3
assert eval('+-2') == -2
exec('plus_result = +7')
assert plus_result == 7
try:
    +'abc'
    assert False
except TypeError as e:
    assert str(e) == "bad operand type for unary +: 'str'"
raises(pos, 'text', TypeError, "bad operand type for unary +: 'str'")
raises(pos, None, TypeError, "bad operand type for unary +: 'NoneType'")
raises(pos, [1], TypeError, "bad operand type for unary +: 'list'")
raises(pos, thing, TypeError, "bad operand type for unary +: 'Later'")
if TINYPY:
    raises(pos, True, TypeError, "bad operand type for unary +: 'bool'")
else:
    assert both_ways(pos, True) == 1 and type(pos(True)) is int


class Positive:
    def __pos__(self):
        return 'positive'


class InheritsPositive(Positive):
    pass


assert both_ways(pos, Positive()) == 'positive' and both_ways(pos, InheritsPositive()) == 'positive'
for i in range(300):
    try:
        pos(Number(1))
        assert False
    except TypeError as e:
        assert str(e) == "bad operand type for unary +: 'Number'"
Number.__pos__ = lambda self: 'given later'
assert both_ways(pos, Number(1)) == 'given later'
del Number.__pos__
raises(pos, Number(1), TypeError, "bad operand type for unary +: 'Number'")

if TINYPY:
    # A replaced int.__pos__ is called; -x of an int is still right meanwhile.
    original_pos = int.__pos__
    int.__pos__ = lambda self: 'pos patched'
    assert both_ways(pos, 8) == 'pos patched' and both_ways(pos, 1.5) == 1.5
    assert both_ways(neg, 8) == -8
    int.__pos__ = original_pos
    assert both_ways(pos, 8) == 8

    # +x through a compiled module (.pyc): the opcode survives serialization.
    try:
        import os
        import sys
    except ImportError:
        os = None
    if os is not None and sys.executable:
        src, out = 'unary_plus_012.py', 'unary_plus_012c.pyc'
        with open(src, 'w') as f:
            f.write('def plus(x):\n    return +x\nVALUE = +-3\n')
        try:
            assert os.system('"' + sys.executable + '" --compile ' + src + ' ' + out) == 0
            import unary_plus_012c
            assert unary_plus_012c.VALUE == -3 and unary_plus_012c.plus(2.5) == 2.5
            assert unary_plus_012c.plus(Positive()) == 'positive'
        finally:
            for name in (src, out):
                if os.path.exists(name):
                    os.remove(name)

print('ok')
