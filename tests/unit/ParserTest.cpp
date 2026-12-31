#include "parse/Parser.h"

#include "basic/Diagnostic.h"
#include "basic/SourceManager.h"
#include "lex/Lexer.h"
#include "parse/ASTPrinter.h"

#include <gtest/gtest.h>
#include <llvm/Support/Casting.h>

using namespace alder;

namespace {

struct Parsed {
    SourceManager sources;
    DiagnosticEngine diags{sources};
    ASTContext ast;
    ModuleNode* module = nullptr;
    Expr* expr = nullptr;

    std::vector<std::string> errors() const {
        std::vector<std::string> out;
        for (const Diagnostic& d : diags.diagnostics())
            if (d.severity == Severity::Error) out.push_back(d.message);
        return out;
    }
};

std::unique_ptr<Parsed> parseModule(const std::string& text) {
    auto p = std::make_unique<Parsed>();
    FileID file = p->sources.addBuffer("test.adr", text);
    Lexer lexer(p->sources, file, p->diags);
    Parser parser(lexer.lexAll(), p->ast, p->diags);
    p->module = parser.parseModule();
    return p;
}

std::string dump(const std::string& text) {
    auto p = parseModule(text);
    EXPECT_EQ(p->diags.errorCount(), 0u) << "unexpected errors parsing:\n" << text;
    return ASTPrinter().print(p->module);
}

/// Parse one expression and print it as an S-expression ("<fail>" on a syntax error).
std::string expr(const std::string& text) {
    Parsed p;
    FileID file = p.sources.addBuffer("test.adr", text);
    Lexer lexer(p.sources, file, p.diags);
    Parser parser(lexer.lexAll(), p.ast, p.diags);
    Expr* e = parser.parseStandaloneExpr();
    if (!e || p.diags.hasErrors()) return "<fail>";
    return ASTPrinter().printExpr(e);
}

} // namespace

// ---- expressions ----

TEST(ParserTest, Literals) {
    EXPECT_EQ(expr("42"), "42");
    EXPECT_EQ(expr("1_000"), "1_000");
    EXPECT_EQ(expr("2.5e3"), "2.5e3");
    EXPECT_EQ(expr("\"a\\nb\""), "\"a\\nb\"");
    EXPECT_EQ(expr("true"), "true");
    EXPECT_EQ(expr("none"), "none");
    EXPECT_EQ(expr("[1, 2, 3,]"), "(list 1 2 3)");
    EXPECT_EQ(expr("[]"), "(list)");
}

TEST(ParserTest, ArithmeticPrecedence) {
    EXPECT_EQ(expr("1 + 2 * 3"), "(+ 1 (* 2 3))");
    EXPECT_EQ(expr("(1 + 2) * 3"), "(* (+ 1 2) 3)");
    EXPECT_EQ(expr("a * b / c"), "(/ (* a b) c)");
    EXPECT_EQ(expr("a - b - c"), "(- (- a b) c)");
    EXPECT_EQ(expr("-a * b"), "(* (neg a) b)");
    EXPECT_EQ(expr("- -a"), "(neg (neg a))");
    EXPECT_EQ(expr("-a.b"), "(neg (. a b))");
}

TEST(ParserTest, ShiftPrecedence) {
    EXPECT_EQ(expr("1 + 2 << 3"), "(<< (+ 1 2) 3)");
    EXPECT_EQ(expr("a << 1 < b"), "(< (<< a 1) b)");
    EXPECT_EQ(expr("a >> 1 >>> 2"), "(>>> (>> a 1) 2)");
}

TEST(ParserTest, LogicalPrecedence) {
    EXPECT_EQ(expr("a or b and c"), "(or a (and b c))");
    EXPECT_EQ(expr("a and b or c"), "(or (and a b) c)");
    EXPECT_EQ(expr("not a == b"), "(== (not a) b)"); // `not` binds like unary minus
    EXPECT_EQ(expr("not (a == b)"), "(not (== a b))");
    EXPECT_EQ(expr("not a and b"), "(and (not a) b)");
    EXPECT_EQ(expr("a and not b"), "(and a (not b))");
    EXPECT_EQ(expr("not not a"), "(not (not a))");
    EXPECT_EQ(expr("not f(x).ok"), "(not (. (call f x) ok))");
    EXPECT_EQ(expr("-a < b"), "(< (neg a) b)");
}

