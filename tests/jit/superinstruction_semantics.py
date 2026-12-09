# Focused semantic checks for candidate JIT superinstructions. Keep these
# observable contracts independent of whether a site is fused or interpreted.
HOT = 60

events = []


def mark(label, value):
    events.append(label)
    return value


# Global and method calls preserve argument-before-callee effects, exceptions,
# and dynamic rebinding after their call sites are hot.
GLOBAL_OFFSET = 4


def global_target(value):
    events.append("global-call")
    if value == 99:
        raise ValueError("global boom")
    return value + GLOBAL_OFFSET


def alternate_global_target(value):
    events.append("rebound-global")
    return value * 2.0


def call_global(n):
    total = 0
    for i in range(n):
        total += global_target(mark("global-arg", i))
    return total


class Worker:
    def __init__(self, base):
        self.base = base

    def apply(self, value):
        events.append("method-call")
        if value == 99:
            raise ValueError("method boom")
        return self.base + value


def alternate_apply(self, value):
    events.append("rebound-method")
    return self.base - value


def call_method(worker, n):
    total = 0
    for i in range(n):
        total += worker.apply(mark("method-arg", i))
    return total


worker = Worker(10)
for _ in range(HOT):
    events.clear()
    assert call_global(3) == 15
    assert events == ["global-arg", "global-call"] * 3
    events.clear()
    assert call_method(worker, 3) == 33
    assert events == ["method-arg", "method-call"] * 3

global_target = alternate_global_target
events.clear()
assert call_global(3) == 6.0
assert events == ["global-arg", "rebound-global"] * 3
global_target = lambda value: value + 1
assert call_global(3) == 6
global_target = alternate_global_target

# Check an exception crossing the hot global-call site.
def failing_global_target(value):
    events.append("failing-global")
    if value == 99:
        raise ValueError("global boom")
    return value + GLOBAL_OFFSET


global_target = failing_global_target
try:
    call_global(100)
    assert False, "expected ValueError from global call"
except ValueError as exc:
    assert str(exc) == "global boom"
assert events[-2:] == ["global-arg", "failing-global"]
global_target = alternate_global_target

Worker.apply = alternate_apply
events.clear()
assert call_method(worker, 3) == 27
events.clear()
worker.apply = lambda value: value * 3.0
assert call_method(worker, 3) == 9.0
assert events == ["method-arg"] * 3


def failing_method(self, value):
    events.append("failing-method")
    if value == 99:
        raise ValueError("method boom")
    return value


Worker.apply = failing_method
del worker.apply
events.clear()
try:
    call_method(worker, 100)
    assert False, "expected ValueError from method call"
except ValueError as exc:
    assert str(exc) == "method boom"
assert events[-2:] == ["method-arg", "failing-method"]
Worker.apply = lambda self, value: self.base + value


def zero_global():
    events.append("global-zero")
    return 17


def zero_global_call():
    return zero_global()


for _ in range(HOT):
    events.clear()
    assert zero_global_call() == 17
    assert events == ["global-zero"]
zero_global = lambda: 18
assert zero_global_call() == 18


def failing_zero_global():
    raise ValueError("global zero boom")


zero_global = failing_zero_global
try:
    zero_global_call()
    assert False, "expected global zero-argument call error"
except ValueError as exc:
    assert str(exc) == "global zero boom"


class ZeroArgWorker:
    def run(self):
        events.append("zero-call")
        return 12


def zero_arg_call(worker):
    return worker.run()


zero_worker = ZeroArgWorker()
for _ in range(HOT):
    events.clear()
    assert zero_arg_call(zero_worker) == 12
    assert events == ["zero-call"]
ZeroArgWorker.run = lambda self: 13
assert zero_arg_call(zero_worker) == 13
zero_worker.run = lambda: 14
assert zero_arg_call(zero_worker) == 14


def failing_zero_call():
    raise ValueError("zero call boom")


zero_worker.run = failing_zero_call
try:
    zero_arg_call(zero_worker)
    assert False, "expected zero-argument call error"
except ValueError as exc:
    assert str(exc) == "zero call boom"


