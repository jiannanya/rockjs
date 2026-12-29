#include "frontend/lexer.hpp"
#include "runtime/string_case.hpp"
#include "runtime/unicode_normalization.hpp"
#include "runtime/utf16.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>
namespace rockjs {
using N = Native;
namespace {
int compareCanonical(String *left, String *right) {
    if (left == right)
        return 0;
    auto first = left->latin1View(), second = right->latin1View();
    if (first && second) {
        auto [a, b] = std::mismatch(first->begin(), first->end(), second->begin(), second->end());
        if (a == first->end())
            return b == second->end() ? 0 : -1;
        if (b == second->end())
            return 1;
        return int(static_cast<unsigned char>(*a)) - int(static_cast<unsigned char>(*b));
    }
    std::u16string firstStorage, secondStorage;
    auto a = left->view(firstStorage), b = right->view(secondStorage);
    auto normalizedA = normalizeUnicode(a, NormalizationForm::NFC);
    auto normalizedB = normalizeUnicode(b, NormalizationForm::NFC);
    if (normalizedA)
        a = *normalizedA;
    if (normalizedB)
        b = *normalizedB;
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        auto x = utf16Point(a, i), y = utf16Point(b, j);
        if (x != y)
            return int(x) - int(y);
        i += x > 0xffff ? 2 : 1;
        j += y > 0xffff ? 2 : 1;
    }
    return int(i < a.size()) - int(j < b.size());
}
} // namespace
Value Machine::stringCharCode(String *string, double index) {
    index = std::isnan(index) ? 0. : std::trunc(index);
    if (index < 0 || index >= string->length)
        return Value::constant(NAN);
    return Value::number(string->codeUnitAt(size_t(index)));
}
Value Machine::padString(Value source, double requested, Value fillerValue, bool prefix) {
    auto *input = source.stringCell();
    const double width = std::trunc(requested);
    if (!(width > input->length))
        return source;
    auto *filler = (fillerValue.is(Tag::Undefined) ? text(" ") : stringValue(fillerValue)).stringCell();
    if (!filler->length)
        return source;
    if (width > String::maxLength)
        error("RangeError", "invalid string length");

    const auto total = size_t(width), needed = total - input->length;
    const auto initial = std::min(needed, size_t(filler->length));
    if (total <= stackPaddingUnits) {
        char16_t buffer[stackPaddingUnits];
        auto *pad = buffer + (prefix ? 0 : input->length);
        filler->copyRange(0, initial, pad);
        for (size_t written = initial; written < needed;) {
            const auto count = std::min(written, needed - written);
            std::copy_n(pad, count, pad + written);
            written += count;
        }
        input->copyRange(0, input->length, buffer + (prefix ? needed : 0));
        return shortString({buffer, total});
    }
    std::u16string pad(initial, u'\0');
    pad.reserve(needed);
    filler->copyRange(0, initial, pad.data());
    while (pad.size() < needed)
        pad.append(pad, 0, std::min(pad.size(), needed - pad.size()));
    const auto backing = string(std::move(pad));
    return prefix ? concatenate(backing, source) : concatenate(source, backing);
}

