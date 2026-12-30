#include "platform/stack_budget.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/typed_array.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
namespace rockjs {
namespace {
bool usesIntrinsic(Object *array, const char *key, Native function) {
    for (auto *p = array; p; p = p->prototype) {
        if (p->flavor == Flavor::Proxy)
            return false;
        if (p->shape()) {
            if (const auto *v = p->readShapedField(key))
                return v->is(Tag::Object) && v->object()->flavor == Flavor::Native &&
                       v->object()->functionIndex() == int(function);
            continue;
        }
        const auto *desc = p->findProperty(key);
        if (!desc)
            continue;
        return !desc->isAccessor() && desc->data().is(Tag::Object) &&
               desc->data().object()->flavor == Flavor::Native &&
               desc->data().object()->functionIndex() == int(function);
    }
    return false;
}

void fillIndexExpression(Heap &heap, std::span<Value> destination, const NumericLoop::IndexExpression &plan, double first) {
    auto fill = [&](auto operation) {
        auto index = uint32_t(first);
        if (!index) {
            // The first induction value may be negative zero.
            destination.front() = Value::number(operation(first), heap);
            destination = destination.subspan(1);
            ++index;
        }
        if (!plan.period) {
            for (auto &entry : destination)
                entry = Value::number(operation(index++), heap);
            return;
        }
        auto residue = index % plan.period;
        for (auto &entry : destination) {
            entry = Value::number(operation(residue), heap);
            if (++residue == plan.period)
                residue = 0;
        }
    };
    using Op = NumericLoop::Op;
    switch (plan.operation) {
    case Op::Copy: fill([](double index) { return index; }); break;
    case Op::Add: fill([&](double index) { return index + plan.argument; }); break;
    case Op::Subtract: fill([&](double index) { return index - plan.argument; }); break;
    case Op::Multiply: fill([&](double index) { return index * plan.argument; }); break;
    case Op::Divide: fill([&](double index) { return index / plan.argument; }); break;
    default: std::abort();
    }
}
} // namespace
bool Machine::appendIndexedFields(Object *o, uint32_t begin, uint32_t count, Value v, bool induction,
                                  double first) {
    if (!o->shape() || o->shape()->indexed || !o->extensible || o->primitiveWrapper ||
        count > 32 - o->shape()->size)
        return false;
    for (auto *p = o->prototype; p; p = p->prototype)
        if (p->flavor == Flavor::Proxy || p->flavor == Flavor::ModuleNamespace ||
            p->indexedFields || p->indexed() || p->stringBox())
            return false;
    auto &entry = indexTransitions[(o->shape()->size + begin + count) % indexTransitions.size()];
    if (entry.from != o->shape() || entry.begin != begin || entry.count != count) {
        auto *next = o->shape();
        for (uint32_t i = 0; i < count && next; ++i)
            next = next->extend(std::to_string(begin + i));
        entry = {o->shape(), next, begin, count};
    }
    if (!entry.to)
        return false;
    auto offset = o->elements.size();
    o->elements.resize(heap.allocationBudget(), offset + count, v);
    if (induction) {
        for (uint32_t i = 0; i < count; ++i, ++first)
            o->elements.edit(heap.allocationBudget())[offset + i] = Value::constant(first);
    }
    o->setShape(entry.to);
    o->indexedFields = true;
    return true;
}
bool Machine::appendBigIntSequence(const NumericLoop &plan, Env *env, Object *array, Value offset,
                                   uint32_t first, uint32_t end) {
    const uint32_t count = end - first;
    if (!offset.is(Tag::BigInt) || count > 1048576 || count > UINT32_MAX - array->length ||
        hasNativeStackLimit() || frames.size() >= stackProbeDepth || protectedDepth >= int(stackProbeDepth) ||
        !canAppendDense(array))
        return false;
    const auto *converter = loopBinding(env, plan.operands[plan.sequenceConverter].local);
    if (!converter || !converter->is(Tag::Object) || converter->object()->flavor != Flavor::Native ||
        converter->object()->functionIndex() != int(Native::BigIntFn) || !usesCurrentRealm(converter->object()) ||
        !usesIntrinsic(array, "push", Native::Push))
        return false;
    auto &budget = heap.allocationBudget();
    const auto base = offset.big();
    if (auto word = base.asInt64(); word && *word <= INT64_MAX - int64_t(end - 1)) {
        if (Value::canInlineBigInt(*word + first) && Value::canInlineBigInt(*word + (end - 1))) {
            auto elements = array->elements.overwrite(budget, size_t(array->length) + count);
            auto current = *word + first;
            for (auto &element : elements.last(count))
                element = Value::inlineBigInt(current++);
            array->length += count;
            return true;
        }
        array->elements.reserve(budget, size_t(array->length) + count);
        for (auto i = first; i < end; ++i) {
            array->elements.push_back(budget, bigWord(*word + i));
            ++array->length;
        }
        return true;
    }
    BigInt temporary;
    auto integer = base.get(temporary).addWord(first);
    array->elements.reserve(budget, size_t(array->length) + count);
    for (auto i = first; i < end; ++i) {
        array->elements.push_back(budget, big(integer));
        ++array->length;
        if (i + 1 < end)
            integer.increment();
    }
    return true;
}
bool Machine::trimArrayLoop(const NumericLoop &plan, Env *env) {
    if (heap.due() || hasMultipleRealms || frames.size() >= stackProbeDepth ||
        protectedDepth >= int(stackProbeDepth) || (stackBudget && stackBudget->exhausted()))
        return false;
    const auto *base = loopBinding(env, plan.operands[plan.base].local);
    if (!base || !base->is(Tag::Object))
        return false;
    auto *array = base->object();
    if (array->flavor != Flavor::Array || array->prototype != arrayProto)
        return false;
    const auto &bound = plan.operands[plan.limit];
    double limit = bound.number;
    if (bound.source != NumericLoop::Source::Constant) {
        const auto *cell = loopBinding(env, bound.local);
        if (!cell || !cell->is(Tag::Number))
            return false;
        limit = cell->asNumber();
    }
    // Reject conditions that remain true on an empty array. A mutation
    // must not run until every guard has succeeded.
    const auto keep = plan.inclusive ? std::ceil(limit) - 1 : std::floor(limit);
    if (!(keep >= 0 && keep + 8 <= array->length) || !canMoveDense(array))
        return false;
    const bool front = plan.stream == NumericLoop::Stream::TrimFront;
    if (!usesIntrinsic(array, front ? "shift" : "pop", front ? Native::Shift : Native::Pop))
        return false;
    // Complete the reduction in iteration order before mutating either
    // binding. A hole or non-number must restart with the original array.
    if (plan.value >= 0) {
        auto *total = loopBinding(env, plan.operands[plan.value].local, true);
        if (!total || !total->is(Tag::Number))
            return false;
        double result = total->asNumber();
        const auto values = array->elements.view();
        const auto removed = array->length - uint32_t(keep);
        for (uint32_t i = 0; i < removed; ++i) {
            const auto item = values[front ? i : array->length - i - 1];
            if (!item.is(Tag::Number))
                return false;
            result += item.asNumber();
        }
        *total = Value::number(result, heap);
    }
    if (front)
        array->elements.removeFront(array->length - uint32_t(keep));
    else
        array->elements.resize(heap.allocationBudget(), uint32_t(keep));
    array->length = uint32_t(keep);
    return true;
}
bool Machine::runStream(const NumericLoop &plan, Env *env, double first, double end) {
    using Stream = NumericLoop::Stream;
    auto *base = loopBinding(env, plan.operands[plan.base].local);
    if (!base || !base->is(Tag::Object) || first < 0 || end > UINT32_MAX)
        return false;
    auto *o = base->object();
    if (plan.fill == NumericLoop::Fill::BigIntSequence) {
        const auto *offset = plan.value == plan.index ? nullptr : loopBinding(env, plan.operands[plan.value].local);
        if (!offset && plan.value != plan.index)
            return false;
        return appendBigIntSequence(plan, env, o, offset ? *offset : Value::inlineBigInt(0), uint32_t(first),
                                    uint32_t(end));
    }
    if (plan.stride > 1 && o->flavor != Flavor::Typed)
        return false;
    if (plan.stream == Stream::Rotate) {
        // A handful of shifts on a large queue can reuse its spare
        // capacity more cheaply than validating and moving every entry.
        if (o->flavor != Flavor::Array || !o->length || o->length / 32 > end - first ||
            o->prototype != arrayProto || hasMultipleRealms || heap.due() ||
            frames.size() >= stackProbeDepth || protectedDepth >= int(stackProbeDepth) ||
            (stackBudget && stackBudget->exhausted()) || !canMoveDense(o) ||
            !usesIntrinsic(o, "shift", Native::Shift) || !usesIntrinsic(o, "push", Native::Push) ||
            std::ranges::any_of(o->elements, [](Value item) { return item.is(Tag::Empty); }))
            return false;
        // A hole would be read from the prototype and appended as an
        // own property. Only dense arrays can rotate their storage directly.
        const auto amount = uint32_t(end - first) % o->length;
        if (amount) {
            auto items = o->elements.edit(heap.allocationBudget());
            std::rotate(items.begin(), items.begin() + amount, items.end());
        }
        return true;
    }
    auto &v = plan.operands[plan.value];
    bool sum =
        plan.stream == Stream::Sum || plan.stream == Stream::PopSum || plan.stream == Stream::GatherSum;
    auto literal = Value::number(v.number, heap);
    auto *value = v.source == NumericLoop::Source::Constant ? &literal : loopBinding(env, v.local, sum);
    if (!value || value->is(Tag::Empty))
        return false;
    uint32_t begin = uint32_t(first), limit = uint32_t(end), count = limit - begin;
    if (sum) {
        if (!value->is(Tag::Number))
            return false;
        double result = value->asNumber();
        if (plan.stream == Stream::GatherSum) {
            if (plan.fieldOperands.size() != 1 || o == global || o->indexedFields ||
                o->primitiveWrapper || (o->flavor != Flavor::Array && o->flavor != Flavor::Plain))
                return false;
            const auto *input = loopBinding(env, plan.operands[plan.fieldOperands.front()].local);
            if (!input || !input->is(Tag::Object) || input->object()->flavor != Flavor::Array ||
                input->object()->indexedFields)
                return false;
            const auto keys = input->object()->elements.view();
            const uint32_t period = plan.indexFill.period;
            if (!period || period > NumericLoop::maxRegisters || period > keys.size())
                return false;
            // Only read own data slots. The accumulator stays local until
            // the entire projection succeeds. Keep JS addition order even
            // for recurring keys, so rounding and signed zeros are preserved.
            std::array<double, NumericLoop::maxRegisters> cycle;
            auto cursor = begin % period;
            for (uint32_t i = 0; i < std::min(period, count); ++i) {
                const auto item = indexedData(*base, keys[cursor]);
                if (!item.is(Tag::Number))
                    return false;
                cycle[i] = item.asNumber();
                result += cycle[i];
                if (++cursor == period)
                    cursor = 0;
            }
            cursor = 0;
            for (uint32_t i = period; i < count; ++i) {
                result += cycle[cursor];
                if (++cursor == period)
                    cursor = 0;
            }
            *value = Value::number(result, heap);
            return true;
        }
        if (o->flavor == Flavor::Proxy && plan.stream == Stream::Sum) {
            o = forwardingProxyTarget(o, false);
            if (!o || o->flavor != Flavor::Array || o->indexedFields)
                return false;
        }
        if (o->flavor == Flavor::Typed && plan.stream == Stream::Sum) {
            if (payload<ViewObject>(o).bigElements() || limit > payload<ViewObject>(o).length())
                return false;
            for (auto i = begin; i < limit; ++i)
                result += readElement(payload<ViewObject>(o), i);
        } else {
            if (o->flavor != Flavor::Array)
                return false;
            bool pop = plan.stream == Stream::PopSum;
            if (pop) {
                if (!usesIntrinsic(o, "pop", Native::Pop) || o->length != o->elements.size() ||
                    count > o->length || o->properties().fields.contains("length"))
                    return false;
            } else if (limit > o->elements.size())
                return false;
            for (uint32_t i = 0; i < count; ++i) {
                auto element = o->elements[pop ? o->length - i - 1 : begin + i];
                if (!element.is(Tag::Number))
                    return false;
                result += element.asNumber();
            }
            if (pop) {
                o->length -= count;
                o->elements.resize(heap.allocationBudget(), o->length);
            }
        }
        *value = Value::number(result, heap);
        return true;
    }
    bool push = plan.stream == Stream::Push;
    // Projected stores require an ordinary dense destination. Plain
    // indexed objects and typed views have different write semantics.
    const bool projected = plan.fill == NumericLoop::Fill::IndexExpression;
    if (projected && !push && o->flavor != Flavor::Array && o->flavor != Flavor::Proxy)
        return false;
    bool induction = plan.fill == NumericLoop::Fill::Operand && plan.value == plan.index;
    if (plan.fill == NumericLoop::Fill::Null || plan.fill == NumericLoop::Fill::Boolean) {
        literal = plan.fill == NumericLoop::Fill::Null ? Value::null() : Value::boolean(plan.boolean);
        value = &literal;
    }
    if (!push && o->flavor == Flavor::Plain && plan.fill != NumericLoop::Fill::Object)
        return appendIndexedFields(o, begin, count, *value, induction, first);
    std::array<Value, 8> fields;
    Shape *nullShape = nullptr;
    auto adjusted = [&](Value value, size_t field) {
        const auto &change = plan.nullRecord->fields[field];
        if (change.operation == NumericLoop::Op::Copy)
            return value;
        return Value::number(change.operation == NumericLoop::Op::Add ? value.asNumber() + change.number
                                                                      : value.asNumber() - change.number, heap);
    };
    if (plan.fill == NumericLoop::Fill::Object) {
        if (o->flavor != Flavor::Array || (!plan.nullRecord && count > 4096))
            return false;
        if (plan.nullRecord) {
            if (hasNativeStackLimit() || frames.size() >= stackProbeDepth || protectedDepth >= int(stackProbeDepth))
                return false;
            const auto *factory = loopBinding(env, plan.nullRecord->factory);
            if (!factory || !factory->is(Tag::Object))
                return false;
            const auto *method = ordinaryDataField(factory->object(), plan.nullRecord->createKey);
            if (!method || !method->is(Tag::Object) || method->object()->flavor != Flavor::Native ||
                method->object()->functionIndex() != int(Native::Create) || !usesCurrentRealm(method->object()))
                return false;
            nullShape = literalShape(plan.objectLayout);
            if (nullShape == &emptyShape)
                return false;
        }
        for (size_t j = 0; j < plan.fieldOperands.size(); ++j) {
            auto &field = plan.operands[plan.fieldOperands[j]];
            if (field.source == NumericLoop::Source::Constant)
                fields[j] = Value::number(field.number, heap);
            else {
                auto *binding = loopBinding(env, field.local);
                if (!binding || binding->is(Tag::Empty))
                    return false;
                fields[j] = *binding;
            }
            if (plan.nullRecord && plan.nullRecord->fields[j].operation != NumericLoop::Op::Copy) {
                if (!fields[j].is(Tag::Number))
                    return false;
                if (plan.fieldOperands[j] != plan.index)
                    fields[j] = adjusted(fields[j], j);
            }
        }
    }
    if (!push && o->flavor == Flavor::Typed) {
        auto &view = payload<ViewObject>(o);
        const auto writes = plan.stride == 1 ? count : (count - 1) / plan.stride + 1;
        const auto last = begin + (writes - 1) * plan.stride;
        if (view.bigElements() || last >= view.length() || view.immutable() || !value->is(Tag::Number))
            return false;
        if (induction) {
            double current = first;
            for (auto i = begin; i < limit; ++i, ++current)
                writeElement(view, i, current);
        } else {
            fillElements(view, begin, writes, plan.stride, value->asNumber());
        }
        return true;
    }
    if (o->flavor == Flavor::Proxy && plan.stream == Stream::Store) {
        // An absent slot could dispatch an inherited setter during the loop.
        o = forwardingProxyTarget(o, true);
        if (!o || o->flavor != Flavor::Array || o->dictionary() || limit > o->elements.size() ||
            std::ranges::any_of(o->elements.view().subspan(begin, count),
                                [](Value v) { return v.is(Tag::Empty); }))
            return false;
    }
    if (o->flavor != Flavor::Array || !canAppendDense(o) || o->indexedFields ||
        !o->properties().sparseElements().empty())
        return false;
    if (push) {
        if (!usesIntrinsic(o, "push", Native::Push) || count > UINT32_MAX - o->length)
            return false;
        begin = o->length;
        limit = begin + count;
    }
    // Avoid turning a sparse store or a very large incremental growth into one eager allocation.
    if (begin > o->length || (limit > o->length && limit - o->length > 1048576))
        return false;
    if (projected) {
        // A store overwrites only its original interval, never the tail.
        // Leave incremental growth and its allocation failures to the VM.
        if ((!push && limit > o->length) || (push && hasNativeStackLimit()) ||
            frames.size() >= stackProbeDepth || protectedDepth >= int(stackProbeDepth))
            return false;
        auto elements = push ? o->elements.overwrite(heap.allocationBudget(), limit)
                             : o->elements.edit(heap.allocationBudget());
        fillIndexExpression(heap, elements.subspan(begin, count), plan.indexFill, first);
        if (push)
            o->length = limit;
        return true;
    }
    if (nullShape) {
        o->elements.reserve(heap.allocationBudget(), limit);
        auto inputs = std::span<const Value>(fields).first(plan.fieldOperands.size());
        double current = first;
        for (uint32_t i = begin; i < limit; ++i, ++current) {
            for (size_t j = 0; j < inputs.size(); ++j)
                if (plan.fieldOperands[j] == plan.index)
                    fields[j] = adjusted(Value::number(current, heap), j);
            auto *record = make(Flavor::Plain, nullptr);
            record->elements.assign(heap.allocationBudget(), inputs.begin(), inputs.end());
            record->indexedFields = nullShape->indexed;
            record->setShape(nullShape);
            o->elements.push_back(heap.allocationBudget(), obj(record));
            ++o->length;
        }
        return true;
    }
    if (limit > o->length) {
        o->elements.resize(heap.allocationBudget(), limit);
        o->length = limit;
    }
    if (plan.fill == NumericLoop::Fill::Object) {
        double current = first;
        for (auto i = begin; i < limit; ++i, ++current) {
            for (size_t j = 0; j < plan.fieldOperands.size(); ++j)
                if (plan.fieldOperands[j] == plan.index)
                    fields[j] = Value::number(current, heap);
            o->elements.edit(heap.allocationBudget())[i] = makeObjectLiteral(
                plan.objectLayout, std::span<const Value>(fields).first(plan.fieldOperands.size()));
        }
    } else if (induction) {
        double current = first;
        for (auto i = begin; i < limit; ++i, ++current)
            o->elements.edit(heap.allocationBudget())[i] = Value::number(current, heap);
    } else
        std::fill_n(o->elements.edit(heap.allocationBudget()).begin() + begin, limit - begin, *value);
    return true;
}
} // namespace rockjs
