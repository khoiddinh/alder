// Reference counting: who owns each counted value, and when it's released.
//
// Strings, lists, views, maps, sets, objects and interface values are counted (a view counts
// its list, an interface value its object). The rules:
//
// - Every place that keeps a value owns one count: a variable, a list element, a global, a
//   value being returned. Storing retains (or moves) the value; replacing releases the old one.
// - Expressions give either an owned value (a call's result, a new list, an element read
//   from a list) or a borrowed one (a variable's value, a literal). See `producesOwned`.
// - Owned values a statement only uses (`print(f())`, `g(xs[0])`) are its temporaries, released
//   once the full expression is done (`FullExpr`).
// - Parameters are borrowed: the caller keeps the argument alive. To make that safe, the
//   caller borrows without retaining only variables nothing can replace during the call: its
//   own locals, unless they're passed as `ref`. Globals, `ref` parameters and elements are
//   retained for the call's duration.
// - Each block owns the variables declared in it, released when the block is left: at its
//   end, or by `break`, `continue` or `return`.
// - A variable's last use can move its value instead of retaining it (`copy`, `final`,
//   `return`); the variable is set to null, and releasing null does nothing.
#include "codegen/IRGen.h"

#include <llvm/IR/Constants.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ErrorHandling.h>

using llvm::cast;
using llvm::dyn_cast;
using llvm::isa;

