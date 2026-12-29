// Training executable only. An instrumented function may enter during static
// initialization. Keep the collector independent of the allocator and the VM.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mach-o/dyld.h>

namespace {
struct Entry {
    std::atomic<uintptr_t> address;
    std::atomic<unsigned> hits;
    std::atomic<unsigned> sequence;
};
constexpr unsigned capacity = 1u << 16;
constinit Entry entries[capacity]{};
constinit std::atomic<unsigned> recorded{};
constinit std::atomic<bool> overflow{};
} // namespace

extern "C" void __cyg_profile_func_enter(void *function, void *) noexcept {
    constexpr auto order = std::memory_order_relaxed;
    const auto address = reinterpret_cast<uintptr_t>(function);
    auto index = unsigned((address * UINT64_C(11400714819323198485)) >> 48);
    for (unsigned probe = 0; probe < capacity; ++probe, index = (index + 1) % capacity) {
        auto &entry = entries[index];
        auto seen = entry.address.load(order);
        if (!seen && entry.address.compare_exchange_strong(seen, address, order)) {
            entry.sequence.store(recorded.fetch_add(1, order), order);
            seen = address;
        }
        if (seen == address) {
            entry.hits.fetch_add(1, order);
            return;
        }
    }
    overflow.store(true, order);
}

extern "C" void __cyg_profile_func_exit(void *, void *) noexcept {}

__attribute__((destructor)) static void writeProfile() {
    const auto *path = std::getenv("ROCKJS_STARTUP_TRACE");
    if (!path || overflow.load())
        return;
    auto *file = std::fopen(path, "wb");
    if (!file)
        return;
    const auto slide = _dyld_get_image_vmaddr_slide(0);
    std::fprintf(file, "%u\n", recorded.load());
    for (const auto &entry : entries) {
        if (const auto raw = entry.address.load())
            std::fprintf(file, "%llx %u %u\n", static_cast<unsigned long long>(raw - slide),
                         entry.hits.load(), entry.sequence.load());
    }
    std::fclose(file);
}
