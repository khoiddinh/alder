#pragma once

#include "basic/SourceManager.h"
#include "parse/AST.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace alder {

enum class SymbolKind {
    Local,    // a variable inside a function (incl. loop/except/with/case bindings)
    Param,    // a function parameter, including `self`
    Global,   // a top-level variable, `final` or `const`
    Function, // a top-level `fn` or `extern fn`
    Class,
    Struct,
    Interface,
    TypeParam,       // T in fn f[T] / class Stack[T]
    Field,           // class/struct field (instance or static)
    Method,          // class/struct/interface method (instance or static)
    BuiltinFunction, // print, len, ... (temporary prelude, §19 replaces it)
    BuiltinType,     // int, float, list, ...
    BuiltinValue,    // `threads` in `with threads:`
};

const char* symbolKindName(SymbolKind kind);

/// A named entity. Owned by a SymbolTable; AST nodes point at the symbols they declare or use.
struct Symbol {
    SymbolKind kind;
    std::string name;
    SourceSpan span; // where it's declared; empty for builtins
    Node* decl = nullptr;

    Storage storage = Storage::Var; // Final / Const for unmodifiable values
    ParamMode paramMode = ParamMode::Default;
    bool isStatic = false;
    bool isBuiltin = false;
    bool inPrelude = false; // a top-level function of the prelude: hidden by a local, like a builtin
    std::string module;     // top-level names of an imported module: its name (`geometry.shapes`)

    // Classes, structs and interfaces.
    std::unordered_map<std::string, Symbol*> members;
    std::vector<Symbol*> memberOrder;
    Symbol* base = nullptr;
    std::vector<Symbol*> interfaces;
    Symbol* owner = nullptr;    // for fields/methods: the type they belong to
    Symbol* selfType = nullptr; // interfaces: what `Self` names in them (a type parameter)

    // Usage tracking for the "assigned but never read" warning.
    bool read = false;

    // Set by the type checker (§5).
    const Type* type = nullptr; // variables, parameters, fields: their type
    bool readOnly = false;      // nothing may be modified through this name (deep `final`)

    bool isType() const {
        return kind == SymbolKind::Class || kind == SymbolKind::Struct || kind == SymbolKind::Interface ||
               kind == SymbolKind::TypeParam || kind == SymbolKind::BuiltinType;
    }
    bool isVariable() const {
        return kind == SymbolKind::Local || kind == SymbolKind::Param || kind == SymbolKind::Global;
    }

    /// Look up a member here or in a base class.
    Symbol* findMember(const std::string& memberName) const;
};

class SymbolTable {
public:
    Symbol* make(SymbolKind kind, std::string name, SourceSpan span = {}, Node* decl = nullptr) {
        auto sym = std::make_unique<Symbol>();
        sym->kind = kind;
        sym->name = std::move(name);
        sym->span = span;
        sym->decl = decl;
        symbols_.push_back(std::move(sym));
        return symbols_.back().get();
    }

private:
    std::vector<std::unique_ptr<Symbol>> symbols_;
};

} // namespace alder
