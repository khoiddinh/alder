#include "sema/Resolver.h"

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/SaveAndRestore.h>

#include <algorithm>
#include <functional>

using llvm::cast;
using llvm::dyn_cast;
using llvm::isa;

namespace alder {

// ============================================================================
// Symbols
// ============================================================================

const char* symbolKindName(SymbolKind kind) {
    switch (kind) {
    case SymbolKind::Local: return "variable";
    case SymbolKind::Param: return "parameter";
    case SymbolKind::Global: return "global variable";
    case SymbolKind::Function: return "function";
    case SymbolKind::Class: return "class";
    case SymbolKind::Struct: return "struct";
    case SymbolKind::Interface: return "interface";
    case SymbolKind::TypeParam: return "type parameter";
    case SymbolKind::Field: return "field";
    case SymbolKind::Method: return "method";
    case SymbolKind::BuiltinFunction: return "builtin function";
    case SymbolKind::BuiltinType: return "builtin type";
    case SymbolKind::BuiltinValue: return "builtin";
    }
    return "symbol";
}

Symbol* Symbol::findMember(const std::string& memberName) const {
    for (const Symbol* type = this; type; type = type->base) {
        auto it = type->members.find(memberName);
        if (it != type->members.end()) return it->second;
    }
    return nullptr;
}

namespace {

std::string quoted(const std::string& name) { return "`" + name + "`"; }

/// First place each name is assigned or declared in a function body (in source order).
std::unordered_map<std::string, SourceSpan> firstAssignments(const Stmt* body) {
    std::unordered_map<std::string, SourceSpan> out;
    std::function<void(const Stmt*)> visit = [&](const Stmt* stmt) {
        if (!stmt) return;
        auto note = [&](const std::string& name, SourceSpan span) { out.try_emplace(name, span); };
        auto block = [&](const BlockStmt* b) {
            if (b)
                for (const Stmt* s : b->stmts) visit(s);
        };
        switch (stmt->kind()) {
        case NodeKind::Block: block(cast<BlockStmt>(stmt)); break;
        case NodeKind::AssignStmt:
            if (cast<AssignStmt>(stmt)->op) break; // `x += 1` never declares
            if (auto* name = dyn_cast<NameExpr>(cast<AssignStmt>(stmt)->target)) note(name->name, name->span);
            break;
        case NodeKind::VarDeclStmt: {
            auto* d = cast<VarDeclStmt>(stmt);
            note(d->name, d->nameSpan);
            break;
        }
        case NodeKind::UnpackStmt:
            for (const UnpackTarget& t : cast<UnpackStmt>(stmt)->targets)
                if (t.name != "_") note(t.name, t.nameSpan);
            break;
        case NodeKind::IfStmt: {
            auto* s = cast<IfStmt>(stmt);
            for (const CondBlock& b : s->branches) block(b.body);
            block(s->elseBody);
            break;
        }
        case NodeKind::WhileStmt: block(cast<WhileStmt>(stmt)->body); break;
        case NodeKind::ForStmt: block(cast<ForStmt>(stmt)->body); break;
        case NodeKind::MatchStmt:
            for (const MatchCase& c : cast<MatchStmt>(stmt)->cases) block(c.body);
            break;
        case NodeKind::TryStmt: {
            auto* s = cast<TryStmt>(stmt);
            block(s->body);
            for (const ExceptClause& c : s->excepts) block(c.body);
            block(s->finallyBody);
            break;
        }
        case NodeKind::WithStmt: block(cast<WithStmt>(stmt)->body); break;
        case NodeKind::RegionStmt: block(cast<RegionStmt>(stmt)->body); break;
        case NodeKind::UnsafeStmt: block(cast<UnsafeStmt>(stmt)->body); break;
        default: break;
        }
    };
    visit(body);
    return out;
}

} // namespace

// ============================================================================
// Setup, scopes and lookup
// ============================================================================

Resolver::Resolver(SymbolTable& symbols, DiagnosticEngine& diags, const SourceManager& sources)
    : symbols_(symbols), diags_(diags), sources_(sources) {
    pushScope(ScopeKind::Prelude);
    prelude_ = scopes_.back().get();
    declarePrelude();
    superSymbol_ = symbols_.make(SymbolKind::BuiltinValue, "super");
    superSymbol_->isBuiltin = true;
}

void Resolver::pushScope(ScopeKind kind, std::string label) {
    scopes_.push_back(std::make_unique<Scope>());
    scopes_.back()->kind = kind;
    scopes_.back()->label = std::move(label);
}

void Resolver::popScope() {
    Scope& scope = current();
    if (fn_ && (scope.kind == ScopeKind::Block || scope.kind == ScopeKind::Function)) {
        for (Symbol* sym : scope.order) {
            // Checked for "never read" when the function ends; the typo hint needs today's scopes.
            fn_->locals.push_back({sym, sym->read ? std::string() : suggest(sym->name, false, sym, true)});
            if (scope.kind == ScopeKind::Block) fn_->ended[sym->name] = {sym, scope.label};
        }
    }
    scopes_.pop_back();
}

Symbol* Resolver::lookup(const std::string& name) const {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        auto found = (*it)->names.find(name);
        if (found != (*it)->names.end()) return found->second;
    }
    return nullptr;
}

Symbol* Resolver::lookupInFunction(const std::string& name) const {
    if (!fn_) return nullptr;
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        auto found = (*it)->names.find(name);
        if (found != (*it)->names.end()) return found->second;
        if ((*it)->kind == ScopeKind::Function) break;
    }
    return nullptr;
}

