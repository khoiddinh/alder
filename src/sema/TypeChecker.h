#pragma once

#include "basic/Diagnostic.h"
#include "parse/AST.h"
#include "sema/Symbol.h"
#include "sema/Type.h"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alder {

/// A value computed at compile time (`const` declarations, sizes like int{BITS}, match cases).
struct ConstValue {
    enum class Kind { Int, Float, Bool, String, List } kind = Kind::Int;
    // Ints: value as a signed 128-bit number, so both int{64} and uint{64} ranges fit.
    __int128 i = 0;
    double f = 0;
    bool b = false;
    std::string s;
    std::vector<ConstValue> items;

    std::string str() const;
};

/// A function or method signature (without `self`).
struct Signature {
    std::vector<const Type*> params;
    std::vector<ParamMode> modes;
    std::vector<std::string> names;
    size_t minArgs = 0; // fewer than params.size() for constructors with defaulted fields
    const Type* ret = nullptr;
    std::vector<const Type*> raises;
    ParamMode selfMode = ParamMode::Default;
    FuncDecl* decl = nullptr; // null for synthesized signatures (struct and Error constructors)
    bool generic = false;
};

/// Type checking and inference (§5). Fills in Expr::type and Symbol::type, and reports type
/// errors. Inference is local: function signatures are always written out, and inside a body
/// every expression's type comes from its operands (synth) or from what the context expects
/// (check), which is how literals like `1`, `[]` and `none` get their types.
class TypeChecker {
public:
    TypeChecker(TypeContext& types, DiagnosticEngine& diags, const SourceManager& sources);

    void check(ModuleNode* module);
    /// Where types are made (code generation needs a few the program doesn't name).
    TypeContext& types() { return types_; }

    /// The compile-time value of a `const` symbol, if it has one.
    const ConstValue* constValue(Symbol* sym);
    /// The label of a `perftime("label")` call (checked to be a constant string).
    const std::string& perftimeLabel(const CallExpr* call) const { return perftimeLabels_.at(call); }

    /// A function's parameter and return types (computed during checking; cached).
    const Signature& signature(FuncDecl* fn);

    /// The value of an integer literal as written (`1_000`, `0xFF`); nullopt if it's absurdly large.
    static std::optional<__int128> intLiteralValue(const IntLiteralExpr* lit);

private:
    struct FunctionState {
        FuncDecl* fn = nullptr;
        Symbol* ownerType = nullptr;
        const Type* ret = nullptr;
    };

    // ---- declarations ----
    const Type* typeFrom(TypeExpr* type);
    const Type* typeOfSymbol(Symbol* sym); // the type named by a type symbol
    const Type* fieldType(Symbol* field);
    void checkGlobal(Stmt* stmt);
    void checkClass(ClassDecl* cls);
    // ---- class rules (TypeCheckerClasses.cpp) ----
    /// Overrides, interface conformance and field defaults, then `checkInitializer`.
    void checkClassRules(ClassDecl* cls);
    /// `__init__` sets every field (and calls the base `__init__`) before using `self`.
    void checkInitializer(ClassDecl* cls, FuncDecl* init);
    void checkFunction(FuncDecl* fn, Symbol* ownerType);
    bool isGenericContext(FuncDecl* fn, Symbol* ownerType) const;

    // ---- statements ----
    void checkBlock(BlockStmt* block);
    void checkStmt(Stmt* stmt);
    void checkAssign(AssignStmt* assign);
    void checkCompoundAssign(AssignStmt* assign);
    void checkVarDecl(VarDeclStmt* decl, bool topLevel);
    void checkFor(ForStmt* loop);
    void checkMatch(MatchStmt* match);
    void checkTry(TryStmt* stmt);
    void checkWith(WithStmt* stmt);
    void checkReturn(ReturnStmt* ret);
    void checkCondition(Expr* cond, const char* what);
    bool alwaysExits(const Stmt* stmt) const;
    bool blockExits(const BlockStmt* block) const;

