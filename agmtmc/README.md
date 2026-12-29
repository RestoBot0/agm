# AGMtMC

AGMtMC is the compiled/interpreted hybrid of the [AGM](../README.md) project.
It carries the Four Mathematical Pillars of AGM into a language that can be
run either on a bytecode machine or as a program that was compiled ahead of
time.

```python
# hello.agmt
def greet(name):
    requires len(name) > 0
    ensures ret != ""
    return "hello, " + name

print(greet("AGM"))
```

```sh
agmtmc run hello.agmt          # on the bytecode machine
agmtmc build hello.agmt -o hello   # ahead of time, to a native program
```

## The four pillars

| Pillar | In AGMtMC |
|--------|-----------|
| I - contracts | `requires` and `ensures` clauses, checked on every call |
| II - automatic differentiation | `agm.grad`, dual numbers carried through the arithmetic |
| III - a policy learner | a recursive-least-squares filter that chooses the execution tier |
| IV - a reversible wavelet | `agm.pack` and `agm.unpack` |

The pillars are documented in [docs/PILLARS.md](docs/PILLARS.md).

## Building

```sh
cd agmtmc
make            # builds bin/agmtmc
make runtime    # builds lib/libagmtmc_rt.a, lib/libagmtmc_rt.so and lib/agmstub
make test       # runs the test suite
make bench      # runs the benchmarks and rewrites benchmarks/RESULTS.md
```

The build needs a C11 compiler, POSIX threads and libm. Nothing else.

`make runtime` is optional. When `lib/libagmtmc_rt.a` exists, `agmtmc
build` links the generated program against that archive; when it does
not, the runtime is compiled from source instead. The program that comes
out is the same either way. `make runtime` also builds the shared library
`lib/libagmtmc_rt.so` and the static host `lib/agmstub` that the typed
tier (below) writes typed programs into.

## The command line

```
agmtmc run <file.agmt> [--entry NAME] [--stats]   run a program
agmtmc build <file.agmt> -o <out>                 compile ahead of time
agmtmc check <file.agmt>                          parse and compile only
agmtmc dump <file.agmt>                           print the bytecode
agmtmc repl                                       interactive session
agmtmc test <file.agmt>...                        run test files
agmtmc version
```

## The two native tiers

`agmtmc build` first tries the **typed tier** (`src/native_fast.c`):
when every value has one static type (int, float, bool, list of int or
of float), locals live in registers, nothing is boxed, and integer
overflow and list bounds are still checked. Anything else (strings as
values, dictionaries, closures, contracts, default arguments, module
imports, functions reading globals, a name that may be read before it
is assigned) is refused, and the **general tier** takes it. Refusing is
always safe; guessing a type never is. `AGMT_NO_FAST=1` forces the
general tier; `AGMT_DUMP_TYPES=1` says why a program was refused.

Typed programs are written into a static host (`lib/agmstub`, built by
`make runtime`; `AGMT_NO_STATIC=1` to skip), so they start without a
dynamic loader. On a machine with AVX-512, counted loops whose only
shared state is an integer sum run eight lanes at a time (`AGMT_NO_SIMD=1`
to skip); such a binary needs AVX-512 to run. Pure one-argument recursion
is unfolded two levels and repeated calls are computed once.

The general tier (`src/native.c`) writes a whole value for every name
and every temporary, and carries the full type inference, the checked
arithmetic and the interpreter-compatible handling of unassigned locals
and undefined globals.

## Running library code on the native kernels

The `native` module (`src/accel.c`) is the offloading surface for
existing library code. A library such as NumPy or PyTorch is written in
Python for its control flow but hands its buffers to a compiled backend
(C, C++, CUDA) for the heavy maths. That backend is what this module
replaces: the library's Python-level control flow runs unchanged inside
AGM, and where it would call into C it calls a kernel here instead. The
library is not translated, not rewritten, and not merely wrapped -- only
the acceleration call is redirected, and the maths runs as native AGMtMC
machine code.

