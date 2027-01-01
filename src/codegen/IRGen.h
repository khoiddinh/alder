#pragma once

#include "basic/Diagnostic.h"
#include "parse/AST.h"
#include "sema/Symbol.h"
#include "sema/Type.h"
#include "sema/TypeChecker.h"

#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace alder {

struct IRGenOptions {
    bool rcStats = false;       // --rc-stats: report allocations and frees at exit
    bool perftime = true;       // false with --no-perftime: `with perftime(...)` costs nothing
    bool checkOverflow = false; // -O0: integer overflow panics (optimised builds wrap)
    bool checkPointers = false; // -O0: every pointer use is checked against the live allocations
    bool debugInfo = false;     // -g: DWARF line tables, variables and types (IRGenDebug.cpp)
    bool optimized = false;     // -O1 and up (recorded in the debug info)
};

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
/// Strings, lists, views, maps, sets and objects are reference counted (see IRGenRefCount.cpp
/// for the rules).
///
/// The code is split by topic: IRGen.cpp (support check, declarations, statements),
/// IRGenExpr.cpp (scalar expressions and calls), IRGenHeap.cpp (strings, lists, views, loops
/// over them), IRGenMaps.cpp (maps and sets), IRGenClasses.cpp (objects, methods, interfaces),
/// IRGenFormat.cpp (`print`, `str`, equality), IRGenRefCount.cpp (ownership, cleanup and
/// copying).
class IRGen {
public:
    using Options = IRGenOptions;

    /// What one pass over a function's body found out about its variables.
    struct Lifetimes {
        std::unordered_set<const Symbol*> reassigned; // assigned again after being declared
        std::unordered_set<const Symbol*> refPassed;  // passed as a `ref` argument somewhere
        std::unordered_set<const NameExpr*> lastUses; // uses after which the variable is never read
    };

    IRGen(llvm::LLVMContext& context, DiagnosticEngine& diags, const SourceManager& sources, TypeChecker& checker,
          Options options = {});

    /// Fills `into` (an empty module set up for the target) with the program's IR. Returns null
    /// when the program uses something code generation doesn't support yet (each use is
    /// reported).
    std::unique_ptr<llvm::Module> generate(ModuleNode* module, std::unique_ptr<llvm::Module> into);

private:
    /// Where `break` and `continue` jump in the innermost loop.
    struct LoopTargets {
        llvm::BasicBlock* breakTo;
        llvm::BasicBlock* continueTo;
        size_t scopeDepth; // scopes from this index on end when leaving the loop's body
    };

    /// A class's object layout, vtable and generated functions (IRGenClasses.cpp).
    struct ClassLayout {
        const Symbol* sym = nullptr;
        llvm::StructType* type = nullptr;                       // {header, base fields…, own fields…}
        std::vector<const Symbol*> fields;                      // instance fields, base class first
        std::unordered_map<const Symbol*, unsigned> fieldIndex; // field -> struct element
        std::vector<FuncDecl*> vtable;                          // slot -> this class's implementation
        std::unordered_map<std::string, unsigned> slots;        // method name -> slot
        std::vector<const Symbol*> subclasses;                  // direct ones
        llvm::GlobalVariable* info = nullptr;                   // AlderClassInfo, then the vtable
        llvm::Function* ctor = nullptr;                         // alder.C.new
        llvm::Function* initAt = nullptr; // alder.C.init: the same, for an object already allocated (first argument)
        FuncDecl* init = nullptr;         // the `__init__` it runs, if any
    };

    /// A counted value (string, list or view) and its type.
    struct Counted {
        llvm::Value* value;
        const Type* type;
    };

    /// A `with perftime("label"):` block being timed: recorded when its scope is left.
    struct Timer {
        llvm::Constant* site;
        llvm::Value* start; // the slot holding the start time
    };

    /// The counted variables of one block, released when the block is left (each entry's
    /// `value` is the variable's slot), and the timers that stop there.
    /// Something a scope does when it's left: a deferred statement, or freeing a `with` buffer.
    struct ScopeExit {
        Stmt* deferred;
        llvm::Value* buffer; // the slot holding it
        SourceSpan at;
    };

    struct Scope {
        std::vector<ScopeExit> exits; // run first, last registered first
        std::vector<Counted> slots;
        std::vector<Timer> timers;
        BlockStmt* finally = nullptr;      // a `try` statement's: run whenever the scope is left
        LoopTargets* loop = nullptr;       // the loop around that `try` (for `break` in `finally`)
        bool region = false;               // a `region:`: its arena is freed when the scope is left
        llvm::Value* group = nullptr;      // a `with threads:` block's group: waited for when it's left
        llvm::Value* lockedFrom = nullptr; // a `with x:` block's: the lock goes back to this mark
    };

    /// Where an error raised inside a `try:` block (or a `try?` operand) goes: its error is
    /// stored in `errSlot`, the scopes from `scopeDepth` on and the full expressions from
    /// `fullExprDepth` on are left, and control goes to `dispatch`.
    struct Handler {
        size_t scopeDepth;
        size_t fullExprDepth;
        llvm::BasicBlock* dispatch;
        llvm::AllocaInst* errSlot;
    };

