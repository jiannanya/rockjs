#include "runtime/regexp.hpp"
#include "frontend/unicode_identifier.hpp"
#include "platform/narrow_text.hpp"
#include "runtime/regexp_case_table.hpp"
#include "runtime/regexp_properties.hpp"
#include "runtime/regexp_set.hpp"
#include "runtime/regexp_unicode.hpp"
#include <algorithm>
#include <type_traits>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>
namespace rockjs {
namespace {
using Op = Regex::Op;
constexpr auto unboundedRepeat = std::numeric_limits<uint64_t>::max();
constexpr size_t matchStepLimit = 10000000;

class RegexUndoJournal {
    static constexpr unsigned valueBits = 27;
    static constexpr uint32_t valueMask = (UINT32_C(1) << valueBits) - 1;
    static constexpr size_t compactSlots = size_t(1) << (32 - valueBits);
    static_assert(matchStepLimit < valueMask);

    std::vector<uint32_t> &words;
    const bool wide;

  public:
    RegexUndoJournal(std::vector<uint32_t> &storage, size_t slots, size_t inputLength)
        : words(storage), wide(slots > compactSlots || inputLength >= valueMask) {}
    size_t size() const { return words.size() >> static_cast<unsigned>(wide); }
    void clear() { words.clear(); }
    void save(int slot, int value) {
        if (size() >= RegexScratch::undoLimit) [[unlikely]]
            throw RegexLimitError("regexp backtracking limit");
        // Zero represents an unset capture. The matcher bounds counters by its step budget.
        const uint32_t encoded = uint32_t(value) + 1;
        if (wide) [[unlikely]] {
            words.push_back(encoded);
            words.push_back(uint32_t(slot));
        } else {
            words.push_back((uint32_t(slot) << valueBits) | encoded);
        }
    }
    void restore(std::vector<int> &cells, size_t size) {
        const size_t end = size << static_cast<unsigned>(wide);
        if (wide) [[unlikely]] {
            for (size_t i = words.size(); i > end; i -= 2)
                cells[words[i - 1]] = int(int64_t(words[i - 2]) - 1);
        } else {
            for (size_t i = words.size(); i > end; --i) {
                const uint32_t record = words[i - 1];
                cells[record >> valueBits] = int(record & valueMask) - 1;
            }
        }
        words.resize(end);
    }
};

class RepeatedSet {
    const Regex::Set &set;
    char32_t first = 1, last = 0;