TEST(ParserTest, ComparisonChains) {
    EXPECT_EQ(expr("a < b"), "(< a b)"); // a single comparison stays a plain binary node
    EXPECT_EQ(expr("a < b < c"), "(compare a < b < c)");
    EXPECT_EQ(expr("0 <= i < len(xs)"), "(compare 0 <= i < (call len xs))");
    EXPECT_EQ(expr("a == b != c"), "(compare a == b != c)");
    EXPECT_EQ(expr("a < b == c >= d"), "(compare a < b == c >= d)");
    EXPECT_EQ(expr("a + 1 < b * 2 < c << 1"), "(compare (+ a 1) < (* b 2) < (<< c 1))");
    EXPECT_EQ(expr("a < b < c and d"), "(and (compare a < b < c) d)");
    EXPECT_EQ(expr("x or a < b < c"), "(or x (compare a < b < c))");
    EXPECT_EQ(expr("(a < b) < c"), "(< (< a b) c)"); // parentheses break the chain
}

TEST(ParserTest, PostfixChains) {
    EXPECT_EQ(expr("f()"), "(call f)");
    EXPECT_EQ(expr("f(1, g(2))"), "(call f 1 (call g 2))");
    EXPECT_EQ(expr("a.b.c(1)[2]"), "(index (call (. (. a b) c) 1) 2)");
    EXPECT_EQ(expr("obj.items[i].name"), "(. (index (. obj items) i) name)");
    EXPECT_EQ(expr("super().speak()"), "(call (. (call super) speak))");
}

TEST(ParserTest, SlicesAndViews) {
    EXPECT_EQ(expr("xs[1:3]"), "(slice xs 1 3)");
    EXPECT_EQ(expr("xs[:mid]"), "(slice xs _ mid)");
    EXPECT_EQ(expr("xs[mid:]"), "(slice xs mid _)");
    EXPECT_EQ(expr("xs[:]"), "(slice xs _ _)");
    EXPECT_EQ(expr("xs{1:3}"), "(view xs 1 3)");
    EXPECT_EQ(expr("xs{:mid}"), "(view xs _ mid)");
    EXPECT_EQ(expr("xs{n - 1:}"), "(view xs (- n 1) _)");
    EXPECT_EQ(expr("grid[0]{1:}"), "(view (index grid 0) 1 _)");
}

TEST(ParserTest, SizeModifierVersusView) {
    EXPECT_EQ(expr("int{32}"), "(sized int 32)");
    EXPECT_EQ(expr("int{32}(x)"), "(call (sized int 32) x)");
    EXPECT_EQ(expr("uint{8}(255)"), "(call (sized uint 8) 255)");
    EXPECT_EQ(expr("xs{0:2}"), "(view xs 0 2)");
    EXPECT_EQ(expr("xs{1, 2}"), "<fail>");
}

TEST(ParserTest, TypeArgumentsParseAsIndexing) {
    EXPECT_EQ(expr("Stack[int]()"), "(call (index Stack int))");
    EXPECT_EQ(expr("Pair[int, string](1, \"a\")"), "(call (index Pair int string) 1 \"a\")");
    EXPECT_EQ(expr("alloc[int](n)"), "(call (index alloc int) n)");
}

TEST(ParserTest, KeywordExpressions) {
    EXPECT_EQ(expr("try f(x) + 1"), "(try (+ (call f x) 1))");
    EXPECT_EQ(expr("try? parse(s)"), "(try? (call parse s))");
    EXPECT_EQ(expr("copy(xs)"), "(copy xs)");
    EXPECT_EQ(expr("copy(xs)[0]"), "(index (copy xs) 0)");
    EXPECT_EQ(expr("f(ref n, x)"), "(call f (ref n) x)");
    EXPECT_EQ(expr("spawn work(xs)"), "(spawn (call work xs))");
    EXPECT_EQ(expr("spawn daemon w.run()"), "(spawn-daemon (call (. w run)))");
    EXPECT_EQ(expr("spawn work"), "<fail>");
}