    class FullExpr;

    /// A struct's value layout and generated functions (IRGenStructs.cpp).
    struct StructLayout {
        const Symbol* sym = nullptr;
        llvm::StructType* type = nullptr;                       // the fields, inline
        std::vector<const Symbol*> fields;                      // instance fields, in order
        std::unordered_map<const Symbol*, unsigned> fieldIndex; // field -> struct element
        FuncDecl* init = nullptr;                               // `__init__`, if any
        llvm::Function* ctor = nullptr;                         // alder.S.new, with `__init__`
        llvm::StructType* boxType = nullptr;                    // {header, struct}, as an interface value
        llvm::GlobalVariable* boxInfo = nullptr;
    };

    /// State for the function being generated.
    struct FunctionState {
        FunctionState(llvm::Function* fn, std::string name, const Type* ret)
            : fn(fn), name(std::move(name)), ret(ret) {}
        llvm::Function* fn = nullptr;
        std::string name;          // as shown in panic messages
        const Type* ret = nullptr; // the declared return type
        LoopTargets* loop = nullptr;
        std::vector<Scope> scopes;
        std::vector<Counted>* temps = nullptr; // the current full expression's temporaries
        Lifetimes lifetimes;
        std::unordered_set<const Symbol*> owned; // variables whose slot holds a count of its own
        Symbol* self = nullptr;                  // in a method: its `self` parameter
        bool raises = false;                     // returns its error with its value (§12)
        std::vector<Handler> handlers;           // innermost last
        std::vector<FullExpr*> fullExprs;        // the full expressions being evaluated, innermost last
        /// In a program with threads: how many holds of the shared-access lock this thread has
        /// at a statement's start. A statement that took the lock goes back to it at its end
        /// (IRGenThreads.cpp).
        llvm::Value* lockMark = nullptr;
        /// Whether the statement being generated writes to the heap or a global: then the
        /// shared objects it touches are locked for writing.
        bool writes = false;
        /// With -g: variables to describe once the entry block is complete (IRGenDebug.cpp).
        struct DebugVariable {
            const Symbol* sym;
            llvm::Value* storage;
            unsigned argNo; // 1-based for parameters, 0 for locals
        };
        std::vector<DebugVariable> debugVariables;
    };

    /// The temporaries of one full expression: counted values made while evaluating it, which
    /// are released once it's done, before the statement branches, returns or ends.
    class FullExpr {
    public:
        explicit FullExpr(IRGen& gen);
        ~FullExpr(); // finishes, if `finish` wasn't called and the block is still open
        FullExpr(const FullExpr&) = delete;
        FullExpr& operator=(const FullExpr&) = delete;
        void finish();
        /// Release the temporaries made so far, on a path that leaves the expression (an error).
        void emitReleases();

    private:
        IRGen& gen_;
        std::vector<Counted> temps_;
        std::vector<Counted>* outer_;
        bool finished_ = false;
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
        StrOrd,
        StrChr,
        StrSubstr,
        Input,
        ListNew,
        ListGrow,
        ListCopyRange,
        ListConcat,
        ListExtend,
        ListTruncate,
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
        RetainSlow,
        ReleaseSlow,
        Free,
        DeepCopy,
        TakeOrCopy,
        Freeze,
        RcStats,
        StrContains,
        MapNew,
        MapGet,
        MapFind,
        MapContains,
        MapSet,
        MapDelete,
        MapPop,
        MapKeys,
        MapValues,
        MapItems,
        GcCollect,
        RegionEnter,
        RegionExit,
        RegionRescue,
        RawAlloc,
        RawFree,
        RawAllocChecked,
        RawFreeChecked,
        RawCheck,
        SetUnion,
        SetIntersection,
        SetDifference,
        MapFirst,
        MapLast,
        MapRange,
        MapIterInit,
        MapNext,
        MapEq,
        BufMap,
        StrAppend,
        StrAppendBuf,
        ObjectInitStack,
        ListInitStack,
        PerfNow,
        PerfRecord,
        ObjectNew,
        BufObject,
        ParseInt,
        ParseFloat,
        ReportError,
        SpawnBegin,
        SpawnEnv,
        SpawnCopyArg,
        SpawnStart,
        ThreadJoin,
        ThreadError,
        ThreadDone,
        GroupEnter,
        GroupExit,
        JoinProgram,
        Share,
        ShareInto,
        Lock,
        LockGlobals,
        LockBlock,
        ReadWait,
        Quiescent,
        LockReleaseTo,
        ChannelNew,
        ChannelSend,
        ChannelRecv,
        ChannelClose,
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
    void emitEntryPoint(FuncDecl* userMain, llvm::Function* dropGlobals);
    /// `alder.drop_globals`, which releases the counted globals at exit (null when there are none).
    llvm::Function* emitDropGlobals(ModuleNode* module);

