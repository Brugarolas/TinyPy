try:
    import os
except ImportError:
    print('os is not enabled, skipping test...')
    exit(0)

import sys

# The CLI's --compile mode must produce a .pyc that imports and behaves like
# the source module. Run the very executable executing this test.
exe = sys.executable
assert exe != '', 'sys.executable is empty'
assert os.path.exists(exe), exe

out = 'heapq1.pyc'
if os.path.exists(out):
    os.remove(out)

cmd = '"' + exe + '" --compile python/heapq.py ' + out
if sys.platform == 'win32':
    # cmd.exe /c strips one pair of outer quotes.
    cmd = '"' + cmd + '"'

def cleanup():
    if os.path.exists(out):
        os.remove(out)

try:
    assert os.system(cmd) == 0, cmd
    assert os.path.exists(out)

    import heapq1
    import heapq

    a = [1, 2, -3, 2, 1, 5, 11, 123] * 10
    b = a.copy()
    heapq.heapify(a)
    heapq1.heapify(b)
    assert a == b

    xs = [5, 3, 9, 1, 7]
    h = []
    for x in xs:
        heapq1.heappush(h, x)
    assert [heapq1.heappop(h) for _ in xs] == sorted(xs)

    # A missing source fails cleanly instead of writing an output file.
    bad = '"' + exe + '" --compile python/does_not_exist.py bad1.pyc'
    if sys.platform == 'win32':
        bad = '"' + bad + ' > nul 2>&1"'
    else:
        bad = bad + ' > /dev/null 2>&1'
    assert os.system(bad) != 0
    assert not os.path.exists('bad1.pyc')
except:
    cleanup()
    raise
cleanup()
