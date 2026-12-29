#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace rockjs {
Value Machine::typedCreate(Value ctor, std::span<const Value> args, uint64_t minimum, TypedAccess access) {
    if (!constructible(ctor))
        error("TypeError", "expected typed array constructor");
    Value result = call(ctor, {}, args, true);
    auto *view = result.is(Tag::Object) ? payloadIf<ViewObject>(result.object()) : nullptr;
    if (!view || view->outOfBounds() || view->length() < minimum ||
        (access == TypedAccess::Write && view->immutable()))
        error("TypeError", "constructor returned an invalid typed array");
    return result;
}

bool Machine::intrinsicTypedSpecies(Object *receiver, ElementType type) {
    if (hasMultipleRealms || hasNativeStackLimit() || receiver->shape() || receiver->dictionary() ||
        receiver->prototype != typedProtos[size_t(type)])
        return false;
    // Check both links of SpeciesConstructor without running any JS.
    // Data properties can be replaced without changing the object's shape.
    auto *proto = receiver->prototype;
    auto *ctor = typedConstructors[size_t(type)];
    if (!proto || proto->shape() || !ctor || ctor->shape() || ctor->prototype != typedArrayConstructor ||
        !typedArrayConstructor || typedArrayConstructor->shape())
        return false;
    auto &cache = typedSpeciesCache;
    const std::array revisions{proto->propertyRevision(), ctor->propertyRevision(),
                               typedArrayConstructor->propertyRevision()};
    if (cache.prototype != proto || cache.revisions != revisions) {
        const auto key = propertyKey(speciesSymbol);
        if (ctor->findProperty(key))
            return false;
        // All three holders are rooted intrinsics. Reusing a descriptor
        // requires the same holders and no structural changes.
        cache = {proto, revisions, proto->findProperty("constructor"), typedArrayConstructor->findProperty(key)};
    }
    const auto *link = cache.constructor;
    if (!link || link->isAccessor() || !link->data().is(Tag::Object) || link->data().object() != ctor)
        return false;
    const auto *species = cache.species;
    if (!species || !species->isAccessor())
        return false;
    const auto getter = species->getter();
    if (!getter.is(Tag::Object) || getter.object()->flavor != Flavor::Native ||
        getter.object()->functionIndex() != int(Native::IteratorSelf))
        return false;
    return true;
}

Value Machine::typedSpeciesConstructor(Value source) {
    auto &view = payload<ViewObject>(source.object());
    if (intrinsicTypedSpecies(source.object(), view.type))
        return obj(typedConstructors[size_t(view.type)]);
    auto species = get(source, "constructor");
    if (!species.is(Tag::Undefined)) {
        if (!species.is(Tag::Object))
            error("TypeError", "invalid typed array constructor");
        species = get(species, propertyKey(speciesSymbol));
    }
    if (species.nullish()) {
        if (!typedConstructors[int(view.type)])
            globalInitializers.load(IntrinsicFamily(unsigned(IntrinsicFamily::TypedI8) + unsigned(view.type)));
        species = obj(typedConstructors[int(view.type)]);
    }
    return species;
}

Value Machine::typedSpecies(Value source, std::span<const Value> args, uint64_t minimum,
                            TypedAccess access, Value species) {
    auto &view = payload<ViewObject>(source.object());
    if (species.is(Tag::Empty))
        species = typedSpeciesConstructor(source);
    auto result = typedCreate(species, args, minimum, access);
    // QuickJS defers content conversion until each element is actually
    // stored. A view-only operation can therefore return either family.
    if (!program.quickJSCompatibility && payload<ViewObject>(result.object()).bigElements() != view.bigElements())
        error("TypeError", "incompatible typed array species");
    return result;
}

