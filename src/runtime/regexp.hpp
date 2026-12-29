#pragma once
#include <array>
#include <bitset>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>
namespace rockjs {
enum class RegexCaptures { Ignore, Scratch, Copy };
class RegexLimitError final : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};
struct RegexMatch {
    size_t begin, end;
    using Range = std::pair<int, int>;
    std::vector<Range> captures;
    size_t groupCount() const { return captures.size() + 1; }
    Range group(size_t n) const { return n == 0 ? Range{int(begin), int(end)} : captures[n - 1]; }
};
struct RegexScratch {
    static constexpr size_t pollInterval = 4096;
    static constexpr uint32_t nestingLimit = 384;
    static constexpr uint32_t undoLimit = 16000000;
    void *interruptOwner = nullptr;
    void (*interruptCheck)(void *) = nullptr;
    void poll() const {
        if (interruptCheck) [[unlikely]]
            interruptCheck(interruptOwner);
    }
    struct Position {
        size_t pos;
        int ip;
    };
    struct Assertion {
        size_t pos, base;
        int end;
        bool negative;
    };
    struct Choice {
        // Input positions use 31 bits and the parser limits assertion nesting.
        uint32_t position : 31;
        uint32_t assertionHigh : 1;
        uint32_t undoSize : 24;
        uint32_t assertionLow : 8;
        int instruction;

        Choice() = default;
        Choice(uint32_t point, uint32_t undo, uint32_t depth, int next)
            : position(point), assertionHigh(depth >> 8), undoSize(undo),
              assertionLow(depth & 255), instruction(next) {}
        uint32_t assertionDepth() const { return assertionLow | (assertionHigh << 8); }
    };
    static_assert(nestingLimit < 512 && undoLimit < (UINT32_C(1) << 24));
    static_assert(sizeof(Choice) == 12);
    struct RepeatRewind { uint32_t choice, minimum; };
    std::vector<Choice> alternatives;
    std::vector<RepeatRewind> rewinds;
    std::vector<Assertion> assertions;
    std::vector<uint32_t> undo;
    std::vector<int> cells;
};
class Regex {
  public:
    enum class Op : uint8_t {
        Char,
        Set,
        Any,
        Begin,
        End,
        Boundary,
        Ref,
        Save,
        Split,
        CharacterChoice,
        Jump,
        SavePosition,
        CheckProgress,
        Assert,
        EndAssert,
        Repeat,
        Clear,
        NamedRef,
        Match,
        StringSet,
        BackwardChar,
        BackwardAny,
        BackwardSet,
        CountStart,
        CountNext
    };
    enum Mode : uint8_t { IgnoreCase = 1, Multiline = 2, DotAll = 4, Backward = 8 };
    struct Inst {
        Op op;
        uint8_t modes;
        int a, b;
        Inst(Op op, int a = 0, int b = 0, uint8_t modes = 0) : op(op), modes(modes), a(a), b(b) {}
    };
    struct Range {
        char32_t first, last;
    };
    struct Set {
        std::vector<Range> ranges;
        bool invert = false;
        bool insensitive = false;
        uint32_t latin1Range = 0;
        std::bitset<256> ascii;
    };
    Regex(std::u16string pattern, std::string_view flags, bool quickJSCompatibility = false);
    Regex(std::string_view ascii, std::string_view flags, bool quickJSCompatibility = false);
    static void validate(std::u16string_view pattern, std::string_view flags, bool quickJSCompatibility = false);
    std::optional<RegexMatch> match(std::u16string_view input, size_t start, RegexScratch &,
                                    RegexCaptures = RegexCaptures::Copy) const;
    std::optional<RegexMatch> matchLatin1(std::string_view input, size_t start, RegexScratch &,
                                         RegexCaptures = RegexCaptures::Copy) const;
    std::optional<RegexMatch> search(std::u16string_view, size_t, RegexScratch &) const;
    std::optional<char16_t> singleLiteral() const {
        if (const auto *ascii = asciiLiteral())
            return ascii->size() == 1 ? std::optional<char16_t>(ascii->front()) : std::nullopt;
        auto *text = wideLiteral();
        return !groups && text && text->size() == 1 ? std::optional{text->front()} : std::nullopt;
    }
    bool matchesEmptyLiteral() const {
        if (const auto *ascii = asciiLiteral())
            return ascii->empty();
        auto *text = wideLiteral();
        return text && text->empty();
    }
    size_t captureCount() const { return groups; }
    // Valid until the next match in this scratch space. Literal groups do not need scratch cells.
    RegexMatch::Range captureIndices(const RegexMatch &match, const RegexScratch &scratch, size_t id) const {
        if (decoded) {
            auto [begin, end] = decoded->captures[id - 1];
            return {int(match.begin) + begin, int(match.begin) + end};
        }
        return {scratch.cells[2 * id], scratch.cells[2 * id + 1]};
    }
    RegexMatch::Range borrowedCapture(const RegexMatch &match, const RegexScratch &scratch, size_t id) const {
        auto [start, end] = captureIndices(match, scratch, id);
        // A compatibility lookbehind can report reversed indices. It captures
        // the empty string, never a negative length for a substring operation.
        return {start, end >= 0 && end < start ? start : end};
    }
    bool global : 1 = false, sticky : 1 = false, hasIndices : 1 = false;
    bool unicode : 1 = false, unicodeSets : 1 = false;
    struct NamedCapture {
        std::u16string name;
        std::vector<int> slots;
    };
    std::span<const NamedCapture> namedCaptures() const {
        if (automaton)
            return automaton->names;
        if (decoded)
            return decoded->names;
        return {};
    }
    bool ignoreCase() const {
        return insensitive;
    }
    bool multiLine() const {
        return multiline;
    }
    bool matchesDotAll() const {
        return dotAll;
    }
    std::u16string source() const;
    std::u16string original() const;
    bool samePattern(std::u16string_view pattern, std::string_view flags) const;
    std::optional<std::string_view> asciiSource() const;
    std::string flags() const;

