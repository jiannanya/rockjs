#include "vm/machine.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <type_traits>

namespace rockjs {
namespace {
bool useLatin(std::u16string_view text) {
    return text.size() > FlatStringStorage<char16_t>::inlineCapacity && canNarrowToLatin1(text);
}

template <class Left, class Right>
std::strong_ordering compareCodeUnits(Left left, Right right) {
    return std::lexicographical_compare_three_way(left.begin(), left.end(), right.begin(), right.end(),
        [](auto a, auto b) {
            return static_cast<std::make_unsigned_t<decltype(a)>>(a) <=>
                   static_cast<std::make_unsigned_t<decltype(b)>>(b);
        });
}
} // namespace

String::String(std::u16string source)
    : form(useLatin(source) ? Form::Latin : Form::Wide), latin1Known(form == Form::Latin), length(source.size()) {
    if (form == Form::Latin)
        std::construct_at(&latin, std::u16string_view(source));
    else
        std::construct_at(&wide, std::move(source));
}
String::String(std::u16string_view source)
    : form(useLatin(source) ? Form::Latin : Form::Wide), latin1Known(form == Form::Latin), length(source.size()) {
    if (form == Form::Latin)
        std::construct_at(&latin, std::u16string_view(source));
    else
        std::construct_at(&wide, source);
}
String::~String() {
    if (form == Form::Latin)
        latin.release(length);
    else if (form == Form::Wide)
        wide.release(length);
}
std::optional<std::string_view> String::latin1View() const {
    auto *base = form == Form::Slice ? slice.base : this;
    if (auto view = base->flatLatin())
        return view->substr(form == Form::Slice ? slice.offset : 0, length);
    return {};
}
bool String::fitsLatin1() const {
    if (latin1Known)
        return true;
    // Short wide strings already fit inline.
    return form == Form::Wide && length <= FlatStringStorage<char16_t>::inlineCapacity &&
           std::ranges::all_of(wide.view(length), [](char16_t unit) { return unit <= 255; });
}
std::optional<std::string_view> String::latin1View(std::string &scratch) {
    if (latin1Known && (form == Form::Rope || form == Form::Repeat)) {
        if (length >= 256) {
            // A large rope can share long slices with many other strings.
            copyText(scratch);
            return scratch;
        }
        std::string bytes;
        copyText(bytes);
        const FlatStringStorage<char> replacement(std::move(bytes));
        std::construct_at(&latin, replacement);
        form = Form::Latin;
    }
    return latin1View();
}
std::string_view String::retainLatin1(std::string &scratch) {
    assert((form == Form::Rope || form == Form::Repeat) && latin1Known && scratch.size() == length);
    const FlatStringStorage<char> replacement(std::move(scratch));
    std::construct_at(&latin, replacement);
    scratch.clear();
    form = Form::Latin;
    return latin.view(length);
}
std::optional<std::string_view> String::asciiView() const {
    auto view = latin1View();
    if (view && (asciiKnown || form == Form::BorrowedAscii ||
                 (form == Form::Slice && slice.base->form == Form::BorrowedAscii) ||
                 std::all_of(view->begin(), view->end(), [](unsigned char c) { return c < 128; }))) {
        if (!asciiKnown)
            asciiKnown = true;
        return view;
    }
    return {};
}
void String::ensureBacking() {
    if (form == Form::Rope || form == Form::Repeat)
        flatten();
}
char16_t String::codeUnitAt(size_t offset) {
    assert(offset < length);
    auto *node = this;
    unsigned depth = 0;
    while (true) {
        switch (node->form) {
        case Form::Wide:
            return node->wide.view(node->length)[offset];
        case Form::Latin:
            return static_cast<unsigned char>(node->latin.view(node->length)[offset]);
        case Form::BorrowedAscii:
            return static_cast<unsigned char>(node->borrowedAscii[offset]);
        case Form::Slice:
            offset += node->slice.offset;
            node = node->slice.base;
            break;
        case Form::Repeat:
            node = node->repeated;
            offset %= node->length;
            break;
        case Form::Rope: {
            // Bound repeated indexing in deep, unbalanced ropes.
            constexpr unsigned maxDirectDepth = 16;
            if (++depth > maxDirectDepth)
                return node->flatten()[offset];
            auto *left = node->rope.left;
            if (offset < left->length) {
                node = left;
            } else {
                offset -= left->length;
                node = node->rope.right;
            }
            break;
        }
        }
    }
}
void String::copyRange(size_t offset, size_t count, char16_t *out) {
    if (!count)
        return;
    if (count == 1) {
        *out = codeUnitAt(offset);
        return;
    }
    auto *base = this;
    if (form == Form::Slice) {
        base = slice.base;
        offset += slice.offset;
    }
    if (auto view = base->flatLatin()) {
        for (unsigned char c : view->substr(offset, count))
            *out++ = c;
    } else if (base->form == Form::Repeat) {
        auto *piece = base->repeated;
        const size_t start = offset % piece->length;
        const size_t period = std::min(count, size_t(piece->length));
        const size_t first = std::min(period, piece->length - start);
        piece->copyRange(start, first, out);
        if (first != period)
            piece->copyRange(0, period - first, out + first);
        for (size_t written = period; written < count;) {
            const auto length = std::min(written, count - written);
            std::copy_n(out, length, out + written);
            written += length;
        }
    } else {
        base->view().copy(out, count, offset);
    }
}
bool String::equals(std::u16string_view other) {
    if (length != other.size())
        return false;
    if (auto view = latin1View())
        return std::equal(view->begin(), view->end(), other.begin(),
                          [](unsigned char a, char16_t b) { return a == b; });
    // UTF-16 equality needs no lexicographical ordering. Compare the
    // underlying code units in bulk, including any embedded nulls.
    const auto units = form == Form::Wide ? wide.view(length) : view();
    return !length || std::memcmp(units.data(), other.data(), length * sizeof(char16_t)) == 0;
}
bool String::equals(std::string_view other) {
    if (length != other.size())
        return false;
    if (auto narrow = latin1View())
        return *narrow == other;
    return std::ranges::equal(view(), other,
                              [](char16_t a, unsigned char b) { return a == b; });
}
uint32_t String::hashCodeUnits() {
    if (cachedHash)
        return cachedHash;
    uint32_t hash = UINT32_C(2166136261);
    auto add = [&](auto units) {
        for (auto unit : units)
            hash = (hash ^ uint32_t(static_cast<std::make_unsigned_t<decltype(unit)>>(unit))) * UINT32_C(16777619);
    };
    if (auto text = flatWide())
        add(*text);
    else {
        std::string latin;
        if (auto narrow = latin1View(latin))
            add(*narrow);
        else {
            std::u16string scratch;
            add(view(scratch));
        }
    }
    hash &= hashMask;
    return cachedHash = hash ? hash : 1;
}

std::strong_ordering String::compare(String &other) {
    if (this == &other)
        return std::strong_ordering::equal;
    if (form == Form::Wide && other.form == Form::Wide)
        return wide.view(length) <=> other.wide.view(other.length);
    const auto left = latin1View();
    const auto right = other.latin1View();
    if (left && right)
        return *left <=> *right;
    if (left)
        return compareCodeUnits(*left, other.view());
    if (right)
        return compareCodeUnits(view(), *right);
    return view() <=> other.view();
}
String::String(String *base, size_t start, size_t size)
    : form(Form::Slice), latin1Known(base->latin1Known), length(size), slice{base, start} {
    if (base->form == Form::Slice)
        slice = {base->slice.base, base->slice.offset + start};
}
String::String(String *base, size_t copies)
    : form(Form::Repeat), latin1Known(base->fitsLatin1()), length(base->length * copies),
      repeated(base->form == Form::Repeat ? base->repeated : base) {
    assert(base->length && copies > 1 && copies <= maxLength / base->length);
}
size_t String::backingLength() const {
    return form == Form::Slice ? slice.base->length : length;
}
void String::trace(Marker &marker) const {
    if (form == Form::Rope) {
        marker.mark(rope.left);
        marker.mark(rope.right);
    } else if (form == Form::Slice)
        marker.mark(slice.base);
    else if (form == Form::Repeat)
        marker.mark(repeated);
}
std::u16string_view String::view() {
    if (form == Form::Slice)
        return slice.base->flatten().substr(slice.offset, length);
    return flatten();
}
std::u16string_view String::view(std::u16string &scratch) {
    if (form == Form::Wide)
        return wide.view(length);
    if (form == Form::Slice && slice.base->form == Form::Wide)
        return slice.base->wide.view(slice.base->length).substr(slice.offset, length);
    if (length < 256 && (form == Form::Rope || form == Form::Repeat))
        return view();
    copyText(scratch);
    return scratch;
}
template <class Unit> void String::copyText(std::basic_string<Unit> &result) {
    if (activeAccount && length > result.capacity()) [[unlikely]]
        activeAccount->checkAvailable(size_t(length) * sizeof(Unit));
    result.clear();
    result.reserve(length);
    appendText(result);
}
template <class Unit> void String::appendText(std::basic_string<Unit> &result) {
    std::array<String *, 8> pending;
    size_t depth = 0;
    std::vector<String *> overflow;
    auto *node = this;
    for (;;) {
        while (node->form == Form::Rope) {
            if (depth < pending.size())
                pending[depth++] = node->rope.right;
            else
                overflow.push_back(node->rope.right);
            node = node->rope.left;
        }
        size_t offset = 0, count = node->length;
        if (node->form == Form::Slice) {
            offset = node->slice.offset;
            node = node->slice.base;
        }
        if (node->form == Form::Repeat) {
            const auto start = result.size();
            node->repeated->appendText(result);
            for (size_t written = result.size() - start; written < count;) {
                const auto length = std::min(written, count - written);
                result.append(result, start, length);
                written += length;
            }
        } else if (auto narrow = node->flatLatin()) {
            const auto selected = narrow->substr(offset, count);
            if constexpr (sizeof(Unit) == 1)
                result.append(selected);
            else
                for (unsigned char c : selected)
                    result.push_back(c);
        } else {
            const auto selected = node->wide.view(node->length).substr(offset, count);
            if constexpr (sizeof(Unit) == 1)
                for (auto c : selected)
                    result.push_back(char(c));
            else
                result.append(selected);
        }
        if (!overflow.empty()) {
            node = overflow.back();
            overflow.pop_back();
        } else if (depth) {
            node = pending[--depth];
        } else {
            break;
        }
    }
}
std::u16string_view String::flatten() {
    if (form != Form::Wide) {
        std::u16string result;
        copyText(result);
        const FlatStringStorage<char16_t> replacement(std::move(result));
        if (form == Form::Latin)
            latin.release(length);
        std::construct_at(&wide, replacement);
        form = Form::Wide;
    }
    return wide.view(length);
}

template <class Char> Value Machine::internShortString(std::basic_string_view<Char> text) {
    if (text.empty())
        return string({});
    if (text.size() == 1)
        return string(std::u16string(1, static_cast<std::make_unsigned_t<Char>>(text.front())));
    if (shortStrings.empty() ||
        (shortStringCount * 4 >= shortStrings.size() * 3 && shortStrings.size() < maxShortStrings)) {
        // A weak cache can discard its old entries on growth without widening compact strings.
        shortStrings.assign(shortStrings.empty() ? 128 : shortStrings.size() * 2, nullptr);
        shortStringCount = 0;
    }
    // A collection can leave a hole before a live entry. Search past
    // holes for repeated labels, but keep misses cheap in a unique stream.
    const auto mask = shortStrings.size() - 1;
    const auto first = std::hash<std::basic_string_view<Char>>{}(text)&mask;
    size_t slot = first;
    bool haveRoom = false;
    for (size_t probe = 0; probe < 4; ++probe) {
        size_t index = (first + probe) & mask;
        if (auto *entry = shortStrings[index]) {
            if (entry->length == text.size() && entry->equals(text)) {
                reusedShortString = true;
                return Value::stringReference(entry);
            }
        } else if (!haveRoom) {
            haveRoom = true;
            slot = index;
            if (!reusedShortString && shortStrings.size() == maxShortStrings)
                break;
        }
    }
    auto value = copyString(text);
    shortStringCount += haveRoom;
    shortStrings[slot] = value.stringCell();
    return value;
}
Value Machine::shortString(std::u16string_view text) {
    return internShortString(text);
}
Value Machine::shortLatinString(std::string_view text) {
    return internShortString(text);
}

Value Machine::sliceString(Value source, size_t first, size_t count, std::u16string_view input) {
    auto *base = source.stringCell();
    if (count == base->length)
        return source;
    // Copy small captures so holding a few characters cannot retain a large input.
    if (count < 32) {
        if (!input.empty())
            return shortString(input.substr(first, count));
        char16_t units[32];
        base->copyRange(first, count, units);
        return shortString({units, count});
    }
    if (count < base->backingLength() / 4) {
        if (auto bytes = base->latin1View())
            return latin1String(std::string(bytes->substr(first, count)));
        if (!input.empty())
            return string(std::u16string(input.substr(first, count)));
        std::u16string units(count, 0);
        base->copyRange(first, count, units.data());
        return string(std::move(units));
    }
    base->ensureBacking();
    return Value::stringReference(heap.makeString(base, first, count));
}

// A primitive addition immediately followed by "+ literal" can write its
// short result once. The instruction stream stays intact for branches into
// the second addition. Object conversions always take the ordinary path.
Value Machine::addString(Value left, Value right, const Code &code, int &ip) {
    const auto &ops = code.instructions;
    if (size_t(ip) + 1 < ops.size() && ops[ip].op == Op::String && ops[ip + 1].op == Op::Add && !stats &&
        !stopAgent) {
        constexpr size_t capacity = 96;
        auto *prefix = left.stringCell();
        auto *middle = right.is(Tag::String) ? right.stringCell() : nullptr;
        const size_t size = prefix->length + (middle ? middle->length : 0);
        if (size <= capacity && program.strings[ops[ip].a].size() <= capacity) {
            auto *suffix = literal(ops[ip].a).stringCell();
            NumberTextBuffer decimal;
            auto digits = middle ? std::string_view{} : numberText(right.asNumber(), decimal);
            const auto length = size + digits.size() + suffix->length;
            if (length <= capacity) {
                ip += 2;
                const auto a = prefix->latin1View();
                const auto b = middle ? middle->latin1View() : std::optional(digits);
                const auto c = suffix->latin1View();
                if (a && b && c) {
                    char out[capacity];
                    auto *p = std::copy(a->begin(), a->end(), out);
                    p = std::copy(b->begin(), b->end(), p);
                    std::copy(c->begin(), c->end(), p);
                    return shortLatinString({out, length});
                }
                char16_t out[capacity];
                prefix->copyRange(0, prefix->length, out);
                if (middle)
                    middle->copyRange(0, middle->length, out + prefix->length);
                else
                    std::copy(digits.begin(), digits.end(), out + prefix->length);
                suffix->copyRange(0, suffix->length, out + length - suffix->length);
                return shortString({out, length});
            }
        }
    }
    return right.is(Tag::String) ? concatenate(left, right)
                                 : concatenateNumber(left, right.asNumber(), true);
}

Value Machine::concatenate(Value a, Value b) {
    auto *left = a.stringCell(), *right = b.stringCell();
    if (!left->length)
        return b;
    if (!right->length)
        return a;
    if (right->length > String::maxLength || left->length > String::maxLength - right->length)
        error("RangeError", "invalid string length");
    auto hash =
        (reinterpret_cast<uintptr_t>(left) >> 4) * 31 + (reinterpret_cast<uintptr_t>(right) >> 4);
    auto &cached = concatenations[hash];
    if (cached.left == left && cached.right == right)
        return Value::stringReference(cached.result);
    Value result;
    if (left->length + right->length <= 96) {
        const auto lhs = left->latin1View();
        const auto rhs = right->latin1View();
        if (lhs && rhs) {
            char joined[96];
            auto *next = std::copy(lhs->begin(), lhs->end(), joined);
            std::copy(rhs->begin(), rhs->end(), next);
            result = shortLatinString({joined, left->length + right->length});
        } else {
            char16_t joined[96];
            left->copyRange(0, left->length, joined);
            right->copyRange(0, right->length, joined + left->length);
            result = shortString({joined, left->length + right->length});
        }
    } else if (left == right)
        result = Value::stringReference(heap.makeRepeatedString(left, 2));
    else
        result = Value::stringReference(heap.makeString(left, right));
    cached = {left, right, result.stringCell()};
    return result;
}

Value Machine::concatenateNumber(Value text, double number, bool suffix) {
    auto *string = text.stringCell();
    constexpr size_t textCapacity = 48;
    if (string->length && string->length <= textCapacity) {
        // Formatting into the final short result avoids pinning a heap
        // string for every small integer in a list of labels.
        NumberTextBuffer decimal;
        const auto digits = numberText(number, decimal);
        const auto units = size_t(string->length);
        const auto length = units + digits.size();
        if (auto bytes = string->latin1View()) {
            char joined[textCapacity + std::tuple_size_v<NumberTextBuffer>];
            std::copy(bytes->begin(), bytes->end(), joined + (suffix ? 0 : digits.size()));
            std::copy(digits.begin(), digits.end(), joined + (suffix ? units : 0));
            return shortLatinString({joined, length});
        }
        char16_t joined[textCapacity + std::tuple_size_v<NumberTextBuffer>];
        string->copyRange(0, units, joined + (suffix ? 0 : digits.size()));
        std::copy(digits.begin(), digits.end(), joined + (suffix ? units : 0));
        return shortString({joined, length});
    }
    auto converted = stringValue(Value::number(number, heap));
    return suffix ? concatenate(text, converted) : concatenate(converted, text);
}
} // namespace rockjs
