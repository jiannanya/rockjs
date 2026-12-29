#include "runtime/cell_page_pool.hpp"
#include "platform/transient_memory.hpp"
#include <bit>
#include <cassert>
#include <cstdint>
#include <memory>

namespace rockjs {
void CellPagePool::setResource(std::pmr::memory_resource *upstream) {
    assert(blocks.empty());
    resource = upstream;
}
void *CellPagePool::do_allocate(size_t bytes, size_t alignment) {
    auto *upstream = resource ? resource : systemTransientMemory();
    if (!accepts(bytes, alignment))
        return upstream->allocate(bytes, alignment);
    for (auto &block : blocks) {
        if (block.occupied == full)
            continue;
        const auto slice = std::countr_zero(~block.occupied);
        block.occupied |= 1u << slice;
        return block.base + slice * sliceBytes;
    }
    blocks.reserve(blocks.size() + 1);
    auto *mapping = upstream->allocate(mappingBytes, alignof(std::max_align_t));
    auto *base = mapping;
    size_t available = mappingBytes;
    auto *aligned = std::align(sliceBytes, blockBytes, base, available);
    assert(aligned);
    blocks.push_back({mapping, static_cast<std::byte *>(aligned), 1});
    return aligned;
}

void CellPagePool::do_deallocate(void *address, size_t bytes, size_t alignment) {
    if (!accepts(bytes, alignment)) {
        auto *upstream = resource ? resource : systemTransientMemory();
        upstream->deallocate(address, bytes, alignment);
        return;
    }
    for (auto it = blocks.begin(); it != blocks.end(); ++it) {
        const auto offset = reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(it->base);
        if (offset >= blockBytes)
            continue;
        const auto bit = 1u << (offset / sliceBytes);
        assert(offset % sliceBytes == 0 && (it->occupied & bit));
        it->occupied &= ~bit;
        if (!it->occupied) {
            release(*it);
            blocks.erase(it);
        }
        return;
    }
    assert(false && "cell page does not belong to this heap");
}

void CellPagePool::release(const Block &block) noexcept {
    auto *upstream = resource ? resource : systemTransientMemory();
    upstream->deallocate(block.mapping, mappingBytes, alignof(std::max_align_t));
}

CellPagePool::~CellPagePool() {
    for (const auto &block : blocks)
        release(block);
}
} // namespace rockjs