namespace alder {

namespace {

constexpr uint32_t kObjShared = 2, kObjImmortal = 8; // ALDER_OBJ_* in runtime/alder_rt.h
constexpr unsigned kHeaderFlags = 4;                 // field number in alder.header

} // namespace

// ============================================================================
// Retain and release
// ============================================================================

bool IRGen::isCounted(const Type* type) {
    return type->is(TypeKind::String) || type->is(TypeKind::List) || type->is(TypeKind::View) || type->isMapOrSet() ||
           type->is(TypeKind::Thread) || type->is(TypeKind::Channel) || type->is(TypeKind::Interface) ||
           (type->is(TypeKind::Optional) && isCounted(type->elem)) ||
           (type->is(TypeKind::Class) && (!type->isStruct() || structCounted(type))) ||
           (type->is(TypeKind::Tuple) && structCounted(type));
}

bool IRGen::structCounted(const Type* type) {
    for (const Type* f : recordFields(type))
        if (isCounted(f)) return true;
    return false;
}

llvm::Function* IRGen::refCountFunction(bool retain) {
    llvm::Function*& cached = retain ? retainFn_ : releaseFn_;
    if (cached) return cached;
    // The common case inline: a plain object's count goes up or down by one. Shared objects
    // (atomic counts) and objects whose count reaches zero go to the runtime.
    auto* type = llvm::FunctionType::get(builder_.getVoidTy(), {builder_.getPtrTy()}, false);
    cached = helperFunction(retain ? "alder.retain" : "alder.release", type, [&](llvm::Function* f) {
        f->addFnAttr(llvm::Attribute::AlwaysInline);
        llvm::Value* obj = f->getArg(0);
        llvm::Type* i64 = builder_.getInt64Ty();
        if (!retain) { // releasing a moved-from variable does nothing
            llvm::BasicBlock* live = newBlock("live");
            llvm::BasicBlock* done = newBlock("null");
            builder_.CreateCondBr(builder_.CreateIsNull(obj), done, live);
            enter(done);
            builder_.CreateRetVoid();
            enter(live);
        }
        llvm::Value* flags =
            builder_.CreateLoad(builder_.getInt32Ty(), builder_.CreateStructGEP(headerTy_, obj, kHeaderFlags));
        // Immortal objects (literals, constants) are never counted. Checked on its own, so
        // the optimiser removes the counting entirely when it can see the object.
        llvm::BasicBlock* immortal = newBlock("immortal");
        llvm::BasicBlock* counted = newBlock("counted");
        builder_.CreateCondBr(builder_.CreateICmpNE(builder_.CreateAnd(flags, kObjImmortal), builder_.getInt32(0)),
                              immortal, counted);
        enter(immortal);
        builder_.CreateRetVoid();
        enter(counted);
        llvm::Value* slow = builder_.CreateICmpNE(builder_.CreateAnd(flags, kObjShared), builder_.getInt32(0));
        llvm::BasicBlock* slowBlock = newBlock("slow");
        llvm::BasicBlock* fast = newBlock("fast");
        builder_.CreateCondBr(slow, slowBlock, fast);
        enter(slowBlock);
        builder_.CreateCall(runtime(retain ? Runtime::RetainSlow : Runtime::ReleaseSlow), {obj});
        builder_.CreateRetVoid();
        enter(fast);
        llvm::Value* rc = builder_.CreateLoad(i64, obj, "rc");
        llvm::Value* next =
            retain ? builder_.CreateAdd(rc, builder_.getInt64(1)) : builder_.CreateSub(rc, builder_.getInt64(1));
        builder_.CreateStore(next, obj);
        if (retain) {
            builder_.CreateRetVoid();
            return;
        }
        llvm::BasicBlock* dead = newBlock("free");
        llvm::BasicBlock* alive = newBlock("alive");
        builder_.CreateCondBr(builder_.CreateICmpEQ(next, builder_.getInt64(0)), dead, alive);
        enter(dead);
        builder_.CreateCall(runtime(Runtime::Free), {obj});
        builder_.CreateRetVoid();
        enter(alive);
        builder_.CreateRetVoid();
    });
    return cached;
}

void IRGen::emitRetain(llvm::Value* value, const Type* type) {
    if (isRecord(type) || (type->is(TypeKind::Optional) && !isNullable(type))) { // each reference inside
        forEachRef(value, type, false, [&](llvm::Value* ref, bool maybeNull) {
            builder_.CreateCall(maybeNull ? retainOptionalFunction() : refCountFunction(true), {ref});
        });
        return;
    }
    bool optional = type->is(TypeKind::Optional); // then counted only, so null for `none`
    if (optional) type = type->elem;
    if (type->is(TypeKind::View) || type->is(TypeKind::Interface)) value = builder_.CreateExtractValue(value, 0);
    builder_.CreateCall(optional ? retainOptionalFunction() : refCountFunction(true), {value});
}

llvm::Function* IRGen::retainOptionalFunction() {
    if (!retainMaybeFn_) {
        llvm::Function* retain = refCountFunction(true);
        auto* fnType = llvm::FunctionType::get(builder_.getVoidTy(), {builder_.getPtrTy()}, false);
        retainMaybeFn_ = helperFunction("alder.retain.optional", fnType, [&](llvm::Function* f) {
            f->addFnAttr(llvm::Attribute::AlwaysInline);
            llvm::BasicBlock* some = newBlock("some");
            llvm::BasicBlock* none = newBlock("none");
            builder_.CreateCondBr(builder_.CreateIsNull(f->getArg(0)), none, some);
            enter(some);
            builder_.CreateCall(retain, {f->getArg(0)});
            builder_.CreateRetVoid();
            enter(none);
            builder_.CreateRetVoid();
        });
    }
    return retainMaybeFn_;
}

void IRGen::emitRelease(llvm::Value* value, const Type* type) { // release accepts null: `none` too
    if (isRecord(type) || (type->is(TypeKind::Optional) && !isNullable(type))) {
        forEachRef(value, type, false,
                   [&](llvm::Value* ref, bool) { builder_.CreateCall(refCountFunction(false), {ref}); });
        return;
    }
    if (type->is(TypeKind::Optional)) type = type->elem;
    if (type->is(TypeKind::View) || type->is(TypeKind::Interface)) value = builder_.CreateExtractValue(value, 0);
    builder_.CreateCall(refCountFunction(false), {value});
}

void IRGen::storeValue(llvm::Value* value, llvm::Value* address, const Type* type) {
    if (!isCounted(type)) {
        builder_.CreateStore(value, address);
        return;
    }
    llvm::Value* old = builder_.CreateLoad(lower(type), address, "old");
    builder_.CreateStore(value, address);
    emitRelease(old, type);
}

// ============================================================================
// Owned and borrowed values
// ============================================================================

bool IRGen::producesOwned(const Expr* expr) {
    if (auto* t = dyn_cast<TryExpr>(expr)) return t->optional ? isCounted(expr->type) : producesOwned(t->operand);
    return isCounted(expr->type) && !isa<StringLiteralExpr>(expr) && !isa<NameExpr>(expr);
}

bool IRGen::stable(const NameExpr* name, bool acrossStatements) {
    const Symbol* sym = name->symbol;
    if (sym->storage == Storage::Const) return true; // static data, never released
    if (sym->kind == SymbolKind::Global) return false;
    if (sym->kind == SymbolKind::Param && sym->paramMode == ParamMode::Ref) return false;
    const Lifetimes& lt = fn_->lifetimes;
    if (lt.refPassed.count(sym)) return false; // a call could replace it
    return !acrossStatements || !lt.reassigned.count(sym);
}

bool IRGen::movable(const NameExpr* name, bool returning) {
    const Symbol* sym = name->symbol;
    if (!fn_->owned.count(sym) || fn_->lifetimes.refPassed.count(sym)) return false;
    return returning || fn_->lifetimes.lastUses.count(name);
}

void IRGen::addTemp(llvm::Value* value, const Type* type) {
    if (!fn_->temps) llvm_unreachable("a counted temporary outside a full expression");
    fn_->temps->push_back({value, type});
}

llvm::Value* IRGen::emitExpr(Expr* expr) { return emitExprAs(expr, expr->type); }

llvm::Value* IRGen::emitExprAs(Expr* expr, const Type* target) {
    if (boxes(expr->type, target)) { // a new object, holding its own copy of the struct
        llvm::Value* box = emitOwned(expr, target);
        addTemp(box, target);
        return box;
    }
    llvm::Value* value = emitRaw(expr);
    const Type* type = expr->type;
    if (converts(type, target)) {
        value = convert(value, type, target);
        type = target;
    }
    if (!isCounted(type)) return value;
    if (producesOwned(expr)) {
        addTemp(value, type);
    } else if (auto* name = dyn_cast<NameExpr>(expr); name && !stable(name, false)) {
        emitRetain(value, type); // keep it alive even if something replaces the variable
        addTemp(value, type);
    }
    return value;
}

llvm::Value* IRGen::emitOwned(Expr* expr, const Type* as) {
    llvm::Value* value = emitRaw(expr);
    const Type* type = expr->type;
    if (isCounted(type) && !producesOwned(expr)) emitRetain(value, type);
    return convert(value, type, as);
}

llvm::Value* IRGen::emitMovable(Expr* expr, const Type* as, bool returning) {
    auto* name = dyn_cast<NameExpr>(expr);
    if (!name || !isCounted(expr->type) || !movable(name, returning)) return emitOwned(expr, as);
    llvm::Value* slot = slotFor(name->symbol);
    llvm::Type* type = lower(expr->type);
    llvm::Value* value = builder_.CreateLoad(type, slot, name->name);
    builder_.CreateStore(llvm::Constant::getNullValue(type), slot); // moved out
    return convert(value, expr->type, as);
}

llvm::Value* IRGen::emitCopyOf(Expr* operand, const Type* as) {
    const Type* type = operand->type;
    // The runtime copies `none` as `none`, so a heap optional copies like its value type.
    const Type* base = type->is(TypeKind::Optional) ? type->elem : type;
    llvm::Value* result;
    if (!isCounted(type)) {
        result = emitExpr(operand); // a number, or an optional one: copying is the value
    } else if (isRecord(base)) {    // field by field (or `__copy__`)
        result = copyValue(emitExpr(operand), type);
    } else if (base->is(TypeKind::String)) {
        result = emitMovable(operand, nullptr, false); // immutable: sharing it is a copy
    } else if (base->is(TypeKind::Interface)) {        // copy the object; the itable stays right for it
        llvm::Value* pair = emitExpr(operand);
        llvm::Value* obj =
            builder_.CreateCall(runtime(Runtime::DeepCopy), {builder_.CreateExtractValue(pair, 0)}, "copy");
        result = builder_.CreateInsertValue(pair, obj, 0);
    } else if (base->is(TypeKind::List) || base->isMapOrSet() || base->is(TypeKind::Class)) {
        auto* name = dyn_cast<NameExpr>(operand);
        if (producesOwned(operand) || (name && movable(name, false))) {
            // Nothing else may see it: hand it over unless the runtime finds it shared.
            result = builder_.CreateCall(runtime(Runtime::TakeOrCopy), {emitMovable(operand, nullptr, false)}, "copy");
        } else {
            result = builder_.CreateCall(runtime(Runtime::DeepCopy), {emitExpr(operand)}, "copy");
        }
    } else if (type->is(TypeKind::Optional)) { // a view that might be `none`: a list that might be
        llvm::Value* view = emitExpr(operand);
        result = mapSome(view, type, builder_.getPtrTy(), [&](llvm::Value* v) { return copyView(v, base, operand); });
        return convert(result, checker_.types().optional(checker_.types().list(base->elem)), as);
    } else { // a view: copy its elements into a new list
        result = copyView(emitExpr(operand), type, operand);
    }
    return convert(result, type, as);
}

llvm::Value* IRGen::copyView(llvm::Value* view, const Type* type, Expr* operand) {
    sequence(view, type, location(operand->span)); // it must still fit its list
    llvm::Value* list = builder_.CreateCall(runtime(Runtime::ListCopyRange),
                                            {builder_.CreateExtractValue(view, 0), builder_.CreateExtractValue(view, 1),
                                             builder_.CreateExtractValue(view, 2)},
                                            "copy");
    const Type* elem = type->elem;
    if (!isCounted(elem) || elem->is(TypeKind::String)) return list;
    llvm::Value* deep = builder_.CreateCall(runtime(Runtime::DeepCopy), {list}, "copy"); // nested lists too
    emitRelease(list, type);
    return deep;
}

llvm::Value* IRGen::emitFreeze(llvm::Value* value, const Type* type) {
    if (!isCounted(type)) return value;
    if (isRecord(type)) return freezeStruct(value, type);
    if (type->is(TypeKind::Optional) && !isNullable(type))
        return mapSome(value, type, lower(type),
                       [&](llvm::Value* v) { return wrapSome(freezeStruct(v, type->elem), type); });
    if (type->is(TypeKind::Optional)) { // the runtime leaves `none` alone
        if (!isCounted(type)) return value;
        type = type->elem;
    }
    if (type->is(TypeKind::Interface)) {
        llvm::Value* obj = builder_.CreateCall(runtime(Runtime::Freeze), {builder_.CreateExtractValue(value, 0)});
        return builder_.CreateInsertValue(value, obj, 0, "frozen");
    }
    if (!type->is(TypeKind::List) && !type->isMapOrSet() && !type->is(TypeKind::Class))
        return value; // strings can't change; a final view is read-only
    return builder_.CreateCall(runtime(Runtime::Freeze), {value}, "frozen");
}

// ============================================================================
// Full expressions and scopes
// ============================================================================

IRGen::FullExpr::FullExpr(IRGen& gen) : gen_(gen), outer_(gen.fn_->temps) {
    gen.fn_->temps = &temps_;
    gen.fn_->fullExprs.push_back(this);
}

IRGen::FullExpr::~FullExpr() {
    if (!finished_) finish();
    gen_.fn_->temps = outer_;
    gen_.fn_->fullExprs.pop_back();
}

void IRGen::FullExpr::emitReleases() {
    for (auto it = temps_.rbegin(); it != temps_.rend(); ++it) gen_.emitRelease(it->value, it->type);
    if (gen_.fn_->fullExprs.front() == this) gen_.releaseLock(); // the statement is left
}

void IRGen::FullExpr::finish() {
    finished_ = true;
    if (gen_.blockOpen())
        for (auto it = temps_.rbegin(); it != temps_.rend(); ++it) gen_.emitRelease(it->value, it->type);
    temps_.clear();
    if (gen_.fn_->fullExprs.front() == this) gen_.releaseLock(); // the statement is done
}

void IRGen::pushScope() { fn_->scopes.emplace_back(); }

void IRGen::popScope() {
    releaseScopes(fn_->scopes.size() - 1);
    fn_->scopes.pop_back();
}

void IRGen::releaseScopes(size_t from) {
    for (size_t i = fn_->scopes.size(); i-- > from;) {
        if (!blockOpen()) return;                      // a `finally` returned, raised or left a loop
        if (llvm::Value* group = fn_->scopes[i].group) // wait for the block's threads first
            builder_.CreateCall(runtime(Runtime::GroupExit), {group});
        if (llvm::Value* mark = fn_->scopes[i].lockedFrom) // a `lock` block's: before its objects go
            builder_.CreateCall(runtime(Runtime::LockReleaseTo), {mark});
        emitScopeExits(i);
        std::vector<Counted>& slots = fn_->scopes[i].slots;
        for (auto it = slots.rbegin(); it != slots.rend(); ++it)
            emitRelease(builder_.CreateLoad(lower(it->type), it->value), it->type);
        std::vector<Timer>& timers = fn_->scopes[i].timers;
        for (auto it = timers.rbegin(); it != timers.rend(); ++it)
            builder_.CreateCall(runtime(Runtime::PerfRecord),
                                {it->site, builder_.CreateLoad(builder_.getInt64Ty(), it->start)});
        if (fn_->scopes[i].finally) emitFinally(i);
        if (fn_->scopes[i].region && blockOpen()) builder_.CreateCall(runtime(Runtime::RegionExit), {});
    }
}

void IRGen::initVariable(Symbol* sym, llvm::Value* value) {
    llvm::Value* slot = slotFor(sym);
    builder_.CreateStore(value, slot);
    if (!isCounted(sym->type) || fn_->owned.count(sym)) return; // a loop variable: registered once
    fn_->owned.insert(sym);
    fn_->scopes.back().slots.push_back({slot, sym->type});
}

void IRGen::bindToSubject(Symbol* sym, llvm::Value* value, const Type* type) {
    const Lifetimes& lt = fn_->lifetimes;
    if (isCounted(type) && (lt.reassigned.count(sym) || lt.refPassed.count(sym))) {
        emitRetain(value, type);
        initVariable(sym, value);
        return;
    }
    builder_.CreateStore(value, slotFor(sym)); // not in `owned`: never released or moved from
}

// ============================================================================
// Lifetimes: which variables are replaced, passed as `ref`, and where each is last used
// ============================================================================

namespace {

/// Walks a function body in evaluation order. A use is a variable's last if no use comes
/// after it in the source and it isn't inside a loop the variable was declared outside of
/// (the next iteration would read it again).
class LifetimeWalker {
public:
    explicit LifetimeWalker(IRGen::Lifetimes& out) : out_(out) {}

