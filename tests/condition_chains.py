# Conditions compile `and`, `or` and `not` to chains of jumps (compiler.c,
# Ctx__emit_cond). Each operand must still be evaluated at most once, in
# order, with its truth tested once, exactly as when the value is built.

log = []


class B:
    def __init__(self, name, value):
        self.name = name
        self.value = value

    def __bool__(self):
        log.append(self.name)
        return self.value


def run(f):
    del log[:]
    result = f()
    return result, list(log)


T = lambda name: B(name, True)
F = lambda name: B(name, False)


def if_and():
    if T('a') and F('b') and T('c'):
        return 1
    return 0


def if_or():
    if F('a') or F('b') or T('c') or T('d'):
        return 1
    return 0


def if_not():
    if not T('a'):
        return 1
    elif not (F('b') or F('c')):
        return 2
    return 0


def nested():
    if (T('a') or T('b')) and not (F('c') and T('d')) and (F('e') or (T('f') and T('g'))):
        return 1
    return 0


def mixed_values(x, limit):
    if x <= limit and (x % 12 == 1 or not x % 12 == 5):
        return 1
    return 0


def while_loop():
    n = 0
    while n < 5 and not n == 3:
        n += 1
    return n


def ternary():
    return 'y' if F('a') or T('b') else 'n'


def comprehension():
    return [i for i in range(10) if i % 2 == 0 and not i % 3 == 0 or i == 9]


def walrus():
    if (k := 3) > 2 and (j := k * 2) == 6:
        return k + j
    return 0


class Bad:
    def __bool__(self):
        raise ValueError('bool')


def exception_in_bool():
    try:
        if T('a') and Bad():
            return 1
    except ValueError:
        return 'raised'
    return 0


assert run(if_and) == (0, ['a', 'b'])
assert run(if_or) == (1, ['a', 'b', 'c'])
assert run(if_not) == (2, ['a', 'b', 'c'])
assert run(nested) == (1, ['a', 'c', 'e', 'f', 'g'])
assert [mixed_values(x, 30) for x in range(0, 40, 3)] == [1] * 11 + [0, 0, 0]
assert while_loop() == 3
assert run(ternary) == ('y', ['a', 'b'])
assert comprehension() == [2, 4, 8, 9]
assert walrus() == 9
assert run(exception_in_bool) == ('raised', ['a'])

# The value of `a and b` / `a or b` outside a condition is unchanged.
assert (0 and 1) == 0 and (2 and 3) == 3 and (0 or '') == '' and ([] or 5) == 5
assert (not 0) is True and (not 1) is False
