# PY-AOT

PY-AOT compiles a numeric subset of Python to native executables using LLVM.
A compiled program prints exactly what CPython prints for the same source, and
its loops run about as fast as the same loops written in C.

```python
n = int(input())
X = [0.0] * n
Y = [1.0] * n
for i in range(n):
    X[i] = i * 0.5
for i in range(n):
    Y[i] = 2.0 * X[i] + Y[i]
total = 0.0
for i in range(n):
    total = total + Y[i]
print("total:", total, Y[-1])
```

## Building

    sh tools/setup_llvm.sh  # once: downloads LLVM 15 into toolchain/
    make                    # builds build/pyaot and build/runtime.o
    make test

You also need Bison 3 and Flex 2.6. On macOS, install them with
`brew install bison flex`, since the Bison that ships with macOS is too old.

## Usage

    build/pyaot program.py             # writes ./program
    build/pyaot program.py -o out
    build/pyaot --remarks program.py   # shows which loops were vectorized

| option | |
|---|---|
| `-o <path>` | output file |
| `-c` | write an object file only |
| `-O0` … `-O3` | optimization level (default `-O3`) |
| `--emit-llvm` | also write the IR before and after optimization |
| `--remarks` | print what the loop vectorizer did with each loop |

## The language

Statements: assignment, `A = [v] * n`, `A[i] = e`, `print`, `if`/`elif`/`else`,
`while`, `for i in range(n)` and `pass`. Expressions: arithmetic, comparisons,
`and`/`or`/`not`, indexing, and `input()`, `int()`, `float()` and `len()`.

Types are `int` (64-bit), `float` and `bool`, and arrays hold ints or floats.
Each variable has one type for the whole program, inferred from everything
assigned to it (an int mixed with floats becomes a float). Strings can only be
printed or passed to `int()`/`float()`. `for` loops, `/`, negative indices and
`NameError` for unassigned variables all behave as in Python.

Where it differs from Python: ints wrap around at 64 bits, float division by
zero gives `inf` or `nan`, out-of-range indices are undefined behaviour (no
bounds checks, as in C or Numba), and a variable that holds both ints and
floats prints `0.0` where Python prints `0`.

Not supported: functions, `break`/`continue`, `%`, `//`, `**`, `+=`, chained
comparisons, other list forms, and `range()` with more than one argument.

## How it works

| stage | file | |
|---|---|---|
| parse | `src/lexer.l`, `src/parser.y` | indentation-aware lexer and an LALR(1) grammar; the tree is in `src/ast.h` |
| sema | `src/sema.cpp` | name resolution, type inference to a fixed point, type checking, definite assignment, index range analysis |
| irgen | `src/codegen.cpp` | LLVM IR generation |
| optimize, emit | `src/main.cpp` | LLVM's standard pipeline for the host CPU, then an object file |
| link | `src/runtime.c` | `main()`, printing and input, linked by the system C compiler |

The IR has no fast-math flags or vectorization hints, so floating-point math
keeps Python's evaluation order and results are bit-identical to CPython's.
LLVM vectorizes whatever it can prove safe. Floats print in the shortest form
that reads back as the same value, like Python's `repr()`.

Two things let array loops vectorize. First, Python's negative indices cost a
compare and a select on every access, which hides from LLVM that `A[i + 1]`
walks through memory in order. Inside `for i in range(n)`, until the body
assigns `i`, the range analysis knows that `i` is non-negative, so `A[i + c]`
with a literal `c >= 0` skips the wraparound. `sema.cpp` explains why this
stays correct even though ints wrap around at 64 bits. Second, PY-AOT turns
off one LLVM transformation, GVN's load PRE inside loops, which carries values
like `A[i + 2]` over to the next iteration in a form the vectorizer rejects.

## Tests

`make test` runs 65 checks from `tests/cases.txt`:

* **23 run tests**, compiled at `-O0` and `-O3`. Each is a valid Python
  program, and its output must match CPython's byte for byte, including any
  error message. Since floats print in round-trip form, matching output means
  bit-identical results.
* **36 error tests**, which must be rejected with the expected message.
* **5 IR tests**, which check the generated IR and vectorization.
* **A float-printing check** against `repr()` on 50,000 doubles: edge cases,
  powers of two, short decimals and random values, all from a fixed seed. Use
  `python3 tests/run_tests.py --float-count 300000` to check 300,000.