    void declare(const Symbol* sym) { declaredAt_[sym] = loops_; }

    void finish() {
        for (auto [sym, use] : last_) {
            auto declared = declaredAt_.find(sym);
            if (declared != declaredAt_.end() && loopsAt_[use] == declared->second) out_.lastUses.insert(use);
        }
    }

    void block(BlockStmt* b) {
        if (b)
            for (Stmt* s : b->stmts) stmt(s);
    }

    void stmt(Stmt* s) {
        switch (s->kind()) {
        case NodeKind::Block: return block(cast<BlockStmt>(s));
        case NodeKind::ExprStmt: return expr(cast<ExprStmt>(s)->expr);
        case NodeKind::DelStmt:
            for (Expr* t : cast<DelStmt>(s)->targets) expr(t);
            return;
        case NodeKind::AssignStmt: {
            auto* a = cast<AssignStmt>(s);
            if (auto* name = dyn_cast<NameExpr>(a->target)) {
                if (a->op) use(name); // `x += v` reads x first
                expr(a->value);
                if (a->declares)
                    declare(a->declared);
                else
                    out_.reassigned.insert(name->symbol);
            } else {
                expr(a->target);
                expr(a->value);
            }
            return;
        }
        case NodeKind::VarDeclStmt: {
            auto* d = cast<VarDeclStmt>(s);
            if (d->init) expr(d->init);
            declare(d->symbol);
            return;
        }
        case NodeKind::UnpackStmt: {
            auto* u = cast<UnpackStmt>(s);
            expr(u->value);
            for (UnpackTarget& t : u->targets) {
                if (!t.symbol) continue;
                if (t.declares)
                    declare(t.symbol);
                else
                    out_.reassigned.insert(t.symbol);
            }
            return;
        }
        case NodeKind::TryStmt: {
            auto* t = cast<TryStmt>(s);
            block(t->body);
            for (ExceptClause& c : t->excepts) {
                if (c.symbol) declare(c.symbol);
                block(c.body);
            }
            return block(t->finallyBody);
        }
        case NodeKind::RaiseStmt: return expr(cast<RaiseStmt>(s)->value);
        case NodeKind::IfStmt: {
            auto* i = cast<IfStmt>(s);
            for (CondBlock& b : i->branches) {
                expr(b.cond);
                block(b.body);
            }
            return block(i->elseBody);
        }
        case NodeKind::WhileStmt: {
            auto* w = cast<WhileStmt>(s);
            ++loops_; // the condition runs every iteration
            expr(w->cond);
            block(w->body);
            --loops_;
            return;
        }
        case NodeKind::ForStmt: {
            auto* f = cast<ForStmt>(s);
            expr(f->iterable); // evaluated once, before the loop
            ++loops_;
            for (ForBinding& b : f->bindings) declare(b.symbol);
            block(f->body);
            --loops_;
            return;
        }
        case NodeKind::ReturnStmt:
            if (Expr* v = cast<ReturnStmt>(s)->value) expr(v);
            return;
        case NodeKind::MatchStmt: {
            auto* m = cast<MatchStmt>(s);
            expr(m->subject);
            for (MatchCase& c : m->cases) {
                if (auto* name = dyn_cast<NamePattern>(c.pattern); name && !name->isConstant) declare(name->symbol);
                block(c.body);
            }
            return;
        }
        case NodeKind::WithStmt: // `with perftime(...)` (constant labels) or `with buf = alloc[T](n):`
            for (WithItem& item : cast<WithStmt>(s)->items) {
                expr(item.value);
                if (item.symbol) declare(item.symbol);
            }
            return block(cast<WithStmt>(s)->body);
        case NodeKind::UnsafeStmt: return block(cast<UnsafeStmt>(s)->body);
        case NodeKind::DeferStmt: // runs at the block's end: none of its uses can be a last one
            ++loops_;
            stmt(cast<DeferStmt>(s)->body);
            --loops_;
            return;
        case NodeKind::AssertStmt: {
            auto* a = cast<AssertStmt>(s);
            expr(a->cond);
            if (a->message) expr(a->message);
            return;
        }
        default: return; // nothing else reaches code generation
        }
    }

