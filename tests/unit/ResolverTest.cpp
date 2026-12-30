#include "sema/Resolver.h"

#include "basic/Diagnostic.h"
#include "basic/SourceManager.h"
#include "lex/Lexer.h"
#include "parse/ASTPrinter.h"
#include "parse/Parser.h"
#include "sema/Prelude.h"

#include <gtest/gtest.h>
#include <llvm/Support/Casting.h>

using namespace alder;
using llvm::cast;

namespace {

struct Resolved {
    SourceManager sources;
    DiagnosticEngine diags{sources};
    ASTContext ast;
    SymbolTable symbols;
    ModuleNode* module = nullptr;

    std::vector<std::string> messages(Severity severity) const {
        std::vector<std::string> out;
        for (const Diagnostic& d : diags.diagnostics())
            if (d.severity == severity) out.push_back(d.message);
        return out;
    }
    std::vector<std::string> errors() const { return messages(Severity::Error); }
    std::vector<std::string> warnings() const { return messages(Severity::Warning); }

    /// Every help line attached to any diagnostic.
    std::vector<std::string> helps() const {
        std::vector<std::string> out;
        for (const Diagnostic& d : diags.diagnostics())
            for (const Diagnostic& c : d.children)
                if (c.severity == Severity::Help) out.push_back(c.message);
        return out;
    }
    std::vector<std::string> notes() const {
        std::vector<std::string> out;
        for (const Diagnostic& d : diags.diagnostics())
            for (const Diagnostic& c : d.children)
                if (c.severity == Severity::Note) out.push_back(c.message);
        return out;
    }

    FuncDecl* fn(const std::string& name) const {
        for (Node* item : module->items)
            if (auto* f = llvm::dyn_cast<FuncDecl>(item); f && f->name == name) return f;
        return nullptr;
    }
};

std::unique_ptr<Resolved> resolve(const std::string& text) {
    auto r = std::make_unique<Resolved>();
    FileID file = r->sources.addBuffer("test.adr", text);
    Lexer lexer(r->sources, file, r->diags);
    Parser parser(lexer.lexAll(), r->ast, r->diags);
    r->module = parser.parseModule();
    EXPECT_FALSE(r->diags.hasErrors()) << "syntax error in test input:\n" << text;
    addPrelude(r->module, r->sources, r->ast, r->diags);
    Resolver(r->symbols, r->diags, r->sources).resolve(r->module);
    return r;
}

/// Resolve a single function body (indented under `fn main() -> void:`).
std::unique_ptr<Resolved> resolveBody(const std::string& body) { return resolve("fn main() -> void:\n" + body); }

bool contains(const std::vector<std::string>& list, const std::string& needle) {
    for (const std::string& s : list)
        if (s.find(needle) != std::string::npos) return true;
    return false;
}

} // namespace

// ---- declare vs assign ----

TEST(ResolverTest, FirstAssignmentDeclares) {
    auto r = resolveBody("    x = 1\n    x = 2\n    print(x)\n");
    ASSERT_TRUE(r->errors().empty());
    auto& stmts = r->fn("main")->body->stmts;
    auto* first = cast<AssignStmt>(stmts[0]);
    auto* second = cast<AssignStmt>(stmts[1]);
    EXPECT_TRUE(first->declares);
    EXPECT_FALSE(second->declares);
    EXPECT_EQ(cast<NameExpr>(second->target)->symbol, first->declared);
    auto* use = cast<NameExpr>(cast<CallExpr>(cast<ExprStmt>(stmts[2])->expr)->args[0].value);
    EXPECT_EQ(use->symbol, first->declared);
    EXPECT_EQ(first->declared->kind, SymbolKind::Local);
}

TEST(ResolverTest, AssignmentInBlockUpdatesOuterVariable) {
    auto r = resolveBody("    total = 0\n    for x in [1, 2]:\n        total = total + x\n    print(total)\n");
    EXPECT_TRUE(r->errors().empty());
    EXPECT_TRUE(r->warnings().empty());
    auto* loop = cast<ForStmt>(r->fn("main")->body->stmts[1]);
    auto* inner = cast<AssignStmt>(loop->body->stmts[0]);
    EXPECT_FALSE(inner->declares);
}

