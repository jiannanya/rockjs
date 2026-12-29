#pragma once

#include <cstddef>
#include <memory_resource>
#include <vector>

namespace rockjs {
// A heap shares blocks across arenas that need small initial pages.
class CellPagePool final : public std::pmr::memory_resource {
    static constexpr size_t sliceBytes = 4096;
    static constexpr unsigned slices = 4;
    static constexpr size_t blockBytes = sliceBytes * slices;
    static constexpr size_t mappingBytes = blockBytes + sliceBytes - 1;
    static constexpr unsigned full = (1u << slices) - 1;
    struct Block {
        void *mapping;
        std::byte *base;
        unsigned occupied = 0;
    };
    std::vector<Block> blocks;
    std::pmr::memory_resource *resource = nullptr;

    void *do_allocate(size_t, size_t) override;
    void do_deallocate(void *, size_t, size_t) override;
    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }
    void release(const Block &) noexcept;

  public:
    static bool accepts(size_t bytes, size_t alignment) { return bytes <= sliceBytes && alignment <= sliceBytes; }
    void setResource(std::pmr::memory_resource *);
    std::pmr::memory_resource *configuredResource() const noexcept { return resource; }
    ~CellPagePool() override;
};
} // namespace rockjs
