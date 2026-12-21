# Python attribute hooks, including warmed interpreter/JIT caches.
import gc

log = []

class Logged:
    def __init__(self):
        self.value = 7

    def __setattr__(self, name, value):
        log.append(('set', name, value))
        object.__setattr__(self, name, value)
        return 42  # assignment ignores the hook's return value

    def __getattribute__(self, name):
        log.append(('get', name))
        if name == 'virtual':
            return 99
        if name == 'broken':
            raise ValueError('get failed')
        return object.__getattribute__(self, name)

    def __getattr__(self, name):
        log.append(('missing', name))
        return 'fallback:' + name

    def __delattr__(self, name):
        log.append(('del', name))
        object.__delattr__(self, name)

    @property
    def failing(self):
        raise AttributeError('from descriptor')

    def method(self):
        return self.value

x = Logged()
assert log == [('set', 'value', 7)]
assert x.value == 7 and x.virtual == 99
assert x.absent == 'fallback:absent'
assert x.failing == 'fallback:failing'
assert getattr(x, 'virtual') == 99
assert hasattr(x, 'virtual')
try:
    x.broken
    assert False
except ValueError:
    pass
try:
    object.__getattribute__(x, 'absent')
    assert False
except AttributeError:
    pass
try:
    object.__getattribute__(x, 'failing')
    assert False
except AttributeError:
    pass
setattr(x, 'value', 8)
assert x.method() == 8
assert ('get', 'method') in log
assert ('get', 'value') in log
del x.value
assert ('del', 'value') in log
assert x.value == 'fallback:value'
# Special hook dispatch ignores attributes installed on the instance.
object.__setattr__(x, '__getattribute__', lambda name: -100)
object.__setattr__(x, '__setattr__', lambda name, value: None)
x.value = 9
assert x.value == 9

class ViaSuper(Logged):
    def __getattribute__(self, name):
        return super().__getattribute__(name)
    def __setattr__(self, name, value):
        super().__setattr__(name, value)

assert ViaSuper().value == 7

# A method load must observe the getter just like a plain attribute load.
class CallableHook:
    def real(self):
        return 1
    def __getattribute__(self, name):
        if name == 'real':
            return lambda: 23
        return object.__getattribute__(self, name)

def call_method(obj):
    return obj.real()

for i in range(600):
    assert call_method(CallableHook()) == 23

class Base:
    def method(self):
        return 10
class Child(Base):
    pass

obj = Child()
obj.value = 3

def access(obj):
    return obj.value, obj.method()

def store(obj, n):
    obj.value = n

for i in range(600):
    store(obj, 3)
    assert access(obj) == (3, 10)

def custom_get(self, name):
    if name == 'value':
        return 50
    if name == 'method':
        return lambda: 60
    return object.__getattribute__(self, name)

def custom_set(self, name, value):
    object.__setattr__(self, name, value + 1)

Base.__getattribute__ = custom_get
Base.__setattr__ = custom_set
for i in range(600):
    store(obj, 5)
    assert access(obj) == (50, 60)
assert object.__getattribute__(obj, 'value') == 6
del Base.__getattribute__
del Base.__setattr__
for i in range(600):
    store(obj, 4)
    assert access(obj) == (4, 10)

# Hooks themselves follow descriptor binding rules.
class StaticHooks:
    @staticmethod
    def __getattribute__(name):
        return name + '!'
    @staticmethod
    def __setattr__(name, value):
        log.append((name, value))

s = StaticHooks()
assert s.hello == 'hello!'
s.foo = 12
assert log[-1] == ('foo', 12)

class HookDescriptor:
    def __get__(self, obj, owner):
        gc.collect()
        return lambda name: ('bound', name)
class DescriptorHook:
    __getattribute__ = HookDescriptor()

assert DescriptorHook().hello == ('bound', 'hello')

class Missing:
    @staticmethod
    def __getattr__(name):
        return name
assert Missing().unknown == 'unknown'

# Cached descriptor failures use the same fallback binding as generic access.
class FailingDescriptor:
    def __get__(self, obj, owner):
        raise AttributeError('missing')
class StaticFallback:
    value = FailingDescriptor()
    @staticmethod
    def __getattr__(name):
        return name

def descriptor_read(obj):
    return obj.value
for i in range(600):
    assert descriptor_read(StaticFallback()) == 'value'

print('attribute hooks ok')