```python
import native

native.sum(xs)            # the sum of a list of numbers
native.mean(xs)           # the mean of a list of numbers
native.dot(a, b)          # the dot product of two lists of numbers
native.scale(xs, k)       # xs[i] = xs[i] * k, in place
native.scaled_add(a, b)   # a[i] = a[i] + b[i], in place
```

The kernels are plain C, so they are reachable from both tiers and the
two agree on every answer. Offloading a reduction or a dot product to a
kernel is several times faster than running the same loop in the
interpreter, and the gain grows with the size of the buffer.

## The reader

`agmtmc repl` is a session on the bytecode machine. It keeps one module
and one context for the whole session, so a name that a line defines is
still defined in the lines that follow, and a line is executed once and
only once.

```python
agmtmc> x = 41
agmtmc> x + 1
42
agmtmc> def twice(n):
   ...:     return n * 2
   ...:
agmtmc> twice(x)
82
```

A block that is not finished is not an error: the reader asks for the
next line until the block is complete. An expression shows its value,
the way a reader is expected to.

## What the machine measures

`agm.stats()` reports what the run did: the instructions the machine
executed, the calls it made, the wall-clock time and the decisions the
policy learner took. The instruction counter counts the work once, so
the serial and the parallel form of the same work report the same
number. The full list of keys is in
[docs/SPECIFICATION.md](docs/SPECIFICATION.md#7-the-agm-module).

## The documentation

| Document | What it holds |
|----------|---------------|
| [docs/SPECIFICATION.md](docs/SPECIFICATION.md) | the language: lexical structure, types, expressions, statements |
| [docs/SEMANTICS.md](docs/SEMANTICS.md) | the execution model: the machine, the tiers, the ahead-of-time path |
| [docs/CONTRACTS.md](docs/CONTRACTS.md) | the contract system, and what a contract is not |
| [docs/PILLARS.md](docs/PILLARS.md) | the Four Mathematical Pillars |
| [benchmarks/RESULTS.md](benchmarks/RESULTS.md) | the measured numbers, and how to reproduce them |

## What the language does not do

It is worth being clear about the edges:

* **The contracts are run-time checks, not proofs.** AGMtMC verifies a
  property for every call that happens. It does not discharge a proof
  obligation ahead of time the way a compiler in the style of Rattle does.
* **The ahead-of-time path writes machine code.** A native AGMtMC
  program skips the lexer, the parser and the compiler, and runs as
  machine code: no bytecode machine takes part in the run. Two features
  are not in it yet, and it refuses a program that uses them rather than
  answering differently from the interpreter: the parallel loops, and the
  statistics of the bytecode machine.
* **The typed tier is a subset, not a guess.** It compiles only a
  program whose every value has one static type, and refuses anything
  outside that subset; it never guesses a type. The general tier
  writes every other program, with the same answers as the interpreter.
* **A `parallel for` loop copies the globals it reads.** A name that the
  body writes to is local to the iteration, unless the body declares it
  `global`. There is no synchronised reduction.

## The tests

`tests/run_tests.py` runs everything:

* the language tests under `tests/`;
* the negative tests under `tests/fail/`, which must be rejected with the
  right message;
* an ahead-of-time build of `tests/aot_sample.agmt`, whose output and exit
  status must match the interpreter;
* a session on the reader, which must keep its names, run a block of
  several lines and show the value of an expression;
* the instruction counters of `tests/count_serial.agmt` and
  `tests/count_parallel.agmt`, which must agree: the work is counted
  once, whether it runs on one thread or on several;
* every example under `examples/`.

`tests/difftest.py` runs the differential suite: every program under
`tests/native/` is run by the interpreter and by the native program the
backend writes, and the two must agree on the output, on the errors and
on the exit status.

`tests/sanitize.sh` runs the sweep of the sanitizers: the suite is built
once with the address and the undefined behaviour sanitizer and once
with the thread sanitizer, and both suites run against each build. The
plain build is put back at the end.

```sh
cd agmtmc
make && python3 tests/run_tests.py
python3 tests/difftest.py
./tests/sanitize.sh
```
