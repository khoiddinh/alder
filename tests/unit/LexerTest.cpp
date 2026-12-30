#include "lex/Lexer.h"

#include <gtest/gtest.h>

using namespace alder;
using K = TokenKind;

namespace {

struct Lexed {
    std::vector<Token> tokens;
    std::vector<Diagnostic> diagnostics;

    std::vector<TokenKind> kinds() const {
        std::vector<TokenKind> out;
        for (const Token& t : tokens) out.push_back(t.kind);
        return out;
    }
    bool hasErrors() const { return !diagnostics.empty(); }
};

// The SourceManager must outlive the tokens (they point into its text), so keep one per test.
Lexed lex(SourceManager& sm, std::string source) {
    FileID f = sm.addBuffer("t.adr", std::move(source));
    DiagnosticEngine diags(sm);
    Lexer lexer(sm, f, diags);
    Lexed result;
    result.tokens = lexer.lexAll();
    result.diagnostics = diags.diagnostics();
    return result;
}

} // namespace

// ---- basic tokens ----

TEST(Lexer, EmptyFileIsJustEof) {
    SourceManager sm;
    EXPECT_EQ(lex(sm, "").kinds(), (std::vector<K>{K::Eof}));
    EXPECT_EQ(lex(sm, "\n\n  \n# only a comment\n").kinds(), (std::vector<K>{K::Eof}));
}

TEST(Lexer, IdentifiersAndKeywords) {
    SourceManager sm;
    auto r = lex(sm, "fn main _x x1 final const struct finally raises none");
    EXPECT_EQ(r.kinds(), (std::vector<K>{K::KwFn, K::Identifier, K::Identifier, K::Identifier, K::KwFinal, K::KwConst,
                                         K::KwStruct, K::KwFinally, K::KwRaises, K::KwNone, K::Newline, K::Eof}));
    EXPECT_EQ(r.tokens[1].text, "main");
    EXPECT_FALSE(r.hasErrors());
}

TEST(Lexer, EveryKeywordRoundTrips) {
    for (const char* kw : {"and",    "as",    "assert", "break", "case",      "class",  "const", "continue", "copy",
                           "daemon", "defer", "elif",   "else",  "except",    "extern", "false", "final",    "finally",
                           "fn",     "for",   "if",     "in",    "interface", "match",  "none",  "not",      "or",
                           "pass",   "raise", "raises", "ref",   "region",    "return", "spawn", "static",   "struct",
                           "true",   "try",   "unsafe", "while", "with"}) {
        auto kind = keywordKind(kw);
        ASSERT_TRUE(kind.has_value()) << kw;
        EXPECT_TRUE(isKeyword(*kind));
        EXPECT_EQ(tokenKindName(*kind), std::string("kw_") + kw);
    }
    EXPECT_FALSE(keywordKind("def").has_value());  // macros were removed
    EXPECT_FALSE(keywordKind("self").has_value()); // self/super are ordinary identifiers
    EXPECT_FALSE(keywordKind("int").has_value());  // type names are identifiers
}

TEST(Lexer, OperatorsAreGreedy) {
    SourceManager sm;
    auto r = lex(sm, "a >>> b >> c > d >= e << f <= g < h == i != j = k -> l");
    std::vector<K> ops;
    for (const Token& t : r.tokens)
        if (t.kind != K::Identifier && t.kind != K::Newline && t.kind != K::Eof) ops.push_back(t.kind);
    EXPECT_EQ(ops, (std::vector<K>{K::LogicalShiftRight, K::ShiftRight, K::Greater, K::GreaterEqual, K::ShiftLeft,
                                   K::LessEqual, K::Less, K::EqualEqual, K::NotEqual, K::Assign, K::Arrow}));
}

TEST(Lexer, Punctuation) {
    SourceManager sm;
    auto r = lex(sm, "( ) [ ] { } , : . ? @ + - * /");
    EXPECT_EQ(r.kinds(),
              (std::vector<K>{K::LParen, K::RParen, K::LBracket, K::RBracket, K::LBrace, K::RBrace, K::Comma, K::Colon,
                              K::Dot, K::Question, K::At, K::Plus, K::Minus, K::Star, K::Slash, K::Newline, K::Eof}));
}

