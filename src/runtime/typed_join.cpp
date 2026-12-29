#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <bit>
#include <charconv>
#include <cstring>

namespace rockjs {
namespace {
std::string_view elementText(ElementType type, const std::byte *p, NumberTextBuffer &text) {
    auto *first = text.data(), *last = first + text.size();
    if (type <= ElementType::U32) {
        const auto n = int64_t(decodeElement(type, p));
        return {first, std::to_chars(first, last, n).ptr};
    }
    if (type <= ElementType::F16)
        return numberText(decodeElement(type, p), text);
    // Both BigInt view types have a fixed width. Decimal formatting needs
    // at most twenty characters and never needs a heap integer.
    uint64_t word;
    std::memcpy(&word, p, sizeof(word));
    const auto digits = type == ElementType::BigI64
                            ? std::to_chars(first, last, std::bit_cast<int64_t>(word))
                            : std::to_chars(first, last, word);
    return {first, digits.ptr};
}
} // namespace

Value Machine::joinTypedElements(const TypedView &view, uint32_t length, std::u16string_view separator) {
    if (!length)
        return string({});
    if (length == 1)
        separator = {};
    // Converting the separator may have detached or shrunk the source.
    // Missing indices contribute an empty field but keep their separators.
    const auto live = std::min(length, view.length());
    const auto &input = payload<BufferObject>(view.buffer).local();
    const auto width = elementSize(view.type);
    const auto separators = uint64_t(length - 1) * separator.size();
    if (separators + live > String::maxLength)
        error("RangeError", "invalid string length");
    auto render = [&](auto &out, auto delimiter) {
        out.reserve(std::min<uint64_t>(separators + uint64_t(live) * 3, 1 << 20));
        NumberTextBuffer buffer;
        auto remaining = String::maxLength - separators;
        for (uint32_t i = 0; i < live; ++i) {
            if (i) {
                if (delimiter.size() == 1)
                    out.push_back(delimiter.front());
                else
                    out += delimiter;
            }
            const auto *p = input.element(view.offset + size_t(i) * width, width);
            const auto field = elementText(view.type, p, buffer);
            if (field.size() > remaining)
                error("RangeError", "invalid string length");
            remaining -= field.size();
            out.append(field.begin(), field.end());
        }
        if (!delimiter.empty())
            for (uint32_t i = std::max<uint32_t>(1, live); i < length; ++i)
                out += delimiter;
    };
    if (std::all_of(separator.begin(), separator.end(), [](char16_t c) { return c <= 255; })) {
        std::string out;
        const std::string delimiter(separator.begin(), separator.end());
        render(out, std::string_view(delimiter));
        return latin1String(std::move(out));
    }
    std::u16string out;
    render(out, separator);
    return string(std::move(out));
}
} // namespace rockjs
