// Debug information (-g): DWARF line tables, variables and types, for lldb and gdb.
//
// Locations come from one place. Every instruction the builder inserts passes through
// `attachDebugLocation`, which gives it the current line of the function it went into (kept per
// function, in `debugLines_`). So a helper generated part-way through another function (an
// equality or formatting function) never picks up the other function's line: helpers have no
// subprogram and get no lines at all, and a user function's line is set by each statement
// (`DebugLine`) and put back when the statement ends.

#include "IRGen.h"

#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Path.h>

namespace alder {

void IRGen::startDebugInfo(FileID mainFile) {
    if (!options_.debugInfo) return;
    di_ = std::make_unique<llvm::DIBuilder>(*module_);
    // The main file is the module's source; every other file (imports, the std) gets its own
    // DIFile under the same unit.
    llvm::DIFile* file = debugFile(mainFile);
    diUnit_ = di_->createCompileUnit(llvm::DISourceLanguageName(llvm::dwarf::DW_LANG_C), file, "alderc",
                                     options_.optimized, "", 0);
    module_->addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);
    module_->addModuleFlag(llvm::Module::Warning, "Dwarf Version", 4);
}

void IRGen::finishDebugInfo() {
    if (di_) di_->finalize();
}

llvm::DIFile* IRGen::debugFile(FileID file) {
    auto [it, fresh] = diFiles_.try_emplace(file.value, nullptr);
    if (!fresh) return it->second;
    // Absolute, so the debugger finds the file whatever directory it runs in.
    llvm::SmallString<256> path(sources_.name(file));
    llvm::sys::fs::make_absolute(path);
    llvm::sys::path::remove_dots(path, /*remove_dot_dot=*/true);
    return it->second = di_->createFile(llvm::sys::path::filename(path), llvm::sys::path::parent_path(path));
}

void IRGen::debugFunction(llvm::Function* f, SourceSpan at, const std::string& name) {
    if (!di_) return;
    LineColumn lc = sources_.lineColumn(at.file, at.begin);
    llvm::DIFile* file = debugFile(at.file);
    auto flags = llvm::DISubprogram::SPFlagDefinition;
    if (options_.optimized) flags |= llvm::DISubprogram::SPFlagOptimized;
    if (f->hasInternalLinkage()) flags |= llvm::DISubprogram::SPFlagLocalToUnit;
    llvm::DISubprogram* sp = di_->createFunction(file, name, f->getName(), file, lc.line,
                                                 di_->createSubroutineType(di_->getOrCreateTypeArray({})), lc.line,
                                                 llvm::DINode::FlagPrototyped, flags);
    f->setSubprogram(sp);
    debugLines_[f] = llvm::DILocation::get(context_, lc.line, lc.column, sp);
}

void IRGen::attachDebugLocation(llvm::Instruction* inst) {
    if (!di_ || inst->getDebugLoc()) return;
    llvm::Function* f = inst->getFunction();
    if (!f) return;
    auto it = debugLines_.find(f);
    if (it != debugLines_.end()) inst->setDebugLoc(it->second);
}

IRGen::DebugLine::DebugLine(IRGen& gen, SourceSpan at) : gen_(gen) {
    if (!gen.di_ || !gen.fn_) return;
    llvm::DISubprogram* sp = gen.fn_->fn->getSubprogram();
    if (!sp) return;
    fn_ = gen.fn_->fn;
    llvm::DILocation*& line = gen.debugLines_[fn_];
    saved_ = line;
    LineColumn lc = gen.sources_.lineColumn(at.file, at.begin);
    line = llvm::DILocation::get(gen.context_, lc.line, lc.column, sp);
}

IRGen::DebugLine::~DebugLine() {
    if (fn_) gen_.debugLines_[fn_] = saved_;
}

void IRGen::debugVariable(const Symbol* sym, llvm::Value* storage, unsigned argNo) {
    if (!di_ || !fn_ || !fn_->fn->getSubprogram() || !sym || sym->name.empty()) return;
    fn_->debugVariables.push_back({sym, storage, argNo});
}

