#!/usr/bin/env python3
"""Runs the AGMtMC test suite.

Every test is an AGMtMC program under `tests/`. A test passes when the
program exits with status zero, prints nothing on the error stream and
prints its marker line - "name: ok" - on the standard output.

The suite also contains *negative* tests: programs that must fail. A
negative test passes when the program exits with a non-zero status and the
error stream mentions the expected text.
"""

import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BIN = os.path.join(ROOT, "bin", "agmtmc")
EXAMPLES = os.path.join(ROOT, "examples")

# (file, marker that the program must print)
POSITIVE = [
    ("lexer.agmt", "lexer/parser: ok"),
    ("vm.agmt", "vm: ok"),
    ("contracts.agmt", "contracts: ok"),
    ("pillars.agmt", "pillars: ok"),
    ("parallel.agmt", "parallel: ok"),
    ("tiers.agmt", "tiers: ok"),
    ("stats.agmt", "stats: ok"),
]

# (file, text that the error stream must mention)
NEGATIVE = [
    ("fail/contract_requires.agmt", "contract violation"),
    ("fail/contract_requires_first.agmt", "contract violation"),
    ("fail/contract_ensures.agmt", "contract violation"),
    ("fail/assertion.agmt", "assertion failed"),
    ("fail/division_by_zero.agmt", "arithmetic error"),
    ("fail/list_product.agmt", "cannot be multiplied"),
    ("fail/unknown_name.agmt", "not defined"),
    ("fail/syntax.agmt", "expected parameter name"),
]


def run(path, extra=None):
    cmd = [BIN, "run", path]
    if extra:
        cmd += extra
    started = time.time()
    proc = subprocess.run(cmd, capture_output=True, text=True)
    return proc, time.time() - started


def check_positive(name, marker):
    path = os.path.join(HERE, name)
    if not os.path.exists(path):
        return False, "missing test file"
    proc, elapsed = run(path)
    if proc.returncode != 0:
        return False, "exit status %d: %s" % (proc.returncode, proc.stderr.strip())
    if proc.stderr.strip():
        return False, "unexpected error output: %s" % proc.stderr.strip()
    if marker not in proc.stdout:
        return False, "missing marker %r" % marker
    return True, "%.2fs" % elapsed


def check_negative(name, needle):
    path = os.path.join(HERE, name)
    if not os.path.exists(path):
        return False, "missing test file"
    proc, _ = run(path)
    if proc.returncode == 0:
        return False, "the program was expected to fail"
    if needle not in proc.stderr:
        return False, "expected %r in the error output, got %r" % (needle, proc.stderr.strip())
    return True, "rejected as expected"


def main():
    if not os.path.exists(BIN):
        print("agmtmc has not been built; run `make` first", file=sys.stderr)
        return 2

    failures = 0
    total = 0

    print("AGMtMC test suite")
    print("-" * 60)
    for name, marker in POSITIVE:
        total += 1
        ok, detail = check_positive(name, marker)
        if ok:
            print("  PASS  %-28s %s" % (name, detail))
        else:
            failures += 1
            print("  FAIL  %-28s %s" % (name, detail))

    for name, needle in NEGATIVE:
        total += 1
        ok, detail = check_negative(name, needle)
        if ok:
            print("  PASS  %-28s %s" % (name, detail))
        else:
            failures += 1
            print("  FAIL  %-28s %s" % (name, detail))

    # The ahead-of-time backend must produce a program with the same
    # behaviour as the interpreted one.
    total += 1
    ok, detail = check_aot()
    if ok:
        print("  PASS  %-28s %s" % ("aot", detail))
    else:
        failures += 1
        print("  FAIL  %-28s %s" % ("aot", detail))

    # The reader keeps the names it defined, runs a block of several
    # lines and shows the value of an expression.
    total += 1
    ok, detail = check_repl()
    if ok:
        print("  PASS  %-28s %s" % ("repl", detail))
    else:
        failures += 1
        print("  FAIL  %-28s %s" % ("repl", detail))

    # The instruction counter must count the work once, whether it runs
    # on one thread or on several.
    total += 1
    ok, detail = check_instruction_counts()
    if ok:
        print("  PASS  %-28s %s" % ("instruction count", detail))
    else:
        failures += 1
        print("  FAIL  %-28s %s" % ("instruction count", detail))

    # Every example must run to completion.
    for name in sorted(os.listdir(EXAMPLES)) if os.path.isdir(EXAMPLES) else []:
        if not name.endswith(".agmt"):
            continue
        total += 1
        ok, detail = check_example(name)
        if ok:
            print("  PASS  %-28s %s" % ("examples/" + name, detail))
        else:
            failures += 1
            print("  FAIL  %-28s %s" % ("examples/" + name, detail))

    print("-" * 60)
    if failures:
        print("%d of %d tests failed" % (failures, total))
        return 1
    print("all %d tests passed" % total)
    return 0


