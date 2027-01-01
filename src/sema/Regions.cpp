#include "sema/Regions.h"

#include "sema/Symbol.h"
#include "sema/TypeChecker.h"

#include <llvm/Support/Casting.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alder {

using llvm::cast;
using llvm::dyn_cast;
using llvm::dyn_cast_or_null;
using llvm::isa;

namespace {

// ============================================================================
// What can refer to an arena
// ============================================================================

/// Whether a value of this type holds a reference to a heap object (so it could refer into an
/// arena). Numbers, bools and raw pointers don't.
class RefTypes {
public:
    explicit RefTypes(TypeChecker& checker) : checker_(checker) {}

    bool holds(const Type* t) {
        if (!t) return false;
        switch (t->kind) {
        case TypeKind::String:
        case TypeKind::List:
        case TypeKind::View:
        case TypeKind::Map:
        case TypeKind::Set:
        case TypeKind::Thread:
        case TypeKind::Channel:
        case TypeKind::Interface:
        case TypeKind::TypeParam: return true;
        case TypeKind::Optional: return holds(t->elem);
        case TypeKind::Tuple:
            for (const Type* e : t->elems)
                if (holds(e)) return true;
            return false;
        case TypeKind::Class: {
            if (!t->decl || t->decl->kind != SymbolKind::Struct) return true;
            auto it = structs_.find(t);
            if (it != structs_.end()) return it->second;
            structs_[t] = false; // a struct can't contain itself
            bool any = false;
            for (const Type* f : checker_.recordFieldTypes(t)) any = any || holds(f);
            return structs_[t] = any;
        }
        default: return false;
        }
    }

private:
    TypeChecker& checker_;
    std::unordered_map<const Type*, bool> structs_;
};

/// The variable an assignment target or receiver is rooted at: `a` in `a.b[i].c`.
Symbol* rootSymbol(Expr* e) {
    while (true) {
        if (auto* n = dyn_cast<NameExpr>(e)) return n->symbol;
        if (auto* m = dyn_cast<MemberExpr>(e)) {
            if (m->staticMember) return nullptr;
            e = m->base;
        } else if (auto* i = dyn_cast<IndexExpr>(e)) {
            e = i->base;
        } else if (auto* s = dyn_cast<SliceExpr>(e)) {
            e = s->base;
        } else {
            return nullptr;
        }
    }
}

bool isSuperCall(Expr* e) {
    auto* call = dyn_cast<CallExpr>(e);
    auto* name = call ? dyn_cast<NameExpr>(call->callee) : nullptr;
    return name && name->name == "super" && call->args.empty();
}

bool isMap(Expr* e) { return e->type && e->type->is(TypeKind::Map); }

/// `C(...)` for a class `C`: a new object.
bool isClassNew(const Expr* e) {
    auto* call = dyn_cast_or_null<CallExpr>(e);
    auto* name = call ? dyn_cast<NameExpr>(call->callee) : nullptr;
    return name && name->symbol && name->symbol->kind == SymbolKind::Class;
}

/// What a builtin does, as far as the escape check cares. This is the one place builtins are
/// described: everything written in Alder, the standard library included, is described by
/// reading its body (`Summary`).
struct BuiltinEffect {
    bool makes = false;  // its result is a new object (not part of an argument)
    bool stores = false; // keeps its arguments in the receiver (`s.add(x)`, `ch.send(x)`)
};

BuiltinEffect builtinEffect(CallExpr* c) {
    std::string name;
    bool method = false;
    if (auto* n = dyn_cast<NameExpr>(c->callee)) {
        if (n->symbol && n->symbol->kind == SymbolKind::BuiltinType) return {.makes = true}; // `int(s)`, `str`…
        name = n->name;
    } else if (auto* m = dyn_cast<MemberExpr>(c->callee)) {
        name = m->member;
        method = true;
    } else {
        return {.makes = true}; // `list[int]()`, `int{32}(x)`
    }
    static const std::unordered_map<std::string, BuiltinEffect> functions = {
        {"str", {.makes = true}},
        {"chr", {.makes = true}},
        {"input", {.makes = true}},
    };
    static const std::unordered_map<std::string, BuiltinEffect> methods = {
        // of maps, sets, channels
        {"keys", {.makes = true}},       {"values", {.makes = true}}, {"items", {.makes = true}},
        {"range", {.makes = true}},      {"union", {.makes = true}},  {"intersection", {.makes = true}},
        {"difference", {.makes = true}}, {"add", {.stores = true}},   {"send", {.stores = true}},
    };
    const auto& table = method ? methods : functions;
    auto it = table.find(name);
    return it != table.end() ? it->second : BuiltinEffect{}; // otherwise its result may be part of an argument
}

constexpr size_t kMaxParams = 60;
constexpr uint64_t kGlobal = uint64_t(1) << 63; // a global or static field, or what's in one
constexpr uint64_t kFresh = uint64_t(1) << 62;  // an object made during the call
constexpr uint64_t kSite = uint64_t(1) << 61;   // the one object whose escape is being checked (§23)

uint64_t paramBit(size_t i) { return i < kMaxParams ? uint64_t(1) << i : kGlobal; }

struct Summary {
    // For source k (parameter k, or the last entry: objects made during the call): where they
    // may be stored. `into`: inside the object passed as parameter j (bit j), or a global
    // (kGlobal). `assigned`: as the new value of the `ref` parameter j.
    std::vector<uint64_t> into;
    std::vector<uint64_t> assigned;
    // What the result may be: parameter k's object or something it holds (bit k), a new object
    // (kFresh), or a global's (kGlobal).
    uint64_t returns = 0;
    bool operator==(const Summary&) const = default;
};

/// The functions a call may run: the function, the constructor's `__init__`, or a method and
/// (for a call through a class or interface) every method of that name, which covers
/// overrides. `receiver` is the expression passed as `self`; for a constructor, `isNew`.
struct Callees {
    std::vector<FuncDecl*> fns;
    Expr* receiver = nullptr;
    bool isNew = false;
    bool known = false; // a function or method of the program (not a builtin)
};

class Program {
public:
    explicit Program(ModuleNode* module) {
        for (Node* item : module->items) {
            if (auto* fn = dyn_cast<FuncDecl>(item)) {
                if (fn->typeParams.empty() && fn->body) fns_.push_back(fn);
            } else if (auto* cls = dyn_cast<ClassDecl>(item)) {
                if (!cls->typeParams.empty()) continue; // generic: checked through its copies
                for (FuncDecl* m : cls->methods) {
                    byName_[m->name].push_back(m);
                    if (m->typeParams.empty() && m->body) fns_.push_back(m);
                }
            }
        }
        for (FuncDecl* fn : fns_) {
            size_t n = std::min(fn->params.size(), kMaxParams);
            summaries_[fn] = Summary{std::vector<uint64_t>(n + 1, 0), std::vector<uint64_t>(n + 1, 0), 0};
        }
    }

