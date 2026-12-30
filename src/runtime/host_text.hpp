#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace rockjs {
inline bool isHostAscii(std::string_view bytes) {
    constexpr uint64_t highBits = UINT64_C(0x8080808080808080);
    while (bytes.size() >= 4 * sizeof(uint64_t)) {
        uint64_t words[4];
        std::memcpy(words, bytes.data(), sizeof(words));
        if ((words[0] | words[1] | words[2] | words[3]) & highBits)
            return false;
        bytes.remove_prefix(sizeof(words));
    }
    while (bytes.size() >= sizeof(uint64_t)) {
        uint64_t word;
        std::memcpy(&word, bytes.data(), sizeof(word));
        if (word & highBits)
            return false;
        bytes.remove_prefix(sizeof(word));
    }
    for (unsigned char byte : bytes)
        if (byte >= 128)
            return false;
    return true;
}

inline void appendHostPoint(std::u16string &text, char32_t point) {
    if (point > 0xffff) {
        point -= 0x10000;
        text.push_back(char16_t(0xd800 + (point >> 10)));
        point = 0xdc00 + (point & 0x3ff);
    }
    text.push_back(char16_t(point));
}

inline std::u16string decodeHostText(std::string_view bytes) {
    std::u16string result;
    auto continuation = [](uint8_t byte) { return (byte & 0xc0) == 0x80; };
    for (size_t at = 0; at < bytes.size();) {
        const auto first = uint8_t(bytes[at++]);
        if (first < 128) {
            result.push_back(char16_t(first));
            continue;
        }
        auto skipContinuations = [&] {
            while (at < bytes.size() && continuation(uint8_t(bytes[at])))
                ++at;
        };
        if (first < 0xc2 || first > 0xf4) {
            if (continuation(first)) {
                // Host decoding restarts after the next leading byte and its continuations.
                skipContinuations();
                if (at < bytes.size())
                    ++at;
            }
            skipContinuations();
            result.push_back(u'\ufffd');
            continue;
        }
        int extra = first >= 0xf0 ? 3 : first >= 0xe0 ? 2 : 1;
        const char32_t minimum = extra == 3 ? 0x10000 : extra == 2 ? 0x800 : 0x80;
        char32_t point = first & ((1u << (6 - extra)) - 1);
        while (extra && at < bytes.size() && continuation(uint8_t(bytes[at]))) {
            point = (point << 6) | (uint8_t(bytes[at++]) & 63);
            --extra;
        }
        if (extra || point < minimum || point > 0x10ffff) {
            skipContinuations();
            point = 0xfffd;
        }
        appendHostPoint(result, point);
    }
    return result;
}
} // namespace rockjs
