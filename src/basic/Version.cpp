#include "basic/Version.h"

#include <llvm/Config/llvm-config.h>

namespace alder {

std::string compilerVersion() { return ALDER_VERSION; }

std::string llvmVersion() { return LLVM_VERSION_STRING; }

std::string versionBanner() {
    return "alderc " + compilerVersion() + " (LLVM " + llvmVersion() + ")";
}

} // namespace alder
