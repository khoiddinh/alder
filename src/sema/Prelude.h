#pragma once

#include "basic/Diagnostic.h"
#include "basic/SourceManager.h"
#include "parse/AST.h"

namespace alder {

/// The temporary prelude's Alder source: the `Error` class and its std subclasses (§19 moves
/// them into the standard library).
extern const char* const kPreludeSource;

/// Parse the prelude and add its declarations after the module's own, marked `builtin` (they
/// work like the program's own classes, but dumps and messages leave them out).
void addPrelude(ModuleNode* module, SourceManager& sources, ASTContext& ast, DiagnosticEngine& diags);

} // namespace alder