void Resolver::insert(Symbol* sym) {
    current().names[sym->name] = sym;
    current().order.push_back(sym);
}

Symbol* Resolver::builtin(const std::string& name) const {
    auto it = prelude_->names.find(name);
    return it == prelude_->names.end() ? nullptr : it->second;
}

unsigned Resolver::line(SourceSpan span) const { return sources_.lineColumn(span.file, span.begin).line; }

// Temporary prelude (§19 replaces it with std written in Alder).
void Resolver::declarePrelude() {
    auto add = [&](SymbolKind kind, const char* name) {
        Symbol* sym = symbols_.make(kind, name);
        sym->isBuiltin = true;
        insert(sym);
        return sym;
    };
    for (const char* t :
         {"int", "uint", "float", "bool", "string", "void", "list", "view", "map", "set", "ptr", "thread", "channel"})
        add(SymbolKind::BuiltinType, t);
    for (const char* f : {"print", "input", "len", "range", "str", "abs", "min", "max", "pow", "sqrt", "floor", "ceil",
                          "enumerate", "panic", "gc_collect", "alloc", "free", "perftime"})
        add(SymbolKind::BuiltinFunction, f);
    add(SymbolKind::BuiltinValue, "threads");

    for (const char* i : {"Equatable", "Comparable", "Hashable", "Printable", "Number"}) add(SymbolKind::Interface, i);
}

// ============================================================================
// Module
// ============================================================================

void Resolver::resolve(ModuleNode* module) {
    ScopeGuard moduleScope(*this, ScopeKind::Module);
    collectTopLevel(module);

    std::vector<ClassDecl*> classes;
    for (Node* item : module->items) {
        if (auto* cls = dyn_cast<ClassDecl>(item)) {
            classes.push_back(cls);
            resolveClassHeader(cls);
        } else if (auto* iface = dyn_cast<InterfaceDecl>(item)) {
            ScopeGuard scope(*this, ScopeKind::TypeParams);
            declareTypeParams(iface->typeParams);
        }
    }
    checkInheritanceCycles(classes);

    // Globals initialise in file order.
    {
        llvm::SaveAndRestore inInit(inTopLevelInit_, true);
        for (Node* item : module->items)
            if (auto* stmt = dyn_cast<Stmt>(item)) resolveGlobal(stmt);
    }
    pendingGlobals_.clear();

    for (Node* item : module->items) {
        if (auto* fn = dyn_cast<FuncDecl>(item))
            resolveFunction(fn, nullptr);
        else if (auto* cls = dyn_cast<ClassDecl>(item))
            resolveClassBody(cls);
        else if (auto* iface = dyn_cast<InterfaceDecl>(item))
            resolveInterfaceBody(iface);
    }
}

void Resolver::declareTopLevel(Symbol* sym) {
    auto it = current().names.find(sym->name);
    if (it != current().names.end()) {
        Symbol* prev = it->second;
        diags_.error(sym->span, quoted(sym->name) + " is already declared")
            .note(prev->span,
                  "the " + std::string(symbolKindName(prev->kind)) + " " + quoted(sym->name) + " is declared here");
        return;
    }
    insert(sym);
}

void Resolver::collectTopLevel(ModuleNode* module) {
    for (Node* item : module->items) {
        if (auto* fn = dyn_cast<FuncDecl>(item)) {
            fn->symbol = symbols_.make(SymbolKind::Function, fn->name, fn->nameSpan, fn);
            declareTopLevel(fn->symbol);
        } else if (auto* cls = dyn_cast<ClassDecl>(item)) {
            cls->symbol =
                symbols_.make(cls->isStruct ? SymbolKind::Struct : SymbolKind::Class, cls->name, cls->nameSpan, cls);
            cls->symbol->isBuiltin = cls->builtin;
            declareTopLevel(cls->symbol);
            collectMembers(cls->symbol, cls);
        } else if (auto* iface = dyn_cast<InterfaceDecl>(item)) {
            iface->symbol = symbols_.make(SymbolKind::Interface, iface->name, iface->nameSpan, iface);
            declareTopLevel(iface->symbol);
            collectMembers(iface->symbol, iface);
        } else if (auto* decl = dyn_cast<VarDeclStmt>(item)) {
            decl->symbol = symbols_.make(SymbolKind::Global, decl->name, decl->nameSpan, decl);
            decl->symbol->storage = decl->storage;
            pendingGlobals_.insert(decl->symbol);
            declareTopLevel(decl->symbol);
        } else if (auto* assign = dyn_cast<AssignStmt>(item)) {
            auto* target = dyn_cast<NameExpr>(assign->target);
            if (!target || assign->op) {
                diags_.error(assign->span, "only declarations can appear at the top level of a file")
                    .help("put statements inside a function, such as `fn main() -> int:`");
                continue;
            }
            if (Symbol* prev = current().names.count(target->name) ? current().names[target->name] : nullptr) {
                diags_.error(target->span, quoted(target->name) + " is already declared")
                    .note(prev->span, "first declared here")
                    .help("the top level of a file can only declare things; change " + quoted(target->name) +
                          " inside a function");
                continue;
            }
            Symbol* sym = symbols_.make(SymbolKind::Global, target->name, target->span, assign);
            assign->declares = true;
            assign->declared = sym;
            target->symbol = sym;
            pendingGlobals_.insert(sym);
            insert(sym);
        }
    }
}

