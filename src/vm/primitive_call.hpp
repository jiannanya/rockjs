#pragma once
#include "vm/machine.hpp"

namespace rockjs {
// Only operations that need no stack probe, realm transition, argument
// conversion or JS callbacks can finish before installing the call roots.
inline Value Machine::primitiveCall(Value target, Value receiver, std::span<const Value> args) {
    if (!target.is(Tag::Object) || target.object()->flavor != Flavor::Native ||
        hasMultipleRealms || hasNativeStackLimit() || heap.collectionRequested() || frames.size() >= stackProbeDepth ||
        protectedDepth >= int(stackProbeDepth))
        return Value::empty();
    const auto id = Native(target.object()->functionIndex());
    if (id == Native::Number) {
        if (args.empty())
            return Value::number(0);
        const auto first = args.front();
        if (first.is(Tag::Number))
            return first;
        if (first.is(Tag::Boolean))
            return Value::number(first.asBoolean());
        if (first.isInlineBigInt())
            return Value::constant(double(first.asInlineBigInt()));
    } else if (id == Native::BigIntFn && !args.empty()) {
        const auto first = args.front();
        if (first.is(Tag::Number)) {
            const auto n = first.asNumber();
            // The range check also rejects infinities and NaNs before the
            // cast. Leave fractions to the throwing path with call roots.
            if (n >= -Value::inlineBigIntLimit && n < Value::inlineBigIntLimit && double(int64_t(n)) == n)
                return Value::inlineBigInt(int64_t(n));
        } else if (first.is(Tag::Boolean))
            return Value::inlineBigInt(first.asBoolean());
        else if (first.is(Tag::BigInt))
            return first;
    }
    if (hasPrimitiveTypedCall(id))
        return primitiveTypedCall(id, receiver, args);
    if (id >= Native::DataGetFirst && id <= Native::DataSetLast && receiver.is(Tag::Object) &&
        receiver.object()->flavor == Flavor::DataView)
        return dataViewAccess(id, payload<DataViewObject>(receiver.object()), args, true);
    return Value::empty();
}
} // namespace rockjs
