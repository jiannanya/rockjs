#include "platform/stack_budget.hpp"
#include <algorithm>
#if defined(__APPLE__) || defined(__linux__)
#include <pthread.h>
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace rockjs {
namespace {
// The generic dispatch loop keeps many mutually exclusive temporaries in
// separate slots in unoptimized builds. ASan also puts red zones around them.
#if defined(__SANITIZE_ADDRESS__)
constexpr bool instrumented = true;
#elif defined(__has_feature)
constexpr bool instrumented = __has_feature(address_sanitizer);
#else
constexpr bool instrumented = false;
#endif
#ifdef NDEBUG
constexpr std::size_t dispatchBytes = (instrumented ? 48 : 4) * 1024;
constexpr std::size_t normalProbeDepth = instrumented ? 4 : 65;
#else
constexpr std::size_t dispatchBytes = (instrumented ? 48 : 16) * 1024;
constexpr std::size_t normalProbeDepth = 4;
#endif

// Keep room to build an exception and unwind the active native frames.
std::uintptr_t guardedFloor(std::uintptr_t low, std::size_t bytes) {
    constexpr std::size_t emergencyStack = 128 * 1024;
    auto reserve = std::min(emergencyStack, bytes / 4);
#if defined(__APPLE__)
    // Exception traversal can enter dyld while native proxy calls still occupy the stack.
    // Leave half of a very small thread stack available to the interpreter.
    constexpr std::size_t unwindStack = 32 * 1024;
    reserve = std::max(reserve, std::min(unwindStack, bytes / 2));
#endif
    return bytes ? low + reserve : 0;
}

std::uintptr_t currentStackFloor() {
#if defined(__APPLE__)
    const auto thread = pthread_self();
    const auto high = reinterpret_cast<std::uintptr_t>(pthread_get_stackaddr_np(thread));
    const auto size = pthread_get_stacksize_np(thread);
    return high >= size ? guardedFloor(high - size, size) : 0;
#elif defined(__linux__)
    pthread_attr_t attributes;
    if (pthread_getattr_np(pthread_self(), &attributes) != 0)
        return 0;
    void *base = nullptr;
    std::size_t size = 0;
    const int result = pthread_attr_getstack(&attributes, &base, &size);
    pthread_attr_destroy(&attributes);
    return result == 0 ? guardedFloor(reinterpret_cast<std::uintptr_t>(base), size) : 0;
#elif defined(_WIN32)
    using StackLimits = void (WINAPI *)(PULONG_PTR, PULONG_PTR);
    const auto query = reinterpret_cast<StackLimits>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetCurrentThreadStackLimits"));
    if (!query)
        return 0;
    ULONG_PTR low, high;
    query(&low, &high);
    return high > low ? guardedFloor(low, high - low) : 0;
#else
    return 0;
#endif
}
} // namespace

void StackBudget::findThreadFloor() {
    if (!threadFloorKnown) {
        threadFloor = currentStackFloor();
        threadFloorKnown = true;
    }
}

std::size_t StackBudget::probeDepth() {
    findThreadFloor();
    constexpr std::size_t minimumUncheckedHeadroom = 256 * 1024;
    const auto current = frameAddress();
    if (threadFloor && (current <= threadFloor || current - threadFloor < minimumUncheckedHeadroom))
        return 0;
    return normalProbeDepth;
}

StackBudget::Headroom StackBudget::threadHeadroom(Probe probe) {
    findThreadFloor();
    if (!threadFloor)
        return Headroom::Unknown;
    const auto current = frameAddress();
    if (current <= threadFloor || (probe == Probe::BeforeDispatch && current - threadFloor <= dispatchBytes))
        return Headroom::Exhausted;
    return Headroom::Available;
}
} // namespace rockjs