void Resolver::addMember(Symbol* type, Symbol* member) {
    member->owner = type;
    auto it = type->members.find(member->name);
    if (it != type->members.end()) {
        diags_
            .error(member->span, quoted(type->name) + " already has a " + symbolKindName(it->second->kind) + " named " +
                                     quoted(member->name))
            .note(it->second->span, "the first " + quoted(member->name) + " is here");
        return;
    }
    type->members[member->name] = member;
    type->memberOrder.push_back(member);
}

void Resolver::collectMembers(Symbol* type, ClassDecl* cls) {
    for (FieldDecl* f : cls->fields) {
        f->symbol = symbols_.make(SymbolKind::Field, f->name, f->nameSpan, f);
        f->symbol->isStatic = f->isStatic;
        addMember(type, f->symbol);
    }
    for (FuncDecl* m : cls->methods) {
        m->symbol = symbols_.make(SymbolKind::Method, m->name, m->nameSpan, m);
        m->symbol->isStatic = m->isStatic;
        addMember(type, m->symbol);
    }
}

void Resolver::collectMembers(Symbol* type, InterfaceDecl* iface) {
    for (FuncDecl* m : iface->methods) {
        m->symbol = symbols_.make(SymbolKind::Method, m->name, m->nameSpan, m);
        addMember(type, m->symbol);
    }
}

void Resolver::declareTypeParams(std::vector<TypeParam>& params) {
    for (TypeParam& tp : params) {
        if (current().names.count(tp.name)) {
            diags_.error(tp.span, "type parameter " + quoted(tp.name) + " is listed twice");
            continue;
        }
        tp.symbol = symbols_.make(SymbolKind::TypeParam, tp.name, tp.span);
        insert(tp.symbol);
    }
    for (TypeParam& tp : params)
        for (TypeExpr* c : tp.constraints) {
            resolveType(c);
            auto* named = dyn_cast<NamedTypeExpr>(c);
            if (named && named->symbol && named->symbol->kind != SymbolKind::Interface)
                diags_
                    .error(c->span, "a constraint must be an interface, but " + quoted(named->name) + " is a " +
                                        symbolKindName(named->symbol->kind))
                    .help("constraints say what a type can do, like `T: Comparable`");
        }
}

void Resolver::resolveClassHeader(ClassDecl* cls) {
    Symbol* sym = cls->symbol;
    ScopeGuard scope(*this, ScopeKind::TypeParams);
    declareTypeParams(cls->typeParams);
    llvm::SaveAndRestore owner(typeOwner_, sym);

    if (cls->base) {
        resolveType(cls->base);
        auto* named = dyn_cast<NamedTypeExpr>(cls->base);
        Symbol* base = named ? named->symbol : nullptr;
        if (base) {
            if (base == sym) {
                diags_.error(cls->base->span, "class " + quoted(cls->name) + " can't inherit from itself");
            } else if (base->kind == SymbolKind::Interface) {
                diags_.error(cls->base->span, quoted(base->name) + " is an interface, not a base class")
                    .help("list interfaces in `{...}`: `class " + cls->name + "{" + base->name + "}:`");
            } else if (base->kind == SymbolKind::Struct) {
                diags_.error(cls->base->span,
                             "classes can't inherit from structs, and " + quoted(base->name) + " is a struct");
            } else if (base->kind != SymbolKind::Class) {
                diags_.error(cls->base->span, "a base class must be a class, but " + quoted(base->name) + " is a " +
                                                  symbolKindName(base->kind));
            } else if (!cls->isStruct) {
                sym->base = base;
            }
        }
    }
    for (TypeExpr* iface : cls->interfaces) {
        resolveType(iface);
        auto* named = dyn_cast<NamedTypeExpr>(iface);
        Symbol* target = named ? named->symbol : nullptr;
        if (!target) continue;
        if (target->kind == SymbolKind::Interface) {
            sym->interfaces.push_back(target);
        } else if (target->kind == SymbolKind::Class && !cls->isStruct) {
            diags_.error(iface->span, quoted(target->name) + " is a class, not an interface")
                .help("put a base class in `(...)`: `class " + cls->name + "(" + target->name + "):`");
        } else {
            diags_.error(iface->span, "only interfaces can go in `{...}`, but " + quoted(target->name) + " is a " +
                                          symbolKindName(target->kind));
        }
    }
}

void Resolver::checkInheritanceCycles(const std::vector<ClassDecl*>& classes) {
    for (ClassDecl* cls : classes) {
        Symbol* start = cls->symbol;
        std::vector<Symbol*> chain{start};
        for (Symbol* s = start->base; s; s = s->base) {
            if (s == start) {
                std::string path;
                for (Symbol* c : chain) path += c->name + " → ";
                diags_.error(cls->base->span, "inheritance cycle: " + path + start->name);
                start->base = nullptr; // break the cycle so later lookups terminate
                break;
            }
            if (std::find(chain.begin(), chain.end(), s) != chain.end()) break; // a cycle not involving `start`
            chain.push_back(s);
        }
    }
}

void Resolver::resolveGlobal(Stmt* stmt) {
    if (auto* decl = dyn_cast<VarDeclStmt>(stmt)) {
        resolveVarDecl(decl, /*topLevel=*/true);
    } else if (auto* assign = dyn_cast<AssignStmt>(stmt)) {
        if (!assign->declares) return; // already reported
        resolveExpr(assign->value);
        pendingGlobals_.erase(assign->declared);
    }
}

