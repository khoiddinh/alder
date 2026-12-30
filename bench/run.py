#!/usr/bin/env python3
"""Build and time the benchmarks: Alder and C++ at -O2, and Python.

Every program prints checksums, and a run fails unless the three versions print the same.
Times are wall-clock, the best of --runs runs (Python runs once: it's the slow reference).

    python3 bench/run.py                    # all benchmarks
    python3 bench/run.py nbody word_count   # some of them
    python3 bench/run.py --no-python        # skip the slow Python runs
    python3 bench/run.py --markdown         # print the table as Markdown, for RESULTS.md
"""
import argparse
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

BENCH = Path(__file__).resolve().parent
ROOT = BENCH.parent


def find_cxx():
    for name in (os.environ.get("CXX"), "/opt/homebrew/opt/llvm/bin/clang++", "clang++", "g++"):
        if name and shutil.which(name):
            return name
    sys.exit("no C++ compiler found (set CXX)")


def build(name, out, alderc, cxx):
    exes = {}
    adr = out / f"{name}-alder"
    subprocess.run([str(alderc), str(BENCH / f"{name}.adr"), "-O2", "-o", str(adr)], check=True)
    exes["alder"] = [str(adr)]
    cpp = out / f"{name}-cpp"
    # No FMA contraction, which would change float results (Alder doesn't contract).
    subprocess.run([cxx, "-std=c++20", "-O2", "-ffp-contract=off", str(BENCH / f"{name}.cpp"), "-o", str(cpp)],
                   check=True)
    exes["c++"] = [str(cpp)]
    exes["python"] = [sys.executable, str(BENCH / f"{name}.py")]
    return exes


def run(command):
    start = time.perf_counter()
    result = subprocess.run(command, capture_output=True, text=True)
    elapsed = time.perf_counter() - start
    if result.returncode != 0:
        sys.exit(f"{' '.join(command)} failed ({result.returncode}):\n{result.stderr}")
    return elapsed, result.stdout


def seconds(t):
    return f"{t * 1000:.0f} ms" if t < 10 else f"{t:.1f} s"


def main():
    names = sorted(p.stem for p in BENCH.glob("*.adr"))
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("benchmarks", nargs="*", metavar="NAME", help="some of: " + ", ".join(names))
    parser.add_argument("--runs", type=int, default=5, help="runs of each compiled program (default 5)")
    parser.add_argument("--no-python", action="store_true", help="skip Python")
    parser.add_argument("--markdown", action="store_true", help="print a Markdown table")
    parser.add_argument("--alderc", default=str(ROOT / "build" / "alderc"))
    args = parser.parse_args()
    for name in args.benchmarks:
        if name not in names:
            parser.error(f"no benchmark {name!r} (there are: {', '.join(names)})")

    out = ROOT / "build" / "bench"
    out.mkdir(parents=True, exist_ok=True)
    cxx = find_cxx()
    rows = []
    for name in args.benchmarks or names:
        exes = build(name, out, args.alderc, cxx)
        times = {}
        outputs = {}
        for lang, command in exes.items():
            if lang == "python" and args.no_python:
                continue
            runs = 1 if lang == "python" else args.runs
            best = None
            for _ in range(runs):
                elapsed, stdout = run(command)
                best = elapsed if best is None else min(best, elapsed)
            times[lang] = best
            outputs[lang] = stdout
        expected = outputs["c++"]
        for lang, stdout in outputs.items():
            if stdout != expected:
                sys.exit(f"{name}: {lang} printed\n{stdout}but C++ printed\n{expected}")
        rows.append((name, times))
        if not args.markdown:
            print(f"  {name}: done", file=sys.stderr)

    header = ["benchmark", "Alder", "C++", "Alder / C++"]
    if not args.no_python:
        header += ["Python", "Python / Alder"]
    table = []
    for name, t in rows:
        row = [name, seconds(t["alder"]), seconds(t["c++"]), f"{t['alder'] / t['c++']:.2f}×"]
        if not args.no_python:
            row += [seconds(t["python"]), f"{t['python'] / t['alder']:.0f}×"]
        table.append(row)
    if args.markdown:
        print("| " + " | ".join(header) + " |")
        print("|" + "|".join("---" if i == 0 else "--:" for i in range(len(header))) + "|")
        for row in table:
            print("| " + " | ".join(row) + " |")
    else:
        widths = [max(len(r[i]) for r in [header] + table) for i in range(len(header))]
        for row in [header] + table:
            print("  ".join(c.ljust(w) if i == 0 else c.rjust(w) for i, (c, w) in enumerate(zip(row, widths))))


if __name__ == "__main__":
    main()
