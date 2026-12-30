#include "codegen/IRGen.h"

#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ErrorHandling.h>
#include <llvm/Support/SaveAndRestore.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>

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
    case TypeKind::Void: return std::nullopt;
    case TypeKind::String: return Planned{"strings", "§7"};
    case TypeKind::List:
    case TypeKind::View: return Planned{"lists", "§7"};
    case TypeKind::None:
    case TypeKind::Optional: return Planned{"optionals", "§11"};
    case TypeKind::Class: return type->isStruct() ? Planned{"structs", "§13"} : Planned{"classes", "§10"};
    case TypeKind::Interface: return Planned{"interfaces", "§10"};
    case TypeKind::Thread:
    case TypeKind::Channel: return Planned{"threads", "§22"};
    case TypeKind::Ptr: return Planned{"raw pointers", "§18"};
    case TypeKind::TypeParam: return Planned{"generics", "§14"};
    case TypeKind::Range: return Planned{"`range(...)` outside a `for` loop", "§7"};
    case TypeKind::Error: return Planned{"this", "§6"};
    }
    return std::nullopt;
}

bool isBuiltin(const Symbol* sym, const char* name) {
    return sym && sym->kind == SymbolKind::BuiltinFunction && sym->name == name;
}

/// `range(...)` as a `for` iterable, or null.
CallExpr* rangeCall(Expr* iterable) {
    auto* call = dyn_cast<CallExpr>(iterable);
    auto* callee = call ? dyn_cast<NameExpr>(call->callee) : nullptr;
    return callee && isBuiltin(callee->symbol, "range") ? call : nullptr;
}

} // namespace

IRGen::IRGen(llvm::LLVMContext& context, DiagnosticEngine& diags, const SourceManager& sources, TypeChecker& checker)
    : context_(context), diags_(diags), sources_(sources), checker_(checker), builder_(context) {}

// ============================================================================
// Support check
// ============================================================================

