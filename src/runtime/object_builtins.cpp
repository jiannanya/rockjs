#include "frontend/lexer.hpp"
#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <bit>

namespace rockjs {
Object *Machine::toObject(Value v) {
    if (v.is(Tag::Object))
        return v.object();
    if (v.nullish())
        error("TypeError", program.quickJSCompatibility ? "cannot convert to object"
                                                       : "expected object or coercible primitive");
    auto *proto = (v.is(Tag::BigInt) || v.is(Tag::Symbol)) ? symbolOrBigIntPrototype(v.tag())
                                                           : primitivePrototype(v.tag());
    return heap.make<BoxedPrimitive>(proto, v);
}

void Machine::defineProperties(Object *target, Value descriptors) {
    auto *source = toObject(descriptors);
    if (program.quickJSCompatibility) {
        // Snapshot enumerable keys first. Each completed definition is visible
        // to later getters, even when one of those getters or conversions throws.
        for (const auto &k : keys(source, true, true))
            descriptor(target, k, get(obj(source), k));
        return;
    }
    std::vector<std::pair<std::string, PropertyRequest>> pending;
    for (auto &k : keys(source, false, true)) {
        if (enumerableOwn(source, k))
            pending.emplace_back(k, readDescriptor(get(obj(source), k)));
    }
    for (auto &[key, request] : pending)
        applyDescriptor(target, key, request);
}

Value Machine::defineLegacyAccessor(Native method, Value receiver, Value key, Value callback) {
    auto *object = toObject(receiver);
    if (!callback.is(Tag::Object) || !callback.object()->callable())
        error("TypeError", "accessor must be callable");
    const auto property = propertyKey(key);
    const auto absent = Value::empty();
    const auto yes = Value::boolean(true);
    const bool getter = method == Native::DefineGetter;
    applyDescriptor(object, property,
                    {yes, yes, absent, absent, getter ? callback : absent,
                     getter ? absent : callback});
    return {};
}

Value Machine::enumerableShapeKeys(const Shape &shape) {
    if (!shapeKeys)
        shapeKeys = std::make_unique<std::array<ShapeKeys, shapeKeysCapacity>>();
    auto &entry = (*shapeKeys)[shapeKeysSlot(shape)];
    const bool repeated = entry.shape == &shape;
    if (repeated && entry.values)
        return makeSharedArray(*entry.values);

    size_t count = shape.size - std::popcount(shape.nonEnumerable);
    std::vector<Value> names(count);
    auto propertyName = [&](std::string_view key) {
        if (!repeated || key.size() >= 32)
            return text(key);
        if (std::ranges::all_of(key, [](unsigned char byte) { return byte < 128; }))
            return shortLatinString(key);
        return shortString(utf16(key));
    };
    for (auto *field = &shape; field->parent; field = field->parent)
        if (shape.enumerable(field->size - 1))
            names[--count] = propertyName(field->key);

    // Only retain a backing for a layout that was enumerated again.
    if (repeated) {
        heap.chargeStorage(names.capacity() * sizeof(Value));
        entry.values = heap.make<LiteralValues>(std::move(names));
        return makeSharedArray(*entry.values);
    }
    entry = {&shape, nullptr};
    return array(names);
}

Value Machine::objectBuiltin(Native n, Value self, std::span<const Value> args) {
    using N = Native;
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto input = arg(0);
    if (n == N::PropertyEnumerable) {
        auto key = propertyKey(input);
        return Value::boolean(enumerableOwn(toObject(self), key));
    }
    if (n == N::Freeze || n == N::Seal || n == N::PreventExtensions || n == N::IsSealed ||
        n == N::IsFrozen || n == N::IsExtensible) {
        bool query = n == N::IsSealed || n == N::IsFrozen || n == N::IsExtensible;
        if (!input.is(Tag::Object))
            return query ? Value::boolean(n != N::IsExtensible) : input;
        auto *o = input.object();
        if (n == N::IsExtensible)
            return Value::boolean(isExtensible(o));
        // Integrity queries in the compatibility dialect inspect all relevant
        // descriptors before asking whether the object is extensible.
        const bool compat = program.quickJSCompatibility;
        if (query && !compat && isExtensible(o))
            return Value::boolean(false);
        if (!query && !preventExtensions(o))
            error("TypeError", "cannot prevent extensions");
        if (n == N::PreventExtensions)
            return input;
        const auto missing = Value::empty();
        const auto off = Value::boolean(false);
        for (const auto &k : keys(o, false, true)) {
            if (n == N::Seal) {
                applyDescriptor(o, k, {missing, off, missing, missing, missing, missing});
                continue;
            }
            const auto descriptor = ownDescriptor(o, k);
            if (!descriptor && (query || !compat))
                continue;
            const bool data = descriptor && !descriptor->isAccessor();
            const bool writable = data && descriptor->writable;
            if (query) {
                if (descriptor->configurable || (n == N::IsFrozen && writable))
                    return Value::boolean(false);
            } else {
                // QuickJS only requests a writable transition if needed. Even
                // a key deleted during enumeration still reaches defineProperty.
                const bool clearWritable = compat ? writable : data;
                applyDescriptor(o, k, {missing, off, missing, clearWritable ? off : missing, missing, missing});
            }
        }
        return query ? Value::boolean(!compat || !isExtensible(o)) : input;
    }
    if ((n == N::ReflectKeys || n == N::DefineProperties) && !input.is(Tag::Object))
        error("TypeError", "expected object");
    auto *o = toObject(input);
    if (n == N::DefineProperties) {
        defineProperties(o, arg(1));
        return input;
    }
    if (n == N::Assign) {
        for (size_t i = 1; i < args.size(); i++) {
            if (args[i].nullish())
                continue;
            auto *source = toObject(args[i]);
            for (auto &key : keys(source, false, true))
                if (enumerableOwn(source, key))
                    set(obj(o), key, get(obj(source), key), true);
        }
        return obj(o);
    }
    if (n == N::Descriptors) {
        auto *result = plain(objectProto);
        for (auto &key : keys(o, false, true)) {
            auto d = describe(o, key);
            if (!d.is(Tag::Undefined))
                result->define(key, d);
        }
        return obj(result);
    }
    if (n == N::Keys && o->flavor == Flavor::Plain && !o->primitiveWrapper) {
        if (auto *shape = o->shape(); shape && !shape->indexed && shape->size >= 4)
            return enumerableShapeKeys(*shape);
    }
    std::vector<Value> out;
    bool symbols = n == N::OwnSymbols || n == N::ReflectKeys;
    for (const auto &key : keys(o, n == N::Keys, symbols)) {
        bool symbol = !key.empty() && uint8_t(key[0]) == 255;
        if (n == N::OwnSymbols && !symbol)
            continue;
        if (n == N::Values || n == N::Entries) {
            if (!enumerableOwn(o, key))
                continue;
            auto v = get(obj(o), key);
            if (n == N::Values)
                out.push_back(v);
            else {
                Value pair[] = {text(key), v};
                out.push_back(array(pair));
            }
        } else
            out.push_back(symbol ? symbolKeys.at(key) : text(key));
    }
    return array(out);
}
} // namespace rockjs
