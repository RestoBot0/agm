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
| Load average at the start | 0.45 |
| Compiler | cc (Debian 12.2.0-14+deb12u1) 12.2.0 |

## mandelbrot

Answer: `345336`

| Language | Time | Relative |
|---|---:|---:|
| AGMtMC (bytecode) | 0.1075 s | 1.00x |
| AGMtMC (native) | 0.0015 s | 0.01x |
| Python 3 | 0.0454 s | 0.42x |
| Node.js | 0.0262 s | 0.24x |
| C (gcc -O2) | 0.0020 s | 0.02x |

## fib

Answer: `75025`

| Language | Time | Relative |
|---|---:|---:|
| AGMtMC (bytecode) | 0.0351 s | 1.00x |
| AGMtMC (native) | 0.0010 s | 0.03x |
| Python 3 | 0.0177 s | 0.50x |
| Node.js | 0.0248 s | 0.71x |
| C (gcc -O2) | 0.0011 s | 0.03x |

## fir

Answer: `15583.625`

| Language | Time | Relative |
|---|---:|---:|
| AGMtMC (bytecode) | 0.0054 s | 1.00x |
| AGMtMC (native) | 0.0009 s | 0.17x |
| Python 3 | 0.0103 s | 1.91x |
| Node.js | 0.0273 s | 5.02x |
| C (gcc -O2) | 0.0013 s | 0.24x |

## The machine

The bytecode machine executes about **150 million instructions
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
| serial | 0.1590 s |
| `parallel for` | 0.0911 s |

Speed-up: 1.74x on 2 processors.

## Notes

* The machine has 2 processors, so the parallel loop in AGMtMC
  uses at most 2 worker threads.
* The numbers come from a shared machine. They are good enough to
  compare the orders of magnitude, not to rank two close
  languages.
* `AGMtMC (native)` is the same program compiled ahead of time by
  the native backend: it is written out as machine code, so no
  lexer, parser, compiler or bytecode machine takes part in the
  run. The program links against the runtime library the
  operating system loads for it.
* The parallel loop is measured on the bytecode tier only: the
  native backend does not carry the parallel loops yet.

## Reproducing

```
cd agmtmc
make
python3 benchmarks/run_benchmarks.py
```

The runner checks that every language computes the same answer
before it records a time, and it writes this file.