    // ---- statements ----
    void emitBlock(BlockStmt* block);
    void emitStmt(Stmt* stmt);
    void emitStmtKind(Stmt* stmt);
    void emitAssign(AssignStmt* assign);
    void emitIf(IfStmt* stmt);
    void emitWhile(WhileStmt* stmt);
    void emitFor(ForStmt* stmt);
    void emitForRange(ForStmt* stmt, CallExpr* range);
    void emitForEach(ForStmt* stmt);
    void emitMatch(MatchStmt* stmt);
    void emitMatchString(MatchStmt* stmt, llvm::Value* subject);
    void emitMatchOptional(MatchStmt* stmt, llvm::Value* subject);
    void emitMatchClass(MatchStmt* stmt, llvm::Value* subject);

    /// Type-based alias information: a list's length, capacity and data pointer are never
    /// the same memory as an element or a field, so storing to `pts[i].x` doesn't make the
    /// optimiser load the list's data pointer and length again (IRGenStructs.cpp).
    void annotateAliasing();

    // ---- tuples (IRGenStructs.cpp) ----
    /// Structs and tuples: plain LLVM structs, counted through their fields.
    static bool isRecord(const Type* type) { return isStructType(type) || type->is(TypeKind::Tuple); }
    /// A struct's field types, or a tuple's element types.
    std::vector<const Type*> recordFields(const Type* type);

    // ---- which objects the cycle collector tracks (IRGenCycles.cpp) ----
    /// A kind of heap object: a list, map or set type, or a class, or a struct (its box).
    using HeapNode = std::pair<const Type*, const Symbol*>;
    /// Whether objects of this kind can be part of a cycle, so their type info gets ALDER_TYPE_GC.
    bool mayFormCycle(HeapNode node);
    /// The kinds of object a value of `type` can refer to directly.
    void heapTargets(const Type* type, std::vector<HeapNode>& out);
    std::vector<HeapNode> heapChildren(HeapNode node);
    std::vector<const Symbol*> heapClasses_, heapStructs_;
    std::map<HeapNode, bool> cyclic_;
    llvm::Value* emitTuple(TupleExpr* tuple);
    void emitUnpack(UnpackStmt* unpack);
    /// `<`, `<=`, `>`, `>=` on tuples: element by element, as in Python.
    llvm::Value* emitTupleOrder(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at);

    // ---- structs (IRGenStructs.cpp) ----
    StructLayout& structLayout(const Symbol* sym);
    static bool isStructType(const Type* type) { return type->is(TypeKind::Class) && type->isStruct(); }
    void declareStructs(ModuleNode* module);
    void storeDefaults(llvm::Value* address, const StructLayout& layout);
    void emitStructConstructor(ClassDecl* cls);
    llvm::Value* emitStructConstruct(CallExpr* call, Symbol* sym);
    /// The address of a variable, field or list element `expr` names, or null if it isn't one.
    /// `memo` keeps the values of the parts (lists, indices, objects) to work it out again later.
    using PlaceMemo = std::unordered_map<const Expr*, llvm::Value*>;
    llvm::Value* placeAddress(Expr* expr, PlaceMemo* memo = nullptr);
    /// Whether `expr` is a variable, or a field of a struct that is (so stays where it is).
    static bool inVariable(const Expr* expr);
    /// A struct method's `self`: the receiver's own storage, or a temporary copy.
    llvm::Value* receiverAddress(Expr* expr);
    /// Each counted reference inside a value (`maybeNull` where `none` may leave it null).
    void forEachRef(llvm::Value* value, const Type* type, bool maybeNull,
                    const std::function<void(llvm::Value*, bool)>& fn);
    /// The byte offsets of the counted references inside a value of `type`, from `base`.
    void refOffsets(const Type* type, int64_t base, std::vector<int64_t>& out);
    llvm::Constant* refOffsetArray(const std::vector<int64_t>& offsets, const std::string& name);
    /// The ALDER_KIND_STRUCT type info for list elements or map values of `type`.
    llvm::Constant* structElementInfo(const Type* type);
    FuncDecl* structMethod(const Type* type, const char* name);
    /// A deep copy (+1) of a borrowed value.
    llvm::Value* copyValue(llvm::Value* value, const Type* type);
    llvm::Value* freezeStruct(llvm::Value* value, const Type* type);
    llvm::Value* structEquals(llvm::Value* lhs, llvm::Value* rhs, const Type* type, llvm::Value* loc);
    void formatStruct(llvm::Value* buf, llvm::Value* value, const Type* type, llvm::Value* loc);
    llvm::StructType* boxType(const Symbol* sym);
    llvm::Constant* boxInfo(const Symbol* sym);
    llvm::Constant* boxItable(const Symbol* sym, const Symbol* iface);
    /// A new box (+1) holding the (owned) struct value, as an interface value.
    llvm::Value* boxStruct(llvm::Value* value, const Symbol* sym, const Symbol* iface);
    /// Whether converting `from` to `to` boxes a struct (which makes a new object).
    static bool boxes(const Type* from, const Type* to);
    /// Whether a parameter is passed as the address of a copy the caller keeps (large structs
    /// the callee can't modify).
    bool byPointer(const Type* type, ParamMode mode);

