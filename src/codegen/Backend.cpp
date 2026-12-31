#include "codegen/Backend.h"

#include <llvm/Analysis/CGSCCPassManager.h>
#include <llvm/Analysis/LoopAnalysisManager.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/FileUtilities.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Instrumentation/AddressSanitizer.h>
#include <llvm/Transforms/Instrumentation/ThreadSanitizer.h>

#include <memory>

namespace alder {

namespace {

using Status = std::expected<void, std::string>;

std::expected<std::unique_ptr<llvm::raw_fd_ostream>, std::string> openOutput(const std::string& path, bool text) {
    std::error_code ec;
    auto out = std::make_unique<llvm::raw_fd_ostream>(path, ec, text ? llvm::sys::fs::OF_Text : llvm::sys::fs::OF_None);
    if (ec) return std::unexpected("cannot write '" + path + "': " + ec.message());
    return out;
}

Status finish(llvm::raw_fd_ostream& out, const std::string& path) {
    out.close();
    if (out.has_error()) {
        std::string message = "cannot write '" + path + "': " + out.error().message();
        out.clear_error(); // otherwise the stream aborts the program when destroyed
        return std::unexpected(message);
    }
    return {};
}

} // namespace

Backend::Backend(std::unique_ptr<llvm::TargetMachine> machine, BackendOptions options)
    : machine_(std::move(machine)), options_(std::move(options)) {}

std::expected<Backend, std::string> Backend::forHost(const BackendOptions& options) {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();

    llvm::Triple triple(llvm::sys::getDefaultTargetTriple());
    std::string error;
    const llvm::Target* target = llvm::TargetRegistry::lookupTarget(triple, error);
    if (!target) return std::unexpected("no code generator for " + triple.str() + ": " + error);

    std::string features;
    for (const auto& [name, enabled] : llvm::sys::getHostCPUFeatures())
        features += (features.empty() ? "" : ",") + std::string(enabled ? "+" : "-") + name.str();
    unsigned opt = options.optLevel;
    llvm::CodeGenOptLevel level = opt == 0   ? llvm::CodeGenOptLevel::None
                                  : opt == 1 ? llvm::CodeGenOptLevel::Less
                                  : opt == 2 ? llvm::CodeGenOptLevel::Default
                                             : llvm::CodeGenOptLevel::Aggressive;
    std::unique_ptr<llvm::TargetMachine> machine(target->createTargetMachine(
        triple, llvm::sys::getHostCPUName(), features, llvm::TargetOptions(), llvm::Reloc::PIC_, std::nullopt, level));
    if (!machine) return std::unexpected("couldn't create a code generator for " + triple.str());
    return Backend(std::move(machine), options);
}

std::unique_ptr<llvm::Module> Backend::createModule(const std::string& name, llvm::LLVMContext& context) const {
    auto module = std::make_unique<llvm::Module>(name, context);
    module->setTargetTriple(machine_->getTargetTriple());
    module->setDataLayout(machine_->createDataLayout());
    return module;
}

void Backend::optimize(llvm::Module& module) const {
    // LLVM's standard pipeline for the level; at -O0, only what correctness requires.
    llvm::LoopAnalysisManager loops;
    llvm::FunctionAnalysisManager functions;
    llvm::CGSCCAnalysisManager cgscc;
    llvm::ModuleAnalysisManager modules;
    // Vectorisation is off unless asked for; clang turns it on from -O2, and so do we.
    unsigned opt = options_.optLevel;
    llvm::PipelineTuningOptions tuning;
    tuning.LoopVectorization = opt >= 2;
    tuning.SLPVectorization = opt >= 2;
    tuning.LoopInterleaving = opt >= 2;
    llvm::PassBuilder builder(machine_.get(), tuning);
    builder.registerModuleAnalyses(modules);
    builder.registerCGSCCAnalyses(cgscc);
    builder.registerFunctionAnalyses(functions);
    builder.registerLoopAnalyses(loops);
    builder.crossRegisterProxies(loops, functions, cgscc, modules);

    llvm::OptimizationLevel level = opt == 0   ? llvm::OptimizationLevel::O0
                                    : opt == 1 ? llvm::OptimizationLevel::O1
                                    : opt == 2 ? llvm::OptimizationLevel::O2
                                               : llvm::OptimizationLevel::O3;
    llvm::ModulePassManager pipeline =
        opt == 0 ? builder.buildO0DefaultPipeline(level) : builder.buildPerModuleDefaultPipeline(level);
    if (options_.sanitizeAddress) {
        // Instrument after optimising, as clang does, so checks aren't optimised away early.
        for (llvm::Function& f : module)
            if (!f.isDeclaration()) f.addFnAttr(llvm::Attribute::SanitizeAddress);
        pipeline.addPass(llvm::AddressSanitizerPass(llvm::AddressSanitizerOptions{}));
    }
    if (options_.sanitizeThread) { // the generated code's reads and writes; the runtime isn't instrumented
        for (llvm::Function& f : module)
            if (!f.isDeclaration()) f.addFnAttr(llvm::Attribute::SanitizeThread);
        pipeline.addPass(llvm::ModuleThreadSanitizerPass());
        pipeline.addPass(llvm::createModuleToFunctionPassAdaptor(llvm::ThreadSanitizerPass()));
    }
    pipeline.run(module, modules);
}

Status Backend::emitMachineCode(llvm::Module& module, const std::string& path, llvm::CodeGenFileType type) const {
    auto out = openOutput(path, type == llvm::CodeGenFileType::AssemblyFile);
    if (!out) return std::unexpected(out.error());
    {
        // The pass manager writes through a buffer of its own that it flushes when destroyed,
        // so it must be gone before the file is closed.
        llvm::legacy::PassManager passes;
        if (machine_->addPassesToEmitFile(passes, **out, nullptr, type))
            return std::unexpected("the code generator can't write this kind of file");
        passes.run(module);
    }
    return finish(**out, path);
}

Status Backend::link(const std::string& objectPath) const {
    // The system C compiler knows where this machine's C library and startup files are.
    llvm::ErrorOr<std::string> cc = std::make_error_code(std::errc::no_such_file_or_directory);
    if ((options_.sanitizeAddress || options_.sanitizeThread) && !options_.llvmBinDir.empty())
        cc = llvm::sys::findProgramByName("clang", {options_.llvmBinDir});
    if (!cc) cc = llvm::sys::findProgramByName("cc");
    if (!cc) cc = llvm::sys::findProgramByName("clang");
    if (!cc) return std::unexpected("cannot find a C compiler (`cc` or `clang`) to link with");

    llvm::SmallVector<llvm::StringRef, 8> args = {*cc, objectPath, options_.runtimeLib, "-o", options_.outputPath};
#ifndef __APPLE__
    args.push_back("-lm"); // sqrt, pow and friends; part of libSystem on macOS
#endif
    if (options_.sanitizeAddress) args.push_back("-fsanitize=address"); // links the ASan runtime
    if (options_.sanitizeThread) args.push_back("-fsanitize=thread");   // links the TSan runtime
    std::string error;
    int code = llvm::sys::ExecuteAndWait(*cc, args, std::nullopt, {}, 0, 0, &error);
    if (code == 0) return {};
    if (!error.empty()) return std::unexpected("linking failed: " + error);
    return std::unexpected("linking failed (" + *cc + " exited with code " + std::to_string(code) + ")");
}

Status Backend::emit(llvm::Module& module) const {
    // IRGen bugs show up here rather than as a crash deep in the code generator.
    std::string problems;
    llvm::raw_string_ostream report(problems);
    if (llvm::verifyModule(module, &report))
        return std::unexpected("internal compiler error: generated invalid IR\n" + problems);

    // The standard library's functions that nothing calls (most of them, in a small program)
    // aren't compiled, even at -O0.
    for (bool changed = true; changed;) {
        changed = false;
        for (llvm::Function& f : llvm::make_early_inc_range(module))
            if (f.hasFnAttribute(kLibraryAttr) && f.use_empty()) {
                f.eraseFromParent();
                changed = true;
            }
    }
    for (llvm::Function& f : module) f.removeFnAttr(kLibraryAttr);
    optimize(module);
    const std::string& path = options_.outputPath;
    switch (options_.kind) {
    case OutputKind::LLVMIR: {
        auto out = openOutput(path, /*text=*/true);
        if (!out) return std::unexpected(out.error());
        module.print(**out, nullptr);
        return finish(**out, path);
    }
    case OutputKind::Assembly: return emitMachineCode(module, path, llvm::CodeGenFileType::AssemblyFile);
    case OutputKind::Object: return emitMachineCode(module, path, llvm::CodeGenFileType::ObjectFile);
    case OutputKind::Executable: {
        llvm::SmallString<128> objectPath;
        if (std::error_code ec = llvm::sys::fs::createTemporaryFile("alder", "o", objectPath))
            return std::unexpected("cannot create a temporary file: " + ec.message());
        llvm::FileRemover removeObject(objectPath); // deleted however we leave
        if (Status s = emitMachineCode(module, objectPath.str().str(), llvm::CodeGenFileType::ObjectFile); !s) return s;
        return link(objectPath.str().str());
    }
    }
    llvm_unreachable("unknown output kind");
}

std::string defaultOutputPath(const std::string& inputPath, OutputKind kind) {
    llvm::SmallString<128> path(llvm::sys::path::filename(inputPath));
    switch (kind) {
    case OutputKind::Executable: llvm::sys::path::replace_extension(path, ""); break;
    case OutputKind::Object: llvm::sys::path::replace_extension(path, "o"); break;
    case OutputKind::Assembly: llvm::sys::path::replace_extension(path, "s"); break;
    case OutputKind::LLVMIR: llvm::sys::path::replace_extension(path, "ll"); break;
    }
    return path.str().str();
}

} // namespace alder