  public:
    explicit RepeatedSet(const Regex::Set &s) : set(s) {}
    bool operator()(char32_t point) {
        if (point < set.ascii.size())
            return set.ascii[point];
        if (first <= point && point <= last)
            return true;
        const auto &ranges = set.ranges;
        auto next = std::lower_bound(ranges.begin(), ranges.end(), point,
                                     [](auto range, char32_t key) { return range.last < key; });
        bool covered = next != ranges.end() && next->first <= point;
        if (covered == set.invert)
            return false;
        if (covered) {
            first = next->first;
            last = next->last;
        } else {
            first = next == ranges.begin() ? 0 : (next - 1)->last + 1;
            last = next == ranges.end() ? 0x10ffff : next->first - 1;
        }
        return true;
    }
};
struct Atom {
    Op op = Op::Match;
    int arg = 0;
    uint64_t low = 1, high = 1;
    int assertion = 0, firstCapture = 0, lastCapture = -1;
    uint8_t modes = 0;
    bool lazy = false, group = false, sequence = false, choice = false, lookbehind = false;
    std::vector<std::unique_ptr<Atom>> children;
};
using Part = std::unique_ptr<Atom>;
bool word(char32_t c) {
    return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || (c >= u'0' && c <= u'9') || c == u'_';
}
bool lineBreak(char32_t c) {
    return c == 10 || c == 13 || c == 0x2028 || c == 0x2029;
}
char16_t fold(char16_t c) {
    return c >= u'A' && c <= u'Z' ? c + 32 : c;
}
// Non-Unicode RegExp matching compares single UTF-16 units after default uppercase
// conversion. Multi-unit expansions and non-ASCII to ASCII mappings are excluded.
template<class Predicate>
bool anyCasePeer(char16_t c, Predicate accepts) {
    if (c < 128) {
        auto lower = fold(c);
        return lower >= u'a' && lower <= u'z' && accepts(c == lower ? char16_t(c - 32) : lower);
    }
    auto peer = c;
    do {
        auto it = std::lower_bound(std::begin(legacyCaseLinks), std::end(legacyCaseLinks), peer,
                                   [](auto link, char16_t key) { return link.member < key; });
        if (it == std::end(legacyCaseLinks) || it->member != peer)
            break;
        peer = it->next;
        if (accepts(peer))
            return true;
    } while (peer != c);
    return false;
}
bool sameChar(char16_t a, char16_t b, uint8_t modes) {
    if (a == b)
        return true;
    if (!(modes & Regex::IgnoreCase))
        return false;
    if (a < 128 || b < 128)
        return fold(a) == fold(b);
    return anyCasePeer(a, [b](char16_t candidate) { return candidate == b; });
}
} // namespace
class RegexCompiler {
    static constexpr int maxDepth = RegexScratch::nestingLimit;
    Regex &r;
    Regex::Automaton &program;
    std::u16string_view s;
    size_t pos = 0;
    int depth = 0;
    uint8_t modes;
    bool backwardStrings = false;
    bool hasNamed = false;
    size_t captureCount = 0;
    int nextChoice = 0;
    using ChoicePath = std::vector<std::pair<int, int>>;
    ChoicePath path;
    std::vector<std::vector<ChoicePath>> declarations;
    [[noreturn]] void fail(const char *reason) {
        throw std::invalid_argument(reason);
    }
    char16_t peek() const {
        return pos < s.size() ? s[pos] : 0;
    }
    bool take(char16_t ch) {
        if (pos < s.size() && s[pos] == ch) {
            ++pos;
            return true;
        }
        return false;
    }
    int emit(Op op, int a = 0, int b = 0, uint8_t flags = 0) {
        if (program.code.size() > 100000)
            fail("regular expression too large");
        program.code.emplace_back(op, a, b, flags);
        return int(program.code.size() - 1);
    }
    struct DecimalCount {
        uint64_t value;
        std::u16string_view significantDigits;
    };
    std::optional<DecimalCount> decimalCount() {
        auto start = pos;
        uint64_t value = 0;
        while (peek() >= u'0' && peek() <= u'9') {
            uint64_t digit = s[pos++] - u'0';
            value = value > (unboundedRepeat - digit) / 10 ? unboundedRepeat : value * 10 + digit;
        }
        if (start == pos)
            return {};
        while (start < pos && s[start] == u'0')
            ++start;
        return DecimalCount{value, s.substr(start, pos - start)};
    }
    struct RepeatBounds {
        uint64_t minimum, maximum;
    };
    std::optional<RepeatBounds> bracedQuantifier() {
        auto start = pos;
        ++pos;
        auto minimum = decimalCount();
        auto maximum = take(',') ? decimalCount() : minimum;
        if (!minimum || !take('}')) {
            pos = start;
            return {};
        }
        if (maximum) {
            auto a = minimum->significantDigits;
            auto b = maximum->significantDigits;
            if (a.size() > b.size() || (a.size() == b.size() && a > b))
                fail("invalid quantifier range");
        }
        return RepeatBounds{minimum->value, maximum ? maximum->value : unboundedRepeat};
    }
    Regex::Set escape(char16_t c) {
        Regex::Set set;
        auto range = [&](char16_t a, char16_t b) { set.ranges.push_back({a, b}); };
        switch (fold(c)) {
        case u'd':
            range(u'0', u'9');
            break;
        case u'w':
            range(u'0', u'9');
            range(u'a', u'z');
            range(u'A', u'Z');
            range(u'_', u'_');
            break;
        case u's':
            range(9, 13);
            range(32, 32);
            range(160, 160);
            range(0x1680, 0x1680);
            range(0x2000, 0x200a);
            range(0x2028, 0x2029);
            range(0x202f, 0x202f);
            range(0x205f, 0x205f);
            range(0x3000, 0x3000);
            range(0xfeff, 0xfeff);
            break;
        default:
            return set;
        }
        if (fold(c) == 'w' && r.unicode && (modes & Regex::IgnoreCase)) {
            // These are the two non-ASCII code points whose simple fold is an ASCII word character.
            range(0x017f, 0x017f);
            range(0x212a, 0x212a);
        }
        set.invert = c != fold(c);
        return set;
    }
    int hexDigit() const {
        auto c = peek();
        if (c >= '0' && c <= '9')
            return c - '0';
        auto lower = fold(c);
        return lower >= 'a' && lower <= 'f' ? lower - 'a' + 10 : -1;
    }
    std::optional<char32_t> readHex(unsigned width) {
        auto saved = pos;
        char32_t value = 0;
        while (width--) {
            int d = hexDigit();
            if (d < 0) {
                pos = saved;
                return std::nullopt;
            }
            ++pos;
            value = value * 16 + d;
        }
        return value;
    }
    char32_t hexValue(unsigned width) {
        if (auto value = readHex(width))
            return *value;
        fail("invalid hexadecimal escape");
    }
    char32_t escapedPoint() {
        if (take('{')) {
            if (hexDigit() < 0)
                fail("empty Unicode escape");
            char32_t value = 0;
            while (hexDigit() >= 0) {
                value = value * 16 + hexDigit();
                if (value > 0x10ffff)
                    fail("invalid Unicode code point");
                ++pos;
            }
            if (!take('}'))
                fail("unterminated Unicode escape");
            return value;
        }
        auto point = hexValue(4);
        if (leadSurrogate(point) && s.substr(pos, 2) == u"\\u" && pos + 2 < s.size() &&
            s[pos + 2] != '{') {
            auto saved = pos;
            pos += 2;
            auto low = hexValue(4);
            if (trailSurrogate(low))
                return combineSurrogates(point, low);
            pos = saved;
        }
        return point;
    }
    char32_t rawPoint(char16_t first, bool unicode) {
        return unicode && leadSurrogate(first) && trailSurrogate(peek())
                   ? combineSurrogates(first, s[pos++])
                   : first;
    }
    std::u16string groupName() {
        std::u16string name;
        while (pos < s.size() && peek() != '>') {
            auto unit = s[pos++];
            char32_t c;
            if (unit == '\\') {
                if (!take('u'))
                    fail("invalid group name escape");
                c = escapedPoint();
            } else {
                c = rawPoint(unit, true);
            }
            if (!(c == '$' || c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (!name.empty() && c >= '0' && c <= '9') || containsCodepoint(identifierStarts, c) ||
                  (!name.empty() &&
                   (c == 0x200c || c == 0x200d || containsCodepoint(identifierExtensions, c)))))
                fail("invalid group name");
            if (c > 0xffff) {
                name += char16_t(0xd800 + ((c - 0x10000) >> 10));
                name += char16_t(0xdc00 + ((c - 0x10000) & 1023));
            } else
                name += char16_t(c);
        }
        if (name.empty() || !take('>'))
            fail("invalid capture group name");
        return name;
    }
    int nameId(std::u16string name) {
        auto it = std::find_if(program.names.begin(), program.names.end(), [&](auto &g) { return g.name == name; });
        if (it != program.names.end())
            return int(it - program.names.begin());
        program.names.push_back({std::move(name), {}});
        declarations.emplace_back();
        return int(program.names.size() - 1);
    }
    void declareName(int id, int slot) {
        for (const auto &previous : declarations[id]) {
            bool exclusive = false;
            for (size_t i = 0; i < std::min(path.size(), previous.size()); ++i) {
                if (path[i].first != previous[i].first)
                    break;
                if (path[i].second != previous[i].second) {
                    exclusive = true;
                    break;
                }
            }
            if (!exclusive)
                fail("duplicate capture group name");
        }
        declarations[id].push_back(path);
        program.names[id].slots.push_back(slot);
    }
    char32_t legacyOctal(char16_t first) {
        char32_t value = first - u'0';
        for (int remaining = first <= u'3' ? 2 : 1; remaining > 0; --remaining) {
            auto next = peek();
            if (next < u'0' || next > u'7')
                break;
            value = value * 8 + next - u'0';
            ++pos;
        }
        return value;
    }
    int backReference(char16_t first) {
        size_t end = pos, value = first - u'0';
        while (value <= captureCount && end < s.size() && s[end] >= u'0' && s[end] <= u'9')
            value = value * 10 + s[end++] - u'0';
        if (value > captureCount)
            return 0;
        pos = end;
        return int(value);
    }
    char32_t literal(char16_t c, bool inClass = false) {
        if (c == 'x')
            return r.unicode ? hexValue(2) : readHex(2).value_or(c);
        if (c == 'u')
            return r.unicode ? escapedPoint() : readHex(4).value_or(c);
        if (c == 'c') {
            const auto next = peek();
            if ((fold(next) >= 'a' && fold(next) <= 'z') ||
                (!r.unicode && inClass && ((next >= '0' && next <= '9') || next == '_')))
                return s[pos++] % 32;
            if (!r.unicode) {
                // The backslash forms its own atom. The following c retains its syntax.
                --pos;
                return '\\';
            }
        }
        if (r.unicode) {
            constexpr std::u16string_view valid = u"^$\\.*+?()[]{}|/fnrtv";
            if (c == '0' && peek() >= '0' && peek() <= '9')
                fail("invalid decimal escape");
            if (c != '0' && valid.find(c) == valid.npos && !(inClass && (c == '-' || c == 'b')))
                fail("invalid Unicode pattern escape");
        } else if (c >= u'0' && c <= u'7')
            return legacyOctal(c);
        switch (c) {
        case u'n':
            return 10;
        case u'r':
            return 13;
        case u't':
            return 9;
        case u'f':
            return 12;
        case u'v':
            return 11;
        case u'b':
            return 8;
        case u'0':
            return 0;
        default:
            return c;
        }
    }
    std::u16string_view propertySpecifier() {
        if (!take('{'))
            fail("Unicode property name expected");
        auto end = s.find(u'}', pos);
        if (end == s.npos)
            fail("unterminated Unicode property");
        auto specifier = s.substr(pos, end - pos);
        pos = end + 1;
        return specifier;
    }
    std::optional<Regex::Set> characterClassEscape(char16_t c) {
        if (r.unicode && (c == 'p' || c == 'P')) {
            auto ranges = unicodeProperty(propertySpecifier());
            if (!ranges)
                fail("unknown Unicode property");
            Regex::Set property;
            property.ranges = std::move(*ranges);
            if (c == 'P') {
                // In Unicode mode the complement is formed before case folding.
                Regex::Set inverted;
                property.invert = true;
                appendSet(inverted, std::move(property));
                return inverted;
            }
            return property;
        }
        auto set = escape(c);
        if (set.ranges.empty())
            return {};
        return set;
    }
    struct ClassItem {
        Regex::Set set;
        std::optional<char32_t> point;
    };
    ClassItem item() {
        if (pos == s.size())
            fail("unterminated character class");
        char16_t c = s[pos++];
        if (c == u'\\') {
            if (pos == s.size())
                fail("unterminated escape");
            c = s[pos++];
            if (auto set = characterClassEscape(c))
                return {std::move(*set), {}};
            auto point = literal(c, true);
            return {{{{point, point}}, false, false, {}}, point};
        }
        auto point = rawPoint(c, r.unicode);
        return {{{{point, point}}, false, false, {}}, point};
    }
    void appendSet(Regex::Set &dest, Regex::Set src) {
        if (!src.invert) {
            dest.ranges.insert(dest.ranges.end(), src.ranges.begin(), src.ranges.end());
            return;
        }
        std::sort(src.ranges.begin(), src.ranges.end(),
                  [](auto a, auto b) { return a.first < b.first; });
        char32_t from = 0;
        for (auto [first, last] : src.ranges) {
            if (from < first)
                dest.ranges.push_back({from, first - 1});
            from = std::max(from, char32_t(last + 1));
        }
        const char32_t max = r.unicode ? 0x10ffffu : 0xffffu;
        if (from <= max)
            dest.ranges.push_back({from, max});
    }
    std::optional<UnicodeClassSet> unicodeSetEscape(char16_t c) {
        UnicodeClassSet result;
        bool complement = false;
        if (c == 'p' || c == 'P') {
            auto specifier = propertySpecifier();
            auto points = unicodeProperty(specifier);
            if (points) {
                result.points = std::move(*points);
            } else {
                auto strings = unicodeStringProperty(specifier);
                if (!strings || c == 'P')
                    fail("invalid Unicode property escape");
                result.points = std::move(strings->ranges);
                result.strings = std::move(strings->sequences);
                result.mayContainStrings = true;
            }
            complement = c == 'P';
        } else {
            auto set = escape(c);
            if (set.ranges.empty())
                return {};
            complement = set.invert;
            result.points = std::move(set.ranges);
        }
        if (modes & Regex::IgnoreCase) {
            foldRanges(result.points);
            for (auto &word : result.strings)
                for (auto &point : word)
                    point = simpleCaseFold(point);
        }
        result.normalize();
        if (complement)
            result.complement();
        return result;
    }
    char32_t vClassCharacter(bool escaped = false) {
        if (pos == s.size())
            fail("unterminated Unicode set");
        constexpr std::u16string_view syntax = u"()[]{}/-\\|";
        constexpr std::u16string_view punctuation = u"&-!#%,:;<=>@`~";
        constexpr std::u16string_view doubled = u"&!#$%*+,.:;<=>?@^`~";
        char16_t c = s[pos++];
        if (escaped || c == '\\') {
            if (!escaped) {
                if (pos == s.size())
                    fail("unterminated Unicode set escape");
                c = s[pos++];
            }
            if (r.quickJSCompatibility) {
                // A class operand can escape a dash. A string alternative
                // inside the class follows the narrower pattern escape rules.
                if (!escaped && c == '-')
                    fail("invalid Unicode set escape");
                return literal(c, true);
            }
            return punctuation.find(c) != punctuation.npos ? c : literal(c, true);
        }
        if (syntax.find(c) != syntax.npos || (c == peek() && doubled.find(c) != doubled.npos))
            fail("invalid Unicode set character");
        return rawPoint(c, true);
    }
    UnicodeClassSet vClassStrings() {
        if (!take('{'))
            fail("Unicode set string must start with a brace");
        UnicodeClassSet result;
        do {
            std::u32string word;
            while (pos < s.size() && peek() != '|' && peek() != '}') {
                auto point = vClassCharacter();
                word.push_back(modes & Regex::IgnoreCase ? simpleCaseFold(point) : point);
            }
            result.add(std::move(word));
        } while (take('|'));
        if (!take('}'))
            fail("unterminated Unicode set string");
        result.normalize();
        return result;
    }
    struct UnicodeOperand {
        UnicodeClassSet set;
        std::optional<char32_t> point;
    };
    UnicodeOperand vOperand() {
        if (take('['))
            return {vClass(), {}};
        char32_t point;
        if (take('\\')) {
            if (take('q'))
                return {vClassStrings(), {}};
            constexpr std::u16string_view escapes = u"dDsSwWpP";
            if (escapes.find(peek()) != escapes.npos) {
                auto set = unicodeSetEscape(s[pos++]);
                return {std::move(*set), {}};
            }
            point = vClassCharacter(true);
        } else {
            point = vClassCharacter();
        }
        auto canonical = modes & Regex::IgnoreCase ? simpleCaseFold(point) : point;
        return {{{{canonical, canonical}}, {}, false}, point};
    }
    char16_t vOperation() const {
        auto pair = s.substr(pos, 2);
        return pair == u"&&" ? '&' : pair == u"--" ? '-' : 0;
    }
    UnicodeClassSet vUnionItem(UnicodeOperand operand) {
        if (!take('-'))
            return std::move(operand.set);
        auto last = vClassCharacter();
        if (!operand.point || *operand.point > last)
            fail("invalid Unicode set range");
        UnicodeClassSet range;
        range.points.push_back({*operand.point, last});
        if (modes & Regex::IgnoreCase)
            foldRanges(range.points);
        return range;
    }
    UnicodeClassSet vClass() {
        if (++depth > maxDepth)
            fail("regexp nesting limit");
        bool complement = take('^');
        UnicodeClassSet result;
        if (!take(']')) {
            auto first = vOperand();
            if (auto operation = vOperation()) {
                result = std::move(first.set);
                do {
                    pos += 2;
                    if (operation == '&' && peek() == '&')
                        fail("invalid Unicode set intersection");
                    auto other = vOperand();
                    if (operation == '&')
                        result.intersect(other.set);
                    else
                        result.subtract(other.set);
                } while (vOperation() == operation);
                if (!take(']'))
                    fail("invalid Unicode set operator combination");
            } else {
                result = vUnionItem(std::move(first));
                while (!take(']'))
                    result.include(vUnionItem(vOperand()));
                result.normalize();
            }
        }
        if (complement) {
            if (result.mayContainStrings)
                fail("a complemented Unicode set cannot contain strings");
            result.complement();
        }
        --depth;
        return result;
    }
    void installUnicodeSet(Atom &node, UnicodeClassSet set) {
        auto singles = int(program.sets.size());
        Regex::Set characters;
        characters.ranges = std::move(set.points);
        characters.insensitive = modes & Regex::IgnoreCase;
        program.sets.push_back(std::move(characters));
        if (set.strings.empty()) {
            node.op = Op::Set;
            node.arg = singles;
            return;
        }
        bool empty = set.strings.front().empty();
        if (empty)
            set.strings.erase(set.strings.begin());
        if (backwardStrings && !r.quickJSCompatibility) {
            for (auto &word : set.strings)
                std::reverse(word.begin(), word.end());
            std::sort(set.strings.begin(), set.strings.end());
        }
        node.op = Op::StringSet;
        node.arg = int(program.stringSets.size());
        program.stringSets.push_back({singles, empty, std::move(set.strings)});
    }
    uint8_t modifiers() {
        uint8_t added = 0, removed = 0;
        bool removing = false;
        while (!take(':')) {
            if (!removing && take('-')) {
                removing = true;
                continue;
            }
            uint8_t bit;
            if (take('i')) bit = Regex::IgnoreCase;
            else if (take('m')) bit = Regex::Multiline;
            else if (take('s')) bit = Regex::DotAll;
            else fail("invalid regexp modifier");
            if ((added | removed) & bit)
                fail("duplicate regexp modifier");
            (removing ? removed : added) |= bit;
        }
        if (!(added | removed))
            fail("empty regexp modifier list");
        return (modes | added) & ~removed;
    }
    Part atom() {
        auto node = std::make_unique<Atom>();
        node->modes = modes;
        if (pos == s.size())
            fail("expected atom");
        char16_t c = s[pos++];
        if (c == '(') {
            if (++depth > maxDepth)
                fail("regexp nesting limit");
            bool capture = true;
            int named = -1;
            if (take('?')) {
                if (take('<')) {
                    if (peek() == '=' || peek() == '!') {
                        node->assertion = s[pos++] == '=' ? 1 : -1;
                        node->lookbehind = true;
                        capture = false;
                    } else {
                        named = nameId(groupName());
                    }
                } else {
                    capture = false;
                    if (take('='))
                        node->assertion = 1;
                    else if (take('!'))
                        node->assertion = -1;
                    else if (!take(':'))
                        modes = modifiers();
                }
            }
            node->group = true;
            node->firstCapture = r.groups + 1;
            node->arg = capture ? ++r.groups : 0;
            if (named >= 0)
                declareName(named, node->arg);
            const bool outerBackward = backwardStrings;
            if (node->assertion)
                backwardStrings = node->lookbehind;
            node->children.push_back(disjunction());
            backwardStrings = outerBackward;
            node->lastCapture = r.groups;
            if (!take(')'))
                fail(r.quickJSCompatibility ? "expecting ')'" : "unclosed group");
            modes = node->modes;
            --depth;
        } else if (c == '[' && r.unicodeSets) {
            installUnicodeSet(*node, vClass());
        } else if (c == '[') {
            Regex::Set set;
            set.invert = take('^');
            while (!take(']')) {
                auto first = item();
                if (peek() == '-' && pos + 1 < s.size() && s[pos + 1] != ']') {
                    ++pos;
                    auto last = item();
                    if (!first.point || !last.point) {
                        if (r.unicode)
                            fail("character class escape in Unicode range");
                        appendSet(set, std::move(first.set));
                        set.ranges.push_back({u'-', u'-'});
                        appendSet(set, std::move(last.set));
                    } else {
                        if (*first.point > *last.point)
                            fail(r.quickJSCompatibility ? "invalid class range" : "invalid range");
                        set.ranges.push_back({*first.point, *last.point});
                    }
                } else
                    appendSet(set, std::move(first.set));
            }
            node->op = Op::Set;
            node->arg = int(program.sets.size());
            set.insensitive = modes & Regex::IgnoreCase;
            program.sets.push_back(std::move(set));
        } else if (c == '\\') {
            if (pos == s.size())
                fail("unterminated escape");
            c = s[pos++];
            if (c == 'b' || c == 'B') {
                node->op = Op::Boundary;
                node->arg = c == 'B';
            } else if (c == 'k' && (hasNamed || r.unicode)) {
                if (!take('<'))
                    fail("invalid named backreference");
                program.hasBackreferences = true;
                node->op = Op::NamedRef;
                node->arg = nameId(groupName());
            } else if (c >= '1' && c <= '9') {
                if (int ref = backReference(c)) {
                    program.hasBackreferences = true;
                    node->op = Op::Ref;
                    node->arg = ref;
                } else {
                    if (r.unicode)
                        fail("invalid decimal escape");
                    node->op = Op::Char;
                    node->arg = literal(c);
                }
            } else if (auto vSet = r.unicodeSets ? unicodeSetEscape(c) : std::nullopt) {
                installUnicodeSet(*node, std::move(*vSet));
            } else if (auto set = !r.unicodeSets ? characterClassEscape(c) : std::nullopt) {
                node->op = Op::Set;
                node->arg = int(program.sets.size());
                set->insensitive = modes & Regex::IgnoreCase;
                program.sets.push_back(std::move(*set));
            } else {
                node->op = Op::Char;
                node->arg = literal(c);
            }
        } else if (c == '.')
            node->op = Op::Any;
        else if (c == '^')
            node->op = Op::Begin;
        else if (c == '$')
            node->op = Op::End;
        else {
            if (c == '*' || c == '+' || c == '?')
                fail("unexpected quantifier");
            if (r.quickJSCompatibility && r.unicodeSets) {
                constexpr std::u16string_view doubled = u"&!#%,:;<=>@`~";
                if (c == '/' || c == '-' || (c == peek() && doubled.find(c) != doubled.npos))
                    fail("invalid Unicode set character");
            }
            if (!r.unicode && c == '{') {
                --pos;
                if (bracedQuantifier())
                    fail("unexpected quantifier");
                ++pos;
            }
            node->op = Op::Char;
            node->arg = rawPoint(c, r.unicode);
            if (r.unicode && (c == '{' || c == '}' || c == ']'))
                fail("unexpected regexp delimiter");
        }
        if (take('*')) {
            node->low = 0;
            node->high = unboundedRepeat;
        } else if (take('+'))
            node->high = unboundedRepeat;
        else if (take('?'))
            node->low = 0;
        else if (peek() == '{') {
            auto bounds = bracedQuantifier();
            if (!bounds) {
                if (r.unicode)
                    fail("invalid quantifier");
                return node;
            }
            node->low = bounds->minimum;
            node->high = bounds->maximum;
        } else
            return node;
        if (node->op == Op::Begin || node->op == Op::End || node->op == Op::Boundary ||
            (node->assertion && (r.unicode || node->lookbehind)))
            fail("invalid quantified assertion");
        node->lazy = take('?');
        return node;
    }
    Part disjunction() {
        auto choice = std::make_unique<Atom>();
        choice->choice = true;
        path.emplace_back(nextChoice++, 0);
        do {
            ++path.back().second;
            auto seq = std::make_unique<Atom>();
            seq->sequence = true;
            while (pos < s.size() && peek() != ')' && peek() != '|')
                seq->children.push_back(atom());
            choice->children.push_back(std::move(seq));
        } while (take('|'));
        path.pop_back();
        return choice;
    }
    std::optional<int> mergeCharacterAlternatives(const Atom &choice) {
        if (choice.children.size() < 2)
            return {};
        auto isCharacter = [&](const auto &alternative) {
            if (alternative->children.size() != 1)
                return false;
            const auto &part = *alternative->children.front();
            if (part.low != 1 || part.high != 1 || part.group || part.assertion ||
                (part.modes & Regex::IgnoreCase))
                return false;
            if (part.op == Op::Char)
                return true;
            if (part.op != Op::Set)
                return false;
            const auto &set = program.sets[part.arg];
            return !set.invert && !set.insensitive;
        };
        if (!std::all_of(choice.children.begin(), choice.children.end(), isCharacter))
            return {};
        // Every alternative consumes the same code point width and has no
        // capture effects. A union needs no fallback choice for this position.
        Regex::Set combined;
        for (const auto &alternative : choice.children) {
            const auto &part = *alternative->children.front();
            if (part.op == Op::Char) {
                auto point = char32_t(part.arg);
                combined.ranges.push_back({point, point});
            } else {
                const auto &source = program.sets[part.arg].ranges;
                combined.ranges.insert(combined.ranges.end(), source.begin(), source.end());
            }
        }
        const auto index = int(program.sets.size());
        program.sets.push_back(std::move(combined));
        return index;
    }
    static bool requiredCharacter(const Atom &part) {
        return part.op == Op::Char && !part.group && !part.assertion && !part.sequence && !part.choice &&
               part.low == 1 && part.high == 1 && !(part.modes & Regex::IgnoreCase);
    }
    void findRequiredPair(const Atom &root) {
        // Only direct, unconditional characters in a single alternative
        // are guaranteed to occur adjacently in every successful match.
        if (root.children.size() != 1)
            return;
        size_t run = 0, longest = 1;
        uint8_t previous = 0;
        for (const auto &part : root.children.front()->children) {
            if (!requiredCharacter(*part) || unsigned(part->arg) > 255) {
                run = 0;
                continue;
            }
            const auto byte = uint8_t(part->arg);
            if (++run > longest && previous) {
                program.requiredPair = {previous, byte};
                longest = run;
            }
            previous = byte;
        }
    }
    bool compileCharacterChoice(const Atom &choice) {
        if (choice.children.size() != 2)
            return false;
        const auto &left = choice.children[0]->children;
        const auto &right = choice.children[1]->children;
        size_t prefix = 0;
        while (prefix < left.size() && prefix < right.size() &&
               requiredCharacter(*left[prefix]) && requiredCharacter(*right[prefix])) {
            if (left[prefix]->arg != right[prefix]->arg)
                break;
            ++prefix;
        }
        if (prefix >= left.size() || prefix >= right.size() ||
            !requiredCharacter(*left[prefix]) || !requiredCharacter(*right[prefix]))
            return false;
        // The first differing mandatory character determines the only possible branch.
        for (size_t i = 0; i < prefix; ++i)
            compile(*left[i], false);
        const int branch = emit(Op::CharacterChoice);
        program.code[branch].a = int(program.code.size());
        for (size_t i = prefix; i < left.size(); ++i)
            compile(*left[i], false);
        const int skip = emit(Op::Jump);
        program.code[branch].b = int(program.code.size());
        for (size_t i = prefix; i < right.size(); ++i)
            compile(*right[i], false);
        program.code[skip].a = int(program.code.size());
        return true;
    }
    bool appendLiteralBranch(const Atom &part, Regex::LiteralRepeat::Branch &branch) const {
        if (part.low != 1 || part.high != 1 || part.assertion)
            return false;
        if (part.sequence)
            return std::all_of(part.children.begin(), part.children.end(),
                               [&](const auto &child) { return appendLiteralBranch(*child, branch); });
        if (part.choice)
            return part.children.size() == 1 && appendLiteralBranch(*part.children.front(), branch);
        if (part.group) {
            const int begin = int(branch.text.size());
            if (!appendLiteralBranch(*part.children.front(), branch))
                return false;
            if (part.arg)
                branch.captures[part.arg - 1] = {begin, int(branch.text.size())};
            return true;
        }
        if (part.op != Op::Char || (part.modes & Regex::IgnoreCase))
            return false;
        const auto point = char32_t(part.arg);
        if (r.unicode && point >= 0xd800 && point <= 0xdfff)
            return false;
        if (point <= 0xffff) {
            branch.text.push_back(char16_t(point));
        } else {
            branch.text.push_back(char16_t(0xd800 + ((point - 0x10000) >> 10)));
            branch.text.push_back(char16_t(0xdc00 + ((point - 0x10000) & 0x3ff)));
        }
        return true;
    }
    std::unique_ptr<Regex::LiteralRepeat> literalRepeat(const Atom &root) const {
        if (root.children.size() != 1)
            return {};
        const auto &parts = root.children.front()->children;
        if (parts.size() < 3 || parts.front()->op != Op::Begin || parts.back()->op != Op::End ||
            ((parts.front()->modes | parts.back()->modes) & Regex::Multiline))
            return {};
        const auto &group = *parts[1];
        if (!group.group || group.assertion || group.low > 1 || group.high != unboundedRepeat)
            return {};
        const auto &choices = group.children.front()->children;
        if (choices.size() != 2)
            return {};
        auto plan = std::make_unique<Regex::LiteralRepeat>();
        for (size_t i = 0; i < choices.size(); ++i) {
            auto &branch = plan->branches[i];
            branch.captures.resize(r.groups, {-1, -1});
            if (!appendLiteralBranch(*choices[i], branch))
                return {};
            if (group.arg)
                branch.captures[group.arg - 1] = {0, int(branch.text.size())};
        }
        const auto &left = plan->branches[0].text;
        const auto &right = plan->branches[1].text;
        if (left.empty() || right.empty())
            return {};
        if (left.size() == 1 && std::ranges::all_of(right, [&](char16_t unit) { return unit == left.front(); })) {
            // Each longer branch consumes copies of the first branch. A literal
            // suffix fixes the end of the repetition, so the first branch suffices.
            plan->branches[1] = {};
        } else {
            if (left.size() != right.size() || left == right)
                return {};
            // Equal-width, distinct branches determine every split.
            plan->distinguishingUnit =
                size_t(std::mismatch(left.begin(), left.end(), right.begin()).first - left.begin());
        }
        if (parts.size() > 3) {
            plan->suffix.captures.resize(r.groups, {-1, -1});
            std::vector<std::pair<size_t, std::u16string>> lookaheads;
            for (size_t i = 2; i + 1 < parts.size(); ++i) {
                const auto &part = *parts[i];
                if (part.assertion == 1 && !part.lookbehind && part.low == 1 && part.high == 1 &&
                    part.firstCapture > part.lastCapture) {
                    Regex::LiteralRepeat::Branch assertion;
                    if (!appendLiteralBranch(*part.children.front(), assertion))
                        return {};
                    lookaheads.emplace_back(plan->suffix.text.size(), std::move(assertion.text));
                } else if (!appendLiteralBranch(part, plan->suffix)) {
                    return {};
                }
            }
            // Matching the literal suffix also satisfies an identical lookahead at its position.
            for (const auto &[offset, required] : lookaheads)
                if (!std::u16string_view(plan->suffix.text).substr(offset).starts_with(required))
                    return {};
        }
        plan->acceptsEmpty = group.low == 0;
        return plan;
    }
    bool compileSharedPrefix(const Atom &choice) {
        if (choice.children.size() != 2)
            return false;
        const auto &left = choice.children[0]->children;
        const auto &right = choice.children[1]->children;
        if (left.empty() || right.empty() || (left.size() == 1 && right.size() == 1))
            return false;
        auto singleCharacter = [](const Atom &atom) {
            return atom.op == Op::Char && atom.low == 1 && atom.high == 1 &&
                   !atom.group && !atom.assertion && !atom.choice && !atom.sequence;
        };
        const auto &first = *left.front(), &second = *right.front();
        if (!singleCharacter(first) || !singleCharacter(second) ||
            first.arg != second.arg || first.modes != second.modes)
            return false;

        emit(Op::Char, first.arg, 0, first.modes);
        const int split = emit(Op::Split);
        const int leftStart = int(program.code.size());
        for (size_t i = 1; i < left.size(); ++i)
            compile(*left[i]);
        int skipRight = -1;
        if (left.size() > 1 && right.size() > 1)
            skipRight = emit(Op::Jump);
        const int rightStart = int(program.code.size());
        for (size_t i = 1; i < right.size(); ++i)
            compile(*right[i]);
        const int end = int(program.code.size());
        program.code[split].a = left.size() == 1 ? end : leftStart;
        program.code[split].b = rightStart;
        if (skipRight >= 0)
            program.code[skipRight].a = end;
        return true;
    }
    void unit(const Atom &a, bool reverse) {
        const bool overwritesCapture = a.group && a.arg == a.firstCapture && a.arg == a.lastCapture &&
                                       !program.hasBackreferences;
        if (!overwritesCapture && a.lastCapture >= a.firstCapture && a.high != 1)
            emit(Op::Clear, 2 * a.firstCapture, 2 * a.lastCapture + 1);
        if (a.assertion) {
            int start = emit(Op::Assert, 0, a.assertion);
            compile(*a.children[0], a.lookbehind);
            emit(Op::EndAssert);
            program.code[start].a = int(program.code.size());
        } else if (a.group) {
            if (a.arg)
                emit(Op::Save, 2 * a.arg + reverse);
            compile(*a.children[0], reverse);
            if (a.arg)
                emit(Op::Save, 2 * a.arg + !reverse);
        } else if (a.sequence) {
            if (reverse) {
                for (auto at = a.children.rbegin(); at != a.children.rend(); ++at)
                    compile(**at, true);
            } else {
                for (auto &child : a.children)
                    compile(*child, false);
            }
        } else if (a.choice) {
            if (auto merged = mergeCharacterAlternatives(a)) {
                emit(reverse ? Op::BackwardSet : Op::Set, *merged);
                return;
            }
            if (!reverse && (compileSharedPrefix(a) || compileCharacterChoice(a)))
                return;
            std::vector<int> ends;
            for (size_t i = 0; i < a.children.size(); i++) {
                int split = i + 1 < a.children.size() ? emit(Op::Split) : -1;
                if (split >= 0)
                    program.code[split].a = int(program.code.size());
                compile(*a.children[i], reverse);
                if (split >= 0) {
                    ends.push_back(emit(Op::Jump));
                    program.code[split].b = int(program.code.size());
                }
            }
            for (int at : ends)
                program.code[at].a = int(program.code.size());
        } else {
            auto flags = a.modes;
            auto op = a.op;
            if (reverse) {
                switch (op) {
                case Op::Char: op = Op::BackwardChar; break;
                case Op::Any: op = Op::BackwardAny; break;
                case Op::Set: op = Op::BackwardSet; break;
                case Op::Ref:
                case Op::NamedRef:
                case Op::StringSet:
                    flags |= Regex::Backward;
                    break;
                default:
                    break;
                }
            }
            emit(op, a.arg, 0, flags);
        }
    }
    bool nullableUnit(const Atom &a) const {
        auto nullable = [&](const auto &part) { return !part->low || nullableUnit(*part); };
        if (a.assertion)
            return true;
        if (a.choice)
            return std::any_of(a.children.begin(), a.children.end(), nullable);
        if (a.sequence || a.group)
            return std::all_of(a.children.begin(), a.children.end(), nullable);
        if (a.op == Op::StringSet)
            return program.stringSets[a.arg].empty;
        return a.op != Op::Char && a.op != Op::Set && a.op != Op::Any;
    }
    void compile(const Atom &a, bool reverse = false) {
        // A QuickJS string set in a lookbehind can move forward. Even a
        // non-nullable sequence can then have zero net progress. Guard the
        // entire repeated body, including nested groups and alternations.
        const bool checkBackward = reverse && r.quickJSCompatibility && !program.stringSets.empty();
        const bool unbounded = a.high == unboundedRepeat;
        // Compile a repeated group only once. Unrolling even one
        // extra copy at each level can grow exponentially with nesting.
        if (a.group && unbounded && a.low == 1 && !checkBackward && !nullableUnit(a)) {
            const int body = int(program.code.size());
            unit(a, reverse);
            const int exit = int(program.code.size()) + 1;
            emit(Op::Split, a.lazy ? exit : body, a.lazy ? body : exit);
            return;
        }
        const bool copiesGroup = a.group && (unbounded ? a.low != 0 : a.high > 1);
        if (copiesGroup || a.low > 32 || (!unbounded && a.high > 32)) {
            const bool nullable = checkBackward || nullableUnit(a);
            int repeat = int(program.countedRepeats.size());
            program.countedRepeats.push_back({a.low, a.high, program.guards, a.lazy, nullable, reverse});
            program.guards += nullable ? 2 : 1;
            auto start = emit(Op::CountStart, repeat);
            unit(a, reverse);
            emit(Op::CountNext, repeat, start);
            program.code[start].b = int(program.code.size());
            return;
        }
        for (uint64_t i = 0; i < a.low; i++)
            unit(a, reverse);
        if (!reverse && !a.lazy && unbounded && !a.group && !a.choice && !a.sequence &&
            !a.assertion && (a.op == Op::Char || a.op == Op::Any || a.op == Op::Set)) {
            emit(Op::Repeat, a.arg, int(a.op), a.modes);
            return;
        }
        if (a.high == a.low)
            return;
        int guard = checkBackward || nullableUnit(a) ? program.guards++ : -1;
        auto branch = [&](bool loop) {
            int check = emit(Op::Split);
            int start = int(program.code.size());
            if (guard >= 0)
                emit(Op::SavePosition, guard);
            unit(a, reverse);
            if (guard >= 0)
                emit(Op::CheckProgress, guard, checkBackward);
            if (loop)
                emit(Op::Jump, check);
            int end = int(program.code.size());
            program.code[check] = {Op::Split, a.lazy ? end : start, a.lazy ? start : end};
        };
        if (unbounded) {
            branch(true);
            return;
        }
        // Leaving a quantifier skips ALL remaining copies. A series of
        // independent optionals would retry equivalent counts on failure
        // and change which inner alternative wins for a lazy quantifier.
        int check = int(program.code.size());
        for (uint64_t i = a.low; i < a.high; i++)
            branch(false);
        const int exit = int(program.code.size());
        while (check < exit) {
            auto &split = program.code[check];
            check = std::exchange(a.lazy ? split.a : split.b, exit);
        }
    }

