"""General descriptors: precedence, binding, exceptions and reentrant calls."""
import gc

events = []


class Field:
    def __get__(self, obj, owner):
        events.append(("get", obj, owner))
        if obj is None:
            return self
        return obj._value

    def __set__(self, obj, value):
        events.append(("set", obj, value))
        obj._value = value

    def __delete__(self, obj):
        events.append(("delete", obj))
        del obj._value


field = Field()


class Base:
    value = field


class Child(Base):
    def parent_value(self):
        return super().value


obj = Child()
obj.__dict__["value"] = "shadow"
obj.value = 12
assert obj.value == 12
assert events[-1] == ("get", obj, Child)
assert Child.value is field
assert events[-1] == ("get", None, Child)
assert obj.parent_value() == 12
assert events[-1] == ("get", obj, Child)
assert obj.__dict__["value"] == "shadow"
del obj.value
assert events[-1] == ("delete", obj)
assert not hasattr(obj, "_value")
Child.value = 99  # Rebind the class attribute without invoking field.__set__.
assert Child.value == 99 and Base.value is field


class NonData:
    def __get__(self, obj, owner=None):
        return (obj, owner)


class NonDataChild(NonData):
    pass


nondata = NonDataChild()


class Holder:
    x = nondata


h = Holder()
assert h.x == (h, Holder)
assert Holder.x == (None, Holder)
h.x = 8
assert h.x == 8
del h.x
assert h.x == (h, Holder)
h.x = field  # Descriptors in an instance dictionary are ordinary values.
assert h.x is field
del h.x
# Special methods are looked up on the type, not on the descriptor instance.
nondata.__get__ = lambda *args: "wrong"
nondata.__set__ = lambda *args: events.append("wrong")
assert h.x == (h, Holder)
h.x = 23
assert h.x == 23


class SetOnly:
    def __set__(self, obj, value):
        obj.saved = value


class WriteOnly:
    x = SetOnly()


w = WriteOnly()
assert w.x is WriteOnly.x
w.__dict__["x"] = "visible"  # No __get__: the instance still wins on reads.
w.x = 31
assert w.saved == 31 and w.x == "visible"
try:
    del w.x
    assert False
except AttributeError:
    pass
assert w.x == "visible"


class DeleteOnly:
    def __get__(self, obj, owner):
        return 42

    def __delete__(self, obj):
        obj.deleted = True


class Deletable:
    x = DeleteOnly()


d = Deletable()
d.__dict__["x"] = "shadow"
assert d.x == 42
try:
    d.x = 1
    assert False
except AttributeError:
    pass
del d.x
assert d.deleted


class CallableDescriptor:
    def __get__(self, obj, owner):
        return lambda: (obj, owner)


class CallableHolder:
    method = CallableDescriptor()


c = CallableHolder()
for _ in range(80):
    assert c.method() == (c, CallableHolder)
    assert CallableHolder.method() == (None, CallableHolder)


class Missing:
    def __get__(self, obj, owner):
        raise AttributeError("missing value")


class Fallback:
    x = Missing()

    def __getattr__(self, name):
        return "fallback: " + name


f = Fallback()
for _ in range(80):
    assert f.x == "fallback: x"


class Raising:
    def __get__(self, obj, owner):
        raise ValueError("get failed")

    def __set__(self, obj, value):
        events.append("set failed")
        raise ValueError("set failed")


class Errors:
    x = Raising()


e = Errors()
for _ in range(80):
    try:
        e.x
        assert False
    except ValueError as exc:
        assert str(exc) == "get failed"
    before = len(events)
    try:
        e.x = 4
        assert False
    except ValueError as exc:
        assert str(exc) == "set failed"
    assert len(events) == before + 1  # A failed setter must never be retried.


class StaticSlots:
    @staticmethod
    def __get__(descriptor, obj, owner):
        return owner

    @staticmethod
    def __set__(obj, value):
        obj.saved = value


class ClassSlots:
    @classmethod
    def __set__(cls, obj, value):
        obj.saved = (cls, value)


class Decorated:
    x = StaticSlots()
    y = ClassSlots()


decorated = Decorated()
assert decorated.x is Decorated and Decorated.x is Decorated
decorated.x = 9
assert decorated.saved == 9
decorated.y = 11
assert decorated.saved == (ClassSlots, 11)


class CallableSetter:
    def __call__(self, obj, value):
        obj.saved = value + 1


class BoundSetter:
    def __get__(self, descriptor, owner):
        return lambda obj, value: setattr(obj, "saved", value + 2)


class CustomSlots:
    __set__ = CallableSetter()


class CustomHolder:
    x = CustomSlots()


custom = CustomHolder()
custom.x = 10
assert custom.saved == 11
CustomSlots.__set__ = BoundSetter()
custom.x = 10
assert custom.saved == 12


class BrokenBinding:
    def __get__(self, descriptor, owner):
        raise ValueError("binding failed")


CustomSlots.__set__ = BrokenBinding()
try:
    custom.x = 10
    assert False
except ValueError as exc:
    assert str(exc) == "binding failed"
assert custom.saved == 12


class Collecting:
    def __get__(self, obj, owner):
        # Reallocate both dictionaries holding the descriptor and its methods,
        # then collect while the old descriptor is still executing.
        owner.x = 19
        for i in range(50):
            setattr(owner, "extra" + str(i), i)
            setattr(Collecting, "extra" + str(i), i)
        gc.collect()
        return obj.saved + 1


class Collected:
    x = Collecting()


collected = Collected()
collected.saved = 7
assert collected.x == 8
assert collected.x == 19
