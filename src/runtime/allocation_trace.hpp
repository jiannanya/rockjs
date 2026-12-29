#pragma once

#include "runtime/output.hpp"
#include "platform/transient_memory.hpp"
#include <cstdint>
#include <memory_resource>

namespace rockjs {
class AllocationTrace final : public std::pmr::memory_resource {
    Output output;
    std::pmr::memory_resource *upstream = transientMemory();
    uintptr_t origin = 0;

    void *do_allocate(size_t bytes, size_t alignment) override;
    void do_deallocate(void *address, size_t bytes, size_t alignment) override;
    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }
    void write(std::string_view line) const noexcept;

  public:
    explicit AllocationTrace(Output sink) noexcept : output(sink) {}
    void allocated(const void *address, size_t bytes) noexcept;
    void released(const void *address) const noexcept;
    void released(uintptr_t address) const noexcept;
};
} // namespace rockjs
