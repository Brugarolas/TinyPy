class cache:
    def __init__(self, f):
        self.f = f
        self.cache = {}

    def __call__(self, *args):
        if args not in self.cache:
            self.cache[args] = self.f(*args)
        return self.cache[args]
    
class lru_cache:
    def __init__(self, maxsize=128):
        self.maxsize = maxsize
        self.cache = {}

    def __call__(self, f):
        def wrapped(*args):
            if args in self.cache:
                res = self.cache.pop(args)
                self.cache[args] = res
                return res
            
            res = f(*args)
            if self.maxsize is not None and len(self.cache) >= self.maxsize:
                first_key = next(iter(self.cache))
                self.cache.pop(first_key)
            self.cache[args] = res
            return res
        return wrapped

    
def reduce(function, sequence, initial=...):
    it = iter(sequence)
    if initial is ...:
        try:
            value = next(it)
        except StopIteration:
            raise TypeError("reduce() of empty sequence with no initial value")
    else:
        value = initial
    for element in it:
        value = function(value, element)
    return value

class partial:
    def __init__(self, f, *args, **kwargs):
        self.f = f
        if not callable(f):
            raise TypeError("the first argument must be callable")
        self.args = args
        self.kwargs = kwargs

    def __call__(self, *args, **kwargs):
        kwargs.update(self.kwargs)
        return self.f(*self.args, *args, **kwargs)

WRAPPER_ASSIGNMENTS = ('__module__', '__name__', '__qualname__', '__doc__')
WRAPPER_UPDATES = ('__dict__',)

def update_wrapper(wrapper, wrapped, assigned=WRAPPER_ASSIGNMENTS, updated=WRAPPER_UPDATES):
    for attr in assigned:
        try:
            value = getattr(wrapped, attr)
        except AttributeError:
            continue
        try:
            setattr(wrapper, attr, value)
        except (AttributeError, TypeError):
            pass
    try:
        wrapper.__wrapped__ = wrapped
    except (AttributeError, TypeError):
        pass
    return wrapper

def wraps(wrapped, assigned=WRAPPER_ASSIGNMENTS, updated=WRAPPER_UPDATES):
    def decorator(wrapper):
        return update_wrapper(wrapper, wrapped, assigned, updated)
    return decorator

def total_ordering(cls):
    defined = [name for name in ('__lt__', '__le__', '__gt__', '__ge__') if name in cls.__dict__]
    if not defined:
        raise ValueError('must define at least one ordering operation: < > <= >=')
    root = defined[0]
    if root == '__lt__':
        if '__gt__' not in defined: cls.__gt__ = lambda self, other: not (self < other or self == other)
        if '__le__' not in defined: cls.__le__ = lambda self, other: self < other or self == other
        if '__ge__' not in defined: cls.__ge__ = lambda self, other: not self < other
    elif root == '__le__':
        if '__ge__' not in defined: cls.__ge__ = lambda self, other: not self <= other or self == other
        if '__lt__' not in defined: cls.__lt__ = lambda self, other: self <= other and not self == other
        if '__gt__' not in defined: cls.__gt__ = lambda self, other: not self <= other
    elif root == '__gt__':
        if '__lt__' not in defined: cls.__lt__ = lambda self, other: not (self > other or self == other)
        if '__ge__' not in defined: cls.__ge__ = lambda self, other: self > other or self == other
        if '__le__' not in defined: cls.__le__ = lambda self, other: not self > other
    else:
        if '__le__' not in defined: cls.__le__ = lambda self, other: not self >= other or self == other
        if '__gt__' not in defined: cls.__gt__ = lambda self, other: self >= other and not self == other
        if '__lt__' not in defined: cls.__lt__ = lambda self, other: not self >= other
    return cls

def cmp_to_key(mycmp):
    class K:
        def __init__(self, obj):
            self.obj = obj
        def __lt__(self, other):
            return mycmp(self.obj, other.obj) < 0
        def __gt__(self, other):
            return mycmp(self.obj, other.obj) > 0
        def __eq__(self, other):
            return mycmp(self.obj, other.obj) == 0
        def __le__(self, other):
            return mycmp(self.obj, other.obj) <= 0
        def __ge__(self, other):
            return mycmp(self.obj, other.obj) >= 0
    return K

class cached_property:
    def __init__(self, func):
        self.func = func
        self.name = func.__name__

    def __get__(self, instance, owner=None):
        if instance is None:
            return self
        value = self.func(instance)
        instance.__dict__[self.name] = value
        return value