TEST(ResolverTest, BlockVariablesEndWithTheirBlock) {
    auto r = resolveBody("    if true:\n        inner = 1\n    print(inner)\n");
    ASSERT_EQ(r->errors().size(), 1u);
    EXPECT_EQ(r->errors()[0], "`inner` is not defined");
    EXPECT_TRUE(contains(r->notes(), "inside the `if` block, and only exists until that block ends"));
    EXPECT_TRUE(r->warnings().empty()); // explained by the note; no "never read" warning too
}

TEST(ResolverTest, SiblingBlocksCanReuseNames) {
    auto r = resolveBody("    for i in range(3):\n        print(i)\n    for i in range(3):\n        print(i)\n"
                         "    if true:\n        t = 1\n        print(t)\n    else:\n        t = 2\n        print(t)\n");
    EXPECT_TRUE(r->errors().empty());
}

TEST(ResolverTest, GlobalsAreAssignedFromFunctions) {
    auto r = resolve("count = 0\nfn bump() -> void:\n    count = count + 1\n");
    EXPECT_TRUE(r->errors().empty());
    auto* global = cast<AssignStmt>(r->module->items[0]);
    EXPECT_TRUE(global->declares);
    EXPECT_EQ(global->declared->kind, SymbolKind::Global);
    auto* inner = cast<AssignStmt>(r->fn("bump")->body->stmts[0]);
    EXPECT_FALSE(inner->declares);
    EXPECT_EQ(cast<NameExpr>(inner->target)->symbol, global->declared);
}

TEST(ResolverTest, OldListFunctionsPointToMethods) {
    auto r = resolveBody("    xs = [1]\n    append(xs, 2)\n    pop(xs)\n");
    EXPECT_EQ(r->errors(), (std::vector<std::string>{"`append` is not defined", "`pop` is not defined"}));
    EXPECT_TRUE(contains(r->helps(), "`append` is a list method: write `xs.append(x)`"));
    EXPECT_TRUE(contains(r->helps(), "`pop` is a list method: write `xs.pop()` or `xs.pop(i)`"));
}

TEST(ResolverTest, BuiltinFunctionNamesCanBeReusedWithAWarning) {
    auto r = resolveBody("    max = 0\n    print(max)\n");
    EXPECT_TRUE(r->errors().empty());
    ASSERT_EQ(r->warnings().size(), 1u);
    EXPECT_EQ(r->warnings()[0], "this variable hides the builtin function `max`");
}

// ---- hoisting and order ----

TEST(ResolverTest, TopLevelDeclarationsAreHoisted) {
    auto r = resolve("fn main() -> void:\n    print(helper(LIMIT), Point.ORIGIN, g)\n"
                     "fn helper(n: int) -> int:\n    return n\n"
                     "class Point:\n    static ORIGIN: int = 0\n"
                     "const LIMIT = 3\ng = 1\n");
    EXPECT_TRUE(r->errors().empty()) << (r->errors().empty() ? "" : r->errors()[0]);
}

TEST(ResolverTest, GlobalInitializersUseEarlierGlobalsOnly) {
    auto r = resolve("a = b + 1\nb = 2\nc = b + 1\n");
    ASSERT_EQ(r->errors().size(), 1u);
    EXPECT_EQ(r->errors()[0], "`b` is used before it's declared");
}

TEST(ResolverTest, UseBeforeAssignmentInFunction) {
    auto r = resolveBody("    print(y)\n    y = 1\n    print(y)\n");
    ASSERT_EQ(r->errors().size(), 1u);
    EXPECT_EQ(r->errors()[0], "`y` is not defined");
    EXPECT_TRUE(contains(r->notes(), "`y` is first assigned here, after this use"));
}

