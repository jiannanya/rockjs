#include "runtime/object_payload.hpp"
#include "runtime/utf16.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>
namespace rockjs {
namespace {
template <class Unit, class Append>
void splitUnit(std::basic_string_view<Unit> input, Unit separator, Append append) {
    size_t start = 0;
    for (size_t end = input.find(separator); end != input.npos; end = input.find(separator, start)) {
        if (append(start, end - start))
            return;
        start = end + 1;
    }
    append(start, input.size() - start);
}
} // namespace
Value Machine::splitString(Value self, std::span<const Value> args) {
    if (self.nullish())
        error("TypeError", "invalid string receiver");
    auto separator = args.empty() ? Value{} : args[0];
    if (separator.is(Tag::Object)) {
        auto limit = args.size() < 2 ? Value{} : args[1];
        if (canSplitNatively(self, separator, limit)) {
            auto count = limit.is(Tag::Undefined) ? UINT32_MAX : uint32(limit.asNumber());
            return splitNativeRegExp(self, *payload<RegExpObject>(separator.object()).code, count);
        }
        auto method = get(separator, splitKey);
        if (!method.nullish()) {
            Value actual[] = {self, args.size() < 2 ? Value{} : args[1]};
            return call(method, separator, actual);
        }
    }
    auto source = stringValue(self);
    std::u16string storage;
    auto input = source.stringCell()->view(storage);
    auto part = [&](size_t start, size_t count) { return sliceString(source, start, count, input); };
    auto limit = args.size() < 2 || args[1].is(Tag::Undefined) ? UINT32_MAX : uint32(number(args[1]));
    auto output = array();
    auto *o = output.object();
    auto needle = toString(separator);
    if (!limit)
        return output;
    auto push = [&](Value v) {
        element(o, o->length, v);
        return o->length == limit;
    };
    if (separator.is(Tag::Undefined)) {
        push(source);
        return output;
    }
    if (needle.size() == 1) {
        splitUnit(input, needle[0], [&](auto start, auto count) { return push(part(start, count)); });
        return output;
    }
    if (needle.empty()) {
        for (auto c : input)
            if (push(string(std::u16string(1, c))))
                break;
        return output;
    }
    size_t start = 0, index;
    while ((index = input.find(needle, start)) != input.npos) {
        if (push(part(start, index - start)))
            return output;
        start = index + needle.size();
    }
    push(part(start, input.size() - start));
    return output;
}
bool Machine::canSplitNatively(Value receiver, Value separator, Value limit) {
    // Legacy accessors must observe the successful executions in order.
    if (legacyRegExp) [[unlikely]]
        return false;
    auto *rx = separator.object();
    if (rx->flavor != Flavor::Regex || !receiver.is(Tag::String) ||
        (!limit.is(Tag::Undefined) && !limit.is(Tag::Number)) || rx->dictionary() ||
        rx->prototype != regexpProto || regexpProto->propertyRevision() != initialRegExpRevision ||
        regexpConstructor->propertyRevision() != initialRegExpCtorRevision ||
        !equal(initialRegExpConstructor->value(), obj(regexpConstructor)))
        return false;
    // Writable data properties can change value without changing descriptor identity.
    auto native = [](Value v, Native id) {
        return v.is(Tag::Object) && v.object()->flavor == Flavor::Native &&
               v.object()->functionIndex() == int(id);
    };
    return native(initialRegExpSplit->value(), Native::RegSplit) &&
           native(initialRegExpExec->value(), Native::RegExec);
}

Value Machine::splitNativeRegExp(Value source, const Regex &regex, uint32_t limit) {
    auto out = array();
    if (!limit)
        return out;
    auto push = [&](Value v) {
        element(out.object(), out.object()->length, v);
        return out.object()->length == limit;
    };
    auto literal = regex.singleLiteral();
    if (literal) {
        if (auto input = source.stringCell()->latin1View()) {
            if (*literal <= 255) {
                splitUnit(*input, char(*literal), [&](auto start, auto count) {
                    return push(sliceString(source, start, count));
                });
            } else
                push(source);
            return out;
        }
    }
    std::u16string storage;
    auto input = source.stringCell()->view(storage);
    if (literal) {
        splitUnit(input, *literal, [&](auto start, auto count) {
            return push(sliceString(source, start, count, input));
        });
        return out;
    }
    try {
        if (input.empty()) {
            if (!regex.search(input, 0, regexScratch))
                push(source);
            return out;
        }
        size_t last = 0, next = 0;
        while (next < input.size()) {
            auto match = regex.search(input, next, regexScratch);
            if (!match || match->begin == input.size())
                break;
            if (match->end == last) {
                next = advanceStringIndex(input, next, regex.unicode);
                continue;
            }
            if (push(sliceString(source, last, match->begin - last, input)))
                return out;
            for (auto [a, b] : match->captures) {
                if (push(a < 0 ? Value{} : sliceString(source, a, b - a, input)))
                    return out;
            }
            next = last = match->end;
        }
        push(sliceString(source, last, input.size() - last, input));
        return out;
    } catch (const RegexLimitError &err) {
        error("RangeError", err.what());
    }
}

Value Machine::splitRegExp(Value rx, std::span<const Value> args) {
    if (!rx.is(Tag::Object))
        error("TypeError", "expected object receiver");
    auto source = stringValue(args.empty() ? Value{} : args[0]);
    auto species = regexpSpecies(rx);
    auto flags = toString(get(rx, "flags"));
    bool unicode = flags.find_first_of(u"uv") != flags.npos;
    if (flags.find(u'y') == flags.npos)
        flags += u'y';
    Value actual[] = {rx, string(std::move(flags))};
    auto splitter = call(species, {}, actual, true);
    auto output = array();
    auto limit = args.size() < 2 || args[1].is(Tag::Undefined) ? UINT32_MAX : uint32(number(args[1]));
    if (!limit)
        return output;
    auto push = [&](Value v) {
        element(output.object(), output.object()->length, v);
        return output.object()->length == limit;
    };
    std::u16string storage;
    auto input = source.stringCell()->view(storage);
    if (input.empty()) {
        if (protocolExec(splitter, source).is(Tag::Null))
            push(source);
        return output;
    }
    auto length = [&](Value value, double maximum) {
        double n = number(value);
        return uint64_t(std::isnan(n) ? 0. : std::clamp(std::trunc(n), 0., maximum));
    };
    size_t last = 0, next = 0;
    while (next < input.size()) {
        set(splitter, "lastIndex", Value::number(next), true);
        auto match = protocolExec(splitter, source);
        if (!match.is(Tag::Null)) {
            auto end = length(get(splitter, "lastIndex"), input.size());
            if (end != last) {
                if (push(sliceString(source, last, next - last, input)))
                    return output;
                last = end;
                auto captures = length(get(match, "length"), 9007199254740991.);
                for (uint64_t i = 1; i < captures; ++i)
                    if (push(get(match, std::to_string(i))))
                        return output;
                next = last;
                continue;
            }
        }
        next = advanceStringIndex(input, next, unicode);
    }
    push(sliceString(source, last, input.size() - last, input));
    return output;
}
} // namespace rockjs
