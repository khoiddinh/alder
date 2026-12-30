# Alder compiler style guide

How the C++ in `src/` and `tests/unit/` is written. `runtime/` (C) follows the formatting and naming rules where they apply. When this guide and existing code disagree, the guide wins: fix the code when you touch it.

## Language and formatting

- **C++23**, compiled with `-Wall -Wextra`. Builds must be warning-free.
- **Formatting is automatic.** `.clang-format` defines it (4-space indent, 120 columns, `T* p` pointer style). Run `make format` before committing; `make format-check` fails on unformatted code. Don't hand-format around it; if its output reads badly, restructure the code.
- Use LLVM's ADT and support libraries where they fit (`llvm::StringRef`, `llvm::SmallVector`, `llvm::SaveAndRestore`, casting); otherwise the standard library.

## Naming

| Thing | Style | Example |
|---|---|---|
| Types, enums, enum values | `PascalCase` | `TypeChecker`, `TokenKind::PlusAssign` |
| Functions, variables, parameters | `camelCase` | `checkExpr`, `nameSpan` |
| Private data members | `camelCase_` | `diags_`, `scopes_` |
| Public fields of plain structs | `camelCase` | `Symbol::type`, `Param::mode` |
| Constants | `kPascalCase` | `kPrecUnary` |
| Files | named after the main class | `TypeChecker.h`, `TypeChecker.cpp` |

Everything lives in `namespace alder`. File-local helpers go in an anonymous namespace.

## Ownership and memory

**Every object has exactly one owner, and the owner is a `std::unique_ptr` or a container.** There is no `new`, `delete`, `malloc` or `free` in compiler code; create objects with `std::make_unique` (or `make_shared` if shared ownership is ever truly needed; nothing needs it today).

Compiler data lives in **arenas** that own every object of one kind and free them all at once:

| Arena | Owns | Lives for |
|---|---|---|
| `ASTContext` | every AST node | the whole compilation |
| `SymbolTable` | every `Symbol` | the whole compilation |
| `TypeContext` | every `Type` (interned: one object per distinct type) | the whole compilation |
| `llvm::Module` | its functions, globals, blocks and instructions | until the backend has written the output |

LLVM objects are made through LLVM's API (`llvm::Function::Create`, `BasicBlock::Create`, `IRBuilder`, and `new llvm::GlobalVariable(module, …)`, which adds the global to the module). That's the one place `new` appears: the module owns the result.

Pointers into an arena (`Expr*`, `Symbol*`, `const Type*`, `llvm::Value*`) are **non-owning handles**: never delete them, and never keep one longer than its arena. This is why the AST and symbol graphs use plain pointers and not `shared_ptr`. The graphs have cycles (a `Symbol` points at its declaration, which points back at the `Symbol`), which `shared_ptr` would leak. They also have millions of edges in large programs, where reference counting would cost time for no benefit, since everything dies together.

So a raw pointer **always means "I don't own this"**:

- `T&`: non-owning, never null. Use it for parameters that must be given.
- `T*`: non-owning, may be null. Say what null means (`// null for a bare return`).
- `std::unique_ptr<T>`: owning. Pass ownership by value (`std::unique_ptr<T> p`); never pass `unique_ptr&` just to look at the object.

AST walkers take `Expr*`, `Stmt*` and so on because that's how the tree stores its children. Optional children (`IfStmt::elseBody`) are null when absent, and walkers that accept them check.

## RAII for anything paired

If an action must be undone later (entering a scope, setting a flag, opening a file, creating a temporary file), an object's destructor undoes it. Nothing is restored by hand at the end of a function, where an early `return` would skip it.

- Scopes in the resolver: `ScopeGuard scope(*this, ScopeKind::Block, label);`
- Temporarily changed state: `llvm::SaveAndRestore inLoop(fn_->loopDepth, fn_->loopDepth + 1);`
- Per-function state: a local object, with a member pointer set to it through `SaveAndRestore` (see `Resolver::resolveFunction`).
- Files: `std::ifstream` and `std::ofstream`, and `llvm::FileRemover` for temporary files.

## Functions return their results

**No out-parameters.** A function gives back what it computes:

- one result: return it;
- several results: return a small struct;
- a result that may be missing: `std::optional<T>`;
- a result that may fail with a reason: `std::expected<T, std::string>`, or an error message for the user;
- "stop here with this exit code" and similar alternatives: `std::variant`.

