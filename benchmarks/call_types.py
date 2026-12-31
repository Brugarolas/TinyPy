"""Short functions called from compiled loops with a list of ints and a list
of floats: for a while each, then one and the other in turn. Machine code
calls the function's code in use whatever the call brings, so the call that
finds the wrong one has to be handed to the other; a function that does
something before its first typed instruction cannot be handed over from the
start; one without a loop has only its calls to say what it is called with;
and what comes after a function's last loop is what its code knew nothing of
when it was compiled."""
import time


def total(xs):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    return s


def logged(xs, log):
    log.append(len(xs))         # before the first typed instruction
    s = xs[0] * 2
    for x in xs:
        s += x
    return s


def mean(xs, k):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    t = s * k + k               # after the last loop
    return t - s * 2


def scale(a, b):                # no loop
    return a * b + a


def kinds(a, b, rep, out):
    for r in range(rep):
        out[0] = total(a)       # (results into a list: the caller's own arithmetic stays of one kind)
        out[1] = total(b)
    return out[0] + out[1]


def logs(a, b, rep, out, log):
    for r in range(rep):
        out[0] = logged(a, log)
        out[1] = logged(b, log)
        if r & 1023 == 0:
            log.clear()
    return out[0] + out[1]


def means(a, b, k, rep, out):
    for r in range(rep):
        out[0] = mean(a, k)
        out[1] = mean(b, k)
    return out[0] + out[1]


def scales(x, y, rep, out):
    for r in range(rep):
        out[0] = scale(x, y)
    return out[0]


SHORT_I = list(range(8))
SHORT_F = [v * 0.5 for v in range(8)]
LONG_I = list(range(100))
LONG_F = [v * 0.5 for v in range(100)]

t0 = time.perf_counter()
checks = []
log = []
out = [0, 0]
for ints, floats, rep in ((SHORT_I, SHORT_F, 40000), (LONG_I, LONG_F, 6000)):
    checks.append(kinds(ints, ints, rep, out))              # one kind
    checks.append(kinds(floats, floats, rep, out))
    checks.append(kinds(ints, floats, rep, out))            # a call of each in turn
    checks.append(logs(ints, ints, rep, out, log))
    checks.append(logs(ints, floats, rep, out, log))
    checks.append(means(floats, floats, 1.5, rep, out))
    checks.append(means(ints, floats, 1.5, rep, out))
checks.append(scales(3, 2, 60000, out))
checks.append(scales(1.5, 0.5, 60000, out))
checks.append(scales(3, 2, 60000, out))
t1 = time.perf_counter()

assert checks == [
    56, 28.0, 42.0, 56, 42.0, -11.0, -18.0,
    9900, 4950.0, 7425.0, 9900, 7425.0, -2472.0, -3709.5,
    9, 2.25, 9,
], checks
print(f"Time = {t1 - t0:.6f} s")
