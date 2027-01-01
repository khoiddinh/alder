#include "parse/AST.h"

namespace alder {

const char* nodeKindName(NodeKind kind) {
    switch (kind) {
    case NodeKind::NamedType: return "NamedType";
    case NodeKind::OptionalType: return "OptionalType";
    case NodeKind::TupleType: return "TupleType";
    case NodeKind::Tuple: return "Tuple";
    case NodeKind::UnpackStmt: return "UnpackStmt";
    case NodeKind::IntLiteral: return "IntLiteral";
    case NodeKind::FloatLiteral: return "FloatLiteral";
    case NodeKind::StringLiteral: return "StringLiteral";
    case NodeKind::BoolLiteral: return "BoolLiteral";
    case NodeKind::NoneLiteral: return "NoneLiteral";
    case NodeKind::ListLiteral: return "ListLiteral";
    case NodeKind::MapLiteral: return "MapLiteral";
    case NodeKind::SetLiteral: return "SetLiteral";
    case NodeKind::Name: return "Name";
    case NodeKind::Unary: return "Unary";
    case NodeKind::Binary: return "Binary";
    case NodeKind::CompareChain: return "CompareChain";
    case NodeKind::Conditional: return "Conditional";
    case NodeKind::Call: return "Call";
    case NodeKind::Index: return "Index";
    case NodeKind::Slice: return "Slice";
    case NodeKind::Sized: return "Sized";
    case NodeKind::Member: return "Member";
    case NodeKind::Try: return "Try";
    case NodeKind::Copy: return "Copy";
    case NodeKind::Spawn: return "Spawn";
    case NodeKind::ErrorExpr: return "ErrorExpr";
    case NodeKind::WildcardPattern: return "WildcardPattern";
    case NodeKind::NonePattern: return "NonePattern";
    case NodeKind::NamePattern: return "NamePattern";
    case NodeKind::LiteralPattern: return "LiteralPattern";
    case NodeKind::Block: return "Block";
    case NodeKind::ExprStmt: return "ExprStmt";
    case NodeKind::AssignStmt: return "AssignStmt";
    case NodeKind::VarDeclStmt: return "VarDeclStmt";
    case NodeKind::IfStmt: return "IfStmt";
    case NodeKind::WhileStmt: return "WhileStmt";
    case NodeKind::ForStmt: return "ForStmt";
    case NodeKind::ReturnStmt: return "ReturnStmt";
    case NodeKind::BreakStmt: return "BreakStmt";
    case NodeKind::ContinueStmt: return "ContinueStmt";
    case NodeKind::PassStmt: return "PassStmt";
    case NodeKind::MatchStmt: return "MatchStmt";
    case NodeKind::RaiseStmt: return "RaiseStmt";
    case NodeKind::TryStmt: return "TryStmt";
    case NodeKind::AssertStmt: return "AssertStmt";
    case NodeKind::WithStmt: return "WithStmt";
    case NodeKind::RegionStmt: return "RegionStmt";
    case NodeKind::UnsafeStmt: return "UnsafeStmt";
    case NodeKind::DeferStmt: return "DeferStmt";
    case NodeKind::DelStmt: return "DelStmt";
    case NodeKind::FuncDecl: return "FuncDecl";
    case NodeKind::ImportDecl: return "ImportDecl";
    case NodeKind::ClassDecl: return "ClassDecl";
    case NodeKind::InterfaceDecl: return "InterfaceDecl";
    case NodeKind::FieldDecl: return "FieldDecl";
    case NodeKind::Module: return "Module";
    }
    return "Unknown";
}

const char* unaryOpSpelling(UnaryOp op) {
    switch (op) {
    case UnaryOp::Neg: return "neg";
    case UnaryOp::Not: return "not";
    case UnaryOp::Invert: return "~";
    }
    return "?";
}

const char* binaryOpSpelling(BinaryOp op) {
    switch (op) {
    case BinaryOp::Add: return "+";
    case BinaryOp::Sub: return "-";
    case BinaryOp::Mul: return "*";
    case BinaryOp::Div: return "/";
    case BinaryOp::Mod: return "%";
    case BinaryOp::Eq: return "==";
    case BinaryOp::Ne: return "!=";
    case BinaryOp::Lt: return "<";
    case BinaryOp::Le: return "<=";
    case BinaryOp::Gt: return ">";
    case BinaryOp::Ge: return ">=";
    case BinaryOp::In: return "in";
    case BinaryOp::NotIn: return "not in";
    case BinaryOp::And: return "and";
    case BinaryOp::Or: return "or";
    case BinaryOp::Shl: return "<<";
    case BinaryOp::Shr: return ">>";
    case BinaryOp::LShr: return ">>>";
    case BinaryOp::BitAnd: return "&";
    case BinaryOp::BitOr: return "|";
    case BinaryOp::BitXor: return "^";
    }
    return "?";
}

const char* paramModeSpelling(ParamMode mode) {
    switch (mode) {
    case ParamMode::Default: return "";
    case ParamMode::Final: return "final";
    case ParamMode::Copy: return "copy";
    case ParamMode::Ref: return "ref";
    }
    return "";
}

const char* binaryOpDunder(BinaryOp op) {
    switch (op) {
    case BinaryOp::Add: return "__add__";
    case BinaryOp::Sub: return "__sub__";
    case BinaryOp::Mul: return "__mul__";
    case BinaryOp::Div: return "__div__";
    case BinaryOp::Mod: return "__mod__";
    case BinaryOp::Eq:
    case BinaryOp::Ne: return "__eq__";
    case BinaryOp::Lt: return "__lt__";
    case BinaryOp::Le: return "__le__";
    case BinaryOp::Gt: return "__gt__";
    case BinaryOp::Ge: return "__ge__";
    default: return nullptr;
    }
}

std::string ImportDecl::dotted() const {
    std::string out;
    for (const std::string& part : path) out += (out.empty() ? "" : ".") + part;
    return out;
}

void forEachChild(Expr* expr, const std::function<void(Expr*)>& visit) {
    switch (expr->kind()) {
    case NodeKind::Tuple:
        for (Expr* e : static_cast<TupleExpr*>(expr)->elements) visit(e);
        return;
    case NodeKind::ListLiteral:
        for (Expr* e : static_cast<ListLiteralExpr*>(expr)->elements) visit(e);
        return;
    case NodeKind::MapLiteral: {
        auto* map = static_cast<MapLiteralExpr*>(expr);
        for (size_t i = 0; i < map->keys.size(); ++i) {
            visit(map->keys[i]);
            visit(map->values[i]);
        }
        return;
    }
    case NodeKind::SetLiteral:
        for (Expr* e : static_cast<SetLiteralExpr*>(expr)->elements) visit(e);
        return;
    case NodeKind::Unary: visit(static_cast<UnaryExpr*>(expr)->operand); return;
    case NodeKind::Binary:
        visit(static_cast<BinaryExpr*>(expr)->lhs);
        visit(static_cast<BinaryExpr*>(expr)->rhs);
        return;
    case NodeKind::CompareChain:
        for (Expr* e : static_cast<CompareChainExpr*>(expr)->operands) visit(e);
        return;
    case NodeKind::Conditional: { // in evaluation order
        auto* c = static_cast<ConditionalExpr*>(expr);
        visit(c->cond);
        visit(c->then);
        visit(c->otherwise);
        return;
    }
    case NodeKind::Call: {
        auto* call = static_cast<CallExpr*>(expr);
        visit(call->callee);
        for (CallArg& a : call->args) visit(a.value);
        return;
    }
    case NodeKind::Index: {
        auto* index = static_cast<IndexExpr*>(expr);
        visit(index->base);
        for (Expr* e : index->indices) visit(e);
        return;
    }
    case NodeKind::Slice: {
        auto* slice = static_cast<SliceExpr*>(expr);
        visit(slice->base);
        if (slice->start) visit(slice->start);
        if (slice->stop) visit(slice->stop);
        return;
    }
    case NodeKind::Member: visit(static_cast<MemberExpr*>(expr)->base); return;
    case NodeKind::Try: visit(static_cast<TryExpr*>(expr)->operand); return;
    case NodeKind::Copy: visit(static_cast<CopyExpr*>(expr)->operand); return;
    case NodeKind::Spawn: visit(static_cast<SpawnExpr*>(expr)->call); return;
    default: return; // literals, names, sizes, errors
    }
}

} // namespace alder
