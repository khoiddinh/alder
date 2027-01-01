#pragma once

#include "basic/Diagnostic.h"
#include "parse/AST.h"
#include "sema/Symbol.h"
#include "sema/Type.h"

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alder {

/// A value computed at compile time (`const` declarations, sizes like int{BITS}, match cases).
struct ConstValue {
    // Record: a struct's fields (in order) or a tuple's elements. An optional holds its value,
    // or is None.
    enum class Kind { Int, Float, Bool, String, List, Record, None } kind = Kind::Int;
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
    size_t minArgs = 0;          // fewer than params.size() with defaults (or constructors' defaulted fields)
    std::vector<Expr*> defaults; // each parameter's default value, or null (may be shorter than params)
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
    /// Generic code can only be instantiated with `ast` and `symbols`, where the copies go.
    TypeChecker(TypeContext& types, DiagnosticEngine& diags, const SourceManager& sources, ASTContext* ast = nullptr,
                SymbolTable* symbols = nullptr);

    void check(ModuleNode* module);
    /// Where types are made (code generation needs a few the program doesn't name).
    TypeContext& types() { return types_; }
    bool isSubclass(const Symbol* cls, const Symbol* base) const; // `cls` is `base` or derives from it
    bool implements(const Symbol* cls, const Symbol* iface) const;

    /// The compile-time value of a `const` symbol, if it has one.
    const ConstValue* constValue(Symbol* sym);
    /// The label of a `perftime("label")` call (checked to be a constant string).
    const std::string& perftimeLabel(const CallExpr* call) const { return perftimeLabels_.at(call); }
    /// An `atomic` operation's memory order (the `atomic` module's constants: 0 `RELAXED` to
    /// 4 `SEQ_CST`); nullopt for any other call.
    std::optional<int> atomicOrder(const CallExpr* call) const {
        auto it = atomicOrders_.find(call);
        return it == atomicOrders_.end() ? std::nullopt : std::optional<int>(it->second);
    }

    /// A function's parameter and return types (computed during checking; cached).
    const Signature& signature(FuncDecl* fn);

    /// The value of an integer literal as written (`1_000`, `0xFF`); nullopt if it's absurdly large.
    static std::optional<__int128> intLiteralValue(const IntLiteralExpr* lit);

    /// `-D NAME=value`: replaces a top-level `const`'s value (parsed by its type).
    void setDefines(std::map<std::string, std::string> defines) { defines_ = std::move(defines); }
    /// How many steps compile-time evaluation may take (statements, loop turns and calls).
    void setConstStepLimit(int64_t steps) { constStepLimit_ = steps; }
    /// A condition known at compile time (literals, operators and constants), or nullopt.
    std::optional<bool> constCondition(Expr* cond);
    /// A struct's field types, or a tuple's element types.
    std::vector<const Type*> recordFieldTypes(const Type* type);

private:
    friend class ConstEvaluator;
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
    void checkFunctionBody(FuncDecl* fn, Symbol* ownerType);
    // ---- class rules (TypeCheckerClasses.cpp) ----
    /// Overrides, interface conformance and field defaults, then `checkInitializer`.
    void checkClassRules(ClassDecl* cls);
    void checkImplementsAbstract(ClassDecl* cls); // a class that can be created has every method
    void addLeftInterfaceMethods(ClassDecl* cls); // an abstract class's interface methods it leaves out
    void checkDel(ClassDecl* cls, FuncDecl* del);
    /// `__init__` sets every field (and calls the base `__init__`) before using `self`.
    void checkInitializer(ClassDecl* cls, FuncDecl* init);
    /// An override or interface implementation raises no error its base method doesn't cover.
    /// An override or interface method is called through the other's signature too, so its
    /// parameter names (keyword arguments) and defaults must be the same.
    void checkSameParams(FuncDecl* fn, const Signature& sig, FuncDecl* other, const Signature& otherSig,
                         const std::string& where);
    void checkRaisesSubset(FuncDecl* fn, const Signature& sig, FuncDecl* base, const Signature& baseSig,
                           const std::string& what);
    void checkFunction(FuncDecl* fn, Symbol* ownerType);
    bool isGenericContext(FuncDecl* fn, Symbol* ownerType) const;

    // ---- statements ----
    void checkBlock(BlockStmt* block);
    void checkStmt(Stmt* stmt);
    void checkAssign(AssignStmt* assign);
    void checkCompoundAssign(AssignStmt* assign);
    void checkVarDecl(VarDeclStmt* decl, bool topLevel);
    void checkUnpack(UnpackStmt* unpack);
    const Type* synthTuple(TupleExpr* tuple, const Type* expected);
    /// Whether values of `type` can be ordered with `<` (numbers, strings, tuples of them).
    bool orderable(const Type* type) const;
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
    const Type* synthConditional(ConditionalExpr* c);
    const Type* synthUnary(UnaryExpr* un);
    const Type* synthList(ListLiteralExpr* list, const Type* expectedElem);
    const Type* synthCall(CallExpr* call);
    const Type* synthCallOf(CallExpr* call);
    /// Moves keyword arguments (`f(b=1)`) to their parameters' places, filling the gaps before
    /// them with defaults. False after reporting a wrong name or a parameter given twice.
    bool placeArgs(CallExpr* call, const Signature& sig, const std::string& calleeName);
    const Type* synthBuiltinCall(CallExpr* call, Symbol* builtin);
    const Type* synthConversion(CallExpr* call, const Type* target);
    const Type* synthConstruct(CallExpr* call, Symbol* type);
    const Type* synthMethodCall(CallExpr* call, MemberExpr* callee);
    const Type* synthBuiltinMethod(CallExpr* call, MemberExpr* callee, const Type* base, FuncDecl* fn);
    /// The standard library's method `name` of a built-in type, or null.
    FuncDecl* builtinMethod(const Type* base, const std::string& name) const;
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

    // ---- generics (TypeCheckerGenerics.cpp) ----
    using Bindings = std::unordered_map<const Symbol*, const Type*>;
    /// Records each type parameter's constraints (interfaces).
    void registerTypeParams(std::vector<TypeParam>& params);
    void registerGenerics(ModuleNode* module);
    /// `class Box{Container[int]}`: the class implements that copy of the generic interface.
    void resolveInterfaceArgs(ClassDecl* cls);
    const std::vector<Symbol*>& constraintsOf(const Symbol* typeParam) const;
    static bool hasTypeParams(const Type* type);
    const Type* substitute(const Type* type, const Bindings& bindings);
    const Signature& substitute(const Signature& sig, const Bindings& bindings);
    /// For `Stack[U]` (an applied generic type): Stack's own parameters bound to its arguments.
    Bindings bindingsOf(const Type* applied) const;
    /// A method's signature as seen through `base` (substituted for applied generic types).
    const Signature& memberSignature(const Type* base, FuncDecl* fn);
    const Type* memberFieldType(const Type* base, Symbol* field);
    /// A method one of a type parameter's constraints provides, with `Self` as the parameter.
    const Signature* constraintMethod(const Type* typeParam, const std::string& name);
    /// Whether `type` can stand for a type parameter constrained by `iface`; if not, why.
    bool satisfies(const Type* type, Symbol* iface, std::string* why = nullptr);
    bool checkConstraints(const std::vector<TypeParam>& params, const std::vector<const Type*>& args, SourceSpan at,
                          const std::string& what);
    const std::vector<TypeParam>* typeParamsOf(const Symbol* generic) const;
    /// The class, struct or interface `generic` with these (concrete) type arguments: a copy
    /// checked as ordinary code. Null after an error.
    Symbol* instantiateType(Symbol* generic, const std::vector<const Type*>& args, SourceSpan at);
    /// The generic function or method `fn` with these (concrete) type arguments.
    FuncDecl* instantiateFunction(FuncDecl* fn, const std::vector<const Type*>& args, Symbol* owner, SourceSpan at);
    /// A generic type named with type arguments (`Stack[int]`, `Pair[K, V]`): an instance, or
    /// inside generic code an applied type.
    const Type* applyTypeArgs(Symbol* generic, const std::vector<const Type*>& args, SourceSpan at);
    /// Works out a generic function's type arguments from a call's arguments (which it
    /// synthesizes, for checkArgs to use). False after reporting what couldn't be inferred.
    bool inferTypeArgs(CallExpr* call, const Signature& sig, const std::vector<TypeParam>& params, Bindings& bindings,
                       const std::string& calleeName);
    void unify(const Type* pattern, const Type* actual, Bindings& bindings, const std::vector<TypeParam>& params,
               std::vector<std::pair<const Symbol*, const Type*>>& conflicts);
    /// A call to a generic function (or constructor) once its type arguments are known: an
    /// instance's signature for concrete ones, a substituted one inside generic code.
    const Type* callGeneric(CallExpr* call, FuncDecl* fn, const std::vector<TypeParam>& params, Bindings bindings,
                            Symbol* owner, NameExpr* rename, const std::string& calleeName);
    const Type* constructGeneric(CallExpr* call, Symbol* generic, std::vector<const Type*> explicitArgs);
    /// Checks the copies made so far (and any they need).
    void checkInstances();
    const Type* synthOnce(Expr* expr);

    // ---- literals and constants ----
    bool isAdaptableLiteral(const Expr* expr) const;
    /// `1 << 63`, `-(60 * 60)`: operators on number literals only.
    bool isLiteralArithmetic(const Expr* expr) const;
    bool literalFits(Expr* literal, const Type* target);
    std::optional<ConstValue> evalConst(Expr* expr, bool report);

    // ---- rules ----
    bool assignable(const Type* from, const Type* to) const;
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
    int unsafe_ = 0; // inside an `unsafe fn` or an `unsafe:` block
    /// Report `what` (raw memory, a C call) unless it's in `unsafe` code.
    void requireUnsafe(SourceSpan at, const std::string& what);
    /// An `extern fn` or `unsafe fn` can only be called from `unsafe` code.
    void checkUnsafeCallee(CallExpr* call, FuncDecl* fn);
    /// Signatures: `extern fn` takes C types only; only `unsafe` functions mention `ptr`.
    void checkUnsafeSignature(FuncDecl* fn, const Signature& sig);

    std::unordered_map<const FuncDecl*, Signature> signatures_;
    std::unordered_map<Symbol*, ConstValue> constValues_;
    std::unordered_set<Symbol*> evaluating_; // const cycle guard
    std::unordered_set<const MatchStmt*> exhaustiveMatches_;
    std::unordered_map<Symbol*, Signature> constructors_; // synthesized constructors

    // ---- generics ----
    ASTContext* ast_ = nullptr;
    SymbolTable* symbolTable_ = nullptr;
    std::unordered_set<const Expr*> badDefaults_; // defaults whose own check failed: not checked again at calls
    std::unordered_set<const CallExpr*> placed_;  // calls whose keyword arguments found their parameters
    std::unordered_map<const Symbol*, std::vector<Symbol*>> constraints_;
    std::map<std::pair<const void*, std::vector<const Type*>>, Node*> instances_; // generic decl + args → copy
    std::unordered_map<const Symbol*, std::pair<Symbol*, std::vector<const Type*>>> instanceArgs_;
    std::vector<std::pair<FuncDecl*, Symbol*>> pendingFunctions_; // copies to check, with their owner
    std::vector<ClassDecl*> pendingClasses_;
    std::vector<Node*> newItems_;                              // copies of top-level declarations
    std::vector<std::pair<ClassDecl*, FuncDecl*>> newMethods_; // copies of generic methods
    std::deque<Signature> substituted_;
    std::unordered_set<const Expr*> presynthesized_; // call arguments already synthesized by inference
    /// The methods of built-in types written in the standard library (`fn split(self: string,
    /// ...)`, `fn reverse[T](self: list[T])`), by the type's kind and the method's name.
    std::map<std::pair<TypeKind, std::string>, FuncDecl*> builtinMethods_;
    std::unordered_map<const Node*, size_t> depth_; // how many copies led to each copy
    size_t depth = 0;                               // the depth of the copy being checked
    std::string chainStart_;                        // the first copy of the chain being checked
    const Type* valueError_ = nullptr;              // the prelude's, raised by int(s) and float(s)
    const Type* errorClass_ = nullptr;              // the prelude's `Error`, the base of every error
    /// Thread types whose errors are inferred: what's stored in each, and where it's written.
    struct InferredThread {
        std::vector<const Type*> sources;
        SourceSpan span;
    };
    mutable std::unordered_map<const Type*, InferredThread> inferredThreads_;
    mutable std::vector<std::pair<const Type*, const Type*>> inferredFlows_; // into types that list errors
    std::vector<const Symbol*> lockFinalHeld_; // names a `lock final` block holds for reading
    bool inferThreadErrors_ = false;           // a local variable's type is being read
    /// The same type, where an inferred thread type stands for any thread type with the same
    /// result (and is tied to it: see InferredThread).
    bool sameUpToInferred(const Type* a, const Type* b) const;
    /// Work out the inferred thread types' errors, then check where they went.
    void resolveInferredThreads();
    /// `except e:` variables, and (once the errors are worked out) what each can be.
    std::unordered_map<const Symbol*, std::vector<const Type*>> catchAllErrors_;
    /// Matches on an `except e:` variable, checked against what it can be once that's known.
    std::unordered_map<const MatchStmt*, std::vector<std::pair<const Type*, SourceSpan>>> errorMatches_;

    // ---- compile-time evaluation and purity (ConstEval.cpp) ----
    struct ImpureStep {
        std::string fn;   // the function doing it; empty for the constant's own expression
        std::string what; // "calls `print`"
        SourceSpan at;
    };
    struct Impurity { // why something can't run at compile time: a chain of calls, then the reason
        std::vector<ImpureStep> steps;
        std::string reason; // ", which does I/O"
    };
    std::optional<Impurity> impurityIn(Node* node, const std::string& owner);
    const std::optional<Impurity>& impurityOf(FuncDecl* fn);
    void explainImpurity(DiagnosticBuilder& d, const Impurity& impurity);
    std::optional<ConstValue> computeConst(Expr* init, const Type* type, const std::string& name);
    std::optional<ConstValue> defineValue(VarDeclStmt* decl, const Type* type, const std::string& text);
    /// Type-check a function's body now if it hasn't been (a constant needs to run it); false if
    /// it has errors.
    bool ensureChecked(FuncDecl* fn);
    bool ensureClassChecked(Symbol* cls);
    std::unordered_map<const FuncDecl*, std::optional<Impurity>> purity_;
    std::unordered_set<const FuncDecl*> purityBusy_;
    std::unordered_set<const FuncDecl*> checkedBodies_, failedBodies_;
    std::unordered_set<const ClassDecl*> checkedClasses_, failedClasses_;
    std::map<std::string, std::string> defines_;
    std::set<std::string> definesUsed_;
    int64_t constStepLimit_ = 10'000'000;

    // ---- checked errors (TypeCheckerErrors.cpp) ----
    struct Handler { // an enclosing `try:` block, while its body is walked
        TryStmt* stmt;
        std::vector<const Type*> catches; // every type its `except` clauses list
        std::vector<const Type*> raised;  // what its body can raise (for unreachable `except`s)
    };
    struct RaiseState {
        const std::vector<const Type*>* raises; // the function's `raises`; null outside functions
        std::string owner;                      // the function's name, for messages
        std::vector<Handler*> handlers;
        TryExpr* tryExpr = nullptr; // the innermost `try`/`try?` expression around the walk
        bool tryUsed = false;       // whether anything inside `tryExpr` can raise
    };
    RaiseState* raise_ = nullptr;

public:
    /// Whether `error` is one of `by` or a subclass of one.
    bool coveredBy(const Type* error, const std::vector<const Type*>& by) const;
    /// The type a class, struct or interface symbol names.
    const Type* typeOf(const Symbol* sym) { return typeOfSymbol(const_cast<Symbol*>(sym)); }
    /// The prelude's `ValueError` (raised by `int(s)` and `float(s)`).
    const Type* valueErrorType() const { return valueError_; }
    /// The errors a call can raise.
    std::vector<const Type*> calleeRaises(CallExpr* call);

private:
    void checkRaisesOfModule(ModuleNode* module);
    void checkRaises(BlockStmt* body, const std::vector<const Type*>* raises, const std::string& owner);
    void checkRaisesIn(Expr* expr);
    void raiseBlock(BlockStmt* block);
    void raiseStmt(Stmt* stmt);
    void raiseExpr(Expr* expr);
    /// Records `error` in the enclosing `try:` blocks it passes; true if one catches it.
    bool caughtByHandlers(const Type* error);
    /// The same, or the function's `raises` covers it.
    bool escape(const Type* error);
    void explainUnhandled(DiagnosticBuilder& d, const std::vector<const Type*>& errors, const std::string& passOn = "");
    void checkExcepts(TryStmt* stmt, const std::vector<const Type*>& raised);
    /// A `match` on an `except e:` variable handles every error it can be.
    void checkErrorMatch(MatchStmt* match, const std::vector<std::pair<const Type*, SourceSpan>>& cases);
    const Expr* forIterable_ = nullptr; // the `for` iterable being checked: only it may be `range(...)`
    std::unordered_map<const CallExpr*, std::string> perftimeLabels_;
    std::unordered_map<const CallExpr*, int> atomicOrders_;
    const Type* checkAtomic(CallExpr* call, const std::string& op);
    const Expr* withItem_ = nullptr; // the `with` item being checked: only it may be `perftime(...)`
};

} // namespace alder
