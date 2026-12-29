#include "compiler/bytecode.hpp"
#include <algorithm>

namespace rockjs {
namespace {
void classifyRead(IndexedRead &plan) {
    using K = IndexedRead::Kind;
    using Combine = IndexedRead::Combine;
    if (!plan.count || plan.count > 3)
        return;
    int length = -1, element = -1, array = -1;
    auto combine = Combine::None;
    for (int i = 0; i < plan.count; ++i) {
        const auto &step = plan.steps[i];
        switch (step.kind) {
        case K::Length:
            if (length >= 0 || (array >= 0 && step.x != array))
                return;
            length = IndexedRead::arguments + i;
            array = step.x;
            break;
        case K::Element:
        case K::NumericElement:
            if (element >= 0 || step.x >= plan.inputs || step.y >= plan.inputs ||
                (array >= 0 && step.x != array) || (step.argument >= 0 && step.argument != length))
                return;
            array = step.x;
            element = IndexedRead::arguments + i;
            break;
        case K::Binary:
            if (step.operation != Operator::Plus || i + 1 != plan.count)
                return;
            if (step.x == length && step.y == element)
                combine = Combine::LengthFirst;
            else if (step.x == element && step.y == length)
                combine = Combine::LengthLast;
            else
                return;
            break;
        default:
            return;
        }
    }
    if (element < 0 || (combine == Combine::None && element != IndexedRead::arguments + plan.count - 1))
        return;
    plan.element = uint8_t(element - IndexedRead::arguments);
    plan.combine = combine;
}
} // namespace

void compileIndexedRead(Code &code, const Program &program) {
    using K = IndexedRead::Kind;
    const auto &ops = code.instructions;
    if (code.leaf || code.escapes || code.parameterDefaults || code.needsArguments ||
        code.restSlot >= 0 || ops.size() > 28 ||
        std::none_of(ops.begin(), ops.end(), [](const Instruction &i) {
            return i.op == Op::Get || i.op == Op::IndexLocals;
        }))
        return;
    constexpr uint8_t invalid = 255, number = 254;
    IndexedRead plan{};
    std::array<uint8_t, 8> stack;
    std::array<uint8_t, IndexedRead::arguments> lengths;
    lengths.fill(invalid);
    size_t top = 0;
    auto push = [&](uint8_t ref) {
        if (ref == invalid || top == stack.size())
            return false;
        stack[top++] = ref;
        return true;
    };
    auto parameter = [&](int slot) -> uint8_t {
        for (size_t i = code.parameterSlots.size(); i-- > 0;) {
            if (code.parameterSlots[i] != slot)
                continue;
            if (i >= IndexedRead::arguments)
                return invalid;
            plan.inputs = std::max(plan.inputs, uint8_t(i + 1));
            return uint8_t(i);
        }
        return invalid;
    };
    auto emit = [&](IndexedRead::Step step) {
        if (step.x >= number || step.y >= number || plan.count == plan.steps.size())
            return false;
        plan.steps[plan.count] = step;
        return push(IndexedRead::arguments + plan.count++);
    };
    // Only length reads are shared. An immediately preceding remainder or
    // element has a single consumer, so its result slot can be reused.
    auto last = [&](uint8_t ref) -> IndexedRead::Step * {
        if (plan.count && ref == IndexedRead::arguments + plan.count - 1)
            return &plan.steps[plan.count - 1];
        return nullptr;
    };
    auto binary = [&](K kind, Operator op = {}) {
        if (top < 2 || op > Operator::Ge)
            return false;
        top -= 2;
        if (kind == K::Element && stack[top] < number) {
            const auto index = stack[top + 1];
            if (auto *key = last(index); key && key->kind == K::Binary && key->operation == Operator::Mod) {
                *key = {K::Element, stack[top], key->x, {}, key->y};
                return push(index);
            }
        }
        return emit({kind, stack[top], stack[top + 1], op});
    };
    bool indexed = false;
    const auto finish = [&] {
        if (indexed && top == 1 && stack[0] == IndexedRead::arguments + plan.count - 1) {
            classifyRead(plan);
            code.ensureCallPlan().indexed = std::make_unique<IndexedRead>(plan);
        }
    };
    for (size_t pc = 0; pc < ops.size(); ++pc) {
        const auto &ins = ops[pc];
        switch (ins.op) {
        case Op::Load:
            if (ins.a || !push(parameter(ins.b)))
                return;
            break;
        case Op::Number:
            if (!emit({K::Constant, 0, 0, {}, ins.a}))
                return;
            break;
        case Op::LocalGetNamed: {
            const auto base = parameter(ins.b);
            if (program.strings[ins.a] != "length" || base == invalid)
                return;
            // A custom getter always abandons the plan. For a data field
            // or the builtin length accessor no accepted step can change it.
            if (lengths[base] == invalid) {
                if (!emit({K::Length, base}))
                    return;
                lengths[base] = stack[top - 1];
                plan.lengthKey = ins.a;
            } else if (!push(lengths[base]))
                return;
            break;
        }
        case Op::IndexLocals:
            if (!emit({K::Element, parameter(ins.a), parameter(ins.b)}))
                return;
            indexed = true;
            break;
        case Op::Key:
            if (!top || stack[top - 1] == number || pc + 1 == ops.size() || ops[pc + 1].op != Op::Get)
                return;
            break;
        case Op::Get:
            if (!binary(K::Element))
                return;
            indexed = true;
            break;
        case Op::Undefined: {
            if (++pc == ops.size() || ops[pc].op != Op::Global ||
                program.strings[ops[pc].a] != "Number" || !push(number))
                return;
            plan.numberKey = ops[pc].a;
            break;
        }
        case Op::Call:
        case Op::TailCall:
            if (ins.a != 1 || top < 2 || stack[top - 2] != number)
                return;
            top -= 2;
            if (auto *read = last(stack[top + 1]); read && read->kind == K::Element) {
                read->kind = K::NumericElement;
                stack[top] = stack[top + 1];
                ++top;
            } else if (!emit({K::ToNumber, stack[top + 1]}))
                return;
            // A tail call already returns its value. The implicit
            // undefined return after it is unreachable.
            if (ins.op == Op::TailCall) {
                finish();
                return;
            }
            break;
        case Op::BinaryLocal:
        case Op::BinaryConstant:
            if (ins.op == Op::BinaryLocal ? !push(parameter(ins.b)) : !emit({K::Constant, 0, 0, {}, ins.b}))
                return;
            [[fallthrough]];
        case Op::Binary:
            if (!binary(K::Binary, Operator(ins.a)))
                return;
            break;
        case Op::Add:
        case Op::Subtract:
        case Op::Multiply:
        case Op::Divide:
            if (!binary(K::Binary, Operator(int(ins.op) - int(Op::Add) + int(Operator::Plus))))
                return;
            break;
        case Op::Return:
            if (!ins.a)
                finish();
            return;
        default:
            return;
        }
    }
}
} // namespace rockjs
