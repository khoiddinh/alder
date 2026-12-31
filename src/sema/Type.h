#pragma once

#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

namespace alder {

struct Symbol;

enum class TypeKind {
    Int,   // int{bits}, uint{bits}
    Float, // float{32|64}
    Bool,
    String,
    Void,
    None,     // the type of the `none` literal before it meets an optional
    List,     // list[T]
    View,     // view[T]
    Map,      // map[K, V], map{ordered}[K, V]
    Set,      // set[T], set{ordered}[T]
    Ptr,      // ptr[T]
    Thread,   // thread[T]
    Channel,  // channel[T]
    Optional, // T?
    Tuple,    // (A, B, ...): two or more elements
    Class,    // a class or struct (see Symbol::kind)
    Interface,
    TypeParam, // T inside a generic declaration
    Range,     // what range(...) returns; only usable in `for`
    Error,     // a placeholder after an error has been reported; compatible with everything
};

/// A semantic type. Types are interned by TypeContext, so two types are equal exactly when
/// their pointers are equal.
class Type {
public:
    TypeKind kind;
    unsigned bits = 0;          // Int, Float
    bool isSigned = true;       // Int
    const Type* elem = nullptr; // List, View, Ptr, Thread, Channel, Optional; a Map's values; a Set's elements
    const Type* key = nullptr;  // Map
    bool ordered = false;       // Map, Set: a B-tree sorted by key rather than a hash table
    /// Thread: written in a local variable's type without `raises`, so its errors are what the
    /// threads stored in it raise (worked out after the function is checked, into `elems`).
    bool inferred = false;
    Symbol* decl = nullptr;         // Class, Interface, TypeParam
    std::vector<const Type*> elems; // Tuple; a generic Class or Interface's type arguments (`Stack[T]`); the
                                    // errors a Thread's function can raise (`thread[int raises IOError]`)

    bool is(TypeKind k) const { return kind == k; }
    bool isInteger() const { return kind == TypeKind::Int; }
    bool isNumeric() const { return kind == TypeKind::Int || kind == TypeKind::Float; }
    bool isError() const { return kind == TypeKind::Error; }
    bool isStruct() const;
    bool isClass() const; // a class (not a struct)
    /// Values whose contents can be changed through a reference: lists, views, class
    /// instances, interfaces. `final` matters for these when passing and storing.
    bool isModifiableHeap() const;
    bool isMapOrSet() const { return kind == TypeKind::Map || kind == TypeKind::Set; }
    /// A map's key type, or a set's element type.
    const Type* keyType() const { return kind == TypeKind::Map ? key : elem; }
    /// int, uint, float, bool: copying is all there is to them.
    bool isPlainScalar() const { return isNumeric() || kind == TypeKind::Bool; }

    std::string str() const;

    /// Only TypeContext can make a Key, so only it can create types (which keeps them interned).
    class Key {
        friend class TypeContext;
        Key() = default;
    };
    Type(Key, TypeKind kind) : kind(kind) {}
};

class TypeContext {
public:
    TypeContext();

    const Type* intType() const { return int64_; }
    const Type* floatType() const { return float64_; }
    const Type* boolType() const { return bool_; }
    const Type* stringType() const { return string_; }
    const Type* voidType() const { return void_; }
    const Type* noneType() const { return none_; }
    const Type* rangeType() const { return range_; }
    const Type* errorType() const { return error_; }

    const Type* intN(unsigned bits, bool isSigned);
    const Type* floatN(unsigned bits);
    const Type* list(const Type* elem) { return wrap(TypeKind::List, elem); }
    const Type* view(const Type* elem) { return wrap(TypeKind::View, elem); }
    const Type* ptr(const Type* elem) { return wrap(TypeKind::Ptr, elem); }
    /// A thread whose function returns `elem` and can raise `errors` (error classes). Errors
    /// another one in the list covers are left out, and the rest are sorted by name, so the
    /// same set always makes the same type.
    const Type* thread(const Type* elem, const std::vector<const Type*>& errors = {});
    /// A new thread type whose errors are inferred (each one distinct; see `Type::inferred`).
    const Type* inferredThread(const Type* elem);
    const Type* channel(const Type* elem) { return wrap(TypeKind::Channel, elem); }
    const Type* optional(const Type* elem);
    const Type* map(const Type* key, const Type* value, bool ordered);
    const Type* set(const Type* elem, bool ordered);
    const Type* named(TypeKind kind, Symbol* decl); // Class, Interface, TypeParam
    const Type* tuple(const std::vector<const Type*>& elems);
    /// A generic class or interface applied to type arguments that mention type parameters, as
    /// in `Stack[T]` inside generic code. (With concrete arguments it's an instance instead.)
    const Type* applied(TypeKind kind, Symbol* decl, const std::vector<const Type*>& args);

private:
    Type* create(TypeKind kind); // a new, not yet interned type
    const Type* wrap(TypeKind kind, const Type* elem);

    std::vector<std::unique_ptr<Type>> owned_;
    std::map<std::tuple<int, unsigned, bool>, const Type*> scalars_;
    std::map<std::pair<int, const Type*>, const Type*> wrapped_;
    std::map<std::pair<int, Symbol*>, const Type*> named_;
    std::map<std::tuple<int, const Type*, const Type*, bool>, const Type*> keyed_; // maps and sets
    std::map<std::vector<const Type*>, const Type*> tuples_;
    std::map<std::pair<const Type*, std::vector<const Type*>>, const Type*> threads_;
    std::map<std::tuple<int, Symbol*, std::vector<const Type*>>, const Type*> applied_;
    const Type *int64_, *float64_, *bool_, *string_, *void_, *none_, *range_, *error_;
};

} // namespace alder
