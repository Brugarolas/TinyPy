# This regression intentionally prints an unraisable exception. The final
# binary's validation captures its output; PGO training streams test output
# and excludes this file to avoid GitHub's Python traceback annotations.
import gc

events = []


class Raising:
    def __del__(self):
        events.append('finalized')
        raise ValueError('expected finalizer error')


def raising():
    obj = Raising()


raising()
try:
    raise KeyError('outer')
except KeyError:
    gc.collect()
    try:
        raise
    except KeyError as exc:
        assert str(exc) == "'outer'"
assert events == ['finalized']
gc.collect()
assert events == ['finalized']

print('python finalizer errors ok')
