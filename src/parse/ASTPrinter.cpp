#include "parse/ASTPrinter.h"

#include <llvm/Support/Casting.h>

using llvm::cast;
using llvm::dyn_cast;

namespace alder {

namespace {

std::string quote(const std::string& value) {
    std::string out = "\"";
    for (char c : value) {
        switch (c) {
        case '\n': out += "\\n"; break;
        case '\t': out += "\\t"; break;
        case '\r': out += "\\r"; break;
        case '\0': out += "\\0"; break;
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        default: out += c;
        }
    }
    return out + "\"";
}

template <typename T, typename F>
std::string join(const std::vector<T>& items, const char* sep, F&& fn) {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i) out += sep;
        out += fn(items[i]);
    }
    return out;
}

} // namespace

void ASTPrinter::line(const std::string& text) {
    out_ += std::string(indent_ * 2, ' ');
    out_ += text;
    out_ += "\n";
}

std::string ASTPrinter::print(const ModuleNode* module) {
    out_.clear();
    indent_ = 0;
    for (const Node* item : module->items) {
        if (auto* cls = llvm::dyn_cast<ClassDecl>(item); cls && cls->builtin) continue; // the prelude's
        if (auto* fn = llvm::dyn_cast<FuncDecl>(item); fn && fn->builtinMethod) continue;
        if (auto* iface = llvm::dyn_cast<InterfaceDecl>(item); iface && iface->builtin) continue;
        printItem(item);
    }
    return out_;
}

// ---- types ----

std::string ASTPrinter::printType(const TypeExpr* type) {
    if (!type) return "<none>";
    if (auto* opt = dyn_cast<OptionalTypeExpr>(type)) return printType(opt->inner) + "?";
    if (auto* tuple = dyn_cast<TupleTypeExpr>(type))
        return "(" + join(tuple->elements, ", ", [&](const TypeExpr* t) { return printType(t); }) + ")";
    auto* named = cast<NamedTypeExpr>(type);
    std::string out = (named->qualifier.empty() ? "" : named->qualifier + ".") + named->name;
    if (!named->modifier.empty()) out += "{" + named->modifier + "}";
    if (!named->args.empty())
        out += "[" + join(named->args, ", ", [&](const TypeExpr* t) { return printType(t); }) + "]";
    if (named->size) out += "{" + printExpr(named->size) + "}";
    return out;
}

// ---- expressions ----

