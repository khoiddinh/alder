# Alder → LLVM rewrite: progress

The language spec and design rationale live in [`Alder.md`](Alder.md). This file tracks the build: each section is implemented, tested, then reviewed before the next one starts. A box is checked in the same commit that lands its step; deviations from the plan get a one-line *Note:*.

**Definition of done for a section:** its tests pass, all earlier tests still pass, its boxes are checked, the matching *(planned, §N)* markers are removed from `Alder.md`, and the section has been reviewed.

**Test tooling:** GoogleTest unit tests (`tests/unit`, run by `ctest`) and lit + FileCheck golden tests (`tests/lit`: dump tests, error tests, run tests). Run everything with `make test`.

---

## §0. Docs + scaffold
- [x] Rewrite `Alder.md` as the full language reference + design doc
- [x] Create `plan.md` (this file)
- [x] Move the old transpiler to `legacy/src`
- [x] New source tree (`src/{basic,lex,parse,sema,codegen,driver}`, `runtime/`, `std/`, `tests/{unit,lit}`)
  - *Note:* only `src/basic`, `src/driver` and `tests/{unit,lit}` exist so far; the other directories are created by the sections that fill them (git doesn't track empty directories).
- [x] CMake: `find_package(LLVM 23)`, `alder_core` lib, `alderc` executable
- [x] Replace Catch2 with GoogleTest (`FetchContent`, `gtest_discover_tests`)
- [x] lit config (`tests/lit/lit.cfg.py`) wired to `FileCheck` and `alderc`
  - *Note:* lit 23 deprecates `execute_external`, so the config uses lit's internal shell; `find_package(LLVM)` checks the major version by hand because LLVM's package config only accepts exact versions.
- [x] `make test` runs unit tests + lit
- [x] Tests: trivial GoogleTest; lit test for `alderc --version`

## §1. Source & diagnostics
- [x] `SourceManager` (buffers, line table, offset → line/col)
- [x] `SourceSpan{file, begin, end}`
- [x] `DiagnosticEngine`: collects errors/warnings/notes; caret and underline rendering
- [x] Tests: rendering (single-line, multi-char span, tabs, notes), error count
  - *Note:* also added `help:` lines (used by `final`/`ref`/error messages in `Alder.md`), optional ANSI colour, and a clang-style `N errors and M warnings generated.` summary. Columns count bytes; UTF-8-aware columns can come later if needed.

## §2. Lexer
- [x] Tokens with spans; identifiers, keywords, int/float/string literals with escapes
- [x] Operators (greedy, incl. `>>>`), punctuation incl. `{ } @ . ?`
- [x] INDENT/DEDENT from an indent stack; error on mixed tabs and spaces or inconsistent dedent; newlines ignored inside brackets
- [x] Comments, blank and comment-only lines
- [x] Keywords: `fn return if elif else while for in final const and or not true false none class interface static match case region unsafe extern defer with spawn daemon break continue pass copy ref raise raises try except finally as assert struct`
- [x] `--dump-tokens`
- [x] Tests: golden dumps of `adr-test/*.adr`; indentation edge cases; lexer error tests
  - *Note:* number literals also support `_` separators, exponents (`1e9`), and `0x`/`0b`/`0o` prefixes (useful with `uint{8}`); a `.` only starts a fraction when a digit follows, so `1.bits` and `nums[1:]` lex as expected. Friendly errors for `!` (use `not`), single-quoted strings, and non-ASCII characters outside strings. A dedent to an unknown level is reported once and recovered with a "phantom" level so later lines don't cascade errors; a tabs/spaces error suppresses the dedent error on the same line. Columns are byte-based (see §1 note).

## §3. Parser + AST
- [x] AST with spans and a type slot; S-expression `ASTPrinter` + `--dump-ast`
- [x] Pratt expressions (precedence table) + member access + method calls + index/slice + view slices `x{a:b}` (`{` after a built-in number type name is a size modifier instead)
- [x] Type syntax: `int{32}`, `list[T]`, `ptr[T]`, `T?`, named types
- [x] Statements: decl/assign, `final`, if/elif/else, while, for (typed/untyped/multi binding, `for ref p in …`), return, break/continue, `pass`, expr stmt
- [x] `match`/`case` (patterns: `none`, binding, literal, `_`)
- [x] Errors: `raises A, B` in signatures, `raise expr`, `try expr`, `try? expr`, `try:`/`except A, B as e:`/`finally:`, `assert cond, msg`
- [x] `region:`, `unsafe:`, `defer`, `with …:` (incl. `with threads:`, `with buf = …:`, `with a, b:`), `spawn [daemon]`
- [x] Top level: `fn`, ~~attributes~~, `extern fn`, `const` declarations, globals
  - *Note:* attributes (`@name` before a `fn`) were removed again on 2026-12-31, with everything that used them (`@nogc`, `@pure`, `@perftime`); `@` is now an unexpected character. They come back once there's a modular design: see the last TODO.
- [x] Generic parameters `[T, U: A + B]` on `fn`, `class`, `struct`, `interface`; type arguments `Stack[int]` (parsed as indexing, resolved in sema)
- [x] Parameter modifiers: `final` (`final xs: list[int]`, `final self`), `copy` (`copy xs: list[int]`), `ref` (`ref n: int`); `copy(expr)` expression; call-site `ref expr` arguments
- [x] `class Name[T](Base){I1, I2}:` (every part optional, in that order) with fields, defaults, `static` fields, methods, `static fn`; `struct Name[T]{I}:`; `interface Name[T]:`
- [x] Error recovery (sync to NEWLINE/DEDENT)
- [x] Tests: golden AST dumps per construct; precedence/associativity; class/struct header forms; `x{a:b}` vs `int{32}`; recovery (3 errors → 3 diagnostics)
  - *Note:* `--dump-ast` prints declarations and statements as an indented outline and expressions as S-expressions (fully parenthesised, so precedence is visible). `{…}` after any expression is decided by its contents: `{a:b}` is a view, `{n}` a size modifier (`SizedExpr`); sema checks the base is a number type. `x = 1` and `x: T = 1` stay distinct (`AssignStmt` vs `VarDeclStmt`); whether an assignment declares is decided in §4. Parameter modifiers go on the variable (`final xs: list[int]`, `ref n: int`), matching `final x = …` and `for ref p in …`; `xs: final list[int]` gets a targeted error. `not` binds like unary minus (`not a == b` is `(not a) == b`). Comparisons share one level and chain as in Python (`0 <= i < n`, a `CompareChainExpr` so middle operands are evaluated once). Recovery: a failed statement is skipped to its end of line, including any block it opened, so a broken function header doesn't cascade into its body. The lexer also gained "'(' was never closed" recovery: a statement keyword at the start of a line inside brackets, or end of file, closes them, so one missing `)` doesn't swallow the rest of the file. Tests: 36 GoogleTest cases plus 6 lit tests (`constructs.adr` is a full golden diff against `constructs.ast`).

## §4. Name resolution
- [x] Scope tree; hoisting of functions, classes and interfaces
- [x] `x = 10` declare-vs-assign rule; block scoping
- [x] `final`/`const` reassignment errors
- [x] Class scopes: fields, methods, `self`, `super`, `Class.static_member`
- [x] Errors: undefined name (+ "did you mean"), unknown base/interface, inheritance cycle, `self` outside a method
- [x] Warning: assigned but never read
- [x] Temporary hard-coded prelude table *(removed in §19)*
- [x] Tests: error tests; golden dumps showing decl vs assign
  - *Note:* `src/sema/Resolver.{h,cpp}` + `Symbol.h`. Scopes nest prelude → module → type params → function → blocks; AST nodes get `Symbol*` slots (`NameExpr::symbol`, `AssignStmt::declared`, …). Rules settled here (documented in Alder.md "Scope rules in detail"): globals are assignable from functions without a `global` keyword; global initializers may only use globals declared above; explicit declarations and all bindings make new names and may not clash with a local of the same function (shadowing globals is fine); hiding a builtin function warns; `_` is a throwaway; `case NAME:` compares when `NAME` is a `const`, otherwise binds; `defer` can't declare. Also checked here: `self` placement and use, `super()` (needs a base, not in static methods), `Class.member` must be static (with did-you-mean), base/interface kinds, constraints must be interfaces, `Self` only in classes/interfaces, `break`/`continue` outside loops, `ref` arguments must be assignable. Errors explain "declared inside a block that ended" and "assigned later" cases; suggestions are case-insensitive and need ≥ 3 characters. Unused warnings are emitted per function (so an error that already explains a variable suppresses its warning). `DiagnosticEngine::printAll` now prints in source order. Resolution runs only after a clean parse; `--stop-after=parse` skips it (used by the parser golden tests). Instance member access (`obj.field`) is checked in §5, where types are known. Tests: 41 GoogleTest cases + 4 lit tests.

## §5. Type system + inference
- [x] Interned types: `Int{bits,signed}`, `Float{bits}`, `Bool`, `String`, `Void`, `List`, `Ptr`, `Optional`, `Class`, `Interface`, `Fn`, `None`
  - *Note:* `src/sema/Type.{h,cpp}`. Also `View`, `Thread`, `Channel`, `TypeParam`, `Range` (only valid as a `for` iterable) and `Error` (a placeholder after a reported error that's compatible with everything, so one mistake gives one message). No `Fn` type: functions aren't first-class values (using one as a value is an error), so it waits until something needs it.
- [x] Bidirectional `synth`/`check`; literal adaptation; `[]`/`none` need context
- [x] No implicit numeric conversions; `bool` conditions; int `/` truncates; string `+`
  - *Note:* an int literal also adapts to `float` (`r: float = 1`), and a literal operand takes the other operand's type (`x * 2`); two literals with a float promote (`1 + 2.5`). Out-of-range literals are errors with the type's range. `+` also concatenates two lists of the same type. Comparison chains check each link; optionals can't be compared (even with `none`). Documented in Alder.md "How types are worked out".
- [x] Return checking + missing-return CFG analysis
  - *Note:* structural walk: `return`/`raise`/`panic(...)` end a path; `if` needs an `else` with every branch ending; `while true` without a `break`; an exhaustive `match` whose cases all end; `try` whose body and handlers end, or whose `finally` ends. Also warns on code after a statement that always exits.
- [x] Index/slice typing; builtin intrinsics (`print`, `len`, `append`, `pop`, `str`, …)
  - *Note:* every prelude function is typed (`print input len append pop range enumerate str abs min max pow sqrt floor ceil panic gc_collect alloc[T] free perftime`), plus conversions `int(x)`, `uint(x)`, `float(x)`, `int{32}(x)`, `list[T]()`, `channel[T]()`, `thread.join()/.done`, `channel.send/recv/close`. `floor`/`ceil` return `int` (Python). `range`/`enumerate` only directly in `for`; `perftime(...)` only in `with`. `xs.append(1)` gets a help pointing to `append(xs, 1)`.
- [x] Scalar `match`: literal patterns, `_`, exhaustiveness
  - *Note:* `int`/`string` need `_` or a binding; `bool` is exhaustive with `true`+`false`; optionals need `none` + a binding (§11 lowers them). Duplicate values are errors; cases after a catch-all warn; `case CONST:` compares (and counts for duplicates).
- [x] `final` as a deep read-only qualifier: errors for `append`/`pop`/`x[i] = …`/field writes through it; passing to a non-`final` param; calling a method without `final self`; help notes suggesting the annotation
  - *Note:* `Symbol::readOnly`. Read-only-ness also flows: `alias = xs` and loop variables over a final list's elements are read-only; storing a final heap value in a field/non-final variable, appending it, putting it in a list literal, or returning it are errors (help: `copy(...)`). Struct methods get a read-only `self` unless `ref self`; `ref self` methods need a place as receiver. Struct values copied from a final struct are *not* read-only (they're copies), though their heap fields would be shared — revisit with §8 freezing.
- [x] `copy` params and `copy(x)`: accept `final` arguments; warning on plain-value `copy` params
  - *Note:* the warning also covers `string` (immutable, so sharing is safe). `copy(view)` gives a `list`.
- [x] `ref` params: call-site `ref` required; argument must be an assignable place (var, field, element) and not `final`/`const`; no passing the same variable twice in one call (as `ref`+`ref` or `ref`+plain); a `ref` param can't be stored, returned or spawned; no `ref final` / `ref copy`
  - *Note:* the argument's type must match exactly (no adaptation). Storing/returning a `ref` param uses its value (there are no reference types to leak), so the only escape check is `spawn` with `ref` arguments; Alder.md clarified. `ref final`/`ref copy` can't be written (one modifier per parameter in the grammar).
- [x] `const` declarations: simple constant expressions (literals, operators, other consts) folded here; function calls in consts come in §16
  - *Note:* `ConstValue` (128-bit ints, so `uint{64}` fits); folds arithmetic, shifts, comparisons (and chains), `and`/`or`/`not`, string `+`, list literals. Division by zero and overflow are errors. Used for `int{BITS}` sizes and `case CONST:`; `TypeChecker::constValue(sym)` exposes values for codegen.
- [x] `--dump-types`
  - *Note:* `src/sema/TypeDumper.{h,cpp}`: globals, fields, signatures, then every local and binding as `line:col name: type` (with `(read-only)` for read-only heap values). The driver now runs the checker after a clean resolve.
- [x] Tests: inference golden dumps; error tests (mismatch, `[]` without context, missing return, bad condition, non-exhaustive match, every `final` violation, every `ref` rule)
  - *Note:* 61 GoogleTest cases (`tests/unit/TypeCheckerTest.cpp`) + 4 lit tests in `tests/lit/types/` (golden `inference.types`, `errors.adr`, `final.adr`, `ref.adr`). All complete examples in Alder.md type-check clean.
- *Done early for later sections (they only need the remaining parts):* instance fields/methods, constructors via `__init__`, memberwise struct constructors (fields with defaults are optional), `Error` subclasses' `(message)` constructor, static members through the type, upcasts to base classes and interfaces (§10); "a struct can't contain itself" (§13); `.member` on an optional is an error pointing to `match` (§11); `raise`/`except`/`raises` must name `Error` classes, and multi-type `except` binds the nearest common base (§12); `try?` gives `T?` (`bool` for `void`). Generic functions/types are reported as planned (§14), and generic bodies aren't checked yet.

## §6. Codegen I: scalars & control flow
- [x] Compound assignment `+=`, `-=`, `*=`, `/=`, `<<=`, `>>=` (and `>>>=` to match `>>>`): lexer tokens; parser builds an `AssignStmt` with an operator (a statement, not an expression); `x op= v` means `x = x op v` with the target evaluated once (`xs[f()] += 1` calls `f` once); it only assigns, so an undefined target is an error (with a hint to write `x = …` first); the same type, literal-adaptation, `final`/`const` and `ref` rules as `=` and the binary operator; string `+=` concatenates; `xs += ys` on lists appends `ys` to `xs` in place, as in Python (so it's a modification: an error through a `final` name, and other references to the list see the change), unlike `xs = xs + ys`, which builds a new list; VS Code grammar and Alder.md operator table; tests across lexer/parser/sema/run
  - *Note:* front end and scalar codegen done here; string `+=` and list `+=` (append in place) are compiled with strings and lists in §7. The target is always a variable for now, so "evaluated once" is trivially true until §7/§10 add `xs[i] +=` and `obj.f +=`.
- [x] IRGen skeleton: module, functions, locals via `alloca` (mem2reg cleans up)
  - *Note:* a separate pass (`src/codegen/IRGen.cpp`, `IRGenExpr.cpp`), not methods on AST nodes, so the AST stays LLVM-free. It first runs `checkSupported`, which reports each unsupported feature once with its plan section ("lists can't be compiled yet … planned in §7") and emits nothing if there are any. User functions are `internal` and named `alder.<name>`; the C `main` calls `alder.init_globals` (globals, in file order) then `alder.main`.
- [x] int/float arithmetic, comparisons, unary ops, short-circuit `and`/`or`, shifts (`ashr`/`lshr`)
  - *Note (added during §8b, switched to C's rule after §9):* `%` and `%=`, with C's semantics, to match `/` truncating: the result has the dividend's sign, so `(a / b) * b + a % b == a` (`srem`/`urem`; `frem`, like `fmod`, for floats). Signed `MIN % -1` is 0 without LLVM's undefined `srem`. `% 0` panics ("modulo by zero"). Constants fold the same way. `__mod__` is the dunder. Tests in `run/operators.adr` (constant and run-time operands), `run/panic/modulo.adr`, `parse/precedence.adr`.
  - *Note:* also comparison chains (middle operands evaluated once), sized ints and `float{32}`, conversions (`fptosi.sat`, so `int(1e30)` saturates instead of being undefined), and `abs`/`min`/`max`/`pow`/`sqrt`/`floor`/`ceil`. Integer arithmetic wraps until §17. Signed `MIN / -1` is computed without LLVM's undefined behaviour (it wraps to `MIN`). Shifting by a negative amount or ≥ the width panics.
- [x] if/elif/else, while, `break`/`continue`, scalar `match`
  - *Note:* `for … in range(…)` is here too (it was listed under §7): a hidden counter drives the loop so assigning to the loop variable doesn't change the iteration, a negative step counts down, and a zero step panics. `match` on ints/bools becomes an LLVM `switch`.
- [x] Calls, returns; `main` returns `i32`
  - *Note:* `main` must take no parameters (command-line arguments come with std, §19) and return `int` or `void`; an `int` result is truncated to the 32-bit exit code.
- [x] `ref` params to variables: pass the variable's stack-slot address
- [x] `TargetMachine` object emission; link via `clang` with `runtime/core.c`; `--emit-llvm`, `-S`, `-c`, `-o`
  - *Note:* `src/codegen/Backend.cpp`. The runtime is built once as a static library (`alder_rt`), and its path is compiled into `alderc`. Linking uses `cc` (falling back to `clang`) as the linker driver. `-O0..-O3` run LLVM's standard pipelines and target the host CPU. The default output is the source name without `.adr` (`.o`/`.s`/`.ll` for the other kinds), and `alderc` refuses to overwrite the source.
- [x] `verifyModule` in debug builds
  - *Note:* it runs in every build, before optimisation, since it's cheap next to code generation; invalid IR is reported as an internal compiler error instead of crashing in LLVM.
- [x] Panics: `panic(msg)`, `assert`, division by zero → message + `file:line`, exit code 101 (full stack traces with `-g` in §24)
  - *Note:* `alder_panic` is declared `cold noreturn`. Until strings exist (§7), `panic` and `assert` messages must be string literals.
- [x] Temporary C print helpers for scalars *(removed in §19)*
  - *Note:* floats print like Python's `repr` (shortest round-trip: `0.1`, `1e+100`, `10.0`). Until §7, `print` takes string literals but not string values.
- [x] Tests: `--emit-llvm` FileCheck; run tests (factorial, fib, shifts, short-circuit side effects, match, `swap(ref x, ref y)`)
  - *Note:* `tests/lit/codegen/` (IR shape, globals, `-O2` folding, unsupported features, `main` rules), `tests/lit/run/` (programs, plus `run/panic/` with one file per panic kind; `%exitcode` checks the 101), `tests/lit/driver/output.adr` (every output kind). Two §5 checker bugs showed up and were fixed: float literals given to `int(...)`/`int{N}(...)` and to `abs`/`min`/`max` were checked as ints.

## §7. Codegen II: heap objects (no freeing yet)
- [x] Object header `{rc, gc_prev, gc_next, typeinfo*, flags}`; `typeinfo` (size, ref-field offsets, vtable); flags `ARENA`, `SHARED`, `FROZEN`, `IMMORTAL` reserved
  - *Note:* the layouts live in `runtime/alder_rt.h` and are mirrored by `IRGen::declareRuntimeTypes`. `AlderTypeInfo` is `{name, kind, elem_size, elem}` for now. Ref-field offsets and the vtable are added with classes (§10). String literals and `const` lists are static objects flagged `IMMORTAL`, so they are never allocated or freed.
- [x] `thread_local` allocator/GC/arena state in `runtime/core.c`
  - *Note:* so far that state is just a thread-local allocation counter (`alder_alloc_count`), which §8's leak tests will use.
- [x] Strings: literals, `+`, `==`/`<`, `len`, `str()` conversions, `print`
  - *Note:* strings are `{hdr, len bytes, chars, data[] + NUL}`. `len`, indexing and slicing count code points, not bytes. `print` and `str` share one path: values are formatted into a stack buffer (`AlderBuf`), which is then printed or turned into a string. Floats print like Python's `repr`. Inside lists, strings are quoted Python-style. Strings also work in `match`, `min`/`max`, `panic(msg)` and `assert c, msg`; an assert message is only built if the assertion fails.
- [x] Lists with **type-specialised codegen**: layout `{hdr, len, cap, T* data}`; index/store compiled inline per element type (bounds check + one load/store), with no generic `elem_size`/`memcpy` paths; `typeinfo` records whether elements are references
  - *Note:* the runtime is called only to allocate, grow, copy a range, concatenate and remove. Printing and `==` on lists use helper functions generated once per element type (`alder.format.<T>`, `alder.equals.<T>`), so nested lists work too.
- [x] List ops: literals, index (bounds-checked, negative), `a[i] = v`, slices (copy), `len(xs)`, `xs.append(v)`/`xs.pop()`/`xs.pop(i)` as methods (the free functions `append`/`pop` are removed; calling them gets an error pointing to the method), `print`
  - *Note:* also covers `list[T]()`, `+`, `+=` (extends in place), `==`/`!=`, and `min(xs)`/`max(xs)`, which panic on an empty list. In `xs[i] = v` the value is evaluated before the bounds check, as in Python. A `copy` parameter gets its own copy of the list. Copying nested lists (`copy(grid)`, `copy` parameters of `list[list[T]]`) needs a deep copy, so it is reported as §8.
- [x] Views: `view[T]` = `{list*, start, len}`; `x{a:b}`; indexing checked against the view and the list's current length; `view[T]` params accept lists; `copy(view)`; for-in over views
  - *Note:* a view is a by-value struct. A view of a view is a view of the same list. Every use of a view checks that it still fits its list; if the list has shrunk, it panics with "index i of a view is past the end of its list, which has shrunk to length n". A list converts to a view wherever a view is expected (assignments, arguments, returns, `+=`, comparisons).
- [x] for-in over lists *(`range` loops were done in §6)*
  - *Note:* also over views and strings, with `enumerate`. A list's length is read again each step, so appending inside the loop visits the new elements, as in Python.
- [x] `ref` to fields and list elements: write-back (load into a temporary slot, pass its address, store back after the call)
  - *Note:* this covers list and view elements (`f(ref xs[i])`). The index is checked again on store-back, since the callee may have shrunk the list. `ref` to fields comes with classes (§10).
- [x] `input`, `int()`/`float()` conversions
  - *Note:* numeric conversions were done in §6. `int("42")` can fail, so it raises `ValueError` and arrives with errors (§12).
- [x] `emitRetain`/`emitRelease` hooks (no-ops for now)
  - *Note:* every store of a value goes through one hook, `IRGen::storeValue(value, address, type)`. §8 makes it retain the new value and release the old one.
- [x] Milestone: `adr-test/test.adr` and `adr-test/sort.adr` run correctly
  - *Note:* `sort.adr` was switched to `ret.append(x)`. Its output matches Python's.
- [x] Tests: run tests for strings, lists, slices, views (write-through, view of view, list shrinks under a view → panic), out-of-bounds panic, `pop` on empty panic, both adr-test programs
  - *Note:* `tests/lit/run/{strings,lists,views,input}.adr`; `tests/lit/run/panic/{index,index-store,string-index,pop-empty,view-shrunk,min-empty,assert-message}.adr`.

## §8. Reference counting
- [x] `rt_retain`/`rt_release` with inlinable non-atomic fast path + `SHARED` atomic branch
  - *Note:* the fast path is generated once per program as `alder.retain`/`alder.release` (always inlined). An immortal object (string literal, `const` list) returns at once; those are read-only globals, so at -O1+ the optimiser removes their counting entirely. A plain object's count changes inline. `SHARED` objects (§22) go to `alder_retain_slow`/`alder_release_slow`, which use atomics, and a count reaching zero calls `alder_free`. Release accepts null (a moved-from variable).
- [x] Cleanup stack: scope exit, `return`, `break`/`continue`, overwrite
  - *Note:* each block is a scope that owns the counted variables declared in it. Normal exit releases them; `break`/`continue` release the scopes inside the loop, and `return` releases all of them. Temporaries belong to their full expression (`IRGen::FullExpr`) and are released before the statement branches or ends. The paths that are only sometimes evaluated (the right side of `and`/`or`, later operands of a comparison chain) clean up after themselves. A loop's sequence and a string `match` subject are held in a hidden scope variable unless they're a variable no statement can replace.
- [x] Ownership conventions: +1 new/returned values, borrowed params, retain on store (var/list/field/global)
  - *Note:* every store goes through `storeValue`, which stores the new value and then releases the old one. A parameter the function reassigns takes a count of its own at entry; `copy` parameters arrive owned. To make borrowing safe, the caller retains an argument for the call's duration when the callee could replace it: a global, a `ref` parameter, a variable passed as `ref` anywhere in the function, or an element (elements are always read with a count of their own). Globals are released at exit (`alder.drop_globals`), so `--rc-stats` balances.
- [x] Recursive release via `typeinfo`
  - *Note:* a list's typeinfo says whether its elements hold references. Each such element starts with its object pointer: a string, a list, or a view's list (views stored in lists have typeinfo kind `VIEW`).
- [x] Views hold a counted reference to their list
- [x] Assignment through a `ref` to a heap-typed slot: retain the new value, release the old one
  - *Note:* `ref xs[i]` write-back takes a count for the temporary and hands it back to the list on store.
- [x] `--rc-stats`
  - *Note:* prints `rc-stats: N allocated, M freed, K live` to stderr at exit. Also added `--sanitize=address`. It instruments the program with LLVM's AddressSanitizer and links with LLVM's own clang, because Apple's `cc` ships an older ASan runtime. The runtime library itself isn't instrumented yet.
- [x] Deep copy in the runtime (`rt_deep_copy` via `typeinfo`, with a memo table that preserves sharing and cycles); `copy` params and `copy(x)` hand the object over instead of copying when the argument is unique (temporary or last use)
  - *Note:* `alder_deep_copy` shares strings (they're immutable) and memoises every list it reaches through another, so a row held twice is copied once. Hand-over is `alder_take_or_copy`, which still copies if the runtime finds anything inside shared (a count above 1). The last-use analysis (`IRGen::analyzeLifetimes`) treats a use as last if no use follows it in the source and it isn't inside a loop that the variable was declared outside of. `return x` always moves a local.
- [x] `final` initialisation: freeze in place when the object is uniquely referenced (rc == 1, or last use), otherwise deep-copy then freeze; sets `FROZEN` recursively
  - *Note:* `alder_freeze` uses the same uniqueness check, so `final f = rows` still copies if one of the rows is referenced elsewhere.
- [x] Tests: `allocs == frees` across loops, early returns, nested lists, reassignment; `final x = y` copies only when `y` is still used; `copy` params copy only when the argument is still used; deep copy preserves sharing (two slots → one copied object) and nested lists; full suite under `--sanitize=address`
  - *Note:* `tests/lit/run/rc/{scopes,borrowing,copy,final}.adr` check `--rc-stats`, including exact allocation counts where copies are avoided. The `lit-asan` ctest reruns the whole lit suite with `--param sanitize=address`. Tests that check IR text are marked `UNSUPPORTED: asan`.

## §8b. Maps and sets
Design in Alder.md, "Maps and sets": `map[K, V]` and `set[T]` are hash tables; `{ordered}` makes them B-trees sorted by key; `{unordered}` is the explicit default.
- [x] Front end: `map`/`set` type names with the `{ordered}`/`{unordered}` modifier (contextual words, not keywords); literals `{k: v, …}` and `{a, b, …}` (`{}` is an empty map; an empty set is `set[T]()`); literals adapt their kind to the expected type; key checks (hashable for unordered, orderable for ordered; no lists); `in`/`not in` for maps, sets, lists and strings (new operator, at comparison precedence, joins comparison chains as Python does); `m[k]`, `m[k] = v`, `m[k] += v`; methods `get(k)` → `V?`, `get(k, default)`, `pop(k)`, `keys()`, `values()`, `items()` (only as a `for` iterable until §13 tuples), `add`, `remove`, `discard`, `union`, `intersection`, `difference`; `first`/`last`/`range(lo, hi)` only on ordered kinds; `final` deeply read-only; VS Code grammar for the modifier words
  - *Note:* new AST nodes `MapLiteralExpr`/`SetLiteralExpr`; the modifier is a string on `NamedTypeExpr` (and on `SizedExpr` for `set{ordered}[int]()`, so the resolver never looks it up). `in`/`not in` are `BinaryOp::In`/`NotIn` (`not in` is two tokens). Map and set checking lives in `src/sema/TypeCheckerMaps.cpp`; `list[...]()`-style constructors now go through one `typeFromExpr`. Keys: numbers, `bool` (unordered only) and strings. A literal also adapts to the other side of `==` (`m == {}`), and an ordered and an unordered map compare by contents. `range(lo, hi)` returns a new list of keys rather than a lazy range (iterators come with §19). `const` maps and sets are an error pointing to `final`. `get(k)` type-checks, but compiling it waits for optionals (§11).
- [x] Runtime/codegen, unordered: open-addressing table with keys and values stored inline per type (type-specialised probe and compare, like list access); string hashing in the runtime; growth at 7/8 load; deletion with tombstones
  - *Note:* `runtime/map.c`, like CPython's dict: entries `{hash, key, value}` in an insertion-ordered array, found through an open-addressing index (linear probing, power-of-two size, grown at 7/8; a resize also drops tombstones), so iteration is in insertion order, though not promised. Keys sit in an 8-byte slot, values inline (`elem_size` rounded to 8). Hashing and comparison switch on the key kind in `typeinfo` (`key_kind`, `key_size`, new fields); type-specialised inline probing is left for §23. Codegen in `src/codegen/IRGenMaps.cpp` passes keys and values by address.
- [x] Runtime/codegen, ordered: B-tree with inline keys/values; in-order iteration; `range` as a bounded iteration
  - *Note:* a CLRS B-tree (minimum degree 8: 7–15 keys a node) with single-pass removal. A loop remembers the last key and finds the next from the root (O(log n) a step), which is safe because a changed map panics first. `range` collects [lo, hi) with pruning. `tests/runtime/map_stress.c` (the `runtime-map-stress` CTest) checks both structures against a reference over 200k random operations each, verifying node sizes, key order and equal leaf depth.
- [x] Iteration: `for k in m`, `for k, v in m.items()`, sets; a modification count in the object makes changing the map during a loop panic at the next step
  - *Note:* `AlderMapIter` on the stack; `version` changes on every key added or removed (not on a value replaced, as in Python), and `alder_map_next` panics with "the map was changed while looping over it". The map is held for the loop like a list (`emitHeld`), and loop variables are retained.
- [x] Refcounting: keys and values retained on insert, released on remove/overwrite/free; `typeinfo` records whether keys/values are references; deep copy and freeze (§8 machinery)
  - *Note:* the runtime retains a string key when first stored and takes over a value passed in; values handed back are borrowed and retained by generated code. `copy`, `copy` parameters and `final` use the §8 runtime calls, which now handle maps and sets (deep copy preserves sharing; `rt_deeply_unique` and freezing walk the values). The runtime's shared helpers moved to `runtime/internal.h`.
- [x] `print`/`str` like Python (`{'a': 1}`, `{1, 2}`, `set()`), `==` by contents, `len`
  - *Note:* `alder_buf_map` and `alder_map_eq` call small generated helpers for each value (`alder.format_value.<T>`, `alder.equals_value.<T>`), so values of any type print and compare. `x in xs` on lists and views uses a generated `alder.contains.<T>`; `s in t` on strings uses `alder_str_contains`.
- [x] Tests: missing-key and remove-missing panics, modification during iteration panics, ordered iteration is sorted, unordered behaves the same as ordered on every operation except order (run each test both ways), string keys, large maps (growth), `--rc-stats` balanced; benchmark against `std::unordered_map`/`std::map` once §9 exists
  - *Note:* `run/maps.adr` and `run/sets.adr` run twice through `sed 's/{unordered}/{ordered}/g'` with the same expected output; `run/ordered.adr`; `run/panic/map-*.adr`; `run/rc/maps.adr` (exact allocation counts); `types/maps.adr`, `parse/maps-and-sets.adr`, a type-interning unit test, and the runtime stress test. All pass under ASan too. The benchmark is listed under §9.

## §9. Benchmarks & `perftime`
- [x] ~~`@perftime` on functions and~~ `with perftime("label"):` blocks: high-resolution clock at entry/exit (also on early return and error paths, through the cleanup stack); per-thread accumulators merged at exit; table printed to stderr
  - *Note:* `runtime/perftime.c`. Each function or label gets one static `AlderPerfSite`; the first record registers it and an `atexit` report, so the table also appears after a panic (without the call that panicked). `@perftime fn f` turns `alder.f` into a wrapper that reads the clock around a call to `alder.f.body`, so every `return` is timed and recursion counts each call. `with perftime("x"):` starts the clock and puts a timer on its scope, and leaving the scope (at the end, or by `break`/`continue`/`return`) records it, the same path that releases variables. Labels must be constant strings (one row each), checked in sema. Rows are sorted by total. The clock is `clock_gettime_nsec_np(CLOCK_UPTIME_RAW)` on macOS and `CLOCK_MONOTONIC` elsewhere. Single-threaded: the per-thread accumulators are left for §22.
  - *Note:* `@perftime` on functions (a wrapper around `alder.f.body`) was removed with attributes on 2026-12-31; time a call with `with perftime("f"):` around it.
- [x] `--no-perftime` compiles them out
  - *Note:* the driver passes `IRGenOptions::perftime`; with it off, the `with` is ignored and the body is emitted as a plain block.
- [x] `bench/`: Alder + C++ + Python versions of n-body, binary trees, spectral norm, merge sort, string building, word counting with maps (against `std::unordered_map` and `std::map`; threaded counter added in §22); `make bench` builds C++ with `-O2`, Alder with `-O2`, and prints a ratio table
  - *Note:* n-body, spectral norm, merge sort, string building and word counting (`map` and `map{ordered}` against `std::unordered_map`/`std::map`). Binary trees needs classes (added to §10), and the threaded counter stays in §22. N-body keeps its bodies in parallel lists until structs (§14). `bench/run.py` checks that the three versions print the same checksums (floats are printed as `floor(x * 1e9)`; C++ is built with `-ffp-contract=off` so it doesn't fuse multiply-adds), then reports the best of 5 runs. `make bench`; `BENCH_ARGS=--no-python` skips Python. Writing the benchmarks found two problems, fixed here: `s += t` copied the whole string every time (minutes for string_building), and `m[k] = m.get(k, 0) + 1` searched the map twice.
- [x] Record a baseline table in `bench/RESULTS.md`; re-run at the end of each later section and note regressions in this file
  - *Note:* Alder / C++: nbody 1.19×, spectral_norm 1.06×, merge_sort 1.66×, word_count 2.6×, string_building 4.8×; the slow parts are analysed in `bench/RESULTS.md` (allocation in `str(i)`, string compares in the B-tree, one-character strings in loops), for §23.
- [x] Tests: `perftime` run test (table rows and call counts via FileCheck, timings matched loosely); `--no-perftime` emits no clock calls (`--emit-llvm`)
  - *Note:* `run/perftime/table.adr` (rows, call counts including recursion, timing through `break`/`continue`/`return`, the shape of each time), `run/perftime/panic.adr` (the table after a panic), `codegen/perftime.adr` (the clock calls around a block; `--no-perftime` leaves none), `run/rc/string-append.adr` (in-place `+=` and the cases that must copy).

## §10. Classes & interfaces
- [x] Sema: hierarchy, inherited members, override signature checks, interface conformance checks
  - *Note:* the hierarchy, members, upcasts and construction were checked from §5; §10 adds `src/sema/TypeCheckerClasses.cpp`. An override must have the base method's exact signature, `self` mode included (no covariant return types yet), and can't turn a method static or the other way round. A field can't reuse a base member's name. An interface method is found in the class or a base, with the interface's signature; if the interface says `final self`, the class's method must too, since callers rely on it. Errors point at the class (`Circle{Shape}` lists the missing method, with a note at the interface).
- [x] Definite assignment of fields in `__init__`; defaults; `super()` calls
  - *Note:* a flow-sensitive walk of `__init__` (branches meet; a loop body may not run; an exhaustive `match` counts every case; `return` must come after everything is set). Until every own field without a default is set, and `super().__init__(...)` is called if a base class has an `__init__`, `self` may only be assigned to: reading an unset field, calling a method, or passing `self` anywhere is an error (one per `__init__`, listing what's missing). A class without its own `__init__` needs a default for each field (it's built by the inherited `__init__`, or takes no arguments); a static field always needs one. Defaults are evaluated for each new object, so `xs: list[int] = []` isn't shared, unlike Python's class attributes. `forEachChild` (AST.h) visits an expression's children.
- [x] `static` fields (globals) and `static fn`
  - *Note:* a static field is a global (`alder.static.C.f`), set before the other globals and released at exit; `ref C.f` passes the global. A static method is a plain function `alder.C.m`.
- [x] Implicit upcasts to base class and interfaces
  - *Note:* to a base class: nothing to do (same pointer). To an interface: `convert` (IRGenClasses.cpp) pairs the object with its itable wherever a value is stored or passed as the interface type (`emitExprAs`, `emitOwned`, `emitMovable`, `copy`).
- [x] Layout `{hdr, base fields…, own fields…}`; vtables; devirtualization when possible
  - *Note:* `runtime/object.c` and `src/codegen/IRGenClasses.cpp`. The type info is an `AlderClassInfo` (kind 6: size, the offsets of fields holding references, `__copy__` and `__str__` hooks), followed by the vtable (base methods first; an override reuses its base's slot). A call loads from the vtable only when a subclass of the receiver's static type overrides the method; otherwise it's direct, which the optimiser can inline. `alder.C.new(args)` allocates (fields zeroed), evaluates every default (base fields too), and runs the nearest `__init__`. Field reads retain counted values, like list elements, since the object could drop them during the statement; `obj.f = v` evaluates `v` first, as Python does; `ref obj.f` is passed by write-back like an element. Free, deep copy (memoised before the fields, so cycles and sharing survive), uniqueness and freezing (stops at frozen objects) walk the reference offsets. Cycles leak until §15. Methods are `alder.C.m` with `self` first, borrowed. Panics inside one report `at C.m`.
- [x] Interface values as fat pointers `{obj*, itable*}`; per-(class, interface) itables
  - *Note:* `{object, itable}`, retained and released through the object. An itable lists the class's implementation of each interface method in the interface's order; for a method some subclass overrides, the entry is `alder.C.m.virtual`, which dispatches through the vtable. A list of interface values records an `ALDER_KIND_INTERFACE` type info (the object's own type info does the rest). `copy` copies the object and keeps the itable. `==` on interface values is identity.
- [x] Dunders: `__init__`, `__copy__`, `__str__`, `__eq__` (default identity), comparisons, arithmetic, `__getitem__`/`__setitem__`, `__len__`
  - *Note:* arithmetic (`+ - * / %`, and `op=`, which makes a new object as Python does without `__iadd__`), unary `__neg__`, comparisons (`!=` is `not __eq__`; `==` without `__eq__` is identity), `__getitem__`/`__setitem__` (with `x[i] op= v`), `__len__`, through `emitDunderCall`, which dispatches like any method (and through the itable on interface values). `__str__` and `__copy__` live in the class info, so `print`, `str`, lists and maps use the object's own class's `__str__` (`<Name object>` without one), and copies made inside containers use `__copy__` too. A class with `__copy__` is always copied through it, never handed over. The operator-to-dunder table moved to AST.h (`binaryOpDunder`).
- [x] Tests: errors (missing interface method, bad override, unassigned field, unknown member, `super` without base); run tests (virtual + interface dispatch, `__str__` in print, operator dunders, `__eq__`, static counters, `list[Shape]`); `--rc-stats` balanced
  - *Note:* `types/classes.adr` (every rule above), `run/classes.adr`, `run/interfaces.adr`, `run/dunders.adr`, `run/rc/classes.adr` (copies, `final`, statics and globals: 37 allocated, 37 freed), `run/panic/method.adr`, `codegen/classes.adr` (class info, vtable, itable, direct and dispatched calls). All pass under ASan; the hand-checked programs also give the same output at -O2. `codegen/unsupported.adr` now uses a struct.
- [x] `bench/binary_trees` (Alder, C++, Python): allocate and walk complete trees, as in the Benchmarks Game; add it to `bench/RESULTS.md`
  - *Note:* Alder / C++ 1.85×, Python / Alder 7×. Until optionals (§11) the Alder version uses an interface with `Leaf` and `Branch` classes (C++ and Python test for null children); worth rewriting with `Node?` children in §11.

## §11. Optionals & `match` on optionals
- [x] `T?` types: nullable pointer for heap `T`, `{i1, T}` for scalars; `none`
  - *Note:* `src/codegen/IRGenOptionals.cpp`. A `T?` of a counted `T` is `T` itself with null for `none` (interface values and views: a null object or list); anything else is `{i1, T}`, `none` all zeros. `T??` is `T?`. The runtime treats a null reference as `none` in retain, release, deep copy, uniqueness and freeze, so lists, map values and fields of heap optionals need nothing else; codegen retains a heap optional through `alder.retain.optional` (a null check, inlined). Conversions (`T` and `none` to `T?`, `Dog?` to `Named?`, list to view, class to interface) all go through `convert`. `print` shows `none`; lists and maps of optionals compare equal with `none` equal only to `none`. `m.get(k)` without a default returns `V?`. `copy` of a `view[T]?` gives a `list[T]?`.
- [x] Direct use of `T?` is an error pointing to `match`
  - *Note:* the errors were in sema since §5; §11 adds the hint to arithmetic, unary `-` and string `+` (`a` might be `none`…), which suggested `str(...)` before. `types/optionals.adr` shows every case.
- [x] `match` with `case none` / `case name`; exhaustiveness
  - *Note:* exhaustiveness was checked from §5. Codegen holds the subject like a string `match`, then branches once: the first `case none:` or `_` takes `none`, the first binding or `_` the value. A binding owns its value (retained), like a loop variable; borrowing both is a §23 item.
- [x] Tests: errors (using `T?` as `T`, non-exhaustive); run tests (linked list, recursive length, `int?`); `--rc-stats` balanced
  - *Note:* `types/optionals.adr`, `run/optionals.adr` (linked list, recursive length, `int?`, `get(k)`, view copies), `run/rc/optionals.adr` (a tree, interfaces, upcasts, `ref`, globals, maps, copies, `final`: 26 allocated, 26 freed), `codegen/optionals.adr`. All pass under ASan and match at -O2. `codegen/unsupported.adr` now uses raw pointers for its nested-type case.
- [x] Rewrite `bench/binary_trees.adr` with `Node?` children, like the C++ and Python versions (it uses `Leaf`/`Branch` classes until then), and note the change in `bench/RESULTS.md`
  - *Note:* 1.82× C++ (1.85× before): direct calls instead of interface calls, but each `case` binding counts its node.

## §12. Errors
- [x] Std-side `Error` base class (`message`, `__str__`) defined in the temporary prelude, plus `ValueError`, `IOError` (moves to std in §19)
  - *Note:* `src/sema/Prelude.cpp`: Alder source parsed with the program and added after its own items (classes marked `builtin`, left out of `--dump-types` and `--dump-ast`). `Error(message)` requires the message (no optional parameters yet); `__str__` returns it. Being ordinary classes, they compile with the §10 machinery.
- [x] Sema: `raises` lists (base class covers subclasses); every `raise` / `try` covered by `raises` or an enclosing `except`; unhandled-call error naming the error type; one `try` covers its whole expression; calls inside a covering `try:` block need no prefix
  - *Note:* `src/sema/TypeCheckerErrors.cpp`, a walk after type checking. `try f()` and `raise` pass errors to the enclosing `except` clauses, then the function's `raises`; an unmarked call needs enclosing clauses that catch everything it raises (the hint says to write `try` when `raises` already covers it); `try?` handles everything. `except` and `finally` bodies are outside their own `try`. Globals' values and field defaults have no `raises`, so only `try?` works there. A `try`/`try?` with nothing that can raise is a warning. Operator methods (`__add__`, `__str__`, …; not `__init__`) can't raise: nothing could mark them with `try`.
- [x] `except` checks: in-order matching, unreachable `except` is an error; multi-type clauses get the nearest common base type
  - *Note:* an `except` type is an error if an earlier clause catches a base of it, or if nothing the block raises is it, a subclass, or a base (a `raises Error` call could raise anything). The common base for `as e` was already there.
- [x] `try?` → `T?` (or `bool` for `void`)
  - *Note:* the operand is a full expression of its own; on failure its temporaries and the error are released and the result is `none` (`false` for `void`).
- [x] Overrides and interface implementations may raise only a subset of the base's errors
  - *Note:* `checkRaisesSubset` in TypeCheckerClasses.cpp: each listed error must be covered by the base's list.
- [x] `main` may raise: uncaught error printed, exit code 1
  - *Note:* `alder_report_error` (runtime/errors.c) prints `error: PortError: message` to stderr after flushing stdout; globals are still released and `--rc-stats` still printed; exit code 1.
- [x] Lowering: raising functions return `{value, Error*}`; a branch after each call; `finally` and object cleanup on the error path through the cleanup stack (§8)
  - *Note:* `src/codegen/IRGenErrors.cpp`. `{value, Error*}`, or `Error*` for `void`; constructors of a class whose `__init__` raises return `{object, Error*}` and release the half-made object. One unlikely-weighted branch per call. `emitRaise` goes to the innermost handler (a `try:` block with `except`s, or a `try?`), else returns the error: it releases the temporaries of the full expressions it leaves (FunctionState keeps the chain), then the scopes, and each scope of a `try` statement runs the `finally` (emitted once per way out, with the scopes, handlers and loop as they are outside it). `except` matching compares the class info with the clause's class and its subclasses. Arguments passed as `copy` are temporaries until the call takes them, so a later argument raising releases them. `ref` arguments are written back even when the call raises.
- [x] `int(string)` / `float(string)` raise `ValueError`
  - *Note:* `alder_parse_int`/`alder_parse_float`: whitespace, sign and underscores between digits as in Python; out of range for `int`/`uint` is a ValueError too; hexadecimal floats are rejected. Messages follow Python (`invalid literal for int(): 'abc'`).
- [x] Tests: errors (unhandled call, raise not in `raises`, unreachable except, override raising more, `try` in non-raising function); run tests (propagation through 3 frames, except subclass matching, `finally` on return/break/error, `try?` both ways, `main` raising → exit 1); `--rc-stats` balanced on error paths
  - *Note:* `types/raises.adr`, `run/errors.adr` (`main` raising: message and exit code 1), `run/rc/errors.adr` (3-frame propagation, subclass matching, `finally` on return/break/continue/error, rethrow, raising constructors and interface methods, `try?` both ways, parsing: 44 allocated, 44 freed), `run/rc/errors-arguments.adr`, `codegen/errors.adr`. All pass under ASan and match at -O2. `codegen/unsupported.adr` uses threads for its once-per-feature case now.

## §13. Structs and tuples
- [x] Sema: `struct` declarations; fields, methods (`self` read-only), `ref self` methods, interfaces in `{}`; no inheritance; self-containing struct is an error; memberwise constructor when no `__init__`; default `==` field by field
  - *Note:* a struct `__init__` may set fields through `self`; constructing a struct whose `__init__` raises raises. Generic structs report "can't be compiled yet" until §14.
- [x] Layout: LLVM struct type stored inline in locals, fields, lists and optionals; copy on assignment (retaining heap fields)
  - *Note:* `T?` for a struct is `{i1, S}`. List elements and map values holding several references use an `ALDER_KIND_STRUCT` type info listing their offsets; class `ref_offsets` flatten struct fields. Field accesses carry struct-path TBAA tags and list headers a tag of their own (`annotateAliasing`); `-O2` now runs the loop and SLP vectorisers. Bounds checks inside loops still block LICM: see §23.
- [x] Large structs passed by hidden pointer when the callee doesn't modify them
  - *Note:* over 32 bytes, for default and `final` parameters; a callee that reassigns the parameter copies it first.
- [x] `pts[i].x = …` in place; `for ref p in pts`
- [x] Struct → interface value: box into a heap object (documented cost)
  - *Note:* a `{header, struct}` box with its own class info, `__str__` hook and thunk itables.
- [x] Spawn arguments: struct values copied
  - *Note:* deferred to §22 with `spawn` itself; nothing to copy until threads exist.
- [x] Tests: errors (modifying `self` without `ref self`, recursive struct, inheritance attempt); run tests (copy semantics, list of structs in place, `for ref`, interfaces, `==`); `--emit-llvm` shows `list[Vec3]` as one contiguous array and no heap allocation for local structs
  - *Note:* `tests/lit/types/structs.adr`, `run/structs.adr`, `run/rc/structs.adr`, `codegen/structs.adr`.
- [x] Tuples, front end: `(T1, T2)` types (two or more elements); tuple expressions `(a, b)` and bare `a, b` after `return` and on the right of `=`; unpacking `a, b = e` (declares or assigns each name by the usual rules; `_` is a wildcard that discards one element and may repeat; a leading `final` makes every name final, as in `final a, _ = e`, and each name must be new; `(final a: int, b: int) = e` is the per-name form with types); the whole right side is evaluated before any target is assigned, so `a, b = b, a` swaps; exact arity checked; `p[k]` only with a constant `k` (negative allowed), with an error suggesting unpacking for a variable index; elements immutable; `==`/`<` element by element
  - *Note:* a struct inside a tuple is read-only too (`p[0].x = 5`, `p[0].grow()`); list and object elements can still be changed through their reference. A tuple expression is checked against an expected tuple type element by element, so `(1, none)` can be `(int, string?)`.
- [x] Tuples in `for`: `for a, b in xs` unpacks `list[(A, B)]`; `enumerate` yields `(int, T)`, replacing its special-cased bindings; `for (i: int, v: int) in …` is the typed form of the same unpacking
  - *Note:* one loop name over `enumerate`/`items()` gets the whole pair as a tuple. `m.items()` outside a loop now returns a `list[(K, V)]` (`alder_map_items`).
- [x] Tuples, codegen: an anonymous LLVM struct (shared layout code with structs); returned in registers when small; heap elements retained on copy; an unpacked large struct element that's never modified (nor the tuple) is read in place instead of copied, like the hidden-reference parameter rule; `print` as `(3, 'three')`
  - *Note:* not done: reading a large struct element in place instead of copying it when unpacking (moved to §23). Unpacking takes the right side owned and moves its elements into the targets; `_` releases its element. The lifetime analysis now also walks `try`/`raise` statements and every child expression.
- [x] Tuples, tests: parser (precedence of bare `a, b`, `(x)` is not a tuple), sema (arity mismatch, variable index, element assignment, mixed-type comparison, `final a, _ = e` makes `a` final, `final` unpacking onto an existing name), run tests (swap, divmod, list of tuples, `enumerate`, nested tuples, tuple of strings refcounted), VS Code grammar unchanged (no new keywords)
  - *Note:* `tests/lit/parse/tuples.adr`, `types/tuples.adr`, `run/tuples.adr` (rc-balanced), `codegen/tuples.adr`.

## §14. Generics
- [x] Sema: type parameters with interface constraints (`T: A + B`); `Self` in interfaces; generic bodies type-checked once against their constraints
  - *Note:* type parameters are opaque inside generic code; operators and methods on them come from their constraints' methods (`Self` bound to the parameter), and the `final` rules treat them as possibly heap values, so a generic body that passes its own checks passes for every type argument. `Self` in an interface is a type parameter of its own (`Symbol::selfType`), and such interfaces are constraints only.
- [x] Inference of type arguments at calls and constructions; explicit `f[int](…)` / `Stack[int]()`
  - *Note:* named arguments are unified first, then literals adapt (so `max(x, 0)` with `x: int{8}` is `int{8}`); a struct's from its fields, a class's from `__init__`. Inference synthesizes the arguments once (`presynthesized_`), and `checkArgs` then checks them against the copy's signature.
- [x] Built-in types implement std constraint interfaces (`Equatable`, `Comparable`, `Hashable`, `Printable`, `Number`); temporary prelude definitions until §19
  - *Note:* the prelude defines the five interfaces; built-in types satisfy them by a table (`satisfies`), classes and structs nominally (`{I}`) or by having the methods. A user declaration with the same name replaces the prelude's.
- [x] Monomorphisation: one instantiation per distinct type-argument list, cached; name mangling; recursion guard
  - *Note:* each copy is a deep clone of the declaration (`sema/Clone.cpp`) with fresh local and member symbols and its type parameters bound, checked as ordinary code (worklist in `checkInstances`) and appended to the module; IRGen skips generic declarations and compiles the copies. Names like `max[int]`; cached per (declaration, type arguments); copies more than 32 deep are an error. Errors inside a copy carry a note naming it.
- [x] Generic classes, structs, methods and interfaces
  - *Note:* generic methods are called directly (no vtable slot), through `CallExpr::instance`. Not yet: constraints with type arguments, explicit type arguments on method calls. Copies of generic structs print as `Pair(...)`.
- [x] Tests: errors (using an operation not in the constraints, constraint not satisfied, can't infer `T`); run tests (`max` on int/float/string, `Stack[T]`, `Pair[A, B]`, generic method, nested generics); `--emit-llvm` shows separate specialised functions with no dynamic calls
  - *Note:* `tests/lit/types/generics.adr`, `run/generics.adr` (rc-balanced), `codegen/generics.adr`.

## §15. Cycle collector
- [x] Acyclic-type inference: a class whose reference fields' types can't reach the class again is never tracked
  - *Note:* `codegen/IRGenCycles.cpp` builds a graph of heap object kinds (list, map and set types, classes, boxed structs), with an edge for each kind one can refer to; a class-typed reference reaches every subclass, an interface every implementer. Kinds on a cycle get `ALDER_TYPE_GC` in their type info.
- [x] Track the remaining container objects in a per-thread GC list
  - *Note:* tracked objects are linked through the header's gc links (`runtime/gc.c`), with a per-thread state shared with the allocation counters (`RtThread`, `runtime/internal.h`), inlined into allocation and free. Two generations; the header's `reserved` holds an object's.
- [x] Trial deletion via `typeinfo` traversal; free unreachable cycles
  - *Note:* `gc_prev` holds the outside-reference count during a collection, then the list is relinked. Garbage is held, emptied (releasing what it refers to), then released, so nothing is freed twice. A young collection treats references from old objects as outside ones.
- [x] Automatic trigger (every N container allocations) + `gc_collect()`
  - *Note:* young collections every 10k tracked allocations, doubling (to 256k) while they find nothing; a full one when the old generation has doubled. `gc_collect()` is full and returns the number freed; `--rc-stats` collects before counting. Deep copies pause collection (a copy holds uncounted references while its fields are copied). binary_trees: 1.87× → 2.04× (853 ms before generations).
- [x] Tests: GoogleTest graph tests on `runtime/core.c`; run tests (2-node, N-node, self-loop, cycles through lists) balanced under `--rc-stats`; ASan stress test
  - *Note:* `tests/unit/GcTest.cpp` (graphs built by hand, random graphs checked against reachability), `run/cycles.adr`, `run/cycles_stress.adr` (automatic collections while a long-lived structure changes; run under ASan by lit-asan), `codegen/cycles.adr`.

## §16. Constants & compile-time evaluation
- [x] Compile-time interpreter over the typed AST: ints, floats, bools, strings, lists, classes, optionals, `match`, loops, calls, builtin intrinsics; step limit (default 10M) with a clear error
  - *Note:* `sema/ConstEval.cpp` interprets the typed AST with the language's semantics: lists and objects are shared references, structs and tuples values (copied on write), `ref` parameters and `ref self` written back. Overflow, panics, `assert`, bad indexes and recursion deeper than 2,000 are errors with a note where it happened. Function bodies a constant needs are type-checked on demand. Not yet: maps and sets, `raise`/`except` (raising is an error), `defer`, `with`. `--const-steps=N` sets the limit.
- [x] Purity analysis (bottom-up over the call graph): I/O, threads, `unsafe`/`extern`, non-`const` global reads; error with a "calls X (line N)" note chain
  - *Note:* memoised per function (`impurityOf`); method calls are checked against the method the type names, and the interpreter refuses I/O itself too, for overrides. Constants report the whole chain, one note per call with its line.
- [x] ~~`@pure`: checked at the definition~~
  - *Note:* removed with attributes on 2026-12-31 (see the last TODO). The purity analysis itself stays: constants use it.
- [x] Materialise `const` heap values as LLVM read-only globals with `IMMORTAL` headers (RC operations skip them)
  - *Note:* strings and lists already were (§8); now also structs, tuples and optionals inside them (`emitConstant`). Objects are refused with a help.
- [x] `const` in type positions (`int{BITS}`) and `match` patterns
  - *Note:* already worked through the simple evaluator (§5); constants computed by calls work there too.
- [x] `if` on a `const` condition: unused branch still type-checked, then dropped
  - *Note:* `TypeChecker::constCondition` + `IRGen::emitIf`; the checker still checks every branch.
- [x] `-D NAME=value`: parse the value by the const's type; error on unknown name or type mismatch
  - *Note:* `int`, `float`, `bool`, `string` only; the value must fit the const's type; unknown names are an error.
- [x] Tests: `const` lookup tables built by functions (`--emit-llvm` shows a constant global, no calls); error tests (impure call with note chain, step limit, bad `-D`); run tests for `-D` overrides and folded `if DEBUG`
  - *Note:* `run/consts.adr` (also with `-D`), `codegen/consts.adr`, `types/consts.adr`.

## §17. Sized numeric types
- [x] `int{N}`, `uint{N}`, `float{N}` in sema + codegen
  - *Note:* types, layout and arithmetic were in place from §5–§7; this section fixed literals: one above `int`'s range for a `uint{64}` (it was synthesized as `int` first), and arithmetic on literals alone (`1 << 63`, `60 * 60`) taking the expected type, with a compile-time range check (shifts exempt, as they drop bits at run time).
- [x] Explicit conversions (sext/zext/trunc, fpext/fptrunc, int↔float)
  - *Note:* already there (`emitConversion`): sized ints wrap, floats truncate toward zero.
- [x] Unsigned div/compare/shift
  - *Note:* already there; covered by `run/sized.adr`.
- [x] Overflow: trap at `-O0`, wrap at `-O1+`
  - *Note:* `IRGen::emitIntOp`: `{s,u}{add,sub,mul}.with.overflow` and a panic when `-O0` (`IRGenOptions::checkOverflow`); constants fold. Negation and `MIN / -1` too. Benchmarks (at `-O2`) unchanged.
- [x] Works in fields, lists, optionals
  - *Note:* covered by `run/sized.adr`.
- [x] Tests: mixed-size errors; wraparound; unsigned compare; float32 precision; overflow trap
  - *Note:* `types/sized.adr`, `run/sized.adr`, `run/panic/overflow.adr` (each operator, unsigned, `+=`, and wrapping at `-O2`).

## §18. `extern fn`, `unsafe`, `ptr[T]`, `defer`
- [x] `extern fn` → C-ABI declarations
  - *Note:* `IRGen::declareExtern` (IRGenUnsafe.cpp): the C name, `signext`/`zeroext` on small integers and `bool`. The checker allows C types only (numbers, `bool`, `ptr[T]`, `ptr[T]?`). Calling one needs `unsafe`.
- [x] `ptr[T]`: deref/index, arithmetic, null; gated to std + `unsafe`
  - *Note:* lowered to `ptr`; `ptr[T]?` is nullable (null is `none`). `p[i]`, `p + n`, `p - n`, `q - p` (elements), comparisons, `ptr[U](p)`. Gated by `TypeChecker::requireUnsafe` (`unsafe_` depth); only `unsafe fn` signatures mention `ptr`. Runtime `runtime/raw.c`: zeroed memory, panics on a negative count.
- [x] `with buf = alloc[T](n):` scoped allocation
  - *Note:* a `ScopeExit` on the `with` scope frees it on every exit (`IRGen::emitScopeExits`, run first in `releaseScopes`).
- [x] ~~Linear ownership check~~ dropped: raw pointers have no ownership rules (it would need unique/shared/weak pointer kinds); scoped `with`, `defer` and the debug checks cover cleanup
- [x] `defer`
  - *Note:* **block** exit, not function exit (Swift/Zig, no run-time list; the same at a function's top level); spec updated. Can't `return`/`break`/`continue`/raise. Its uses are never a variable's last use (`LifetimeWalker`).
- [x] ~~Non-escape analysis for borrowed pointers~~ dropped with the ownership check; §20 writes its own for `region:`
- [x] Debug-build generation checks on deref
  - *Note:* at -O0 (`IRGenOptions::checkPointers`): `alder_raw_alloc_checked` records each block (sorted, 16 bytes of padding each side), `alder_raw_check` on each `p[i]` (freed, before the start, past the end), `alder_raw_free_checked` (twice, not from `alloc`, the middle); freed memory waits in a 64 MiB quarantine. Not thread-safe yet (§22).
- [x] Tests: run tests calling `strlen`, `memcpy`; debug-check panics
  - *Note:* `types/unsafe.adr`, `run/unsafe.adr` (`strlen`, `memcpy`, `getenv`, `abs`, -O0 and -O2), `run/panic/pointers.adr` (one per debug check), `codegen/unsafe.adr`.

## §18b. Modules and `import`
- [x] `import a.b [as c]`, `from a.b import x [as y], ...` (parenthesised lists too); imports only at the top of a file
  - *Note:* the parser turns `m.name` (and `m.Type` in types) into a `NameExpr`/`NamedTypeExpr` with a `qualifier`, using the file's own imports, so nothing after the resolver knows about modules. `from m import *` is refused.
- [x] Loader: `a/b.adr` next to the importing file, then the main file's folder, then the standard library (`std/`, `--std-dir=DIR`); each file once; cycles allowed
  - *Note:* `sema/Modules.cpp` (`loadProgram`, `mergeProgram`); `Program::order` puts each module after its imports, the prelude first. The prelude is a module of its own, seen by every module.
- [x] Resolver: a scope per module (on top of the prelude's), `from` names bound into it, qualified lookups, `_private` names, no local named like an imported module
  - *Note:* `Resolver::resolveProgram`: all modules' top-level names first, then each module's body. Then the modules are merged into one `ModuleNode` (dependencies first, so globals initialise in import order) and type-checked and compiled as one program, as before.
- [x] Codegen: names from imported modules qualified in the IR (`alder.geometry.Point.new`); only the main file's `main` is the entry
  - *Note:* `Symbol::module`, `IRGen::irName`.
- [x] `std/math.adr` (constants, `gcd`, `lcm`, `clamp`, `radians`, `degrees`) as the first standard library module
- [x] The prelude is the module `builtins`: every file can write `builtins.print` to reach a builtin its own names hide (as Python's `builtins`)
  - *Note:* every parser knows the qualifier `builtins`; `lookupQualified` looks in the prelude module, then the built-in table.
- [x] Tests: `run/imports.adr` (packages, aliases, same name in two modules, cross-module subclass/interface/static method, private globals, a cycle, `import math`), `types/imports.adr`
- [ ] Later: unused-import warnings; did-you-mean for `m.nmae`; relative imports (`from . import x`) if packages grow

## §19. Std in Alder
Builtins move out of the compiler into Alder modules under `std/` (§18b): `std/builtins.adr` (the prelude, also reachable as `builtins.name`) is imported into every module automatically (replacing the temporary prelude table), the rest are imported by name (`import math`).
- [x] Builtins found by module: `sqrt`, `pow`, `floor`, `ceil` in `math`; `gc_collect` in `gc`; `perftime` in `perf`; the core (`print`, `len`, `range`, `str`, conversions, `abs`/`min`/`max`, `panic`, `Error`, the interfaces) stays in `builtins`
  - *Note:* still compiled by the compiler: `Resolver::kHomedBuiltins` gives each a home module, and the resolver puts it in that standard library module's scope (only one found in `std/`, so a file of your own named `math` doesn't get them). Used without the import: "`sqrt` is in the `math` module" with the `from` line to add. `Resolver::resolve` (one file, unit tests) still sees them all. Tests and benchmarks import them; benchmarks unchanged.
- [x] Methods of `string` written in Alder: `startswith`, `endswith`, `find`, `rfind`, `count`, `replace`, `split`, `words`, `lines`, `join`, `strip`, `lstrip`, `rstrip`, `upper`, `lower`, `isspace`, `isdigit`, `isalpha`, `isalnum`; builtins `ord` and `chr`
  - *Note:* a function in a std module whose first parameter is `self: string` is a method (`FuncDecl::builtinMethod`, set by the resolver, which keeps it out of scope; IR name `alder.builtins.method.split`). `TypeChecker::synthBuiltinMethod` checks the arguments without `self`, then rewrites `s.split(x)` to `split(s, x)`, so codegen, constants and the optimiser see a plain call. `_helpers` are only callable from std methods. Misspellings get "did you mean". `split()` with no argument waits for §25 (optional parameters); `words()` until then. `ord`/`chr`: `alder_str_ord`/`alder_str_chr` (ASCII `chr` returns the shared one-character strings), and in `ConstEval`. Tests: `run/string-methods.adr` (-O0 and -O2), `run/panic/strings.adr`, `types/string-methods.adr`.
  - Later: these loop over characters through `s[i]` (a call each, and O(n) per index for non-ASCII text); a byte-level view for std code (`unsafe`) would make `find`/`split` as fast as C's `memmem`.
- [x] Methods of `list` written in Alder: `insert`, `remove`, `index`, `count`, `extend`, `clear`, `reverse`, `sort` (stable merge sort of insertion-sorted runs; 1M ints ≈ the hand-written merge sort benchmark), and the function `sorted`
  - *Note:* `fn sort[T: Comparable](self: list[T])`: `synthBuiltinMethod` binds the type parameters from the receiver (`unify` with `self`'s type), infers the rest from the arguments, instantiates, then rewrites as for strings. A non-`final` `self` can't take a read-only list ("`xs` is final, but `sort` changes it"). Instances keep their generic's module, so IR names don't clash (`alder.builtins.method.sort[int]`; also fixed for generic classes of imported modules). Prelude functions (`sorted`) are hidden by a local of the same name, like builtins (`Symbol::inPrelude`).
  - *Note:* a panic inside the standard library is reported at the program's call: generated code stores the call's location in the thread-local `alder_std_caller` when user code calls a std function (one store; `SourceManager::markLibrary` marks std files and `AlderLoc::std` std locations), and `alder_panic` prints that line first, then the std one.
  - *Note:* fixed on the way: a class that lists a `Self`-using interface (`class P{Comparable}` with `__lt__(self, other: P)`) was refused; the interface's signature is now compared with `Self` as the class.
  - Later: `xs.sort(key=...)` and `reverse=` need function values and keyword arguments; `min`/`max`/`sum` over lists in Alder.
- [x] Unused standard library code isn't compiled: IRGen tags std functions (`kLibraryAttr`), and the backend drops the ones nothing calls before optimising, even at -O0 (hello world: 7 functions, not 27)
- [ ] Maps and sets: `m.get`, `keys`, `values`, `items`, `union`, ... as std methods (`self: map[K, V]`), when the std can reach the map runtime (needs `extern fn` taking a map, or a std-only intrinsic)
- [ ] Compile speed: cache the non-generic std as bitcode (`alderc --emit-bc`), linked with `llvm::Linker`, internalize + inline; generic std code stays source (checked per program). Only worth it once std is large: today the whole std is checked in a few ms.
- ~~Lower `print`, `len`, `append`, `pop`, `str`, conversions to std functions; delete the prelude table and C print helpers~~ *Decided against:* these compile to inline IR with fast paths per type (a `list[float]` element is a load; `print` of an `int` is one call), which Alder code over generic types can't match yet. They stay built into the compiler; std in Alder is for everything above them. Revisit if `unsafe` std code ever reaches the same codegen. *Revisited for `append`/`pop`:* moved to the std on the `_list_set_len` primitive with no loss (it's inlined at `-O2`); see §25 and the TODO at the end.
- [x] Tests: full suite unchanged; benchmarks unchanged (binary_trees 2.03×, merge_sort 1.64×, nbody 1.10×, spectral_norm 1.21×, string_building 4.75×, word_count 2.71×)

## §20. `region:` arena blocks
- [x] Runtime arena stack; `ARENA` flag; RC skipped for arena objects; bulk free at exit
  - *Note:* `runtime/region.c`. 64 KiB chunks (big objects get their own); arena objects are flagged `ARENA|IMMORTAL`, so the existing RC fast paths skip them and the cycle collector never sees them. Objects holding references (lists, maps, classes with reference fields) are listed and taken apart in reverse at exit; strings and plain-field objects are just dropped with their chunk. A list's element buffer goes in the arena only when one region is running (otherwise an outer region's list could grow into an inner arena). Chunks and the arena record are kept for the next region. Codegen: `alder_region_enter`, a scope with `region` set whose exit (every path, after `finally`) calls `alder_region_exit`; `emitRaise` calls `alder_region_rescue`, which deep-copies the error into normal memory, when the raise leaves a region.
- [x] Escape check: return, outer var/container/field, static field
  - *Note:* `src/sema/Regions.cpp`, run by the driver after type checking. Per function, a level for each variable (0 = normal memory, k = the kth region around): the shallowest level the object may be at, the deepest level of anything it reaches, and the level of what it holds; flow-insensitive, iterated to a fixpoint. Also covers map keys, `for ref` variables, nested regions and `ref` arguments.
- [x] Per-function escape summaries (bottom-up; conservative for recursion and virtual calls)
  - *Note:* for each parameter (and for "objects made during the call"): which parameters' objects or globals it may be stored in, which `ref` parameters it may be assigned to, and which parameters the result may be or hold. Computed for all functions together to a fixpoint (handles recursion). A method call through a class or interface uses every method of that name; generic code is checked through its instances, which includes the std's list methods.
- [x] `copy(x)` and `copy` params as the way out of a region (copy made in normal memory)
  - *Note:* `alder_deep_copy` suspends the arena while copying; a string shared out of the arena (`rt_share`) is copied as well.
- [x] Tests: one error test per escape route; hot-loop run test with ~0 RC frees and no leaks
  - *Note:* `types/regions.adr` (15 routes); `run/regions.adr` (1000 region iterations with lists, maps, classes, copies, nested regions, `return`/`break` out of a region, an error caught outside, a `copy` parameter; `--rc-stats` 0 live, also under ASan through lit-asan). A hot loop of 20 objects per iteration ran in 0.14 s instead of 0.24 s; binary_trees with a region 0.36 s instead of 0.60 s (`bench/RESULTS.md`). Map inserts are refused for possibly-region keys even when the key exists already (conservative).

## §21. ~~`@nogc` functions~~
- Removed on 2026-12-31 with attributes, to come back with them (see the last TODO). It had worked as a mode of the region checker plus `FunctionState::nogc` (no retains or releases in the function), first with name lists for builtins and a blanket allowance for std methods, then briefly with "what does this call count" inferred from callee bodies. The inferred design is recorded in the TODO. What stayed: the escape check's one table of builtin effects (`builtinEffect` in `src/sema/Regions.cpp`: which builtins make new objects and which keep their arguments), in place of the name lists it had used.

## §22. Threads
- [ ] Sema: `with threads:`, `spawn` / `spawn daemon` (functions and methods), `thread[T]` with `.join()` / `.done`, `with x:` / `with a, b:`
- [ ] Errors: region value passed to a non-`copy` `spawn` param
- [ ] `copy` params on spawned functions: the thread gets a private copy, which is not marked `SHARED` (no locks)
- [ ] Thread groups in the cleanup stack (joined on every exit path); program group joined after `main`; daemons stopped at exit
- [ ] `spawn` lowering: closure record + `rt_mark_shared` deep walk + `rt_spawn`
- [ ] Per-statement lock sets (calls evaluated first; address-ordered; reentrant); `with x:` block locks
- [ ] Runtime: pthreads, lazy per-object locks, atomic RC on `SHARED`, per-thread GC
- [ ] `FROZEN`/`IMMORTAL` objects: no locks, and the deep-mark walk stops at them (frozen objects get atomic RC only)
- [ ] Raising spawned functions: `join()` has the function's `raises`; error if a raising thread's handle is never joined; error on `spawn daemon` of a raising function; a panic in any thread stops the program
- [ ] `std/thread.adr`: `channel[T]` (send/recv/close, iterable)
- [ ] Atomics for lock-free code (in `unsafe`), as the std module `atomic` (`std/atomic.adr`; the operations are builtins homed there like `math.sqrt`, via `kHomedBuiltins`): `load`/`store`/`swap`/`cas`/`add`/`sub` on `int`, `bool` and `ptr[T]` fields and pointer targets, with an optional memory order from the module's constants `RELAXED`/`ACQUIRE`/`RELEASE`/`ACQ_REL`/`SEQ_CST` (default `SEQ_CST`; must be a constant; orders invalid for the operation are errors), lowered to LLVM `load atomic`/`store atomic`/`atomicrmw`/`cmpxchg`
- [ ] Std: a lock-free single-producer/single-consumer queue (`SpscQueue[T]`, ring buffer) and a multi-producer queue (Michael–Scott on `ptr` nodes) written with atomics, as the proof the primitives are enough (they need automatic locking turned off for their objects: `@nolock`, waiting on attributes, last TODO); tested under `--sanitize=thread`
- [ ] Tests: exact N×M counters (list, field, static); `with x:` check-then-act; early return still joins; background vs daemon exit behaviour; error re-raise; `spawn obj.method()`; no lock calls in non-spawning code or on `final`/`const` reads; `join()` semantics; error tests; full thread suite under `--sanitize=thread`

## §23. Performance passes
- [ ] Escape analysis → stack allocation of non-escaping class instances and lists (reuses the §18/§20 escape analysis)
- [ ] RC optimiser: hand over (no count) on last use; remove matching retain/release pairs; borrowed loop variables and `match` bindings (both retain now, even when the list or subject outlives them; see `codegen/optionals.adr`)
- [ ] Whole-program devirtualisation: methods without overrides are called directly; class-hierarchy analysis for interface calls with one implementer
- [ ] Bounds-check elimination for provably in-range indexes (`for i in range(len(xs))`) and loop-invariant hoisting of the checks (in nbody's inner loop they keep LICM from hoisting list loads; §13)
- [ ] Unpacking a large struct tuple element that neither the tuple nor the new name changes reads it in place instead of copying (moved from §13)
- [ ] Type-specialised maps and sets: hashing, probing and key comparison generated inline per key type, like list element access (§8b calls the runtime, which switches on the key kind); cached string hashes
- [ ] Fast per-thread size-class allocator in `runtime/core.c`
- [ ] Tests: `--emit-llvm` checks for each optimisation; `--rc-stats` shows fewer allocations for non-escaping objects; `bench/` compared with the §9 baseline (target ≤ ~1.5× C++)

## §24. Optimization, debug info, cleanup
- [ ] `-O0..3` via `PassBuilder`
- [ ] `-g` with `DIBuilder` (lines, locals, class types)
- [ ] Port remaining legacy behaviours; delete `legacy/`
- [ ] Update `README.md`, `Alder.md`, VS Code grammar (`alder-vscode/syntaxes/alder.tmLanguage.json`)
  - *Note:* the VS Code grammar was rewritten for the new syntax after §3 (v0.2.0): every keyword, types in all annotation positions (`int{32}`, `list[T]`, `T?`, generics and constraints, class headers, `raises`, `except`), and the literal forms. Here it only needs a final pass for anything added later.
- [ ] Tests: full suite identical at `-O0` and `-O2`

## §25. Optional parameters
- [x] Syntax: `fn greet(name: string, greeting: string = "hello") -> void`. A default can be given only to trailing parameters (an error points at the first parameter without one after a default). Parser, AST (`Param::defaultValue`), `--dump-ast`.
  - *Note:* done early (during §21), because `xs.pop()`/`xs.pop(i)` moved to the std as one method. Along with it, `-> void` became optional: a function without `->` returns nothing (`Parser::parseFunc`; `return x` in one gets "has no return type … `-> int`").
- [x] Defaults are evaluated **at each call** that omits the argument, not once at definition. This avoids Python's shared mutable default (`def f(xs=[])`): every call gets a fresh `[]`. A default may refer to earlier parameters (`fn slice(xs: list[int], stop: int = len(xs))`) and to globals and constants.
  - *Note:* globals, constants and functions work. Earlier parameters don't yet: the default is resolved outside the function and cloned into the call, so a parameter name would mean nothing there; it's an error ("a default can't use the parameter `xs`"). Supporting them means binding the earlier arguments to temporaries at the call.
- [x] Rules: `ref` parameters can't have a default (there's no caller variable to refer to). `final` and `copy` parameters can. A default must have the parameter's type (same inference as a variable's initialiser, so `x: float = 1` is fine).
- [x] Calls: fewer arguments than parameters is allowed down to the number without defaults. Errors name the missing parameter ("`greet` needs `name`") or the extra argument.
  - *Note:* the count error is the existing "`greet` takes 1 to 2 arguments, but 3 were given"; naming the missing parameter is still to do. A default whose own check failed isn't reported again at each call (`TypeChecker::badDefaults_`).
- [ ] Keyword arguments: `greet("ann", greeting="hi")`, so a later default can be given without the ones before it. They come after positional arguments, each parameter at most once. They work for any parameter, not just ones with defaults.
- [ ] Interaction with other features: methods (§10, incl. `self`), generics (§14, a default's type is checked per instantiation), `spawn f(...)` (§22), interfaces (a method's defaults must match the interface's), function values if added later.
- [x] Codegen: the caller fills in omitted arguments by emitting the default expression in the callee's parameter scope, so `ref`/borrowing/ownership rules apply to it as to any argument. No runtime cost when every argument is given.
  - *Note:* done in the type checker instead: `checkArgs` appends a clone of each missing default (`Cloner::cloneExpr`, via `Signature::defaults`) to the call, so codegen, `ConstEval` and the region check all see an ordinary argument.
- [ ] Docs: `Alder.md` functions section (defaults, keyword arguments, per-call evaluation vs Python), VS Code grammar for `name=` in calls
- [ ] Std: `s.split()` with no separator splits on whitespace (as Python; `words()` until then), `s.strip(chars)`, `s.find(sub, start)`, ~~`xs.pop()`/`xs.pop(i)` as one std method~~ (done)
  - *Note:* `append` and `pop` are now Alder in `std/builtins.adr`, on one std-only primitive `_list_set_len(xs, n)` (growing zero-fills the new slots, inline; shrinking calls `alder_list_truncate`, which releases what the dropped elements held). The compiler's own `append`/`pop` (type checking, codegen, `ConstEval`, the region checker) is gone. Benchmarks unchanged: at `-O2` the std `append` inlines to the old code. Std methods also see only std names when resolved (`Resolver::stdOnly_`), and a method whose list settles `T` checks its arguments against it ("argument 1 (`x`) should be `int`").
- [ ] Tests: parser (defaults, keyword args, errors for non-trailing defaults); type checker (default type mismatch, `ref` with default, missing/extra/duplicate/unknown keyword arguments, default referring to an earlier parameter); run tests (omitted args, keyword args out of order, mutable default is fresh per call with `--rc-stats` balanced)

## §26. Conditional expressions (requested)
- [x] Syntax: Python's `a if cond else b`, binding looser than `or`; the condition is an operator expression, the `else` side may be another conditional (right-associative). `ConditionalExpr`; `--dump-ast` prints `(if cond a b)`.
  - *Note:* `Parser::parseExpr` handles it at the lowest precedence on top of `parseBinary` (the old operator loop); a missing `else` is "expected `else` in the conditional expression `a if condition else b`".
- [x] Types: the condition is a `bool`; with an expected type each side is checked against it; otherwise a side that isn't an adaptable literal decides (two number literals give `float` if either is one), `none` on one side makes it optional, and a class with its base gives the base. Different types are one error naming both.
  - *Note:* `TypeChecker::synthConditional`, and a case at the top of `checkExpr`. `readOnlyReason` looks at both sides, so a `final` side makes the new variable read-only, as plain assignment does. Both constant evaluators handle it.
- [x] Codegen: a branch per side, each with its own temporaries scope (`FullExpr`) and producing an owned value of the result type (a variable's last use is handed over), joined by a phi.
  - *Note:* `IRGen::emitConditional`. The region escape check and its summaries treat it as either side.
- [x] Tests: `parse/precedence.adr` (5 forms), `run/conditional.adr` (chains, literal adaptation, optionals, base classes, side effects only on the chosen side, constants; `--rc-stats` 0 live, -O2, ASan), `types/conditional.adr` (6 errors, plus a region escape), ParserTest (missing `else`).

## TODO
- [ ] Builtins still special-cased by name in the compiler (`print`, `len`, `str`, `range`, `copy`, map and set methods): move them to the std where a primitive makes that cheap, as was done for `append`/`pop`. The escape check describes the ones left in one table (`builtinEffect`); everything written in Alder it reads from the body.
- [ ] **Attributes (`@`), last.** Removed on 2026-12-31 until there's a modular design, so the set can be extended without changing the compiler. Everything below was implemented or planned before that, and is to be thought through again on top of the design.
  - [ ] **The design.** Options to weigh: attributes declared in the standard library (`attribute nogc` with a documented contract the compiler hooks onto), so the set is defined in Alder and an unknown one is an error that points there; user attributes that are just markers, readable by compile-time code (`ConstEval`) or by checks written as compile-time functions; a small, stable set of compiler hooks (code generation, a checking pass, LLVM function attributes) that a std-declared attribute maps onto. Where attributes may go (functions, methods, classes, blocks?), whether they take arguments (`@inline(always)`?), and how they interact with generics (checked per copy) and overrides (must an override repeat it?). The same question applies to the parameter modifiers (`final`, `copy`, `ref`), keywords with fixed meanings today.
  - [ ] `@nogc` (was §21, implemented then removed): no reference counting in the function. Decided design: no marks or name lists; work out what each function counts from its body (a summary fact per function and generic copy, like the escape summaries: which parameters' objects, objects made during the call, objects it isn't given), with one table for the primitives that have no Alder body. A `@nogc` function may then call anything whose counting touches only objects made in its own `region:` blocks; std code gets no exemption (`append` on a `list[float]` counts nothing, on a `list[string]` it counts). Its own rules: no reference results, no errors (`raise`/`raises`/`try`/`except`), no `copy`, no `spawn`, no assigning over references held by outside objects, `ref` params, globals or static fields. Codegen emits no retains or releases in it. binary_trees with it on `check` plus a region was 1.17× C++.
  - [ ] `@pure` (was §16, implemented then removed): the function has no side effects, checked at the function itself with the purity analysis constants use (note chain "calls X (line N)"), so a later edit can't silently break `const`s elsewhere. Mainly for library code.
  - [ ] `@perftime` (was §9, implemented then removed): time every call of a function, in the same table as `with perftime(...)` (a wrapper around `alder.f.body`, so every `return` is timed and recursion counts each call); compiled away by `--no-perftime`.
  - [ ] `@nolock` (planned for §22): on a class, its objects are never locked (field access takes no lock even when `SHARED`; `with x:` on one is an error); on a function, its statements take no automatic locks. Only in `unsafe` code and the std, since the compiler can't check it. For the std's lock-free queues, built with the `atomic` module.
  - [ ] `@inline` / `@noinline` (planned for §23): always / never inline the function (LLVM `alwaysinline` / `noinline`).
  - [ ] `@cold` (planned for §23): rarely called, such as error paths; kept out of the hot code (LLVM `cold`).
  - [ ] `@unchecked` (planned for §23): no bounds or overflow checks inside the function; only where indexes are proven safe.
  - [ ] `@fastmath` (planned for §23): the compiler may reorder floating-point maths (fast-math flags; enables SIMD; results may differ in the last bits).