void IRGen::finishDebugFunction() {
    if (!di_ || !fn_) return;
    llvm::DISubprogram* sp = fn_->fn->getSubprogram();
    if (!sp) return;
    // After the entry block's allocas: every variable's storage is an alloca there, or an
    // argument (a `ref` parameter, or a large struct passed by address).
    llvm::BasicBlock& entry = fn_->fn->getEntryBlock();
    llvm::BasicBlock::iterator at = entry.getFirstNonPHIOrDbgOrAlloca();
    for (const FunctionState::DebugVariable& v : fn_->debugVariables) {
        SourceSpan span = v.sym->span;
        LineColumn lc = sources_.lineColumn(span.file, span.begin);
        llvm::DIFile* file = debugFile(span.file);
        llvm::DIType* type = debugType(v.sym->type);
        llvm::DILocalVariable* var =
            v.argNo
                ? di_->createParameterVariable(sp, v.sym->name, v.argNo, file, lc.line, type, /*alwaysPreserve=*/true)
                : di_->createAutoVariable(sp, v.sym->name, file, lc.line, type, /*alwaysPreserve=*/true);
        di_->insertDeclare(v.storage, var, di_->createExpression(),
                           llvm::DILocation::get(context_, lc.line, lc.column, sp), at);
    }
    fn_->debugVariables.clear();
}

