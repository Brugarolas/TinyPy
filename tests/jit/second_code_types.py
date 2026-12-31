"""A function's code is compiled for the types its sites had seen. When other
types come to stay, its entries leave at their first guard every time; one
that did so 32 times in a row used to be given up, and with it the native
code of whatever it led to, for the rest of the run and for every type (a
loop compiled for a list of ints that then got floats ran interpreted from
then on, ints included once it had left at a poll).

Now the function is profiled again and compiled for the new types: a second
code, the first one kept, and each entered for its own (TinyJitTypes). Two
at most. Types neither was compiled for, or that no code is specialized for
(strings, big ints: such a code would call a helper an operation, and take
every other type too), are the interpreter's: the entry is paused, and both
codes stay for theirs. Where types were not why an entry kept leaving, it is
given up as before.

Each case is a program of its own, run in a process of its own with
TINYPY_JIT_STATS=1: what it prints must be what CPython prints, and the
statistics must say what the case says: how many second codes there are at
the end (type_versions) and how many codes were put in place in all
(compiled: one that is thrown away is not), how many entries are given up
or paused (disabled_entries), that a bound was not taken for failed
(bound_recompiles), and how many activations at least native code finished
(native_returns: the ones the interpreter had to finish are not in it), or
how many entries of native code at most it took (entered), how many times
at most native code left a function to the interpreter (resumes), and how
many calls made by machine code at least the function's other code ran when
the one in use left them (rescued_calls), and how many times at most native
code called a helper for an instruction (helper_calls, the sum of the lines
the statistics have for them). The cases also run here, by exec,
for their values alone."""

