#pragma once

#include "basic/SourceManager.h"
#include "parse/AST.h"

#include <string>

namespace alder {

/// Prints every declaration with its type after type checking (`--dump-types`): globals,
/// signatures, fields, and each local variable or binding with its inferred type, as
///
///     fn main() -> int
///       3:5 x: int
///       4:9 for i: int
class TypeDumper {
public:
    explicit TypeDumper(const SourceManager& sources) : sources_(sources) {}
    std::string dump(const ModuleNode* module);

private:
    void function(const FuncDecl* fn, const std::string& indent);
    void block(const BlockStmt* block, const std::string& indent);
    void stmt(const Stmt* stmt, const std::string& indent);
    void binding(const std::string& indent, SourceSpan at, const std::string& what, const std::string& name,
                 const Symbol* sym);

    const SourceManager& sources_;
    std::string out_;
};

} // namespace alder
