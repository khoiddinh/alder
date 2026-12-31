#pragma once

#include "basic/Diagnostic.h"
#include "parse/AST.h"
#include "sema/Modules.h"
#include "sema/Symbol.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alder {

/// Name resolution (§4): connects every name in the AST to the Symbol it means.
///
/// Scopes nest prelude → module → (type parameters) → function → blocks. Top-level
/// functions, types, constants and globals are hoisted, so function bodies can use them in
/// any order; a global's initializer may only use globals declared above it.
///
/// `x = v` assigns when `x` is visible in this or an enclosing scope, and otherwise declares
/// a new variable in the current block (`AssignStmt::declares`). Explicit declarations and
/// bindings (`x: T = v`, `final`, `const`, parameters, loop/except/with/case bindings) always
/// create a new name, and it's an error for one to clash with a variable of the same function.
class Resolver {
public:
    Resolver(SymbolTable& symbols, DiagnosticEngine& diags, const SourceManager& sources);

    /// One file on its own (for tests): every builtin is in scope, including those that
    /// otherwise live in a standard library module.
    void resolve(ModuleNode* module);
    /// Every module of a program, each in a scope of its own on top of the prelude's, with
    /// its imports bound.
    void resolveProgram(Program& program);

    /// The prelude scope's symbol for a builtin name (for tests and later passes).
    Symbol* builtin(const std::string& name) const;

private:
    enum class ScopeKind { Prelude, Module, TypeParams, Function, Block };

    struct Scope {
        ScopeKind kind;
        std::string label; // for blocks: "`if` block", "`for` loop", ...
        std::unordered_map<std::string, Symbol*> names;
        std::vector<Symbol*> order;
    };

    /// Per-function state.
    struct FunctionContext {
        FuncDecl* fn = nullptr;
        Symbol* ownerType = nullptr; // class/struct/interface for methods
        int loopDepth = 0;
        // Locals whose block has ended: name → (symbol, block label), for better errors.
        std::unordered_map<std::string, std::pair<Symbol*, std::string>> ended;
        // Every local, for the "never read" warning at the end of the function.
        struct LocalInfo {
            Symbol* symbol;
            std::string suggestion; // a similar visible variable, for the typo hint
        };
        std::vector<LocalInfo> locals;
        // First assignment of each name anywhere in the body, for "used before assigned".
        std::unordered_map<std::string, SourceSpan> assignedLater;
    };

    // ---- scopes ----
    /// Enters a scope for its lifetime: `ScopeGuard scope(*this, ScopeKind::Block, label);`.
    class [[nodiscard]] ScopeGuard {
    public:
        ScopeGuard(Resolver& resolver, ScopeKind kind, std::string label = {}) : resolver_(resolver) {
            resolver_.pushScope(kind, std::move(label));
        }
        ~ScopeGuard() { resolver_.popScope(); }
        ScopeGuard(const ScopeGuard&) = delete;
        ScopeGuard& operator=(const ScopeGuard&) = delete;

    private:
        Resolver& resolver_;
    };

    void pushScope(ScopeKind kind, std::string label = {}); // only through ScopeGuard (and the prelude)
    void popScope();
    Scope& current() { return *scopes_.back(); }
    Symbol* lookup(const std::string& name) const;
    Symbol* lookupInFunction(const std::string& name) const; // innermost scopes down to the function scope
    void insert(Symbol* sym);

    // ---- declarations ----
    void declarePrelude();
    void collectTopLevel(ModuleNode* module);
    void resolveModuleBody(ModuleNode* module);
    /// `from m import a, b as c`: the names, in the current (module) scope.
    void bindFromImport(ImportDecl* imp, Scope* target, const std::string& targetName);
    /// `m.name`: `name` in the module the qualifier `m` stands for; null (reported) if missing.
    Symbol* lookupQualified(const std::string& qualifier, const std::string& name, SourceSpan span);
    /// Reports declaring `name` where it would hide an imported module's qualifier.
    void checkNotQualifier(const std::string& name, SourceSpan span);
    void declareTopLevel(Symbol* sym);
    void collectMembers(Symbol* type, ClassDecl* cls);
    void collectMembers(Symbol* type, InterfaceDecl* iface);
    void addMember(Symbol* type, Symbol* member);
    void resolveClassHeader(ClassDecl* cls);
    void checkInheritanceCycles(const std::vector<ClassDecl*>& classes);
    void resolveGlobal(Stmt* stmt);
    void resolveClassBody(ClassDecl* cls);
    void resolveInterfaceBody(InterfaceDecl* iface);
    void declareTypeParams(std::vector<TypeParam>& params);
    void resolveFunction(FuncDecl* fn, Symbol* ownerType);
    void resolveFunctionBody(FuncDecl* fn, Symbol* ownerType);

    /// Declare a new local-like name (variable or binding) in the current scope.
    Symbol* declareLocal(SymbolKind kind, const std::string& name, SourceSpan span, Node* decl, const char* what);

    // ---- statements ----
    void resolveBlock(BlockStmt* block, const std::string& label, const std::function<void()>& predeclare = {});
    void resolveStmt(Stmt* stmt);
    void resolveAssign(AssignStmt* assign);
    void resolveUnpack(UnpackStmt* unpack);
    void resolveVarDecl(VarDeclStmt* decl, bool topLevel);
    void resolvePattern(Pattern* pattern);

    // ---- expressions and types ----
    void resolveExpr(Expr* expr);
    void resolveName(NameExpr* name);
    void resolveMember(MemberExpr* member);
    void resolveRefArgument(Expr* arg);
    void resolveType(TypeExpr* type);

    /// Report `name` as undefined, with the most useful hint available.
    void reportUndefined(const std::string& name, SourceSpan span, bool wantType);
    /// Why a variable can't be assigned (or passed as `ref`); nullopt if it can.
    std::optional<std::string> notAssignableReason(const Symbol* sym, const char* action) const;
    std::string suggest(const std::string& name, bool wantType, const Symbol* exclude = nullptr,
                        bool onlyVariables = false) const;
    void warnUnused();
    unsigned line(SourceSpan span) const;

    SymbolTable& symbols_;
    DiagnosticEngine& diags_;
    const SourceManager& sources_;

    std::vector<std::unique_ptr<Scope>> scopes_;
    Scope* prelude_ = nullptr;
    Symbol* superSymbol_ = nullptr;
    FunctionContext* fn_ = nullptr; // the function being resolved (owned by resolveFunction); null outside one
    Symbol* typeOwner_ = nullptr;   // class/interface whose body is being resolved (for `Self`)
    bool inTopLevelInit_ = false;
    std::unordered_set<Symbol*> pendingGlobals_; // globals not yet initialised at this point of the file
    struct Imported {
        Scope* scope;
        std::string name;
    };
    std::unordered_map<std::string, Imported> qualifiers_; // this module's plain imports
    /// Builtins (compiled by the compiler) that are found in a standard library module rather
    /// than everywhere: `math` has `sqrt`.
    static const std::vector<std::pair<std::string, std::vector<const char*>>> kHomedBuiltins;
    std::unordered_map<std::string, std::vector<Symbol*>> homed_;
    std::string stdModule_; // while collecting a standard library module's names: its name
    bool stdOnly_ = false;  // resolving a std method: the program's top-level names are hidden
    /// A builtin function, which a local of the same name hides (`max = 0`) with a warning.
    static bool hidable(const Symbol* sym);
};

} // namespace alder
