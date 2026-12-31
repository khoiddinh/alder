// Errors (§12): `raise`, `try`, `try?`, `try:`/`except`/`finally`.
//
// A function with `raises` returns `{value, Error*}` (just the `Error*` for `void`): null for
// success, else the error object, which the caller owns. After each call to such a function
// one branch checks the error. Raising goes to the innermost handler in the function (a
// `try:` block with `except` clauses, or a `try?`), else out of the function; either way it
// leaves what it passes like `return` does: the current full expressions' temporaries are
// released, then the scopes' variables, running each `finally` on the way. The type checker
// made sure every error is handled, so code generation never has to check.
//
// A `finally` block is emitted once for each way out of its `try` statement (falling off the
// end, `return`, `break`, `continue`, an error), wherever that path leaves the statement's scope.
#include "codegen/IRGen.h"

#include <llvm/IR/MDBuilder.h>

namespace alder {

using llvm::cast;
using llvm::dyn_cast;
using llvm::isa;

namespace {
constexpr unsigned kHeaderType = 3; // field number in alder.header: the type (class) info
} // namespace

llvm::Type* IRGen::returnType(const Signature& sig) {
    llvm::Type* value = lower(sig.ret);
    if (sig.raises.empty()) return value;
    if (value->isVoidTy()) return builder_.getPtrTy();
    return llvm::StructType::get(context_, {value, builder_.getPtrTy()});
}

llvm::Value* IRGen::checkRaised(llvm::Value* result) {
    // A raising function returns a struct {value, error}, or just the error for `void`.
    bool valued = result->getType()->isStructTy();
    llvm::Value* err = valued ? builder_.CreateExtractValue(result, 1, "err") : result;
    llvm::Value* value = valued ? builder_.CreateExtractValue(result, 0, "value") : nullptr;
    llvm::BasicBlock* raised = newBlock("raised");
    llvm::BasicBlock* ok = newBlock("ok");
    llvm::MDBuilder weights(context_);
    builder_.CreateCondBr(builder_.CreateIsNotNull(err), raised, ok, weights.createUnlikelyBranchWeights());
    enter(raised);
    emitRaise(err);
    enter(ok);
    return value;
}

void IRGen::emitRaise(llvm::Value* err) {
    const Handler* target = fn_->handlers.empty() ? nullptr : &fn_->handlers.back();
    size_t exprDepth = target ? target->fullExprDepth : 0;
    // Leaving a `region:`: an error made in its arena is copied out before the arena goes.
    for (size_t i = target ? target->scopeDepth : 0; i < fn_->scopes.size(); ++i)
        if (fn_->scopes[i].region) {
            err = builder_.CreateCall(runtime(Runtime::RegionRescue), {err}, "err");
            break;
        }
    for (size_t i = fn_->fullExprs.size(); i-- > exprDepth;) fn_->fullExprs[i]->emitReleases();
    if (target) {
        Handler h = *target; // releaseScopes may emit `finally` blocks, which change the handlers
        releaseScopes(h.scopeDepth);
        if (!blockOpen()) return;
        builder_.CreateStore(err, h.errSlot);
        builder_.CreateBr(h.dispatch);
        return;
    }
    if (!fn_->raises) {
        // Only an `except` dispatch gets here: errors its clauses don't match, which the type
        // checker proved can't happen (everything the block raises is caught).
        builder_.CreateUnreachable();
        return;
    }
    releaseScopes(0);
    if (!blockOpen()) return;
    releaseLock();
    llvm::Type* ret = fn_->fn->getReturnType();
    if (ret->isStructTy())
        builder_.CreateRet(builder_.CreateInsertValue(llvm::PoisonValue::get(ret), err, 1));
    else
        builder_.CreateRet(err);
}

void IRGen::emitRet(llvm::Value* value) {
    releaseLock();
    llvm::Type* ret = fn_->fn->getReturnType();
    if (!fn_->raises) {
        if (value)
            builder_.CreateRet(value);
        else
            builder_.CreateRetVoid();
        return;
    }
    llvm::Value* none = llvm::ConstantPointerNull::get(builder_.getPtrTy());
    if (!value) {
        builder_.CreateRet(none);
        return;
    }
    llvm::Value* pair = builder_.CreateInsertValue(llvm::PoisonValue::get(ret), value, 0);
    builder_.CreateRet(builder_.CreateInsertValue(pair, none, 1));
}

void IRGen::emitRaiseStmt(RaiseStmt* stmt) {
    llvm::Value* err;
    {
        FullExpr full(*this);
        err = emitOwned(stmt->value, nullptr);
    }
    if (blockOpen()) emitRaise(err);
}

llvm::Value* IRGen::isInstance(llvm::Value* err, const Symbol* cls) {
    llvm::Value* info =
        builder_.CreateLoad(builder_.getPtrTy(), builder_.CreateStructGEP(headerTy_, err, kHeaderType), "class_info");
    // The whole program is known: compare with the class and each of its subclasses.
    llvm::Value* match = builder_.getFalse();
    std::vector<const Symbol*> pending{cls};
    while (!pending.empty()) {
        const Symbol* c = pending.back();
        pending.pop_back();
        const ClassLayout& layout = layoutOf(c);
        match = builder_.CreateOr(match, builder_.CreateICmpEQ(info, layout.info));
        pending.insert(pending.end(), layout.subclasses.begin(), layout.subclasses.end());
    }
    return match;
}

void IRGen::emitTry(TryStmt* stmt) {
    pushScope(); // the statement's: leaving it, any way at all, runs `finally`
    fn_->scopes.back().finally = stmt->finallyBody;
    fn_->scopes.back().loop = fn_->loop;
    bool catches = !stmt->excepts.empty();
    llvm::BasicBlock* dispatch = catches ? newBlock("try.dispatch") : nullptr;
    llvm::AllocaInst* errSlot = catches ? createSlot(builder_.getPtrTy(), "err") : nullptr;
    llvm::BasicBlock* end = newBlock("try.end");

    if (catches) fn_->handlers.push_back({fn_->scopes.size(), fn_->fullExprs.size(), dispatch, errSlot});
    emitBlock(stmt->body);
    if (catches) fn_->handlers.pop_back();
    if (blockOpen()) builder_.CreateBr(end);

    if (catches) {
        // The first clause naming the error's class (or a base class) takes it; with none, it
        // goes on out, through `finally`.
        enter(dispatch);
        llvm::Value* err = builder_.CreateLoad(builder_.getPtrTy(), errSlot, "err");
        for (ExceptClause& c : stmt->excepts) {
            llvm::Value* matches = c.catchAll ? builder_.getTrue() : builder_.getFalse(); // `except e:` takes any
            if (!c.catchAll)
                for (const Type* t : c.caught) matches = builder_.CreateOr(matches, isInstance(err, t->decl));
            llvm::BasicBlock* body = newBlock("except");
            llvm::BasicBlock* next = newBlock("except.next");
            builder_.CreateCondBr(matches, body, next);
            enter(body);
            pushScope(); // the binding's
            if (c.symbol)
                initVariable(c.symbol, err); // `as e` owns the error
            else
                builder_.CreateCall(refCountFunction(false), {err});
            emitBlock(c.body);
            popScope();
            if (blockOpen()) builder_.CreateBr(end);
            enter(next);
        }
        emitRaise(err);
    }
    enter(end);
    popScope(); // runs `finally` on the way out of the statement
}

llvm::Value* IRGen::emitTryExpr(TryExpr* expr) {
    if (!expr->optional) return emitRaw(expr->operand); // errors go to the handler or the caller
    // `try? x`: the operand is a full expression of its own, so on an error its temporaries
    // can be released before giving `none`. The value comes out owned.
    const Type* inner = expr->operand->type;
    bool isVoid = inner->is(TypeKind::Void);
    llvm::BasicBlock* failed = newBlock("try.failed");
    llvm::BasicBlock* end = newBlock("try.end");
    llvm::AllocaInst* errSlot = createSlot(builder_.getPtrTy(), "err");
    fn_->handlers.push_back({fn_->scopes.size(), fn_->fullExprs.size(), failed, errSlot});
    llvm::Value* value;
    {
        FullExpr full(*this);
        value = isVoid ? (emitRaw(expr->operand), builder_.getTrue()) : emitOwned(expr->operand, expr->type);
        full.finish();
    }
    fn_->handlers.pop_back();
    llvm::BasicBlock* succeeded = builder_.GetInsertBlock();
    builder_.CreateBr(end);
    enter(failed);
    builder_.CreateCall(refCountFunction(false), {builder_.CreateLoad(builder_.getPtrTy(), errSlot, "err")});
    builder_.CreateBr(end);
    enter(end);
    llvm::Type* type = lower(expr->type);
    llvm::PHINode* result = builder_.CreatePHI(type, 2, "try");
    result->addIncoming(value, succeeded);
    result->addIncoming(llvm::Constant::getNullValue(type), failed); // `none`, or `false` for void
    return result;
}

llvm::Value* IRGen::emitParse(llvm::Value* text, const Type* to) {
    llvm::Value* out;
    llvm::Value* message;
    if (to->is(TypeKind::Float)) {
        out = createSlot(builder_.getDoubleTy(), "parsed");
        message = builder_.CreateCall(runtime(Runtime::ParseFloat), {text, out}, "message");
    } else {
        out = createSlot(builder_.getInt64Ty(), "parsed");
        message = builder_.CreateCall(runtime(Runtime::ParseInt),
                                      {text, builder_.getInt32(to->bits), builder_.getInt32(to->isSigned ? 1 : 0), out},
                                      "message");
    }
    llvm::BasicBlock* bad = newBlock("parse.bad");
    llvm::BasicBlock* ok = newBlock("parse.ok");
    llvm::MDBuilder weights(context_);
    builder_.CreateCondBr(builder_.CreateIsNotNull(message), bad, ok, weights.createUnlikelyBranchWeights());
    enter(bad);
    const ClassLayout& valueError = layoutOf(checker_.valueErrorType()->decl);
    llvm::Value* err = builder_.CreateCall(valueError.ctor, {message}, "err");
    builder_.CreateCall(refCountFunction(false), {message}); // the error keeps its own count
    emitRaise(err);
    enter(ok);
    if (to->is(TypeKind::Float)) {
        llvm::Value* value = builder_.CreateLoad(builder_.getDoubleTy(), out, "value");
        return to->bits == 32 ? builder_.CreateFPTrunc(value, builder_.getFloatTy(), "value") : value;
    }
    llvm::Value* value = builder_.CreateLoad(builder_.getInt64Ty(), out, "value");
    return builder_.CreateTrunc(value, lower(to), "value"); // the runtime checked the range
}

void IRGen::emitFinally(size_t index) {
    // The `finally` runs where the scopes inside it are already left, so it sees only those
    // outside, and nothing it does (an error, `break`) may touch the ones it's leaving.
    Scope scope = fn_->scopes[index];
    std::vector<Scope> scopes = fn_->scopes;
    std::vector<Handler> handlers = fn_->handlers;
    std::vector<FullExpr*> fullExprs = fn_->fullExprs;
    std::vector<Counted>* temps = fn_->temps;
    LoopTargets* loop = fn_->loop;

    fn_->scopes.resize(index);
    while (!fn_->handlers.empty() && fn_->handlers.back().scopeDepth > index) fn_->handlers.pop_back();
    fn_->fullExprs.clear();
    fn_->temps = nullptr;
    fn_->loop = scope.loop;
    emitBlock(scope.finally);

    fn_->scopes = std::move(scopes);
    fn_->handlers = std::move(handlers);
    fn_->fullExprs = std::move(fullExprs);
    fn_->temps = temps;
    fn_->loop = loop;
}

} // namespace alder
