#include "runtime/object_payload.hpp"
#include "runtime/string_builder.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>
namespace rockjs {
using N = Native;
uint64_t Machine::arrayLikeLength(Value object) {
    if (object.object()->flavor == Flavor::Array)
        return object.object()->length;
    double value = number(get(object, "length"));
    return uint64_t(std::isnan(value) ? 0 : std::clamp(std::trunc(value), 0., double(maxArrayLikeLength)));
}
std::pair<Value, bool> Machine::speciesArray(Value original, uint64_t len) {
    if (isArray(original)) {
        auto ctor = get(original, "constructor");
        if (hasMultipleRealms && ctor.is(Tag::Object) && constructible(ctor)) {
            auto &realm = constructorRealm(ctor.object());
            if (&realm != this && equal(ctor, realm.arrayConstructor))
                ctor = {};
        }
        if (ctor.is(Tag::Object)) {
            ctor = get(ctor, propertyKey(speciesSymbol));
            if (ctor.is(Tag::Null))
                ctor = {};
        }
        if (!ctor.is(Tag::Undefined) && !equal(ctor, arrayConstructor)) {
            if (!constructible(ctor))
                error("TypeError", "invalid array species constructor");
            Value size = Value::number(len);
            return {call(ctor, {}, std::span<const Value>(&size, 1), true), false};
        }
    }
    if (len > UINT32_MAX)
        error("RangeError", "invalid array length");
    auto result = array();
    result.object()->length = len;
    return {result, true};
}
void Machine::createElement(Value target, uint64_t index, Value value, bool freshArray) {
    if (freshArray && index < UINT32_MAX) {
        // The intrinsic result cannot escape through a custom species.
        // Append packed results directly, preserving any preceding holes.
        auto *array = target.object();
        if (index == array->elements.size() && !array->dictionary()) {
            array->elements.push_back(heap.allocationBudget(), value,
                                      array->length > index ? array->length : UINT32_MAX);
            if (array->length <= index)
                array->length = uint32_t(index + 1);
        } else
            element(array, index, value);
        return;
    }
    auto yes = Value::boolean(true);
    applyDescriptor(target.object(), std::to_string(index),
                    {yes, yes, value, yes, Value::empty(), Value::empty()});
}
std::optional<Value> Machine::appendDenseArray(Value receiver, std::span<const Value> args) {
    if (!receiver.is(Tag::Object))
        return {};
    auto *array = receiver.object();
    if (!canAppendDense(array) || args.size() > UINT32_MAX - array->length)
        return {};
    if (args.size() == 1)
        array->elements.push_back(heap.allocationBudget(), args.front());
    else
        array->elements.append(heap.allocationBudget(), args);
    array->length += uint32_t(args.size());
    return Value::number(array->length);
}

Value Machine::arrayBuiltin(Native n, Value self, std::span<const Value> args) {
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto integer = [&](Value v) {
        double d = number(v);
        return std::isnan(d) ? 0. : std::trunc(d);
    };
    auto offset = [&](Value v, uint64_t len) {
        double d = integer(v);
        return uint64_t(std::clamp(d < 0 ? len + d : d, 0., double(len)));
    };
    switch (n) {
    case N::ArrayConcat: {
        self = obj(toObject(self));
        auto [result, fresh] = speciesArray(self, 0);
        uint64_t next = 0;
        auto append = [&](Value source, bool last) {
            bool spread = false;
            if (source.is(Tag::Object)) {
                auto flag = get(source, propertyKey(spreadableSymbol));
                spread = flag.is(Tag::Undefined) ? isArray(source) : truth(flag);
            }
            if (!spread) {
                if (next == maxArrayLikeLength)
                    error("TypeError", "concatenation exceeds maximum safe length");
                createElement(result, next++, source, fresh);
                return;
            }
            uint64_t len = arrayLikeLength(source);
            if (len > maxArrayLikeLength - next)
                error("TypeError", "concatenation exceeds maximum safe length");
            // Species and spreadability may execute user code. Inspect
            // each source only after both lookups, and keep the ordinary
            // HasProperty/Get path for holes or an observable destination.
            if (fresh && source.object()->flavor == Flavor::Array &&
                next == result.object()->elements.size() && next + len <= UINT32_MAX &&
                len == source.object()->elements.size() && !source.object()->indexedFields) {
                const auto cells = source.object()->elements.view();
                if (DenseElements::packed(cells)) {
                    // Only the last spread has a known final size. Avoid
                    // geometric over-allocation without probing later inputs.
                    result.object()->elements.append(heap.allocationBudget(), cells,
                                                     last ? next + len : UINT32_MAX);
                    next += len;
                    result.object()->length = uint32_t(next);
                    return;
                }
            }
            for (uint64_t i = 0; i < len; ++i) {
                auto key = std::to_string(i);
                if (has(source.object(), key))
                    createElement(result, next + i, get(source, key), fresh);
            }
            next += len;
        };
        append(self, args.empty());
        for (size_t i = 0; i < args.size(); ++i)
            append(args[i], i + 1 == args.size());
        if (fresh)
            result.object()->elements.trimExcess();
        if (!fresh || next != result.object()->length)
            set(result, "length", Value::number(next), true);
        return result;
    }
    case N::Push:
    case N::Pop:
    case N::Slice:
    case N::Fill:
    case N::Join:
    case N::ArrayLocale: {
        auto *o = self.is(Tag::Object) ? self.object() : toObject(self);
        self = obj(o);
        uint64_t len = arrayLikeLength(self);
        if (n == N::Push) {
            if (args.size() > maxArrayLikeLength - len)
                error("TypeError", "array-like length exceeds the safe integer limit");
            for (auto v : args)
                set(self, std::to_string(len++), v);
            set(self, "length", Value::number(len));
            return Value::number(len);
        }
        if (n == N::Pop) {
            if (!len) {
                set(self, "length", Value::number(0));
                return {};
            }
            auto k = std::to_string(len - 1);
            auto v = get(self, k);
            erase(self, k, true);
            set(self, "length", Value::number(len - 1));
            return v;
        }
        if (n == N::Join || n == N::ArrayLocale) {
            auto separator = n == N::ArrayLocale || arg(0).is(Tag::Undefined) ? u"," : toString(arg(0));
            if (std::find(joining.begin(), joining.end(), o) != joining.end())
                return text("");
            joining.push_back(o);
            struct Guard {
                std::vector<Object *> &v;
                ~Guard() {
                    v.pop_back();
                }
            } guard{joining};
            StringBuilder output;
            // For a packed string array the exact result length is known
            // without coercion. Avoid geometric growth of the final buffer.
            if (n == N::Join && o->flavor == Flavor::Array && len >= 32 && len == o->elements.size() &&
                separator.size() <= String::maxLength / (len - 1)) {
                size_t size = (len - 1) * separator.size();
                bool wide = std::ranges::any_of(separator, [](char16_t c) { return c > 255; });
                for (auto item : o->elements.view()) {
                    if (!item.is(Tag::String) || item.stringCell()->length > String::maxLength - size) {
                        size = 0;
                        break;
                    }
                    size += item.stringCell()->length;
                    if (const auto units = item.stringCell()->flatWide(); !wide && units)
                        wide = std::ranges::any_of(*units, [](char16_t c) { return c > 255; });
                }
                if (size)
                    output.reserveHint(size, wide);
            }
            std::u16string scratch;
            for (uint64_t i = 0; i < len; i++) {
                if ((i & 4095) == 0)
                    checkAgentStop();
                if (i) {
                    if (separator.size() == 1)
                        output += separator.front();
                    else
                        output += separator;
                }
                // Conversions can change later elements. Do not borrow
                // the backing array across a getter or toString call.
                auto v = o->flavor == Flavor::Array && i < o->elements.size() ? o->elements[i]
                                                                              : Value::empty();
                if (v.is(Tag::Empty))
                    v = get(self, std::to_string(i));
                if (v.nullish())
                    continue;
                if (n == N::ArrayLocale)
                    v = call(get(v, "toLocaleString"), v, {});
                if (v.is(Tag::String)) {
                    auto *text = v.stringCell();
                    if (const auto bytes = text->latin1View())
                        output += *bytes;
                    else
                        output += text->view(scratch);
                } else if (v.is(Tag::Number)) {
                    NumberTextBuffer digits;
                    output += numberText(v.asNumber(), digits);
                } else
                    output += toString(v);
            }
            return std::move(output).finish(*this);
        }
        if (n == N::Fill || n == N::Slice) {
            int first = n == N::Fill ? 1 : 0;
            auto start = offset(arg(first), len),
                 end = arg(first + 1).is(Tag::Undefined) ? len : offset(arg(first + 1), len);
            if (n == N::Fill) {
                const auto value = arg(0);
                if (o->flavor == Flavor::Array && start < end && start <= o->elements.size() &&
                    canCreateDenseIndex(o, uint32_t(end - 1))) {
                    // Coercion may have changed the array after the length was read.
                    auto &elements = o->elements;
                    auto &allocations = heap.allocationBudget();
                    const auto existing = std::min<size_t>(end, elements.size());
                    if (end > existing)
                        elements.resize(allocations, size_t(end), value);
                    if (existing > start) {
                        auto own = elements.edit(allocations).subspan(size_t(start), existing - size_t(start));
                        std::ranges::fill(own, value);
                    }
                    o->length = std::max(o->length, uint32_t(end));
                    return self;
                }
                for (uint64_t i = start; i < end; ++i)
                    set(self, std::to_string(i), value);
                return self;
            }
            uint64_t count = end > start ? end - start : 0;
            auto [result, fresh] = speciesArray(self, count);
            if (fresh && o->flavor == Flavor::Array && start < end && end <= o->elements.size()) {
                auto view = std::span<const Value>(o->elements).subspan(start, end - start);
                if (DenseElements::packed(view)) {
                    auto &destination = result.object()->elements;
                    // Immutable literal storage already has a traced owner.
                    // A slice can share a subrange and detach on first write.
                    if (o->elements.borrowed() && view.size() > 3 &&
                        view.size() >= o->elements.size() / 4)
                        destination.shareLiteral(view, *o->elements.literalOwner());
                    else
                        destination.assign(heap.allocationBudget(), view.begin(), view.end());
                    return result;
                }
            }
            if (fresh && o->flavor == Flavor::Array && !o->indexedFields &&
                o->properties().sparseElements().empty()) {
                bool inherited = false;
                for (auto *p = o->prototype; p; p = p->prototype) {
                    if (p->flavor == Flavor::Proxy || p->indexedFields || p->stringBox() || payloadIf<ViewObject>(p) ||
                        (p->indexed() &&
                         (!p->elements.empty() || !p->properties().sparseElements().empty()))) {
                        inherited = true;
                        break;
                    }
                }
                if (!inherited) {
                    auto last = std::min<size_t>(end, o->elements.size());
                    if (start < last)
                        result.object()->elements.assign(heap.allocationBudget(), o->elements.begin() + start,
                                                         o->elements.begin() + last);
                    return result;
                }
            }
            for (uint64_t i = start; i < end; i++) {
                auto k = std::to_string(i);
                if (has(o, k))
                    createElement(result, i - start, get(self, k), fresh);
            }
            if (!fresh)
                set(result, "length", Value::number(count));
            return result;
        }
        error("TypeError", "invalid array operation");
    }
    default:
        error("TypeError", "invalid builtin");
    }
}
} // namespace rockjs
