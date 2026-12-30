#include "lex/Token.h"

#include <unordered_map>

namespace alder {

std::string_view tokenKindName(TokenKind kind) {
    switch (kind) {
#define X(name, dump)                                                                              \
    case TokenKind::name: return dump;
        ALDER_SPECIAL_TOKENS(X)
        ALDER_PUNCTUATION(X)
#undef X
#define KEYWORD(name, spelling)                                                                    \
    case TokenKind::name: return "kw_" spelling;
        ALDER_KEYWORDS(KEYWORD)
#undef KEYWORD
    }
    return "unknown";
}

std::optional<TokenKind> keywordKind(std::string_view spelling) {
    static const std::unordered_map<std::string_view, TokenKind> table = {
#define KEYWORD(name, text) {text, TokenKind::name},
        ALDER_KEYWORDS(KEYWORD)
#undef KEYWORD
    };
    auto it = table.find(spelling);
    if (it == table.end()) return std::nullopt;
    return it->second;
}

bool isKeyword(TokenKind kind) {
    switch (kind) {
#define KEYWORD(name, spelling) case TokenKind::name:
        ALDER_KEYWORDS(KEYWORD)
#undef KEYWORD
        return true;
    default:
        return false;
    }
}

} // namespace alder
