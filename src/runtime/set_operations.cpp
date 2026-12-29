#include "runtime/collection.hpp"
#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <cmath>

namespace rockjs {
namespace {
using N = Native;
} // namespace

void Machine::installSetOperations(Object *prototype) {
    static constexpr MethodDeclaration methods[] = {
        {"isDisjointFrom", N::SetIsDisjoint, 1},
        {"isSubsetOf", N::SetIsSubset, 1},
        {"isSupersetOf", N::SetIsSuperset, 1},
        {"intersection", N::SetIntersection, 1},
        {"difference", N::SetDifference, 1},
        {"symmetricDifference", N::SetSymmetricDifference, 1},
        {"union", N::SetUnion, 1},
    };
    deferMethods(prototype, methods);
}

Value Machine::setOperation(Native method, Value self, Value other) {
    auto *source = self.is(Tag::Object) ? payloadIf<CollectionObject>(self.object()) : nullptr;
    if (!source || source->weak || !source->set)
        error("TypeError", "expected Set receiver");
    if (!other.is(Tag::Object))
        error("TypeError", "expected a set-like object");
    double otherSize = number(get(other, "size"));
    if (std::isnan(otherSize))
        error("TypeError", "set-like size is NaN");
    otherSize = std::trunc(otherSize);
    if (otherSize < 0)
        error("RangeError", "negative set-like size");
    auto has = get(other, "has");
    if (!has.is(Tag::Object) || !has.object()->callable())
        error("TypeError", "set-like has method is not callable");
    auto keys = get(other, "keys");
    if (!keys.is(Tag::Object) || !keys.object()->callable())
        error("TypeError", "set-like keys method is not callable");

    bool thisIsSmaller = source->size() <= otherSize;
    auto fromThis = [&](Value key) { return source->find(key) != Collection::missing; };
    auto fromOther = [&](Value key) { return truth(call(has, other, {&key, 1})); };
    auto getKeysIterator = [&] {
        Value iterator = call(keys, other, {});
        if (!iterator.is(Tag::Object))
            error("TypeError", "set-like keys must return an iterator");
        return std::pair{iterator, get(iterator, "next")};
    };
    auto makeSet = [&](bool copy) {
        auto *result = heap.make<CollectionObject>(collectionProtos[1], false, true);
        if (copy) {
            auto &data = payload<CollectionObject>(result);
            for (auto [key, value] : source->entries)
                if (!key.is(Tag::Empty))
                    data.put(key, value);
        }
        return result;
    };

    switch (method) {
    case N::SetIsSubset:
        if (!thisIsSmaller)
            return Value::boolean(false);
        break;
    case N::SetIsSuperset:
        if (source->size() < otherSize)
            return Value::boolean(false);
        break;
    default:
        break;
    }
    if (method == N::SetIsSubset || method == N::SetIsSuperset || method == N::SetIsDisjoint) {
        bool disjoint = method == N::SetIsDisjoint;
        if (method == N::SetIsSubset || (disjoint && thisIsSmaller)) {
            // The callback may delete slots or append entries to the original Set.
            Collection::Cursor cursor(*source);
            while (const auto *entry = cursor.next()) {
                if (fromOther(entry->first) == disjoint)
                    return Value::boolean(false);
            }
        } else {
            auto [iterator, next] = getKeysIterator();
            for (;;) {
                auto key = stepDirect(iterator, next);
                if (key.is(Tag::Empty))
                    break;
                if (fromThis(key) == disjoint) {
                    // QuickJS still looks up and invokes return, but retains
                    // the short-circuit result when closing the iterator fails.
                    closeDirect(iterator, program.quickJSCompatibility);
                    return Value::boolean(false);
                }
            }
        }
        return Value::boolean(true);
    }

    if (thisIsSmaller && (method == N::SetIntersection || method == N::SetDifference)) {
        bool difference = method == N::SetDifference;
        auto *result = makeSet(difference);
        auto &data = payload<CollectionObject>(result);
        if (difference) {
            for (auto [key, value] : data.entries)
                if (!key.is(Tag::Empty) && fromOther(key))
                    data.erase(key);
        } else {
            Collection::Cursor cursor(*source);
            while (const auto *entry = cursor.next()) {
                const auto key = entry->first;
                if (fromOther(key))
                    data.put(key, key);
            }
        }
        return obj(result);
    }

    // Difference snapshots the receiver before invoking the keys method.
    // Union and symmetric difference snapshot it after acquiring that iterator.
    auto *result = method == N::SetDifference ? makeSet(true) : nullptr;
    auto [iterator, next] = getKeysIterator();
    if (!result)
        result = makeSet(method != N::SetIntersection);
    auto &data = payload<CollectionObject>(result);
    for (;;) {
        auto key = stepDirect(iterator, next);
        if (key.is(Tag::Empty))
            return obj(result);
        switch (method) {
        case N::SetUnion:
            data.put(key, key);
            break;
        case N::SetIntersection:
            if (fromThis(key))
                data.put(key, key);
            break;
        case N::SetDifference:
            data.erase(key);
            break;
        case N::SetSymmetricDifference:
            if (fromThis(key))
                data.erase(key);
            else
                data.put(key, key);
            break;
        default:
            error("InternalError", "unknown Set operation");
        }
    }
}
} // namespace rockjs
