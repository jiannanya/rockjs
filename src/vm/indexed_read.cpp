#include "runtime/object_payload.hpp"
#include "vm/plain_binary.hpp"
#include "vm/typed_guards.hpp"
#include "vm/indexed_sum.hpp"
#include <cmath>

namespace rockjs {
bool Machine::hasNumberConversion(const IndexedRead &plan) {
    if (plan.numberKey < 0)
        return true;
    if (hasDynamicGlobals)
        return false;
    const auto *entry = cachedGlobal(plan.numberKey);
    if (!entry || entry->isAccessor())
        return false;
    const auto fn = entry->data();
    return fn.is(Tag::Object) && fn.object()->flavor == Flavor::Native &&
           fn.object()->functionIndex() == int(Native::Number);
}

std::optional<Value> Machine::readIndexedExpression(const IndexedRead &plan, std::span<const Value> args) {
    if (args.size() < plan.inputs || heap.due() || hasNativeStackLimit() || frames.size() >= stackProbeDepth ||
        protectedDepth >= int(stackProbeDepth))
        return {};
    checkAgentStop();
    if (!hasNumberConversion(plan))
        return {};
    using K = IndexedRead::Kind;
    const auto asNumber = [](Value value) {
        if (value.is(Tag::Number))
            return value;
        if (value.is(Tag::BigInt))
            return Value::constant(value.big().toDouble());
        return Value::empty();
    };
    const auto readLength = [&](Value base) {
        if (!base.is(Tag::Object))
            return Value::empty();
        auto &object = *base.object();
        if (object.flavor == Flavor::Array)
            return Value::number(object.length);
        if (object.flavor == Flavor::Typed) {
            const auto &view = payload<ViewObject>(&object);
            if (!view.tracksLength || !payload<BufferObject>(view.buffer).shared())
                return readTypedField(object, plan.lengthKey, plan.lengthSite);
        }
        return Value::empty();
    };
    const auto load = [&](const IndexedRead::Step &step, std::span<const Value> inputs, Value divisor) {
        const Value base = inputs[step.x], key = inputs[step.y];
        if (!base.is(Tag::Object) || !key.is(Tag::Number))
            return Value::empty();
        const double k = key.asNumber();
        if (!(k >= 0 && k <= UINT32_MAX) || k != std::trunc(k))
            return Value::empty();
        auto index = uint32_t(k);
        if (step.argument >= 0) {
            if (!divisor.is(Tag::Number))
                return Value::empty();
            const double n = divisor.asNumber();
            if (!(n >= 1 && n <= UINT32_MAX) || n != std::trunc(n))
                return Value::empty();
            if (index >= uint32_t(n))
                index %= uint32_t(n);
        }
        auto &object = *base.object();
        const bool numeric = step.kind == K::NumericElement;
        if (object.flavor == Flavor::Array && !object.indexedFields && index < object.elements.size()) {
            const auto value = object.elements[index];
            return numeric ? asNumber(value) : value;
        }
        if (object.flavor != Flavor::Typed)
            return Value::empty();
        const auto &view = payload<ViewObject>(&object);
        if (index >= view.length())
            return Value::empty();
        if (numeric && view.bigElements()) {
            // The element is consumed exclusively by the intrinsic Number.
            // Convert the integer word once, without creating a BigInt cell.
            return Value::constant(readBigAsNumber(view, index));
        }
        return typedElement(view, index);
    };
    if (plan.element < plan.count) {
        using Combine = IndexedRead::Combine;
        const auto &step = plan.steps[plan.element];
        Value length;
        if (plan.count > 1) {
            length = readLength(args[step.x]);
            if (!length.is(Tag::Number))
                return {};
        }
        const auto value = load(step, args, length);
        if (value.is(Tag::Empty))
            return {};
        if (plan.combine == Combine::None)
            return value;
        if (!length.plainNumber() || !value.plainNumber())
            return {};
        return plan.combine == Combine::LengthFirst ? plainBinary(Operator::Plus, length, value)
                                                    : plainBinary(Operator::Plus, value, length);
    }
    std::array<Value, IndexedRead::arguments + IndexedRead::limit> values;
    for (size_t i = 0; i < plan.inputs; ++i)
        values[i] = args[i];
    for (uint8_t i = 0; i < plan.count; ++i) {
        const auto &step = plan.steps[i];
        const auto a = values[step.x], b = values[step.y];
        auto &out = values[IndexedRead::arguments + i];
        switch (step.kind) {
        case K::Constant:
            out = Value::number(program.numbers[step.argument], heap);
            break;
        case K::Length:
            out = readLength(a);
            if (!out.is(Tag::Number))
                return {};
            break;
        case K::Element:
        case K::NumericElement:
            out = load(step, values, step.argument >= 0 ? values[step.argument] : Value{});
            if (out.is(Tag::Empty))
                return {};
            break;
        case K::ToNumber:
            out = asNumber(a);
            if (out.is(Tag::Empty))
                return {};
            break;
        case K::Binary:
            if (!a.plainNumber() || !b.plainNumber())
                return {};
            out = plainBinary(step.operation, a, b);
            break;
        }
    }
    return values[IndexedRead::arguments + plan.count - 1];
}

bool Machine::sumIndexedCalls(const NumericLoop &loop, Env *env, double first, double end) {
    using Op = NumericLoop::Op;
    using Source = NumericLoop::Source;
    if (loop.calls.size() != 1 || loop.steps.size() != 2 || first < 0 || end > 0x1p32 ||
        end - first > 0x1p28 || heap.due())
        return false;
    const auto &call = loop.calls.front();
    const auto &add = loop.steps.back();
    if (call.math || call.arguments.size() != 2 || loop.steps.front().op != Op::Call ||
        add.op != Op::Add || add.left != add.out || add.right != call.result ||
        loop.operands[add.out].source != Source::Local)
        return false;
    const int position = call.arguments[0] == loop.index ? 0 : 1;
    const auto &input = loop.operands[call.arguments[1 - position]];
    if (call.arguments[position] != loop.index || input.source != Source::Local || input.written)
        return false;
    auto *base = loopBinding(env, input.local);
    auto *target = loopBinding(env, call.callee);
    auto *sum = loopBinding(env, loop.operands[add.out].local, true);
    if (!base || !base->is(Tag::Object) || !target || !sum || !sum->is(Tag::Number))
        return false;
    const auto *code = loopCallee(*target, program.numericLoops);
    if (!code || !code->callPlan || !code->callPlan->indexed || code->callPlan->indexed->inputs != 2)
        return false;
    const auto &plan = *code->callPlan->indexed;
    if (plan.element >= plan.count)
        return false;
    const auto &read = plan.steps[plan.element];
    if (read.x != 1 - position || read.y != position || !hasNumberConversion(plan))
        return false;
    const bool number = read.kind == IndexedRead::Kind::NumericElement;
    const bool periodic = read.argument >= 0;
    auto *array = base->object();
    const auto *view = payloadIf<ViewObject>(array);
    const bool needsLength = periodic || plan.combine != IndexedRead::Combine::None;
    if (view) {
        if (payload<BufferObject>(view->buffer).shared() || view->outOfBounds() ||
            (view->bigElements() && !number) ||
            (needsLength && !hasViewLength(array, typedProtos[size_t(view->type)])))
            return false;
    } else if (array->flavor != Flavor::Array || array->indexedFields)
        return false;
    const auto length = view ? view->length() : array->length;
    if (!length || (!periodic && end > length))
        return false;
    uint32_t at = uint32_t(first) % length;
    const auto next = [&] {
        const auto index = at;
        if (++at == length)
            at = 0;
        return index;
    };
    const auto project = [&](double value) {
        if (plan.combine == IndexedRead::Combine::LengthFirst)
            return double(length) + value;
        if (plan.combine == IndexedRead::Combine::LengthLast)
            return value + double(length);
        return value;
    };
    const auto total = sumIndexedElements(array, number, sum->asNumber(), int64_t(end - first), next, project);
    if (!total)
        return false;
    // A late hole, coercion or out-of-range read must see the original
    // accumulator on replay. No binding has changed before this point.
    *sum = Value::number(*total, heap);
    return true;
}
} // namespace rockjs
