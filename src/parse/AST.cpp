#include "parse/AST.h"

namespace alder {

const char* nodeKindName(NodeKind kind) {
    switch (kind) {
    case NodeKind::NamedType: return "NamedType";
    case NodeKind::OptionalType: return "OptionalType";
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
    case NodeKind::FuncDecl: return "FuncDecl";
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

} // namespace alder
