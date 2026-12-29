#pragma once
#include "platform/transient_memory.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <memory>
#include <memory_resource>

namespace rockjs {
// Nested functions borrow temporary instruction vectors and scope tables
// from their compilation unit. Keep freed power-of-two blocks on a list so
// siblings can reuse them without reserving a whole chunk for each size.
class InstructionScratch final : public std::pmr::memory_resource {
    struct Available {
        Available *next;
    };
    static constexpr size_t first = std::bit_width(sizeof(Available) - 1);
    static constexpr size_t last = 13;
    static constexpr size_t blockAlignment = alignof(std::max_align_t);
    std::array<Available *, last - first + 1> available{};
    std::pmr::memory_resource *upstream = transientMemory();
    std::pmr::monotonic_buffer_resource pages{12 * 1024, upstream};

    static size_t bucket(size_t bytes) {
        return std::bit_width(std::max(bytes, sizeof(Available)) - 1) - first;
    }
    static bool shared(size_t bytes, size_t alignment) {
        return bytes <= (size_t(1) << last) && alignment <= blockAlignment;
    }
    void *do_allocate(size_t bytes, size_t alignment) override {
        if (!shared(bytes, alignment))
            return upstream->allocate(bytes, alignment);
        const auto index = bucket(bytes);
        auto &head = available[index];
        if (!head)
            return pages.allocate(size_t(1) << (index + first), blockAlignment);
        auto *block = head;
        head = block->next;
        std::destroy_at(block);
        return block;
    }
    void do_deallocate(void *storage, size_t bytes, size_t alignment) override {
        if (!shared(bytes, alignment)) {
            upstream->deallocate(storage, bytes, alignment);
            return;
        }
        auto &head = available[bucket(bytes)];
        head = std::construct_at(static_cast<Available *>(storage), Available{head});
    }
    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }
};
} // namespace rockjs
