class _Placeholder:
    def __init__(self, *args, **kwargs):
        pass
    def __getitem__(self, *args):
        return self
    def __call__(self, *args, **kwargs):
        return self
    def __and__(self, other):
        return self
    def __or__(self, other):
        return self
    def __xor__(self, other):
        return self


_PLACEHOLDER = _Placeholder()

Sequence = _PLACEHOLDER
List = _PLACEHOLDER
Dict = _PLACEHOLDER
Tuple = _PLACEHOLDER
Set = _PLACEHOLDER
Any = _PLACEHOLDER
Union = _PLACEHOLDER
Optional = _PLACEHOLDER
Callable = _PLACEHOLDER
Type = _PLACEHOLDER
TypeAlias = _PLACEHOLDER
NewType = _PLACEHOLDER

ClassVar = _PLACEHOLDER

Literal = _PLACEHOLDER
LiteralString = _PLACEHOLDER

Iterable = _PLACEHOLDER
Generator = _PLACEHOLDER
Iterator = _PLACEHOLDER

Hashable = _PLACEHOLDER

TypeVar = _PLACEHOLDER
ParamSpec = _PLACEHOLDER
Self = _PLACEHOLDER

Protocol = object
Generic = object
Never = object

TYPE_CHECKING = False

# decorators
overload = lambda x: x
override = lambda x: x
final = lambda x: x

# exhaustiveness checking
assert_never = lambda x: x

TypedDict = dict
NotRequired = _PLACEHOLDER
ReadOnly = _PLACEHOLDER
Required = _PLACEHOLDER
TypeIs = _PLACEHOLDER
TypeGuard = _PLACEHOLDER

cast = lambda _, val: val

class NamedTuple(tuple):
    # class Point(NamedTuple): x: int; y: int = 0
    _fields = ()
    _field_defaults = {}

    def __init_subclass__(cls):
        fields = tuple(cls.__annotations__.keys())
        defaults = {}
        cls_d = cls.__dict__
        for index, name in enumerate(fields):
            if name in cls_d:
                defaults[name] = cls_d[name]
            elif defaults:
                raise TypeError('Non-default namedtuple field ' + name + ' cannot follow default field')
            setattr(cls, name, _named_field(index))
        cls._fields = fields
        cls._field_defaults = defaults

    def __new__(cls, *args, **kwargs):
        fields = cls._fields
        defaults = cls._field_defaults
        if len(args) > len(fields):
            raise TypeError(cls.__name__ + '() takes ' + str(len(fields)) + ' positional arguments but ' + str(len(args)) + ' were given')
        values = list(args)
        for index in range(len(args), len(fields)):
            name = fields[index]
            if name in kwargs:
                values.append(kwargs.pop(name))
            elif name in defaults:
                values.append(defaults[name])
            else:
                raise TypeError(cls.__name__ + '() missing required argument: ' + repr(name))
        if kwargs:
            raise TypeError(cls.__name__ + '() got an unexpected keyword argument ' + repr(list(kwargs)[0]))
        return tuple.__new__(cls, values)

    def __repr__(self):
        return type(self).__name__ + '(' + ', '.join([name + '=' + repr(value) for name, value in zip(self._fields, self)]) + ')'

    def _asdict(self):
        return dict(zip(self._fields, self))

    def _replace(self, **kwargs):
        values = [kwargs.pop(name, value) for name, value in zip(self._fields, self)]
        if kwargs:
            raise ValueError('Got unexpected field names: ' + repr(list(kwargs)))
        return type(self)(*values)

    @classmethod
    def _make(cls, iterable):
        return cls(*iterable)

def _named_field(index):
    return property(lambda self: self[index])