  public:
    RegexCompiler(Regex &regex, Regex::Automaton &program, std::u16string_view pattern)
        : r(regex), program(program), s(pattern), modes((r.insensitive ? Regex::IgnoreCase : 0) |
                                     (r.multiline ? Regex::Multiline : 0) |
                                     (r.dotAll ? Regex::DotAll : 0)) {}
    void run() {
        size_t classDepth = 0;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '\\') {
                ++i;
                continue;
            }
            if (s[i] == '[' && (!classDepth || r.unicodeSets))
                ++classDepth;
            if (s[i] == ']' && classDepth)
                --classDepth;
            if (classDepth || s[i] != '(')
                continue;
            auto suffix = s.substr(i + 1);
            if (!suffix.starts_with(u"?"))
                ++captureCount;
            else if (suffix.starts_with(u"?<") && !suffix.starts_with(u"?<=") &&
                     !suffix.starts_with(u"?<!")) {
                hasNamed = true;
                ++captureCount;
            }
        }
        auto root = disjunction();
        for (auto &group : program.names)
            if (group.slots.empty())
                fail("unknown named backreference");
        if (pos != s.size())
            fail(r.quickJSCompatibility ? "extraneous characters at the end" : "unexpected closing parenthesis");
        if ((program.literalRepeat = literalRepeat(*root)))
            return;
        findRequiredPair(*root);
        compile(*root);
        emit(Op::Match);
        // A forward reference may intern a name before its declaration. Match result
        // properties follow capture order even when bytecode references a later group.
        auto captureOrder = [](const auto &a, const auto &b) {
            return a.slots.front() < b.slots.front();
        };
        if (!std::is_sorted(program.names.begin(), program.names.end(), captureOrder)) {
            std::vector<int> firstSlots;
            for (const auto &name : program.names)
                firstSlots.push_back(name.slots.front());
            std::sort(program.names.begin(), program.names.end(), captureOrder);
            for (auto &ins : program.code) {
                if (ins.op == Op::NamedRef)
                    ins.a = int(std::lower_bound(program.names.begin(), program.names.end(), firstSlots[ins.a],
                                                 [](const auto &name, int slot) {
                                                     return name.slots.front() < slot;
                                                 }) -
                                program.names.begin());
            }
        }
        if (r.unicode)
            for (const auto &ins : program.code)
                if (ins.op == Op::Ref && ins.a > r.groups)
                    fail("unknown numeric backreference");
    }
};
void Regex::validate(std::u16string_view pattern, std::string_view flags, bool quickJSCompatibility) {
    Regex temporary;
    temporary.quickJSCompatibility = quickJSCompatibility;
    temporary.parseFlags(flags);
    if (!temporary.hasPlainPattern(pattern)) {
        Automaton program;
        RegexCompiler(temporary, program, pattern).run();
    }
}
namespace {
constexpr std::string_view flagOrder = "dgimsuvy";

template <class Unit> std::u16string escapeSource(std::basic_string_view<Unit> pattern, bool quickJSCompatibility) {
    std::u16string result;
    result.reserve(pattern.size());
    bool escaped = false, bracket = false;
    for (const auto unit : pattern) {
        auto c = char16_t(unit);
        if (!escaped && c == '[')
            bracket = true;
        if (!escaped && c == ']')
            bracket = false;
        if (quickJSCompatibility ? !escaped && (c == 10 || c == 13) : lineBreak(c)) {
            if (escaped)
                result.pop_back();
            result += c == 10 ? u"\\n" : c == 13 ? u"\\r" : c == 0x2028 ? u"\\u2028" : u"\\u2029";
        } else {
            if (c == '/' && !escaped && !bracket)
                result += u'\\';
            result += c;
        }
        escaped = c == u'\\' && !escaped;
    }
    return result;
}
}
void Regex::parseFlags(std::string_view flags) {
    std::array<bool, flagOrder.size()> active{};
    for (char flag : flags) {
        auto index = flagOrder.find(flag);
        if (index == flagOrder.npos)
            throw std::invalid_argument(quickJSCompatibility ? "invalid regular expression flags" : "unsupported regexp flag");
        if (active[index])
            throw std::invalid_argument(quickJSCompatibility ? "invalid regular expression flags" : "duplicate regexp flag");
        active[index] = true;
    }
    const auto &[indices, repeated, ignoreCase, lines, dots, unicodeMode, setMode, anchored] = active;
    if (unicodeMode && setMode)
        throw std::invalid_argument(quickJSCompatibility ? "invalid regular expression flags" : "regexp flags u and v are mutually exclusive");
    hasIndices = indices;
    global = repeated;
    insensitive = ignoreCase;
    multiline = lines;
    dotAll = dots;
    unicode = unicodeMode || setMode;
    unicodeSets = setMode;
    sticky = anchored;
}
std::string Regex::flags() const {
    const std::array<bool, flagOrder.size()> active{hasIndices, global, insensitive, multiline, dotAll,
                                                  unicode && !unicodeSets, unicodeSets, sticky};
    std::string result;
    for (size_t index = 0; index < flagOrder.size(); ++index)
        if (active[index])
            result += flagOrder[index];
    return result;
}
bool Regex::hasPlainPattern(std::u16string_view pattern) const {
    constexpr std::u16string_view syntax = u".^$\\[](){}*+?|";
    if (quickJSCompatibility && unicodeSets)
        return false;
    return !insensitive && std::none_of(pattern.begin(), pattern.end(), [&](char16_t unit) {
        return (unicode && unit > 255) || syntax.find(unit) != syntax.npos;
    });
}
Regex::Regex(std::u16string pattern, std::string_view flags, bool compatibility)
    : quickJSCompatibility(compatibility) {
    parseFlags(flags);
    compilePattern(std::move(pattern));
}
Regex::Regex(std::string_view ascii, std::string_view flags, bool compatibility)
    : quickJSCompatibility(compatibility) {
    parseFlags(flags);
    if (insensitive || (quickJSCompatibility && unicodeSets) ||
        ascii.find_first_of(".^$\\[](){}*+?|") != ascii.npos) {
        compilePattern({ascii.begin(), ascii.end()});
        return;
    }
    sourceNeedsEscaping = ascii.find_first_of("/\r\n") != ascii.npos;
    rawSource.emplace<std::string>(ascii);
    latin1Literal = true;
}
void Regex::compilePattern(std::u16string pattern) {
    bool narrow = false;
    if (hasPlainPattern(pattern)) {
        auto highest = std::max_element(pattern.begin(), pattern.end());
        narrow = highest == pattern.end() || *highest < 128;
        latin1Literal = narrow || *highest <= 255;
    } else {
        automaton = std::make_unique<Automaton>();
        RegexCompiler(*this, *automaton, pattern).run();
        if (!automaton->literalRepeat) {
            prepareLiteral();
            if (automaton) {
                prepareSearch();
                prepareLinearLatin1();
            }
        }
    }
    sourceNeedsEscaping = pattern.find_first_of(u"/\r\n\u2028\u2029") != pattern.npos;
    if (narrow)
        rawSource.emplace<std::string>(detail::narrowText(pattern));
    else
        rawSource.emplace<std::u16string>(std::move(pattern));
}
std::u16string Regex::original() const {
    if (const auto *ascii = asciiLiteral())
        return {ascii->begin(), ascii->end()};
    return std::get<std::u16string>(rawSource);
}
bool Regex::samePattern(std::u16string_view pattern, std::string_view options) const {
    // Match the original units, before escaping the public source property.
    // Noncanonical flag orders can miss the cache and compile normally.
    if (const auto *ascii = asciiLiteral())
        return std::equal(pattern.begin(), pattern.end(), ascii->begin(), ascii->end()) && flags() == options;
    return std::get<std::u16string>(rawSource) == pattern && flags() == options;
}
std::u16string Regex::source() const {
    return std::visit([&](const auto &pattern) {
        if (pattern.empty())
            return std::u16string(u"(?:)");
        if (sourceNeedsEscaping)
            return escapeSource(std::basic_string_view(pattern.data(), pattern.size()), quickJSCompatibility);
        return std::u16string(pattern.begin(), pattern.end());
    }, rawSource);
}
std::optional<std::string_view> Regex::asciiSource() const {
    if (!sourceNeedsEscaping)
        if (const auto *ascii = asciiLiteral())
            return ascii->empty() ? std::string_view("(?:)") : std::string_view(*ascii);
    return {};
}
void Regex::prepareLiteral() {
    const auto &code = automaton->code;
    const auto end = code.end() - 1;
    if (std::any_of(code.begin(), end, [this](const Inst &ins) {
            if (ins.op == Op::Save)
                return false;
            return ins.op != Op::Char || (ins.modes & IgnoreCase) || (unicode && ins.a > 255);
        }))
        return;
    decoded = std::make_unique<DecodedLiteral>();
    decoded->names = std::move(automaton->names);
    latin1Literal = true;
    decoded->captures.resize(groups);
    for (auto it = code.begin(); it != end; ++it) {
        if (it->op == Op::Save) {
            auto &offset = decoded->captures[it->a / 2 - 1];
            (it->a & 1 ? offset.second : offset.first) = int(decoded->text.size());
        } else {
            decoded->text.push_back(char16_t(it->a));
            latin1Literal &= it->a <= 255;
        }
    }
    automaton.reset();
}
bool Regex::inSet(const Set &s, char32_t c) const {
    if (unicodeSets && s.insensitive)
        return rangesContain(s.ranges, simpleCaseFold(c)) != s.invert;
    if (unicode && s.insensitive)
        return foldedRangesContain(s.ranges, c) != s.invert;
    auto contains = [&](char32_t v) { return rangesContain(s.ranges, v); };
    return (contains(c) || (s.insensitive && anyCasePeer(c, contains))) != s.invert;
}
void Regex::prepareSearch() {
    auto &program = *automaton;
    const auto &code = program.code;
    program.hasBackreferences = std::any_of(code.begin(), code.end(), [](const auto &inst) {
        return inst.op == Op::Ref || inst.op == Op::NamedRef;
    });
    for (auto &set : program.sets) {
        normalizeRanges(set.ranges);
        if (!set.invert && !set.insensitive && set.ranges.size() == 1) {
            const auto [first, last] = set.ranges.front();
            if (first < 256) {
                const auto end = std::min<char32_t>(last + 1, 256);
                // The low byte is the lower bound; the remaining bits hold the width.
                set.latin1Range = ((end - first) << 8) | first;
                for (auto point = first; point < end; ++point)
                    set.ascii.set(point);
            }
            continue;
        }
        for (unsigned c = 0; c < 256; ++c)
            set.ascii[c] = inSet(set, char16_t(c));
    }
    if (unicode)
        return;
    // Follow non-consuming prefixes. An unknown or nullable path disables rejection.
    std::vector<int> pending{0};
    std::vector<bool> seen(code.size());
    while (!pending.empty()) {
        int i = pending.back();
        pending.pop_back();
        if (seen[i])
            continue;
        seen[i] = true;
        auto [op, flags, a, b] = code[i];
        switch (op) {
        case Op::Split:
        case Op::CharacterChoice:
            pending.push_back(a);
            pending.push_back(b);
            continue;
        case Op::Jump:
        case Op::Assert:
            pending.push_back(a);
            continue;
        case Op::Save:
        case Op::Begin:
        case Op::End:
        case Op::Boundary:
        case Op::SavePosition:
        case Op::CheckProgress:
        case Op::Clear:
            pending.push_back(i + 1);
            continue;
        case Op::Repeat:
            pending.push_back(i + 1);
            op = Op(b);
            break;
        case Op::Char:
        case Op::Set:
        case Op::Any:
            break;
        default:
            return;
        }
        for (unsigned c = 0; c < 256; ++c) {
            bool accepts = op == Op::Set   ? program.sets[a].ascii[c]
                           : op == Op::Any ? (flags & DotAll) || !lineBreak(c)
                                           : sameChar(char16_t(c), char16_t(a), flags);
            if (accepts) program.firstByte.set(c);
        }
    }
    program.filterFirst = !program.firstByte.all();
}
std::optional<RegexMatch> Regex::match(std::u16string_view input, size_t start,
                                       RegexScratch &scratch, RegexCaptures captures) const {
    scratch.poll();
    if (unicode)
        return matchAt<true>(input, start, scratch, captures, sticky);
    return matchAt<false>(input, start, scratch, captures, sticky);
}