TEST(ParserTest, BracketsSpanLines) {
    EXPECT_EQ(expr("f(1,\n  2,\n      3)"), "(call f 1 2 3)");
    EXPECT_EQ(expr("[\n1,\n2\n]"), "(list 1 2)");
}

TEST(ParserTest, ExpressionSpans) {
    auto q = parseModule("x = a.b(1) + c\n");
    auto* assign = llvm::cast<AssignStmt>(q->module->items[0]);
    EXPECT_EQ(assign->span.begin, 0u);
    EXPECT_EQ(assign->span.end, 14u);
    auto* add = llvm::cast<BinaryExpr>(assign->value);
    EXPECT_EQ(add->span.begin, 4u);
    EXPECT_EQ(add->span.end, 14u);
    auto* call = llvm::cast<CallExpr>(add->lhs);
    EXPECT_EQ(call->span.begin, 4u);
    EXPECT_EQ(call->span.end, 10u);
    EXPECT_EQ(add->type, nullptr); // type slot is empty until §5
}

// ---- types ----

TEST(ParserTest, TypeSyntax) {
    std::string out = dump("fn f(a: int{32}, b: list[list[int]], c: ptr[uint{8}], d: Node?, e: list[int?]?, "
                           "g: Pair[int, string], h: view[float{32}]) -> Stack[T]?:\n    pass\n");
    EXPECT_EQ(out, "fn f(a: int{32}, b: list[list[int]], c: ptr[uint{8}], d: Node?, e: list[int?]?, "
                   "g: Pair[int, string], h: view[float{32}]) -> Stack[T]?\n  pass\n");
}

// ---- statements ----

TEST(ParserTest, DeclarationsAndAssignments) {
    EXPECT_EQ(dump("fn f() -> void:\n    x = 1\n    y: int = 2\n    final z = [1]\n    const K = 3\n"
                   "    a.b = c\n    xs[i] = 0\n"),
              "fn f() -> void\n  assign x = 1\n  var y: int = 2\n  final z = (list 1)\n  const K = 3\n"
              "  assign (. a b) = c\n  assign (index xs i) = 0\n");
}

TEST(ParserTest, IfElifElse) {
    EXPECT_EQ(dump("fn f() -> void:\n    if a:\n        pass\n    elif b:\n        pass\n    elif c: return\n"
                   "    else:\n        x = 1\n"),
              "fn f() -> void\n  if a\n    pass\n  elif b\n    pass\n  elif c\n    return\n  else\n"
              "    assign x = 1\n");
}

TEST(ParserTest, Loops) {
    EXPECT_EQ(dump("fn f() -> void:\n    while i < n:\n        break\n    for x in xs:\n        continue\n"
                   "    for x: int in xs: pass\n    for ref p in pts: pass\n    for i, v in enumerate(xs): pass\n"
                   "    for (k, v) in items: pass\n"),
              "fn f() -> void\n  while (< i n)\n    break\n  for x in xs\n    continue\n  for x: int in xs\n"
              "    pass\n  for ref p in pts\n    pass\n  for i, v in (call enumerate xs)\n    pass\n"
              "  for k, v in items\n    pass\n");
}

TEST(ParserTest, Match) {
    EXPECT_EQ(dump("fn f() -> void:\n    match n:\n        case none:\n            pass\n        case node:\n"
                   "            pass\n        case 1: pass\n        case -2: pass\n        case \"s\": pass\n"
                   "        case true: pass\n        case _: pass\n"),
              "fn f() -> void\n  match n\n    case none\n      pass\n    case node\n      pass\n    case 1\n"
              "      pass\n    case (neg 2)\n      pass\n    case \"s\"\n      pass\n    case true\n      pass\n"
              "    case _\n      pass\n");
}

