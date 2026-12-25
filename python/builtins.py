def all(iterable):
    for i in iterable:
        if not i:
            return False
    return True

def any(iterable):
    for i in iterable:
        if i:
            return True
    return False

def enumerate(iterable, start=0):
    n = start
    for elem in iterable:
        yield n, elem
        n += 1

def sum(iterable, start=0):
    res = start
    for i in iterable:
        res += i
    return res

def _map1(f, iterable):
    for i in iterable:
        yield f(i)

def _mapn(f, iterables):
    for args in zip(*iterables):
        yield f(*args)

def map(f, iterable, *iterables):
    if iterables:
        return _mapn(f, (iterable,) + iterables)
    return _map1(f, iterable)

def _iter_sentinel(f, sentinel):
    while True:
        value = f()
        if value == sentinel:
            return
        yield value

def filter(f, iterable):
    if f is None:
        for i in iterable:
            if i:
                yield i
    else:
        for i in iterable:
            if f(i):
                yield i

def _zip_first(iterables):
    # strict: when the first argument ends, the others must have ended too
    for item in iterables[0]:
        yield item
    for index in range(1, len(iterables)):
        for _extra in iterables[index]:
            raise ValueError(f"zip() argument {index + 1} is longer than argument{'' if index == 1 else 's 1-'}{index if index > 1 else ' 1'}")

def _zip_other(iterator, index):
    for item in iterator:
        yield item
    raise ValueError(f"zip() argument {index + 1} is shorter than argument{'' if index == 1 else 's 1-'}{index if index > 1 else ' 1'}")

class zip:
    def __init__(self, *iterables, strict=False):
        # zip() of nothing is empty: one exhausted iterator ends the first __next__
        self.iterables = [iter(it) for it in iterables] if iterables else [iter(())]
        if strict and len(iterables) > 1:
            its = self.iterables
            self.iterables = [_zip_first(its)] + [_zip_other(its[i], i) for i in range(1, len(its))]

    def __iter__(self):
        return self

    def __next__(self):
        result = []
        for it in self.iterables:
            result.append(next(it))
        return tuple(result)

def ascii(obj):
    out = []
    for ch in repr(obj):
        code = ord(ch)
        if code < 128:
            out.append(ch)
        elif code < 256:
            out.append('\\x%02x' % code)
        elif code < 65536:
            out.append('\\u%04x' % code)
        else:
            out.append('\\U%08x' % code)
    return ''.join(out)

def reversed(iterable):
    a = list(iterable)
    a.reverse()
    return a

def sorted(iterable, key=None, reverse=False):
    a = list(iterable)
    a.sort(key=key, reverse=reverse)
    return a


def help(obj):
    if hasattr(obj, '__func__'):
        obj = obj.__func__
    # print(obj.__signature__)
    if obj.__doc__:
        print(obj.__doc__)

def complex(real, imag=0):
    import cmath
    return cmath.complex(real, imag) # type: ignore

def dir(obj) -> list[str]:
    tp_module = type(__import__('math'))
    if isinstance(obj, tp_module):
        return [k for k, _ in obj.__dict__.items()]
    names = set()
    if not isinstance(obj, type):
        obj_d = obj.__dict__
        if obj_d is not None:
            names.update([k for k, _ in obj_d.items()])
        cls = type(obj)
    else:
        cls = obj
    while cls is not None:
        names.update([k for k, _ in cls.__dict__.items()])
        cls = cls.__base__
    return sorted(list(names))