TEST(ResolverTest, DuplicateTopLevelNames) {
    auto r = resolve("fn f() -> void: pass\nclass f: pass\nx = 1\nx = 2\n");
    EXPECT_EQ(r->errors(), (std::vector<std::string>{"`f` is already declared", "`x` is already declared"}));
}

TEST(ResolverTest, TopLevelCanShadowPrelude) {
    auto r = resolve("fn max(a: int, b: int) -> int:\n    return a\nfn main() -> void:\n    print(max(1, 2))\n");
    EXPECT_TRUE(r->errors().empty());
    EXPECT_TRUE(r->warnings().empty());
}

// ---- final / const ----

TEST(ResolverTest, FinalAndConstCantBeReassigned) {
    auto r = resolve("const K = 1\nfinal F = [1]\nfn main() -> void:\n    final x = 1\n    K = 2\n    F = []\n"
                     "    x = 3\n");
    EXPECT_EQ(r->errors(), (std::vector<std::string>{"`K` is a constant and can't be reassigned",
                                                     "`F` is final and can't be reassigned",
                                                     "`x` is final and can't be reassigned"}));
}

TEST(ResolverTest, ParametersAndRef) {
    auto r = resolve("fn f(final xs: list[int], n: int, ref m: int) -> void:\n    xs = []\n    n = 1\n    m = 2\n"
                     "fn g() -> void:\n    final k = 1\n    v = 0\n    f([], 1, ref v)\n    f([], 1, ref k)\n"
                     "    f([], 1, ref 3)\n");
    EXPECT_EQ(r->errors(), (std::vector<std::string>{"`xs` is a `final` parameter and can't be reassigned",
                                                     "`k` is final and can't be passed as `ref`",
                                                     "`ref` needs a variable, a field or an element"}));
}

TEST(ResolverTest, ExplicitDeclarationsDontShadowLocals) {
    auto r = resolveBody("    x = 1\n    if true:\n        x: int = 2\n        print(x)\n    print(x)\n");
    ASSERT_EQ(r->errors().size(), 1u);
    EXPECT_EQ(r->errors()[0], "`x` already exists in this function");
}

TEST(ResolverTest, ExplicitDeclarationsMayShadowGlobals) {
    auto r = resolve("x = 1\nfn main() -> void:\n    x: int = 2\n    print(x)\n");
    EXPECT_TRUE(r->errors().empty());
    auto* decl = cast<VarDeclStmt>(r->fn("main")->body->stmts[0]);
    EXPECT_EQ(decl->symbol->kind, SymbolKind::Local);
}

TEST(ResolverTest, AssigningToFunctionsAndTypes) {
    auto r = resolve("fn f() -> void: pass\nclass P: pass\nfn main() -> void:\n    f = 1\n    P = 2\n    int = 3\n");
    EXPECT_EQ(r->errors(), (std::vector<std::string>{"`f` is a function and can't be reassigned",
                                                     "`P` is a class and can't be reassigned",
                                                     "`int` is a builtin type and can't be reassigned"}));
}

// ---- bindings ----

TEST(ResolverTest, LoopBindings) {
    auto r = resolveBody("    xs = [1]\n    for ref x in xs:\n        x = 2\n    for x in xs:\n        for x in xs:\n"
                         "            print(x)\n");
    ASSERT_EQ(r->errors().size(), 1u);
    EXPECT_EQ(r->errors()[0], "`x` already exists in this function");
    auto* loop = cast<ForStmt>(r->fn("main")->body->stmts[1]);
    EXPECT_EQ(loop->bindings[0].symbol->paramMode, ParamMode::Ref);
}

TEST(ResolverTest, UnderscoreIsAThrowaway) {
    auto r = resolveBody("    for _ in range(2):\n        for _ in range(2):\n            pass\n    _ = 3\n");
    EXPECT_TRUE(r->errors().empty());
    EXPECT_TRUE(r->warnings().empty());
    auto r2 = resolveBody("    print(_)\n");
    EXPECT_EQ(r2->errors(), (std::vector<std::string>{"`_` can't be read"}));
}

