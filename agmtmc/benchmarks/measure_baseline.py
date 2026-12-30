#!/usr/bin/env python3
"""Measures the AOT-native times of the benchmark programs.

Used to check the performance guard: the fast-tier parallelism must not
make fib/fir/mandelbrot slower. Prints median-of-N elapsed seconds for
each program, both bytecode and AOT-native.
"""
import os, statistics, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BIN = os.path.join(ROOT, "bin", "agmtmc")
PROGRAMS = os.path.join(HERE, "programs")
BUILD = os.path.join(ROOT, "build", "bench")

REPEATS = 7
WARMUP = 2
NAMES = sys.argv[1:] or ["fib", "fir", "mandelbrot", "parallel", "parallel_serial"]


def build_aot(name):
    src = os.path.join(PROGRAMS, name + ".agmt")
    out = os.path.join(BUILD, name + ".agmt.bin")
    os.makedirs(BUILD, exist_ok=True)
    subprocess.run([BIN, "build", src, "-o", out], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return out


def run_once(cmd):
    t = time.perf_counter()
    p = subprocess.run(cmd, capture_output=True, text=True)
    e = time.perf_counter() - t
    if p.returncode != 0:
        raise RuntimeError("%s failed: %s" % (cmd, p.stderr.strip()))
    return e, p.stdout.strip()


def measure(name, cmd):
    for _ in range(WARMUP):
        run_once(cmd)
    s = []
    ans = None
    for _ in range(REPEATS):
        e, o = run_once(cmd)
        s.append(e)
        ans = o
    return statistics.median(s), ans


for name in NAMES:
    aot = build_aot(name)
    bt, ba = measure(name, [BIN, "run", os.path.join(PROGRAMS, name + ".agmt")])
    nt, na = measure(name, [aot])
    print("%-16s bytecode=%.4fs  native=%.4fs  ans=%s" % (name, bt, nt, na))