    const std::vector<FuncDecl*>& functions() const { return fns_; }

    Callees callees(CallExpr* call) const {
        Callees c;
        if (auto* name = dyn_cast<NameExpr>(call->callee)) {
            Symbol* sym = name->symbol;
            if (!sym) return c;
            if (sym->kind == SymbolKind::Function) {
                auto* fn = call->instance ? call->instance : dyn_cast_or_null<FuncDecl>(sym->decl);
                if (fn) c.fns.push_back(fn);
                c.known = true;
            } else if (sym->kind == SymbolKind::Class) {
                c.isNew = true;
                c.known = true;
                if (Symbol* init = sym->findMember("__init__"))
                    if (auto* fn = dyn_cast_or_null<FuncDecl>(init->decl)) c.fns.push_back(fn);
            } else if (sym->kind == SymbolKind::Struct) {
                c.known = true; // its fields, by value: what it's made of is the arguments
            }
            return c;
        }
        auto* member = dyn_cast<MemberExpr>(call->callee);
        if (!member) return c;
        if (member->staticMember) { // `C.make(...)`
            if (auto* fn = dyn_cast_or_null<FuncDecl>(member->staticMember->decl)) c.fns.push_back(fn);
            c.known = true;
            return c;
        }
        const Type* base = member->base->type;
        if (!base || !(base->is(TypeKind::Class) || base->is(TypeKind::Interface))) return c;
        c.receiver = member->base;
        c.known = true;
        if (call->instance) {
            c.fns.push_back(call->instance);
            return c;
        }
        if (isSuperCall(member->base)) { // `super().m()`: that very method
            if (Symbol* m = base->decl ? base->decl->findMember(member->member) : nullptr)
                if (auto* fn = dyn_cast_or_null<FuncDecl>(m->decl)) c.fns.push_back(fn);
            return c;
        }
        auto it = byName_.find(member->member);
        if (it != byName_.end()) c.fns = it->second;
        return c;
    }

    const Summary* summary(FuncDecl* fn) const {
        auto it = summaries_.find(fn);
        return it == summaries_.end() ? nullptr : &it->second;
    }
    std::unordered_map<FuncDecl*, Summary> summaries_;

private:
    std::vector<FuncDecl*> fns_;
    std::unordered_map<std::string, std::vector<FuncDecl*>> byName_;
};

/// The arguments of a call in parameter order: the receiver (if the callee has `self`), then
/// the arguments as written. A constructor's `self`, the new object, is null here.
std::vector<Expr*> argumentsFor(FuncDecl* fn, const Callees& c, CallExpr* call) {
    std::vector<Expr*> args;
    bool hasSelf = !fn->params.empty() && fn->params[0].isSelf;
    if (hasSelf) args.push_back(c.isNew ? nullptr : c.receiver);
    for (CallArg& a : call->args) args.push_back(a.value);
    return args;
}

/// Calls the walkers' statement visitor needs to make, whatever they track.
template <typename Walker>
void walkStmt(Walker& w, Stmt* s);

template <typename Walker>
void walkBlock(Walker& w, BlockStmt* b) {
    if (b)
        for (Stmt* s : b->stmts) walkStmt(w, s);
}

/// Both walkers visit statements the same way; they differ in what they track per value.
template <typename Walker>
void walkStmt(Walker& w, Stmt* s) {
    if (!s) return;
    switch (s->kind()) {
    case NodeKind::Block: return walkBlock(w, cast<BlockStmt>(s));
    case NodeKind::ExprStmt: w.eval(cast<ExprStmt>(s)->expr); return;
    case NodeKind::AssignStmt: {
        auto* a = cast<AssignStmt>(s);
        auto v = w.eval(a->value);
        if (a->op && w.holds(a->target->type)) v = w.combine(v, w.fresh(), w.eval(a->target)); // `s += t`: new
        if (a->declares && a->declared) {
            w.declare(a->declared, v);
            return;
        }
        w.indices(a->target);
        w.assign(a->target, a->value, v, a->span);
        return;
    }
    case NodeKind::VarDeclStmt: {
        auto* d = cast<VarDeclStmt>(s);
        w.declare(d->symbol, w.eval(d->init));
        return;
    }
    case NodeKind::UnpackStmt: {
        auto* u = cast<UnpackStmt>(s);
        auto v = w.eval(u->value);
        for (UnpackTarget& t : u->targets) {
            if (!t.symbol) continue;
            if (t.declares) {
                w.declare(t.symbol, v);
            } else {
                NameExpr target(t.nameSpan, t.name);
                target.symbol = t.symbol;
                w.assign(&target, u->value, v, u->span);
            }
        }
        return;
    }
    case NodeKind::IfStmt: {
        auto* i = cast<IfStmt>(s);
        for (CondBlock& b : i->branches) {
            w.eval(b.cond);
            walkBlock(w, b.body);
        }
        walkBlock(w, i->elseBody);
        return;
    }
    case NodeKind::WhileStmt: {
        auto* wh = cast<WhileStmt>(s);
        w.eval(wh->cond);
        walkBlock(w, wh->body);
        return;
    }
    case NodeKind::ForStmt: {
        auto* f = cast<ForStmt>(s);
        auto v = w.element(f->iterable);
        for (ForBinding& b : f->bindings) {
            if (!b.symbol) continue;
            w.declare(b.symbol, v);
            if (b.isRef) w.refBinding(b.symbol, f->iterable);
        }
        walkBlock(w, f->body);
        return;
    }
    case NodeKind::ReturnStmt: w.ret(cast<ReturnStmt>(s)); return;
    case NodeKind::MatchStmt: {
        auto* m = cast<MatchStmt>(s);
        auto v = w.eval(m->subject);
        for (MatchCase& c : m->cases) {
            if (auto* p = dyn_cast<NamePattern>(c.pattern); p && p->symbol && !p->isConstant) w.declare(p->symbol, v);
            walkBlock(w, c.body);
        }
        return;
    }
    case NodeKind::RaiseStmt: w.raise(cast<RaiseStmt>(s)); return;
    case NodeKind::TryStmt: {
        auto* t = cast<TryStmt>(s);
        w.handles(t);
        walkBlock(w, t->body);
        for (ExceptClause& e : t->excepts) {
            if (e.symbol) w.declare(e.symbol, w.fresh());
            walkBlock(w, e.body);
        }
        walkBlock(w, t->finallyBody);
        return;
    }
    case NodeKind::AssertStmt: {
        auto* a = cast<AssertStmt>(s);
        w.eval(a->cond);
        w.eval(a->message);
        return;
    }
    case NodeKind::WithStmt: {
        auto* wi = cast<WithStmt>(s);
        for (WithItem& item : wi->items) {
            auto v = w.eval(item.value);
            if (item.symbol) w.declare(item.symbol, v);
        }
        walkBlock(w, wi->body);
        return;
    }
    case NodeKind::RegionStmt: return w.region(cast<RegionStmt>(s));
    case NodeKind::UnsafeStmt: return walkBlock(w, cast<UnsafeStmt>(s)->body);
    case NodeKind::DeferStmt: return walkStmt(w, cast<DeferStmt>(s)->body);
    case NodeKind::DelStmt:
        for (Expr* t : cast<DelStmt>(s)->targets) w.eval(t);
        return;
    default: return;
    }
}

// ----------------------------------------------------------------------------
// Working out one function's summary
// ----------------------------------------------------------------------------

/// What a value may be (`alias`: a parameter's object or something it holds, a global's, or
/// new) and everything it may refer to (`reach`, a superset). Flow-insensitive: a variable's
/// sets are everything ever assigned to it.
struct Origin {
    uint64_t alias = 0;
    uint64_t reach = 0;
};

class SummaryWalker {
public:
    SummaryWalker(Program& program, RefTypes& refs, FuncDecl* fn) : program_(program), refs_(refs), fn_(fn) {
        size_t n = std::min(fn->params.size(), kMaxParams);
        out_ = Summary{std::vector<uint64_t>(n + 1, 0), std::vector<uint64_t>(n + 1, 0), 0};
        for (size_t i = 0; i < n; ++i) {
            const Param& p = fn->params[i];
            if (!p.symbol) continue;
            params_[p.symbol] = i;
            // A `copy` parameter is a copy the caller made in normal memory, not its object.
            if (p.mode != ParamMode::Copy) vars_[p.symbol] = {paramBit(i), paramBit(i)};
            if (p.isSelf) self_ = p.symbol;
        }
    }

