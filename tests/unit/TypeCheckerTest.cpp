#include "sema/TypeChecker.h"

#include "basic/Diagnostic.h"
#include "basic/SourceManager.h"
#include "lex/Lexer.h"
#include "parse/Parser.h"
#include "sema/Prelude.h"
#include "sema/Resolver.h"
#include "sema/TypeDumper.h"

#include <gtest/gtest.h>
#include <llvm/Support/Casting.h>

using namespace alder;

namespace {

struct Checked {
    SourceManager sources;
    DiagnosticEngine diags{sources};
    ASTContext ast;
    SymbolTable symbols;
    TypeContext types;
    std::unique_ptr<TypeChecker> checker;
    ModuleNode* module = nullptr;

    std::vector<std::string> messages(Severity severity) const {
        std::vector<std::string> out;
        for (const Diagnostic& d : diags.diagnostics())
            if (d.severity == severity) out.push_back(d.message);
        return out;
    }
    std::vector<std::string> errors() const { return messages(Severity::Error); }
    std::vector<std::string> warnings() const { return messages(Severity::Warning); }
    std::vector<std::string> children(Severity severity) const {
        std::vector<std::string> out;
        for (const Diagnostic& d : diags.diagnostics())
            for (const Diagnostic& c : d.children)
                if (c.severity == severity) out.push_back(c.message);
        return out;
    }
    std::vector<std::string> helps() const { return children(Severity::Help); }
    std::vector<std::string> notes() const { return children(Severity::Note); }
    std::string dump() const { return TypeDumper(sources).dump(module); }

    /// All errors, one per line, for failure messages.
    std::string all() const {
        std::string out;
        for (const Diagnostic& d : diags.diagnostics()) out += d.message + "\n";
        return out;
    }
};

std::unique_ptr<Checked> check(const std::string& text) {
    auto c = std::make_unique<Checked>();
    FileID file = c->sources.addBuffer("test.adr", text);
    Lexer lexer(c->sources, file, c->diags);
    Parser parser(lexer.lexAll(), c->ast, c->diags);
    c->module = parser.parseModule();
    EXPECT_FALSE(c->diags.hasErrors()) << "syntax error in test input:\n" << c->all();
    addPrelude(c->module, c->sources, c->ast, c->diags);
    Resolver(c->symbols, c->diags, c->sources).resolve(c->module);
    EXPECT_FALSE(c->diags.hasErrors()) << "resolver error in test input:\n" << c->all();
    c->checker = std::make_unique<TypeChecker>(c->types, c->diags, c->sources, &c->ast, &c->symbols);
    c->checker->check(c->module);
    return c;
}

/// Check a single function body (indented under `fn main() -> void:`).
std::unique_ptr<Checked> body(const std::string& b) { return check("fn main() -> void:\n" + b); }

bool contains(const std::vector<std::string>& list, const std::string& needle) {
    for (const std::string& s : list)
        if (s.find(needle) != std::string::npos) return true;
    return false;
}
bool contains(const std::string& text, const std::string& needle) { return text.find(needle) != std::string::npos; }

#define EXPECT_CLEAN(c) EXPECT_TRUE((c)->errors().empty()) << (c)->all()
#define EXPECT_ERROR(c, text) \
    EXPECT_TRUE(contains((c)->errors(), text)) << "missing error: " << text << "\ngot:\n" << (c)->all()

} // namespace

// ---- interning ----

TEST(TypeTest, TypesAreInterned) {
    TypeContext t;
    EXPECT_EQ(t.list(t.intType()), t.list(t.intType()));
    EXPECT_NE(t.list(t.intType()), t.list(t.floatType()));
    EXPECT_EQ(t.intN(64, true), t.intType());
    EXPECT_NE(t.intN(64, false), t.intType());
    EXPECT_EQ(t.optional(t.optional(t.intType())), t.optional(t.intType()));
    EXPECT_EQ(t.list(t.optional(t.stringType()))->str(), "list[string?]");
    EXPECT_EQ(t.intN(8, false)->str(), "uint{8}");
    EXPECT_EQ(t.floatN(32)->str(), "float{32}");
}