    // ---- errors (IRGenErrors.cpp) ----
    /// What a function returns: its value, or with `raises`, `{value, Error*}` (just the error
    /// for `void`).
    llvm::Type* returnType(const Signature& sig);
    /// After a call to a raising function: on an error, raise it here; else its value.
    llvm::Value* checkRaised(llvm::Value* result);
    /// Raise `err` (owned) from here: to the innermost handler, or out of the function, leaving
    /// scopes (and running `finally` blocks) on the way. Leaves the block closed.
    void emitRaise(llvm::Value* err);
    /// Return `value` (null for none) from the function being generated, with no error.
    void emitRet(llvm::Value* value);
    void emitRaiseStmt(RaiseStmt* stmt);
    void emitTry(TryStmt* stmt);
    llvm::Value* emitTryExpr(TryExpr* expr);
    /// Whether the error object `err` is a `cls` (or a subclass).
    llvm::Value* isInstance(llvm::Value* err, const Symbol* cls);
    /// `int(s)`, `float(s)`: parse, raising ValueError on bad input.
    llvm::Value* emitParse(llvm::Value* text, const Type* to);
    /// Run scope `index`'s `finally` with only the scopes outside it.
    void emitFinally(size_t index);
    void emitReturn(ReturnStmt* stmt);
    /// A condition (or `match` subject) as its own full expression, finished before branching.
    llvm::Value* emitCondition(Expr* cond);
    /// A value a loop or `match` keeps using: borrowed if no statement can replace it, else
    /// held with a count of its own in a hidden variable of the current scope.
    llvm::Value* emitHeld(Expr* expr, const std::string& name);
    void emitAssert(AssertStmt* stmt);
    /// `with perftime("label"):` (the only `with` supported so far).
    void emitWith(WithStmt* stmt);
    /// The static `AlderPerfSite` for a timed label (one per name).
    llvm::Constant* perfSite(const std::string& name);
    /// Run `body` once per element of a sequence, with the loop's break/continue targets set
    /// and a scope of its own. The element passed to `body` has a count of its own.
    void emitSequenceLoop(llvm::Value* seqValue, const Type* seqType, SourceSpan at,
                          const std::function<void(llvm::Value* index, llvm::Value* element)>& body,
                          bool byRef = false); // byRef: the element's address, not a counted copy

    // ---- expressions ----
    /// `expr`'s value, borrowed: valid until the current full expression ends (a value made
    /// for it, or one that could change meanwhile, is kept alive as a temporary).
    llvm::Value* emitExpr(Expr* expr);
    /// The same, converted to `target` where the language converts implicitly (a list passed
    /// as a view).
    llvm::Value* emitExprAs(Expr* expr, const Type* target);
    /// The value itself, without any reference counting: borrowed or owned as
    /// `producesOwned` says.
    llvm::Value* emitRaw(Expr* expr);
    llvm::Value* emitLiteral(Expr* expr);
    llvm::Constant* emitConstant(const ConstValue& value, const Type* type);
    llvm::Value* emitUnary(UnaryExpr* un);
    llvm::Value* emitBinary(BinaryExpr* bin);
    llvm::Value* emitArithmetic(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at,
                                const Type* rhsType = nullptr);
    // ---- raw memory (§18, IRGenUnsafe.cpp) ----
    void declareExtern(FuncDecl* fn, const Signature& sig);
    /// A top-level name as the IR spells it: `geometry.Point` for one from an imported module.
    static std::string irName(const Symbol* sym) {
        return sym->module.empty() ? sym->name : sym->module + "." + sym->name;
    }
    llvm::Value* emitAlloc(CallExpr* call);
    void emitRawFree(llvm::Value* p, SourceSpan at);
    /// `p + n`, `p - n`, `q - p`.
    llvm::Value* emitPtrArithmetic(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type,
                                   const Type* rhsType);
    /// `&p[i]`, checked against the live allocations in a debug build.
    llvm::Value* ptrElement(llvm::Value* p, const Type* ptrType, llvm::Value* index, SourceSpan at);
    /// Run a scope's exits: its deferred statements and `with` buffers, in reverse.
    void emitScopeExits(size_t index);
    llvm::Value* emitLogical(BinaryExpr* bin);
    llvm::Value* emitCompare(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at);
    llvm::Value* emitCompareChain(CompareChainExpr* chain);
    llvm::Value* emitConditional(ConditionalExpr* c);

