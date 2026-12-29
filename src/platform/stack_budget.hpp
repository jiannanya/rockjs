#pragma once
#include <cstddef>
#include <cstdint>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace rockjs {
class StackBudget {
    std::uintptr_t origin = 0;
    std::uintptr_t threadFloor = 0;
    std::size_t limit = 0;
    bool threadFloorKnown = false;
    void findThreadFloor();
#if defined(__GNUC__) || defined(__clang__)
    [[gnu::noinline]] static std::uintptr_t frameAddress() {
        return reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
    }
#elif defined(_MSC_VER)
    __declspec(noinline) static std::uintptr_t frameAddress() {
        return reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress());
    }
#else
    static std::uintptr_t frameAddress() {
        unsigned char marker = 0;
        return reinterpret_cast<std::uintptr_t>(&marker);
    }
#endif

  public:
    enum class Headroom { Unknown, Available, Exhausted };
    enum class Probe { Current, BeforeDispatch };
    std::size_t probeDepth();
    Headroom threadHeadroom(Probe = Probe::Current);
    void setLimit(std::size_t bytes) { limit = bytes; }
    void rebase() { origin = frameAddress(); }
    std::size_t bytes() const { return limit; }
    bool exhausted() const {
        auto current = frameAddress();
        auto used = origin > current ? origin - current : current - origin;
        return used >= limit;
    }
};
} // namespace rockjs