std::string ASTPrinter::printExpr(const Expr* expr) {
    if (!expr) return "_";
    switch (expr->kind()) {
    case NodeKind::IntLiteral: return cast<IntLiteralExpr>(expr)->text;
    case NodeKind::FloatLiteral: return cast<FloatLiteralExpr>(expr)->text;
    case NodeKind::StringLiteral: return quote(cast<StringLiteralExpr>(expr)->value);
    case NodeKind::BoolLiteral: return cast<BoolLiteralExpr>(expr)->value ? "true" : "false";
    case NodeKind::NoneLiteral: return "none";
    case NodeKind::Name: {
        auto* name = cast<NameExpr>(expr);
        return (name->qualifier.empty() ? "" : name->qualifier + ".") + name->name;
    }
    case NodeKind::ErrorExpr: return "<error>";
    case NodeKind::Tuple: {
        auto* tuple = cast<TupleExpr>(expr);
        std::string out = "(tuple";
        for (const Expr* e : tuple->elements) out += " " + printExpr(e);
        return out + ")";
    }
    case NodeKind::ListLiteral: {
        auto* list = cast<ListLiteralExpr>(expr);
        std::string out = "(list";
        for (const Expr* e : list->elements) out += " " + printExpr(e);
        return out + ")";
    }
    case NodeKind::MapLiteral: {
        auto* map = cast<MapLiteralExpr>(expr);
        std::string out = "(map";
        for (size_t i = 0; i < map->keys.size(); ++i)
            out += " (" + printExpr(map->keys[i]) + " " + printExpr(map->values[i]) + ")";
        return out + ")";
    }
    case NodeKind::SetLiteral: {
        auto* set = cast<SetLiteralExpr>(expr);
        std::string out = "(set";
        for (const Expr* e : set->elements) out += " " + printExpr(e);
        return out + ")";
    }
    case NodeKind::Unary: {
        auto* u = cast<UnaryExpr>(expr);
        return std::string("(") + unaryOpSpelling(u->op) + " " + printExpr(u->operand) + ")";
    }
    case NodeKind::Binary: {
        auto* b = cast<BinaryExpr>(expr);
        return std::string("(") + binaryOpSpelling(b->op) + " " + printExpr(b->lhs) + " " + printExpr(b->rhs) + ")";
    }
    case NodeKind::Conditional: {
        auto* c = cast<ConditionalExpr>(expr);
        return "(if " + printExpr(c->cond) + " " + printExpr(c->then) + " " + printExpr(c->otherwise) + ")";
    }
    case NodeKind::CompareChain: {
        auto* chain = cast<CompareChainExpr>(expr);
        std::string out = "(compare " + printExpr(chain->operands[0]);
        for (size_t i = 0; i < chain->ops.size(); ++i)
            out += std::string(" ") + binaryOpSpelling(chain->ops[i]) + " " + printExpr(chain->operands[i + 1]);
        return out + ")";
    }
    case NodeKind::Call: {
        auto* call = cast<CallExpr>(expr);
        std::string out = "(call " + printExpr(call->callee);
        for (const CallArg& arg : call->args) {
            out += " " + (arg.name.empty() ? "" : arg.name + "=");
            out += arg.isRef ? "(ref " + printExpr(arg.value) + ")" : printExpr(arg.value);
        }
        return out + ")";
    }
    case NodeKind::Index: {
        auto* index = cast<IndexExpr>(expr);
        std::string out = "(index " + printExpr(index->base);
        for (const Expr* e : index->indices) out += " " + printExpr(e);
        return out + ")";
    }
    case NodeKind::Slice: {
        auto* slice = cast<SliceExpr>(expr);
        return std::string(slice->isView ? "(view " : "(slice ") + printExpr(slice->base) + " " +
               printExpr(slice->start) + " " + printExpr(slice->stop) + ")";
    }
    case NodeKind::Sized: {
        auto* sized = cast<SizedExpr>(expr);
        return "(sized " + printExpr(sized->base) + " " + (sized->size ? printExpr(sized->size) : sized->modifier) +
               ")";
    }
    case NodeKind::Member: {
        auto* m = cast<MemberExpr>(expr);
        return "(. " + printExpr(m->base) + " " + m->member + ")";
    }
    case NodeKind::Try: {
        auto* t = cast<TryExpr>(expr);
        return std::string(t->optional ? "(try? " : "(try ") + printExpr(t->operand) + ")";
    }
    case NodeKind::Copy: return "(copy " + printExpr(cast<CopyExpr>(expr)->operand) + ")";
    case NodeKind::Spawn: {
        auto* s = cast<SpawnExpr>(expr);
        return std::string(s->daemon ? "(spawn-daemon " : "(spawn ") + printExpr(s->call) + ")";
    }
    default: return "<?" + std::string(nodeKindName(expr->kind())) + ">";
    }
}

std::string ASTPrinter::pattern(const Pattern* p) {
    switch (p->kind()) {
    case NodeKind::WildcardPattern: return "_";
    case NodeKind::NonePattern: return "none";
    case NodeKind::NamePattern: {
        auto* n = cast<NamePattern>(p);
        return n->binding.empty() ? n->name : n->name + " as " + n->binding;
    }
    case NodeKind::LiteralPattern: return printExpr(cast<LiteralPattern>(p)->value);
    default: return "<?pattern>";
    }
}

// ---- declarations ----

std::string ASTPrinter::typeParams(const std::vector<TypeParam>& params) {
    if (params.empty()) return "";
    return "[" +
           join(params, ", ",
                [&](const TypeParam& tp) {
                    std::string s = tp.name;
                    if (!tp.constraints.empty())
                        s += ": " + join(tp.constraints, " + ", [&](const TypeExpr* t) { return printType(t); });
                    return s;
                }) +
           "]";
}

