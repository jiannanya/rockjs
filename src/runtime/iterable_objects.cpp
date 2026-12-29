#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"

namespace rockjs {
Value Machine::fromEntries(Value input) {
    auto *out = plain(objectProto);
    const bool compat = program.quickJSCompatibility;
    auto *it = iteratorFrom(input, get(input, iteratorKeyName), compat);
    Value item;
    bool reading = true;
    try {
        while (advance(it, item)) {
            reading = false;
            if (!item.is(Tag::Object))
                error("TypeError", "expected key-value entry");
            auto key = get(item, "0");
            auto value = get(item, "1");
            out->define(propertyKey(key), value);
            reading = true;
        }
    } catch (Signal &) {
        if (!reading || compat)
            closeAfterThrow(it);
        throw;
    }
    return obj(out);
}

Value Machine::groupBy(Value input, Value callback, bool asMap) {
    if (input.nullish())
        error("TypeError", "expected iterable");
    if (!callback.is(Tag::Object) || !callback.object()->callable())
        error("TypeError", "expected grouping callback");
    auto *out =
        asMap ? static_cast<Object *>(heap.make<CollectionObject>(collectionProtos[0], false, false))
              : plain(nullptr);
    auto *it = iterator(input);
    Value item;
    uint64_t index = 0;
    for (;;) {
        if (index == UINT64_C(9007199254740991)) {
            closeAfterThrow(it);
            error("TypeError", "too many iterable items");
        }
        if (!advance(it, item))
            break;
        try {
            Value args[] = {item, Value::number(index++)};
            auto key = call(callback, {}, args);
            Value group;
            if (asMap) {
                auto &map = payload<CollectionObject>(out);
                auto pos = map.find(key);
                if (pos == Collection::missing) {
                    group = array();
                    map.put(key, group);
                } else
                    group = map.entries[pos].second;
            } else {
                auto name = propertyKey(key);
                group = own(out, name);
                if (group.is(Tag::Empty)) {
                    group = array();
                    out->define(name, group);
                }
            }
            if (group.object()->length == UINT32_MAX)
                error("RangeError", "invalid group length");
            element(group.object(), group.object()->length, item);
        } catch (Signal &) {
            closeAfterThrow(it);
            throw;
        }
    }
    return obj(out);
}
} // namespace rockjs
