# A dict, a set or a list is registered for finalization when it takes its
# first block outside the heap, not when it is created (an empty dict and a
# list whose items are inside the object own nothing). Every way to a first
# block has to say so, or the block is never freed: the first store, a
# literal, a copy, update, a comprehension, keywords, JSON, pickle, the set
# operations; for a list, growing out of the object, a repetition, a slice, a
# sort, a change of item kind. Builds with asserts count the blocks
# (gc.stats()): each of these, done and dropped, must give every block back.
# Everywhere else this only checks that they all work.
import gc
import pickle

try:
    parse, stringify = JSON.parse, JSON.stringify
except NameError:                              # CPython
    import json
    parse, stringify = json.loads, json.dumps

STRESS = hasattr(gc, 'stats') and gc.stats()['threshold'] < 20000


class Sub(dict):
    pass


class SubList(list):
    pass


class SubSet(set):
    pass


class Key:
    def __init__(self, v):
        self.v = v
    def __hash__(self):
        return self.v % 5
    def __eq__(self, other):
        return self.v == other.v


def kw(**k):
    return k


def dicts(i):
    total = 0
    a = {}; a[i] = 1
    b = {}; b[i] = 1; b['k'] = 2
    c = {}
    for j in range(7):
        c[i + j] = j
    d = {i: 1}
    e = {i: 1, 'x': 2, 'y': 3}
    f = {i: 1, 'x': 2, 'y': 3, 'z': 4, 'w': 5, 'v': 6, 'u': 7}
    g = dict(e)
    h = e.copy(); h['new'] = 1
    m = {}; m.update(a); m.update(f)
    n = {**a, **b}
    o = {k: i for k in 'abcdef'}
    p = {k: i for k in 'a'}
    q = kw(a=i); r = kw(a=i, b=2, c=3); s = kw()
    t = dict([(i, 1), (i + 1, 2)])
    u = dict(a=i, b=2)
    v = dict.fromkeys('ab', i) if hasattr(dict, 'fromkeys') else {'a': i, 'b': i}
    w = a | f
    x = {}; x |= b
    y = Sub(); y[i] = 1; y['k'] = 2
    z = {}; z[Key(i)] = 1; z[Key(i + 5)] = 2; z[Key(i + 10)] = 3
    aa = {}; aa[i] = 1; del aa[i]; aa['again'] = 2
    ab = {}; ab[i] = 1; ab[i + 1] = 2; ab.clear(); ab[i] = 3
    ac = {}; ac.setdefault(i, []).append(1)
    ad = {}; ad[i] = 1; ad.pop(i); ad.popitem() if ad else None
    ae = parse('{"a": %d, "b": [1, 2, 3], "c": {"d": {}, "e": {"f": 1}}}' % i)
    af = pickle.loads(pickle.dumps({'a': i, 'b': {'c': {}, 'd': {i: 1}}, 'e': {i, i + 1}}))
    ag = parse(stringify(f if not isinstance(i, int) else {'k%d' % j: j for j in range(i % 9)}))
    for part in (a, b, c, d, e, f, g, h, m, n, o, p, q, r, s, t, u, v, w, x, y, z, aa, ab, ac, ad, ae, af, ag):
        total += len(part)
    assert ae['c']['e']['f'] == 1 and af['b']['d'][i] == 1 and z[Key(i + 5)] == 2
    return total


def sets(i):
    total = 0
    a = set(); a.add(i)
    b = {i}
    c = {i, i + 1, i + 2, i + 3, i + 4, i + 5, i + 6}
    d = set(c); d.add('more')
    e = frozenset(c)
    f = set([i, i + 1]); g = set('abc'); h = set(range(i % 11))
    m = a | c; n = c & d; o = c - a; p = c ^ h
    q = set(); q |= c
    r = set(c); r &= h
    s = set(c); s -= a
    t = set(c); t ^= h
    u = set(); u.update(c, g)
    v = set(c); v.intersection_update(h)
    w = set(c); w.difference_update(a)
    x = set(c); x.symmetric_difference_update(g)
    y = c.union(g, h); z = c.intersection(d); aa = c.difference(a); ab = c.symmetric_difference(g)
    ac = c.copy(); ac.discard(i); ac.clear(); ac.add(1)
    ad = {k for k in 'abcd'}; ae = {k for k in 'a'}
    af = SubSet(); af.add(i); af.add(i + 1)
    ag = set(); ag.add(i); ag.discard(i); ag.add(i + 1)
    ah = frozenset(); ai = frozenset([i]); aj = e | ai; ak = e & frozenset(h)
    al = {}.keys() | c; am = {i: 1, 'k': 2}.keys() & c; an = set({i: 1, 2: 3}.items())
    for part in (a, b, c, d, e, f, g, h, m, n, o, p, q, r, s, t, u, v, w, x, y, z, aa, ab, ac, ad, ae, af, ag, ah, ai, aj, ak, al, am, an):
        total += len(part)
    return total


