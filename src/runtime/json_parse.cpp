#include "frontend/lexer.hpp"
#include "runtime/decimal_parse.hpp"
#include "runtime/radix_parse.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <deque>
#include <exception>
#include <type_traits>
#include <variant>

namespace rockjs {
struct JsonPrimitiveArray {
    static constexpr size_t capacity = 32;
    struct Element {
        Value initial, source;
    };
    String *input = nullptr;
    std::vector<Element> elements;
};
namespace {
struct JsonChildren;
struct JsonSnapshot {
    Value original;
    uint32_t offset = 0, length = 0;
    JsonChildren *children = nullptr;
};
using JsonElements = std::vector<JsonSnapshot>;
using JsonProperties = std::unordered_map<std::string, JsonSnapshot>;
struct JsonChildren {
    struct Field {
        std::string name;
        JsonSnapshot snapshot;
    };
    std::variant<std::monostate, JsonSnapshot, Field, JsonElements, JsonProperties> storage;

    JsonSnapshot *append() {
        if (std::holds_alternative<std::monostate>(storage))
            return &storage.emplace<JsonSnapshot>();
        if (auto *only = std::get_if<JsonSnapshot>(&storage)) {
            JsonElements entries;
            entries.reserve(4);
            entries.push_back(*only);
            storage = std::move(entries);
        }
        return &std::get<JsonElements>(storage).emplace_back();
    }
    // The property value always comes from its last occurrence. QuickJS
    // compares that value against the first source record for this name.
    JsonSnapshot *assign(const std::string &name, bool keepFirst) {
        if (std::holds_alternative<std::monostate>(storage))
            return &storage.emplace<Field>(Field{name, {}}).snapshot;
        if (auto *only = std::get_if<Field>(&storage)) {
            if (only->name == name) {
                if (keepFirst)
                    return nullptr;
                only->snapshot = {};
                return &only->snapshot;
            }
            JsonProperties fields;
            fields.try_emplace(only->name, only->snapshot);
            storage = std::move(fields);
        }
        auto [it, inserted] = std::get<JsonProperties>(storage).try_emplace(name);
        if (!inserted) {
            if (keepFirst)
                return nullptr;
            it->second = {};
        }
        return &it->second;
    }
    std::span<const JsonSnapshot> elements() const {
        if (auto *only = std::get_if<JsonSnapshot>(&storage))
            return {only, 1};
        if (auto *entries = std::get_if<JsonElements>(&storage))
            return *entries;
        return {};
    }
    const JsonSnapshot *field(const std::string &name) const {
        if (auto *only = std::get_if<Field>(&storage))
            return only->name == name ? &only->snapshot : nullptr;
        if (auto *entries = std::get_if<JsonProperties>(&storage)) {
            if (auto found = entries->find(name); found != entries->end())
                return &found->second;
        }
        return nullptr;
    }
};
struct JsonRecords {
    explicit JsonRecords(bool keepFirst) : keepFirst(keepFirst) {}
    bool keepFirst;
    JsonSnapshot root;
    // Independent ownership keeps snapshot addresses stable and teardown
    // nonrecursive even when the input has a long chain of containers.
    std::deque<JsonChildren> containers;