Value Machine::typedStatic(Native n, Value ctor, std::span<const Value> args) {
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    if (!constructible(ctor))
        error("TypeError", "expected typed array constructor");
    auto input = arg(0), mapper = arg(1);
    bool from = n == Native::TypedFrom;
    bool mapping = from && !mapper.is(Tag::Undefined);
    if (mapping && (!mapper.is(Tag::Object) || !mapper.object()->callable()))
        error("TypeError", "invalid mapping function");
    std::vector<Value> collected;
    bool indexed = false;
    uint64_t count = args.size();
    if (from) {
        auto factory = get(input, iteratorKeyName);
        indexed = factory.nullish();
        if (indexed) {
            double length = std::trunc(number(get(input, "length")));
            count = uint64_t(std::min(9007199254740991., std::max(0., length)));
        } else {
            auto *it = iteratorFrom(input, factory);
            Value v;
            while (advance(it, v))
                collected.push_back(v);
            count = collected.size();
        }
    }
    Value size = Value::number(count);
    auto result = typedCreate(ctor, {&size, 1}, count);
    auto &view = payload<ViewObject>(result.object());
    if (!indexed) {
        // Iterable input has already been exhausted and the destination
        // constructor has run. Neither step can be skipped or reordered.
        const auto values = from ? std::span<const Value>(collected) : args;
        if (mapping ? mapCollectedElements(view, mapper, values) : storePrimitiveElements(view, 0, values))
            return result;
    }
    for (uint64_t i = 0; i < count; ++i) {
        Value v = !from ? args[i] : indexed ? get(input, std::to_string(i)) : collected[i];
        if (mapping) {
            Value arguments[] = {v, Value::number(i)};
            v = call(mapper, arg(2), arguments);
        }
        setTypedElement(view, uint32_t(i), v);
    }
    return result;
}

