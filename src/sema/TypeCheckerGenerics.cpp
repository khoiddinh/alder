// Generics (§14): constraints, substitution, inference of type arguments, and instantiation.
//
// Generic code is checked once against its constraints, with type parameters as opaque types
// (TypeKind::TypeParam). Each use with concrete type arguments makes a copy of the declaration
// (Cloner) in which the parameters are bound to those types; the copy is checked as ordinary
// code and compiled like any other declaration, so code generation never sees a type parameter.
#include "sema/Clone.h"
#include "sema/TypeChecker.h"

#include <llvm/Support/Casting.h>

#include <algorithm>

using llvm::cast;
using llvm::dyn_cast;
using llvm::dyn_cast_or_null;
using llvm::isa;

namespace alder {

namespace {

std::string quoted(const std::string& s) { return "`" + s + "`"; }
std::string quoted(const Type* t) { return "`" + t->str() + "`"; }

/// A copy's name for a message: very long ones (deeply nested type arguments) cut short.
std::string shortName(const std::string& name) { return name.size() <= 60 ? name : name.substr(0, 57) + "..."; }

std::string argList(const std::vector<const Type*>& args) {
    std::string s = "[";
    for (size_t i = 0; i < args.size(); ++i) s += (i ? ", " : "") + args[i]->str();
    return s + "]";
}

/// One of the std constraints, which built-in types implement without saying so.
bool isStdConstraint(const Symbol* iface) {
    const std::string& n = iface->name;
    auto* decl = dyn_cast_or_null<InterfaceDecl>(iface->decl);
    return iface->kind == SymbolKind::Interface && decl && decl->builtin &&
           (n == "Equatable" || n == "Comparable" || n == "Hashable" || n == "Printable" || n == "Number");
}

} // namespace

// ============================================================================
// Type parameters and their constraints
// ============================================================================

void TypeChecker::registerTypeParams(std::vector<TypeParam>& params) {
    for (TypeParam& tp : params) {
        if (!tp.symbol) continue;
        typeOfSymbol(tp.symbol);
        std::vector<Symbol*>& list = constraints_[tp.symbol];
        list.clear();
        for (TypeExpr* c : tp.constraints) {
            auto* named = dyn_cast<NamedTypeExpr>(c);
            if (!named || !named->symbol || named->symbol->kind != SymbolKind::Interface) continue;
            if (!named->args.empty()) {
                diags_.error(c->span, "a constraint can't take type arguments yet");
                continue;
            }
            list.push_back(named->symbol);
        }
    }
}

void TypeChecker::registerGenerics(ModuleNode* module) {
    for (Node* item : module->items) {
        if (auto* fn = dyn_cast<FuncDecl>(item)) {
            registerTypeParams(fn->typeParams);
        } else if (auto* cls = dyn_cast<ClassDecl>(item)) {
            registerTypeParams(cls->typeParams);
            for (FuncDecl* m : cls->methods) registerTypeParams(m->typeParams);
        } else if (auto* iface = dyn_cast<InterfaceDecl>(item)) {
            registerTypeParams(iface->typeParams);
            for (FuncDecl* m : iface->methods) registerTypeParams(m->typeParams);
        }
    }
}

void TypeChecker::resolveInterfaceArgs(ClassDecl* cls) {
    Symbol* sym = cls->symbol;
    if (!sym) return;
    for (TypeExpr* t : cls->interfaces) {
        auto* named = dyn_cast<NamedTypeExpr>(t);
        if (!named || !named->symbol || named->symbol->kind != SymbolKind::Interface) continue;
        auto it = std::find(sym->interfaces.begin(), sym->interfaces.end(), named->symbol);
        if (it == sym->interfaces.end()) continue;
        const std::vector<TypeParam>* params = typeParamsOf(named->symbol);
        if (!params || params->empty()) continue;
        const Type* type = typeFrom(named); // reports a wrong number of type arguments
        if (type->is(TypeKind::Interface) && type->elems.empty())
            *it = type->decl; // the copy for these type arguments
        else if (type->isError())
            sym->interfaces.erase(it);
        // Inside generic code (`{Container[T]}`) it stays generic; each copy of the class
        // resolves it again.
    }
}

const std::vector<Symbol*>& TypeChecker::constraintsOf(const Symbol* typeParam) const {
    static const std::vector<Symbol*> none;
    auto it = constraints_.find(typeParam);
    return it == constraints_.end() ? none : it->second;
}

const std::vector<TypeParam>* TypeChecker::typeParamsOf(const Symbol* generic) const {
    if (!generic) return nullptr;
    if (auto* cls = dyn_cast_or_null<ClassDecl>(generic->decl)) return &cls->typeParams;
    if (auto* iface = dyn_cast_or_null<InterfaceDecl>(generic->decl)) return &iface->typeParams;
    if (auto* fn = dyn_cast_or_null<FuncDecl>(generic->decl)) return &fn->typeParams;
    return nullptr;
}

// ============================================================================
// Substitution
// ============================================================================

bool TypeChecker::hasTypeParams(const Type* t) {
    if (!t) return false;
    if (t->is(TypeKind::TypeParam)) return true;
    if (hasTypeParams(t->elem) || hasTypeParams(t->key)) return true;
    return std::any_of(t->elems.begin(), t->elems.end(), [](const Type* e) { return hasTypeParams(e); });
}

const Type* TypeChecker::substitute(const Type* t, const Bindings& b) {
    if (b.empty() || !hasTypeParams(t)) return t;
    auto sub = [&](const Type* x) { return substitute(x, b); };
    switch (t->kind) {
    case TypeKind::TypeParam: {
        auto it = b.find(t->decl);
        return it == b.end() ? t : it->second;
    }
    case TypeKind::List: return types_.list(sub(t->elem));
    case TypeKind::View: return types_.view(sub(t->elem));
    case TypeKind::Ptr: return types_.ptr(sub(t->elem));
    case TypeKind::Thread: return types_.thread(sub(t->elem), t->elems);
    case TypeKind::Channel: return types_.channel(sub(t->elem));
    case TypeKind::Optional: {
        const Type* inner = sub(t->elem);
        return inner->is(TypeKind::Optional) || inner->isError() ? inner : types_.optional(inner);
    }
    case TypeKind::Map: return types_.map(sub(t->key), sub(t->elem), t->ordered);
    case TypeKind::Set: return types_.set(sub(t->elem), t->ordered);
    case TypeKind::Tuple: {
        std::vector<const Type*> elems;
        for (const Type* e : t->elems) elems.push_back(sub(e));
        return types_.tuple(elems);
    }
    case TypeKind::Class:
    case TypeKind::Interface: {
        std::vector<const Type*> args;
        for (const Type* a : t->elems) args.push_back(sub(a));
        return applyTypeArgs(t->decl, args, {});
    }
    default: return t;
    }
}

const Signature& TypeChecker::substitute(const Signature& sig, const Bindings& b) {
    if (b.empty()) return sig;
    Signature s = sig;
    for (const Type*& p : s.params) p = substitute(p, b);
    if (s.ret) s.ret = substitute(s.ret, b);
    for (const Type*& r : s.raises) r = substitute(r, b);
    substituted_.push_back(std::move(s));
    return substituted_.back();
}

TypeChecker::Bindings TypeChecker::bindingsOf(const Type* t) const {
    Bindings b;
    if (!t || !(t->is(TypeKind::Class) || t->is(TypeKind::Interface)) || t->elems.empty()) return b;
    const std::vector<TypeParam>* params = typeParamsOf(t->decl);
    if (!params) return b;
    for (size_t i = 0; i < params->size() && i < t->elems.size(); ++i) b[(*params)[i].symbol] = t->elems[i];
    return b;
}

const Signature& TypeChecker::memberSignature(const Type* base, FuncDecl* fn) {
    return substitute(signature(fn), bindingsOf(base));
}

const Type* TypeChecker::memberFieldType(const Type* base, Symbol* field) {
    return substitute(fieldType(field), bindingsOf(base));
}

const Signature* TypeChecker::constraintMethod(const Type* typeParam, const std::string& name) {
    for (Symbol* iface : constraintsOf(typeParam->decl)) {
        Symbol* m = iface->findMember(name);
        auto* fn = m && m->kind == SymbolKind::Method ? dyn_cast_or_null<FuncDecl>(m->decl) : nullptr;
        if (!fn) continue;
        Bindings b;
        if (iface->selfType) b[iface->selfType] = typeParam;
        return &substitute(signature(fn), b);
    }
    return nullptr;
}

// ============================================================================
// Constraints
// ============================================================================

bool TypeChecker::satisfies(const Type* t, Symbol* iface, std::string* why) {
    auto fail = [&](const std::string& reason) {
        if (why) *why = reason;
        return false;
    };
    if (t->isError()) return true;
    const std::string& n = iface->name;
    if (t->is(TypeKind::TypeParam)) {
        for (Symbol* c : constraintsOf(t->decl))
            if (c == iface || (n == "Equatable" && c->name == "Comparable" && isStdConstraint(c))) return true;
        return fail(quoted(t) + " isn't declared with `" + t->str() + ": " + n + "`");
    }
    if (isStdConstraint(iface)) {
        if (n == "Printable") return true; // everything can be printed
        bool known = true, ok = false;
        switch (t->kind) {
        case TypeKind::Int: ok = true; break;
        case TypeKind::Float: ok = n != "Hashable"; break;
        case TypeKind::Bool: ok = n == "Equatable" || n == "Hashable"; break;
        case TypeKind::String: ok = n != "Number"; break;
        case TypeKind::Tuple: ok = n == "Equatable" || (n == "Comparable" && orderable(t)); break;
        case TypeKind::List:
        case TypeKind::View:
        case TypeKind::Map:
        case TypeKind::Set: ok = n == "Equatable"; break;
        case TypeKind::Class:
            known = false;
            if (t->isStruct() && n == "Equatable") return true; // `==` field by field
            break;
        case TypeKind::Interface: known = false; break;
        default: break;
        }
        if (known) return ok ? true : fail(quoted(t) + " values don't support what " + quoted(n) + " provides");
    }
    if (t->is(TypeKind::Interface)) {
        if (t->decl == iface) return true;
        return fail(quoted(t) + " is a different interface");
    }
    if (!t->is(TypeKind::Class)) return fail(quoted(t) + " has no methods");
    if (implements(t->decl, iface)) return true;
    // Otherwise it's enough to have the methods (with `Self` meaning this type).
    Bindings self;
    if (iface->selfType) self[iface->selfType] = t;
    for (Symbol* req : iface->memberOrder) {
        auto* reqFn = dyn_cast_or_null<FuncDecl>(req->decl);
        if (req->kind != SymbolKind::Method || !reqFn) continue;
        Symbol* found = t->decl->findMember(req->name);
        auto* fn = found ? dyn_cast_or_null<FuncDecl>(found->decl) : nullptr;
        if (!fn || found->kind != SymbolKind::Method || fn->isStatic)
            return fail(quoted(t) + " has no method " + quoted(req->name));
        const Signature& want = substitute(signature(reqFn), self);
        const Signature& have = memberSignature(t, fn);
        if (want.params != have.params || want.ret != have.ret)
            return fail(quoted(t) + "'s " + quoted(req->name) + " doesn't have the signature " + quoted(n) + " needs");
    }
    return true;
}

bool TypeChecker::checkConstraints(const std::vector<TypeParam>& params, const std::vector<const Type*>& args,
                                   SourceSpan at, const std::string& what) {
    bool ok = true;
    for (size_t i = 0; i < params.size() && i < args.size(); ++i) {
        for (Symbol* c : constraintsOf(params[i].symbol)) {
            std::string why;
            if (satisfies(args[i], c, &why)) continue;
            diags_
                .error(at, quoted(args[i]) + " can't be " + quoted(params[i].name) + " in " + what + ": it isn't " +
                               quoted(c->name))
                .note(params[i].span, quoted(params[i].name) + " must be " + quoted(c->name))
                .help(why);
            ok = false;
        }
    }
    return ok;
}

// ============================================================================
// Instantiation
// ============================================================================

const Type* TypeChecker::applyTypeArgs(Symbol* generic, const std::vector<const Type*>& args, SourceSpan at) {
    for (const Type* a : args)
        if (a->isError()) return a;
    if (std::any_of(args.begin(), args.end(), [](const Type* a) { return hasTypeParams(a); }))
        return types_.applied(generic->kind == SymbolKind::Interface ? TypeKind::Interface : TypeKind::Class, generic,
                              args);
    Symbol* inst = instantiateType(generic, args, at);
    return inst ? typeOfSymbol(inst) : types_.errorType();
}

Symbol* TypeChecker::instantiateType(Symbol* generic, const std::vector<const Type*>& args, SourceSpan at) {
    const std::vector<TypeParam>* params = typeParamsOf(generic);
    if (!params || params->size() != args.size()) return nullptr;
    auto key = std::make_pair(static_cast<const void*>(generic->decl), args);
    if (auto it = instances_.find(key); it != instances_.end()) {
        if (auto* cls = dyn_cast<ClassDecl>(it->second)) return cls->symbol;
        return cast<InterfaceDecl>(it->second)->symbol;
    }
    std::string name = generic->name + argList(args);
    if (!ast_ || !symbolTable_) {
        diags_.error(at, "generic types can't be used here");
        return nullptr;
    }
    if (depth >= 32) {
        diags_.error(at, "using " + quoted(generic->name) + " here needs ever more copies of generic code")
            .note("starting from " + quoted(shortName(chainStart_)) +
                  ", each copy needs another with larger type arguments")
            .help("generic code can't keep using itself with growing type arguments, like `f[list[T]]` in `f[T]`");
        return nullptr;
    }
    if (!checkConstraints(*params, args, at, quoted(generic->name))) return nullptr;
    Bindings b;
    for (size_t i = 0; i < params->size(); ++i) b[(*params)[i].symbol] = args[i];
    Cloner cloner(*ast_, *symbolTable_, b);
    if (auto* cls = dyn_cast<ClassDecl>(generic->decl)) {
        ClassDecl* copy = cloner.cloneClass(cls, name);
        copy->symbol->module = generic->module; // named like the generic in the IR
        instances_[key] = copy;
        resolveInterfaceArgs(copy);
        depth_[copy] = depth + 1;
        instanceArgs_[copy->symbol] = {generic, args};
        pendingClasses_.push_back(copy);
        newItems_.push_back(copy);
        return copy->symbol;
    }
    auto* iface = cast<InterfaceDecl>(generic->decl);
    InterfaceDecl* copy = cloner.cloneInterface(iface, name);
    instances_[key] = copy;
    instanceArgs_[copy->symbol] = {generic, args};
    newItems_.push_back(copy);
    return copy->symbol;
}

FuncDecl* TypeChecker::instantiateFunction(FuncDecl* fn, const std::vector<const Type*>& args, Symbol* owner,
                                           SourceSpan at) {
    auto key = std::make_pair(static_cast<const void*>(fn), args);
    if (auto it = instances_.find(key); it != instances_.end()) return cast<FuncDecl>(it->second);
    std::string name = fn->name + argList(args);
    if (!ast_ || !symbolTable_) {
        diags_.error(at, "generic functions can't be used here");
        return nullptr;
    }
    if (depth >= 32) {
        diags_.error(at, "using " + quoted(fn->name) + " here needs ever more copies of generic code")
            .note("starting from " + quoted(shortName(chainStart_)) +
                  ", each copy needs another with larger type arguments")
            .help("generic code can't keep using itself with growing type arguments, like `f[list[T]]` in `f[T]`");
        return nullptr;
    }
    if (!checkConstraints(fn->typeParams, args, at, quoted(fn->name))) return nullptr;
    Bindings b;
    for (size_t i = 0; i < fn->typeParams.size(); ++i) b[fn->typeParams[i].symbol] = args[i];
    Cloner cloner(*ast_, *symbolTable_, b);
    FuncDecl* copy = cloner.cloneFunction(fn, name, owner);
    copy->typeParams.clear();
    copy->builtinMethod = fn->builtinMethod;
    if (copy->symbol && fn->symbol) copy->symbol->module = fn->symbol->module; // named like the generic in the IR
    instances_[key] = copy;
    depth_[copy] = depth + 1;
    signature(copy);
    pendingFunctions_.push_back({copy, owner});
    if (owner)
        newMethods_.push_back({cast<ClassDecl>(owner->decl), copy});
    else
        newItems_.push_back(copy);
    return copy;
}

void TypeChecker::checkInstances() {
    // Errors in a copy mean the generic code allowed something its type arguments don't (or
    // repeat an error already reported for the generic code, in which case they're muted).
    bool mute = diags_.hasErrors();
    while (!pendingClasses_.empty() || !pendingFunctions_.empty()) {
        Node* node;
        std::string note;
        Symbol* owner = nullptr;
        if (!pendingClasses_.empty()) {
            ClassDecl* cls = pendingClasses_.back();
            pendingClasses_.pop_back();
            node = cls;
            note = "in " + quoted(shortName(cls->name)) + ", the copy of the generic " +
                   (cls->isStruct ? "struct" : "class") + " for these type arguments";
        } else {
            auto [fn, fnOwner] = pendingFunctions_.back();
            pendingFunctions_.pop_back();
            node = fn;
            owner = fnOwner;
            note = "in " + quoted(shortName(fn->name)) + ", the copy of the generic function for these type arguments";
        }
        depth = depth_[node];
        if (depth <= 1) {
            auto* cls = dyn_cast<ClassDecl>(node);
            chainStart_ = cls ? cls->name : cast<FuncDecl>(node)->name;
        }
        diags_.beginInstance(note, mute);
        if (auto* cls = dyn_cast<ClassDecl>(node))
            checkClass(cls);
        else
            checkFunction(cast<FuncDecl>(node), owner);
        diags_.endInstance();
        depth = 0;
    }
}

// ============================================================================
// Inference
// ============================================================================

void TypeChecker::unify(const Type* pattern, const Type* actual, Bindings& b, const std::vector<TypeParam>& params,
                        std::vector<std::pair<const Symbol*, const Type*>>& conflicts) {
    if (!pattern || !actual || actual->isError()) return;
    auto same = [&](TypeKind k) { return actual->is(k); };
    switch (pattern->kind) {
    case TypeKind::TypeParam: {
        bool ours =
            std::any_of(params.begin(), params.end(), [&](const TypeParam& tp) { return tp.symbol == pattern->decl; });
        if (!ours || actual->is(TypeKind::None)) return;
        auto it = b.find(pattern->decl);
        if (it == b.end()) {
            b[pattern->decl] = actual;
        } else if (it->second != actual && !assignable(actual, it->second)) {
            if (assignable(it->second, actual))
                it->second = actual; // a base class, or an optional, covers both
            else
                conflicts.push_back({pattern->decl, actual});
        }
        return;
    }
    case TypeKind::Optional:
        if (actual->is(TypeKind::None)) return;
        return unify(pattern->elem, same(TypeKind::Optional) ? actual->elem : actual, b, params, conflicts);
    case TypeKind::View:
        if (same(TypeKind::List) || same(TypeKind::View)) unify(pattern->elem, actual->elem, b, params, conflicts);
        return;
    case TypeKind::List:
    case TypeKind::Ptr:
    case TypeKind::Thread:
    case TypeKind::Channel:
    case TypeKind::Set:
        if (same(pattern->kind)) unify(pattern->elem, actual->elem, b, params, conflicts);
        return;
    case TypeKind::Map:
        if (same(TypeKind::Map)) {
            unify(pattern->key, actual->key, b, params, conflicts);
            unify(pattern->elem, actual->elem, b, params, conflicts);
        }
        return;
    case TypeKind::Tuple:
        if (same(TypeKind::Tuple) && actual->elems.size() == pattern->elems.size())
            for (size_t i = 0; i < pattern->elems.size(); ++i)
                unify(pattern->elems[i], actual->elems[i], b, params, conflicts);
        return;
    case TypeKind::Class:
    case TypeKind::Interface: {
        if (pattern->elems.empty() || actual->kind != pattern->kind) return;
        const std::vector<const Type*>* args = nullptr;
        if (actual->decl == pattern->decl) {
            args = &actual->elems; // applied, inside generic code
        } else if (auto it = instanceArgs_.find(actual->decl);
                   it != instanceArgs_.end() && it->second.first == pattern->decl) {
            args = &it->second.second;
        }
        if (args && args->size() == pattern->elems.size())
            for (size_t i = 0; i < args->size(); ++i) unify(pattern->elems[i], (*args)[i], b, params, conflicts);
        return;
    }
    default: return;
    }
}

bool TypeChecker::inferTypeArgs(CallExpr* call, const Signature& sig, const std::vector<TypeParam>& params, Bindings& b,
                                const std::string& calleeName) {
    if (!placeArgs(call, sig, calleeName)) return false;
    std::vector<std::pair<const Symbol*, const Type*>> conflicts;
    size_t n = std::min(call->args.size(), sig.params.size());
    auto literalLike = [&](Expr* e) {
        return isAdaptableLiteral(e) || isa<NoneLiteralExpr>(e) || isa<ListLiteralExpr>(e) || isa<MapLiteralExpr>(e) ||
               isa<SetLiteralExpr>(e) || isa<TupleExpr>(e);
    };
    auto unbound = [&](const Type* t) {
        return std::any_of(params.begin(), params.end(),
                           [&](const TypeParam& tp) { return !b.count(tp.symbol) && hasTypeParams(substitute(t, b)); });
    };
    auto forget = [&] {
        for (CallArg& a : call->args) presynthesized_.erase(a.value);
    };
    bool failed = false;
    // Named values first: they say exactly what they are. Literals (`1`, `[]`, `none`) adapt,
    // so they only decide what nothing else did.
    for (size_t k = 0; k < n; ++k) {
        Expr* e = call->args[k].value;
        if (literalLike(e)) continue;
        const Type* t = synth(e);
        presynthesized_.insert(e);
        if (t->isError()) failed = true;
        unify(sig.params[k], t, b, params, conflicts);
    }
    for (size_t k = 0; k < n; ++k) {
        Expr* e = call->args[k].value;
        if (!literalLike(e) || !unbound(sig.params[k])) continue;
        if (isa<NoneLiteralExpr>(e)) continue;
        if (auto* list = dyn_cast<ListLiteralExpr>(e); list && list->elements.empty()) continue;
        if (auto* map = dyn_cast<MapLiteralExpr>(e); map && map->keys.empty()) continue;
        const Type* t = synth(e);
        presynthesized_.insert(e);
        if (t->isError()) failed = true;
        unify(sig.params[k], t, b, params, conflicts);
    }
    if (failed) {
        forget();
        return false;
    }
    for (auto& [param, type] : conflicts) {
        const Type* first = b[param];
        diags_
            .error(call->span, "the arguments of " + calleeName + " need " + quoted(param->name) + " to be both " +
                                   quoted(first) + " and " + quoted(type))
            .help("convert one of them, or write the type out: `" + std::string(sources_.text(call->callee->span)) +
                  "[" + first->str() + "](...)`");
        forget();
        return false;
    }
    for (const TypeParam& tp : params) {
        if (b.count(tp.symbol)) continue;
        diags_.error(call->span, "can't tell what " + quoted(tp.name) + " is in this call to " + calleeName)
            .help("write it out, like `" + std::string(sources_.text(call->callee->span)) + "[int](...)`");
        forget();
        return false;
    }
    return true;
}

const Type* TypeChecker::synthOnce(Expr* expr) {
    if (presynthesized_.erase(expr)) return expr->type;
    return synth(expr);
}

const Type* TypeChecker::callGeneric(CallExpr* call, FuncDecl* fn, const std::vector<TypeParam>& params,
                                     Bindings bindings, Symbol* owner, NameExpr* rename,
                                     const std::string& calleeName) {
    std::vector<const Type*> args;
    for (const TypeParam& tp : params) args.push_back(bindings.at(tp.symbol));
    const Signature& generic = signature(fn);
    if (std::any_of(args.begin(), args.end(), [](const Type* a) { return hasTypeParams(a); })) {
        // Inside generic code: checked against the substituted signature; copied later, when
        // the code around it is.
        if (!checkConstraints(params, args, call->span, calleeName)) {
            for (CallArg& a : call->args) presynthesized_.erase(a.value);
            return types_.errorType();
        }
        return checkArgs(call, substitute(generic, bindings), calleeName);
    }
    FuncDecl* inst = instantiateFunction(fn, args, owner, call->span);
    if (!inst) {
        for (CallArg& a : call->args) presynthesized_.erase(a.value);
        return types_.errorType();
    }
    if (rename) rename->symbol = inst->symbol;
    call->instance = inst;
    return checkArgs(call, signature(inst), calleeName);
}

const Type* TypeChecker::constructGeneric(CallExpr* call, Symbol* generic, std::vector<const Type*> explicitArgs) {
    const std::vector<TypeParam>& params = *typeParamsOf(generic);
    std::string what = quoted(generic->name);
    // What the arguments are checked against, in terms of the type parameters: `__init__`'s
    // parameters, or a struct's fields in order.
    Signature pattern;
    pattern.ret = types_.voidType();
    Symbol* init = generic->findMember("__init__");
    auto* initFn = init && init->kind == SymbolKind::Method ? dyn_cast_or_null<FuncDecl>(init->decl) : nullptr;
    if (initFn) {
        pattern = signature(initFn);
    } else if (generic->kind == SymbolKind::Struct) {
        for (Symbol* m : generic->memberOrder) {
            if (m->kind != SymbolKind::Field || m->isStatic) continue;
            pattern.params.push_back(fieldType(m));
            pattern.modes.push_back(ParamMode::Default);
            pattern.names.push_back(m->name);
        }
    }
    Bindings b;
    if (!explicitArgs.empty()) {
        if (explicitArgs.size() != params.size()) {
            for (CallArg& a : call->args) synth(a.value);
            diags_.error(call->callee->span, what + " takes " + std::to_string(params.size()) + " type argument" +
                                                 (params.size() == 1 ? "" : "s") + ", but " +
                                                 std::to_string(explicitArgs.size()) + " were given");
            return types_.errorType();
        }
        for (const Type* a : explicitArgs)
            if (a->isError()) {
                for (CallArg& arg : call->args) synth(arg.value);
                return a;
            }
        for (size_t i = 0; i < params.size(); ++i) b[params[i].symbol] = explicitArgs[i];
    } else if (!inferTypeArgs(call, pattern, params, b, what)) {
        return types_.errorType();
    }
    std::vector<const Type*> args;
    for (const TypeParam& tp : params) args.push_back(b.at(tp.symbol));
    const Type* type = applyTypeArgs(generic, args, call->span);
    if (type->isError()) {
        for (CallArg& a : call->args) presynthesized_.erase(a.value);
        return type;
    }
    if (!type->elems.empty()) { // inside generic code: `Stack[T]()`
        if (!checkConstraints(params, args, call->span, what)) {
            for (CallArg& a : call->args) presynthesized_.erase(a.value);
            return types_.errorType();
        }
        if (initFn || generic->kind == SymbolKind::Struct) {
            Signature sig = pattern;
            sig.minArgs = initFn ? sig.params.size() : 0;
            if (!initFn) { // fields with defaults may be left out
                size_t required = 0, i = 0;
                for (Symbol* m : generic->memberOrder) {
                    if (m->kind != SymbolKind::Field || m->isStatic) continue;
                    auto* fd = dyn_cast_or_null<FieldDecl>(m->decl);
                    ++i;
                    if (!fd || !fd->init) required = i;
                }
                sig.minArgs = required;
            }
            checkArgs(call, substitute(sig, b), what);
        } else {
            checkArgs(call, pattern, what);
        }
        return type;
    }
    // A copy: construct it like any class, through a name for the copy.
    Symbol* inst = type->decl;
    if (auto* name = dyn_cast<NameExpr>(call->callee)) {
        name->symbol = inst;
    } else {
        auto* fresh = ast_->make<NameExpr>(call->callee->span, inst->name);
        fresh->symbol = inst;
        call->callee = fresh;
    }
    return synthConstruct(call, inst);
}

} // namespace alder