TEST(Lexer, SpansAndText) {
    SourceManager sm;
    auto r = lex(sm, "x = foo(12)");
    ASSERT_GE(r.tokens.size(), 6u);
    const Token& foo = r.tokens[2];
    EXPECT_EQ(foo.text, "foo");
    EXPECT_EQ(foo.span.begin, 4u);
    EXPECT_EQ(foo.span.end, 7u);
    EXPECT_EQ(r.tokens[4].text, "12");
}

// ---- numbers ----

TEST(Lexer, NumberLiterals) {
    SourceManager sm;
    auto r = lex(sm, "0 42 1_000_000 3.14 1e9 2.5e-3 6E+2 0xFF 0b1010 0o17");
    std::vector<std::pair<K, std::string_view>> got;
    for (const Token& t : r.tokens)
        if (t.kind == K::IntLiteral || t.kind == K::FloatLiteral) got.push_back({t.kind, t.text});
    EXPECT_EQ(got, (std::vector<std::pair<K, std::string_view>>{
                       {K::IntLiteral, "0"},
                       {K::IntLiteral, "42"},
                       {K::IntLiteral, "1_000_000"},
                       {K::FloatLiteral, "3.14"},
                       {K::FloatLiteral, "1e9"},
                       {K::FloatLiteral, "2.5e-3"},
                       {K::FloatLiteral, "6E+2"},
                       {K::IntLiteral, "0xFF"},
                       {K::IntLiteral, "0b1010"},
                       {K::IntLiteral, "0o17"},
                   }));
    EXPECT_FALSE(r.hasErrors());
}

TEST(Lexer, DotAfterIntegerIsMemberAccessNotAFloat) {
    SourceManager sm;
    EXPECT_EQ(lex(sm, "1.bits").kinds(), (std::vector<K>{K::IntLiteral, K::Dot, K::Identifier, K::Newline, K::Eof}));
    // Slices and views keep working: nums[1:3], nums{1:}
    EXPECT_EQ(lex(sm, "n{1:}").kinds(),
              (std::vector<K>{K::Identifier, K::LBrace, K::IntLiteral, K::Colon, K::RBrace, K::Newline, K::Eof}));
}

TEST(Lexer, BadNumberLiterals) {
    for (const char* src : {"12abc", "0b102", "0x", "1__0", "10_", "1e"}) {
        SourceManager sm;
        auto r = lex(sm, src);
        EXPECT_TRUE(r.hasErrors()) << src;
    }
}

// ---- strings ----

TEST(Lexer, StringEscapes) {
    SourceManager sm;
    auto r = lex(sm, R"("a\nb\t\"q\"\\ \0end")");
    ASSERT_EQ(r.tokens[0].kind, K::StringLiteral);
    EXPECT_EQ(r.tokens[0].stringValue, std::string("a\nb\t\"q\"\\ \0end", 13));
    EXPECT_EQ(r.tokens[0].text, R"("a\nb\t\"q\"\\ \0end")");
    EXPECT_FALSE(r.hasErrors());
}

TEST(Lexer, StringErrors) {
    {
        SourceManager sm;
        auto r = lex(sm, "x = \"no end\ny = 1");
        ASSERT_EQ(r.diagnostics.size(), 1u);
        EXPECT_EQ(r.diagnostics[0].message, "unterminated string literal");
        // Lexing continues on the next line.
        EXPECT_EQ(r.kinds(), (std::vector<K>{K::Identifier, K::Assign, K::Error, K::Newline, K::Identifier, K::Assign,
                                             K::IntLiteral, K::Newline, K::Eof}));
    }
    {
        SourceManager sm;
        auto r = lex(sm, R"("bad \q escape")");
        ASSERT_EQ(r.diagnostics.size(), 1u);
        EXPECT_EQ(r.diagnostics[0].message, "unknown escape sequence '\\q'");
        EXPECT_EQ(r.tokens[0].kind, K::StringLiteral); // still a usable token
    }
    {
        SourceManager sm;
        auto r = lex(sm, "'single'");
        ASSERT_EQ(r.diagnostics.size(), 1u);
        EXPECT_EQ(r.diagnostics[0].message, "strings use double quotes");
    }
}

