// Threads (§22): `spawn`, thread handles, channels, `with threads:` and `with x:`, and the
// automatic locking of shared objects. The runtime side, and how sharing and the lock work,
// is described in runtime/thread.c.
//
// `spawn f(a, b)` evaluates the function to call (a method is looked up on its receiver here)
// and the arguments on this thread, into a closure: {target, self?, args...}, each argument
// with a count of its own and shared (a `copy` argument is the thread's own instead). A
// trampoline per spawn site, `run(env, result)`, makes the call on the new thread, stores
// the result in the handle, releases the arguments the callee doesn't own and returns the
// error the function raised (or null), which `join()` raises again.
//
// Locking. In a program that spawns, every read or write of a heap object's contents (a
// field, an element, a length, a map or set operation) and of a global first checks the
// object's flags; for a shared object that isn't frozen it takes the shared-access lock
// (`lockIfShared`), which the outermost full expression gives back when it ends (also on
// the way out of an error). A program that never spawns gets none of this.
#include "codegen/IRGen.h"

#include <llvm/IR/MDBuilder.h>
#include <llvm/Support/SaveAndRestore.h>

namespace alder {

using llvm::cast;
using llvm::dyn_cast;
using llvm::isa;

namespace {
constexpr uint32_t kKindThread = 9, kKindChannel = 10;
constexpr uint32_t kObjShared = 1u << 1, kObjFrozen = 1u << 2, kObjImmortal = 1u << 3;
} // namespace

// ============================================================================
// Spawning
// ============================================================================

llvm::Constant* IRGen::threadTypeInfo(const Type* type) {
    auto it = typeInfos_.find(type);
    if (it != typeInfos_.end()) return it->second;
    const Type* elem = type->elem;
    bool isVoid = elem->is(TypeKind::Void);
    int64_t elemSize = isVoid ? 0 : static_cast<int64_t>(sizeOf(lower(elem)));
    llvm::Constant* elemInfo = isVoid ? llvm::ConstantPointerNull::get(builder_.getPtrTy()) : elementTypeInfo(elem);
    uint32_t kind = type->is(TypeKind::Thread) ? kKindThread : kKindChannel;
    llvm::Constant* value = llvm::ConstantStruct::get(
        typeInfoTy_, {cString(type->str()), builder_.getInt32(kind), builder_.getInt32(0), builder_.getInt64(elemSize),
                      elemInfo, builder_.getInt32(0), builder_.getInt32(0)});
    auto* g = new llvm::GlobalVariable(*module_, typeInfoTy_, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
                                       value, "alder.type." + type->str());
    return typeInfos_[type] = g;
}

void IRGen::shareValue(llvm::Value* value, const Type* type) {
    if (!isCounted(type)) return;
    forEachRef(value, type, true, [&](llvm::Value* ref, bool) { builder_.CreateCall(runtime(Runtime::Share), {ref}); });
}

llvm::Value* IRGen::emitSpawn(SpawnExpr* spawn) {
    CallExpr* call = spawn->call;
    // What to call: a function, or a method looked up on its receiver now.
    FuncDecl* fn = call->instance;
    llvm::Value* target = nullptr;
    llvm::Value* self = nullptr; // the receiver: an object, or a struct value
    const Type* selfType = nullptr;
    if (auto* member = dyn_cast<MemberExpr>(call->callee)) {
        if (Symbol* s = member->staticMember) {
            if (!fn) fn = cast<FuncDecl>(s->decl);
            target = functions_.at(fn);
        } else {
            selfType = member->base->type;
            self = emitExpr(member->base);
            if (selfType->is(TypeKind::Interface)) {
                auto* idecl = cast<InterfaceDecl>(selfType->decl->decl);
                unsigned index = 0;
                while (idecl->methods[index]->name != member->member) ++index;
                fn = idecl->methods[index];
                llvm::Value* itable = builder_.CreateExtractValue(self, 1, "itable");
                target = builder_.CreateLoad(builder_.getPtrTy(),
                                             builder_.CreateConstInBoundsGEP1_32(builder_.getPtrTy(), itable, index));
                self = builder_.CreateExtractValue(self, 0, "obj");
                selfType = nullptr; // just the object: counted as a plain reference below
            } else {
                if (!fn) fn = cast<FuncDecl>(selfType->decl->findMember(member->member)->decl);
                target = call->instance || selfType->isStruct() ? static_cast<llvm::Value*>(functions_.at(fn))
                                                                : methodTarget(self, selfType->decl, fn);
            }
        }
    } else if (!fn) {
        fn = cast<FuncDecl>(cast<NameExpr>(call->callee)->symbol->decl);
    }
    if (!target) target = functions_.at(fn);
    const Signature& sig = checker_.signature(fn);
    bool method = self != nullptr;
    bool structSelf = selfType && selfType->isStruct(); // passed by address: the closure keeps the value

    // The arguments, evaluated as for a call: borrowed, or (for `copy` parameters) the
    // thread's own copies, temporaries until the closure takes them.
    std::vector<llvm::Value*> values(call->args.size()); // evaluated in the order written
    for (size_t k : call->argOrder()) {
        Expr* arg = call->args[k].value;
        const Type* paramType = sig.params[k];
        if (sig.modes[k] == ParamMode::Copy && isCounted(paramType)) {
            values[k] = emitCopyOf(arg, paramType);
            addTemp(values[k], paramType);
        } else {
            values[k] = emitExprAs(arg, paramType);
        }
    }

    // The closure: {target, self?, args...}. What it holds has counts of its own, shared but
    // for `copy` arguments, which the new thread takes over.
    std::vector<llvm::Type*> fields{builder_.getPtrTy()};
    if (method) fields.push_back(structSelf ? lower(selfType) : builder_.getPtrTy());
    for (const Type* p : sig.params) fields.push_back(lower(p));
    auto* envTy = llvm::StructType::get(context_, fields);
    llvm::Value* spawnRec =
        builder_.CreateCall(runtime(Runtime::SpawnBegin), {builder_.getInt64(sizeOf(envTy))}, "spawn");
    llvm::Value* env = builder_.CreateCall(runtime(Runtime::SpawnEnv), {spawnRec}, "env");
    builder_.CreateStore(target, builder_.CreateStructGEP(envTy, env, 0));
    unsigned first = 1;
    if (method) {
        if (structSelf) {
            emitRetain(self, selfType);
            shareValue(self, selfType);
        } else {
            builder_.CreateCall(refCountFunction(true), {self});
            builder_.CreateCall(runtime(Runtime::Share), {self});
        }
        builder_.CreateStore(self, builder_.CreateStructGEP(envTy, env, 1));
        first = 2;
    }
    for (size_t k = 0; k < values.size(); ++k) {
        const Type* paramType = sig.params[k];
        llvm::Value* value = values[k];
        if (sig.modes[k] == ParamMode::Copy && isCounted(paramType)) {
            std::erase_if(*fn_->temps, [&](const Counted& c) { return c.value == value; }); // the closure's now
            forEachRef(value, paramType, true, [&](llvm::Value* ref, bool) {
                builder_.CreateCall(runtime(Runtime::SpawnCopyArg), {spawnRec, ref});
            });
        } else if (isCounted(paramType)) {
            emitRetain(value, paramType);
            shareValue(value, paramType);
        }
        builder_.CreateStore(value, builder_.CreateStructGEP(envTy, env, first + static_cast<unsigned>(k)));
    }

    // run(env, result): on the new thread.
    llvm::Function* run = helperFunction(
        "alder.spawn." + std::to_string(spawnSites_++),
        llvm::FunctionType::get(builder_.getPtrTy(), {builder_.getPtrTy(), builder_.getPtrTy()}, false),
        [&](llvm::Function* f) {
            llvm::Value* envArg = f->getArg(0);
            llvm::Value* resultArg = f->getArg(1);
            llvm::Value* fnPtr = builder_.CreateLoad(builder_.getPtrTy(), builder_.CreateStructGEP(envTy, envArg, 0));
            std::vector<llvm::Value*> args;
            std::vector<Counted> owned; // released after the call
            if (method) {
                llvm::Value* slot = builder_.CreateStructGEP(envTy, envArg, 1);
                if (structSelf) {
                    args.push_back(slot); // `self` by address
                    owned.push_back({builder_.CreateLoad(lower(selfType), slot), selfType});
                } else {
                    llvm::Value* obj = builder_.CreateLoad(builder_.getPtrTy(), slot, "self");
                    args.push_back(obj);
                    owned.push_back({obj, nullptr});
                }
            }
            for (size_t k = 0; k < sig.params.size(); ++k) {
                const Type* paramType = sig.params[k];
                llvm::Value* slot = builder_.CreateStructGEP(envTy, envArg, first + static_cast<unsigned>(k));
                llvm::Value* value = builder_.CreateLoad(lower(paramType), slot);
                args.push_back(byPointer(paramType, sig.modes[k]) ? slot : value);
                if (sig.modes[k] != ParamMode::Copy && isCounted(paramType)) owned.push_back({value, paramType});
            }
            llvm::Value* result = builder_.CreateCall(llvm::FunctionCallee(functionType(sig, method), fnPtr), args);
            llvm::Value* err = llvm::ConstantPointerNull::get(builder_.getPtrTy());
            if (!sig.raises.empty()) { // {value, error}, or just the error
                bool valued = result->getType()->isStructTy();
                err = valued ? builder_.CreateExtractValue(result, 1, "err") : result;
                result = valued ? builder_.CreateExtractValue(result, 0, "value") : nullptr;
            }
            if (result && !sig.ret->is(TypeKind::Void)) { // its count moves in (there's none after an error)
                llvm::BasicBlock* store = newBlock("store");
                llvm::BasicBlock* stored = newBlock("stored");
                builder_.CreateCondBr(builder_.CreateIsNull(err), store, stored);
                enter(store);
                builder_.CreateStore(result, resultArg);
                builder_.CreateBr(stored);
                enter(stored);
            }
            for (Counted& c : owned) {
                if (c.type)
                    emitRelease(c.value, c.type);
                else
                    builder_.CreateCall(refCountFunction(false), {c.value});
            }
            builder_.CreateRet(err);
        });
    return builder_.CreateCall(runtime(Runtime::SpawnStart),
                               {spawnRec, run, threadTypeInfo(spawn->type), builder_.getInt32(spawn->daemon ? 1 : 0)},
                               "thread");
}

llvm::Value* IRGen::emitJoin(CallExpr* call, MemberExpr* member) {
    llvm::Value* t = emitExpr(member->base);
    llvm::Value* result = builder_.CreateCall(runtime(Runtime::ThreadJoin), {t}, "result");
    if (!member->base->type->elems.empty()) { // the function's error, raised here
        llvm::Value* err = builder_.CreateCall(runtime(Runtime::ThreadError), {t}, "err");
        llvm::BasicBlock* raised = newBlock("raised");
        llvm::BasicBlock* ok = newBlock("ok");
        builder_.CreateCondBr(builder_.CreateIsNotNull(err), raised, ok);
        enter(raised);
        emitRaise(err);
        enter(ok);
    }
    if (call->type->is(TypeKind::Void)) return nullptr;
    llvm::Value* value = builder_.CreateLoad(lower(call->type), result, "joined");
    if (isCounted(call->type)) emitRetain(value, call->type); // the handle keeps its own
    return value;
}

llvm::Value* IRGen::emitThreadDone(MemberExpr* member) {
    llvm::Value* t = emitExpr(member->base);
    llvm::Value* done = builder_.CreateCall(runtime(Runtime::ThreadDone), {t});
    return builder_.CreateICmpNE(done, builder_.getInt32(0), "done");
}

// ============================================================================
// Channels
// ============================================================================

llvm::Value* IRGen::emitChannelNew(const Type* type) {
    return builder_.CreateCall(runtime(Runtime::ChannelNew), {threadTypeInfo(type)}, "channel");
}

llvm::Value* IRGen::emitChannelRecv(llvm::Value* ch, const Type* elem, llvm::Value** ok) {
    llvm::AllocaInst* out = createSlot(lower(elem), "recv.slot");
    llvm::Value* got = builder_.CreateCall(runtime(Runtime::ChannelRecv), {ch, out});
    *ok = builder_.CreateICmpNE(got, builder_.getInt32(0), "received");
    return builder_.CreateLoad(lower(elem), out, "received.value");
}

llvm::Value* IRGen::emitChannelMethod(CallExpr* call, MemberExpr* member) {
    const Type* type = member->base->type;
    llvm::Value* ch = emitExpr(member->base);
    if (member->member == "send") {
        llvm::Value* value = emitOwned(call->args[0].value, type->elem); // its count moves into the channel
        builder_.CreateCall(runtime(Runtime::ChannelSend), {ch, spill(value, "sent"), location(call->span)});
        return nullptr;
    }
    if (member->member == "close") {
        builder_.CreateCall(runtime(Runtime::ChannelClose), {ch});
        return nullptr;
    }
    // recv(): the value, or `none` once the channel is closed and empty.
    llvm::Value* ok;
    llvm::Value* value = emitChannelRecv(ch, type->elem, &ok);
    return builder_.CreateSelect(ok, wrapSome(value, call->type), llvm::Constant::getNullValue(lower(call->type)),
                                 "recv");
}

void IRGen::emitChannelLoop(ForStmt* stmt) {
    // `for x in ch`: receive until the channel is closed and empty.
    pushScope(); // holds the channel for the whole loop
    llvm::Value* ch = emitHeld(stmt->iterable, "for.channel");
    const Type* elem = stmt->iterable->type->elem;
    llvm::BasicBlock* head = newBlock("chan.next");
    llvm::BasicBlock* body = newBlock("chan.body");
    llvm::BasicBlock* end = newBlock("chan.end");
    builder_.CreateBr(head);
    enter(head);
    quiescent(); // each step
    llvm::Value* ok;
    llvm::Value* value = emitChannelRecv(ch, elem, &ok);
    builder_.CreateCondBr(ok, body, end);
    enter(body);
    LoopTargets targets{end, head, fn_->scopes.size()};
    llvm::SaveAndRestore loop(fn_->loop, &targets);
    pushScope();
    initVariable(stmt->bindings[0].symbol, value); // owned; released at the end of each iteration
    emitBlock(stmt->body);
    popScope();
    if (blockOpen()) builder_.CreateBr(head);
    enter(end);
    popScope();
}

// ============================================================================
// `with threads:` and `lock x:`
// ============================================================================

void IRGen::emitWithThreads(WithStmt* stmt) {
    pushScope();
    fn_->scopes.back().group = builder_.CreateCall(runtime(Runtime::GroupEnter), {}, "group");
    emitBlock(stmt->body);
    popScope(); // waits for the block's threads, however it's left
}

void IRGen::emitLock(WithStmt* stmt) {
    // `lock a, b:`: the shared objects among them are locked for writing, in address order,
    // until the block is left. (Objects no other thread can see need no lock.)
    pushScope();
    if (!threaded_) {
        {
            FullExpr full(*this);
            for (WithItem& item : stmt->items) emitExpr(item.value);
        }
        emitBlock(stmt->body);
        popScope();
        return;
    }
    std::vector<llvm::Value*> objs;
    {
        FullExpr full(*this);
        for (WithItem& item : stmt->items) {
            // The block keeps a count of each, so the object outlives its lock.
            const Type* type = item.value->type;
            llvm::Value* value = emitOwned(item.value, type);
            llvm::AllocaInst* slot = createSlot(lower(type), "lock.obj");
            builder_.CreateStore(value, slot);
            fn_->scopes.back().slots.push_back({slot, type});
            forEachRef(value, type, false, [&](llvm::Value* ref, bool) { objs.push_back(ref); });
        }
        auto* arrayTy = llvm::ArrayType::get(builder_.getPtrTy(), objs.size());
        llvm::Value* array = createSlot(arrayTy, "lock.objs");
        for (size_t i = 0; i < objs.size(); ++i)
            builder_.CreateStore(objs[i],
                                 builder_.CreateConstInBoundsGEP2_32(arrayTy, array, 0, static_cast<unsigned>(i)));
        llvm::Value* mark = fn_->lockMark;
        full.finish(); // the statement's own locks go back first
        builder_.CreateCall(runtime(Runtime::LockBlock),
                            {array, builder_.getInt64(objs.size()), builder_.getInt32(stmt->lockFinal ? 0 : 1)});
        fn_->scopes.back().lockedFrom = mark;
    }
    llvm::SaveAndRestore inside(fn_->lockMark, lockDepth());
    emitBlock(stmt->body);
    popScope();
}

// ============================================================================
// Locking
// ============================================================================

llvm::Value* IRGen::lockDepth() {
    auto* depth = cast<llvm::GlobalVariable>(module_->getOrInsertGlobal("alder_lock_depth", builder_.getInt64Ty()));
    depth->setThreadLocal(true);
    return builder_.CreateLoad(builder_.getInt64Ty(), builder_.CreateThreadLocalAddress(depth), "lock.depth");
}

void IRGen::startLocking() {
    if (!threaded_) return;
    fn_->lockMark = lockDepth();
    quiescent();
}

void IRGen::quiescent() {
    if (!threaded_ || !fn_ || !fn_->lockMark) return;
    // A countdown; the runtime announces the epoch (and now and then frees) when it runs out.
    // Checking in less often is still safe: it only holds frees back a little.
    llvm::Type* i32 = builder_.getInt32Ty();
    auto* countdown = cast<llvm::GlobalVariable>(module_->getOrInsertGlobal("alder_quiescent_countdown", i32));
    countdown->setThreadLocal(true);
    llvm::Value* at = builder_.CreateThreadLocalAddress(countdown);
    llvm::Value* left = builder_.CreateSub(builder_.CreateLoad(i32, at, "countdown"), builder_.getInt32(1));
    builder_.CreateStore(left, at);
    llvm::BasicBlock* call = newBlock("quiescent");
    llvm::BasicBlock* next = newBlock("quiescent.done");
    llvm::MDNode* rarely = llvm::MDBuilder(context_).createBranchWeights(1, 127);
    builder_.CreateCondBr(builder_.CreateICmpSLE(left, builder_.getInt32(0)), call, next, rarely);
    enter(call);
    builder_.CreateCall(runtime(Runtime::Quiescent));
    builder_.CreateBr(next);
    enter(next);
}

bool IRGen::readsLockFree(const Type* type) {
    return type->isPlainScalar() || type->is(TypeKind::Ptr) || readsLockFreeRef(type);
}

bool IRGen::readsLockFreeRef(const Type* type) {
    return isCounted(type) && !type->is(TypeKind::Optional) && lower(type)->isPointerTy();
}

llvm::Value* IRGen::sharedTest(llvm::Value* obj, bool maybeNull) {
    // (flags & (SHARED | FROZEN)) == SHARED; null (`none`) is never shared.
    auto test = [&] {
        llvm::Value* flags =
            builder_.CreateLoad(builder_.getInt32Ty(), builder_.CreateStructGEP(headerTy_, obj, 4), "flags");
        llvm::Value* bits = builder_.CreateAnd(flags, builder_.getInt32(kObjShared | kObjFrozen));
        return builder_.CreateICmpEQ(bits, builder_.getInt32(kObjShared), "shared");
    };
    if (!maybeNull) return test();
    llvm::BasicBlock* from = builder_.GetInsertBlock();
    llvm::BasicBlock* check = newBlock("shared.check");
    llvm::BasicBlock* join = newBlock("shared.done");
    builder_.CreateCondBr(builder_.CreateIsNull(obj), join, check);
    enter(check);
    llvm::Value* is = test();
    llvm::BasicBlock* checked = builder_.GetInsertBlock();
    builder_.CreateBr(join);
    enter(join);
    llvm::PHINode* phi = builder_.CreatePHI(builder_.getInt1Ty(), 2, "shared");
    phi->addIncoming(builder_.getFalse(), from);
    phi->addIncoming(is, checked);
    return phi;
}

void IRGen::lockIfShared(llvm::Value* obj) {
    if (!threaded_) return;
    llvm::BasicBlock* take = newBlock("lock.take");
    llvm::BasicBlock* done = newBlock("lock.done");
    builder_.CreateCondBr(sharedTest(obj, true), take, done);
    enter(take);
    builder_.CreateCall(runtime(Runtime::Lock), {obj, builder_.getInt32(fn_->writes ? 1 : 0)});
    builder_.CreateBr(done);
    enter(done);
}

bool IRGen::isGlobalSlot(Symbol* sym) {
    auto it = slots_.find(sym);
    return it != slots_.end() && isa<llvm::GlobalVariable>(it->second);
}

void IRGen::lockGlobal(Symbol* sym) {
    // A `final` global can't change (and its value is frozen): read freely.
    if (threaded_ && sym->storage == Storage::Var)
        builder_.CreateCall(runtime(Runtime::LockGlobals), {builder_.getInt32(fn_ && fn_->writes ? 1 : 0)});
}

bool IRGen::writesShared(Stmt* stmt) {
    if (auto* unpack = dyn_cast<UnpackStmt>(stmt)) {
        for (UnpackTarget& t : unpack->targets)
            if (t.symbol && !t.declares && isGlobalSlot(t.symbol)) return true;
        return false;
    }
    auto* assign = cast<AssignStmt>(stmt);
    if (assign->declares) return false;
    if (auto* name = dyn_cast<NameExpr>(assign->target)) return isGlobalSlot(name->symbol);
    // Raw memory (`p[i] = x`, `p[i].x = y`) is no object's: the objects the statement reaches
    // it through are only read.
    Expr* target = assign->target;
    while (auto* m = dyn_cast<MemberExpr>(target)) {
        if (m->staticMember || !m->base->type || !m->base->type->isStruct()) break;
        target = m->base; // a field of a struct is part of where the struct is
    }
    if (auto* index = dyn_cast<IndexExpr>(target); index && index->base->type && index->base->type->is(TypeKind::Ptr))
        return false;
    return true; // an element or a field
}

void IRGen::setLockWrite(bool write) {
    auto* flag = cast<llvm::GlobalVariable>(module_->getOrInsertGlobal("alder_lock_write", builder_.getInt32Ty()));
    flag->setThreadLocal(true);
    builder_.CreateStore(builder_.getInt32(write ? 1 : 0), builder_.CreateThreadLocalAddress(flag));
}

void IRGen::releaseLock() {
    if (!threaded_ || !fn_ || !fn_->lockMark || !blockOpen()) return;
    llvm::BasicBlock* release = newBlock("unlock");
    llvm::BasicBlock* done = newBlock("unlock.done");
    builder_.CreateCondBr(builder_.CreateICmpUGT(lockDepth(), fn_->lockMark), release, done);
    enter(release);
    builder_.CreateCall(runtime(Runtime::LockReleaseTo), {fn_->lockMark});
    builder_.CreateBr(done);
    enter(done);
}

bool IRGen::lockFreeReads() const { return threaded_ && fn_ && fn_->lockMark && !fn_->writes; }

llvm::Value* IRGen::readGlobalLockFree(Symbol* sym, const Type* type, bool borrowed) {
    if (!lockFreeReads() || !readsLockFree(type) || sym->storage != Storage::Var || !isGlobalSlot(sym)) return nullptr;
    llvm::Value* slot = slots_.at(sym);
    llvm::Value* value = lockFreeRead(
        nullptr, [&] { return builder_.CreateLoad(lower(type), slot, sym->name); },
        isCounted(type) ? std::function<void(llvm::Value*)>([&](llvm::Value* v) { emitRetain(v, type); }) : nullptr,
        isCounted(type) ? std::function<void(llvm::Value*)>([&](llvm::Value* v) { emitRelease(v, type); }) : nullptr);
    if (borrowed && isCounted(type)) addTemp(value, type); // the count is the statement's
    return value;
}

llvm::Constant* IRGen::immortalObject() {
    if (immortal_) return immortal_;
    // Just a header, flagged immortal: counting it does nothing.
    llvm::Constant* header =
        llvm::ConstantStruct::get(headerTy_, {builder_.getInt64(1), llvm::ConstantPointerNull::get(builder_.getPtrTy()),
                                              llvm::ConstantPointerNull::get(builder_.getPtrTy()),
                                              llvm::ConstantPointerNull::get(builder_.getPtrTy()),
                                              builder_.getInt32(kObjImmortal), builder_.getInt32(0)});
    return immortal_ = new llvm::GlobalVariable(*module_, headerTy_, true, llvm::GlobalValue::PrivateLinkage, header,
                                                "alder.immortal");
}

llvm::Value* IRGen::lockFreeRead(llvm::Value* obj, const std::function<llvm::Value*()>& load,
                                 const std::function<void(llvm::Value*)>& own,
                                 const std::function<void(llvm::Value*)>& undo) {
    auto loadOwned = [&] {
        llvm::Value* v = load();
        if (own) own(v);
        return v;
    };
    llvm::BasicBlock* join = newBlock("read.done");
    std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> incoming;
    llvm::BasicBlock* versioned = newBlock("read.shared");
    if (obj) { // an object no other thread sees: just read it
        llvm::BasicBlock* plain = newBlock("read.plain");
        builder_.CreateCondBr(sharedTest(obj, false), versioned, plain);
        enter(plain);
        incoming.push_back({loadOwned(), builder_.GetInsertBlock()});
        builder_.CreateBr(join);
    } else {
        builder_.CreateBr(versioned);
    }
    enter(versioned);
    llvm::Value* word =
        obj ? builder_.CreateStructGEP(headerTy_, obj, 5, "lock.word")
            : static_cast<llvm::Value*>(module_->getOrInsertGlobal("alder_globals_lock", builder_.getInt32Ty()));
    llvm::BasicBlock* retry = newBlock("read.try");
    builder_.CreateBr(retry);
    enter(retry);
    llvm::LoadInst* before = builder_.CreateLoad(builder_.getInt32Ty(), word, "version");
    before->setAtomic(llvm::AtomicOrdering::Acquire);
    before->setAlignment(llvm::Align(4));
    llvm::BasicBlock* busy = newBlock("read.busy");
    llvm::BasicBlock* attempt = newBlock("read.attempt");
    builder_.CreateCondBr(builder_.CreateTrunc(before, builder_.getInt1Ty(), "writing"), busy, attempt);

    // A writer has it: wait, or (holding it, or other locks) read under a lock.
    enter(busy);
    llvm::Value* held = builder_.CreateCall(runtime(Runtime::ReadWait), {word});
    llvm::BasicBlock* locked = newBlock("read.locked");
    builder_.CreateCondBr(builder_.CreateICmpNE(held, builder_.getInt32(0)), locked, retry);
    enter(locked);
    incoming.push_back({loadOwned(), builder_.GetInsertBlock()});
    builder_.CreateBr(join);

    // The read, then the version again. The loads may race with a writer (their values are
    // only used once the version shows none was at work), so race detection skips them.
    enter(attempt);
    llvm::Value* value = load();
    llvm::MDNode* noSanitize = llvm::MDNode::get(context_, {});
    for (llvm::Instruction& inst : *builder_.GetInsertBlock())
        if (isa<llvm::LoadInst>(inst)) inst.setMetadata(llvm::LLVMContext::MD_nosanitize, noSanitize);
    builder_.CreateFence(llvm::AtomicOrdering::Acquire);
    llvm::LoadInst* after = builder_.CreateLoad(builder_.getInt32Ty(), word, "version.after");
    after->setAtomic(llvm::AtomicOrdering::Monotonic);
    after->setAlignment(llvm::Align(4));
    if (own) {
        // A reference: counted only once the check shows it came from a finished write (so the
        // object is all there), then checked again: if the object still held it after the
        // count was taken, it can't have been dropped; if not, the count is given back and
        // it's read again. (A dropped object isn't freed until this thread's next quiescent
        // point, so counting it is safe either way.)
        llvm::BasicBlock* count = newBlock("read.count");
        builder_.CreateCondBr(builder_.CreateICmpEQ(before, after), count, retry);
        enter(count);
        own(value);
        builder_.CreateFence(llvm::AtomicOrdering::SequentiallyConsistent);
        after = builder_.CreateLoad(builder_.getInt32Ty(), word, "version.counted");
        after->setAtomic(llvm::AtomicOrdering::Monotonic);
        after->setAlignment(llvm::Align(4));
    }
    incoming.push_back({value, builder_.GetInsertBlock()});
    llvm::BasicBlock* again = retry;
    if (undo) {
        again = newBlock("read.undo");
        builder_.CreateCondBr(builder_.CreateICmpEQ(before, after), join, again);
        enter(again);
        undo(value);
        builder_.CreateBr(retry);
        enter(join);
    } else {
        builder_.CreateCondBr(builder_.CreateICmpEQ(before, after), join, retry);
        enter(join);
    }
    llvm::PHINode* phi = builder_.CreatePHI(value->getType(), static_cast<unsigned>(incoming.size()), "read");
    for (auto& [v, from] : incoming) phi->addIncoming(v, from);
    return phi;
}

llvm::Value* IRGen::listField(llvm::Value* list, unsigned index) {
    lockIfShared(list);
    return builder_.CreateStructGEP(listTy_, list, index);
}

llvm::Value* IRGen::heapObjectOf(llvm::Value* value, const Type* type) {
    if (type->is(TypeKind::View)) return builder_.CreateExtractValue(value, 0, "view.list");
    if (type->is(TypeKind::List) || type->isMapOrSet() || (type->is(TypeKind::Class) && !type->isStruct()))
        return value;
    return nullptr;
}

void IRGen::shareInto(llvm::Value* container, llvm::Value* value, const Type* type) {
    if (!threaded_ || !container || !isCounted(type)) return;
    forEachRef(value, type, true,
               [&](llvm::Value* ref, bool) { builder_.CreateCall(runtime(Runtime::ShareInto), {container, ref}); });
}

// ============================================================================
// Atomics (the std's `atomic` module)
// ============================================================================

llvm::Value* IRGen::emitAtomic(CallExpr* call, const std::string& op, int order) {
    using llvm::AtomicOrdering;
    static const AtomicOrdering orders[] = {AtomicOrdering::Monotonic, AtomicOrdering::Acquire, AtomicOrdering::Release,
                                            AtomicOrdering::AcquireRelease, AtomicOrdering::SequentiallyConsistent};
    AtomicOrdering ordering = orders[order];
    Expr* place = call->args[0].value;
    const Type* type = place->type;
    // The address, with no lock: the operation is the synchronisation.
    llvm::Value* address;
    if (auto* member = dyn_cast<MemberExpr>(place)) {
        if (member->staticMember) {
            address = slots_.at(member->staticMember);
        } else {
            const ClassLayout& layout = layoutOf(member->base->type->decl);
            address = builder_.CreateStructGEP(
                layout.type, emitExpr(member->base),
                layout.fieldIndex.at(member->base->type->decl->findMember(member->member)), member->member + ".addr");
        }
    } else {
        auto* index = cast<IndexExpr>(place);
        llvm::Value* p = emitExpr(index->base);
        address = ptrElement(p, index->base->type, emitExpr(index->indices[0]), index->span);
    }
    // A `bool` is a byte in memory (LLVM's atomics take whole bytes).
    bool isBool = type->is(TypeKind::Bool);
    llvm::Type* memTy = isBool ? builder_.getInt8Ty() : lower(type);
    llvm::Align align(sizeOf(memTy));
    auto toMem = [&](llvm::Value* v) { return isBool ? builder_.CreateZExt(v, memTy) : v; };
    auto fromMem = [&](llvm::Value* v) { return isBool ? builder_.CreateTrunc(v, builder_.getInt1Ty()) : v; };
    auto value = [&](size_t i) { return toMem(emitExprAs(call->args[i].value, type)); };

    if (op == "load") {
        llvm::LoadInst* load = builder_.CreateLoad(memTy, address, "atomic.load");
        load->setAtomic(ordering);
        load->setAlignment(align);
        return fromMem(load);
    }
    if (op == "store") {
        llvm::StoreInst* store = builder_.CreateStore(value(1), address);
        store->setAtomic(ordering);
        store->setAlignment(align);
        return nullptr;
    }
    if (op == "cas") {
        llvm::Value* expected = value(1);
        llvm::Value* desired = value(2);
        // A failed `cas` only reads: the order's reading half.
        AtomicOrdering failure = llvm::AtomicCmpXchgInst::getStrongestFailureOrdering(ordering);
        llvm::AtomicCmpXchgInst* cas =
            builder_.CreateAtomicCmpXchg(address, expected, desired, align, ordering, failure);
        return builder_.CreateExtractValue(cas, 1, "swapped");
    }
    llvm::AtomicRMWInst::BinOp rmw = op == "swap"  ? llvm::AtomicRMWInst::Xchg
                                     : op == "add" ? llvm::AtomicRMWInst::Add
                                                   : llvm::AtomicRMWInst::Sub;
    llvm::Value* old = builder_.CreateAtomicRMW(rmw, address, value(1), align, ordering);
    old->setName("atomic.old");
    return fromMem(old);
}

} // namespace alder