    /// For one object: made by `site` (a constructor call or a new list) into the local `var`.
    /// `run` then also works out whether the object may outlive `var`'s block (`escaped`):
    /// whether it (as opposed to what it holds) may end up anywhere but `var` and the call's own
    /// temporaries.
    SummaryWalker(Program& program, RefTypes& refs, FuncDecl* fn, const Expr* site, const Symbol* var)
        : SummaryWalker(program, refs, fn) {
        site_ = site;
        siteVar_ = var;
    }
    bool escaped() const { return escaped_; }

    Summary run() {
        for (int round = 0; round < 8; ++round) { // variables' sets grow; go again until they stop
            changed_ = false;
            walkStmt(*this, fn_->body);
            if (!changed_) break;
        }
        return out_;
    }

    // ---- what walkStmt calls ----
    bool holds(const Type* t) { return refs_.holds(t); }
    Origin fresh() const { return {kFresh, kFresh}; }
    Origin combine(Origin a, Origin b, Origin c) const {
        return {a.alias | b.alias | c.alias, a.reach | b.reach | c.reach};
    }

    void declare(const Symbol* sym, Origin v) {
        if (sym) grow(sym, v.alias, v.reach);
    }
    void refBinding(const Symbol* sym, Expr* iterable) { refBindings_[sym] = iterable; }
    void region(RegionStmt* r) { walkBlock(*this, r->body); }
    void raise(RaiseStmt* r) { // copied out if it leaves a region
        if (eval(r->value).reach & kSite) escaped_ = true;
    }
    void handles(TryStmt*) {}
    void ret(ReturnStmt* r) {
        Origin v = eval(r->value);
        out_.returns |= v.reach; // the result, or anything it holds, may be any of these
        if (v.reach & kSite) escaped_ = true;
    }
    void indices(Expr* target) {
        if (auto* i = dyn_cast<IndexExpr>(target)) {
            for (Expr* x : i->indices) eval(x);
            indices(i->base);
        } else if (auto* m = dyn_cast<MemberExpr>(target)) {
            indices(m->base);
        }
    }

    /// A `for` loop's variable: an element of the iterable.
    Origin element(Expr* iterable) {
        Origin v = eval(iterable);
        return {v.reach & ~kSite, v.reach & ~kSite}; // nothing holds the checked object (that's an escape)
    }

    void assign(Expr* target, Expr*, Origin v, SourceSpan) {
        if (auto* n = dyn_cast<NameExpr>(target)) {
            Symbol* sym = n->symbol;
            if (!sym) return;
            if (site_ && sym == siteVar_) escaped_ = true; // replaced: its block holds more than one
            if (sym->kind == SymbolKind::Global) {
                store(v.reach, kGlobal, false);
            } else if (auto it = refBindings_.find(sym); it != refBindings_.end()) {
                storeInto(it->second, v.reach); // an element of the list being looped over
            } else if (auto p = params_.find(sym); p != params_.end()) {
                if (fn_->params[p->second].mode == ParamMode::Ref) store(v.reach, paramBit(p->second), true);
                grow(sym, v.alias, v.reach);
            } else {
                grow(sym, v.alias, v.reach);
            }
            return;
        }
        if (auto* m = dyn_cast<MemberExpr>(target)) {
            if (m->staticMember)
                store(v.reach, kGlobal, false);
            else
                storeInto(m->base, v.reach);
            return;
        }
        if (auto* i = dyn_cast<IndexExpr>(target)) {
            if (i->base->type && i->base->type->is(TypeKind::Ptr)) { // raw memory: anything may read it
                store(v.reach, kGlobal, false);
                return;
            }
            storeInto(i->base, v.reach);
            if (isMap(i->base) && !i->indices.empty()) storeInto(i->base, eval(i->indices[0]).reach); // the key
        }
    }

