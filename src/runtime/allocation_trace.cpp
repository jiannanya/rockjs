#include "runtime/allocation_trace.hpp"
#include "platform/transient_memory.hpp"
#include <cstdio>

namespace rockjs {
namespace {
struct Offset {
    char sign;
    uintmax_t distance;
};
Offset offsetFrom(uintptr_t origin, uintptr_t at) {
    return at >= origin ? Offset{'+', at - origin} : Offset{'-', origin - at};
}
} // namespace

void *AllocationTrace::do_allocate(size_t bytes, size_t alignment) {
    auto *block = upstream->allocate(bytes, alignment);
    allocated(block, bytes);
    return block;
}
void AllocationTrace::do_deallocate(void *address, size_t bytes, size_t alignment) {
    released(address);
    upstream->deallocate(address, bytes, alignment);
}
void AllocationTrace::write(std::string_view line) const noexcept {
    try {
        output(line);
    } catch (...) {
        // The output stream may throw while unwinding or destroying the heap.
    }
}
void AllocationTrace::allocated(const void *address, size_t bytes) noexcept {
    if (!origin)
        origin = reinterpret_cast<uintptr_t>(address);
    const auto [sign, distance] = offsetFrom(origin, reinterpret_cast<uintptr_t>(address));
    char line[96];
    const auto size = std::snprintf(line, sizeof line, "A %zu H%c%ju\n", bytes, sign, distance);
    if (size > 0 && size_t(size) < sizeof line)
        write({line, size_t(size)});
}
void AllocationTrace::released(const void *address) const noexcept {
    released(reinterpret_cast<uintptr_t>(address));
}
void AllocationTrace::released(uintptr_t address) const noexcept {
    const auto [sign, distance] = offsetFrom(origin, address);
    char line[96];
    const auto size = std::snprintf(line, sizeof line, "F H%c%ju\n", sign, distance);
    if (size > 0 && size_t(size) < sizeof line)
        write({line, size_t(size)});
}
} // namespace rockjs
