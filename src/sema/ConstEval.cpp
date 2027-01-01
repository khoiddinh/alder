// Compile-time evaluation (§16): the interpreter behind `const` values, and the purity analysis
// that says which functions it may run.
#include "sema/ConstEval.h"

#include <llvm/Support/Casting.h>
#include <llvm/Support/SaveAndRestore.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

using llvm::cast;
using llvm::dyn_cast;
using llvm::dyn_cast_or_null;
using llvm::isa;

namespace alder {

namespace {

std::string quoted(const std::string& s) { return "`" + s + "`"; }
std::string quoted(const Type* t) { return "`" + t->str() + "`"; }

/// The exception that ends an evaluation: an error (or, with an empty message, errors already
/// reported in the code it ran).
struct CtFail {
    SourceSpan at;
    std::string msg;
    std::string help;
};

std::string int128ToString(__int128 v) {
    if (v == 0) return "0";
    bool negative = v < 0;
    unsigned __int128 u = negative ? -static_cast<unsigned __int128>(v) : static_cast<unsigned __int128>(v);
    std::string out;
    while (u) {
        out += static_cast<char>('0' + static_cast<int>(u % 10));
        u /= 10;
    }
    if (negative) out += '-';
    std::reverse(out.begin(), out.end());
    return out;
}

std::string withCommas(int64_t v) {
    std::string digits = std::to_string(v), out;
    for (size_t k = 0; k < digits.size(); ++k) {
        if (k && (digits.size() - k) % 3 == 0) out += ',';
        out += digits[k];
    }
    return out;
}

/// As the runtime prints a float (runtime/core.c, format_float): Python's repr.
std::string formatFloat(double v, bool single) {
    if (std::isnan(v)) return "nan";
    if (std::isinf(v)) return v < 0 ? "-inf" : "inf";
    if (v == 0) return std::signbit(v) ? "-0.0" : "0.0";
    char buf[40];
    int maxDigits = single ? 9 : 17;
    for (int p = 1; p <= maxDigits; ++p) {
        std::snprintf(buf, sizeof buf, "%.*e", p - 1, v);
        double back = std::strtod(buf, nullptr);
        if (single ? static_cast<float>(back) == static_cast<float>(v) : back == v) break;
    }
    const char* s = buf;
    bool negative = *s == '-';
    if (negative) ++s;
    std::string digits;
    for (; *s && *s != 'e'; ++s)
        if (*s != '.') digits += *s;
    while (digits.size() > 1 && digits.back() == '0') digits.pop_back();
    int exp = std::atoi(s + 1);
    int n = static_cast<int>(digits.size());
    std::string out = negative ? "-" : "";
    if (exp >= -4 && exp < 16) {
        if (exp >= 0) {
            for (int i = 0; i <= exp; ++i) out += i < n ? digits[i] : '0';
            out += '.';
            if (n > exp + 1)
                out += digits.substr(exp + 1);
            else
                out += '0';
        } else {
            out += "0.";
            out += std::string(-exp - 1, '0');
            out += digits;
        }
    } else {
        out += digits[0];
        if (n > 1) out += "." + digits.substr(1);
        char e[8];
        std::snprintf(e, sizeof e, "e%c%02d", exp < 0 ? '-' : '+', exp < 0 ? -exp : exp);
        out += e;
    }
    return out;
}

/// As the runtime shows a string inside a list (alder_buf_str_repr).
std::string reprString(const std::string& s) {
    bool hasSingle = s.find('\'') != std::string::npos, hasDouble = s.find('"') != std::string::npos;
    char quote = hasSingle && !hasDouble ? '"' : '\'';
    std::string out(1, quote);
    for (unsigned char c : s) {
        if (c == '\\' || c == static_cast<unsigned char>(quote)) {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 0x20 || c == 0x7F) {
            char esc[8];
            std::snprintf(esc, sizeof esc, "\\x%02x", c);
            out += esc;
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + quote;
}

bool isContinuation(unsigned char c) { return (c & 0xC0) == 0x80; }

/// The code points of a UTF-8 string, each as its own string.
std::vector<std::string> codePoints(const std::string& s) {
    std::vector<std::string> out;
    for (size_t k = 0; k < s.size();) {
        size_t e = k + 1;
        while (e < s.size() && isContinuation(static_cast<unsigned char>(s[e]))) ++e;
        out.push_back(s.substr(k, e - k));
        k = e;
    }
    return out;
}

int64_t codePointCount(const std::string& s) {
    int64_t n = 0;
    for (unsigned char c : s) n += !isContinuation(c);
    return n;
}

} // namespace

// ============================================================================
// Running
// ============================================================================

std::optional<ConstValue> ConstEvaluator::run(Expr* expr, const Type* type, const std::string& name) {
    callSite_ = expr->span;
    frames_.emplace_back();
    try {
        CtValue v = eval(expr);
        frames_.clear();
        return toConst(v, type, expr->span, name);
    } catch (const CtFail& f) {
        frames_.clear();
        if (f.msg.empty()) return std::nullopt; // errors in the code it ran, already reported
        auto d = tc_.diags_.error(expr->span, quoted(name) + " can't be computed at compile time");
        d.note(f.at, f.msg);
        if (!f.help.empty()) d.help(f.help);
        return std::nullopt;
    }
}

void ConstEvaluator::fail(SourceSpan at, std::string msg, std::string help) const {
    throw CtFail{at, std::move(msg), std::move(help)};
}

void ConstEvaluator::step(SourceSpan at) {
    if (++steps_ > tc_.constStepLimit_)
        fail(at, "it was still running after " + withCommas(tc_.constStepLimit_) + " steps (stopped here)",
             "is there a loop that never ends? Compile-time evaluation is capped so the compiler can't hang");
}

bool ConstEvaluator::ready(FuncDecl* fn) { return tc_.ensureChecked(fn); }

CtValue* ConstEvaluator::lookup(const Symbol* sym) {
    auto& vars = frames_.back().vars;
    for (auto it = vars.rbegin(); it != vars.rend(); ++it)
        if (it->first == sym) return &it->second;
    return nullptr;
}

void ConstEvaluator::bind(const Symbol* sym, CtValue v) {
    if (CtValue* slot = lookup(sym)) {
        *slot = std::move(v);
        return;
    }
    frames_.back().vars.emplace_back(sym, std::move(v));
}

// ============================================================================
// Values
// ============================================================================

CtValue ConstEvaluator::noneValue() {
    CtValue v;
    v.k = CtValue::K::None;
    return v;
}

CtValue ConstEvaluator::boolValue(bool b) {
    CtValue v;
    v.k = CtValue::K::Bool;
    v.i = b;
    return v;
}

CtValue ConstEvaluator::strValue(std::string s) {
    CtValue v;
    v.k = CtValue::K::Str;
    v.s = std::make_shared<const std::string>(std::move(s));
    return v;
}

namespace {
__int128 minOf(const Type* t) {
    if (!t->isSigned) return 0;
    return -(static_cast<__int128>(1) << (t->bits - 1));
}
__int128 maxOf(const Type* t) { return (static_cast<__int128>(1) << (t->isSigned ? t->bits - 1 : t->bits)) - 1; }
} // namespace

CtValue ConstEvaluator::intValue(__int128 raw, const Type* type, SourceSpan) {
    // Wrapped to the type's width, as a conversion does.
    CtValue v;
    v.k = CtValue::K::Int;
    unsigned bits = type && type->isInteger() ? type->bits : 64;
    bool isSigned = !type || !type->isInteger() || type->isSigned;
    unsigned __int128 mask =
        bits >= 128 ? ~static_cast<unsigned __int128>(0) : (static_cast<unsigned __int128>(1) << bits) - 1;
    unsigned __int128 u = static_cast<unsigned __int128>(raw) & mask;
    if (isSigned && bits < 128 && (u >> (bits - 1)) & 1) u |= ~mask;
    v.i = static_cast<__int128>(u);
    return v;
}

CtValue ConstEvaluator::checkedInt(__int128 raw, const Type* type, SourceSpan at) {
    if (type && type->isInteger() && (raw < minOf(type) || raw > maxOf(type)))
        fail(at, "this overflows " + quoted(type) + " (the result would be " + int128ToString(raw) + ")",
             "integer overflow is an error at compile time, as in debug builds");
    CtValue v;
    v.k = CtValue::K::Int;
    v.i = raw;
    return v;
}

CtValue ConstEvaluator::floatValue(double f, const Type* type) {
    CtValue v;
    v.k = CtValue::K::Float;
    v.f = type && type->bits == 32 ? static_cast<double>(static_cast<float>(f)) : f;
    return v;
}

void ConstEvaluator::makeUnique(CtValue& v) {
    if (v.rec && v.rec.use_count() > 1) v.rec = std::make_shared<std::vector<CtValue>>(*v.rec);
}

size_t ConstEvaluator::fieldIndex(const Symbol* structSym, const Symbol* field) {
    size_t k = 0;
    for (FieldDecl* f : cast<ClassDecl>(structSym->decl)->fields) {
        if (f->isStatic) continue;
        if (f->symbol == field) return k;
        ++k;
    }
    return k;
}

int64_t ConstEvaluator::length(const CtValue& seq) const {
    switch (seq.k) {
    case CtValue::K::List: return static_cast<int64_t>(seq.list->items.size());
    case CtValue::K::View: return seq.n;
    case CtValue::K::Str: return codePointCount(*seq.s);
    case CtValue::K::Rec: return static_cast<int64_t>(seq.rec->size());
    default: return 0;
    }
}

const CtValue& ConstEvaluator::element(const CtValue& seq, int64_t k) const {
    if (seq.k == CtValue::K::View) return seq.list->items[static_cast<size_t>(static_cast<int64_t>(seq.i) + k)];
    return seq.list->items[static_cast<size_t>(k)];
}

int64_t ConstEvaluator::indexIn(const CtValue& seq, const CtValue& index, SourceSpan at) const {
    int64_t len = length(seq);
    if (seq.k == CtValue::K::View && static_cast<int64_t>(seq.i) + seq.n > static_cast<int64_t>(seq.list->items.size()))
        fail(at, "this view no longer fits its list");
    __int128 k = index.i;
    if (k < 0) k += len;
    if (k < 0 || k >= len)
        fail(at, "index " + int128ToString(index.i) + " is out of range for length " + std::to_string(len));
    return static_cast<int64_t>(k);
}

std::vector<CtValue> ConstEvaluator::iterate(const CtValue& seq, const Type* type) {
    std::vector<CtValue> out;
    if (seq.k == CtValue::K::Str) {
        for (std::string& c : codePoints(*seq.s)) out.push_back(strValue(std::move(c)));
        return out;
    }
    (void)type;
    for (int64_t k = 0; k < length(seq); ++k) out.push_back(element(seq, k));
    return out;
}

CtValue ConstEvaluator::deepCopy(const CtValue& v) {
    switch (v.k) {
    case CtValue::K::List:
    case CtValue::K::View: {
        CtValue out;
        out.k = CtValue::K::List;
        out.list = std::make_shared<CtList>();
        for (int64_t k = 0; k < length(v); ++k) out.list->items.push_back(deepCopy(element(v, k)));
        return out;
    }
    case CtValue::K::Rec: {
        CtValue out = v;
        out.rec = std::make_shared<std::vector<CtValue>>();
        for (const CtValue& item : *v.rec) out.rec->push_back(deepCopy(item));
        return out;
    }
    case CtValue::K::Obj: {
        CtValue out = v;
        out.obj = std::make_shared<CtObject>(CtObject{v.obj->cls, {}});
        for (auto& [field, value] : v.obj->fields) out.obj->fields[field] = deepCopy(value);
        return out;
    }
    default: return v;
    }
}

bool ConstEvaluator::equal(const CtValue& a, const CtValue& b, const Type* type, SourceSpan at) {
    if (a.k == CtValue::K::None || b.k == CtValue::K::None) return a.k == b.k;
    const Type* t = type && type->is(TypeKind::Optional) ? type->elem : type;
    switch (a.k) {
    case CtValue::K::Int:
    case CtValue::K::Bool: return a.i == b.i;
    case CtValue::K::Float: return a.f == b.f;
    case CtValue::K::Str: return *a.s == *b.s;
    case CtValue::K::List:
    case CtValue::K::View: {
        if (length(a) != length(b)) return false;
        for (int64_t k = 0; k < length(a); ++k)
            if (!equal(element(a, k), element(b, k), t ? t->elem : nullptr, at)) return false;
        return true;
    }
    case CtValue::K::Rec: {
        if (a.cls && a.cls->findMember("__eq__")) return truthy(callDunder(a, t, "__eq__", {b}, at));
        for (size_t k = 0; k < a.rec->size(); ++k) {
            const Type* et = nullptr;
            if (t && t->is(TypeKind::Tuple)) et = t->elems[k];
            if (!equal((*a.rec)[k], (*b.rec)[k], et, at)) return false;
        }
        return true;
    }
    case CtValue::K::Obj:
        if (a.obj->cls->findMember("__eq__")) return truthy(callDunder(a, t, "__eq__", {b}, at));
        return a.obj == b.obj;
    default: return false;
    }
}

int ConstEvaluator::compare(const CtValue& a, const CtValue& b, const Type* type, SourceSpan at) {
    switch (a.k) {
    case CtValue::K::Int:
    case CtValue::K::Bool: return a.i < b.i ? -1 : a.i > b.i;
    case CtValue::K::Float: return a.f < b.f ? -1 : a.f > b.f;
    case CtValue::K::Str: {
        int c = a.s->compare(*b.s);
        return c < 0 ? -1 : c > 0;
    }
    case CtValue::K::Rec:
        if (!a.cls) { // a tuple: element by element
            for (size_t k = 0; k < a.rec->size(); ++k) {
                const Type* et = type && type->is(TypeKind::Tuple) ? type->elems[k] : nullptr;
                if (!equal((*a.rec)[k], (*b.rec)[k], et, at)) return compare((*a.rec)[k], (*b.rec)[k], et, at);
            }
            return 0;
        }
        [[fallthrough]];
    case CtValue::K::Obj:
        if (truthy(callDunder(a, type, "__lt__", {b}, at))) return -1;
        return equal(a, b, type, at) ? 0 : 1;
    default: fail(at, "these values can't be ordered at compile time");
    }
}

std::string ConstEvaluator::format(const CtValue& v, const Type* type, bool inside, SourceSpan at) {
    const Type* t = type && type->is(TypeKind::Optional) ? type->elem : type;
    switch (v.k) {
    case CtValue::K::None: return "none";
    case CtValue::K::Int:
        if (t && t->isInteger() && !t->isSigned) return int128ToString(static_cast<__int128>(v.i));
        return int128ToString(v.i);
    case CtValue::K::Float: return formatFloat(v.f, t && t->bits == 32);
    case CtValue::K::Bool: return v.i ? "true" : "false";
    case CtValue::K::Str: return inside ? reprString(*v.s) : *v.s;
    case CtValue::K::List:
    case CtValue::K::View: {
        std::string out = "[";
        for (int64_t k = 0; k < length(v); ++k)
            out += (k ? ", " : "") + format(element(v, k), t ? t->elem : nullptr, true, at);
        return out + "]";
    }
    case CtValue::K::Rec: {
        if (!v.cls) {
            std::string out = "(";
            for (size_t k = 0; k < v.rec->size(); ++k) {
                const Type* et = t && t->is(TypeKind::Tuple) ? t->elems[k] : nullptr;
                out += (k ? ", " : "") + format((*v.rec)[k], et, true, at);
            }
            return out + ")";
        }
        if (v.cls->findMember("__str__")) return *callDunder(v, t, "__str__", {}, at).s;
        auto* decl = cast<ClassDecl>(v.cls->decl);
        std::string out = (decl->instanceOf ? decl->instanceOf->name : decl->name) + "(";
        size_t k = 0;
        for (FieldDecl* f : decl->fields) {
            if (f->isStatic) continue;
            out += (k ? ", " : "") + f->name + "=" + format((*v.rec)[k], f->symbol->type, true, at);
            ++k;
        }
        return out + ")";
    }
    case CtValue::K::Obj:
        if (v.obj->cls->findMember("__str__")) return *callDunder(v, t, "__str__", {}, at).s;
        return "<" + v.obj->cls->name + " object>";
    default: return "";
    }
}

CtValue ConstEvaluator::fromConst(const ConstValue& c, const Type* type) {
    switch (c.kind) {
    case ConstValue::Kind::Int: {
        if (type && type->is(TypeKind::Float)) return floatValue(static_cast<double>(c.i), type);
        CtValue v;
        v.k = CtValue::K::Int;
        v.i = c.i;
        return v;
    }
    case ConstValue::Kind::Float: return floatValue(c.f, type);
    case ConstValue::Kind::Bool: return boolValue(c.b);
    case ConstValue::Kind::String: return strValue(c.s);
    case ConstValue::Kind::None: {
        CtValue v;
        v.k = CtValue::K::None;
        return v;
    }
    case ConstValue::Kind::List: {
        CtValue v;
        v.k = CtValue::K::List;
        v.list = std::make_shared<CtList>();
        for (const ConstValue& item : c.items) v.list->items.push_back(fromConst(item, type ? type->elem : nullptr));
        return v;
    }
    case ConstValue::Kind::Record: {
        const Type* t = type && type->is(TypeKind::Optional) ? type->elem : type;
        CtValue v;
        v.k = CtValue::K::Rec;
        v.rec = std::make_shared<std::vector<CtValue>>();
        std::vector<const Type*> fields = t ? tc_.recordFieldTypes(t) : std::vector<const Type*>{};
        for (size_t k = 0; k < c.items.size(); ++k)
            v.rec->push_back(fromConst(c.items[k], k < fields.size() ? fields[k] : nullptr));
        if (t && t->isStruct()) v.cls = t->decl;
        return v;
    }
    }
    return {};
}

std::optional<ConstValue> ConstEvaluator::toConst(const CtValue& v, const Type* type, SourceSpan at,
                                                  const std::string& name) {
    using K = ConstValue::Kind;
    auto refuse = [&](const std::string& what, const std::string& help) -> std::optional<ConstValue> {
        tc_.diags_.error(at, quoted(name) + " can't be a constant: it holds " + what).help(help);
        return std::nullopt;
    };
    ConstValue out;
    const Type* t = type && type->is(TypeKind::Optional) ? type->elem : type;
    switch (v.k) {
    case CtValue::K::None: out.kind = K::None; return out;
    case CtValue::K::Int:
        out.kind = K::Int;
        out.i = v.i;
        return out;
    case CtValue::K::Float:
        out.kind = K::Float;
        out.f = v.f;
        return out;
    case CtValue::K::Bool:
        out.kind = K::Bool;
        out.b = v.i != 0;
        return out;
    case CtValue::K::Str:
        out.kind = K::String;
        out.s = *v.s;
        return out;
    case CtValue::K::List:
    case CtValue::K::View:
        if (t && t->is(TypeKind::View))
            return refuse("a view", "a constant can't look into a list; make it a list with `copy(...)`");
        out.kind = K::List;
        for (int64_t k = 0; k < length(v); ++k) {
            std::optional<ConstValue> item = toConst(element(v, k), t ? t->elem : nullptr, at, name);
            if (!item) return std::nullopt;
            out.items.push_back(std::move(*item));
        }
        return out;
    case CtValue::K::Rec: {
        out.kind = K::Record;
        std::vector<const Type*> fields = t ? tc_.recordFieldTypes(t) : std::vector<const Type*>{};
        for (size_t k = 0; k < v.rec->size(); ++k) {
            std::optional<ConstValue> item = toConst((*v.rec)[k], k < fields.size() ? fields[k] : nullptr, at, name);
            if (!item) return std::nullopt;
            out.items.push_back(std::move(*item));
        }
        return out;
    }
    case CtValue::K::Obj:
        return refuse("an object of class " + quoted(v.obj->cls->name),
                      "objects can't be constants, since they can be changed; use a struct, or a `final` variable");
    default: return refuse("no value", "");
    }
}

// ============================================================================
// Statements
// ============================================================================

ConstEvaluator::Flow ConstEvaluator::execBlock(BlockStmt* block) {
    if (!block) return Flow::Normal;
    for (Stmt* s : block->stmts) {
        Flow f = exec(s);
        if (f != Flow::Normal) return f;
    }
    return Flow::Normal;
}

ConstEvaluator::Flow ConstEvaluator::exec(Stmt* stmt) {
    step(stmt->span);
    keepAlive_.clear();
    switch (stmt->kind()) {
    case NodeKind::Block: return execBlock(cast<BlockStmt>(stmt));
    case NodeKind::ExprStmt: eval(cast<ExprStmt>(stmt)->expr); return Flow::Normal;
    case NodeKind::PassStmt: return Flow::Normal;
    case NodeKind::BreakStmt: return Flow::Break;
    case NodeKind::ContinueStmt: return Flow::Continue;
    case NodeKind::AssignStmt: execAssign(cast<AssignStmt>(stmt)); return Flow::Normal;
    case NodeKind::VarDeclStmt: {
        auto* decl = cast<VarDeclStmt>(stmt);
        if (decl->storage == Storage::Const) return Flow::Normal; // read through its value
        bind(decl->symbol, eval(decl->init));
        return Flow::Normal;
    }
    case NodeKind::UnpackStmt: {
        auto* unpack = cast<UnpackStmt>(stmt);
        CtValue v = eval(unpack->value);
        for (size_t k = 0; k < unpack->targets.size(); ++k)
            if (unpack->targets[k].symbol) bind(unpack->targets[k].symbol, (*v.rec)[k]);
        return Flow::Normal;
    }
    case NodeKind::IfStmt: {
        auto* s = cast<IfStmt>(stmt);
        for (CondBlock& b : s->branches)
            if (truthy(eval(b.cond))) return execBlock(b.body);
        return execBlock(s->elseBody);
    }
    case NodeKind::WhileStmt: {
        auto* s = cast<WhileStmt>(stmt);
        while (truthy(eval(s->cond))) {
            step(s->span);
            Flow f = execBlock(s->body);
            if (f == Flow::Break) break;
            if (f == Flow::Return) return f;
        }
        return Flow::Normal;
    }
    case NodeKind::ForStmt: return execFor(cast<ForStmt>(stmt));
    case NodeKind::MatchStmt: return execMatch(cast<MatchStmt>(stmt));
    case NodeKind::ReturnStmt: {
        auto* s = cast<ReturnStmt>(stmt);
        frames_.back().ret = s->value ? eval(s->value) : CtValue{};
        return Flow::Return;
    }
    case NodeKind::AssertStmt: {
        auto* s = cast<AssertStmt>(stmt);
        if (!truthy(eval(s->cond))) {
            std::string msg = s->message ? format(eval(s->message), s->message->type, false, s->span) : "";
            fail(s->span, msg.empty() ? "an `assert` failed" : "an `assert` failed: " + msg);
        }
        return Flow::Normal;
    }
    case NodeKind::RaiseStmt: {
        auto* s = cast<RaiseStmt>(stmt);
        fail(s->span, "it raised " + quoted(s->value->type) + "; errors can't be raised at compile time");
    }
    case NodeKind::TryStmt: { // nothing can be raised at compile time, so the body just runs
        auto* s = cast<TryStmt>(stmt);
        Flow f = execBlock(s->body);
        if (f != Flow::Normal) return f;
        return execBlock(s->finallyBody);
    }
    case NodeKind::RegionStmt: return execBlock(cast<RegionStmt>(stmt)->body);
    case NodeKind::WithStmt: { // `with x:`: there's one thread at compile time, so nothing to lock
        auto* s = cast<WithStmt>(stmt);
        for (WithItem& item : s->items) eval(item.value);
        return execBlock(s->body);
    }
    default: fail(stmt->span, "this statement can't run at compile time");
    }
}

void ConstEvaluator::execAssign(AssignStmt* assign) {
    if (!assign->op) {
        CtValue v = eval(assign->value);
        if (assign->declares) {
            bind(assign->declared, std::move(v));
            return;
        }
        if (auto* name = dyn_cast<NameExpr>(assign->target)) {
            if (!lookup(name->symbol)) fail(assign->span, quoted(name->name) + " isn't a variable of this function");
            bind(name->symbol, std::move(v));
            return;
        }
        if (auto* index = dyn_cast<IndexExpr>(assign->target); index && index->base->type->isClass()) {
            CtValue base = eval(index->base);
            callDunder(base, index->base->type, "__setitem__", {eval(index->indices[0]), v}, assign->span);
            return;
        }
        place(assign->target) = std::move(v);
        return;
    }
    // `x op= v`
    const Type* type = assign->target->type;
    CtValue rhs = eval(assign->value);
    CtValue& slot = place(assign->target);
    if (type->is(TypeKind::List)) { // appends in place
        CtValue copy = rhs;
        for (int64_t k = 0; k < length(copy); ++k) slot.list->items.push_back(element(copy, k));
        return;
    }
    CtValue current = slot;
    CtValue result = evalBinary(*assign->op, current, rhs, type, type, assign->span);
    place(assign->target) = std::move(result);
}

ConstEvaluator::Flow ConstEvaluator::execFor(ForStmt* stmt) {
    Expr* iterable = stmt->iterable;
    auto runBody = [&]() -> std::optional<Flow> {
        step(stmt->span);
        Flow f = execBlock(stmt->body);
        if (f == Flow::Break) return Flow::Normal;
        if (f == Flow::Return) return f;
        return std::nullopt;
    };
    // range(...)
    if (auto* call = dyn_cast<CallExpr>(iterable)) {
        auto* name = dyn_cast<NameExpr>(call->callee);
        if (name && name->symbol && name->symbol->kind == SymbolKind::BuiltinFunction && name->name == "range") {
            std::vector<CtValue> a = evalArgs(call);
            __int128 start = 0, stop, stepBy = 1;
            if (a.size() == 1) {
                stop = a[0].i;
            } else {
                start = a[0].i;
                stop = a[1].i;
                if (a.size() == 3) stepBy = a[2].i;
            }
            if (stepBy == 0) fail(call->span, "`range` with a step of 0");
            const Type* t = stmt->bindings[0].symbol->type;
            for (__int128 k = start; stepBy > 0 ? k < stop : k > stop; k += stepBy) {
                bind(stmt->bindings[0].symbol, intValue(k, t, call->span));
                if (auto f = runBody()) return *f;
            }
            return Flow::Normal;
        }
        if (name && name->symbol && name->symbol->kind == SymbolKind::BuiltinFunction && name->name == "enumerate") {
            CtValue seq = eval(call->args[0].value);
            std::vector<CtValue> items = iterate(seq, call->args[0].value->type);
            for (size_t k = 0; k < items.size(); ++k) {
                CtValue index;
                index.k = CtValue::K::Int;
                index.i = static_cast<__int128>(k);
                if (stmt->pairAsTuple) {
                    CtValue pair;
                    pair.k = CtValue::K::Rec;
                    pair.rec = std::make_shared<std::vector<CtValue>>(std::vector<CtValue>{index, items[k]});
                    bind(stmt->bindings[0].symbol, pair);
                } else {
                    bind(stmt->bindings[0].symbol, index);
                    bind(stmt->bindings[1].symbol, items[k]);
                }
                if (auto f = runBody()) return *f;
            }
            return Flow::Normal;
        }
    }
    const Type* type = iterable->type;
    if (type->isMapOrSet()) fail(iterable->span, "maps and sets can't be used at compile time yet");
    CtValue seq = eval(iterable);
    bool byRef = !stmt->bindings.empty() && stmt->bindings[0].isRef;
    int64_t len = length(seq);
    std::vector<CtValue> items = byRef ? std::vector<CtValue>{} : iterate(seq, type);
    for (int64_t k = 0; k < (byRef ? len : static_cast<int64_t>(items.size())); ++k) {
        CtValue item = byRef ? element(seq, k) : items[static_cast<size_t>(k)];
        if (stmt->unpacks) {
            for (size_t b = 0; b < stmt->bindings.size(); ++b)
                if (stmt->bindings[b].symbol) bind(stmt->bindings[b].symbol, (*item.rec)[b]);
        } else {
            bind(stmt->bindings[0].symbol, item);
        }
        step(stmt->span);
        Flow f = execBlock(stmt->body);
        if (byRef && k < length(seq)) { // `for ref p in pts`: changes go back into the list
            CtValue& slot = seq.k == CtValue::K::View
                                ? seq.list->items[static_cast<size_t>(static_cast<int64_t>(seq.i) + k)]
                                : seq.list->items[static_cast<size_t>(k)];
            slot = *lookup(stmt->bindings[0].symbol);
        }
        if (f == Flow::Break) break;
        if (f == Flow::Return) return f;
    }
    return Flow::Normal;
}

ConstEvaluator::Flow ConstEvaluator::execMatch(MatchStmt* stmt) {
    CtValue subject = eval(stmt->subject);
    const Type* type = stmt->subject->type;
    for (MatchCase& c : stmt->cases) {
        bool hit = false;
        if (isa<WildcardPattern>(c.pattern)) {
            hit = true;
        } else if (isa<NonePattern>(c.pattern)) {
            hit = subject.k == CtValue::K::None;
        } else if (auto* name = dyn_cast<NamePattern>(c.pattern)) {
            if (name->typeSymbol) { // class values aren't made at compile time
                throw CtFail{};
            } else if (name->isConstant) {
                const ConstValue* v = tc_.constValue(name->symbol);
                if (!v) throw CtFail{};
                hit = equal(subject, fromConst(*v, name->symbol->type), type, c.pattern->span);
            } else {
                hit = subject.k != CtValue::K::None || !type->is(TypeKind::Optional);
                if (hit) bind(name->symbol, subject);
            }
        } else if (auto* lit = dyn_cast<LiteralPattern>(c.pattern)) {
            hit = equal(subject, eval(lit->value), type, c.pattern->span);
        }
        if (hit) return execBlock(c.body);
    }
    return Flow::Normal;
}

// ============================================================================
// Expressions
// ============================================================================

CtValue ConstEvaluator::eval(Expr* expr) {
    const Type* type = expr->type;
    switch (expr->kind()) {
    case NodeKind::IntLiteral: {
        std::optional<__int128> v = TypeChecker::intLiteralValue(cast<IntLiteralExpr>(expr));
        if (!v) fail(expr->span, "this number is too large");
        if (type && type->is(TypeKind::Float)) return floatValue(static_cast<double>(*v), type);
        return checkedInt(*v, type, expr->span);
    }
    case NodeKind::FloatLiteral: {
        std::string t;
        for (char c : cast<FloatLiteralExpr>(expr)->text)
            if (c != '_') t += c;
        return floatValue(std::strtod(t.c_str(), nullptr), type);
    }
    case NodeKind::BoolLiteral: return boolValue(cast<BoolLiteralExpr>(expr)->value);
    case NodeKind::StringLiteral: return strValue(cast<StringLiteralExpr>(expr)->value);
    case NodeKind::NoneLiteral: {
        CtValue v;
        v.k = CtValue::K::None;
        return v;
    }
    case NodeKind::ListLiteral: {
        CtValue v;
        v.k = CtValue::K::List;
        v.list = std::make_shared<CtList>();
        for (Expr* e : cast<ListLiteralExpr>(expr)->elements) v.list->items.push_back(eval(e));
        return v;
    }
    case NodeKind::Tuple: {
        CtValue v;
        v.k = CtValue::K::Rec;
        v.rec = std::make_shared<std::vector<CtValue>>();
        for (Expr* e : cast<TupleExpr>(expr)->elements) v.rec->push_back(eval(e));
        return v;
    }
    case NodeKind::MapLiteral:
    case NodeKind::SetLiteral: fail(expr->span, "maps and sets can't be used at compile time yet");
    case NodeKind::Name: return evalName(cast<NameExpr>(expr));
    case NodeKind::Unary: {
        auto* un = cast<UnaryExpr>(expr);
        CtValue v = eval(un->operand);
        if (un->op == UnaryOp::Not) return boolValue(!truthy(v));
        if (un->op == UnaryOp::Invert) return intValue(~v.i, type, un->span); // the type's bits
        if (v.k == CtValue::K::Float) return floatValue(-v.f, type);
        if (v.k == CtValue::K::Int) return checkedInt(-v.i, type, un->span);
        return callDunder(v, un->operand->type, "__neg__", {}, un->span);
    }
    case NodeKind::Binary: {
        auto* bin = cast<BinaryExpr>(expr);
        if (bin->op == BinaryOp::And) return boolValue(truthy(eval(bin->lhs)) && truthy(eval(bin->rhs)));
        if (bin->op == BinaryOp::Or) return boolValue(truthy(eval(bin->lhs)) || truthy(eval(bin->rhs)));
        CtValue a = eval(bin->lhs);
        CtValue b = eval(bin->rhs);
        return evalBinary(bin->op, a, b, type, bin->lhs->type, bin->span);
    }
    case NodeKind::CompareChain: {
        auto* chain = cast<CompareChainExpr>(expr);
        CtValue left = eval(chain->operands[0]);
        for (size_t k = 0; k < chain->ops.size(); ++k) {
            CtValue right = eval(chain->operands[k + 1]);
            if (!truthy(evalBinary(chain->ops[k], left, right, type, chain->operands[k]->type, chain->span)))
                return boolValue(false);
            left = right;
        }
        return boolValue(true);
    }
    case NodeKind::Conditional: {
        auto* c = cast<ConditionalExpr>(expr);
        return eval(truthy(eval(c->cond)) ? c->then : c->otherwise);
    }
    case NodeKind::Call: return evalCall(cast<CallExpr>(expr));
    case NodeKind::Index: return evalIndex(cast<IndexExpr>(expr));
    case NodeKind::Slice: return evalSlice(cast<SliceExpr>(expr));
    case NodeKind::Member: return evalMember(cast<MemberExpr>(expr));
    case NodeKind::Copy: return deepCopy(eval(cast<CopyExpr>(expr)->operand));
    case NodeKind::Try: return eval(cast<TryExpr>(expr)->operand); // nothing raises at compile time
    case NodeKind::Spawn: fail(expr->span, "threads can't be started at compile time");
    default: fail(expr->span, "this can't be computed at compile time");
    }
}

CtValue ConstEvaluator::evalName(NameExpr* name) {
    Symbol* sym = name->symbol;
    if (!sym) throw CtFail{};
    if (CtValue* v = lookup(sym)) return *v;
    if (sym->storage == Storage::Const) {
        const ConstValue* v = tc_.constValue(sym);
        if (!v) throw CtFail{}; // its own error was reported
        return fromConst(*v, sym->type);
    }
    if (sym->kind == SymbolKind::Global)
        fail(name->span,
             quoted(name->name) + " is a global that isn't `const`, so its value isn't known at compile time");
    fail(name->span, quoted(name->name) + " has no value at compile time");
}

CtValue ConstEvaluator::evalBinary(BinaryOp op, const CtValue& a, const CtValue& b, const Type* type,
                                   const Type* operandType, SourceSpan at) {
    using K = CtValue::K;
    const Type* ot = operandType && operandType->is(TypeKind::Optional) ? operandType->elem : operandType;
    switch (op) {
    case BinaryOp::Eq: return boolValue(equal(a, b, operandType, at));
    case BinaryOp::Ne: return boolValue(!equal(a, b, operandType, at));
    case BinaryOp::Lt:
    case BinaryOp::Le:
    case BinaryOp::Gt:
    case BinaryOp::Ge: {
        if (a.k == K::Obj || (a.k == K::Rec && a.cls)) return callDunder(a, ot, binaryOpDunder(op), {b}, at);
        int c = compare(a, b, ot, at);
        bool r = op == BinaryOp::Lt ? c < 0 : op == BinaryOp::Le ? c <= 0 : op == BinaryOp::Gt ? c > 0 : c >= 0;
        return boolValue(r);
    }
    case BinaryOp::In:
    case BinaryOp::NotIn: {
        bool found = false;
        if (b.k == K::Str) {
            found = b.s->find(*a.s) != std::string::npos;
        } else if (b.k == K::List || b.k == K::View) {
            const Type* bt = nullptr; // the element type comes from the operand's own
            for (int64_t k = 0; k < length(b) && !found; ++k) found = equal(a, element(b, k), bt ? bt : ot, at);
        } else {
            fail(at, "`in` on this can't be computed at compile time");
        }
        return boolValue(found == (op == BinaryOp::In));
    }
    default: break;
    }
    if (a.k == K::Obj || (a.k == K::Rec && a.cls)) return callDunder(a, ot, binaryOpDunder(op), {b}, at);
    if (a.k == K::Str && op == BinaryOp::Add) return strValue(*a.s + *b.s);
    if ((a.k == K::List || a.k == K::View) && op == BinaryOp::Add) {
        CtValue v;
        v.k = K::List;
        v.list = std::make_shared<CtList>();
        for (int64_t k = 0; k < length(a); ++k) v.list->items.push_back(element(a, k));
        for (int64_t k = 0; k < length(b); ++k) v.list->items.push_back(element(b, k));
        return v;
    }
    if (a.k == K::Float || b.k == K::Float) {
        double x = a.k == K::Float ? a.f : static_cast<double>(a.i);
        double y = b.k == K::Float ? b.f : static_cast<double>(b.i);
        switch (op) {
        case BinaryOp::Add: return floatValue(x + y, type);
        case BinaryOp::Sub: return floatValue(x - y, type);
        case BinaryOp::Mul: return floatValue(x * y, type);
        case BinaryOp::Div: return floatValue(x / y, type);
        case BinaryOp::Mod:
            if (y == 0) fail(at, "modulo by zero");
            return floatValue(std::fmod(x, y), type);
        default: fail(at, "this operator can't be computed at compile time");
        }
    }
    if (a.k == K::Int) {
        __int128 x = a.i, y = b.i, r = 0;
        switch (op) {
        case BinaryOp::Add: r = x + y; break;
        case BinaryOp::Sub: r = x - y; break;
        case BinaryOp::Mul:
            if (__builtin_mul_overflow(x, y, &r)) return checkedInt(maxOf(type) + 1, type, at);
            break;
        case BinaryOp::Div:
            if (y == 0) fail(at, "division by zero");
            r = x / y;
            break;
        case BinaryOp::Mod:
            if (y == 0) fail(at, "modulo by zero");
            r = x % y;
            break;
        case BinaryOp::Shl:
        case BinaryOp::Shr:
        case BinaryOp::LShr: {
            unsigned bits = type && type->isInteger() ? type->bits : 64;
            if (y < 0 || y >= bits)
                fail(at, "shift amount " + int128ToString(y) + " must be between 0 and " + std::to_string(bits - 1));
            if (op == BinaryOp::Shl) return intValue(x << static_cast<int>(y), type, at); // bits shifted out are lost
            if (op == BinaryOp::Shr) return intValue(x >> static_cast<int>(y), type, at);
            unsigned __int128 mask = (static_cast<unsigned __int128>(1) << bits) - 1;
            return intValue(static_cast<__int128>((static_cast<unsigned __int128>(x) & mask) >> static_cast<int>(y)),
                            type, at);
        }
        case BinaryOp::BitAnd: return intValue(x & y, type, at);
        case BinaryOp::BitOr: return intValue(x | y, type, at);
        case BinaryOp::BitXor: return intValue(x ^ y, type, at);
        default: fail(at, "this operator can't be computed at compile time");
        }
        return checkedInt(r, type, at);
    }
    fail(at, "this operator can't be computed at compile time");
}

std::vector<CtValue> ConstEvaluator::evalArgs(CallExpr* call) {
    std::vector<CtValue> out(call->args.size());
    for (size_t k : call->argOrder()) out[k] = eval(call->args[k].value); // in the order written
    return out;
}

CtValue ConstEvaluator::evalCall(CallExpr* call) {
    if (isa<SizedExpr>(call->callee)) { // int{32}(x)
        CtValue v = eval(call->args[0].value);
        const Type* t = call->type;
        if (t->is(TypeKind::Float)) return floatValue(v.k == CtValue::K::Float ? v.f : static_cast<double>(v.i), t);
        if (v.k == CtValue::K::Float) {
            if (std::isnan(v.f) || v.f >= 1.7e38 || v.f <= -1.7e38)
                fail(call->span, "this float doesn't fit an integer");
            return intValue(static_cast<__int128>(v.f), t, call->span);
        }
        return intValue(v.i, t, call->span);
    }
    if (auto* member = dyn_cast<MemberExpr>(call->callee)) return evalMethodCall(call, member);
    if (isa<IndexExpr>(call->callee)) { // list[T](): empty
        if (call->type->isMapOrSet()) fail(call->span, "maps and sets can't be used at compile time yet");
        CtValue v;
        v.k = CtValue::K::List;
        v.list = std::make_shared<CtList>();
        return v;
    }
    auto* name = cast<NameExpr>(call->callee);
    Symbol* sym = name->symbol;
    if (!sym) throw CtFail{};
    switch (sym->kind) {
    case SymbolKind::BuiltinFunction: return evalBuiltin(call, sym->name);
    case SymbolKind::BuiltinType: { // int(x), float(x), ...
        CtValue v = eval(call->args[0].value);
        const Type* t = call->type;
        if (v.k == CtValue::K::Str) {
            std::string text = *v.s;
            size_t b = text.find_first_not_of(" \t\n\r"), e = text.find_last_not_of(" \t\n\r");
            text = b == std::string::npos ? "" : text.substr(b, e - b + 1);
            char* end = nullptr;
            errno = 0;
            if (t->is(TypeKind::Float)) {
                double f = std::strtod(text.c_str(), &end);
                if (text.empty() || *end) fail(call->span, "`float(" + reprString(*v.s) + ")` raises `ValueError`");
                return floatValue(f, t);
            }
            long long n = std::strtoll(text.c_str(), &end, 10);
            if (text.empty() || *end || errno) fail(call->span, "`int(" + reprString(*v.s) + ")` raises `ValueError`");
            return checkedInt(n, t, call->span);
        }
        if (t->is(TypeKind::Float)) return floatValue(v.k == CtValue::K::Float ? v.f : static_cast<double>(v.i), t);
        if (t->is(TypeKind::Bool)) return boolValue(v.k == CtValue::K::Float ? v.f != 0 : v.i != 0);
        if (v.k == CtValue::K::Float) {
            if (std::isnan(v.f) || v.f >= 1.7e38 || v.f <= -1.7e38)
                fail(call->span, "this float doesn't fit an integer");
            return intValue(static_cast<__int128>(v.f), t, call->span);
        }
        return intValue(v.i, t, call->span);
    }
    case SymbolKind::Class:
    case SymbolKind::Struct: return construct(call, sym);
    case SymbolKind::Function: {
        auto* fn = cast<FuncDecl>(sym->decl);
        return callFunction(fn, call, evalArgs(call), nullptr, nullptr);
    }
    default: fail(call->span, "this call can't run at compile time");
    }
}

CtValue ConstEvaluator::evalBuiltin(CallExpr* call, const std::string& n) {
    auto arg = [&](size_t k) { return eval(call->args[k].value); };
    auto argType = [&](size_t k) { return call->args[k].value->type; };
    if (n == "len") {
        CtValue v = arg(0);
        if (v.k == CtValue::K::Obj || (v.k == CtValue::K::Rec && v.cls))
            return callDunder(v, argType(0), "__len__", {}, call->span);
        if (argType(0)->isMapOrSet()) fail(call->span, "maps and sets can't be used at compile time yet");
        CtValue out;
        out.k = CtValue::K::Int;
        out.i = length(v);
        return out;
    }
    if (n == "str") return strValue(format(arg(0), argType(0), false, call->span));
    if (n == "_list_set_len") { // new slots are stored into right after (the std's `append`)
        CtValue list = arg(0);
        list.list->items.resize(static_cast<size_t>(arg(1).i));
        return {};
    }
    if (n == "ord") {
        const std::string& s = *arg(0).s;
        auto lead = s.empty() ? 0u : static_cast<unsigned char>(s[0]);
        size_t width = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
        if (s.empty() || s.size() != width)
            fail(call->span,
                 "`ord` needs a string of one character, but this is " + std::to_string(s.size()) + " bytes");
        int64_t code = width == 1 ? lead : lead & (0xFF >> (width + 1));
        for (size_t k = 1; k < width; ++k) code = (code << 6) | (static_cast<unsigned char>(s[k]) & 0x3F);
        CtValue out;
        out.k = CtValue::K::Int;
        out.i = code;
        return out;
    }
    if (n == "chr") {
        int64_t c = arg(0).i;
        if (c < 0 || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000))
            fail(call->span, "`chr(" + std::to_string(c) + ")`: there's no character with that code");
        std::string s;
        if (c < 0x80) {
            s += static_cast<char>(c);
        } else if (c < 0x800) {
            s += static_cast<char>(0xC0 | (c >> 6));
            s += static_cast<char>(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            s += static_cast<char>(0xE0 | (c >> 12));
            s += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            s += static_cast<char>(0x80 | (c & 0x3F));
        } else {
            s += static_cast<char>(0xF0 | (c >> 18));
            s += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
            s += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            s += static_cast<char>(0x80 | (c & 0x3F));
        }
        return strValue(s);
    }
    if (n == "abs") {
        CtValue v = arg(0);
        if (v.k == CtValue::K::Float) return floatValue(std::fabs(v.f), call->type);
        return checkedInt(v.i < 0 ? -v.i : v.i, call->type, call->span);
    }
    if (n == "sqrt") return floatValue(std::sqrt(arg(0).f), call->type);
    if (n == "floor" || n == "ceil") {
        double f = arg(0).f;
        f = n == "floor" ? std::floor(f) : std::ceil(f);
        if (std::isnan(f) || f >= 9.3e18 || f <= -9.3e18) fail(call->span, "this float doesn't fit an `int`");
        return checkedInt(static_cast<__int128>(f), call->type, call->span);
    }
    if (n == "pow") {
        CtValue base = arg(0), exp = arg(1);
        if (base.k == CtValue::K::Float || exp.k == CtValue::K::Float) {
            double x = base.k == CtValue::K::Float ? base.f : static_cast<double>(base.i);
            double y = exp.k == CtValue::K::Float ? exp.f : static_cast<double>(exp.i);
            return floatValue(std::pow(x, y), call->type);
        }
        if (exp.i < 0) fail(call->span, "`pow` with a negative exponent");
        __int128 r = 1;
        for (__int128 k = 0; k < exp.i; ++k) {
            if (__builtin_mul_overflow(r, base.i, &r) || r > maxOf(call->type) || r < minOf(call->type))
                return checkedInt(maxOf(call->type) + 1, call->type, call->span);
            step(call->span);
        }
        return checkedInt(r, call->type, call->span);
    }
    if (n == "min" || n == "max") {
        std::vector<CtValue> values;
        const Type* t = call->type;
        if (call->args.size() == 1) {
            CtValue seq = arg(0);
            if (length(seq) == 0) fail(call->span, quoted(n) + " of an empty list");
            values = iterate(seq, argType(0));
        } else {
            values = evalArgs(call);
        }
        CtValue best = values[0];
        for (size_t k = 1; k < values.size(); ++k) {
            CtValue v = values[k];
            if (best.k == CtValue::K::Float || v.k == CtValue::K::Float) {
                if (best.k != CtValue::K::Float) best = floatValue(static_cast<double>(best.i), t);
                if (v.k != CtValue::K::Float) v = floatValue(static_cast<double>(v.i), t);
            }
            int c = compare(v, best, t, call->span);
            if (n == "min" ? c < 0 : c > 0) best = v;
        }
        return best;
    }
    if (n == "panic") fail(call->span, "it panicked: " + *arg(0).s);
    if (n == "print" || n == "input") fail(call->span, quoted(n) + " does I/O, which can't happen at compile time");
    fail(call->span, quoted(n) + " can't be called at compile time");
}

CtValue ConstEvaluator::evalMethodCall(CallExpr* call, MemberExpr* member) {
    const Type* base = member->base->type;
    // `ClassName.method(...)`: a static method.
    if (member->staticMember) {
        auto* fn = dyn_cast_or_null<FuncDecl>(member->staticMember->decl);
        if (!fn) fail(call->span, "this can't be called at compile time");
        return callFunction(fn, call, evalArgs(call), nullptr, nullptr);
    }
    // `super().m(...)`
    if (auto* inner = dyn_cast<CallExpr>(member->base)) {
        auto* name = dyn_cast<NameExpr>(inner->callee);
        if (name && name->symbol && name->symbol->kind == SymbolKind::BuiltinValue && name->name == "super") {
            Symbol* m = base->decl->findMember(member->member);
            CtValue self = frames_.back().self;
            return callFunction(cast<FuncDecl>(m->decl), call, evalArgs(call), &self, nullptr);
        }
    }
    if (base->isMapOrSet()) fail(call->span, "maps and sets can't be used at compile time yet");
    if (!base->is(TypeKind::Class) && !base->is(TypeKind::Interface))
        fail(call->span, "this method can't be called at compile time");
    CtValue self = eval(member->base);
    if (self.k == CtValue::K::None) fail(call->span, "this is `none`");
    FuncDecl* fn = call->instance;
    if (!fn) { // dispatched on what the value is, as at run time
        const Symbol* cls = self.k == CtValue::K::Obj ? self.obj->cls : self.cls;
        Symbol* m = cls ? cls->findMember(member->member) : nullptr;
        fn = m ? dyn_cast_or_null<FuncDecl>(m->decl) : nullptr;
        if (!fn) fail(call->span, quoted(member->member) + " can't be called at compile time");
    }
    return callFunction(fn, call, evalArgs(call), &self, member->base);
}

CtValue ConstEvaluator::callDunder(const CtValue& self, const Type* selfType, const char* name,
                                   std::vector<CtValue> args, SourceSpan at) {
    (void)selfType;
    const Symbol* cls = self.k == CtValue::K::Obj ? self.obj->cls : self.cls;
    Symbol* m = cls ? cls->findMember(name) : nullptr;
    auto* fn = m ? dyn_cast_or_null<FuncDecl>(m->decl) : nullptr;
    if (!fn) fail(at, std::string("this needs `") + name + "`, which can't be called at compile time");
    return callFunction(fn, nullptr, std::move(args), &self, nullptr);
}

CtValue ConstEvaluator::callFunction(FuncDecl* fn, CallExpr* call, std::vector<CtValue> args, const CtValue* self,
                                     Expr* selfPlace) {
    SourceSpan at = call ? call->span : fn->nameSpan;
    step(at);
    if (fn->isExtern || !fn->body) fail(at, quoted(fn->name) + " has no body to run at compile time");
    if (fn->isUnsafe) fail(at, quoted(fn->name) + " is `unsafe`, which can't run at compile time");
    if (!ready(fn)) throw CtFail{};
    if (++depth_ > 2000) fail(at, "calls are nested more than 2,000 deep", "is there a recursion that never ends?");
    const Signature& sig = tc_.signature(fn);

    Frame frame;
    bool selfByRef = false;
    size_t k = 0;
    for (Param& p : fn->params) {
        if (p.isSelf) {
            if (self) {
                frame.vars.emplace_back(p.symbol, *self);
                frame.self = *self;
                selfByRef = p.mode == ParamMode::Ref || fn->name == "__init__";
            }
            continue;
        }
        if (k >= args.size()) break;
        CtValue v = std::move(args[k]);
        if (k < sig.modes.size() && sig.modes[k] == ParamMode::Copy) v = deepCopy(v);
        frame.vars.emplace_back(p.symbol, std::move(v));
        ++k;
    }
    frames_.push_back(std::move(frame));
    Flow flow;
    try {
        flow = execBlock(fn->body);
    } catch (...) {
        frames_.pop_back();
        --depth_;
        throw;
    }
    Frame done = std::move(frames_.back());
    frames_.pop_back();
    --depth_;
    CtValue result = flow == Flow::Return ? done.ret : CtValue{};

    auto finalValue = [&](const Symbol* sym) -> CtValue* {
        for (auto it = done.vars.rbegin(); it != done.vars.rend(); ++it)
            if (it->first == sym) return &it->second;
        return nullptr;
    };
    // `ref` arguments, and a struct's `ref self`, go back where they came from.
    if (call) {
        size_t a = 0;
        for (Param& p : fn->params) {
            if (p.isSelf) continue;
            if (a < sig.modes.size() && sig.modes[a] == ParamMode::Ref && a < call->args.size())
                if (CtValue* v = finalValue(p.symbol)) place(call->args[a].value) = *v;
            ++a;
        }
    }
    if (selfByRef && selfPlace && self && self->k == CtValue::K::Rec) {
        for (Param& p : fn->params)
            if (p.isSelf)
                if (CtValue* v = finalValue(p.symbol)) place(selfPlace) = *v;
    }
    if (fn->name == "__init__" && self && self->k == CtValue::K::Rec) { // a struct's `__init__`: the new value
        for (Param& p : fn->params)
            if (p.isSelf)
                if (CtValue* v = finalValue(p.symbol)) return *v;
    }
    return result;
}

CtValue ConstEvaluator::construct(CallExpr* call, const Symbol* cls) {
    if (!tc_.ensureClassChecked(const_cast<Symbol*>(cls))) throw CtFail{};
    std::vector<CtValue> args = evalArgs(call);
    auto* decl = cast<ClassDecl>(cls->decl);
    Symbol* initSym = cls->findMember("__init__");
    auto* init = initSym ? dyn_cast_or_null<FuncDecl>(initSym->decl) : nullptr;
    if (cls->kind == SymbolKind::Struct) {
        CtValue v;
        v.k = CtValue::K::Rec;
        v.cls = cls;
        v.rec = std::make_shared<std::vector<CtValue>>();
        size_t k = 0;
        for (FieldDecl* f : decl->fields) {
            if (f->isStatic) continue;
            if (!init && k < args.size())
                v.rec->push_back(args[k]);
            else if (f->init)
                v.rec->push_back(eval(f->init));
            else
                v.rec->push_back(noneValue());
            ++k;
        }
        if (init) return callFunction(init, call, std::move(args), &v, nullptr);
        return v;
    }
    CtValue v;
    v.k = CtValue::K::Obj;
    v.obj = std::make_shared<CtObject>(CtObject{cls, {}});
    std::vector<const Symbol*> chain;
    for (const Symbol* s = cls; s; s = s->base) chain.push_back(s);
    for (auto it = chain.rbegin(); it != chain.rend(); ++it)
        for (FieldDecl* f : cast<ClassDecl>((*it)->decl)->fields)
            if (!f->isStatic) v.obj->fields[f->symbol] = f->init ? eval(f->init) : noneValue();
    if (init) callFunction(init, call, std::move(args), &v, nullptr);
    return v;
}

CtValue ConstEvaluator::evalIndex(IndexExpr* index) {
    CtValue base = eval(index->base);
    if (index->tupleIndex >= 0) return (*base.rec)[static_cast<size_t>(index->tupleIndex)];
    const Type* bt = index->base->type;
    if (bt->isMapOrSet()) fail(index->span, "maps and sets can't be used at compile time yet");
    CtValue i = eval(index->indices[0]);
    if (base.k == CtValue::K::Obj || (base.k == CtValue::K::Rec && base.cls))
        return callDunder(base, bt, "__getitem__", {i}, index->span);
    if (base.k == CtValue::K::Str) {
        std::vector<std::string> cps = codePoints(*base.s);
        __int128 k = i.i < 0 ? i.i + static_cast<__int128>(cps.size()) : i.i;
        if (k < 0 || k >= static_cast<__int128>(cps.size()))
            fail(index->span,
                 "index " + int128ToString(i.i) + " is out of range for length " + std::to_string(cps.size()));
        return strValue(cps[static_cast<size_t>(k)]);
    }
    return element(base, indexIn(base, i, index->span));
}

CtValue ConstEvaluator::evalSlice(SliceExpr* slice) {
    CtValue base = eval(slice->base);
    int64_t len = length(base);
    auto bound = [&](Expr* e, int64_t dflt) {
        if (!e) return dflt;
        __int128 v = eval(e).i;
        if (v < 0) v += len;
        return static_cast<int64_t>(std::clamp<__int128>(v, 0, len));
    };
    int64_t start = bound(slice->start, 0), stop = std::max(start, bound(slice->stop, len));
    if (base.k == CtValue::K::Str) {
        std::vector<std::string> cps = codePoints(*base.s);
        std::string out;
        for (int64_t k = start; k < stop; ++k) out += cps[static_cast<size_t>(k)];
        return strValue(out);
    }
    if (slice->isView) {
        CtValue v;
        v.k = CtValue::K::View;
        v.list = base.list;
        v.i = (base.k == CtValue::K::View ? static_cast<int64_t>(base.i) : 0) + start;
        v.n = stop - start;
        return v;
    }
    CtValue v;
    v.k = CtValue::K::List;
    v.list = std::make_shared<CtList>();
    for (int64_t k = start; k < stop; ++k) v.list->items.push_back(element(base, k));
    return v;
}

CtValue ConstEvaluator::evalMember(MemberExpr* member) {
    if (member->staticMember) {
        Symbol* sym = member->staticMember;
        if (sym->storage == Storage::Const) {
            const ConstValue* v = tc_.constValue(sym);
            if (!v) throw CtFail{};
            return fromConst(*v, sym->type);
        }
        fail(member->span, quoted(member->member) + " is a static field, which can change, so its value isn't known "
                                                    "at compile time");
    }
    CtValue base = eval(member->base);
    if (base.k == CtValue::K::None) fail(member->span, "this is `none`");
    if (base.k == CtValue::K::Obj) {
        Symbol* field = base.obj->cls->findMember(member->member);
        auto it = base.obj->fields.find(field);
        if (it == base.obj->fields.end()) fail(member->span, quoted(member->member) + " has no value at compile time");
        return it->second;
    }
    if (base.k == CtValue::K::Rec && base.cls) {
        Symbol* field = base.cls->findMember(member->member);
        return (*base.rec)[fieldIndex(base.cls, field)];
    }
    fail(member->span, "this field can't be read at compile time");
}

CtValue& ConstEvaluator::place(Expr* expr) {
    if (auto* name = dyn_cast<NameExpr>(expr)) {
        if (CtValue* v = lookup(name->symbol)) return *v;
        fail(expr->span, quoted(name->name) + " can't be changed at compile time");
    }
    if (auto* member = dyn_cast<MemberExpr>(expr); member && !member->staticMember) {
        if (member->base->type->isStruct()) {
            CtValue& base = place(member->base);
            makeUnique(base);
            return (*base.rec)[fieldIndex(base.cls, base.cls->findMember(member->member))];
        }
        keepAlive_.push_back(eval(member->base));
        CtValue& obj = keepAlive_.back();
        if (obj.k != CtValue::K::Obj) fail(expr->span, "this can't be changed at compile time");
        return obj.obj->fields[obj.obj->cls->findMember(member->member)];
    }
    if (auto* index = dyn_cast<IndexExpr>(expr)) {
        keepAlive_.push_back(eval(index->base));
        CtValue seq = keepAlive_.back();
        if (seq.k != CtValue::K::List && seq.k != CtValue::K::View)
            fail(expr->span, "this can't be changed at compile time");
        int64_t k = indexIn(seq, eval(index->indices[0]), expr->span);
        if (seq.k == CtValue::K::View) k += static_cast<int64_t>(seq.i);
        return seq.list->items[static_cast<size_t>(k)];
    }
    fail(expr->span, "this can't be changed at compile time");
}

// ============================================================================
// The type checker's side: evaluating constants and purity
// ============================================================================

std::vector<const Type*> TypeChecker::recordFieldTypes(const Type* type) {
    if (type->is(TypeKind::Tuple)) return type->elems;
    std::vector<const Type*> out;
    if (type->isStruct())
        for (FieldDecl* f : cast<ClassDecl>(type->decl->decl)->fields)
            if (!f->isStatic && f->symbol) out.push_back(fieldType(f->symbol));
    return out;
}

bool TypeChecker::ensureChecked(FuncDecl* fn) {
    if (!checkedBodies_.count(fn)) {
        llvm::SaveAndRestore<const Expr*> iterable(forIterable_, nullptr);
        llvm::SaveAndRestore<const Expr*> with(withItem_, nullptr);
        Symbol* owner = fn->symbol ? fn->symbol->owner : nullptr;
        if (owner && (owner->kind == SymbolKind::Class || owner->kind == SymbolKind::Struct) && owner->decl &&
            !fn->instanceOf)
            ensureClassChecked(owner);
        else
            checkFunction(fn, owner);
    }
    return !failedBodies_.count(fn);
}

bool TypeChecker::ensureClassChecked(Symbol* cls) {
    auto* decl = dyn_cast_or_null<ClassDecl>(cls->decl);
    if (!decl) return false;
    if (!checkedClasses_.count(decl)) {
        llvm::SaveAndRestore<const Expr*> iterable(forIterable_, nullptr);
        llvm::SaveAndRestore<const Expr*> with(withItem_, nullptr);
        checkClass(decl);
    }
    return !failedClasses_.count(decl);
}

namespace {

/// Call `expr` on every expression and `stmt` on every statement under `node`, in order.
void walk(Node* node, const std::function<void(Expr*)>& onExpr, const std::function<void(Stmt*)>& onStmt) {
    if (!node) return;
    std::function<void(Expr*)> visitExpr = [&](Expr* e) {
        if (!e) return;
        onExpr(e);
        forEachChild(e, visitExpr);
    };
    std::function<void(Stmt*)> visitStmt = [&](Stmt* s) {
        if (!s) return;
        onStmt(s);
        auto block = [&](BlockStmt* b) {
            if (b)
                for (Stmt* x : b->stmts) visitStmt(x);
        };
        switch (s->kind()) {
        case NodeKind::Block: block(cast<BlockStmt>(s)); break;
        case NodeKind::ExprStmt: visitExpr(cast<ExprStmt>(s)->expr); break;
        case NodeKind::AssignStmt:
            visitExpr(cast<AssignStmt>(s)->target);
            visitExpr(cast<AssignStmt>(s)->value);
            break;
        case NodeKind::VarDeclStmt: visitExpr(cast<VarDeclStmt>(s)->init); break;
        case NodeKind::UnpackStmt: visitExpr(cast<UnpackStmt>(s)->value); break;
        case NodeKind::IfStmt:
            for (CondBlock& b : cast<IfStmt>(s)->branches) {
                visitExpr(b.cond);
                block(b.body);
            }
            block(cast<IfStmt>(s)->elseBody);
            break;
        case NodeKind::WhileStmt:
            visitExpr(cast<WhileStmt>(s)->cond);
            block(cast<WhileStmt>(s)->body);
            break;
        case NodeKind::ForStmt:
            visitExpr(cast<ForStmt>(s)->iterable);
            block(cast<ForStmt>(s)->body);
            break;
        case NodeKind::ReturnStmt: visitExpr(cast<ReturnStmt>(s)->value); break;
        case NodeKind::MatchStmt:
            visitExpr(cast<MatchStmt>(s)->subject);
            for (MatchCase& c : cast<MatchStmt>(s)->cases) block(c.body);
            break;
        case NodeKind::RaiseStmt: visitExpr(cast<RaiseStmt>(s)->value); break;
        case NodeKind::TryStmt:
            block(cast<TryStmt>(s)->body);
            for (ExceptClause& c : cast<TryStmt>(s)->excepts) block(c.body);
            block(cast<TryStmt>(s)->finallyBody);
            break;
        case NodeKind::AssertStmt:
            visitExpr(cast<AssertStmt>(s)->cond);
            visitExpr(cast<AssertStmt>(s)->message);
            break;
        case NodeKind::WithStmt:
            for (WithItem& item : cast<WithStmt>(s)->items) visitExpr(item.value);
            block(cast<WithStmt>(s)->body);
            break;
        case NodeKind::RegionStmt: block(cast<RegionStmt>(s)->body); break;
        case NodeKind::UnsafeStmt: block(cast<UnsafeStmt>(s)->body); break;
        case NodeKind::DeferStmt: visitStmt(cast<DeferStmt>(s)->body); break;
        case NodeKind::DelStmt:
            for (Expr* t : cast<DelStmt>(s)->targets) visitExpr(t);
            break;
        default: break;
        }
    };
    if (auto* e = dyn_cast<Expr>(node))
        visitExpr(e);
    else if (auto* s = dyn_cast<Stmt>(node))
        visitStmt(s);
}

} // namespace

std::optional<TypeChecker::Impurity> TypeChecker::impurityIn(Node* node, const std::string& owner) {
    std::optional<Impurity> found;
    auto direct = [&](SourceSpan at, std::string what, std::string reason) {
        if (found) return;
        found = Impurity{{{owner, std::move(what), at}}, std::move(reason)};
    };
    auto viaCall = [&](SourceSpan at, FuncDecl* fn) {
        if (found || !fn) return;
        if (fn->isExtern) return direct(at, "calls " + quoted(fn->name), ", which is an `extern` function");
        if (fn->isUnsafe) return direct(at, "calls " + quoted(fn->name), ", which is `unsafe`");
        if (const std::optional<Impurity>& inner = impurityOf(fn)) {
            Impurity chain = *inner;
            chain.steps.insert(chain.steps.begin(), {owner, "calls " + quoted(fn->name), at});
            found = std::move(chain);
        }
    };
    walk(
        node,
        [&](Expr* e) {
            if (found) return;
            if (auto* call = dyn_cast<CallExpr>(e)) {
                if (auto* name = dyn_cast<NameExpr>(call->callee); name && name->symbol) {
                    Symbol* sym = name->symbol;
                    const std::string& n = sym->name;
                    if (sym->kind == SymbolKind::BuiltinFunction) {
                        if (n == "print" || n == "input")
                            direct(call->span, "calls " + quoted(n), ", which does I/O");
                        else if (n == "gc_collect")
                            direct(call->span, "calls `gc_collect`", ", which runs the cycle collector");
                        else if (n == "alloc")
                            direct(call->span, "calls " + quoted(n), ", which manages memory by hand");
                        else if (n == "perftime")
                            direct(call->span, "calls `perftime`", ", which reads the clock");
                    } else if (sym->kind == SymbolKind::Function) {
                        viaCall(call->span, dyn_cast_or_null<FuncDecl>(sym->decl));
                    } else if (sym->kind == SymbolKind::Class || sym->kind == SymbolKind::Struct) {
                        if (Symbol* init = sym->findMember("__init__"))
                            viaCall(call->span, dyn_cast_or_null<FuncDecl>(init->decl));
                    }
                } else if (auto* member = dyn_cast<MemberExpr>(call->callee)) {
                    FuncDecl* target = call->instance;
                    const Type* base = member->base->type;
                    if (!target && member->staticMember)
                        target = dyn_cast_or_null<FuncDecl>(member->staticMember->decl);
                    if (!target && base && base->is(TypeKind::Class) && base->decl)
                        if (Symbol* m = base->decl->findMember(member->member))
                            target = dyn_cast_or_null<FuncDecl>(m->decl);
                    if (base && (base->is(TypeKind::Thread) || base->is(TypeKind::Channel)))
                        direct(call->span, "uses a thread or channel", "");
                    else
                        viaCall(call->span, target);
                }
            } else if (isa<SpawnExpr>(e)) {
                direct(e->span, "starts a thread", "");
            } else if (auto* name = dyn_cast<NameExpr>(e)) {
                Symbol* sym = name->symbol;
                if (sym && sym->kind == SymbolKind::Global && sym->storage != Storage::Const)
                    direct(e->span, "uses the global " + quoted(sym->name), ", which isn't `const`");
            } else if (auto* member = dyn_cast<MemberExpr>(e)) {
                Symbol* sym = member->staticMember;
                if (sym && sym->kind == SymbolKind::Field && sym->storage != Storage::Const)
                    direct(e->span, "uses the static field " + quoted(sym->name), ", which can change");
            }
        },
        [&](Stmt* s) {
            if (found) return;
            if (isa<UnsafeStmt>(s)) direct(s->span, "has an `unsafe` block", "");
            if (isa<DelStmt>(s)) direct(s->span, "uses `del`", ", which manages memory by hand");
            if (auto* with = dyn_cast<WithStmt>(s))
                for (WithItem& item : with->items)
                    if (auto* name = dyn_cast<NameExpr>(item.value); name && name->name == "threads")
                        direct(s->span, "starts threads", "");
        });
    return found;
}

const std::optional<TypeChecker::Impurity>& TypeChecker::impurityOf(FuncDecl* fn) {
    static const std::optional<Impurity> pure;
    if (auto it = purity_.find(fn); it != purity_.end()) return it->second;
    if (!purityBusy_.insert(fn).second) return pure; // recursion: whatever else it does decides
    std::optional<Impurity> result;
    if (fn->isExtern || fn->isUnsafe)
        result = Impurity{{{fn->name, fn->isExtern ? "is an `extern` function" : "is `unsafe`", fn->nameSpan}}, ""};
    else
        result = impurityIn(fn->body, fn->name);
    purityBusy_.erase(fn);
    return purity_[fn] = std::move(result);
}

void TypeChecker::explainImpurity(DiagnosticBuilder& d, const Impurity& impurity) {
    for (size_t k = 0; k < impurity.steps.size(); ++k) {
        const ImpureStep& s = impurity.steps[k];
        std::string who = s.fn.empty() ? "it" : quoted(s.fn);
        std::string line = " (line " + std::to_string(sources_.lineColumn(s.at.file, s.at.begin).line) + ")";
        d.note(who + " " + s.what + line + (k + 1 == impurity.steps.size() ? impurity.reason : ""));
    }
}

std::optional<ConstValue> TypeChecker::computeConst(Expr* init, const Type* type, const std::string& name) {
    if (init->type && init->type->isError()) return std::nullopt;
    if (std::optional<Impurity> impurity = impurityIn(init, "")) {
        auto d = diags_.error(init->span, quoted(name) + " must be computable at compile time");
        explainImpurity(d, *impurity);
        return std::nullopt;
    }
    ConstEvaluator evaluator(*this);
    return evaluator.run(init, type, name);
}

std::optional<ConstValue> TypeChecker::defineValue(VarDeclStmt* decl, const Type* type, const std::string& text) {
    auto bad = [&](const std::string& why) -> std::optional<ConstValue> {
        diags_.error("`-D " + decl->name + "=" + text + "`: " + why)
            .note(decl->nameSpan, quoted(decl->name) + " is declared here, as " + quoted(type));
        return std::nullopt;
    };
    ConstValue v;
    if (type->isInteger()) {
        char* end = nullptr;
        errno = 0;
        __int128 n = 0;
        if (type->isSigned) {
            n = std::strtoll(text.c_str(), &end, 0);
        } else {
            if (!text.empty() && text[0] == '-') return bad("`" + text + "` isn't a valid " + quoted(type));
            n = static_cast<__int128>(std::strtoull(text.c_str(), &end, 0));
        }
        if (text.empty() || *end || errno) return bad("`" + text + "` isn't a valid " + quoted(type));
        if (n < (type->isSigned ? -(static_cast<__int128>(1) << (type->bits - 1)) : 0) ||
            n > (static_cast<__int128>(1) << (type->isSigned ? type->bits - 1 : type->bits)) - 1)
            return bad("`" + text + "` doesn't fit " + quoted(type));
        v.kind = ConstValue::Kind::Int;
        v.i = n;
        return v;
    }
    if (type->is(TypeKind::Float)) {
        char* end = nullptr;
        double f = std::strtod(text.c_str(), &end);
        if (text.empty() || *end) return bad("`" + text + "` isn't a valid " + quoted(type));
        v.kind = ConstValue::Kind::Float;
        v.f = f;
        return v;
    }
    if (type->is(TypeKind::Bool)) {
        if (text != "true" && text != "false") return bad("a `bool` must be `true` or `false`");
        v.kind = ConstValue::Kind::Bool;
        v.b = text == "true";
        return v;
    }
    if (type->is(TypeKind::String)) {
        v.kind = ConstValue::Kind::String;
        v.s = text;
        return v;
    }
    return bad("only `int`, `float`, `bool` and `string` constants can be set with `-D`, not " + quoted(type));
}

std::optional<bool> TypeChecker::constCondition(Expr* cond) {
    std::optional<ConstValue> v = evalConst(cond, false);
    if (!v || v->kind != ConstValue::Kind::Bool) return std::nullopt;
    return v->b;
}

} // namespace alder
