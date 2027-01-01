#pragma once

#include "basic/SourceManager.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace alder {

class Type;    // semantic type, filled in by the type checker (§5)
struct Symbol; // filled in by name resolution (§4)
class FuncDecl;
class InterfaceDecl;

// ============================================================================
// Node kinds. Every AST node records its kind for llvm::isa / dyn_cast.
// ============================================================================

enum class NodeKind {
    // Type expressions
    NamedType,    // int, list[int], int{32}, Stack[T], map{ordered}[K, V]
    OptionalType, // T?
    TupleType,    // (A, B)

    // Expressions
    IntLiteral,
    FloatLiteral,
    StringLiteral,
    BoolLiteral,
    NoneLiteral,
    ListLiteral,
    MapLiteral, // {k: v, ...} and {}
    SetLiteral, // {a, b, ...}
    Name,
    Unary,
    Binary,
    CompareChain, // a < b <= c
    Conditional,  // a if cond else b
    Call,
    Index,  // a[i], Stack[int], Pair[int, string]
    Slice,  // a[s:e] (copy) or a{s:e} (view)
    Sized,  // int{32}: a size modifier applied in expression position
    Member, // a.b
    Try,    // try e, try? e
    Copy,   // copy(e)
    Spawn,  // spawn f(x), spawn daemon f(x)
    Tuple,  // (a, b), and bare `a, b` after `return` and `=`
    ErrorExpr,
    FirstExpr = IntLiteral,
    LastExpr = ErrorExpr,

    // Match patterns
    WildcardPattern, // _
    NonePattern,     // none
    NamePattern,     // a binding, or a const (decided in sema)
    LiteralPattern,  // 1, "a", true, -1

    // Statements
    Block,
    ExprStmt,
    AssignStmt,
    VarDeclStmt, // x: T = v, final x = v, const X = v
    UnpackStmt,  // a, b = e; final a, _ = e; (final a: int, b: int) = e
    IfStmt,
    WhileStmt,
    ForStmt,
    ReturnStmt,
    BreakStmt,
    ContinueStmt,
    PassStmt,
    MatchStmt,
    RaiseStmt,
    TryStmt,
    AssertStmt,
    WithStmt,
    RegionStmt,
    UnsafeStmt,
    DeferStmt,
    DelStmt,
    FirstStmt = Block,
    LastStmt = DelStmt,

    // Declarations
    FuncDecl,
    ImportDecl, // import a.b as c; from a.b import x as y
    ClassDecl,  // class or struct
    InterfaceDecl,
    FieldDecl,
    Module,
};

const char* nodeKindName(NodeKind kind);

// ============================================================================
// Base classes
// ============================================================================

class Node {
public:
    virtual ~Node() = default;
    NodeKind kind() const { return kind_; }
    SourceSpan span;

protected:
    Node(NodeKind kind, SourceSpan span) : span(span), kind_(kind) {}

private:
    NodeKind kind_;
};

class TypeExpr : public Node {
public:
    static bool classof(const Node* n) {
        return n->kind() == NodeKind::NamedType || n->kind() == NodeKind::OptionalType ||
               n->kind() == NodeKind::TupleType;
    }

protected:
    using Node::Node;
};

class Expr : public Node {
public:
    const Type* type = nullptr; // set by the type checker
    static bool classof(const Node* n) { return n->kind() >= NodeKind::FirstExpr && n->kind() <= NodeKind::LastExpr; }

protected:
    using Node::Node;
};

class Pattern : public Node {
public:
    static bool classof(const Node* n) {
        return n->kind() >= NodeKind::WildcardPattern && n->kind() <= NodeKind::LiteralPattern;
    }

protected:
    using Node::Node;
};

class Stmt : public Node {
public:
    static bool classof(const Node* n) { return n->kind() >= NodeKind::FirstStmt && n->kind() <= NodeKind::LastStmt; }

protected:
    using Node::Node;
};

#define ALDER_NODE_CLASSOF(K) \
    static bool classof(const Node* n) { return n->kind() == NodeKind::K; }

