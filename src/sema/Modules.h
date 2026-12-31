#pragma once

#include "basic/Diagnostic.h"
#include "basic/SourceManager.h"
#include "parse/AST.h"

#include <expected>
#include <string>
#include <vector>

namespace alder {

/// One source file of a program.
struct ModuleUnit {
    std::string name; // as imported, `geometry.shapes`; empty for the main file; `builtins` for the prelude
    std::string path; // empty for the prelude, which is built in
    ModuleNode* node = nullptr;
    bool isMain = false;
    bool isPrelude = false;
    bool isStd = false; // found in the standard library's folder
};

/// A program: the main file, every module it imports (and they import), and the prelude.
struct Program {
    std::vector<ModuleUnit> units; // in the order they were found
    std::vector<int> order;        // units by dependency: the prelude, then each module after those it imports
    int main = -1;
    int prelude = -1;
};

/// Read, lex and parse the main file and, following `import`s, every module it needs: `import
/// a.b` is `a/b.adr` next to the importing file, or else in the main file's folder, or else in
/// one of `libraryDirs` (the standard library). Each file is loaded once, however often it's imported; import cycles
/// are fine. Problems with imports are reported; an unreadable main file is returned as the error.
std::expected<Program, std::string> loadProgram(const std::string& mainPath,
                                                const std::vector<std::string>& libraryDirs, SourceManager& sources,
                                                ASTContext& ast, DiagnosticEngine& diags);

/// One module holding every unit's declarations, dependencies first (so globals initialise
/// in import order), ending with the main file's. Reuses the main unit's node.
ModuleNode* mergeProgram(Program& program);

} // namespace alder