bool IRGen::unsupported(SourceSpan at, const std::string& what, const char* section) {
    // One report per kind of feature: a program full of strings gets one error about strings.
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
            if (fn->name == "main") userMain = fn;
            ok &= supportedFunction(fn);
        } else if (auto* cls = dyn_cast<ClassDecl>(item)) {
            ok &= cls->isStruct ? unsupported(cls->nameSpan, "structs", "§13")
                                : unsupported(cls->nameSpan, "classes", "§10");
        } else if (auto* iface = dyn_cast<InterfaceDecl>(item)) {
            ok &= unsupported(iface->nameSpan, "interfaces", "§10");
        } else if (auto* decl = dyn_cast<VarDeclStmt>(item)) {
            if (decl->storage == Storage::Const) continue; // used through its value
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
    for (const Attribute& attr : fn->attributes) {
        if (attr.name == "perftime")
            ok &= unsupported(attr.span, "`@perftime`", "§9");
        else if (attr.name == "nogc")
            ok &= unsupported(attr.span, "`@nogc`", "§21");
        else if (attr.name == "pure")
            ok &= unsupported(attr.span, "`@pure`", "§16");
        // Performance hints (@inline, @cold, …) are accepted and have no effect until §23.
    }
    if (fn->isExtern) return unsupported(fn->nameSpan, "`extern fn`", "§18");
    if (fn->isUnsafe) return unsupported(fn->nameSpan, "`unsafe fn`", "§18");
    if (!fn->typeParams.empty()) return unsupported(fn->nameSpan, "generic functions", "§14");
    const Signature& sig = checker_.signature(fn);
    size_t i = 0;
    for (const Param& p : fn->params)
        if (!p.isSelf) ok &= supportedType(sig.params[i++], p.span);
    ok &= supportedType(sig.ret, fn->returnType ? fn->returnType->span : fn->nameSpan);
    return supportedBlock(fn->body) && ok;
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
        if (d->storage == Storage::Const) return true;
        return supportedType(d->symbol->type, d->nameSpan) && supportedExpr(d->init);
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
        CallExpr* range = rangeCall(s->iterable);
        if (!range) {
            if (!supportedExpr(s->iterable)) return false;
            return unsupported(s->iterable->span, "this kind of `for` loop", "§7");
        }
        bool ok = true;
        for (CallArg& a : range->args) ok &= supportedExpr(a.value);
        for (ForBinding& b : s->bindings)
            if (b.isRef) ok &= unsupported(b.nameSpan, "`for ref`", "§13");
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
    case NodeKind::RaiseStmt: return unsupported(stmt->span, "errors (`raise`, `try`)", "§12");
    case NodeKind::TryStmt: return unsupported(stmt->span, "errors (`raise`, `try`)", "§12");
    case NodeKind::AssertStmt: {
        auto* s = cast<AssertStmt>(stmt);
        if (s->message && !isa<StringLiteralExpr>(s->message)) return unsupported(s->message->span, "strings", "§7");
        return supportedExpr(s->cond);
    }
    case NodeKind::WithStmt: {
        auto* s = cast<WithStmt>(stmt);
        Expr* first = s->items.empty() ? nullptr : s->items[0].value;
        auto* name = first ? dyn_cast<NameExpr>(first) : nullptr;
        if (name && name->name == "threads") return unsupported(stmt->span, "threads", "§22");
        if (auto* call = first ? dyn_cast<CallExpr>(first) : nullptr)
            if (auto* callee = dyn_cast<NameExpr>(call->callee); callee && isBuiltin(callee->symbol, "perftime"))
                return unsupported(stmt->span, "`with perftime(...)`", "§9");
        if (first && first->type && first->type->is(TypeKind::Ptr))
            return unsupported(stmt->span, "raw pointers", "§18");
        return unsupported(stmt->span, "locks (`with x:`)", "§22");
    }
    case NodeKind::RegionStmt: return unsupported(stmt->span, "`region:` blocks", "§20");
    case NodeKind::UnsafeStmt: return unsupported(stmt->span, "`unsafe:` blocks", "§18");
    case NodeKind::DeferStmt: return unsupported(stmt->span, "`defer`", "§18");
    case NodeKind::NamedType:
    case NodeKind::OptionalType:
    case NodeKind::IntLiteral:
    case NodeKind::FloatLiteral:
    case NodeKind::StringLiteral:
    case NodeKind::BoolLiteral:
    case NodeKind::NoneLiteral:
    case NodeKind::ListLiteral:
    case NodeKind::Name:
    case NodeKind::Unary:
    case NodeKind::Binary:
    case NodeKind::CompareChain:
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
    case NodeKind::BoolLiteral: return supportedType(expr->type, expr->span);
    case NodeKind::StringLiteral: return unsupported(expr->span, "strings", "§7");
    case NodeKind::NoneLiteral: return unsupported(expr->span, "optionals", "§11");
    case NodeKind::ListLiteral: return unsupported(expr->span, "lists", "§7");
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
    case NodeKind::Call: return supportedCall(cast<CallExpr>(expr));
    case NodeKind::Index:
    case NodeKind::Slice: {
        Expr* base = isa<IndexExpr>(expr) ? cast<IndexExpr>(expr)->base : cast<SliceExpr>(expr)->base;
        if (!supportedExpr(base)) return false;
        return unsupported(expr->span, "indexing", "§7");
    }
    case NodeKind::Member: {
        auto* m = cast<MemberExpr>(expr);
        if (m->staticMember) return unsupported(expr->span, "classes", "§10");
        if (!supportedExpr(m->base)) return false;
        return unsupported(expr->span, "fields", "§10");
    }
    case NodeKind::Try: return unsupported(expr->span, "errors (`raise`, `try`)", "§12");
    case NodeKind::Copy: return unsupported(expr->span, "`copy(...)`", "§7");
    case NodeKind::Spawn: return unsupported(expr->span, "threads", "§22");
    case NodeKind::Sized:
    case NodeKind::ErrorExpr: return false; // the type checker reported it
    case NodeKind::NamedType:
    case NodeKind::OptionalType:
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
    case NodeKind::FuncDecl:
    case NodeKind::ClassDecl:
    case NodeKind::InterfaceDecl:
    case NodeKind::FieldDecl:
    case NodeKind::Module: break;
    }
    llvm_unreachable("not an expression");
}