TEST(TypeTest, MapsAndSetsAreInternedByOrdering) {
    TypeContext t;
    EXPECT_EQ(t.map(t.stringType(), t.intType(), false), t.map(t.stringType(), t.intType(), false));
    EXPECT_NE(t.map(t.stringType(), t.intType(), false), t.map(t.stringType(), t.intType(), true));
    EXPECT_NE(t.set(t.intType(), false), t.set(t.intType(), true));
    EXPECT_NE(static_cast<const void*>(t.set(t.intType(), false)), t.list(t.intType()));
    EXPECT_EQ(t.map(t.stringType(), t.list(t.intType()), true)->str(), "map{ordered}[string, list[int]]");
    EXPECT_EQ(t.set(t.floatType(), false)->str(), "set[float]");
    EXPECT_EQ(t.map(t.intType(), t.boolType(), false)->keyType(), t.intType());
    EXPECT_EQ(t.set(t.intType(), false)->keyType(), t.intType());
}

// ---- inference ----

TEST(TypeCheckerTest, InfersLocalTypes) {
    auto c = body("    a = 1\n    b = 2.5\n    s = \"hi\"\n    ok = true\n    xs = [1, 2]\n"
                  "    ys: list[float] = []\n    v = xs{0:1}\n    print(a, b, s, ok, xs, ys, v)\n");
    EXPECT_CLEAN(c);
    std::string d = c->dump();
    EXPECT_TRUE(contains(d, "a: int"));
    EXPECT_TRUE(contains(d, "b: float"));
    EXPECT_TRUE(contains(d, "s: string"));
    EXPECT_TRUE(contains(d, "ok: bool"));
    EXPECT_TRUE(contains(d, "xs: list[int]"));
    EXPECT_TRUE(contains(d, "ys: list[float]"));
    EXPECT_TRUE(contains(d, "v: view[int]"));
}

TEST(TypeCheckerTest, InfersLoopAndCaseBindings) {
    auto c = body("    xs = [\"a\"]\n    for x in xs:\n        print(x)\n    for i, y in enumerate(xs):\n"
                  "        print(i, y)\n    for k in range(3):\n        print(k)\n"
                  "    m: int? = none\n    match m:\n        case none:\n            pass\n        case v:\n"
                  "            print(v)\n");
    EXPECT_CLEAN(c);
    std::string d = c->dump();
    EXPECT_TRUE(contains(d, "for x: string"));
    EXPECT_TRUE(contains(d, "for i: int"));
    EXPECT_TRUE(contains(d, "for y: string"));
    EXPECT_TRUE(contains(d, "for k: int"));
    EXPECT_TRUE(contains(d, "case v: int")) << d;
}

TEST(TypeCheckerTest, IntDivisionStaysInt) {
    auto c = body("    h = 7 / 2\n    f = 7.0 / 2\n    print(h, f)\n");
    EXPECT_CLEAN(c);
    EXPECT_TRUE(contains(c->dump(), "h: int"));
    EXPECT_TRUE(contains(c->dump(), "f: float"));
}

TEST(TypeCheckerTest, LiteralsAdaptToContext) {
    auto c = body("    f: float = 1\n    small: int{8} = -128\n    u: uint{8} = 255\n    fs: list[float] = [1, 2.5]\n"
                  "    g = f * 2\n    print(f, small, u, fs, g)\n");
    EXPECT_CLEAN(c);
    EXPECT_TRUE(contains(c->dump(), "g: float"));
}

TEST(TypeCheckerTest, LiteralOutOfRange) {
    auto c = body("    a: int{8} = 128\n    b: uint{8} = -1\n    print(a, b)\n");
    EXPECT_ERROR(c, "128 doesn't fit in `int{8}`");
    EXPECT_ERROR(c, "-1 doesn't fit in `uint{8}`");
}

TEST(TypeCheckerTest, NoImplicitNumericConversions) {
    auto c = check("fn half(x: float) -> float:\n    return x / 2\n"
                   "fn main() -> void:\n    n = 3\n    f = 1.5\n    print(n + f)\n    print(half(n))\n");
    EXPECT_ERROR(c, "`+` can't be used on `int` and `float`");
    EXPECT_ERROR(c, "argument 1 (`x`) should be `float`, but it's `int`");
    EXPECT_TRUE(contains(c->helps(), "write `float(...)` to convert"));
}

TEST(TypeCheckerTest, EmptyListAndNoneNeedContext) {
    auto c = body("    xs = []\n    n = none\n    print(xs, n)\n");
    EXPECT_ERROR(c, "can't tell what type of list `xs` is from `[]`");
    EXPECT_ERROR(c, "can't tell what type `n` should have from `none`");
}

TEST(TypeCheckerTest, NoneOnlyForOptionals) {
    auto c = body("    x: int = none\n    print(x)\n");
    EXPECT_ERROR(c, "should be `int`, which can't be `none`");
}

