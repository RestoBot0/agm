#!/usr/bin/env python3
"""Runs the AGMtMC benchmark suite.

Every kernel under `benchmarks/programs` exists in four languages: AGMtMC,
Python, Node.js and C. The runner checks that all of them compute the same
answer, measures how long each one takes, and writes the result to
`benchmarks/RESULTS.md`.

The measurements are taken on a shared machine with two cores, so they
are noisy. Every language is therefore run several times and the median
is reported, and the machine's load is recorded alongside the numbers.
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
BASELINES = os.path.join(HERE, "baselines")
BUILD = os.path.join(ROOT, "build", "bench")

KERNELS = ["mandelbrot", "fib", "fir"]

# The parallel benchmark is only meaningful inside AGMtMC: the other
# languages have no equivalent construct, so there is nothing to compare
# it with. It is measured on its own.
PARALLEL = "parallel"
PARALLEL_SERIAL = "parallel_serial"

# How often each program is run, and how many of those runs are thrown
# away before the measurement starts.
REPEATS = 7
WARMUP = 2

# The languages that are compared. AGMtMC appears twice: once on the
# bytecode machine and once as a program that was compiled ahead of time.
LANGUAGES = [
    ("AGMtMC (bytecode)", "agmt"),
    ("AGMtMC (native)", "agmt-aot"),
    ("Python 3", "python"),
    ("Node.js", "node"),
    ("C (gcc -O2)", "c"),
]


def have(program):
    return shutil.which(program) is not None


def run_once(cmd):
    started = time.perf_counter()
    proc = subprocess.run(cmd, capture_output=True, text=True)
    elapsed = time.perf_counter() - started
    if proc.returncode != 0:
        raise RuntimeError("%s failed: %s" % (cmd, proc.stderr.strip()))
    return elapsed, proc.stdout.strip()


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


def build_c(name):
    src = os.path.join(PROGRAMS, name + ".c")
    out = os.path.join(BUILD, name + ".c.bin")
    os.makedirs(BUILD, exist_ok=True)
    subprocess.run(["cc", "-O2", "-std=c11", "-o", out, src], check=True)
    return out


def build_aot(name):
    src = os.path.join(PROGRAMS, name + ".agmt")
    out = os.path.join(BUILD, name + ".agmt.bin")
    os.makedirs(BUILD, exist_ok=True)
    subprocess.run([BIN, "build", src, "-o", out], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return out


def commands_for(name):
    """Returns the command of every language that is available here."""
    cmds = []
    cmds.append(("agmt", [BIN, "run", os.path.join(PROGRAMS, name + ".agmt")]))
    cmds.append(("agmt-aot", [build_aot(name)]))
    cmds.append(("python", [sys.executable, os.path.join(PROGRAMS, name + ".py")]))
    if have("node"):
        cmds.append(("node", ["node", os.path.join(PROGRAMS, name + ".js")]))
    cmds.append(("c", [build_c(name)]))
    return cmds


def measure(name):
    """Runs every language of a kernel and returns (answers, timings)."""
    answers = {}
    timings = {}
    for key, cmd in commands_for(name):
        for _ in range(WARMUP):
            run_once(cmd)
        samples = []
        answer = None
        for _ in range(REPEATS):
            elapsed, out = run_once(cmd)
            samples.append(elapsed)
            answer = out
        answers[key] = answer
        timings[key] = statistics.median(samples)
    return answers, timings


def check_answers(name, answers):
    """Every language must compute the same answer."""
    values = list(answers.values())
    reference = values[0]
    for key, value in answers.items():
        if not same_answer(reference, value):
            return "the answers differ: %s = %s, %s = %s" % (key, value, values[0], reference)
    return None


def save_baseline(name, answer):
    os.makedirs(BASELINES, exist_ok=True)
    path = os.path.join(BASELINES, name + ".txt")
    with open(path, "w") as f:
        f.write(answer + "\n")
    return path


def load_baseline(name):
    path = os.path.join(BASELINES, name + ".txt")
    if not os.path.exists(path):
        return None
    with open(path) as f:
        return f.read().strip()


def environment():
    load = os.getloadavg()[0]
    cpus = os.cpu_count()
    mem = "unknown"
    try:
        with open("/proc/meminfo") as f:
            for line in f:
                if line.startswith("MemTotal:"):
                    mem = "%.1f GiB" % (int(line.split()[1]) / 1024 / 1024)
                    break
    except OSError:
        pass
    return {
        "platform": platform.platform(),
        "python": platform.python_version(),
        "cpus": cpus,
        "memory": mem,
        "load": load,
    }


def parallel_shape():
    """Reads the size of the parallel benchmark out of its source."""
    calls = rounds = 0
    path = os.path.join(PROGRAMS, PARALLEL + ".agmt")
    try:
        with open(path) as handle:
            for line in handle:
                line = line.strip()
                if line.startswith("n ="):
                    calls = int(line.split("=")[1])
                elif line.startswith("rounds ="):
                    rounds = int(line.split("=")[1])
    except (OSError, ValueError):
        pass
    return calls, rounds


def measure_parallel():
    """Measures the serial and the parallel form of the same work."""
    out = {}
    for key, name in (("serial", PARALLEL_SERIAL), ("parallel", PARALLEL)):
        cmd = [BIN, "run", os.path.join(PROGRAMS, name + ".agmt")]
        for _ in range(WARMUP):
            run_once(cmd)
        samples = []
        answer = None
        for _ in range(REPEATS):
            elapsed, text = run_once(cmd)
            samples.append(elapsed)
            answer = text
        out[key] = (statistics.median(samples), answer)
    return out


def measure_throughput():
    """Measures how many instructions the machine executes per second."""
    cmd = [BIN, "run", os.path.join(PROGRAMS, "throughput.agmt")]
    for _ in range(WARMUP):
        run_once(cmd)
    samples = []
    instructions = 0
    for _ in range(REPEATS):
        elapsed, text = run_once(cmd)
        samples.append(elapsed)
        lines = text.splitlines()
        if len(lines) >= 2:
            instructions = int(lines[-1])
    seconds = statistics.median(samples)
    if seconds <= 0 or instructions <= 0:
        return None
    return instructions / seconds


def main():
    if not os.path.exists(BIN):
        print("agmtmc has not been built; run `make` first", file=sys.stderr)
        return 2

    env = environment()
    results = {}
    problems = []

    for name in KERNELS:
        answers, timings = measure(name)
        problem = check_answers(name, answers)
        if problem:
            problems.append("%s: %s" % (name, problem))
        baseline = load_baseline(name)
        if baseline is None:
            save_baseline(name, answers["agmt"])
        elif not same_answer(baseline, answers["agmt"]):
            problems.append("%s: the answer changed (was %s, now %s)"
                            % (name, baseline, answers["agmt"]))
        results[name] = (answers, timings)

    lines = []
    lines.append("# AGMtMC benchmark results")
    lines.append("")
    lines.append("Every kernel is written in four languages and must compute the")
    lines.append("same answer. The times are the median of %d runs after %d warm-up"
                 % (REPEATS, WARMUP))
    lines.append("runs, measured on the machine described below.")
    lines.append("")
    lines.append("## Machine")
    lines.append("")
    lines.append("| | |")
    lines.append("|---|---|")
    lines.append("| Platform | %s |" % env["platform"])
    lines.append("| Processors | %s |" % env["cpus"])
    lines.append("| Memory | %s |" % env["memory"])
    lines.append("| Load average at the start | %.2f |" % env["load"])
    lines.append("| Compiler | %s |" % cc_version())
    lines.append("")

    for name in KERNELS:
        answers, timings = results[name]
        lines.append("## %s" % name)
        lines.append("")
        lines.append("Answer: `%s`" % answers["agmt"])
        lines.append("")
        lines.append("| Language | Time | Relative |")
        lines.append("|---|---:|---:|")
        base = timings.get("agmt")
        for label, key in LANGUAGES:
            if key not in timings:
                continue
            t = timings[key]
            rel = t / base if base else 0.0
            lines.append("| %s | %.4f s | %.2fx |" % (label, t, rel))
        lines.append("")

    par = measure_parallel()
    serial_time, serial_answer = par["serial"]
    par_time, par_answer = par["parallel"]
    parallel_ok = same_answer(serial_answer.splitlines()[-1],
                               par_answer.splitlines()[-1])
    throughput = measure_throughput()
    lines.append("## The machine")
    lines.append("")
    if throughput:
        lines.append("The bytecode machine executes about **%.0f million instructions"
                     % (throughput / 1e6))
        lines.append("per second** on this host. Every other number in this file")
        lines.append("is a consequence of that rate.")
        lines.append("")

    lines.append("## parallel for")
    lines.append("")
    par_shape = parallel_shape()
    lines.append("Two programs that do exactly the same work: %d calls"
                 % par_shape[0])
    lines.append("of a loop with %d rounds each. `parallel_serial.agmt` runs" % par_shape[1])
    lines.append("them one after the other; `parallel.agmt` runs them inside a")
    lines.append("`parallel for` loop, which spreads them over the worker")
    lines.append("threads. They print the same answer (%s)."
                 % ("they agree" if parallel_ok else "THEY DO NOT AGREE"))
    lines.append("")
    lines.append("| Form | Time |")
    lines.append("|---|---:|")
    lines.append("| serial | %.4f s |" % serial_time)
    lines.append("| `parallel for` | %.4f s |" % par_time)
    lines.append("")
    if par_time > 0:
        lines.append("Speed-up: %.2fx on %d processors." %
                     (serial_time / par_time, env["cpus"]))
        lines.append("")

    lines.append("## Notes")
    lines.append("")
    lines.append("* The machine has %s processors, so the parallel loop in AGMtMC"
                 % env["cpus"])
    lines.append("  uses at most %s worker threads." % min(env["cpus"], 8))
    lines.append("* The numbers come from a shared machine. They are good enough to")
    lines.append("  compare the orders of magnitude, not to rank two close")
    lines.append("  languages.")
    lines.append("* `AGMtMC (native)` is the same program compiled ahead of time; it")
    lines.append("  skips the lexer, the parser and the compiler, and then runs on")
    lines.append("  the same virtual machine.")
    lines.append("* The native build is only a little faster than the interpreted")
    lines.append("  one, because the program spends nearly all of its time in the")
    lines.append("  machine and almost none in the front end. The ahead-of-time")
    lines.append("  step pays off for a short program, not for a long one.")
    lines.append("")
    lines.append("## Reproducing")
    lines.append("")
    lines.append("```")
    lines.append("cd agmtmc")
    lines.append("make")
    lines.append("python3 benchmarks/run_benchmarks.py")
    lines.append("```")
    lines.append("")
    lines.append("The runner checks that every language computes the same answer")
    lines.append("before it records a time, and it writes this file.")
    lines.append("")

    with open(os.path.join(HERE, "RESULTS.md"), "w") as f:
        f.write("\n".join(lines))

    print("wrote %s" % os.path.join(HERE, "RESULTS.md"))
    for name in KERNELS:
        answers, timings = results[name]
        parts = ["%s: %s" % (label, "%.4fs" % timings[key])
                 for label, key in LANGUAGES if key in timings]
        print("  %-12s %s" % (name, "  ".join(parts)))
    if not parallel_ok:
        problems.append("parallel: the parallel loop disagrees with the serial loop")

    if problems:
        print("")
        for p in problems:
            print("PROBLEM: %s" % p, file=sys.stderr)
        return 1
    return 0


def cc_version():
    try:
        out = subprocess.run(["cc", "--version"], capture_output=True, text=True).stdout
        return out.splitlines()[0]
    except OSError:
        return "unknown"


if __name__ == "__main__":
    sys.exit(main())