# Attribute/subscript reads feed arithmetic in source order; both reads and
# arithmetic remain correct across operand-type changes and failures.
class Cell:
    pass


class AddProbe:
    def __init__(self, value):
        self.value = value

    def __add__(self, other):
        events.append("add")
        if self.value == -1:
            raise ValueError("add boom")
        return self.value + other


def read_and_add(cell, values, index):
    return cell.value + values[mark("read-index", index)]


cell = Cell()
cell.value = 5
values = [10, 20]
values_alias = values
for _ in range(HOT):
    events.clear()
    assert read_and_add(cell, values, 1) == 25
    assert events == ["read-index"]
cell.value = AddProbe(7)
values_alias[1] = 2.5
events.clear()
assert read_and_add(cell, values, 1) == 9.5
assert events == ["read-index", "add"]
cell.value = AddProbe(-1)
try:
    read_and_add(cell, values, 0)
    assert False, "expected arithmetic failure"
except ValueError as exc:
    assert str(exc) == "add boom"
try:
    cell.value = 1
    read_and_add(cell, values, 10)
    assert False, "expected IndexError"
except IndexError:
    pass


# Arithmetic results are written only after Python's RHS/target evaluation
# order; aliases observe the same attribute and subscript mutations.
WRITE_LEFT = 2
WRITE_RIGHT = 3
WRITE_DELTA = 4
write_cell = Cell()
write_slots = [10]
cell_alias = write_cell
slots_alias = write_slots


def attribute_target():
    events.append("attribute-target")
    return write_cell


def sequence_target():
    events.append("sequence-target")
    return write_slots


def write_arithmetic():
    attribute_target().value = mark("attribute-left", WRITE_LEFT) + mark("attribute-right", WRITE_RIGHT)
    sequence_target()[mark("store-index", 0)] = sequence_target()[mark("read-index", 0)] + mark("delta", WRITE_DELTA)
    return write_cell.value, write_slots[0]


write_order = [
    "attribute-left", "attribute-right", "attribute-target",
    "sequence-target", "read-index", "delta",
    "sequence-target", "store-index",
]
for _ in range(HOT):
    events.clear()
    previous = slots_alias[0]
    assert write_arithmetic() == (5, previous + 4)
    assert events == write_order
    assert cell_alias.value == 5 and slots_alias[0] == previous + 4
WRITE_LEFT = 2.5
WRITE_RIGHT = 0.5
WRITE_DELTA = 1.25
write_slots[0] = 1.5
events.clear()
assert write_arithmetic() == (3.0, 2.75)
assert type(cell_alias.value) is float and type(slots_alias[0]) is float
assert events == write_order
WRITE_DELTA = "not addable"
previous = write_slots[0]
events.clear()
try:
    write_arithmetic()
    assert False, "expected TypeError before subscript store"
except TypeError:
    pass
assert write_slots[0] == previous
assert events == write_order[:6]
WRITE_DELTA = 1.25


def increment_attribute(target):
    target.value += 1
    return target.value


def increment_item(target):
    target[0] += 1
    return target[0]


counter = Cell()
counter.value = 0
counter_items = [0]
for i in range(HOT):
    assert increment_attribute(counter) == i + 1
    assert increment_item(counter_items) == i + 1
counter.value = 1.5
counter_items[0] = 2.5
assert increment_attribute(counter) == 2.5
assert increment_item(counter_items) == 3.5


class StoreProbe:
    def __init__(self, value):
        self.value = value

    def __getitem__(self, index):
        events.append("read")
        return self.value

    def __setitem__(self, index, value):
        events.append("write")
        self.value = value


probe = StoreProbe(AddProbe(5))
events.clear()
assert increment_item(probe) == 6
assert events == ["read", "add", "write", "read"]
probe.value = AddProbe(-1)
events.clear()
try:
    increment_item(probe)
    assert False, "expected arithmetic error before store"
except ValueError as exc:
    assert str(exc) == "add boom"
assert events == ["read", "add"]


