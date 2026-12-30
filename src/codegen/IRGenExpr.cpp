// Expressions: literals, variables, operators, calls and builtins.
#include "codegen/IRGen.h"

#include <llvm/IR/Constants.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ErrorHandling.h>

#include <cstdlib>

using llvm::cast;
using llvm::dyn_cast;
using llvm::isa;

namespace alder {

namespace {

bool isComparison(BinaryOp op) {
    return op == BinaryOp::Eq || op == BinaryOp::Ne || op == BinaryOp::Lt || op == BinaryOp::Le || op == BinaryOp::Gt ||
           op == BinaryOp::Ge;
}

double floatLiteralValue(const FloatLiteralExpr* lit) {
    std::string digits;
    for (char c : lit->text)
        if (c != '_') digits += c;
    return std::strtod(digits.c_str(), nullptr);
}

} // namespace

llvm::Value* IRGen::emitExpr(Expr* expr) {
    switch (expr->kind()) {
    case NodeKind::IntLiteral:
    case NodeKind::FloatLiteral:
    case NodeKind::BoolLiteral: return emitLiteral(expr);
    case NodeKind::Name: {
        Symbol* sym = cast<NameExpr>(expr)->symbol;
        if (sym->storage == Storage::Const) return emitConstant(*checker_.constValue(sym), expr->type);
        return builder_.CreateLoad(lower(expr->type), slotFor(sym), sym->name);
    }
    case NodeKind::Unary: return emitUnary(cast<UnaryExpr>(expr));
    case NodeKind::Binary: return emitBinary(cast<BinaryExpr>(expr));
    case NodeKind::CompareChain: return emitCompareChain(cast<CompareChainExpr>(expr));
    case NodeKind::Call: return emitCall(cast<CallExpr>(expr));
    default: llvm_unreachable("expression rejected by checkSupported");
    }
}

llvm::Value* IRGen::emitLiteral(Expr* expr) {
    llvm::Type* type = lower(expr->type);
    if (auto* lit = dyn_cast<IntLiteralExpr>(expr)) {
        __int128 value = *TypeChecker::intLiteralValue(lit); // the type checker checked the range
        if (expr->type->is(TypeKind::Float)) return llvm::ConstantFP::get(type, static_cast<double>(value));
        return llvm::ConstantInt::get(type, llvm::APInt(expr->type->bits, static_cast<uint64_t>(value),
                                                        /*isSigned=*/false, /*implicitTrunc=*/true));
    }
    if (auto* lit = dyn_cast<FloatLiteralExpr>(expr)) return llvm::ConstantFP::get(type, floatLiteralValue(lit));
    return builder_.getInt1(cast<BoolLiteralExpr>(expr)->value);
}

llvm::Value* IRGen::emitConstant(const ConstValue& value, const Type* type) {
    llvm::Type* llvmType = lower(type);
    switch (value.kind) {
    case ConstValue::Kind::Int:
        if (type->is(TypeKind::Float)) return llvm::ConstantFP::get(llvmType, static_cast<double>(value.i));
        return llvm::ConstantInt::get(llvmType, llvm::APInt(type->bits, static_cast<uint64_t>(value.i),
                                                            /*isSigned=*/false, /*implicitTrunc=*/true));
    case ConstValue::Kind::Float: return llvm::ConstantFP::get(llvmType, value.f);
    case ConstValue::Kind::Bool: return builder_.getInt1(value.b);
    case ConstValue::Kind::String:
    case ConstValue::Kind::List: break;
    }
    llvm_unreachable("constant type rejected by checkSupported");
}

llvm::Value* IRGen::emitUnary(UnaryExpr* un) {
    llvm::Value* operand = emitExpr(un->operand);
    if (un->op == UnaryOp::Not) return builder_.CreateNot(operand, "not");
    if (un->type->is(TypeKind::Float)) return builder_.CreateFNeg(operand, "neg");
    return builder_.CreateNeg(operand, "neg"); // wraps on overflow until §17
}

llvm::Value* IRGen::emitBinary(BinaryExpr* bin) {
    if (bin->op == BinaryOp::And || bin->op == BinaryOp::Or) return emitLogical(bin);
    llvm::Value* lhs = emitExpr(bin->lhs);
    llvm::Value* rhs = emitExpr(bin->rhs);
    if (isComparison(bin->op)) return emitCompare(bin->op, lhs, rhs, bin->lhs->type);
    return emitArithmetic(bin->op, lhs, rhs, bin->lhs->type, bin->span);
}

llvm::Value* IRGen::emitArithmetic(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at) {
    if (op == BinaryOp::Shl || op == BinaryOp::Shr || op == BinaryOp::LShr) return emitShift(op, lhs, rhs, type, at);
    if (type->is(TypeKind::Float)) {
        switch (op) {
        case BinaryOp::Add: return builder_.CreateFAdd(lhs, rhs, "add");
        case BinaryOp::Sub: return builder_.CreateFSub(lhs, rhs, "sub");
        case BinaryOp::Mul: return builder_.CreateFMul(lhs, rhs, "mul");
        case BinaryOp::Div: return builder_.CreateFDiv(lhs, rhs, "div");
        default: llvm_unreachable("not an arithmetic operator");
        }
    }
    // Integers wrap on overflow for now; trapping at -O0 comes with sized types (§17).
    switch (op) {
    case BinaryOp::Add: return builder_.CreateAdd(lhs, rhs, "add");
    case BinaryOp::Sub: return builder_.CreateSub(lhs, rhs, "sub");
    case BinaryOp::Mul: return builder_.CreateMul(lhs, rhs, "mul");
    case BinaryOp::Div: return emitDivide(lhs, rhs, type, at);
    default: llvm_unreachable("not an arithmetic operator");
    }
}

llvm::Value* IRGen::emitDivide(llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at) {
    bool isSigned = type->isSigned;
    auto* constant = dyn_cast<llvm::ConstantInt>(rhs);
    if (constant && !constant->isZero() && !(isSigned && constant->isMinusOne()))
        return isSigned ? builder_.CreateSDiv(lhs, rhs, "div") : builder_.CreateUDiv(lhs, rhs, "div");

    llvm::BasicBlock* bad = newBlock("div.by_zero");
    llvm::BasicBlock* ok = newBlock("div.ok");
    builder_.CreateCondBr(builder_.CreateICmpEQ(rhs, llvm::ConstantInt::get(rhs->getType(), 0)), bad, ok);
    enter(bad);
    emitPanic("division by zero", at);
    enter(ok);
    if (!isSigned) return builder_.CreateUDiv(lhs, rhs, "div");

    // MIN / -1 overflows, which LLVM treats as undefined: divide by 1 instead and negate,
    // which wraps like the other operators.
    llvm::Value* minusOne = builder_.CreateICmpEQ(rhs, llvm::ConstantInt::getSigned(rhs->getType(), -1));
    llvm::Value* divisor = builder_.CreateSelect(minusOne, llvm::ConstantInt::get(rhs->getType(), 1), rhs);
    llvm::Value* quotient = builder_.CreateSDiv(lhs, divisor, "div");
    return builder_.CreateSelect(minusOne, builder_.CreateNeg(lhs), quotient, "div");
}

llvm::Value* IRGen::emitShift(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at) {
    // A shift by the width or more (or by a negative amount) is a bug: LLVM leaves it undefined.
    unsigned bits = type->bits;
    auto* constant = dyn_cast<llvm::ConstantInt>(rhs);
    bool inRange = constant && constant->getValue().ult(bits);
    if (!inRange) {
        llvm::BasicBlock* bad = newBlock("shift.out_of_range");
        llvm::BasicBlock* ok = newBlock("shift.ok");
        builder_.CreateCondBr(builder_.CreateICmpUGE(rhs, llvm::ConstantInt::get(rhs->getType(), bits)), bad, ok);
        enter(bad);
        emitPanic("shift amount out of range (must be 0 to " + std::to_string(bits - 1) + ")", at);
        enter(ok);
    }
    llvm::Value* amount = builder_.CreateZExtOrTrunc(rhs, lhs->getType());
    switch (op) {
    case BinaryOp::Shl: return builder_.CreateShl(lhs, amount, "shl");
    case BinaryOp::Shr:
        return type->isSigned ? builder_.CreateAShr(lhs, amount, "shr") : builder_.CreateLShr(lhs, amount, "shr");
    case BinaryOp::LShr: return builder_.CreateLShr(lhs, amount, "lshr");
    default: llvm_unreachable("not a shift");
    }
}

llvm::Value* IRGen::emitLogical(BinaryExpr* bin) {
    // Short-circuit: the right side only runs when the left doesn't decide the result.
    bool isAnd = bin->op == BinaryOp::And;
    llvm::Value* lhs = emitExpr(bin->lhs);
    llvm::BasicBlock* lhsEnd = builder_.GetInsertBlock();
    llvm::BasicBlock* rhsBlock = newBlock(isAnd ? "and.rhs" : "or.rhs");
    llvm::BasicBlock* end = newBlock(isAnd ? "and.end" : "or.end");
    if (isAnd)
        builder_.CreateCondBr(lhs, rhsBlock, end);
    else
        builder_.CreateCondBr(lhs, end, rhsBlock);
    enter(rhsBlock);
    llvm::Value* rhs = emitExpr(bin->rhs);
    llvm::BasicBlock* rhsEnd = builder_.GetInsertBlock();
    builder_.CreateBr(end);
    enter(end);
    llvm::PHINode* phi = builder_.CreatePHI(builder_.getInt1Ty(), 2, isAnd ? "and" : "or");
    phi->addIncoming(builder_.getInt1(!isAnd), lhsEnd);
    phi->addIncoming(rhs, rhsEnd);
    return phi;
}

llvm::Value* IRGen::emitCompare(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type) {
    using P = llvm::CmpInst::Predicate;
    if (type->is(TypeKind::Float)) {
        // Ordered comparisons are false when either side is NaN; `!=` is then true, as in Python.
        P p = op == BinaryOp::Eq   ? P::FCMP_OEQ
              : op == BinaryOp::Ne ? P::FCMP_UNE
              : op == BinaryOp::Lt ? P::FCMP_OLT
              : op == BinaryOp::Le ? P::FCMP_OLE
              : op == BinaryOp::Gt ? P::FCMP_OGT
                                   : P::FCMP_OGE;
        return builder_.CreateFCmp(p, lhs, rhs, "cmp");
    }
    bool isSigned = type->isInteger() && type->isSigned;
    P p = op == BinaryOp::Eq   ? P::ICMP_EQ
          : op == BinaryOp::Ne ? P::ICMP_NE
          : op == BinaryOp::Lt ? (isSigned ? P::ICMP_SLT : P::ICMP_ULT)
          : op == BinaryOp::Le ? (isSigned ? P::ICMP_SLE : P::ICMP_ULE)
          : op == BinaryOp::Gt ? (isSigned ? P::ICMP_SGT : P::ICMP_UGT)
                               : (isSigned ? P::ICMP_SGE : P::ICMP_UGE);
    return builder_.CreateICmp(p, lhs, rhs, "cmp");
}

llvm::Value* IRGen::emitCompareChain(CompareChainExpr* chain) {
    // `a < b < c` is `a < b and b < c`, with `b` evaluated once.
    llvm::BasicBlock* end = newBlock("chain.end");
    std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> results;
    llvm::Value* left = emitExpr(chain->operands[0]);
    for (size_t k = 0; k < chain->ops.size(); ++k) {
        llvm::Value* right = emitExpr(chain->operands[k + 1]);
        llvm::Value* holds = emitCompare(chain->ops[k], left, right, chain->operands[k]->type);
        if (k + 1 == chain->ops.size()) {
            results.emplace_back(holds, builder_.GetInsertBlock());
            builder_.CreateBr(end);
        } else {
            llvm::BasicBlock* next = newBlock("chain.next");
            results.emplace_back(builder_.getFalse(), builder_.GetInsertBlock());
            builder_.CreateCondBr(holds, next, end);
            enter(next);
        }
        left = right;
    }
    enter(end);
    llvm::PHINode* phi = builder_.CreatePHI(builder_.getInt1Ty(), static_cast<unsigned>(results.size()), "chain");
    for (auto [value, block] : results) phi->addIncoming(value, block);
    return phi;
}

// ============================================================================
// Calls
// ============================================================================

llvm::Value* IRGen::emitCall(CallExpr* call) {
    if (isa<SizedExpr>(call->callee)) // int{32}(x) and friends
        return emitConversion(emitExpr(call->args[0].value), call->args[0].value->type, call->type);

    Symbol* sym = cast<NameExpr>(call->callee)->symbol;
    if (sym->kind == SymbolKind::BuiltinFunction) return emitBuiltinCall(call, sym->name);
    if (sym->kind == SymbolKind::BuiltinType) // int(x), float(x)
        return emitConversion(emitExpr(call->args[0].value), call->args[0].value->type, call->type);

    auto* fn = cast<FuncDecl>(sym->decl);
    const Signature& sig = checker_.signature(fn);
    std::vector<llvm::Value*> args;
    for (size_t k = 0; k < call->args.size(); ++k) {
        Expr* arg = call->args[k].value;
        // A `ref` argument passes the variable's address, so the callee writes to it directly.
        args.push_back(sig.modes[k] == ParamMode::Ref ? slotFor(cast<NameExpr>(arg)->symbol) : emitExpr(arg));
    }
    llvm::CallInst* result = builder_.CreateCall(functions_.at(fn), args);
    return sig.ret->is(TypeKind::Void) ? nullptr : result;
}

llvm::Value* IRGen::emitBuiltinCall(CallExpr* call, const std::string& name) {
    auto arg = [&](size_t i) { return emitExpr(call->args[i].value); };
    const Type* type = call->type;

    if (name == "print") return emitPrint(call);
    if (name == "panic") {
        emitPanic(cast<StringLiteralExpr>(call->args[0].value)->value, call->span);
        return nullptr;
    }
    if (name == "gc_collect") return nullptr; // nothing to collect until §15
    if (name == "abs") {
        llvm::Value* v = arg(0);
        if (type->is(TypeKind::Float)) return builder_.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, v);
        if (!type->isSigned) return v;
        llvm::Value* negative = builder_.CreateICmpSLT(v, llvm::ConstantInt::get(v->getType(), 0));
        return builder_.CreateSelect(negative, builder_.CreateNeg(v), v, "abs");
    }
    if (name == "min" || name == "max") {
        bool isMin = name == "min";
        llvm::Intrinsic::ID id = type->is(TypeKind::Float) ? (isMin ? llvm::Intrinsic::minnum : llvm::Intrinsic::maxnum)
                                 : type->isSigned          ? (isMin ? llvm::Intrinsic::smin : llvm::Intrinsic::smax)
                                                           : (isMin ? llvm::Intrinsic::umin : llvm::Intrinsic::umax);
        llvm::Value* result = arg(0);
        for (size_t i = 1; i < call->args.size(); ++i) result = builder_.CreateBinaryIntrinsic(id, result, arg(i));
        return result;
    }
    if (name == "pow") {
        llvm::Value* base = arg(0);
        llvm::Value* exp = arg(1);
        if (type->is(TypeKind::Float)) return builder_.CreateBinaryIntrinsic(llvm::Intrinsic::pow, base, exp);
        // Integer pow is a runtime loop; it panics on a negative exponent.
        LineColumn lc = sources_.lineColumn(call->span.file, call->span.begin);
        llvm::Type* i64 = builder_.getInt64Ty();
        llvm::Value* result = builder_.CreateCall(
            runtime(Runtime::PowI64),
            {builder_.CreateIntCast(base, i64, type->isSigned), builder_.CreateIntCast(exp, i64, type->isSigned),
             stringConstant(fn_->name), stringConstant(sources_.name(call->span.file)), builder_.getInt32(lc.line)});
        return builder_.CreateIntCast(result, lower(type), type->isSigned, "pow");
    }
    if (name == "sqrt") return builder_.CreateUnaryIntrinsic(llvm::Intrinsic::sqrt, arg(0));
    if (name == "floor" || name == "ceil") {
        llvm::Value* rounded =
            builder_.CreateUnaryIntrinsic(name == "floor" ? llvm::Intrinsic::floor : llvm::Intrinsic::ceil, arg(0));
        return emitConversion(rounded, call->args[0].value->type, type);
    }
    llvm_unreachable("builtin rejected by checkSupported");
}