// ============================================================================
// Type expressions
// ============================================================================

/// `name`, `name[args]`, `name{size}`; e.g. int, list[int], int{32}, Pair[int, string].
class NamedTypeExpr : public TypeExpr {
public:
    NamedTypeExpr(SourceSpan span, std::string name) : TypeExpr(NodeKind::NamedType, span), name(std::move(name)) {}
    std::string name;
    std::string qualifier;         // `shapes` in `shapes.Circle`: the imported module it's looked up in
    std::vector<TypeExpr*> args;   // generic / element type arguments
    std::vector<TypeExpr*> raises; // `thread[int raises IOError]`: what the thread's function raises
    Expr* size = nullptr;          // the 32 in int{32}
    std::string modifier;          // `ordered` or `unordered` in map{ordered}[K, V]
    SourceSpan modifierSpan;
    Symbol* symbol = nullptr;    // the type this name refers to
    const Type* bound = nullptr; // in an instantiated generic: the type argument `T` stands for
    ALDER_NODE_CLASSOF(NamedType)
};

class OptionalTypeExpr : public TypeExpr {
public:
    OptionalTypeExpr(SourceSpan span, TypeExpr* inner) : TypeExpr(NodeKind::OptionalType, span), inner(inner) {}
    TypeExpr* inner;
    ALDER_NODE_CLASSOF(OptionalType)
};

/// `(A, B, ...)`: two or more element types.
class TupleTypeExpr : public TypeExpr {
public:
    explicit TupleTypeExpr(SourceSpan span) : TypeExpr(NodeKind::TupleType, span) {}
    std::vector<TypeExpr*> elements;
    ALDER_NODE_CLASSOF(TupleType)
};

// ============================================================================
// Expressions
// ============================================================================

class IntLiteralExpr : public Expr {
public:
    IntLiteralExpr(SourceSpan span, std::string text) : Expr(NodeKind::IntLiteral, span), text(std::move(text)) {}
    std::string text; // as written, e.g. "1_000" or "0xFF"; converted in sema
    ALDER_NODE_CLASSOF(IntLiteral)
};

class FloatLiteralExpr : public Expr {
public:
    FloatLiteralExpr(SourceSpan span, std::string text) : Expr(NodeKind::FloatLiteral, span), text(std::move(text)) {}
    std::string text;
    ALDER_NODE_CLASSOF(FloatLiteral)
};

class StringLiteralExpr : public Expr {
public:
    StringLiteralExpr(SourceSpan span, std::string value)
        : Expr(NodeKind::StringLiteral, span), value(std::move(value)) {}
    std::string value; // escapes already applied
    ALDER_NODE_CLASSOF(StringLiteral)
};

class BoolLiteralExpr : public Expr {
public:
    BoolLiteralExpr(SourceSpan span, bool value) : Expr(NodeKind::BoolLiteral, span), value(value) {}
    bool value;
    ALDER_NODE_CLASSOF(BoolLiteral)
};

class NoneLiteralExpr : public Expr {
public:
    explicit NoneLiteralExpr(SourceSpan span) : Expr(NodeKind::NoneLiteral, span) {}
    ALDER_NODE_CLASSOF(NoneLiteral)
};

class ListLiteralExpr : public Expr {
public:
    explicit ListLiteralExpr(SourceSpan span) : Expr(NodeKind::ListLiteral, span) {}
    std::vector<Expr*> elements;
    ALDER_NODE_CLASSOF(ListLiteral)
};

/// `(a, b, ...)`: two or more elements (`(x)` is just `x`).
class TupleExpr : public Expr {
public:
    explicit TupleExpr(SourceSpan span) : Expr(NodeKind::Tuple, span) {}
    std::vector<Expr*> elements;
    ALDER_NODE_CLASSOF(Tuple)
};

/// `{k: v, ...}`; `{}` is an empty map.
class MapLiteralExpr : public Expr {
public:
    explicit MapLiteralExpr(SourceSpan span) : Expr(NodeKind::MapLiteral, span) {}
    std::vector<Expr*> keys;
    std::vector<Expr*> values;
    ALDER_NODE_CLASSOF(MapLiteral)
};

