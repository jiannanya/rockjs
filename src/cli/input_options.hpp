#pragma once

#include "frontend/lexer.hpp"
#include <charconv>
#include <cmath>
#include <limits>
#include <string_view>

namespace rockjs::cli {
inline bool startsModule(std::string_view source, std::string_view filename) {
    const auto offset = source.find_first_not_of(" \t\r\n\v\f");
    if (offset == source.npos)
        return false;
    const auto lead = static_cast<unsigned char>(source[offset]);
    if (lead < 128 && lead != 'i' && lead != 'e' && lead != '/' && lead != '#')
        return false;
    rockjs::Lexer lexer(source, filename, true);
    const auto first = lexer.next(nullptr, nullptr);
    if (first.kind != rockjs::TokenKind::Word || first.escaped)
        return false;
    if (first.spelling() == "export")
        return true;
    if (first.spelling() != "import")
        return false;
    const auto next = lexer.next(&first, nullptr);
    return next.kind != rockjs::TokenKind::Punct || (next.spelling() != "(" && next.spelling() != ".");
}
inline bool parseStackSize(std::string_view amount, size_t &bytes) {
    if (amount.starts_with('+'))
        amount.remove_prefix(1);
    if (amount.empty())
        return false;
    auto suffixShift = [](std::string_view suffix) {
        if (suffix.empty() || suffix == "B" || suffix == "b")
            return 0;
        if (suffix.ends_with('B') || suffix.ends_with('b')) {
            suffix.remove_suffix(1);
            if (suffix.ends_with('i') || suffix.ends_with('I'))
                suffix.remove_suffix(1);
        }
        if (suffix.size() != 1)
            return -1;
        switch (suffix.front()) {
        case 'k': case 'K': return 10;
        case 'm': case 'M': return 20;
        case 'g': case 'G': return 30;
        default: return -1;
        }
    };
    const auto end = amount.data() + amount.size();
    if (amount.starts_with("0x") || amount.starts_with("0X")) {
        size_t value = 0;
        const auto parsed = std::from_chars(amount.data() + 2, end, value, 16);
        const auto shift = suffixShift({parsed.ptr, end});
        if (parsed.ec != std::errc{} || shift < 0 || value > (std::numeric_limits<size_t>::max() >> shift))
            return false;
        bytes = value << shift;
        return true;
    }
    double value = 0;
    const auto parsed = std::from_chars(amount.data(), end, value);
    const auto shift = suffixShift({parsed.ptr, end});
    if (parsed.ec != std::errc{} || shift < 0 || !(value >= 0))
        return false;
    value = std::ldexp(value, shift);
    if (value >= std::ldexp(1.0, std::numeric_limits<size_t>::digits))
        return false;
    bytes = size_t(value);
    return true;
}
} // namespace rockjs::cli