    Origin eval(Expr* e) {
        if (!e) return {};
        if (site_)
            if (auto* spawn = dyn_cast<SpawnExpr>(e)) { // the new thread keeps what it's given
                auto* m = dyn_cast<MemberExpr>(spawn->call->callee);
                if (m && !m->staticMember && (eval(m->base).reach & kSite)) escaped_ = true;
                for (CallArg& a : spawn->call->args)
                    if (eval(a.value).reach & kSite) escaped_ = true;
            }
        if (!refs_.holds(e->type)) {
            visit(e);
            return {};
        }
        if (e == site_ && !isClassNew(e)) { // a new list: holds its elements
            Origin o{kSite, kSite};
            forEachChild(e, [&](Expr* c) { o.reach |= eval(c).reach; });
            return o;
        }
        switch (e->kind()) {
        case NodeKind::Name: {
            Symbol* sym = cast<NameExpr>(e)->symbol;
            if (!sym) return {};
            if (sym->kind == SymbolKind::Global) return {kGlobal, kGlobal};
            auto it = vars_.find(sym);
            return it == vars_.end() ? Origin{} : it->second;
        }
        case NodeKind::Member: {
            auto* m = cast<MemberExpr>(e);
            if (m->staticMember) return {kGlobal, kGlobal};
            Origin b = eval(m->base);
            return {b.reach & ~kSite, b.reach & ~kSite}; // something the base holds
        }
        case NodeKind::Index: {
            auto* i = cast<IndexExpr>(e);
            for (Expr* x : i->indices) eval(x);
            Origin b = eval(i->base);
            return {b.reach & ~kSite, b.reach & ~kSite};
        }
        case NodeKind::Slice: {
            auto* s = cast<SliceExpr>(e);
            eval(s->start);
            eval(s->stop);
            Origin b = eval(s->base);
            if (s->base->type && s->base->type->is(TypeKind::String)) return {kFresh, kFresh};
            if (e->type->is(TypeKind::View)) return {b.alias, b.reach}; // the list itself, lent
            return {kFresh, kFresh | (b.reach & ~kSite)};               // a new list of the same elements
        }
        case NodeKind::Call: return call(cast<CallExpr>(e));
        case NodeKind::Copy: // `copy(x)` of an object nothing else refers to is that object
            if (eval(cast<CopyExpr>(e)->operand).reach & kSite) escaped_ = true;
            return {kFresh, kFresh};
        case NodeKind::Try: return eval(cast<TryExpr>(e)->operand);
        case NodeKind::Conditional: { // either side
            auto* c = cast<ConditionalExpr>(e);
            eval(c->cond);
            return combine(eval(c->then), eval(c->otherwise), {});
        }
        case NodeKind::StringLiteral:
        case NodeKind::NoneLiteral: return {}; // in the binary; nothing
        case NodeKind::Tuple: {                // a value: what it holds is its elements
            Origin o;
            for (Expr* x : cast<TupleExpr>(e)->elements) {
                Origin v = eval(x);
                o.alias |= v.alias;
                o.reach |= v.reach;
            }
            return o;
        }
        default: {
            Origin o{kFresh, kFresh}; // a literal, `+`, a conversion: a new object, maybe holding these
            forEachChild(e, [&](Expr* c) { o.reach |= eval(c).reach; });
            return o;
        }
        }
    }

private:
    Program& program_;
    RefTypes& refs_;
    FuncDecl* fn_;
    Symbol* self_ = nullptr;
    const Expr* site_ = nullptr;
    const Symbol* siteVar_ = nullptr;
    bool escaped_ = false;
    Summary out_;
    std::unordered_map<const Symbol*, size_t> params_;
    std::unordered_map<const Symbol*, Origin> vars_;
    std::unordered_map<const Symbol*, Expr*> refBindings_; // `for ref p in xs`: p's iterable
    bool changed_ = false;

    void grow(const Symbol* sym, uint64_t alias, uint64_t reach) {
        if (sym != siteVar_ && ((alias | reach) & kSite)) escaped_ = true; // another name for it
        Origin& o = vars_[sym];
        Origin before = o;
        o.alias |= alias;
        o.reach |= reach | alias;
        if (o.alias != before.alias || o.reach != before.reach) changed_ = true;
    }

    void visit(Expr* e) {
        if (auto* c = dyn_cast<CallExpr>(e)) {
            call(c);
            return;
        }
        forEachChild(e, [&](Expr* c) { eval(c); });
    }

    /// Values from `sources` stored where `targets` says.
    void store(uint64_t sources, uint64_t targets, bool assigned) {
        if (sources & kSite) escaped_ = true;
        if (!targets) return;
        std::vector<uint64_t>& to = assigned ? out_.assigned : out_.into;
        for (size_t k = 0; k + 1 < to.size(); ++k)
            if (sources & paramBit(k)) to[k] |= targets;
        if (sources & kFresh) to.back() |= targets;
    }

    /// Storing into the object `object` is: into each parameter object or global it may be.
    void storeInto(Expr* object, uint64_t sources) {
        if (sources & kSite) escaped_ = true;
        if (!sources) return;
        if (auto* m = dyn_cast<MemberExpr>(object); m && m->staticMember) {
            store(sources, kGlobal, false);
            return;
        }
        Origin o = eval(object);
        store(sources, o.alias & ~kFresh, false);
        // What it now holds goes wherever it goes: `parts.append(x); return parts`.
        if (Symbol* root = rootSymbol(object); root && !params_.count(root) && root->kind != SymbolKind::Global)
            grow(root, 0, sources);
    }

