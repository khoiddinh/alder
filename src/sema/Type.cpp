#include "sema/Type.h"

#include "sema/Symbol.h"

namespace alder {

bool Type::isStruct() const { return kind == TypeKind::Class && decl && decl->kind == SymbolKind::Struct; }

bool Type::isClass() const { return kind == TypeKind::Class && decl && decl->kind == SymbolKind::Class; }

bool Type::isModifiableHeap() const {
    return kind == TypeKind::List || kind == TypeKind::View || kind == TypeKind::Interface || isClass();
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
    case TypeKind::Ptr: return "ptr[" + elem->str() + "]";
    case TypeKind::Thread: return "thread[" + elem->str() + "]";
    case TypeKind::Channel: return "channel[" + elem->str() + "]";
    case TypeKind::Optional: return elem->str() + "?";
    case TypeKind::Class:
    case TypeKind::Interface:
    case TypeKind::TypeParam: return decl ? decl->name : "?";
    case TypeKind::Range: return "range";
    case TypeKind::Error: return "<error>";
    }
    return "?";
}

TypeContext::TypeContext() {
    int64_ = intN(64, true);
    float64_ = floatN(64);
    bool_ = make(TypeKind::Bool);
    string_ = make(TypeKind::String);
    void_ = make(TypeKind::Void);
    none_ = make(TypeKind::None);
    range_ = make(TypeKind::Range);
    error_ = make(TypeKind::Error);
}

const Type* TypeContext::make(TypeKind kind) {
    owned_.push_back(std::unique_ptr<Type>(new Type(kind)));
    return owned_.back().get();
}

const Type* TypeContext::intN(unsigned bits, bool isSigned) {
    auto key = std::make_tuple(static_cast<int>(TypeKind::Int), bits, isSigned);
    if (auto it = scalars_.find(key); it != scalars_.end()) return it->second;
    owned_.push_back(std::unique_ptr<Type>(new Type(TypeKind::Int)));
    owned_.back()->bits = bits;
    owned_.back()->isSigned = isSigned;
    return scalars_[key] = owned_.back().get();
}

const Type* TypeContext::floatN(unsigned bits) {
    auto key = std::make_tuple(static_cast<int>(TypeKind::Float), bits, true);
    if (auto it = scalars_.find(key); it != scalars_.end()) return it->second;
    owned_.push_back(std::unique_ptr<Type>(new Type(TypeKind::Float)));
    owned_.back()->bits = bits;
    return scalars_[key] = owned_.back().get();
}

const Type* TypeContext::wrap(TypeKind kind, const Type* elem) {
    auto key = std::make_pair(static_cast<int>(kind), elem);
    if (auto it = wrapped_.find(key); it != wrapped_.end()) return it->second;
    owned_.push_back(std::unique_ptr<Type>(new Type(kind)));
    owned_.back()->elem = elem;
    return wrapped_[key] = owned_.back().get();
}

const Type* TypeContext::optional(const Type* elem) {
    if (elem->kind == TypeKind::Optional || elem->kind == TypeKind::Error) return elem; // T?? is T?
    return wrap(TypeKind::Optional, elem);
}

const Type* TypeContext::named(TypeKind kind, Symbol* decl) {
    auto key = std::make_pair(static_cast<int>(kind), decl);
    if (auto it = named_.find(key); it != named_.end()) return it->second;
    owned_.push_back(std::unique_ptr<Type>(new Type(kind)));
    owned_.back()->decl = decl;
    return named_[key] = owned_.back().get();
}

} // namespace alder
