#include "sema/Prelude.h"

#include "lex/Lexer.h"
#include "parse/Parser.h"
#include "sema/EmbeddedStd.h"

#include <llvm/Support/Casting.h>

#include <cstring>
#include <filesystem>
#include <set>
#include <string>

namespace alder {

const char* findEmbeddedStd(const char* path) {
    for (const EmbeddedFile& f : embeddedStd())
        if (std::strcmp(f.path, path) == 0) return f.source;
    return nullptr;
}

namespace {

ModuleNode* parseBuiltins(FileID file, SourceManager& sources, ASTContext& ast, DiagnosticEngine& diags) {
    sources.markLibrary(file);
    Lexer lexer(sources, file, diags);
    Parser parser(lexer.lexAll(), ast, diags);
    ModuleNode* prelude = parser.parseModule();
    for (Node* item : prelude->items)
        if (auto* cls = llvm::dyn_cast<ClassDecl>(item))
            cls->builtin = true;
        else if (auto* iface = llvm::dyn_cast<InterfaceDecl>(item))
            iface->builtin = true;
    return prelude;
}

} // namespace

ModuleNode* parsePrelude(const std::vector<std::string>& libraryDirs, SourceManager& sources, ASTContext& ast,
                         DiagnosticEngine& diags) {
    std::error_code ec;
    for (const std::string& dir : libraryDirs) {
        std::filesystem::path path = std::filesystem::path(dir) / "builtins.adr";
        if (!std::filesystem::is_regular_file(path, ec)) continue;
        std::expected<FileID, std::string> file = sources.addFile(path.string());
        if (!file) return nullptr;
        return parseBuiltins(*file, sources, ast, diags);
    }
    const char* source = findEmbeddedStd("builtins.adr");
    if (!source) return nullptr;
    return parseBuiltins(sources.addBuffer("<std>/builtins.adr", source), sources, ast, diags);
}

void addPrelude(ModuleNode* module, SourceManager& sources, ASTContext& ast, DiagnosticEngine& diags) {
    ModuleNode* prelude = parsePrelude({}, sources, ast, diags);
    // The program's own declarations win: a user's `Printable` replaces the prelude's.
    std::set<std::string> declared;
    for (Node* item : module->items) {
        if (auto* cls = llvm::dyn_cast<ClassDecl>(item)) declared.insert(cls->name);
        if (auto* iface = llvm::dyn_cast<InterfaceDecl>(item)) declared.insert(iface->name);
        if (auto* fn = llvm::dyn_cast<FuncDecl>(item)) declared.insert(fn->name);
    }
    // Its list methods are kept (`append` and `pop` are among them). Its other functions aren't
    // needed by tests of one file, where their locals would share the tests' scope (a test's
    // `fn c` against the string methods' `for c in self`).
    std::erase_if(prelude->items, [&](Node* item) {
        auto* iface = llvm::dyn_cast<InterfaceDecl>(item);
        if (auto* fn = llvm::dyn_cast<FuncDecl>(item)) {
            auto* named = fn->params.empty() || fn->params[0].name != "self"
                              ? nullptr
                              : llvm::dyn_cast_or_null<NamedTypeExpr>(fn->params[0].type);
            fn->builtinMethod = named && named->name == "list";
            return !fn->builtinMethod;
        }
        return iface && declared.count(iface->name);
    });
    module->items.insert(module->items.end(), prelude->items.begin(), prelude->items.end());
}

} // namespace alder
