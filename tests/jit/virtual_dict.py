# Dict loops inside native regions are iterated in registers over the entries,
# and `for k in d`, `d.keys()`, `d.values()` and `d.items()` feeding the loop
# right after them make no iterator object (region_dict_states): the
# interpreter must agree, exits inside such a loop must rebuild the iterator
# (keys, values or items mode), tombstones are skipped, and an empty dict,
# string keys and a dict changed between loops all behave.

def keys_sum(d, n):
    acc = 0
    for i in range(n):
        for k in d:
            acc += k
    return acc

def items_sum(d, n):
    acc = 0
    for i in range(n):
        for k, v in d.items():
            acc += k * v
    return acc

def values_sum(d, n):
    acc = 0.0
    for i in range(n):
        for v in d.values():
            acc += v
    return acc

def keys_meth(d, n):
    acc = 0
    for i in range(n):
        for k in d.keys():
            acc -= k
    return acc

def tomb(n):
    # deleted entries are skipped; the dict is rebuilt each outer step
    acc = 0
    for i in range(n):
        d = {j: j for j in range(12)}
        del d[3]
        del d[7]
        for k, v in d.items():
            acc += k + v
        for k in d:
            acc += k
    return acc

def mid_exit(d, n):
    # a guard fails inside the dict loop (float appears): the interpreter finishes it
    acc = 0
    for i in range(n):
        for k, v in d.items():
            if i == n - 1 and k == 20:
                acc = acc + 0.5
            acc += v
    return acc

def empty(n):
    acc = 0
    e = {}
    for i in range(n):
        for k in e:
            acc += 1
        for k, v in e.items():
            acc += 1
    return acc

def strs(n):
    d = {"a": 1, "b": 2, "c": 3}
    out = []
    for i in range(n):
        for k, v in d.items():
            if i == n - 1:
                out.append(k + str(v))
    return out

def mutate_after(d, n):
    acc = 0
    for i in range(n):
        for k in d:
            acc += k
        if i == n - 2:
            d[1000 + i] = 1
    return acc


d = {i: i * 2 for i in range(50)}
assert keys_sum(d, 3000) == 3675000
assert items_sum(d, 3000) == 242550000
assert values_sum(d, 3000) == 7350000.0
assert keys_meth(d, 3000) == -3675000
assert tomb(2000) == 2000 * (2 * (66 - 10) + (66 - 10))
assert mid_exit(d, 2000) == 2000 * 2450 + 0.5
assert empty(3000) == 0
assert strs(2000) == ["a1", "b2", "c3"]
assert mutate_after(d.copy(), 2000) == 2000 * 1225 + 2998
print("ok")
