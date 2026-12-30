#pragma once

#include "basic/Diagnostic.h"
#include "lex/Token.h"
#include "parse/AST.h"

#include <optional>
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

    // ---- declarations ----
    Node* parseTopLevelItem();
    std::vector<Attribute> parseAttributes();
    enum class BodyRule { Required, Extern, InterfaceMethod };
    FuncDecl* parseFunc(std::vector<Attribute> attrs, bool isStatic, BodyRule rule);
    std::vector<TypeParam> parseTypeParams();
    Param parseParam();
    ClassDecl* parseClass();
    void parseClassMember(ClassDecl* cls);
    InterfaceDecl* parseInterface();

    // ---- statements ----
    BlockStmt* parseBlock();
    std::vector<Stmt*> parseStatementsUntilDedent();
    Stmt* parseStatement();
    Stmt* parseSimpleStatement();
    void expectEndOfStatement();
    Stmt* parseVarDecl(Storage storage);
    Stmt* parseIf();
    Stmt* parseWhile();
    Stmt* parseFor();
    Stmt* parseMatch();
    Pattern* parsePattern();
    Stmt* parseTry();
    Stmt* parseWith();

    // ---- types ----
    TypeExpr* parseType();
    std::vector<TypeExpr*> parseTypeList();

    // ---- expressions ----
    Expr* parseExpr(int minPrecedence = 0);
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
