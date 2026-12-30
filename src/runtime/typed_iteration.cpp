#include "compiler/element_expression.hpp"
#include "runtime/object_payload.hpp"
#include "vm/plain_binary.hpp"
#include <functional>
#include <type_traits>

namespace rockjs {
namespace {
bool numericTag(Tag type) {
    return type == Tag::Number || type == Tag::BigInt || type == Tag::Boolean;
}
} // namespace

struct Machine::ElementCallback : ElementExpression {
    std::array<Value, Capacity> values;
    Value *target = nullptr;
    Tag output = Tag::Empty;

    bool prepare(Machine &vm, Value callback, Tag elementType, bool reduce, Value seed, bool hasSeed,
                 bool allowStore) {
        const auto *code = vm.arrayCallbackBody(callback);
        return code && compile(*code, reduce, allowStore) &&
               bind(vm, callback, elementType, reduce, seed, hasSeed);
    }
    bool bind(Machine &vm, Value callback, Tag elementType, bool reduce, Value seed, bool hasSeed) {
        // Prove that every iteration consumes only primitive inputs. Both a
        // reduction and a captured assignment must preserve their input tag.
        std::array<Tag, Capacity> types;
        types[Element] = elementType;
        types[Index] = Tag::Number;
        types[Accumulator] = reduce && hasSeed ? seed.tag() : types[Element];
        if (!numericTag(types[Accumulator]))
            return false;
        for (uint8_t i = 0; i < inputCount; ++i) {
            const auto ref = FirstInput + i;
            const auto [depth, slot] = inputs[i];
            if (!depth)
                values[ref] = Value::number(vm.program.numbers[slot], vm.heap);
            else {
                auto *scope = vm.functionEnvironment(callback.object());
                for (int d = 1; d < depth; ++d)
                    scope = scope->parent;
                values[ref] = scope->slots[slot];
                if (store == ref) {
                    if (vm.program.layouts[scope->layout].isConstant(slot))
                        return false;
                    target = &scope->slots[slot];
                }
            }
            types[ref] = values[ref].tag();
            if (!numericTag(types[ref]))
                return false;
        }
        for (uint8_t i = 0; i < stepCount; ++i) {
            const auto [op, left, right] = steps[i];
            const bool big = types[left] == Tag::BigInt;
            if (big != (types[right] == Tag::BigInt) ||
                (big && op < Operator::Eq && op != Operator::Plus && op != Operator::Minus))
                return false;
            types[FirstResult + i] = op >= Operator::Eq ? Tag::Boolean : big ? Tag::BigInt : Tag::Number;
        }
        output = types[result];
        return (!reduce || output == types[Accumulator]) && (!target || output == types[store]);
    }

    static Value binary(Machine &vm, Operator op, Value a, Value b) {
        if (a.plainNumber() && b.plainNumber())
            return vm.plainBinary(op, a, b);
        if (a.plainNumber() && b.is(Tag::Boolean) && op == Operator::Plus)
            return vm.plainBinary(op, a, Value::number(b.asBoolean()));
        if (a.isInlineBigInt() && b.isInlineBigInt()) {
            const auto x = a.asInlineBigInt(), y = b.asInlineBigInt();
            switch (op) {
            case Operator::Plus: return vm.bigWord(x + y);
            case Operator::Minus: return vm.bigWord(x - y);
            case Operator::Lt: return Value::boolean(x < y);
            case Operator::Gt: return Value::boolean(x > y);
            default: break;
            }
        }
        return vm.binary(op, a, b);
    }

    Value apply(Machine &vm, Value accumulator, Value element, uint32_t index) {
        values[Accumulator] = accumulator;
        values[Element] = element;
        values[Index] = Value::number(index);
        for (uint8_t i = 0; i < stepCount; ++i) {
            const auto [op, left, right] = steps[i];
            values[FirstResult + i] = binary(vm, op, values[left], values[right]);
        }
        if (target)
            *target = values[store] = values[result];
        return values[result];
    }