std::string ASTPrinter::funcSignature(const FuncDecl* fn) {
    std::string out;
    if (fn->isStatic) out += "static ";
    if (fn->isUnsafe) out += "unsafe ";
    if (fn->isExtern) out += "extern ";
    out += "fn " + fn->name + typeParams(fn->typeParams) + "(";
    out += join(fn->params, ", ", [&](const Param& p) {
        std::string mode = p.mode == ParamMode::Default ? "" : std::string(paramModeSpelling(p.mode)) + " ";
        if (p.isSelf) return mode + p.name;
        return mode + p.name + ": " + printType(p.type) + (p.defaultValue ? " = " + printExpr(p.defaultValue) : "");
    });
    out += ") -> " + (fn->returnType ? printType(fn->returnType) : std::string("void"));
    if (!fn->raises.empty())
        out += " raises " + join(fn->raises, ", ", [&](const TypeExpr* t) { return printType(t); });
    return out;
}

void ASTPrinter::printFunc(const FuncDecl* fn) {
    line(funcSignature(fn));
    if (fn->body) printBody(fn->body);
}

void ASTPrinter::printClass(const ClassDecl* cls) {
    std::string header = std::string(cls->isStruct     ? "struct "
                                     : cls->isAbstract ? "abstract class "
                                                       : "class ") +
                         cls->name + typeParams(cls->typeParams);
    if (cls->base) header += "(" + printType(cls->base) + ")";
    if (!cls->interfaces.empty())
        header += "{" + join(cls->interfaces, ", ", [&](const TypeExpr* t) { return printType(t); }) + "}";
    line(header);
    ++indent_;
    for (const FieldDecl* f : cls->fields) {
        std::string s = std::string(f->isStatic ? "static field " : "field ") + f->name + ": " + printType(f->type);
        if (f->init) s += " = " + printExpr(f->init);
        line(s);
    }
    for (const FuncDecl* m : cls->methods) printFunc(m);
    --indent_;
}

void ASTPrinter::printInterface(const InterfaceDecl* iface) {
    line("interface " + iface->name + typeParams(iface->typeParams));
    ++indent_;
    for (const FuncDecl* m : iface->methods) printFunc(m);
    --indent_;
}

void ASTPrinter::printItem(const Node* node) {
    if (auto* fn = dyn_cast<FuncDecl>(node)) return printFunc(fn);
    if (auto* cls = dyn_cast<ClassDecl>(node)) return printClass(cls);
    if (auto* iface = dyn_cast<InterfaceDecl>(node)) return printInterface(iface);
    if (auto* imp = dyn_cast<ImportDecl>(node)) {
        if (!imp->isFrom) return line("Import " + imp->dotted() + (imp->alias.empty() ? "" : " as " + imp->alias));
        std::string names;
        for (const ImportedName& n : imp->names)
            names += (names.empty() ? "" : ", ") + n.name + (n.alias.empty() ? "" : " as " + n.alias);
        return line("FromImport " + imp->dotted() + ": " + names);
    }
    if (auto* stmt = dyn_cast<Stmt>(node)) return printStmt(stmt);
    line("<?" + std::string(nodeKindName(node->kind())) + ">");
}

// ---- statements ----

void ASTPrinter::printBody(const BlockStmt* block) {
    ++indent_;
    for (const Stmt* s : block->stmts) printStmt(s);
    --indent_;
}

