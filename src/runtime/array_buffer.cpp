#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>

namespace rockjs {
namespace {
void traceBufferAllocation(AllocationBudget &budget, const BufferBytes &bytes) {
    if (auto *trace = budget.allocationTrace()) [[unlikely]]
        if (const auto *address = bytes.data())
            trace->allocated(address, bytes.capacity());
}
} // namespace

std::mutex &BufferStorage::sharedAccess() {
    // An embedding context with static storage can use the lock during teardown.
    alignas(std::mutex) static std::byte storage[sizeof(std::mutex)];
    static auto *const access = std::construct_at(reinterpret_cast<std::mutex *>(storage));
    return *access;
}

Object *Machine::createBuffer(uint64_t bytes, bool shared, std::optional<uint64_t> maximum) {
    if (bytes > maxBufferBytes)
        error("RangeError", "invalid array buffer length");
    if (maximum && *maximum > maxBufferBytes)
        error("RangeError", "invalid max array buffer length");
    if (maximum && bytes > *maximum)
        error("RangeError", "invalid array buffer max length");
    auto *object = make(Flavor::Buffer, shared ? sharedBufferProto : bufferProto);
    auto &storage = payload<BufferObject>(object);
    object->length = uint32_t(bytes);
    try {
        if (shared) {
            storage.attach(std::make_shared<SharedBufferBytes>(uint32_t(bytes), maximum));
            heap.chargeStorage(maximum ? storage.capacity() : bytes);
        } else {
            storage.editLocal().resize(size_t(bytes), maximum.value_or(0));
            heap.chargeStorage(storage.local().capacity());
            traceBufferAllocation(heap.allocationBudget(), storage.local());
            storage.growable = maximum.has_value();
            storage.maximum = uint32_t(maximum.value_or(bytes));
        }
    } catch (const std::bad_alloc &) {
        error("InternalError", "out of memory");
    }
    return object;
}
Object *Machine::createBuffer(std::vector<std::byte> bytes) {
    if (bytes.size() > maxBufferBytes)
        error("RangeError", "buffer allocation limit");
    return adoptBufferStorage(BufferBytes(std::move(bytes)));
}
Object *Machine::adoptBufferStorage(BufferBytes bytes) {
    assert(bytes.size() <= maxBufferBytes);
    auto *object = make(Flavor::Buffer, bufferProto);
    auto &storage = payload<BufferObject>(object);
    storage.maximum = object->length = uint32_t(bytes.size());
    heap.chargeStorage(bytes.allocationCost());
    storage.editLocal() = std::move(bytes);
    traceBufferAllocation(heap.allocationBudget(), storage.local());
    return object;
}
Object *Machine::adoptSharedBufferStorage(BufferBytes bytes) {
    assert(bytes.size() <= maxBufferBytes);
    const auto capacity = bytes.capacity();
    try {
        auto backing = std::make_shared<SharedBufferBytes>(std::move(bytes));
        auto *object = make(Flavor::Buffer, sharedBufferProto);
        object->length = backing->maximum;
        payload<BufferObject>(object).attach(std::move(backing));
        heap.chargeStorage(capacity);
        return object;
    } catch (const std::bad_alloc &) {
        error("InternalError", "out of memory");
    }
}
Object *Machine::createBufferCopy(std::span<const std::byte> data) {
    constexpr size_t minimumSparse = 256 * 1024;
    static constexpr std::array<std::byte, 4096> zeros{};
    if (data.size() < minimumSparse || std::memcmp(data.data() + data.size() / 2, zeros.data(), zeros.size()))
        return createBuffer(std::vector<std::byte>(data.begin(), data.end()));

    // Preserve demand-zero storage when the serialized buffer contains empty pages.
    auto *target = createBuffer(data.size());
    const auto output = payload<BufferObject>(target).editLocal().view();
    for (size_t offset = 0; offset < data.size(); offset += zeros.size()) {
        const auto part = data.subspan(offset, std::min(zeros.size(), data.size() - offset));
        if (std::memcmp(part.data(), zeros.data(), part.size()))
            std::memcpy(output.data() + offset, part.data(), part.size());
    }
    return target;
}
void Machine::detachBuffer(BufferStorage &buffer) {
    if (auto *trace = heap.allocationBudget().allocationTrace()) [[unlikely]]
        if (const auto *address = buffer.local().data())
            trace->released(address);
    buffer.detach();
}
Value Machine::bufferBuiltin(Native n, Value self, std::span<const Value> args, bool construct,
                             Object *newTarget) {
    using N = Native;
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    bool shared = n >= N::SharedBufferCtor && n <= N::SharedBufferSlice;
    if (n == N::BufferCtor || n == N::SharedBufferCtor) {
        if (!construct)
            error("TypeError", "constructor requires new");
        auto length = toIndex(arg(0));
        std::optional<uint64_t> maximum;
        if (arg(1).is(Tag::Object)) {
            auto value = get(arg(1), "maxByteLength");
            if (!value.is(Tag::Undefined))
                maximum = toIndex(value);
        }
        if (maximum && length > *maximum)
            error("RangeError", "invalid array buffer max length");
        auto *prototype = newTarget ? prototypeFromConstructor(newTarget, n) : nullptr;
        auto *buffer = createBuffer(length, shared, maximum);
        if (prototype)
            buffer->prototype = prototype;
        return obj(buffer);
    }
    if (construct)
        error("TypeError", "buffer method is not a constructor");
    auto relative = [&](Value v, uint32_t length) {
        double x = std::trunc(number(v));
        if (std::isnan(x))
            x = 0;
        return uint32_t(std::clamp(x < 0 ? length + x : x, 0., double(length)));
    };
    if (n == N::BufferSlice || n == N::BufferSliceImmutable || n == N::SharedBufferSlice) {
        auto *source = self.is(Tag::Object) ? payloadIf<BufferObject>(self.object()) : nullptr;
        if (!source || source->detached || source->shared() != shared)
            error("TypeError", "invalid ArrayBuffer");
        uint32_t length = uint32_t(source->size());
        auto start = relative(arg(0), length);
        auto end = arg(1).is(Tag::Undefined) ? length : relative(arg(1), length);
        auto count = end > start ? end - start : 0;
        if (n == N::BufferSliceImmutable) {
            if (source->detached)
                error("TypeError", "detached buffer");
            if (source->size() < end)
                error("RangeError", "slice end is outside the resized buffer");
            auto *result = createBuffer(count);
            auto &dest = payload<BufferObject>(result);
            source->copyTo(dest, start, 0, count);
            dest.makeImmutable();
            return obj(result);
        }
        Value ctor = get(self, "constructor");
        Value species;
        if (!ctor.is(Tag::Undefined)) {
            if (!ctor.is(Tag::Object))
                error("TypeError", "invalid buffer constructor");
            species = get(ctor, propertyKey(speciesSymbol));
        }
        Value result;
        if (species.nullish())
            result = obj(createBuffer(count, shared));
        else {
            if (!constructible(species))
                error("TypeError", "invalid buffer species");
            Value bytes = Value::number(count);
            result = call(species, {}, std::span<const Value>(&bytes, 1), true);
        }
        auto *dest = result.is(Tag::Object) ? payloadIf<BufferObject>(result.object()) : nullptr;
        if (!dest || dest->aliases(*source) || dest->detached || source->detached || dest->shared() != shared ||
            dest->isImmutable() || dest->size() < count)
            error("TypeError", "invalid slice result");
        const auto current = uint32_t(source->size());
        count = std::min(count, current - std::min(start, current));
        source->copyTo(*dest, start, 0, count);
        return result;
    }
    auto *storage = self.is(Tag::Object) ? payloadIf<BufferObject>(self.object()) : nullptr;
    if (!storage || storage->shared() != shared)
        error("TypeError", "invalid buffer receiver");
    if (n == N::BufferDetached)
        return Value::boolean(storage->detached);
    if (n == N::BufferImmutable)
        return Value::boolean(storage->isImmutable());
    if (n == N::BufferTransfer || n == N::BufferTransferFixed || n == N::BufferTransferImmutable) {
        auto requested = arg(0);
        uint64_t count = requested.is(Tag::Undefined) ? storage->size() : toIndex(requested);
        if (storage->detached)
            error("TypeError", "detached buffer");
        if (storage->isImmutable())
            error("TypeError", "cannot transfer an immutable buffer");
        const auto size = storage->size();
        const auto maximum = storage->growable && n == N::BufferTransfer
                                 ? std::optional<uint64_t>(storage->maximum)
                                 : std::nullopt;
        const bool reuseStorage = count == size &&
                                  (n != N::BufferTransferImmutable || !storage->local().external());
        auto *out = createBuffer(reuseStorage ? 0 : count, false, maximum);
        auto &data = payload<BufferObject>(out);
        if (reuseStorage) {
            data.editLocal().swap(storage->editLocal());
            out->length = uint32_t(size);
            data.maximum = uint32_t(maximum.value_or(size));
        } else {
            storage->copyTo(data, 0, 0, std::min<size_t>(count, size));
        }
        if (n == N::BufferTransferImmutable)
            data.makeImmutable();
        detachBuffer(*storage);
        self.object()->length = 0;
        return obj(out);
    }
    if (n == N::SharedBufferGrowable || n == N::BufferResizable)
        return Value::boolean(storage->growable);
    if (n == N::SharedBufferMax || n == N::BufferMax)
        return Value::number(storage->detached ? 0 : storage->maximum);
    if (n == N::SharedBufferGrow || n == N::BufferResize) {
        if (!storage->growable)
            error("TypeError", "buffer has fixed length");
        auto length = toIndex(arg(0));
        if (storage->detached)
            error("TypeError", "detached buffer");
        auto *trace = shared ? nullptr : heap.allocationBudget().allocationTrace();
        const auto previous = trace ? reinterpret_cast<uintptr_t>(storage->local().data()) : 0;
        const auto previousCapacity = trace ? storage->local().capacity() : 0;
        size_t allocated;
        try {
            if (length > storage->maximum || !storage->resize(size_t(length), allocated))
                error("RangeError", "invalid shared buffer length");
        } catch (const std::bad_alloc &) {
            error("InternalError", "out of memory");
        }
        if (trace) [[unlikely]] {
            const auto &bytes = storage->local();
            if (previous != reinterpret_cast<uintptr_t>(bytes.data()) || previousCapacity != bytes.capacity()) {
                if (previous)
                    trace->released(previous);
                if (bytes.data())
                    trace->allocated(bytes.data(), bytes.capacity());
            }
        }
        heap.chargeStorage(allocated);
        self.object()->length = uint32_t(length);
        return {};
    }
    return Value::number(storage->size());
}
} // namespace rockjs