CASES = [
    # (name, {statistic: the value it must have, or (the least, the most or None[, the most when calls without a
    # frame are made to leave: see RECURSION below])}, source)
    ('ints, then floats', {'type_versions': 1, 'disabled_entries': 0, 'compiled': 3, 'native_returns': (24, None),
                          'resumes': (0, 260)}, '''
def work(xs, n, s):
    for j in range(n):
        s += xs[j]
    return s

XS = list(range(3000))
FS = [v * 0.5 for v in range(3000)]

def main():
    out = []
    for r in range(4):
        out.append(work(XS, 2000 + r, 0))
    for r in range(8):                      # the second code is made in the first of these
        out.append(work(FS, 2000 + r, 0.0))
    for r in range(6):
        out.append(work(XS, 2500 + r, r))
        out.append(work(FS, 2500 + r, 0.5))
    return out
'''),
    ('a call of each in turn', {'type_versions': 2, 'disabled_entries': 0, 'resumes': (0, 650)}, '''
def ranged(xs, n, s):
    for j in range(n):                      # the arguments tell which code a call is for: it is tried first
        s += xs[j]
    return s

def summed(xs, n):
    s = 0                                   # here they do not, and the wrong code leaves inside the loop
    for j in range(n):
        s += xs[j]
    return s

XS = list(range(400))
FS = [v * 0.25 for v in range(400)]

def main():
    out = []
    for r in range(4):
        out.append(ranged(XS, 300 + r, 0))
        out.append(summed(XS, 300 + r))
    for r in range(4):
        out.append(ranged(FS, 300 + r, 0.0))
        out.append(summed(FS, 300 + r))
    acc = 0
    for r in range(150):                    # more turns than an entry may fail in a row
        acc += ranged(XS, 200 + r % 7, r)
        acc += ranged(FS, 200 + r % 5, 0.5)
        acc += summed(XS, 200 + r % 7)
        acc += summed(FS, 200 + r % 5)
    out.append(acc)
    return out
'''),
    ('a tuple after both', {'type_versions': 1, 'disabled_entries': 1, 'compiled': 4, 'native_returns': (30, None),
                           'resumes': (0, 470)}, '''
def work(xs, n, s):
    for j in range(n):
        s += xs[j]
    return s

XS = list(range(3000))
FS = [v * 0.5 for v in range(3000)]
TS = tuple(range(3000))

def main():
    out = []
    for r in range(4):
        out.append(work(XS, 2000 + r, 0))
    for r in range(4):
        out.append(work(FS, 2000 + r, 0.0))
    for r in range(4):                      # neither code is for a tuple: no third one, the interpreter's
        out.append(work(TS, 2000 + r, 0))
    for r in range(8):                      # and both are still there for their own
        out.append(work(XS, 2500 + r, r))
        out.append(work(FS, 2500 + r, 0.5))
    for r in range(40):                     # long enough for the tries of the paused entry to be far apart...
        out.append(work(TS, 100 + r, 1))
    for r in range(3):                      # ...but these are not what it was seen to fail with: at once
        out.append(work(XS, 1000 + r, r))
    for r in range(40):
        out.append(work(TS, 100 + r, 1))
    for r in range(3):
        out.append(work(FS, 1000 + r, 1.5))
    for r in range(2):
        out.append(work(TS, 100 + r, 1))    # the run ends with the entry paused
    return out
'''),
    ('many kinds in turn', {'type_versions': 1, 'disabled_entries': 1, 'entered': (0, 275)}, '''
def work(xs, n, s):
    for j in range(n):
        s += xs[j]
    return s

XS = list(range(400))
FS = [v * 0.5 for v in range(400)]
KINDS = [(tuple(XS), 0), (tuple(FS), 0.5), (dict((i, i) for i in range(400)), 0), (range(400), 0),
         (bytes(range(200)), 0)]

def main():
    out = []
    for r in range(4):
        out.append(work(XS, 300 + r, 0))
    for r in range(4):
        out.append(work(FS, 300 + r, 0.0))
    for r in range(150):                    # a kind neither code is for, another one every call: the paused
        xs, s = KINDS[r % 5]                # entry is not tried every time for coming with something new
        out.append(work(xs, 40 + r % 3, s))
    for r in range(3):
        out.append(work(XS, 300 + r, 0))
        out.append(work(FS, 300 + r, 0.0))
    for r in range(5):
        xs, s = KINDS[r]
        out.append(work(xs, 40, s))         # the run ends with the entry paused
    return out
'''),
    ('a third kind in a later loop', {'type_versions': 1, 'disabled_entries': 0, 'entered': (0, 350)}, '''
def work(xs, ys):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    t = 0
    for y in ys:                            # a tuple here, when the two codes are made
        t += y
    return s, t

XS = list(range(300))
FS = [v * 0.5 for v in range(300)]
TS = tuple(range(60))

def main():
    out = []
    for r in range(4):
        out.append(work(XS, XS))
    for r in range(4):
        out.append(work(FS, XS))
    for r in range(60):                     # each code runs the first loop of its kind and leaves at the
        out.append(work(XS, TS))            # second one: no entry is given up for that
        out.append(work(FS, TS))
    return out
'''),
    ('strings and big ints', {'type_versions': 1, 'disabled_entries': 0, 'compiled': 4, 'native_returns': (26, None)}, '''
def work(xs, s):
    for x in xs:
        s += x
    return s

XS = list(range(2000))
SS = ['ab', 'c'] * 300
BS = [2 ** 70 + v for v in range(600)]
FS = [v * 0.5 for v in range(2000)]

def main():
    out = []
    for r in range(4):
        out.append(work(XS, r))
    for r in range(3):                      # no code is specialized for these: none is made
        out.append(len(work(SS, 'x' * r)))
    for r in range(4):
        out.append(work(XS, r))
    for r in range(3):
        out.append(work(BS, r))
    for r in range(4):
        out.append(work(XS, r))
    for r in range(6):                      # but one is for these, once they come
        out.append(work(FS, 0.5 + r))
    for r in range(4):
        out.append(work(XS, r))
        out.append(work(FS, 1.5 + r))
    return out
'''),
    ('types were not why', {'type_versions': 0, 'disabled_entries': 1, 'compiled': 1}, '''
def work(xs, d):
    hits = 0
    for x in xs:
        try:
            hits += x // d                  # raises on every trip: the entry leaves for that, whatever the types
        except ZeroDivisionError:
            hits -= 1
    return hits

XS = list(range(400))

def main():
    return [work(XS, 0) for r in range(3)] + [work(XS, 3)]
'''),
    ('the sum starts as an int', {'type_versions': 1, 'disabled_entries': 0, 'native_returns': (20, None)}, '''
def work(xs):
    s = 0                                   # an int on the way in, a float from the first item on:
    for x in xs:                            # the code for floats is only ever entered from the back edge
        s += x
    return s

XS = list(range(2000))
FS = [v * 0.5 for v in range(2000)]
FT = tuple(FS[:60])

def main():
    out = []
    for r in range(4):
        out.append(work(XS) + r)
    for r in range(4):
        out.append(work(FS) + r)
    for r in range(40):
        out.append(work(FT) + r)            # the entry is paused, and its tries get far apart...
    for r in range(6):
        out.append(work(FS) + r)            # ...but a list is not what it was seen to fail with: back for a round
    for r in range(4):
        out.append(work(XS) + r)
        out.append(work(FS) + r)
    return out
'''),
    ('a callee the caller inlines', {'type_versions': 2, 'disabled_entries': 0, 'compiled': 4}, '''
def add(a, b):
    return a + b

def work(n, a, b):
    s = a
    for i in range(n):
        s = add(s, b)
    return s

def main():
    out = []
    for r in range(4):
        out.append(work(2000, r, 3))
    for r in range(3):                      # a code that calls add where the first one has it inlined is no
        out.append(len(work(300, 'a' * r, 'b')))    # second code: it would take the ints as well
    for r in range(4):
        out.append(work(2000, r, 3))
    for r in range(6):
        out.append(work(2000, r + 0.5, 1.5))
    for r in range(4):
        out.append(work(1000, r, 3))
        out.append(work(1000, r + 0.5, 0.25))
    return out
'''),
    ('called from native code', {'type_versions': 1, 'disabled_entries': 0, 'resumes': (0, 650)}, '''
def work(xs, n, s):
    for j in range(n):
        s += xs[j]
    return s

XS = list(range(500))
FS = [v * 0.5 for v in range(500)]

def drive(times, lists, zeros):
    total = 0
    for t in range(times):                  # compiled: its calls of work never pass through the interpreter
        total += work(lists[t % len(lists)], 300 + t % 11, zeros[t % len(zeros)])
    return total

def main():
    out = [drive(40, [XS], [0])]
    out.append(drive(120, [FS], [0.0]))     # the second code is the one in use after two calls: no call leaves
    out.append(drive(200, [XS, FS], [0, 0.0]))
    out.append(drive(200, [XS, XS, FS], [0, 0, 0.0]))
    return out
'''),
    ('a global of another kind', {'type_versions': 1, 'disabled_entries': 0, 'resumes': (0, 75)}, '''
K = 3

def work(xs, n, s):
    for j in range(n):
        s += xs[j] * K                      # read once on the way in: the arguments say nothing of it
    return s

XS = list(range(500))

def main():
    global K
    out = []
    for r in range(6):
        out.append(work(XS, 300 + r, 0.5))
    K = 1.5
    for r in range(60):                     # the second code is the one in use after two calls: none leaves
        out.append(work(XS, 300 + r, 0.5))
    K = 3
    for r in range(60):
        out.append(work(XS, 300 + r, 0.5))
    return out
'''),
    ('a class changes afterwards', {'type_versions': 2, 'disabled_entries': 0, 'native_returns': (85, None),
                                   'resumes': (0, 600)}, '''
class Box:
    scale = 1
    def __init__(self, v):
        self.v = v

def work(boxes, s):
    for b in boxes:
        s = s + b.v * Box.scale
    return s

BI = [Box(v) for v in range(1500)]
BF = [Box(v * 0.5) for v in range(1500)]

def main():
    out = []
    for r in range(4):
        out.append(work(BI, r))
    for r in range(4):
        out.append(work(BF, r + 0.5))
    Box.scale = 3                           # every guard of the type version fails from here on
    Box.extra = 0
    for r in range(40):
        out.append(work(BI, r))
        out.append(work(BF, r + 0.5))
    return out
'''),
    ('a bound of a code fails', {'type_versions': 2, 'disabled_entries': 0, 'bound_recompiles': 1}, '''
def work(xs, n, k):
    s = 0
    for j in range(n):
        s ^= j * k + xs[j]                  # k is taken to be small on the way in
    return s

XS = list(range(3000))
TS = tuple(range(3000))

def main():
    out = []
    for r in range(4):
        out.append(work(XS, 2000 + r, 7))
    for r in range(4):                      # a second code, for the tuple
        out.append(work(TS, 2000 + r, 7))
    for r in range(4):                      # the bound of the first one fails: not compiled again (the profile
        out.append(work(XS, 2000 + r, 2 ** 40))     # is the other one's), it goes
    for r in range(6):
        out.append(work(XS, 2000 + r, 7))
    for r in range(4):
        out.append(work(TS, 2000 + r, 2 ** 40))
    for r in range(4):
        out.append(work(TS, 2000 + r, 5))
        out.append(work(XS, 2000 + r, 5))
    return out
'''),
    ('an empty range past the end', {'bound_recompiles': 0, 'disabled_entries': 0, 'type_versions': 0}, '''
def up(xs, n, skip):
    s = 0
    for i in range(n):
        for j in range(i + skip, n):        # empty on the last trips of i, its first index past the end
            s += xs[j]
    return s

def down(xs, n, skip):
    s = 0
    for i in range(n):
        for j in range(i - skip, -1, -1):   # empty on the first ones, its first index below zero
            s += xs[j]
    return s

XS = list(range(300))

def main():
    out = []
    for skip in (1, 2, 3, 2, 5):
        out.append(up(XS, 300, skip))
        out.append(down(XS, 300, skip))
    return out
'''),
    ('past a poll', {'type_versions': 1, 'disabled_entries': 0}, '''
def work(xs, n, s):
    for j in range(n):
        s += xs[j % 512]
    return s

XS = list(range(512))
FS = [v * 0.5 for v in range(512)]
TS = tuple(range(512))

def main():
    out = []
    for r in range(4):
        out.append(work(XS, 2000 + r, 0))
    for r in range(4):
        out.append(work(FS, 2000 + r, 0.0))
    for r in range(2):
        out.append(work(XS, 2000 + r, 0))   # the code in use is the one for ints
    for r in range(3):
        out.append(work(TS, 2000 + r, 0))   # the entry is paused
    out.append(work(XS, 100000, 0))         # native code leaves at its poll, and the entry is back for it
    return out
'''),
    ('a class changes, and one kind goes on', {'type_versions': 1, 'disabled_entries': 0, 'compiled': 7}, '''
class Box:
    scale = 1
    def __init__(self, v):
        self.v = v

def work(boxes, s):
    for b in boxes:
        s = s + b.v * Box.scale
    return s

BI = [Box(v) for v in range(1500)]
BF = [Box(v * 0.5) for v in range(1500)]

def main():
    out = []
    for r in range(4):
        out.append(work(BI, r))
    for r in range(4):
        out.append(work(BF, r + 0.5))
    for r in range(2):
        out.append(work(BI, r))             # the first code is in use, the profile is the second one's
    Box.scale = 3
    for r in range(40):                     # the code that takes the stale one's place is for ints:
        out.append(work(BI, r))             # no third compilation for them
    return out
'''),
    ('what a call does before its loop', {'type_versions': 1, 'disabled_entries': 0, 'resumes': (0, 60),
                                          'entered': (0, 420), 'native_returns': (280, None)}, '''
def total(xs):
    s = xs[0] - xs[0]                       # the kind shows here already, before the loop
    for x in xs:
        s += x
    return s

IS = list(range(120))
FS = [v * 0.5 for v in range(120)]

def main():
    out = []
    for r in range(60):
        IS[0] = r
        out.append(total(IS))
    for r in range(300):                    # the second code is profiled from a call's start: these
        FS[0] = r * 0.5                     # calls run in it from their first instruction to their return
        out.append(total(FS))
    for r in range(300):
        IS[0] = r
        out.append(total(IS))
    return out
'''),
    ('a loop that comes after the one that asked', {'type_versions': 1, 'disabled_entries': 0, 'resumes': (0, 55)}, '''
def two(xs):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    t = s
    for x in xs:                            # the activation that is profiled gets here after the second
        t += x * 2                          # code is made: it is compiled again with what this loop shows
    return t

IS = list(range(100))
FS = [v * 0.5 for v in range(100)]

def main():
    out = []
    for r in range(40):
        IS[0] = r
        out.append(two(IS))
    for r in range(300):
        FS[0] = r * 0.5
        out.append(two(FS))
    for r in range(100):
        IS[0] = r
        out.append(two(IS))
    return out
'''),
    ('a loop gets hot while the other kind is there', {'type_versions': 1, 'disabled_entries': 0, 'resumes': (0, 20)}, '''
def two(xs):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    t = s
    for x in xs:                            # never run by the interpreter while ints came (the whole call
        t += x + x                          # was native): its compile request comes with the floats, and
    return t                                # the code for ints is not compiled again for them in its place

IS = list(range(8))
FS = [v * 0.5 for v in range(8)]

def main():
    out = []
    for r in range(60):
        IS[0] = r
        out.append(two(IS))
    for r in range(300):
        FS[0] = r * 0.5
        out.append(two(FS))
    for r in range(600):                    # ints again: in the code they always had
        IS[0] = r
        out.append(two(IS))
    return out
'''),
    ('called from native code, a kind for a while', {'type_versions': 2, 'disabled_entries': 0, 'entered': (0, 2600)}, '''
def total(xs):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    return s

def drive(xs, n, k):
    t = 0
    for r in range(n):                      # compiled, and total() is called from its machine code: the
        xs[0] = r * k                       # code in use, without a trip through C once it is the right one
        t += total(xs)
    return t

IS = list(range(120))
FS = [v * 0.5 for v in range(120)]

def main():
    out = []
    out.append(drive(IS, 400, 1))
    out.append(drive(FS, 3000, 0.5))
    out.append(drive(IS, 3000, 1))
    out.append(drive(FS, 3000, 0.5))
    return out
'''),
    ('a recursion, a kind for a while', {'type_versions': 1, 'disabled_entries': 0, 'resumes': (0, 120, 1650)}, '''
def walk(n, acc):
    if n < 2:
        acc[0] += 1
        return n
    return walk(n - 1, acc) + walk(n - 2, acc)

def main():
    out = []
    for r in range(3):
        out.append(walk(14, [0]))
    for r in range(3):
        out.append(walk(12.0, [0]))
    for r in range(3):                      # each call's arguments say which code it is for
        out.append(walk(14, [0]))
        out.append(walk(12.0, [0]))
    return out
'''),
    ('floats, then ints, in two loops', {'type_versions': 1, 'disabled_entries': 0, 'resumes': (0, 220)}, '''
def two_loops(xs, ys):
    s = 0
    for x in xs:
        s += x
    t = 0
    for y in ys:                            # the code for ints is made in the first loop: what this one
        t += y                              # had seen (floats) is not what it sees from then on, and the
    return [s, t, s + t]                    # two are never added up in one profile

XS = list(range(600))
FS = [v * 0.5 for v in range(600)]

def main():
    out = []
    for r in range(4):
        out.append(two_loops(FS, FS))
    for r in range(40):
        out.append(two_loops(XS, XS))
    for r in range(4):
        out.append(two_loops(FS, FS))
    return out
'''),
    ('a list of each kind from the start', {'type_versions': 0, 'disabled_entries': 0, 'resumes': (0, 100)}, '''
def two_loops(xs, ys):
    s = 0
    for x in xs:                            # floats
        s += x
    t = 0
    for y in ys:                            # ints: compiled again when this loop gets hot, on a frame
        t += y                              # that is not running the first one (whose list is of
    return [s, t, s + t]                    # another storage: taken from its profile, not that frame)

XS = list(range(600))
FS = [v * 0.5 for v in range(600)]

def main():
    out = []
    for r in range(40):
        out.append(two_loops(FS, XS))
    return out
'''),
    ('a caller that stays in machine code', {'type_versions': 1, 'disabled_entries': 0, 'resumes': (0, 80)}, '''
def total(xs):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    return s

def drive(lists, n, out):
    for r in range(n):                      # one activation, in machine code: a thousand calls with one
        out[r & 7] = total(lists[(r >> 10) & 1])   # list, then a thousand with the other. The call the
    return out[0]                           # second code is profiled from is one of these, and the code
                                            # that goes on where the one in use left is the one they call
IS = list(range(120))
FS = [v * 0.5 for v in range(120)]

def main():
    out = [0] * 8
    res = [drive([IS, IS], 600, out)]
    res.append(drive([IS, FS], 8192, out))
    res.append(out[:])
    return res
'''),
    ('a call of each in turn, from machine code', {'type_versions': 1, 'disabled_entries': 0, 'resumes': (0, 120),
                                                  'rescued_calls': (4000, 5500)}, '''
def total(xs):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    return s

def turn(a, b, rep, out):
    for r in range(rep):                    # machine code calls the code in use whatever the call brings: the
        out[0] = total(a)                   # other one runs the call the one in use leaves, from its start
        out[1] = total(b)                   # again (nothing was done), and no call goes to the interpreter
    return out

IS = list(range(60))
FS = [v * 0.5 for v in range(60)]

def main():
    out = [0, 0]
    turn(IS, IS, 300, out)
    res = [out[:]]
    turn(IS, FS, 3000, out)
    res.append(out[:])
    turn(FS, IS, 1500, out)
    res.append(out[:])
    return res
'''),
    ('in turn, in loops of a few trips', {'type_versions': 1, 'disabled_entries': 0, 'resumes': (0, 120),
                                         'rescued_calls': (3500, None)}, '''
def total(xs):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    return s

def turn(a, b, rep, out):
    for r in range(rep):                    # eight trips a call: the loop's ten are of two calls, and the
        out[0] = total(a)                   # profile is of the calls that bring what the first one brought
        out[1] = total(b)                   # (the other kind's run in the code there is meanwhile)
    return out

IS = list(range(8))
FS = [v * 0.5 for v in range(8)]

def main():
    out = [0, 0]
    turn(IS, IS, 300, out)
    turn(IS, FS, 4000, out)
    return out[:]
'''),
    ('what comes before the first typed instruction happens once', {'rescued_calls': (2500, None)}, '''
LOG = []
COUNT = [0]

class Box:
    def __init__(self, n):
        self.n = n
        self.gets = 0
    def __getitem__(self, i):
        self.gets += 1
        return self.n + i

class Vec:
    def __init__(self, v):
        self.v = v
        self.adds = 0
    def __add__(self, other):
        self.adds += 1
        return Vec(self.v + other.v)

def logs(xs, k):
    LOG.append(len(LOG))                    # each of these does something before the instruction its code
    s = xs[0] * 2                           # leaves at for the other kind of list: the other code goes on
    for x in xs:                            # from the loop, or the interpreter from where the first left,
        s += x                              # never from the start again
    return s

def counts(xs, k):
    COUNT[0] = COUNT[0] + 1
    s = xs[1] - xs[0]
    for x in xs:
        s += x * k
    return s

def field(xs, o):
    v = o.n
    o.n = v + 1
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    return s + v

def item(xs, o):
    a = o[1]
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    return s + a

def operator(xs, o):
    w = o + o
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    return s + w.v

def rebinds(xs, k):
    k = k + xs[0]                           # an argument's register written: not from the start either
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    return s * k

def stores(xs, k):
    a = xs[0]
    xs[1] = a + k
    s = a - a
    for x in xs:
        s += x
    xs[1] = a
    return s

def loads(xs, k):
    a = xs[0]                               # only loads: this one the other code does run from the start
    b = xs[1]
    c = xs[2]
    s = a - b + c
    for x in xs:
        s += x
    return s

def through_c(f, a, b, p, q, rep, out):
    for r in range(rep):                    # a site that calls them all: not machine code's own calls. The
        out.append(f(a, p))                 # two codes of each function are made from these
        out.append(f(b, q))

def swaps(a, b):
    a, b = b, a                             # the arguments' registers again: a second run would swap them back
    s = a[0] - a[0]
    for x in a:
        s += x
    return s + b

def turn_swaps(a, b, p, q, rep, out):
    for r in range(rep):
        out.append(swaps(p, a))
        out.append(swaps(q, b))

def turn_logs(a, b, p, q, rep, out):
    for r in range(rep):                    # (a caller of its own each: its calls are machine code's)
        out.append(logs(a, p))
        out.append(logs(b, q))

def turn_counts(a, b, p, q, rep, out):
    for r in range(rep):
        out.append(counts(a, p))
        out.append(counts(b, q))

def turn_field(a, b, p, q, rep, out):
    for r in range(rep):
        out.append(field(a, p))
        out.append(field(b, q))

def turn_item(a, b, p, q, rep, out):
    for r in range(rep):
        out.append(item(a, p))
        out.append(item(b, q))

def turn_operator(a, b, p, q, rep, out):
    for r in range(rep):
        out.append(operator(a, p))
        out.append(operator(b, q))

def turn_rebinds(a, b, p, q, rep, out):
    for r in range(rep):
        out.append(rebinds(a, p))
        out.append(rebinds(b, q))

def turn_stores(a, b, p, q, rep, out):
    for r in range(rep):
        out.append(stores(a, p))
        out.append(stores(b, q))

def turn_loads(a, b, p, q, rep, out):
    for r in range(rep):
        out.append(loads(a, p))
        out.append(loads(b, q))

def main():
    IS = list(range(1, 13)); FS = [v * 0.5 for v in range(1, 13)]
    res = []
    for f, turn, p, q in ((logs, turn_logs, 3, 3), (counts, turn_counts, 3, 1.5), (field, turn_field, Box(3), Box(1.5)),
                          (item, turn_item, Box(3), Box(1.5)), (operator, turn_operator, Vec(3), Vec(1.5)),
                          (rebinds, turn_rebinds, 2, 0.25), (stores, turn_stores, 3, 1.5), (loads, turn_loads, 0, 0),
                          (None, turn_swaps, 3, 1.5)):
        out = []
        if f is not None:
            through_c(f, IS, IS, p, p, 100, out)
            through_c(f, FS, FS, q, q, 300, out)
            through_c(f, IS, IS, p, p, 100, out)
        turn(IS, IS, p, p, 200, out)
        turn(IS, FS, p, q, 700, out)
        turn(FS, IS, q, p, 300, out)
        acc = 0
        for v in out:
            acc = (acc * 31 + int(v * 4)) % 1000000007
        what = (p.n, p.gets, q.n, q.gets) if isinstance(p, Box) else (p.adds, q.adds) if isinstance(p, Vec) else None
        res.append((acc, len(out), what))
    res.append((len(LOG), COUNT[0], IS[:3], FS[:3]))
    return res
'''),
    ('a function without loops, from machine code', {'type_versions': (1, 2), 'disabled_entries': 0,
                                                    'resumes': (0, 600)}, '''
def step(acc, x):
    acc.append(x)                           # called, not inlined; nothing counted the calls that left it
    return x + x                            # (they were the caller's machine code's): no second code, ever

def drive(n, x):
    acc = []
    t = x
    for r in range(n):
        t = step(acc, x) - x
    return t, len(acc)

def main():
    out = []
    out.append(drive(400, 3))
    out.append(drive(3000, 1.5))
    out.append(drive(3000, 3))
    out.append(drive(3000, 1.5))
    return out
'''),
    ('floats after the last loop', {'type_versions': 0, 'disabled_entries': 0, 'resumes': (0, 60)}, '''
def total(xs, k):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    t = s * k + k                           # compiled at its loop, in its first call: nothing had run this,
    u = t - s * 2                           # and what nothing has run is taken for ints. Every call left
    v = u * 3 + 1                           # here, for good
    w = v - 2
    return (w + t) * 2

def drive(a, k, rep):
    r = 0
    for i in range(rep):
        r = total(a, k)
    return r

FS = [v * 0.5 for v in range(100)]

def main():
    return [drive(FS, 1.5, 300), drive(FS, 1.5, 3000)]
'''),
    ('floats after the last loop, the second code', {'type_versions': 1, 'disabled_entries': 0,
                                                    'resumes': (0, 150)}, '''
def total(xs, k):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    t = s * 2 + k                           # the second code is made at the first hot loop of the call it
    u = t - s * 2                           # is profiled from: it knows this as little
    return u + t

def drive(a, k, rep):
    r = 0
    for i in range(rep):
        r = total(a, k)
    return r

IS = list(range(100))
FS = [v * 0.5 for v in range(100)]

def main():
    return [drive(IS, 3, 600), drive(FS, 1.5, 3000), drive(IS, 3, 600), drive(FS, 1.5, 600)]
'''),
    ('a recursion with a list', {'type_versions': 1, 'disabled_entries': 0, 'entered': (0, 1100, 8000),
                                 'resumes': (0, 120, 8000)}, '''
def fibc(n, acc):
    if n < 2:                               # a plan for calls of ints only (the scalar tier) that a list
        acc[0] += 1                         # among the arguments declines every time: it kept the function
        return n                            # from being called without C, its own calls too
    return fibc(n - 1, acc) + fibc(n - 2, acc)

def main():
    out = []
    for n in (17, 17, 14.0, 17, 14.0, 17):
        acc = [0]
        out.append((fibc(n, acc), acc[0]))
    return out
'''),
    ('floats after the last loop, calls through C', {'type_versions': 0, 'disabled_entries': 0, 'resumes': (0, 60)}, '''
def total(xs, k):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    t = s * 2 + k                           # as above, and the calls are not machine code's own (a site that
    u = t - s * k                           # calls three functions)
    return u + t

def one(xs, k):
    return k

def two(xs, k):
    return xs[0]

def through_c(f, a, k, rep):
    r = 0
    for i in range(rep):
        r = f(a, k)
    return r

FS = [v * 0.5 for v in range(100)]

def main():
    return [through_c(one, FS, 1.5, 40), through_c(two, FS, 1.5, 40), through_c(total, FS, 1.5, 300),
            through_c(total, FS, 1.5, 3000)]
'''),
    ('other types before the loop are a second code', {'type_versions': 1, 'disabled_entries': 0, 'compiled': 5,
                                                       'reprofiled': 0}, '''
def total(xs, k):
    ys = xs
    s = k + k                               # the code leaves here for a float, before any work: other types
    for x in ys:                            # than it was compiled for, a second code's business. It is not
        s += x                              # compiled again for leaving at a site it could now do otherwise
    return s                                # (that is for a code that worked first)

def one(xs, k):
    return 1

def two(xs, k):
    return xs[0]

def through_c(f, a, k, rep):
    r = 0
    for i in range(rep):
        r = f(a, k)
    return r

IS = list(range(100))
FS = [v * 0.5 for v in range(100)]

def main():
    return [through_c(one, IS, 3, 40), through_c(two, IS, 3, 40), through_c(total, IS, 3, 200),
            through_c(total, FS, 1.5, 400), through_c(total, IS, 3, 200), through_c(total, FS, 1.5, 200)]
'''),
    ('an effect, then the typed instruction, a call of each in turn', {'type_versions': 1, 'disabled_entries': 0,
                                                                         'resumes': (0, 200),
                                                                         'rescued_calls': (1500, None)}, '''
LOG = []

def total(xs):
    LOG.append(1)                           # an effect, then the instruction the code leaves at for the other
    s = xs[0] * 2                           # kind: neither from that place nor from the start can the other
    for x in xs:                            # code take the call. These calls come through C, where each is
        s += x                              # given to its code by its arguments
    return s

def turn(a, b, rep, out):
    for r in range(rep):
        out[0] = total(a)
        out[1] = total(b)
    return out

IS = list(range(60))
FS = [v * 0.5 for v in range(60)]

def main():
    out = [0, 0]
    turn(IS, IS, 300, out)
    res = [out[:]]
    turn(IS, FS, 3000, out)
    res.append(out[:])
    res.append(len(LOG))
    return res
'''),
    ('floats after two loops', {'type_versions': 0, 'disabled_entries': 0, 'compiled': 6, 'reprofiled': 2,
                                'resumes': (0, 60)}, '''
def total(xs, ys, k):
    s = xs[0] - xs[0]
    for x in xs:                            # compiled here, in the first call
        s += x
    for j in range(len(ys)):                # subscripts nothing had run: their helpers' profile has the code
        s += ys[j]                          # compiled again, once
    t = s * 2 + k                           # and then this, which nothing had run either: the sites after it
    u = t - s * 2                           # call helpers, whose profile is to compile it once more
    v = u * 3 + 1
    return (v + t) * 2

def drive(a, b, k, rep):
    r = 0
    for i in range(rep):
        r = total(a, b, k)
    return r

FS = [v * 0.5 for v in range(100)]

def main():
    return [drive(FS, FS, 1.5, 300), drive(FS, FS, 1.5, 3000)]
'''),
    ('a callee the caller inlines, four times over', {'type_versions': 2, 'resumes': (0, 1400)}, '''
def add(a, b):
    return a + b

def work(n, a, b):
    s = a
    for i in range(n):
        s = add(s, b)
    return s

def once():
    out = []
    for r in range(4):
        out.append(work(2000, r, 3))
    for r in range(3):                      # (as the case of this name: the same calls, four
        out.append(len(work(300, 'a' * r, 'b')))    # times over; what the second code is tells with time)
    for r in range(4):
        out.append(work(2000, r, 3))
    for r in range(6):
        out.append(work(2000, r + 0.5, 1.5))
    for r in range(4):
        out.append(work(1000, r, 3))
        out.append(work(1000, r + 0.5, 0.25))
    return out

def main():
    return [once() for k in range(4)]
'''),
    ('in turn from the start, a short loop', {'type_versions': 1,
                                              'disabled_entries': 0, 'resumes': (0, 400), 'helper_calls': (0, 600)}, '''
def total(xs):
    s = xs[0] - xs[0]                       # eight items: the loop is hot in the second call, which brings the
    for x in xs:                            # other kind. A profile of both was a code for neither, the second
        s += x                              # code was made from the same two, and the function was the
    return s                                # interpreter's for good

def first(xs):
    return xs[0]

def last(xs):
    return xs[-1]

def through_c(f, a, b, rep, out):
    for r in range(rep):                    # (a site that calls three functions: each call begins in the
        out.append(f(a))                    # interpreter)
        out.append(f(b))

IS = list(range(8))
FS = [v * 0.5 for v in range(8)]

def main():
    out = []
    through_c(first, IS, FS, 20, out)
    through_c(last, IS, FS, 20, out)
    through_c(total, IS, FS, 3000, out)
    return [out[-2], out[-1], len(out), sum(out)]
'''),
    ('in turn after a while, a loop of nine, called by the module', {'type_versions': 1,
                                                                     'disabled_entries': 0, 'resumes': (0, 200)}, '''
def total(xs):
    s = xs[0] - xs[0]
    for x in xs:                            # the second code's profile: the calls of the first kind that come
        s += x                              # in between are the first code's to run, not the interpreter's to
    return s                                # put down next to the others

IS = list(range(9))
FS = [v * 0.5 for v in range(9)]
OUT = []
r = 0
while r < 300:
    OUT.append(total(IS))
    r += 1
r = 0
while r < 3000:
    OUT.append(total(IS))
    OUT.append(total(FS))
    r += 1

def main():
    return [OUT[-2], OUT[-1], len(OUT), sum(OUT)]
'''),
    ('in turn from the start, a loop of eight, called by the module', {'type_versions': 1,
                                                                       'disabled_entries': 0, 'native_returns': (2500, None)}, '''
def total(xs):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    return s

IS = list(range(8))
FS = [v * 0.5 for v in range(8)]
OUT = []
r = 0
while r < 3000:
    OUT.append(total(IS))
    OUT.append(total(FS))
    r += 1

def main():
    return [OUT[-2], OUT[-1], len(OUT), sum(OUT)]
'''),
    ('two short loops, in turn from the start', {'type_versions': 1,
                                                 'disabled_entries': 0, 'resumes': (0, 150), 'helper_calls': (0, 3000)}, '''
def two(xs, ys):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    t = s
    for y in ys:                            # the second loop is hot in a call of the other kind too: its
        t += y * 2                          # request is not that call's to make
    return t + xs[1]

def turn(a, b, rep, out):
    for r in range(rep):
        out[0] = two(a, a)
        out[1] = two(b, b)
    return out

IS = list(range(8))
FS = [v * 0.5 for v in range(8)]

def main():
    out = [0, 0]
    turn(IS, FS, 3000, out)
    res = out[:]
    turn(IS, IS, 1000, out)
    res += out
    turn(FS, FS, 1000, out)
    return res + out
'''),
    ('two short loops, a kind for a while and then in turn', {'type_versions': 1,
                                                              'disabled_entries': 0, 'resumes': (0, 150), 'helper_calls': (0, 3000)}, '''
def two(xs, ys):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    t = s
    for y in ys:                            # hot for the first time in a call of floats (the caller ran the
        t += y * 2                          # ints in line): the code for ints was compiled again there, with a
    return t + xs[1]                        # list of floats for its loop and the ints' profile for its sums

def turn(a, b, rep, out):
    for r in range(rep):
        out[0] = two(a, a)
        out[1] = two(b, b)
    return out

IS = list(range(8))
FS = [v * 0.5 for v in range(8)]

def main():
    out = [0, 0]
    turn(IS, IS, 2000, out)
    res = out[:]
    turn(IS, FS, 3000, out)
    res += out
    turn(IS, IS, 1000, out)
    res += out
    turn(FS, FS, 1000, out)
    return res + out
'''),
    ('two loops of a hundred, in turn from the start', {'type_versions': 1,
                                                        'disabled_entries': 0, 'resumes': (0, 300)}, '''
def two(xs, ys):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    t = s
    for y in ys:
        t += y * 2
    return t + xs[1]

def turn(a, b, rep, out):
    for r in range(rep):
        out[0] = two(a, a)
        out[1] = two(b, b)
    return out

IS = list(range(100))
FS = [v * 0.5 for v in range(100)]

def main():
    out = [0, 0]
    turn(IS, FS, 600, out)
    res = out[:]
    turn(IS, IS, 300, out)
    res += out
    turn(FS, FS, 300, out)
    return res + out
'''),
    ('subscripts nothing had run when the first code was made', {'type_versions': 1,
                                                                 'disabled_entries': 0, 'resumes': (0, 120), 'helper_calls': (0, 3000)}, '''
def total(xs):
    s = xs[0] - xs[0]
    for x in xs:                            # the code is asked for here, in the first call: the subscripts
        s += x                              # below call helpers in it, and when floats came before those
    return s + xs[1] * xs[2]                # had it compiled again it kept them, a helper call each, for good

def drive(a, rep):
    r = 0
    for i in range(rep):
        r = total(a)
    return r

def few(a, k):
    for i in range(k):
        total(a)

IS = list(range(12))
FS = [v * 0.5 for v in range(12)]

def main():
    few(IS, 3)
    few(FS, 200)
    return [drive(IS, 3000), drive(FS, 3000), drive(IS, 3000)]
'''),
    ('a branch and a unary minus after the last loop', {'type_versions': 0,
                                                        'disabled_entries': 0, 'resumes': (0, 100)}, '''
def branch(xs, k):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    if s > k:                               # nothing has run these when the loop asks for the code: a
        return s - k                        # comparison that branches and a minus are compiled for whatever
    return s + k                            # comes, and nothing leaves at them

def minus(xs, k):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    t = -s
    return t + k

def drive(f, a, k, rep):
    r = 0
    for i in range(rep):
        r = f(a, k)
    return r

FS = [v * 0.5 for v in range(100)]

def main():
    return [drive(branch, FS, 1.5, 3000), drive(branch, FS, 1e9, 300), drive(minus, FS, 1.5, 3000)]
'''),
    ('three kinds from the start', {'type_versions': 1,
                                    'disabled_entries': 1, 'resumes': (0, 2700), 'native_returns': (3500, None)}, '''
def total(xs):
    s = xs[0] - xs[0]
    for x in xs:                            # a profile of one kind while the others come in between; the code
        s += x                              # for a second; the third is the interpreter's
    return s

def first(xs):
    return xs[0]

def last(xs):
    return xs[-1]

def through_c(f, a, b, c, rep, out):
    for r in range(rep):
        out.append(f(a))
        out.append(f(b))
        out.append(f(c))

IS = list(range(8))
FS = [v * 0.5 for v in range(8)]
TS = tuple(range(8))

def main():
    out = []
    through_c(first, IS, FS, TS, 20, out)
    through_c(last, IS, FS, TS, 20, out)
    through_c(total, IS, FS, TS, 2000, out)
    return [out[-3], out[-2], out[-1], len(out), sum(out)]
'''),
    ('one call of a kind, then the other for good', {'type_versions': 0,
                                                     'disabled_entries': 0, 'resumes': (0, 40), 'helper_calls': (0, 300)}, '''
def total(xs):
    s = xs[0] - xs[0]
    for x in xs:                            # the profile began with a call that never came again: it begins
        s += x                              # again with the kind that does
    return s

def first(xs):
    return xs[0]

def last(xs):
    return xs[-1]

def through_c(f, a, rep, out):
    for r in range(rep):
        out.append(f(a))

IS = list(range(4))
FS = [v * 0.5 for v in range(4)]

def main():
    out = []
    through_c(first, IS, 20, out)
    through_c(last, FS, 20, out)
    out.append(total(IS))
    through_c(total, FS, 3000, out)
    return [out[-1], len(out), sum(out)]
'''),
    ('a long loop in a call of another kind', {'type_versions': 0, 'disabled_entries': 0, 'compiled': (2, None)}, '''
def total(xs):
    s = xs[0] - xs[0]
    for x in xs:                            # the profile is of the short calls; this loop asks, and asks again
        s += x                              # ten trips later: the call is profiled after all, and the loop
    return s                                # gets its code while it runs

def main():
    a = total([1, 2, 3])
    b = total([v * 0.5 for v in range(200000)])
    return [a, b]
'''),
    ('a recursion of two kinds from the start', {'type_versions': 1,
                                                 'disabled_entries': 0, 'resumes': (0, 400, 2500)}, '''
def walk(n, acc):
    if n < 2:
        acc[0] += 1
        return n
    return walk(n - 1, acc) + walk(n - 2, acc)

def main():
    out = []
    for r in range(6):                      # (each call from here begins in the interpreter)
        a, b = [0], [0]
        out.append((walk(13, a), a[0], walk(11.0, b), b[0]))
    return out
'''),
    ('a later loop of the first kind, when there are two codes', {'type_versions': 1, 'disabled_entries': 0,
                                                                  'resumes': (0, 250), 'helper_calls': (0, 3000)}, '''
def two(xs, ys, n):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    t = s
    for j in range(n):                      # no trip of it while the first code is the only one: hot for the
        t += ys[j] * 2                      # first time in a call of ints when the younger code is the floats'
    return t

def first(xs, ys, n):
    return xs[0]

def last(xs, ys, n):
    return xs[-1]

def through_c(f, a, n, rep, out):
    for r in range(rep):
        out.append(f(a, a, n))

IS = list(range(40))
FS = [v * 0.5 for v in range(40)]

def main():
    out = []
    through_c(first, IS, 0, 20, out)
    through_c(last, IS, 0, 20, out)
    through_c(two, IS, 0, 60, out)
    through_c(two, FS, 40, 300, out)
    through_c(two, IS, 40, 300, out)
    through_c(two, FS, 40, 600, out)
    return [out[-1], len(out), sum(out)]
'''),
    ('a callee in line, and the caller compiled again on the way to its second code',
     {'type_versions': 2, 'resumes': (0, 600)}, '''
def scale(a, b):
    return a * b + a

def scales(x, y, rep, out):
    for r in range(rep):                    # one long call of each kind: the caller's second code is asked for
        out[0] = scale(x, y)                # inside it, and its first one, compiled again there, would have
    return out[0]                           # the callee in line as the callee's profile has it by then

def main():
    out = [0, 0]
    return [scales(3, 2, 20000, out), scales(1.5, 0.5, 20000, out), scales(3, 2, 20000, out), scales(1.5, 0.5, 2000, out)]
'''),
]