/// `{a, b, ...}` (never empty: `{}` is a map).
class SetLiteralExpr : public Expr {
public:
    explicit SetLiteralExpr(SourceSpan span) : Expr(NodeKind::SetLiteral, span) {}
    std::vector<Expr*> elements;
    ALDER_NODE_CLASSOF(SetLiteral)
};

class NameExpr : public Expr {
public:
    NameExpr(SourceSpan span, std::string name) : Expr(NodeKind::Name, span), name(std::move(name)) {}
    std::string name;
    std::string qualifier; // `geometry` in `geometry.area`: the imported module it's looked up in
    Symbol* symbol = nullptr;
    const Type* bound = nullptr; // in an instantiated generic: the type argument `T` stands for
    ALDER_NODE_CLASSOF(Name)
};

enum class UnaryOp { Neg, Not, Invert };
enum class BinaryOp {
    Add,
    Sub,
    Mul,
    Div,
    Mod,
    Eq,
    Ne,
    Lt,
    Le,
    Gt,
    Ge,
    In,
    NotIn,
    And,
    Or,
    Shl,
    Shr,
    LShr,
    BitAnd,
    BitOr,
    BitXor
};

const char* unaryOpSpelling(UnaryOp op);
const char* binaryOpSpelling(BinaryOp op);
/// The method a class defines to support the operator (`__add__`, `__lt__`; `!=` uses
/// `__eq__`), or null.
const char* binaryOpDunder(BinaryOp op);

class UnaryExpr : public Expr {
public:
    UnaryExpr(SourceSpan span, UnaryOp op, Expr* operand) : Expr(NodeKind::Unary, span), op(op), operand(operand) {}
    UnaryOp op;
    Expr* operand;
    ALDER_NODE_CLASSOF(Unary)
};

class BinaryExpr : public Expr {
public:
    BinaryExpr(SourceSpan span, BinaryOp op, Expr* lhs, Expr* rhs)
        : Expr(NodeKind::Binary, span), op(op), lhs(lhs), rhs(rhs) {}
    BinaryOp op;
    Expr* lhs;
    Expr* rhs;
    ALDER_NODE_CLASSOF(Binary)
};

/// Two or more comparisons in a row, as in Python: `a < b <= c` means `a < b and b <= c`,
/// with `b` evaluated once.
class CompareChainExpr : public Expr {
public:
    explicit CompareChainExpr(SourceSpan span) : Expr(NodeKind::CompareChain, span) {}
    std::vector<Expr*> operands; // always ops.size() + 1
    std::vector<BinaryOp> ops;   // comparison operators only
    ALDER_NODE_CLASSOF(CompareChain)
};

/// `then if cond else otherwise`, as in Python: only the chosen side is evaluated.
class ConditionalExpr : public Expr {
public:
    ConditionalExpr(SourceSpan span, Expr* then, Expr* cond, Expr* otherwise)
        : Expr(NodeKind::Conditional, span), then(then), cond(cond), otherwise(otherwise) {}
    Expr* then;
    Expr* cond;
    Expr* otherwise;
    ALDER_NODE_CLASSOF(Conditional)
};

struct CallArg {
    Expr* value;
    bool isRef = false; // f(ref x)
    std::string name;   // f(x=1): the parameter it's for (the type checker moves it to its place)
    SourceSpan nameSpan{};
    int written = -1; // its position as written, once keyword arguments have been moved
};

class CallExpr : public Expr {
public:
    CallExpr(SourceSpan span, Expr* callee) : Expr(NodeKind::Call, span), callee(callee) {}
    Expr* callee;
    std::vector<CallArg> args;
    FuncDecl* instance = nullptr; // set by the type checker: the copy of a generic function or method it calls
    // Set by the type checker when keyword arguments were moved: the argument indexes in the
    // order they're evaluated (as written, then the defaults filled in between). Indexes past
    // its end (defaults added at the end) come after, in order.
    std::vector<size_t> evalOrder;
    /// The argument indexes in evaluation order.
    std::vector<size_t> argOrder() const {
        std::vector<size_t> order = evalOrder;
        for (size_t k = evalOrder.size(); k < args.size(); ++k) order.push_back(k);
        return order;
    }
    ALDER_NODE_CLASSOF(Call)
};