    // ---- threads (IRGenThreads.cpp) ----
    /// Whether the program spawns: only then is anything locked or shared.
    bool threaded_ = false;
    int spawnSites_ = 0; // for the trampolines' names
    /// The type info of a thread handle or a channel: its kind, and its result or values.
    llvm::Constant* threadTypeInfo(const Type* type);
    llvm::Value* emitSpawn(SpawnExpr* spawn);
    llvm::Value* emitJoin(CallExpr* call, MemberExpr* member);
    llvm::Value* emitThreadDone(MemberExpr* member);
    llvm::Value* emitChannelNew(const Type* type);
    llvm::Value* emitChannelRecv(llvm::Value* ch, const Type* elem, llvm::Value** ok);
    llvm::Value* emitChannelMethod(CallExpr* call, MemberExpr* member);
    void emitChannelLoop(ForStmt* stmt);
    void emitWithThreads(WithStmt* stmt);
    void emitLock(WithStmt* stmt);
    /// This thread's lock depth (a thread-local the runtime keeps).
    llvm::Value* lockDepth();
    /// The lock mark for a function's statements, read on entry.
    void startLocking();
    /// Whether `stmt` writes to the heap or a global (an assignment to an element, a field or
    /// a global), so its locks are taken for writing.
    bool writesShared(Stmt* stmt);
    /// Tell the runtime's functions whether the statement writes (`alder_lock_write`).
    void setLockWrite(bool write);
    /// Whether `obj` is shared and not frozen (false for null when `maybeNull`).
    llvm::Value* sharedTest(llvm::Value* obj, bool maybeNull);
    /// Before reading or writing `obj`'s contents: take the lock if it's shared and not frozen.
    void lockIfShared(llvm::Value* obj);
    /// Before reading or writing a global or a static field.
    void lockGlobal(Symbol* sym);
    /// Give the lock back to the current mark: at a statement's end, before calling code
    /// (which takes it again if it needs it), and on return.
    void releaseLock();
    /// A list header's field, `index` (kListLen...), after `lockIfShared`.
    llvm::Value* listField(llvm::Value* list, unsigned index);
    /// Whether the current statement's plain reads go without locks: it only reads, in a
    /// program that spawns.
    bool lockFreeReads() const;
    /// A number or bool global (or static field) read without a lock; null if it isn't one.
    /// A reference comes counted; `borrowed` gives the count to the statement's temporaries.
    llvm::Value* readGlobalLockFree(Symbol* sym, const Type* type, bool borrowed);
    /// `load()` (loads only: no stores, calls or branches), read without a lock: for a shared
    /// object (or the globals, with a null `obj`), validated against its lock word's version
    /// and read again if a writer was at work; an object no other thread sees is just read.
    /// `own`, if given, takes a count of a reference read (inside the check, so the object
    /// can't be freed first: see "Freeing shared objects" in runtime/thread.c); `undo` gives
    /// it back when the read must be done again.
    llvm::Value* lockFreeRead(llvm::Value* obj, const std::function<llvm::Value*()>& load,
                              const std::function<void(llvm::Value*)>& own = nullptr,
                              const std::function<void(llvm::Value*)>& undo = nullptr);
    /// A reference this way: one pointer, never null (an object, string, list, map, set, thread
    /// or channel).
    bool readsLockFreeRef(const Type* type);
    /// Read without a lock: a number, bool or pointer (one load), or such a reference.
    bool readsLockFree(const Type* type);
    /// A quiescent point: this thread holds no reference it hasn't counted (loop steps and
    /// function entries, in a program that spawns).
    void quiescent();
    /// An object header that's never counted or freed (read in place of a missing element).
    llvm::Constant* immortalObject();
    llvm::Constant* immortal_ = nullptr;
    /// The object a list or view value refers to (a view's list), or null for other types.
    llvm::Value* heapObjectOf(llvm::Value* value, const Type* type);
    /// Mark what `value` refers to shared.
    void shareValue(llvm::Value* value, const Type* type);
    /// Before storing `value` in `container`: shared too if the container is.
    void shareInto(llvm::Value* container, llvm::Value* value, const Type* type);
    bool isGlobalSlot(Symbol* sym);
    llvm::Value* emitDivide(llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at);
    /// `%` as in C: the result has the dividend's sign.
    llvm::Value* emitRemainder(llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at);
    llvm::Value* emitShift(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at);
    llvm::Value* emitCall(CallExpr* call);
    llvm::Value* emitUserCall(CallExpr* call, FuncDecl* fn);
    /// Pass `call`'s arguments as `sig` says (after `self`, for a method) and call `callee`.
    /// Returns null for a void call.
    llvm::Value* emitCallWith(CallExpr* call, const Signature& sig, llvm::FunctionCallee callee, llvm::Value* self,
                              const char* name);
    llvm::Value* emitBuiltinCall(CallExpr* call, const std::string& name);
    /// `atomic.load`, `store`, `swap`, `cas`, `add`, `sub`, with the order (0 relaxed to 4 seq_cst).
    llvm::Value* emitAtomic(CallExpr* call, const std::string& op, int order);
    llvm::Value* emitMinMax(CallExpr* call, bool isMin);
    llvm::Value* emitConversion(llvm::Value* value, const Type* from, const Type* to);

