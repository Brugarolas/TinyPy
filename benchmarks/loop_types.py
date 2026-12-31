"""The same loops over a list of ints, then over a list of floats, then over
one and the other in turn, then over a tuple. A function is compiled for the
types it saw first, and what it gets later is not what that code was made
for: a second code is made for the second kind, both are kept, and a third
kind (the tuple) is the interpreter's while the two stay for theirs. The
lists are long enough for a call to leave native code at a poll and enter it
again."""
import time


def total(xs, n, s):
    for j in range(n):
        s += xs[j]
    return s


def each(xs, s):
    for x in xs:
        s += x
    return s


def dot(xs, ys):
    s = 0                       # an int until the first product of floats
    for i in range(len(xs)):
        s += xs[i] * ys[i]
    return s


def above(xs, limit):
    hits = 0
    for x in xs:
        if x > limit:
            hits += 1
    return hits


def scaled(xs, out, k):
    for i in range(len(xs)):
        out[i] = xs[i] * k
    return out[len(xs) // 2]


N = 200000
INTS = list(range(N))
FLOATS = [v * 0.5 for v in range(N)]
SHORT = tuple(range(N // 8))
INTO_INTS = [0] * N
INTO_FLOATS = [0.0] * N

t0 = time.perf_counter()
checks = []
for r in range(3):              # each kind for a while
    checks.append(total(INTS, N - r, r))
    checks.append(each(INTS, r))
    checks.append(dot(INTS, INTS) + r)
    checks.append(above(INTS, N // 2 + r))
    checks.append(scaled(INTS, INTO_INTS, 3 + r))
for r in range(3):
    checks.append(total(FLOATS, N - r, 0.5))
    checks.append(each(FLOATS, r + 0.25))
    checks.append(dot(FLOATS, FLOATS) + r)
    checks.append(above(FLOATS, N / 4 + r))
    checks.append(scaled(FLOATS, INTO_FLOATS, 1.5 + r))
for r in range(12):             # then one call of each in turn
    checks.append(total(INTS, N - r, r))
    checks.append(total(FLOATS, N - r, 0.5))
    checks.append(each(INTS, r))
    checks.append(each(FLOATS, r + 0.25))
    checks.append(dot(INTS, INTS) + r)
    checks.append(dot(FLOATS, FLOATS) + r)
    checks.append(above(INTS, N // 2 + r))
    checks.append(above(FLOATS, N / 4 + r))
    checks.append(scaled(INTS, INTO_INTS, 3 + r))
    checks.append(scaled(FLOATS, INTO_FLOATS, 1.5 + r))
for r in range(3):              # a kind neither code is for, and back
    checks.append(total(SHORT, N // 8 - r, r))
    checks.append(each(SHORT, r))
    checks.append(above(SHORT, 1000 + r))
    checks.append(total(INTS, N - r, r))
    checks.append(total(FLOATS, N - r, 0.5))
    checks.append(each(INTS, r))
    checks.append(each(FLOATS, r + 0.25))
    checks.append(above(INTS, N // 2 + r))
    checks.append(above(FLOATS, N / 4 + r))
elapsed = time.perf_counter() - t0
assert checks == [
    19999900000, 19999900000, 2666646666700000, 99999, 300000,
    19999700002, 19999900001, 2666646666700001, 99998, 400000,
    19999500005, 19999900002, 2666646666700002, 99997, 500000,
    9999950000.5, 9999950000.25, 666661666675000.0, 99999, 75000.0,
    9999850001.0, 9999950001.25, 666661666675001.0, 99997, 125000.0,
    9999750002.0, 9999950002.25, 666661666675002.0, 99995, 175000.0,
    19999900000, 9999950000.5, 19999900000, 9999950000.25, 2666646666700000,
    666661666675000.0, 99999, 99999, 300000, 75000.0,
    19999700002, 9999850001.0, 19999900001, 9999950001.25, 2666646666700001,
    666661666675001.0, 99998, 99997, 400000, 125000.0,
    19999500005, 9999750002.0, 19999900002, 9999950002.25, 2666646666700002,
    666661666675002.0, 99997, 99995, 500000, 175000.0,
    19999300009, 9999650003.5, 19999900003, 9999950003.25, 2666646666700003,
    666661666675003.0, 99996, 99993, 600000, 225000.0,
    19999100014, 9999550005.5, 19999900004, 9999950004.25, 2666646666700004,
    666661666675004.0, 99995, 99991, 700000, 275000.0,
    19998900020, 9999450008.0, 19999900005, 9999950005.25, 2666646666700005,
    666661666675005.0, 99994, 99989, 800000, 325000.0,
    19998700027, 9999350011.0, 19999900006, 9999950006.25, 2666646666700006,
    666661666675006.0, 99993, 99987, 900000, 375000.0,
    19998500035, 9999250014.5, 19999900007, 9999950007.25, 2666646666700007,
    666661666675007.0, 99992, 99985, 1000000, 425000.0,
    19998300044, 9999150018.5, 19999900008, 9999950008.25, 2666646666700008,
    666661666675008.0, 99991, 99983, 1100000, 475000.0,
    19998100054, 9999050023.0, 19999900009, 9999950009.25, 2666646666700009,
    666661666675009.0, 99990, 99981, 1200000, 525000.0,
    19997900065, 9998950028.0, 19999900010, 9999950010.25, 2666646666700010,
    666661666675010.0, 99989, 99979, 1300000, 575000.0,
    19997700077, 9998850033.5, 19999900011, 9999950011.25, 2666646666700011,
    666661666675011.0, 99988, 99977, 1400000, 625000.0,
    312487500, 312487500, 23999, 19999900000, 9999950000.5,
    19999900000, 9999950000.25, 99999, 99999, 312462502,
    312487501, 23998, 19999700002, 9999850001.0, 19999900001,
    9999950001.25, 99998, 99997, 312437505, 312487502,
    23997, 19999500005, 9999750002.0, 19999900002, 9999950002.25,
    99997, 99995,
], checks
print(f"Time = {elapsed:.6f} s")