class IndexExpr : public Expr {
public:
    IndexExpr(SourceSpan span, Expr* base) : Expr(NodeKind::Index, span), base(base) {}
    Expr* base;
    std::vector<Expr*> indices; // more than one only for type arguments: Pair[int, string]
    int tupleIndex = -1;        // set by the type checker for `p[k]` on a tuple (k made non-negative)
    ALDER_NODE_CLASSOF(Index)
};

class SliceExpr : public Expr {
public:
    SliceExpr(SourceSpan span, Expr* base, bool isView) : Expr(NodeKind::Slice, span), base(base), isView(isView) {}
    Expr* base;
    Expr* start = nullptr; // either bound may be omitted
    Expr* stop = nullptr;
    bool isView; // a{s:e} rather than a[s:e]
    ALDER_NODE_CLASSOF(Slice)
};

class SizedExpr : public Expr {
public:
    SizedExpr(SourceSpan span, Expr* base, Expr* size) : Expr(NodeKind::Sized, span), base(base), size(size) {}
    Expr* base;           // a type name such as `int`
    Expr* size;           // null when it's a modifier
    std::string modifier; // `ordered` or `unordered`: set{ordered}[int](); `?` for `T?` as a type argument
    ALDER_NODE_CLASSOF(Sized)
};

class MemberExpr : public Expr {
public:
    MemberExpr(SourceSpan span, Expr* base, std::string member, SourceSpan memberSpan)
        : Expr(NodeKind::Member, span), base(base), member(std::move(member)), memberSpan(memberSpan) {}
    Expr* base;
    std::string member;
    SourceSpan memberSpan;
    Symbol* staticMember = nullptr; // set for `ClassName.member`
    ALDER_NODE_CLASSOF(Member)
};

class TryExpr : public Expr {
public:
    TryExpr(SourceSpan span, Expr* operand, bool optional)
        : Expr(NodeKind::Try, span), operand(operand), optional(optional) {}
    Expr* operand;
    bool optional; // try? (turn the error into none)
    ALDER_NODE_CLASSOF(Try)
};

class CopyExpr : public Expr {
public:
    CopyExpr(SourceSpan span, Expr* operand) : Expr(NodeKind::Copy, span), operand(operand) {}
    Expr* operand;
    ALDER_NODE_CLASSOF(Copy)
};

class SpawnExpr : public Expr {
public:
    SpawnExpr(SourceSpan span, CallExpr* call, bool daemon) : Expr(NodeKind::Spawn, span), call(call), daemon(daemon) {}
    CallExpr* call;
    bool daemon;
    ALDER_NODE_CLASSOF(Spawn)
};

/// Placeholder where an expression failed to parse (the error was already reported).
class ErrorExpr : public Expr {
public:
    explicit ErrorExpr(SourceSpan span) : Expr(NodeKind::ErrorExpr, span) {}
    ALDER_NODE_CLASSOF(ErrorExpr)
};

/// Call `visit` on each direct subexpression of `expr`, in evaluation order (type arguments
/// and sizes, which aren't evaluated, are skipped).
void forEachChild(Expr* expr, const std::function<void(Expr*)>& visit);

// ============================================================================
// Patterns (match cases)
// ============================================================================

class WildcardPattern : public Pattern {
public:
    explicit WildcardPattern(SourceSpan span) : Pattern(NodeKind::WildcardPattern, span) {}
    ALDER_NODE_CLASSOF(WildcardPattern)
};

class NonePattern : public Pattern {
public:
    explicit NonePattern(SourceSpan span) : Pattern(NodeKind::NonePattern, span) {}
    ALDER_NODE_CLASSOF(NonePattern)
};