    // ---- classes and interfaces (IRGenClasses.cpp) ----
    ClassLayout& layoutOf(const Symbol* cls);
    /// Layouts, methods, static fields, type infos and constructors of every class.
    void declareClasses(ModuleNode* module);
    void emitClassInfo(ClassLayout& layout);
    void declareConstructor(ClassDecl* cls);
    /// Runs a class's `__del__` and its bases' (for its type info); null if none has one.
    llvm::Constant* dropFunction(const Symbol* cls);
    bool hasDrops_ = false; // some class has `__del__`
    void emitConstructor(ClassDecl* cls);
    /// Static field defaults, run with the global initialisers.
    void emitStaticFieldInits(ModuleNode* module);
    std::vector<Symbol*> countedStaticFields(ModuleNode* module);
    llvm::Value* fieldAddress(llvm::Value* obj, const ClassLayout& layout, const Symbol* field);
    /// The storage of `obj.f` or `C.static_f`.
    llvm::Value* memberAddress(MemberExpr* member);
    /// `obj.f`, with a count of its own.
    llvm::Value* emitMember(MemberExpr* member);
    /// Whether a subclass of `cls` (at any depth) overrides the method `name`.
    bool overriddenBelow(const Symbol* cls, const std::string& name);
    /// The one class whose objects (its own, or its subclasses') can be behind a value of this
    /// interface, or null when there are more, or a struct implements it.
    const Symbol* soleImplementer(const Symbol* iface);
    std::vector<const Symbol*> allTypes_; // every class and struct in the program
    /// The function to call for `fn` on `obj`, whose static class is `cls`: `fn` itself, or a
    /// vtable lookup when subclasses override it.
    llvm::Value* methodTarget(llvm::Value* obj, const Symbol* cls, FuncDecl* fn);
    llvm::Value* emitConstruct(CallExpr* call, Symbol* cls);
    /// Constructor calls whose object lives in the calling function's frame (§23,
    /// `findStackObjects`).
    std::unordered_set<const Expr*> stackObjects_;
    /// A new list of `type` with room for `cap` elements: in the frame if `site` is one of
    /// `stackObjects_`, else on the heap.
    llvm::Value* emitNewList(const Expr* site, const Type* type, int64_t cap);
    llvm::Value* emitMethodCall(CallExpr* call, MemberExpr* member);
    llvm::FunctionType* functionType(const Signature& sig, bool method);
    /// Call the dunder `name` on `self` (of class `type`) with values already computed; null
    /// if the class doesn't define it.
    llvm::Value* emitDunderCall(llvm::Value* self, const Type* type, const char* name,
                                const std::vector<llvm::Value*>& args, const std::vector<const Type*>& argTypes = {});
    /// Whether values of this type are objects whose methods implement operators.
    static bool hasDunders(const Type* type) { return type->is(TypeKind::Class) || type->is(TypeKind::Interface); }
    llvm::Constant* itable(const Symbol* cls, const Symbol* iface);
    llvm::Function* virtualThunk(const Symbol* cls, FuncDecl* fn);
    llvm::Value* toInterface(llvm::Value* obj, const Symbol* cls, const Symbol* iface);
    /// The implicit conversions of a value stored as `to`: a list to a view, a class to an
    /// interface it implements, and a value (or `none`) to an optional.
    llvm::Value* convert(llvm::Value* value, const Type* from, const Type* to);
    /// Whether `convert` changes the value's type.
    static bool converts(const Type* from, const Type* to);

    // ---- optionals (IRGenOptionals.cpp) ----
    /// Whether this optional type is its value's own type, with null for `none`.
    bool isNullable(const Type* optional);
    llvm::Value* isSome(llvm::Value* value, const Type* optional);
    /// The value inside an optional that isn't `none`.
    llvm::Value* unwrap(llvm::Value* value, const Type* optional);
    llvm::Value* wrapSome(llvm::Value* value, const Type* optional);
    /// `someFn` of the value if there is one, else zero (null) of `resultType`.
    llvm::Value* mapSome(llvm::Value* value, const Type* optional, llvm::Type* resultType,
                         const std::function<llvm::Value*(llvm::Value*)>& someFn);
    llvm::Value* convertOptional(llvm::Value* value, const Type* from, const Type* to);
    llvm::Constant* interfaceTypeInfo(const Type* iface);

    // ---- strings, lists and views (IRGenHeap.cpp) ----
    llvm::Constant* stringLiteral(const std::string& text);
    /// The type info of a list, map or set type.
    llvm::Constant* typeInfo(const Type* type);
    /// The type info a container records for elements (or values) of this type: null unless
    /// they're counted.
    llvm::Constant* elementTypeInfo(const Type* elem);
    /// The type info of a view stored in a list: it tells the runtime the element holds a list.
    llvm::Constant* viewTypeInfo(const Type* viewType);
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
    void emitListSetLen(llvm::Value* list, llvm::Value* n, const Type* listType);
    void emitExtend(llvm::Value* list, llvm::Value* source, const Type* sourceType, SourceSpan at);
    llvm::Value* emitConcat(llvm::Value* lhs, llvm::Value* rhs, const Type* type);
    /// Whether `expr` builds a string out of pieces (strings joined with `+`, and `str(x)`)
    /// that are better written one after another into a buffer than made into strings of their
    /// own: with more than two pieces, or any `str(x)` of something not a string.
    bool buildsString(const Expr* expr);
    /// Write `expr`'s text into `buf`, piece by piece, in evaluation order.
    void emitStringPieces(llvm::Value* buf, Expr* expr);
    llvm::Value* listToView(llvm::Value* list);
    /// A new list (+1) with a view's elements (nested lists copied too).
    llvm::Value* copyView(llvm::Value* view, const Type* type, Expr* operand);
    llvm::Value* toIndex(llvm::Value* value, const Type* type);
    /// Python's slice rules: missing bounds default to the ends, negative bounds count from the
    /// end, and both are clamped, so a slice is never out of range. Returns {start, count}.
    std::pair<llvm::Value*, llvm::Value*> sliceBounds(llvm::Value* len, SliceExpr* slice);
    /// Replace what `address` holds with `value` (owned): store it, then release the old value
    /// (in that order, so `a = a` is safe).
    void storeValue(llvm::Value* value, llvm::Value* address, const Type* type);