# What main() of each case returns under CPython 3.15.3.
EXPECTED = {
    'ints, then floats': [1999000, 2001000, 2003001, 2005003, 999500.0, 1000500.0, 1001500.5, 1002501.5, 1003503.0, 1004505.0, 1005507.5, 1006510.5, 3123750, 1561875.5, 3126251, 1563125.5, 3128753, 1564376.0, 3131256, 1565627.0, 3133760, 1566878.5, 3136265, 1568130.5],
    'a call of each in turn': [44850, 44850, 45150, 45150, 45451, 45451, 45753, 45753, 11212.5, 11212.5, 11287.5, 11287.5, 11362.75, 11362.75, 11438.25, 11438.25, 7682972.0],
    'a tuple after both': [1999000, 2001000, 2003001, 2005003, 999500.0, 1000500.0, 1001500.5, 1002501.5, 1999000, 2001000, 2003001, 2005003, 3123750, 1561875.5, 3126251, 1563125.5, 3128753, 1564376.0, 3131256, 1565627.0, 3133760, 1566878.5, 3136265, 1568130.5, 3138771, 1569383.0, 3141278, 1570636.0, 4951, 5051, 5152, 5254, 5357, 5461, 5566, 5672, 5779, 5887, 5996, 6106, 6217, 6329, 6442, 6556, 6671, 6787, 6904, 7022, 7141, 7261, 7382, 7504, 7627, 7751, 7876, 8002, 8129, 8257, 8386, 8516, 8647, 8779, 8912, 9046, 9181, 9317, 9454, 9592, 499500, 500501, 501503, 4951, 5051, 5152, 5254, 5357, 5461, 5566, 5672, 5779, 5887, 5996, 6106, 6217, 6329, 6442, 6556, 6671, 6787, 6904, 7022, 7141, 7261, 7382, 7504, 7627, 7751, 7876, 8002, 8129, 8257, 8386, 8516, 8647, 8779, 8912, 9046, 9181, 9317, 9454, 9592, 249751.5, 250251.5, 250752.0, 4951, 5051],
    'many kinds in turn': [44850, 45150, 45451, 45753, 22425.0, 22575.0, 22725.5, 22876.5, 780, 410.5, 861, 780, 820, 861, 390.5, 820, 861, 780, 820, 431.0, 780, 820, 861, 780, 410.5, 861, 780, 820, 861, 390.5, 820, 861, 780, 820, 431.0, 780, 820, 861, 780, 410.5, 861, 780, 820, 861, 390.5, 820, 861, 780, 820, 431.0, 780, 820, 861, 780, 410.5, 861, 780, 820, 861, 390.5, 820, 861, 780, 820, 431.0, 780, 820, 861, 780, 410.5, 861, 780, 820, 861, 390.5, 820, 861, 780, 820, 431.0, 780, 820, 861, 780, 410.5, 861, 780, 820, 861, 390.5, 820, 861, 780, 820, 431.0, 780, 820, 861, 780, 410.5, 861, 780, 820, 861, 390.5, 820, 861, 780, 820, 431.0, 780, 820, 861, 780, 410.5, 861, 780, 820, 861, 390.5, 820, 861, 780, 820, 431.0, 780, 820, 861, 780, 410.5, 861, 780, 820, 861, 390.5, 820, 861, 780, 820, 431.0, 780, 820, 861, 780, 410.5, 861, 780, 820, 861, 390.5, 820, 861, 780, 820, 431.0, 780, 820, 861, 44850, 22425.0, 45150, 22575.0, 45451, 22725.5, 780, 390.5, 780, 780, 780],
    'a third kind in a later loop': [(44850, 44850), (44850, 44850), (44850, 44850), (44850, 44850), (22425.0, 44850), (22425.0, 44850), (22425.0, 44850), (22425.0, 44850), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770), (44850, 1770), (22425.0, 1770)],
    'strings and big ints': [1999000, 1999001, 1999002, 1999003, 900, 901, 902, 1999000, 1999001, 1999002, 1999003, 708354972430446782234100, 708354972430446782234101, 708354972430446782234102, 1999000, 1999001, 1999002, 1999003, 999500.5, 999501.5, 999502.5, 999503.5, 999504.5, 999505.5, 1999000, 999501.5, 1999001, 999502.5, 1999002, 999503.5, 1999003, 999504.5],
    'types were not why': [-400, -400, -400, 26467],
    'the sum starts as an int': [1999000, 1999001, 1999002, 1999003, 999500.0, 999501.0, 999502.0, 999503.0, 885.0, 886.0, 887.0, 888.0, 889.0, 890.0, 891.0, 892.0, 893.0, 894.0, 895.0, 896.0, 897.0, 898.0, 899.0, 900.0, 901.0, 902.0, 903.0, 904.0, 905.0, 906.0, 907.0, 908.0, 909.0, 910.0, 911.0, 912.0, 913.0, 914.0, 915.0, 916.0, 917.0, 918.0, 919.0, 920.0, 921.0, 922.0, 923.0, 924.0, 999500.0, 999501.0, 999502.0, 999503.0, 999504.0, 999505.0, 1999000, 999500.0, 1999001, 999501.0, 1999002, 999502.0, 1999003, 999503.0],
    'a callee the caller inlines': [6000, 6001, 6002, 6003, 300, 301, 302, 6000, 6001, 6002, 6003, 3000.5, 3001.5, 3002.5, 3003.5, 3004.5, 3005.5, 3000, 250.5, 3001, 251.5, 3002, 252.5, 3003, 253.5],
    'called from native code': [1850330, 2781135.0, 6952627.5, 7740225.0],
    'a global of another kind': [134550.5, 135450.5, 136353.5, 137259.5, 138168.5, 139080.5, 67275.5, 67725.5, 68177.0, 68630.0, 69084.5, 69540.5, 69998.0, 70457.0, 70917.5, 71379.5, 71843.0, 72308.0, 72774.5, 73242.5, 73712.0, 74183.0, 74655.5, 75129.5, 75605.0, 76082.0, 76560.5, 77040.5, 77522.0, 78005.0, 78489.5, 78975.5, 79463.0, 79952.0, 80442.5, 80934.5, 81428.0, 81923.0, 82419.5, 82917.5, 83417.0, 83918.0, 84420.5, 84924.5, 85430.0, 85937.0, 86445.5, 86955.5, 87467.0, 87980.0, 88494.5, 89010.5, 89528.0, 90047.0, 90567.5, 91089.5, 91613.0, 92138.0, 92664.5, 93192.5, 93722.0, 94253.0, 94785.5, 95319.5, 95855.0, 96392.0, 134550.5, 135450.5, 136353.5, 137259.5, 138168.5, 139080.5, 139995.5, 140913.5, 141834.5, 142758.5, 143685.5, 144615.5, 145548.5, 146484.5, 147423.5, 148365.5, 149310.5, 150258.5, 151209.5, 152163.5, 153120.5, 154080.5, 155043.5, 156009.5, 156978.5, 157950.5, 158925.5, 159903.5, 160884.5, 161868.5, 162855.5, 163845.5, 164838.5, 165834.5, 166833.5, 167835.5, 168840.5, 169848.5, 170859.5, 171873.5, 172890.5, 173910.5, 174933.5, 175959.5, 176988.5, 178020.5, 179055.5, 180093.5, 181134.5, 182178.5, 183225.5, 184275.5, 185328.5, 186384.5, 187443.5, 188505.5, 189570.5, 190638.5, 191709.5, 192783.5],
    'a class changes afterwards': [1124250, 1124251, 1124252, 1124253, 562125.5, 562126.5, 562127.5, 562128.5, 3372750, 1686375.5, 3372751, 1686376.5, 3372752, 1686377.5, 3372753, 1686378.5, 3372754, 1686379.5, 3372755, 1686380.5, 3372756, 1686381.5, 3372757, 1686382.5, 3372758, 1686383.5, 3372759, 1686384.5, 3372760, 1686385.5, 3372761, 1686386.5, 3372762, 1686387.5, 3372763, 1686388.5, 3372764, 1686389.5, 3372765, 1686390.5, 3372766, 1686391.5, 3372767, 1686392.5, 3372768, 1686393.5, 3372769, 1686394.5, 3372770, 1686395.5, 3372771, 1686396.5, 3372772, 1686397.5, 3372773, 1686398.5, 3372774, 1686399.5, 3372775, 1686400.5, 3372776, 1686401.5, 3372777, 1686402.5, 3372778, 1686403.5, 3372779, 1686404.5, 3372780, 1686405.5, 3372781, 1686406.5, 3372782, 1686407.5, 3372783, 1686408.5, 3372784, 1686409.5, 3372785, 1686410.5, 3372786, 1686411.5, 3372787, 1686412.5, 3372788, 1686413.5, 3372789, 1686414.5],
    'a bound of a code fails': [0, 16000, 8, 16024, 0, 16000, 8, 16024, 0, 2199023255554000, 1099511627777, 2202321790437331, 0, 16000, 8, 16024, 0, 16032, 0, 2199023255554000, 1099511627777, 2202321790437331, 4320, 4320, 15872, 15872, 4326, 4326, 15882, 15882],
    'an empty range past the end': [8955050, 4455100, 8910200, 4410549, 8865351, 4366296, 8910200, 4410549, 8775660, 4278680],
    'past a poll': [499864, 500328, 500793, 501259, 249932.0, 250164.0, 250396.5, 250629.5, 499864, 500328, 499864, 500328, 500793, 25521840],
    'a class changes, and one kind goes on': [1124250, 1124251, 1124252, 1124253, 562125.5, 562126.5, 562127.5, 562128.5, 1124250, 1124251, 3372750, 3372751, 3372752, 3372753, 3372754, 3372755, 3372756, 3372757, 3372758, 3372759, 3372760, 3372761, 3372762, 3372763, 3372764, 3372765, 3372766, 3372767, 3372768, 3372769, 3372770, 3372771, 3372772, 3372773, 3372774, 3372775, 3372776, 3372777, 3372778, 3372779, 3372780, 3372781, 3372782, 3372783, 3372784, 3372785, 3372786, 3372787, 3372788, 3372789],
    'what a call does before its loop': [7140, 7141, 7142, 7143, 7144, 7145, 7146, 7147, 7148, 7149, 7150, 7151, 7152, 7153, 7154, 7155, 7156, 7157, 7158, 7159, 7160, 7161, 7162, 7163, 7164, 7165, 7166, 7167, 7168, 7169, 7170, 7171, 7172, 7173, 7174, 7175, 7176, 7177, 7178, 7179, 7180, 7181, 7182, 7183, 7184, 7185, 7186, 7187, 7188, 7189, 7190, 7191, 7192, 7193, 7194, 7195, 7196, 7197, 7198, 7199, 3570.0, 3570.5, 3571.0, 3571.5, 3572.0, 3572.5, 3573.0, 3573.5, 3574.0, 3574.5, 3575.0, 3575.5, 3576.0, 3576.5, 3577.0, 3577.5, 3578.0, 3578.5, 3579.0, 3579.5, 3580.0, 3580.5, 3581.0, 3581.5, 3582.0, 3582.5, 3583.0, 3583.5, 3584.0, 3584.5, 3585.0, 3585.5, 3586.0, 3586.5, 3587.0, 3587.5, 3588.0, 3588.5, 3589.0, 3589.5, 3590.0, 3590.5, 3591.0, 3591.5, 3592.0, 3592.5, 3593.0, 3593.5, 3594.0, 3594.5, 3595.0, 3595.5, 3596.0, 3596.5, 3597.0, 3597.5, 3598.0, 3598.5, 3599.0, 3599.5, 3600.0, 3600.5, 3601.0, 3601.5, 3602.0, 3602.5, 3603.0, 3603.5, 3604.0, 3604.5, 3605.0, 3605.5, 3606.0, 3606.5, 3607.0, 3607.5, 3608.0, 3608.5, 3609.0, 3609.5, 3610.0, 3610.5, 3611.0, 3611.5, 3612.0, 3612.5, 3613.0, 3613.5, 3614.0, 3614.5, 3615.0, 3615.5, 3616.0, 3616.5, 3617.0, 3617.5, 3618.0, 3618.5, 3619.0, 3619.5, 3620.0, 3620.5, 3621.0, 3621.5, 3622.0, 3622.5, 3623.0, 3623.5, 3624.0, 3624.5, 3625.0, 3625.5, 3626.0, 3626.5, 3627.0, 3627.5, 3628.0, 3628.5, 3629.0, 3629.5, 3630.0, 3630.5, 3631.0, 3631.5, 3632.0, 3632.5, 3633.0, 3633.5, 3634.0, 3634.5, 3635.0, 3635.5, 3636.0, 3636.5, 3637.0, 3637.5, 3638.0, 3638.5, 3639.0, 3639.5, 3640.0, 3640.5, 3641.0, 3641.5, 3642.0, 3642.5, 3643.0, 3643.5, 3644.0, 3644.5, 3645.0, 3645.5, 3646.0, 3646.5, 3647.0, 3647.5, 3648.0, 3648.5, 3649.0, 3649.5, 3650.0, 3650.5, 3651.0, 3651.5, 3652.0, 3652.5, 3653.0, 3653.5, 3654.0, 3654.5, 3655.0, 3655.5, 3656.0, 3656.5, 3657.0, 3657.5, 3658.0, 3658.5, 3659.0, 3659.5, 3660.0, 3660.5, 3661.0, 3661.5, 3662.0, 3662.5, 3663.0, 3663.5, 3664.0, 3664.5, 3665.0, 3665.5, 3666.0, 3666.5, 3667.0, 3667.5, 3668.0, 3668.5, 3669.0, 3669.5, 3670.0, 3670.5, 3671.0, 3671.5, 3672.0, 3672.5, 3673.0, 3673.5, 3674.0, 3674.5, 3675.0, 3675.5, 3676.0, 3676.5, 3677.0, 3677.5, 3678.0, 3678.5, 3679.0, 3679.5, 3680.0, 3680.5, 3681.0, 3681.5, 3682.0, 3682.5, 3683.0, 3683.5, 3684.0, 3684.5, 3685.0, 3685.5, 3686.0, 3686.5, 3687.0, 3687.5, 3688.0, 3688.5, 3689.0, 3689.5, 3690.0, 3690.5, 3691.0, 3691.5, 3692.0, 3692.5, 3693.0, 3693.5, 3694.0, 3694.5, 3695.0, 3695.5, 3696.0, 3696.5, 3697.0, 3697.5, 3698.0, 3698.5, 3699.0, 3699.5, 3700.0, 3700.5, 3701.0, 3701.5, 3702.0, 3702.5, 3703.0, 3703.5, 3704.0, 3704.5, 3705.0, 3705.5, 3706.0, 3706.5, 3707.0, 3707.5, 3708.0, 3708.5, 3709.0, 3709.5, 3710.0, 3710.5, 3711.0, 3711.5, 3712.0, 3712.5, 3713.0, 3713.5, 3714.0, 3714.5, 3715.0, 3715.5, 3716.0, 3716.5, 3717.0, 3717.5, 3718.0, 3718.5, 3719.0, 3719.5, 7140, 7141, 7142, 7143, 7144, 7145, 7146, 7147, 7148, 7149, 7150, 7151, 7152, 7153, 7154, 7155, 7156, 7157, 7158, 7159, 7160, 7161, 7162, 7163, 7164, 7165, 7166, 7167, 7168, 7169, 7170, 7171, 7172, 7173, 7174, 7175, 7176, 7177, 7178, 7179, 7180, 7181, 7182, 7183, 7184, 7185, 7186, 7187, 7188, 7189, 7190, 7191, 7192, 7193, 7194, 7195, 7196, 7197, 7198, 7199, 7200, 7201, 7202, 7203, 7204, 7205, 7206, 7207, 7208, 7209, 7210, 7211, 7212, 7213, 7214, 7215, 7216, 7217, 7218, 7219, 7220, 7221, 7222, 7223, 7224, 7225, 7226, 7227, 7228, 7229, 7230, 7231, 7232, 7233, 7234, 7235, 7236, 7237, 7238, 7239, 7240, 7241, 7242, 7243, 7244, 7245, 7246, 7247, 7248, 7249, 7250, 7251, 7252, 7253, 7254, 7255, 7256, 7257, 7258, 7259, 7260, 7261, 7262, 7263, 7264, 7265, 7266, 7267, 7268, 7269, 7270, 7271, 7272, 7273, 7274, 7275, 7276, 7277, 7278, 7279, 7280, 7281, 7282, 7283, 7284, 7285, 7286, 7287, 7288, 7289, 7290, 7291, 7292, 7293, 7294, 7295, 7296, 7297, 7298, 7299, 7300, 7301, 7302, 7303, 7304, 7305, 7306, 7307, 7308, 7309, 7310, 7311, 7312, 7313, 7314, 7315, 7316, 7317, 7318, 7319, 7320, 7321, 7322, 7323, 7324, 7325, 7326, 7327, 7328, 7329, 7330, 7331, 7332, 7333, 7334, 7335, 7336, 7337, 7338, 7339, 7340, 7341, 7342, 7343, 7344, 7345, 7346, 7347, 7348, 7349, 7350, 7351, 7352, 7353, 7354, 7355, 7356, 7357, 7358, 7359, 7360, 7361, 7362, 7363, 7364, 7365, 7366, 7367, 7368, 7369, 7370, 7371, 7372, 7373, 7374, 7375, 7376, 7377, 7378, 7379, 7380, 7381, 7382, 7383, 7384, 7385, 7386, 7387, 7388, 7389, 7390, 7391, 7392, 7393, 7394, 7395, 7396, 7397, 7398, 7399, 7400, 7401, 7402, 7403, 7404, 7405, 7406, 7407, 7408, 7409, 7410, 7411, 7412, 7413, 7414, 7415, 7416, 7417, 7418, 7419, 7420, 7421, 7422, 7423, 7424, 7425, 7426, 7427, 7428, 7429, 7430, 7431, 7432, 7433, 7434, 7435, 7436, 7437, 7438, 7439],
    'a loop that comes after the one that asked': [14850, 14853, 14856, 14859, 14862, 14865, 14868, 14871, 14874, 14877, 14880, 14883, 14886, 14889, 14892, 14895, 14898, 14901, 14904, 14907, 14910, 14913, 14916, 14919, 14922, 14925, 14928, 14931, 14934, 14937, 14940, 14943, 14946, 14949, 14952, 14955, 14958, 14961, 14964, 14967, 7425.0, 7426.5, 7428.0, 7429.5, 7431.0, 7432.5, 7434.0, 7435.5, 7437.0, 7438.5, 7440.0, 7441.5, 7443.0, 7444.5, 7446.0, 7447.5, 7449.0, 7450.5, 7452.0, 7453.5, 7455.0, 7456.5, 7458.0, 7459.5, 7461.0, 7462.5, 7464.0, 7465.5, 7467.0, 7468.5, 7470.0, 7471.5, 7473.0, 7474.5, 7476.0, 7477.5, 7479.0, 7480.5, 7482.0, 7483.5, 7485.0, 7486.5, 7488.0, 7489.5, 7491.0, 7492.5, 7494.0, 7495.5, 7497.0, 7498.5, 7500.0, 7501.5, 7503.0, 7504.5, 7506.0, 7507.5, 7509.0, 7510.5, 7512.0, 7513.5, 7515.0, 7516.5, 7518.0, 7519.5, 7521.0, 7522.5, 7524.0, 7525.5, 7527.0, 7528.5, 7530.0, 7531.5, 7533.0, 7534.5, 7536.0, 7537.5, 7539.0, 7540.5, 7542.0, 7543.5, 7545.0, 7546.5, 7548.0, 7549.5, 7551.0, 7552.5, 7554.0, 7555.5, 7557.0, 7558.5, 7560.0, 7561.5, 7563.0, 7564.5, 7566.0, 7567.5, 7569.0, 7570.5, 7572.0, 7573.5, 7575.0, 7576.5, 7578.0, 7579.5, 7581.0, 7582.5, 7584.0, 7585.5, 7587.0, 7588.5, 7590.0, 7591.5, 7593.0, 7594.5, 7596.0, 7597.5, 7599.0, 7600.5, 7602.0, 7603.5, 7605.0, 7606.5, 7608.0, 7609.5, 7611.0, 7612.5, 7614.0, 7615.5, 7617.0, 7618.5, 7620.0, 7621.5, 7623.0, 7624.5, 7626.0, 7627.5, 7629.0, 7630.5, 7632.0, 7633.5, 7635.0, 7636.5, 7638.0, 7639.5, 7641.0, 7642.5, 7644.0, 7645.5, 7647.0, 7648.5, 7650.0, 7651.5, 7653.0, 7654.5, 7656.0, 7657.5, 7659.0, 7660.5, 7662.0, 7663.5, 7665.0, 7666.5, 7668.0, 7669.5, 7671.0, 7672.5, 7674.0, 7675.5, 7677.0, 7678.5, 7680.0, 7681.5, 7683.0, 7684.5, 7686.0, 7687.5, 7689.0, 7690.5, 7692.0, 7693.5, 7695.0, 7696.5, 7698.0, 7699.5, 7701.0, 7702.5, 7704.0, 7705.5, 7707.0, 7708.5, 7710.0, 7711.5, 7713.0, 7714.5, 7716.0, 7717.5, 7719.0, 7720.5, 7722.0, 7723.5, 7725.0, 7726.5, 7728.0, 7729.5, 7731.0, 7732.5, 7734.0, 7735.5, 7737.0, 7738.5, 7740.0, 7741.5, 7743.0, 7744.5, 7746.0, 7747.5, 7749.0, 7750.5, 7752.0, 7753.5, 7755.0, 7756.5, 7758.0, 7759.5, 7761.0, 7762.5, 7764.0, 7765.5, 7767.0, 7768.5, 7770.0, 7771.5, 7773.0, 7774.5, 7776.0, 7777.5, 7779.0, 7780.5, 7782.0, 7783.5, 7785.0, 7786.5, 7788.0, 7789.5, 7791.0, 7792.5, 7794.0, 7795.5, 7797.0, 7798.5, 7800.0, 7801.5, 7803.0, 7804.5, 7806.0, 7807.5, 7809.0, 7810.5, 7812.0, 7813.5, 7815.0, 7816.5, 7818.0, 7819.5, 7821.0, 7822.5, 7824.0, 7825.5, 7827.0, 7828.5, 7830.0, 7831.5, 7833.0, 7834.5, 7836.0, 7837.5, 7839.0, 7840.5, 7842.0, 7843.5, 7845.0, 7846.5, 7848.0, 7849.5, 7851.0, 7852.5, 7854.0, 7855.5, 7857.0, 7858.5, 7860.0, 7861.5, 7863.0, 7864.5, 7866.0, 7867.5, 7869.0, 7870.5, 7872.0, 7873.5, 14850, 14853, 14856, 14859, 14862, 14865, 14868, 14871, 14874, 14877, 14880, 14883, 14886, 14889, 14892, 14895, 14898, 14901, 14904, 14907, 14910, 14913, 14916, 14919, 14922, 14925, 14928, 14931, 14934, 14937, 14940, 14943, 14946, 14949, 14952, 14955, 14958, 14961, 14964, 14967, 14970, 14973, 14976, 14979, 14982, 14985, 14988, 14991, 14994, 14997, 15000, 15003, 15006, 15009, 15012, 15015, 15018, 15021, 15024, 15027, 15030, 15033, 15036, 15039, 15042, 15045, 15048, 15051, 15054, 15057, 15060, 15063, 15066, 15069, 15072, 15075, 15078, 15081, 15084, 15087, 15090, 15093, 15096, 15099, 15102, 15105, 15108, 15111, 15114, 15117, 15120, 15123, 15126, 15129, 15132, 15135, 15138, 15141, 15144, 15147],
    'a loop gets hot while the other kind is there': [84, 87, 90, 93, 96, 99, 102, 105, 108, 111, 114, 117, 120, 123, 126, 129, 132, 135, 138, 141, 144, 147, 150, 153, 156, 159, 162, 165, 168, 171, 174, 177, 180, 183, 186, 189, 192, 195, 198, 201, 204, 207, 210, 213, 216, 219, 222, 225, 228, 231, 234, 237, 240, 243, 246, 249, 252, 255, 258, 261, 42.0, 43.5, 45.0, 46.5, 48.0, 49.5, 51.0, 52.5, 54.0, 55.5, 57.0, 58.5, 60.0, 61.5, 63.0, 64.5, 66.0, 67.5, 69.0, 70.5, 72.0, 73.5, 75.0, 76.5, 78.0, 79.5, 81.0, 82.5, 84.0, 85.5, 87.0, 88.5, 90.0, 91.5, 93.0, 94.5, 96.0, 97.5, 99.0, 100.5, 102.0, 103.5, 105.0, 106.5, 108.0, 109.5, 111.0, 112.5, 114.0, 115.5, 117.0, 118.5, 120.0, 121.5, 123.0, 124.5, 126.0, 127.5, 129.0, 130.5, 132.0, 133.5, 135.0, 136.5, 138.0, 139.5, 141.0, 142.5, 144.0, 145.5, 147.0, 148.5, 150.0, 151.5, 153.0, 154.5, 156.0, 157.5, 159.0, 160.5, 162.0, 163.5, 165.0, 166.5, 168.0, 169.5, 171.0, 172.5, 174.0, 175.5, 177.0, 178.5, 180.0, 181.5, 183.0, 184.5, 186.0, 187.5, 189.0, 190.5, 192.0, 193.5, 195.0, 196.5, 198.0, 199.5, 201.0, 202.5, 204.0, 205.5, 207.0, 208.5, 210.0, 211.5, 213.0, 214.5, 216.0, 217.5, 219.0, 220.5, 222.0, 223.5, 225.0, 226.5, 228.0, 229.5, 231.0, 232.5, 234.0, 235.5, 237.0, 238.5, 240.0, 241.5, 243.0, 244.5, 246.0, 247.5, 249.0, 250.5, 252.0, 253.5, 255.0, 256.5, 258.0, 259.5, 261.0, 262.5, 264.0, 265.5, 267.0, 268.5, 270.0, 271.5, 273.0, 274.5, 276.0, 277.5, 279.0, 280.5, 282.0, 283.5, 285.0, 286.5, 288.0, 289.5, 291.0, 292.5, 294.0, 295.5, 297.0, 298.5, 300.0, 301.5, 303.0, 304.5, 306.0, 307.5, 309.0, 310.5, 312.0, 313.5, 315.0, 316.5, 318.0, 319.5, 321.0, 322.5, 324.0, 325.5, 327.0, 328.5, 330.0, 331.5, 333.0, 334.5, 336.0, 337.5, 339.0, 340.5, 342.0, 343.5, 345.0, 346.5, 348.0, 349.5, 351.0, 352.5, 354.0, 355.5, 357.0, 358.5, 360.0, 361.5, 363.0, 364.5, 366.0, 367.5, 369.0, 370.5, 372.0, 373.5, 375.0, 376.5, 378.0, 379.5, 381.0, 382.5, 384.0, 385.5, 387.0, 388.5, 390.0, 391.5, 393.0, 394.5, 396.0, 397.5, 399.0, 400.5, 402.0, 403.5, 405.0, 406.5, 408.0, 409.5, 411.0, 412.5, 414.0, 415.5, 417.0, 418.5, 420.0, 421.5, 423.0, 424.5, 426.0, 427.5, 429.0, 430.5, 432.0, 433.5, 435.0, 436.5, 438.0, 439.5, 441.0, 442.5, 444.0, 445.5, 447.0, 448.5, 450.0, 451.5, 453.0, 454.5, 456.0, 457.5, 459.0, 460.5, 462.0, 463.5, 465.0, 466.5, 468.0, 469.5, 471.0, 472.5, 474.0, 475.5, 477.0, 478.5, 480.0, 481.5, 483.0, 484.5, 486.0, 487.5, 489.0, 490.5, 84, 87, 90, 93, 96, 99, 102, 105, 108, 111, 114, 117, 120, 123, 126, 129, 132, 135, 138, 141, 144, 147, 150, 153, 156, 159, 162, 165, 168, 171, 174, 177, 180, 183, 186, 189, 192, 195, 198, 201, 204, 207, 210, 213, 216, 219, 222, 225, 228, 231, 234, 237, 240, 243, 246, 249, 252, 255, 258, 261, 264, 267, 270, 273, 276, 279, 282, 285, 288, 291, 294, 297, 300, 303, 306, 309, 312, 315, 318, 321, 324, 327, 330, 333, 336, 339, 342, 345, 348, 351, 354, 357, 360, 363, 366, 369, 372, 375, 378, 381, 384, 387, 390, 393, 396, 399, 402, 405, 408, 411, 414, 417, 420, 423, 426, 429, 432, 435, 438, 441, 444, 447, 450, 453, 456, 459, 462, 465, 468, 471, 474, 477, 480, 483, 486, 489, 492, 495, 498, 501, 504, 507, 510, 513, 516, 519, 522, 525, 528, 531, 534, 537, 540, 543, 546, 549, 552, 555, 558, 561, 564, 567, 570, 573, 576, 579, 582, 585, 588, 591, 594, 597, 600, 603, 606, 609, 612, 615, 618, 621, 624, 627, 630, 633, 636, 639, 642, 645, 648, 651, 654, 657, 660, 663, 666, 669, 672, 675, 678, 681, 684, 687, 690, 693, 696, 699, 702, 705, 708, 711, 714, 717, 720, 723, 726, 729, 732, 735, 738, 741, 744, 747, 750, 753, 756, 759, 762, 765, 768, 771, 774, 777, 780, 783, 786, 789, 792, 795, 798, 801, 804, 807, 810, 813, 816, 819, 822, 825, 828, 831, 834, 837, 840, 843, 846, 849, 852, 855, 858, 861, 864, 867, 870, 873, 876, 879, 882, 885, 888, 891, 894, 897, 900, 903, 906, 909, 912, 915, 918, 921, 924, 927, 930, 933, 936, 939, 942, 945, 948, 951, 954, 957, 960, 963, 966, 969, 972, 975, 978, 981, 984, 987, 990, 993, 996, 999, 1002, 1005, 1008, 1011, 1014, 1017, 1020, 1023, 1026, 1029, 1032, 1035, 1038, 1041, 1044, 1047, 1050, 1053, 1056, 1059, 1062, 1065, 1068, 1071, 1074, 1077, 1080, 1083, 1086, 1089, 1092, 1095, 1098, 1101, 1104, 1107, 1110, 1113, 1116, 1119, 1122, 1125, 1128, 1131, 1134, 1137, 1140, 1143, 1146, 1149, 1152, 1155, 1158, 1161, 1164, 1167, 1170, 1173, 1176, 1179, 1182, 1185, 1188, 1191, 1194, 1197, 1200, 1203, 1206, 1209, 1212, 1215, 1218, 1221, 1224, 1227, 1230, 1233, 1236, 1239, 1242, 1245, 1248, 1251, 1254, 1257, 1260, 1263, 1266, 1269, 1272, 1275, 1278, 1281, 1284, 1287, 1290, 1293, 1296, 1299, 1302, 1305, 1308, 1311, 1314, 1317, 1320, 1323, 1326, 1329, 1332, 1335, 1338, 1341, 1344, 1347, 1350, 1353, 1356, 1359, 1362, 1365, 1368, 1371, 1374, 1377, 1380, 1383, 1386, 1389, 1392, 1395, 1398, 1401, 1404, 1407, 1410, 1413, 1416, 1419, 1422, 1425, 1428, 1431, 1434, 1437, 1440, 1443, 1446, 1449, 1452, 1455, 1458, 1461, 1464, 1467, 1470, 1473, 1476, 1479, 1482, 1485, 1488, 1491, 1494, 1497, 1500, 1503, 1506, 1509, 1512, 1515, 1518, 1521, 1524, 1527, 1530, 1533, 1536, 1539, 1542, 1545, 1548, 1551, 1554, 1557, 1560, 1563, 1566, 1569, 1572, 1575, 1578, 1581, 1584, 1587, 1590, 1593, 1596, 1599, 1602, 1605, 1608, 1611, 1614, 1617, 1620, 1623, 1626, 1629, 1632, 1635, 1638, 1641, 1644, 1647, 1650, 1653, 1656, 1659, 1662, 1665, 1668, 1671, 1674, 1677, 1680, 1683, 1686, 1689, 1692, 1695, 1698, 1701, 1704, 1707, 1710, 1713, 1716, 1719, 1722, 1725, 1728, 1731, 1734, 1737, 1740, 1743, 1746, 1749, 1752, 1755, 1758, 1761, 1764, 1767, 1770, 1773, 1776, 1779, 1782, 1785, 1788, 1791, 1794, 1797, 1800, 1803, 1806, 1809, 1812, 1815, 1818, 1821, 1824, 1827, 1830, 1833, 1836, 1839, 1842, 1845, 1848, 1851, 1854, 1857, 1860, 1863, 1866, 1869, 1872, 1875, 1878, 1881],
    'called from native code, a kind for a while': [2935800, 12959250.0, 25918500, 12959250.0],
    'a recursion, a kind for a while': [377, 377, 377, 144.0, 144.0, 144.0, 377, 144.0, 377, 144.0, 377, 144.0],
    'floats, then ints, in two loops': [[89850.0, 89850.0, 179700.0], [89850.0, 89850.0, 179700.0], [89850.0, 89850.0, 179700.0], [89850.0, 89850.0, 179700.0], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [179700, 179700, 359400], [89850.0, 89850.0, 179700.0], [89850.0, 89850.0, 179700.0], [89850.0, 89850.0, 179700.0], [89850.0, 89850.0, 179700.0]],
    'a list of each kind from the start': [[89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0], [89850.0, 179700, 269550.0]],
    'a caller that stays in machine code': [7140, 3570.0, [3570.0, 3570.0, 3570.0, 3570.0, 3570.0, 3570.0, 3570.0, 3570.0]],
    'a call of each in turn, from machine code': [[1770, 1770], [1770, 885.0], [885.0, 1770]],
    'in turn, in loops of a few trips': [28, 14.0],
    'what comes before the first typed instruction happens once': [(414153904, 3400, None), (625984302, 3400, None), (922220968, 3400, (1803, 0, 1601.5, 0)), (338957262, 3400, (3, 1800, 1.5, 1600)), (834861602, 3400, (1800, 1600)), (225510982, 3400, None), (414153904, 3400, None), (414153904, 3400, None), (206242318, 2400, None), (3400, 3400, [1, 1, 3], [0.5, 0.5, 1.5])],
    'a function without loops, from machine code': [(3, 400), (1.5, 3000), (3, 3000), (1.5, 3000)],
    'floats after the last loop': [10.0, 10.0],
    'floats after the last loop, the second code': [9906, 4953.0, 9906, 4953.0],
    'a recursion with a list': [(1597, 2584), (1597, 2584), (377.0, 610), (1597, 2584), (377.0, 610), (1597, 2584)],
    'floats after the last loop, calls through C': [1.5, 0.0, 6190.5, 6190.5],
    'other types before the loop are a second code': [1, 0, 4956, 2478.0, 4956, 2478.0],
    'an effect, then the typed instruction, a call of each in turn': [[1770, 1770], [1770, 885.0], 6600],
    'floats after two loops': [19814.0, 19814.0],
    'a callee the caller inlines, four times over': [[6000, 6001, 6002, 6003, 300, 301, 302, 6000, 6001, 6002, 6003, 3000.5, 3001.5, 3002.5, 3003.5, 3004.5, 3005.5, 3000, 250.5, 3001, 251.5, 3002, 252.5, 3003, 253.5], [6000, 6001, 6002, 6003, 300, 301, 302, 6000, 6001, 6002, 6003, 3000.5, 3001.5, 3002.5, 3003.5, 3004.5, 3005.5, 3000, 250.5, 3001, 251.5, 3002, 252.5, 3003, 253.5], [6000, 6001, 6002, 6003, 300, 301, 302, 6000, 6001, 6002, 6003, 3000.5, 3001.5, 3002.5, 3003.5, 3004.5, 3005.5, 3000, 250.5, 3001, 251.5, 3002, 252.5, 3003, 253.5], [6000, 6001, 6002, 6003, 300, 301, 302, 6000, 6001, 6002, 6003, 3000.5, 3001.5, 3002.5, 3003.5, 3004.5, 3005.5, 3000, 250.5, 3001, 251.5, 3002, 252.5, 3003, 253.5]],
    'in turn from the start, a short loop': [28, 14.0, 6080, 126210.0],
    'in turn after a while, a loop of nine, called by the module': [36, 18.0, 6300, 172800.0],
    'in turn from the start, a loop of eight, called by the module': [28, 14.0, 6000, 126000.0],
    'two short loops, in turn from the start': [85, 42.5, 85, 85, 42.5, 42.5],
    'two short loops, a kind for a while and then in turn': [85, 85, 85, 42.5, 85, 85, 42.5, 42.5],
    'two loops of a hundred, in turn from the start': [14851, 7425.5, 14851, 14851, 7425.5, 7425.5],
    'subscripts nothing had run when the first code was made': [68, 33.5, 68],
    'a branch and a unary minus after the last loop': [2473.5, 1000002475.0, -2473.5],
    'three kinds from the start': [28, 14.0, 28, 6120, 140350.0],
    'one call of a kind, then the other for good': [3.0, 3041, 9036.0],
    'a long loop in a call of another kind': [6, 9999950000.0],
    'a recursion of two kinds from the start': [(233, 377, 89.0, 144), (233, 377, 89.0, 144), (233, 377, 89.0, 144), (233, 377, 89.0, 144), (233, 377, 89.0, 144), (233, 377, 89.0, 144)],
    'a later loop of the first kind, when there are two codes': [1170.0, 1300, 1802580.0],
    'a callee in line, and the caller compiled again on the way to its second code': [9, 2.25, 9, 2.25],
}