TEST(Lexer, UnexpectedCharacters) {
    SourceManager sm;
    auto r = lex(sm, "a $ b ! c π");
    ASSERT_EQ(r.diagnostics.size(), 3u);
    EXPECT_EQ(r.diagnostics[0].message, "unexpected character '$'");
    EXPECT_EQ(r.diagnostics[1].message, "unexpected '!'");
    EXPECT_EQ(r.diagnostics[2].message, "unexpected character 'π'");
}

// ---- comments and newlines ----

TEST(Lexer, CommentsAreSkipped) {
    SourceManager sm;
    EXPECT_EQ(lex(sm, "x = 1 # trailing\n# full line\ny = 2\n").kinds(),
              (std::vector<K>{K::Identifier, K::Assign, K::IntLiteral, K::Newline, K::Identifier, K::Assign,
                              K::IntLiteral, K::Newline, K::Eof}));
}

TEST(Lexer, MissingFinalNewlineStillEndsTheLine) {
    SourceManager sm;
    EXPECT_EQ(lex(sm, "x").kinds(), (std::vector<K>{K::Identifier, K::Newline, K::Eof}));
}

TEST(Lexer, WindowsLineEndings) {
    SourceManager sm;
    auto r = lex(sm, "if a:\r\n    b\r\n");
    EXPECT_EQ(r.kinds(), (std::vector<K>{K::KwIf, K::Identifier, K::Colon, K::Newline, K::Indent, K::Identifier,
                                         K::Newline, K::Dedent, K::Eof}));
    EXPECT_FALSE(r.hasErrors());
}

TEST(Lexer, NewlinesInsideBracketsAreIgnored) {
    SourceManager sm;
    auto r = lex(sm, "x = add(1,\n        2)\nnums = [\n  1,\n  2,\n]\n");
    EXPECT_EQ(r.kinds(),
              (std::vector<K>{K::Identifier, K::Assign, K::Identifier, K::LParen, K::IntLiteral, K::Comma,
                              K::IntLiteral, K::RParen, K::Newline, K::Identifier, K::Assign, K::LBracket,
                              K::IntLiteral, K::Comma, K::IntLiteral, K::Comma, K::RBracket, K::Newline, K::Eof}));
    EXPECT_FALSE(r.hasErrors());
}

// ---- indentation ----

TEST(Lexer, IndentAndDedent) {
    SourceManager sm;
    auto r = lex(sm, "fn f() -> int:\n    if x:\n        return 1\n    return 0\n");
    EXPECT_EQ(r.kinds(),
              (std::vector<K>{K::KwFn,     K::Identifier, K::LParen,   K::RParen,     K::Arrow,      K::Identifier,
                              K::Colon,    K::Newline,    K::Indent,   K::KwIf,       K::Identifier, K::Colon,
                              K::Newline,  K::Indent,     K::KwReturn, K::IntLiteral, K::Newline,    K::Dedent,
                              K::KwReturn, K::IntLiteral, K::Newline,  K::Dedent,     K::Eof}));
    EXPECT_FALSE(r.hasErrors());
}

TEST(Lexer, SeveralDedentsAtOnceAndAtEof) {
    SourceManager sm;
    auto r = lex(sm, "a:\n  b:\n    c:\n      d\ne\n  f:\n    g");
    EXPECT_EQ(r.kinds(),
              (std::vector<K>{K::Identifier, K::Colon,   K::Newline,    K::Indent, K::Identifier, K::Colon,
                              K::Newline,    K::Indent,  K::Identifier, K::Colon,  K::Newline,    K::Indent,
                              K::Identifier, K::Newline, K::Dedent,     K::Dedent, K::Dedent,     K::Identifier,
                              K::Newline,    K::Indent,  K::Identifier, K::Colon,  K::Newline,    K::Indent,
                              K::Identifier, K::Newline, K::Dedent,     K::Dedent, K::Eof}));
}