llvm::DIType* IRGen::debugType(const Type* type) {
    if (auto it = diTypes_.find(type); it != diTypes_.end()) return it->second;
    const llvm::DataLayout& layout = module_->getDataLayout();
    std::string name = type->str();
    uint64_t pointerBits = layout.getPointerSizeInBits();
    auto member = [&](llvm::DIScope* scope, const std::string& memberName, llvm::DIType* memberType,
                      uint64_t offsetBits, uint64_t sizeBits, llvm::DIFile* file = nullptr, unsigned line = 0) {
        return di_->createMemberType(scope, memberName, file, line, sizeBits, 0, offsetBits, llvm::DINode::FlagZero,
                                     memberType);
    };
    auto sizeBits = [&](llvm::Type* t) { return layout.getTypeAllocSizeInBits(t).getFixedValue(); };
    // A type with fields, filled in after it's cached so a class can have fields of its own
    // type (`Node.left: Node?`).
    auto record = [&](const std::string& recordName, llvm::StructType* body, const Symbol* decl) {
        llvm::DIFile* file = decl && decl->span.length() ? debugFile(decl->span.file) : nullptr;
        unsigned line = file ? sources_.lineColumn(decl->span.file, decl->span.begin).line : 0;
        return di_->createStructType(diUnit_, recordName, file, line, body ? sizeOf(body) * 8 : 0, 0,
                                     llvm::DINode::FlagZero, nullptr, llvm::DINodeArray());
    };
    auto fields = [&](llvm::DICompositeType* record, llvm::StructType* body, const std::vector<const Symbol*>& syms,
                      const std::unordered_map<const Symbol*, unsigned>& index) {
        const llvm::StructLayout* sl = layout.getStructLayout(body);
        std::vector<llvm::Metadata*> elems;
        for (const Symbol* f : syms) {
            unsigned i = index.at(f);
            LineColumn lc = sources_.lineColumn(f->span.file, f->span.begin);
            elems.push_back(member(record, f->name, debugType(f->type), sl->getElementOffsetInBits(i),
                                   sizeBits(body->getElementType(i)), debugFile(f->span.file), lc.line));
        }
        di_->replaceArrays(record, di_->getOrCreateArray(elems));
    };

    llvm::DIType* result = nullptr;
    switch (type->kind) {
    case TypeKind::Int:
        result = di_->createBasicType(name, type->bits,
                                      type->isSigned ? llvm::dwarf::DW_ATE_signed : llvm::dwarf::DW_ATE_unsigned);
        break;
    case TypeKind::Float: result = di_->createBasicType(name, type->bits, llvm::dwarf::DW_ATE_float); break;
    case TypeKind::Bool: result = di_->createBasicType(name, 8, llvm::dwarf::DW_ATE_boolean); break;
    case TypeKind::String: {
        // The header, then the length in bytes and in code points, then the text.
        llvm::DICompositeType* rec = record("string", stringTy_, nullptr);
        result = diTypes_[type] = di_->createPointerType(rec, pointerBits, 0, std::nullopt, name);
        const llvm::StructLayout* sl = layout.getStructLayout(stringTy_);
        llvm::DIType* i64 = di_->createBasicType("int", 64, llvm::dwarf::DW_ATE_signed);
        llvm::DIType* chr = di_->createBasicType("char", 8, llvm::dwarf::DW_ATE_signed_char);
        llvm::DIType* text =
            di_->createArrayType(0, 8, chr, di_->getOrCreateArray({di_->getOrCreateSubrange(int64_t{0}, int64_t{0})}));
        di_->replaceArrays(rec, di_->getOrCreateArray({member(rec, "len", i64, sl->getElementOffsetInBits(1), 64),
                                                       member(rec, "chars", i64, sl->getElementOffsetInBits(2), 64),
                                                       member(rec, "data", text, sizeOf(stringTy_) * 8, 0)}));
        return result;
    }
    case TypeKind::List: {
        // The header, then length, capacity and a pointer to the elements.
        llvm::DICompositeType* rec = record(name, listTy_, nullptr);
        result = diTypes_[type] = di_->createPointerType(rec, pointerBits);
        const llvm::StructLayout* sl = layout.getStructLayout(listTy_);
        llvm::DIType* i64 = di_->createBasicType("int", 64, llvm::dwarf::DW_ATE_signed);
        llvm::DIType* data = di_->createPointerType(debugType(type->elem), pointerBits);
        di_->replaceArrays(
            rec, di_->getOrCreateArray({member(rec, "len", i64, sl->getElementOffsetInBits(1), 64),
                                        member(rec, "cap", i64, sl->getElementOffsetInBits(2), 64),
                                        member(rec, "data", data, sl->getElementOffsetInBits(3), pointerBits)}));
        return result;
    }
    case TypeKind::Class:
        if (type->decl && type->decl->kind == SymbolKind::Class) { // a pointer to the object
            ClassLayout& cls = layoutOf(type->decl);
            llvm::DICompositeType* rec = record(name, cls.type, type->decl);
            result = diTypes_[type] = di_->createPointerType(rec, pointerBits);
            fields(rec, cls.type, cls.fields, cls.fieldIndex);
            return result;
        }
        if (type->decl && type->decl->kind == SymbolKind::Struct) { // the fields, inline
            StructLayout& st = structLayout(type->decl);
            llvm::DICompositeType* rec = record(name, st.type, type->decl);
            diTypes_[type] = rec;
            fields(rec, st.type, st.fields, st.fieldIndex);
            return rec;
        }
        break;
    case TypeKind::Optional:
        // A reference is the same pointer, null for `none`.
        if (lower(type)->isPointerTy() && lower(type->elem)->isPointerTy()) {
            result = debugType(type->elem);
            break;
        }
        break;
    case TypeKind::Tuple: {
        auto* body = llvm::cast<llvm::StructType>(lower(type));
        llvm::DICompositeType* rec = record(name, body, nullptr);
        diTypes_[type] = rec;
        const llvm::StructLayout* sl = layout.getStructLayout(body);
        std::vector<llvm::Metadata*> elems;
        for (size_t i = 0; i < type->elems.size(); ++i)
            elems.push_back(member(rec, std::to_string(i), debugType(type->elems[i]),
                                   sl->getElementOffsetInBits(static_cast<unsigned>(i)),
                                   sizeBits(body->getElementType(static_cast<unsigned>(i)))));
        di_->replaceArrays(rec, di_->getOrCreateArray(elems));
        return rec;
    }
    default: break;
    }
    if (!result) {
        // Maps, sets, views, interfaces, threads, raw pointers: shown by name, without contents.
        llvm::Type* low = lower(type);
        if (low->isPointerTy())
            result = di_->createPointerType(record(name, nullptr, nullptr), pointerBits);
        else
            result = di_->createStructType(diUnit_, name, nullptr, 0, low->isSized() ? sizeBits(low) : 0, 0,
                                           llvm::DINode::FlagZero, nullptr, llvm::DINodeArray());
    }
    return diTypes_[type] = result;
}

} // namespace alder
