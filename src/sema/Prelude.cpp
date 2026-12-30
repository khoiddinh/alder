#include "sema/Prelude.h"

#include "lex/Lexer.h"
#include "parse/Parser.h"

#include <llvm/Support/Casting.h>

#include <set>
#include <string>

namespace alder {

const char* const kPreludeSource = R"(class Error:
    message: string

    fn __init__(self, message: string) -> void:
        self.message = message

    fn __str__(final self) -> string:
        return self.message

class ValueError(Error):
    pass

class IOError(Error):
    pass

interface Equatable:
    fn __eq__(self, other: Self) -> bool

interface Comparable:
    fn __eq__(self, other: Self) -> bool
    fn __lt__(self, other: Self) -> bool
    fn __le__(self, other: Self) -> bool
    fn __gt__(self, other: Self) -> bool
    fn __ge__(self, other: Self) -> bool

interface Hashable:
    fn __hash__(self) -> int

interface Printable:
    fn __str__(self) -> string

interface Number:
    fn __add__(self, other: Self) -> Self
    fn __sub__(self, other: Self) -> Self
    fn __mul__(self, other: Self) -> Self
    fn __div__(self, other: Self) -> Self
    fn __neg__(self) -> Self
)";

void addPrelude(ModuleNode* module, SourceManager& sources, ASTContext& ast, DiagnosticEngine& diags) {
    FileID file = sources.addBuffer("<prelude>", kPreludeSource);
    Lexer lexer(sources, file, diags);
    Parser parser(lexer.lexAll(), ast, diags);
    ModuleNode* prelude = parser.parseModule();
    // The program's own declarations win: a user's `Printable` replaces the prelude's.
    std::set<std::string> declared;
    for (Node* item : module->items) {
        if (auto* cls = llvm::dyn_cast<ClassDecl>(item)) declared.insert(cls->name);
        if (auto* iface = llvm::dyn_cast<InterfaceDecl>(item)) declared.insert(iface->name);
        if (auto* fn = llvm::dyn_cast<FuncDecl>(item)) declared.insert(fn->name);
    }
    std::erase_if(prelude->items, [&](Node* item) {
        auto* iface = llvm::dyn_cast<InterfaceDecl>(item);
        return iface && declared.count(iface->name);
    });
    for (Node* item : prelude->items)
        if (auto* cls = llvm::dyn_cast<ClassDecl>(item))
            cls->builtin = true;
        else if (auto* iface = llvm::dyn_cast<InterfaceDecl>(item))
            iface->builtin = true;
    module->items.insert(module->items.end(), prelude->items.begin(), prelude->items.end());
}

} // namespace alder
