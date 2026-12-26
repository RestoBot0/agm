#!/usr/bin/env python3
"""Compares the native backend with the interpreter.

Every program under tests/native/ is run twice: once by the virtual
machine and once by the program the native backend writes. The two
answers must be the same, byte for byte.
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
AGMTMC = os.path.join(ROOT, "bin", "agmtmc")
WORK = "/tmp/agmt-native-diff"


def run(cmd, native=False, **kw):
    """Runs a program.

    The native programs are machine code: the sanitizer cannot
    instrument them, so the sweep of the sanitizers hands them the
    runtime of the sanitizer through AGMT_NATIVE_PRELOAD."""
    env = dict(os.environ)
    pre = os.environ.get("AGMT_NATIVE_PRELOAD")
    if native and pre:
        env["LD_PRELOAD"] = pre
    return subprocess.run(cmd, capture_output=True, text=True, timeout=120,
                          env=env, **kw)


def check(path, agmtmc, verbose):
    name = os.path.basename(path)
    vm = run([agmtmc, "run", path])
    native = run([agmtmc, "build", path, "-o", os.path.join(WORK, name + ".bin")])
    if native.returncode != 0:
        return False, "the native backend refused the program:\n" + native.stderr.strip()
    exe = run([os.path.join(WORK, name + ".bin")], native=True)
    if vm.stdout != exe.stdout or vm.stderr != exe.stderr:
        return False, (
            "the answers differ\n"
            "  the interpreter: %r\n"
            "  the native code: %r" % (vm.stdout, exe.stdout)
        )
    if vm.returncode != exe.returncode:
        return False, (
            "the exit statuses differ\n"
            "  the interpreter: %d\n"
            "  the native code: %d" % (vm.returncode, exe.returncode)
        )
    return True, ""


def main():
    agmtmc = sys.argv[1] if len(sys.argv) > 1 else AGMTMC
    verbose = "-v" in sys.argv
    folder = os.path.join(HERE, "native")
    os.makedirs(WORK, exist_ok=True)
    names = sorted(n for n in os.listdir(folder) if n.endswith(".agmt"))
    failures = 0
    for name in names:
        path = os.path.join(folder, name)
        ok, why = check(path, agmtmc, verbose)
        if ok:
            print("ok   %s" % name)
        else:
            failures += 1
            print("FAIL %s\n%s" % (name, why))
    print("%d of %d programs agree" % (len(names) - failures, len(names)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
