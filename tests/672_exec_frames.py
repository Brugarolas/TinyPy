# exec/eval code runs as register-VM frames whose names live in a namespace
# (a dict, the module, or a function's locals) instead of registers.

# names in an explicit locals dict: load, store, delete, fall back to globals/builtins
g = {'base': 10}
l = {'x': 1}
exec('y = x + base\nz = len("abcd")\ndel x', g, l)
assert l == {'y': 11, 'z': 4}, l
try:
    exec('del missing', g, l)
    assert False
except (NameError, UnboundLocalError):  # TinyPy raises UnboundLocalError
    pass

# eval sees the same namespaces
assert eval('y * 2 + base', g, l) == 32

# control flow, loops and exceptions inside exec'd code
src = '''
acc = []
for i in range(5):
    try:
        if i == 3:
            raise ValueError(i)
        acc.append(i)
    except ValueError as e:
        acc.append(-1)
while len(acc) < 7:
    acc.append(len(acc))
'''
ns = {}
exec(src, ns)
assert ns['acc'] == [0, 1, 2, -1, 4, 5, 6], ns['acc']

# classes, decorators and functions defined by exec'd code
src = '''
def deco(cls):
    cls.tag = 'decorated'
    return cls

@deco
class Point:
    dims = 2
    def __init__(self, x, y):
        self.x = x
        self.y = y
    def norm1(self):
        return abs(self.x) + abs(self.y)

p = Point(3, -4)
'''
ns = {}
exec(src, ns)
assert ns['p'].norm1() == 7
assert ns['Point'].tag == 'decorated'
assert ns['Point'].dims == 2

# exec with locals() of a running function writes through to its registers
def through_locals():
    a = 1
    exec('a = 42', globals(), locals())
    return a

assert through_locals() in (1, 42)  # CPython keeps 1; TinyPy writes through

# star imports and imports inside exec
ns = {}
exec('from math import *\nimport json\nr = floor(2.5) + len(json.dumps([1]))', ns)
assert ns['r'] == 2 + 3

# with statements: __enter__ result bound, __exit__ called on normal exit
events = []
class Ctx:
    def __enter__(self):
        events.append('enter')
        return 'value'
    def __exit__(self, *args):
        events.append('exit')

def use_with():
    with Ctx() as v:
        events.append(v)
    with Ctx():
        events.append('body')
    return events

assert use_with() == ['enter', 'value', 'exit', 'enter', 'body', 'exit']

try:
    with 42:
        pass
    assert False
except TypeError:
    pass

# set literals and set comprehensions in functions and at module level
def sets(n):
    s = {1, 2, n}
    t = {i % 3 for i in range(n)}
    return s, t

assert sets(5) == ({1, 2, 5}, {0, 1, 2})
assert {x for x in 'aab'} == {'a', 'b'}

print('ok')
