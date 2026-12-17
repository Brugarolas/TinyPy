# The ordinary and exceptional paths must share no optimistic frame facts.
# Suspension payloads are runtime values, including injected exceptions.
import gc

events = []


def unreachable():
    raise AssertionError('constant branch was executed')


def hir_special_branch():
    try:
        return not (1 if True else unreachable())
    except ValueError:
        return not 1


def hir_special_try(flag):
    try:
        if flag:
            raise ValueError('taken')
        return not 0
    except ValueError:
        return not 1


class Dynamic:
    def __bool__(self):
        events.append('bool')
        raise ValueError('dynamic truth')


def hir_special_effect(value):
    try:
        return not value
    except ValueError:
        return not 0


def hir_special_generator():
    yield not 0
    yield not (yield 42)


def hir_special_saved(value):
    try:
        yield value, (yield 17), not 0
    except ValueError:
        yield value, not 1


class Pause:
    def __await__(self):
        return (yield 'pause')


async def hir_special_await(value):
    try:
        return value, not (await Pause()), not 0
    except ValueError:
        return value, not 1


assert hir_special_branch() is False
assert hir_special_try(False) is True
assert hir_special_try(True) is False
assert hir_special_effect(Dynamic()) is True
assert events == ['bool']
for sent in (0, 7):
    g = hir_special_generator()
    assert next(g) is True
    assert next(g) == 42
    assert g.send(sent) is (not sent)
    g.close()

obj = [1, 2, 3]
g = hir_special_saved(obj)
assert next(g) == 17
gc.collect()
result = g.send(8)
assert result[0] is obj and result[1:] == (8, True)
g.close()
g = hir_special_saved(obj)
assert next(g) == 17
gc.collect()
result = g.throw(ValueError('injected'))
assert result[0] is obj and result[1] is False
g.close()

for throws in (False, True):
    coro = hir_special_await(obj)
    assert coro.send(None) == 'pause'
    gc.collect()
    try:
        if throws:
            coro.throw(ValueError('injected'))
        else:
            coro.send(0)
        assert False
    except StopIteration as exc:
        assert exc.value[0] is obj
        assert exc.value[1:] == ((False,) if throws else (True, True))

print('HIR exceptional SCCP and suspended state: ok')


# Saved operands keep their SSA identity across a suspension: facts about
# values parked on the operand stack survive the yield/await, while the sent
# value and anything reloaded from the frame stay dynamic.
def hir_resume_identity():
    yield (not 7, (yield 'parked'), not None)


g = hir_resume_identity()
assert next(g) == 'parked'
assert g.send('sent') == (False, 'sent', True)
g.close()


def hir_resume_identity_throw():
    try:
        yield (not 0, (yield 1))
    except KeyError as e:
        yield ('handled', not 0)


g = hir_resume_identity_throw()
assert next(g) == 1
assert g.throw(KeyError('k')) == ('handled', True)
g.close()
