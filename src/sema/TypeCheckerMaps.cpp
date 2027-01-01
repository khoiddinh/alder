// Type checking for maps and sets: their types, literals, `in`, indexing and methods.
#include "sema/TypeChecker.h"

#include <llvm/Support/Casting.h>

using llvm::cast;
using llvm::dyn_cast;
using llvm::isa;

namespace alder {

namespace {

std::string quoted(const std::string& s) { return "`" + s + "`"; }
std::string quoted(const Type* t) { return "`" + t->str() + "`"; }

} // namespace

// ============================================================================
// Types
// ============================================================================

bool TypeChecker::checkKeyType(const Type* key, bool ordered, SourceSpan at, const std::string& what) {
    if (key->isError() || key->isNumeric() || key->is(TypeKind::String)) return true;
    if (key->is(TypeKind::Bool)) {
        if (!ordered) return true;
        diags_.error(at, "`bool` can't be " + what + " of an ordered " + (what == "a key" ? "map" : "set"))
            .note("ordered maps and sets sort by key with `<`, which only numbers and strings have");
        return false;
    }
    auto d = diags_.error(at, quoted(key) + " can't be " + what + " of a " + (what == "a key" ? "map" : "set"));
    if (key->is(TypeKind::List) || key->is(TypeKind::View) || key->isMapOrSet())
        d.note("it can change after it's stored, and then it could never be found again")
            .help("use a string or a number as the key");
    else
        d.note("keys can be numbers, `bool` and strings (and structs and tuples of them, §13)");
    return false;
}

const Type* TypeChecker::typeFromExpr(Expr* expr) {
    // A type written where an expression is parsed: `list[int]` in `list[int]()`.
    auto fail = [&](const std::string& message) {
        diags_.error(expr->span, message);
        return expr->type = types_.errorType();
    };
    auto builtinName = [](Expr* e) -> const std::string* {
        auto* n = dyn_cast<NameExpr>(e);
        return n && n->symbol && n->symbol->kind == SymbolKind::BuiltinType ? &n->name : nullptr;
    };
    if (auto* name = dyn_cast<NameExpr>(expr)) {
        if (name->bound) return expr->type = name->bound; // a type parameter, in a generic's copy
        Symbol* sym = name->symbol;
        if (!sym || !sym->isType()) return fail("expected a type here");
        if (const std::vector<TypeParam>* params = typeParamsOf(sym); params && !params->empty())
            return fail(quoted(sym->name) + " needs type arguments here, like `" + sym->name + "[" + (*params)[0].name +
                        "]`");
        if (sym->kind != SymbolKind::BuiltinType) return expr->type = typeOfSymbol(sym);
        const std::string& n = name->name;
        if (n == "int") return expr->type = types_.intType();
        if (n == "uint") return expr->type = types_.intN(64, false);
        if (n == "float") return expr->type = types_.floatType();
        if (n == "bool") return expr->type = types_.boolType();
        if (n == "string") return expr->type = types_.stringType();
        return fail(quoted(n) + " needs type arguments here, like `" + n + (n == "map" ? "[string, int]`" : "[int]`"));
    }
    if (auto* sized = dyn_cast<SizedExpr>(expr)) {
        if (sized->modifier == "?") { // `T?` as a type argument
            const Type* inner = typeFromExpr(sized->base);
            return expr->type = inner->isError() ? inner : types_.optional(inner);
        }
        const std::string* n = builtinName(sized->base);
        if (n && sized->size && (*n == "int" || *n == "uint" || *n == "float")) {
            std::optional<ConstValue> v = evalConst(sized->size, true);
            if (v && v->kind == ConstValue::Kind::Int) {
                unsigned bits = static_cast<unsigned>(v->i);
                if (*n == "float" && (bits == 32 || bits == 64)) return expr->type = types_.floatN(bits);
                if (*n != "float" && (bits == 8 || bits == 16 || bits == 32 || bits == 64))
                    return expr->type = types_.intN(bits, *n == "int");
            }
            return fail("not a valid sized type");
        }
        if (n && !sized->modifier.empty() && (*n == "map" || *n == "set"))
            return fail(quoted(*n) + " needs type arguments here, like `" + std::string(sources_.text(expr->span)) +
                        (*n == "map" ? "[string, int]`" : "[int]`"));
        return fail("expected a type here");
    }
    if (auto* index = dyn_cast<IndexExpr>(expr)) {
        Expr* base = index->base;
        std::string modifier;
        if (auto* sized = dyn_cast<SizedExpr>(base); sized && !sized->modifier.empty()) {
            modifier = sized->modifier;
            base = sized->base;
        }
        if (auto* g = dyn_cast<NameExpr>(base); g && g->symbol && modifier.empty()) {
            const std::vector<TypeParam>* params = typeParamsOf(g->symbol);
            if (params && !params->empty() && g->symbol->kind != SymbolKind::Function) {
                if (index->indices.size() != params->size())
                    return fail(quoted(g->symbol->name) + " takes " + std::to_string(params->size()) +
                                " type argument" + (params->size() == 1 ? "" : "s"));
                std::vector<const Type*> args;
                for (Expr* e : index->indices) args.push_back(typeFromExpr(e));
                return expr->type = applyTypeArgs(g->symbol, args, expr->span);
            }
        }
        const std::string* n = builtinName(base);
        if (!n || (*n != "list" && *n != "view" && *n != "map" && *n != "set" && *n != "ptr"))
            return fail("expected a type here");
        if (!modifier.empty() && *n != "map" && *n != "set")
            return fail("only `map` and `set` take `{" + modifier + "}`");
        size_t wanted = *n == "map" ? 2 : 1;
        if (index->indices.size() != wanted)
            return fail(quoted(*n) + (wanted == 2 ? " takes a key type and a value type" : " takes one type argument"));
        std::vector<const Type*> args;
        for (Expr* e : index->indices) args.push_back(typeFromExpr(e));
        for (const Type* a : args)
            if (a->isError()) return expr->type = a;
        bool ordered = modifier == "ordered";
        if (*n == "list") return expr->type = types_.list(args[0]);
        if (*n == "view") return expr->type = types_.view(args[0]);
        if (*n == "ptr") return expr->type = types_.ptr(args[0]); // `alloc[ptr[int]](n)`
        if (*n == "set") {
            checkKeyType(args[0], ordered, index->indices[0]->span, "an element");
            return expr->type = types_.set(args[0], ordered);
        }
        checkKeyType(args[0], ordered, index->indices[0]->span, "a key");
        return expr->type = types_.map(args[0], args[1], ordered);
    }
    return fail("expected a type here");
}

// ============================================================================
// Literals
// ============================================================================

const Type* TypeChecker::inferElementType(const std::vector<Expr*>& items) {
    // Like a list literal: the first item that isn't an adaptable literal decides; otherwise
    // `float` if any item is a float literal, else the first item's type.
    for (Expr* e : items)
        if (!isAdaptableLiteral(e)) return synth(e);
    for (Expr* e : items) {
        Expr* inner = e;
        if (auto* un = dyn_cast<UnaryExpr>(e)) inner = un->operand;
        if (isa<FloatLiteralExpr>(inner)) return types_.floatType();
    }
    if (isa<NoneLiteralExpr>(items[0])) {
        diags_.error(items[0]->span, "can't tell the type from `none`").help("give the variable a type");
        return types_.errorType();
    }
    return synth(items[0]);
}

void TypeChecker::checkItems(const std::vector<Expr*>& items, const Type* type, const std::string& what) {
    size_t index = 0;
    for (Expr* e : items) {
        ++index;
        if (!(e->type && !isAdaptableLiteral(e) && e->type == type)) // not already synthesized above
            checkExpr(e, type, what + " " + std::to_string(index));
        if (type->isModifiableHeap())
            if (auto reason = readOnlyReason(e))
                diags_.error(e->span, *reason + ", so it can't be put in a map that allows modification")
                    .help("put `copy(...)` of it in instead");
    }
}

const Type* TypeChecker::synthMapLiteral(MapLiteralExpr* map, const Type* expected) {
    const Type* key;
    const Type* value;
    bool ordered = false;
    if (expected) {
        key = expected->key;
        value = expected->elem;
        ordered = expected->ordered;
    } else {
        if (map->keys.empty()) {
            diags_.error(map->span, "can't tell what type of map `{}` is here")
                .help("give the variable a type, like `m: map[string, int] = {}`");
            return types_.errorType();
        }
        key = inferElementType(map->keys);
        value = inferElementType(map->values);
        if (key->is(TypeKind::Void) || value->is(TypeKind::Void)) {
            diags_.error(map->span, "a map can't hold `void`");
            return types_.errorType();
        }
        if (!checkKeyType(key, false, map->keys[0]->span, "a key")) key = types_.errorType();
    }
    checkItems(map->keys, key, "key");
    checkItems(map->values, value, "value");
    if (key->isError() || value->isError()) return types_.errorType();
    return types_.map(key, value, ordered);
}

const Type* TypeChecker::synthSetLiteral(SetLiteralExpr* set, const Type* expected) {
    const Type* elem;
    bool ordered = false;
    if (expected) {
        elem = expected->elem;
        ordered = expected->ordered;
    } else {
        elem = inferElementType(set->elements);
        if (elem->is(TypeKind::Void)) {
            diags_.error(set->span, "a set can't hold `void`");
            return types_.errorType();
        }
        if (!checkKeyType(elem, false, set->elements[0]->span, "an element")) elem = types_.errorType();
    }
    checkItems(set->elements, elem, "element");
    if (elem->isError()) return elem;
    return types_.set(elem, ordered);
}

// ============================================================================
// `in`
// ============================================================================

void TypeChecker::checkMembership(Expr* lhs, const Type* lt, Expr* rhs, const Type* rt, SourceSpan span) {
    // `x in c`: `x` must be what `c` holds (a map's keys, a set's or list's elements, or a
    // substring). `lt` is null when `lhs` hasn't been checked yet, so a literal can adapt.
    if (rt->isError()) {
        if (!lt) synth(lhs);
        return;
    }
    const Type* needed = nullptr;
    if (rt->is(TypeKind::Map))
        needed = rt->key;
    else if (rt->is(TypeKind::Set) || rt->is(TypeKind::List) || rt->is(TypeKind::View))
        needed = rt->elem;
    else if (rt->is(TypeKind::String))
        needed = rt;
    if (!needed) {
        if (!lt) synth(lhs);
        auto d =
            diags_.error(rhs->span, "`in` needs a map, set, list or string on the right, but this is " + quoted(rt));
        if (rt->is(TypeKind::Optional)) d.help("use `match` to get the value out first");
        return;
    }
    if (needed->is(TypeKind::Class) || needed->is(TypeKind::Interface) || needed->is(TypeKind::Optional)) {
        if (!lt) synth(lhs);
        diags_.error(span, "`in` can't look for " + quoted(needed) + " values: they have no `==` yet");
        return;
    }
    std::string what = rt->is(TypeKind::Map) ? "the key looked for" : "the value looked for";
    if (!lt) {
        checkExpr(lhs, needed, what);
        return;
    }
    if (!assignable(lt, needed) && !lt->isError()) reportMismatch(lhs, lt, needed, what);
    (void)span;
}

// ============================================================================
// Methods
// ============================================================================

const Type* TypeChecker::synthMapMethod(CallExpr* call, MemberExpr* callee, const Type* base) {
    const std::string& m = callee->member;
    bool isMap = base->is(TypeKind::Map);
    const Type* key = base->keyType();
    std::string kind = isMap ? "map" : "set";
    auto& args = call->args;
    auto arity = [&](size_t lo, size_t hi, const std::string& usage) {
        if (args.size() >= lo && args.size() <= hi) return true;
        for (CallArg& a : args) synth(a.value);
        diags_.error(call->span, "`" + m + "` takes " + usage);
        return false;
    };
    auto modifies = [&](const std::string& action) { requireModifiable(callee->base, action, callee->base->span); };

    // Ordered maps and sets only.
    if (m == "first" || m == "last" || m == "range") {
        if (!base->ordered) {
            for (CallArg& a : args) synth(a.value);
            diags_.error(callee->memberSpan, "`" + m + "` needs an ordered " + kind + ", but this is " + quoted(base))
                .help("declare it as `" + kind + "{ordered}[...]` to keep it sorted by key");
            return m == "range" ? types_.list(key) : key;
        }
        if (m == "range") {
            if (arity(2, 2, "the lowest key and the key to stop before: `range(lo, hi)`")) {
                checkExpr(args[0].value, key, "the lowest key");
                checkExpr(args[1].value, key, "the key to stop before");
            }
            return types_.list(key);
        }
        arity(0, 0, "no arguments");
        return key;
    }
    if (isMap) {
        if (m == "get") {
            if (!arity(1, 2, "a key, and optionally a default: `get(k)` or `get(k, default)`")) return base->elem;
            checkExpr(args[0].value, key, "the key");
            if (args.size() == 1) return types_.optional(base->elem); // `none` when missing
            checkExpr(args[1].value, base->elem, "the default");
            return base->elem;
        }
        if (m == "pop") {
            if (arity(1, 1, "the key to remove")) checkExpr(args[0].value, key, "the key");
            modifies("removed from");
            return base->elem;
        }
        if (m == "keys" || m == "values") {
            arity(0, 0, "no arguments");
            return types_.list(m == "keys" ? key : base->elem);
        }
        if (m == "items") {
            arity(0, 0, "no arguments");
            if (call != forIterable_) return types_.list(types_.tuple({key, base->elem})); // a new list
            return base;                                                                   // looped over in place
        }
    } else {
        if (m == "add" || m == "remove" || m == "discard") {
            if (arity(1, 1, "one element")) checkExpr(args[0].value, key, "the element");
            modifies(m == "add" ? "added to" : "removed from");
            return types_.voidType();
        }
        if (m == "union" || m == "intersection" || m == "difference") {
            if (arity(1, 1, "another set")) checkExpr(args[0].value, base, "the other set");
            return base; // a new set
        }
    }
    for (CallArg& a : args) synth(a.value);
    auto d = diags_.error(callee->memberSpan, quoted(base) + " has no method " + quoted(m));
    if (m == "append" && !isMap) d.help("sets use `add`");
    if (m == "len") d.help("`len` is a function, as in Python: write `len(...)`");
    return types_.errorType();
}

} // namespace alder
