#include "runtime/utf16.hpp"
#include "vm/machine.hpp"
#include <array>
#include <bit>
#include <cstring>
#include <type_traits>

namespace rockjs {
namespace {
constexpr std::u16string_view reserved = u";/?:@&=+$,#";
constexpr bool alphaNumeric(char32_t c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}
constexpr unsigned hexDigit(char16_t c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    c = char16_t(c | 0x20);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : 16;
}
struct EscapeEncoding {
    char text[3];
    uint8_t length;
};
constexpr std::string_view hex = "0123456789ABCDEF";
constexpr auto legacyEncoding = [] {
    std::array<EscapeEncoding, 256> table{};
    for (unsigned c = 0; c < table.size(); ++c) {
        constexpr std::string_view punctuation = "@*_+-./";
        if (alphaNumeric(c) || punctuation.find(char(c)) != punctuation.npos)
            table[c] = {{char(c)}, 1};
        else
            table[c] = {{'%', hex[c >> 4], hex[c & 15]}, 3};
    }
    return table;
}();
constexpr auto legacyHex = [] {
    std::array<uint8_t, 256> table{};
    for (unsigned c = 0; c < table.size(); ++c)
        table[c] = uint8_t(hexDigit(char16_t(c)));
    return table;
}();

template<class Char>
unsigned legacyDigit(Char c) {
    using Unit = std::make_unsigned_t<Char>;
    auto unit = Unit(c);
    if constexpr (sizeof(Char) > 1)
        if (unit > 255)
            return 16;
    return legacyHex[unit];
}

template<class Char>
unsigned legacyPercent(const Char *start, bool wide) {
    unsigned a = legacyDigit(start[0]), b = legacyDigit(start[1]);
    if (!wide)
        return (a | b) < 16 ? (a << 4) | b : 0x10000;
    unsigned c = legacyDigit(start[2]), d = legacyDigit(start[3]);
    return (a | b | c | d) < 16 ? (a << 12) | (b << 8) | (c << 4) | d : 0x10000;
}

template<class Char, class Out>
void legacyDecode(std::basic_string_view<Char> input, size_t &cursor, Out *output,
                  size_t &used, bool &changed) {
    using Unit = std::make_unsigned_t<Char>;
    while (cursor < input.size()) {
        if (input[cursor] == Char('%') && input.size() - cursor >= 3) {
            bool wide = input[cursor + 1] == Char('u');
            if (!wide || input.size() - cursor >= 6) {
                auto code = legacyPercent(input.data() + cursor + (wide ? 2 : 1), wide);
                if (code <= 0xffff) {
                    if constexpr (sizeof(Out) == 1)
                        if (code > 255)
                            return;
                    output[used++] = Out(code);
                    cursor += wide ? 6 : 3;
                    changed = true;
                    continue;
                }
            }
        }
        output[used++] = Out(Unit(input[cursor++]));
    }
}
} // namespace

Value Machine::legacyEscape(Native method, Value value) {
    const auto source = stringValue(value);
    // Coercion happens on every call. Entries hold only weak references, and
    // the collector clears them before reclaiming either string.
    auto *input = source.stringCell();
    auto &entry = legacyEscapes[(reinterpret_cast<uintptr_t>(input) >> 4) ^ unsigned(method)];
    if (entry.input == input && entry.method == method)
        return entry.result;
    auto transform = [&]<class Char>(std::basic_string_view<Char> input) -> Value {
        using Unit = std::make_unsigned_t<Char>;
        if (method == Native::Escape) {
            uint64_t size = 0;
            for (Unit c : input)
                size += c <= 255 ? legacyEncoding[c].length : 6;
            if (size == input.size())
                return source;
            if (size > String::maxLength)
                error("RangeError", "escaped string is too long");
            std::string output(size_t(size), '\0');
            char *next = output.data();
            for (Unit c : input) {
                if (c <= 255) {
                    auto encoded = legacyEncoding[c];
                    std::memcpy(next, encoded.text, encoded.length);
                    next += encoded.length;
                } else if constexpr (sizeof(Char) > 1) {
                    *next++ = '%';
                    *next++ = 'u';
                    *next++ = hex[c >> 12];
                    *next++ = hex[(c >> 8) & 15];
                    *next++ = hex[(c >> 4) & 15];
                    *next++ = hex[c & 15];
                }
            }
            return latin1String(std::move(output));
        }
        auto first = input.find(Char('%'));
        if (first == input.npos)
            return source;
        size_t cursor = first, used = first;
        bool changed = false;
        if constexpr (sizeof(Char) == 1) {
            std::string ascii(input.size(), '\0');
            std::memcpy(ascii.data(), input.data(), first);
            legacyDecode(input, cursor, ascii.data(), used, changed);
            if (cursor == input.size()) {
                if (!changed)
                    return source;
                if (used == 1)
                    return string(std::u16string(1, uint8_t(ascii.front())));
                ascii.resize(used);
                return latin1String(std::move(ascii));
            }
            std::u16string wide(used + input.size() - cursor, u'\0');
            for (size_t i = 0; i < used; ++i)
                wide[i] = uint8_t(ascii[i]);
            std::string().swap(ascii);
            legacyDecode(input, cursor, wide.data(), used, changed);
            wide.resize(used);
            return string(std::move(wide));
        } else {
            std::u16string wide(input.size(), u'\0');
            std::copy_n(input.begin(), first, wide.begin());
            legacyDecode(input, cursor, wide.data(), used, changed);
            wide.resize(used);
            return changed ? string(std::move(wide)) : source;
        }
    };
    Value result;
    if (auto latin = input->latin1View()) {
        result = transform(*latin);
    } else {
        std::u16string scratch;
        result = transform(input->view(scratch));
    }
    entry = {input, method, result};
    return result;
}

Value Machine::uriBuiltin(Native method, Value value) {
    bool preserveReserved = method == Native::EncodeURI || method == Native::DecodeURI;
    bool encode = method == Native::EncodeURI || method == Native::EncodeURIComponent;
    auto source = stringValue(value);
    std::u16string scratch;
    auto input = source.stringCell()->view(scratch);
    if (encode) {
        constexpr std::string_view hex = "0123456789ABCDEF";
        constexpr std::u16string_view unescaped = u"-_.!~*'()";
        std::string out;
        out.reserve(input.size());
        auto percent = [&](unsigned byte) {
            if (out.size() > String::maxLength - 3)
                error("RangeError", "encoded URI is too long");
            out += '%';
            out += hex[byte >> 4];
            out += hex[byte & 15];
        };
        for (size_t i = 0; i < input.size();) {
            char32_t c = utf16Point(input, i);
            i += c > 0xffff ? 2 : 1;
            if (c < 128) {
                if (alphaNumeric(c) || unescaped.find(char16_t(c)) != unescaped.npos ||
                    (preserveReserved && reserved.find(char16_t(c)) != reserved.npos)) {
                    if (out.size() == String::maxLength)
                        error("RangeError", "encoded URI is too long");
                    out += char(c);
                } else
                    percent(c);
                continue;
            }
            if (leadSurrogate(c) || trailSurrogate(c))
                error("URIError", "unpaired surrogate in URI");
            unsigned continuation = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
            constexpr unsigned prefix[] = {0, 0xc0, 0xe0, 0xf0};
            percent(prefix[continuation] | (c >> (6 * continuation)));
            while (continuation)
                percent(0x80 | ((c >> (6 * --continuation)) & 0x3f));
        }
        return latin1String(std::move(out));
    }
    if (input.find(u'%') == input.npos)
        return source;
    std::u16string out;
    out.reserve(input.size());
    size_t cursor = 0;
    auto octet = [&] {
        if (input.size() - cursor < 3 || input[cursor] != u'%')
            error("URIError", "incomplete percent escape");
        unsigned hi = hexDigit(input[cursor + 1]), lo = hexDigit(input[cursor + 2]);
        if (hi >= 16 || lo >= 16)
            error("URIError", "invalid percent escape");
        cursor += 3;
        return (hi << 4) | lo;
    };
    while (cursor < input.size()) {
        if (input[cursor] != '%') {
            out += input[cursor++];
            continue;
        }
        auto start = cursor;
        auto lead = octet();
        if (lead < 0x80) {
            if (preserveReserved && reserved.find(char16_t(lead)) != reserved.npos)
                out += input.substr(start, 3);
            else
                out += char16_t(lead);
            continue;
        }
        unsigned width = std::countl_one(uint8_t(lead));
        if (width < 2 || width > 4)
            error("URIError", "invalid UTF-8 lead byte");
        char32_t point = lead & (0x7f >> width);
        for (unsigned i = 1; i < width; ++i) {
            auto next = octet();
            if ((next & 0xc0) != 0x80)
                error("URIError", "invalid UTF-8 continuation byte");
            point = (point << 6) | (next & 0x3f);
        }
        constexpr char32_t low[] = {0, 0, 0x80, 0x800, 0x10000};
        if (point < low[width] || point > 0x10ffff || leadSurrogate(point) || trailSurrogate(point))
            error("URIError", "invalid Unicode code point in URI");
        if (point <= 0xffff)
            out += char16_t(point);
        else {
            point -= 0x10000;
            out += char16_t(0xd800 + (point >> 10));
            out += char16_t(0xdc00 + (point & 0x3ff));
        }
    }
    return string(std::move(out));
}
} // namespace rockjs
