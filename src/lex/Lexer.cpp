#include "lex/Lexer.h"

#include <cstdio>

namespace alder {

namespace {

bool isIdentStart(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isIdentChar(char c) { return isIdentStart(c) || isDigit(c); }

bool isDigitInBase(char c, int base) {
    switch (base) {
    case 2: return c == '0' || c == '1';
    case 8: return c >= '0' && c <= '7';
    case 16: return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    default: return isDigit(c);
    }
}

} // namespace

Lexer::Lexer(const SourceManager& sources, FileID file, DiagnosticEngine& diags)
    : file_(file), diags_(diags), text_(sources.text(file)) {}

char Lexer::peek(size_t ahead) const { return pos_ + ahead < text_.size() ? text_[pos_ + ahead] : '\0'; }

bool Lexer::match(char expected) {
    if (atEnd() || text_[pos_] != expected) return false;
    ++pos_;
    return true;
}

Token Lexer::make(TokenKind kind, uint32_t begin) {
    Token tok;
    tok.kind = kind;
    tok.span = spanFrom(begin);
    tok.text = text_.substr(begin, pos_ - begin);
    return tok;
}

Token Lexer::makeEmpty(TokenKind kind, uint32_t at) {
    Token tok;
    tok.kind = kind;
    tok.span = SourceSpan::at(file_, at);
    return tok;
}

std::vector<Token> Lexer::lexAll() {
    std::vector<Token> tokens;
    while (true) {
        tokens.push_back(next());
        if (tokens.back().is(TokenKind::Eof)) return tokens;
    }
}

Token Lexer::next() {
    while (true) {
        if (!pending_.empty()) {
            Token tok = std::move(pending_.front());
            pending_.pop_front();
            return tok;
        }
        if (finished_) return makeEmpty(TokenKind::Eof, static_cast<uint32_t>(text_.size()));

        if (atLineStart_ && brackets_.empty()) {
            handleLineStart();
            if (!pending_.empty()) continue;
        }

        skipInlineWhitespaceAndComments();
        if (atEnd()) {
            finishFile();
            continue;
        }

        char c = peek();
        if (c == '\n' || (c == '\r' && peek(1) == '\n')) {
            uint32_t begin = static_cast<uint32_t>(pos_);
            if (c == '\r') ++pos_;
            ++pos_;
            if (!brackets_.empty()) { // the line continues inside brackets
                bracketLineStart_ = true;
                bracketLineBegin_ = static_cast<uint32_t>(pos_);
                continue;
            }
            atLineStart_ = true;
            if (lineHasTokens_) {
                lineHasTokens_ = false;
                return make(TokenKind::Newline, begin);
            }
            continue;
        }

        if (bracketLineStart_) {
            bracketLineStart_ = false;
            // A line that starts with `return`, `if`, `fn`, ... can't be inside brackets: the
            // bracket was never closed. Close it here and lex this line normally, so one
            // missing ')' doesn't swallow the rest of the file.
            if (startsStatement()) {
                reportUnclosedBrackets(bracketLineBegin_);
                pos_ = bracketLineBegin_;
                atLineStart_ = true;
                lineHasTokens_ = false;
                pending_.push_back(makeEmpty(TokenKind::Newline, bracketLineBegin_));
                continue;
            }
        }

        Token tok = scanToken();
        lineHasTokens_ = true;
        atLineStart_ = false;
        return tok;
    }
}

// Called at the start of each line outside brackets: skips blank and comment-only lines,
// then compares the indentation of the next real line with the indentation stack.
void Lexer::handleLineStart() {
    atLineStart_ = false;
    while (true) {
        uint32_t lineBegin = static_cast<uint32_t>(pos_);
        bool sawSpace = false, sawTab = false;
        while (peek() == ' ' || peek() == '\t') {
            (advance() == ' ' ? sawSpace : sawTab) = true;
        }
        if (atEnd()) return; // trailing whitespace at end of file

        char c = peek();
        if (c == '#') {
            while (!atEnd() && peek() != '\n') ++pos_;
            if (atEnd()) return;
            ++pos_;
            continue;
        }
        if (c == '\n') {
            ++pos_;
            continue;
        }
        if (c == '\r' && peek(1) == '\n') {
            pos_ += 2;
            continue;
        }

        // A real line. Check the indentation characters.
        uint32_t width = static_cast<uint32_t>(pos_) - lineBegin;
        SourceSpan indentSpan{file_, lineBegin, static_cast<uint32_t>(pos_)};
        bool styleError = false; // a tabs/spaces error makes a width mismatch meaningless
        if (sawSpace && sawTab) {
            styleError = true;
            diags_.error(indentSpan, "indentation mixes tabs and spaces").help("indent with only tabs or only spaces");
        } else if (sawSpace || sawTab) {
            char used = sawTab ? '\t' : ' ';
            if (!indentChar_) {
                indentChar_ = used;
            } else if (*indentChar_ != used) {
                styleError = true;
                diags_
                    .error(indentSpan, std::string("this line indents with ") + (sawTab ? "tabs" : "spaces") +
                                           ", but earlier lines in this file use " + (sawTab ? "spaces" : "tabs"))
                    .help("indent with only tabs or only spaces");
            }
        }

        if (width > indents_.back().width) {
            indents_.push_back({width, false});
            Token tok = makeEmpty(TokenKind::Indent, lineBegin);
            tok.span = indentSpan;
            tok.text = text_.substr(lineBegin, width);
            pending_.push_back(std::move(tok));
        } else if (width < indents_.back().width) {
            while (indents_.back().width > width) {
                IndentLevel level = indents_.back();
                indents_.pop_back();
                if (!level.phantom) pending_.push_back(makeEmpty(TokenKind::Dedent, static_cast<uint32_t>(pos_)));
            }
            if (indents_.back().width != width) {
                if (!styleError)
                    diags_.error(indentSpan, "this line's indentation doesn't match any enclosing block")
                        .note("each line must line up with a block it closes, or with the block it's in");
                indents_.push_back({width, true});
            }
        }
        return;
    }
}

void Lexer::finishFile() {
    uint32_t end = static_cast<uint32_t>(text_.size());
    if (!brackets_.empty()) reportUnclosedBrackets(end);
    if (lineHasTokens_) {
        pending_.push_back(makeEmpty(TokenKind::Newline, end));
        lineHasTokens_ = false;
    }
    while (indents_.size() > 1) {
        IndentLevel level = indents_.back();
        indents_.pop_back();
        if (!level.phantom) pending_.push_back(makeEmpty(TokenKind::Dedent, end));
    }
    pending_.push_back(makeEmpty(TokenKind::Eof, end));
    finished_ = true;
}

// Report the innermost unclosed bracket and forget all of them. An Error token is queued
// so the parser stays quiet about the missing closer (it never reports at Error tokens).
void Lexer::reportUnclosedBrackets(uint32_t at) {
    const OpenBracket& open = brackets_.back(); // innermost, like Python
    char close = open.ch == '(' ? ')' : open.ch == '[' ? ']' : '}';
    diags_.error(SourceSpan{file_, open.offset, open.offset + 1}, std::string("'") + open.ch + "' was never closed")
        .help(std::string("add a matching '") + close + "'");
    brackets_.clear();
    pending_.push_back(makeEmpty(TokenKind::Error, at));
}

bool Lexer::startsStatement() const {
    size_t end = pos_;
    while (end < text_.size() && isIdentChar(text_[end])) ++end;
    std::optional<TokenKind> kw = keywordKind(text_.substr(pos_, end - pos_));
    if (!kw) return false;
    switch (*kw) {
    case TokenKind::KwFn:
    case TokenKind::KwClass:
    case TokenKind::KwStruct:
    case TokenKind::KwInterface:
    case TokenKind::KwExtern:
    case TokenKind::KwConst:
    case TokenKind::KwReturn:
    case TokenKind::KwIf:
    case TokenKind::KwElif:
    case TokenKind::KwElse:
    case TokenKind::KwWhile:
    case TokenKind::KwFor:
    case TokenKind::KwMatch:
    case TokenKind::KwCase:
    case TokenKind::KwExcept:
    case TokenKind::KwFinally:
    case TokenKind::KwWith:
    case TokenKind::KwLock:
    case TokenKind::KwRegion:
    case TokenKind::KwDefer:
    case TokenKind::KwRaise:
    case TokenKind::KwAssert:
    case TokenKind::KwPass:
    case TokenKind::KwBreak:
    case TokenKind::KwContinue: return true;
    default: return false;
    }
}

void Lexer::skipInlineWhitespaceAndComments() {
    while (!atEnd()) {
        char c = peek();
        if (c == ' ' || c == '\t' || (c == '\r' && peek(1) != '\n')) {
            ++pos_;
        } else if (c == '#') {
            while (!atEnd() && peek() != '\n' && !(peek() == '\r' && peek(1) == '\n')) ++pos_;
        } else {
            return;
        }
    }
}

Token Lexer::scanToken() {
    uint32_t begin = static_cast<uint32_t>(pos_);
    char c = advance();

    if (isIdentStart(c)) return scanIdentifierOrKeyword(begin);
    if (isDigit(c)) return scanNumber(begin);
    if (c == '"') return scanString(begin);

    switch (c) {
    case '(': brackets_.push_back({'(', begin}); return make(TokenKind::LParen, begin);
    case '[': brackets_.push_back({'[', begin}); return make(TokenKind::LBracket, begin);
    case '{': brackets_.push_back({'{', begin}); return make(TokenKind::LBrace, begin);
    case ')':
        if (!brackets_.empty()) brackets_.pop_back();
        return make(TokenKind::RParen, begin);
    case ']':
        if (!brackets_.empty()) brackets_.pop_back();
        return make(TokenKind::RBracket, begin);
    case '}':
        if (!brackets_.empty()) brackets_.pop_back();
        return make(TokenKind::RBrace, begin);
    case ',': return make(TokenKind::Comma, begin);
    case ':': return make(TokenKind::Colon, begin);
    case '.': return make(TokenKind::Dot, begin);
    case '?': return make(TokenKind::Question, begin);
    case '+': return make(match('=') ? TokenKind::PlusAssign : TokenKind::Plus, begin);
    case '*': return make(match('=') ? TokenKind::StarAssign : TokenKind::Star, begin);
    case '/': return make(match('=') ? TokenKind::SlashAssign : TokenKind::Slash, begin);
    case '%': return make(match('=') ? TokenKind::PercentAssign : TokenKind::Percent, begin);
    case '&': return make(match('=') ? TokenKind::AmpersandAssign : TokenKind::Ampersand, begin);
    case '|': return make(match('=') ? TokenKind::PipeAssign : TokenKind::Pipe, begin);
    case '^': return make(match('=') ? TokenKind::CaretAssign : TokenKind::Caret, begin);
    case '~': return make(TokenKind::Tilde, begin);
    case '-':
        if (match('>')) return make(TokenKind::Arrow, begin);
        return make(match('=') ? TokenKind::MinusAssign : TokenKind::Minus, begin);
    case '=': return make(match('=') ? TokenKind::EqualEqual : TokenKind::Assign, begin);
    case '!':
        if (match('=')) return make(TokenKind::NotEqual, begin);
        diags_.error(spanFrom(begin), "unexpected '!'").help("use `not` for logical negation");
        return make(TokenKind::Error, begin);
    case '<':
        if (match('<')) return make(match('=') ? TokenKind::ShiftLeftAssign : TokenKind::ShiftLeft, begin);
        if (match('=')) return make(TokenKind::LessEqual, begin);
        return make(TokenKind::Less, begin);
    case '>':
        if (match('>')) {
            if (match('>'))
                return make(match('=') ? TokenKind::LogicalShiftRightAssign : TokenKind::LogicalShiftRight, begin);
            return make(match('=') ? TokenKind::ShiftRightAssign : TokenKind::ShiftRight, begin);
        }
        if (match('=')) return make(TokenKind::GreaterEqual, begin);
        return make(TokenKind::Greater, begin);
    case '\'': {
        // Single-quoted strings: report, then skip to the closing quote on this line.
        while (!atEnd() && peek() != '\'' && peek() != '\n') ++pos_;
        match('\'');
        diags_.error(spanFrom(begin), "strings use double quotes").help("write \"...\" instead of '...'");
        return make(TokenKind::Error, begin);
    }
    default: break;
    }

    // Unknown character. Swallow a whole UTF-8 sequence so it's reported once.
    auto byte = static_cast<unsigned char>(c);
    if (byte >= 0x80) {
        while (!atEnd() && (static_cast<unsigned char>(peek()) & 0xC0) == 0x80) ++pos_;
        diags_.error(spanFrom(begin), "unexpected character '" + std::string(text_.substr(begin, pos_ - begin)) + "'")
            .note("identifiers and operators must be ASCII; non-ASCII text belongs inside strings");
    } else if (byte >= 0x20 && byte < 0x7F) {
        diags_.error(spanFrom(begin), std::string("unexpected character '") + c + "'");
    } else {
        char hex[8];
        std::snprintf(hex, sizeof hex, "0x%02X", byte);
        diags_.error(spanFrom(begin), std::string("unexpected control character (byte ") + hex + ")");
    }
    return make(TokenKind::Error, begin);
}

Token Lexer::scanIdentifierOrKeyword(uint32_t begin) {
    while (isIdentChar(peek())) ++pos_;
    Token tok = make(TokenKind::Identifier, begin);
    if (auto kw = keywordKind(tok.text)) tok.kind = *kw;
    return tok;
}

Token Lexer::scanNumber(uint32_t begin) {
    TokenKind kind = TokenKind::IntLiteral;
    int base = 10;
    if (text_[begin] == '0' &&
        (peek() == 'x' || peek() == 'X' || peek() == 'b' || peek() == 'B' || peek() == 'o' || peek() == 'O')) {
        char prefix = advance();
        base = (prefix == 'x' || prefix == 'X') ? 16 : (prefix == 'b' || prefix == 'B') ? 2 : 8;
        size_t digitsBegin = pos_;
        while (isDigitInBase(peek(), base) || peek() == '_') ++pos_;
        if (pos_ == digitsBegin) {
            diags_.error(spanFrom(begin), "expected digits after '0" + std::string(1, prefix) + "'");
            return make(TokenKind::Error, begin);
        }
    } else {
        while (isDigit(peek()) || peek() == '_') ++pos_;
        // A '.' only starts a fraction when a digit follows, so `1.method()` still works.
        if (peek() == '.' && isDigit(peek(1))) {
            kind = TokenKind::FloatLiteral;
            ++pos_;
            while (isDigit(peek()) || peek() == '_') ++pos_;
        }
        if ((peek() == 'e' || peek() == 'E') &&
            (isDigit(peek(1)) || ((peek(1) == '+' || peek(1) == '-') && isDigit(peek(2))))) {
            kind = TokenKind::FloatLiteral;
            pos_ += 2;
            while (isDigit(peek())) ++pos_;
        }
    }

    // Something like `12abc` or `0b102`: report the whole run as one bad literal.
    if (isIdentChar(peek())) {
        while (isIdentChar(peek())) ++pos_;
        diags_.error(spanFrom(begin),
                     "invalid number literal '" + std::string(text_.substr(begin, pos_ - begin)) + "'");
        return make(TokenKind::Error, begin);
    }

    Token tok = make(kind, begin);
    std::string_view digits = tok.text;
    if (digits.back() == '_' || digits.find("__") != std::string_view::npos ||
        digits.find("_.") != std::string_view::npos || digits.find("._") != std::string_view::npos) {
        diags_.error(tok.span, "'_' in a number must sit between two digits");
    }
    return tok;
}

Token Lexer::scanString(uint32_t begin) {
    std::string value;
    while (true) {
        if (atEnd() || peek() == '\n' || (peek() == '\r' && peek(1) == '\n')) {
            diags_.error(spanFrom(begin), "unterminated string literal").help("add a closing '\"'");
            return make(TokenKind::Error, begin);
        }
        char c = advance();
        if (c == '"') break;
        if (c != '\\') {
            value += c;
            continue;
        }
        uint32_t escapeBegin = static_cast<uint32_t>(pos_ - 1);
        if (atEnd() || peek() == '\n') continue; // reported as unterminated on the next iteration
        char e = advance();
        switch (e) {
        case 'n': value += '\n'; break;
        case 't': value += '\t'; break;
        case 'r': value += '\r'; break;
        case '0': value += '\0'; break;
        case '\\': value += '\\'; break;
        case '"': value += '"'; break;
        default:
            diags_.error(spanFrom(escapeBegin), std::string("unknown escape sequence '\\") + e + "'")
                .note("valid escapes are \\n \\t \\r \\0 \\\\ and \\\"");
            value += e;
        }
    }
    Token tok = make(TokenKind::StringLiteral, begin);
    tok.stringValue = std::move(value);
    return tok;
}

} // namespace alder