  private:
    struct LiteralRepeat;
    Regex() = default;
    void parseFlags(std::string_view flags);
    bool hasPlainPattern(std::u16string_view pattern) const;
    void compilePattern(std::u16string pattern);
    void prepareLiteral();
    bool inSet(const Set &, char32_t) const;
    template <class Char, class Unit>
    std::optional<RegexMatch> matchFixedText(std::basic_string_view<Char>, std::basic_string_view<Unit>,
                                             size_t start, RegexScratch &, bool captures, bool anchored) const;
    RegexMatch literalMatch(size_t begin, size_t length, bool captures) const;
    template <class Char>
    std::optional<RegexMatch> matchLiteralRepeat(std::basic_string_view<Char>, size_t, RegexScratch &,
                                                 RegexCaptures, const LiteralRepeat &) const;
    template <bool fullUnicode, class Char>
    std::optional<RegexMatch> matchAt(std::basic_string_view<Char>, size_t, RegexScratch &,
                                      RegexCaptures, bool anchored) const;
    void prepareSearch();
    void prepareLinearLatin1();
    std::optional<RegexMatch> matchLinearLatin1(std::string_view, size_t, RegexScratch &, RegexCaptures,
                                                bool &finished) const;
    bool insensitive : 1 = false, multiline : 1 = false, dotAll : 1 = false;
    bool latin1Literal : 1 = false, sourceNeedsEscaping : 1 = false;
    bool quickJSCompatibility : 1 = false;
    int groups = 0;
    std::variant<std::u16string, std::string> rawSource;
    struct DecodedLiteral {
        std::u16string text;
        std::vector<RegexMatch::Range> captures;
        std::vector<NamedCapture> names;
    };
    std::unique_ptr<DecodedLiteral> decoded;
    const std::string *asciiLiteral() const { return std::get_if<std::string>(&rawSource); }
    const std::u16string *wideLiteral() const {
        if (automaton)
            return nullptr;
        return decoded ? &decoded->text : std::get_if<std::u16string>(&rawSource);
    }
    struct CountedRepeat {
        uint64_t minimum, maximum;
        int cell;
        bool lazy, nullable, backward;
    };
    struct Sequences {
        int singles;
        bool empty;
        std::vector<std::u32string> words;
    };
    struct LiteralRepeat {
        struct Branch {
            std::u16string text;
            std::vector<RegexMatch::Range> captures;
        };
        std::array<Branch, 2> branches;
        Branch suffix;
        size_t distinguishingUnit = 0;
        bool acceptsEmpty = false;
    };
    struct Automaton {
        std::bitset<256> firstByte;
        int guards = 0;
        bool filterFirst : 1 = false, hasBackreferences : 1 = false, linearLatin1 : 1 = false;
        uint8_t linearPrefixRepeat = UINT8_MAX;
        std::array<uint8_t, 2> requiredPair{};
        std::unique_ptr<LiteralRepeat> literalRepeat;
        std::vector<CountedRepeat> countedRepeats;
        std::vector<Set> sets;
        std::vector<Sequences> stringSets;
        std::vector<Inst> code;
        std::vector<NamedCapture> names;
    };
    std::unique_ptr<Automaton> automaton;
    friend class RegexCompiler;
};
} // namespace rockjs