RegexMatch Regex::literalMatch(size_t begin, size_t length, bool captures) const {
    RegexMatch result{begin, begin + length, {}};
    if (captures && groups) {
        result.captures.reserve(groups);
        for (auto [first, end] : decoded->captures)
            result.captures.emplace_back(int(begin) + first, int(begin) + end);
    }
    return result;
}
template <class Char>
std::optional<RegexMatch> Regex::matchLiteralRepeat(std::basic_string_view<Char> input, size_t start,
                                                    RegexScratch &scratch, RegexCaptures captures,
                                                    const LiteralRepeat &plan) const {
    const auto width = plan.branches[0].text.size();
    if (start || plan.suffix.text.size() > input.size())
        return {};
    const auto prefixLength = input.size() - plan.suffix.text.size();
    if (prefixLength % width || (!prefixLength && !plan.acceptsEmpty))
        return {};
    auto unit = [](Char value) { return static_cast<std::make_unsigned_t<Char>>(value); };
    auto equalAt = [&](std::u16string_view text, size_t at) {
        return std::equal(text.begin(), text.end(), input.begin() + at,
                          [&](char16_t expected, Char actual) { return expected == unit(actual); });
    };
    if (!equalAt(plan.suffix.text, prefixLength))
        return {};
    auto scanPrefix = [&](auto checkBlock) {
        for (size_t pos = 0; pos < prefixLength;) {
            const auto limit = scratch.interruptCheck
                                   ? pos + width * std::min(RegexScratch::pollInterval, (prefixLength - pos) / width)
                                   : prefixLength;
            if (!checkBlock(pos, limit))
                return false;
            pos = limit;
            if (pos < prefixLength)
                scratch.poll();
        }
        return true;
    };
    const LiteralRepeat::Branch *last = nullptr;
    if (plan.branches[1].text.empty()) {
        const auto expected = plan.branches[0].text.front();
        if (!scanPrefix([&](size_t from, size_t to) {
                return std::all_of(input.begin() + from, input.begin() + to,
                                   [&](Char actual) { return expected == unit(actual); });
            }))
            return {};
        if (prefixLength)
            last = &plan.branches[0];
    } else {
        const auto pivot = plan.distinguishingUnit;
        const auto left = plan.branches[0].text[pivot];
        if (!scanPrefix([&](size_t from, size_t to) {
                for (size_t pos = from; pos < to; pos += width) {
                    last = &plan.branches[unit(input[pos + pivot]) != left];
                    if (!equalAt(last->text, pos))
                        return false;
                }
                return true;
            }))
            return {};
    }
    RegexMatch result{0, input.size(), {}};
    if (captures == RegexCaptures::Ignore || !groups)
        return result;
    const int offset = last ? int(prefixLength - width) : 0;
    auto capture = [&](int index) -> RegexMatch::Range {
        if (!plan.suffix.captures.empty())
            if (const auto [begin, end] = plan.suffix.captures[index]; begin >= 0)
                return {int(prefixLength) + begin, int(prefixLength) + end};
        const auto [begin, end] = last ? last->captures[index] : RegexMatch::Range{-1, -1};
        return begin < 0 ? RegexMatch::Range{-1, -1} : RegexMatch::Range{offset + begin, offset + end};
    };
    if (captures == RegexCaptures::Copy) {
        result.captures.reserve(groups);
        for (int index = 0; index < groups; ++index)
            result.captures.push_back(capture(index));
    } else {
        scratch.cells.resize(2 * size_t(groups + 1));
        for (int index = 0; index < groups; ++index) {
            auto [begin, end] = capture(index);
            scratch.cells[2 * index + 2] = begin;
            scratch.cells[2 * index + 3] = end;
        }
    }
    return result;
}
template <class Char, class Unit>
std::optional<RegexMatch> Regex::matchFixedText(std::basic_string_view<Char> input,
                                              std::basic_string_view<Unit> text,
                                              size_t start, RegexScratch &scratch,
                                              bool captures, bool anchored) const {
    if (start > input.size() || text.size() > input.size() - start)
        return {};
    if (text.empty())
        return literalMatch(start, 0, captures);
    if constexpr (std::is_same_v<Char, Unit>) {
        if (scratch.interruptCheck && !anchored) [[unlikely]] {
            const size_t last = input.size() - text.size();
            while (start <= last) {
                const auto starts = std::min(RegexScratch::pollInterval, last - start + 1);
                const auto view = input.substr(start, starts + text.size() - 1);
                const auto relative = view.find(text);
                if (relative != view.npos)
                    return literalMatch(start + relative, text.size(), captures);
                start += starts;
                scratch.poll();
            }
            return {};
        }
        const size_t position = anchored ? (input.substr(start).starts_with(text) ? start : input.npos)
                                         : input.find(text, start);
        if (position == input.npos)
            return {};
        return literalMatch(position, text.size(), captures);
    } else {
        const size_t last = input.size() - text.size();
        auto equal = [](Unit expected, Char actual) {
            return static_cast<std::make_unsigned_t<Unit>>(expected) ==
                   static_cast<std::make_unsigned_t<Char>>(actual);
        };
        unsigned comparisons = 0;
        for (;;) {
            const size_t position = anchored ? start : input.find(static_cast<Char>(text.front()), start);
            if (position > last)
                return {};
            if (std::equal(text.begin(), text.end(), input.begin() + position, equal))
                return literalMatch(position, text.size(), captures);
            if (anchored)
                return {};
            start = position + 1;
            if ((++comparisons & (RegexScratch::pollInterval - 1)) == 0)
                scratch.poll();
        }
    }
}

