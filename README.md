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

## Installation

You need:

+ Bun
+ NPM

```bash
npm run build:tinypy:pgo:gcc/clang/win
```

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
| Destructuring   | `x, y = my_dict.values()`       | ✅       |

## Performance

### CPython

| Benchmark            | CPython v3.15.2 | TinyPy v0.4.0 | TinyPy vs CPython       |
| -------------------- | --------------- | ------------- | ----------------------- |
| descriptors.py       |  57.3 ms        |   9.4 ms      | -83.6% (  6.1x faster)  |
| dict_0.py            | 212.8 ms        |  79.5 ms      | -62.6% (  2.7x faster)  |
| dict_1.py            | 292.7 ms        | 123.2 ms      | -57.9% (  2.4x faster)  |
| dict_lookup.py       |  80.8 ms        |  14.5 ms      | -82.0% (  5.6x faster)  |
| escape_partial.py    | 107.6 ms        |  10.0 ms      | -90.7% ( 10.8x faster)  |
| fib.py               | 845.0 ms        |   7.1 ms      | -99.2% (118.5x faster)  |
| float_arithmetic.py  | 110.6 ms        |  13.0 ms      | -88.2% (  8.5x faster)  |
| float_branches.py    |  97.7 ms        |   9.9 ms      | -89.8% (  9.8x faster)  |
| function_0.py        | 695.2 ms        |  11.8 ms      | -98.3% ( 58.8x faster)  |
| function_1.py        | 749.8 ms        |  12.1 ms      | -98.4% ( 61.8x faster)  |
| gc_live_heap.py      | 243.6 ms        |  47.5 ms      | -80.5% (  5.1x faster)  |
| inline_branches.py   | 126.2 ms        |  10.5 ms      | -91.6% ( 12.0x faster)  |
| inline_builtins.py   |  87.4 ms        |  19.7 ms      | -77.2% (  4.4x faster)  |
| inline_expressions.py| 158.2 ms        |   9.9 ms      | -93.7% ( 15.9x faster)  |
| leaf_calls.py        | 150.8 ms        |   9.2 ms      | -93.9% ( 16.4x faster)  |
| list_sroa.py         | 121.0 ms        |   9.1 ms      | -92.5% ( 13.3x faster)  |
| loop_0_if.py         | 210.5 ms        |  11.9 ms      | -94.4% ( 17.7x faster)  |
| loop_0.py            | 134.0 ms        |  12.0 ms      | -91.0% ( 11.1x faster)  |
| loop_1.py            | 236.8 ms        |  11.7 ms      | -95.1% ( 20.2x faster)  |
| loop_2.py            | 304.9 ms        |  11.8 ms      | -96.1% ( 25.7x faster)  |
| loop_3.py            | 1.071  s        | 0.029  s      | -97.3% ( 36.5x faster)  |
| loop_4.py            | 150.2 ms        | 108.6 ms      | -27.7%                  |
| negation_float.py    | 122.3 ms        |  11.5 ms      | -90.6% ( 10.6x faster)  |
| negation_int.py      |  97.1 ms        |  10.5 ms      | -89.2% (  9.3x faster)  |
| nested_loops.py      | 135.9 ms        |  11.1 ms      | -91.8% ( 12.2x faster)  |
| numeric_redundancy.py| 179.8 ms        |  14.5 ms      | -92.0% ( 12.4x faster)  |
| primes.py            | 1.287  s        | 0.563  s      | -56.3% (  2.3x faster)  |
| recursive.py         |  19.5 ms        |   7.5 ms      | -61.5% (  2.6x faster)  |
| sequence_iteration.py|  92.9 ms        |  17.1 ms      | -81.5% (  5.4x faster)  |
| simple.py            | 101.4 ms        |  19.5 ms      | -80.7% (  5.2x faster)  |
| sort.py              |  93.0 ms        |  27.7 ms      | -70.2% (  3.4x faster)  |
| sum.py               |  20.2 ms        |   7.7 ms      | -62.1% (  2.6x faster)  |
| tuple_index.py       |  57.7 ms        |   9.8 ms      | -83.1% (  5.9x faster)  |
| vec.py               | 1.401  s        | 0.019  s      | -98.6% ( 72.6x faster)  |
| __TOTAL__            |                 |               | 9.74x faster            |

