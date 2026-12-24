class _MissingType:
    def __repr__(self):
        return 'MISSING'

MISSING = _MissingType()

class FrozenInstanceError(AttributeError):
    pass

class Field:
    def __init__(self, default, default_factory, init, repr, compare):
        self.name = None
        self.type = None
        self.default = default
        self.default_factory = default_factory
        self.init = init
        self.repr = repr
        self.compare = compare

    def __repr__(self):
        return f"Field(name={self.name!r},type={self.type!r},default={self.default!r},default_factory={self.default_factory!r},init={self.init!r},repr={self.repr!r},compare={self.compare!r})"

def field(*, default=MISSING, default_factory=MISSING, init=True, repr=True, compare=True, hash=None, metadata=None, kw_only=False):
    if default is not MISSING and default_factory is not MISSING:
        raise ValueError('cannot specify both default and default_factory')
    return Field(default, default_factory, init, repr, compare)

def _collect_fields(cls: type):
    # the fields of the dataclasses among the bases, then the class's own annotations
    fields = {}
    for base in reversed(cls.__mro__[1:]):
        inherited = base.__dict__.get('__dataclass_fields__')
        if inherited is not None:
            fields.update(inherited)
    cls_d = cls.__dict__
    for name, annotation in cls.__annotations__.items():
        default = cls_d.get(name, MISSING)
        if isinstance(default, Field):
            f = default
            if f.default is MISSING:
                delattr(cls, name)
            else:
                setattr(cls, name, f.default)
        else:
            if isinstance(default, (list, dict, set)):
                raise ValueError(f"mutable default {type(default)} for field {name} is not allowed: use default_factory")
            f = Field(default, MISSING, True, True, True)
        f.name = name
        f.type = annotation
        fields[name] = f
    return fields

def _dataclass__init__(self, *args, **kwargs):
    cls = type(self)
    fields = cls.__dataclass_fields__
    frozen = cls.__dataclass_frozen__
    values = self.__dict__ if frozen else None
    i = 0   # index into args
    count = 0
    for name, f in fields.items():
        if f.init:
            count += 1
            if name in kwargs:
                if i < len(args) and count <= i:
                    raise TypeError(f"{cls.__name__} got multiple values for argument {name!r}")
                value = kwargs.pop(name)
            elif i < len(args):
                value = args[i]
                i += 1
            elif f.default is not MISSING:
                value = f.default
            elif f.default_factory is not MISSING:
                value = f.default_factory()
            else:
                raise TypeError(f"{cls.__name__} missing required argument {name!r}")
        elif f.default_factory is not MISSING:
            value = f.default_factory()
        elif f.default is not MISSING:
            value = f.default
        else:
            continue
        if frozen:
            values[name] = value
        else:
            setattr(self, name, value)
    if len(args) > i:
        raise TypeError(f"{cls.__name__} takes {count} positional arguments but {len(args)} were given")
    if len(kwargs) > 0:
        raise TypeError(f"{cls.__name__} got an unexpected keyword argument {next(iter(kwargs))!r}")
    post_init = getattr(self, '__post_init__', None)
    if post_init is not None:
        post_init()

def _dataclass__repr__(self):
    obj_d = self.__dict__
    args: list = [f"{name}={obj_d[name]!r}" for name, f in type(self).__dataclass_fields__.items() if f.repr]
    return f"{type(self).__name__}({', '.join(args)})"

def _compared(obj):
    return tuple([getattr(obj, name) for name, f in type(obj).__dataclass_fields__.items() if f.compare])

def _dataclass__eq__(self, other):
    if type(self) is not type(other):
        return NotImplemented
    return _compared(self) == _compared(other)

def _dataclass__ne__(self, other):
    if type(self) is not type(other):
        return NotImplemented
    return _compared(self) != _compared(other)

def _dataclass__lt__(self, other):
    if type(self) is not type(other):
        return NotImplemented
    return _compared(self) < _compared(other)

def _dataclass__le__(self, other):
    if type(self) is not type(other):
        return NotImplemented
    return _compared(self) <= _compared(other)

