#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace rockjs::detail {
// ASCII and Latin-1 are low-bit masks. Test entire blocks together, but
// stop at the first wide block to avoid scanning a long non-Latin string.
template <char16_t limit> inline bool fitsNarrowText(std::u16string_view text) {
    static_assert(limit == 127 || limit == 255);
    constexpr size_t block = 16;
    constexpr uint64_t mask = (0xffffu - limit) * UINT64_C(0x0001000100010001);
    while (text.size() >= block) {
        uint64_t lanes[4];
        static_assert(sizeof(lanes) == block * sizeof(char16_t));
        std::memcpy(lanes, text.data(), sizeof(lanes));
        if ((lanes[0] | lanes[1] | lanes[2] | lanes[3]) & mask)
            return false;
        text.remove_prefix(block);
    }
    return std::all_of(text.begin(), text.end(), [](char16_t c) { return c <= limit; });
}

// The caller already verified the range. Write each low byte to its final
// destination, including embedded zeros and bytes above signed CHAR_MAX.
inline void copyNarrowText(char *out, std::u16string_view text) {
    for (size_t i = 0; i < text.size(); ++i)
        out[i] = static_cast<char>(text[i]);
}
inline std::string narrowText(std::u16string_view text) {
    std::string output(text.size(), '\0');
    // Fixed blocks also let size-optimized lexer builds coalesce stores.
    auto *out = output.data();
    while (text.size() >= 16) {
        char bytes[16];
        copyNarrowText(bytes, text.substr(0, 16));
        std::memcpy(out, bytes, 16);
        out += 16;
        text.remove_prefix(16);
    }
    copyNarrowText(out, text);
    return output;
}
} // namespace rockjs::detail
