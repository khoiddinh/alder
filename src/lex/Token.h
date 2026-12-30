#pragma once

#include "basic/SourceManager.h"

#include <optional>
#include <string>
#include <string_view>

namespace alder {

// X-macro list of every token kind: X(enumerator, dump name).
// Keywords use KEYWORD(enumerator, spelling) so the lexer can build its keyword table from it.
#define ALDER_SPECIAL_TOKENS(X)                                                                    \
    X(Eof, "eof")                                                                                  \
    X(Error, "error")                                                                              \
    X(Newline, "newline")                                                                          \
    X(Indent, "indent")                                                                            \
    X(Dedent, "dedent")                                                                            \
    X(Identifier, "identifier")                                                                    \
    X(IntLiteral, "int_literal")                                                                   \
    X(FloatLiteral, "float_literal")                                                               \
    X(StringLiteral, "string_literal")

#define ALDER_KEYWORDS(KEYWORD)                                                                    \
    KEYWORD(KwAnd, "and")                                                                          \
    KEYWORD(KwAs, "as")                                                                            \
    KEYWORD(KwAssert, "assert")                                                                    \
    KEYWORD(KwBreak, "break")                                                                      \
    KEYWORD(KwCase, "case")                                                                        \
    KEYWORD(KwClass, "class")                                                                      \
    KEYWORD(KwConst, "const")                                                                      \
    KEYWORD(KwContinue, "continue")                                                                \
    KEYWORD(KwCopy, "copy")                                                                        \
    KEYWORD(KwDaemon, "daemon")                                                                    \
    KEYWORD(KwDefer, "defer")                                                                      \
    KEYWORD(KwElif, "elif")                                                                        \
    KEYWORD(KwElse, "else")                                                                        \
    KEYWORD(KwExcept, "except")                                                                    \
    KEYWORD(KwExtern, "extern")                                                                    \
    KEYWORD(KwFalse, "false")                                                                      \
    KEYWORD(KwFinal, "final")                                                                      \
    KEYWORD(KwFinally, "finally")                                                                  \
    KEYWORD(KwFn, "fn")                                                                            \
    KEYWORD(KwFor, "for")                                                                          \
    KEYWORD(KwIf, "if")                                                                            \
    KEYWORD(KwIn, "in")                                                                            \
    KEYWORD(KwInterface, "interface")                                                              \
    KEYWORD(KwMatch, "match")                                                                      \
    KEYWORD(KwNone, "none")                                                                        \
    KEYWORD(KwNot, "not")                                                                          \
    KEYWORD(KwOr, "or")                                                                            \
    KEYWORD(KwPass, "pass")                                                                        \
    KEYWORD(KwRaise, "raise")                                                                      \
    KEYWORD(KwRaises, "raises")                                                                    \
    KEYWORD(KwRef, "ref")                                                                          \
    KEYWORD(KwRegion, "region")                                                                    \
    KEYWORD(KwReturn, "return")                                                                    \
    KEYWORD(KwSpawn, "spawn")                                                                      \
    KEYWORD(KwStatic, "static")                                                                    \
    KEYWORD(KwStruct, "struct")                                                                    \
    KEYWORD(KwTrue, "true")                                                                        \
    KEYWORD(KwTry, "try")                                                                          \
    KEYWORD(KwUnsafe, "unsafe")                                                                    \
    KEYWORD(KwWhile, "while")                                                                      \
    KEYWORD(KwWith, "with")

#define ALDER_PUNCTUATION(X)                                                                       \
    X(LParen, "l_paren")                                                                           \
    X(RParen, "r_paren")                                                                           \
    X(LBracket, "l_bracket")                                                                       \
    X(RBracket, "r_bracket")                                                                       \
    X(LBrace, "l_brace")                                                                           \
    X(RBrace, "r_brace")                                                                           \
    X(Comma, "comma")                                                                              \
    X(Colon, "colon")                                                                              \
    X(Dot, "dot")                                                                                  \
    X(Arrow, "arrow")                                                                              \
    X(Question, "question")                                                                        \
    X(At, "at")                                                                                    \
    X(Assign, "assign")                                                                            \
    X(Plus, "plus")                                                                                \
    X(Minus, "minus")                                                                              \
    X(Star, "star")                                                                                \
    X(Slash, "slash")                                                                              \
    X(EqualEqual, "equal_equal")                                                                   \
    X(NotEqual, "not_equal")                                                                       \
    X(Less, "less")                                                                                \
    X(LessEqual, "less_equal")                                                                     \
    X(Greater, "greater")                                                                          \
    X(GreaterEqual, "greater_equal")                                                               \
    X(ShiftLeft, "shift_left")                                                                     \
    X(ShiftRight, "shift_right")                                                                   \
    X(LogicalShiftRight, "logical_shift_right")

enum class TokenKind {
#define X(name, dump) name,
    ALDER_SPECIAL_TOKENS(X) ALDER_KEYWORDS(X) ALDER_PUNCTUATION(X)
#undef X
};

/// Stable name used by `--dump-tokens`, e.g. "kw_fn", "l_paren", "int_literal".
std::string_view tokenKindName(TokenKind kind);

/// Keyword kind for an identifier spelling, if it is one.
std::optional<TokenKind> keywordKind(std::string_view spelling);

bool isKeyword(TokenKind kind);

struct Token {
    TokenKind kind = TokenKind::Eof;
    SourceSpan span;
    std::string_view text;   // exact source text (empty for newline at EOF, indent and dedent)
    std::string stringValue; // decoded contents of a string literal (escapes applied)

    bool is(TokenKind k) const { return kind == k; }
};

} // namespace alder