TEST(TypeCheckerTest, OptionalWrapsAndNeedsMatch) {
    auto c = check("class Node:\n    value: int = 0\n"
                   "fn main() -> void:\n    a: Node? = Node()\n    print(a.value)\n    n: int = a\n");
    EXPECT_ERROR(c, "this might be `none`, so `.value` can't be used on it directly");
    EXPECT_ERROR(c, "should be `int`, but it's `Node?`");
}

TEST(TypeCheckerTest, StringConcatenation) {
    auto c = body("    s = \"a\" + \"b\"\n    t = \"n = \" + 3\n    print(s, t)\n");
    EXPECT_ERROR(c, "`+` joins two strings, but this is `int`");
    EXPECT_TRUE(contains(c->helps(), "convert it with `str(...)`"));
}

TEST(TypeCheckerTest, ConditionsMustBeBool) {
    auto c = body("    xs = [1]\n    if xs:\n        pass\n    while 1:\n        pass\n    print(not 3)\n");
    EXPECT_ERROR(c, "an `if` condition must be a `bool`, but this is `list[int]`");
    EXPECT_ERROR(c, "a `while` condition must be a `bool`, but this is `int`");
    EXPECT_ERROR(c, "`not` needs a `bool`, but this is `int`");
    EXPECT_TRUE(contains(c->helps(), "write `len(x) > 0`"));
}

TEST(TypeCheckerTest, NotBindsTighterThanComparison) {
    auto c = body("    x = 1\n    print(not x == 1)\n");
    EXPECT_ERROR(c, "`not` needs a `bool`, but this is `int`");
}

TEST(TypeCheckerTest, ComparisonChains) {
    auto c = body("    i = 2\n    n = 5\n    print(0 <= i < n)\n    print(0 < \"a\" < 2)\n");
    EXPECT_ERROR(c, "can't compare `int` with `string`");
    EXPECT_ERROR(c, "can't compare `string` with `int`");
}

TEST(TypeCheckerTest, OptionalsCantBeCompared) {
    auto c = body("    x: int? = none\n    print(x == none)\n");
    EXPECT_ERROR(c, "optionals can't be compared with `==`");
}

TEST(TypeCheckerTest, LogicalOperatorsNeedBool) {
    auto c = body("    print(1 and true)\n");
    EXPECT_ERROR(c, "`and` needs `bool` values, but this is `int`");
}

// ---- returns ----

TEST(TypeCheckerTest, MissingReturn) {
    auto c = check("fn f(x: int) -> int:\n    if x > 0:\n        return 1\n");
    EXPECT_ERROR(c, "`f` doesn't return a value on every path");
}

TEST(TypeCheckerTest, ReturnOnEveryPathIsAccepted) {
    auto c = check("fn a(x: int) -> int:\n    if x > 0:\n        return 1\n    elif x < 0:\n        return -1\n"
                   "    else:\n        return 0\n"
                   "fn b() -> int:\n    while true:\n        pass\n"
                   "fn c(x: bool) -> int:\n    match x:\n        case true:\n            return 1\n"
                   "        case false:\n            return 0\n"
                   "fn d() -> int:\n    panic(\"never\")\n"
                   "fn e() -> int raises ValueError:\n    raise ValueError(\"bad\")\n");
    EXPECT_CLEAN(c);
}

TEST(TypeCheckerTest, WhileTrueWithBreakCanFallThrough) {
    auto c = check("fn b() -> int:\n    while true:\n        break\n");
    EXPECT_ERROR(c, "`b` doesn't return a value on every path");
}

TEST(TypeCheckerTest, ReturnValueChecks) {
    auto c = check("fn v() -> void:\n    return 1\nfn i() -> int:\n    return\nfn s() -> string:\n    return 3\n");
    EXPECT_ERROR(c, "`v` returns `void`, so `return` can't have a value");
    EXPECT_ERROR(c, "`i` must return `int`, so `return` needs a value");
    EXPECT_ERROR(c, "the return value of `s` should be `string`, but it's `int`");
}

TEST(TypeCheckerTest, UnreachableCodeWarning) {
    auto c = check("fn f() -> int:\n    return 1\n    print(2)\n");
    EXPECT_TRUE(contains(c->warnings(), "this code is never reached"));
}

TEST(TypeCheckerTest, VoidValueCantBeStored) {
    auto c = check("fn g() -> void:\n    pass\nfn main() -> void:\n    x = g()\n    print(x)\n");
    EXPECT_ERROR(c, "this produces no value (`void`), so it can't be stored in `x`");
}

