#include "basic/Diagnostic.h"
#include "basic/SourceManager.h"
#include "basic/Version.h"
#include "lex/Lexer.h"
#include "parse/ASTPrinter.h"
#include "parse/Parser.h"
#include "sema/Resolver.h"
#include "sema/TypeChecker.h"
#include "sema/TypeDumper.h"

#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>

namespace {

struct Options {
    std::string inputPath;
    std::string outputPath;
    bool dumpTokens = false;
    bool dumpAst = false;
    bool dumpTypes = false;
    bool stopAfterParse = false;
};

void printUsage(std::ostream& os) {
    os << "usage: alderc <source.adr> [-o <binary>]\n"
          "       alderc --version\n"
          "\n"
          "debugging:\n"
          "  --dump-tokens    print the token stream and stop\n"
          "  --dump-ast       print the syntax tree (after name resolution) and stop\n"
          "  --dump-types     print every declaration with its (inferred) type and stop\n"
          "  --stop-after=parse\n"
          "                   stop after parsing (skip name resolution)\n";
}

/// Returns nullopt when the program should exit; `exitCode` says with what.
std::optional<Options> parseArgs(int argc, char* argv[], int& exitCode) {
    Options opts;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--version") {
            std::cout << alder::versionBanner() << "\n";
            exitCode = 0;
            return std::nullopt;
        }
        if (arg == "--help" || arg == "-h") {
            printUsage(std::cout);
            exitCode = 0;
            return std::nullopt;
        }
        if (arg == "--dump-tokens") {
            opts.dumpTokens = true;
        } else if (arg == "--dump-ast") {
            opts.dumpAst = true;
        } else if (arg == "--dump-types") {
            opts.dumpTypes = true;
        } else if (arg == "--stop-after=parse") {
            opts.stopAfterParse = true;
        } else if (arg == "-o") {
            if (i + 1 >= argc) {
                std::cerr << "alderc: error: '-o' needs a file name\n";
                exitCode = 1;
                return std::nullopt;
            }
            opts.outputPath = argv[++i];
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "alderc: error: unknown option '" << arg << "'\n";
            exitCode = 1;
            return std::nullopt;
        } else if (opts.inputPath.empty()) {
            opts.inputPath = arg;
        } else {
            std::cerr << "alderc: error: more than one input file ('" << opts.inputPath << "' and '" << arg
                      << "')\n";
            exitCode = 1;
            return std::nullopt;
        }
    }
    if (opts.inputPath.empty()) {
        printUsage(std::cerr);
        exitCode = 1;
        return std::nullopt;
    }
    return opts;
}

void dumpTokens(const alder::SourceManager& sources, const std::vector<alder::Token>& tokens) {
    using alder::TokenKind;
    for (const alder::Token& tok : tokens) {
        alder::LineColumn lc = sources.lineColumn(tok.span.file, tok.span.begin);
        std::cout << lc.line << ":" << lc.column << " " << alder::tokenKindName(tok.kind);
        bool showText = !tok.text.empty() && !tok.is(TokenKind::Newline) && !tok.is(TokenKind::Indent);
        if (showText) std::cout << " '" << tok.text << "'";
        std::cout << "\n";
    }
}

} // namespace

int main(int argc, char* argv[]) {
    int exitCode = 0;
    std::optional<Options> opts = parseArgs(argc, argv, exitCode);
    if (!opts) return exitCode;

    alder::SourceManager sources;
    alder::DiagnosticEngine diags(sources);
    diags.setUseColor(isatty(STDERR_FILENO));

    std::string error;
    std::optional<alder::FileID> file = sources.addFile(opts->inputPath, &error);
    if (!file) {
        diags.error(error);
        diags.printAll(std::cerr);
        return 1;
    }

    alder::Lexer lexer(sources, *file, diags);
    std::vector<alder::Token> tokens = lexer.lexAll();

    if (opts->dumpTokens) {
        dumpTokens(sources, tokens);
        diags.printAll(std::cerr);
        return diags.hasErrors() ? 1 : 0;
    }

    alder::ASTContext ast;
    alder::Parser parser(std::move(tokens), ast, diags);
    alder::ModuleNode* module = parser.parseModule();

    // Name resolution only runs on a clean parse: a partial tree would produce misleading
    // "not defined" errors for declarations that failed to parse.
    alder::SymbolTable symbols;
    if (!opts->stopAfterParse && !diags.hasErrors()) alder::Resolver(symbols, diags, sources).resolve(module);

    // Type checking needs every name resolved; after resolver errors it would mostly repeat them.
    alder::TypeContext types;
    if (!opts->stopAfterParse && !diags.hasErrors()) alder::TypeChecker(types, diags, sources).check(module);

    if (opts->dumpTypes) {
        std::cout << alder::TypeDumper(sources).dump(module);
        diags.printAll(std::cerr);
        return diags.hasErrors() ? 1 : 0;
    }

    if (opts->dumpAst) {
        std::cout << alder::ASTPrinter().print(module);
        diags.printAll(std::cerr);
        return diags.hasErrors() ? 1 : 0;
    }

    diags.printAll(std::cerr);
    if (diags.hasErrors()) return 1;

    std::cerr << "alderc: compilation past type checking is not implemented yet (see plan.md)\n";
    return 1;
}
