#pragma once
#include <string_view>

namespace rockjs {
inline bool leadSurrogate(char32_t c) {
    return c >= 0xd800 && c <= 0xdbff;
}
inline bool trailSurrogate(char32_t c) {
    return c >= 0xdc00 && c <= 0xdfff;
}
inline char32_t combineSurrogates(char32_t high, char32_t low) {
    return 0x10000 + ((high - 0xd800) << 10) + low - 0xdc00;
}
inline char32_t utf16Point(std::u16string_view text, size_t at) {
    char32_t c = text[at];
    if (leadSurrogate(c) && at + 1 < text.size() && trailSurrogate(text[at + 1]))
        return combineSurrogates(c, text[at + 1]);
    return c;
}
inline size_t advanceStringIndex(std::u16string_view text, size_t at, bool unicode) {
    return at + (unicode && at < text.size() && utf16Point(text, at) > 0xffff ? 2 : 1);
}
} // namespace rockjs