TEST(TypeCheckerTest, UnusedExpressionValue) {
    auto c = body("    x = 1\n    x == 2\n");
    EXPECT_TRUE(contains(c->warnings(), "this expression's value is never used"));
    EXPECT_TRUE(contains(c->helps(), "did you mean `=`"));
}

// ---- indexing and builtins ----

TEST(TypeCheckerTest, IndexAndSliceTypes) {
    auto c = body("    xs = [1, 2, 3]\n    a = xs[0]\n    b = xs[1:]\n    v = xs{1:}\n    w = v[0:1]\n"
                  "    s = \"hey\"\n    ch = s[0]\n    t = s[1:]\n    print(a, b, v, w, ch, t)\n");
    EXPECT_CLEAN(c);
    std::string d = c->dump();
    EXPECT_TRUE(contains(d, "a: int"));
    EXPECT_TRUE(contains(d, "b: list[int]"));
    EXPECT_TRUE(contains(d, "v: view[int]"));
    EXPECT_TRUE(contains(d, "w: list[int]"));
    EXPECT_TRUE(contains(d, "ch: string"));
    EXPECT_TRUE(contains(d, "t: string"));
}

TEST(TypeCheckerTest, IndexErrors) {
    auto c = body("    xs = [1]\n    print(xs[\"a\"])\n    n = 3\n    print(n[0])\n    s = \"x\"\n    s[0] = \"y\"\n");
    EXPECT_ERROR(c, "an index must be an integer, but this is `string`");
    EXPECT_ERROR(c, "can't index into `int`");
    EXPECT_ERROR(c, "strings can't be modified");
}

TEST(TypeCheckerTest, BuiltinSignatures) {
    auto c = body("    xs = [1]\n    xs.append(\"a\")\n    n = len(3)\n    r = range(3)\n    q = sqrt(n)\n"
                  "    p: int = xs.pop()\n    print(n, r, q, p, min(1, 2.5), max(xs))\n    print(print())\n");
    EXPECT_ERROR(c, "argument 1 (`x`) should be `int`, but it's `string`");
    EXPECT_ERROR(c, "`int` has no length");
    EXPECT_ERROR(c, "`range(...)` can only be used directly in a `for` loop");
    EXPECT_ERROR(c, "`sqrt` needs a `float`, but this is `int`");
    EXPECT_ERROR(c, "there's nothing to print");
    EXPECT_FALSE(contains(c->errors(), "min")) << c->all(); // literals adapt: min(1, 2.5) is float
}

TEST(TypeCheckerTest, Conversions) {
    auto c = body("    a = int(3.9)\n    b = float(10)\n    c = int{32}(a)\n    d = str(a)\n    e = string(a)\n"
                  "    print(a, b, c, d, e)\n");
    EXPECT_ERROR(c, "`string` is a type and can't be called");
    std::string d = c->dump();
    EXPECT_TRUE(contains(d, "a: int"));
    EXPECT_TRUE(contains(d, "b: float"));
    EXPECT_TRUE(contains(d, "c: int{32}"));
    EXPECT_TRUE(contains(d, "d: string"));
}

TEST(TypeCheckerTest, FloatLiteralsConvertToInt) {
    // A float literal is converted from `float`, not checked as an `int`.
    auto c = body("    a = int(3.9)\n    b = int(-2.5)\n    c = int{8}(1.5)\n    d = uint(7)\n    print(a, b, c, d)\n");
    EXPECT_CLEAN(c);
    EXPECT_TRUE(contains(c->dump(), "c: int{8}"));
}

TEST(TypeCheckerTest, MathBuiltinsKeepFloatLiteralsFloat) {
    auto c =
        body("    a = abs(-2.5)\n    b = abs(-3)\n    c = min(1.5, 0.5)\n    d = max(2, 7)\n    e = pow(2.0, 0.5)\n"
             "    print(a, b, c, d, e)\n");
    EXPECT_CLEAN(c);
    std::string d = c->dump();
    EXPECT_TRUE(contains(d, "a: float"));
    EXPECT_TRUE(contains(d, "b: int"));
    EXPECT_TRUE(contains(d, "c: float"));
    EXPECT_TRUE(contains(d, "d: int"));
    EXPECT_TRUE(contains(d, "e: float"));
}

TEST(TypeCheckerTest, MixedSizesNeedConversion) {
    auto c = body("    small: int{32} = 7\n    big = 9\n    print(small + big)\n    print(small + 1)\n");
    EXPECT_ERROR(c, "`+` can't be used on `int{32}` and `int`");
    EXPECT_EQ(c->errors().size(), 1u) << c->all();
}

