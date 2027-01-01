// Copies of generic declarations (see Clone.h).
#include "sema/Clone.h"

#include <llvm/Support/Casting.h>
#include <llvm/Support/ErrorHandling.h>

using llvm::cast;
using llvm::dyn_cast;

namespace alder {

Symbol* Cloner::map(Symbol* sym) const {
    if (!sym) return nullptr;
    // A type's name keeps meaning the generic type: `Stack[U]` inside Stack's copy is another copy.
    if (sym->isType()) return sym;
    auto it = symbolMap_.find(sym);
    return it == symbolMap_.end() ? sym : it->second;
}

Symbol* Cloner::fresh(Symbol* old, const std::string& name) {
    Symbol* s = symbols_.make(old->kind, name, old->span);
    s->storage = old->storage;
    s->paramMode = old->paramMode;
    s->isStatic = old->isStatic;
    s->isBuiltin = old->isBuiltin;
    s->read = true; // the generic declaration was already checked for unused names
    symbolMap_[old] = s;
    created_.push_back({s, old->decl});
    return s;
}

Symbol* Cloner::local(Symbol* sym) {
    if (!sym) return nullptr;
    if (sym->isType()) return sym;
    auto it = symbolMap_.find(sym);
    if (it != symbolMap_.end()) return it->second;
    if (sym->kind != SymbolKind::Local && sym->kind != SymbolKind::Param) return sym;
    Symbol* s = fresh(sym, sym->name);
    s->owner = map(sym->owner);
    return s;
}

void Cloner::fixDecls() {
    for (auto& [sym, oldDecl] : created_) {
        auto it = nodes_.find(oldDecl);
        sym->decl = it == nodes_.end() ? oldDecl : it->second;
    }
    created_.clear();
}

std::vector<TypeParam> Cloner::typeParams(const std::vector<TypeParam>& params) {
    std::vector<TypeParam> out;
    for (const TypeParam& tp : params) {
        TypeParam copy = tp;
        copy.constraints.clear();
        for (TypeExpr* c : tp.constraints) copy.constraints.push_back(type(c));
        out.push_back(std::move(copy));
    }
    return out;
}

// ============================================================================
// Declarations
// ============================================================================

FuncDecl* Cloner::function(FuncDecl* fn, Symbol* sym) {
    auto* copy = ast_.make<FuncDecl>(fn->span, sym ? sym->name : fn->name, fn->nameSpan);
    nodes_[fn] = copy;
    copy->isStatic = fn->isStatic;
    copy->isExtern = fn->isExtern;
    copy->isUnsafe = fn->isUnsafe;
    copy->isAbstract = fn->isAbstract;
    copy->implicitFrom = fn->implicitFrom;
    copy->symbol = sym;
    copy->typeParams = typeParams(fn->typeParams);
    for (const Param& p : fn->params) {
        Param q = p;
        q.type = type(p.type);
        q.defaultValue = p.defaultValue ? expr(p.defaultValue) : nullptr;
        q.symbol = local(p.symbol);
        copy->params.push_back(q);
    }
    copy->returnType = type(fn->returnType);
    for (TypeExpr* r : fn->raises) copy->raises.push_back(type(r));
    copy->body = block(fn->body);
    return copy;
}

FuncDecl* Cloner::cloneFunction(FuncDecl* fn, const std::string& name, Symbol* owner) {
    Symbol* sym = nullptr;
    if (fn->symbol) {
        sym = fresh(fn->symbol, name);
        sym->owner = owner;
        symbolMap_.erase(fn->symbol); // a recursive call is to the generic function, which picks its copy
    }
    FuncDecl* copy = function(fn, sym);
    copy->instanceOf = fn;
    fixDecls();
    return copy;
}

ClassDecl* Cloner::cloneClass(ClassDecl* cls, const std::string& name) {
    auto* copy = ast_.make<ClassDecl>(cls->span, cls->isStruct, name, cls->nameSpan);
    nodes_[cls] = copy;
    copy->instanceOf = cls;
    copy->builtin = cls->builtin;
    copy->isAbstract = cls->isAbstract;
    Symbol* old = cls->symbol;
    Symbol* sym = fresh(old, name);
    copy->symbol = sym;
    sym->base = old->base;
    sym->interfaces = old->interfaces;
    // Members first, so the methods' bodies find the copies.
    for (Symbol* m : old->memberOrder) {
        Symbol* c = fresh(m, m->name);
        c->owner = sym;
        sym->members[m->name] = c;
        sym->memberOrder.push_back(c);
    }
    copy->base = type(cls->base);
    for (TypeExpr* i : cls->interfaces) copy->interfaces.push_back(type(i));
    for (FieldDecl* f : cls->fields) {
        auto* g = ast_.make<FieldDecl>(f->span, f->name, f->nameSpan);
        nodes_[f] = g;
        g->type = type(f->type);
        g->init = f->init ? expr(f->init) : nullptr;
        g->isStatic = f->isStatic;
        g->symbol = map(f->symbol);
        copy->fields.push_back(g);
    }
    for (FuncDecl* m : cls->methods) copy->methods.push_back(function(m, map(m->symbol)));
    fixDecls();
    return copy;
}

InterfaceDecl* Cloner::cloneInterface(InterfaceDecl* iface, const std::string& name) {
    auto* copy = ast_.make<InterfaceDecl>(iface->span, name, iface->nameSpan);
    nodes_[iface] = copy;
    copy->instanceOf = iface;
    Symbol* old = iface->symbol;
    Symbol* sym = fresh(old, name);
    copy->symbol = sym;
    sym->interfaces = old->interfaces;
    sym->selfType = old->selfType;
    for (Symbol* m : old->memberOrder) {
        Symbol* c = fresh(m, m->name);
        c->owner = sym;
        sym->members[m->name] = c;
        sym->memberOrder.push_back(c);
    }
    for (FuncDecl* m : iface->methods) copy->methods.push_back(function(m, map(m->symbol)));
    fixDecls();
    return copy;
}

// ============================================================================
// Types, expressions, patterns
// ============================================================================

TypeExpr* Cloner::type(TypeExpr* t) {
    if (!t) return nullptr;
    switch (t->kind()) {
    case NodeKind::NamedType: {
        auto* n = cast<NamedTypeExpr>(t);
        auto* c = ast_.make<NamedTypeExpr>(n->span, n->name);
        for (TypeExpr* a : n->args) c->args.push_back(type(a));
        for (TypeExpr* r : n->raises) c->raises.push_back(type(r));
        c->size = n->size ? expr(n->size) : nullptr;
        c->modifier = n->modifier;
        c->modifierSpan = n->modifierSpan;
        c->symbol = map(n->symbol);
        c->bound = n->bound;
        if (auto it = bindings_.find(n->symbol); it != bindings_.end()) c->bound = it->second;
        return c;
    }
    case NodeKind::OptionalType: return ast_.make<OptionalTypeExpr>(t->span, type(cast<OptionalTypeExpr>(t)->inner));
    case NodeKind::TupleType: {
        auto* c = ast_.make<TupleTypeExpr>(t->span);
        for (TypeExpr* e : cast<TupleTypeExpr>(t)->elements) c->elements.push_back(type(e));
        return c;
    }
    default: llvm_unreachable("not a type expression");
    }
}

Expr* Cloner::expr(Expr* e) {
    if (!e) return nullptr;
    auto list = [&](const std::vector<Expr*>& in) {
        std::vector<Expr*> out;
        for (Expr* x : in) out.push_back(expr(x));
        return out;
    };
    switch (e->kind()) {
    case NodeKind::IntLiteral: return ast_.make<IntLiteralExpr>(e->span, cast<IntLiteralExpr>(e)->text);
    case NodeKind::FloatLiteral: return ast_.make<FloatLiteralExpr>(e->span, cast<FloatLiteralExpr>(e)->text);
    case NodeKind::StringLiteral: return ast_.make<StringLiteralExpr>(e->span, cast<StringLiteralExpr>(e)->value);
    case NodeKind::BoolLiteral: return ast_.make<BoolLiteralExpr>(e->span, cast<BoolLiteralExpr>(e)->value);
    case NodeKind::NoneLiteral: return ast_.make<NoneLiteralExpr>(e->span);
    case NodeKind::ErrorExpr: return ast_.make<ErrorExpr>(e->span);
    case NodeKind::ListLiteral: {
        auto* c = ast_.make<ListLiteralExpr>(e->span);
        c->elements = list(cast<ListLiteralExpr>(e)->elements);
        return c;
    }
    case NodeKind::Tuple: {
        auto* c = ast_.make<TupleExpr>(e->span);
        c->elements = list(cast<TupleExpr>(e)->elements);
        return c;
    }
    case NodeKind::MapLiteral: {
        auto* m = cast<MapLiteralExpr>(e);
        auto* c = ast_.make<MapLiteralExpr>(e->span);
        for (size_t i = 0; i < m->keys.size(); ++i) {
            c->keys.push_back(expr(m->keys[i]));
            c->values.push_back(expr(m->values[i]));
        }
        return c;
    }
    case NodeKind::SetLiteral: {
        auto* c = ast_.make<SetLiteralExpr>(e->span);
        c->elements = list(cast<SetLiteralExpr>(e)->elements);
        return c;
    }
    case NodeKind::Name: {
        auto* n = cast<NameExpr>(e);
        auto* c = ast_.make<NameExpr>(n->span, n->name);
        c->symbol = local(n->symbol);
        c->bound = n->bound;
        if (auto it = bindings_.find(n->symbol); it != bindings_.end()) c->bound = it->second;
        return c;
    }
    case NodeKind::Unary: {
        auto* u = cast<UnaryExpr>(e);
        return ast_.make<UnaryExpr>(u->span, u->op, expr(u->operand));
    }
    case NodeKind::Binary: {
        auto* b = cast<BinaryExpr>(e);
        return ast_.make<BinaryExpr>(b->span, b->op, expr(b->lhs), expr(b->rhs));
    }
    case NodeKind::Conditional: {
        auto* c = cast<ConditionalExpr>(e);
        return ast_.make<ConditionalExpr>(e->span, expr(c->then), expr(c->cond), expr(c->otherwise));
    }
    case NodeKind::CompareChain: {
        auto* ch = cast<CompareChainExpr>(e);
        auto* c = ast_.make<CompareChainExpr>(e->span);
        c->operands = list(ch->operands);
        c->ops = ch->ops;
        return c;
    }
    case NodeKind::Call: {
        auto* call = cast<CallExpr>(e);
        auto* c = ast_.make<CallExpr>(e->span, expr(call->callee));
        for (const CallArg& a : call->args) c->args.push_back({expr(a.value), a.isRef, a.name, a.nameSpan, a.written});
        return c;
    }
    case NodeKind::Index: {
        auto* i = cast<IndexExpr>(e);
        auto* c = ast_.make<IndexExpr>(e->span, expr(i->base));
        c->indices = list(i->indices);
        return c;
    }
    case NodeKind::Slice: {
        auto* s = cast<SliceExpr>(e);
        auto* c = ast_.make<SliceExpr>(e->span, expr(s->base), s->isView);
        c->start = expr(s->start);
        c->stop = expr(s->stop);
        return c;
    }
    case NodeKind::Sized: {
        auto* s = cast<SizedExpr>(e);
        auto* c = ast_.make<SizedExpr>(e->span, expr(s->base), expr(s->size));
        c->modifier = s->modifier;
        return c;
    }
    case NodeKind::Member: {
        auto* m = cast<MemberExpr>(e);
        auto* c = ast_.make<MemberExpr>(e->span, expr(m->base), m->member, m->memberSpan);
        c->staticMember = map(m->staticMember);
        return c;
    }
    case NodeKind::Try: {
        auto* t = cast<TryExpr>(e);
        return ast_.make<TryExpr>(e->span, expr(t->operand), t->optional);
    }
    case NodeKind::Copy: return ast_.make<CopyExpr>(e->span, expr(cast<CopyExpr>(e)->operand));
    case NodeKind::Spawn: {
        auto* s = cast<SpawnExpr>(e);
        return ast_.make<SpawnExpr>(e->span, cast<CallExpr>(expr(s->call)), s->daemon);
    }
    default: llvm_unreachable("not an expression");
    }
}

Pattern* Cloner::pattern(Pattern* p) {
    switch (p->kind()) {
    case NodeKind::WildcardPattern: return ast_.make<WildcardPattern>(p->span);
    case NodeKind::NonePattern: return ast_.make<NonePattern>(p->span);
    case NodeKind::NamePattern: {
        auto* n = cast<NamePattern>(p);
        auto* c = ast_.make<NamePattern>(p->span, n->name);
        c->isConstant = n->isConstant;
        c->symbol = local(n->symbol);
        c->typeSymbol = map(n->typeSymbol);
        c->binding = n->binding;
        c->bindingSpan = n->bindingSpan;
        return c;
    }
    case NodeKind::LiteralPattern: return ast_.make<LiteralPattern>(p->span, expr(cast<LiteralPattern>(p)->value));
    default: llvm_unreachable("not a pattern");
    }
}

// ============================================================================
// Statements
// ============================================================================

BlockStmt* Cloner::block(BlockStmt* b) {
    if (!b) return nullptr;
    auto* c = ast_.make<BlockStmt>(b->span);
    for (Stmt* s : b->stmts) c->stmts.push_back(stmt(s));
    return c;
}

Stmt* Cloner::stmt(Stmt* s) {
    Stmt* out = nullptr;
    switch (s->kind()) {
    case NodeKind::Block: out = block(cast<BlockStmt>(s)); break;
    case NodeKind::ExprStmt: out = ast_.make<ExprStmt>(s->span, expr(cast<ExprStmt>(s)->expr)); break;
    case NodeKind::AssignStmt: {
        auto* a = cast<AssignStmt>(s);
        auto* c = ast_.make<AssignStmt>(s->span, expr(a->target), expr(a->value));
        c->declares = a->declares;
        c->declared = local(a->declared);
        c->op = a->op;
        out = c;
        break;
    }
    case NodeKind::VarDeclStmt: {
        auto* d = cast<VarDeclStmt>(s);
        auto* c = ast_.make<VarDeclStmt>(s->span, d->storage, d->name, d->nameSpan);
        c->type = type(d->type);
        c->init = expr(d->init);
        c->symbol = local(d->symbol);
        out = c;
        break;
    }
    case NodeKind::UnpackStmt: {
        auto* u = cast<UnpackStmt>(s);
        auto* c = ast_.make<UnpackStmt>(s->span, expr(u->value));
        for (const UnpackTarget& t : u->targets) {
            UnpackTarget copy = t;
            copy.type = type(t.type);
            copy.symbol = local(t.symbol);
            c->targets.push_back(copy);
        }
        out = c;
        break;
    }
    case NodeKind::IfStmt: {
        auto* i = cast<IfStmt>(s);
        auto* c = ast_.make<IfStmt>(s->span);
        for (const CondBlock& b : i->branches) c->branches.push_back({expr(b.cond), block(b.body)});
        c->elseBody = block(i->elseBody);
        out = c;
        break;
    }
    case NodeKind::WhileStmt: {
        auto* w = cast<WhileStmt>(s);
        out = ast_.make<WhileStmt>(s->span, expr(w->cond), block(w->body));
        break;
    }
    case NodeKind::ForStmt: {
        auto* f = cast<ForStmt>(s);
        auto* c = ast_.make<ForStmt>(s->span);
        c->iterable = expr(f->iterable);
        for (const ForBinding& b : f->bindings) {
            ForBinding copy = b;
            copy.type = type(b.type);
            copy.symbol = local(b.symbol);
            c->bindings.push_back(copy);
        }
        c->body = block(f->body);
        out = c;
        break;
    }
    case NodeKind::ReturnStmt: out = ast_.make<ReturnStmt>(s->span, expr(cast<ReturnStmt>(s)->value)); break;
    case NodeKind::BreakStmt: out = ast_.make<BreakStmt>(s->span); break;
    case NodeKind::ContinueStmt: out = ast_.make<ContinueStmt>(s->span); break;
    case NodeKind::PassStmt: out = ast_.make<PassStmt>(s->span); break;
    case NodeKind::MatchStmt: {
        auto* m = cast<MatchStmt>(s);
        auto* c = ast_.make<MatchStmt>(s->span, expr(m->subject));
        for (const MatchCase& mc : m->cases) c->cases.push_back({pattern(mc.pattern), block(mc.body)});
        out = c;
        break;
    }
    case NodeKind::RaiseStmt: out = ast_.make<RaiseStmt>(s->span, expr(cast<RaiseStmt>(s)->value)); break;
    case NodeKind::TryStmt: {
        auto* t = cast<TryStmt>(s);
        auto* c = ast_.make<TryStmt>(s->span, block(t->body));
        for (const ExceptClause& ec : t->excepts) {
            ExceptClause copy;
            copy.span = ec.span;
            for (TypeExpr* ty : ec.types) copy.types.push_back(type(ty));
            copy.binding = ec.binding;
            copy.bindingSpan = ec.bindingSpan;
            copy.catchAll = ec.catchAll;
            copy.body = block(ec.body);
            copy.symbol = local(ec.symbol);
            c->excepts.push_back(copy);
        }
        c->finallyBody = block(t->finallyBody);
        out = c;
        break;
    }
    case NodeKind::AssertStmt: {
        auto* a = cast<AssertStmt>(s);
        out = ast_.make<AssertStmt>(s->span, expr(a->cond), expr(a->message));
        break;
    }
    case NodeKind::WithStmt: {
        auto* w = cast<WithStmt>(s);
        auto* c = ast_.make<WithStmt>(s->span);
        c->isLock = w->isLock;
        c->lockFinal = w->lockFinal;
        for (const WithItem& item : w->items) {
            WithItem copy = item;
            copy.value = expr(item.value);
            copy.symbol = local(item.symbol);
            c->items.push_back(copy);
        }
        c->body = block(w->body);
        out = c;
        break;
    }
    case NodeKind::RegionStmt: out = ast_.make<RegionStmt>(s->span, block(cast<RegionStmt>(s)->body)); break;
    case NodeKind::UnsafeStmt: out = ast_.make<UnsafeStmt>(s->span, block(cast<UnsafeStmt>(s)->body)); break;
    case NodeKind::DeferStmt: out = ast_.make<DeferStmt>(s->span, stmt(cast<DeferStmt>(s)->body)); break;
    case NodeKind::DelStmt: {
        std::vector<Expr*> targets;
        for (Expr* t : cast<DelStmt>(s)->targets) targets.push_back(expr(t));
        out = ast_.make<DelStmt>(s->span, std::move(targets));
        break;
    }
    default: llvm_unreachable("not a statement");
    }
    nodes_[s] = out;
    return out;
}

} // namespace alder
