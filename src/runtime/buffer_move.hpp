#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace rockjs {
inline void moveBufferBytes(std::byte *dest, const std::byte *source, size_t count) {
#if defined(__APPLE__) && defined(__x86_64__)
    // On macOS x86-64, fixed blocks avoid the high cost of large string
    // moves under translation. Only use them for cache-sized transfers.
    // The temporary handles unaligned addresses and sub-block overlap.
    if (count >= 12 * 1024 && count <= 128 * 1024 &&
        uintptr_t(dest) - uintptr_t(source) >= count) {
        constexpr size_t width = 64;
        const size_t whole = count / width * width;
#if defined(__clang__)
#pragma clang loop unroll_count(4)
#endif
        for (size_t i = 0; i < whole; i += width) {
            std::array<std::byte, width> bytes;
            std::memcpy(bytes.data(), source + i, width);
            std::memcpy(dest + i, bytes.data(), width);
        }
        dest += whole;
        source += whole;
        count -= whole;
    }
#endif
    std::memmove(dest, source, count);
}
} // namespace rockjs