    Origin call(CallExpr* c) {
        if (isSuperCall(c)) return self_ ? vars_[self_] : Origin{};
        Callees callees = program_.callees(c);
        auto* member = dyn_cast<MemberExpr>(c->callee);
        Origin receiver;
        if (member && !member->staticMember) receiver = eval(member->base);
        std::vector<Origin> written;
        for (CallArg& a : c->args) written.push_back(eval(a.value));
        if (!callees.known) { // a builtin, as its entry in the table says
            BuiltinEffect effect = builtinEffect(c);
            uint64_t args = 0;
            for (const Origin& a : written) args |= a.reach;
            // Given a raw pointer (`atomic.store(p, x)`), it may write the others through it.
            for (CallArg& a : c->args)
                if (a.value->type && a.value->type->is(TypeKind::Ptr)) store(args, kGlobal, false);
            if (effect.stores && member) {
                storeInto(member->base, args);
                return {};
            }
            uint64_t given = args | receiver.reach;
            // Something new, maybe holding what it's given; or, unless it always makes one, part of an argument.
            Origin o{kFresh, kFresh | given};
            if (!effect.makes) o.alias |= given;
            return o;
        }
        if (callees.known && callees.receiver && callees.fns.empty()) {
            // A method with no summary to go by (a generic class's, say): it may keep anything.
            if (receiver.reach & kSite) escaped_ = true;
            for (const Origin& a : written)
                if (a.reach & kSite) escaped_ = true;
        }
        Origin result;
        bool isSite = c == site_;
        if (callees.isNew) result = isSite ? Origin{kSite, kSite} : Origin{kFresh, kFresh};
        if (callees.fns.empty() && !callees.isNew) { // a struct: made of its arguments
            result = {kFresh, kFresh};
            for (const Origin& a : written) result.reach |= a.reach;
        }
        for (FuncDecl* fn : callees.fns) {
            const Summary* s = program_.summary(fn);
            std::vector<Expr*> args = argumentsFor(fn, callees, c);
            size_t n = s ? s->into.size() - 1 : 0;
            auto originOf = [&](size_t k) -> Origin {
                if (k >= args.size()) return {};
                if (!args[k])
                    return isSite ? Origin{kSite, kSite} : Origin{kFresh, kFresh}; // a constructor's new object
                return eval(args[k]);
            };
            for (size_t k = 0; k < args.size() && k < fn->params.size(); ++k) {
                // A `copy` parameter may be given the object itself (when nothing else refers
                // to it), and then keep it; a function with no body may keep anything.
                if ((!s || fn->params[k].mode == ParamMode::Copy) && (originOf(k).reach & kSite)) escaped_ = true;
            }
            // `__init__` keeping `self` in something it holds (or in itself).
            if (isSite && s && !args.empty() && !args[0] && ((s->into[0] & paramBit(0)) || s->assigned[0]))
                escaped_ = true;
            if (!s) { // not analysed (no body): it may return or keep anything
                result.alias |= kFresh;
                for (size_t k = 0; k < args.size(); ++k) result.alias |= originOf(k).reach;
                result.reach |= result.alias;
                continue;
            }
            for (size_t k = 0; k <= n; ++k) {
                uint64_t source = k == n ? kFresh : originOf(k).reach;
                if (!source) continue;
                if (s->into[k] & kGlobal) store(source, kGlobal, false);
                for (size_t j = 0; j < args.size() && j < n; ++j) {
                    if (!args[j]) continue;
                    if (s->into[k] & paramBit(j)) storeInto(args[j], source);
                    if (s->assigned[k] & paramBit(j)) assign(args[j], nullptr, {source, source}, {});
                }
            }
            if (callees.isNew) continue; // `__init__` returns nothing; the result is the new object
            if (s->returns & kFresh) result.alias |= kFresh;
            if (s->returns & kGlobal) result.alias |= kGlobal;
            for (size_t k = 0; k < n && k < args.size(); ++k)
                if (s->returns & paramBit(k)) result.alias |= originOf(k).reach;
            result.reach |= result.alias;
        }
        if (callees.isNew) // the new object holds what `__init__` stored in `self`
            for (const Origin& a : written) result.reach |= a.reach;
        return result;
    }
};

// ============================================================================
// Checking `region:` blocks
// ============================================================================

/// Levels: 0 is normal memory; k is the arena of the kth `region:` around (from the function
/// body in). For a value: `object` is the shallowest arena the object itself may be in (what
/// storing into it risks), `deepest` the deepest arena it or anything it holds may be in (what
/// storing it somewhere risks), and `contents` the shallowest arena of what it holds (what an
/// element or field of it may be). A variable's are those of everything assigned to it.
constexpr int kNothing = 1 << 20; // holds nothing yet

struct Level {
    int object = 0;
    int deepest = 0;
    int contents = kNothing;
};

class RegionChecker {
public:
    RegionChecker(Program& program, RefTypes& refs, const SourceManager& sources, DiagnosticEngine& diags, FuncDecl* fn)
        : program_(program), refs_(refs), sources_(sources), diags_(diags), fn_(fn) {}

    void run() {
        if (!hasRegion(fn_->body)) return;
        for (int round = 0; round < 8; ++round) { // variables' levels first
            changed_ = false;
            walkStmt(*this, fn_->body);
            if (!changed_) break;
        }
        report_ = true;
        walkStmt(*this, fn_->body);
    }

    // ---- what walkStmt calls ----
    bool holds(const Type* t) { return refs_.holds(t); }
    Level fresh() const { return {depth(), depth(), kNothing}; }
    Level combine(Level a, Level b, Level c) const {
        return {std::min({a.object, b.object, c.object}), std::max({a.deepest, b.deepest, c.deepest}),
                std::min({a.contents, b.contents, c.contents})};
    }

    void declare(const Symbol* sym, Level v) {
        if (!sym) return;
        if (!home_.count(sym)) home_[sym] = depth();
        merge(sym, v);
    }
    void refBinding(const Symbol* sym, Expr* iterable) { refBindings_[sym] = iterable; }
    void region(RegionStmt* r) {
        regions_.push_back(r);
        walkBlock(*this, r->body);
        regions_.pop_back();
    }
    void raise(RaiseStmt* r) { eval(r->value); } // copied out if it leaves a region
    void handles(TryStmt*) {}
    void ret(ReturnStmt* r) {
        Level v = eval(r->value);
        if (v.deepest > 0) escape(r->value, v.deepest, r->span, "returned");
    }
    void indices(Expr* target) {
        if (auto* i = dyn_cast<IndexExpr>(target)) {
            for (Expr* x : i->indices) eval(x);
            indices(i->base);
        } else if (auto* m = dyn_cast<MemberExpr>(target)) {
            indices(m->base);
        }
    }