    // ---- expressions ----
    const Type* synth(Expr* expr);
    const Type* checkExpr(Expr* expr, const Type* expected, const std::string& context = {});
    const Type* synthForDeclaration(Expr* value, const std::string& name, SourceSpan nameSpan);
    const Type* synthInner(Expr* expr);
    const Type* synthName(NameExpr* name);
    const Type* synthMember(MemberExpr* member);
    const Type* synthIndex(IndexExpr* index);
    const Type* synthSlice(SliceExpr* slice);
    const Type* synthBinary(BinaryExpr* bin);
    const Type* synthCompareChain(CompareChainExpr* chain);
    const Type* synthUnary(UnaryExpr* un);
    const Type* synthList(ListLiteralExpr* list, const Type* expectedElem);
    const Type* synthCall(CallExpr* call);
    const Type* synthBuiltinCall(CallExpr* call, Symbol* builtin);
    const Type* synthConversion(CallExpr* call, const Type* target);
    const Type* synthConstruct(CallExpr* call, Symbol* type);
    const Type* synthMethodCall(CallExpr* call, MemberExpr* callee);
    const Type* synthListMethod(CallExpr* call, MemberExpr* callee, const Type* base);
    const Type* synthTypeApplicationCall(CallExpr* call, IndexExpr* callee);

    // ---- maps and sets (TypeCheckerMaps.cpp) ----
    bool checkKeyType(const Type* key, bool ordered, SourceSpan at, const std::string& what);
    const Type* typeFromExpr(Expr* expr);
    const Type* inferElementType(const std::vector<Expr*>& items);
    void checkItems(const std::vector<Expr*>& items, const Type* type, const std::string& what);
    const Type* synthMapLiteral(MapLiteralExpr* map, const Type* expected);
    const Type* synthSetLiteral(SetLiteralExpr* set, const Type* expected);
    void checkMembership(Expr* lhs, const Type* lt, Expr* rhs, const Type* rt, SourceSpan span);
    const Type* synthMapMethod(CallExpr* call, MemberExpr* callee, const Type* base);
    const Type* checkArgs(CallExpr* call, const Signature& sig, const std::string& calleeName);
    const Type* comparisonResult(Expr* lhs, const Type* lt, BinaryOp op, Expr* rhs, const Type* rt, SourceSpan span);
    std::pair<const Type*, const Type*> synthOperands(Expr* lhs, Expr* rhs);
    const Signature* dunder(const Type* type, const std::string& name);

    // ---- literals and constants ----
    bool isAdaptableLiteral(const Expr* expr) const;
    bool literalFits(Expr* literal, const Type* target);
    std::optional<ConstValue> evalConst(Expr* expr, bool report);

    // ---- rules ----
    bool assignable(const Type* from, const Type* to) const;
    bool isSubclass(const Symbol* cls, const Symbol* base) const;
    bool implements(const Symbol* cls, const Symbol* iface) const;
    void reportMismatch(Expr* expr, const Type* found, const Type* expected, const std::string& context);
    bool isPlace(Expr* expr) const;
    /// If modifying through `expr` is forbidden, the reason; otherwise nullopt.
    std::optional<std::string> readOnlyReason(Expr* expr) const;
    std::optional<std::string> readOnlyHelp(Expr* expr) const;
    Symbol* rootSymbol(Expr* expr) const;
    void requireModifiable(Expr* expr, const std::string& action, SourceSpan at);
    /// A read-only heap value must not flow somewhere it could be modified from.
    void checkNoEscape(Expr* value, const Type* slot, const std::string& where);
    bool isErrorClass(const Type* type) const;
    void noteDeclaredHere(DiagnosticBuilder& d, const Symbol* sym);

    TypeContext& types_;
    DiagnosticEngine& diags_;
    const SourceManager& sources_;
    FunctionState fn_;

    std::unordered_map<const FuncDecl*, Signature> signatures_;
    std::unordered_map<Symbol*, ConstValue> constValues_;
    std::unordered_set<Symbol*> evaluating_; // const cycle guard
    std::unordered_set<const MatchStmt*> exhaustiveMatches_;
    std::unordered_map<Symbol*, Signature> constructors_; // synthesized constructors
    Signature errorConstructor_;
    const Expr* forIterable_ = nullptr; // the `for` iterable being checked: only it may be `range(...)`
    std::unordered_map<const CallExpr*, std::string> perftimeLabels_;
    const Expr* withItem_ = nullptr; // the `with` item being checked: only it may be `perftime(...)`
};

} // namespace alder