TEST(ParserTest, ErrorHandling) {
    EXPECT_EQ(dump("fn f(s: string) -> int raises ValueError, IOError:\n    raise ValueError(\"x\")\n"
                   "    try:\n        g()\n    except A as e:\n        pass\n    except B, C:\n        pass\n"
                   "    finally:\n        pass\n    try:\n        pass\n    finally:\n        pass\n"
                   "    assert x > 0\n    assert x > 0, \"msg\"\n    try g()\n"),
              "fn f(s: string) -> int raises ValueError, IOError\n  raise (call ValueError \"x\")\n  try\n"
              "    expr (call g)\n  except A as e\n    pass\n  except B, C\n    pass\n  finally\n    pass\n"
              "  try\n    pass\n  finally\n    pass\n  assert (> x 0)\n  assert (> x 0), \"msg\"\n"
              "  expr (try (call g))\n");
}

TEST(ParserTest, BlocksForMemoryAndThreads) {
    EXPECT_EQ(dump("fn f() -> void:\n    region:\n        x = 1\n    unsafe:\n        defer free(p)\n"
                   "    with threads:\n        t = spawn w(1)\n    with buf = alloc[int](n):\n        pass\n"
                   "    with a, b:\n        pass\n    with perftime(\"x\"): pass\n"),
              "fn f() -> void\n  region\n    assign x = 1\n  unsafe\n    defer expr (call free p)\n"
              "  with threads\n    assign t = (spawn (call w 1))\n  with buf = (call (index alloc int) n)\n"
              "    pass\n  with a, b\n    pass\n  with (call perftime \"x\")\n    pass\n");
}

// ---- declarations ----

TEST(ParserTest, Functions) {
    EXPECT_EQ(dump("fn f() -> void: pass\nfn g(x: int) -> int:\n    return x\n"
                   "extern fn strlen(s: ptr[uint{8}]) -> int\nunsafe fn h() -> void: pass\n"),
              "fn f() -> void\n  pass\nfn g(x: int) -> int\n  return x\n"
              "extern fn strlen(s: ptr[uint{8}]) -> int\nunsafe fn h() -> void\n  pass\n");
}

TEST(ParserTest, GenericParameters) {
    EXPECT_EQ(dump("fn max[T: Comparable](a: T, b: T) -> T: return a\n"
                   "fn f[T, U: Hashable + Printable]() -> void: pass\n"),
              "fn max[T: Comparable](a: T, b: T) -> T\n  return a\n"
              "fn f[T, U: Hashable + Printable]() -> void\n  pass\n");
}

TEST(ParserTest, ParameterModifiers) {
    EXPECT_EQ(dump("fn f(final a: list[int], copy b: list[int], ref c: int, d: int) -> void: pass\n"),
              "fn f(final a: list[int], copy b: list[int], ref c: int, d: int) -> void\n  pass\n");
    EXPECT_EQ(dump("fn f(final self, x: int) -> void: pass\nfn g(ref self) -> void: pass\n"),
              "fn f(final self, x: int) -> void\n  pass\nfn g(ref self) -> void\n  pass\n");
    auto p = parseModule("fn f(x: final int) -> void: pass\n");
    ASSERT_EQ(p->errors().size(), 1u);
    EXPECT_EQ(p->errors()[0], "write the modifier before the name, like `final x: Type`");
}

TEST(ParserTest, TopLevelGlobalsAndConsts) {
    EXPECT_EQ(dump("const N = 10\ncount = 0\nfinal NAMES = [\"a\"]\nlimit: int{32} = 5\n"),
              "const N = 10\nassign count = 0\nfinal NAMES = (list \"a\")\nvar limit: int{32} = 5\n");
}

TEST(ParserTest, ClassHeaderForms) {
    EXPECT_EQ(dump("class A: pass\n"), "class A\n");
    EXPECT_EQ(dump("class A[T]: pass\n"), "class A[T]\n");
    EXPECT_EQ(dump("class A(B): pass\n"), "class A(B)\n");
    EXPECT_EQ(dump("class A{I}: pass\n"), "class A{I}\n");
    EXPECT_EQ(dump("class A[T](B[T]): pass\n"), "class A[T](B[T])\n");
    EXPECT_EQ(dump("class A[T]{I, J[T]}: pass\n"), "class A[T]{I, J[T]}\n");
    EXPECT_EQ(dump("class A(B){I, J}: pass\n"), "class A(B){I, J}\n");
    EXPECT_EQ(dump("class A[K: Hashable, V](B){I}: pass\n"), "class A[K: Hashable, V](B){I}\n");
}

