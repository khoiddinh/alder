// IR generation: the support check, declarations, statements and shared helpers.
#include "codegen/IRGen.h"

#include "codegen/Backend.h"
#include "sema/Regions.h"

#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ErrorHandling.h>
#include <llvm/Support/SaveAndRestore.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>

#include <algorithm>

using llvm::cast;
using llvm::dyn_cast;
using llvm::dyn_cast_or_null;
using llvm::isa;

namespace alder {

namespace {

/// The plan section that adds support for values of this type, and how to name them.
struct Planned {
    const char* what;
    const char* section;
};

std::optional<Planned> plannedFor(const Type* type) {
    switch (type->kind) {
    case TypeKind::Int:
    case TypeKind::Float:
    case TypeKind::Bool:
    case TypeKind::Void:
    case TypeKind::String: return std::nullopt;
    case TypeKind::List:
    case TypeKind::View:
    case TypeKind::Set: return plannedFor(type->elem);
    case TypeKind::Map: return plannedFor(type->key) ? plannedFor(type->key) : plannedFor(type->elem);
    case TypeKind::None: return std::nullopt;
    case TypeKind::Optional: return plannedFor(type->elem);
    case TypeKind::Tuple:
        for (const Type* e : type->elems)
            if (auto p = plannedFor(e)) return p;
        return std::nullopt;
    case TypeKind::Class:
    case TypeKind::Interface: return std::nullopt;
    case TypeKind::Thread:
    case TypeKind::Channel: return plannedFor(type->elem);
    case TypeKind::Ptr: return std::nullopt;
    case TypeKind::TypeParam: llvm_unreachable("generic code isn't compiled, only its copies");
    case TypeKind::Range: return Planned{"`range(...)` outside a `for` loop", "§7"};
    case TypeKind::Error: return Planned{"this", "§6"};
    }
    return std::nullopt;
}

bool isBuiltin(const Symbol* sym, const char* name) {
    return sym && sym->kind == SymbolKind::BuiltinFunction && sym->name == name;
}

/// A call to the builtin `name` (like `range(...)` as a `for` iterable), or null.
CallExpr* builtinCall(Expr* expr, const char* name) {
    auto* call = dyn_cast<CallExpr>(expr);
    auto* callee = call ? dyn_cast<NameExpr>(call->callee) : nullptr;
    return callee && isBuiltin(callee->symbol, name) ? call : nullptr;
}

} // namespace

IRGen::IRGen(llvm::LLVMContext& context, DiagnosticEngine& diags, const SourceManager& sources, TypeChecker& checker,
             Options options)
    : context_(context), diags_(diags), sources_(sources), checker_(checker), options_(options),
      builder_(context, llvm::ConstantFolder(),
               llvm::IRBuilderCallbackInserter([this](llvm::Instruction* inst) { attachDebugLocation(inst); })) {}

// ============================================================================
// Support check
// ============================================================================

bool IRGen::unsupported(SourceSpan at, const std::string& what, const char* section) {
    // One report per kind of feature: a program full of classes gets one error about classes.
    if (reportedUnsupported_.insert(what).second)
        diags_.error(at, what + " can't be compiled yet")
            .note(std::string("code generation for this is planned in ") + section + " of plan.md")
            .help("`alderc --dump-types` still checks the whole program");
    return false;
}

bool IRGen::supportedType(const Type* type, SourceSpan at) {
    if (std::optional<Planned> p = plannedFor(type)) return unsupported(at, p->what, p->section);
    return true;
}

bool IRGen::checkSupported(ModuleNode* module) {
    bool ok = true;
    FuncDecl* userMain = nullptr;
    for (Node* item : module->items) {
        if (auto* fn = dyn_cast<FuncDecl>(item)) {
            if (fn->name == "main" && fn->symbol && fn->symbol->module.empty()) userMain = fn; // the main file's
            ok &= supportedFunction(fn);
        } else if (auto* cls = dyn_cast<ClassDecl>(item)) {
            for (FieldDecl* f : cls->fields) {
                ok &= supportedType(f->symbol->type, f->nameSpan);
                if (f->init) ok &= supportedExpr(f->init);
            }
            for (FuncDecl* m : cls->methods) ok &= supportedFunction(m);
        } else if (auto* decl = dyn_cast<VarDeclStmt>(item)) {
            if (decl->storage == Storage::Const) {
                ok &= supportedType(decl->symbol->type, decl->nameSpan); // emitted as a constant where used
                continue;
            }
            ok &= supportedType(decl->symbol->type, decl->nameSpan) && supportedExpr(decl->init);
        } else if (auto* assign = dyn_cast<AssignStmt>(item)) {
            ok &= supportedType(assign->declared->type, assign->target->span) && supportedExpr(assign->value);
        }
    }

    if (!userMain) {
        diags_.error("the program has no `main` function").help("add one: `fn main() -> int:`");
        return false;
    }
    const Signature& sig = checker_.signature(userMain);
    if (!sig.params.empty()) {
        diags_.error(userMain->nameSpan, "`main` can't take parameters")
            .note("reading command-line arguments is planned with the standard library (§19)");
        ok = false;
    }
    if (!sig.ret->isInteger() && !sig.ret->is(TypeKind::Void)) {
        diags_.error(userMain->returnType->span, "`main` must return `int` (the exit code) or `void`");
        ok = false;
    }
    return ok;
}

bool IRGen::supportedFunction(FuncDecl* fn) {
    bool ok = true;
    const Signature& sig = checker_.signature(fn);
    size_t i = 0;
    for (const Param& p : fn->params) {
        if (p.isSelf) continue;
        ok &= supportedType(sig.params[i], p.span);
        ++i;
    }
    ok &= supportedType(sig.ret, fn->returnType ? fn->returnType->span : fn->nameSpan);
    return (!fn->body || supportedBlock(fn->body)) && ok;
}

bool IRGen::supportedBlock(BlockStmt* block) {
    bool ok = true;
    if (block)
        for (Stmt* s : block->stmts) ok &= supportedStmt(s);
    return ok;
}

// The support check is the gate in front of the emitters, so its switches list every node
// kind: adding a kind makes the compiler point here, to decide whether codegen handles it.
bool IRGen::supportedStmt(Stmt* stmt) {
    switch (stmt->kind()) {
    case NodeKind::Block: return supportedBlock(cast<BlockStmt>(stmt));
    case NodeKind::ExprStmt: return supportedExpr(cast<ExprStmt>(stmt)->expr);
    case NodeKind::AssignStmt: {
        auto* a = cast<AssignStmt>(stmt);
        if (!isa<NameExpr>(a->target)) return supportedExpr(a->target) && supportedExpr(a->value);
        return supportedType(a->target->type, a->target->span) && supportedExpr(a->value);
    }
    case NodeKind::VarDeclStmt: {
        auto* d = cast<VarDeclStmt>(stmt);
        if (d->storage == Storage::Const) return supportedType(d->symbol->type, d->nameSpan);
        return supportedType(d->symbol->type, d->nameSpan) && supportedExpr(d->init);
    }
    case NodeKind::UnpackStmt: {
        auto* u = cast<UnpackStmt>(stmt);
        bool ok = supportedExpr(u->value);
        for (UnpackTarget& t : u->targets)
            if (t.symbol) ok &= supportedType(t.symbol->type, t.nameSpan);
        return ok;
    }
    case NodeKind::IfStmt: {
        auto* s = cast<IfStmt>(stmt);
        bool ok = true;
        for (CondBlock& b : s->branches) ok &= supportedExpr(b.cond) && supportedBlock(b.body);
        return supportedBlock(s->elseBody) && ok;
    }
    case NodeKind::WhileStmt: {
        auto* s = cast<WhileStmt>(stmt);
        return supportedExpr(s->cond) && supportedBlock(s->body);
    }
    case NodeKind::ForStmt: {
        auto* s = cast<ForStmt>(stmt);
        bool ok = true;
        if (CallExpr* range = builtinCall(s->iterable, "range")) {
            for (CallArg& a : range->args) ok &= supportedExpr(a.value);
        } else if (CallExpr* enumerate = builtinCall(s->iterable, "enumerate")) {
            ok &= supportedExpr(enumerate->args[0].value);
        } else {
            ok &= supportedExpr(s->iterable);
        }
        return supportedBlock(s->body) && ok;
    }
    case NodeKind::ReturnStmt: {
        Expr* v = cast<ReturnStmt>(stmt)->value;
        return !v || supportedExpr(v);
    }
    case NodeKind::BreakStmt:
    case NodeKind::ContinueStmt:
    case NodeKind::PassStmt: return true;
    case NodeKind::MatchStmt: {
        auto* s = cast<MatchStmt>(stmt);
        if (!supportedExpr(s->subject)) return false;
        bool ok = true;
        for (MatchCase& c : s->cases) ok &= supportedBlock(c.body);
        return ok;
    }
    case NodeKind::RaiseStmt: return supportedExpr(cast<RaiseStmt>(stmt)->value);
    case NodeKind::TryStmt: {
        auto* s = cast<TryStmt>(stmt);
        bool ok = supportedBlock(s->body);
        for (ExceptClause& c : s->excepts) ok &= supportedBlock(c.body);
        if (s->finallyBody) ok &= supportedBlock(s->finallyBody);
        return ok;
    }
    case NodeKind::AssertStmt: {
        auto* s = cast<AssertStmt>(stmt);
        return supportedExpr(s->cond) && (!s->message || supportedExpr(s->message));
    }
    case NodeKind::WithStmt: {
        auto* s = cast<WithStmt>(stmt);
        Expr* first = s->items.empty() ? nullptr : s->items[0].value;
        auto* name = first ? dyn_cast<NameExpr>(first) : nullptr;
        if (name && name->symbol && name->symbol->kind == SymbolKind::BuiltinValue && name->name == "threads")
            return supportedBlock(s->body);
        if (s->isLock) { // `lock a, b:`
            bool ok = true;
            for (WithItem& item : s->items) ok &= supportedExpr(item.value);
            return ok && supportedBlock(s->body);
        }
        if (first && first->type && first->type->is(TypeKind::Ptr)) // `with buf = alloc[T](n):`
            return supportedExpr(first) && supportedBlock(s->body);
        return supportedBlock(s->body); // `with perftime(...)`
    }
    case NodeKind::RegionStmt: return supportedBlock(cast<RegionStmt>(stmt)->body);
    case NodeKind::UnsafeStmt: return supportedBlock(cast<UnsafeStmt>(stmt)->body);
    case NodeKind::DeferStmt: return supportedStmt(cast<DeferStmt>(stmt)->body);
    case NodeKind::DelStmt:
        for (Expr* t : cast<DelStmt>(stmt)->targets)
            if (!supportedExpr(t)) return false;
        return true;
    case NodeKind::NamedType:
    case NodeKind::OptionalType:
    case NodeKind::TupleType:
    case NodeKind::Tuple:
    case NodeKind::IntLiteral:
    case NodeKind::FloatLiteral:
    case NodeKind::StringLiteral:
    case NodeKind::BoolLiteral:
    case NodeKind::NoneLiteral:
    case NodeKind::ListLiteral:
    case NodeKind::MapLiteral:
    case NodeKind::SetLiteral:
    case NodeKind::Name:
    case NodeKind::Unary:
    case NodeKind::Binary:
    case NodeKind::CompareChain:
    case NodeKind::Conditional:
    case NodeKind::Call:
    case NodeKind::Index:
    case NodeKind::Slice:
    case NodeKind::Sized:
    case NodeKind::Member:
    case NodeKind::Try:
    case NodeKind::Copy:
    case NodeKind::Spawn:
    case NodeKind::ErrorExpr:
    case NodeKind::WildcardPattern:
    case NodeKind::NonePattern:
    case NodeKind::NamePattern:
    case NodeKind::LiteralPattern:
    case NodeKind::FuncDecl:
    case NodeKind::ImportDecl:
    case NodeKind::ClassDecl:
    case NodeKind::InterfaceDecl:
    case NodeKind::FieldDecl:
    case NodeKind::Module: break;
    }
    llvm_unreachable("not a statement");
}

bool IRGen::supportedExpr(Expr* expr) {
    switch (expr->kind()) {
    case NodeKind::IntLiteral:
    case NodeKind::FloatLiteral:
    case NodeKind::BoolLiteral:
    case NodeKind::StringLiteral: return supportedType(expr->type, expr->span);
    case NodeKind::NoneLiteral: return true;
    case NodeKind::ListLiteral: {
        bool ok = supportedType(expr->type, expr->span);
        for (Expr* e : cast<ListLiteralExpr>(expr)->elements) ok &= supportedExpr(e);
        return ok;
    }
    case NodeKind::Tuple: {
        bool ok = supportedType(expr->type, expr->span);
        for (Expr* e : cast<TupleExpr>(expr)->elements) ok &= supportedExpr(e);
        return ok;
    }
    case NodeKind::MapLiteral: {
        auto* map = cast<MapLiteralExpr>(expr);
        bool ok = supportedType(expr->type, expr->span);
        for (size_t i = 0; i < map->keys.size(); ++i)
            ok &= supportedExpr(map->keys[i]) && supportedExpr(map->values[i]);
        return ok;
    }
    case NodeKind::SetLiteral: {
        bool ok = supportedType(expr->type, expr->span);
        for (Expr* e : cast<SetLiteralExpr>(expr)->elements) ok &= supportedExpr(e);
        return ok;
    }
    case NodeKind::Name: return supportedType(expr->type, expr->span);
    case NodeKind::Unary: return supportedExpr(cast<UnaryExpr>(expr)->operand) && supportedType(expr->type, expr->span);
    case NodeKind::Binary: {
        auto* b = cast<BinaryExpr>(expr);
        return supportedExpr(b->lhs) && supportedExpr(b->rhs) && supportedType(expr->type, expr->span);
    }
    case NodeKind::CompareChain: {
        bool ok = true;
        for (Expr* e : cast<CompareChainExpr>(expr)->operands) ok &= supportedExpr(e);
        return ok;
    }
    case NodeKind::Conditional: {
        auto* c = cast<ConditionalExpr>(expr);
        bool ok = supportedExpr(c->cond); // every side, so every problem is reported
        ok &= supportedExpr(c->then);
        ok &= supportedExpr(c->otherwise);
        return supportedType(expr->type, expr->span) && ok;
    }
    case NodeKind::Call: return supportedCall(cast<CallExpr>(expr));
    case NodeKind::Index: {
        auto* index = cast<IndexExpr>(expr);
        return supportedExpr(index->base) && supportedExpr(index->indices[0]) && supportedType(expr->type, expr->span);
    }
    case NodeKind::Slice: {
        auto* slice = cast<SliceExpr>(expr);
        bool ok = supportedExpr(slice->base);
        if (slice->start) ok &= supportedExpr(slice->start);
        if (slice->stop) ok &= supportedExpr(slice->stop);
        return ok;
    }
    case NodeKind::Member: {
        auto* m = cast<MemberExpr>(expr);
        if (m->staticMember) return supportedType(expr->type, expr->span);
        return supportedExpr(m->base) && supportedType(expr->type, expr->span);
    }
    case NodeKind::Try: return supportedExpr(cast<TryExpr>(expr)->operand);
    case NodeKind::Copy: return supportedExpr(cast<CopyExpr>(expr)->operand);
    case NodeKind::Spawn: threaded_ = true; return supportedCall(cast<SpawnExpr>(expr)->call);
    case NodeKind::Sized:
    case NodeKind::ErrorExpr: return false; // the type checker reported it
    case NodeKind::NamedType:
    case NodeKind::OptionalType:
    case NodeKind::TupleType:
    case NodeKind::UnpackStmt:
    case NodeKind::WildcardPattern:
    case NodeKind::NonePattern:
    case NodeKind::NamePattern:
    case NodeKind::LiteralPattern:
    case NodeKind::Block:
    case NodeKind::ExprStmt:
    case NodeKind::AssignStmt:
    case NodeKind::VarDeclStmt:
    case NodeKind::IfStmt:
    case NodeKind::WhileStmt:
    case NodeKind::ForStmt:
    case NodeKind::ReturnStmt:
    case NodeKind::BreakStmt:
    case NodeKind::ContinueStmt:
    case NodeKind::PassStmt:
    case NodeKind::MatchStmt:
    case NodeKind::RaiseStmt:
    case NodeKind::TryStmt:
    case NodeKind::AssertStmt:
    case NodeKind::WithStmt:
    case NodeKind::RegionStmt:
    case NodeKind::UnsafeStmt:
    case NodeKind::DeferStmt:
    case NodeKind::DelStmt:
    case NodeKind::FuncDecl:
    case NodeKind::ImportDecl:
    case NodeKind::ClassDecl:
    case NodeKind::InterfaceDecl:
    case NodeKind::FieldDecl:
    case NodeKind::Module: break;
    }
    llvm_unreachable("not an expression");
}

bool IRGen::supportedCall(CallExpr* call) {
    auto args = [&] {
        bool ok = true;
        for (CallArg& a : call->args) ok &= supportedExpr(a.value);
        return ok;
    };
    if (isa<SizedExpr>(call->callee)) return args() && supportedType(call->type, call->span); // int{32}(x)
    if (auto* member = dyn_cast<MemberExpr>(call->callee)) {
        if (member->staticMember) return args() && supportedType(call->type, call->span);
        if (auto* inner = dyn_cast<CallExpr>(member->base)) { // super().m(...)
            auto* name = dyn_cast<NameExpr>(inner->callee);
            if (name && name->symbol && name->symbol->kind == SymbolKind::BuiltinValue)
                return args() && supportedType(call->type, call->span);
        }
        if (!supportedExpr(member->base)) return false;
        const Type* base = member->base->type;
        if (base->isMapOrSet() || base->is(TypeKind::Thread) || base->is(TypeKind::Channel))
            return args() && supportedType(call->type, call->span);
        if (base->is(TypeKind::Class) || base->is(TypeKind::Interface))
            return args() && supportedType(call->type, call->span);
        return unsupported(call->callee->span, "methods on " + base->str(), "§19");
    }
    if (auto* index = dyn_cast<IndexExpr>(call->callee)) {
        auto* name = dyn_cast<NameExpr>(index->base);
        if (name && isBuiltin(name->symbol, "alloc")) return args();
        if (name && name->name == "ptr") return args(); // `ptr[uint{8}](p)`
        if (name && name->name == "channel") return supportedType(call->type, call->span);
        return supportedType(call->type, call->span); // list[T]()
    }
    auto* callee = cast<NameExpr>(call->callee);
    Symbol* sym = callee->symbol;
    switch (sym->kind) {
    case SymbolKind::Function: return args();
    case SymbolKind::Class: return args() && supportedType(call->type, call->span);
    case SymbolKind::Struct: return args() && supportedType(call->type, call->span);
    case SymbolKind::BuiltinType: return args() && supportedType(call->type, call->span);
    case SymbolKind::BuiltinValue: return true; // super(), only as `super().m(...)`
    case SymbolKind::BuiltinFunction: break;
    default: return false; // reported by the type checker
    }
    const std::string& n = sym->name;
    if (n == "perftime") return unsupported(call->span, "`with perftime(...)`", "§9");
    if (n == "range" || n == "enumerate") return false; // reported by the type checker outside `for`
    return args() && supportedType(call->type, call->span);
}

// ============================================================================
// Module and declarations
// ============================================================================

std::unique_ptr<llvm::Module> IRGen::generate(ModuleNode* source, std::unique_ptr<llvm::Module> into) {
    // Generic declarations aren't compiled themselves: the type checker made a copy of each for
    // every list of type arguments it's used with, and those are ordinary declarations.
    ModuleNode filtered(source->span);
    for (Node* item : source->items) {
        auto* fn = dyn_cast<FuncDecl>(item);
        auto* cls = dyn_cast<ClassDecl>(item);
        auto* iface = dyn_cast<InterfaceDecl>(item);
        if ((fn && !fn->typeParams.empty()) || (cls && !cls->typeParams.empty()) ||
            (iface && !iface->typeParams.empty()))
            continue;
        if (cls) std::erase_if(cls->methods, [](FuncDecl* m) { return !m->typeParams.empty(); });
        filtered.items.push_back(item);
    }
    ModuleNode* module = &filtered;
    if (!checkSupported(module)) return nullptr;
    stackObjects_ = findStackObjects(module, checker_);

    module_ = std::move(into);
    declareRuntimeTypes();
    startDebugInfo(source->span.file);
    FuncDecl* userMain = nullptr;
    for (Node* item : module->items) {
        if (auto* fn = dyn_cast<FuncDecl>(item)) {
            declareFunction(fn);
            if (fn->name == "main" && fn->symbol && fn->symbol->module.empty()) userMain = fn; // the main file's
        } else if (auto* decl = dyn_cast<VarDeclStmt>(item); decl && decl->storage != Storage::Const) {
            declareGlobal(decl->symbol);
        } else if (auto* assign = dyn_cast<AssignStmt>(item)) {
            declareGlobal(assign->declared);
        }
    }
    for (Node* item : module->items)
        if (auto* cls = dyn_cast<ClassDecl>(item); cls && cls->symbol)
            (cls->isStruct ? heapStructs_ : heapClasses_).push_back(cls->symbol);
    declareStructs(module);
    declareClasses(module);
    emitGlobalInitializer(module);
    for (Node* item : module->items) {
        if (auto* fn = dyn_cast<FuncDecl>(item)) emitFunction(fn);
        if (auto* cls = dyn_cast<ClassDecl>(item))
            for (FuncDecl* m : cls->methods) emitFunction(m);
    }
    llvm::Function* dropGlobals = emitDropGlobals(module);
    emitEntryPoint(userMain, dropGlobals);
    annotateAliasing();
    finishDebugInfo();
    return std::move(module_);
}

void IRGen::declareRuntimeTypes() {
    // Must match runtime/alder_rt.h.
    llvm::Type* ptr = builder_.getPtrTy();
    llvm::Type* i32 = builder_.getInt32Ty();
    llvm::Type* i64 = builder_.getInt64Ty();
    headerTy_ = llvm::StructType::create(context_, {i64, ptr, ptr, ptr, i32, i32}, "alder.header");
    stringTy_ = llvm::StructType::create(context_, {headerTy_, i64, i64}, "alder.string"); // text follows
    listTy_ = llvm::StructType::create(context_, {headerTy_, i64, i64, ptr}, "alder.list");
    viewTy_ = llvm::StructType::create(context_, {ptr, i64, i64}, "alder.view");
    bufTy_ = llvm::StructType::create(context_, {ptr, i64, i64, llvm::ArrayType::get(builder_.getInt8Ty(), 64)},
                                      "alder.buf"); // AlderBuf
    locTy_ = llvm::StructType::create(context_, {ptr, ptr, i32, i32}, "alder.loc");
    typeInfoTy_ = llvm::StructType::create(context_, {ptr, i32, i32, i64, ptr, i32, i32}, "alder.typeinfo");
    mapTy_ = llvm::StructType::create(context_, {headerTy_, i64, i64}, "alder.map"); // the rest is the runtime's
    mapIterTy_ = llvm::StructType::create(context_, {i64, i64, i64}, "alder.map_iter");
    classInfoTy_ = llvm::StructType::create(context_, {typeInfoTy_, i64, ptr, ptr, ptr, ptr}, "alder.class_info");
    interfaceTy_ = llvm::StructType::create(context_, {ptr, ptr}, "alder.interface");
}

llvm::Type* IRGen::lower(const Type* type) {
    switch (type->kind) {
    case TypeKind::Int: return builder_.getIntNTy(type->bits);
    case TypeKind::Float: return type->bits == 32 ? builder_.getFloatTy() : builder_.getDoubleTy();
    case TypeKind::Bool: return builder_.getInt1Ty();
    case TypeKind::Void: return builder_.getVoidTy();
    case TypeKind::String:
    case TypeKind::List:
    case TypeKind::Map:
    case TypeKind::Set:
    case TypeKind::Thread:
    case TypeKind::Channel: return builder_.getPtrTy();
    case TypeKind::Class:
        if (type->isStruct()) return structLayout(type->decl).type;
        return builder_.getPtrTy();
    case TypeKind::View: return viewTy_;
    case TypeKind::Interface: return interfaceTy_;
    case TypeKind::Tuple: { // an anonymous struct
        std::vector<llvm::Type*> elems;
        for (const Type* e : type->elems) elems.push_back(lower(e));
        return llvm::StructType::get(context_, elems);
    }
    case TypeKind::Ptr: return builder_.getPtrTy();
    case TypeKind::Optional: // see IRGenOptionals.cpp
        if (isNullable(type)) return lower(type->elem);
        return llvm::StructType::get(context_, {builder_.getInt1Ty(), lower(type->elem)});
    default: llvm_unreachable("type rejected by checkSupported");
    }
}

void IRGen::declareFunction(FuncDecl* fn) {
    const Signature& sig = checker_.signature(fn);
    if (fn->isExtern) return declareExtern(fn, sig);
    const Symbol* owner = fn->symbol ? fn->symbol->owner : nullptr;
    bool method = owner && !fn->isStatic;
    // Internal linkage: only the C `main` wrapper is visible outside the module, and the
    // `alder.` prefix keeps user names from clashing with the runtime and libc. Methods are
    // `alder.Class.method`, with `self` first.
    std::string name = "alder." + (owner ? irName(owner) + "." : std::string()) +
                       (fn->symbol && !owner ? irName(fn->symbol) : fn->name);
    auto* f = llvm::Function::Create(functionType(sig, method), llvm::Function::InternalLinkage, name, module_.get());
    unsigned first = method ? 1 : 0;
    if (method) f->getArg(0)->setName("self");
    for (size_t i = 0; i < sig.names.size(); ++i) f->getArg(first + i)->setName(sig.names[i]);
    functions_[fn] = f;
    if (sources_.isLibrary(fn->span.file)) f->addFnAttr(kLibraryAttr); // dropped by the backend if unused
}

void IRGen::declareGlobal(Symbol* sym) {
    llvm::Type* type = lower(sym->type);
    slots_[sym] = new llvm::GlobalVariable(*module_, type, /*isConstant=*/false, llvm::GlobalValue::InternalLinkage,
                                           llvm::Constant::getNullValue(type), "alder.global." + sym->name);
}

void IRGen::emitGlobalInitializer(ModuleNode* module) {
    std::vector<std::pair<Symbol*, Expr*>> globals;
    for (Node* item : module->items) {
        if (auto* decl = dyn_cast<VarDeclStmt>(item); decl && decl->storage != Storage::Const)
            globals.emplace_back(decl->symbol, decl->init);
        else if (auto* assign = dyn_cast<AssignStmt>(item))
            globals.emplace_back(assign->declared, assign->value);
    }
    bool statics = std::any_of(module->items.begin(), module->items.end(), [](Node* item) {
        auto* cls = dyn_cast<ClassDecl>(item);
        return cls && std::any_of(cls->fields.begin(), cls->fields.end(), [](FieldDecl* f) { return f->isStatic; });
    });
    if (globals.empty() && !statics) return;

    globalInit_ = llvm::Function::Create(llvm::FunctionType::get(builder_.getVoidTy(), false),
                                         llvm::Function::InternalLinkage, "alder.init_globals", module_.get());
    FunctionState state{globalInit_, "the global variables", nullptr};
    llvm::SaveAndRestore current(fn_, &state);
    debugFunction(globalInit_, module->span, "the global variables");
    builder_.SetInsertPoint(llvm::BasicBlock::Create(context_, "entry", globalInit_));
    startLocking();
    emitStaticFieldInits(module); // static fields first: like constants, they don't depend on globals
    // In file order: a global's initializer may only use globals above it.
    for (auto [sym, init] : globals) {
        DebugLine line(*this, init->span);
        FullExpr full(*this);
        llvm::Value* value = emitOwned(init, sym->type);
        if (sym->storage == Storage::Final) value = emitFreeze(value, sym->type);
        if (threaded_) shareValue(value, sym->type); // every thread can see it
        builder_.CreateStore(value, slotFor(sym));
    }
    builder_.CreateRetVoid();
}

llvm::Function* IRGen::emitDropGlobals(ModuleNode* module) {
    std::vector<Symbol*> counted;
    for (Node* item : module->items) {
        Symbol* sym = nullptr;
        if (auto* decl = dyn_cast<VarDeclStmt>(item); decl && decl->storage != Storage::Const)
            sym = decl->symbol;
        else if (auto* assign = dyn_cast<AssignStmt>(item))
            sym = assign->declared;
        if (sym && isCounted(sym->type)) counted.push_back(sym);
    }
    std::vector<Symbol*> statics = countedStaticFields(module);
    counted.insert(counted.begin(), statics.begin(), statics.end()); // released last
    if (counted.empty()) return nullptr;
    auto* f = llvm::Function::Create(llvm::FunctionType::get(builder_.getVoidTy(), false),
                                     llvm::Function::InternalLinkage, "alder.drop_globals", module_.get());
    FunctionState state{f, "the global variables", nullptr};
    llvm::SaveAndRestore current(fn_, &state);
    builder_.SetInsertPoint(llvm::BasicBlock::Create(context_, "entry", f));
    for (auto it = counted.rbegin(); it != counted.rend(); ++it) // in reverse order of creation
        emitRelease(builder_.CreateLoad(lower((*it)->type), slotFor(*it)), (*it)->type);
    builder_.CreateRetVoid();
    return f;
}

void IRGen::emitFunction(FuncDecl* fn) {
    if (fn->isExtern) return; // in C
    llvm::Function* f = functions_.at(fn);
    const Signature& sig = checker_.signature(fn);
    const Symbol* owner = fn->symbol ? fn->symbol->owner : nullptr;
    FunctionState state{f, owner ? owner->name + "." + fn->name : fn->name, sig.ret};
    state.lifetimes = analyzeLifetimes(fn);
    state.raises = !sig.raises.empty();
    llvm::SaveAndRestore current(fn_, &state);
    debugFunction(f, fn->span, state.name);

    builder_.SetInsertPoint(llvm::BasicBlock::Create(context_, "entry", f));
    if (fn->isAbstract) {
        // Its class is abstract, so no object has it as its own method: this is only what the
        // class's vtable slot holds until a subclass's takes it.
        emitPanic("abstract method `" + state.name + "` called", fn->nameSpan);
        return;
    }
    startLocking();
    pushScope(); // the parameters the function owns
    size_t i = 0;
    unsigned argNo = 0;
    // A borrowed object is kept alive by the caller for the whole call: telling the optimiser
    // it can be read lets it hoist loads of its fields, length and data out of loops.
    auto knownObject = [&](llvm::Argument* arg, const Type* type) {
        uint64_t bytes = 0;
        if (type->is(TypeKind::List))
            bytes = sizeOf(listTy_);
        else if (type->is(TypeKind::String))
            bytes = sizeOf(stringTy_);
        else if (type->isMapOrSet())
            bytes = sizeOf(mapTy_);
        else if (type->isClass() && type->decl && type->decl->kind == SymbolKind::Class)
            bytes = sizeOf(layoutOf(type->decl).type);
        if (!bytes) return;
        arg->addAttr(llvm::Attribute::NonNull);
        arg->addAttr(llvm::Attribute::NoUndef);
        arg->addAttr(llvm::Attribute::getWithDereferenceableBytes(context_, bytes));
        arg->addAttr(llvm::Attribute::getWithAlignment(context_, llvm::Align(8)));
    };
    for (const Param& p : fn->params) {
        llvm::Argument* arg = f->getArg(argNo++);
        // Described once its storage is settled, below (a slot, or the argument itself).
        struct Describe {
            IRGen& gen;
            const Param& p;
            unsigned argNo;
            ~Describe() {
                auto it = gen.slots_.find(p.symbol);
                if (it != gen.slots_.end()) gen.debugVariable(p.symbol, it->second, argNo);
            }
        } describe{*this, p, argNo};
        if (p.isSelf && owner->kind == SymbolKind::Class) knownObject(arg, p.symbol->type);
        if (!p.isSelf && (sig.modes[i] == ParamMode::Default || sig.modes[i] == ParamMode::Final))
            knownObject(arg, p.symbol->type);
        if (p.isSelf && owner->kind == SymbolKind::Struct) { // the receiver's own storage
            slots_[p.symbol] = arg;
            state.self = p.symbol;
            continue;
        }
        if (p.isSelf) { // borrowed from the caller, and never reassigned
            llvm::AllocaInst* slot = createSlot(arg->getType(), "self.addr");
            builder_.CreateStore(arg, slot);
            slots_[p.symbol] = slot;
            state.self = p.symbol;
            continue;
        }
        ParamMode mode = sig.modes[i++];
        if (mode == ParamMode::Ref) {
            slots_[p.symbol] = arg; // already the address of the caller's variable
            continue;
        }
        if (byPointer(p.symbol->type, mode)) { // a large struct: the caller's copy, borrowed
            if (!state.lifetimes.reassigned.count(p.symbol)) {
                slots_[p.symbol] = arg;
                continue;
            }
            llvm::Value* value = builder_.CreateLoad(lower(p.symbol->type), arg, p.name);
            slots_[p.symbol] = createSlot(value->getType(), p.name + ".addr");
            if (isCounted(p.symbol->type)) emitRetain(value, p.symbol->type);
            initVariable(p.symbol, value);
            continue;
        }
        llvm::AllocaInst* slot = createSlot(arg->getType(), p.name + ".addr");
        slots_[p.symbol] = slot;
        const Type* type = p.symbol->type;
        // Arguments are borrowed from the caller, except `copy` ones, which are handed over.
        // A parameter the function assigns to takes a count of its own first, since
        // assigning releases the old value.
        if (isCounted(type) && mode != ParamMode::Copy && state.lifetimes.reassigned.count(p.symbol))
            emitRetain(arg, type);
        if (isCounted(type) && (mode == ParamMode::Copy || state.lifetimes.reassigned.count(p.symbol)))
            initVariable(p.symbol, arg);
        else
            builder_.CreateStore(arg, slot);
    }

    emitBlock(fn->body);
    if (blockOpen()) {
        // The type checker made sure non-void functions return on every path.
        if (sig.ret->is(TypeKind::Void)) {
            popScope();
            if (blockOpen()) emitRet(nullptr);
        } else {
            builder_.CreateUnreachable();
        }
    }
    finishDebugFunction();
    llvm::EliminateUnreachableBlocks(*f);
}

void IRGen::emitEntryPoint(FuncDecl* userMain, llvm::Function* dropGlobals) {
    // The C entry point: initialise globals, run the program's `main`, release the globals,
    // return the exit code.
    auto* f = llvm::Function::Create(llvm::FunctionType::get(builder_.getInt32Ty(), false),
                                     llvm::Function::ExternalLinkage, "main", module_.get());
    // Described as the program's `main`, which is usually inlined into it.
    debugFunction(f, userMain->span, "main");
    builder_.SetInsertPoint(llvm::BasicBlock::Create(context_, "entry", f));
    if (globalInit_) builder_.CreateCall(globalInit_);
    llvm::Value* result = builder_.CreateCall(functions_.at(userMain));
    // An error that escapes `main` is printed, and the exit code is 1.
    llvm::Value* err = nullptr;
    if (!checker_.signature(userMain).raises.empty()) {
        err = result->getType()->isStructTy() ? builder_.CreateExtractValue(result, 1, "err") : result;
        result = result->getType()->isStructTy() ? builder_.CreateExtractValue(result, 0, "result") : nullptr;
        builder_.CreateCall(runtime(Runtime::ReportError), {err}); // does nothing for null
    }
    if (threaded_) builder_.CreateCall(runtime(Runtime::JoinProgram)); // `main` acts as a `with threads:`
    // Cycles still waiting to be collected are freed too, so every `__del__` runs: first
    // while the globals are there for them to use, then those only the globals held.
    if (hasDrops_) builder_.CreateCall(runtime(Runtime::GcCollect));
    if (dropGlobals) builder_.CreateCall(dropGlobals);
    if (hasDrops_ && !options_.rcStats) builder_.CreateCall(runtime(Runtime::GcCollect));
    if (options_.rcStats) builder_.CreateCall(runtime(Runtime::RcStats));
    const Type* ret = checker_.signature(userMain).ret;
    llvm::Value* code = ret->isInteger()
                            ? builder_.CreateIntCast(result, builder_.getInt32Ty(), ret->isSigned, "exit_code")
                            : builder_.getInt32(0);
    if (err) code = builder_.CreateSelect(builder_.CreateIsNotNull(err), builder_.getInt32(1), code, "exit_code");
    builder_.CreateRet(code);
}

// ============================================================================
// Statements
// ============================================================================

void IRGen::emitBlock(BlockStmt* block) {
    if (!block) return;
    pushScope(); // a block's variables end with it
    for (Stmt* s : block->stmts) {
        ensureInsertPoint();
        emitStmt(s);
    }
    popScope();
}

void IRGen::emitStmt(Stmt* stmt) {
    DebugLine line(*this, stmt->span);
    if (threaded_ && fn_->lockMark && (isa<AssignStmt>(stmt) || isa<UnpackStmt>(stmt))) {
        bool writes = writesShared(stmt);
        llvm::SaveAndRestore mode(fn_->writes, writes);
        if (writes) setLockWrite(true);
        emitStmtKind(stmt);
        if (writes && blockOpen()) setLockWrite(false);
        return;
    }
    emitStmtKind(stmt);
}

void IRGen::emitStmtKind(Stmt* stmt) {
    switch (stmt->kind()) {
    case NodeKind::Block: return emitBlock(cast<BlockStmt>(stmt));
    case NodeKind::ExprStmt: {
        FullExpr full(*this); // a discarded result is a temporary
        emitExpr(cast<ExprStmt>(stmt)->expr);
        return;
    }
    case NodeKind::AssignStmt: return emitAssign(cast<AssignStmt>(stmt));
    case NodeKind::UnpackStmt: return emitUnpack(cast<UnpackStmt>(stmt));
    case NodeKind::DelStmt:
        for (Expr* t : cast<DelStmt>(stmt)->targets) {
            FullExpr full(*this);
            emitRawFree(emitExpr(t), t->span);
        }
        return;
    case NodeKind::VarDeclStmt: {
        auto* d = cast<VarDeclStmt>(stmt);
        if (d->storage == Storage::Const) return; // uses become constants
        FullExpr full(*this);
        llvm::Value* value;
        if (d->storage == Storage::Final)
            value = emitFreeze(emitMovable(d->init, d->symbol->type, false), d->symbol->type);
        else
            value = emitOwned(d->init, d->symbol->type);
        full.finish();
        initVariable(d->symbol, value);
        return;
    }
    case NodeKind::IfStmt: return emitIf(cast<IfStmt>(stmt));
    case NodeKind::WhileStmt: return emitWhile(cast<WhileStmt>(stmt));
    case NodeKind::ForStmt: return emitFor(cast<ForStmt>(stmt));
    case NodeKind::ReturnStmt: return emitReturn(cast<ReturnStmt>(stmt));
    case NodeKind::BreakStmt:
        releaseScopes(fn_->loop->scopeDepth);
        builder_.CreateBr(fn_->loop->breakTo);
        return;
    case NodeKind::ContinueStmt:
        releaseScopes(fn_->loop->scopeDepth);
        builder_.CreateBr(fn_->loop->continueTo);
        return;
    case NodeKind::PassStmt: return;
    case NodeKind::MatchStmt: return emitMatch(cast<MatchStmt>(stmt));
    case NodeKind::AssertStmt: return emitAssert(cast<AssertStmt>(stmt));
    case NodeKind::WithStmt: return emitWith(cast<WithStmt>(stmt));
    case NodeKind::UnsafeStmt: {
        pushScope();
        emitBlock(cast<UnsafeStmt>(stmt)->body);
        popScope();
        return;
    }
    case NodeKind::RegionStmt: { // an arena, freed when the block is left (after its variables)
        builder_.CreateCall(runtime(Runtime::RegionEnter), {});
        pushScope();
        fn_->scopes.back().region = true;
        emitBlock(cast<RegionStmt>(stmt)->body);
        popScope();
        return;
    }
    case NodeKind::DeferStmt: // runs when the block is left, whichever way
        fn_->scopes.back().exits.push_back({cast<DeferStmt>(stmt)->body, nullptr, stmt->span});
        return;
    case NodeKind::RaiseStmt: return emitRaiseStmt(cast<RaiseStmt>(stmt));
    case NodeKind::TryStmt: return emitTry(cast<TryStmt>(stmt));
    default: llvm_unreachable("statement rejected by checkSupported");
    }
}

void IRGen::emitAssign(AssignStmt* assign) {
    FullExpr full(*this);
    // The target's storage: a variable, or a list or view element (bounds-checked once, so
    // `xs[f()] += 1` calls `f` once).
    llvm::Value* address;
    const Type* type;
    if (auto* index = dyn_cast<IndexExpr>(assign->target); index && index->base->type->is(TypeKind::Map))
        return emitMapAssign(assign, index);
    if (auto* index = dyn_cast<IndexExpr>(assign->target)) {
        Expr* base = index->base;
        Expr* i = index->indices[0];
        // A struct's `__setitem__` (`ref self`) changes the struct where it is.
        llvm::Value* baseValue = base->type->isStruct() ? receiverAddress(base) : emitExpr(base);
        llvm::Value* indexValue = emitExpr(i);
        if (hasDunders(base->type)) { // `obj[i] = v` calls `__setitem__`; `obj[i] += v` gets first
            llvm::Value* value = emitExpr(assign->value);
            const Type* valueType = assign->value->type;
            if (assign->op) {
                const Type* elem = index->type; // what `__getitem__` returns
                llvm::Value* current = emitDunderCall(baseValue, base->type, "__getitem__", {indexValue}, {i->type});
                if (isCounted(elem)) addTemp(current, elem);
                value = elem->is(TypeKind::String) ? emitConcat(current, value, elem)
                                                   : emitArithmetic(*assign->op, current, value, elem, assign->span);
                valueType = elem;
                if (isCounted(elem)) addTemp(value, elem);
            }
            emitDunderCall(baseValue, base->type, "__setitem__", {indexValue, value}, {i->type, valueType});
            return;
        }
        // For plain assignment the value is evaluated before the bounds check, as in Python.
        if (!assign->op) {
            llvm::Value* value = emitOwned(assign->value, base->type->elem);
            address = elementAddress(baseValue, base->type, indexValue, i->type, index->span);
            if (threaded_ && base->type->is(TypeKind::Ptr))
                shareValue(value, base->type->elem); // raw memory: any thread may read it
            else
                shareInto(heapObjectOf(baseValue, base->type), value, base->type->elem);
            storeValue(value, address, base->type->elem);
            return;
        }
        address = elementAddress(baseValue, base->type, indexValue, i->type, index->span);
        type = base->type->elem;
    } else if (auto* member = dyn_cast<MemberExpr>(assign->target)) {
        type = member->type;
        if (!assign->op) { // the value first, then the object, as in Python
            llvm::Value* value = emitOwned(assign->value, type);
            if (threaded_ && member->staticMember) {
                shareValue(value, type);
            } else if (threaded_ && member->base->type->is(TypeKind::Class) && !member->base->type->isStruct()) {
                llvm::Value* obj = emitExpr(member->base);
                const ClassLayout& layout = layoutOf(member->base->type->decl);
                shareInto(obj, value, type);
                storeValue(value, fieldAddress(obj, layout, member->base->type->decl->findMember(member->member)),
                           type);
                return;
            }
            storeValue(value, memberAddress(member), type);
            return;
        }
        address = memberAddress(member);
    } else {
        Symbol* sym = assign->declares ? assign->declared : cast<NameExpr>(assign->target)->symbol;
        type = sym->type;
        if (!assign->op) {
            llvm::Value* value = emitOwned(assign->value, type);
            if (!assign->declares && isGlobalSlot(sym)) { // every thread can see it
                if (threaded_) shareValue(value, type);
                storeValue(value, slotFor(sym), type);
                return;
            }
            full.finish();
            if (assign->declares)
                initVariable(sym, value);
            else
                storeValue(value, slotFor(sym), type);
            return;
        }
        address = slotFor(sym);
    }

    auto* name = dyn_cast<NameExpr>(assign->target);
    if (type->is(TypeKind::String) && name && stable(name, /*acrossStatements=*/false)) {
        // `s += t` on a local: the variable's reference goes to the runtime, which appends in
        // place when nothing else holds the string. Nothing in `t` can replace `s` meanwhile.
        if (buildsString(assign->value)) {
            llvm::Value* buf = createSlot(bufTy_, "append.buf");
            builder_.CreateCall(runtime(Runtime::BufInit), {buf});
            emitStringPieces(buf, assign->value);
            llvm::Value* owned = builder_.CreateLoad(lower(type), address, "current");
            builder_.CreateStore(builder_.CreateCall(runtime(Runtime::StrAppendBuf), {owned, buf}, "appended"),
                                 address);
            return;
        }
        llvm::Value* rhs = emitExpr(assign->value);
        llvm::Value* owned = builder_.CreateLoad(lower(type), address, "current");
        builder_.CreateStore(builder_.CreateCall(runtime(Runtime::StrAppend), {owned, rhs}, "appended"), address);
        return;
    }
    llvm::Value* current = builder_.CreateLoad(lower(type), address, "current");
    if (type->is(TypeKind::List)) { // `xs += ys` appends in place
        emitExtend(current, emitExpr(assign->value), assign->value->type, assign->span);
        return;
    }
    llvm::Value* rhs = emitExpr(assign->value);
    llvm::Value* result = type->is(TypeKind::String)
                              ? emitConcat(current, rhs, type)
                              : emitArithmetic(*assign->op, current, rhs, type, assign->span, assign->value->type);
    storeValue(result, address, type);
}

llvm::Value* IRGen::emitCondition(Expr* cond) {
    FullExpr full(*this);
    llvm::Value* value = emitExpr(cond);
    full.finish(); // before branching
    return value;
}

void IRGen::emitIf(IfStmt* stmt) {
    // A condition known at compile time (`if DEBUG:`) picks its branch now: a branch that's
    // never taken produces no code, and one that always is ends the chain.
    std::vector<CondBlock*> branches;
    BlockStmt* elseBody = stmt->elseBody;
    for (CondBlock& branch : stmt->branches) {
        std::optional<bool> known = checker_.constCondition(branch.cond);
        if (known && !*known) continue;
        if (known) {
            elseBody = branch.body;
            break;
        }
        branches.push_back(&branch);
    }
    if (branches.empty()) {
        if (elseBody) emitBlock(elseBody);
        return;
    }
    llvm::BasicBlock* end = newBlock("if.end");
    for (size_t i = 0; i < branches.size(); ++i) {
        CondBlock& branch = *branches[i];
        bool last = i + 1 == branches.size();
        llvm::BasicBlock* then = newBlock("if.then");
        llvm::BasicBlock* next = last ? (elseBody ? newBlock("if.else") : end) : newBlock("if.elif");
        builder_.CreateCondBr(emitCondition(branch.cond), then, next);
        enter(then);
        emitBlock(branch.body);
        if (blockOpen()) builder_.CreateBr(end);
        if (next != end) enter(next);
    }
    if (elseBody) {
        emitBlock(elseBody);
        if (blockOpen()) builder_.CreateBr(end);
    }
    enter(end);
}

void IRGen::emitWhile(WhileStmt* stmt) {
    llvm::BasicBlock* cond = newBlock("while.cond");
    llvm::BasicBlock* body = newBlock("while.body");
    llvm::BasicBlock* end = newBlock("while.end");
    builder_.CreateBr(cond);
    enter(cond);
    quiescent(); // each step
    builder_.CreateCondBr(emitCondition(stmt->cond), body, end);
    enter(body);
    {
        LoopTargets targets{end, cond, fn_->scopes.size()};
        llvm::SaveAndRestore inLoop(fn_->loop, &targets);
        emitBlock(stmt->body);
    }
    if (blockOpen()) builder_.CreateBr(cond);
    enter(end);
}

void IRGen::emitFor(ForStmt* stmt) {
    if (CallExpr* range = builtinCall(stmt->iterable, "range")) return emitForRange(stmt, range);
    if (stmt->iterable->type->is(TypeKind::Channel)) return emitChannelLoop(stmt);
    emitForEach(stmt);
}

void IRGen::emitForRange(ForStmt* stmt, CallExpr* range) {
    // range(stop), range(start, stop) or range(start, stop, step), each evaluated once.
    llvm::Type* i64 = builder_.getInt64Ty();
    size_t n = range->args.size();
    llvm::Value *start, *stop, *step;
    {
        FullExpr full(*this);
        start = n >= 2 ? emitExpr(range->args[0].value) : llvm::ConstantInt::get(i64, 0);
        stop = emitExpr(range->args[n >= 2 ? 1 : 0].value);
        step = n == 3 ? emitExpr(range->args[2].value) : llvm::ConstantInt::get(i64, 1);
    }

    auto* constStep = dyn_cast<llvm::ConstantInt>(step);
    if (!constStep || constStep->isZero())
        checkOrPanic(
            builder_.CreateICmpEQ(step, llvm::ConstantInt::get(i64, 0)),
            [&] { emitPanic("range() step can't be zero", range->args[2].value->span); }, "range.zero_step");

    // A hidden counter drives the loop, so assigning to the loop variable inside the body
    // doesn't change the iteration (as in Python).
    llvm::AllocaInst* counter = createSlot(i64, "for.counter");
    builder_.CreateStore(start, counter);
    llvm::BasicBlock* cond = newBlock("for.cond");
    llvm::BasicBlock* body = newBlock("for.body");
    llvm::BasicBlock* inc = newBlock("for.inc");
    llvm::BasicBlock* end = newBlock("for.end");
    builder_.CreateBr(cond);

    enter(cond);
    quiescent(); // each step
    llvm::Value* i = builder_.CreateLoad(i64, counter, "i");
    llvm::Value* more;
    if (constStep && !constStep->isNegative()) {
        more = builder_.CreateICmpSLT(i, stop);
    } else if (constStep) {
        more = builder_.CreateICmpSGT(i, stop);
    } else {
        llvm::Value* up = builder_.CreateICmpSGT(step, llvm::ConstantInt::get(i64, 0));
        more = builder_.CreateSelect(up, builder_.CreateICmpSLT(i, stop), builder_.CreateICmpSGT(i, stop));
    }
    builder_.CreateCondBr(more, body, end);

    enter(body);
    builder_.CreateStore(i, slotFor(stmt->bindings[0].symbol));
    {
        LoopTargets targets{end, inc, fn_->scopes.size()};
        llvm::SaveAndRestore inLoop(fn_->loop, &targets);
        emitBlock(stmt->body);
    }
    if (blockOpen()) builder_.CreateBr(inc);

    enter(inc);
    llvm::Value* current = builder_.CreateLoad(i64, counter, "i");
    builder_.CreateStore(builder_.CreateAdd(current, step, "i.next"), counter);
    builder_.CreateBr(cond);
    enter(end);
}

llvm::Value* IRGen::emitHeld(Expr* expr, const std::string& name) {
    // A value a loop or `match` uses past its first statement: a variable nothing reassigns can
    // be borrowed; anything else is kept, with a count of its own, in a hidden variable of the
    // current scope.
    auto* var = dyn_cast<NameExpr>(expr);
    if (!isCounted(expr->type) || (var && stable(var, /*acrossStatements=*/true))) {
        FullExpr full(*this);
        return emitExpr(expr);
    }
    llvm::Value* value;
    {
        FullExpr full(*this);
        value = emitOwned(expr, nullptr);
    }
    llvm::AllocaInst* slot = createSlot(lower(expr->type), name);
    builder_.CreateStore(value, slot);
    fn_->scopes.back().slots.push_back({slot, expr->type});
    return value;
}

void IRGen::emitForEach(ForStmt* stmt) {
    // `for x in xs`, `for i, x in enumerate(xs)`, and the same over views and strings.
    if (auto* call = dyn_cast<CallExpr>(stmt->iterable)) // m.items() (typed as the map itself)
        if (auto* member = dyn_cast<MemberExpr>(call->callee);
            member && member->base->type->is(TypeKind::Map) && member->member == "items")
            return emitMapLoop(stmt, member->base, /*items=*/true);
    if (stmt->iterable->type->isMapOrSet()) return emitMapLoop(stmt, stmt->iterable, /*items=*/false);
    CallExpr* enumerate = builtinCall(stmt->iterable, "enumerate");
    Expr* source = enumerate ? enumerate->args[0].value : stmt->iterable;
    pushScope(); // holds the sequence for the whole loop
    llvm::Value* value = emitHeld(source, "for.seq");
    Symbol* indexVar = enumerate ? stmt->bindings[0].symbol : nullptr;
    if (enumerate && stmt->pairAsTuple) indexVar = nullptr; // `for p in enumerate(xs)`: one tuple
    const ForBinding& elementBinding = stmt->bindings[enumerate && !stmt->pairAsTuple ? 1 : 0];
    Symbol* elementVar = elementBinding.symbol;
    bool byRef = elementBinding.isRef; // `for ref p in pts`: the element itself, changed in place
    emitSequenceLoop(
        value, source->type, source->span,
        [&](llvm::Value* index, llvm::Value* element) {
            if (indexVar) builder_.CreateStore(index, slotFor(indexVar));
            if (byRef) {
                slots_[elementVar] = element; // its address
            } else if (stmt->unpacks) {       // `for a, b in pairs`: each binding owns its element
                for (size_t k = 0; k < stmt->bindings.size(); ++k)
                    initVariable(stmt->bindings[k].symbol,
                                 builder_.CreateExtractValue(element, static_cast<unsigned>(k)));
            } else if (enumerate && stmt->pairAsTuple) {
                llvm::Value* pair = llvm::PoisonValue::get(lower(elementVar->type));
                pair = builder_.CreateInsertValue(pair, index, 0);
                initVariable(elementVar, builder_.CreateInsertValue(pair, element, 1));
            } else {
                initVariable(elementVar, element); // owned; released at the end of each iteration
            }
            releaseLock(); // the element is read: other threads may use the sequence during the body
            emitBlock(stmt->body);
        },
        byRef);
    popScope();
}

void IRGen::emitMatch(MatchStmt* stmt) {
    const Type* type = stmt->subject->type;
    if (type->is(TypeKind::String) || type->is(TypeKind::Optional) || type->isClass()) {
        pushScope(); // holds the subject while the cases run
        llvm::Value* subject = emitHeld(stmt->subject, "match.subject");
        if (type->is(TypeKind::String))
            emitMatchString(stmt, subject);
        else if (type->isClass())
            emitMatchClass(stmt, subject);
        else
            emitMatchOptional(stmt, subject);
        popScope();
        return;
    }
    llvm::Value* subject = emitCondition(stmt->subject);
    llvm::BasicBlock* end = newBlock("match.end");

    // Constant cases become a `switch`; the first `_` or binding is its default. Cases after
    // that can never match (the type checker warned), so they aren't emitted.
    const MatchCase* catchAll = nullptr;
    for (const MatchCase& c : stmt->cases) {
        auto* name = dyn_cast<NamePattern>(c.pattern);
        if (isa<WildcardPattern>(c.pattern) || (name && !name->isConstant)) {
            catchAll = &c;
            break;
        }
    }
    llvm::BasicBlock* fallback = newBlock(catchAll ? "match.default" : "match.unreachable");
    llvm::SwitchInst* sw = builder_.CreateSwitch(subject, fallback, static_cast<unsigned>(stmt->cases.size()));

    for (const MatchCase& c : stmt->cases) {
        if (&c == catchAll) break;
        llvm::Value* value;
        if (auto* lit = dyn_cast<LiteralPattern>(c.pattern))
            value = emitRaw(lit->value);
        else
            value = emitConstant(*checker_.constValue(cast<NamePattern>(c.pattern)->symbol), type);
        llvm::BasicBlock* body = newBlock("match.case");
        sw->addCase(cast<llvm::ConstantInt>(value), body);
        enter(body);
        emitBlock(c.body);
        if (blockOpen()) builder_.CreateBr(end);
    }

    enter(fallback);
    if (catchAll) {
        if (auto* binding = dyn_cast<NamePattern>(catchAll->pattern))
            builder_.CreateStore(subject, slotFor(binding->symbol));
        emitBlock(catchAll->body);
        if (blockOpen()) builder_.CreateBr(end);
    } else {
        builder_.CreateUnreachable(); // exhaustive without a catch-all: `true` + `false`
    }
    enter(end);
}

void IRGen::emitMatchClass(MatchStmt* stmt, llvm::Value* subject) {
    // Class cases test the object's class, in order; `_` or a binding takes the rest. The type
    // checker made sure some case matches.
    const Type* type = stmt->subject->type;
    llvm::BasicBlock* end = newBlock("match.end");
    for (const MatchCase& c : stmt->cases) {
        auto* name = dyn_cast<NamePattern>(c.pattern);
        llvm::BasicBlock* next = nullptr;
        if (name && name->typeSymbol) {
            llvm::BasicBlock* body = newBlock("match.case");
            next = newBlock("match.next");
            builder_.CreateCondBr(isInstance(subject, name->typeSymbol), body, next);
            enter(body);
        }
        pushScope(); // the binding's
        if (name && name->symbol) bindToSubject(name->symbol, subject, type);
        emitBlock(c.body);
        popScope();
        if (blockOpen()) builder_.CreateBr(end);
        if (!next) break; // `_` or a binding: the cases after it never run
        enter(next);
    }
    if (blockOpen()) builder_.CreateUnreachable();
    enter(end);
}

void IRGen::emitMatchString(MatchStmt* stmt, llvm::Value* subject) {
    // Strings are compared case by case, in order. A string match always ends with `_` or a
    // binding (the type checker requires it), so some case always runs.
    const Type* type = stmt->subject->type;
    llvm::BasicBlock* end = newBlock("match.end");
    for (const MatchCase& c : stmt->cases) {
        auto* name = dyn_cast<NamePattern>(c.pattern);
        bool catchAll = isa<WildcardPattern>(c.pattern) || (name && !name->isConstant);
        if (catchAll) {
            pushScope(); // the binding's
            if (name) bindToSubject(name->symbol, subject, type);
            emitBlock(c.body);
            popScope();
            if (blockOpen()) builder_.CreateBr(end);
            break;
        }
        llvm::Value* value; // a literal or a constant: static data, no counting
        if (auto* lit = dyn_cast<LiteralPattern>(c.pattern))
            value = emitRaw(lit->value);
        else
            value = emitConstant(*checker_.constValue(name->symbol), type);
        llvm::BasicBlock* body = newBlock("match.case");
        llvm::BasicBlock* next = newBlock("match.next");
        llvm::Value* equal = builder_.CreateCall(runtime(Runtime::StrEq), {subject, value});
        builder_.CreateCondBr(builder_.CreateICmpNE(equal, builder_.getInt8(0)), body, next);
        enter(body);
        emitBlock(c.body);
        if (blockOpen()) builder_.CreateBr(end);
        enter(next);
    }
    if (blockOpen()) builder_.CreateUnreachable();
    enter(end);
}

void IRGen::emitReturn(ReturnStmt* stmt) {
    llvm::Value* value = nullptr;
    if (stmt->value) {
        FullExpr full(*this);
        value = emitMovable(stmt->value, fn_->ret, /*returning=*/true); // the caller gets the count
    }
    releaseScopes(0);
    if (blockOpen()) emitRet(value); // unless a `finally` returned or raised instead
}

void IRGen::emitAssert(AssertStmt* stmt) {
    llvm::BasicBlock* fail = newBlock("assert.fail");
    llvm::BasicBlock* ok = newBlock("assert.ok");
    builder_.CreateCondBr(emitCondition(stmt->cond), ok, fail);
    enter(fail);
    if (!stmt->message) {
        emitPanic("assertion failed", stmt->span);
    } else if (auto* text = dyn_cast<StringLiteralExpr>(stmt->message)) {
        emitPanic("assertion failed: " + text->value, stmt->span);
    } else {
        // The message is only evaluated when the assertion fails. Nothing is released: the
        // program ends here.
        FullExpr full(*this);
        llvm::Value* buf = createSlot(bufTy_, "assert.buf");
        builder_.CreateCall(runtime(Runtime::BufInit), {buf});
        std::string prefix = "assertion failed: ";
        builder_.CreateCall(runtime(Runtime::BufLit), {buf, cString(prefix), builder_.getInt64(prefix.size())});
        builder_.CreateCall(runtime(Runtime::BufStr), {buf, emitExpr(stmt->message)});
        llvm::Value* message = builder_.CreateCall(runtime(Runtime::BufToString), {buf});
        llvm::Value* data = builder_.CreateConstInBoundsGEP1_64(builder_.getInt8Ty(), message, sizeOf(stringTy_));
        llvm::Value* len = builder_.CreateLoad(builder_.getInt64Ty(), builder_.CreateStructGEP(stringTy_, message, 1));
        builder_.CreateCall(runtime(Runtime::Panic), {data, len, location(stmt->span)});
        builder_.CreateUnreachable();
    }
    enter(ok);
}

// ============================================================================
// Helpers
// ============================================================================

llvm::AllocaInst* IRGen::createSlot(llvm::Type* type, const std::string& name) {
    llvm::BasicBlock& entry = fn_->fn->getEntryBlock();
    llvm::IRBuilder<> atTop(&entry, entry.getFirstNonPHIOrDbgOrAlloca());
    return atTop.CreateAlloca(type, nullptr, name);
}

llvm::Value* IRGen::slotFor(Symbol* sym) {
    auto it = slots_.find(sym);
    if (it != slots_.end()) {
        if (isa<llvm::GlobalVariable>(it->second)) lockGlobal(sym);
        return it->second;
    }
    // A local seen for the first time (its declaration, a loop variable or a case binding).
    llvm::AllocaInst* slot = createSlot(lower(sym->type), sym->name);
    debugVariable(sym, slot);
    return slots_[sym] = slot;
}

llvm::BasicBlock* IRGen::newBlock(const std::string& name) {
    return llvm::BasicBlock::Create(context_, name); // added to the function when entered
}

void IRGen::enter(llvm::BasicBlock* block) {
    if (!block->getParent()) block->insertInto(fn_->fn);
    builder_.SetInsertPoint(block);
}

bool IRGen::blockOpen() { return !builder_.GetInsertBlock()->hasTerminator(); }

void IRGen::ensureInsertPoint() {
    if (!blockOpen()) enter(newBlock("dead"));
}

void IRGen::checkOrPanic(llvm::Value* failed, const std::function<void()>& panic, const std::string& name) {
    llvm::BasicBlock* bad = newBlock(name);
    llvm::BasicBlock* ok = newBlock(name + ".ok");
    builder_.CreateCondBr(failed, bad, ok);
    enter(bad);
    panic();
    if (blockOpen()) builder_.CreateUnreachable();
    enter(ok);
}

llvm::Constant* IRGen::cString(const std::string& text) {
    auto it = cStrings_.find(text);
    if (it != cStrings_.end()) return it->second;
    llvm::GlobalVariable* g = builder_.CreateGlobalString(text, ".str", 0, module_.get());
    g->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    return cStrings_[text] = g;
}

// ============================================================================
// Timing (§9)
// ============================================================================

llvm::Constant* IRGen::perfSite(const std::string& name) {
    auto it = perfSites_.find(name);
    if (it != perfSites_.end()) return it->second;
    // AlderPerfSite: {name, calls, total, min, max, next, registered}, all but the name zero.
    llvm::Type* ptr = builder_.getPtrTy();
    llvm::Type* i64 = builder_.getInt64Ty();
    auto* type = llvm::StructType::get(context_, {ptr, i64, i64, i64, i64, ptr, i64});
    llvm::Constant* zero = builder_.getInt64(0);
    llvm::Constant* null = llvm::ConstantPointerNull::get(builder_.getPtrTy());
    auto* init = llvm::ConstantStruct::get(type, {cString(name), zero, zero, zero, zero, null, zero});
    auto* g = new llvm::GlobalVariable(*module_, type, /*isConstant=*/false, llvm::GlobalValue::PrivateLinkage, init,
                                       "alder.perftime." + name);
    return perfSites_[name] = g;
}

void IRGen::emitWith(WithStmt* stmt) {
    // `with perftime("a"), perftime("b"):` starts the clocks in order; the scope's end (or a
    // `break`, `continue` or `return` out of it) records them in reverse.
    Expr* first = stmt->items.empty() ? nullptr : stmt->items[0].value;
    auto* threads = first ? dyn_cast<NameExpr>(first) : nullptr;
    if (threads && threads->symbol && threads->symbol->kind == SymbolKind::BuiltinValue &&
        threads->symbol->name == "threads")
        return emitWithThreads(stmt);
    if (stmt->isLock) return emitLock(stmt);
    pushScope();
    if (!stmt->items.empty() && stmt->items[0].value->type->is(TypeKind::Ptr)) {
        // `with buf = alloc[T](n):` frees `buf` however the block is left.
        for (WithItem& item : stmt->items) {
            llvm::Value* p = emitExpr(item.value);
            llvm::Value* slot = slotFor(item.symbol);
            builder_.CreateStore(p, slot);
            fn_->scopes.back().exits.push_back({nullptr, slot, item.value->span});
        }
        emitBlock(stmt->body);
        popScope();
        return;
    }
    if (options_.perftime) {
        for (WithItem& item : stmt->items) {
            auto* call = cast<CallExpr>(item.value);

            llvm::AllocaInst* start = createSlot(builder_.getInt64Ty(), "perftime.start");
            builder_.CreateStore(builder_.CreateCall(runtime(Runtime::PerfNow), {}, "start"), start);
            fn_->scopes.back().timers.push_back({perfSite(checker_.perftimeLabel(call)), start});
        }
    }
    emitBlock(stmt->body);
    popScope();
}

llvm::Constant* IRGen::location(SourceSpan at) {
    LineColumn lc = sources_.lineColumn(at.file, at.begin);
    std::string file(sources_.name(at.file));
    std::string key = fn_->name + "\n" + file + "\n" + std::to_string(lc.line);
    auto it = locations_.find(key);
    if (it != locations_.end()) return it->second;
    auto* value = llvm::ConstantStruct::get(locTy_, {cString(fn_->name), cString(file), builder_.getInt32(lc.line),
                                                     builder_.getInt32(sources_.isLibrary(at.file))});
    auto* g = new llvm::GlobalVariable(*module_, locTy_, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage, value,
                                       ".loc");
    g->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    return locations_[key] = g;
}

void IRGen::emitPanic(const std::string& message, SourceSpan at) {
    builder_.CreateCall(runtime(Runtime::Panic), {cString(message), builder_.getInt64(message.size()), location(at)});
    builder_.CreateUnreachable();
}

uint64_t IRGen::sizeOf(llvm::Type* type) const { return module_->getDataLayout().getTypeAllocSize(type); }

llvm::Function* IRGen::helperFunction(const std::string& name, llvm::FunctionType* type,
                                      const std::function<void(llvm::Function*)>& body) {
    if (llvm::Function* existing = module_->getFunction(name)) return existing;
    auto* f = llvm::Function::Create(type, llvm::Function::InternalLinkage, name, module_.get());
    // Generate it as a function of its own, then return to where we were.
    llvm::IRBuilderBase::InsertPointGuard keepPosition(builder_);
    FunctionState state{f, name, nullptr};
    llvm::SaveAndRestore current(fn_, &state);
    builder_.SetInsertPoint(llvm::BasicBlock::Create(context_, "entry", f));
    body(f);
    return f;
}

llvm::FunctionCallee IRGen::runtime(Runtime fn) {
    llvm::Type* ptr = builder_.getPtrTy();
    llvm::Type* i8 = builder_.getInt8Ty();
    llvm::Type* i32 = builder_.getInt32Ty();
    llvm::Type* i64 = builder_.getInt64Ty();
    llvm::Type* voidTy = builder_.getVoidTy();
    auto declare = [&](const char* name, llvm::Type* ret, std::vector<llvm::Type*> params) {
        return module_->getOrInsertFunction(name, llvm::FunctionType::get(ret, params, /*isVarArg=*/false));
    };
    auto noReturn = [](llvm::FunctionCallee callee) {
        auto* f = cast<llvm::Function>(callee.getCallee());
        f->setDoesNotReturn();
        f->setDoesNotThrow();
        f->addFnAttr(llvm::Attribute::Cold);
        // It reads its message and writes only to stderr before exiting, so a bounds check
        // in a loop doesn't stop the optimiser keeping a list's length or fields in registers.
        f->setMemoryEffects(llvm::MemoryEffects::readOnly() | llvm::MemoryEffects::inaccessibleMemOnly());
        return callee;
    };
    switch (fn) {
    case Runtime::Panic: return noReturn(declare("alder_panic", voidTy, {ptr, i64, ptr}));
    case Runtime::PanicIndex: return noReturn(declare("alder_panic_index", voidTy, {i64, i64, ptr, ptr}));
    case Runtime::PanicView: return noReturn(declare("alder_panic_view", voidTy, {i64, i64, i64, ptr}));
    case Runtime::PowI64: return declare("alder_pow_i64", i64, {i64, i64, ptr});
    case Runtime::StrConcat: return declare("alder_str_concat", ptr, {ptr, ptr});
    case Runtime::StrAppend: return declare("alder_str_append", ptr, {ptr, ptr});
    case Runtime::StrAppendBuf: return declare("alder_str_append_buf", ptr, {ptr, ptr});
    case Runtime::StrEq: return declare("alder_str_eq", i8, {ptr, ptr});
    case Runtime::StrCmp: return declare("alder_str_cmp", i64, {ptr, ptr});
    case Runtime::StrIndex: return declare("alder_str_index", ptr, {ptr, i64, ptr});
    case Runtime::StrOrd: return declare("alder_str_ord", i64, {ptr, ptr});
    case Runtime::StrChr: return declare("alder_str_chr", ptr, {i64, ptr});
    case Runtime::StrSubstr: return declare("alder_str_substr", ptr, {ptr, i64, i64});
    case Runtime::Input: return declare("alder_input", ptr, {ptr});
    case Runtime::ListNew: return declare("alder_list_new", ptr, {ptr, i64});
    case Runtime::ListGrow: return declare("alder_list_grow", voidTy, {ptr, i64});
    case Runtime::ListCopyRange: return declare("alder_list_copy_range", ptr, {ptr, i64, i64});
    case Runtime::ListConcat: return declare("alder_list_concat", ptr, {ptr, ptr});
    case Runtime::ListExtend: return declare("alder_list_extend", voidTy, {ptr, ptr, i64, i64});
    case Runtime::ListTruncate: return declare("alder_list_truncate", voidTy, {ptr, i64});
    case Runtime::BufInit: return declare("alder_buf_init", voidTy, {ptr});
    case Runtime::BufLit: return declare("alder_buf_lit", voidTy, {ptr, ptr, i64});
    case Runtime::BufI64: return declare("alder_buf_i64", voidTy, {ptr, i64});
    case Runtime::BufU64: return declare("alder_buf_u64", voidTy, {ptr, i64});
    case Runtime::BufF64: return declare("alder_buf_f64", voidTy, {ptr, builder_.getDoubleTy()});
    case Runtime::BufF32: return declare("alder_buf_f32", voidTy, {ptr, builder_.getFloatTy()});
    case Runtime::BufBool: return declare("alder_buf_bool", voidTy, {ptr, i8});
    case Runtime::BufStr: return declare("alder_buf_str", voidTy, {ptr, ptr});
    case Runtime::BufStrRepr: return declare("alder_buf_str_repr", voidTy, {ptr, ptr});
    case Runtime::BufPrintLine: return declare("alder_buf_print_line", voidTy, {ptr});
    case Runtime::BufToString: return declare("alder_buf_to_string", ptr, {ptr});
    case Runtime::RetainSlow: return declare("alder_retain_slow", voidTy, {ptr});
    case Runtime::ReleaseSlow: return declare("alder_release_slow", voidTy, {ptr});
    case Runtime::Free: return declare("alder_free", voidTy, {ptr});
    case Runtime::DeepCopy: return declare("alder_deep_copy", ptr, {ptr});
    case Runtime::TakeOrCopy: return declare("alder_take_or_copy", ptr, {ptr});
    case Runtime::Freeze: return declare("alder_freeze", ptr, {ptr});
    case Runtime::RcStats: return declare("alder_rc_stats", voidTy, {});
    case Runtime::StrContains: return declare("alder_str_contains", i8, {ptr, ptr});
    case Runtime::MapNew: return declare("alder_map_new", ptr, {ptr});
    // With the map's type info last: a constant, so the inlined lookup is specialised to it.
    case Runtime::MapGet: return declare("alder_map_get_t", ptr, {ptr, ptr, ptr, ptr});
    case Runtime::MapFind: return declare("alder_map_find_t", ptr, {ptr, ptr, ptr});
    case Runtime::MapContains: return declare("alder_map_contains_t", i8, {ptr, ptr, ptr});
    case Runtime::MapSet: return declare("alder_map_set_t", voidTy, {ptr, ptr, ptr, ptr});
    case Runtime::MapDelete: return declare("alder_map_delete", i8, {ptr, ptr, ptr});
    case Runtime::MapPop: return declare("alder_map_pop", voidTy, {ptr, ptr, ptr, ptr});
    case Runtime::MapKeys: return declare("alder_map_keys", ptr, {ptr, ptr});
    case Runtime::MapValues: return declare("alder_map_values", ptr, {ptr, ptr});
    case Runtime::MapItems: return declare("alder_map_items", ptr, {ptr, ptr, i64});
    case Runtime::GcCollect: return declare("alder_gc_collect", i64, {});
    case Runtime::RegionEnter: return declare("alder_region_enter", voidTy, {});
    case Runtime::RegionExit: return declare("alder_region_exit", voidTy, {});
    case Runtime::RegionRescue: return declare("alder_region_rescue", ptr, {ptr});
    case Runtime::RawAlloc: return declare("alder_raw_alloc", ptr, {i64, i64, ptr});
    case Runtime::RawFree: return declare("alder_raw_free", voidTy, {ptr});
    case Runtime::RawAllocChecked: return declare("alder_raw_alloc_checked", ptr, {i64, i64, ptr});
    case Runtime::RawFreeChecked: return declare("alder_raw_free_checked", voidTy, {ptr, ptr});
    case Runtime::RawCheck: return declare("alder_raw_check", voidTy, {ptr, i64, ptr});
    case Runtime::SetUnion: return declare("alder_set_union", ptr, {ptr, ptr});
    case Runtime::SetIntersection: return declare("alder_set_intersection", ptr, {ptr, ptr});
    case Runtime::SetDifference: return declare("alder_set_difference", ptr, {ptr, ptr});
    case Runtime::MapFirst: return declare("alder_map_first", ptr, {ptr, ptr});
    case Runtime::MapLast: return declare("alder_map_last", ptr, {ptr, ptr});
    case Runtime::MapRange: return declare("alder_map_range", ptr, {ptr, ptr, ptr, ptr});
    case Runtime::MapIterInit: return declare("alder_map_iter_init", voidTy, {ptr, ptr});
    case Runtime::MapNext: return declare("alder_map_next", i8, {ptr, ptr, ptr, ptr, ptr});
    case Runtime::MapEq: return declare("alder_map_eq", i8, {ptr, ptr, ptr, ptr});
    case Runtime::BufMap: return declare("alder_buf_map", voidTy, {ptr, ptr, ptr, ptr});
    case Runtime::PerfNow: return declare("alder_perf_now", i64, {});
    case Runtime::PerfRecord: return declare("alder_perf_record", voidTy, {ptr, i64});
    case Runtime::ObjectNew: return declare("alder_object_new", ptr, {ptr});
    case Runtime::ObjectInitStack: return declare("alder_object_init_stack", voidTy, {ptr, ptr});
    case Runtime::ListInitStack: return declare("alder_list_init_stack", voidTy, {ptr, ptr, i64});
    case Runtime::BufObject: return declare("alder_buf_object", voidTy, {ptr, ptr});
    case Runtime::ParseInt:
        return declare("alder_parse_int", ptr, {ptr, builder_.getInt32Ty(), builder_.getInt32Ty(), ptr});
    case Runtime::ParseFloat: return declare("alder_parse_float", ptr, {ptr, ptr});
    case Runtime::ReportError: return declare("alder_report_error", voidTy, {ptr});
    case Runtime::SpawnBegin: return declare("alder_spawn_begin", ptr, {i64});
    case Runtime::SpawnEnv: return declare("alder_spawn_env", ptr, {ptr});
    case Runtime::SpawnCopyArg: return declare("alder_spawn_copy_arg", voidTy, {ptr, ptr});
    case Runtime::SpawnStart: return declare("alder_spawn_start", ptr, {ptr, ptr, ptr, i32});
    case Runtime::ThreadJoin: return declare("alder_thread_join", ptr, {ptr});
    case Runtime::ThreadError: return declare("alder_thread_error", ptr, {ptr});
    case Runtime::ThreadDone: return declare("alder_thread_done", i32, {ptr});
    case Runtime::GroupEnter: return declare("alder_group_enter", ptr, {});
    case Runtime::GroupExit: return declare("alder_group_exit", voidTy, {ptr});
    case Runtime::JoinProgram: return declare("alder_threads_join_program", voidTy, {});
    case Runtime::Share: return declare("alder_share", voidTy, {ptr});
    case Runtime::ShareInto: return declare("alder_share_into", voidTy, {ptr, ptr});
    case Runtime::Lock: return declare("alder_lock", voidTy, {ptr, i32});
    case Runtime::LockGlobals: return declare("alder_lock_globals", voidTy, {i32});
    case Runtime::LockBlock: return declare("alder_lock_block", voidTy, {ptr, i64, i32});
    case Runtime::ReadWait: return declare("alder_read_wait", i32, {ptr});
    case Runtime::Quiescent: return declare("alder_quiescent", builder_.getVoidTy(), {});
    case Runtime::LockReleaseTo: return declare("alder_lock_release_to", voidTy, {i64});
    case Runtime::ChannelNew: return declare("alder_channel_new", ptr, {ptr});
    case Runtime::ChannelSend: return declare("alder_channel_send", voidTy, {ptr, ptr, ptr});
    case Runtime::ChannelRecv: return declare("alder_channel_recv", i32, {ptr, ptr});
    case Runtime::ChannelClose: return declare("alder_channel_close", voidTy, {ptr});
    }
    llvm_unreachable("unknown runtime function");
}

} // namespace alder
