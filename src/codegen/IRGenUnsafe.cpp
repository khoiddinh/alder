// Raw memory and C calls (§18): `extern fn` declarations, `alloc`/`free`, pointer indexing and
// arithmetic, and what a scope runs when it's left (`defer` and `with buf = alloc[T](n):`).
//
// A `ptr[T]` is a plain address; `ptr[T]?` is the same address, with null for `none`. In a
// debug build (-O0) `alloc` and `free` go through the runtime's record of live allocations,
// and every `p[i]` is checked against it: a use after free, or an access outside the
// allocation it points into, panics instead of corrupting memory.

#include "codegen/IRGen.h"

#include <llvm/IR/Attributes.h>
#include <llvm/Support/Casting.h>

namespace alder {

using llvm::cast;

void IRGen::declareExtern(FuncDecl* fn, const Signature& sig) {
    // The C name as written, external, with C's rules for small integers: the caller widens
    // them (sign or zero), as Clang does for `char`, `short` and `bool`.
    llvm::FunctionCallee callee = module_->getOrInsertFunction(fn->name, functionType(sig, false));
    auto* f = cast<llvm::Function>(callee.getCallee());
    auto extension = [](const Type* t) {
        if (t->is(TypeKind::Bool)) return llvm::Attribute::ZExt;
        if (t->isInteger() && t->bits < 32) return t->isSigned ? llvm::Attribute::SExt : llvm::Attribute::ZExt;
        return llvm::Attribute::None;
    };
    for (size_t i = 0; i < sig.params.size(); ++i)
        if (auto a = extension(sig.params[i]); a != llvm::Attribute::None) f->addParamAttr(static_cast<unsigned>(i), a);
    if (auto a = extension(sig.ret); a != llvm::Attribute::None) f->addRetAttr(a);
    functions_[fn] = f;
}

llvm::Value* IRGen::emitAlloc(CallExpr* call) {
    llvm::Value* n = builder_.CreateIntCast(emitExpr(call->args[0].value), builder_.getInt64Ty(),
                                            call->args[0].value->type->isSigned, "n");
    uint64_t size = sizeOf(lower(call->type->elem));
    return builder_.CreateCall(runtime(options_.checkPointers ? Runtime::RawAllocChecked : Runtime::RawAlloc),
                               {n, builder_.getInt64(size), location(call->span)}, "raw");
}

void IRGen::emitRawFree(llvm::Value* p, SourceSpan at) {
    if (options_.checkPointers)
        builder_.CreateCall(runtime(Runtime::RawFreeChecked), {p, location(at)});
    else
        builder_.CreateCall(runtime(Runtime::RawFree), {p});
}

llvm::Value* IRGen::emitPtrArithmetic(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type,
                                      const Type* rhsType) {
    llvm::Type* elemTy = lower(type->elem);
    if (rhsType && rhsType->is(TypeKind::Ptr)) { // `q - p`: how many elements apart
        llvm::Value* bytes = builder_.CreateSub(builder_.CreatePtrToInt(lhs, builder_.getInt64Ty()),
                                                builder_.CreatePtrToInt(rhs, builder_.getInt64Ty()), "bytes");
        uint64_t size = sizeOf(elemTy);
        return size <= 1 ? bytes : builder_.CreateExactSDiv(bytes, builder_.getInt64(size), "distance");
    }
    llvm::Value* offset =
        builder_.CreateIntCast(rhs, builder_.getInt64Ty(), rhsType ? rhsType->isSigned : true, "offset");
    if (op == BinaryOp::Sub) offset = builder_.CreateNeg(offset);
    return builder_.CreateGEP(elemTy, lhs, offset, "p");
}

llvm::Value* IRGen::ptrElement(llvm::Value* p, const Type* ptrType, llvm::Value* index, SourceSpan at) {
    llvm::Type* elemTy = lower(ptrType->elem);
    llvm::Value* address = builder_.CreateGEP(elemTy, p, index, "element");
    if (options_.checkPointers)
        builder_.CreateCall(runtime(Runtime::RawCheck), {address, builder_.getInt64(sizeOf(elemTy)), location(at)});
    return address;
}

void IRGen::emitScopeExits(size_t index) {
    // Copied: running a deferred statement mustn't see (or run again) the exits being run.
    std::vector<ScopeExit> exits = fn_->scopes[index].exits;
    for (auto it = exits.rbegin(); it != exits.rend() && blockOpen(); ++it) {
        if (it->buffer) {
            emitRawFree(builder_.CreateLoad(builder_.getPtrTy(), it->buffer), it->at);
            continue;
        }
        // Like a `finally`: the statement can't raise or leave, but it may be emitted while an
        // expression is half-evaluated (an error leaving it), so it starts from a clean slate.
        std::vector<Scope> scopes = fn_->scopes;
        std::vector<Handler> handlers = fn_->handlers;
        std::vector<FullExpr*> fullExprs = fn_->fullExprs;
        std::vector<Counted>* temps = fn_->temps;
        fn_->scopes.resize(index + 1);
        fn_->scopes[index].exits.clear();
        fn_->fullExprs.clear();
        fn_->temps = nullptr;
        emitStmt(it->deferred);
        fn_->scopes = std::move(scopes);
        fn_->handlers = std::move(handlers);
        fn_->fullExprs = std::move(fullExprs);
        fn_->temps = temps;
    }
}

} // namespace alder
