"""Comprehension targets are local to the comprehension; several for/if clauses."""

EXPECTED = {
    'no_clobber': '([0, 1, 2], 10)',
    'no_leak': 'NameError',
    'global_after': "([0, 1], 'module-x')",
    'global_before_after': "('module-x', [0, 1], 'module-x')",
    'two_for': '[(1, 0), (2, 0), (2, 1)]',
    'three_for_if': '[1, 4, 4, 4]',
    'flatten': '[1, 3]',
    'two_ifs': '[1, 5, 7, 11, 13, 17, 19]',
    'dict_comp': "{'b': 1, 'c': 2}",
    'set_two_for': '[0, 1, 2, 3, 4]',
    'nested_dict': '{0: {0: 0, 1: 0}, 1: {0: 0, 1: 1}}',
    'nested_list': '[[2, 4], [6]]',
    'nested_same_name': '[[], [0], [0, 1]]',
    'iter_outer_scope': '([5, 6], 5)',
    'lambda_in_comp': '[2, 2, 2]',
    'genexpr_in_comp': '[0, 7]',
    'genexpr_free_k': '[30, 70]',
    'tuple_targets': '([(1, 2), (3, 4)], [3], [1])',
    'walrus_in_comp': '([2, 4], 4)',
    'walrus_acc': '([1, 3, 6], 6)',
    'method_target_self': '[2, 3, 1]',
    'underscore': '([0, 1, 2], [0, 0])',
    'dict_items': "(['a1', 'b2'], ['a', 'b'])",
    'ternary_element': '[0, 1, -2, 3]',
    'lambda_commas': '3',
    'transpose': '[[1, 4], [2, 5], [3, 6]]',
    'set_dict': "(True, {'a': 97, 'b': 98})",
    'in_generator': '[0, 2, 4]',
    'lambda_in_first_iter': '[3, 2, 1]',
    'outer_free': '[[0, 0, 0], [0, 1, 2], [0, 2, 4]]',
    'reuse_name': "[0, 1, 2, 'a', 'b', None]",
    'in_loop': '[[0, 1], 0, [1, 2], 1]',
    'exception_inside': 'zde',
    'mixed_clauses': '[(0, 0), (2, 0), (2, 1)]',
    'comp_in_genexpr': '{0: [], 1: [0], 2: [0, 1]}',
    'dict_two_for': "(['0a', '0b', '1a', '1b'], {0: 'b', 1: 'b'})",
    'comp_iter_comp': '[[], [0], [0, 1]]',
    'comp_in_lambda': '[2, 4]',
    'comp_in_filter': '[2, 3]',
    'locals_hidden': "['a', 'r']",
    'module_level': "EXC NameError name 'MODR' is not defined",
    'module_two_for': "[(0, 'x'), (0, 'y'), (1, 'x'), (1, 'y')]",
    'module_lambda': '[2, 2, 2]',
    'module_leak': 'NameError',
    'class_level': '([2, 4], {1: 1, 2: 2}, False)',
    'outline_loop': '([[0, 0, 0], set(), [0, 1, 2], {0}, [0, 2, 4], {0, 1}], 2)',
    'outline_leak': 'NameError',
    'eval_comp': '[0, 2, 4]',
    'eval_comp2': '[(0, 0), (0, 1), (1, 0), (1, 1)]',
    'outline_while': '([0, 1, 2, 3, 4], 2)',
}

def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

G = 100
x = 'module-x'

def c1():
    x = 10
    r = [x for x in range(3)]
    return r, x
case('no_clobber', c1)

def c2():
    r = [q for q in range(3)]
    try:
        return q
    except NameError:
        return 'NameError'
case('no_leak', c2)

def c3():
    r = [x for x in range(2)]
    return r, x
case('global_after', c3)

def c4():
    a = x
    r = [x for x in range(2)]
    return a, r, x
case('global_before_after', c4)

def c5():
    return [(a, b) for a in range(3) for b in range(a)]
case('two_for', c5)

def c6():
    return [a * b * c for a in range(1, 3) for b in range(1, 3) for c in range(1, 3) if (a + b + c) % 2]
case('three_for_if', c6)

def c7():
    return [v for row in [[1, 2], [3], []] for v in row if v != 2]
case('flatten', c7)

def c8():
    return [x for x in range(20) if x % 2 if x % 3]
case('two_ifs', c8)

def c9():
    return {k: v for k, v in zip('abc', range(3)) if v}
case('dict_comp', c9)

def c10():
    return sorted({a + b for a in range(3) for b in range(3)})
case('set_two_for', c10)

def c11():
    return {a: {b: a * b for b in range(2)} for a in range(2)}
case('nested_dict', c11)

def c12():
    return [[y * 2 for y in x] for x in [[1, 2], [3]]]
case('nested_list', c12)

def c13():
    return [[x for x in range(x)] for x in range(3)]
case('nested_same_name', c13)

def c14():
    x = 5
    return [x for x in [x, x + 1]], x