def lists(i):
    total = 0
    a = []; a.append(i)
    b = [i, i]; b.append('x')                  # out of the object
    c = [i, i + 1, i + 2, i + 3]; c.append(i)
    d = []
    for j in range(i % 40):
        d.append(j)
    e = [None] * (i % 7); f = [i] * 50; g = ['s'] * 3
    h = d[1:]; m = d[:]; n = d[::2]; o = d + f; p = list(d); q = d.copy()
    r = [j for j in range(i % 9)]; s = [str(j) for j in range(3)]; t = [j * 0.5 for j in range(5)]
    u = [i, i]; u.append(1.5)                  # a change of item kind
    v = [1, 2, 3, 4, 5, 6]; v.append('general')
    w = [1.5] * 20; w[3] = None
    x = sorted(f); y = sorted(['b', 'a', 'c'] * 50, key=lambda k: k + '!'); z = sorted(s)
    aa = [str(j % 7) for j in range(300)]; aa.sort(key=lambda k: -len(k)); aa.sort()
    ab = list(range(20)); ab.reverse(); ab.insert(0, 'x'); ab.extend(d); ab.extend('abc')
    ac = list(d); ac.clear(); ac.append(1)
    ad = list(f)
    while ad:
        ad.pop()
    ad.append(i)
    ae = list(f); del ae[:]; ae += [1, 2, 3, 4, 5]
    af = list(f); af[2:10] = [0]; af[1:1] = d; af *= 2
    ag = SubList(); ag.append(i); ag.extend(f)
    ah = parse('[[], [1], [1, 2, 3, 4, 5, 6, 7, 8, 9], ["a", [null, [1.5, "b"]]]]')
    ai = pickle.loads(pickle.dumps([[], [i], list(range(30)), ['a', [None, [1.5]]]]))
    aj = list((i, i + 1, i + 2, i + 3, i + 4)); ak = list('abcdefghij'); al = list({i: 1, 2: 3})
    am = [[], [], []]; am[0].append(am[1]); am[1].append(1)
    an = 'a b c d e f g'.split(' '); ao = list(map(str, d)); ap = list(zip(d, d))
    aq = [i] * 3; aq2 = aq * 0; ar = d * 3
    # sorted in place while their items are inside the object: they come back in a buffer
    at = [i + 2, i, i + 1]; at.sort()
    au = [3, 1, 2, 0]; au.sort(); au.append(9)
    av = ['b', 'a']; av.sort(); aw = [2.5, 1.5]; aw.sort(key=lambda k: -k)
    ax = [i, i - 1]; ax.sort(); ax.sort(reverse=True)
    assert at == [i, i + 1, i + 2] and au == [0, 1, 2, 3, 9] and av == ['a', 'b'] and aw == [2.5, 1.5] and ax == [i, i - 1]
    for part in (a, b, c, d, e, f, g, h, m, n, o, p, q, r, s, t, u, v, w, x, y, z, aa, ab, ac, ad, ae, af, ag, ah, ai, aj, ak, al, am, an, ao, ap, aq, aq2, ar, at, au, av, aw, ax):
        total += len(part)
    assert y[0] == 'a' and aa[0] == '0' and ah[3][1][1][1] == 'b' and ai[2][29] == 29
    return total


def rounds(n):
    total = 0
    for i in range(n):
        total += dicts(i) + sets(i) + lists(i)
    return total


expected = rounds(40)
assert expected == rounds(40)                  # the same work, the same sizes

if hasattr(gc, 'stats') and 'dict_blocks' in gc.stats():
    # Once first: what the run itself keeps for good (a cache that grows a
    # step) is there before the count.
    N = 60 if STRESS else 400
    assert rounds(N) > 0
    def blocks():
        gc.collect()
        stats = gc.stats()                     # itself a dict with two blocks, each time
        return stats['dict_blocks'], stats['list_blocks']
    before = blocks()
    assert rounds(N) > 0
    after = blocks()
    assert after == before, (before, after)

# What was never given a block is not in the finalizer tables at all.
if hasattr(gc, 'stats'):
    gc.collect()
    held = gc.stats()['finalizable_objects']
    keep = [({}, [], set(), [i, i], frozenset(), [i + 1, i]) for i in range(2000)]
    assert gc.stats()['finalizable_objects'] < held + 100, (held, gc.stats()['finalizable_objects'])
    for a, b, c, d, e, f in keep[:1000]:
        a['k'] = 1; b.append(1); c.add(1); d.append(1)
        f.sort()                     # sorted in place: its items left the object
    gc.collect()                     # (the lists each sort worked in are gone)
    grown = gc.stats()['finalizable_objects']
    assert held + 5000 <= grown < held + 5200, (held, grown)      # the dict, the three lists and the set of each
    del keep
print('ok')
