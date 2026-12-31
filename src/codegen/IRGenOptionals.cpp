// Optionals (`T?`) and `match` on them.
//
// A `T?` whose `T` is counted (a string, list, view, map, set, object or interface value) is
// stored exactly like a `T`, with a null object pointer for `none`: no extra space, and
// releasing `none` already does nothing. The runtime treats a null reference as `none`
// wherever it counts, copies or freezes, so lists, maps and fields of such optionals need
// nothing special. Any other `T?` (numbers, bools) is `{i1 present, T value}`, with `none`
// all zeros. `T??` is `T?` (the type checker folds it), so the two never nest.
#include "codegen/IRGen.h"

namespace alder {

using llvm::cast;
using llvm::dyn_cast;
using llvm::isa;

bool IRGen::isNullable(const Type* optional) {
    const Type* e = optional->elem;
    return (isCounted(e) && !isRecord(e)) || e->is(TypeKind::Ptr); // a pointer: null is `none`
}

llvm::Value* IRGen::isSome(llvm::Value* value, const Type* optional) {
    if (!isNullable(optional)) return builder_.CreateExtractValue(value, 0, "some");
    const Type* elem = optional->elem;
    if (elem->is(TypeKind::View) || elem->is(TypeKind::Interface)) value = builder_.CreateExtractValue(value, 0);
    return builder_.CreateIsNotNull(value, "some");
}

llvm::Value* IRGen::unwrap(llvm::Value* value, const Type* optional) {
    return isNullable(optional) ? value : builder_.CreateExtractValue(value, 1, "value");
}

llvm::Value* IRGen::wrapSome(llvm::Value* value, const Type* optional) {
    if (isNullable(optional)) return value;
    llvm::Value* pair = llvm::PoisonValue::get(lower(optional));
    pair = builder_.CreateInsertValue(pair, builder_.getTrue(), 0);
    return builder_.CreateInsertValue(pair, value, 1, "some");
}

llvm::Value* IRGen::mapSome(llvm::Value* value, const Type* optional, llvm::Type* resultType,
                            const std::function<llvm::Value*(llvm::Value*)>& someFn) {
    llvm::BasicBlock* start = builder_.GetInsertBlock();
    llvm::BasicBlock* some = newBlock("opt.some");
    llvm::BasicBlock* end = newBlock("opt.end");
    builder_.CreateCondBr(isSome(value, optional), some, end);
    enter(some);
    llvm::Value* result = someFn(unwrap(value, optional));
    llvm::BasicBlock* someEnd = builder_.GetInsertBlock();
    builder_.CreateBr(end);
    enter(end);
    llvm::PHINode* phi = builder_.CreatePHI(resultType, 2);
    phi->addIncoming(llvm::Constant::getNullValue(resultType), start);
    phi->addIncoming(result, someEnd);
    return phi;
}

llvm::Value* IRGen::convertOptional(llvm::Value* value, const Type* from, const Type* to) {
    if (from->is(TypeKind::None)) return llvm::Constant::getNullValue(lower(to));
    if (!from->is(TypeKind::Optional)) return wrapSome(convert(value, from, to->elem), to);
    // `Dog?` as `Animal?` is the same pointer; as `Named?` it needs an itable, unless it's `none`.
    if (!converts(from->elem, to->elem)) return value;
    return mapSome(value, from, lower(to),
                   [&](llvm::Value* v) { return wrapSome(convert(v, from->elem, to->elem), to); });
}

void IRGen::emitMatchOptional(MatchStmt* stmt, llvm::Value* subject) {
    // The first `case none:` or `_` takes `none`; the first binding or `_` takes the value. The
    // type checker made sure both exist, and warned about cases after them.
    const Type* type = stmt->subject->type;
    const MatchCase* noneCase = nullptr;
    const MatchCase* someCase = nullptr;
    for (const MatchCase& c : stmt->cases) {
        bool wildcard = isa<WildcardPattern>(c.pattern);
        if (!noneCase && (wildcard || isa<NonePattern>(c.pattern))) noneCase = &c;
        if (!someCase && (wildcard || isa<NamePattern>(c.pattern))) someCase = &c;
    }
    llvm::BasicBlock* end = newBlock("match.end");
    llvm::BasicBlock* someBlock = newBlock("match.some");
    llvm::BasicBlock* noneBlock = noneCase == someCase ? someBlock : newBlock("match.none");
    builder_.CreateCondBr(isSome(subject, type), someBlock, noneBlock);

    enter(someBlock);
    if (someCase) {
        pushScope(); // the binding's
        if (auto* binding = dyn_cast<NamePattern>(someCase->pattern)) {
            llvm::Value* value = unwrap(subject, type);
            if (isCounted(type->elem)) emitRetain(value, type->elem);
            initVariable(binding->symbol, value);
        }
        emitBlock(someCase->body);
        popScope();
        if (blockOpen()) builder_.CreateBr(end);
    } else {
        builder_.CreateUnreachable();
    }
    if (noneBlock != someBlock) {
        enter(noneBlock);
        if (noneCase) {
            emitBlock(noneCase->body);
            if (blockOpen()) builder_.CreateBr(end);
        } else {
            builder_.CreateUnreachable();
        }
    }
    enter(end);
}

} // namespace alder
