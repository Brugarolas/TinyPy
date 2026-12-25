class Error(Exception):
    pass

def copy(x):
    cls = type(x)
    if cls in (int, float, bool, str, bytes, tuple, type(None), range, type):
        return x
    copier = getattr(cls, '__copy__', None)
    if copier is not None:
        return copier(x)
    if isinstance(x, list):
        result = cls() if cls is not list else []
        result.extend(x)
        return _copy_attributes(x, result, None) if cls is not list else result
    if isinstance(x, dict):
        if cls is dict:
            return dict(x)
        result = cls.__new__(cls)
        dict.update(result, x)
        return _copy_attributes(x, result, None)
    if isinstance(x, frozenset):
        return x if cls is frozenset else _copy_attributes(x, cls.__new__(cls, x), None)
    if isinstance(x, bytearray):
        return _copy_bytearray(x, cls, None)
    if isinstance(x, set):
        if cls is set:
            return set(x)
        result = cls.__new__(cls)
        set.update(result, x)
        return _copy_attributes(x, result, None)
    copier = getattr(x, 'copy', None)
    if copier is not None and not hasattr(x, '__dict__'):
        return copier()
    if callable(x) and not hasattr(x, '__dict__'):
        return x
    result = cls.__new__(cls)
    return _copy_attributes(x, result, None)

def _copy_bytearray(x, cls, memo):
    if cls is bytearray:
        return bytearray(x)
    result = cls.__new__(cls)
    bytearray.extend(result, x)
    return _copy_attributes(x, result, memo)

def _copy_attributes(x, result, memo):
    try:
        attributes = x.__dict__
    except AttributeError:
        return result
    if attributes is None:
        return result
    for name, value in attributes.items():
        result.__dict__[name] = value if memo is None else deepcopy(value, memo)
    return result

def deepcopy(x, memo=None):
    cls = type(x)
    if cls in (int, float, bool, str, bytes, type(None), range, type):
        return x
    if memo is None:
        memo = {}
    key = id(x)
    if key in memo:
        return memo[key][0]
    copier = getattr(cls, '__deepcopy__', None)
    if copier is not None:
        result = copier(x, memo)
        memo[key] = (result, x)
        return result
    if isinstance(x, tuple):
        items = [deepcopy(item, memo) for item in x]
        result = tuple(items) if cls is tuple else cls.__new__(cls, items)
        memo[key] = (result, x)
        return result
    if isinstance(x, list):
        result = [] if cls is list else cls.__new__(cls)
        memo[key] = (result, x)
        for item in x:
            list.append(result, deepcopy(item, memo))
        return result if cls is list else _copy_attributes(x, result, memo)
    if isinstance(x, dict):
        result = {} if cls is dict else cls.__new__(cls)
        memo[key] = (result, x)
        for k, v in x.items():
            dict.__setitem__(result, deepcopy(k, memo), deepcopy(v, memo))
        return result if cls is dict else _copy_attributes(x, result, memo)
    if isinstance(x, bytearray):
        result = _copy_bytearray(x, cls, memo)
        memo[key] = (result, x)
        return result
    if isinstance(x, frozenset):
        result = cls.__new__(cls, [deepcopy(item, memo) for item in x])
        memo[key] = (result, x)
        return result if cls is frozenset else _copy_attributes(x, result, memo)
    if isinstance(x, set):
        result = cls.__new__(cls)
        memo[key] = (result, x)
        for item in x:
            set.add(result, deepcopy(item, memo))
        return result if cls is set else _copy_attributes(x, result, memo)
    if callable(x) and not hasattr(x, '__dict__'):
        return x
    try:
        attributes = x.__dict__
    except AttributeError:
        attributes = None
    if attributes is None:
        copier = getattr(x, 'copy', None)
        result = copier() if copier is not None else x
        memo[key] = (result, x)
        return result
    result = cls.__new__(cls)
    memo[key] = (result, x)
    return _copy_attributes(x, result, memo)
