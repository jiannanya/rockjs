#include "frontend/lexer.hpp"
#include <array>

namespace rockjs {
namespace {
constexpr auto plainBlockSpecial = [] {
    std::array<bool, 256> table{};
    for (unsigned byte = 128; byte < table.size(); ++byte)
        table[byte] = true;
    for (unsigned char byte : std::string_view("{}\n\r'\"`/<-\\"))
        table[byte] = true;
    return table;
}();

struct PlainBlock {
    std::string_view input;
    size_t cursor;
    int line;
    bool quickJSCompatibility;

    void newline(char c) {
        if (c == '\r' && cursor < input.size() && input[cursor] == '\n')
            ++cursor;
        line += !quickJSCompatibility || input[cursor - 1] == '\n';
    }

    bool string(char quote) {
        while (cursor < input.size()) {
            const auto c = input[cursor++];
            if (c == quote)
                return true;
            if (static_cast<unsigned char>(c) >= 128)
                return false;
            if (c == '\n' || c == '\r') {
                if (quote != '`')
                    return false;
                newline(c);
            }
            if (c == '$' && quote == '`' && cursor < input.size() && input[cursor] == '{')
                return false;
            if (c != '\\')
                continue;
            if (cursor == input.size())
                return false;
            const auto escaped = input[cursor++];
            if (escaped == '\n' || escaped == '\r')
                newline(escaped);
            if (static_cast<unsigned char>(escaped) >= 128)
                return false;
        }
        return false;
    }

    bool comment() {
        if (cursor == input.size())
            return false;
        const auto kind = input[cursor++];
        if (kind != '*' && kind != '/')
            return false;
        while (cursor < input.size()) {
            const auto c = input[cursor++];
            if (static_cast<unsigned char>(c) >= 128)
                return false;
            if (c == '\n' || c == '\r') {
                newline(c);
                if (kind == '/')
                    return true;
            }
            if (kind == '*' && c == '*' && cursor < input.size() && input[cursor] == '/') {
                ++cursor;
                return true;
            }
        }
        return false;
    }

    bool slash() {
        if (cursor < input.size() && (input[cursor] == '/' || input[cursor] == '*'))
            return comment();
        auto before = cursor - 1;
        while (before && (input[before - 1] == ' ' || input[before - 1] == '\t'))
            --before;
        // A decimal digit ending the previous token on this line permits division.
        if (before && input[before - 1] >= '0' && input[before - 1] <= '9')
            return true;
        // A regexp must close on this line. Without another slash, the
        // complete parser can only accept this as division or assignment.
        const auto next = input.find_first_of("/\r\n", cursor);
        return next == std::string_view::npos || input[next] != '/';
    }

    bool scan() {
        size_t depth = 1;
        while (cursor < input.size()) {
            const auto c = input[cursor++];
            const auto byte = static_cast<unsigned char>(c);
            if (!plainBlockSpecial[byte])
                continue;
            if (byte >= 128 || c == '\\')
                return false;
            switch (c) {
            case '{':
                ++depth;
                break;
            case '}':
                if (--depth == 0)
                    return true;
                break;
            case '\n':
            case '\r':
                newline(c);
                break;
            case '\'':
            case '"':
            case '`':
                if (!string(c))
                    return false;
                break;
            case '/':
                if (!slash())
                    return false;
                break;
            case '<':
                if (input.substr(cursor, 3) == "!--")
                    return false;
                break;
            case '-':
                if (input.substr(cursor, 2) == "->")
                    return false;
                break;
            }
        }
        return false;
    }
};
} // namespace

std::optional<Token> Lexer::skipPlainBlock(const Token &open) {
    if (open.kind != TokenKind::Punct || open.spelling() != "{" || p != open.end || p < blockedThrough ||
        groups.empty() || !interpolation.empty())
        return {};
    // The declaration pass needs only the function name. The complete pass
    // still parses the body. Leave cursor and lexical context intact when a
    // regexp, template, or non-ASCII sequence needs the general lexer.
    PlainBlock probe{s, p, line, quickJSCompatibility};
    if (!probe.scan()) {
        // A nested candidate inside the portion already scanned cannot
        // force another pass over the same ambiguous source.
        blockedThrough = probe.cursor;
        return {};
    }
    p = probe.cursor;
    line = probe.line;
    groups.pop_back();
    afterControl = nl = false;
    Token close(TokenKind::Punct, line, false);
    close.sourceText = s.substr(p - 1, 1);
    close.begin = p - 1;
    close.end = p;
    return close;
}
} // namespace rockjs