class NamePattern : public Pattern {
public:
    NamePattern(SourceSpan span, std::string name) : Pattern(NodeKind::NamePattern, span), name(std::move(name)) {}
    std::string name;
    Symbol* symbol = nullptr; // the new binding, or the constant it compares against
    bool isConstant = false;  // `case MAX:` where MAX is a const
    /// `case PortError:` or `case PortError as e:` on a class value: matches instances of the
    /// class `name` names (and its subclasses); `binding` names the value as that class.
    Symbol* typeSymbol = nullptr;
    std::string binding;
    SourceSpan bindingSpan;
    ALDER_NODE_CLASSOF(NamePattern)
};

class LiteralPattern : public Pattern {
public:
    LiteralPattern(SourceSpan span, Expr* value) : Pattern(NodeKind::LiteralPattern, span), value(value) {}
    Expr* value; // a literal, possibly negated
    ALDER_NODE_CLASSOF(LiteralPattern)
};

// ============================================================================
// Statements
// ============================================================================

class BlockStmt : public Stmt {
public:
    explicit BlockStmt(SourceSpan span) : Stmt(NodeKind::Block, span) {}
    std::vector<Stmt*> stmts;
    ALDER_NODE_CLASSOF(Block)
};

class ExprStmt : public Stmt {
public:
    ExprStmt(SourceSpan span, Expr* expr) : Stmt(NodeKind::ExprStmt, span), expr(expr) {}
    Expr* expr;
    ALDER_NODE_CLASSOF(ExprStmt)
};

/// `target = value`. When the target is a new name this declares it (decided in §4).
class AssignStmt : public Stmt {
public:
    AssignStmt(SourceSpan span, Expr* target, Expr* value)
        : Stmt(NodeKind::AssignStmt, span), target(target), value(value) {}
    Expr* target;
    Expr* value;
    bool declares = false;      // set by name resolution
    Symbol* declared = nullptr; // the new variable when `declares`
    std::optional<BinaryOp> op; // `x += v` etc.: the operator; never declares
    ALDER_NODE_CLASSOF(AssignStmt)
};

enum class Storage { Var, Final, Const };

/// One name on the left of an unpacking: a name, `_`, or `final name: T`.
struct UnpackTarget {
    std::string name; // "_" for the wildcard
    SourceSpan nameSpan;
    TypeExpr* type = nullptr; // optional annotation (parenthesised form)
    bool isFinal = false;
    Symbol* symbol = nullptr; // null for `_`
    bool declares = false;    // a new variable, rather than an existing one assigned
};

/// `a, b = e`: each name gets one element of the tuple `e`, which is evaluated first.
class UnpackStmt : public Stmt {
public:
    UnpackStmt(SourceSpan span, Expr* value) : Stmt(NodeKind::UnpackStmt, span), value(value) {}
    std::vector<UnpackTarget> targets;
    Expr* value;
    ALDER_NODE_CLASSOF(UnpackStmt)
};

/// `x: T = v`, `final x = v`, `final x: T = v`, `const X = v`.
class VarDeclStmt : public Stmt {
public:
    VarDeclStmt(SourceSpan span, Storage storage, std::string name, SourceSpan nameSpan)
        : Stmt(NodeKind::VarDeclStmt, span), storage(storage), name(std::move(name)), nameSpan(nameSpan) {}
    Storage storage;
    std::string name;
    SourceSpan nameSpan;
    TypeExpr* type = nullptr; // optional annotation
    Expr* init = nullptr;
    Symbol* symbol = nullptr;
    ALDER_NODE_CLASSOF(VarDeclStmt)
};

struct CondBlock {
    Expr* cond;
    BlockStmt* body;
};

class IfStmt : public Stmt {
public:
    explicit IfStmt(SourceSpan span) : Stmt(NodeKind::IfStmt, span) {}
    std::vector<CondBlock> branches; // if, then each elif
    BlockStmt* elseBody = nullptr;
    ALDER_NODE_CLASSOF(IfStmt)
};