Value Machine::stringBuiltin(Native n, Value self, std::span<const Value> args) {
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto integer = [&](Value v) {
        double d = number(v);
        return std::isnan(d) ? 0. : std::trunc(d);
    };
    auto offset = [&](Value v, uint32_t len) {
        double d = integer(v);
        return uint32_t(std::clamp(d < 0 ? len + d : d, 0., double(len)));
    };
    switch (n) {
    case N::StrLocaleCompare: {
        if (self.nullish())
            error("TypeError", "invalid string receiver");
        auto left = stringValue(self);
        auto right = stringValue(arg(0));
        return Value::number(compareCanonical(left.stringCell(), right.stringCell()));
    }
    case N::StrNormalize: {
        if (self.nullish())
            error("TypeError", "invalid string receiver");
        auto source = stringValue(self);
        auto form = NormalizationForm::NFC;
        auto argument = arg(0);
        if (!argument.is(Tag::Undefined)) {
            auto name = toString(argument);
            if (name == u"NFD")
                form = NormalizationForm::NFD;
            else if (name == u"NFKC")
                form = NormalizationForm::NFKC;
            else if (name == u"NFKD")
                form = NormalizationForm::NFKD;
            else if (name != u"NFC")
                error("RangeError", "invalid normalization form");
        }
        if ((form == NormalizationForm::NFC && source.stringCell()->latin1View()) ||
            source.stringCell()->asciiView())
            return source;
        std::u16string scratch;
        auto normalized = normalizeUnicode(source.stringCell()->view(scratch), form);
        return normalized ? string(std::move(*normalized)) : source;
    }
    case N::StrLastIndex:
    case N::StrConcat:
    case N::StrAt:
    case N::CodePoint:
    case N::PadStart:
    case N::PadEnd:
    case N::TrimStart:
    case N::TrimEnd:
    case N::IsWellFormed:
    case N::ToWellFormed:
    case N::Starts:
    case N::Ends:
    case N::Includes:
    case N::Substring:
    case N::Substr:
    case N::StrIndex:
    case N::CharAt:
    case N::CharCode:
    case N::StrSlice:
    case N::Repeat:
    case N::Upper:
    case N::Lower:
    case N::Trim: {
        if (self.nullish())
            error("TypeError", "invalid string receiver");
        auto source = stringValue(self);
        if (n == N::StrConcat) {
            for (auto v : args)
                source = concatenate(source, stringValue(v));
            return source;
        }
        auto len = source.stringCell()->length;
        if (n == N::Substr) {
            auto start = offset(arg(0), len);
            auto count = arg(1).is(Tag::Undefined)
                             ? len - start
                             : uint32_t(std::clamp(integer(arg(1)), 0., double(len - start)));
            return sliceString(source, start, count);
        }
        if (n == N::Substring) {
            auto a = uint32_t(std::clamp(integer(arg(0)), 0., double(len))),
                 b = arg(1).is(Tag::Undefined)
                         ? len
                         : uint32_t(std::clamp(integer(arg(1)), 0., double(len)));
            return sliceString(source, std::min(a, b), a > b ? a - b : b - a);
        }
        if (n == N::StrSlice) {
            auto start = offset(arg(0), len),
                 end = arg(1).is(Tag::Undefined) ? len : offset(arg(1), len);
            return sliceString(source, start, end > start ? end - start : 0);
        }
        if (n == N::CharCode)
            return stringCharCode(source.stringCell(), number(arg(0)));
        if (n == N::CharAt) {
            double i = integer(arg(0));
            if (i < 0 || i >= len)
                return text("");
            return sliceString(source, size_t(i), 1);
        }
        if (n == N::PadStart || n == N::PadEnd)
            return padString(source, number(arg(0)), arg(1), n == N::PadStart);
        if (n == N::StrAt || n == N::CodePoint) {
            double pos = integer(arg(0));
            if (n == N::StrAt && pos < 0)
                pos += len;
            if (pos < 0 || pos >= len)
                return {};
            const auto i = size_t(pos);
            if (n == N::StrAt)
                return sliceString(source, i, 1);
            auto *text = source.stringCell();
            uint32_t c = text->codeUnitAt(i);
            if (c >= 0xd800 && c <= 0xdbff && i + 1 < len) {
                const auto next = text->codeUnitAt(i + 1);
                if (next >= 0xdc00 && next <= 0xdfff)
                    c = 0x10000 + ((c - 0xd800) << 10) + (next - 0xdc00);
            }
            return Value::number(c);
        }
        if (n == N::Repeat) {
            const double count = integer(arg(0));
            if (!std::isfinite(count) || count < 0 || len * count > String::maxLength)
                error("RangeError", "invalid repeat count");
            if (!len || count == 0)
                return text("");
            if (count == 1)
                return source;
            const auto units = len * size_t(count);
            char16_t joined[96];
            if (units > std::size(joined))
                return Value::stringReference(heap.makeRepeatedString(source.stringCell(), size_t(count)));
            source.stringCell()->copyRange(0, len, joined);
            for (size_t written = len; written < units;) {
                const auto length = std::min(written, units - written);
                std::copy_n(joined, length, joined + written);
                written += length;
            }
            return shortString({joined, units});
        }
        auto s = source.stringCell()->view();
        if (n == N::StrLastIndex) {
            auto needle = toString(arg(0));
            double pos = number(arg(1));
            size_t start = std::isnan(pos) ? len : size_t(std::clamp(std::trunc(pos), 0., double(len)));
            auto at = s.rfind(needle, start);
            return Value::constant(at == s.npos ? -1. : double(at));
        }
        if (n == N::TrimStart || n == N::TrimEnd) {
            size_t l = 0, r = len;
            if (n == N::TrimStart)
                while (l < r && jsWhitespace(s[l]))
                    ++l;
            else
                while (r > l && jsWhitespace(s[r - 1]))
                    --r;
            return sliceString(source, l, r - l);
        }
        if (n == N::IsWellFormed || n == N::ToWellFormed) {
            std::u16string out;
            bool valid = true;
            for (size_t i = 0; i < len; ++i) {
                char16_t c = s[i];
                if (c < 0xd800 || c > 0xdfff)
                    continue;
                if (c <= 0xdbff && i + 1 < len && s[i + 1] >= 0xdc00 && s[i + 1] <= 0xdfff) {
                    ++i;
                    continue;
                }
                if (n == N::IsWellFormed)
                    return Value::boolean(false);
                if (valid) {
                    out = s;
                    valid = false;
                }
                out[i] = 0xfffd;
            }
            return n == N::IsWellFormed ? Value::boolean(valid)
                   : valid              ? source
                                        : string(std::move(out));
        }
        if (n == N::Starts || n == N::Ends || n == N::Includes) {
            if (isRegExp(arg(0)))
                error("TypeError", "expected string");
            auto needle = toString(arg(0));
            auto pos = n == N::Ends && arg(1).is(Tag::Undefined)
                           ? size_t(len)
                           : size_t(std::clamp(integer(arg(1)), 0., double(len)));
            if (n == N::Starts)
                return Value::boolean(s.compare(pos, needle.size(), needle) == 0);
            if (n == N::Ends)
                return Value::boolean(pos >= needle.size() &&
                                      s.compare(pos - needle.size(), needle.size(), needle) == 0);
            return Value::boolean(s.find(needle, pos) != s.npos);
        }
        if (n == N::StrIndex) {
            auto needle = toString(arg(0));
            auto pos = s.find(needle, size_t(std::clamp(integer(arg(1)), 0., double(len))));
            return Value::constant(pos == s.npos ? -1 : double(pos));
        }
        if (n == N::Trim) {
            size_t l = 0, r = len;
            while (l < r && jsWhitespace(s[l]))
                ++l;
            while (r > l && jsWhitespace(s[r - 1]))
                --r;
            return sliceString(source, l, r - l);
        }
        return string(convertStringCase(s, n == N::Upper));
    }
    default:
        error("TypeError", "invalid builtin");
    }
}
} // namespace rockjs
