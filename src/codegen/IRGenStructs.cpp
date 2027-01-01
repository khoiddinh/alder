// Structs (§13): value types, stored inline as a plain LLVM struct (no header, no count).
//
// A struct holding counted values (strings, lists, objects, …) is counted through them:
// retaining or releasing it retains or releases each such field, which `forEachRef` finds
// (through nested structs and optionals too). Its methods take `self` by address, the
// variable's, field's or element's own storage when the receiver is one (so `ref self` and
// `pts[i].x = v` change it in place), else a temporary copy. As a list element or map value it
// gets a type info of kind ALDER_KIND_STRUCT listing where its references are, so the runtime
// can count, copy and freeze them. Converted to an interface it's copied into a heap box: an
// object whose class info has the struct's references (moved past the header) and a `__str__`
// hook, paired with an itable of thunks that call the struct's methods on the boxed value.
#include "codegen/IRGen.h"

#include <llvm/IR/InstIterator.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/Support/SaveAndRestore.h>

namespace alder {

using llvm::cast;
using llvm::dyn_cast;
using llvm::dyn_cast_or_null;
using llvm::isa;

namespace {
constexpr uint32_t kKindClass = 6, kTypeGc = 2; // runtime/alder_rt.h
constexpr uint32_t kKindStruct = 8;
constexpr uint64_t kHeaderSize = 40; // sizeof(AlderObject)
} // namespace

IRGen::StructLayout& IRGen::structLayout(const Symbol* sym) {
    auto it = structs_.find(sym);
    if (it != structs_.end()) return it->second;
    StructLayout layout;
    layout.sym = sym;
    std::vector<llvm::Type*> members;
    for (Symbol* m : sym->memberOrder) {
        if (m->kind != SymbolKind::Field || m->isStatic) continue;
        layout.fieldIndex[m] = static_cast<unsigned>(members.size());
        layout.fields.push_back(m);
        members.push_back(lower(m->type));
    }
    layout.type = llvm::StructType::create(context_, members, "alder.struct." + sym->name);
    Symbol* init = sym->findMember("__init__");
    layout.init = init && init->kind == SymbolKind::Method ? dyn_cast_or_null<FuncDecl>(init->decl) : nullptr;
    return structs_[sym] = std::move(layout);
}

void IRGen::declareStructs(ModuleNode* module) {
    std::vector<ClassDecl*> decls;
    for (Node* item : module->items)
        if (auto* cls = dyn_cast<ClassDecl>(item); cls && cls->isStruct) decls.push_back(cls);
    for (ClassDecl* cls : decls) allTypes_.push_back(cls->symbol);
    for (ClassDecl* cls : decls) structLayout(cls->symbol);
    for (ClassDecl* cls : decls) {
        for (FuncDecl* m : cls->methods) declareFunction(m);
        for (FieldDecl* f : cls->fields)
            if (f->isStatic) {
                llvm::Type* type = lower(f->symbol->type);
                slots_[f->symbol] = new llvm::GlobalVariable(
                    *module_, type, /*isConstant=*/false, llvm::GlobalValue::InternalLinkage,
                    llvm::Constant::getNullValue(type), "alder.static." + irName(cls->symbol) + "." + f->name);
            }
        StructLayout& layout = structLayout(cls->symbol);
        if (!layout.init) continue;
        // `alder.S.new(args…)`: the defaults, then `__init__` on them; {S, error} if it raises.
        const Signature& sig = checker_.signature(layout.init);
        std::vector<llvm::Type*> params;
        llvm::Function* initFn = functions_.at(layout.init);
        for (unsigned a = 1; a < initFn->arg_size(); ++a) params.push_back(initFn->getArg(a)->getType());
        llvm::Type* ret = layout.type;
        if (!sig.raises.empty()) ret = llvm::StructType::get(context_, {layout.type, builder_.getPtrTy()});
        layout.ctor =
            llvm::Function::Create(llvm::FunctionType::get(ret, params, false), llvm::Function::InternalLinkage,
                                   "alder." + irName(cls->symbol) + ".new", module_.get());
    }
    for (ClassDecl* cls : decls) emitStructConstructor(cls);
}

void IRGen::storeDefaults(llvm::Value* address, const StructLayout& layout) {
    for (const Symbol* field : layout.fields) {
        auto* decl = dyn_cast_or_null<FieldDecl>(field->decl);
        if (!decl || !decl->init) continue;
        DebugLine line(*this, decl->span);
        FullExpr full(*this);
        llvm::Value* value = emitOwned(decl->init, field->type);
        builder_.CreateStore(value, builder_.CreateStructGEP(layout.type, address, layout.fieldIndex.at(field)));
    }
}

void IRGen::emitStructConstructor(ClassDecl* cls) {
    StructLayout& layout = structLayout(cls->symbol);
    if (!layout.ctor) return;
    llvm::Function* f = layout.ctor;
    llvm::IRBuilderBase::InsertPointGuard keep(builder_);
    FunctionState state{f, cls->name, nullptr};
    llvm::SaveAndRestore current(fn_, &state);
    debugFunction(f, cls->span, cls->name);
    builder_.SetInsertPoint(llvm::BasicBlock::Create(context_, "entry", f));
    llvm::AllocaInst* self = createSlot(layout.type, "self");
    builder_.CreateStore(llvm::Constant::getNullValue(layout.type), self);
    storeDefaults(self, layout);
    std::vector<llvm::Value*> args{self};
    for (llvm::Argument& a : f->args()) args.push_back(&a);
    llvm::Value* result = builder_.CreateCall(functions_.at(layout.init), args);
    const Type* type = checker_.typeOf(cls->symbol);
    if (!f->getReturnType()->isStructTy() || f->getReturnType() == layout.type) {
        builder_.CreateRet(builder_.CreateLoad(layout.type, self, "value"));
        return;
    }
    llvm::Type* ret = f->getReturnType();
    llvm::Value* none = llvm::ConstantPointerNull::get(builder_.getPtrTy());
    llvm::BasicBlock* raised = newBlock("raised");
    llvm::BasicBlock* ok = newBlock("ok");
    builder_.CreateCondBr(builder_.CreateIsNotNull(result), raised, ok);
    enter(raised); // the fields set so far are released
    emitRelease(builder_.CreateLoad(layout.type, self), type);
    builder_.CreateRet(builder_.CreateInsertValue(llvm::Constant::getNullValue(ret), result, 1));
    enter(ok);
    llvm::Value* value = builder_.CreateLoad(layout.type, self, "value");
    builder_.CreateRet(
        builder_.CreateInsertValue(builder_.CreateInsertValue(llvm::PoisonValue::get(ret), value, 0), none, 1));
}

llvm::Value* IRGen::emitStructConstruct(CallExpr* call, Symbol* sym) {
    StructLayout& layout = structLayout(sym);
    if (layout.init) return emitCallWith(call, checker_.signature(layout.init), layout.ctor, nullptr, "new");
    // Without `__init__`: the fields in order, then the defaults of any not given.
    llvm::Value* value = llvm::PoisonValue::get(layout.type);
    std::vector<llvm::Value*> given(call->args.size()); // in the order written
    for (size_t i : call->argOrder())
        if (i < layout.fields.size()) given[i] = emitOwned(call->args[i].value, layout.fields[i]->type);
    for (size_t i = 0; i < layout.fields.size(); ++i) {
        const Symbol* field = layout.fields[i];
        llvm::Value* v;
        if (i < call->args.size()) {
            v = given[i];
        } else if (auto* decl = dyn_cast_or_null<FieldDecl>(field->decl); decl && decl->init) {
            v = emitOwned(decl->init, field->type);
        } else {
            v = llvm::Constant::getNullValue(lower(field->type));
        }
        value = builder_.CreateInsertValue(value, v, static_cast<unsigned>(i));
    }
    return value;
}

// ============================================================================
// Tuples: anonymous structs
// ============================================================================

llvm::Value* IRGen::emitTuple(TupleExpr* tuple) {
    // Each element owned, so the tuple owns what it holds (`a, b = b, a` is then safe).
    llvm::Value* value = llvm::PoisonValue::get(lower(tuple->type));
    for (size_t i = 0; i < tuple->elements.size(); ++i)
        value = builder_.CreateInsertValue(value, emitOwned(tuple->elements[i], tuple->type->elems[i]),
                                           static_cast<unsigned>(i));
    return value;
}

void IRGen::emitUnpack(UnpackStmt* unpack) {
    FullExpr full(*this);
    // The whole value first, owned: its elements then move into the targets, so a target that
    // also appears on the right (`a, b = b, a`) has already been read.
    const Type* type = unpack->value->type;
    llvm::Value* value = emitMovable(unpack->value, type, false);
    for (size_t i = 0; i < unpack->targets.size(); ++i) {
        UnpackTarget& t = unpack->targets[i];
        const Type* elemType = type->elems[i];
        llvm::Value* elem = builder_.CreateExtractValue(value, static_cast<unsigned>(i), t.name);
        if (!t.symbol) { // `_`: dropped
            if (isCounted(elemType)) emitRelease(elem, elemType);
            continue;
        }
        Symbol* sym = t.symbol;
        elem = convert(elem, elemType, sym->type);
        if (t.declares) {
            if (sym->storage == Storage::Final) elem = emitFreeze(elem, sym->type);
            initVariable(sym, elem);
        } else {
            storeValue(elem, slotFor(sym), sym->type);
        }
    }
}

// ============================================================================
// Places: where a value lives, for reading a field, changing it in place, or `ref self`
// ============================================================================

bool IRGen::inVariable(const Expr* expr) {
    while (auto* member = dyn_cast<MemberExpr>(expr)) {
        if (member->staticMember) return true;
        if (!member->base->type || !member->base->type->isStruct()) return false;
        expr = member->base;
    }
    return isa<NameExpr>(expr);
}

llvm::Value* IRGen::placeAddress(Expr* expr, PlaceMemo* memo) {
    auto once = [&](Expr* e) {
        if (!memo) return emitExpr(e);
        auto it = memo->find(e);
        if (it != memo->end()) return it->second;
        return (*memo)[e] = emitExpr(e);
    };
    if (auto* name = dyn_cast<NameExpr>(expr)) {
        Symbol* sym = name->symbol;
        if (!sym ||
            (sym->kind != SymbolKind::Local && sym->kind != SymbolKind::Param && sym->kind != SymbolKind::Global))
            return nullptr;
        return slotFor(sym);
    }
    if (auto* member = dyn_cast<MemberExpr>(expr)) {
        if (Symbol* s = member->staticMember) return s->kind == SymbolKind::Field ? slotFor(s) : nullptr;
        const Type* base = member->base->type;
        if (!base || !base->is(TypeKind::Class)) return nullptr;
        Symbol* field = base->decl->findMember(member->member);
        if (!field || field->kind != SymbolKind::Field) return nullptr;
        if (!base->isStruct()) return fieldAddress(once(member->base), layoutOf(base->decl), field);
        llvm::Value* at = placeAddress(member->base, memo);
        if (!at) return nullptr;
        const StructLayout& layout = structLayout(base->decl);
        return builder_.CreateStructGEP(layout.type, at, layout.fieldIndex.at(field), member->member + ".addr");
    }
    if (auto* index = dyn_cast<IndexExpr>(expr)) {
        const Type* base = index->base->type;
        if (!base || !(base->is(TypeKind::List) || base->is(TypeKind::View) || base->is(TypeKind::Ptr))) return nullptr;
        Expr* i = index->indices[0];
        llvm::Value* seq = once(index->base);
        return elementAddress(seq, base, once(i), i->type, index->span);
    }
    return nullptr;
}

llvm::Value* IRGen::receiverAddress(Expr* expr) {
    if (llvm::Value* at = placeAddress(expr)) return at;
    return spill(emitExpr(expr), "receiver"); // a temporary: methods get a copy to work on
}

// ============================================================================
// References inside values
// ============================================================================

std::vector<const Type*> IRGen::recordFields(const Type* type) {
    if (type->is(TypeKind::Tuple)) return type->elems;
    std::vector<const Type*> fields;
    for (const Symbol* f : structLayout(type->decl).fields) fields.push_back(f->type);
    return fields;
}

void IRGen::forEachRef(llvm::Value* value, const Type* type, bool maybeNull,
                       const std::function<void(llvm::Value*, bool)>& fn) {
    switch (type->kind) {
    case TypeKind::String:
    case TypeKind::List:
    case TypeKind::Map:
    case TypeKind::Set:
    case TypeKind::Thread:
    case TypeKind::Channel: fn(value, maybeNull); return;
    case TypeKind::View:
    case TypeKind::Interface: fn(builder_.CreateExtractValue(value, 0), maybeNull); return;
    case TypeKind::Class:
        if (!type->isStruct()) {
            fn(value, maybeNull);
            return;
        }
        [[fallthrough]];
    case TypeKind::Tuple: {
        std::vector<const Type*> fields = recordFields(type);
        for (size_t i = 0; i < fields.size(); ++i)
            if (isCounted(fields[i]))
                forEachRef(builder_.CreateExtractValue(value, static_cast<unsigned>(i)), fields[i], maybeNull, fn);
        return;
    }
    case TypeKind::Optional: // `none` is all zeros, so every reference inside may be null
        if (!isCounted(type->elem)) return;
        forEachRef(isNullable(type) ? value : builder_.CreateExtractValue(value, 1), type->elem, true, fn);
        return;
    default: return;
    }
}

void IRGen::refOffsets(const Type* type, int64_t base, std::vector<int64_t>& out) {
    const llvm::DataLayout& dl = module_->getDataLayout();
    switch (type->kind) {
    case TypeKind::String:
    case TypeKind::List:
    case TypeKind::Map:
    case TypeKind::Set:
    case TypeKind::Thread:
    case TypeKind::Channel:
    case TypeKind::View:      // its list
    case TypeKind::Interface: // its object
        out.push_back(base);
        return;
    case TypeKind::Class:
        if (!type->isStruct()) {
            out.push_back(base);
            return;
        }
        [[fallthrough]];
    case TypeKind::Tuple: {
        std::vector<const Type*> fields = recordFields(type);
        const llvm::StructLayout* sl = dl.getStructLayout(cast<llvm::StructType>(lower(type)));
        for (size_t i = 0; i < fields.size(); ++i)
            refOffsets(fields[i], base + static_cast<int64_t>(sl->getElementOffset(static_cast<unsigned>(i))), out);
        return;
    }
    case TypeKind::Optional:
        if (!isCounted(type->elem)) return;
        if (isNullable(type)) {
            refOffsets(type->elem, base, out);
        } else {
            const llvm::StructLayout* sl = dl.getStructLayout(cast<llvm::StructType>(lower(type)));
            refOffsets(type->elem, base + static_cast<int64_t>(sl->getElementOffset(1)), out);
        }
        return;
    default: return;
    }
}

llvm::Constant* IRGen::refOffsetArray(const std::vector<int64_t>& offsets, const std::string& name) {
    if (offsets.empty()) return llvm::ConstantPointerNull::get(builder_.getPtrTy());
    std::vector<llvm::Constant*> values;
    for (int64_t o : offsets) values.push_back(builder_.getInt64(o));
    auto* arrayType = llvm::ArrayType::get(builder_.getInt64Ty(), values.size());
    return new llvm::GlobalVariable(*module_, arrayType, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
                                    llvm::ConstantArray::get(arrayType, values), name);
}

llvm::Constant* IRGen::structElementInfo(const Type* type) {
    auto it = typeInfos_.find(type);
    if (it != typeInfos_.end()) return it->second;
    std::vector<int64_t> offsets;
    refOffsets(type, 0, offsets);
    llvm::Type* ptr = builder_.getPtrTy();
    llvm::Constant* base = llvm::ConstantStruct::get(
        typeInfoTy_, {cString(type->str()), builder_.getInt32(kKindStruct), builder_.getInt32(0),
                      builder_.getInt64(static_cast<int64_t>(sizeOf(lower(type)))), llvm::ConstantPointerNull::get(ptr),
                      builder_.getInt32(0), builder_.getInt32(0)});
    llvm::Constant* info = llvm::ConstantStruct::get(
        classInfoTy_, {base, builder_.getInt64(static_cast<int64_t>(offsets.size())),
                       refOffsetArray(offsets, "alder.refs." + type->str()), llvm::ConstantPointerNull::get(ptr),
                       llvm::ConstantPointerNull::get(ptr), llvm::ConstantPointerNull::get(ptr)});
    auto* g = new llvm::GlobalVariable(*module_, classInfoTy_, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
                                       info, "alder.type." + type->str());
    return typeInfos_[type] = g;
}

// ============================================================================
// Copying, freezing, equality, printing
// ============================================================================

FuncDecl* IRGen::structMethod(const Type* type, const char* name) {
    Symbol* m = type->decl->findMember(name);
    return m && m->kind == SymbolKind::Method ? dyn_cast_or_null<FuncDecl>(m->decl) : nullptr;
}

llvm::Value* IRGen::copyValue(llvm::Value* value, const Type* type) {
    if (!isCounted(type)) return value;
    switch (type->kind) {
    case TypeKind::String:
    case TypeKind::Thread:  // the same thread
    case TypeKind::Channel: // the same channel
    case TypeKind::View:    // a view field shares its list, like a view variable would
        emitRetain(value, type);
        return value;
    case TypeKind::List:
    case TypeKind::Map:
    case TypeKind::Set: return builder_.CreateCall(runtime(Runtime::DeepCopy), {value}, "copy");
    case TypeKind::Interface:
        return builder_.CreateInsertValue(
            value, builder_.CreateCall(runtime(Runtime::DeepCopy), {builder_.CreateExtractValue(value, 0)}), 0, "copy");
    case TypeKind::Class:
        if (!type->isStruct()) return builder_.CreateCall(runtime(Runtime::DeepCopy), {value}, "copy");
        if (FuncDecl* hook = structMethod(type, "__copy__"))
            return builder_.CreateCall(functions_.at(hook), {spill(value, "copy.self")}, "copy");
        [[fallthrough]];
    case TypeKind::Tuple: {
        std::vector<const Type*> fields = recordFields(type);
        for (size_t i = 0; i < fields.size(); ++i) {
            const Type* ft = fields[i];
            if (!isCounted(ft)) continue;
            unsigned k = static_cast<unsigned>(i);
            value = builder_.CreateInsertValue(value, copyValue(builder_.CreateExtractValue(value, k), ft), k);
        }
        return value;
    }
    case TypeKind::Optional:
        if (isNullable(type) && !type->elem->is(TypeKind::String) && !type->elem->is(TypeKind::View))
            return copyValue(value, type->elem); // the runtime copies `none` as `none`
        return mapSome(value, type, lower(type),
                       [&](llvm::Value* v) { return wrapSome(copyValue(v, type->elem), type); });
    default: return value;
    }
}

llvm::Value* IRGen::freezeStruct(llvm::Value* value, const Type* type) {
    std::vector<const Type*> fields = recordFields(type);
    for (size_t i = 0; i < fields.size(); ++i) {
        const Type* ft = fields[i];
        if (!isCounted(ft)) continue;
        unsigned k = static_cast<unsigned>(i);
        value = builder_.CreateInsertValue(value, emitFreeze(builder_.CreateExtractValue(value, k), ft), k);
    }
    return value;
}

llvm::Value* IRGen::structEquals(llvm::Value* lhs, llvm::Value* rhs, const Type* type, llvm::Value* loc) {
    if (isStructType(type))
        if (FuncDecl* eq = structMethod(type, "__eq__"))
            return builder_.CreateCall(functions_.at(eq), {spill(lhs, "eq.self"), rhs}, "eq");
    // Field by field, stopping at the first difference.
    std::vector<const Type*> fields = recordFields(type);
    llvm::BasicBlock* end = newBlock("eq.end");
    std::vector<std::pair<llvm::BasicBlock*, llvm::Value*>> incoming;
    for (size_t i = 0; i < fields.size(); ++i) {
        unsigned k = static_cast<unsigned>(i);
        llvm::Value* same =
            emitEquals(builder_.CreateExtractValue(lhs, k), builder_.CreateExtractValue(rhs, k), fields[i], loc);
        if (i + 1 == fields.size()) {
            incoming.push_back({builder_.GetInsertBlock(), same});
            builder_.CreateBr(end);
            break;
        }
        llvm::BasicBlock* next = newBlock("eq.next");
        incoming.push_back({builder_.GetInsertBlock(), builder_.getFalse()});
        builder_.CreateCondBr(same, next, end);
        enter(next);
    }
    if (fields.empty()) {
        incoming.push_back({builder_.GetInsertBlock(), builder_.getTrue()});
        builder_.CreateBr(end);
    }
    enter(end);
    llvm::PHINode* phi = builder_.CreatePHI(builder_.getInt1Ty(), static_cast<unsigned>(incoming.size()), "eq");
    for (auto& [block, v] : incoming) phi->addIncoming(v, block);
    return phi;
}

llvm::Value* IRGen::emitTupleOrder(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at) {
    // The first elements that differ decide; when all are equal, `<=` and `>=` hold.
    llvm::BasicBlock* end = newBlock("order.end");
    std::vector<std::pair<llvm::BasicBlock*, llvm::Value*>> incoming;
    for (size_t i = 0; i < type->elems.size(); ++i) {
        unsigned k = static_cast<unsigned>(i);
        llvm::Value* a = builder_.CreateExtractValue(lhs, k);
        llvm::Value* b = builder_.CreateExtractValue(rhs, k);
        llvm::BasicBlock* differ = newBlock("order.differ");
        llvm::BasicBlock* next = newBlock("order.next");
        builder_.CreateCondBr(emitCompare(BinaryOp::Eq, a, b, type->elems[i], at), next, differ);
        enter(differ);
        BinaryOp strict = op == BinaryOp::Le ? BinaryOp::Lt : op == BinaryOp::Ge ? BinaryOp::Gt : op;
        llvm::Value* decided = emitCompare(strict, a, b, type->elems[i], at);
        incoming.push_back({builder_.GetInsertBlock(), decided});
        builder_.CreateBr(end);
        enter(next);
    }
    incoming.push_back({builder_.GetInsertBlock(), builder_.getInt1(op == BinaryOp::Le || op == BinaryOp::Ge)});
    builder_.CreateBr(end);
    enter(end);
    llvm::PHINode* phi = builder_.CreatePHI(builder_.getInt1Ty(), static_cast<unsigned>(incoming.size()), "order");
    for (auto& [block, v] : incoming) phi->addIncoming(v, block);
    return phi;
}

void IRGen::formatStruct(llvm::Value* buf, llvm::Value* value, const Type* type, llvm::Value* loc) {
    auto lit = [&](const std::string& s) {
        builder_.CreateCall(runtime(Runtime::BufLit),
                            {buf, cString(s), builder_.getInt64(static_cast<int64_t>(s.size()))});
    };
    if (type->is(TypeKind::Tuple)) { // like Python: (3, 'three')
        lit("(");
        for (size_t i = 0; i < type->elems.size(); ++i) {
            if (i) lit(", ");
            emitFormat(buf, builder_.CreateExtractValue(value, static_cast<unsigned>(i)), type->elems[i],
                       /*quoted=*/true, loc);
        }
        lit(")");
        return;
    }
    if (FuncDecl* str = structMethod(type, "__str__")) {
        llvm::Value* text = builder_.CreateCall(functions_.at(str), {spill(value, "str.self")}, "str");
        builder_.CreateCall(runtime(Runtime::BufStr), {buf, text});
        emitRelease(text, checker_.types().stringType());
        return;
    }
    // Like a Python dataclass: Vec3(x=1.0, y=2.0, z=3.0).
    const StructLayout& layout = structLayout(type->decl);
    auto* decl = cast<ClassDecl>(type->decl->decl);
    lit((decl->instanceOf ? decl->instanceOf->name : decl->name) + "("); // a generic's copy prints as `Pair(...)`
    for (size_t i = 0; i < layout.fields.size(); ++i) {
        lit((i ? ", " : "") + layout.fields[i]->name + "=");
        emitFormat(buf, builder_.CreateExtractValue(value, static_cast<unsigned>(i)), layout.fields[i]->type,
                   /*quoted=*/true, loc);
    }
    lit(")");
}

// ============================================================================
// Boxing: a struct as an interface value
// ============================================================================

llvm::StructType* IRGen::boxType(const Symbol* sym) {
    StructLayout& layout = structLayout(sym);
    if (!layout.boxType)
        layout.boxType = llvm::StructType::create(context_, {headerTy_, layout.type}, "alder.box." + sym->name);
    return layout.boxType;
}

llvm::Constant* IRGen::boxInfo(const Symbol* sym) {
    StructLayout& layout = structLayout(sym);
    if (layout.boxInfo) return layout.boxInfo;
    llvm::StructType* box = boxType(sym);
    const Type* type = checker_.typeOf(sym);
    std::vector<int64_t> offsets;
    refOffsets(type, static_cast<int64_t>(kHeaderSize), offsets);
    llvm::Type* ptr = builder_.getPtrTy();
    // `print` on the interface value shows the struct as `print` on the struct would.
    auto* strType = llvm::FunctionType::get(ptr, {ptr}, false);
    llvm::Function* str = helperFunction("alder." + irName(sym) + ".box.str", strType, [&](llvm::Function* f) {
        llvm::Value* value = builder_.CreateLoad(layout.type, builder_.CreateStructGEP(box, f->getArg(0), 1));
        llvm::Value* buf = createSlot(bufTy_, "buf");
        builder_.CreateCall(runtime(Runtime::BufInit), {buf});
        formatStruct(buf, value, type, llvm::ConstantPointerNull::get(ptr));
        builder_.CreateRet(builder_.CreateCall(runtime(Runtime::BufToString), {buf}));
    });
    llvm::Constant* base = llvm::ConstantStruct::get(
        typeInfoTy_, {cString(sym->name), builder_.getInt32(kKindClass),
                      builder_.getInt32(mayFormCycle({nullptr, sym}) ? kTypeGc : 0),
                      builder_.getInt64(static_cast<int64_t>(sizeOf(box))), llvm::ConstantPointerNull::get(ptr),
                      builder_.getInt32(0), builder_.getInt32(0)});
    llvm::Constant* info = llvm::ConstantStruct::get(
        classInfoTy_, {base, builder_.getInt64(static_cast<int64_t>(offsets.size())),
                       refOffsetArray(offsets, "alder.refs.box." + sym->name), llvm::ConstantPointerNull::get(ptr), str,
                       llvm::ConstantPointerNull::get(ptr)});
    layout.boxInfo = new llvm::GlobalVariable(*module_, classInfoTy_, /*isConstant=*/true,
                                              llvm::GlobalValue::PrivateLinkage, info, "alder.box_info." + sym->name);
    return layout.boxInfo;
}

llvm::Constant* IRGen::boxItable(const Symbol* sym, const Symbol* iface) {
    std::string name = "alder.itable." + irName(sym) + "." + irName(iface);
    if (llvm::GlobalVariable* g = module_->getNamedGlobal(name)) return g;
    std::vector<llvm::Constant*> entries;
    if (auto* idecl = dyn_cast_or_null<InterfaceDecl>(iface->decl)) {
        llvm::StructType* box = boxType(sym);
        for (FuncDecl* req : idecl->methods) {
            auto* fn = cast<FuncDecl>(sym->findMember(req->name)->decl);
            llvm::Function* target = functions_.at(fn);
            // The thunk takes the box, and passes the struct inside it as `self`.
            entries.push_back(
                helperFunction(target->getName().str() + ".boxed", target->getFunctionType(), [&](llvm::Function* f) {
                    std::vector<llvm::Value*> args{builder_.CreateStructGEP(box, f->getArg(0), 1)};
                    for (unsigned a = 1; a < f->arg_size(); ++a) args.push_back(f->getArg(a));
                    llvm::CallInst* r = builder_.CreateCall(target, args);
                    if (r->getType()->isVoidTy())
                        builder_.CreateRetVoid();
                    else
                        builder_.CreateRet(r);
                }));
        }
    }
    auto* type = llvm::ArrayType::get(builder_.getPtrTy(), entries.size());
    return new llvm::GlobalVariable(*module_, type, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
                                    llvm::ConstantArray::get(type, entries), name);
}

llvm::Value* IRGen::boxStruct(llvm::Value* value, const Symbol* sym, const Symbol* iface) {
    // The (owned) value moves into the box.
    llvm::Value* obj = builder_.CreateCall(runtime(Runtime::ObjectNew), {boxInfo(sym)}, "box");
    builder_.CreateStore(value, builder_.CreateStructGEP(boxType(sym), obj, 1));
    llvm::Value* pair = llvm::PoisonValue::get(interfaceTy_);
    pair = builder_.CreateInsertValue(pair, obj, 0);
    return builder_.CreateInsertValue(pair, boxItable(sym, iface), 1, "as." + iface->name);
}

bool IRGen::byPointer(const Type* type, ParamMode mode) {
    constexpr uint64_t kLarge = 32; // bytes; smaller structs go in registers
    return isStructType(type) && (mode == ParamMode::Default || mode == ParamMode::Final) &&
           sizeOf(lower(type)) > kLarge;
}

bool IRGen::boxes(const Type* from, const Type* to) {
    if (!to || from == to) return false;
    if (from->is(TypeKind::Optional)) from = from->elem;
    if (to->is(TypeKind::Optional)) to = to->elem;
    return to->is(TypeKind::Interface) && from->is(TypeKind::Class) && from->isStruct();
}

// ============================================================================
// Alias information
// ============================================================================

void IRGen::annotateAliasing() {
    // Every scalar load and store gets a type-based tag: list header fields (reached only
    // through a GEP on alder.list; the runtime changes them only inside calls) get their own;
    // a field of a struct or class object, reached through a GEP on its type, is that field
    // (so `b.x` and `c.vx` never alias, as with C++'s struct-path TBAA); other memory gets
    // one per LLVM scalar type, which code generation always reads and writes as the type it
    // stored. Aggregate loads and stores (structs, views, optionals) stay untagged, so they
    // may alias anything.
    llvm::MDBuilder md(context_);
    const llvm::DataLayout& dl = module_->getDataLayout();
    llvm::MDNode* root = md.createTBAARoot("alder");
    std::unordered_map<llvm::Type*, llvm::MDNode*> scalars;
    auto scalarNode = [&](llvm::Type* type) {
        llvm::MDNode*& node = scalars[type];
        if (!node) {
            std::string name;
            llvm::raw_string_ostream os(name);
            type->print(os);
            node = md.createTBAAScalarTypeNode(name, root);
        }
        return node;
    };
    auto isScalar = [](llvm::Type* t) { return t->isIntegerTy() || t->isFloatingPointTy() || t->isPointerTy(); };
    auto isRecord = [](llvm::Type* t) {
        auto* st = dyn_cast<llvm::StructType>(t);
        return st && st->hasName() &&
               (st->getName().starts_with("alder.struct.") || st->getName().starts_with("alder.class."));
    };
    std::unordered_map<llvm::Type*, llvm::MDNode*> records;
    std::function<llvm::MDNode*(llvm::StructType*)> recordNode = [&](llvm::StructType* st) {
        auto it = records.find(st);
        if (it != records.end()) return it->second;
        const llvm::StructLayout* sl = dl.getStructLayout(st);
        std::vector<std::pair<llvm::MDNode*, uint64_t>> fields;
        for (unsigned k = 0; k < st->getNumElements(); ++k) {
            llvm::Type* field = st->getElementType(k);
            if (isScalar(field))
                fields.push_back({scalarNode(field), sl->getElementOffset(k)});
            else if (isRecord(field))
                fields.push_back({recordNode(cast<llvm::StructType>(field)), sl->getElementOffset(k)});
        }
        return records[st] = md.createTBAAStructTypeNode(st->getName(), fields);
    };
    llvm::MDNode* headerType = md.createTBAAScalarTypeNode("list header", root);
    llvm::MDNode* header = md.createTBAAStructTagNode(headerType, headerType, 0);
    // The field a pointer reaches, if it's a constant GEP on a list, struct or class type.
    auto fieldOf = [&](llvm::Value* ptr) -> std::pair<llvm::StructType*, unsigned> {
        auto* gep = dyn_cast<llvm::GEPOperator>(ptr);
        if (!gep || gep->getNumIndices() != 2) return {nullptr, 0};
        auto* st = dyn_cast<llvm::StructType>(gep->getSourceElementType());
        auto* first = dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
        auto* field = dyn_cast<llvm::ConstantInt>(gep->getOperand(2));
        if (!st || !first || !first->isZero() || !field) return {nullptr, 0};
        return {st, static_cast<unsigned>(field->getZExtValue())};
    };
    for (llvm::Function& f : *module_) {
        for (llvm::Instruction& inst : llvm::instructions(f)) {
            llvm::Value* ptr;
            llvm::Type* type;
            if (auto* load = dyn_cast<llvm::LoadInst>(&inst)) {
                ptr = load->getPointerOperand();
                type = load->getType();
            } else if (auto* store = dyn_cast<llvm::StoreInst>(&inst)) {
                ptr = store->getPointerOperand();
                type = store->getValueOperand()->getType();
            } else {
                continue;
            }
            if (!isScalar(type)) continue;
            auto [st, k] = fieldOf(ptr);
            llvm::MDNode* tag;
            if (st == listTy_ && k != 0) { // not the object header
                tag = header;
            } else if (st && isRecord(st) && st->getElementType(k) == type) {
                tag = md.createTBAAStructTagNode(recordNode(st), scalarNode(type),
                                                 dl.getStructLayout(st)->getElementOffset(k));
            } else {
                llvm::MDNode* node = scalarNode(type);
                tag = md.createTBAAStructTagNode(node, node, 0);
            }
            inst.setMetadata(llvm::LLVMContext::MD_tbaa, tag);
        }
    }
}

} // namespace alder