### PyPy

| Benchmark            | PyPy v8.1.1     | TinyPy v0.4.0 | TinyPy vs PyPy          |
| -------------------- | --------------- | ------------- | ----------------------- |
| descriptors.py       |  38.3 ms        |   9.4 ms      | -75.4% (  4.1x faster)  |
| dict_0.py            |  93.9 ms        |  79.0 ms      | -15.9%                  |
| dict_1.py            | 140.9 ms        | 123.5 ms      | -12.4%                  |
| dict_lookup.py       |  47.2 ms        |  14.2 ms      | -70.0% (  3.3x faster)  |
| escape_partial.py    |  39.1 ms        |   9.9 ms      | -74.6% (  3.9x faster)  |
| fib.py               | 117.4 ms        |   7.2 ms      | -93.9% ( 16.4x faster)  |
| float_arithmetic.py  |  42.9 ms        |  13.2 ms      | -69.2% (  3.2x faster)  |
| float_branches.py    |  40.7 ms        |  10.1 ms      | -75.3% (  4.1x faster)  |
| function_0.py        |  43.1 ms        |  12.1 ms      | -72.1% (  3.6x faster)  |
| function_1.py        |  43.8 ms        |  12.6 ms      | -71.2% (  3.5x faster)  |
| gc_live_heap.py      | 185.5 ms        |  51.0 ms      | -72.5% (  3.6x faster)  |
| inline_branches.py   |  43.3 ms        |  10.8 ms      | -75.0% (  4.0x faster)  |
| inline_builtins.py   |  58.5 ms        |  19.7 ms      | -66.4% (  3.0x faster)  |
| inline_expressions.py|  40.4 ms        |   9.8 ms      | -75.7% (  4.1x faster)  |
| leaf_calls.py        |  39.7 ms        |   9.2 ms      | -76.8% (  4.3x faster)  |
| list_sroa.py         |  39.6 ms        |   9.2 ms      | -76.7% (  4.3x faster)  |
| loop_0_if.py         |  41.7 ms        |  11.7 ms      | -71.8% (  3.6x faster)  |
| loop_0.py            |  41.0 ms        |  11.8 ms      | -71.1% (  3.5x faster)  |
| loop_1.py            |  43.2 ms        |  11.6 ms      | -73.2% (  3.7x faster)  |
| loop_2.py            |  42.7 ms        |  11.7 ms      | -72.5% (  3.6x faster)  |
| loop_3.py            |  61.1 ms        |  28.9 ms      | -52.7% (  2.1x faster)  |
| loop_4.py            | 228.5 ms        | 110.3 ms      | -51.7% (  2.1x faster)  |
| negation_float.py    |  41.0 ms        |  10.9 ms      | -73.6% (  3.8x faster)  |
| negation_int.py      |  39.9 ms        |  10.0 ms      | -75.0% (  4.0x faster)  |
| nested_loops.py      |  42.4 ms        |  11.1 ms      | -73.8% (  3.8x faster)  |
| numeric_redundancy.py|  45.0 ms        |  14.3 ms      | -68.2% (  3.1x faster)  |
| primes.py            | 563.1 ms        | 564.3 ms      | + 0.2%                  |
| recursive.py         |  36.2 ms        |   7.8 ms      | -78.4% (  4.6x faster)  |
| sequence_iteration.py|  45.4 ms        |  17.3 ms      | -62.0% (  2.6x faster)  |
| simple.py            |  53.5 ms        |  19.5 ms      | -61.2% (  2.6x faster)  |
| sort.py              |  92.5 ms        |  28.4 ms      | -69.3% (  3.3x faster)  |
| sum.py               |  37.6 ms        |   7.8 ms      | -79.2% (  4.8x faster)  |
| tuple_index.py       |  40.3 ms        |  10.0 ms      | -75.1% (  4.0x faster)  |
| vec.py               |  81.4 ms        |  19.0 ms      | -76.6% (  4.3x faster)  |
| __TOTAL__            |                 |               | 3.36x faster            |

(All benchmarks are measured with `hyperfine --warmup 2`)
