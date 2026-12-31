#pragma once

#include "basic/Diagnostic.h"
#include "basic/SourceManager.h"
#include "parse/AST.h"

namespace alder {

class TypeChecker;

/// The `region:` escape check (§20): an object made while a region runs lives in its arena and
/// is freed with it, so it must not be stored anywhere that outlives the block: a variable
/// declared outside it, a field or element of an object made outside it, a global or static
/// field, or the function's result; nor passed to a function that would store it there.
///
/// Every function gets a summary of where it may store each parameter (and objects it makes
/// itself): in a global, in another parameter's object, or in a `ref` parameter. Summaries are
/// worked out together (calls between functions, recursion) until nothing changes; a call to a
/// method that could be overridden uses every method of that name. Run on the whole program
/// after type checking (generic code through its copies).
void checkRegions(ModuleNode* module, TypeChecker& checker, const SourceManager& sources, DiagnosticEngine& diags);

} // namespace alder