bool IRGen::supportedCall(CallExpr* call) {
    bool ok = true;
    auto args = [&](bool allowStringLiterals) {
        for (CallArg& a : call->args)
            if (!(allowStringLiterals && isa<StringLiteralExpr>(a.value))) ok &= supportedExpr(a.value);
        return ok;
    };
    if (isa<SizedExpr>(call->callee)) return args(false) && supportedType(call->type, call->span); // int{32}(x)
    if (auto* member = dyn_cast<MemberExpr>(call->callee)) {
        // `s.upper()` on a string is about strings; `p.move()` on a class is about methods.
        if (!member->staticMember && !supportedExpr(member->base)) return false;
        return unsupported(call->callee->span, "methods", "§10");
    }
    if (auto* index = dyn_cast<IndexExpr>(call->callee)) {
        auto* name = dyn_cast<NameExpr>(index->base);
        if (name && isBuiltin(name->symbol, "alloc")) return unsupported(call->span, "raw pointers", "§18");
        if (name && name->name == "channel") return unsupported(call->span, "threads", "§22");
        return unsupported(call->span, "lists", "§7");
    }
    auto* callee = cast<NameExpr>(call->callee);
    Symbol* sym = callee->symbol;
    switch (sym->kind) {
    case SymbolKind::Function:
        for (CallArg& a : call->args)
            if (a.isRef && !isa<NameExpr>(a.value))
                ok &= unsupported(a.value->span, "passing a field or element as `ref`", "§13");
        return args(false);
    case SymbolKind::Class: return unsupported(call->span, "classes", "§10");
    case SymbolKind::Struct: return unsupported(call->span, "structs", "§13");
    case SymbolKind::BuiltinType: return args(false) && supportedType(call->type, call->span);
    case SymbolKind::BuiltinValue: return unsupported(call->span, "classes", "§10"); // super()
    case SymbolKind::BuiltinFunction: break;
    default: return false; // reported by the type checker
    }
    const std::string& n = sym->name;
    if (n == "print") return args(/*allowStringLiterals=*/true);
    if (n == "panic") {
        if (!call->args.empty() && !isa<StringLiteralExpr>(call->args[0].value))
            return unsupported(call->args[0].value->span, "strings", "§7");
        return true;
    }
    if (n == "abs" || n == "min" || n == "max" || n == "pow" || n == "sqrt" || n == "floor" || n == "ceil")
        return args(false) && supportedType(call->type, call->span);
    if (n == "gc_collect") return true;
    if (n == "alloc" || n == "free") return unsupported(call->span, "raw pointers", "§18");
    if (n == "perftime") return unsupported(call->span, "`with perftime(...)`", "§9");
    if (n == "range" || n == "enumerate") return false;       // reported by the type checker outside `for`
    return unsupported(call->span, "`" + n + "(...)`", "§7"); // len, append, pop, str, input
}

// ============================================================================
// Module and declarations
// ============================================================================

std::unique_ptr<llvm::Module> IRGen::generate(ModuleNode* module, std::unique_ptr<llvm::Module> into) {
    if (!checkSupported(module)) return nullptr;

    module_ = std::move(into);
    FuncDecl* userMain = nullptr;
    for (Node* item : module->items) {
        if (auto* fn = dyn_cast<FuncDecl>(item)) {
            declareFunction(fn);
            if (fn->name == "main") userMain = fn;
        } else if (auto* decl = dyn_cast<VarDeclStmt>(item); decl && decl->storage != Storage::Const) {
            declareGlobal(decl->symbol);
        } else if (auto* assign = dyn_cast<AssignStmt>(item)) {
            declareGlobal(assign->declared);
        }
    }
    emitGlobalInitializer(module);
    for (Node* item : module->items)
        if (auto* fn = dyn_cast<FuncDecl>(item)) emitFunction(fn);
    emitEntryPoint(userMain);
    return std::move(module_);
}

llvm::Type* IRGen::lower(const Type* type) {
    switch (type->kind) {
    case TypeKind::Int: return builder_.getIntNTy(type->bits);
    case TypeKind::Float: return type->bits == 32 ? builder_.getFloatTy() : builder_.getDoubleTy();
    case TypeKind::Bool: return builder_.getInt1Ty();
    case TypeKind::Void: return builder_.getVoidTy();
    default: llvm_unreachable("type rejected by checkSupported");
    }
}