llvm::Value* IRGen::emitPrint(CallExpr* call) {
    // Arguments are separated by a space and followed by a newline, as in Python.
    bool first = true;
    for (CallArg& a : call->args) {
        if (!first) builder_.CreateCall(runtime(Runtime::PrintStr), {stringConstant(" "), builder_.getInt64(1)});
        first = false;
        if (auto* text = dyn_cast<StringLiteralExpr>(a.value)) {
            builder_.CreateCall(runtime(Runtime::PrintStr),
                                {stringConstant(text->value), builder_.getInt64(text->value.size())});
            continue;
        }
        llvm::Value* v = emitExpr(a.value);
        const Type* t = a.value->type;
        if (t->is(TypeKind::Bool)) {
            builder_.CreateCall(runtime(Runtime::PrintBool), {builder_.CreateZExt(v, builder_.getInt8Ty())});
        } else if (t->is(TypeKind::Float)) {
            builder_.CreateCall(runtime(t->bits == 32 ? Runtime::PrintF32 : Runtime::PrintF64), {v});
        } else {
            builder_.CreateCall(runtime(t->isSigned ? Runtime::PrintI64 : Runtime::PrintU64),
                                {builder_.CreateIntCast(v, builder_.getInt64Ty(), t->isSigned)});
        }
    }
    builder_.CreateCall(runtime(Runtime::PrintEnd));
    return nullptr;
}

llvm::Value* IRGen::emitConversion(llvm::Value* value, const Type* from, const Type* to) {
    if (from == to) return value;
    llvm::Type* target = lower(to);
    if (to->isInteger()) {
        if (from->isInteger()) return builder_.CreateIntCast(value, target, from->isSigned, "conv");
        if (from->is(TypeKind::Bool)) return builder_.CreateZExt(value, target, "conv");
        // Truncates toward zero, like Python's int(); out-of-range values saturate.
        return builder_.CreateIntrinsic(to->isSigned ? llvm::Intrinsic::fptosi_sat : llvm::Intrinsic::fptoui_sat,
                                        {target, value->getType()}, {value}, {}, "conv");
    }
    if (to->is(TypeKind::Float)) {
        if (from->isInteger())
            return from->isSigned ? builder_.CreateSIToFP(value, target, "conv")
                                  : builder_.CreateUIToFP(value, target, "conv");
        if (from->is(TypeKind::Bool)) return builder_.CreateUIToFP(value, target, "conv");
        return builder_.CreateFPCast(value, target, "conv");
    }
    return value; // bool(bool)
}

} // namespace alder
