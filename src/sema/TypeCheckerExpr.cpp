// Expression typing, literals and constants, and the assignability / `final` rules.
#include "sema/Clone.h"
#include "sema/TypeChecker.h"

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/Casting.h>

#include <cmath>
#include <cstdlib>
#include <functional>

using llvm::cast;
using llvm::dyn_cast;
using llvm::dyn_cast_or_null;
using llvm::isa;

namespace alder {

namespace {

/// An integer literal, possibly negated: `5`, `-0xFF`.
bool isIntegerLiteral(const Expr* e) {
    if (auto* un = dyn_cast<UnaryExpr>(e)) return un->op == UnaryOp::Neg && isa<IntLiteralExpr>(un->operand);
    return isa<IntLiteralExpr>(e);
}

std::string quoted(const std::string& s) { return "`" + s + "`"; }
std::string quoted(const Type* t) { return "`" + t->str() + "`"; }

bool isComparison(BinaryOp op) {
    return op == BinaryOp::Eq || op == BinaryOp::Ne || op == BinaryOp::Lt || op == BinaryOp::Le || op == BinaryOp::Gt ||
           op == BinaryOp::Ge || op == BinaryOp::In || op == BinaryOp::NotIn;
}

const char* opSpelling(BinaryOp op) {
    switch (op) {
    case BinaryOp::Add: return "+";
    case BinaryOp::Sub: return "-";
    case BinaryOp::Mul: return "*";
    case BinaryOp::Div: return "/";
    case BinaryOp::Mod: return "%";
    case BinaryOp::Eq: return "==";
    case BinaryOp::Ne: return "!=";
    case BinaryOp::Lt: return "<";
    case BinaryOp::Le: return "<=";
    case BinaryOp::Gt: return ">";
    case BinaryOp::Ge: return ">=";
    case BinaryOp::In: return "in";
    case BinaryOp::NotIn: return "not in";
    case BinaryOp::And: return "and";
    case BinaryOp::Or: return "or";
    case BinaryOp::Shl: return "<<";
    case BinaryOp::Shr: return ">>";
    case BinaryOp::LShr: return ">>>";
    case BinaryOp::BitAnd: return "&";
    case BinaryOp::BitOr: return "|";
    case BinaryOp::BitXor: return "^";
    }
    return "?";
}

const char* dunderName(BinaryOp op) { return binaryOpDunder(op); }

std::string int128Str(__int128 v) {
    if (v == 0) return "0";
    bool neg = v < 0;
    unsigned __int128 u = neg ? -static_cast<unsigned __int128>(v) : static_cast<unsigned __int128>(v);
    std::string out;
    for (; u > 0; u /= 10) out.insert(out.begin(), static_cast<char>('0' + static_cast<int>(u % 10)));
    return neg ? "-" + out : out;
}

} // namespace

// ============================================================================
// Rules
// ============================================================================

bool TypeChecker::isSubclass(const Symbol* cls, const Symbol* base) const {
    for (const Symbol* s = cls; s; s = s->base)
        if (s == base) return true;
    return false;
}

bool TypeChecker::implements(const Symbol* cls, const Symbol* iface) const {
    for (const Symbol* s = cls; s; s = s->base)
        for (const Symbol* i : s->interfaces)
            if (i == iface) return true;
    return false;
}

bool TypeChecker::isErrorClass(const Type* type) const {
    if (!type->isClass()) return false;
    for (const Symbol* s = type->decl; s; s = s->base)
        if (s->isBuiltin && s->name == "Error") return true;
    return false;
}

bool TypeChecker::sameUpToInferred(const Type* a, const Type* b) const {
    if (a == b) return true;
    if (!a || !b || a->kind != b->kind || a->ordered != b->ordered) return false;
    switch (a->kind) {
    case TypeKind::Thread:
        if (!(a->inferred || b->inferred) || !sameUpToInferred(a->elem, b->elem)) return false;
        // The same type: each takes the other's errors, and must raise no more than it.
        if (a->inferred) inferredThreads_[a].sources.push_back(b);
        if (b->inferred) inferredThreads_[b].sources.push_back(a);
        if (!b->inferred) inferredFlows_.push_back({a, b});
        if (!a->inferred) inferredFlows_.push_back({b, a});
        return true;
    case TypeKind::List:
    case TypeKind::View:
    case TypeKind::Ptr:
    case TypeKind::Channel:
    case TypeKind::Optional:
    case TypeKind::Set: return sameUpToInferred(a->elem, b->elem);
    case TypeKind::Map: return sameUpToInferred(a->key, b->key) && sameUpToInferred(a->elem, b->elem);
    case TypeKind::Tuple:
        if (a->elems.size() != b->elems.size()) return false;
        for (size_t i = 0; i < a->elems.size(); ++i)
            if (!sameUpToInferred(a->elems[i], b->elems[i])) return false;
        return true;
    default: return false;
    }
}

bool TypeChecker::assignable(const Type* from, const Type* to) const {
    if (from == to || from->isError() || to->isError()) return true;
    if (!inferredThreads_.empty() && !from->is(TypeKind::Thread) && sameUpToInferred(from, to)) return true;
    if (to->is(TypeKind::Optional)) {
        if (from->is(TypeKind::None)) return true;
        if (from->is(TypeKind::Optional)) return from->elem->isClass() && assignable(from->elem, to->elem);
        return assignable(from, to->elem);
    }
    if (to->is(TypeKind::View) && from->is(TypeKind::List)) return from->elem == to->elem;
    // A thread whose errors the other's list covers: its `join()` raises no more than promised.
    if (from->is(TypeKind::Thread) && to->is(TypeKind::Thread) && from->elem == to->elem) {
        if (to->inferred) { // it takes on the errors of what's stored in it
            inferredThreads_[to].sources.push_back(from);
            return true;
        }
        if (from->inferred) { // checked once its errors are known
            inferredFlows_.push_back({from, to});
            return true;
        }
    }
    if (from->is(TypeKind::Thread) && to->is(TypeKind::Thread))
        return from->elem == to->elem && std::all_of(from->elems.begin(), from->elems.end(),
                                                     [&](const Type* e) { return coveredBy(e, to->elems); });
    if (from->isClass() && to->isClass()) return isSubclass(from->decl, to->decl);
    if (from->is(TypeKind::Class) && to->is(TypeKind::Interface)) return implements(from->decl, to->decl);
    return false;
}

void TypeChecker::reportMismatch(Expr* expr, const Type* found, const Type* expected, const std::string& context) {
    std::string what = context.empty() ? "this" : context;
    auto d = diags_.error(expr->span, what + " should be " + quoted(expected) + ", but it's " + quoted(found));
    if (expected->isNumeric() && found->isNumeric())
        d.help("there are no implicit number conversions; write `" + expected->str() + "(...)` to convert");
    else if (expected->is(TypeKind::String) && (found->isNumeric() || found->is(TypeKind::Bool)))
        d.help("write `str(...)` to convert it to a string");
    else if (found->is(TypeKind::Optional) && assignable(found->elem, expected))
        d.help("this might be `none`; use `match` to get the value out");
    else if (found->is(TypeKind::View) && expected->is(TypeKind::List))
        d.help("a view isn't a list; write `copy(...)` to make a new list from it");
    else if (found->is(TypeKind::Class) && expected->is(TypeKind::Interface))
        d.note(quoted(found) + " doesn't list " + quoted(expected) + " among its interfaces");
}

bool TypeChecker::isPlace(Expr* expr) const {
    if (auto* name = dyn_cast<NameExpr>(expr)) return name->symbol && name->symbol->isVariable();
    if (auto* member = dyn_cast<MemberExpr>(expr)) {
        if (member->staticMember) return member->staticMember->kind == SymbolKind::Field;
        return true;
    }
    return isa<IndexExpr>(expr);
}

Symbol* TypeChecker::rootSymbol(Expr* expr) const {
    while (true) {
        if (auto* name = dyn_cast<NameExpr>(expr)) return name->symbol;
        if (auto* m = dyn_cast<MemberExpr>(expr)) {
            if (m->staticMember) return m->staticMember;
            expr = m->base;
        } else if (auto* i = dyn_cast<IndexExpr>(expr)) {
            expr = i->base;
        } else if (auto* s = dyn_cast<SliceExpr>(expr)) {
            if (!s->isView) return nullptr; // a [] slice is a new list
            expr = s->base;
        } else {
            return nullptr;
        }
    }
}

std::optional<std::string> TypeChecker::readOnlyReason(Expr* expr) const {
    if (auto* c = dyn_cast<ConditionalExpr>(expr)) { // it may be either side
        if (auto reason = readOnlyReason(c->then)) return reason;
        return readOnlyReason(c->otherwise);
    }
    // Fields, elements and views of something read-only are read-only too (deep `final`).
    Expr* e = expr;
    // Whether the place is stored inline in `e` (a struct, or a field of one): changing it then
    // changes `e` itself.
    bool inline_ = expr->type && expr->type->isStruct();
    while (true) {
        if (auto* m = dyn_cast<MemberExpr>(e); m && !m->staticMember) {
            inline_ = inline_ && m->base->type && m->base->type->isStruct();
            e = m->base;
        } else if (auto* i = dyn_cast<IndexExpr>(e)) {
            if (inline_ && i->base->type && i->base->type->is(TypeKind::Tuple))
                return quoted(std::string(sources_.text(expr->span))) + " is part of a tuple, whose elements are fixed";
            inline_ = false; // a list element lives in the list
            e = i->base;
        } else if (auto* s = dyn_cast<SliceExpr>(e); s && s->isView) {
            e = s->base;
        } else {
            break;
        }
    }
    Symbol* sym = nullptr;
    if (auto* name = dyn_cast<NameExpr>(e))
        sym = name->symbol;
    else if (auto* m = dyn_cast<MemberExpr>(e))
        sym = m->staticMember;
    if (!sym || !sym->readOnly) return std::nullopt;

    std::string desc;
    if (std::ranges::find(lockFinalHeld_, sym) != lockFinalHeld_.end())
        desc = "is held for reading by `lock final`";
    else if (sym->kind == SymbolKind::Param && sym->name == "self")
        desc = sym->paramMode == ParamMode::Final ? "is read-only in this method (it takes `final self`)"
                                                  : "is read-only in struct methods";
    else if (sym->storage == Storage::Const)
        desc = "is a constant";
    else if (sym->storage == Storage::Final)
        desc = "is final";
    else if (sym->kind == SymbolKind::Param && sym->paramMode == ParamMode::Final)
        desc = "is a `final` parameter";
    else
        desc = "refers to a final value";
    std::string n = quoted(sym->name);
    if (e == expr) return n + " " + desc;
    return quoted(std::string(sources_.text(expr->span))) + " is part of " + n + ", which " + desc;
}

std::optional<std::string> TypeChecker::readOnlyHelp(Expr* expr) const {
    Symbol* sym = rootSymbol(expr);
    if (!sym) return std::nullopt;
    if (std::ranges::find(lockFinalHeld_, sym) != lockFinalHeld_.end())
        return "write `lock " + sym->name + ":` instead to change it in the block";
    if (sym->kind == SymbolKind::Param && sym->name == "self")
        return sym->paramMode == ParamMode::Final ? "change `final self` to `self` if this method needs to modify it"
                                                  : "write `ref self` to let this struct method modify `self`";
    if (sym->kind == SymbolKind::Param && sym->paramMode == ParamMode::Final)
        return "remove `final` from the parameter if the function needs to modify it, or work on `copy(" + sym->name +
               ")`";
    if (sym->storage == Storage::Var) return "work on `copy(...)` of it instead";
    return std::nullopt;
}

void TypeChecker::requireModifiable(Expr* expr, const std::string& action, SourceSpan at) {
    auto reason = readOnlyReason(expr);
    if (!reason) return;
    auto d = diags_.error(at, *reason + ", so it can't be " + action);
    if (auto help = readOnlyHelp(expr)) d.help(*help);
    Symbol* sym = rootSymbol(expr);
    if (sym && sym->storage == Storage::Var && !(sym->kind == SymbolKind::Param)) noteDeclaredHere(d, sym);
}

/// A read-only heap value flowing somewhere it could be modified from.
static bool escapes(const Type* t) { return t && t->isModifiableHeap(); }

// ============================================================================
// Literals and constants
// ============================================================================

std::optional<__int128> TypeChecker::intLiteralValue(const IntLiteralExpr* lit) {
    std::string digits;
    for (char c : lit->text)
        if (c != '_') digits += c;
    unsigned radix = 10;
    size_t start = 0;
    if (digits.size() > 2 && digits[0] == '0') {
        char p = static_cast<char>(digits[1] | 0x20);
        if (p == 'x')
            radix = 16;
        else if (p == 'b')
            radix = 2;
        else if (p == 'o')
            radix = 8;
        if (radix != 10) start = 2;
    }
    unsigned __int128 v = 0;
    const unsigned __int128 limit = static_cast<unsigned __int128>(1) << 100;
    for (size_t i = start; i < digits.size(); ++i) {
        char c = digits[i];
        unsigned d = c >= '0' && c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
        v = v * radix + d;
        if (v > limit) return std::nullopt;
    }
    return static_cast<__int128>(v);
}

bool TypeChecker::isAdaptableLiteral(const Expr* expr) const {
    if (isa<IntLiteralExpr>(expr) || isa<FloatLiteralExpr>(expr) || isa<NoneLiteralExpr>(expr) ||
        isa<ListLiteralExpr>(expr))
        return true;
    if (auto* un = dyn_cast<UnaryExpr>(expr))
        return un->op == UnaryOp::Neg && (isa<IntLiteralExpr>(un->operand) || isa<FloatLiteralExpr>(un->operand));
    return false;
}

bool TypeChecker::isLiteralArithmetic(const Expr* expr) const {
    auto operand = [&](const Expr* e) {
        return isa<IntLiteralExpr>(e) || isa<FloatLiteralExpr>(e) || isLiteralArithmetic(e);
    };
    if (auto* un = dyn_cast<UnaryExpr>(expr)) // `-(1 << 4)`, `~0`
        return (un->op == UnaryOp::Neg && isLiteralArithmetic(un->operand)) ||
               (un->op == UnaryOp::Invert && operand(un->operand));
    auto* bin = dyn_cast<BinaryExpr>(expr);
    if (!bin) return false;
    switch (bin->op) {
    case BinaryOp::Add:
    case BinaryOp::Sub:
    case BinaryOp::Mul:
    case BinaryOp::Div:
    case BinaryOp::Mod:
    case BinaryOp::Shl:
    case BinaryOp::Shr:
    case BinaryOp::LShr:
    case BinaryOp::BitAnd:
    case BinaryOp::BitOr:
    case BinaryOp::BitXor: return operand(bin->lhs) && operand(bin->rhs);
    default: return false;
    }
}

/// Check an int or float literal (possibly negated) against a numeric target type.
bool TypeChecker::literalFits(Expr* literal, const Type* target) {
    bool negative = false;
    Expr* inner = literal;
    if (auto* un = dyn_cast<UnaryExpr>(literal)) {
        negative = true;
        inner = un->operand;
    }
    if (auto* lit = dyn_cast<IntLiteralExpr>(inner)) {
        std::optional<__int128> v = intLiteralValue(lit);
        if (target->is(TypeKind::Float)) return true; // `x: float = 1` is 1.0
        if (!target->isInteger()) return false;
        auto [lo, hi] = [&] {
            if (target->isSigned) {
                __int128 max = (static_cast<__int128>(1) << (target->bits - 1)) - 1;
                return std::pair<__int128, __int128>{-max - 1, max};
            }
            return std::pair<__int128, __int128>{0, (static_cast<__int128>(1) << target->bits) - 1};
        }();
        __int128 value = v ? (negative ? -*v : *v) : hi + 1;
        if (value < lo || value > hi) {
            auto d = diags_.error(literal->span, (v ? int128Str(value) : std::string("this number")) +
                                                     " doesn't fit in " + quoted(target));
            d.note(quoted(target) + " holds " + int128Str(lo) + " to " + int128Str(hi));
            if (target == types_.intType() && value > hi) d.help("use `uint{64}` for values up to 2^64 - 1");
        }
        return true;
    }
    if (isa<FloatLiteralExpr>(inner)) return target->is(TypeKind::Float);
    return false;
}

std::optional<ConstValue> TypeChecker::evalConst(Expr* expr, bool report) {
    using K = ConstValue::Kind;
    auto fail = [&](const std::string& msg) -> std::optional<ConstValue> {
        if (report) diags_.error(expr->span, msg);
        return std::nullopt;
    };
    ConstValue out;
    if (auto* lit = dyn_cast<IntLiteralExpr>(expr)) {
        std::optional<__int128> v = intLiteralValue(lit);
        if (!v) return fail("this number is too large");
        out.kind = K::Int;
        out.i = *v;
        return out;
    }
    if (auto* lit = dyn_cast<FloatLiteralExpr>(expr)) {
        std::string t;
        for (char c : lit->text)
            if (c != '_') t += c;
        out.kind = K::Float;
        out.f = std::strtod(t.c_str(), nullptr);
        return out;
    }
    if (auto* lit = dyn_cast<BoolLiteralExpr>(expr)) {
        out.kind = K::Bool;
        out.b = lit->value;
        return out;
    }
    if (auto* lit = dyn_cast<StringLiteralExpr>(expr)) {
        out.kind = K::String;
        out.s = lit->value;
        return out;
    }
    if (auto* name = dyn_cast<NameExpr>(expr)) {
        if (name->symbol && name->symbol->storage == Storage::Const) {
            if (const ConstValue* v = constValue(name->symbol)) return *v;
            return std::nullopt; // its own error was reported
        }
        return fail(quoted(name->name) + " isn't a constant, so its value isn't known at compile time");
    }
    if (auto* un = dyn_cast<UnaryExpr>(expr)) {
        std::optional<ConstValue> v = evalConst(un->operand, report);
        if (!v) return std::nullopt;
        if (un->op == UnaryOp::Not && v->kind == K::Bool) {
            v->b = !v->b;
            return v;
        }
        if (un->op == UnaryOp::Neg && v->kind == K::Int) {
            v->i = -v->i;
            return v;
        }
        if (un->op == UnaryOp::Invert && v->kind == K::Int) {
            v->i = ~v->i; // as in Python: `~x` is `-x - 1` (an unsigned type keeps its low bits)
            return v;
        }
        if (un->op == UnaryOp::Neg && v->kind == K::Float) {
            v->f = -v->f;
            return v;
        }
        return std::nullopt; // a type error, reported by the checker
    }
    if (auto* bin = dyn_cast<BinaryExpr>(expr)) {
        std::optional<ConstValue> a = evalConst(bin->lhs, report);
        if (!a) return std::nullopt;
        std::optional<ConstValue> b = evalConst(bin->rhs, report);
        if (!b) return std::nullopt;
        auto asFloat = [](const ConstValue& v) {
            ConstValue out = v;
            out.f = static_cast<double>(v.i);
            out.kind = K::Float;
            return out;
        };
        if (bin->op == BinaryOp::In || bin->op == BinaryOp::NotIn) {
            bool found = false;
            if (a->kind == K::String && b->kind == K::String)
                found = b->s.find(a->s) != std::string::npos;
            else if (b->kind == K::List)
                for (const ConstValue& item : b->items)
                    found = found || (item.kind == a->kind && item.i == a->i && item.f == a->f && item.b == a->b &&
                                      item.s == a->s);
            else
                return std::nullopt;
            out.kind = K::Bool;
            out.b = found == (bin->op == BinaryOp::In);
            return out;
        }
        if (a->kind == K::Int && b->kind == K::Float) a = asFloat(*a);
        if (a->kind == K::Float && b->kind == K::Int) b = asFloat(*b);
        if (a->kind != b->kind) return std::nullopt;
        if (isComparison(bin->op)) {
            int c;
            switch (a->kind) {
            case K::Int: c = a->i < b->i ? -1 : a->i > b->i; break;
            case K::Float: c = a->f < b->f ? -1 : a->f > b->f; break;
            case K::Bool: c = static_cast<int>(a->b) - static_cast<int>(b->b); break;
            case K::String:
                c = a->s.compare(b->s);
                c = c < 0 ? -1 : c > 0;
                break;
            default: return std::nullopt;
            }
            bool r = false;
            switch (bin->op) {
            case BinaryOp::Eq: r = c == 0; break;
            case BinaryOp::Ne: r = c != 0; break;
            case BinaryOp::Lt: r = c < 0; break;
            case BinaryOp::Le: r = c <= 0; break;
            case BinaryOp::Gt: r = c > 0; break;
            default: r = c >= 0; break;
            }
            out.kind = K::Bool;
            out.b = r;
            return out;
        }
        if (a->kind == K::Bool && (bin->op == BinaryOp::And || bin->op == BinaryOp::Or)) {
            out.kind = K::Bool;
            out.b = bin->op == BinaryOp::And ? (a->b && b->b) : (a->b || b->b);
            return out;
        }
        if (a->kind == K::String && bin->op == BinaryOp::Add) {
            out.kind = K::String;
            out.s = a->s + b->s;
            return out;
        }
        if (a->kind == K::Float) {
            out.kind = K::Float;
            switch (bin->op) {
            case BinaryOp::Add: out.f = a->f + b->f; return out;
            case BinaryOp::Sub: out.f = a->f - b->f; return out;
            case BinaryOp::Mul: out.f = a->f * b->f; return out;
            case BinaryOp::Div: out.f = a->f / b->f; return out;
            case BinaryOp::Mod:
                if (b->f == 0) return fail("modulo by zero in a constant");
                out.f = std::fmod(a->f, b->f); // the dividend's sign, like the runtime
                return out;
            default: return std::nullopt;
            }
        }
        if (a->kind == K::Int) {
            out.kind = K::Int;
            switch (bin->op) {
            case BinaryOp::Add: out.i = a->i + b->i; break;
            case BinaryOp::Sub: out.i = a->i - b->i; break;
            case BinaryOp::Mul:
                if (a->i != 0 && (b->i > (static_cast<__int128>(1) << 100) / (a->i < 0 ? -a->i : a->i)))
                    return fail("this constant overflows");
                out.i = a->i * b->i;
                break;
            case BinaryOp::Div:
                if (b->i == 0) return fail("division by zero in a constant");
                out.i = a->i / b->i; // truncates toward zero, like the runtime
                break;
            case BinaryOp::Mod:
                if (b->i == 0) return fail("modulo by zero in a constant");
                out.i = a->i % b->i; // the dividend's sign, like the runtime
                break;
            case BinaryOp::Shl:
                if (b->i < 0 || b->i >= 64) return fail("shift amount must be between 0 and 63");
                out.i = static_cast<__int128>(static_cast<int64_t>(static_cast<uint64_t>(a->i) << b->i));
                break;
            case BinaryOp::Shr:
                if (b->i < 0 || b->i >= 64) return fail("shift amount must be between 0 and 63");
                out.i = a->i >> b->i;
                break;
            case BinaryOp::LShr:
                if (b->i < 0 || b->i >= 64) return fail("shift amount must be between 0 and 63");
                out.i = static_cast<__int128>(static_cast<uint64_t>(a->i) >> b->i);
                break;
            case BinaryOp::BitAnd: out.i = a->i & b->i; break;
            case BinaryOp::BitOr: out.i = a->i | b->i; break;
            case BinaryOp::BitXor: out.i = a->i ^ b->i; break;
            default: return std::nullopt;
            }
            return out;
        }
        return std::nullopt;
    }
    if (auto* c = dyn_cast<ConditionalExpr>(expr)) {
        std::optional<ConstValue> cond = evalConst(c->cond, report);
        if (!cond || cond->kind != K::Bool) return std::nullopt;
        return evalConst(cond->b ? c->then : c->otherwise, report);
    }
    if (auto* chain = dyn_cast<CompareChainExpr>(expr)) {
        out.kind = K::Bool;
        out.b = true;
        for (size_t k = 0; k < chain->ops.size(); ++k) {
            // Evaluate each link as a two-operand comparison.
            BinaryExpr link(chain->span, chain->ops[k], chain->operands[k], chain->operands[k + 1]);
            std::optional<ConstValue> v = evalConst(&link, report);
            if (!v) return std::nullopt;
            out.b = out.b && v->b;
        }
        return out;
    }
    if (auto* list = dyn_cast<ListLiteralExpr>(expr)) {
        out.kind = K::List;
        for (Expr* e : list->elements) {
            std::optional<ConstValue> v = evalConst(e, report);
            if (!v) return std::nullopt;
            out.items.push_back(*v);
        }
        return out;
    }
    if (isa<MapLiteralExpr>(expr) || isa<SetLiteralExpr>(expr))
        return fail("constant maps and sets aren't supported; use `final` for a map or set that never changes");
    if (isa<CallExpr>(expr))
        return fail("calling functions in a constant is planned (§16); use literals, operators and other constants");
    return fail("this can't be computed at compile time; constants can use literals, operators and other constants");
}

const ConstValue* TypeChecker::constValue(Symbol* sym) {
    if (auto it = constValues_.find(sym); it != constValues_.end()) return &it->second;
    auto* decl = dyn_cast_or_null<VarDeclStmt>(sym->decl);
    if (!decl || decl->storage != Storage::Const || evaluating_.count(sym)) return nullptr;
    evaluating_.insert(sym);
    checkVarDecl(decl, false); // type-checks and records the value
    evaluating_.erase(sym);
    auto it = constValues_.find(sym);
    return it == constValues_.end() ? nullptr : &it->second;
}

// ============================================================================
// Expressions
// ============================================================================

const Type* TypeChecker::synth(Expr* expr) {
    if (!expr) return types_.errorType();
    const Type* t = synthInner(expr);
    expr->type = t;
    return t;
}

const Type* TypeChecker::checkExpr(Expr* expr, const Type* expected, const std::string& context) {
    if (!expr) return types_.errorType();
    if (presynthesized_.erase(expr)) { // a generic call's argument, synthesized to infer its type arguments
        const Type* t = expr->type;
        if (assignable(t, expected)) return t;
        reportMismatch(expr, t, expected, context);
        return types_.errorType();
    }
    if (expected->isError()) {
        // An empty literal has nothing more to say once its declared type is wrong.
        auto* map = dyn_cast<MapLiteralExpr>(expr);
        auto* list = dyn_cast<ListLiteralExpr>(expr);
        if ((map && map->keys.empty()) || (list && list->elements.empty())) return expr->type = expected;
        synth(expr);
        return expected;
    }
    const Type* target = expected->is(TypeKind::Optional) ? expected->elem : expected;

    if (auto* c = dyn_cast<ConditionalExpr>(expr)) { // each side is checked against what's expected
        checkCondition(c->cond, "the condition of `... if ... else ...`");
        const Type* a = checkExpr(c->then, expected, context);
        const Type* b = checkExpr(c->otherwise, expected, context);
        return expr->type = a->isError() || b->isError() ? types_.errorType() : expected;
    }
    if (isa<NoneLiteralExpr>(expr)) {
        if (expected->is(TypeKind::Optional)) return expr->type = expected;
        synth(expr);
        diags_
            .error(expr->span, (context.empty() ? std::string("this") : context) + " should be " + quoted(expected) +
                                   ", which can't be `none`")
            .help("only optional types like `" + expected->str() + "?` can hold `none`");
        return expr->type = types_.errorType();
    }
    if (auto* list = dyn_cast<ListLiteralExpr>(expr)) {
        if (target->is(TypeKind::List) || target->is(TypeKind::View)) {
            const Type* t = synthList(list, target->elem);
            expr->type = t;
            if (!t->isError() && t->elem != target->elem) reportMismatch(expr, t, expected, context);
            return t;
        }
        if (list->elements.empty()) {
            expr->type = types_.errorType();
            reportMismatch(expr, types_.list(types_.intType()), expected, context);
            return expr->type;
        }
    }
    if (auto* tuple = dyn_cast<TupleExpr>(expr); tuple && target->is(TypeKind::Tuple)) {
        const Type* t = synthTuple(tuple, target);
        expr->type = t;
        if (!t->isError() && t != target) reportMismatch(expr, t, expected, context);
        return t->isError() ? t : (expr->type = target, expected);
    }
    if (auto* map = dyn_cast<MapLiteralExpr>(expr); map && target->is(TypeKind::Map))
        return expr->type = synthMapLiteral(map, target);
    if (auto* set = dyn_cast<SetLiteralExpr>(expr); set && target->is(TypeKind::Set))
        return expr->type = synthSetLiteral(set, target);
    if (auto* map = dyn_cast<MapLiteralExpr>(expr); map && map->keys.empty() && target->is(TypeKind::Set)) {
        diags_.error(expr->span, "`{}` is an empty map; write an empty set as `set[" + target->elem->str() + "]()`");
        return expr->type = types_.errorType();
    }
    if (isAdaptableLiteral(expr) && !isa<ListLiteralExpr>(expr) && target->isNumeric()) {
        if (literalFits(expr, target)) {
            // Not synthesized: on its own the literal would be an `int`, which it may not fit.
            expr->type = target;
            if (auto* un = dyn_cast<UnaryExpr>(expr)) un->operand->type = target;
            return target;
        }
    }
    // Arithmetic on literals alone (`1 << 63`, `60 * 60`) takes the expected type too.
    if (isLiteralArithmetic(expr) && target->isNumeric()) {
        if (auto* un = dyn_cast<UnaryExpr>(expr)) {
            checkExpr(un->operand, target, context);
        } else {
            auto* bin = cast<BinaryExpr>(expr);
            checkExpr(bin->lhs, target, context);
            checkExpr(bin->rhs, target, context);
        }
        expr->type = target;
        // Shifts and bit operations work on the bits of the type (`~0` is all ones in a `uint`).
        std::function<bool(const Expr*)> shifts = [&](const Expr* e) {
            if (auto* un = dyn_cast<UnaryExpr>(e)) return un->op == UnaryOp::Invert || shifts(un->operand);
            auto* b = dyn_cast<BinaryExpr>(e);
            return b && (b->op == BinaryOp::Shl || b->op == BinaryOp::Shr || b->op == BinaryOp::LShr ||
                         b->op == BinaryOp::BitAnd || b->op == BinaryOp::BitOr || b->op == BinaryOp::BitXor ||
                         shifts(b->lhs) || shifts(b->rhs));
        };
        // Known now, so it must fit now (shifts drop bits instead, as at run time).
        if (target->isInteger() && !shifts(expr))
            if (std::optional<ConstValue> v = evalConst(expr, false); v && v->kind == ConstValue::Kind::Int) {
                __int128 lo = target->isSigned ? -(static_cast<__int128>(1) << (target->bits - 1)) : 0;
                __int128 hi = (static_cast<__int128>(1) << (target->isSigned ? target->bits - 1 : target->bits)) - 1;
                if (v->i < lo || v->i > hi)
                    diags_.error(expr->span, "this is " + int128Str(v->i) + ", which doesn't fit in " + quoted(target))
                        .note(quoted(target) + " holds " + int128Str(lo) + " to " + int128Str(hi));
            }
        return target;
    }
    const Type* t = synth(expr);
    if (!assignable(t, expected)) {
        if (t->is(TypeKind::Void))
            diags_.error(expr->span, "this produces no value (`void`), but " +
                                         (context.empty() ? std::string("a ") + quoted(expected) + " is needed"
                                                          : context + " should be " + quoted(expected)));
        else
            reportMismatch(expr, t, expected, context);
        return types_.errorType();
    }
    return t;
}

const Type* TypeChecker::synthInner(Expr* expr) {
    switch (expr->kind()) {
    case NodeKind::IntLiteral: {
        auto* lit = cast<IntLiteralExpr>(expr);
        std::optional<__int128> v = intLiteralValue(lit);
        if (!v || *v > INT64_MAX) {
            // Let literalFits produce the standard message.
            literalFits(expr, types_.intType());
        }
        return types_.intType();
    }
    case NodeKind::FloatLiteral: return types_.floatType();
    case NodeKind::StringLiteral: return types_.stringType();
    case NodeKind::BoolLiteral: return types_.boolType();
    case NodeKind::NoneLiteral: return types_.noneType();
    case NodeKind::MapLiteral: return synthMapLiteral(cast<MapLiteralExpr>(expr), nullptr);
    case NodeKind::SetLiteral: return synthSetLiteral(cast<SetLiteralExpr>(expr), nullptr);
    case NodeKind::ListLiteral: {
        auto* list = cast<ListLiteralExpr>(expr);
        if (list->elements.empty()) {
            diags_.error(expr->span, "can't tell what type of list `[]` is here")
                .help("give the variable a type, like `xs: list[int] = []`");
            return types_.errorType();
        }
        return synthList(list, nullptr);
    }
    case NodeKind::Tuple: return synthTuple(cast<TupleExpr>(expr), nullptr);
    case NodeKind::Name: return synthName(cast<NameExpr>(expr));
    case NodeKind::Unary: return synthUnary(cast<UnaryExpr>(expr));
    case NodeKind::Binary: return synthBinary(cast<BinaryExpr>(expr));
    case NodeKind::CompareChain: return synthCompareChain(cast<CompareChainExpr>(expr));
    case NodeKind::Conditional: return synthConditional(cast<ConditionalExpr>(expr));
    case NodeKind::Call: return synthCall(cast<CallExpr>(expr));
    case NodeKind::Index: return synthIndex(cast<IndexExpr>(expr));
    case NodeKind::Slice: return synthSlice(cast<SliceExpr>(expr));
    case NodeKind::Member: return synthMember(cast<MemberExpr>(expr));
    case NodeKind::Sized:
        diags_.error(expr->span, "`" + std::string(sources_.text(expr->span)) + "` is a type, not a value")
            .help("to convert, call it: `" + std::string(sources_.text(expr->span)) + "(x)`");
        return types_.errorType();
    case NodeKind::Try: {
        auto* t = cast<TryExpr>(expr);
        const Type* inner = synth(t->operand);
        if (!t->optional || inner->isError()) return inner;
        if (inner->is(TypeKind::Void)) return types_.boolType(); // try? on a void call: did it succeed?
        return types_.optional(inner);
    }
    case NodeKind::Copy: {
        auto* c = cast<CopyExpr>(expr);
        const Type* t = synth(c->operand);
        if (t->is(TypeKind::View)) return types_.list(t->elem); // copy(view) makes a new list
        if (t->is(TypeKind::Optional) && t->elem->is(TypeKind::View))
            return types_.optional(types_.list(t->elem->elem));
        if (t->is(TypeKind::Void)) {
            diags_.error(c->operand->span, "there's nothing to copy: this produces no value (`void`)");
            return types_.errorType();
        }
        return t;
    }
    case NodeKind::Spawn: {
        auto* s = cast<SpawnExpr>(expr);
        for (CallArg& arg : s->call->args)
            if (arg.isRef)
                diags_.error(arg.value->span, "a spawned call can't take `ref` arguments")
                    .note("the thread may run after this function returns, so it can't hold on to a variable here")
                    .help("pass the value, and get the result back from `join()`");
        const Type* ret = synth(s->call);
        if (ret->isError()) return ret;
        if (ret->is(TypeKind::Range)) return types_.errorType();
        // The function's errors come back from `join()`, so the thread's type carries them.
        std::vector<const Type*> errors = calleeRaises(s->call);
        if (!errors.empty() && s->daemon)
            diags_.error(s->span, "a daemon thread can't run a function that raises errors")
                .note("nothing joins a daemon thread, so its errors would be lost")
                .help("remove `daemon` and join the thread to get them");
        return types_.thread(ret, errors);
    }
    case NodeKind::ErrorExpr: return types_.errorType();
    default: return types_.errorType();
    }
}

const Type* TypeChecker::synthTuple(TupleExpr* tuple, const Type* expected) {
    // With an expected tuple type of the same length, each element is checked against its
    // element type (so `(1, none)` can be `(int{8}, string?)`); the result is then that type.
    if (expected && expected->elems.size() != tuple->elements.size()) {
        for (Expr* e : tuple->elements) synth(e);
        diags_.error(tuple->span, "this tuple has " + std::to_string(tuple->elements.size()) + " values, but " +
                                      quoted(expected) + " has " + std::to_string(expected->elems.size()));
        return types_.errorType();
    }
    std::vector<const Type*> elems;
    bool failed = false;
    for (size_t i = 0; i < tuple->elements.size(); ++i) {
        Expr* e = tuple->elements[i];
        if (expected) {
            const Type* t = checkExpr(e, expected->elems[i], "tuple element " + std::to_string(i + 1));
            failed = failed || t->isError();
            elems.push_back(expected->elems[i]);
            continue;
        }
        const Type* t = synth(e);
        if (t->is(TypeKind::Void)) {
            diags_.error(e->span, "this produces no value (`void`), so it can't be a tuple element");
            failed = true;
        } else if (t->is(TypeKind::None)) {
            diags_.error(e->span, "can't tell what type this tuple element should have from `none`")
                .help("give the variable a type, like `p: (int, string?) = (1, none)`");
            failed = true;
        } else if (t->is(TypeKind::Range)) {
            failed = true; // reported by synth
        }
        failed = failed || t->isError();
        elems.push_back(t);
    }
    if (failed) return types_.errorType();
    return types_.tuple(elems);
}

bool TypeChecker::orderable(const Type* type) const {
    if (type->isNumeric() || type->is(TypeKind::String) || type->isError()) return true;
    if (type->is(TypeKind::Tuple))
        return std::all_of(type->elems.begin(), type->elems.end(), [&](const Type* e) { return orderable(e); });
    return false;
}

const Type* TypeChecker::synthList(ListLiteralExpr* list, const Type* expectedElem) {
    const Type* elem = expectedElem;
    if (!elem) {
        // The first element that isn't an adaptable literal decides the type; otherwise the first one.
        for (Expr* e : list->elements)
            if (!isAdaptableLiteral(e)) {
                elem = synth(e);
                break;
            }
        if (!elem) {
            bool anyFloat = false;
            for (Expr* e : list->elements) {
                Expr* inner = e;
                if (auto* un = dyn_cast<UnaryExpr>(e)) inner = un->operand;
                anyFloat = anyFloat || isa<FloatLiteralExpr>(inner);
            }
            if (anyFloat) elem = types_.floatType();
        }
        if (!elem) {
            Expr* first = list->elements[0];
            if (isa<NoneLiteralExpr>(first)) {
                diags_.error(list->span, "can't tell what type of list this is from `none`")
                    .help("give the variable a type, like `xs: list[int?] = [none]`");
                for (Expr* e : list->elements) synth(e);
                return types_.errorType();
            }
            elem = synth(first);
        }
        if (elem->isError()) {
            for (Expr* e : list->elements)
                if (!e->type) synth(e);
            return elem;
        }
        if (elem->is(TypeKind::Void)) {
            diags_.error(list->elements[0]->span, "this produces no value (`void`), so it can't be a list element");
            return types_.errorType();
        }
        if (elem->is(TypeKind::None)) elem = types_.errorType();
    }
    size_t index = 0;
    for (Expr* e : list->elements) {
        ++index;
        bool done = e->type && !isAdaptableLiteral(e) && e->type == elem; // synthesized above
        if (!done) checkExpr(e, elem, "list element " + std::to_string(index));
        if (escapes(elem))
            if (auto reason = readOnlyReason(e))
                diags_.error(e->span, *reason + ", so it can't be put in a list that allows modification")
                    .help("put `copy(...)` of it in the list instead");
    }
    return types_.list(elem);
}

const Type* TypeChecker::synthName(NameExpr* name) {
    Symbol* sym = name->symbol;
    if (!sym) return types_.errorType();
    switch (sym->kind) {
    case SymbolKind::Local:
    case SymbolKind::Param:
    case SymbolKind::Global:
        if (sym->storage == Storage::Const && !sym->type) constValue(sym);
        return sym->type ? sym->type : types_.errorType();
    case SymbolKind::Function:
    case SymbolKind::BuiltinFunction:
        diags_.error(name->span, quoted(name->name) + " is a function; call it with `" + name->name + "(...)`")
            .note("functions can't be stored in variables or passed around yet");
        return types_.errorType();
    case SymbolKind::BuiltinValue:
        if (sym->name == "threads") {
            diags_.error(name->span, "`threads` can only be used as `with threads:`");
        } else {
            diags_.error(name->span, "`super` must be called: `super().method(...)`");
        }
        return types_.errorType();
    default:
        if (sym->isType()) {
            auto d = diags_.error(name->span, quoted(name->name) + " is a type, not a value");
            if (sym->kind == SymbolKind::Class || sym->kind == SymbolKind::Struct)
                d.help("to create one, call it: `" + name->name + "(...)`");
            return types_.errorType();
        }
        return types_.errorType();
    }
}

const Type* TypeChecker::synthMember(MemberExpr* member) {
    if (Symbol* m = member->staticMember) {
        if (m->kind == SymbolKind::Field) return fieldType(m);
        diags_.error(member->span, quoted(member->member) + " is a method; call it with `" +
                                       std::string(sources_.text(member->span)) + "(...)`");
        return types_.errorType();
    }
    if (auto* baseName = dyn_cast<NameExpr>(member->base); baseName && baseName->symbol && baseName->symbol->isType())
        return types_.errorType(); // the resolver reported the problem

    const Type* base = synth(member->base);
    if (base->isError()) return base;

    if (base->is(TypeKind::Optional)) {
        diags_
            .error(member->base->span,
                   "this might be `none`, so `." + member->member + "` can't be used on it directly")
            .help("use `match` to get the value: `case none:` … `case x: x." + member->member + "`");
        return types_.errorType();
    }
    if (base->is(TypeKind::Thread)) {
        if (member->member == "done") return types_.boolType();
        if (member->member == "join") {
            diags_.error(member->span, "`join` is a method; call it with `.join()`");
            return types_.errorType();
        }
    }
    if (base->is(TypeKind::Class) || base->is(TypeKind::Interface)) {
        Symbol* m = base->decl->findMember(member->member);
        if (!m) {
            auto d = diags_.error(member->memberSpan, quoted(base) + " has no member " + quoted(member->member));
            std::string best;
            size_t bestDistance = member->member.size() / 3 + 1;
            for (const Symbol* t = base->decl; t; t = t->base)
                for (const Symbol* c : t->memberOrder) {
                    size_t dist = llvm::StringRef(member->member).edit_distance_insensitive(c->name);
                    if (dist < bestDistance) {
                        bestDistance = dist;
                        best = c->name;
                    }
                }
            if (!best.empty()) d.help("did you mean " + quoted(best) + "?");
            return types_.errorType();
        }
        if (m->kind == SymbolKind::Method) {
            diags_.error(member->span, quoted(member->member) + " is a method; call it with `" +
                                           std::string(sources_.text(member->span)) + "(...)`");
            return types_.errorType();
        }
        if (m->isStatic) {
            diags_.error(member->memberSpan, quoted(member->member) + " is a static field; use it through the type: `" +
                                                 m->owner->name + "." + member->member + "`");
            return fieldType(m);
        }
        return memberFieldType(base, m);
    }
    if (base->is(TypeKind::TypeParam)) {
        diags_.error(member->memberSpan, quoted(base) + " is a type parameter, so it has no fields")
            .note("generic code can only use what " + quoted(base) + "'s constraints provide");
        return types_.errorType();
    }
    auto d = diags_.error(member->memberSpan, quoted(base) + " has no member " + quoted(member->member));
    if (base->is(TypeKind::String) || base->is(TypeKind::List)) { // did you mean one of its methods?
        std::string best;
        size_t bestDistance = member->member.size() / 3 + 1;
        for (auto& [key, fn] : builtinMethods_) {
            const std::string& name = key.second;
            if (key.first != base->kind) continue;
            size_t dist = llvm::StringRef(member->member).edit_distance_insensitive(name);
            if (name[0] != '_' && (dist < bestDistance || (dist == bestDistance && name < best))) {
                bestDistance = dist;
                best = name;
            }
        }
        if (!best.empty()) d.help("did you mean " + quoted(best) + "?");
    }
    if (member->member == "len" && (base->is(TypeKind::List) || base->is(TypeKind::View) || base->is(TypeKind::String)))
        d.help("`len` is a function, as in Python: write `len(" + std::string(sources_.text(member->base->span)) +
               ")`");
    return types_.errorType();
}

const Type* TypeChecker::synthIndex(IndexExpr* index) {
    if (auto* baseName = dyn_cast<NameExpr>(index->base); baseName && baseName->symbol && baseName->symbol->isType()) {
        diags_.error(index->span, "`" + std::string(sources_.text(index->span)) + "` is a type, not a value")
            .help("to create one, call it: `" + std::string(sources_.text(index->span)) + "()`");
        return types_.errorType();
    }
    const Type* base = synth(index->base);
    if (index->indices.size() != 1) {
        for (Expr* e : index->indices) synth(e);
        if (!base->isError()) diags_.error(index->span, "indexing takes a single index");
        return types_.errorType();
    }
    Expr* i = index->indices[0];
    if (base->isError()) {
        synth(i);
        return base;
    }
    if (base->is(TypeKind::Class)) {
        if (const Signature* get = dunder(base, "__getitem__")) {
            if (get->params.size() == 1)
                checkExpr(i, get->params[0], "the index");
            else
                synth(i);
            return get->ret;
        }
    }
    if (base->is(TypeKind::Map)) {
        checkExpr(i, base->key, "the key");
        return base->elem;
    }
    if (base->is(TypeKind::Tuple)) { // only a constant index: each element has its own type
        synth(i);
        std::optional<__int128> k;
        if (auto* lit = dyn_cast<IntLiteralExpr>(i)) {
            k = intLiteralValue(lit);
        } else if (auto* un = dyn_cast<UnaryExpr>(i); un && un->op == UnaryOp::Neg) {
            if (auto* lit = dyn_cast<IntLiteralExpr>(un->operand))
                if (auto v = intLiteralValue(lit)) k = -*v;
        }
        auto n = static_cast<__int128>(base->elems.size());
        if (!k) {
            diags_.error(i->span, "a tuple can only be indexed with a constant, like `p[0]`")
                .note("each element can have a different type, so the index must be known when compiling")
                .help("unpack it instead: `a, b = p`");
            return types_.errorType();
        }
        if (*k >= n || *k < -n) {
            diags_.error(i->span, "index " + std::to_string(static_cast<int64_t>(*k)) + " is out of range for " +
                                      quoted(base) + ", which has " + std::to_string(base->elems.size()) + " elements");
            return types_.errorType();
        }
        index->tupleIndex = static_cast<int>(*k < 0 ? *k + n : *k);
        return base->elems[static_cast<size_t>(index->tupleIndex)];
    }
    if (base->is(TypeKind::Set)) {
        synth(i);
        diags_.error(index->span, "a set has no positions to index")
            .help("check membership with `x in s`, or loop over it with `for x in s:`");
        return types_.errorType();
    }
    const Type* elem = nullptr;
    if (base->is(TypeKind::Ptr)) requireUnsafe(index->span, "indexing a pointer");
    if (base->is(TypeKind::List) || base->is(TypeKind::View) || base->is(TypeKind::Ptr))
        elem = base->elem;
    else if (base->is(TypeKind::String))
        elem = types_.stringType();
    if (!elem) {
        synth(i);
        auto d = diags_.error(index->base->span, "can't index into " + quoted(base));
        if (base->is(TypeKind::Optional))
            d.help("this might be `none`; use `match` to get the value out first");
        else if (base->is(TypeKind::Class))
            d.help("define `__getitem__` in " + quoted(base) + " to support `x[i]`");
        return types_.errorType();
    }
    const Type* it = isAdaptableLiteral(i) ? checkExpr(i, types_.intType()) : synth(i);
    if (!it->isError() && !it->isInteger())
        diags_.error(i->span, "an index must be an integer, but this is " + quoted(it));
    return elem;
}

const Type* TypeChecker::synthSlice(SliceExpr* slice) {
    const Type* base = synth(slice->base);
    for (Expr* bound : {slice->start, slice->stop}) {
        if (!bound) continue;
        const Type* bt = isAdaptableLiteral(bound) ? checkExpr(bound, types_.intType()) : synth(bound);
        if (!bt->isError() && !bt->isInteger())
            diags_.error(bound->span, "a slice bound must be an integer, but this is " + quoted(bt));
    }
    if (base->isError()) return base;
    if (base->is(TypeKind::String)) {
        if (slice->isView) {
            diags_.error(slice->span, "strings don't have views; `s[a:b]` already shares the text when it can");
            return types_.errorType();
        }
        return base;
    }
    if (base->is(TypeKind::List) || base->is(TypeKind::View))
        return slice->isView ? types_.view(base->elem) : types_.list(base->elem);
    diags_.error(slice->base->span, "can't slice " + quoted(base));
    return types_.errorType();
}

const Type* TypeChecker::synthUnary(UnaryExpr* un) {
    if (un->op == UnaryOp::Not) {
        const Type* t = synth(un->operand);
        if (!t->isError() && !t->is(TypeKind::Bool)) {
            auto d = diags_.error(un->operand->span, "`not` needs a `bool`, but this is " + quoted(t));
            if (isa<BinaryExpr>(un->operand) || isa<CompareChainExpr>(un->operand))
                d.help("`not` binds tighter than comparisons; write `not (...)` around the whole comparison");
            else if (t->is(TypeKind::Optional))
                d.help("use `match` to check for `none`");
            else
                d.help("there's no implicit truthiness; compare explicitly, like `x != 0` or `len(x) == 0`");
        }
        return types_.boolType();
    }
    const Type* t = synth(un->operand);
    if (t->isError()) return t;
    if (un->op == UnaryOp::Invert) {
        if (t->isInteger()) return t;
        auto d = diags_.error(un->span, "`~` needs an integer, but this is " + quoted(t));
        if (t->is(TypeKind::Bool)) d.help("for `bool`, use `not`");
        return types_.errorType();
    }
    if (t->is(TypeKind::Float) || (t->isInteger() && t->isSigned)) return t;
    if (t->isInteger()) {
        diags_.error(un->span, "can't negate an unsigned number (" + quoted(t) + ")");
        return t;
    }
    if (t->is(TypeKind::Class) || t->is(TypeKind::TypeParam))
        if (const Signature* neg = dunder(t, "__neg__")) return neg->ret;
    auto d = diags_.error(un->span, "unary `-` needs a number, but this is " + quoted(t));
    if (t->is(TypeKind::Optional)) d.help("this might be `none`; use `match` to get the value out first");
    return types_.errorType();
}

const Signature* TypeChecker::dunder(const Type* type, const std::string& name) {
    if (type->is(TypeKind::TypeParam)) return constraintMethod(type, name);
    if (!type->is(TypeKind::Class) && !type->is(TypeKind::Interface)) return nullptr;
    Symbol* m = type->decl->findMember(name);
    auto* fn = m ? dyn_cast_or_null<FuncDecl>(m->decl) : nullptr;
    if (!fn) return nullptr;
    return &memberSignature(type, fn);
}

std::pair<const Type*, const Type*> TypeChecker::synthOperands(Expr* lhs, Expr* rhs) {
    bool la = isAdaptableLiteral(lhs) && !isa<NoneLiteralExpr>(lhs) && !isa<ListLiteralExpr>(lhs);
    bool ra = isAdaptableLiteral(rhs) && !isa<NoneLiteralExpr>(rhs) && !isa<ListLiteralExpr>(rhs);
    // A literal takes the type of the other side: `x * 2` works for any number type.
    if (la && !ra) {
        const Type* rt = synth(rhs);
        if (rt->isNumeric()) return {checkExpr(lhs, rt), rt};
        return {synth(lhs), rt};
    }
    if (ra && !la) {
        const Type* lt = synth(lhs);
        if (lt->isNumeric()) return {lt, checkExpr(rhs, lt)};
        return {lt, synth(rhs)};
    }
    if (la && ra) {
        // `1 + 2.5`: both literals, so promote to float.
        auto isFloatLit = [](Expr* e) {
            if (auto* un = dyn_cast<UnaryExpr>(e)) e = un->operand;
            return isa<FloatLiteralExpr>(e);
        };
        if (isFloatLit(lhs) || isFloatLit(rhs))
            return {checkExpr(lhs, types_.floatType()), checkExpr(rhs, types_.floatType())};
    }
    // `x == none`, `xs == []` and `m == {}` take their type from the other side.
    auto takesType = [](Expr* e) {
        return isa<NoneLiteralExpr>(e) || isa<ListLiteralExpr>(e) || isa<MapLiteralExpr>(e) || isa<SetLiteralExpr>(e);
    };
    if (takesType(rhs)) {
        const Type* lt = synth(lhs);
        return {lt, lt->isError() ? synth(rhs) : checkExpr(rhs, lt)};
    }
    if ((isa<MapLiteralExpr>(lhs) || isa<SetLiteralExpr>(lhs)) && !takesType(rhs)) {
        const Type* rt = synth(rhs);
        return {rt->isError() ? synth(lhs) : checkExpr(lhs, rt), rt};
    }
    return {synth(lhs), synth(rhs)};
}

const Type* TypeChecker::comparisonResult(Expr* lhs, const Type* lt, BinaryOp op, Expr* rhs, const Type* rt,
                                          SourceSpan span) {
    const Type* boolT = types_.boolType();
    if (op == BinaryOp::In || op == BinaryOp::NotIn) {
        checkMembership(lhs, lt, rhs, rt, span);
        return boolT;
    }
    if (lt->isError() || rt->isError()) return boolT;
    bool equality = op == BinaryOp::Eq || op == BinaryOp::Ne;
    std::string sym = opSpelling(op);

    if (lt->is(TypeKind::Optional) || rt->is(TypeKind::Optional) || lt->is(TypeKind::None) || rt->is(TypeKind::None)) {
        diags_.error(span, "optionals can't be compared with `" + sym + "`")
            .help("use `match` with `case none:` to check for `none`");
        return boolT;
    }
    if (lt->is(TypeKind::TypeParam)) {
        if (const Signature* d = dunder(lt, dunderName(op))) {
            if (d->params.size() == 1 && !assignable(rt, d->params[0]))
                reportMismatch(rhs, rt, d->params[0], "the right side of `" + sym + "`");
            return boolT;
        }
        diags_.error(span, quoted(lt) + " values can't be compared with `" + sym + "`")
            .help("add a constraint: `" + lt->str() + ": " + (equality ? "Equatable" : "Comparable") + "`");
        return boolT;
    }
    if (lt->is(TypeKind::Class) && !lt->isStruct()) {
        if (const Signature* d = dunder(lt, dunderName(op))) {
            if (d->params.size() == 1) checkExpr(rhs, d->params[0], "the right side of `" + sym + "`");
            return boolT;
        }
        if (equality && (assignable(rt, lt) || assignable(lt, rt))) return boolT; // identity
    }
    if (equality && lt->is(TypeKind::Interface) && lt == rt) return boolT; // identity of the objects
    if (lt == rt && lt->is(TypeKind::Ptr)) return boolT;                   // addresses
    if (lt == rt && lt->is(TypeKind::Tuple)) {                             // element by element, as in Python
        if (equality || orderable(lt)) return boolT;
        diags_.error(span, quoted(lt) + " values can't be compared with `" + sym + "`")
            .help("tuples are ordered element by element, so every element must be a number, a string or a tuple");
        return boolT;
    }
    if (lt == rt) {
        if (lt->isNumeric() || lt->is(TypeKind::String)) return boolT;
        if (equality && (lt->is(TypeKind::Bool) || lt->isStruct() || lt->is(TypeKind::List) || lt->is(TypeKind::View) ||
                         lt->isMapOrSet()))
            return boolT;
        if (lt->isStruct())
            if (dunder(lt, dunderName(op))) return boolT;
        diags_.error(span, quoted(lt) + " values can't be compared with `" + sym + "`")
            .help(lt->is(TypeKind::Class) || lt->isStruct()
                      ? "define `" + std::string(dunderName(op)) + "` in " + quoted(lt) + " to support `" + sym + "`"
                      : "only numbers and strings can be ordered");
        return boolT;
    }
    if ((lt->is(TypeKind::List) && rt->is(TypeKind::View)) || (lt->is(TypeKind::View) && rt->is(TypeKind::List))) {
        if (equality && lt->elem == rt->elem) return boolT;
    }
    // An ordered and an unordered map (or set) compare by contents too.
    if (equality && lt->kind == rt->kind && lt->isMapOrSet() && lt->key == rt->key && lt->elem == rt->elem)
        return boolT;
    auto d = diags_.error(span, "can't compare " + quoted(lt) + " with " + quoted(rt));
    if (lt->isNumeric() && rt->isNumeric())
        d.help("there are no implicit number conversions; convert one side, like `" + lt->str() + "(...)`");
    (void)lhs;
    return boolT;
}

const Type* TypeChecker::synthBinary(BinaryExpr* bin) {
    std::string sym = opSpelling(bin->op);
    if (bin->op == BinaryOp::And || bin->op == BinaryOp::Or) {
        for (Expr* side : {bin->lhs, bin->rhs}) {
            const Type* t = synth(side);
            if (!t->isError() && !t->is(TypeKind::Bool))
                diags_.error(side->span, "`" + sym + "` needs `bool` values, but this is " + quoted(t))
                    .help("there's no implicit truthiness; compare explicitly, like `x != 0`");
        }
        return types_.boolType();
    }
    if (bin->op == BinaryOp::In || bin->op == BinaryOp::NotIn) {
        checkMembership(bin->lhs, nullptr, bin->rhs, synth(bin->rhs), bin->span);
        return types_.boolType();
    }
    auto [lt, rt] = synthOperands(bin->lhs, bin->rhs);
    if (isComparison(bin->op)) return comparisonResult(bin->lhs, lt, bin->op, bin->rhs, rt, bin->span);
    if (lt->isError() || rt->isError()) return types_.errorType();

    if (bin->op == BinaryOp::Shl || bin->op == BinaryOp::Shr || bin->op == BinaryOp::LShr) {
        if (lt->isInteger() && rt->isInteger()) return lt;
        diags_.error(bin->span,
                     "`" + sym + "` needs integers, but this is " + quoted(lt) + " " + sym + " " + quoted(rt));
        return types_.errorType();
    }
    if (bin->op == BinaryOp::BitAnd || bin->op == BinaryOp::BitOr || bin->op == BinaryOp::BitXor) {
        if (lt == rt && lt->isInteger()) return lt;
        auto d = diags_.error(bin->span, "`" + sym + "` needs two integers of the same type, but this is " +
                                             quoted(lt) + " " + sym + " " + quoted(rt));
        if (lt->is(TypeKind::Bool) && rt->is(TypeKind::Bool))
            d.help(bin->op == BinaryOp::BitXor
                       ? "for `bool`, `a != b` is exclusive or"
                       : std::string("for `bool`, use `") + (bin->op == BinaryOp::BitAnd ? "and" : "or") + "`");
        else if (lt->isInteger() && rt->isInteger())
            d.help("convert one side, like `" + lt->str() + "(...)`");
        return types_.errorType();
    }
    if (lt->is(TypeKind::Class) || lt->is(TypeKind::TypeParam)) {
        if (const Signature* d = dunder(lt, dunderName(bin->op))) {
            if (d->params.size() == 1 && !assignable(rt, d->params[0]))
                reportMismatch(bin->rhs, rt, d->params[0], "the right side of `" + sym + "`");
            return d->ret;
        }
    }
    if (lt->is(TypeKind::TypeParam) || rt->is(TypeKind::TypeParam)) {
        const Type* tp = lt->is(TypeKind::TypeParam) ? lt : rt;
        auto d = diags_.error(bin->span, quoted(tp) + " doesn't support `" + sym + "` here");
        if (bin->op == BinaryOp::Add || bin->op == BinaryOp::Sub || bin->op == BinaryOp::Mul ||
            bin->op == BinaryOp::Div)
            d.help(lt == rt ? "add a constraint: `" + tp->str() + ": Number`"
                            : "both sides must be " + quoted(tp) + "; a literal like `1` can't become one");
        return types_.errorType();
    }
    if (lt == rt) {
        if (lt->isNumeric()) return lt;
        if (bin->op == BinaryOp::Add && (lt->is(TypeKind::String) || lt->is(TypeKind::List))) return lt;
    }
    if (lt->is(TypeKind::Ptr) && (bin->op == BinaryOp::Add || bin->op == BinaryOp::Sub)) {
        requireUnsafe(bin->span, "pointer arithmetic");
        if (rt->isInteger()) return lt;                                    // `p + n`: n elements on
        if (rt == lt && bin->op == BinaryOp::Sub) return types_.intType(); // `q - p`: elements apart
    }
    // An optional operand: the value has to come out with `match` first.
    Expr* maybeNone = lt->is(TypeKind::Optional) ? bin->lhs : rt->is(TypeKind::Optional) ? bin->rhs : nullptr;
    auto optionalHelp = [&](DiagnosticBuilder& d) {
        d.help("`" + std::string(sources_.text(maybeNone->span)) +
               "` might be `none`; use `match` to get the value out first");
    };
    if (bin->op == BinaryOp::Add && lt->is(TypeKind::String) && !rt->is(TypeKind::String)) {
        auto d = diags_.error(bin->rhs->span, "`+` joins two strings, but this is " + quoted(rt));
        if (maybeNone)
            optionalHelp(d);
        else
            d.help("convert it with `str(...)`");
        return lt;
    }
    if (bin->op == BinaryOp::Add && rt->is(TypeKind::String) && !lt->is(TypeKind::String)) {
        auto d = diags_.error(bin->lhs->span, "`+` joins two strings, but this is " + quoted(lt));
        if (maybeNone)
            optionalHelp(d);
        else
            d.help("convert it with `str(...)`");
        return rt;
    }
    auto d = diags_.error(bin->span, "`" + sym + "` can't be used on " + quoted(lt) + " and " + quoted(rt));
    if (maybeNone)
        optionalHelp(d);
    else if (lt->isNumeric() && rt->isNumeric())
        d.help("there are no implicit number conversions; convert one side, like `" + lt->str() + "(...)`");
    else if (lt->is(TypeKind::Class))
        d.help("define `" + std::string(dunderName(bin->op) ? dunderName(bin->op) : "?") + "` in " + quoted(lt) +
               " to support `" + sym + "`");
    return types_.errorType();
}

const Type* TypeChecker::synthConditional(ConditionalExpr* c) {
    checkCondition(c->cond, "the condition of `... if ... else ...`");
    // As in a list literal: a side that isn't an adaptable literal decides the type (`x if c
    // else 0` is `x`'s), then the other side is checked against it. Two number literals make a
    // `float` if either is one; `none` on one side makes the other's type optional.
    Expr* sides[2] = {c->then, c->otherwise};
    auto isNone = [](Expr* e) { return isa<NoneLiteralExpr>(e); };
    auto isFloat = [](Expr* e) {
        if (auto* un = dyn_cast<UnaryExpr>(e)) e = un->operand;
        return isa<FloatLiteralExpr>(e);
    };
    int decides = !isAdaptableLiteral(sides[0]) ? 0 : !isAdaptableLiteral(sides[1]) ? 1 : isNone(sides[0]) ? 1 : 0;
    Expr* first = sides[decides];
    Expr* other = sides[1 - decides];
    if (isNone(first)) {
        diags_.error(c->span, "can't tell the type of this from `none` alone")
            .help("give the variable a type, like `x: int? = none if c else none`");
        return types_.errorType();
    }
    const Type* type = isFloat(other) && !isNone(first) && isAdaptableLiteral(first) ? types_.floatType() : nullptr;
    if (type)
        checkExpr(first, type);
    else
        type = synth(first);
    if (type->isError()) {
        synth(other);
        return type;
    }
    if (type->is(TypeKind::Void)) {
        diags_.error(first->span, "this produces no value (`void`), so it can't be a side of `... if ... else ...`");
        synth(other);
        return types_.errorType();
    }
    if (isNone(other) && !type->is(TypeKind::Optional)) type = types_.optional(type);
    auto differ = [&] {
        diags_
            .error(c->span, "the two sides of `... if ... else ...` have different types: " + quoted(c->then->type) +
                                " and " + quoted(c->otherwise->type))
            .help("give both sides the same type; for different classes, give the variable their common base "
                  "class or interface");
        return types_.errorType();
    };
    if (isAdaptableLiteral(other)) { // a literal takes the other side's type (`x if c else 0`)
        const Type* target = type->is(TypeKind::Optional) ? type->elem : type;
        bool fits =
            isNone(other) || (isa<ListLiteralExpr>(other) ? target->is(TypeKind::List) || target->is(TypeKind::View)
                                                          : target->isNumeric());
        if (!fits) {
            synth(other);
            return differ();
        }
        if (checkExpr(other, type, "the other side of `... if ... else ...`")->isError()) return types_.errorType();
        return type;
    }
    const Type* t = synth(other);
    if (t->isError() || assignable(t, type)) return t->isError() ? t : type;
    if (assignable(type, t)) return t; // `Dog() if c else Animal()` is an `Animal`
    return differ();
}

const Type* TypeChecker::synthCompareChain(CompareChainExpr* chain) {
    // Each link is checked like `a op b`; the middle operands are evaluated once.
    std::vector<const Type*> ts(chain->operands.size(), nullptr);
    for (size_t k = 0; k < chain->ops.size(); ++k) {
        Expr* l = chain->operands[k];
        Expr* r = chain->operands[k + 1];
        const Type* lt;
        const Type* rt;
        if (chain->ops[k] == BinaryOp::In || chain->ops[k] == BinaryOp::NotIn) {
            rt = synth(r);
            SourceSpan span{l->span.file, l->span.begin, r->span.end};
            checkMembership(l, ts[k], r, rt, span);
            ts[k] = l->type ? l->type : types_.errorType();
            ts[k + 1] = rt;
            continue;
        }
        if (ts[k]) {
            lt = ts[k];
            bool ra = isAdaptableLiteral(r) && !isa<ListLiteralExpr>(r) && !isa<NoneLiteralExpr>(r);
            rt = ra && lt->isNumeric() ? checkExpr(r, lt) : synth(r);
        } else {
            std::tie(lt, rt) = synthOperands(l, r);
        }
        ts[k] = lt;
        ts[k + 1] = rt;
        SourceSpan span{l->span.file, l->span.begin, r->span.end};
        comparisonResult(l, lt, chain->ops[k], r, rt, span);
    }
    return types_.boolType();
}

// ============================================================================
// Calls
// ============================================================================

bool TypeChecker::placeArgs(CallExpr* call, const Signature& sig, const std::string& calleeName) {
    auto firstNamed =
        std::find_if(call->args.begin(), call->args.end(), [](const CallArg& a) { return !a.name.empty(); });
    if (firstNamed == call->args.end()) return true;
    placed_.insert(call);
    // The first time, note where each argument was written (a copy of a checked call keeps it).
    if (std::none_of(call->args.begin(), call->args.end(), [](const CallArg& a) { return a.written >= 0; }))
        for (size_t k = 0; k < call->args.size(); ++k) call->args[k].written = static_cast<int>(k);
    size_t positional = static_cast<size_t>(firstNamed - call->args.begin());
    std::vector<std::optional<CallArg>> slots(std::max(sig.params.size(), positional));
    bool ok = true;
    auto fail = [&] {
        ok = false;
        for (CallArg& a : call->args) synthOnce(a.value);
    };
    for (size_t k = 0; k < positional; ++k) slots[k] = call->args[k];
    for (size_t k = positional; k < call->args.size(); ++k) {
        CallArg& arg = call->args[k];
        auto it = std::find(sig.names.begin(), sig.names.end(), arg.name);
        if (it == sig.names.end()) {
            auto d = diags_.error(arg.nameSpan, calleeName + " has no parameter " + quoted(arg.name));
            std::string best;
            size_t limit = arg.name.size() / 3, bestDistance = limit + 1;
            for (const std::string& p : sig.names)
                if (size_t dist = llvm::StringRef(arg.name).edit_distance_insensitive(p, true, limit);
                    limit > 0 && dist < bestDistance) {
                    best = p;
                    bestDistance = dist;
                }
            if (!best.empty()) d.help("did you mean " + quoted(best) + "?");
            if (sig.decl) d.note(sig.decl->nameSpan, quoted(sig.decl->name) + " is declared here");
            fail();
            continue;
        }
        size_t at = static_cast<size_t>(it - sig.names.begin());
        if (slots[at]) {
            bool byPosition = slots[at]->name.empty();
            diags_.error(arg.nameSpan, quoted(arg.name) + " is given twice")
                .note(byPosition ? slots[at]->value->span : slots[at]->nameSpan,
                      byPosition ? "it's argument " + std::to_string(at + 1) + ", given here" : "given here first");
            fail();
            continue;
        }
        slots[at] = arg;
    }
    if (!ok) return false;
    // Gaps before the last argument given take their defaults; a missing one at the end is
    // left to checkArgs, as for positional calls.
    size_t last = slots.size();
    while (last > 0 && !slots[last - 1]) --last;
    std::vector<CallArg> args;
    for (size_t k = 0; k < last; ++k) {
        if (slots[k]) {
            args.push_back(*slots[k]);
            continue;
        }
        if (k < sig.defaults.size() && sig.defaults[k] && ast_ && symbolTable_) {
            Cloner cloner(*ast_, *symbolTable_, {});
            args.push_back(CallArg{cloner.cloneExpr(sig.defaults[k])});
            continue;
        }
        auto d = diags_.error(call->span, calleeName + " needs " + quoted(sig.names[k]));
        if (sig.decl) d.note(sig.decl->nameSpan, quoted(sig.decl->name) + " is declared here");
        fail();
        return false;
    }
    call->args = std::move(args);
    // Evaluated as written, as in Python; the defaults filled in come after.
    call->evalOrder.resize(call->args.size());
    for (size_t k = 0; k < call->evalOrder.size(); ++k) call->evalOrder[k] = k;
    std::stable_sort(call->evalOrder.begin(), call->evalOrder.end(), [&](size_t a, size_t b) {
        auto rank = [&](size_t k) { return static_cast<size_t>(call->args[k].written); }; // -1: last
        return rank(a) < rank(b);
    });
    return true;
}

const Type* TypeChecker::checkArgs(CallExpr* call, const Signature& sig, const std::string& calleeName) {
    if (!placeArgs(call, sig, calleeName)) return sig.ret ? sig.ret : types_.errorType();
    // Arguments left out get their parameters' defaults: a copy of the default expression,
    // checked and compiled as if the caller had written it.
    if (ast_ && symbolTable_ && call->args.size() >= sig.minArgs && call->args.size() < sig.params.size()) {
        bool all = true;
        for (size_t k = call->args.size(); k < sig.params.size(); ++k)
            all = all && k < sig.defaults.size() && sig.defaults[k];
        if (all) {
            Cloner cloner(*ast_, *symbolTable_, {});
            for (size_t k = call->args.size(); k < sig.params.size(); ++k)
                call->args.push_back(CallArg{cloner.cloneExpr(sig.defaults[k])});
        }
    }
    size_t n = call->args.size();
    auto isDefault = [&](size_t k) { // a copy of the parameter's default, not written at the call
        return ast_ && symbolTable_ && k < sig.defaults.size() && sig.defaults[k] &&
               call->args[k].value->span.begin == sig.defaults[k]->span.begin &&
               call->args[k].value->span.file == sig.defaults[k]->span.file;
    };
    if (n < sig.minArgs && n < sig.names.size()) { // name what's missing
        std::string missing = quoted(sig.names[n]);
        for (size_t k = n + 1; k < sig.minArgs && k < sig.names.size(); ++k)
            missing += (k + 1 == sig.minArgs ? " and " : ", ") + quoted(sig.names[k]);
        auto d = diags_.error(call->span, calleeName + " needs " + missing);
        if (sig.decl) d.note(sig.decl->nameSpan, quoted(sig.decl->name) + " is declared here");
    } else if (n < sig.minArgs || n > sig.params.size()) {
        std::string expected = sig.minArgs == sig.params.size()
                                   ? std::to_string(sig.params.size())
                                   : std::to_string(sig.minArgs) + " to " + std::to_string(sig.params.size());
        auto d = diags_.error(call->span, calleeName + " takes " + expected + " argument" +
                                              (sig.params.size() == 1 && sig.minArgs == 1 ? "" : "s") + ", but " +
                                              std::to_string(n) + (n == 1 ? " was" : " were") + " given");
        if (sig.decl) d.note(sig.decl->nameSpan, quoted(sig.decl->name) + " is declared here");
    }
    for (size_t k = 0; k < n; ++k) {
        CallArg& arg = call->args[k];
        if (k >= sig.params.size()) {
            synthOnce(arg.value);
            continue;
        }
        if (isDefault(k) && badDefaults_.count(sig.defaults[k])) { // reported at the declaration
            synthOnce(arg.value);
            continue;
        }
        const Type* pt = sig.params[k];
        ParamMode mode = sig.modes[k];
        std::string what = "argument " + std::to_string(k + 1) + " (`" + sig.names[k] + "`)";
        if (mode == ParamMode::Ref) {
            if (!arg.isRef) {
                synthOnce(arg.value);
                diags_.error(arg.value->span, what + " is a `ref` parameter, so the call must say `ref` too")
                    .help("write `ref " + std::string(sources_.text(arg.value->span)) +
                          "` to show that the function may change it");
                continue;
            }
            const Type* at = synthOnce(arg.value);
            if (!at->isError() && !pt->isError() && at != pt)
                diags_.error(arg.value->span, what + " is `ref " + pt->str() + "`, so it must be exactly " +
                                                  quoted(pt) + ", but this is " + quoted(at));
            if (isPlace(arg.value)) requireModifiable(arg.value, "passed as `ref`", arg.value->span);
            if (auto* m = dyn_cast<MemberExpr>(arg.value); m && !m->staticMember)
                requireModifiable(m->base, "passed as `ref`", arg.value->span);
            continue;
        }
        if (arg.isRef) {
            synthOnce(arg.value);
            diags_.error(arg.value->span, what + " isn't a `ref` parameter, so `ref` isn't allowed here")
                .help("remove `ref`");
            continue;
        }
        checkExpr(arg.value, pt, what);
        if (mode == ParamMode::Default && escapes(pt))
            if (auto reason = readOnlyReason(arg.value)) {
                auto d = diags_.error(arg.value->span, *reason + ", but " + what + " of " + calleeName +
                                                           " isn't `final`, so the function could modify it");
                if (sig.decl)
                    d.help("if " + quoted(sig.decl->name) + " doesn't modify `" + sig.names[k] +
                           "`, declare it as `final " + sig.names[k] + ": " + pt->str() + "`; otherwise pass `copy(" +
                           std::string(sources_.text(arg.value->span)) + ")`");
                else
                    d.help("pass `copy(" + std::string(sources_.text(arg.value->span)) + ")` instead");
            }
    }

    // The same variable can't be passed as `ref` together with anything else that names it.
    for (size_t a = 0; a < n; ++a) {
        if (!call->args[a].isRef) continue;
        Symbol* root = rootSymbol(call->args[a].value);
        if (!root) continue;
        for (size_t b = 0; b < n; ++b) {
            if (a == b || (b < a && call->args[b].isRef)) continue;
            if (rootSymbol(call->args[b].value) == root) {
                diags_
                    .error(call->args[b].value->span,
                           quoted(root->name) + " is already passed as `ref` in this call, so it can't be passed again")
                    .note(call->args[a].value->span, "passed as `ref` here")
                    .help("the function could change it through the `ref` while reading it through the other "
                          "argument; pass a copy instead");
                break;
            }
        }
    }
    return sig.ret ? sig.ret : types_.errorType();
}

const Type* TypeChecker::synthCall(CallExpr* call) {
    const Type* t = synthCallOf(call);
    // Only a call with a signature takes keyword arguments (not `print`, `len` or conversions).
    if (!placed_.count(call))
        for (CallArg& a : call->args)
            if (!a.name.empty()) {
                diags_.error(a.nameSpan, "this call doesn't take keyword arguments (`" + a.name + "=`)")
                    .help("pass it by position");
                break;
            }
    return t;
}

const Type* TypeChecker::synthCallOf(CallExpr* call) {
    Expr* callee = call->callee;
    if (auto* name = dyn_cast<NameExpr>(callee)) {
        Symbol* sym = name->symbol;
        if (!sym) {
            for (CallArg& a : call->args) synth(a.value);
            return types_.errorType();
        }
        switch (sym->kind) {
        case SymbolKind::Function: {
            auto* fn = cast<FuncDecl>(sym->decl);
            checkUnsafeCallee(call, fn);
            const Signature& sig = signature(fn);
            if (!fn->typeParams.empty()) {
                Bindings b;
                if (!inferTypeArgs(call, sig, fn->typeParams, b, quoted(fn->name))) return types_.errorType();
                return callGeneric(call, fn, fn->typeParams, b, nullptr, name, quoted(fn->name));
            }
            return checkArgs(call, sig, quoted(fn->name));
        }
        case SymbolKind::BuiltinFunction: return synthBuiltinCall(call, sym);
        case SymbolKind::Class:
        case SymbolKind::Struct:
        case SymbolKind::Interface: return synthConstruct(call, sym);
        case SymbolKind::BuiltinType: return synthConversion(call, nullptr);
        case SymbolKind::BuiltinValue:
            if (sym->name == "super") {
                for (CallArg& a : call->args) synth(a.value);
                if (!call->args.empty()) diags_.error(call->span, "`super()` takes no arguments");
                if (fn_.ownerType && fn_.ownerType->base) return typeOfSymbol(fn_.ownerType->base);
                return types_.errorType(); // the resolver reported it
            }
            [[fallthrough]];
        default: {
            const Type* t = synth(callee);
            for (CallArg& a : call->args) synth(a.value);
            if (!t->isError()) diags_.error(callee->span, quoted(name->name) + " is " + quoted(t) + ", not a function");
            return types_.errorType();
        }
        }
    }
    if (auto* member = dyn_cast<MemberExpr>(callee)) return synthMethodCall(call, member);
    if (auto* index = dyn_cast<IndexExpr>(callee)) return synthTypeApplicationCall(call, index);
    if (auto* sized = dyn_cast<SizedExpr>(callee)) {
        auto* base = dyn_cast<NameExpr>(sized->base);
        const Type* target = types_.errorType();
        if (base && base->symbol && base->symbol->kind == SymbolKind::BuiltinType &&
            (base->name == "int" || base->name == "uint" || base->name == "float")) {
            if (std::optional<ConstValue> v = evalConst(sized->size, true)) {
                bool isFloat = base->name == "float";
                bool ok =
                    v->kind == ConstValue::Kind::Int &&
                    (isFloat ? (v->i == 32 || v->i == 64) : (v->i == 8 || v->i == 16 || v->i == 32 || v->i == 64));
                if (!ok)
                    diags_.error(sized->size->span, quoted(base->name) + " sizes can be " +
                                                        (isFloat ? "32 or 64" : "8, 16, 32 or 64") + ", not " +
                                                        v->str());
                else
                    target = isFloat ? types_.floatN(static_cast<unsigned>(v->i))
                                     : types_.intN(static_cast<unsigned>(v->i), base->name == "int");
            }
        } else {
            diags_.error(sized->span, "only `int`, `uint` and `float` take a size like `{32}`");
        }
        callee->type = target;
        if (target->isError()) {
            for (CallArg& a : call->args) synth(a.value);
            return target;
        }
        // Reuse the conversion rules with an explicit target.
        if (call->args.size() != 1) {
            for (CallArg& a : call->args) synth(a.value);
            diags_.error(call->span, quoted(target) + "(...) converts one value");
            return target;
        }
        Expr* v = call->args[0].value;
        const Type* vt = isIntegerLiteral(v) && target->isInteger() ? checkExpr(v, target) : synth(v);
        if (!vt->isError() && !vt->isNumeric() && !vt->is(TypeKind::Bool))
            diags_.error(v->span, "can't convert " + quoted(vt) + " to " + quoted(target));
        return target;
    }
    const Type* t = synth(callee);
    for (CallArg& a : call->args) synth(a.value);
    if (!t->isError()) diags_.error(callee->span, "this is " + quoted(t) + ", not a function");
    return types_.errorType();
}

const Type* TypeChecker::synthConversion(CallExpr* call, const Type*) {
    auto* name = cast<NameExpr>(call->callee);
    const std::string& n = name->name;
    const Type* target = nullptr;
    if (n == "int")
        target = types_.intType();
    else if (n == "uint")
        target = types_.intN(64, false);
    else if (n == "float")
        target = types_.floatType();
    else if (n == "bool")
        target = types_.boolType();
    if (n == "list" || n == "view" || n == "ptr" || n == "thread" || n == "channel") {
        for (CallArg& a : call->args) synth(a.value);
        diags_.error(call->span, quoted(n) + " needs a type argument here, like `" + n + "[int](...)`");
        return types_.errorType();
    }
    if (!target) {
        for (CallArg& a : call->args) synth(a.value);
        auto d = diags_.error(name->span, quoted(n) + " is a type and can't be called");
        if (n == "string") d.help("to convert something to a string, use `str(...)`");
        return types_.errorType();
    }
    if (call->args.size() != 1) {
        for (CallArg& a : call->args) synth(a.value);
        diags_.error(call->span, quoted(n) + "(...) converts one value");
        return target;
    }
    Expr* v = call->args[0].value;
    // An integer literal takes the target's integer type, so `uint(18446744073709551615)` is in
    // range; anything else (`int(3.9)`, `float(2)`) is converted from its own type.
    const Type* vt = isIntegerLiteral(v) && target->isInteger() ? checkExpr(v, target) : synth(v);
    if (vt->isError()) return target;
    if (target->is(TypeKind::Bool)) {
        if (!vt->is(TypeKind::Bool))
            diags_.error(call->span, "there's no conversion to `bool`; compare explicitly, like `x != 0`");
        return target;
    }
    if (vt->isNumeric() || vt->is(TypeKind::Bool)) return target;
    if (vt->is(TypeKind::String)) return target; // parsing; raises ValueError (§12)
    diags_.error(v->span, "can't convert " + quoted(vt) + " to " + quoted(target));
    return target;
}

const Type* TypeChecker::synthConstruct(CallExpr* call, Symbol* type) {
    if (type->kind == SymbolKind::Interface) {
        for (CallArg& a : call->args) synth(a.value);
        diags_.error(call->callee->span, quoted(type->name) + " is an interface, so it can't be created directly")
            .help("create an object of a class that implements it");
        return types_.errorType();
    }
    if (auto* cls = dyn_cast_or_null<ClassDecl>(type->decl); cls && cls->isAbstract)
        diags_.error(call->callee->span, quoted(type->name) + " is abstract, so it can't be created itself")
            .help("create an object of a class that inherits from it");
    if (auto* cls = dyn_cast_or_null<ClassDecl>(type->decl); cls && !cls->typeParams.empty())
        return constructGeneric(call, type, {});
    const Type* result = typeOfSymbol(type);
    std::string what = quoted(type->name);

    if (Symbol* init = type->findMember("__init__"); init && init->kind == SymbolKind::Method) {
        if (auto* fn = dyn_cast_or_null<FuncDecl>(init->decl)) {
            const Signature& sig = signature(fn);
            if (!sig.ret->is(TypeKind::Void) && !sig.ret->isError())
                diags_.error(fn->returnType->span, "`__init__` must return `void`");
            checkArgs(call, sig, what);
        }
        return result;
    }
    // No __init__: a struct takes its fields in order; a class takes nothing (fields use defaults).
    auto it = constructors_.find(type);
    if (it == constructors_.end()) {
        Signature sig;
        sig.ret = types_.voidType();
        if (type->kind == SymbolKind::Struct) {
            bool defaulted = false;
            for (Symbol* m : type->memberOrder) {
                if (m->kind != SymbolKind::Field || m->isStatic) continue;
                auto* fd = dyn_cast_or_null<FieldDecl>(m->decl);
                sig.params.push_back(fieldType(m));
                sig.modes.push_back(ParamMode::Default);
                sig.names.push_back(m->name);
                if (fd && fd->init)
                    defaulted = true;
                else if (!defaulted)
                    sig.minArgs = sig.params.size();
            }
        }
        it = constructors_.emplace(type, std::move(sig)).first;
    }
    checkArgs(call, it->second, what);
    return result;
}

const Type* TypeChecker::synthMethodCall(CallExpr* call, MemberExpr* callee) {
    if (callee->member == "__del__") {
        synth(callee->base);
        for (CallArg& a : call->args) synth(a.value);
        diags_.error(callee->span, "`__del__` runs by itself when the object is freed, so it can't be called")
            .note("a base class's `__del__` runs after the class's own without being called");
        return types_.voidType();
    }
    // `Type.static_method(...)`
    if (Symbol* m = callee->staticMember) {
        if (m->kind != SymbolKind::Method) {
            const Type* t = fieldType(m);
            for (CallArg& a : call->args) synth(a.value);
            if (!t->isError()) diags_.error(callee->span, quoted(callee->member) + " is a field, not a method");
            return types_.errorType();
        }
        auto* fn = cast<FuncDecl>(m->decl);
        checkUnsafeCallee(call, fn);
        return checkArgs(call, signature(fn), quoted(m->owner->name + "." + fn->name));
    }
    if (auto* baseName = dyn_cast<NameExpr>(callee->base); baseName && baseName->symbol && baseName->symbol->isType()) {
        for (CallArg& a : call->args) synth(a.value);
        return types_.errorType(); // reported by the resolver
    }

    const Type* base = synth(callee->base);
    if (base->isError()) {
        for (CallArg& a : call->args) synth(a.value);
        return base;
    }
    // `super().m()` runs the base class's own `m`, so there must be one.
    if (auto* sup = dyn_cast<CallExpr>(callee->base); sup && base->decl)
        if (auto* supName = dyn_cast<NameExpr>(sup->callee); supName && supName->name == "super")
            if (Symbol* m = base->decl->findMember(callee->member); m && m->kind == SymbolKind::Method)
                if (auto* fn = dyn_cast_or_null<FuncDecl>(m->decl); fn && fn->isAbstract)
                    diags_
                        .error(callee->memberSpan, quoted(m->owner->name + "." + callee->member) +
                                                       " has no body, so `super()` can't call it")
                        .note(fn->nameSpan, "declared without a body here");
    auto noArgs = [&](const char* method) {
        for (CallArg& a : call->args) synth(a.value);
        if (!call->args.empty()) diags_.error(call->span, std::string("`") + method + "()` takes no arguments");
    };
    if (base->is(TypeKind::View))
        if (FuncDecl* fn = builtinMethod(types_.list(base->elem), callee->member)) {
            for (CallArg& a : call->args) synth(a.value);
            if (!fn->params.empty() && fn->params[0].mode == ParamMode::Default) // it changes the list
                diags_.error(callee->memberSpan, "a view can't " + callee->member + ": it has a fixed size")
                    .help("`" + callee->member + "` the list the view comes from");
            else
                diags_.error(callee->memberSpan, "`" + callee->member + "` works on lists, not views (yet)")
                    .help("call it on the list the view comes from");
            return signature(fn).ret && !hasTypeParams(signature(fn).ret) ? signature(fn).ret : base->elem;
        }
    if (FuncDecl* fn = builtinMethod(base, callee->member)) return synthBuiltinMethod(call, callee, base, fn);
    if (base->isMapOrSet()) return synthMapMethod(call, callee, base);
    if (base->is(TypeKind::Thread) && callee->member == "join") {
        noArgs("join");
        return base->elem;
    }
    if (base->is(TypeKind::Channel)) {
        if (callee->member == "send") {
            if (call->args.size() != 1) {
                for (CallArg& a : call->args) synth(a.value);
                diags_.error(call->span, "`send` takes one value");
            } else {
                checkExpr(call->args[0].value, base->elem, "the value sent");
            }
            return types_.voidType();
        }
        if (callee->member == "recv") {
            noArgs("recv");
            return types_.optional(base->elem); // none once the channel is closed and empty
        }
        if (callee->member == "close") {
            noArgs("close");
            return types_.voidType();
        }
    }
    if (base->is(TypeKind::TypeParam)) {
        // What the constraints provide. (Std constraints describe operators and builtins, which
        // built-in types don't have as methods, so those are used through the operators.)
        for (Symbol* iface : constraintsOf(base->decl)) {
            Symbol* m = iface->findMember(callee->member);
            auto* fn = m && m->kind == SymbolKind::Method ? dyn_cast_or_null<FuncDecl>(m->decl) : nullptr;
            if (!fn) continue;
            if (auto* idecl = dyn_cast_or_null<InterfaceDecl>(iface->decl); idecl && idecl->builtin) {
                for (CallArg& a : call->args) synth(a.value);
                diags_
                    .error(callee->span, quoted(callee->member) + " comes from " + quoted(iface->name) +
                                             ", whose methods are used through operators and builtins")
                    .help("write the operator, or `str(x)`, instead");
                return types_.errorType();
            }
            Bindings self;
            if (iface->selfType) self[iface->selfType] = base;
            return checkArgs(call, substitute(signature(fn), self), quoted(callee->member));
        }
        for (CallArg& a : call->args) synth(a.value);
        diags_.error(callee->memberSpan, quoted(base) + " has no method " + quoted(callee->member))
            .help("generic code can only call what " + quoted(base) +
                  "'s constraints provide; add an interface with this method, like `" + base->str() + ": HasIt`");
        return types_.errorType();
    }
    if (base->is(TypeKind::Class) || base->is(TypeKind::Interface)) {
        Symbol* m = base->decl->findMember(callee->member);
        if (m && m->kind == SymbolKind::Method) {
            auto* fn = cast<FuncDecl>(m->decl);
            checkUnsafeCallee(call, fn);
            if (!fn->typeParams.empty() && !m->isStatic) { // a generic method: its own type arguments
                std::string what = quoted(callee->member);
                if (base->is(TypeKind::Interface)) {
                    for (CallArg& a : call->args) synth(a.value);
                    diags_.error(callee->span, "generic methods can't be called through an interface")
                        .help("call it on the class itself");
                    return types_.errorType();
                }
                Bindings b = bindingsOf(base);
                if (!inferTypeArgs(call, memberSignature(base, fn), fn->typeParams, b, what)) return types_.errorType();
                return callGeneric(call, fn, fn->typeParams, b, base->decl, nullptr, what);
            }
            if (m->isStatic) {
                diags_.error(callee->memberSpan, quoted(callee->member) +
                                                     " is a static method; call it through the type: `" +
                                                     m->owner->name + "." + callee->member + "(...)`");
            } else {
                const Signature& sig = memberSignature(base, fn);
                // The receiver's mode: plain `self` in a class (and `ref self` in a struct) can modify it.
                bool modifies = base->isStruct() ? sig.selfMode == ParamMode::Ref
                                                 : sig.selfMode != ParamMode::Final && !base->is(TypeKind::Interface);
                if (modifies) {
                    if (auto reason = readOnlyReason(callee->base)) {
                        auto d = diags_.error(callee->span, *reason + ", so it can't call " + quoted(callee->member) +
                                                                ", which may modify it");
                        if (base->isStruct())
                            d.note(fn->nameSpan, quoted(callee->member) + " takes `ref self`");
                        else
                            d.help("if " + quoted(callee->member) +
                                   " doesn't modify the object, declare it with "
                                   "`final self`")
                                .note(fn->nameSpan, quoted(callee->member) + " is declared here");
                    } else if (base->isStruct() && !isPlace(callee->base)) {
                        diags_.error(callee->span, quoted(callee->member) +
                                                       " takes `ref self`, so it needs a variable, "
                                                       "field or element to modify, not a temporary value");
                    }
                }
            }
            return checkArgs(call, memberSignature(base, fn), quoted(callee->member));
        }
    }
    const Type* t = synthMember(callee); // reports the missing member or the non-method
    for (CallArg& a : call->args) synth(a.value);
    if (!t->isError()) diags_.error(callee->span, quoted(callee->member) + " is " + quoted(t) + ", not a method");
    return types_.errorType();
}

FuncDecl* TypeChecker::builtinMethod(const Type* base, const std::string& name) const {
    auto it = builtinMethods_.find({base->kind, name});
    if (it == builtinMethods_.end()) return nullptr;
    if (name[0] == '_' && !(fn_.fn && fn_.fn->builtinMethod)) return nullptr; // the standard library's own
    return it->second;
}

/// `s.split(",")`: a method of a built-in type written in the standard library. From here on
/// it's the plain call `split(s, ",")`, so nothing after the checker knows the difference.
const Type* TypeChecker::synthBuiltinMethod(CallExpr* call, MemberExpr* callee, const Type* base, FuncDecl* fn) {
    auto withoutSelf = [](Signature sig) { // for the arguments written in the call
        sig.params.erase(sig.params.begin());
        sig.modes.erase(sig.modes.begin());
        sig.names.erase(sig.names.begin());
        if (!sig.defaults.empty()) sig.defaults.erase(sig.defaults.begin());
        if (sig.minArgs > 0) --sig.minArgs;
        return sig;
    };
    std::string what = quoted(callee->member);
    const Signature& sig = signature(fn);
    checkUnsafeCallee(call, fn);
    FuncDecl* target = fn;
    const Type* type;
    if (fn->typeParams.empty()) {
        type = checkArgs(call, withoutSelf(sig), what);
    } else {
        // `xs.reverse()`: `T` from the list's type, any others from the arguments.
        Bindings b;
        std::vector<std::pair<const Symbol*, const Type*>> conflicts;
        unify(sig.params[0], base, b, fn->typeParams, conflicts);
        // When the list settles every type parameter (`T` of `xs.append(x)`), the arguments are
        // just checked against it ("argument 1 should be `int`"), not used to infer.
        bool settled = std::all_of(fn->typeParams.begin(), fn->typeParams.end(),
                                   [&](const TypeParam& tp) { return b.count(tp.symbol) > 0; });
        if (!settled && !inferTypeArgs(call, withoutSelf(sig), fn->typeParams, b, what)) return types_.errorType();
        std::vector<const Type*> args;
        for (const TypeParam& tp : fn->typeParams) args.push_back(b.at(tp.symbol));
        auto fail = [&] {
            for (CallArg& a : call->args) presynthesized_.erase(a.value);
            return types_.errorType();
        };
        if (!checkConstraints(fn->typeParams, args, call->span, what)) return fail();
        if (std::any_of(args.begin(), args.end(), [](const Type* a) { return hasTypeParams(a); })) {
            // Inside generic code: the copy made for each use checks the call again.
            type = checkArgs(call, withoutSelf(substitute(sig, b)), what);
        } else {
            FuncDecl* inst = instantiateFunction(fn, args, nullptr, call->span);
            if (!inst) return fail();
            target = inst;
            call->instance = inst;
            type = checkArgs(call, withoutSelf(signature(inst)), what);
        }
    }
    // A method that changes the list (its `self` isn't `final`) can't be used on a read-only one.
    if (sig.modes[0] == ParamMode::Default && escapes(base)) {
        if (sources_.isLibrary(fn->nameSpan.file)) // pointing into the std wouldn't help
            requireModifiable(callee->base, "changed by " + what, callee->base->span);
        else if (auto reason = readOnlyReason(callee->base))
            diags_.error(callee->base->span, *reason + ", but " + what + " changes it")
                .note(fn->params[0].span, "its `self` isn't `final`");
    }
    if (!ast_) return type;
    auto* name = ast_->make<NameExpr>(callee->memberSpan, target->name);
    name->symbol = target->symbol;
    call->args.insert(call->args.begin(), CallArg{callee->base});
    call->callee = name;
    return type;
}

const Type* TypeChecker::synthTypeApplicationCall(CallExpr* call, IndexExpr* callee) {
    Expr* calleeBase = callee->base;
    if (auto* sized = dyn_cast<SizedExpr>(calleeBase); sized && !sized->modifier.empty()) calleeBase = sized->base;
    auto* name = dyn_cast<NameExpr>(calleeBase);
    Symbol* sym = name ? name->symbol : nullptr;
    auto argsAsTypes = [&]() {
        // Type arguments arrive as expressions (`list[int]`).
        std::vector<const Type*> out;
        for (Expr* e : callee->indices) out.push_back(typeFromExpr(e));
        return out;
    };

    if (sym && sym->kind == SymbolKind::BuiltinType && (sym->name == "map" || sym->name == "set")) {
        // `map[K, V]()` and `set{ordered}[T]()`: empty.
        const Type* t = typeFromExpr(callee);
        for (CallArg& a : call->args) synth(a.value);
        if (!call->args.empty())
            diags_.error(call->span, "`" + std::string(sources_.text(callee->span)) + "()` takes no arguments")
                .help(sym->name == "map" ? "write the entries as a map literal: `{k: v, ...}`"
                                         : "write the elements as a set literal: `{a, b, c}`");
        return t;
    }
    if (auto* sized = dyn_cast<SizedExpr>(callee->base); sized && !sized->modifier.empty()) {
        for (CallArg& a : call->args) synth(a.value);
        diags_.error(sized->span, "only `map` and `set` take `{" + sized->modifier + "}`");
        return types_.errorType();
    }
    if (sym && sym->kind == SymbolKind::BuiltinType && (sym->name == "list" || sym->name == "channel")) {
        std::vector<const Type*> args = argsAsTypes();
        if (args.size() != 1) {
            diags_.error(callee->span, quoted(sym->name) + " takes one type argument");
            return types_.errorType();
        }
        for (CallArg& a : call->args) synth(a.value);
        if (!call->args.empty()) {
            auto d =
                diags_.error(call->span, "`" + std::string(sources_.text(callee->span)) + "()` takes no arguments");
            if (sym->name == "list") d.help("write the elements as a list literal: `[a, b, c]`");
        }
        if (args[0]->isError()) return args[0];
        return sym->name == "list" ? types_.list(args[0]) : types_.channel(args[0]);
    }
    if (sym && sym->kind == SymbolKind::BuiltinType && sym->name == "ptr") { // `ptr[uint{8}](p)`: reinterpret
        requireUnsafe(call->span, "converting a pointer");
        std::vector<const Type*> args = argsAsTypes();
        if (call->args.size() != 1) {
            for (CallArg& a : call->args) synth(a.value);
            diags_.error(call->span, "`ptr[T](p)` converts one pointer");
            return types_.errorType();
        }
        const Type* from = synth(call->args[0].value);
        if (!from->isError() && !from->is(TypeKind::Ptr))
            diags_.error(call->args[0].value->span, "`ptr[T](...)` converts a pointer, but this is " + quoted(from));
        if (args.size() != 1 || args[0]->isError()) return types_.errorType();
        return types_.ptr(args[0]);
    }
    if (sym && sym->kind == SymbolKind::BuiltinFunction && sym->name == "alloc") {
        requireUnsafe(call->span, "`alloc`");
        std::vector<const Type*> args = argsAsTypes();
        if (call->args.size() != 1) {
            for (CallArg& a : call->args) synth(a.value);
            diags_.error(call->span, "`alloc[T](n)` takes the number of elements");
        } else {
            checkExpr(call->args[0].value, types_.intType(), "the element count");
        }
        if (args.size() != 1 || args[0]->isError()) return types_.errorType();
        return types_.ptr(args[0]);
    }
    if (sym && (sym->kind == SymbolKind::Class || sym->kind == SymbolKind::Struct)) {
        const std::vector<TypeParam>* params = typeParamsOf(sym);
        if (params && !params->empty()) return constructGeneric(call, sym, argsAsTypes());
        for (CallArg& a : call->args) synth(a.value);
        diags_.error(callee->span, quoted(sym->name) + " doesn't take type arguments");
        return types_.errorType();
    }
    if (sym && sym->kind == SymbolKind::Function) {
        auto* fn = cast<FuncDecl>(sym->decl);
        std::vector<const Type*> args = argsAsTypes();
        if (args.size() != fn->typeParams.size()) {
            for (CallArg& a : call->args) synth(a.value);
            if (fn->typeParams.empty())
                diags_.error(callee->span, quoted(fn->name) + " isn't generic, so it takes no type arguments");
            else
                diags_.error(callee->span, quoted(fn->name) + " takes " + std::to_string(fn->typeParams.size()) +
                                               " type argument" + (fn->typeParams.size() == 1 ? "" : "s") + ", but " +
                                               std::to_string(args.size()) + " were given");
            return types_.errorType();
        }
        for (const Type* a : args)
            if (a->isError()) {
                for (CallArg& arg : call->args) synth(arg.value);
                return a;
            }
        Bindings b;
        for (size_t i = 0; i < args.size(); ++i) b[fn->typeParams[i].symbol] = args[i];
        call->callee = name; // the type arguments are recorded in the copy it calls
        return callGeneric(call, fn, fn->typeParams, b, nullptr, name, quoted(fn->name));
    }
    for (CallArg& a : call->args) synth(a.value);
    const Type* t = synth(callee);
    if (!t->isError()) diags_.error(callee->span, "this is " + quoted(t) + ", not a function");
    return types_.errorType();
}

const Type* TypeChecker::synthBuiltinCall(CallExpr* call, Symbol* builtin) {
    const std::string& n = builtin->name;
    auto& args = call->args;
    std::string fname = "`" + n + "`";
    // A `_name` is the standard library's own, for builtins as for its functions.
    if (n[0] == '_' && !sources_.isLibrary(call->span.file))
        diags_.error(call->span, fname + " is internal to the standard library");
    auto arity = [&](size_t lo, size_t hi) {
        if (args.size() >= lo && args.size() <= hi) return true;
        for (CallArg& a : args) synth(a.value);
        std::string expected = lo == hi ? std::to_string(lo) : std::to_string(lo) + " to " + std::to_string(hi);
        if (hi == SIZE_MAX) expected = "at least " + std::to_string(lo);
        diags_.error(call->span, fname + " takes " + expected + " argument" + (hi == 1 && lo == 1 ? "" : "s") +
                                     ", but " + std::to_string(args.size()) + (args.size() == 1 ? " was" : " were") +
                                     " given");
        return false;
    };
    for (CallArg& a : args)
        if (a.isRef) {
            diags_.error(a.value->span, fname + " doesn't take `ref` arguments").help("remove `ref`");
            a.isRef = false;
        }
    auto value = [&](size_t i) { return args[i].value; };
    // A numeric argument; literals become `fallback`.
    auto numeric = [&](size_t i, const Type* fallback) {
        Expr* e = value(i);
        // An integer literal takes the fallback's type (`abs(-5)` is an `int`); a float literal
        // is a float whatever the fallback.
        const Type* t = isIntegerLiteral(e) ? checkExpr(e, fallback) : synth(e);
        if (!t->isError() && !t->isNumeric()) {
            diags_.error(e->span, fname + " needs a number, but this is " + quoted(t));
            return types_.errorType();
        }
        return t;
    };

    if (n == "print") {
        for (CallArg& a : args) {
            const Type* t = synth(a.value);
            if (t->is(TypeKind::Void))
                diags_.error(a.value->span, "this produces no value (`void`), so there's nothing to print");
            else if (t->is(TypeKind::Range)) {} // reported
        }
        return types_.voidType();
    }
    if (n == "input") {
        if (!arity(0, 1)) return types_.stringType();
        if (!args.empty()) checkExpr(value(0), types_.stringType(), "the prompt");
        return types_.stringType();
    }
    if (n == "len") {
        if (!arity(1, 1)) return types_.intType();
        const Type* t = synth(value(0));
        if (t->isError() || t->is(TypeKind::List) || t->is(TypeKind::View) || t->is(TypeKind::String) ||
            t->isMapOrSet())
            return types_.intType();
        if (t->is(TypeKind::Class)) {
            if (const Signature* d = dunder(t, "__len__")) {
                if (!d->ret->isInteger() && !d->ret->isError())
                    diags_.error(value(0)->span, "`__len__` must return `int`");
                return types_.intType();
            }
            diags_.error(value(0)->span, quoted(t) + " has no length").help("define `__len__` in " + quoted(t));
            return types_.intType();
        }
        auto d = diags_.error(value(0)->span, quoted(t) + " has no length");
        if (t->is(TypeKind::Optional)) d.help("use `match` to get the value out first");
        return types_.intType();
    }
    if (n == "range") {
        if (arity(1, 3))
            for (size_t i = 0; i < args.size(); ++i) checkExpr(value(i), types_.intType(), "a `range` bound");
        if (call != forIterable_) {
            diags_.error(call->span, "`range(...)` can only be used directly in a `for` loop")
                .help("`for i in range(n):` counts without making a list");
            return types_.errorType();
        }
        return types_.rangeType();
    }
    if (n == "enumerate") {
        if (!arity(1, 1)) return types_.errorType();
        const Type* t = synth(value(0));
        if (call != forIterable_) {
            diags_.error(call->span, "`enumerate(...)` can only be used directly in a `for` loop")
                .help("write `for i, x in enumerate(xs):`");
            return types_.errorType();
        }
        if (t->isError()) return t;
        if (t->is(TypeKind::List) || t->is(TypeKind::View)) return t->elem;
        if (t->is(TypeKind::String)) return t;
        diags_.error(value(0)->span, "can't enumerate " + quoted(t));
        return types_.errorType();
    }
    if (n == "str") {
        if (!arity(1, 1)) return types_.stringType();
        const Type* t = synth(value(0));
        if (t->is(TypeKind::Void))
            diags_.error(value(0)->span, "this produces no value (`void`), so it can't be converted");
        return types_.stringType();
    }
    if (n == "abs") {
        if (!arity(1, 1)) return types_.errorType();
        return numeric(0, types_.intType());
    }
    if (n == "sqrt") {
        if (!arity(1, 1)) return types_.floatType();
        Expr* e = value(0);
        const Type* t = isAdaptableLiteral(e) && !isa<ListLiteralExpr>(e) ? checkExpr(e, types_.floatType()) : synth(e);
        if (!t->isError() && !t->is(TypeKind::Float)) {
            auto d = diags_.error(e->span, "`sqrt` needs a `float`, but this is " + quoted(t));
            if (t->isInteger()) d.help("convert it with `float(...)`");
            return types_.floatType();
        }
        return t->isError() ? types_.floatType() : t;
    }
    if (n == "floor" || n == "ceil") {
        if (!arity(1, 1)) return types_.intType();
        Expr* e = value(0);
        const Type* t = isAdaptableLiteral(e) && !isa<ListLiteralExpr>(e) ? checkExpr(e, types_.floatType()) : synth(e);
        if (!t->isError() && !t->is(TypeKind::Float)) {
            auto d = diags_.error(e->span, fname + " needs a `float`, but this is " + quoted(t));
            if (t->isInteger()) d.note("an integer is already whole");
        }
        return types_.intType(); // like Python: floor(2.7) == 2
    }
    if (n == "min" || n == "max" || n == "pow") {
        bool isPow = n == "pow";
        if (!isPow && args.size() == 1) {
            const Type* t = synth(value(0));
            if (t->isError()) return t;
            if ((t->is(TypeKind::List) || t->is(TypeKind::View)) &&
                (t->elem->isNumeric() || t->elem->is(TypeKind::String)))
                return t->elem;
            diags_.error(value(0)->span,
                         fname + " of one value needs a list of numbers or strings, but this is " + quoted(t));
            return types_.errorType();
        }
        if (!arity(2, isPow ? 2 : SIZE_MAX)) return types_.errorType();
        // All arguments share one type; literals adapt to the first non-literal.
        const Type* common = nullptr;
        for (CallArg& a : args)
            if (!isAdaptableLiteral(a.value)) {
                common = synth(a.value);
                break;
            }
        if (!common) {
            bool anyFloat = false;
            for (CallArg& a : args) {
                Expr* e = a.value;
                if (auto* un = dyn_cast<UnaryExpr>(e)) e = un->operand;
                anyFloat = anyFloat || isa<FloatLiteralExpr>(e);
            }
            common = anyFloat ? types_.floatType() : types_.intType();
        }
        if (common->isError()) {
            for (CallArg& a : args)
                if (!a.value->type) synth(a.value);
            return common;
        }
        bool okType = common->isNumeric() || (!isPow && common->is(TypeKind::String));
        if (!okType) {
            for (CallArg& a : args)
                if (!a.value->type) synth(a.value);
            diags_.error(call->span, fname + " needs numbers" + std::string(isPow ? "" : " or strings") +
                                         ", but these are " + quoted(common));
            return types_.errorType();
        }
        for (size_t i = 0; i < args.size(); ++i) {
            if (value(i)->type == common && !isAdaptableLiteral(value(i))) continue;
            checkExpr(value(i), common, "argument " + std::to_string(i + 1) + " of " + fname);
        }
        return common;
    }
    if (n == "panic") {
        if (arity(1, 1)) checkExpr(value(0), types_.stringType(), "the panic message");
        return types_.voidType();
    }
    if (n == "_list_set_len") { // the standard library's `append` and `pop` are built on it
        if (arity(2, 2)) {
            const Type* t = synth(value(0));
            if (!t->is(TypeKind::List) && !t->isError())
                diags_.error(value(0)->span, "`_list_set_len` takes a list, but this is " + quoted(t));
            requireModifiable(value(0), "resized", value(0)->span);
            checkExpr(value(1), types_.intType(), "the new length");
        }
        return types_.voidType();
    }
    if (n == "ord") { // a character's code point
        if (arity(1, 1)) checkExpr(value(0), types_.stringType(), "the argument of `ord`");
        return types_.intType();
    }
    if (n == "chr") { // the character with this code point
        if (arity(1, 1)) checkExpr(value(0), types_.intType(), "the argument of `chr`");
        return types_.stringType();
    }
    if (n == "gc_collect") { // how many objects in cycles it freed
        arity(0, 0);
        return types_.intType();
    }
    if (n == "alloc") {
        for (CallArg& a : args) synth(a.value);
        diags_.error(call->span, "`alloc` needs the element type: `alloc[int](n)`");
        return types_.errorType();
    }
    if (builtin->module == "atomic") return checkAtomic(call, n);
    if (n == "perftime") {
        if (arity(1, 1) && !checkExpr(value(0), types_.stringType(), "the label")->isError()) {
            // One row in the table per label, so it must be known when compiling.
            std::optional<ConstValue> label = evalConst(value(0), false);
            if (label && label->kind == ConstValue::Kind::String)
                perftimeLabels_[call] = label->s;
            else
                diags_.error(value(0)->span, "a `perftime` label must be a constant string")
                    .help("each label is one row of the timing table; use a string literal or a `const`");
        }
        if (call != withItem_)
            diags_.error(call->span, "`perftime(...)` is used as `with perftime(\"label\"):`")
                .help("the block it heads is what's timed");
        return types_.voidType();
    }
    for (CallArg& a : args) synth(a.value);
    return types_.errorType();
}

// ============================================================================
// Atomics (the std's `atomic` module)
// ============================================================================

const Type* TypeChecker::checkAtomic(CallExpr* call, const std::string& op) {
    std::string fname = "`atomic." + op + "`";
    requireUnsafe(call->span, fname);
    // The operands after the place: `store`/`swap`/`add`/`sub` take a value, `cas` the
    // expected and new ones; then the order, which may be left out.
    size_t values = op == "load" ? 0 : op == "cas" ? 2 : 1;
    auto& args = call->args;
    if (args.size() < 1 + values || args.size() > 2 + values) {
        for (CallArg& a : args) synth(a.value);
        std::string need = std::to_string(1 + values) + " or " + std::to_string(2 + values);
        diags_.error(call->span, fname + " takes " + need + " arguments, but " + std::to_string(args.size()) +
                                     (args.size() == 1 ? " was" : " were") + " given");
        return types_.errorType();
    }
    Expr* place = args[0].value;
    const Type* t = synth(place);
    if (t->isError()) {
        for (size_t i = 1; i < args.size(); ++i) synth(args[i].value);
        return types_.errorType();
    }
    // A field of an object (or a static field), or what a pointer points at: memory that
    // stays where it is. A local variable can't be seen by another thread.
    auto* member = dyn_cast<MemberExpr>(place);
    auto* index = dyn_cast<IndexExpr>(place);
    bool where = (member && member->staticMember && member->staticMember->kind == SymbolKind::Field) ||
                 (member && !member->staticMember && member->base->type && member->base->type->isClass()) ||
                 (index && index->base->type && index->base->type->is(TypeKind::Ptr));
    if (!where)
        diags_.error(place->span, fname + " works on a field of an object or what a pointer points at")
            .help("other threads can only see memory that stays where it is: a field, or `p[i]` of a `ptr`");
    bool arithmetic = op == "add" || op == "sub";
    if (!(t->isInteger() || (!arithmetic && (t->is(TypeKind::Bool) || t->is(TypeKind::Ptr)))))
        diags_.error(place->span, fname + " works on " +
                                      std::string(arithmetic ? "integers" : "integers, `bool` and `ptr`") +
                                      ", but this is " + quoted(t));
    if (op != "load") requireModifiable(place, "changed", place->span);
    for (size_t i = 1; i <= values; ++i)
        checkExpr(args[i].value, t, values == 2 ? (i == 1 ? "the expected value" : "the new value") : "the value");
    // The order: a constant, and one that means something for this operation.
    int order = 4; // SEQ_CST
    if (args.size() == 2 + values) {
        Expr* e = args.back().value;
        checkExpr(e, types_.intType(), "the memory order");
        std::optional<ConstValue> v = evalConst(e, false);
        if (!v || v->kind != ConstValue::Kind::Int || v->i < 0 || v->i > 4) {
            diags_.error(e->span, "the memory order must be one of `atomic`'s constants")
                .help("`RELAXED`, `ACQUIRE`, `RELEASE`, `ACQ_REL` or `SEQ_CST`");
        } else {
            order = static_cast<int>(v->i);
            static const char* names[] = {"RELAXED", "ACQUIRE", "RELEASE", "ACQ_REL", "SEQ_CST"};
            if (op == "load" && (order == 2 || order == 3))
                diags_.error(e->span, std::string("a load can't be `") + names[order] + "`")
                    .help("a load is `RELAXED`, `ACQUIRE` or `SEQ_CST`: it reads, so it has nothing to release");
            else if (op == "store" && (order == 1 || order == 3))
                diags_.error(e->span, std::string("a store can't be `") + names[order] + "`")
                    .help("a store is `RELAXED`, `RELEASE` or `SEQ_CST`: it writes, so it has nothing to acquire");
        }
    }
    atomicOrders_[call] = order;
    if (op == "store") return types_.voidType();
    if (op == "cas") return types_.boolType();
    return t; // the value it read (`add`/`sub`/`swap`: the one before)
}

// ============================================================================
// Unsafe code (§18)
// ============================================================================

void TypeChecker::requireUnsafe(SourceSpan at, const std::string& what) {
    if (unsafe_ > 0 || sources_.isLibrary(at.file)) return; // the standard library may use it anywhere
    diags_.error(at, what + " is only allowed in `unsafe` code")
        .help("put it in an `unsafe:` block, or mark the function `unsafe fn`");
}

void TypeChecker::checkUnsafeCallee(CallExpr* call, FuncDecl* fn) {
    if (fn->isExtern)
        requireUnsafe(call->span, "calling the C function " + quoted(fn->name));
    else if (fn->isUnsafe)
        requireUnsafe(call->span, "calling the `unsafe fn` " + quoted(fn->name));
}

namespace {
bool mentionsPtr(const Type* t) {
    if (!t) return false;
    if (t->is(TypeKind::Ptr)) return true;
    if (mentionsPtr(t->elem) || mentionsPtr(t->key)) return true;
    for (const Type* e : t->elems)
        if (mentionsPtr(e)) return true;
    return false;
}

/// What C can pass: numbers, `bool`, pointers (`ptr[T]?` is a pointer that may be null).
bool isCType(const Type* t) {
    if (t->isNumeric() || t->is(TypeKind::Bool) || t->is(TypeKind::Ptr)) return true;
    return t->is(TypeKind::Optional) && t->elem->is(TypeKind::Ptr);
}
} // namespace

void TypeChecker::checkUnsafeSignature(FuncDecl* fn, const Signature& sig) {
    if (fn->instanceOf) return; // a generic copy: `T` may stand for a pointer type
    size_t i = 0;
    for (Param& p : fn->params) {
        if (p.isSelf) continue;
        const Type* t = i < sig.params.size() ? sig.params[i] : nullptr;
        ++i;
        if (!t || t->isError()) continue;
        if (fn->isExtern) {
            if (!isCType(t))
                diags_
                    .error(p.type ? p.type->span : p.span,
                           "a C function takes numbers, `bool` and pointers, but this is " + quoted(t))
                    .help("strings and lists are passed by their data: a `ptr[uint{8}]` and a length");
            if (p.mode != ParamMode::Default)
                diags_.error(p.span, "a C function's parameters are plain values; remove the mode");
        } else if (mentionsPtr(t) && !fn->isUnsafe) {
            diags_.error(p.type ? p.type->span : p.span, "only an `unsafe fn` can take a pointer")
                .help("mark it `unsafe fn " + fn->name + "`");
        }
    }
    if (!sig.ret || sig.ret->isError()) return;
    SourceSpan at = fn->returnType ? fn->returnType->span : fn->nameSpan;
    if (fn->isExtern) {
        if (!sig.ret->is(TypeKind::Void) && !isCType(sig.ret))
            diags_.error(at,
                         "a C function returns a number, `bool`, a pointer or `void`, but this is " + quoted(sig.ret));
        if (!fn->typeParams.empty()) diags_.error(fn->nameSpan, "a C function can't be generic");
    } else if (mentionsPtr(sig.ret) && !fn->isUnsafe) {
        diags_.error(at, "only an `unsafe fn` can return a pointer").help("mark it `unsafe fn " + fn->name + "`");
    }
}

} // namespace alder
