# Line events from the register VM, through the line profiler. Profiling is
# enabled in the middle of this (module) frame and of a running function.
import tinypy

def work(n):
    total = 0
    for i in range(n):
        if i % 3 == 0:
            total += i         # line 9
    return total

def gen(n):
    for i in range(n):
        try:
            yield i            # line 15
        except ValueError:
            pass

def starts_profiling():
    tinypy.profiler_begin()
    return work(30)            # line 21

assert starts_profiling() == sum([i for i in range(30) if i % 3 == 0])
for x in gen(5):
    pass
assert work(0) == 0
report = tinypy.profiler_report()

mine = [v for k, v in report['records'].items() if k.endswith('911_line_tracing.py')]
assert len(mine) == 1, report
hits = {}
for line, count, _ in mine[0]:
    hits[line] = count
assert hits.get(9, 0) >= 10, hits      # every `total += i`
assert hits.get(15, 0) >= 5, hits      # every resumed yield
assert 21 not in hits or hits[21] >= 1, hits

# work done after the report is not recorded
work(10)
assert tinypy.profiler_report() == report
print('ok')