def _dataclass__gt__(self, other):
    if type(self) is not type(other):
        return NotImplemented
    return _compared(self) > _compared(other)

def _dataclass__ge__(self, other):
    if type(self) is not type(other):
        return NotImplemented
    return _compared(self) >= _compared(other)

def _dataclass__hash__(self):
    return hash(_compared(self))

def _frozen__setattr__(self, name, value):
    raise FrozenInstanceError(f"cannot assign to field {name!r}")

def _frozen__delattr__(self, name):
    raise FrozenInstanceError(f"cannot delete field {name!r}")

def _process(cls: type, init, repr, eq, order, frozen, unsafe_hash):
    assert type(cls) is type
    fields = _collect_fields(cls)
    cls.__dataclass_fields__ = fields
    cls.__dataclass_frozen__ = frozen
    cls.__match_args__ = tuple([name for name, f in fields.items() if f.init])
    cls_d = cls.__dict__
    has_default = False
    for name, f in fields.items():
        if not f.init:
            continue
        if f.default is not MISSING or f.default_factory is not MISSING:
            has_default = True
        elif has_default:
            raise TypeError(f"non-default argument {name!r} follows default argument")
    if init and '__init__' not in cls_d:
        cls.__init__ = _dataclass__init__
    if repr and '__repr__' not in cls_d:
        cls.__repr__ = _dataclass__repr__
    if eq:
        if '__eq__' not in cls_d:
            cls.__eq__ = _dataclass__eq__
        if '__ne__' not in cls_d:
            cls.__ne__ = _dataclass__ne__
    if order:
        cls.__lt__ = _dataclass__lt__
        cls.__le__ = _dataclass__le__
        cls.__gt__ = _dataclass__gt__
        cls.__ge__ = _dataclass__ge__
    if frozen:
        cls.__setattr__ = _frozen__setattr__
        cls.__delattr__ = _frozen__delattr__
    if (frozen and eq) or unsafe_hash:
        if '__hash__' not in cls_d:
            cls.__hash__ = _dataclass__hash__
    return cls

def dataclass(cls=None, *, init=True, repr=True, eq=True, order=False, unsafe_hash=False, frozen=False, match_args=True, kw_only=False, slots=False):
    def wrap(cls):
        return _process(cls, init, repr, eq, order, frozen, unsafe_hash)
    if cls is None:
        return wrap
    return wrap(cls)

def is_dataclass(obj) -> bool:
    cls = obj if type(obj) is type else type(obj)
    return hasattr(cls, '__dataclass_fields__')

def fields(obj) -> tuple:
    cls = obj if type(obj) is type else type(obj)
    if not hasattr(cls, '__dataclass_fields__'):
        raise TypeError('must be called with a dataclass type or instance')
    return tuple(cls.__dataclass_fields__.values())

def _asdict_value(value):
    if type(value) is not type and hasattr(type(value), '__dataclass_fields__'):
        return asdict(value)
    if isinstance(value, list):
        return [_asdict_value(v) for v in value]
    if isinstance(value, tuple):
        return tuple([_asdict_value(v) for v in value])
    if isinstance(value, dict):
        return {k: _asdict_value(v) for k, v in value.items()}
    return value

def asdict(obj) -> dict:
    if type(obj) is type or not hasattr(type(obj), '__dataclass_fields__'):
        raise TypeError('asdict() should be called on dataclass instances')
    return {name: _asdict_value(getattr(obj, name)) for name in type(obj).__dataclass_fields__}

def astuple(obj) -> tuple:
    if type(obj) is type or not hasattr(type(obj), '__dataclass_fields__'):
        raise TypeError('astuple() should be called on dataclass instances')
    values = []
    for name in type(obj).__dataclass_fields__:
        value = getattr(obj, name)
        if type(value) is not type and hasattr(type(value), '__dataclass_fields__'):
            value = astuple(value)
        values.append(value)
    return tuple(values)

def replace(obj, **changes):
    cls = type(obj)
    for name, f in cls.__dataclass_fields__.items():
        if f.init and name not in changes:
            changes[name] = getattr(obj, name)
    return cls(**changes)