// ---- match ----

TEST(TypeCheckerTest, MatchIntNeedsWildcard) {
    auto c = body("    x = 1\n    match x:\n        case 0:\n            pass\n        case 1:\n            pass\n");
    EXPECT_ERROR(c, "this `match` doesn't handle every possible `int` value");
    EXPECT_TRUE(contains(c->helps(), "add `case _:`"));
}

TEST(TypeCheckerTest, MatchBoolTrueAndFalseIsExhaustive) {
    auto c = body("    match true:\n        case true:\n            pass\n        case false:\n            pass\n");
    EXPECT_CLEAN(c);
    auto d = body("    match true:\n        case true:\n            pass\n");
    EXPECT_ERROR(d, "doesn't handle every possible `bool` value");
    EXPECT_TRUE(contains(d->helps(), "add `case false:`"));
}

TEST(TypeCheckerTest, MatchCaseTypeAndDuplicates) {
    auto c =
        body("    s = \"a\"\n    match s:\n        case \"a\":\n            pass\n        case 1:\n            pass\n"
             "        case \"a\":\n            pass\n        case _:\n            pass\n");
    EXPECT_ERROR(c, "this case should be `string`, but it's `int`");
    EXPECT_ERROR(c, "this value is already handled");
}

TEST(TypeCheckerTest, MatchConstCase) {
    auto c = check("const LIMIT = 10\nfn main() -> void:\n    x = 3\n    match x:\n        case LIMIT:\n"
                   "            pass\n        case _:\n            pass\n");
    EXPECT_CLEAN(c);
}

TEST(TypeCheckerTest, MatchUnreachableAfterWildcard) {
    auto c = body("    x = 1\n    match x:\n        case _:\n            pass\n        case 2:\n            pass\n");
    EXPECT_TRUE(contains(c->warnings(), "this case is never reached"));
}

TEST(TypeCheckerTest, MatchOnFloatIsAnError) {
    auto c = body("    match 1.5:\n        case _:\n            pass\n");
    EXPECT_ERROR(c, "`match` works on `int`, `string`, `bool`, optionals and class instances, not `float`");
}

TEST(TypeCheckerTest, MatchOptional) {
    auto c = body("    x: int? = none\n    match x:\n        case v:\n            print(v)\n");
    EXPECT_ERROR(c, "this `match` doesn't handle every possible `int?` value");
    EXPECT_TRUE(contains(c->helps(), "add `case none:`"));
}

// ---- deep final ----

TEST(TypeCheckerTest, FinalParamCantBeModified) {
    auto c = check("fn f(final xs: list[int]) -> void:\n    xs.append(1)\n    xs[0] = 2\n    xs.pop()\n");
    EXPECT_ERROR(c, "`xs` is a `final` parameter, so it can't be changed by `append`");
    EXPECT_ERROR(c, "`xs` is a `final` parameter, so it can't be modified");
    EXPECT_ERROR(c, "`xs` is a `final` parameter, so it can't be changed by `pop`");
}

TEST(TypeCheckerTest, FinalIsDeep) {
    auto c = check("class Box:\n    items: list[int]\n    fn __init__(self) -> void:\n        self.items = []\n"
                   "fn f(final b: Box) -> void:\n    b.items.append(1)\n    b.items = []\n");
    EXPECT_ERROR(c, "`b.items` is part of `b`, which is a `final` parameter, so it can't be changed by `append`");
    EXPECT_ERROR(c, "`b` is a `final` parameter, so it can't be modified");
}

TEST(TypeCheckerTest, FinalLocalAndConst) {
    auto c = body("    final xs = [1]\n    xs.append(2)\n");
    EXPECT_ERROR(c, "`xs` is final, so it can't be changed by `append`");
}

TEST(TypeCheckerTest, FinalCantBePassedToNonFinalParam) {
    auto c = check("fn g(xs: list[int]) -> void:\n    pass\nfn h(final xs: list[int]) -> void:\n    pass\n"
                   "fn c(copy xs: list[int]) -> void:\n    pass\n"
                   "fn f(final xs: list[int]) -> void:\n    g(xs)\n    h(xs)\n    c(xs)\n    g(copy(xs))\n");
    EXPECT_EQ(c->errors().size(), 1u) << c->all();
    EXPECT_ERROR(c, "`xs` is a `final` parameter, but argument 1 (`xs`) of `g` isn't `final`");
    EXPECT_TRUE(contains(c->helps(), "declare it as `final xs: list[int]`"));
}