std::optional<RegexMatch> Regex::search(std::u16string_view input, size_t start,
                                        RegexScratch &scratch) const {
    scratch.poll();
    if (unicode)
        return matchAt<true>(input, start, scratch, RegexCaptures::Copy, false);
    return matchAt<false>(input, start, scratch, RegexCaptures::Copy, false);
}

std::optional<RegexMatch> Regex::matchLatin1(std::string_view input, size_t start,
                                             RegexScratch &scratch, RegexCaptures captures) const {
    scratch.poll();
    if (const auto *ascii = asciiLiteral())
        return matchFixedText(input, std::string_view(*ascii), start, scratch, captures == RegexCaptures::Copy, sticky);
    if (const auto *wide = wideLiteral()) {
        if (!latin1Literal)
            return {};
        return matchFixedText(input, std::u16string_view(*wide), start, scratch, captures == RegexCaptures::Copy, sticky);
    }
    if (automaton->linearLatin1 && input.size() <= size_t(std::numeric_limits<int>::max())) {
        bool finished;
        auto result = matchLinearLatin1(input, start, scratch, captures, finished);
        if (finished)
            return result;
    }
    return matchAt<false>(input, start, scratch, captures, sticky);
}

template <bool fullUnicode, class Char>
std::optional<RegexMatch> Regex::matchAt(std::basic_string_view<Char> input, size_t start,
                                         RegexScratch &scratch, RegexCaptures captures, bool anchored) const {
    constexpr bool latin1 = sizeof(Char) == 1;
    auto previous = [&](size_t pos) {
        --pos;
        if constexpr (fullUnicode)
            if (pos && trailSurrogate(input[pos]) && leadSurrogate(input[pos - 1]))
                --pos;
        return pos;
    };
    auto read = [&](size_t pos) -> char32_t {
        if constexpr (fullUnicode)
            return utf16Point(input, pos);
        if constexpr (latin1)
            return static_cast<unsigned char>(input[pos]);
        else
            return input[pos];
    };
    auto advance = [&](size_t pos) {
        if constexpr (fullUnicode)
            return advanceStringIndex(input, pos, true);
        else
            return pos + 1;
    };
    auto accepts = [&](const Set &set, char32_t ch) {
        if constexpr (latin1)
            return set.ascii[ch];
        else
            return ch < 256 ? set.ascii[ch] : inSet(set, ch);
    };
    auto equalChar = [&](char32_t a, char32_t b, uint8_t flags) {
        if constexpr (fullUnicode)
            return a == b || ((flags & IgnoreCase) && simpleCaseFold(a) == simpleCaseFold(b));
        if constexpr (latin1) {
            if (a == b || !(flags & IgnoreCase))
                return a == b;
            if (unicode)
                return simpleCaseFold(a) == simpleCaseFold(b);
        }
        return sameChar(char16_t(a), char16_t(b), flags);
    };
    if constexpr (fullUnicode) {
        if (start && start < input.size() && trailSurrogate(input[start]) &&
            leadSurrogate(input[start - 1]))
            --start;
    }
    if constexpr (!latin1) {
        if (const auto *ascii = asciiLiteral())
            return matchFixedText(input, std::string_view(*ascii), start, scratch, captures == RegexCaptures::Copy,
                                  anchored);
        if (const auto *wide = wideLiteral())
            return matchFixedText(input, std::u16string_view(*wide), start, scratch, captures == RegexCaptures::Copy,
                                  anchored);
    }
    const auto &program = *automaton;
    const auto &code = program.code;
    if (input.size() > size_t(std::numeric_limits<int>::max()))
        throw RegexLimitError("regexp input is too long");
    if (program.literalRepeat)
        return matchLiteralRepeat(input, start, scratch, captures, *program.literalRepeat);
    // A leading group or alternation can admit every first character.
    // Reject a long non-match before building the backtracking state.
    if (program.requiredPair[0] && !anchored && !scratch.interruptCheck &&
        start < input.size() && input.size() - start >= 64) {
        const Char pair[] = {Char(program.requiredPair[0]), Char(program.requiredPair[1])};
        if (input.find(std::basic_string_view<Char>(pair, 2), start) == input.npos)
            return {};
    }
    using Position = RegexScratch::Position;
    auto &alternatives = scratch.alternatives;
    auto &rewinds = scratch.rewinds;
    auto &assertions = scratch.assertions;
    auto &cells = scratch.cells;
    const bool keepCaptures = captures != RegexCaptures::Ignore || program.hasBackreferences;
    const int captureCells = 2 * (groups + 1);
    const int localCell = keepCaptures ? captureCells : 0;
    const auto choiceLimit = size_t(16000000) / (1 + captureCells + program.guards);
    cells.resize(localCell + program.guards);
    RegexUndoJournal undo(scratch.undo, cells.size(), input.size());
    size_t budget = matchStepLimit;
    size_t checkpoint = scratch.interruptCheck ? budget - RegexScratch::pollInterval : 0;
    for (size_t begin = start; begin <= input.size();
         begin = advance(begin)) {
        if (!fullUnicode && !anchored && !(code.front().modes & IgnoreCase) &&
            code.front().op == Op::Char) {
            if constexpr (latin1)
                if (code.front().a > 255)
                    break;
            begin = input.find(static_cast<Char>(code.front().a), begin);
            if (begin == input.npos)
                break;
        }
        if (program.filterFirst && !anchored) {
            while (begin < input.size()) {
                auto c = read(begin);
                if (c >= 256 || program.firstByte[c])
                    break;
                if ((++begin & (RegexScratch::pollInterval - 1)) == 0)
                    scratch.poll();
            }
            if (begin == input.size())
                break;
        }
        if (code.front().op == Op::Begin && !(code.front().modes & Multiline) && begin > 0)
            break;
        std::fill(cells.begin(), cells.end(), -1);
        alternatives.clear();
        rewinds.clear();
        assertions.clear();
        undo.clear();
        Position st{begin, 0};
        auto saveChoice = [&](int ip) {
            if (alternatives.size() > choiceLimit)
                throw RegexLimitError("regexp backtracking limit");
            const auto point = uint32_t(st.pos);
            alternatives.emplace_back(point, uint32_t(undo.size()), uint32_t(assertions.size()), ip);
        };
        auto writeCell = [&](int slot, int value) {
            const int oldValue = cells[slot];
            if (oldValue == value)
                return;
            if (!alternatives.empty())
                undo.save(slot, oldValue);
            cells[slot] = value;
        };
        auto continueCount = [&](const CountedRepeat &repeat, uint64_t count, int body, int end) {
            if (count == repeat.maximum) {
                st.ip = end;
                return;
            }
            if (repeat.nullable)
                writeCell(localCell + repeat.cell + 1, int(st.pos));
            if (count < repeat.minimum) {
                st.ip = body;
                return;
            }
            saveChoice(repeat.lazy ? body : end);
            st.ip = repeat.lazy ? end : body;
        };
        auto restore = [&] {
            auto choice = alternatives.back();
            const bool ranged = !rewinds.empty() && rewinds.back().choice == alternatives.size() - 1;
            if (ranged && choice.position > rewinds.back().minimum)
                alternatives.back().position = uint32_t(previous(choice.position));
            else {
                if (ranged)
                    rewinds.pop_back();
                alternatives.pop_back();
            }
            undo.restore(cells, choice.undoSize);
            assertions.resize(choice.assertionDepth());
            st = {choice.position, choice.instruction};
        };
        for (;;) {
            if (budget-- == checkpoint) [[unlikely]] {
                if (!checkpoint)
                    throw RegexLimitError("regexp step limit exceeded");
                scratch.poll();
                checkpoint = budget < RegexScratch::pollInterval ? 0 : budget + 1 - RegexScratch::pollInterval;
            }
            if (st.ip < 0) {
                if (alternatives.empty())
                    break;
                restore();
                continue;
            }
            auto [op, flags, a, b] = code[st.ip++];
            bool ok = true;
            bool avail = st.pos < input.size();
            auto c = avail ? read(st.pos) : 0;
            switch (op) {
            case Op::Char:
                ok = avail && equalChar(c, a, flags);
                if (ok)
                    st.pos += fullUnicode && c > 0xffff ? 2 : 1;
                break;
            case Op::Any:
                ok = avail && ((flags & DotAll) || !lineBreak(c));
                if (ok)
                    st.pos += fullUnicode && c > 0xffff ? 2 : 1;
                break;
            case Op::Set: {
                auto &set = program.sets[a];
                ok = avail && accepts(set, c);
                if (ok)
                    st.pos += fullUnicode && c > 0xffff ? 2 : 1;
                break;
            }
            case Op::BackwardChar:
            case Op::BackwardAny:
            case Op::BackwardSet: {
                if (!st.pos) {
                    ok = false;
                    break;
                }
                auto at = previous(st.pos);
                auto unit = read(at);
                if (op == Op::BackwardChar)
                    ok = equalChar(unit, a, flags);
                else if (op == Op::BackwardAny)
                    ok = (flags & DotAll) || !lineBreak(unit);
                else
                    ok = accepts(program.sets[a], unit);
                if (ok)
                    st.pos = at;
                break;
            }
            case Op::StringSet: {
                const auto &set = program.stringSets[a];
                const auto &singles = program.sets[set.singles];
                // QuickJS scans a string set forwards between two backward
                // steps. Each alternative has its own endpoint, including
                // the empty alternative. Keep both steps within the subject.
                const bool stepBack = (flags & Backward) && quickJSCompatibility;
                const bool reverse = (flags & Backward) && !stepBack;
                size_t probe = st.pos;
                if (stepBack) {
                    if (!probe) {
                        ok = false;
                        break;
                    }
                    probe = previous(probe);
                }
                bool found = false;
                auto accept = [&](size_t end) {
                    if (stepBack) {
                        if (!end)
                            return;
                        end = previous(end);
                    }
                    if (found)
                        saveChoice(st.ip);
                    st.pos = end;
                    found = true;
                };
                if (set.empty)
                    accept(probe);
                if (reverse ? probe != 0 : probe != input.size()) {
                    auto at = reverse ? previous(probe) : probe;
                    auto firstUnit = read(at);
                    if (accepts(singles, firstUnit))
                        accept(reverse ? at : advance(probe));
                }
                auto first = set.words.begin(), end = set.words.end();
                for (size_t i = 0; first != end; ++i) {
                    if (first->size() == i) {
                        accept(probe);
                        ++first;
                    }
                    if (first == end || (reverse ? !probe : probe == input.size()))
                        break;
                    if (reverse)
                        probe = previous(probe);
                    auto current = read(probe);
                    if (!reverse)
                        probe = advance(probe);
                    if (flags & IgnoreCase)
                        current = simpleCaseFold(current);
                    first = std::lower_bound(first, end, current,
                                             [i](auto &word, char32_t key) { return word[i] < key; });
                    end = std::upper_bound(first, end, current,
                                           [i](char32_t key, auto &word) { return key < word[i]; });
                }
                ok = found;
                break;
            }
            case Op::Repeat: {
                auto begin = st.pos;
                auto end = input.size();
                auto consume = [&](auto &&matches) {
                    while (st.pos < end) {
                        const auto limit = scratch.interruptCheck
                                               ? st.pos + std::min(RegexScratch::pollInterval, end - st.pos)
                                               : end;
                        do {
                            const auto ch = read(st.pos);
                            if (!matches(ch))
                                return;
                            st.pos += fullUnicode && ch > 0xffff ? 2 : 1;
                        } while (st.pos < limit);
                        if (st.pos < end)
                            scratch.poll();
                    }
                };
                if (Op(b) == Op::Char) {
                    consume([&](char32_t ch) { return equalChar(ch, a, flags); });
                } else if (Op(b) == Op::Any) {
                    if (flags & DotAll)
                        st.pos = end;
                    else
                        consume([](char32_t ch) { return !lineBreak(ch); });
                } else {
                    auto &set = program.sets[a];
                    if (!latin1 && !set.insensitive && set.ranges.size() > 4)
                        consume(RepeatedSet(set));
                    else
                        consume([&](char32_t ch) { return accepts(set, ch); });
                }
                const auto &next = code[st.ip];
                if (st.pos > begin && next.op != Op::Match &&
                    (next.op != Op::End || (next.modes & Multiline))) {
                    saveChoice(st.ip);
                    alternatives.back().position = uint32_t(previous(st.pos));
                    if (alternatives.back().position > begin)
                        rewinds.push_back({uint32_t(alternatives.size() - 1), uint32_t(begin)});
                }
                break;
            }
            case Op::Begin:
                ok = st.pos == 0 || ((flags & Multiline) && lineBreak(read(st.pos - 1)));
                break;
            case Op::End:
                ok = !avail || ((flags & Multiline) && lineBreak(c));
                break;
            case Op::Boundary: {
                auto isWord = [&](char32_t value) {
                    if constexpr (fullUnicode || latin1)
                        if ((fullUnicode || unicode) && (flags & IgnoreCase))
                            value = simpleCaseFold(value);
                    return word(value);
                };
                size_t prior = st.pos ? previous(st.pos) : 0;
                ok = ((st.pos > 0 && isWord(read(prior))) != (avail && isWord(c))) != bool(a);
                break;
            }
            case Op::Jump:
                st.ip = a;
                break;
            case Op::Clear:
                if (keepCaptures)
                    for (int slot = a; slot <= b; ++slot)
                        if (cells[slot] != -1)
                            writeCell(slot, -1);
                break;
            case Op::Save:
                if (keepCaptures)
                    writeCell(a, int(st.pos));
                break;
            case Op::SavePosition:
                writeCell(localCell + a, int(st.pos));
                break;
            case Op::CheckProgress:
                ok = b ? cells[localCell + a] > int(st.pos) : cells[localCell + a] != int(st.pos);
                break;
            case Op::CountStart: {
                const auto &repeat = program.countedRepeats[a];
                const auto available = repeat.backward ? st.pos : input.size() - st.pos;
                if (!repeat.nullable && repeat.minimum > available) {
                    ok = false;
                    break;
                }
                writeCell(localCell + repeat.cell, 0);
                continueCount(repeat, 0, st.ip, b);
                break;
            }
            case Op::CountNext: {
                const auto &repeat = program.countedRepeats[a];
                const int slot = localCell + repeat.cell;
                const int count = cells[slot];
                if (repeat.nullable && uint64_t(count) >= repeat.minimum &&
                    (repeat.backward ? cells[slot + 1] <= int(st.pos) : cells[slot + 1] == int(st.pos))) {
                    ok = false;
                    break;
                }
                writeCell(slot, count + 1);
                continueCount(repeat, uint64_t(count + 1), b + 1, code[b].b);
                break;
            }
            case Op::Assert: {
                size_t base = alternatives.size();
                saveChoice(b < 0 ? a : -1);
                assertions.push_back({st.pos, base, a, b < 0});
                break;
            }
            case Op::EndAssert: {
                auto frame = assertions.back();
                assertions.pop_back();
                alternatives.resize(frame.base);
                while (!rewinds.empty() && rewinds.back().choice >= frame.base)
                    rewinds.pop_back();
                if (alternatives.empty())
                    undo.clear();
                if (frame.negative)
                    ok = false;
                else {
                    st.pos = frame.pos;
                    st.ip = frame.end;
                }
                break;
            }
            case Op::Split: {
                saveChoice(b);
                st.ip = a;
                break;
            }
            case Op::CharacterChoice: {
                const auto left = char32_t(code[a].a);
                ok = avail && (c == left || c == char32_t(code[b].a));
                if (ok) {
                    st.ip = (c == left ? a : b) + 1;
                    st.pos = advance(st.pos);
                }
                break;
            }
            case Op::NamedRef:
            case Op::Ref: {
                if (op == Op::NamedRef) {
                    const auto &slots = program.names[a].slots;
                    auto found = std::find_if(slots.begin(), slots.end(),
                                              [&](int slot) { return cells[2 * slot] >= 0; });
                    if (found == slots.end())
                        break;
                    a = *found;
                }
                if (a > groups) {
                    ok = false;
                    break;
                }
                int lo = cells[2 * a], hi = cells[2 * a + 1];
                if (lo >= 0 && hi >= lo && (flags & Backward)) {
                    for (size_t i = hi; i > size_t(lo);) {
                        i = previous(i);
                        if (!st.pos) {
                            ok = false;
                            break;
                        }
                        auto at = previous(st.pos);
                        if (!equalChar(read(i), read(at), flags)) {
                            ok = false;
                            break;
                        }
                        st.pos = at;
                    }
                } else if (lo >= 0 && hi >= lo) {
                    for (size_t i = lo; i < size_t(hi); i = advance(i)) {
                        if (st.pos == input.size() || !equalChar(read(i), read(st.pos), flags)) {
                            ok = false;
                            break;
                        }
                        st.pos = advance(st.pos);
                    }
                }
                break;
            }
            case Op::Match: {
                RegexMatch result{begin, st.pos, {}};
                if (captures != RegexCaptures::Copy)
                    return result;
                result.captures.reserve(size_t(groups));
                for (int i = 1; i <= groups; i++)
                    result.captures.emplace_back(cells[2 * i], cells[2 * i + 1]);
                return result;
            }
            }
            if (!ok) {
                if (alternatives.empty())
                    break;
                restore();
            }
        }
        if (anchored)
            break;
    }
    return {};
}
} // namespace rockjs