TEST(ResolverTest, MatchPatterns) {
    auto r = resolve("const MAX = 3\nfn main() -> void:\n    n = 1\n    match n:\n        case MAX:\n            pass\n"
                     "        case 0:\n            pass\n        case other:\n            print(other)\n");
    EXPECT_TRUE(r->errors().empty());
    auto* m = cast<MatchStmt>(r->fn("main")->body->stmts[1]);
    auto* constCase = cast<NamePattern>(m->cases[0].pattern);
    EXPECT_TRUE(constCase->isConstant);
    auto* binding = cast<NamePattern>(m->cases[2].pattern);
    EXPECT_FALSE(binding->isConstant);
    EXPECT_EQ(binding->symbol->kind, SymbolKind::Local);

    auto r2 = resolveBody("    n = 1\n    match n:\n        case n:\n            pass\n");
    EXPECT_EQ(r2->errors(), (std::vector<std::string>{"`case n:` would bind a new variable, but `n` already exists"}));
}

TEST(ResolverTest, ExceptAndWithBindings) {
    auto r = resolve("fn f() -> int raises ValueError:\n    return 1\n"
                     "fn main() -> void:\n    try:\n        print(f())\n    except ValueError, IOError as e:\n"
                     "        print(e)\n    unsafe:\n        with buf = alloc[int](4):\n            print(buf)\n"
                     "    with threads:\n        pass\n");
    EXPECT_TRUE(r->errors().empty()) << (r->errors().empty() ? "" : r->errors()[0]);
    EXPECT_TRUE(r->warnings().empty());
}

TEST(ResolverTest, DeferCantDeclare) {
    auto r = resolveBody("    defer x = 1\n");
    EXPECT_TRUE(contains(r->errors(), "`defer` can't declare a variable"));
}

TEST(ResolverTest, BreakOutsideLoop) {
    auto r = resolveBody("    break\n    while true:\n        if true:\n            continue\n    continue\n");
    EXPECT_EQ(r->errors(), (std::vector<std::string>{"`break` can only be used inside a loop",
                                                     "`continue` can only be used inside a loop"}));
}

// ---- undefined names ----

TEST(ResolverTest, UndefinedNamesGetSuggestions) {
    auto r = resolveBody("    total = 1\n    print(totl)\n    print(lenn([1]))\n    print(q)\n");
    EXPECT_EQ(r->errors(),
              (std::vector<std::string>{"`totl` is not defined", "`lenn` is not defined", "`q` is not defined"}));
    EXPECT_EQ(r->helps(), (std::vector<std::string>{"did you mean `total`?", "did you mean `len`?"}));
}

TEST(ResolverTest, SuggestionsIgnoreCase) {
    auto r = resolve("class Animal: pass\nfn main() -> void:\n    a = animal()\n    print(a)\n");
    EXPECT_EQ(r->helps(), (std::vector<std::string>{"did you mean `Animal`?"}));
}

TEST(ResolverTest, UnknownTypesGetTypeSuggestions) {
    auto r = resolve("class Animal: pass\nfn f(a: Animl, s: strng) -> Strin:\n    pass\nfn g(x: f) -> void: pass\n");
    EXPECT_EQ(r->errors(), (std::vector<std::string>{"unknown type `Animl`", "unknown type `strng`",
                                                     "unknown type `Strin`", "`f` is a function, not a type"}));
    EXPECT_EQ(r->helps(),
              (std::vector<std::string>{"did you mean `Animal`?", "did you mean `string`?", "did you mean `string`?"}));
}

TEST(ResolverTest, BuiltinsResolve) {
    auto r = resolveBody("    xs: list[int{32}] = []\n    xs.append(int{32}(5))\n    print(len(xs), str(1), float(2))\n"
                         "    n = try? int(\"4\")\n    print(n)\n");
    EXPECT_TRUE(r->errors().empty()) << (r->errors().empty() ? "" : r->errors()[0]);
}

// ---- warnings ----