class bytearray:
    # a mutable sequence of bytes: a list of ints in range(256)
    def __init__(self, source=None, encoding=None):
        if source is None:
            self._b = []
        elif isinstance(source, int):
            self._b = [0] * source
        elif isinstance(source, str):
            if encoding is None:
                raise TypeError('string argument without an encoding')
            self._b = list(source.encode())
        elif isinstance(source, bytearray):
            self._b = list(source._b)
        else:
            self._b = [_byte(x) for x in source]

    def __len__(self):
        return len(self._b)

    def __iter__(self):
        return iter(self._b)

    def __contains__(self, item):
        return item in self._b

    def __getitem__(self, index):
        if isinstance(index, slice):
            result = bytearray()
            result._b = self._b[index]
            return result
        return self._b[index]

    def __setitem__(self, index, value):
        if isinstance(index, slice):
            self._b[index] = [_byte(x) for x in value]
        else:
            self._b[index] = _byte(value)

    def __delitem__(self, index):
        del self._b[index]

    def append(self, value):
        self._b.append(_byte(value))

    def extend(self, values):
        self._b.extend([_byte(x) for x in values])

    def insert(self, index, value):
        self._b.insert(index, _byte(value))

    def pop(self, index=-1):
        return self._b.pop(index)

    def clear(self):
        self._b.clear()

    def reverse(self):
        self._b.reverse()

    def copy(self):
        return bytearray(self)

    def decode(self, encoding='utf-8'):
        return bytes(self._b).decode()

    def hex(self):
        return bytes(self._b).hex()

    def __bytes__(self):
        return bytes(self._b)

    def __eq__(self, other):
        if isinstance(other, bytearray):
            return self._b == other._b
        if isinstance(other, bytes):
            return self._b == list(other)
        return NotImplemented

    def __add__(self, other):
        result = bytearray(self)
        result.extend(other)
        return result

    def __iadd__(self, other):
        self.extend(other)
        return self

    def __repr__(self):
        return 'bytearray(' + repr(bytes(self._b)) + ')'


def _byte(value):
    if not isinstance(value, int):
        raise TypeError("'" + type(value).__name__ + "' object cannot be interpreted as an integer")
    if value < 0 or value > 255:
        raise ValueError('byte must be in range(0, 256)')
    return value


class BaseExceptionGroup(BaseException):
    def __init__(self, message, exceptions):
        super().__init__(message, tuple(exceptions))
        self.message = message
        self.exceptions = tuple(exceptions)
        if not self.exceptions:
            raise ValueError('second argument (exceptions) must be a non-empty sequence')

    def __str__(self):
        count = len(self.exceptions)
        return self.message + ' (' + str(count) + ' sub-exception' + ('' if count == 1 else 's') + ')'

    def __repr__(self):
        return type(self).__name__ + '(' + repr(self.message) + ', ' + repr(list(self.exceptions)) + ')'

    def derive(self, exceptions):
        for exc in exceptions:
            if not isinstance(exc, Exception):
                return BaseExceptionGroup(self.message, exceptions)
        return ExceptionGroup(self.message, exceptions)

    def split(self, condition):
        if isinstance(condition, (type, tuple)):
            matches = lambda exc: isinstance(exc, condition)
        else:
            matches = condition
        if matches(self):
            return self, None
        matched = []
        rest = []
        for exc in self.exceptions:
            if isinstance(exc, BaseExceptionGroup):
                inner, other = exc.split(condition)
                if inner is not None:
                    matched.append(inner)
                if other is not None:
                    rest.append(other)
            elif matches(exc):
                matched.append(exc)
            else:
                rest.append(exc)
        return (self.derive(matched) if matched else None, self.derive(rest) if rest else None)

    def subgroup(self, condition):
        return self.split(condition)[0]


class ExceptionGroup(BaseExceptionGroup, Exception):
    pass


def _eg_split(exc, types):
    # one `except*` clause: what it takes of the raised exception, and what is left
    if exc is None:
        return None, None
    if isinstance(exc, BaseExceptionGroup):
        return exc.split(types)
    if isinstance(exc, types):
        return (ExceptionGroup('', [exc]) if isinstance(exc, Exception) else BaseExceptionGroup('', [exc])), None
    return None, exc


