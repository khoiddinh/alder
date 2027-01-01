// Class rules checked at the class (§10): overrides, interface conformance, field defaults, and
// that `__init__` sets every field before using `self`.
#include "sema/TypeChecker.h"

#include <llvm/Support/Casting.h>

#include <algorithm>
#include <iterator>
#include <set>

using llvm::cast;
using llvm::dyn_cast;
using llvm::dyn_cast_or_null;
using llvm::isa;

namespace alder {

namespace {

std::string quoted(const std::string& s) { return "`" + s + "`"; }

/// `fn speak(self, loud: bool) -> string`, for messages.
std::string describe(const FuncDecl* fn, const Signature& sig) {
    std::string out = "fn " + fn->name + "(";
    bool first = true;
    size_t i = 0;
    for (const Param& p : fn->params) {
        if (!first) out += ", ";
        first = false;
        if (p.mode != ParamMode::Default) out += std::string(paramModeSpelling(p.mode)) + " ";
        if (p.isSelf) {
            out += "self";
            continue;
        }
        out += p.name + ": " + (i < sig.params.size() ? sig.params[i]->str() : "?");
        ++i;
    }
    out += ")";
    if (!sig.ret->is(TypeKind::Void)) out += " -> " + sig.ret->str();
    return out;
}

/// Same parameter types and modes, and the same return type.
bool sameShape(const Signature& a, const Signature& b) {
    return a.params == b.params && a.modes == b.modes && a.ret == b.ret;
}

bool hasError(const Signature& sig) {
    if (sig.ret->isError()) return true;
    return std::any_of(sig.params.begin(), sig.params.end(), [](const Type* t) { return t->isError(); });
}

} // namespace

void TypeChecker::checkClassRules(ClassDecl* cls) {
    Symbol* sym = cls->symbol;
    if (!sym) return;
    for (FuncDecl* m : cls->methods)
        if (m->name == "__del__") checkDel(cls, m);
    if (!cls->typeParams.empty()) return; // generic classes come with §14
    Symbol* base = sym->base;
    std::string kind = cls->isStruct ? "struct" : "class";

    // Fields: no clash with a base member; static ones need a default, and so does every field
    // of a class without its own `__init__`, since nothing else could set it.
    FuncDecl* init = nullptr;
    for (FuncDecl* m : cls->methods)
        if (m->name == "__init__" && !m->isStatic) init = m;
    for (FieldDecl* f : cls->fields) {
        if (!f->symbol) continue;
        if (base) {
            if (Symbol* inherited = base->findMember(f->name)) {
                diags_
                    .error(f->nameSpan, quoted(f->name) + " is already " +
                                            (inherited->kind == SymbolKind::Field ? "a field" : "a method") + " of " +
                                            quoted(inherited->owner->name))
                    .note(inherited->span, "declared here");
                continue;
            }
        }
        if (f->init) continue;
        if (f->isStatic) {
            diags_.error(f->nameSpan, "static field " + quoted(f->name) + " needs a default value")
                .help("static fields are set once, before `main`: `static " + f->name + ": ... = ...`");
        } else if (!init && !cls->isStruct) {
            diags_
                .error(f->nameSpan, quoted(f->name) + " needs a default value, since " + quoted(cls->name) +
                                        " has no `__init__` to set it")
                .help("give it a default (`" + f->name + ": ... = ...`), or add an `__init__` that sets it");
        }
    }

    // Overrides: a method with a base method's name replaces it, so it must be callable the
    // same way. (`__init__` isn't inherited that way: each class has its own.)
    for (FuncDecl* m : cls->methods) {
        if (!base || !m->symbol || m->name == "__init__") continue;
        Symbol* inherited = base->findMember(m->name);
        if (!inherited) continue;
        if (inherited->kind == SymbolKind::Field) {
            diags_
                .error(m->nameSpan, quoted(m->name) + " is a field of " + quoted(inherited->owner->name) +
                                        ", so it can't also be a method")
                .note(inherited->span, "declared here");
            continue;
        }
        auto* baseFn = dyn_cast_or_null<FuncDecl>(inherited->decl);
        if (!baseFn) continue;
        if (m->isStatic || baseFn->isStatic) {
            diags_
                .error(m->nameSpan, quoted(m->name) + " is a" + (baseFn->isStatic ? " static" : "n instance") +
                                        " method in " + quoted(inherited->owner->name) + ", so it can't be " +
                                        (m->isStatic ? "static" : "an instance method") + " here")
                .note(baseFn->nameSpan, "declared here");
            continue;
        }
        const Signature& mine = signature(m);
        const Signature& theirs = signature(baseFn);
        if (hasError(mine) || hasError(theirs)) continue;
        if (!sameShape(mine, theirs) || mine.selfMode != theirs.selfMode)
            diags_
                .error(m->nameSpan, quoted(m->name) + " overrides the method in " + quoted(inherited->owner->name) +
                                        ", so it must have the same signature")
                .note(baseFn->nameSpan, "the base method is `" + describe(baseFn, theirs) + "`")
                .help("this one is `" + describe(m, mine) + "`; give it another name if it's a different method");
        else {
            checkSameParams(m, mine, baseFn, theirs, "the method it overrides in " + quoted(inherited->owner->name));
            checkRaisesSubset(m, mine, baseFn, theirs, "the method it overrides in " + quoted(inherited->owner->name));
        }
    }

    // Interfaces: every method, with the interface's signature, here or in a base class.
    for (size_t k = 0; k < sym->interfaces.size(); ++k) {
        Symbol* iface = sym->interfaces[k];
        auto* idecl = dyn_cast_or_null<InterfaceDecl>(iface->decl);
        if (!idecl || !idecl->typeParams.empty()) continue;
        SourceSpan at = k < cls->interfaces.size() ? cls->interfaces[k]->span : cls->nameSpan;
        Bindings selfIs; // `Self` in the interface is this class
        if (iface->selfType) selfIs[iface->selfType] = typeOfSymbol(sym);
        for (FuncDecl* req : idecl->methods) {
            const Signature& wanted = substitute(signature(req), selfIs);
            Symbol* found = sym->findMember(req->name);
            auto* fn = found ? dyn_cast_or_null<FuncDecl>(found->decl) : nullptr;
            if (!fn || found->kind != SymbolKind::Method || fn->isStatic) {
                auto d = diags_.error(at, quoted(cls->name) + " doesn't implement " + quoted(req->name) + " from " +
                                              quoted(iface->name));
                d.note(req->nameSpan, "required as `" + describe(req, wanted) + "`");
                if (found) d.note(found->span, "this " + quoted(req->name) + " isn't an instance method");
                continue;
            }
            if (fn->implicitFrom) continue; // left for the subclasses, with the interface's signature
            const Signature& have = signature(fn);
            if (hasError(have) || hasError(wanted)) continue;
            // A `final self` in the interface promises callers the object won't change.
            bool selfOk = wanted.selfMode != ParamMode::Final || have.selfMode == ParamMode::Final;
            if (!sameShape(have, wanted) || !selfOk)
                diags_.error(fn->nameSpan, quoted(req->name) + " doesn't match its signature in " + quoted(iface->name))
                    .note(req->nameSpan, "the interface wants `" + describe(req, wanted) + "`")
                    .help("this one is `" + describe(fn, have) + "`");
            else {
                checkSameParams(fn, have, req, wanted, quoted(iface->name) + "'s " + quoted(req->name));
                checkRaisesSubset(fn, have, req, wanted, quoted(iface->name) + "'s " + quoted(req->name));
            }
        }
    }

    // Operators are called where no `try` can mark them, so their methods can't raise.
    for (FuncDecl* m : cls->methods) {
        bool dunder = m->name.size() > 4 && m->name.starts_with("__") && m->name.ends_with("__");
        if (dunder && m->name != "__init__" && !m->raises.empty())
            diags_.error(m->raises[0]->span, quoted(m->name) + " can't raise errors")
                .note("it's called by an operator or a builtin, where no `try` can mark it")
                .help("raise from a named method instead, and call that with `try`");
    }

    if (init && init->isAbstract)
        diags_.error(init->nameSpan, "`__init__` needs a body")
            .note("each class has its own `__init__`, so a subclass can't provide this one");
    if (!cls->isAbstract && !cls->isStruct) checkImplementsAbstract(cls);

    if (init && init->body && init->symbol) checkInitializer(cls, init);
    (void)kind;
}

void TypeChecker::addLeftInterfaceMethods(ClassDecl* cls) {
    // An abstract class can leave some of its interfaces' methods to its subclasses. Each one
    // becomes a method of the class without a body, as if written out, so the class's own code
    // can call it (`self.name()`), its subclasses implement it as an override, and a value of
    // the class can be used as the interface.
    Symbol* sym = cls->symbol;
    if (!sym || !ast_ || !symbolTable_) return;
    for (size_t k = 0; k < sym->interfaces.size(); ++k) {
        Symbol* iface = sym->interfaces[k];
        auto* idecl = dyn_cast_or_null<InterfaceDecl>(iface->decl);
        if (!idecl || !idecl->typeParams.empty()) continue;
        for (FuncDecl* req : idecl->methods) {
            if (sym->findMember(req->name) || !req->typeParams.empty()) continue;
            if (!cls->typeParams.empty()) {
                SourceSpan at = k < cls->interfaces.size() ? cls->interfaces[k]->span : cls->nameSpan;
                diags_
                    .error(at, "generic class " + quoted(cls->name) + " leaves " + quoted(req->name) + " from " +
                                   quoted(iface->name) + " to its subclasses without declaring it")
                    .help("declare it in " + quoted(cls->name) + " without a body: `fn " + req->name + "(...)`");
                continue;
            }
            auto* fn = ast_->make<FuncDecl>(req->span, req->name, req->nameSpan);
            fn->params = req->params;
            for (Param& p : fn->params) p.symbol = symbolTable_->make(SymbolKind::Param, p.name, p.span);
            fn->returnType = req->returnType;
            fn->raises = req->raises;
            fn->isAbstract = true;
            fn->implicitFrom = idecl;
            Symbol* m = symbolTable_->make(SymbolKind::Method, req->name, req->nameSpan, fn);
            m->owner = sym;
            fn->symbol = m;
            sym->members[req->name] = m;
            sym->memberOrder.push_back(m);
            cls->methods.push_back(fn);
            Bindings selfIs; // `Self` in the interface is this class
            if (iface->selfType) selfIs[iface->selfType] = typeOfSymbol(sym);
            Signature sig = substitute(signature(req), selfIs);
            sig.decl = fn;
            signatures_[fn] = std::move(sig);
        }
    }
}

void TypeChecker::checkImplementsAbstract(ClassDecl* cls) {
    // A class that can be created must have a body for every method its abstract base classes
    // left without one, and for every method of their interfaces they didn't implement.
    Symbol* sym = cls->symbol;
    struct Owed {
        std::string name;
        SourceSpan declared;
        std::string from; // where it comes from, for the note
    };
    std::vector<Owed> owed;
    std::unordered_set<std::string> seen;
    auto missing = [&](const std::string& name) {
        Symbol* found = sym->findMember(name);
        auto* fn = found ? dyn_cast_or_null<FuncDecl>(found->decl) : nullptr;
        return !fn || fn->isAbstract;
    };
    for (Symbol* a = sym->base; a; a = a->base) {
        auto* decl = dyn_cast_or_null<ClassDecl>(a->decl);
        if (!decl || !decl->isAbstract) continue;
        for (FuncDecl* m : decl->methods)
            if (m->isAbstract && !m->isStatic && seen.insert(m->name).second && missing(m->name))
                owed.push_back({m->name, m->nameSpan,
                                m->implicitFrom
                                    ? quoted(m->implicitFrom->name) + ", which " + quoted(a->name) + " implements"
                                    : quoted(a->name)});
        for (Symbol* iface : a->interfaces) {
            auto* idecl = dyn_cast_or_null<InterfaceDecl>(iface->decl);
            if (!idecl || !idecl->typeParams.empty()) continue;
            for (FuncDecl* req : idecl->methods)
                if (seen.insert(req->name).second && missing(req->name))
                    owed.push_back(
                        {req->name, req->nameSpan, quoted(iface->name) + ", which " + quoted(a->name) + " implements"});
        }
    }
    if (owed.empty()) return;
    std::string names;
    for (size_t i = 0; i < owed.size(); ++i)
        names += (i ? (i + 1 == owed.size() ? " and " : ", ") : "") + quoted(owed[i].name);
    auto d = diags_.error(cls->nameSpan, quoted(cls->name) + " doesn't implement " + names +
                                             (owed.size() == 1 ? ", which has" : ", which have") + " no body");
    for (const Owed& o : owed) d.note(o.declared, quoted(o.name) + " is declared without a body in " + o.from);
    d.help("implement " + std::string(owed.size() == 1 ? "it" : "them") + " in " + quoted(cls->name) +
           ", or declare it `abstract class " + cls->name + "`");
}

void TypeChecker::checkSameParams(FuncDecl* fn, const Signature& sig, FuncDecl* other, const Signature& otherSig,
                                  const std::string& where) {
    auto defaultOf = [](const Signature& s, size_t k) { return k < s.defaults.size() ? s.defaults[k] : nullptr; };
    for (size_t k = 0; k < sig.names.size() && k < otherSig.names.size(); ++k) {
        SourceSpan at =
            k < fn->params.size() ? fn->params[k + (fn->params.size() - sig.names.size())].span : fn->nameSpan;
        if (sig.names[k] != otherSig.names[k]) {
            diags_
                .error(at, "this parameter is " + quoted(sig.names[k]) + ", but it's " + quoted(otherSig.names[k]) +
                               " in " + where)
                .note(other->nameSpan, "declared here")
                .help("use the same name: a call can name it (`" + otherSig.names[k] + "=...`) through either");
            continue;
        }
        Expr* mine = defaultOf(sig, k);
        Expr* theirs = defaultOf(otherSig, k);
        if (!mine && !theirs) continue;
        bool same = false;
        if (mine && theirs) {
            std::optional<ConstValue> a = evalConst(mine, false), b = evalConst(theirs, false);
            same = a && b ? a->str() == b->str() : sources_.text(mine->span) == sources_.text(theirs->span);
        }
        if (same) continue;
        auto text = [&](Expr* e) { return "`" + std::string(sources_.text(e->span)) + "`"; };
        std::string what =
            !mine ? quoted(sig.names[k]) + " has no default here, but " + text(theirs) + " in " + where
            : !theirs
                ? quoted(sig.names[k]) + "'s default is " + text(mine) + " here, but it has none in " + where
                : quoted(sig.names[k]) + "'s default is " + text(mine) + " here, but " + text(theirs) + " in " + where;
        diags_.error(mine ? mine->span : at, what)
            .note(other->nameSpan, "declared here")
            .note("a call through either type would otherwise get a different value")
            .help(theirs ? "write `" + sig.names[k] + ": ... = " + std::string(sources_.text(theirs->span)) + "`"
                         : "remove the default, or add it to " + where + " too");
    }
}

void TypeChecker::checkDel(ClassDecl* cls, FuncDecl* del) {
    if (cls->isStruct) {
        diags_.error(del->nameSpan, "a struct can't have `__del__`")
            .note("a struct is a value, copied freely: there's no one moment it stops being used")
            .help("make it a class to run code when it's freed");
        return;
    }
    if (del->isStatic) {
        diags_.error(del->nameSpan, "`__del__` runs on an object, so it can't be static");
        return;
    }
    const Signature& sig = signature(del);
    if (!sig.params.empty() || (sig.ret && !sig.ret->isError() && !sig.ret->is(TypeKind::Void)))
        diags_.error(del->nameSpan, "`__del__` takes only `self` and returns nothing")
            .help("write `fn __del__(self):`");
    // A class that frees raw memory in `__del__` would free it twice if copied field by field.
    Symbol* sym = cls->symbol;
    Symbol* copyFn = sym->findMember("__copy__");
    if (!copyFn || copyFn->kind != SymbolKind::Method)
        for (const Symbol* c = sym; c; c = c->base)
            for (auto& [name, member] : c->members)
                if (member->kind == SymbolKind::Field && !member->isStatic && member->type &&
                    (member->type->is(TypeKind::Ptr) ||
                     (member->type->is(TypeKind::Optional) && member->type->elem->is(TypeKind::Ptr)))) {
                    diags_
                        .error(del->nameSpan, quoted(cls->name) + " has a `ptr` field and a `__del__`, so it needs a "
                                                                  "`__copy__`")
                        .note(member->span, "a copy would hold the same pointer as the original, and both "
                                            "`__del__`s would run on it")
                        .help("define `fn __copy__(final self) -> " + cls->name +
                              ":` to give the copy memory of its own (or to panic if copying makes no sense)");
                    return;
                }
}

void TypeChecker::checkRaisesSubset(FuncDecl* fn, const Signature& sig, FuncDecl* base, const Signature& baseSig,
                                    const std::string& what) {
    // Callers of the base method handle only what it lists.
    for (size_t i = 0; i < sig.raises.size(); ++i) {
        const Type* e = sig.raises[i];
        if (coveredBy(e, baseSig.raises)) continue;
        SourceSpan at = i < fn->raises.size() ? fn->raises[i]->span : fn->nameSpan;
        auto d =
            diags_.error(at, quoted(fn->name) + " can't raise " + quoted(e->str()) + ": " + what +
                                 (baseSig.raises.empty() ? " doesn't raise anything" : " doesn't list it in `raises`"));
        d.note(base->nameSpan, "declared here");
        d.help("an override may raise the same errors as the method it replaces, or fewer");
    }
}

// ============================================================================
// `__init__`: every field set before `self` is used
// ============================================================================

namespace {

/// What's known to be done at one point of `__init__`.
struct InitState {
    std::set<const Symbol*> assigned; // own fields set on every path here
    bool superCalled = false;
    bool unreachable = false; // after return, raise, break or continue

