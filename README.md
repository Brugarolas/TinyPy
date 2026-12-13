<p align="center">
  <img src="https://github.com/Brugarolas/TinyPy/blob/master/img/logo-tinypy.png?raw=true" alt="Logo TinyPy">
</p>

# TinyPy

TinyPy is a tiny Python 3 engine with a register-based interpreter, a generational garbage collector, and an optimizing JIT made with SLJIT. It's written in C11.
It has a competitive performance, exceeding by far CPython 3.15 performance, with a much lower impact on memory and CPU usage.
Developers are able to write Python bindings via C-API or pybind11 compatible interfaces.

It's main purpose is to serve as an embedible engine, where it has a lot of potential for example on videogames, or as a very tiny Python engine.

## Supported Platforms

TinyPy should work on any platform with a C11 compiler.
These platforms are officially tested.

+ Windows x86_64
+ Linux x86_64
+ macOS x86_64 / ARM64

## Features

| Name            | Example                         | Supported |
| --------------- | ------------------------------- | --------- |
| If Else         | `if..else..elif`                | ✅       |
| Loop            | `for/while/break/continue`      | ✅       |
| Function        | `def f(x,*args,y=1):`           | ✅       |
| Subclass        | `class A(B):`                   | ✅       |
| List            | `[1, 2, 'a']`                   | ✅       |
| ListComp        | `[i for i in range(5)]`         | ✅       |
| Slice           | `a[1:2], a[:2], a[1:]`          | ✅       |
| Tuple           | `(1, 2, 'a')`                   | ✅       |
| Dict            | `{'a': 1, 'b': 2}`              | ✅       |
| F-String        | `f'value is {x}'`               | ✅       |
| Unpacking       | `a, b = 1, 2`                   | ✅       |
| Star Unpacking  | `a, *b = [1, 2, 3]`             | ✅       |
| Exception       | `raise/try..except..`           | ✅       |
| Dynamic Code    | `eval()/exec()`                 | ✅       |
| Reflection      | `hasattr()/getattr()/setattr()` | ✅       |
| Import          | `import/from..import`           | ✅       |
| Context Block   | `with <expr> as <id>:`          | ✅       |
| Type Annotation | `def f(a:int, b:float=1)`       | ✅       |
| Generator       | `yield i`                       | ✅       |
| Decorator       | `@cache`                        | ✅       |
| Match Case      | `match code: case 200:`         | ✅       |
| Async/Await     | `async def... await`            | ✅       |

## Performance

### CPython (TODO - Update with latest changes)

| Benchmark            | CPython v3.15.2 | TinyPy v0.3.0 | TinyPy vs CPython       |
| -------------------- | --------------- | ------------- | ----------------------- |
| dict_0.py            | 209.2 ms        |  93.3 ms      | -55.4% (  2.2x faster)  |
| dict_1.py            | 314.8 ms        | 190.5 ms      | -39.5% (  1.7x faster)  |
| dict_lookup.py       |  80.2 ms        |  29.6 ms      | -63.1% (  2.7x faster)  |
| escape_partial.py    | 106.8 ms        |  18.6 ms      | -82.6% (  5.7x faster)  |
| fib.py               | 857.8 ms        |   7.6 ms      | -99.1% (113.0x faster)  |
| float_arithmetic.py  | 110.6 ms        |  13.0 ms      | -88.2% (  8.5x faster)  |
| float_branches.py    |  96.5 ms        |  11.2 ms      | -88.3% (  8.6x faster)  |
| function_0.py        | 680.9 ms        | 156.0 ms      | -77.1% (  4.4x faster)  |
| function_1.py        | 729.1 ms        | 202.5 ms      | -72.2% (  3.6x faster)  |
| gc_live_heap.py      | 241.5 ms        | 163.3 ms      | -32.4% (  1.5x faster)  |
| inline_branches.py   |  87.0 ms        |  50.9 ms      | -41.5% (  1.7x faster)  |
| inline_builtins.py   | 158.2 ms        |  19.7 ms      | -87.6% (  8.0x faster)  |
| inline_expressions.py| 158.2 ms        |  19.7 ms      | -87.6% (  8.0x faster)  |
| leaf_calls.py        | 151.8 ms        |  31.8 ms      | -79.1% (  4.8x faster)  |
| list_sroa.py         | 118.9 ms        |  22.0 ms      | -81.5% (  5.4x faster)  |
| loop_0_if.py         | 215.0 ms        |  36.4 ms      | -83.1% (  5.9x faster)  |
| loop_0.py            | 138.5 ms        |  26.6 ms      | -80.8% (  5.2x faster)  |
| loop_1.py            | 248.6 ms        |  35.5 ms      | -85.7% (  7.0x faster)  |
| loop_2.py            | 294.4 ms        |  39.1 ms      | -86.7% (  7.5x faster)  |
| loop_3.py            | 1.092  s        | 0.139  s      | -87.2% (  7.8x faster)  |
| loop_4.py            | 157.9 ms        | 125.6 ms      | -20.4%                  |
| negation_float.py    | 122.3 ms        |  11.5 ms      | -90.6% ( 10.6x faster)  |
| negation_int.py      |  96.7 ms        |  11.9 ms      | -87.7% (  8.1x faster)  |
| nested_loops.py      | 135.9 ms        |  11.1 ms      | -91.8% ( 12.2x faster)  |
| numeric_redundancy.py| 179.8 ms        |  14.5 ms      | -92.0% ( 12.4x faster)  |
| primes.py            | 1.275  s        | 0.597  s      | -53.2% (  2.1x faster)  |
| recursive.py         |  19.5 ms        |   7.5 ms      | -61.5% (  2.6x faster)  |
| sequence_iteration.py|  92.9 ms        |  17.1 ms      | -81.5% (  5.4x faster)  |
| simple.py            | 101.4 ms        |  19.5 ms      | -80.7% (  5.2x faster)  |
| sort.py              |  92.4 ms        |  34.9 ms      | -62.2% (  2.6x faster)  |
| sum.py               |  19.6 ms        |   8.0 ms      | -59.2% (  2.5x faster)  |
| tuple_index.py       |  56.9 ms        |  12.9 ms      | -77.3% (  4.4x faster)  |
| vec.py               | 1.423  s        | 0.500  s      | -64.8% (  2.8x faster)  |
| __TOTAL__            | 9.863  s        | 2.678  s      | -72.9% (  3.7x faster)  |

