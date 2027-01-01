#pragma once

#include "basic/Diagnostic.h"
#include "lex/Token.h"
#include "parse/AST.h"

#include <optional>
#include <set>
#include <string>
#include <vector>

namespace alder {

/// Recursive-descent parser for declarations and statements, with a Pratt parser
/// for expressions.
///
/// Error recovery: when a statement fails to parse, the error is reported and the
/// parser skips to the end of that statement (and any indented block it opened), then
/// carries on, so one run reports every independent syntax error.
class Parser {
public:
    Parser(std::vector<Token> tokens, ASTContext& ctx, DiagnosticEngine& diags);

    ModuleNode* parseModule();

    /// Parse a single expression followed by end of input (used by unit tests).
    Expr* parseStandaloneExpr();

private:
    struct ParseAbort {}; // thrown after reporting an error; caught at statement level

    // ---- token access ----
    const Token& cur() const { return tokens_[pos_]; }
    const Token& peekAhead(size_t n) const;
    /// `ordered` or `unordered`, the modifier words of `map` and `set` (not keywords).
    static bool isModifierWord(const Token& tok) {
        return tok.is(TokenKind::Identifier) && (tok.text == "ordered" || tok.text == "unordered");
    }
    bool check(TokenKind kind) const { return cur().kind == kind; }
    bool accept(TokenKind kind);
    const Token& advance();
    const Token& expect(TokenKind kind, const char* what);
    SourceSpan spanFrom(SourceSpan start) const;

    [[noreturn]] void fail(const std::string& message);
    [[noreturn]] void failAt(SourceSpan span, const std::string& message);
    void report(SourceSpan span, const std::string& message);
    std::string describeCurrent() const;

    void synchronize();
    void skipIndentedBlock();

    // ---- imports ----
    ImportDecl* parseImport();
    /// At an identifier: how many identifiers long the `a.b` prefix naming an imported module
    /// is (the longest; 0 if none), and the prefix itself.
    size_t qualifierLength(std::string& qualifier) const;
    /// Consume `module.` (the prefix `qualifierLength` found) and the name after it.
    const Token& takeQualified(size_t length, const std::string& qualifier, SourceSpan start);
    std::set<std::string> qualifiers_; // what this file's plain `import`s are known by
    bool pastImports_ = false;

    // ---- declarations ----
    Node* parseTopLevelItem();
    enum class BodyRule { Required, Extern, InterfaceMethod, Optional };
    FuncDecl* parseFunc(bool isStatic, BodyRule rule);
    std::vector<TypeParam> parseTypeParams();
    Param parseParam();
    ClassDecl* parseClass(bool isAbstract = false);
    void parseClassMember(ClassDecl* cls);
    InterfaceDecl* parseInterface();

    // ---- statements ----
    BlockStmt* parseBlock();
    std::vector<Stmt*> parseStatementsUntilDedent();
    Stmt* parseStatement();
    Stmt* parseSimpleStatement();
    void expectEndOfStatement();
    Stmt* parseVarDecl(Storage storage);
    /// The rest of `a, b = e` once `first` (and the comma after it) has been seen.
    Stmt* parseUnpack(SourceSpan start, std::vector<UnpackTarget> targets);
    /// `(final a: int, b) = e`: the parenthesised, per-name form.
    Stmt* parseParenUnpack();
    UnpackTarget unpackTarget(Expr* expr);
    Stmt* parseIf();
    Stmt* parseWhile();
    Stmt* parseFor();
    Stmt* parseMatch();
    Pattern* parsePattern();
    Stmt* parseTry();
    Stmt* parseWith();
    Stmt* parseLock();

    // ---- types ----
    TypeExpr* parseType();
    std::vector<TypeExpr*> parseTypeList();

    // ---- expressions ----
    /// An expression; at the lowest precedence, including a conditional `a if c else b`.
    Expr* parseExpr(int minPrecedence = 0);
    /// Operators only: no conditional at the top (the condition of one).
    Expr* parseBinary(int minPrecedence);
    /// An expression, or a bare tuple `a, b, ...` (after `return` and on the right of `=`).
    Expr* parseExprOrTuple();
    Expr* parsePrefix();
    Expr* parsePostfix(Expr* base);
    Expr* parsePrimary();
    Expr* parseBracketSuffix(Expr* base, bool isBrace);
    Expr* parseListLiteral();
    Expr* parseBraceLiteral();

    std::vector<Token> tokens_;
    size_t pos_ = 0;
    uint32_t prevEnd_ = 0; // end offset of the last consumed token
    ASTContext& ctx_;
    DiagnosticEngine& diags_;
};

} // namespace alder