TEST(ParserTest, ClassBody) {
    EXPECT_EQ(dump("class Animal{Printable}:\n    name: string\n    legs: int = 4\n    static count: int = 0\n\n"
                   "    fn __init__(self, name: string) -> void:\n        self.name = name\n"
                   "    fn __str__(final self) -> string:\n        return self.name\n"
                   "    static fn make() -> Animal:\n        return Animal(\"x\")\n"
                   "    fn legs2(final self) -> int: return self.legs * 2\n"),
              "class Animal{Printable}\n  field name: string\n  field legs: int = 4\n  static field count: int = 0\n"
              "  fn __init__(self, name: string) -> void\n    assign (. self name) = name\n"
              "  fn __str__(final self) -> string\n    return (. self name)\n"
              "  static fn make() -> Animal\n    return (call Animal \"x\")\n"
              "  fn legs2(final self) -> int\n    return (* (. self legs) 2)\n");
}

TEST(ParserTest, StructHeaderForms) {
    EXPECT_EQ(dump("struct P: pass\n"), "struct P\n");
    EXPECT_EQ(dump("struct P[T]{Equatable}:\n    x: T\n    fn scale(ref self, k: T) -> void: pass\n"),
              "struct P[T]{Equatable}\n  field x: T\n  fn scale(ref self, k: T) -> void\n    pass\n");
    auto p = parseModule("struct P(Base): pass\n");
    ASSERT_EQ(p->errors().size(), 1u);
    EXPECT_NE(p->errors()[0].find("structs can't inherit"), std::string::npos);
}

TEST(ParserTest, Interfaces) {
    EXPECT_EQ(dump("interface Shape:\n    fn area(final self) -> float\n    fn grow(self, k: float) -> void\n"
                   "interface Cmp[T]:\n    fn less(final self, other: Self) -> bool\n"),
              "interface Shape\n  fn area(final self) -> float\n  fn grow(self, k: float) -> void\n"
              "interface Cmp[T]\n  fn less(final self, other: Self) -> bool\n");
    auto p = parseModule("interface S:\n    fn f(self) -> int:\n        return 1\n");
    ASSERT_EQ(p->errors().size(), 1u);
    EXPECT_NE(p->errors()[0].find("interface methods have no body"), std::string::npos);
}

TEST(ParserTest, EmptyAndCommentOnlyFiles) {
    EXPECT_EQ(dump(""), "");
    EXPECT_EQ(dump("# nothing here\n\n"), "");
}

// ---- errors and recovery ----

TEST(ParserTest, RecoveryReportsEachError) {
    // Three independent errors in three functions: exactly three diagnostics.
    std::string src = "fn a() -> int:\n    x = 1 +\n    return 0\n"
                      "fn b() -> int:\n    y = (2 3)\n    return 0\n"
                      "fn c() -> int:\n    return a < < c\n"
                      "fn d() -> int:\n    return 0\n";
    auto p = parseModule(src);
    EXPECT_EQ(p->errors().size(), 3u);
    // Every function still made it into the module.
    EXPECT_EQ(p->module->items.size(), 4u);
}

TEST(ParserTest, RecoveryWithinBlocks) {
    auto p = parseModule("fn f() -> void:\n    if x:\n        a = = 1\n        b = 2\n    c = )\n    d = 4\n");
    EXPECT_EQ(p->errors().size(), 2u);
    EXPECT_EQ(ASTPrinter().print(p->module), "fn f() -> void\n  if x\n    assign b = 2\n  assign d = 4\n");
}

TEST(ParserTest, BrokenHeaderSkipsItsBody) {
    auto p = parseModule("fn f(x) -> int:\n    return = 1\n    y = ]\nfn g() -> void: pass\n");
    ASSERT_EQ(p->errors().size(), 1u); // the body isn't parsed, so its errors don't cascade
    EXPECT_EQ(ASTPrinter().print(p->module), "fn g() -> void\n  pass\n");
}

TEST(ParserTest, UnclosedBracketDoesNotSwallowTheFile) {
    auto p = parseModule("fn f() -> int:\n    x = (1 + 2\n    return x\nfn g() -> int:\n    return 1\n");
    ASSERT_EQ(p->errors().size(), 1u);
    EXPECT_EQ(p->errors()[0], "'(' was never closed");
    EXPECT_EQ(ASTPrinter().print(p->module), "fn f() -> int\n  return x\nfn g() -> int\n  return 1\n");
}

