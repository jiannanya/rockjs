#include "platform/byte_allocation.hpp"
#include "runtime/allocation_budget.hpp"
#include "runtime/buffer_bytes.hpp"
#include "runtime/buffer_move.hpp"
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <new>
#include <stdexcept>
#include <utility>

namespace rockjs {
BufferBytes::Allocation::~Allocation() {
    if (account)
        account->release(capacity);
    allocation::release(base);
}
void BufferBytes::Window::Free::operator()(std::byte *base) const noexcept {
    allocation::release(base);
}

std::optional<BufferBytes> BufferBytes::snapshot(size_t offset, size_t count, AllocationBudget &budget,
                                               BufferEdit edit) const {
    // Avoid retaining large allocations for small slices. External and
    // vector-backed bytes may still be observed outside the VM.
    if (count < minimumSnapshotBytes || count < physicalCapacity() / 2 || allocation::policy || budget.allocationTrace())
        return {};
    assert(offset <= length && count <= length - offset);
    assert(!edit.width || (count % edit.width == 0 && edit.width <= edit.replacement.size()));
    assert(!edit.width || edit.reversed() || edit.position <= count - edit.width);
    finishRange();
    const auto *source = slice();
    if (adopted && (!source || source->edit.width))
        return {};
    if (!source) {
        auto owner = std::make_shared<Allocation>();
        owner->capacity = reserved;
        owner->budget = &budget;
        adopted = std::make_unique<Owner>(Slice{owner, {}});
        owner->base = bytes;
        owner->account = std::exchange(account, nullptr);
        budget.chargeStorage(sizeof(Allocation) + sizeof(Owner));
        source = slice();
    }
    // Local slices belong to one heap, even across transfers and realms.
    assert(source->owner->budget == &budget);
    BufferBytes result;
    result.adopted = std::make_unique<Owner>(Slice{source->owner, edit});
    result.bytes = bytes + offset;
    result.length = result.exposed = uint32_t(count);
    result.reserved = count;
    return result;
}

void BufferBytes::materialize(const Slice &slice) const {
    auto &backing = *slice.owner;
    const auto &edit = slice.edit;
    if (!edit.reversed() && slice.owner.use_count() == 1 && bytes == backing.base &&
        length == backing.capacity) {
        // The last live view can take the whole allocation back.
        backing.base = nullptr;
        account = std::exchange(backing.account, nullptr);
    } else {
        Reservation charge(backing.account, length);
        auto *copy = static_cast<std::byte *>(allocation::allocate(length));
        if (!copy)
            throw std::bad_alloc();
        if (edit.reversed())
            copyReversedWords({bytes, length}, {copy, length}, edit.width);
        else
            std::memcpy(copy, bytes, length);
        backing.budget->chargeStorage(length);
        bytes = copy;
        account = backing.account;
        charge.commit();
    }
    if (edit.width && !edit.reversed())
        std::memcpy(bytes + edit.position, edit.replacement.data(), edit.width);
    adopted.reset();
}

void BufferBytes::updateVector(Vector &vector) {
    bytes = vector.data();
    reserved = vector.capacity();
    length = exposed = uint32_t(vector.size());
}

BufferBytes::BufferBytes(Vector vector) {
    if (vector.size() > UINT32_MAX)
        throw std::bad_array_new_length();
    adopted = std::make_unique<Owner>(std::in_place_type<Vector>, std::move(vector));
    updateVector(std::get<Vector>(*adopted));
    if ((account = activeAccount))
        account->reserve(reserved);
}

BufferBytes::BufferBytes(ExternalOwner owner, uint32_t count)
    : bytes(owner.get()), adopted(std::make_unique<Owner>(std::in_place_type<ExternalOwner>, std::move(owner))),
      reserved(count), account(activeAccount), length(count), exposed(count) {
    if (account)
        account->reserve(reserved);
}

BufferBytes::BufferBytes(BufferBytes &&other) noexcept {
    swap(other);
}
BufferBytes &BufferBytes::operator=(BufferBytes &&other) noexcept {
    BufferBytes replacement(std::move(other));
    swap(replacement);
    return *this;
}
BufferBytes::~BufferBytes() {
    if (account)
        account->release(reserved);
    if (!adopted)
        allocation::release(bytes);
}
void BufferBytes::swap(BufferBytes &other) noexcept {
    std::swap(bytes, other.bytes);
    adopted.swap(other.adopted);
    std::swap(reserved, other.reserved);
    std::swap(account, other.account);
    std::swap(length, other.length);
    std::swap(exposed, other.exposed);
}

// The represented update is either a repeated word or a copy from a
// disjoint physical range. No pointer outside this buffer can observe raw
// storage until it is materialized. At most one update is outstanding.
void BufferBytes::Pending::write(uint32_t begin, uint32_t end) const {
    if (begin >= end)
        return;
    const auto n = end - begin;
    const auto offset = begin - first;
    auto *out = base.get() + begin;
    if (!width) {
        std::memcpy(out, base.get() + source + offset, n);
    } else if (width == 1) {
        std::memset(out, int(word[0]), n);
    } else {
        // A later update through a different view can cut a word in half.
        const auto initial = std::min<uint32_t>(width, n);
        for (uint32_t k = 0; k < initial; ++k)
            out[k] = word[(offset + k) & (width - 1)];
        for (auto done = initial; done < n;) {
            auto block = std::min(done, n - done);
            std::memcpy(out + done, out, block);
            done += block;
        }
    }
}

void BufferBytes::Pending::flush() {
    write(first, limit);
    first = limit = 0;
}

const std::byte *BufferBytes::Pending::element(size_t at, unsigned size) {
    auto *data = base.get();
    if (at >= limit || at + size <= first)
        return data + at;
    if (at >= first && at + size <= limit) {
        if (!width)
            return data + source + (at - first);
        const auto start = (at - first) & (width - 1);
        if (start + size <= width)
            return word.data() + start;
    }
    flush();
    return data + at;
}

void BufferBytes::finishRange() const {
    if (auto *pending = adopted ? std::get_if<Pending>(adopted.get()) : nullptr) {
        pending->flush();
        pending->base.release();
        adopted.reset();
    }
}

bool BufferBytes::deferRange(uint32_t from, uint32_t to, uint32_t count, std::span<const std::byte> repeat,
                             AllocationBudget &budget) {
    if (count < minimumSnapshotBytes || allocation::policy || budget.allocationTrace())
        return false;
    const auto width = repeat.size();
    if (to > length || count > length - to)
        return false;
    if (!width) {
        if (from > length || count > length - from || (from < to + count && from + count > to))
            return false;
    } else if ((width & (width - 1)) || width > 8 || count % width)
        return false;
    if (!adopted) {
        auto owner = std::unique_ptr<Owner>(new (std::nothrow) Owner(std::in_place_type<Pending>));
        if (!owner)
            return false;
        std::get<Pending>(*owner).base.reset(bytes);
        adopted = std::move(owner);
        budget.chargeStorage(sizeof(Owner));
    }
    auto *pending = std::get_if<Pending>(adopted.get());
    if (!pending)
        return false;
    // Preserve all previous bytes outside the new destination. Since a
    // copy's source is disjoint from its destination, these two writes
    // also make the entire new source current, even if the buffers swap.
    pending->write(pending->first, std::min(pending->limit, to));
    pending->write(std::max(pending->first, to + count), pending->limit);
    pending->first = to;
    pending->limit = to + count;
    pending->source = from;
    pending->width = uint8_t(width);
    if (width)
        std::memcpy(pending->word.data(), repeat.data(), width);
    return true;
}

bool BufferBytes::shiftWindow(uint32_t from, uint32_t to, uint32_t count, AllocationBudget &budget) {
    assert(from <= length && to <= length && count <= length - std::max(from, to));
    const auto distance = std::max(from, to) - std::min(from, to);
    const auto slack = std::min<uint32_t>(length / 32, 4096);
    if (length < 4096 || length > UINT32_MAX - slack || count < length - length / 8 ||
        distance > slack / 4 || allocation::policy || budget.allocationTrace())
        return false;
    finishRange();
    if (!adopted) {
        if (reserved != length)
            return false;
        auto owner = std::unique_ptr<Owner>(new (std::nothrow) Owner(std::in_place_type<Window>));
        if (!owner)
            return false;
        Reservation charge(account, 0);
        if (!charge.tryExtend(slack))
            return false;
        auto *grown = static_cast<std::byte *>(allocation::resize(bytes, length + slack));
        if (!grown)
            return false;
        charge.commit();
        std::get<Window>(*owner).base.reset(grown);
        adopted = std::move(owner);
        bytes = grown;
        reserved += slack;
        budget.chargeStorage(slack + sizeof(Owner));
    }
    auto *window = std::get_if<Window>(adopted.get());
    if (!window)
        return false;
    auto *base = window->base.get();
    const bool right = to > from;
    auto *limit = base + slack;
    if ((right && bytes < base + distance) || (!right && bytes > limit - distance)) {
        auto *anchor = right ? limit : base;
        moveBufferBytes(anchor, bytes, length);
        bytes = anchor;
    }
    // New [to, to+count) already addresses the old [from, from+count).
    // The two exterior ranges cannot cross because distance <= count.
    auto *next = right ? bytes - distance : bytes + distance;
    const uint32_t end = to + count;
    moveBufferBytes(next, bytes, to);
    moveBufferBytes(next + end, bytes + end, length - end);
    bytes = next;
    return true;
}

void BufferBytes::resize(size_t count, size_t initialMaximum) {
    constexpr size_t demandZeroThreshold = 256 * 1024;
    if (count > UINT32_MAX)
        throw std::bad_array_new_length();
    finishRange();
    if (const auto *copy = slice())
        materialize(*copy);
    if (auto *window = adopted ? std::get_if<Window>(adopted.get()) : nullptr) {
        auto *base = window->base.release();
        std::memmove(base, bytes, length);
        bytes = base;
        exposed = uint32_t(reserved);
        adopted.reset();
    }
    if (adopted) {
        auto *vector = std::get_if<Vector>(adopted.get());
        if (!vector)
            throw std::length_error("external ArrayBuffer has a fixed size");
        if (count <= reserved || (!account && count < demandZeroThreshold)) {
            vector->resize(count);
            updateVector(*vector);
            return;
        }
    } else if (count <= reserved) {
        if (count < length && reserved >= demandZeroThreshold && count <= reserved / 4) {
            if (!count) {
                BufferBytes{}.swap(*this);
                return;
            }
            // Shrinking can release backing storage without making the
            // logical resize depend on successful reallocation.
            if (auto *smaller = static_cast<std::byte *>(allocation::resize(bytes, count))) {
                if (account)
                    account->release(reserved - count);
                bytes = smaller;
                reserved = count;
                length = exposed = uint32_t(count);
                return;
            }
        }
        // The virgin part of a demand-zero allocation becomes visible as zero.
        const auto reused = std::min(uint32_t(count), exposed);
        if (reused > length)
            std::memset(bytes + length, 0, reused - length);
        length = uint32_t(count);
        exposed = std::max(exposed, length);
        return;
    }

    BufferBytes replacement;
    auto *owner = account ? account : activeAccount;
    Reservation charge(owner, count - reserved);
    // Preserve amortized growth, but never reject a resize for optional slack.
    const size_t slack = !reserved && initialMaximum > count && initialMaximum <= UINT32_MAX
                             ? std::min(count / 2, initialMaximum - count)
                             : std::max(count, reserved + std::min(reserved / 2, UINT32_MAX - reserved)) - count;
    replacement.reserved = count;
    if (slack) {
        Reservation extra(owner, 0);
        if (extra.tryExtend(slack)) {
            replacement.bytes = static_cast<std::byte *>(allocation::zeroed(count + slack));
            if (replacement.bytes) {
                replacement.reserved += slack;
                extra.commit();
            }
        }
    }
    if (!replacement.bytes)
        replacement.bytes = static_cast<std::byte *>(allocation::zeroed(count));
    if (!replacement.bytes)
        throw std::bad_alloc();
    replacement.account = owner;
    account = nullptr;
    charge.commit();
    if (length)
        std::memcpy(replacement.bytes, bytes, length);
    replacement.length = replacement.exposed = uint32_t(count);
    swap(replacement);
}
} // namespace rockjs
