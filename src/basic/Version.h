#pragma once

#include <string>

namespace alder {

/// Version of the Alder compiler, e.g. "0.1.0".
std::string compilerVersion();

/// Version of the LLVM library the compiler was built against, e.g. "23.1.7".
std::string llvmVersion();

/// Full version banner printed by `alderc --version`.
std::string versionBanner();

} // namespace alder