    /// A `for` loop's variable: an element of the iterable.
    Level element(Expr* iterable) {
        Level v = eval(iterable);
        int object = v.contents == kNothing ? v.object : v.contents;
        return {object, v.deepest, object};
    }

    void assign(Expr* target, Expr* value, Level v, SourceSpan at) {
        if (auto* n = dyn_cast<NameExpr>(target)) {
            Symbol* sym = n->symbol;
            if (!sym) return;
            if (auto it = refBindings_.find(sym); it != refBindings_.end()) {
                storeInto(it->second, value, v, at);
                return;
            }
            int home = homeOf(sym);
            if (v.deepest > home) {
                std::string where = sym->kind == SymbolKind::Global  ? "a global"
                                    : sym->kind == SymbolKind::Param ? "a parameter"
                                                                     : "declared outside it";
                escape(value, v.deepest, at, "assigned to `" + sym->name + "`, " + where);
                v.deepest = home;
            }
            merge(sym, v);
            return;
        }
        if (auto* m = dyn_cast<MemberExpr>(target)) {
            if (m->staticMember) {
                if (v.deepest > 0) escape(value, v.deepest, at, "stored in a static field");
                return;
            }
            storeInto(m->base, value, v, at);
            return;
        }
        if (auto* i = dyn_cast<IndexExpr>(target)) {
            storeInto(i->base, value, v, at);
            if (isMap(i->base) && !i->indices.empty()) { // the key is stored too
                Expr* key = i->indices[0];
                storeInto(i->base, key, eval(key), key->span);
            }
        }
    }

    Level eval(Expr* e) {
        if (!e) return {};
        if (!refs_.holds(e->type)) {
            visit(e);
            return {};
        }
        switch (e->kind()) {
        case NodeKind::Name: {
            Symbol* sym = cast<NameExpr>(e)->symbol;
            if (!sym) return {};
            auto it = vars_.find(sym);
            if (it != vars_.end()) return it->second;
            return {0, 0, 0}; // a parameter or global: made outside, holding things made outside
        }
        case NodeKind::Member: {
            auto* m = cast<MemberExpr>(e);
            if (m->staticMember) return {0, 0, 0};
            return part(eval(m->base));
        }
        case NodeKind::Index: {
            auto* i = cast<IndexExpr>(e);
            for (Expr* x : i->indices) eval(x);
            return part(eval(i->base));
        }
        case NodeKind::Slice: {
            auto* s = cast<SliceExpr>(e);
            eval(s->start);
            eval(s->stop);
            Level b = eval(s->base);
            if (s->isView) return b; // a window on the same list
            if (s->base->type && s->base->type->is(TypeKind::String)) return fresh();
            return {depth(), std::max(depth(), b.deepest), b.contents}; // a new list of the same elements
        }
        case NodeKind::Call: return call(cast<CallExpr>(e));
        case NodeKind::Copy: eval(cast<CopyExpr>(e)->operand); return {0, 0, 0}; // made in normal memory
        case NodeKind::Try: return eval(cast<TryExpr>(e)->operand);
        case NodeKind::Conditional: { // either side
            auto* c = cast<ConditionalExpr>(e);
            eval(c->cond);
            return combine(eval(c->then), eval(c->otherwise), {kNothing, 0, kNothing});
        }
        case NodeKind::StringLiteral:
        case NodeKind::NoneLiteral: return {0, 0, kNothing}; // in the binary; nothing
        case NodeKind::Tuple: {                              // a value: it is its elements
            Level l{kNothing, 0, kNothing};
            for (Expr* x : cast<TupleExpr>(e)->elements) {
                Level v = eval(x);
                if (!refs_.holds(x->type)) continue;
                l.object = std::min(l.object, v.object);
                l.deepest = std::max(l.deepest, v.deepest);
                l.contents = std::min(l.contents, v.object);
            }
            if (l.object == kNothing) l.object = 0;
            return l;
        }
        case NodeKind::Spawn: { // the thread may outlive the region: only `copy` arguments may be in it
            CallExpr* c = cast<SpawnExpr>(e)->call;
            Callees callees = program_.callees(c);
            std::vector<const Param*> params;
            if (!callees.fns.empty())
                for (const Param& p : callees.fns[0]->params)
                    if (!p.isSelf) params.push_back(&p);
            if (auto* m = dyn_cast<MemberExpr>(c->callee); m && !m->staticMember) {
                Level r = eval(m->base);
                if (r.deepest > 0 && holds(m->base->type))
                    escape(m->base, r.deepest, m->base->span, "used by a spawned thread");
            }
            for (size_t k = 0; k < c->args.size(); ++k) {
                Expr* arg = c->args[k].value;
                Level l = eval(arg);
                bool copied = k < params.size() && params[k]->mode == ParamMode::Copy;
                if (!copied && l.deepest > 0 && holds(arg->type))
                    escape(arg, l.deepest, arg->span, "passed to a spawned thread");
            }
            return fresh();
        }
        default: {
            Level l = fresh(); // a literal, `+`, a conversion: something new holding these
            forEachChild(e, [&](Expr* c) {
                Level x = eval(c);
                l.deepest = std::max(l.deepest, x.deepest);
                if (refs_.holds(c->type)) l.contents = std::min(l.contents, x.object);
            });
            return l;
        }
        }
    }

private:
    Program& program_;
    RefTypes& refs_;
    const SourceManager& sources_;
    DiagnosticEngine& diags_;
    FuncDecl* fn_;
    bool report_ = false;
    bool changed_ = false;
    std::vector<RegionStmt*> regions_;            // around the current statement
    std::unordered_map<const Symbol*, int> home_; // the level a variable belongs to
    std::unordered_map<const Symbol*, Level> vars_;
    std::unordered_map<const Symbol*, Expr*> refBindings_;
    std::unordered_map<const void*, bool> reported_;

    int depth() const { return static_cast<int>(regions_.size()); }

    /// The level a variable belongs to: parameters and globals are outside every region.
    int homeOf(const Symbol* sym) const {
        auto it = home_.find(sym);
        return it == home_.end() ? 0 : it->second;
    }

