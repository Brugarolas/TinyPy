# Native for-unpack over lists of tuples/lists, unpacking of compact lists,
# compact list subscripts in islands and float power: the nbody shapes.
import gc

pairs = [((1.0, 2.0, 3.0), [0.5, 0.25, 0.125], 7.0), ([4.0, 5.0, 6.0], [1.5, 2.5, 3.5], 9.0)] * 20
bodies = [([1.0, 2.0, 3.0], [0.1, 0.2, 0.3], 5.0), ([4, 5, 6], [7, 8, 9], 10)] * 20

def run(dt):
    acc = 0.0
    for i in range(60):
        for ((x, y, z), v, m) in pairs:
            acc += (x * x + y * y + z * z) ** (-1.5) * m
            v[0] -= dt * x
            v[1] += dt * y
            v[2] -= dt * z
        for (r, [a, b, c], m) in bodies:
            r[0] += a * dt
            r[1] += b * dt
            r[2] += c * dt
    return acc

first = run(0.01)
for i in range(20):
    assert run(0.01) == first
# compact float lists stayed compact and got the stores
assert pairs[0][1][0] < 0.5 and pairs[1][1][1] > 2.5
assert type(bodies[0][0][0]) is float and type(bodies[1][0][0]) is float  # int list turned float
# the list repeats the same two tuples 20 times: each run touches them 20 * 60 times
expected = 4 + 7 * 0.01 * 21 * 60 * 20
assert abs(bodies[1][0][0] - expected) < 1e-6 * expected

# items of mixed kinds and lengths: the fallback and the error after the first ones
mixed = [(1, 2), [3, 4], (5, 6)] * 50
total = 0
for k in range(30):
    for (a, b) in mixed:
        total += a + b
assert total == 30 * 50 * 21

def bad():
    seen = []
    for (a, b) in [(1, 2), (3, 4), (5, 6, 7)]:
        seen.append(a)
    return seen
for k in range(30):
    try:
        bad()
        assert False
    except ValueError:
        pass

# bool lists unpack through the interpreter path, compact ints natively
flags = [[True, False], [False, True]] * 30
ints = [[1, 2], [3, 4]] * 30
n = 0
for k in range(30):
    for (p, q) in flags:
        n += p + q
    for (p, q) in ints:
        n += p * q
assert n == 30 * (60 + 30 * (2 + 12))

# float power: the same bits whether interpreted or native, int operands too
values = []
for k in range(40):
    values.append((2.5 ** -1.5, 2 ** 0.5, 2.5 ** 2, (-8.0) ** 2.0, 0.5 ** -2))
assert all(v == values[0] for v in values)
assert values[0][2] == 6.25 and values[0][3] == 64.0 and values[0][4] == 4.0
x = 3
for k in range(40):
    assert 2 ** x == 8 and x ** 2 == 9     # int ** int stays integral
    assert 10 ** -1 == 0.1

# a float list receiving an int through the native store path generalizes
cells = [1.5, 2.5, 3.5] * 10
def poke(lst, v):
    for i in range(len(lst)):
        lst[i] = v
poke(cells, 2.5)
assert cells[0] == 2.5 and type(cells[0]) is float
poke(cells, 7)
assert cells[0] == 7 and type(cells[0]) is int

# collection in the middle keeps everything consistent
keep = []
for k in range(20):
    for ((x, y, z), v, m) in pairs:
        keep.append([x, y, z, v[0], m])
    gc.collect()
assert len(keep) == 20 * 40 and keep[0][0] == 1.0
print('ok')

# the second item of a compact int pair, read by its constant index (it read
# the first one when the index was folded into the load's addressing)
pairs = [[1, 2], [3, 4]] * 30
total = 0
qs = 0
for k in range(30):
    for (p, q) in pairs:
        total += p * q
        qs += q
assert total == 30 * 30 * 14 and qs == 30 * 30 * 6
print("ok")
