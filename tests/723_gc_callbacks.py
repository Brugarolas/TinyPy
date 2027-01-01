# C code that calls back into Python while it holds values (PyList.c's sort,
# the builtins, the containers): sort keys and comparisons, hashes, reprs,
# iterators, descriptors, finalizers. Every callback here calls and
# allocates, so a collection can start inside it, and what the C code holds
# are fresh objects, which a collection moves. What it keeps from one
# callback to the next has to be where the collector finds it: list.sort()
# merged through a buffer of its own, and wrote back references to where
# the objects had been (a crash, or other objects' contents as items).
#
# Each case's result is compared with CPython's through a checksum of its
# repr (the table below: `python3 tests/723_gc_callbacks.py --expected`
# prints it). When os is available the cases run again in a child with
# TINYPY_GC_STRESS=1 (a collection at every call and jump back),
# TINYPY_GC_EVACUATE=all (each moves every object and overwrites what it
# frees), TINYPY_GC_VERIFY=1 and TINYPY_GC_STACK=poison.
import gc
import sys

class Box:
    def __init__(self, v): self.v = v
def churn(v):
    a = Box(v); b = Box(a); c = Box((a, b, str(v)))
    return c.v[1].v.v
class Key:
    def __init__(self, v): self.v = v
    def __lt__(self, o): return churn(self.v) % 97 < churn(o.v) % 97
    def __gt__(self, o): return churn(self.v) % 97 > churn(o.v) % 97
    def __le__(self, o): return churn(self.v) % 97 <= churn(o.v) % 97
    def __eq__(self, o): return churn(self.v) == churn(o.v)
    def __hash__(self): return churn(self.v) % 1009
    def __repr__(self): return "K%d" % churn(self.v)
    def __str__(self): return "k%d" % churn(self.v)
    def __bool__(self): return churn(self.v) % 2 == 1
    def __len__(self): return churn(self.v) % 5
    def __index__(self): return churn(self.v) % 7
    def __int__(self): return churn(self.v)
    def __float__(self): return churn(self.v) * 0.5
    def __add__(self, o): return Key(churn(self.v) + churn(o.v))
    def __iter__(self): return gen(churn(self.v) % 6)
    def __contains__(self, x): return churn(x) % 3 == 0
    def __getitem__(self, i): return churn(self.v) + churn(i)
    def __call__(self, x): return churn(self.v) + churn(x)
    def __format__(self, spec): return "f%d%s" % (churn(self.v), spec)
    def __reduce__(self): return (Key, (churn(self.v),))
def gen(n):
    for i in range(n): yield Box(churn(i)).v
def fresh(n): return [Key((i * 7919) % (n + 3)) for i in range(n)]
def strs(n):
    for i in range(n): yield str(churn(i)) * 3
def pairs(n):
    for i in range(n): yield (Key(i % 13), Box(churn(i)))
def keyf(k): return churn(k.v) % 53
def c_sort(n):
    xs = fresh(n); xs.sort(); return [k.v for k in xs]
def c_sort_rev(n):
    xs = fresh(n); xs.sort(reverse=True); return [k.v for k in xs]
def c_sort_key(n):
    xs = fresh(n); xs.sort(key=keyf); return [k.v for k in xs]
def c_sorted_key(n):
    return [k.v for k in sorted(fresh(n), key=keyf, reverse=True)]
def c_sorted_gen(n):
    return [b.v for b in sorted((Box(churn(i) % 31) for i in range(n)), key=lambda b: churn(b.v))]
def c_sort_tuples(n):
    xs = [(Key(i % 7), str(i)) for i in range(n)]; xs.sort(); return [(a.v, b) for a, b in xs]
def c_minmax(n):
    xs = fresh(n); return min(xs).v, max(xs).v, min(xs, key=keyf).v, max(xs, key=keyf).v, min(gen(n + 1)), max(strs(n + 1))
