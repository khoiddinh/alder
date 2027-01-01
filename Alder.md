# Alder Language Reference

Alder is a statically typed language with Python-style syntax (indentation-based blocks) that compiles to native code through **LLVM**. It aims to feel like Python (references everywhere, automatic memory, simple threads) while staying fast and checking types at compile time.

> **Status.** The LLVM compiler (`alderc`) is being rewritten section by section; progress is tracked in [`plan.md`](plan.md). Features not built yet are marked *(planned, §N)*, where N is the section of `plan.md` that delivers them. The old C++ transpiler was removed once the rewrite covered everything it did (its history is in git).

Each feature below comes with a short **Design note** explaining why it works the way it does.

---

## Contents

1. [Compiling](#compiling)
2. [Comments and indentation](#comments-and-indentation)
3. [Types](#types)
4. [Variables and type inference](#variables-and-type-inference)
5. [Unmodifiable values and constants](#unmodifiable-values-and-constants)
6. [Literals](#literals)
7. [Operators](#operators)
8. [Functions](#functions)
9. [Control flow](#control-flow)
10. [`match`](#match)
11. [Lists: indexing and slicing](#lists-indexing-and-slicing)
12. [Maps and sets](#maps-and-sets)
13. [Classes](#classes)
14. [Interfaces](#interfaces)
15. [Structs](#structs)
16. [Tuples](#tuples)
17. [Generics](#generics)
18. [Optionals](#optionals)
19. [Errors](#errors)
20. [Modules and imports](#modules-and-imports)
21. [Builtins (the prelude)](#builtins-the-prelude)
22. [Memory model](#memory-model)
23. [Threads](#threads)
24. [Performance](#performance)
25. [Standard library and FFI (internals)](#standard-library-and-ffi-internals)
26. [Full example](#full-example)
27. [Design decisions at a glance](#design-decisions-at-a-glance)

---

## Compiling

*(available now for programs using numbers, bools, strings, lists, views, maps, sets, classes, interfaces, optionals, errors, functions, `ref` parameters, globals and control flow, §6–12; the rest as marked)*

```
alderc <source.adr>                 # compile to a binary named after the source file
alderc <source.adr> -o <binary>     # choose the binary name
alderc <source.adr> -O2             # optimisation level -O0..-O3 (default -O0)
```

A program starts at `fn main()`, which takes no parameters and returns `void` or an `int`. The `int` is the process exit code. Global variables are set, in file order, before `main` runs. When a program uses something that can't be compiled yet, `alderc` says so and names the `plan.md` section that adds it.

Developer and debugging flags:

| Flag | What it does |
|---|---|
| `--dump-tokens` | print the token stream (available now) |
| `--dump-ast` | print the syntax tree: declarations and statements as an indented outline, expressions as S-expressions like `(+ 1 (* 2 3))` (available now) |
| `--dump-types` | print every declaration with its type: globals, fields, signatures, and each local variable and binding with its inferred type (available now) |
| `--emit-llvm` | write LLVM IR (`.ll`) instead of a binary (available now) |
| `-S` / `-c` | write assembly (`.s`) / an object file (`.o`) (available now); `-o -` writes IR or assembly to the terminal |
| `-g` | include debug information for lldb or gdb (available now): break on a source line, step, see the backtrace, and print parameters and local variables. Numbers and bools print as values; a struct prints its fields; an object, string or list is a pointer to its contents (`p *node`, `p xs->data[2]`, `p (char*)name->data`). Maps, sets and the rest show their type only. A panic prints the whole stack (see [Panics](#panics)). On macOS the information goes into `<binary>.dSYM` next to the binary, which lldb finds by itself. Works with `-O2` too, where values the optimiser removed show as unavailable |
| `--sanitize=address\|thread` | build with AddressSanitizer / ThreadSanitizer (catches data races in generated code) |
| `--rc-stats` | at exit, print how many heap objects were allocated, freed and still live (available now); objects the compiler placed in a function's stack frame, because they can't outlive their variable's block, aren't heap objects and don't count |
| `--no-perftime` | compile `with perftime(...)` away (available now) |
| `-D NAME=value` | override a top-level `const` (see [Build configuration](#build-configuration-with--d)) |

`alderc` needs no external C++ compiler. It uses LLVM to produce machine code, then links it with Alder's small runtime library using the system C compiler (`cc`) as the linker driver, since `cc` knows where the C library is. On macOS that's the Xcode command-line tools.

---

## Comments and indentation

```python
# this is a comment (no multi-line comments)
```

Blocks are delimited by indentation, as in Python. Each nested level must be indented further than its parent, and one block must use consistent indentation. Mixing tabs and spaces in one file is an error. Newlines inside `()`, `[]` and `{}` are ignored, so long expressions can span lines:

```python
total = add(first_value,
            second_value)
```

---

## Types

| Alder | Meaning | Kind |
|---|---|---|
| `int` | 64-bit signed integer | plain value |
| `float` | 64-bit floating point | plain value |
| `bool` | `true` / `false` | plain value |
| `string` | immutable UTF-8 text | heap object |
| `list[T]` | growable list of `T` | heap object |
| `view[T]` | a window onto part of a list, with no copy (see [Slice views](#slice-views)) | plain value (refers to a list) |
| `void` | no value (function return type only) | — |
| `T?` | optional `T`: either a `T` or `none` (see [Optionals](#optionals)) | depends on `T` |
| class / interface names | see [Classes](#classes) and [Interfaces](#interfaces) | heap object |
| struct names | see [Structs](#structs) | plain value |
| `map[K, V]` | key → value table; `map{ordered}[K, V]` keeps keys sorted (see [Maps and sets](#maps-and-sets)) | heap object |
| `set[T]` | collection of distinct values; `set{ordered}[T]` keeps them sorted | heap object |
| `(T1, T2, …)` | tuple: a fixed group of values (see [Tuples](#tuples)) | plain value |

**Plain values** are stored directly in the variable and copied on assignment. **Heap objects** are referenced: a variable holds a reference, and assigning or passing it shares the same object (see [Memory model](#memory-model)).

### Size modifiers (optional)

Plain `int` and `float` are the normal way to write Alder. When you need a specific width (binary formats, C interop, saving memory in huge lists), add a modifier:

| Type | Range |
|---|---|
| `int{8}`, `int{16}`, `int{32}`, `int{64}` | signed; `int` = `int{64}` |
| `uint{8}`, `uint{16}`, `uint{32}`, `uint{64}` | unsigned |
| `float{32}`, `float{64}` | `float` = `float{64}` |

```python
pixels: list[uint{8}] = [255, 128, 0]
small: int{32} = 70000
big = int(small)            # converting between sizes is explicit
narrow = int{32}(big)
```

Literals take on whatever size the context expects (`pixels` above), and so does arithmetic on literals alone (`mask: uint{64} = 1 << 63`, `all: uint{64} = ~0`, `hour: int{32} = 60 * 60`), which must fit. Mixed-size arithmetic like `small + big` is an error until you convert one side. Integer overflow in `+`, `-`, `*`, negation and `MIN / -1` **panics** in debug builds (`-O0`, "integer overflow: the result of `+` doesn't fit `int{8}`") and wraps in optimised builds. Converting to a smaller size (`int{8}(x)`) always wraps, and a float converts to an integer by dropping the fraction; shifts drop the bits shifted out.

> **Design note.** Python has a single `int`, and most Alder code should too. Widths are an opt-in modifier rather than a zoo of names (`i32`, `u8`, …), so they stay out of your way until you need them.

---

## Variables and type inference

*(implemented, §4–5)*

Assigning to a new name **declares** it, and its type is inferred from the value:

```python
x = 10              # declares x: int
name = "alder"      # declares name: string
nums = [1, 2, 3]    # declares nums: list[int]
x = 20              # x already exists, so this assigns
```

**The rule:** if the name already exists in the current scope or any enclosing scope, `=` assigns to it. Otherwise it declares a new variable in the current block. Once declared, a variable's type never changes (`x = "hi"` after the lines above is a type error).

Write the type yourself when you want to pin it, or when the value can't tell the compiler (an empty list):

```python
ret: list[int] = []
ratio: float = 1          # the literal 1 becomes a float
```

A variable declared inside a block (`if`, `while`, `for`, …) exists only inside that block. To use a value after the block, assign the variable before it:

```python
if ready:
    msg = "go"
print(msg)                # error: `msg` is not defined
                          #  note: `msg` was declared inside the `if` block, and only exists until that block ends

msg = "wait"              # declare it first...
if ready:
    msg = "go"            # ...and this assigns it
print(msg)
```

The compiler **warns** when a variable is assigned but never read, which catches typos like `totl = total + 1` creating a new variable (the warning suggests `total`). Names starting with `_` are exempt, and `_` on its own is a throwaway name that can be bound as often as you like but never read (`for _ in range(3):`).

#### Scope rules in detail

- **Globals** are top-level variables (`count = 0`, `final X = …`, `const K = …`). Functions can read and assign them directly; no `global` keyword is needed, since `count = count + 1` inside a function finds the existing global.
- **Order:** functions, classes, interfaces, constants and globals can be used anywhere inside function bodies, regardless of where they appear in the file. A global's initial value may only use globals declared *above* it.
- **New names:** explicit declarations (`x: int = 1`, `final x = …`, `const X = …`), parameters, and the variables bound by `for`, `except … as e`, `with x = …` and `case name:` always create a new variable. Reusing the name of a variable from the same function is an error (no accidental shadowing). Shadowing a *global* with an explicit declaration is allowed.
- **Builtins:** naming a variable after a builtin function (`max = 0`) is allowed with a warning, and that builtin can't be called in that scope. Functions, classes and types can't be assigned to.
- **`case name:`** binds a new variable, unless `name` is a `const`, in which case the case compares against it.

#### How types are worked out

Every expression's type comes either from its parts (`a + b` has the type of `a` and `b`) or from where it's used (the declared type of a variable, a parameter or a return value). The second direction is how literals get their types:

- **Number literals adapt.** `1` is an `int` on its own, but takes the type the context needs: `ratio: float = 1`, `small: int{8} = -5`, `fs: list[float] = [1, 2.5]`. In arithmetic a literal takes the type of the other operand, so `x * 2` works whether `x` is an `int`, a `float` or an `int{32}`. A literal that doesn't fit is an error (`b: int{8} = 200`).
- **No other implicit conversions.** `n + f` with `n: int` and `f: float` is an error; write `float(n) + f`. The same goes for mixing sizes (`int{32}` with `int`) and for passing an `int` variable to a `float` parameter.
- **`[]` and `none` need context.** `xs = []` and `x = none` are errors because nothing says what the list holds or what the optional wraps; write `xs: list[int] = []`. As an argument or a return value, the parameter or return type provides the context.
- **`int / int` truncates** toward zero and stays an `int` (`7 / 2 == 3`). **`%` is C's**, to match: the result has the dividend's sign (`-7 % 3 == -1`, `7 % -3 == 1`, and `-7.5 % 2.0 == -1.5` for floats, like `fmod`), so `(a / b) * b + a % b == a` always holds. Unlike Python, `-1 % 10` is `-1`, not `9`. `% 0` panics. `+` also joins two strings or two lists of the same type; joining a string with anything else needs `str(...)`. Building a string with repeated `s += t` takes linear time, as in CPython: when nothing else refers to the string, it grows in place. A join like `"w" + str(n) + ","` makes only the final string (the pieces are written one after another), and `s += "(" + str(x) + ")"` appends them to `s` without making any string at all.
- **Conditions are `bool`.** `if`, `while`, `assert`, `not`, `and` and `or` take only `bool`.
- **Comparisons:** numbers and strings can be ordered; `==` also works on bools, lists, structs, and class instances (identity, or `__eq__`). Both sides must have the same type. Optionals can't be compared, not even with `none`: use `match`.
- **Subtypes:** an instance of a class can be used where its base class or one of its interfaces is expected, a `T` where a `T?` is expected, and a `list[T]` where a `view[T]` is expected.

`alderc --dump-types file.adr` prints what the compiler inferred for every variable.

> **Design note.** Python's "first assignment declares" keeps code short. A static type checker plus the unused-variable warning catches the classic Python typo bug at compile time.

## Unmodifiable values and constants

Alder has two keywords for values that don't change:

| | `final` | `const` |
|---|---|---|
| Value known | at **runtime** (can come from input, files, calls) | at **compile time** |
| Name can be reassigned | no | no |
| Object can be modified | **no, deeply**: no `.append`, no `x[i] = …`, no field writes, all the way down | no |
| Lives in | normal memory | the binary itself (read-only data) |
| Usable in types, `match` cases, sizes | no | **yes** |

### `final`: unmodifiable values

*(checks implemented, §4–5; freezing available now, §8)*

```python
final words = read_lines("dict.txt")   # computed at runtime, then frozen
words.append("x")        # error: `words` is final and can't be modified
words[0] = "y"            # error: `words` is final and can't be modified
words = []                # error: `words` can't be reassigned

final p = Point(1, 2)
p.x = 5                   # error: fields of a final object can't be modified
print(len(words), p.x)    # reading is always fine
```

A final value is **deeply** unmodifiable: the lists and objects it contains can't be modified through it either.

**What gets frozen.** When a final variable is initialised, its object is frozen. If nothing else refers to that object (a fresh literal, a function result, or a variable that is never used again), it is frozen in place at no cost. If something else still refers to it, the final variable gets its **own frozen copy**, so changes made through other references can never show through:

```python
nums = [1, 2, 3]
final snapshot = nums     # nums is still used below, so snapshot is a frozen copy
nums.append(4)           # fine: nums is a normal list
print(snapshot)           # [1, 2, 3]
```

**Final objects and threads.** A frozen object can never change, so threads share it **with no locking at all**. This is the fastest way to share large read-only data between threads.

### Final parameters

A function can only receive a final value through a parameter marked `final`, which promises not to modify it:

```python
fn total(final xs: list[int]) -> int:     # promises not to modify xs
    t = 0
    for x in xs:
        t = t + x
    return t

fn add_one(xs: list[int]) -> void:
    xs.append(1)

final nums = [1, 2, 3]
total(nums)               # ok
add_one(nums)             # error: `add_one` may modify `xs`, but `nums` is final
                          #  help: mark the parameter `final xs: list[int]` if add_one doesn't modify it
total([4, 5])             # ok: non-final values can always be passed to a final parameter
```

Inside the function a `final` parameter is read-only (the same checks as a final variable), but it is **not** frozen: it's a read-only view of the caller's object.

Methods work the same way through `self`. A method can be called on a final object only if it declares `final self`:

```python
class Point:
    x: int
    y: int
    fn norm2(final self) -> int:          # doesn't modify self: callable on final points
        return self.x * self.x + self.y * self.y
    fn move(self, dx: int) -> void:       # modifies self
        self.x = self.x + dx

final p = Point(3, 4)
p.norm2()                 # ok
p.move(1)                 # error: `move` may modify `self`, but `p` is final
```

Builtins and the standard library's methods follow the same rule: `len`, `print`, `str`, indexing, `index` and `count` accept final values; `.append`, `.pop`, `.sort` and `x[i] = …` don't.

**A final value stays final.** Assigning one to a new variable makes that variable read-only too (`alias = nums` can't be appended to), and so are loop variables over a final list's elements. A final value can't go anywhere it could be modified from later: it can't be stored in a field or a non-final variable, appended to a list, put in a list literal, returned, or passed to a non-`final` parameter. Use `copy(x)` to get a modifiable copy (a `copy` parameter does this for you).

### `const`: compile-time constants

```python
const MAX_USERS = 100
const GREETING = "hello"
const KB = 1024
const MB = KB * 1024                   # consts can use other consts
const PRIMES = [2, 3, 5, 7, 11]        # stored in the binary, read-only
const BITS = 32

buf: list[int{BITS}] = []              # usable in types
match code:
    case MAX_USERS:                    # usable as match patterns
        print("full")
    case _:
        print("ok")
```

A `const` must be computable at compile time. It is typed, checked and scoped like any other declaration, and it is deeply unmodifiable like `final`. A `const` heap value (string or list) lives in the binary's read-only data: it is never allocated, counted or freed. A constant can hold numbers, strings, lists, tuples, structs and optionals; not objects (they can change: use a struct, or a `final` variable), and not yet maps or sets.

### Compile-time functions

Any function **without side effects** can be called while computing a `const`. The compiler simply runs it:

```python
fn fib(n: int) -> int:
    if n < 2:
        return n
    return fib(n - 1) + fib(n - 2)

fn make_squares(n: int) -> list[int]:
    out: list[int] = []
    for i in range(n):
        out.append(i * i)
    return out

const FIB_30 = fib(30)                 # computed by the compiler; the binary just holds 832040
const SQUARES = make_squares(256)      # a lookup table built at compile time

fn main() -> int:
    print(fib(int(input())))           # the same function works at runtime too
    return 0
```

A function can run at compile time if it (and everything it calls) uses ordinary Alder (arithmetic, loops, strings, lists, classes, `match`) and does **not** do I/O (`print`, `input`), start threads, use `unsafe`/`extern`, or read globals that aren't `const`. If you try, the error explains which call broke the rule:

```
error: `FIB_30` must be computable at compile time
  note: `fib` calls `print` (line 3), which does I/O
```

Compile-time evaluation is capped (10 million steps by default; `--const-steps=N` changes it), so an accidental infinite loop gives an error instead of hanging the compiler. Anything that would panic at run time (an index out of range, a failed `assert`, `panic(...)`) is a compile error instead, and so is integer overflow, as in debug builds. Classes can be used along the way (build a result with a helper object), as long as the constant itself doesn't hold one.

### Build configuration with `-D`

Any top-level `const` of type `int`, `float`, `bool` or `string` can be overridden when compiling; the new value must fit the same type:

```python
const DEBUG = false
const MAX_THREADS = 8

fn log(msg: string) -> void:
    if DEBUG:                          # folded away at compile time when DEBUG is false
        print("[debug]", msg)
```

```
alderc app.adr -D DEBUG=true -D MAX_THREADS=32
```

An `if` on a `const` is decided at compile time, and the unused branch produces no code. Unlike C's `#ifdef`, the unused branch is still type-checked, so it can't quietly rot.

> **Design note.** `final` means "this never changes", deeply, so it's safe to share between threads without locks. `const` means "the compiler knows this", so it can appear in types and patterns and costs nothing at runtime. Together they replace C-style macros with something typed, scoped and checked. Compile-time evaluation reuses ordinary functions instead of introducing a separate `constexpr` dialect.

---

## Literals

```python
42            # int
1_000_000     # underscores between digits for readability
0xFF  0b1010  0o17   # hex, binary, octal ints
3.14          # float
1e9  2.5e-3   # floats with exponents
"hello\n"     # string (double quotes; escapes: \n \t \r \0 \" \\)
true  false   # bool
[1, 2, 3]     # list
none          # the empty optional
```

A `.` after an integer only starts a fraction when a digit follows, so `1.bits` is a member access and `nums[1:]` is a slice. Strings use double quotes only, and must close on the same line.

---

## Operators

| Kind | Operators |
|---|---|
| Arithmetic | `+ - * / %` (`/` on two ints truncates toward zero; `%` takes the dividend's sign, as in C) |
| String | `+` concatenates two strings |
| Comparison | `== != < <= > >=` |
| Logical | `and or not` (short-circuit) |
| Conditional | `a if cond else b` (only the chosen side is evaluated) |
| Membership | `x in c`, `x not in c` for maps (keys), sets, lists and strings (substrings) |
| Shifts | `<<`, `>>` (arithmetic), `>>>` (logical); shifting by a negative amount or by the type's width or more panics |
| Bitwise | `&` (and), `\|` (or), `^` (exclusive or) on two integers of the same type; `~x` flips every bit (`-x - 1`, as in Python) |
| Assignment | `=` (targets: variable, `a[i]`, `obj.field`) |
| Compound assignment | `+= -= *= /= %= <<= >>= >>>= &= \|= ^=` |
| Member | `obj.field`, `obj.method(...)`, `Class.static_member` |

Classes can define these operators for their own types with [dunder methods](#dunder-methods).

`x += v` means `x = x + v`, and likewise for the others, with two differences. The target is evaluated only once, so `xs[next()] += 1` calls `next` once. And a compound assignment never declares a variable: `total += 1` is an error unless `total` already exists. On a list, `xs += ys` appends the elements of `ys` to `xs` **in place**, as in Python, so other references to the same list see them (and it's an error through a `final` name). `xs = xs + ys` instead builds a new list. Compound assignments are statements, not expressions.

### Precedence (high to low)

| Level | Operators |
|---|---|
| 11 | call `f()`, indexing `a[i]`, views `a{i:j}`, member `a.b` |
| 10 | `not`, unary `-`, `~` |
| 9 | `*`, `/`, `%` |
| 8 | `+`, `-` |
| 7 | `<<`, `>>`, `>>>` |
| 6 | `&` |
| 5 | `^` |
| 4 | `\|` |
| 3 | `<`, `<=`, `>`, `>=`, `==`, `!=` (chainable) |
| 2 | `and` |
| 1 | `or` |
| 0 | `a if c else b` |
| — | `=` (a statement, not an operator) |

Binary operators group left to right (`a - b - c` is `(a - b) - c`). As in Python, the bitwise operators bind tighter than comparisons, so `x & mask == 0` means `(x & mask) == 0`. `not` binds as tightly as unary minus, so `not a == b` means `(not a) == b`; write `not (a == b)` (or `a != b`) to negate a comparison.

Comparisons chain as in Python: `0 <= i < len(xs)` means `0 <= i and i < len(xs)`, and each middle operand is evaluated only once. Any mix of the six comparison operators can chain (`a < b == c`); parentheses break a chain (`(a < b) < c` compares a `bool`).

**Conditional expressions** work as in Python: `label = "even" if n % 2 == 0 else "odd"`. The condition must be a `bool`, and only the side it picks is evaluated. Both sides need the same type, with the usual adjustments: a number literal takes the other side's type (`x if ok else 0`), `none` on one side makes the result optional (`xs[i] if i < len(xs) else none` is a `T?`), and a class with its base class gives the base. A conditional binds looser than every operator (`a + 1 if c else b` is `(a + 1) if c else b`) and chains to the right: `"neg" if n < 0 else "zero" if n == 0 else "pos"`.

`try` and `try?` apply to the whole expression after them; `spawn` takes a single call (`spawn f(x)`, `spawn obj.run()`).

---

## Functions

```python
fn add(x: int, y: int) -> int:
    return x + y

fn greet(name: string):          # no `-> T`: returns nothing (`-> void` may be written too)
    print("hello", name)
```

Parameter types are always written out, and so is the return type of a function that returns a value. Functions can be called before they are defined, in any order. Every path through a function with a return type must `return` a value, or compilation fails. There are no lambdas or closures.

**Default values** make trailing parameters optional:

```python
fn greet(name: string, greeting: string = "hello", times: int = 1):
    ...

greet("ann")                     # greeting "hello", times 1
greet("bo", "hey", 3)
greet("cy", times=2)             # a keyword argument: greeting stays "hello"
greet(times=2, name="dee")       # any order
```

A default is evaluated **at each call** that leaves the argument out, as if the caller had written it. So `fn f(xs: list[int] = [])` gets a fresh list every time, unlike Python's shared default. Defaults can use constants, globals and other functions, but not the function's other parameters. Only trailing parameters can have them, and `ref` parameters can't.

**Keyword arguments** (`name=value`) work as in Python, for any parameter of a function, method, generic function or constructor (struct fields included: `Point(y=2, x=1)`), and in `spawn f(...)`. They come after the positional arguments; a parameter given twice, a name the function doesn't have, or a required parameter left out is a compile error. A `ref` parameter is passed as `out=ref x`. Builtins like `print` and `len` don't take them. Arguments are evaluated in the order they're written, as in Python (`f(b=g(), a=h())` calls `g` first); defaults left out between them are evaluated after.

> **Design note.** Inference stops at function boundaries, as in Rust, Go and Swift. Signatures document the code, keep error messages local, and keep compilation fast.

### Passing arguments: value, reference, `final`, `copy`, `ref`

*(checks implemented, §5; runtime behaviour available now, §7–8)*

**Plain values** (`int`, `float`, `bool`, and sized numbers) are always passed **by value**: the function gets its own copy of the number and can never change the caller's variable. **Heap objects** (lists, class instances) are passed **by reference**: the function sees the caller's object, and changes it makes are visible to the caller, just like Python. Strings are heap objects but immutable, so it makes no difference for them.

```python
fn bump(n: int, xs: list[int]) -> void:
    n = n + 1           # changes only the local n
    xs.append(1)       # changes the caller's list

count = 0
nums: list[int] = []
bump(count, nums)
print(count, nums)      # 0 [1]
```

Three parameter modifiers change how arguments are passed:

| Parameter | Function may modify it? | Caller sees changes? | Accepts a `final` value? | Cost |
|---|---|---|---|---|
| `xs: list[int]` (default) | yes | **yes** (shared) | no | free |
| `final xs: list[int]` | no (read-only) | — | yes | free |
| `copy xs: list[int]` | yes | **no** (private copy) | yes (you get a modifiable copy) | a deep copy, or free if the argument isn't used elsewhere |
| `ref n: int`, `ref xs: list[int]` | yes, and can **replace the caller's variable** | **yes** | no | free |

```python
fn shuffled(copy xs: list[int]) -> list[int]:
    shuffle(xs)                  # changes only this function's copy
    return xs

nums = [1, 2, 3]
s = shuffled(nums)               # nums is still [1, 2, 3]
s2 = shuffled(make_list())       # the temporary isn't used elsewhere: handed over, no copy made
```

**`copy` is deep.** Everything reachable is copied (lists inside lists, objects inside objects), so the function can never affect anything the caller can see. Shared and circular structure is preserved, as with Python's `copy.deepcopy`: if two slots point at the same object, the copies point at the same copied object. A class can customise how it's copied with [`__copy__`](#dunder-methods).

**It's free when it can be.** If the argument isn't used anywhere else afterwards (a literal, a function result, or a variable the caller never uses again), the object is handed over instead of copied.

`copy` on a plain-value parameter (`copy n: int`) is pointless, so the compiler warns about it.

The same keyword works as an expression to copy something explicitly:

```python
backup = copy(nums)              # deep copy
```

#### `ref`: change the caller's variable

A `ref` parameter refers to the caller's **variable** itself, so the function can change it. This works for any type, including plain values. The caller also writes `ref`, so it's visible wherever a variable can change:

```python
fn bump(ref n: int) -> void:
    n = n + 1                    # changes the caller's variable

fn swap(ref a: int, ref b: int) -> void:
    t = a
    a = b
    b = t

count = 0
bump(ref count)                  # count is now 1
x = 1
y = 2
swap(ref x, ref y)               # x = 2, y = 1
bump(count)                      # error: `n` is a `ref` parameter; write `bump(ref count)`
```

For heap types, `ref` lets the function **replace** the caller's object, not just modify it:

```python
fn reset(ref xs: list[int]) -> void:
    xs = []                      # the caller's variable now holds a new, empty list

fn clear_contents(xs: list[int]) -> void:
    xs = []                      # without ref: only rebinds the local name; the caller is unaffected
```

Rules:
- The argument must be a place you could assign to: a variable, a field (`ref p.x`), or a list element (`ref nums[i]`). It can't be a literal, a temporary, or a `final`/`const` value.
- Fields and list elements are passed by **write-back**: the value is read in, and stored back when the function returns. A function that appends to the same list can never leave the `ref` dangling.
- A variable can't be passed as `ref` twice in one call (`swap(ref x, ref x)`), or as `ref` and as another argument in the same call. This rules out confusing aliasing.
- A `ref` parameter can't escape: it's only valid during the call. Storing or returning it stores or returns its current *value*, never the reference, and a spawned call can't take `ref` arguments (the thread could outlive the variable).
- `ref` can't be combined with `final` or `copy`.

> **Design note.** Python-style references are the default because they're cheap and familiar. `final`, `copy` and `ref` say in the *signature* what a function does with its argument: read it only, take its own copy, or change the caller's variable. In Python this information lives only in docstrings. `ref` is also required at the call site (like C#'s `ref`, or Swift's `&`), so you can see where a variable may change without opening the function. Write-back for fields and elements follows Swift's `inout`, which keeps `ref` memory-safe.

---

## Control flow

```python
if x > 0:
    print("positive")
elif x == 0:
    print("zero")
else:
    print("negative")

while i < 10:
    i = i + 1

for n in nums:               # the loop variable's type is inferred
    print(n)

for (i: int) in range(5):    # or written explicitly
    print(i)

for (i: int, v: int) in pairs:   # several bindings unpack a tuple (see Tuples)
    print(i)
```

Conditions must be `bool`. There is no implicit truthiness, so write `len(xs) > 0`, not `xs`. `break` and `continue` work in `while` and `for`.

`pass` is a statement that does nothing. Use it where a block is required but there's nothing to do:

```python
if ready:
    pass                     # TODO
else:
    wait()

class Empty:
    pass
```

---

## `match`

*(available now, §6–7; optionals §11)*

`match` picks a branch by value. The compiler checks that it is **exhaustive**: every possible value must be handled.

```python
match code:
    case 0:
        print("ok")
    case 1:
        print("warning")
    case _:                  # wildcard: required here, since ints have more values
        print("error")

match answer:
    case true:
        print("yes")
    case false:              # true + false covers every bool, so no `_` needed
        print("no")
```

`match` works on `int`, `string`, `bool`, [optionals](#optionals) and class instances.

Each `case` is a literal of the subject's type, a `const` (`case LIMIT:`), `_`, or a new name that binds the value. Handling the same value twice is an error, and a case after `_` (or after a binding, which also matches everything) is never reached, so the compiler warns about it. `float` can't be matched; use `if`/`elif`.

On a class instance, a case names a class: `case Circle as c:` matches a `Circle` (or a subclass of it) and names it `c` as a `Circle`; `case Circle:` just tests. Cases are tried in order. The classes must be the subject's class or its subclasses, and since new subclasses can always be added, such a match needs `case _:` (or a case for the subject's own class) to be exhaustive. The exception is an [`except e:`](#handling-errors) variable, whose possible errors the compiler knows.

---

## Lists: indexing and slicing

```python
nums = [10, 20, 30, 40, 50]
first = nums[0]
nums[1] = 99            # an out-of-range index panics, printing the index and source line
last = nums[-1]         # negative indices count from the end

a = nums[1:3]           # [20, 30]   — a slice is a new list (a copy)
b = nums[:2]            # [10, 20]
c = nums[2:]            # [30, 40, 50]
d = nums[-2:]           # [40, 50]
```

### Slice views

*(available now, §7)*

A slice with `[]` makes a **copy**, as in Python. A slice with `{}` makes a **view**: a window onto the original list, with no copying and no allocation:

```python
nums = [10, 20, 30, 40, 50]
v = nums{1:3}           # view[int] onto [20, 30]; nothing is copied
v[0] = 99               # writes through: nums is now [10, 99, 30, 40, 50]
print(len(v))           # 2
tail = nums{-2:}        # the same bounds rules as [] slices
all = nums{:}           # the whole list
inner = v{1:}           # a view of a view
owned = copy(v)         # turn a view into a new list
for x in v:             # loop over it like a list
    print(x)
```

A function taking `view[T]` accepts both lists and views, so an algorithm can be written once and work on whole lists or parts of them with no copies:

```python
fn sum(xs: view[int]) -> int:
    t = 0
    for x in xs:
        t = t + x
    return t

sum(nums)               # a whole list
sum(nums{2:})           # part of it, without copying
```

Merge sort without copying halves:

```python
fn sort(l: view[int]) -> list[int]:
    if len(l) <= 1:
        return copy(l)
    mid = len(l) / 2
    return merge(sort(l{:mid}), sort(l{mid:}))
```

- A view keeps its list alive (it holds a reference), so it can never dangle.
- Every access checks against both the view's bounds and the list's current length, so if the list shrinks after the view is made, you get a panic, never garbage.
- A view of a `final` list is read-only.
- Cost: a view is three words (list, start, length), copied like an `int`.

> **Design note.** `[]` keeps Python's "slices are copies" behaviour. `{}` gives C++20 `std::span`-style views for when copies matter, with one character of difference and no lifetime rules to learn.

---

## Maps and sets

*(available now, §8b; `get(k)` §11)*

```python
ages: map[string, int] = {"ann": 31, "bo": 27}   # a hash table
ages["cy"] = 40                  # add, or replace the value
print(ages["ann"])               # 31; a missing key panics
if "dee" in ages:                # membership
    print(ages["dee"])
n = ages.get("dee", 0)           # a default instead of a panic
maybe = ages.get("dee")          # int?: `none` when missing
old = ages.pop("bo")             # remove and return the value (panics if missing)
for name in ages:                # keys
    print(name)
for name, age in ages.items():   # keys and values
    print(name, age)
print(len(ages), ages)           # 2 {'ann': 31, 'cy': 40}

seen: set[int] = {3, 1, 2}
seen.add(5)
seen.remove(1)                   # panics if missing; .discard(x) doesn't
print(2 in seen, len(seen))      # true 3
both = seen.intersection(other)  # also .union(...) and .difference(...): new sets
empty = set[int]()               # `{}` is an empty map, so an empty set is written like this
```

**Ordered and unordered.** A modifier in braces, like the size modifier `int{32}`, picks the data structure:

| Type | Structure | Lookup, insert, remove | Iteration order |
|---|---|---|---|
| `map[K, V]`, `set[T]` (the default; same as `{unordered}`) | hash table | O(1) on average | not specified: don't rely on it |
| `map{ordered}[K, V]`, `set{ordered}[T]` | B-tree, sorted by key | O(log n) | ascending key order |

```python
scores: map{ordered}[string, int] = {"bo": 2, "ann": 9}
for name in scores:              # ann, bo: always sorted
    print(name)
print(scores.first(), scores.last())     # smallest and largest key (panic if empty)
for name in scores.range("a", "b"):      # a new list of the keys from "a" up to, not including, "b"
    print(name)
```

`first`, `last` and `range` exist only on ordered maps and sets. A literal takes the kind from where it goes: `{1, 2}` assigned to a `set{ordered}[int]` builds an ordered set.

- **Keys** must be hashable for unordered maps and sets (numbers, `bool`, strings, and later structs and tuples made of them), and orderable with `<` for ordered ones (numbers and strings). Lists can't be keys, because a list can change after it has been stored.
- **Elements are stored inline** and type-specialised, like list elements: a `map[int, float]` holds plain ints and floats, with no boxing.
- **Changing a map or set while looping over it** panics at the next step of the loop, rather than giving unpredictable results.
- `==` compares contents, also between an ordered and an unordered map of the same key and value types. Maps print like Python's dicts and sets like Python's sets (an empty set prints as `set()`).
- **Missing keys panic** with the key in the message: `m[k]`, `m.pop(k)` and `s.remove(x)` (Python raises `KeyError`); so do `first()` and `last()` on an empty map or set.
- `m[k] += v` looks `k` up, evaluates `v`, then stores with a second lookup, as Python does, so `v` may safely change the map.
- `final` works as for lists: a final map or set is deeply unmodifiable.
- `m.keys()` and `m.values()` return new lists. `m.items()` returns a new `list[(K, V)]` of tuples; looping over it directly (`for k, v in m.items():`) walks the map in place without building the list.

> **Design note.** Python's `dict` keeps insertion order and C++ offers both `std::map` (sorted) and `std::unordered_map`. Alder defaults to the fast hash table, and one modifier switches to a sorted B-tree when order matters, with range queries that a hash table can't offer.

---

## Classes

*(available now)*

Classes are modelled on Python, with two differences: fields are declared with types, and there is single inheritance plus interfaces.

```python
class Animal:
    name: string                    # field (must be set by __init__ or have a default)
    legs: int = 4                   # field with a default
    static count: int = 0           # class-level (static) field, shared by all instances

    fn __init__(self, name: string) -> void:
        self.name = name
        Animal.count = Animal.count + 1

    fn speak(self) -> string:
        return self.name + " makes a sound"

    static fn make_default() -> Animal:
        return Animal("nobody")

fn main() -> int:
    a = Animal("generic")           # construct: allocates, sets defaults, calls __init__
    print(a.speak())
    print(Animal.count)             # 1
    b = Animal.make_default()
    return 0
```

- `self` is written explicitly as the first parameter of every instance method, as in Python.
- Every field must be **definitely assigned** by the end of `__init__` unless it has a default, on every path (an early `return` too). Until then `self` may only be assigned to: reading a field before it's set, calling a method on `self` or passing `self` somewhere is a compile error, so no code ever sees a half-built object.
- A class without an `__init__` needs a default for every field, and is created with no arguments (or with its base class's `__init__` arguments). Defaults are evaluated for **each new object**, so `items: list[int] = []` gives every object its own list (unlike a Python class attribute).
- `static` marks class-level fields and methods. Use them through the class name: `Animal.count`, `Animal.make_default()`. A static field needs a default; it's set before `main` runs.
- `print(x)` uses `__str__`, or shows `<Animal object>` without one.
- Objects are reference counted like lists. Objects that refer to each other in a cycle are freed by the [cycle collector](#cycles-and-the-cycle-collector).

### Inheritance

```python
class Dog(Animal):                  # (Base): at most one base class
    fn __init__(self, name: string) -> void:
        super().__init__(name)
        self.legs = 4

    fn speak(self) -> string:       # override: exactly the base signature, `self` mode included
        return self.name + " barks"

fn introduce(a: Animal) -> void:
    print(a.speak())                # calls Dog.speak for a Dog (every method is virtual)

fn main() -> int:
    introduce(Dog("rex"))           # a Dog can be used wherever an Animal is expected
    return 0
```

- If the base class has an `__init__`, a subclass's `__init__` must call `super().__init__(...)` before using the base class's fields. `super().method(...)` calls the base class's version of any method.
- Every method can be overridden, but a call only looks the method up at run time when some subclass actually overrides it: the compiler sees the whole program, so most calls are direct and can be inlined.

### Abstract classes

*(available now)*

An `abstract class` is a base class that is never created itself. Besides fields and ordinary methods, which its subclasses share, it can leave methods without a body, written as a signature like an interface's, for each subclass to implement:

```python
abstract class Shape:
    name: string

    fn __init__(self, name: string) -> void:
        self.name = name

    fn area(self) -> float                 # no body: every subclass provides one

    fn describe(self) -> string:           # an ordinary method can call it
        return self.name + " of area " + str(self.area())

class Circle(Shape):
    r: float

    fn __init__(self, r: float) -> void:
        super().__init__("circle")
        self.r = r

    fn area(self) -> float:
        return 3.14159 * self.r * self.r

fn main() -> int:
    shapes: list[Shape] = [Circle(1.0), Circle(2.0)]
    for s in shapes:
        print(s.describe())
    return 0
```

- `Shape(...)` is a compile error; create one of its subclasses. An abstract class can still have an `__init__`, which subclasses call with `super().__init__(...)`, and it can be used as a type like any class.
- A class that can be created must implement every method its abstract base classes left without a body, with the same signature, as for any override. If it doesn't, the error is at the class and names what's missing. A subclass that leaves some of them is declared `abstract class` too.
- An abstract class can list interfaces in `{}` and implement only some of their methods; the rest are left to its subclasses, as if written without a body, so its own methods can already call them. Where the interface uses `Self`, it means the abstract class.
- `super().m()` needs a base class with a body for `m`. `__init__` and `static` methods always need a body (they aren't called on a subclass's object), and structs can't be abstract (nothing inherits from them).

> **Design note.** An interface says what a type can do and holds only signatures; an abstract class is a partly built class that its subclasses finish, so it also has fields, an `__init__` and code of its own. A class has at most one base class, abstract or not, and any number of interfaces.

### Dunder methods

Define these to plug your class into the language:

| Method | Used by |
|---|---|
| `__init__(self, …)` | `ClassName(…)` |
| `__str__(self) -> string` | `print(x)`, `str(x)` |
| `__eq__(self, other: ClassName) -> bool` | `==`, and `!=` as its negation (default: identity, as in Python) |
| `__lt__`, `__le__`, `__gt__`, `__ge__` | `<`, `<=`, `>`, `>=` |
| `__add__`, `__sub__`, `__mul__`, `__div__`, `__mod__` | `+`, `-`, `*`, `/`, `%`, and `+=` and friends, which make a new object |
| `__neg__(self)` | unary `-` |
| `__getitem__(self, i)`, `__setitem__(self, i, v)` | `x[i]`, `x[i] = v` |
| `__len__(self) -> int` | `len(x)` |
| `__copy__(final self) -> ClassName` | `copy(x)` and `copy` parameters, also for objects inside copied lists and maps (default: deep copy of every field, keeping shared objects shared) |
| `__del__(self)` | runs when the object is freed (see below) |

```python
class Vec:
    x: float
    y: float
    fn __init__(self, x: float, y: float) -> void:
        self.x = x
        self.y = y
    fn __add__(self, o: Vec) -> Vec:
        return Vec(self.x + o.x, self.y + o.y)
    fn __str__(self) -> string:
        return "(" + str(self.x) + ", " + str(self.y) + ")"

print(Vec(1.0, 2.0) + Vec(3.0, 4.0))     # (4.0, 6.0)
```

**`__del__`** runs when an object is freed, so a class can let go of what reference counting doesn't manage: raw memory, a file descriptor, a handle from C.

```python
class Buffer:
    data: ptr[uint{8}]

    unsafe fn __init__(self, n: int):
        self.data = alloc[uint{8}](n)

    unsafe fn __del__(self):
        del self.data

    fn __copy__(final self) -> Buffer:
        panic("a Buffer can't be copied")
```

- It runs as soon as the last reference goes, as everything else is freed: at the end of a scope, when a list drops the object, when a `region:` block ends. An object in a cycle is freed by the cycle collector, which runs every `__del__` in the cycle before breaking it, so each sees the others whole. When the program ends, what's still alive is freed, so every `__del__` runs (except for what a running daemon thread holds).
- It runs before the object's fields are released, so they can be used. A subclass's `__del__` runs first, then its base class's, without being called (like C++ destructors, not Python's).
- It takes only `self`, returns nothing, can't raise, and can't be called. A struct can't have one, since a struct is copied freely.
- It can't keep the object alive: storing `self` (or, in a cycle being freed, another part of the cycle) where it's still used panics.
- A class with a `ptr` field and a `__del__` must define `__copy__`, since a copied pointer would be freed twice.
- A shared object (one other threads could see) is freed a little after its last reference goes, once no thread can still be reading it, and its `__del__` runs on whichever thread frees it.

> **Design note.** Single inheritance plus interfaces (the Java/C#/Swift model) avoids Python's multiple-inheritance diamonds. It gives a simple, fast object layout (base fields first, so an upcast costs nothing) while still letting a class be "many things".

---

## Interfaces

*(available now, §10)*

An interface is a set of method signatures. A class lists the interfaces it implements in **curly braces**, after its optional base class:

```python
interface Shape:
    fn area(self) -> float
    fn describe(self) -> string

interface Printable:
    fn __str__(self) -> string

class Circle{Shape}:                         # no base class, one interface
    r: float
    fn __init__(self, r: float) -> void:
        self.r = r
    fn area(self) -> float:
        return 3.14159 * self.r * self.r
    fn describe(self) -> string:
        return "circle"

class Square(Polygon){Shape, Printable}:     # base class AND interfaces
    ...

fn total_area(shapes: list[Shape]) -> float:
    t = 0.0
    for s in shapes:
        t = t + s.area()
    return t

fn main() -> int:
    shapes: list[Shape] = [Circle(1.0), Circle(2.0)]
    print(total_area(shapes))
    return 0
```

- **Conformance is explicit and checked at the class definition.** If `Circle{Shape}` is missing `describe`, or has the wrong signature, the error points at the class, not at some distant call.
- Interfaces contain signatures only, no bodies and no fields. For shared fields and code, use an [abstract class](#abstract-classes) as the base class.
- A method the interface declares with `final self` must be `final self` in the class too, since callers holding a `final` value rely on it.
- `==` on two interface values compares identity. `print` shows the object as its own class would.
- The full header is `class Name[T](Base){I1, I2}:`: generic parameters in `[]` (see [Generics](#generics)), the base class in `()`, interfaces in `{}`. Every part is optional, but they always come in that order: `class A:`, `class A(Base):`, `class A{I}:`, `class A(Base){I1, I2}:`, `class Stack[T]{Printable}:`.

> **Design note.** `[…]` for "generic over", `(…)` for "is a" (extends) and `{…}` for "can do" (implements) keeps the three ideas visually distinct, and `[T]` matches Python 3.12's generic syntax. Under the hood, an interface value is a pair (object, method table), so calling through an interface is a single indirect call with no lookup.

---

## Structs

A `struct` is a **value type**: like an `int`, it's stored directly in variables, fields and lists, and copied on assignment. There's no header, no reference count and no heap allocation. Use structs for small data such as points, colours, ranges and records, where C++ would use a plain `struct`.

```python
from math import sqrt

struct Vec3{Printable}:                  # structs can implement interfaces (in {})
    x: float
    y: float
    z: float

    fn length(self) -> float:            # self is read-only in struct methods
        return sqrt(self.x * self.x + self.y * self.y + self.z * self.z)

    fn scale(ref self, k: float) -> void:    # `ref self` to modify in place
        self.x = self.x * k
        self.y = self.y * k
        self.z = self.z * k

    fn __str__(self) -> string:
        return "(" + str(self.x) + ", " + str(self.y) + ", " + str(self.z) + ")"

fn main() -> int:
    a = Vec3(1.0, 2.0, 3.0)              # without __init__, a struct gets a constructor taking its fields in order
    b = a                                # b is a COPY
    b.scale(2.0)
    print(a, b)                          # (1.0, 2.0, 3.0) (2.0, 4.0, 6.0)

    pts: list[Vec3] = [a, b]             # stored inline: one contiguous block, like std::vector<Vec3>
    pts[0].x = 9.0                       # changes the element in the list
    for p in pts:                        # p is a copy of each element
        print(p.length())
    for ref p in pts:                    # `ref` loop variable: change elements in place
        p.scale(0.5)
    return 0
```

| | `class` | `struct` |
|---|---|---|
| Stored | on the heap; variables hold references | inline (in the variable, field or list) |
| Assignment and passing | shares the object | copies the value |
| Memory management | reference counted | none needed |
| Inheritance | single base class | none |
| Interfaces | yes | yes (the value is copied into a heap box when used as an interface value; generics avoid that) |
| `==` default | identity | field by field |
| `self` in methods | modifiable | read-only; `ref self` to modify |

- Fields can be any type. A struct field that holds a list shares that list when the struct is copied, exactly like copying a variable that holds a list.
- A struct can't contain itself (it would be infinitely large); use a class for linked structures.
- Large structs are passed by a hidden reference when the function doesn't modify them, so passing a big struct doesn't copy it.
- Spawned threads get copies of struct arguments, so structs are never shared and never locked.

> **Design note.** Structs close the biggest performance gap with C++: data stored contiguously in memory with no per-object overhead, which is also what makes loops vectorisable. Classes keep Python's reference semantics for everything else.

---

## Tuples

A tuple groups a fixed number of values, possibly of different types, without declaring a struct. It's written with parentheses and commas, and its type is written the same way:

```python
fn divmod(a: int, b: int) -> (int, int):     # returns two values
    q = a / b
    return q, a - q * b                       # parentheses are optional after `return`

q, r = divmod(17, 5)                          # unpacking: declares q and r
a, b = b, a + b                               # the whole right side is evaluated first, so this swaps
p = (3, "three")                              # (int, string), inferred
print(p[0], p[1], p)                          # 3 three (3, 'three')

people: list[(string, int)] = [("ann", 31), ("bo", 27)]
for name, age in people:                      # loop bindings unpack each tuple
    print(name, age)
for i, v in enumerate(xs):                    # enumerate gives (index, element) pairs
    print(i, v)
for (i: int, v: float) in pairs:              # the typed form of the same unpacking
    print(i, v)
for pair in enumerate(xs):                    # one name gets the whole (int, T) tuple
    print(pair)
```

A tuple is an **anonymous struct** with numbered fields: a plain value, stored inline with no heap allocation and copied on assignment. Returning `(int, int)` costs the same as returning two ints in registers, and a `list[(int, float)]` is one contiguous block. Copying a tuple that holds a list or string copies the reference, not the object, just like a struct field.

- **Immutable.** Elements can't be assigned (`p[0] = 5` is an error), and neither can a struct element's fields (`p[0].x = 5`); build a new tuple instead. A list or object element can still be changed through its reference (`p[1].append(4)`), as in Python. Since tuples are copied values, nothing else could see the change anyway, so allowing it would only be confusing.
- **Constant indexes only.** `p[0]` and `p[1]` work, as does `p[-1]`. `p[i]` with a variable `i` is an error, because the elements can have different types. Unpack instead, or use a list.
- **Exact unpacking.** `a, b = (1, 2, 3)` is a compile error, since the length is part of the type. Use `_` for values you don't need: `q, _ = divmod(17, 5)`.
- **Unpacking declares or assigns** each name by the usual rules (see [Variables](#variables-and-type-inference)). Each name gets the element's value. A list, string or object element is shared, not copied, just as with `=`, so `ys, n = (xs, 5)` makes `ys` the same list as `xs`. There's no `ref` unpacking, because tuple elements can't be modified anyway. Large struct elements aren't physically copied when neither the tuple nor the new name is changed afterwards; the compiler reads them in place *(planned, §23)*.
- **`_` is the wildcard:** it matches one element and throws it away, so it's never declared or read and can appear several times (`_, y, _ = point3`).
- **`final` applies to every name** when it starts the unpacking: `final a, _ = pair` declares `a` as final and discards the second element. As with `final x = v`, each name must be new. To make only some names final, or to write types, use the parenthesised form: `(final a: int, b: int) = pair`.

```python
final q, _ = divmod(17, 5)     # q is final; the remainder is discarded
q = 4                          # error: `q` is final and can't be reassigned
final lo, hi = bounds(xs)      # both final
(final key: string, count: int) = entry   # only key is final
```
- **Comparisons** work element by element, as in Python: `(1, "b") < (1, "c")`, and `==` compares each element.
- **Two or more elements.** `(x)` is just `x` in parentheses, and there's no `(x,)` or `()`; use the value itself, or `void`.
- **Printing** uses Python's form: `(3, 'three')`, with strings quoted.

Use a struct when the values have meaning worth naming (`Point(x, y)` rather than `(float, float)`), and when the data has methods or is used in many places.

> **Design note.** Tuples cover multiple return values, swaps and `enumerate` without heap allocation. They're immutable and index-only-by-constant so the type checker always knows each element's type, and the code compiles to the same LLVM struct as an equivalent `struct`.

---

## Generics

Functions, classes, structs and interfaces can take **type parameters** in `[]` (Python 3.12 syntax). Each concrete type gets its own compiled copy (like C++ templates), so generic code runs exactly as fast as hand-written code for each type.

```python
fn max[T: Comparable](a: T, b: T) -> T:
    if a < b:
        return b
    return a

class Stack[T]{Printable}:
    items: list[T]
    fn __init__(self) -> void:
        self.items = []
    fn push(self, x: T) -> void:
        self.items.append(x)
    fn pop(self) -> T raises EmptyError:
        if len(self.items) == 0:
            raise EmptyError("pop from empty stack")
        return self.items.pop()
    fn __str__(self) -> string:
        return "Stack" + str(self.items)

struct Pair[A, B]:
    first: A
    second: B

fn main() -> int raises EmptyError:
    print(max(3, 7))                     # T inferred as int
    print(max("apple", "pear"))          # T inferred as string
    s = Stack[int]()                     # explicit type argument
    s.push(1)
    p = Pair("age", 42)                  # Pair[string, int], inferred
    top = try s.pop()
    return 0
```

- **Constraints** are interfaces: `T: Comparable`; for several, `T: Comparable + Printable`. Inside the function you can only use what the constraints provide, so generic code is **checked once, when it's defined**, with clear errors, unlike C++ templates.
- Std provides the common constraints, and the built-in types implement them:

  | Interface | Provides | Built-in types that implement it |
  |---|---|---|
  | `Equatable` | `==`, `!=` | int, float, bool, string, structs |
  | `Comparable` | `<`, `<=`, `>`, `>=` (and `==`) | int, float, string |
  | `Hashable` | `__hash__` | int, bool, string |
  | `Printable` | `__str__` | all built-in types |
  | `Number` | `+ - * /` | int, float, sized numbers |

- In an interface, `Self` means "the type implementing this interface": `interface Comparable: fn __lt__(self, other: Self) -> bool`. An interface that uses `Self` can only be a constraint, not the type of a value, because a value of it wouldn't say which type `Self` is.
- **A class satisfies a constraint** if it lists the interface in `{}`, or simply has its methods with matching signatures: `Money` with `__lt__`, `__le__`, `__gt__`, `__ge__` and `__eq__` is `Comparable` without saying so. Your own `interface Printable` replaces the std one of that name.
- **Type arguments are inferred** from the arguments: named values decide first, then literals adapt, so `max(x, 0)` with `x: int{8}` uses `int{8}`. A struct's are inferred from its fields (`Pair("age", 42)`), a class's from its `__init__`. Write them out when nothing says (`make[int]()`), or to choose (`max[float](1, 2.5)`).
- **Generic code assumes the worst about `T`**: since `T` could be a list or an object, the `final` rules treat it like one. A struct method returning its own fields in a new value writes `Pair(copy(self.second), copy(self.first))`; for numbers and strings, `copy` costs nothing.
- **Generic methods** (`fn map[U](self, ...)`) are called directly, never through the vtable, so they can't be overridden, and can't be called through an interface value. Interfaces can be generic too: `class Box{Container[int]}`, `class Cell[T]{Container[T]}`.
- **Each list of type arguments is compiled once**, as ordinary code (`max[int]`, `Stack[string]`). Generic code that keeps needing larger copies of itself (`f[list[T]]` inside `f[T]`) is a compile error.
- `list[T]`, `view[T]`, `channel[T]` and `thread[T]` are ordinary generic types from std.
- Not yet: constraints with type arguments (`T: Container[int]`), and explicit type arguments on a method call (`s.map[int](...)`; let them be inferred).

> **Design note.** Without generics, reusable containers would have to go through interfaces, meaning a dynamic call per operation and boxed values. Generating a copy per type gives C++ template speed; checking against interface constraints gives Rust/Swift-quality error messages.

---

## Optionals

*(available now, §11)*

`T?` is either a `T` or `none`. It's the only way to express "maybe nothing"; ordinary types can never be `none`.

```python
class Node:
    value: int
    next: Node?
    fn __init__(self, value: int, next: Node?) -> void:
        self.value = value
        self.next = next

fn length(n: Node?) -> int:
    match n:
        case none:
            return 0
        case node:                       # node: Node, guaranteed not none
            return 1 + length(node.next)

fn main() -> int:
    lst = Node(1, Node(2, Node(3, none)))
    print(length(lst))                   # 3
    return 0
```

An optional **must be opened with `match`** (OCaml-style). Using `n.value` directly on a `Node?` is a compile error that points you to `match`, and the `match` must handle both `none` and the value. `case _:` covers whatever the cases before it didn't.

- A `T` (or `none`) is accepted wherever a `T?` is expected, and a `Dog?` wherever an `Animal?` or a `Named?` (an interface `Dog` implements) is.
- `print` shows `none`. Optionals can't be compared with `==`; but lists and maps holding them can, and there `none` equals only `none`.
- `copy` of a `T?` copies the value if there is one; `copy` of a `view[T]?` gives a `list[T]?`.

> **Design note.** Null-pointer crashes become compile errors. Heap optionals cost nothing extra (`none` is a null pointer underneath); `int?` adds a single flag.

---

## Errors

*(panics from `panic`, `assert`, division and modulo by zero, bad shifts and a zero `range` step, out-of-range indexes, `pop` on an empty list, missing map keys and changing a map during a loop available now, §6–8b; errors (`raise`, `try`) §12; integer overflow at `-O0` §17; stack traces with `-g` §24)*

Alder separates two kinds of errors:

| | **Panics**: bugs | **Errors**: expected failures |
|---|---|---|
| Examples | index out of range, integer overflow, division by zero, failed `assert`, `panic(…)` | bad input, missing file, network failure |
| Can be caught? | **never** | yes, and the compiler makes sure they are |
| Effect | prints the message and a stack trace, then stops the **whole program** | passed back to the caller until something handles it |

### Panics

```python
assert len(xs) > 0, "xs must not be empty"
if state == BROKEN:
    panic("unreachable state")
nums[10]                  # out of range → panic
```

```
panic: index 10 out of range for list of length 3
  at main (app.adr:12)
```

A panic means the program has a bug, so nothing can catch it, not even a thread boundary. A panic in any thread stops the whole program. Output printed before the panic is flushed first, the message goes to stderr, and the exit code is 101. The trace shows where the panic happened; a program built with `-g` shows the whole stack *(available now, §24)*:

```
panic: index 10 out of range for list of length 3
  at lookup (app.adr:12)
  called from total (app.adr:20)
  called from main (app.adr:31)
```

The frames come from the program's debug information, read by the system's symboliser when the panic happens (`atos` on macOS, `addr2line` on Linux); without one, only the first line is shown. In a thread the stack ends at the function `spawn` started.

### Raising errors

A function that can fail lists the errors it can raise in its signature, after the return type:

```python
class PortError(Error):                 # error types extend the std `Error` class
    pass

fn parse_port(s: string) -> int raises ValueError, PortError:
    n = try int(s)                      # int(string) raises ValueError on bad input
    if n < 1 or n > 65535:
        raise PortError("port out of range: " + str(n))
    return n
```

- `Error` (from std) has a `message: string` field, set by `Error(message)`, and a `__str__` that returns it. Make your own error types by extending it or one of its subclasses (`ValueError` and `IOError` are two).
- Listing a base class covers its subclasses: `raises Error` covers everything.
- **Checked by the compiler:** a function may only raise (or let through) errors its `raises` list covers. Calling a raising function without handling the error is a compile error that says which error is unhandled.

### Handling errors

There are four ways to handle a call that can fail.

**1. `try` passes the error on** to your own caller. Your function must list that error in its own `raises`:

```python
fn load_config(path: string) -> Config raises IOError, ValueError, PortError:
    text = try read_file(path)
    port = try parse_port(text)
    return Config(port)
```

One `try` covers the whole expression: `total = try parse_port(a) + parse_port(b)`.

**2. `try` / `except` / `finally` blocks catch errors**, as in Python:

```python
try:
    port = parse_port(text)             # no `try` prefix needed: the except clauses below cover it
    connect(port)
except PortError as e:
    print("bad port:", e.message)
except ValueError, IOError as e:        # several types in one clause
    print("error:", e)
finally:
    print("done")                       # always runs: success, error, return or break
```

- `except` clauses are checked in order; a clause for a base class also catches its subclasses. An `except` for an error nothing in the block can raise, or one an earlier clause already catches, is a compile error.
- **`except e:` catches every error that gets to it**, as `e`. Its type is `Error`, but the compiler knows exactly which errors it can be (what the block raises that the clauses before it don't catch), so a `match` on it must handle each of them, and nothing else:
  ```python
  try:
      connect(parse_port(text))
  except e:
      match e:                          # an error if a case is missing, or can't happen
          case PortError as p:
              print("bad port:", p.message)
          case ValueError as v:
              print("not a number:", v.message)
          case IOError as io:
              print("can't connect:", io.message)
  ```
  `raise e` passes it on as exactly those errors. `except e:` must be the last clause; it's chosen when `e` isn't the name of a type.
- Without a `try` prefix, a call inside the block must have **all** of its errors caught by the clauses. Write `try` on a call to let the errors the clauses don't catch go on to the caller.
- An error raised inside an `except` or `finally` block goes past its own `try` statement, to the handlers outside.
- Errors the clauses don't catch must be handled further out, or listed in the function's `raises`.
- `finally` runs on every exit from the block.

**3. `try?` turns failure into `none`**, giving an [optional](#optionals):

```python
port = try? parse_port(text)            # port: int?
match port:
    case none:
        print("invalid, using default")
    case p:
        connect(p)
```

For a function that returns `void`, `try?` gives a `bool` (`true` means it succeeded).

`try` or `try?` on something that can't raise gets a warning.

**4. `main` may raise.** An error that escapes `main` is printed to stderr (`error: PortError: port out of range: 0`) and the program exits with code 1:

```python
fn main() -> int raises Error:
    config = try load_config("app.cfg")
    run(config)
    return 0
```

### Errors with classes, interfaces and threads

- An overriding method, or a class method implementing an interface, may raise **the same or fewer** errors than the method it overrides, never more.
- A spawned function's errors come back from `join()`, as from a call: `result = try t.join()`, or `try:`/`except` around it, or `try?`. See [Threads](#threads-and-concurrency).
- Raising while computing a `const` at compile time is a compile error. A global's value or a field's default can't pass an error anywhere, so a raising call there needs `try?`.
- Operator methods (`__add__`, `__eq__`, `__str__`, `__len__` and the rest, but not `__init__`) can't raise: they run where no `try` could mark them.

### What it costs

An error is returned like a second return value: one branch after each raising call, with no unwinding tables and no cost on the success path beyond that branch. Objects are cleaned up on the error path by the same mechanism that handles `return`.

> **Design note.** The syntax is Python's (`raise`, `try`/`except`/`finally`), but errors are **checked** like Swift's: a signature says what can fail, a `try` marks where, and the compiler makes sure nothing is forgotten. Python's most common surprise, an exception nobody knew a call could raise, becomes a compile error. Bugs are kept separate as uncatchable panics, so they can't be swallowed by a broad `except`.

---

## Modules and imports

A program can be split into files, each a **module**. `import` makes another module's names available:

```python
import geometry                     # geometry.adr: its names as `geometry.name`
import shapes.circle                # shapes/circle.adr: `shapes.circle.Circle`
import shapes.circle as c           # ...or under a shorter name: `c.Circle`
from geometry import Point, distance as dist   # names used directly
from geometry import (Point, Shape,            # a long list can be in parentheses
                      distance)

fn main() -> void:
    p = Point(3, 4)
    print(geometry.distance(p, geometry.ORIGIN), dist(p, Point(0, 0)))
    k: c.Circle = c.Circle(2.0)
```

- **Where modules come from.** `import a.b` reads `a/b.adr`, looked for next to the importing file, then in the program's own folder (the main file's), then in the standard library (`import math`). A file of your own with a standard library module's name hides it. The standard library is built into `alderc`, so it needs no files beside it; `--std-dir=DIR` uses the `.adr` files in `DIR` in place of the built-in ones.
- **Imports go at the top** of a file, before anything else, one module per `import` line. `from m import *` isn't supported: list the names you use.
- **Private names.** A top-level name starting with `_` is private to its module: other modules can't import it or use it as `m._name`.
- **A module's name is taken.** In a file that does `import geometry`, nothing else can be called `geometry`, and a module isn't a value (`x = geometry` is an error).
- **Each module is loaded once**, however many files import it, and modules may import each other in a cycle. Their globals are initialised before the code that imports them runs (in a cycle, in the order they were first imported).
- **One program.** All modules are compiled together, so calling into another module costs the same as calling a function in your own file: it can be inlined. Only the main file's `main` starts the program.

The prelude (the builtins and `Error` classes below) is imported into every module automatically, underneath the module's own names: a file can declare its own `print`, and still reach the original as `builtins.print`. `builtins` works like an imported module in every file (so nothing else can be called `builtins`):

```python
fn print(message: string) -> void:
    builtins.print("[log] " + message)     # the builtin, not this function

class ParseError(builtins.Error):
    pass
```

## Builtins (the prelude)

These are always available with no import. *(Implemented in Alder itself from §19; see [internals](#standard-library-and-ffi-internals).)*

### I/O
```python
print("hello")          # prints its arguments, then a newline
print("x =", x)         # several arguments are separated by a space, as in Python
print()                 # blank line
line = input()          # read a line from stdin ("" at end of input)
name = input("name: ")  # with a prompt
```
`print` accepts any type: lists print as `[1, 2, 3]`, and class instances use `__str__`.

### Lists
```python
nums.append(42)         # add to the end
last = nums.pop()       # remove and return the last element (panics if empty)
first = nums.pop(0)     # remove and return the element at an index
n = len(nums)           # number of elements (also works on strings, and on classes with __len__)
```
More list methods, as in Python:
```python
xs.insert(0, 9)         # put 9 before index 0
xs.remove(9)            # remove the first 9 (panics if there's none)
i = xs.index(3)         # where the first 3 is (panics if there's none; `3 in xs` says whether)
n = xs.count(3)         # how many 3s
xs.extend(ys)           # append every element of ys
xs.reverse()            # in place
xs.sort()               # in place, smallest first; stable
ys = sorted(xs)         # a sorted copy
xs.clear()              # remove everything
```
`sort`, `sorted` need `Comparable` elements (numbers, strings, or a class with `__lt__` and the other comparisons); `remove`, `index` and `count` need `Equatable` ones. They're all written in Alder in the standard library, `append` and `pop` included (on one internal primitive that resizes a list; at `-O2` they compile to the same code a built-in would). `len` is a function, also as in Python, so it works the same on lists, strings, maps, sets and classes that define `__len__`. Maps and sets have their own methods (see [Maps and sets](#maps-and-sets)).

### Strings
```python
s = "  hello, world "
s.strip()                  # "hello, world"   (also lstrip, rstrip: whitespace)
"xxhixx".strip("x")        # "hi": any of these characters instead
s.split(",")               # ["  hello", " world "]
"a b\tc".split()           # ["a", "b", "c"]: split on runs of whitespace (also words())
"x\ny\n".lines()           # ["x", "y"]
", ".join(["a", "b"])      # "a, b"
s.find("o")                # 6, the first index; -1 if absent (also rfind)
s.find("o", 7)             # 10: the first at or after index 7
s.count("l")               # 3
s.replace("world", "you")  # "  hello, you "
s.startswith("  he")       # true (also endswith)
"Hi".upper()               # "HI" (also lower; ASCII letters)
"42".isdigit()             # true (also isalpha, isalnum, isspace)
```
These are methods of `string`, written in Alder in the standard library (`std/builtins.adr`). Strings can't be changed, so each returns a new string. Indexes count characters, not bytes. `sub in s` says whether `sub` occurs.

### Ranges
```python
for i in range(5):        # 0 1 2 3 4
for i in range(2, 5):     # 2 3 4
```
`range(start, stop, step)` counts down with a negative step (`range(10, 0, -3)` is 10 7 4 1), and a zero step panics. Assigning to the loop variable inside the body doesn't change the iteration, as in Python. `for … in range(…)` compiles to a plain counting loop and allocates nothing. `range` and `enumerate` can only be used directly in a `for` loop. Each item of `enumerate(xs)` is a tuple `(int, T)`, usually unpacked as `for i, v in enumerate(xs):`.

### Conversions
```python
s = str(42)        # anything to string (classes use __str__)
n = int(3.9)       # 3 (truncates)
f = float(10)      # 10.0
n = try int("42")  # parsing a string raises ValueError on bad input
f = try float("2.5")
ord("A")           # 65: a one-character string's code point
chr(233)           # "é": the character with this code point
```

### Math
`abs(x)`, `min(a, b)`, `max(a, b)` are builtins. `min` and `max` take two or more values of the same type (numbers or strings), or a single list.

The rest is in the `math` module (`from math import sqrt`, or `import math` and `math.sqrt(x)`): `pow(b, e)`, `sqrt(x)`, `floor(x)`, `ceil(x)`, the constants `PI`, `E` and `TAU`, `gcd`, `lcm`, `clamp`, `radians` and `degrees`. `sqrt` takes a `float`. `floor` and `ceil` take a `float` and return an `int`, as in Python. (`sqrt`, `pow`, `floor` and `ceil` are still compiled to machine instructions; living in a module costs nothing.)

### Standard library modules
| Module | What's in it |
|---|---|
| `math` | `sqrt`, `pow`, `floor`, `ceil`, `PI`, `E`, `TAU`, `gcd`, `lcm`, `clamp`, `radians`, `degrees` |
| `gc` | `gc_collect()`: run the cycle collector now |
| `perf` | `perftime("label")` for `with perftime(...):` |
| `atomic` | `load`, `store`, `swap`, `cas`, `add`, `sub` and the memory orders `RELAXED` … `SEQ_CST`, for lock-free code (`unsafe` only) |

Using one of these names without importing it is an error that says which module it's in.

### Memory and threads
`panic(msg)` and `assert cond, msg` stop the program (see [Panics](#panics)); `copy(x)` makes a deep copy (see [Passing arguments](#passing-arguments-value-reference-final-copy-ref)); `gc_collect()` (from the `gc` module) runs the cycle collector now and returns how many objects it freed; `channel[T]()` creates a thread channel (see [Threads](#threads)).

---

## Memory model

*(all available now)*

**In short:** like Python, you don't free memory. Heap objects are **reference counted** and freed the moment nothing refers to them; a **cycle collector** cleans up objects that only refer to each other. For speed or control there are two opt-in tools: `region:` blocks and `unsafe` code.

### What lives where

Plain values (`int`, `float`, `bool`) sit directly in variables. Heap objects (strings, lists, class instances) live in memory with a small header, and a variable holds a reference to one:

```
a ──► ┌──────────────────────────────┐
      │ rc = 1      (refcount)       │  ← how many references point here
      │ flags (ARENA/SHARED/FROZEN)  │
      │ type info   (layout, methods)│
      │ gc links    (cycle collector)│
      ├──────────────────────────────┤
      │ len = 3, cap = 4             │
      │ data ──► [1, 2, 3, _]        │
      └──────────────────────────────┘
```

**The rule:** every place that holds a reference (a variable, a list slot, a field, a value being returned) owns one count. When the count reaches 0, the object is freed immediately, with no pause and no background collector.

### Reference counting, step by step

```python
fn main() -> int:
    a = [1, 2, 3]
    b = a
    b.append(4)
    print(a)
    a = [9]
    return 0
```

| Line | What happens | L1 `[1,2,3]` | L2 `[9]` |
|---|---|---|---|
| `a = [1, 2, 3]` | allocate L1; `a` refers to it | rc=1 | — |
| `b = a` | `b` refers to the **same** list | rc=2 | — |
| `b.append(4)` | changes L1 in place | rc=2 | — |
| `print(a)` | prints `[1, 2, 3, 4]`, since `a` and `b` are the same list (just like Python) | rc=2 | — |
| `a = [9]` | allocate L2; `a` lets go of L1 | rc=1 | rc=1 |
| `return 0` | scope ends: `a` and `b` let go | **0 → freed** | **0 → freed** |

The compiler inserts all of this. Conceptually it emits:

```
a = new_list(1,2,3)             ; L1.rc = 1
retain(a); b = a                ; L1.rc = 2
tmp = new_list(9)               ; L2.rc = 1
old = a; a = tmp; release(old)  ; L1.rc = 1  (new value first, so `a = a` is safe)
release(a); release(b)          ; both freed
```

### Function calls are cheap: parameters are borrowed

```python
fn first_two(xs: list[int]) -> list[int]:
    return xs[:2]

fn main() -> int:
    nums = [5, 6, 7]
    f = first_two(nums)        # nums is lent to the call; its count does not change
    print(first_two(nums))     # the returned temporary is freed right after this line
    return 0
```

- **Passing an argument costs nothing.** The caller's variable keeps the object alive for the whole call, so no count changes. (When the argument is something the call itself could replace, such as a global or a list element, the caller holds a count on it for the call's duration instead.)
- **Returning hands over one count.** The new list from `xs[:2]` (rc=1) passes to `f`.
- **Storing always counts.** If a function keeps a parameter by appending it to a list or setting a field, that store adds a count. This is what makes borrowing safe.
- **`copy` parameters** take their own count on a private copy, or on the object itself when it was handed over because the caller wasn't using it any more.

### Nested objects and early exits

```python
fn make_grid() -> list[list[int]]:
    grid: list[list[int]] = []
    for i in range(3):
        row = [0, 0, 0]       # rc=1
        grid.append(row)      # rc=2 (grid holds it too)
                              # end of loop body: `row` lets go → rc=1
    return grid
```

Freeing an object lets go of everything it holds, so freeing `grid` frees its rows too.

Every exit from a scope (falling off the end, `return`, `break`) releases that scope's variables:

```python
fn find(words: list[string], target: string) -> int:
    rest = words[1:]
    for (i: int) in range(len(rest)):
        if rest[i] == target:
            return i              # `rest` is released before returning
    return -1
```

### Cycles and the cycle collector

Reference counting can't free objects that refer to each other:

```python
a = Node(1, none)
b = Node(2, a)
a.next = b          # a → b → a
```

When `a` and `b` go out of scope, each object still has rc=1 (from the other). The **cycle collector** finds and frees them, using CPython's method ("trial deletion"):

1. For each object that can hold references, copy its count: a=1, b=1.
2. Subtract references coming from *inside* that set: b→a makes a=0; a→b makes b=0.
3. Anything still above 0 is referenced from outside, so it survives, along with everything it reaches. Everything else is garbage. Here both are freed.

The collector runs automatically every so many allocations, and you can call `gc_collect()` (`from gc import gc_collect`) to run it right away (it returns how many objects it freed). Objects whose reference count reaches 0 are still freed at once; the collector only finds the ones a cycle keeps alive.

**Only types that can form a cycle take part.** The compiler works this out from the types: `Node` with a field `next: Node?` can, and so can a `list[Node]` that a `Node` holds. A class whose fields are numbers, strings or classes that can't lead back to it can't, and neither can a list of such things; those are never tracked and cost the collector nothing. Most classes are like that.

**Generations.** New objects are *young*; those that survive a collection become *old*. Collections normally look only at young objects, so a large structure built at startup isn't scanned over and over; the old ones are scanned when their number has doubled. While collections find nothing (a program making trees, not cycles), they become less frequent. Nothing in your program runs during a collection.

### `region:` blocks: objects that die together

Reference counting costs a little on every assignment, and every object is a separate `malloc` and `free`. In a hot loop that creates many short-lived objects, a `region:` block removes both costs:

```python
fn longest(words: list[string]) -> int:
    best = 0
    for w in words:
        region:
            parts = w.split("-")       # allocated in the region: no counting
            joined = "".join(parts)
            if len(joined) > best:
                best = len(joined)     # int: a plain value, safe to keep
    return best
```

- Entering a `region:` starts an **arena**, a large block where each allocation is just a pointer bump. A list's elements go in the arena too.
- Objects inside are never counted.
- At the end of the block the **whole arena is freed at once**. That happens however the block is left: at its end, or by `return`, `break`, `continue` or an error.
- Everything made while the block runs goes in the arena, including what the functions it calls make. Regions can be nested; each has its own arena.
- An arena from a finished region is kept for the next one, so a region inside a loop costs almost nothing to enter.

In the binary-trees benchmark, wrapping each short-lived tree in a `region:` takes the run from 600 ms to 360 ms (C++ with `new`/`delete`: 290 ms).

**Safety:** the compiler refuses to let region objects escape:

```python
keep: list[int] = []
region:
    s = [1, 2, 3]
    keep = s              # error: `s` was allocated in a region and would outlive it
    keep = copy(s)        # ok: the copy is made in normal memory (passing s to a `copy` parameter works too)
    keep.append(s[0])     # ok: s[0] is an int (a plain value)
```

These are all errors when the value may have been made in the region:

- assigning it to a variable declared outside the region, a parameter, or a global;
- returning it;
- storing it in a field, element or map key of an object made outside the region (`box.v = s`, `outer.append(s)`, `counts[w] = 1`, a `for ref` loop variable), or in a `static` field;
- in a nested region, storing it in a container of the outer region;
- passing it to a function that does one of those with its argument, found from the function's body. That includes `ref` parameters, every class's version of a method called through an interface or a base class, and the standard library's methods (`names.extend(...)`, `names.insert(...)`);
- calling, inside the region, a function that stores objects *it* makes somewhere outside (a method that sets `self.v = [n]` on an object made outside).

The way out is `copy(x)`, or a `copy` parameter: the copy is made in normal memory, and so is everything it holds. A number, `bool` or struct of plain values is copied anyway, and a string literal lives in the program itself, so they are always fine to keep.

The check is conservative: it follows what a variable *might* hold, so `counts[w] = counts.get(w, 0) + 1` is refused for a string `w` made in the region even when `w` is already a key. Write `counts[copy(w)] = ...`, or count outside the region.

An error raised inside a region is copied out of the arena as it leaves, so `except` outside catches it as usual.

### `unsafe` code

Raw memory (`ptr[T]`, `alloc`, `del`) exists for the standard library and for calling C. **Regular Alder code never needs it.** It's only allowed inside `unsafe fn` or `unsafe:` blocks (and in std): `alloc`, `del`, indexing a pointer, pointer arithmetic, `ptr[U](p)` and calls to `extern fn` or `unsafe fn` are errors anywhere else, and only an `unsafe fn` can take or return a pointer.

A pointer is just an address, as in C: there are no ownership rules, and freeing memory is up to you. **`del p`** frees what `alloc` gave, like C++'s `delete[]` (`del p, q` frees both). It doesn't release what the slots hold: empty them first (`p[i] = none` for `alloc[T?]`). `del` is only for pointers: objects, lists and the rest are freed when nothing refers to them any more, running their class's `__del__`, so there's nothing to delete by hand. (Tracking owners would mean unique, shared and weak pointer kinds; for memory that manages itself, use a list.) Two tools make cleanup easy:

**Scoped allocations** are freed automatically when their block is left, by any path:
```python
unsafe fn sum_squares(n: int) -> int:
    with buf = alloc[int](n):
        for i in range(n):
            buf[i] = i * i
        total = 0
        for i in range(n):
            total = total + buf[i]
        return total            # buf is freed before returning
```

**`defer`** runs a statement when the block it's in is left, however that happens: the end of the block, `return`, `break`, `continue` or an error. Several run in reverse order. At the top of a function, that's when the function exits; in a loop, at the end of each iteration. A deferred statement can't itself `return`, `break`, `continue` or raise. `defer` works in any code, not just `unsafe`.
```python
unsafe fn first_square(n: int) -> int:
    p = alloc[int](n)
    defer del p               # runs however the function exits
    p[0] = n * n
    return p[0]
```

`alloc[T](n)` gives zeroed memory, and panics if `n` is negative (`alloc[T?](n)` starts every slot as `none`). Pointer arithmetic works in elements: `p + 4`, `p - 1`, and `q - p` is how many elements apart they are.

**Debug builds** (`-O0`) check every pointer use at run time: an access outside the allocation it points into, a use after free, freeing twice, or freeing a pointer that isn't the start of an allocation all panic instead of corrupting memory. Optimised builds don't check.

### Summary

| Tool | You write | Cost | Safety |
|---|---|---|---|
| Reference counting | nothing | count updates on assignments; calls are free | automatic |
| Cycle collector | nothing | occasional scan of objects that can hold references | automatic |
| `region:` | one block keyword | near zero; bulk free | escapes are compile errors |
| `unsafe` + `ptr` | std / C interop only | zero | debug-build runtime checks; `del`, with scoped `with` and `defer` for cleanup |

> **Design note.** Reference counting gives Python's "objects are references, memory just works" model with predictable, pause-free freeing. The opt-in tools give control exactly where it's needed, and each comes with a compile-time check so it can't silently corrupt memory.

---

## Threads

*(available now, §22; spawning a function that raises, and atomics, are planned)*

**In short:** start threads with `spawn`, group them with `with threads:`, and share whatever you like. Everything a thread touches **locks automatically**, so there are no data races and nothing to declare.

### `spawn` and `join`

`spawn f(x)` starts running `f(x)` on a new thread and returns **immediately** with a thread handle. `t.join()` waits for the thread to finish, if it hasn't yet, and returns the function's return value.

```python
fn slow_sum(nums: list[int]) -> int:
    ...

t = spawn slow_sum(nums)      # returns at once; slow_sum runs in the background
do_other_stuff()
total = t.join()              # wait (if needed) and get the int
if t.done:                    # check without waiting
    ...
```

Methods can be spawned too: `spawn worker.run()`.

### `with threads:` waits for its threads automatically

```python
fn main() -> int:
    words = read_lines()
    hits: list[int] = []
    total = 0
    with threads:
        a = spawn count_long(words[:500], hits)
        b = spawn count_long(words[500:], hits)
        hits.append(0)                 # main can use hits too; still safe
        total = a.join() + b.join()    # waits for each
    # every thread started in the block has finished by here,
    # even if the block was left early by return or break
    print(total)
    return 0
```

`a` and `b` exist only inside the block, like any variable first assigned in one; assign a variable before the block to keep a result.

A spawned function that `raises` delivers its errors through `join()`, which raises them again as if the function had been called there (like C++'s `std::future::get`, but checked):

```python
t = spawn parse_port(text)        # thread[int raises ValueError, PortError]
try:
    port = t.join()
except e:
    match e:
        case PortError as p: ...
        case ValueError as v: ...
```

- **The thread's type carries its errors**, worked out from the function: `t` above is `thread[int raises ValueError, PortError]`. In a local variable you can just write `thread[int]`: `handles: list[thread[int]] = []` takes on the errors of every thread stored in it. Parameters, fields and return types say which errors they allow (`thread[int raises PortError]`, or `raises Error` for any), as a function's `raises` does.
- **Errors can't be lost.** A raising thread can't be `daemon` or dropped (`spawn f()` as a statement); it must be kept and joined. A thread that raised and is dropped without `join()` panics.

A [panic](#panics) in any thread stops the whole program.

### Threads outside a block, and daemons

**Every `spawn` belongs to a group.** Inside `with threads:` it belongs to that block. Outside, it belongs to the **program**: `main` acts as if wrapped in an invisible `with threads:`, so the program waits for these threads before exiting, as Python does.

`spawn daemon f(x)` starts a thread that **nothing waits for**; it is stopped when the program exits.

```python
fn start_logger(log: list[string]) -> void:
    spawn write_loop(log)          # keeps running after start_logger returns

fn main() -> int:
    log: list[string] = []
    start_logger(log)
    spawn daemon heartbeat()       # an infinite loop; without `daemon`, the program would never exit
    serve_requests(log)
    return 0                       # the program waits for write_loop, stops heartbeat
```

| You write | Runs on | Your code waits | Return value |
|---|---|---|---|
| `x = f(a)` | this thread | right away | `x` |
| `t = spawn f(a)` in `with threads:` | new thread | at the end of the block | `t.join()` |
| `t = spawn f(a)` elsewhere | new thread | at `t.join()`, or at program exit | `t.join()` |
| `spawn daemon f(a)` | new thread | never | none |

### Sharing and automatic locking

Anything passed to `spawn`, plus every global variable and every `static` field, is **shared**: any thread can read and change it. You never declare this.

**`final` and `const` values are the exception.** They can never change, so threads read them with **no locking at all**. Use them for large read-only data such as dictionaries, lookup tables and configuration.

- **Each statement that writes is atomic** over the shared objects it touches:
  ```python
  counts[i] = counts[i] + 1      # can't lose updates, even with 8 threads doing it
  ```
  A statement that writes to an element, a field or a global takes the objects it touches for writing, and has them alone. Its locks are held only for its own reads and writes: they're given back while a function the statement calls runs, so a lock is never held while other code runs. A statement is atomic up to and between its calls (in `counts[i] = counts[i] + f()`, another thread can change `counts[i]` while `f` runs); use `lock x:` to make it all one step. The list methods (`append`, `pop`, `insert` and the rest) are each one step.
- **Reads take no lock.** Reading a field, a list element, a length or a global checks the object's version before and after, and reads again if a writer was at work, so each read sees the object before or after a whole write statement or `lock` block, never halfway. Any number of threads read at full speed: 8 threads summing one shared list run within about 2.5× of C++ reading with no lock at all. An object read out of a shared one is counted inside the check, and a shared object whose count drops to zero isn't freed until every thread has passed a point where it holds nothing uncounted (a loop step or a function call), so a reader never gets a freed object. Map and set lookups, and fields holding optionals, structs or tuples, still take a shared read lock (cheap, and readers don't wait for each other). A statement that only reads isn't one step: `a[i] + a[j]` reads twice and may see a write between them; use `lock final` for that.
- **For multi-statement logic, use `lock x:`** to hold `x` for writing across the block (readers and other writers wait):
  ```python
  lock stock:
      if stock[i] > 0:
          stock[i] = stock[i] - 1    # nobody can change stock between the check and the update
  lock a, b:                         # several at once
      ...
  ```
  `lock x:` locks only when `x` is shared; on an object no other thread can see, it costs one check. `lock` takes objects that can change (class instances, lists, maps, sets); `with` doesn't lock.
- **For several reads that must agree, use `lock final x:`**, which holds `x` for reading: writers wait until the block ends, other `lock final` blocks don't, and `x` can't be changed through its name inside it (through another name, that's a panic):
  ```python
  lock final acct:
      total = acct.checking + acct.savings   # both from the same state
  ```
  A writer waiting for `lock final` blocks to end makes new ones wait behind it, so readers can't starve it.
- **Channels** connect producers and consumers. They grow as needed, so `send` never waits; `recv()` waits for a value and returns `none` once the channel is closed and empty, and sending on a closed channel panics:
  ```python
  ch = channel[int]()
  spawn producer(ch)               # producer calls ch.send(x), then ch.close()
  for item in ch:                  # loops until the channel is closed
      print(item)
  ```

**Private data for a thread:** if the spawned function takes a `copy` parameter, the thread gets its own copy, which is never shared and never locked:

```python
fn crunch(copy rows: list[list[int]]) -> int:   # works on a private copy at full speed
    ...

with threads:
    a = spawn crunch(data)        # data is copied for this thread; data itself stays unshared
```

**Atomics** for building lock-free structures in `unsafe` code come from the std's `atomic` module (`import atomic`, or `from atomic import load, cas`):

```python
import atomic

class Counter:
    hits: int = 0
    busy: bool = false

unsafe fn record(c: Counter):
    atomic.add(c.hits, 1, atomic.RELAXED)                 # no lock: one instruction
    while not atomic.cas(c.busy, false, true, atomic.ACQUIRE):
        pass                                              # a spin lock
    ...
    atomic.store(c.busy, false, atomic.RELEASE)
```

- `atomic.load(x, order)`, `atomic.store(x, v, order)`, `atomic.swap(x, v, order)` (returns the value before), `atomic.cas(x, expected, new, order)` (returns whether it swapped), `atomic.add`/`atomic.sub` (return the value before).
- `x` is a field of an object, a static field, or what a pointer points at (`p[i]`), holding an integer (any size), a `bool` or a `ptr[T]`; `add` and `sub` take integers only. A local variable or a list element is an error: no other thread can see the first, and a list's elements move when it grows.
- `order` is one of the module's constants `RELAXED`, `ACQUIRE`, `RELEASE`, `ACQ_REL`, `SEQ_CST`, and may be left out (`SEQ_CST`). It must be a constant, and one that makes sense for the operation: a load is `RELAXED`, `ACQUIRE` or `SEQ_CST`, a store `RELAXED`, `RELEASE` or `SEQ_CST`. A `cas` that fails only reads, with the order's reading half.
- Each is one LLVM atomic instruction on the field itself, with no automatic lock around it. Writing through a pointer (`p[i] = x`) writes no object, so it doesn't lock the objects it reaches the pointer through, and number, `bool` and pointer fields are read without locks: a structure whose shared fields change only through `atomic` takes no locks at all. A reference stored through a pointer is shared, since any thread may read it from there. Ordinary statements that write the same field still lock the object, but an atomic operation doesn't wait for them, so a field is best changed either only atomically or only by ordinary statements.

**Lock-free queues** come from the std's `lockfree` module, written this way. `SpscQueue[T](capacity)` is for exactly one thread putting values in and one taking them out: `q.push(v)` returns `false` if it's full, `q.pop()` returns `none` if it's empty, `len(q)` is a snapshot. Neither side ever waits for a lock, so it's the fastest way to stream values from one thread to another; with more threads on either side, use a `channel[T]`. The queue's `__del__` frees its memory and whatever is still in it.

```python
from lockfree import SpscQueue

fn produce(q: SpscQueue[string]):
    for i in range(1000):
        while not q.push(str(i)):
            pass                       # full: try again

fn consume(q: SpscQueue[string]) -> int:
    total = 0
    got = 0
    while got < 1000:
        match q.pop():
            case none:
                pass                   # empty: try again
            case s:
                total += len(s)
                got += 1
    return total
```

**Rules the compiler enforces:** objects from a `region:` can't be passed to `spawn` (regions belong to one thread) unless the parameter is `copy`.

### What it costs

- A program that never uses `spawn` compiles exactly as if threads didn't exist. In one that does, objects that **never** reach another thread are counted as before, with no locks and no atomics; each access to an object's contents first checks one flag (a load and a branch), and calls give back a lock the statement may hold.
- When an object is passed to `spawn` or stored in something shared, it (and everything it holds) is marked **shared** before another thread can see it. Shared objects use atomic counting and a lock, and from then on every access to them pays that cost, including from the thread that created them.
- Per-statement locking can't prevent *logic* races that span several statements (check now, act later); use `lock x:` for those.
- A read from a shared object costs a check of its version before and after (two loads and a compare), with no writes, so readers never slow each other down; reading an object out of one also counts it, with a memory fence. A write takes a lock. Map lookups take a read lock (a few nanoseconds). Each loop step and function call in a program that spawns also counts down a per-thread number; every 128 of them the thread marks itself as holding nothing uncounted and, if it has dropped shared objects and a millisecond has passed, frees those every thread has moved past. Nothing ever stops the other threads: a thread that's behind only makes frees wait. A shared list's buffer that an `append` outgrows is kept until the list goes, for readers still looking at it (at most as much again as the list).
- Locks are taken in address order, so statements can't deadlock. In the rare case a statement needs, in the opposite order, two objects another thread's statement is using, it gives its locks back and takes them again in order; another thread may change them in between. `lock a, b:` takes both in order and can't deadlock; nested `lock` blocks taking the same objects in opposite orders can.

> **Design note.** Threads are *structured* (they always belong to a block or to the program), so none can leak or be forgotten, and *shared by default with automatic locking*, so you get Python's "just share it" feel without data races. You never meet Rust-style move or borrow rules. The cost falls only on objects that are actually shared.

---

## Performance

Alder aims for C++-level speed. Most of it is automatic; the rest is opt-in.

### What the compiler does automatically

*(available now, §23)*

- **Whole-program compilation.** Your program and the std library are compiled and optimised together by LLVM, so small functions (including std functions like `len`, `append` and list indexing) are inlined everywhere. At `-O1` and up the runtime's own small functions (string comparison, map lookups, reference counting) are inlined too.
- **Direct method calls.** A method that isn't overridden anywhere in the program is called directly (and can be inlined) instead of through a method table, and so is a call through an interface that only one class implements.
- **Stack allocation.** An object or list that provably never leaves its block (isn't returned, stored elsewhere, or passed to a thread) is put in the function's stack frame instead of the heap: no allocation and no counting.
- **Reference-count optimisation.** Passing, storing or returning a variable for the last time hands its reference over instead of counting up and down. A `match` binding borrows the value being matched. Arguments are borrowed from the caller.
- **Type-specialised lists.** `list[float]` element access compiles to a bounds check plus a single load. The check is one unsigned compare, and it disappears when the index is provably in range (`for i in range(len(xs))`), so such loops vectorise.
- **Type-specialised maps and sets.** A lookup is compiled for its key and value types: an `int` key is hashed and compared inline, with no calls. `m[k] = m.get(k, 0) + 1` finds `k` once; the second lookup hits a one-entry cache.
- **Cycle collector only where needed.** Classes whose fields can't lead back to themselves (most classes) are never tracked by the cycle collector, and collections mostly scan young objects.
- **Fast allocation.** A per-thread allocator that keeps objects of similar sizes together, instead of plain `malloc`.
- **Cheap strings.** String literals are built into the binary. A chain of `+` and `str(x)` builds its result in one buffer, with numbers formatted straight into it, and `s += ...` on a local appends in place when nothing else holds `s`, so building a string in a loop is linear. `", ".join(parts)` joins a list in one go.

### Timing code: `perftime`

*(available now, §9)*

Wrap a block in `with perftime("label"):` to time it. A summary is printed to stderr when the program exits:

```python
from perf import perftime

fn main() -> int:
    with perftime("parse step"):
        data = parse(text)
    for i in range(120):
        with perftime("solve"):
            solve(data)
    return 0
```

```
perftime            calls      total       mean        min        max
solve                 120   812.4 ms    6.77 ms    5.91 ms   11.02 ms
parse step              1    43.1 ms    43.1 ms    43.1 ms    43.1 ms
```

- Rows are sorted by total time. A block is also timed when `break`, `continue` or `return` leaves it. The table is printed after a panic too, without the block that panicked.
- A label must be a constant string, since each label is one row.
- Each timed block costs about 20 ns (one high-resolution clock read at each end).
- Measurements from all threads are combined into one table.
- `alderc --no-perftime` compiles every `with perftime(...)` away, for production builds.

### Benchmarks

The repository keeps a benchmark suite (`bench/`, run with `make bench`): each program is written in Alder, C++ and Python (n-body, spectral norm, merge sort, string building, word counting with maps; binary trees and a threaded counter come with classes and threads). It's run as the compiler grows, and the results are kept in `bench/RESULTS.md`. The target is **within about 1.5× of C++** and **50–100× faster than Python**.

> **Design note.** Defaults are chosen so that Python-style code is already fast (inlining across everything, no-cost borrowing, stack allocation, structs). Each manual tool is opt-in, local, and checked by the compiler, so performance work never makes the rest of the program unsafe.

---

## Standard library and FFI (internals)

*(`extern fn` available now; the standard library moves into Alder in §19)* Regular Alder users never need this section.

The builtins are mostly **written in Alder** (`std/*.adr`), on top of a very small C core (`runtime/core.c`) that handles allocation, the cycle collector, arenas, threads and raw I/O:

```
user code  ──calls──►  std/*.adr (print, len, list methods, str, math, channel…)
                            │  uses unsafe + extern fn
                            ▼
                       runtime/core.c  +  libc / libm
```

The bridge is the **foreign function interface** (`extern fn`): it declares a function that exists in compiled C code, so Alder can call it:

```python
extern fn write(fd: int{32}, buf: ptr[uint{8}], n: uint{64}) -> int{64}

unsafe fn print_bytes(s: string) -> void:
    write(1, s.data, s.len)
```

An `extern fn` takes and returns C types only: numbers (`int{8}` is C's `int8_t`, and so on), `bool`, `ptr[T]`, and `ptr[T]?` for a pointer that may be null (`none`); small integers and `bool` are widened as C expects. It's called by its C name, and the program is linked with the C library.

The std library's source is built into `alderc` (and can be replaced with `--std-dir`). Its modules are compiled together with the program like any imported module, so the optimiser can inline std functions straight into your code. *(Later: a bitcode cache of the non-generic parts, for compile speed.)* `extern`, `ptr` and `unsafe` are only allowed in std and in `unsafe` code.

**Methods of built-in types** are ordinary functions in a std module whose first parameter is `self` with that type:

```python
# std/builtins.adr
fn startswith(self: string, prefix: string) -> bool:
    return len(prefix) <= len(self) and self[:len(prefix)] == prefix
```

`s.startswith("ab")` is then the call `startswith(s, "ab")`: the type checker rewrites it, so it's compiled, inlined and evaluated in constants like any function. Such a function isn't a name in scope (a program can have its own `startswith`), and one starting with `_` can only be called from the standard library. A generic one works the same way: `fn sort[T: Comparable](self: list[T])` is `xs.sort()`, with `T` taken from the list. A method whose `self` isn't `final` changes its receiver, so it can't be used on a `final` list. *(For `string` and `list` now.)*

A panic inside the standard library is reported at the program's line that called into it, then where in the library:

```
panic: `remove`: the value isn't in the list
  at main (shop.adr:12)
  in the standard library's remove[int] (builtins.adr:272)
```

> **Design note.** Keeping builtins out of the compiler means adding a builtin is just writing Alder. The same `extern fn` mechanism lets Alder call any C library.

---

## Full example

```python
interface Shape:
    fn area(self) -> float
    fn __str__(self) -> string

class Rect{Shape}:
    w: float
    h: float
    fn __init__(self, w: float, h: float) -> void:
        self.w = w
        self.h = h
    fn area(self) -> float:
        return self.w * self.h
    fn __str__(self) -> string:
        return "Rect(" + str(self.w) + "x" + str(self.h) + ")"

class Square(Rect):
    fn __init__(self, side: float) -> void:
        super().__init__(side, side)

fn biggest(shapes: list[Shape]) -> Shape?:
    best: Shape? = none
    best_area = -1.0
    for s in shapes:
        if s.area() > best_area:
            best = s
            best_area = s.area()
    return best

fn main() -> int:
    shapes: list[Shape] = [Rect(2.0, 3.0), Square(4.0), Rect(1.0, 10.0)]
    match biggest(shapes):
        case none:
            print("no shapes")
        case s:
            print("biggest:", s)           # biggest: Rect(4.0x4.0)
    return 0
```

---

## Design decisions at a glance

| Topic | Decision | Why |
|---|---|---|
| Backend | LLVM, native code; no C++ step | speed, real optimiser, no external compiler dependency |
| Syntax | Python-style indentation | familiar, minimal |
| Typing | static; local inference; `x = 10` declares | Python feel with compile-time safety |
| Numbers | `int`/`float`, optional `{bits}` modifiers | simple by default, precise on demand |
| Objects | references; `class Name[T](Base){I…}`: single inheritance + interfaces | Python model without the multiple-inheritance diamond |
| Null | `T?` + mandatory exhaustive `match` | no null crashes |
| Errors | checked `raises A, B`; `try`, `try?`, `try`/`except`/`finally`; uncatchable panics for bugs | Python syntax, no surprise exceptions, bugs stay loud |
| Unmodifiable | `final`: deep, runtime; functions opt in with `final` params / `final self` | safe sharing without locks; explicit read-only APIs |
| Argument passing | plain values by value; heap objects by reference; `final` (read-only), `copy` (deep, private, free when unique) and `ref` (change the caller's variable; `ref` at the call site too) params | Python default, with intent stated in the signature |
| Constants | `const` + compile-time evaluation of side-effect-free functions; `-D` overrides; no macros | typed, scoped, checked replacement for macros and `constexpr` |
| Value types | `struct`: inline, copied, no refcount; `ref self` to modify | contiguous data and no per-object overhead, like C++ |
| Maps and sets | `map[K, V]`, `set[T]` hash tables by default; `{ordered}` for sorted B-trees | fast by default, sorted with range queries when asked |
| Tuples | immutable anonymous structs `(int, string)`; constant indexes, unpacking | multiple returns and swaps with no heap allocation |
| Generics | `[T: Constraint]`, one compiled copy per type, constraints are interfaces | template speed, checked once with clear errors |
| Views | `xs{a:b}` zero-copy `view[T]`; `[]` slices still copy | `std::span` speed with Python defaults |
| Performance | automatic inlining, devirtualisation, stack allocation, RC optimisation; `with perftime(...)` | fast by default, manual control when asked |
| Memory | refcounting + cycle collector | Python semantics, predictable, no pauses |
| Manual memory | `region:`, `unsafe` (raw pointers freed with `del`, `with`/`defer` cleanup, debug checks) | control where it matters |
| Threads | structured `with threads:`, `spawn`, auto-locking | Python ease, no data races, no move/borrow rules |
| Std library | written in Alder over a small C core via `extern fn` | builtins aren't compiler special cases |
