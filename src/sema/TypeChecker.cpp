#include "sema/TypeChecker.h"

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/SaveAndRestore.h>

#include <algorithm>
#include <cmath>
#include <functional>

using llvm::cast;
using llvm::dyn_cast;
using llvm::dyn_cast_or_null;
using llvm::isa;

namespace alder {

namespace {

std::string quoted(const std::string& s) { return "`" + s + "`"; }
std::string quoted(const Type* t) { return "`" + t->str() + "`"; }

std::string int128ToString(__int128 v) {
    if (v == 0) return "0";
    bool neg = v < 0;
    unsigned __int128 u = neg ? -static_cast<unsigned __int128>(v) : static_cast<unsigned __int128>(v);
    std::string out;
    for (; u > 0; u /= 10) out.insert(out.begin(), static_cast<char>('0' + static_cast<int>(u % 10)));
    return neg ? "-" + out : out;
}

/// Does `stmt` contain a `break` that leaves the loop it's directly in?
bool containsBreak(const Stmt* stmt) {
    if (!stmt) return false;
    auto block = [](const BlockStmt* b) {
        if (b)
            for (const Stmt* s : b->stmts)
                if (containsBreak(s)) return true;
        return false;
    };
    switch (stmt->kind()) {
    case NodeKind::BreakStmt: return true;
    case NodeKind::Block: return block(cast<BlockStmt>(stmt));
    case NodeKind::IfStmt: {
        auto* s = cast<IfStmt>(stmt);
        for (const CondBlock& b : s->branches)
            if (block(b.body)) return true;
        return block(s->elseBody);
    }
    case NodeKind::MatchStmt:
        for (const MatchCase& c : cast<MatchStmt>(stmt)->cases)
            if (block(c.body)) return true;
        return false;
    case NodeKind::TryStmt: {
        auto* s = cast<TryStmt>(stmt);
        if (block(s->body) || block(s->finallyBody)) return true;
        for (const ExceptClause& c : s->excepts)
            if (block(c.body)) return true;
        return false;
    }
    case NodeKind::WithStmt: return block(cast<WithStmt>(stmt)->body);
    case NodeKind::RegionStmt: return block(cast<RegionStmt>(stmt)->body);
    case NodeKind::UnsafeStmt: return block(cast<UnsafeStmt>(stmt)->body);
    default: return false; // nested loops own their breaks
    }
}

} // namespace

std::string ConstValue::str() const {
    switch (kind) {
    case Kind::Int: return int128ToString(i);
    case Kind::Float: {
        std::string s = std::to_string(f);
        return s;
    }
    case Kind::Bool: return b ? "true" : "false";
    case Kind::String: return "\"" + s + "\"";
    case Kind::List: {
        std::string out = "[";
        for (size_t k = 0; k < items.size(); ++k) out += (k ? ", " : "") + items[k].str();
        return out + "]";
    }
    case Kind::Record: {
        std::string out = "(";
        for (size_t k = 0; k < items.size(); ++k) out += (k ? ", " : "") + items[k].str();
        return out + ")";
    }
    case Kind::None: return "none";
    }
    return "?";
}

TypeChecker::TypeChecker(TypeContext& types, DiagnosticEngine& diags, const SourceManager& sources, ASTContext* ast,
                         SymbolTable* symbols)
    : types_(types), diags_(diags), sources_(sources), ast_(ast), symbolTable_(symbols) {}

void TypeChecker::noteDeclaredHere(DiagnosticBuilder& d, const Symbol* sym) {
    if (sym && !sym->isBuiltin && sym->span.length() > 0) d.note(sym->span, quoted(sym->name) + " is declared here");
}

// ============================================================================
// Module and declarations
// ============================================================================

void TypeChecker::check(ModuleNode* module) {
    registerGenerics(module);
    for (Node* item : module->items) // the standard library's methods of built-in types
        if (auto* fn = dyn_cast<FuncDecl>(item); fn && fn->builtinMethod) {
            const Signature& sig = signature(fn);
            const Type* self = sig.params[0];
            if (self->is(TypeKind::String) || self->is(TypeKind::List))
                builtinMethods_[{self->kind, fn->name}] = fn;
            else if (!self->isError())
                diags_.error(fn->params[0].span, "a standard library method can only be of `string` or `list` for now");
        }
    for (Node* item : module->items)
        if (auto* cls = dyn_cast<ClassDecl>(item)) resolveInterfaceArgs(cls);
    for (Node* item : module->items)
        if (auto* cls = dyn_cast<ClassDecl>(item); cls && cls->isAbstract) addLeftInterfaceMethods(cls);
    for (Node* item : module->items) {
        if (auto* cls = dyn_cast<ClassDecl>(item); cls && cls->symbol) {
            const Type* t = typeOfSymbol(cls->symbol);
            if (cls->builtin && cls->name == "Error") errorClass_ = t;
        } else if (auto* iface = dyn_cast<InterfaceDecl>(item); iface && iface->symbol)
            typeOfSymbol(iface->symbol);
    }

    for (Node* item : module->items)
        if (auto* stmt = dyn_cast<Stmt>(item)) checkGlobal(stmt);
    for (Node* item : module->items) {
        if (auto* fn = dyn_cast<FuncDecl>(item)) {
            checkFunction(fn, nullptr);
        } else if (auto* cls = dyn_cast<ClassDecl>(item)) {
            checkClass(cls);
        } else if (auto* iface = dyn_cast<InterfaceDecl>(item)) {
            for (FuncDecl* m : iface->methods) signature(m);
        }
    }
    // Copies of generic code for the type arguments it's used with, checked as ordinary code
    // and compiled like the rest.
    checkInstances();
    for (auto& [name, value] : defines_)
        if (!definesUsed_.count(name))
            diags_.error("`-D " + name + "=" + value + "`: there's no top-level `const " + name + "` to set")
                .help("`-D` can only change a constant declared at the top level of the program");
    module->items.insert(module->items.end(), newItems_.begin(), newItems_.end());
    newItems_.clear();
    for (auto& [cls, fn] : newMethods_) cls->methods.push_back(fn);
    newMethods_.clear();
    resolveInferredThreads();
    checkRaisesOfModule(module); // needs every expression's type
}

const Type* TypeChecker::typeOfSymbol(Symbol* sym) {
    if (!sym) return types_.errorType();
    switch (sym->kind) {
    case SymbolKind::Class:
    case SymbolKind::Struct:
    case SymbolKind::Interface:
        if (!sym->type) {
            TypeKind kind = sym->kind == SymbolKind::Interface ? TypeKind::Interface : TypeKind::Class;
            // A generic type, inside its own code, is itself applied to its own parameters.
            const std::vector<TypeParam>* params = typeParamsOf(sym);
            if (params && !params->empty()) {
                std::vector<const Type*> own;
                for (const TypeParam& tp : *params) own.push_back(typeOfSymbol(tp.symbol));
                sym->type = types_.applied(kind, sym, own);
            } else {
                sym->type = types_.named(kind, sym);
            }
        }
        return sym->type;
    case SymbolKind::TypeParam:
        if (!sym->type) sym->type = types_.named(TypeKind::TypeParam, sym);
        return sym->type;
    default: return types_.errorType();
    }
}

const Type* TypeChecker::typeFrom(TypeExpr* type) {
    if (!type) return types_.errorType();
    if (auto* opt = dyn_cast<OptionalTypeExpr>(type)) {
        const Type* inner = typeFrom(opt->inner);
        if (inner->is(TypeKind::Void)) {
            diags_.error(opt->span, "`void?` isn't a type; a function with nothing to return uses `void`");
            return types_.errorType();
        }
        return types_.optional(inner);
    }
    if (auto* tuple = dyn_cast<TupleTypeExpr>(type)) {
        std::vector<const Type*> elems;
        for (TypeExpr* e : tuple->elements) {
            const Type* t = typeFrom(e);
            if (t->is(TypeKind::Void)) {
                diags_.error(e->span, "a tuple element can't be `void`");
                t = types_.errorType();
            }
            elems.push_back(t);
        }
        return types_.tuple(elems);
    }
    auto* named = cast<NamedTypeExpr>(type);
    if (named->bound) return named->bound; // a type parameter, in a generic's copy
    Symbol* sym = named->symbol;
    if (!sym) return types_.errorType(); // already reported by the resolver

    auto noArgs = [&]() {
        if (!named->args.empty()) diags_.error(named->span, quoted(named->name) + " doesn't take type arguments");
    };
    auto noSize = [&]() {
        if (named->size) diags_.error(named->size->span, "only `int`, `uint` and `float` take a size like `{32}`");
    };

    if (sym->kind == SymbolKind::BuiltinType) {
        const std::string& n = sym->name;
        if (n == "int" || n == "uint" || n == "float") {
            noArgs();
            unsigned bits = 64;
            if (named->size) {
                std::optional<ConstValue> v = evalConst(named->size, true);
                if (!v) return types_.errorType();
                bool isFloat = n == "float";
                bool valid =
                    v->kind == ConstValue::Kind::Int &&
                    (isFloat ? (v->i == 32 || v->i == 64) : (v->i == 8 || v->i == 16 || v->i == 32 || v->i == 64));
                if (!valid) {
                    diags_.error(named->size->span, quoted(n) + " sizes can be " +
                                                        (isFloat ? "32 or 64" : "8, 16, 32 or 64") + ", not " +
                                                        v->str());
                    return types_.errorType();
                }
                bits = static_cast<unsigned>(v->i);
            }
            if (n == "float") return types_.floatN(bits);
            return types_.intN(bits, n == "int");
        }
        noSize();
        if (!named->modifier.empty() && n != "map" && n != "set")
            diags_.error(named->modifierSpan, "only `map` and `set` take `{" + named->modifier + "}`");
        if (n == "map" || n == "set") {
            bool isMap = n == "map";
            size_t wanted = isMap ? 2 : 1;
            if (named->args.size() != wanted) {
                diags_.error(named->span, isMap ? "`map` needs a key type and a value type, like `map[string, int]`"
                                                : "`set` needs one type argument, like `set[int]`");
                return types_.errorType();
            }
            bool ordered = named->modifier == "ordered";
            const Type* key = typeFrom(named->args[0]);
            const Type* value = isMap ? typeFrom(named->args[1]) : key;
            for (size_t k = 0; k < wanted; ++k) {
                const Type* t = k == 0 ? key : value;
                if (t->is(TypeKind::Void)) {
                    diags_.error(named->args[k]->span, "`void` can't be stored in a " + n);
                    return types_.errorType();
                }
            }
            if (key->isError() || value->isError()) return types_.errorType();
            if (!checkKeyType(key, ordered, named->args[0]->span, isMap ? "a key" : "an element"))
                return types_.errorType();
            return isMap ? types_.map(key, value, ordered) : types_.set(key, ordered);
        }
        if (n == "bool" || n == "string" || n == "void") {
            noArgs();
            if (n == "bool") return types_.boolType();
            if (n == "string") return types_.stringType();
            return types_.voidType();
        }
        // list, view, ptr, thread, channel
        if (!named->raises.empty() && n != "thread")
            diags_.error(named->raises[0]->span, "only a `thread` type lists errors (`raises`)");
        if (named->args.size() != 1) {
            diags_.error(named->span, quoted(n) + " needs one type argument, like `" + n + "[int]`");
            return types_.errorType();
        }
        const Type* elem = typeFrom(named->args[0]);
        if (elem->is(TypeKind::Void) && n != "thread") {
            diags_.error(named->args[0]->span, "`void` can't be stored in a " + n);
            return types_.errorType();
        }
        if (n == "list") return types_.list(elem);
        if (n == "view") return types_.view(elem);
        if (n == "ptr") return types_.ptr(elem);
        if (n == "thread") {
            std::vector<const Type*> errors;
            for (TypeExpr* r : named->raises) {
                const Type* t = typeFrom(r);
                if (!t->isError() && !isErrorClass(t)) {
                    diags_.error(r->span,
                                 "`raises` lists error classes (based on `Error`), but " + quoted(t) + " isn't one");
                    return types_.errorType();
                }
                errors.push_back(t);
            }
            if (errors.empty() && inferThreadErrors_ && !elem->isError()) {
                const Type* t = types_.inferredThread(elem);
                inferredThreads_[t].span = named->span;
                return t;
            }
            return types_.thread(elem, errors);
        }
        return types_.channel(elem);
    }

    noSize();
    if (sym->kind == SymbolKind::Class || sym->kind == SymbolKind::Struct || sym->kind == SymbolKind::Interface) {
        auto* cls = dyn_cast_or_null<ClassDecl>(sym->decl);
        auto* iface = dyn_cast_or_null<InterfaceDecl>(sym->decl);
        const std::vector<TypeParam>* params = cls ? &cls->typeParams : iface ? &iface->typeParams : nullptr;
        size_t wanted = params ? params->size() : 0;
        if (named->args.size() != wanted) {
            if (wanted == 0)
                diags_.error(named->span, quoted(named->name) + " doesn't take type arguments");
            else
                diags_.error(named->span, quoted(named->name) + " needs " + std::to_string(wanted) + " type argument" +
                                              (wanted == 1 ? "" : "s") + ", like `" + named->name + "[" +
                                              (*params)[0].name + "]`");
            return types_.errorType();
        }
        if (iface && sym->selfType) {
            diags_.error(named->span, quoted(named->name) + " uses `Self`, so it can only be a constraint")
                .note("a value of it wouldn't know which type `Self` is")
                .help("write a generic function instead: `fn f[T: " + named->name + "](x: T)`");
            return types_.errorType();
        }
        if (wanted == 0) return typeOfSymbol(sym);
        std::vector<const Type*> args;
        for (TypeExpr* a : named->args) args.push_back(typeFrom(a));
        return applyTypeArgs(sym, args, named->span);
    }
    if (sym->kind == SymbolKind::TypeParam) {
        noArgs();
        return typeOfSymbol(sym);
    }
    return types_.errorType();
}

const Type* TypeChecker::fieldType(Symbol* field) {
    if (field->type) return field->type;
    if (field->isBuiltin && field->name == "message") return field->type = types_.stringType();
    auto* decl = dyn_cast_or_null<FieldDecl>(field->decl);
    field->type = types_.errorType(); // cycle guard
    if (!decl) return field->type;
    const Type* t = typeFrom(decl->type);
    if (t->is(TypeKind::Void)) {
        diags_.error(decl->type->span, "a field can't have type `void`");
        t = types_.errorType();
    }
    if (field->owner && field->owner->kind == SymbolKind::Struct && t->is(TypeKind::Class) && t->decl == field->owner)
        diags_.error(decl->type->span, "a struct can't contain itself")
            .help("structs are stored inline, so this would be infinitely large; use a class, or `" + t->str() +
                  "?` inside a class, for linked data");
    return field->type = t;
}

const Signature& TypeChecker::signature(FuncDecl* fn) {
    if (auto it = signatures_.find(fn); it != signatures_.end()) return it->second;
    Signature& sig = signatures_[fn];
    sig.decl = fn;
    sig.generic = !fn->typeParams.empty();
    if (auto* owner = fn->symbol ? fn->symbol->owner : nullptr)
        if (auto* cls = dyn_cast_or_null<ClassDecl>(owner->decl); cls && !cls->typeParams.empty()) sig.generic = true;
    for (Param& p : fn->params) {
        if (p.isSelf) {
            sig.selfMode = p.mode;
            continue;
        }
        const Type* t = typeFrom(p.type);
        if (t->is(TypeKind::Void)) {
            diags_.error(p.type->span, "a parameter can't have type `void`");
            t = types_.errorType();
        }
        sig.params.push_back(t);
        sig.modes.push_back(p.mode);
        sig.names.push_back(p.name);
        sig.defaults.push_back(p.defaultValue);
    }
    sig.minArgs = sig.params.size();
    while (sig.minArgs > 0 && sig.defaults[sig.minArgs - 1]) --sig.minArgs;
    sig.ret = fn->returnType ? typeFrom(fn->returnType) : types_.voidType();
    for (TypeExpr* r : fn->raises) {
        const Type* t = typeFrom(r);
        if (!t->isError() && !isErrorClass(t))
            diags_.error(r->span, "`raises` lists error classes (based on `Error`), but " + quoted(t) + " isn't one");
        sig.raises.push_back(t);
    }
    return sig;
}

bool TypeChecker::isGenericContext(FuncDecl* fn, Symbol* ownerType) const {
    if (!fn->typeParams.empty()) return true;
    if (ownerType)
        if (auto* cls = dyn_cast_or_null<ClassDecl>(ownerType->decl); cls && !cls->typeParams.empty()) return true;
    return false;
}

void TypeChecker::checkGlobal(Stmt* stmt) {
    if (auto* decl = dyn_cast<VarDeclStmt>(stmt)) return checkVarDecl(decl, true);
    checkStmt(stmt);
}

void TypeChecker::checkClass(ClassDecl* cls) {
    Symbol* sym = cls->symbol;
    if (!sym) return;
    if (!checkedClasses_.insert(cls).second) return; // a constant needed it earlier
    size_t errors = diags_.errorCount();
    for (FieldDecl* f : cls->fields) {
        if (!f->symbol) continue;
        const Type* t = fieldType(f->symbol);
        if (f->init) checkExpr(f->init, t, "the default value of " + quoted(f->name));
    }
    for (FuncDecl* m : cls->methods) checkFunction(m, sym);
    checkClassRules(cls);
    if (diags_.errorCount() > errors) failedClasses_.insert(cls);
}

void TypeChecker::checkFunction(FuncDecl* fn, Symbol* ownerType) {
    if (!checkedBodies_.insert(fn).second) return; // a constant needed it earlier
    size_t errors = diags_.errorCount();
    checkFunctionBody(fn, ownerType);
    if (diags_.errorCount() > errors) failedBodies_.insert(fn);
}

void TypeChecker::checkFunctionBody(FuncDecl* fn, Symbol* ownerType) {
    const Signature& sig = signature(fn);
    checkUnsafeSignature(fn, sig);

    // Parameters.
    size_t i = 0;
    for (Param& p : fn->params) {
        if (!p.symbol) {
            if (!p.isSelf) ++i;
            continue;
        }
        if (p.isSelf) {
            const Type* selfType = ownerType ? typeOfSymbol(ownerType) : types_.errorType();
            p.symbol->type = selfType;
            bool isStruct = ownerType && ownerType->kind == SymbolKind::Struct;
            if (p.mode == ParamMode::Ref && !isStruct && ownerType && ownerType->kind == SymbolKind::Class)
                diags_.error(p.span, "`ref self` is only for struct methods")
                    .help("class methods can already modify `self`; remove `ref`");
            if (p.mode == ParamMode::Copy) diags_.error(p.span, "`copy self` isn't allowed");
            // Struct methods see a read-only `self` unless they say `ref self` (or are `__init__`,
            // which sets up the new value).
            p.symbol->readOnly =
                p.mode == ParamMode::Final || (isStruct && p.mode != ParamMode::Ref && fn->name != "__init__");
            continue;
        }
        const Type* t = i < sig.params.size() ? sig.params[i] : types_.errorType();
        ++i;
        p.symbol->type = t;
        // A generic function's defaults are checked in each copy, with the type arguments.
        if (p.defaultValue && fn->typeParams.empty() && !sig.generic) {
            size_t before = diags_.errorCount();
            checkExpr(p.defaultValue, t, "the default of `" + p.name + "`");
            if (diags_.errorCount() > before) badDefaults_.insert(p.defaultValue);
        }
        p.symbol->readOnly = p.mode == ParamMode::Final;
        if (p.mode == ParamMode::Copy && (t->isPlainScalar() || t->is(TypeKind::String)))
            diags_.warning(p.span, "`copy` has no effect on " + quoted(t) + " parameters")
                .note(std::string(t->is(TypeKind::String) ? "strings can't be modified, so sharing one is safe"
                                                          : "plain values are always copied when passed"));
    }

    if (!fn->body) return;

    llvm::SaveAndRestore current(fn_, FunctionState{fn, ownerType, sig.ret});
    llvm::SaveAndRestore inUnsafe(unsafe_, fn->isUnsafe ? 1 : 0);
    checkBlock(fn->body);
    if (!sig.ret->is(TypeKind::Void) && !sig.ret->isError() && !blockExits(fn->body))
        diags_.error(fn->nameSpan, quoted(fn->name) + " doesn't return a value on every path")
            .note("it's declared to return " + quoted(sig.ret) + ", but execution can reach the end of the body")
            .help("add a `return` at the end, or make the return type `void`");
}

// ============================================================================
// Statements
// ============================================================================

void TypeChecker::checkBlock(BlockStmt* block) {
    if (!block) return;
    bool warned = false;
    const Stmt* exiting = nullptr;
    for (Stmt* s : block->stmts) {
        if (exiting && !warned) {
            diags_.warning(s->span, "this code is never reached").note(exiting->span, "execution never gets past this");
            warned = true;
        }
        checkStmt(s);
        if (!exiting && alwaysExits(s)) exiting = s;
    }
}

void TypeChecker::checkCondition(Expr* cond, const char* what) {
    const Type* t = synth(cond);
    if (t->isError() || t->is(TypeKind::Bool)) return;
    auto d = diags_.error(cond->span, std::string(what) + " must be a `bool`, but this is " + quoted(t));
    if (t->is(TypeKind::List) || t->is(TypeKind::View) || t->is(TypeKind::String) || t->isMapOrSet())
        d.help("there's no implicit truthiness; to test for empty, write `len(x) > 0`");
    else if (t->isNumeric())
        d.help("there's no implicit truthiness; write a comparison like `x != 0`");
    else if (t->is(TypeKind::Optional))
        d.help("use `match` to check for `none`");
}

void TypeChecker::checkStmt(Stmt* stmt) {
    switch (stmt->kind()) {
    case NodeKind::Block: return checkBlock(cast<BlockStmt>(stmt));
    case NodeKind::DelStmt:
        for (Expr* target : cast<DelStmt>(stmt)->targets) {
            const Type* t = synth(target);
            if (t->isError()) continue;
            if (t->is(TypeKind::Ptr)) {
                requireUnsafe(target->span, "`del`");
                continue;
            }
            auto err = diags_.error(target->span, "`del` frees memory from `alloc`, but this is " + quoted(t));
            if (!t->isPlainScalar())
                err.note("values like this are freed when nothing refers to them any more")
                    .help("to run code when an object is freed, give its class a `__del__`");
        }
        return;
    case NodeKind::ExprStmt: {
        Expr* e = cast<ExprStmt>(stmt)->expr;
        const Type* t = synth(e);
        bool hasEffect = isa<CallExpr>(e) || isa<TryExpr>(e) || isa<SpawnExpr>(e) || t->isError();
        if (!hasEffect)
            diags_.warning(e->span, "this expression's value is never used")
                .help(isa<BinaryExpr>(e) && cast<BinaryExpr>(e)->op == BinaryOp::Eq
                          ? "did you mean `=` (assignment) instead of `==`?"
                          : "assign it to a variable, or remove it");
        return;
    }
    case NodeKind::AssignStmt: return checkAssign(cast<AssignStmt>(stmt));
    case NodeKind::VarDeclStmt: return checkVarDecl(cast<VarDeclStmt>(stmt), false);
    case NodeKind::UnpackStmt: return checkUnpack(cast<UnpackStmt>(stmt));
    case NodeKind::IfStmt: {
        auto* s = cast<IfStmt>(stmt);
        for (CondBlock& b : s->branches) {
            checkCondition(b.cond, "an `if` condition");
            checkBlock(b.body);
        }
        checkBlock(s->elseBody);
        return;
    }
    case NodeKind::WhileStmt: {
        auto* s = cast<WhileStmt>(stmt);
        checkCondition(s->cond, "a `while` condition");
        checkBlock(s->body);
        return;
    }
    case NodeKind::ForStmt: return checkFor(cast<ForStmt>(stmt));
    case NodeKind::ReturnStmt: return checkReturn(cast<ReturnStmt>(stmt));
    case NodeKind::BreakStmt:
    case NodeKind::ContinueStmt:
    case NodeKind::PassStmt: return;
    case NodeKind::MatchStmt: return checkMatch(cast<MatchStmt>(stmt));
    case NodeKind::RaiseStmt: {
        auto* s = cast<RaiseStmt>(stmt);
        const Type* t = synth(s->value);
        if (!t->isError() && !isErrorClass(t))
            diags_
                .error(s->value->span, "`raise` needs an error object (an instance of a class based on `Error`), "
                                       "but this is " +
                                           quoted(t))
                .help("define one with `class MyError(Error): pass` and write `raise MyError(\"message\")`");
        return;
    }
    case NodeKind::TryStmt: return checkTry(cast<TryStmt>(stmt));
    case NodeKind::AssertStmt: {
        auto* s = cast<AssertStmt>(stmt);
        checkCondition(s->cond, "an `assert` condition");
        if (s->message) checkExpr(s->message, types_.stringType(), "the `assert` message");
        return;
    }
    case NodeKind::WithStmt: return checkWith(cast<WithStmt>(stmt));
    case NodeKind::RegionStmt: return checkBlock(cast<RegionStmt>(stmt)->body);
    case NodeKind::UnsafeStmt: {
        ++unsafe_;
        checkBlock(cast<UnsafeStmt>(stmt)->body);
        --unsafe_;
        return;
    }
    case NodeKind::DeferStmt: {
        // It runs while the block is being left: it can't leave by another way.
        Stmt* body = cast<DeferStmt>(stmt)->body;
        const char* leaves = isa<ReturnStmt>(body)     ? "return"
                             : isa<BreakStmt>(body)    ? "break"
                             : isa<ContinueStmt>(body) ? "continue"
                             : isa<RaiseStmt>(body)    ? "raise"
                                                       : nullptr;
        if (leaves) {
            diags_.error(body->span, std::string("a deferred statement can't `") + leaves + "`")
                .note("it runs while the block is already being left");
            return;
        }
        checkStmt(body);
        std::function<void(Expr*)> noTry = [&](Expr* e) {
            if (auto* t = dyn_cast<TryExpr>(e); t && !t->optional)
                diags_.error(t->span, "a deferred statement can't raise")
                    .help("handle the error inside it, with `try?`");
            forEachChild(e, noTry);
        };
        if (auto* es = dyn_cast<ExprStmt>(body)) noTry(es->expr);
        if (auto* as = dyn_cast<AssignStmt>(body)) noTry(as->value);
        return;
    }
    default: return;
    }
}

const Type* TypeChecker::synthForDeclaration(Expr* value, const std::string& name, SourceSpan nameSpan) {
    if (isa<NoneLiteralExpr>(value)) {
        synth(value);
        diags_.error(value->span, "can't tell what type " + quoted(name) + " should have from `none`")
            .help("write the type: `" + name + ": T? = none`");
        return types_.errorType();
    }
    if (auto* list = dyn_cast<ListLiteralExpr>(value); list && list->elements.empty()) {
        value->type = types_.errorType();
        diags_.error(value->span, "can't tell what type of list " + quoted(name) + " is from `[]`")
            .help("write the type: `" + name + ": list[int] = []`");
        return types_.errorType();
    }
    const Type* t = synth(value);
    if (t->is(TypeKind::Void)) {
        diags_.error(value->span, "this produces no value (`void`), so it can't be stored in " + quoted(name));
        return types_.errorType();
    }
    if (t->is(TypeKind::Range)) return types_.errorType(); // reported by synth
    return t;
}

void TypeChecker::checkUnpack(UnpackStmt* unpack) {
    // With written types, a tuple expression's elements are checked against them.
    const Type* vt;
    auto* literal = dyn_cast<TupleExpr>(unpack->value);
    bool typed = std::any_of(unpack->targets.begin(), unpack->targets.end(),
                             [](const UnpackTarget& t) { return t.type != nullptr; });
    if (literal && typed && literal->elements.size() == unpack->targets.size()) {
        std::vector<const Type*> elems;
        for (size_t i = 0; i < literal->elements.size(); ++i) {
            const UnpackTarget& t = unpack->targets[i];
            elems.push_back(t.type ? checkExpr(literal->elements[i], typeFrom(t.type), "the value of " + quoted(t.name))
                                   : synth(literal->elements[i]));
        }
        vt = literal->type = types_.tuple(elems);
    } else {
        vt = synth(unpack->value);
    }
    size_t n = unpack->targets.size();
    auto fail = [&] {
        for (UnpackTarget& t : unpack->targets)
            if (t.symbol && t.declares) t.symbol->type = types_.errorType();
    };
    if (vt->isError()) return fail();
    if (!vt->is(TypeKind::Tuple)) {
        auto d = diags_.error(unpack->value->span, "only tuples can be unpacked, but this is " + quoted(vt));
        if (vt->is(TypeKind::List) || vt->is(TypeKind::View)) d.help("index the list instead: `a = xs[0]`");
        return fail();
    }
    if (vt->elems.size() != n) {
        diags_
            .error(unpack->value->span, "this unpacks " + std::to_string(n) + " values, but " + quoted(vt) + " has " +
                                            std::to_string(vt->elems.size()))
            .help("the number of names must match the tuple; use `_` for values you don't need");
        return fail();
    }
    for (size_t i = 0; i < n; ++i) {
        UnpackTarget& t = unpack->targets[i];
        const Type* elem = vt->elems[i];
        if (t.type) {
            const Type* declared = typeFrom(t.type);
            if (!literal && !assignable(elem, declared))
                diags_.error(t.type->span, "the tuple's element " + std::to_string(i + 1) + " is " + quoted(elem) +
                                               ", but this says " + quoted(declared));
            elem = declared;
        }
        if (!t.symbol) continue; // `_`, or an error already reported
        if (t.declares) {
            if (elem->is(TypeKind::None)) {
                diags_.error(t.nameSpan, "can't tell what type " + quoted(t.name) + " should have from `none`")
                    .help("write the type, in the form `(" + t.name + ": T?, ...) = ...`");
                elem = types_.errorType();
            }
            t.symbol->type = elem;
            continue;
        }
        const Type* existing = t.symbol->type ? t.symbol->type : types_.errorType();
        if (!assignable(elem, existing))
            diags_.error(t.nameSpan, quoted(t.name) + " is " + quoted(existing) + ", but the tuple's element " +
                                         std::to_string(i + 1) + " is " + quoted(elem));
    }
}

void TypeChecker::checkVarDecl(VarDeclStmt* decl, bool topLevel) {
    Symbol* sym = decl->symbol;
    if (decl->storage == Storage::Const && sym && constValues_.count(sym)) return; // evaluated on demand earlier

    const Type* t;
    if (decl->type) {
        {
            // In a local's type, `thread[int]` takes its errors from the threads stored in it.
            llvm::SaveAndRestore infer(inferThreadErrors_, !topLevel);
            t = typeFrom(decl->type);
        }
        if (t->is(TypeKind::Void)) {
            diags_.error(decl->type->span, "a variable can't have type `void`");
            t = types_.errorType();
        }
        checkExpr(decl->init, t, "the value of " + quoted(decl->name));
    } else {
        t = synthForDeclaration(decl->init, decl->name, decl->nameSpan);
    }
    if (!sym) return;
    sym->type = t;
    sym->readOnly = decl->storage != Storage::Var || (readOnlyReason(decl->init) && t->isModifiableHeap());

    if (decl->storage == Storage::Const && !t->isError()) {
        auto define = topLevel ? defines_.find(decl->name) : defines_.end();
        std::optional<ConstValue> v =
            define != defines_.end() ? defineValue(decl, t, define->second) : computeConst(decl->init, t, decl->name);
        if (define != defines_.end()) definesUsed_.insert(decl->name);
        if (v) constValues_[sym] = *v;
    }
}

void TypeChecker::checkCompoundAssign(AssignStmt* assign) {
    std::string op = std::string(binaryOpSpelling(*assign->op)) + "=";
    Expr* target = assign->target;
    const Type* t = synth(target);
    if (t->isError()) {
        synth(assign->value);
        return;
    }
    // The target must be modifiable, exactly as for `=`.
    if (auto* member = dyn_cast<MemberExpr>(target); member && !member->staticMember) {
        requireModifiable(member->base, "modified", target->span);
    } else if (auto* index = dyn_cast<IndexExpr>(target)) {
        if (index->base->type && index->base->type->is(TypeKind::Tuple)) {
            synth(assign->value);
            diags_.error(target->span, "tuple elements can't be changed")
                .help("build a new tuple instead, like `p = (p[0] + 1, p[1])`");
            return;
        }
        if (index->base->type && index->base->type->is(TypeKind::String)) {
            synth(assign->value);
            diags_.error(target->span, "strings can't be modified")
                .help("build a new string instead, e.g. with `+` or slicing");
            return;
        }
        requireModifiable(index->base, "modified", target->span);
    }

    // `xs += ys` appends to the list in place, so it modifies `xs` (and anything sharing it).
    if (t->is(TypeKind::List) && *assign->op == BinaryOp::Add) {
        checkExpr(assign->value, types_.view(t->elem), "the right side of `+=`");
        requireModifiable(target, "extended with `+=`", target->span);
        if (t->elem->isModifiableHeap())
            if (auto reason = readOnlyReason(assign->value))
                diags_
                    .error(assign->value->span, *reason + ", so its elements can't be added to a list that allows "
                                                          "modification")
                    .help("use `copy(" + std::string(sources_.text(assign->value->span)) + ")` instead");
        return;
    }

    // Everything else means `target = target op value`, so a name must be reassignable.
    if (auto* name = dyn_cast<NameExpr>(target); name && name->symbol) {
        Symbol* sym = name->symbol;
        std::string n = quoted(sym->name);
        std::optional<std::string> reason;
        if (sym->kind == SymbolKind::Param && sym->name == "self")
            reason = "`self` can't be reassigned";
        else if (sym->storage == Storage::Const)
            reason = n + " is a constant and can't be reassigned";
        else if (sym->storage == Storage::Final)
            reason = n + " is final and can't be reassigned";
        else if (sym->kind == SymbolKind::Param && sym->paramMode == ParamMode::Final)
            reason = n + " is a `final` parameter and can't be reassigned";
        if (reason) {
            auto d = diags_.error(name->span, *reason);
            noteDeclaredHere(d, sym);
        }
    }
    BinaryExpr combined(assign->span, *assign->op, target, assign->value);
    const Type* result = synthBinary(&combined);
    if (!result->isError() && !assignable(result, t))
        diags_.error(assign->span, "`" + op + "` gives " + quoted(result) + ", but " +
                                       quoted(std::string(sources_.text(target->span))) + " is " + quoted(t));
}

void TypeChecker::checkAssign(AssignStmt* assign) {
    if (assign->op) return checkCompoundAssign(assign);
    auto* name = dyn_cast<NameExpr>(assign->target);

    if (assign->declares && name) {
        const Type* t = synthForDeclaration(assign->value, name->name, name->span);
        name->type = t;
        if (Symbol* sym = assign->declared) {
            sym->type = t;
            // `y = NAMES` makes `y` read-only too, so `append(y, …)` is caught.
            sym->readOnly = readOnlyReason(assign->value).has_value() && t->isModifiableHeap();
        }
        return;
    }

    if (name) {
        Symbol* sym = name->symbol;
        if (!sym || !sym->isVariable()) {
            synth(assign->value);
            return; // the resolver reported it
        }
        const Type* t = sym->type ? sym->type : types_.errorType();
        name->type = t;
        checkExpr(assign->value, t, "the value assigned to " + quoted(name->name));
        if (!sym->readOnly) checkNoEscape(assign->value, t, "assigned to " + quoted(name->name));
        return;
    }

    // A field or element.
    if (isa<IndexExpr>(assign->target)) {
        auto* index = cast<IndexExpr>(assign->target);
        const Type* base = synth(index->base);
        if (base->is(TypeKind::Tuple)) {
            synth(index);
            synth(assign->value);
            diags_.error(assign->target->span, "tuple elements can't be changed")
                .help("build a new tuple instead, like `p = (5, p[1])`");
            return;
        }
        if (base->is(TypeKind::String)) {
            for (Expr* e : index->indices) synth(e);
            synth(assign->value);
            diags_.error(assign->target->span, "strings can't be modified")
                .help("build a new string instead, e.g. with `+` or slicing");
            assign->target->type = types_.errorType();
            return;
        }
        if (base->is(TypeKind::Class)) {
            if (const Signature* set = dunder(base, "__setitem__")) {
                requireModifiable(index->base, "modified", assign->target->span);
                if (set->params.size() == 2 && index->indices.size() == 1) {
                    checkExpr(index->indices[0], set->params[0], "the index");
                    checkExpr(assign->value, set->params[1], "the assigned value");
                }
                assign->target->type = set->params.size() == 2 ? set->params[1] : types_.errorType();
                return;
            }
        }
    }
    const Type* t = synth(assign->target);
    if (auto* member = dyn_cast<MemberExpr>(assign->target)) {
        if (!member->staticMember) requireModifiable(member->base, "modified", member->span);
    } else if (auto* index = dyn_cast<IndexExpr>(assign->target)) {
        requireModifiable(index->base, "modified", index->span);
    } else if (!t->isError()) {
        diags_.error(assign->target->span, "can't assign to this expression");
    }
    checkExpr(assign->value, t, "the assigned value");
    checkNoEscape(assign->value, t, "stored here");
}

void TypeChecker::checkNoEscape(Expr* value, const Type* slot, const std::string& where) {
    if (!slot || !slot->isModifiableHeap()) return;
    if (auto reason = readOnlyReason(value))
        diags_.error(value->span, *reason + ", so it can't be " + where + ", where it could be modified")
            .help("use `copy(" + std::string(sources_.text(value->span)) + ")` instead");
}

void TypeChecker::checkReturn(ReturnStmt* ret) {
    const Type* expected = fn_.ret ? fn_.ret : types_.voidType();
    std::string fnName = fn_.fn ? quoted(fn_.fn->name) : "this function";
    if (!ret->value) {
        if (!expected->is(TypeKind::Void) && !expected->isError())
            diags_.error(ret->span, fnName + " must return " + quoted(expected) + ", so `return` needs a value");
        return;
    }
    if (expected->is(TypeKind::Void)) {
        const Type* t = synth(ret->value);
        if (fn_.fn && !fn_.fn->returnType && !t->isError() && !t->is(TypeKind::Void)) {
            diags_.error(ret->value->span, fnName + " has no return type, so `return` can't have a value")
                .help("say what it returns after the parameters: `-> " + t->str() + "`");
            return;
        }
        diags_.error(ret->value->span, fnName + " returns `void`, so `return` can't have a value")
            .help("change the return type to the value's type, or remove the value");
        return;
    }
    checkExpr(ret->value, expected, "the return value of " + fnName);
    checkNoEscape(ret->value, expected, "returned");
}

void TypeChecker::checkFor(ForStmt* loop) {
    // `enumerate(xs)` gives (index, element) pairs; everything else gives one value.
    auto* call = dyn_cast<CallExpr>(loop->iterable);
    auto* callee = call ? dyn_cast<NameExpr>(call->callee) : nullptr;
    bool isEnumerate =
        callee && callee->symbol && callee->symbol->kind == SymbolKind::BuiltinFunction && callee->name == "enumerate";
    // `m.items()` gives (key, value) pairs.
    auto* method = call ? dyn_cast<MemberExpr>(call->callee) : nullptr;
    bool isItems = method && method->member == "items";

    const Type* t;
    {
        llvm::SaveAndRestore<const Expr*> allowed(forIterable_, loop->iterable);
        t = synth(loop->iterable);
    }

    const Type* elem = types_.errorType();
    Expr* source = loop->iterable;
    isItems = isItems && t->is(TypeKind::Map);
    if (isEnumerate) {
        source = call->args.empty() ? nullptr : call->args[0].value;
        elem = t; // synthBuiltinCall returns the element type for enumerate
    } else if (isItems) {
        source = method->base;
        elem = t->elem;
    } else if (t->is(TypeKind::Map)) {
        elem = t->key;
    } else if (t->is(TypeKind::Set)) {
        elem = t->elem;
    } else if (t->is(TypeKind::List) || t->is(TypeKind::View) || t->is(TypeKind::Channel)) {
        elem = t->elem;
    } else if (t->is(TypeKind::String)) {
        elem = types_.stringType();
    } else if (t->is(TypeKind::Range)) {
        elem = types_.intType();
    } else if (!t->isError()) {
        auto d = diags_.error(loop->iterable->span, "can't loop over " + quoted(t));
        if (t->is(TypeKind::Optional))
            d.help("use `match` to get the value out of the optional first");
        else if (t->isInteger())
            d.help("to count, write `for i in range(n):`");
    }

    std::vector<const Type*> bindingTypes;
    if (isEnumerate)
        bindingTypes = {types_.intType(), elem};
    else if (isItems)
        bindingTypes = {t->key, elem};
    else
        bindingTypes = {elem};
    if ((isEnumerate || isItems) && loop->bindings.size() == 1) { // the pair as one tuple
        bindingTypes = {types_.tuple(bindingTypes)};
        loop->pairAsTuple = true;
    } else if (!isEnumerate && !isItems && elem->is(TypeKind::Tuple) && loop->bindings.size() > 1) {
        if (loop->bindings.size() != elem->elems.size()) {
            diags_.error(loop->bindings[0].nameSpan,
                         "each element is " + quoted(elem) + ", with " + std::to_string(elem->elems.size()) +
                             " values, but there are " + std::to_string(loop->bindings.size()) + " loop variables");
            bindingTypes = std::vector<const Type*>(loop->bindings.size(), types_.errorType());
        } else {
            bindingTypes = elem->elems;
        }
        loop->unpacks = true;
        for (ForBinding& b : loop->bindings)
            if (b.isRef)
                diags_.error(b.nameSpan, "`ref` can't unpack a tuple: its elements can't be changed")
                    .help("loop with `for ref p in ...` and build a new tuple");
    }

    if (loop->bindings.size() != bindingTypes.size() && !t->isError()) {
        if (isEnumerate)
            diags_.error(loop->span, "`enumerate` gives two values; write `for i, x in enumerate(...)`");
        else if (isItems)
            diags_.error(loop->span, "`items()` gives two values; write `for k, v in m.items():`");
        else if (t->is(TypeKind::Map))
            diags_.error(loop->bindings[1].nameSpan, "looping over a map gives its keys, so it needs one loop variable")
                .help("to get the values too, write `for k, v in " + std::string(sources_.text(loop->iterable->span)) +
                      ".items():`");
        else
            diags_
                .error(loop->bindings[1].nameSpan, "this loop gives one value per step, so it needs one loop variable")
                .help("to get indices too, write `for i, x in enumerate(...)`");
    }

    bool sourceReadOnly = source && readOnlyReason(source).has_value();
    for (size_t k = 0; k < loop->bindings.size(); ++k) {
        ForBinding& b = loop->bindings[k];
        const Type* bt = k < bindingTypes.size() ? bindingTypes[k] : types_.errorType();
        if (b.type) {
            const Type* declared = typeFrom(b.type);
            if (!bt->isError() && !declared->isError() && declared != bt)
                diags_.error(b.type->span,
                             "the loop gives " + quoted(bt) + " values, but this says " + quoted(declared));
            if (!declared->isError()) bt = declared;
        }
        if (b.isRef) {
            bool elementBinding = !isEnumerate || k == 1;
            Expr* refSource = source;
            if (!elementBinding || !refSource ||
                !(synth(refSource)->is(TypeKind::List) || synth(refSource)->is(TypeKind::View))) {
                diags_.error(b.nameSpan, "`for ref` needs a list or a view to loop over")
                    .note("`ref` lets the loop variable change the elements in place");
            } else {
                requireModifiable(refSource, "modified through `for ref`", b.nameSpan);
            }
        }
        if (b.symbol) {
            b.symbol->type = bt;
            // A map's keys can never be modified in place (they're numbers and strings), only its values.
            bool isElement = isItems ? k == 1 : (!isEnumerate || k == 1);
            b.symbol->readOnly = isElement && sourceReadOnly && (bt->isModifiableHeap() || b.isRef);
        }
    }
    checkBlock(loop->body);
}

void TypeChecker::checkMatch(MatchStmt* match) {
    const Type* subject = synth(match->subject);
    bool subjectReadOnly = readOnlyReason(match->subject).has_value();

    enum class Shape { Optional, Bool, Int, String, Class, Other } shape = Shape::Other;
    if (subject->isClass())
        shape = Shape::Class;
    else if (subject->is(TypeKind::Optional))
        shape = Shape::Optional;
    else if (subject->is(TypeKind::Bool))
        shape = Shape::Bool;
    else if (subject->isInteger())
        shape = Shape::Int;
    else if (subject->is(TypeKind::String))
        shape = Shape::String;
    else if (!subject->isError()) {
        auto d = diags_.error(match->subject->span,
                              "`match` works on `int`, `string`, `bool`, optionals and class instances, not " +
                                  quoted(subject));
        if (subject->is(TypeKind::Float)) d.help("compare floats with `if`/`elif` instead");
    }

    bool sawNone = false, sawValue = false, sawTrue = false, sawFalse = false;
    const Pattern* catchAll = nullptr;
    std::vector<std::pair<const Type*, SourceSpan>> classCases; // `case PortError:`
    std::vector<std::pair<ConstValue, SourceSpan>> seen;

    for (MatchCase& c : match->cases) {
        Pattern* p = c.pattern;
        if (catchAll) {
            diags_.warning(p->span, "this case is never reached")
                .note(catchAll->span, "this earlier case already matches everything");
        }
        if (isa<WildcardPattern>(p)) {
            catchAll = catchAll ? catchAll : p;
        } else if (isa<NonePattern>(p)) {
            if (shape != Shape::Optional && !subject->isError())
                diags_.error(p->span, "`case none` only makes sense for an optional, and this is " + quoted(subject));
            sawNone = true;
        } else if (auto* np = dyn_cast<NamePattern>(p); np && np->typeSymbol) {
            // `case PortError as e:`: instances of a class (and its subclasses).
            const Type* t = typeOfSymbol(np->typeSymbol);
            if (shape != Shape::Class) {
                if (!subject->isError())
                    diags_.error(p->span, "a class case like `case " + np->name +
                                              ":` matches class instances, and this is " + quoted(subject));
            } else if (!t->isClass()) {
                if (!t->isError()) diags_.error(p->span, quoted(t) + " isn't a class, so it can't be a case here");
            } else if (!isSubclass(t->decl, subject->decl)) {
                diags_.error(p->span, quoted(t) + " isn't " + quoted(subject) +
                                          " or a subclass of it, so this case "
                                          "never matches");
            } else {
                for (auto& [prev, at] : classCases)
                    if (isSubclass(t->decl, prev->decl)) {
                        diags_.warning(p->span, "this case is never reached")
                            .note(at, quoted(prev) + " is matched here first");
                        break;
                    }
                classCases.push_back({t, p->span});
                if (t == subject) catchAll = catchAll ? catchAll : p;
            }
            if (np->symbol) {
                np->symbol->type = t->isClass() ? t : types_.errorType();
                np->symbol->readOnly = subjectReadOnly;
            }
        } else if (auto* np = dyn_cast<NamePattern>(p)) {
            if (np->isConstant && np->symbol) {
                // `case LIMIT:` compares against a constant.
                const ConstValue* v = constValue(np->symbol);
                const Type* ct = np->symbol->type ? np->symbol->type : types_.errorType();
                if (!ct->isError() && !subject->isError() && ct != subject &&
                    !(ct->isInteger() && subject->isInteger()))
                    diags_.error(p->span,
                                 "this case is " + quoted(ct) + ", but the value being matched is " + quoted(subject));
                if (v) {
                    if (shape == Shape::Bool) (v->b ? sawTrue : sawFalse) = true;
                    for (auto& [prev, at] : seen)
                        if (prev.kind == v->kind && prev.i == v->i && prev.s == v->s && prev.b == v->b)
                            diags_.error(p->span, "this value is already handled").note(at, "by this case");
                    seen.push_back({*v, p->span});
                }
            } else {
                // A binding: matches whatever is left (for optionals: the value, unwrapped).
                const Type* bt = shape == Shape::Optional ? subject->elem : subject;
                if (np->symbol) {
                    np->symbol->type = bt;
                    np->symbol->readOnly = subjectReadOnly && bt->isModifiableHeap();
                }
                if (shape == Shape::Optional)
                    sawValue = true;
                else
                    catchAll = catchAll ? catchAll : p;
            }
        } else if (auto* lp = dyn_cast<LiteralPattern>(p)) {
            if (shape == Shape::Class) {
                synth(lp->value);
                diags_.error(p->span, "a class instance is matched by its class, like `case " +
                                          (subject->decl ? subject->decl->name : std::string("Error")) + " as x:`");
            } else if (shape == Shape::Optional) {
                synth(lp->value);
                diags_.error(p->span, "an optional is matched with `case none:` and `case name:`")
                    .help("bind the value with `case x:`, then compare `x` inside that case");
            } else if (!subject->isError() && shape != Shape::Other) {
                checkExpr(lp->value, subject, "this case");
                if (std::optional<ConstValue> v = evalConst(lp->value, false)) {
                    if (shape == Shape::Bool) (v->b ? sawTrue : sawFalse) = true;
                    for (auto& [prev, at] : seen)
                        if (prev.kind == v->kind && prev.i == v->i && prev.s == v->s && prev.b == v->b)
                            diags_.error(p->span, "this value is already handled").note(at, "by this case");
                    seen.push_back({*v, p->span});
                }
            } else {
                synth(lp->value);
            }
        }
        checkBlock(c.body);
    }

    if (subject->isError() || shape == Shape::Other) {
        exhaustiveMatches_.insert(match); // don't pile on
        return;
    }
    bool exhaustive = catchAll != nullptr;
    if (shape == Shape::Class && !exhaustive) {
        // On an `except e:` variable the cases need only cover the errors that can get there,
        // which are known once the raised errors are (TypeCheckerErrors.cpp).
        auto* name = dyn_cast<NameExpr>(match->subject);
        if (name && name->symbol && catchAllErrors_.count(name->symbol)) {
            errorMatches_[match] = classCases;
            exhaustiveMatches_.insert(match);
            return;
        }
    }
    if (shape == Shape::Bool) exhaustive = exhaustive || (sawTrue && sawFalse);
    if (shape == Shape::Optional) exhaustive = exhaustive || (sawNone && sawValue);
    if (exhaustive) {
        exhaustiveMatches_.insert(match);
        return;
    }
    auto d = diags_.error(match->span, "this `match` doesn't handle every possible " + quoted(subject) + " value");
    if (shape == Shape::Bool)
        d.help(std::string("add `case ") + (sawTrue ? "false" : "true") + ":`");
    else if (shape == Shape::Optional && !sawNone)
        d.help("add `case none:`");
    else if (shape == Shape::Optional)
        d.help("add a case for the value, like `case x:`");
    else if (shape == Shape::Class)
        d.help("add `case _:` for the other " + quoted(subject) + " values")
            .note("only a match on an `except e:` variable can list each error instead");
    else
        d.help("add `case _:` to handle the remaining values");
}

void TypeChecker::checkTry(TryStmt* stmt) {
    checkBlock(stmt->body);
    for (ExceptClause& c : stmt->excepts) {
        if (c.catchAll) { // `except e:`: its type is `Error`; the raise check works out what it can be
            if (&c != &stmt->excepts.back())
                diags_.error(c.span,
                             "`except " + c.binding + ":` catches every error, so it must be the last `except`");
            if (errorClass_) c.caught.push_back(errorClass_);
            if (c.symbol) {
                c.symbol->type = errorClass_ ? errorClass_ : types_.errorType();
                catchAllErrors_[c.symbol];
            }
            checkBlock(c.body);
            continue;
        }
        const Type* common = nullptr;
        for (TypeExpr* te : c.types) {
            const Type* t = typeFrom(te);
            if (t->isError()) {
                common = types_.errorType();
                continue;
            }
            if (!isErrorClass(t)) {
                diags_.error(te->span,
                             "`except` catches error classes (based on `Error`), but " + quoted(t) + " isn't one");
                common = types_.errorType();
                continue;
            }
            c.caught.push_back(t);
            if (!common) {
                common = t;
            } else if (!common->isError()) {
                // The binding gets the nearest shared base class.
                Symbol* a = common->decl;
                while (a && !isSubclass(t->decl, a)) a = a->base;
                common = a ? typeOfSymbol(a) : types_.errorType();
            }
        }
        if (c.symbol) c.symbol->type = common ? common : types_.errorType();
        checkBlock(c.body);
    }
    checkBlock(stmt->finallyBody);
}

void TypeChecker::checkWith(WithStmt* stmt) {
    if (stmt->isLock) { // `lock a, b:`: objects that can change
        for (WithItem& item : stmt->items) {
            const Type* t = synth(item.value);
            if (t->isError() || t->isModifiableHeap()) continue;
            diags_
                .error(item.value->span, "`lock` takes objects that can change (a class instance, list, map or "
                                         "set), but this is " +
                                             quoted(t))
                .help("values such as numbers and structs are copied, so other threads never see this one");
        }
        // `lock final xs:` holds `xs` for reading: it can't be changed through its name in the
        // block (through another name, that's a panic).
        std::vector<std::pair<Symbol*, bool>> readOnly;
        if (stmt->lockFinal)
            for (WithItem& item : stmt->items)
                if (auto* name = dyn_cast<NameExpr>(item.value); name && name->symbol) {
                    readOnly.push_back({name->symbol, name->symbol->readOnly});
                    name->symbol->readOnly = true;
                    lockFinalHeld_.push_back(name->symbol);
                }
        checkBlock(stmt->body);
        for (auto& [sym, was] : readOnly) {
            sym->readOnly = was;
            lockFinalHeld_.pop_back();
        }
        return;
    }
    for (WithItem& item : stmt->items) {
        Expr* v = item.value;
        // `with threads:` and `with perftime("label"):`
        if (auto* name = dyn_cast<NameExpr>(v);
            name && name->symbol && name->symbol->name == "threads" && name->symbol->kind == SymbolKind::BuiltinValue) {
            v->type = types_.voidType();
            if (!item.binding.empty()) diags_.error(item.bindingSpan, "`with threads` doesn't produce a value");
            continue;
        }
        const Type* t;
        {
            llvm::SaveAndRestore<const Expr*> allowed(withItem_, v);
            t = synth(v);
        }
        auto* call = dyn_cast<CallExpr>(v);
        auto* callee = call ? dyn_cast<NameExpr>(call->callee) : nullptr;
        bool isPerftime = callee && callee->symbol && callee->symbol->kind == SymbolKind::BuiltinFunction &&
                          callee->name == "perftime";
        if (isPerftime) {
            if (!item.binding.empty()) diags_.error(item.bindingSpan, "`with perftime(...)` doesn't produce a value");
            continue;
        }
        if (t->is(TypeKind::Ptr)) { // `with buf = alloc[int](n):` frees at the end of the block
            if (item.symbol) item.symbol->type = t;
            continue;
        }
        if (t->isError()) continue;
        if (t->isModifiableHeap()) {
            diags_.error(v->span, "`with` doesn't lock objects")
                .help("write `lock " + std::string(sources_.text(v->span)) + ":` to hold it for the block");
            continue;
        }
        diags_.error(v->span, "`with` takes `threads`, `perftime(\"label\")` or an allocation (`buf = alloc[T](n)`), "
                              "but this is " +
                                  quoted(t));
    }
    checkBlock(stmt->body);
}

bool TypeChecker::blockExits(const BlockStmt* block) const {
    if (!block) return false;
    for (const Stmt* s : block->stmts)
        if (alwaysExits(s)) return true;
    return false;
}

bool TypeChecker::alwaysExits(const Stmt* stmt) const {
    switch (stmt->kind()) {
    case NodeKind::ReturnStmt:
    case NodeKind::RaiseStmt: return true;
    case NodeKind::ExprStmt: {
        auto* call = dyn_cast<CallExpr>(cast<ExprStmt>(stmt)->expr);
        auto* callee = call ? dyn_cast<NameExpr>(call->callee) : nullptr;
        return callee && callee->symbol && callee->symbol->kind == SymbolKind::BuiltinFunction &&
               callee->name == "panic";
    }
    case NodeKind::Block: return blockExits(cast<BlockStmt>(stmt));
    case NodeKind::IfStmt: {
        auto* s = cast<IfStmt>(stmt);
        if (!s->elseBody || !blockExits(s->elseBody)) return false;
        for (const CondBlock& b : s->branches)
            if (!blockExits(b.body)) return false;
        return true;
    }
    case NodeKind::WhileStmt: {
        auto* s = cast<WhileStmt>(stmt);
        auto* lit = dyn_cast<BoolLiteralExpr>(s->cond);
        return lit && lit->value && !containsBreak(s->body);
    }
    case NodeKind::MatchStmt: {
        auto* s = cast<MatchStmt>(stmt);
        if (!exhaustiveMatches_.count(s)) return false;
        for (const MatchCase& c : s->cases)
            if (!blockExits(c.body)) return false;
        return !s->cases.empty();
    }
    case NodeKind::TryStmt: {
        auto* s = cast<TryStmt>(stmt);
        if (s->finallyBody && blockExits(s->finallyBody)) return true;
        if (!blockExits(s->body)) return false;
        for (const ExceptClause& c : s->excepts)
            if (!blockExits(c.body)) return false;
        return true;
    }
    case NodeKind::WithStmt: return blockExits(cast<WithStmt>(stmt)->body);
    case NodeKind::RegionStmt: return blockExits(cast<RegionStmt>(stmt)->body);
    case NodeKind::UnsafeStmt: return blockExits(cast<UnsafeStmt>(stmt)->body);
    default: return false;
    }
}

} // namespace alder