void Resolver::resolveClassBody(ClassDecl* cls) {
    ScopeGuard scope(*this, ScopeKind::TypeParams);
    for (TypeParam& tp : cls->typeParams)
        if (tp.symbol) insert(tp.symbol);
    llvm::SaveAndRestore owner(typeOwner_, cls->symbol);
    for (FieldDecl* f : cls->fields) {
        resolveType(f->type);
        if (f->init) resolveExpr(f->init);
    }
    for (FuncDecl* m : cls->methods) resolveFunction(m, cls->symbol);
}

void Resolver::resolveInterfaceBody(InterfaceDecl* iface) {
    ScopeGuard scope(*this, ScopeKind::TypeParams);
    for (TypeParam& tp : iface->typeParams)
        if (tp.symbol) insert(tp.symbol);
    llvm::SaveAndRestore owner(typeOwner_, iface->symbol);
    for (FuncDecl* m : iface->methods) resolveFunction(m, iface->symbol);
}

void Resolver::resolveFunction(FuncDecl* fn, Symbol* ownerType) {
    ScopeGuard typeParamScope(*this, ScopeKind::TypeParams);
    declareTypeParams(fn->typeParams);

    FunctionContext context;
    context.fn = fn;
    context.ownerType = ownerType;
    llvm::SaveAndRestore current(fn_, &context);
    resolveFunctionBody(fn, ownerType);
    warnUnused(); // after the function scope has closed, so every local is recorded
}

void Resolver::resolveFunctionBody(FuncDecl* fn, Symbol* ownerType) {
    ScopeGuard functionScope(*this, ScopeKind::Function);

    // `self` rules.
    bool isMethod = ownerType != nullptr;
    for (size_t i = 0; i < fn->params.size(); ++i) {
        Param& p = fn->params[i];
        if (!p.isSelf) continue;
        if (!isMethod)
            diags_.error(p.span, "`self` is only allowed in methods")
                .help("functions outside a class take every argument explicitly, like `p: Point`");
        else if (fn->isStatic)
            diags_.error(p.span, "static methods don't take `self`")
                .help("remove `static` if this method works on an instance");
        else if (i != 0)
            diags_.error(p.span, "`self` must be the first parameter");
    }
    if (isMethod && !fn->isStatic && (fn->params.empty() || !fn->params[0].isSelf))
        diags_.error(fn->nameSpan, "method " + quoted(fn->name) + " needs `self` as its first parameter")
            .help("add `self`, or write `static fn " + fn->name + "` if it doesn't use an instance");

    for (Param& p : fn->params) {
        if (p.type) resolveType(p.type);
        if (current().names.count(p.name)) {
            diags_.error(p.span, "parameter " + quoted(p.name) + " is listed twice");
            continue;
        }
        p.symbol = symbols_.make(SymbolKind::Param, p.name, p.span);
        p.symbol->paramMode = p.mode;
        if (p.isSelf) p.symbol->owner = ownerType;
        insert(p.symbol);
    }
    if (fn->returnType) resolveType(fn->returnType);
    for (TypeExpr* r : fn->raises) resolveType(r);

    if (fn->body) {
        fn_->assignedLater = firstAssignments(fn->body);
        resolveBlock(fn->body, "the function body");
    }
}

// ============================================================================
// Statements
// ============================================================================

Symbol* Resolver::declareLocal(SymbolKind kind, const std::string& name, SourceSpan span, Node* decl,
                               const char* what) {
    Symbol* sym = symbols_.make(kind, name, span, decl);
    if (name == "_") return sym; // `_` is a throwaway name: never visible, never warned about

    if (Symbol* prev = lookupInFunction(name)) {
        diags_.error(span, quoted(name) + " already exists in this function")
            .note(prev->span,
                  "the " + std::string(symbolKindName(prev->kind)) + " " + quoted(name) + " is declared here")
            .help(std::string("pick a different name for this ") + what);
        return sym;
    }
    if (Symbol* outer = lookup(name)) {
        if (outer->kind == SymbolKind::BuiltinFunction) {
            diags_.warning(span, "this " + std::string(what) + " hides the builtin function " + quoted(name))
                .note("`" + name + "(...)` can't be called in this scope");
        } else if (!outer->isVariable()) {
            diags_.error(span, quoted(name) + " is already a " + symbolKindName(outer->kind))
                .help(std::string("pick a different name for this ") + what);
            return sym;
        }
    }
    insert(sym);
    return sym;
}

void Resolver::resolveBlock(BlockStmt* block, const std::string& label, const std::function<void()>& predeclare) {
    ScopeGuard scope(*this, ScopeKind::Block, label);
    if (predeclare) predeclare();
    if (block)
        for (Stmt* s : block->stmts) resolveStmt(s);
}