    /// Where two paths join: what's done on both.
    static InitState join(const InitState& a, const InitState& b) {
        if (a.unreachable) return b;
        if (b.unreachable) return a;
        InitState out;
        std::set_intersection(a.assigned.begin(), a.assigned.end(), b.assigned.begin(), b.assigned.end(),
                              std::inserter(out.assigned, out.assigned.begin()));
        out.superCalled = a.superCalled && b.superCalled;
        return out;
    }
};

} // namespace

void TypeChecker::checkInitializer(ClassDecl* cls, FuncDecl* init) {
    Symbol* sym = cls->symbol;
    const Symbol* self = nullptr;
    for (const Param& p : init->params)
        if (p.isSelf) self = p.symbol;
    if (!self) return;

    std::vector<const Symbol*> required; // own fields without a default
    for (FieldDecl* f : cls->fields)
        if (f->symbol && !f->isStatic && !f->init) required.push_back(f->symbol);
    Symbol* baseInit = sym->base ? sym->base->findMember("__init__") : nullptr;
    bool needsSuper = baseInit && baseInit->kind == SymbolKind::Method;
    bool reported = false; // one "used too early" error is enough

    auto missing = [&](const InitState& s) {
        std::vector<std::string> out;
        if (needsSuper && !s.superCalled) out.push_back("`super().__init__(...)` isn't called");
        for (const Symbol* f : required)
            if (!s.assigned.count(f)) out.push_back(quoted("self." + f->name) + " isn't set");
        return out;
    };
    auto complete = [&](const InitState& s) { return missing(s).empty(); };
    auto isSelf = [&](const Expr* e) {
        auto* name = dyn_cast<NameExpr>(e);
        return name && name->symbol == self;
    };
    auto isSuperInit = [&](const CallExpr* call) {
        auto* m = dyn_cast<MemberExpr>(call->callee);
        auto* inner = m ? dyn_cast<CallExpr>(m->base) : nullptr;
        auto* name = inner ? dyn_cast<NameExpr>(inner->callee) : nullptr;
        return name && name->name == "super" && m->member == "__init__";
    };
    auto tooEarly = [&](SourceSpan at, const std::string& what, const InitState& s) {
        if (reported) return;
        reported = true;
        auto d = diags_.error(at, what + " before all of `self`'s fields are set");
        for (const std::string& m : missing(s)) d.note(m + " yet");
        d.help("set every field first: until then, `self` may only be assigned to (`self.x = ...`)");
    };

    // Reading an expression: `self.f` needs `f` set; any other use of `self` needs everything.
    std::function<void(Expr*, InitState&)> use = [&](Expr* e, InitState& s) {
        if (!e || s.unreachable) return;
        if (auto* call = dyn_cast<CallExpr>(e)) {
            if (isSuperInit(call)) {
                for (CallArg& a : call->args) use(a.value, s);
                s.superCalled = true;
                return;
            }
            auto* m = dyn_cast<MemberExpr>(call->callee);
            auto* inner = m ? dyn_cast<CallExpr>(m->base) : nullptr;
            auto* superName = inner ? dyn_cast<NameExpr>(inner->callee) : nullptr;
            if ((m && isSelf(m->base)) || (superName && superName->name == "super")) {
                if (!complete(s)) tooEarly(call->callee->span, "a method is called on `self`", s);
                for (CallArg& a : call->args) use(a.value, s);
                return;
            }
        }
        if (auto* m = dyn_cast<MemberExpr>(e); m && isSelf(m->base)) {
            Symbol* field = sym->findMember(m->member);
            if (!field || field->kind != SymbolKind::Field) return; // reported elsewhere
            if (field->owner == sym) {
                bool isRequired = std::find(required.begin(), required.end(), field) != required.end();
                if (isRequired && !s.assigned.count(field) && !reported) {
                    reported = true;
                    diags_.error(m->span, quoted("self." + m->member) + " is read before it's set")
                        .help("assign it first, or give the field a default value");
                }
            } else if (needsSuper && !s.superCalled && !reported) {
                reported = true;
                diags_.error(m->span, quoted("self." + m->member) + " is used before `super().__init__(...)`")
                    .note(quoted(m->member) + " belongs to " + quoted(field->owner->name) +
                          ", whose `__init__` sets it")
                    .help("call `super().__init__(...)` first");
            }
            return;
        }
        if (isSelf(e)) {
            if (!complete(s)) tooEarly(e->span, "`self` is used", s);
            return;
        }
        forEachChild(e, [&](Expr* child) { use(child, s); });
    };

    std::function<void(BlockStmt*, InitState&)> block;
    std::function<void(Stmt*, InitState&)> stmt = [&](Stmt* st, InitState& s) {
        if (s.unreachable) return;
        switch (st->kind()) {
        case NodeKind::ExprStmt: use(cast<ExprStmt>(st)->expr, s); return;
        case NodeKind::VarDeclStmt: use(cast<VarDeclStmt>(st)->init, s); return;
        case NodeKind::AssignStmt: {
            auto* a = cast<AssignStmt>(st);
            use(a->value, s);
            auto* m = dyn_cast<MemberExpr>(a->target);
            if (m && isSelf(m->base)) {
                Symbol* field = sym->findMember(m->member);
                if (a->op)
                    use(a->target, s); // `self.x += 1` reads it
                else if (field && field->owner != sym && field->kind == SymbolKind::Field && needsSuper &&
                         !s.superCalled)
                    use(a->target, s); // a base field before the base `__init__` ran
                if (field && field->owner == sym) s.assigned.insert(field);
                return;
            }
            use(a->target, s);
            return;
        }
        case NodeKind::IfStmt: {
            auto* i = cast<IfStmt>(st);
            InitState out;
            out.unreachable = true;
            InitState rest = s;
            for (CondBlock& b : i->branches) {
                use(b.cond, rest);
                InitState branch = rest;
                block(b.body, branch);
                out = InitState::join(out, branch);
            }
            if (i->elseBody) block(i->elseBody, rest);
            s = InitState::join(out, rest);
            return;
        }
        case NodeKind::WhileStmt: {
            auto* w = cast<WhileStmt>(st);
            use(w->cond, s);
            InitState body = s; // may run no times: nothing it sets counts afterwards
            block(w->body, body);
            return;
        }
        case NodeKind::ForStmt: {
            auto* f = cast<ForStmt>(st);
            use(f->iterable, s);
            InitState body = s;
            block(f->body, body);
            return;
        }
        case NodeKind::MatchStmt: {
            auto* m = cast<MatchStmt>(st);
            use(m->subject, s);
            InitState out;
            out.unreachable = true;
            for (MatchCase& c : m->cases) {
                InitState branch = s;
                block(c.body, branch);
                out = InitState::join(out, branch);
            }
            s = exhaustiveMatches_.count(m) ? out : InitState::join(out, s);
            return;
        }
        case NodeKind::ReturnStmt:
            if (!complete(s) && !reported) {
                reported = true;
                auto d = diags_.error(st->span, "`__init__` returns before all of `self`'s fields are set");
                for (const std::string& m : missing(s)) d.note(m + " on this path");
            }
            s.unreachable = true;
            return;
        case NodeKind::RaiseStmt:
            use(cast<RaiseStmt>(st)->value, s);
            s.unreachable = true;
            return;
        case NodeKind::BreakStmt:
        case NodeKind::ContinueStmt: s.unreachable = true; return;
        case NodeKind::AssertStmt:
            use(cast<AssertStmt>(st)->cond, s);
            use(cast<AssertStmt>(st)->message, s);
            return;
        case NodeKind::TryStmt: {
            auto* t = cast<TryStmt>(st);
            InitState body = s;
            block(t->body, body);
            InitState out = body;
            for (ExceptClause& e : t->excepts) {
                InitState handler = s; // the error may come before anything in the body ran
                block(e.body, handler);
                out = InitState::join(out, handler);
            }
            s = out;
            if (t->finallyBody) block(t->finallyBody, s);
            return;
        }
        case NodeKind::WithStmt: {
            auto* w = cast<WithStmt>(st);
            for (WithItem& item : w->items) use(item.value, s);
            block(w->body, s);
            return;
        }
        case NodeKind::RegionStmt: block(cast<RegionStmt>(st)->body, s); return;
        case NodeKind::UnsafeStmt: block(cast<UnsafeStmt>(st)->body, s); return;
        case NodeKind::Block: block(cast<BlockStmt>(st), s); return;
        default: return;
        }
    };
    block = [&](BlockStmt* b, InitState& s) {
        if (!b) return;
        for (Stmt* st : b->stmts) stmt(st, s);
    };

    InitState state;
    block(init->body, state);
    if (!state.unreachable && !complete(state) && !reported) {
        auto d = diags_.error(init->nameSpan, "`__init__` doesn't set every field of " + quoted(cls->name));
        for (const std::string& m : missing(state)) d.note(m + " on every path");
        d.help("assign each field in `__init__`, or give it a default value in the class");
    }
}

} // namespace alder
