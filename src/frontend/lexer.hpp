#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
namespace rockjs {
enum class TokenKind : uint8_t {
    End,
    Word,
    PrivateName,
    Number,
    BigInt,
    Regex,
    String,
    Template,
    TemplateHead,
    TemplateMiddle,
    TemplateTail,
    Punct
};
struct Token {
    std::string decoded;
    // The original input outlives the token buffer. Escapes use owned storage.
    std::string_view sourceText;
    double number = 0;
    size_t begin = 0, end = 0;
    uint64_t shortSpelling = 0;
    int line;
    TokenKind kind;
    bool newline : 1;
    bool templateStart : 1 = false, rawStrict : 1 = false, escaped : 1 = false;
    bool invalidTemplate : 1 = false, legacyEscape : 1 = false;
    bool breaksArrow : 1, breaksParameterListArrow : 1;

    Token(TokenKind kind, int line, bool newline)
        : line(line), kind(kind), newline(newline), breaksArrow(newline), breaksParameterListArrow(newline) {}
    std::string_view spelling() const { return sourceText.data() ? sourceText : decoded; }
    std::string copySpelling() const { return std::string(spelling()); }
    std::string takeSpelling() && { return sourceText.data() ? copySpelling() : std::move(decoded); }
    std::string_view regexpFlags() const {
        // The token covers the slash delimiters and flags. Its source view covers only the pattern.
        return {sourceText.data() + sourceText.size() + 1, end - begin - sourceText.size() - 2};
    }
};
class Lexer {
    std::string_view s, file;
    std::vector<unsigned> interpolation;
    enum class Group : uint8_t { Expression, Control, For };
    class GroupStack {
        static constexpr uint64_t full = UINT64_C(1) << 62;
        // The high sentinel records depth, including groups encoded as zero.
        uint64_t packed = 1;
        std::vector<Group> spill;

      public:
        bool empty() const { return packed == 1; }
        Group back() const { return spill.empty() ? Group(packed & 3) : spill.back(); }
        void push_back(Group group) {
            if (packed < full)
                packed = (packed << 2) | uint8_t(group);
            else
                spill.push_back(group);
        }
        void pop_back() {
            if (spill.empty())
                packed >>= 2;
            else
                spill.pop_back();
        }
    } groups;
    size_t p = 0, blockedThrough = 0;
    int line = 1;
    bool afterControl = false, nl = false, moduleGoal = false, quickJSCompatibility = false;

  public:
    Lexer(std::string_view input, std::string_view filename, bool module = false, bool compatibility = false)
        : s(input), file(filename), moduleGoal(module), quickJSCompatibility(compatibility) {}
    enum class Goal { Automatic, Formal };
    Token next(const Token *previous, const Token *before, Goal goal = Goal::Automatic);
    // A division token moves only the input cursor. The parser can reuse the
    // current lexer state when its grammar calls for a regexp here.
    Token readRegexpAt(const Token &division);
    std::optional<Token> skipPlainBlock(const Token &open);
};
std::u16string utf16(std::string_view input);
std::string utf8(std::u16string_view input);
namespace detail {
std::optional<std::string_view> encodeMultibyte(std::u16string_view, std::span<char>);
}
// Return a view into the caller's buffer only for a complete encoding.
// A truncated prefix must never match another property name.
inline std::optional<std::string_view> utf8Into(std::u16string_view input, std::span<char> buffer) {
    if (input.size() > buffer.size())
        return {};
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] >= 128)
            return detail::encodeMultibyte(input, buffer);
        buffer[i] = static_cast<char>(input[i]);
    }
    return std::string_view(buffer.data(), input.size());
}
std::optional<std::string_view> utf8FromLatin1Into(std::string_view input, std::span<char> buffer);
std::string cesu8(std::u16string_view input);
std::string utf8FromLatin1(std::string_view input);
} // namespace rockjs