void Resolver::resolveStmt(Stmt* stmt) {
    switch (stmt->kind()) {
    case NodeKind::Block: resolveBlock(cast<BlockStmt>(stmt), "the block"); return;
    case NodeKind::ExprStmt: resolveExpr(cast<ExprStmt>(stmt)->expr); return;
    case NodeKind::AssignStmt: resolveAssign(cast<AssignStmt>(stmt)); return;
    case NodeKind::VarDeclStmt: resolveVarDecl(cast<VarDeclStmt>(stmt), false); return;
    case NodeKind::UnpackStmt: resolveUnpack(cast<UnpackStmt>(stmt)); return;
    case NodeKind::IfStmt: {
        auto* s = cast<IfStmt>(stmt);
        for (size_t i = 0; i < s->branches.size(); ++i) {
            resolveExpr(s->branches[i].cond);
            resolveBlock(s->branches[i].body, i == 0 ? "the `if` block" : "the `elif` block");
        }
        if (s->elseBody) resolveBlock(s->elseBody, "the `else` block");
        return;
    }
    case NodeKind::WhileStmt: {
        auto* s = cast<WhileStmt>(stmt);
        resolveExpr(s->cond);
        llvm::SaveAndRestore inLoop(fn_->loopDepth, fn_->loopDepth + 1);
        resolveBlock(s->body, "the `while` loop");
        return;
    }
    case NodeKind::ForStmt: {
        auto* s = cast<ForStmt>(stmt);
        resolveExpr(s->iterable);
        llvm::SaveAndRestore inLoop(fn_->loopDepth, fn_->loopDepth + 1);
        resolveBlock(s->body, "the `for` loop", [&] {
            for (ForBinding& b : s->bindings) {
                if (b.type) resolveType(b.type);
                b.symbol = declareLocal(SymbolKind::Local, b.name, b.nameSpan, s, "loop variable");
                if (b.isRef) b.symbol->paramMode = ParamMode::Ref;
            }
        });
        return;
    }
    case NodeKind::ReturnStmt:
        if (Expr* v = cast<ReturnStmt>(stmt)->value) resolveExpr(v);
        return;
    case NodeKind::BreakStmt:
    case NodeKind::ContinueStmt:
        if (fn_->loopDepth == 0)
            diags_.error(stmt->span, std::string(isa<BreakStmt>(stmt) ? "`break`" : "`continue`") +
                                         " can only be used inside a loop");
        return;
    case NodeKind::PassStmt: return;
    case NodeKind::MatchStmt: {
        auto* s = cast<MatchStmt>(stmt);
        resolveExpr(s->subject);
        for (MatchCase& c : s->cases) resolveBlock(c.body, "the `case` block", [&] { resolvePattern(c.pattern); });
        return;
    }
    case NodeKind::RaiseStmt: resolveExpr(cast<RaiseStmt>(stmt)->value); return;
    case NodeKind::TryStmt: {
        auto* s = cast<TryStmt>(stmt);
        resolveBlock(s->body, "the `try` block");
        for (ExceptClause& c : s->excepts) {
            for (TypeExpr* t : c.types) resolveType(t);
            resolveBlock(c.body, "the `except` block", [&] {
                if (!c.binding.empty())
                    c.symbol = declareLocal(SymbolKind::Local, c.binding, c.bindingSpan, s, "error variable");
            });
        }
        if (s->finallyBody) resolveBlock(s->finallyBody, "the `finally` block");
        return;
    }
    case NodeKind::AssertStmt: {
        auto* s = cast<AssertStmt>(stmt);
        resolveExpr(s->cond);
        if (s->message) resolveExpr(s->message);
        return;
    }
    case NodeKind::WithStmt: {
        auto* s = cast<WithStmt>(stmt);
        for (WithItem& item : s->items) resolveExpr(item.value);
        resolveBlock(s->body, "the `with` block", [&] {
            for (WithItem& item : s->items)
                if (!item.binding.empty())
                    item.symbol = declareLocal(SymbolKind::Local, item.binding, item.bindingSpan, s, "variable");
        });
        return;
    }
    case NodeKind::RegionStmt: resolveBlock(cast<RegionStmt>(stmt)->body, "the `region` block"); return;
    case NodeKind::UnsafeStmt: resolveBlock(cast<UnsafeStmt>(stmt)->body, "the `unsafe` block"); return;
    case NodeKind::DeferStmt: {
        Stmt* body = cast<DeferStmt>(stmt)->body;
        resolveStmt(body);
        auto* assign = dyn_cast<AssignStmt>(body);
        auto* unpack = dyn_cast<UnpackStmt>(body);
        bool declares = unpack && std::any_of(unpack->targets.begin(), unpack->targets.end(),
                                              [](const UnpackTarget& t) { return t.declares; });
        if (isa<VarDeclStmt>(body) || (assign && assign->declares) || declares)
            diags_.error(body->span, "`defer` can't declare a variable")
                .note("the deferred statement runs when the function exits, after every other use");
        return;
    }
    default: return;
    }
}

std::optional<std::string> Resolver::notAssignableReason(const Symbol* sym, const char* action) const {
    std::string name = quoted(sym->name);
    if (sym->kind == SymbolKind::Param && sym->name == "self" && sym->owner)
        return "`self` can't be " + std::string(action);
    if (sym->storage == Storage::Const) return name + " is a constant and can't be " + action;
    if (sym->storage == Storage::Final) return name + " is final and can't be " + action;
    if (sym->kind == SymbolKind::Param && sym->paramMode == ParamMode::Final)
        return name + " is a `final` parameter and can't be " + action;
    if (!sym->isVariable()) return name + " is a " + symbolKindName(sym->kind) + " and can't be " + action;
    return std::nullopt;
}