namespace {
bool searchMethod(TypedMethod op) {
    using M = TypedMethod;
    return op == M::Includes || op == M::IndexOf || op == M::LastIndexOf;
}

// fromIndex is already truncated. The original length determines which
// indices to visit. Coercion can reduce the number of live elements, but
// includes still reads missing indices as undefined.
Value searchView(TypedSearch &search, const TypedView &view, TypedMethod op, Value needle,
                 uint32_t length, uint32_t available, double from, bool compat) {
    const bool reverse = op == TypedMethod::LastIndexOf;
    const bool includes = op == TypedMethod::Includes;
    const double i = from < 0 ? from + length : from;
    const uint32_t begin = reverse ? 0 : uint32_t(std::clamp(i, 0., double(length)));
    const uint32_t end = reverse ? uint32_t(std::clamp(i + 1, 0., double(length))) : length;
    const uint32_t live = std::min(end, available);
    if (includes && needle.is(Tag::Undefined))
        return Value::boolean(begin < end && live < end);
    const auto found = begin < live ? search.find(view, needle, begin, live, reverse, includes, compat) : -1;
    return includes ? Value::boolean(found >= 0) : Value::number(found);
}

// A direct native call must neither run user code nor raise a JS error.
// Keep all coercions, invalid receivers and throwing paths in the native frame.
bool directTypedMethod(TypedMethod op, const TypedView &view, std::span<const Value> args) {
    using M = TypedMethod;
    if (view.outOfBounds())
        return false;
    auto numeric = [&](size_t i) {
        return i >= args.size() || args[i].is(Tag::Number) || args[i].is(Tag::Undefined);
    };
    switch (op) {
    case M::At:
        return numeric(0);
    case M::Reverse:
        return !view.immutable();
    case M::With:
        return args.size() >= 2 && args[0].is(Tag::Number) &&
               args[0].asNumber() >= 0 && args[0].asNumber() < view.length() &&
               args[1].is(view.bigElements() ? Tag::BigInt : Tag::Number);
    case M::ToReversed:
        return true;
    default:
        return false;
    }
}

// Read the byte length once. No JavaScript can run between this check
// and the write, and growable shared buffers cannot shrink.
std::optional<uint32_t> checkedLength(const TypedView &view, const BufferStorage &storage) {
    const auto size = storage.size();
    if (storage.detached || size < view.byteEnd)
        return {};
    return view.tracksLength ? uint32_t((size - view.offset) / elementSize(view.type)) : view.fixedLength;
}

bool setTypedView(Value self, std::span<const Value> args, TypedCopyRecord &last, AllocationBudget &budget) {
    if (!self.is(Tag::Object) || args.empty() || !args[0].is(Tag::Object))
        return false;
    const auto *dest = payloadIf<ViewObject>(self.object());
    const auto *source = payloadIf<ViewObject>(args[0].object());
    if (!dest || !source || source->bigElements() != dest->bigElements())
        return false;
    auto &output = payload<BufferObject>(dest->buffer);
    auto &input = payload<BufferObject>(source->buffer);
    const auto limit = checkedLength(*dest, output), count = checkedLength(*source, input);
    if (!limit || !count || output.isImmutable() || *count > *limit)
        return false;
    uint32_t offset = 0;
    if (args.size() > 1 && !args[1].is(Tag::Undefined)) {
        if (!args[1].is(Tag::Number))
            return false;
        const double start = std::trunc(args[1].asNumber());
        if (!(start >= 0 && start <= *limit - *count))
            return false;
        offset = uint32_t(start);
    }
    auto bytes = source->tracksLength ? *count * elementSize(source->type) : source->byteEnd - source->offset;
    // Shared and overlapping copies with conversions depend on the active
    // dialect's read order. Keep them on the general path.
    if (bytes >= BufferBytes::minimumSnapshotBytes && source->buffer != dest->buffer &&
        input.tracksWrites() && output.tracksWrites())
        last.transfer(*dest, offset, *source, *count, budget);
    else if (source->type == dest->type)
        input.copyTo(output, source->offset, dest->offset + offset * elementSize(dest->type), bytes);
    else
        return false;
    return true;
}

bool relativeIndices(std::span<const Value> args, uint32_t length, std::span<uint32_t> bounds, size_t first = 0) {
    for (size_t i = first; i < std::min(bounds.size(), args.size()); ++i) {
        if (args[i].is(Tag::Undefined))
            continue;
        if (!args[i].is(Tag::Number))
            return false;
        double x = std::trunc(args[i].asNumber());
        if (x < 0)
            x += length;
        bounds[i] = x > 0 ? uint32_t(std::min(x, double(length))) : 0;
    }
    return true;
}

bool editTypedView(TypedMethod op, const TypedView &view, std::span<const Value> args,
                   TypedEdits &edits, AllocationBudget &budget) {
    auto &storage = payload<BufferObject>(view.buffer);
    const auto length = checkedLength(view, storage);
    if (!length || storage.isImmutable())
        return false;
    const bool filling = op == TypedMethod::Fill;
    if (filling && (args.empty() || !args.front().is(view.bigElements() ? Tag::BigInt : Tag::Number)))
        return false;
    uint32_t bounds[] = {0, 0, *length};
    if (!relativeIndices(args, *length, bounds, filling ? 1 : 0))
        return false;
    const auto [to, first, end] = bounds;
    if (first >= end)
        return true;
    if (filling)
        edits.fill(view, first, end - first, args.front(), budget);
    else if (to != first && to < *length)
        edits.copyWithin(view, to, first, std::min(end - first, *length - to), budget);
    return true;
}
} // namespace

Value Machine::primitiveTypedSlice(Native id, Object *receiver, const TypedView &view,
                                   std::span<const Value> args) {
    const auto &storage = payload<BufferObject>(view.buffer);
    if (storage.detached || storage.growable || storage.shared())
        return Value::empty();
    const auto length = view.fixedLength;
    uint32_t bounds[]{0, length};
    if (!relativeIndices(args, length, bounds) || !intrinsicTypedSpecies(receiver, view.type))
        return Value::empty();
    const auto [first, end] = bounds;
    const auto count = end > first ? end - first : 0;
    const auto width = elementSize(view.type);
    const auto offset = view.offset + first * width;
    if (id == Native::Subarray)
        return obj(createTypedView(view.buffer, view.type, offset, count));
    auto *copy = snapshotTypedBuffer(view, first, count);
    if (!copy) {
        copy = createBuffer(count * width);
        storage.copyTo(payload<BufferObject>(copy), offset, 0, count * width);
    }
    return obj(createTypedView(copy, view.type, 0, count));
}

