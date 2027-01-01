#pragma once

#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Target/TargetMachine.h>

#include <expected>
#include <memory>
#include <string>

namespace alder {

/// Marks a function of the standard library in the IR, so the backend can drop it if unused.
inline constexpr const char* kLibraryAttr = "alder-library";

/// What the compiler writes.
enum class OutputKind {
    Executable, // the default: object code linked with the runtime
    Object,     // -c
    Assembly,   // -S
    LLVMIR,     // --emit-llvm (textual IR)
};

struct BackendOptions {
    OutputKind kind = OutputKind::Executable;
    unsigned optLevel = 0;        // -O0 … -O3
    std::string outputPath;       // "-" writes IR or assembly to stdout
    std::string runtimeLib;       // the static runtime library linked into executables
    std::string runtimeBitcode;   // the same as bitcode, linked in before optimising (-O1 and up)
    bool sanitizeAddress = false; // --sanitize=address: instrument with AddressSanitizer
    bool sanitizeThread = false;  // --sanitize=thread: instrument with ThreadSanitizer
    bool debugInfo = false;       // -g: on macOS, gather the DWARF into `<output>.dSYM` after linking
    // Where LLVM's own clang lives. A sanitized program links with it, since the sanitizer
    // runtime must match the LLVM version that instrumented the code.
    std::string llvmBinDir;
};

/// Code generation for the machine the compiler runs on. Doesn't use the AST at all.
///
///     auto backend = Backend::forHost(options);       // pick the target
///     auto module = backend->createModule(name, ctx);  // empty, with the target's layout
///     ... IRGen fills it in ...
///     backend->emit(*module);                          // verify, optimise, write, link
class Backend {
public:
    static std::expected<Backend, std::string> forHost(const BackendOptions& options);

    /// An empty module set up for the target (triple and data layout), so the IR built in it
    /// uses the target's sizes and alignments.
    std::unique_ptr<llvm::Module> createModule(const std::string& name, llvm::LLVMContext& context) const;

    /// Verifies and optimises the module, then writes IR, assembly or an object file, or links
    /// an executable with the runtime using the system C compiler (`cc`) as the linker driver.
    std::expected<void, std::string> emit(llvm::Module& module) const;

private:
    Backend(std::unique_ptr<llvm::TargetMachine> machine, BackendOptions options);

    void optimize(llvm::Module& module) const;
    /// Links in the runtime's bitcode, its functions as `available_externally` (so they can be
    /// inlined, and calls that aren't still go to the library) and its variables as
    /// declarations of the library's.
    void linkRuntimeBitcode(llvm::Module& module) const;
    std::expected<void, std::string> emitMachineCode(llvm::Module& module, const std::string& path,
                                                     llvm::CodeGenFileType type) const;
    std::expected<void, std::string> link(const std::string& objectPath) const;
    std::expected<void, std::string> gatherDebugInfo() const;

    std::unique_ptr<llvm::TargetMachine> machine_;
    BackendOptions options_;
};

/// The output path when `-o` isn't given: `prog.adr` → `prog`, `prog.o`, `prog.s` or `prog.ll`.
std::string defaultOutputPath(const std::string& inputPath, OutputKind kind);

} // namespace alder