void Resolver::resolveAssign(AssignStmt* assign) {
    resolveExpr(assign->value); // the value is evaluated first: `x = x + 1` needs an existing x

    if (assign->op) {
        // `x += v` reads and writes an existing target; it never declares.
        std::string op = std::string(binaryOpSpelling(*assign->op)) + "=";
        auto* name = dyn_cast<NameExpr>(assign->target);
        if (!name && !isa<MemberExpr>(assign->target) && !isa<IndexExpr>(assign->target)) {
            resolveExpr(assign->target);
            diags_.error(assign->target->span, "can't assign to this expression")
                .help("the left side of `" + op + "` must be a name, a field (`a.b`) or an element (`a[i]`)");
            return;
        }
        if (name && !lookup(name->name) && name->name != "_") {
            diags_.error(name->span, quoted(name->name) + " is not defined")
                .help("`" + op + "` changes an existing variable; declare it first, like `" + name->name + " = 0`");
            return;
        }
        // Whether the target may change depends on its type (`xs += ys` modifies a list but
        // reassigns an int), so the type checker checks that.
        resolveExpr(assign->target);
        return;
    }

    auto* target = dyn_cast<NameExpr>(assign->target);
    if (!target) {
        if (isa<MemberExpr>(assign->target) || isa<IndexExpr>(assign->target)) {
            resolveExpr(assign->target);
        } else {
            resolveExpr(assign->target);
            diags_.error(assign->target->span, "can't assign to this expression")
                .help("the left side of `=` must be a name, a field (`a.b`) or an element (`a[i]`)");
        }
        return;
    }

    Symbol* sym = target->name == "_" ? nullptr : lookup(target->name);
    if (sym && sym->kind == SymbolKind::BuiltinFunction) sym = nullptr; // `max = 0` makes a new local
    if (sym) {
        target->symbol = sym;
        if (auto reason = notAssignableReason(sym, "reassigned")) {
            auto d = diags_.error(target->span, *reason);
            if (!sym->isBuiltin && sym->span.length() > 0) d.note(sym->span, quoted(sym->name) + " is declared here");
        }
        return;
    }
    Symbol* local = declareLocal(SymbolKind::Local, target->name, target->span, assign, "variable");
    assign->declares = true;
    assign->declared = local;
    target->symbol = local;
}

void Resolver::resolveUnpack(UnpackStmt* unpack) {
    resolveExpr(unpack->value); // the whole right side first: `a, b = b, a` swaps
    for (size_t i = 0; i < unpack->targets.size(); ++i) {
        UnpackTarget& t = unpack->targets[i];
        if (t.type) resolveType(t.type);
        if (t.name == "_") continue; // the wildcard: thrown away, never declared or read
        for (size_t j = 0; j < i; ++j)
            if (unpack->targets[j].name == t.name) {
                diags_.error(t.nameSpan, quoted(t.name) + " appears twice in this unpacking")
                    .note(unpack->targets[j].nameSpan, "it's first here");
                break;
            }
        Symbol* sym = lookup(t.name);
        if (sym && sym->kind == SymbolKind::BuiltinFunction) sym = nullptr; // a new local, as with `=`
        if (sym && (t.isFinal || t.type)) { // `final` and typed names declare, so each must be new
            diags_
                .error(t.nameSpan, quoted(t.name) + " already exists, so it can't be declared " +
                                       (t.isFinal ? "`final` here" : "with a type here"))
                .note(sym->span, quoted(t.name) + " is declared here")
                .help("use a new name, or leave out " + std::string(t.isFinal ? "`final`" : "the type") +
                      " to assign the existing variable");
            continue;
        }
        if (sym) {
            t.symbol = sym;
            if (auto reason = notAssignableReason(sym, "reassigned")) {
                auto d = diags_.error(t.nameSpan, *reason);
                if (!sym->isBuiltin && sym->span.length() > 0)
                    d.note(sym->span, quoted(sym->name) + " is declared here");
            }
            continue;
        }
        t.symbol = declareLocal(SymbolKind::Local, t.name, t.nameSpan, unpack, "variable");
        t.declares = true;
        if (t.isFinal) t.symbol->storage = Storage::Final;
    }
}

void Resolver::resolveVarDecl(VarDeclStmt* decl, bool topLevel) {
    if (decl->type) resolveType(decl->type);
    if (decl->init) resolveExpr(decl->init);
    if (topLevel) {
        pendingGlobals_.erase(decl->symbol);
        return;
    }
    decl->symbol = declareLocal(SymbolKind::Local, decl->name, decl->nameSpan, decl, "variable");
    decl->symbol->storage = decl->storage;
}

void Resolver::resolvePattern(Pattern* pattern) {
    if (auto* lit = dyn_cast<LiteralPattern>(pattern)) return resolveExpr(lit->value);
    auto* name = dyn_cast<NamePattern>(pattern);
    if (!name) return;
    if (Symbol* existing = lookup(name->name)) {
        if (existing->storage == Storage::Const) { // `case MAX:` compares against a constant
            name->isConstant = true;
            name->symbol = existing;
            existing->read = true;
            return;
        }
        if (lookupInFunction(name->name)) {
            diags_
                .error(name->span, "`case " + name->name + ":` would bind a new variable, but " + quoted(name->name) +
                                       " already exists")
                .note(existing->span, quoted(name->name) + " is declared here")
                .help("use a new name to bind the value, or make " + quoted(name->name) +
                      " a `const` to compare against it");
            return;
        }
    }
    name->symbol = declareLocal(SymbolKind::Local, name->name, name->span, pattern, "`case` variable");
}

// ============================================================================
// Expressions
// ============================================================================

