#pragma once
#include "platform/memory_account.hpp"
#include <algorithm>
#include <cstddef>

namespace rockjs {
class AllocationTrace;
// Cell allocations and separately allocated backing stores consume a shared
// budget. Reclamation happens at the VM's next root-safe collection point.
class AllocationBudget {
    size_t remaining = 1024;
    AllocationTrace *trace = nullptr;
    bool smallHeap = true;
    bool requested = false;
    size_t threshold = 0;
    size_t collections = 0;
    size_t previousStrings = 0;
    MemoryAccount *owner = activeAccount;

  public:
    MemoryAccount *account() const noexcept { return owner; }
    size_t gcThreshold() const noexcept { return threshold; }
    size_t gcCount() const noexcept { return collections; }
    void setGCThreshold(size_t bytes) noexcept {
        threshold = bytes;
        smallHeap = true;
        if (!requested)
            remaining = bytes ? bytes / 64 + (bytes % 64 != 0) : 1024;
    }
    void setAllocationTrace(AllocationTrace *observer) noexcept { trace = observer; }
    AllocationTrace *allocationTrace() const noexcept { return trace; }
    void chargeCell(size_t bytes = 64) {
        // Limit allocation bursts in small heaps by accounting for the cell's size.
        // Traversal costs dominate on larger live graphs.
        const size_t units = smallHeap ? (bytes + 63) / 64 : 1;
        remaining -= std::min(remaining, units);
    }
    void chargeStorage(size_t bytes) {
        const size_t units = bytes / 64 + (bytes % 64 != 0);
        remaining -= std::min(remaining, units);
    }
    void reset(size_t live, size_t liveStrings, size_t arenaObjects) {
        ++collections;
        const auto lastStrings = previousStrings;
        previousStrings = liveStrings;
        requested = false;
        if (threshold) {
            setGCThreshold(threshold);
            return;
        }
        smallHeap = live < 1536;
        // Reuse small heaps before transient objects fill additional allocator pages.
        // Increase the allowance gradually while the live graph remains small.
        if (smallHeap) {
            remaining = std::max<size_t>(512, live / 2 + 384);
            return;
        }
        if (live >= 2048 && liveStrings > live / 2) {
            remaining = std::max<size_t>(512, live / 18);
            // A large surviving string graph is costly to trace for every
            // handful of temporary ropes. Back off only if it persists across
            // collections. Keep the extra allowance below 64 KiB in budget
            // units and 1/64 of the account's remaining space.
            if (lastStrings >= 1024 && liveStrings >= lastStrings - lastStrings / 4) {
                const size_t extra = std::min<size_t>(1024, live / 5);
                remaining += owner ? std::min(extra, owner->headroom() / 4096) : extra;
            }
        } else if (live >= 8192) {
            // Give dense graphs of arena objects more time between full traces.
            // Separately allocated storage still consumes its own part of the budget.
            const size_t compact = std::min<size_t>(live, 65536);
            const size_t allowance = arenaObjects > live - live / 4 ? compact / 2 : compact / 5;
            remaining = live - compact + std::max<size_t>(1536, allowance);
        } else
            remaining = std::max<size_t>(2048, live * 2) - live;
    }
    bool due() const {
        return !remaining;
    }
    void requestCollection() {
        requested = true;
        remaining = 0;
    }
    bool collectionRequested() const { return requested; }
};
} // namespace rockjs
