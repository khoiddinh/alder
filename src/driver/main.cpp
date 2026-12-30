#include "basic/Version.h"

#include <iostream>
#include <string_view>

namespace {

void printUsage(std::ostream& os) {
    os << "usage: alderc <source.adr> [-o <binary>]\n"
          "       alderc --version\n";
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) {
        printUsage(std::cerr);
        return 1;
    }

    std::string_view arg = argv[1];
    if (arg == "--version") {
        std::cout << alder::versionBanner() << "\n";
        return 0;
    }
    if (arg == "--help" || arg == "-h") {
        printUsage(std::cout);
        return 0;
    }

    std::cerr << "alderc: compilation is not implemented yet (see plan.md)\n";
    return 1;
}
