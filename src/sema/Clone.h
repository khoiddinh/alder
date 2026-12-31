// Copies of generic declarations, one per list of type arguments (§14).
#pragma once

#include "parse/AST.h"
#include "sema/Symbol.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace alder {

class Type;

/// Deep-copies a generic declaration so it can be type-checked and compiled as ordinary code.
/// Every type parameter in `bindings` becomes the type it's bound to (through the `bound`
/// field of the names that mention it); the copy's locals, parameters and members get fresh
/// symbols, while everything declared outside it (globals, functions, other types) is shared.
/// Spans are kept, so diagnostics still point at the generic source.
class Cloner {
public:
    Cloner(ASTContext& ast, SymbolTable& symbols, std::unordered_map<const Symbol*, const Type*> bindings)
        : ast_(ast), symbols_(symbols), bindings_(std::move(bindings)) {}

    /// A copy of `fn` named `name`; a method's copy belongs to `owner` (the same type, or a copy).
    FuncDecl* cloneFunction(FuncDecl* fn, const std::string& name, Symbol* owner);
    /// A copy of a generic class or struct named `name` (e.g. `Stack[int]`), without type parameters.
    ClassDecl* cloneClass(ClassDecl* cls, const std::string& name);
    InterfaceDecl* cloneInterface(InterfaceDecl* iface, const std::string& name);

    /// A copy of an expression that mentions nothing local (a parameter's default value).
    Expr* cloneExpr(Expr* e) { return expr(e); }

    /// The copy of `sym`, or `sym` itself if it's declared outside what was copied.
    Symbol* map(Symbol* sym) const;

private:
    FuncDecl* function(FuncDecl* fn, Symbol* sym);
    Symbol* fresh(Symbol* old, const std::string& name);
    Symbol* local(Symbol* sym); // a local or parameter: copied on first sight
    void fixDecls();

    TypeExpr* type(TypeExpr* t);
    Expr* expr(Expr* e);
    Pattern* pattern(Pattern* p);
    Stmt* stmt(Stmt* s);
    BlockStmt* block(BlockStmt* b);
    std::vector<TypeParam> typeParams(const std::vector<TypeParam>& params);

    ASTContext& ast_;
    SymbolTable& symbols_;
    std::unordered_map<const Symbol*, const Type*> bindings_;
    std::unordered_map<const Symbol*, Symbol*> symbolMap_;
    std::unordered_map<const Node*, Node*> nodes_;
    std::vector<std::pair<Symbol*, Node*>> created_; // fresh symbols and their original decl
};

} // namespace alder
