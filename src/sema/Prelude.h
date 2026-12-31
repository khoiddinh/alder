#pragma once

#include "basic/Diagnostic.h"
#include "basic/SourceManager.h"
#include "parse/AST.h"

#include <string>
#include <vector>

namespace alder {

/// Parse the prelude (`std/builtins.adr`, built into the compiler) and add its declarations
/// after the module's own, marked `builtin` (for tests of a single file; programs load it as
/// a module, see Modules.h).
void addPrelude(ModuleNode* module, SourceManager& sources, ASTContext& ast, DiagnosticEngine& diags);

/// The prelude on its own, its declarations marked `builtin` (they work like the program's own
/// classes, but dumps and messages leave them out): `builtins.adr` from the first of
/// `libraryDirs` that has it, else the copy built into the compiler. Null if it can't be read.
ModuleNode* parsePrelude(const std::vector<std::string>& libraryDirs, SourceManager& sources, ASTContext& ast,
                         DiagnosticEngine& diags);

} // namespace alder