Value Machine::primitiveTypedCall(Native id, Value receiver, std::span<const Value> args) {
    if (id == Native::ViewSet)
        return setTypedView(receiver, args, lastTypedCopy, heap.allocationBudget()) ? Value{} : Value::empty();
    if (!receiver.is(Tag::Object) || receiver.object()->flavor != Flavor::Typed)
        return Value::empty();
    const auto &view = payload<ViewObject>(receiver.object());
    if (id == Native::ViewSlice || id == Native::Subarray)
        return primitiveTypedSlice(id, receiver.object(), view, args);
    const auto op = TypedMethod(int(id) - int(Native::TypedMethodFirst));
    if (searchMethod(op)) {
        // Reject conversions that may execute user code before reading
        // the length once for the entire search.
        if (args.size() > 1 && !args[1].is(Tag::Number) && !args[1].is(Tag::Undefined))
            return Value::empty();
        const auto length = checkedLength(view, payload<BufferObject>(view.buffer));
        if (!length)
            return Value::empty();
        double from = 0;
        if (args.size() < 2)
            from = op == TypedMethod::LastIndexOf ? *length : 0;
        else if (args[1].is(Tag::Number) && !std::isnan(args[1].asNumber()))
            from = std::trunc(args[1].asNumber());
        return searchView(typedSearch, view, op, args.empty() ? Value{} : args[0],
                          *length, *length, from, program.quickJSCompatibility);
    }
    if (op == TypedMethod::Fill || op == TypedMethod::CopyWithin)
        return editTypedView(op, view, args, typedEdits, heap.allocationBudget()) ? receiver : Value::empty();
    if (directTypedMethod(op, view, args))
        return typedMethod(op, receiver, args);
    return Value::empty();
}

