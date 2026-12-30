#include "basic/Diagnostic.h"
#include "basic/SourceManager.h"
#include "basic/Version.h"
#include "codegen/Backend.h"
#include "codegen/IRGen.h"
#include "lex/Lexer.h"
#include "parse/ASTPrinter.h"
#include "parse/Parser.h"
#include "sema/Prelude.h"
#include "sema/Resolver.h"
#include "sema/TypeChecker.h"
#include "sema/TypeDumper.h"

#include <llvm/IR/LLVMContext.h>

#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <variant>

namespace {

struct Options {
    std::string inputPath;
    std::string outputPath;
    bool dumpTokens = false;
    bool dumpAst = false;
    bool dumpTypes = false;
    bool stopAfterParse = false;
    alder::OutputKind outputKind = alder::OutputKind::Executable;
    unsigned optLevel = 0;
    bool rcStats = false;
    bool perftime = true;
    bool sanitizeAddress = false;
};

void printUsage(std::ostream& os) {
    os << "usage: alderc <source.adr> [options]\n"
          "       alderc --version\n"
          "\n"
          "  -o <file>        where to write the output (default: the source name, as\n"
          "                   prog, prog.o, prog.s or prog.ll; '-' for stdout with -S or --emit-llvm)\n"
          "  -O0 -O1 -O2 -O3  optimisation level (default -O0)\n"
          "  -c               write an object file instead of linking\n"
          "  -S               write assembly\n"
          "  --emit-llvm      write LLVM IR (text)\n"
          "  --sanitize=address\n"
          "                   build with AddressSanitizer (catches memory errors at run time)\n"
          "  --rc-stats       at exit, print how many heap objects were allocated and freed\n"
          "  --no-perftime    compile `@perftime` and `with perftime(...)` away\n"
          "\n"
          "debugging:\n"
          "  --dump-tokens    print the token stream and stop\n"
          "  --dump-ast       print the syntax tree (after name resolution) and stop\n"
          "  --dump-types     print every declaration with its (inferred) type and stop\n"
          "  --stop-after=parse\n"
          "                   stop after parsing (skip name resolution)\n";
}

/// The program should stop now (after --help, --version or a bad argument) with this code.
struct Exit {
    int code;
};

std::variant<Options, Exit> parseArgs(int argc, char* argv[]) {
    Options opts;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--version") {
            std::cout << alder::versionBanner() << "\n";
            return Exit{0};
        }
        if (arg == "--help" || arg == "-h") {
            printUsage(std::cout);
            return Exit{0};
        }
        if (arg == "--dump-tokens") {
            opts.dumpTokens = true;
        } else if (arg == "--dump-ast") {
            opts.dumpAst = true;
        } else if (arg == "--dump-types") {
            opts.dumpTypes = true;
        } else if (arg == "--stop-after=parse") {
            opts.stopAfterParse = true;
        } else if (arg == "-c") {
            opts.outputKind = alder::OutputKind::Object;
        } else if (arg == "-S") {
            opts.outputKind = alder::OutputKind::Assembly;
        } else if (arg == "--emit-llvm") {
            opts.outputKind = alder::OutputKind::LLVMIR;
        } else if (arg == "--rc-stats") {
            opts.rcStats = true;
        } else if (arg == "--no-perftime") {
            opts.perftime = false;
        } else if (arg == "--sanitize=address") {
            opts.sanitizeAddress = true;
        } else if (arg.size() == 3 && arg.starts_with("-O") && arg[2] >= '0' && arg[2] <= '3') {
            opts.optLevel = static_cast<unsigned>(arg[2] - '0');
        } else if (arg == "-o") {
            if (i + 1 >= argc) {
                std::cerr << "alderc: error: '-o' needs a file name\n";
                return Exit{1};
            }
            opts.outputPath = argv[++i];
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "alderc: error: unknown option '" << arg << "'\n";
            return Exit{1};
        } else if (opts.inputPath.empty()) {
            opts.inputPath = arg;
        } else {
            std::cerr << "alderc: error: more than one input file ('" << opts.inputPath << "' and '" << arg << "')\n";
            return Exit{1};
        }
    }
    if (opts.inputPath.empty()) {
        printUsage(std::cerr);
        return Exit{1};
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
    std::variant<Options, Exit> parsed = parseArgs(argc, argv);
    if (const Exit* exit = std::get_if<Exit>(&parsed)) return exit->code;
    const Options& opts = std::get<Options>(parsed);

    alder::SourceManager sources;
    alder::DiagnosticEngine diags(sources);
    diags.setUseColor(isatty(STDERR_FILENO));

    std::expected<alder::FileID, std::string> file = sources.addFile(opts.inputPath);
    if (!file) {
        diags.error(file.error());
        diags.printAll(std::cerr);
        return 1;
    }

    alder::Lexer lexer(sources, *file, diags);
    std::vector<alder::Token> tokens = lexer.lexAll();

    if (opts.dumpTokens) {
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
    if (!opts.stopAfterParse && !diags.hasErrors()) {
        alder::addPrelude(module, sources, ast, diags);
        alder::Resolver(symbols, diags, sources).resolve(module);
    }

    // Type checking needs every name resolved; after resolver errors it would mostly repeat them.
    alder::TypeContext types;
    alder::TypeChecker checker(types, diags, sources, &ast, &symbols);
    if (!opts.stopAfterParse && !diags.hasErrors()) checker.check(module);

    if (opts.dumpTypes) {
        std::cout << alder::TypeDumper(sources).dump(module);
        diags.printAll(std::cerr);
        return diags.hasErrors() ? 1 : 0;
    }

    if (opts.dumpAst) {
        std::cout << alder::ASTPrinter().print(module);
        diags.printAll(std::cerr);
        return diags.hasErrors() ? 1 : 0;
    }

    if (diags.hasErrors()) {
        diags.printAll(std::cerr);
        return 1;
    }

    alder::BackendOptions output;
    output.kind = opts.outputKind;
    output.optLevel = opts.optLevel;
    output.outputPath =
        opts.outputPath.empty() ? alder::defaultOutputPath(opts.inputPath, opts.outputKind) : opts.outputPath;
    output.runtimeLib = ALDER_RUNTIME_LIB;
    output.sanitizeAddress = opts.sanitizeAddress;
    output.llvmBinDir = ALDER_LLVM_BIN_DIR;
    if (output.outputPath == opts.inputPath) {
        std::cerr << "alderc: error: the output would overwrite the source file '" << opts.inputPath
                  << "' (choose another name with -o)\n";
        return 1;
    }
    std::expected<alder::Backend, std::string> backend = alder::Backend::forHost(output);
    if (!backend) {
        std::cerr << "alderc: error: " << backend.error() << "\n";
        return 1;
    }

    llvm::LLVMContext context;
    std::unique_ptr<llvm::Module> ir =
        alder::IRGen(context, diags, sources, checker, {.rcStats = opts.rcStats, .perftime = opts.perftime})
            .generate(module, backend->createModule(opts.inputPath, context));
    diags.printAll(std::cerr);
    if (!ir) return 1;
    if (std::expected<void, std::string> done = backend->emit(*ir); !done) {
        std::cerr << "alderc: error: " << done.error() << "\n";
        return 1;
    }
    return 0;
}