for name, wanted, source in CASES:
    case = {}
    exec(source, case)
    got = case['main']()
    assert got == EXPECTED[name], (name, got)

try:
    import os
except ImportError:
    os = None
import sys


def run_child(source):
    """(exit code, what it printed, its TINYPY_JIT_STATS line as a dict or None)."""
    child, out, err = 'second_code_types_child.py', 'second_code_types_child.out', 'second_code_types_child.err'
    with open(child, 'w') as f:
        f.write(source)
    if sys.platform == 'win32':
        cmd = '"set TINYPY_JIT_STATS=1&& "' + sys.executable + '" ' + child + ' > ' + out + ' 2> ' + err + '"'
    else:
        cmd = 'TINYPY_JIT_STATS=1 "' + sys.executable + '" ' + child + ' > ' + out + ' 2> ' + err
    code = os.system(cmd)
    with open(out, 'r') as f:
        printed = f.read()
    with open(err, 'r') as f:
        report = f.read()
    for path in (child, out, err):
        os.remove(path)
    stats = None
    if '] compiled=' in report:     # a build without the JIT prints nothing
        stats = {}
        for word in ('compiled=' + report.split('] compiled=')[1].split('\n')[0]).split():
            key, value = word.split('=')
            stats[key] = int(value)
        stats['helper_calls'] = 0
        for line in report.split('\n'):
            if '] helper calls ' in line:
                stats['helper_calls'] += int(line.split()[-1])
    return code, printed, stats, report