std::string ASTPrinter::stmtHeader(const Stmt* stmt) {
    switch (stmt->kind()) {
    case NodeKind::ExprStmt: return "expr " + printExpr(cast<ExprStmt>(stmt)->expr);
    case NodeKind::AssignStmt: {
        auto* a = cast<AssignStmt>(stmt);
        std::string op = a->op ? std::string(binaryOpSpelling(*a->op)) + "=" : "=";
        return std::string(a->declares ? "declare " : "assign ") + printExpr(a->target) + " " + op + " " +
               printExpr(a->value);
    }
    case NodeKind::UnpackStmt: {
        auto* u = cast<UnpackStmt>(stmt);
        std::string s = "unpack";
        for (const UnpackTarget& t : u->targets) {
            s += std::string(" ") + (t.isFinal ? "final " : "") + (t.declares ? "declare " : "") + t.name;
            if (t.type) s += ": " + printType(t.type);
        }
        return s + " = " + printExpr(u->value);
    }
    case NodeKind::VarDeclStmt: {
        auto* d = cast<VarDeclStmt>(stmt);
        const char* storage = d->storage == Storage::Var ? "var " : d->storage == Storage::Final ? "final " : "const ";
        std::string s = storage + d->name;
        if (d->type) s += ": " + printType(d->type);
        return s + " = " + printExpr(d->init);
    }
    case NodeKind::ReturnStmt: {
        auto* r = cast<ReturnStmt>(stmt);
        return r->value ? "return " + printExpr(r->value) : "return";
    }
    case NodeKind::BreakStmt: return "break";
    case NodeKind::ContinueStmt: return "continue";
    case NodeKind::PassStmt: return "pass";
    case NodeKind::RaiseStmt: return "raise " + printExpr(cast<RaiseStmt>(stmt)->value);
    case NodeKind::AssertStmt: {
        auto* a = cast<AssertStmt>(stmt);
        return "assert " + printExpr(a->cond) + (a->message ? ", " + printExpr(a->message) : "");
    }
    case NodeKind::DeferStmt: return "defer " + stmtHeader(cast<DeferStmt>(stmt)->body);
    case NodeKind::DelStmt: {
        std::string out = "del";
        for (Expr* t : cast<DelStmt>(stmt)->targets) out += (out == "del" ? " " : ", ") + printExpr(t);
        return out;
    }
    default: return "<?" + std::string(nodeKindName(stmt->kind())) + ">";
    }
}

void ASTPrinter::printStmt(const Stmt* stmt) {
    switch (stmt->kind()) {
    case NodeKind::Block: printBody(cast<BlockStmt>(stmt)); return;
    case NodeKind::IfStmt: {
        auto* s = cast<IfStmt>(stmt);
        for (size_t i = 0; i < s->branches.size(); ++i) {
            line((i == 0 ? "if " : "elif ") + printExpr(s->branches[i].cond));
            printBody(s->branches[i].body);
        }
        if (s->elseBody) {
            line("else");
            printBody(s->elseBody);
        }
        return;
    }
    case NodeKind::WhileStmt: {
        auto* s = cast<WhileStmt>(stmt);
        line("while " + printExpr(s->cond));
        printBody(s->body);
        return;
    }
    case NodeKind::ForStmt: {
        auto* s = cast<ForStmt>(stmt);
        std::string bindings = join(s->bindings, ", ", [&](const ForBinding& b) {
            std::string out = (b.isRef ? "ref " : "") + b.name;
            if (b.type) out += ": " + printType(b.type);
            return out;
        });
        line("for " + bindings + " in " + printExpr(s->iterable));
        printBody(s->body);
        return;
    }
    case NodeKind::MatchStmt: {
        auto* s = cast<MatchStmt>(stmt);
        line("match " + printExpr(s->subject));
        ++indent_;
        for (const MatchCase& c : s->cases) {
            line("case " + pattern(c.pattern));
            printBody(c.body);
        }
        --indent_;
        return;
    }
    case NodeKind::TryStmt: {
        auto* s = cast<TryStmt>(stmt);
        line("try");
        printBody(s->body);
        for (const ExceptClause& c : s->excepts) {
            std::string header = "except " + join(c.types, ", ", [&](const TypeExpr* t) { return printType(t); });
            if (c.catchAll)
                header = "except " + c.binding;
            else if (!c.binding.empty())
                header += " as " + c.binding;
            line(header);
            printBody(c.body);
        }
        if (s->finallyBody) {
            line("finally");
            printBody(s->finallyBody);
        }
        return;
    }
    case NodeKind::WithStmt: {
        auto* s = cast<WithStmt>(stmt);
        line((s->isLock ? (s->lockFinal ? "lock final " : "lock ") : "with ") +
             join(s->items, ", ", [&](const WithItem& item) {
                 return (item.binding.empty() ? "" : item.binding + " = ") + printExpr(item.value);
             }));
        printBody(s->body);
        return;
    }
    case NodeKind::RegionStmt:
        line("region");
        printBody(cast<RegionStmt>(stmt)->body);
        return;
    case NodeKind::UnsafeStmt:
        line("unsafe");
        printBody(cast<UnsafeStmt>(stmt)->body);
        return;
    default: line(stmtHeader(stmt)); return;
    }
}

} // namespace alder