    // ---- maps and sets (IRGenMaps.cpp) ----
    llvm::Value* emitMapLiteral(MapLiteralExpr* map);
    llvm::Value* emitSetLiteral(SetLiteralExpr* set);
    /// A stack slot holding `value`, for passing a key or value to the runtime by address.
    llvm::Value* spill(llvm::Value* value, const char* name);
    /// `m[k]`: the value, with a count of its own.
    llvm::Value* emitMapIndex(IndexExpr* index);
    /// `m[k] = v` and `m[k] op= v`, inside the statement's full expression.
    void emitMapAssign(AssignStmt* assign, IndexExpr* target);
    llvm::Value* emitMapMethod(CallExpr* call, MemberExpr* member);
    /// `x in c` for maps, sets, lists, views and strings.
    llvm::Value* emitMembership(llvm::Value* item, llvm::Value* container, const Type* containerType, SourceSpan at);
    llvm::Function* containsFunction(const Type* elem);
    /// `for k in m`, `for x in s` and `for k, v in m.items()`.
    void emitMapLoop(ForStmt* stmt, Expr* source, bool items);
    /// Helpers the runtime calls for each value when printing or comparing maps.
    llvm::Function* valueFormatFunction(const Type* type);
    llvm::Function* valueEqualsFunction(const Type* type);

    // ---- formatting and equality (IRGenFormat.cpp) ----
    llvm::Value* emitPrint(CallExpr* call);
    llvm::Value* emitStr(llvm::Value* value, const Type* type, SourceSpan at);
    /// Append `value` as `print` shows it; `quoted` gives the form used inside lists.
    void emitFormat(llvm::Value* buf, llvm::Value* value, const Type* type, bool quoted, llvm::Value* loc);
    llvm::Function* formatFunction(const Type* seqType);
    llvm::Value* emitEquals(llvm::Value* lhs, llvm::Value* rhs, const Type* type, llvm::Value* loc);
    llvm::Function* equalsFunction(const Type* seqType);

    // ---- reference counting (IRGenRefCount.cpp) ----
    bool isCounted(const Type* type);
    bool structCounted(const Type* type);
    llvm::Function* retainOptionalFunction();
    void emitRetain(llvm::Value* value, const Type* type);
    /// Accepts null (a variable that was moved from).
    void emitRelease(llvm::Value* value, const Type* type);
    llvm::Function* refCountFunction(bool retain);
    /// Whether `emitRaw(expr)` gives a value with a count of its own (+1), like a call's result
    /// or a new list, rather than one borrowed from a variable or a constant.
    bool producesOwned(const Expr* expr);
    /// `expr` with a count of its own, for storing.
    llvm::Value* emitOwned(Expr* expr, const Type* as);
    /// Like `emitOwned`, but a variable's last use (or any use in `return`) moves its value
    /// out instead of retaining it.
    llvm::Value* emitMovable(Expr* expr, const Type* as, bool returning);
    /// `copy(operand)`, and arguments to `copy` parameters: a deep copy, or the object itself
    /// when nothing else can see it. Owned.
    llvm::Value* emitCopyOf(Expr* operand, const Type* as);
    /// An owned value for a `final` variable: lists are frozen (copied first if shared).
    llvm::Value* emitFreeze(llvm::Value* value, const Type* type);
    /// Whether a variable read can be borrowed without retaining: nothing can replace its
    /// value during one statement (or, with `acrossStatements`, during a loop or `match`).
    bool stable(const NameExpr* name, bool acrossStatements);
    bool movable(const NameExpr* name, bool returning);
    void addTemp(llvm::Value* value, const Type* type);
    void pushScope();
    /// Release the innermost scope's variables (if the block is still open) and drop it.
    void popScope();
    /// Release the variables of scopes `from` and deeper, for `break`, `continue`, `return`.
    void releaseScopes(size_t from);
    /// Store a variable's first value (owned) and, if it's counted, release it when its
    /// scope ends.
    void initVariable(Symbol* sym, llvm::Value* value);
    /// A `match` binding to (part of) the subject, which is held for the whole `match`: if
    /// nothing replaces the binding, it borrows the value (no count, never released or moved
    /// from); otherwise it gets a count of its own, like any variable.
    void bindToSubject(Symbol* sym, llvm::Value* value, const Type* type);
    Lifetimes analyzeLifetimes(FuncDecl* fn);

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
    /// `lhs op rhs` on integers: wraps, or with checkOverflow panics if the result doesn't fit.
    llvm::Value* emitIntOp(BinaryOp op, llvm::Value* lhs, llvm::Value* rhs, const Type* type, SourceSpan at);
    /// A constant `AlderLoc` for this source location in the current function.
    llvm::Constant* location(SourceSpan at);
    llvm::Constant* cString(const std::string& text);
    llvm::FunctionCallee runtime(Runtime fn);
    /// Generate a helper function (formatting, equality) without disturbing the current one.
    llvm::Function* helperFunction(const std::string& name, llvm::FunctionType* type,
                                   const std::function<void(llvm::Function*)>& body);
    uint64_t sizeOf(llvm::Type* type) const;

