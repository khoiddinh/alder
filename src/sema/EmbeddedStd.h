#pragma once

#include <span>

namespace alder {

/// A standard library file built into the compiler: `path` relative to `std/` (`math.adr`).
struct EmbeddedFile {
    const char* path;
    const char* source;
};

/// Every file of `std/` as it was when the compiler was built (cmake/EmbedStd.cmake), so an
/// installed `alderc` needs nothing beside it. A `--std-dir` on disk takes precedence.
std::span<const EmbeddedFile> embeddedStd();

/// The built-in copy of `path` (relative to `std/`), or null.
const char* findEmbeddedStd(const char* path);

} // namespace alder
