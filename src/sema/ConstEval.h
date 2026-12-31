// Compile-time evaluation (§16): runs the typed AST to compute `const` values.
//
// A `const` can call any function that has no side effects; the evaluator interprets it, with
// the language's own semantics (lists and objects are shared references, structs and tuples
// are values, integers can't overflow their type), and the result becomes a ConstValue that
// code generation turns into static data. Evaluation is capped at a number of steps, so a
// runaway loop is an error instead of a hung compiler.
#ifndef ALDER_SEMA_CONSTEVAL_H
#define ALDER_SEMA_CONSTEVAL_H

#include "parse/AST.h"
#include "sema/TypeChecker.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace alder {

struct CtList;
struct CtObject;

/// A value during compile-time evaluation.
struct CtValue {
    enum class K : uint8_t { Void, None, Int, Float, Bool, Str, List, View, Obj, Rec };
    K k = K::Void;
    __int128 i = 0; // Int; Bool (0 or 1); View: the start
    double f = 0;
    int64_t n = 0; // View: the length
    std::shared_ptr<const std::string> s;
    std::shared_ptr<CtList> list; // List; View: the list it looks into
    std::shared_ptr<CtObject> obj;
    std::shared_ptr<std::vector<CtValue>> rec; // a struct's fields or a tuple's elements (a value: copied on write)
    const Symbol* cls = nullptr;               // Rec: the struct (null for a tuple)
};

struct CtList {
    std::vector<CtValue> items;
};

struct CtObject {
    const Symbol* cls;
    std::unordered_map<const Symbol*, CtValue> fields;
};

class ConstEvaluator {
public:
    explicit ConstEvaluator(TypeChecker& checker) : tc_(checker) {}

    /// Compute `expr` (already type-checked) as the value of `name`, a constant of type `type`.
    /// Reports an error and returns nullopt if it can't be done.
    std::optional<ConstValue> run(Expr* expr, const Type* type, const std::string& name);

    static constexpr int64_t kDefaultStepLimit = 10'000'000;

private:
    enum class Flow { Normal, Return, Break, Continue };
    struct Frame {
        std::vector<std::pair<const Symbol*, CtValue>> vars;
        CtValue ret;
        CtValue self; // for `super()`
    };

    // ---- statements ----
    Flow exec(Stmt* stmt);
    Flow execBlock(BlockStmt* block);
    Flow execFor(ForStmt* stmt);
    Flow execMatch(MatchStmt* stmt);
    void execAssign(AssignStmt* assign);

    // ---- expressions ----
    CtValue eval(Expr* expr);
    CtValue evalName(NameExpr* name);
    CtValue evalBinary(BinaryOp op, const CtValue& a, const CtValue& b, const Type* type, const Type* operandType,
                       SourceSpan at);
    CtValue evalCall(CallExpr* call);
    CtValue evalMethodCall(CallExpr* call, MemberExpr* member);
    CtValue evalBuiltin(CallExpr* call, const std::string& name);
    CtValue evalIndex(IndexExpr* index);
    CtValue evalSlice(SliceExpr* slice);
    CtValue evalMember(MemberExpr* member);
    CtValue construct(CallExpr* call, const Symbol* cls);
    CtValue callFunction(FuncDecl* fn, CallExpr* call, std::vector<CtValue> args, const CtValue* self, Expr* selfPlace);
    std::vector<CtValue> evalArgs(CallExpr* call);
    CtValue callDunder(const CtValue& self, const Type* selfType, const char* name, std::vector<CtValue> args,
                       SourceSpan at);
    /// Where a value lives, for assignment: a variable, a field, a list element.
    CtValue& place(Expr* expr);

    // ---- values ----
    CtValue intValue(__int128 v, const Type* type, SourceSpan at);
    CtValue checkedInt(__int128 v, const Type* type, SourceSpan at);
    CtValue floatValue(double v, const Type* type);
    static CtValue boolValue(bool b);
    static CtValue noneValue();
    static CtValue strValue(std::string s);
    CtValue fromConst(const ConstValue& v, const Type* type);
    std::optional<ConstValue> toConst(const CtValue& v, const Type* type, SourceSpan at, const std::string& name);
    CtValue deepCopy(const CtValue& v);
    bool equal(const CtValue& a, const CtValue& b, const Type* type, SourceSpan at);
    int compare(const CtValue& a, const CtValue& b, const Type* type, SourceSpan at);
    std::string format(const CtValue& v, const Type* type, bool quoted, SourceSpan at);
    bool truthy(const CtValue& v) const { return v.i != 0; }
    int64_t length(const CtValue& seq) const;
    const CtValue& element(const CtValue& seq, int64_t k) const; // a list or view's element
    int64_t indexIn(const CtValue& seq, const CtValue& index, SourceSpan at) const;
    std::vector<CtValue> iterate(const CtValue& seq, const Type* type);
    static size_t fieldIndex(const Symbol* structSym, const Symbol* field);
    void makeUnique(CtValue& rec);

    // ---- frames and failure ----
    CtValue* lookup(const Symbol* sym);
    void bind(const Symbol* sym, CtValue v);
    void step(SourceSpan at);
    [[noreturn]] void fail(SourceSpan at, std::string msg, std::string help = "") const;
    /// Make sure a function's body has been type-checked; false if it has errors.
    bool ready(FuncDecl* fn);

    TypeChecker& tc_;
    std::vector<Frame> frames_;
    std::vector<CtValue> keepAlive_; // temporaries a place refers into, for the current statement
    int64_t steps_ = 0;
    size_t depth_ = 0;
    SourceSpan callSite_; // where the evaluation started (for the step limit)
};

} // namespace alder

#endif
