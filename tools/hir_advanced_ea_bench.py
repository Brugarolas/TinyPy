# Isolate allocation removal in the interpreter, not overall engine speed.

def run(n):
    a, b = 1, 2
    for i in range(n):
        obj = [a, b]
        b, a = obj
        obj = None
    return a, b


assert run(1000001) == (2, 1)
