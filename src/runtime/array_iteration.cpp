#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>
namespace rockjs {
Value Machine::readArrayElementOrUndefined(Value receiver, uint64_t index) {
    auto key = Value::constant(double(index));
    // QuickJS probes for presence before reading an element in at() and
    // the change-by-copy methods. Proxies can observe both operations.
    if (program.quickJSCompatibility && !has(receiver.object(), key))
        return {};
    return getIndex(receiver, key);
}

Value Machine::iterateArray(Native n, Value receiver, std::span<const Value> args) {
    using N = Native;
    auto argument = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto *object = toObject(receiver);
    Value self = obj(object), callback = argument(0), thisArg = argument(1);
    auto integer = [&](Value v) {
        double x = number(v);
        return std::isnan(x) ? 0. : std::trunc(x);
    };
    int64_t len = arrayLikeLength(self);
    if (n == N::ArrayAt) {
        double at = integer(callback);
        if (at < 0)
            at += len;
        return at < 0 || at >= len ? Value{} : readArrayElementOrUndefined(self, uint64_t(at));
    }
    bool search = n == N::IndexOf || n == N::LastIndexOf || n == N::ArrayIncludes;
    bool reverse =
        n == N::LastIndexOf || n == N::ReduceRight || n == N::FindLast || n == N::FindLastIndex;
    bool find = n == N::Find || n == N::FindIndex || n == N::FindLast || n == N::FindLastIndex;
    bool reduce = n == N::Reduce || n == N::ReduceRight;
    bool visitHoles = find || n == N::ArrayIncludes;
    if (!search && (!callback.is(Tag::Object) || !callback.object()->callable()))
        error("TypeError", "expected callback");
    int64_t i = reverse ? len - 1 : 0;
    if (search && len && args.size() > 1) {
        double from = integer(thisArg);
        if (from < 0)
            from += len;
        i = int64_t(std::clamp(from, reverse ? -1. : 0., double(reverse ? len - 1 : len)));
    }
    // Strict numeric comparisons cannot call script. Scan the packed
    // prefix directly, stopping at the first observable prototype lookup.
    if (search && object->flavor == Flavor::Array && callback.is(Tag::Number) &&
        !std::isnan(callback.asNumber())) {
        const double wanted = callback.asNumber();
        const auto values = object->elements.view();
        const auto end = std::min<uint64_t>(values.size(), len);
        // Ordinary nonzero numbers have a unique representation. Skip
        // blocks only if every element is plain and none can match. The
        // scalar loop handles signed zero, retained floats and holes.
        if (wanted != 0 && uint64_t(i) < end) {
            const Value needle = Value::constant(wanted);
            constexpr int block = 8;
            while (reverse ? i >= block - 1 : uint64_t(i) + block <= end) {
                if ((i & 4095) < block)
                    checkAgentStop();
                const auto *data = values.data() + (reverse ? i - block + 1 : i);
                bool skip = true;
                for (int j = 0; j < block; ++j)
                    skip &= data[j].plainNumber() && !Value::sameRepresentation(data[j], needle);
                if (!skip)
                    break;
                i += reverse ? -block : block;
            }
        }
        for (; uint64_t(i) < end; i += reverse ? -1 : 1) {
            if ((i & 4095) == 0)
                checkAgentStop();
            const auto item = values[i];
            if (item.is(Tag::Empty))
                break;
            if (item.is(Tag::Number) && item.asNumber() == wanted)
                return n == N::ArrayIncludes ? Value::boolean(true) : Value::number(i);
        }
    }
    // A dense string comparison only inspects the string cells. Keep
    // the generic lookup for holes and for indices beyond the dense range.
    if (search && object->flavor == Flavor::Array && callback.is(Tag::String)) {
        const auto values = object->elements.view();
        const auto end = std::min<uint64_t>(values.size(), len);
        const auto *needle = callback.stringCell();
        const String *lastMiss = nullptr;
        for (; uint64_t(i) < end; i += reverse ? -1 : 1) {
            if ((i & 4095) == 0)
                checkAgentStop();
            const auto item = values[i];
            if (item.is(Tag::Empty))
                break;
            if (!item.is(Tag::String))
                continue;
            const auto *candidate = item.stringCell();
            // Repeated immutable labels only need one content comparison.
            if (candidate == lastMiss || candidate->length != needle->length)
                continue;
            if (candidate == needle || equal(item, callback))
                return n == N::ArrayIncludes ? Value::boolean(true) : Value::number(i);
            lastMiss = candidate;
        }
    }
    // Objects, symbols and non-numeric primitives with a unique encoding
    // compare by identity. A hole still requires the prototype lookup below.
    if (search && object->flavor == Flavor::Array && !callback.is(Tag::String) &&
        !callback.is(Tag::Number) && !callback.is(Tag::BigInt)) {
        const auto values = object->elements.view();
        const auto end = std::min<uint64_t>(values.size(), len);
        constexpr int block = 8;
        if (uint64_t(i) < end) {
            while (reverse ? i >= block - 1 : uint64_t(i) + block <= end) {
                if ((i & 4095) < block)
                    checkAgentStop();
                const auto *data = values.data() + (reverse ? i - block + 1 : i);
                bool skip = true;
                for (int j = 0; j < block; ++j)
                    skip &= !Value::sameRepresentation(data[j], Value::empty()) &&
                            !Value::sameRepresentation(data[j], callback);
                if (!skip)
                    break;
                i += reverse ? -block : block;
            }
        }
        for (; uint64_t(i) < end; i += reverse ? -1 : 1) {
            if ((i & 4095) == 0)
                checkAgentStop();
            const auto item = values[i];
            if (item.is(Tag::Empty))
                break;
            if (Value::sameRepresentation(item, callback))
                return n == N::ArrayIncludes ? Value::boolean(true) : Value::number(i);
        }
    }
    Value result = reduce ? thisArg : Value{};
    bool started = args.size() > 1, fresh = false;
    if (n == N::Map || n == N::Filter)
        std::tie(result, fresh) = speciesArray(self, n == N::Map ? len : 0);
    // Species lookup may have changed the source. Borrow the complete
    // array only after that lookup, and never across arbitrary user code.
    if ((fresh || reduce || find || n == N::Every || n == N::Some) && object->flavor == Flavor::Array &&
        len >= 32 && object->elements.size() == uint64_t(len) && !object->indexedFields &&
        (object->elements[0].is(Tag::Number) || object->elements[0].is(Tag::Object))) {
        if (auto value = transformPacked(n, object->elements.view(), callback, result, started))
            return *value;
    }
    uint64_t produced = 0;
    for (; i >= 0 && i < len; i += reverse ? -1 : 1) {
        Value v;
        if (object->flavor == Flavor::Array && uint64_t(i) < object->elements.size() &&
            !object->elements[i].is(Tag::Empty))
            v = object->elements[i];
        else {
            auto key = std::to_string(i);
            if (!visitHoles && !has(object, key))
                continue;
            v = get(self, key);
        }
        if (search) {
            bool match = equal(callback, v) ||
                         (n == N::ArrayIncludes && v.is(Tag::Number) && callback.is(Tag::Number) &&
                          std::isnan(v.asNumber()) && std::isnan(callback.asNumber()));
            if (match)
                return n == N::ArrayIncludes ? Value::boolean(true) : Value::number(i);
            continue;
        }
        if (reduce && !started) {
            result = v;
            started = true;
            continue;
        }
        Value values[] = {result, v, Value::number(i), self};
        auto r = call(callback, reduce ? Value{} : thisArg,
                      std::span<const Value>(values).subspan(reduce ? 0 : 1));
        if (reduce)
            result = r;
        else if (n == N::Map)
            createElement(result, i, r, fresh);
        else if (n == N::Every) {
            if (!truth(r))
                return Value::boolean(false);
        } else if (truth(r)) {
            if (n == N::Filter)
                createElement(result, produced++, v, fresh);
            else if (n == N::Some)
                return Value::boolean(true);
            else if (find)
                return n == N::FindIndex || n == N::FindLastIndex ? Value::number(i) : v;
        }
    }
    if (fresh && n == N::Filter)
        result.object()->elements.trimExcess();
    if (reduce && !started)
        error("TypeError", "empty reduce without initial value");
    if (n == N::IndexOf || n == N::LastIndexOf || n == N::FindIndex || n == N::FindLastIndex)
        return Value::number(-1);
    if (n == N::ArrayIncludes || n == N::Every || n == N::Some)
        return Value::boolean(n == N::Every);
    return result;
}
} // namespace rockjs
