#pragma once

#include "basic/Diagnostic.h"
#include "basic/SourceManager.h"
#include "lex/Token.h"

#include <deque>
#include <optional>
#include <vector>

namespace alder {

/// Turns Alder source into tokens, including NEWLINE / INDENT / DEDENT for the
/// indentation-based block structure.
///
/// Rules:
///  - Blank lines and comment-only lines produce no tokens.
///  - Inside (), [] and {} newlines and indentation are ignored, so expressions can span lines.
///  - A file must indent with either tabs or spaces, not both.
///  - Problems are reported to the DiagnosticEngine; the lexer then keeps going
///    (emitting an Error token where needed) so later stages can report more.
class Lexer {
public:
    Lexer(const SourceManager& sources, FileID file, DiagnosticEngine& diags);

    Token next();

    /// Lex the whole buffer; the last token is always Eof.
    std::vector<Token> lexAll();

private:
    struct IndentLevel {
        uint32_t width;
        bool phantom; // pushed only to recover from a bad dedent; emits no INDENT/DEDENT
    };

    // Character access.
    bool atEnd() const { return pos_ >= text_.size(); }
    char peek(size_t ahead = 0) const;
    char advance() { return text_[pos_++]; }
    bool match(char expected);

    Token make(TokenKind kind, uint32_t begin);
    Token makeEmpty(TokenKind kind, uint32_t at);
    SourceSpan spanFrom(uint32_t begin) const { return {file_, begin, static_cast<uint32_t>(pos_)}; }

    void handleLineStart();
    void finishFile();
    void reportUnclosedBrackets(uint32_t at);
    bool startsStatement() const;
    void skipInlineWhitespaceAndComments();

    Token scanToken();
    Token scanIdentifierOrKeyword(uint32_t begin);
    Token scanNumber(uint32_t begin);
    Token scanString(uint32_t begin);

    FileID file_;
    DiagnosticEngine& diags_;
    std::string_view text_;
    size_t pos_ = 0;

    std::deque<Token> pending_;
    std::vector<IndentLevel> indents_{{0, false}};
    std::optional<char> indentChar_; // ' ' or '\t', fixed by the first indented line
    struct OpenBracket {
        char ch;
        uint32_t offset;
    };
    std::vector<OpenBracket> brackets_; // unclosed ( [ {, innermost last
    bool bracketLineStart_ = false;     // at the first token of a line that continues inside brackets
    uint32_t bracketLineBegin_ = 0;     // offset where that line starts
    bool atLineStart_ = true;
    bool lineHasTokens_ = false;
    bool finished_ = false;
};

} // namespace alder