TEST(ResolverTest, AssignedButNeverRead) {
    auto r = resolveBody("    total = 0\n    totl = total + 1\n    unused = 5\n");
    EXPECT_EQ(r->warnings(),
              (std::vector<std::string>{"`totl` is assigned but never read", "`unused` is assigned but never read"}));
    EXPECT_EQ(r->helps(), (std::vector<std::string>{"did you mean to assign `total`?"}));
}

TEST(ResolverTest, UnusedBindingsAndUnderscorePrefix) {
    auto r = resolveBody("    for i in range(3):\n        pass\n    _skip = 1\n    try:\n        pass\n"
                         "    except Error as e:\n        pass\n");
    EXPECT_EQ(r->warnings(), (std::vector<std::string>{"`i` is never used", "`e` is never used"}));
}

TEST(ResolverTest, ParametersAndGlobalsAreNotWarnedAbout) {
    auto r = resolve("g = 1\nfn f(unused: int) -> void:\n    pass\n");
    EXPECT_TRUE(r->warnings().empty());
}

// ---- classes ----

TEST(ResolverTest, ClassMembersAndStatics) {
    auto r =
        resolve("class Animal:\n    name: string\n    static count: int = 0\n"
                "    fn speak(self) -> string:\n        Animal.count = Animal.count + 1\n        return self.name\n"
                "    static fn make() -> Animal:\n        return Animal(\"x\")\n"
                "fn main() -> void:\n    a = Animal.make()\n    print(a, Animal.count)\n");
    EXPECT_TRUE(r->errors().empty()) << (r->errors().empty() ? "" : r->errors()[0]);
    auto* cls = cast<ClassDecl>(r->module->items[0]);
    EXPECT_EQ(cls->symbol->members.size(), 4u);
    EXPECT_TRUE(cls->symbol->members.at("count")->isStatic);
    Param& self = cls->methods[0]->params[0];
    EXPECT_EQ(self.symbol->owner, cls->symbol);
}

TEST(ResolverTest, StaticAccessErrors) {
    auto r = resolve("class A:\n    name: string\n    static total: int = 0\n    fn speak(self) -> void: pass\n"
                     "fn main() -> void:\n    print(A.name, A.speak, A.totl, A.zzz)\n");
    EXPECT_EQ(r->errors(), (std::vector<std::string>{"`name` is an instance field, so it needs an object",
                                                     "`speak` is an instance method, so it needs an object",
                                                     "`A` has no member `totl`", "`A` has no member `zzz`"}));
    EXPECT_EQ(r->helps().back(), "did you mean `total`?");
}

TEST(ResolverTest, InheritedStaticMembers) {
    auto r = resolve("class A:\n    static n: int = 0\nclass B(A): pass\nfn main() -> void:\n    print(B.n)\n");
    EXPECT_TRUE(r->errors().empty());
}

TEST(ResolverTest, DuplicateMembers) {
    auto r = resolve("class A:\n    x: int\n    x: float\n    fn x(self) -> void: pass\n");
    EXPECT_EQ(r->errors(),
              (std::vector<std::string>{"`A` already has a field named `x`", "`A` already has a field named `x`"}));
}

TEST(ResolverTest, SelfRules) {
    auto r = resolve("class A:\n    fn m() -> void: pass\n    static fn s(self) -> void: pass\n"
                     "    static fn t() -> void:\n        print(self)\n"
                     "fn free(self) -> void: pass\nfn g() -> void:\n    print(self)\n");
    EXPECT_EQ(r->errors(), (std::vector<std::string>{
                               "method `m` needs `self` as its first parameter", "static methods don't take `self`",
                               "static methods don't have `self`", "`self` is only allowed in methods",
                               "`self` is only available inside methods"}));
}

TEST(ResolverTest, SelfCantBeReassigned) {
    auto r = resolve("class A:\n    fn m(self) -> void:\n        self = A()\n");
    EXPECT_EQ(r->errors(), (std::vector<std::string>{"`self` can't be reassigned"}));
}

