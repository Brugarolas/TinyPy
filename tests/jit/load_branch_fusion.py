class Box:
    pass


def attr_branch(box):
    if box.flag:
        return 1
    return 0


def index_branch(values):
    if values[0]:
        return 1
    return 0


def arithmetic_branch(values, index):
    if values[index] + 1:
        return 1
    return 0


box = Box()
items = [0]
for i in range(100):
    box.flag = i % 2
    items[0] = i % 2
    assert attr_branch(box) == i % 2
    assert index_branch(items) == i % 2
    assert arithmetic_branch([i % 2 - 1], 0) == i % 2
print("load branch fusion: ok")
