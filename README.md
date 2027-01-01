# Alder

Alder is a compiled language with Python's syntax and close to C++'s speed. `alderc` compiles
it to native code through LLVM: whole-program optimisation, type-specialised lists and maps,
reference counting with a cycle collector (and stack allocation when an object can't escape),
threads, and errors in function signatures.

```python
from math import sqrt

struct Point:
    x: float
    y: float

fn norm(p: Point) -> float:
    return sqrt(p.x * p.x + p.y * p.y)

fn main():
    points = [Point(3.0, 4.0), Point(6.0, 8.0)]
    for p in points:
        print(norm(p))
```

The language is described in [`Alder.md`](Alder.md). How the compiler is being built, section by
section, is in [`plan.md`](plan.md), and benchmarks against C++ and Python are in
[`bench/RESULTS.md`](bench/RESULTS.md).

## Building

You need CMake 3.20 or later, a C++23 compiler, and LLVM 23 (with Homebrew: `brew install llvm`;
CMake finds it in `/opt/homebrew/opt/llvm`, or set `LLVM_DIR`).

```
make            # builds build/alderc and the runtime
make test       # unit tests, then the lit tests (plain, at -O2, with AddressSanitizer, and the threads with ThreadSanitizer)
make bench      # compares the benchmarks in bench/ with C++ and Python
make format     # clang-format; `make format-check` only checks
```

## Using it

```
build/alderc app.adr            # a binary named `app`
build/alderc app.adr -O2 -o fast
build/alderc app.adr -g         # debug information for lldb or gdb; a panic prints the whole stack
build/alderc app.adr --emit-llvm -o -
```

`alderc --help` lists every option. Linking uses the system C compiler (`cc`), so on macOS the
Xcode command-line tools are needed.

## Layout

| Path | What's there |
|---|---|
| `src/` | the compiler: `lex/`, `parse/`, `sema/` (name resolution, types, escape and region analysis), `codegen/` (LLVM IR and the backend), `driver/` |
| `runtime/` | the C runtime linked into every program: strings, lists, maps, objects, the allocator, the cycle collector, threads |
| `std/` | the standard library, written in Alder (embedded in `alderc`) |
| `tests/` | unit tests (`tests/unit`), lit tests (`tests/lit`) and runtime stress tests |
| `bench/` | each benchmark in Alder, C++ and Python, and `run.py` |
| `alder-vscode/` | a VS Code extension with syntax highlighting |
