#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <string_view>
#include <utility>

namespace rockjs {
// Syntax trees keep every node at a stable address until an entire statement
// (or a complete script) has been consumed. Reuse the initial block on reset.
class SyntaxArena final : public std::pmr::memory_resource {
    struct Block {
        Block *previous;
        size_t bytes;
    };
    std::pmr::memory_resource *upstream;
    void *initial;
    size_t initialSize;
    void *position;
    size_t remaining;
    Block *blocks = nullptr;
    static constexpr size_t firstBlockSize = 16384;
    size_t nextBlockSize = firstBlockSize;

    void *grow(size_t bytes, size_t alignment);
    void *take(size_t bytes, size_t alignment) {
        auto *result = std::align(alignment, bytes, position, remaining);
        if (!result) [[unlikely]]
            return grow(bytes, alignment);
        position = static_cast<std::byte *>(result) + bytes;
        remaining -= bytes;
        return result;
    }
    void *do_allocate(size_t bytes, size_t alignment) override { return take(bytes, alignment); }
    void do_deallocate(void *, size_t, size_t) override {}
    bool do_is_equal(const std::pmr::memory_resource &r) const noexcept override { return this == &r; }

  public:
    SyntaxArena(void *buffer, size_t size, std::pmr::memory_resource *source)
        : upstream(source), initial(buffer), initialSize(size), position(buffer), remaining(size) {}
    ~SyntaxArena() override { release(); }
    void release();
    std::string_view copyText(std::string_view text) {
        if (text.empty())
            return {};
        auto *out = static_cast<char *>(take(text.size(), 1));
        std::copy(text.begin(), text.end(), out);
        return {out, text.size()};
    }
    template <class T, class... Args> T *create(Args &&...args) {
        return std::construct_at(static_cast<T *>(take(sizeof(T), alignof(T))), std::forward<Args>(args)...);
    }
};
} // namespace rockjs