# An entry counts as failed when it leaves without a trip of a loop or a
# helper call. A run that makes every loop leave every few trips
# (TINYPY_JIT_FUEL, which this process cannot see) has no such entry: nothing
# is ever given up there, and no second code made. One loop tells: it leaves
# at its poll three times, or a great many.
PROBE = """
def spin(n):
    s = 0
    for i in range(n):
        s ^= i
    return s
print(spin(100000))
"""

# A run that makes the calls without a frame leave now and then
# (TINYPY_JIT_FAST_STRESS, which this process cannot see either) sends a
# recursion to the interpreter many times more: where a bound has a third
# number, that is the most there. A recursion tells: none of its calls leaves,
# or hundreds.
RECURSION = """
def walk(n, acc):
    if n < 2:
        acc[0] += 1
        return n
    return walk(n - 1, acc) + walk(n - 2, acc)
acc = [0]
print(walk(17, acc), acc[0])
"""

# A run that collects at every chance (TINYPY_GC_STRESS, which this process
# cannot see either) has native code leave wherever a collection is due
# before an allocation: the counts are no longer the cases', and only their
# values are looked at. Objects made in a compiled loop tell: no exit to the
# interpreter, or hundreds.
COLLECTING = """
class Cell:
    def __init__(self, v):
        self.v = v

def pile(n):
    cells = [Cell(v) for v in range(n)]
    return len(cells)
print(pile(600))
"""

