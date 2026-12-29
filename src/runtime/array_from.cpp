#include "vm/machine.hpp"

namespace rockjs {
Value Machine::arrayFrom(Value constructor, std::span<const Value> args) {
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto source = arg(0), mapper = arg(1);
    if (!mapper.is(Tag::Undefined) && (!mapper.is(Tag::Object) || !mapper.object()->callable()))
        error("TypeError", "expected callable mapper");
    auto factory = get(source, iteratorKeyName);
    const bool iterable = !factory.nullish();
    if (iterable && (!factory.is(Tag::Object) || !factory.object()->callable()))
        error("TypeError", "iterator method is not callable");

    const bool intrinsic = equal(constructor, arrayConstructor) || !constructible(constructor);
    uint64_t index = 0;
    uint32_t capacityHint = UINT32_MAX;
    Value result;
    auto append = [&](Value item) {
        if (!mapper.is(Tag::Undefined)) {
            Value params[] = {item, Value::number(index)};
            item = call(mapper, arg(2), params);
        }
        if (intrinsic && index < UINT32_MAX)
            result.object()->elements.push_back(heap.allocationBudget(), item, capacityHint);
        else
            createElement(result, index, item, false);
        ++index;
    };
    if (iterable) {
        result = intrinsic ? array() : call(constructor, {}, {}, true);
        auto *iterator = iteratorFrom(source, factory);
        for (;;) {
            if (index == maxArrayLikeLength) {
                closeAfterThrow(iterator);
                error("TypeError", "iterable exceeds the safe integer limit");
            }
            Value item;
            if (!advance(iterator, item))
                break;
            try {
                append(item);
            } catch (const Signal &) {
                closeAfterThrow(iterator);
                throw;
            }
        }
    } else {
        source = obj(toObject(source));
        auto length = arrayLikeLength(source);
        if (intrinsic && length > UINT32_MAX)
            error("RangeError", "invalid array length");
        if (intrinsic)
            capacityHint = uint32_t(length);
        auto size = Value::number(length);
        result = intrinsic ? array() : call(constructor, {}, {&size, 1}, true);
        while (index < length)
            append(getIndex(source, Value::number(index)));
    }
    if (intrinsic && index <= UINT32_MAX)
        result.object()->length = uint32_t(index);
    else
        set(result, "length", Value::number(index), true);
    return result;
}
} // namespace rockjs
