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
| Load average at the start | 0.80 |
| Compiler | cc (Debian 12.2.0-14+deb12u1) 12.2.0 |

## mandelbrot

Answer: `345336`

| Language | Time | Relative |
|---|---:|---:|
| AGMtMC (bytecode) | 0.1429 s | 1.00x |
| AGMtMC (native) | 0.0192 s | 0.13x |
| Python 3 | 0.0668 s | 0.47x |
| Node.js | 0.0298 s | 0.21x |
| C (gcc -O2) | 0.0023 s | 0.02x |

## fib

Answer: `75025`

| Language | Time | Relative |
|---|---:|---:|
| AGMtMC (bytecode) | 0.0442 s | 1.00x |
| AGMtMC (native) | 0.0127 s | 0.29x |
| Python 3 | 0.0187 s | 0.42x |
| Node.js | 0.0320 s | 0.72x |
| C (gcc -O2) | 0.0018 s | 0.04x |

## fir

Answer: `15583.625`

| Language | Time | Relative |
|---|---:|---:|
| AGMtMC (bytecode) | 0.0066 s | 1.00x |
| AGMtMC (native) | 0.0042 s | 0.64x |
| Python 3 | 0.0113 s | 1.71x |
| Node.js | 0.0305 s | 4.61x |
| C (gcc -O2) | 0.0012 s | 0.17x |

## The machine

The bytecode machine executes about **117 million instructions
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
| serial | 0.2277 s |
| `parallel for` | 0.1166 s |

Speed-up: 1.95x on 2 processors.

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