    void merge(const Symbol* sym, Level v) {
        auto it = vars_.find(sym);
        if (it == vars_.end()) {
            vars_[sym] = v;
            changed_ = true;
            return;
        }
        Level& l = it->second;
        Level before = l;
        l.object = std::min(l.object, v.object);
        l.deepest = std::max(l.deepest, v.deepest);
        l.contents = std::min(l.contents, v.contents);
        if (l.object != before.object || l.deepest != before.deepest || l.contents != before.contents) changed_ = true;
    }

    /// An element or field of a value at level `b`.
    static Level part(Level b) {
        int object = b.contents == kNothing ? b.object : b.contents;
        return {object, b.deepest, object};
    }

    static bool hasRegion(Stmt* s) {
        bool found = false;
        std::function<void(Stmt*)> walk = [&](Stmt* st) {
            if (!st || found) return;
            if (isa<RegionStmt>(st)) {
                found = true;
                return;
            }
            if (auto* b = dyn_cast<BlockStmt>(st)) {
                for (Stmt* x : b->stmts) walk(x);
            } else if (auto* i = dyn_cast<IfStmt>(st)) {
                for (CondBlock& c : i->branches) walk(c.body);
                walk(i->elseBody);
            } else if (auto* w = dyn_cast<WhileStmt>(st)) {
                walk(w->body);
            } else if (auto* f = dyn_cast<ForStmt>(st)) {
                walk(f->body);
            } else if (auto* m = dyn_cast<MatchStmt>(st)) {
                for (MatchCase& c : m->cases) walk(c.body);
            } else if (auto* t = dyn_cast<TryStmt>(st)) {
                walk(t->body);
                for (ExceptClause& e : t->excepts) walk(e.body);
                walk(t->finallyBody);
            } else if (auto* w2 = dyn_cast<WithStmt>(st)) {
                walk(w2->body);
            } else if (auto* u = dyn_cast<UnsafeStmt>(st)) {
                walk(u->body);
            }
        };
        walk(s);
        return found;
    }

    std::string text(Expr* e) const { return std::string(sources_.text(e->span)); }

    void escape(Expr* value, int level, SourceSpan at, const std::string& where) {
        if (!report_ || !value || reported_[value] || regions_.empty()) return;
        reported_[value] = true;
        RegionStmt* region = regions_[std::min<size_t>(std::max(level, 1), regions_.size()) - 1];
        diags_.error(at, "`" + text(value) + "` may be made in this `region:`, so it can't be " + where)
            .note(region->span, "everything made in the region is freed when it ends")
            .help("use a copy, made in normal memory: `copy(" + text(value) + ")`; or make it before the region");
    }

    void storeInto(Expr* object, Expr* value, Level v, SourceSpan at) {
        if (auto* m = dyn_cast<MemberExpr>(object); m && m->staticMember) {
            if (v.deepest > 0) escape(value, v.deepest, at, "stored in a static field");
            return;
        }
        Level o = eval(object);
        if (v.deepest > o.object) {
            escape(value, v.deepest, at, "stored in `" + text(object) + "`, which may have been made outside it");
            return;
        }
        // The variable it's in now holds this too: `parts.append(w)`, then `parts[0]`.
        if (Symbol* root = rootSymbol(object); root && vars_.count(root)) {
            Level& l = vars_[root];
            int contents = std::min(l.contents, v.object);
            int deepest = std::max(l.deepest, v.deepest);
            if (contents != l.contents || deepest != l.deepest) changed_ = true;
            l.contents = contents;
            l.deepest = deepest;
        }
    }

    void visit(Expr* e) {
        if (auto* c = dyn_cast<CallExpr>(e)) {
            call(c);
            return;
        }
        forEachChild(e, [&](Expr* c) { eval(c); });
    }

    Level call(CallExpr* c) {
        Callees callees = program_.callees(c);
        if (auto* m = dyn_cast<MemberExpr>(c->callee); m && !callees.known && builtinEffect(c).stores) {
            for (CallArg& a : c->args) storeInto(m->base, a.value, eval(a.value), a.value->span);
            return {};
        }
        Level receiver{0, 0, kNothing};
        if (auto* m = dyn_cast<MemberExpr>(c->callee); m && !m->staticMember) receiver = eval(m->base);
        std::vector<Level> written; // the arguments that hold references
        for (CallArg& a : c->args) {
            Level l = eval(a.value);
            if (holds(a.value->type)) written.push_back(l);
        }
        if (depth() > 0) checkCall(c, callees);

        Level result{kNothing, 0, kNothing};
        auto mayBe = [&](Level arg) { // the result may be this argument or something it holds
            result.object = std::min({result.object, arg.object, arg.contents});
            result.deepest = std::max(result.deepest, arg.deepest);
            result.contents = std::min(result.contents, arg.contents);
        };
        auto isNew = [&] {
            result.object = std::min(result.object, depth());
            result.deepest = std::max(result.deepest, depth());
        };
        if (!callees.known) { // a builtin: something new, or part of an argument
            isNew();
            if (!builtinEffect(c).makes) {
                for (const Level& a : written) mayBe(a);
                if (auto* m = dyn_cast<MemberExpr>(c->callee); m && holds(m->base->type)) mayBe(receiver);
            }
        } else if (callees.isNew || callees.fns.empty()) { // a new object (or struct) holding the arguments
            isNew();
            for (const Level& a : written) {
                result.deepest = std::max(result.deepest, a.deepest);
                result.contents = std::min(result.contents, a.object);
            }
        }
        if (!callees.isNew)
            for (FuncDecl* fn : callees.fns) {
                const Summary* s = program_.summary(fn);
                std::vector<Expr*> args = argumentsFor(fn, callees, c);
                if (!s) {
                    isNew();
                    for (Expr* a : args)
                        if (a) mayBe(eval(a));
                    continue;
                }
                size_t n = s->into.size() - 1;
                if (s->returns & kFresh) isNew();
                if (s->returns & kGlobal) mayBe({0, 0, 0});
                for (size_t k = 0; k < n && k < args.size(); ++k)
                    if ((s->returns & paramBit(k)) && args[k]) mayBe(eval(args[k]));
            }
        if (result.object == kNothing) result.object = depth();
        return result;
    }

