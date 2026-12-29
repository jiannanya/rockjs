#include "runtime/decimal_parse.hpp"
#include "runtime/typed_encoding.hpp"
#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
namespace rockjs {
bool TypedView::outOfBounds() const {
    const auto &storage = payload<BufferObject>(buffer);
    return storage.size() < byteEnd || storage.detached;
}
uint32_t TypedView::length() const {
    auto bytes = payload<BufferObject>(buffer).size();
    return bytes < byteEnd ? 0 : tracksLength ? uint32_t((bytes - offset) / elementSize(type)) : fixedLength;
}
unsigned elementSize(ElementType t) {
    constexpr unsigned sizes[] = {1, 1, 1, 2, 2, 4, 4, 4, 8, 2, 8, 8};
    static_assert(std::size(sizes) == unsigned(ElementType::BigU64) + 1);
    return sizes[int(t)];
}
namespace {
template <class T> T read(const std::byte *ptr) {
    T v;
    std::memcpy(&v, ptr, sizeof v);
    return v;
}
template <class T> void write(std::byte *ptr, T v) {
    std::memcpy(ptr, &v, sizeof v);
}
template <class Store> void storeNumericElement(ElementType type, double n, const Store &store) {
    withNumericEncoder(type, [&](auto encode) { store(encode(n)); });
}
} // namespace
double decodeElement(ElementType type, const std::byte *p) {
    switch (type) {
    case ElementType::I8:
        return read<int8_t>(p);
    case ElementType::U8:
    case ElementType::Clamped:
        return read<uint8_t>(p);
    case ElementType::I16:
        return read<int16_t>(p);
    case ElementType::U16:
        return read<uint16_t>(p);
    case ElementType::I32:
        return read<int32_t>(p);
    case ElementType::U32:
        return read<uint32_t>(p);
    case ElementType::F32:
        return read<float>(p);
    case ElementType::F64:
        return read<double>(p);
    case ElementType::F16:
        return decodeHalf(read<uint16_t>(p));
    case ElementType::BigI64:
    case ElementType::BigU64:
        std::abort();
    }
    return 0;
}
double readElement(const TypedView &view, uint32_t i) {
    const auto &storage = payload<BufferObject>(view.buffer);
    const unsigned width = elementSize(view.type);
    const size_t offset = view.offset + size_t(i) * width;
    if (!storage.shared())
        return decodeElement(view.type, storage.local().element(offset, width));
    return storage.withBytes([&](auto bytes) { return decodeElement(view.type, bytes.data() + offset); });
}
void encodeElement(ElementType type, Value converted, std::byte *output) {
    if (converted.is(Tag::BigInt))
        write(output, converted.big().low64());
    else
        storeNumericElement(type, converted.asNumber(), [&](auto value) { write(output, value); });
}
void writeElement(const TypedView &view, uint32_t i, double n) {
    auto &storage = payload<BufferObject>(view.buffer);
    const auto width = elementSize(view.type);
    storage.editRange(view.offset + size_t(i) * width, width, [&](auto bytes) {
        storeNumericElement(view.type, n, [&](auto value) { write(bytes.data(), value); });
    });
}
void fillElements(const TypedView &view, uint32_t first, uint32_t count, uint32_t stride, double n) {
    if (!count)
        return;
    auto &storage = payload<BufferObject>(view.buffer);
    if (storage.shared()) {
        for (uint32_t i = 0; i < count; ++i)
            writeElement(view, first + i * stride, n);
        return;
    }
    auto *data = storage.editLocal().view().data() + view.offset;
    storeNumericElement(view.type, n, [&](auto value) {
        constexpr size_t width = sizeof(value);
        auto *begin = data + size_t(first) * width;
        if (stride == 1) {
            if constexpr (width == 1) {
                std::memset(begin, int(value), count);
            } else {
                for (size_t i = 0; i < count; ++i)
                    write(begin + i * width, value);
            }
            return;
        }
        const size_t step = size_t(stride) * width;
        for (size_t i = 0; i < count; ++i)
            write(begin + i * step, value);
    });
}
Value Machine::typedBigInt(ElementType type, uint64_t bits) {
    if (type == ElementType::BigI64 || bits <= uint64_t(INT64_MAX))
        return bigWord(std::bit_cast<int64_t>(bits));
    return big(BigInt(bits));
}
static uint64_t readBigElement(const TypedView &view, uint32_t i) {
    assert(view.bigElements());
    const auto &storage = payload<BufferObject>(view.buffer);
    const auto offset = view.offset + size_t(i) * 8;
    if (!storage.shared())
        return read<uint64_t>(storage.local().element(offset, 8));
    return storage.withBytes([&](auto bytes) { return read<uint64_t>(bytes.data() + offset); });
}
double readBigAsNumber(const TypedView &view, uint32_t i) {
    const auto bits = readBigElement(view, i);
    return view.type == ElementType::BigI64 ? double(std::bit_cast<int64_t>(bits)) : double(bits);
}
Value Machine::typedElement(const TypedView &view, uint32_t i) {
    if (view.bigElements())
        return typedBigInt(view.type, readBigElement(view, i));
    return view.numericValue(readElement(view, i), program.quickJSCompatibility, heap);
}

bool Machine::setTypedElement(const TypedView &view, uint32_t i, Value value) {
    if (view.immutable())
        return false;
    if (view.bigElements()) {
        // Coercion can detach or resize the buffer. Even out-of-bounds
        // writes must attempt it before deciding whether to store.
        if (!value.is(Tag::BigInt))
            value = toBigInt(value);
        if (i < view.length()) {
            const auto bits = value.big().low64();
            payload<BufferObject>(view.buffer).editRange(view.offset + size_t(i) * 8, 8,
                                                        [&](auto bytes) { write(bytes.data(), bits); });
        }
    } else {
        const double x = value.is(Tag::Number) ? value.asNumber() : number(value);
        if (i < view.length())
            writeElement(view, i, x);
    }
    return true;
}
bool numericIndex(std::string_view k, uint32_t &out) {
    if (indexOf(k, out))
        return true;
    out = UINT32_MAX;
    if (k == "-0" || k == "NaN" || k == "Infinity" || k == "-Infinity")
        return true;
    if (k.empty() || ((k[0] < '0' || k[0] > '9') && k[0] != '-'))
        return false;
    NumberTextBuffer text;
    return numberText(parseDecimalNumber(k), text) == k;
}
void TypedConversion::discardDead() {
    if (source && (!source->marked || !result->marked))
        *this = {};
}

const TypedView *TypedConversion::previous(Object *input, ElementType type) const {
    if (source != input)
        return nullptr;
    const auto &from = payload<ViewObject>(source);
    const auto &to = payload<ViewObject>(result);
    if (to.type != type || !payload<BufferObject>(from.buffer).unchangedSince(inputObservation) ||
        !payload<BufferObject>(to.buffer).unchangedSince(outputObservation))
        return nullptr;
    return &to;
}

void TypedConversion::remember(Object *input, Object *output) {
    const auto &converted = payload<ViewObject>(output);
    auto &from = payload<BufferObject>(payload<ViewObject>(input).buffer);
    auto &to = payload<BufferObject>(converted.buffer);
    if (converted.byteEnd < BufferBytes::minimumSnapshotBytes || !from.tracksWrites() || !to.tracksWrites())
        return;
    source = input;
    result = output;
    inputObservation = from.observeContents();
    outputObservation = to.observeContents();
}

Object *Machine::snapshotTypedBuffer(const TypedView &view, uint32_t first, uint32_t count, BufferEdit edit) {
    const auto &storage = payload<BufferObject>(view.buffer);
    const unsigned width = elementSize(view.type);
    auto bytes = storage.snapshot(view.offset + size_t(first) * width, size_t(count) * width,
                                  heap.allocationBudget(), edit);
    return bytes ? adoptBufferStorage(std::move(*bytes)) : nullptr;
}
Object *Machine::createTypedView(Object *backing, ElementType type, uint32_t offset,
                                uint32_t length, bool tracksLength, Object *prototype) {
    if (!prototype && !typedProtos[int(type)])
        globalInitializers.load(IntrinsicFamily(unsigned(IntrinsicFamily::TypedI8) + unsigned(type)));
    const auto end = tracksLength ? offset : offset + length * elementSize(type);
    return heap.makeTypedView(prototype ? prototype : typedProtos[int(type)],
                              {backing, type, offset, length, end, tracksLength});
}
Value Machine::typedBuiltin(Native n, Value self, std::span<const Value> args, bool construct,
                            Object *newTarget) {
    using N = Native;
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto index = [&](Value v) {
        double x = std::trunc(number(v));
        if (std::isnan(x))
            x = 0;
        if (x < 0 || x > UINT32_MAX)
            error("RangeError", "invalid buffer offset or length");
        return uint32_t(x);
    };
    Object *subclassPrototype = nullptr;
    auto view = [&](Object *backing, ElementType type, uint32_t offset, uint32_t len,
                    bool tracks = false) {
        return createTypedView(backing, type, offset, len, tracks, subclassPrototype);
    };
    if (n == N::IsView)
        return Value::boolean(arg(0).is(Tag::Object) && (arg(0).object()->flavor == Flavor::Typed ||
                                                         arg(0).object()->flavor == Flavor::DataView));
    auto relative = [&](Value value, uint32_t length) {
        double x = std::trunc(number(value));
        if (std::isnan(x))
            x = 0;
        return uint32_t(std::clamp(x < 0 ? length + x : x, 0., double(length)));
    };
    if (n == N::AbstractTypedCtor)
        error("TypeError", "abstract TypedArray constructor");
    if (n >= N::I8Ctor && n <= N::BigU64Ctor) {
        if (!construct)
            error("TypeError", "constructor requires new");
        auto type = ElementType(int(n) - int(N::I8Ctor));
        auto size = elementSize(type);
        Value input = arg(0);
        uint64_t primitiveCount = input.is(Tag::Object) ? 0 : toIndex(input);
        if (newTarget)
            subclassPrototype = prototypeFromConstructor(newTarget, n);
        if (primitiveCount > maxBufferBytes / size)
            error("RangeError", "buffer allocation limit");
        if (input.is(Tag::Object) && payloadIf<BufferObject>(input.object())) {
            auto *b = input.object();
            auto offset = index(arg(1));
            if (offset % size)
                error("RangeError", "misaligned view offset");
            const auto &storage = payload<BufferObject>(b);
            bool automatic = arg(2).is(Tag::Undefined);
            uint64_t len = automatic ? 0 : index(arg(2));
            if (storage.detached)
                error("TypeError", "detached buffer");
            auto bytes = storage.size();
            if (offset > bytes)
                error("RangeError", "invalid view offset");
            uint64_t rest = bytes - offset;
            if ((automatic && !storage.growable && rest % size) || len * size > rest)
                error("RangeError", "invalid view length");
            return obj(view(b, type, offset, automatic ? uint32_t(rest / size) : uint32_t(len),
                            automatic && storage.growable));
        }
        if (input.is(Tag::Object)) {
            if (auto *source = payloadIf<ViewObject>(input.object())) {
                if (source->outOfBounds())
                    error("TypeError", "invalid source typed array");
                auto length = source->length();
                // Repeated conversions can share unchanged output bytes. Each
                // construction still creates a new buffer, view and prototype
                // association. The first edit detaches just that byte store.
                const auto *snapshot = source->type == type ? source : typedConversion.previous(input.object(), type);
                if (snapshot)
                    if (auto *copy = snapshotTypedBuffer(*snapshot, 0, length))
                        return obj(view(copy, type, 0, length));
                auto *copy = createBuffer(uint64_t(length) * size);
                auto *result = view(copy, type, 0, length);
                if (source->bigElements() != payload<ViewObject>(result).bigElements())
                    error("TypeError", "incompatible typed array content types");
                copyTypedElements(payload<ViewObject>(result), 0, *source, length);
                if (source->type != type)
                    typedConversion.remember(input.object(), result);
                return obj(result);
            }
        }
        std::vector<Value> items;
        bool iterable = false;
        uint32_t len;
        if (input.is(Tag::Object)) {
            auto factory = get(input, propertyKey(iteratorSymbol));
            iterable = !factory.nullish();
            if (iterable) {
                auto *it = iteratorFrom(input, factory);
                Value item;
                while (advance(it, item)) {
                    if (items.size() >= maxBufferBytes / size)
                        error("RangeError", "buffer allocation limit");
                    items.push_back(item);
                }
                len = uint32_t(items.size());
            } else {
                auto d = number(get(input, "length"));
                len = !(d > 0) ? 0 : index(Value::constant(d));
            }
        } else
            len = uint32_t(primitiveCount);
        auto *out = view(createBuffer(uint64_t(len) * size), type, 0, len);
        if (input.is(Tag::Object)) {
            auto &target = payload<ViewObject>(out);
            if (iterable && storePrimitiveElements(target, 0, items))
                return obj(out);
            for (uint32_t i = 0; i < len; ++i)
                setTypedElement(target, i, iterable ? items[i] : get(input, std::to_string(i)));
        }
        return obj(out);
    }
    if (!self.is(Tag::Object) || !payloadIf<ViewObject>(self.object()))
        error("TypeError", "invalid typed array");
    auto &v = payload<ViewObject>(self.object());
    auto size = elementSize(v.type);
    if (n == N::ViewLength)
        return Value::number(v.length());
    if (n == N::ViewBuffer)
        return obj(v.buffer);
    if (n == N::ViewOffset)
        return Value::number(v.outOfBounds() ? 0 : v.offset);
    if (n == N::ViewSize)
        return Value::number(uint64_t(v.length()) * size);
    if (n == N::ViewSet) {
        if (v.immutable())
            error("TypeError", "cannot set elements of an immutable buffer");
        // A negative offset fails immediately. The upper bound is checked
        // only after validating both views or reading the array-like length.
        double position = std::trunc(number(arg(1)));
        if (std::isnan(position))
            position = 0;
        if (position < 0)
            error("RangeError", "negative typed array offset");
        if (v.outOfBounds())
            error("TypeError", "invalid target typed array");
        const uint32_t targetLength = v.length();
        auto source = obj(toObject(arg(0)));
        auto *typed = payloadIf<ViewObject>(source.object());
        if (typed && typed->outOfBounds())
            error("TypeError", "invalid source typed array");
        const uint64_t length = typed ? typed->length() : arrayLikeLength(source);
        if (length > targetLength || position > targetLength - length)
            error("RangeError", "source exceeds destination");
        // QuickJS skips the content type check for an empty source.
        if (typed && typed->bigElements() != v.bigElements() && (length || !program.quickJSCompatibility))
            error("TypeError", "incompatible typed array content types");
        if (!length)
            return {};
        const uint32_t offset = uint32_t(position), count = uint32_t(length);
        if (typed) {
            // QuickJS reads and writes different element types in ascending
            // order, so an overlapping store can change a later input.
            const auto order = program.quickJSCompatibility && typed->type != v.type
                                   ? TypedCopyOrder::Forward
                                   : TypedCopyOrder::Snapshot;
            copyTypedElements(v, offset, *typed, count, order);
            return {};
        }
        const auto *array = source.object();
        if (array->flavor == Flavor::Array && !array->indexedFields && array->elements.size() >= count &&
            storePrimitiveElements(v, offset, array->elements.view().first(count)))
            return {};
        for (uint32_t i = 0; i < count; ++i)
            setTypedElement(v, offset + i, get(source, std::to_string(i)));
        return {};
    }
    if (n != N::Subarray && v.outOfBounds())
        error("TypeError", "invalid source typed array");
    auto originalLength = v.length();
    auto a = relative(arg(0), originalLength);
    auto b = arg(1).is(Tag::Undefined) ? originalLength : relative(arg(1), originalLength);
    auto count = b > a ? b - a : 0;
    auto start = v.offset + a * size;
    if (n == N::Subarray) {
        Value arguments[] = {obj(v.buffer), Value::number(start), Value::number(count)};
        bool tracks = v.tracksLength && arg(1).is(Tag::Undefined);
        return typedSpecies(self, std::span<const Value>(arguments, tracks ? 2 : 3), 0, TypedAccess::Read);
    }
    Value length = Value::number(count);
    const auto species = typedSpeciesConstructor(self);
    if (species.is(Tag::Object) && species.object() == typedConstructors[int(v.type)] &&
        count && !v.outOfBounds() && b <= v.length())
        if (auto *copy = snapshotTypedBuffer(v, a, count))
            return obj(createTypedView(copy, v.type, 0, count));
    auto result = typedSpecies(self, {&length, 1}, count, TypedAccess::Write, species);
    if (!count)
        return result;
    if (v.outOfBounds())
        error("TypeError", "invalid source typed array");
    count = std::min(count, v.length() - std::min(a, v.length()));
    auto &dest = payload<ViewObject>(result.object());
    if (v.type == dest.type) {
        // Slice reads and writes in forward order even when species supplies overlapping views.
        payload<BufferObject>(v.buffer).copyTo(payload<BufferObject>(dest.buffer), start, dest.offset,
                                              size_t(count) * size, true);
    } else {
        for (uint32_t i = 0; i < count; ++i)
            setTypedElement(dest, i, typedElement(v, a + i));
    }
    return result;
}
} // namespace rockjs