class WhileStmt : public Stmt {
public:
    WhileStmt(SourceSpan span, Expr* cond, BlockStmt* body) : Stmt(NodeKind::WhileStmt, span), cond(cond), body(body) {}
    Expr* cond;
    BlockStmt* body;
    ALDER_NODE_CLASSOF(WhileStmt)
};

struct ForBinding {
    std::string name;
    SourceSpan nameSpan;
    TypeExpr* type = nullptr; // optional
    bool isRef = false;       // for ref p in pts
    Symbol* symbol = nullptr;
};

class ForStmt : public Stmt {
public:
    explicit ForStmt(SourceSpan span) : Stmt(NodeKind::ForStmt, span) {}
    std::vector<ForBinding> bindings;
    Expr* iterable = nullptr;
    BlockStmt* body = nullptr;
    // Set by the type checker: the bindings unpack each tuple element (`for a, b in pairs`), or
    // one binding gets `enumerate`'s or `items()`'s pair as a tuple (`for p in enumerate(xs)`).
    bool unpacks = false;
    bool pairAsTuple = false;
    ALDER_NODE_CLASSOF(ForStmt)
};

class ReturnStmt : public Stmt {
public:
    ReturnStmt(SourceSpan span, Expr* value) : Stmt(NodeKind::ReturnStmt, span), value(value) {}
    Expr* value; // null for a bare `return`
    ALDER_NODE_CLASSOF(ReturnStmt)
};

class BreakStmt : public Stmt {
public:
    explicit BreakStmt(SourceSpan span) : Stmt(NodeKind::BreakStmt, span) {}
    ALDER_NODE_CLASSOF(BreakStmt)
};

class ContinueStmt : public Stmt {
public:
    explicit ContinueStmt(SourceSpan span) : Stmt(NodeKind::ContinueStmt, span) {}
    ALDER_NODE_CLASSOF(ContinueStmt)
};

class PassStmt : public Stmt {
public:
    explicit PassStmt(SourceSpan span) : Stmt(NodeKind::PassStmt, span) {}
    ALDER_NODE_CLASSOF(PassStmt)
};

struct MatchCase {
    Pattern* pattern;
    BlockStmt* body;
};

class MatchStmt : public Stmt {
public:
    MatchStmt(SourceSpan span, Expr* subject) : Stmt(NodeKind::MatchStmt, span), subject(subject) {}
    Expr* subject;
    std::vector<MatchCase> cases;
    ALDER_NODE_CLASSOF(MatchStmt)
};

class RaiseStmt : public Stmt {
public:
    RaiseStmt(SourceSpan span, Expr* value) : Stmt(NodeKind::RaiseStmt, span), value(value) {}
    Expr* value;
    ALDER_NODE_CLASSOF(RaiseStmt)
};

struct ExceptClause {
    SourceSpan span;
    std::vector<TypeExpr*> types; // except A, B as e
    std::string binding;          // empty if there's no `as`
    SourceSpan bindingSpan;
    BlockStmt* body = nullptr;
    bool catchAll = false;           // `except e:`: every error that gets here, named `e`
    Symbol* symbol = nullptr;        // the `as e` binding (or the `except e:` one)
    std::vector<const Type*> caught; // the types listed (set by the type checker)
};

class TryStmt : public Stmt {
public:
    TryStmt(SourceSpan span, BlockStmt* body) : Stmt(NodeKind::TryStmt, span), body(body) {}
    BlockStmt* body;
    std::vector<ExceptClause> excepts;
    BlockStmt* finallyBody = nullptr;
    ALDER_NODE_CLASSOF(TryStmt)
};

class AssertStmt : public Stmt {
public:
    AssertStmt(SourceSpan span, Expr* cond, Expr* message)
        : Stmt(NodeKind::AssertStmt, span), cond(cond), message(message) {}
    Expr* cond;
    Expr* message; // optional
    ALDER_NODE_CLASSOF(AssertStmt)
};

struct WithItem {
    std::string binding; // `buf` in `with buf = alloc[int](n):`; empty if none
    SourceSpan bindingSpan;
    Expr* value;
    Symbol* symbol = nullptr;
};