Value Machine::typedMethod(TypedMethod op, Value self, std::span<const Value> args) {
    using M = TypedMethod;
    auto *view = self.is(Tag::Object) ? payloadIf<ViewObject>(self.object()) : nullptr;
    if (!view || view->outOfBounds())
        error("TypeError", "invalid typed array receiver");
    if ((op == M::CopyWithin || op == M::Fill || op == M::Reverse || op == M::Sort) && view->immutable())
        error("TypeError", "cannot modify an immutable buffer");
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto integer = [&](Value value) {
        double x = value.is(Tag::Number) ? value.asNumber() : number(value);
        return std::isnan(x) ? 0. : std::trunc(x);
    };
    uint32_t length = view->length();
    auto relative = [&](double i) { return i < 0 ? i + length : i; };
    auto bound = [&](Value v) { return uint32_t(std::clamp(relative(integer(v)), 0., double(length))); };
    auto convert = [&](Value v) {
        if (view->bigElements())
            return v.is(Tag::BigInt) ? v : toBigInt(v);
        return v.is(Tag::Number) ? v : Value::number(number(v), heap);
    };
    auto read = [&](uint32_t i) { return i < view->length() ? typedElement(*view, i) : Value{}; };
    auto callback = arg(0);
    Value size = Value::number(length);
    unsigned width = elementSize(view->type);
    // Change-by-copy methods use the intrinsic type and ignore @@species.
    auto fresh = [&](Object *copy = nullptr) {
        auto *backing = copy ? copy : createBuffer(uint64_t(length) * width);
        return obj(createTypedView(backing, view->type, 0, length));
    };
    if (op == M::Keys || op == M::Values || op == M::Entries) {
        return obj(builtinIterator(self, op == M::Keys      ? IteratorState::IndexedKeys
                                         : op == M::Entries ? IteratorState::IndexedEntries : 0));
    }
    if (op == M::Join || op == M::ToLocaleString) {
        auto separator = op == M::Join && !callback.is(Tag::Undefined) ? toString(callback) : u",";
        if (op == M::Join && !payload<BufferObject>(view->buffer).shared())
            return joinTypedElements(*view, length, separator);
        std::u16string out;
        for (uint32_t i = 0; i < length; ++i) {
            if (i)
                out += separator;
            auto v = read(i);
            if (!v.nullish()) {
                if (op == M::ToLocaleString)
                    v = call(get(v, "toLocaleString"), v, {});
                out += toString(v);
            }
        }
        return string(std::move(out));
    }
    if (op == M::Sort || op == M::ToSorted) {
        if (!callback.is(Tag::Undefined) &&
            (!callback.is(Tag::Object) || !callback.object()->callable()))
            error("TypeError", "invalid comparator");
        auto result = op == M::Sort ? self : fresh();
        auto &dest = payload<ViewObject>(result.object());
        sortTyped(*view, dest, length, callback);
        return result;
    }
    if (op == M::At || op == M::With) {
        double index = relative(integer(callback));
        if (op == M::At)
            return index < 0 || index >= length ? Value{} : read(uint32_t(index));
        auto next = convert(arg(1));
        const auto live = view->length();
        if (index < 0 || index >= live)
            error("RangeError", "invalid replacement index");
        if (live == length && size_t(length) * width >= BufferBytes::minimumSnapshotBytes) {
            BufferEdit edit{.position = uint32_t(index) * width, .width = uint8_t(width)};
            encodeElement(view->type, next, edit.replacement.data());
            if (auto *copy = snapshotTypedBuffer(*view, 0, length, edit))
                return fresh(copy);
        }
        auto result = fresh();
        auto &dest = payload<ViewObject>(result.object());
        // Coercion can resize the source. A short source takes the numeric
        // conversion path, including NaN conversion for the surviving prefix.
        if (live < length && (view->type == ElementType::F16 || view->type == ElementType::F32)) {
            for (uint32_t i = 0; i < live; ++i)
                writeElement(dest, i, readElement(*view, i));
        } else {
            payload<BufferObject>(view->buffer).copyTo(payload<BufferObject>(dest.buffer), view->offset, 0,
                                                       size_t(std::min(length, live)) * width);
        }
        if (index < length)
            setTypedElement(dest, uint32_t(index), next);
        if (live < length) {
            if (view->bigElements())
                error("TypeError", "cannot convert to BigInt");
            fillElements(dest, live, length - live, 1, std::numeric_limits<double>::quiet_NaN());
        }
        return result;
    }
    if (op == M::Fill) {
        auto value = convert(callback);
        auto begin = bound(arg(1)), end = arg(2).is(Tag::Undefined) ? length : bound(arg(2));
        if (view->outOfBounds())
            error("TypeError", "invalid typed array after conversion");
        end = std::min(end, view->length());
        if (begin < end) {
            if (view->bigElements())
                fillBigElements(*view, begin, end - begin, value.big().low64());
            else
                fillElements(*view, begin, end - begin, 1, value.asNumber());
        }
        return self;
    }
    if (op == M::CopyWithin) {
        auto dest = bound(callback), first = bound(arg(1)),
             last = arg(2).is(Tag::Undefined) ? length : bound(arg(2));
        if (last > first && dest < length) {
            if (view->outOfBounds())
                error("TypeError", "invalid typed array after conversion");
            auto now = view->length();
            if (dest >= now || first >= now)
                return self;
            size_t count = std::min({length - dest, last - first, now - dest, now - first});
            auto &storage = payload<BufferObject>(view->buffer);
            storage.copyTo(storage, view->offset + first * width, view->offset + dest * width, count * width);
        }
        return self;
    }
    if (op == M::ToReversed) {
        if (auto *copy = snapshotTypedBuffer(*view, 0, length, {.width = uint8_t(width)}))
            return fresh(copy);
        auto result = fresh();
        auto &dest = payload<ViewObject>(result.object());
        copyReversedElements(*view, length, payload<BufferObject>(dest.buffer).editLocal().view());
        return result;
    }
    if (op == M::Reverse) {
        reverseElements(*view, length);
        return self;
    }
    if (searchMethod(op)) {
        const double from = length && args.size() > 1 ? integer(arg(1)) : op == M::LastIndexOf ? length : 0;
        return searchView(typedSearch, *view, op, callback, length, view->length(), from,
                          program.quickJSCompatibility);
    }
    return typedIteration(op, self, args, length);
}
} // namespace rockjs