if os is not None and sys.executable != '':
    code, printed, stats, report = run_child(COLLECTING)
    assert code == 0 and printed.strip() == '600', (printed, report)
    quiet = stats is None or stats['resumes'] < 16
    code, printed, stats, report = run_child(PROBE)
    assert code == 0 and printed.strip() == '0', (printed, report)
    counted = stats is not None and stats['compiled'] != 0 and stats['resumes'] < 16
    code, printed, stats, report = run_child(RECURSION)
    assert code == 0 and printed.strip() == '1597 2584', (printed, report)
    calm = stats is not None and stats['resumes'] < 16
    for name, wanted, source in CASES:
        code, printed, stats, report = run_child(source + '\nprint(main())\n')
        assert code == 0, (name, report)
        assert printed.strip() == repr(EXPECTED[name]), (name, printed)
        if stats is None or stats['compiled'] == 0:
            continue    # nor does a mode that keeps native code out compile anything
        if counted and not quiet:
            continue
        if not counted:
            # (...no second code for an entry that left: one is still asked for by a loop that gets hot in a
            # call of another kind than the function's code is for, never more than the case has.)
            most = wanted.get('type_versions', 0)
            most = most[1] if type(most) is tuple else most
            assert stats['disabled_entries'] == 0 and stats.get('type_versions', 0) <= most, (name, report)
            wanted = {'bound_recompiles': wanted['bound_recompiles']} if name == 'an empty range past the end' else {}
        for key in wanted:
            want = wanted[key]
            have = stats.get(key, 0)
            if type(want) is tuple:
                most = want[1] if calm or len(want) == 2 else want[2]
                assert have >= want[0] and (most is None or have <= most), (name, key, report)
            else:
                assert have == want, (name, key, report)

print('ok')
