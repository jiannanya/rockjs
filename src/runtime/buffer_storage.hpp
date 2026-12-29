#pragma once
#include "runtime/buffer_bytes.hpp"
#include "runtime/buffer_move.hpp"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace rockjs {

class BufferStorage;
// Shared buffers in different heaps use this storage without sharing JS objects.
class SharedBufferBytes {
    friend class BufferStorage;
    BufferBytes bytes;
    std::atomic<size_t> length;

  public:
    const uint32_t maximum;
    const bool growable;
    SharedBufferBytes(uint32_t size, std::optional<uint64_t> max)
        : bytes(size, max.value_or(0)), length(size), maximum(uint32_t(max.value_or(size))),
          growable(max.has_value()) {}
    explicit SharedBufferBytes(BufferBytes storage)
        : bytes(std::move(storage)), length(bytes.size()), maximum(uint32_t(bytes.size())), growable(false) {}
};

class BufferStorage {
    using LocalBytes = BufferBytes;
    using SharedBytes = std::shared_ptr<SharedBufferBytes>;
    std::variant<LocalBytes, SharedBytes> storage;

    template<class Self> static auto sharedBytes(Self &self) {
        auto *shared = std::get_if<SharedBytes>(&self.storage);
        return shared ? shared->get() : nullptr;
    }

  public:
    // Shared memory accesses use a single order across regions and agents.
    static std::mutex &sharedAccess();
    uint32_t maximum = 0;
    bool growable = false, detached = false;

  private:
    bool immutable = false, exported = false;
    uint32_t observation = 0;

    // A superset of bytes written since the most recent transfer. Operations
    // that request unrestricted mutable access invalidate the entire range.
    struct Changes {
        uint32_t first = UINT32_MAX, end = 0;
        void include(uint32_t low, uint32_t high) {
            first = std::min(first, low);
            end = std::max(end, high);
        }
    } changes;

  public:
    LocalBytes &editLocal() {
        assert(!immutable);
        changes = {0, UINT32_MAX};
        return std::get<LocalBytes>(storage);
    }
    const LocalBytes &local() const { return std::get<LocalBytes>(storage); }
    // Host pointers and shared storage can change outside the write barrier.
    bool tracksWrites() const {
        return !shared() && !exported && !growable && !detached && !local().external();
    }
    uint32_t currentObservation() const { return observation; }
    std::pair<uint32_t, uint32_t> changedRange() const {
        return {changes.first, changes.end};
    }
    uint32_t beginObservation() {
        // The same local buffer can be visible in multiple realms. Clearing
        // its changes must invalidate all other observers, even on wrap.
        if (++observation == 0) [[unlikely]]
            exported = true;
        changes = {};
        return observation;
    }
    // Readers can share an observation until someone writes. Resetting an
    // existing dirty range always advances the epoch for other observers.
    uint32_t observeContents() {
        return observation && !changes.end ? observation : beginObservation();
    }
    bool unchangedSince(uint32_t id) const {
        return id && id == observation && !changes.end && tracksWrites();
    }
    void pinLocal() {
        // Spans returned to embedders must keep their address and observe
        // subsequent writes. Detach this buffer from existing copies first.
        std::get<LocalBytes>(storage).data();
        exported = true;
    }
    std::optional<BufferBytes> snapshot(size_t offset, size_t count, AllocationBudget &budget,
                                        BufferEdit edit = {}) const {
        if (shared() || exported || growable || detached)
            return {};
        return local().snapshot(offset, count, budget, edit);
    }
    SharedBytes sharedBacking() const { return std::get<SharedBytes>(storage); }
    bool shared() const { return storage.index() == 1; }
    bool isImmutable() const { return immutable; }
    void makeImmutable() {
        assert(!shared() && !growable && !detached);
        immutable = true;
    }

    void attach(SharedBytes bytes) {
        maximum = bytes->maximum;
        growable = bytes->growable;
        storage = std::move(bytes);
    }

    size_t size() const {
        if (auto *shared = sharedBytes(*this))
            return shared->length.load(std::memory_order_acquire);
        return local().size();
    }
    size_t capacity() const {
        if (auto *shared = sharedBytes(*this)) {
            std::lock_guard lock(sharedAccess());
            return shared->bytes.capacity();
        }
        return local().capacity();
    }

    template<class F> decltype(auto) editBytes(F &&action) {
        if (auto *shared = sharedBytes(*this)) {
            std::lock_guard lock(sharedAccess());
            return std::forward<F>(action)(shared->bytes.view());
        }
        return std::forward<F>(action)(editLocal().view());
    }
    template<class F> void editRange(size_t start, size_t count, F &&action) {
        assert(!immutable);
        if (auto *shared = sharedBytes(*this)) {
            std::lock_guard lock(sharedAccess());
            std::forward<F>(action)(shared->bytes.view().subspan(start, count));
            return;
        }
        if (observation)
            changes.include(uint32_t(start), uint32_t(start + count));
        std::forward<F>(action)(std::get<LocalBytes>(storage).view().subspan(start, count));
    }
    template<class F> decltype(auto) withBytes(F &&action) const {
        if (auto *shared = sharedBytes(*this)) {
            std::lock_guard lock(sharedAccess());
            return std::forward<F>(action)(std::as_const(shared->bytes).view());
        }
        return std::forward<F>(action)(local().view());
    }
    template<class F> decltype(auto) withSharedBytes(F &&action) {
        auto &shared = *std::get<SharedBytes>(storage);
        std::unique_lock lock(sharedAccess());
        return std::forward<F>(action)(shared.bytes.view(), lock);
    }

    bool resize(size_t size, size_t &allocated) {
        if (auto *shared = sharedBytes(*this)) {
            std::lock_guard lock(sharedAccess());
            if (size < shared->bytes.size())
                return false;
            auto capacity = shared->bytes.capacity();
            shared->bytes.resize(size);
            allocated = shared->bytes.capacity() - capacity;
            shared->length.store(size, std::memory_order_release);
        } else {
            auto capacity = local().capacity();
            editLocal().resize(size);
            const auto resized = local().capacity();
            allocated = resized - std::min(resized, capacity);
        }
        return true;
    }

    void detach() {
        LocalBytes detachedBytes;
        detachedBytes.swap(editLocal());
        detached = true;
    }

    bool aliases(const BufferStorage &other) const {
        if (auto *shared = sharedBytes(*this))
            return shared == sharedBytes(other);
        return this == &other;
    }

    void copyTo(BufferStorage &destination, size_t from, size_t to, size_t count, bool forward = false) const {
        if (!count)
            return;
        auto *sourceShared = sharedBytes(*this);
        auto *destinationShared = sharedBytes(destination);
        auto transfer = [&](const LocalBytes &source, LocalBytes &target) {
            auto output = target.view();
            auto input = source.view();
            if (forward && &source == &target)
                for (size_t i = 0; i < count; ++i)
                    output[to + i] = input[from + i];
            else
                moveBufferBytes(output.data() + to, input.data() + from, count);
        };
        if (sourceShared || destinationShared) {
            std::lock_guard lock(sharedAccess());
            auto &source = sourceShared ? sourceShared->bytes : local();
            auto &target = destinationShared ? destinationShared->bytes : destination.editLocal();
            transfer(source, target);
        } else
            transfer(local(), destination.editLocal());
    }
};
} // namespace rockjs
