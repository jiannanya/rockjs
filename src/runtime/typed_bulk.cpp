#include "runtime/object_payload.hpp"
#include "runtime/typed_array.hpp"
#include <array>
#include <cstdlib>
#include <cstring>

namespace rockjs {
namespace {
// Element boundaries are aligned within the buffer. External storage itself
// need not be aligned, so move fixed-size words through memcpy.
template <typename Word> Word loadWord(const std::byte *data, size_t index) {
    Word value;
    std::memcpy(&value, data + index * sizeof(Word), sizeof(Word));
    return value;
}

template <typename Word> void storeWord(std::byte *data, size_t index, Word value) {
    std::memcpy(data + index * sizeof(Word), &value, sizeof(Word));
}

template <typename Word> using Block = std::array<Word, 64 / sizeof(Word)>;

template <typename Word> Block<Word> reversedBlock(const std::byte *address) {
    Block<Word> block, result;
    std::memcpy(block.data(), address, sizeof(block));
    for (size_t i = 0; i < block.size(); ++i)
        result[i] = block[block.size() - 1 - i];
    return result;
}

template <typename F> void byWidth(unsigned width, F action) {
    switch (width) {
    case 1:
        return action.template operator()<uint8_t>();
    case 2:
        return action.template operator()<uint16_t>();
    case 4:
        return action.template operator()<uint32_t>();
    case 8:
        return action.template operator()<uint64_t>();
    default:
        std::abort();
    }
}
} // namespace

void reverseElements(const TypedView &view, uint32_t count) {
    if (count <= 1)
        return;
    auto &storage = payload<BufferObject>(view.buffer);
    storage.editBytes([&](auto bytes) {
        auto *data = bytes.data() + view.offset;
        byWidth(elementSize(view.type), [&]<typename Word>() {
            constexpr size_t step = Block<Word>{}.size();
            size_t i = 0;
            for (; i + step <= count / 2; i += step) {
                auto *left = data + i * sizeof(Word);
                auto *right = data + (count - i - step) * sizeof(Word);
                const auto head = reversedBlock<Word>(left);
                const auto tail = reversedBlock<Word>(right);
                std::memcpy(left, tail.data(), sizeof(tail));
                std::memcpy(right, head.data(), sizeof(head));
            }
            for (; i < count / 2; ++i) {
                const size_t j = count - 1 - i;
                const auto head = loadWord<Word>(data, i);
                const auto tail = loadWord<Word>(data, j);
                storeWord(data, i, tail);
                storeWord(data, j, head);
            }
        });
    });
}

void copyReversedWords(std::span<const std::byte> input, std::span<std::byte> output, unsigned width) {
    const size_t count = input.size() / width;
    const auto *data = input.data();
    byWidth(width, [&]<typename Word>() {
        constexpr size_t step = Block<Word>{}.size();
        size_t i = 0;
        for (; i + step <= count; i += step) {
            const auto block = reversedBlock<Word>(data + (count - i - step) * sizeof(Word));
            std::memcpy(output.data() + i * sizeof(Word), block.data(), sizeof(block));
        }
        for (; i < count; ++i)
            storeWord(output.data(), i, loadWord<Word>(data, count - 1 - i));
    });
}

void copyReversedElements(const TypedView &view, uint32_t count, std::span<std::byte> output) {
    const auto &storage = payload<BufferObject>(view.buffer);
    const auto width = elementSize(view.type);
    storage.withBytes([&](auto bytes) {
        copyReversedWords(bytes.subspan(view.offset, size_t(count) * width), output, width);
    });
}

void fillBigElements(const TypedView &view, uint32_t first, uint32_t count, uint64_t bits) {
    auto &storage = payload<BufferObject>(view.buffer);
    storage.editBytes([&](auto bytes) {
        auto *data = bytes.data() + view.offset + size_t(first) * sizeof(bits);
        for (size_t i = 0; i < count; ++i)
            storeWord(data, i, bits);
    });
}
} // namespace rockjs
