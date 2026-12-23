# range(...) feeding the loop right after it inside a native region is iterated
# from its arguments: no range nor iterator object is made (region_virtual_range).
# The interpreter must agree, exits inside such a loop must rebuild the iterator,
# and anything the plan cannot handle (a float stop, a span that overflows, a
# shadowed `range`) must fall back to the generic call.


def grid_for(n, m):
    acc = 0
    for i in range(n):
        for j in range(m):
            acc += i - j
    return acc


def tri(n):
    acc = 0
    for i in range(n):
        for j in range(i + 1, n):
            acc += j
    return acc


def stepped(n):
    acc = 0
    for i in range(n):
        for j in range(0, n, 3):
            acc += j
        for j in range(n, 0, -2):
            acc -= j
    return acc


def brk(n, m):
    acc = 0
    for i in range(n):
        for j in range(m):
            if j == i:
                break
            acc += 1
    return acc


def neg(n):
    acc = 0
    for i in range(n):
        for j in range(i, -5, -1):
            acc += j
        for j in range(5, i):
            acc += j
    return acc


def huge(n):
    acc = 0
    for i in range(n):
        for j in range(2**62, 2**62 + 3):
            acc += 1
        for j in range(-2**62, -2**62 + 2):
            acc += 1
    return acc


def mid(n, m):
    # The int accumulator becomes a float inside the inner loop: the region
    # exits there and the interpreter goes on with a rebuilt iterator.
    acc = 0
    for i in range(n):
        for j in range(m):
            if i == n - 1 and j == m // 2:
                acc = acc + 0.5
            acc += j
    return acc


def ovf(n):
    acc = 0
    for i in range(n):
        for j in range(-2**62, 2**62):
            acc += 1
            break
        for j in range(2**62, -2**62, -3):
            acc += 1
            break
    return acc


def late_type(n, m):
    acc = 0
    for i in range(n):
        stop = m if i < n - 1 else 3.5
        try:
            for j in range(stop):
                acc += j
        except TypeError:
            acc -= 1
    return acc


def strange(n):
    acc = 0
    for i in range(n):
        try:
            for j in range(i, "x"):
                acc += j
        except TypeError:
            acc += 1000
    return acc


def shadow(n, m):
    acc = 0
    for i in range(n):
        for j in range(m):
            acc += j
        if i == n - 2:
            globals()["range"] = lambda *a: [7, 7]
    return acc



# Steps known only at run time (their count divides by them): positive,
# negative, changing sign, an empty range, a zero step raising ValueError, a
# span beyond 64 bits, a float step, and an exit inside the loop.
def var_up(n, m):
    acc = 0
    for i in range(n):
        s = i % 4 + 1
        for j in range(0, m, s):
            acc += j
    return acc


def var_down(n, m):
    acc = 0
    for i in range(n):
        s = i % 3 + 1
        for j in range(m, -1, -s):
            acc += j * 2
    return acc


def var_sign(n):
    acc = 0
    for i in range(n):
        s = 1 if i % 2 else -1
        for j in range(5, 5 + 5 * s, s):
            acc += j
    return acc


def var_empty(n):
    acc = 0
    for i in range(n):
        s = -(i % 3 + 1)
        for j in range(0, 10, s):
            acc += 1
    return acc


def var_zero(n):
    acc = 0
    for i in range(n):
        s = 0 if i == n - 3 else 2
        try:
            for j in range(0, 9, s):
                acc += j
        except ValueError:
            acc += 1000000
    return acc


def var_huge(n):
    acc = 0
    for i in range(n):
        s = 2 ** 61 + i
        for j in range(-2 ** 62, 2 ** 62, s):
            acc += 1
    return acc


def var_float(n):
    acc = 0
    for i in range(n):
        s = 2 if i < n - 1 else 2.0
        try:
            for j in range(0, 6, s):
                acc += j
        except TypeError:
            acc -= 1
    return acc


def var_exit(n, m):
    # the accumulator turns float inside the inner loop: an exit rebuilds the iterator
    acc = 0
    for i in range(n):
        s = i % 2 + 1
        for j in range(m, 0, -s):
            if i == n - 1 and j == m // 2:
                acc = acc + 0.5
            acc += j
    return acc



assert grid_for(600, 700) == -21000000
assert tri(300) == 8955050
assert stepped(500) == -10583500
assert brk(400, 300) == 74850
assert neg(400) == 21245440
assert huge(300) == 1500
assert mid(300, 50) == 367500.5
assert ovf(300) == 600
assert late_type(300, 40) == 233219
assert strange(300) == 300000
assert var_up(400, 50) == 254500
assert var_down(300, 40) == 305400
assert var_sign(300) == 7500
assert var_empty(300) == 0
assert var_zero(300) == 1005980
assert var_huge(300) == 1200
assert var_float(300) == 1793
assert var_exit(300, 40) == 186000.5
assert shadow(300, 20) == 56824
print("ok")