class _setbase:
    # shared by set and frozenset: the elements are the keys of self._a
    def __len__(self):
        return len(self._a)

    def __contains__(self, elem):
        return elem in self._a

    def __iter__(self):
        return iter(self._a.keys())

    def _new(self, elems):
        result = self._empty()
        a = result._a
        for elem in elems:
            a[elem] = None
        return result

    def copy(self):
        return self._new(self._a.keys())

    def __and__(self, other):
        if not isinstance(other, _setbase):
            return NotImplemented
        return self._new([elem for elem in self._a.keys() if elem in other])

    def __sub__(self, other):
        if not isinstance(other, _setbase):
            return NotImplemented
        return self._new([elem for elem in self._a.keys() if elem not in other])

    def __or__(self, other):
        if not isinstance(other, _setbase):
            return NotImplemented
        result = self.copy()
        a = result._a
        for elem in other:
            a[elem] = None
        return result

    def __xor__(self, other):
        if not isinstance(other, _setbase):
            return NotImplemented
        result = self._new([elem for elem in self._a.keys() if elem not in other])
        a = result._a
        for elem in other:
            if elem not in self._a:
                a[elem] = None
        return result

    def union(self, *others):
        result = self.copy()
        a = result._a
        for other in others:
            for elem in other:
                a[elem] = None
        return result

    def intersection(self, *others):
        result = self.copy()
        for other in others:
            other = other if isinstance(other, _setbase) else set(other)
            result = result._new([elem for elem in result._a.keys() if elem in other])
        return result

    def difference(self, *others):
        result = self.copy()
        for other in others:
            other = other if isinstance(other, _setbase) else set(other)
            result = result._new([elem for elem in result._a.keys() if elem not in other])
        return result

    def symmetric_difference(self, other):
        return self ^ (other if isinstance(other, _setbase) else set(other))

    def __eq__(self, other):
        if not isinstance(other, _setbase):
            return NotImplemented
        if len(self._a) != len(other._a):
            return False
        for elem in self._a.keys():
            if elem not in other._a:
                return False
        return True

    def __ne__(self, other):
        if not isinstance(other, _setbase):
            return NotImplemented
        return not self.__eq__(other)

    def __le__(self, other):
        if not isinstance(other, _setbase):
            return NotImplemented
        return self.issubset(other)

    def __lt__(self, other):
        if not isinstance(other, _setbase):
            return NotImplemented
        return len(self._a) < len(other._a) and self.issubset(other)

    def __ge__(self, other):
        if not isinstance(other, _setbase):
            return NotImplemented
        return other.issubset(self)

    def __gt__(self, other):
        if not isinstance(other, _setbase):
            return NotImplemented
        return len(self._a) > len(other._a) and other.issubset(self)

    def isdisjoint(self, other):
        for elem in other:
            if elem in self._a:
                return False
        return True

    def issubset(self, other):
        other = other if isinstance(other, _setbase) else set(other)
        for elem in self._a.keys():
            if elem not in other:
                return False
        return True

    def issuperset(self, other):
        for elem in other:
            if elem not in self._a:
                return False
        return True


class set(_setbase):
    def __init__(self, iterable=None):
        self._a = {}
        if iterable is not None:
            self.update(iterable)

    def _empty(self):
        return set()

    def add(self, elem):
        self._a[elem] = None

    def discard(self, elem):
        self._a.pop(elem, None)

    def remove(self, elem):
        del self._a[elem]

    def pop(self):
        if not self._a:
            raise KeyError('pop from an empty set')
        elem = next(iter(self._a.keys()))
        del self._a[elem]
        return elem

    def clear(self):
        self._a.clear()

    def update(self, *others):
        a = self._a
        for other in others:
            for elem in other:
                a[elem] = None

    def intersection_update(self, *others):
        self._a = self.intersection(*others)._a

    def difference_update(self, *others):
        self._a = self.difference(*others)._a

    def symmetric_difference_update(self, other):
        self._a = self.symmetric_difference(other)._a

    def __ior__(self, other):
        self.update(other)
        return self

    def __iand__(self, other):
        self._a = (self & other)._a
        return self

    def __isub__(self, other):
        self._a = (self - other)._a
        return self

    def __ixor__(self, other):
        self._a = (self ^ other)._a
        return self

    def __repr__(self):
        if len(self._a) == 0:
            return 'set()'
        return '{' + ', '.join([repr(i) for i in self._a.keys()]) + '}'


class frozenset(_setbase):
    def __init__(self, iterable=None):
        self._a = {}
        if iterable is not None:
            for elem in iterable:
                self._a[elem] = None

    def _empty(self):
        return frozenset()

    def copy(self):
        return self

    def __hash__(self):
        h = 1927868237 * (len(self._a) + 1)
        for elem in self._a.keys():
            x = hash(elem)
            h ^= (x ^ (x << 16) ^ 89869747) * 3644798167 & 0xFFFFFFFFFFFF
        return hash(h & 0xFFFFFFFFFFFF)

    def __repr__(self):
        if len(self._a) == 0:
            return 'frozenset()'
        return 'frozenset({' + ', '.join([repr(i) for i in self._a.keys()]) + '})'