# Iterator unpack handles changing pair representations, preserves iteration
# side effects, and propagates unpack/iterator errors at the failing element.
def unpack_pairs(pairs):
    total = 0
    seen = []
    for left, right in pairs:
        events.append("unpacked")
        total += left + right
        seen.append((left, right))
    return total, seen


for _ in range(HOT):
    assert unpack_pairs([(1, 2), [3, 4], (5.0, 6.0)])[0] == 21.0


def pair_stream():
    events.append("yield-first")
    yield (2, 3)
    events.append("yield-second")
    yield [4, 5]


events.clear()
assert unpack_pairs(pair_stream()) == (14, [(2, 3), (4, 5)])
assert events == ["yield-first", "unpacked", "yield-second", "unpacked"]
events.clear()
try:
    unpack_pairs([(1, 2), (3,)])
    assert False, "expected wrong-arity ValueError"
except ValueError:
    pass
assert events == ["unpacked"]


def broken_pairs():
    yield (1, 2)
    raise RuntimeError("iterator boom")


try:
    unpack_pairs(broken_pairs())
    assert False, "expected iterator error"
except RuntimeError as exc:
    assert str(exc) == "iterator boom"


# List/dict comprehension arithmetic keeps per-element effect order, duplicate
# key behavior, type transitions, and exceptions.
def list_arithmetic(items):
    return [mark("list-item", item) + 1 for item in items]


def dict_arithmetic(items):
    return {mark("dict-key", item): mark("dict-value", item * 2) + 1 for item in items}


for _ in range(HOT):
    events.clear()
    assert list_arithmetic([1, 2, 3]) == [2, 3, 4]
    assert events == ["list-item"] * 3
    events.clear()
    assert dict_arithmetic([1, 2, 1]) == {1: 3, 2: 5}
    assert events == ["dict-key", "dict-value"] * 3
assert list_arithmetic([1.5, 2.5]) == [2.5, 3.5]
assert dict_arithmetic([1.5, 2.5]) == {1.5: 4.0, 2.5: 6.0}


def checked_item(item):
    events.append(item)
    if item == 2:
        raise ValueError("comprehension boom")
    return item


def failing_comprehension(items):
    return [checked_item(item) + 1 for item in items]


events.clear()
try:
    failing_comprehension([1, 2, 3])
    assert False, "expected comprehension error"
except ValueError as exc:
    assert str(exc) == "comprehension boom"
assert events == [1, 2]


# Attribute and subscript truth tests re-read mutable values and invoke generic
# truthiness after the access; exceptions escape without taking the other arm.
class TrackedTruth:
    def __init__(self, value):
        self.value = value

    def __bool__(self):
        events.append("bool")
        if self.value == "error":
            raise RuntimeError("truth boom")
        return bool(self.value)


class Holder:
    pass


def attribute_branch(holder):
    if holder.flag:
        return "yes"
    return "no"


def subscript_branch(items, index):
    if items[mark("branch-index", index)]:
        return "yes"
    return "no"


holder = Holder()
holder.flag = 0
branch_items = [0]
branch_alias = branch_items
for _ in range(HOT):
    assert attribute_branch(holder) == "no"
    holder.flag = 1
    assert attribute_branch(holder) == "yes"
    holder.flag = 0
    assert subscript_branch(branch_items, 0) == "no"
    branch_items[0] = 1
    assert subscript_branch(branch_items, 0) == "yes"
    branch_items[0] = 0
holder.flag = TrackedTruth(0)
events.clear()
assert attribute_branch(holder) == "no"
assert events == ["bool"]
holder.flag = TrackedTruth([1])
assert attribute_branch(holder) == "yes"
branch_alias[0] = TrackedTruth(0)
events.clear()
assert subscript_branch(branch_items, 0) == "no"
assert events == ["branch-index", "bool"]
branch_alias[0] = TrackedTruth("error")
events.clear()
try:
    subscript_branch(branch_items, 0)
    assert False, "expected truthiness error"
except RuntimeError as exc:
    assert str(exc) == "truth boom"
assert events == ["branch-index", "bool"]
try:
    subscript_branch(branch_items, 5)
    assert False, "expected branch IndexError"
except IndexError:
    pass


