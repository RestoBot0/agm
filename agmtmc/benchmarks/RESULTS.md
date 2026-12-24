# AGMtMC benchmark results

Every kernel is written in four languages and must compute the
same answer. The times are the median of 7 runs after 2 warm-up
runs, measured on the machine described below.

## Machine

| | |
|---|---|
| Platform | Linux-6.1.158+-x86_64-with-glibc2.36 |
| Processors | 2 |
| Memory | 3.8 GiB |
| Load average at the start | 0.41 |
| Compiler | cc (Debian 12.2.0-14+deb12u1) 12.2.0 |

## mandelbrot

Answer: `345336`

| Language | Time | Relative |
|---|---:|---:|
| AGMtMC (bytecode) | 0.1842 s | 1.00x |
| AGMtMC (native) | 0.1840 s | 1.00x |
| Python 3 | 0.0683 s | 0.37x |
| Node.js | 0.0337 s | 0.18x |
| C (gcc -O2) | 0.0024 s | 0.01x |

## fib

Answer: `75025`

| Language | Time | Relative |
|---|---:|---:|
| AGMtMC (bytecode) | 0.0502 s | 1.00x |
| AGMtMC (native) | 0.0506 s | 1.01x |
| Python 3 | 0.0192 s | 0.38x |
| Node.js | 0.0336 s | 0.67x |
| C (gcc -O2) | 0.0013 s | 0.03x |

## fir

Answer: `15583.625`

| Language | Time | Relative |
|---|---:|---:|
| AGMtMC (bytecode) | 0.0101 s | 1.00x |
| AGMtMC (native) | 0.0079 s | 0.78x |
| Python 3 | 0.0115 s | 1.14x |
| Node.js | 0.0302 s | 3.00x |
| C (gcc -O2) | 0.0011 s | 0.11x |

## The machine

The bytecode machine executes about **88 million instructions
per second** on this host. Every other number in this file
is a consequence of that rate.

## parallel for

Two programs that do exactly the same work: 8 calls
of a loop with 120000 rounds each. `parallel_serial.agmt` runs
them one after the other; `parallel.agmt` runs them inside a
`parallel for` loop, which spreads them over the worker
threads. They print the same answer (they agree).

| Form | Time |
|---|---:|
| serial | 0.2961 s |
| `parallel for` | 0.1453 s |

Speed-up: 2.04x on 2 processors.

## Notes

* The machine has 2 processors, so the parallel loop in AGMtMC
  uses at most 2 worker threads.
* The numbers come from a shared machine. They are good enough to
  compare the orders of magnitude, not to rank two close
  languages.
* `AGMtMC (native)` is the same program compiled ahead of time; it
  skips the lexer, the parser and the compiler, and then runs on
  the same virtual machine.
* The native build is only a little faster than the interpreted
  one, because the program spends nearly all of its time in the
  machine and almost none in the front end. The ahead-of-time
  step pays off for a short program, not for a long one.

## Reproducing

```
cd agmtmc
make
python3 benchmarks/run_benchmarks.py
```

The runner checks that every language computes the same answer
before it records a time, and it writes this file.