void Resolver::resolveExpr(Expr* expr) {
    if (!expr) return;
    switch (expr->kind()) {
    case NodeKind::Name: resolveName(cast<NameExpr>(expr)); return;
    case NodeKind::ListLiteral:
        for (Expr* e : cast<ListLiteralExpr>(expr)->elements) resolveExpr(e);
        return;
    case NodeKind::Tuple:
        for (Expr* e : cast<TupleExpr>(expr)->elements) resolveExpr(e);
        return;
    case NodeKind::MapLiteral: {
        auto* map = cast<MapLiteralExpr>(expr);
        for (size_t i = 0; i < map->keys.size(); ++i) {
            resolveExpr(map->keys[i]);
            resolveExpr(map->values[i]);
        }
        return;
    }
    case NodeKind::SetLiteral:
        for (Expr* e : cast<SetLiteralExpr>(expr)->elements) resolveExpr(e);
        return;
    case NodeKind::Unary: resolveExpr(cast<UnaryExpr>(expr)->operand); return;
    case NodeKind::Binary:
        resolveExpr(cast<BinaryExpr>(expr)->lhs);
        resolveExpr(cast<BinaryExpr>(expr)->rhs);
        return;
    case NodeKind::CompareChain:
        for (Expr* e : cast<CompareChainExpr>(expr)->operands) resolveExpr(e);
        return;
    case NodeKind::Call: {
        auto* call = cast<CallExpr>(expr);
        resolveExpr(call->callee);
        for (CallArg& arg : call->args) {
            if (arg.isRef)
                resolveRefArgument(arg.value);
            else
                resolveExpr(arg.value);
        }
        return;
    }
    case NodeKind::Index: {
        auto* index = cast<IndexExpr>(expr);
        resolveExpr(index->base);
        for (Expr* e : index->indices) resolveExpr(e);
        return;
    }
    case NodeKind::Slice: {
        auto* slice = cast<SliceExpr>(expr);
        resolveExpr(slice->base);
        resolveExpr(slice->start);
        resolveExpr(slice->stop);
        return;
    }
    case NodeKind::Sized:
        resolveExpr(cast<SizedExpr>(expr)->base);
        resolveExpr(cast<SizedExpr>(expr)->size);
        return;
    case NodeKind::Member: resolveMember(cast<MemberExpr>(expr)); return;
    case NodeKind::Try: resolveExpr(cast<TryExpr>(expr)->operand); return;
    case NodeKind::Copy: resolveExpr(cast<CopyExpr>(expr)->operand); return;
    case NodeKind::Spawn: resolveExpr(cast<SpawnExpr>(expr)->call); return;
    default: return; // literals
    }
}

void Resolver::resolveName(NameExpr* name) {
    if (name->name == "super") {
        Symbol* owner = fn_ ? fn_->ownerType : nullptr;
        if (!owner)
            diags_.error(name->span, "`super` can only be used inside a method");
        else if (fn_->fn->isStatic)
            diags_.error(name->span, "`super()` needs `self`, and static methods don't have one");
        else if (!owner->base)
            diags_.error(name->span, "`super()` needs a base class, but " + quoted(owner->name) + " doesn't have one");
        name->symbol = superSymbol_;
        return;
    }
    if (name->name == "_") {
        diags_.error(name->span, "`_` can't be read").note("`_` is a placeholder for values you don't need");
        return;
    }

    Symbol* sym = lookup(name->name);
    if (!sym) {
        reportUndefined(name->name, name->span, /*wantType=*/false);
        return;
    }
    if (inTopLevelInit_ && !fn_ && pendingGlobals_.count(sym)) {
        diags_.error(name->span, quoted(name->name) + " is used before it's declared")
            .note(sym->span, quoted(name->name) + " is declared here, further down")
            .help("move this declaration below " + quoted(name->name) + "'s");
    }
    name->symbol = sym;
    sym->read = true;
}

void Resolver::resolveMember(MemberExpr* member) {
    resolveExpr(member->base);
    auto* baseName = dyn_cast<NameExpr>(member->base);
    Symbol* type = baseName ? baseName->symbol : nullptr;
    if (!type ||
        !(type->kind == SymbolKind::Class || type->kind == SymbolKind::Struct || type->kind == SymbolKind::Interface))
        return; // instance members need types (§5)

    Symbol* m = type->findMember(member->member);
    if (!m) {
        auto d = diags_.error(member->memberSpan, quoted(type->name) + " has no member " + quoted(member->member));
        std::string best;
        size_t bestDistance = member->member.size() / 3 + 1;
        for (const Symbol* t = type; t && bestDistance > 1; t = t->base)
            for (const Symbol* candidate : t->memberOrder) {
                size_t dist = llvm::StringRef(member->member).edit_distance_insensitive(candidate->name);
                if (dist < bestDistance) {
                    bestDistance = dist;
                    best = candidate->name;
                }
            }
        if (!best.empty()) d.help("did you mean " + quoted(best) + "?");
        return;
    }
    if (!m->isStatic) {
        std::string what = m->kind == SymbolKind::Method ? "method" : "field";
        diags_.error(member->memberSpan, quoted(member->member) + " is an instance " + what + ", so it needs an object")
            .help(m->kind == SymbolKind::Method
                      ? "call it on an instance, like `x." + member->member + "(...)`, or make it `static fn`"
                      : "read it through an instance, like `x." + member->member + "`, or make it `static`");
        return;
    }
    member->staticMember = m;
}