void IRGen::declareFunction(FuncDecl* fn) {
    const Signature& sig = checker_.signature(fn);
    std::vector<llvm::Type*> params;
    for (size_t i = 0; i < sig.params.size(); ++i)
        params.push_back(sig.modes[i] == ParamMode::Ref ? builder_.getPtrTy() : lower(sig.params[i]));
    auto* type = llvm::FunctionType::get(lower(sig.ret), params, /*isVarArg=*/false);
    // Internal linkage: only the C `main` wrapper is visible outside the module, and the
    // `alder.` prefix keeps user names from clashing with the runtime and libc.
    auto* f = llvm::Function::Create(type, llvm::Function::InternalLinkage, "alder." + fn->name, module_.get());
    for (size_t i = 0; i < sig.names.size(); ++i) f->getArg(i)->setName(sig.names[i]);
    functions_[fn] = f;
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
    if (globals.empty()) return;

    globalInit_ = llvm::Function::Create(llvm::FunctionType::get(builder_.getVoidTy(), false),
                                         llvm::Function::InternalLinkage, "alder.init_globals", module_.get());
    FunctionState state{globalInit_, "the global variables"};
    llvm::SaveAndRestore current(fn_, &state);
    builder_.SetInsertPoint(llvm::BasicBlock::Create(context_, "entry", globalInit_));
    // In file order: a global's initializer may only use globals above it.
    for (auto [sym, init] : globals) builder_.CreateStore(emitExpr(init), slotFor(sym));
    builder_.CreateRetVoid();
}

void IRGen::emitFunction(FuncDecl* fn) {
    llvm::Function* f = functions_.at(fn);
    FunctionState state{f, fn->name};
    llvm::SaveAndRestore current(fn_, &state);

    builder_.SetInsertPoint(llvm::BasicBlock::Create(context_, "entry", f));

    const Signature& sig = checker_.signature(fn);
    size_t i = 0;
    for (const Param& p : fn->params) {
        llvm::Argument* arg = f->getArg(i);
        if (sig.modes[i] == ParamMode::Ref) {
            slots_[p.symbol] = arg; // already the address of the caller's variable
        } else {
            llvm::AllocaInst* slot = createSlot(arg->getType(), p.name + ".addr");
            builder_.CreateStore(arg, slot);
            slots_[p.symbol] = slot;
        }
        ++i;
    }

    emitBlock(fn->body);
    if (blockOpen()) {
        // The type checker made sure non-void functions return on every path.
        if (sig.ret->is(TypeKind::Void))
            builder_.CreateRetVoid();
        else
            builder_.CreateUnreachable();
    }
    llvm::EliminateUnreachableBlocks(*f);
}

void IRGen::emitEntryPoint(FuncDecl* userMain) {
    // The C entry point: initialise globals, run the program's `main`, return its exit code.
    auto* f = llvm::Function::Create(llvm::FunctionType::get(builder_.getInt32Ty(), false),
                                     llvm::Function::ExternalLinkage, "main", module_.get());
    builder_.SetInsertPoint(llvm::BasicBlock::Create(context_, "entry", f));
    if (globalInit_) builder_.CreateCall(globalInit_);
    llvm::Value* result = builder_.CreateCall(functions_.at(userMain));
    const Type* ret = checker_.signature(userMain).ret;
    if (ret->isInteger())
        builder_.CreateRet(builder_.CreateIntCast(result, builder_.getInt32Ty(), ret->isSigned, "exit_code"));
    else
        builder_.CreateRet(builder_.getInt32(0));
}

// ============================================================================
// Statements
// ============================================================================

void IRGen::emitBlock(BlockStmt* block) {
    if (!block) return;
    for (Stmt* s : block->stmts) {
        ensureInsertPoint();
        emitStmt(s);
    }
}

