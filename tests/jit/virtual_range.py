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
assert shadow(300, 20) == 56824
print("ok")
