#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace rockjs {
class AllocationBudget;
class MemoryAccount;

// A fixed-length copy can differ in one element or in element order.
// The edit is applied when an operation first needs contiguous storage.
struct BufferEdit {
    std::array<std::byte, 8> replacement{};
    uint32_t position = UINT32_MAX;
    uint8_t width = 0;

    bool reversed() const { return width && position == UINT32_MAX; }
};
void copyReversedWords(std::span<const std::byte>, std::span<std::byte>, unsigned width);

// Access to bytes uses the same pointer and length for each ownership model.
class BufferBytes {
  public:
    static constexpr size_t minimumSnapshotBytes = 1024;
    using ExternalOwner = std::unique_ptr<std::byte[], void (*)(std::byte *) noexcept>;

  private:
    using Vector = std::vector<std::byte>;
    struct Allocation {
        std::byte *base = nullptr;
        size_t capacity;
        AllocationBudget *budget;
        MemoryAccount *account = nullptr;
        ~Allocation();
    };
    struct Slice {
        std::shared_ptr<Allocation> owner;
        BufferEdit edit;
    };
    // For frequent small shifts of large ranges, the logical view can
    // move within a slightly larger allocation. Only base owns memory.
    struct Window {
        struct Free {
            void operator()(std::byte *) const noexcept;
        };
        std::unique_ptr<std::byte, Free> base;
    };
    struct Pending {
        std::unique_ptr<std::byte, Window::Free> base;
        uint32_t first = 0, limit = 0, source = 0;
        uint8_t width = 0;
        std::array<std::byte, 8> word{};
        void write(uint32_t begin, uint32_t end) const;
        void flush();
        const std::byte *element(size_t offset, unsigned width);
    };
    using Owner = std::variant<Vector, ExternalOwner, Slice, Window, Pending>;
    mutable std::byte *bytes = nullptr;
    mutable std::unique_ptr<Owner> adopted;
    size_t reserved = 0;
    // For a snapshot the shared Allocation holds this charge instead.
    mutable MemoryAccount *account = nullptr;
    uint32_t length = 0, exposed = 0;

    void updateVector(Vector &);
    const Slice *slice() const noexcept {
        return adopted ? std::get_if<Slice>(adopted.get()) : nullptr;
    }
    void materialize(const Slice &) const;
    Pending *pending() const noexcept {
        return adopted ? std::get_if<Pending>(adopted.get()) : nullptr;
    }
    void finishRange() const;

  public:
    BufferBytes() = default;
    explicit BufferBytes(size_t count, size_t maximum = 0) { resize(count, maximum); }
    explicit BufferBytes(Vector);
    BufferBytes(ExternalOwner, uint32_t count);
    BufferBytes(BufferBytes &&) noexcept;
    BufferBytes &operator=(BufferBytes &&) noexcept;
    ~BufferBytes();

    std::span<std::byte> view() { return {data(), length}; }
    std::span<const std::byte> view() const { return {data(), length}; }
    std::byte *data() {
        if (const auto *copy = slice())
            materialize(*copy);
        else if (auto *range = pending())
            range->flush();
        return bytes;
    }
    const std::byte *data() const {
        if (const auto *copy = slice(); copy && copy->edit.width)
            materialize(*copy);
        else if (auto *range = pending())
            range->flush();
        return bytes;
    }
    // Bulk readers can use contiguous storage without forcing pending
    // writes or copying a snapshot with an outstanding edit.
    const std::byte *contiguousData() const noexcept {
        if (const auto *copy = slice(); copy && copy->edit.width)
            return nullptr;
        return pending() ? nullptr : bytes;
    }
    const std::byte *element(size_t offset, unsigned width) const {
        if (const auto *copy = slice(); copy && copy->edit.width) {
            const auto &edit = copy->edit;
            if (width != edit.width)
                materialize(*copy);
            else if (edit.reversed())
                return bytes + (length - offset - width);
            else if (edit.position == offset)
                return edit.replacement.data();
        } else if (auto *range = pending())
            return range->element(offset, width);
        return bytes + offset;
    }
    std::optional<BufferBytes> snapshot(size_t offset, size_t count, AllocationBudget &, BufferEdit) const;
    const void *allocationIdentity() const noexcept {
        const auto *copy = slice();
        return copy ? copy->owner.get() : nullptr;
    }
    size_t physicalCapacity() const noexcept {
        const auto *copy = slice();
        return copy ? copy->owner->capacity : reserved;
    }
    size_t allocationCost() const noexcept { return slice() ? sizeof(Owner) : reserved; }
    size_t size() const { return length; }
    size_t capacity() const { return reserved; }
    bool external() const noexcept { return adopted && std::holds_alternative<ExternalOwner>(*adopted); }

    // Call only on private fixed storage protected by the write barrier.
    // An empty pattern copies from a distinct part of the same allocation.
    bool deferRange(uint32_t from, uint32_t to, uint32_t count, std::span<const std::byte> pattern, AllocationBudget &);
    bool shiftWindow(uint32_t from, uint32_t to, uint32_t count, AllocationBudget &);
    void resize(size_t length, size_t initialMaximum = 0);
    void swap(BufferBytes &) noexcept;
};
} // namespace rockjs