def c_dict(n):
    d = {}
    for k in fresh(n): d[k] = d.get(k, 0) + 1
    e = dict(pairs(n)); e.update(pairs(n // 2)); f = {k: v.v for k, v in pairs(n)}
    return sorted((k.v, v) for k, v in d.items()), len(e), len(f), Key(3) in d, sorted(k.v for k in e.keys())
def c_set(n):
    s = set(fresh(n)); t = set(Key(i) for i in range(n // 2)); u = frozenset(pairs(n))
    return sorted(k.v for k in s | t), sorted(k.v for k in s & t), sorted(k.v for k in s - t), sorted(k.v for k in s ^ t), len(u), Key(1) in s, s.issubset(s | t)
def c_list_ops(n):
    xs = fresh(n)
    r = [xs.count(Key(1)), Key(2) in xs, xs.index(xs[-1]) if xs else -1]
    ys = list(gen(n)); zs = tuple(strs(n)); ys.extend(gen(n)); ys += list(gen(3)); ys[1:2] = gen(4)
    if xs: xs.remove(xs[len(xs) // 2])
    return r, ys, zs, len(xs), xs == fresh(n), [k.v for k in xs] < [k.v for k in fresh(n)]
def c_compare(n):
    a = fresh(n); b = fresh(n); t = tuple(a); u = tuple(b)
    return a == b, a != b, a < b, t == u, t <= u, (a, t) == (b, u), {1: a} == {1: b}
def c_str(n):
    xs = fresh(n)
    return (",".join(strs(n)), ",".join([str(k) for k in xs]), repr(xs)[:60], str(tuple(xs))[:60], "%s %r" % (Key(n), Key(n)),
            "{} {!r} {:>4}".format(Key(n), Key(n), Key(n)), f"{Key(n)}{Key(n)!r}{Key(n):x}", str({Key(1): Key(2)}), str({Key(3)}))
def c_iter(n):
    return (sum(gen(n)), sum((Box(i).v for i in range(n)), 5), any(Key(i) for i in range(n)), all(Key(i) for i in range(n)),
            list(map(churn, gen(n))), list(filter(Key(3), gen(n))), list(zip(gen(n), strs(n), fresh(n)))[-1:][0][:2] if n else None,
            [(i, v) for i, v in enumerate(strs(n))][-1:], list(reversed(list(gen(n)))), list(Key(n)), len(Key(n)), bool(Key(n)))
def c_unpack(n):
    a, *b = gen(n + 1); *c, d = strs(n + 1); (e, f), *g = pairs(n + 1)
    def va(*args, **kw): return len(args), sorted(kw)
    return a, b, c, d, e.v, f.v, len(g), va(*gen(n)), va(*strs(n), **{str(k): v for k, v in enumerate(gen(n))}), [*gen(n), *strs(3)], {**{str(i): Box(i).v for i in range(n)}}
def c_numbers(n):
    k = Key(n)
    return (k + k).v, (k + k + k).v, sum([k, k, k], Key(0)).v
def c_calls(n):
    k = Key(n)
    return k(n), k[n], n in k, list(map(k, range(n % 9))), sorted(range(n % 9), key=k), max(range(n % 9 + 1), key=k)
def c_pickle(n):
    try: import pickle
    except ImportError: return None
    data = [Key(i) for i in range(n % 40)] + [(Key(1), [Key(2), {"a": Key(3)}])]
    back = pickle.loads(pickle.dumps(data))
    return [k.v for k in back[:-1]], back[-1][0].v, back[-1][1][0].v, back[-1][1][1]["a"].v
def c_reduce(n):
    try: from functools import reduce
    except ImportError: return None
    return reduce(lambda a, b: Key(churn(a.v) + churn(b.v)), fresh(n + 1)).v, reduce(lambda a, b: a + churn(b), gen(n), 0)
def c_exc(n):
    out = []
    for i in range(n % 20 + 2):
        try:
            xs = fresh(i + 2)
            xs.sort(key=lambda k: churn(k.v) // (k.v % 3))
        except ZeroDivisionError as e:
            out.append((i, len(xs), type(e).__name__))
        else:
            out.append((i, [k.v for k in xs][:3]))
    return out
def c_mutate(n):
    xs = fresh(n + 2)
    def bad(k):
        xs.append(Key(0)); return churn(k.v)
    try: xs.sort(key=bad)
    except ValueError as e: return "modified", len(xs)
    return "sorted", len(xs)


class It:
    def __init__(self, n): self.n = n; self.i = 0
    def __iter__(self): return self
    def __next__(self):
        if self.i >= self.n: raise StopIteration
        self.i += 1
        return Box(churn(self.i))
class Dyn:
    def __init__(self, v): self.store = {}; self.v = v
    def __getattr__(self, name): return Box(churn(len(name) + self.v))
    def __setitem__(self, k, v): self.store[churn(k)] = Box(v)
    def __delitem__(self, k): del self.store[churn(k)]
    def __iadd__(self, o): self.v = churn(self.v) + churn(o); return self
    def __radd__(self, o): return churn(o) + churn(self.v)
    def __neg__(self): return Key(-churn(self.v))
class Desc:
    def __get__(self, obj, cls): return Box(churn(obj.v if obj is not None else 7))
    def __set__(self, obj, value): obj.__dict__['got'] = Box(churn(value))
class Owner:
    d = Desc()
    def __init__(self, v): self.v = v
    @property
    def p(self): return Box(churn(self.v) * 2)
    @classmethod
    def make(cls, v): return cls(churn(v))
    @staticmethod
    def st(v): return Box(churn(v))
class Missing(dict):
    def __missing__(self, k):
        self[k] = Box(churn(k)); return self[k]
class Err(Exception):
    def __str__(self): return "err%d" % churn(len(self.args))
def c_protocols(n):
    return ([b.v for b in It(n)], sum(b.v for b in It(n)), [b.v for b in list(It(n))][-2:], [b.v for b in sorted(It(n), key=lambda b: -churn(b.v))][:3],
            Box(3) is None, max(It(n + 1), key=lambda b: churn(b.v) % 7).v, [b.v for b in reversed(list(It(n)))][:2], len(tuple(It(n))), len(set(b.v for b in It(n))))
def c_attrs(n):
    d = Dyn(n); r = []
    for i in range(n % 40 + 2):
        r.append(d.anything.v + getattr(d, 'x' * (i % 5 + 1)).v)
        d.name = Box(i); setattr(d, 'n%d' % (i % 3), Box(i)); d[i] = i; d += i
        if i % 4 == 0: del d[i]
    five = 5
    return r[-3:], sorted(k for k in d.store if isinstance(k, int))[:5], len(d.store), d.v, five + d, (-d).v, hasattr(d, 'zz')
def c_descr(n):
    r = 0
    for i in range(n % 60 + 2):
        o = Owner.make(i); o.d = i
        r += o.d.v + o.p.v + Owner.st(i).v + o.got.v + Owner.d.v
    return r
def c_missing(n):
    m = Missing()
    s = sum(m[i % 17].v for i in range(n))
    d = {}; e = {b: 0 for b in It(n)}
    for i in range(n): d.setdefault(Key(i % 11), []).append(Box(churn(i)))
    return s, len(m), sorted((k.v, len(v)) for k, v in d.items()), len(e), d.pop(Key(3), None) is not None, len(d)
def c_hash(n):
    t = tuple(Key(i % 9) for i in range(n % 12 + 1))
    f = frozenset(Key(i % 9) for i in range(n))
    return hash(t) == hash(tuple(Key(i % 9) for i in range(n % 12 + 1))), len({t: 1, f: 2}), t in {t}, (Key(1), Key(2)) in {(Key(1), Key(2)): 0}
def c_raise(n):
    out = []
    for i in range(n % 30 + 2):
        try:
            if i % 3 == 0: raise Err(*[Box(j) for j in range(i % 4)])
            if i % 3 == 1: [Key(j) for j in range(5)].index(Key(99))
            out.append({Key(1): 1}[Key(i + 2)])
        except Err as e: out.append(str(e))
        except ValueError as e: out.append("ve")
        except KeyError as e: out.append(repr(e.args[0]))
    return out
class Fin:
    count = 0
    def __init__(self, v): self.v = v
    def __del__(self):
        b = Box(self.v); c = Box(churn(3)); Fin.count += 1 + 0 * c.v
def c_finalizers(n):
    keep = []
    for i in range(n * 3):
        f = Fin(i); g = Fin(f)
        if i % 5 == 0: keep.append(g)
    return len(keep), [k.v.v for k in keep][:5]
def c_callable_iter(n):
    state = [0]
    def step():
        state[0] += 1; return Box(churn(state[0])).v
    it = iter(step, n % 9 + 2)
    return list(it), next(iter(strs(2)), None), next(iter(()), Box(churn(n)).v)
def c_closures(n):
    def mk(i):
        b = Box(churn(i))
        def inner(x):
            c = Box(churn(x)); return b.v + c.v
        return inner
    fs = [mk(i) for i in range(n % 30 + 2)]
    return sum(f(i) for i, f in enumerate(fs)), sorted(range(len(fs)), key=lambda i: fs[i](i) % 5)[:4]
def c_strings(n):
    parts = [str(churn(i)) for i in range(n % 80 + 2)]
    text = "-".join(parts)
    return (len(text.split("-")), text.replace("1", str(Key(2)))[:20], text.upper()[:10], sorted(set(text))[:5], text.encode()[:8], "{0}{1}".format(*parts[:2]),
            [p.zfill(churn(3)) for p in parts[:3]], "".join(reversed(parts[:4])), text.count(str(churn(1))), str(churn(n)).join(parts[:3]))

SIZES = (3, 17, 50)

def checksum(value):
    total = 0
    for i, c in enumerate(repr(value)):
        total = (total * 31 + ord(c) * (i % 251 + 1)) % 1000000007
    return total

def run(name):
    out = []
    for n in SIZES:
        try:
            r = CASES[name](n)
        except Exception as e:
            r = (type(e).__name__,)
        out.append(checksum(r))
    return out

CASES = {k: v for k, v in list(globals().items()) if k.startswith("c_")}

EXPECTED = {
    'c_attrs': [851002645, 963666307, 99081749],
    'c_callable_iter': [396206484, 231500276, 544143978],
    'c_calls': [505264873, 769330635, 320475100],
    'c_closures': [754108654, 850839775, 215623346],
    'c_compare': [21533798, 21533798, 21533798],
    'c_descr': [1842, 58417, 1723777],
    'c_dict': [816797122, 865969506, 850414726],
    'c_exc': [616491705, 62285593, 180918307],
    'c_finalizers': [29957282, 865120311, 826400184],
    'c_hash': [488795054, 488795054, 488795054],
    'c_iter': [90978240, 402268055, 578900484],
    'c_list_ops': [397615651, 166298668, 146499767],
    'c_minmax': [749349103, 975296680, 884012147],
    'c_missing': [84577528, 613630686, 650561782],
    'c_mutate': [256265176, 944174687, 944225248],
    'c_numbers': [89876470, 676758317, 884438141],
    'c_pickle': [134170500, 781780998, 866748379],
    'c_protocols': [789072149, 62454883, 883382999],
    'c_raise': [792160020, 993058424, 204280647],
    'c_reduce': [449738671, 542913847, 173097831],
    'c_set': [675585177, 857303910, 362045210],
    'c_sort': [358025911, 743233415, 892244036],
    'c_sort_key': [358025911, 743233415, 892244036],
    'c_sort_rev': [484163856, 368406091, 909855483],
    'c_sort_tuples': [973969745, 448309634, 647299678],
    'c_sorted_gen': [344172352, 526091702, 451408173],
    'c_sorted_key': [484163856, 368406091, 909855483],
    'c_str': [760743502, 272005270, 53619933],
    'c_strings': [993476015, 742546030, 112572894],
    'c_unpack': [330967036, 805178465, 8292295],
}

if '--expected' in sys.argv:
    for name in sorted(CASES):
        print("    %r: %r," % (name, run(name)))
    sys.exit(0)

assert sorted(CASES) == sorted(EXPECTED), sorted(set(CASES) ^ set(EXPECTED))
for name in sorted(CASES):
    got = run(name)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])

# Sort after sort of a few objects made just before, with a key or a comparison
# that allocates: sooner or later a collection starts inside one, while few
# young objects are alive (it copies them then, with the usual settings).
def short_sorts(rounds, n):
    bad = 0
    for r in range(rounds):
        xs = [Key((i * 7919 + r) % 211) for i in range(n)]
        want = sorted([k.v for k in xs], key=lambda v: v % 53)
        xs.sort(key=keyf)
        if [k.v for k in xs] != want: bad += 1
        ys = [Key((i * 31 + r) % 211) for i in range(n)]
        want = sorted([k.v for k in ys], key=lambda v: v % 97)
        ys.sort()
        if [k.v for k in ys] != want: bad += 1
        zs = sorted((Key((i * 17 + r) % 211) for i in range(n)), reverse=True)
        want = sorted([(i * 17 + r) % 211 for i in range(n)], key=lambda v: v % 97, reverse=True)
        if [k.v for k in zs] != want: bad += 1
    return bad

if '--child' in sys.argv:
    assert short_sorts(4, 40) == 0
    assert short_sorts(1, 150) == 0     # (a list this long merges through a list's storage, not the stack's)
else:
    assert short_sorts(300, 40) == 0
    assert short_sorts(40, 300) == 0

# The sort itself, at every length where its merges change shape: stable, with
# and without a key, reversed, and the list as it was when a comparison fails.
def stable_reference(items, key):
    out = []
    for x in items:
        at = len(out)
        while at > 0 and key(x) < key(out[at - 1]):
            at -= 1
        out.insert(at, x)
    return out

def sort_shapes(lengths):
    for n in lengths:
        ties = [(i * 7919) % 13 for i in range(n)]
        names = [str(i) for i in range(n)]
        by_tie = lambda s: ties[int(s)]
        want = stable_reference(names, by_tie)
        assert sorted(names, key=by_tie) == want, n
        got = list(names); got.sort(key=by_tie)
        assert got == want, n
        assert sorted(names, key=by_tie, reverse=True) == stable_reference(names, lambda s: -ties[int(s)]), n
        assert sorted(names) == stable_reference(names, lambda s: s), n
        pairs = [(ties[i], names[i]) for i in range(n)]
        assert sorted(pairs) == stable_reference(pairs, lambda p: p), n
        boxes = [Box(t) for t in ties]
        ordered = sorted(boxes, key=lambda b: b.v)
        assert [b.v for b in ordered] == sorted(ties) and all(type(b) is Box for b in ordered), n
        position = {id(b): i for i, b in enumerate(boxes)}
        assert all(a.v < b.v or position[id(a)] < position[id(b)] for a, b in zip(ordered, ordered[1:])), n
        if n > 2:
            failing = list(names)
            def fails(s):
                if s == names[n // 2]: raise KeyError(s)
                return ties[int(s)]
            try:
                failing.sort(key=fails)
                assert False, n
            except KeyError:
                pass
            assert sorted(failing, key=int) == names, n

if '--child' in sys.argv:
    sort_shapes([0, 1, 2, 3, 5, 8, 17, 64, 129])
else:
    sort_shapes(list(range(0, 70)) + [127, 128, 129, 130, 255, 256, 257, 300])

# pickle.dumps() writes a value at a time, and a value with __reduce__ is
# written by calling it: Python code, in which a collection starts. What the
# dump holds from one value to the next: the fields of the instance it is
# writing (it kept copies of them in a buffer of its own), the tuple that
# __reduce__ returned (it was in the return slot, which the __reduce__ of an
# argument overwrites) and its memo, by address (of objects that the dump
# alone knew of, like those arguments: freed, the next object allocated there
# was taken for them and the pickle said one value where it meant another).
class Leaf:
    def __init__(self, v): self.v = v
    def __reduce__(self): return (Leaf, (churn(self.v),))
class Holder:                       # a plain instance: written field by field
    def __init__(self, n):
        self.a = Leaf(n); self.b = Leaf(n + 1); self.c = [Leaf(n + 2), str(n) + 'x']; self.d = Leaf(n + 3); self.e = (Leaf(n + 4), Leaf(n + 5))
class Pair:                         # its arguments have a __reduce__ of their own
    def __init__(self, a, b, tag): self.a = a; self.b = b; self.tag = tag
    def __reduce__(self): return (Pair, (Leaf(churn(self.a.v)), Leaf(churn(self.b.v)), self.tag))
class Grower:                       # adds to the dict it is a value of
    def __init__(self, d, k): self.d = d; self.k = k
    def __reduce__(self):
        for j in range(40): self.d['new%d_%d' % (self.k, j)] = churn(j)
        return (Box, (self.k,))
class Dropper:                      # empties a list that has been written already
    def __init__(self, xs, n): self.xs = xs; self.n = n
    def __reduce__(self):
        del self.xs[:]
        gc.collect()
        return (Box, (['a fresh string, %d of %d' % (j, self.n) for j in range(12)],))
class Texts:                        # strings that only the tuple it returns refers to
    def __init__(self, n): self.n = n
    def __reduce__(self):
        churn(self.n); gc.collect()
        return (Box, (['text number %d of %d' % (j, self.n) for j in range(5)],))
class Popper:                       # takes the value being written out of its dict, and puts another key in
    def __init__(self, d, n): self.d = d; self.n = n
    def __reduce__(self):
        self.d.pop('a'); self.d['b%d' % self.n] = [self.n] * 3
        gc.collect()
        return (Box, (self.n,))
def show(x):
    if type(x) is Leaf: return ('L', x.v)
    if type(x) is Holder: return ('H', show(x.a), show(x.b), show(x.c), show(x.d), show(x.e))
    if type(x) is Pair: return ('P', show(x.a), show(x.b), x.tag)
    if type(x) in (list, tuple): return [show(y) for y in x]
    if type(x) is dict: return sorted((show(k), show(v)) for k, v in x.items())
    return x

def pickled(rounds):
    import pickle
    bad = []
    for i in range(rounds):
        h = Holder(i)
        if show(pickle.loads(pickle.dumps(h))) != show(h): bad.append(('fields', i))
        p = Pair(Leaf(i), Leaf(i * 3), i)
        if show(pickle.loads(pickle.dumps(p))) != show(p): bad.append(('arguments', i))
        t = (Leaf(i), 'k%d' % i, Leaf(i + 1), [Leaf(i + 2)], (Leaf(i + 3), 'z%d' % i))
        if show(pickle.loads(pickle.dumps(t))) != show(t): bad.append(('tuple', i))
        # one string in three places, values with __reduce__ between them: one string again
        s = 'shared%d' % i
        data = [s, Pair(Leaf(i), Leaf(i + 1), i), s, 'other%d' % i, Pair(Leaf(i + 2), Leaf(i + 3), i + 1), 'more%d' % i, s]
        back = pickle.loads(pickle.dumps(data))
        if not (show(back) == show(data) and back[0] is back[2] and back[2] is back[6]): bad.append(('shared', i))
        d = {'k%d' % j: Pair(Leaf(j), Leaf(i), j) for j in range(6)}
        d['h'] = Holder(i)
        if show(pickle.loads(pickle.dumps(d))) != show(d): bad.append(('dict', i))
        # the data changed by a __reduce__: a dict that grows is an error, as it is
        # to iterate it; what was written stays written, and is not taken for what
        # is allocated where it was
        d = {'a%d' % i: i, 'b': 'x'}
        d['g'] = Grower(d, i)
        d['z'] = [i]
        try:
            pickle.dumps(d)
            bad.append(('grown', i))
        except RuntimeError as e:
            if str(e) != 'dictionary changed size during iteration' or len(d) != 44: bad.append(('grown', i, str(e)))
        # (strings long enough to be objects: the memo is of objects)
        xs = ['an old string, %d of %d' % (j, i) for j in range(12)]
        data = [xs, Dropper(xs, i), Texts(i), Texts(i + 1), 'the tail of %d' % i]
        back = pickle.loads(pickle.dumps(data))
        if not (back[0] == ['an old string, %d of %d' % (j, i) for j in range(12)] and
                back[1].v == ['a fresh string, %d of %d' % (j, i) for j in range(12)] and
                back[2].v == ['text number %d of %d' % (j, i) for j in range(5)] and
                back[3].v == ['text number %d of %d' % (j, i + 1) for j in range(5)] and back[4] == 'the tail of %d' % i):
            bad.append(('dropped', i))
        # the value being written leaves its dict (which is as large as it was): it is written whole
        d = {}
        d['a'] = [Texts(i), Popper(d, i), 'a long string, number %d' % i, Texts(i + 1), ['inner %d' % i] * 2]
        v = pickle.loads(pickle.dumps(d))['a']
        if not (v[0].v == ['text number %d of %d' % (j, i) for j in range(5)] and v[1].v == i and v[2] == 'a long string, number %d' % i and
                v[3].v == ['text number %d of %d' % (j, i + 1) for j in range(5)] and v[4] == ['inner %d' % i] * 2 and list(d) == ['b%d' % i]):
            bad.append(('popped', i))
    return bad

try:
    import pickle
    pickle = True
except ImportError:
    pickle = False
if pickle:
    got = pickled(12 if '--child' in sys.argv else 300)
    assert got == [], got[:6]


try:
    import os
except ImportError:
    os = None

if os is not None and sys.executable != '' and '--child' not in sys.argv:
    me = 'tests/723_gc_callbacks.py'
    if os.path.exists(me):
        out = '723_gc_child.txt'
        names = ['TINYPY_GC_STRESS=1', 'TINYPY_GC_EVACUATE=all', 'TINYPY_GC_VERIFY=1', 'TINYPY_GC_STACK=poison']
        if sys.platform == 'win32':
            cmd = '"' + ''.join('set ' + name + '&& ' for name in names) + '"' + sys.executable + '" ' + me + ' --child > ' + out + ' 2>&1"'
        else:
            cmd = ' '.join(names) + ' "' + sys.executable + '" ' + me + ' --child > ' + out + ' 2>&1'
        code = os.system(cmd)
        with open(out, 'r') as f:
            report = f.read()
        os.remove(out)
        assert code == 0, report
print('ok')
