# The execution model

AGMtMC is a hybrid language: the same program runs on a bytecode machine
or as a natively compiled program. This document describes what each
tier does, what they guarantee, and what they cost.

## 1. The pipeline

```
source  --lex-->  tokens  --parse-->  syntax tree  --compile-->  bytecode
                                          |
                          +---------------+---------------+
                          |                               |
                  bytecode machine                    machine code
```

The front end - the lexer and the parser - is the same in both cases. It
runs once, ahead of time for a native program, and at start-up for an
interpreted one. The compiler is not: the bytecode compiler writes
instructions for the machine, and the native backend writes machine
code.

```sh
agmtmc run  program.agmt              # interpret
agmtmc build program.agmt -o program  # compile ahead of time to a native binary
agmtmc dump program.agmt              # print the bytecode of a program
```

`agmtmc dump` is the quickest way to see what the compiler did with a
program: it prints every function, its instructions and its operands.

## 2. The bytecode machine

The machine is a stack machine with an explicit frame for every call.

* **Frames** hold the local slots of a call, the cells of the captured
  variables, the closure environment and the contract bindings.
* **Cells** hold the variables that a closure captures. Every closure that
  captures a name shares one cell, so a closure and its enclosing
  function always see the same value.
* **Globals** live in one table per module. The compiler turns every
  global name into a slot, so a global access is an array access rather
  than a search.
* **Arithmetic is checked.** An integer operation that would leave the
  range of a 64-bit signed integer raises an error.
* **Contracts are checked** on every call, unless the program is built
  with the checks turned off.

The machine counts the instructions it executes and the calls it makes.

## 3. The two tiers of a running program

Inside the machine a program runs in one of two tiers.

### Tier 0: generic dispatch

Every instruction is understood on its own. A binary operation is preceded
by the instruction that pushes its right operand, so a loop that adds a
constant executes three instructions per addition.

### Tier 1: specialised dispatch

The specialiser folds the constant operand of a binary operation into the
operation itself:

```
OP_CONST 3          OP_BIN_CONST (add, 3)
OP_ADD              OP_NOP
```

becomes one operation and a no-op instead of a push, a dispatch and a
dispatch. The specialised stream has exactly the same length and the same
program-counter mapping as the original, so it can replace the original
in a program that is already running: a saved program counter still points
at the same logical step, and a jump that lands on a folded instruction
computes the same value.

A function is only specialised once it has been called often enough to
pay for the work.

### Which tier runs

The runtime measures the workload in windows of 200 000 instructions. At
the end of a window it builds a feature vector from the workload it has
just seen - how dense the calls are, how dense the loops are, how often
the globals are read, how much arithmetic there was - and hands the
measured cost of the window to a recursive-least-squares filter.

The filter is the same one the AGM image codecs use to follow a slowly
changing signal. It fits a linear cost model to the windows it has seen,
with the tier as one of its features, and predicts what each tier would
cost on the workload that is running now. The runtime keeps the cheaper
tier. Every fourth decision it tries the other tier as well, so that the
filter keeps receiving measurements for it.

The policy is observable:

```python
stats = agm.stats()
stats["tier_name"]            # "generic" or "specialised"
stats["policy_measurements"]  # how many windows the filter has seen
stats["specialised_functions"]# how many functions moved to tier 1
```

A call picks its stream when it starts, so a function that is already
running keeps the stream it began with. The choice of tier never changes
the result of a program. It only changes how long the program takes.

The policy learner belongs to the whole program, so when several workers
drive it at the same time they take a lock: the filter and the tier switch
are never applied twice at once.

## 4. Ahead-of-time compilation

`agmtmc build` compiles the program to machine code and writes an
executable:

```sh
agmtmc build program.agmt -o program
```

The native backend turns the syntax tree into x86-64 code. Nothing of
the bytecode machine takes part in the run: the program is machine code
from the first instruction to the last. It links against the runtime
library `lib/libagmtmc_rt.so`, which the operating system loads for it,
and that library holds the services both tiers share - the values, the
arithmetic, the collections, the contracts and the builtins.

What this buys:

* the lexer, the parser and the compiler never run again;
* the program is one file that starts without reading or parsing
  anything;
* the code is machine code, so it runs at the speed of the machine
  rather than at the speed of an interpreter.

The values keep the layout they have in the interpreter - a payload and
a tag, sixteen bytes in all - so the two tiers share every runtime
service and the numbers they compute are the same numbers.

The native program and the interpreted program have the same behaviour:
the same output, the same error messages and the same exit status. The
differential suite under `tests/native/` checks this on every run, one
program at a time, comparing the output, the errors and the status.

One thing the native backend does not carry yet, and says so when it
meets it: the statistics of the bytecode machine. The parallel loops are
carried by both tiers: the typed tier lifts a `parallel for` body into a
synthetic function and runs it on the worker threads, and the general
tier does the same and parallelises an independent `for` loop on its
own. A program that uses the bytecode statistics is refused at build
time with a message that names the feature, rather than built into
something that would answer differently from the interpreter.

## 5. Memory

Values are reference counted and the counts are atomic, because a
`parallel for` loop shares the module's globals between its workers. A
collection is copied by reference when it is assigned; mutating it in one
name is visible through every other name that refers to it.

The instruction counters are *not* shared. Each machine counts its own
instructions and adds them to the context when it is finished, so two
workers never fight over one cache line. The work is counted once: the
serial and the parallel form of the same program report the same number
of instructions, and the test suite checks that.

A closure owns the cells it captured. A reference to the closure is not
a reference to the cells; the cells live as long as the closure does and
are released with it.

## 6. Errors

A runtime error stops the program. The message names the file and the
line, the program exits with status 1, and nothing after the error runs.
| Error                              | Cause                                    |
|------------------------------------|------------------------------------------|
| `contract violation: 'requires' failed` | a precondition does not hold         |
| `contract violation: 'ensures' failed`  | a postcondition does not hold         |
| `assertion failed`                 | an `assert` does not hold                |
| `arithmetic error`                 | a division by zero, or an overflow       |
| `cannot call a <type>`             | a call of something that is not callable |
| `unsupported operand types for '+'` | an operation on types that do not mix    |
| `name 'x' is not defined`          | a name that was never given a value      |

## 6b. The reader

`agmtmc repl` keeps one module and one context for the whole session.
The names that a line defines stay defined in the lines that follow, and
the globals of the module live in the context, so a line is executed
once and only once.

A block that is not finished is not an error: the parser reports that it
ran out of input, and the reader asks for the next line.

## 7. What is checked and what is proved

AGMtMC checks a great deal at run time: the contracts, the arithmetic
range, the type of an operation, the depth of the call stack. It does
**not** discharge the proof obligations that a compiler like Rattle
discharges ahead of time, and it does not claim that the checks it does
run are equivalent to a proof. The checks are run-time checks, and they
are checked again in the native build.

The difference matters: a Rattle-style proof says that a property holds
for every input, while a contract says that a property is verified for
every call that actually happens. The second is weaker, and much cheaper
to obtain.
