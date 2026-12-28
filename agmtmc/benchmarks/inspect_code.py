#!/usr/bin/env python3
"""Looks at the machine code the native backend wrote.

There is no sampling profiler on this machine, so the shape of the
generated code is read instead: how many instructions a function holds,
how many of them are calls into the runtime, how many push something on
the stack and how big the frame is.

    python3 benchmarks/inspect_code.py program.agmt.bin
"""

import collections
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


def disassemble(path):
    out = subprocess.run(["objdump", "-d", "--no-show-raw-insn", path],
                         capture_output=True, text=True).stdout
    insns = []
    for line in out.splitlines():
        m = re.match(r"\s+([0-9a-f]+):\t(.*)", line)
        if m:
            insns.append((int(m.group(1), 16), m.group(2).strip()))
    return insns


def split_functions(insns):
    """Splits the code at the places a function starts: a push of the
    frame pointer followed by the move of the stack pointer."""
    starts = []
    for i, (addr, text) in enumerate(insns):
        if text.startswith("push") and "%rbp" in text:
            if i + 1 < len(insns) and insns[i + 1][1].startswith("mov") \
                    and "%rsp,%rbp" in insns[i + 1][1]:
                starts.append(i)
    funcs = []
    for n, start in enumerate(starts):
        end = starts[n + 1] if n + 1 < len(starts) else len(insns)
        funcs.append(insns[start:end])
    return funcs


def analyse(func):
    stats = collections.Counter()
    calls = collections.Counter()
    frame = 0
    for addr, text in func:
        op = text.split()[0] if text.split() else ""
        stats[op] += 1
        if op == "call":
            m = re.search(r"<([^>+]+)", text)
            calls[m.group(1) if m else "?"] += 1
        if op == "sub" and "%rsp" in text:
            m = re.search(r"\$0x([0-9a-f]+)", text)
            if m:
                frame = max(frame, int(m.group(1), 16))
        if op in ("push",) and "%rbp" not in text:
            stats["push_other"] += 1
    return stats, calls, frame


def main():
    if len(sys.argv) < 2:
        print("usage: inspect_code.py <program> [program...]", file=sys.stderr)
        return 2
    for path in sys.argv[1:]:
        insns = disassemble(path)
        funcs = split_functions(insns)
        print("== %s: %d instructions in %d functions" %
              (os.path.basename(path), len(insns), len(funcs)))
        for index, func in enumerate(funcs):
            stats, calls, frame = analyse(func)
            print("  function %d: %d instructions, frame %d bytes" %
                  (index, len(func), frame))
            if calls:
                print("    calls: %s" % ", ".join(
                    "%s x%d" % (k, v) for k, v in calls.most_common()))
            spills = stats.get("push_other", 0)
            if spills:
                print("    pushes: %d" % spills)
            print("    mix: %s" % ", ".join(
                "%s %d" % (k, v) for k, v in stats.most_common(12)))
        print()
    return 0


if __name__ == "__main__":
    sys.exit(main())