TEST(ParserTest, UnclosedBracketAtEndOfFile) {
    auto p = parseModule("fn f() -> void:\n    print([1, 2\n");
    ASSERT_EQ(p->errors().size(), 1u);
    EXPECT_EQ(p->errors()[0], "'[' was never closed");
}

TEST(ParserTest, LexerErrorsAreNotRepeated) {
    auto p = parseModule("fn f() -> void:\n    x = 'a'\n    y = 1 $ 2\n");
    EXPECT_EQ(p->errors().size(), 2u);
}

TEST(ParserTest, ErrorMessages) {
    auto first = [](const std::string& src) {
        auto p = parseModule(src);
        return p->errors().empty() ? std::string("<none>") : p->errors()[0];
    };
    EXPECT_EQ(first("fn f():\n    pass\n"), "<none>"); // no `->`: returns nothing
    EXPECT_EQ(first("fn f(x: int = 1, y: int) -> void: pass\n"),
              "parameter `y` needs a default, because one before it has one");
    EXPECT_EQ(first("fn f(ref x: int = 1): pass\n"),
              "a `ref` parameter can't have a default: there'd be no variable to change");
    EXPECT_EQ(first("fn f(x) -> void: pass\n"), "parameter `x` needs a type, like `x: int`");
    EXPECT_EQ(first("print(1)\n"), "only declarations can appear at the top level of a file");
    EXPECT_EQ(first("fn f() -> void:\n    fn g() -> void: pass\n"),
              "functions can only be declared at the top level of a file");
    EXPECT_EQ(first("fn f() -> void:\n    else:\n        pass\n"), "`else` without a matching `if`");
    EXPECT_EQ(first("fn f() -> void:\n    x: int\n"),
              "expected '=' and a value: a variable must be given a value when it's declared");
    EXPECT_EQ(first("fn f() -> void:\n    try:\n        pass\n"),
              "`try:` needs at least one `except` clause or a `finally` block");
    EXPECT_EQ(first("fn f() -> void:\n    try:\n        pass\n    except:\n        pass\n"),
              "`except` needs an error type; write `except Error:` to catch every error");
    EXPECT_EQ(first("class C(A, B): pass\n"),
              "a class can have only one base class; list interfaces in `{...}` after it, like "
              "`class Dog(Animal){Shape}:`");
    EXPECT_EQ(first("fn f():\n    x = 1 if c\n"),
              "expected `else` in the conditional expression `a if condition else b`, found end of line");
    EXPECT_EQ(first("fn f() -> void:\n    match x:\n        case 1 + 2: pass\n"),
              "expected ':' after the pattern; a `case` pattern is a single literal, a name, `none` or `_`");
    EXPECT_EQ(first("fn f() -> void:\n    if x\n        pass\n"), "expected ':' to start a block, found end of line");
    EXPECT_EQ(first("extern fn f() -> void:\n    pass\n"),
              "`extern fn` declares a function defined elsewhere, so it has no body");
}

TEST(ParserTest, ErrorLocations) {
    auto p = parseModule("fn f() -> void:\n    x = 1 +\n");
    ASSERT_EQ(p->diags.diagnostics().size(), 1u);
    const Diagnostic& d = p->diags.diagnostics()[0];
    ASSERT_TRUE(d.span.has_value());
    LineColumn lc = p->sources.lineColumn(d.span->file, d.span->begin);
    EXPECT_EQ(lc.line, 2u);
    EXPECT_EQ(lc.column, 12u);
}

TEST(ParserTest, CompoundAssignment) {
    std::string d = dump("fn f() -> void:\n    x += 1\n    xs[i] *= 2\n    p.n >>>= k + 1\n");
    EXPECT_NE(d.find("assign x += 1"), std::string::npos) << d;
    EXPECT_NE(d.find("assign (index xs i) *= 2"), std::string::npos) << d;
    EXPECT_NE(d.find("assign (. p n) >>>= (+ k 1)"), std::string::npos) << d;
}