To run the suite against a compiler built with AddressSanitizer and
UndefinedBehaviorSanitizer:

    make clean
    make test CXXFLAGS="-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all" \
              LDFLAGS="-fsanitize=address,undefined"
    make clean

Any sanitizer report fails the test. All 65 checks pass with no reports, and
on Linux also with LeakSanitizer (macOS doesn't support it). Only PY-AOT's
own code is instrumented, not LLVM's libraries. On Linux, add `CXX=g++` if
your clang has no sanitizer runtime.

## Benchmarks

`make bench` compares PY-AOT with C, NumPy, Numba and CPython on three small
kernels: SAXPY, a dot product and a 1-D stencil. They cover common loop
patterns but aren't a benchmark suite, so they say how well these loops
compile, not how fast whole programs run [7].

How it measures:

* Inputs come from stdin and each repetition depends on the previous one, so
  no compiler can precompute or skip the work. Every result is checked
  against CPython's, and C uses `-O3 -ffp-contract=off` so it computes the
  same bits.
* Each kernel runs at five repetition counts, and the time per repetition is
  the slope of a least-squares fit, which removes start-up cost. This is
  Criterion's approach, and the fit's R² is reported too [1].
* There are 20 rounds after 2 warm-up rounds. Each round runs every
  implementation once in a random order, so drift in the machine affects all
  of them equally [2]. Native runs also get a random environment size,
  because memory layout alone can shift timings by several percent [3].
* Per kernel, the script reports the median with a distribution-free 95%
  confidence interval [4] and ratios to PY-AOT with bootstrap intervals [5].
  The summary across kernels is a geometric mean [6], also with a bootstrap
  interval.
* `--json results.json` saves every raw timing along with the environment
  and a hash of the sources. `--from-json results.json` rebuilds the same
  report from that file.

References:

1. criterion (Haskell benchmarking library). https://hackage.haskell.org/package/criterion
2. A. Abedi and T. Brecht. Conducting Repeatable Experiments in Highly Variable Cloud Computing Environments. ICPE 2017.
3. T. Mytkowicz et al. Producing Wrong Data Without Doing Anything Obviously Wrong! ASPLOS 2009.
4. T. Hoefler and R. Belli. Scientific Benchmarking of Parallel Computing Systems. SC15.
5. T. Kalibera and R. Jones. Rigorous Benchmarking in Reasonable Time. ISMM 2013.
6. P. J. Fleming and J. J. Wallace. How Not to Lie with Statistics: The Correct Way to Summarize Benchmark Results. CACM, 1986.
7. G. Heiser. Systems Benchmarking Crimes. https://gernot-heiser.org/benchmarking-crimes.html

## Results

These numbers come from `bench/results.txt`, with every raw timing in
`bench/results.json`. They were measured on an arm64 laptop running macOS,
plugged in with LLVM 15.0.7. Median time per element, in nanoseconds:

| kernel | PY-AOT | C | Numba | NumPy | CPython |
|---|---:|---:|---:|---:|---:|
| saxpy | 0.166 | 0.163 | 0.175 | 0.528 | 45.8 |
| dot | 0.697 | 0.697 | 0.700 | 0.028 | 39.0 |
| stencil | 0.154 | 0.199 | 0.156 | 0.834 | 103.5 |

Geometric mean over the three kernels of other time / PY-AOT time, with 95%
confidence intervals (above 1 means PY-AOT is faster):

| CPython | C | Numba | NumPy |
|---:|---:|---:|---:|
| 218 [214, 221] | 1.08 [1.07, 1.11] | 1.02 [1.01, 1.04] | 0.886 [0.875, 0.902] |

PY-AOT, C and Numba all match CPython's results exactly. NumPy wins the dot
product because `np.dot` calls BLAS, which adds the products in a different
order, so its result is close but not identical. Differences of a few percent
between PY-AOT, C and Numba are within what memory layout alone can cause [3],
so they are best read as on par; the one clear gap is the stencil, where C
takes 1.29 times as long. Every fit has an R² of at least 0.996, and
`python3 bench/bench.py --from-json bench/results.json` reproduces the report.

## Layout

    src/      compiler and runtime
    tests/    test runner and cases
    bench/    benchmark script, kernels and results
    tools/    LLVM setup script