### PyPy (TODO - Fix regressions)

| Benchmark            | PyPy v8.1.1     | TinyPy v0.4.0 | TinyPy vs PyPy          |
| -------------------- | --------------- | ------------- | ----------------------- |
| dict_0.py            |  93.9 ms        |  79.0 ms      | -15.9%                  |
| dict_1.py            | 140.2 ms        | 144.0 ms      | + 2.7%                  |
| dict_lookup.py       |  47.2 ms        |  14.2 ms      | -70.0% (  3.3x faster)  |
| escape_partial.py    |  39.1 ms        |   9.9 ms      | -74.6% (  3.9x faster)  |
| fib.py               | 117.4 ms        |   7.2 ms      | -93.9% ( 16.4x faster)  |
| float_arithmetic.py  |  42.9 ms        |  13.2 ms      | -69.2% (  3.2x faster)  |
| float_branches.py    |  40.7 ms        |  10.1 ms      | -75.3% (  4.1x faster)  |
| function_0.py        |  43.1 ms        |  12.1 ms      | -72.1% (  3.6x faster)  |
| function_1.py        |  43.8 ms        |  12.6 ms      | -71.2% (  3.5x faster)  |
| gc_live_heap.py      | 185.5 ms        |  51.0 ms      | -72.5% (  3.6x faster)  |
| inline_branches.py   |  43.3 ms        |  10.8 ms      | -75.0% (  4.0x faster)  |

| inline_builtins.py   |  58.5 ms        |  19.7 ms      | -87.6% (  8.0x faster)  |
| inline_expressions.py| 158.2 ms        |  19.7 ms      | -87.6% (  8.0x faster)  |
| leaf_calls.py        | 151.8 ms        |  31.8 ms      | -79.1% (  4.8x faster)  |
| list_sroa.py         | 118.9 ms        |  22.0 ms      | -81.5% (  5.4x faster)  |
| loop_0_if.py         | 215.0 ms        |  36.4 ms      | -83.1% (  5.9x faster)  |
| loop_0.py            | 138.5 ms        |  26.6 ms      | -80.8% (  5.2x faster)  |
| loop_1.py            | 248.6 ms        |  35.5 ms      | -85.7% (  7.0x faster)  |
| loop_2.py            | 294.4 ms        |  39.1 ms      | -86.7% (  7.5x faster)  |
| loop_3.py            | 1.092  s        | 0.139  s      | -87.2% (  7.8x faster)  |
| loop_4.py            | 157.9 ms        | 125.6 ms      | -20.4%                  |
| negation_float.py    | 122.3 ms        |  11.5 ms      | -90.6% ( 10.6x faster)  |
| negation_int.py      |  96.7 ms        |  11.9 ms      | -87.7% (  8.1x faster)  |
| nested_loops.py      | 135.9 ms        |  11.1 ms      | -91.8% ( 12.2x faster)  |
| numeric_redundancy.py| 179.8 ms        |  14.5 ms      | -92.0% ( 12.4x faster)  |
| primes.py            | 1.275  s        | 0.597  s      | -53.2% (  2.1x faster)  |
| recursive.py         |  19.5 ms        |   7.5 ms      | -61.5% (  2.6x faster)  |
| sequence_iteration.py|  92.9 ms        |  17.1 ms      | -81.5% (  5.4x faster)  |
| simple.py            | 101.4 ms        |  19.5 ms      | -80.7% (  5.2x faster)  |
| sort.py              |  92.4 ms        |  34.9 ms      | -62.2% (  2.6x faster)  |
| sum.py               |  19.6 ms        |   8.0 ms      | -59.2% (  2.5x faster)  |
| tuple_index.py       |  56.9 ms        |  12.9 ms      | -77.3% (  4.4x faster)  |
| vec.py               | 1.423  s        | 0.500  s      | -64.8% (  2.8x faster)  |
| __TOTAL__            | 9.863  s        | 2.678  s      | -72.9% (  3.7x faster)  |

(All benchmarks are measured with `hyperfine --warmup 2`)
