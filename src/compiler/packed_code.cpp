#include "compiler/bytecode.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstring>

namespace rockjs {
namespace {
void appendUnsigned(uint8_t *&out, uint32_t value) {
    while (value >= 128) {
        *out++ = uint8_t(value) | 128;
        value >>= 7;
    }
    *out++ = uint8_t(value);
}
uint32_t readUnsigned(const uint8_t *&p) {
    uint32_t value = 0;
    for (unsigned shift = 0;; shift += 7) {
        auto byte = *p++;
        value |= uint32_t(byte & 127) << shift;
        if (byte < 128)
            return value;
    }
}
uint32_t encodedSigned(int value) {
    auto bits = uint32_t(value);
    return (bits << 1) ^ (0u - (bits >> 31));
}
int locationDelta(int location, int previous) {
    return std::bit_cast<int32_t>(uint32_t(location) - uint32_t(previous));
}
void appendSigned(uint8_t *&out, int value) {
    appendUnsigned(out, encodedSigned(value));
}
int readSigned(const uint8_t *&p) {
    auto code = readUnsigned(p);
    return std::bit_cast<int32_t>((code >> 1) ^ (0u - (code & 1)));
}

unsigned encodedWidth(uint32_t value) {
    return (std::max(1u, unsigned(std::bit_width(value))) + 6) / 7;
}

size_t packedSize(std::span<const Instruction> instructions) {
    const size_t blocks = (instructions.size() + 7) / 8;
    size_t bytes = encodedWidth(uint32_t(instructions.size())) + instructions.size() + blocks * 3;
    int line = 0;
    for (const auto &ins : instructions) {
        if (ins.a)
            bytes += encodedWidth(encodedSigned(ins.a));
        if (ins.b)
            bytes += encodedWidth(encodedSigned(ins.b));
        if (ins.line != line) {
            bytes += encodedWidth(encodedSigned(locationDelta(ins.line, line)));
            line = ins.line;
        }
    }
    return bytes;
}
uint8_t *encodeInstructions(uint8_t *out, std::span<const Instruction> instructions) {
    appendUnsigned(out, uint32_t(instructions.size()));
    int line = 0;
    for (size_t start = 0; start < instructions.size(); start += 8) {
        const size_t count = std::min<size_t>(8, instructions.size() - start);
        auto *masks = out;
        *out++ = 0;
        *out++ = 0;
        *out++ = 0;
        for (size_t n = 0; n < count; ++n) {
            auto ins = instructions[start + n];
            auto flag = uint8_t(1u << n);
            *out++ = uint8_t(ins.op);
            if (ins.a) {
                masks[0] |= flag;
                appendSigned(out, ins.a);
            }
            if (ins.b) {
                masks[1] |= flag;
                appendSigned(out, ins.b);
            }
            if (ins.line != line) {
                masks[2] |= flag;
                appendSigned(out, locationDelta(ins.line, line));
                line = ins.line;
            }
        }
    }
    return out;
}
} // namespace
bool packInstructions(Code &code, std::span<const Instruction> instructions) {
    // Tiny bodies usually fit in one allocator block and are cheap to keep executable.
    if (instructions.size() < 12)
        return false;
    constexpr size_t smallBody = 64;
    if (instructions.size() <= smallBody) {
        // A 32-bit operand uses at most five bytes. Each block has three masks.
        constexpr size_t maxBytes = 5 + smallBody * (1 + 3 * 5) + (smallBody / 8) * 3;
        std::array<uint8_t, maxBytes> scratch;
        const auto end = encodeInstructions(scratch.data(), instructions);
        const auto size = size_t(end - scratch.data());
        auto bytes = std::make_unique_for_overwrite<uint8_t[]>(size);
        std::memcpy(bytes.get(), scratch.data(), size);
        code.packedInstructions = std::move(bytes);
    } else {
        const auto size = packedSize(instructions);
        auto bytes = std::make_unique_for_overwrite<uint8_t[]>(size);
        [[maybe_unused]] const auto end = encodeInstructions(bytes.get(), instructions);
        assert(end == bytes.get() + size);
        code.packedInstructions = std::move(bytes);
    }
    return true;
}
void packInstructions(Code &code) {
    if (code.packedInstructions || packInstructions(code, code.instructions))
        std::pmr::vector<Instruction>(code.instructions.get_allocator()).swap(code.instructions);
}
void unpackInstructions(Code &code, bool keepPacked) {
    if (!code.packedInstructions)
        return;
    const uint8_t *p = code.packedInstructions.get();
    auto size = readUnsigned(p);
    std::pmr::vector<Instruction> instructions(code.instructions.get_allocator());
    instructions.reserve(size);
    int line = 0;
    while (instructions.size() < size) {
        auto aMask = *p++, bMask = *p++, lineMask = *p++;
        auto count = std::min<size_t>(8, size - instructions.size());
        for (size_t n = 0; n < count; ++n) {
            auto flag = 1u << n;
            auto op = Op(*p++);
            auto a = aMask & flag ? readSigned(p) : 0;
            auto b = bMask & flag ? readSigned(p) : 0;
            if (lineMask & flag)
                line = std::bit_cast<int32_t>(uint32_t(line) + uint32_t(readSigned(p)));
            instructions.push_back({op, a, b, line});
        }
    }
    code.instructions = std::move(instructions);
    if (!keepPacked)
        code.packedInstructions.reset();
}
} // namespace rockjs
