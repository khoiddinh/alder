// Checked errors (Alder.md, "Errors"): after a function is type checked, a walk of its body
// finds every error that can be raised (a `raise`, or a call to something with `raises`) and
// makes sure it's handled:
//
// - A call marked `try` passes its errors on, and `raise` raises one: each must be caught by an
//   enclosing `try:` block's `except`, or covered by the function's `raises` list.
// - A call marked `try?` handles everything itself.
// - An unmarked call is allowed only where enclosing `except` clauses catch all of its errors.
//
// The walk also collects what each `try:` block can raise, so an `except` that can never run
// is reported, and checks that overrides raise no more than what they override.
#include "sema/TypeChecker.h"

#include <llvm/Support/Casting.h>

#include <algorithm>

namespace alder {

using llvm::cast;
using llvm::dyn_cast;
using llvm::dyn_cast_or_null;
using llvm::isa;

namespace {

std::string quoted(const Type* t) { return "`" + t->str() + "`"; }

/// `A`, `A` and `B`, `A`, `B` and `C`.
std::string listTypes(const std::vector<const Type*>& types) {
    std::string out;
    for (size_t i = 0; i < types.size(); ++i) {
        if (i) out += i + 1 == types.size() ? " and " : ", ";
        out += "`" + types[i]->str() + "`";
    }
    return out;
}

} // namespace

bool TypeChecker::coveredBy(const Type* error, const std::vector<const Type*>& by) const {
    for (const Type* t : by)
        if (t->isError() || error->isError() || isSubclass(error->decl, t->decl)) return true;
    return false;
}

std::vector<const Type*> TypeChecker::calleeRaises(CallExpr* call) {
    auto sigRaises = [&](Symbol* sym) -> std::vector<const Type*> {
        auto* fn = sym && (sym->kind == SymbolKind::Function || sym->kind == SymbolKind::Method)
                       ? dyn_cast_or_null<FuncDecl>(sym->decl)
                       : nullptr;
        if (!fn) return {};
        return signature(fn).raises;
    };
    // int(s) and float(s) on a string parse it, raising ValueError on bad input.
    bool conversion = isa<SizedExpr>(call->callee);
    if (auto* name = dyn_cast<NameExpr>(call->callee); name && name->symbol) {
        Symbol* sym = name->symbol;
        if (sym->kind == SymbolKind::BuiltinType) conversion = true;
        if (sym->kind == SymbolKind::Class || sym->kind == SymbolKind::Struct) // construction
            return sigRaises(sym->findMember("__init__"));
        if (sym->kind == SymbolKind::Function) return sigRaises(sym);
    }
    if (conversion) {
        if (call->args.size() == 1 && call->args[0].value->type && call->args[0].value->type->is(TypeKind::String) &&
            valueError_)
            return {valueError_};
        return {};
    }
    if (auto* member = dyn_cast<MemberExpr>(call->callee)) {
        if (member->staticMember) return sigRaises(member->staticMember);
        const Type* base = member->base->type;
        if (base && (base->is(TypeKind::Class) || base->is(TypeKind::Interface)) && base->decl)
            return sigRaises(base->decl->findMember(member->member));
    }
    return {};
}

void TypeChecker::checkRaises(BlockStmt* body, const std::vector<const Type*>* raises, const std::string& owner) {
    RaiseState state{raises, owner, {}};
    RaiseState* saved = raise_;
    raise_ = &state;
    raiseBlock(body);
    raise_ = saved;
}

void TypeChecker::checkRaisesIn(Expr* expr) {
    RaiseState state{nullptr, "", {}};
    RaiseState* saved = raise_;
    raise_ = &state;
    raiseExpr(expr);
    raise_ = saved;
}

void TypeChecker::raiseBlock(BlockStmt* block) {
    if (!block) return;
    for (Stmt* s : block->stmts) raiseStmt(s);
}

void TypeChecker::raiseStmt(Stmt* stmt) {
    switch (stmt->kind()) {
    case NodeKind::Block: return raiseBlock(cast<BlockStmt>(stmt));
    case NodeKind::ExprStmt: return raiseExpr(cast<ExprStmt>(stmt)->expr);
    case NodeKind::AssignStmt: {
        auto* s = cast<AssignStmt>(stmt);
        raiseExpr(s->value);
        return raiseExpr(s->target);
    }
    case NodeKind::VarDeclStmt: return raiseExpr(cast<VarDeclStmt>(stmt)->init);
    case NodeKind::UnpackStmt: return raiseExpr(cast<UnpackStmt>(stmt)->value);
    case NodeKind::IfStmt: {
        auto* s = cast<IfStmt>(stmt);
        for (CondBlock& b : s->branches) {
            raiseExpr(b.cond);
            raiseBlock(b.body);
        }
        return raiseBlock(s->elseBody);
    }
    case NodeKind::WhileStmt: {
        auto* s = cast<WhileStmt>(stmt);
        raiseExpr(s->cond);
        return raiseBlock(s->body);
    }
    case NodeKind::ForStmt: {
        auto* s = cast<ForStmt>(stmt);
        raiseExpr(s->iterable);
        return raiseBlock(s->body);
    }
    case NodeKind::ReturnStmt: return raiseExpr(cast<ReturnStmt>(stmt)->value);
    case NodeKind::MatchStmt: {
        auto* s = cast<MatchStmt>(stmt);
        raiseExpr(s->subject);
        for (MatchCase& c : s->cases) raiseBlock(c.body);
        return;
    }
    case NodeKind::RaiseStmt: {
        auto* s = cast<RaiseStmt>(stmt);
        raiseExpr(s->value);
        const Type* t = s->value->type;
        if (!t || t->isError() || !isErrorClass(t)) return;
        if (escape(t)) return;
        auto d = diags_.error(s->span, "this raises " + quoted(t) + ", which isn't handled");
        explainUnhandled(d, {t});
        return;
    }
    case NodeKind::TryStmt: {
        auto* s = cast<TryStmt>(stmt);
        Handler h{s, {}, {}};
        for (ExceptClause& c : s->excepts) h.catches.insert(h.catches.end(), c.caught.begin(), c.caught.end());
        raise_->handlers.push_back(&h);
        raiseBlock(s->body);
        raise_->handlers.pop_back();
        checkExcepts(s, h.raised);
        // Errors in the `except` and `finally` blocks go past this `try` to the ones outside.
        for (ExceptClause& c : s->excepts) raiseBlock(c.body);
        return raiseBlock(s->finallyBody);
    }
    case NodeKind::AssertStmt: {
        auto* s = cast<AssertStmt>(stmt);
        raiseExpr(s->cond);
        return raiseExpr(s->message);
    }
    case NodeKind::WithStmt: {
        auto* s = cast<WithStmt>(stmt);
        for (WithItem& item : s->items) raiseExpr(item.value);
        return raiseBlock(s->body);
    }
    case NodeKind::RegionStmt: return raiseBlock(cast<RegionStmt>(stmt)->body);
    case NodeKind::UnsafeStmt: return raiseBlock(cast<UnsafeStmt>(stmt)->body);
    case NodeKind::DeferStmt: return raiseStmt(cast<DeferStmt>(stmt)->body);
    default: return;
    }
}

void TypeChecker::raiseExpr(Expr* expr) {
    if (!expr) return;
    if (auto* t = dyn_cast<TryExpr>(expr)) {
        TryExpr* outer = raise_->tryExpr;
        bool outerUsed = raise_->tryUsed;
        raise_->tryExpr = t;
        raise_->tryUsed = false;
        raiseExpr(t->operand);
        if (!raise_->tryUsed)
            diags_.warning(t->span, std::string("nothing in this `") + (t->optional ? "try?" : "try") + "` can raise")
                .help("remove it");
        raise_->tryExpr = outer;
        raise_->tryUsed = outerUsed;
        return;
    }
    forEachChild(expr, [&](Expr* child) { raiseExpr(child); });
    auto* call = dyn_cast<CallExpr>(expr);
    if (!call) return;
    std::vector<const Type*> errors = calleeRaises(call);
    if (errors.empty()) return;

    std::string callee = "`" + std::string(sources_.text(call->callee->span)) + "(...)`";
    if (TryExpr* t = raise_->tryExpr) {
        raise_->tryUsed = true;
        if (t->optional) return; // `try?`: failure becomes `none`
        std::vector<const Type*> unhandled;
        for (const Type* e : errors)
            if (!escape(e)) unhandled.push_back(e);
        if (unhandled.empty()) return;
        auto d = diags_.error(call->span, callee + " can raise " + listTypes(unhandled) + ", which " +
                                              (unhandled.size() == 1 ? "isn't" : "aren't") + " handled");
        explainUnhandled(d, unhandled);
        return;
    }
    // Without `try`, enclosing `except` clauses must catch everything.
    std::vector<const Type*> unhandled;
    for (const Type* e : errors)
        if (!caughtByHandlers(e)) unhandled.push_back(e);
    if (unhandled.empty()) return;
    auto d = diags_.error(call->span, callee + " can raise " + listTypes(unhandled) + ", which " +
                                          (unhandled.size() == 1 ? "isn't" : "aren't") + " handled here");
    bool passable = raise_->raises && std::all_of(unhandled.begin(), unhandled.end(),
                                                  [&](const Type* e) { return coveredBy(e, *raise_->raises); });
    std::string text(sources_.text(call->span));
    if (passable)
        d.help("write `try " + text + "` to pass " + (unhandled.size() == 1 ? "it" : "them") + " on to the caller");
    else
        explainUnhandled(d, unhandled, "try " + text);
}

bool TypeChecker::caughtByHandlers(const Type* error) {
    for (auto it = raise_->handlers.rbegin(); it != raise_->handlers.rend(); ++it) {
        (*it)->raised.push_back(error);
        if (coveredBy(error, (*it)->catches)) return true;
    }
    return false;
}

bool TypeChecker::escape(const Type* error) {
    if (caughtByHandlers(error)) return true;
    return raise_->raises && coveredBy(error, *raise_->raises);
}

void TypeChecker::explainUnhandled(DiagnosticBuilder& d, const std::vector<const Type*>& errors,
                                   const std::string& passOn) {
    std::string list = listTypes(errors);
    if (!raise_->raises) { // a global's value or a field default: nowhere to pass it
        d.note("errors can't be passed on from here");
        d.help("use `try?` to get `none` instead");
        return;
    }
    std::string add = "add " + list + " to `" + raise_->owner + "`'s `raises` list";
    if (!passOn.empty()) add += " and write `" + passOn + "`";
    d.help(add + ", catch " + (errors.size() == 1 ? "it" : "them") + " with `try:` … `except " + errors[0]->str() +
           ":`, or use `try?` to get `none` instead");
}

void TypeChecker::checkExcepts(TryStmt* stmt, const std::vector<const Type*>& raised) {
    std::vector<std::pair<const Type*, SourceSpan>> earlier;
    for (ExceptClause& c : stmt->excepts) {
        for (size_t i = 0; i < c.caught.size() && i < c.types.size(); ++i) {
            const Type* t = c.caught[i];
            if (t->isError()) continue;
            SourceSpan at = c.types[i]->span;
            bool shadowed = false;
            for (auto& [prev, prevAt] : earlier) {
                if (!prev->isError() && isSubclass(t->decl, prev->decl)) {
                    diags_.error(at, "this `except` can never run: " + quoted(prev) + " is caught above")
                        .note(prevAt, "caught here");
                    shadowed = true;
                    break;
                }
            }
            if (!shadowed) {
                bool possible = false;
                for (const Type* r : raised)
                    if (r->isError() || isSubclass(r->decl, t->decl) || isSubclass(t->decl, r->decl)) possible = true;
                if (!possible) {
                    auto d = diags_.error(at, "nothing in the `try` block can raise " + quoted(t));
                    std::vector<const Type*> unique;
                    for (const Type* r : raised)
                        if (std::find(unique.begin(), unique.end(), r) == unique.end()) unique.push_back(r);
                    if (unique.empty())
                        d.note("nothing in it raises errors at all");
                    else
                        d.note("it can raise " + listTypes(unique));
                }
            }
            earlier.push_back({t, at});
        }
    }
}

void TypeChecker::checkRaisesOfModule(ModuleNode* module) {
    for (Node* item : module->items) {
        if (auto* cls = dyn_cast<ClassDecl>(item); cls && cls->builtin && cls->name == "ValueError" && cls->symbol)
            valueError_ = typeOfSymbol(cls->symbol);
    }
    for (Node* item : module->items) {
        if (auto* fn = dyn_cast<FuncDecl>(item)) {
            checkRaises(fn->body, &signature(fn).raises, fn->name);
        } else if (auto* cls = dyn_cast<ClassDecl>(item)) {
            for (FieldDecl* f : cls->fields) checkRaisesIn(f->init);
            for (FuncDecl* m : cls->methods) checkRaises(m->body, &signature(m).raises, cls->name + "." + m->name);
        } else if (auto* s = dyn_cast<Stmt>(item)) {
            if (auto* decl = dyn_cast<VarDeclStmt>(s)) checkRaisesIn(decl->init);
            if (auto* assign = dyn_cast<AssignStmt>(s)) checkRaisesIn(assign->value);
        }
    }
}

} // namespace alder