TEST(ResolverTest, Super) {
    auto r = resolve("class A:\n    fn m(self) -> void:\n        super().m()\n"
                     "class B(A):\n    fn m(self) -> void:\n        super().m()\n    static fn s() -> void:\n"
                     "        super().m()\n"
                     "fn f() -> void:\n    super().m()\n");
    EXPECT_EQ(r->errors(), (std::vector<std::string>{"`super()` needs a base class, but `A` doesn't have one",
                                                     "`super()` needs `self`, and static methods don't have one",
                                                     "`super` can only be used inside a method"}));
}

TEST(ResolverTest, BaseAndInterfaceKinds) {
    auto r =
        resolve("interface I: pass\nstruct S: pass\nclass C: pass\n"
                "class A(I): pass\nclass B(S): pass\nclass D{C}: pass\nclass E(Nope): pass\nclass F(C){I}: pass\n");
    EXPECT_EQ(r->errors(), (std::vector<std::string>{"`I` is an interface, not a base class",
                                                     "classes can't inherit from structs, and `S` is a struct",
                                                     "`C` is a class, not an interface", "unknown type `Nope`"}));
    auto* f = cast<ClassDecl>(r->module->items[7]); // F (the prelude follows)
    ASSERT_NE(f->symbol->base, nullptr);
    EXPECT_EQ(f->symbol->base->name, "C");
    ASSERT_EQ(f->symbol->interfaces.size(), 1u);
}

TEST(ResolverTest, InheritanceCycles) {
    auto r = resolve("class A(C): pass\nclass B(A): pass\nclass C(B): pass\nclass D(D): pass\n");
    // (stored in the order they were found; printAll sorts them by position)
    EXPECT_EQ(r->errors(),
              (std::vector<std::string>{"class `D` can't inherit from itself", "inheritance cycle: A → C → B → A"}));
}

TEST(ResolverTest, GenericsAndSelfType) {
    auto r =
        resolve("interface Cmp:\n    fn less(final self, other: Self) -> bool\n"
                "class Box[T]{Cmp}:\n    item: T\n    fn less(final self, other: Self) -> bool:\n        return true\n"
                "    fn get[U: Cmp + Printable](self, u: U) -> T:\n        return self.item\n"
                "fn max2[T: Comparable](a: T, b: T) -> T:\n    return a\n"
                "fn bad(x: Self, y: T) -> void: pass\nfn bad2[T: Box](x: T) -> void: pass\n");
    EXPECT_EQ(r->errors(),
              (std::vector<std::string>{"`Self` can only be used inside a class or interface", "unknown type `T`",
                                        "a constraint must be an interface, but `Box` is a class"}));
}

TEST(ResolverTest, PreludeErrorClasses) {
    auto r = resolve("class PortError(ValueError): pass\nfn f() -> void raises PortError, IOError:\n"
                     "    raise PortError()\n");
    EXPECT_TRUE(r->errors().empty());
    auto* cls = cast<ClassDecl>(r->module->items[0]);
    ASSERT_NE(cls->symbol->base, nullptr);
    EXPECT_EQ(cls->symbol->base->name, "ValueError");
    EXPECT_NE(cls->symbol->findMember("message"), nullptr); // inherited from Error
}

// ---- dump ----

TEST(ResolverTest, DumpShowsDeclarations) {
    auto r = resolveBody("    x = 1\n    x = x + 1\n    print(x)\n");
    EXPECT_EQ(ASTPrinter().print(r->module),
              "fn main() -> void\n  declare x = 1\n  assign x = (+ x 1)\n  expr (call print x)\n");
}

TEST(ResolverTest, CompoundAssignmentNeverDeclares) {
    auto r = resolveBody("    total += 1\n");
    EXPECT_TRUE(contains(r->errors(), "`total` is not defined"));
    EXPECT_TRUE(contains(r->helps(), "declare it first, like `total = 0`"));
    auto g = resolve("count = 0\ncount += 1\n");
    EXPECT_TRUE(contains(g->errors(), "only declarations can appear at the top level"));
}