    template <class Read>
    bool map(Machine &vm, const TypedView &destination, uint32_t length, Read read) {
        auto &storage = payload<BufferObject>(destination.buffer);
        if (storage.shared() || output == Tag::Boolean ||
            destination.bigElements() != (output == Tag::BigInt))
            return false;
        // Creation already checked writability and capacity. Acquire the
        // write span before the first source read: an aliased view may
        // need to detach a copy-on-write snapshot.
        auto *out = storage.editLocal().data() + destination.offset;
        const auto stride = elementSize(destination.type);
        for (uint32_t i = 0; i < length; ++i, out += stride) {
            vm.checkAgentStop();
            encodeElement(destination.type, apply(vm, {}, read(i), i), out);
        }
        return true;
    }
};

std::optional<Value> Machine::transformPacked(Native op, std::span<const Value> items, Value callback,
                                              Value result, bool started) {
    using N = Native;
    const bool reduce = op == N::Reduce || op == N::ReduceRight;
    const auto count = uint32_t(items.size());
    const auto *code = arrayCallbackBody(callback);
    const bool records = items.front().is(Tag::Object);
    if (!code || (records && reduce && !started))
        return {};
    ElementCallback expression;
    int field = -1;
    if (!expression.compile(*code, reduce, false, records ? &field : nullptr))
        return {};

    // A record projection reads a single ordinary data slot. All loads
    // of the element in the compiled expression must use that same key.
    const Shape *shape = nullptr;
    int slot = -1;
    if (records) {
        const auto *first = items.front().object();
        shape = first->shape();
        if (field < 0 || first->flavor != Flavor::Plain || !shape || shape->indexed ||
            (slot = shape->find(program.strings[field])) < 0)
            return {};
    }
    const bool project =
        records && !reduce && !expression.stepCount && expression.result == ElementExpression::Element;
    auto read = [&](Value item) { return records ? item.object()->elements[slot] : item; };
    auto isRecord = [&](Value item) {
        return item.is(Tag::Object) && item.object()->flavor == Flavor::Plain &&
               !item.object()->primitiveWrapper && item.object()->shape() == shape;
    };
    auto matches = [&](Value item) {
        if (records) {
            if (!isRecord(item))
                return false;
            if (project)
                return true;
            item = read(item);
        }
        return item.is(Tag::Number);
    };
    if (!project && !expression.bind(*this, callback, Tag::Number, reduce, result, started))
        return {};
    auto apply = [&](Value accumulator, uint32_t i) {
        const auto value = read(items[i]);
        return project ? value : expression.apply(*this, accumulator, value, i);
    };

    if (!reduce && op != N::Map && op != N::Filter) {
        // Inspect only the visited prefix. A miss may retry the generic
        // callback because the preceding operations have no side effects.
        const bool reverse = op == N::FindLast || op == N::FindLastIndex;
        const bool index = op == N::FindIndex || op == N::FindLastIndex;
        // Bind the comparison and optional field projection once per
        // scan. A miss (including a hole) defers to ordinary iteration.
        if (expression.stepCount == 1) {
            const auto [operation, left, right] = expression.steps[0];
            if (left == ElementExpression::Element && right >= ElementExpression::FirstInput &&
                expression.values[right].is(Tag::Number) && operation >= Operator::Eq) {
                const auto limit = expression.values[right].asNumber();
                auto scan = [&](auto compare, auto projected) -> std::optional<Value> {
                    for (uint32_t n = 0; n < count; ++n) {
                        if (!(n & 4095))
                            checkAgentStop();
                        const uint32_t i = reverse ? count - n - 1 : n;
                        auto term = items[i];
                        if constexpr (decltype(projected)::value) {
                            if (!isRecord(term))
                                return {};
                            term = term.object()->elements[slot];
                        }
                        if (!term.is(Tag::Number))
                            return {};
                        if (compare(term.asNumber(), limit) != (op == N::Every)) {
                            if (op == N::Some || op == N::Every)
                                return Value::boolean(op == N::Some);
                            return index ? Value::number(i) : items[i];
                        }
                    }
                    if (op == N::Some || op == N::Every)
                        return Value::boolean(op == N::Every);
                    return index ? Value::number(-1) : Value{};
                };
                auto search = [&](auto compare) {
                    return records ? scan(compare, std::true_type{}) : scan(compare, std::false_type{});
                };
                switch (operation) {
                case Operator::Eq:
                case Operator::StrictEq:
                    return search(std::equal_to{});
                case Operator::Ne:
                case Operator::StrictNe:
                    return search(std::not_equal_to{});
                case Operator::Lt:
                    return search(std::less{});
                case Operator::Le:
                    return search(std::less_equal{});
                case Operator::Gt:
                    return search(std::greater{});
                case Operator::Ge:
                    return search(std::greater_equal{});
                default:
                    break;
                }
            }
        }
        for (uint32_t n = 0; n < count; ++n) {
            checkAgentStop();
            const uint32_t i = reverse ? count - n - 1 : n;
            if (!matches(items[i]))
                return {};
            const bool matched = truth(apply({}, i));
            if (op == N::Every) {
                if (!matched)
                    return Value::boolean(false);
            } else if (matched) {
                if (op == N::Some)
                    return Value::boolean(true);
                return index ? Value::number(i) : items[i];
            }
        }
        if (op == N::Some || op == N::Every)
            return Value::boolean(op == N::Every);
        return index ? Value::number(-1) : Value{};
    }

    // Validate before writing. A fallback must not observe any partially
    // initialized output, even when coercion changes the rest of the array.
    if (!std::ranges::all_of(items, matches))
        return {};
    auto transform = [&](auto evaluate) {
        if (reduce) {
            for (uint32_t n = 0; n < count; ++n) {
                checkAgentStop();
                const uint32_t i = op == N::ReduceRight ? count - n - 1 : n;
                result = !n && !started ? items[i] : evaluate(result, i);
            }
        } else if (op == N::Map) {
            result.object()->elements.initialize(heap.allocationBudget(), count, [&](size_t i) {
                checkAgentStop();
                return evaluate({}, uint32_t(i));
            });
        } else {
            auto *out = result.object();
            for (uint32_t i = 0; i < count; ++i) {
                checkAgentStop();
                if (truth(evaluate({}, i)))
                    out->elements.push_back(heap.allocationBudget(), items[i], count);
            }
            out->elements.trimExcess();
            out->length = uint32_t(out->elements.size());
        }
    };
    // Resolve simple binary inputs once, outside the hot loop. Use the
    // same arithmetic as the expression evaluator (including NaN payloads).
    if (expression.stepCount == 1) {
        const auto [operation, left, right] = expression.steps[0];
        if (reduce && left == ElementExpression::Accumulator && right == ElementExpression::Element) {
            transform([&](Value accumulator, uint32_t i) {
                return ElementCallback::binary(*this, operation, accumulator, read(items[i]));
            });
            return result;
        }
        if (!reduce && left == ElementExpression::Element && right >= ElementExpression::FirstInput) {
            const Value constant = expression.values[right];
            transform([&](Value, uint32_t i) {
                return ElementCallback::binary(*this, operation, read(items[i]), constant);
            });
            return result;
        }
    }
    transform(apply);
    return result;
}

bool Machine::mapCollectedElements(const TypedView &destination, Value callback,
                                   std::span<const Value> elements) {
    if (elements.size() < 16)
        return false;
    const auto type = elements.front().tag();
    const auto matches = [type](Value v) { return v.is(type); };
    if (!numericTag(type) || !std::all_of(elements.begin(), elements.end(), matches))
        return false;
    ElementCallback expression;
    return expression.prepare(*this, callback, type, false, {}, false, false) &&
           expression.map(*this, destination, uint32_t(elements.size()),
                          [&](uint32_t i) { return elements[i]; });
}

Value Machine::typedIteration(TypedMethod op, Value self, std::span<const Value> args, uint32_t length) {
    using M = TypedMethod;
    auto &view = payload<ViewObject>(self.object());
    const auto callback = args.empty() ? Value{} : args[0];
    if (!callback.is(Tag::Object) || !callback.object()->callable())
        error("TypeError", "expected typed array callback");
    const bool reduce = op == M::Reduce || op == M::ReduceRight;
    const bool reverse = op == M::ReduceRight || op == M::FindLast || op == M::FindLastIndex;
    const auto extra = args.size() > 1 ? args[1] : Value{};
    Value result = reduce ? extra : Value{};
    bool started = args.size() > 1;
    std::vector<Value> selected;
    if (op == M::Map) {
        const Value size = Value::number(length);
        result = typedSpecies(self, {&size, 1}, length);
    }
    // A map species constructor can replace captured values, resize the
    // source or return an overlapping view. Bind only after construction
    // and read each element in order, even on the specialized path.
    ElementCallback expression;
    const auto elementType = view.bigElements() ? Tag::BigInt : Tag::Number;
    const bool direct = length >= 16 && !view.outOfBounds() && view.length() >= length &&
                        !payload<BufferObject>(view.buffer).shared() &&
                        expression.prepare(*this, callback, elementType, reduce, result, started,
                                           op == M::ForEach);
    if (direct && op == M::Map) {
        const auto &input = payload<BufferObject>(view.buffer).local();
        const auto width = elementSize(view.type);
        auto read = [&](uint32_t i) {
            if (view.bigElements())
                return typedElement(view, i);
            const auto *p = input.element(view.offset + i * width, width);
            return view.numericValue(decodeElement(view.type, p), program.quickJSCompatibility, heap);
        };
        if (expression.map(*this, payload<ViewObject>(result.object()), length, read))
            return result;
    }
    for (int64_t i = reverse ? int64_t(length) - 1 : 0; i >= 0 && i < length; i += reverse ? -1 : 1) {
        Value v = direct || i < view.length() ? typedElement(view, uint32_t(i)) : Value{};
        if (reduce && !started) {
            result = v;
            started = true;
            continue;
        }
        Value next;
        if (direct) {
            checkAgentStop();
            next = expression.apply(*this, result, v, uint32_t(i));
        } else {
            Value arguments[] = {result, v, Value::number(i), self};
            next = call(callback, reduce ? Value{} : extra,
                        std::span<const Value>(arguments).subspan(reduce ? 0 : 1));
        }
        if (reduce)
            result = next;
        else if (op == M::Map)
            setTypedElement(payload<ViewObject>(result.object()), uint32_t(i), next);
        else if (op == M::Every && !truth(next))
            return Value::boolean(false);
        else if (truth(next)) {
            if (op == M::Filter)
                selected.push_back(v);
            else if (op == M::Some)
                return Value::boolean(true);
            else if (op == M::Find || op == M::FindLast)
                return v;
            else if (op == M::FindIndex || op == M::FindLastIndex)
                return Value::number(i);
        }
    }
    if (reduce && !started)
        error("TypeError", "empty reduce without initial value");
    if (op == M::Filter) {
        const Value size = Value::number(selected.size());
        result = typedSpecies(self, {&size, 1}, selected.size());
        auto &destination = payload<ViewObject>(result.object());
        if (!storePrimitiveElements(destination, 0, selected))
            for (uint32_t j = 0; j < selected.size(); ++j)
                setTypedElement(destination, j, selected[j]);
    }
    if (op == M::Every || op == M::Some)
        return Value::boolean(op == M::Every);
    if (op == M::FindIndex || op == M::FindLastIndex)
        return Value::number(-1);
    return result;
}
} // namespace rockjs