Three things are *not* out-parameters and stay as they are:

- **Member functions changing `this`.** That's what objects are for.
- **Passes annotating the AST they're given.** The tree is each pass's input and output: the resolver fills in `NameExpr::symbol`, the type checker fills in `Expr::type`.
- **Builders appending to their own member** (`ASTPrinter`, `TypeDumper`). They still return the finished string from their public function.

Return large objects by value; moves and copy elision make that cheap.

## Passes over the AST

AST nodes are plain data: they have no `codegen()`, `check()` or `print()` methods. Each kind of work is a **separate pass** (`Resolver`, `TypeChecker`, `TypeDumper`, `ASTPrinter`, `IRGen`) that walks the tree with a `switch (node->kind())`. So:

- The AST, the parser and their tests don't depend on LLVM.
- Each concern lives in one file, instead of every node class collecting a method per pass.
- A pass's shared state (the current function, loop targets, the `IRBuilder`) lives in the pass, not in a context object passed to every node.
- A pass can look at a node and its children together (comparison chains, `for … in range`, short-circuit operators), which doesn't fit "each node handles itself".

`NodeKind` covers every category of node, so a pass's `switch` over one category usually ends with `default:` for the others. Where a forgotten kind would be a silent bug, list every kind and leave out `default:`, so the compiler warns when a kind is added. IRGen's support check (`supportedStmt`, `supportedExpr`) does this, because it decides what the emitters behind it will see.

## Errors

- **Problems in the user's program** go through `DiagnosticEngine`, never `std::cerr` or exceptions.
- **Bugs in the compiler** (broken invariants) use `assert`, or `llvm_unreachable` for impossible `switch` cases.
- No C++ exceptions: LLVM is built without them, and errors are values. The one exception is the parser's internal `ParseAbort`. It unwinds from a syntax error to the nearest recovery point (`synchronize()`), is always caught inside `Parser`, and never crosses LLVM code.

### Writing diagnostics

Messages are part of the language's user interface:

- Start lowercase with no final period, and put code in backticks: ``"`x` is not defined"``.
- Say what is wrong in the user's terms, not the compiler's (`` `xs` is a `final` parameter, so it can't be appended to ``, not "lvalue is const").
- Add a `note` pointing at related code (where something was declared), and a `help` with the fix when there is one.
- One mistake gives one error. After reporting, return the error type or a null symbol so later checks stay quiet.
- Every new error has a test that checks its text.

## Headers and includes

- `#pragma once`, and include what you use. `clang-format` sorts includes into groups: the file's own header, project headers (`"sema/Type.h"`), then LLVM and gtest, then the standard library.
- Forward-declare (`struct Symbol;`) instead of including when a header only needs a pointer.
- Keep headers small: private helpers go in the `.cpp`, in an anonymous namespace.

## Other C++ rules

- **Casts:** `llvm::isa`, `cast` and `dyn_cast` for AST nodes (not `dynamic_cast`); `static_cast` for numbers; no C-style casts.
- **`auto`** when the type is obvious from the line (`auto* call = dyn_cast<CallExpr>(e)`, `make_unique`, iterators); otherwise spell out the type.
- **`const`** on everything that doesn't change: member functions, reference parameters, locals.
- **`enum class`**, never plain `enum`.
- **`switch` statements** over enums list every case with no `default`, so the compiler flags missing ones. The exception is switches that intentionally handle only a few kinds.
- Prefer small functions. A function that needs section comments inside it should probably be several functions.

## Comments

- `///` doc comments on classes and on public or non-obvious functions: what it's for and any rule it enforces, not a restatement of the code.
- Explain *why* in ordinary comments; the code says *what*.
- Point at the plan for unfinished work: `// generic bodies are checked in §14`.
- Keep comments CONCISE and to the point -> no reason for huge block comments unless its necessary for the readability of the code
- avoid block comments, instead for headers use the prettier comment style `/// **` for major file level headers, `// *` for subheaders, `//` for regular comments
- avoid adding section headers from the plan into comments

## Tests

- Every feature or error gets a GoogleTest case in `tests/unit/` and, where output matters, a lit test in `tests/lit/` (golden output or FileCheck).
- Tests check the **message text** of the errors they expect, not just that an error happened.
- Name tests after the behaviour (`FinalIsDeep`, `CompoundAssignmentNeverDeclares`).
- `make test` must pass, and `make format-check` must be clean, before a change is done.