TEST(Lexer, BlankAndCommentLinesDontAffectIndentation) {
    SourceManager sm;
    auto r = lex(sm, "if a:\n    b\n\n  # odd comment indent\n\t\n    c\nd\n");
    EXPECT_EQ(r.kinds(),
              (std::vector<K>{K::KwIf, K::Identifier, K::Colon, K::Newline, K::Indent, K::Identifier, K::Newline,
                              K::Identifier, K::Newline, K::Dedent, K::Identifier, K::Newline, K::Eof}));
    EXPECT_FALSE(r.hasErrors());
}

TEST(Lexer, TabIndentation) {
    SourceManager sm;
    auto r = lex(sm, "if a:\n\tb\n\tif c:\n\t\td\n");
    EXPECT_EQ(r.kinds(), (std::vector<K>{K::KwIf, K::Identifier, K::Colon, K::Newline, K::Indent, K::Identifier,
                                         K::Newline, K::KwIf, K::Identifier, K::Colon, K::Newline, K::Indent,
                                         K::Identifier, K::Newline, K::Dedent, K::Dedent, K::Eof}));
    EXPECT_FALSE(r.hasErrors());
}

TEST(Lexer, MixedTabsAndSpacesOnOneLine) {
    SourceManager sm;
    auto r = lex(sm, "if a:\n \tb\n");
    ASSERT_EQ(r.diagnostics.size(), 1u);
    EXPECT_EQ(r.diagnostics[0].message, "indentation mixes tabs and spaces");
}

TEST(Lexer, TabsAfterSpacesInTheSameFile) {
    SourceManager sm;
    auto r = lex(sm, "if a:\n    b\nif c:\n\td\n");
    ASSERT_EQ(r.diagnostics.size(), 1u);
    EXPECT_EQ(r.diagnostics[0].message, "this line indents with tabs, but earlier lines in this file use spaces");
    EXPECT_EQ(sm.lineColumn(r.diagnostics[0].span->file, r.diagnostics[0].span->begin).line, 4u);
}

TEST(Lexer, DedentToAnUnknownLevel) {
    SourceManager sm;
    auto r = lex(sm, "if a:\n    b\n  c\n  d\ne\n");
    ASSERT_EQ(r.diagnostics.size(), 1u); // reported once, not for every line at that level
    EXPECT_EQ(r.diagnostics[0].message, "this line's indentation doesn't match any enclosing block");
    // Recovery: one DEDENT closes the `if` block, the misaligned lines need no extra INDENT/DEDENT.
    EXPECT_EQ(r.kinds(), (std::vector<K>{K::KwIf, K::Identifier, K::Colon, K::Newline, K::Indent, K::Identifier,
                                         K::Newline, K::Dedent, K::Identifier, K::Newline, K::Identifier, K::Newline,
                                         K::Identifier, K::Newline, K::Eof}));
}

TEST(Lexer, BracketsDontLeakIntoIndentation) {
    SourceManager sm;
    auto r = lex(sm, "if a:\n    x = [1,\n2]\n    y\n");
    EXPECT_EQ(r.kinds(), (std::vector<K>{K::KwIf, K::Identifier, K::Colon, K::Newline, K::Indent, K::Identifier,
                                         K::Assign, K::LBracket, K::IntLiteral, K::Comma, K::IntLiteral, K::RBracket,
                                         K::Newline, K::Identifier, K::Newline, K::Dedent, K::Eof}));
    EXPECT_FALSE(r.hasErrors());
}

TEST(Lexer, CompoundAssignmentOperators) {
    SourceManager sm;
    auto r = lex(sm, "a += b -= c *= d /= e %= f <<= f >>= g >>>= h -> i");
    std::vector<K> ops;
    for (const Token& t : r.tokens)
        if (t.kind != K::Identifier && t.kind != K::Newline && t.kind != K::Eof) ops.push_back(t.kind);
    EXPECT_EQ(ops, (std::vector<K>{K::PlusAssign, K::MinusAssign, K::StarAssign, K::SlashAssign, K::PercentAssign,
                                   K::ShiftLeftAssign, K::ShiftRightAssign, K::LogicalShiftRightAssign, K::Arrow}));
    EXPECT_FALSE(r.hasErrors());
}
