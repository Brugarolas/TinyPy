import gc


def collect(text):
    result = []
    for ch in text:
        result.append(ch)
    return result


# Warm the same bytecode with inline and heap strings, then exercise the
# UTF-8 fallback between ASCII characters and a changed iterator type.
for i in range(40):
    assert collect('0123456789') == list('0123456789')
    assert collect('0123456789' * 10) == list('0123456789' * 10)

for text in ['', 'a', '\x00', 'a\x00b', 'aé中😀z', 'xé中😀z' * 20]:
    assert collect(text) == list(text)
assert collect([1, 2, 3]) == [1, 2, 3]
assert collect(range(10)) == list(range(10))


def generate():
    yield 'a'
    yield 'é'


assert collect(generate()) == ['a', 'é']


def take_two(iterator):
    result = []
    for ch in iterator:
        result.append(ch)
        if len(result) == 2:
            break
    return result


for i in range(40):
    it = iter('abé中😀z')
    assert take_two(it) == ['a', 'b']
    assert next(it) == 'é'
    assert take_two(it) == ['中', '😀']
    assert next(it) == 'z'
    assert take_two(it) == []
    try:
        next(it)
        assert False
    except StopIteration:
        pass


def retain(text):
    result = []
    for ch in text:
        gc.collect()
        if ch == 'b':
            continue
        result.append(ch)
    return result


for i in range(30):
    text = 'ab0123456789é中😀z' * 2
    assert retain(text) == [ch for ch in text if ch != 'b']


def nested(text):
    result = []
    for ch in text:
        for other in 'ab':
            result.append(ch + other)
    return result


for i in range(30):
    assert nested('01') == ['0a', '0b', '1a', '1b']
assert nested('é') == ['éa', 'éb']