case('iter_outer_scope', c14)

def c15():
    return [f() for f in [lambda: i for i in range(3)]]
case('lambda_in_comp', c15)

def c16():
    return [sum(v * k for v in row) for k, row in enumerate([[1, 2], [3, 4]])]
case('genexpr_in_comp', c16)

def c17():
    k = 10
    return [sum(v * k for v in row) for row in [[1, 2], [3, 4]]]
case('genexpr_free_k', c17)

def c18():
    return [(i, j) for i, j in [(1, 2), (3, 4)]], [a + b for (a, b) in [(1, 2)]], [h for h, *t in [(1, 2, 3)]]
case('tuple_targets', c18)

def c19():
    return [y for x in range(3) if (y := x * 2) > 1], y
case('walrus_in_comp', c19)

def c20():
    total = 0
    return [total := total + v for v in [1, 2, 3]], total
case('walrus_acc', c20)

class K:
    def m(self, others):
        return [self.v for self in others] + [self.v]
    def __init__(self, v): self.v = v
case('method_target_self', lambda: K(1).m([K(2), K(3)]))

def c22():
    return [_ for _ in range(3)], [0 for _ in range(2)]
case('underscore', c22)

def c23():
    d = {'a': 1, 'b': 2}
    return sorted([k + str(v) for k, v in d.items()]), sorted(k for k in d)
case('dict_items', c23)

def c24():
    return [x if x % 2 else -x for x in range(4)]
case('ternary_element', c24)

def c25():
    return [lambda a, b: a + b for _ in range(1)][0](1, 2)
case('lambda_commas', c25)

def c26():
    m = [[1, 2, 3], [4, 5, 6]]
    return [[row[i] for row in m] for i in range(3)]
case('transpose', c26)

def c27():
    return {x for x in 'hello' if x != 'l'} == set('heo'), {c: ord(c) for c in 'ab'}
case('set_dict', c27)

def c28():
    def gen():
        yield from [x * 2 for x in range(3)]
    return list(gen())
case('in_generator', c28)

def c29():
    data = [3, 1, 2]
    return [x for x in sorted(data, key=lambda v: -v)]
case('lambda_in_first_iter', c29)

def c30():
    n = 3
    return [[i * j for j in range(n)] for i in range(n)]
case('outer_free', c30)

def c31():
    return [x for x in range(3)] + [x for x in 'ab'] + [x for x in [None]]
case('reuse_name', c31)

def c32():
    r = []
    for x in range(2):
        r.append([x + y for y in range(2)])
        r.append(x)
    return r
case('in_loop', c32)

def c33():
    try:
        return [1 / v for v in [1, 0]]
    except ZeroDivisionError:
        return 'zde'
case('exception_inside', c33)

def c34():
    return [(yv, xv) for xv in range(2) for yv in range(xv, 3) if yv != 1 for zv in [xv] if zv == xv]
case('mixed_clauses', c34)

def c35():
    return dict((k, [v for v in range(k)]) for k in range(3))
case('comp_in_genexpr', c35)

def c36():
    return [str(i) + s for i in range(2) for s in 'ab'], {i: s for i in range(2) for s in 'ab'}
case('dict_two_for', c36)

def c37():
    return [[a for a in range(b)] for b in [c for c in range(3)]]
case('comp_iter_comp', c37)

def c38():
    f = lambda xs: [v * 2 for v in xs]
    return f([1, 2])
case('comp_in_lambda', c38)

def c39():
    xs = [1, 2, 3]
    return [v for v in xs if v in [w for w in xs if w > 1]]
case('comp_in_filter', c39)

def c40():
    return locals_keys()
def locals_keys():
    a = 1
    r = [i for i in range(2)]
    return sorted(locals())
case('locals_hidden', c40)

case('module_level', lambda: MODR)
MODR = ([x for x in range(3)], x, [G + i for i in range(2)])
MOD2 = [(a, b) for a in range(2) for b in 'xy']
case('module_two_for', lambda: MOD2)
MOD3 = [f() for f in [lambda: i for i in range(3)]]
case('module_lambda', lambda: MOD3)
try:
    i
    check('module_leak', 'leaked')
except NameError:
    check('module_leak', 'NameError')
class C:
    xs = [1, 2]
    ys = [v * 2 for v in xs]
    zs = {v: v for v in xs}
case('class_level', lambda: (C.ys, C.zs, hasattr(C, 'v')))
OUT = []
for i in range(3):
    OUT.append([i * j for j in range(3)])
    OUT.append({j for j in range(i)})
case('outline_loop', lambda: (OUT, i))
try:
    j
    check('outline_leak', 'leaked')
except NameError:
    check('outline_leak', 'NameError')
case('eval_comp', lambda: eval('[v * 2 for v in range(3)]'))
case('eval_comp2', lambda: eval('[(a, b) for a in range(2) for b in range(2)]'))
k = 0
while k < 2:
    Z = [k for k in range(5)]
    k += 1
case('outline_while', lambda: (Z, k))