void IRGen::emitStmt(Stmt* stmt) {
    switch (stmt->kind()) {
    case NodeKind::Block: return emitBlock(cast<BlockStmt>(stmt));
    case NodeKind::ExprStmt: emitExpr(cast<ExprStmt>(stmt)->expr); return;
    case NodeKind::AssignStmt: return emitAssign(cast<AssignStmt>(stmt));
    case NodeKind::VarDeclStmt: {
        auto* d = cast<VarDeclStmt>(stmt);
        if (d->storage == Storage::Const) return; // uses become constants
        builder_.CreateStore(emitExpr(d->init), slotFor(d->symbol));
        return;
    }
    case NodeKind::IfStmt: return emitIf(cast<IfStmt>(stmt));
    case NodeKind::WhileStmt: return emitWhile(cast<WhileStmt>(stmt));
    case NodeKind::ForStmt: {
        auto* s = cast<ForStmt>(stmt);
        return emitForRange(s, rangeCall(s->iterable));
    }
    case NodeKind::ReturnStmt: return emitReturn(cast<ReturnStmt>(stmt));
    case NodeKind::BreakStmt: builder_.CreateBr(fn_->loop->breakTo); return;
    case NodeKind::ContinueStmt: builder_.CreateBr(fn_->loop->continueTo); return;
    case NodeKind::PassStmt: return;
    case NodeKind::MatchStmt: return emitMatch(cast<MatchStmt>(stmt));
    case NodeKind::AssertStmt: return emitAssert(cast<AssertStmt>(stmt));
    default: llvm_unreachable("statement rejected by checkSupported");
    }
}

void IRGen::emitAssign(AssignStmt* assign) {
    auto* name = cast<NameExpr>(assign->target);
    Symbol* sym = assign->declares ? assign->declared : name->symbol;
    llvm::Value* slot = slotFor(sym);
    if (!assign->op) {
        builder_.CreateStore(emitExpr(assign->value), slot);
        return;
    }
    // `x op= v`: the target is a variable, so reading it twice is evaluating it once.
    llvm::Value* current = builder_.CreateLoad(lower(sym->type), slot, sym->name);
    llvm::Value* rhs = emitExpr(assign->value);
    builder_.CreateStore(emitArithmetic(*assign->op, current, rhs, sym->type, assign->span), slot);
}

