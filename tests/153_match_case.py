"""Value patterns compare with ==: literals and dotted names. A bare name
captures instead (it matches anything), and `_` is the fallback."""


class Box:
    def __init__(self, value):
        self.value = value


def matches(subject, candidate):
    box = Box(candidate)
    match subject:
        case box.value:
            return True
        case _:
            return False


# A dotted name is a value, whatever it holds: no capture, no structural match.
for _ in range(80):
    assert matches(42, 42)
    assert not matches(42, 43)
    assert matches(1, 1.0)
    assert matches(1, True)
    assert matches(None, None)
    assert not matches(None, False)
    assert matches("a long string built at runtime", " ".join(["a long string", "built at runtime"]))
    assert matches([1, 2], [1, 2])
    assert not matches([1, 2], [2, 1])
    assert matches((1, 2), (1, 2))
    assert matches({"key": 3}, {"key": 3})


events = []


def subject():
    events.append("subject")
    return [1, 2]


class Candidates:
    def __getattr__(self, label):
        events.append(label)
        return [0] if label == "first" else [1, 2]


candidates = Candidates()
match subject():
    case candidates.first:
        assert False
    case candidates.second:
        events.append("matched")
    case candidates.unreached:
        assert False
    case _:
        assert False
assert events == ["subject", "first", "second", "matched"]

# A bare name captures the subject and always matches.
def capture(subject):
    match subject:
        case 0:
            return "zero"
        case other:
            return ("other", other)


assert capture(0) == "zero"
assert capture(5) == ("other", 5)
assert capture([1]) == ("other", [1])

fallback = "unchanged"
match 5:
    case 6:
        fallback = "wrong"
assert fallback == "unchanged"


class Value:
    def __init__(self, value):
        self.value = value

    def __eq__(self, other):
        events.append("eq")
        return self.value == other.value

    def __ne__(self, other):
        return not self == other


events.clear()
assert matches(Value(7), Value(7))
assert not matches(Value(7), Value(8))
assert events == ["eq", "eq"]


class NeverEqual:
    def __eq__(self, other):
        events.append("never equal")
        return False

    def __ne__(self, other):
        return True


# Identity must not bypass __eq__, including after warming up the function.
value = NeverEqual()
events.clear()
for _ in range(80):
    assert not matches(value, value)
assert events == ["never equal"] * 80


class Truth:
    def __init__(self, value):
        self.value = value

    def __bool__(self):
        events.append("bool")
        return self.value


class RichEqual:
    def __init__(self, value):
        self.value = value

    def __eq__(self, other):
        events.append("rich eq")
        return Truth(self.value)

    def __ne__(self, other):
        return not self == other


events.clear()
assert matches(RichEqual(True), 1)
assert not matches(RichEqual(False), 1)
assert events == ["rich eq", "bool", "rich eq", "bool"]


class RaisingTruth:
    def __bool__(self):
        raise ValueError("truth conversion failed")


class EqualWithRaisingTruth:
    def __eq__(self, other):
        return RaisingTruth()

    def __ne__(self, other):
        return False


try:
    matches(EqualWithRaisingTruth(), 1)
    assert False
except ValueError as exc:
    assert str(exc) == "truth conversion failed"


class RaisingEqual:
    def __eq__(self, other):
        raise ValueError("equality failed")

    def __ne__(self, other):
        return False


value = RaisingEqual()
try:
    matches(value, value)
    assert False
except ValueError as exc:
    assert str(exc) == "equality failed"


class ReflectedEqual:
    def __eq__(self, other):
        return other == 123

    def __ne__(self, other):
        return not self == other


assert matches(123, ReflectedEqual())
assert not matches(456, ReflectedEqual())
