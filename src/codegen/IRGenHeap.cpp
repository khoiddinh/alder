// Strings, lists and views: literals, element access, slices, list methods and loops.
//
// Layouts follow runtime/alder_rt.h. Element access is generated inline for each element type
// (a bounds check, then one load or store); the runtime is only called to allocate, grow and
// copy.
#include "codegen/IRGen.h"

#include <llvm/IR/Constants.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ErrorHandling.h>
#include <llvm/Support/SaveAndRestore.h>

using llvm::cast;
using llvm::dyn_cast;

namespace alder {

namespace {

// Field numbers in the LLVM struct types (see IRGen::declareRuntimeTypes).
constexpr unsigned kStringChars = 2;
constexpr unsigned kListLen = 1, kListCap = 2, kListData = 3;
constexpr unsigned kViewList = 0, kViewStart = 1, kViewLen = 2;
constexpr uint32_t kKindList = 2, kKindView = 3, kKindMap = 4, kKindSet = 5, kObjImmortal = 8;
constexpr uint32_t kTypeOrdered = 1, kTypeGc = 2;
constexpr uint32_t kKeyInt = 1, kKeyUInt = 2, kKeyFloat = 3, kKeyBool = 4, kKeyString = 5;

int64_t countCodePoints(const std::string& text) {
    int64_t n = 0;
    for (unsigned char c : text) n += (c & 0xC0) != 0x80;
    return n;
}

} // namespace

// ============================================================================
// Constants
// ============================================================================

llvm::Constant* IRGen::stringLiteral(const std::string& text) {
    // A literal is a static string object marked immortal: no allocation, never counted or freed.
    auto it = stringLiterals_.find(text);
    if (it != stringLiterals_.end()) return it->second;
    auto* textTy = llvm::ArrayType::get(builder_.getInt8Ty(), text.size() + 1);
    auto* literalTy =
        llvm::StructType::get(context_, {headerTy_, builder_.getInt64Ty(), builder_.getInt64Ty(), textTy});
    llvm::Constant* stringType = module_->getOrInsertGlobal("alder_string_type", typeInfoTy_);
    llvm::Constant* null = llvm::ConstantPointerNull::get(builder_.getPtrTy());
    llvm::Constant* header =
        llvm::ConstantStruct::get(headerTy_, {builder_.getInt64(1), null, null, stringType,
                                              builder_.getInt32(kObjImmortal), builder_.getInt32(0)});
    llvm::Constant* value = llvm::ConstantStruct::get(
        literalTy, {header, builder_.getInt64(text.size()), builder_.getInt64(countCodePoints(text)),
                    llvm::ConstantDataArray::getString(context_, text, /*AddNull=*/true)});
    // Read-only: counting never writes to an immortal object, and the optimiser can then see
    // the flag and drop the counting altogether.
    auto* g = new llvm::GlobalVariable(*module_, literalTy, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
                                       value, ".str.obj");
    g->setAlignment(llvm::Align(8));
    return stringLiterals_[text] = g;
}

llvm::Constant* IRGen::elementTypeInfo(const Type* elem) {
    if (elem->is(TypeKind::String)) return module_->getOrInsertGlobal("alder_string_type", typeInfoTy_);
    if (elem->is(TypeKind::List) || elem->isMapOrSet()) return typeInfo(elem);
    if (elem->is(TypeKind::Thread) || elem->is(TypeKind::Channel)) return threadTypeInfo(elem);
    if (elem->is(TypeKind::View)) return viewTypeInfo(elem); // the runtime only needs to know it holds a list
    if (elem->is(TypeKind::Class) && !elem->isStruct()) return layoutOf(elem->decl).info;
    if (elem->is(TypeKind::Interface)) return interfaceTypeInfo(elem);
    if (elem->is(TypeKind::Optional) && isNullable(elem)) return elementTypeInfo(elem->elem); // null is `none`
    if (isCounted(elem)) return structElementInfo(elem); // a struct, or an optional one, holding references
    return llvm::ConstantPointerNull::get(builder_.getPtrTy());
}

llvm::Constant* IRGen::typeInfo(const Type* type) {
    auto it = typeInfos_.find(type);
    if (it != typeInfos_.end()) return it->second;
    uint32_t kind = kKindList, flags = 0, keyKind = 0, keySize = 0;
    int64_t elemSize = 0;
    llvm::Constant* elemInfo = llvm::ConstantPointerNull::get(builder_.getPtrTy());
    if (type->isMapOrSet()) {
        const Type* key = type->keyType();
        kind = type->is(TypeKind::Map) ? kKindMap : kKindSet;
        flags = type->ordered ? kTypeOrdered : 0;
        keyKind = key->is(TypeKind::String)  ? kKeyString
                  : key->is(TypeKind::Float) ? kKeyFloat
                  : key->is(TypeKind::Bool)  ? kKeyBool
                  : key->isSigned            ? kKeyInt
                                             : kKeyUInt;
        keySize = static_cast<uint32_t>(sizeOf(lower(key)));
        if (type->is(TypeKind::Map)) { // a set's values take no space
            elemSize = static_cast<int64_t>(sizeOf(lower(type->elem)));
            elemInfo = elementTypeInfo(type->elem);
        }
    } else {
        elemSize = static_cast<int64_t>(sizeOf(lower(type->elem)));
        elemInfo = elementTypeInfo(type->elem);
    }
    if (mayFormCycle({type, nullptr})) flags |= kTypeGc;
    llvm::Constant* value = llvm::ConstantStruct::get(
        typeInfoTy_, {cString(type->str()), builder_.getInt32(kind), builder_.getInt32(flags),
                      builder_.getInt64(elemSize), elemInfo, builder_.getInt32(keyKind), builder_.getInt32(keySize)});
    auto* g = new llvm::GlobalVariable(*module_, typeInfoTy_, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
                                       value, "alder.type." + type->str());
    return typeInfos_[type] = g;
}

llvm::Constant* IRGen::viewTypeInfo(const Type* viewType) {
    auto it = typeInfos_.find(viewType);
    if (it != typeInfos_.end()) return it->second;
    llvm::Constant* value = llvm::ConstantStruct::get(
        typeInfoTy_, {cString(viewType->str()), builder_.getInt32(kKindView), builder_.getInt32(0),
                      builder_.getInt64(sizeOf(viewTy_)), llvm::ConstantPointerNull::get(builder_.getPtrTy()),
                      builder_.getInt32(0), builder_.getInt32(0)});
    auto* g = new llvm::GlobalVariable(*module_, typeInfoTy_, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
                                       value, "alder.type." + viewType->str());
    return typeInfos_[viewType] = g;
}

// ============================================================================
// Lists and views
// ============================================================================

llvm::Value* IRGen::emitNewList(const Expr* site, const Type* type, int64_t cap) {
    if (stackObjects_.count(site)) { // never used after its variable's block: in this frame
        llvm::Value* list = createSlot(listTy_, "stack.list");
        builder_.CreateCall(runtime(Runtime::ListInitStack), {list, typeInfo(type), builder_.getInt64(cap)});
        return list;
    }
    return builder_.CreateCall(runtime(Runtime::ListNew), {typeInfo(type), builder_.getInt64(cap)}, "list");
}

llvm::Value* IRGen::emitListLiteral(ListLiteralExpr* list) {
    const Type* type = list->type;
    std::vector<llvm::Value*> items;
    for (Expr* e : list->elements) items.push_back(emitOwned(e, type->elem)); // the list keeps them
    llvm::Value* result = emitNewList(list, type, static_cast<int64_t>(items.size()));
    if (!items.empty()) {
        llvm::Type* elemTy = lower(type->elem);
        llvm::Value* data = builder_.CreateLoad(builder_.getPtrTy(), listField(result, kListData));
        for (size_t i = 0; i < items.size(); ++i)
            builder_.CreateStore(items[i], builder_.CreateConstInBoundsGEP1_64(elemTy, data, i));
        builder_.CreateStore(builder_.getInt64(static_cast<int64_t>(items.size())), listField(result, kListLen));
    }
    return result;
}

llvm::Value* IRGen::toIndex(llvm::Value* value, const Type* type) {
    if (!type) return value; // already an i64 (a loop counter)
    return builder_.CreateIntCast(value, builder_.getInt64Ty(), type->isSigned, "index");
}

llvm::Value* IRGen::listToView(llvm::Value* list) {
    llvm::Value* len = builder_.CreateLoad(builder_.getInt64Ty(), listField(list, kListLen));
    llvm::Value* view = llvm::PoisonValue::get(viewTy_);
    view = builder_.CreateInsertValue(view, list, kViewList);
    view = builder_.CreateInsertValue(view, builder_.getInt64(0), kViewStart);
    return builder_.CreateInsertValue(view, len, kViewLen, "view");
}

IRGen::Sequence IRGen::sequence(llvm::Value* seqValue, const Type* seqType, llvm::Value* loc) {
    llvm::Type* elemTy = lower(seqType->elem);
    llvm::Type* i64 = builder_.getInt64Ty();
    if (seqType->is(TypeKind::List)) {
        llvm::Value* data = builder_.CreateLoad(builder_.getPtrTy(), listField(seqValue, kListData));
        llvm::Value* len = builder_.CreateLoad(i64, listField(seqValue, kListLen), "len");
        return {data, len};
    }
    // A view: check it still fits its list, which may have shrunk since the view was made.
    llvm::Value* list = builder_.CreateExtractValue(seqValue, kViewList);
    llvm::Value* start = builder_.CreateExtractValue(seqValue, kViewStart);
    llvm::Value* len = builder_.CreateExtractValue(seqValue, kViewLen, "len");
    llvm::Value* listLen = builder_.CreateLoad(i64, listField(list, kListLen));
    llvm::Value* tooLong = builder_.CreateICmpSGT(builder_.CreateAdd(start, len), listLen);
    llvm::Value* failed = builder_.CreateAnd(builder_.CreateICmpSGT(len, builder_.getInt64(0)), tooLong);
    checkOrPanic(
        failed,
        [&] {
            builder_.CreateCall(runtime(Runtime::PanicView),
                                {builder_.CreateSub(len, builder_.getInt64(1)), len, listLen, loc});
        },
        "view.shrunk");
    llvm::Value* listData = builder_.CreateLoad(builder_.getPtrTy(), listField(list, kListData));
    return {builder_.CreateInBoundsGEP(elemTy, listData, start, "data"), len};
}

llvm::Value* IRGen::elementAddress(llvm::Value* seqValue, const Type* seqType, llvm::Value* index,
                                   const Type* indexType, SourceSpan at) {
    if (seqType->is(TypeKind::Ptr)) return ptrElement(seqValue, seqType, toIndex(index, indexType), at);
    llvm::Type* elemTy = lower(seqType->elem);
    llvm::Type* i64 = builder_.getInt64Ty();
    llvm::Value* i = toIndex(index, indexType);
    llvm::Constant* loc = location(at);
    // A negative index counts from the end.
    auto normalize = [&](llvm::Value* len) {
        return builder_.CreateSelect(builder_.CreateICmpSLT(i, builder_.getInt64(0)), builder_.CreateAdd(i, len), i,
                                     "i");
    };
    if (seqType->is(TypeKind::List)) {
        // Both loaded before the check, so in a loop the optimiser can keep them in registers
        // (a load after the check only runs when it passes, so it can't be moved out).
        llvm::Value* len = builder_.CreateLoad(i64, listField(seqValue, kListLen), "len");
        llvm::Value* data = builder_.CreateLoad(builder_.getPtrTy(), listField(seqValue, kListData), "data");
        // One unsigned compare for the common case, 0 <= i < len; a negative index is worked
        // out only when that fails.
        llvm::BasicBlock* from = builder_.GetInsertBlock();
        llvm::BasicBlock* other = newBlock("index.other");
        llvm::BasicBlock* found = newBlock("index.found");
        llvm::MDBuilder weights(context_);
        builder_.CreateCondBr(builder_.CreateICmpULT(i, len), found, other, weights.createLikelyBranchWeights());
        enter(other);
        llvm::Value* fromEnd = builder_.CreateAdd(i, len, "i");
        llvm::Value* bad =
            builder_.CreateOr(builder_.CreateICmpSGE(i, builder_.getInt64(0)), builder_.CreateICmpUGE(fromEnd, len));
        checkOrPanic(
            bad, [&] { builder_.CreateCall(runtime(Runtime::PanicIndex), {i, len, cString("list"), loc}); },
            "index.out_of_range");
        llvm::BasicBlock* fromOther = builder_.GetInsertBlock();
        builder_.CreateBr(found);
        enter(found);
        llvm::PHINode* n = builder_.CreatePHI(i64, 2, "i");
        n->addIncoming(i, from);
        n->addIncoming(fromEnd, fromOther);
        return builder_.CreateInBoundsGEP(elemTy, data, n, "element");
    }
    // A view: the index must be inside the view, and the view's element inside the list now.
    llvm::Value* list = builder_.CreateExtractValue(seqValue, kViewList);
    llvm::Value* start = builder_.CreateExtractValue(seqValue, kViewStart);
    llvm::Value* len = builder_.CreateExtractValue(seqValue, kViewLen, "len");
    llvm::Value* listLen = builder_.CreateLoad(i64, listField(list, kListLen));
    llvm::Value* n = normalize(len);
    llvm::Value* position = builder_.CreateAdd(start, n);
    llvm::Value* failed = builder_.CreateOr(builder_.CreateICmpUGE(n, len), builder_.CreateICmpUGE(position, listLen));
    checkOrPanic(
        failed, [&] { builder_.CreateCall(runtime(Runtime::PanicView), {i, len, listLen, loc}); },
        "index.out_of_range");
    llvm::Value* data = builder_.CreateLoad(builder_.getPtrTy(), listField(list, kListData));
    return builder_.CreateInBoundsGEP(elemTy, data, position, "element");
}

llvm::Value* IRGen::emitIndex(IndexExpr* index) {
    if (index->base->type->is(TypeKind::Map)) return emitMapIndex(index);
    if (index->tupleIndex >= 0) { // a constant position: the element is just there
        llvm::Value* item =
            builder_.CreateExtractValue(emitExpr(index->base), static_cast<unsigned>(index->tupleIndex), "item");
        if (isCounted(index->type)) emitRetain(item, index->type); // read with a count of its own
        return item;
    }
    Expr* base = index->base;
    Expr* i = index->indices[0];
    llvm::Value* baseValue = emitExpr(base);
    llvm::Value* indexValue = emitExpr(i);
    if (hasDunders(base->type)) return emitDunderCall(baseValue, base->type, "__getitem__", {indexValue}, {i->type});
    if (base->type->is(TypeKind::String))
        return builder_.CreateCall(runtime(Runtime::StrIndex),
                                   {baseValue, toIndex(indexValue, i->type), location(index->span)}, "char");
    const Type* elemType = base->type->is(TypeKind::List) ? base->type->elem : nullptr;
    if (lockFreeReads() && elemType && readsLockFree(elemType)) {
        // A number or bool in a list: the length, buffer and element read without a lock
        // (the element only if it's in range, so a mixed-up read can't go past the buffer).
        llvm::Type* elemTy = lower(base->type->elem);
        llvm::Type* i64 = builder_.getInt64Ty();
        llvm::Value* at = toIndex(indexValue, i->type);
        auto normalize = [&](llvm::Value* len) {
            return builder_.CreateSelect(builder_.CreateICmpSLT(at, builder_.getInt64(0)), builder_.CreateAdd(at, len),
                                         at, "i");
        };
        auto* pairTy = llvm::StructType::get(context_, {i64, elemTy});
        // Read instead of an element out of range: zero, or an object that's never counted.
        llvm::Constant* spareValue = elemTy->isPointerTy() ? immortalObject() : llvm::Constant::getNullValue(elemTy);
        auto* spare = new llvm::GlobalVariable(*module_, elemTy, true, llvm::GlobalValue::PrivateLinkage, spareValue,
                                               "read.spare");
        bool counted = isCounted(elemType);
        llvm::Value* read = lockFreeRead(
            baseValue,
            [&] {
                llvm::LoadInst* len =
                    builder_.CreateLoad(i64, builder_.CreateStructGEP(listTy_, baseValue, kListLen), "len");
                len->setAtomic(llvm::AtomicOrdering::Acquire); // then the buffer it needs
                len->setAlignment(llvm::Align(8));
                llvm::Value* data = builder_.CreateLoad(
                    builder_.getPtrTy(), builder_.CreateStructGEP(listTy_, baseValue, kListData), "data");
                llvm::Value* n = normalize(len);
                llvm::Value* where = builder_.CreateSelect(builder_.CreateICmpULT(n, len),
                                                           builder_.CreateInBoundsGEP(elemTy, data, n), spare);
                llvm::Value* pair = builder_.CreateInsertValue(llvm::PoisonValue::get(pairTy), len, 0);
                return builder_.CreateInsertValue(pair, builder_.CreateLoad(elemTy, where, "item"), 1);
            },
            counted ? std::function<void(llvm::Value*)>(
                          [&](llvm::Value* v) { emitRetain(builder_.CreateExtractValue(v, 1), elemType); })
                    : nullptr,
            counted ? std::function<void(llvm::Value*)>(
                          [&](llvm::Value* v) { emitRelease(builder_.CreateExtractValue(v, 1), elemType); })
                    : nullptr);
        llvm::Value* len = builder_.CreateExtractValue(read, 0, "len");
        llvm::Constant* loc = location(index->span);
        // (Out of range, the spare object was counted: nothing to give back, it's never freed.)
        checkOrPanic(
            builder_.CreateICmpUGE(normalize(len), len),
            [&] { builder_.CreateCall(runtime(Runtime::PanicIndex), {at, len, cString("list"), loc}); },
            "index.out_of_range");
        return builder_.CreateExtractValue(read, 1, "item");
    }
    llvm::Value* address = elementAddress(baseValue, base->type, indexValue, i->type, index->span);
    llvm::Value* item = builder_.CreateLoad(lower(base->type->elem), address, "item");
    // An element is read with a count of its own: the list could drop it while it's in use.
    if (isCounted(index->type)) emitRetain(item, index->type);
    return item;
}

std::pair<llvm::Value*, llvm::Value*> IRGen::sliceBounds(llvm::Value* len, SliceExpr* slice) {
    llvm::Value* zero = builder_.getInt64(0);
    auto bound = [&](Expr* e, llvm::Value* missing) -> llvm::Value* {
        if (!e) return missing;
        llvm::Value* b = toIndex(emitExpr(e), e->type);
        b = builder_.CreateSelect(builder_.CreateICmpSLT(b, zero), builder_.CreateAdd(b, len), b);
        b = builder_.CreateSelect(builder_.CreateICmpSLT(b, zero), zero, b);
        return builder_.CreateSelect(builder_.CreateICmpSGT(b, len), len, b);
    };
    llvm::Value* start = bound(slice->start, zero);
    llvm::Value* stop = bound(slice->stop, len);
    llvm::Value* count = builder_.CreateSub(stop, start);
    count = builder_.CreateSelect(builder_.CreateICmpSLT(count, zero), zero, count, "count");
    return {start, count};
}

llvm::Value* IRGen::emitSlice(SliceExpr* slice) {
    const Type* type = slice->base->type;
    llvm::Value* base = emitExpr(slice->base);
    llvm::Type* i64 = builder_.getInt64Ty();

    if (type->is(TypeKind::String)) { // s[a:b], counted in characters
        llvm::Value* chars = builder_.CreateLoad(i64, builder_.CreateStructGEP(stringTy_, base, kStringChars));
        auto [start, count] = sliceBounds(chars, slice);
        return builder_.CreateCall(runtime(Runtime::StrSubstr), {base, start, count}, "slice");
    }

    // The list underneath, the offset of this list or view in it, and its length.
    llvm::Value *list, *offset, *len;
    if (type->is(TypeKind::List)) {
        list = base;
        offset = builder_.getInt64(0);
        len = builder_.CreateLoad(i64, listField(base, kListLen), "len");
    } else {
        list = builder_.CreateExtractValue(base, kViewList);
        offset = builder_.CreateExtractValue(base, kViewStart);
        len = builder_.CreateExtractValue(base, kViewLen);
    }
    auto [start, count] = sliceBounds(len, slice);
    llvm::Value* first = builder_.CreateAdd(offset, start);

    if (slice->isView) { // xs{a:b}: a window, nothing copied; it counts its list
        builder_.CreateCall(refCountFunction(true), {list});
        llvm::Value* view = llvm::PoisonValue::get(viewTy_);
        view = builder_.CreateInsertValue(view, list, kViewList);
        view = builder_.CreateInsertValue(view, first, kViewStart);
        return builder_.CreateInsertValue(view, count, kViewLen, "view");
    }
    if (type->is(TypeKind::View)) sequence(base, type, location(slice->span)); // the view must still fit
    return builder_.CreateCall(runtime(Runtime::ListCopyRange), {list, first, count}, "slice");
}

llvm::Value* IRGen::emitCopy(CopyExpr* copy) {
    if (!isCounted(copy->type)) return emitExpr(copy->operand); // a plain value
    return emitCopyOf(copy->operand, copy->type);
}

llvm::Value* IRGen::emitLen(llvm::Value* value, const Type* type) {
    llvm::Type* i64 = builder_.getInt64Ty();
    if (type->is(TypeKind::String))
        return builder_.CreateLoad(i64, builder_.CreateStructGEP(stringTy_, value, kStringChars), "len");
    if (type->is(TypeKind::View)) return builder_.CreateExtractValue(value, kViewLen, "len");
    if (type->isMapOrSet()) return builder_.CreateLoad(i64, builder_.CreateStructGEP(mapTy_, value, 1), "len");
    if (hasDunders(type)) return emitDunderCall(value, type, "__len__", {});
    if (lockFreeReads())
        return lockFreeRead(
            value, [&] { return builder_.CreateLoad(i64, builder_.CreateStructGEP(listTy_, value, kListLen), "len"); });
    return builder_.CreateLoad(i64, listField(value, kListLen), "len");
}

void IRGen::emitAppend(llvm::Value* list, llvm::Value* element, const Type* listType) {
    llvm::Type* i64 = builder_.getInt64Ty();
    llvm::Value* lenPtr = listField(list, kListLen);
    llvm::Value* len = builder_.CreateLoad(i64, lenPtr, "len");
    llvm::Value* cap = builder_.CreateLoad(i64, listField(list, kListCap), "cap");
    llvm::BasicBlock* grow = newBlock("append.grow");
    llvm::BasicBlock* store = newBlock("append.store");
    builder_.CreateCondBr(builder_.CreateICmpEQ(len, cap), grow, store);
    enter(grow);
    builder_.CreateCall(runtime(Runtime::ListGrow), {list, builder_.CreateAdd(len, builder_.getInt64(1))});
    builder_.CreateBr(store);
    enter(store);
    llvm::Value* data = builder_.CreateLoad(builder_.getPtrTy(), listField(list, kListData));
    builder_.CreateStore(element, builder_.CreateInBoundsGEP(lower(listType->elem), data, len)); // takes its count
    builder_.CreateStore(builder_.CreateAdd(len, builder_.getInt64(1)), lenPtr);
}

/// `_list_set_len(xs, n)`: growing (the std's `append`) zeroes the new slots, so storing into
/// one releases nothing; shrinking (its `pop`) releases what the dropped elements held.
void IRGen::emitListSetLen(llvm::Value* list, llvm::Value* n, const Type* listType) {
    llvm::Type* i64 = builder_.getInt64Ty();
    llvm::Type* elemTy = lower(listType->elem);
    llvm::Value* lenPtr = listField(list, kListLen);
    llvm::Value* len = builder_.CreateLoad(i64, lenPtr, "len");
    llvm::BasicBlock* growing = newBlock("setlen.grow");
    llvm::BasicBlock* shrinking = newBlock("setlen.shrink");
    llvm::BasicBlock* done = newBlock("setlen.done");
    builder_.CreateCondBr(builder_.CreateICmpSGT(n, len), growing, shrinking);

    enter(growing);
    llvm::Value* cap = builder_.CreateLoad(i64, listField(list, kListCap), "cap");
    llvm::BasicBlock* realloc = newBlock("setlen.realloc");
    llvm::BasicBlock* zero = newBlock("setlen.zero");
    builder_.CreateCondBr(builder_.CreateICmpSGT(n, cap), realloc, zero);
    enter(realloc);
    builder_.CreateCall(runtime(Runtime::ListGrow), {list, n});
    builder_.CreateBr(zero);
    enter(zero);
    llvm::Value* data = builder_.CreateLoad(builder_.getPtrTy(), listField(list, kListData));
    llvm::Value* size = builder_.getInt64(module_->getDataLayout().getTypeAllocSize(elemTy));
    builder_.CreateMemSet(builder_.CreateInBoundsGEP(elemTy, data, len), builder_.getInt8(0),
                          builder_.CreateMul(builder_.CreateSub(n, len), size), llvm::MaybeAlign(8));
    builder_.CreateStore(n, lenPtr);
    builder_.CreateBr(done);

    enter(shrinking);
    if (isCounted(listType->elem))
        builder_.CreateCall(runtime(Runtime::ListTruncate), {list, n});
    else
        builder_.CreateStore(n, lenPtr);
    builder_.CreateBr(done);
    enter(done);
}

void IRGen::emitExtend(llvm::Value* list, llvm::Value* source, const Type* sourceType, SourceSpan at) {
    // `xs += ys`: append the elements of a list or view, in place.
    if (sourceType->is(TypeKind::List)) {
        builder_.CreateCall(runtime(Runtime::ListExtend),
                            {list, source, builder_.getInt64(0), emitLen(source, sourceType)});
        return;
    }
    sequence(source, sourceType, location(at)); // the view must still fit its list
    builder_.CreateCall(runtime(Runtime::ListExtend), {list, builder_.CreateExtractValue(source, kViewList),
                                                       builder_.CreateExtractValue(source, kViewStart),
                                                       builder_.CreateExtractValue(source, kViewLen)});
}

namespace {
/// `a + b` on strings.
const BinaryExpr* stringJoin(const Expr* expr) {
    auto* bin = dyn_cast<BinaryExpr>(expr);
    return bin && bin->op == BinaryOp::Add && bin->lhs->type->is(TypeKind::String) &&
                   bin->rhs->type->is(TypeKind::String)
               ? bin
               : nullptr;
}

/// `str(x)` of something that isn't a string: its argument.
const Expr* formatted(const Expr* expr) {
    auto* call = dyn_cast<CallExpr>(expr);
    auto* name = call ? dyn_cast<NameExpr>(call->callee) : nullptr;
    if (!name || !name->symbol || name->symbol->kind != SymbolKind::BuiltinFunction || name->name != "str" ||
        call->args.size() != 1)
        return nullptr;
    return call->args[0].value->type->is(TypeKind::String) ? nullptr : call->args[0].value;
}
} // namespace

bool IRGen::buildsString(const Expr* expr) {
    size_t pieces = 0;
    bool formats = false;
    std::function<void(const Expr*)> walk = [&](const Expr* e) {
        if (const BinaryExpr* join = stringJoin(e)) {
            walk(join->lhs);
            walk(join->rhs);
            return;
        }
        ++pieces;
        formats = formats || formatted(e);
    };
    walk(expr);
    return pieces > 2 || formats;
}

void IRGen::emitStringPieces(llvm::Value* buf, Expr* expr) {
    if (const BinaryExpr* join = stringJoin(expr)) {
        emitStringPieces(buf, join->lhs);
        emitStringPieces(buf, join->rhs);
        return;
    }
    if (const Expr* value = formatted(expr)) {
        emitFormat(buf, emitExpr(const_cast<Expr*>(value)), value->type, /*quoted=*/false, location(expr->span));
        return;
    }
    if (auto* text = dyn_cast<StringLiteralExpr>(expr)) {
        builder_.CreateCall(runtime(Runtime::BufLit),
                            {buf, cString(text->value), builder_.getInt64(static_cast<int64_t>(text->value.size()))});
        return;
    }
    builder_.CreateCall(runtime(Runtime::BufStr), {buf, emitExpr(expr)});
}

llvm::Value* IRGen::emitConcat(llvm::Value* lhs, llvm::Value* rhs, const Type* type) {
    if (type->is(TypeKind::String)) return builder_.CreateCall(runtime(Runtime::StrConcat), {lhs, rhs}, "concat");
    return builder_.CreateCall(runtime(Runtime::ListConcat), {lhs, rhs}, "concat");
}

// ============================================================================
// Loops over strings, lists and views
// ============================================================================

void IRGen::emitSequenceLoop(llvm::Value* seqValue, const Type* seqType, SourceSpan at,
                             const std::function<void(llvm::Value* index, llvm::Value* element)>& body, bool byRef) {
    llvm::Type* i64 = builder_.getInt64Ty();
    llvm::AllocaInst* counter = createSlot(i64, "for.index");
    builder_.CreateStore(builder_.getInt64(0), counter);
    // A string's length is fixed; a view's too. A list's is read again every step, so a loop
    // that appends to the list it walks also visits the new elements, as in Python.
    llvm::Value* fixedLen = seqType->is(TypeKind::List) ? nullptr : emitLen(seqValue, seqType);

    llvm::BasicBlock* cond = newBlock("for.cond");
    llvm::BasicBlock* bodyBlock = newBlock("for.body");
    llvm::BasicBlock* inc = newBlock("for.inc");
    llvm::BasicBlock* end = newBlock("for.end");
    builder_.CreateBr(cond);

    enter(cond);
    quiescent(); // each step
    llvm::Value* i = builder_.CreateLoad(i64, counter, "i");
    llvm::Value* len = fixedLen ? fixedLen : emitLen(seqValue, seqType);
    builder_.CreateCondBr(builder_.CreateICmpSLT(i, len), bodyBlock, end);

    enter(bodyBlock);
    llvm::Value* element; // with a count of its own, for the loop variable
    if (seqType->is(TypeKind::String)) {
        element = builder_.CreateCall(runtime(Runtime::StrIndex), {seqValue, i, location(at)}, "char");
    } else if (byRef) {
        element = elementAddress(seqValue, seqType, i, nullptr, at);
    } else {
        element = builder_.CreateLoad(lower(seqType->elem), elementAddress(seqValue, seqType, i, nullptr, at), "item");
        if (isCounted(seqType->elem)) emitRetain(element, seqType->elem);
    }
    {
        LoopTargets targets{end, inc, fn_->scopes.size()};
        llvm::SaveAndRestore inLoop(fn_->loop, &targets);
        pushScope(); // one iteration's: the loop variable and the body's variables
        body(i, element);
        popScope();
    }
    if (blockOpen()) builder_.CreateBr(inc);

    enter(inc);
    llvm::Value* current = builder_.CreateLoad(i64, counter);
    builder_.CreateStore(builder_.CreateAdd(current, builder_.getInt64(1)), counter);
    builder_.CreateBr(cond);
    enter(end);
}

} // namespace alder
