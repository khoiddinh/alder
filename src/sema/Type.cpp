#include "sema/Type.h"

#include "sema/Symbol.h"

#include <algorithm>

namespace alder {

bool Type::isStruct() const { return kind == TypeKind::Class && decl && decl->kind == SymbolKind::Struct; }

bool Type::isClass() const { return kind == TypeKind::Class && decl && decl->kind == SymbolKind::Class; }

bool Type::isModifiableHeap() const {
    return kind == TypeKind::List || kind == TypeKind::View || kind == TypeKind::Map || kind == TypeKind::Set ||
           kind == TypeKind::Interface || isClass() ||
           kind == TypeKind::TypeParam || // generic code is checked for every type it could be
           ((kind == TypeKind::Class || kind == TypeKind::Tuple) && !elems.empty() &&
            std::any_of(elems.begin(), elems.end(), [](const Type* e) { return e->isModifiableHeap(); }));
}

std::string Type::str() const {
    switch (kind) {
    case TypeKind::Int:
        if (isSigned && bits == 64) return "int";
        return std::string(isSigned ? "int{" : "uint{") + std::to_string(bits) + "}";
    case TypeKind::Float: return bits == 64 ? "float" : "float{" + std::to_string(bits) + "}";
    case TypeKind::Bool: return "bool";
    case TypeKind::String: return "string";
    case TypeKind::Void: return "void";
    case TypeKind::None: return "none";
    case TypeKind::List: return "list[" + elem->str() + "]";
    case TypeKind::View: return "view[" + elem->str() + "]";
    case TypeKind::Map: return std::string(ordered ? "map{ordered}[" : "map[") + key->str() + ", " + elem->str() + "]";
    case TypeKind::Set: return std::string(ordered ? "set{ordered}[" : "set[") + elem->str() + "]";
    case TypeKind::Ptr: return "ptr[" + elem->str() + "]";
    case TypeKind::Thread: {
        std::string s = "thread[" + elem->str();
        for (size_t i = 0; i < elems.size(); ++i) s += (i ? ", " : " raises ") + elems[i]->str();
        return s + "]";
    }
    case TypeKind::Channel: return "channel[" + elem->str() + "]";
    case TypeKind::Optional: return elem->str() + "?";
    case TypeKind::Tuple: {
        std::string out = "(";
        for (size_t i = 0; i < elems.size(); ++i) out += (i ? ", " : "") + elems[i]->str();
        return out + ")";
    }
    case TypeKind::Class:
    case TypeKind::Interface: {
        if (!decl) return "?";
        if (elems.empty()) return decl->name;
        std::string s = decl->name + "[";
        for (size_t i = 0; i < elems.size(); ++i) s += (i ? ", " : "") + elems[i]->str();
        return s + "]";
    }
    case TypeKind::TypeParam: return decl ? decl->name : "?";
    case TypeKind::Range: return "range";
    case TypeKind::Error: return "<error>";
    }
    return "?";
}

TypeContext::TypeContext() {
    int64_ = intN(64, true);
    float64_ = floatN(64);
    bool_ = create(TypeKind::Bool);
    string_ = create(TypeKind::String);
    void_ = create(TypeKind::Void);
    none_ = create(TypeKind::None);
    range_ = create(TypeKind::Range);
    error_ = create(TypeKind::Error);
}

Type* TypeContext::create(TypeKind kind) {
    owned_.push_back(std::make_unique<Type>(Type::Key{}, kind));
    return owned_.back().get();
}

const Type* TypeContext::intN(unsigned bits, bool isSigned) {
    auto key = std::make_tuple(static_cast<int>(TypeKind::Int), bits, isSigned);
    if (auto it = scalars_.find(key); it != scalars_.end()) return it->second;
    Type* t = create(TypeKind::Int);
    t->bits = bits;
    t->isSigned = isSigned;
    return scalars_[key] = t;
}

const Type* TypeContext::floatN(unsigned bits) {
    auto key = std::make_tuple(static_cast<int>(TypeKind::Float), bits, true);
    if (auto it = scalars_.find(key); it != scalars_.end()) return it->second;
    Type* t = create(TypeKind::Float);
    t->bits = bits;
    return scalars_[key] = t;
}

const Type* TypeContext::wrap(TypeKind kind, const Type* elem) {
    auto key = std::make_pair(static_cast<int>(kind), elem);
    if (auto it = wrapped_.find(key); it != wrapped_.end()) return it->second;
    Type* t = create(kind);
    t->elem = elem;
    return wrapped_[key] = t;
}

const Type* TypeContext::thread(const Type* elem, const std::vector<const Type*>& errors) {
    if (elem->kind == TypeKind::Error) return elem;
    auto covers = [](const Type* by, const Type* e) { // `by` is `e` or a base class of it
        if (by == e) return true;
        if (!by->decl || !e->decl) return false;
        for (const Symbol* s = e->decl; s; s = s->base)
            if (s == by->decl) return true;
        return false;
    };
    std::vector<const Type*> kept;
    for (size_t i = 0; i < errors.size(); ++i) {
        const Type* e = errors[i];
        if (e->kind == TypeKind::Error) return e;
        bool covered = false;
        for (size_t j = 0; j < errors.size() && !covered; ++j)
            covered = j != i && covers(errors[j], e) && (errors[j] != e || j < i);
        if (!covered) kept.push_back(e);
    }
    std::sort(kept.begin(), kept.end(), [](const Type* a, const Type* b) { return a->str() < b->str(); });
    if (kept.empty()) return wrap(TypeKind::Thread, elem);
    auto key = std::make_pair(elem, kept);
    if (auto it = threads_.find(key); it != threads_.end()) return it->second;
    Type* t = create(TypeKind::Thread);
    t->elem = elem;
    t->elems = kept;
    return threads_[key] = t;
}

const Type* TypeContext::inferredThread(const Type* elem) {
    Type* t = create(TypeKind::Thread);
    t->elem = elem;
    t->inferred = true;
    return t;
}

const Type* TypeContext::optional(const Type* elem) {
    if (elem->kind == TypeKind::Optional || elem->kind == TypeKind::Error) return elem; // T?? is T?
    return wrap(TypeKind::Optional, elem);
}

const Type* TypeContext::map(const Type* key, const Type* value, bool ordered) {
    auto k = std::make_tuple(static_cast<int>(TypeKind::Map), key, value, ordered);
    if (auto it = keyed_.find(k); it != keyed_.end()) return it->second;
    Type* t = create(TypeKind::Map);
    t->key = key;
    t->elem = value;
    t->ordered = ordered;
    return keyed_[k] = t;
}

const Type* TypeContext::set(const Type* elem, bool ordered) {
    auto k = std::make_tuple(static_cast<int>(TypeKind::Set), static_cast<const Type*>(nullptr), elem, ordered);
    if (auto it = keyed_.find(k); it != keyed_.end()) return it->second;
    Type* t = create(TypeKind::Set);
    t->elem = elem;
    t->ordered = ordered;
    return keyed_[k] = t;
}

const Type* TypeContext::tuple(const std::vector<const Type*>& elems) {
    for (const Type* e : elems)
        if (e->kind == TypeKind::Error) return e; // already reported
    if (auto it = tuples_.find(elems); it != tuples_.end()) return it->second;
    Type* t = create(TypeKind::Tuple);
    t->elems = elems;
    return tuples_[elems] = t;
}

const Type* TypeContext::applied(TypeKind kind, Symbol* decl, const std::vector<const Type*>& args) {
    for (const Type* a : args)
        if (a->kind == TypeKind::Error) return a;
    auto key = std::make_tuple(static_cast<int>(kind), decl, args);
    if (auto it = applied_.find(key); it != applied_.end()) return it->second;
    Type* t = create(kind);
    t->decl = decl;
    t->elems = args;
    return applied_[key] = t;
}

const Type* TypeContext::named(TypeKind kind, Symbol* decl) {
    auto key = std::make_pair(static_cast<int>(kind), decl);
    if (auto it = named_.find(key); it != named_.end()) return it->second;
    Type* t = create(kind);
    t->decl = decl;
    return named_[key] = t;
}

} // namespace alder
