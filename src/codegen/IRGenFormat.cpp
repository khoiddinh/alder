// `print`, `str()` and `==` on lists: everything that walks a value of any type.
//
// `print` and `str` share one path: each value is appended to a text buffer (AlderBuf, kept on
// the stack), then the buffer is written out or turned into a string. Lists are formatted and
// compared by generated helper functions, one per element type, so nested lists work too.
#include "codegen/IRGen.h"

#include <llvm/IR/Constants.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ErrorHandling.h>

namespace alder {

llvm::Value* IRGen::emitPrint(CallExpr* call) {
    // Arguments separated by a space and followed by a newline, as in Python.
    llvm::Value* buf = createSlot(bufTy_, "print.buf");
    builder_.CreateCall(runtime(Runtime::BufInit), {buf});
    llvm::Constant* loc = location(call->span);
    for (size_t i = 0; i < call->args.size(); ++i) {
        if (i > 0) builder_.CreateCall(runtime(Runtime::BufLit), {buf, cString(" "), builder_.getInt64(1)});
        Expr* arg = call->args[i].value;
        emitFormat(buf, emitExpr(arg), arg->type, /*quoted=*/false, loc);
    }
    builder_.CreateCall(runtime(Runtime::BufPrintLine), {buf});
    return nullptr;
}

llvm::Value* IRGen::emitStr(llvm::Value* value, const Type* type, SourceSpan at) {
    if (type->is(TypeKind::String)) { // str(s) is s, with a count of its own
        emitRetain(value, type);
        return value;
    }
    llvm::Value* buf = createSlot(bufTy_, "str.buf");
    builder_.CreateCall(runtime(Runtime::BufInit), {buf});
    emitFormat(buf, value, type, /*quoted=*/false, location(at));
    return builder_.CreateCall(runtime(Runtime::BufToString), {buf}, "str");
}

void IRGen::emitFormat(llvm::Value* buf, llvm::Value* value, const Type* type, bool quoted, llvm::Value* loc) {
    switch (type->kind) {
    case TypeKind::Int:
        if (type->isSigned)
            builder_.CreateCall(runtime(Runtime::BufI64), {buf, builder_.CreateSExt(value, builder_.getInt64Ty())});
        else
            builder_.CreateCall(runtime(Runtime::BufU64), {buf, builder_.CreateZExt(value, builder_.getInt64Ty())});
        return;
    case TypeKind::Float:
        builder_.CreateCall(runtime(type->bits == 32 ? Runtime::BufF32 : Runtime::BufF64), {buf, value});
        return;
    case TypeKind::Bool:
        builder_.CreateCall(runtime(Runtime::BufBool), {buf, builder_.CreateZExt(value, builder_.getInt8Ty())});
        return;
    case TypeKind::String:
        // Inside a list a string is shown quoted, as Python's repr does: ['a', 'b'].
        builder_.CreateCall(runtime(quoted ? Runtime::BufStrRepr : Runtime::BufStr), {buf, value});
        return;
    case TypeKind::List:
    case TypeKind::View: {
        Sequence seq = sequence(value, type, loc);
        builder_.CreateCall(formatFunction(type), {buf, seq.data, seq.len, loc});
        return;
    }
    case TypeKind::Map:
    case TypeKind::Set: {
        llvm::Value* formatValue = type->is(TypeKind::Map) ? static_cast<llvm::Value*>(valueFormatFunction(type->elem))
                                                           : llvm::ConstantPointerNull::get(builder_.getPtrTy());
        builder_.CreateCall(runtime(Runtime::BufMap), {buf, value, formatValue, loc});
        return;
    }
    case TypeKind::Tuple: formatStruct(buf, value, type, loc); return;
    case TypeKind::Class:
    case TypeKind::Interface: // the object's own class decides: its `__str__`, or `<Name object>`
        if (type->isStruct()) {
            formatStruct(buf, value, type, loc);
            return;
        }
        if (type->is(TypeKind::Interface)) value = builder_.CreateExtractValue(value, 0);
        builder_.CreateCall(runtime(Runtime::BufObject), {buf, value});
        return;
    case TypeKind::Optional: {
        llvm::BasicBlock* some = newBlock("fmt.some");
        llvm::BasicBlock* none = newBlock("fmt.none");
        llvm::BasicBlock* end = newBlock("fmt.end");
        builder_.CreateCondBr(isSome(value, type), some, none);
        enter(some);
        emitFormat(buf, unwrap(value, type), type->elem, quoted, loc);
        builder_.CreateBr(end);
        enter(none);
        builder_.CreateCall(runtime(Runtime::BufLit), {buf, cString("none"), builder_.getInt64(4)});
        builder_.CreateBr(end);
        enter(end);
        return;
    }
    default: llvm_unreachable("type rejected by checkSupported");
    }
}

llvm::Function* IRGen::formatFunction(const Type* seqType) {
    // void alder.format.<elem>(AlderBuf* buf, elem* data, i64 len, AlderLoc* loc): "[a, b, c]"
    const Type* elem = seqType->elem;
    auto it = formatFunctions_.find(elem);
    if (it != formatFunctions_.end()) return it->second;
    llvm::Type* ptr = builder_.getPtrTy();
    llvm::Type* i64 = builder_.getInt64Ty();
    auto* type = llvm::FunctionType::get(builder_.getVoidTy(), {ptr, ptr, i64, ptr}, false);
    llvm::Function* f = helperFunction("alder.format." + elem->str(), type, [&](llvm::Function* fn) {
        llvm::Value* buf = fn->getArg(0);
        llvm::Value* data = fn->getArg(1);
        llvm::Value* len = fn->getArg(2);
        llvm::Value* loc = fn->getArg(3);
        llvm::Type* elemTy = lower(elem);
        builder_.CreateCall(runtime(Runtime::BufLit), {buf, cString("["), builder_.getInt64(1)});
        llvm::Value* counter = createSlot(i64, "i");
        builder_.CreateStore(builder_.getInt64(0), counter);
        llvm::BasicBlock* cond = newBlock("cond");
        llvm::BasicBlock* body = newBlock("body");
        llvm::BasicBlock* comma = newBlock("comma");
        llvm::BasicBlock* item = newBlock("item");
        llvm::BasicBlock* end = newBlock("end");
        builder_.CreateBr(cond);
        enter(cond);
        llvm::Value* i = builder_.CreateLoad(i64, counter, "i");
        builder_.CreateCondBr(builder_.CreateICmpSLT(i, len), body, end);
        enter(body);
        builder_.CreateCondBr(builder_.CreateICmpSGT(i, builder_.getInt64(0)), comma, item);
        enter(comma);
        builder_.CreateCall(runtime(Runtime::BufLit), {buf, cString(", "), builder_.getInt64(2)});
        builder_.CreateBr(item);
        enter(item);
        llvm::Value* value = builder_.CreateLoad(elemTy, builder_.CreateInBoundsGEP(elemTy, data, i));
        emitFormat(buf, value, elem, /*quoted=*/true, loc);
        builder_.CreateStore(builder_.CreateAdd(i, builder_.getInt64(1)), counter);
        builder_.CreateBr(cond);
        enter(end);
        builder_.CreateCall(runtime(Runtime::BufLit), {buf, cString("]"), builder_.getInt64(1)});
        builder_.CreateRetVoid();
    });
    return formatFunctions_[elem] = f;
}

llvm::Value* IRGen::emitEquals(llvm::Value* lhs, llvm::Value* rhs, const Type* type, llvm::Value* loc) {
    switch (type->kind) {
    case TypeKind::Int:
    case TypeKind::Bool: return builder_.CreateICmpEQ(lhs, rhs, "eq");
    case TypeKind::Float: return builder_.CreateFCmpOEQ(lhs, rhs, "eq");
    case TypeKind::String:
        return builder_.CreateICmpNE(builder_.CreateCall(runtime(Runtime::StrEq), {lhs, rhs}), builder_.getInt8(0),
                                     "eq");
    case TypeKind::List:
    case TypeKind::View: {
        Sequence a = sequence(lhs, type, loc);
        Sequence b = sequence(rhs, type, loc);
        return builder_.CreateCall(equalsFunction(type), {a.data, a.len, b.data, b.len, loc}, "eq");
    }
    case TypeKind::Map:
    case TypeKind::Set: {
        llvm::Value* valueEq = type->is(TypeKind::Map) ? static_cast<llvm::Value*>(valueEqualsFunction(type->elem))
                                                       : llvm::ConstantPointerNull::get(builder_.getPtrTy());
        llvm::Value* eq = builder_.CreateCall(runtime(Runtime::MapEq), {lhs, rhs, valueEq, loc});
        return builder_.CreateICmpNE(eq, builder_.getInt8(0), "eq");
    }
    case TypeKind::Tuple: return structEquals(lhs, rhs, type, loc);
    case TypeKind::Class:
        if (type->isStruct()) return structEquals(lhs, rhs, type, loc);
        if (llvm::Value* eq = emitDunderCall(lhs, type, "__eq__", {rhs})) return eq;
        return builder_.CreateICmpEQ(lhs, rhs, "same"); // identity, as in Python
    case TypeKind::Interface:
        return builder_.CreateICmpEQ(builder_.CreateExtractValue(lhs, 0), builder_.CreateExtractValue(rhs, 0), "same");
    case TypeKind::Optional: { // inside lists and maps: `none` equals only `none`
        llvm::Value* a = isSome(lhs, type);
        llvm::Value* b = isSome(rhs, type);
        llvm::BasicBlock* start = builder_.GetInsertBlock();
        llvm::BasicBlock* both = newBlock("eq.both");
        llvm::BasicBlock* end = newBlock("eq.end");
        llvm::Value* differ = builder_.CreateICmpEQ(a, b); // both `none`, or only one
        builder_.CreateCondBr(builder_.CreateAnd(a, b), both, end);
        enter(both);
        llvm::Value* eq = emitEquals(unwrap(lhs, type), unwrap(rhs, type), type->elem, loc);
        llvm::BasicBlock* bothEnd = builder_.GetInsertBlock();
        builder_.CreateBr(end);
        enter(end);
        llvm::PHINode* result = builder_.CreatePHI(builder_.getInt1Ty(), 2, "eq");
        result->addIncoming(differ, start);
        result->addIncoming(eq, bothEnd);
        return result;
    }
    default: llvm_unreachable("type rejected by checkSupported");
    }
}

llvm::Function* IRGen::equalsFunction(const Type* seqType) {
    // i1 alder.equals.<elem>(elem* a, i64 aLen, elem* b, i64 bLen, AlderLoc* loc)
    const Type* elem = seqType->elem;
    auto it = equalsFunctions_.find(elem);
    if (it != equalsFunctions_.end()) return it->second;
    llvm::Type* ptr = builder_.getPtrTy();
    llvm::Type* i64 = builder_.getInt64Ty();
    auto* type = llvm::FunctionType::get(builder_.getInt1Ty(), {ptr, i64, ptr, i64, ptr}, false);
    llvm::Function* f = helperFunction("alder.equals." + elem->str(), type, [&](llvm::Function* fn) {
        llvm::Value* a = fn->getArg(0);
        llvm::Value* aLen = fn->getArg(1);
        llvm::Value* b = fn->getArg(2);
        llvm::Value* bLen = fn->getArg(3);
        llvm::Value* loc = fn->getArg(4);
        llvm::Type* elemTy = lower(elem);
        llvm::BasicBlock* differ = newBlock("differ");
        llvm::BasicBlock* loop = newBlock("loop");
        builder_.CreateCondBr(builder_.CreateICmpNE(aLen, bLen), differ, loop);
        enter(loop);
        llvm::Value* counter = createSlot(i64, "i");
        builder_.CreateStore(builder_.getInt64(0), counter);
        llvm::BasicBlock* cond = newBlock("cond");
        llvm::BasicBlock* body = newBlock("body");
        llvm::BasicBlock* next = newBlock("next");
        llvm::BasicBlock* same = newBlock("same");
        builder_.CreateBr(cond);
        enter(cond);
        llvm::Value* i = builder_.CreateLoad(i64, counter, "i");
        builder_.CreateCondBr(builder_.CreateICmpSLT(i, aLen), body, same);
        enter(body);
        llvm::Value* x = builder_.CreateLoad(elemTy, builder_.CreateInBoundsGEP(elemTy, a, i));
        llvm::Value* y = builder_.CreateLoad(elemTy, builder_.CreateInBoundsGEP(elemTy, b, i));
        builder_.CreateCondBr(emitEquals(x, y, elem, loc), next, differ);
        enter(next);
        builder_.CreateStore(builder_.CreateAdd(i, builder_.getInt64(1)), counter);
        builder_.CreateBr(cond);
        enter(same);
        builder_.CreateRet(builder_.getTrue());
        enter(differ);
        builder_.CreateRet(builder_.getFalse());
    });
    return equalsFunctions_[elem] = f;
}

} // namespace alder
