import gc


def build_list(xs):
    return [x for x in xs]


def build_dict(xs):
    return {key: value for key, value in xs}


def build_shifted_list(xs):
    return [x + 1 for x in xs]


def build_shifted_dict(xs):
    return {x: x + 1 for x in xs}


for i in range(80):
    assert build_list(range(40)) == list(range(40))
    assert build_dict([(i, i + 1), (-i, 42), (i, 99)])[i] == 99
    assert build_shifted_list(range(10)) == list(range(1, 11))
    assert build_shifted_dict(range(10))[9] == 10

# Exercise index widening, entries buffer growth, hash collisions, duplicate
# updates and order. The reference uses STORE_SUBSCR, not DICT_ADD.
pairs = [(i, i + 3) for i in range(40000)]
pairs += [(i, -i) for i in range(0, 40000, 7)]
pairs += [(-i * 65536, i) for i in range(1, 400)]
pairs += [(9223372036854775807, 1), (-9223372036854775807 - 1, 2)]
reference = {}
for k, v in pairs:
    reference[k] = v
result = build_dict(pairs)
assert result == reference
assert list(result.items()) == list(reference.items())
for pairs in [[(True, 'a'), (1, 'b'), (1.0, 'c')], [(1.0, 'a'), (1, 'b')]]:
    # Compare against this runtime's hashing/equality (TinyPy bool hashes
    # currently differ from CPython); the JIT must retain that behavior.
    reference = {}
    for k, v in pairs:
        reference[k] = v
    assert build_dict(pairs) == reference
    assert list(build_dict(pairs).items()) == list(reference.items())
assert build_dict([('a', 1), ('b', 2), ('a', 3)]) == {'a': 3, 'b': 2}


class Key:
    def __init__(self, value):
        self.value = value

    def __hash__(self):
        return self.value

    def __eq__(self, other):
        gc.collect()
        return self.value == other

    # TinyPy requires __ne__ alongside __eq__ (END_CLASS rejects the class otherwise).
    def __ne__(self, other):
        return not self.__eq__(other)


key = Key(42)
result = build_dict([(key, 'first'), (42, 'last')])
assert len(result) == 1 and result[key] == 'last'
assert list(result.keys())[0] is key


class BadKey:
    def __hash__(self):
        return 42

    def __eq__(self, other):
        raise ValueError('key comparison')

    def __ne__(self, other):
        raise ValueError('key comparison')


try:
    build_dict([(BadKey(), 1), (42, 2)])
    assert False
except ValueError as exc:
    assert str(exc) == 'key comparison'
try:
    build_dict([([], 1)])
    assert False
except TypeError:
    pass

# Values that escape through a container must be materialized before stores.
def nested(n):
    return [[i, i + 1] for i in range(n)], {i: [i, i + 1] for i in range(n)}


for i in range(30):
    xs, mapping = nested(100)
    gc.collect()
    assert xs[99] == [99, 100] and mapping[99] == [99, 100]
    assert xs[1] is not xs[2] and mapping[1] is not mapping[2]

