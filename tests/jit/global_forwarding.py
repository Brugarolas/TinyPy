# Consecutive reads of a comprehension target share the value just stored.
result = {}
for key, values in {item: (item, item, item) for item in range(10)}.items():
    result[key] = values
assert result == {i: (i, i, i) for i in range(10)}

# Consecutive global reads can share the value just stored by a loop.
for item in range(10):
    triple = (item, item, item)
    assert triple == (item, item, item)
assert item == 9

value = 0
other = 17

def rebind():
    global value
    value = 99
    return value

def exercise(flag):
    global value
    value = 3
    repeated = (value, value, value)
    mixed = (value, other, value)
    branched = (value, value if flag else other, value)
    changed = (value, rebind(), value)
    return repeated, mixed, branched, changed

for i in range(100):
    repeated, mixed, branched, changed = exercise(i % 2 == 0)
    assert repeated == (3, 3, 3)
    assert mixed == (3, 17, 3)
    assert branched == (3, 3 if i % 2 == 0 else 17, 3)
    assert changed == (3, 99, 99)

print("global_forwarding ok")