TEST(TypeCheckerTest, FinalNeedsFinalSelfMethods) {
    auto c = check("class C:\n    n: int = 0\n    fn get(final self) -> int:\n        return self.n\n"
                   "    fn bump(self) -> void:\n        self.n = self.n + 1\n"
                   "fn f(final c: C) -> int:\n    c.bump()\n    return c.get()\n");
    EXPECT_EQ(c->errors().size(), 1u) << c->all();
    EXPECT_ERROR(c, "`c` is a `final` parameter, so it can't call `bump`, which may modify it");
    EXPECT_TRUE(contains(c->helps(), "declare it with `final self`"));
}

TEST(TypeCheckerTest, FinalSelfIsReadOnly) {
    auto c = check("class C:\n    n: int = 0\n    fn get(final self) -> int:\n        self.n = 1\n        return 0\n");
    EXPECT_ERROR(c, "`self` is read-only in this method (it takes `final self`), so it can't be modified");
}

TEST(TypeCheckerTest, AliasOfFinalIsReadOnly) {
    auto c = check("fn f(final xs: list[int]) -> void:\n    ys = xs\n    ys.append(1)\n"
                   "    for row in [xs]:\n        pass\n");
    EXPECT_ERROR(c, "`ys` refers to a final value, so it can't be changed by `append`");
    EXPECT_ERROR(c, "can't be put in a list that allows modification");
}

TEST(TypeCheckerTest, FinalCantEscapeThroughReturnOrStore) {
    auto c = check("class Box:\n    items: list[int]\n    fn __init__(self, final xs: list[int]) -> void:\n"
                   "        self.items = xs\n"
                   "fn f(final xs: list[int]) -> list[int]:\n    return xs\n"
                   "fn g(final xs: list[int]) -> list[int]:\n    return copy(xs)\n");
    EXPECT_ERROR(c, "`xs` is a `final` parameter, so it can't be stored here");
    EXPECT_ERROR(c, "`xs` is a `final` parameter, so it can't be returned");
    EXPECT_EQ(c->errors().size(), 2u) << c->all();
}

TEST(TypeCheckerTest, LoopOverFinalGivesReadOnlyElements) {
    auto c = check("fn f(final grid: list[list[int]]) -> void:\n    for row in grid:\n        row.append(1)\n");
    EXPECT_ERROR(c, "`row` refers to a final value, so it can't be changed by `append`");
}

TEST(TypeCheckerTest, CopyParamOnPlainValueWarns) {
    auto c = check("fn f(copy n: int) -> void:\n    print(n)\n");
    EXPECT_TRUE(contains(c->warnings(), "`copy` has no effect on `int` parameters"));
}

TEST(TypeCheckerTest, StructSelfIsReadOnlyWithoutRef) {
    auto c = check("struct P:\n    x: int\n    fn bad(self) -> void:\n        self.x = 1\n"
                   "    fn good(ref self) -> void:\n        self.x = 1\n");
    EXPECT_EQ(c->errors().size(), 1u) << c->all();
    EXPECT_ERROR(c, "`self` is read-only in struct methods, so it can't be modified");
    EXPECT_TRUE(contains(c->helps(), "write `ref self`"));
}

TEST(TypeCheckerTest, RefSelfNeedsAPlace) {
    auto c = check("struct P:\n    x: int\n    fn grow(ref self) -> void:\n        self.x = self.x + 1\n"
                   "fn main() -> void:\n    p = P(1)\n    p.grow()\n    P(2).grow()\n");
    EXPECT_EQ(c->errors().size(), 1u) << c->all();
    EXPECT_ERROR(c, "`grow` takes `ref self`, so it needs a variable, field or element");
}

// ---- ref ----

TEST(TypeCheckerTest, RefRules) {
    auto c = check("fn inc(ref n: int) -> void:\n    n = n + 1\nfn two(ref a: int, b: int) -> void:\n    pass\n"
                   "fn f(final xs: list[int]) -> void:\n    x = 1\n    inc(x)\n    inc(ref x)\n    two(ref x, x)\n"
                   "    inc(ref xs[0])\n    print(1, ref x)\n");
    EXPECT_ERROR(c, "argument 1 (`n`) is a `ref` parameter, so the call must say `ref` too");
    EXPECT_ERROR(c, "`x` is already passed as `ref` in this call, so it can't be passed again");
    EXPECT_ERROR(c, "`xs[0]` is part of `xs`, which is a `final` parameter, so it can't be passed as `ref`");
    EXPECT_ERROR(c, "`print` doesn't take `ref` arguments");
}