    void expr(Expr* e) {
        switch (e->kind()) {
        case NodeKind::Name: return use(cast<NameExpr>(e));
        case NodeKind::ListLiteral:
            for (Expr* x : cast<ListLiteralExpr>(e)->elements) expr(x);
            return;
        case NodeKind::MapLiteral: {
            auto* map = cast<MapLiteralExpr>(e);
            for (size_t i = 0; i < map->keys.size(); ++i) {
                expr(map->keys[i]);
                expr(map->values[i]);
            }
            return;
        }
        case NodeKind::SetLiteral:
            for (Expr* x : cast<SetLiteralExpr>(e)->elements) expr(x);
            return;
        case NodeKind::Unary: return expr(cast<UnaryExpr>(e)->operand);
        case NodeKind::Binary: expr(cast<BinaryExpr>(e)->lhs); return expr(cast<BinaryExpr>(e)->rhs);
        case NodeKind::CompareChain:
            for (Expr* x : cast<CompareChainExpr>(e)->operands) expr(x);
            return;
        case NodeKind::Call: {
            auto* call = cast<CallExpr>(e);
            if (auto* member = dyn_cast<MemberExpr>(call->callee)) expr(member->base);
            for (size_t k : call->argOrder()) { // as codegen evaluates them
                CallArg& a = call->args[k];
                if (auto* name = dyn_cast<NameExpr>(a.value); name && a.isRef) out_.refPassed.insert(name->symbol);
                expr(a.value);
            }
            return;
        }
        case NodeKind::Index:
            expr(cast<IndexExpr>(e)->base);
            for (Expr* x : cast<IndexExpr>(e)->indices) expr(x);
            return;
        case NodeKind::Slice: {
            auto* slice = cast<SliceExpr>(e);
            expr(slice->base);
            if (slice->start) expr(slice->start);
            if (slice->stop) expr(slice->stop);
            return;
        }
        case NodeKind::Member: return expr(cast<MemberExpr>(e)->base);
        case NodeKind::Copy: return expr(cast<CopyExpr>(e)->operand);
        default: forEachChild(e, [&](Expr* x) { expr(x); }); return; // tuples, `try`; literals have none
        }
    }

private:
    void use(const NameExpr* name) {
        last_[name->symbol] = name;
        loopsAt_[name] = loops_;
    }

    IRGen::Lifetimes& out_;
    size_t loops_ = 0;
    std::unordered_map<const Symbol*, const NameExpr*> last_;
    std::unordered_map<const NameExpr*, size_t> loopsAt_;
    std::unordered_map<const Symbol*, size_t> declaredAt_;
};

} // namespace

IRGen::Lifetimes IRGen::analyzeLifetimes(FuncDecl* fn) {
    Lifetimes result;
    LifetimeWalker walker(result);
    for (const Param& p : fn->params) walker.declare(p.symbol);
    walker.block(fn->body);
    walker.finish();
    return result;
}

} // namespace alder
