#include "sema/Modules.h"

#include "lex/Lexer.h"
#include "parse/Parser.h"
#include "sema/EmbeddedStd.h"
#include "sema/Prelude.h"

#include <llvm/Support/Casting.h>

#include <filesystem>
#include <functional>
#include <map>
#include <set>

namespace alder {

namespace fs = std::filesystem;

namespace {
const std::string kEmbedded = "<std>/"; // the path of a std module built into the compiler
} // namespace

std::expected<Program, std::string> loadProgram(const std::string& mainPath,
                                                const std::vector<std::string>& libraryDirs, SourceManager& sources,
                                                ASTContext& ast, DiagnosticEngine& diags) {
    Program program;
    std::map<std::string, int> byPath;                // canonical path -> unit
    fs::path root = fs::path(mainPath).parent_path(); // the program's own folder
    if (root.empty()) root = ".";

    // Parse one file (once) and, depth first, what it imports.
    std::function<std::expected<int, std::string>(const std::string&, const std::string&, bool)> load =
        [&](const std::string& path, const std::string& name, bool library) -> std::expected<int, std::string> {
        std::error_code ec;
        std::string key = fs::weakly_canonical(path, ec).string();
        if (ec) key = path;
        if (auto it = byPath.find(key); it != byPath.end()) return it->second;
        std::expected<FileID, std::string> file = std::unexpected(std::string());
        if (path.starts_with(kEmbedded)) // the standard library built into the compiler
            file = sources.addBuffer(path, findEmbeddedStd(path.c_str() + kEmbedded.size()));
        else
            file = sources.addFile(path);
        if (!file) return std::unexpected(file.error());
        if (library) sources.markLibrary(*file);
        Lexer lexer(sources, *file, diags);
        Parser parser(lexer.lexAll(), ast, diags);
        int index = static_cast<int>(program.units.size());
        byPath[key] = index;
        program.units.push_back({name, path, parser.parseModule(), false, false, false});

        // A std module (built in, or from a library folder) imports from the standard library
        // only: a std file's neighbours are std modules too.
        bool embedded = path.starts_with(kEmbedded) || library;
        fs::path dir = fs::path(path).parent_path();
        if (dir.empty()) dir = ".";
        for (Node* item : program.units[index].node->items) {
            auto* imp = llvm::dyn_cast<ImportDecl>(item);
            if (!imp) continue;
            fs::path relative;
            for (const std::string& part : imp->path) relative /= part;
            relative += ".adr";
            std::vector<fs::path> candidates;
            if (!embedded) candidates.push_back(dir / relative);
            if (!embedded && dir.lexically_normal() != root.lexically_normal()) candidates.push_back(root / relative);
            for (const std::string& lib : libraryDirs) candidates.push_back(fs::path(lib) / relative);
            std::string found;
            bool fromStd = false;
            size_t local = candidates.size() - libraryDirs.size(); // the rest are the standard library
            for (size_t i = 0; i < candidates.size(); ++i)
                if (fs::is_regular_file(candidates[i], ec)) {
                    found = candidates[i].lexically_normal().string();
                    fromStd = i >= local;
                    break;
                }
            if (found.empty() && findEmbeddedStd(relative.generic_string().c_str())) {
                found = kEmbedded + relative.generic_string();
                fromStd = true;
            }
            if (found.empty()) {
                auto d = diags.error(imp->pathSpan, "there's no module " + std::string("`") + imp->dotted() + "`");
                for (const fs::path& c : candidates) d.note("looked for " + c.lexically_normal().string());
                d.note("and in the standard library built into alderc");
                continue;
            }
            std::expected<int, std::string> unit = load(found, imp->dotted(), fromStd);
            if (!unit) {
                diags.error(imp->pathSpan, "can't read " + found + ": " + unit.error());
                continue;
            }
            imp->unit = *unit;
            if (fromStd) program.units[*unit].isStd = true;
        }
        return index;
    };

    std::expected<int, std::string> main = load(mainPath, "", false);
    if (!main) return std::unexpected(main.error());
    program.main = *main;
    program.units[program.main].isMain = true;

    program.prelude = static_cast<int>(program.units.size());
    ModuleNode* prelude = parsePrelude(libraryDirs, sources, ast, diags);
    if (!prelude) return std::unexpected(std::string("can't read the standard library's builtins.adr"));
    program.units.push_back({"builtins", "", prelude, false, true, true});

    // Dependencies first: the prelude, then each module after those it imports (in a cycle,
    // the one reached first waits for the others).
    program.order.push_back(program.prelude);
    std::set<int> visited{program.prelude};
    std::function<void(int)> visit = [&](int u) {
        if (!visited.insert(u).second) return;
        for (Node* item : program.units[u].node->items)
            if (auto* imp = llvm::dyn_cast<ImportDecl>(item); imp && imp->unit >= 0) visit(imp->unit);
        program.order.push_back(u);
    };
    visit(program.main);
    return program;
}

ModuleNode* mergeProgram(Program& program) {
    ModuleNode* main = program.units[program.main].node;
    std::vector<Node*> items;
    for (int u : program.order)
        for (Node* item : program.units[u].node->items)
            if (!llvm::isa<ImportDecl>(item)) items.push_back(item);
    main->items = std::move(items);
    return main;
}

} // namespace alder
