#pragma once

#include "parse/AST.h"

#include <string>

namespace alder {

/// Text form of the AST used by `--dump-ast` and the tests.
///
/// Declarations and statements print as an indented outline (one per line, children
/// indented by two spaces); expressions print as S-expressions; types print as written:
///
///   fn factorial(n: int) -> int
///     var result: int = 1
///     while (<= i n)
///       assign result = (* result i)
///     return result
class ASTPrinter {
public:
    std::string print(const ModuleNode* module);
    std::string printExpr(const Expr* expr);
    std::string printType(const TypeExpr* type);

private:
    void line(const std::string& text);
    void printItem(const Node* node);
    void printFunc(const FuncDecl* fn);
    void printClass(const ClassDecl* cls);
    void printInterface(const InterfaceDecl* iface);
    void printStmt(const Stmt* stmt);
    void printBody(const BlockStmt* block);
    std::string stmtHeader(const Stmt* stmt); // single-line form of a simple statement
    std::string funcSignature(const FuncDecl* fn);
    std::string typeParams(const std::vector<TypeParam>& params);
    std::string pattern(const Pattern* p);

    std::string out_;
    int indent_ = 0;
};

} // namespace alder