    JsonChildren *add(JsonSnapshot *record) {
        if (!record)
            return nullptr;
        record->children = &containers.emplace_back();
        return record->children;
    }
};

enum class Expected { Value, Name, Colon, ObjectEnd, ArrayEnd, End };

bool wordPart(char16_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '$' || c == '_';
}

std::string unexpected(std::u16string_view token) {
    if (token.empty())
        return "Unexpected end of JSON input";
    if (token.front() >= 128)
        return "unexpected character";
    constexpr std::string_view prefix = "unexpected token: '";
    constexpr size_t maxToken = 255 - prefix.size();
    size_t count = token.front() ? 1 : 0;
    if (count && wordPart(token.front()))
        while (count < maxToken && count < token.size() && wordPart(token[count]))
            ++count;
    std::string message(prefix);
    message += utf8(token.substr(0, count));
    if (count < maxToken)
        message += '\'';
    return message;
}

std::string unexpected(std::string_view latin) {
    // Only the bounded token preview participates in the diagnostic.
    std::u16string preview;
    for (unsigned char c : latin.substr(0, 256))
        preview.push_back(c);
    return unexpected(preview);
}

// Scan one-byte JSON directly. An escape may produce any UTF-16 code
// unit, so escaped names and values use the shared decoding buffer.
template <bool extended = false, class Char = char16_t> class Reader {
    using View = std::basic_string_view<Char>;
    static char16_t unit(Char c) {
        return static_cast<std::make_unsigned_t<Char>>(c);
    }
    Machine &vm;
    AllocationBudget &allocations;
    View s;
    size_t i = 0;
    JsonRecords *records = nullptr;
    bool compatibility, raw;
    // Only the current parse borrows source slices. No script or collection
    // runs while the reader constructs the graph, including reviver input.
    struct Transition {
        View spelling;
        Shape *next = nullptr;
    };
    static constexpr size_t transitionCount = 8;
    std::array<Transition, transitionCount> transitions{};
    // Reuse these slots between records. Only nested values need to
    // save the pending fields of an enclosing object.
    std::array<Value, transitionCount> fieldsBuffer;
    std::array<String *, 32> strings{};
    View lastSpelling;
    String *lastDecoded = nullptr;
    std::u16string decoded;
    char16_t peek() {
        return i < s.size() ? unit(s[i]) : 0;
    }
    bool matchesSpelling(View spelling) const {
        if (spelling.size() > s.size() - i)
            return false;
        const auto bytes = spelling.size() * sizeof(Char);
        const auto *a = reinterpret_cast<const char *>(s.data() + i);
        const auto *b = reinterpret_cast<const char *>(spelling.data());
        // The two overlapping words cover a short key and its colon.
        if (bytes >= 4 && bytes <= 8)
            return std::memcmp(a, b, 4) == 0 && std::memcmp(a + bytes - 4, b + bytes - 4, 4) == 0;
        if (bytes > 8 && bytes <= 16)
            return std::memcmp(a, b, 8) == 0 && std::memcmp(a + bytes - 8, b + bytes - 8, 8) == 0;
        return std::memcmp(a, b, bytes) == 0;
    }
    bool take(char16_t c) {
        if (i == s.size() || unit(s[i]) != c)
            return false;
        ++i;
        return true;
    }
    void space() {
        for (;;) {
            const auto c = peek();
            if (c == 32 || c == 9 || c == 10 || c == 13) {
                ++i;
                continue;
            }
            if constexpr (extended) {
                if (c == 11 || c == 12) {
                    ++i;
                    continue;
                }
                if (s.substr(i, 2) == u"//") {
                    i += 2;
                    while (i < s.size()) {
                        const auto ch = s[i++];
                        if (ch == u'\n' || ch == u'\r' || ch == 0x2028 || ch == 0x2029)
                            break;
                    }
                    continue;
                }
                if (s.substr(i, 2) == u"/*") {
                    const auto end = s.find(u"*/", i + 2);
                    if (end == std::u16string_view::npos)
                        failAt(i, "unexpected end of comment");
                    i = end + 2;
                    continue;
                }
            }
            return;
        }
    }
    [[noreturn]] void failAt(size_t offset, std::string_view detail, size_t start = std::u16string_view::npos) {
        if (raw && compatibility)
            vm.error("SyntaxError", "invalid rawJSON string");
        if (compatibility && start != std::u16string_view::npos)
            offset = start;
        size_t line = 1, column = 1;
        for (size_t position = 0; position < offset; ++position) {
            const auto ch = unit(s[position]);
            if ((!compatibility && ch == u'\r') || ch == u'\n') {
                ++line;
                column = 1;
                if (ch == u'\r' && position + 1 < offset && s[position + 1] == u'\n')
                    ++position;
                continue;
            }
            ++column;
            if (ch >= 0xd800 && ch <= 0xdbff && position + 1 < offset &&
                unit(s[position + 1]) >= 0xdc00 && unit(s[position + 1]) <= 0xdfff)
                ++position;
        }
        const ErrorLocation location{"<input>", line, column};
        if (compatibility)
            vm.error("SyntaxError", detail, &location);
        vm.error("SyntaxError", "invalid JSON at offset " + std::to_string(offset), &location);
    }
    [[noreturn]] void fail(Expected expected) {
        if (compatibility && expected != Expected::Value && i < s.size()) {
            // QuickJS lexes the next token before checking the delimiter.
            // A malformed number or string takes precedence over that check.
            const char16_t ch = peek();
            if (ch >= 128)
                failAt(i, "unexpected character");
            if (isQuoted() || ch == '-' || (ch >= '0' && ch <= '9') ||
                (extended && (ch == '+' || (ch == '.' && i + 1 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '9')))) {
                const auto start = i;
                readLeaf();
                i = start;
            }
        }
        switch (expected) {
        case Expected::Name: failAt(i, "expecting property name");
        case Expected::Colon: failAt(i, "expecting ':'");
        case Expected::ArrayEnd: failAt(i, "expecting ']'");
        case Expected::ObjectEnd: failAt(i, "expecting '}'");
        case Expected::End: failAt(i, "unexpected data at the end");
        case Expected::Value: failAt(i, unexpected(s.substr(i)));
        }
        std::terminate();
    }
    [[noreturn]] void badDigit() {
        if (i == s.size() || !peek())
            failAt(i, "Unexpected token '");
        const auto token = peek() >= 128 ? "\xef\xbf\xbd" : std::string(1, char(peek()));
        failAt(i, "Unexpected token '" + token + "'");
    }
    bool isQuoted() {
        return peek() == '"' || (extended && peek() == '\'');
    }
    template <class Emit> auto quoted(Emit emit) {
        if (!isQuoted())
            fail(Expected::Name);
        size_t opening = i;
        const auto delimiter = unit(s[i++]);
        // Leave unescaped names and values in the input. Materialize a
        // buffer only when backslash processing changes the spelling.
        const auto start = i;
        // Check whole runs without a branch per code unit. Stop before a
        // special character, then let the scalar loop handle the boundary.
        constexpr size_t width = 16 / sizeof(Char);
        while (s.size() - i >= width) {
            bool special = false;
            for (size_t j = 0; j < width; ++j) {
                const auto c = unit(s[i + j]);
                special |= c < 32 || c == '\\' || c == delimiter;
            }
            if (special)
                break;
            i += width;
        }
        while (i < s.size() && unit(s[i]) >= 32 && s[i] != '\\') {
            if (unit(s[i++]) == delimiter)
                return emit(s.substr(start, i - start - 1));
        }
        auto &out = decoded;
        if constexpr (std::is_same_v<Char, char16_t>)
            out.assign(s.substr(start, i - start));
        else {
            out.resize(i - start);
            std::transform(s.begin() + start, s.begin() + i, out.begin(), unit);
        }
        while (!take(delimiter)) {
            if (i == s.size())
                failAt(i, "Unexpected end of JSON input", opening);
            if (peek() < 32)
                failAt(i, "Bad control character in string literal");
            auto c = unit(s[i++]);
            if (c != '\\') {
                out += c;
                continue;
            }
            if (i == s.size())
                failAt(i, "Unexpected end of JSON input", opening);
            c = unit(s[i++]);
            if (c == delimiter) {
                out += c;
                continue;
            }
            switch (c) {
            case '\\':
            case '/':
                out += c;
                break;
            case 'b':
                out += 8;
                break;
            case 'f':
                out += 12;
                break;
            case 'n':
                out += 10;
                break;
            case 'r':
                out += 13;
                break;
            case 't':
                out += 9;
                break;
            case 'v':
                if constexpr (!extended)
                    failAt(i - 1, "Bad escaped character");
                out += 11;
                break;
            case '\n':
                if constexpr (!extended)
                    failAt(i - 1, "Bad escaped character");
                break;
            case 'u': {
                int n = 0;
                for (int j = 0; j < 4; j++) {
                    c = peek();
                    int d = c >= '0' && c <= '9'                 ? c - '0'
                            : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10
                                                                 : -1;
                    if (d < 0)
                        failAt(i, "Bad Unicode escape");
                    ++i;
                    n = n * 16 + d;
                }
                out += char16_t(n);
                break;
            }
            default:
                failAt(i - 1, "Bad escaped character");
            }
        }
        return emit(std::u16string_view(out));
    }
    std::string propertyName() {
        if constexpr (extended) {
            auto start = [](char16_t c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '$' || c == '_';
            };
            if (start(peek())) {
                const size_t first = i++;
                while (start(peek()) || (peek() >= '0' && peek() <= '9'))
                    ++i;
                return utf8(s.substr(first, i - first));
            }
        }
        return quoted([](auto name) {
            if constexpr (std::is_same_v<decltype(name), std::string_view>)
                return utf8FromLatin1(name);
            else
                return utf8(name);
        });
    }
    bool trailingComma(char16_t delimiter) {
        if constexpr (extended) {
            space();
            return peek() == delimiter;
        }
        return false;
    }
    bool literal(std::u16string_view text, bool signedNumber = false) {
        if constexpr (std::is_same_v<Char, char16_t>) {
            if (s.substr(i, text.size()) != text)
                return false;
        } else if (text.size() > s.size() - i || !std::equal(text.begin(), text.end(), s.begin() + i))
            return false;
        i += text.size();
        if (!signedNumber && compatibility && wordPart(peek()))
            failAt(i - text.size(), unexpected(s.substr(i - text.size())));
        return true;
    }
    bool digits() {
        size_t first = i;
        while (peek() >= '0' && peek() <= '9')
            ++i;
        return first != i;
    }
    Value value(int depth, JsonSnapshot *record) {
        if (depth == 64)
            return readDeepValue(record);
        space();
        size_t first = i;
        auto parsed = readValue(depth, record);
        if (record) {
            record->original = parsed;
            record->offset = uint32_t(first);
            record->length = uint32_t(i - first);
        }
        return parsed;
    }
    Value readValue(int depth, JsonSnapshot *record) {
        if (take('{')) {
            auto *o = vm.plain(vm.objectProto);
            auto *fields = record ? records->add(record) : nullptr;
            space();
            if (take('}'))
                return obj(o);
            // Collect a run of cached shape extensions before allocating
            // storage. Flush on any miss so duplicate keys and dictionary
            // transitions see exactly the fields parsed so far.
            Shape *layout = nullptr;
            auto flush = [&] {
                if (!layout)
                    return;
                const auto offset = o->elements.size();
                if (!offset)
                    o->elements.assign(allocations, fieldsBuffer.data(),
                                       fieldsBuffer.data() + layout->size);
                else
                    o->elements.append(allocations,
                                       std::span(fieldsBuffer).subspan(offset, layout->size - offset));
                o->setShape(layout);
                o->indexedFields |= layout->indexed;
                layout = nullptr;
            };
            do {
                space();
                auto *before = layout ? layout : o->shape();
                auto *slot = !fields && before && before->size < transitions.size()
                                 ? &transitions[before->size]
                                 : nullptr;
                // Cache an actual shape extension, never an overwrite.
                // The matched token includes its quotes and the colon.
                if (slot && slot->next && slot->next->parent == before &&
                    matchesSpelling(slot->spelling)) {
                    auto *next = slot->next;
                    i += slot->spelling.size();
                    space();
                    const auto start = peek();
                    if (start == '{' || start == '[' || depth == 63) {
                        const auto saved = fieldsBuffer;
                        const auto child = value(depth + 1, nullptr);
                        fieldsBuffer = saved;
                        fieldsBuffer[before->size] = child;
                    } else
                        fieldsBuffer[before->size] = readLeaf();
                    layout = next; // nested values can replace the slot
                } else {
                    flush();
                    const auto first = i;
                    auto key = propertyName();
                    space();
                    if (!take(':'))
                        fail(Expected::Colon);
                    const auto spelling = s.substr(first, i - first);
                    auto *child = fields ? fields->assign(key, records->keepFirst) : nullptr;
                    o->define(key, value(depth + 1, child));
                    if (slot && o->shape() && o->shape()->parent == before &&
                        (spelling.front() == '"' || spelling.front() == '\''))
                        *slot = {spelling, o->shape()};
                }
                space();
            } while (take(',') && !trailingComma('}'));
            if (!take('}'))
                fail(Expected::ObjectEnd);
            flush();
            return obj(o);
        }
        if (take('[')) {
            auto *a = vm.array().object();
            auto *elements = record ? records->add(record) : nullptr;
            space();
            if (take(']'))
                return obj(a);
            do {
                auto child = value(depth + 1, elements ? elements->append() : nullptr);
                a->elements.push_back(allocations, child);
                ++a->length;
                space();
            } while (take(',') && !trailingComma(']'));
            if (!take(']'))
                fail(Expected::ArrayEnd);
            a->elements.trimExcess();
            return obj(a);
        }
        return readLeaf();
    }
    Value readDeepValue(JsonSnapshot *record) {
        struct Container {
            Object *object;
            JsonSnapshot *record;
            char16_t close;
        };
        std::vector<Container> pending;
        std::vector<std::string> objectKeys;
        auto member = [&](Container &parent) -> JsonSnapshot * {
            space();
            if (parent.close == u']') {
                if (parent.record)
                    return parent.record->children->append();
                return nullptr;
            }
            auto &key = objectKeys.back();
            key = propertyName();
            space();
            if (!take(u':'))
                fail(Expected::Colon);
            return parent.record ? parent.record->children->assign(key, records->keepFirst) : nullptr;
        };
        for (;;) {
            space();
            const auto first = i;
            Value parsed;
            const auto opening = peek();
            if (opening == u'[' || opening == u'{') {
                ++i;
                const bool array = opening == u'[';
                const char16_t close = array ? u']' : u'}';
                parsed = array ? vm.array() : obj(vm.plain(vm.objectProto));
                if (record) {
                    record->original = parsed;
                    record->offset = uint32_t(first);
                    records->add(record);
                }
                space();
                if (!take(close)) {
                    pending.push_back({parsed.object(), record, close});
                    if (!array)
                        objectKeys.emplace_back();
                    record = member(pending.back());
                    continue;
                }
            } else {
                parsed = readLeaf();
            }
            if (record) {
                record->original = parsed;
                record->offset = uint32_t(first);
                record->length = uint32_t(i - first);
            }
            for (;;) {
                if (pending.empty())
                    return parsed;
                auto &parent = pending.back();
                if (parent.close == u']') {
                    parent.object->elements.push_back(allocations, parsed);
                    ++parent.object->length;
                } else {
                    parent.object->define(objectKeys.back(), parsed);
                }
                space();
                if (take(u',') && !trailingComma(parent.close)) {
                    record = member(parent);
                    break;
                }
                if (!take(parent.close))
                    fail(parent.close == u'}' ? Expected::ObjectEnd : Expected::ArrayEnd);
                parsed = obj(parent.object);
                if (parent.record)
                    parent.record->length = uint32_t(i - parent.record->offset);
                if (parent.close == u'}')
                    objectKeys.pop_back();
                else
                    parent.object->elements.trimExcess();
                pending.pop_back();
            }
        }
    }
    template <class Unit> Value leafString(std::basic_string_view<Unit> text) {
        if (text.size() < 2)
            return vm.copyString(text);
        // Sample the interior and suffix too. Common prefixes, separators
        // and unit suffixes otherwise evict all but one label in a column.
        uint32_t hash = text.size() + unit(text.front()) * 31 + unit(text[text.size() / 2]);
        if (text.size() >= 4) {
            uint32_t suffix;
            std::memcpy(&suffix, text.data() + text.size() - 4, sizeof(suffix));
            hash += (suffix * UINT32_C(2654435761)) >> 24;
            if (text.size() > 128) {
                // Descriptions often share a long tail and differ near
                // the start. Reuse this parse's bounded table for them.
                uint32_t prefix;
                std::memcpy(&prefix, text.data() + 2, sizeof(prefix));
                hash += (prefix * UINT32_C(2654435761)) >> 24;
            }
        } else {
            hash += unit(text.back());
        }
        auto &slot = strings[hash % strings.size()];
        if (slot && slot->equals(text))
            return Value::stringReference(slot);
        auto result = vm.copyString(text);
        slot = result.stringCell();
        return result;
    }
    Value readLeaf() {
        if (isQuoted()) {
            // Match the complete spelling including both delimiters. Only
            // the input view, never the reusable decoding buffer, is stable.
            if (lastDecoded && matchesSpelling(lastSpelling)) {
                i += lastSpelling.size();
                return Value::stringReference(lastDecoded);
            }
            const size_t start = i;
            auto value = quoted([&](auto text) { return leafString(text); });
            if (i - start > size_t(value.stringCell()->length) + 2 || i - start > 130) {
                lastSpelling = s.substr(start, i - start);
                lastDecoded = value.stringCell();
            }
            return value;
        }
        if (peek() == 't' && literal(u"true"))
            return Value::boolean(true);
        if (peek() == 'f' && literal(u"false"))
            return Value::boolean(false);
        if (peek() == 'n' && literal(u"null"))
            return Value::null();
        size_t first = i;
        bool negative = take('-');
        if constexpr (extended) {
            if (!negative)
                take('+');
            if (literal(u"Infinity", i != first))
                return Value::constant(negative ? -INFINITY : INFINITY);
            if (literal(u"NaN", i != first))
                return Value::constant(NAN);
            if (peek() == '0' && i + 1 < s.size()) {
                const auto prefix = s[i + 1] | 32;
                const int radix = prefix == 'x' ? 16 : prefix == 'o' ? 8 : prefix == 'b' ? 2 : 0;
                if (radix)
                    return readRadix(radix, negative);
            }
        }
        const size_t digitsBegin = i;
        uint64_t magnitude = 0;
        if (take('0')) {
            if (compatibility && peek() >= '0' && peek() <= '9')
                failAt(digitsBegin, "Unexpected number");
        } else if (peek() >= '1' && peek() <= '9') {
            // Accumulate while scanning. Only use this unsigned result
            // for short integers. Longer spellings are parsed below.
            do {
                magnitude = magnitude * 10 + unsigned(s[i++] - '0');
            } while (peek() >= '0' && peek() <= '9');
        } else if (!extended || peek() != '.' ||
                   (i == first && (i + 1 == s.size() || s[i + 1] < '0' || s[i + 1] > '9'))) {
            if (i != first)
                badDigit();
            fail(Expected::Value);
        }
        if (peek() != '.' && peek() != 'e' && peek() != 'E' && i - digitsBegin <= 15) {
            return Value::constant(negative ? -double(magnitude) : double(magnitude));
        }
        if (take('.') && !digits())
            failAt(i, "Unterminated fractional number");
        if (take('e') || take('E')) {
            if (!take('-'))
                take('+');
            if (!digits())
                failAt(i, "Exponent part is missing a number");
        }
        return Value::constant(parseDecimalNumber(s.substr(first, i - first)));
    }

    Value readRadix(int radix, bool negative) {
        i += 2;
        const size_t first = i;
        for (;;) {
            const auto digit = radixDigit(peek());
            if (digit < 0 || digit >= radix)
                break;
            ++i;
        }
        if (i == first)
            badDigit();
        const auto number = parseRadixNumber(s.substr(first, i - first), radix);
        return Value::constant(negative ? -number : number);
    }

  public:
    Reader(Machine &m, AllocationBudget &budget, View input, bool compatibility, bool raw = false)
        : vm(m), allocations(budget), s(input), compatibility(compatibility), raw(raw) {}
    Value parse(JsonRecords *snapshot = nullptr) {
        records = snapshot;
        auto v = value(0, records ? &records->root : nullptr);
        space();
        if (i != s.size())
            fail(Expected::End);
        return v;
    }
};
} // namespace

Value Machine::parseJsonText(std::u16string_view input) {
    return Reader<>(*this, heap.allocationBudget(), input, program.quickJSCompatibility).parse();
}
Value Machine::parseLatinJson(std::string_view input) {
    return Reader<false, char>(*this, heap.allocationBudget(), input, program.quickJSCompatibility)
        .parse();
}
Value Machine::parseJsonValue(String *source) {
    auto &cache = jsonArrayCache;
    const bool repeated = cache.source == source;
    if (repeated && cache.values)
        return makeSharedArray(*cache.values);

    std::u16string scratch;
    const auto bytes = source->latin1View();
    const Value parsed = bytes ? parseLatinJson(*bytes) : parseJsonText(source->view(scratch));
    if (!repeated) {
        if (parsed.is(Tag::Object) && parsed.object()->flavor == Flavor::Array && source->length <= 16384 &&
            parsed.object()->length >= 4 && parsed.object()->length <= 1024)
            cache = {source};
        return parsed;
    }
    if (cache.checked)
        return parsed;
    cache.checked = true;
    auto &elements = parsed.object()->elements;
    auto values = elements.view();
    if (std::none_of(values.begin(), values.end(), [](Value value) { return value.is(Tag::Object); })) {
        // Syntax and the immutable input identity already match. The array
        // instance is fresh and detaches its elements on the first write.
        cache.values = heap.make<LiteralValues>(std::vector<Value>(values.begin(), values.end()));
        elements.shareLiteral(cache.values->values, *cache.values);
    }
    return parsed;
}
Value Machine::makeRawJson(Value input) {
    auto string = stringValue(input);
    std::u16string scratch;
    auto source = string.stringCell()->view(scratch);
    auto allowed = [](char16_t c) {
        return (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'z') || c == u'"';
    };
    if (source.empty() || (!allowed(source.front()) && source.front() != u'-') ||
        !allowed(source.back()))
        error("SyntaxError", program.quickJSCompatibility ? "invalid rawJSON string" : "expected raw JSON primitive");
    Reader<>(*this, heap.allocationBudget(), source, program.quickJSCompatibility, true).parse();
    auto *raw = make(Flavor::RawJson, nullptr);
    raw->define("rawJSON", string, true, false, false);
    raw->extensible = false;
    return obj(raw);
}

Value Machine::parseJson(Value inputValue, Value transform, bool extended) {
    auto source = stringValue(inputValue);
    if (extended) {
        std::u16string scratch;
        return Reader<true>(*this, heap.allocationBudget(), source.stringCell()->view(scratch),
                            program.quickJSCompatibility).parse();
    }
    const bool callback = transform.is(Tag::Object) && transform.object()->callable();
    if (!callback)
        return parseJsonValue(source.stringCell());
    bool needsContext = true;
    if (auto *target = transform.object(); target->flavor == Flavor::Function && usesCurrentRealm(target)) {
        const auto &code = program.functions[target->functionIndex()];
        needsContext = code.needsArguments || code.restSlot >= 0 || code.parameterSlots.size() >= 3;
    }
    std::u16string scratch;
    std::u16string_view input;
    JsonRecords records(program.quickJSCompatibility);
    auto &snapshot = records.root;
    std::shared_ptr<const JsonPrimitiveArray> primitive;
    if (needsContext && jsonPrimitiveArray && jsonPrimitiveArray->input == source.stringCell())
        primitive = jsonPrimitiveArray;
    Value parsed;
    if (!needsContext)
        parsed = parseJsonValue(source.stringCell());
    else if (primitive) {
        std::array<Value, JsonPrimitiveArray::capacity> values;
        for (size_t i = 0; i < primitive->elements.size(); ++i)
            values[i] = primitive->elements[i].initial;
        parsed = array(std::span(values).first(primitive->elements.size()));
    } else {
        input = source.stringCell()->view(scratch);
        parsed = Reader<>(*this, heap.allocationBudget(), input, program.quickJSCompatibility).parse(&records);
        if (input.size() <= 1024 && parsed.is(Tag::Object) && parsed.object()->flavor == Flavor::Array) {
            const auto elements = snapshot.children->elements();
            if (elements.size() <= JsonPrimitiveArray::capacity &&
                std::none_of(elements.begin(), elements.end(), [](const auto &entry) { return entry.children != nullptr; })) {
                auto cache = std::make_shared<JsonPrimitiveArray>();
                cache->input = source.stringCell();
                cache->elements.reserve(elements.size());
                for (const auto &item : elements)
                    cache->elements.push_back({item.original, sliceString(source, item.offset, item.length, input)});
                jsonPrimitiveArray = primitive = std::move(cache);
            }
        }
    }
    auto holder = obj(plain(objectProto));
    holder.object()->define("", parsed);
    auto invoke = [&](Value parent, const std::string &key, Value value, Value sourceText) {
        Value args[] = {text(key), value, {}};
        if (needsContext) {
            auto *context = plain(objectProto);
            if (sourceText.is(Tag::String))
                context->define("source", sourceText);
            args[2] = obj(context);
        }
        return call(transform, parent, args);
    };
    auto update = [&](Value parent, const std::string &name, Value replacement, std::optional<uint64_t> index = {}) {
        auto *object = parent.object();
        if (replacement.is(Tag::Undefined)) {
            erase(parent, name, false);
        } else if (index && object->flavor == Flavor::Array && !object->dictionary() &&
                   *index < object->length && *index < object->elements.size() &&
                   !object->elements[*index].is(Tag::Empty)) {
            object->elements.edit(heap.allocationBudget())[*index] = replacement;
        } else {
            const auto yes = Value::boolean(true);
            applyDescriptor(object, name, {yes, yes, replacement, yes, Value::empty(), Value::empty()}, false);
        }
    };
    auto reviveValue = [&](Value base, const std::string &name, Value value, const JsonSnapshot *record) {
        Value original;
        if (needsContext && record && sameValue(record->original, value))
            original = sliceString(source, record->offset, record->length, input);
        return invoke(base, name, value, original);
    };
    auto walk = [&](Value base, const std::string &key, Value value, const JsonSnapshot *record) -> Value {
        if (!value.is(Tag::Object))
            return reviveValue(base, key, value, record);
        struct Visit {
            Value value;
            const JsonChildren *children;
            bool array;
            uint64_t next = 0, count;
            std::vector<std::string> fields;
        };
        std::vector<Visit> visits;
        auto descend = [&](Value target, const JsonSnapshot *original) {
            // A callback can insert a cycle into the object it is reviving.
            if (visits.size() == 32768)
                error("InternalError", "stack overflow");
            const bool array = isArray(target);
            auto fields = array ? std::vector<std::string>{} : keys(target.object());
            const auto count = array ? arrayLikeLength(target) : fields.size();
            const auto *children = original && sameValue(original->original, target) ? original->children : nullptr;
            visits.push_back({target, children, array, 0, count, std::move(fields)});
        };
        descend(value, record);
        for (;;) {
            auto &visit = visits.back();
            if (visit.next == visit.count) {
                if (visits.size() == 1)
                    return invoke(base, key, visit.value, {});
                const auto &parent = visits[visits.size() - 2];
                const auto index = parent.next - 1;
                auto name = parent.array ? std::to_string(index) : parent.fields[index];
                auto replacement = invoke(parent.value, name, visit.value, {});
                update(parent.value, name, replacement, parent.array ? std::optional{index} : std::nullopt);
                visits.pop_back();
                continue;
            }
            const auto index = visit.next++;
            Value item;
            const JsonSnapshot *original = nullptr;
            if (visit.array) {
                if (visit.children) {
                    const auto elements = visit.children->elements();
                    if (index < elements.size())
                        original = &elements[index];
                }
                item = getIndex(visit.value, Value::constant(double(index)));
            } else {
                const auto &name = visit.fields[index];
                if (visit.children)
                    original = visit.children->field(name);
                item = get(visit.value, name);
            }
            if (item.is(Tag::Object)) {
                descend(item, original);
            } else {
                auto name = visit.array ? std::to_string(index) : visit.fields[index];
                update(visit.value, name, reviveValue(visit.value, name, item, original),
                       visit.array ? std::optional{index} : std::nullopt);
            }
        }
    };
    if (primitive) {
        // Each parse owns a fresh array. Consult the current property during
        // traversal because an earlier callback can change subsequent items.
        for (size_t i = 0; i < primitive->elements.size(); ++i) {
            auto index = Value::constant(double(i));
            auto value = getIndex(parsed, index);
            const auto &sourceItem = primitive->elements[i];
            auto name = std::to_string(i);
            auto replacement = value.is(Tag::Object) ? walk(parsed, name, value, nullptr)
                               : invoke(parsed, name, value,
                                       needsContext && sameValue(value, sourceItem.initial) ? sourceItem.source : Value{});
            update(parsed, name, replacement, i);
        }
        return invoke(holder, "", parsed, {});
    }
    return walk(holder, "", parsed, needsContext ? &snapshot : nullptr);
}
} // namespace rockjs
