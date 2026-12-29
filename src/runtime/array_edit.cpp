#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>

namespace rockjs {
Value Machine::editArray(Native n, Value receiver, std::span<const Value> args) {
    using N = Native;
    constexpr int64_t maxLength = 9007199254740991;
    auto *object = toObject(receiver);
    Value self = obj(object);
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto integer = [&](Value value) {
        double x = number(value);
        return std::isnan(x) ? 0.0 : std::trunc(x);
    };
    int64_t len = object->flavor == Flavor::Array
                      ? int64_t(object->length)
                      : int64_t(std::clamp(integer(get(self, "length")), 0., double(maxLength)));
    auto relative = [&](Value value) {
        double i = integer(value);
        return int64_t(std::clamp(i < 0 ? i + len : i, 0., double(len)));
    };
    auto read = [&](int64_t i) { return getIndex(self, Value::number(i)); };
    auto write = [&](int64_t i, Value v) { setIndex(self, Value::number(i), v, true); };
    auto present = [&](int64_t i) { return has(object, std::to_string(i)); };
    auto remove = [&](int64_t i) { erase(self, std::to_string(i), true); };
    auto transfer = [&](int64_t from, int64_t to) {
        if (present(from))
            write(to, read(from));
        else
            remove(to);
    };
    auto resize = [&](int64_t size) { set(self, "length", Value::number(size), true); };
    auto checkSize = [&](int64_t size) {
        if (size > maxLength)
            error("TypeError", "length exceeds maximum safe integer");
    };
    if (n == N::Shift) {
        if (!len) {
            resize(0);
            return {};
        }
        Value first = read(0);
        for (int64_t i = 1; i < len; ++i)
            transfer(i, i - 1);
        remove(len - 1);
        resize(len - 1);
        return first;
    }
    if (n == N::Unshift) {
        int64_t count = args.size();
        checkSize(len + count);
        if (count) {
            for (int64_t i = len; i > 0; --i)
                transfer(i - 1, i - 1 + count);
            for (int64_t i = 0; i < count; ++i)
                write(i, args[i]);
        }
        resize(len + count);
        return Value::number(len + count);
    }
    if (n == N::Reverse) {
        for (int64_t lo = 0; lo < len / 2; ++lo) {
            int64_t hi = len - lo - 1;
            bool lower = present(lo);
            Value a = lower ? read(lo) : Value{};
            bool upper = present(hi);
            Value b = upper ? read(hi) : Value{};
            if (upper)
                write(lo, b);
            else if (lower)
                remove(lo);
            if (lower)
                write(hi, a);
            else if (upper)
                remove(hi);
        }
        return self;
    }
    if (n == N::CopyWithin) {
        int64_t to = relative(arg(0)), from = relative(arg(1));
        int64_t end = arg(2).is(Tag::Undefined) ? len : relative(arg(2));
        int64_t count = std::min(end - from, len - to);
        if (from < to && to < from + count) {
            for (int64_t j = count; j > 0; --j)
                transfer(from + j - 1, to + j - 1);
        } else {
            for (int64_t j = 0; j < count; ++j)
                transfer(from + j, to + j);
        }
        return self;
    }
    int64_t start = 0, deleted = 0, inserted = 0;
    if (n == N::Splice || n == N::ToSpliced) {
        start = relative(arg(0));
        if (args.size() == 1)
            deleted = len - start;
        if (args.size() >= 2) {
            deleted = int64_t(std::clamp(integer(arg(1)), 0., double(len - start)));
            inserted = int64_t(args.size() - 2);
        }
        checkSize(len - deleted + inserted);
    }
    if (n == N::Splice) {
        auto [removed, fresh] = speciesArray(self, deleted);
        for (int64_t i = 0; i < deleted; ++i)
            if (present(start + i))
                createElement(removed, i, read(start + i), fresh);
        set(removed, "length", Value::number(deleted), true);
        if (inserted < deleted) {
            for (int64_t i = start + deleted; i < len; ++i)
                transfer(i, i - deleted + inserted);
            for (int64_t i = len; i > len - deleted + inserted; --i)
                remove(i - 1);
        } else if (inserted > deleted) {
            for (int64_t i = len; i > start + deleted; --i)
                transfer(i - 1, i - 1 - deleted + inserted);
        }
        for (int64_t j = 0; j < inserted; ++j)
            write(start + j, args[j + 2]);
        resize(len - deleted + inserted);
        return removed;
    }
    if (n == N::ArrayWith) {
        double index = integer(arg(0));
        if (index < 0)
            index += len;
        if (index < 0 || index >= len)
            error("RangeError", "array index out of range");
        start = int64_t(index);
    }
    int64_t size = len - deleted + inserted;
    if (size > UINT32_MAX)
        error("RangeError", "invalid array length");
    Value result = array();
    for (int64_t i = 0; i < size; ++i) {
        Value value;
        if (n == N::ToReversed)
            value = readArrayElementOrUndefined(self, len - i - 1);
        else if (n == N::ArrayWith)
            value = i == start ? arg(1) : readArrayElementOrUndefined(self, i);
        else if (i < start)
            value = readArrayElementOrUndefined(self, i);
        else if (i < start + inserted)
            value = args[2 + i - start];
        else
            value = readArrayElementOrUndefined(self, i - inserted + deleted);
        createElement(result, i, value, true);
    }
    return result;
}
} // namespace rockjs