def check_example(name):
    path = os.path.join(EXAMPLES, name)
    proc, elapsed = run(path)
    if proc.returncode != 0:
        return False, "exit status %d: %s" % (proc.returncode, proc.stderr.strip())
    if proc.stderr.strip():
        return False, "unexpected error output: %s" % proc.stderr.strip()
    return True, "%.2fs" % elapsed


def counted_instructions(name):
    """Runs a program that reports its instruction count."""
    path = os.path.join(HERE, name)
    proc = subprocess.run([BIN, "run", path], capture_output=True, text=True)
    if proc.returncode != 0:
        return None
    for line in proc.stdout.splitlines():
        if line.startswith("instructions:"):
            try:
                return int(line.split(":", 1)[1].strip())
            except ValueError:
                return None
    return None


def check_instruction_counts():
    """The serial and the parallel form must cost the same instructions.

    The workers of a `parallel for` loop are counted once, so the two
    numbers stay within a percent of each other. A machine that counted
    the workers twice, or that counted them per thread and then again on
    the parent, would report twice the work.
    """
    serial = counted_instructions("count_serial.agmt")
    parallel = counted_instructions("count_parallel.agmt")
    if serial is None or parallel is None:
        return False, "a counting program did not report its instructions"
    if serial <= 0:
        return False, "the serial program counted %d instructions" % serial
    difference = abs(parallel - serial)
    if difference * 100 > serial:
        return False, ("the parallel form counted %d instructions, the serial "
                       "form %d" % (parallel, serial))
    return True, ("%d instructions serial, %d in parallel (%.2f%% apart)"
                  % (serial, parallel, 100.0 * difference / serial))


def check_repl():
    """Runs a scripted session and checks what the reader printed."""
    session = (
        "x = 41\n"
        "x + 1\n"
        "def twice(n):\n"
        "    return n * 2\n"
        "twice(x)\n"
        "if x > 40:\n"
        "    print('big')\n"
        "\n"
    )
    proc = subprocess.run([BIN, "repl"], input=session, capture_output=True, text=True)
    if proc.returncode != 0:
        return False, "the reader exited with %d" % proc.returncode
    out = proc.stdout
    if "42" not in out:
        return False, "the reader did not show the value of an expression"
    if "82" not in out:
        return False, "the reader lost the name it defined earlier"
    if "big" not in out:
        return False, "the reader did not run the block"
    if out.count("big") != 1:
        return False, "the reader ran the block more than once"
    return True, "the session kept its names and its blocks"


def check_aot():
    src = os.path.join(HERE, "aot_sample.agmt")
    if not os.path.exists(src):
        return False, "missing test file"
    out = os.path.join(ROOT, "build", "aot_sample")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    build = subprocess.run([BIN, "build", src, "-o", out], capture_output=True, text=True)
    if build.returncode != 0:
        return False, "the ahead-of-time build failed: %s" % build.stderr.strip()
    interp = subprocess.run([BIN, "run", src], capture_output=True, text=True)
    # The native program is machine code: the sweep of the sanitizers
    # hands it the runtime of the sanitizer through AGMT_NATIVE_PRELOAD.
    env = dict(os.environ)
    pre = os.environ.get("AGMT_NATIVE_PRELOAD")
    if pre:
        env["LD_PRELOAD"] = pre
    native = subprocess.run([out], capture_output=True, text=True, env=env)
    if native.returncode != interp.returncode:
        return False, "the native program exited with %d, the interpreter with %d" % (
            native.returncode, interp.returncode)
    if native.stdout != interp.stdout:
        return False, "the native program printed something different"
    return True, "native build matches the interpreter"


if __name__ == "__main__":
    sys.exit(main())
