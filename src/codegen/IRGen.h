#pragma once

#include "basic/Diagnostic.h"
#include "parse/AST.h"
#include "sema/Symbol.h"
#include "sema/Type.h"
#include "sema/TypeChecker.h"

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace alder {

/// Generates LLVM IR from a type-checked module (§6 onward).
///
/// A separate pass over the AST, like the resolver and the type checker: it reads the types
/// and symbols they recorded and never recomputes them. Code generation only starts once
/// `checkSupported` has found nothing it can't compile yet, so the emitters can assume every
/// construct they meet is one they handle.
///
/// Every variable gets a stack slot (`alloca`) in its function's entry block; LLVM's mem2reg
/// turns them into registers when optimising. Functions, globals and instructions belong to
/// the LLVM module, so they're made with LLVM's `Create` functions (or `new` for globals, which
/// adds them to the module) and held as plain pointers. Globals are LLVM globals, set by an
/// initialiser function that the C `main` wrapper calls before the program's `main`.
class IRGen {
public:
    IRGen(llvm::LLVMContext& context, DiagnosticEngine& diags, const SourceManager& sources, TypeChecker& checker);

    /// Fills `into` (an empty module set up for the target) with the program's IR. Returns null
    /// when the program uses something code generation doesn't support yet (each use is
    /// reported).
    std::unique_ptr<llvm::Module> generate(ModuleNode* module, std::unique_ptr<llvm::Module> into);

private:
    /// Where `break` and `continue` jump in the innermost loop.
    struct LoopTargets {
        llvm::BasicBlock* breakTo;
        llvm::BasicBlock* continueTo;
    };

    /// State for the function being generated.
    struct FunctionState {
        llvm::Function* fn = nullptr;
        std::string name; // as shown in panic messages
        LoopTargets* loop = nullptr;
    };

    // ---- support check (before any IR is made) ----
    bool checkSupported(ModuleNode* module);
    bool supportedFunction(FuncDecl* fn);
    bool supportedStmt(Stmt* stmt);
    bool supportedBlock(BlockStmt* block);
    bool supportedExpr(Expr* expr);
    bool supportedCall(CallExpr* call);
    bool supportedType(const Type* type, SourceSpan at);
    bool unsupported(SourceSpan at, const std::string& what, const char* section);

    // ---- declarations ----
    llvm::Type* lower(const Type* type);
    void declareFunction(FuncDecl* fn);
    void declareGlobal(Symbol* sym);
    void emitFunction(FuncDecl* fn);
    void emitGlobalInitializer(ModuleNode* module);
    void emitEntryPoint(FuncDecl* userMain);

    // ---- statements ----
    void emitBlock(BlockStmt* block);
    void emitStmt(Stmt* stmt);
    void emitAssign(AssignStmt* assign);
    void emitIf(IfStmt* stmt);
    void emitWhile(WhileStmt* stmt);
    void emitForRange(ForStmt* stmt, CallExpr* range);
    void emitMatch(MatchStmt* stmt);
    void emitReturn(ReturnStmt* stmt);
    void emitAssert(AssertStmt* stmt);

    // ---- expressions ----
    llvm::Value* emitExpr(Expr* expr);
    llvm::Value* emitLiteral(Expr* expr);
    llvm::Value* emitConstant(const ConstValue& value, const Type* type);
    llvm::Value* emitUnary(UnaryExpr* un);
    llvm::Value* emitBinary(BinaryExpr* bin);
    llvm::Value* emitArithmetic(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at);
    llvm::Value* emitLogical(BinaryExpr* bin);
    llvm::Value* emitCompare(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type);
    llvm::Value* emitCompareChain(CompareChainExpr* chain);
    llvm::Value* emitDivide(llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at);
    llvm::Value* emitShift(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at);
    llvm::Value* emitCall(CallExpr* call);
    llvm::Value* emitBuiltinCall(CallExpr* call, const std::string& name);
    llvm::Value* emitPrint(CallExpr* call);
    llvm::Value* emitConversion(llvm::Value* value, const Type* from, const Type* to);

    // ---- helpers ----
    /// The address of a variable's storage: its stack slot, its global, or (for a `ref`
    /// parameter) the caller's variable.
    llvm::Value* slotFor(Symbol* sym);
    /// A new stack slot, placed with the others at the top of the entry block, where LLVM's
    /// mem2reg can turn it into a register.
    llvm::AllocaInst* createSlot(llvm::Type* type, const std::string& name);
    /// Make sure there's a block to emit into: after `return`, `break` or a panic, code that
    /// follows (unreachable, and warned about) goes into a fresh block with no predecessors.
    void ensureInsertPoint();
    /// Whether the current block can still take instructions (it hasn't been terminated).
    bool blockOpen();
    llvm::BasicBlock* newBlock(const std::string& name);
    /// Add `block` to the current function (if it isn't yet) and continue emitting there.
    void enter(llvm::BasicBlock* block);
    /// Call the runtime's panic with a message and this source location; ends the block.
    void emitPanic(const std::string& message, SourceSpan at);
    llvm::Constant* stringConstant(const std::string& text);
    /// The C runtime's functions (runtime/core.c).
    enum class Runtime { PrintI64, PrintU64, PrintF64, PrintF32, PrintBool, PrintStr, PrintEnd, Panic, PowI64 };
    llvm::FunctionCallee runtime(Runtime fn);

    llvm::LLVMContext& context_;
    DiagnosticEngine& diags_;
    const SourceManager& sources_;
    TypeChecker& checker_;
    std::unique_ptr<llvm::Module> module_;
    llvm::IRBuilder<> builder_;
    FunctionState* fn_ = nullptr; // the function being generated (owned by emitFunction)

    std::unordered_map<const FuncDecl*, llvm::Function*> functions_;
    std::unordered_map<const Symbol*, llvm::Value*> slots_; // variables' storage addresses
    std::unordered_map<std::string, llvm::Constant*> strings_;
    llvm::Function* globalInit_ = nullptr;
    std::unordered_set<std::string> reportedUnsupported_;
};

} // namespace alder
