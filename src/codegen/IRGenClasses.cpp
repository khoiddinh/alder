// Classes and interfaces (§10): object layout, type info and vtables, construction, fields,
// method calls with dynamic dispatch, and interface values.
//
// An object is `{header, base fields…, own fields…}`, so a subclass's layout starts with its
// base's and an upcast costs nothing. Its type info (an `AlderClassInfo`, runtime/alder_rt.h)
// is followed by the class's vtable: one slot per instance method, base methods first, an
// override reusing its base's slot. The whole program is visible, so a call only goes through
// the vtable when some subclass of the receiver's static type overrides the method; all other
// calls are direct (and can be inlined).
//
// An interface value is `{object, itable}`: the itable lists the class's implementation of each
// interface method, in the interface's order, so a call through an interface is one indirect
// call. An entry for a method that subclasses override is a small function that dispatches
// through the vtable, since the object may belong to a subclass.
#include "codegen/IRGen.h"

#include <llvm/IR/Constants.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ErrorHandling.h>
#include <llvm/Support/SaveAndRestore.h>

using llvm::cast;
using llvm::dyn_cast;
using llvm::dyn_cast_or_null;
using llvm::isa;

namespace alder {

namespace {

constexpr uint32_t kKindClass = 6, kKindInterface = 7; // ALDER_KIND_* in runtime/alder_rt.h
constexpr uint32_t kTypeGc = 2;                        // ALDER_TYPE_GC
constexpr unsigned kHeaderType = 3;                    // field number in alder.header

} // namespace

// ============================================================================
// Layout and declarations
// ============================================================================

IRGen::ClassLayout& IRGen::layoutOf(const Symbol* cls) {
    auto it = classes_.find(cls);
    if (it != classes_.end()) return it->second;
    ClassLayout layout;
    layout.sym = cls;
    std::vector<llvm::Type*> members{headerTy_};
    if (cls->base) {
        const ClassLayout& base = layoutOf(cls->base);
        layout.fields = base.fields;
        layout.fieldIndex = base.fieldIndex;
        layout.vtable = base.vtable;
        layout.slots = base.slots;
        for (const Symbol* f : base.fields) members.push_back(lower(f->type));
    }
    for (Symbol* m : cls->memberOrder) {
        if (m->kind == SymbolKind::Field && !m->isStatic) {
            layout.fieldIndex[m] = static_cast<unsigned>(members.size());
            layout.fields.push_back(m);
            members.push_back(lower(m->type));
        } else if (m->kind == SymbolKind::Method && !m->isStatic && m->name != "__init__" &&
                   cast<FuncDecl>(m->decl)->typeParams.empty()) { // a generic method's copies are called directly
            auto* fn = cast<FuncDecl>(m->decl);
            auto slot = layout.slots.find(m->name);
            if (slot != layout.slots.end()) {
                layout.vtable[slot->second] = fn; // an override takes its base's slot
            } else {
                layout.slots[m->name] = static_cast<unsigned>(layout.vtable.size());
                layout.vtable.push_back(fn);
            }
        }
    }
    layout.type = llvm::StructType::create(context_, members, "alder.class." + cls->name);
    if (cls->base) classes_.at(cls->base).subclasses.push_back(cls);
    return classes_[cls] = std::move(layout);
}

void IRGen::declareClasses(ModuleNode* module) {
    std::vector<ClassDecl*> decls;
    for (Node* item : module->items)
        if (auto* cls = dyn_cast<ClassDecl>(item); cls && !cls->isStruct) decls.push_back(cls);
    for (ClassDecl* cls : decls) allTypes_.push_back(cls->symbol);
    for (ClassDecl* cls : decls) layoutOf(cls->symbol);
    for (ClassDecl* cls : decls) {
        for (FuncDecl* m : cls->methods) declareFunction(m);
        for (FieldDecl* f : cls->fields)
            if (f->isStatic) { // a global, set before `main` with the other globals
                llvm::Type* type = lower(f->symbol->type);
                slots_[f->symbol] = new llvm::GlobalVariable(
                    *module_, type, /*isConstant=*/false, llvm::GlobalValue::InternalLinkage,
                    llvm::Constant::getNullValue(type), "alder.static." + irName(cls->symbol) + "." + f->name);
            }
    }
    for (ClassDecl* cls : decls) emitClassInfo(layoutOf(cls->symbol));
    for (ClassDecl* cls : decls) declareConstructor(cls);
    for (ClassDecl* cls : decls) emitConstructor(cls); // after all are declared: a default may create another class
}

void IRGen::emitClassInfo(ClassLayout& layout) {
    const Symbol* cls = layout.sym;
    llvm::Type* ptr = builder_.getPtrTy();
    const llvm::DataLayout& dl = module_->getDataLayout();
    const llvm::StructLayout* sl = dl.getStructLayout(layout.type);

    // The fields that hold a counted reference, for freeing, copying and freezing.
    // A struct field holds its references inline, so each is listed.
    std::vector<int64_t> offsets;
    for (const Symbol* f : layout.fields)
        refOffsets(f->type, static_cast<int64_t>(sl->getElementOffset(layout.fieldIndex.at(f))), offsets);
    llvm::Constant* offsetArray = refOffsetArray(offsets, "alder.refs." + cls->name);
    auto hook = [&](const char* name) -> llvm::Constant* {
        Symbol* m = cls->findMember(name);
        auto* fn = m && m->kind == SymbolKind::Method ? dyn_cast_or_null<FuncDecl>(m->decl) : nullptr;
        if (!fn) return llvm::ConstantPointerNull::get(builder_.getPtrTy());
        return functions_.at(fn);
    };
    llvm::Constant* base = llvm::ConstantStruct::get(
        typeInfoTy_, {cString(cls->name), builder_.getInt32(kKindClass),
                      builder_.getInt32(mayFormCycle({nullptr, cls}) ? kTypeGc : 0),
                      builder_.getInt64(static_cast<int64_t>(dl.getTypeAllocSize(layout.type))),
                      llvm::ConstantPointerNull::get(ptr), builder_.getInt32(0), builder_.getInt32(0)});
    llvm::Constant* info =
        llvm::ConstantStruct::get(classInfoTy_, {base, builder_.getInt64(static_cast<int64_t>(offsets.size())),
                                                 offsetArray, hook("__copy__"), hook("__str__"), dropFunction(cls)});
    std::vector<llvm::Constant*> slots;
    for (FuncDecl* fn : layout.vtable) slots.push_back(functions_.at(fn));
    auto* vtableType = llvm::ArrayType::get(ptr, slots.size());
    auto* type = llvm::StructType::get(context_, {classInfoTy_, vtableType});
    layout.info =
        new llvm::GlobalVariable(*module_, type, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
                                 llvm::ConstantStruct::get(type, {info, llvm::ConstantArray::get(vtableType, slots)}),
                                 "alder.class_info." + cls->name);
}

llvm::Constant* IRGen::dropFunction(const Symbol* cls) {
    // The class's own `__del__`, then its bases' (as in C++, a base's runs last and needs no call).
    std::vector<llvm::Function*> dels;
    for (const Symbol* c = cls; c; c = c->base) {
        auto it = c->members.find("__del__");
        if (it == c->members.end() || it->second->kind != SymbolKind::Method) continue;
        if (auto* fn = dyn_cast_or_null<FuncDecl>(it->second->decl)) dels.push_back(functions_.at(fn));
    }
    if (dels.empty()) return llvm::ConstantPointerNull::get(builder_.getPtrTy());
    hasDrops_ = true;
    auto* type = llvm::FunctionType::get(builder_.getVoidTy(), {builder_.getPtrTy()}, false);
    return helperFunction("alder." + cls->name + ".drop", type, [&](llvm::Function* f) {
        for (llvm::Function* del : dels) builder_.CreateCall(del, {f->getArg(0)});
        builder_.CreateRetVoid();
    });
}

void IRGen::declareConstructor(ClassDecl* cls) {
    ClassLayout& layout = layoutOf(cls->symbol);
    Symbol* initSym = cls->symbol->findMember("__init__");
    FuncDecl* init = initSym && initSym->kind == SymbolKind::Method ? cast<FuncDecl>(initSym->decl) : nullptr;
    std::vector<llvm::Type*> params;
    if (init) {
        llvm::Function* initFn = functions_.at(init);
        for (unsigned a = 1; a < initFn->arg_size(); ++a) params.push_back(initFn->getArg(a)->getType());
    }
    // With a raising `__init__`, it returns {object, error}, like a raising function.
    llvm::Type* ret = builder_.getPtrTy();
    if (init && !checker_.signature(init).raises.empty())
        ret = llvm::StructType::get(context_, {builder_.getPtrTy(), builder_.getPtrTy()});
    auto* f = llvm::Function::Create(llvm::FunctionType::get(ret, params, false), llvm::Function::InternalLinkage,
                                     "alder." + irName(cls->symbol) + ".new", module_.get());
    params.insert(params.begin(), builder_.getPtrTy());
    layout.initAt = llvm::Function::Create(llvm::FunctionType::get(ret, params, false), llvm::Function::InternalLinkage,
                                           "alder." + irName(cls->symbol) + ".init", module_.get());
    layout.ctor = f;
    layout.init = init;
}

void IRGen::emitConstructor(ClassDecl* cls) {
    // `alder.C.new(args…)`: allocate, then `alder.C.init(obj, args…)`: set every field's
    // default (base class fields too), then run `__init__` (the class's own, or the nearest
    // base's) with the same arguments. An object in a stack frame gets only the second.
    ClassLayout& layout = layoutOf(cls->symbol);
    llvm::IRBuilderBase::InsertPointGuard keep(builder_);
    {
        llvm::Function* make = layout.ctor;
        builder_.SetInsertPoint(llvm::BasicBlock::Create(context_, "entry", make));
        std::vector<llvm::Value*> args{builder_.CreateCall(runtime(Runtime::ObjectNew), {layout.info}, "obj")};
        for (llvm::Argument& a : make->args()) args.push_back(&a);
        builder_.CreateRet(builder_.CreateCall(layout.initAt, args));
    }
    llvm::Function* f = layout.initAt;
    FuncDecl* init = layout.init;
    FunctionState state{f, cls->name, nullptr};
    llvm::SaveAndRestore current(fn_, &state);
    debugFunction(f, cls->span, cls->name);
    builder_.SetInsertPoint(llvm::BasicBlock::Create(context_, "entry", f));
    llvm::Value* obj = f->getArg(0);
    for (const Symbol* field : layout.fields) {
        auto* decl = dyn_cast_or_null<FieldDecl>(field->decl);
        if (!decl || !decl->init) continue;
        DebugLine line(*this, decl->span);
        FullExpr full(*this);
        llvm::Value* value = emitOwned(decl->init, field->type); // evaluated for each new object
        builder_.CreateStore(value, fieldAddress(obj, layout, field));
    }
    llvm::Value* err = nullptr;
    if (init) {
        std::vector<llvm::Value*> args{obj};
        for (llvm::Argument& a : f->args())
            if (a.getArgNo() > 0) args.push_back(&a);
        llvm::Value* result = builder_.CreateCall(functions_.at(init), args);
        if (!checker_.signature(init).raises.empty()) err = result;
    }
    if (!err) {
        builder_.CreateRet(obj);
        return;
    }
    // `__init__` raised: the half-made object is released (its fields are set or still null).
    llvm::BasicBlock* raised = newBlock("raised");
    llvm::BasicBlock* ok = newBlock("ok");
    builder_.CreateCondBr(builder_.CreateIsNotNull(err), raised, ok);
    llvm::Type* ret = f->getReturnType();
    llvm::Value* none = llvm::ConstantPointerNull::get(builder_.getPtrTy());
    enter(raised);
    builder_.CreateCall(refCountFunction(false), {obj});
    builder_.CreateRet(
        builder_.CreateInsertValue(builder_.CreateInsertValue(llvm::PoisonValue::get(ret), none, 0), err, 1));
    enter(ok);
    builder_.CreateRet(
        builder_.CreateInsertValue(builder_.CreateInsertValue(llvm::PoisonValue::get(ret), obj, 0), none, 1));
}

void IRGen::emitStaticFieldInits(ModuleNode* module) {
    for (Node* item : module->items) {
        auto* cls = dyn_cast<ClassDecl>(item);
        if (!cls) continue;
        for (FieldDecl* f : cls->fields) {
            if (!f->isStatic || !f->init) continue;
            FullExpr full(*this);
            builder_.CreateStore(emitOwned(f->init, f->symbol->type), slotFor(f->symbol));
        }
    }
}

std::vector<Symbol*> IRGen::countedStaticFields(ModuleNode* module) {
    std::vector<Symbol*> out;
    for (Node* item : module->items)
        if (auto* cls = dyn_cast<ClassDecl>(item))
            for (FieldDecl* f : cls->fields)
                if (f->isStatic && isCounted(f->symbol->type)) out.push_back(f->symbol);
    return out;
}

// ============================================================================
// Fields
// ============================================================================

llvm::Value* IRGen::fieldAddress(llvm::Value* obj, const ClassLayout& layout, const Symbol* field) {
    lockIfShared(obj);
    return builder_.CreateStructGEP(layout.type, obj, layout.fieldIndex.at(field), field->name + ".addr");
}

llvm::Value* IRGen::memberAddress(MemberExpr* member) {
    if (Symbol* s = member->staticMember) return slotFor(s);
    const Type* base = member->base->type;
    if (base->isStruct()) { // in place, or in a temporary copy of a struct value
        if (llvm::Value* at = placeAddress(member)) return at;
        const StructLayout& layout = structLayout(base->decl);
        return builder_.CreateStructGEP(layout.type, spill(emitExpr(member->base), "struct.temp"),
                                        layout.fieldIndex.at(base->decl->findMember(member->member)),
                                        member->member + ".addr");
    }
    const ClassLayout& layout = layoutOf(base->decl);
    Symbol* field = base->decl->findMember(member->member);
    return fieldAddress(emitExpr(member->base), layout, field);
}

llvm::Value* IRGen::emitMember(MemberExpr* member) {
    if (!member->staticMember && member->base->type->is(TypeKind::Thread)) return emitThreadDone(member); // `t.done`
    if (member->staticMember) {
        if (llvm::Value* v = readGlobalLockFree(member->staticMember, member->type, false)) return v;
    } else if (lockFreeReads() && member->base->type->isClass() && readsLockFree(member->type)) {
        // A number, bool, pointer or reference in an object: read without a lock (a reference counted).
        const ClassLayout& layout = layoutOf(member->base->type->decl);
        unsigned index = layout.fieldIndex.at(member->base->type->decl->findMember(member->member));
        llvm::Value* obj = emitExpr(member->base);
        const Type* type = member->type;
        bool counted = isCounted(type);
        return lockFreeRead(
            obj,
            [&] {
                return builder_.CreateLoad(lower(type), builder_.CreateStructGEP(layout.type, obj, index),
                                           member->member);
            },
            counted ? std::function<void(llvm::Value*)>([&](llvm::Value* v) { emitRetain(v, type); }) : nullptr,
            counted ? std::function<void(llvm::Value*)>([&](llvm::Value* v) { emitRelease(v, type); }) : nullptr);
    }
    // Owned, like a list element: the object could lose the field's value during the statement.
    llvm::Value* value = builder_.CreateLoad(lower(member->type), memberAddress(member), member->member);
    if (isCounted(member->type)) emitRetain(value, member->type);
    return value;
}

// ============================================================================
// Calls
// ============================================================================

bool IRGen::overriddenBelow(const Symbol* cls, const std::string& name) {
    for (const Symbol* sub : layoutOf(cls).subclasses) {
        auto own = sub->members.find(name);
        if (own != sub->members.end() && own->second->kind == SymbolKind::Method) return true;
        if (overriddenBelow(sub, name)) return true;
    }
    return false;
}

const Symbol* IRGen::soleImplementer(const Symbol* iface) {
    if (auto it = soleImplementers_.find(iface); it != soleImplementers_.end()) return it->second;
    std::function<bool(const Symbol*)> extends = [&](const Symbol* i) { // i is iface or extends it
        if (i == iface) return true;
        for (const Symbol* super : i->interfaces)
            if (extends(super)) return true;
        return false;
    };
    auto implementsHere = [&](const Symbol* type) {
        for (const Symbol* i : type->interfaces)
            if (extends(i)) return true;
        return false;
    };
    const Symbol* sole = nullptr;
    bool many = false;
    for (const Symbol* type : allTypes_) {
        if (!implementsHere(type)) continue;
        if (type->kind != SymbolKind::Class) {
            many = true; // a struct's value is boxed: leave it to the itable
            break;
        }
        bool inherited = false; // a subclass of an implementer is covered by it
        for (const Symbol* b = type->base; b && !inherited; b = b->base) inherited = implementsHere(b);
        if (inherited) continue;
        if (sole) {
            many = true;
            break;
        }
        sole = type;
    }
    return soleImplementers_[iface] = many ? nullptr : sole;
}

llvm::Value* IRGen::methodTarget(llvm::Value* obj, const Symbol* cls, FuncDecl* fn) {
    if (!overriddenBelow(cls, fn->name)) return functions_.at(fn);
    // obj->type is the class info, and the vtable follows it.
    llvm::Value* info =
        builder_.CreateLoad(builder_.getPtrTy(), builder_.CreateStructGEP(headerTy_, obj, kHeaderType), "class_info");
    auto* withVtable = llvm::StructType::get(context_, {classInfoTy_, llvm::ArrayType::get(builder_.getPtrTy(), 0)});
    unsigned slot = layoutOf(cls).slots.at(fn->name);
    llvm::Value* entry = builder_.CreateInBoundsGEP(
        withVtable, info, {builder_.getInt32(0), builder_.getInt32(1), builder_.getInt32(slot)}, "vtable.slot");
    return builder_.CreateLoad(builder_.getPtrTy(), entry, fn->name + ".impl");
}

llvm::Value* IRGen::emitConstruct(CallExpr* call, Symbol* cls) {
    const ClassLayout& layout = layoutOf(cls);
    if (stackObjects_.count(call)) { // in this frame: it's never used after its variable's block
        llvm::Value* obj = createSlot(layout.type, "stack." + cls->name);
        builder_.CreateCall(runtime(Runtime::ObjectInitStack), {obj, layout.info});
        if (!layout.init) return builder_.CreateCall(layout.initAt, {obj}, "new");
        return emitCallWith(call, checker_.signature(layout.init), layout.initAt, obj, "new");
    }
    if (!layout.init) return builder_.CreateCall(layout.ctor, {}, "new");
    return emitCallWith(call, checker_.signature(layout.init), layout.ctor, nullptr, "new");
}

llvm::Value* IRGen::emitMethodCall(CallExpr* call, MemberExpr* member) {
    if (!member->staticMember && member->base->type->is(TypeKind::Thread)) return emitJoin(call, member);
    if (!member->staticMember && member->base->type->is(TypeKind::Channel)) return emitChannelMethod(call, member);
    if (Symbol* m = member->staticMember) { // `Class.static_method(...)`
        auto* fn = cast<FuncDecl>(m->decl);
        return emitCallWith(call, checker_.signature(fn), functions_.at(fn), nullptr, "call");
    }
    // `super().m(...)`: the base class's method, called directly on `self`.
    if (auto* inner = dyn_cast<CallExpr>(member->base)) {
        auto* name = dyn_cast<NameExpr>(inner->callee);
        if (name && name->symbol && name->symbol->kind == SymbolKind::BuiltinValue && name->name == "super") {
            const Symbol* base = member->base->type->decl;
            auto* fn = cast<FuncDecl>(base->findMember(member->member)->decl);
            llvm::Value* self = builder_.CreateLoad(builder_.getPtrTy(), slotFor(fn_->self), "self");
            return emitCallWith(call, checker_.signature(fn), functions_.at(fn), self, "call");
        }
    }
    const Type* base = member->base->type;
    if (FuncDecl* copy = call->instance) { // a generic method's copy: called directly
        const Signature& sig = checker_.signature(copy);
        llvm::Value* self = base->isStruct() ? receiverAddress(member->base) : emitExpr(member->base);
        return emitCallWith(call, sig, functions_.at(copy), self, "call");
    }
    if (base->isStruct()) { // `self` is the receiver's address
        auto* fn = cast<FuncDecl>(base->decl->findMember(member->member)->decl);
        return emitCallWith(call, checker_.signature(fn), functions_.at(fn), receiverAddress(member->base), "call");
    }
    llvm::Value* receiver = emitExpr(member->base);
    if (base->is(TypeKind::Interface)) {
        auto* idecl = cast<InterfaceDecl>(base->decl->decl);
        unsigned index = 0;
        while (idecl->methods[index]->name != member->member) ++index;
        FuncDecl* fn = idecl->methods[index];
        llvm::Value* obj = builder_.CreateExtractValue(receiver, 0, "obj");
        // Only one class can be behind it: call its method (directly, unless a subclass
        // overrides it).
        const Symbol* sole = idecl->typeParams.empty() && base->elems.empty() ? soleImplementer(base->decl) : nullptr;
        if (sole) {
            const ClassLayout& layout = layoutOf(sole);
            FuncDecl* impl = layout.vtable[layout.slots.at(member->member)];
            const Signature& sig = checker_.signature(fn); // as through the itable
            llvm::FunctionCallee target(functionType(sig, true), methodTarget(obj, sole, impl));
            return emitCallWith(call, sig, target, obj, "call");
        }
        llvm::Value* itable = builder_.CreateExtractValue(receiver, 1, "itable");
        llvm::Value* entry = builder_.CreateConstInBoundsGEP1_32(builder_.getPtrTy(), itable, index);
        llvm::Value* target = builder_.CreateLoad(builder_.getPtrTy(), entry, member->member + ".impl");
        const Signature& sig = checker_.signature(fn);
        return emitCallWith(call, sig, llvm::FunctionCallee(functionType(sig, true), target), obj, "call");
    }
    auto* fn = cast<FuncDecl>(base->decl->findMember(member->member)->decl);
    const Signature& sig = checker_.signature(fn);
    llvm::FunctionCallee target(functionType(sig, true), methodTarget(receiver, base->decl, fn));
    return emitCallWith(call, sig, target, receiver, "call");
}

llvm::Value* IRGen::emitDunderCall(llvm::Value* self, const Type* type, const char* name,
                                   const std::vector<llvm::Value*>& args, const std::vector<const Type*>& argTypes) {
    Symbol* m = type->decl->findMember(name);
    auto* fn = m && m->kind == SymbolKind::Method ? dyn_cast_or_null<FuncDecl>(m->decl) : nullptr;
    if (!fn) return nullptr;
    const Signature& sig = checker_.signature(fn);
    llvm::Value* target;
    if (type->is(TypeKind::Interface)) { // through the itable, on the object
        auto* idecl = cast<InterfaceDecl>(type->decl->decl);
        unsigned index = 0;
        while (idecl->methods[index] != fn) ++index;
        llvm::Value* itable = builder_.CreateExtractValue(self, 1, "itable");
        target = builder_.CreateLoad(builder_.getPtrTy(),
                                     builder_.CreateConstInBoundsGEP1_32(builder_.getPtrTy(), itable, index));
        self = builder_.CreateExtractValue(self, 0, "obj");
    } else if (type->isStruct()) { // `self` by address: a struct value's own, or a copy
        if (!self->getType()->isPointerTy()) self = spill(self, "self");
        target = functions_.at(fn);
    } else {
        target = methodTarget(self, type->decl, fn);
    }
    std::vector<llvm::Value*> all{self};
    for (size_t i = 0; i < args.size(); ++i) {
        llvm::Value* arg =
            i < argTypes.size() && i < sig.params.size() ? convert(args[i], argTypes[i], sig.params[i]) : args[i];
        if (i < sig.params.size() && byPointer(sig.params[i], sig.modes[i])) arg = spill(arg, "arg");
        all.push_back(arg);
    }
    releaseLock(); // the method takes the lock again if it needs it
    llvm::CallInst* result = builder_.CreateCall(llvm::FunctionCallee(functionType(sig, true), target), all);
    if (threaded_ && fn_->writes) setLockWrite(true); // the method's statements cleared it
    if (!result->getType()->isVoidTy()) result->setName(name);
    return result;
}

llvm::FunctionType* IRGen::functionType(const Signature& sig, bool method) {
    std::vector<llvm::Type*> params;
    if (method) params.push_back(builder_.getPtrTy());
    for (size_t i = 0; i < sig.params.size(); ++i)
        params.push_back(sig.modes[i] == ParamMode::Ref || byPointer(sig.params[i], sig.modes[i])
                             ? builder_.getPtrTy()
                             : lower(sig.params[i]));
    return llvm::FunctionType::get(returnType(sig), params, /*isVarArg=*/false);
}

// ============================================================================
// Interfaces
// ============================================================================

llvm::Constant* IRGen::itable(const Symbol* cls, const Symbol* iface) {
    std::string key = irName(cls) + "." + irName(iface);
    auto it = itables_.find(key);
    if (it != itables_.end()) return it->second;
    std::vector<llvm::Constant*> entries;
    for (FuncDecl* req : cast<InterfaceDecl>(iface->decl)->methods) {
        auto* fn = cast<FuncDecl>(cls->findMember(req->name)->decl);
        entries.push_back(overriddenBelow(cls, fn->name) ? virtualThunk(cls, fn) : functions_.at(fn));
    }
    auto* type = llvm::ArrayType::get(builder_.getPtrTy(), entries.size());
    auto* g = new llvm::GlobalVariable(*module_, type, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
                                       llvm::ConstantArray::get(type, entries), "alder.itable." + key);
    return itables_[key] = g;
}

llvm::Function* IRGen::virtualThunk(const Symbol* cls, FuncDecl* fn) {
    // For an itable: call `fn` through the object's vtable, passing the arguments along.
    std::string name = "alder." + irName(cls) + "." + fn->name + ".virtual";
    if (llvm::Function* f = module_->getFunction(name)) return f;
    llvm::FunctionType* type = functions_.at(fn)->getFunctionType();
    return helperFunction(name, type, [&](llvm::Function* f) {
        std::vector<llvm::Value*> args;
        for (llvm::Argument& a : f->args()) args.push_back(&a);
        llvm::Value* target = methodTarget(f->getArg(0), cls, fn);
        llvm::CallInst* result = builder_.CreateCall(type, target, args);
        if (type->getReturnType()->isVoidTy())
            builder_.CreateRetVoid();
        else
            builder_.CreateRet(result);
    });
}

llvm::Value* IRGen::toInterface(llvm::Value* obj, const Symbol* cls, const Symbol* iface) {
    llvm::Value* pair = llvm::UndefValue::get(interfaceTy_);
    pair = builder_.CreateInsertValue(pair, obj, 0);
    return builder_.CreateInsertValue(pair, itable(cls, iface), 1, "as." + iface->name);
}

bool IRGen::converts(const Type* from, const Type* to) {
    if (!to || from == to) return false;
    return to->is(TypeKind::Optional) || (to->is(TypeKind::View) && from->is(TypeKind::List)) ||
           (to->is(TypeKind::Interface) && from->is(TypeKind::Class));
}

llvm::Value* IRGen::convert(llvm::Value* value, const Type* from, const Type* to) {
    if (!converts(from, to)) return value;
    if (to->is(TypeKind::Optional)) return convertOptional(value, from, to);
    if (to->is(TypeKind::View)) return listToView(value);
    if (from->isStruct()) return boxStruct(value, from->decl, to->decl); // consumes `value`
    return toInterface(value, from->decl, to->decl);
}

llvm::Constant* IRGen::interfaceTypeInfo(const Type* iface) {
    auto it = typeInfos_.find(iface);
    if (it != typeInfos_.end()) return it->second;
    llvm::Constant* value = llvm::ConstantStruct::get(
        typeInfoTy_, {cString(iface->str()), builder_.getInt32(kKindInterface), builder_.getInt32(0),
                      builder_.getInt64(sizeOf(interfaceTy_)), llvm::ConstantPointerNull::get(builder_.getPtrTy()),
                      builder_.getInt32(0), builder_.getInt32(0)});
    auto* g = new llvm::GlobalVariable(*module_, typeInfoTy_, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
                                       value, "alder.type." + iface->str());
    return typeInfos_[iface] = g;
}

} // namespace alder