    // ---- Debug information, with -g (IRGenDebug.cpp) ----
    /// The compile unit, and the module flags a debugger needs.
    void startDebugInfo(FileID mainFile);
    void finishDebugInfo();
    /// Describe a generated function as the code at `at`, and make instructions inserted into
    /// it from now on carry that line until `DebugLine` says otherwise.
    void debugFunction(llvm::Function* f, SourceSpan at, const std::string& name);
    /// Record a variable's storage to describe when the function is done.
    void debugVariable(const Symbol* sym, llvm::Value* storage, unsigned argNo = 0);
    /// Describe the current function's recorded variables.
    void finishDebugFunction();
    void attachDebugLocation(llvm::Instruction* inst);
    llvm::DIFile* debugFile(FileID file);
    llvm::DIType* debugType(const Type* type);
    /// While it lives, instructions inserted into the current function carry `at`'s line.
    class DebugLine {
    public:
        DebugLine(IRGen& gen, SourceSpan at);
        ~DebugLine();
        DebugLine(const DebugLine&) = delete;
        DebugLine& operator=(const DebugLine&) = delete;

    private:
        IRGen& gen_;
        llvm::Function* fn_ = nullptr;
        llvm::DILocation* saved_ = nullptr;
    };

    std::unique_ptr<llvm::DIBuilder> di_;
    llvm::DICompileUnit* diUnit_ = nullptr;
    std::unordered_map<uint32_t, llvm::DIFile*> diFiles_;
    std::unordered_map<const Type*, llvm::DIType*> diTypes_;
    std::unordered_map<llvm::Function*, llvm::DILocation*> debugLines_; // each function's current line

    llvm::LLVMContext& context_;
    DiagnosticEngine& diags_;
    const SourceManager& sources_;
    TypeChecker& checker_;
    Options options_;
    std::unique_ptr<llvm::Module> module_;
    // Every instruction the builder inserts passes through `attachDebugLocation` (IRGenDebug.cpp).
    llvm::IRBuilder<llvm::ConstantFolder, llvm::IRBuilderCallbackInserter> builder_;
    FunctionState* fn_ = nullptr; // the function being generated (owned by emitFunction)

    // Runtime layouts (see runtime/alder_rt.h).
    llvm::StructType* headerTy_ = nullptr;
    llvm::StructType* stringTy_ = nullptr;
    llvm::StructType* listTy_ = nullptr;
    llvm::StructType* viewTy_ = nullptr;
    llvm::StructType* bufTy_ = nullptr;
    llvm::StructType* locTy_ = nullptr;
    llvm::StructType* typeInfoTy_ = nullptr;
    llvm::StructType* mapTy_ = nullptr;       // only the fields generated code reads (`len`)
    llvm::StructType* mapIterTy_ = nullptr;   // AlderMapIter
    llvm::StructType* classInfoTy_ = nullptr; // AlderClassInfo (its vtable follows)
    llvm::StructType* interfaceTy_ = nullptr; // an interface value: {object, itable}
    std::unordered_map<const Symbol*, ClassLayout> classes_;
    std::unordered_map<const Symbol*, StructLayout> structs_;
    std::unordered_map<std::string, llvm::Constant*> itables_;
    std::unordered_map<const Symbol*, const Symbol*> soleImplementers_;

    std::unordered_map<const FuncDecl*, llvm::Function*> functions_;
    std::unordered_map<const Symbol*, llvm::Value*> slots_; // variables' storage addresses
    std::unordered_map<std::string, llvm::Constant*> cStrings_;
    std::unordered_map<std::string, llvm::Constant*> stringLiterals_;
    std::unordered_map<std::string, llvm::Constant*> locations_;
    std::unordered_map<const Type*, llvm::Constant*> typeInfos_;
    std::unordered_map<const Type*, llvm::Function*> formatFunctions_;
    std::unordered_map<const Type*, llvm::Function*> equalsFunctions_;
    std::unordered_map<const Type*, llvm::Function*> containsFunctions_;
    std::unordered_map<std::string, llvm::Constant*> perfSites_;
    llvm::Function* globalInit_ = nullptr;
    std::unordered_set<std::string> reportedUnsupported_;
    llvm::Function* retainFn_ = nullptr;
    llvm::Function* retainMaybeFn_ = nullptr;
    llvm::Function* releaseFn_ = nullptr;
};

} // namespace alder
