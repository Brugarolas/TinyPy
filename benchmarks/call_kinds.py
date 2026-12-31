"""Functions called with a list of ints and a list of floats in turn from
their very first calls, their loops short enough to be hot only after
several of them: the profile a code is compiled from is then of calls of
both kinds, unless it is kept to one. A function with two loops, whose
second loop first gets hot in a call of the kind its code is not for. One
whose first code is asked for by its first loop, before anything has run the
subscripts after it. And a recursion with a list among its arguments, ints
after floats, each call of it begun by the interpreter."""
import time


def total(xs):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    return s


def two(xs, ys):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    t = s
    for y in ys:
        t += y * 2
    return t + xs[1]


def ends(xs):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    return s + xs[1] * xs[2]    # nothing has run these when the loop asks for the code


def walk(n, acc):
    if n < 2:
        acc[0] += 1
        return n
    return walk(n - 1, acc) + walk(n - 2, acc)


def first(xs):
    return xs[0]


def last(xs):
    return xs[-1]


def through(f, a, b, rep, out):
    for r in range(rep):        # a site that calls several functions: each call begins in the interpreter
        out[0] = f(a)
        out[1] = f(b)
    return out[0] + out[1]


def pairs(a, b, rep, out):
    for r in range(rep):
        out[0] = two(a, a)
        out[1] = two(b, b)
    return out[0] + out[1]


def tails(a, rep):
    r = 0
    for i in range(rep):
        r = ends(a)
    return r


I8 = list(range(8))
F8 = [v * 0.5 for v in range(8)]
I100 = list(range(100))
F100 = [v * 0.5 for v in range(100)]

t0 = time.perf_counter()
checks = []
out = [0, 0]
through(first, I8, F8, 20, out)
through(last, I8, F8, 20, out)
checks.append(through(total, I8, F8, 150000, out))          # in turn from the first call
checks.append(pairs(I8, F8, 60000, out))                    # two loops, in turn from the first call
checks.append(pairs(I8, I8, 30000, out))
checks.append(pairs(F8, F8, 30000, out))
checks.append(pairs(I100, F100, 6000, out))
for k in range(3):
    ends(I8)                                                # three calls of ints, and floats come
checks.append(tails(F8, 30000))
checks.append(tails(I8, 120000))
for n in (21, 16.0, 21, 16.0, 21):
    acc = [0]
    checks.append((walk(n, acc), acc[0]))
t1 = time.perf_counter()

assert checks == [
    42.0, 127.5, 170, 85.0, 22276.5, 14.5, 30,
    (10946, 17711), (987.0, 1597), (10946, 17711), (987.0, 1597), (10946, 17711),
], checks
print(f"Time = {t1 - t0:.6f} s")