    /// A call made inside a region: whatever the function stores, it mustn't store an arena
    /// object anywhere that outlives the region.
    void checkCall(CallExpr* c, const Callees& callees) {
        for (FuncDecl* fn : callees.fns) {
            const Summary* s = program_.summary(fn);
            if (!s) continue;
            std::vector<Expr*> args = argumentsFor(fn, callees, c);
            size_t n = s->into.size() - 1;
            for (size_t k = 0; k <= n; ++k) {
                bool fresh = k == n;
                Expr* source = fresh ? c : (k < args.size() ? args[k] : nullptr);
                if (!source) continue;
                int level = fresh ? depth() : eval(source).deepest;
                if (level == 0) continue;
                std::string name = fn->instanceOf ? fn->instanceOf->name : fn->name; // `extend`, not `extend[int]`
                auto fail = [&](const std::string& where) {
                    if (!report_ || reported_[c]) return;
                    reported_[c] = true;
                    RegionStmt* region = regions_[std::min<size_t>(level, regions_.size()) - 1];
                    std::string msg = fresh ? "`" + name + "` stores objects it makes " + where +
                                                  ", and in this `region:` they'd be made in its arena"
                                            : "`" + text(source) + "` may be made in this `region:`, and `" + name +
                                                  "` stores it " + where;
                    diags_.error(c->span, msg)
                        .note(region->span, "everything made in the region is freed when it ends")
                        .help(fresh ? "call it outside the region"
                                    : "pass a copy, made in normal memory: `copy(" + text(source) + ")`");
                };
                if (s->into[k] & kGlobal) fail("in a global");
                for (size_t j = 0; j < args.size() && j < n; ++j) {
                    if (!args[j] || j == k) continue;
                    if ((s->into[k] & paramBit(j)) && level > eval(args[j]).object)
                        fail("in `" + text(args[j]) + "`, which may have been made outside it");
                    if (s->assigned[k] & paramBit(j)) {
                        Symbol* root = rootSymbol(args[j]);
                        int home = isa<NameExpr>(args[j]) && root ? homeOf(root) : eval(args[j]).object;
                        if (level > home)
                            fail("in `" + text(args[j]) + "` (passed as `ref`), which is declared outside it");
                    }
                }
            }
        }
    }
};

} // namespace

namespace {

/// Every function's summary. They only grow, so this ends; each round sees the last round's
/// summaries of the functions it calls.
void computeSummaries(Program& program, RefTypes& refs) {
    for (bool changed = true; changed;) {
        changed = false;
        for (FuncDecl* fn : program.functions()) {
            Summary s = SummaryWalker(program, refs, fn).run();
            Summary& old = program.summaries_[fn];
            for (size_t k = 0; k < s.into.size(); ++k) {
                s.into[k] |= old.into[k];
                s.assigned[k] |= old.assigned[k];
            }
            s.returns |= old.returns;
            if (!(s == old)) {
                old = s;
                changed = true;
            }
        }
    }
}

/// `x = C(...)`, `x = [...]` and `x = list[T]()` (or with `x: T =`): a local made a new object
/// of its own type, from a class's constructor or as a new list.
void findObjectSites(Stmt* s, std::vector<std::pair<const Expr*, const Symbol*>>& out) {
    if (!s) return;
    auto site = [&](const Symbol* var, Expr* value) {
        if (!var || var->kind != SymbolKind::Local || !value || value->type != var->type) return;
        auto* call = dyn_cast<CallExpr>(value);
        bool newList =
            value->type->is(TypeKind::List) && (isa<ListLiteralExpr>(value) || (call && isa<IndexExpr>(call->callee)));
        if (isClassNew(value) || newList) out.emplace_back(value, var);
    };
    auto block = [&](BlockStmt* b) { findObjectSites(b, out); };
    switch (s->kind()) {
    case NodeKind::Block:
        for (Stmt* inner : cast<BlockStmt>(s)->stmts) findObjectSites(inner, out);
        return;
    case NodeKind::AssignStmt: {
        auto* a = cast<AssignStmt>(s);
        if (a->declares && !a->op) site(a->declared, a->value);
        return;
    }
    case NodeKind::VarDeclStmt: {
        auto* d = cast<VarDeclStmt>(s);
        site(d->symbol, d->init);
        return;
    }
    case NodeKind::IfStmt:
        for (CondBlock& b : cast<IfStmt>(s)->branches) block(b.body);
        block(cast<IfStmt>(s)->elseBody);
        return;
    case NodeKind::WhileStmt: return block(cast<WhileStmt>(s)->body);
    case NodeKind::ForStmt: return block(cast<ForStmt>(s)->body);
    case NodeKind::MatchStmt:
        for (MatchCase& c : cast<MatchStmt>(s)->cases) block(c.body);
        return;
    case NodeKind::TryStmt: {
        auto* t = cast<TryStmt>(s);
        block(t->body);
        for (ExceptClause& e : t->excepts) block(e.body);
        block(t->finallyBody);
        return;
    }
    case NodeKind::WithStmt: return block(cast<WithStmt>(s)->body);
    case NodeKind::RegionStmt: return block(cast<RegionStmt>(s)->body);
    case NodeKind::UnsafeStmt: return block(cast<UnsafeStmt>(s)->body);
    default: return;
    }
}

} // namespace

void checkRegions(ModuleNode* module, TypeChecker& checker, const SourceManager& sources, DiagnosticEngine& diags) {
    RefTypes refs(checker);
    Program program(module);
    computeSummaries(program, refs);
    for (FuncDecl* fn : program.functions()) RegionChecker(program, refs, sources, diags, fn).run();
}

std::unordered_set<const Expr*> findStackObjects(ModuleNode* module, TypeChecker& checker) {
    RefTypes refs(checker);
    Program program(module);
    computeSummaries(program, refs);
    std::unordered_set<const Expr*> found;
    for (FuncDecl* fn : program.functions()) {
        std::vector<std::pair<const Expr*, const Symbol*>> sites;
        findObjectSites(fn->body, sites);
        for (auto [call, var] : sites) {
            SummaryWalker walker(program, refs, fn, call, var);
            walker.run();
            if (!walker.escaped()) found.insert(call);
        }
    }
    return found;
}

} // namespace alder