/// `with threads:`, `with perftime("x"):`, `with a, b:`, `with buf = alloc[int](n):`
class WithStmt : public Stmt {
public:
    explicit WithStmt(SourceSpan span) : Stmt(NodeKind::WithStmt, span) {}
    std::vector<WithItem> items;
    bool isLock = false;    // `lock a, b:` (§22): the objects are locked for the block
    bool lockFinal = false; // `lock final a, b:`: for reading only (others may read too)
    BlockStmt* body = nullptr;
    ALDER_NODE_CLASSOF(WithStmt)
};

class RegionStmt : public Stmt {
public:
    RegionStmt(SourceSpan span, BlockStmt* body) : Stmt(NodeKind::RegionStmt, span), body(body) {}
    BlockStmt* body;
    ALDER_NODE_CLASSOF(RegionStmt)
};

class UnsafeStmt : public Stmt {
public:
    UnsafeStmt(SourceSpan span, BlockStmt* body) : Stmt(NodeKind::UnsafeStmt, span), body(body) {}
    BlockStmt* body;
    ALDER_NODE_CLASSOF(UnsafeStmt)
};

class DeferStmt : public Stmt {
public:
    DeferStmt(SourceSpan span, Stmt* body) : Stmt(NodeKind::DeferStmt, span), body(body) {}
    Stmt* body; // a simple statement, run when the enclosing block is left
    ALDER_NODE_CLASSOF(DeferStmt)
};

/// `del p, q`: frees memory from `alloc` (unsafe code), like C++'s `delete[]`. Objects aren't
/// deleted this way: they're freed when nothing refers to them (running their `__del__`).
class DelStmt : public Stmt {
public:
    DelStmt(SourceSpan span, std::vector<Expr*> targets) : Stmt(NodeKind::DelStmt, span), targets(std::move(targets)) {}
    std::vector<Expr*> targets;
    ALDER_NODE_CLASSOF(DelStmt)
};

// ============================================================================
// Declarations
// ============================================================================

struct TypeParam {
    std::string name;
    SourceSpan span;
    std::vector<TypeExpr*> constraints; // T: A + B
    Symbol* symbol = nullptr;
};

enum class ParamMode { Default, Final, Copy, Ref };
const char* paramModeSpelling(ParamMode mode);

struct Param {
    std::string name;
    SourceSpan span;
    ParamMode mode = ParamMode::Default;
    TypeExpr* type = nullptr; // null for `self`
    bool isSelf = false;
    Symbol* symbol = nullptr;
    // `= value` (§25): used when a call leaves the argument out. Evaluated by the caller, at
    // each such call (a clone of it is added to the call's arguments).
    Expr* defaultValue = nullptr;
};

class FuncDecl : public Node {
public:
    FuncDecl(SourceSpan span, std::string name, SourceSpan nameSpan)
        : Node(NodeKind::FuncDecl, span), name(std::move(name)), nameSpan(nameSpan) {}
    std::string name;
    SourceSpan nameSpan;
    std::vector<TypeParam> typeParams;
    std::vector<Param> params;
    TypeExpr* returnType = nullptr;
    std::vector<TypeExpr*> raises;
    BlockStmt* body = nullptr; // null for interface methods and `extern fn`
    bool isStatic = false;
    bool isExtern = false;
    bool isUnsafe = false;
    bool isAbstract = false; // a method of an abstract class written without a body
    /// Added by the type checker to an abstract class for a method of this interface that the
    /// class leaves to its subclasses (it has the interface's signature, `Self` being the class).
    InterfaceDecl* implicitFrom = nullptr;
    /// A standard library function whose first parameter is `self: string` (set by the
    /// resolver): a method of the built-in type, called as `s.split(",")`, and not a name.
    bool builtinMethod = false;
    Symbol* symbol = nullptr;
    FuncDecl* instanceOf = nullptr; // a generic function's copy for one list of type arguments
    ALDER_NODE_CLASSOF(FuncDecl)
};

