// Maps and sets (§8b): literals, `m[k]`, `in`, methods, loops, printing and `==`.
//
// The runtime (runtime/map.c) holds the hash table and the B-tree; generated code passes keys
// and values to it by address, as their plain inline bytes. The runtime retains a key when it
// first stores it and takes over the count of a value passed in; values it hands back are
// borrowed, so they're retained here when kept.
//
// Not done yet (§23): type-specialised hashing and probing inline, like list element access.
// Every operation is a runtime call that switches on the key type.
#include "codegen/IRGen.h"

#include <llvm/IR/Constants.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ErrorHandling.h>
#include <llvm/Support/SaveAndRestore.h>

using llvm::cast;
using llvm::dyn_cast;

namespace alder {

llvm::Value* IRGen::spill(llvm::Value* value, const char* name) {
    llvm::AllocaInst* slot = createSlot(value->getType(), name);
    builder_.CreateStore(value, slot);
    return slot;
}

// ============================================================================
// Literals, indexing and assignment
// ============================================================================

llvm::Value* IRGen::emitMapLiteral(MapLiteralExpr* map) {
    const Type* type = map->type;
    llvm::Value* result = builder_.CreateCall(runtime(Runtime::MapNew), {typeInfo(type)}, "map");
    // Entries in order, as Python does: a repeated key keeps the last value.
    for (size_t i = 0; i < map->keys.size(); ++i) {
        llvm::Value* key = spill(emitExpr(map->keys[i]), "key");
        llvm::Value* value = spill(emitOwned(map->values[i], type->elem), "value"); // the map takes it
        builder_.CreateCall(runtime(Runtime::MapSet), {result, key, value, typeInfo(type)});
    }
    return result;
}

llvm::Value* IRGen::emitSetLiteral(SetLiteralExpr* set) {
    llvm::Value* info = typeInfo(set->type);
    llvm::Value* result = builder_.CreateCall(runtime(Runtime::MapNew), {info}, "set");
    llvm::Value* none = llvm::ConstantPointerNull::get(builder_.getPtrTy());
    for (Expr* e : set->elements)
        builder_.CreateCall(runtime(Runtime::MapSet), {result, spill(emitExpr(e), "element"), none, info});
    return result;
}

llvm::Value* IRGen::emitMapIndex(IndexExpr* index) {
    const Type* mapType = index->base->type;
    llvm::Value* map = emitExpr(index->base);
    llvm::Value* key = spill(emitExpr(index->indices[0]), "key");
    llvm::Value* slot =
        builder_.CreateCall(runtime(Runtime::MapGet), {map, key, location(index->span), typeInfo(mapType)}, "slot");
    llvm::Value* value = builder_.CreateLoad(lower(mapType->elem), slot, "value");
    // Read with a count of its own, like a list element: the map could drop it while it's in use.
    if (isCounted(mapType->elem)) emitRetain(value, mapType->elem);
    return value;
}

void IRGen::emitMapAssign(AssignStmt* assign, IndexExpr* target) {
    // Called inside the statement's full expression.
    const Type* mapType = target->base->type;
    const Type* valueType = mapType->elem;
    llvm::Value* map = emitExpr(target->base);
    llvm::Value* key = spill(emitExpr(target->indices[0]), "key");
    if (!assign->op) {
        llvm::Value* value = spill(emitOwned(assign->value, valueType), "value");
        builder_.CreateCall(runtime(Runtime::MapSet), {map, key, value, typeInfo(mapType)});
        return;
    }
    // `m[k] op= v`: look up (it must be there), compute, then store with a second lookup, as
    // Python does. Evaluating `v` may change the map, so nothing points into it meanwhile.
    llvm::Value* slot =
        builder_.CreateCall(runtime(Runtime::MapGet), {map, key, location(target->span), typeInfo(mapType)}, "slot");
    llvm::Value* current = builder_.CreateLoad(lower(valueType), slot, "current");
    if (valueType->is(TypeKind::List)) { // `m[k] += ys` appends to the list in place
        addTemp(current, valueType);
        emitRetain(current, valueType);
        emitExtend(current, emitExpr(assign->value), assign->value->type, assign->span);
        return;
    }
    if (isCounted(valueType)) { // keep it alive while `v` is evaluated
        emitRetain(current, valueType);
        addTemp(current, valueType);
    }
    llvm::Value* rhs = emitExpr(assign->value);
    llvm::Value* result = valueType->is(TypeKind::String)
                              ? emitConcat(current, rhs, valueType)
                              : emitArithmetic(*assign->op, current, rhs, valueType, assign->span);
    builder_.CreateCall(runtime(Runtime::MapSet), {map, key, spill(result, "value"), typeInfo(mapType)});
}

// ============================================================================
// Membership
// ============================================================================

llvm::Value* IRGen::emitMembership(llvm::Value* item, llvm::Value* container, const Type* containerType,
                                   SourceSpan at) {
    llvm::Value* found;
    if (containerType->isMapOrSet()) {
        found = builder_.CreateCall(runtime(Runtime::MapContains),
                                    {container, spill(item, "key"), typeInfo(containerType)});
    } else if (containerType->is(TypeKind::String)) {
        found = builder_.CreateCall(runtime(Runtime::StrContains), {item, container});
    } else { // a list or view: compare element by element
        Sequence seq = sequence(container, containerType, location(at));
        return builder_.CreateCall(containsFunction(containerType->elem), {seq.data, seq.len, item, location(at)},
                                   "in");
    }
    return builder_.CreateICmpNE(found, builder_.getInt8(0), "in");
}

llvm::Function* IRGen::containsFunction(const Type* elem) {
    // i1 alder.contains.<elem>(elem* data, i64 len, elem x, AlderLoc* loc)
    auto it = containsFunctions_.find(elem);
    if (it != containsFunctions_.end()) return it->second;
    llvm::Type* ptr = builder_.getPtrTy();
    llvm::Type* i64 = builder_.getInt64Ty();
    llvm::Type* elemTy = lower(elem);
    auto* type = llvm::FunctionType::get(builder_.getInt1Ty(), {ptr, i64, elemTy, ptr}, false);
    llvm::Function* f = helperFunction("alder.contains." + elem->str(), type, [&](llvm::Function* fn) {
        llvm::Value* data = fn->getArg(0);
        llvm::Value* len = fn->getArg(1);
        llvm::Value* x = fn->getArg(2);
        llvm::Value* loc = fn->getArg(3);
        llvm::Value* counter = createSlot(i64, "i");
        builder_.CreateStore(builder_.getInt64(0), counter);
        llvm::BasicBlock* cond = newBlock("cond");
        llvm::BasicBlock* body = newBlock("body");
        llvm::BasicBlock* next = newBlock("next");
        llvm::BasicBlock* found = newBlock("found");
        llvm::BasicBlock* missing = newBlock("missing");
        builder_.CreateBr(cond);
        enter(cond);
        llvm::Value* i = builder_.CreateLoad(i64, counter, "i");
        builder_.CreateCondBr(builder_.CreateICmpSLT(i, len), body, missing);
        enter(body);
        llvm::Value* y = builder_.CreateLoad(elemTy, builder_.CreateInBoundsGEP(elemTy, data, i));
        builder_.CreateCondBr(emitEquals(y, x, elem, loc), found, next);
        enter(next);
        builder_.CreateStore(builder_.CreateAdd(i, builder_.getInt64(1)), counter);
        builder_.CreateBr(cond);
        enter(found);
        builder_.CreateRet(builder_.getTrue());
        enter(missing);
        builder_.CreateRet(builder_.getFalse());
    });
    return containsFunctions_[elem] = f;
}

// ============================================================================
// Methods
// ============================================================================

llvm::Value* IRGen::emitMapMethod(CallExpr* call, MemberExpr* member) {
    const Type* type = member->base->type;
    const Type* key = type->keyType();
    const std::string& m = member->member;
    llvm::Value* self = emitExpr(member->base);
    llvm::Value* none = llvm::ConstantPointerNull::get(builder_.getPtrTy());
    auto arg = [&](size_t i) { return call->args[i].value; };
    auto keyArg = [&](size_t i) { return spill(emitExpr(arg(i)), "key"); };
    // A key or value read out of the map, with a count of its own.
    auto load = [&](llvm::Value* slot, const Type* t) {
        llvm::Value* v = builder_.CreateLoad(lower(t), slot);
        if (isCounted(t)) emitRetain(v, t);
        return v;
    };

    if (m == "get") { // get(k, default): the default is evaluated first, as in Python; get(k): `none`
        const Type* result = call->type;
        llvm::Value* k = keyArg(0);
        llvm::Value* fallback =
            call->args.size() > 1 ? emitExprAs(arg(1), result) : llvm::Constant::getNullValue(lower(result));
        llvm::Value* slot = builder_.CreateCall(runtime(Runtime::MapFind), {self, k, typeInfo(type)}, "slot");
        llvm::BasicBlock* start = builder_.GetInsertBlock();
        llvm::BasicBlock* found = newBlock("get.found");
        llvm::BasicBlock* end = newBlock("get.end");
        builder_.CreateCondBr(builder_.CreateIsNotNull(slot), found, end);
        enter(found);
        llvm::Value* stored = convert(builder_.CreateLoad(lower(type->elem), slot), type->elem, result);
        llvm::BasicBlock* foundEnd = builder_.GetInsertBlock();
        builder_.CreateBr(end);
        enter(end);
        llvm::PHINode* value = builder_.CreatePHI(lower(result), 2, "get");
        value->addIncoming(fallback, start);
        value->addIncoming(stored, foundEnd);
        if (isCounted(result)) emitRetain(value, result);
        return value;
    }
    if (m == "pop") { // the value moves out to the caller
        llvm::Value* out = createSlot(lower(type->elem), "popped");
        builder_.CreateCall(runtime(Runtime::MapPop), {self, keyArg(0), out, location(call->span)});
        return builder_.CreateLoad(lower(type->elem), out, "value");
    }
    if (m == "keys") return builder_.CreateCall(runtime(Runtime::MapKeys), {self, typeInfo(call->type)}, "keys");
    if (m == "values") return builder_.CreateCall(runtime(Runtime::MapValues), {self, typeInfo(call->type)}, "values");
    if (m == "items") { // a list of (key, value) tuples
        auto* pair = cast<llvm::StructType>(lower(call->type->elem));
        int64_t offset = static_cast<int64_t>(module_->getDataLayout().getStructLayout(pair)->getElementOffset(1));
        return builder_.CreateCall(runtime(Runtime::MapItems), {self, typeInfo(call->type), builder_.getInt64(offset)},
                                   "items");
    }
    if (m == "add") {
        builder_.CreateCall(runtime(Runtime::MapSet), {self, keyArg(0), none, typeInfo(type)});
        return nullptr;
    }
    if (m == "remove") {
        builder_.CreateCall(runtime(Runtime::MapPop), {self, keyArg(0), none, location(call->span)});
        return nullptr;
    }
    if (m == "discard") {
        builder_.CreateCall(runtime(Runtime::MapDelete), {self, keyArg(0), none});
        return nullptr;
    }
    if (m == "union" || m == "intersection" || m == "difference") {
        Runtime fn = m == "union"          ? Runtime::SetUnion
                     : m == "intersection" ? Runtime::SetIntersection
                                           : Runtime::SetDifference;
        return builder_.CreateCall(runtime(fn), {self, emitExpr(arg(0))}, m);
    }
    if (m == "first" || m == "last") {
        llvm::Value* slot = builder_.CreateCall(runtime(m == "first" ? Runtime::MapFirst : Runtime::MapLast),
                                                {self, location(call->span)}, "slot");
        return load(slot, key);
    }
    if (m == "range") {
        llvm::Value* lo = keyArg(0);
        llvm::Value* hi = keyArg(1);
        return builder_.CreateCall(runtime(Runtime::MapRange), {self, lo, hi, typeInfo(call->type)}, "range");
    }
    llvm_unreachable("map method rejected by the type checker");
}

// ============================================================================
// Loops
// ============================================================================

void IRGen::emitMapLoop(ForStmt* stmt, Expr* source, bool items) {
    const Type* type = source->type;
    const Type* key = type->keyType();
    llvm::Type* ptr = builder_.getPtrTy();
    pushScope(); // holds the map for the whole loop
    llvm::Value* map = emitHeld(source, "for.map");
    llvm::Value* iter = createSlot(mapIterTy_, "for.iter");
    llvm::Value* keyOut = createSlot(ptr, "for.key");
    llvm::Value* valueOut = items ? createSlot(ptr, "for.value") : nullptr;
    builder_.CreateCall(runtime(Runtime::MapIterInit), {map, iter});
    llvm::Constant* loc = location(source->span);

    llvm::BasicBlock* cond = newBlock("for.cond");
    llvm::BasicBlock* body = newBlock("for.body");
    llvm::BasicBlock* end = newBlock("for.end");
    builder_.CreateBr(cond);
    enter(cond);
    quiescent(); // each step
    // Panics if the map changed since the last step.
    llvm::Value* more = builder_.CreateCall(
        runtime(Runtime::MapNext), {map, iter, keyOut, valueOut ? valueOut : llvm::ConstantPointerNull::get(ptr), loc},
        "more");
    builder_.CreateCondBr(builder_.CreateICmpNE(more, builder_.getInt8(0)), body, end);

    enter(body);
    {
        LoopTargets targets{end, cond, fn_->scopes.size()};
        llvm::SaveAndRestore inLoop(fn_->loop, &targets);
        pushScope(); // one iteration's: the loop variables and the body's variables
        auto load = [&](llvm::Value* slotOut, const Type* t) {
            llvm::Value* v = builder_.CreateLoad(lower(t), builder_.CreateLoad(ptr, slotOut));
            if (isCounted(t)) emitRetain(v, t); // the loop variable has a count of its own
            return v;
        };
        llvm::Value* k = load(keyOut, key);
        if (stmt->pairAsTuple) { // `for kv in m.items()`
            const Type* pair = stmt->bindings[0].symbol->type;
            llvm::Value* tuple = llvm::PoisonValue::get(lower(pair));
            tuple = builder_.CreateInsertValue(tuple, k, 0);
            initVariable(stmt->bindings[0].symbol, builder_.CreateInsertValue(tuple, load(valueOut, type->elem), 1));
        } else {
            initVariable(stmt->bindings[0].symbol, k);
            if (items) initVariable(stmt->bindings[1].symbol, load(valueOut, type->elem));
        }
        emitBlock(stmt->body);
        popScope();
    }
    if (blockOpen()) builder_.CreateBr(cond);
    enter(end);
    popScope();
}

// ============================================================================
// Helpers for printing and `==`, called by the runtime for each value
// ============================================================================

llvm::Function* IRGen::valueFormatFunction(const Type* type) {
    // void alder.format_value.<T>(AlderBuf* buf, T* value, AlderLoc* loc)
    llvm::Type* ptr = builder_.getPtrTy();
    auto* fnType = llvm::FunctionType::get(builder_.getVoidTy(), {ptr, ptr, ptr}, false);
    return helperFunction("alder.format_value." + type->str(), fnType, [&](llvm::Function* fn) {
        llvm::Value* value = builder_.CreateLoad(lower(type), fn->getArg(1));
        emitFormat(fn->getArg(0), value, type, /*quoted=*/true, fn->getArg(2));
        builder_.CreateRetVoid();
    });
}

llvm::Function* IRGen::valueEqualsFunction(const Type* type) {
    // i8 alder.equals_value.<T>(T* a, T* b, AlderLoc* loc)
    llvm::Type* ptr = builder_.getPtrTy();
    auto* fnType = llvm::FunctionType::get(builder_.getInt8Ty(), {ptr, ptr, ptr}, false);
    return helperFunction("alder.equals_value." + type->str(), fnType, [&](llvm::Function* fn) {
        llvm::Value* a = builder_.CreateLoad(lower(type), fn->getArg(0));
        llvm::Value* b = builder_.CreateLoad(lower(type), fn->getArg(1));
        builder_.CreateRet(builder_.CreateZExt(emitEquals(a, b, type, fn->getArg(2)), builder_.getInt8Ty()));
    });
}

} // namespace alder
