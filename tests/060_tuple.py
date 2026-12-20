tup = ('Google', 'Runoob', 'Taobao', 'Wiki', 'Weibo','Weixin')
a,b = 1,2
assert a == 1
assert b == 2
a,b = b,a
assert a == 2
assert b == 1
assert len(tup) == 6

# empty tuple
a = tuple([])
assert len(a) == 0

assert (1,) == tuple([1])
assert (1,2,) == tuple([1,2])

a = 1,
assert a == (1,)

l = (1,2,3,4)
assert l[2] == 3
assert l[-1] == 4
assert l[:32] == (1,2,3,4)
assert l[32:] == tuple([])
assert l[1:4] == (2,3,4)
assert l[-1:-3] == tuple([])
assert l[-3:-1] == (2,3)

# test repr
assert repr((1,)) == '(1,)'
assert repr((1,2,)) == '(1, 2)'
assert repr((1,2,(3,4))) == '(1, 2, (3, 4))'
assert repr(tuple()) == '()'

# test in and not in
assert 1 in (1, 2, 3)
assert 4 not in (1, 2, 3)

# test < and == and !=
assert (1,2) == (1,2)
assert (2,1) == (2,1)
assert (1,) == (1,)
assert (1,2) != (1,3)
assert (1,2) != (1,2,3)
assert (1,2) != (1,)

assert (1,2) < (1,3)
assert (1,2) < (2,1)
assert (1,2) < (2,2)
assert (1,2) < (1,2,3)
assert (1,2) < (1,2,1)
assert (1,2) < (1,2,2)

assert (1, 2) + (3, 4) == (1, 2, 3, 4)

# Repetition is shallow, preserves order, and supports both operand orders.
for source in ((), (1,), (1, 'two', None), tuple(range(31))):
    for count in (-5, -1, 0, 1, 2, 3, 16, 33):
        expected = tuple(list(source) * count)
        assert source * count == expected
        assert count * source == expected
        assert tuple.__mul__(source, count) == expected
        assert tuple.__rmul__(source, count) == expected
        copied = source
        copied *= count
        assert copied == expected

source = (1, 2)
assert source * 1 is source
assert 1 * source is source
assert source * True is source
assert True * source is source
assert source * False == ()
assert False * source == ()
assert source * (-9223372036854775807 - 1) == ()
assert () * 9223372036854775807 == ()
assert 9223372036854775807 * () == ()

shared = []
source = (shared, {'value': shared})
repeated = source * 33
assert len(repeated) == 66
for i in range(0, len(repeated), 2):
    assert repeated[i] is shared
    assert repeated[i + 1] is source[1]
shared.append('shared')
assert repeated[64] == ['shared']
assert source == (['shared'], {'value': ['shared']})

for invalid in (1.0, 0.0, '2', None, [], {}, (2,)):
    for empty in ((), source):
        try:
            empty * invalid
            assert False
        except TypeError:
            pass
        try:
            invalid * empty
            assert False
        except TypeError:
            pass


class ReflectedRepeat:
    def __rmul__(self, value):
        return ('reflected', value)


assert source * ReflectedRepeat() == ('reflected', source)

for method in (tuple.__mul__, tuple.__rmul__):
    try:
        method([], 2)
        assert False
    except TypeError:
        pass

# Results retain their referenced objects after the source disappears and
# after young and full collections, including a cycle through a mutable item.
import gc
def repeat_objects():
    payload = ['payload']
    return (payload,) * 1025

result = repeat_objects()
gc.collect()
assert result[0] is result[-1]
result[0].append(result)
gc.collect()
assert result[1000][1] is result

# TinyPy bounds contiguous object byte sizes before allocating, as it does
# for oversized list repetitions. This must not attempt the huge allocation.
try:
    import tinypy
except ImportError:
    pass
else:
    for count in (2147483647, 9223372036854775807):
        try:
            (1, 2) * count
            assert False
        except ValueError:
            pass
