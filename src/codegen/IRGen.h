#pragma once

#include "basic/Diagnostic.h"
#include "parse/AST.h"
#include "sema/Symbol.h"
#include "sema/Type.h"
#include "sema/TypeChecker.h"

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include <functional>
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
///
/// Heap objects (strings and lists) follow the layout in runtime/alder_rt.h. List and view
/// element access is generated inline for each element type; the runtime only allocates,
/// grows and copies.
///
/// The code is split by topic: IRGen.cpp (support check, declarations, statements),
/// IRGenExpr.cpp (scalar expressions and calls), IRGenHeap.cpp (strings, lists, views, loops
/// over them), IRGenFormat.cpp (`print`, `str`, equality of lists).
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
        std::string name;          // as shown in panic messages
        const Type* ret = nullptr; // the declared return type
        LoopTargets* loop = nullptr;
    };

    /// The elements of a list or view, checked to be in bounds of the list right now.
    struct Sequence {
        llvm::Value* data; // the first element
        llvm::Value* len;  // i64
    };

    /// The C runtime's functions (runtime/alder_rt.h).
    enum class Runtime {
        Panic,
        PanicIndex,
        PanicView,
        PowI64,
        StrConcat,
        StrEq,
        StrCmp,
        StrIndex,
        StrSubstr,
        Input,
        ListNew,
        ListGrow,
        ListCopyRange,
        ListConcat,
        ListExtend,
        ListRemove,
        BufInit,
        BufLit,
        BufI64,
        BufU64,
        BufF64,
        BufF32,
        BufBool,
        BufStr,
        BufStrRepr,
        BufPrintLine,
        BufToString,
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
    void declareRuntimeTypes();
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
    void emitFor(ForStmt* stmt);
    void emitForRange(ForStmt* stmt, CallExpr* range);
    void emitForEach(ForStmt* stmt);
    void emitMatch(MatchStmt* stmt);
    void emitMatchString(MatchStmt* stmt, llvm::Value* subject);
    void emitReturn(ReturnStmt* stmt);
    void emitAssert(AssertStmt* stmt);
    /// Run `body` once per element of a sequence, with the loop's break/continue targets set.
    void emitSequenceLoop(llvm::Value* seqValue, const Type* seqType, SourceSpan at,
                          const std::function<void(llvm::Value* index, llvm::Value* element)>& body);

    // ---- expressions ----
    llvm::Value* emitExpr(Expr* expr);
    /// `expr` converted to `target` where the language converts implicitly (a list passed as
    /// a view).
    llvm::Value* emitExprAs(Expr* expr, const Type* target);
    llvm::Value* emitLiteral(Expr* expr);
    llvm::Constant* emitConstant(const ConstValue& value, const Type* type);
    llvm::Value* emitUnary(UnaryExpr* un);
    llvm::Value* emitBinary(BinaryExpr* bin);
    llvm::Value* emitArithmetic(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at);
    llvm::Value* emitLogical(BinaryExpr* bin);
    llvm::Value* emitCompare(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at);
    llvm::Value* emitCompareChain(CompareChainExpr* chain);
    llvm::Value* emitDivide(llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at);
    llvm::Value* emitShift(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at);
    llvm::Value* emitCall(CallExpr* call);
    llvm::Value* emitUserCall(CallExpr* call, FuncDecl* fn);
    llvm::Value* emitBuiltinCall(CallExpr* call, const std::string& name);
    llvm::Value* emitMinMax(CallExpr* call, bool isMin);
    llvm::Value* emitConversion(llvm::Value* value, const Type* from, const Type* to);

    // ---- strings, lists and views (IRGenHeap.cpp) ----
    llvm::Constant* stringLiteral(const std::string& text);
    llvm::Constant* typeInfo(const Type* listType);
    llvm::Value* emitListLiteral(ListLiteralExpr* list);
    llvm::Value* emitIndex(IndexExpr* index);
    llvm::Value* emitSlice(SliceExpr* slice);
    llvm::Value* emitCopy(CopyExpr* copy);
    /// The address of element `index` (any integer type, may be negative) of a list or view,
    /// after the bounds check.
    llvm::Value* elementAddress(llvm::Value* seqValue, const Type* seqType, llvm::Value* index, const Type* indexType,
                                SourceSpan at);
    /// `loc` is the `AlderLoc` reported if a view no longer fits its list.
    Sequence sequence(llvm::Value* seqValue, const Type* seqType, llvm::Value* loc);
    llvm::Value* emitLen(llvm::Value* value, const Type* type);
    void emitAppend(llvm::Value* list, llvm::Value* element, const Type* listType);
    llvm::Value* emitPop(CallExpr* call);
    void emitExtend(llvm::Value* list, llvm::Value* source, const Type* sourceType, SourceSpan at);
    llvm::Value* emitConcat(llvm::Value* lhs, llvm::Value* rhs, const Type* type);
    llvm::Value* listToView(llvm::Value* list);
    llvm::Value* toIndex(llvm::Value* value, const Type* type);
    /// Python's slice rules: missing bounds default to the ends, negative bounds count from the
    /// end, and both are clamped, so a slice is never out of range. Returns {start, count}.
    std::pair<llvm::Value*, llvm::Value*> sliceBounds(llvm::Value* len, SliceExpr* slice);
    /// Store a heap reference into memory. Reference counting (§8) will retain the new value
    /// and release the old one here; for now it's a plain store.
    void storeValue(llvm::Value* value, llvm::Value* address, const Type* type);

    // ---- formatting and equality (IRGenFormat.cpp) ----
    llvm::Value* emitPrint(CallExpr* call);
    llvm::Value* emitStr(llvm::Value* value, const Type* type, SourceSpan at);
    /// Append `value` as `print` shows it; `quoted` gives the form used inside lists.
    void emitFormat(llvm::Value* buf, llvm::Value* value, const Type* type, bool quoted, llvm::Value* loc);
    llvm::Function* formatFunction(const Type* seqType);
    llvm::Value* emitEquals(llvm::Value* lhs, llvm::Value* rhs, const Type* type, llvm::Value* loc);
    llvm::Function* equalsFunction(const Type* seqType);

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
    /// Branch to a panic when `failed` is true, and continue on the other path.
    void checkOrPanic(llvm::Value* failed, const std::function<void()>& panic, const std::string& name);
    /// Call the runtime's panic with a message and this source location; ends the block.
    void emitPanic(const std::string& message, SourceSpan at);
    /// A constant `AlderLoc` for this source location in the current function.
    llvm::Constant* location(SourceSpan at);
    llvm::Constant* cString(const std::string& text);
    llvm::FunctionCallee runtime(Runtime fn);
    /// Generate a helper function (formatting, equality) without disturbing the current one.
    llvm::Function* helperFunction(const std::string& name, llvm::FunctionType* type,
                                   const std::function<void(llvm::Function*)>& body);
    uint64_t sizeOf(llvm::Type* type) const;

    llvm::LLVMContext& context_;
    DiagnosticEngine& diags_;
    const SourceManager& sources_;
    TypeChecker& checker_;
    std::unique_ptr<llvm::Module> module_;
    llvm::IRBuilder<> builder_;
    FunctionState* fn_ = nullptr; // the function being generated (owned by emitFunction)

    // Runtime layouts (see runtime/alder_rt.h).
    llvm::StructType* headerTy_ = nullptr;
    llvm::StructType* stringTy_ = nullptr;
    llvm::StructType* listTy_ = nullptr;
    llvm::StructType* viewTy_ = nullptr;
    llvm::StructType* bufTy_ = nullptr;
    llvm::StructType* locTy_ = nullptr;
    llvm::StructType* typeInfoTy_ = nullptr;

    std::unordered_map<const FuncDecl*, llvm::Function*> functions_;
    std::unordered_map<const Symbol*, llvm::Value*> slots_; // variables' storage addresses
    std::unordered_map<std::string, llvm::Constant*> cStrings_;
    std::unordered_map<std::string, llvm::Constant*> stringLiterals_;
    std::unordered_map<std::string, llvm::Constant*> locations_;
    std::unordered_map<const Type*, llvm::Constant*> typeInfos_;
    std::unordered_map<const Type*, llvm::Function*> formatFunctions_;
    std::unordered_map<const Type*, llvm::Function*> equalsFunctions_;
    llvm::Function* globalInit_ = nullptr;
    std::unordered_set<std::string> reportedUnsupported_;
};

} // namespace alder