TEST(TypeCheckerTest, RefTypesMustMatchExactly) {
    auto c = check("fn inc(ref n: int) -> void:\n    pass\nfn main() -> void:\n    s: int{32} = 1\n    inc(ref s)\n");
    EXPECT_ERROR(c, "is `ref int`, so it must be exactly `int`, but this is `int{32}`");
}

TEST(TypeCheckerTest, RefNotAllowedOnPlainParam) {
    auto c = check("fn f(n: int) -> void:\n    pass\nfn main() -> void:\n    x = 1\n    f(ref x)\n");
    EXPECT_ERROR(c, "argument 1 (`n`) isn't a `ref` parameter, so `ref` isn't allowed here");
}

TEST(TypeCheckerTest, SpawnCantTakeRef) {
    auto c = check("fn inc(ref n: int) -> void:\n    pass\nfn main() -> void:\n    x = 1\n    with threads:\n"
                   "        spawn inc(ref x)\n");
    EXPECT_ERROR(c, "a spawned call can't take `ref` arguments");
}

// ---- consts ----

TEST(TypeCheckerTest, ConstantsFold) {
    auto c = check("const A = 2 + 3 * 4\nconst B = A << 2\nconst NAME = \"al\" + \"der\"\nconst ON = A > 10 and true\n"
                   "const BITS = 32\nx: int{BITS} = 5\n");
    EXPECT_CLEAN(c);
    auto value = [&](const char* name) -> std::string {
        for (Node* item : c->module->items)
            if (auto* d = llvm::dyn_cast<VarDeclStmt>(item); d && d->name == name) {
                const ConstValue* v = c->checker->constValue(d->symbol);
                return v ? v->str() : "<none>";
            }
        return "<missing>";
    };
    EXPECT_EQ(value("A"), "14");
    EXPECT_EQ(value("B"), "56");
    EXPECT_EQ(value("NAME"), "\"alder\"");
    EXPECT_EQ(value("ON"), "true");
    EXPECT_TRUE(contains(c->dump(), "x: int{32}"));
}

TEST(TypeCheckerTest, ConstantErrors) {
    auto c = check("fn f() -> int:\n    return 1\nconst A = f()\nconst B = 1 / 0\nconst C = 7\nx: int{C} = 1\n");
    EXPECT_FALSE(contains(c->errors(), "`A` can't be computed at compile time")); // functions can be called
    EXPECT_ERROR(c, "`B` can't be computed at compile time");                     // division by zero
    EXPECT_ERROR(c, "`int` sizes can be 8, 16, 32 or 64, not 7");
}

// ---- classes and structs ----

TEST(TypeCheckerTest, ConstructorsAndMembers) {
    auto c = check(
        "class Animal:\n    name: string\n    fn __init__(self, name: string) -> void:\n"
        "        self.name = name\n    fn speak(self) -> string:\n        return self.name\n"
        "struct Vec:\n    x: float\n    y: float = 0.0\n"
        "fn main() -> void:\n    a = Animal(\"rex\")\n    s = a.speak()\n    v = Vec(1.0)\n    w = Vec(1.0, 2.0)\n"
        "    print(s, v.x + w.y)\n    Animal(3)\n    Vec()\n    print(a.nme)\n    a.speak(1)\n");
    EXPECT_ERROR(c, "argument 1 (`name`) should be `string`, but it's `int`");
    EXPECT_ERROR(c, "`Vec` takes 1 to 2 arguments, but 0 were given");
    EXPECT_ERROR(c, "`Animal` has no member `nme`");
    EXPECT_TRUE(contains(c->helps(), "did you mean `name`?"));
    EXPECT_ERROR(c, "`speak` takes 0 arguments, but 1 was given");
    EXPECT_TRUE(contains(c->dump(), "s: string"));
}

TEST(TypeCheckerTest, StructCantContainItself) {
    auto c = check("struct S:\n    inner: S\n");
    EXPECT_ERROR(c, "a struct can't contain itself");
}

TEST(TypeCheckerTest, UpcastsToBaseAndInterface) {
    auto c = check("interface Speaker:\n    fn speak(self) -> string\n"
                   "class Animal{Speaker}:\n    fn speak(self) -> string:\n        return \"...\"\n"
                   "class Dog(Animal):\n    pass\nclass Rock:\n    pass\n"
                   "fn talk(s: Speaker) -> string:\n    return s.speak()\n"
                   "fn main() -> void:\n    a: Animal = Dog()\n    print(talk(Dog()), a)\n    talk(Rock())\n"
                   "    d: Dog = Animal()\n");
    EXPECT_ERROR(c, "argument 1 (`s`) should be `Speaker`, but it's `Rock`");
    EXPECT_ERROR(c, "the value of `d` should be `Dog`, but it's `Animal`");
    EXPECT_EQ(c->errors().size(), 2u) << c->all();
}

