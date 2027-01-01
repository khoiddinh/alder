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

/// The type two compared operands are compared as: a view when one side is a view and the
/// other a list (the list is then passed as a view of itself).
const Type* comparedType(const Type* lhs, const Type* rhs) { return rhs->is(TypeKind::View) ? rhs : lhs; }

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

llvm::Value* IRGen::emitRaw(Expr* expr) {
    switch (expr->kind()) {
    case NodeKind::IntLiteral:
    case NodeKind::FloatLiteral:
    case NodeKind::BoolLiteral: return emitLiteral(expr);
    case NodeKind::NoneLiteral: return llvm::Constant::getNullValue(lower(expr->type));
    case NodeKind::StringLiteral: return stringLiteral(cast<StringLiteralExpr>(expr)->value);
    case NodeKind::Tuple: return emitTuple(cast<TupleExpr>(expr));
    case NodeKind::ListLiteral: return emitListLiteral(cast<ListLiteralExpr>(expr));
    case NodeKind::MapLiteral: return emitMapLiteral(cast<MapLiteralExpr>(expr));
    case NodeKind::SetLiteral: return emitSetLiteral(cast<SetLiteralExpr>(expr));
    case NodeKind::Index: return emitIndex(cast<IndexExpr>(expr));
    case NodeKind::Slice: return emitSlice(cast<SliceExpr>(expr));
    case NodeKind::Copy: return emitCopy(cast<CopyExpr>(expr));
    case NodeKind::Name: {
        Symbol* sym = cast<NameExpr>(expr)->symbol;
        if (sym->storage == Storage::Const) return emitConstant(*checker_.constValue(sym), expr->type);
        if (llvm::Value* v = readGlobalLockFree(sym, expr->type, true)) return v;
        return builder_.CreateLoad(lower(expr->type), slotFor(sym), sym->name);
    }
    case NodeKind::Unary: return emitUnary(cast<UnaryExpr>(expr));
    case NodeKind::Binary: return emitBinary(cast<BinaryExpr>(expr));
    case NodeKind::CompareChain: return emitCompareChain(cast<CompareChainExpr>(expr));
    case NodeKind::Conditional: return emitConditional(cast<ConditionalExpr>(expr));
    case NodeKind::Call: return emitCall(cast<CallExpr>(expr));
    case NodeKind::Member: return emitMember(cast<MemberExpr>(expr));
    case NodeKind::Spawn: return emitSpawn(cast<SpawnExpr>(expr));
    case NodeKind::Try: return emitTryExpr(cast<TryExpr>(expr));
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

llvm::Constant* IRGen::emitConstant(const ConstValue& value, const Type* type) {
    if (type->is(TypeKind::Optional)) { // see IRGenOptionals.cpp
        llvm::Type* lowered = lower(type);
        if (isNullable(type))
            return value.kind == ConstValue::Kind::None ? llvm::Constant::getNullValue(lowered)
                                                        : emitConstant(value, type->elem);
        auto* pair = llvm::cast<llvm::StructType>(lowered);
        if (value.kind == ConstValue::Kind::None) return llvm::Constant::getNullValue(pair);
        return llvm::ConstantStruct::get(pair, {builder_.getInt1(true), emitConstant(value, type->elem)});
    }
    switch (value.kind) {
    case ConstValue::Kind::None: return llvm::Constant::getNullValue(lower(type));
    case ConstValue::Kind::Record: { // a struct or tuple, held inline
        std::vector<const Type*> fields = checker_.recordFieldTypes(type);
        std::vector<llvm::Constant*> items;
        for (size_t k = 0; k < value.items.size(); ++k) items.push_back(emitConstant(value.items[k], fields[k]));
        return llvm::ConstantStruct::get(llvm::cast<llvm::StructType>(lower(type)), items);
    }
    case ConstValue::Kind::Int:
        if (type->is(TypeKind::Float)) return llvm::ConstantFP::get(lower(type), static_cast<double>(value.i));
        return llvm::ConstantInt::get(lower(type), llvm::APInt(type->bits, static_cast<uint64_t>(value.i),
                                                               /*isSigned=*/false, /*implicitTrunc=*/true));
    case ConstValue::Kind::Float: return llvm::ConstantFP::get(lower(type), value.f);
    case ConstValue::Kind::Bool: return builder_.getInt1(value.b);
    case ConstValue::Kind::String: return stringLiteral(value.s);
    case ConstValue::Kind::List: {
        // A constant list is static data, like a string literal: never allocated, counted or
        // freed. The type checker makes sure nothing modifies it.
        llvm::Type* elemTy = lower(type->elem);
        std::vector<llvm::Constant*> items;
        for (const ConstValue& item : value.items) items.push_back(emitConstant(item, type->elem));
        auto* arrayTy = llvm::ArrayType::get(elemTy, items.size());
        auto* data = new llvm::GlobalVariable(*module_, arrayTy, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
                                              llvm::ConstantArray::get(arrayTy, items), ".const.data");
        llvm::Constant* header = llvm::ConstantStruct::get(
            headerTy_, {builder_.getInt64(1), llvm::ConstantPointerNull::get(builder_.getPtrTy()),
                        llvm::ConstantPointerNull::get(builder_.getPtrTy()), typeInfo(type),
                        builder_.getInt32(8 /* ALDER_OBJ_IMMORTAL */), builder_.getInt32(0)});
        llvm::Constant* n = builder_.getInt64(items.size());
        auto* list = new llvm::GlobalVariable(*module_, listTy_, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
                                              llvm::ConstantStruct::get(listTy_, {header, n, n, data}), ".const.list");
        return list;
    }
    }
    llvm_unreachable("unknown constant kind");
}

llvm::Value* IRGen::emitUnary(UnaryExpr* un) {
    llvm::Value* operand = emitExpr(un->operand);
    if (un->op == UnaryOp::Not) return builder_.CreateNot(operand, "not");
    if (un->op == UnaryOp::Invert) return builder_.CreateNot(operand, "invert");
    if (hasDunders(un->operand->type)) return emitDunderCall(operand, un->operand->type, "__neg__", {});
    if (un->type->is(TypeKind::Float)) return builder_.CreateFNeg(operand, "neg");
    return emitIntOp(BinaryOp::Sub, llvm::ConstantInt::get(operand->getType(), 0), operand, un->type, un->span);
}

llvm::Value* IRGen::emitIntOp(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at) {
    if (!options_.checkOverflow) {
        switch (op) {
        case BinaryOp::Add: return builder_.CreateAdd(lhs, rhs, "add");
        case BinaryOp::Sub: return builder_.CreateSub(lhs, rhs, "sub");
        default: return builder_.CreateMul(lhs, rhs, "mul");
        }
    }
    bool s = type->isSigned;
    auto* a = dyn_cast<llvm::ConstantInt>(lhs);
    auto* b = dyn_cast<llvm::ConstantInt>(rhs);
    if (a && b) { // known now: folded, unless it overflows (then it panics when reached)
        bool overflow = false;
        const llvm::APInt &x = a->getValue(), &y = b->getValue();
        llvm::APInt r = op == BinaryOp::Add   ? (s ? x.sadd_ov(y, overflow) : x.uadd_ov(y, overflow))
                        : op == BinaryOp::Sub ? (s ? x.ssub_ov(y, overflow) : x.usub_ov(y, overflow))
                                              : (s ? x.smul_ov(y, overflow) : x.umul_ov(y, overflow));
        if (!overflow) return llvm::ConstantInt::get(lhs->getType(), r);
    }
    llvm::Intrinsic::ID id =
        op == BinaryOp::Add   ? (s ? llvm::Intrinsic::sadd_with_overflow : llvm::Intrinsic::uadd_with_overflow)
        : op == BinaryOp::Sub ? (s ? llvm::Intrinsic::ssub_with_overflow : llvm::Intrinsic::usub_with_overflow)
                              : (s ? llvm::Intrinsic::smul_with_overflow : llvm::Intrinsic::umul_with_overflow);
    llvm::Value* pair = builder_.CreateBinaryIntrinsic(id, lhs, rhs);
    const char* spelling = op == BinaryOp::Add ? "+" : op == BinaryOp::Sub ? "-" : "*";
    checkOrPanic(
        builder_.CreateExtractValue(pair, 1, "overflow"),
        [&] {
            emitPanic(std::string("integer overflow: the result of `") + spelling + "` doesn't fit `" + type->str() +
                          "`",
                      at);
        },
        "overflow");
    return builder_.CreateExtractValue(pair, 0, op == BinaryOp::Add ? "add" : op == BinaryOp::Sub ? "sub" : "mul");
}

llvm::Value* IRGen::emitBinary(BinaryExpr* bin) {
    if (bin->op == BinaryOp::And || bin->op == BinaryOp::Or) return emitLogical(bin);
    if (bin->op == BinaryOp::In || bin->op == BinaryOp::NotIn) {
        llvm::Value* item = emitExpr(bin->lhs);
        llvm::Value* found = emitMembership(item, emitExpr(bin->rhs), bin->rhs->type, bin->span);
        return bin->op == BinaryOp::In ? found : builder_.CreateNot(found, "not_in");
    }
    if (isComparison(bin->op)) {
        const Type* type = comparedType(bin->lhs->type, bin->rhs->type);
        llvm::Value* lhs = emitExprAs(bin->lhs, type);
        llvm::Value* rhs = emitExprAs(bin->rhs, type);
        return emitCompare(bin->op, lhs, rhs, type, bin->span);
    }
    if (buildsString(bin)) {
        llvm::Value* buf = createSlot(bufTy_, "concat.buf");
        builder_.CreateCall(runtime(Runtime::BufInit), {buf});
        emitStringPieces(buf, bin);
        return builder_.CreateCall(runtime(Runtime::BufToString), {buf}, "concat");
    }
    llvm::Value* lhs = emitExpr(bin->lhs);
    llvm::Value* rhs = emitExpr(bin->rhs);
    const Type* type = bin->lhs->type;
    if (hasDunders(type)) return emitDunderCall(lhs, type, binaryOpDunder(bin->op), {rhs}, {bin->rhs->type});
    if (type->is(TypeKind::String) || type->is(TypeKind::List)) return emitConcat(lhs, rhs, type);
    return emitArithmetic(bin->op, lhs, rhs, type, bin->span, bin->rhs->type);
}

llvm::Value* IRGen::emitArithmetic(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at,
                                   const Type* rhsType) {
    if (hasDunders(type)) return emitDunderCall(lhs, type, binaryOpDunder(op), {rhs}); // `v += w`
    if (type->is(TypeKind::Ptr)) return emitPtrArithmetic(op, lhs, rhs, type, rhsType);
    if (op == BinaryOp::Shl || op == BinaryOp::Shr || op == BinaryOp::LShr) return emitShift(op, lhs, rhs, type, at);
    if (op == BinaryOp::BitAnd) return builder_.CreateAnd(lhs, rhs, "and");
    if (op == BinaryOp::BitOr) return builder_.CreateOr(lhs, rhs, "or");
    if (op == BinaryOp::BitXor) return builder_.CreateXor(lhs, rhs, "xor");
    if (type->is(TypeKind::Float)) {
        switch (op) {
        case BinaryOp::Add: return builder_.CreateFAdd(lhs, rhs, "add");
        case BinaryOp::Sub: return builder_.CreateFSub(lhs, rhs, "sub");
        case BinaryOp::Mul: return builder_.CreateFMul(lhs, rhs, "mul");
        case BinaryOp::Div: return builder_.CreateFDiv(lhs, rhs, "div");
        case BinaryOp::Mod: return emitRemainder(lhs, rhs, type, at);
        default: llvm_unreachable("not an arithmetic operator");
        }
    }
    // Integers panic on overflow at -O0 and wrap in optimised builds.
    switch (op) {
    case BinaryOp::Add:
    case BinaryOp::Sub:
    case BinaryOp::Mul: return emitIntOp(op, lhs, rhs, type, at);
    case BinaryOp::Div: return emitDivide(lhs, rhs, type, at);
    case BinaryOp::Mod: return emitRemainder(lhs, rhs, type, at);
    default: llvm_unreachable("not an arithmetic operator");
    }
}

llvm::Value* IRGen::emitDivide(llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at) {
    bool isSigned = type->isSigned;
    auto* constant = dyn_cast<llvm::ConstantInt>(rhs);
    if (constant && !constant->isZero() && !(isSigned && constant->isMinusOne()))
        return isSigned ? builder_.CreateSDiv(lhs, rhs, "div") : builder_.CreateUDiv(lhs, rhs, "div");

    checkOrPanic(
        builder_.CreateICmpEQ(rhs, llvm::ConstantInt::get(rhs->getType(), 0)),
        [&] { emitPanic("division by zero", at); }, "div.by_zero");
    if (!isSigned) return builder_.CreateUDiv(lhs, rhs, "div");

    // MIN / -1 overflows, which LLVM treats as undefined: divide by 1 instead and negate,
    // which wraps like the other operators (or panics, at -O0).
    llvm::Value* minusOne = builder_.CreateICmpEQ(rhs, llvm::ConstantInt::getSigned(rhs->getType(), -1));
    if (options_.checkOverflow) {
        llvm::Value* min = llvm::ConstantInt::get(lhs->getType(),
                                                  llvm::APInt::getSignedMinValue(lhs->getType()->getIntegerBitWidth()));
        checkOrPanic(
            builder_.CreateAnd(minusOne, builder_.CreateICmpEQ(lhs, min)),
            [&] { emitPanic("integer overflow: the result of `/` doesn't fit `" + type->str() + "`", at); },
            "overflow");
    }
    llvm::Value* divisor = builder_.CreateSelect(minusOne, llvm::ConstantInt::get(rhs->getType(), 1), rhs);
    llvm::Value* quotient = builder_.CreateSDiv(lhs, divisor, "div");
    return builder_.CreateSelect(minusOne, builder_.CreateNeg(lhs), quotient, "div");
}

llvm::Value* IRGen::emitRemainder(llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at) {
    // C's `%`: the result has the dividend's sign (`-7 % 3 == -1`), so `(a / b) * b + a % b`
    // is always `a`; floats work like `fmod`. `% 0` is an error.
    if (type->is(TypeKind::Float)) {
        checkOrPanic(
            builder_.CreateFCmpOEQ(rhs, llvm::ConstantFP::get(rhs->getType(), 0.0)),
            [&] { emitPanic("modulo by zero", at); }, "mod.by_zero");
        return builder_.CreateFRem(lhs, rhs, "mod");
    }
    bool isSigned = type->isSigned;
    auto* constant = dyn_cast<llvm::ConstantInt>(rhs);
    bool safe = constant && !constant->isZero() && !(isSigned && constant->isMinusOne());
    if (!safe)
        checkOrPanic(
            builder_.CreateICmpEQ(rhs, llvm::ConstantInt::get(rhs->getType(), 0)),
            [&] { emitPanic("modulo by zero", at); }, "mod.by_zero");
    if (!isSigned) return builder_.CreateURem(lhs, rhs, "mod");
    // MIN % -1 overflows in LLVM; anything % -1 is 0, which is also what % 1 gives.
    llvm::Value* divisor = rhs;
    if (!safe) {
        llvm::Value* minusOne = builder_.CreateICmpEQ(rhs, llvm::ConstantInt::getSigned(rhs->getType(), -1));
        divisor = builder_.CreateSelect(minusOne, llvm::ConstantInt::get(rhs->getType(), 1), rhs);
    }
    return builder_.CreateSRem(lhs, divisor, "mod");
}

llvm::Value* IRGen::emitShift(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at) {
    // A shift by the width or more (or by a negative amount) is a bug: LLVM leaves it undefined.
    unsigned bits = type->bits;
    auto* constant = dyn_cast<llvm::ConstantInt>(rhs);
    bool inRange = constant && constant->getValue().ult(bits);
    if (!inRange)
        checkOrPanic(
            builder_.CreateICmpUGE(rhs, llvm::ConstantInt::get(rhs->getType(), bits)),
            [&] { emitPanic("shift amount out of range (must be 0 to " + std::to_string(bits - 1) + ")", at); },
            "shift.out_of_range");
    llvm::Value* amount = builder_.CreateZExtOrTrunc(rhs, lhs->getType());
    switch (op) {
    case BinaryOp::Shl: return builder_.CreateShl(lhs, amount, "shl");
    case BinaryOp::Shr:
        return type->isSigned ? builder_.CreateAShr(lhs, amount, "shr") : builder_.CreateLShr(lhs, amount, "shr");
    case BinaryOp::LShr: return builder_.CreateLShr(lhs, amount, "lshr");
    default: llvm_unreachable("not a shift");
    }
}

llvm::Value* IRGen::emitConditional(ConditionalExpr* c) {
    // Each side is evaluated on its own path, with its own temporaries, and gives an owned
    // value of the result's type (counted types; `producesOwned`), so the two paths agree.
    llvm::Value* cond = emitCondition(c->cond);
    llvm::BasicBlock* thenBlock = newBlock("cond.then");
    llvm::BasicBlock* elseBlock = newBlock("cond.else");
    llvm::BasicBlock* end = newBlock("cond.end");
    builder_.CreateCondBr(cond, thenBlock, elseBlock);
    auto side = [&](llvm::BasicBlock* block, Expr* e) -> std::pair<llvm::Value*, llvm::BasicBlock*> {
        enter(block);
        FullExpr full(*this);
        llvm::Value* v = isCounted(c->type) ? emitMovable(e, c->type, false) : emitExprAs(e, c->type);
        full.finish();
        llvm::BasicBlock* from = builder_.GetInsertBlock();
        builder_.CreateBr(end);
        return {v, from};
    };
    auto [a, aFrom] = side(thenBlock, c->then);
    auto [b, bFrom] = side(elseBlock, c->otherwise);
    enter(end);
    llvm::PHINode* phi = builder_.CreatePHI(lower(c->type), 2, "cond");
    phi->addIncoming(a, aFrom);
    phi->addIncoming(b, bFrom);
    return phi;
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
    llvm::Value* rhs = emitCondition(bin->rhs); // its temporaries only exist on this path
    llvm::BasicBlock* rhsEnd = builder_.GetInsertBlock();
    builder_.CreateBr(end);
    enter(end);
    llvm::PHINode* phi = builder_.CreatePHI(builder_.getInt1Ty(), 2, isAnd ? "and" : "or");
    phi->addIncoming(builder_.getInt1(!isAnd), lhsEnd);
    phi->addIncoming(rhs, rhsEnd);
    return phi;
}

llvm::Value* IRGen::emitCompare(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at) {
    using P = llvm::CmpInst::Predicate;
    if (type->is(TypeKind::Tuple)) {
        if (op != BinaryOp::Eq && op != BinaryOp::Ne) return emitTupleOrder(op, lhs, rhs, type, at);
        llvm::Value* equal = emitEquals(lhs, rhs, type, location(at));
        return op == BinaryOp::Ne ? builder_.CreateNot(equal, "ne") : equal;
    }
    if (type->is(TypeKind::Class) || type->is(TypeKind::Interface)) {
        // The class's dunder (`__lt__`, `__eq__`, …); `!=` is `not ==`, and `==` without
        // `__eq__` is identity, as in Python.
        if (type->is(TypeKind::Class) && op != BinaryOp::Eq && op != BinaryOp::Ne)
            return emitDunderCall(lhs, type, binaryOpDunder(op), {rhs});
        llvm::Value* equal = emitEquals(lhs, rhs, type, location(at));
        return op == BinaryOp::Ne ? builder_.CreateNot(equal, "ne") : equal;
    }
    if (type->is(TypeKind::String) || type->is(TypeKind::List) || type->is(TypeKind::View) || type->isMapOrSet()) {
        // Strings, lists, views, maps and sets: `==`/`!=` by contents; strings also order (by
        // code point).
        llvm::Value* equal = nullptr;
        if (op == BinaryOp::Eq || op == BinaryOp::Ne) {
            equal = type->is(TypeKind::String)
                        ? builder_.CreateICmpNE(builder_.CreateCall(runtime(Runtime::StrEq), {lhs, rhs}),
                                                builder_.getInt8(0))
                        : emitEquals(lhs, rhs, type, location(at));
            return op == BinaryOp::Eq ? equal : builder_.CreateNot(equal, "ne");
        }
        llvm::Value* order = builder_.CreateCall(runtime(Runtime::StrCmp), {lhs, rhs}, "order");
        lhs = order;
        rhs = builder_.getInt64(0);
        type = nullptr; // compare the order as a signed integer below
    }
    if (type && type->is(TypeKind::Float)) {
        // Ordered comparisons are false when either side is NaN; `!=` is then true, as in Python.
        P p = op == BinaryOp::Eq   ? P::FCMP_OEQ
              : op == BinaryOp::Ne ? P::FCMP_UNE
              : op == BinaryOp::Lt ? P::FCMP_OLT
              : op == BinaryOp::Le ? P::FCMP_OLE
              : op == BinaryOp::Gt ? P::FCMP_OGT
                                   : P::FCMP_OGE;
        return builder_.CreateFCmp(p, lhs, rhs, "cmp");
    }
    bool isSigned = !type || (type->isInteger() && type->isSigned);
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
    std::vector<Expr*>& operands = chain->operands;
    llvm::BasicBlock* end = newBlock("chain.end");
    std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> results;
    // Counted operands after the first are only evaluated on some paths, so each is held in a
    // slot (null until evaluated) and all are released where the paths meet.
    std::vector<Counted> held(operands.size(), Counted{nullptr, nullptr});
    for (size_t k = 1; k < operands.size(); ++k) {
        if (!isCounted(operands[k]->type)) continue;
        llvm::Type* type = lower(operands[k]->type);
        llvm::AllocaInst* slot = createSlot(type, "chain.operand");
        builder_.CreateStore(llvm::Constant::getNullValue(type), slot);
        held[k] = {slot, operands[k]->type};
    }
    llvm::Value* left = emitExpr(operands[0]);
    for (size_t k = 0; k < chain->ops.size(); ++k) {
        Expr* rightExpr = operands[k + 1];
        llvm::Value* right;
        if (held[k + 1].value) {
            FullExpr full(*this);
            right = emitOwned(rightExpr, nullptr);
            builder_.CreateStore(right, held[k + 1].value);
        } else {
            right = emitExpr(rightExpr);
        }
        BinaryOp op = chain->ops[k];
        llvm::Value* holds;
        if (op == BinaryOp::In || op == BinaryOp::NotIn) {
            holds = emitMembership(left, right, rightExpr->type, chain->span);
            if (op == BinaryOp::NotIn) holds = builder_.CreateNot(holds, "not_in");
        } else {
            const Type* type = comparedType(operands[k]->type, rightExpr->type);
            llvm::Value* l = type != operands[k]->type ? listToView(left) : left;
            llvm::Value* r = type != rightExpr->type ? listToView(right) : right;
            holds = emitCompare(op, l, r, type, chain->span);
        }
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
    for (Counted& h : held)
        if (h.value) emitRelease(builder_.CreateLoad(lower(h.type), h.value), h.type);
    return phi;
}

// ============================================================================
// Calls
// ============================================================================

llvm::Value* IRGen::emitCall(CallExpr* call) {
    if (isa<SizedExpr>(call->callee)) // int{32}(x) and friends
        return emitConversion(emitExpr(call->args[0].value), call->args[0].value->type, call->type);
    if (auto* member = dyn_cast<MemberExpr>(call->callee)) {
        const Type* base = member->base->type;
        if (base && base->isMapOrSet()) return emitMapMethod(call, member);
        return emitMethodCall(call, member);
    }
    if (auto* index = dyn_cast<IndexExpr>(call->callee)) {
        auto* name = dyn_cast<NameExpr>(index->base);
        if (name && name->symbol && name->symbol->kind == SymbolKind::BuiltinFunction && name->name == "alloc")
            return emitAlloc(call);
        if (call->type->is(TypeKind::Ptr)) return emitExpr(call->args[0].value); // `ptr[U](p)`: the same address
    }
    if (isa<IndexExpr>(call->callee)) { // list[T](), map[K, V](), set[T](), channel[T](): empty
        if (call->type->is(TypeKind::Channel)) return emitChannelNew(call->type);
        if (call->type->isMapOrSet())
            return builder_.CreateCall(runtime(Runtime::MapNew), {typeInfo(call->type)}, "map");
        return builder_.CreateCall(runtime(Runtime::ListNew), {typeInfo(call->type), builder_.getInt64(0)}, "list");
    }

    Symbol* sym = cast<NameExpr>(call->callee)->symbol;
    if (sym->kind == SymbolKind::BuiltinFunction) return emitBuiltinCall(call, sym->name);
    if (sym->kind == SymbolKind::BuiltinType) // int(x), float(x)
        return emitConversion(emitExpr(call->args[0].value), call->args[0].value->type, call->type);
    if (sym->kind == SymbolKind::Class) return emitConstruct(call, sym);
    if (sym->kind == SymbolKind::Struct) return emitStructConstruct(call, sym);
    return emitUserCall(call, cast<FuncDecl>(sym->decl));
}

llvm::Value* IRGen::emitUserCall(CallExpr* call, FuncDecl* fn) {
    // Into the standard library from the program: a panic in there is reported here.
    if (sources_.isLibrary(fn->span.file) && !sources_.isLibrary(call->span.file)) {
        auto* caller = module_->getOrInsertGlobal("alder_std_caller", builder_.getPtrTy(), [&] {
            auto* g = new llvm::GlobalVariable(*module_, builder_.getPtrTy(), false, llvm::GlobalValue::ExternalLinkage,
                                               nullptr, "alder_std_caller");
            g->setThreadLocal(true);
            return g;
        });
        builder_.CreateStore(location(call->span), caller);
    }
    return emitCallWith(call, checker_.signature(fn), functions_.at(fn), nullptr, "");
}

llvm::Value* IRGen::emitCallWith(CallExpr* call, const Signature& sig, llvm::FunctionCallee callee, llvm::Value* self,
                                 const char* name) {
    // A `ref` element (`f(ref xs[i])`) or field (`f(ref p.x)`) is passed by write-back: its value
    // is copied into a temporary, the callee gets the temporary's address, and the value is
    // stored back after the call (for an element, checking the index again, since the callee
    // may have shrunk the list).
    struct WriteBack {
        llvm::Value* temp;
        std::function<llvm::Value*()> address; // where it goes back, worked out again after the call
        const Type* type;
    };
    std::vector<WriteBack> writeBacks;
    std::vector<llvm::Value*> handedOver; // `copy` arguments, which the callee will own

    // Evaluated in the order written (keyword arguments may have been moved), each into its
    // parameter's place.
    std::vector<llvm::Value*> given(call->args.size());
    for (size_t k : call->argOrder()) {
        Expr* arg = call->args[k].value;
        const Type* paramType = sig.params[k];
        switch (sig.modes[k]) {
        case ParamMode::Ref:
            if (isa<IndexExpr>(arg) || (isa<MemberExpr>(arg) && !cast<MemberExpr>(arg)->staticMember)) {
                if (inVariable(arg)) { // a field of a struct variable: its own storage
                    given[k] = placeAddress(arg);
                    break;
                }
                // Each part is worked out once; the address again after the call.
                auto memo = std::make_shared<PlaceMemo>();
                llvm::Value* temp = createSlot(lower(paramType), "ref.temp");
                llvm::Value* value = builder_.CreateLoad(lower(paramType), placeAddress(arg, memo.get()));
                if (isCounted(paramType)) emitRetain(value, paramType); // the temporary's count
                builder_.CreateStore(value, temp);
                writeBacks.push_back({temp, [this, arg, memo] { return placeAddress(arg, memo.get()); }, paramType});
                given[k] = temp;
            } else if (auto* member = dyn_cast<MemberExpr>(arg)) {
                given[k] = slotFor(member->staticMember); // a static field is a global
            } else {
                given[k] = slotFor(cast<NameExpr>(arg)->symbol); // the variable's own storage
            }
            break;
        case ParamMode::Copy:
            // The callee gets a deep copy it owns, or the object itself if nothing else can see it.
            // Until the call takes it, it's a temporary: a later argument may raise.
            if (isCounted(paramType)) {
                given[k] = emitCopyOf(arg, paramType);
                addTemp(given[k], paramType);
                handedOver.push_back(given[k]);
            } else {
                given[k] = emitExpr(arg);
            }
            break;
        case ParamMode::Default:
        case ParamMode::Final:
            given[k] = emitExprAs(arg, paramType);
            if (byPointer(paramType, sig.modes[k])) given[k] = spill(given[k], "arg"); // the caller's copy
            break;
        }
    }
    std::vector<llvm::Value*> args;
    if (self) args.push_back(self);
    args.insert(args.end(), given.begin(), given.end());
    releaseLock(); // the callee takes the lock again if it needs it
    llvm::CallInst* result = builder_.CreateCall(callee, args);
    if (threaded_ && fn_->writes) setLockWrite(true); // the callee's statements cleared it
    if (!result->getType()->isVoidTy()) result->setName(name);
    for (llvm::Value* v : handedOver) // the callee has them now
        std::erase_if(*fn_->temps, [&](const Counted& c) { return c.value == v; });
    // Values passed back through `ref` are written back whether or not the call raises.
    for (WriteBack& w : writeBacks) storeValue(builder_.CreateLoad(lower(w.type), w.temp), w.address(), w.type);
    if (!sig.raises.empty()) return checkRaised(result);
    return result->getType()->isVoidTy() ? nullptr : result;
}

llvm::Value* IRGen::emitBuiltinCall(CallExpr* call, const std::string& name) {
    auto arg = [&](size_t i) { return emitExpr(call->args[i].value); };
    const Type* type = call->type;

    if (std::optional<int> order = checker_.atomicOrder(call)) return emitAtomic(call, name, *order);
    if (name == "print") return emitPrint(call);
    if (name == "panic") {
        Expr* message = call->args[0].value;
        if (auto* text = dyn_cast<StringLiteralExpr>(message)) {
            emitPanic(text->value, call->span);
        } else {
            llvm::Value* s = emitExpr(message);
            llvm::Value* data = builder_.CreateConstInBoundsGEP1_64(builder_.getInt8Ty(), s, sizeOf(stringTy_));
            llvm::Value* len = builder_.CreateLoad(builder_.getInt64Ty(), builder_.CreateStructGEP(stringTy_, s, 1));
            builder_.CreateCall(runtime(Runtime::Panic), {data, len, location(call->span)});
            builder_.CreateUnreachable();
        }
        return nullptr;
    }
    if (name == "len") return emitLen(arg(0), call->args[0].value->type);
    if (name == "str") return emitStr(arg(0), call->args[0].value->type, call->span);
    if (name == "_list_set_len") {
        emitListSetLen(arg(0), arg(1), call->args[0].value->type);
        return nullptr;
    }
    if (name == "ord") return builder_.CreateCall(runtime(Runtime::StrOrd), {arg(0), location(call->span)}, "code");
    if (name == "chr") return builder_.CreateCall(runtime(Runtime::StrChr), {arg(0), location(call->span)}, "char");
    if (name == "input") {
        llvm::Value* prompt = call->args.empty() ? llvm::ConstantPointerNull::get(builder_.getPtrTy()) : arg(0);
        return builder_.CreateCall(runtime(Runtime::Input), {prompt}, "line");
    }
    if (name == "gc_collect") return builder_.CreateCall(runtime(Runtime::GcCollect), {}, "collected");
    if (name == "abs") {
        llvm::Value* v = arg(0);
        if (type->is(TypeKind::Float)) return builder_.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, v);
        if (!type->isSigned) return v;
        llvm::Value* negative = builder_.CreateICmpSLT(v, llvm::ConstantInt::get(v->getType(), 0));
        return builder_.CreateSelect(negative, builder_.CreateNeg(v), v, "abs");
    }
    if (name == "min" || name == "max") return emitMinMax(call, name == "min");
    if (name == "pow") {
        llvm::Value* base = arg(0);
        llvm::Value* exp = arg(1);
        if (type->is(TypeKind::Float)) return builder_.CreateBinaryIntrinsic(llvm::Intrinsic::pow, base, exp);
        // Integer pow is a runtime loop; it panics on a negative exponent.
        llvm::Type* i64 = builder_.getInt64Ty();
        llvm::Value* result = builder_.CreateCall(
            runtime(Runtime::PowI64), {builder_.CreateIntCast(base, i64, type->isSigned),
                                       builder_.CreateIntCast(exp, i64, type->isSigned), location(call->span)});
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

llvm::Value* IRGen::emitMinMax(CallExpr* call, bool isMin) {
    const Type* type = call->type;
    // The combining step for two values of `type`.
    auto pick = [&](llvm::Value* a, llvm::Value* b) -> llvm::Value* {
        if (type->is(TypeKind::String)) {
            llvm::Value* order = builder_.CreateCall(runtime(Runtime::StrCmp), {b, a});
            llvm::Value* better = isMin ? builder_.CreateICmpSLT(order, builder_.getInt64(0))
                                        : builder_.CreateICmpSGT(order, builder_.getInt64(0));
            return builder_.CreateSelect(better, b, a); // ties keep the first, as in Python
        }
        llvm::Intrinsic::ID id = type->is(TypeKind::Float) ? (isMin ? llvm::Intrinsic::minnum : llvm::Intrinsic::maxnum)
                                 : type->isSigned          ? (isMin ? llvm::Intrinsic::smin : llvm::Intrinsic::smax)
                                                           : (isMin ? llvm::Intrinsic::umin : llvm::Intrinsic::umax);
        return builder_.CreateBinaryIntrinsic(id, a, b);
    };

    Expr* first = call->args[0].value;
    if (call->args.size() == 1 && (first->type->is(TypeKind::List) || first->type->is(TypeKind::View))) {
        // min(xs): the smallest element; an empty list panics, as in Python.
        Sequence seq = sequence(emitExpr(first), first->type, location(first->span));
        std::string fname = isMin ? "min" : "max";
        checkOrPanic(
            builder_.CreateICmpEQ(seq.len, builder_.getInt64(0)),
            [&] { emitPanic(fname + "() of an empty list", call->span); }, "minmax.empty");
        llvm::Type* elemTy = lower(type);
        llvm::Value* best = createSlot(elemTy, "best");
        builder_.CreateStore(builder_.CreateLoad(elemTy, seq.data), best);
        llvm::Value* counter = createSlot(builder_.getInt64Ty(), "i");
        builder_.CreateStore(builder_.getInt64(1), counter);
        llvm::BasicBlock* cond = newBlock("minmax.cond");
        llvm::BasicBlock* body = newBlock("minmax.body");
        llvm::BasicBlock* end = newBlock("minmax.end");
        builder_.CreateBr(cond);
        enter(cond);
        llvm::Value* i = builder_.CreateLoad(builder_.getInt64Ty(), counter);
        builder_.CreateCondBr(builder_.CreateICmpSLT(i, seq.len), body, end);
        enter(body);
        llvm::Value* item = builder_.CreateLoad(elemTy, builder_.CreateInBoundsGEP(elemTy, seq.data, i));
        builder_.CreateStore(pick(builder_.CreateLoad(elemTy, best), item), best);
        builder_.CreateStore(builder_.CreateAdd(i, builder_.getInt64(1)), counter);
        builder_.CreateBr(cond);
        enter(end);
        llvm::Value* result = builder_.CreateLoad(elemTy, best, fname);
        if (isCounted(type)) emitRetain(result, type); // an element: take a count of its own
        return result;
    }
    llvm::Value* result = emitExpr(first);
    for (size_t i = 1; i < call->args.size(); ++i) result = pick(result, emitExpr(call->args[i].value));
    if (isCounted(type)) emitRetain(result, type); // one of the arguments, which are borrowed
    return result;
}

llvm::Value* IRGen::emitConversion(llvm::Value* value, const Type* from, const Type* to) {
    if (from == to) return value;
    if (from->is(TypeKind::String)) return emitParse(value, to); // raises ValueError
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
