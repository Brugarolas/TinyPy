# TinyPy lightweight tracing-region JIT

## Memory, third round: an instance is its own storage, 16 bytes besides its fields (2027-01-02)

The object header of `tarea-memoria.md`, phase 3. On top of the second
round (below):

| | before | after |
|---|---|---|
| `primes` | 123.0 MB | 113.6 MB |
| `merkletrees` | 134.0 MB | 112.1 MB |
| `gc_live_heap` | 25.5 MB | 24.0 MB |
| an instance with no attribute (with its place in a list) | 48.7 B | 32.9 B |
| an instance with two attributes | 81.6 B | 65.3 B |
| with four, with eight | 113.8 B, 180.4 B | 97.8 B, 165.2 B |

The suite (75 programs, against the second round): time 0.999 with the JIT
and 1.000 without, instructions 0.999 and 0.995. `merkletrees` retires 5.2 %
fewer instructions with the JIT and takes 13 % less time (16 bytes fewer per
node to allocate, trace and copy; five major collections where there were
six); `polymorphic_fields` 1.7 % fewer, `primes` 0.5 %. Without the JIT every
read and write of an attribute is shorter (the storage was asked from a
function of `shape.c`, and loaded): `nbody` 6.2 % fewer instructions,
`merkletrees` 5.2 %, `with_body_plain` 4.2 %, `vec` 3.8 %, `primes` 3.7 %,
`polymorphic_fields` 3.2 %. The most gained by a program: `gc_live_heap`,
0.46 % with the JIT and 0.22 % without. It is 40 full collections of 100,000
instances, which were 64 bytes and are 48: an object of 64 bytes never lies
across two of Immix's 128-byte lines, one of 48 does, and marks both. The
same program with instances of three attributes (80 bytes before, 64 now)
retires 0.98 % fewer; of six (128, 112), 0.76 % more.

### The layout

An instance was a `PyObject` (8 bytes), a pointer to its `ShapeStorage` (8),
and that storage right behind it almost always: the shape (8), `capacity`
and `is_inline` (8), the values. Every read of a field loaded the pointer
first.

Now the object is its storage. `struct ShapeStorage` is eight bytes of
header, the shape and the values, and a `PyObject` whose `slots` is
`TINYPY_OBJ_SHAPED_SLOTS` is one: the header is its own, the shape is the
first word of `flex`. The capacity is what the allocation has
(`(size_8b - 2) / 2`: an instance is 16 bytes and 16 per slot, 32 slots at
most as before, so it is always an Immix object, whose `size_8b` is exact).
"The register with the storage" that all the compiled code is written
around is the object's address: the ten loads of it are gone, and what
addressed `storage->shape` and `storage->values[i]` through `offsetof` did
not change.

### An instance that outgrows its allocation

It moves its fields to a block from `malloc` with the same layout, as it did
(the storage was "inline" or not): its `slots` becomes
`TINYPY_OBJ_MOVED_SLOTS` (-3), the word that held the shape holds the
block's address, and it is registered to free the block when it dies. The
block's eight bytes of header are laid out as a `PyObject`'s: `slots` is its
capacity, and `size_8b` what an object of that capacity would have there,
254 at most. So the question of a cached store that adds an attribute, "is
there room for slot i", is one byte compared with what the cache keeps for
the slot (`TINYPY_SHAPE_ROOM`, in `index1`), the same instructions for both
kinds as the old load of `capacity`. From slot 126 on a block's byte says
no, and the generic store, which reads the exact capacity, does it.

A storage still changes only when the shape does: the caches and the
compiled code guard the `Shape*` and nothing else, as before.

What reads a field when the instance may be of either kind:

- The interpreter and its caches: `ShapeObject__fields(obj)`, one
  comparison of `slots` (`PyObject__is_shaped` is one too: the two values
  below the dict's).
- Compiled code driven by a cache (the class is whichever the cache holds
  when it runs): it compared `slots` with -2 already. Not -2: -3 loads the
  block, anything else misses. One instruction and one load fewer than
  before for an instance that has not moved.
- Regions and fast bodies know the class, and for a pure Python class did
  not look at `slots` at all. They are compiled for what the class's
  instances have been so far (`ShapeArena::moved`, `jit_class_moved`). None
  has moved: the instance is taken for its storage. Nothing is assumed by
  that: the shape check every field access rests on compares the word after
  the header with a `Shape*`, and a moved instance has a block's address
  there, so it fails the check as an instance of another shape would. (An
  instance the code builds itself has room for the deepest shape of its
  class up to 32 slots, and a shape deeper than that was reached by an
  instance that moved.) Some has: `slots` is compared and the block loaded,
  two instructions more than before on the way of an instance that has not
  moved.

Code compiled for a class before its first instance moved is right and no
longer good: it leaves at every moved instance, and a loop that always
leaves is given up. So a code remembers the classes it took that way (eight;
one more and it is compiled to look), `shape.c` tells the JIT when a class
has its first moved instance (`RegJit__class_moved`), and the codes that
remember it are stale: compiled again through the path of a moved
`type_version`, four times a function at most. The type version itself does
not move: nothing else is compiled again. (The first version asked "has any
class been marked since I last looked" inside `code_is_stale`: five
instructions at every entry from C, 0.55 % of `with_body`.)

| (JIT, against the second round) | time | instructions |
|---|---|---|
| a loop over one object of 12 attributes set in `__init__` | -1.9 % | -0.06 % |
| the same, 11 of them set by a method `__init__` calls (it moves) | -0.9 % | +0.24 % |
| 40 attributes in `__init__` (more than an instance holds) | -0.4 % | +0.24 % |
| n-body over instances that all moved | +1.5 % | +4.4 % |
| over both kinds with one shape | +0.7 % | +3.6 % |
| 2,000 instances; then 1,992 get a third attribute (no room) and 2,000 new ones have it | -22.3 % | -20.6 % |

Without the JIT every row retires 5 to 11 % fewer instructions, moved or
not. The last row with it is the recompilation: on the second round that
loop was given up when the shape changed.

### So that growing is rare

The first eight instances of a class were given four slots while the class
found out how many attributes its instances reach; an object that is the
only one of its class (`self.app`) moved if it had more. Now the first
instance makes the class count the attributes its `__init__` methods store
into `self`, its own and its bases' along the MRO, each name once: the
`OP_STORE_SELF_ATTR` of their source operations (an `OP_STORE_ATTR` after
the load of the first local, when a closure holds `self`). That many slots,
four at least and 32 at most, for the first eight; then the most any
instance has had, as before, so an `__init__` that stores more than its
instances keep costs eight objects.

A dataclass stores its fields from a loop over their names, with no
`self.x =` to count: `len(__dataclass_fields__)` for those. Without it the
first instance of every dataclass of more than four fields moved, and left
its class marked.

Read from the operations when the arena of the class is made, not kept in
the `CodeObject`: nothing new to serialize, and a name the class and its
base both store counts once.

### The collector

The forwarding address of an evacuated object is written over the first
word after its header, which was the storage pointer and is the shape: what
read one from an old copy was already broken, and nothing does (the mover
queues the copy; a parallel marker waits on the busy type; the sweep of
finalizers follows the forwarding first; `TINYPY_GC_VERIFY` aborts on a
reference to an old copy). `gc_copy` no longer follows an inline storage.

`py_applydict` kept the storage across the calls of its callback. With the
object as the storage that would read a shape from an object whose fields
moved out meanwhile: it asks the object again after each call
(`ShapeObject__apply`). No callback there is today runs code or adds
attributes (`tests_c/shape_object_smoke.c` has one that does).

### What was found on the way

- `tinypy_type_shape_arena` is called for every instance made. Counting the
  stores of `__init__` inside it gave its prologue a frame with room for the
  32 names it may collect: 60 instructions where there were 10, every
  construction 1.3 % more. Found with the single-step tracer on one
  `reg_call_construct` (904 instructions before, 908, 860 now); the part
  that makes the arena is a function of its own, reached by a tail call.
- Six rows without the JIT that retire the same instructions and take 10 to
  14 % more time: `try_loop`, `try_body`, `try_raise_1k`, `with_loop`,
  `gen_hot_loop_plain`, `gen_heavy_plain`, all the loop
  `total += (i * 7) % 13 + (i >> 3)`, whose `>>` goes through `reg_binary`
  every trip. Not the data (same addresses
  modulo the heap's base, objects before the loop added and removed), not
  where `regvm.o` starts (padded by 64 to 3,584 bytes: the same): the
  distance from `reg_h_ADD` to `reg_binary`, 0x6040 bytes where it was
  0x6000. The second round's tree with 32 bytes of code that never runs
  inside `reg_method_cache_fill`, which lies between them, has that
  distance and the same 10 to 12 % in four of the six; this tree with 32
  bytes there too (0x6080) is within 2.4 % of the second round in all six,
  and its mean over the suite is 0.997 where this tree's is 1.000. The
  padding is not in the tree: the next change to `regvm.c` throws the coin
  again. (Padding that only moves where `regvm.o` starts says nothing here,
  and an `__asm__` at file scope or a naked function lands at the start of
  the object whatever its place in the source: what moves one function
  against another is code that never runs inside a function between them.)
- A class with instances of two shapes in one loop (an attribute added to
  half of them after the code is hot) is twenty times slower, before and
  after: `nb_late` 14 ms to 318 ms on the second round, 269 ms now. Not
  touched.

### Left out

- The collector putting the fields of a moved instance back into a copy
  when it evacuates it.
- Instances of a class of more than 32 attributes without slots of their
  own: they are made with 32 and move, which leaves 512 bytes unused in
  each. "Some instance went past 32" does not say they all do, and a class
  with one odd instance would pay a `malloc` per object.

### Tests

`tests/415_moved_fields.py` (every size around the edges, the first
instances of classes with and without an `__init__` that says, blocks given
back, caches that meet both kinds, `__dict__`, pickle, old moved instances
holding young objects, what an instance costs: 48 and 16 bytes),
`tests/jit/moved_fields.py` (loops over instances that all moved, over both
kinds with one shape, a class whose first moved instance comes after its
code was compiled, fast bodies, constructions, and a child process whose
statistics say no loop was given up and the stale code was compiled again),
`tests_c/shape_object_smoke.c`. `gc.stats()` has `shape_blocks` and
`shape_moved_classes`. `tools/objfuzz.py` runs random programs over
instances against CPython (seed, count, the collector's stress modes and
JIT fuel, as `tools/dictfuzz.py`).

62 mutants of the change (each built with and without asserts; 20 tests,
the two new ones also under both stress modes of the collector and with
fuel, and the C tests of shapes): 52 caught, 10 pass. What the first run
taught, with 22 passing:

- Eight only cost speed, six in compiled code and two in the interpreter's
  caches: a moved instance failed a check and was served by the slow path,
  with the right result. The child process of `tests/jit/moved_fields.py`
  now reads its own JIT statistics: no loop given up, next to no call to the
  helpers of attribute sites.
- One gave a wrong result that no test saw: a fast body that no longer
  defers its writes (a read may be of what one of them wrote) storing a
  reference into a moved instance, written into the object where its block
  was meant. The code was right and had no test (`relink`).
- `__init__` with its first parameter by another name, or storing into
  another object, and the size of the first block, had none either.

The ten that pass: the slots beyond a shape's count are never read (each is
written by the step that sets the shape that has it), so not clearing them
in a new instance, in a block, or in a block that grew changes nothing;
that `memset` is some 50 of the 860 instructions of a construction in the
interpreter, and it stays as the net under a future step that would set a
shape before its value. The shape copied into a new block is overwritten by
the store that asked for the room. A moved instance the marker's shortcut
for list items does not take goes to the worklist and is traced there. Two
capacity checks of C helpers and the "any other `slots`" of the cache guard
cannot fail (a new instance has room for a plan's fields; no object of a
type with shape caches has a `NameDict`). Two only cost speed: the
interpreter's store cache not applied to moved instances, and stale code
staying stale after its fourth recompilation.

## Memory, second round: the payload and the entries of a dict, finalizers on demand (2027-01-01)

The dicts of `tarea-memoria.md`, phase 2. On top of the first round
(below):

| | before | after |
|---|---|---|
| `primes` | 134.8 MB | 123.0 MB |
| `ldtk_json` | 64.6 MB | 60.8 MB |
| `loop_4` (a dict of two million ints) | 102.3 MB | 87.0 MB |
| a dict object, empty (with its place in a list) | 85.5 B | 59.1 B |
| a dict of one int key, kept | 136 B | 103 B |
| a dict of three keys built by stores | 279 B | 262 B |
| a dict literal of five pairs | 348 B | 299 B |
| a dict literal of ten pairs | 607 B | 527 B |
| `set()`, a set of three ints | 88.5 B, 279 B | 62.0 B, 231 B |
| `[]` | 68.9 B | 59.0 B |

A single big dict moves by where its size falls: the peak is reached when
the entries buffer grows (by a quarter; the old entry was a quarter bigger
than the new one, so the steps of one land on the steps of the other), and
the index is as big as the entries. Dicts of ints of 33 sizes between
100,000 and 3.8 million keys: 10 % less on average, from nothing to 20 %
(the million of `medir-memoria.py`: 57.4 to 56.3 bytes a key; two million:
78.6 MB to 61.8).

The suite (75 programs, against the first round): time 0.994 with the JIT
and 0.993 without, instructions 0.993 and 0.991. No program retires 0.5 %
more (`sort`, whose data is random, moves 25 % between two runs of one
build). `dict_lookup` 21.9 % fewer instructions with the JIT, `dict_1`
11.0 %, `ldtk_json` 4.3 %, `dict_0` 3.2 %, `loop_4` 2.5 %, `primes` 2.3 %;
without it `comprehension_build` 13.5 % and `loop_4` 11.1 % too.

Rows that retire the same instructions and took more time (`with_body`
5 % without the JIT, `vec` 2.6 %, `gc_live_heap` 1.9 % with it): none of
them runs the code that changed. Each tree built four times with inert
padding before `heap.c`'s code (64, 192 and 448 bytes, and none): the
bands of cycles overlap (`with_body` 688 to 717 million against 691 to
724), means within 0.8 % but `descriptors` without the JIT (2.1 %) and
`gc_live_heap` (1.6 %), whose code `heap.c` holds after what was added to
it: where a loop falls in its 64 bytes, which padding by 64 does not move.

### The payload: 48 bytes to 32

`Dict` carried a whole `c11_vector` (with its `elem_size`), the index
capacity, `null_index_value` and `index_is_short`. Now: the two pointers,
`length`, `used`, `room`, and `index_bits`, the logarithm of the index
slots, from which the mask, the width of a slot and its sentinels come (a
shift and a compare where a load was). With the object header, 40 bytes for
a dict where there were 56: 9.7 MB of `primes`.

### An entry: 40 bytes to 32, or 36

An entry was a 64-bit hash, a key and a value. The hash of an int is its
value: a dict whose keys are all ints stores none, and a rebuild reads them
off the keys. From its first key of another kind a dict keeps 32 bits of
each key's hash in an array after the entries (`entries + room`,
`Dict::hashed`): one buffer, two arrays, so that a probe compares hashes in
memory denser than the entries were, and a rebuild reads nothing else. A
key is never touched: nothing of the dict's is kept inside a value it hands
out.

What was tried for the hash of the other keys and did not go in:

- In the key's `extra` (the proposal). Every way a key leaves a dict would
  have to clear it: `keys()`, `items()`, `popitem`, every callback that gets
  a pointer to the entry, and the loops the JIT compiles over entries, which
  copy 16 bytes. A value with `extra` set is a direct await to the
  interpreter (`tinypy_direct_begin`).
- No hash at all for a string kept inside its value (seven bytes at most),
  computed again when the index is rebuilt. With XXH3, which `hash()`
  promises for strings (`tests/084_xxhash.py`), that is some 35 instructions
  a key at each rebuild; with a cheaper hash of its own for them, an object
  whose `__hash__` is `hash(its_name)` would no longer find the entry of the
  string it is equal to.
- Slots of one byte for an index of 128 slots or fewer (and so a block of
  160 bytes for two to four keys of any kind, and 8 to 64 bytes less of
  index for every dict up to 51 keys). A third kind of slot is one more
  decision in every probe and every store: 7 to 10 instructions an
  operation with the probe compiled once for each kind (`int_miss` +8.5 %,
  inserting and deleting +6.1 %), against 2 % to 5 % of the memory of dicts
  that size.
- An index of eight slots in the block of two to four keys (160 bytes with
  hashes, not 176). The fifth key then has to slot the four again, some
  hundred instructions, once, for every dict that grows past four.

So: a single key takes 32 bytes (an int) or 36; two to four, a block of 160
or 176; beyond that, 32 or 36 an entry.

A literal says how many pairs it has before its first key
(`tinypy_dict_reserve`): an empty dict only takes note (`Dict::planned`) and
the first store allocates, with hashes or without by that key. Reserving at
once and adding the hashes at the first string cost a literal of three
pairs 11.6 % (a reallocation across size classes).

### Where the instructions went

The code around the layout was rewritten for it, and measured operation by
operation through the C API (scratch `dbench`, instructions an operation,
against the first round):

| | before | after |
|---|---|---|
| lookup, int key, 4 / 100 / 100,000 keys | 132 / 134 / 135 | 92 / 93 / 91 |
| lookup of an int that is not there | 105 | 79 |
| store over an existing int key | 159 | 95 |
| lookup, short string | 266 | 240 |
| lookup, a string of 15 bytes, the same object | 303 | 245 |
| store over an existing string key | 292 | 245 |
| insert and delete an int | 385 | 286 |
| build and drop a dict of 1 / 4 / 16 / 64 ints | 542 / 1258 / 4775 / 16845 | 475 / 1047 / 3893 / 13029 |
| build and drop a dict of 1 / 2 / 4 / 16 / 64 strings | 633 / 1103 / 1640 / 6319 / 22875 | 597 / 1063 / 1586 / 6117 / 22152 |

The same in loops of Python (a function that builds a dict of n keys by
stores and returns it, dropped at once): 3.0 % to 9.1 % fewer instructions
for one to nine int keys, 1.9 % to 2.7 % for string keys, 7.9 % for `{}`;
`**kwargs` of one and three 1.2 % and 1.5 %, a set literal of three 8.1 %,
a literal of three pairs 3.4 %. Dicts that are kept (each one more in a
list of 100,000 to 300,000): 3 % to 18 % fewer, the collector having less
to look at. One loop got slower: `d.copy()` of a dict of one key, 0.6 %.

What it took:

- An int key has a probe of its own, and a leaf: it calls nothing (an entry
  with its hash that is not an int sends it to the careful probe by a tail
  call), so it saves no registers. The probe for every kind of key saved
  twelve, for the calls a string needs (its hash, `memcmp`), and an int paid
  for them at every lookup and every store: 64 instructions for a probe
  that is now 33. `tinypy_dict_lookup_primitive`, which compiled code
  calls, is split the same way.
- The probe is compiled once for each width of slot, for ints and strings
  only, with everything it reads of the dict in registers. Anything that
  needs Python to compare (a float that may equal the int, an object with
  its own `__eq__`) goes to another function, which reads the dict again at
  every step.
- `Dict__store` saves no registers either: the write barrier's call is in a
  copy of the function for the dict that needs it (old, and not yet
  remembered), and every other call is the last thing done. The first key
  of a dict, the second, and the rest (a full buffer, the first key that is
  not an int, a literal's first key) are three functions, each with the
  registers of its own calls.
- A buffer of entries up to 2 KB grows into a new block (`malloc`, two
  copies, `free`): `realloc` copies it too, the new size being of another
  size class, after some 130 instructions finding that out.
- Two strings inside their values are compared as two words; a string on
  the heap that is the very object of the entry is not compared at all.
- The hash kept for an entry is read only when comparing the keys would
  cost more than comparing hashes (a string on the heap that is another
  object, a key only Python can compare). An int, or a string inside its
  value, is compared with the entry's key at once: the key has to be read
  anyway, and the hash is elsewhere in the buffer. With the hash compared
  first, as the entry with its hash beside the key asked for, `primes`
  retired 1.2 % fewer instructions than the first round and took 1.5 %
  more cycles: its 180,000 dicts of one key are looked up when they are not
  in the cache, and the key and the hash of a block of 40 bytes are in two
  lines half of the time. Now: 2.3 % fewer instructions, 1.3 % fewer
  cycles. (Lookups scattered over 300,000 dicts of one, three and eight
  short strings: 22 %, 15 % and 9 % fewer cycles than with the hash first.)
- The first block of a dict is told to the collector in one call that also
  registers it (below).

Before the first three, with the layout as it is now: lookups 8 % to 19 %
faster than the first round, builds through the C API within 2 %, and the
Python loops of int keys 1.6 % to 3.9 % slower (50 to 100 instructions a
dict), which the C harness did not show: it never collects, and it had no
loop of few keys. Found by stepping one store, one creation and one death
of a dict instruction by instruction in lldb and counting them by function
(scratch `trace.py`: 260 against 235 for a first key, with the allocator's
share smaller than before; 210 now): prologues. Counting by function is what says
where; sampling says where the time is, and call counts were equal.

A bug that went with the old probe: a key whose `__eq__` stores into the
dict it is being looked up in (the index is rebuilt under the probe) was
inserted at a slot of the index that was no longer its own: the key could
not be found again, or the next probe never ended (0.8.1 hangs on
`d[g] = 1` with such a `g` and five colliding keys). The probe that runs
Python starts over when the index is another one. `tests/086_dict_storage.py`
has it.

### Finalizers on demand

A dict, a set or a list was registered for finalization when it was
created: a word in the finalizer tables and a look from every collection it
lived through, for something that owns nothing outside the heap until it
stores its first key, or outgrows the items it holds inside the object. Half
the dicts of `primes` never do. `TypePointer::lazy_dtor`: an instance of
such a type without slots is not registered by `ManagedHeap__gcnew`; its own
code does it when it takes its first block (`ManagedHeap__first_block`,
which also counts the bytes toward the next collection: one call, one read
of the current VM, where the growth hook was another).

Every way to a first block has to say so, or the block leaks: for a dict or
a set, the first store, a literal, a copy, a payload taken from another set
(`set_take`); for a list, growing out of the object, `List__move` in both
directions, a change of item kind, the buffer of a sort. Builds with asserts
count the blocks of dicts and of lists (`gc.stats()['dict_blocks']`,
`['list_blocks']`) at the allocation and at the free themselves;
`tests/087_container_blocks.py` goes through every operation that allocates
and checks that all of them come back, and that what was never given a
block is not in the tables.

What it costs a list that does take a buffer: the decision, some 15 to 30
instructions (a flag when it is created, a call when the buffer comes):
0.1 % to 0.9 % of loops that append one to sixteen items to a new list and
drop it or keep it, 1.1 % of a literal of three objects. `[]` built and
dropped: 7.2 % fewer.

### Not done

- No index up to four entries (the fourth item of the phase): the block of
  two to four keys keeps its index, which is what every lookup and the
  compiled insertion read; see the eight-slot variant above for what
  shrinking it costs.
- The value a set never uses (16 bytes an element): the payload and the code
  are the dict's, and an entry of another size there is a stride that is no
  longer a constant in every loop over entries, the JIT's included.

### Tests

`tests/086_dict_storage.py` grew with the layout: keys of every kind in
dicts that keep hashes and dicts that do not, numbers that are equal,
strings inside their values and on the heap, objects equal to an int or to a
string on either side of the lookup, ints and short strings that must not be
taken for each other, a key whose `__eq__` changes the dict, an index of
more than 65536 slots, compiled insertions, and the bytes of each shape.
`tests/087_container_blocks.py` is the leak test of the finalizers on
demand. `tools/dictfuzz.py` (new) generates programs of operations on small
dicts and sets and compares every engine and mode with CPython; it takes a
seed and prints it with the program of any failure.

Mutants of these changes: 47, three of them alive. Two cannot be told
apart by a program (`List__move` of inline items into a list that is always
moved back; the identity shortcut of heap strings without asking whether
the entry's key is a pointer, which needs an int key equal to the address of
the string that is looked up, on its probe path); the third only makes int
keys slower (they take the probe of the other keys). Six leaks are seen
only by builds with asserts, which have the counters.

### Found on the way

- `0.0 == False` and `1.0 == True` are `False` (CPython: `True`), so
  `d[False]` does not find the key `0.0`. Since before 0.8.1; not changed.
- `str` cannot be subclassed.
- Creating an empty dict is 181 instructions, 106 of them in
  `ManagedHeap__gcnew` and two reads of the current VM.
- The index of a big dict: at most half full, and between 2^18 and 2^21
  slots it grows by four: up to 32 bytes of index an entry right after it
  grows, as much as the entry. (That is the jump of a dict of ints from 22 MB at 488,000 keys
  to 40 MB at 547,000.)
- On macOS the footprint of a big buffer that grew by `mach_vm_remap`
  (`build/large_blocks.c`) counts only the pages touched since: a dict of
  1.3 million ints shows 34 MB with 42 MB of entries and 16 MB of index
  alive. Peaks of single big containers there are lower bounds (and a
  dict of a million strings went from 50.8 to 60.3 bytes a key when its
  probes began to read keys where they read hashes: the same memory).
- Instruction counts of a loop that allocates and frees one block of a size
  class at each turn depend on the state the start of the program left
  that class in: if the page in use has a single free block, every
  allocation takes mimalloc's generic path (+60 instructions). A longer
  script path was enough to move a benchmark by 2 %. Measure such loops
  under two paths, or through the C API.

## Memory, first round: how far the major budget bets, the storage of a dict with few keys (2027-01-01)

Measured with `scripts/medir-memoria.py` (peak memory footprint on macOS,
against CPython) and a census of what is alive at the largest collection.
Two changes, and two that were measured and left out.

| | before | after |
|---|---|---|
| `merkletrees` | 190.3 MB | 134.0 MB |
| `primes` | 156.2 MB | 134.8 MB |
| a dict with one key, kept (with its place in a list) | 263 B | 136 B |
| a dict literal of one key | 152 B | 136 B |
| a dict of three keys built by stores | 263 B | 279 B |

No other program of `benchmarks/` and `competitive/` moves by 1 %.

### The bet of the major budget

A major collection waits until the bytes promoted since the last one reach
`live_bytes_at_last_major * major_growth`, and the growth doubles (to 4)
while majors find little dead: a heap that only grows is traced again each
time it is five times bigger, not two. It is a bet that what gets promoted
stays alive, and a program that changes what it does loses all of it.
`merkletrees` builds two trees that stay (two majors find nothing dead: 37 MB
alive, growth 4) and then trees of 12 MB that die as soon as they are
checked, each promoted while it is built: 148 MB of them before a major
looks, on 37 MB of live data.

`TINYPY_GC_MAJOR_GROWTH_LIMIT` (64 MB; `TINYPY_GC_MAJOR_GROWTH_LIMIT=<MB>` in
the environment, for tests and for measuring): the budget never goes over
`max(live, limit)`. The bet is made up to 64 MB; beyond them the heap a
program reaches is at most twice its live data.

What it costs is a major that finds nothing dead, in a heap that only grows.
Where one appears depends on where the majors fall, so a single size says
nothing (the prototype had been measured on `primes` as it is, 5 M: nothing;
with a limit of 48 MB, one more major and 14 %). `primes` at thirteen sizes,
instructions retired against no limit (each with the dict change below):

| limit | 1 M - 5 M (32 - 133 MB) | 5.7 M | 8 M | 10 M | 11.3 M | 14 M | 16 M | 20 M (500 MB) | mean |
|---|---|---|---|---|---|---|---|---|---|
| 64 MB | 0 | +4.8 % | +3.4 % | +2.7 % | +2.4 % | +6.9 % | +6.0 % | +6.0 % | +2.5 % |
| 96 MB | 0 | 0 | +4.8 % | +3.5 % | +3.2 % | +2.7 % | +2.5 % | +6.7 % | +1.8 % |
| 128 MB | 0 | 0 | 0 | +4.3 % | +4.0 % | +3.3 % | +2.9 % | +2.5 % | +1.3 % |
| growth up to 2, no limit | 0 | +5.3 % | +4.1 % | +3.4 % | +3.3 % | +3.1 % | +2.9 % | +2.8 % | +1.9 % |

(Time moves like the instructions: +3 % to +6 % where a major is added.) So
`primes` as the suite has it stays out of it by 12 % of its size, and a
program that builds 150 MB or more of data that stays pays 2.5 % to 7 %:
that is the price of the bound, whatever the number. What the number buys,
on `merkletrees`: 190 MB without a limit, 173 with 128 MB, 150 with 96, 134
with 64, 142 with 48, 139 with 32 (below 64 the majors it adds free nothing
more: the rest is what the young budget promotes). And it scales:
`merkletrees` with depth 18 goes from 739 MB to 534.

Synthetic heaps that grow to 50, 100, 200 and 400 MB (scratch programs; the
limit at 64 MB against none, instructions and peak):

| | 50 MB | 100 MB | 200 MB | 400 MB |
|---|---|---|---|---|
| a list of objects, nothing dies | 0 | 0 | +3.6 % | +1.4 % |
| a dict of tuples, nothing dies | 0 | 0 | 0 | 0 |
| a chain of objects, nothing dies | 0 | 0 | -13 % | +9 % |
| grows, and as much dies old | 0 | -0.8 %, 150 -> 156 MB | +5.3 %, 332 -> 283 MB | +1.7 %, 601 -> 590 MB |
| a fixed live set replaced three times | -14 %, 177 -> 130 MB | -1.4 %, 253 -> 250 MB | -22 %, 669 -> 471 MB | -21 %, 1381 -> 946 MB |
| a table and batches dropped beside it | 0 | +5.2 %, 209 -> 148 MB | +5.3 %, 290 -> 307 MB | +0.9 %, 817 -> 698 MB |

The chain is the worst case there is for a major that finds nothing: the
program does nothing but allocate, and all of it is traced by following
pointers.

Both changes together against the build before them, on the same sizes of
`primes`: 11 % to 14 % less memory at every one, and instructions between
-5.6 % and +3.5 % (5.7 M; +2.0 % at 8 M, +1.5 % at 14 M): what the dict
storage saves pays for most of the added major.

The suite (75 programs, before against after): geometric mean of time 1.0027
with the JIT and 1.0008 without, of instructions 1.0000 and 0.9998; the most
instructions gained by a program, +0.46 % (`sum`, 22 M instructions) and
+0.71 % (`ldtk_json` without the JIT; -0.33 % with it). Majors: `merkletrees`
5 -> 6, every other program the same number.

Not done: a limit that is lifted again by majors that find nothing dead (no
bound at all once a program has grown for a while: `merkletrees` at depth 18
builds 150 MB before its trees start dying); telling promoted garbage from
promoted data before a major (nothing a minor sees differs: both survive it).

Found on the way, not changed: a minor collection traces every item of an
old list that was written since the last one. A list of 5 million objects
that grows by appends is traced whole by each minor: `grow_objs` at 400 MB
spends 295 of its 380 ms there, and the program that replaces its items
3575 of 4000. Cards for big lists would take that away.

### The storage of a dict with few keys

The census of `primes` at its largest collection: 607,000 dicts, 319,000 of
them empty, 180,000 with one key, 52,000 with two; 58 MB of entries
buffers, 29 of them never used. The first key of a dict allocated four
entries (160 bytes) and an index (16).

The prototype gave the first buffers 1, 2 and 4 entries. The suite does not
notice (`dict_0`, `dict_1`, `dict_lookup` and `loop_4` build no small
dicts), but each step is a reallocation, and a dict that goes on growing
pays them all: a dict of two keys built by stores retires 12 % more
instructions, one of three 22 %, a set literal of three 28 %, `**kwargs` of
three 15 % (7 % to 16 % with the steps written as malloc, copy and free; 4 %
to 7 % with buffers of 1 and 4).

What went in asks the allocator for no more blocks than before, and for one
fewer for a single key:

| keys held at once | storage | blocks | bytes, before -> after |
|---|---|---|---|
| none | nothing; the index is a shared table, all empty | 0 | 0 |
| one | that entry; the index is one of eight shared tables with entry 0 in one slot | 1 (was 2) | 176 -> 40 |
| two to four | one block: an index of 16 slots and four entries | 1 (was 2, and a third at four keys) | 176 (192 with four) -> 192 |
| more | an index and an entries buffer of their own, as before | | same |

A literal keeps its exact buffer and an index of its own (one key: the single
shape). The shared tables are read-only: a dict has one exactly when its
buffer holds at most one entry, and that buffer is then full, which is what
makes native code's inline insertion (it checks `length < capacity` before
writing the index) leave the store to `Dict__store`. A dict that loses its
only key keeps the entry as a deleted one, for that reason, and the next key
takes its place.

Instructions retired, loops that build and drop the dict (JIT):

| | 1, 2, 4 entries | what went in |
|---|---|---|
| one key by a store | -1.4 % | -8.6 % |
| two | +12.2 % | -0.6 % |
| three | +22.4 % | 0.0 % |
| four, five | +17.8 %, +14.8 % | -10.0 %, -10.7 % |
| eight, sixteen | +10.6 %, +5.6 % | -8.6 %, -5.1 % |
| `**kwargs` of one, of three | -0.9 %, +15.2 % | -5.7 %, -0.6 % |
| a set of three by `add`, a set literal of three | +15.2 %, +28.1 % | -0.6 %, -1.1 % |
| a dict comprehension of four | +14.4 % | -9.7 % |
| `d.copy()` of one key | -0.5 % | -9.9 % |
| a literal of three | -1.2 % | +0.6 % |

(Four keys and more are faster than before because sixteen slots hold six
entries: the index is not rebuilt at the fourth.) A dict of two or three
keys built by stores takes 16 bytes more than it did (192 against 16 + 160).

Sets are the same payload, so a set of one element takes the 40 bytes too.

General lists were measured and left as they are (a first buffer of four
items, 64 bytes): with first buffers of 1, 2 and 4 items a list of three
appends retires 58 % more instructions and a comprehension of three 51 %;
with 2 and 4, 30 % and 26 %.

`gc.stats()` has `live_bytes` (what the last major left alive, buffers of
containers included) and `promoted_bytes` (since then). A dict with a shared
index no longer counts 16 bytes of index in them. Where asserts are compiled
in it also has `dict_blocks`, the blocks dicts and sets hold: what a test
needs to see a leak.

### Tests

`tests/086_dict_storage.py`: every step between the shapes (one key lost and
taken again, keys that share a slot, deleted entries filling the block,
copies of each shape changed on both sides, literals, keywords, keys whose
hash runs Python, the same in compiled loops), the bytes of each shape
from `gc.stats()`, and, in builds with asserts, that every shape built,
changed, copied and dropped gives its blocks back.
`tests/724_gc_major_budget.py`: two majors that find
nothing dead, then trees that die promoted: the bytes promoted before the
next major, with the limit as it comes and, in a child, with a limit below
the live data.

## Roots the collector had stopped following: a caller's registers above a smaller callee, the buffer of list.sort(), what pickle.dumps() held across `__reduce__` (2026-12-31)

A program that crashed the collector under `TINYPY_GC_STRESS=1
TINYPY_GC_EVACUATE=all` (with and without the JIT; 0.7.1, 0.8.0 and since;
`Assertion failed: (obj->type < vm->types.length)` in `tinypy__gc_drain` in a
debug build). The stress modes are not what it takes: looking for the same
shape elsewhere gave three programs that crash every build since 0.7.1
with the collector as it comes, and the second and the third are other
bugs.

All are references the collector does not trace for a while and that are
used again as they were: to objects that were freed meanwhile, or moved (a
minor collection copies the young objects that survive it, while few do; a
major one empties sparse blocks).

### A caller's registers above a callee with fewer

The reported program, less what does not matter:

```python
def rng(n):
    for i in range(n): yield i
def t18(n):
    big = 0
    for v in rng(n): big += v << 55
    return big
for f in (t9, ..., t18):            # a module-level loop: 14 registers
    for n in (40, 1000, 33000):
        r = f(n)
        print(f.__name__, n, r)
```

A frame of the interpreter lends its call window to the function it calls
(`RegCode::inplace_calls`, `reg_call_simple_prepare`): the callee's
registers begin at the caller's window, inside the caller's own. A callee
with fewer registers than the caller has from there on runs with the stack
pointer below the caller's limit, and the return sets it back to that
limit. The collector traces the value stack up to the stack pointer.

The call cleared the caller's registers above the callee's ("so collecting
in a smaller callee cannot leave dangling roots"), which is half of it:
whatever the callee calls in turn writes there again. Here `t18`'s
registers end one slot short of the module loop's, and the slot is where
`big += v << 55` lays the operands of an addition of big integers: after
the last trip it holds the sum before the last. A collection in `t18` does
not see the slot and frees the integer; `t18` returns; the slot is the
module loop's register 13 again, and the next collection marks what is
there. With `TINYPY_GC_EVACUATE=all` every collection frees and overwrites
everything it moves, so the header read there is whatever came next (a
`range`'s bound as a type: `1000`).

What writes above a callee's registers, each a case of
`tests/722_gc_stack_roots.py`: a function it calls that has more registers
(lent in turn: its registers run on into the first caller's), a generator
it resumes (its calls go above whoever resumed it), a call with keywords or
of a class (the window is copied to the callee's limit), an operator's
method, an exception passing through (the handler's frame gets its limit
back as well). The callers: functions, the module's own frame, a class
body, `exec`.

Without the stress modes it takes a third function between the two, so that
the freed memory is another object's by the time the caller collects:

```python
def deep(n):                    # many registers
    a0 = Box(n); a1 = Box(a0); ...; b7 = Box(b6)
    return ...
def small_call(n):
    r = deep(n)                 # deep's registers run on above small_call's...
    gc.collect()                # ...where this collection does not look
    return r
def small_generator(n): ...     # allocates: the freed memory is something else now
def smaller(n):
    return small_call(n) + small_generator(n)
def wide(n):
    t = [n, n, n, ... 32 of them]
    r = smaller(n)              # back here, deep's registers are wide's own again
    gc.collect()                # and are marked
    return r + len(t)
```

`wide` called eight times from the interpreter: a segmentation fault on
every build from 0.7.1 to 1c7fd59, with the JIT and without.

**The fix** is the collector's (`VM__clear_dead_stack`, vm.c, at the start
of every traversal of the roots): what lies between the stack pointer and
the highest limit of a live frame (`RegVM__frame_limit`) is set to nil.
Those are the only slots that can be below the stack pointer again without
having been written first: a call pushes its window and sets the rest of
its frame's registers to nil, `py_pushtmp()` gives a nil, the other places
that raise the stack pointer write what they raise it over. What is
written there after a collection refers to objects that exist, and still
does at the next one unless it is above the stack pointer again, where it
is cleared again. The mutator pays nothing, and less than it did: the call
no longer clears the caller's registers above the callee, which was a
`memset` of the caller's dead registers at every lent call (a caller with
32 registers to spare calling a one-line function, no JIT: 24.5 -> 19.5 ns
a call; the same caller with none to spare: 19.5 both).

The frame chain is walked once per traversal: 900 frames deep with a
collection every 33 000 allocations, 3.59 G instructions before and after.

### list.sort() merged through a buffer of its own

```python
class Key:
    def __init__(self, v): self.v = v
def keyf(k): return churn(k.v) % 53        # calls and allocates
for r in range(300):
    xs = [Key((i * 7919 + r) % 211) for i in range(40)]
    xs.sort(key=keyf)
```

A segmentation fault within 20 ms on every build since 0.7.1, the collector
as it comes (or `TypeError: unsupported operand type(s) for '%': 'Box' and
'int'`: the list has another object's contents for an item).

`c11__stable_sort` merges two runs into a malloc'd buffer and copies the
buffer back. The comparison, or the key, is Python code: a collection that
starts there moves the items it can (the list was made just before: they
are young) and updates the references it finds, which are the list's. The
buffer's copies stay as they were and are copied back over the list's.
The list being sorted is kept in a rooted list for the duration (so that a
key that touches the list finds it empty); the buffer was the one thing
left outside.

**The fix**: for general values the buffer is where the collector looks, and
every cell of it a value from the start (it is traced whole). A list of up
to 128 items merges through cells of the value stack; a longer one through
the storage of a second rooted list, malloc'd and freed by the sort as the
buffer always was (and with no capacity to its name: the collector adds a
list's capacity to what the heap holds outside itself, which sets its
pace). Lists of numbers and bools are sorted as before: there is nothing in
their items for the collector.

The merge for general values is the list's own now (`list_merge_sort`: the
same merges in the same order, the items moved as the values they are
rather than through `memcpy` with a size it is told at run time, the
comparison called by name). ms, minimum of 15, median of six link orders
(`altbuild_pad.py --shuffle`), no JIT:

| | before | now |
|---|---|---|
| `sorted()` of 200 000 strings | 58.5 | 48.5 |
| of 200 000 ints | 45.3 | 43.3 |
| of 200 000 floats | 48.5 | 46.7 |

(Giving `c11__stable_sort` the buffer as a parameter, which was the first
version, cost the strings 1.2 % at equal instruction counts in every link
order, and nothing when the cells were left unset: a second copy of the
merge loop, placed worse. Hence the list's own.)

### pickle.dumps() across `__reduce__`

```python
class Leaf:
    def __init__(self, v): self.v = v
    def __reduce__(self): return (Leaf, (churn(self.v),))   # calls and allocates
class Holder:
    def __init__(self, n): self.a = Leaf(n); self.b = Leaf(n + 1); self.c = Leaf(n + 2); self.d = Leaf(n + 3)
for r in range(3000):
    data = [Holder(r + k) for k in range(8)]
    back = pickle.loads(pickle.dumps(data))
```

A segmentation fault on every build since 0.7.1, the collector as it comes.
Found by reading: the callback cases below had a pickle among them and it
passed. A value with `__reduce__` is written by calling it, and that is
Python code run between one value of the dump and the next. What the dump
held across it:

* **The fields of the instance being written**, as copies in a vector of
  its own: the sort's buffer again (neither traced nor updated). The crash
  above.
* **What `__reduce__` returned**, in the return slot. The `__reduce__` of
  an argument overwrites the slot, and the tuple, which nothing else refers
  to, is freed by a collection in there while the dump goes on reading its
  arguments (through a pointer into it: C frames pin what they point into,
  they do not keep it alive).
* **Its memo, by address.** The dump pins what it memoizes so that the
  address stays the object's, which is right while the object lives. An
  object that only the dump knew of (an argument made by `__reduce__`) or
  that a `__reduce__` took out of the data dies, a collection frees it, and
  the next object allocated at that address is taken for it: the pickle
  says one value where it means another, with no error. A dump with two
  `__reduce__` that return fresh strings and call `gc.collect()` gave the
  second the first's strings, on every build.
* **Pointers into a dict's entries**, for the key and the value being
  written and, through them, for a list or an instance written inside: a
  `__reduce__` that adds to the dict reallocates the entries, and one that
  takes the pair out leaves the value to the collector.

**The fix** (pickle.c): everything the dump is in the middle of is on the
value stack. The fields are pushed there (their names stay in the vector);
the tuple from `__reduce__` is copied there before anything is read from
it; a dict's key and value are written from two slots of it (the list's
item already was). From the first `__reduce__` on, every memoized object
is also in a list on the stack (`pkl__keep_memoized`): those memoized
before it, which no collection can have freed yet since collections start
in Python code, are added then, so a dump that calls no `__reduce__` keeps
no list. A dict whose size changed while a pair of it was being written is
`RuntimeError: dictionary changed size during iteration`, as it is for
whoever iterates it (and for CPython's pickle); the check is made when a
`__reduce__` ran meanwhile.

`benchmarks/dumps_loads_pkl.py` (no `__reduce__` in it): 126 ms before and
after without the JIT; 262.0 -> 262.3 thousand instructions a dump (+0.1 %:
a pair's two copies, the look at the list at each memo).

### The suite

68 benchmarks, 9 runs, new / old: geomean 0.9987 with the JIT, 0.9996
without. The rows that moved up by 1 % or more (`float_arithmetic`,
`negation_float`, `call_kinds`, `loop_4`, `primes` with the JIT; `dict_0`,
`ldtk_json`, `leaf_calls`, `call_types`, `gen_sum_plain` without) retire
as many instructions as before or fewer (`leaf_calls` 0.4 % fewer,
`ldtk_json` 0.6 %); `dumps_loads_pkl` is the one that retires more, the
0.1 % above. merkletrees, whose counts vary by 1 % from run to run (the
markers' threads): medians of 16 runs, 8823 M before and 8813 M now, 410 ms
both. Sorts of few items, which the first version of the sort's fix had
made slower: 20 000 lists of 8 strings 8.55 -> 6.95 ms, of one and two
4.15 -> 4.05.

### What looks for the next one

* `TINYPY_GC_VERIFY=1` checks that what a reference points to is an object
  (`tinypy__gc_visit_special`: a type the VM has). A stale reference into
  memory that `TINYPY_GC_EVACUATE=all` has overwritten was marked like any
  other and went unnoticed, the bytes there passing for mark bits: the
  reported program needed its memory to be an integer's digits to crash.
* `TINYPY_GC_STACK=poison`: every collection fills the 4096 slots above the
  ones it clears with a mark that is no value, and stops the program when a
  later one finds a mark below the stack pointer (the slot, and the frames
  with their registers' bounds). It checks what the fix takes for granted,
  both ways: a slot the stack pointer rose over that nothing wrote, and
  code that takes a slot above the stack pointer to survive a collection
  (it reads a mark). Every test but the collector's own, with
  `STRESS=1 EVACUATE=all YOUNG_COPY=all VERIFY=1 STACK=poison`, on the
  release builds with and without the JIT, and `tests/jit` again on
  switch+asserts with `TINYPY_JIT_FAST_STRESS=1`: no mark found.
  `EVACUATE=all` makes every collection a major one, so the tests were run
  again with `STRESS=1 YOUNG_COPY=all VERIFY=1 STACK=poison` (minor
  collections, every young object copied): nothing either. Two tests are
  not what they are elsewhere under these modes, 0.7.1 the same:
  `537_generator_chains` has a case that recurses to the limit, with a
  collection at every call it does not end in 25 minutes (without that
  case: 9 s); `717_python_finalizers` asserts the order of five finalizers,
  which under minor collections at every safepoint is 20, 22, 21, 23, 24
  (each runs once).
* A collection at every entry into Python code from C (scratch: three
  lines, in `VM__run_top_frame` and `generator_resume`, under an
  environment variable). A callback with neither a call nor a loop in it
  (`key=lambda k: k.v`) has no safepoint, so the stress modes never
  collect inside one, and that is what most callbacks in the tests are;
  with this every one of them is a collection while the C code that called
  it holds what it holds. Every test but the collector's own, with major
  collections and with minor ones, with and without the JIT: nothing. Not
  in the tree: it is a load and a branch for each call from C.
* `gcfuzz.py` (scratch): programs made of a random choice and order of 35
  workloads (the reported program's eighteen; sort keys and comparisons,
  hashes, reprs, keywords, constructions, operators, context managers,
  closures, exceptions through small callees; pickles), three shapes of
  driver (a module-level loop, straight-line module code with a wide
  expression before each call, a function with registers to spare),
  against CPython under the modes above. Before: 7 of 24 programs fail without the JIT, 4
  with it. With the first fix alone: 3 and 2, every one of them a sort.
  Now: 322 programs over the five builds (major collections, minor
  ones, one every third safepoint, with fast-body stress, with no mode at
  all), none.
* `tests/723_gc_callbacks.py`: 30 cases of C code calling back into Python
  while it holds values (sorts, `min`/`max`, dicts and sets with `__eq__`
  and `__hash__` in Python, `map`/`filter`/`zip`/`reversed`, unpacking,
  `str.join`, formatting, `pickle` with `__reduce__`, `reduce`,
  descriptors, `__getattr__`, `__missing__`, iterators, `__del__`), every
  callback calling and allocating, results against CPython through a
  checksum; then sort after sort of a few fresh objects, and the sort at
  every length up to 70 and around 128 and 256 (stable, keyed, reversed,
  the list intact when a key fails). Only the sorts failed: the pickle
  among the cases had one `__reduce__` in a list, which is the one shape
  that was right. What found the pickle's was listing where C code keeps
  values outside the heap and the stack (a vector, a map by address, the
  return slot) and reading what runs between a store there and its use.

### Tests

* `tests/722_gc_stack_roots.py`: the shapes above, each caller made anew
  with `exec` for its callee and called eight times (compiled code does not
  lend its windows, and a call site lends once it has settled on its
  callee). Run as it is, then in a child under `EVACUATE=all VERIFY=1
  STACK=poison`, then with `STRESS=1` on top. As it is it crashes 1c7fd59
  (the `smaller` case).
* `tests/723_gc_callbacks.py`: as above, and the pickles: instances whose
  fields have `__reduce__`, a `__reduce__` whose arguments have one, the
  same string in three places with such values between them (one string
  again when loaded), a dict that a `__reduce__` adds to (the error), a
  list emptied after it was written and a value taken out of its dict while
  it is being written (written as they were), strings that only a
  `__reduce__`'s tuple referred to (not taken for the next ones). The child
  runs under `STRESS=1 EVACUATE=all VERIFY=1 STACK=poison`. As it is it
  crashes 1c7fd59 (the short sorts; with the sort fixed, the pickles fail).

Mutants, each built with the JIT and without and run against the two
tests. Caught: the clearing removed; only the top frame's limit taken; one
slot short at the bottom; a frame's limit from its locals instead of its
registers, or from its window instead of its registers (the poison mode
names the slot); no limit for module, class-body and exec frames; the
buffer's cells not traced (the list's length left at 0), not set (on the
stack, in the list), not covered by the stack pointer; a merge that
takes the second run's item when the two are equal; the last run of an odd
length merged one item short; in the dump, the tuple read from the return
slot, no list of memoized objects, a list without those memoized before
the first `__reduce__`, or without those after it, the fields above the
stack pointer, a dict's pair written from the entries, its size not
checked, or checked against a count of `__reduce__` that never moves.
Surviving: the second list not marked as rescanned (nothing young can enter
a list while it is being sorted, so a minor collection has nothing to miss
there; kept, as the first list has it), the
stack cells for no length, or for every length (the two buffers are each
enough for any list: the choice is speed).

### Found, not changed

* `5 + d`, `5 * d`, `-3 + d` in a function, with `d` an instance of a class
  that defines both `__add__` and `__radd__` (or `__mul__` and `__rmul__`):
  `__add__(5)` is called, not `__radd__(5)`. An int that fits a byte on the
  left is lowered to the immediate form (`ADD_I8 d, 5`), which no longer
  knows the order. With only the reflected method the result is right (the
  fallback finds it); subtraction, bit operations, floats and larger ints
  are right. Since 0.7.1 at least.
* CPython parity, met while writing the callback cases: `__index__` is only
  honoured by `range()` (not by subscripts, `[1] * d`, `bytes(d)`,
  `hex(d)`); `int(d)` and `'%d' % d` do not call `__int__`/`__index__`;
  there is no `dict.fromkeys`; an object with `__getitem__` and no
  `__iter__` is not iterable (nor `in`); `ZeroDivisionError`'s message for
  `//` is 3.11's.
* `sorted(objects, key=lambda p: p.v)` of 200 000: 254 ms with the JIT,
  202 without (before and after this section).
* `pickle.dumps()` of data nested some 60 000 deep (dicts; 200 000 for
  lists and tuples) overflows the native stack: a crash where CPython's
  raises `RecursionError` (before and after; `json` has a depth limit).
* The call cache for a C function bound with a plain signature
  (`REG_CALL_CACHE_DECL_CFUNC_SIMPLE`) lends its window as well and has no
  frame of its own; no binding in the tree has such a signature, so no test
  reaches it (the top frame's limit covers it).

## A profile of one kind of call; no code compiled again from another kind's call; the codes a function was left with (2026-12-31)

What the section below left "found, not changed". Two of its five points
were not there, and a third was a hundred times what it said. Looking at the
first one showed a cliff larger than all of them together: a function with
two loops called with two kinds of lists ends in the interpreter, the second
codes of the two sections below notwithstanding. And the chain that
validated those two sections never looked at what its runs under GC stress
returned (at the end).

### Two that were not there

* "An INT_BOUND that takes an int for one not below zero": there is none.
  `ranges_bound_invariants` places an int's bound on both sides only (the
  form from zero is the range's); `loop_bound_failures.py` has had negative
  factors under the bound from the start. What is true is what the comment
  there says: an int's bound that fails drops the code's int bounds.
* "A branch on a comparison and a unary minus leave as before": neither
  leaves. Nothing having run them, they are compiled for whatever comes (the
  types are told apart in line), not taken for ints as arithmetic is: 34
  exits to the interpreter in 3000 calls of floats, the tail's arithmetic
  among them. A case pins it.

### A function with two loops, called with two kinds: a cliff

```python
def two(xs, ys):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    t = s
    for y in ys:
        t += y * 2
    return t + xs[1]
```

ns a call from a compiled loop: a call with lists of ints and one with lists
of floats in turn, then ints alone, then floats alone. (One kind alone from
the start: 32 and 31 ns with 8 items, 110 and 144 with 100.)

| in turn / ints / floats | 4ba36ba | 9a6c313 | 3582009 | now |
|---|---|---|---|---|
| 8 items, in turn from the first call | 227 / 177 / 200 | 172 / 189 / 143 | 170 / 193 / 142 | 50 / 32 / 32 |
| 8 items, after 2000 turns of ints | 228 / 180 / 201 | 198 / 190 / 143 | 180 / 194 / 156 | 50 / 33 / 31 |
| 100 items, from the first call | 452 / 142 / 774 | 456 / 125 / 774 | 483 / 125 / 829 | 147 / 111 / 145 |
| 100 items, after ints | 867 / 742 / 760 | 863 / 118 / 829 | 848 / 118 / 828 | 149 / 110 / 143 |

(0.7.1: 229 / 184 / 201 with 8 items, 1725 / 1682 / 1465 with 100: there the
first change of kind cost the loop its code for good. Since 9a6c313 a
function may have a code for each kind, and this one was left with none.)

A code is compiled again when a loop of it gets hot and the bytecode has
been quickened since ("a later loop it did not know"). It takes the profile
for what its sites see, and the frame at hand for what its loops step and
its subscripts index. The second loop got hot in a call of floats, which the
interpreter was running because the code was for ints: the code came out
with a list of floats under a loop that adds ints, for neither kind, in the
place of the one that ran ints. Its entries left for both, the second code
was made from what the interpreter then put down for both, came out as
useless as the first, and the function's entries were given up.

No code is compiled again from a call that is not of its kind:

* `frame_other_kind`: the types of the frame's arguments are not the ones
  the function's profile is of (`RegCode::jit_profile_kind`, below).
* `retype_loop` (the function's only code, a loop's request): the code
  stays, and a second one is wanted, as when its entries leave.
  `retype_refresh` (the younger of two codes): not compiled again for a loop
  of a call of the other kind.
* `reprofile_code` (compiled again with what its helpers saw, at an entry):
  no hints from a frame of another kind, when that frame is a call that
  begins, or one the code left at its start, or the one whose entries asked
  for a second code (`RegCode::jit_profile_skip`).
* What the code that is replaced had taken its lists for is kept where
  neither the profile nor a frame says (`TinyJitCode::site_storage`,
  `storage_kept`: a loop the profile never saw had its list from the frame
  the first compilation ran on), and so is the arithmetic it took for ints
  and nothing has put down since (`tinyjit_prior_kinds`): the bytecode may
  say floats there by now, quickened by the other kind's calls, and a helper
  call was all the code got for being compiled again.
* `profile_expects_int`: a site the profiled calls brought nothing but ints
  to is an int site whatever the bytecode was quickened for since (the
  calls of the other kind run the same bytecode).
* A helper step of a subscript puts the list's storage down next to the
  types, as the interpreter's own does (`helper_step_counted`): a code
  compiled from that profile without a frame took the list for a boxed one.
* `TinyJitCode::made_kind`: the kind of call the profile was of that a code
  was made from. A code is not compiled again from its helpers' profile
  when the profile is another kind's by now (a second code was asked for
  and did not come).

### A profile of one kind of call

The first point: a function called by the interpreter with ints and with
floats in turn, its loops under ten trips. The loop is hot in the second
call, and the profile is of both. It was worse than the note said: with
eight items the function ended in the interpreter for good.

ns a call, `s = xs[0] - xs[0]`, the loop, `return s`; a call of each kind in
turn made by the module's own loop, from the first call ("after ints": 300
calls of ints first):

| items | 4ba36ba | 9a6c313 | 3582009 | now |
|---|---|---|---|---|
| 4 | 47.8 | 48.2 | 50.1 | 47.9 |
| 8 | 101.6 | 101.2 | 111.0 | 50.1 |
| 8, after ints | 55.1 | 55.6 | 48.6 | 49.1 |
| 9 | 108.0 | 108.2 | 114.1 | 50.2 |
| 9, after ints | 56.5 | 56.7 | 73.0 | 49.7 |
| 12 | 62.1 | 135.4 | 50.1 | 51.0 |
| 100 | 224.6 | 213.9 | 93.3 | 94.3 |
| 100, after ints | 224.5 | 211.8 | 92.8 | 92.0 |

A profile is of calls of one kind: the first that comes. The kind is the
types of the arguments (`RegJit__args_kind`, the number second codes have
had since 9a6c313: a list by its storage, a tuple by its first item), and
the interpreter's bridge looks at every call of a function that is profiled
(`RegJit__profiled_entry`, called by the interpreter's entry where
`RegProfile__function_entry` was; ten calls of a function at most, and the
calls while it is profiled again):

* A call of another kind is not put down: its frame is
  `RegCode::jit_profile_skip`, which the profile's records look at
  (`regprofile.c`, `get_site`). Its loops do not ask for the code either;
  one that asks twice (ten trips later: a long loop) has the call profiled
  after all, as it always was.
* When only others come, three in a row, the profile begins again with
  theirs (`REG_PROFILE_OTHERS`; the counts that make things hot stay).
  Twice (`REG_PROFILE_SWITCHES`); after that the function is one called
  with anything, and its profile is of whatever comes, as before.
* While a function is profiled again for a second code the kind is that of
  the call that began it, and stays (`jit_profile_fixed`). A call of
  another kind that begins in the interpreter is the first code's: the
  backend lets it in (`native_profiled_call`, what `call_while_profiled`
  does for the calls machine code makes).
* A frame native code left for the interpreter while the function is
  profiled (an inlined callee's, a direct call's, a frameless one's) is of
  the profile's kind or is not, by its arguments (`RegJit__resumed`,
  through `tinyjit_resume_frame`). Those never passed the interpreter's
  entry: the caller's copy in line of a function, compiled for ints, left
  every call of floats to the interpreter in the middle of the callee, and
  every call of ints too while the callee was profiled again.
* The profile of the activation a second code was made in went on until
  the function had counted ten more calls, each run by the interpreter and
  put down. It ends at the function's next call.

### An entry where the two kinds part

With one kind to a profile the second code no longer has, by accident, a
helper call at the instruction the first one leaves at (both kinds had been
seen there), and with it the entry that let it take a call over after an
effect (`LOG.append(1); s = xs[0] * 2`: 72 ns a call in turn became 80). It
has that entry on purpose now. `TinyJitTypes::part_pc` is where the call a
retype began with left the first code; the code compiled from then on has
an entry there (`native_entry_points`), when the place is outside every
loop and an instruction types make a code leave at (arithmetic, a
subscript; not a call). A block begins where no temporary is alive
(`temp_read_later` stops at one): at the place itself, or up to eight loads
before it, which the code entered there runs again (`range_replays`: what
`prefix_replays` checks, from any place). `direct_rescue` enters it.

ns a call in turn, the append first: 8 items 61.3 on 3582009 and 55.0 now;
60 items 76.6 and 78.3; 100 items 91.9 and 95.3. The two larger ones are a
little slower than the accident was: the first code stays the one in use,
and every call of floats is taken over at the entry, two loads run again;
before, the code in use changed every 16 calls and half the calls of each
kind found it theirs. (The first code has no such entry: it was made before
anyone knew of two kinds. Compiled again with one when the second is asked
for, each could take the other's calls over: not done.)

### The first code's helpers, and the loops it never ran

The second point. A code asked for by its first hot loop calls helpers at
the subscripts after the loop; their profile compiles it again after 1024
steps, unless a second code froze it first, when it kept them for good.
`retype_start`: when the code has helper steps nothing was compiled from,
their profile would type something (`typed_site_count`) and no callee is
expanded in it (each would be expanded again from what its own profile is of
by now), the code is compiled again first (`helpers_first`), and the retype
begins at the next call the code leaves. `s + xs[1] * xs[2]` after the loop,
three calls of ints before floats come, ints: 41.9 ns a call on 3582009 (56
on 4ba36ba), 27.0 now, as when the code had had 3000 calls first (27.2).

And what no helper profiles: a loop no call had reached when the second code
froze the first (`for j in range(n)` with n zero so far). A frozen code is
not compiled again, its profile is gone, and the interpreter ran that loop
for good in every call of the kind. `retype_older`: a loop of the kind the
older code is for (`TinyJitTypes::older_args`), which that code has no entry
at, or whose entry both codes have had their fill of: the older code goes,
and the function waits for a call its other code leaves, to be profiled for
that kind again (as often as a function may be: `TINYJIT_RETYPES`). The
code made then knows the loop. `two(xs, ys, n)`, sixty calls with n zero,
floats, then ints with the loop; ns a call, ints / floats / ints: 8 items
154 / 51 / 154 on 3582009, 54 / 51 / 51 now; 40 items 411 / 89 / 423 and
108 / 83 / 79 (the first of the three has the change in it).

### A recursion called with ints and with floats

The fifth point, and it was a hundred times what the note said: 121426
exits to the interpreter in the first run of ints after floats, 11 ms where
7.4 were due (the note had the numbers of a run of six short calls). The
compilation of the second code asks for the fast bodies of the callees it
does not inline, the function itself among them, and the function's code in
use was still the first one: it got a body made from the floats' profile,
which took ints through its comparison and its subtractions and left at the
sum of every activation. `retype_finish`: no body for the first code out of
that compilation. And a call the code in use leaves at its first
instruction, having done nothing, makes the other one the code in use at
once (`entry_done_slow`), not when the call returns: what the call calls
from machine code is most likely its own kind.
fibc(27) after fibc(20.0): 11.5 ms to 7.8 (7.7 when no floats came before); 35
exits. `tests/jit/second_code_types.py`'s two recursions: 266 exits to 35,
and 1766 entries to 776 (as with TINYPY_JIT_NOFAST).

### Measured

The suite against 3582009 (9 alternating runs), the 66 rows the two have in
common and that are not about this: geometric mean 1.0013; with call_types
(34.0 ms to 31.6) 1.0001. The rows over 1% (recursive 7.0%, try_raise_all_plain
6.3, function_0 4.0, try_raise_all 2.7, gen_light_plain 2.4, ldtk_json 2.3,
string_build 1.6, fib 1.2; merkletrees 2.1) read one by one, instructions
retired and time alone: recursive 22.75 and 22.85 M, 3.06 and 3.09 ms;
try_raise_all_plain 33.43 and 33.50, 3.70 and 3.71; function_0 102.98 and
103.01, 5.73 and 6.00; try_raise_all 3365.8 and 3366.4, 153.9 and 156.2;
gen_light_plain 157.74 and 157.73; ldtk_json 657.6 and 651.8; string_build
190.05 and 190.64; fib 21.33 and 21.42; merkletrees 8816 and 8759, 407.8 and
407.3 ms. The same instructions, but for what every program pays now: the
interpreter's entry calls the bridge for each call of a function that is
profiled (ten a function) where it called `RegProfile__function_entry`,
some 90000 instructions in a program of 22 M (0.3% to 0.4% in sum, fib,
recursive; an empty program 20.99 and 21.01 M). function_0 and try_raise_all
move in time with their instructions level (the interpreter's layout: they
are the rows that did so in the sections below too). string_search 966.45 and
968.23 M, inline_builtins 508.55 and 509.34: a helper step's test is one
branch more (the storage it puts down for a subscript is in a function of
its own, and only until the code is compiled again).
nbody 28.8 and 28.9 ms, spectral-norm 38.9 and 38.8, primes 208.2 and 210.0
(4059.4 and 4059.9 M), binarytrees 26.5 and 26.5, the sieve 38.7 and 38.2.

Slower than on 3582009, and left so: the calls in turn after an effect at 60
and 100 items (above), and the `__getitem__` of the next section's list at
12 items (109 to 118 ns; at 100 items 320 to 159).

The binary without the JIT has the new fields of `RegCode` and the entry's
call (compiled out) and is not the same file.

### Tests, and the chain that validated the two sections below

`tests/jit/second_code_types.py`: 50 programs (36). The fourteen new ones:
in turn from the start with a short loop (through a site of several
callees, and from the module's own loop, eight and nine items), two loops
in turn (from the start, after a while, a hundred items), the subscripts
after the first hot loop, a later loop of the first kind, a callee in line
in a caller compiled again, a branch and a unary minus after the last loop,
three kinds from the start, one call of a kind and then the other for good,
a long loop in a call of another kind, a recursion of two kinds from the
start. Eleven of them fail on 3582009. The runner adds up the helper calls
the statistics list (`helper_calls`). Two bounds are tighter ("a recursion,
a kind for a while", 500 exits to 120; "a recursion with a list", 2500
entries to 1100, and 120 exits).

Two things in the runner are other than they were, and neither is a bound:

* Under TINYPY_JIT_FUEL it required no second code at all (no entry is ever
  given up there). One is asked for now by a loop that gets hot in a call of
  another kind, fuel or not: it requires no more than the case has.
* Under TINYPY_GC_STRESS it looks at the values only (a probe tells such a
  run, as for fuel: objects made in a compiled loop). The file has been
  failing under GC stress since 9a6c313: a collection that is due makes
  native code leave where it allocates, and no count of exits holds. Its
  values were right (all of them, on 3582009 and now).

That went unseen because the chain's line was
`timeout ... $b $t; echo "... $(basename ...) rc=$?"`, and `$?` there is the
command substitution's: always 0. The "GC stress on eleven tests" of the two
sections below reported nothing. The line is fixed; the other ten tests do
pass under GC stress, debug and switch, on this source.

`benchmarks/call_kinds.py` (new: the shapes above): 107.0 ms on 4ba36ba, 95.9
on 9a6c313, 95.6 on 3582009, 31.1 now (CPython 177); two entries given up,
none now; 433000 exits to the interpreter, 160. `benchmarks/call_types.py`:
33.4 ms to 31.1.

Writing the cases found three regressions of this round before it was one.
The mark of a call a code left at its start is a frame's address, and in a
recursion an old one is some other call's frame: the code compiled again
"from another kind's frame" was compiled without one, took its list for a
boxed one, and was no code for its own kind (the mark is asked together with
the arguments now). The kind the older code is for was taken from the
profile, which after a second code that did not come is another kind's: the
code for ints was thrown away for strings. And the first code compiled
again before a retype had its callee in line as the callee's profile was by
then.

Validation, on the final source: release, release without the JIT, debug,
debug without the JIT, switch dispatch with asserts (all built with Clank);
the test suite on the five; the MIR verifier on tests/jit; TINYPY_JIT_FUEL 1,
3 and 5; NOFUSE, NOFAST, FAST_STRESS, FAST_LEAVE; GC stress with
verification and full evacuation on eleven tests, debug and switch, their
exit status looked at this time (none of the collector's own tests, which
are no part of this); the bound and type tests under six fuels; 422
sequences of types and 712 programs of the second fuzz, which now also has
the module's own loop making the calls and two more shapes (release, switch,
debug, fuel, the fast-body knobs, NOFAST, GC stress), against CPython; the
shape tools; the C runners; every benchmark, with the entries given up it
has (string_index's two, try_raise_all's).

Mutants (the source changed in one place, built whole, a test has to fail):
36 for this round, of which 25 fail a test. The eleven that pass:

* The first kind's calls that begin in the interpreter are not let into
  the first code while the function is profiled again (two mutants, the
  bridge's call and the backend's answer): the interpreter runs them, not
  put down, for the few calls a retype lasts.
* The profile of the activation the second code was made in ends ten calls
  later, as it did.
* The mark of a call a code left at its start is never set; or the frame
  whose entries asked for the second code is not marked: each alone changes
  nothing (either mark keeps that frame out of the hints), the two together
  fail "two loops of a hundred". Likewise the code with a callee in line
  compiled again before a retype, next to that second mark: the two
  together fail the case of that name.
* The mark asked without the arguments: an old mark only makes a
  compilation do without its frame, which is right since the storage a code
  took its lists for is kept.
* A code compiled again from a profile of another kind than its own; the
  younger code compiled again for a loop of the other kind; the retype for
  the older code's kind not armed when that code goes (it comes 32 calls
  later); a callee with two codes expanded in a caller with one (time
  only): no case tells (below).

Of the round before, the 27 whose place in the source is as it was: the five
that passed then pass now, and two more. A call from machine code with the
other kind of arguments is never run in the old code while the function is
profiled again (`call_while_profiled`): such a call now begins in the
interpreter, where the bridge sees its kind and has the old code run it. And
a code leaving after work at a site that had a profile counts for the tail:
the code is not compiled again from a profile of another kind than its own.

### Tried and dropped

* Waiting for a call of the code's own kind before compiling it again with
  its helpers' profile, sixteen entries at most: the entries of a long loop
  are its polls, sixteen of them were the whole run (750000 helper calls of
  a store), and after them the frame of the other kind was taken anyway.
* An entry in the second code at the very instruction the first one left
  at, whatever is alive there: the temporaries of a block are not stored
  at its end (`temp_read_later` stops at the next one), and the code
  entered there read one nobody had written (a crash in
  `tests/jit/fast_calls.py`). And one at a call: the call a loop's code is
  entered by, or a callee expanded for other arguments, does nothing when
  entered at the instruction itself.
* Clearing the profile whenever the kind of call changes: the calls of a
  recursion are of both kinds at once, and a function called with many
  kinds would have a profile of its last call.
* The mark of a call that is not the profile's kind looked at by the
  profile's records while the function is compiled too: the mark is an
  address, and a later call at the same address had its helpers' records
  dropped. And asked of every frame native code leaves, compiled or not:
  every call C makes of a function native code does not run comes that way
  (1% more instructions in inline_builtins).
* `RegProfile__function_entry` answering "profiled" for every call, so that
  the bridge saw them: `tests_c/profile_smoke.c` has its contract (true when
  hot). The interpreter's entry calls the bridge instead.
* Profiling the function again from the middle of the call whose loop the
  older code could not run: the code made there knows that loop and nothing
  of what a call does before it. The function waits for the next call.

### Found, not changed

* Instances that differ by the type of a field are one kind of call (the
  kind is the arguments' types, and a class's shapes do not multiply by
  what its fields hold): `Box(3)` and `Box(1.5)` through `__getitem__`
  (`self.n + i`), `Vec` through `__add__`. The method's second code is made
  from both and refused, its entry paused and tried again in turns. A call
  of each in turn costs 118 ns where one kind costs 67 (12 items; 109 on
  3582009, 138 on 4ba36ba), and 195 where 79 (`__add__`; 216, 179).
* The first code has no entry where the two kinds part: after an effect
  only its own calls that leave can go on in the other code, not the other
  way round (above).
* A callee expanded in a caller is expanded from the callee's profile as it
  is at that moment, whatever the caller's site brings: a caller compiled
  again later may get the other kind's copy. Kept away from the two places
  that showed it (a callee with two codes in a caller with one; the first
  code compiled again before a retype), not solved.
* A function's hotness counts the calls the first code runs while the
  function is profiled again: with one call in twenty of the new kind the
  second code is asked for after ten calls, from a profile of one.
* The inliner's subscript of a list is for boxed lists only: a function
  that indexes a list of ints is never expanded in its caller.
* `tests/jit/second_code_types.py` has no case a statistic could tell for:
  the first kind's calls let into the first code while the function is
  profiled again when they begin in the interpreter; the end of the grown
  profile at the next call; the younger code not compiled again for a loop
  of the other kind; a code not compiled again from another kind's profile;
  a callee with two codes not expanded (time only: 94 ns and 99).

## Calls from machine code between a function's two codes; what a code had not seen when it was compiled; a write lost before a construction (2026-12-31)

The regression the section below reported and the limits it left "found, not
changed", and a wrong result met on the way, which 0.8.0 has.

### A write lost before a construction: wrong values (0.8.0)

```python
class Vec:
    def __init__(self, v):
        self.v = v
        self.adds = 0
    def __add__(self, other):
        self.adds += 1
        return Vec(self.v + other.v)

a = Vec(3)                      # w = a + a, 2000 times, from a compiled loop
a.adds                          # 125; CPython: 2000
```

A fast body (a function's code without a frame, for calls from machine code)
keeps its heap writes pending until it returns, each value where the body
computed it: a scratch register as likely as not. A construction in line
(26321cd) puts the body's registers in their slots first, because it uses the
scratch registers itself, and the allocator it calls when the block it takes
objects from is used up (once every 505 objects of this size) keeps none of
them. The pending writes were not among what it put away: the write that
came after the construction wrote what was left in the register. `adds` was
0 again every 505 calls; with two writes pending the second one's register
is one the construction always uses, and that field was wrong throughout.
The same for a field the body remembers as a number (read or written before
the construction, read again after it).

`inline_fast_construct`: the pending writes happen before the construction,
as before a call (`inline_begin_effects`: from there the body does not
decline, its checks resume the interpreter), and the fields remembered as
raw numbers are forgotten (read again). `tests/jit/fast_body_pending_writes.py`:
nine shapes, CPython's values; four of its numbers are wrong on 0.8.0 and on
9a6c313. Found by the fuzz below (a class whose `__add__` counts its calls).

### The regression: a recursion called through C

`fibc(n, acc)` with a list among its arguments has a plan for the scalar
tier (calls of ints only), which declines every call; a function with a
plan had no direct entry, so that the plan got its calls, and every call of
this one's own recursion went through C: 30 ns, more than the interpreter's
27. The section below made that visible (the function keeps its codes now).

`scalar_call`: a plan that declines 8 calls in a row is not what the
function is called for; the function gets the direct entry the plan kept
from it (`TinyJitCode::scalar_direct_entry`), and the plan still has the
calls that come from C. On the way: a subscript in a code compiled on a
function request (no frame to look at) took its list for a boxed one; it
takes the storage from the profile now (`profile_list_storage`: the
interpreter's LOAD_SUBSCR records the list's storage; a store, from a read
of the same container). fibc(27): 18.7 ms to 7.8; with floats and back, the
ints 17.4 ms on 4ba36ba and 21.4 on 9a6c313, 7.7 now, the floats 0.59 ms to
0.28.

### A call of each kind in turn, from machine code

Machine code calls the code in use, whatever the call brings. With calls of
a list of ints and of a list of floats in turn, every other call found the
wrong code, went on in the interpreter up to its first loop, and came back
in there through the other code, which became the one in use: wrong for the
next call. (And where the loop was short, no second code at all: its ten
trips were of both kinds.)

* `direct_rescue` (in `tinyjit_direct_finish`): when the code in use leaves
  a direct call without a trip of a loop, the function's other code runs the
  call at once, on the same frame: from where the first left, if it has an
  entry there, or from the start, if what the first did a second run does
  again (`prefix_replays`: the instructions before that place are a straight
  line of loads of constants, globals and items of a list, a tuple or a str
  that is in the frame now, none into an argument's register, and no helper
  was called; no arithmetic, since a region runs an operator method in
  line). The code in use stays the one it was. After 16 calls rescued the
  other one is in use (the calls have changed for good, or the two take
  turns at being the one rescued); when its own calls that leave cannot be
  rescued, the change is undone and the next one takes twice as many.
* The profile for a second code is of the calls that bring what the one it
  began with brought (`call_while_profiled`): a call from machine code with
  other arguments runs in the code there is, 64 times at most, instead of
  putting its types next to the others' at every site.
* That first call runs again from its start in the interpreter, when it may
  (`replay_pc`, the same condition): a profile that began where the first
  code left knew nothing of the instructions before, and the second code
  called helpers there, which then had it compiled again from whatever kind
  of call was at hand.
* For that last reason, the younger of two codes waits for a call of its own
  kind before it is compiled again with its helpers' profile
  (`TinyJitTypes::made_args`, 16 calls at most).
* A direct call that leaves before doing anything, where no rescue is
  possible (an effect before the instruction it leaves at): the function's
  calls come through C until 16 in a row ran in the same code (`direct_left`,
  `direct_again`), where each is given to its code by its arguments. Helper
  calls on the way to an arithmetic operation, a comparison or a call the
  code leaves at are no work, there and for an entry from C.
* The types of the arguments tell a list of ints from a list of floats now
  (`frame_types`: the storage; a tuple by its first item).

ns a call, `s = xs[0] - xs[0]`, the loop, `return s`; a call with ints and
one with floats in turn, from a compiled loop (after a phase of ints only):

| | 4ba36ba | 9a6c313 | now |
|---|---|---|---|
| 8 items | 49.5 | 49.9 | 43.8 |
| 100 items | 215 | 371 | 89.9 |
| 8 items, `log.append(1)` first | 64.0 | 62.5 | 61.3 |
| 100 items, `log.append(1)` first | 231 | 375 | 99.8 |

(The second column is a regression of the section below that it did not
measure: with two codes, each call of the wrong kind cost two entries.)
The phases of one kind are as they were (27 ns, 65 ns; 40 and 80 with the
append).

### A function without loops that only machine code calls

Nobody counted the direct calls that left it: no second code, ever. A direct
call that leaves before doing anything takes the function's entries away
(above), its calls come through C, where they count, and the second code is
made as for any function. `step(acc, x)` called 3000 times with a float
after ints: 12000 exits to the interpreter, 262 now.

### What a code had not seen when it was compiled

```python
def total(xs, k):
    s = xs[0] - xs[0]
    for x in xs:
        s += x
    t = s * k + k          # floats: every call left here, for good (0.7.1 too)
    return t - s * 2
```

A function compiled at its first hot loop, in its first call, knows nothing
of what comes after the loop; neither does a second code, made at the first
hot loop of the call it is profiled from. Arithmetic nothing has run is
taken for ints. With floats, every call left at the first such instruction,
the interpreter ran the rest, and nothing asked for the code again (the
interpreter does not profile a compiled function).

`tail_left`: a code that did work and then left at an arithmetic site that
had no profile when it was compiled (`TinyJitCode::site_kind`, a byte a pc)
puts down the operands' types as the instruction's helper would; when the
site would be compiled otherwise now, 16 such leaves have the code compiled
again (three times a function at most). In that compilation the arithmetic
after the site that still has no profile and no quickened form calls its
helper (`tinyjit_tail_from`), whose profile then types it: taken for ints
again, each would be the next place to leave at for good. Only sites unseen
at compile time: a site that had a profile and leaves is other types coming,
which is a second code's business (the first version of this fired after an
`append` before the typed instruction, and made helper calls of a loop).

Exits to the interpreter in 3300 calls of 100 items with floats: 3300 to
17 (after a phase of ints, 559 to 59). In time some 7 ns of 92 a call (the
interpreter ran five instructions); a longer tail, more.

### A range bounded from zero that is entered from below it

A RANGE_BOUND that takes the values for none below zero (the iterator seen
at compile time counted up from zero or above) and fails used to cost the
code all its range bounds. It asks for the bound on both sides first
(`TINYJIT_SMALL_NONNEG`, `JitRegion::range_nonneg_off`); the checks of that
bound that fail for values too large whatever their sign go through a stub
of their own that asks for none, as before (one recompilation, not two).
`for x in range(a, n): s ^= x * k + (x >> 1)`, from -50 after from 0: 0.66
ns a trip to 0.40 (0.36 from zero before; 0.7.1 gave the loop up: 11.6).

### bytes and bytearray repetition

`bytes * int`, `int * bytes`, `bytearray * int`, `int * bytearray` and
`bytearray *= int` (in place), as CPython; a bool counts as 0 or 1, for str,
list and tuple too. `tests/462_bytes_repeat.py`.

### Measured

The suite against 9a6c313 (9 alternating runs): geometric mean of the 66
rows 1.0005. The rows over 1% (sum 5.9%, ldtk_json 3.3, descriptors 2.8, fib
2.4, gen_light_plain 2.1, function_0, loop_0, try_raise_all, gc_live_heap,
loop_1 between 1.1 and 1.5) read one by one: the same instructions retired
(sum 22.83 and 22.82 M, descriptors 103.10 and 103.12, fib 21.31 and 21.25,
gen_light_plain 157.64 and 157.66, function_0 102.93 and 103.01, loop_0
102.13 and 102.16, loop_1 112.25 and 112.24, gc_live_heap 1408.9 and 1408.2,
try_raise_all 3360 and 3366; ldtk_json compiles nothing and moves between
649 and 654 M on both) and level in time when run alone (sum 2.70 and 2.68 to
2.74 ms; an empty program 2.51 on both). gen_hot_loop 19.66 and 19.62 ms.
nbody 28.0 and 28.1 ms, spectral-norm 37.6 and 37.7, merkletrees 398.2 and
395.6, primes 206.5 and 204.8, binarytrees 25.7 and 25.8. The phases of the
section below (ints, floats, ints again, 4 to 2000 items, one loop and two)
and loop_types (20.6 ms) are as they were. primes' `step1` is no longer among
the entries given up (a function's entry that leaves at the header of a loop
its own entry there runs is given up quietly, and no second code asked for).

Calls neither code is for, from machine code (five kinds in turn, 200000
calls of 40 trips): 2130 M instructions to 2153 (a call that leaves is
offered to the other code's entry, which is paused); 0.40 s on both.

The binary without the JIT is not the same file this time (the repetition of
bytes); the interpreter's only change is in the handler that profiles a
subscript. `native_enter_at`'s frame in the debug build: 816 bytes, as it was.

### Tests

`tests/jit/second_code_types.py`: 36 programs (24), the new ones called from
machine code: a call of each kind in turn (loops of 60 items, of 8), eight
functions that do something before their first typed instruction (a list
append, a counter, a field write, a `__getitem__` and an `__add__` that
count their calls, an argument rebound, a list store, swapped arguments:
what the other code must not do twice), an effect before the typed
instruction, a function without loops, floats after the last loop (first
code, second code, through C, after two loops), a recursion with a list,
other types before the loop, and the inlined callee's case four times over
(what its second code is shows with time). Two bounds of the round before
are tighter (1400 and 1650 exits to the interpreter: 650 and 500; the second
keeps 1650 for a run that makes calls without a frame leave,
TINYPY_JIT_FAST_STRESS, which the runner now tells by a probe of its own)
and one is wider: "many kinds in turn", 215 entries to 275 (185 measured
then, 251 now: a direct call that leaves is tried in the other code 32 times
before both are known not to be for it; the count does not grow with the
calls, which is what the case is about). `tests/jit/fast_body_pending_writes.py`. One more case in
`tests/jit/loop_bound_failures.py`. `tests/462_bytes_repeat.py`.
`benchmarks/call_types.py` (new: the shapes above, each kind for a while and
a call of each in turn, 8 and 100 items): 49.5 ms on 4ba36ba, 52.4 on
9a6c313, 34.7 now; five entries given up, two, none; 230000 exits to the
interpreter, 334000, 1800.

A second fuzz (`fuzz2.py`, not in the tree): generated programs, a function
of sixteen shapes (effects before the typed instruction, typed work before,
in and after the loops, a recursion, stores) called from a compiled loop
with two to four kinds of arguments in phases, in turn and at random,
against CPython. It found the lost write in its first run.

Validation, on the final source: release, release without the JIT, debug,
debug without the JIT, switch dispatch with asserts (all built with Clank);
the test suite on the five; the MIR verifier on tests/jit; TINYPY_JIT_FUEL 1,
3 and 5; NOFUSE, NOFAST, FAST_STRESS, FAST_LEAVE; GC stress with
verification and full evacuation on eleven tests (debug and switch); the
bound and type tests under six fuels; the 422 sequences of types of the
round before and 580 programs of the new fuzz (release, switch, debug, fuel,
the fast-body knobs, NOFAST, GC stress) against CPython; the shape tools;
the C runners; every benchmark, with the entries given up it has
(string_index's two, try_raise_all's).

Mutants (the source changed in one place, built whole, a test has to fail):
32 for this round's changes, of which 25 fail a test. The seven that pass:

* A helper call before the place the code left no longer forbids running
  the other code from the start, or: the items loaded before it may be of
  any object. Each alone changes nothing, the other check refuses the same
  calls (a `__getitem__` of a class is a helper call, and its object no
  list); the two together run a `__getitem__` twice, and fail.
* Every call from machine code runs in the old code while the function is
  profiled again, also the ones the profile is for: they leave it at once
  and the interpreter profiles them from there, which comes to the same.
* An entry from the interpreter that left before doing any work counts for
  the tail: the interpreter stops trying such an entry long before 16.
* The younger code compiled again with its helpers' profile at whatever call
  comes: half the time that call is of its own kind.
* The bound from zero placed again after it failed, and the chain of bounds
  not closed: the code is compiled again where the bound failed, with the
  iterator that failed it at hand, which already says "not from zero".

The 41 of the round before, on this source: the nine that passed then pass
now, and one more: the code that went on where the one in use left is no
longer made the one in use (the arguments' types do that at the next call
from C, and the count of rescued calls for machine code's). The one that
rejected no second code for inlining fewer callees passed until the case
above ran four times over.

### Tried and dropped

* Loops of a function that is profiled again asking for their code after
  three trips instead of ten, so that the profile was of one call: the
  instructions before the loop had been seen once, the second code called
  helpers for them, and was compiled again from both kinds.
* A function with two codes called through C whenever a direct call left it
  (no rescue): 64 ns a call for the two kinds in turn at 8 items, 49 before.
* Any leave without a trip of a loop counted as no work: narrowed to the
  instructions types make a code leave at (arithmetic, comparisons, calls).
* Trying a paused entry from a direct call (as an entry from C does): with
  calls neither code is for, one in three was tried, 8% more instructions
  than leaving at once. A direct call tries only an entry that is open, and
  when the function's start is paused its entries for machine code come
  back.
* Putting off the compile request a recursion makes inside the call it is
  profiled from: nothing changes with or without it since subscripts take
  their storage from the profile.
* Running the other code from the start after arithmetic too: a region runs
  an operator method of a class in line, with its writes.

### Found, not changed

* A function called from the interpreter with a call of each kind in turn
  and loops of fewer than ten trips still gets both kinds in one profile
  (the calls that are kept out of the profile are machine code's).
* A first code compiled with helper calls (a subscript nothing had run) and
  frozen by a second code before their profile compiled it again keeps
  them: some 20 ns a call.
* An INT_BOUND that takes an int for one not below zero and fails drops the
  code's int bounds, as the range's did.
* `tail_left` knows arithmetic and comparisons; a branch on a comparison
  (`if s > k` after the loop, fused) and a unary minus leave as before.
* A recursion called with ints and with floats (fibc above): the calls
  without a frame resume in the interpreter some thousand times in a run of
  six calls, and the run enters native code 1766 times where it takes 774
  with TINYPY_JIT_NOFAST.

## A second code for other types; an int at a float site stays an int; an empty range passes its index check (2026-12-31)

The two things the section below left "found, not changed", and two more
met on the way: a wrong result, which 0.7.1 has as well, and a cliff of
functions with two loops.

### A float site that gets ints: a wrong result (0.7.1 too)

```python
def two_loops(xs, ys):
    s = 0
    for x in xs:
        s += x
    t = 0
    for y in ys:
        t += y
    return s + t

two_loops([1, 2, 3, 4, 5], [0.5, 1.5, 2.5, 3.5, 4.5])   # twice
two_loops(list(range(40)), list(range(40)))              # 1560.0; CPython: 1560
```

The second loop's `t += y` is a float site (the profile saw floats); the
function is compiled on the request of the first loop while a list of ints
is iterated, and the region took the storage of the second list from the
same register: a list of ints. An item loaded for a float site was loaded "as
a float, or an int the float operation converts": converted at the load, and
the loop variable marked as a float. The site's other operand is guarded as
the float the profile has, so with `t = 0` the guard leaves at the first
trip, and the exit writes the registers back: `y`, a float. The interpreter
goes on from there with `0 + 1.0`. The same with a tuple (the boxed form of
the load converted an int too).

What a region holds for a register is the program's value at every exit, so
a load may not make a float of an int:

* `item_use_type`: an int out of a list of ints is loaded as an int, whatever
  its consumer wants; a float operation converts it itself (`region_float`,
  the F64 view of an int the region holds), and the register stays an int.
* The loads themselves no longer convert (`emit_region_item_load`): a float
  asked of a list of ints, or of a boxed item that is an int, leaves like any
  other type that is not there.
* `region_floats_sound`, when a region's phis have their operands: a float
  operation built at a float site (not a true division, not an identity
  test) must have one operand that is a float of the program, not the F64
  view of an int (`I64_TO_F64`, a guard or a load that expects an int,
  through phis). A site with none would give a float where Python gives an
  int; it is no float site in that region (`region_nofloat`), which is built
  again. Nothing in the tests gets that far now that the loads are honest; it
  is there for what a region knows of its registers and the profile does not.

`tests/jit/float_site_int_items.py` (lists, tuples, the item kept after the
exit, subscripts, dict values, zip pairs, a negation): its first two cases
fail on 0.7.1 and on 4ba36ba.

### What a type change cost

A function's code is compiled for the types its sites had seen. With other
types every entry left at a guard, and after 32 of them in a row the entry
was given up for good, the interpreter marking the loop so that no later code
of the function could enter it: 3 to 7 ns a trip for 0.4, whatever came
later, the first types included when the entry given up was the function's.

### Two codes

A function gets a second code for the types that came to stay, and keeps the
first (`TinyJitTypes`, what the two share; a function that never needed a
second code has none of it). Two at most: the interpreter runs a third kind.

**The profile.** A second code is as good as the profile it is compiled
from. Taken where the entry had its fill, in the middle of an activation,
that profile knows the loop that is running and nothing of what a call does
before it; the first version of this did that, and its second codes left at
their first instruction that depended on the type, every call. So:

* An entry of a loop that has left 32 times only says a second code is
  wanted (`retype_arm`). The function waits for a call its code leaves
  without a trip of a loop, a call of the new types by that code's own word,
  and that call is profiled from the place the two kinds part
  (`retype_call`; a call made by machine code too, `direct_left`). The entry
  goes on asking meanwhile, once every ten trips; after some two thousand
  trips of one activation with no such call (`TINYJIT_ARMED_ROUNDS`), the
  function is profiled from where it is. The function's own entry asks at
  once: it is a call.
* The profile is forgotten whole (`profile_forget`): the function as when it
  was new. A site that kept what it had seen would add the new types to the
  old ones, and a code compiled from both is a code for neither (tried: what
  the sites had seen given back to the ones nothing ran meanwhile; a loop
  that had seen a thousand floats and then ten ints was compiled for floats).
* The first loop of that activation that gets hot asks for the code
  (`retype_finish`), compiled on its frame like any loop request. The
  activation goes on being profiled until the function's next call begins
  (`TinyJitTypes::growing`), and each later loop of it that gets hot has the
  code compiled again with what it showed (`retype_grow`): a function with
  two loops gets both.
* The first code stays as it was (frozen: nothing compiles it again from a
  profile that is the other one's). Also before the second exists: a loop
  that gets hot while the function's calls and an entry of a loop have been
  leaving, the bytecode quickened otherwise, used to have the only code
  compiled again in its place, a code for neither kind (`retype_wanted`). A
  loop that leaves while the calls go on is one the code was compiled before
  it had seen, and is compiled again with what it shows, as ever.

**Which one runs.** `RegCode::jit_code` is the code in use, the one that did
work last; machine code calls it directly, as before (both codes keep their
direct entry and their fast body). Where it leaves without a trip of a loop
the other one is tried from there, in the same entry, and is the code in use
when it goes on (`entry_done_slow`). A call that comes with arguments of
types a code went on with is given to that code first (`version_ready`;
looked at only for 64 calls after one the code in use left). No
recompilation in any of this: a call of each kind in turn costs one entry
that leaves.

**A third kind, or types nothing is specialized for.** No generic compiled
code: measured, code where every operation is a helper call is 3 to 4 times
slower than the interpreter (a subscript 11.9 ns for 3.6, a float multiply
13.1 for 3.2), and it takes every type, the first code's included, which
would never run again. The entry is paused (`entry_pause`), tried again when
it comes with other types or after a growing number of occasions
(`probe_due`), and back when a code runs it again; the two codes are there
for their types meanwhile.

**Types were not why.** An entry that leaves at an instruction native code
does not run asks for nothing; a second code that comes out as the first one
is dropped and the function asks no more (`TinyJitCode::shape`); one that
never runs the entry it was made for, likewise.

**Stale codes** of a function with two are profiled again as for a second
code (`retype_stale`) instead of compiled in place from a profile that may be
the other one's.

`native_enter_at` is left as it was but for one call: what an entry of a
function with two codes has to tell goes through `entry_done`, a small
function that answers at once for the ones with nothing to tell. A test in
`native_enter_at` itself cost gen_hot_loop 5.6% of its cycles, with the same
machine code at the same address and the same instructions retired (not the
placement of code, heap, stack or data: found by taking the test out): the
shape of that function is what every loop of native code runs under.

### The storage of a list loop (a cliff of its own, in 0.7.1 too)

A region steps a list by its storage (compact ints, floats, bools, or
boxed), which it took from the iterator in the frame being compiled: right
for the loop that frame is running, a guess for any other (the same
temporary register holds another loop's iterator), nothing without that
frame. `for x in floats: ...` and then `for y in ints: ...` in one function
was compiled again when the second loop got hot, on a frame whose register
held the second list's iterator: the first loop, taken for one over ints,
never ran in native code again (3.5 ns a trip). The interpreter records the
storage while profiling (the FOR_LIST handler, `RegProfile__record_shape`;
no code without the JIT), and a region takes it from the frame only for the
loop the compile request came from (`region_loop_storage`,
`tinyjit_compile_header`), from the profile for the others.

### An empty range passes its index check

`for j in range(i + 2, n): xs[j]`: on the last outer trip the range is empty
and its first index is out. The cheap forms of ITEM_BOUNDS took that for a
failure and the loop was compiled again with a check on every trip. They
look at the count now, on the way out only: 0.51 to 0.39 ns a trip, no
recompilation.

### Seeing it

`TINYPY_JIT_STATS=1`: `type_versions=` (second codes kept), paused entries
among `disabled_entries`, with their line. `TINYPY_JIT_TRACE_ENTRIES=1` with
the trace: every entry of a function with two codes, what it did and where
it left.

### Measurements

arm64 (M-series), release, tail-call dispatch. ns a trip of the loop, in the
phase named (20000 trips, best of 3 processes):

| | 0.7.1 | 4ba36ba | now |
|---|---|---|---|
| `for j in range(n): s += xs[j]`, a list of ints (the first kind) | 0.55 | 0.40 | 0.40 |
| ...then a list of floats | 7.15 | 4.30 | 0.65 |
| ...then ints again | 0.55 | 0.40 | 0.40 |
| ...a tuple of ints instead of the floats | 6.35 | 3.45 | 0.55 |
| ...a tuple after both (a third kind) | 6.55 | 3.45 | 3.45 |
| ...and ints after the tuple | 0.50 | 0.40 | 0.40 |
| ...and floats after it | 7.15 | 4.25 | 0.65 |
| `for x in xs: s += x`, floats after ints | 5.50 | 2.90 | 0.65 |
| ...strings after ints (nothing is specialized for them) | 77.50 | 74.00 | 75.50 |
| ...ints after the strings | 0.40 | 0.45 | 0.40 |
| ...floats after those | 5.40 | 2.90 | 0.60 |
| `s = s + x * k`, a float k after an int k | 6.15 | 3.45 | 0.70 |
| a while loop, floats after ints | 7.40 | 4.55 | 0.70 |
| `s = s + p.v`, objects with a float field after an int one | 9.00 | 6.45 | 0.70 |
| `for row in rows: for x in row: s += x`, floats after ints | 0.65 | 3.45 | 0.65 |
| `s = add(s, b)` (add inlined), floats after ints | 23.75 | 20.60 | 0.65 |
| `out[i] = xs[i] * k`, floats after ints | 9.85 | 7.15 | 0.40 |
| `if x > lim: s += x` / `else: s -= 1`, floats after ints | 7.40 | 5.50 | 0.70 |
| two loops in a function, floats in one and ints in the other, from the start | 2.93 | 3.65 | 0.50 |
| two loops, ints after floats | 5.20 | 2.65 | 0.40 |

ns a call, the function called from a compiled loop (`s = xs[0] - xs[0]`,
then the loop; "two": two loops, the second with `x * 2`), phases ints /
floats / ints again:

| | 4ba36ba | now |
|---|---|---|
| one loop, 4 items | 25.3 / 54.5 / 25.3 | 25.5 / 24.9 / 25.4 |
| one loop, 16 items | 28.9 / 100.6 / 28.3 | 29.3 / 29.2 / 30.0 |
| one loop, 100 items | 64.3 / 376 / 62.7 | 63.7 / 84.7 / 62.5 |
| two loops, 8 items | 31.6 / 190 / 190 | 31.5 / 29.7 / 31.2 |
| two loops, 100 items | 120.9 / 780 / 118.9 | 122.1 / 157.7 / 120.7 |
| two loops, 2000 items | 1980 / 14418 / 1944 | 1946 / 2651 / 1922 |
| two loops, 100 items, floats from the start | 804 | 163 |

`benchmarks/loop_types.py` (new: five loop shapes over ints, floats, both in
turn, a tuple and back): 221 ms on 0.7.1, 141 on 4ba36ba, 20.5 now; 12
compilations for 7, 56.8 KB of machine code for 47.6, no entry given up for
5.

The suite (9 alternating runs): geometric mean of the 65 rows there were
0.9975; the rows over 1%: leaf_calls 1.74 to 1.80 ms, fib 3.06 to 3.14,
loop_1 5.65 to 5.77, gen_heavy, gen_light, gen_sum_plain (1.3 to 1.5%),
primes 1.0%. Read one by one with their instructions retired: leaf_calls
52.92 and 52.95 M, fib 21.27 and 21.31, loop_1 112.26 and 112.24, gen_heavy
292.78 and 292.84, gen_light 203.18 and 203.61, level in time when run
alone; primes 4041.8 and 4052.0 M (0.25%). nbody 28.1 and 28.0 ms,
spectral-norm 37.4 and 37.4, merkletrees 399.7 and 396.6. The binary without
the JIT is the same file, byte for byte.

One case is slower: a recursion that has no direct entry (below), called
with ints, then floats, then ints again: 17.4 ms to 21.6 for the ints (the
floats 0.63 to 0.48). Before, the floats cost the function its entry, and
from then on the interpreter ran it, which for this function is faster than
its machine code called through C (some 19 ms before any float, then and now); it
keeps its codes now, and an entry of a function with two costs some 3 ns more.

### Tests

`tests/jit/second_code_types.py`: 24 programs, each run for its values
(CPython's) and as a child for its statistics (second codes, entries given
up or paused, compilations, exits). `tests/jit/float_site_int_items.py`.
`benchmarks/loop_types.py`.

Mutants (the source changed in one place, built whole, the test has to
fail): 41, of which 32 fail it. The nine that pass:

* The item loads converting again (in the emitter, in the builder, in both)
  and the check of float sites off. The one reproduction there is of the
  wrong result is stopped three times over: by the loads, which is what
  fixed it, and since then by the second loop's storage coming from its
  profile, which no longer takes that list for one of ints. Nothing isolates
  one of the three.
* A loop that leaves while the function's calls go on asks for a second code
  as well (`retype_wanted` without its first line): the cases end in the same
  codes either way.
* Leaving at a paused entry after any loop brings it back (not only at its
  poll): the program that showed it, three loops of which one stayed in the
  interpreter, has the three in native code now.
* A code tried first for the arguments and not gone on with is tried first
  again; a code's failures are forgotten only by its own work; the second
  code's first entry is not judged; a frozen code whose bound failed is not
  dropped: each changes how many entries leave by a few, within what the
  cases allow.

Validation, on the final source: release, release without the JIT, debug,
debug without the JIT, switch dispatch with asserts (all built with Clank);
the test suite on the five; the MIR verifier on tests/jit; TINYPY_JIT_FUEL 1,
3 and 5; NOFUSE, NOFAST, FAST_STRESS, FAST_LEAVE; GC stress with
verification and full evacuation on nine JIT tests (debug and switch); the
bound and type tests under six fuels; 422 random sequences of types against
CPython over 14 loop shapes (release, switch, debug, fuel, fast-body knobs,
GC stress), which is what found the wrong result above (3 of 422 in the
round before the fix); the shape tools; the C runners; every benchmark, with
the entries given up they had (primes' `step1`, string_index's two,
try_raise_all's). `native_enter_at`'s frame in the debug build: 816 bytes,
as it was (tests/768_reversed_recursion.py nests 2500 of them).

A bug of this work's own, found by the debug build: `native_release` walked
the list of codes while releasing one, and releasing a code can free the
functions it inlined, which comes back for their codes; it starts from the
list's head each time.

### Tried and dropped

* A generic compiled code for the third kind (above).
* Functions with two codes called through C only (no direct entry, no fast
  body), so that every call looked at its arguments: 28 ns a call more for
  the first types once the second had come (a recursion 18.4 to 24.8 ms).
* The second code compiled where the entry had its fill: it knew one loop.
  Calls left at the first typed instruction and came back in at the loop
  (two entries a call more); the helper calls of the unknown part had it
  compiled again from a frame that was not in the loop, for a list storage
  it did not have, and the loop paused (floats 416 ns a call for 356
  before).
* The whole call profiled and the code compiled when the next call begins: a
  function request has no frame in the loop, and the evidence a loop request
  takes from it is gone (the storage, the range hints, what a JUMP_IF finds).
* The sites nothing ran since the profile was forgotten given what they had
  seen before, for the compilation: no case or measurement where it showed,
  and kept past the compilation it mixed the two kinds at one site.
* The other code run at once where a direct call left (the first loop entry
  the interpreter comes to does that, one trip later).
* Votes for the code in use, the same code entered again where it left,
  counters to undo a turn: thrash with a third kind.

### Found, not changed

* A function with a scalar plan that never applies (`fibc(n, acc)` with a
  list: `JitScalar__call` declines every call) has no direct entry because
  of that plan: every call of it from machine code goes through C, 30 ns,
  more than the interpreter's 27. The recursion above.
* A function without loops that only machine code calls never asks for a
  second code: a direct call that leaves is not counted. The interpreter
  runs it for the other types, as before.
* What a function does after its last loop, when it depends on the type
  (`return s / n`), is known to the second code only if the profiled
  activation got there before its last compilation; otherwise the
  interpreter finishes those calls.
* A call of each kind in turn, with arguments of the same types (a list of
  ints, a list of floats): one entry that leaves per call (some 50 ns).
* Loops of fewer than ten trips a call are profiled over several calls: a
  call of each kind in turn can leave both kinds in one profile, and no
  second code then.
* `bytes * int` raises TypeError (CPython repeats the bytes).
* A range bounded to [0, 2^k) that is later entered from below zero loses
  its bound altogether (the section below).

## A bound that fails no longer costs a loop its native code (2026-12-30)

A regression of de88ae5 (in 0.8.0; 0.7.1 and 3e7658e do not have it), in
time only: the results were right.

```python
def work(n, k, s):
    for x in range(n):
        s += x * k          # also x + k, k * x, y = x * k; s += y
    return s
```

After its first 32768 trips the loop ran in the interpreter, in that call
and in every later one. Per trip, in nanoseconds (arm64, release, a process
for each row, the fastest of five calls of a million trips unless said):

| | 3e7658e | 3e6df1a | now |
|---|---|---|---|
| `s += x * k`, k = 7 | 0.49 | 2.86 | 0.37 |
| the same, s = 2^40 on the way in (20000 trips) | 0.55 | 3.00 | 0.40 |
| `s += x + k` | 0.50 | 2.83 | 0.37 |
| `y = x * k; s += y` | 0.53 | 2.86 | 0.37 |
| `s ^= x * k`, k = 2^40 | 0.40 | 4.77 | 0.39 |
| `s ^= x * k + j`, j = 2^40 | 0.53 | 5.56 | 0.53 |
| `s += x * k * 0.5`, k = 2^40 | 0.68 | 4.51 | 0.66 |
| `s = (s + x * k) & 0xFFFFFFFFFF` | 0.53 | 5.65 | 0.49 |
| `s = (s * 3 + x * k) % 1099511627689` | 3.55 | 10.29 | 3.57 |
| an inner loop's `s ^= (i + j) * (j + 1)`, i from 2^30 - 5000 | 0.81 | 3.72 | 0.54 |
| `for x in range(2**40, 2**40 + n): s ^= x * 3` | 7.15 | 4.76 | 0.53 |
| that loop from -2000000, compiled while it counted up from 5 | 7.15 | 4.76 | 0.50 |
| `s ^= x * k`, k = 7 (no bound fails) | 0.40 | 0.30 | 0.30 |
| `s = (s * 31 + x * k) % 1000003` (no bound fails) | 3.57 | 3.46 | 3.46 |

### What happened

`ranges_bound_invariants` puts a bound (INT_BOUND: within 2^k, k up to 30)
on an int read on the way into a loop when knowing its size removes
overflow checks of the loop. It took its candidates as one lot. Here they
were `k`, whose bound with the range's proves `x * k`, and `s`, whose bound
proves nothing (an accumulator's phi is any int after a few trips) and was
placed because the lot paid. The first entry passes with s = 0. The poll
leaves after 32768 trips; the next entry reads s as the loop left it, past
2^30, and fails, as does every one after it. Thirty-two entries without a
trip and the entry is given up (note_entry_outcome), which the interpreter
records for the loop itself (REG_JIT_DISABLED): no code of that function
enters it again. With k = 0 (s stays 0) or a fuel that never runs out
nothing shows; with s past 2^30 from the start the first entry fails.

The same end waited for any bound that failed for good reasons: a factor of
2^40, an outer variable past 2^30. And for RANGE_BOUND, which is older (the
two rows of ranges are as slow in 0.7.1 as in 3e7658e): a range of large
values, or one from below zero in a loop compiled while it counted up from
zero or above.

### Each bound answers for itself

Two conditions, each bound taken alone (`ranges_bound_invariants`):

* **The loop keeps the int within the bound** (`ranges_bound_kept`). What
  the bound says of the read must stay true of every phi the read flows
  into, by the intervals of the trial: a later entry reads what the loop
  made of the register. An accumulator's phi does not stay (nor would the
  bound prove anything there). Nor does `s = (s + x * k) & 0xFFFFFFFFFF`,
  whose bound did prove the sum and failed after the first poll just the
  same. `s = (s * 31 + x * k) % 1000003` keeps s under 2^30: its bound
  stays, and `s * 31` goes on unchecked.
* **It proves something of its own**: the checks that go only because it
  is there, the other bounds placed, must run more often than its own check
  (block frequencies, as before). A read that feeds arithmetic its bound
  cannot prove (`xs[j] * k2`) gets none, whatever the others gain: it would
  only be one more way to fail.

k is the widest of 30, 27, 24 that proves the most with the bounds the loop
keeps; one trial with the tightest on every candidate still settles the
regions where no bound pays (most). spectral-norm's Av and Atv lose one
bound each, on `N` at the region's entry (its phi joins the side entry's
read, which had none: the bound proved nothing), and keep the two on `i`.

### A bound that fails is compiled out

Knowing all of the above, a bound still fails when the int is large. Its
guards now leave through a stub of their own (emit_lir_block: a bound has
one also when it has no state to write) that marks the running code first
(`TinyJitCode::small_due`, with reprofile_due and no direct entry, as
ITEM_BOUNDS does): the next entry compiles the function again without the
bounds of that kind, INT_BOUND or RANGE_BOUND (`small_off`, kept by every
later compilation; JitRegion::int_bounds_off / range_bounds_off), and the
arithmetic they proved is checked on every trip from then on. One
compilation per kind and function at most. The stub is out of line: the
loop's code is what it was.

A bound that failed does not wait for the code's other activations to
return before the code is compiled again (`recompile_now`; a relink did not
either: the old code is retired). It would fail again at each entry
meanwhile and the entry be given up, which the new code cannot undo: a
function that calls itself before its loop, or whose caller is still in its
own native code, with a large argument in the inner call. This holds for
ITEM_BOUNDS too. If compiling again fails, the code stays as it is and is
not asked again (`recompile_failed`).

A callee's loop spliced into its caller has its bounds in the caller's
code: that is the code marked and compiled again.

### The other entry checks of de88ae5 and 699e9a3

Looked for one that could pass on the first entry and fail from the first
poll on, with 60 loop shapes timed on 3e7658e, 3e6df1a and this code, each
in a process of its own, counting entries given up:

* ITEM_BOUNDS: an entry after a poll has a later first index, the same last
  one and a smaller count, so it passes if the first did; and a failure
  already asked for the code without them (seen: a range that ends past the
  list with a `break` before it, negative indexes, an empty inner range
  whose first index is out).
* A frame register's guard taken out of a loop (GUARDED_REG), a list's data
  and length read on the way in: only what the loop does not write, so an
  entry after a poll reads what the first did.
* RANGE_BOUND: the entry after a poll has a later current and the same last
  value. It failed only for a range that was large or of the other sign
  from its first entry (above).

No other shape differs between 3e7658e and 3e6df1a.

### Seeing it

* TINYPY_JIT_STATS prints a line for each entry given up: the function, the
  entry's pc, and where the last of its 32 futile runs left
  (`disabled entry: work pc=6, left 32 times running at pc=6 (FOR_RANGE)`),
  and counts `bound_recompiles`.
* `tools/benchmark_compare.py` runs every benchmark once more per engine
  with the statistics on, after the timed runs, and ends with a warning
  that lists the benchmarks that finish with entries given up, and the
  entries (`--no-entry-check` skips it; the output file has them under
  `disabled_entries`). Three do today, none through a bound: primes (the
  entry of `step1`, left at its LOAD_SUBSCR), string_index (two loops
  whose BUILD_SLICE always leaves), try_raise_all (a division that raises
  on every trip).
* `benchmarks/loop_parameters.py`: seven loops whose factors, offsets,
  starting values and range ends are arguments, two million trips a call,
  with small arguments and with ones past 2^30 and 2^40. 161 ms on 0.7.1
  and 3e7658e (the large ranges), 347 ms on 3e6df1a, 49 ms now. The other
  loop benchmarks have constants where this one has arguments, or fewer
  trips than a poll.

### Measurements

| min of 9, ms | 3e6df1a | now |
|---|---|---|
| competitive/spectral-norm.py | 36.8 | 36.9 |
| competitive/nbody.py | 27.6 | 27.6 |
| competitive/primes.py | 202.5 | 202.7 |
| competitive/merkletrees.py | 394.7 | 395.9 |
| competitive/binarytrees.py | 25.2 | 25.3 |
| competitive/coro-prime-sieve.py 2000 | 36.8 | 36.5 |
| benchmarks/loop_parameters.py | 346.6 | 49.3 |

spectral-norm again, 21 alternating runs: 36.24 and 36.11 ms; 1047.6 M and
1047.9 M instructions (the search tries each bound alone: a few more
passes over the regions that have candidates). The 64 older rows of the
suite: geomean 0.9999. The
rows that moved more than 2 % (sum, recursive, vec, descriptors up;
gen_hot_loop, fib, try_body, loop_0_if down) measure level when timed again
alternating 25 times, with the same instructions within 0.2 %. The build
without the JIT is the same binary, byte for byte.

A function with a bound is 40 to 150 bytes longer (the stubs, after its
code), and sljit's allocator hands out blocks from the end of its chunk:
the function starts that much lower and its loop lands elsewhere in its
cache line. Of the shapes above, `s += x * k * 0.5` with k = 7 is 3 %
slower in cycles for it (10 % in the short run of the table), its loop the
same ten instructions (at 12 instead of 28 mod 64) and the instructions
retired the same; two others moved in the table's process and not in a
script of their own.

### Tests

`tests/jit/loop_bound_failures.py`: sixteen programs, each run in a process
of its own with TINYPY_JIT_STATS=1 (and here by exec, for the values): what
it prints is what CPython prints, no entry was given up, and the code was
compiled again for a failed bound exactly as often as the case says, which
tells both that a bound was there to fail and that none was where none
should be. The accumulators above; a factor of 2^40 from the first call and
after small ones; factors just under the bound; masks over and under it; a
factor of what nothing bounds; large ranges, up and down, and one below
zero after one above; an outer variable past the bound with two values
pending; a factor and then the range; an index check before and after a
bound; a callee spliced into its caller; the code's own activation running.
It fails on 3e6df1a at the first case.

Mutants, each failing that test: the kept condition off, or true of no phi,
or asked of 2^24 whatever k; no bound answering for itself; k always 24;
either flag ignored by the optimizer (the code compiled again at every
entry); no mark for INT_BOUND or for RANGE_BOUND, or the mark without
reprofile_due; a failed bound waiting for the other activations; the stub
without its state's writes; the flags of either kind not handed to the
next code; reprofile_code taking a bound alone for nothing to do. Survived:
the kept condition asked of the phis that take the read directly only (no
region has the read reach a loop's phi through another phi); the direct
entry left in place when a bound fails (a caller then calls the old code
until one of its loops comes round: no case has a callee called directly
that runs no trip).

Clank builds release, no JIT, debug (verifier), debug without the JIT and
switch dispatch with asserts: tests/ and tests/jit on all five; the
verifier on the release build; fuel 1/3/5 (debug tests/jit, release
everything) and 5 on switch; NOFUSE, NOFAST, FAST_STRESS, FAST_LEAVE; the
three bound tests with fuel 1, 2, 3, 5, 8 and 1000 on debug and switch; GC
stress (collect at every safepoint, verify, evacuate, young copy) on the
loop tests and 291_range on debug and switch; the C runners and the shape
tools; every benchmark run to its asserts.

### Found, not changed

* (A loop compiled for a list of ints and later given floats, and the empty
  inner range of `for j in range(i + 2, n): xs[j]`: done, the section above.)
* A range bounded to [0, 2^k) that is later entered from below zero loses
  its bound altogether; compiled again it could take the two-sided one
  (0.50 ns a trip for 0.34).

## More generator expressions inline; try statements inside versioned range loops; a fused region's exits (2026-12-30)

What the previous section left: generator expressions in parentheses with
the arguments the builtins take after them, generator expressions inside
others, without the JIT range loops with a try statement in their body, and
fused generator loops that call. Of the last, calls inlined in the region;
and on the way a bug of the fused regions, fixed (values written in the
consumer's body read stale after the loop).

| benchmark (min of 7, ms; 1000 items) | JIT 6cece72 | JIT now | no JIT 6cece72 | no JIT now |
|---|---|---|---|---|
| `sum((x * 2 for x in xs), k)`, 200 calls | 2.54 | 0.14 | 2.49 | 0.91 |
| `max((x + k for x in xs), key=lambda v: -v)`, 200 | 7.13 | 1.28 | 8.68 | 5.47 |
| `min((x for x in xs if x > k), default=0)`, 200 | 1.74 | 0.40 | 1.59 | 0.91 |
| `sorted((x ^ k for x in xs), reverse=True)`, 20 | 2.18 | 2.05 | 2.19 | 2.04 |
| `sum((x + k for x in xs))`, 200 | 3.06 | 0.12 | 3.17 | 0.64 |

The 64 rows of the suite: JIT geomean 1.0001, competitive/ within
0.998-1.014; no JIT 0.9990. Every row that moved more than 2% (JIT
loop_0_if, sort, function_1, comprehension_build; no-JIT dict_0,
descriptors, inline_expressions) retires the same instructions (or fewer)
on both binaries; dict_0 without the JIT, timed again alternating 21 times,
is 1.1% slower by its minimum, layout (it was so in the middle of the round
too).

### `sum((g), start)`, `min((g), key=, default=)`, `sorted((g), key=, reverse=)`

The fusion now happens once the whole call is parsed (exprCall), for a
first argument that is a generator expression, bare or in parentheses
(GeneratorExpr keeps the range of its tokens, parsed again inline as
before). The arguments after it must be the ones the builtin takes that
way, by position or keyword as CPython allows them: sum()'s start; min()'s
and max()'s key= and default=; sorted()'s key= and reverse=. Anything else
(another positional argument, an unknown keyword, `*args`, `**kwargs`) is
the call as written, and its error. They are evaluated where CPython does,
after the generator is made (the outer iterable's iter()) and before any
item, in their order, in the calling scope, into hidden locals, cleared after
the call.

* sum(): the start is the first sum. Unless it is a numeric literal, it
  goes through the builtin first, `sum((), start)`, which returns it or
  raises what sum() raises for it before taking any item.
* min()/max(): key(item) for each item unless key is None (checked like
  the builtin, for each item), compared with the best key so far; an empty
  generator gives the default, or the builtin's own error.
* sorted(): the list it makes, then the builtin with the keywords as given.

Found and fixed on the way, both differences from CPython: sum() took a
str, bytes or bytearray start (CPython raises TypeError before taking any
item: builtins_native.c); a keyword given twice by name in a call was
accepted, the last one winning (CPython: SyntaxError "keyword argument
repeated", compiler.c exprCall; tests/167_repeated_keywords.py).

### Generator expressions inside others

The outer one runs inline too when what it holds is safe in this scope
(fusable_region, over its tokens). A generator expression inside it, or a
comprehension with one inside (a scope of its own), is a function: its
first iterable is evaluated where it stands, and may read the outer one's
targets; the rest of it (element, targets, filters, later clauses) must not
read them, since they are hidden locals here that the function could not
capture (capturing them properly would need cells, which make the function
opaque to the optimizer). `sum(sum(x for x in row) for row in m)` runs
inline at both levels; `any(all(x > row[0] for x in row) for row in m)`
keeps its outer generator (and runs the inner one inline in it). At most
two levels inside a fused one: each level inlined doubles the code of what
it holds (the call as written keeps its generator function).

Tracebacks: an entry `<genexpr>` for each generator expression the
exception crosses, from the innermost (traceback_inline_genexpr walks every
enclosing INLINE_GENEXPR block). Code of an INLINE_CONSUMER block runs in
the code around its own generator expression, which may itself be inline in
an outer one: the walk skips its own and goes on. A StopIteration becomes a
RuntimeError at the first generator it leaves, as in CPython.

| (min of 7, ms; 300 calls, 50 rows of 20) | JIT 6cece72 | JIT now | no JIT 6cece72 | no JIT now |
|---|---|---|---|---|
| `sum(sum(x + k for x in row) for row in m)` | 4.43 | 0.92 | 2.72 | 1.62 |
| `any(all(x > k for x in row) for row in m)` | 1.01 | 0.25 | 0.68 | 0.47 |
| `list(max(x ^ k for x in row) for row in m)` | 5.43 | 2.37 | 4.24 | 3.14 |

### The HIR: try statements inside a range loop, without the JIT

A range loop whose body holds try statements now gets its fast copy
(hir_version.c version_handlers). Each copy keeps its own try statements,
with their handlers; but where the code only a handler entry reaches goes
back to the rest of the body (the jump after an except clause, a `continue`
in it), the fast copy's goes to the same point of the generic copy, so the
state of a handler (its entry is unknown and traced) never joins the fast
copy's. After an exception the loop goes on in the generic copy. That point
must be outside every try statement of the body, and so must every guard of
the fast copy (a guard jumps to its point in the generic copy): there both
copies are in the same try state, since the control model (hir_control.c)
tells try entries apart by their BEGIN_TRY. So no resume guard and no
construction guard inside a try statement or a handler; a handler that goes
on into a finally clause keeps the loop as it was. The planning walk skips
the handlers' code, which the fast copy never runs to its end.

SCCP takes BEGIN_TRY and END_TRY for what they are (a handler entry pushed
or popped, no Python code: sccp_effects, and written back for escape
analysis in functions whose only special control is try statements): they
no longer forget the locals' facts nor make the frame traced, so a tuple or
list bound in a try body can stay in registers (hir_ea.c plan_scalars; the
handler entry materializes it when something after may read it).

When the versioned code fails the checks after it (the control model, the
CFG), the original is lowered, as before: the rules above decide only
whether the loop gets its fast copy. tools/hir_version_verify.py (run by
tests_c/run_hir_tests.sh with an executable) checks on RegVM dumps which
loops of tests/hir_try_in_loops.py get one, and that the fast copy keeps
its tuples virtual.

| (min of 7, ms; 300000 trips, no JIT) | 6cece72 | now |
|---|---|---|
| a tuple bound and read in the try body | 5.35 | 2.07 |
| a list bound, stored into and read | 9.13 | 2.12 |
| arithmetic only | 1.90 | 1.96 (the same instructions: 423.3 M both) |
| `p = P(i, i + 1)` in the try body | 15.68 | 15.52 |

With the JIT the four were already compiled (0.11-0.20 ms, unchanged).

Not done: a construction (`p = P(...)`) inside a try body keeps its
allocation (its guard would jump into the generic copy's try body); an
integer division that may raise keeps a tuple real, with or without a try
(the escape analysis, as before).

### A fused generator's region: a bug of the previous section, and calls inlined

The bug (in 6cece72): what the consumer's body writes and only the code
after its loop reads could be stale after the loop, when the generator
ended. `f = x * 0.5` in the body gave the value of some earlier trip, and
`last = (x, x + 1)` the first tuple. The fused code ends where the generator
does with a RETURN_NONE that reads nothing, so to the region builder such a
register was dead at the loop's header (RegionBuild::header_dead): its value
never reached the frame, nor did a tuple, list or instance kept virtual get
materialized. But an exit there resumes the consumer at its FOR, which leaves
the loop and reads it. Fixed: that RETURN_NONE reads the consumer's registers
live where its FOR leaves the loop (TinyInlineSplice::after_loop, from the
consumer's own liveness; instruction_registers). A virtual object live after
the loop now makes the region materialize it, which a fused region does not
do yet (it allocates): such loops are not fused, as before 6cece72. An int is
not affected (written back anyway). tests/jit/fused_generators.py has the
cases (after_loop_*), which fail on 6cece72.

Calls inlined in the region (`yield square(i)`, `total += square(x)` in the
consumer's body) no longer keep the region from being fused: a region checks
its inlined callees once, at its entry (the globals that hold them, and
INLINE_CHECK, which now counts the generator's registers too), and nothing
of theirs is found by PC, so the fused code's numbering does not matter. An
inlined call that would raise leaves the region before the call (the
interpreter makes it, with the generator's frame in the traceback when the
call is the generator's). A method's inlined call is still refused: its
guard (CHECK_METHOD) reads the consumer's inline caches at the PC it was
built for. tools/jit_fusion_verify.py checks on the JIT's trace that the
loops of tests/jit/fused_generators.py with such calls are fused.

| (min of 7, ms; 300000 items, JIT) | 6cece72 | now |
|---|---|---|
| `for x in evens(n): total += square(x) % 1009` | 4.70 | 0.22 |
| `for x in squares(n)`, each `yield square(i) + offset(i, 3)` | 21.00 | 1.07 |

Tried and dropped: letting a fused region allocate (constructions,
materializations): an instance escaping the loop came out with its fields
zero, and BUILD_TUPLE/BUILD_LIST in the generator cannot be spliced yet.
Not done: calls the region makes for real. In the consumer's body they would
need the generator given back to its object before the call and taken again
after (the call may resume it); in the generator's own loop, a frame for it
that the callee could see (sys._getframe, logging, tracebacks), as CPython
has one.

### Parity gaps seen and left

sum() of floats adds with `+` (CPython 3.12 and later compensate:
`sum([0.1] * 10) == 1.0`); `f(a=1, **{'a': 2})` is accepted (CPython: a
TypeError); a SyntaxError has no `.msg`; the messages of `[] + 1`, of a
failed comparison and of an unknown keyword argument are not CPython's.

### Validation

Clank builds release, no JIT, debug (verifier), debug without the JIT and
switch dispatch with asserts: tests/ and tests/jit clean on all five; fuel
1/3/5 (debug tests/jit, release everything); TINYPY_JIT_NOFUSE; GC stress
(collect at every safepoint, verify, evacuate, young copy) on the six tests
of the round on debug, debug without the JIT and switch; the C runners (and
run_hir_tests.sh with the no-JIT executable, which runs the verify tools);
tools/hir_version_verify.py on both no-JIT builds, tools/jit_fusion_verify.py
on the three JIT ones.

Mutants. Caught by the tests: the key ignored, best_key not updated, `key
is None` not checked, no default, sum()'s start not checked (or literals
checked too), sorted()'s keywords dropped, extras accepted for other
builtins or other keywords, an extra positional for sum(); for nested
expressions, one `<genexpr>` entry only, the consumer's code stopping the
walk, the target check off, comprehensions with a function inside taken as
inline, the element, the later clauses or the second clause's targets not
checked (the last three need the inner builtin rebound: only then does its
generator run); the fused exit's liveness off or taken at the loop header.
Caught by the shape tools only (the code stays right: the original is
lowered, or the loop runs unfused): the handler's exits not redirected or
redirected off by one, resume or construction guards in a try or a handler,
the planning walk reading handlers, BEGIN_TRY's effects not refined or not
written back; the refusal of inlined calls kept. Survived, as expected: a
handler's exit into a try statement accepted (the control model rejects the
view the same), an iterable of an inner generator taken as nested, no cap on
nesting (both only fuse less or more), the after-loop reads at every
RETURN_NONE (only more registers live), the hidden locals not cleared
after the call (dead there: a collection finalizes the key's object either
way, which extras_released checks).

## Generators fused into the loops consuming them; the HIR under a try (2026-12-31)

The first two items of the proposal at the end of the next section. A
generator nothing else holds runs inside the loop that consumes it, without
a generator object (generator expressions passed to a builtin) or without
resuming it (a generator function's loop, in native code); and, without the
JIT, the HIR optimizes loops inside a try.

| benchmark (min of 5, ms) | 17f1123 | now | its pair |
|---|---|---|---|
| gen_sum, JIT (`sum(x * x for x in range(n))`) | 180.3 | 6.1 | 7.7 |
| gen_sum, no JIT | 180.6 | 46.1 | 45.6 |
| gen_light, JIT (`for x in evens(n)`, one multiply per yield) | 209.4 | 7.7 | 5.7 |
| gen_heavy, JIT (300 trips of an inner loop between yields) | 19.0 | 13.0 | 9.9 |

The 48 rows of the suite and competitive/ that have no generator: JIT
geomean 0.998, no JIT 1.000 (see "Layout" below).

### Generator expressions passed to a builtin: the compiler

`sum`, `any`, `all`, `min`, `max`, `list`, `tuple`, `set` and `sorted`
called with a generator expression as their only argument, and
`x.join(<genexpr>)`: the expression's tokens are parsed twice, as before
(the function `<genexpr>`, for the call as written) and inline, as an inline
comprehension's (hidden locals, compiler.c FusedCallExpr). The call compares
what the name holds with the builtin vm.c keeps under a name no program can
write (`@=sum`; `@=str.join` against the method LOAD_METHOD finds): the same
object, the loop runs inline and feeds the builtin's work on each item
directly (`acc = acc + item` with the operator, not in place, as sum() adds;
min()/max() replace on a strict comparison, the first of equal items stays;
any()/all() leave early; tuple(), sorted() and join() are called with the
list); another object, the call runs as written. The comparison is made where
CPython looks the name up, before the outer iterable is evaluated, so it
assumes nothing that could change later: a name rebound inside the loop does
not matter, as it does not to CPython, whose builtin is already running.

Not fused (the call as written): a lambda or another generator expression
inside (they would capture hidden locals), `:=`, `await`, `async for`, and
`eval`, `exec`, `locals`, `vars`, `dir`, `super`, whose result depends on the
frame they run in; `sum(g, start)` and `min(g, key=...)`, whose generator
expression must be parenthesized, are not fused yet.

What CPython shows of the generator does not change. An exception raised in
what the generator would have run (each next() of the outer iterator, the
inner clauses, the filters, the element) has a `<genexpr>` entry in its
traceback at the line raised, and the frame's own at the line of the call;
a StopIteration there becomes the RuntimeError a generator makes of it. The
builtin's own work (sum()'s `+`, min()'s comparison, any()'s truth test, a
set's hashing) raises with no `<genexpr>` entry, as in CPython, where the
builtin does it in C. The compiler marks both kinds of code with blocks of
two new types (CodeBlockType_INLINE_GENEXPR, whose end2 is the call's line,
and INLINE_CONSUMER); `py_BaseException__stpush` looks at them when
`CodeObject::has_inline_genexpr` (set again when code is loaded), so the
interpreter's code is the same as before.

Found and fixed on the way: the RuntimeError of PEP 479 had no `__cause__`
(only `__context__`), here and in real generators.

### Generator loops in native code: the region takes the generator over

A loop `for x in g` whose iterator, when the loop is compiled, is a
generator suspended at its only yield, in a loop of its own, with no try, no
closure and the consumer's globals: its region is compiled over fused code
(native.c gfuse_build), the consumer's bytecode with the generator's in place
of the FOR, the yield replaced by the item into the FOR's target followed by
the consumer's body, whose jumps back to the FOR go to where the generator
resumes. The generator's registers sit above the consumer's. The region is
the generator's own loop, entered only where it resumes, which is where the
consumer's FOR is:

* Entering (tinyjit_gfuse_enter, before the entry reads any register): the
  object must be a generator of that function (its declaration's serial),
  suspended at that yield, with the same register count and globals; its
  registers are copied into the window, and the value stack's top raised over
  it, so that the collector sees them. Another generator: the interpreter
  goes on, nothing done.
* Leaving, by any exit (tinyjit_gfuse_park): the window goes back to the
  object, suspended where the native code was (one of the generator's own
  PCs: the interpreter resumes the consumer at its FOR, which resumes the
  generator there) or at its yield (one of the consumer's PCs, resumed there).
  The PCs past the consumer's own name those exits (TinyInlineSplice::fused).
* In between the object is stale, so nothing may see it: regions that
  allocate, construct, materialize or inline a call are not fused (a Python
  call could reach the object), nor bodies that touch the FOR's register.

The generator's code often ran without profile (a light generator stays in
the interpreter, RegCode::no_jit), which left its compares and float
operations untyped: the fused code gets profile sites inferred from the
generator's registers as they are at the yield (gfuse_profiles, a forward
type propagation; a wrong type only costs exits), and the region builder
reads the generator's current registers as the compiled frame's
(compile_frame_of). A region entered once per run of the consumer keeps its
range in registers even though its one entry is a side entry.

A loop consuming a generator that is not fused now resumes it directly
(RegVM__jit_generator_next): gen_light without fusion was 219 ms, 183 with
it.

### The HIR in functions with try statements (no JIT)

The second item of the proposal: without the JIT, a loop that builds a
list, a tuple or an object was x4-x13 slower inside a try than without one,
the whole function being opaque to the HIR (`PyHirSsa__has_opaque_control`).
Now a range loop held by a try, in a function whose only special control is
its try statements (`PyHirCfg::handlers_only`: no with, cell, class or
suspension), is versioned (hir_version.c) and its bindings kept in scalar
banks (hir_ea.c plan_scalars) as elsewhere:

| no JIT, min of 5, ms | 17f1123 | now | without the try |
|---|---|---|---|
| `try: for i in range(n): p = [i, 1]; ...` | 67.0 | 8.5 | 7.7 |
| the same with `t = (i, i + 1)` | 32.5 | 8.9 | 7.9 |
| the same with `p = P(i, i + 1)` | 100.9 | 14.4 | 7.7 |

What it took:

* The versioned view used the code's blocks, where a BEGIN_TRY's handler is
  read from (`CodeBlock::end`), in the original numbering: the view now has
  blocks of its own, one per try entry, its handler carried through the
  copies as the entry's target (version_flow).
* SCCP's local facts in such functions: a handler's entry joins an unknown
  state (no value, no record, traced), since an exception leaves the try
  body anywhere.
* No binding a handler may read is kept virtual (handler_live_locals: the
  locals live where a handler starts, by the code's own reads). What looks at
  the frame from outside (locals(), a debugger) sees the others as it does on
  the normal path.

Not done: a try inside the loop (try_body's shape). A guard of the fast copy
lands in the generic copy under the other copy's try entry, which the
control model rejects, and the loop's iterator reaches the FOR through the
handler as a fresh value, which leaves the range unknown; both need SCCP to
keep the facts of a handler's preserved operand prefix. Versioning refuses
loops with try operations inside them. With the JIT nothing changes (these
passes are the interpreter's; the suite runs the same instructions).

Tests: tests/hir_try_scalars.py (69 calls, CPython's values: handlers,
finally blocks and code after the try reading the binding, exceptions in the
middle of the loop, break, return, tracebacks, locals(), del, a local whose
type changes before the raise). Mutant caught: virtual bindings a handler
reads (a finally found its local unbound). Survived: the unknown state at a
handler's entry (with try operations kept out of versioned loops, a handler
is always reached from traced code, whose facts a line event clears first).

### Layout

Four no-JIT rows (gen_heavy_plain, gen_hot_loop_plain, try_loop, with_loop,
all range loops with ints) first measured 10-12% slower with the same
instructions: a smaller `reg_push_traceback`, inlined into handlers, moved
the replicated handlers (`_r1`) by 64 bytes. With the interpreter unchanged
(the traceback logic moved into `py_BaseException__stpush`) they are 2-4%
slower, with every handler's code identical and the whole handler block
shifted by 6784 bytes (the compiler grew): 17f1123 with 6784 bytes of
padding in compiler.o (same handler addresses) is as slow, so it is the
shift, not the code. With the HIR work below the block moved again and the
four rows are within 1% (no-JIT suite geomean 1.000; the rows that moved,
string_index +3% and two 4 ms ones, have the same instructions, or 0.3%
more at start-up: the hidden builtins).

### Tests, mutants

tests/jit/fused_genexpr.py (323 calls) and tests/jit/fused_generators.py
(225 calls), values from CPython 3.15: every builtin and form, order of
evaluation, early exits, ties, NaN, tracebacks of each kind of error,
StopIteration, names rebound before, during and after; breaks followed by
consuming the same generator, continue, filters, nested loops, globals
changed half way, ints past 64 bits, a type that changes, division by zero
inside the generator, generators with a closure, a try or two yields (not
fused), one FOR over generators of two functions. Suites (release, no JIT,
debug with the MIR verifier, switch with asserts), TINYPY_JIT_FUEL 1/3/5,
GC stress: clean.

Mutants caught: no write-back at exits; no check of the generator's function
(twin generators differing only in a constant were needed); the sent None
always dropped; no `<genexpr>` entry; no StopIteration conversion; the
consumer's work reported in the generator; the frame's entry at the raising
line; the guard always true. Survived: no raise of the stack's top over the
window (no test reaches a moving collection during a fused region's exit;
kept, the window is above the frame's top otherwise).

## Hot loops in functions with try, with and yield (2026-12-30)

A function with a `try`, a `with`, a `yield` or an `await` was never handed
to the JIT (`RegCode::no_jit`), not even its hot loops. Now a loop under a
try, a try inside a loop, a `with` either way, a generator's loop without a
yield and one with a yield and work enough per trip run natively; the
handlers' code stays the interpreter's.

### The distance (benchmarks, f0f9bac)

Twenty new rows in `benchmarks/`, each with a `_plain` twin without the try,
the with or the generator (min of 5, ms):

| benchmark | f0f9bac | its pair | gap |
|---|---|---|---|
| try_loop (an int loop inside a try) | 260.9 | 18.5 | x14.1 |
| try_body (try/except in the loop, never raising) | 178.0 | 15.1 | x11.8 |
| try_raise_1k (raising on one trip in 1000) | 170.0 | 23.1 | x7.4 |
| try_raise_all (raising on every trip; pair: an if) | 143.6 | 0.6 | x224 |
| with_body (a with in the loop; pair: the calls by hand) | 222.5 | 32.3 | x6.9 |
| with_loop (the loop inside a with) | 261.2 | 18.6 | x14.1 |
| gen_heavy (an inner loop of 300 trips between yields) | 210.5 | 10.0 | x21.2 |
| gen_light (one multiply per yield) | 219.7 | 5.7 | x38.3 |
| gen_sum (`sum(x * x for x in range(n))`) | 180.3 | 7.7 | x23.5 |
| gen_hot_loop (a hot loop without a yield inside) | 209.2 | 18.3 | x11.4 |

### A verifier of the MIR's dominance

`jit_region_verify` checked structure only. `jit_region_verify_after(region,
phase, ...)` (ir.c; `jit_region_verify` is it without a phase) now also
checks, in debug builds by default and with `TINYPY_JIT_VERIFY=1` in any
build (`=0` off), that every value used is defined by a live instruction in
some block and that the definition dominates the use, every entry of the
region counted: a virtual root above the entry block and every
`JIT_BLOCK_ENTRY` block (the side entries). A phi's operand is used at the end
of the predecessor it comes from, the values of a resume state where its
instruction leaves; phis' operands have the phi's representation. A failure
aborts with the phase (the pass that ran last: the optimizer names each),
the block and the value, between two copies of the message around the
region's dump. Integer constants are exempt from dominance (native code makes
them immediates in every block, `island_immediates`), but for those kept in a
register (aux 2). A phi is defined on entry to its block wherever it sits
there (the backend makes it copies on the incoming edges; SCCP turns a phi
into a constant in place, among the others).

It finds the side-entry fault fixed in 699e9a3 the moment the region is
built (`tests/jit/side_entry_inner_values.py` with that fix taken out: "B23:
the phi I31 (v22) of B3, its operand 1 (from here), uses v22, defined by I31
(PHI) in B3, which does not dominate B23 (the entry B14 reaches it without
B3)"), on 4fb2b0e itself, and also on 598d0d1, c370da0 and 985b5f6, which
gave right results on that test: the MIR was already wrong there, a value
of the middle loop read after the side entry without being computed on its
path; the register allocator happened to give it the register of the value
that came in (the inner header's phi), which 4fb2b0e changed. It does not
see the second fault fixed then (a raw list item reaching an int phi as its
header word): both words are i64. Cost: the debug suite +16% user time (wall
+1%); with the knob in a release build MIR optimization goes 0.76 -> 13 ms
on nbody; without it, nothing.

### Loops under a try: the edge to the handler

`RegCode::handler_of` (regbytecode.c, `reg_handler_table`): per pc, the
handler an exception raised there lands in, from a walk that carries the try
entries open at each pc (BEGIN_TRY pushes one, also at its handler;
HANDLE_EXCEPTION marks it handling; END_TRY pops it) and requires the same
stack on every path to a pc (block nesting; otherwise the body stays
interpreted). With it `try_at`/`try_nodes`: those stacks as a tree, one node
per entry and state. Computed after `prepare_runtime`, which moves code:
computed before it, a handler came out one pc off and the interpreter, given
the entry, jumped into the middle of the handler (a crash; found by
`tests/jit/try_loops.py`). `no_jit` stays set while the code is prepared (its
verifier admits the HIR's guard words only in code the JIT never sees).

`function_liveness` gives every instruction under a try an edge to its
handler: what the handler reads is live before the instruction, whatever it
writes (every instruction under a try counts as one that may raise).
`instruction_registers` describes BEGIN_TRY, END_TRY, HANDLE_EXCEPTION,
RE_RAISE, PUSH_EXCEPTION, EXCEPTION_MATCH and the with opcodes (a with reads
every named local, as a call does); unknown, each read every register and
made the whole try body live. `iter_register_private` follows the edge too.
In regions a named local is always written at an exit, so what the edge
changes is the late locals (`late_last` in the test: an inner range loop's
local, read after it and written on every trip before being read, which the
loop writes to the frame only when it ends: the handler read the value of
the trip before) and what is dead where paths join. Off for code with
handlers: the escape analysis (its flow knows no edge to a handler, and an
error exit materializes nothing), iterator recycling (its reaching
definitions), splicing, fast bodies, the scalar tier and factories (none has
a frame for the exception entries).

An exception raised in native code used to unwind the frame
(`RegVM__slow_error`): native code only ran in frames without handlers.
`RegVM__jit_error` does what REG_FAIL does (the traceback entry, then a
handler of the frame, the interpreter going on there) at all four ways out:
`reg_apply_jit_exit`, `reg_enter_native`, `native_call_from`,
`tinyjit_direct_finish`.

### A try inside the compiled loop: lazy exception entries

First as the interpreter does it: BEGIN_TRY and END_TRY natively, the first
a call to `Frame__begin_try`, a direct call's frame cleaned on return. That
loop could not be a region (a helper call), and `try_body` went from 178 to
107 ms. Then: native code never touches the frame's exception entries.
BEGIN_TRY and a try body's END_TRY are no code, in regions too; the frame
keeps the entries open at the pc where native code entered it, and every way
out to the interpreter (a guard or side exit, the poll, an error, through
`native_enter_at` and `tinyjit_direct_finish`) turns them into those open
where it leaves (`tinyjit_sync_tries`: the entries above the common part of
the two stacks go, the ones above it at the exit are pushed). Native code
never runs HANDLE_EXCEPTION, nor the END_TRY that drops a handled exception
(both side exits), so no entry it has to make holds an exception; while it
runs, what reads exception entries (`sys.exc_info()`, implicit chaining, the
GC) reads only handling ones. A return from inside a try leaves them to
`Frame__delete`, as before; direct calls work again for code with handlers
(their frame never gets an entry).

In a region the handler's code is neither a member nor a hole
(`region_reach`: what native code reaches from the region's first pc; a
handler is reached by an exception, in the interpreter); `branch_targets` no
longer gives BEGIN_TRY its handler. Its island sites become side exits (no
island is made for them), and its fall-through into the region resumes the
interpreter (no side entry comes back from it). Two faults found by the
suite on the way: after a hole island the emitter took the island for the
handler's last instruction (a stale pc) and left out the jump back into the
region: the code fell into whatever came next, a module loop's
`RETURN_NONE` (`tests/266_call_windows.py`, `tests/jit/leaf_calls.py`); and
a virtual range iterator was not made at an edge into a hole inside its own
loop (a raise under a try, which a handler takes back into that loop): it was
checked live past the loop's exit only (`tests/hir_direct_extended.py`, a
crash).

A `with`: `__enter__` and the normal `__exit__` through the interpreter's
own code (helper steps); the `__exit__` that gets an exception is a
handler's. Both are calls from C, which the interpreter paid as well; an
`__exit__` whose body only returns a constant or an argument (most return
None or False) now runs no frame (`RegCode::trivial_return`, as a call's
cache takes it), in the interpreter too.

A loop that raises on many trips leaves native code at each raise. Measured
(1M trips, `d = i % k`, 100000 // d under a try): k=1 123.5 ms against
121.1 interpreted (the entries become futile and are disabled after 32),
k=2 71.8 / 66.7, k=3 48.3 / 47.4, k=5 29.8 / 32.0, k=10 15.7 / 21.9, k=100
3.7 / 9.9. An exception costs about 120 ns, leaving and entering native code
about 5: kept as it is.

### Generators: loops without a yield inside

Suspendable code stays `no_jit` unless a loop of it never suspends (or see
below); then its activations ask the JIT at their back edges (the tail-call
generator switch, the loop modes' REG_GEN_ENTER) and profile while the code
is cold (the profiling entries from the first back edge of a resumption on,
REG_REFRESH_PROFILE). A generator's registers are its object's slots
(FRAME_STORAGE_DETACHED); native code takes registers to be on the value
stack (calls, inlined and spliced callees lay their frames past them), so it
runs on a copy there, the frame a native one meanwhile, and the copy goes
back to the slots on every way out (`native_enter_detached`). A generator's
return is the interpreter's. Two pitfalls: choosing the profiling entries at
every generator switch cost the coroutine sieve 1.9% of its instructions
(gone: the first back edge does it); and the locals the copy needed in
`native_enter_at`, whose frame on the C stack every native call nests, made
`tests/768_reversed_recursion.py` fail in the debug build (its frame 816 ->
880 bytes; a recursion of 2500 after one stopped by the C stack): the copy is
a function of its own, and the frame is 848 bytes (debug; release 656 -> 672).

### Generators: a yield inside the compiled loop

A loop whose only suspension is `yield` (no await: an async generator's or
coroutine's steps stay the interpreter's), with work enough per trip, makes
its code compiled too. A yield is a side exit: the exit stub writes what is
pending, the interpreter suspends as it always does. A resumption enters
native code after the YIELD_RESUME (`reg_jit_resume`, `RegJit__enter_at`;
the pc after it is an entry): the tail-call entries of code that may be
compiled run the cold handler `yield_resume_jit` in place of YIELD_RESUME
(`reg_tc_entries_build`), the loop modes jump to it while the JIT is on, so
code the JIT never sees resumes as before. A native entry that ends at a
yield is no futile one. Every resumption is a new native entry: the region's
entry checks every register, global, field epoch and hoisted check again,
nothing native (the run, slot addresses) outlives the suspension, the fuel
is per entry; `send`, `throw` and `close` go through the interpreter.

Per resumption native code costs about 16 ns more than the interpreter's
resumption (1M yields, ms):

| generator | interpreted | resumed in native code |
|---|---|---|
| one multiply per yield | 11.7 | 28.2 |
| 9 operations per trip | 34.4 | 29.5 |
| about 20 | 69.0 | 34.1 |
| a send()-driven consumer, about 12 | 55.0 | 45.3 |

So `TINYPY_JIT_RESUME_WORK` (8): a loop with a yield is compiled when its
span has at least 8 arithmetic, compare, subscript or attribute operations.

### Numbers

Min of 9 (benchmark_compare, alternating), ms:

| benchmark | f0f9bac | now | its pair |
|---|---|---|---|
| try_loop | 262.8 | 20.0 | 19.6 |
| try_body | 178.3 | 15.9 | 16.0 |
| try_raise_1k | 168.5 | 23.6 | 23.8 |
| try_raise_all | 148.5 | 148.9 | 0.7 |
| with_body | 220.1 | 129.9 | 33.6 |
| with_loop | 262.6 | 20.0 | 19.9 |
| gen_heavy | 222.7 | 20.4 | 10.0 |
| gen_light | 218.0 | 216.5 | 5.8 |
| gen_sum | 181.4 | 182.3 | 7.8 |
| gen_hot_loop | 210.9 | 20.9 | 19.5 |

gen_light and gen_sum stay interpreted (one operation per yield: below the
resumption's cost); gen_heavy pays a native entry per resumption into the
inner loop (300 trips). The 44 rows that were there before: geomean 0.9994;
those that moved more than 2% (recursive, descriptors, sum, list_sroa, sort,
comprehension_build, dumps_loads_json) have the same instructions and
measure within 2% again (11 alternating runs); sort's data is random (its
instructions vary 180-230M on either build). competitive/ (min of 9): spectral
1.004, nbody 1.000, primes 1.006, coro-prime-sieve (N=2000) 0.990,
binarytrees 1.003, merkletrees 0.989; the sieve runs the same instructions
(549.1M / 549.3M) and memory (6.4 MB).

A loop that raises on every trip had its native entry disabled after 32
futile entries, and then paid the JIT's back edge on every trip (a call:
+3.3% of try_raise_all's instructions, as any disabled loop of code the JIT
compiles does). An activation whose code has no loop left with a native entry
now stops asking (`reg_loops_disabled`): the same instructions as f0f9bac
(3356.6M / 3350.0M), 1.003 in time.

Compilation time and memory of the programs that were compiled before: the
same (nbody 3.6 / 3.5 ms, spectral 1.87 / 1.84, merkletrees 0.80 / 0.80;
resident memory equal within 0.1 MB). The programs compiled now that were
not: 0.2-0.44 ms of compilation, 1 MB more resident (the JIT's first code).

### Tests

`tests/jit/try_loops.py` (loops under, before and after a try; the `last`
example with ints, floats, objects, list items and fields written just before
the raise; raised by a division, an index, a key, an attribute, a call, next(),
a callee inlined and one called frameless, a finalizer (never seen); on the
first trip, the last, just after the loop is compiled; nested tries, else,
finally, raise from, a raise in a handler, a bare raise, sys.exc_info(),
tracebacks; an int that leaves int64; late locals; a callee with a handler of
its own), `tests/jit/try_in_loops.py` (a try in the loop raising never, on
one trip in 1000, in 7, 2 and every trip; else; break, continue and return
crossing a finally and a with; nested tries in the loop; inner loops; what the
handler reads; a with suppressing and propagating; a raise in a handler that
an outer one takes, in a loop with a virtual iterator; a module loop),
`tests/jit/generator_loops.py` (hot loops in generators and a coroutine;
between two yields a global's type, a field's type and an object's shape, a
list's length change; send, throw, close; a generator dropped half way inside
a try; exceptions out of and caught in the loop; allocations with
collections; values after the loop; calls), `tests/jit/generator_resume.py`
(loops with a yield, compiled: the same changes between two yields, and the
value sent changing type; send, throw and close at each yield; a yield
inside a try, the generator dropped there). The values are CPython's.

Mutants, each failing a test: the edge to the handler taken out of the
liveness; what an exit under a try leaves pending not written; the exception
entries not set at a resume exit, or at an error exit; the value sent into a
generator used without its type check (the first use of it one that cannot
overflow: a float's bits read as an int leave by the overflow check of a
multiply); a generator's registers used in place; the virtual iterator left
unmade at an edge into its loop; the stale pc after a hole island. A check of
a hoisted register taken out of entries after a YIELD_RESUME, and of the
side entries' checks there, survive: no region keeps a yield inside (it
carries nothing across that hole), a resumption enters by the loop's header,
whose entry checks everything.

### Found, not changed

TinyPy keeps the innermost 7 entries of a traceback (`max_frame_dumps`,
PyException.c), CPython all of them. `sum()` of floats adds them in order;
CPython 3.12+ compensates the rounding (Neumaier): different last digits.
A dropped generator stays alive while a dead register of a frame holds it
(known; the tests overwrite them before collecting). A `with` inside a hot
loop still makes two calls from C a trip (with_body: 4x its pair, which
inlines the methods): inlining `__enter__`/`__exit__` in regions would need
a plan of its own (the manager's type from the frame, its version).

### What next (a proposal, not done)

1. Fuse a generator that does not escape into the loop consuming it
   (`sum(x * x for x in range(n))`, `list(...)`, `any(...)`, `for x in
   g(...)` over a local one). Gain: the largest left. These are exactly the
   generators that stay interpreted (too little work per yield to pay a
   native resumption): gen_sum x23 and gen_light x38 against their pairs; a
   fused loop is the pair. Cost: high. An escape analysis of the generator
   object (made, iterated, dropped in one frame; never stored, never
   `gi_frame`, never `locals()`), then the generator's body inlined at the
   consumer's FOR step (each `yield v` the consumer's body with v; its
   return the consumer's exit), in the HIR or in the region builder (where a
   callee is spliced today). Risk: medium-high. What CPython guarantees on
   the way out: a consumer that breaks early closes the generator (its
   `finally` runs then); an exception inside the generator's body has the
   generator's frame in the traceback; `StopIteration` inside it becomes a
   RuntimeError. Each needs a resume state that rebuilds a real generator
   object at the exit. Recommended first, for genexprs into builtins, whose
   consumer is C and never breaks.

2. Let the HIR optimizer see functions with handlers
   (`PyHirSsa__has_opaque_control`, hir_ssa.c, gives up on the whole
   function). Gain: none with the JIT (measured afterwards: every function
   treated as one with handlers gives the suite the same instructions), only
   without it, where the HIR's scalar replacement is worth x5-14 on a loop
   that builds a list, a tuple or an object, and 0-8% on numeric loops. Cost: medium. hir_dominance.c already models the
   exception arcs (PY_HIR_ARC_EXCEPTION, HANDLER_ENTRY); the SSA builder would
   need phis at each handler's entry with an input from every protected
   point, and every pass a review (a store a handler reads is not dead; no
   code moves across an instruction that may raise when the handler sees the
   difference). Risk: medium-high: the interpreter runs HIR-rewritten code
   directly, so a wrong rewrite breaks interpreted code too, not just native
   code.

3. Compile the except bodies. Gain: small. A loop that raises on every trip
   (try_raise_all, x210) pays the exception itself, about 120 ns, in native
   code as in the interpreter: making the exception object and its
   traceback entry; leaving and re-entering native code is about 5 ns of it.
   Cost: high. Raising in native code (the object, the traceback, the frame's
   entries made eagerly, since a handling entry holds the exception and
   cannot be rebuilt at an exit), HANDLE_EXCEPTION, EXCEPTION_MATCH and the
   END_TRY that drops it natively, `__context__` and `sys.exc_info()` while it
   runs. Risk: high. Not worth it before 1.

A cheaper item than any of them: `with` in hot loops (with_body x4 against
its pair, the two calls from C each trip): a region plan for
`__enter__`/`__exit__` as for a method call, from the manager's type in the
compiling frame, guarded by that type and its version. Medium cost, low
risk; it brings with_body to its pair.

## Side entries below an inner header; range() of any int; a range loop's indexes checked on the way in; one exit test a trip (2026-12-29)

### Wrong results after a side entry inside nested loops (since 4fb2b0e)

A region entered at a side entry inside nested loops (the interpreter jumps
into the innermost loop's header when it gets hot, or into a loop body after
a call it ran) comes round to the outer loops' headers without what came
before them on the way in. `region_enter_inner` gave an inner header phis
only for the registers its loop writes; a value the header had from its way
in (a parameter or a local read before the loop, `m` in
`for i in range(m): for j in range(i + 1, m)`, a list's item) was used
round the loop as it was, though on the side entry's path nothing had
computed it: the code read whatever the machine register held. Sums came
out wrong, `for j` loops ended at garbage, some loops never ended (a
three-level triangular loop: 423.0 for 652.5; `flat(5, 50)` 47984250 for
6000000). Since 4fb2b0e (late locals and short ranges in registers); 598d0d1
is right on these shapes. When a side entry lies inside the inner loop, a
value the header has from its way in now gets a phi there too (the side
entry's value comes round the loop); a copy or an object is read from
memory instead, or, pending, keeps the register in memory across the inner
loops (`inner_conflict`, built again).

That exposed a second fault: `region_phi_input` gave a value phi whatever
the state was. A list item carried raw (its two words) round an inner loop
reached the new int phi at the outer header as its header word (3: every
trip after the first used 3 as the item). Every value phi takes a state of
its own type now; another type is a conflict (built again, the register in
memory), never a wrong word.

`tests/jit/side_entry_inner_values.py` (three and four levels, a float and
an int accumulator, a local and a list item read before the middle loop,
the same with while loops; CPython's values): fails on every commit since 4fb2b0e that I built (4fb2b0e, 5d742e8, e36cc7e, 7e7321f, 827e9ca, 426407f, 3ab2ed6, 26321cd, 3e7658e, de88ae5) with
every TINYPY_JIT_FUEL, passes now.

### range() with ints of any size

`range()` raised `TypeError: expected 'int', got 'int'` for any argument
outside 64 bits (CPython takes any int). Compared with CPython 3.15, more
was off: a range was unhashable; `3.0 in range(5)` was False (CPython looks
for what is not an int with ==, value by value); `range(10)[2:2**40]` gave
`range(2, 0)` and `range(10)[::2**40]` a ValueError (slice parts read into
an int); `len(range(-2**63, 2**63 - 1))` gave a ValueError (the length,
2^64 - 1, read as -1) and its items were wrong; `reversed(range(-2**63,
-2**63 + 3))` lost its last value; the messages were not CPython's.

A range whose start, stop and step fit in int64 keeps them in its Range, as
before: the interpreter's FOR_RANGE, the HIR's versioned range loops and
the JIT take its RangeIterator as they did. Any other range keeps its ints
in three slots and step 0 in its Range (no range has it); its iterator is a
`longrange_iterator` (CPython's name; a type without a fixed id, registered
last), which none of the range loops take: they iterate it the generic way.
Everything a range does is written over ints of any size (intops.h): len
(OverflowError past int64, as CPython), bool (a range of 2^64 values is
true), items, slices (CPython's compute_slice), membership/index/count (ints
by arithmetic, anything else by == through the values), ==, hash ((length,
start, step) with None where they do not tell ranges apart, CPython's),
repr, reversed, start/stop/step; arguments with `__index__`. An int64 range
whose reversed iterator would stop beyond int64 takes the generic iterator.
A sequence pattern reads a range's length through len() (it had its own
computation): `match range(2**64)` raises OverflowError, as CPython.

### Indexes and slices past 32 bits

Lists, tuples, str, bytes and bytearray read an index into an int: `x[2**32]`
was `x[0]`, `x[2:2**40]` was `[]`, `x[::2**32]` raised `slice step cannot
be zero`, `list.insert(2**32, v)` inserted at the front; pop, del, item
stores and `list.index`'s start the same. `tinypy__normalize_index` takes
an int64 now and its callers keep one; `tinypy__parse_int_slice` reads the
parts as int64 (a bigint by its sign: beyond every length) before clipping
to the length, and clamps the step to the length (any longer step selects
one item, as that one does; the slice loops adding it stay within int). A
bigint index of a list, tuple, str or bytes raises CPython's `IndexError:
cannot fit 'int' into an index-sized integer`.

### x[j + c] checked on the way into its loop

ITEM_ADDR checked every index against the list's length, a branch a trip.
`jit_opt_loop_bounds` (after LICM in each round) finds `x[j + c]` (c a
constant, or an int the loop does not change, added or subtracted) in a
range loop: the header leaves when the count phi is zero and every way back
takes it one lower, j's phi goes up by the range's step on every way back
(the range's advance), and the list's data and length are the same round the
loop (LICM read them on the way in, which it does only when the loop cannot
change them; nothing in the loop calls or writes the heap). Every index the
loop forms then lies between the first, `j0 + c`, and the last,
`j0 + (count0 - 1) * step0 + c` (modulo 2^64: the range's last value is an
int64, a sum beyond the ints lands far from every length), so ITEM_BOUNDS
checks both on each edge into the loop (unsigned: a negative index fails as
one past the end does; an empty range passes) and the ITEM_ADDRs keep only
their address (JIT_IMM_ITEM_INDEX_PROVEN). Placed when the accesses run more
often than the edges in (blocks outside every cycle count once). A literal
step of 1 or -1 on the edge (an inner `range(a, b)`, `range(a, b, -1)`) has
a cheaper check: `first <= length && count <= length - first` (or `first <
length && count <= first + 1`), two compares and no multiplication; an empty
range whose first index is out fails it, which is harmless (no trip indexes
anything; the interpreter runs none). nbody's inner loop runs 2 trips on
average: the general check (ten instructions) cost it 2 % of instructions,
the cheaper one 0.7 %.

A failed check leaves as LICM's hoisted guards do (from the region's entry
when nothing was written on the way, else through the edge's own state): the
interpreter takes the loop from its header and raises the IndexError on the
trip that makes it, with that trip's state. It also marks the running code
(TinyJitCode::bounds_due, written by the machine code through
`run->compiled`, with reprofile_due and no direct entry), and the next entry
compiles it again without these checks (bounds_off, kept by every later
compilation of the code): a loop that formed a negative index, or that
breaks out before an index past the end, is checked on every trip from then
on, as before.

### One exit test a trip

An inner range loop tested its count twice a trip: the header's
`count != 0`, and the test on the way back that sends the last trip through
the block that writes the loop's variable. `jit_opt_thread_headers` (after
the passes, once) sends each edge whose dominating branch has decided the
header's test straight to the successor the header would take: round the
loop to the body, the last trip to the exit. The header keeps only the ways
in. Its phis that the successor's side still reads get phis there (the
header's value on the way in, the edge's on the way round) and those reads
take them: instructions, phi operands, resume states (copied when a state
is also read where the header's value stays). Only a header that holds its
phis, constants and the test, and a successor with no other way in; a read
the new phi would not dominate leaves the edge as it was.

| per trip of Av's inner loop | before | bounds on the way in | one exit test | LuaJIT |
|---|---|---|---|---|
| instructions | 28.6 | 26.6 | 25.7 | ~24 |
| cycles | 3.57 | 3.34 | 3.24 | 3.7 |
| branches | 6 | 5 | 4 | 6 |

| min of 9 | de88ae5 | now | LuaJIT |
|---|---|---|---|
| competitive/spectral-norm.py | 40.7 ms | 37.2 ms | 37.7 ms |
| competitive/nbody.py | 27.3 ms | 27.8 ms | |
| competitive/primes.py | 207.2 ms | 203.5 ms | |

The benchmark suite's geomean is 0.9998; the rows that moved up (recursive,
descriptors, vec, loop_1, simple) have the same instructions and measure
level again.

Tests: `tests/291_range.py` (ranges beyond int64 and across its ends, len,
bool, items, slices with parts of any size, membership by value, ==, hash,
patterns, hot loops over both kinds; indexes and slices past 32 bits of
every sequence), `tests/jit/loop_item_bounds.py` (each case in code of its
own, hot first: past the end, the first index out, empty ranges, negative
indexes, steps down, larger steps, near the ends of int64, a count above
INT64_MAX, added and subtracted ints, constants on both sides, a shorter
list, a list that shrinks or is replaced in the loop, Av's shape),
`tests/jit/loop_exit_test.py` (values after the loop, its variable, zero
trips, break and continue, resumes half way with the trips before them
counted once, inner loops under outer ones, swaps).

Mutants, each failing a test: the general check without its first-index or
last-index compare, with signed compares, with the step not multiplied; the
step-1 check without its first compare, signed, one too loose; the step -1
check without its first compare, one too loose; a subtracted constant or
int taken as added; the side entries' phis taken away; the phi input's type
check taken away; the threaded phis' operands in the wrong order; the known
outcome inverted. Not observable: the empty-range shortcut of the general
check (an empty range failing the check runs no trip in the interpreter; it
costs a compilation); resume states left with the header's values (the
allocator gives the old phi and the new one the same register in these
loops); the header's latch operands left as they were (only an invariant
phi has one, and its value is the same).

nbody: the exit test makes it 1.8-2.2 % slower in cycles with fewer
instructions, its machine code the same but for float register numbers and
the jump that skips the header; the same with either edge threaded alone,
with the JIT's code shifted by 0..12 NOPs, with three link orders and with
the heap shifted before its objects. Not alignment nor layout, then; most
likely the branch predictor (its inner loops run 4, 3, 2, 1, 0 trips), but
not found. A triangular loop with the same trip pattern is 10 % faster with
it, short constant loops 20-25 %.

Found, not changed: the multi-entry LICM keeps a list's data and length in
an inner loop that stores into another list (so no entry check there); a
function made by `exec` has no module globals, so an inner `range()` of
it is not the region's own (no count phi); `<` between ranges raises
TinyPy's generic message (`unsupported operand type(s) for '<'`), not
CPython's `'<' not supported between instances of 'range' and 'range'`.

## spectral-norm: invariant reads out of inner loops, an outer int bounded once (2026-12-29)

`competitive/spectral-norm.py` ran 1.7x LuaJIT's time. Its inner loops (Av,
Atv: `a = a + x[j] * A(i, j)`, A inlined, both loops in one region) were
bound by branches, not instructions: 12 a trip at two a cycle is the 6.0
cycles measured (a build with one branch less: 0.5 cycles less). LuaJIT's
trip has 6.

| per trip of the inner loop | before | now | LuaJIT |
|---|---|---|---|
| instructions | 45.6 | 28.6 | ~24 |
| cycles | 5.97 | 3.59 | 3.7 |
| branches | 12 | 6 | 6 |
| competitive/spectral-norm.py | 66.0 ms | 42.6 ms | 37.7 ms |

The benchmark suite's geomean is 0.987 (vec 0.75, negation_int 0.79); the
rows that moved up have the same instructions (layout).

**A loop is every way back to its header** (`licm_loop_members`,
`licm_first_latch`). The range loop whose last trip writes its variable on
the way to the exit test has two back edges; the natural loop of one alone
took the other for a way in with no state for a guard to leave through, and
nothing left the loop: the list's storage kind, data and length were read
on every trip. They are read on the loop's way in now (ITEM_DATA, ITEM_LENGTH,
as LICM already allowed). The outer loop stays a memory iterator (its
range in registers is off with side entries, `region_range_fits`'s measured
policy), which is why the inner loop has two entries (the side entry at
pc 17, the outer loop's body).

**A frame register's guard leaves the loop** when the loop leaves that
register alone: no STORE_REG or item store into it (`regs`), no other runtime
write, no call (`licm_guarded_candidate`, GUARDED_REG). The outer loop's
variable `i`, read with its type check on every trip, is read once per entry.

**An int read once per entry is bounded once** (JIT_OP_INT_BOUND, placed by
`ranges_bound_invariants` in jit_opt_integer_ranges): exits unless the value
is in [-2^k, 2^k); its result has that interval, so `i + j - 1` and
`ij * (ij - 1)` with `j` a bounded range's value cannot overflow and lose
their four checks. Candidates are GUARDED_REG ints of unknown size feeding
checked arithmetic of a block that runs more often (a block outside every
cycle runs once per entry: a side entry's blocks carry the frequency of the
loop they enter); placed when the checks removed outweigh the bounds; k is
the widest of 24, 27, 30 that removes as many as 24 (when 24 does not pay,
none does: one trial). A bound leaves as its read would (the read's resume
state, or none from its pc). The range's advance keeps what it is once the
first round has made it INT_WRAPS (`JIT_AUX_RANGE_ADVANCE`): the second
round, after LICM, could no longer bound the range's values otherwise.

Costs: the search runs where a checked operation is fed by such a read and
mostly finds nothing: +0.15 % instructions on string_build (compilation,
no bound placed). nbody: 0.5 % slower with 1.5 M instructions less, its hot
loop identical (276 bytes) and moved from 32 to 56 mod 64 when `main`'s code
shrank by 244 bytes (JIT code layout).

Tests: `tests/jit/licm_loop_variables.py` (an outer variable read by an inner
loop: a `continue`, its type changing between entries, a zero-trip inner
loop, rebound inside, a growing list, exec, an attribute written on the way
to one back edge), `tests/jit/loop_int_bounds.py` (around the bound, past it,
products that need 64 bits or a bigint, i + j overflowing, negatives, in and
out of the bound call after call; spectral's A, bit for bit). Mutants: a
guard hoisted though its register is written, a bound without its check, a
bound eight times too wide: each fails a test.

Found, not changed: `range()` with ends outside 64 bits raises `TypeError:
expected 'int', got 'int'` (CPython takes any int).

Left for later (one branch each): the bounds check of `x[j]` (its first and
last index checked on the way in), the loop's two exit tests, the poll,
the division's zero check (needs float ranges); and `float(i)` out of a
loop with several entries (an invariant phi of the entries for
`licm_scc_hoist`).

## A construction's constants as immediates; -x and +x in the interpreter (2026-12-29)

### Constant arguments of a construction in a fast body

`Node(1, None, None)` in a fast body wrote each constant to its slot of the
window (the construction read its arguments from memory), then copied the
slots into the object, and stored the plan's own constants (`self.hash =
None`) word by word: 28 instructions for the leaf of `make`. A scalar
constant (int, float, bool, None) now stays a constant of the frame
(`InlineConstructFacts::arg_is_constant`): the construction writes it into
the object as immediates; a check after the body's first effect resumes the
interpreter, whose stub writes every constant of the frame to its slot
first, as it always did; a check before declines, and the caller makes the
call with its own arguments. Only scalars, as the plan's own constants:
nothing in the code is a reference for the collector to keep or move; a
`str` argument still gets its slot. The known words of the object (these,
the plan's constants, the nil padding) are written after the copies,
grouped by value, each loaded once: the leaf is 12 instructions (4 loads, 8
stores).

The slots the constants no longer get hold what they held: the entry fills
the window with zeros, every write to it is a value, and after the call the
inliner marks those registers unknown (a resume writes an unknown register
as nil), as before.

| | before | now |
|---|---|---|
| competitive/merkletrees.py | 413 ms | 404 ms |
| the same, instructions | 8950 M | 8790 M |

`tests/jit/fast_construct_constants.py`: each leaf calls a function and then
constructs from constants of every scalar kind (and a str), so a check that
fails there resumes the interpreter, which makes the call from the slots:
`__init__` replaced half way, the class's instances sized again (another
instance with more attributes), a field whose node knew floats given an int
constant. A build whose resume stubs lose the constants crashes on it.

Found on the way, not changed: a fast body compiled before its class's
`__init__` has code keeps that construction an ordinary call for good
(`make_a: fast body: it leaves at pc=19 (a class that is not constructed in
line)`); nothing compiles it again when `__init__` gets its plan. The test
makes each `__init__` hot first. Also: after the construction the result is
stored to its slot and copied to slot 0 for the return (4 instructions that
a direct store would spare).

### -x in the interpreter

NEG called `tinypy_callmagic(__neg__)` for every operand: about 120
instructions per `-x`. An exact int (but INT64_MIN, whose negation needs a
bigint: `int.__neg__` makes it) and an exact float (`-x`, not `0.0 - x`:
`-(0.0)` is `-0.0`) are now negated in line, while `VM::reg_numeric_unary`
says int's and float's `__neg__` and `__pos__` are the C ones. TinyPy lets a
program replace them and `tests/jit/numeric_negation.py` asserts the
replacement is called (the JIT checks the same at compilation), so the
handler reads that byte, which `RegVM__refresh_versioned` recomputes when
the int or float namespace changes, as `reg_versioned`. Everything else
(bool, which is no int here; instances; a replaced method) goes to the cold
handler `neg_slow`.

| no JIT | before | now |
|---|---|---|
| 5 000 000 `x = -x`, int | 35.0 ms, 991 M instructions | 14.1 ms, 391 M |
| the same, float | 34.7 ms, 966 M instructions | 13.6 ms, 376 M |
| benchmarks/negation_int.py | 41.7 ms | 18.7 ms |
| benchmarks/negation_float.py | 47.1 ms | 25.5 ms |

INVERT already inverted an exact int in line (`~x` cannot overflow); it
does not consult a replaced `int.__invert__`, like binary arithmetic.

### +x

A SyntaxError until now (`+` had no prefix rule). `+` parses as `-` does;
`+5` folds to the number. New source opcode `OP_UNARY_POSITIVE` and
register opcode `RBC_POS`, both appended (no other opcode moves: `.pyc`
files keep their meaning), and the magic name `__pos__`, appended too. Every
table that describes operands knows POS (reads B, writes A): HIR flow,
lowering (both), the verifier, the register allocator, the escape analysis,
memoization, the JIT's read/write tables; the JIT calls it through
`reg_jit_simple`. `int.__pos__`, `float.__pos__` and cmath's
`complex.__pos__` exist now. In the interpreter POS is served by the NEG
handler (`op == RBC_NEG ? -x : x`, two instructions more for NEG): a
handler of its own lands where the opcode order puts it, before the cold
handlers and the replicas, and moving those by its 192 bytes made
`numeric_redundancy` (no JIT, which runs no NEG) 7 % slower with the same
instructions, over eight link orders.

Parity fixes on the way:

- `-x`, `+x`, `~x` of a type without the method: CPython's TypeError (`bad
  operand type for unary -: 'str'`), was AttributeError
  (`tinypy_unary_op`, used by the handlers and the JIT's helper).
- `-'abc'` compiled to `'abc'`: the constant fold dropped the minus of a
  literal that is not a number.
- `- -3` compiled to `-3`: the fold set the literal's sign instead of
  flipping it.

Rows that moved with equal instructions (fib, primes, recursive with the
JIT) are level over eight link orders of both builds.

### Build options

`build/tinypy.build.ts` has `--dispatch tailcall|threaded|switch` (the
register VM's dispatch, perf.h; by default the fastest the compiler supports)
and `--asserts` (TinyPy's `assert()`s kept in an optimized build), each in its
own build directory (`build-mimalloc-jit-switch-asserts`, ...), so that
Clank tracks the variants' dependencies like any build. The validation's
checking build is `--release --dispatch switch --asserts`: the dispatch of
GCC and MSVC builds, which CI (Clang everywhere, so tail calls) does not run.

Elsewhere: the benchmark suite with the JIT, geomean 0.999; without it,
0.969 (1.001 without the two negation rows). Tests: `tests/012_unary_ops.py`
(cold and hot: INT64_MIN, 0.0, -0.0, nan, bigints, complex, literals and
precedence, eval/exec, a module compiled to `.pyc`, classes with and without
the methods, methods given and taken away, replaced builtin methods, bool,
and an int subclass where the runtime has them).

Found, not changed: `int` and `float` cannot be subclassed (`type 'int' is
not an acceptable base type`); a builtin type's methods can be reassigned
(CPython: TypeError; TinyPy's dialect, tested); the builtin `complex` is a
function that imports cmath (`isinstance(1j, complex)` raises TypeError,
`type(1j) is complex` is False).

## Constructions in fast bodies: the version for the plan, the entry for the VM (2026-12-29)

`emit_inline_construct_body` checked, at every object a fast body made,
everything the baseline checks: that `__init__`'s RegCode still had code,
its serial, `constructor_version == run->type_version`, the shape, the
plan's type, the arena's sizing, tracing, the recursion depth, the watchdog,
and the type of each argument stored into a typed field. A fast body knows
most of that already. It now passes what it knows
(`InlineConstructFacts`), and the baseline and the regions pass nothing and
keep every check, so nothing of theirs depends on the version as an
immediate.

| | before | now |
|---|---|---|
| competitive/merkletrees.py | 418 ms | 404 ms |
| the same, instructions | 9310 M | 8925 M |
| two subclasses of one `__init__`, built in turn (`amake`) | 349 ms | 234 ms |

Elsewhere nothing moves: the benchmark suite's geomean is 0.998 and the
competitive rows other than merkletrees are level. `dumps_loads_json`
came out 3.8 % slower in one build with equal instructions (4749.6 M);
over eight link orders of both builds the
bands are 733-767 M cycles before and 725-754 M now, a layout effect of
the C code the parity fixes below moved.

**The plan, by the version.** In a fast body the five plan checks are
`inline_version_guard()`, which emits nothing where the version was checked
on the path already. That is enough because:

- everything the plan was validated against (`JitEa__object_valid`) moves
  `type_version`: `__init__` and `__new__` as the MRO resolves them, attribute
  hooks, `__del__`, a data descriptor of a field's name, whether a class
  variable is one. Every write to a class namespace goes through
  `py_setdict` / `py_deldict` (`tinypy_type_namespace_changed`); `__bases__`
  cannot be assigned; an object's type cannot change (`__class__ =` only
  records the value);
- the plan is a function of `__init__`'s register code, constants and names
  (`JitEa__analyze_init`, no profile), and that RegCode is built once and
  lives with its FuncDecl (freed in `FuncDecl__dtor` only), which the code
  holds. Compiling `__init__` again gives the same plan, or none if
  quickening rewrote an instruction into a form the analysis does not read,
  which means the same;
- nothing reads `__init__`'s TinyJitCode when the construction runs: the
  shape and the field nodes belong to the class's arena (freed with the VM;
  transitions are memoized, so one path gives one Shape), and the constants
  are scalars (`scalar_constant`: `!is_ptr`) written as immediates.

When the plan was validated at another version than the body's (it would
have moved during the compilation), the old checks are emitted. The arena's
sizing stays (`max_slot_count` moves without the version), and so do the
field nodes. `InlineConstruct` now carries the shape and the version it was
planned with: classes that inherit one `__init__` share its plan, which
`construct_plan` revalidates for each in turn, so the shape read from the
plan's code could be another class's by the time it was used. That sharing
is also why alternating subclasses were slow: each validation for one class
made the other's in-line construction fail, the body resumed in the
interpreter and was withdrawn after 64 activations. Now each site has its
own baked shape and the version check (349 to 234 ms).

**The VM, by the entry.** Tracing, the recursion depth and the watchdog are
what the body's entry checked until the body makes a call
(`TinyInlineEnv::vm_checked`: set at the entry and after a construction's
own checks, cleared where `version_checked` is, after a call and at the
header of a loop that calls). A construction is a call of `__init__` and
needs one level more than the body: a body that allocates asks for it at
its entry (`max_recursion_depth - 1`), so at the last level the call is
declined and the ordinary one raises the RecursionError where an `__init__`
that is called would. In `make`, the leaf (`Node(1, None, None)`) has no
VM checks; the inner node, after two calls, keeps them.

**The arguments, by their known type.** Where the body knows an argument's
type (`iv_static_type`), it is settled when compiling: the same type as the
field's node needs nothing, ever, since a node only goes from a type to
`TINYPY_FIELD_ANY` and a value of that type is right for both; another type
is right only once the node has given up, so the body reads the node and
takes the slow path otherwise, which stores the value, makes the node give
up and moves the arena's `field_epoch` as any store does. The case is
reachable: `abs(x)` of an `x` of unknown type expands an int path and a
float path, and on the second the body knows a float while the node, after
ints only, says int.

What `make` still does per object, besides the allocation: the class's
identity (the global read through its cell, then stored to the window and
compared), the version (3 instructions), the arena's sizing (5), the
arguments copied to their window slots and from there into the object (the
constants of `Node(1, None, None)` too: 12 instructions that could be
immediates), and the bump allocation's counters.

Parity fixes found writing the tests (CPython's behaviour; none was the
JIT's):

- `__new__` written as a static method, in the class body (`@staticmethod`)
  or given to the class later (`C.__new__ = staticmethod(f)`): the class
  could not be called (`'staticmethod' object is not callable`), nor
  `C.__new__(C)`. `tinypy_tpresolvemagics` and `tinypy_loadmethod` unwrap it.
- `super(C, cls)` with a class as second argument (in a `__new__` or a
  classmethod) was a TypeError; it binds to the class, with CPython's error
  message when it is neither an instance nor a subtype.
- A bound method's `__name__`, `__qualname__` and `__doc__` are its
  function's; `staticmethod` and `classmethod` have `__func__`. (A method's
  `__qualname__` is still its bare name: functions do not record their
  class yet.)

Tests: `tests/jit/fast_constructs.py` (sections 1 to 4 are CPython's results,
the body run there once): `__init__` replaced by one that is not a plan and
by another plan, a property given to a field's name, `__new__` given to the
class, each at the first, a middle and the last leaf of the recursion, with
one class and one recursion per case (a function whose classes change is
compiled again only `TINYJIT_STALE_RECOMPILES` times, so cases that shared
one would stop testing the body); the recursion limit met at a construction
before any call and after one, at two limits, against an `__init__` that is
called; a field that gets a float or a str half way, read by a loop that
reads it as typed, and the `abs()` case; two and three classes that inherit
one `__init__`, one of them made elsewhere in between, the base's `__init__`
replaced and restored; tracing switched on half way (the line profiler counts
every `__init__` from then on). Each was checked against a build without the
check it covers (no version guard, no extra level at the entry, the VM
state kept across calls, every known type taken as the node's): all four
fail. `tests/410_class_ex.py` has the parity cases.

## Calls without a frame, from every caller (2026-12-28)

The round below gave a function that calls itself a fast body: its code
expanded once as a frameless routine. This one takes the restriction away.
A call builds a `py_Frame` now only when the callee has no fast body, and a
function has none only when its hot path does something the inliner cannot
expand.

| | before | now |
|---|---|---|
| a function no site inlines, called in a loop (per call) | 10.9 ns | 7.9 ns |
| an evaluator of three methods that call each other | 22.3 ms | 11.4 ms |
| a tree walk over lists of children (`for k in self.kids: n += k.size()`) | 45.2 ms | 22.7 ms |
| queues of linked packets (methods that write, then call) | 404 ms | 178 ms |
| a call site that sees three classes | 138 ms | 105 ms |
| small functions, one with too many branches to inline | 244 ms | 222 ms |
| competitive/merkletrees.py | 426 ms | 421 ms |

The suite: geomean 1.0013 over 44 (the rows that moved have the same
instruction counts); the competitive scripts unchanged (binarytrees, whose
time is ordinary direct calls, is the one to watch: see the last paragraph).

**Which functions get one** (`compile_fast_body`). One that calls itself, as
before, and one that somebody calls without inlining it
(`RegCode::jit_fast_wanted`): a call site of compiled code
(`emit_direct_call` asks while it is compiled), another fast body, C code
that has called it 32 times (`native_call_from`). The body is built with the
function or, when the function was compiled first, the moment it is asked for
(`fast_body_on_demand`; what its checks bake is recorded on that code, not on
the one being compiled). A function inlined wherever it is called still gets
none.

**What the inliner cannot expand no longer refuses the function.** The dry
run is repeated with what it learned:

- *A callee it could not expand in place* (it calls back, it is too large, a
  check of its own would come after a write) becomes a call of that callee's
  own fast body (`TinyInlineCtx::called`, `inline_fast_call` with a callee).
  The code finds the body through the callee's declaration when the call is
  made (`decl->regcode->jit_code->fast_entry`: the callee may be compiled
  again, or not yet), holds it while it runs (`active`) and falls back to the
  ordinary call from C on the same window (`tinyjit_fast_callout`) when there
  is none or it declines. Functions that call each other get their bodies in
  one go (`tinyjit_fast_building`: a body being built counts as on its way).
- *An instruction it cannot expand at all* (an opcode without an inline form,
  a site whose cache was never filled, a branch too deep) becomes a place
  where the body leaves (`leaves_at`): a check that always fails. Before
  anything was written the call is declined; after, the interpreter goes on
  from there on a frame built over the window. A `raise` on an error path, or
  a branch that had never run when the function was compiled, costs nothing
  until it is taken.
- *A loop that calls a fast body* is entered as one
  (`TinyInlineLoop::calls`): at its header and at every jump back each
  register is in its own slot of the window, where a call leaves it and the
  collector finds it; registers the loop writes may come round as another
  type, so nothing is assumed of them. An iterator over a list or a tuple is
  its sequence in the iterator's slot and its position in the native frame;
  a range iterator is three words there. A resume stub hands those words to
  `tinyjit_fast_resume`, which makes the iterator objects the interpreter
  expects (the code inlined calls already had: `resume_objects_make`).
- *A read that a pending write might alias* (`p.link` after `self.link = x`)
  used to refuse the body; the outermost frame performs its pending writes
  and reads the heap (`inline_begin_effects`).

**Who calls one.** A call site of compiled code, before it builds anything
(the attempt is out of line: a callee without a fast body falls straight
into the sequence it always had); a fast body; and C: `native_call_from`,
the entry of calls from sites that see several callees and of `py_call`
(sort keys, `__lt__`, `__eq__`, `__hash__`, `map`). C callers that have no
run share one (`TinyJitContext::c_run`: a body reads the VM and the type
version from it).

**When it does not pay.** A body that the interpreter keeps finishing is
withdrawn after 64 such activations, each forgiven by 128 calls from other
code (the store that ends a call counts it: `active` and `fast_calls` are the
two halves of one word); one that declines more than half of its calls,
looked at every 256 declines, likewise. The first withdrawal builds it again
at once: the sites it left at have run in the interpreter meanwhile and
their caches say what they see (`fast_withdraw`; the old code stays until
the function's code is released, since the activation asking is running it).
`<function>: a fast body withdrawn` in the trace says which.

**What a frameless activation is not** is unchanged: a frame in the chain
while it runs natively. It can now be under any Python function, not only
under itself. Tracebacks get its line as before (`tinyjit_fast_error`);
tracing makes every entry decline; `super()`, `locals()`, star arguments,
`try` and generators are instructions a body leaves at, so the interpreter
runs them on a real frame. The debugger's frame list is the one thing that
walks the chain and would miss such a caller.

Test knobs, both used over the whole suite: `TINYPY_JIT_FAST_STRESS=n`
(every n-th return of a call a body made leaves it, every (n+1)-th entry and
every third ordinary call from a body declines) and `TINYPY_JIT_FAST_LEAVE=n`
(every body leaves at each instruction whose pc is n-1 modulo n: the
interpreter takes over from every state a body can be in, loops and
iterators included). `TINYPY_JIT_NOFAST=1` turns fast bodies off.

**What still builds a frame**, and what it would take:

- A callee whose hot path the inliner cannot expand: tuples built or
  unpacked (`return a, b`, `lo, hi = f()`; `check_tree` of binarytrees), a
  receiver that is one of several classes at a `LOAD_METHOD` (the visitor of
  the corpus is 1.7x CPython and no more: its time is method lookups in C,
  not frames), a construction inside a loop, nested loops, more than 128
  instructions. Each is a piece of the inliner.
- Everything else, generally: the baseline's direct call. Measured by taking
  the frame's stores out of that sequence (not a thing to ship: nothing may
  then look at the frame): 26 of its 185 instructions and 12% of the time of
  a loop that does nothing but call. A frame built only when something looks
  at it would have to be asked for wherever C reads `vm->top_frame`; the run
  (`TinyJitRun`, 20 stores) and the checks stay either way.

One measurement to keep: where the attempt sits in a direct call site is
worth 2% of binarytrees with the same instruction count. With the attempt
in line, between the window and the frame, twelve layouts of dead padding
put the run between 93.0 and 96.1 million cycles, against 92.2 to 95.0
before; out of line (the ordinary call falls straight through, as it did
before fast bodies existed) it is 92.4 to 95.2 against 91.5 to 95.1.
Instruction counts do not settle such a row, and neither does one build: two
builds of the same sources differ by 1% on a script of this kind, and a pure
C row (dumps_loads_pkl) moved between 468 and 488 million cycles over
fourteen builds of this round. A sweep of paddings, or several builds, does.

Tests: `tests/jit/fast_calls.py` (the body run on CPython once, its results
in the file): a function no site inlines, with integers that leave the word,
floats and a TypeError; methods that call each other, one replaced half way;
plain functions that call each other, the global rebound, the recursion
limit; loops over a list, a tuple, a range and a `while` that call, the list
changed by the callee, a total that changes type, a child of another class;
an exception through activations of three functions; functions called from
C; a site that sees three classes; a branch that had never run; `super()`,
`locals()`, star arguments, a generator; collections under suspended
activations with iterators.

## Fast bodies: calls without a frame for functions that call themselves (2026-12-27)

`competitive/merkletrees.py` took 890 ms against V8's 160. `cal_hash` was 55%
of it and `make` 33%, and what they do is call themselves: 15 million calls
each. A call between compiled functions (`emit_direct_call`) is about 170
instructions before the callee's first: the checks an entry makes, the
callee's registers written and set to nil on the value stack, a `py_Frame`
(22 stores) and a `TinyJitRun` (20) built in the caller's native frame, and
the way back. The callee's own code is the baseline's, 30 instructions an
attribute read through the shared caches. The inliner makes much better code
for a small callee, in registers and without a frame, but only at the call
site and never for a function that calls itself.

**A fast body** (`compile_fast_body`, jit/native.c) is the function's code
expanded by the inliner once, out of line, as a routine:

    status = fast(window, run)

`window` is where the callee's registers would be. The caller writes the
function, a nil and the arguments at `[-2]`, `[-1]`, `[0...]`, as any call
lays them out, and nothing else: no frame, no run of its own (`run` is the
caller's, read for the VM and the type version), none of the checks. The
routine counts the call (`recursion_depth`), checks the native and the value
stack, sets the registers that are not arguments to nil and runs the body
as the inliner emits it: values in scratch registers and a scratch area,
attributes through shape guards with the constants in the code, methods
resolved through the class at compile time. The status is a value (in the
window's first register), None, an error, or "declined".

What the inliner had to learn for it:

- **A call of the function itself is a call of the routine**
  (`inline_fast_call`): the callee's window goes right above this frame's
  registers. Pending heap writes are performed first, and every register
  goes to its own slot of the window (`inline_fast_homes`): the window is on
  the value stack and valid as a whole, so a collection during the callee
  marks and moves what this frame holds, and from there each register is
  that boxed value (what was known of its type stays known; shapes, cached
  field reads and the type-version check do not).
- **A failed check after something was written or called** cannot run the
  original call again. Its stub stores the frame's registers in the window
  (`fast_store_registers`, a parallel move: a register may be read from a
  slot that is written) and `tinyjit_fast_resume` builds the frame over the
  window and lets the interpreter finish the activation; the routine returns
  what that returns. The callers are not touched, frameless ones included.
  Before any effect a failed check declines (`TINYJIT_FAST_DECLINED`): a
  compiled caller makes the ordinary call below the attempt, a fast caller
  resumes itself at the CALL (its call registers read back from the callee's
  window).
- **Checks inside a nested inlined callee** (`get_hash` inside `cal_hash`)
  used to be refused after a write; in a fast body they resume the outermost
  frame at its CALL, while the nested callee has done nothing that cannot be
  done twice (`TinyInlineEnv::nested_effects`).
- **An exception coming back from a call of itself** leaves the frame after
  adding its line to the traceback (`tinyjit_fast_error`, a frame on the C
  stack for `RegVM__slow_error`).
- **Module globals** are read through the code's cells as in any inlined
  callee, the namespace checked against the frame's own function (two slots
  below the window) instead of the caller's run (`inline_globals_guard`).
- **`Class(args)`** from the plan of its `__init__` (`inline_fast_construct`,
  the baseline's `emit_inline_construct_body` on the window). A full
  allocation block calls the allocator in place (`tinyjit_new_instance`)
  where the baseline takes its slow path: one in 300 constructions would
  otherwise leave the body. A body that allocates declines at its entry when
  a collection is due: its caller resumes in the interpreter, whose call has
  the safepoint (one activation a collection; not counted against the body).
- **Truth of an instance** by its type's `always_true` fact (it was a failed
  check for anything but int, bool and None), and **the write barrier only
  for references** (`inline_write_barrier`): an int stored into an old node
  was logged like a reference, the remembered set overflowed and every next
  collection was a major one (76 majors instead of 5 in merkletrees, +30%
  on a deeper tree, before this was found). Both are for every inlined
  callee, not only fast bodies.

`emit_direct_call` tries the callee's `TinyJitCode::fast_entry` after its
own checks and after writing the window, before the nils, the frame and the
run. `active` is held around it as around any direct call. A call site of a
function without a fast body pays the test: a load and a branch (0.15% of
the instructions of a loop that does nothing but call; no time on any row).
The routine's native frame is what the dry run says the body needs (176
bytes a level for `cal_hash`, 208 for `make`), not the inliner's fixed
scratch area: a deep recursion has one a level.

A function gets a fast body when it calls itself and all of it can be
expanded (`TINYJIT_FAST_VISITS` instructions over `TINYJIT_FAST_DEPTH`
branches); others are inlined at their call sites or would gain little. Not
in one: loops around a call of itself or a construction, ranges and
iterators live across them, `try`, generators, closures, keyword
arguments, memoized functions. A body the interpreter keeps finishing (64 activations)
is withdrawn. `TINYPY_JIT_NOFAST=1` turns them off; `TINYPY_JIT_FAST_STRESS=n`
makes every n-th return of a call of itself leave the body and every
(n+1)-th entry decline (a test knob: the suite runs with it).

What a frameless activation still is: a call for the recursion limit and
the native stack, a line in tracebacks, a place where tracing stops the
natively running code from going deeper (entries decline while a trace
function is set). What it is not, while it runs natively: a frame in the
frame chain.

| | before | now |
|---|---|---|
| competitive/merkletrees.py | 890 ms | 430 ms |
| the same, depth 18 | 4.19 s | 2.07 s |
| `cal_hash`, per call | 33 ns | 9.7 ns |
| `make`, per call | 19 ns | 9.7 ns |

V8 runs it in 160 ms, LuaJIT in 1.57 s. The suite is unchanged (geomean
0.9986 over 44; equal instruction counts on the rows that moved).

The arguments are in memory, not in machine registers: a slot of the window
each, written by the caller and read by the callee, where the collector and
a resumed frame find them. Registers would save those two stores and loads
an argument and ask for a callee compiled by the register allocator with
maps of what lives where at each call; the frame, the run and the checks
were nine tenths of the call.

What is left in merkletrees (430 ms): the two fast bodies a third each,
the collector a third. In the bodies: the checks at each entry (23
instructions), shapes checked again after every call, three global reads
and the constructor's plan checks in `make`, field values copied through
the scratch area. No instruction of either body has more
than 6% of its samples: what is
left there is the inliner's code shape, values through memory, and wants
the register allocator. In the collector, the main thread waits on the
mark queue's mutex (`tinypy__gc_share`) for about a tenth of the run.
Next: calls of itself inside loops (`for c in
self.children: c.visit()`, which needs the loop's registers kept across
the call), tuples built and unpacked (binarytrees with the memoizer off
gets no fast body), calls between two fast bodies.

Tests: `tests/jit/fast_bodies.py`, expectations from loops with explicit
stacks (nothing in a reference calls itself): results and writes, a value of
another kind or another class half way down, exceptions from the bottom with
every line of the traceback, the recursion limit, the class or the global
changed while the recursion runs, an attribute added or deleted, sums that
leave the machine word, collections under suspended frames, constructions
across allocator blocks, a parameter assigned before a check fails, tracing
switched on half way.

## Generators: closed when dropped; resumed from C; the loop modes (2026-12-27)

Three things the round below left, and a bug in threaded dispatch.

| | before | now |
|---|---|---|
| generator expressions into `sum` / `list` | 78 ms | 57 ms |
| `next(g)` three million times | 86 ms | 72 ms |
| `for` over a generator in compiled code | 123 ms | 93 ms |
| generators feeding generators | 101 ms | 91 ms |
| `yield from` through two levels | 86 ms | 75 ms |
| switch dispatch: coro-prime-sieve N=2000 | 141 ms | 78 ms |
| switch dispatch: generators feeding generators | 203 ms | 142 ms |
| switch dispatch: `yield from` | 141 ms | 95 ms |
| threaded dispatch: coro-prime-sieve N=2000 | (a test failed) | 63 ms |

The default build's sieve is where it was (37 ms; LuaJIT 63). Suite geomean
0.9993 over 44 benchmarks against `ef63532` (the rows that moved have the
same instruction counts); in switch dispatch 0.9950.

**A generator dropped while suspended inside `try` or `with` is closed.**
The reference implementation closes a generator when it is deallocated:
GeneratorExit at the suspension point runs its `finally` blocks and exits
its context managers. Here nothing ran, ever. Now the collection that finds
such a generator unreachable closes it, through the registry `__del__` uses
(`python_finalizers`, heap.c):

- A generator registers the first time it is suspended inside a try region
  (`tinypy_generator_suspended`, called by the four places that suspend one:
  `generator_resume`, `reg_gen_leave`, the loop modes' `reg_leave` and the
  `gen_yield` handler, whose registration is out of line in `gen_yield_try`;
  `Generator::finalizable`). The test is one load of the frame's
  `exc_stack.length`.
  One that never suspends inside a try region is never registered: a
  coroutine that runs through `try`/`with` blocks without awaiting anything
  that suspends pays nothing (registering at BEGIN_TRY cost 4% on such a
  workload, 104 -> 108 ms, and was dropped).
- A registered generator that died is kept only if it has something to run:
  suspended, with an entry on its frame's `exc_stack`
  (`tinypy_generator_finalizable`, asked by `python_finalizer_due`). A
  finished or closed one is reclaimed by the same collection, as before.
- After the sweep, `tinypy_generator_finalize` throws GeneratorExit into it,
  as `close()` does, for generators, coroutines and async generators alike.
  One that answers with another value ("generator ignored GeneratorExit";
  the message now names the kind, as CPython's does) or whose cleanup raises
  has nobody to tell: `Exception ignored while closing generator <...>:` and
  the traceback are printed.
- Several found dead together are closed last suspended first
  (`Generator::stamp` from `VM::suspend_clock`, written at each suspension
  inside a try region; `call_python_finalizers` sorts them, before the
  `__del__` instances). A generator suspends after the ones it consumes
  have, so the consumer is closed before its sources and its cleanup finds
  them as it left them (`finally: rest = list(source)` works).
- VM shutdown closes the ones still suspended, in the same order, with the
  `__del__` snapshot.

What remains different is what reference counting decides and a tracing
collector cannot know:

- It happens at a collection, not at the `del` or the `break`: `for x in
  g(): break` leaves the generator suspended until one. PyPy has the same
  rule.
- A source that is only a temporary of a loop inside the consumer's `try`
  (`try: for v in source(): yield v` ... `finally:`) is released by CPython
  while the exception unwinds, so its cleanup runs before the consumer's
  `finally`; here after it. With the source in a variable or a parameter the
  order is the same in both.
- A frame's dead registers are roots like its live ones, and a callee that
  was laid over them may have left the generator there: it then lives until
  that register is written again. The tests collect through a helper called
  with sixteen arguments, which overwrites the caller's dead registers
  first.

`tests/538_generator_finalization.py` (expectations taken from CPython after
a collection): plain `finally`, nested `try`/`with` order, `except
GeneratorExit` that re-raises or returns, `yield from` (inner before outer),
a generator suspended inside a handler, coroutines awaiting coroutines, an
`async for` consumer and its source, a consumer suspended before its source
existed whose cleanup reads the source, 300 at once, one held only by
garbage, cleanup that allocates, collections inside six nested generators, a
cleanup that revives its own referents. The cases that print are in
`tests/717_python_finalizer_errors.py` (already kept out of PGO training).

**Resumed from C without a run of the interpreter.** `next()`, `sum()`,
`list()`, `all()`, the JIT's FOR_GENERATOR helper and everything else that
steps a generator from C went through `generator_resume` ->
`RegVM__resume_generator` -> `reg_run`: 70% of the samples of
`sum(x * x for x in range(n))` were that set-up, not the generator's body.
`RegVM__resume_generator_direct` (tail-call dispatch) enters the frame the
way an instruction of an interpreted frame does (`reg_gen_enter`), with a
six-field `RegExec` on the C stack for the activation and two handlers
(`reg_h_resumed_value`, `reg_h_resumed_back`) standing for the resumer's:
they end the handler chain, which returns to C. Not taken (the ordinary path
runs) when a value is thrown in, the generator is running or finished,
tracing is on, or the native stack's bounds are unknown: there the ordinary
path's call count is what bounds C code that resumes generators that call C
code. What is left per value is the price of calling `preserve_none` code
from C: all twenty callee-saved registers saved and restored.

**The loop modes run generators inside the activation too.** Switch and
threaded dispatch entered `reg_run` again for every resume. Now the loop
goes on with the generator's frame, code and registers in place of the
resumer's, which wait in the generator object (`RegGenLoop` in
`Generator::run`): `REG_GEN_ENTER` in FOR_GENERATOR, an AWAIT of the direct
form and an AWAIT of a generator. A frame leaves through `REG_LEAVE` (YIELD,
RETURN, the two AWAITs, the unwinder, and `REG_FAIL` without a handler); at
`reg_leave`, while a generator frame is the innermost, it is settled as
`generator_resume` would, the resumer's state is put back and its instruction
runs again with the outcome in `gen_back`, by the kind that entered
(`REG_GEN_KIND_*`: the opcode at that pc may have been rewritten meanwhile).
`gen_for`, `gen_await` and `gen_delegate` are one text for both families of
modes (`REG_GEN_BACK`, `REG_GEN_OUTCOME`, `REG_GEN_ENTER`); `rc`, `resume` and
`code_length` are no longer constants of `reg_run`'s loop. The tail-call
build is byte for byte what it was. Not there: the fused `async for` step
and the direct yield (`gen_yield`), which need per-instruction handlers.

**Threaded dispatch restarted a function that native code had left.**
`reg_slow_entry: pc = here;` sat on the way into the loop, so every entry
ran it; `here` is the start pc, and `pc` is where compiled code entered at
the function's start left the frame (a range prologue that exits at an
`ADD_INT` whose operand turned float): the function ran again from pc 0.
The normal entry now jumps over the label. `tests/jit/superinstruction_
semantics.py` had been failing in that mode; the whole suite passes in it.

Also: `RegVM__resume_generator` takes a ready function's code without
`RegVM__can_run_frame` (the throwing path and the loop modes).

## Generators: the frame in the object, resumed inside the activation (2026-12-26)

`competitive/coro-prime-sieve.py` is a chain of async generators, each
filtering the one before: finding the N-th prime resumes every filter below
it. The README row compared LuaJIT at N=2000 with TinyPy at N=500; at the
same N TinyPy took 29 ms where LuaJIT took 7 (N=500), and at N=2000 it
ended in `RecursionError`. Suspendable code is never compiled, so all of it
is the interpreter and the generator runtime. What one resume cost: the
registers copied a value at a time out of a list and back into it, a C call
of `reg_run` (counted as a Python call: the limit of 1000 is what ended
N=2000), an `async_generator_asend` object allocated for each `__anext__`,
two C calls to make it awaitable and resume it, and a real `StopIteration`
at the end. Thirteen dispatches per value in the filter loop.

| | before | now | LuaJIT |
|---|---|---|---|
| coro-prime-sieve, N=500 (132k resumes) | 29 ms | 5.0 ms | 6.9 ms |
| coro-prime-sieve, N=2000 (2.04M resumes) | RecursionError | 36-38 ms | 63-64 ms |
| generators feeding generators (`for` over `for`) | 316 ms | 101 ms | |
| generator expressions into `sum` / `list` | 202 ms | 82 ms | |
| `await` of short coroutines (1.8M) | 347 ms | 113 ms | |
| `yield from` through two levels | 281 ms | 79 ms | |

About 16 ns and 255 instructions per resume in the sieve (seven handlers:
the step that enters, YIELD_RESUME, and on the way back the yield, the
step's value half, `%`, the compare and YIELD), the same from N=60 to
N=2000. The
benchmark files are back at N=2000 (`.py`, `.lua`, `.js`). The rest of the
suite: geomean 1.0014 over 44 benchmarks against `7e7321f`;
`dumps_loads_json` is 3% slower with the same number of instructions
retired (4755.8M both: where the code landed, not what it does).

**The frame lives in the generator object** (`generator.h`, `generator.c`).
The object has `2 + count` slots: slot 1 roots the value being sent, the rest
are the frame's register window, from the callable's slot on. `Generator::own`
is the `py_Frame` itself (`FRAME_STORAGE_DETACHED`): `p0` and `locals` point
at those slots for the frame's whole life. Suspending and resuming copy
nothing and allocate nothing. Generator objects never move and their types
keep `TINYPY_GC_RESCAN`, so the interpreter writes the slots like any
register. What follows from registers that are not on the value stack:

- `reg_run` takes the stack top for the frame's limit (what the generator
  calls is laid out above whoever resumed it), and `VM__pop_frame` leaves the
  stack pointer alone for such a frame: the resumer puts it back.
- Suspendable code lends no call window (`reg_code_detachable`): a callee
  cannot be laid over the end of registers that are in the heap. Each call
  from a generator copies its window to the stack.
- The two places that compare `curr_class` with a frame's registers use
  `Frame__detached_end`.
- A call of a generator function whose parameters are plain and all given
  binds them where they stand (`VM__vectorcall`): no `prepare_py_call`, no
  pass over the stack.

**Awaiting without the driver object.** `GET_ANEXT` on an async generator and
`GET_AWAITABLE` on a coroutine used to create the object that the `AWAIT`
after them resumes (`async_generator_asend`, `coroutine_wrapper`). The
register now holds the source object itself under the driver's type, with
the driver's state in `extra` (`tinypy_is_direct`, `tinypy_direct_new`,
`tinypy_direct_begin`, `tinypy_direct_await`). No other instruction reads
that register; the one consumer outside the interpreter, the module-level
`@await`, goes through `tinypy_getawaitable` / `tinypy_resume_iterator`,
which know the form. An exception thrown into the await turns it into the
real driver first (`tinypy_direct_materialize`), so that path is the old one.
The source finishing sets the result without raising `StopIteration`.

**Resumed inside the activation** (tail-call dispatch; `regvm.c`,
`RegGenExec`). `FOR_GENERATOR`, the step of an `async for`, an `AWAIT` of the
direct form and an `AWAIT` of a generator (`yield from`) do not call
`reg_run`: the handler makes the generator's frame the current one and
tail-calls its next instruction (`reg_gen_enter`, `reg_gen_switch`), with the
execution state kept in the generator object (`Generator::run`, filled once
by `reg_gen_prepare`). Nothing is pushed on the native stack. A plain `YIELD`
in such a frame tail-calls the resumer's handler for the value (`gen_yield`).
Everything else (a return, an exception leaving the frame, a suspension that
passes through) returns a `FrameResult` as it always did; `reg_run` sees that
the activation has an inner frame (`reg_tc_finish`), settles it as
`generator_resume` would (`reg_gen_leave`) and calls the resumer's handler
again with the outcome in `RegExec::gen_back`. Slow mode (tracing, the
watchdog), a generator that is running or was sent a value before it
started, and the loop dispatch modes take `generator_resume`.

**One handler for the step of `async for`.** The compiler emits BEGIN_TRY,
GET_ANEXT, GET_AWAITABLE, AWAIT, END_TRY, MOVE, JUMP and a handler that is
HANDLE_EXCEPTION, END_ASYNC_FOR. `reg_tc_entries_build` recognizes the shape
(`reg_async_for_step`) and gives the BEGIN_TRY entry the `async_for` handler,
which enters the generator directly when the iterator is an async generator
and neither pushes the try region nor creates anything. The words are
unchanged: slow mode and every case the handler does not take run the seven
instructions (a suspension passing through hands over to the unfused AWAIT
with the try region entered). `YIELD_RESUME` also runs a `JUMP` that follows
it.

**How deep.** A resumed generator's frame is not counted as a call (on the
recursive path only where the native stack's bounds are known, which is what
then stops it). `VM::generator_depth` bounds the nesting instead:
`TINYPY_MAX_GENERATOR_DEPTH`, 100000, then `RecursionError`. CPython counts
each as a call; a program that relies on a 1000-deep generator chain failing
does not exist, one that needs 2000 does.

**A bug this uncovered, older than the change.** `py_pushtmp()` returned a
slot without writing it. `all()` / `any()` reserve the slot for the item
before the first `py_next`, which may run Python code and collect: the
collector then traced whatever an earlier call had left there. Creating a
generator used to clear that part of the stack as a side effect, which hid
it for `all(x for ...)`; with the registers in the object nothing cleared it
and `tests/jit/inline_allocation.py` crashed under
`TINYPY_GC_STRESS=1 TINYPY_GC_EVACUATE=all` (a dangling reference to an
evacuated instance). `py_pushtmp()` now returns an empty slot, in both its
forms (`StackOps.c`, `vm.h`).

**Tests.** `tests/537_generator_chains.py`: sieves 1300 (async) and 1200
(sync) deep checked against trial division, pipelines 1100 deep, exceptions
and suspensions through every level, values sent, thrown and closed into a
suspended chain, loops left half way, `yield from` with send/throw/return,
trees of coroutines, bad awaits, reentrancy, runaway recursion in `for`,
`async for` and `await`, classes and closures defined in generators,
resumption from different stack depths. `tests_c/genexpr_smoke.c` reads the
callable from the generator's slots instead of the list that was there.
Under GC stress the runaway cases (100000 levels, a collection per
allocation) take hours: stress runs want a shallower copy.

**Not covered, in the order they would pay.** (The first two, the last one
and the threaded failure after them were done the next day: the section
above.)
- The loop dispatch modes (switch, threaded) resume through `reg_run`: N=2000
  works there too (about 150 ms), no more.
- A resume from C (`next()`, `sum`, `list`, `send`) or from compiled code
  (FOR_GENERATOR in a region goes through its helper) is still a call of
  `reg_run`; only the copies are gone.
- A short coroutine costs about 63 ns from call to result, most of it the
  call itself, the allocation of a 300-500 byte object and its finalizer.
- A call from a generator copies its window (no lent windows).
- `yield from` chains settle one level at a time through `reg_run`'s loop
  when a value passes several delegating levels.
- A generator that is dropped while suspended inside `try`/`finally` does not
  run the `finally` when it is collected (CPython does, at deallocation).

**Seen on the way, not fixed: threaded dispatch**
(`-DTINYPY_REGVM_DISPATCH_THREADED=1`, opt-in) fails
`tests/jit/superinstruction_semantics.py` line 72, on `7e7321f` as well. A
loop `total += global_target(mark(i))` compiled as a region, then the global
rebound to a function returning a float: the region leaves at `ADD_INT` and
the first iteration's calls run twice (`call_global(5)` logs argument 0
twice; the sum is right). Switch and tail-call dispatch run it once.

## A field's type after its users were compiled; list items as words; loop details (2026-12-26)

**Four slowdowns the field types brought, found by reading the benchmark
comparison that had not been read before the commit** (`e36cc7e`).
`benchmarks/descriptors.py` took 24 ms where it had taken 6. All four are
the same mistake: compiled code that settled, when it was compiled, what a
field's node had to say, and then refused or failed for ever.

- *The forwarding descriptor's setter* (`emit_descriptor_field`) was compiled
  into its site only once the node knew no type; while it knew one, `obj.value
  = i` called `__set__` every time. It now compares the value's type with the
  node's when it runs, as `emit_store_attr` does (another type calls the
  descriptor, whose store tells the node). descriptors.py: 24.1 ->
  6.3 ms.
- *A setter method compiled into its call site* (`inline_store_attr`) was
  refused when the argument's type was not known statically, which is every
  boxed argument. Same comparison at run time; another type runs the call. A
  loop of `p.set(v)`: 44.8 -> 28.9 ms.
- *A construction in line* (`emit_inline_construct_body`) compared each
  argument with the type the node knew when the code was compiled; once a
  field had met a second type, every construction took the slow path. It now
  looks at the node again on a mismatch (the first one tells it). Three
  million constructions after such a change: 95.9 -> 37.7 ms.
- *A region whose class had a field change type* left at every entry (the
  epoch check), 32 times, and was then disabled: the function ran in the
  interpreter from then on. A reference stored into a field that had only
  held one class, then `None`: 78.7 -> 7.9 ms. The code is now stale when
  an epoch it compares has moved (`code_epoch_stale`; the code keeps the
  arenas and epochs its regions baked, `jit_bake_field_epoch`), and stale
  code is compiled again as it is for the type version. A field changes type
  once, so this is bounded; the second time for one function the new code
  reads no field as typed and depends on no epoch (`TINYJIT_EPOCH_RECOMPILES`).
  And the check of a value copied into a typed field (`CHECK_TYPE` with the
  field plan) passes once the node knows no type, instead of failing for
  every other value after the node gave up.

`tests/jit/field_types.py` has the cases (a setter fed other types through
the same compiled site: a build without the run-time comparison reads a
float's bits as an int there; every field of a class changing type after its
users were compiled, one at a time). `benchmarks/polymorphic_fields.py` is the
benchmark that would have shown three of them (35 ms with `e36cc7e`, 17
before it and now).

**A list item that is not a number is held as its two words**
(`region_subscript` -> `region_raw_field`, as a destructured field already
was). `bj = bodies[j]` was copied into the frame and its type and pointer
read back from there on every iteration. What reads it as an instance checks
the header in the register and takes the storage through the pointer
(`OBJECT_SLOTS` with the two words as operands, for classes whose type alone
says "shape-backed": `region_raw_instance`); a list or a tuple was read that
way already; anything else (a call, an exit, the end of the loop) writes the
words then. A reference copied into such an instance's field needs the
instance for the write barrier: `FIELD_STORE` takes its pointer as an operand
(a first version read the stale frame register there; `tests/jit/raw_items.py`
stores through it and a build with that mistake dies in it). A compact list
whose item is not read as a number (a bool list) keeps the copy.
An item that is a local of an inner loop, dead at its start, is written when
the loop ends like the numbers were (`region_late_value`).

**The shape is compared with a register.** A 48-bit immediate cost three of
the six instructions of every shape check. It is a constant kept in a
register now (`CONST_I64` with aux 2, an operand of `OBJECT_SLOTS`), which
LICM takes out of the loops and GVN merges: one per shape and region.

**A poll does not end what was read before it** (`load_clobbered`). Loads
were never forwarded around a loop, for the poll on its backedge alone; a
poll counts and leaves, it calls nothing. `bi`'s checks after the pair loop
are the ones made before it.

**Values only exits read weigh next to nothing in the allocator**
(regalloc.c: 0.02 of the block's frequency per state, was 0.25). The two
changes above each took a register across the inner loop and together made
the allocator spill the loops' counters: an object held only for the exits of
an inner loop, named by a dozen guards, outweighed them. Benchmarks: geomean
0.997 on its own.

**Smaller things.** A compare whose only use is the `SELECT` after it sets
the flags the select tests (`TINYJIT_LIR_FUSED_SELECT`: the length of
`range(i + 1, n)`, six instructions -> three). `RANGE_BOUND` of a loop by
ones builds its bound once and checks one side of the start and of the end
(the other sides follow from a count that is not negative): 14 instructions
-> 9, one comparison when the start is a constant
(`tests/jit/loop_details.py` has starts and stops on both sides of 2**30
with a product that only fits inside; builds without either check fail it). The fast forms of `**` read
their base where it is and build the result where it goes
(`emit_region_pow_fast`: `dist2 ** 0.5` was copy, FSQRT, copy).
`TINYPY_JIT_TRACE=1 TINYPY_JIT_TRACE_MIR=1` prints each region's MIR once
optimized; that is how the poll and the redundant checks were seen.

**Operand windows in the bytecode** (`direct_window`, hir_direct.inc). The
lowering evaluates operands into ascending temporaries, so a local between
two computed arguments left the later ones a slot short and the whole window
was moved: `f(G, i, 0.01)` was three loads, a nil and five moves. The window
now stays where its first operand is when every slot it covers is free or
holds an operand that dies there; only what is out of place moves, and the
last operand computed is written straight into its slot (the same call: one
move, the local's; 14 registers -> 10). Not onto a slot the instruction
itself reads: `BUILD_TUPLE A=4 B=4` builds the tuple before it reads its
items and the tuple held itself (`direct_retarget_safe`;
`tests/hir_operand_windows.py`). A loop of two such calls: 41.8 ->
37.3 ms; the benchmarks do not move.

nbody_objects, same session, minimum of alternating runs: 35.4 ->
28.9 ms (LuaJIT 38.6); five million steps 303 -> 225 ms (LuaJIT
355). Per call of `advance`, about 1230 -> 1050 instructions: the pair loop
77 -> 69, the outer loop's body 77 -> 58.

**The C test runners run again.** `tests/run_mir_tests.sh` and
`tests_c/run_regvm_tests.sh` had not linked since the JSON module moved to
yyjson (its library was not on their list), and that hid two more breaks:
`adaptive_smoke` (a tentative definition in regvm.c is a common symbol for
the system compiler, which then loaded the library's regvm.o on top of the
unit that includes regvm.c: 24 duplicate symbols), and the two shape smoke
tests, which still called `ShapeStorage__del` and `__clear` without the arena
the field types gave them. `shape_ic_smoke.c` now checks the states of a
field's type as well. Both runners pass.

**Left.** The `RANGE_BOUND` checks of `range(i + 1, n)` (9 instructions per
outer iteration) follow from the outer range's own check and `i < n`: a
small interval analysis would remove them. The spliced call's
identity checks run per call (25 instructions; they belong at the region's
entries). Float constants are not hoisted (`0.01` is rebuilt per call, the
dead `0.5` of the fast power per iteration). The bounds check of `bodies[j]`
could be asked once before the loop. `(-4.0) ** 0.5` is `nan` (CPython: a
complex number).

## Field types in shapes; what a type says about its instances (2026-12-26)

After the splice below nbody_objects ran within 3% of LuaJIT in steady state.
Of the inner loop's 108 instructions, 21 checked that seven fields held
floats and 5 of the 15 of the object check asked what the type already says.

**A shape node knows the type of its field** (`Shape::field_type`, shape.h).
The node that adds an attribute keeps what has been stored in its slot, in
every instance that has it (descendants share the node; no shape is added):
nothing yet, one type, or any. It only moves forward, so a field changes at
most once and nothing is recompiled in a loop. Every store into a shaped slot
compares the value's type with the node's (`Shape__note_type`) and a value of
another type, or the nil of a `del`, makes it "any" (`Shape__retype`):

- C: `ShapeStorage__set`, `__del`, `__clear` (py_setdict, setattr, pickle and
  `RegVM__class_build` go through them);
- the interpreter's STORE_ATTR cache (the node is kept in the cache);
- compiled baseline stores (`emit_store_attr`: the value's type against the
  node's, another type takes the slow path, which tells the node);
- constructions: `emit_inline_construct_body` checks each argument against
  the type its field's node knows (three instructions run, none once the
  node knows no type; on another type the node is asked again); the C
  constructions tell the nodes (`shape_note_fields`);
- a setter compiled into its call site and a forwarding descriptor's setter
  compare the value's type with the node's when they run; a value whose type
  is known when compiling and is not the node's is not compiled in
  (`field_store_free`);
- region stores (`region_field_store`): a number of the node's type, or
  anything once it knows none; a value copied from a register is checked to
  have the node's type, or any once the node knows none; a number of another
  type is not compiled into the region.

(The second and third items first settled the question when the code was
compiled, which cost a factor of two to eight once a field met a second
type: the section above.)

**What compiled code does with it** (`region_field_typed`). In a region that
runs no Python code, a typed read of a field whose node says "always that
type" has no check of the header word (`TINYJIT_FIELD_TYPED`), and a store of
a number into such a field writes the payload only
(`JIT_IMM_FIELD_STORE_TYPED`). The region's own stores cannot change the node
(above), and nothing else runs inside it. A store anywhere else moves a
counter of the class, `ShapeArena::field_epoch`, and each entry of the region
compares the counters of the classes it relied on (`JIT_OP_FIELD_EPOCH`, at
most eight). Not the VM's type_version: only code that reads this class's
fields unchecked is concerned; it leaves, and is compiled again (the section
above: without that it stayed in the interpreter).

**A missed store would be silent** (a float read where an int was stored), so
the collector checks: with `TINYPY_GC_VERIFY=1` every slot of every shaped
object it marks must hold what its node says, or the process stops with the
class, the field and both types. The suites run clean under it (release,
debug, `TINYPY_JIT_FUEL=5`, GC stress on the JIT, class, pickle and dataclass
tests). `tests/jit/field_types.py` changes field types every way there is
(assignment, setattr, `del`, the constructor, `__dict__`, a copy); a build
with the epoch check removed fails it.

**The type vouches for the storage** (`py_TypeInfo::unshaped_instance`). An
instance's storage kind is fixed when it is made, and instances of a pure
Python class are made shape-backed, so the object check before a field need
not ask for the pointer bit or `PyObject::slots`: the type, the storage, the
shape. One hole was found and closed first: `list.__new__(P)` (and tuple,
dict, set, Exception) makes an instance of a pure Python class P that is a
list inside (CPython raises TypeError; not changed here). The allocator now
marks the class when it makes such an instance and moves type_version, and
compiled code leaves the two checks out only for classes not marked.

Also fixed, in the splice of the section below: a temporary of the caller
that is live across the spliced callee was dropped at the end of its block
(a call is one instruction, so temporaries were taken to die with their
block). `x = a.b + f(y)` and, at module level, every `g += f(y)` computed
with a stale value. `region_survives` keeps them now; the cases are in
`tests/jit/spliced_calls.py`.

| ms, min of alternating runs in one session | before | now | LuaJIT |
|---|---|---|---|
| competitive/nbody_objects.py (500k steps) | 51.9 | 35.2 | 38.5 |
| the same, 5M steps | 473 | 302 | 357 |

("before" is the build before the splice.) The spliced region went from 570
machine instructions to 491.

Not done: the bytecode still moves a whole call window when a local sits in
the middle of the arguments (src/compiler/hir_regalloc.c); `bodies[j]` is
still copied through the frame before its check; a region that runs Python
code (a call it does not inline) checks field types as before.

## A callee with loops spliced into its caller's loop (2026-12-26)

After the round below `main`'s loop around `advance(BODIES, nbody, 0.01)` was
30% of nbody_objects: the direct call, two global loads, the callee's entry
and its checks, on every one of 500k calls. Both inliners restart the call
when a check fails inside the callee (the region one takes loop-free callees,
the baseline one defers the callee's stores until it returns), which a
function that stores into objects inside loops cannot do. So the call is
removed another way: **the callee's bytecode is spliced into the caller's**,
and the ordinary region builder compiles the result as one loop nest.

**The splice** (`TinyInlineSplice`, `splice_build`). A synthetic RegCode: the
caller's instructions up to the CALL; at the call's PC an entry marker; one
MOVE per argument; the callee's instructions with their registers shifted by
`caller nregs + 2`, their constants and names appended to a copy of the
caller's CodeObject (BX operands offset), jumps relocated, each `RETURN`
turned into "value into the call's register A, JUMP after"; then the rest of
the caller. The runtime sites, inline caches, profile sites and loop profiles
of both are concatenated, so the region builder finds the callee's feedback.
Only instructions whose operand fields are listed are accepted
(`splice_callee_word`); anything else, a keyword call, a bound method, a
closure, a recursive call or a callee without a loop means no splice. The
shift is not arbitrary: register `shift + r` is where a direct call lays the
callee's register r (the function and a nil sit in the two before), so
whatever the region writes to memory is right for a real callee frame.

**Building.** `try_spliced_region` runs `region_form` (without holes) and
`build_region` on the splice with a thread-local view (`splice_of`) that the
few frame-dependent questions ask: which registers are temporaries
(`reg_is_temp`), whose named locals a CALL reads (`instruction_registers`:
those of the frame it is made from; the entry kills every callee register),
which registers have a compile-time frame (`compile_frame_of`: the caller's
only; a callee local moved from a field is typed by its quickened reads
instead, `region_moved_use_type`), and that profiled loop headers inside the
callee are not side entries. `main`'s loop becomes the region's loop,
`advance`'s two loops inner loops: virtual ranges, late locals, LICM and the
field plans apply unchanged. The region is dropped (and the loop compiled as
before) when it does not cover the whole loop, allocates, inlines another
Python call or wants a side entry inside the callee.

**Entering the callee** (`JIT_OP_SPLICE_ENTER`). At each call: the function in
the call's register is the one spliced (declaration serial), has no closure,
is of the caller's module and not memoized; else the exit resumes the
interpreter at the CALL, which makes the call. The callee's registers are not
set to nil per call (54 words of stores cost 10% of the run): a spliced
callee has no instruction that tells an unassigned local from an assigned
one, and what a stale register refers to was alive when written in this
entry of the region, which does not allocate. They are set to nil, after a
check that the value stack has room for them, once per region entry
(`TINYJIT_SPLICE_FILL`).

**Leaving inside the callee.** The LIR's PCs are remapped after the build:
the caller's instructions get their real PCs, the callee's get
`caller length + callee pc`, a range the emitter reserves labels for. A
resume target in that range (`emit_splice_resumes`) calls
`tinyjit_splice_finish`: the exit's state has already written both frames'
registers, so the helper only puts a py_Frame over the callee's (as
`tinyjit_direct_finish` does for a direct call), lets the interpreter finish
the callee from that PC, stores the result in the call's register, and the
caller resumes after the call. An exception leaves through the caller's
error path at the CALL. A backedge poll inside the callee would take that
road every 32768 backedges (with the caller's way back in, 4% of the run):
there the fuel is refilled in place unless tracing or a watchdog started
(with `TINYPY_JIT_FUEL` set, as the tests do, it leaves like any poll).

| ms, min of alternating runs in one session | before | now | LuaJIT |
|---|---|---|---|
| competitive/nbody_objects.py (500k steps) | 51.2 | 41.9 | 38.8 |
| the same, 5M steps | 473 | 356 | 348 |

In steady state the two are within 3%. What separates them on the 500k run
is fixed: the process starts in 2.8 ms against 2.2, and the three
compilations take 2.2 ms (a warm compilation of `advance` is 0.5 ms; the
first of a process costs about 1 ms whatever it compiles, and with a
threshold of 10 backedges `energy` and `offset_momentum` are compiled to run
30 iterations).

Not done: the per-call checks of SPLICE_ENTER could move to the region's
entries (the global's slot cannot change inside a region that runs no Python
code); one splice per function; callees with `try`, generators, keyword
arguments or defaults; calls of methods. `TINYPY_JIT_NOSPLICE=1` turns it off
(an A/B knob while this is new).

Tests: `tests/jit/spliced_calls.py` (results against CPython: stores through
objects, returned values, a return from inside the callee's loop, a type
change and an exception in the middle of the callee, the function's name
rebound while the loop runs, empty loops, a splice inside nested loops, the
caller's locals and locals() around the call), run also with
`TINYPY_JIT_FUEL=1`, which leaves through the helper at every backedge.
About 40 calls in the existing tests are spliced too.

## nbody_objects: late locals, short ranges in registers, spill slots, the call (2026-12-26)

`competitive/nbody_objects.py` after the round below: 67 ms against LuaJIT's
36.6 (on a quiet machine). Where it went then, by the profile: the inner loop 42%, the outer
loop's own work and `advance`'s entry 32%, `main`'s call of it 20%, the range
iterator made on every call 5%. What changed, in the order of the gains:

**Locals of an inner loop are written when the loop ends** (`RegionBuild::late`,
`region_late_here`, the split backedge in `region_edge`). A local the region's
loop does not carry through its header was written to the frame at every
assignment (`region_write`), because the frame must be right wherever a CALL
could read it, and a CALL is taken to read every named local. In `advance`
that was `dz`, `dist2`, `mag` and `bm` (the last two twice): 18 of the inner
loop's 135 instructions, and three more locals carried as raw words (a
constant header word moved on every backedge). None of them is read by the
program after the loop; only the outer loop's `range(i + 1, nbody)` call
counts as a reader. So for a local that an inner range loop writes on every
iteration before reading it (dead at the loop's first body instruction, live
at its header only through the exit), the write is kept pending, and the
backedge asks the range's count whether the loop ends: if values are left
the pending write is dropped (the poll's exit still carries it), if not it is
written and the header leaves. While the loop goes on the frame holds an
older value, which nothing can read: an exit before the next assignment
resumes the interpreter where the local is dead (`function_liveness`), an
exit after it has the new value in its state. `break` edges carry the value
as any forward edge does. The same reasoning needs no new assumption: it is
the model the eager writes implemented (only a CALL reads locals), applied
per path. 135 -> 114 instructions, no local carried raw.

**A short loop keeps its range in registers although it has side entries**
(`region_short_range`). The region's own range was stepped in memory as soon
as the loop had a side entry, the profiled inner header included: a
RangeIterator made by the prologue on every call of `advance` (the 5%), 26
instructions a step, and `i` through the frame. It stays in registers now
when the side entries are only profiled inner headers, the region is entered
through its prologue, the region has at most four module globals, and the
profile says the loop runs at most 16 iterations per entry (its backedges
over those of the loop around it, or over the function's entries). The old
rule had a measurement behind it (nb_flat, 0.61 s in memory against 0.85 s in
registers) and it still holds where it applied: nbody.py's step loop (500k
iterations, one entry) is 2% slower in registers, nb_flat 5%; both stay in
memory.

**Spilled values joined by a copy share a stack slot** (`coalesce_spilled` in
regalloc.c). Conservative coalescing refuses to merge two values when the
result might not color. When both end up spilled anyway, each such pair was
a load and a store on that edge: a loop whose phis spilled as a group
shuffled them from slot to slot on every backedge (nb_flat with its range in
registers: 93 stack operations in the loop, 53 after; that is where the 0.85 s
came from, 0.69 s now). Non-interfering spilled pairs are merged after
coloring and `rewrite_spills` drops the copy.

**The call** (`emit_direct_call`). The callee's registers were set to nil by a
five-instruction loop per word: 240 instructions for `advance`'s 48 words,
more than the rest of the call sequence. Now one `stp` per register on
AArch64, up to 128 words. Copying the callee and the arguments, and
baseline MOVEs, as `ldp`/`stp` pairs too was measured and is NOT done: the
run took two speeds 5-10% apart (the callee reads those words one at a
time).

**Checks once per entry.** `x ** 0.5` checked `type_version` on every
iteration, as did each inlined `range(...)` call; with no Python code running
inside the region (`no_python`) both rely on the entries' check
(`TINYJIT_POW_ENTRY_CHECKED`). RANGE_BOUND folds a constant step or start
(six instructions to find that 1 is within 2^30), SELECT is a conditional
move.

Also fixed, found by the new test: `round(x, n)` overflowed an int64 for a
float too large to have that digit (`round(2e114, 6)` was 9223372036854.775,
`round(x, 10**9)` did not return).

| ms, min of alternating runs in one session (a loaded machine: about 5% above a quiet one) | before | now |
|---|---|---|
| competitive/nbody_objects.py (25 runs) | 70.9 | 52.1 |
| the same, 5M steps (9 runs) | 637 | 465 |
| nbody.lua, LuaJIT (11 runs) | 38.1 | |
| competitive/nbody.py | 51.4 | 51.0 |
| nb_flat, 5M steps | 608 | 559 |
| competitive/merkletrees.py | 1190 | 1119 |

The benchmark suite: geometric mean 1.0017 against the build before, every
benchmark within 3.1%.

What is left, by the profile of the result (5M steps): `main`'s loop 22%
(the direct call 12%, two global loads, five MOVEs into the call window, the
iterator in memory), `advance` before its loop 8% (`range` is resolved three
times per call: the baseline LOAD_NONLOCAL the prologue's frame needs, the
prologue's own check, none shared), the inner loop about 45% (114
instructions: 28 for seven typed field loads, 15 for the object check, 7 for
`bodies[j]` copied through the frame, 9 for three field stores that rewrite a
header word the load just checked), the outer loop's own work the rest (the
object check of `bi` twice, the inner range's bounds, `nbody` rechecked).
Beating LuaJIT here needs the call gone, not cheaper: `advance` inlined into
`main`'s loop (the region inliner takes loop-free callees only), or `main`'s
loop as a region around a call it does not have to leave for. The bytecode
has a part in it too: the HIR lowering evaluates `advance(BODIES, nbody, 0.01)`
into temporaries and then moves all five into a second window, because the
local in the middle is not materialized where the window needs it.

Tests: `tests/jit/late_locals.py` (locals() after inner loops, empty loops,
break, continue before the write, a type change and an exception in the
middle, three levels, a local written by two loops, a loop entered at its
inner header), `tests/jit/spilled_phis.py` (24 loop-carried ints, 24 floats,
six lists at once; round of large floats).

## Attribute stores in regions, one check per object, inner-loop invariants (2026-12-25)

`competitive/nbody_objects.py` (nbody.lua line by line: one instance per body)
ran at 347 ms against 49 ms for the list version and 37 ms for LuaJIT. Its
`advance` was not one region: `STORE_ATTR` had no region form, so every store
was a hole (an island on the shared cache), the registers around it went
through the frame, and the inner `range(i + 1, nbody)` fell back to the
helpers. What changed, in the order the benchmark asked for it:

**`object.name = value` in regions** (`region_field_store`, `JIT_OP_FIELD_STORE`).
A site whose cache holds the SLOT variant at the current type_version (an
attribute the instance already has; no setattr hook, no data descriptor:
`region_store_field_site`) writes the slot behind the object's checks: a
number from its register as a whole value, anything else copied from the
frame behind the write barrier, inline (no exit, no call: a loop that links
old nodes stays native). New attributes (transitions), setters and
`__setattr__` stay holes; a class or a shape that changes later fails the
checks and the interpreter stores.

- A slot store never changes a class, a shape or a container, and an object
  has one shape, so it only ends the typed loads of *its own field plan* (one
  slot of one shape): `field_store_clobbers` in load forwarding and LICM
  (`LicmEffects::fields`). Reads of other fields, of other shapes, list
  headers and items stay forwarded and hoisted across it. Inside a block the
  read of the slot just written through the same storage is the value stored
  (`field_store_value`).
- A region keeps no instance virtual of a class whose slots it writes
  (`RegionBuild::stored_types`, `region_vplan`): a virtual object is its
  fields as values, and one that was built, or that entered from memory
  (carried), has other names a store may go through.
- Liveness (`instruction_registers`) took `STORE_ATTR` for a read of every
  register, which made every iterator in a loop with a store "not private":
  no virtual `range`, list, dict or pair iteration there. It reads its two
  registers, like `LOAD_ATTR` (a setter runs in a frame of its own).
- That also lets the range prologue take loops with a store in their body.
  One whose body leaves at a hole on every iteration (a descriptor's setter)
  came back through a side entry that resolved and checked the prologue's
  `range` global each time (`benchmarks/descriptors.py` +14 %): a global only
  the prologue uses is now resolved at the prologue's entry alone
  (`RegionBuild::pro_global_only`).

**One check per object** (`JIT_OP_OBJECT_SLOTS`, `region_object_slots`). A
field read used to repeat the instance's checks (type, type_version, pointer,
shaped, shape: 15 instructions) at every field. They are now one instruction
whose result is the slot storage; `LOAD_FIELD` and `FIELD_STORE` take it as an
operand and only touch the slot (4 and 3 instructions). Load forwarding merges
the repeats (the immediate names the shape by its first plan, so every field
of an object agrees), LICM hoists it, and the type_version is checked apart:
once per entry when no Python code runs inside, else by its own guard.

**Invariants of an inner loop entered at its header** (`licm_component`,
`LicmScc::header`). A hot inner loop is a side entry of its region, so it has
two predecessors outside, no preheader, and the natural-loop pass skipped it;
the component pass only saw the whole outer loop. Nothing invariant in the
inner loop alone was hoisted: the outer loop's object and its fields, a row's
header (`row[j]`). Such a loop is now a component of its own: copies on each
entry edge, one phi at the header (which dominates the loop, so resume states
may name it too).
- A guard copied to the edge from the outer body needs the frame as it is
  there. The region's builder now leaves it on every edge into an inner
  header (`region_edge`: a `SAFEPOINT` tagged `JIT_IMM_ENTRY_STATE`, no code:
  the registers pending on that edge, the iterator the loop has not made),
  and LICM takes it from there (`licm_entry_state`). Before, LICM derived it
  from the header's own state (its backedge poll's) by swapping loop-carried
  values for their phis' entry operands (`licm_hoist_state`, removed). That
  has no sound answer in general: a register the loop writes as an int that
  came in as raw words got the entry payload under the int tag (a float's
  bits returned as an int once a hoisted check failed: caught by the fuel
  stress the moment hoisting reached these loops; `tests/jit/nested_invariants.py`
  has the case). It rarely applied, because the header's state named every
  pending temporary and gave up.

**A field read moved into a local** (`region_moved_use_type`). `bix = bi.x`
before an inner loop had no numeric consumer in the straight line, so the
field was copied through the frame and each iteration read the local back
with a type check; an accumulator (`bivx`) went through the frame on every
iteration. When every typed read of the local in the region wants one type
and the frame being compiled holds that type, the load is typed: the value is
a number in a register from the load on, carried into the inner loop
(`region_choose_hoists` runs twice: the reads, then the writes typed by
them; a `MOVE` of the temporary the instruction before wrote takes that
write's type, whatever else the temporary holds elsewhere).

Measured (M-series, release, min of 15 runs; LuaJIT 2.1 runs nbody.lua in
36.8 ms, 334 ms with `-joff`):

| `competitive/nbody_objects.py` (500k steps) | time |
| --- | --- |
| before | 347 ms |
| stores in regions (one region, the inner range still through helpers) | 245 ms |
| `STORE_ATTR` precise in liveness (virtual inner range) | 130 ms |
| one check per object | 95 ms |
| field reads typed by the local they are moved into | 67 ms |
| `competitive/nbody.py` (lists; unchanged) | 49 ms |

The inner loop of `advance` went from about 330 machine instructions (as one
region, before the split) to 137. With 80 bodies (the inner loop long, the
calls rare) the same program takes 39 ms against 163 ms. Two loops over
3000 x 40 items whose inner loop reads something of the outer one:
`t += x * o.k + o.w` 0.232 -> 0.162 ms, `t += row[j] * (j + 1)` 0.127 ->
0.113 ms. The benchmark suite is unchanged (geomean 1.0025, every program
within 3 %).

What is left in it, by the profile of the final build:

- **The call and the heading loop, about a third of the time**: 21 % in
  `main` (the direct call sequence of `advance`), 4 % allocating the heading
  loop's range iterator once per call (it is stepped in memory because the
  region has a side entry) and its steps.
- **Frame stores of the body's locals** (`dz`, `dist2`, `mag`, `bm`: 18 of the
  137 instructions): the `range(...)` call makes every named local live
  (a call may be `locals()`, `exec` or `eval`), so they are not dead at the
  header, and only three floats are carried raw.
- **`bodies[j]`** is copied into the frame and its object check reads it back
  (24 instructions); the raw words of the item would do.
- Seven field reads still check the value's type (21), raw-carried registers
  rebuild their constant header word on every backedge (5), `** 0.5` checks
  the type_version every iteration (3).
- Code after a hot inner loop that had not run when the loop was compiled
  (the stores at the end of an outer iteration, with long inner loops) has no
  profile and no cache yet: it stays islands until the function is compiled
  again. `nbody_objects` escapes it (five bodies: the stores run first).

Not covered: stores that add an attribute (transitions), stores into a
virtual instance (its class is not kept virtual in a region that writes its
slots), `STORE_ATTR` in inlined callees. Tests: `tests/jit/field_stores.py`,
`tests/jit/nested_invariants.py`.

## Pair loops in registers, nested loops, collector pacing, open items (2026-12-25)

**`for i, x in enumerate(xs)`, `for a, b in zip(xs, ys)` and
`for i, (a, b) in enumerate(zip(xs, ys))`** were a helper call per step
(`tinypy_pair_iternext2`: no tuple, but two `py_next` and the unpack) and their
loops never got a region. Regions now step them like a list loop (jit/native.c,
`RANGE_ITER_ENUM`, `RANGE_ITER_ZIP`, `RANGE_ITER_ENUMZIP`):

- The index is one register for both lists; the items are read from the
  lists' storage (compact int/float lists included) straight into the targets
  of the `UNPACK_SEQUENCE` that follows, which then does nothing, as the dict
  items step does. The count of an enumerate is the index plus its lead over
  it (`RANGE_BIAS`: a start, or an iterator handed over half-way). For
  `i, (a, b)` the inner tuple is never made: its register must be a temporary
  only the inner unpack reads (`region_pair_shape`).
- Evidence: the FOR_UNPACK profile (`reg_iter_identity` now describes an
  enumerate over a list iterator, a zip of two that is not strict, and an
  enumerate of such a zip, with the lists' storages), else the frame being
  compiled. `RANGE_LOAD` checks the objects at every entry: the types, an int
  count, two different list iterators at the same index (`zip(it, it)` is one
  iterator consumed twice a step: left to the interpreter).
- With real iterators (a loop entered at its header, or one whose iterator
  the program keeps) every exit writes the index back: each list iterator's,
  and the enumerate's count moved by as much (`emit_pair_current_write`). A
  zip that ends at its header has taken one more item of its first iterator
  unless that one ran out: the write on that edge adds it
  (`TINYJIT_RANGE_STORE_EXHAUSTED`), so `it = iter(xs); for a, b in zip(it,
  ys): ...; list(it)` gives what CPython gives.
- Without iterators at all: `enumerate(x)`, `zip(x, y)` and
  `enumerate(zip(x, y))` feeding an inner loop are call plans (`CALL_PAIR`,
  `region_pair_loop_after`, `region_enumzip_plan`: one window for both calls of
  the last). The names must be the builtin types with their native
  constructors (`tinypy_pair_type_canonical`; the global slots are checked at
  every entry), the arguments exactly lists (`region_virtual_pair`). Exits
  make the objects (`tinyjit_materialize_iter`). The loop heading a region
  still reads real iterators, as a list or dict-items loop does.
- An outer loop headed by a destructuring step keeps its registers when the
  only ways into it are its inner loops' headers (it has no step in memory:
  before, such a region failed). And the in-memory step of an outer loop the
  interpreter never quickened (the inner loop got hot first) took its iterator
  for a range's: a list's left the region at every iteration. It is now the
  step the iterator needs (`region_for_op`).

Measured (M-series, release; 100k items, or 20000 rows of 12):

| loop | before | after |
| --- | --- | --- |
| `for i, x in enumerate(xs)` | 1.61 ms | 0.07 ms |
| `for a, b in zip(xs, ys)` | 2.47 ms | 0.07 ms |
| `for i, (a, b) in enumerate(zip(xs, ys))` | 5.03 ms | 0.09 ms |
| rows: `for c, v in enumerate(row)` | 6.15 ms | 0.29 ms |
| rows: `for v, w in zip(row, weights)` | 8.73 ms | 0.21 ms |
| rows: `for j, (v, w) in enumerate(zip(row, weights))` | 15.1 ms | 0.25 ms |
| rows: `for v in row` | 0.80 ms | 0.13 ms |

Not covered: `enumerate(xs, start)` and zips of other things than two lists
without iterators (they run in registers on their real iterators, or through
the helper); tuples, ranges and strings inside enumerate/zip; three or more
iterables. Test: `tests/jit/pair_loops.py`.

**The collector in merkletrees.** On the main thread the program is 87%
compiled code; collections are about a tenth. What they did wrong: a tree
built over several megabytes survives every 2 MB minor whole (the minor frees
nothing, promotes it), then dies as old garbage that waits for a major. Now
the bytes between minors double (up to 16 times `TINYPY_GC_YOUNG_BYTES`, within
the size of the old generation) while minors find most of the young alive
and the last major found most of the old dead (`young_pace`,
`ManagedHeap::promotes_garbage`); a major that finds the old generation alive
resets it. Without the second condition a program that only builds (primes)
marked the same objects later, out of the cache: +5%. Minors also stay serial
until eight times the work that starts a major in parallel (8 minors of 320k
values: 24.6 ms with the workers, 11.1 ms without). merkletrees: mark time
125 -> 83 ms, 1.22 -> 1.19 s. The rest is in the calls: `cal_hash` is 55% of
the run, a third of it in its four call sites.

**Open items closed.**

- Direct calls hold no reference to their callee. `FuncDecl::serial` (never
  reused) is compared instead of the declaration's address, read through the
  function object being called, so a freed declaration is never touched and
  two functions that call each other no longer keep each other alive.
- `xs.append(v)` as a method call is the append in line when the site's cache
  says the callee is `list.append` (`emit_inline_list_append`: the method
  checked by its C function, the receiver exactly a list), None as its value.
  A loop of appends of ints: 27 -> 9.3 ms per 2 M.
- The value stack is a mapping of its own (`ImmixOs__map`, 4 MB reserved on
  64-bit, committed as it is touched) instead of 262 KB inside the VM: frames
  of many registers reach the recursion limit, and a VM reset no longer
  clears it. What it protected by accident is now checked: Python calls nest
  on the native stack (1 to 2 KB each), so `reg_run`, `native_call` and the
  direct calls compare the stack pointer with `VM::c_stack_limit` (the
  thread's stack bounds less a margin, `c11_thread_stack_range`; read again
  when another thread runs the VM). `sys.setrecursionlimit(10**7)` and a
  recursion without end is a RecursionError at about 4000 to 8000 calls deep
  on an 8 MB stack, not a crash. Without the bounds (other platforms) the
  stack keeps its old size.
- `reversed` is a type whose instances iterate `seq[len - 1]` down to
  `seq[0]` (or what `__reversed__` gives: ranges return a range iterator,
  dicts and their views a snapshot, deque its own generator), with a fixed id
  for `py_next`. `reversed(x) == [...]` is false, as in CPython
  (tests/070_listcomp.py compared them).

Tests: `tests/768_reversed_recursion.py`.

## Calls between compiled functions; allocation in machine code (2026-12-25)

**A call that was not inlined left machine code**: `tinyjit_call` ->
`native_call` -> `native_enter_at`, which pushed the callee's registers,
zeroed them, built a `py_Frame` and a `TinyJitRun` in C and entered the
callee, then undid it all. Now the caller does that itself and jumps
(`emit_direct_call`, jit/native.c):

- The site's call cache names the callee's declaration at compile time. The
  code checks the callee is that function (no closure, module globals), that
  the receiver slot is what the call shape expects, that the callee is not
  being memoized (exactly `Memo__guards_calls`: off, or on with no probe yet),
  that it has native code with a direct entry right now, and what
  `native_call` declines on (recursion depth, room on the value stack, a
  collection due, tracing, the watchdog). Any miss takes the old helper call.
- Then, in line: the callee's registers on the value stack (function, nil or
  receiver, arguments, nils), its `py_Frame` and `TinyJitRun` in the caller's
  own native frame (`TINYJIT_DIRECT_AREA`, reserved when the function has a
  call site), `active++`, and an indirect call to `TinyJitCode::direct_entry`.
  The result code is handled in line when it is a register or None; a resume
  or an error goes to `tinyjit_direct_finish`, which runs the interpreter on
  the frame or unwinds it, as `native_enter_at` would.
- The frame is real (tracebacks, `sys._getframe`, the collector's roots and
  exceptions see what they saw); it is just not built by C. A frame made only
  on deoptimization (arguments in machine registers) is not done: a callee's
  registers must be in memory for its guards' exits, the collector and
  `locals()`, and that needs resume maps the baseline compiler does not have.
- `direct_entry` exists for a plain function compiled whole from pc 0, without
  virtual objects carried in registers, saved registers, the scalar tier or a
  factory plan. It is cleared when the code is stale, about to be reprofiled,
  or left a call unfinished.
- A function holds the declarations it calls directly (`TinyJitCode::direct`),
  apart from itself. Two functions that call each other hold each other until
  the JIT detaches: nothing for a program's own code, a leak for mutually
  recursive functions made over and over by `exec`.

**Relinking.** A site is compiled direct only if its cache was filled and the
callee compiled when the caller was compiled; in a recursive function the
second recursive call never is (the first compile happens inside the first).
`tinyjit_call` counts the calls a helper-compiled site completes natively; at
512 the function is compiled once more (`relink_due`, through the reprofile
path), now with everything it calls known. The same count covers classes
constructed from a plan. A recursion started by one call never leaves its
function, so a relink (and only a relink) may replace code that is running:
the old code is retired (`TinyJitContext::retired`), its activations finish in
it, every new entry takes the new code, and it is freed once none is left
(`sweep_retired`). `native_call` used to decline every call of a function
with a recompilation pending, which sent a whole recursion through the
interpreter when the recompilation could not happen yet; it declines now only
when the next entry can recompile.

**Equality with None and truth of instances.** `x == None`, `x != None` and
`if x:` on an instance called `__eq__`/`__ne__` (object's, natively) or looked
`__bool__`/`__len__` up at every test. `py_TypeInfo` now caches two facts per
type version: `equality` (identity: both methods are object's; builtin; other)
and `always_true` (no `__bool__` or `__len__` in the MRO). `RegVM__quick_equal`
answers CMP_EQ/CMP_NE from the first before any dispatch; compiled code reads
both through `emit_type_fact` (comparison with None in `emit_cmp_branch`, truth
in `emit_truthy_input`) and falls back to the helper when the fact is not
resolved for the current version.

**Allocation in machine code** (`emit_bump_alloc`): the fast case of
`ManagedHeap__gcnew` for an Immix object, as code: add the size to the bump
pointer, compare with the block's limit, add to the three counters that pace
the collector, write the header word. The block being full, or a census of
allocations being kept, takes the helper. Used by:

- `BUILD_TUPLE` of 1 to 8 items (`emit_inline_tuple`; marked untracked when no
  item is a reference, as the C path does).
- `Class(args)` when the class is built from the plan of its `__init__`
  (`native_construct`: the fields `__init__` stores, each an argument or a
  constant): header, pointer to the inline storage, shape, capacity, fields,
  nils (`emit_inline_construct_body`). At a CALL site of a function compiled
  whole, and in a region's CONSTRUCT. The plan is validated at compile time
  (`construct_plan`, shared with the C path) and checked at run time: the code
  of `__init__` is the same (`TinyJitCode::serial`, never reused), validated
  at the current type version for this class and shape, and the class still
  sizes its instances the same (`ShapeArena` counters). Not for classes with a
  destructor, `__del__`, a non-barriered layout or more than 16 inline slots.

Measured (M-series, release, against the build before these changes):
competitive/merkletrees.py 2.85 s -> 1.25 s; competitive/binarytrees.py with
the memoizer off 0.95 s -> 0.50 s (with it on the program is memoized: 44 ms);
a recursive tree build of instances 30 -> 16.5 ms, of tuples 23.6 -> 11.9 ms;
recursive counting through a function or a method 14.5 -> 8.7 ms; one million
calls of a small function in a loop 29.4 -> 17.4 ms; `[Box(i) for i in
range(n)]` 51 -> 31 ms per 2 M; benchmarks/sort.py (one recursive quicksort)
17.4 -> 15.6 ms. (A first version of this note gave merkletrees as 40%
marking: that profile had added the samples of the seven marker threads to
the main thread's. On the main thread alone it is 87% compiled code and about
10% collection: see the next section up.)

Two parity fixes found by the new tests: `len(x)` of an object without
`__len__` raised AttributeError (TypeError now, CPython's message; the result
goes through `__index__`, a negative one is a ValueError); and `!=` after
`Class.__eq__ = f` kept object's identity test, because a `__ne__` was only
synthesized by the class statement. `object.__ne__` now negates the class's
`__eq__` whenever that is not object's (NotImplemented passes through), so the
synthesized method is gone, `'__ne__' in vars(C)` is false as in CPython, and a
`__ne__` inherited from a base wins over the default.

Tests: `tests/jit/direct_calls.py`, `tests/jit/inline_allocation.py`,
`tests/jit/none_compare_truth.py`, `tests/767_len_ne_defaults.py`.

## Start-up, native builtins, classes made late (2026-12-25)

**Nothing is compiled to start.** `python/builtins.py` is gone: a VM compiled
its 517 lines at every start (more than half of its creation). All of it is
native now:

- `set` and `frozenset` (public/PyDict.c, ids `tp_set`, `tp_frozenset`): the
  keys of a `Dict` payload, so hashing, probing, order and iteration are the
  dictionary's, and the collector traces them as it traces a dict (they are
  barriered: every store goes through `Dict__store` or `set_take`; they do not
  move). Results of operators take the kind of the left operand; methods take
  any iterable; the in-place forms swap payloads. Instances of a class derived
  from them have a namespace (`slots == -1`), as list's. BUILD_SET and SET_ADD
  call `tinypy_set_new` / `tinypy_set_add`; `set(...)` skips `__init__` like
  `list(...)` does. Pickle rebuilds them through `__reduce__`.
- `bytearray` (bindings/py_bytearray.c): a vector of bytes, no references.
  Slice assignment and deletion go through a list of its ints, so they take
  what a list takes.
- `BaseExceptionGroup`, `ExceptionGroup` and `_eg_split` (public/PyException.c).
- `all any sum enumerate zip map filter reversed sorted ascii dir help complex`
  and the iterator of `iter(callable, sentinel)` (modules/builtins_native.c).
  `enumerate`, `zip`, `map` and `filter` are iterator types with fixed ids, so
  `py_next` and FOR_ITER step them without a method lookup; FOR_UNPACK over an
  `enumerate` or a `zip` of two writes both values straight into the targets
  (`tinypy_pair_iternext2`, as `dict.items()` does). They read list items by
  index: `py_list_data` would turn a compact list into a general one for good.
  `reversed` still returns a list (the dialect; CPython returns an iterator).
- The memoizer allowed `sum`, `all` and `any` because they were pure Python
  functions; they are in its table of builtins now, marked as loops so that a
  function whose only work is one of them stays worth memoizing.

Also at start: a native bound by a signature (`py_bind`, 43 of them) ran the
whole compiler on `def <sig>: pass`; `signature_decl` (public/ValueCreation.c)
reads the plain form they all have and builds the declaration (annotations
skipped; anything else still goes to the compiler). `inspect` is
python/inspect.py over the natives of `_inspect`, compiled when imported;
array2d's `get_connected_components` is compiled when first called.

Measured (M-series, release): creating and destroying a VM 395 us -> 96 us; an
empty script 2.4 ms -> 2.1 ms of process time and 5.3 -> 4.5 MiB. Sets against
the Python class: operators 4x, literals and comprehensions 5x, membership 2x;
`for i, x in enumerate(l)` 5x, `zip` of two 8x, `map` and `filter` 5x.

Tests: `tests/471_set_native.py`, `tests/461_bytearray.py`,
`tests/766_native_builtins.py` (expected values from CPython).

**A class made after code was compiled** slowed that code for good: every
write to a type's namespace moved `VM::type_version`, and compiled guards
compare it with the value they were compiled at, as an immediate. Two changes:

- A class statement no longer moves it. Between BEGIN_CLASS and the end of the
  body nothing can hold the class (`py_TypeInfo::building`; `__subclasses__`
  skips it), so no lookup has gone through its namespace. `tinypy_type_built`
  ends that: at END_CLASS, in `type(name, bases, ns)`, and before the first
  decorator of a decorated class (the hidden builtin `@built`, which the
  compiler calls: a decorator is the first program to hold the class).
- Code whose guards carry a stale version is compiled again. Whatever bakes
  the type version (or the version of the builtins namespace) into a guard
  says so (`jit_bake_type_version`); `TinyJitCode::baked_version` records it,
  and `native_enter_at` declines the next entries of stale code (the
  interpreter runs them and refills the caches), then recompiles it
  (`reprofile_code`), at most four times per function.

Measured: a method-call loop at 36 ms stays at 36 ms after a local class
statement or a late `import functools` (it went to 74 ms), and returns to 37 ms
after a late `@dataclass`, a `namedtuple`, an attribute assigned to a class or
a name added to builtins. Test: `tests/jit/late_class_changes.py`.

## Top-level await; `with`; exits; text files and newlines (2026-12-25)

**The `with` statement** was the old dialect: `__exit__()` was called without
arguments (so the usual `def __exit__(self, exc_type, exc, tb)` failed), it was
not called at all when the body raised (a file stayed open), its result could
not suppress the exception, and there was one manager and a plain name after
`as`. It is now compiled exactly like `async with` minus the awaits
(`compile_with`): ASYNC_WITH_ENTER with argument 1 looks up `__exit__` and
`__enter__` (0: the asynchronous pair) and leaves the bound exit, the manager
and the entered value; the body is a try region; its handler calls the exit
with `(type, exception, traceback)` and re-raises unless the answer is true;
the normal path and `return` / `break` / `continue` call it with three None.
Several managers (`with a as x, b as y:`, also in parentheses) nest, and the
target is any assignment target. The exit call receives the real traceback
object (`async with` too; it was None). WITH_ENTER / WITH_EXIT stay in the
runtime for code files compiled before (code file minor version 3). A loop
around a `with` costs what it did (105 ns per iteration here: the JIT still
runs these opcodes in the interpreter). Test: `tests/521_with_statement.py`.

**Exits.** `exit()` called C's `exit()` on the spot (no `finally`, no
`__exit__`), and an unhandled `sys.exit(n)` printed a traceback and returned
1. `exit`, `quit` and `sys.exit` raise `SystemExit` (`.code`: None, the
argument, or the tuple of them); the command line (examples/main.c,
`take_system_exit`) ends quietly with the code: an int as is, None 0, a bool
1/0, anything else printed to stderr with status 1. The REPL leaves the same
way. A program that embeds the VM sees an ordinary exception and decides.

**The exception being handled, in constant time.** Every raise asks for it
(`py_raise` sets `__context__`), and `Frame__handled_exception` walked every
frame of the stack to answer "none". `VM::handled_exceptions` counts the try
entries that hold an exception (HANDLE_EXCEPTION adds one; `VM__pop_exc_info`,
`Frame__find_handler` and `Frame__delete` take theirs away), so the usual
answer needs no walk; a debug build walks anyway and asserts the counter never
says "none" wrongly. A suspended generator stopped inside an `except` keeps
its entry, so the count can be positive with nothing handled in the running
frames: then the walk happens, as before. Raise and catch at recursion depth
500: 630 ns -> 85 ns; competitive/coro-prime-sieve at 1500 primes: 1.10 s ->
0.25 s (CPython 0.18 s). An empty `try` in an interpreted loop costs 0 to 2%
more (one load and a subtraction when it ends). Test:
`tests/287_exit_and_context.py`.


**Top-level await.** `await`, `async for`, `async with` and asynchronous
comprehensions are accepted in module code (and in the code `exec` / `eval`
compile), as CPython accepts them with `PyCF_ALLOW_TOP_LEVEL_AWAIT`; class
bodies, plain functions and lambdas keep the SyntaxError. Module code is no
coroutine and there is no event loop, so nothing suspends: the wait is a call
of the hidden builtin `@await` (builtins.c), which takes the awaitable's
iterator (`tinypy_getawaitable`) and resumes it with None until it finishes;
its return value is the value of the `await`. The compiler decides where it
emits the wait (`Ctx__emit_await`: GET_AWAITABLE + AWAIT in a coroutine, the
call in module code and in outlined module loops), so no opcode, HIR or JIT
change was needed. Test: `tests/535_top_level_await.py` (expected values from
CPython in top-level-await mode).

**Text files.** A file object's C stream is always binary now; what Python
calls `newline` is done here (os.c, `io_Newline`), the same on every platform:

- Reading with the default `newline=None` is universal: `\r\n` and `\r`
  arrive as `\n` (they did not on POSIX). `newline=''` translates nothing but
  ends lines at `\n`, `\r` or `\r\n`; `'\n'`, `'\r'`, `'\r\n'` end lines
  only there.
- Writing turns `\n` into `os.linesep` by default (`\r\n` on Windows, as
  CPython and as the C runtime's text mode did before), into the given
  `newline` otherwise, and into nothing else with `''` or `'\n'`.
- `read(n)` of a text file counts characters, not bytes (it could cut a UTF-8
  sequence), `write` returns the characters written, `tell`/`seek` are byte
  offsets, and a stream opened for update repositions between a read and a
  write (C requires it; Windows enforces it).
- `os.linesep` is `\r\n` on Windows. `TINYPY_IO_LINESEP` can be defined to
  build another platform's behaviour (how the Windows path was tested on
  macOS: the whole suite passes with it forced to `\r\n`).

`tests/794_file_objects.py` wrote its fixture with the default newline and
then read it in binary, which is `\r\n` on Windows under CPython too: the
fixture now says `newline='\n'`. New `tests/795_file_newlines.py`.

Also: `repr` of bytes escapes every byte outside printable ASCII (`b'\xc3\xb1'`,
it printed the raw bytes as text) and chooses the quote as CPython does; the
source text of a compilation is copied in whole pieces instead of byte by
byte (the VM's start compiles builtins.py: about 40 us less).

Start-up cost, measured: builtins.py grew from 178 to 517 lines in the round
below (sets, `bytearray`, exception groups) and it is compiled at every start:
VM creation went from about 245 us to 395 us (a process: 2.2 ms to 2.4 ms;
+0.5 MiB). Loading those classes on first use is not possible yet: defining
any class after the JIT has compiled code bumps `VM::type_version`, which that
code checks as an immediate, so it leaves through its guards from then on
(measured: a method-call loop 36 ms -> 74 ms, for good, after one unrelated
`class` statement or `import functools`).

## Sequences, sets, exception groups, library (2026-12-24)

Another pass over everyday Python compared with CPython.

**Language and core objects.**

- Numeric literals with underscores (`1_000`, `0x_ff`, `1_0.5e1_0`): the
  lexer strips them.
- `except*` and `ExceptionGroup` / `BaseExceptionGroup` (Python classes in
  builtins.py, with `split`, `subgroup`, `derive`). The handlers of one try
  compile to one catch-all handler: what was raised is split clause by
  clause, `match, rest = _eg_split(rest, types)`, a clause runs when
  something matched, and what is left is raised again. `rest` and unnamed
  matches live in hidden names (`.eg1`, `.egm1`), deleted when the handlers
  end. `return`/`break` inside a clause are not rejected as CPython does.
- Lists and tuples order with `< <= > >=` (`tinypy_wrapper__arraycompare`;
  lists had none, tuples only `<`).
- `range` is a sequence: `len`, `in`, indexing, slicing (a range), `==`,
  `repr`, `index`, `count`, `start/stop/step`.
- `obj.__class__` (assigning it records the value in the object's namespace
  as before: the type of an object cannot change here).
- Functions take attributes (`Function::attrs`, a table made on the first
  store), and `__name__`, `__doc__`, `__module__` can be set (what
  `functools.wraps` does); `__defaults__`, `__qualname__`.
- `__init_subclass__(cls)` is called when a class statement ends
  (`reg_finish_class`).
- `hash()` uses the nearest `__hash__` in the MRO; an `__eq__` without one
  in a nearer class makes the type unhashable. Before, `__hash__` and
  `__eq__` had to be in the same class, so a subclass adding `__hash__`
  stayed unhashable.
- `slice(stop)`, `slice(start, stop)`; `iter(callable, sentinel)`;
  `__builtins__`; `ascii()`; `filter(None, it)`; `zip(strict=True)`;
  `zip()` of nothing is empty (it never ended).

**Sets and dicts.**

- `set` (still a Python class over a dict) was rewritten on a shared base
  with `frozenset` (new, hashable): comparisons (`<= < >= >`), in-place
  operators, `pop`, `issubset/issuperset/isdisjoint` over any iterable,
  `union/intersection/difference` with several arguments; the operators
  require a set on the other side, as in Python. Equality compared through
  a symmetric difference: it is now a membership scan (12 times faster),
  and `& | -` about twice as fast.
- `dict | dict`, `|=`.
- What `keys()` / `items()` / `values()` return still iterates once, but
  answers as a view: `in`, and the set operations and comparisons, computed
  on a fresh set of the dict's keys or items (`dict_view_as_set`).

**Numbers, text, bytes.**

- `int.to_bytes`, `int.from_bytes` (any size, signed), `bytes.hex`,
  `bytes.fromhex`, `bytes(n)`, `bytes(text, encoding)`, `bytes(iterable)`,
  `__bytes__`; `bytearray` (a Python class over a list of ints).
- `str.translate`, `str.maketrans`.
- `repr` of a complex number as Python writes it (`(1+2j)`, `2j`).

**Modules.**

- `math`: `hypot dist sinh cosh tanh asinh acosh atanh prod comb perm isqrt
  lcm tau`.
- `random.sample`, `random.randrange`.
- `os.path`: `basename dirname split splitext join isabs normpath abspath
  isfile isdir getsize`; `os.sep linesep name getenv listdir mkdir rmdir
  rename`.
- `sys.version_info` (3.12: the Python the language follows), `maxsize`,
  `path`, `byteorder`.
- `functools`: `wraps update_wrapper total_ordering cmp_to_key
  cached_property`.
- `enum.auto()` (one more than the largest value the class body has bound).
- `typing.NamedTuple` as a base class (through `__init_subclass__`).
- `heapq.nlargest nsmallest merge`.
- New Python modules: `copy` (`copy`, `deepcopy` with cycles), `string`
  (constants, `capwords`, `Template`), `textwrap` (`dedent indent wrap fill
  shorten`).

Tests, run under CPython too: `tests/765_library_forms.py`,
`tests/286_exception_groups.py`. `tests/710_cmath.py` asserted the old repr
of complex numbers.

Left: `keys()` views are consumed by iteration (a second `for` over the
same view object is empty); `functools.wraps` of a native function keeps
the wrapper's name (natives have no `__name__`); `json` is `JSON` here.

## exec scopes, subclasses of list and tuple, library forms (2026-12-24)

**`exec` cannot rebind the caller's locals** (user decision, CPython's
behaviour). Code run by `exec`/`eval` on a function's locals reads them, and
everything it binds goes to the dict of that call (`reg_store_name` never
writes a frame slot; `reg_load_name` looks in that dict first; `locals()`
inside the code shows both). `del` of a function's local is accepted and
changes nothing. `global x` is allowed in exec'd code (`Ctx__dynamic_name`:
only undeclared names at the top level of dynamic code are LOAD_NAME /
STORE_NAME). At module level `exec('x = 2')` still binds the module's `x`,
as in CPython: there the locals are the globals. Tests that asserted the
write-through were changed: `tests/660_eval.py`, `tests/672_exec_frames.py`
and four `tests/hir_*.py` (the optimizer cases about a local "rebound by
exec" now check that it is not).

**Classes derived from `list` and `tuple`.**

- `list`: the instance is a list with a namespace next to it
  (`list__new__` for a subclass). `list.__init__` exists for subclasses
  (`super().__init__(items)`) but list's own construction never looks it up
  (`tinypy_tpresolvemagics`), so `list(x)` stays one native call with its
  call cache.
- `tuple`: the instance is a tuple object of the derived type
  (`tuple_alloc`); its slots are the items, so it has no room for instance
  attributes (properties and methods work).
- The natives that compared types exactly accept the subclasses
  (`tinypy_arrayview`, `tinypy_arraycontains`, equality, `+`, `*`, `<`);
  code that tests for the exact type takes its generic path for them. The
  collector already finds the layout through the base chain; the instances
  are neither moved nor barriered (not Python-layout types).
- `namedtuple` is now a tuple subclass with a property per field.
- `type(name, bases, namespace)` (`RegVM__make_class`, sharing
  `reg_create_class` / `reg_finish_class` with the class statement).

**Forms that were missing.**

- `f'{x=}'`, with spaces, conversions and specifications
  (`TK_FSTR_DEBUG` carries the text of the field).
- Zero padding goes through the digit groups: `{:010,}` is `00,001,234`.
- `sum(iterable, start)`, `map(f, a, b, ...)` (the one-iterable generator is
  unchanged: `map` dispatches to it), `min/max(..., default=)`.
- `sys.stdin/stdout/stderr` (stdout through the embedder's print callback),
  `sys.exit`, `print(..., file=, sep=None, end=None)`.
- `dataclasses`: `field(default=, default_factory=, init=, repr=,
  compare=)`, `@dataclass(frozen=, order=, eq=, ...)`, `fields`, `asdict`
  (recursive), `astuple`, `replace`, `is_dataclass`, `__post_init__`,
  `__match_args__`, mutable defaults rejected. The fields are fixed when the
  class is decorated (they were recomputed from the annotations on every
  call).
- `itertools` (Python source, `python/itertools.py`): `count cycle repeat
  accumulate chain compress dropwhile takewhile filterfalse groupby islice
  pairwise batched starmap tee zip_longest product permutations combinations
  combinations_with_replacement`. `groupby` delivers each group whole.
- IndexError says what CPython says (`list index out of range`...).

Tests, run under CPython too: `tests/764_builtins_forms.py`,
`tests/402_builtin_subclasses.py`, `tests/156_match_classes.py`.

Left: instances of a tuple subclass cannot hold attributes; `print(file=)`
writes the whole line with one `write`; `re`.

## Classes anywhere, format specifications, mappings (2026-12-24)

A second pass over what the probes against CPython turned up.

**Classes inside functions and inside classes** were syntax errors. A class
body still runs inline in the code that contains it, storing through
`VM::curr_class`; what changed is where that can be.

- In a function the finished class is bound like any name (`END_CLASS` with
  the name `@` binds nothing; a `STORE_FAST` or `STORE_CLASS_ATTR` follows).
  Its methods are nested functions, so they capture the function's locals
  through the capture tables, and a method naming its own class gets the
  cell that the late binding needs.
- A class body inside a function reads a name from the class if the body
  binds it anywhere (`Ctx::class_names`; the loads are rewritten to
  `LOAD_CLASS_GLOBAL` when the body ends), from the function otherwise.
  That is Python's rule: `y = x; x = 10` in a class body does not see the
  function's `x`.
- `VM::curr_class` became a stack (`outer_classes`, 15 deep): a class inside
  a class, and a class statement run by code that a class body calls (an
  import, a function with a local class). Before, the second case left the
  outer body with no class to store into and stopped on an assertion.
- A function gets `clazz` (what `super()` reads) when the class body running
  *in its own frame* defines it, not whenever some class is being defined.
- Types are numbered with 16 bits and never freed: the class statement
  raises `RuntimeError("too many classes created")` at the limit. A local
  class in a function called tens of thousands of times reaches it.
- `x += 1` in a class body is allowed; `return` there is a syntax error.

**`__eq__` without `__ne__`** was a TypeError at the end of the class
statement. `END_CLASS` gave such a class a `__ne__` that negated whatever
`__eq__` the instance's type had (`reg_ne_from_eq`); since 2026-12-25 that is
what `object.__ne__` itself does, and nothing is added to the class.

**Format specifications** (`format_with_spec`, operators.c). f-strings took
`[fill]align width .precision` with the types `f d s`, and `!r`;
`str.format` took positional fields only.

- The whole mini-language: fill/align (`< > = ^`), sign, `#`, `0`, width,
  grouping (`,` `_`), precision; integers `b c d o x X n`, floats
  `e E f F g G n %`, strings `s`. Numbers are rendered in buffers on the C
  stack, fixed-point through `c11__f64_to_fixed`: a field such as `{x:.2f}`
  costs 23% less than before.
- A class's `__format__` is honoured (`tinypy_format_spec`), also for a
  plain `{obj}`. Types without one still accept a specification and format
  their `str()`; CPython raises for those.
- f-strings: `!s` and `!a`; `:`, `}` and `!` end a field only at its own
  bracket depth (`Lexer::fstring_level`), so `{items[1:]}` and
  `{d["k"]}` work; a specification may hold fields (`{x:{width}.{digits}f}`:
  the lexer splits it into partial `TK_FSTR_SPEC` tokens around the nested
  expressions and the field compiles to `@format(value, spec)`).
- `str.format`: keywords, `{0.attr}`, `{a[key]}`, conversions, nested
  fields, `format_map`; `format()` builtin.

**Mappings and sequences.**

- Slice assignment `a[i:j] = iterable` and extended slices, `del a[::k]`
  (`list_assign_slice`).
- `obj.__dict__` is a mapping: `keys values items len iter in == repr copy
  update pop setdefault`, and lists the attributes in the order they were
  set (`ShapeStorage__apply` walks the shape path oldest first). `vars()`.
- Any object with `keys()` is a mapping for `dict(x)`, `d.update(x)`,
  `{**x}` and `f(**x)` (`tinypy_dict_merge`; `**x` is turned into a dict at
  UNARY_STAR, where the argument is evaluated). Dict subclasses compare
  equal to each other.
- `sort(reverse=True)` is stable (it reversed the result of an ascending
  sort, and with it the order of equal items).
- `tuple.index`, `tuple.count`; `int.real/imag/numerator/denominator`,
  `conjugate()`, `float.is_integer()`; `dict.setdefault`; `dict.pop(key)`
  of a missing key raises KeyError (it returned None);
  `functools.lru_cache(maxsize=None)` and `functools.cache`.
- `collections.Counter` is a dict subclass with `most_common`, `elements`,
  `update`, `subtract`, `total` and `+ - & |` (it was a function returning a
  dict); `OrderedDict`; `namedtuple`. A class's `__name__` can be assigned.
- `exec` on a function's locals may create names: they live in a dict of
  that call (a slot under the `tp_locals` value, `TINYPY_LOCALS_OVERFLOW`),
  visible to the exec'd code and to an exec inside it, and gone afterwards.
  (Assigning an existing local still wrote through to the function then;
  the section above ends that.)
- `async for` and `await` in list/set/dict comprehensions: the comprehension
  is a coroutine of its own, awaited where it stands.

The Python library sources in `src/common/_generated.c` are regenerated per
module with the same escaping the missing `prebuild.py` used.

Against the previous binary: benchmark suite geomean 0.998, competitive
scripts unchanged; an f-string with three specifications 23% faster,
`str.format` 3 to 7% slower (it now takes keywords: a tuple and a dict per
call), an f-string field holding an instance of a Python class 6% slower
(the `__format__` lookup).

Tests, run under CPython too: `tests/401_local_classes.py`,
`tests/047_format_spec.py`, `tests/763_slices_dicts_exec.py`,
`tests/534_async_comprehensions.py`.

What was left here (subclasses of `list` and `tuple`, `type()` with three
arguments, `f'{x=}'`, the builtins' missing forms, `sys.stdout`,
`dataclasses.field`, `itertools`) came with the section above.

## Lexical scopes: closures, comprehensions, `nonlocal` (2026-12-24)

A nested function used to get, when it was created, a copy of every local of
the enclosing frame (`FastLocals__to_namedict`) plus its own name. So it saw
the values of that moment and nothing else:

    def outer():
        def get(): return v       # NameError: v did not exist yet
        v = 5
        return get()

    def odd(n): ...               # two nested functions could not call
    def even(n): ... odd(n - 1)   # each other; a third level saw nothing
                                  # of the first; a decorated function
                                  # called its undecorated self

and there was no `nonlocal`. Generator expressions already had real cells
(`MAKE_CELL`, `*_DEREF`, `STORE_CLOSURE`); that machinery now serves every
function.

**Resolution** (`finish_captures`, when a scope ends: only then are all its
bindings known, and all the names its nested functions left free).

- A name bound anywhere in a function is local in all of it: a read compiled
  before the first binding (`LOAD_NONLOCAL`) becomes `LOAD_FAST`, so it sees
  the value a previous loop pass assigned, or raises `UnboundLocalError`.
- The other `LOAD_NONLOCAL`s of a nested function are its free names. Each
  is requested from the enclosing scope (`Ctx::capture_requests`, with a
  read/write flag), which answers when it ends. The answer is one
  `FuncCapture {name, slot}` in the nested `FuncDecl`: a local slot of the
  defining frame, `FUNC_CAPTURE_OUTER` (the defining function receives the
  name itself, from further out), or nothing at all when no function scope
  binds the name: it is a global, and the nested code, already projected, is
  patched to `LOAD_GLOBAL` (`child_uses_global`).
- `LOAD_FUNCTION` (`reg_capture`) builds the closure from that table: no
  parsing of trailing operations, no name lookups in the frame, and no
  closure at all for a nested function without free names. Such a function,
  and every global read of the others, now uses the global inline cache;
  before, any nested function looked its globals up by name on every read.

**Cell or value.** CPython turns every captured local into a cell. Here a
function with cells is opaque to the optimizer and the JIT (`MAKE_CELL` and
the `*_DEREF` operations are opaque control), so a cell is made only where
the difference can be observed: a nested function assigns the name
(`nonlocal`, or `:=` in a generator expression), or the name can be rebound
after some function captured it. The test is syntactic: every `STORE_FAST` /
`DELETE_FAST` of the slot comes before the first `LOAD_FUNCTION` that
captures it, and before the start of the outermost loop around that
`LOAD_FUNCTION` (only loops jump backwards). Parameters that are never
reassigned and values computed once, which are most captures, are copied
into the new function, and the enclosing function keeps its fast locals. A
slot that is unbound at that point never gets a value later, so an empty
cell stands for it and reading the name raises. A plain `def f` whose body
calls `f` captures the function being created (`FUNC_CAPTURE_SELF`); a
decorated one, or two functions calling each other, need the cell and get it.

`nonlocal x` marks the name `NAME_CLOSURE`: `LOAD_NONLOCAL` /
`STORE_CLOSURE`, `del` stores an empty value. `binding_scope` applies
`global` and `nonlocal` to `def`, `import`, `with ... as` and
`except ... as`, which used to bind a local whatever was declared.

The optimizer may keep a local out of its slot (scalar banks) across a
`LOAD_FUNCTION`; `reg_capture` stores it back first
(`RegVM__force_frame`) when a captured slot is one of those. The JIT's loop
liveness counts `LOAD_FUNCTION` as reading every register.

**Comprehensions.** List, set and dict comprehensions took one `for` and one
`if`, and their target was an ordinary variable of the enclosing scope: it
overwrote a variable of the same name and stayed behind, at module level as
a global.

- Any number of `for` / `if` clauses (`GeneratorClause`, shared with
  generator expressions; one emitter, `emit_comp_clause`). With one clause
  the result stays on the stack under the iterator, exactly the operations
  emitted before. With several it lives in a hidden local (`.1`) and is
  pushed for each element, so `LIST_APPEND` / `SET_ADD` / `DICT_ADD` keep
  their fixed layout.
- Inside a function the loops stay inline, and the targets get hidden locals
  of their own (`comp_scope_push`: `.x`, or `..x` under a comprehension that
  already has a target `x`). While the comprehension is emitted the name
  means that slot (`Ctx::comp_vars`, consulted by `NameExpr`); the first
  iterable is emitted before. `locals()` skips the dotted names.
- A comprehension becomes a function of its own, called with the first
  iterator like a generator expression (`compile_scoped_comp`), in two
  cases, both decided by looking ahead (`comprehension_ahead`): at module or
  class level, where there are no fast locals for the targets; and when it
  creates functions (a lambda, a generator expression in parentheses), which
  capture its targets through cells of that small function instead of
  turning the enclosing function opaque. A module-level comprehension runs
  on fast locals instead of globals (2 million elements: 11.6 to 6.3 ms).

**`_` is a name.** Every store to `_` was compiled as a discard, so reading
it was a NameError (`_ = f()`, `[_ for _ in xs]`, `a, _ = pair; use(_)`).
It is stored like any name; where nothing reads it, the stores become the
`POP_TOP` they were: a local `_` (or a comprehension target `_`) with no
`LOAD_FAST` and no capture, when its function ends; the global `_` of a
module in which no code reads it (`underscore_read`), when the module ends.
The latter cannot see readers outside the file (`from m import _`); a
module that only stores `_` does not publish it.

**`except ... as e`** unbinds `e` when the handler completes normally
(`e = None; del e`), as in Python.

Compiled files carry the captures: `CODEOBJECT_VER_MAJOR` is 3, older files
are rejected (they have no capture tables).

Measured against the previous binary: creating a closure 2.2 times faster
(4.8 times in a function with a dozen locals: only the captured names are
copied), a global call from a nested function 27% faster, reading a free
variable and calling a nested recursive function the same; comprehensions
in functions the same, one that sorts with a lambda key 10% faster, one
with a generator expression inside 3% slower (its own call). Benchmark
suite geomean 0.995, competitive scripts unchanged.

Tests, all run under CPython too: `tests/431_closure_cells.py`,
`tests/432_nonlocal.py`, `tests/071_comprehension_scopes.py`,
`tests/166_expression_forms.py`, `tests/jit/closure_captures.py`,
`tests/165_local_scope.py`.

Not done: free variables are still read by name from the closure table (an
indexed load would be faster); `del` of a nonlocal that is already unbound
does not raise. (Classes inside functions and `async` comprehensions came
with the next section.)

## match: Python's patterns (2026-12-24)

`match` was a hard keyword (`match = pattern.search(s)` was a syntax error),
a bare name in a `case` was compared by value, `case 1 | 2` compared with 3
and `case int():` compared with 0.

- `match` is a keyword only where it starts a match statement
  (`soften_match`, over the token list: first in a logical line that ends in
  `:` and is followed by an indented `case`).
- A bare name captures and matches anything; a dotted name is a value
  (`case Color.RED`). At the top of a case a capture is a plain store.
- Or-patterns (`TINYPY_PATTERN_OR`); the alternatives bind the same names
  and share their capture slots (`Compiler::pattern_reuse`).
- Class patterns (`TINYPY_PATTERN_CLASS`, `match_class_pattern`):
  `Point(x=0, y=yy)`, positional sub-patterns through `__match_args__`, and
  the builtin types that match their one positional sub-pattern against the
  subject itself (`int(n)`, `str() as s`).
- Nothing is left of the old dialect: a pattern that is not one of
  Python's forms (`case x + 1:`) is a syntax error, `None`/`True`/`False`
  match by identity, and a case after one that matches anything is rejected
  with CPython's message. `tests/153_match_case.py` documented names and
  calls as values; it now tests the same equality rules through dotted
  names.

Tests: `tests/156_match_classes.py`, `tests/153_match_case.py`,
`tests/155_match_patterns.py`.

## Smaller differences removed (2026-12-24)

- `open(file, mode='r', buffering=-1, encoding=None, errors=None,
  newline=None)`: the mode has a default and the keywords are accepted
  (text is UTF-8 whatever `encoding` says). File objects gained `readline`,
  `readlines`, iteration by lines, `writelines`, `closed`, `name`, `mode`,
  `seek(pos)` with one argument (returning the position) and a destructor
  that closes the file; they kept pointers into the path and mode strings,
  now copied. A missing file raises `FileNotFoundError`.
- `%` formatting (`str__mod__`): flags `-`, `0`, `+`, space, `#`; width and
  precision, also as `*`; conversions `d i u o x X e E f F g G c s r a`;
  `%(key)s` with a dict. Before: `%s %d %i %f %r` without any modifier.
- `__file__` in the main script and in imported modules.
- `a if x else b if y else c` (was "nested ternary expressions without `()`
  are ambiguous"); adjacent string literals are one literal; `pow()`.

Test: `tests/794_file_objects.py`, `tests/166_expression_forms.py`.

## Exception classes (2026-12-24)

A class derived from `Exception` could not hold an attribute ("cannot set
attribute"), and of the builtin exceptions only `Exception`, `BaseException`
and `StopIteration` could be subclassed.

- **Instance attributes** (`_py_BaseException__new__`). Exceptions are
  native objects (a `BaseException` struct). Instances of a class made by a
  `class` statement (`py_TypeInfo::class_statement`, set at BEGIN_CLASS) are
  now allocated with a namespace next to it; the builtin types stay bare,
  they are raised all the time.
- **Attributes on a builtin exception instance** (`BaseException::attrs`):
  `err = ValueError('x'); err.code = 3`. The first store creates a hidden
  object that holds them; until then the instance pays one nil field.
  Generic attribute access reaches them last (`py_TypeInfo::is_exception`
  and no namespace, in `tinypy_object_getattr/setattr/delattr`), after the
  type's own names, so unlike a real namespace they never shadow a method of
  the type. `__dict__` shows them. No inline cache: about 55 ns per access.
- **An empty NameDict allocates nothing** (`NameDict__no_items`). Every
  namespace started with a 4-entry table; it now points at one shared empty
  bucket until the first name is stored. An exception class that sets no
  attribute pays no allocation for being able to (raising one: +6% over
  before, it was +11% with the table), and so does every other object with a
  namespace it never uses.
- **The builtin exceptions are open and follow CPython's hierarchy**
  (`vm.c`). New `LookupError` (IndexError, KeyError) and `ArithmeticError`
  (ZeroDivisionError, OverflowError); RecursionError and NotImplementedError
  under RuntimeError, PermissionError and TimeoutError under OSError,
  UnboundLocalError under NameError. This reorders `py_PredefinedType`
  (bases are created first). Twenty more names exist without a fixed index:
  ModuleNotFoundError (now what a missing module raises), EOFError,
  FileNotFoundError and the other OSError ones, UnicodeError and its two,
  the Warning family, `IOError`/`EnvironmentError` as OSError. A class may
  list several exception bases (`class E(AppError, ValueError)`): they share
  BaseException's layout.
- **The native base need not come first** (`reg_begin_class`):
  `class E(Mixin, ValueError)`, and `class D(Mixin, dict)`. The one native
  base gives the instance layout and destructor wherever it stands; it is
  `py_TypeInfo::base` and `__base__`, as in CPython, while `__bases__` and
  the MRO follow the order written. Two different native layouts are still a
  TypeError. A class with several bases now also takes `__setattr__`,
  `__getattribute__`, `__del__` hooks from any of them at creation.
- **Arguments** (`exception_store_args`). Any number: `args` stays the
  single value for one argument (what C raises with and what StopIteration
  carries) and is a tuple when `args_many`. A Python class gets them stored
  by `__new__`, so an `__init__` that never calls `super().__init__` still
  leaves `args` and `str()` as CPython does. `args` can be assigned.
- **Chaining.** `raise X from Y` compiles to `raise @raise_from(X, Y)`, a
  hidden builtin that returns the instance with its cause; `__cause__`
  (assignable), `__context__` (the `inner_exc` that already existed),
  `__suppress_context__`, and the traceback's "direct cause" text.
- **Traceback objects** (`tp_traceback`, `Traceback`). The frames still live
  in the exception (`stacktrace`, at most 7); reading `__traceback__` copies
  them into a chain of `traceback` objects, outermost first, with
  `tb_lineno`, `tb_next` and `tb_frame` (`f_lineno`, `f_code.co_filename`,
  `f_code.co_name`). None before the exception was raised. Each read makes a
  new chain, so `e.__traceback__ is e.__traceback__` is False. Assigning it,
  or `with_traceback(tb)`, replaces the recorded frames by the chain's (None
  clears them). `sys.exc_info()`, `sys.exception()`, and in `traceback`:
  `format_exception`, `print_exception` (one argument or the old three),
  `format_tb`, `print_tb`, `extract_tb` (plain 4-tuples).
- **`add_note`** appends to the `__notes__` list attribute, creating it; the
  notes print after the message, one per line.
- **`repr` of a string** picks double quotes when the text has a single
  quote and no double one, as CPython: `repr(ValueError("can't"))`.

Raising and catching a builtin exception costs 1-4% more (the new fields),
startup the same within 6 us. Tests: `tests/284_exception_classes.py` and
`tests/285_exception_extras.py`, also run under CPython; three probes of 129
cases agree with CPython on 127, the rest being a nested class (not allowed
anywhere) and the wording of one error.

## small_map against the sorted-vector map, at 16 inline entries (2026-12-24)

The experiment: move the users of the old map (`c11_smallmap_*`, a sorted
vector with binary search) to `small_map` with 16 inline entries, on the
theory that smaller inline capacities lost because NEON never ran. Measured
in tree copies; what stayed in the tree are the three bullets marked Kept.

- **Where small_map's time goes** (name -> int, warm, ns per hit):

  | Entries | old | small_map, inline scan | small_map, hashed |
  |---|---|---|---|
  | 1-4 | 2.3-2.9 | 0.8-2.0 | |
  | 8-15 | 3.8-5.3 | 2.5-3.5 | 10-13 (when N < entries) |
  | 16 | 4.8 | | 10.8 (inline tags, NEON) |
  | 32-256 | 6.2-8.8 | | 11-12 (heap) |

  Below `SMALL_MAP_LINEAR_THRESHOLD` (16) an inline map is scanned, with no
  SIMD at any capacity, and that is its fast mode. The tagged modes (inline
  at 16+ entries, heap beyond N) cost about 11 ns whatever the size, NEON
  included: the time is the block hash, four AES rounds for an 8-byte key,
  and the generic probe. Capacities of 2, 4 and 8 lost because every map
  past N entries paid that, not for lack of NEON.
- **As proposed, 16 inline** (`varnames_inv`, `names_inv`, `kw_to_index`,
  the line profiler's table): keyword calls 3-22% faster for functions with
  2 to 12 defaults, equal or slower from 16, compiling many small functions
  5-9% slower, closure creation 4% slower (iteration goes through the
  generic `small_map__next`), suite neutral, about 600 bytes more per
  function (three maps of 296 bytes against 24 plus a 64-byte block each).
  Not adopted.
- **Shapes** have no map: `Shape__lookup` walks the transition chain. A
  table in every shape (small_map, 16 inline) is neutral up to 8 attributes
  on the paths that miss the inline caches (megamorphic reads,
  `getattr`/`setattr`), 5-18% faster at 12-16, 25% at 32, 2x at 64; creating
  shapes costs 4% more up to 16 attributes and 28-53% more at 32-64, and a
  Shape grows from 48 to 344 bytes. Not adopted; what was is the next bullet.
  Inline caches hold a guard and a slot per site, no map.
- **Kept: wide shapes get a name table on demand** (`shape.c`, `WideShape`).
  A shape with more than 16 slots is allocated with a tail (72 bytes instead
  of 48); after 8 lookups that walked its chain it gets a name -> slot hash
  table (open addressing over the interned name pointers, half full at most,
  10 bytes per bucket, immutable). The table is built at the deepest shape
  below the one that asked and shared with every wide shape above it: slots
  are handed out in order, so a descendant's table holds an ancestor's names,
  the ones with a slot below its `slot_count`. One table per chain, not one
  per shape, and creating shapes costs what it did. Lookup itself: 3.7-6 ns
  for a hit and 1.6 ns for a miss at any width, against 5 ns (17 slots) to
  99 ns (256) for the walk. Narrow shapes pay one compare (0.25 ns).

  | Attributes | megamorphic read, `getattr`, `setattr` | objects built with `setattr` |
  |---|---|---|
  | up to 16 | same (0.97-1.03) | same |
  | 17 | 13-18% faster | same |
  | 24 | 25-32% | 14% |
  | 32 | 37-43% | 28% |
  | 64 | 59-66% | 56% |
  | 128 | 4.5-5x | 4x |

  The newest attribute is checked before the table, as the walk found it at
  once. Suite and competitive unchanged. Test: `tests/414_wide_shapes.py`
  (objects stopping at different points of one chain, growing later,
  branches, rebinding and deleting, megamorphic sites, a subclass's arena).
- **Kept: word keys hash with one multiply** (`sm_word_hash`). Keys of 8
  bytes or less skip the AES block hash, and the generic code compares
  8-byte keys without calling memcmp. Hashed lookups 11 -> 7.4 ns. Existing
  users: chunked_array2d reads 15-17% faster and builds 6-9% from 256
  chunks, `pickle.dumps` of large structures 9-20%.
- **Kept: keywords are matched by scanning the defaults** (`prepare_py_call`).
  Up to 16 parameters with a default, the keyword is looked for in
  `FuncDecl::kwargs` itself instead of `kw_to_index`: the same gain the
  inline map gave, with no memory. Calls passing two keywords: 9% faster
  with 2 defaults, 15-19% with 4 to 16.

Found on the way: `pickle.loads` builds every container on the value stack
without checking it, so a list of more than about 16,400 elements overruns
the stack and crashes (old binaries too).

## Parameter kinds, star unpacking and keyword constructors (2026-12-24)

Keywords for parameters without a default already bound (`def f(a, b)`,
`f(b=1, a=2)`: functions, methods, constructors, lambdas). What was missing
around it, each checked against CPython:

- **Parameter kinds** (`_compile_f_args`, `prepare_py_call`). A default
  before `*args` (`def f(a, b=1, *rest)`), keyword-only parameters after a
  bare `*` or after `*args`, with or without a default (`def f(a, *, b,
  c=7)`), and positional-only ones (`def f(a, b, /)`). `FuncDecl::kwargs`
  still holds every parameter that is not a plain positional one; its first
  `kw_positional` entries were declared before `*` and take positional
  values, the rest are keyword-only, `FuncDeclKwArg::required` among them
  when they have no default. `FuncDecl::posonly` counts the parameters before
  `/`: no keyword binds them, so their names stay free for `**kwargs`. Only
  functions without defaults and stars are `FuncType_SIMPLE`, so the fast
  call paths do not see any of this. `inspect.signature` reports the five
  kinds and prints `/` and `*`. Code files are 2.2 (two more fields per
  function); 2.1 files still load.
- **`*x` in a call takes any iterable** (`reg_star_iterable`). One that is
  not a list or tuple is expanded into a list by UNARY_STAR, where the
  argument is evaluated, so before the arguments after it, as in CPython;
  CALL_VARGS still only meets lists and tuples.
- **Displays with `*x` / `**x`** (`SequenceExpr__emit_unpacked`). `[*a, b]`
  built a list holding a `star_wrapper` object, and `{**a, **b}` did not
  compile. A display with starred items is now a call of a hidden builtin on
  its pieces, each starred value and one tuple (dict) per run of plain items:
  `[a, *b, c, d]` is `@list((a,), b, (c, d))`, `{**a, 'k': v}` is
  `@dict(a, {'k': v})`; `@tuple` and `@set` likewise. Nothing new for the
  HIR, the register code or the JIT: they see a global load and a call. A
  call takes 32 pieces; a longer display feeds each result to the next call.
  `**` outside dict displays and calls is a SyntaxError.
- **Keywords past a native `__new__`** (`VM__vectorcall`). `class
  Config(dict): def __init__(self, name, debug=False)` could not be built
  with `Config('x', debug=True)`: the keywords went to dict's native
  `__new__`, which takes none. When the type has an `__init__`, a native
  `__new__` now only gets the positional arguments and `__init__` binds the
  keywords (or rejects them, when it is native too).
- **`dict(...)` and `dict.update(...)`** (`tinypy_dict_merge`). They took a
  list of 2-tuples (or a dict, for update). Now a dict or any iterable of
  pairs (`dict(zip(keys, values))`, a generator, `d.items()`), and keywords
  as further items (`dict(a=1)`, `dict(d, a=1)`, `d.update(a=1)`): the two
  natives get their keywords in `VM__vectorcall`, set after the positional
  source.

| Form | Before |
|---|---|
| `def f(a, b=1, *rest)` | SyntaxError "*args should be placed before **kwargs" |
| `def f(a, *, b)`, `def f(a, *args, b)`, `def f(a, /)` | SyntaxError |
| `f(*range(3))`, `print(*generator)` | TypeError "*args must be a list or tuple" |
| `[*a, *b]`, `(*a, 1)`, `{*a}` | a `star_wrapper` object inside the result |
| `{**a, **b}` | RuntimeError (operand count) |
| `dict(a=1)`, `dict(other)`, `dict(zip(k, v))`, `d.update(a=1)` | TypeError |
| `Config('x', debug=True)` on a class derived from dict | TypeError "nativefunc does not accept keyword arguments" |

Left as found: a class derived from `Exception` cannot hold instance
attributes ("cannot set attribute") and the other builtin exceptions are not
acceptable bases; several builtins take fewer forms than CPython's
(`int(s, base=2)`, `round(x, ndigits=2)`, `sum(it, start=0)`,
`min/max(default=)`, `map` over several iterables, `dict.fromkeys`); `**x`
in a call needs a dict, and a key repeated across two `**` dicts is not
reported; a stray `*x` outside calls and displays still evaluates to a
wrapper instead of being a SyntaxError.

Tests: `tests/164_parameter_kinds.py`, `tests/443_star_unpacking.py`,
`tests/085_dict_sources.py`, all three also run under CPython.

## Pure methods are memoized too (2026-12-23)

Automatic memoization (below, 2026-12-09) left every method out, as Napalm's
does ("receiver-bearing methods have hidden inputs"): reading `self.m`
counted as attribute access, and `self`, an object, could never be a key.
Now a method that only calls methods on `self` is memoized like a function.

- **The receiver** (`FuncDecl::memo_receiver`, `memo_analyze_body`): a first
  parameter the body only uses as `self.m(...)` (LOAD_FAST then LOAD_METHOD,
  with no branch reaching that LOAD_METHOD) is the receiver, not part of the
  key. Reading it otherwise (`self.x`, passing or rebinding it) together with
  such calls makes the method impure.
- **Resolved per receiver class** (`memo_resolve`): the table belongs to the
  class of its first receiver. Each `self.m` is looked up through that class's
  MRO as `tinypy_loadmethod` does, and must be a pure function, which is then
  resolved bound to the same receiver, or a staticmethod of one. The class
  must be a plain Python class with no `__getattribute__` of its own. Any type
  namespace write (`type_version`) redoes the resolution, so a method rebound
  to an impure function switches the table off.
- **Receivers checked on every call** (`memo_receiver_ok`): exactly that
  class (subclass instances run the call), and no instance attribute named
  like a method called on it. Shapes are immutable, so one receiver shape
  known to have none of those names is remembered and the check is a pointer
  compare.
- **`Class.m(...)`** on a class read from globals (a recursive staticmethod):
  the global is a dependency like any other, the method is resolved unbound
  through the class.
- **Keys from what is read**: parameters the body never reads are not part
  of the key (`FuncDecl::memo_key`), so `def area(self, r)` that ignores `self`
  is keyed on `r`, and so is a classmethod that ignores `cls`.
- **Worth a lookup**: a function without a loop is memoized only if it calls
  a Python function, itself included. A body whose only calls are builtins
  (`abs(a - b)`) is cheaper than the lookup; such a method had become a
  candidate once `self` left the key, and its table cost `inline_builtins` 4%
  (2048 calls without a hit, its caller's compile deferred meanwhile).
  Decided at the first call, when the calls are resolved.

| Call | Before | Now |
|---|---|---|
| `s.fib(27)`, recursion through `self` | 15.5 ms | 0.03 ms |
| `Solver.sfib(27)`, staticmethod through its class | 29.7 ms | 0.03 ms |
| `s.area(300)` from a loop, `self` unused | 194 ns | 31 ns |

The benchmark suite does not change: its methods read their instance state.
Tests: `tests/jit/auto_memo_methods.py` (recursion through `self` and through
the class, mutual recursion, a subclass overriding a called method either way
round, an instance attribute shadowing one, a method rebound in the class to
a pure and to an impure function, impure methods, a rebound class global,
classmethods, exceptions, defaults and keywords, `__getattribute__`, a class
deriving from a native type).

## nbody: destructuring loops, compact lists and float power in native code (2026-12-22)

`competitive/nbody.py` ran in 860 ms against LuaJIT's 35 ms. The JIT
statistics (`TINYPY_JIT_STATS=1`) showed about 110 helper calls per outer
iteration, 55 million in all: the nested `for (([x1, y1, z1], v1, m1),
...) in pairs` destructuring, `** -1.5`, and the whole second loop
(`r[0] += dt * vx`), whose ops never got a type profile because the
function was compiled while that loop had only run as helper steps.

- **FOR_UNPACK fused natively** (`emit_iter_unpack_native`): an exact
  list iterator over a list of values whose next item is a tuple, or a
  general list, of the expected length advances in place and copies the
  fields straight into the targets, skipping the UNPACK_SEQUENCE that
  follows. Every check runs before the index moves; anything else (another
  iterator, a compact or short item, errors) takes the previous helper.
- **UNPACK_SEQUENCE of compact lists** (`emit_unpack_into`): int/float
  storage is boxed on the way (the header word is the item type); bool
  lists stay with the interpreter. Native tuple/list unpacking was already
  there for general storage.
- **Island LOAD/STORE_SUBSCR on compact lists** (`emit_list_subscr`): the
  8-byte payload is boxed/unboxed; a store of another type misses (the
  interpreter generalizes the list).
- **`**` with floats**: `JIT_OP_POW_F64`, a region/island op like float
  `//` and `%`, calls `dmath_pow` directly (the same function the builtin
  uses, so results are bit-identical); `tinypy_number_pow_native` checks
  the builtin is intact. The per-opcode emitter has the same fast path
  (`emit_pow_float`) outside regions. It never raises for floats (TinyPy
  returns inf for `0.0 ** -1.5`, where CPython raises: a known gap).
- **Helpers record types; code recompiles once with the profile.** Native
  code never profiled, so a loop compiled before its sites saw types kept
  calling `reg_jit_binary`/`reg_jit_load_subscr`/`reg_jit_store_subscr`
  forever. Those helpers now record the type pair at their site, and
  `tinyjit_helper_step` counts type-dependent helper steps (arithmetic,
  comparisons, subscripts): after 4096 the next entry recompiles the
  function (`reprofile_code`) if `typed_site_count` grew since compilation
  (islands or exact-container subscripts the profile now types); otherwise
  the code is marked and never retried. `reprofiled=` in the stats line.
  Without the gate, `inline_builtins` recompiled four times for nothing
  (+23%); with it, only functions whose helpers are about types pay one
  compile.
- **Result**: nbody 859 -> 604 ms (hyperfine), 24x -> 17x LuaJIT. Of the
  remaining time ~13% is `dmath_pow`, ~10% the two `GET_ITER` iterator
  allocations per outer iteration, the rest native code that still
  enters and leaves the arithmetic region every pair: the destructuring
  `for` is a region *effect*, not a region loop head, so its values are
  boxed through the frame each iteration (28 deferred writes). Making
  FOR_UNPACK a region loop head with typed field loads is the next step
  towards LuaJIT, a region-builder project. A flat-lists variant
  (`scratchpad nb_flat.py`) exposed another pre-existing limit: the inner
  loop's region fails (`conflict=`) because every global list is loaded
  into the same temporary register before each subscript, and the loop
  then side-exits at every LOAD_SUBSCR (1.3 s). Worth its own round.
  The benchmark suite against the binary before this round: JIT 1.004
  (`string_build` +6%: its one recompile, a millisecond, on an 11 ms run).
- **Tests**: `tests/jit/compact_unpack.py` (the nbody shapes: fused unpack
  over tuples and lists, compact int/float/bool items, mixed kinds and a
  length error after valid items, pow bit-equality between interpreted and
  native runs, int `**` staying integral, a compact store generalizing,
  collections in the loop), checked against CPython.

## Range loops inside regions, virtual iterators (2026-12-22)

User's pick after the nbody rounds ("meter range en las regiones"): an
inner loop no longer steps its iterator object in memory (`ITER_NEXT`) but
is iterated in registers like the region's own loop, and `iter(list)`
right before such a loop makes no iterator object at all. nbody's `advance`
is now one region (outer `for i in range(n)` as the head, the two
destructuring loops inside): 5M steps 0.52 s -> 0.43 s, 500k steps 0.06 s
(startup-bound now). nested_loops -13% on the suite.

- **One range record per loop header** (`RegionRange`, `rb->ranges[]`,
  `range_of_block`): the former `rb->range_*` singleton, now also set up for
  inner headers (`region_inner_range`) when `region_range_fits` holds for
  them: FOR_RANGE/FOR_LIST/FOR_TUPLE, or FOR_UNPACK with list iterator
  evidence; no side entry inside the loop body (one at the header itself is
  fine, `region_entry_state` loads the state there); every forward edge into
  the header from a single-successor block. The block before the header
  loads the iterator's state (`region_range_entry` with a resume state: the
  frame has pending values there; the iterator register is flushed first,
  a MOVE after GET_ITER leaves it a pending copy), the header phis carry all
  four states (`inner_written`), exits and write-backs find the range by
  state index (`region_range_of_state`). The region's own range off for
  side entries keeps its state slots so inner bases stay valid. Dicts stay
  outer-only.
- **`RANGE_LIST`**, a fourth state: the list/tuple object (RANGE_LOAD field
  1, the iterator's slot), so a side exit can make an iterator of it.
- **Virtual iterators** (`region_virtual_iter`, `region_capable` for
  GET_ITER): `GET_ITER a, b; MOVE r, a; FOR_* r` with `a` dead after the MOVE
  and `r` read only by iteration steps (`iter_register_private`) sets the
  range's states from the sequence itself (CHECK_HEADER/CHECK_TYPE, pointer
  ITEM_DATA/ITEM_LENGTH, index 0) and emits nothing for the GET_ITER and the
  MOVE. A side exit materializes the iterator in its stub
  (`TINYJIT_EXIT_RANGE_LIST` + `TINYJIT_EXIT_RANGE_VIRTUAL`,
  `tinyjit_materialize_iter`, after every other write since it calls); a
  write-back of the index at an edge (`region_store`) materializes only if
  the register is live at the edge's target and at the loop's own exit
  (`rb->flush_target`, `region_live_at`); a state whose register is dead
  where it resumes skips the entry. Both GET_ITERs of `advance` are virtual:
  no allocation left in nbody.
- **Liveness is now function-wide state** (`rb->live`, `function_liveness`):
  besides `header_dead`, a named local dead where paths join is dropped at
  the join (`region_merge`) and at inner backedges
  (`region_check_inner_backedges`) instead of written: the inner loops'
  body locals stopped reaching the frame on every iteration (the whole
  function region was slower than two regions until then). Registers the
  region's header carries in a phi (hoisted for a side entry, carried raw,
  virtual) are never dropped: the backedge must feed the phi (dropping `j`
  after an inner loop made the first attempt conflict and the retry gave up
  its hoisted check: nested_loops +90% until fixed). A CALL reads every
  register in the model (`locals()`, `f_locals`, exec/eval rebinding fast
  locals), which `escape_paths.py` enforces. The table is malloc'd
  (`rb->live`): the scratch arena is reset per attempt.
- **Pitfalls met**: `branch_targets` fills two targets and a CMP_BRANCH also
  falls through (a `targets[2]` overflow the debug build's stack protector
  caught); `nstate -= RANGE_STATES` when turning the outer range off
  orphaned inner states; a stale pending index of a finished inner loop
  materialized iterators at every edge where the register was live for the
  next loop's iterator.

## Virtual `range(...)` iterators inside regions (2026-12-22)

`for j in range(m)` nested in a region used to leave three holes per outer
iteration (LOAD_NONLOCAL `range` through the shared IC, CALL and GET_ITER
helpers: a Range and a RangeIterator allocated and freed per outer step).
`range(...)` whose result only the GET_ITER/MOVE/FOR_RANGE right after it
read is now a call plan of its own (`CALL_RANGE`, `region_range_call`,
`region_virtual_range`): the inner range's states come straight from the
arguments (`RANGE_CUR` = start or 0, `RANGE_STEP` = the constant step,
`RANGE_COUNT` = `region_range_count`: the span, rounded up and divided for
|step| != 1, or 0 when not positive; the span and the rounding add are
overflow-checked and resume at the window's start) and neither object is
made. 400k calls of `range(6)` in a hot loop: 19.6 ms -> 3.2 ms.

- **Planned without the call cache**: the loop a `range()` feeds gets hot
  before the call site has run REG_ADAPTIVE_WARMUP times, so the site has
  no CALL cache and the LOAD_NONLOCAL site no filled GLOBAL cache either.
  `region_call_plan` now computes the window before looking at the cache
  and decides `range` from the namespaces (`region_module_dict`: the site's
  cache, the code's other global caches, else the compiled frame's module;
  `region_builtin_dict`: the name absent from the module and bound in the
  builtins). The step must be a LOAD_I16/LOAD_CONST int in the window
  (`region_window_const`); `range.__new__`/`__iter__` must be canonical and
  `__init__` object's (a VERSION_CHECK at the call guards them).
- **Builtins in region global slots** (`TinyRegionGlobal::builtins`,
  `emit_region_global_slot`): the entry guard checks the module namespace's
  identity, that its version is still the one a module cell saw the name
  absent at (`TinyGlobalCell::builtin`, refreshed by
  `tinyjit_refresh_cells` while the name stays absent), then the builtins
  namespace's identity and slot (its own cell), then the slot's value as for
  a constructed class (`tp_type` and the `range` type object). Shadowing
  `range` in the module makes every later entry fail into the interpreter,
  which is correct and rare.
- **Exits** (`region_state`, `emit_exit_stubs`, `region_store`): a virtual
  range's current goes out with `TINYJIT_EXIT_RANGE_STEP` (the step),
  `TINYJIT_EXIT_RANGE_LIST` (the count left) and `TINYJIT_EXIT_RANGE_VIRTUAL`;
  the stub stores the step in `TinyJitRun::iter_step` (the materializer's
  four arguments are taken) and `tinyjit_materialize_iter` builds a
  RangeIterator whose stop is current + count * step, saturated when that
  overflows (the advance reaching it overflows and stops the iterator the
  same). The loop's own exit emits `RANGE_MATERIALIZE` with three operands
  only where the iterator register is live. The "add the step in the stub"
  shortcut (`TINYJIT_EXIT_RANGE_ADVANCE`) is skipped for virtual ranges.
- **Graceful fallback** (`region_range_demote`): planning sees bytecode and
  namespaces; a window whose loop header lies outside the region (or is not
  a member) is demoted before the first attempt, and the conditions only the
  build knows (the header iterated in registers, the result register dead
  after the MOVE, the iterator register private, a block ending at the
  header) demote it with a retry when they fail. Demotion restores exactly
  the former membership (the global load, LOAD_NIL, CALL and GET_ITER as
  holes, then region_form's rule dropping member runs between holes that do
  no work, which the window's argument loads are), so region shapes
  elsewhere are unchanged (string_index's module regions were the check:
  with the argument loads kept, one region got 6 side entries for 4). The
  compiled frame's module namespace is used only for this builtin lookup;
  module globals keep the cache-based rule for the same reason.
- Tests: `tests/jit/virtual_range.py` (steps, negative ranges, `break`, an
  exit inside the loop that rebuilds the iterator, span overflow, a float
  stop, a shadowed `range`).

## Variable-step range() and the stateless-exit assertion (2026-12-23)

- **Steps known only at run time** (`region_range_count_var`): a virtual
  `range(start, stop, step)` whose step is not a constant in the call window
  used to be left to the helpers (a Range and a RangeIterator per outer
  iteration). Its count is now Python's `max(0, (stop - start + step -
  sign(step)) // step)` in checked arithmetic: the span and the rounding are
  overflow-checked, and floor division (`DIV_I64`) exits on a zero step, so in
  every such case the interpreter runs the call from the window's start and
  raises ValueError or computes with big ints itself. A constant zero or
  INT64_MIN step still leaves the call to the helpers. 200k outer iterations
  over `range(0, 40, i % 7 + 1)`: 11-18 ms -> 2.3-6 ms.
- **Staged call windows** (`region_staged_window`): when an argument needs a
  temporary, the lowering stages the callee and its nil slot in temporaries
  and moves them into the call window (`LOAD_GLOBAL x; LOAD_NIL x+1; ...;
  MOVE a, x; MOVE a+1, x+1; ...; CALL a`), so the window started at a MOVE and
  no plan matched (`range(m, 0, -k)`). For range() only, the window now starts
  at the load, holds only the pure instructions a window may, and every
  register it writes outside the call's own must be dead after the call (the
  build leaves the staged callee stale), checked with the compile's liveness
  (`region_code_liveness`, computed once per compile). `region_call_from_start`
  accepts the first call whose plan starts at the load. Descending case:
  11-15 ms -> 2.7-6 ms.
- **Debug builds catch exits without a resume state**
  (`region_check_stateless_exits`): after each bytecode instruction is built,
  any MIR operation it emitted that can exit (`region_inst_may_exit`: all but
  constants, compares, float arithmetic, stores, wrapping int arithmetic,
  untyped loads, materialization) and has no resume state is an assertion
  failure while a register pending before the instruction (observable where
  the exit resumes; for a range only its current) is still pending. Such an
  exit resumes from the frame and loses the value: the POW_F64 miscompile of
  2026-12-22. With POW_F64 taken out of `mir_op_can_exit` again, the debug
  build stops at both tests that once found it; the suite and the tiny-fuel
  pass run clean with it.
- Tests: `tests/jit/virtual_range.py` (positive, negative and sign-changing
  steps, an empty range, a zero step raising ValueError, a span beyond 64
  bits, a float step, an exit inside the loop).

## range() at the head of a function's loop: the range prologue (2026-12-23)

Inside regions `range(...)` calls were already virtual (CALL_RANGE). The call
that feeds a function's own loop was not: it ran before the region as two
helper calls (CALL, GET_ITER: a Range and a RangeIterator per call), and the
region was entered at the loop header, loading the iterator. Functions that
run short loops many times paid that on every call.

- **Entered at the call** (`region_prologue_header`, `region_build_prologue`):
  `CALL a; GET_ITER a, a; MOVE r, a; FOR_RANGE r` whose call plans as range()
  and whose window is dead at the header becomes the region's first block. It
  checks the callee is still the builtin (GLOBAL_SLOT with klass identity, the
  type version), reads the arguments as ints and computes the count (the
  constant-step or the variable-step formula). Every failed check or overflow
  restarts the interpreter at the CALL: nothing was written yet. The header is
  still an entry (a call compiled mid-loop goes on there).
- **No iterator at all when nothing else reads it** (`pro_virtual`): with the
  range in registers and the iterator private, the prologue hands its states
  to the header phis through its own entry checks (`pro_check`, `pro_out`);
  exits make the iterator when the interpreter needs it. Otherwise (the outer
  range kept in memory by side entries at inner headers, an iterator read by
  something else) it makes the one RangeIterator the loop needs directly
  (RANGE_MATERIALIZE) and goes through the preheader.
- **Two bugs found on the way.** Hoisted registers the loop never writes took
  the preheader's value at the header, which does not dominate the prologue:
  the step came out as garbage (`region_hoist_phi` now gives them phis under a
  virtual prologue, as it did for side entries). And guards LICM hoists onto
  the prologue's side restarted at `region->entry_ip`, still the header pc,
  where the interpreter found no iterator (a crash in `region_objects.py`):
  the region's entry pc is the call now.
- **The same loop code as before through the new entry.** The loop variable
  is still synced only when the loop ends (RANGE_VAR_SYNC), now comparing with
  the current the loop was entered with, carried in the range's unused
  RANGE_LIST slot (`region_range_entry_cur`, a third operand), instead of the
  iterator in memory; without it the variable was carried lazily, two copies
  per iteration. Body exits of virtual ranges name the iteration's starting
  current and the stub adds the step (TINYJIT_EXIT_RANGE_ADVANCE on
  RANGE_VIRTUAL entries), so the advance sinks to the latch as it did for real
  iterators; inner virtual ranges get this too. Wrapping ADD/SUB/MUL no longer
  carry their resume state into the LIR (`emit_simple`): it only kept the
  state's values live across the result, which cost the count decrement its
  register (a copy per iteration).
- **The loop bound through computed states** (`ranges_phi_input`): a
  prologue's start is an argument, so the header phi of the current joined an
  unknown interval and `range(a, b)` loops lost the bound that removes their
  overflow checks. A phi input that a placed RANGE_BOUND checked on every way
  into that edge (a chain of single predecessors, no outside entry) now gets
  the interval a loaded state would. Markers left unplaced are converted
  whenever bounds exist (`ranges_convert_markers`).
- **Where it is not built**: a loop the compiled frame is running over 4096
  values or more (`region_prologue_long_loop`: the call's own cost is noise,
  and the second entry costs 0.02-0.05 ms of compile time, 2-3% of a 1.5 ms
  benchmark), and a module-level loop's outline (it runs once).
- **An older bug the tiny-fuel pass found on the new test**: the loop
  variable is written only when the region's loop ends, and the backedge
  poll's exit dropped it ("the next FOR_RANGE rewrites it"). Leaving at the
  last iteration's poll, the interpreter found the range exhausted and ended
  the loop without writing it: `i` after the loop kept its value from before
  the loop. Present since the loop variable stopped being stored on each
  iteration; a poll leaves on a GC request or a signal, so rare outside
  `TINYPY_JIT_FUEL`. The poll's state now writes it from the advanced current
  and the step (TINYJIT_EXIT_RANGE_VAR), values the loop keeps live anyway.
- **Liveness of the build opcodes** (`instruction_registers`): BUILD_TUPLE,
  BUILD_LIST, BUILD_SET, BUILD_STRING read their C values from B (BUILD_DICT
  2C) and write A; BUILD_SLICE reads A..A+2 and writes A (hir_regalloc's
  model). They read every register from B and wrote nothing, so a `return t, i`
  building into a call window register kept the window live at the header.

Steady state (ns per call, 8 or 16 iterations per call; scratchpad `rng_steady.py`, `rng_ab.py`):

| Call | Before | Now |
|---|---|---|
| `for i in range(n)`, n = 8 | 94 | 57 |
| nested `range(4)` x `range(4)` | 115 | 80 |
| `range(k & 3, n, 2)`, n = 16 | 102 | 67 |
| `range(a, b)`, 100 iterations | 131 | 92 |
| `range(n)`, 100 iterations | 134 | 94-103 (code layout) |

Tests: `tests/jit/range_prologue.py` (counts from negative to long, every
argument form, zero and variable steps, non-int arguments, ends of the int
range, the loop variable after the loop, return/break/exceptions in the
body, nested loops, a hoisted guard failing on a later call, a shared
iterator, exits inside the body that the interpreter goes on from, a rebound
`range`).

## nb_flat: module-level flat lists in nested range loops (2026-12-23)

`nb_flat.py` (scratchpad) is nbody with seven flat module-level float lists
indexed by `for i in range(5)` / `for j in range(i + 1, 5)` loops: the JIT's
"ideal" shape, which ran at 1.05 s for 500k steps because no region formed
around the inner loops (`conflict=` on every attempt) and the loop exited at
every subscript. Now `advance` is one region with all three `range()` calls
virtual and no allocation: 500k steps 1.05 s -> 0.09 s, 5M steps 0.55 s.

- **Module globals as containers** (`subscript_origin`, `frame_origin_value`):
  a subscript or store whose container comes from a LOAD_GLOBAL/NONLOCAL is
  traced to the global (`TINYJIT_ORIGIN_GLOBAL | name`), and the compiled
  frame's module namespace gives the evidence (list storage, `tp_list`) that
  locals already had; `region_capable` accepts a global list load feeding a
  store. 1.05 -> 0.19 s.
- **Fused subscripts profile first**: LOAD_SUBSCR_OP/BRANCH that never ran
  were emitted natively (no profile ever recorded); they now go through the
  helper first like LOAD_SUBSCR (`classify_site`). 0.19 -> 0.12 s.
- **Raw-carried registers across holes and side entries**: a register last
  written before a hole reaches the backedge in memory and is not carried
  raw; side entries inside the loop load raw-carried registers as words; joins
  whose words differ by path get raw phis (`region_merge`, `phi_here` seen by
  `region_enter_inner`) instead of falling back to memory.
- **Calls read named locals, not temporaries** (`instruction_registers`,
  new `RegCode::nlocals` set at lowering): `locals()`, `f_locals` and
  exec/eval reach a frame by name, so a CALL reads its window and the named
  locals; the compiler's registers (operand slots, loop iterators) stay
  private across calls. This made the `for i` iterator private
  (`iter_register_private`) across the `range(i + 1, 5)` call in its body.
  Making calls blind to named locals too (for `range()` calls only) was
  measured: about 3% on nb_flat for a semantic risk (a rebinding of `range`
  to `locals` after an exit would see stale locals), not done.
- **Profiled inner headers as side entries** (`RegionBuild::side_header`):
  every profiled inner loop header is a side entry (the interpreter may enter
  a long inner loop there). They no longer prevent an enclosing inner loop
  from being a range in registers: `region_entry_state` loads the state of
  every range whose loop contains the entry. 5M steps 0.83 -> 0.61 s. They
  still keep the region's own range in memory: in registers it carried three
  more values through the inner loops and measured 0.82-0.9 s.
- **Several virtual iterators per exit** (`TinyJitRun::make_args`): nested
  virtual loops each need an iterator at an exit inside both. The stub saves
  each one's operands to the run as it meets them and makes them all at the
  end; before, it supported one, and kept its operands in registers across
  the object builds that come later in the stub (calls), a latent clobber.
- **Unquickened FOR_ITER** (`region_for_op`): a loop the interpreter never ran
  since native code took it keeps FOR_ITER; it now stands for FOR_RANGE (or
  FOR_LIST/FOR_TUPLE) when the compiled frame holds that iterator, or when a
  range(...) call right before it makes one. RANGE_LOAD checks the type
  anyway.
- **Smaller fixes**: a range kind has no RANGE_LIST state, so it is not
  hoisted (with side entries its phi met NONE and `energy` retried 16 times);
  a conflict on a range state turns that range off instead of excluding the
  slot again; a compact int/float list's item is typed as its number when its
  use is further away (`region_subscript`, and the hoist analysis's write
  type); a raw-carried register read as a number checks its header word in a
  register (`region_raw_number`, CHECK_HEADER with a float payload) instead of
  a frame round trip on every iteration.
- **Register allocation 65 -> 18 ms on this function, same allocation**
  (`regalloc.c`): the degree counts cleared an n-byte array per call
  (generation stamps now), the simplify loop recounted every node's degree
  after every removal (kept incrementally now), and the coalescing tests
  recounted each neighbor's degree for every move on every pass (cached per
  merge epoch now). Allocated LIR is identical line for line on the JIT tests.
  The first 50k steps of nb_flat went from 75 ms to 23 ms.
- **Measurement notes**: `spills=` in TINYPY_JIT_STATS is cumulative over all
  compiles (the final region had none); warm-up dominated the 500k-step
  numbers, so time a function in chunks; in zsh, `env $v` with two
  assignments in `$v` passes one argument (use a script or `sh -c`).
- Tests: `tests/jit/virtual_range.py` gained variable-step cases (below).

## Recompile latency and a compact-pair miscompile (2026-12-22)

- **Recompiling as soon as the profile is in.** A function compiled before
  some of its sites ran (the loop that got hot first) runs those sites
  through type-dependent helpers that record a profile; after
  TINYJIT_REPROFILE_STEPS such steps it is recompiled, but only at the next
  entry, and the running activation kept going until its loop fuel ran out
  (TINYJIT_LOOP_FUEL, 32768 backedges): nbody's `advance` ran 112,640 helper
  steps before its recompile. `helper_step_done` now also cuts the fuel
  (`run->fuel = 1`); the helper wrappers hand the fuel register through
  memory around the call (a store before, a load after), so the activation
  leaves at its next backedge poll, with its state, and the interpreter's
  re-entry recompiles. The threshold went from 4096 to 1024 steps. nbody:
  ~1k helper steps instead of 112k, 57.7 -> 56.5 ms.
- **`TINYPY_JIT_FUEL=<n>`** (`tinyjit_loop_fuel`) shrinks the fuel of every
  entry: a test knob that makes loops leave and re-enter constantly, which
  exercises every exit state and entry path (the validation chain runs
  tests/jit with it at 5).
- **Miscompile found by it, present since the compact-list unpack round**:
  `emit_region_item_load` folded a constant item index into the load's
  addressing (`baseoff`) but the compact int/bool branch for `expected ==
  storage` still loaded at offset 0, so `for (p, q) in pairs` over compact
  int pairs read `p` for `q`. `tests/jit/compact_unpack.py` passed by the
  shape of its combined loop; it now checks the pair sums on their own.

## Dict loops as inner ranges and virtual dict iterators (2026-12-22)

Dict loops (`for k in d`, `d.keys()`, `d.values()`, `for k, v in d.items()`)
could only head the region's own loop; nested in another loop they stepped
their iterator through the generic helper, and `iter(d)` / `d.items()` left
three holes per outer iteration (method load, CALL, GET_ITER: a DictIterator
allocated each time). Nested dict loops are now inner ranges and, fed by
one of those forms, virtual: 50-entry dict, 40k outer iterations: keys 3.3
-> 2.0 ms, items 4.0 -> 2.4 ms, values 3.3 -> 2.0 ms.

- **Inner dict ranges**: `region_range_fits` no longer requires the outer
  header for dicts; `region_inner_range` maps FOR_DICT to RANGE_ITER_DICT
  and FOR_DICT_UNPACK (with the items unpack fused, `region_dict_items_unpack`)
  to RANGE_ITER_ITEMS; `region_iter_item` takes the range (it used
  `rb->ranges[0]`), and the two places that keyed the fused UNPACK_SEQUENCE
  on `rb->first + 1` use `region_range_at(pc - 1)`.
- **Virtual dict iterators** (`region_dict_states`): the states a fresh
  DictIterator would hold, from the dict object: `ITEM_DATA` and
  `ITEM_LENGTH` now accept `tp_dict` in their pointer form (entries.data and
  entries.length, tombstones included: the header's DICT_NEXT skips them),
  the end is data + length * sizeof(DictEntry), the step the key/value
  offset (items: 0), RANGE_LIST the dict object. Two sources:
  `GET_ITER a, d; MOVE r, a; FOR_DICT r` with the compiled frame holding an
  exact dict in d (`frame_exact_dict`: evidence, since the GET_ITER site has
  no shape profile) and dict.__iter__ canonical (`region_virtual_iter`); and
  the call plan `CALL_DICT_VIEW` (`region_dict_view_call`,
  `region_virtual_dict`): `LOAD_METHOD a` naming keys/values/items of an
  exact dict, `CALL a, 0`, GET_ITER (a dict_iterator is its own iterator),
  MOVE, FOR_DICT / FOR_DICT_UNPACK matching the mode; the receiver's object
  is taken at the window's start (`rb->window_object`,
  `region_exact_object`), dict's methods must be canonical
  (`tinypy_dict_keys/values/items`, exported from PyDict.c) and a
  VERSION_CHECK guards them. A type_version or exact-type miss resumes at
  the window's start.
- **Exits** rebuild a DictIterator (`tinyjit_materialize_iter`, kinds DICT
  and ITEMS: curr = the current entry, end and backup from the dict now,
  mode from the step passed through `TinyJitRun::iter_step`), both in stubs
  (`TINYJIT_EXIT_RANGE_STEP` + `_LIST` (the dict) + `_VIRTUAL`) and at the
  loop's exit (RANGE_MATERIALIZE with three operands). A side entry at the
  header (a real iterator in the register) loads the dict object too
  (RANGE_LOAD field 1 for dict kinds, the iterator's slot): without it the
  header phi for RANGE_LIST met a NONE from the entry and dropped the
  object, so exits never materialized (the first symptom was the outer
  loop's item int, left in the shared register, taken for the iterator).
- **Bugs met on the way, fixed for every kind**: the register the MOVE after
  GET_ITER would write is forgotten when a virtual iterator takes it over
  (`region_forget(rb, r)` in all three virtual builders): the register
  allocator shares it with the outer loop's item register, whose pending int
  was otherwise stored into it at exits. The materialize calls moved their
  two arguments into R2/R3 in a fixed order, clobbering an argument that
  lived in R2 (`emit_args_r2_r3` orders or swaps them).
- **Fallbacks**: a GET_ITER the build cannot virtualize (no evidence, header
  not iterated in registers) is demoted to a hole with a retry instead of
  cutting the region (lists and tuples included); `region_build_once`
  demotes dict view windows and GET_ITERs whose loop lies outside the
  region before the first attempt.
- Tests: `tests/jit/virtual_dict.py` (all four forms, tombstones, an exit
  inside the loop that rebuilds the iterator, an empty dict, string keys, a
  dict changed between loops).

## nbody, fourth round: destructured objects in registers (2026-12-22)

~75 ms -> ~55 ms on 500k steps (5M steps: 0.70 s -> 0.51 s). LuaJIT 35 ms.

- **Raw-word object fields** (`region_raw_field`, `region_raw_object`,
  `JIT_OP_CHECK_HEADER`): a destructured field that is not a number used to
  be copied into its frame register (two loads, two stores) and read back
  with type checks by every consumer; so did the loop variable of a
  destructuring `for`, and every MOVE of it. Such a field is now held as its
  two raw words (header and payload, `RT_RAW` with a GPR payload: the
  machinery that already carried untyped numerics through loops, so exits,
  write-backs and merges needed nothing new) and consumers that know what
  it must be, nested UNPACK_SEQUENCE (`UNPACK_CHECK` pointer form) and list
  subscripts (`ITEM_DATA` pointer form, `TINYJIT_ITEM_TYPE_CHECKED`), check
  the header word once (`CHECK_HEADER` yields the pointer, so repeats merge
  by load forwarding) and use the pointer. MOVE of raw words copies the
  state, no memory. The pair loop kept 2 frame stores per iteration (the
  loop variable at the backedge) instead of 54; `header_dead` now covers
  temporaries too. Registers dead at the header that hold raw words are
  dropped at the backedge like numbers.
- **Registers**: 12 integer registers for the allocator on AArch64
  (`TINYJIT_LIR_GPRS`; x86-64 keeps 8), a constant item index folds into
  the load's offset (`emit_region_item_load`): the raw words of `items[2]`
  are two loads, not two address computations and two loads.
- **The stateless-guard trap, made visible**: `TINYPY_JIT_TRACE` now names
  every guard exit emitted for a RUNTIME instruction without a resume state
  (`TinyJitEmitter::stateless_op`). Such an exit resumes the interpreter
  from the frame's memory, which is right only where nothing is pending:
  region entries and their checks (RANGE_LOAD, RANGE_BOUND, GLOBAL_SLOT,
  INLINE_CHECK, LOAD_FIELD at the entry, the RETURN of an inlined call).
  POW_F64 was the one wrong case (fixed by giving it a state). Rejecting
  compilation instead was tried and refused: those entry ops are legitimate
  and the emitter cannot tell pending state apart; a builder-side assertion
  (no pending register when a state is left INVALID) is the right follow-up.
- **Dead iterators are recycled** (`get_iter_recycles`,
  `tinyjit_list_iter_reuse`): a GET_ITER whose result the next MOVE hands to
  a register that only FOR_* steps read, and whose every reaching definition
  is such a GET_ITER/MOVE pair (reaching definitions backwards from the
  site, the reads each definition reaches forwards; the register dead at the
  site), may reinitialize the list iterator object it finds in that register
  instead of allocating: no other reference to it can exist, and every path
  keeps seeing a real iterator. In `advance` the bodies loop recycles the
  pairs loop's iterator; the pairs loop cannot recycle because the outer
  range loop's item lands in the same register first. Half the allocations.
- **Small things**: the pow range test is on the exponent bits
  (`DMATH_POW_FAST_BASE`, 2^-498 <= x < 2^499, 5 instructions instead of
  two 64-bit immediates and compares), and the liveness pass kills a FOR_*
  step's item register on the continue edge only (`function_liveness`), so
  the destructured loop variable no longer reaches the frame at the backedge.
- **What remains**, per the sample: ~90% native code, the rest one list
  iterator allocation per outer iteration. Per pair the region runs ~220 instructions: the
  Python program's three levels of indirection (pair tuple -> body list ->
  position/velocity lists) cost a header check, a length check and a
  storage check per level, where `nbody.lua` reads `bi.x` from one table.
  Not allocating the iterator needs either a virtual iterator materialized
  on side exits (the region would have to start at the GET_ITER, before the
  loop header) or the whole function as one region with the destructuring
  loops as inner loops (inner loops have no "range in registers" support).
  The recompile latency (backedge fuel, ~5%) and nine remaining stack spills
  in the pair loop on x86-64's smaller register file are the small items.

## nbody, third round: `**` by square root, list iterators, float registers (2026-12-22)

~290 ms -> ~75 ms (LuaJIT 35 ms). User decision: compute the exponents a
square root and a few multiplications away like `nbody.lua` does, giving up
bit-equality with openlibm's `pow` for them.

- **`dmath_pow` shortcuts** (`src/common/dmath_openlibm.c`): for a positive
  finite base in [1e-150, 1e150] (`DMATH_POW_FAST_MIN/MAX`), `y` in
  {-1.5, 1.5, -0.5, 0.5, 2, -2, 3, -1} is `1/(x*sqrt(x))`, `x*sqrt(x)`,
  `1/sqrt(x)`, `sqrt(x)`, `x*x`, `1/(x*x)`, `(x*x)*x`, `1/x`. Each operation
  is correctly rounded on every target (hardware sqrt or its exact software
  twin), so results stay deterministic across platforms, within an ulp or two
  of openlibm's (`2 ** -1.5` and `1e200 ** 1.5` differ from CPython in the last
  digit; nbody's printed energies do not). Zero, negative, infinite, NaN and
  out-of-range bases keep openlibm's exact answers. 43 ns -> under 2 ns;
  interpreter, `math.pow` and the JIT share the function.
- **Regions compute them inline** (`mark_pow_fast`, `emit_region_pow_fast`):
  a POW_F64 whose exponent is one of those constants carries it as its
  immediate, loses its CALL effect, guards the base range (a side exit, so
  the interpreter computes the rare cases) and emits the same operations in
  the same order, with `fsqrt`/`sqrtsd` through `sljit_emit_op_custom`
  (`emit_fsqrt`; SLJIT has no square root). Keep the two in step: the test
  `tests/jit/pow_fast.py` checks hot loops against `math.pow` bit for bit and
  the special bases across tiers. POW_F64 now has a resume state
  (`mir_op_can_exit`): a guard exit on an instruction without one resumed
  the interpreter with stale registers (compact_unpack caught it), a trap
  for any op that emits `emit_guard_exit` without a state.
- **Float registers**: with the call gone, 16 float values were live at
  once and the 12 allocatable registers spilled 34 times per pair; the
  allocator now colors every caller-saved float register, 22 on AArch64
  (`TINYJIT_LIR_FPRS`), 14 on x86-64 System V. Zero spills in both loops.
- **`GET_ITER` of a list** (`tinyjit_list_iter`, `emit_get_iter`): native
  code checks the exact type and allocates the iterator straight from the
  heap, no helper dispatch, method lookup, call or thread-local lookup;
  `py_iter` itself takes exact lists and tuples to their `__iter__` directly
  for the interpreter. The two allocations per outer iteration had become
  20% of the run. Not allocating at all (a virtual iterator materialized
  only on a side exit, or the whole function as one region with the
  destructuring loop as an inner loop) is the remaining structural step; the
  region builder supports neither yet.
- **Recompile latency**: a function that never returns (nbody's `advance`
  loops 500k times inside one call) only recompiles with its profile when
  native code exits to the interpreter, which the backedge fuel does after
  1024 iterations: ~100k warm-up helper calls here (~5% of the run). A
  helper could ask for an exit when the recompile becomes due; not done.
- **Validation**: suites (release/debug JIT, interpreter), GC stress sample,
  benchmark suite neutral; the x86-64 `sqrtsd` encoding is untested here.

## nbody, second round: destructuring loops as region heads, lazy locals (2026-12-22)

The step the previous section called "a region-builder project": 604 ms
-> ~290 ms (2x, 8x LuaJIT). Both loops of `advance` now run as regions
iterated in registers; what is left is half `dmath_pow`.

- **FOR_UNPACK heads a region** (`region_capable`, `region_range_fits`,
  `range_kind` RANGE_ITER_LIST, `region_unpack`): the destructuring `for`
  is a loop head like FOR_LIST, and the UNPACK_SEQUENCEs in its body are
  region ops (`JIT_OP_UNPACK_CHECK`: exact type, length and list storage
  guards, then typed `ITEM_LOAD`s of the fields). Nested unpacks
  (`[x, y, z], v, m`) work the same way.
- **Unpack and iterator profiles.** The frame being compiled could only
  vouch for the outermost unpack (the nested ones hold stale values at the
  loop header), so the interpreter now records, as a shape observation at
  the site, the sequence type/length/list item type of every
  UNPACK_SEQUENCE (`reg_unpack_identity`, also from the fused FOR_UNPACK
  step and the JIT helpers) and the iterator type/list storage at every
  FOR_UNPACK (`reg_iter_identity`). `profile_unpack_imm` /
  `profile_list_iterator` read them; the frame is the fallback.
- **Unprofiled sites call the helper first.** A LOAD_SUBSCR, STORE_SUBSCR,
  UNPACK_SEQUENCE or fused FOR_UNPACK with no profile site at all (a loop
  earlier in the function got hot in the first call, so the interpreter
  never ran these) is emitted as a helper call instead of its native form,
  because the native form never records anything; the helpers profile, and
  the one-shot recompile (`reprofile_code`, now also counting iterator
  steps and FOR_UNPACK/UNPACK sites in `typed_site_count`) turns the
  second loop into a region. ~1000 calls run with helpers in nbody.
- **Locals dead at the loop header are not written back**
  (`region_header_liveness`, `RegionBuild::header_dead`): a backward
  liveness over the whole function's bytecode (`instruction_registers`;
  unmodelled instructions read everything, register windows read from
  their base up) finds the named locals that every path from the header
  rewrites before reading, exits included. Such a local written in the
  loop body skips the per-iteration frame store (`region_write`) and the
  backedge write-back (`region_edge`); only a side exit taken while it is
  pending materializes it (the resume state already did). The pair loop
  went from 34 frame stores per iteration to 1. Every float/int loop with
  temporaries named in Python benefits.
- **Float registers**: the LIR allocator colors 14 scratch float registers
  instead of 6 where the target has that many caller-saved ones
  (`TINYJIT_LIR_FPRS`). Callee-saved ones (`JIT_PHYS_FPR_SAVED`, FS0.. on
  AArch64) are wired through the allocator and emitter but off
  (`TINYJIT_LIR_FSAVED 0`): with them nbody's pair loop lost 17 of its 28
  spill operations (the values live across the `pow` call) and ran at the
  same speed, while `float_divmod`, two helper calls per iteration with
  three values in d8-d11 across them, ran 20% slower than with stack slots
  on an Apple M core. Cause not understood; retest on x86-64 Windows.
- **What remains** (sampled: 49% `dmath_pow`, 45% native code, 6% rest):
  openlibm's `pow` costs 43 ns here against 6 ns for Apple's libm and
  0.8 ns for `1/(x*sqrt(x))`, which is how `nbody.lua` computes the same
  quantity. The deterministic math library is a design choice; a strength
  reduction of `** -1.5` would change results by an ulp or two (the
  benchmark's printed output is unchanged under CPython with either form)
  and is the user's call. The two `GET_ITER` allocations per call (~3%),
  the remaining guards per pair (type, length and storage of five
  sequences) and the eleven spills are the native-code side.

## Keyword defaults as expressions (2026-12-21)

`def advance(dt, n, bodies=SYSTEM, pairs=PAIRS)` failed with "expected a
literal": the compiler (pocketpy heritage) only accepted literal defaults,
stored once in the `FuncDecl` and shared by every function object. Defaults
are now any expression with Python's semantics: evaluated once, where and
when the `def` (or lambda) runs, in the enclosing scope, per function object.

- **Compiler.** `_compile_f_args` runs before the body context is pushed
  (`new_f_decl` + `push_f_ctx` replace `push_f_context` for `def` and
  lambda), so a default expression is parsed with the enclosing context
  active and left on its expression stack. Literal defaults (`default_is_literal`:
  a number, string, True/False/None/..., a tuple of up to four of them,
  followed by `,`, `)` or the lambda `:`) keep the old path: a constant in
  the declaration, visible to the memo analysis. After the body, the
  function value is emitted by `emit_function_value`: plain `LOAD_FUNCTION`,
  or `@defaults(function, (values...))` with the expressions emitted in
  declaration order (`LOAD_GLOBAL @defaults; LOAD_NULL; LOAD_FUNCTION;
  values; BUILD_TUPLE n; CALL 2`): existing opcodes only, so lowering, the
  HIR and the JIT needed nothing. `@defaults` is a builtin no source can
  spell.
- **Runtime.** `FuncDeclKwArg.dynamic` marks such parameters (value None in
  the declaration; serialized as a flag). `Function.defaults` is nil or a
  tuple with one entry per keyword parameter that `@defaults` fills (literal
  values copied in) and returns the function. `prepare_py_call` takes the
  function's tuple and reads defaults from it; the memo analysis declines
  functions with dynamic defaults (per-object state); `inspect.signature`
  reports the object's values; the GC marks the tuple.
- **Semantics covered** (`tests/163_dynamic_defaults.py`, checked against
  CPython): names and arithmetic, evaluation at definition time only, a
  shared mutable default (`items=[]`), per-instance defaults of nested defs
  and of lambdas in a comprehension (`lambda x, i=i: ...`), class attributes
  as defaults of methods, mixed literal/dynamic positions, `*rest`/`**kw`,
  decorators, NameError at definition time. Still a TinyPy restriction, as
  before: a default before `*args` (`def f(a, b=1, *rest)`) is rejected.
- Cost: nothing on calls (the same binding loop reads from the tuple), one
  builtin call per execution of a `def`/lambda with such defaults.
- **Latent GC bug found on the way.** With this change the debug build
  failed `155_match_patterns.py`: a `match` recipe tuple loaded by native
  code pointed at an evacuated object. The JIT embeds each `LOAD_CONST`
  value in the machine code (`emit_template`), object addresses included,
  and nothing pinned the constants of a code object; tuples are movable,
  and the new object sizes made the recipe's block an evacuation candidate
  for the first time. Two fixes: `tinypy_compile` links the code object
  being compiled into `vm->compile_roots`, which `ManagedHeap__mark`
  traces (`CodeObject__gc_mark`), so a collection during compilation keeps
  and relocates compile-time constants precisely (they lived only in the
  compiler's vectors before, kept in place by the conservative pin of the
  C stack); and `CodeObject__pin_constants` pins every heap constant
  (including literal keyword defaults) of a compiled or deserialized code
  object, so what native code embeds never moves.

## Strings: cached length, faster primitives, JavaScript methods (2026-12-21)

The str type had not been revisited since the UTF-8 representation was
chosen: `len(s)`, `s[i]` and slices scanned the bytes from the start on
every call (a slice of a non-ASCII string walked from the start for each
character, O(n^2)), substring search was a byte-by-byte `memcmp` loop, `in`
went through `strstr`, `join` through the generic iterator protocol and
`strip` converted indices per character.

- **Cached code-point count.** A heap string's userdata is now an `int32`
  count followed by the `c11_string` (`TINYPY_HEAP_STR_PREFIX`, str.h),
  `TINYPY_STR_LENGTH_UNKNOWN` until first needed and then kept (str is
  immutable). Inline strings (up to 7 bytes) count on demand.
  `tinypy_str_length(ref)` is the one entry point; `count == size` means
  ASCII, and every index computation goes through `c11_sv__u8_offset`
  (O(1) for ASCII, a scan from the nearer end otherwise). Three places
  knew the layout and were updated: `py_newstrn`, the inline accessor in
  str.h and the JIT (string truthiness and native string iteration). Cost:
  4 bytes per heap string before the 8-byte rounding of the object, 4 to 8
  in practice (300k ten-character strings: 17.3 -> 19.8 MB).
- **Primitives (str.c).** `c11_sv__index2` uses `memchr` on the first byte
  plus `memcmp`; `c11_sv__rindex2` is new; the code point count works
  eight bytes at a time (popcount of the non-continuation bytes) and the
  index-to-byte walk skips ASCII words; `c11_sv__u8_slice` makes one pass
  with a cursor; `c11_sv__strip` scans bytes from both ends; `c11_sv__cmp`
  uses `memcmp` (embedded NULs compare correctly).
- **Methods (py_str.c).** `__getitem__` and slices use the cached length
  (ASCII strided slices copy bytes directly); `in` uses the searcher;
  `join` of a list or tuple measures first and fills one allocation;
  `replace`/`strip`/`removeprefix` return the same string when nothing
  changes; `__mul__` checks for overflow. Python methods gained their
  `start`/`end`/`maxsplit`/`count` parameters (`find`, `rfind`, `index`,
  `rindex`, `count`, `startswith`/`endswith` with tuples, `split`,
  `rsplit`, `replace`) and the missing ones exist: `partition`,
  `rpartition`, `center`, `expandtabs`, `removeprefix`, `removesuffix`,
  `title`, `capitalize`, `swapcase`, `casefold`, `isdigit`/`isdecimal`/
  `isnumeric`, `isalpha`, `isalnum`, `isspace`, `isupper`, `islower`,
  `isascii`, `isprintable`, `isidentifier`. Case mapping and character
  classes are ASCII; without Unicode category tables every non-ASCII code
  point counts as a letter for `isalpha`, `isalnum` and `isidentifier`.
- **JavaScript names and semantics**: `includes`, `indexOf`, `lastIndexOf`
  (fromIndex is the last allowed start), `startsWith`, `endsWith` (second
  argument is the end), `padStart`/`padEnd` (multi-character fill,
  truncated), `trim`/`trimStart`/`trimEnd`, `repeat`, `at` (None out of
  range), `charAt` ('' out of range), `charCodeAt`/`codePointAt` (the code
  point, None out of range), `slice` (negatives from the end), `substring`
  (negatives are 0, bounds swap), `toUpperCase`/`toLowerCase`,
  `replaceAll`, `concat` (arguments converted with `str()`),
  `localeCompare` (-1/0/1 by bytes), `str.fromCharCode`/`fromCodePoint`
  (static, bound after `staticmethod` exists: `tinypy_str__register_late`).
  Regular-expression methods wait for the `re` module.
- **Measurements.** New benchmarks `string_build`, `string_search` and
  `string_index`: 0.89, 0.76 and 0.47 of the previous binary with the JIT
  (0.90, 0.77, 0.44 without). The rest of the suite
  measured 0.980 (JIT) and 0.982 (interpreter) including the three new
  benchmarks, but `negation_int`/`negation_float` without the JIT read
  +16-19% in cycles with identical instruction counts, after changes that
  never touch their path. Rebuilding the same source with
  `-falign-functions=64` on the interpreter library put `negation_int` back
  to the cycle (1.000): where the linker placed the tail-call handlers
  decided it, as this document records for earlier unrelated edits. Over
  the whole suite 32-byte alignment measured 0.9976 (interpreter) and
  0.9951 (JIT) against no alignment, 64 bytes 0.9999 and 0.9979 but with
  `float_arithmetic` +28%; the build script now passes
  `-falign-functions=32` for the interpreter library on clang and GCC
  (~33 KB of padding), so handler addresses no longer depend on the size of
  unrelated code. With it, the negation benchmarks are within 2% of the
  binary before this round.
- **`object.__str__`.** `x.__str__()` failed with AttributeError for every
  builtin type but str (`True.__str__().lower()` in a benchmark). `object`
  now defines `__str__` as `repr(self)` (`tinypy__object_str`); `py_str`
  recognizes it and goes to `__repr__` directly, so `str(x)` costs the same
  as before. `tests/046_object_str.py`.
- **Tests.** `tests/044_str_methods.py` (Python methods, expectations
  checked against CPython 3.15) and `tests/045_str_js_methods.py`
  (JavaScript names). Full suites pass on release JIT, release interpreter
  and debug JIT, and the string tests also under GC stress with forced
  evacuation and young copying.

## Inline storage for small lists (2026-12-21)

A list used to be two allocations: the object (`PyObject` header plus the
24-byte `List`) and a separate `c11_vector` buffer of at least four items
(32 bytes for ints/floats, 64 for general values). The profile of
`JSON.parse` on the ldtk document (82k lists of one or two ints) put a
sixth of the time in those buffer mallocs, reallocs and frees, and every
item read chased the extra pointer.

- **Sized at creation.** `List` ends in a flexible `inline_buf` whose size,
  `inline_bytes` (0, 16 or 32, `TINYPY_LIST_INLINE_MAX`), is chosen when
  the object is allocated from the number and kind of items known at that
  point: list literals and `BUILD_LIST` (`tinypy_list_from_values`),
  `list(other_list)`, `copy()`, `+`, `*`, `py_newlistn` and the new
  `tinypy_newlist_sized(out, count, elem_size)`. `[]`, comprehensions,
  `list(iterable)` and `py_newlist()` get no inline buffer and grow on the
  heap exactly as before (first buffer of four items), so the growing-list
  idiom pays nothing. `data` points at `inline_buf` while the items fit
  (`List__is_inline`); a fresh list keeps `capacity` 0 so the first append
  still selects compact or general storage. The JIT and the interpreter's
  fast paths read `data`, `length`, `capacity` and `item_type` at the same
  offsets and did not change.
- **Storage helpers** (`PyList.c`, declared in `types.h`): `List__ctor`,
  `List__dtor` (the type's destructor: frees only a heap buffer),
  `List__reserve` (inline while it fits, then a heap buffer of at least
  four items, copying the inline items once), `List__grow`,
  `List__extend_raw`, `List__release`, `List__move` (`sort()` moves the
  items into a rooted working list and back). `pickle` filled lists through
  `c11_vector__extend` on the raw userdata and now uses `List__extend_raw`;
  nothing else touched the vector directly. `tinypy_list_generalize` keeps
  up to two general values inline.
- **Collector.** `gc_copy` (heap.c) redirects `data` to the copy's
  `inline_buf` when it evacuates a list with inline items, next to the
  inline `ShapeStorage` case; the list iterator already recomputes its
  pointer after a move. Native regions were already safe: load forwarding
  treats any allocation as a point where objects may move, and tuples kept
  their items inline before. `external` byte accounting (vm.c) skips inline
  buffers.
- **Measurements** (300k live lists, peak RSS): `[i, i+1]` 36.0 -> 33.3
  MB, `['a', 'b']` 44.0 -> 37.3 MB, `[]` 27.0 -> 27.0, eight ints 43.6 ->
  43.7, the parsed ldtk document 48.2 -> 47.8. Creating two-item lists in
  a loop is 7-9% faster (JIT and interpreter); lists grown from `[]` are
  unchanged. A first variant gave every list a fixed 32-byte buffer: 7-12%
  faster on the same loops but +32 bytes on empty lists and on every list
  that outgrows it (`[]` 27 -> 37 MB, eight ints 43.6 -> 52.8 MB), which is
  why the size is decided per object.
  Benchmark suite against the previous binaries: JIT 0.9970, interpreter
  0.9972 (no benchmark creates many small lists; `ldtk_json` moved +3%
  with the JIT and -2% without it, its usual noise).
- **Tests.** The list, GC (immix, evacuation, young copy, external,
  parallel), JSON and pickle tests pass on release JIT, release
  interpreter and debug JIT, also under GC stress with forced evacuation
  and young copying (`718_gc_evacuation.py` takes 76 s in that mode, as
  before). `JSON.parse` now sizes its lists and dicts from yyjson's
  counts (see the JSON section).

## JSON on yyjson: `JSON.parse` / `JSON.stringify` (2026-12-21)

The `json` module (`loads`/`dumps`, Python's spacing, a hand-written
reader with a fallback that evaluated the text as Python) is replaced by
a JavaScript-style `JSON` object built on yyjson (`lib/yyjson`, 0.13.0,
compiled with the file, incremental-reader and JSON Pointer/Patch
utilities disabled; `src/modules/json.c`):

- **API.** `JSON.parse(text)` and `JSON.stringify(value, indent=None)`;
  the module is also importable (`import JSON`) and is a builtin, so no
  import is needed. Output is compact (`{"a":1,"b":[1,2]}`); `indent` may
  be 2, 4 or `'\t'` (yyjson's three pretty modes; anything else raises
  ValueError). Non-finite floats are written as `null` like JavaScript;
  `parse` still accepts `NaN`, `Infinity` and `-Infinity`. Dict keys must
  be str (TypeError otherwise); tuples become arrays, `__dict__`
  namespaces become objects. ints beyond int64 are written exactly (a raw
  number) and read back as bigints (`YYJSON_READ_BIGNUM_AS_RAW`, then
  `tinypy_int_from_text`); uint64 values above INT64_MAX go the same way.
  Parse errors raise ValueError with yyjson's message and byte position;
  nesting deeper than 512 levels raises ValueError in both directions
  (the converters recurse on the C stack; a cycle in `stringify` hits
  this limit). The C entry points `py_json_loads`/`py_json_dumps` remain
  for the debugger and `tinypy` module.
- **One arena per call.** Both directions allocate from a bump arena
  (`JsonArena`: an 8 KB chunk on the C stack, then geometrically growing
  chunks from `py_malloc`; the newest allocation grows in place; one loop
  frees every chunk at the end). `parse` hands it to yyjson as its
  allocator: the reader copies the input into it (no `INSITU`, so the
  Python string is not modified) and its value pool, the newest
  allocation, grows in place when the estimate falls short; a small
  document never touches the heap. `stringify` builds the mutable yyjson
  tree and the output text there, so yyjson's output buffer also grows
  without copying, and the text is copied once into the Python string.
  Strings are *referenced* from the tree, not copied (inline strings,
  which live inside a `py_TValue`, are copied into the arena): nothing
  allocates on the Python heap until the text exists, so the moving GC
  cannot run meanwhile. Compact int/float/bool lists are converted with
  yyjson's bulk constructors straight from their raw storage.
- **Speed.** Writing is 5x faster: the `dumps_loads_json` payload
  serializes in 5.5 us instead of 30 us (and is 14% smaller without
  Python's spaces); the 2.5 MB ldtk document 3.8 ms instead of 6.7 ms.
  Reading the small payload is 20% faster (14 us); the 2.5 MB document is
  unchanged (11 ms): yyjson parses it in about 1 ms and the rest is
  building 100k+ Python strings, dicts and lists, which the direct reader
  already did in the same way. Making that conversion cheaper was the
  follow-up below.
- **Reader follow-up (same day, after the inline-list work).** Containers
  are sized from yyjson's counts: `tinypy_dict_reserve(dict, count)`
  before filling an object (no rebuild on the way) and
  `tinypy_newlist_sized` plus one `List__reserve` after the first append
  (the storage kind is known then) for arrays. Keys longer than an inline
  string go through a direct-mapped cache of 128 entries (hash, text
  pointer into yyjson's buffer, length) whose str values live in slots on
  the value stack, so the moving collector keeps them current and every
  dict sharing a key references one string object; keys of up to 7 bytes
  are built inline in the TValue and skip the cache. ldtk (short keys):
  parse 11.5 -> 11.0 ms, parsed document 48.2 -> 46.4 MB; a 6 MB document
  of 30k objects with eight long keys: 15.2 -> 11.9 ms, 48.7 -> 41.8 MB.
  `dumps_loads_json` 0.94-0.97, `ldtk_json` 0.93-0.94 (hyperfine, both
  tiers).
  End to end (hyperfine, old binary with the old `json` scripts against the
  new one): `dumps_loads_json` 0.50 s -> 0.20 s, `ldtk_json` 38.4 ms ->
  36.0 ms, identical with and without JIT. The other 38 benchmarks: JIT
  0.9993, interpreter 0.9997 (noise). The executable grows by 185 KB
  (yyjson's reader and writer; `-Os` for that library alone is untried).
- **Tests.** `tests/721_json.py`, `732_json_indent.py`, `734_json_parser.py`,
  `011_bigint.py`, `051_list_storage.py`, `162_keyword_arguments.py`,
  `672_exec_frames.py` and `tests/jit/shape_semantics.py` use the new
  names (exact-format assertions moved to the compact form). Full suites
  pass on release JIT, release interpreter and debug JIT, also under GC
  stress with evacuation.

## Python attribute, in-place and finalization hooks (2026-12-21)

`__getattribute__`, `__setattr__` and `__delattr__` occupy the existing attribute
hook pointers only on types that override the corresponding `object` method.
Type namespace edits refresh the class and its descendants and invalidate the
existing interpreter/JIT caches. Method-cache filling also rejects getter
hooks. Explicit `object` delegation skips overrides and `__getattr__`; ordinary
access handles `AttributeError` from hooks, properties and descriptors through
`__getattr__`, with descriptor binding for the fallback itself.

Augmented `BINARY_*` source operations carry `BC_INPLACE`. Exact numeric
interpreter handlers and generated arithmetic retain their existing paths;
only generic binary dispatch reads the flag and tries the type's `__i*__`
method. All thirteen arithmetic/bitwise hooks support inherited/descriptor
binding and `NotImplemented` fallback. JIT operator inlining and factory fusion
reject types with the corresponding in-place hook. The lexer also accepts
`**=` and `@=`, and `operator` exposes both. Native list `+=` extends in place,
including arbitrary iterables and self-extension; `*=` repeats the existing
buffer. Code serialization major version 2 rejects older artifacts whose
augmented operations are indistinguishable from ordinary binary operations.

Python finalization uses a separate weak registry, with a finalized flag per
registered object and no larger object header. The destructor-presence bit is
mirrored in the existing type registry entry (using its padding), avoiding an
extra metadata dereference on allocation. Only types with `__del__` join
the finalizer registry on allocation. Adding a destructor later traverses reachable objects with
side tables to register existing instances, after invalidating virtual class
construction. Registered instances are pinned. A collection snapshots all
unreachable unfinalized candidates before tracing their entire graphs, then
sweeps and invokes Python with nested collection disabled. The objects survive
that collection, so cyclic peers remain intact and resurrection is safe;
later collections remove dead finalized entries. The caller's return value
and exception are preserved, and finalizer failures are reported and cleared.
Shutdown processes a bounded registry snapshot before detaching the JIT or
releasing modules, type metadata and shape arenas. Classes with destructors
are excluded from HIR/JIT allocation elimination. `gc.stats()` reports the
separate registry as `python_finalizers`.

Validation: 225 Python scripts with JIT and 225 without; the three new semantic
suites also run on CPython and under GC stress, forced major evacuation,
forced young copying and GC verification. The C suite covers shutdown across
VM reinitialization and serialized augmented assignment.

AddressSanitizer/UBSan validation is blocked by a startup crash in `reg_run`
while importing the embedded array2d module, before any test script executes.
The same null-write failure reproduces on an isolated HEAD snapshot compiled
with identical debug/system/no-JIT sanitizer options. Normal release builds,
the C suite and forced-GC verification pass. Logs are retained locally under
`tmp/hooks-sanitize-baseline-run.log` and `tmp/hooks-build-sanitize*.log`.

Release Clang ARM64/mimalloc/JIT comparison against a binary rebuilt before
these changes, nine alternating serial trials (median workload seconds):

| Workload | Before | After |
| --- | ---: | ---: |
| fib | 0.003718 | 0.003676 |
| primes | 0.204804 | 0.204978 |
| vec | 0.016677 | 0.016685 |
| descriptors | 0.005696 | 0.005743 |
| function_0 | 0.007066 | 0.007125 |
| function_1 | 0.007067 | 0.007148 |
| loop_0 | 0.007005 | 0.007033 |
| dict_lookup | 0.010253 | 0.010118 |
| gc_live_heap | 0.030946 | 0.031335 |

Observed changes range from -1.3% to +1.3%; the
numeric and attribute-cache fast paths are preserved. This comparison measures
programs without Python overrides; invoking Python hooks necessarily pays for
the method calls. Raw local samples are retained in
`tmp/hooks-baseline/final-results.json`.

## Multiple inheritance (2026-12-21)

`class C(A, B)` used to drop every base but the first silently. Classes now
take any number of bases with Python's method resolution order:

- **MRO per type.** `py_TypeInfo` gained `mro[]` (C3 linearization,
  `mro[0]` is the type itself) and `bases[]` (the direct bases), computed
  at creation (`typeinfo.c`: `type_single_base_mro` for one base, the C3
  merge in `mro_linearize` for several; `tinypy_mro_check` validates the
  order *before* the type is created, so an inconsistent class leaves no
  half-registered type behind). `base`/`base_ti` stay the first base: it
  owns the instance layout, the destructor and the GC flags.
- **Lookups walk the MRO**: `tinypy_tpfindname` (so the magic cache, the
  inline caches and `cached_new/init` follow), `py_issubclass`/`isinstance`
  (a scan of the array), `py_hash`'s `__eq__`/`__hash__` search, and the
  virtual-class invalidation in `regclass.c`. With a single base the MRO is
  the old base chain, read from an array instead of chased through
  pointers, so single inheritance costs the same.
- **Cooperative `super()`.** The proxy now remembers the class it was
  created in (not its base) and looks the name up in the *receiver's* MRO
  after that class (`super_getattr`, `tinypy_loadmethod`), which is what
  makes diamonds work (`Both(M1, M2)` runs `Base, M2, M1, Both`). `super()`
  inside a classmethod returns a proxy bound to the class: classmethods
  rebind to the receiving class (`CN.make()` sees `cls is CN`, previously
  the base), plain functions stay unbound; `super().__new__(cls, ...)`
  resolves along the receiver's MRO too (`tinypy_loadmethod`'s `__new__`
  branch). `tests/990_extras.py` asserted the old `super() is Base` quirk
  and now only checks the calls. Benchmarks: JIT suite 1.0005, interpreter
  0.995 (noise).
- **Compiler**: every base expression is compiled, in source order, and
  two or more become a tuple (`BUILD_TUPLE`) that `BEGIN_CLASS` accepts
  along with a type or None; no new opcode.
- **Rules** (`reg_begin_class`): a final base, a duplicate base, or an MRO
  conflict raise TypeError; a native base (dict, a module's type) must be
  the first one, since only the first base contributes a payload
  ("multiple bases have instance lay-out conflict"; CPython accepts some of
  these). `type.__bases__`, `type.__mro__` and `type.__subclasses__()`
  (every direct base counts) are exposed. Virtual classes (`regclass.c`)
  require a single base: a class with several is constructed normally.
- **Tests**: `tests/411_multiple_inheritance.py` (diamonds, the classic C3
  example, cooperative `__init__` and classmethods, a dict mixin, errors,
  the single-base shape), run normally and under GC stress in release with
  and without JIT and in debug; the full suites pass.

## Arbitrary-precision integers (2026-12-21)

Python ints no longer wrap at 64 bits: an int64 overflow promotes to a big
integer, and results that fit demote back (`2**64 // 2**60 + 0` is a plain
int). The representation keeps every existing fast path exact:

- **Two tags, one type.** A value in `[INT64_MIN, INT64_MAX]` is always a
  `tp_int` with its payload inline, as before. Anything else is a `tp_bigint`
  object (`include/tinypy/interpreter/intops.h`: `BigInt {n, neg, limbs[]}`,
  32-bit limbs, sign-magnitude, normalized, at least two limbs), a hidden
  native subtype of int named "int" (`vm.c`, after `tp_cell`; the enum keeps
  the public IDs stable; `typeinfo.c` lets native code derive from a final
  type). `isinstance(x, int)` holds through the base, `type(x)` maps the tag
  to int (`type__new__`), and the int methods find bigint selves through the
  MRO. Every `tp_int` check in the interpreter and the JIT still means "a
  64-bit int": bigints take the generic paths, which handle both kinds.
- **Promotion in C, never through dispatch.** `src/common/bigint.c` holds
  the magnitude arithmetic (schoolbook multiply, Knuth division, shifts,
  two's-complement bitwise ops, text in bases 2..36, correctly rounded
  conversion to double, the `2^61 - 1` hash) and `src/interpreter/intops.c`
  the signed Python semantics over int/bigint values (`tinypy_int_binary`,
  `_divmod`, `_pow`, `_neg/_abs/_invert`, comparisons against ints and,
  exactly, against doubles, `_from_text`, `_from_double`, `_to_double`,
  `_write`, `_hash`). The interpreter's int fast paths (`ADD/SUB/MUL_INT`,
  `*_I8`, `reg_binary`, `FLOORDIV`) use overflow-checked arithmetic
  (`tinypy_i64_*`, a flag test on the same instruction) and call
  `tinypy_int_binary` directly on overflow, so no Python-visible method runs
  and the HIR's "dispatch-free integer arithmetic" reasoning stays valid.
  SCCP folds only results that fit (`hir_sccp.inc`); an overflowing fold is
  an int of unknown value. The JIT already exited on `ADD/SUB/MUL/NEG`
  overflow and the `INT64_MIN` division cases; left shifts now also exit
  when a bit would be lost (`emit_shl_fits_check`: `clz(x ^ (x >> 63)) <= n`).
  The int64 arithmetic that stays wraps nowhere any more: `-INT64_MIN`,
  `abs(INT64_MIN)`, `INT64_MIN // -1`, `1 << 63`, `a << b` for `b >= 64`
  (`b < 0` raises ValueError) and `**` all promote.
- **Everywhere an int appears**: literals beyond int64 (`TokenValue_BIGINT`,
  a constant built from the text; `-9223372036854775808` folds back to an
  int), `int(str, base)` with prefixes and underscores, `int(float)` beyond
  2^63, `float(big)` (OverflowError past the double range, a new builtin
  exception along with MemoryError), `str/repr`, `f"{x:d}"` (an empty width
  is now accepted), `"%d" %`, `hex/bin`, `round`, `math.floor/ceil/trunc`,
  `bool()`, hashing consistent with floats (`hash(2**70) == hash(2.0**70)`),
  dict keys, JSON (`dumps` and big literals in `loads`), pickle
  (`PKL_BIGINT`), the bytecode cache (`codeobject_ser.c`), `bool` arithmetic
  with a bigint operand, and `c11__parse_uint`, which used to wrap silently
  on 19-digit and 16-hex-digit values and now reports the overflow.
- **Not done**: `big / x` converts both operands to double first (CPython
  divides exactly); indexing with a bigint raises TypeError, not IndexError;
  `range()`, `chr()` and other C-level int consumers reject bigints with
  OverflowError or TypeError; format codes other than `d` and `%`-widths are
  unchanged (absent); no `to_bytes/from_bytes`, no three-argument `pow`.
- **Verification**: `src/common/bigint.c` fuzzed against CPython's ints
  (12k random cases under ASan/UBSan: add/sub/mul/divmod/shifts/bitops/
  text/double/hash); `tests/011_bigint.py` (190 asserts generated from
  CPython, plus loops that cross the boundary in both tiers, json and pickle
  round trips); `tests/932_dmath_consumers.py` updated from wraparound to
  exact powers. All suites pass in release with and without JIT and in the
  debug JIT build; the bigint test passes under GC stress with evacuation.
  Benchmarks: JIT suite 0.991, interpreter 0.995 (noise). `negation_int`
  went 1.11 through the `__neg__` call chain; with the int64 case inline in
  `tinypy_int__neg__` it is 1.03 (the INT64_MIN test), `primes` 1.02.

## Interpreter and JIT coverage review (2026-12-21)

The closing pass of the performance block: where the interpreter's dispatches
go, what native code still hands back to the interpreter, and whether more
superinstructions or more JIT-covered opcodes would pay. Two diagnostics
were added to `TINYPY_JIT_STATS=1`: `resumed at <opcode>` (the opcode the
interpreter resumes at after a native exit, a histogram) and `helper calls
<opcode>` (how often native code called a RegVM helper, counted in the
helpers under a flag, `tinypy_jit_helper_calls`). `TINYPY_REGVM_OPSTATS=1`
(slow mode, no JIT) gave the dispatch and pair counts, aggregated over the 40
benchmarks.

- **Native exits**: 4.6 k resumes over the whole suite, 3.8 k of them at
  `FOR_RANGE` and the rest at `FOR_LIST/DICT/STR`: the normal end of a loop
  returning to the interpreter. No opcode sends execution back for lack of
  native support. **Helper calls**: 6 M in the suite against billions of
  native operations; `CALL_IC` 2.4 M (C builtins: `str`, `random.randint`),
  `LOAD_METHOD_IC` 1 M, `LIST_APPEND` 1 M, `BUILD_DICT` 0.6 M, `GET_ITER`
  0.5 M. The functions never compiled (`fib`, `sum`, `recursive`) are the
  memoized pure functions (`Memo__defers_jit`); `ldtk_json`, `dumps_loads_*`
  are C code. So there is no bytecode operation worth adding to the JIT for
  this suite; the one real miss was `LIST_APPEND` below.
- **`LIST_APPEND` on compact lists** (`emit_list_append`): the native
  in-place append required general (TValue) storage, so every append to an
  int or float list went to the helper (1 M calls in `comprehension_build`,
  one per element). It now stores the 8-byte payload when the list is
  compact and the value is exactly of its item type (bool lists and the
  first append, which chooses the format, stay in the helper).
  `comprehension_build` 0.72; helper calls 1 M -> 6 k; suite 0.993.
- **Interpreter dispatches** (no JIT, 2.1 G over the suite; 1.49 G without
  the synthetic `function_0/1`): `JUMP` 10.6%, `STORE_GLOBAL` 10.0% (module-
  level loop variables and accumulators), `FOR_RANGE` 7.4%, `ADD_INT` 7.3%,
  `LOAD_GLOBAL_IC` 5.8%, `LOAD_ATTR_IC` 5.0%, `MOVE` 4.9%. Pairs: `JUMP >
  FOR_RANGE` 7.4% (every interpreted `for` iteration), `FOR_RANGE >
  STORE_GLOBAL` 4.3%, `STORE_GLOBAL > JUMP` 3.5%, `ADD_INT > JUMP` 2.8%,
  `MOVE > MOVE` 1.8%, `LOAD_I16 > LOAD_I16` (8.2% with `function_0/1`, 4%
  without: literal call arguments).
- **Fusion experiment, rejected**: the backedge `JUMP` ran its target's
  `FOR_RANGE/LIST/TUPLE` step in place (no bytecode change: the header stays
  for entry and native code), and the `FOR_*` item store also ran a following
  `STORE_GLOBAL` when its inline cache hit. All tests passed, the suite moved
  0.992, but `hyperfine` counters showed *more* instructions, not fewer:
  `sequence_iteration` 1.19x instructions / 1.09x cycles, `loop_0` 1.09x /
  0.99x, `tuple_index` 1.07x / 1.09x, `function_0` 1.007x / 1.0x. In the
  tail-call interpreter a dispatch is two instructions and a predicted
  indirect branch; the fused path paid more than that in guards (target
  opcode test, iterator type test again, traced-mode test, recomputed `here`).
  Reverted. The 2026-12-04 lesson holds in the new dispatch too: a
  superinstruction pays only when it removes real work (the `MOVE` copy, an
  IC lookup), never for the dispatch alone, so `LOAD_I16` pairs, `MOVE`
  pairs and `while` loop rotation (`JUMP > CMP_BRANCH`) were not pursued.
- **HIR output** of the loop benchmarks (`TINYPY_REGVM_DUMP=1`): the fast
  copies are at the register-VM minimum (e.g. `integrate`: 6 instructions per
  iteration plus `FOR_ITER`; `__qsort`'s inner loops: 4), literals hoisted,
  no redundant moves except `i, j = L, R` through one temporary (once per
  call). Nothing exact left to add; the remaining interpreter cost is handler
  work, which the JIT takes over for hot code.

## JIT code quality, round 1 (2026-12-21)

Tooling: `TINYPY_JIT_PERFMAP` + `TINYPY_JIT_CODEDUMP` dumps are disassembled
with a `.incbin` stub (scratchpad `dis.sh`); `hyperfine --export-json` gives
cycles and instruction counts, which separate stalls from extra work.

- **LICM of guarded invariants** (`optimizer.c`, `jit_opt_licm`): checked
  `ADD/SUB/MUL_I64`, `LOAD_FIELD` and `ITEM_DATA` move to the preheader. Their
  exit is either "restart at the region entry" (no resume state, the entry
  pc) when nothing on the way to the preheader has effects that re-running
  would repeat (calls, allocations, barriers, heap writes other than list
  items, iterator advances), or the loop header's state (the latch POLL's)
  cloned with entry-side values in place of the loop-carried ones
  (`JitState::clone_of`; the builders' per-state exit tables are extended for
  clones, `exit_offsets_extend`). A loop whose single outside predecessor
  branches elsewhere gets a preheader block (edge split; phi operands
  re-ordered to the rebuilt predecessor order). Frame register writes only
  invalidate loads of that register; the collector never runs inside native
  code, so hoisted object pointers stay valid.
- **`ITEM_ADDR` split** into `ITEM_DATA` (container checks, items pointer),
  `ITEM_LENGTH` and a bounds-only `ITEM_ADDR` (`TINYJIT_ITEM_SPLIT`), so list
  and tuple headers hoist and forward. `ITEM_LOAD/STORE/ADDR` use the address
  register directly instead of copying it into R0/R1.
- **Constant `//` and `%`** (AArch64): the magic multiplier becomes a
  `CONST_I64` operand kept in a register (aux 2, `region_divmod_magic` after
  the optimizer, then licm + gvn + dce) and the quotient/remainder is built
  in the destination register.
- `TINYJIT_LOOP_FUEL` 4096 -> 32768 (loop_0 0.90).

primes' `loop_y` body went from 190 to 101 instructions, tuple_index 0.905,
vec 0.932, primes 0.97; the rest of the JIT suite is within noise (these
benchmarks are 4-20 ms and mostly memory/latency bound). All tests pass.

Rounds 1b-1h below (same day) took the JIT suite to a geometric mean of
0.886 against the round-1 binary (inline_expressions 0.41, loop_3 0.59,
inline_branches 0.63, list_sroa 0.66, nested_loops 0.70, function_0/1 0.83,
loop_0 0.83, tuple_index 0.85, numeric_redundancy 0.84; benchmarks dominated
by the runtime, dicts, JSON or floats unchanged within noise). The coalescing
fix alone (round 1h) was 0.976 over the whole suite. All suites pass in
release and in a `--debug` build (MIR verifier after every pass).

**Round 1b: loops with side entries** (`licm_multi_entry`, same file). The
inner `while` loops of `benchmarks/sort.py` (`__qsort`) never hoisted because
the region's side entries (the interpreter enters at the inner headers' pcs)
make the body an irreducible loop nest: no header dominates its latch and the
inner headers have two outside predecessors (the outer body and the side
entry). The pass now also takes each strongly connected component with
several entry edges, computes every invariant (the usual guarded/read
candidates whose operands are hoisted too or dominate every entry) once per
entry edge (in the predecessor when the edge is its only one, else in a split
block) and joins the copies inside with phis from a plain SSA construction,
dropping trivial ones; equal expressions share copies and phis (the six
`ITEM_DATA` of `a` became one value in one register, no copies at the
merges). A copied guard exits either with the frame as found (the edge is
reached from exactly one entry with nothing written before it: resume at
that entry's pc) or through the entry block's header state with the edge's
values. Two fixes found on the way: `licm_hoist_state` now takes the poll
state whose pc is the header's own (an inner loop's would resume past the
header's test), and "restart at the entry" is decided over every block that
can reach the exit point (not just its dominators) with list item stores and
frame writes counted as non-restartable (a repeated swap is not harmless).
`__qsort`'s inner loops are now `ITEM_ADDR` (bounds) + `ITEM_LOAD` + compare
+ branch + add + poll; sort 0.95-0.965, suite geomean 0.995 (noise). The
divmod magic insertion respected the terminator only by luck (debug assert):
fixed; `emit_region_item_addr_split` no longer copies a length that lives in
the destination register.

**Signs** (`jit_opt_integer_ranges`, `ranges_nonneg`): an optimistic
fixpoint over the SSA values marks which are known to be >= 0 (constants,
lengths, checked sums and products of such values, squares with constant
factors stripped so `4 * x * x` counts, masks, floor divisions, modulo by a
positive constant, phis of such values). A `DIV/MOD_I64` by a positive
constant with a non-negative dividend carries `JIT_IMM_INT_NONNEG` and the
backend drops the sign rounding and the floor fix (5 instructions of 10); an
`ITEM_ADDR` with a non-negative index carries `JIT_IMM_ITEM_INDEX_NONNEG` and
loses the negative-index path (one straight compare-and-exit). `loop_y` in
primes went from 101 to 77 instructions per iteration; the benchmark itself
barely moves because 80% of its time is `generate_trie` (str(int), 1-char
dict keys, Node allocation: memory-bound, TinyPy already 1.85x CPython), the
sieve being 10 ms of 200.

**Intervals and small-range speculation** (`ranges_intervals`,
`RANGE_BOUND`): the same pass now computes an interval for every integer
value (constants, lengths, bools, arithmetic on bounded values with exact
overflow-checked interval arithmetic, phis joined and widened to everything
after three changes) and turns every checked `ADD/SUB/MUL_I64` whose result
provably fits into a wrapping one without an exit (`JIT_IMM_INT_WRAPS`; the
backend now also emits a plain multiply for it). A region headed by a `for`
over a range gets its loop variable bounded by speculation: a `RANGE_BOUND`
guard after each entry's `RANGE_LOAD`s exits to the interpreter unless
count < 2^k, |step| and |current| < 2^k and current + count*step is within 2^k
(or, when the iterator seen at compile time counted up from >= 0, all of them
in [0, 2^k): `JIT_IMM_RANGE_HINT_NONNEG` from `region_range_entry`). The
advance ADD is marked `JIT_IMM_INT_RANGE_STEP` so the analysis knows every
value it produces is one the range yields (or one past the end) and the
loop-carried phi stays bounded instead of widening. k is the largest of
30/27/24 that removes as many checks as the smallest; no guard is placed when
no check goes away. A loop whose range later exceeds the bound deopts at the
entry; after `TINYJIT_FUTILE_LIMIT` such entries the entry is disabled (an
inner `for j in range(i)` with i growing past 2^24 is the known cliff).
loop_3 (`x = i + 1; y = x * 2; z = y - 5; a = x * y // z` at module level):
every check gone, backedge copies 6 -> 3, since without an exit state at the
redefinition the old and new values of a variable no longer interfere.

**Variable division** (`emit_divmod`): `DIV/MOD_I64` carry fact bits
(`JIT_IMM_DIV_LHS_NONNEG`, `RHS_POSITIVE`, `LHS_NOT_MIN`, `RHS_NONZERO`,
`RHS_NOT_MIN`) from the signs and intervals; each spares its check, and a
non-negative dividend with a positive divisor spares the floor correction.
The bundled SLJIT gained `SLJIT_DIVR_SW/UW` for `sljit_emit_op2r`
(`SLJIT_HAS_DIVR`; AArch64 `sdiv/udiv` into any register, operands intact),
so a division from and into colored registers needs no R0/R1 moves:
loop_3's `x * y // z` went from 17 instructions to 11 (`cbz; sdiv; mul; sub`
and the sign fix), the x86-64 path keeps `DIVMOD_SW`.

**Sinking** (`jit_opt_sink`, after load-forwarding): a pure instruction
without an exit whose only operand use is a phi moves to the start of the
predecessor the phi takes it from (dominated, not more frequent, and no
resume state outside that block names the value). Meant for the range
advance `next = i + step`, which turned out to stay put: every body exit
state names `next` (the iterator's current is the value to produce next), so
the one copy per iteration at the backedge remains; the pass stays as a
general cleanup.

A module-level `for` whose variable is consumed by `STORE_GLOBAL` right after
`FOR_RANGE` now drops the item register like the `MOVE` case does
(`region_iter_target_dead`, temporaries included since `JitEa__reads` knows
the implicit ranges of calls and builds). A body that reads the item register
itself (`x = i + 1` compiled against R[item]) still stores it to the frame
every iteration (3 instructions).

**The range loop's variable** (`RegionBuild::range_var`, `RANGE_VAR_SYNC`):
the local the `MOVE` after `FOR_RANGE` names used to be stored to the frame on
every iteration (a local the loop writes and no header phi carries: 3
instructions, in every `for i in range(n)` loop of a function whose raw-carry
budget was spent). When nothing else in the loop writes it and it is not live
at the header, it is now left pending (exits inside the body carry it in their
states as before), not written at the backedge (the next `FOR_RANGE` rewrites
it; a poll or header-redo exit re-executes `FOR_RANGE` too), and written back
once when the loop ends: `RANGE_VAR_SYNC` compares the iterator's current in
memory (still the value the region entered with) against the header's current
and stores `current - step` unless they are equal (no iteration ran here, the
frame is right), on both the exit path and an edge into region code after the
loop. numeric_redundancy 0.86. The census of frame stores left in hot blocks
(`SYNC_STATE` at freq >= 8): nested_loops 4, numeric_redundancy 4, primes 4,
descriptors 2, others 0-1: locals written on every iteration whose value is
only needed at exits (`a = i // d`), which a typed carry without entry check
plus an "iterated" flag for conditional exit stores would remove (open).

**Lazily carried locals** (`RegionBuild::lazy`, `flag_slot`): an int local
the body's first block writes (so every iteration writes it before anything
reads it) and that nothing else carries no longer goes to the frame on every
write. It becomes a hoisted header phi entered with the frame's raw payload
word, unchecked (dead until the write; side entries check it like any hoisted
register, the interpreter having written it by then), so one machine register
instead of the two of a raw carry. Exits before the iteration's write carry
the value as `TINYJIT_EXIT_IF_ITERATED` entries stored only when the loop's
"iterated" flag is set: a state slot `flag_slot` carried by a header phi of 0
from the entries and 1 from every backedge (set at the end of each block with
a backedge, after its states were built), passed as a `TINYJIT_EXIT_FLAG`
entry in the state, or as the second operand of a `STORE_REG` with
`TINYJIT_STORE_IF_FLAG` for the stores region_store_set emits on edges. The
first time round the frame still holds whatever the local was (unbound, or a
value code after the loop reads when it never ran), so the store must not
happen; `RegionReg::carried` marks the phi value until the write and merges
only when every predecessor carries it. Up to `TINYJIT_REGION_LAZY_GPRS` (4)
per loop. Measured gain is small (suite 0.998, nested_loops 0.99): with pair
stores a frame write is two instructions and the lazy phi costs a copy at
the backedge plus the flag's, so it mostly shortens the body's memory traffic. The flag's exit value comes from the state being stored (the exit
block is built after the last block, whose flag is already 1: a bug caught by
tests/jit/numeric_regions.py `unbound_after(0)`). Code after the loop inside the region (`!in_loop`) never sees
the carried value: `region_merge` makes the edges leaving the loop store it
under the flag and the register is read from memory there (caught by
tests/jit/region_range.py `walk(5, 5, 1)`: `last` must stay None). The two
entry flags live in bits 20-21: bits 17-19 of a `TINYJIT_EXIT_RANGE` entry hold the iterator
kind (a first attempt at bits 17-18 made dict and list iterators' write-back
entries look like flags: dict_iteration summed garbage).

**The range advance out of the body's exit states** (`TINYJIT_EXIT_RANGE_ADVANCE`
/ `RANGE_STEP`): a body exit state used to name `next = i + step` as the
iterator's current, which forced the advance to be computed at the top of the
body (and kept `i` and `next` interfering: a copy at every backedge). The
state now names the current the iteration started from plus the step, and the
exit stub adds them; the advance (unchecked under `RANGE_BOUND`) is then sunk
by `jit_opt_sink` to the latch, where its operand dies as it is defined.

**Coalescing** (`regalloc.c`, `coalesce_graph`): the one test was a simplified
Briggs that counted every neighbor of the pair (so in a loop with a dozen live
values nothing coalesced, and every carried value took a copy at the
backedge). Now a pair merges when the proper Briggs test (fewer than k
neighbors of degree >= k) or George's test (every neighbor of one side
interferes with the other or has degree < k) passes, and the pass repeats
while pairs merge. `inline_expressions`' latch went from 4 copies to none;
the loop variable, the accumulators and the range advance update in place.
The range loop's variable is now chosen (`range_var`) before raw carries are
assigned, so it no longer takes two registers and two copies per iteration.

`NEG_I64` whose operand interval excludes INT64_MIN is unchecked too.

Lazy locals now enter with the zero constant instead of a raw word load (the
value is dead until the write), so two of them written with the same value
have identical phis, which `jit_opt_phi_simplify` now merges (`phi_dedupe`:
same block, same operands). A join after the loop where only some paths
carry the local (the loop's end meeting a `break`) stores it on every edge
(under the flag where carried) and reads memory, like the all-carried case
(tests/jit/region_dict_iteration.py `consume_items` over an empty iterator
caught the mixed case). Left as is: the "iterated" flag costs a `mov` per
iteration in loops with lazy locals (deriving it from the range count would
need a register for the entry count instead), and region entry checks repeat
the type-version compare per entry (entry-only code).

**GC review (2026-12-21)**: the collector (`heap.c`, `immix.c`, Sticky
Immix with byte pacing, young copying, evacuation and parallel marking) is
in good shape; measured with `TINYPY_GC_STATS=1` on the suite: dicts, sort,
list_sroa and escape_partial never collect; dumps_loads_json 217 minors in
1.8 ms; ldtk_json 3 ms; gc_live_heap (40 explicit majors over 300k objects)
13 ms of 32 with 7 marker threads; primes 70 minors + 2 majors = 21 ms of
200, almost all of it marking the trie's 1.2M surviving objects once each
(inherent to a generational scheme with ~50% byte survival), rescans 156
namespace dicts per minor. Tried and reverted: a young threshold scaled by
survival (x4 at >= 50%): 16 minors instead of 70 and 15% less mark work, but
35% more cycles (primes 1.085): a 2 MB young generation is what the cache
holds, bigger minors trace cold memory. The allocation path is a bump
pointer plus per-object bookkeeping (type table, barrier bits, finalizer
registration for dicts and types with destructors); nothing cheap to take
out. Correctness under `TINYPY_GC_STRESS=1 TINYPY_GC_VERIFY=1` and forced
evacuation/young copying holds for the JIT suite after this round's region
changes. Under the global stress environment two GC tests misbehave the same
way on the committed baseline (tests/719_gc_young_copy.py expects young
copies the stress threshold prevents; tests/716_gc_immix.py does not finish in
15 minutes): they drive the collector themselves and are not meant to run
with `TINYPY_GC_STRESS` set.

**Pair stores** (`emit_value_write`): an int or bool written to the frame
(deferred writes in exit stubs, the eager `SYNC_STATE` of locals the loop
writes) was `mov tmp, #tag; str tmp; str value`; with the value in a register
it is now `mov R1, #tag; stp R1, value, [frame, #off]` through SLJIT's
`SLJIT_REG_PAIR` form of `sljit_emit_mem` (AArch64 only: the x86 backend has
no pair form, and the AArch64 pair path ignores `SLJIT_MEM_SUPP`, emitting the
store, so support is decided per target, not probed). numeric_redundancy
instructions 0.91.

Open: loop-carried phi copies at backedges are structural to deferred writes
where a check remains (the old value of a global/local is needed by the exit
state of the instruction defining the new one, so the two interfere exactly
there), and the range advance is named by every body exit state; the exit
stubs could recompute `i + step` instead of carrying it. `NEG_I64` could use
the intervals too (INT64_MIN excluded); module-level loops write the `for` variable to
the frame every iteration (RT_COPY globals); a 2-operand SLJIT `sdiv` would
drop 3 moves per variable division; entry checks of regions repeat the
type-version compare; `ITEM_ADDR`'s bounds check could use the integer-range
pass (index known non-negative and below the hoisted length).

## Threaded code, per-opcode handlers and replication (2026-12-21)

Follow-up to the tail-call dispatch below, measured the same way (clang 23,
M3 Max, release, no PGO, geometric means over the 40 benchmarks):

- **Instruction pointer**: the per-instruction table became an array of
  16-byte `RegEntry {handler, word, source ip}` records and the handler
  argument is a pointer into it (`ip`) plus the array base; the next
  instruction is `ip + 1`, so dispatch is `ldr fn,[ip,#16]!; ldr inst,[ip,#8];
  br fn` with no index scaling, sign extension, opcode extraction or table
  lookup, and `REG_SYNC_IP` reads the source ip from the entry. Handlers
  address the stream through `REG_PEEK_WORD` / `REG_FETCH_WORD` / `REG_SKIP` /
  `REG_BRANCH_REL` / `REG_JUMP_ABS`, which the loop modes map back to `pc`.
  Slow mode moves `ip` into the body's slow entry array. 0.993 alone; the
  rest of the gain appeared once handlers were aligned (below).
- **Handler alignment**: every handler is `aligned(64)`
  (`TINYPY_REGVM_HANDLER_ALIGN`). Placement alone moved single benchmarks by
  up to 10% (same instruction count, lower IPC); aligned, IPO measured 0.978.
- **Per-opcode handlers**: the specialized arithmetic/compare family (18
  opcodes), the immediate family (9), the conditional jumps (4) and `is` /
  `is not` are template expansions with the opcode as a compile-time constant
  (`REG_BINARY_SPEC_HANDLER`, `REG_I8_HANDLER`, ...). The shared handlers had
  compiled their `switch(op)` into a second indirect branch per instruction.
  0.926 (float_arithmetic and nested_loops 0.60). `REG_REDISPATCH_AS` runs
  the `_COMMIT` forms as their base opcode's handler.
- **Instruction replication** (`TINYPY_REGVM_REPLICAS`, default 2): the hot
  handlers exist in K copies (`REG_REPLICA_SET`) and instruction i of a body
  runs copy i % K (`reg_tc_copy`, also on quickening), so the indirect branch
  ending a copy has fewer distinct targets. Two consecutive compare-branches
  (float_branches) went from 1.14 to 0.80 of the pre-IPO build; suite 0.991
  with two copies (+2 KB), 0.983 with four (+20 KB, two benchmarks worse).
- `tools/gen_regvm_handler_table.py` regenerates the opcode tables from the
  handler file (run it after adding or renaming a handler).
- **Pending items done afterwards**: `LIST_APPEND` stores in place when the
  list has room and its storage accepts the value (comprehension_build 0.90);
  the specialized `FOR_*` and arithmetic fast paths no longer reset the site's
  `misses` counter on every hit (a site now dequickens after two misses since
  it was last (de)quickened instead of two consecutive ones; the suite moved
  0.975 together with the append change, with two placement-sensitive
  benchmarks moving the other way); and JIT builds compile the handlers twice
  (`TINYPY_REGVM_PROFILED_SET`): a profiling set (`reg_hp_*`, type/branch/call
  feedback recorded, run while a body is cold) and a plain one (`reg_h_*`,
  feedback compiled out), each with its own entry array in the RegCode
  (`prof_handlers`); the backedge handler moves an activation between them
  when the body's JIT state changes. The JIT suite moved 0.993 (+56 KB of binary); the
  no-JIT build is unchanged (one set). All suites pass in both builds.

Cumulative against the original switch loop (same machine, clang release,
no PGO): the no-JIT suite's geometric mean is 0.632 (the loop-heavy
benchmarks run in a third of the time: list_sroa 0.33, nested_loops 0.33,
float_arithmetic 0.35; json/pickle dumps, dominated by C code, are unchanged);
with the JIT it is 0.992. All Python tests pass in the three dispatch modes
without JIT and in tail-call mode with it, with the RegVM C tests and the
GC-stress subset. In the production configuration (`--lto full --pgo auto`) the
tail-call build is 0.8030 of the switch build without the JIT and 0.994 with it.

Of the other items considered: the Python call path already keeps frames on
the C stack, lends the caller's register window and materializes locals
lazily, so there was no "lazy frame" step left worth its complexity; the
inline-cache hit paths (globals, attributes, calls) are already a cached
index plus one guard; and a register VM has no top-of-stack to cache in a
machine register (the hot interpreter state itself now lives in registers
across handlers), so "selective register caching" does not apply as such.
The remaining ideas are two handler sets for JIT builds (profiling on/off,
to make the profiled handlers call-free too), inlining `LIST_APPEND`, and
the per-iteration `misses` reset in the `FOR_*` fast paths.

## Tail-call dispatch and direct threading (2026-12-20)

The register VM's instruction handlers moved out of `reg_run`'s giant
`switch` into `src/interpreter/regvm_handlers.inc`, written once behind a
small set of macros (`REG_HANDLER_BEGIN` / `REG_HANDLES` / `REG_HANDLER_BODY`
/ `REG_HANDLER_END`, `REG_GOTO`, `REG_UNWIND`, `REG_SET_OP`, `REG_COLD_BEGIN`)
and compiled in one of three ways selected in `include/tinypy/interpreter/perf.h`:

- **Tail-call** (default on Clang): each handler is a function with the
  `preserve_none` calling convention; `REG_DISPATCH_NEXT()` is a guaranteed
  tail call (`musttail`). The hot state (`self`, `frame`, `R`, `code`, `pc`,
  the instruction word and the per-instruction handler table) travels in
  argument registers from handler to handler; everything a handler reads
  rarely (`rc`, `source_ip`, `runtime_sites`, the consts/names tables, the
  JIT/profiling flags, the resume record) sits in a `RegExec` on `reg_run`'s
  stack frame, which stays alive because `reg_run` calls the first handler
  normally. Each handler gets its own register allocation, so an edit to one
  no longer perturbs the others (the old loop moved 20-47% on unrelated
  benchmarks from a single added branch).
- **Direct threading** (`TINYPY_REGVM_TC_DIRECT == 2`): `RegCode::handlers`
  holds one handler address per instruction, built on the first execution
  and kept in step by `reg_rewrite_opcode()` (quickening) and
  `RegCode__reset_runtime()`; the next handler is loaded straight from it, no
  opcode extraction or table lookup on the dispatch path. It costs 8 bytes
  per instruction (plus a second array, all `reg_tc_slow`, once tracing
  starts in that body). `TC_DIRECT == 1` keeps the opcode table in a register
  (no memory cost, 1.1% slower), `0` reads it through the `RegExec`.
- **Switch** (GCC, MSVC) and **threaded** (computed goto) keep the loop; the
  same handler text compiles into the `switch`. Slow mode (tracing, watchdog)
  is entered in every mode by swapping the dispatch table instead of testing
  a flag per instruction.

Hot handlers end every path in a tail call: the slow parts of `IS`, `NOT`,
`JUMP_IF_*`, `SHORTCUT_IF_FALSE_OR_POP`, `LOAD_SUBSCR` (dict probes and the
generic path), the specialized arithmetic/compare families, `*_I8`,
`CMP_BRANCH` / `CMP_I8_BRANCH` and the backedge work (GC hint, JIT entry and
profiling) are separate `noinline` handlers reached with `REG_GOTO`, so the
fast paths are call-free and need no stack frame (`MOVE` is 8 instructions,
`JUMP` 8 on its hot path). The small compare/specialization helpers and
`List__load` are always-inline; builtin iterators read their userdata at a
fixed per-type offset. Without the JIT compiled in, `REG_JIT_ACTIVE` and
`REG_PROFILING` are compile-time false (only `src/jit/native.c` installs
`regjit_hooks`), which drops every profiling call from the no-JIT handlers.

Measured on Clang 23 / Apple M3 Max, release, mimalloc, no PGO/LTO, five
rotating serial trials of the 40 benchmarks (`tools/benchmark_compare.py`),
geometric means of candidate/baseline time:

| step (no JIT) | vs previous | vs switch loop |
| --- | --- | --- |
| existing threaded mode on Clang | 0.939 | 0.939 |
| threaded + table-swap slow mode | | 0.928 |
| tail-call, table through RegExec | | 0.813 |
| + JIT/profiling flags compile-time off | | 0.772 |
| + direct threading (handler per instruction) | 0.947 | 0.731 |
| + call-free hot handlers, inline helpers | 0.963 | 0.704 |

With the JIT the interpreter runs cold code only, so the JIT suite is unchanged
(0.996), and the production configuration (`--lto full --jit on --pgo auto`)
is unchanged too: tail-call/switch 0.996, so profile-guided layout does not
hurt the tail-call handlers the way it hurt the threaded loop on GCC.
Without the JIT, PGO+LTO narrows the gap (profile-guided layout helps the
switch loop a lot) but the tail-call build still wins every benchmark or ties:
tail-call/switch 0.858.
All Python tests pass in the three modes with and without JIT, including
tracing (`911_line_tracing`, `hir_*` traced cases), the RegVM C smoke tests
and the GC-stress subset. x86-64 compiles (preserve_none/musttail exist on
both Clang targets); GCC and MSVC fall back to the switch loop unchanged.

## Generator expressions (2026-12-20)

The frontend accepts `(expression for target in iterable)` and the unparenthesized
sole-argument form, such as `sum(value for value in items)`. Expressions support
multiple dependent `for` clauses, multiple filters, unpacking targets, nested
generator expressions and assignment expressions. Asynchronous clauses and
`await` in the element or filters produce an asynchronous generator. Starred
element expansion from Python 3.15 is outside this change.

Each expression compiles to a hidden `<genexpr>` function and reuses the existing
generator/coroutine runtime. The outermost iterable and its iterator are acquired
once, when the expression is created, in the enclosing scope. Iteration, inner
iterables, filters and element evaluation are deferred until consumption. Loop
variables stay in the hidden scope. Assignment expressions bind the containing
function or module, with syntax checks for iteration-variable rebinding,
assignment expressions in iterables, and class-body assignments.

Free local bindings use shared GC cells, so changes after expression creation
and references surviving the enclosing frame see the current value. Only
bindings actually reached by these closures are boxed; generator expressions
and their nested lambdas retain only the captures they use. Captures forward
through intermediate functions, including functions compiled before a later
local assignment. Ordinary closures retain their existing behavior except for
bindings shared with a generator expression. Function, frame and code-object
layouts are unchanged.

Cell creation/load/store/delete, closure assignment and capture metadata append
operations without renumbering existing source/register operations or public
types. Both HIR lowering paths, register allocation, verification and JIT escape
analysis understand them. Boxing `self` expands implicit receiver operations
and remaps control-flow positions. Exposed C local pointers unwrap and pin their
cells; old cells are rescanned so raw writes remain visible to the collector.
Capture metadata survives code-object serialization.

Validation covers synchronous/asynchronous expressions, eager iterator errors
versus deferred body errors, short-circuit consumers, send/throw/close, late
binding, nested lambdas, walrus assignment, methods/classes, a billion-element
range consumed only twice, and invalid syntax. The C smoke checks selective
captures, local mutation by a tracing callback across collection, and execution
after serialization. The three new Python files run unchanged on CPython
3.15.3. All 222 Python/JIT cases pass with and without JIT, the RegVM C suite
and standalone HIR/optimizer checks pass, and the focused cases pass with GC
stress/verification, forced evacuation/young copying and two GC threads. The
hot generator-expression test enters native code (11 compiled regions, 336
entries and 222 native returns in the checked run).

On macOS ARM64, release Clang/mimalloc/JIT without PGO/LTO, all 40 existing
benchmarks complete seven rotating serial trials against the preceding build:
candidate/baseline geometric mean 1.0030 (+0.3% time). Fifteen trials of the
four cold frontend fixtures show +0.1% to +2.4% elapsed time and essentially
unchanged peak RSS. Timing repeated `compile()` calls inside the runtime
(nine alternating trials) shows +2.9% to +5.5% compilation time; this feature
adds a small frontend cost even for source without generator expressions.

## Tuple repetition (2026-12-20)

Tuples now bind `__mul__` and `__rmul__`: `tuple * int`, `int * tuple` and
`*=` work with primitive int64 and boolean counts. Repetition is shallow and
preserves item identity/order. Nonpositive counts produce an empty tuple;
an empty source or count one reuses the immutable source without allocation.
Unsupported operand types retain the existing reflected-operator dispatch.

The implementation is confined to `PyTuple.c`. A nontrivial repetition
allocates its final tuple once, copies the source, then doubles the initialized
prefix with nonoverlapping `memcpy` calls. Source slots are fetched after the
allocation, and copying cannot invoke Python or collect. Counts and total
object bytes are checked before multiplication/allocation, including header
and alignment against the allocator's signed-int size accounting. Oversized
results raise ValueError, following the existing list repetition convention.

The numeric interpreter/JIT paths and the list implementation are unchanged.
On macOS ARM64, release Clang/mimalloc/JIT without PGO/LTO, medians of 13
rotating serial trials compare the previous `tuple(values * n)` workaround
with direct `source_tuple * n`. Times are aggregate workload milliseconds,
with source construction outside the timer and fixed loop counts defined
per workload in the fixture generator.

| Source / repeat count | Previous workaround | Direct tuple | Speedup |
| --- | ---: | ---: | ---: |
| 16 integers / 16 | 6.479 | 3.340 | 1.94x |
| 8 object references / 16 | 9.327 | 3.543 | 2.63x |
| 16 booleans / 16 | 5.672 | 3.294 | 1.72x |
| 1 None / 256 | 8.017 | 3.502 | 2.29x |
| 128 integers / 128 | 25.523 | 18.015 | 1.42x |
| 16 integers / 1 | 10.515 | 1.217 | 8.64x |
| Nonempty source / 0 | 6.652 | 1.920 | 3.46x |
| Empty source / maximum int64 | 6.570 | 1.264 | 5.20x |

Reproduce with `python3 tools/tuple_repeat_compare.py BASELINE CANDIDATE
--runs 13 --output results.json`. The candidate also runs the unchanged
workaround as a control; its medians stayed close to baseline. All 40 general
benchmarks pass across seven alternating trials: candidate/baseline geometric
mean 0.9980 (approximately unchanged, -0.2% time).

Coverage includes both operand orders, in-place rebinding, one/empty identity,
negative and extreme counts, booleans, shallow aliases/cycles, invalid counts,
reflected user operators and invalid direct-method receivers. Hot-code tests
change multiplication from integers to tuples and back after JIT warmup.
All 219 Python/JIT cases pass with and without JIT, as does the complete
RegVM C suite. The tuple and hot-repetition cases also pass in both builds
with GC stress/verification, forced evacuation/young copying and two GC
threads; their shared semantic checks also pass on CPython 3.15.3.

## try/else/finally semantics (2026-12-20)

The frontend now accepts `try/finally` and `try/except/else/finally`, with
optional `else`/`finally` after handlers. `else` runs only on normal fallthrough
from the try suite; exceptions from else bypass those handlers. Loop else
clauses already existed and retain their behavior.

Finally cleanup runs on normal completion, uncaught exceptions, handler or
else failures, returns, break and continue. Nested cleanup runs from the
innermost region outward. An overriding return/raise/break/continue in finally
replaces the pending transfer. A loop inside finally can break/continue
internally without discarding the outer pending return. Return expressions
are evaluated before cleanup, with their values retained across calls, GC,
yield/await and mutations of observable locals.

The compiler wraps the complete try/except/else in a cleanup handler and emits
finally suites on normal, exceptional and non-local exit paths. Clause token
boundaries are found before compiling the try body, so early exits can emit
their later cleanup suite. Temporary parser state is restored after replay;
cleanup metadata uses frontend arena storage. Replaying a large suite at
multiple exit sites can increase generated code size. Code without cleanup
keeps its existing return path.

Two source operations are appended without renumbering existing operations:
`SAVE_RETURN` snapshots a return operand into non-local temporary storage
before cleanup; `RAISE_CURRENT` resolves a bare raise dynamically. The latter
uses the nearest handled exception in the active call chain and raises
RuntimeError when none exists. Internal `RE_RAISE` still consumes the saved
handler payload. Implicit exception chaining also searches past active try
guards, and avoids assigning an exception as its own context. Register
liveness/verification and both HIR-to-register lowering paths understand the
new operations; bare raise has no explicit input register.

Validation covers ordinary and overriding transfers, nested handlers and
clauses, identity/lifetime, generator close/throw, async cleanup/await and
async-with nesting, single-line suites, class/module bodies and syntax errors.
The original disabled finally tests are enabled. The C smoke checks a trace
callback mutating a local during cleanup while its previously evaluated return
stays unchanged, and execution after code serialization/deserialization.
`tools/finally_verify.py ENGINE` compares 125 combinations of nested finally
and loop/return/raise transfers with the host CPython. The language reference
is [the Python try statement](https://docs.python.org/3/reference/compound_stmts.html#the-try-statement).

Final checks: all 218 Python/JIT cases pass with and without JIT; both builds
match CPython 3.15.3 on the 125-case differential matrix. The complete RegVM C
suite and standalone HIR/optimizer verification pass. Four focused Python
cases and the new C smoke pass in both builds with GC stress/verification,
forced evacuation/young copying and two GC threads. The hot-finally test also
runs native code (4 compiled regions, 7 entries, 6 native returns and 1 resume
in the checked JIT run).

## Selective small_map adoption (2026-12-19)

The new typed `small_map` now also backs short-string constant deduplication
in the compiler, `chunked_array2d` coordinates, and pickle's load-time type
remapping. These use four inline entries. The baseline already includes the
user's new pickle memo map; its speedup is separate from the changes below.

Compiler string keys compare and hash their contents, including embedded
NULs, rather than their pointers or struct padding. Key bytes remain in the
frontend arena. Heap storage is destroyed on both successful context pops
and parse errors, including errors with several live nested contexts.

Chunk payloads keep their existing allocations and one-chunk access cache.
GC marking, destruction, clear, removal, movement and copying use the typed
map API. Copies reserve their known entry count and own separate payload
buffers. Public iteration preserves the previous signed `_i64` coordinate
order by sorting a temporary array; hash-table iteration order stays internal.
Every potentially allocating map insertion/reservation checks for OOM.

macOS ARM64, release Clang/mimalloc/JIT, ARM AES/NEON enabled, PGO/LTO off;
13 alternating trials after a warmup, median workload times in milliseconds:

| Workload | Previous map | New map |
| --- | ---: | ---: |
| Compile 256 distinct strings, 200 times | 14.639 | 7.808 |
| Compile 16,384 distinct strings, 5 times | 40.125 | 13.098 |
| Build 16,384 chunks, twice | 30.153 | 3.053 |
| Read 212,992 cells across 16,384 chunks | 14.864 | 7.200 |
| Load a small pickle, 100,000 times | 6.897 | 6.212 |

The chunk change has tradeoffs. Building 256 chunks 128 times takes
2.449 -> 2.877 ms (+17.5%). Copying 16,384 chunks twice takes
0.329 -> 0.935 ms (2.84x), since it rebuilds a hash index instead of pushing
sorted entries. Iterating those chunks twice takes 0.866 -> 2.620 ms (3.03x),
including sorting to retain public order. With four chunks, construction
improves 2.385 -> 2.159 ms and reads 5.071 -> 4.874 ms; iteration/copy cost
1.109 -> 1.340 ms and 0.645 -> 0.677 ms. The chunk migration favors growing
and querying worlds over workloads dominated by copying or enumeration.

Maps retained after investigation:

- Code-object name indexes, argument indexes and compiler global-name maps:
  integer/pointer binary search remains faster at common intermediate sizes.
  An experimental conversion of `names_inv` and `kw_to_index` made small
  function compilation 11% slower, compilation with 16 names 27% slower,
  and calls with 16 default arguments 13% slower. It was reverted.
- Line profiler: an experimental conversion did not improve real profiled
  workloads with 1, 4 or 64 source files. It was reverted.
- Debugger scope cache: one-entry lookup improves about 0.9 -> 0.4 ns in the
  focused benchmark, four entries take about 1.6 -> 1.8 ns, and 16 entries
  regress about 2.8 -> 12.4 ns. This does not justify changing the cache.
- `NameDict`: its cached name hash gives roughly 1.8--3.2 ns lookups across
  16--16,384 entries versus 11--13 ns for a direct new-map substitution.
  Its versioned inline caches and four-entry initial capacity remain intact.
- Python dictionaries retain their equality/error, insertion-order and JIT/GC
  contracts. The new map's raw-key defaults and non-reentrant callbacks are
  not a direct replacement. The generic `hashmap` has no active callers.

Reproduce the application workloads with
`python3 tools/small_map_compare.py BASELINE CANDIDATE --runs 13 --output results.json`.
`tools/small_map_bench.c` contains the focused old/new lookup benchmark and
links with the same release-library flags/dependencies as
`tests_c/run_regvm_tests.sh`. Build times below a microsecond in its CSV need
repeated measurements; application timings above decide the migrations.

Validation: all 215 Python/JIT cases pass with and without JIT, and the
complete RegVM C suite passes. Regression coverage includes string-content
deduplication and lifetime, nested-context error cleanup, inline/heap chunk
growth, order, independent copies, removal/movement/reuse, and pickle type
remapping/error cleanup beyond inline capacity. The four compiler/chunk/pickle
cases also pass with GC stress/verification, forced evacuation/young copying
and two GC threads in both builds. All 40 general benchmarks pass; seven
alternating trials give a candidate/baseline geometric mean of 1.0013
(approximately unchanged).

## Homogeneous primitive list storage (2026-12-19)

Lists can now store exact booleans in one byte and exact `int64`/`float64`
values in eight bytes per element. The element type lives in the list's
metadata; `py_TValue` remains 16 bytes. No NaN boxing, integer range reduction
or float precision reduction is involved. Bool, int and float stay distinct:
mixing them, adding an object or storing a different type generalizes the
buffer to TValues. An unexposed empty list may select a new format on its
next insertion.

Literal construction and virtual-list materialization select storage from
the initial values. Appends/comprehensions select it on their first value.
Copy, slicing, repetition, concatenation of matching formats, iteration,
reversal and sorting preserve compact storage. Sort keeps its working buffer
in a separate rooted list while callbacks see an empty original, preventing
a key function from freeing that buffer by changing the original's format;
mutation is reported after restoring the sorted contents.

The public mutable-pointer APIs (`py_list_data`, `py_list_getitem`,
`py_list_emplace`) materialize general storage and permanently keep that
format for the list. Exposed lists join the GC's rescan set, including when
first exposed after promotion, so later raw C writes remain visible to minor
collections. `py_newlistn` retains general storage for its C caller's
uninitialized cells. Internal readers use value copies instead of exposing
mutable pointers, including JIT sampling, tuple conversion, JSON and pickle.

GC pacing charges actual buffer widths; compact payloads contain no references
and need no element tracing. The RegVM and native JIT handle compact reads,
writes and iteration. Native address calculations guard the storage format
and use its stride; changing format exits before a mismatched store. General
TValue access paths guard their layout too.

Validation: 215 Python/JIT tests pass both with and without JIT; all 40
benchmarks and the complete RegVM C suite pass. New Python and C tests cover
storage widths, exact types, integer limits, signed zero/NaNs, growth,
aliases, mutation, sorting callbacks, representation changes in hot loops,
and raw C writes after promotion. Four focused Python tests and the C storage
smoke also pass with `TINYPY_GC_STRESS=64`, `TINYPY_GC_VERIFY=1`, forced
evacuation/young copying and two GC threads.

On macOS ARM64, release Clang/mimalloc/JIT without PGO or LTO, comparing with
the pre-change executable at `f6af37a`:

- `primes.py` maximum RSS (`/usr/bin/time -l`): 239,452,160 -> 165,462,016
  bytes, or 228.4 -> 157.8 MiB (-30.9%). Its sieve payload is now 4.8 MiB
  instead of 76.3 MiB.
- Seven alternating process-time samples: median 254.6 -> 214.1 ms (-15.9%).
- `sort.py` process-time medians: 20.0 -> 19.8 ms (approximately unchanged).

## Primes memory and known-size dict reservation (2026-12-19)

`benchmarks/primes.py` passes its assertions. An independent Eratosthenes
check confirms 348,513 primes up to 5,000,000 and all nine prefix matches.
Single-run maximum RSS on macOS ARM64, measured with `/usr/bin/time -l`:
228.5 MiB for the release mimalloc/JIT build, 227.5 MiB without JIT, and
197.6 MiB for the installed CPython 3.15.3. The JIT is not responsible for
the large footprint.

The live structures explain most of the peak:

- The sieve list holds 5,000,001 16-byte TValues: 76.3 MiB, versus 38.1 MiB
  of 8-byte references in CPython. It remains alive while the trie is built.
- The trie has 613,782 nodes and as many children dictionaries. Together
  with transient objects they occupy about 82 MiB of committed Immix blocks.
- Dictionary entry buffers reserve 52.5 MiB (29.1 MiB unused), with another
  5.7 MiB of index buffers. There are 322,824 empty dictionaries, 182,393
  with one child and 52,252 with two children.
- The prime list buffer adds 6.5 MiB; finalizer pointer buffers about 4.7 MiB.

A full collection after `find()` returns reclaims the large lists and trie;
the population returns to a few hundred objects. Finalizer buffer capacity
and allocator caches can remain resident. `tinypy.memory_usage()` and
`memory_usage_info()` count VM/managed heap storage, omitting the external
list/dict buffers, so they substantially underreport this workload.

Dynamic dictionaries keep their four-entry initial allocation. Only
`tinypy_dict_reserve()` (called by `RBC_BUILD_DICT` with a literal's known
pair count) now reserves that exact count, saving 120/80/40 bytes for
one/two/three-pair literals. Growth beyond the reservation follows the normal
vector policy. This does not reduce `primes.py`'s peak: its children
dictionaries start as `{}` and their eventual size is unknown.

Validation: the full `tests_c/run_regvm_tests.sh` suite, including the new
`dict_reserve_smoke` checks for dynamic capacity, literal capacity, growth,
order and GC edges; 19 dictionary/GC/JIT Python tests; and `primes.py`.
The final benchmark still peaks at 239,550,464 bytes (228.5 MiB).

## C test runners repaired (2026-12-19)

The C tests had drifted from the code. Hand-written stub headers
(`tests_c/*stubs`) stood in for the runtime, the runners pointed at old
`tests/` paths, and smoke tests compiled with the library's `-DNDEBUG` had
their asserts compiled out (the shape tests read a stub-only field inside
`assert`). Now:

- `tests_c/run_regvm_tests.sh [BUILD_DIR]` builds every `tests_c/*_smoke.c`
  that runs on the library against a real build (default
  `build-mimalloc/release-clang-arm64`, JIT builds too), with that build's
  flags from `compile_commands.json`, `-Wall -Wextra -Werror` and asserts
  enabled. It also syntax-checks the VM's units and runs `dispatch_probe` and
  `hotloop_layout_smoke.py`. `run_hir_tests.sh` keeps the standalone HIR
  tests.
- `adaptive_smoke`, `namedict_smoke`, `shape_smoke` and `shape_ic_smoke` run
  on the real VM (real modules, classes, names and values) instead of fakes.
  `adaptive_smoke` still includes `regvm.c` for its static helpers, compiled
  with the library's NDEBUG; it re-enables `assert` afterwards. The name
  dictionary test follows the current contract: rebinding a name keeps its
  slot and version.
- `reglower_smoke` builds dense synthetic code objects (a location per
  word, a root block); the fused immediate no longer leaves a NOP, and
  malformed code is rejected as invalid.
- `tests/run_mir_tests.sh [JIT_BUILD_DIR]` (was `run_frontend_tests.sh`) runs
  the MIR/LIR/register-allocation examples against a JIT build. The
  stack-bytecode frontend tests (`examples/frontend_smoke.c`,
  `frontend_edgecases.c`) were removed: the library no longer builds that
  frontend. The stub directories are gone.
- `tests/155_match_patterns.py` passes in debug builds: the `py_dict_*` C
  API asserted an exact dict, but mapping patterns (and the API's contract)
  take dict subclasses, whose native storage they use.

## Callees with control flow inlined into regions (2026-12-19)

The region inliner (`region_callee`) took branch-free numeric callees only:
both arms of an `if` computed, then a select. A callee that indexes or
stores into a list, or reads an attribute after its first branch
(`callee_needs_blocks`, `plan->cfg`), is now built as a DAG of MIR blocks
(`callee_dag`):

- Blocks start at the callee's entry, at branch targets and after each
  branch or return. Callee code jumps forward only, so PC order is a
  topological order. `callee_walk` runs one block up to its branch
  (`CV_BRANCH`), jump (`CV_GOTO`), the next block (`CV_JOIN`) or a return.
  `and`/`or` chains whose jumps share targets need no duplicated code.
- Joins (`callee_merge`): equal abstract values stay; numbers of one type,
  or list pointers of one field, meet in a phi (up to 8 predecessors;
  `CalleePhi` operands are ordered once the region's CFG is rebuilt);
  anything else is unusable after the join. The parameters the plan reads
  as numbers are converted (and checked) once at the callee's entry, so a
  parameter reassigned in one arm meets the other arm's value in a phi.
- Returns meet in one block, with a phi for numbers. Every path must return
  the same kind: None, a number of one type, or the same object.
- Every block starts from the caller's register states as they were at the
  call, and so does the code after it.
- List fields: `region_load_list_field` loads the list pointer
  (LOAD_FIELD of type list; the instance's class and shape checked once per
  entry when the receiver is invariant). ITEM_ADDR's pointer mode
  (`TINYJIT_ITEM_POINTER`) indexes it. ITEM_LOAD reads items typed by a
  sample of the list the frame holds (`list_item_type`: bool, int or float;
  guarded). ITEM_STORE stores numbers. `not` of a bool is `NOT_BOOL`
  (`xor 1`).
- After a heap write only instructions that cannot leave may run on that
  path (`callee_quiet_op`; the flag is ORed at joins): an exit inside the
  callee resumes at the call's window start and would run the call again.
  Exits after the callee resume after the call.
- Sides that never ran: a callee compiled before one side of a branch was
  taken has no feedback there (`primes`' `step3` under `x > y`, false for
  every `y` while `x == 1`, when `loop_y` gets hot). An empty attribute
  cache takes the slot from the object the frame holds
  (`callee_frame_field`, the rules of `reg_attr_cache_fill`; class and shape
  are checked as for a profiled site), an unprofiled use takes that value's
  type, and an unprofiled numeric op its operands' known types (else int; a
  wrong guess is a guard).

`primes`' `loop_y` is now one region with `step1`..`step3` inlined (2
blocks, no side entries). Its code then showed what every call still
repeated, fixed next:

- Load forwarding (`jit_opt_load_forwarding`, a MIR pass after
  redundant-guards): a LOAD_FIELD or ITEM_ADDR repeating a dominating
  identical one reuses its result when no path between them may change what
  it reads. Item stores never do (one list item: not an instance slot, a
  frame register, a list's length or items pointer); a STORE_REG or copying
  ITEM_LOAD only for its own register; any other write, call or allocation
  (the collector may move objects) ends it. `self.limit` is read once per
  iteration instead of four times, and `self.prime[n] = not self.prime[n]`
  computes its item address once. `guard_invalidates` lets GUARDED_REG
  checks cross item stores too.
- A pending copy read as a number (`region_int`/`region_exact_float` on an
  `RT_COPY`, such as an argument MOVEd into a call window) checks and reads
  its source instead of copying the value through memory first, and the
  copy keeps that number, unwritten.
- What the callee's entry block loaded or checked in the caller's registers
  stays known in its other blocks and after the call (the entry block
  dominates them): `x` is checked once per iteration, not per call.
- Callee blocks are created in PC order (`RegionCallPlan::reached` from
  planning), so layout keeps the source order and `n % 12 == 1 or n % 12 ==
  5` fuses into `cmp; ccmp; b.ne`.
- ITEM_ADDR tests `0 <= index < length` with one unsigned compare and uses
  the index and container registers in place; a negative index takes a
  second path (the old code moved both into temporaries and tested the sign
  first).

Against 7a40561 (JIT release): `primes`' `loop_x` phase 167-190 -> 52 ms
(3.4x), `benchmarks/primes.py` 374 -> 250 ms (0.67), `jb_index` 0.86,
`jb_store` 0.63; the rest of the suite unchanged.
Tests: `tests/jit/region_inline_cfg.py` (shared `and`/`or` targets, an arm
that never ran at compile time, a parameter reassigned in one arm, several
returns, a field's list replaced and its item type changed, a guard failing
right after an inlined call that toggled a flag),
`tests/jit/region_load_forwarding.py` (an attribute stored, a list replaced
or grown, a register rebound between two reads; item stores between reads;
negative and out-of-range indices).

## List stores in regions and backedge copies (2026-12-19)

**List stores.** `xs[i] = v` inside a loop was a hole: the region left and
re-entered through a side entry at every store. Now a region stores into a
real list (`region_list_store`): ITEM_ADDR's checked item address (its type
and version checks once per entry when the list's register is unwritten),
then the new `ITEM_STORE` writes a number from its register (int, bool,
float) or copies any value from memory.

- The write barrier: only a heap reference can create an old-to-young edge.
  One stored into an old list not yet in the remembered set
  (`TINYPY_GC_UNLOGGED`) leaves through the guard, and the interpreter's
  store logs the list, so the following stores stay native until the next
  collection.
- The interpreter does not profile stores (an inline handler in `reg_run`,
  left alone). A store is speculated on a list when a profiled list read
  (LOAD_SUBSCR) of the function indexes the same container (the same local,
  or the same attribute of it), or when that container is a list in the
  frame running the hot loop (`tinyjit_compile_frame`, loop requests only).
  ITEM_ADDR checks the guess.
- `region_form` counts subscripts as work, and `LOAD_BOOL True/False` is a
  region constant, so `for j in range(...): flags[j] = False` is a whole
  region iterating the range in registers.

**Backedge copies.** A checked `x += 1` kept the old value alive in its
guard's resume state, so the result could not take x's register and every
iteration copied it back (`mov x6, x2`), the paths that skip the add
copying it the other way. Checked adds and subtracts are now
`JIT_LIR_FLAG_RESTORABLE`: the allocator lets the result share the first
operand's register when only the state still reads the operand, and the exit
stub recomputes it (`sub x6, x6, #1`) before writing the state. `jb_cond`'s
loop counter is one `adds x6, x6, #1`.

Against 7a40561 (JIT release): list stores (`jb_store`: a counting loop and
a sieve) 46.4 -> 30.3 ms (0.65), `jb_cond` 0.85. The production suite is
unchanged (no benchmark stores into lists in a loop; the renamed registers
measure as noise).
Tests: `tests/jit/region_list_stores.py` (also under GC stress with
evacuation, an old list storing young objects), `tests/jit/overflow_restore.py`.

**Truth of values in memory.** `if flags[i]:`, `while node:` or `if
o.items:` ended a region (generic truthiness). `JIT_OP_TRUTH` decides it
inline without Python code, as `py_bool` would: bool, int, float (NaN true,
-0.0 false) and None by value; list, tuple, dict and str (inline or heap) by
length; instances of classes without `__bool__` / `__len__` are always true
(their lack checked by type_version). Any other type exits, and the
interpreter runs `__bool__` / `__len__`. The instance types and the decision
to emit it come from the frame running the hot loop (the value itself, its
attribute, or a sample of the list or tuple it is an item of,
`region_truth_plan`); when one of them has a Python `__bool__` / `__len__`,
or there is no such frame, the test stays a hole as before.
`jb_truth` (a list of bools, a linked list, an attribute): 76.2 -> 23.8 ms.
`tests/jit/region_truth.py`.

**`primes`** stayed where it was: its sieve calls `step1`..`step3` from
`loop_y`; the island inliner expands them, but each call keeps ~80
instructions of call checks (method cache, argument copies, callable and
recursion checks) that a region would hoist, and the region inliner only
inlined branch-free numeric callees (both arms computed, then a select).
Done the same day: see "Callees with control flow inlined into regions".

## Attribute reads in regions and region block layout (2026-12-18)

**Attribute reads.** A loop reading attributes (`self.step + self.data[i]`)
did not become one region: a field read was region-capable only when the
next use was a numeric operation, and neither a compare-branch (`total <
self.limit`) nor a subscript (`self.data[...]`) counted, so those reads were
holes the region left and re-entered every iteration.

- `region_use_type` counts compare-branches (`CMP_BRANCH`, `CMP_I8_BRANCH`)
  as numeric uses, typed by their profile.
- Any other field value is copied into the register (`region_copy_field`),
  as a subscript copies a non-numeric item: `LOAD_FIELD` of no type gives the
  checked slot's address, `ITEM_LOAD` copies the value from it.
- In a region that runs no Python code, an instance whose register the
  region never writes (a local or a global) has its class, shape and the
  type_version checked once per entry, side entries included
  (`region_entry_object`, `TINYJIT_FIELD_CHECKED`): nothing inside can store
  an attribute (stores are holes, re-entered through the checks) and no
  collection runs. Each read still checks the field value's type.

`jb_attr` (the loop above): 70.8 ms -> 19.1 ms. Tests:
`tests/jit/region_fields.py` (holes that store, add an attribute or change
`__class__`, `exec` rebinding, globals, a list becoming a tuple, many
objects), also under GC stress with evacuation.

**Block layout.** Region blocks were emitted in MIR order: an exit block
could sit between the loop body and its latch, and merge blocks that only
jump were jumped through. After register allocation `lir_layout_region`
reorders the LIR blocks: each block is followed by the successor it prefers
(a JUMP's target, a branch's first successor in bytecode order), region
exits (RETURN) go last, block 0 stays the entry, fall-through blocks keep
their successor next. Jumps to blocks that only jump go to the final target
(`lir_jump_target`). The hot path of `jb_cond` now takes one branch per
iteration (the backedge) instead of three.

Production build, whole suite (geomean): 0.915 of f007949 (phase 3: 0.947);
`function_0`/`function_1` 0.80, `loop_0`/`loop_0_if`/`loop_1` 0.81,
`float_branches` 0.87, `sort` 0.90. Micro-benchmarks against phase 3: bit
tests 0.65, compare chains 0.84.

Next candidates seen here: stores into real lists in regions (`primes`'
`self.prime[n] = not self.prime[n]` is a hole every iteration), and the phi
moves on loop backedges (values carried through two registers).

## SLJIT code generation, phase 3: new SLJIT operations (2026-12-18)

New operations in the bundled SLJIT (`lib/sljit`, see its API_CHANGES), each
native on AArch64 with an equivalent sequence elsewhere, covered by SLJIT's
own tests (test83-test86: every condition pair, operand form, bit, field and
far/backward jump; run on AArch64 and on x86-64 under Rosetta):

- `sljit_emit_ccmp`: a conditional compare (CCMP / CCMN, 5-bit immediates or
  a register): "if `type` holds, compare; else set the flags so `else_type`
  holds". Elsewhere a short jump over the compare (a constant comparison
  sets the flags when `else_type` is not the inverse of `type`);
  `SLJIT_HAS_CCMP` says it is native.
- `SLJIT_MULH_SW` / `SLJIT_MULH_UW` (`sljit_emit_op2r`): the high word of a
  product (SMULH / UMULH; x86-64: one-operand IMUL / MUL, rax and rdx saved
  around it; Win64 passes a syntax check only). `SLJIT_HAS_MULH`; x86-32 and
  the other targets have none.
- `sljit_emit_bit_jump`: jump on one bit (TBZ / TBNZ, +-32KB, farther through
  the inverse test over a long jump); elsewhere TEST + Jcc, the sign bit a
  comparison with zero.
- `sljit_emit_extract`: a bit field (UBFX / SBFX); elsewhere two shifts, or
  on x86 a shift and a mask.

Their use in the JIT (`src/jit/native.c`):

- Constant `//` and `%` take the high word with MULH (no unused low half,
  no move into R0 first).
- Compare chains: a region block holding only an int compare and its branch,
  reached only from the block before it, whose outcome goes where that
  block's branch already goes, folds into it with CCMP (`if a < b and c < d`,
  `x == 1 or x == 5`, longer chains too); the folded blocks emit nothing
  (`emit_compare_chain`; `tests/jit/compare_chains.py`).
- Guard chains: consecutive checked INPUTs of one PC and state (types of
  frame registers, the type_version) leave through one jump; the payloads
  load after (`emit_input_chain`). The three checks of a variable `//`/`%`
  chain the same way.
- Bit tests: `x & m` or `x % 2**k` compared with zero, the AND having no
  other use, test x directly: TBZ / TBNZ for one bit, TST otherwise; `x < 0`
  / `x >= 0` test the sign bit. `(x >> k) & (2**n - 1)` is one UBFX
  (k + n <= 64). Folding is decided before register allocation (single use,
  adjacent) and checked again on both sides at emission (`lir_fold_pair`)
  (`tests/jit/bit_tests.py`).
- `min`/`max` of two ints or floats select without a branch (CSEL / FCSEL,
  SLJIT's existing select); ties and NaN keep the first argument
  (`tests/jit/minmax_select.py`).

Not added: MSUB (TinyPy's int arithmetic checks overflow, a fused multiply
would change float rounding, and the remainder of a constant division is
already as short), CINC/CNEG (only `abs(int)` would use them).

Production build, whole suite (geomean): 0.942 of f007949 (phase 2: 0.953);
`loop_3` 0.90 and `dict_lookup` 0.89 against phase 2 (noisy machine: ±7% between runs of one build). Micro-benchmarks
against phase 2 (JIT release): constant `//`/`%` 0.875, bit tests and min/max
0.98. The x86-64 build (compile_commands rebuilt with `-arch x86_64`) passes
the whole suite under Rosetta.

Seen while here, for later: region block layout leaves jump chains in hot
loops (a block that only jumps, exit blocks between the body and the
backedge), worth several taken branches per iteration in `jb_cond`.

## SLJIT code generation, phases 0-2 (2026-12-18)

Better use of what SLJIT already offers and fixes to the code the JIT emits,
before adding new SLJIT operations (phase 3). Medians, production build
(`--lto full --jit on --pgo auto`, arm64), baseline f007949:

| Benchmark | Before (ms) | After (ms) | Ratio |
| --- | ---: | ---: | ---: |
| dict_iteration | 16.82 | 13.65 | 0.812 |
| tuple_index | 5.40 | 4.43 | 0.821 |
| inline_branches | 7.87 | 6.53 | 0.830 |
| vec | 17.81 | 15.28 | 0.858 |
| loop_2 | 8.78 | 7.56 | 0.861 |
| sequence_iteration | 10.45 | 9.31 | 0.891 |
| simple | 11.64 | 10.43 | 0.896 |
| dict_lookup | 8.98 | 8.13 | 0.905 |
| whole suite (geomean) | | | 0.959 |

Micro-benchmarks (JIT, clang release): conditions 0.59, list indexing 0.75,
constant multiply 0.88, constant `//`/`%` 0.88, guards 0.89. No-JIT PGO:
geomean 0.998; `primes` 0.88 (its `and`/`or` conditions), and +5-8% on
`numeric_redundancy`/`descriptors`, whose register code is identical (PGO
layout, see the memory notes on dispatch perturbation).

- **Fuel in a register.** The backedge budget lives in S2 (the entry PC is
  only needed by the entry dispatch): `subs; b.eq` per backedge instead of a
  load, subtract and store. Every return writes it back (`emit_native_return`).
- **Conditions without booleans** (`compiler.c`, `Ctx__emit_cond`): `if`,
  `while`, `elif`, ternaries and comprehension filters compile `and`, `or`
  and `not` (through parentheses) to chains of conditional jumps, so each
  comparison feeds its branch directly (fused compare-branch in the JIT,
  `POP_JUMP_IF_*` in the interpreter). Operands are still evaluated once, in
  order, their truth tested once (`tests/condition_chains.py`).
- **Booleans by `cset`.** A comparison whose result is kept is materialized by
  `sljit_emit_op_flags` (`emit_compare_flag`) instead of two branches.
- **16-byte values indexed by `add ..., lsl #4`** (`emit_value_index`, through
  `sljit_emit_op2_shift`; `lea` or `shl+add` on x86-64).
- **Arithmetic that cannot overflow is unchecked** (`TINYJIT_INT_WRAPS`):
  iterator indexes, dict entry addresses and a range's remaining count. The
  range's current value keeps its check (RangeIterator clamps it).
- **Constant `//` and `%`**: no INT64_MIN check (a constant divisor other than
  -1 cannot overflow); the floor fix-up stays a predicted branch (a branchless
  version adds three dependent operations and measured no better).
- **List/tuple guards checked once per entry.** In a region that runs no
  Python code, `ITEM_ADDR` no longer checks `type_version` per access (the
  entry does, as for methods and dict probes), and a container the region
  never writes (a local or a global) has its exact type checked by
  `CHECK_TYPE` at every entry, side entries included
  (`TINYJIT_ITEM_TYPE_CHECKED`/`TINYJIT_ITEM_VERSION_CHECKED`). Length and
  storage are still read at every access (holes may resize the list).
- `region_iter_target_dead` asks escape analysis whether an instruction reads
  the loop target (`JitEa__reads`) instead of decoding operand fields.

Already in place: power-of-two multiplies with overflow (`lsl` + compare
back, f007949). Not done here: loops over attribute fields of objects
(`jb_attr`) do not form regions, as a field load is region-capable only for a
numeric consumer. Phase 3 (new SLJIT operations): `ccmp` chains for guards,
`cinc`/`cneg`/`csneg`, `msub`, `tbz`/`tbnz`, `ubfx`/`sbfx`, and a high-half
multiply for constant division (today `smulh` comes with an unused low half).

## Memory footprint (2026-12-17)

Peak memory had grown past CPython and, on `primes.py`, past PyPy. Most of it
was not live data. Peak physical footprint (`/usr/bin/time -l`, MB) of the
production build (`--lto full --jit on --pgo auto`, macOS arm64), before and
after; "copy" is the same build with `TP_LARGE_NO_REMAP` (see below), an upper
bound. PyPy is the Homebrew PyPy 2.7 (scripts using Python 3 syntax fail on it).

| Workload | Before | After | Copy | CPython 3 | PyPy 2.7 |
| --- | ---: | ---: | ---: | ---: | ---: |
| `benchmarks/primes.py` | 354.3 | 227.2 | 235.1 | 192.0 | 245.3 |
| `benchmarks/loop_4.py` (2M-key dict) | 267.1 | 103.9 | 107.2 | 227.1 | 401.5 |
| `benchmarks/gc_live_heap.py` | 44.6 | 25.0 | 24.9 | 31.3 | - |
| `benchmarks/dict_iteration.py` | 23.8 | 11.2 | 14.5 | 21.9 | - |
| `benchmarks/sort.py` | 12.6 | 7.5 | 7.5 | 10.7 | - |
| 2M ints appended to a list | 113.9 | 36.4 | 39.7 | 84.4 | 169.4 |
| `[False] * 5000001` | 117.8 | 79.6 | 79.6 | 43.7 | 58.1 |
| 500k instances with an empty dict attribute | 164.0 | 79.4 | 82.6 | 88.1 | 66.3 |
| 500k one-key dicts | 192.0 | 132.0 | 135.3 | 119.2 | 177.7 |

Over the 40 benchmarks the production build is also 4% faster (geometric mean of
time ratios 0.960; `loop_4` 0.62, `comprehension_build` 0.78, `primes` 0.84).

- **Large blocks (`build/large_blocks.c`).** Through mimalloc every growth step
  of a big container copied it into a fresh region, and the old ones stayed
  committed until a purge (a second later at the earliest): a 48 MB list
  peaked at 115 MB. Requests of 512 KB or more now get their own reservation
  inside one 64 GB address range, reserved on the first such request (a
  256 GB reservation cost 0.35 ms of process teardown) and aligned to its size,
  so `free` recognizes them with a mask. A reservation has four times the
  request's room: growing inside it only touches new pages. Past it, macOS
  remaps the pages copy-on-write (`mach_vm_remap`, 2 ms for 128 MB instead of a
  10 ms copy and twice the residency); Linux and Windows copy. Freed blocks
  return their pages at once, except 16 MB of recently freed blocks kept for
  reuse. Only mimalloc's public API is used, so another mimalloc (a fork) can be
  dropped in. macOS counts remapped pages in the footprint only once they are
  written: compile with `-DTP_LARGE_NO_REMAP` (copies) to measure an upper bound.
- **Instances sized to their class.** Every instance had four inline attribute
  slots; with more attributes it moved them to a malloc'd block (plus a
  finalizer) and the inline block stayed dead. Each type's shape arena records
  the most attributes any instance has had, and new instances get exactly that
  many slots (at least four for the first eight instances, at most 32). A
  `Node` with two attributes takes 64 bytes instead of 128.
- **Small dicts.** The first index table has 8 slots (16 bytes) instead of 16
  (it holds three keys); entries keep the vector minimum of four. Dict literals
  size entries and indices once for their keys (`tinypy_dict_reserve`).
- **16-byte `py_TValue`** (was 24): an 8-byte header and an 8-byte payload.
  Lists, tuples, dict entries (56 -> 40 bytes), instance slots and frames shrink
  by a third. Inline strings now hold up to 7 bytes (`TINYPY_INLINE_STR_MAX`, was
  15); longer strings are heap objects. `vec3`/`vec3i` (12 bytes) live from
  `extra` (offset 4) to the end of the value; `vec4i` (16 bytes) is a heap
  object. `py_newtrivial` takes at most 8 bytes. The JIT addressed values through
  `sizeof`/`offsetof` except the resumed inline-call state (three words per
  object in one value slot, now `TINYJIT_INLINE_OBJECT_SLOTS`). Index scaling
  uses a shift (`emit_value_scale`); `sequence_iteration` was 2.5% slower with
  the multiply.
- **SLJIT (AArch64): multiply by an immediate** (`emit_mul_imm` in
  `lib/sljit/sljit_src/sljitNativeARM_64.c`). AArch64 has no such instruction;
  sljit loaded the constant and used MADD. Positive constants m * 2^n with
  m = 1, 2^k + 1 or 2^k - 1 now take LSL / ADD or SUB with a shifted operand
  (x * 16: `lsl #4`; x * 24, x * 40: `add` + `lsl`). Products that set flags
  (overflow checks) keep the multiply. sljit's own test suite passes, and
  9,360 constant/width/aliasing variants were checked against C.

Validation: 199 tests pass with release JIT, release without JIT and the
production build; with AddressSanitizer + UBSan (debug, JIT, system allocator;
`-fno-sanitize=function,signed-integer-overflow`, both pre-existing classes)
192 pass and the other 7 fail identically on the previous commit (native stack
exhaustion in deep recursion under ASan, a left shift of a negative value). All
40 benchmarks run under the sanitizers (`recursive` and `sum` exhaust the native
stack as before). GC tests pass with `TINYPY_GC_STRESS=256 TINYPY_GC_VERIFY=1`,
`TINYPY_GC_EVACUATE=all` and `TINYPY_GC_YOUNG_COPY=1`, except
`719_gc_young_copy.py` under stress, which fails identically before. The
conservative stack scan (`ImmixSpace__pin_words`) is excluded from ASan.
`TINYPY_EXTRA_LDFLAGS` pairs with `TINYPY_EXTRA_CFLAGS` for such builds.

### Allocator: mimalloc-pprof and the purge delay

`lib/mimalloc` is now mimalloc-pprof (a mimalloc 3 fork with Bun's
memory-returning features; profiling is compiled out unless `MI_PPROF`).
Against the previous mimalloc 3.6.1, both production builds of the same engine:
time is unchanged (40 benchmarks, 11 runs each: geometric mean 1.000; startup
2.3 vs 2.4 ms), and peak footprint is lower everywhere: 0.15 MB less at
startup, `sort` -19%, `dict_iteration` -11%, `sequence_iteration` -10%,
`dumps_loads_json` -8%, the large workloads -0.2% to -2.5% (`primes` 227.2 ->
226.8 MB, `loop_4` 103.9 -> 102.4 MB).

The bootstrap's `mi_option_set_default(mi_option_purge_delay, -1)` never took
effect: mimalloc reads its options when the process loads, before `main()`, so
the previous build purged after its default 1000 ms. The bootstrap now calls
`mi_option_set` (unless `MIMALLOC_PURGE_DELAY` is in the environment) with
100 ms. The fork's scavenger thread purges while the program is idle: a script
that freed 300k small dicts dropped from 102 MB to 14 MB within the second
(the previous mimalloc kept 89 MB until the program allocated again; a 10 s
delay keeps them for 40 s, since arenas purge after four times the delay).
No benchmark changed speed between 100 ms and 10 s.

Tests changed with the sizes they measure: `041_str.py` checks the new inline
string limit (7 bytes); `716_gc_immix.py` grows its heap with 160-byte objects
(the 48-byte `Box` no longer outgrew the heap's free blocks, also under GC
stress); `718_gc_evacuation.py` keeps one instance in eight (one in four left
most 128-byte lines live with 88-byte objects, and only blocks at least half
empty are evacuated).

## Primes: container allocation and native iteration (2026-12-14)

`benchmarks/primes.py` is unchanged, including its result assertions. On
Windows x64, MinGW release/mimalloc/JIT without LTO or PGO, 21 alternating
measured process launches after two warmups per binary give internal benchmark
medians of **552.885 -> 457.557 ms**: **17.24% less time (1.21x)**. An earlier
independent 21-run comparison gave 549.377 -> 454.262 ms. These are local
before/after measurements with the same build configuration, not comparisons
against older measurements on other machines or with PGO enabled.

- List repetition reserves its final buffer once. A one-element source uses
  a direct fill; other sources copy by doubling the initialized prefix, including
  a partial final copy. This preserves shallow references and avoids millions
  of extend calls and repeated reallocations. The sieve's initial boolean list
  takes about 35 ms instead of 100 ms. Counts stay 64-bit until bounds checks;
  nonempty repetitions exceeding vector/addressable limits raise `ValueError`
  instead of truncating the count or overflowing the allocation size.
- Empty dictionaries share an immutable index table and have no entries buffer
  until the first insertion. Empty copies use the same representation. This
  removes unused allocations from the many leaf nodes in the prime prefix tree.
  Lookups retain the normal capacity and sentinels. Clear, destruction, copying
  and empty iteration account for shared indices and a null entries buffer.
- Native `FOR_STR` handles ASCII characters directly for exact string iterators,
  including inline/heap strings and embedded NUL. It updates the byte index and
  produces an inline character without a VM call. Multibyte UTF-8 and changed
  iterator types retain the existing helper with an unchanged index.
- The call inliner recognizes a list read followed by a profiled boolean `not`.
  It guards the item type and reads the boolean directly instead of copying a
  boxed value and dispatching truthiness. Guard failure preserves ordinary
  truth methods and exceptions, including resumption after prior loop writes.
  Eleven alternating measurements isolated a sieve-loop improvement from
  206.18 to 199.23 ms with this specialization.

All **181 Python tests** pass with release JIT, release without JIT and debug
JIT; all **40 benchmarks** and the MIR/frontend tests pass. The three new
regression tests cover allocation/reference semantics, string iteration and
boolean-item guards, and pass with GC stress, verification and evacuation
forced. The changed C sources cross-compile for Linux ARM64 and macOS ARM64;
runtime validation was on Windows. Eleven-run controls found no material
regressions in dict_0, dict_1, inline_builtins, loop_4, sequence_iteration or
descriptors. A small simple process-time increase did not reproduce with its
work timed internally (31 alternating runs: 8.037 -> 7.909 ms).

Local evidence: `tmp/perf/primes-results.json`, `primes-simple-control.json`,
`primes-bool-trace.txt`, `primes-mir-tests.txt`, and the saved before/after
binaries and temporary phase-instrumented copies under `tmp/perf`.

## General descriptors and native forwarding accessors (2026-12-14)

Attribute lookup/store now supports user-defined `__get__` and `__set__`, along
with `__delete__`. Special methods are resolved on the descriptor's type and
inherited bases, not its instance dictionary. A getter with a setter/deleter
takes priority over instance storage; getter-only descriptors can be shadowed.
A setter-only descriptor does not intercept reads. Class reads pass `None` and
the accessed class; inherited instance and `super()` reads pass the actual
receiver type. Descriptor results used as methods are called without an extra
receiver. Getter `AttributeError` can reach the receiver's `__getattr__`.
See the [Python descriptor protocol](https://docs.python.org/3/howto/descriptor.html#descriptor-protocol).

Descriptor slots (including absent slots) have a small per-type cache. Attribute
ICs additionally cache the class attribute and resolved getter/setter pointers,
guarded by `VM::type_version`. Changing the owner class, descriptor class or a
descriptor base invalidates them. Ordinary shape ICs retain their fast paths;
the inliner and escape analysis now reject all data descriptors when proving
that a field is plain instance storage.

Compiled callers run general descriptors through these guarded ICs and resume
native code after the call. Simple Python forwarding getters/setters can instead
be emitted as direct shape-slot reads/writes. The recognized getter bodies are
`return obj._field`, optionally preceded by `if obj is None: return self`; the
setter is `obj._field = value`. This optimization currently requires three
required positional arguments. Other signatures/bodies retain ordinary calls.
Guards cover type/version, layout, missing fields, non-data shadowing, tracing,
watchdogs, GC safepoints and recursion/stack limits. Stores retain the GC write
barrier. Every guard precedes the effect, so fallback never repeats a setter.

Windows x64 MinGW release/mimalloc, without LTO/PGO: 31 alternating measured
runs after two warmup runs of `benchmarks/descriptors.py` (500,000 write/read
pairs, time measured inside the benchmark):

| Implementation | Median |
| --- | ---: |
| New descriptor ICs, before native forwarding specialization | 28.788 ms |
| Native forwarding specialization | 2.444 ms |
| JIT disabled | 28.826 ms |

The specialization is about 11.8x faster on this microbenchmark; this is not a
comparison against the old interpreter, which did not implement descriptors.
Existing benchmarks were left unchanged. Paired checks of simple, loop_4,
inline_builtins, vec, function_0, inline_expressions and sequence_iteration found
no material regression. A 31-run recheck measured plain attribute pairs at
1.877 -> 1.838 ms, properties at 29.526 -> 29.838 ms, inline_builtins process
time at 18.996 -> 18.920 ms, and inline_expressions at 9.214 -> 9.148 ms. Small
differences of this size should not be advertised as improvements.

Validation: 178 Python tests passed in release/JIT, release/no-JIT and debug/JIT;
40 benchmarks and the RegVM-to-MIR tests passed. The two descriptor test files
also pass CPython (TinyPy-specific profiling/GC checks are conditional). Tests
cover inherited slots, precedence, callable results, class/super access,
exceptions, descriptor-method binding, GC, warm-cache mutations, native field
invalidation, virtualization and tracing. After the final public-API receiver
alias fix, the descriptor, shape, IC and tracing tests were rerun in all three
builds. Raw measurements are in `tmp/perf/descriptors-accessors-final.json`,
`descriptors-final-times.json` and `descriptors-recheck-times.json`.

## Value-based match/case (2026-12-14)

TinyPy's existing `match subject: case expression:` syntax compares the subject
with each case value in order. The subject is evaluated once, the first match
runs, and `case _:` is an optional final fallback. Case expressions are ordinary
expressions, including names and containers; they do not bind capture variables
or perform structural pattern matching.

The register VM now invokes `__eq__` and truth-tests its result instead of using
`py_equal`, whose identity shortcut could incorrectly match an object against
itself without calling its equality method. Exceptions from equality or truth
conversion propagate normally. `tests/153_match_case.py` covers builtin values,
evaluation order, custom/reflected equality, identical non-reflexive objects,
truth conversion, and exceptions, including repeated calls after warmup.

## Integer division and loop inlining follow-up (2026-12-14)

Four reported regressions were checked against fixed copies of optimized
executables. An initial copy caught a concurrent PGO training build; its
instrumented measurements (`four-initial.json`) are excluded. The subsequent
baseline (`four-baseline.json`) showed a small simple slowdown against the
earlier executable, but did not reproduce the other three reported regressions.
No benchmark source or assertion was changed.

The x86-64 region and inline emitters now use unsigned 32-bit division when
both integer operands fit in uint32. Negative/large operands retain signed
64-bit division and Python floor correction; zero and INT64_MIN retain the
existing exits. Results are extended in a register before a full-width store,
including when the destination is a stack temporary. For suitable positive
constant divisors, a bounded uint32 numerator can instead use a 32x32-to-64
reciprocal multiplication. The compile-time rounding-error check admits only
exact multipliers; other constants retain the existing signed-magic path.
Both changes are restricted to x86-64.

The inliner now recognizes a profile truncated by compilation inside a loop's
first activation. Previously, profiling stopped after 10 backedges, but the
long-loop heuristic required 64 observations without an exit. As a result,
long list/tuple loops were expanded into stack temporaries despite having a
better compiled callee with registers allocated across the loop. Short loops
with observed exits retain the existing decision. In sequence_iteration,
`total` and `total_tuple` now use their compiled callees. Memo result insertion
also counts new keys in the insertion probe, removing a duplicate lookup.

Windows x64 release/mimalloc/JIT/full-LTO/PGO, process wall time measured with
`hyperfine --warmup 2 --runs 31 --shell none`:

| Benchmark | Before (mean +/- stddev) | After |
| --- | ---: | ---: |
| simple | 20.03 +/- 0.62 ms | 15.12 +/- 1.57 ms |
| sequence_iteration | 16.30 +/- 1.39 ms | 13.23 +/- 0.44 ms |
| primes | 598.03 +/- 13.53 ms | 569.42 +/- 12.10 ms |
| recursive | 7.03 +/- 0.27 ms | 7.14 +/- 0.30 ms |

Only the simple and sequence_iteration gains were consistent across measurement
methods (about 23-25% and 19%). Do not claim a stable primes or recursive speedup:
a follow-up with 21 alternating process launches gave primes medians of
576.44 -> 583.35 ms (sample standard deviations 22.48/27.34 ms), and recursive
7.56 -> 7.86 ms (0.62/0.58 ms). The latter's timed recursion itself changed only
from 0.422 to 0.416 ms; startup dominates its process time. Temporary per-phase
instrumentation of primes found calculation 318.0 -> 312.0 ms and trie building
179.6 -> 173.6 ms, but this did not establish a repeatable total-time gain.

All 39 benchmarks pass in a five-run alternating comparison. A possible loop_2
slowdown in that short run did not reproduce over 21 repeats (11.85 -> 11.62 ms).
All 175 Python tests pass in release/debug and the final LTO+PGO build, as do the
debug MIR/frontend tests. The new integer division test compares hot variable
and constant paths against the independent C int-divmod implementation, including
width boundaries, negative values, zero, float fallback and stack temporaries.
It also passes with JIT disabled and CPython. The native emitter cross-compiles
for Linux ARM64. PGO used the normal 215 scripts and recorded 109 profiles.

Evidence under `tmp/perf`: `four-final-*-hyperfine.json`, `four-final-all.json`,
`four-final-controls.json`, `four-primes-phase-comparison.json`,
`four-validation.json`, `four-pgo-validation.json`, `four-mir.txt`,
`four-sequence-final-trace.txt` and `four-arm64-build.txt`. The measured binaries
are `four-before-pgo.exe` and `four-final-pgo.exe`; the final executable is also
at `build-mimalloc-jit/release-mingw-x64-fulllto-pgo/bin/tinypy.exe`.

## Dictionary mutation, bulk realloc and platform compilation (2026-12-13)

`dict_1.py` now uses guarded primitive set/delete calls from the JIT. Failed
probes have no effects: mixed/user-key comparisons, missing deletions and
patched methods use ordinary dispatch. The shared dictionary implementation
reuses the index buffer during same-capacity compaction, compares load limits
with integer arithmetic, and clears trailing tombstones when deleting the end
of a probe cluster. This leaves an emptied index table clean without scanning
its full capacity, while preserving insertion order and GC write barriers.

`loop_4.py` spends most of its time building the 2M-entry dictionary; iteration
takes about 7 ms. The previous PGO build averaged 136.3 ms in an initial 15-run
measurement, versus roughly 110 ms without LTO/PGO. The emitted JIT code and
compilation counts were identical. Disassembly showed the actual difference:
GCC inlined `mi_realloc` into `c11_vector__reserve`, then used the interpreter's
`-mstringop-strategy=unrolled_loop` for multi-megabyte copies. The reserve
function had 260 assembly lines, including a scalar 32-byte copy loop.

`build/mimalloc_realloc.c` provides a noinline allocator boundary, compiled as
part of the mimalloc target without the interpreter's string-operation flags.
The bootstrap installs it as the realloc callback. In the final PGO binary,
vector reserve has 51 assembly lines and the allocator boundary calls `memcpy`;
small TValue copies in the interpreter keep their existing tuning. Container
growth factors and memory-reservation policy have not changed.

Final Windows x64 release/mimalloc/JIT/full-LTO/PGO process-wall measurements
with `hyperfine --warmup 2 --runs 21 --shell none`:

| Benchmark | Before | After |
| --- | ---: | ---: |
| loop_4 | 142.4 +/- 11.2 ms | 107.8 +/- 8.5 ms |
| dict_1 | 149.0 +/- 4.5 ms | 122.7 +/- 3.1 ms |
| inline_builtins (control) | 19.2 +/- 0.5 ms | 18.9 +/- 0.4 ms |

An alternating five-run comparison of all 39 benchmarks reports medians of
136.094 -> 104.139 ms for loop_4 and 148.736 -> 125.434 ms for dict_1. Seven
controls with noisy initial results were repeated over 31 alternating runs;
their remaining median slowdowns were at most 3%. No benchmark was modified.
PGO used the normal 214-script training set and recorded 109 profiles.

The `immix.c` compilation fix defines Linux/Darwin feature-test macros before
all headers, accepts MAP_ANON where necessary, and enables mmap/madvise paths
only when their constants are available. It removes the incorrect aliases
between MADV_* and POSIX_MADV_*: the latter do not establish that madvise is
declared or provide the same discard contract. Windows retains VirtualAlloc
and VirtualFree. Without an available discard operation, free blocks remain
committed and reusable instead of pretending that the OS discarded them.

Validation: 174 Python tests pass in release, debug and final LTO+PGO builds;
all 39 benchmarks and the debug MIR/frontend tests pass. The new dict mutation
test also passes without JIT, under CPython, and in debug with GC verification,
young copying and allocation stress enabled. `immix.c` cross-compiles with Zig
in strict C11 mode for Linux x64 (glibc), Windows x64, macOS x64 and macOS ARM64;
Unix targets also use `_POSIX_C_SOURCE=200809L` and reject implicit declarations.
The previous source fails that Linux check on the undeclared madvise call.
Runtime tests were executed on Windows, not on Linux/macOS.

Evidence under `tmp/perf`: `loop4-final-hyperfine.json`,
`dict1-final-hyperfine.json`, `loop4-inline-builtins-control.json`,
`dict-loop-final-all.json`, `dict-loop-controls.json`,
`dict-loop-validation.json`, `dict-loop-pgo-validation.json`,
`dict-loop-mir.txt`, `loop4-{before-pgo,final}.asm`, `immix-*.o` and
`immix-before-linux.txt`. The final executable remains
`build-mimalloc-jit/release-mingw-x64-fulllto-pgo/bin/tinypy.exe`.

## inline_builtins runtime optimization (2026-12-13)

The follow-up recovers the historical 19.7 ms process-wall target without
changing the benchmark, its reference calculation, assertions or timing scope.
With `hyperfine --warmup 2 --runs 31 --shell none` on this Windows x64 machine:

| Release/mimalloc/JIT/full-LTO/PGO executable | Mean wall time |
| --- | ---: |
| Original executable, before the build correction below | 44.5 +/- 2.0 ms |
| Corrected GCC codegen, before runtime changes | 31.1 +/- 1.9 ms |
| Runtime changes, freshly trained PGO | 19.0 +/- 0.7 ms |

A separate 31-run hyperfine measurement of the final executable averaged
19.4 +/- 0.8 ms. The alternating Python subprocess runner reports medians of
31.907 -> 20.275 ms; its process launch/capture overhead differs from hyperfine.
All these measurements include `reference()` and startup, not just the printed
`Time =` for `run()`.

Three general changes remove overhead in ordinary builtin/function calls:

- `VM__vectorcall` shares the builtin's exact homogeneous two-number min/max
  comparison, avoiding the varargs tuple and default-argument binder. Other
  signatures and types retain normal dispatch.
- The native emitter specializes profiled numeric `min`, `max` and `abs` calls.
  It guards the live callable, argument types and call shape, tracing, GC and
  stack limits; `abs` also guards the numeric method version. Mixed or user
  types and integer abs overflow fall back before overwriting arguments. Ties,
  unordered NaNs and signed zeros retain the builtin's behavior.
- Successful native calls now warm an unquickened CALL inline cache. Previously
  an early inner-loop compilation could bypass interpreter cache filling forever,
  so later caller compilations could not inline an already-native callee. The
  benchmark's `sum(items)` now inlines through the existing guarded inliner.

Validation: 173 Python tests pass in release, debug and final LTO+PGO builds;
all 39 benchmarks pass; the standalone debug MIR/frontend tests pass. The new
`tests/jit/numeric_builtin_calls.py` also passes with JIT disabled and CPython,
covering numeric edge cases, callable replacement, custom comparisons, keyword
binding, patched numeric methods and cold native call sites. PGO uses the
normal repository-wide training set, not a benchmark-specific profile.

A five-run alternating comparison covers all 39 benchmarks. Six controls were
then measured over 31 alternating runs: five stayed within 3% of the previous
build (mostly below 1%); `dict_1` was 2.2% slower by median, 145.365 -> 148.562 ms.
This small difference remains in the final build and is not included in the
inline_builtins speedup claim.

The final executable is
`build-mimalloc-jit/release-mingw-x64-fulllto-pgo/bin/tinypy.exe`.
Rebuild with
`bun run build/tinypy.build.ts --release --lto full --pgo-train --compiler mingw --jit on --allocator mimalloc`.
Raw evidence is under `tmp/perf`: `builtins-opt-final-comparison-hyperfine.json`,
`builtins-opt-final3-hyperfine.json`, `builtins-opt-final3.json`,
`builtins-opt-final3-all.json`, `builtins-opt-final3-validation.json`,
`builtins-opt-final3-controls.json`,
`builtins-opt-tests3.txt`, `builtins-opt-mir-test.txt` and `builtins-opt-trace3.txt`.

## inline_builtins build investigation (2026-12-13)

The reported 44 ms was reproduced with the existing release/mimalloc/JIT/full-LTO/PGO
executable. `inline_builtins.py` has two different timing scopes: process wall time
includes `reference(200000, 8)`, while its printed `Time =` measures only `run()`.
The latter still takes about 5-6 ms. Most of the extra time was in `reference()`,
whose builtin calls use the VM helpers, rather than the inlined Buffer methods.

The PGO executable's compile database lacked `-mstringop-strategy=unrolled_loop`.
`tinypy.build.ts` enabled that option only when the literal command line contained
`--compiler mingw` or `--compiler gcc`. Omitting the option, or passing
`--compiler auto`, silently lost it even when discovery selected the same GCC.
The build now uses `detectToolchain` with the parsed compiler and toolchain
directory, and applies the option only to a resolved x86/x64 GCC interpreter
library. Help, doctor and clean retain their inspection behavior.

Disassembly of `VM__vectorcall` showed 13 `rep movs`/`rep stos` sites in the old
PGO executable and none in the rebuilt one. The existing profile data was reused
for this rebuild; no JIT/runtime or benchmark code was changed. Automatic,
`--compiler=auto`, `--compiler mingw`, and `--compiler gcc` with an explicit
toolchain directory now reuse the same configured GCC objects.

21 serial alternating process-wall measurements on this Windows x64 machine:

| Build | inline_builtins |
| --- | ---: |
| Existing current LTO+PGO binary, missing the option | 44.086 ms |
| Current LTO+PGO rebuilt with the option | 30.898 ms |
| Historical `e60f6d2` (December 6), rebuilt with LTO+PGO and the option | 34.816 ms |

The historical build was trained using its own 187-script training set and
recorded 101 profile files (one training script exited nonzero). Separate
non-PGO builds also did not reproduce the README's 19.7 ms: 36.565 ms at
`e60f6d2`, 37.015 ms at `5137695`, and 33.723 ms at current HEAD, in an earlier
11-run alternating comparison. These results identify a build-configuration
penalty, but do not establish the conditions behind the original 19.7 ms value
or a source commit responsible for that full difference.

Validation: all 172 Python tests and all 39 benchmarks pass with the corrected
LTO+PGO executable. The broad builder suite also ran, but is not fully green on
this machine: it contains a POSIX-path expectation, requires unavailable Clang
toolchains, and its real Zig test hits a cache permission error. GCC build/PGO
integration checks passed. Those unrelated builder tests were left unchanged.

Evidence: `tmp/perf/builtins-final.json` (raw wall/workload samples and executable
hashes), `builtins-history.json`, `builtins-pgo-tests.json`,
`builtins-benchmark-smoke.json`, `builtins-vectorcall-{before,after}.asm`, and
`builtins-builder-tests.txt`, all under `tmp/perf`. Use
`tools/benchmark_compare.py --timing wall` to reproduce the reported timing scope.

## Frontend temporary memory

Source compilation and register-bytecode lowering each own a separate temporary
arena. Tokens, decoded literals, parser expressions and temporary containers
live in the source arena; analysis, patches and optimizer scratch live in the
register arena. Code objects, register code, constants, source data and errors
remain separately owned. Each stage destroys its arena on success or error;
destruction is one call but frees each allocated block, not one CPU instruction.
Blocks and old container buffers remain allocated until that stage finishes, so
peak temporary memory can increase on large inputs.

On Windows, an alternating 11-run median against the immediately preceding
release build (mimalloc, JIT off) compiling 4,000 copies of a 250-statement
function measured 340.7 -> 351.6 ms for `compile()` and 424.5 -> 427.1 ms
including execution and register lowering. This synthetic workload did not
show a compilation speedup.

## JIT temporary memory

Each native compilation owns a scratch arena that is destroyed on every return.
It holds site classifications, island descriptors and loop targets, emitter
tables and jump lists, scalar-analysis state, and SLJIT's compiler buffers in
the TypeScript build. Escape-analysis scratch has its own arena, with a
reusable per-candidate arena; its results retain independent ownership. The
standalone register-bytecode and stack-bytecode MIR frontends also release their
scratch after lowering; the MIR they return remains independently owned.
Native MIR regions and LIR islands own separate arenas;
lowering and parallel copies reuse shorter-lived scratch blocks. Register
allocation uses per-round arenas for liveness, interference and coloring and
shorter-lived arenas for spill rewriting. Native allocation results use their
LIR arena; the public MIR/LIR and allocation-result APIs still default to
heap-backed vectors with independent ownership. Compiled-code metadata and SLJIT executable memory retain their
independent lifetimes and allocators. Arena destruction frees each block, and
retaining scratch allocations until their owner ends can increase peak memory.

On Windows, seven alternating release/mimalloc runs against the build immediately
before the JIT arena changes gave the following median JIT compilation times
(milliseconds); whole-process times include startup and execution:

| Benchmark | JIT before | JIT arena | Total before | Total arena |
| --- | ---: | ---: | ---: | ---: |
| inline_builtins | 1.254 | 1.178 | 37.592 | 37.290 |
| numeric_redundancy | 0.225 | 0.225 | 15.107 | 15.185 |
| nested_loops | 0.435 | 0.420 | 15.122 | 14.525 |
| inline_branches | 0.317 | 0.299 | 18.376 | 18.356 |
| loop_4 | 0.250 | 0.237 | 118.732 | 119.061 |

These short timings are noisy and do not establish a general speedup.

An additional eleven alternating runs compared the later MIR/LIR/regalloc
arena work with the earlier JIT arena stage, on the same release configuration:

| Benchmark | JIT before | JIT after | Total before | Total after |
| --- | ---: | ---: | ---: | ---: |
| inline_builtins | 1.115 | 1.085 | 36.823 | 36.750 |
| numeric_redundancy | 0.221 | 0.236 | 15.142 | 15.697 |
| nested_loops | 0.430 | 0.401 | 14.434 | 14.368 |
| inline_branches | 0.301 | 0.297 | 17.686 | 17.880 |
| loop_4 | 0.239 | 0.245 | 118.308 | 119.354 |

These are medians in milliseconds and are also too short to establish a
general improvement.

After adding escape-analysis scratch, another eleven alternating runs against
the same earlier JIT arena stage measured median JIT compilation times of
1.231 -> 1.146 ms (`inline_builtins`), 0.231 -> 0.246 ms
(`numeric_redundancy`), 0.429 -> 0.415 ms (`nested_loops`),
0.304 -> 0.303 ms (`inline_branches`), and 0.256 -> 0.261 ms (`loop_4`).
The mixed results remain too noisy to establish a general speedup.

## Current state: native baseline JIT (`src/jit/native.c`)

This is the JIT that actually runs today. Build it with `--jit on`:

```powershell
bun run build/tinypy.build.ts --release --compiler mingw --allocator mimalloc --jit on
```

Numeric pipeline: `RegVM register bytecode -> MIR islands/regions -> LIR -> graph coloring -> SLJIT`.
Other native instructions can bypass MIR and be emitted directly to SLJIT.
Profiled integer `~`, integer/float `not`, and canonical integer/float unary
negation can join numeric islands as well as regions. Profiled `is` and
`is not` on pairs of exact integers or floats also use MIR, preserving
TinyPy's value-identity semantics. Guards resume the
interpreter for other types, integer negation overflow, or changed `__neg__`
methods; unprofiled and insufficiently monomorphic sites retain their existing
direct path.
Tests: `tests/jit/opcode_extensions.py` and `tests/jit/numeric_negation.py`.

Selected global/nonlocal loads, global stores, attribute and subscript access,
method lookup, calls, list appends and dictionary insertions pass through MIR
as effect barriers, including standalone sites and holes in numeric regions.
They flush deferred writes and reuse the existing native fast and slow paths.
Eligible global-update loads, including closure-free nonlocal loads, and their
following profiled integer arithmetic also share a MIR island; emission uses the
fused namespace-update fast path and its ordinary fallback. Sites involving
virtual objects or materialization retain their previous direct path. Simple,
unbound, straight-line integer
callee bodies with monomorphic profiles can instead be inlined into the
caller's MIR; guards restart the original call when assumptions fail.
Other callees, including bound methods, floats, branches, loops and bodies
with effects, retain the previous direct SLJIT inliner or call fallback.
Tests: `tests/jit/deferred_writes.py` and `tests/jit/comprehension_native.py`.

The MIR optimizer runs the default pipeline for at most two rounds, stopping
earlier if unchanged. It uses constant folding, integer identities and mask-range
reasoning, local and dominance-based scalar value numbering, conditional
constant propagation through phis, conservative loop-invariant code motion,
local redundant type-guard elimination, branch folding, CFG cleanup and DCE.
Conditional propagation tracks executable edges and a constant/unknown/
overdefined lattice through phis and integer/boolean operations. It uses
bounded iteration rather than a sparse worklist; unsupported operations remain
overdefined. Loop motion is restricted to total
integer/boolean operations with operands available at a unique preheader;
checked arithmetic, calls and memory reads are not moved. Guard elimination
requires dominance and checks all paths, including backedges, for writes, calls
and other barriers. The range pass
currently reasons about nonnegative constant bit masks, and the strength
reductions cover integer `* 0`, `& 0` and `% 1`.

CFG-aware passes consider independently entered side blocks as roots. Dead
blocks retain stable IDs as unreachable self-loops, and are kept when removing
them would invalidate resume states or loop metadata. Graph-based passes are
bounded to 256 blocks, conditional propagation to 2048 values and 128
iterations, and loop motion to 2048 instructions; larger regions retain the
existing optimizer. Tests: `tests/reg_frontend_test.c` and
`tests/jit/numeric_optimizations.py`.

The active JIT runs the shared default pass table directly instead of
allocating and filling a pass vector for each island. The customizable
optimizer API still uses the same table, and both paths retain the same
round limit and verification. Expensive trace-only counts are computed only
when JIT tracing is enabled.

With JIT statistics enabled, 51 alternating release comparisons against the
build immediately before this change gave median total compilation times of
1.264 -> 1.246 ms for `inline_builtins`, 0.231 -> 0.230 ms for
`numeric_redundancy`, and 0.247 -> 0.240 ms for `loop_4`. A previous 25-run
sample showed a 5.1% increase for `inline_builtins`, so these small
differences are sensitive to noise. The 25-run sample found median process
times within 1.8% for six workloads and identical JIT counters; this does not
establish a throughput improvement. With statistics disabled, a separate
25-run comparison found median changes from -0.3% to -1.7% in four workloads;
these small differences are also within the range of measurement noise.

Alternating A/B runs against the same release build before these passes found
no clear throughput improvement across `numeric_redundancy`, `nested_loops`,
`float_branches`, `float_arithmetic` and `inline_builtins`. A second run of
the first two and `inline_builtins` (31 repetitions) put the median change
within 0.7%, after an earlier 11-run sample showed a 5.5% slowdown for
`nested_loops`. With JIT statistics enabled (seven runs), median total
compilation was 0.194 -> 0.213 ms for `numeric_redundancy` and
1.152 -> 1.263 ms for the ten `inline_builtins` requests; median MIR optimizer
time was 0.012 -> 0.039 ms and 0.082 -> 0.210 ms respectively. These
measurements include machine noise and do not establish the benefit for
workloads that exercise the new transformations more often.

After reducing the default limit from four rounds to two and adding the unary
MIR paths, 21 alternating release runs measured median total compilation times
of 0.209 -> 0.211 ms (`numeric_redundancy`), 0.410 -> 0.414 ms
(`nested_loops`) and 1.326 -> 1.276 ms (`inline_builtins`). Median MIR
optimization times were 0.038 -> 0.036, 0.065 -> 0.065 and 0.212 -> 0.208 ms
respectively. This compares the combined changes and does not establish a
general compilation-time improvement.

After adding the identity, effect and limited inlining paths, and before the
final region-boundary bookkeeping fix, another 21-run alternating comparison
against the same earlier four-round build measured
median total compilation of 0.216 -> 0.222 ms (`numeric_redundancy`),
0.424 -> 0.436 ms (`nested_loops`), 1.313 -> 1.268 ms (`inline_builtins`),
and 0.174 -> 0.243 ms (`loop_4`). These compare all intervening changes,
not the effect paths in isolation, and include measurement noise.

The optional scalar-recursion entry (`src/jit/scalar.c`) performs forward type
dataflow on acyclic bytecode paths and emits direct native self calls with
unboxed integer locals. It accepts up to 8 integer arguments, 64 registers and
512 instructions. It checks the live global binding and excludes closures,
tracing and watchdog execution. Unsupported paths, overflow or exhausted
recursion/value-stack budgets fail without Python effects and restart through
the ordinary entry. Native recursion is additionally capped at 128 activations;
8 consecutive speculative failures disable that entry. It performs the original
recursive computation, with no memoization. `TINYPY_JIT_STATS=1` includes
`scalar_returns` to confirm that this entry actually ran.

- **When**: a function is compiled after `TINYPY_JIT_FUNCTION_THRESHOLD` calls or when one of its loops takes
  `TINYPY_JIT_LOOP_THRESHOLD` backedges (`regprofile.h`, both 10). Native entry happens at PC 0 or at a loop header.
- **State**: native code works in place on the frame's RegVM registers (`py_TValue*` in `S0`). Numeric islands
  and regions defer register writes while nothing can observe them; every guard carries a resume state whose
  out-of-line stub performs the pending writes, so a guard failure still resumes the interpreter at the failing
  bytecode with a precise state. Regions may call non-allocating native leaf helpers; pending writes are
  materialized before helpers that can run Python or the GC, so those calls never observe a half-updated frame.
- **Native opcodes**: int `+ - *` (overflow deopts), `// %` (Python floor semantics; zero divisor and
  `INT64_MIN` operands deopt), `& | ^ << >>` (shift counts outside `[0, 63]` deopt), all int comparisons
  and fused compare-branches, int/bool truthiness branches, `for ... in range(...)` (iterates the
  `RangeIterator` in place), constants, moves, `CHECK_BOUND`, returns and `not` on int/bool.
- **Sequence iteration**: exact list/tuple iterators advance directly in native code. Lists reload their
  backing buffer and length on every step, preserving mutations and reallocations in the loop body.
  Other iterator types use the shared helper; loop polling remains active.
- **Dictionary iteration**: exact dict iterators advance keys and values directly in native code;
  fused `for key, value in d.items()` avoids pair-tuple allocation. Modified dictionaries and
  unsupported iterator states fall back to the existing helper. Test: `tests/jit/dict_items_unpack.py`.
- **Floating point**: profiled exact int/float pairs compile `+ - * /` and comparisons to F64 LIR,
  with integer conversion, FPR graph coloring and spill loads/stores. `//` and `%` use the existing
  exact float-divmod helpers from LIR regions; guards preserve generic operators and result types,
  including method changes. Zero divisors resume at the original instruction. Comparisons use
  explicit ordered/unordered conditions, including fused branches, to preserve NaN semantics.
  Integer-only comparisons retain their full 64-bit precision. No floating-point reassociation or
  algebraic identities are applied. Test: `tests/jit/float_divmod.py`.
- **Numeric negation**: `NEG` emits integer subtraction from zero and SLJIT F64 sign negation
  directly, with both exact-type paths available at the same site. Canonical `__neg__` methods
  and the VM type version guard these paths. Other types, modified methods and `INT64_MIN`
  use the original RegVM helper; signed zero, NaNs, exceptions and aliased destinations are preserved.
- **List accesses**: `LOAD_SUBSCR` / `STORE_SUBSCR` use exact-list and integer
  guards, negative-index normalization and bounds checks. Canonical builtin
  methods and `type_version` are checked; custom methods, slices and errors go
  through the shared RegVM helper and continue in native code. Swapping list
  items no longer materializes scalar-replaced tuples on each store.
- **Tuple and dictionary reads**: exact-tuple integer indexing is native, including negative indices
  and bounds guards. Exact-dict reads and membership tests use a non-allocating C probe for integer
  and string keys, guarded by the canonical builtin method and type version. Mixed or custom key
  comparisons, missing subscriptions, modified methods and other container types take the generic path.
- **Escaping constructors**: the existing field-only `__init__` analysis also
  builds a plan for real allocations. Both stack and register call paths can
  allocate the object and populate its final shape directly. Guards cover the
  class, type version, `__new__`, `__init__`, properties, attribute hooks, arity,
  tracing/watchdog and recursion/stack limits. Other constructors use the
  ordinary call protocol. The object remains a real, independent GC allocation.
- **Native calls**: `CALL` stays in native code. It calls the RegVM's own implementation (`reg_jit_call`, found
  through `RegVM__jit_step_fn()`), which runs the callee - natively if it is compiled - and returns; native
  code then continues with the next bytecode. Compiled simple Python callees use
  a shorter bridge with a C-owned Python frame, preserving GC roots, inspection,
  recursion checks and precise interpreter resumption. An exception raised by the callee leaves through a per-PC error
  exit (`REG_JIT_EXIT_ERROR`) and unwinds exactly like the interpreter's `REG_FAIL`, with the same traceback.
  After a helper call the per-entry state the callee may have changed (inline cache array, `type_version`) is
  refreshed.
- **Call inlining**: simple positional calls, bound methods included, inline callees of up to 128
  bytecodes: int and float arithmetic and comparisons, forward branches (including `and`/`or`),
  one level of `while`/`for` loops (over `range`, lists and tuples), `not`, `is`, negation, instance
  field reads and writes, exact-list reads and writes (constant indices from the end included),
  module globals, `len`/`abs`/`min`/`max`/`range`, and nested calls to methods and module
  functions. Writes inside loops are performed immediately; a failed check after them rebuilds the
  callee frame and resumes it in the interpreter. See "Optimization rounds 7, 8 and 9" below. Exact
  declaration, arity, tracing/watchdog, GC safepoint and recursion/value-stack guards retain the
  ordinary call path when required. Inlined declarations remain alive for the lifetime of the
  compiled caller.
- **Shared inline caches**: `LOAD_GLOBAL`, `LOAD_NONLOCAL` (closure-free functions), `LOAD_ATTR` (shape slot),
  `STORE_ATTR` (shape slot / transition) and `LOAD_METHOD` (bound method; shaped objects at the shape verified
  not to shadow it) have a native fast path that reads the RegVM's own `RegInlineCache` for the site. A failed
  guard does not leave native code: it takes the site's slow path, a helper call into the interpreter's
  implementation, which may refill the cache for the next execution. Sites without a cache at compile time
  get a reserved cache index before compilation, so their native path becomes
  usable as soon as the helper fills the cache, without recompilation.
- **Escape analysis + scalar replacement** (`src/jit/escape.c`, `include/tinypy/jit/escape.h`): a
  `BUILD_TUPLE`, `BUILD_LIST` or class instantiation whose object never escapes is not allocated at all.
  Instantiations qualify through the `CONSTRUCT` call IC when `__new__` is `object.__new__` and `__init__`
  only stores its arguments or scalar constants into fields of self. A forward may-alias dataflow over the
  whole CFG (union at merges, restarted at the allocation) finds the registers that may name the object at
  each PC; every read of one must be an accepted use - `UNPACK_SEQUENCE`, `LOAD_SUBSCR` with a constant
  index, constant-index `STORE_SUBSCR` on lists, `len(x)` (per the site's call IC),
  `LOAD_ATTR` / `STORE_ATTR` of a field, or `MOVE` - anything else is an escape.
  Calls, returns, global/container stores and other supported escapes now materialize just the
  affected objects before the escaping instruction. Other paths may keep their objects virtual;
  candidates with no allocation-eliding path remain real. Unsupported escapes still reject a
  candidate. Uses may sit after branches, and up to 4 allocations may reach the same use.
  At run time each virtual object has an alias mask (one bit per register that may name it): the allocation
  sets it to the result register, `MOVE` copies the bit, other writes clear it - only where the dataflow
  says the bit may be set. Slots (tuple items, object fields) live in a per-activation save area registered as
  GC roots (`VM::jit_roots`); uses read or write them. A use whose register bit is clear runs the instruction
  on the real object through the interpreter's helper, without leaving native code. A side exit, or a frame
  introspection (`locals()`, one-argument `eval`/`exec`, via `RegJit__force_frame`), materializes each object
  into exactly the registers whose bits are set (objects by writing their fields in `__init__`'s store order,
  never by re-running it), so aliases that die on only some paths stay exact. Objects revalidate the class
  state when `type_version` moves; a `len` that is no longer the builtin materializes and calls it.
  Sequence indexing, stores and length additionally guard the canonical methods and type version.
  `MOVE t <- p` feeding a use through a dead temporary is fused (no alias bookkeeping).
  `tests/jit/escape_semantics.py` and `tests/jit/escape_paths.py` cover deopts mid-lifetime, introspection,
  identity, field writes then materialization, class changes, `len` shadowing, path-dependent aliases,
  loop-carried values, GC of slots held only by the save area and genuine escapes.
  `tests/jit/escape_partial.py` covers selective materialization, writes to virtual lists, nested
  aliases, cycles, joins with real objects and sequence-method replacement.
- **Side exits**: unsupported opcodes return to the interpreter at that PC. Supported generic arithmetic,
  container operations and remaining iterator types use RegVM helpers while staying in native code. After a side exit the
  interpreter executes the instruction and re-enters native code at the next hot loop header. Entries that return 32
  times in a row without completing a backedge, a helper call or a return are disabled for that PC.
- **Polling**: native loops return to the interpreter every 4096 backedges (`TINYJIT_LOOP_FUEL`).
- **Call fast path in the RegVM**: a `PY_SIMPLE` call cache hit pushes the callee frame and, when the callee is
  compiled, enters its native code directly (`reg_enter_native`), falling back to the interpreter at the
  resume PC (`reg_run(rc, start_pc)`) only if native code returns early. The interpreter and every helper
  share one implementation per opcode family (`reg_exec_*`, always inlined into the dispatch loop).
- **Code lifetime**: `RegCode::jit_code` points at the installed native code (O(1) lookup).
  `RegJit__release_code()` drops it before a `FuncDecl` dies, so native code of discarded functions (e.g. from
  `exec()`) is freed. Code that is still executing further up the C stack (`TinyJitCode::active`) is never
  recompiled away or evicted.
- **Shared profiling**: the RegVM collects per-op feedback only while a function is still cold (it stops once
  the function is compiled). The JIT uses it to select integer/F64 islands or generic helpers; caches that
  mostly miss use helpers instead of compiling guards that always fail. Entries the JIT gives up on are
  reported back (`RegJitExit::disable`) and the interpreter stops trying them.

## Dict iteration in regions, step 5b (2026-12-12)

`FOR_DICT` and fused `FOR_DICT_UNPACK` can now head native loop regions for
keys, values and `for key, value in d.items()`. The loop must execute no Python
and have no holes; other cases retain the baseline iterator/helper path.

- **Iterator state.** `RANGE_ITER_DICT` / `RANGE_ITER_ITEMS` reuse the three
  pseudo-registers for the current entry pointer, key/value offset and end
  pointer. This follows the actual `DictIterator` layout, which stores pointers
  rather than indices. Only the current pointer is written back.
- **Entry guards.** `RANGE_LOAD` checks the exact iterator type, slot layout,
  non-null dictionary, iteration mode and the complete `Dict` backup, matching
  `tinyjit_dict_iter_step`. Checking only length would miss structural changes
  that preserve the size. Value replacement remains allowed.
- **Native stepping.** `DICT_NEXT` skips tombstones inline with reserved scratch
  registers R0/R1 and no helper call. `ITEM_LOAD` reads keys/values with the
  consumer's numeric guards or copies a complete value. Fused items write the
  following unpack instruction's two destination registers without a tuple.
- **Exits.** Failed item guards redo the iterator step with its saved state.
  Breaks, polls and normal exits write back the current pointer, including the
  end pointer after trailing tombstones. Tuple-key/value unpacking and unfused
  items fall back to their original semantics.
- **Tests.** `tests/jit/region_dicts.py` and `tests/jit/region_dict_iteration.py`
  cover empty/exhausted iterators, tombstones, break/poll resumption, mixed types,
  unpack mode changes/errors, boxed values and aliases, and structural/value
  mutation both before entry and through callbacks in loop holes.

Validation: all 172 Python tests passed in both release and debug, the C
RegVM-to-MIR tests passed in both configurations, and all 39 benchmarks completed
with their assertions. The trace confirms regions for all three iteration modes.

Windows x64, GCC MinGW, release `-O3`, mimalloc and JIT enabled, without LTO/PGO:
21 serial alternating runs against the pre-5b revision `ac059aa`, built separately
with the same options. Medians in milliseconds:

| Benchmark | Before | After | Timing |
| --- | ---: | ---: | --- |
| dict_iteration | 30.110 | 7.948 | warmed workload |
| dict_lookup | 9.670 | 9.464 | warmed workload |
| sequence_iteration | 8.649 | 8.619 | warmed workload |
| dict_0 | 92.487 | 91.499 | process wall time |
| dict_1 | 154.420 | 152.175 | process wall time |

`dict_iteration` takes 73.6% less time (3.79x speedup). The control workloads show
no slowdown in this run; their small differences should not be treated as gains.
Raw samples and executable hashes: `tmp/perf/5b-comparison.json`; test results:
`tmp/perf/5b-validation.json`; benchmark smoke results: `tmp/perf/5b-benchmarks.json`.
Reproduce the comparison with `tools/benchmark_compare.py --repeat 21` and
`--benchmarks dict_iteration dict_lookup sequence_iteration dict_0 dict_1`.

## Dict lookups in regions, step 5a (2026-12-12)

- **Profiling.** The interpreter now profiles the container/needle types of `CONTAINS`/`NOT_CONTAINS`
  (`LOAD_SUBSCR` already was).
- **Which sites.** `region_dict_site` accepts an exact dict with int or str keys, while
  `dict.__contains__`/`__getitem__` are still the builtin ones (checked again by `type_version`:
  `entry_version` on entry, or inline).
- **`DICT_FIND`.**
  - A leaf call to `tinypy_dict_lookup_primitive` (`tinyjit_dict_find_int`/`_value`) after an exact-type
    guard. It returns the `DictEntry*` or 0.
  - A probe that would need Python (a user key with an equal hash) exits.
  - It has CALL+RAISE effects, so its resume state survives the call in S3/S4.
- **Uses of the entry.**
  - `in` / `not in` become `entry != 0` / `entry == 0`.
  - `d[k]` is an `ITEM_LOAD` with `TINYJIT_ITEM_ENTRY`: 0 resumes the interpreter (KeyError,
    `__missing__`), otherwise it reads `entry->val` as the consumer's number or copies it.
- **One probe per pair.** `dict_cache` keeps the last probe (dict register, key) through its block
  and the blocks only it reaches (`region_single_pred`). `region_unshare` drops it when either
  register changes.
- **Bug fixed (interpreter):** `hash(1.0) != hash(1)`, so `1 in {1.0: 5}` was False. An integral
  float within int range now hashes as that int.
- **Test.** `tests/jit/region_dicts.py`.

Measured against step 4c: dict_lookup 2.54x (24.8 → 9.8 ms; PyPy 11 ms). Everything else is within
noise (21 runs).

## Lists and tuples in regions, step 4c (2026-12-12)

- **Virtual lists and tuples.**
  - `BUILD_LIST`/`BUILD_TUPLE` of numbers build a region virtual object. Its plan is the type, no
    shape, and `nfields` = length (`region_seq_plan`).
  - A subscript at a constant index (an I64 constant) reads the field (`region_subscript`).
  - A store into a virtual list makes a new version of its record (`region_seq_store`): states saved
    before keep the old one, and every current name moves to the new one. This is only allowed while
    no name has the object in memory.
  - Reads and writes stand for the builtin `__getitem__`/`__setitem__`. They are checked when compiling,
    and by `type_version` at each entry (`entry_version`, when the region runs no Python) or inline.
  - Any other use materializes the object (`tinyjit_region_materialize` builds lists with
    `py_newlistn` and tuples with `py_newtuple`). `region_code_vplan` now also matches `nfields`.
  - Lists and tuples that the loop does not read before writing are carried across iterations
    (`vcarry_count`), so they are only built at an exit.
  - Escape analysis leaves a build alone when a region owns it: it is in a loop that is entirely
    region-capable (`region_owns_build`). `STORE_SUBSCR` is capable on a list built just before, at a
    constant index (`region_seq_defined`).
- **Partial escapes across joins.**
  - Virtual objects used to be built on every edge into a join.
  - Now a register naming the same record on every path is decided after the other registers' writes
    (they may build it on an edge, through an alias).
  - Virtual everywhere, it stays virtual. Built everywhere, it is in memory. Mixed, it gets a new
    record whose `fresh` flag is a phi (`PHI_JOIN_FRESH`): 0 from the blocks where it was built, 1
    elsewhere. Its home is the first name, so it is only built at an exit when it still must be, and
    identity is preserved.
  - escape_partial's `saved = p` now costs the hot path one constant.
- **List/tuple loops in registers.**
  - The range mechanism now also covers `FOR_LIST`/`FOR_TUPLE` (`range_kind`) when the region runs no
    Python and has no holes in the loop.
  - The state is index, items and length, loaded at entries (`RANGE_LOAD` kinds); only the index is
    written back at exits (`TINYJIT_EXIT_RANGE` bits 17-18).
  - The item is an `ITEM_LOAD` of (items, index): typed for a numeric consumer, otherwise copied into
    the loop variable's register.
- **Smaller fixes.**
  - The iterated value's register (`R[a+1]`), when only the `MOVE` after the header reads it, is never
    written (`region_iter_target_dead`).
  - `body_store` only applies to numbers: a virtual object written to a local stays virtual.
  - The region virtual objects count in the `virtual_allocations` statistic.
- **Callee-saved registers for the allocator.**
  - S3 and S4 are now allocatable (`TINYJIT_LIR_EXTRA_SAVED`); they are declared on entry only when an
    island uses them.
  - Values living across calls (a `MATERIALIZE` on a cold path) were all spilled before.
  - The raw-carry budget rose from 4 to 6 GPRs.
- **Tests.** `tests/jit/region_sequences.py`: partial escapes with identity, stores, variable indices,
  a patched `__setitem__`, list/tuple loops with `break` and resumed iterators, mixed item types,
  object items, empty sequences and a list growing in a hole.

Measured against step 4b (JIT, 7 runs; 21 runs for 0.93–0.96 ratios, all noise); memory unchanged:

| Benchmark | Speedup |
| --- | ---: |
| list_sroa | 7.0x (13.0 → 1.9 ms) |
| escape_partial | 3.6x (9.0 → 2.5 ms) |
| leaf_calls | 1.21x |
| negation_int | 1.09x |
| tuple_index | 1.06x |

Against PyPy, TinyPy now loses only these five benchmarks (TinyPy/PyPy):

| Benchmark | TinyPy/PyPy |
| --- | ---: |
| dict_iteration | 3.9x |
| dict_lookup | 2.1x |
| sequence_iteration | 1.4x |
| float_divmod | 1.24x |
| primes | 1.04x |

sequence_iteration's loop is already tight, at 0.73 ns per item against PyPy's 0.40. Most of the gap
is data layout: PyPy keeps int lists unboxed (8 bytes per item), TinyPy uses `py_TValue` (24 bytes).
The other part is the `POLL` read-modify-write on `fuel` every backedge (about 0.5 cycle per
iteration in tight loops; it could live in a register).

## Fewer exits and checks in regions, step 4b (2026-12-12)

- **Copies instead of memory moves (`RT_COPY`).**
  - A `MOVE` of an object (unknown type, in memory, nothing pending) and a load of a global object
    record the destination as a pending copy of the source register or global slot.
  - The copy is written only when observed: region exits (a `TINYJIT_EXIT_COPY` stub entry, after
    plain writes), joins where predecessors disagree, inner loop headers, or reads that need the
    register's memory (`region_flush`).
  - `region_unshare()` writes pending copies before their source changes. Every writer calls it
    first: `region_write`, `region_forget`, `region_alias_virtual`, constructions, `ITER_NEXT`, and
    global stores.
  - Hot readers redirect to the source instead (`region_source`): `CHECK_METHOD`, `LOAD_FIELD`, a
    dunder's `CHECK_TYPE`, and further `MOVE`s.
- **Method checks once per entry.**
  - Applies when a method's receiver (after redirection) is a local or global the region never writes
    and the region runs no Python. `no_python` means no construction plans, which may run `__init__`
    in the interpreter.
  - In that case `CHECK_METHOD` moves out of the call window into a check block after every entry
    (`entry_check`, `side_check[k]`), filled in last. A failure resumes at the entry with nothing
    pending.
  - `CHECK_METHOD` now also reads a global receiver straight from its slot (`aux = 0x100 | k`).
  - Holes changing the class, the instance (an attribute shadowing the method) or a global receiver
    are seen on the way back in, through the side entry's checks.
- **list/tuple[int] inside regions.**
  - The interpreter now profiles `LOAD_SUBSCR` container/key types (only while profiling).
  - `region_item_type` accepts list or tuple with an int key and the builtin `__getitem__`.
  - `ITEM_ADDR` checks the exact type, `type_version` and the index (negative from the end; out of
    range resumes the interpreter for its IndexError). It returns the item's address using only
    R0/R1 and its result register.
  - `ITEM_LOAD` then reads the item as its consumer's number (an int converts for a float use; other
    types exit), or copies it into the register.
  - Global lists/tuples that the next instruction indexes are region-capable now (copied lazily).
- **Branching inlined callees (if-conversion).**
  - `region_callee` became a path walker (`callee_walk`/`callee_fork`).
  - At a conditional branch, both successors are walked on copies of the abstract values.
  - Where they meet again with no return before (`callee_join`), the differing values become
    `SELECT`s and the code after the join is walked once, with no restrictions. Paths that only
    return are combined by selecting their results, which must be both numbers of one type, or both
    None.
  - Code on forked paths is arithmetic only: no fields, globals or constructions, since it runs
    speculatively. A guard failing on the side not taken just redoes the call in the interpreter.
  - Forks nest up to 3 deep.
  - An unprofiled compare in a callee (a side that never ran before it was compiled) takes its
    operands' known types, else int.
- **Loop locals written where they are defined.** A local without a header phi is written back on
  every backedge anyway. Writing it right away (`body_store`) frees its value's register early, which
  fixes spills in register-starved loops.
- **Bug fixed:** `region_construct` retired its destination only after `CONSTRUCT` had written it, so
  a carried virtual object living there would have been materialized over the new instance.
- **Tests.** `tests/jit/region_aliases.py`, `tests/jit/region_items.py` and
  `tests/jit/region_branches.py`, with method patching and shadowing in holes, global receivers,
  copies across joins and exits, IndexError, growing lists, and spurious guards on untaken sides.

Measured against step 4a (JIT, 7 runs); memory unchanged:

| Benchmark | Speedup |
| --- | ---: |
| function_1 | 5.76x (69.2 → 12.0 ms) |
| inline_branches | 3.03x (9.8 → 3.2 ms) |
| leaf_calls | 2.22x (4.8 → 2.2 ms) |
| tuple_index | 2.22x (5.7 → 2.6 ms) |
| negation_int | 1.30x |

Everything else is within noise.

Against PyPy 8.1.1, TinyPy now wins 31 of 39 benchmarks (it won 19 before step 1). The losses left,
as TinyPy/PyPy:

| Benchmark | TinyPy/PyPy |
| --- | ---: |
| list_sroa | 4.0x |
| dict_iteration | 3.7x |
| escape_partial | 2.5x |
| dict_lookup | 2.0x |
| sequence_iteration | 1.46x |
| float_divmod | 1.24x |
| primes | 1.04x |
| dict_1 | 1.03x |

## Range loops in registers and typed call results, step 4a (2026-12-12)

First part of step 4 (whole-loop regions).

- **Range loops in registers.**
  - **Region state.** A region headed by `FOR_RANGE` holds the iterator's state as three pseudo-states
    after the globals (`range_base + RANGE_CUR/STEP/COUNT`).
  - **Entries.** The preheader and side entries load them with `RANGE_LOAD`. Each load checks that
    the register holds a slot-less `range_iterator`.
  - **Count.** `COUNT` is the number of values left, an unsigned `(span - 1) / |step| + 1`. It is
    computed inline with `SLJIT_DIV_UW`, which touches only R0/R1. A helper call there made every
    value live across the entry spill for the whole loop.
  - **Header.** It tests `count != 0` and writes nothing, so leaving the loop keeps the loop
    variable and the iterator.
  - **Body.** Its first block (reachable only from the header: `region_range_fits`) applies the
    iteration: `R[a+1] = cur`, `cur += step`, `count -= 1`. Both operations are overflow-checked and
    resume the interpreter before the iteration (`range_state`).
  - **Write-back.** Only `CUR` is ever written back: by `RANGE_STORE` on exit edges, and by a new
    `exit_regs` flag `TINYJIT_EXIT_RANGE` on guard exits.
  - **Holes.** Loops with side entries inside the loop keep stepping in memory (`ITER_NEXT`):
    every re-entry would reload the iterator, which costs more than a memory step.
- **Typed phis for values the pre-pass cannot type.** `region_choose_hoists` sees results of inlined
  calls (and copies of them) as untyped.
  - After a build, a register that every backedge brings back as one numeric value is recorded in
    `RegionBuild::promote`, and the region is built again.
  - If it is read before written, it is checked on entry and carried by a typed phi; otherwise it is
    carried raw.
  - Example: leaf_calls' `total` stopped being reloaded and type-checked every iteration.
- **Register allocator bug (all regions).**
  - The interference graph had edges between GPR and FPR values, and colors are numbered per bank.
    Live floats therefore took GPR colors away, and integer values spilled while GPRs sat unused.
  - Edges now only join values of one class. Spill slots are per value, so no slot is shared across
    classes.
- **Range overflow bug (interpreter too).**
  - `current += step` wrapped around past the end of the ints. `range(2**63 - 20, 2**63 - 1, 7)` never
    ended: it ran out of memory.
  - `RangeIterator__advance()` now stops at the stop on overflow. It is used by `__next__` and
    `FOR_RANGE`; `emit_range_advance` and the inliner's range loop do the same in the JIT.
- **GC safepoint skipped by inlined calls (latent since step 2a).**
  - An inlined call skips `CALL`'s collection safepoint. A collection only becomes due outside the
    region or through region allocations, which already poll at backedges.
  - `INLINE_CHECK`, run at every entry, now also exits when a collection is due.
  - Range loops exposed this: regions that used to be rejected (nothing carried) are now kept.
- **Tests.**
  - New: `tests/jit/region_range.py`, covering exits, `break`, explicit iterators, negative and huge
    steps, int64 ends, guard exits, promoted call results, holes, nested loops and module level.

Measured against the step-3 binary (JIT, 7 runs, then 31 runs for small differences); memory unchanged:

| Benchmark | Speedup |
| --- | ---: |
| leaf_calls | 2.04x (9.8 → 4.8 ms) |
| loop_0 | 1.90x |
| loop_0_if | 1.84x |
| float_branches | 1.34x |
| inline_expressions | 1.33x |
| function_0 | 1.30x |
| float_divmod | 1.29x |
| vec | 1.26x |
| loop_1, loop_2 | 1.25x |
| negation_float | 1.21x |
| negation_int | 1.18x |
| dict_0 | 1.17x |
| function_1 | 1.08x |
| primes | 1.07x |

Everything else is within noise (0.99–1.01 at 31 runs). Against PyPy, loop_0 and loop_0_if now win
(4.2 vs 5.6 ms) and leaf_calls went from 2.7x to 1.33x behind.

Left for step 4:
- `CHECK_METHOD` runs every iteration, though the receiver is loop-invariant.
- Moves of objects copy the value in memory (`SYNC_STATE` copy) instead of aliasing it.
- The loop variable is written to memory on every backedge.
- Holes cost an exit and a re-entry per iteration: tuple/list subscripts, branching callees
  (`inline_branches`), list allocations (`list_sroa`, `escape_partial`).
- Inner range loops still step in memory.

## `dict_0` slowdown and float `//`/`%` (2026-12-12)

The `dict_0` slowdown was not a single bad commit. The string-key dictionary path itself was
expensive:

- **Store-forwarding stall.**
  - `Dict__probe` and `tinypy_dict_lookup_primitive` built a 16-byte `c11_sv` and passed it by value to
    `c11_sv__hash`.
  - The Windows x64 ABI passes such a struct through memory: two 8-byte stores, then reloads.
  - Now they hash from a pointer and length (`c11__hash_bytes`) and compare strings with
    `Dict__str_equal` (size, then `memcmp`).
- **Hash dispatch.**
  - Strings of 240 bytes or fewer now hash with an inlined XXH3 in `str.c` (`XXH_INLINE_ALL`); longer
    ones keep the SIMD dispatch (`tinypy_hash_bytes`).
  - XXH3's short-input paths use no SIMD, so both give the same bits.
  - `tests/hash_test.c` now asserts `c11__hash_bytes` matches the reference for every size and
    alignment it covers.
- **`in` on dicts** (`reg_exec_contains`).
  - Int or str needles probe directly while `dict.__contains__` is still the native one (new flag
    `REG_BUILTIN_DICT_CONTAINS`).
  - Used both by the `CONTAINS` handler and by the JIT's simple helpers.
- **Rejected: a `STORE_SUBSCR` fast path for dicts.** It probed twice on inserts and slowed `dict_1`.

Side finding: `float_divmod` was 1.45x slower than CPython.

- **Interpreter fast path.** `RBC_FLOORDIV`/`RBC_MOD` with a float operand (int/float mixes included)
  and a non-zero divisor now call `cpy312__float_divmod` directly (`reg_float_divmod`).
  - Guarded by `REG_BUILTIN_FLOAT_FLOORDIV`/`REG_BUILTIN_FLOAT_MOD`, which are `tinypy_number_divmod_native`:
    the int, float and reflected dunders must all be the native ones.
  - The operand types are read before the store, because A may alias B or C.
- **`dmath_fmod`** was musl's bitwise loop: one bit per iteration behind a data-dependent branch.
  - It now reduces the mantissa 11 bits per step with the hardware integer remainder:
    `mx = (mx << s) % my`, which is safe because `mx < my < 2^53`.
  - It is exact integer arithmetic, so the result is identical bit for bit. A scratch differential
    test checked 41.6M cases against the old code: subnormals, inf/nan, signs, and every exponent gap
    up to 80.
  - Time per call: 22.6 → 7.1 ns (the CRT's `fmod` is 6.2 ns).
  - `tests/933_dmath_fmod.py` holds 400 CPython-computed cases for `math.fmod`, `%` and `//`.

Measured against clean `HEAD` (`c42dc46`), alternating runs; memory unchanged:

| Benchmark | Interpreter HEAD → now | JIT HEAD → now | CPython |
| --- | ---: | ---: | ---: |
| dict_0 | 117.8 → 105.8 ms (1.11x) | 108.2 → 92.0 ms (1.18x) | — |
| dict_lookup | 56.3 → 48.9 ms (1.15x) | 24.3 → 24.3 ms | — |
| float_divmod | 63.0 → 44.8 ms (1.40x) | 43.1 → 37.2 ms (1.16x) | 44 ms |
| primes | 1342 → 1307 ms | 595 → 551 ms (1.08x) | — |

Every other benchmark stays within noise, confirmed with 21–31 runs where the first pass showed a
0.94–0.98 ratio. On the `dict_0` loop body (best of 7, 1M iterations), TinyPy takes 90.6 ms
interpreted and 75.8 ms with the JIT; CPython takes 142.6 ms.

Still slower than CPython in the interpreter:

| Pattern | TinyPy | CPython |
| --- | ---: | ---: |
| `a['k'] += 1` | 26.7 ms | 21.5 ms |
| `'42' in a` | 13.7 ms | 12.5 ms |

CPython caches each str's hash in the object, so a constant key is never rehashed. Closing this gap
needs a hash field (or a cache) in `c11_string`.

## Virtual objects in native regions, carried across iterations (2026-12-12)

Step 3 of the plan to beat PyPy: allocation removal inside regions.

- **Virtual objects.**
  - A construction from numeric arguments (`region_construct_virtual`) allocates nothing. Its state is
    `RT_VOBJ`, naming a record in `RegionBuild::vrec`: a class plan (`TinyVirtualPlan`, with the
    fields in `__init__`'s store order and the shape they give) plus the fields' SSA values.
  - Running `__init__` is replaced by its construction plan while `type_version` holds (checked where
    the object is made); the class global is checked on entry.
  - Field reads, the operand type checks of inlined dunders, `MOVE`, and global loads and stores use
    the record directly. Moving a virtual object just gives it another name.
- **Materialization.** An object becomes real only where it escapes (`region_store_set`): a flush, a
  join, an edge into a hole, a loop exit, or a guard exit.
  - A guard exit encodes it in its resume state: `exit_regs` entries are now 32 bits, with ARG
    entries writing fields into the VM's scratch area, then BUILD and COPY entries.
  - Each object is built once, by `tinyjit_region_materialize` (a direct shape-slot store, or
    `py_setdict` past the inline capacity). Every other name gets a copy of it, so identity holds.
  - Allocation never collects, so building at exits is safe. Objects never cross joins virtually.
- **Carried objects.** When a backedge brings an object back virtual in a local or global, the region
  is built again with that state carried by header phis: one per field, plus a `fresh` flag.
  - On entry (preheader, and side entries into the loop), the object in memory is unboxed into a
    record. Its fields are loaded with class, shape and type checks when the loop reads it; otherwise
    they are left unknown.
  - `fresh` is 0 until the loop replaces the object. Materializing a record with the flag builds into
    its home (the carried state) only when fresh; the other names copy the home.
  - `region_retire` settles a record before its home stops naming it.
  - Two names of one carried object across the backedge do not carry: the header would split it.
- **Escape analysis.** Object constructions inside loops that a region can build (`region_call_plan`
  gives `CALL_CONSTRUCT`) are left out of the baseline escape analysis (`JitEa__analyze_except`), so
  regions own them.
- **Global object loads.** A global holding an instance of a Python class is now a region member, so
  `x = x + v` with a global `x` needs no hole.
- **Memory.** The scratch area for materializations lives in `TinyJitContext` and is reached through
  `TinyJitRun::scratch`: `TinyJitRun` sits on the C stack of every native entry, deep recursion
  included. Code-level virtual plans are allocated on first use.

Results vs 2b (7 runs, suspects rechecked over 21):

- `vec`: 474 -> 14.9 ms (31.9x), commit 14.2 -> 12.7 MB. PyPy takes 43 ms.
- `x += vec2(1, 1)` with a call in the body: 14.2 -> 8.5 ms.
- `s = a + b` with a constructing `__add__`: 57 -> 12 ms.

Everything else is within noise and memory is unchanged.

Not covered yet: a constructor called through a moved callable (`MOVE R12 <- R9` before `CALL`, as in
`acc = acc + V(i, 1)` inside a function) still goes through the escape analysis.

`tests/jit/region_virtuals.py` covers:

- carried objects in globals and locals;
- the original kept when the loop never replaces it;
- aliases, mutation through a call, and collections;
- objects escaping into a list;
- overflow, and division by zero while virtual;
- field types changing mid-loop;
- `__add__` and `__init__` patched mid-loop.

It also passes under `TINYPY_GC_STRESS=1` with `TINYPY_GC_EVACUATE=all`.

## Instances in native regions: fields, dunders, constructors (2026-12-12)

Step 2b of the plan to beat PyPy. It extends the call windows of 2a to object code:

- **Fields.**
  - `LOAD_ATTR` with a shape-slot cache is a region member when a numeric operation consumes its
    result. The type it speculates is that consumer's operand type (`region_use_type`).
  - `LOAD_FIELD` checks the instance's exact type, `type_version`, its shape (a compile-time constant,
    as in numeric factories) and the field value's type, then reads the payload.
- **Inlined callees.** `region_callee` walks the callee body over abstract values (numbers,
  objects held in caller registers, a class, a built instance). With no region it checks the body and
  records its decisions in the plan; with a region it replays them while building. The two can
  therefore never disagree. Callee bodies may:
  - read fields of their object parameters (`self.x`);
  - compute in F64 on float feedback;
  - compare, producing bools;
  - construct and return a new instance of a class global from their own module, which is checked on
    entry like an inlined function.
- **Dunder operators.** An arithmetic op or comparison whose left operand is profiled as an instance of
  a Python class with that method in Python is inlined as a window of one instruction.
  - TinyPy dispatches on the left operand only (`tinypy_stack_binaryop`), so `CHECK_TYPE` on it plus the
    `type_version` check settle which method runs.
  - Bodies never return `NotImplemented`.
  - In a compare-branch, the result feeds the branch directly.
- **Constructors.** A call of a global class whose `__init__` has a construction plan is a region
  member; so is a construction inside an inlined callee.
  - `CONSTRUCT` writes the arguments to `TinyJitRun::construct_args`, then calls
    `native_construct()` through `tinyjit_region_construct`, which revalidates `__new__`/`__init__`
    and stores the instance into its register. If it declines, the window restarts in the interpreter.
  - Allocation never collects in TinyPy; collections happen only at the interpreter's safepoints. A
    region that allocates therefore also leaves at a backedge poll once a collection is due
    (`POLL` aux 1).
  - The register allocator now keeps a calling instruction's resume state alive across the call when
    the instruction can still exit after it.
  - Sites the baseline escape analysis virtualizes (vec's `vec2(1, 1)`) stay outside regions. Allocation
    removal in regions is step 3.
- **Region data.** Globals (namespace, name, function or class check), field plans and construction
  plans now live in a per-region table (`TinyRegionData`) that the emitter indexes. `GLOBAL_SLOT`
  no longer needs a caller PC naming the global.

Results (scratchpad microbenchmark, 3M iterations, vs 2a):

| Pattern | 2a (ms) | 2b (ms) |
| --- | --- | --- |
| `t += p.x + p.y` | 13.5 | 8.4 |
| getter methods | 28.7 | 17.6 |
| `if a < b` with a Python `__lt__` | 82.7 | 6.5 |
| `s = a + b` with an `__add__` that constructs | 141 | 57 |

The benchmark suite does not use these patterns outside escape-analysed sites: all 39 benchmarks are
within noise (rechecked over 21 runs), and memory is unchanged.

`tests/jit/region_objects.py` covers:

- fields changing type, shape or presence under a running loop;
- a class property shadowing a field;
- other left operand types and a patched dunder;
- division by zero in a dunder;
- constructions escaping into globals;
- `__init__` redefined mid-loop;
- constructions across `gc.collect()`.

It also passes under `TINYPY_GC_STRESS=1` with `TINYPY_GC_EVACUATE=all`.

## Python calls inlined into native regions (2026-12-11)

Step 2a of the plan to beat PyPy. Calls used to be holes in loop regions, so every iteration left the
region, ran the call through an island (the MIR "integer body" inliner or the SLJIT inliner), and came
back through a side entry. Now a call whose callee is pure becomes a region member, and its body is
built on the region's own values.

- **Call window.** A window runs from the instruction that loads the callable into `R[A]` up to
  `CALL A` (`region_call_plan`).
  - The loader is a global or nonlocal function followed by `LOAD_NIL A+1`, or `LOAD_METHOD_IC` with a
    `BIND_SELF` cache at the current `type_version`.
  - The instructions in between only compute arguments into the window's own registers, using pure
    work: moves, constants, numeric islands, numeric globals.
  - Nothing branches into the window.
- **Resuming at the window start.** Inside a window, every guard (argument types, overflow in the
  callee, method checks) takes the window start as its source PC and its resume state
  (`region_state`). The interpreter then redoes the whole call, so no frame is rebuilt. The window
  writes no other register, and the callee has no effects.
- **Callees.** A callee is either straight-line integer arithmetic on its parameters ending in `RETURN`,
  or a bare `RETURN_NONE`.
  - Only the parameters the body reads are guarded.
  - A `None` result is not materialized, so the call is inlined only when nothing reads the result.
  - Callees that branch (`inline_branches`) still use the island inliners.
- **Checks once per region entry.** The preheader and every side entry run these, since nothing inside a
  region can change them:
  - `INLINE_CHECK`: no tracing, room for one more frame (recursion depth, VM stack for the largest
    callee), no watchdog.
  - The global function's identity (`Function::decl`, no `cfunc`), inside its `GLOBAL_SLOT`.
  
  The region must not write that global (checked when it is built). The callee's `FuncDecl` is kept
  alive by the code (`TinyJitCode::inlined`).
- **Methods.** `CHECK_METHOD` runs per call:
  - the receiver has the type cached at compile time;
  - `type_version` is unchanged;
  - instance attributes cannot shadow the method: the receiver has no namespace, or it has the shape
    the site's cache accepted, and that cache still describes this type and version.

  A non-numeric global receiver right before `LOAD_METHOD` (`a.f()` at module level) is copied into its
  register (`LOAD_SLOT` with `TINYJIT_COPY_SLOT`). Non-numeric global loads are members only in these
  two roles. Elsewhere, an island's cache is cheaper than resolving one more slot at every side entry.

Results vs 1b (release JIT, 7 runs; suspects rechecked over 21):

| Benchmark | 1b (ms) | 2a (ms) | Speedup |
| --- | --- | --- | --- |
| `function_0` | 96.0 | 14.9 | 6.4x |
| `inline_expressions` | 9.6 | 3.5 | 2.8x |
| `leaf_calls` | 20.2 | 9.6 | 2.1x |
| `function_1` | 147.9 | 75.4 | 2.0x |

PyPy runs `function_0` in 44 ms. Everything else is within noise and memory is unchanged.

`tests/jit/region_calls.py` covers: functions rebound during and between loop runs, overflow in the
callee, arguments that change type, exceptions while computing arguments, `None` results that are
used, patched and shadowed methods, other receiver types, module-level method calls, and recursion
limits with inlined calls.

## Module globals inside native regions (2026-12-11)

Step 1a of the plan to beat PyPy. Loop regions used to stop at every `LOAD_GLOBAL`/`STORE_GLOBAL`, so
module-level loops (their loop variable is a global) and loops reading global constants ran as islands
through the shared inline caches: `for i in range(n): pass` cost ~50 instructions per iteration.

- Three MIR ops (`ir.h`), expanded by `native.c` like `ITER_NEXT`: `GLOBAL_SLOT` resolves the slot of one
  name, `LOAD_SLOT` reads an int/float payload under a type guard, `STORE_SLOT` rebinds the slot (typed
  int/bool/float store, or a copy of a register only in memory). No write barrier: module namespaces are
  `TINYPY_GC_RESCAN`, and they are never evacuated.
- Slot pointers live in `TinyJitRun::global_slots` (up to 16 per region) and are resolved on *every* entry
  into the region (preheader and each side entry): code outside the region (holes, the interpreter) may
  rehash or shrink the namespace, but nothing inside a region can, since rebinding never moves a slot.
  The check: `run->globals` is the namespace seen at compile time, the index from a global cell
  (`TinyGlobalCell`, shared with the inliner) is in range and its key is the name. A failure refreshes the
  cells and resumes the interpreter at the entry PC, before anything ran. `LOAD_NONLOCAL` additionally
  requires `run->has_closure == 0`.
- Region members: loads of a global whose current value is an int or float (speculated type), and any
  store. The namespace comes from the site's cache, or for a site that never ran (a cold branch) from the
  one all other global caches of the code agree on. Global accesses count as work for `useful`.
Results of 1a (release JIT, 7 runs, vs the previous build): `loop_0` 18.1 -> 10.2 ms, `loop_0_if` 18.7 ->
11.4, `loop_1` 36.4 -> 21.7, `loop_2` 40.6 -> 20.4, `loop_3` 110.3 -> 31.6.

**1b: globals in machine registers.** Each global of a region is a pseudo-register of the region state
(index `nregs + k`), so the existing machinery applies to it unchanged: values stay SSA and writes are
deferred (`pending`), loop headers get phis, the preheader checks hoisted values once, and every exit
writes pending values back. Guard and poll exits do it through their resume states: `exit_regs` entries
with `TINYJIT_EXIT_GLOBAL` name a slot instead of a register, and the stubs write them with
`emit_value_write()`. Region-exit edges do it with `STORE_SLOT`. Only the leaves differ:
`region_store`/`region_load` use `STORE_SLOT`/`LOAD_SLOT` (raw words included), globals always survive
joins and are always observable at exits, and they never alias virtual objects.

- `LOAD_GLOBAL` forwards the value the region holds, else reads the slot under the speculated type.
  `STORE_GLOBAL` of a number stays pending. An int loop variable known only in memory is read once into
  a value, so loop variables become deferred globals too. Anything else is copied to the slot at once.
- Hoisting: a global read before written is checked once on entry. A global the loop writes with one
  numeric type before reading it is also checked on entry (its value from earlier iterations) and carried
  as one phi value; that is cheaper than raw words, and a failed check only costs one interpreted
  iteration. "Written in the loop" counts every block up to the last backedge: blocks before a call (a
  hole) reach the backedge through a side entry and are not `in_loop`.
- Loops with calls in the body now form loop regions, because globals count as carried values. The call
  exits the region (pending globals written back) and the side entry after it re-resolves the slots.
  This roughly breaks even with islands (3M-iteration call loop: 17.0 ms before 1a, 13.7 with 1a, 14.2
  with 1b). Inlining (2a) is what removes those exits.

Results of 1b vs 1a: `loop_0` 10.0 -> 7.8 ms, `loop_0_if` 11.0 -> 7.8, `loop_1` 21.5 -> 15.6, `loop_2`
20.5 -> 15.4, `loop_3` 31.9 -> 30.3. PyPy measures 5.5, 5.6, 45.3, 44.1 and 61.7 on these. Every other
benchmark is within noise and memory is unchanged. What remains in `loop_0` is the range step itself:
`ITER_NEXT` re-checks the iterator, keeps the counter in memory, and the loop variable is reloaded from
`R[a + 1]`. That is whole-loop work (#4).

Tests: `tests/jit/region_globals.py` covers retyping, deletion and rehash under a running loop,
exceptions with pending global writes, calls that read, write, retype or delete a carried global, bools,
floats, nested loops, failing entry checks, more than 16 globals, closures, and `exec` with other
namespaces. It also passes under `TINYPY_GC_STRESS=1` with `TINYPY_GC_EVACUATE=all`.

## Interpreter regression from superinstructions, fixed (2026-12-11)

`c5fecac` ("More super-instructions") made the interpreter 8-21% slower on almost every benchmark
(interpreter-only builds, bisected commit by commit from `bd1dec2`; JIT builds were unaffected): `dict_0`
110 -> 126 ms, `dict_lookup` 53 -> 66 ms, `loop_3` 291 -> 346 ms, `function_0` 445 -> 525 ms. Two causes:

- The handlers of `LOAD_GLOBAL`/`LOAD_NONLOCAL`/`LOAD_ATTR`/`LOAD_METHOD`/`LOAD_SUBSCR`, `ADD/SUB/MUL_I8`
  and every in-place `FOR_*` looked for a fusible next instruction on every execution (pattern checks and
  up to three `reg_slow_checks()`), also where no fusion could ever form.
- Executing the fused second halves inside `reg_run` (`reg_exec_call` twice more, the commit stores, the
  unpack path in four handlers) doubled its machine code, 30.7 -> 57 KB, and its stack spills,
  1117 -> 2557: every instruction got slower, fused or not. The fused pairs themselves were slower than
  two dispatches (`r = c.x + 1` 1.47x, `r += d[7]` 1.33x, `c.x = c.x + 1` 1.28x in isolation).

Fix: the fused opcodes (`_CALL_IC`, `_OP_IC`, `_BRANCH_IC`, `_OP`, `_BRANCH`, `_I8_COMMIT`) run as their base
instruction in the interpreter, whose handlers are those of `ac211ed` again; `FOR_UNPACK` steps any
iterator on the shared path and unpacks out of line (`reg_for_unpack`), so `FOR_RANGE`/`LIST`/`TUPLE` stay
small. Fusibility depends only on opcodes and registers, so it is decided once at preparation
(`RegCode::fusion`, `reg_fusion_hint()` in `regfusion.h`); the JIT uses it where it relied on the
interpreter rewriting cached loads into fused forms (attribute + arithmetic islands, method/global + call).
`reg_run` is now 36 KB. Interpreter-only, against `HEAD`: `dict_lookup` 1.17x, `loop_3` 1.13x,
`function_0` 1.12x, `dict_0` 1.10x, `dict_1` 1.09x; 2-8% short of `ac211ed` (features added since). JIT
builds: all 39 benchmarks within noise (`dict_0` 105.0 vs 105.6 ms over 25 runs). Lesson: measure
`reg_run`'s size (`nm`/`objdump`) when adding to the interpreter loop; superinstructions there must pay
for their code.

## Parallel marking and evacuation, phase 5a (2026-12-11)

- GC worker threads (`heap.c`, `TINYPY_GC_PARALLEL`: threads enabled and GCC/Clang atomics; elsewhere serial),
  shared by every VM of the process (a collection that finds them busy traces alone), started on the first
  parallel pass. `TINYPY_GC_THREADS=N` markers including the collecting thread (1: serial; default: the
  processors, at most 8).
- When to go parallel: the collecting thread traces alone (objects of a small pass are hot in its cache,
  cold in the workers'; primes' minors got 2.5x slower in parallel) and continues in parallel when the last
  pass of the same kind traced 256K values (`TINYPY_GC_PARALLEL_HINT_WORK`, right after the roots), after 128K
  values with 64 objects still queued, or at a container with more than 256K references. Workers join as
  they wake up; nobody waits for one still asleep (`gc_par.markers` counts those that joined).
- Work distribution: each marker drains its own stack (`tinypy__gc_drain`, vm.c); when others are idle it gives
  them packets of up to 128 objects from its top (minor seeds travel as seed packets, so external-buffer
  accounting stays exact). Containers above two chunks (2048 references) are scanned one chunk at a time:
  the rest is offered as a range packet (list items, dict entries, slots) that takers halve.
- Marking stays plain stores: two markers may both mark and trace an object (idempotent; counters and the
  rescan list may rarely count it twice). An earlier version claimed every mark with a CAS on the header
  and went out of line for every reference: the parallel path alone was 3.5x slower per object than the
  serial one, and 2 threads were slower than 1. Line marks are written only when they change (neighbouring
  markers share the table's cache line), which also helped the serial pass.
- Evacuation needs a claim: the first header word (type, size, mark bits) is swapped to
  `TINYPY_GC_BUSY_TYPE`, the object copied, the forwarding address written, then type 0 published; markers that
  meet a busy object wait for the forwarding address. Each marker copies with its own allocators; taking a
  block from the shared lists takes a spinlock (`ImmixSpace::shared`). Whether an object may move depends
  only on state fixed during marking, so every marker treats it the same way.
- `TINYPY_GC_PARALLEL=eager` (testing): every pass with work goes parallel and waits for all workers.
  `gc.stats()['parallel_marks']`, `tinypy.configmacros['TINYPY_GC_PARALLEL']`. `tests/721_gc_parallel.py`
  re-runs itself with 4 threads, eager, verified, moving everything or every young survivor; a forwarded
  reference left unupdated in the parallel path made it fail. Suite passes in all three builds normally,
  eager, and eager under EVACUATE=all / YOUNG_COPY=all with VERIFY and STRESS (716 times out there as
  before).

Mark time with 1/2/4/8 threads: gc_live_heap 44.5/27.1/19.4/13.3 ms, a shuffled 1M-object heap
891/283/158/99 ms. Against phase 4 (5 runs): gc_live_heap 69.2 -> 37.9 ms (1.83x), ldtk_json 1.05x and
97 -> 81 MB commit, the rest unchanged within noise.

## Young copying, byte pacing and mark prefetch, phase 4 (2026-12-10)

- Young copying (`young_copy_wanted`, `ImmixSpace__select_young`): any collection may move the young
  survivors (mark state 0) out of the blocks taken since the last sweep (`ImmixBlock::evacuate` =
  `IMMIX_EVACUATE_YOUNG`; old objects in those blocks stay). Same machinery as phase 3 (forwarding, iterator
  fixups, conservative line pinning, `gc_movable`). In minor collections the line tables are valid (same
  epoch), so small copies fill the holes of recyclable blocks (`ImmixSpace::evac_into_holes`): copying each
  minor's few survivors into a free block of their own leaked a block per minor (vec reached 20 MB), since
  the dead among them keep it from being free until a major. Remembered or rescanned old objects that are
  untracked join the fixup pass. Memo dependencies follow forwarding addresses.
- Copying only pays while few survive: it is on while the young survival of the last representative minor
  (at least `TINYPY_GC_YOUNG_BYTES / 8` of Immix allocation) is below 25% (`TINYPY_GC_YOUNG_COPY_SURVIVAL`), and
  starts off (startup builds long-lived data; `ldtk_json` copied 110k objects that all survived). vec copies
  its one survivor per minor; primes (88% survival) stops after measuring.
- Byte pacing: `gc_counter`/`gc_threshold` are bytes (`size_t`; native code compares machine words). A minor
  every `TINYPY_GC_YOUNG_BYTES` (2 MB, replaces `TINYPY_GC_MIN_THRESHOLD`) or `rescan * 4 KB`; large objects count
  their size. A major when the bytes promoted since the last one reach the live bytes it left times
  `major_growth` (1..4: doubles while automatic majors find under 25% old garbage, back to 1 above 50%), or
  the values it traced times 16 bytes, or 8 MB.
- External accounting: container buffers live outside the heap. `c11_vector__reserve` growth and dict index
  tables (`c11__vector_growth_hook`) count toward the next collection; marking adds the buffers of the lists
  and dicts it traces (minor seeds excluded: they sit at the bottom of the mark stack, `PkGcMarker::seeds`) to
  the promoted and live bytes. A loop building 16 MB temporary lists went from 8988 MB peak commit and zero
  collections to 226 MB (and 1.45x faster: fewer page faults); `tests/720_gc_external.py` fails on phase 3.
- Mark prefetch: list items, object slots and dict entries prefetch the object header 32 items ahead
  (`TINYPY_GC_PREFETCH_DISTANCE`). Measured on mark time: distance 8 -6%, 16 -12%, 32 -28% (gc_live_heap), 64 no
  better; a shuffled 1M-object heap -7%. Prefetching the block's line-table entry as well did not help.
- `TINYPY_GC_STRESS=N` now collects every N * 64 bytes; `gc.stats()['threshold']` is the allocation count
  that surely reaches the threshold (bytes / 16); new keys `evacuated_objects`, `young_copied`.
  `TINYPY_GC_YOUNG_COPY=0|1|all` (all: every collection copies every movable young survivor and poisons
  the old copies). `tests/719_gc_young_copy.py` re-runs itself under `YOUNG_COPY=all VERIFY=1 STRESS=64`;
  dropping the untracked fixup in minors made it fail at once. `901_array2d_extra1` no longer depends on the
  threshold (it disables automatic collection while creating its garbage) and passes under stress.

Against phase 3 (5 runs, medians): gc_live_heap 90.1 -> 68.4 ms (prefetch), comprehension_build 30.9 -> 13.3
ms and 87 -> 21 MB commit, dumps_loads_pkl 151 -> 101 ms and 132 -> 20 MB, dumps_loads_json 27 -> 17.5 MB,
primes/vec/ldtk_json and the rest unchanged within noise. Without the adaptive `major_growth`, primes paid
a second full major (+23 ms) over its all-live trie once dict buffers counted.

## Immix evacuation, phase 3 (2026-12-10)

Major collections may move objects out of sparse blocks (opportunistic defragmentation):

- Candidates (`ImmixSpace__select_evacuation`): recyclable blocks untouched since the last sweep and at
  most half full, sparsest first, when their holes are at least 10% of the heap; budget up to a quarter of
  the heap per collection (copies go to free blocks, growing if needed; each candidate frees at least twice
  what its copies take).
- Marking goes through references (`tinypy__mark_value` -> `tinypy__gc_mark_value`): an unmarked, evacuable object
  in a candidate block is copied (`gc_evacuate`, which also fixes an inline shape storage's self pointer),
  its old copy becomes type 0 plus the forwarding address, and the reference is updated; later references
  follow the forwarding address. Iterators recompute their raw pointers into the container they hold in
  slot 0 (`list_iterator::vec`, `tuple_iterator::p`, `DictIterator::dict`). Untracked objects are recorded
  and, after marking, a fixup pass redirects their references without tracing them. Finalizer lists follow
  forwarding addresses.
- Movable (`TypePointer::gc_movable`, Python classes inherit it): instances, list, tuple, dict, slice,
  range, boundmethod, star_wrapper and the list/tuple/dict/range iterators. Never moved: str/bytes (raw
  `char*` everywhere in C), functions, types, modules, code (inline caches and native code embed their
  addresses), rescanned and large objects, and `TINYPY_GC_PINNED` objects: `hash()`/`id()` taken, or in
  pickle's address-keyed memo. Code constants are int/float/str only, so native code never embeds a movable
  object.
- Conservative native roots: before marking, every word of the C stack (from a `setjmp` register spill up
  to the thread's stack top, `stack_bounds.c`) that points into a candidate block pins its 128-byte line;
  objects touching pinned lines stay. These words only pin, never keep objects alive (everything live is
  already reachable precisely). No stack bounds: no evacuation.
- Free blocks beyond what the next cycle needs are decommitted one by one (`MEM_DECOMMIT` / `madvise`,
  tracked per chunk so their headers are never read) and recommitted on demand; whole empty chunks are
  released as before.
- Testing: `TINYPY_GC_EVACUATE=all` makes every collection major, moves every movable object and poisons
  the freed lines; `TINYPY_GC_VERIFY=1` also reports references left pointing to moved objects;
  `TINYPY_GC_EVACUATE=0` disables evacuation. `TINYPY_GC_TRACE=1` prints one line per collection (with
  process commit). The suite passes under `EVACUATE=all VERIFY=1 STRESS=50` (`901_array2d_extra1` expects
  one collection to report all its garbage; `716_gc_immix` is too slow there in debug/no-JIT builds).
  `tests/718_gc_evacuation.py` re-runs itself in that mode. Removing the list-iterator fixup made a test
  fail at once, as did removing a barrier in phase 2.

A fragmented heap (200k objects, every fourth kept) goes from 50.7 MB to 15.9 MB committed after the second
major (99,984 objects moved). On the benchmarks nothing is fragmented enough to evacuate: times and memory
stay at phase 2 levels, except `ldtk_json`'s peak commit (84.6 MB base, 96.9 MB now; peak allocated bytes and
touched pages are unchanged, it is mimalloc committing more arena pages when its early collection changes
the interleaving of mallocs and frees).

## Sticky Immix generations, phase 2 (2026-12-10)

Minor collections keep the mark state: old (marked) objects stop tracing, and their lines keep the epoch.
They start from the roots, the remembered set and the rescan list, mark and promote young survivors, and
sweep only the blocks the allocators took since the last collection (`ImmixSpace__sweep_minor`). Major
collections advance the state and epoch as before. No nursery space: young objects fill free lines.

- Write barrier (`object.h`): a marked object of a barriered type gets `TINYPY_GC_UNLOGGED`; the first
  reference store clears it and appends the object to the remembered set (`tinypy__gc_remember`). Scalar
  stores skip it (`PyObject__write_barrier_value`), so numeric arrays are never logged. Barriers: `py_setslot`,
  list mutators (`PyList.c`), `Dict__set` (after probing, which may run Python and collect),
  `ShapeStorage__set`, the interpreter's list-store and attribute-store fast paths, and native code:
  `emit_store_attr`, `emit_list_append`, `emit_dict_add`, the list store of `emit_list_subscr` and the
  inliner's attribute/list stores. JIT barriers are inline (no call, two registers); a full buffer sets
  `rs_overflow` and the next collection becomes major.
- Types without audited barriers (`TypePointer::gc_barriered` false: dict-slotted objects such as modules
  and types, generators, exceptions, native module types) get `TINYPY_GC_RESCAN`: old ones join
  `marker.rescan` and every minor traces them again. Python classes inherit the flag from their base;
  `ManagedHeap__init_barriered_types` lists the audited core types.
- Pacing: a minor after `max(20000, 64 * rescanned)` allocations; a major once objects promoted since the
  last one reach `max(live after it, its mark work / 2)`. Free blocks kept after a major are sized by
  bytes allocated per object times the next threshold.
- `TINYPY_GC_VERIFY=1`: after each minor, a side-table traversal checks that every reachable object is
  marked and aborts naming the unmarked object and its referrer (a missing barrier). `TINYPY_GC_STRESS=N`
  collects every N allocations. The suite passes with both (`901_array2d_extra1` excepted: it expects one
  collection to report all its garbage). `tests/717_gc_generational.py` re-runs itself in a child with both.
- `ValueStack::begin` is now 64-byte aligned (extra VMs use an aligned allocation): growing `ManagedHeap`
  had shifted frame registers across cache lines and cost `list_sroa`/`escape_partial` 7%.

Against `HEAD` + SROA fix (7 runs): `gc_live_heap` 148 -> 88 ms, `vec` 533 -> 484 ms, `primes` 627 -> 609 ms
(GC 50 -> ~45 ms; 140 ms before scalar stores skipped the barrier and minors swept only used blocks),
`fib` 50 -> 45 ms; `ldtk_json` 55 -> 58 ms (an early major while the heap grows from nothing); the rest
within noise. Committed memory stays at phase 1 levels (small scripts 19.4 -> 12.1 MB).

## Immix heap, phase 1 of Sticky Immix (2026-12-10)

`src/interpreter/immix.c` (`immix.h`, geometry in `immix_layout.h`) replaces the size-class pools and the
nursery vector (`objectpool.c`, deleted). Objects up to 2040 bytes are bump-allocated into the free lines of
32 KB blocks (128 B lines, 3 header lines); medium objects that miss the current hole use an overflow
allocator on free blocks; larger objects stay in the malloc'd large object space. Blocks come from the OS
in 512 KB chunks (VirtualAlloc/mmap); whole free chunks are returned after a collection, keeping as many
free blocks as the last cycle consumed (without that hysteresis `vec` re-faulted every cycle).

- Header: `size_8b` is the exact size in 8-byte units; `gc_marked` holds a 2-bit mark state (1..3,
  cycling, new objects 0) so marks are never cleared, plus UNTRACKED, LARGE and FINALIZE bits.
- Marking (`object.h`): `tinypy__mark_value` sets the state and the line marks (byte epoch per line, at the
  start of the block). The state and epoch travel in `PkGcMarker`, whose first member is the mark stack
  every marking function already receives.
- Sweep: only the line tables (live lines normalized, dead ones reset to 0) and the finalizer lists. Dead
  objects are not visited; objects owning native resources (type dtor, NameDict, or a shape storage that
  left its inline block, hooked in `ShapeStorage__set`) are registered and finalized when dead.
- Every collection is full for now (`gc.collect_minor()` included); the freed count is derived from the
  population (`live before + allocated - marked`). The GC debug callback keeps its per-type report through
  a census enabled only while a callback is installed (a mark-only pass with the third mark state).
- `TINYPY_GC_STATS=1` prints collection times, live objects and committed memory at exit.

Measured against `HEAD` plus the SROA fix below (same binary otherwise, 5-11 runs, medians):
`gc_live_heap` 172 -> 95 ms, `vec` 544 -> 479 ms, `primes` 662 -> 643 ms, the rest within noise.
Committed memory drops almost everywhere (small scripts 19.4 -> 11.9 MB, `vec` 43.5 -> 14.4 MB,
`dumps_loads_json` 41.5 -> 20.6 MB, `loop_4` 372 -> 293 MB); peak working set is 2-3% higher only in
`primes` and `dumps_loads_pkl` (no evacuation yet). Tests: `tests/716_gc_immix.py`.

Found on the way: since `c5fecac` (fused subscript superinstructions) escape analysis rejected
`LOAD_SUBSCR_OP`/`LOAD_SUBSCR_BRANCH` reads of virtual lists/tuples, so `list_sroa` (13.8 -> 46 ms) and
`escape_partial` lost scalar replacement. `escape.c` now accepts them (with virtuals the JIT emits the
fused follower separately); `tests/jit/sroa_fused_subscript.py` checks the semantics and, through a child
process with `TINYPY_JIT_STATS=1`, that the allocation is really replaced.

Next phases: 2) sticky marks + write barrier (minor collections from the remembered set), 3) conservative
stack roots, pinning, non-moving space, stable identity hash, evacuation, 4) young copying, byte pacing,
prefetch, 5) parallel and concurrent marking.

## Automatic memoization of pure functions (2026-12-09)

`src/interpreter/memo.c` (design in `include/tinypy/interpreter/memo.h`) ports Napalm's AutoMemoization.
After every compile or `.pyc` load, `Memo__analyze_code` classifies each `FuncDecl` from the compiler's
bytecode: `memo_pure` (no attribute access, global/subscript stores, mutable containers, closures,
try/with/yield/import; module-level functions read globals with `LOAD_NONLOCAL`, treated as
`LOAD_GLOBAL` since they have no closure) and candidates (pure, 1-2 parameters, immutable defaults, and a
call or loop worth skipping). On the first call a table is created and its global dependencies are
resolved transitively: pure Python functions, builtins identical to their startup values, scalars and
str; anything else switches it off. Each lookup checks the dependencies (namespace version plus slot
value) and `type_version`; a GC mark phase invalidates tables whose dependency objects died (no ABA on
reused addresses). Keys are 1-2 None/bool/int/float arguments hashed with XXH3, values only
None/bool/int/float (no GC references), at most 65536 entries (then no new entries). Memoization is on
from the first call and is switched off for good only after 2048 calls (cacheable or not) without a hit.

Calls reach the table from `VM__vectorcall` and the simple-call cache (`reg_call_simple_prepare`). Once a
table got a cacheable call (`Memo__guards_calls`) the JIT does not inline the function or call it natively
(`native_call`); it never builds the scalar tier of a memoized function; its body is still compiled. Compile requests of callers wait (up to `TINYPY_MEMO_JIT_DEFER` extra
hotness) while a cached callee's table is undecided, so a table switched off later does not leave its
callers compiled without inlining. `TINYPY_MEMO=0` disables it; `TINYPY_MEMO_STATS=1` prints each table.
Methods: see "Pure methods are memoized too (2026-12-23)".
Tests: `tests/jit/auto_memo.py`. Benchmarks (same binary, memo off vs on, work time): `fib.py` 50.9 -> 0.03 ms,
`nested_loops` 6.4 -> 3.4 ms; `recursive.py` (no repeated argument, so no hit is possible) 0.9 -> 0.5 ms only
because its one-shot recursion is no longer compiled while undecided; `simple.py` ~3% slower (`is_prime`
never hits, its caller waits 2048 calls for the JIT); everything else within noise.

## Object shapes

Instances of Python classes store their attributes in shape-backed storage (`TINYPY_OBJ_SHAPED_SLOTS`,
`shape.h`): an immutable per-type transition tree maps names to slots, and the object holds a pointer to a
growable `ShapeStorage`. Types, modules and other namespaces keep `NameDict`. Every namespace accessor
(`py_getdict`/`py_setdict`/`py_deldict`/`py_applydict`/`py_cleardict`, `__dict__`, pickle, json, GC) handles
both. Inline caches guard the `Shape*`; class-level changes and `py_tphookattributes` bump `type_version`.
`tests/jit/shape_semantics.py` and `tests/jit/ic_semantics.py` pin down the Python-visible semantics;
`tests/jit/call_semantics.py` and `tests/jit/exec_globals.py` cover native calls and code release.

## Build optimization: LTO, PGO, dispatch

```powershell
bun run build/tinypy.build.ts --release --lto full ...              # LTO (recommended for releases)
bun run build/tinypy.build.ts --release --lto full --pgo-train ...  # instrumented build + training + PGO build
bun run build/tinypy.build.ts --release --pgo generate|use ...      # manual PGO phases
```

`--pgo-train` trains on the test suite, the benchmarks and `tools/pgo_workload.py`, and refuses to build if no
profile was recorded. Measured on GCC 16 / x86-64 (interpreter only): LTO is a consistent 3-8% win; PGO on top
is mixed (1-4% better on loops, 6-7% worse on call-heavy code), so it is opt-in. Threaded dispatch
(`TINYPY_REGVM_DISPATCH_THREADED=1`) shares the single handler body but measured slower than the switch and is off
(see `perf.h`).

Diagnostics:

```text
TINYPY_JIT_STATS=1   print compile/entry/exit counters at VM shutdown
TINYPY_JIT_TRACE=1   explain every compile decision and dump the compiled register bytecode
TINYPY_JIT_TRACE_LIR=1  with TINYPY_JIT_TRACE, also dump each region's allocated LIR (stdout)
TINYPY_REGVM_DUMP=1  dump every function's register bytecode when it is lowered
TINYPY_REGVM_OPSTATS=1  count dispatched register instructions and pairs (forces interpretation)
```

Tests: `tests/jit/*.py` (run with the JIT build) and the RegVM -> MIR frontend test:

```powershell
bun run build/tinypy.build.ts --release --compiler mingw --allocator mimalloc --jit on --mir-test
.\build-mimalloc-jit\release-mingw-x64\bin\tinypy-mir-test.exe
```

Not done yet (in priority order):

1. Float `//` / `%` showed no measurable gain over the existing native helper path; profile the
   LIR path before deciding whether to tune it further or prefer the helper path.
2. Inlining: attribute additions (shape transitions), tuple building, native functions other than
   `len`/`abs`/`min`/`max`/`range`, nested loops inside callees (deliberately left to the callee's
   compiled regions), and checks after heap writes inside nested inlined frames. Calls that are not
   inlined still initialize a rooted register window and Python frame.
3. Native fast paths for the remaining helper-driven opcodes (`DICT_ADD`, string iteration and
   generic binary operators); they no longer side-exit, but still pay a call.
4. Extend partial escape analysis to more escape opcodes and dynamic-index list stores; scalar
   replacement still excludes field additions/deletions and virtual-to-virtual references.
   A nested virtual object is materialized before it is stored into another object's scalar slots.
5. Wiring the MIR path (`reg_frontend.c` -> optimizer -> `backend.c` -> `regalloc.c`) to SLJIT emission. The
   RegVM -> MIR frontend (`include/tinypy/jit/reg_frontend.h`) is built and tested but not used for code
   generation: `JitState.locals` represents all RegVM registers and `bytecode_ip` values are RegVM PCs.
6. Functions with `try` regions or suspension points (generators, coroutines, async generators) and
   module/exec code run in the register interpreter but are never JIT-compiled (`RegCode::no_jit`):
   the native CFG and escape analyses do not model exception edges or suspension yet.
7. Extend copy propagation beyond single-use temporary copies and numeric islands; call windows still
   contain MOVE chains that cross helper boundaries.
8. Numeric regions: inner loops are members only as a whole (no holes inside them) and only in
   loop regions; string iteration does not head loop regions; raw carrying is limited by
   register pressure; loop-invariant int-to-float conversions inside inner loops are not hoisted.

## Optimization round 9 (2026-12-06): nested regions, inlined loops with writes, builtins

- **Nested loop regions.** A loop region now keeps its inner loops (`while` or `for` over
  range/list/tuple) as members when the inner loop's whole span is numeric. Each inner header is a
  loop header of its own: registers its loop writes are carried through phis there (raw words
  included), the other values flow through unchanged, every inner backedge writes what the header
  does not hold the same way and polls the fuel, and values that conflict around the inner loop are
  retried in memory. Profiled inner headers stay entries: a side entry loads (with checks) what the
  inner loop reads before writing, so the interpreter can enter a long inner loop directly.
  Inner blocks weigh more for the allocator. Regions that are not loops still stop before loops.
- **Int-to-float views in registers.** `JIT_OP_I64_TO_F64`/`JIT_LIR_I64_TO_F64` convert an int held
  in a machine register for float operations, instead of writing it back and reloading it with a
  check. SLJIT's x86 `CVTSI2SD` now clears its destination first: the instruction only writes the
  low lane, and the false dependency on the register's previous value serialized whole loops
  (`float_nest`: -24%). This is a local patch in `lib/sljit`.
- **Compare-branch fusion.** A region compare whose only use is the branch right after it jumps on
  the condition directly (inverted when the taken block is the fall-through) instead of
  materializing 0/1 first.
- **`is` / `is not`.** Native everywhere: `emit_identity()` mirrors `py_isidentical()` (types first,
  singletons, payload words, floats by value, heap pointers; strings that are not both heap
  objects take the helper). The inliner folds statically known cases and tests `x is None` by type.
- **Builtins.** `min`/`max` are C functions now (`min(*args, key=None)`, CPython's tie and NaN
  behavior) instead of Python code with lambdas. Inlined callees expand `len` (exact list/tuple),
  `abs` (int with `INT64_MIN` check, float), `min`/`max` of two numbers (mixed operands keep their
  type) and `range` (a symbolic object, only ever iterated). Builtins are identified by their C
  function and guarded by the builtins namespace version. Operands of unknown numeric type split
  the expansion into an int and a float path.
- **`for` loops in inlined callees.** Range, list and tuple iterators are symbolic, updated in place;
  `GET_ITER` of an unknown sequence splits into list and tuple paths. Loops whose interpreter
  profile shows long trips (more than 16 per entry, or hot within one entry) are not inlined: the
  callee's compiled region runs them better than expanded code. Only one loop level is inlined.
- **Heap writes inside inlined loops.** Entering a loop that writes the heap performs the pending
  writes and switches the expansion to immediate writes; from then on every failed check (and the
  iteration cap of a loop without pending writes) goes to an out-of-line resume stub. The stub
  stores the callee's registers where the call would have built its frame, plus the raw state of
  ranges and iterators, and `tinyjit_resume_inlined()` builds the frame (materializing the
  iterators), runs the callee from that PC in the interpreter and delivers its result or exception
  as the call's. Dead temporaries naming an iterator are dropped; temporaries are never carried
  around inlined loops.
- **Module globals read by inlined code.** Reads no longer bake the module namespace version: a
  per-caller cell holds the slot of each global (and the version at which a builtin's name was
  absent), and failed calls refresh the cells. Before, any new module global defined after a
  function was compiled (a common pattern in scripts) made every inlined global read fail forever,
  so the inlined body never ran.
- **Constant indices from the end** (`items[-1]`) in inlined list reads and writes.
- **`for k, v in d.items()` without pair tuples (regression fix).** The interpreter's `FOR_DICT`
  now hands key and value straight to the `UNPACK_SEQUENCE` that consumes the item (module code is
  never compiled, so `loop_4` ran this path), and the JIT's fused iterator/unpack helper also
  applies when the unpack is a native site (before, only helper sites qualified, so compiled
  functions allocated a tuple per item too). `loop_4`: 0.187 s -> 0.127 s (CPython 0.159 s);
  iterating 2M items: 70 ms -> 17-20 ms. Test: `tests/jit/dict_items_unpack.py`.

Register-bytecode preparation emits `FOR_UNPACK` for applicable Python `for`
loops before their first execution; the adaptive path still specializes dict
items and handles later iterator-type changes. `FOR_UNPACK` fuses iterator advancement with an
`UNPACK_SEQUENCE` of any supported arity, either adjacent or separated by up
to three `NOP`, `MOVE`, `LOAD_I16`, or `LOAD_CONST` instructions that do not
overwrite the item register. The intermediate instructions execute in order.
Candidates are marked during register-bytecode preparation, so ordinary
single-target loops do not repeatedly scan for them. Lists and tuples keep their direct
iterator paths; dict items can still avoid allocating a pair, and other iterator
types use the ordinary iterator and unpack helpers. `FOR_DICT_UNPACK` retains
its existing specialized adjacent path; non-adjacent dict items materialize
the tuple so intermediate moves can observe it. These operations lower through
an effectful MIR site; the JIT refuses fusion across side entries or escape
materialization, and tracing resumes at the first unexecuted instruction.
The intermediate instructions and unpack remain independently addressable.
Synthetic register-bytecode integration tests exercise these cases in the
interpreter and JIT, including aliasing, side entries and tracing.
Starred targets are not supported by the current `for` target parser.

Register-bytecode preparation also emits `LOAD_SUBSCR_OP` for supported
subscript/arithmetic patterns before their first execution. It keeps the
arithmetic/store fusion's priority and does not cross calls. Resetting adaptive
state restores these static fusions. `LOAD_SUBSCR_OP` fuses an adjacent binary arithmetic operation in the interpreter,
including division, shifts, bitwise operations, power and matrix multiplication.
The arithmetic instruction remains available for tracing and fallback. The JIT
can put the load and adjacent numeric operation or generic helper in the same
MIR island, including when the result is not immediately returned.
The interpreter also fuses one intervening `MOVE`, `LOAD_I16`, or `LOAD_CONST`
that does not overwrite the loaded value, executing it in its original order.
The active MIR path supports the same pattern for numeric constants; other
constants retain the separate JIT paths. Calls and other effects are not crossed.
For integer-profiled code, the JIT also combines a plain subscript load with
up to four following instructions when an intermediate arithmetic expression
prepares an operand for a final operation using the loaded value. The
intermediate arithmetic stays in MIR with its own guards and resume states;
side entries and escape materialization prevent the combination. This is a
JIT-only island, not a new interpreter superinstruction.
The tested nested and subscript `for` targets are rejected by the current
parser, so they cannot produce a non-adjacent iterator/unpack sequence.
`LOAD_ATTR_OP_IC` remains limited to its existing add/subtract/multiply cases.
Tests: `tests/jit/iter_unpack_fusion.py` and
`tests/jit/superinstruction_semantics.py`. The register-frontend C tests check
the emitted opcodes before execution and after resetting adaptive state.

In 21 alternating runs against the previous release builds, JIT medians were
119.756 -> 119.028 ms for `loop_4`, 29.419 -> 29.352 ms for `dict_iteration`,
8.633 -> 8.659 ms for `sequence_iteration`, 5.613 -> 5.592 ms for `tuple_index`,
and 6.785 -> 6.793 ms for `numeric_redundancy`. Interpreter-only medians were
139.854 -> 139.706, 63.160 -> 63.829, 62.891 -> 62.593, 36.515 -> 36.385,
and 63.958 -> 62.279 ms respectively. These measurements do not show a clear
speedup from static selection.

For the non-adjacent iterator change, 25 alternating interpreter-only runs
against the immediately preceding build gave medians of 140.715 -> 141.019 ms
for `loop_4`, 62.080 -> 63.292 ms for `dict_iteration`, and 62.691 -> 62.684 ms
for `sequence_iteration`. These workloads do not contain the new pattern and
the results do not demonstrate a speedup.

In 15 alternating runs against the immediately preceding release build, median
times were 121.146 -> 122.836 ms for `loop_4`, 29.931 -> 29.745 ms for
`dict_iteration`, 8.782 -> 8.786 ms for `sequence_iteration`, and 6.831 ->
7.006 ms for `numeric_redundancy`. These short measurements show no clear
speedup from the nested-arithmetic island.

In 41 alternating runs of a synthetic loop with `items[0] + 12345`, release
JIT medians were 1.831 -> 1.866 ms and interpreter-only medians were
12.761 -> 12.897 ms versus the immediately preceding builds. The JIT formed a
loop region with a separate subscript effect island rather than the new
straight-line three-instruction island; this measurement shows no clear speedup.

In 31 alternating release runs against an executable from before the previous
JIT pipeline change, median times were 119.837 -> 119.677 ms for `loop_4`,
30.366 -> 29.413 ms for `dict_iteration`, and 8.728 -> 8.778 ms for
`sequence_iteration`. This baseline includes the intervening pipeline change,
so it does not isolate these fusions; small differences may be noise.

Cached method calls can fuse an immediately following call; cached global/nonlocal calls fuse
the adjacent nil receiver and call. Argument preparation is never moved across the lookup.
Immediate add/subtract/multiply can fuse a subsequent attribute/subscript store, list append or
dict add, including the receiver move before an attribute store. Attribute and subscript truth
branches lower to a multi-block MIR region with an effectful truth test and explicit branch.
Original instructions remain addressable for side entries and fallback. These are deliberately
limited patterns, not general fusion across intervening argument evaluation.
Preliminary interpreter-only measurements showed a slowdown on a synthetic mixed workload;
these fusions should not be assumed to improve performance without further profiling.

New tests: `tests/jit/inline_builtins_loops.py`, `tests/jit/nested_regions.py`; new benchmarks:
`benchmarks/nested_loops.py`, `benchmarks/inline_builtins.py`. Validation: all 164 Python scripts
except `922_py_compile.py` pass with the release JIT, the debug JIT and the release RegVM without
JIT.

Workload medians, 5 runs (round 8 = previous section's build, same machine, CPython 3.15):

| Benchmark | Round 8 (s) | Round 9 (s) | Change | CPython (s) |
| --- | ---: | ---: | ---: | ---: |
| inline_builtins | 0.1683 | 0.0054 | -97% | 0.0384 |
| sequence_iteration | 0.0142 | 0.0085 | -40% | 0.0717 |
| float_branches | 0.0043 | 0.0034 | -20% | 0.0737 |
| simple | 0.0222 | 0.0196 | -12% | 0.0990 |
| nested_loops | 0.0068 | 0.0063 | -8% | 0.1144 |

The other benchmarks stayed within run-to-run noise of round 8 (rechecked with 11 runs: sum,
loop_4, leaf_calls, primes, fib).

## Follow-up measurement (2026-12-08): dictionary iteration and float div/mod

Compared clean `HEAD` (`6866cd0`) with the working tree using release MinGW + mimalloc + JIT builds.
The benchmark runner rotated engine order and used 21 repetitions with workload timing:

| Benchmark | HEAD (s) | Working tree (s) | Change |
| --- | ---: | ---: | ---: |
| dict_iteration | 0.042633 | 0.029654 | -30.4% |
| float_divmod | 0.041482 | 0.041737 | +0.6% |

`dict_iteration.py` warms and measures JIT-compiled key, value and fused `.items()` loops. The
float result is within run-to-run noise and does not show a material gain. In the 38-workload
suite (7 repetitions), `loop_4` had the largest nominal decrease (-7.9%), but it is a module-level
loop rather than the new JIT path; a 21-run focused check reduced that difference to -3.4%, so it
is not attributed to this change.

## Follow-up: `loop_4` global forwarding

The register lowering can reuse the value stored by a global assignment for consecutive reads of
the same name on the same line, provided the reads are not jump targets. This removes a global
load from the `{k: k for k in ...}` construction in `loop_4`; it does not change the benchmark.
Further forwarding across a line boundary is avoided because tracing can rebind globals.
`tests/jit/global_forwarding.py` covers repeated reads, branching and rebinding.

On Windows, release MinGW + mimalloc + JIT, 21 serial process-wall measurements with rotating
engine order gave the following medians (including startup):

| Benchmark | Before (ms) | After (ms) | CPython 3.15.2 (ms) |
| --- | ---: | ---: | ---: |
| loop_4 | 124.820 | 123.605 | 158.794 |
| comprehension_build | 43.244 | 42.748 | 48.207 |
| dict_1 | 149.241 | 149.831 | 308.713 |

The 1.0% nominal `loop_4` improvement is small relative to run-to-run variation; it is not
evidence of a substantial speedup. Separately timed phases identified dictionary construction as
the main cost, while iteration was faster than CPython in this setup.

## Follow-up: bounded large-dictionary growth

Dense dictionaries with an index capacity between 2^18 and 2^21 now try reserving one extra
growth step when rebuilding. If that optional allocation fails, they use the normal capacity;
dictionaries with deleted entries retain the normal policy. The extra index allocation is capped
at 16 MiB over the normal next capacity. It does not estimate iterable lengths or alter the
dictionary's insertion semantics. `tests/083_dict_stress.py` exercises growth and deletion;
`examples/test_allocators.c` forces the speculative allocation to fail and checks later growth.

An instrumented `loop_4` run showed 18 index rebuilds before this change. The new growth sequence
needs 16 for two million distinct keys. On Windows, release MinGW + mimalloc + JIT, 21 serial
process-wall measurements with rotating engine order gave these medians (including startup):

| Benchmark | Before (ms) | After (ms) | CPython 3.15.2 (ms) |
| --- | ---: | ---: | ---: |
| loop_4 | 125.523 | 120.583 | 159.895 |
| dict_0 | 113.289 | 114.607 | 214.945 |
| dict_1 | 149.804 | 150.197 | 316.616 |
| comprehension_build | 44.896 | 44.438 | 49.209 |

`loop_4` was nominally 3.9% faster; differences of this size are sensitive to machine noise.
For a separate two-million-entry comprehension, seven alternating process runs sampled at 1 ms
intervals gave median peak working sets of 281.4 MiB before and 283.4 MiB after. The reserved
index capacity and the process working-set peak are different measures.

## Optimization round 8 (2026-12-06): region holes, list loops, raw carrying, richer inlining

- **Holes and side entries.** A region now covers the member PCs of a range. Non-numeric code
  inside it (a call, a `return`, an attribute access) is a hole emitted as ordinary native code:
  the region exits into it with its pending writes performed, and control coming back enters
  through a side entry block that reloads the loop's checked registers (only for side entries
  inside the loop; later ones load values on demand). Holes never contain loop headers, member
  runs between two holes that do no numeric work become holes, and a region with holes that
  carries no value around its loop is rebuilt without holes, since islands do the same work.
  When side entries can reach the loop header, every checked register gets a header phi.
- **List and tuple loops.** `FOR_LIST`/`FOR_TUPLE` head loop regions; the exact iterators advance
  in place with R0/R1 only and reload the list's data and length on every step, so bodies that
  resize the list stay correct. Other iterator types resume the interpreter.
- **Raw carrying.** Locals that the loop writes before reading them in every iteration (with one
  numeric type) travel around the loop as their first two raw `py_TValue` words: the preheader
  loads them unchecked, the backedge passes the new header word and payload, and exits write the
  words back. The loop no longer writes them on every backedge, and a loop that does not run
  restores the original value exactly (the third word is never touched). Checks are hoisted only
  for registers read before written *inside* the loop, so a value read only after the loop (even
  an unbound one) never fails the loop's entry. Raw carrying is limited by register pressure.
- **Negation in regions.** `NEG` records its operand type while the function is cold; regions keep
  negations with a canonical `__neg__` native, guarded by `type_version` like `emit_neg()`.
- **Inlining.** Heap writes (list items and existing instance slots) are checked where they occur
  and performed when the inlined body returns, so checks may follow them; reads of a written
  location see the pending value and reads that might alias one reject the callee. Calls inside
  the body are expanded in place, two levels deep and never recursively: methods resolved through
  the class (guarded by `type_version` and an instance shape that does not shadow them) and
  functions read from the module (`LOAD_GLOBAL`/`LOAD_NONLOCAL` through the site's cache, with the
  frame's function checked to have no closure and the caller's module). `while` loops keep the
  registers they write in fixed locations; the backedge checks their representation and moves the
  new values in parallel, and a loop longer than 65536 iterations falls back to the original call.
  Loops may not write the heap.
- **Bug found on the way.** Spill code inserted around phi copies inherited their missing source
  PC, which made region emission fail (and the function fall back to the interpreter) whenever a
  phi value was spilled.

New tests: `tests/jit/inline_calls_loops.py`; `tests/jit/numeric_regions.py` gained list/tuple loops,
returns and calls inside loops, raw-carried and unbound locals, list resizing and negation.
Validation: all 163 Python scripts except `922_py_compile.py` pass with the release JIT, the debug JIT
and the release RegVM without JIT; the RegVM-to-MIR C test passes.

Workload medians, 5 runs (round 7 = previous section's build, same machine, CPython 3.15):

| Benchmark | Round 7 (s) | Round 8 (s) | Change | CPython (s) |
| --- | ---: | ---: | ---: | ---: |
| negation_float | 0.0114 | 0.0043 | -63% | 0.1022 |
| negation_int | 0.0072 | 0.0044 | -39% | 0.0752 |
| sequence_iteration | 0.0192 | 0.0144 | -25% | 0.0718 |
| primes | 0.616 | 0.605 | -2% | 1.284 |

Process wall times of the other benchmarks stayed within run-to-run noise of round 7.

## Optimization round 7 (2026-12-05): method inlining, deferred writes, numeric regions

- **Method inlining with fields, floats and larger bodies.** The pure-leaf inliner became a
  symbolic walker over the callee's forward paths that runs twice: a dry run validates the body and
  sizes its scratch area, then the same walk emits code. Values live in R2-R7/FR2-FR5 and a 512-byte
  native-frame scratch area; field and list reads are 16-byte copies there. Field reads use the
  callee's own attribute cache, or, when that site has not run yet, a slot derived from the object's
  proven shape or from the caller's `LOAD_METHOD` receiver feedback. Either way the plan is checked
  against the current class state with `reg_attr_cache_fill`'s rules and guarded by type, shape,
  `type_version` and the nil slot at run time; repeated reads of a field are reused. Every failed
  speculation runs the original call, which is only correct before any effect: a path may write
  the heap (one exact-list store, as in `Sieve.step1`) only after its last fallible operation, and
  the dry run rejects anything else. Negative list indices, stale method tables, other types and
  overflow all take the original call. Truthiness facts fold repeated tests of the same value, so
  `a and (b or c)` does not multiply paths.
- **Deferred register writes.** Island results stay in SSA values; a write is emitted only when the
  interpreter could observe the register after the island (named locals, canonical stack slots, and
  temporaries that are read again before the end of their block, as register bytecode keeps them
  block-local) and a write superseded inside the island is dropped. Each guard carries a MIR/LIR
  resume state listing the pending writes visible at its PC; its exit stub writes them before
  resuming the interpreter. Resume-state values interfere with the guarded instruction's result in
  the register allocator, because a guard such as an overflow check fires after the result was
  written. Raising operations (division, modulo, shifts) stay alive even when their result is dead.
- **Numeric regions across branches and loops.** A region is a contiguous single-entry range built as
  one multi-block MIR function: forward compare-branches, truthiness branches on numeric values,
  jumps, and the backedge of a loop headed by its first PC (`FOR_ITER`/`FOR_RANGE` over a range
  iterator, or a `while` compare). Register values flow between blocks as SSA values with phis at
  joins; a join that cannot keep a value has its predecessors perform the pending write on the
  edge. A loop region checks the registers that its body reads before writing, and that keep one
  numeric type, once in a preheader and carries them around the loop in machine registers; the
  backedge polls the fuel through a resume state. Int and float operations mix in one region (an
  int read by a float operation is converted through its register). `CMP_BRANCH` now records operand
  type pairs while the function is cold, so regions only keep compare-branches the profile saw as
  numeric. Unsupported instructions end the region (it is retried shorter); a region that cannot be
  built falls back to an ordinary island. Region interiors are never native entries.
- **Test fix found on the way.** `tests/jit/comprehension_native.py` violated TinyPy's rule that
  `__eq__` requires `__ne__` and failed at HEAD; its key classes now define `__ne__`.

New tests: `tests/jit/inline_methods.py` (fields, floats, the final store, shape/type/method/property
changes, deleted fields, bounds, GC), `tests/jit/deferred_writes.py` (guards failing in the middle of
islands) and `tests/jit/numeric_regions.py` (loop-carried values, polling exits, phis, `break`/
`continue`, int-to-float transitions, overflow, division by zero, NaN, nested loops). All three also
pass on CPython.

Validation: all 162 Python scripts except `922_py_compile.py` (needs `main.exe` on PATH) pass with the
release JIT, the debug JIT and the release RegVM without JIT; the RegVM-to-MIR C test passes.

Workload medians, 5 runs, Windows x64, GCC 16.2.0, release + mimalloc + JIT, CPython 3.15:

| Benchmark | Before (s) | After (s) | Change | CPython (s) |
| --- | ---: | ---: | ---: | ---: |
| primes | 0.983 | 0.657 | -33% | 1.377 |
| float_arithmetic | 0.0158 | 0.0055 | -65% | 0.0894 |
| float_branches | 0.0073 | 0.0047 | -36% | 0.0753 |
| numeric_redundancy | 0.0084 | 0.0068 | -19% | 0.1664 |

Process wall times of the other 32 benchmarks stayed within run-to-run noise.

## Cheaper interpreted calls (2026-12-05)

- **Reuse argument windows.** Lowering records calls whose argument window sits
  above all remaining live temporaries. On a simple-call cache hit the register
  interpreter lends this storage to the callee, avoiding a second argument copy.
  Locals, canonical stack slots and live operands stay below the borrowed window.
  A smaller callee also clears the caller's dead tail: restoring the caller's
  register count after a collection must not expose stale GC roots. Native callers
  retain their separate window because their spill and escape homes require a
  different liveness proof.
- **Trivial returns.** Functions consisting only of a return of an argument or a
  literal can complete directly from the call cache. Arity, recursion/value-stack
  limits, tracing and watchdogs retain the ordinary path when required; CALL's GC
  safepoint still runs. The return descriptor belongs to the live callee's RegCode,
  so an IC outliving a discarded function cannot reuse its old instruction when
  allocator addresses are recycled. The existing JIT inlining cache variant is
  preserved.
- **Smaller entry setup.** `reg_run` reads constants, names, nested declarations
  and closure metadata in the handlers that need them instead of loading all
  those tables on every function entry. Specialized calls no longer compute a
  profiling identity when profiling is disabled.

`tests/266_call_windows.py` covers nested argument evaluation, GC across differently
sized windows, bound/unbound methods, exceptions, recursion limits, class bodies
and function replacement through exec/GC. `tests_c/call_trace_smoke.c` links against
the real runtime and enables tracing after warming the return caches, checking
frame push/pop and line events. It must be built with assertions enabled.

Validation: all 138 Python scripts pass with release without JIT, release JIT and
debug JIT; the C tracing smoke test and RegVM-to-MIR test also pass. The new Python
regression script also passes on CPython.

Measured on Windows x64, MinGW GCC 16.2, release (without LTO/PGO), five serial
runs with alternating engine order across 29 benchmarks. Timings use the workload's
printed timer when available and process wall time otherwise. Without JIT the
geometric mean time falls 3.3%; the two empty-call benchmarks benefit most:

| Benchmark, interpreter only | Before | After | Time change |
| --- | ---: | ---: | ---: |
| function_0 | 736.6 ms | 450.0 ms | -38.9% |
| function_1 | 886.9 ms | 584.6 ms | -34.1% |
| vec | 1494.3 ms | 1438.6 ms | -3.7% |
| primes | 1441.0 ms | 1366.7 ms | -5.2% |

The other results are mixed, mostly within a few percent. With JIT enabled the
aggregate is effectively unchanged (+0.2% time); many small calls are already
inlined there. Raw samples and executable hashes are in the local artifact
`tmp/perf/call-sequence/validated-benchmarks.json`. A prototype that switched
frames inside one dispatch activation was measured and discarded because it
slowed the call benchmarks.

## Cheaper interpreter handlers (2026-12-05)

Guided by a sampling profiler (RIP samples symbolized with `addr2line`, inlined frames
included) on a `--relwithdebinfo` build with frame pointers:

- **Iterators step in place.** `FOR_RANGE`, `FOR_LIST` and `FOR_TUPLE` advance the iterator
  inline and write the item straight into its register. Before, each step called an
  out-of-line `*__iternext` that went through the thread-local `py_retval()`: 55% of
  `sequence_iteration`.
- **Integer `%`, `//` and numeric `/`** have their own handlers (`tinypy_int_mod`/`tinypy_int_floordiv`,
  one hardware division plus a sign fix-up, are now inline and shared with the C-API).
  `cpy312__int_mod` alone was 28% of `simple`. `INT64_MIN // -1` keeps its old wrapped result
  instead of trapping.
- **Builtin subscripts.** `LOAD_SUBSCR`, `STORE_SUBSCR` and `DELETE_SUBSCR` on exact lists,
  tuples and dicts run inline while the canonical C methods are installed. The check is a
  per-VM bit set revalidated when `type_version` moves, so monkeypatched methods take the
  generic path at once. The JIT's helpers for these opcodes share the same code.
- **Global caches** identify the module by the address of its inline `NameDict` instead of
  re-validating the object on every access; attribute and method caches no longer look up
  the receiver's `py_TypeInfo` (attribute hooks are rejected at fill time and bump
  `type_version` when installed).
- **Frame push/pop** are inline; popping a C-stack frame without a try region does not call
  `Frame__delete`. Calls reuse the callee's lowered register count directly.

Bug fixed on the way: `Class.method(...)` looked the name up only in the metaclass, so
`dict.__getitem__(d, k)` bound `type.__getitem__` (meant for `dict[int]`) and returned the
class, and the method cache could keep that result for any class. Classes now resolve
through their own MRO first, as `py_getattr()` does, and class receivers are not cached by
type (`tests/265_builtin_subscripts.py`, which also covers the subscript fast paths).

Tight native loops are sensitive to where their frame's registers fall in memory: a
`py_TValue` is 24 bytes, so which registers straddle cache lines depends on the frame's
position on the value stack. Adding 16 bytes to `VM` before the stack made
`numeric_redundancy` 12% slower with identical native code; the new fields therefore sit
after the stack. Some ±5% differences between builds (for example `float_arithmetic` with
JIT, whose islands are unchanged) come from this effect rather than from code changes.

Median wall time of 7 runs, all 34 benchmarks: release without JIT geomean -11.3% against the
previous round and -17.0% against commit `a854de7` (`tuple_index` -32%, `list_sroa` -29%,
`escape_partial` -24%, `dict_1` -23%, `sort` -22%, `simple` -20%, `function_1` -19%,
`sequence_iteration` -16%); release JIT geomean -1.0% against the previous round
(`dict_1` -24%, whose native code uses the shared dict helpers) and -6.6% against
`a854de7`. All 137 scripts pass with release JIT, debug JIT and release without JIT, and the
RegVM-to-MIR test passes. One full-suite run timed out `980_thread.py` once under parallel
load; it did not reproduce in three further suites and 58 parallel runs of that test
(with this build and with `a854de7`).

## Fewer dispatched instructions (2026-12-04)

`TINYPY_REGVM_OPSTATS=1` prints, at VM shutdown, how many register instructions were
dispatched, per opcode (as quickened) and per consecutive pair. It counts in the
interpreter's slow mode, so it is free when disabled and runs everything interpreted.
Before this round `MOVE` was 22-43% of the dispatches of call-heavy benchmarks, `NOP` 6-25%
and the `JUMP` back to a loop header 12-16% of tight loops. The lowering and peepholes now:

- **Build call and literal windows in place.** When the stack already holds the window's
  values in consecutive temporaries (or the missing registers are free), `CALL`, `BUILD_*`
  and `STORE_ATTR` use them directly instead of copying every operand. `f(1, 2, 3)` went
  from 11 to 6 instructions.
- **Reuse dead operand registers.** In-place instructions (`LOAD_ATTR`, `LOAD_METHOD`,
  `FORMAT_STRING`, `AWAIT`, `BUILD_IMAG`) and binary/unary results take over an operand
  temporary that is no longer on the stack, so `obj.m(x)` and `f(n - 1)` need no copies.
- **Pop branch conditions before materializing** the stack for `POP_JUMP_IF_*`: the condition
  no longer gets copied into its canonical slot before every `if`.
- **Forward `STORE_GLOBAL x; LOAD_GLOBAL x`** (module-level loops keep their variables global).
- **Invert loop branches:** `if c goto T; goto L` becomes `if !c goto L; goto T`, so a loop whose
  body ends in an `if` that leaves it branches back to the header directly. Only the branch
  sense flips (never the comparison), preserving NaN behavior.
- **Compact `NOP`s** left by the peepholes, remapping branches, handlers and fused
  compare-branch payloads.
- **Run the loop variable's `MOVE` inside `FOR_ITER`** in the interpreter (the bytecode, and so
  native code, still contains it).

The conservative "later use" scan of the peepholes now decodes ABx/AsBx operands; it used to
treat branch offsets and pool indices as registers, which silently blocked folds such as
`num < 0` -> `CMP_I8_BRANCH` whenever an offset equalled a temporary's number.

Dispatched instructions over the 34 benchmarks: 3.75 G -> 2.61 G (-30%); for example
`function_1` -44%, `function_0` -39%, `float_branches` -38%, `fib` -30% (its body is now 20
instructions instead of 35, with no `MOVE` or `NOP`). Median wall time of 7 runs against the
previous step: release without JIT geomean -7.7% (`function_0` -29%, `loop_0_if` -26%,
`loop_3` -25%, `fib` -21%, `function_1` -19%, `inline_*` -13%); release JIT geomean -6.2%
against commit `a854de7` (`function_0` -38%, `loop_0_if` -27%, `function_1` -24%, `loop_1`
-24%, `loop_3` -21%). Benchmarks dominated by expensive handlers gain little even with far
fewer dispatches (`sequence_iteration` -25% instructions, unchanged time), which points at
handler costs (iterator steps, generic arithmetic) as the next interpreter target.
`tests/264_register_lowering.py` covers the new shapes; all 136 scripts pass with release
JIT, debug JIT and release without JIT, and the RegVM-to-MIR test passes.

## Single interpreter: the register VM runs everything (2026-12-04)

The stack interpreter (`ceval.c`) is gone. The compiler still emits stack bytecode (it is
the serialized `.pyc` format and the lowering input), but the only engine executing it is
the register VM: every Python function, generator, coroutine, async generator, module body,
class body and `exec`/`eval` frame is lowered to register bytecode and run by `reg_run()`.
The `--interpreter` build option and `TINYPY_ENABLE_REGVM` were removed, as were the frames the
stack interpreter used for its in-loop calls (`FrameStack`, `Frame__new_stack`, `RES_CALL`,
the `opcall` argument of `VM__vectorcall`).

- **Exceptions.** `RBC_BEGIN_TRY sBx` pushes a frame entry whose handler is a register pc
  (`FrameExcInfo` is now `{handler, exc}`). The lowering materializes the operand stack at
  `BEGIN_TRY`, so a handler always finds the canonical stack below the try depth in place.
  A failing instruction records the traceback and jumps to the innermost active handler;
  without one it unwinds the frame as before (a tail call, so the shared unwinding block
  stays off code that never handles exceptions). Definite-assignment analysis stays precise
  across handlers unless the function deletes a local.
- **Suspension.** Generator frames keep their whole register window across suspensions.
  `RegResume` carries the sent value, the resume pc and whether to throw: `YIELD` resumes at
  the next pc, `AWAIT` (also `yield from`) re-enters itself so `send`/`throw`/`close` reach
  the delegate, and a throw into a frame suspended at a `YIELD` raises at that line. This
  completes `async def`, `await`, `async for` and `async with` (compiler and object model
  from the previous step), now executed by the register VM.
- **Module, class-body and exec frames** keep their namespace in `frame->locals` and their
  registers at `frame->p0`; their lowered code is cached in `CodeObject::exec_regcode`. New
  opcodes cover names (`LOAD/STORE/DELETE_NAME`, `LOAD_CLASS_GLOBAL`), classes, imports,
  `with`, sets, `*args`/`**kwargs` calls and the REPL echo.
- **Tracing and the watchdog** (line profiler, debugger, `watchdog_begin`) are checked per
  instruction only in slow mode: tracing drops the loop's pc limit to 0, so the fast path
  keeps its single bounds check. Tracing enabled by a call takes effect when it returns.
- **Register budget.** Literals larger than 64 items are built in chunks (`[container, NULL]`
  plus the comprehension add opcodes; tuples concatenate chunks), and dead temporaries are
  reused at every instruction boundary, so long module bodies and data literals fit the
  8-bit register space. Code that still cannot be lowered raises `RuntimeError` pointing at
  the offending line instead of falling back.

Bugs found and fixed on the way (each with a regression test): a `try`/`except` in a class
body that caught an exception from a callee cleared the class being defined and crashed the
next class attribute store (`tests/281_exception_handlers.py`); calls expanding more than 64
arguments through `*args`/`**kwargs` overflowed `VM::vectorcall_buffer`
(`tests/442_star_call_large.py`); the line profiler crashed on line events of frames entered
before profiling started (`tests/911_line_tracing.py`).

New tests: `281_exception_handlers`, `263_large_code`, `442_star_call_large`,
`511_generator_frames`, `530_async_await`, `531_async_generators`, `532_async_statements`,
`672_exec_frames` and `911_line_tracing`; all except the TinyPy-specific `911` also pass on
CPython. All 135 scripts pass with release JIT, debug JIT and release without JIT; the
RegVM-to-MIR test passes. The watchdog was checked with a `-DTINYPY_ENABLE_WATCHDOG=1` build.

Performance against the previous commit (`a854de7`), Windows x64, MinGW, mimalloc, all 34
benchmarks, median wall time of 7 runs including startup: release JIT geomean -0.2%, release
without JIT geomean +0.6%. Startup is unchanged (~7 ms). Re-measured outliers: with JIT,
`fib` +4% and `list_sroa` +6% (15 runs, workload time) with identical JIT statistics; `fib`
runs entirely in native scalar-recursion code, now 22 bytes smaller because temporaries use
lower register numbers, so this is attributed to code placement. Without JIT, `simple` is
consistently ~7% slower and `float_arithmetic` ~6% faster; the register bytecode of `simple`
is identical before and after, so this too is attributed to the layout of the larger
dispatch switch. Functions with handlers or suspension did not run in the register VM
before, so they gain its quickening and inline caches but stay interpreted (item 6 above).

## Vector/operator calls and numeric factories (2026-12-03)

Baseline: `e520696`, saved as `tmp/perf/optimization-vec/before.exe`. The original `vec.py`
is unchanged. Its ten million additions already used native coordinate arithmetic, but each
addition still entered a Python method and constructed a result; the loop allocates twenty
million objects in total.

- **Direct compiled calls from C.** `py_call()` can use an optional internal JIT hook to enter
  an already compiled simple Python function. Operators and other C-dispatched callbacks now
  share the existing JIT-to-JIT call bridge. Arbitrary bodies retain a rooted register window,
  Python frame, exception propagation and interpreter resumption. Pending GC, tracing, watchdog,
  argument mismatch and stack/recursion limits retain the normal path. The shared routine is
  inlined into the JIT call helper to avoid an extra C activation on ordinary recursive calls.
- **Guarded numeric factories.** The JIT recognizes bounded straight-line functions taking two
  objects, reading numeric fields and returning a global class constructed from field sums or
  differences. A small C execution plan checks existing shape/type guards, computes exact
  int/float results and uses the existing guarded constructor, without preparing the method's
  Python frame. These are execution plans alongside the SLJIT body, not additional MIR passes.
  They support at most 16 field reads, eight independent additions/subtractions and eight
  constructor arguments. Closures, other instructions and arithmetic overflows use the original
  body. Every read/calculation is retained even when its result is dead. Guards run before any
  effects, including checks for live constructor rebinding and type-version changes.

Objects still allocate independently; no identities or allocations are merged. The public C-API
is retained. `TINYPY_JIT_STATS=1` reports `factory_returns`; a diagnostic run of `vec.py` completed
9,998,991 additions through this specialization, with the remaining calls taking the ordinary
paths for warmup and GC safepoints. This first stage did not eliminate the temporary operand;
the following optimization extends escape analysis across those factory operators.

Windows x64, MinGW release, mimalloc, RegVM and JIT, without LTO/PGO. Median workload times from
11 serial repetitions with rotating engine order:

| Engine | `vec.py` |
| --- | ---: |
| TinyPy before | 896.721 ms |
| TinyPy after | 743.558 ms |
| CPython 3.15.2 | 1378.251 ms |

That is 17.1% less time than the baseline and 1.85x CPython's speed. All 34 benchmarks completed
in the seven-repetition wall-time comparison; `vec` went from 914.454 to 748.193 ms. Short tests
remain sensitive to startup variation: a targeted recursion workload measured 0.593 ms before
and 0.619 ms after (the first bridge version took 0.883 ms, before restoring C inlining).
Raw local samples and hashes are in the ignored `tools/perf-results/2026-12-03-vec-final-inline.json`,
`2026-12-03-vec-all-final.json`, `2026-12-03-vec-recursion.json` and
`2026-12-03-vec-check-final.json` artifacts.

`tests/jit/numeric_factories.py` covers independent objects, mixed int/float fields, signed zero,
nonfinite values, overflow, custom arithmetic, missing/dead field reads, changed shapes, constructor
rebinding, initializer replacement, properties, reflected dispatch, exceptions, frame inspection,
closures, recursion limits and GC callbacks changing the initializer. It passes on the baseline
and CPython. All 125 regression scripts pass with release JIT, debug JIT, release RegVM without
JIT, the release stack interpreter and release JIT with full LTO and PGO. PGO training completed
all 160 scripts and recorded 100 profile files.

## Scalar replacement across factory operators (2026-12-03)

Baseline: `b6c5195`, saved as `tmp/perf/optimization-vec-escape/before.exe`. The original
`benchmarks/vec.py` is unchanged. Escape analysis now recognizes `ADD`/`SUB` uses whose live
Python method has an already compiled numeric-factory plan. The temporary operand's fields
stay in the rooted scalar save area and feed that plan directly; the result remains a fresh
real object. This connects the existing factory analysis and SROA, without adding a MIR pass.

- Left/right operands, two aliases of one object, branch joins, field mutation and later
  partial escapes retain the runtime alias masks. If two distinct candidates would require
  incompatible uses at one PC, analysis conservatively retains a real allocation.
- Virtual field reads match names, not just cached shape-slot indices: another instance may
  have acquired the same fields in a different order. Real inputs retain exact shape checks.
- The helper resolves the live operator and plan on every use. Method/type changes, constructor
  rebinding, tracing, GC, nonnumeric fields and overflow materialize aliases before executing
  the original opcode exactly once. No borrowed callee/code pointer survives a callback.
  Both generic and subsequently quickened numeric opcodes preserve the operator's identity.
- Elided object-constructor calls now retain pending-GC, tracing/watchdog and stack/recursion
  guards before changing saved fields. The factory guard also reserves the operand-stack slots
  omitted by fusion. Results and any materialized operands retain independent identities.

`TINYPY_JIT_STATS=1` now reports `virtual_factory_returns` in addition to `factory_returns`.
This counts successful uses of a virtual operand, whereas `virtual_allocations` counts static
allocation sites; neither is a direct count of allocations saved. Periodic exits can still
materialize an operand after its factory use. A diagnostic `vec.py` run recorded 9,997,489
virtual factory returns, one virtual allocation site and 2,001 materializations.

Windows x64, MinGW, mimalloc and RegVM/JIT. Median workload times from 11 serial repetitions
with rotating engine order:

| Engine | `vec.py` |
| --- | ---: |
| TinyPy before, release without LTO/PGO | 729.442 ms |
| TinyPy after, release without LTO/PGO | 546.464 ms |
| TinyPy after, release with full LTO/PGO | 437.085 ms |
| CPython 3.15.2 | 1400.278 ms |

The equivalent release configuration takes 25.1% less time and runs 2.56x as fast as CPython;
the new full-LTO/PGO build runs 3.20x as fast as CPython. No old PGO binary is used in this
comparison. All 34 benchmarks completed the seven-repetition wall-time comparison. An initial
`primes` slowdown did not reproduce in the targeted nine-repetition workload check
(1032.795 -> 1014.516 ms). Raw samples, binary hashes and environment metadata are in the ignored
`tools/perf-results/2026-12-03-vec-escape-final.json`, `2026-12-03-vec-escape-suite.json` and
`2026-12-03-vec-escape-check.json` local artifacts.

`tests/jit/virtual_factories.py` exercises both operand positions, aliases and branch joins,
long accumulation loops, partial escape, field/shape changes, arithmetic fallbacks, signed zero,
overflow, exceptions, frame inspection, method/constructor changes, reflected dispatch,
subsequent numeric quickening and GC callbacks changing the constructor. The new script also
passes on CPython. All 126 regression scripts pass in release JIT, debug JIT, release RegVM
without JIT, the release stack interpreter and release JIT with full LTO/PGO. PGO training
completed 161 scripts and recorded
100 profile files. Validation here is on Windows x64 with MinGW.

## Full-collection GC throughput (2026-12-03)

Baseline: `ff36f99`, saved as `tmp/perf/optimization-gc-live/before.exe` before changing sources.
The original `benchmarks/gc_live_heap.py` is unchanged. Its 40 explicit `gc.collect()` calls
perform full collections, so optimizing nursery policy alone would not address its dominant cost.
A diagnostic run spent 211 ms collecting versus 32 ms creating strings, bytes and records.

- **Skip redundant mark clearing.** A completed full sweep already clears all survivor marks,
  and new objects start unmarked. `ManagedHeap::marks_dirty` records when a marking pass has
  left marks behind; full marking clears them only when needed. Minor sweeps keep this flag set
  because old objects retain marks. Root tracing and reclamation still run on every full collection.
- **Trace list-held Python instances immediately.** The marker scans their shaped fields while
  their header is hot, avoiding a worklist push/pop and a later header visit. This only handles
  pure Python instances, respects `gc.untrack()`, and expands one level; child references use the
  normal iterative worklist. Native subclasses retain payload tracing. The work counter used for
  automatic GC pacing includes these inline scans, preserving the existing collection policy.
- **Reduce sweep bookkeeping.** Each pool arena reserves survivor-vector capacity once and
  appends through a local pointer, rather than checking vector capacity for each live object.
  The marker also accesses known object layouts directly after checking their slot kind.

These changes add no object-header fields, write barriers or remembered sets, and retain the
existing non-moving collector, public C-API and complete-collection semantics.

Windows x64, MinGW release, mimalloc, RegVM and JIT, without LTO/PGO. Median workload times from
15 serial repetitions, rotating engine order:

| Engine | `gc_live_heap` |
| --- | ---: |
| TinyPy before | 199.297 ms |
| TinyPy after | 142.517 ms |
| CPython 3.15.2 | 204.583 ms |

The new version takes 28.5% less time than the baseline and 30.3% less than CPython (1.44x).
Raw samples, executable hashes and environment are saved locally in the ignored
`tools/perf-results/2026-12-03-gc-live-final.json` artifact. Intermediate measurements isolating
mark clearing and traversal changes are in the same directory.

All 34 benchmarks completed across seven wall-time repetitions. `gc_live_heap` improved from
220.794 to 155.984 ms including startup (-29.4%). Follow-up workload measurements of
`float_arithmetic`, `leaf_calls` and `vec` over 15 repetitions ranged from -1.7% to +1.6%,
without reproducing the larger initial variation. See `2026-12-03-gc-live-all.json` and
`2026-12-03-gc-live-check.json`. The phase diagnostic retained the same 3 minor collections,
40 full collections, 5 reclaimed objects and 160,000-allocation threshold before/after.

`tests/715_gc_full_collections.py` covers consecutive full collections, minor/full transitions,
old-to-young edges, immediate cycle reclamation, shared children, grown/deleted shape slots,
native dictionary subclasses, tracking changes and a 20,001-node cycle without C recursion.
It also passes on the baseline and CPython. All 124 regression scripts pass with release JIT,
debug JIT, release RegVM without JIT, the release stack interpreter and release JIT with full
LTO and PGO. The PGO training completed all 159 scripts successfully and recorded 100 profile
files. Its `py_compile` subprocess uses the same tested release executable as `main.exe` on PATH.

## Numeric negation (2026-12-03)

Baseline: `918297e`, saved as `tmp/perf/optimization-negation/before.exe` before changing sources.
Both measured binaries use release MinGW, mimalloc, RegVM and JIT, without LTO or PGO.

`RBC_NEG` previously called a RegVM helper on every execution while remaining in native code.
It now uses guarded native int and float paths, without requiring monomorphic type feedback.
Negation is emitted directly between numeric LIR islands.
Functions whose only arithmetic is negation also qualify for native compilation. The fallback
executes the original opcode exactly once, before any destination write. Canonical builtin
functions are exposed internally for guards; the public C-API is unchanged.

The new benchmarks alternate signs inside arithmetic loops and verify the resulting checksum.
Serial runs rotate the before/after order. Median workload times across 11 repetitions:

| Benchmark | Before | After | Speedup |
| --- | ---: | ---: | ---: |
| `negation_int` | 38.396 ms | 8.082 ms | 4.75x |
| `negation_float` | 40.452 ms | 11.558 ms | 3.50x |

These gains apply to the negation workloads, not the whole benchmark suite. Raw local samples,
executable hashes and environment are in
`tools/perf-results/2026-12-03-negation-targeted.json` (ignored performance artifacts).
All 34 benchmarks also completed successfully across seven repetitions measuring process wall
time (`2026-12-03-negation-all.json` in the same directory). Six workloads with initial slowdowns
were checked again over 15 repetitions: median changes ranged from -2.7% to +2.6%, with no
reproducible large slowdown (`2026-12-03-negation-check.json`).

Validation on Windows x64/MinGW: all 123 regression scripts pass with release JIT, debug JIT,
release RegVM without JIT, and release JIT with full LTO and PGO. The PGO build recorded 100
profile files; training reported one nonzero exit. The local `922_py_compile.py` requires
`main.exe` on PATH and fails without it; the regression runner supplies that executable and
the complete PGO suite passes. `tests/jit/numeric_negation.py` also passes on the baseline and
CPython. It covers mixed
numeric inputs, booleans, signed zero, subnormals, infinities, NaNs, integer boundaries, destination
aliasing, custom methods, GC, exceptions and builtin method replacements before/after compilation
and inside a helper call. Native traces show `NEG` no longer classified as an unconditional helper.

## Optimization round 6 (2026-12-02): branching inlining and partial escape

Baseline: completed round 5 (`59990b7`), saved as
`tmp/perf/optimization-round6/tinypy-before.exe`. The public C-API is preserved.

- **Branching leaf inlining.** Forward branches, multiple returns and joins now inline with
  separate symbolic environments for each path. Scratch registers retain intermediate values;
  a return is the first frame write. Argument guards dominate every branch, and overflow or
  other guard failures restart the original call without repeating Python effects. Bounds on
  source size, expanded steps, nesting and per-path arithmetic prevent uncontrolled code growth.
  Loops, calls with effects and field accesses in the callee still use the ordinary call path.
- **Partial escape analysis.** A supported escaping instruction ends the virtual lifetime on
  that path. Its per-PC bitmask materializes only the affected objects, before alias clears or
  the instruction itself. Joins can carry both real and virtual objects; existing runtime alias
  masks choose the correct path. The helper is skipped when all selected objects are already
  real. Candidates that cannot eliminate an allocation on any path stay real.
- **List SROA.** Constant-index stores, including negative indices, update GC-rooted scalar slots.
  Dynamic indices, bounds failures, self-reference and publication use real lists. A virtual
  child is materialized before being stored into another virtual aggregate. Method guards cover
  indexing, length and stores, including changes made before or after JIT compilation.

Validation: all **122 Python scripts pass** in release JIT, debug JIT, release RegVM without JIT,
and release stack interpreter. RegVM-to-MIR tests and the C accessor ABI smoke test also pass.
The two new regression scripts additionally pass CPython. They cover both sides of branches,
joins, untouched arguments, custom operators, overflow, method/function replacement, selective
escape of tuples/lists/objects, mutations through aliases, nested objects, cycles, bounds errors,
GC and frame introspection. Trace output confirms that the intended callees inline and that the
partial-escape examples actually use virtual objects.

### Round 6 measurements

Windows x64, GCC 16.2.0 release with mimalloc, register interpreter and JIT enabled; CPython 3.15.2.
Seven serial repetitions with rotating engine order. The baseline and final executable hashes,
raw samples and outputs are in the linked reports. Workload timing includes JIT warmup but excludes
process startup; the full-suite report measures total process time instead.

| New workload | Before (ms) | After (ms) | Speedup | CPython (ms) |
| --- | ---: | ---: | ---: | ---: |
| `inline_branches` | 57.894 | 12.545 | 4.62x | 102.084 |
| `escape_partial` | 35.808 | 11.212 | 3.19x | 85.006 |
| `list_sroa` | 54.271 | 13.969 | 3.89x | 99.464 |

[Workload samples](tools/perf-results/2026-12-02-round6-workload.json).
Including startup, the corresponding before/after medians are 64.978/20.119 ms,
43.654/19.346 ms and 60.864/21.401 ms. Across the 29 pre-existing workloads,
median process-time changes range from -3.57% to +1.97%; those small differences
do not establish a general speedup or a broad regression.
[All 32 benchmarks](tools/perf-results/2026-12-02-round6.json).

Diagnostic runs show native entries for `inline_branches` dropping from 2,560,616 to 1,250.
For two million iterations, `escape_partial` materializes 2,441 virtual objects and `list_sroa`
materializes 488; these include materialization at periodic native exits. Interpreter warmup
and real allocations outside native execution are not included in that counter.
The `virtual_allocations` diagnostic counts compiled allocation sites, not dynamic allocations.
[Diagnostic output](tools/perf-results/2026-12-02-round6-stats.json).

Reproduce after building the release JIT:

```powershell
python tools/benchmark_compare.py --engine before=tmp/perf/optimization-round6/tinypy-before.exe --engine after=build-mimalloc-jit/release-mingw-x64/bin/tinypy.exe --all --timing wall --repeat 7 --output tmp/perf/round6.json
python tools/benchmark_compare.py --engine before=tmp/perf/optimization-round6/tinypy-before.exe --engine after=build-mimalloc-jit/release-mingw-x64/bin/tinypy.exe --engine cpython=python --benchmarks inline_branches escape_partial list_sroa --timing workload --repeat 7 --output tmp/perf/round6-workload.json
```

## Optimization round 5 (2026-12-02): container reads and internal accessors

The baseline is the completed round 4, committed as `e6e98d5`, saved before this round as
`tmp/perf/optimization-round5/tinypy-before.exe`.

- **Primitive dictionary queries.** Exact builtin dictionaries can answer subscriptions and membership
  tests without the generic magic-method dispatch. The probe handles integer/string hashes, tombstones
  and both index widths, but stops before any custom comparison. A miss in a subscription falls back
  to the original operation, preserving `__missing__` and `KeyError`. No entry pointer is retained across
  operations, callbacks or mutations. Canonical method and type-version guards preserve monkeypatching.
- **Tuple indexing.** Exact tuples with integer indices load their elements directly, with negative
  index normalization and bounds checks. This path is placed after the existing list fast path, so
  successful list indexing does not execute extra tuple guards. Slices and errors keep the old helper.
- **Expression inlining.** The previous one-operation leaf analysis now admits up to six integer
  additions, subtractions or multiplications in at most 64 bytecodes. Symbolic moves preserve the
  expression's data dependencies. Results remain in six scratch registers; repeated uses of an argument
  share one type guard. Every intermediate checks overflow, and only the final value is committed.
  Falling back partway through therefore cannot duplicate Python effects. Existing callable, GC,
  tracing/watchdog and stack/recursion guards remain active.
- **Global-update fusion.** A global read followed by an immediate integer `+`, `-` or `*` and a store
  to the same name shares one checked namespace slot. The result and original temporary registers are
  committed only after type and overflow guards succeed. NOPs may be crossed, but branch entries may
  not. Failure executes the original load/arithmetic/store sequence, preserving builtin fallback,
  namespace growth/deletion, user-defined operators and exception behavior.
- **Internal C accessors.** Scalar reads, userdata offsets and string views are inline in internal
  headers. The opaque public header and exported functions remain available, including function
  pointers. `TINYPY_NO_INLINE_ACCESSORS` selects the exported path for internal consumers when needed.
  This also benefits the interpreters without JIT; it does not change object layouts or GC policy.
- **GC native-payload dispatch.** After scanning a pure Python instance's fields, the marker skips
  native-payload dispatch and base-type traversal. Python subclasses of C types retain native tracing
  through the inherited `is_python == false` flag. Both minor and full collections share this path.

Three new benchmarks and five new Python regression scripts cover these paths. The previous
26 benchmark scripts are unchanged. Tests cover integer/string keys, tombstones, large index tables,
custom equality and hash callbacks, GC, builtin method replacement, negative indices and slices,
intermediate overflow and late type-guard failures. GC tests also cover multilevel Python inheritance,
dict subclasses, defaultdict payloads, cycles and old-to-young references. Existing TinyPy semantics are preserved; this round
does not repair unrelated Python-compatibility differences.

Validation: all 120 Python scripts pass with release JIT, debug JIT, release RegVM without JIT and
release stack interpreter. The five new scripts also pass on CPython (builtin monkeypatch tests are
conditional). The RegVM-to-MIR C test passes. `tests_c/value_accessors.c` compiles with
`-std=c11 -O2 -Wall -Wextra -Werror` and passes both with and without `TINYPY_NO_INLINE_ACCESSORS`, comparing
the exported ABI against internal reads for scalars, short/heap strings and every object-slot layout.

### Round 5 measurements

Windows 11 x64, GCC 16.2.0; release + mimalloc + RegVM + JIT, no LTO/PGO. The comparison uses seven
serial fresh processes per engine with rotating order, including startup and JIT compilation.
Raw samples, stdout and executable fingerprints are in
[`tools/perf-results/2026-12-02-round5.json`](tools/perf-results/2026-12-02-round5.json).

| Benchmark | Before (s) | After (s) | Change |
| --- | ---: | ---: | ---: |
| dict_0 | 0.139510 | 0.119078 | -14.6% |
| dict_1 | 0.198117 | 0.198352 | +0.1% |
| dict_lookup (new) | 0.061972 | 0.032123 | -48.2% |
| dumps_loads_json | 0.447429 | 0.441795 | -1.3% |
| dumps_loads_pkl | 0.163920 | 0.151101 | -7.8% |
| fib | 0.060137 | 0.060648 | +0.8% |
| float_arithmetic | 0.021845 | 0.021792 | -0.2% |
| float_branches | 0.015089 | 0.014892 | -1.3% |
| function_0 | 0.154678 | 0.153912 | -0.5% |
| function_1 | 0.198354 | 0.200533 | +1.1% |
| gc_live_heap | 0.208451 | 0.213669 | +2.5% |
| inline_expressions (new) | 0.074298 | 0.020226 | -72.8% |
| ldtk_json | 0.055394 | 0.054836 | -1.0% |
| leaf_calls | 0.030672 | 0.030754 | +0.3% |
| loop_0 | 0.026057 | 0.025861 | -0.7% |
| loop_0_if | 0.035962 | 0.035255 | -2.0% |
| loop_1 | 0.044314 | 0.045072 | +1.7% |
| loop_2 | 0.046573 | 0.040218 | -13.6% |
| loop_3 | 0.138550 | 0.138592 | +0.0% |
| loop_4 | 0.139767 | 0.135868 | -2.8% |
| numeric_redundancy | 0.016429 | 0.016322 | -0.6% |
| primes | 1.053324 | 0.977271 | -7.2% |
| recursive | 0.009272 | 0.008825 | -4.8% |
| sequence_iteration | 0.027254 | 0.027524 | +1.0% |
| simple | 0.021872 | 0.022093 | +1.0% |
| sort | 0.032007 | 0.031463 | -1.7% |
| sum | 0.008369 | 0.008171 | -2.4% |
| tuple_index (new) | 0.034589 | 0.013454 | -61.1% |
| vec | 0.939386 | 0.904848 | -3.7% |

The printed workload medians (excluding startup) improve from 0.053364 to 0.023564 seconds for
dictionary reads (2.26x), 0.065134 to 0.012118 seconds for expressions (5.38x), and 0.026306 to
0.005729 seconds for tuple indexing (4.59x). These targeted results are not general speedup claims.
The GC workload is 2.5% slower in the final full-suite comparison. An earlier isolated eleven-trial
comparison, before global-update fusion, measured 0.206183 -> 0.201548 seconds (-2.2%); a reliable
overall GC speedup is not established. Those samples and the pre-GC-adjustment executable are
recorded in [`2026-12-02-round5-gc-final.json`](tools/perf-results/2026-12-02-round5-gc-final.json).
The earlier four-build diagnostic is retained in
[`2026-12-02-round5-gc-check.json`](tools/perf-results/2026-12-02-round5-gc-check.json).
The [short-workload check](tools/perf-results/2026-12-02-round5-short-check.json) and
[intermediate-build loop check](tools/perf-results/2026-12-02-round5-loop-check.json) document the
pre-fusion investigation of `loop_2`; the final fusion turns that regression into the improvement above.

Reproduce after preserving the baseline executable:

```powershell
bun run build/tinypy.build.ts --release --compiler mingw --allocator mimalloc --jit on
python tools/benchmark_compare.py --engine before=tmp/perf/optimization-round5/tinypy-before.exe --engine after=build-mimalloc-jit/release-mingw-x64/bin/tinypy.exe --all --timing wall --repeat 7 --output tmp/perf/round5.json
```

## Optimization round 4 (2026-12-02): calls and sequence iteration

This round starts from the completed round 3 executable, preserved as
`tmp/perf/optimization-round4/tinypy-before.exe`. The public C-API is unchanged.

- **Pure leaf calls.** The native call emitter symbolically follows argument moves and integer
  constants through small straight-line callees (at most 32 bytecodes). Argument forwarding or a single
  integer `+`, `-` or `*` is emitted in the caller, including bound methods. Guards cover the retained
  declaration, call shape, tracing/watchdog, exact integer operands, overflow, the GC safepoint and
  recursion/value-stack budgets. Failure takes the original call without committing the result. Larger
  bodies, field accesses, branches and side effects keep the existing call path.
- **List/tuple iteration.** Monomorphic exact iterator sites advance the index and copy the element
  directly. Each list step reloads its live length and storage, so extending, reallocating or clearing
  the list remains observable. Type changes fall back to the shared iterator helper. The iterator's
  owner remains rooted, and existing loop-fuel polling and fused unpack helpers remain in place.
- **Constructors.** Native class calls dispatch directly to the existing guarded field-only constructor
  plan. The GC safepoint precedes class inspection, so Python debug callbacks can mutate class state
  safely. The additional dispatch is confined to the non-function call branch.

`benchmarks/leaf_calls.py` and `benchmarks/sequence_iteration.py` are new targeted workloads. All
previous benchmark scripts are unchanged. The new regression scripts cover polymorphism, custom
operators, overflow, method rebinding, instance overrides, recursion limits, GC callbacks and argument
roots, list reallocation/clearing, iterator type changes and early exits.

Validation: all 115 Python scripts pass with release JIT, debug JIT, release RegVM without JIT and
release stack interpreter. The added GC-safepoint checks also pass in all four configurations, and the
RegVM-to-MIR C test passes. Both new regression scripts also run on CPython (TinyPy-specific GC callback
checks are conditional).

### Round 4 measurements

Windows 11 x64, GCC 16.2.0; release + mimalloc + RegVM + JIT, no LTO/PGO. Median of seven serial fresh
processes per engine, rotating engine order, **including startup and JIT compilation**. Negative changes
mean less elapsed time. This compares against the previous optimized TinyPy, not CPython.
Raw samples, stdout and executable fingerprints are in
[`tools/perf-results/2026-12-02-round4.json`](tools/perf-results/2026-12-02-round4.json).

| Benchmark | Before (s) | After (s) | Change |
| --- | ---: | ---: | ---: |
| dict_0 | 0.131484 | 0.135476 | +3.0% |
| dict_1 | 0.242166 | 0.193502 | -20.1% |
| dumps_loads_json | 0.428281 | 0.422072 | -1.4% |
| dumps_loads_pkl | 0.159536 | 0.159890 | +0.2% |
| fib | 0.059563 | 0.058585 | -1.6% |
| float_arithmetic | 0.021361 | 0.021104 | -1.2% |
| float_branches | 0.014386 | 0.014432 | +0.3% |
| function_0 | 0.150799 | 0.154438 | +2.4% |
| function_1 | 0.198605 | 0.195168 | -1.7% |
| gc_live_heap | 0.207260 | 0.203143 | -2.0% |
| ldtk_json | 0.055377 | 0.055302 | -0.1% |
| leaf_calls (new) | 0.137425 | 0.031088 | -77.4% |
| loop_0 | 0.025700 | 0.025556 | -0.6% |
| loop_0_if | 0.035963 | 0.035103 | -2.4% |
| loop_1 | 0.044359 | 0.044784 | +1.0% |
| loop_2 | 0.047358 | 0.046588 | -1.6% |
| loop_3 | 0.135688 | 0.135994 | +0.2% |
| loop_4 | 0.135995 | 0.135922 | -0.1% |
| numeric_redundancy | 0.015995 | 0.016060 | +0.4% |
| primes | 1.031434 | 1.037200 | +0.6% |
| recursive | 0.009088 | 0.008683 | -4.5% |
| sequence_iteration (new) | 0.062124 | 0.026763 | -56.9% |
| simple | 0.021216 | 0.021669 | +2.1% |
| sort | 0.031900 | 0.031159 | -2.3% |
| sum | 0.007917 | 0.007887 | -0.4% |
| vec | 0.963250 | 0.911499 | -5.4% |

Excluding startup, the printed workload medians are 0.129503 -> 0.022780 seconds for leaf calls
(5.69x), 0.053784 -> 0.018529 seconds for sequence iteration (2.90x), and 0.954078 -> 0.903521 seconds
for `vec` (5.3% less time). The targeted workloads demonstrate the changed paths; they do not imply
the same speedup for arbitrary programs. Small changes in the remaining benchmarks require caution.

A separate nine-trial confirmation of seven workloads retained the main gains: `dict_1` -17.4%,
`vec` -4.5%, leaf calls -76.8% and sequence iteration -57.5%. The initially slower `function_0` and
`primes` changed to -0.6% and -1.2%; `dict_0` remained slightly slower (+1.0%). Accordingly, no broad
speedup or improvement in every benchmark is claimed. The confirmation samples are in
[`tools/perf-results/2026-12-02-round4-confirmation.json`](tools/perf-results/2026-12-02-round4-confirmation.json).

Reproduce after preserving the previous executable:

```powershell
bun run build/tinypy.build.ts --release --compiler mingw --allocator mimalloc --jit on
python tools/benchmark_compare.py --engine before=tmp/perf/optimization-round4/tinypy-before.exe --engine after=build-mimalloc-jit/release-mingw-x64/bin/tinypy.exe --all --timing wall --repeat 7 --output tmp/perf/round4.json
```

## Optimization round 3 (2026-12-02): numeric code and GC

This round compares against the unmodified executable built from `9b1c966`, using the same release,
MinGW GCC 16.2.0, mimalloc and JIT configuration. The public C-API remains available.

- **F64 native execution.** Arithmetic and comparisons use the existing LIR allocator's FPR bank,
  including mixed integer/float inputs, immediate operands and spills. Fused comparisons also have a
  numeric native path. Exact type guards retain the generic Python fallback; signed zero, NaN and
  division errors are covered by regression tests.
- **Copy propagation and local value numbering.** The RegVM preparation pass forwards single-use
  temporary copies into their immediate consumers without crossing branch targets or helper calls.
  Numeric JIT islands now span scalar moves and NOPs, preserving cached SSA values across assignments.
  They reuse identical scalar expressions and eliminate integer identities such as `x + 0` and
  `x * 1`. Frame values are still synchronized at each bytecode; overwritten virtual-object aliases
  are cleared only after the operation's guards succeed. Generic operators remain effectful.
- **Spill convergence.** The graph-coloring allocator penalizes spilling the short-lived temporaries
  created by spill rewriting. Repeatedly spilling those temporaries did not reduce pressure and could
  exhaust all eight rewrite rounds. Both floating-point pressure tests now compile and execute native
  code with spills instead of silently remaining interpreted.
- **Scalar recursion.** Proven symbolic SELF/NIL values no longer generate memory stores or copies.
  Unreachable payload words generate no instructions, allowing compare branches to fall through when
  the intervening bytecodes are unreachable. Recursion budgets, overflow fallback and binding guards
  remain in place; no memoization or change to the recursive algorithm is involved.
- **Interpreter and attributes.** Exact numeric true division has a direct RegVM path. Small internal
  shape accessors are inline, removing repeated C calls in attribute access and tracing.
- **GC.** Exact strings/bytes with no reference slots are marked but never put on the tracing worklist.
  Shaped objects' fields are scanned directly after validating their slot count. Subclasses, C-API
  reference slots, user tracking flags and old-to-young edges retain their existing handling.

The original 20 benchmark scripts are unchanged. Four additional workloads cover float arithmetic,
float branches, repeated integer expressions and repeated collections over a live heap. The comparison
tool supports `--all`, explicit wall/workload timing and executable SHA-256 fingerprints. Timed processes
run serially, rotating engine order between trials.

Validation: 113 Python test scripts pass in release JIT, debug JIT, release RegVM without JIT and release
stack-interpreter configurations. The RegVM-to-MIR C test passes. The allocator stress test covers both
GPR/FPR banks, with and without a call across live values, and compiles with `-Wall -Wextra -Werror`.
`tests/jit/float_arithmetic.py`, `tests/jit/numeric_optimizations.py` and
`tests/713_gc_leaf_payloads.py` cover the new paths; JIT traces were checked to confirm native compilation
of the pressure tests, not just correct interpreter fallback.

### Round 3 measurements

Windows 11 x64, GCC 16.2.0, CPython 3.15.2; release + mimalloc + RegVM + JIT, no LTO/PGO.
Median of seven fresh processes per engine, **including startup and JIT compilation**. Negative changes
mean less elapsed time. The raw samples, stdout, executable paths and SHA-256 fingerprints are in
[`tools/perf-results/2026-12-02.json`](tools/perf-results/2026-12-02.json).

| Benchmark | Before (s) | After (s) | Change | CPython (s) |
| --- | ---: | ---: | ---: | ---: |
| dict_0 | 0.137088 | 0.136055 | -0.8% | 0.210615 |
| dict_1 | 0.242445 | 0.236901 | -2.3% | 0.319095 |
| dumps_loads_json | 0.440575 | 0.428777 | -2.7% | 0.616252 |
| dumps_loads_pkl | 0.163920 | 0.162254 | -1.0% | 0.211999 |
| fib | 0.078370 | 0.059882 | -23.6% | 0.868895 |
| float_arithmetic (new) | 0.106229 | 0.021060 | -80.2% | 0.108107 |
| float_branches (new) | 0.042155 | 0.015876 | -62.3% | 0.096328 |
| function_0 | 0.152801 | 0.152696 | -0.1% | 0.693897 |
| function_1 | 0.203264 | 0.201928 | -0.7% | 0.723553 |
| gc_live_heap (new) | 0.235220 | 0.209163 | -11.1% | 0.229388 |
| ldtk_json | 0.055911 | 0.056263 | +0.6% | 0.119902 |
| loop_0 | 0.027415 | 0.026635 | -2.8% | 0.133678 |
| loop_0_if | 0.036236 | 0.035642 | -1.6% | 0.205456 |
| loop_1 | 0.045866 | 0.045656 | -0.5% | 0.260197 |
| loop_2 | 0.047898 | 0.047068 | -1.7% | 0.287637 |
| loop_3 | 0.140596 | 0.139453 | -0.8% | 1.094768 |
| loop_4 | 0.139950 | 0.139513 | -0.3% | 0.158351 |
| numeric_redundancy (new) | 0.021200 | 0.016662 | -21.4% | 0.176436 |
| primes | 1.089660 | 1.053143 | -3.4% | 1.301547 |
| recursive | 0.008630 | 0.008347 | -3.3% | 0.020093 |
| simple | 0.022371 | 0.022203 | -0.7% | 0.100364 |
| sort | 0.033311 | 0.032326 | -3.0% | 0.094288 |
| sum | 0.008349 | 0.008264 | -1.0% | 0.019269 |
| vec | 0.989973 | 0.990468 | +0.05% | 1.403111 |

The original suite is mostly unchanged within a few percent, apart from Fibonacci. Small differences
such as `ldtk_json` and `vec` should not be read as established improvements or regressions. The four
new scripts exercise the changed paths and were run unmodified on all three engines. Their printed
workload timings, which exclude process startup, show 7.28x for float arithmetic, 4.68x for float branches,
1.47x for repeated integer expressions and 1.13x for the GC workload against the original TinyPy.
Fibonacci's workload timing improves by 1.35x. These results do not imply the same gain on other workloads.

Reproduce the build and comparison from the repository root (the `before` executable is the preserved
pre-change build; when repeating this experiment elsewhere, save it before rebuilding):

```powershell
bun run build/tinypy.build.ts --release --compiler mingw --allocator mimalloc --jit on
python tools/benchmark_compare.py --engine before=tmp/perf/optimization-dec01/tinypy-before.exe --engine after=build-mimalloc-jit/release-mingw-x64/bin/tinypy.exe --engine cpython=python --all --timing wall --repeat 7 --output tmp/perf/comparison.json
```

The optimized CLI is `build-mimalloc-jit/release-mingw-x64/bin/tinypy.exe`. Select `--jit on`
explicitly when rebuilding: the build system's default remains `--jit off`.

## Optimization round 2 (2026-11-20): every benchmark faster than CPython

Changes, grouped by layer:

- **Module-level loops run in the RegVM/JIT.** The compiler outlines every `for`/`while` at module
  level (EXEC mode, not dynamic, not in a class body) into a synthetic function whose names all stay
  global (`LOAD_GLOBAL`/`STORE_GLOBAL`); functions and classes defined inside are module-level ones and
  `return`/`yield` remain syntax errors. `CodeObject.is_outline` (serialized as bit 1 of a FuncDecl's
  `nested` byte, so older `.pyc` files still load) makes the runtime present the frame as the module:
  tracebacks show it once (`BaseException.skip_caller_frame`), and `locals()`/`exec`/`eval` behave as at
  module level. Covered by `tests/jit/module_loop_outline.py`.
- **Globals.** `NameDict::version` only changes on insertion/deletion/rehash, not when an existing name is
  rebound, so a global store no longer invalidates every `LOAD_GLOBAL` cache. `STORE_GLOBAL` has an inline
  cache in the RegVM and a native fast path in the JIT.
- **Calls.** Calls that run to completion in C (call-cache `PY_SIMPLE` hits, constructor `__init__`,
  `py_call`/`VM__vectorcall` from C) use a C-stack `py_Frame` (`Frame__init_native`) instead of the
  frame-stack allocator. The JIT inlines callees whose body only returns a constant (guarded by the exact
  `FuncDecl`, retained by the compiled code). Native types without `__init__` (`str(x)`, `int(x)`, ...) get
  a call cache (`REG_CALL_CACHE_NATIVE_TYPE`), `module.func(...)` gets a method cache
  (`REG_METHOD_CACHE_MODULE_ATTR`), and a call site whose cache fill fails stops retrying.
- **JIT coverage.** Generic arithmetic/comparisons, `IS`, `CONTAINS`, `GET_ITER`, `BUILD_DICT`, `DICT_ADD`,
  `LIST_APPEND`, `NEG`, `BUILD_STRING`, `FORMAT_STRING`, `DELETE_SUBSCR` and iteration over
  lists/tuples/dicts/strings/generators call RegVM helpers instead of side-exiting. `for k, v in ...`
  fuses the iterator step with the 2-way unpack; `dict.items()` then yields pairs without tuples.
  `raise`/`assert` lower to `RBC_RAISE`, so they no longer make a whole function interpreter-only.
  Compare-and-branch superinstructions on non-int operands (`x == None`, objects, floats, strings) and
  truthiness branches on values other than int/bool (`if node.next:`; `None` is inline) call the
  interpreter's generic operation instead of deoptimizing (lru.py: 819k resumes -> 48). Covered by
  `tests/jit/generic_branches.py`.
- **Code generation.** Floor division/modulo by a small constant is strength-reduced (shift/mask for powers
  of two, multiply-high by a magic number otherwise; INT64_MIN still deoptimizes). Scalar `py_TValue`
  headers are written with one 8-byte store (JIT and the inline `py_newint`/`py_newbool`/... macros), which
  removes store-forwarding stalls when values are copied right after being produced. GCC/MinGW x86 builds
  compile the interpreter library with `-mstringop-strategy=unrolled_loop`: generic tuning emitted
  `rep movs` for many 24-byte `py_TValue` copies (mimalloc keeps libc memcpy for its large copies).
- **Hot API calls are inline** for the interpreter: `py_istype`/`py_isint`/..., scalar constructors,
  value-stack ops and `py_retval()` (the exported functions remain for embedders).
- **Dicts.** Power-of-two index tables with raw hashes (an int hashes to itself, as in CPython) and a
  fold of the high bits into the slot: consecutive int keys fill consecutive slots and entries. Deletion
  leaves a tombstone instead of shifting probe clusters (O(1) `del`); rebuilds drop them. Integer keys
  compare without dispatch. Covered by `tests/083_dict_stress.py`.
- **Memory.** GC pacing scales with the tracing work of the last collection (minor collections trace all
  old objects, so a fixed nursery made big live heaps quadratic). Shaped objects carry their first 4-slot
  `ShapeStorage` inline (one allocation per instance). The mimalloc bootstrap meant to keep freed memory
  committed (`purge_delay = -1`), but set the option too late to take effect (see "Memory footprint",
  2026-12-17).
- **Library.** `json.loads` parses JSON directly in C (falling back to the old evaluation path for anything
  it does not handle identically); `pickle` fills lists in bulk; integer formatting no longer uses `snprintf`.
- **Fixes found on the way.** `FuncDecl__deserialize` left `regcode`/`regcode_state` uninitialized (a
  debug-build crash in `922_py_compile.py`). The CLI printed its usage line when a script got
  arguments; everything after the script name now belongs to the script (`sys.argv`).
- **Diagnostics.** `TINYPY_JIT_PERFMAP=<file>` writes the native address of every bytecode block, so an
  external sampling profiler can attribute JIT samples to bytecode. `TINYPY_EXTRA_CFLAGS` (all targets) and
  `TINYPY_LIB_CFLAGS` (interpreter library only) add compiler flags for local experiments.

### Measurements

Windows 11 x64, MinGW GCC 16.2.0, CPython 3.15.2; release + mimalloc + RegVM + JIT, no LTO/PGO.
Whole-process wall time of the unmodified `benchmarks/*.py` (fastest of five fresh runs; process start and
JIT warmup included). "Start of round" is the build before these changes (one run each).

| Benchmark | Start of round (s) | Now (s) | CPython (s) | Now / CPython |
| --- | ---: | ---: | ---: | ---: |
| dict_0 | 0.238 | 0.137 | 0.207 | 0.66 |
| dict_1 | 0.410 | 0.243 | 0.305 | 0.80 |
| dumps_loads_json | 1.821 | 0.459 | 0.617 | 0.74 |
| dumps_loads_pkl | 0.215 | 0.165 | 0.219 | 0.76 |
| fib | 0.082 | 0.081 | 0.878 | 0.09 |
| function_0 | 1.858 | 0.159 | 0.684 | 0.23 |
| function_1 | 2.643 | 0.201 | 0.751 | 0.27 |
| ldtk_json | 0.305 | 0.061 | 0.134 | 0.45 |
| loop_0 | 0.097 | 0.028 | 0.125 | 0.23 |
| loop_0_if | 0.201 | 0.039 | 0.205 | 0.19 |
| loop_1 | 0.186 | 0.050 | 0.235 | 0.21 |
| loop_2 | 0.209 | 0.053 | 0.284 | 0.19 |
| loop_3 | 0.720 | 0.140 | 1.106 | 0.13 |
| loop_4 | 0.570 | 0.140 | 0.159 | 0.88 |
| primes | 1.859 | 1.099 | 1.395 | 0.79 |
| recursive | 0.013 | 0.011 | 0.021 | 0.51 |
| simple | 0.046 | 0.025 | 0.101 | 0.25 |
| sort | 0.041 | 0.034 | 0.098 | 0.34 |
| sum | 0.012 | 0.010 | 0.020 | 0.48 |
| vec | 2.112 | 0.977 | 1.369 | 0.71 |

`loop_4` has the thinnest margin and varies most between runs (it is dominated by page faults while a
2M-entry dict grows: entries are 56 bytes against CPython's 24). These numbers do not establish
performance on other machines or workloads.

`benchmarks/official/` (Benchmarks Game programs) mostly cannot run on TinyPy yet; the blockers are
language/library features, not speed: `helloworld` (0.010 s vs 0.022 s) and `lru` (`100 500000`:
0.239 s vs 0.237 s; `1000 1000000`: 0.467 s vs 0.511 s) run. The others need arbitrary-precision ints
(`edigits`, `pidigits`), non-literal default arguments (`binarytrees`, `nbody`, `fasta`), generator
expressions (`spectral-norm`), `async`/`await` and `asyncio` (`coro-prime-sieve`), slice-object item
assignment (`nsieve`), `str(bool)` via `__str__` (`merkletrees`), an f-string parser that accepts `:` in
subscripts (`edigits`), and `itertools`/`re`/`multiprocessing`/`stdout.buffer` (`fasta`, `knucleotide`).

Validation: all 110 scripts in `tests/` and `tests/jit/` pass in the release JIT, debug JIT, release
interpreter-only (`--jit off`) and stack-interpreter builds, and the RegVM-to-MIR C test passes. New tests:
`tests/083_dict_stress.py`, `tests/734_json_parser.py`, `tests/jit/const_divmod.py`,
`tests/jit/generic_branches.py`, `tests/jit/iter_unpack_fusion.py` and `tests/jit/module_loop_outline.py`. Run test paths relative to the
repo root; `922_py_compile.py` also needs the tested binary accessible as `main.exe` on PATH.
---

## Phase 3 design notes: MIR -> LIR backend

Phase 3 adds the real MIR -> LIR backend and replaces the provisional linear-scan path with an optimistic
**graph-coloring register allocator**. The package now takes the TinyPy bytecode lowered by phase 2 all the
way to physically allocated, verified LIR. The only deliberately missing backend layer is final SLJIT emission.

The complete compiler path is now:

```text
TinyPy bytecode
    -> CFG + stack-depth analysis
    -> function / natural-loop region selection
    -> stack SSA + Phi construction
    -> Pocket MIR
    -> MIR optimizer
    -> representation-aware MIR -> LIR lowering
    -> Phi elimination / critical-edge splitting
    -> parallel-copy resolution
    -> LIR liveness
    -> interference graph
    -> conservative move coalescing
    -> optimistic graph coloring
    -> spill rewrite + re-color
    -> physical register / stack rewrite
    -> final LIR peepholes
    -> [next phase: SLJIT emission]
```

## New backend files

- `include/tinypy/jit/backend.h`
- `src/jit/backend.c`
  - representation-aware MIR -> LIR lowering;
  - token/multi-result lowering;
  - MIR resume-state translation;
  - native operation selection;
  - semantic runtime-call LIR for dynamic Python operations;
  - Phi edge-copy creation;
  - critical-edge splitting;
  - parallel-copy resolution.

- `include/tinypy/jit/regalloc.h`
- `src/jit/regalloc.c`
  - block liveness;
  - live-through-call detection;
  - weighted spill costs from block frequencies;
  - interference graph construction;
  - GPR/FPR register classes;
  - scratch/saved register banks;
  - Briggs-style conservative coalescing;
  - optimistic simplify/select coloring;
  - spill selection;
  - spill-slot assignment;
  - spill reload/store insertion;
  - iterative re-coloring;
  - final VREG -> physical-register/stack rewrite.

- `include/tinypy/jit/lir.h`
- `src/jit/lir.c`
  - replaced by a richer virtual-register LIR;
  - variadic defs/uses for runtime multi-result operations;
  - generic TValue homes;
  - stack slots;
  - physical register operands;
  - VM resume states;
  - edge parallel-copy bundles;
  - critical-edge handling;
  - verifier, stack layout and dumper.

## Register model

The LIR deliberately has three virtual-register classes:

```text
GPR    -> I64, bool, pointers, type/name IDs
FPR    -> F64
VALUE  -> full py_TValue values
```

`VALUE` virtual registers do **not** enter the native interference graph. A `py_TValue` is an aggregate and is
therefore assigned a stack home. This keeps generic Python values precise and GC/runtime-friendly without
pretending that they fit in one machine register.

Proven native values remain unboxed and participate in coloring normally:

```text
JIT_TYPE_I64   -> GPR
JIT_TYPE_BOOL  -> GPR
JIT_TYPE_F64   -> FPR
pointer types  -> GPR
JIT_TYPE_VALUE -> TValue stack home
```

This is the main representation boundary between MIR and machine-oriented LIR.

## Scratch and saved registers

The allocator models SLJIT's two useful physical-register families directly:

```text
GPR scratch
GPR saved
FPR scratch
FPR saved
```

A value that is live across an instruction carrying `JIT_LIR_FLAG_CALL` is restricted to the corresponding
**saved** register bank. Short-lived values may use either scratch or saved registers.

The allocator configuration also allows the emitter/runtime to reserve the first N registers in each bank:

```c
JitGraphColorConfig config;
jit_graph_color_config_init(&config);

config.gpr_scratch_count = 8;
config.gpr_saved_count = 4;
config.fpr_scratch_count = 8;
config.fpr_saved_count = 4;

config.reserved_gpr_saved = 2; /* e.g. VM* and py_Frame* */
```

The future SLJIT emitter can map these abstract banks directly to `SLJIT_R*`, `SLJIT_S*`, `SLJIT_FR*` and
`SLJIT_FS*`.

## Liveness and resume states

Liveness is CFG-based rather than interval-based. The allocator computes block `use`, `def`, `live-in` and
`live-out` sets to a fixed point.

Resume states attached to potentially raising MIR/LIR operations are also treated as liveness uses. This means
a value required to reconstruct TinyPy state cannot be accidentally overwritten before an exception/runtime
boundary.

State values used only to materialize the VM immediately before a call are not unnecessarily classified as
live *through* that call.

## Interference graph

The allocator builds an undirected interference graph for allocatable GPR/FPR virtual registers.

It handles:

- ordinary defs versus live values;
- multi-result runtime operations;
- values live across CFG edges;
- loop-carried values;
- calls and saved-register restrictions;
- copy-specific interference suppression so moves can coalesce.

GPR and FPR values never interfere with one another because they use independent physical banks.

## Conservative move coalescing

`COPY` instructions generated by Phi elimination are candidates for coalescing.

The allocator merges two non-interfering nodes when:

1. they belong to the same register class;
2. they share at least one legal physical color;
3. the union's conservative degree remains below the number of common colors.

The merged node receives the intersection of both legal-color masks, so a value that must survive a call cannot
be incorrectly coalesced onto a scratch-only register.

After physical rewrite, copies whose source and destination received the same physical location are removed by
the LIR peephole pass.

## Phi elimination

MIR remains SSA-ish. LIR is not required to remain SSA.

Each MIR Phi becomes parallel copies on incoming CFG edges:

```text
B1 -> B3:  phi_result <- value_from_B1
B2 -> B3:  phi_result <- value_from_B2
```

Critical edges are split automatically when neither predecessor nor successor is a safe insertion point.

Parallel-copy cycles are resolved with exactly one temporary when required. For example:

```text
a <- b
b <- a
```

becomes conceptually:

```text
tmp <- a
a   <- b
b   <- tmp
```

The dedicated `parallel_copy_cycle` test exercises this path.

## Multi-result TinyPy operations

Phase 2 represents operations such as `LOAD_METHOD`, `FOR_ITER` and unpacking using MIR `TOKEN` values plus
`EXTRACT_TOKEN`.

Phase 3 removes the token abstraction before register allocation. The producing LIR runtime instruction simply
has multiple explicit definitions:

```text
LOAD_METHOD runtime op
    defs: callable, self

ITER_NEXT runtime op
    defs: has_value, item
```

`EXTRACT_TOKEN` itself emits no LIR instruction.

This avoids allocating an artificial token object or register.

## Runtime operations

Operations that are already proven native become machine-oriented LIR immediately:

```text
ADD_I64
SUB_I64
MUL_I64
CMP_I64
ADD_F64
MUL_F64
...
```

Dynamic Python semantics become `JIT_LIR_RUNTIME` operations carrying:

- the semantic MIR opcode or frontend-helper ID;
- original immediates/auxiliary fields;
- explicit defs and uses;
- call/raise/barrier flags;
- optional resume state.

The next SLJIT emitter can choose per runtime operation whether to emit:

```text
inline checked fast path
runtime helper call
or a combination of both
```

without changing MIR or the allocator.

## Spill rewriting

Coloring is optimistic. If a node cannot be colored, the allocator assigns it a native stack slot and rewrites
its uses/defs:

```text
... use v7 ...
```

becomes:

```text
t0 = SPILL_LOAD slot(v7)
... use t0 ...
```

and a definition:

```text
v7 = ...
```

becomes:

```text
t1 = ...
SPILL_STORE slot(v7), t1
```

The new temporaries are then recolored from scratch. This repeats until there are no spills or the configured
spill-round limit is reached.

Coalesced virtual registers that spill share the same spill slot.

## Backend API

```c
JitBackendOptions backend_options;
jit_backend_options_init(&backend_options);

JitLirFunction lir;
JitBackendStats backend_stats;
JitBackendError backend_error;

if(!jit_lower_mir_to_lir(&region,
                         &backend_options,
                         &lir,
                         &backend_stats,
                         &backend_error)) {
    /* Fall back to interpretation. */
}
```

Then allocate registers:

```c
JitGraphColorConfig config;
jit_graph_color_config_init(&config);

JitRegAllocResult allocation;
jit_regalloc_result_init(&allocation);

char error[256];
if(!jit_graph_color_allocate(&lir,
                             &config,
                             &allocation,
                             error,
                             sizeof(error))) {
    /* Fall back to interpretation. */
}

if(!jit_regalloc_apply(&lir, &allocation, error, sizeof(error))) {
    /* Fall back to interpretation. */
}
```

After `jit_regalloc_apply()`, all LIR instruction/state operands have been rewritten from virtual registers to:

```text
physical GPR/FPR registers
or
native stack slots
```

and `lir.local_stack_size` contains the final aligned native-frame local area required by the future SLJIT
function prologue.

## Tests

`tests/run_mir_tests.sh [JIT_BUILD_DIR]` builds the JIT's C tests (examples/)
against a JIT build of the library (default
`build-mimalloc-jit/release-clang-arm64`), with that build's flags and
`-O2 -Wall -Wextra -Werror`, asserts enabled. (The stack-bytecode frontend
tests, `frontend_smoke.c` and `frontend_edgecases.c`, were removed on
2026-12-19: the library no longer builds that frontend.) It runs:

- `mir_smoke.c`
  - optimized typed MIR -> LIR -> physical allocation;
- `backend_phi_smoke.c`
  - Phi lowering;
  - critical-edge splitting;
  - move coalescing;
- `regalloc_stress.c`
  - values live across a call;
  - deliberate register pressure;
  - spill rewrite and re-coloring;
- `parallel_copy_cycle.c`
  - cyclic Phi/parallel-copy resolution.

An earlier version of this suite (with stub headers) also ran under AddressSanitizer + UndefinedBehaviorSanitizer:

```text
-fsanitize=address,undefined -fno-omit-frame-pointer
```

The stress test deliberately provides only two saved GPRs for twelve values live across a call. The current
allocator produces 10 spills in one rewrite round, inserts 10 reloads and 10 stores, recolors the new temporaries,
and finishes with verified physical LIR.

## Existing frontend/compiler core

Phase 3 retains the Phase 2 frontend and MIR optimizer:

- `include/tinypy/jit/frontend.h` / `src/jit/frontend.c`
- `include/tinypy/jit/ir.h` / `src/jit/ir.c`
- `include/tinypy/jit/optimizer.h` / `src/jit/optimizer.c`
- `include/tinypy/jit/trace.h` / `src/jit/trace.c`

Function hotness and loop-backedge hotness remain independent from backend correctness. A threshold around 10
executions can therefore stay aggressive without making the compiled code speculative.

## Recommended next phase

Phase 4 can now be almost entirely mechanical backend work:

1. add SLJIT as the machine-code emitter;
2. map abstract physical banks to SLJIT registers;
3. generate the native prologue/epilogue and local stack area;
4. emit integer/F64 LIR instructions directly;
5. define the runtime-helper ABI for `JIT_LIR_RUNTIME` and `JIT_LIR_CALL`;
6. implement TValue boxing/unboxing and stack-home addressing;
7. materialize `JitLirState` at error/interpreter-exit boundaries;
8. install function and loop entry points into the hotness/runtime layer;
9. add executable end-to-end benchmarks.

At this point SLJIT no longer needs to understand TinyPy bytecode, SSA, Phis, liveness, register pressure, or
spilling. It only has to emit already-selected, already-allocated LIR.