TEST(TypeCheckerTest, ErrorClassesAndExcept) {
    auto c = check("class ParseError(Error):\n    pass\n"
                   "fn f() -> void raises ParseError:\n    raise ParseError(\"bad\")\n"
                   "fn g() -> void:\n    try:\n        f()\n    except ParseError as e:\n        print(e.message)\n"
                   "    raise 3\n");
    EXPECT_ERROR(c, "`raise` needs an error object");
    EXPECT_EQ(c->errors().size(), 1u) << c->all();
    EXPECT_TRUE(contains(c->dump(), "except e: ParseError"));
}

TEST(TypeCheckerTest, StaticMembers) {
    auto c =
        check("class C:\n    static count: int = 0\n    static fn make() -> C:\n        return C()\n"
              "fn main() -> void:\n    C.count = C.count + 1\n    x = C.make()\n    print(x)\n    C.count = \"a\"\n");
    EXPECT_ERROR(c, "the assigned value should be `int`, but it's `string`");
    EXPECT_EQ(c->errors().size(), 1u) << c->all();
}

TEST(TypeCheckerTest, ListMethods) {
    auto c = body("    xs = [1]\n    xs.append(2)\n    n = xs.pop() + xs.pop(0)\n    print(xs.len, n)\n");
    EXPECT_ERROR(c, "`list[int]` has no member `len`");
    EXPECT_TRUE(contains(c->helps(), "`len` is a function, as in Python: write `len(xs)`"));
    EXPECT_TRUE(contains(c->dump(), "n: int"));
    EXPECT_EQ(c->errors().size(), 1u) << c->all();
    auto v = body("    xs = [1]\n    v = xs{:}\n    v.append(2)\n");
    EXPECT_ERROR(v, "a view can't append: it has a fixed size");
}

TEST(TypeCheckerTest, TypeUsedAsValue) {
    auto c = body("    x = int\n    print(x)\n");
    EXPECT_ERROR(c, "`int` is a type, not a value");
}

TEST(TypeCheckerTest, ThreadsAndChannels) {
    auto c = check("fn work(n: int) -> int:\n    return n * 2\n"
                   "fn main() -> void:\n    t = spawn work(3)\n    r = t.join()\n    ch = channel[int]()\n"
                   "    ch.send(1)\n    ch.close()\n    print(r, t.done)\n");
    EXPECT_CLEAN(c);
    std::string d = c->dump();
    EXPECT_TRUE(contains(d, "t: thread[int]"));
    EXPECT_TRUE(contains(d, "r: int"));
    EXPECT_TRUE(contains(d, "ch: channel[int]"));
}

// ---- compound assignment ----

TEST(TypeCheckerTest, CompoundAssignment) {
    auto c = body(
        "    x = 1\n    x += 2\n    x <<= 1\n    x >>>= 1\n    f = 1.5\n    f /= 2\n    s = \"a\"\n    s += \"b\"\n"
        "    xs = [1]\n    xs += [2, 3]\n    print(x, f, s, xs)\n");
    EXPECT_CLEAN(c);
}

TEST(TypeCheckerTest, CompoundAssignmentErrors) {
    auto c = check("fn g(final ys: list[int]) -> void:\n    ys += [1]\n"
                   "fn main() -> void:\n    final k = 1\n    k += 1\n    f = 1.5\n    n = 2\n    f += n\n"
                   "    xs = [1]\n    xs += [\"a\"]\n    s = \"x\"\n    s[0] += \"y\"\n");
    EXPECT_ERROR(c, "`ys` is a `final` parameter, so it can't be extended with `+=`");
    EXPECT_ERROR(c, "`k` is final and can't be reassigned");
    EXPECT_ERROR(c, "`+` can't be used on `float` and `int`");
    EXPECT_ERROR(c, "list element 1 should be `int`, but it's `string`");
    EXPECT_ERROR(c, "strings can't be modified");
}

TEST(TypeCheckerTest, RangeOnlyAsTheLoopIterableItself) {
    auto c = body("    for x in [range(3)]:\n        print(x)\n");
    EXPECT_ERROR(c, "`range(...)` can only be used directly in a `for` loop");
}
