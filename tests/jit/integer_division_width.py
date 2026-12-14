"""Narrow native division must agree with the independent int divmod method."""


def varying(a, b, out):
    out[0] = a // b
    out[1] = a % b


out = [0, 0]
for i in range(80):
    varying(100 + i, 3 + i % 9, out)
    assert tuple(out) == divmod(100 + i, 3 + i % 9)

# Both sides of the signed/unsigned 32-bit limits and the 64-bit path.
values = [0, 1, 2, 3, 5, 6, 7, 11, 12, 13,
          2147483647, 2147483648, 4294967294, 4294967295,
          4294967296, 4294967297, 9223372036854775807]
values += [-x for x in values[1:]]
divisors = [1, 2, 3, 5, 6, 7, 9, 10, 12, 25, 31, 37, 63, 255, 257,
            65535, 65537, 2147483647, 2147483648, 4294967295, 4294967296,
            -1, -3, -12, -4294967296]
for a in values:
    for b in divisors:
        varying(a, b, out)
        assert tuple(out) == divmod(a, b), (a, b, out)

# Literal divisors use a different emitter. Exercise both supported reciprocal
# multipliers and divisors that need the full signed-magic fallback.
for b in divisors:
    exec(f'def constant(a, out):\n    out[0] = a // {b}\n    out[1] = a % {b}\n')
    for i in range(30):
        constant(100 + i, out)
        assert tuple(out) == divmod(100 + i, b)
    for a in values:
        constant(a, out)
        assert tuple(out) == divmod(a, b), (a, b, out)
    state = 12345
    for i in range(200):
        state = (state * 1664525 + 1013904223) & 4294967295
        constant(state, out)
        assert tuple(out) == divmod(state, b), (state, b, out)

# A narrow site can later see other numeric types or zero without corrupting
# the output or skipping the ordinary exception.
for a, b, expected in [(3.5, 2, (1.0, 1.5)),
                       (-3.5, 2.0, (-2.0, 0.5)), (3, -2.0, (-2.0, -1.0))]:
    varying(a, b, out)
    assert tuple(out) == expected
out = [123, 456]
try:
    varying(9, 0, out)
    assert False
except ZeroDivisionError:
    pass
assert out == [123, 456]

# The region emitter uses the same primitive, including a result carried
# around a loop and a switch to the wide signed path in mid-loop.
def accumulate(values, b):
    q, r = 0, 0
    for a in values:
        q += a // b
        r += a % b
    return q, r


sequence = list(range(100)) + [4294967296, -17, 2147483648, -4294967297]
expected_q, expected_r = 0, 0
for a in sequence:
    q, r = divmod(a, 12)
    expected_q += q
    expected_r += r
for i in range(20):
    assert accumulate(sequence, 12) == (expected_q, expected_r)


# Keep enough quotients live to exercise stack temporaries, then reuse the
# compiled frame with narrow values after large or negative ones.
def pressure(a, b, out):
    q0 = a // b
    q1 = (a + 1) // b
    q2 = (a + 2) // b
    q3 = (a + 3) // b
    q4 = (a + 4) // b
    q5 = (a + 5) // b
    q6 = (a + 6) // b
    q7 = (a + 7) // b
    out[0] = q0 + q1 + q2 + q3 + q4 + q5 + q6 + q7


for i in range(30):
    for a in [-1099511627776, 4294967280, 0, 1099511627776, 7]:
        expected = 0
        for offset in range(8):
            expected += divmod(a + offset, 3)[0]
        pressure(a, 3, out)
        assert out[0] == expected
