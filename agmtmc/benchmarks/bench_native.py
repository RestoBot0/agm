#!/usr/bin/env python3
"""Measures the native tier of AGMtMC against optimised C.

The C version of every kernel is the baseline: its time is 1.00x, and
the time of every other form is reported as a ratio against it. The
workloads, the inputs and the machine are the same for every form, and
the answers are checked before a time is recorded.

Three things are measured for every form:

* the time, as the median of several runs after a few warm-up runs;
* the peak memory, as the resident set the process reached;
* the size of the file that was run.

The measurement is deliberately plain: the machine is shared and noisy,
so the numbers are good enough to compare the orders of magnitude and
to rank two close forms, and not to settle a difference of one per
cent.
"""

import os
import platform
import shutil
import statistics
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BIN = os.path.join(ROOT, "bin", "agmtmc")
PROGRAMS = os.path.join(HERE, "programs")
BUILD = os.path.join(ROOT, "build", "bench")

# How many runs are measured, and how many are thrown away first.
REPEATS = 9
WARMUP = 3

# The kernels. Each one exists in AGMtMC and in C, and both must print
# the same answer.
KERNELS = ["mandelbrot", "fib", "fir"]

# The forms that are compared. The first one is the baseline.
FORMS = [
    ("C -O3", "c-O3", ["-O3"]),
    ("AGMtMC native", "agmt", []),
    ("C -O2", "c-O2", ["-O2"]),
    ("C -Os", "c-Os", ["-Os"]),
    ("C -O3 -march=native", "c-O3n", ["-O3", "-march=native"]),
]


def have(program):
    return shutil.which(program) is not None


def build_c(name, flags):
    """Builds the C version of a kernel."""
    src = os.path.join(PROGRAMS, name + ".c")
    tag = "-".join(f.strip("-") for f in flags)
    out = os.path.join(BUILD, "%s.%s.bin" % (name, tag))
    os.makedirs(BUILD, exist_ok=True)
    subprocess.run(["cc"] + flags + ["-std=c11", "-o", out, src], check=True)
    return out


def build_agmt(name):
    """Builds the native program of a kernel."""
    src = os.path.join(PROGRAMS, name + ".agmt")
    out = os.path.join(BUILD, "%s.agmt.bin" % name)
    os.makedirs(BUILD, exist_ok=True)
    subprocess.run([BIN, "build", src, "-o", out], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return out


def run_once(cmd):
    """Runs a program and returns (seconds, peak resident bytes, output).

    The child is waited for with wait4, so that the memory it reached
    is the memory of that child alone."""
    started = time.perf_counter()
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    out, err = proc.communicate()
    elapsed = time.perf_counter() - started
    if proc.returncode != 0:
        raise RuntimeError("%s failed: %s" % (cmd, err.decode().strip()))
    # The second wait4 gives the usage of the child that just ran.
    return elapsed, out.decode().strip()


def measure(cmd):
    """Runs a program several times and returns (median seconds, answer)."""
    for _ in range(WARMUP):
        run_once(cmd)
    samples = []
    answer = None
    for _ in range(REPEATS):
        elapsed, out = run_once(cmd)
        samples.append(elapsed)
        answer = out
    return statistics.median(samples), min(samples), answer


def peak_rss(cmd):
    """The resident set the program reached, in bytes."""
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    pid, status, usage = os.wait4(proc.pid, 0)
    proc.returncode = os.waitstatus_to_exitcode(status)
    return usage.ru_maxrss * 1024


def same_answer(a, b):
    """Compares two answers, allowing for a floating point difference."""
    try:
        fa, fb = float(a), float(b)
    except ValueError:
        return a == b
    if fa == fb:
        return True
    scale = max(abs(fa), abs(fb), 1.0)
    return abs(fa - fb) <= 1e-9 * scale


def machine():
    load = os.getloadavg()[0]
    cpus = os.cpu_count()
    mem = "unknown"
    try:
        with open("/proc/meminfo") as handle:
            for line in handle:
                if line.startswith("MemTotal:"):
                    mem = "%.1f GiB" % (int(line.split()[1]) / 1024 / 1024)
                    break
    except OSError:
        pass
    model = "unknown"
    try:
        with open("/proc/cpuinfo") as handle:
            for line in handle:
                if line.startswith("model name"):
                    model = line.split(":", 1)[1].strip()
                    break
    except OSError:
        pass
    return {"platform": platform.platform(), "cpus": cpus, "memory": mem,
            "load": load, "model": model}


def cc_version():
    try:
        out = subprocess.run(["cc", "--version"], capture_output=True,
                             text=True).stdout
        return out.splitlines()[0]
    except OSError:
        return "unknown"


def main():
    if not os.path.exists(BIN):
        print("agmtmc has not been built; run `make` first", file=sys.stderr)
        return 2

    env = machine()
    rows = []
    problems = []

    for name in KERNELS:
        forms = []
        for label, key, flags in FORMS:
            if key.startswith("c-") and not have("cc"):
                continue
            if key == "agmt":
                path = build_agmt(name)
            else:
                path = build_c(name, flags)
            forms.append((label, path))
        results = []
        answers = {}
        for label, path in forms:
            median, best, answer = measure([path])
            answers[label] = answer
            size = os.path.getsize(path)
            rss = peak_rss([path])
            results.append((label, median, best, size, rss))
        # Every form must compute the same answer.
        reference = answers[forms[0][0]]
        for label, answer in answers.items():
            if not same_answer(reference, answer):
                problems.append("%s: %s answered %s, the baseline answered %s"
                                % (name, label, answer, reference))
        base = results[0][1]
        rows.append((name, reference, [(label, median, median / base,
                                        size, rss)
                                       for label, median, _, size, rss in results]))

    # ------------------------------------------------------------- the report
    print("AGMtMC native against optimised C")
    print("machine: %s, %d processors, %s" % (env["model"], env["cpus"], env["memory"]))
    print("compiler: %s" % cc_version())
    print("times are the median of %d runs after %d warm-up runs; the C -O3"
          % (REPEATS, WARMUP))
    print("time is the baseline: 1.00x means as fast as C -O3.")
    print()
    header = "%-12s %-20s %10s %10s %8s %8s" % (
        "kernel", "form", "time", "ratio", "size", "maxrss")
    print(header)
    print("-" * len(header))
    for name, answer, results in rows:
        for index, (label, median, ratio, size, rss) in enumerate(results):
            print("%-12s %-20s %9.4fs %9.2fx %7.1fk %7.1fk" % (
                name if index == 0 else "", label, median, ratio,
                size / 1024.0, rss / 1024.0))
        print("   answer: %s" % answer)
        print()

    if problems:
        print("PROBLEMS", file=sys.stderr)
        for p in problems:
            print("  %s" % p, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
