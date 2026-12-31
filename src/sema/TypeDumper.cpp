#include "sema/TypeDumper.h"

#include "sema/Symbol.h"
#include "sema/Type.h"

#include <llvm/Support/Casting.h>

using llvm::cast;
using llvm::dyn_cast;

namespace alder {

namespace {

std::string typeStr(const Type* t) { return t ? t->str() : "<unknown>"; }

std::string modePrefix(ParamMode mode) {
    switch (mode) {
    case ParamMode::Final: return "final ";
    case ParamMode::Copy: return "copy ";
    case ParamMode::Ref: return "ref ";
    default: return "";
    }
}

} // namespace

namespace {

/// `[T: Comparable, U]`, or nothing for a non-generic declaration.
std::string typeParamList(const std::vector<TypeParam>& params) {
    if (params.empty()) return "";
    std::string s = "[";
    for (size_t i = 0; i < params.size(); ++i) {
        s += (i ? ", " : "") + params[i].name;
        for (size_t k = 0; k < params[i].constraints.size(); ++k) {
            auto* named = llvm::dyn_cast<NamedTypeExpr>(params[i].constraints[k]);
            s += (k ? " + " : ": ") + (named ? named->name : std::string("?"));
        }
    }
    return s + "]";
}

} // namespace

std::string TypeDumper::dump(const ModuleNode* module) {
    out_.clear();
    for (const Node* item : module->items) {
        if (auto* fn = dyn_cast<FuncDecl>(item)) {
            if (fn->builtinMethod) continue; // the standard library's (and their copies)
            function(fn, "");
        } else if (auto* cls = dyn_cast<ClassDecl>(item); cls && cls->builtin) {
            continue; // the prelude's
        } else if (auto* cls = dyn_cast<ClassDecl>(item)) {
            out_ +=
                std::string(cls->isStruct ? "struct " : "class ") + cls->name + typeParamList(cls->typeParams) + "\n";
            for (const FieldDecl* f : cls->fields)
                out_ += std::string("  ") + (f->isStatic ? "static " : "") + "field " + f->name + ": " +
                        typeStr(f->symbol ? f->symbol->type : nullptr) + "\n";
            for (const FuncDecl* m : cls->methods) function(m, "  ");
        } else if (auto* iface = dyn_cast<InterfaceDecl>(item); iface && iface->builtin) {
            continue;
        } else if (auto* iface = dyn_cast<InterfaceDecl>(item)) {
            out_ += "interface " + iface->name + typeParamList(iface->typeParams) + "\n";
            for (const FuncDecl* m : iface->methods) function(m, "  ");
        } else if (auto* s = dyn_cast<Stmt>(item)) {
            stmt(s, "");
        }
    }
    return out_;
}

void TypeDumper::function(const FuncDecl* fn, const std::string& indent) {
    out_ += indent + (fn->isStatic ? "static fn " : "fn ") + fn->name + typeParamList(fn->typeParams) + "(";
    bool first = true;
    for (const Param& p : fn->params) {
        if (!first) out_ += ", ";
        first = false;
        out_ += modePrefix(p.mode) + p.name;
        if (!p.isSelf) out_ += ": " + typeStr(p.symbol ? p.symbol->type : nullptr);
    }
    out_ += ")";
    // The return type as written; the checker's view of it shows up in each `return`.
    if (fn->returnType)
        out_ += " -> " + std::string(sources_.text(fn->returnType->span));
    else
        out_ += " -> void";
    out_ += "\n";
    if (fn->body) block(fn->body, indent + "  ");
}

void TypeDumper::binding(const std::string& indent, SourceSpan at, const std::string& what, const std::string& name,
                         const Symbol* sym) {
    LineColumn lc = sources_.lineColumn(at.file, at.begin);
    out_ += indent + std::to_string(lc.line) + ":" + std::to_string(lc.column) + " " + what + name + ": " +
            typeStr(sym ? sym->type : nullptr);
    if (sym && sym->readOnly && sym->type && sym->type->isModifiableHeap()) out_ += " (read-only)";
    out_ += "\n";
}

void TypeDumper::block(const BlockStmt* b, const std::string& indent) {
    if (!b) return;
    for (const Stmt* s : b->stmts) stmt(s, indent);
}

void TypeDumper::stmt(const Stmt* s, const std::string& indent) {
    switch (s->kind()) {
    case NodeKind::Block: return block(cast<BlockStmt>(s), indent);
    case NodeKind::AssignStmt: {
        auto* a = cast<AssignStmt>(s);
        if (a->declares && a->declared) binding(indent, a->target->span, "", a->declared->name, a->declared);
        return;
    }
    case NodeKind::UnpackStmt:
        for (const UnpackTarget& t : cast<UnpackStmt>(s)->targets)
            if (t.declares && t.symbol) binding(indent, t.nameSpan, t.isFinal ? "final " : "", t.name, t.symbol);
        return;
    case NodeKind::VarDeclStmt: {
        auto* d = cast<VarDeclStmt>(s);
        std::string what = d->storage == Storage::Const ? "const " : d->storage == Storage::Final ? "final " : "";
        binding(indent, d->nameSpan, what, d->name, d->symbol);
        return;
    }
    case NodeKind::IfStmt: {
        auto* i = cast<IfStmt>(s);
        for (const CondBlock& b : i->branches) block(b.body, indent);
        return block(i->elseBody, indent);
    }
    case NodeKind::WhileStmt: return block(cast<WhileStmt>(s)->body, indent);
    case NodeKind::ForStmt: {
        auto* f = cast<ForStmt>(s);
        for (const ForBinding& b : f->bindings)
            binding(indent, b.nameSpan, b.isRef ? "for ref " : "for ", b.name, b.symbol);
        return block(f->body, indent);
    }
    case NodeKind::MatchStmt:
        for (const MatchCase& c : cast<MatchStmt>(s)->cases) {
            if (auto* p = dyn_cast<NamePattern>(c.pattern); p && !p->isConstant && p->symbol)
                binding(indent, p->span, "case ", p->binding.empty() ? p->name : p->binding, p->symbol);
            block(c.body, indent);
        }
        return;
    case NodeKind::TryStmt: {
        auto* t = cast<TryStmt>(s);
        block(t->body, indent);
        for (const ExceptClause& c : t->excepts) {
            if (c.symbol) binding(indent, c.bindingSpan, "except ", c.binding, c.symbol);
            block(c.body, indent);
        }
        return block(t->finallyBody, indent);
    }
    case NodeKind::WithStmt: {
        auto* w = cast<WithStmt>(s);
        for (const WithItem& item : w->items)
            if (item.symbol) binding(indent, item.bindingSpan, "with ", item.binding, item.symbol);
        return block(w->body, indent);
    }
    case NodeKind::RegionStmt: return block(cast<RegionStmt>(s)->body, indent);
    case NodeKind::UnsafeStmt: return block(cast<UnsafeStmt>(s)->body, indent);
    default: return;
    }
}

} // namespace alder
