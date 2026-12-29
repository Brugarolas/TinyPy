# Arbitrary-precision ints: promotion on int64 overflow, bigint arithmetic, conversions.
# Expected values computed with CPython 3.
import math

assert repr(9223372036854775808) == '9223372036854775808', repr(9223372036854775808)
assert repr(-9223372036854775808) == '-9223372036854775808', repr(-9223372036854775808)
assert repr(type(-9223372036854775808) is int) == 'True', repr(type(-9223372036854775808) is int)
assert repr(0xffffffffffffffff) == '18446744073709551615', repr(0xffffffffffffffff)
assert repr(0b11111111111111111111111111111111111111111111111111111111111111111) == '36893488147419103231', repr(0b11111111111111111111111111111111111111111111111111111111111111111)
assert repr(0o7777777777777777777777) == '73786976294838206463', repr(0o7777777777777777777777)
assert repr(9223372036854775807 + 1) == '9223372036854775808', repr(9223372036854775807 + 1)
assert repr(-9223372036854775807 - 2) == '-9223372036854775809', repr(-9223372036854775807 - 2)
assert repr(9223372036854775807 * 2) == '18446744073709551614', repr(9223372036854775807 * 2)
assert repr((-9223372036854775807 - 1) * -1) == '9223372036854775808', repr((-9223372036854775807 - 1) * -1)
assert repr(-(-9223372036854775807 - 1)) == '9223372036854775808', repr(-(-9223372036854775807 - 1))
assert repr(abs(-9223372036854775807 - 1)) == '9223372036854775808', repr(abs(-9223372036854775807 - 1))
assert repr((-9223372036854775807 - 1) // -1) == '9223372036854775808', repr((-9223372036854775807 - 1) // -1)
assert repr((-9223372036854775807 - 1) % -1) == '0', repr((-9223372036854775807 - 1) % -1)
assert repr(divmod(-9223372036854775807 - 1, -1)) == '(9223372036854775808, 0)', repr(divmod(-9223372036854775807 - 1, -1))
assert repr(4611686018427387904 * 2) == '9223372036854775808', repr(4611686018427387904 * 2)
assert repr(4611686018427387904 + 4611686018427387904) == '9223372036854775808', repr(4611686018427387904 + 4611686018427387904)
assert repr(1 << 63) == '9223372036854775808', repr(1 << 63)
assert repr(1 << 64) == '18446744073709551616', repr(1 << 64)
assert repr(-1 << 64) == '-18446744073709551616', repr(-1 << 64)
assert repr(3 << 62) == '13835058055282163712', repr(3 << 62)
assert repr(3 << 61) == '6917529027641081856', repr(3 << 61)
assert repr((1 << 100) >> 37) == '9223372036854775808', repr((1 << 100) >> 37)
assert repr(-(1 << 100) >> 37) == '-9223372036854775808', repr(-(1 << 100) >> 37)
assert repr((1 << 64) >> 64) == '1', repr((1 << 64) >> 64)
assert repr(-5 >> 100) == '-1', repr(-5 >> 100)
assert repr(5 >> 100) == '0', repr(5 >> 100)
assert repr((1 << 200) >> 199) == '2', repr((1 << 200) >> 199)
assert repr((1 << 70) & -(1 << 35)) == '1180591620717411303424', repr((1 << 70) & -(1 << 35))
assert repr((1 << 70) | -1) == '-1', repr((1 << 70) | -1)
assert repr(~(1 << 70)) == '-1180591620717411303425', repr(~(1 << 70))
assert repr(~-(1 << 70)) == '1180591620717411303423', repr(~-(1 << 70))
assert repr(-(1 << 70) ^ (1 << 69)) == '-590295810358705651712', repr(-(1 << 70) ^ (1 << 69))
assert repr((1 << 70) ^ (1 << 70)) == '0', repr((1 << 70) ^ (1 << 70))
assert repr(-(1 << 70) & -(1 << 65)) == '-1180591620717411303424', repr(-(1 << 70) & -(1 << 65))
assert repr((2**80 - 1) & (2**70 + 5)) == '1180591620717411303429', repr((2**80 - 1) & (2**70 + 5))
assert repr(2**64 > 2**63) == 'True', repr(2**64 > 2**63)
assert repr(-(2**64) < -(2**63)) == 'True', repr(-(2**64) < -(2**63))
assert repr(2**64 > 5) == 'True', repr(2**64 > 5)
assert repr(-(2**64) < 5) == 'True', repr(-(2**64) < 5)
assert repr(2**64 == 2.0**64) == 'True', repr(2**64 == 2.0**64)
assert repr(2**64 + 1 == 2.0**64) == 'False', repr(2**64 + 1 == 2.0**64)
assert repr(2**64 + 1 > 2.0**64) == 'True', repr(2**64 + 1 > 2.0**64)
assert repr(2.0**64 < 2**64 + 1) == 'True', repr(2.0**64 < 2**64 + 1)
assert repr(2**64 < float('inf')) == 'True', repr(2**64 < float('inf'))
assert repr(-(2**64) > -float('inf')) == 'True', repr(-(2**64) > -float('inf'))
assert repr(2**64 == float('nan')) == 'False', repr(2**64 == float('nan'))
assert repr(2**64 != float('nan')) == 'True', repr(2**64 != float('nan'))
assert repr(2**64 < float('nan')) == 'False', repr(2**64 < float('nan'))
assert repr(sorted([2**70, -(2**70), 0, 5, 2.5, -(2**63), 2**63])) == '[-1180591620717411303424, -9223372036854775808, 0, 2.5, 5, 9223372036854775808, 1180591620717411303424]', repr(sorted([2**70, -(2**70), 0, 5, 2.5, -(2**63), 2**63]))
assert repr(min(2**70, 3, -(2**70))) == '-1180591620717411303424', repr(min(2**70, 3, -(2**70)))
assert repr(max(2**70, 3, 2.0**71)) == '2.3611832414348226e+21', repr(max(2**70, 3, 2.0**71))
assert repr(2**64) == '18446744073709551616', repr(2**64)
assert repr(7**30) == '22539340290692258087863249', repr(7**30)
assert repr((-3)**41) == '-36472996377170786403', repr((-3)**41)
assert repr((-3)**40) == '12157665459056928801', repr((-3)**40)
assert repr(2**0) == '1', repr(2**0)
assert repr(0**5) == '0', repr(0**5)
assert repr((2**64)**0) == '1', repr((2**64)**0)
assert repr(2**-1) == '0.5', repr(2**-1)
assert repr((2**70)**-1) == '8.470329472543003e-22', repr((2**70)**-1)
assert repr((-2)**63) == '-9223372036854775808', repr((-2)**63)
assert repr((-2)**64) == '18446744073709551616', repr((-2)**64)
assert repr(10**20 // 10**19) == '10', repr(10**20 // 10**19)
assert repr(10**40 % 7) == '4', repr(10**40 % 7)
assert repr((2**200) // (2**100 + 1)) == '1267650600228229401496703205375', repr((2**200) // (2**100 + 1))
assert repr((2**200) % (2**100 + 1)) == '1', repr((2**200) % (2**100 + 1))
assert repr(divmod(-(2**70), 3)) == '(-393530540239137101142, 2)', repr(divmod(-(2**70), 3))
assert repr(divmod(2**70, -3)) == '(-393530540239137101142, -2)', repr(divmod(2**70, -3))
assert repr(-(2**70) % 3) == '2', repr(-(2**70) % 3)
assert repr((2**70) % -3) == '-2', repr((2**70) % -3)
assert repr(-(2**70) // 3) == '-393530540239137101142', repr(-(2**70) // 3)
assert repr((2**70) // -3) == '-393530540239137101142', repr((2**70) // -3)
assert repr((2**70) // (2**70)) == '1', repr((2**70) // (2**70))
assert repr((2**70) % (2**70)) == '0', repr((2**70) % (2**70))
assert repr((-(2**70)) // (-(2**70))) == '1', repr((-(2**70)) // (-(2**70)))
assert repr((2**70) + (-1)) == '1180591620717411303423', repr((2**70) + (-1))
assert repr((2**70) - (2**70)) == '0', repr((2**70) - (2**70))
assert repr(type((2**70) - (2**70)) is int) == 'True', repr(type((2**70) - (2**70)) is int)
assert repr((2**64) * 0) == '0', repr((2**64) * 0)
assert repr((2**63) - 1) == '9223372036854775807', repr((2**63) - 1)
assert repr(type((2**63) - 1) is int) == 'True', repr(type((2**63) - 1) is int)
assert repr((2**63) - 1 == 9223372036854775807) == 'True', repr((2**63) - 1 == 9223372036854775807)
assert repr(int('12345678901234567890123')) == '12345678901234567890123', repr(int('12345678901234567890123'))
assert repr(int('-0x1ffffffffffffffff', 16)) == '-36893488147419103231', repr(int('-0x1ffffffffffffffff', 16))
assert repr(int('0x1ffffffffffffffff', 0)) == '36893488147419103231', repr(int('0x1ffffffffffffffff', 0))
assert repr(int(' -123_456_789_012_345_678_901 ')) == '-123456789012345678901', repr(int(' -123_456_789_012_345_678_901 '))
assert repr(int('9223372036854775808')) == '9223372036854775808', repr(int('9223372036854775808'))
assert repr(int('-9223372036854775809')) == '-9223372036854775809', repr(int('-9223372036854775809'))
assert repr(int('zz', 36)) == '1295', repr(int('zz', 36))
assert repr(int('1' * 40, 2)) == '1099511627775', repr(int('1' * 40, 2))
assert repr(int(1e20)) == '100000000000000000000', repr(int(1e20))
assert repr(int(-1e30)) == '-1000000000000000019884624838656', repr(int(-1e30))
assert repr(int(2.0**63)) == '9223372036854775808', repr(int(2.0**63))
assert repr(int(-2.0**63)) == '-9223372036854775808', repr(int(-2.0**63))
assert repr(type(int(-2.0**63)) is int) == 'True', repr(type(int(-2.0**63)) is int)
assert repr(int(1.5e19)) == '15000000000000000000', repr(int(1.5e19))
assert repr(float(2**70)) == '1.1805916207174113e+21', repr(float(2**70))
assert repr(float(-(2**70))) == '-1.1805916207174113e+21', repr(float(-(2**70)))
assert repr(float(2**63)) == '9.223372036854776e+18', repr(float(2**63))
assert repr(float(2**53 + 1)) == '9007199254740992.0', repr(float(2**53 + 1))
assert repr(float(2**64 - 1)) == '1.8446744073709552e+19', repr(float(2**64 - 1))
try:
    float((2**1023) * 2 - 1)
    assert False, 'expected OverflowError'
except OverflowError:
    pass
assert repr(float(2**1023 + 2**970)) == '8.98846567431158e+307', repr(float(2**1023 + 2**970))
assert repr(hash(2**70) == hash(2.0**70)) == 'True', repr(hash(2**70) == hash(2.0**70))
assert repr(hash(-(2**70)) == hash(-(2.0**70))) == 'True', repr(hash(-(2**70)) == hash(-(2.0**70)))
assert repr(hash(2**70) == hash(2**70 + 0)) == 'True', repr(hash(2**70) == hash(2**70 + 0))
assert repr(hash(2**63) != hash(2**63 - 1)) == 'True', repr(hash(2**63) != hash(2**63 - 1))
assert repr({2**70: 'a', 2.0**70: 'b'}) == "{1180591620717411303424: 'b'}", repr({2**70: 'a', 2.0**70: 'b'})
assert repr({2**63: 1}.get(9223372036854775808)) == '1', repr({2**63: 1}.get(9223372036854775808))
assert repr(2**70 in {2**70}) == 'True', repr(2**70 in {2**70})
assert repr(2**70 in [2**70, 1]) == 'True', repr(2**70 in [2**70, 1])
assert repr([1, 2**70].index(2**70)) == '1', repr([1, 2**70].index(2**70))
assert repr(str(2**70)) == "'1180591620717411303424'", repr(str(2**70))
assert repr(repr(-(2**70))) == "'-1180591620717411303424'", repr(repr(-(2**70)))
assert repr(f'{2**70}') == "'1180591620717411303424'", repr(f'{2**70}')
assert repr(f'{2**70:d}') == "'1180591620717411303424'", repr(f'{2**70:d}')
assert repr('%d' % (2**70)) == "'1180591620717411303424'", repr('%d' % (2**70))
assert repr('%s' % (-(2**70))) == "'-1180591620717411303424'", repr('%s' % (-(2**70)))
assert repr(f'{-(2**70):30d}|') == "'       -1180591620717411303424|'", repr(f'{-(2**70):30d}|')
assert repr(hex(2**70)) == "'0x400000000000000000'", repr(hex(2**70))
assert repr(hex(-(2**65))) == "'-0x20000000000000000'", repr(hex(-(2**65)))
assert repr(bin(2**65 + 1)) == "'0b100000000000000000000000000000000000000000000000000000000000000001'", repr(bin(2**65 + 1))
assert repr(bin(-(2**65))) == "'-0b100000000000000000000000000000000000000000000000000000000000000000'", repr(bin(-(2**65)))
assert repr((2**100).bit_length()) == '101', repr((2**100).bit_length())
assert repr((2**100 - 1).bit_length()) == '100', repr((2**100 - 1).bit_length())
assert repr((-(2**100)).bit_length()) == '101', repr((-(2**100)).bit_length())
assert repr((2**63).bit_length()) == '64', repr((2**63).bit_length())
assert repr(type(2**70) is int) == 'True', repr(type(2**70) is int)
assert repr(isinstance(2**70, int)) == 'True', repr(isinstance(2**70, int))
assert repr(isinstance(2**70, float)) == 'False', repr(isinstance(2**70, float))
assert repr(bool(2**70)) == 'True', repr(bool(2**70))
assert repr(bool(-(2**70))) == 'True', repr(bool(-(2**70)))
assert repr(not 2**70) == 'False', repr(not 2**70)
assert repr(2**70 and 'yes') == "'yes'", repr(2**70 and 'yes')
assert repr(round(2**70)) == '1180591620717411303424', repr(round(2**70))
assert repr(round(2**70, 2)) == '1180591620717411303424', repr(round(2**70, 2))
assert repr(round(1e19)) == '10000000000000000000', repr(round(1e19))
assert repr(round(9.3e18)) == '9300000000000000000', repr(round(9.3e18))
assert repr(abs(-(2**70))) == '1180591620717411303424', repr(abs(-(2**70)))
assert repr(-(2**70)) == '-1180591620717411303424', repr(-(2**70))
assert repr(True + 2**63) == '9223372036854775809', repr(True + 2**63)
assert repr(2**63 + True) == '9223372036854775809', repr(2**63 + True)
assert repr(True * 2**63) == '9223372036854775808', repr(True * 2**63)
assert repr(2**63 - False) == '9223372036854775808', repr(2**63 - False)
assert repr(2**63 == True) == 'False', repr(2**63 == True)
assert repr(sum([2**63, 2**63, 1])) == '18446744073709551617', repr(sum([2**63, 2**63, 1]))
assert repr(sum([9223372036854775807, 1])) == '9223372036854775808', repr(sum([9223372036854775807, 1]))
assert repr(sum([1, 9223372036854775807])) == '9223372036854775808', repr(sum([1, 9223372036854775807]))
assert repr(1.5 + 2**64) == '1.8446744073709552e+19', repr(1.5 + 2**64)
assert repr(2**64 + 1.5) == '1.8446744073709552e+19', repr(2**64 + 1.5)
assert repr(2**64 * 0.5) == '9.223372036854776e+18', repr(2**64 * 0.5)
assert repr(2**64 / 2**60) == '16.0', repr(2**64 / 2**60)
assert repr((2**64) / 2) == '9.223372036854776e+18', repr((2**64) / 2)
assert repr((2**64) // 2.0) == '9.223372036854776e+18', repr((2**64) // 2.0)
assert repr((2**64) % 3.0) == '1.0', repr((2**64) % 3.0)
assert repr(2.0 ** 64 == 1 << 64) == 'True', repr(2.0 ** 64 == 1 << 64)
try:
    float(2**1024)
    assert False, 'expected OverflowError'
except OverflowError:
    pass
try:
    int(float('inf'))
    assert False, 'expected OverflowError'
except OverflowError:
    pass
try:
    int(float('nan'))
    assert False, 'expected ValueError'
except ValueError:
    pass
try:
    1 << -1
    assert False, 'expected ValueError'
except ValueError:
    pass
try:
    (1 << 70) >> -1
    assert False, 'expected ValueError'
except ValueError:
    pass
try:
    (1 << 70) << -3
    assert False, 'expected ValueError'
except ValueError:
    pass
try:
    (2**70) // 0
    assert False, 'expected ZeroDivisionError'
except ZeroDivisionError:
    pass
try:
    (2**70) % 0
    assert False, 'expected ZeroDivisionError'
except ZeroDivisionError:
    pass
try:
    divmod(2**70, 0)
    assert False, 'expected ZeroDivisionError'
except ZeroDivisionError:
    pass
try:
    1.5 + 2**1100
    assert False, 'expected OverflowError'
except OverflowError:
    pass
try:
    int('12_', 10)
    assert False, 'expected ValueError'
except ValueError:
    pass
try:
    int('_12')
    assert False, 'expected ValueError'
except ValueError:
    pass
try:
    int('1__2')
    assert False, 'expected ValueError'
except ValueError:
    pass
try:
    int('0x', 16)
    assert False, 'expected ValueError'
except ValueError:
    pass
try:
    int('', 10)
    assert False, 'expected ValueError'
except ValueError:
    pass
try:
    2**70 + 'a'
    assert False, 'expected TypeError'
except TypeError:
    pass
try:
    [1][2**70]
    assert False, 'expected an error'
except (IndexError, TypeError):
    pass
# range() of bigints, as CPython (tests/291_range.py has the rest)
assert list(range(2**70, 2**70 + 2)) == [2**70, 2**70 + 1] and len(range(0, 2**70, 2**68)) == 4

def grow_add(start, steps):
    acc = start
    for i in range(steps):
        acc += 1
    return acc

def grow_mul(start, steps):
    acc = start
    i = 0
    while i < steps:
        acc = acc * 3 + 1
        i += 1
    return acc

def grow_shift(steps):
    acc = 1
    total = 0
    for i in range(steps):
        acc = acc << 7
        total = total + (acc >> 3)
    return total

def grow_neg(steps):
    x = -9223372036854775807 - 1
    out = 0
    for i in range(steps):
        out = out + (-x) + abs(x)
    return out

def grow_sub(steps):
    acc = -9223372036854775807 - 1
    for i in range(steps):
        acc -= 1
    return acc

def grow_pow(steps):
    t = 0
    for i in range(steps):
        t = t + 2 ** i
    return t

def grow_floordiv(steps):
    x = -9223372036854775807 - 1
    s = 0
    for i in range(steps):
        s = s + x // -1
    return s

assert grow_add(9223372036854775800, 2000) == 9223372036854777800
assert grow_mul(1, 200) == 398420983313812154008171983053669440243850178980091743961862442608638736351953274491577048566001
assert grow_shift(150) == 1519888429621528402857858152606673556422110803590174685177099858887967834833065144786387043310429163769001681893392336923417585007868740328593617536445216005592026479800414748938755033463704990336198639144842981868368490349962525094536183241965523339375248529872434492579283035572911829702019334842997320154953811984
assert grow_neg(300) == 5534023222112865484800
assert grow_sub(500) == -9223372036854776308
assert grow_pow(130) == 1361129467683753853853498429727072845823
assert grow_floordiv(400) == 3689348814741910323200

# json and pickle keep big values exact
big = 2**70 * 3 - 1
assert JSON.parse(JSON.stringify([big, -big, 9223372036854775808, -9223372036854775808])) == [big, -big, 2**63, -(2**63)]
assert JSON.parse('123456789012345678901234567890') == 123456789012345678901234567890
assert JSON.parse('-9223372036854775809') == -9223372036854775809
assert JSON.stringify(big) == str(big)
try:
    import pickle
    for v in (big, -big, 2**63, -(2**63) - 1, 10**40):
        assert pickle.loads(pickle.dumps([v, {v: v}])) == [v, {v: v}]
except ImportError:
    pass

# math on big ints
assert math.floor(2**70) == 2**70 and math.ceil(-(2**70)) == -(2**70) and math.trunc(2**70) == 2**70
assert math.sqrt(2**100) == 2.0**50
assert math.log2(2**100) == 100.0