# A single hot subscript/arithmetic site must survive type changes and preserve
# exceptions from either operation.
def subscript_plus_one(items, index):
    return items[index] + 1

def subscript_divide(items, divisor):
    return items[0] / divisor

def subscript_floor(items, divisor):
    return items[0] // divisor

def subscript_mod(items, divisor):
    return items[0] % divisor

def subscript_power(items, exponent):
    return items[0] ** exponent

def subscript_shift(items, amount):
    return items[0] << amount

def subscript_bitwise(items, mask):
    return items[0] & mask

def subscript_right_shift(items, amount):
    return items[0] >> amount

def subscript_or(items, mask):
    return items[0] | mask

def subscript_xor(items, mask):
    return items[0] ^ mask

def reverse_subscript_floor(items, value):
    return value // items[0]

def subscript_matmul(items, value):
    return items[0] @ value

def subscript_nonadjacent(items, index):
    return items[index] + 12345

def subscript_nonadjacent_mul(items, index):
    return items[index] * 2.5

def subscript_nonadjacent_power(items, index):
    return items[index] ** 123

def subscript_nonadjacent_call(items, index, function):
    return items[index] + function()

def subscript_nested_multiply(items, index, value):
    return items[index] + (value * 2)

def subscript_nested_add(items, index, value):
    return items[index] + (value + 12345)

