import gc
from collections import defaultdict


class Record:
    pass


class Child(Record):
    pass


class Grandchild(Child):
    pass


class Mapping(dict):
    pass


class DerivedMapping(Mapping):
    pass


def build():
    records = []
    for i in range(100):
        obj = Grandchild()
        obj.mapping = DerivedMapping()
        obj.mapping['payload'] = ['native-dict-reference-' + str(i)]
        obj.mapping.owner = obj
        obj.default = defaultdict(list)
        obj.default['payload'].append(['default-dict-reference-' + str(i)])
        records.append(obj)
    return records


records = build()
gc.collect()
for generation in range(10):
    for obj in records:
        obj.mapping['young'] = [generation]
        obj.default['young'] = [generation]
    if hasattr(gc, 'collect_minor'):
        gc.collect_minor()
    else:
        gc.collect(0)
    gc.collect()
    for i in range(len(records)):
        obj = records[i]
        assert obj.mapping.owner is obj
        assert obj.mapping['payload'] == ['native-dict-reference-' + str(i)]
        assert obj.default['payload'] == [['default-dict-reference-' + str(i)]]
        assert obj.mapping['young'] == [generation]
        assert obj.default['young'] == [generation]
records = None
obj = None
gc.collect()
