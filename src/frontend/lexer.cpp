#include "frontend/lexer.hpp"
#include "rockjs/engine.hpp"
#include "frontend/diagnostics.hpp"
#include "frontend/unicode_identifier.hpp"
#include "platform/narrow_text.hpp"
#include "runtime/decimal_parse.hpp"
#include "runtime/radix_parse.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
namespace rockjs {
namespace {
template <class Output> void put(Output &out, unsigned cp) {
    if (cp < 128)
        out += char(cp);
    else if (cp < 2048) {
        out += char(192 | cp >> 6);
        out += char(128 | (cp & 63));
    } else if (cp < 65536) {
        out += char(224 | cp >> 12);
        out += char(128 | ((cp >> 6) & 63));
        out += char(128 | (cp & 63));
    } else {
        out += char(240 | cp >> 18);
        out += char(128 | ((cp >> 12) & 63));
        out += char(128 | ((cp >> 6) & 63));
        out += char(128 | (cp & 63));
    }
}
int digit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}
constexpr bool decimalDigit(char c) { return c >= '0' && c <= '9'; }
enum IdentifierByte : uint8_t { IdentifierStart = 1, IdentifierContinuation = 2 };
constexpr auto identifierBytes = [] {
    std::array<uint8_t, 256> table{};
    for (unsigned byte = 0; byte < 128; ++byte) {
        const auto c = char(byte);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$')
            table[byte] = IdentifierStart | IdentifierContinuation;
        else if (decimalDigit(c))
            table[byte] = IdentifierContinuation;
    }
    return table;
}();
bool alpha(char c) {
    const auto byte = static_cast<unsigned char>(c);
    return byte >= 128 || (identifierBytes[byte] & IdentifierStart);
}

// Group spellings by initial byte, with the longest spelling first in each group.
constexpr std::string_view compoundPunctuation[] = {
    "!==", "!=", "%=", "&&=", "&&", "&=", "**=", "**", "*=", "++", "+=", "--", "-=", "...", "/=",
    "<<=", "<<", "<=", "===", "==", "=>", ">>>=", ">>>", ">>=", ">>", ">=", "?" "?=", "??", "?.",
    "^=", "||=", "||", "|="
};
struct Punctuation {
    uint8_t begin = 0, end = 0;
    bool single = false;
};
constexpr auto punctuation = [] {
    std::array<Punctuation, 256> table{};
    for (char c : std::string_view("{}()[];,.?:+-*/%!~&|^<>="))
        table[static_cast<unsigned char>(c)].single = true;
    for (uint8_t i = 0; i < std::size(compoundPunctuation); ++i) {
        auto &range = table[static_cast<unsigned char>(compoundPunctuation[i].front())];
        if (!range.end)
            range.begin = i;
        range.end = i + 1;
    }
    return table;
}();
struct PunctuationSpelling {
    uint32_t bits;
    uint32_t mask;
    uint8_t width;
    bool optionalChain;
};
constexpr auto punctSpellings = [] {
    std::array<PunctuationSpelling, std::size(compoundPunctuation)> result{};
    for (size_t i = 0; i < result.size(); ++i) {
        const auto word = compoundPunctuation[i];
        uint32_t bits = 0, mask = 0;
        for (size_t unit = 0; unit < word.size(); ++unit) {
            bits |= uint32_t(uint8_t(word[unit])) << (8 * unit);
            mask |= UINT32_C(255) << (8 * unit);
        }
        result[i] = {bits, mask, uint8_t(word.size()), word == "?."};
    }
    return result;
}();
uint32_t punctuationPrefix(std::string_view source) {
    uint32_t prefix = 0;
    if constexpr (std::endian::native == std::endian::little) {
        if (source.size() >= sizeof(prefix)) {
            std::memcpy(&prefix, source.data(), sizeof(prefix));
            return prefix;
        }
    }
    for (size_t i = 0; i < std::min(source.size(), sizeof(prefix)); ++i)
        prefix |= uint32_t(uint8_t(source[i])) << (8 * i);
    return prefix;
}
size_t punctuationLength(std::string_view source) {
    const auto range = punctuation[static_cast<unsigned char>(source.front())];
    if (range.end && source.size() >= 2) {
        const auto prefix = punctuationPrefix(source);
        for (size_t index = range.begin; index < range.end; ++index) {
            const auto candidate = punctSpellings[index];
            if ((prefix & candidate.mask) == candidate.bits && source.size() >= candidate.width &&
                !(candidate.optionalChain && source.size() > 2 && decimalDigit(source[2])))
                return candidate.width;
        }
    }
    return range.single ? 1 : 0;
}
} // namespace
namespace {
struct BoundedUtf8 {
    std::span<char> buffer;
    size_t written = 0;
    void operator+=(char c) {
        if (written < buffer.size())
            buffer[written] = c;
        ++written;
    }
    std::optional<std::string_view> result() const {
        if (written > buffer.size())
            return {};
        return std::string_view(buffer.data(), written);
    }
};
template <bool combineSurrogates, class Output> void appendUtf8(Output &out, std::u16string_view input) {
    for (size_t i = 0; i < input.size(); i++) {
        unsigned c = input[i];
        if (combineSurrogates && c >= 0xd800 && c <= 0xdbff && i + 1 < input.size() &&
            input[i + 1] >= 0xdc00 && input[i + 1] <= 0xdfff)
            c = 0x10000 + ((c - 0xd800) << 10) + (input[++i] - 0xdc00);
        put(out, c);
    }
}
template <bool combineSurrogates> std::string encodeUtf8(std::u16string_view input) {
    if (input.size() < 16) {
        char bytes[16];
        size_t i = 0;
        for (; i < input.size() && input[i] < 128; ++i)
            bytes[i] = static_cast<char>(input[i]);
        if (i == input.size())
            return std::string(bytes, i);
    } else if (detail::fitsNarrowText<127>(input)) {
        return detail::narrowText(input);
    }
    std::string out;
    appendUtf8<combineSurrogates>(out, input);
    return out;
}
} // namespace
std::optional<std::string_view> detail::encodeMultibyte(std::u16string_view input,
                                                        std::span<char> buffer) {
    if (input.size() > buffer.size())
        return {};
    BoundedUtf8 out{buffer};
    appendUtf8<true>(out, input);
    return out.result();
}
std::optional<std::string_view> utf8FromLatin1Into(std::string_view input, std::span<char> buffer) {
    if (input.size() > buffer.size())
        return {};
    BoundedUtf8 out{buffer};
    for (unsigned char c : input)
        put(out, c);
    return out.result();
}
std::string utf8(std::u16string_view input) {
    return encodeUtf8<true>(input);
}
std::string cesu8(std::u16string_view input) {
    return encodeUtf8<false>(input);
}
std::string utf8FromLatin1(std::string_view input) {
    const auto nonAscii = [](unsigned char byte) { return byte >= 128; };
    const auto first = std::find_if(input.begin(), input.end(), nonAscii);
    if (first == input.end())
        return std::string(input);
    std::string output;
    output.reserve(input.size() + std::count_if(first, input.end(), nonAscii));
    output.append(input.substr(0, first - input.begin()));
    for (auto it = first; it != input.end(); ++it)
        put(output, static_cast<unsigned char>(*it));
    return output;
}
std::u16string utf16(std::string_view input) {
    if (std::all_of(input.begin(), input.end(), [](unsigned char c) { return c < 128; }))
        return std::u16string(input.begin(), input.end());
    std::u16string out;
    for (size_t i = 0; i < input.size();) {
        unsigned c = (unsigned char)input[i++];
        int extra = c < 128 ? 0 : c < 224 ? 1 : c < 240 ? 2 : 3;
        if (extra) {
            c &= (1u << (6 - extra)) - 1;
            for (int k = 0; k < extra; k++) {
                if (i == input.size() || ((unsigned char)input[i] & 192) != 128)
                    throw Error("SyntaxError: invalid UTF-8");
                c = (c << 6) | ((unsigned char)input[i++] & 63);
            }
        }
        if (c > 0x10ffff)
            throw Error("SyntaxError: invalid Unicode code point");
        if (c >= 0x10000) {
            c -= 0x10000;
            out += char16_t(0xd800 + (c >> 10));
            c = 0xdc00 + (c & 1023);
        }
        out += char16_t(c);
    }
    return out;
}
Token Lexer::readRegexpAt(const Token &division) {
    p = division.begin;
    line = division.line;
    nl = division.newline;
    return next(nullptr, nullptr);
}
Token Lexer::next(const Token *previous, const Token *before, Goal goal) {
    auto peek = [&](size_t off = 0) { return p + off < s.size() ? s[p + off] : '\0'; };
    auto space = [&]() -> int {
        if ((unsigned char)peek() < 128)
            return 0;
        for (std::string_view ch : {" ", " ", " ", " ", " ", " ", " ", " ", " ", " ", " ", " ", " ",
                                    " ", " ", " ", " ", "　", "﻿"})
            if (s.substr(p, ch.size()) == ch)
                return int(ch.size());
        return 0;
    };
    auto unicodeLine = [&] {
        return static_cast<unsigned char>(peek()) == 0xe2 &&
               (s.substr(p, 3) == " " || s.substr(p, 3) == " ");
    };
    auto failAt = [&](size_t offset, int sourceLine, std::string_view message, bool incomplete = false) {
        if (!quickJSCompatibility) {
            offset = p;
            sourceLine = line;
        }
        raiseSyntaxError(file, {sourceLine, sourceColumn(s, offset, quickJSCompatibility)}, message, incomplete);
    };
    // QuickJS uses distinct line break rules for restricted statements,
    // single-parameter arrows and lookahead after a closing parenthesis.
    bool arrowBreak = false, lineFeed = false;
    auto newline = [&] {
        if (s[p++] == '\r' && peek() == '\n')
            ++p;
        lineFeed |= s[p - 1] == '\n';
        arrowBreak = true;
        // The reported source line in QuickJS counts LF only. Keep the
        // syntactic line-terminator flags independent of source positions.
        line += !quickJSCompatibility || s[p - 1] == '\n';
        nl = true;
    };
    while (p < s.size()) {
        const char c = s[p];
        const auto byte = static_cast<unsigned char>(c);
        if (byte <= ' ') {
            switch (c) {
            case '\n': case '\r':
                newline();
                continue;
            case ' ': case '\t': case '\v': case '\f':
                ++p;
                continue;
            default:
                break;
            }
        } else if (byte >= 128) {
            if (const int width = space()) {
                if (unicodeLine()) {
                    line += !quickJSCompatibility;
                    nl = true;
                    arrowBreak = true;
                }
                p += width;
                continue;
            }
        }
        const bool htmlComment = !moduleGoal &&
                                 ((c == '<' && s.substr(p, 4) == "<!--") ||
                                  (c == '-' && (nl || !previous) && s.substr(p, 3) == "-->"));
        if (htmlComment || (c == '/' && peek(1) == '/') || (c == '#' && !p && peek(1) == '!')) {
            while (p < s.size() && peek() != '\n' && peek() != '\r' && !unicodeLine())
                ++p;
            if (quickJSCompatibility && p < s.size() && unicodeLine()) {
                p += 3;
                arrowBreak = true;
            }
            continue;
        }
        if (c == '/' && peek(1) == '*') {
            const auto start = p;
            const int openingLine = line;
            p += 2;
            while (p < s.size() && s.substr(p, 2) != "*/") {
                if (peek() == '\n' || peek() == '\r')
                    newline();
                else if (unicodeLine()) {
                    p += 3;
                    line += !quickJSCompatibility;
                    nl = true;
                } else
                    ++p;
            }
            if (p == s.size())
                raiseSyntaxError(file, {openingLine, sourceColumn(s, start, quickJSCompatibility)},
                                 quickJSCompatibility ? "unexpected end of comment" : "unterminated comment", true);
            p += 2;
            continue;
        }
        const size_t start = p;
        Token t(TokenKind::Punct, line, nl);
        auto fail = [&](std::string_view message, bool incomplete = false) {
            failAt(start, t.line, message, incomplete);
        };
        if (quickJSCompatibility) {
            t.breaksArrow = arrowBreak;
            t.breaksParameterListArrow = lineFeed;
        }
        nl = false;
        auto regexAllowed = [&] {
            if (!previous)
                return true;
            auto &last = *previous;
            if (afterControl)
                return true;
            if (last.kind == TokenKind::Word) {
                if (before && before->kind == TokenKind::Punct &&
                    (before->spelling() == "." || before->spelling() == "?."))
                    return false;
                if (last.spelling() == "of")
                    return !groups.empty() && groups.back() == Group::For && before &&
                           (before->kind == TokenKind::Word || before->spelling() == "]" ||
                            before->spelling() == "}");
                for (auto id : {"return", "throw", "case", "void", "typeof", "delete", "instanceof",
                                "in", "else", "do"})
                    if (last.spelling() == id)
                        return true;
            }
            return last.kind == TokenKind::Punct && last.spelling() != ")" && last.spelling() != "]" &&
                   last.spelling() != "}" && last.spelling() != "++" && last.spelling() != "--";
        };
        if (c == '/' && goal != Goal::Formal && regexAllowed()) {
            t.kind = TokenKind::Regex;
            ++p;
            bool group = false;
            size_t begin = p;
            while (p < s.size()) {
                char ch = peek();
                if (ch == '\n' || ch == '\r' || unicodeLine())
                    failAt(p, line, quickJSCompatibility ? "unexpected line terminator in regexp"
                                                        : "unterminated regular expression");
                if (ch == '/' && !group)
                    break;
                if (ch == '\\') {
                    ++p;
                    if (p == s.size() || peek() == '\n' || peek() == '\r' || unicodeLine())
                        fail(quickJSCompatibility ? "unexpected end of regexp" : "invalid regexp escape");
                    ++p;
                    continue;
                }
                if (ch == '[')
                    group = true;
                else if (ch == ']')
                    group = false;
                ++p;
            }
            if (p >= s.size())
                fail(quickJSCompatibility ? "unexpected end of regexp" : "unterminated regular expression");
            t.sourceText = s.substr(begin, p - begin);
            ++p;
            while (alpha(peek()) && !space())
                ++p;
        } else if (alpha(c) || c == '\\' || (c == '#' && (alpha(peek(1)) || peek(1) == '\\'))) {
            auto invalidIdentifier = [&](size_t at, const char *reason) {
                if (quickJSCompatibility && s[at] == '\\')
                    reason = goal == Goal::Formal ? "missing formal parameter"
                                                  : "unexpected token in expression: '\\'";
                failAt(at, line, reason);
            };
            bool privateName = c == '#';
            if (privateName)
                ++p;
            bool initial = true;
            size_t chunk = start;
            while (p < s.size()) {
                const char ch = s[p];
                const auto byte = static_cast<unsigned char>(ch);
                if (identifierBytes[byte] & (initial ? IdentifierStart : IdentifierContinuation)) {
                    do {
                        ++p;
                    } while (p < s.size() &&
                             (identifierBytes[static_cast<unsigned char>(s[p])] & IdentifierContinuation));
                    initial = false;
                    continue;
                }
                if (ch != '\\' && (byte < 128 || space()))
                    break;
                size_t at = p;
                uint32_t cp = 0;
                if (ch == '\\') {
                    t.decoded.append(s.substr(chunk, p - chunk));
                    t.escaped = true;
                    if (peek(1) != 'u')
                        invalidIdentifier(at, "invalid identifier escape");
                    p += 2;
                    bool braces = peek() == '{';
                    if (braces)
                        ++p;
                    int digits = 0;
                    while (p < s.size() && digit(peek()) >= 0 && (braces || digits < 4)) {
                        if (cp > 0x10ffff / 16)
                            invalidIdentifier(at, "invalid identifier escape");
                        cp = cp * 16 + digit(peek());
                        ++p;
                        ++digits;
                    }
                    if (!digits || (braces ? peek() != '}' : digits != 4) || cp > 0x10ffff)
                        invalidIdentifier(at, "invalid identifier escape");
                    if (braces)
                        ++p;
                    if (cp <= 0xffff)
                        t.decoded += utf8(std::u16string(1, char16_t(cp)));
                    else
                        t.decoded += utf8(std::u16string{char16_t(0xd800 + (cp - 0x10000) / 1024),
                                                      char16_t(0xdc00 + (cp - 0x10000) % 1024)});
                    chunk = p;
                } else {
                    unsigned char lead = ch;
                    int n = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
                    if (lead < 0xc2 || lead > 0xf4 || p + n > s.size())
                        invalidIdentifier(at, "invalid identifier character");
                    cp = lead & (0x7f >> n);
                    for (int i = 1; i < n; ++i) {
                        unsigned char next = peek(i);
                        if ((next & 0xc0) != 0x80)
                            invalidIdentifier(at, "invalid identifier character");
                        cp = (cp << 6) | (next & 63);
                    }
                    if ((n == 3 && cp < 0x800) || (n == 4 && cp < 0x10000))
                        invalidIdentifier(at, "invalid identifier character");
                    p += n;
                }
                bool valid = cp < 128 ? (alpha(char(cp)) || (!initial && cp >= '0' && cp <= '9'))
                                      : containsCodepoint(identifierStarts, cp) ||
                                            (!initial && (cp == 0x200c || cp == 0x200d ||
                                                          containsCodepoint(identifierExtensions, cp)));
                if (!valid) {
                    if (initial || ch == '\\')
                        invalidIdentifier(at, "invalid identifier character");
                    p = at;
                    break;
                }
                initial = false;
            }
            if (initial)
                fail("expected identifier");
            if (t.escaped)
                t.decoded.append(s.substr(chunk, p - chunk));
            t.kind = privateName ? TokenKind::PrivateName : TokenKind::Word;
        } else if (decimalDigit(c) || (c == '.' && decimalDigit(peek(1)))) {
            t.kind = TokenKind::Number;
            int base = 10;
            if (c == '0' && peek(1)) {
                switch (peek(1) | 32) {
                case 'x':
                    base = 16;
                    break;
                case 'o':
                    base = 8;
                    break;
                case 'b':
                    base = 2;
                    break;
                }
            }
            auto digits = [&](int radix) {
                size_t begin = p;
                auto valid = [&](char ch) {
                    if (radix == 10)
                        return decimalDigit(ch);
                    const int value = digit(ch);
                    return value >= 0 && value < radix;
                };
                while (valid(peek())) {
                    ++p;
                    if (peek() == '_') {
                        ++p;
                        if (!valid(peek()))
                            fail(quickJSCompatibility ? "invalid number literal" : "invalid numeric separator");
                    }
                }
                return p > begin;
            };
            if (base != 10) {
                p += 2;
                size_t first = p;
                if (!digits(base))
                    fail(quickJSCompatibility ? "invalid number literal" : "expected digits");
                if (peek() != 'n')
                    t.number = parseRadixNumber<true>(s.substr(first, p - first), base);
            } else {
                digits(10);
                auto integer = s.substr(start, p - start);
                bool leadingZero = integer.size() > 1 && integer.front() == '0';
                bool hasSeparator = integer.find('_') != integer.npos;
                if (leadingZero && hasSeparator)
                    fail(quickJSCompatibility ? "invalid number literal" : "invalid numeric separator after leading zero");
                bool octal = leadingZero && integer.find_first_not_of("01234567") == integer.npos;
                if (!octal && peek() == '.') {
                    ++p;
                    digits(10);
                }
                if (!octal && (peek() == 'e' || peek() == 'E')) {
                    ++p;
                    if (peek() == '+' || peek() == '-')
                        ++p;
                    if (!digits(10))
                        fail(quickJSCompatibility ? "invalid number literal" : "invalid exponent");
                }
                if (peek() != 'n') {
                    if (octal) {
                        t.number = parseRadixNumber(integer, 8);
                    } else if (!hasSeparator && integer.size() == p - start && integer.size() <= 15) {
                        // All integers with at most 15 decimal digits are exact binary64 values.
                        uint64_t value = 0;
                        for (char ch : integer)
                            value = value * 10 + unsigned(ch - '0');
                        t.number = double(value);
                    } else {
                        auto spelling = s.substr(start, p - start);
                        if (spelling.find('_') != spelling.npos) {
                            std::string normalized(spelling);
                            std::erase(normalized, '_');
                            t.number = parseDecimalNumber(normalized);
                        } else
                            t.number = parseDecimalNumber(spelling);
                    }
                }
            }
            if (peek() == 'n') {
                auto spelling = s.substr(start, p - start);
                if (base == 10 && (spelling.find_first_of(".eE") != spelling.npos ||
                                   (spelling.size() > 1 && spelling[0] == '0')))
                    fail(quickJSCompatibility ? "invalid number literal" : "invalid BigInt");
                t.kind = TokenKind::BigInt;
                if (spelling.find('_') == spelling.npos) {
                    t.sourceText = spelling;
                } else {
                    for (char ch : spelling)
                        if (ch != '_')
                            t.decoded += ch;
                }
                ++p;
            }
            if ((alpha(peek()) && !space()) || decimalDigit(peek()))
                fail(quickJSCompatibility ? "invalid number literal" : "invalid numeric literal");
        } else if (c == '\'' || c == '"' || c == 96 ||
                   (c == '}' && !interpolation.empty() && !interpolation.back())) {
            bool resume = c == '}', templ = c == 96 || resume, expression = false;
            if (resume && quickJSCompatibility && previous &&
                (previous->kind == TokenKind::TemplateHead || previous->kind == TokenKind::TemplateMiddle))
                fail("unexpected token in expression: '}'");
            bool surrogateEscape = false;
            char end = templ ? char(96) : c;
            if (resume)
                interpolation.pop_back();
            t.templateStart = templ && !resume;
            t.kind = resume ? TokenKind::TemplateTail : templ ? TokenKind::Template : TokenKind::String;
            ++p;
            if (!templ) {
                const auto first = p;
                while (p < s.size()) {
                    const unsigned char byte = s[p];
                    if (byte >= 128 || byte == end || byte == '\\' || byte == '\n' || byte == '\r')
                        break;
                    ++p;
                }
                const auto prefix = s.substr(first, p - first);
                if (p < s.size() && s[p] == end)
                    t.sourceText = prefix;
                else
                    t.decoded.assign(prefix);
            }
            while (p < s.size() && peek() != end) {
                if (templ && s.substr(p, 2) == "${") {
                    t.kind = resume ? TokenKind::TemplateMiddle : TokenKind::TemplateHead;
                    p += 2;
                    interpolation.push_back(0);
                    expression = true;
                    break;
                }
                char ch = peek();
                if (ch == '\n' || ch == '\r') {
                    if (!templ)
                        fail(quickJSCompatibility ? "unexpected end of string" : "newline in string");
                    newline();
                    nl = false;
                    t.decoded += '\n';
                    continue;
                }
                if (unicodeLine()) {
                    t.decoded += s.substr(p, 3);
                    p += 3;
                    line += !quickJSCompatibility;
                    continue;
                }
                ++p;
                if (ch != '\\') {
                    t.decoded += ch;
                    continue;
                }
                const auto escapeOffset = p - 1;
                if (p >= s.size())
                    fail(quickJSCompatibility ? "unexpected end of string" : "unterminated escape", true);
                ch = peek();
                if (ch == '\n' || ch == '\r') {
                    newline();
                    nl = false;
                    continue;
                }
                if (unicodeLine()) {
                    p += 3;
                    line += !quickJSCompatibility;
                    continue;
                }
                ++p;
                if (ch >= '0' && ch <= '9') {
                    if (ch != '0' || (peek() >= '0' && peek() <= '9')) {
                        if (templ)
                            t.invalidTemplate = true;
                        else if (moduleGoal)
                            fail("legacy escape in module string");
                        else
                            t.legacyEscape = true;
                    }
                    unsigned value = ch;
                    if (ch <= '7') {
                        value -= '0';
                        for (int remaining = ch <= '3' ? 2 : 1;
                             remaining > 0 && peek() >= '0' && peek() <= '7'; --remaining)
                            value = value * 8 + s[p++] - '0';
                    }
                    put(t.decoded, value);
                    continue;
                }
                switch (ch) {
                case 'n':
                    t.decoded += '\n';
                    break;
                case 'r':
                    t.decoded += '\r';
                    break;
                case 't':
                    t.decoded += '\t';
                    break;
                case 'b':
                    t.decoded += '\b';
                    break;
                case 'v':
                    t.decoded += '\v';
                    break;
                case 'f':
                    t.decoded += '\f';
                    break;
                case 'u':
                case 'x': {
                    unsigned value = 0;
                    bool valid = true;
                    if (ch == 'u' && peek() == '{') {
                        ++p;
                        valid = digit(peek()) >= 0;
                        while (digit(peek()) >= 0) {
                            if (value > 0x10ffff / 16)
                                valid = false;
                            else
                                value = value * 16 + digit(peek());
                            ++p;
                        }
                        valid = valid && value <= 0x10ffff && peek() == '}';
                        if (peek() == '}')
                            ++p;
                    } else {
                        int count = ch == 'u' ? 4 : 2;
                        for (; count && digit(peek()) >= 0; --count)
                            value = value * 16 + digit(s[p++]);
                        valid = count == 0;
                    }
                    if (!valid) {
                        if (!templ)
                            failAt(escapeOffset, line, quickJSCompatibility ? "malformed escape sequence in string literal" : "invalid escape");
                        t.invalidTemplate = true;
                        break;
                    }
                    surrogateEscape |= value >= 0xd800 && value <= 0xdbff;
                    put(t.decoded, value);
                    break;
                }
                default:
                    t.decoded += ch;
                }
            }
            if (surrogateEscape)
                t.decoded = utf8(utf16(t.decoded));
            if (!expression) {
                if (p == s.size())
                    fail(quickJSCompatibility ? "unexpected end of string" : "unterminated string", true);
                ++p;
            }
        } else {
            if (!interpolation.empty()) {
                if (c == '{')
                    ++interpolation.back();
                else if (c == '}')
                    --interpolation.back();
            }
            const auto length = punctuationLength(s.substr(p));
            if (!length && quickJSCompatibility && c > 0) {
                if (goal == Goal::Formal)
                    fail("missing formal parameter");
                fail("unexpected token in expression: '" + std::string(1, c) + "'");
            }
            if (!length)
                fail("unexpected character");
            p += length;
        }
        t.begin = start;
        t.end = p;
        if (!t.escaped && (t.kind == TokenKind::Number || t.kind == TokenKind::Word ||
                           t.kind == TokenKind::PrivateName || t.kind == TokenKind::Punct))
            t.sourceText = s.substr(start, p - start);
        if (t.kind == TokenKind::String && p - start == 12 && t.spelling() == "use strict")
            t.rawStrict = true;
        afterControl = false;
        if (t.kind == TokenKind::Punct) {
            if (c == '(' || c == '[' || c == '{') {
                Group group = Group::Expression;
                if (c == '(' && previous && previous->kind == TokenKind::Word &&
                    !(before && (before->spelling() == "." || before->spelling() == "?."))) {
                    const auto &last = previous->spelling();
                    if (last == "for")
                        group = Group::For;
                    else if (last == "if" || last == "while" || last == "with")
                        group = Group::Control;
                }
                groups.push_back(group);
            } else if ((c == ')' || c == ']' || c == '}') && !groups.empty()) {
                afterControl = c == ')' && groups.back() != Group::Expression;
                groups.pop_back();
            }
        }
        return t;
    }
    if (!interpolation.empty())
        failAt(p, line, quickJSCompatibility ? "unexpected token in expression: ''" : "unterminated template expression", true);
    Token end(TokenKind::End, line, nl);
    end.begin = end.end = p;
    return end;
}
} // namespace rockjs