class FieldDecl : public Node {
public:
    FieldDecl(SourceSpan span, std::string name, SourceSpan nameSpan)
        : Node(NodeKind::FieldDecl, span), name(std::move(name)), nameSpan(nameSpan) {}
    std::string name;
    SourceSpan nameSpan;
    TypeExpr* type = nullptr;
    Expr* init = nullptr; // default value
    bool isStatic = false;
    Symbol* symbol = nullptr;
    ALDER_NODE_CLASSOF(FieldDecl)
};

/// `class Name[T](Base){I1, I2}:` or `struct Name[T]{I}:`
class ClassDecl : public Node {
public:
    ClassDecl(SourceSpan span, bool isStruct, std::string name, SourceSpan nameSpan)
        : Node(NodeKind::ClassDecl, span), isStruct(isStruct), name(std::move(name)), nameSpan(nameSpan) {}
    bool isStruct;
    bool isAbstract = false; // `abstract class`: never constructed itself; may leave methods without a body
    std::string name;
    SourceSpan nameSpan;
    std::vector<TypeParam> typeParams;
    TypeExpr* base = nullptr;
    std::vector<TypeExpr*> interfaces;
    std::vector<FieldDecl*> fields;
    std::vector<FuncDecl*> methods;
    Symbol* symbol = nullptr;
    bool builtin = false;            // from the prelude (`Error` and friends)
    ClassDecl* instanceOf = nullptr; // a generic class's copy for one list of type arguments
    ALDER_NODE_CLASSOF(ClassDecl)
};

class InterfaceDecl : public Node {
public:
    InterfaceDecl(SourceSpan span, std::string name, SourceSpan nameSpan)
        : Node(NodeKind::InterfaceDecl, span), name(std::move(name)), nameSpan(nameSpan) {}
    std::string name;
    SourceSpan nameSpan;
    std::vector<TypeParam> typeParams;
    std::vector<FuncDecl*> methods; // signatures only
    Symbol* symbol = nullptr;
    InterfaceDecl* instanceOf = nullptr; // a generic interface's copy for one list of type arguments
    bool builtin = false;                // from the prelude (`Comparable` and friends)
    ALDER_NODE_CLASSOF(InterfaceDecl)
};

/// A whole source file: functions, classes, interfaces, and global declarations
/// (VarDeclStmt / AssignStmt).
/// One name of `from m import a, b as c`.
struct ImportedName {
    std::string name;
    SourceSpan span;
    std::string alias; // empty: imported under its own name
    SourceSpan aliasSpan;
};

/// `import a.b`, `import a.b as c`, `from a.b import x, y as z`. Only at the top of a file.
class ImportDecl : public Node {
public:
    ImportDecl(SourceSpan span, bool isFrom) : Node(NodeKind::ImportDecl, span), isFrom(isFrom) {}
    bool isFrom;
    std::vector<std::string> path; // a, b
    SourceSpan pathSpan;
    std::string alias; // `c` in `import a.b as c`
    SourceSpan aliasSpan;
    std::vector<ImportedName> names; // `from` only
    int unit = -1;                   // the module it loads, set by the loader

    std::string dotted() const;
    /// The name a plain `import` makes its module known by: `c`, or `a.b`.
    std::string qualifier() const { return alias.empty() ? dotted() : alias; }
    ALDER_NODE_CLASSOF(ImportDecl)
};

class ModuleNode : public Node {
public:
    explicit ModuleNode(SourceSpan span) : Node(NodeKind::Module, span) {}
    std::vector<Node*> items;
    ALDER_NODE_CLASSOF(Module)
};

#undef ALDER_NODE_CLASSOF

// ============================================================================
// Ownership
// ============================================================================

/// Owns every AST node; nodes point at each other with plain pointers.
class ASTContext {
public:
    template <typename T, typename... Args>
    T* make(Args&&... args) {
        auto node = std::make_unique<T>(std::forward<Args>(args)...);
        T* raw = node.get();
        nodes_.push_back(std::move(node));
        return raw;
    }

    size_t nodeCount() const { return nodes_.size(); }

private:
    std::vector<std::unique_ptr<Node>> nodes_;
};

} // namespace alder
