# Module globals read and written in place by native loop regions: every entry
# re-resolves the slots, and anything else resumes the interpreter.

# Module-level loop variables are globals written on every iteration.
for i in range(100000):
    pass
assert i == 99999

limit = 70000
hits = 0
for j in range(100000):
    if j > limit:
        hits += 1
assert j == 99999 and hits == 29999

# Numeric globals read inside function loops (int and float).
step = 3
scale = 0.5


def weighted(n):
    total = 0.0
    for k in range(n):
        total += k * scale + step
    return total


for _ in range(30):
    assert weighted(1000) == sum([k * 0.5 + 3 for k in range(1000)])

# Stores of ints, floats, bools and objects, read back after the loop.
last = None


def store_kinds(n, kind):
    global last
    for k in range(n):
        if kind == 0:
            last = k
        elif kind == 1:
            last = k * 0.25
        elif kind == 2:
            last = k > 3
        else:
            last = 'x'
    return last


for _ in range(30):
    assert store_kinds(100, 0) == 99
    assert store_kinds(100, 1) == 24.75
    assert store_kinds(100, 2) is True
    assert store_kinds(100, 3) == 'x'

# A global changing type under a running loop (through a call in the body).
value = 1


def retype(k):
    global value
    if k == 600:
        value = 2.5
    if k == 800:
        value = 'text'
    return 0


def read_value(n):
    acc = 0.0
    for k in range(n):
        retype(k)
        if k < 800:
            acc += value
    return acc


assert read_value(1000) == 600 * 1 + 200 * 2.5
value = 1

# The loop's own stores switch the type its loads speculated.
mixed_value = 0


def mixed(n):
    global mixed_value
    acc = 0.0
    for k in range(n):
        if k % 2:
            mixed_value = k
        else:
            mixed_value = k * 0.5
        acc += mixed_value
    return acc


for _ in range(20):
    assert mixed(1000) == sum([k if k % 2 else k * 0.5 for k in range(1000)])

# Deleting the global while the loop runs raises NameError where the read is.
victim = 5


def kill(k):
    global victim
    if k == 300:
        del victim


def read_victim(n):
    seen = 0
    for k in range(n):
        kill(k)
        seen += victim
    return seen


try:
    read_victim(1000)
    assert False
except NameError:
    pass
victim = 5
assert read_victim(200) == 1000

# Namespace growth rehashes the module dict: slots move between entries.
counter = 0


def grow(k):
    if k % 100 == 0:
        for m in range(50):
            globals()['grown_%d_%d' % (k, m)] = m


def count(n):
    global counter
    for k in range(n):
        grow(k)
        counter = counter + 1
    return counter


assert count(2000) == 2000
assert counter == 2000
assert grown_1900_49 == 49

# An exception inside the loop: stores before it are visible, later ones not.
progress = -1


def divide(n):
    global progress
    for k in range(n):
        progress = k
        progress = 100 // (k - 50)
    return progress


try:
    divide(100)
    assert False
except ZeroDivisionError:
    pass
assert progress == 50

# More distinct globals than one region resolves.
g0 = g1 = g2 = g3 = g4 = g5 = g6 = g7 = g8 = g9 = 1
g10 = g11 = g12 = g13 = g14 = g15 = g16 = g17 = g18 = g19 = 1


def many(n):
    t = 0
    for k in range(n):
        t += g0 + g1 + g2 + g3 + g4 + g5 + g6 + g7 + g8 + g9
        t += g10 + g11 + g12 + g13 + g14 + g15 + g16 + g17 + g18 + g19
    return t


for _ in range(20):
    assert many(500) == 10000

# Closures: free variables are not module globals.
shadowed = 1000


def make_reader():
    shadowed = 7

    def reader(n):
        t = 0
        for k in range(n):
            t += shadowed
        return t

    return reader


reader = make_reader()
for _ in range(20):
    assert reader(100) == 700


def make_global_reader():
    marker = 3

    def reader(n):
        t = 0
        for k in range(n):
            t += shadowed + marker
        return t

    return reader


global_reader = make_global_reader()
for _ in range(20):
    assert global_reader(100) == 100300

# The same code run with another namespace does not use the first one's slots.
source = '''
total = 0
for k in range(5000):
    total = total + base
'''
first = {'base': 1}
second = {'base': 2}
for _ in range(5):
    exec(source, first)
    exec(source, second)
assert first['total'] == 5000 and second['total'] == 10000

# Globals kept in machine registers: every way out of the region writes them
# back first (loop exit, fuel polls, guards, calls in the body, exceptions).
acc = 0
for k in range(50000):
    acc += 3
assert acc == 150000

facc = 0.0
for k in range(50000):
    facc += 0.5
assert facc == 25000.0

flag = False
for k in range(20000):
    flag = k > 5
assert flag is True

seen = []


def observe(k):
    if k % 1000 == 0:
        seen.append(acc)


acc = 0
for k in range(10000):
    acc += 1
    observe(k)
assert seen == [1 + 1000 * m for m in range(10)]


def bump(k):
    global acc
    if k % 7 == 0:
        acc += 100


acc = 0
for k in range(7000):
    acc += 1
    bump(k)
assert acc == 7000 + 100 * 1000


def to_float(k):
    global acc
    if k == 4000:
        acc = acc + 0.5


acc = 0
for k in range(8000):
    acc += 1
    to_float(k)
assert acc == 8000.5


def remove(k):
    global acc
    if k == 3000:
        del acc


acc = 0
try:
    for k in range(8000):
        acc += 1
        remove(k)
    assert False
except NameError:
    pass
assert k == 3001


def accumulate(n):
    global acc
    for k in range(n):
        acc += k
        acc += 100 // (k - 500)


acc = 0
try:
    accumulate(1000)
    assert False
except ZeroDivisionError:
    pass
assert acc == sum([k + 100 // (k - 500) for k in range(500)]) + 500

# Nested loops writing globals in the inner one.
outer_sum = 0
inner_sum = 0
for a in range(300):
    for b in range(300):
        inner_sum += b
    outer_sum += a
assert (outer_sum, inner_sum, a, b) == (44850, 300 * 44850, 299, 299)

# A global written before it is read, of another type when the loop starts:
# the entry check fails until an iteration has run in the interpreter.
later = 'text'
for k in range(20000):
    later = k * 2
    later = later + 1
assert later == 39999

print("region_globals ok")
