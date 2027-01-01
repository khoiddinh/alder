#include "parse/Parser.h"

#include <llvm/Support/Casting.h>

namespace alder {

namespace {

/// The operator of a compound assignment token (`+=` gives Add).
std::optional<BinaryOp> compoundAssignOp(TokenKind kind) {
    switch (kind) {
    case TokenKind::PlusAssign: return BinaryOp::Add;
    case TokenKind::MinusAssign: return BinaryOp::Sub;
    case TokenKind::StarAssign: return BinaryOp::Mul;
    case TokenKind::SlashAssign: return BinaryOp::Div;
    case TokenKind::PercentAssign: return BinaryOp::Mod;
    case TokenKind::ShiftLeftAssign: return BinaryOp::Shl;
    case TokenKind::ShiftRightAssign: return BinaryOp::Shr;
    case TokenKind::LogicalShiftRightAssign: return BinaryOp::LShr;
    case TokenKind::AmpersandAssign: return BinaryOp::BitAnd;
    case TokenKind::PipeAssign: return BinaryOp::BitOr;
    case TokenKind::CaretAssign: return BinaryOp::BitXor;
    default: return std::nullopt;
    }
}

// Binding strength of infix operators (higher binds tighter), as in Python. All six
// comparisons share one level so they can chain: `a < b <= c` means `a < b and b <= c`.
// The bitwise operators bind tighter than comparisons, so `x & mask == 0` is
// `(x & mask) == 0`.
constexpr int kPrecOr = 1;
constexpr int kPrecAnd = 2;
constexpr int kPrecComparison = 3;
constexpr int kPrecBitOr = 4;
constexpr int kPrecBitXor = 5;
constexpr int kPrecBitAnd = 6;
constexpr int kPrecShift = 7;
constexpr int kPrecAdditive = 8;
constexpr int kPrecMultiplicative = 9;
constexpr int kPrecUnary = 10; // operand of prefix `not`, `-` and `~`: `not a == b` is `(not a) == b`

struct InfixInfo {
    BinaryOp op;
    int precedence;
};

std::optional<InfixInfo> infixInfo(TokenKind kind) {
    switch (kind) {
    case TokenKind::KwOr: return InfixInfo{BinaryOp::Or, kPrecOr};
    case TokenKind::KwAnd: return InfixInfo{BinaryOp::And, kPrecAnd};
    case TokenKind::EqualEqual: return InfixInfo{BinaryOp::Eq, kPrecComparison};
    case TokenKind::NotEqual: return InfixInfo{BinaryOp::Ne, kPrecComparison};
    case TokenKind::Less: return InfixInfo{BinaryOp::Lt, kPrecComparison};
    case TokenKind::LessEqual: return InfixInfo{BinaryOp::Le, kPrecComparison};
    case TokenKind::Greater: return InfixInfo{BinaryOp::Gt, kPrecComparison};
    case TokenKind::GreaterEqual: return InfixInfo{BinaryOp::Ge, kPrecComparison};
    case TokenKind::Pipe: return InfixInfo{BinaryOp::BitOr, kPrecBitOr};
    case TokenKind::Caret: return InfixInfo{BinaryOp::BitXor, kPrecBitXor};
    case TokenKind::Ampersand: return InfixInfo{BinaryOp::BitAnd, kPrecBitAnd};
    case TokenKind::ShiftLeft: return InfixInfo{BinaryOp::Shl, kPrecShift};
    case TokenKind::ShiftRight: return InfixInfo{BinaryOp::Shr, kPrecShift};
    case TokenKind::LogicalShiftRight: return InfixInfo{BinaryOp::LShr, kPrecShift};
    case TokenKind::Plus: return InfixInfo{BinaryOp::Add, kPrecAdditive};
    case TokenKind::Minus: return InfixInfo{BinaryOp::Sub, kPrecAdditive};
    case TokenKind::Star: return InfixInfo{BinaryOp::Mul, kPrecMultiplicative};
    case TokenKind::Slash: return InfixInfo{BinaryOp::Div, kPrecMultiplicative};
    case TokenKind::Percent: return InfixInfo{BinaryOp::Mod, kPrecMultiplicative};
    default: return std::nullopt;
    }
}

} // namespace

Parser::Parser(std::vector<Token> tokens, ASTContext& ctx, DiagnosticEngine& diags)
    : tokens_(std::move(tokens)), ctx_(ctx), diags_(diags) {
    if (tokens_.empty() || !tokens_.back().is(TokenKind::Eof)) tokens_.push_back(Token{});
    qualifiers_.insert("builtins"); // every file can say `builtins.print` (Resolver::lookupQualified)
}

// ============================================================================
// Token helpers and error recovery
// ============================================================================

const Token& Parser::peekAhead(size_t n) const {
    size_t i = pos_ + n;
    return i < tokens_.size() ? tokens_[i] : tokens_.back();
}

bool Parser::accept(TokenKind kind) {
    if (!check(kind)) return false;
    advance();
    return true;
}

const Token& Parser::advance() {
    const Token& tok = tokens_[pos_];
    if (!tok.is(TokenKind::Eof)) ++pos_;
    // Layout tokens don't count as the end of a construct.
    if (!tok.is(TokenKind::Newline) && !tok.is(TokenKind::Indent) && !tok.is(TokenKind::Dedent) &&
        !tok.is(TokenKind::Eof))
        prevEnd_ = tok.span.end;
    return tok;
}

const Token& Parser::expect(TokenKind kind, const char* what) {
    if (check(kind)) return advance();
    fail(std::string("expected ") + what + ", found " + describeCurrent());
}

SourceSpan Parser::spanFrom(SourceSpan start) const {
    return {start.file, start.begin, std::max(prevEnd_, start.begin)};
}

std::string Parser::describeCurrent() const {
    const Token& tok = cur();
    switch (tok.kind) {
    case TokenKind::Eof: return "end of file";
    case TokenKind::Newline: return "end of line";
    case TokenKind::Indent: return "an indented block";
    case TokenKind::Dedent: return "end of block";
    case TokenKind::StringLiteral: return "string " + std::string(tok.text);
    case TokenKind::IntLiteral:
    case TokenKind::FloatLiteral: return "number " + std::string(tok.text);
    case TokenKind::Identifier: return "`" + std::string(tok.text) + "`";
    default:
        if (isKeyword(tok.kind)) return "keyword `" + std::string(tok.text) + "`";
        return "'" + std::string(tok.text) + "'";
    }
}

void Parser::report(SourceSpan span, const std::string& message) { diags_.error(span, message); }

void Parser::fail(const std::string& message) {
    // The lexer already reported whatever produced an Error token; don't pile on.
    if (!check(TokenKind::Error)) report(cur().span, message);
    throw ParseAbort{};
}

void Parser::failAt(SourceSpan span, const std::string& message) {
    report(span, message);
    throw ParseAbort{};
}

// Skip the rest of a broken statement, plus the indented block it may have opened.
void Parser::synchronize() {
    while (!check(TokenKind::Eof) && !check(TokenKind::Dedent)) {
        if (check(TokenKind::Indent)) {
            skipIndentedBlock();
            continue;
        }
        if (advance().is(TokenKind::Newline)) break;
    }
    if (check(TokenKind::Indent)) skipIndentedBlock();
}

void Parser::skipIndentedBlock() {
    int depth = 0;
    do {
        if (check(TokenKind::Indent)) ++depth;
        if (check(TokenKind::Dedent)) --depth;
        advance();
    } while (depth > 0 && !check(TokenKind::Eof));
}

// ============================================================================
// Module and declarations
// ============================================================================

ModuleNode* Parser::parseModule() {
    SourceSpan start = cur().span;
    auto* module = ctx_.make<ModuleNode>(start);
    while (!check(TokenKind::Eof)) {
        if (check(TokenKind::Dedent)) { // can't normally happen at top level; never loop on it
            advance();
            continue;
        }
        try {
            if (check(TokenKind::KwImport) || check(TokenKind::KwFrom)) {
                SourceSpan at = cur().span;
                ImportDecl* imp = parseImport();
                if (pastImports_)
                    diags_.error(at, "imports go at the top of the file, before anything else")
                        .help("move it up, with the other imports");
                module->items.push_back(imp);
                continue;
            }
            pastImports_ = true;
            if (Node* item = parseTopLevelItem()) module->items.push_back(item);
        } catch (ParseAbort&) {
            synchronize();
        }
    }
    module->span = SourceSpan{start.file, 0, cur().span.end};
    return module;
}

Expr* Parser::parseStandaloneExpr() {
    try {
        Expr* e = parseExpr();
        accept(TokenKind::Newline);
        if (!check(TokenKind::Eof)) fail("unexpected " + describeCurrent() + " after the expression");
        return e;
    } catch (ParseAbort&) {
        return nullptr;
    }
}

ImportDecl* Parser::parseImport() {
    SourceSpan start = cur().span;
    bool isFrom = advance().is(TokenKind::KwFrom);
    auto* imp = ctx_.make<ImportDecl>(start, isFrom);
    SourceSpan pathStart = cur().span;
    do imp->path.push_back(std::string(expect(TokenKind::Identifier, "a module name").text));
    while (accept(TokenKind::Dot));
    imp->pathSpan = spanFrom(pathStart);
    if (isFrom) {
        expect(TokenKind::KwImport, "`import` after the module name");
        if (check(TokenKind::Star)) fail("`from ... import *` isn't supported; list the names you use");
        bool paren = accept(TokenKind::LParen);
        do {
            if (paren) accept(TokenKind::Newline);
            if (paren && check(TokenKind::RParen)) break;
            ImportedName n;
            const Token& name = expect(TokenKind::Identifier, "a name to import");
            n.name = std::string(name.text);
            n.span = name.span;
            if (accept(TokenKind::KwAs)) {
                const Token& alias = expect(TokenKind::Identifier, "a name after `as`");
                n.alias = std::string(alias.text);
                n.aliasSpan = alias.span;
            }
            imp->names.push_back(std::move(n));
        } while (accept(TokenKind::Comma));
        if (paren) {
            accept(TokenKind::Newline);
            expect(TokenKind::RParen, "')' to close the list of names");
        }
    } else {
        if (accept(TokenKind::KwAs)) {
            const Token& alias = expect(TokenKind::Identifier, "a name after `as`");
            imp->alias = std::string(alias.text);
            imp->aliasSpan = alias.span;
        }
        if (check(TokenKind::Comma)) fail("import one module per line");
        qualifiers_.insert(imp->qualifier());
    }
    if (!check(TokenKind::Newline) && !check(TokenKind::Eof))
        fail("expected the end of the line after the import, found " + describeCurrent());
    accept(TokenKind::Newline);
    imp->span = spanFrom(start);
    return imp;
}

size_t Parser::qualifierLength(std::string& qualifier) const {
    if (qualifiers_.empty() || !check(TokenKind::Identifier)) return 0;
    std::string path(cur().text);
    size_t best = 0;
    for (size_t n = 1;; ++n) { // `n` identifiers so far, the last at offset 2(n-1)
        if (qualifiers_.count(path)) {
            best = n;
            qualifier = path;
        }
        const Token& dot = peekAhead(2 * n - 1);
        const Token& next = peekAhead(2 * n);
        if (!dot.is(TokenKind::Dot) || !next.is(TokenKind::Identifier)) break;
        path += "." + std::string(next.text);
    }
    return best;
}

const Token& Parser::takeQualified(size_t length, const std::string& qualifier, SourceSpan start) {
    for (size_t i = 0; i < 2 * length - 1; ++i) advance();
    if (!check(TokenKind::Dot) || !peekAhead(1).is(TokenKind::Identifier))
        failAt(spanFrom(start),
               "`" + qualifier + "` is a module, not a value; use one of its names, like `" + qualifier + ".name`");
    advance();
    return advance();
}

Node* Parser::parseTopLevelItem() {
    switch (cur().kind) {
    case TokenKind::KwFn: return parseFunc(false, BodyRule::Required);
    case TokenKind::KwUnsafe:
        if (peekAhead(1).is(TokenKind::KwFn)) {
            SourceSpan start = advance().span;
            FuncDecl* f = parseFunc(false, BodyRule::Required);
            f->isUnsafe = true;
            f->span = spanFrom(start);
            return f;
        }
        fail("`unsafe:` blocks belong inside a function");
    case TokenKind::KwExtern: {
        SourceSpan start = advance().span;
        if (!check(TokenKind::KwFn)) fail("expected `fn` after `extern`, found " + describeCurrent());
        FuncDecl* f = parseFunc(false, BodyRule::Extern);
        f->isExtern = true;
        f->span = spanFrom(start);
        return f;
    }
    case TokenKind::KwClass:
    case TokenKind::KwStruct: return parseClass();
    case TokenKind::KwAbstract: {
        SourceSpan start = advance().span;
        if (check(TokenKind::KwStruct)) fail("structs can't be abstract: nothing inherits from a struct");
        if (!check(TokenKind::KwClass)) fail("expected `class` after `abstract`, found " + describeCurrent());
        ClassDecl* cls = parseClass(/*isAbstract=*/true);
        cls->span = spanFrom(start);
        return cls;
    }
    case TokenKind::KwInterface: return parseInterface();
    case TokenKind::Indent:
        report(cur().span, "unexpected indentation");
        skipIndentedBlock();
        return nullptr;
    default: break;
    }

    Stmt* stmt = parseStatement();
    if (!stmt) return nullptr;
    if (llvm::isa<VarDeclStmt>(stmt) || llvm::isa<AssignStmt>(stmt)) return stmt;
    if (llvm::isa<UnpackStmt>(stmt)) {
        diags_.error(stmt->span, "unpacking can't declare globals")
            .help("declare each global on its own line, like `a = 1`");
        return nullptr;
    }
    diags_.error(stmt->span, "only declarations can appear at the top level of a file")
        .help("put statements inside a function, such as `fn main() -> int:`");
    return nullptr;
}

FuncDecl* Parser::parseFunc(bool isStatic, BodyRule rule) {
    SourceSpan start = expect(TokenKind::KwFn, "`fn`").span;
    const Token& nameTok = expect(TokenKind::Identifier, "a function name after `fn`");
    auto* fn = ctx_.make<FuncDecl>(start, std::string(nameTok.text), nameTok.span);
    fn->isStatic = isStatic;

    if (check(TokenKind::LBracket)) fn->typeParams = parseTypeParams();

    expect(TokenKind::LParen, "'(' to start the parameter list");
    const Param* firstDefault = nullptr;
    while (!check(TokenKind::RParen)) {
        fn->params.push_back(parseParam());
        const Param& p = fn->params.back();
        if (p.defaultValue && !firstDefault) firstDefault = &fn->params.back();
        if (p.defaultValue && p.mode == ParamMode::Ref)
            report(p.defaultValue->span, "a `ref` parameter can't have a default: there'd be no variable to change");
        else if (firstDefault && !p.defaultValue && !p.isSelf)
            report(p.span, "parameter `" + p.name + "` needs a default, because one before it has one");
        if (!accept(TokenKind::Comma)) break;
    }
    expect(TokenKind::RParen, "')' to close the parameter list");

    // `-> T` only when the function returns a value; without it, it returns nothing (`-> void`
    // may still be written).
    if (accept(TokenKind::Arrow)) fn->returnType = parseType();

    if (accept(TokenKind::KwRaises)) fn->raises = parseTypeList();

    if (check(TokenKind::Colon)) {
        if (rule == BodyRule::Extern) fail("`extern fn` declares a function defined elsewhere, so it has no body");
        if (rule == BodyRule::InterfaceMethod)
            fail("interface methods have no body; each class implementing the interface provides one");
        fn->body = parseBlock();
    } else {
        if (rule == BodyRule::Required) fail("expected ':' and the function body, found " + describeCurrent());
        expectEndOfStatement();
    }
    fn->span = spanFrom(start);
    return fn;
}

std::vector<TypeParam> Parser::parseTypeParams() {
    std::vector<TypeParam> params;
    expect(TokenKind::LBracket, "'['");
    while (!check(TokenKind::RBracket)) {
        const Token& name = expect(TokenKind::Identifier, "a type parameter name");
        TypeParam tp{std::string(name.text), name.span, {}};
        if (accept(TokenKind::Colon)) {
            tp.constraints.push_back(parseType());
            while (accept(TokenKind::Plus)) tp.constraints.push_back(parseType());
        }
        params.push_back(std::move(tp));
        if (!accept(TokenKind::Comma)) break;
    }
    expect(TokenKind::RBracket, "']' to close the type parameters");
    return params;
}

// `name: Type`, `final name: Type`, `copy name: Type`, `ref name: Type`, `self`, `final self`,
// `ref self`. The modifier goes on the variable, as in `final x = ...` and `for ref p in ...`.
Param Parser::parseParam() {
    SourceSpan start = cur().span;
    Param p;
    auto parseMode = [&] {
        if (accept(TokenKind::KwFinal)) return ParamMode::Final;
        if (accept(TokenKind::KwCopy)) return ParamMode::Copy;
        if (accept(TokenKind::KwRef)) return ParamMode::Ref;
        return ParamMode::Default;
    };

    p.mode = parseMode();
    const Token& name = expect(TokenKind::Identifier, "a parameter name");
    p.name = std::string(name.text);
    if (p.name == "self" && !check(TokenKind::Colon)) {
        p.isSelf = true;
    } else {
        if (!check(TokenKind::Colon)) fail("parameter `" + p.name + "` needs a type, like `" + p.name + ": int`");
        advance();
        SourceSpan modeStart = cur().span;
        if (ParamMode late = parseMode(); late != ParamMode::Default)
            failAt(modeStart, std::string("write the modifier before the name, like `") + paramModeSpelling(late) +
                                  " " + p.name + ": Type`");
        p.type = parseType();
        if (accept(TokenKind::Assign)) p.defaultValue = parseExpr();
    }
    p.span = spanFrom(start);
    return p;
}

ClassDecl* Parser::parseClass(bool isAbstract) {
    SourceSpan start = cur().span;
    bool isStruct = advance().is(TokenKind::KwStruct);
    const char* what = isStruct ? "struct" : "class";
    const Token& nameTok = expect(TokenKind::Identifier, isStruct ? "a struct name" : "a class name");
    auto* cls = ctx_.make<ClassDecl>(start, isStruct, std::string(nameTok.text), nameTok.span);
    cls->isAbstract = isAbstract;

    if (check(TokenKind::LBracket)) cls->typeParams = parseTypeParams();

    if (check(TokenKind::LParen)) {
        SourceSpan parenStart = advance().span;
        cls->base = parseType();
        if (check(TokenKind::Comma))
            fail("a class can have only one base class; list interfaces in `{...}` after it, like "
                 "`class Dog(Animal){Shape}:`");
        expect(TokenKind::RParen, "')' after the base class");
        if (isStruct)
            report(spanFrom(parenStart), "structs can't inherit from a base class; they can implement interfaces "
                                         "with `{...}`");
    }

    if (accept(TokenKind::LBrace)) {
        while (!check(TokenKind::RBrace)) {
            cls->interfaces.push_back(parseType());
            if (!accept(TokenKind::Comma)) break;
        }
        expect(TokenKind::RBrace, "'}' to close the interface list");
    }

    expect(TokenKind::Colon, (std::string("':' after the ") + what + " header").c_str());
    if (!accept(TokenKind::Newline)) {
        // One-line body: `class Empty: pass`
        expect(TokenKind::KwPass, "`pass` or an indented body");
        expectEndOfStatement();
    } else if (!check(TokenKind::Indent)) {
        report(cur().span, std::string("expected an indented ") + what + " body");
    } else {
        advance();
        while (!check(TokenKind::Dedent) && !check(TokenKind::Eof)) {
            try {
                parseClassMember(cls);
            } catch (ParseAbort&) {
                synchronize();
            }
        }
        accept(TokenKind::Dedent);
    }
    cls->span = spanFrom(start);
    return cls;
}

void Parser::parseClassMember(ClassDecl* cls) {
    if (accept(TokenKind::KwPass)) {
        expectEndOfStatement();
        return;
    }
    if (check(TokenKind::Indent)) {
        report(cur().span, "unexpected indentation");
        skipIndentedBlock();
        return;
    }

    SourceSpan start = cur().span;
    bool isStatic = accept(TokenKind::KwStatic);

    if (check(TokenKind::KwFn) || (check(TokenKind::KwUnsafe) && peekAhead(1).is(TokenKind::KwFn))) {
        bool isUnsafe = accept(TokenKind::KwUnsafe);
        // A method without a body is left for subclasses, which only an abstract class may do.
        FuncDecl* fn = parseFunc(isStatic, BodyRule::Optional);
        fn->isUnsafe = isUnsafe;
        fn->span = spanFrom(start);
        if (!fn->body) {
            fn->isAbstract = true;
            if (cls->isStruct)
                report(fn->span, "method `" + fn->name + "` needs a body (':' and an indented block)");
            else if (!cls->isAbstract)
                diags_
                    .error(fn->span, "method `" + fn->name +
                                         "` has no body, which only an abstract class's methods can leave out")
                    .help("give it a body after ':', or declare the class `abstract class " + cls->name +
                          "` so subclasses implement it");
            else if (isStatic)
                report(fn->span,
                       "a static method needs a body: it isn't called on an object, so no subclass can provide one");
        }
        cls->methods.push_back(fn);
        return;
    }

    if (check(TokenKind::Identifier)) {
        const Token& nameTok = advance();
        auto* field = ctx_.make<FieldDecl>(start, std::string(nameTok.text), nameTok.span);
        field->isStatic = isStatic;
        if (!check(TokenKind::Colon)) fail("field `" + field->name + "` needs a type, like `" + field->name + ": int`");
        advance();
        field->type = parseType();
        if (accept(TokenKind::Assign)) field->init = parseExpr();
        expectEndOfStatement();
        field->span = spanFrom(start);
        cls->fields.push_back(field);
        return;
    }
    fail("expected a field (`name: Type`) or a method (`fn ...`), found " + describeCurrent());
}

InterfaceDecl* Parser::parseInterface() {
    SourceSpan start = advance().span;
    const Token& nameTok = expect(TokenKind::Identifier, "an interface name");
    auto* iface = ctx_.make<InterfaceDecl>(start, std::string(nameTok.text), nameTok.span);
    if (check(TokenKind::LBracket)) iface->typeParams = parseTypeParams();
    expect(TokenKind::Colon, "':' after the interface name");

    if (!accept(TokenKind::Newline)) {
        expect(TokenKind::KwPass, "`pass` or an indented list of methods");
        expectEndOfStatement();
    } else if (!check(TokenKind::Indent)) {
        report(cur().span, "expected an indented list of method signatures");
    } else {
        advance();
        while (!check(TokenKind::Dedent) && !check(TokenKind::Eof)) {
            try {
                if (accept(TokenKind::KwPass)) {
                    expectEndOfStatement();
                    continue;
                }
                if (!check(TokenKind::KwFn))
                    fail("interfaces contain only method signatures (`fn name(self) -> Type`), found " +
                         describeCurrent());
                FuncDecl* fn = parseFunc(false, BodyRule::InterfaceMethod);
                iface->methods.push_back(fn);
            } catch (ParseAbort&) {
                synchronize();
            }
        }
        accept(TokenKind::Dedent);
    }
    iface->span = spanFrom(start);
    return iface;
}

// ============================================================================
// Statements
// ============================================================================

BlockStmt* Parser::parseBlock() {
    SourceSpan start = cur().span;
    expect(TokenKind::Colon, "':' to start a block");
    auto* block = ctx_.make<BlockStmt>(start);
    if (accept(TokenKind::Newline)) {
        if (!check(TokenKind::Indent)) {
            report(cur().span, "expected an indented block after ':'");
            return block;
        }
        advance();
        block->stmts = parseStatementsUntilDedent();
        accept(TokenKind::Dedent);
    } else {
        // One-line block: `if done: return`
        block->stmts.push_back(parseSimpleStatement());
        expectEndOfStatement();
    }
    block->span = spanFrom(start);
    return block;
}

std::vector<Stmt*> Parser::parseStatementsUntilDedent() {
    std::vector<Stmt*> out;
    while (!check(TokenKind::Dedent) && !check(TokenKind::Eof)) {
        try {
            if (Stmt* s = parseStatement()) out.push_back(s);
        } catch (ParseAbort&) {
            synchronize();
        }
    }
    return out;
}

void Parser::expectEndOfStatement() {
    if (accept(TokenKind::Newline) || check(TokenKind::Dedent) || check(TokenKind::Eof)) return;
    fail("expected end of line, found " + describeCurrent());
}

Stmt* Parser::parseStatement() {
    switch (cur().kind) {
    case TokenKind::Indent:
        report(cur().span, "unexpected indentation");
        skipIndentedBlock();
        return nullptr;
    case TokenKind::KwIf: return parseIf();
    case TokenKind::KwWhile: return parseWhile();
    case TokenKind::KwFor: return parseFor();
    case TokenKind::KwMatch: return parseMatch();
    case TokenKind::KwWith: return parseWith();
    case TokenKind::KwLock: return parseLock();
    case TokenKind::KwTry:
        if (peekAhead(1).is(TokenKind::Colon)) return parseTry();
        break; // `try f()` as an expression statement
    case TokenKind::KwRegion: {
        SourceSpan start = advance().span;
        BlockStmt* body = parseBlock();
        return ctx_.make<RegionStmt>(spanFrom(start), body);
    }
    case TokenKind::KwUnsafe:
        if (peekAhead(1).is(TokenKind::Colon)) {
            SourceSpan start = advance().span;
            BlockStmt* body = parseBlock();
            return ctx_.make<UnsafeStmt>(spanFrom(start), body);
        }
        fail("functions can only be declared at the top level of a file");
    case TokenKind::KwFn:
    case TokenKind::KwExtern: fail("functions can only be declared at the top level of a file");
    case TokenKind::KwClass:
    case TokenKind::KwStruct:
    case TokenKind::KwAbstract:
    case TokenKind::KwInterface: fail("types can only be declared at the top level of a file");
    case TokenKind::KwElif: fail("`elif` without a matching `if`");
    case TokenKind::KwElse: fail("`else` without a matching `if`");
    case TokenKind::KwExcept: fail("`except` without a matching `try:`");
    case TokenKind::KwFinally: fail("`finally` without a matching `try:`");
    case TokenKind::KwCase: fail("`case` must be inside a `match`");
    default: break;
    }
    Stmt* s = parseSimpleStatement();
    expectEndOfStatement();
    return s;
}

Stmt* Parser::parseSimpleStatement() {
    SourceSpan start = cur().span;
    switch (cur().kind) {
    case TokenKind::KwReturn: {
        advance();
        Expr* value = nullptr;
        if (!check(TokenKind::Newline) && !check(TokenKind::Dedent) && !check(TokenKind::Eof))
            value = parseExprOrTuple();
        return ctx_.make<ReturnStmt>(spanFrom(start), value);
    }
    case TokenKind::KwBreak: advance(); return ctx_.make<BreakStmt>(spanFrom(start));
    case TokenKind::KwContinue: advance(); return ctx_.make<ContinueStmt>(spanFrom(start));
    case TokenKind::KwPass: advance(); return ctx_.make<PassStmt>(spanFrom(start));
    case TokenKind::KwRaise: {
        advance();
        Expr* value = parseExpr();
        return ctx_.make<RaiseStmt>(spanFrom(start), value);
    }
    case TokenKind::KwAssert: {
        advance();
        Expr* cond = parseExpr();
        Expr* message = accept(TokenKind::Comma) ? parseExpr() : nullptr;
        return ctx_.make<AssertStmt>(spanFrom(start), cond, message);
    }
    case TokenKind::KwDefer: {
        advance();
        Stmt* body = parseSimpleStatement();
        return ctx_.make<DeferStmt>(spanFrom(start), body);
    }
    case TokenKind::KwDel: {
        advance();
        std::vector<Expr*> targets{parseExpr()};
        while (accept(TokenKind::Comma)) targets.push_back(parseExpr());
        return ctx_.make<DelStmt>(spanFrom(start), std::move(targets));
    }
    case TokenKind::KwFinal: advance(); return parseVarDecl(Storage::Final);
    case TokenKind::KwConst: advance(); return parseVarDecl(Storage::Const);
    case TokenKind::Identifier:
        if (peekAhead(1).is(TokenKind::Colon)) return parseVarDecl(Storage::Var);
        break;
    case TokenKind::LParen: // `(final a: int, b) = e`
        if (peekAhead(1).is(TokenKind::KwFinal) ||
            (peekAhead(1).is(TokenKind::Identifier) && peekAhead(2).is(TokenKind::Colon)))
            return parseParenUnpack();
        break;
    default: break;
    }

    Expr* expr = parseExpr();
    if (check(TokenKind::Comma)) // `a, b = e`
        return parseUnpack(start, {unpackTarget(expr)});
    if (auto* tuple = llvm::dyn_cast<TupleExpr>(expr); tuple && check(TokenKind::Assign)) { // `(a, b) = e`
        std::vector<UnpackTarget> targets;
        for (Expr* e : tuple->elements) targets.push_back(unpackTarget(e));
        expect(TokenKind::Assign, "'='");
        auto* unpack = ctx_.make<UnpackStmt>(start, parseExprOrTuple());
        unpack->targets = std::move(targets);
        unpack->span = spanFrom(start);
        return unpack;
    }
    if (accept(TokenKind::Assign)) {
        Expr* value = parseExprOrTuple();
        return ctx_.make<AssignStmt>(spanFrom(start), expr, value);
    }
    if (std::optional<BinaryOp> op = compoundAssignOp(cur().kind)) {
        advance();
        Expr* value = parseExpr();
        auto* assign = ctx_.make<AssignStmt>(spanFrom(start), expr, value);
        assign->op = op;
        return assign;
    }
    return ctx_.make<ExprStmt>(spanFrom(start), expr);
}

UnpackTarget Parser::unpackTarget(Expr* expr) {
    auto* name = llvm::dyn_cast<NameExpr>(expr);
    if (!name) {
        diags_.error(expr->span, "only names can be unpacked into")
            .help("unpack into new names, then assign them: `a, b = pair`, then `p.x = a`");
        throw ParseAbort{};
    }
    UnpackTarget t;
    t.name = name->name;
    t.nameSpan = name->span;
    return t;
}

Stmt* Parser::parseUnpack(SourceSpan start, std::vector<UnpackTarget> targets) {
    bool isFinal = !targets.empty() && targets[0].isFinal;
    while (accept(TokenKind::Comma)) {
        const Token& name = expect(TokenKind::Identifier, "a name to unpack into");
        UnpackTarget t;
        t.name = std::string(name.text);
        t.nameSpan = name.span;
        t.isFinal = isFinal;
        targets.push_back(std::move(t));
    }
    if (!check(TokenKind::Assign)) fail("expected '=' and the tuple to unpack, found " + describeCurrent());
    advance();
    auto* unpack = ctx_.make<UnpackStmt>(start, parseExprOrTuple());
    unpack->targets = std::move(targets);
    unpack->span = spanFrom(start);
    return unpack;
}

Stmt* Parser::parseParenUnpack() {
    SourceSpan start = advance().span; // (
    std::vector<UnpackTarget> targets;
    do {
        UnpackTarget t;
        t.isFinal = accept(TokenKind::KwFinal);
        const Token& name = expect(TokenKind::Identifier, "a name to unpack into");
        t.name = std::string(name.text);
        t.nameSpan = name.span;
        if (accept(TokenKind::Colon)) t.type = parseType();
        targets.push_back(std::move(t));
    } while (accept(TokenKind::Comma));
    expect(TokenKind::RParen, "')' after the names");
    if (!check(TokenKind::Assign)) fail("expected '=' and the tuple to unpack, found " + describeCurrent());
    advance();
    auto* unpack = ctx_.make<UnpackStmt>(start, parseExprOrTuple());
    unpack->targets = std::move(targets);
    unpack->span = spanFrom(start);
    return unpack;
}

Stmt* Parser::parseVarDecl(Storage storage) {
    SourceSpan start = cur().span;
    if (storage == Storage::Final && peekAhead(1).is(TokenKind::Comma)) { // `final a, _ = e`
        const Token& first = advance();
        UnpackTarget t;
        t.name = std::string(first.text);
        t.nameSpan = first.span;
        t.isFinal = true;
        return parseUnpack(start, {std::move(t)});
    }
    const Token& nameTok = expect(TokenKind::Identifier, "a name");
    auto* decl = ctx_.make<VarDeclStmt>(start, storage, std::string(nameTok.text), nameTok.span);
    if (accept(TokenKind::Colon)) decl->type = parseType();
    if (!check(TokenKind::Assign)) {
        const char* kind = storage == Storage::Const ? "a constant" : "a variable";
        fail(std::string("expected '=' and a value: ") + kind + " must be given a value when it's declared");
    }
    advance();
    decl->init = parseExprOrTuple();
    decl->span = spanFrom(start);
    return decl;
}

Stmt* Parser::parseIf() {
    SourceSpan start = advance().span;
    auto* stmt = ctx_.make<IfStmt>(start);
    Expr* cond = parseExpr();
    stmt->branches.push_back({cond, parseBlock()});
    while (check(TokenKind::KwElif)) {
        advance();
        Expr* elifCond = parseExpr();
        stmt->branches.push_back({elifCond, parseBlock()});
    }
    if (accept(TokenKind::KwElse)) stmt->elseBody = parseBlock();
    stmt->span = spanFrom(start);
    return stmt;
}

Stmt* Parser::parseWhile() {
    SourceSpan start = advance().span;
    Expr* cond = parseExpr();
    BlockStmt* body = parseBlock();
    return ctx_.make<WhileStmt>(spanFrom(start), cond, body);
}

Stmt* Parser::parseFor() {
    SourceSpan start = advance().span;
    auto* stmt = ctx_.make<ForStmt>(start);
    auto parseBinding = [&] {
        ForBinding b;
        b.isRef = accept(TokenKind::KwRef);
        const Token& name = expect(TokenKind::Identifier, "a loop variable name");
        b.name = std::string(name.text);
        b.nameSpan = name.span;
        if (accept(TokenKind::Colon)) b.type = parseType();
        stmt->bindings.push_back(std::move(b));
    };
    if (accept(TokenKind::LParen)) {
        do {
            if (check(TokenKind::RParen)) break;
            parseBinding();
        } while (accept(TokenKind::Comma));
        expect(TokenKind::RParen, "')' after the loop variables");
    } else {
        do parseBinding();
        while (accept(TokenKind::Comma));
    }
    expect(TokenKind::KwIn, "`in` after the loop variable");
    stmt->iterable = parseExpr();
    stmt->body = parseBlock();
    stmt->span = spanFrom(start);
    return stmt;
}

Stmt* Parser::parseMatch() {
    SourceSpan start = advance().span;
    Expr* subject = parseExpr();
    auto* stmt = ctx_.make<MatchStmt>(start, subject);
    expect(TokenKind::Colon, "':' after the `match` subject");
    expect(TokenKind::Newline, "a new line after `match ...:`");
    if (!check(TokenKind::Indent)) {
        report(cur().span, "expected indented `case` lines under `match`");
        return stmt;
    }
    advance();
    bool sawCase = false;
    while (!check(TokenKind::Dedent) && !check(TokenKind::Eof)) {
        try {
            expect(TokenKind::KwCase, "`case`");
            sawCase = true;
            Pattern* pattern = parsePattern();
            if (!check(TokenKind::Colon))
                fail("expected ':' after the pattern; a `case` pattern is a single literal, a name, `none` or `_`");
            BlockStmt* body = parseBlock();
            stmt->cases.push_back({pattern, body});
        } catch (ParseAbort&) {
            synchronize();
        }
    }
    accept(TokenKind::Dedent);
    stmt->span = spanFrom(start);
    if (!sawCase) report(start, "`match` needs at least one `case`");
    return stmt;
}

Pattern* Parser::parsePattern() {
    SourceSpan start = cur().span;
    switch (cur().kind) {
    case TokenKind::Identifier: {
        const Token& name = advance();
        if (name.text == "_") return ctx_.make<WildcardPattern>(name.span);
        auto* p = ctx_.make<NamePattern>(name.span, std::string(name.text));
        if (accept(TokenKind::KwAs)) { // `case PortError as e:`
            const Token& binding = expect(TokenKind::Identifier, "a name after `as`");
            p->binding = std::string(binding.text);
            p->bindingSpan = binding.span;
            p->span = spanFrom(start);
        }
        return p;
    }
    case TokenKind::KwNone: advance(); return ctx_.make<NonePattern>(start);
    case TokenKind::IntLiteral:
    case TokenKind::FloatLiteral:
    case TokenKind::StringLiteral:
    case TokenKind::KwTrue:
    case TokenKind::KwFalse: {
        Expr* value = parsePrimary();
        return ctx_.make<LiteralPattern>(value->span, value);
    }
    case TokenKind::Minus:
        if (peekAhead(1).is(TokenKind::IntLiteral) || peekAhead(1).is(TokenKind::FloatLiteral)) {
            advance();
            Expr* literal = parsePrimary();
            auto* neg = ctx_.make<UnaryExpr>(spanFrom(start), UnaryOp::Neg, literal);
            return ctx_.make<LiteralPattern>(neg->span, neg);
        }
        break;
    default: break;
    }
    fail("expected a pattern (a literal, a name, `none` or `_`), found " + describeCurrent());
}

Stmt* Parser::parseTry() {
    SourceSpan start = advance().span;
    BlockStmt* body = parseBlock();
    auto* stmt = ctx_.make<TryStmt>(start, body);
    while (check(TokenKind::KwExcept)) {
        ExceptClause clause;
        SourceSpan clauseStart = advance().span;
        if (check(TokenKind::Colon)) fail("`except` needs an error type; write `except Error:` to catch every error");
        clause.types = parseTypeList();
        if (accept(TokenKind::KwAs)) {
            const Token& name = expect(TokenKind::Identifier, "a name after `as`");
            clause.binding = std::string(name.text);
            clause.bindingSpan = name.span;
        }
        clause.span = spanFrom(clauseStart);
        clause.body = parseBlock();
        stmt->excepts.push_back(std::move(clause));
    }
    if (accept(TokenKind::KwFinally)) stmt->finallyBody = parseBlock();
    stmt->span = spanFrom(start);
    if (stmt->excepts.empty() && !stmt->finallyBody)
        report(start, "`try:` needs at least one `except` clause or a `finally` block");
    return stmt;
}

Stmt* Parser::parseLock() {
    // `lock a, b:` holds the objects for the block (§22).
    SourceSpan start = advance().span;
    auto* stmt = ctx_.make<WithStmt>(start);
    stmt->isLock = true;
    stmt->lockFinal = accept(TokenKind::KwFinal); // `lock final a:`: for reading
    do {
        WithItem item;
        item.value = parseExpr();
        stmt->items.push_back(std::move(item));
    } while (accept(TokenKind::Comma));
    stmt->body = parseBlock();
    stmt->span = spanFrom(start);
    return stmt;
}

Stmt* Parser::parseWith() {
    SourceSpan start = advance().span;
    auto* stmt = ctx_.make<WithStmt>(start);
    do {
        WithItem item;
        if (check(TokenKind::Identifier) && peekAhead(1).is(TokenKind::Assign)) {
            const Token& name = advance();
            item.binding = std::string(name.text);
            item.bindingSpan = name.span;
            advance(); // '='
        }
        item.value = parseExpr();
        stmt->items.push_back(std::move(item));
    } while (accept(TokenKind::Comma));
    stmt->body = parseBlock();
    stmt->span = spanFrom(start);
    return stmt;
}

// ============================================================================
// Types
// ============================================================================

TypeExpr* Parser::parseType() {
    SourceSpan start = cur().span;
    if (accept(TokenKind::LParen)) { // `(A, B)`; `(A)` is just A
        auto* tuple = ctx_.make<TupleTypeExpr>(start);
        do tuple->elements.push_back(parseType());
        while (accept(TokenKind::Comma));
        expect(TokenKind::RParen, "')' to close the tuple type");
        TypeExpr* type = tuple;
        if (tuple->elements.size() == 1) type = tuple->elements[0];
        tuple->span = spanFrom(start);
        while (accept(TokenKind::Question)) type = ctx_.make<OptionalTypeExpr>(spanFrom(start), type);
        return type;
    }
    std::string qualifier;
    size_t qualified = qualifierLength(qualifier); // `shapes.Circle`
    const Token& nameTok =
        qualified ? takeQualified(qualified, qualifier, start) : expect(TokenKind::Identifier, "a type");
    auto* named = ctx_.make<NamedTypeExpr>(start, std::string(nameTok.text));
    named->qualifier = qualifier;
    if (check(TokenKind::LBrace) && isModifierWord(peekAhead(1)) && peekAhead(2).is(TokenKind::RBrace)) {
        advance();
        const Token& word = advance();
        named->modifier = std::string(word.text);
        named->modifierSpan = word.span;
        advance();
    }
    if (accept(TokenKind::LBracket)) {
        while (!check(TokenKind::RBracket)) {
            named->args.push_back(parseType());
            if (accept(TokenKind::KwRaises)) {
                named->raises = parseTypeList();
                break;
            }
            if (!accept(TokenKind::Comma)) break;
        }
        expect(TokenKind::RBracket, "']' to close the type arguments");
    }
    if (accept(TokenKind::LBrace)) {
        named->size = parseExpr();
        expect(TokenKind::RBrace, "'}' after the size");
    }
    named->span = spanFrom(start);
    TypeExpr* type = named;
    while (accept(TokenKind::Question)) type = ctx_.make<OptionalTypeExpr>(spanFrom(start), type);
    return type;
}

std::vector<TypeExpr*> Parser::parseTypeList() {
    std::vector<TypeExpr*> types;
    do types.push_back(parseType());
    while (accept(TokenKind::Comma));
    return types;
}

// ============================================================================
// Expressions
// ============================================================================

Expr* Parser::parseExprOrTuple() {
    SourceSpan start = cur().span;
    Expr* first = parseExpr();
    if (!check(TokenKind::Comma)) return first;
    auto* tuple = ctx_.make<TupleExpr>(start);
    tuple->elements.push_back(first);
    while (accept(TokenKind::Comma)) tuple->elements.push_back(parseExpr());
    tuple->span = spanFrom(start);
    return tuple;
}

Expr* Parser::parseExpr(int minPrecedence) {
    SourceSpan start = cur().span;
    Expr* e = parseBinary(minPrecedence);
    // `a if c else b` binds looser than every operator, as in Python: the condition is an
    // operator expression, and the `else` side may be another conditional (`a if x else b if y else c`).
    if (minPrecedence != 0 || !check(TokenKind::KwIf)) return e;
    advance();
    Expr* cond = parseBinary(0);
    expect(TokenKind::KwElse, "`else` in the conditional expression `a if condition else b`");
    Expr* otherwise = parseExpr();
    return ctx_.make<ConditionalExpr>(spanFrom(start), e, cond, otherwise);
}

Expr* Parser::parseBinary(int minPrecedence) {
    // `in` and `not in` (two tokens) are comparisons; other operators are one token.
    auto currentInfix = [&]() -> std::optional<InfixInfo> {
        if (check(TokenKind::KwIn)) return InfixInfo{BinaryOp::In, kPrecComparison};
        if (check(TokenKind::KwNot) && peekAhead(1).is(TokenKind::KwIn))
            return InfixInfo{BinaryOp::NotIn, kPrecComparison};
        return infixInfo(cur().kind);
    };
    auto skipInfix = [&](const InfixInfo& info) {
        advance();
        if (info.op == BinaryOp::NotIn) advance();
    };
    SourceSpan start = cur().span;
    Expr* lhs = parsePrefix();
    while (true) {
        std::optional<InfixInfo> info = currentInfix();
        if (!info || info->precedence <= minPrecedence) break;
        skipInfix(*info);
        Expr* rhs = parseExpr(info->precedence);
        std::optional<InfixInfo> next = currentInfix();
        bool chained = info->precedence == kPrecComparison && next && next->precedence == kPrecComparison;
        if (!chained) {
            lhs = ctx_.make<BinaryExpr>(spanFrom(start), info->op, lhs, rhs);
            continue;
        }
        // A chain of two or more comparisons: `a < b <= c`. Each middle operand is evaluated once.
        auto* chain = ctx_.make<CompareChainExpr>(start);
        chain->operands = {lhs, rhs};
        chain->ops = {info->op};
        while (next && next->precedence == kPrecComparison) {
            skipInfix(*next);
            chain->ops.push_back(next->op);
            chain->operands.push_back(parseExpr(kPrecComparison));
            next = currentInfix();
        }
        chain->span = spanFrom(start);
        lhs = chain;
    }
    return lhs;
}

Expr* Parser::parsePrefix() {
    SourceSpan start = cur().span;
    switch (cur().kind) {
    case TokenKind::KwNot: {
        advance();
        Expr* operand = parseExpr(kPrecUnary);
        return ctx_.make<UnaryExpr>(spanFrom(start), UnaryOp::Not, operand);
    }
    case TokenKind::Minus: {
        advance();
        Expr* operand = parseExpr(kPrecUnary);
        return ctx_.make<UnaryExpr>(spanFrom(start), UnaryOp::Neg, operand);
    }
    case TokenKind::Tilde: {
        advance();
        Expr* operand = parseExpr(kPrecUnary);
        return ctx_.make<UnaryExpr>(spanFrom(start), UnaryOp::Invert, operand);
    }
    case TokenKind::KwTry: {
        advance();
        bool optional = accept(TokenKind::Question);
        Expr* operand = parseExpr(); // `try` covers the whole expression after it
        return ctx_.make<TryExpr>(spanFrom(start), operand, optional);
    }
    case TokenKind::KwSpawn: {
        advance();
        bool daemon = accept(TokenKind::KwDaemon);
        Expr* target = parsePostfix(parsePrimary());
        auto* call = llvm::dyn_cast<CallExpr>(target);
        if (!call) failAt(target->span, "`spawn` needs a function call, like `spawn work(x)`");
        return ctx_.make<SpawnExpr>(spanFrom(start), call, daemon);
    }
    case TokenKind::KwCopy: {
        advance();
        expect(TokenKind::LParen, "'(' after `copy`");
        Expr* operand = parseExpr();
        expect(TokenKind::RParen, "')' to close `copy(...)`");
        return parsePostfix(ctx_.make<CopyExpr>(spanFrom(start), operand));
    }
    default: return parsePostfix(parsePrimary());
    }
}

Expr* Parser::parsePrimary() {
    const Token& tok = cur();
    SourceSpan start = tok.span;
    switch (tok.kind) {
    case TokenKind::IntLiteral: advance(); return ctx_.make<IntLiteralExpr>(start, std::string(tok.text));
    case TokenKind::FloatLiteral: advance(); return ctx_.make<FloatLiteralExpr>(start, std::string(tok.text));
    case TokenKind::StringLiteral: advance(); return ctx_.make<StringLiteralExpr>(start, tok.stringValue);
    case TokenKind::KwTrue: advance(); return ctx_.make<BoolLiteralExpr>(start, true);
    case TokenKind::KwFalse: advance(); return ctx_.make<BoolLiteralExpr>(start, false);
    case TokenKind::KwNone: advance(); return ctx_.make<NoneLiteralExpr>(start);
    case TokenKind::Identifier: {
        std::string qualifier;
        if (size_t length = qualifierLength(qualifier)) { // `geometry.area`
            const Token& name = takeQualified(length, qualifier, start);
            auto* e = ctx_.make<NameExpr>(spanFrom(start), std::string(name.text));
            e->qualifier = qualifier;
            return e;
        }
        advance();
        return ctx_.make<NameExpr>(start, std::string(tok.text));
    }
    case TokenKind::LParen: {
        advance();
        Expr* inner = parseExpr();
        if (check(TokenKind::Comma)) { // `(a, b)`
            auto* tuple = ctx_.make<TupleExpr>(start);
            tuple->elements.push_back(inner);
            while (accept(TokenKind::Comma)) {
                if (check(TokenKind::RParen))
                    fail("a tuple needs two or more elements, and there's no `(x,)`; use the value itself");
                tuple->elements.push_back(parseExpr());
            }
            expect(TokenKind::RParen, "')' to close the tuple");
            tuple->span = spanFrom(start);
            return tuple;
        }
        expect(TokenKind::RParen, "')' to close '('");
        return inner;
    }
    case TokenKind::LBracket: return parseListLiteral();
    case TokenKind::LBrace: return parseBraceLiteral();
    // An Error token was already reported by the lexer: fail() abandons the statement quietly.
    default: fail("expected an expression, found " + describeCurrent());
    }
}

Expr* Parser::parseListLiteral() {
    SourceSpan start = advance().span;
    auto* list = ctx_.make<ListLiteralExpr>(start);
    while (!check(TokenKind::RBracket)) {
        list->elements.push_back(parseExpr());
        if (!accept(TokenKind::Comma)) break;
    }
    expect(TokenKind::RBracket, "']' to close the list");
    list->span = spanFrom(start);
    return list;
}

Expr* Parser::parseBraceLiteral() {
    // `{}` and `{k: v, ...}` are maps; `{a, b, ...}` is a set. The first entry decides.
    SourceSpan start = advance().span;
    if (accept(TokenKind::RBrace)) return ctx_.make<MapLiteralExpr>(spanFrom(start));
    Expr* first = parseExpr();
    if (accept(TokenKind::Colon)) {
        auto* map = ctx_.make<MapLiteralExpr>(start);
        map->keys.push_back(first);
        map->values.push_back(parseExpr());
        while (accept(TokenKind::Comma)) {
            if (check(TokenKind::RBrace)) break;
            map->keys.push_back(parseExpr());
            expect(TokenKind::Colon, "':' between a key and its value");
            map->values.push_back(parseExpr());
        }
        expect(TokenKind::RBrace, "'}' to close the map");
        map->span = spanFrom(start);
        return map;
    }
    auto* set = ctx_.make<SetLiteralExpr>(start);
    set->elements.push_back(first);
    while (accept(TokenKind::Comma)) {
        if (check(TokenKind::RBrace)) break;
        set->elements.push_back(parseExpr());
    }
    expect(TokenKind::RBrace, "'}' to close the set");
    set->span = spanFrom(start);
    return set;
}

Expr* Parser::parsePostfix(Expr* base) {
    SourceSpan start = base->span;
    while (true) {
        switch (cur().kind) {
        case TokenKind::LParen: {
            advance();
            auto* call = ctx_.make<CallExpr>(start, base);
            while (!check(TokenKind::RParen)) {
                CallArg arg;
                if (check(TokenKind::Identifier) && peekAhead(1).is(TokenKind::Assign)) { // greeting="hi"
                    arg.name = std::string(cur().text);
                    arg.nameSpan = cur().span;
                    advance();
                    advance();
                } else if (!call->args.empty() && !call->args.back().name.empty()) {
                    fail("a positional argument can't come after a keyword argument (`" + call->args.back().name +
                         "=`)");
                }
                arg.isRef = accept(TokenKind::KwRef);
                arg.value = parseExpr();
                call->args.push_back(arg);
                if (!accept(TokenKind::Comma)) break;
            }
            expect(TokenKind::RParen, "')' to close the argument list");
            call->span = spanFrom(start);
            base = call;
            break;
        }
        case TokenKind::LBracket: base = parseBracketSuffix(base, /*isBrace=*/false); break;
        case TokenKind::LBrace: base = parseBracketSuffix(base, /*isBrace=*/true); break;
        case TokenKind::Dot: {
            advance();
            const Token& name = expect(TokenKind::Identifier, "a field or method name after '.'");
            base = ctx_.make<MemberExpr>(spanFrom(start), base, std::string(name.text), name.span);
            break;
        }
        default: return base;
        }
    }
}

// a[i], a[s:e], Pair[int, string]  (isBrace = false)
// a{s:e} (a view), int{32} (a size)  (isBrace = true)
Expr* Parser::parseBracketSuffix(Expr* base, bool isBrace) {
    SourceSpan start = base->span;
    advance();
    TokenKind close = isBrace ? TokenKind::RBrace : TokenKind::RBracket;
    const char* closeWhat = isBrace ? "'}'" : "']'";

    Expr* first = check(TokenKind::Colon) ? nullptr : parseExpr();
    if (accept(TokenKind::Colon)) {
        auto* slice = ctx_.make<SliceExpr>(start, base, isBrace);
        slice->start = first;
        if (!check(close)) slice->stop = parseExpr();
        expect(close, closeWhat);
        slice->span = spanFrom(start);
        return slice;
    }
    if (isBrace) {
        if (check(TokenKind::Comma))
            fail("expected ':' (for a view like `xs{1:3}`) or '}' (for a size like `int{32}`)");
        expect(close, closeWhat);
        // `set{ordered}`: a modifier word, not a name to look up.
        auto* name = llvm::dyn_cast<NameExpr>(first);
        if (name && (name->name == "ordered" || name->name == "unordered")) {
            auto* sized = ctx_.make<SizedExpr>(spanFrom(start), base, nullptr);
            sized->modifier = name->name;
            return sized;
        }
        return ctx_.make<SizedExpr>(spanFrom(start), base, first);
    }
    auto* index = ctx_.make<IndexExpr>(start, base);
    // A type argument may be optional: `alloc[T?](n)`, `list[int?]()`.
    auto optional = [&](Expr* e) -> Expr* {
        while (check(TokenKind::Question)) {
            SourceSpan at = e->span;
            advance();
            auto* opt = ctx_.make<SizedExpr>(spanFrom(at), e, nullptr);
            opt->modifier = "?";
            e = opt;
        }
        return e;
    };
    index->indices.push_back(optional(first));
    while (accept(TokenKind::Comma)) {
        if (check(close)) break;
        index->indices.push_back(optional(parseExpr()));
    }
    expect(close, closeWhat);
    index->span = spanFrom(start);
    return index;
}

} // namespace alder