void Resolver::resolveRefArgument(Expr* arg) {
    if (auto* name = dyn_cast<NameExpr>(arg)) {
        resolveName(name);
        if (name->symbol)
            if (auto reason = notAssignableReason(name->symbol, "passed as `ref`")) diags_.error(name->span, *reason);
        return;
    }
    resolveExpr(arg);
    if (!isa<MemberExpr>(arg) && !isa<IndexExpr>(arg))
        diags_.error(arg->span, "`ref` needs a variable, a field or an element")
            .help("`ref` lets the function change what you pass, so it must be something that can be assigned");
}

void Resolver::resolveType(TypeExpr* type) {
    if (!type) return;
    if (auto* opt = dyn_cast<OptionalTypeExpr>(type)) return resolveType(opt->inner);
    if (auto* tuple = dyn_cast<TupleTypeExpr>(type)) {
        for (TypeExpr* e : tuple->elements) resolveType(e);
        return;
    }
    auto* named = cast<NamedTypeExpr>(type);
    for (TypeExpr* arg : named->args) resolveType(arg);
    if (named->size) resolveExpr(named->size);

    if (named->name == "Self") {
        if (!typeOwner_) diags_.error(named->span, "`Self` can only be used inside a class or interface");
        if (typeOwner_ && typeOwner_->kind == SymbolKind::Interface) {
            // The type implementing the interface: a type parameter of its own.
            if (!typeOwner_->selfType) typeOwner_->selfType = symbols_.make(SymbolKind::TypeParam, "Self", {});
            named->symbol = typeOwner_->selfType;
            return;
        }
        named->symbol = typeOwner_;
        return;
    }
    Symbol* sym = lookup(named->name);
    if (!sym) {
        reportUndefined(named->name, named->span, /*wantType=*/true);
        return;
    }
    if (!sym->isType()) {
        diags_.error(named->span, quoted(named->name) + " is a " + symbolKindName(sym->kind) + ", not a type");
        return;
    }
    named->symbol = sym;
}

// ============================================================================
// Diagnostics helpers
// ============================================================================

// The closest visible name to `name`, if it's a plausible typo (at most one edit per three
// characters, so short names like `x` never get a suggestion).
std::string Resolver::suggest(const std::string& name, bool wantType, const Symbol* exclude, bool onlyVariables) const {
    size_t limit = name.size() / 3;
    if (limit == 0) return {};
    std::string best;
    size_t bestDistance = limit + 1;
    for (const auto& scope : scopes_)
        for (const auto& [candidate, sym] : scope->names) {
            if (sym == exclude || candidate == name) continue;
            if (wantType && !sym->isType()) continue;
            if (onlyVariables && !sym->isVariable()) continue;
            size_t dist = llvm::StringRef(name).edit_distance_insensitive(candidate, true, limit);
            if (dist < bestDistance || (dist == bestDistance && candidate < best)) {
                best = candidate;
                bestDistance = dist;
            }
        }
    return best;
}

void Resolver::reportUndefined(const std::string& name, SourceSpan span, bool wantType) {
    if (name == "self") {
        if (fn_ && fn_->ownerType && fn_->fn->isStatic)
            diags_.error(span, "static methods don't have `self`")
                .help("remove `static` to make this an instance method");
        else
            diags_.error(span, "`self` is only available inside methods");
        return;
    }

    auto d = diags_.error(span, wantType ? "unknown type " + quoted(name) : quoted(name) + " is not defined");
    if (!wantType && (name == "append" || name == "pop")) {
        d.help(name == "append" ? "`append` is a list method: write `xs.append(x)`"
                                : "`pop` is a list method: write `xs.pop()` or `xs.pop(i)`");
        return;
    }
    if (fn_ && !wantType) {
        auto ended = fn_->ended.find(name);
        if (ended != fn_->ended.end()) {
            ended->second.first->read = true; // explained here; don't also warn that it's unused
            d.note(ended->second.first->span, quoted(name) + " was declared here, inside " + ended->second.second +
                                                  ", and only exists until that block ends")
                .help("assign " + quoted(name) + " before the block (for example `" + name +
                      " = ...`) so it's still available afterwards");
            return;
        }
        auto later = fn_->assignedLater.find(name);
        if (later != fn_->assignedLater.end() && later->second.begin > span.begin) {
            d.note(later->second, quoted(name) + " is first assigned here, after this use");
            return;
        }
    }
    std::string best = suggest(name, wantType);
    if (!best.empty()) d.help("did you mean " + quoted(best) + "?");
}

void Resolver::warnUnused() {
    for (const FunctionContext::LocalInfo& local : fn_->locals) {
        Symbol* sym = local.symbol;
        if (sym->kind != SymbolKind::Local || sym->read || sym->name.empty() || sym->name[0] == '_') continue;
        bool assigned =
            sym->decl && (isa<AssignStmt>(sym->decl) || isa<VarDeclStmt>(sym->decl) || isa<UnpackStmt>(sym->decl));
        auto d = diags_.warning(sym->span,
                                quoted(sym->name) + (assigned ? " is assigned but never read" : " is never used"));
        if (assigned) {
            if (!local.suggestion.empty()) d.help("did you mean to assign " + quoted(local.suggestion) + "?");
        } else if (sym->decl && isa<ForStmt>(sym->decl)) {
            d.help("name it `_` if you don't need the loop variable");
        } else if (sym->decl && isa<TryStmt>(sym->decl)) {
            d.help("remove `as " + sym->name + "` if you don't need the error");
        } else {
            d.help("name it `_" + sym->name + "` if that's intended");
        }
    }
}

} // namespace alder
