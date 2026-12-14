import gc


def toggle(values, index):
    values[index] = not values[index]


def toggle_many(values, count):
    i = 0
    while i < count:
        toggle(values, 0)
        i += 1
    return values[0]


def toggle_loop(values, count):
    i = 0
    while i < count:
        values[0] = not values[0]
        i += 1
    return values[0]


def call_loop(values, count):
    return toggle_loop(values, count)


for i in range(40):
    assert toggle_many([False], 101) is True
    assert call_loop([True], 101) is False

calls = []


class Truth:
    def __bool__(self):
        calls.append('truth')
        gc.collect()
        return True


class BadTruth:
    def __bool__(self):
        calls.append('error')
        raise ValueError('truth failed')


for run in [toggle_many, call_loop]:
    for value in [0, 7, None, '', [1], Truth()]:
        expected = not value
        calls.clear()
        assert run([value], 101) is expected
        assert len(calls) == (1 if isinstance(value, Truth) else 0)
    calls.clear()
    values = [BadTruth()]
    try:
        run(values, 101)
        assert False
    except ValueError:
        pass
    assert calls == ['error']
    assert isinstance(values[0], BadTruth)
    try:
        run([], 1)
        assert False
    except IndexError:
        pass

values = [False, True]
for i in range(100):
    toggle(values, -1)
assert values == [False, True]


# A failed guard after an earlier iteration's write resumes at that read,
# without restarting the loop and toggling the preceding item twice.
def toggle_three(values):
    i = 0
    while i < 3:
        values[i] = not values[i]
        i += 1


def call_three(values):
    toggle_three(values)


for i in range(40):
    values = [False, False, False]
    call_three(values)
    assert values == [True, True, True]

calls.clear()
values = [False, Truth(), False]
call_three(values)
assert values == [True, False, True]
assert calls == ['truth']

calls.clear()
values = [False, BadTruth(), False]
try:
    call_three(values)
    assert False
except ValueError:
    pass
assert values[0] is True
assert isinstance(values[1], BadTruth)
assert values[2] is False
assert calls == ['error']