def subscript_nested_divide(items, index, value):
    return items[index] + (12345 // value)

def subscript_before_store(items, divisor):
    result = items[0] // divisor
    return result + 1

for _ in range(HOT):
    assert subscript_divide([12], 3) == 4.0
    assert subscript_floor([12], 5) == 2
    assert subscript_mod([12], 5) == 2
    assert subscript_power([3], 3) == 27
    assert subscript_shift([3], 2) == 12
    assert subscript_bitwise([15], 6) == 6
    assert subscript_right_shift([12], 2) == 3
    assert subscript_or([9], 6) == 15
    assert subscript_xor([9], 6) == 15
    assert reverse_subscript_floor([5], 12) == 2
    assert subscript_nonadjacent([5], 0) == 12350
    assert subscript_nonadjacent_mul([4], 0) == 10.0
    assert subscript_nonadjacent_power([1], 0) == 1
    assert subscript_nonadjacent_call([2], 0, lambda: 3) == 5
    assert subscript_nested_multiply([5], 0, 4) == 13
    assert subscript_nested_add([5], 0, 4) == 12354
    assert subscript_nested_divide([5], 0, 5) == 2474
    assert subscript_before_store([12], 5) == 3
assert subscript_floor([-12], 5) == -3
assert subscript_mod([-12], 5) == 3
try:
    subscript_divide([12], 0)
    assert False, "expected division by zero"
except ZeroDivisionError:
    pass
try:
    subscript_floor([12], 0)
    assert False, "expected floor division by zero"
except ZeroDivisionError:
    pass

class DivisionProbe:
    def __floordiv__(self, value):
        events.append("floor")
        return value + 10

    def __pow__(self, value):
        events.append("pow")
        raise ValueError("power boom")

    def __matmul__(self, value):
        events.append("matmul")
        return value + 20

events.clear()
assert subscript_floor([DivisionProbe()], 3) == 13
assert events == ["floor"]
events.clear()
try:
    subscript_power([DivisionProbe()], 3)
    assert False, "expected power error"
except ValueError as exc:
    assert str(exc) == "power boom"
assert events == ["pow"]
events.clear()
try:
    subscript_nonadjacent_power([DivisionProbe()], 0)
    assert False, "expected nonadjacent power error"
except ValueError as exc:
    assert str(exc) == "power boom"
assert events == ["pow"]
for _ in range(HOT):
    events.clear()
    assert subscript_matmul([DivisionProbe()], 3) == 23
    assert events == ["matmul"]


for _ in range(HOT):
    assert subscript_plus_one([4], 0) == 5
assert subscript_plus_one([2.5], 0) == 3.5
assert subscript_plus_one({0: 8}, 0) == 9


class SubscriptProbe:
    def __getitem__(self, index):
        events.append("getitem")
        if index == 1:
            raise IndexError("getitem boom")
        return AddProbe(index)

events.clear()
assert subscript_nonadjacent(SubscriptProbe(), 2) == 12347
assert events == ["getitem", "add"]
events.clear()
try:
    subscript_nonadjacent(SubscriptProbe(), -1)
    assert False, "expected nonadjacent arithmetic error"
except ValueError as exc:
    assert str(exc) == "add boom"
assert events == ["getitem", "add"]
events.clear()
try:
    subscript_nonadjacent(SubscriptProbe(), 1)
    assert False, "expected nonadjacent getitem error"
except IndexError as exc:
    assert str(exc) == "getitem boom"
assert events == ["getitem"]
events.clear()
def rhs_value():
    events.append("rhs")
    return 3
assert subscript_nonadjacent_call(SubscriptProbe(), 2, rhs_value) == 5
assert events == ["getitem", "rhs", "add"]

class MultiplyProbe:
    def __init__(self, fails):
        self.fails = fails

    def __mul__(self, value):
        events.append("multiply")
        if self.fails:
            raise ValueError("multiply boom")
        return value + 1

events.clear()
assert subscript_nested_multiply(SubscriptProbe(), 2, MultiplyProbe(False)) == 5
assert events == ["getitem", "multiply", "add"]

events.clear()
try:
    subscript_nested_multiply(SubscriptProbe(), 2, MultiplyProbe(True))
    assert False, "expected intermediate arithmetic error"
except ValueError as exc:
    assert str(exc) == "multiply boom"
assert events == ["getitem", "multiply"]
events.clear()
try:
    subscript_nested_multiply(SubscriptProbe(), 1, MultiplyProbe(True))
    assert False, "expected getitem error before intermediate arithmetic"
except IndexError as exc:
    assert str(exc) == "getitem boom"
assert events == ["getitem"]
events.clear()
assert subscript_nested_multiply(SubscriptProbe(), 2, 1.5) == 5.0
assert events == ["getitem", "add"]
assert subscript_nested_add([1.5], 0, 2.5) == 12349.0
try:
    subscript_nested_divide([5], 0, 0)
    assert False, "expected intermediate division by zero"
except ZeroDivisionError:
    pass


events.clear()
assert subscript_plus_one(SubscriptProbe(), 2) == 3
assert events == ["getitem", "add"]
events.clear()
try:
    subscript_plus_one(SubscriptProbe(), 1)
    assert False, "expected getitem error"
except IndexError as exc:
    assert str(exc) == "getitem boom"
assert events == ["getitem"]
events.clear()
try:
    subscript_plus_one(SubscriptProbe(), -1)
    assert False, "expected arithmetic error"
except ValueError as exc:
    assert str(exc) == "add boom"
assert events == ["getitem", "add"]


def attribute_plus_one(value):
    return value.value + 1


cell.value = 4
for _ in range(HOT):
    assert attribute_plus_one(cell) == 5
cell.value = 2.5
assert attribute_plus_one(cell) == 3.5
cell.value = AddProbe(7)
events.clear()
assert attribute_plus_one(cell) == 8
assert events == ["add"]
cell.value = AddProbe(-1)
events.clear()
try:
    attribute_plus_one(cell)
    assert False, "expected attribute arithmetic error"
except ValueError as exc:
    assert str(exc) == "add boom"
assert events == ["add"]
del cell.value
try:
    attribute_plus_one(cell)
    assert False, "expected AttributeError"
except AttributeError:
    pass


# The same specialized iterator site may later see dict keys or generic pairs.
def sum_pairs(items):
    result = 0
    for left, right in items:
        result += left + right
    return result


for _ in range(HOT):
    assert sum_pairs({1: 2, 3: 4}.items()) == 10
assert sum_pairs({(1, 2): 0, (3, 4): 0}) == 10
assert sum_pairs([(2, 3), [4, 5]]) == 14
try:
    sum_pairs([(1, 2), (3,)])
    assert False, "expected unpack error"
except ValueError:
    pass

print("superinstruction semantics: ok")