void IRGen::emitIf(IfStmt* stmt) {
    llvm::BasicBlock* end = newBlock("if.end");
    for (size_t i = 0; i < stmt->branches.size(); ++i) {
        CondBlock& branch = stmt->branches[i];
        bool last = i + 1 == stmt->branches.size();
        llvm::BasicBlock* then = newBlock("if.then");
        llvm::BasicBlock* next = last ? (stmt->elseBody ? newBlock("if.else") : end) : newBlock("if.elif");
        builder_.CreateCondBr(emitExpr(branch.cond), then, next);
        enter(then);
        emitBlock(branch.body);
        if (blockOpen()) builder_.CreateBr(end);
        if (next != end) enter(next);
    }
    if (stmt->elseBody) {
        emitBlock(stmt->elseBody);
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
    builder_.CreateCondBr(emitExpr(stmt->cond), body, end);
    enter(body);
    {
        LoopTargets targets{end, cond};
        llvm::SaveAndRestore inLoop(fn_->loop, &targets);
        emitBlock(stmt->body);
    }
    if (blockOpen()) builder_.CreateBr(cond);
    enter(end);
}

void IRGen::emitForRange(ForStmt* stmt, CallExpr* range) {
    // range(stop), range(start, stop) or range(start, stop, step), each evaluated once.
    llvm::Type* i64 = builder_.getInt64Ty();
    size_t n = range->args.size();
    llvm::Value* start = n >= 2 ? emitExpr(range->args[0].value) : llvm::ConstantInt::get(i64, 0);
    llvm::Value* stop = emitExpr(range->args[n >= 2 ? 1 : 0].value);
    llvm::Value* step = n == 3 ? emitExpr(range->args[2].value) : llvm::ConstantInt::get(i64, 1);

    auto* constStep = dyn_cast<llvm::ConstantInt>(step);
    if (!constStep || constStep->isZero()) {
        llvm::BasicBlock* bad = newBlock("range.zero_step");
        llvm::BasicBlock* ok = newBlock("range.ok");
        builder_.CreateCondBr(builder_.CreateICmpEQ(step, llvm::ConstantInt::get(i64, 0)), bad, ok);
        enter(bad);
        emitPanic("range() step can't be zero", range->args[2].value->span);
        enter(ok);
    }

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
        LoopTargets targets{end, inc};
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

void IRGen::emitMatch(MatchStmt* stmt) {
    llvm::Value* subject = emitExpr(stmt->subject);
    const Type* type = stmt->subject->type;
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
            value = emitExpr(lit->value);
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

void IRGen::emitReturn(ReturnStmt* stmt) {
    if (stmt->value)
        builder_.CreateRet(emitExpr(stmt->value));
    else
        builder_.CreateRetVoid();
}

void IRGen::emitAssert(AssertStmt* stmt) {
    llvm::BasicBlock* fail = newBlock("assert.fail");
    llvm::BasicBlock* ok = newBlock("assert.ok");
    builder_.CreateCondBr(emitExpr(stmt->cond), ok, fail);
    enter(fail);
    std::string message = "assertion failed";
    if (auto* text = dyn_cast_or_null<StringLiteralExpr>(stmt->message)) message += ": " + text->value;
    emitPanic(message, stmt->span);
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
    if (it != slots_.end()) return it->second;
    // A local seen for the first time (its declaration, a loop variable or a case binding).
    return slots_[sym] = createSlot(lower(sym->type), sym->name);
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

llvm::Constant* IRGen::stringConstant(const std::string& text) {
    auto it = strings_.find(text);
    if (it != strings_.end()) return it->second;
    llvm::GlobalVariable* g = builder_.CreateGlobalString(text, ".str", 0, module_.get());
    g->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    return strings_[text] = g;
}

llvm::FunctionCallee IRGen::runtime(Runtime fn) {
    llvm::Type* ptr = builder_.getPtrTy();
    llvm::Type* i32 = builder_.getInt32Ty();
    llvm::Type* i64 = builder_.getInt64Ty();
    llvm::Type* voidTy = builder_.getVoidTy();
    auto declare = [&](const char* name, llvm::Type* ret, std::vector<llvm::Type*> params) {
        return module_->getOrInsertFunction(name, llvm::FunctionType::get(ret, params, /*isVarArg=*/false));
    };
    switch (fn) {
    case Runtime::PrintI64: return declare("alder_print_i64", voidTy, {i64});
    case Runtime::PrintU64: return declare("alder_print_u64", voidTy, {i64});
    case Runtime::PrintF64: return declare("alder_print_f64", voidTy, {builder_.getDoubleTy()});
    case Runtime::PrintF32: return declare("alder_print_f32", voidTy, {builder_.getFloatTy()});
    case Runtime::PrintBool: return declare("alder_print_bool", voidTy, {builder_.getInt8Ty()});
    case Runtime::PrintStr: return declare("alder_print_str", voidTy, {ptr, i64});
    case Runtime::PrintEnd: return declare("alder_print_end", voidTy, {});
    case Runtime::Panic: {
        // (message, length, function, file, line); never returns, and rarely runs.
        llvm::FunctionCallee callee = declare("alder_panic", voidTy, {ptr, i64, ptr, ptr, i32});
        auto* f = cast<llvm::Function>(callee.getCallee());
        f->setDoesNotReturn();
        f->addFnAttr(llvm::Attribute::Cold);
        return callee;
    }
    case Runtime::PowI64:
        return declare("alder_pow_i64", i64, {i64, i64, ptr, ptr, i32}); // (base, exp, fn, file, line)
    }
    llvm_unreachable("unknown runtime function");
}

void IRGen::emitPanic(const std::string& message, SourceSpan at) {
    LineColumn lc = sources_.lineColumn(at.file, at.begin);
    builder_.CreateCall(runtime(Runtime::Panic),
                        {stringConstant(message), builder_.getInt64(message.size()), stringConstant(fn_->name),
                         stringConstant(sources_.name(at.file)), builder_.getInt32(lc.line)});
    builder_.CreateUnreachable();
}

} // namespace alder
