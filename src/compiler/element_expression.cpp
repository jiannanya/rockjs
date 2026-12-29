#include "compiler/element_expression.hpp"

namespace rockjs {
bool ElementExpression::compile(const Code &code, bool reduce, bool allowStore) {
    if (code.functionKind != FunctionKind::Ordinary || code.generator || code.async || code.evalCode ||
        code.parameterDefaults || code.restSlot >= 0 || code.needsArguments || code.escapes ||
        code.instructions.empty() || code.instructions.size() > 12)
        return false;

    auto parameter = [&](int slot) -> uint8_t {
        // Sloppy functions can have duplicate names. The last formal wins.
        for (size_t i = code.parameterSlots.size(); i-- > 0;)
            if (code.parameterSlots[i] == slot) {
                const auto position = i + (reduce ? 0 : 1);
                return position <= Index ? uint8_t(position) : None;
            }
        return None;
    };
    auto input = [&](int depth, int slot) -> uint8_t {
        for (uint8_t i = 0; i < inputCount; ++i)
            if (inputs[i].depth == depth && inputs[i].slot == slot)
                return FirstInput + i;
        if (inputCount == inputs.size())
            return None;
        inputs[inputCount] = {depth, slot};
        return FirstInput + inputCount++;
    };
    std::array<uint8_t, 5> stack;
    size_t top = 0;
    auto push = [&](uint8_t ref) {
        if (ref == None || top == stack.size())
            return false;
        stack[top++] = ref;
        return true;
    };
    auto combine = [&](Operator op) {
        if (op > Operator::Ge || stepCount == steps.size() || top < 2)
            return false;
        --top;
        steps[stepCount] = {op, stack[top - 1], stack[top]};
        stack[top - 1] = FirstResult + stepCount++;
        return true;
    };

    const auto &ops = code.instructions;
    for (size_t pc = 0; pc < ops.size(); ++pc) {
        const auto &ins = ops[pc];
        switch (ins.op) {
        case Op::Load:
            if (ins.a < 0 || !push(ins.a ? input(ins.a, ins.b) : parameter(ins.b)))
                return false;
            break;
        case Op::Number:
            if (!push(input(0, ins.a)))
                return false;
            break;
        case Op::BinaryLocal:
        case Op::BinaryConstant:
            if (!push(ins.op == Op::BinaryLocal ? parameter(ins.b) : input(0, ins.b)) ||
                !combine(Operator(ins.a)))
                return false;
            break;
        case Op::Binary:
            if (!combine(Operator(ins.a)))
                return false;
            break;
        case Op::Add:
        case Op::Subtract:
        case Op::Multiply:
        case Op::Divide:
            if (!combine(Operator(int(ins.op) - int(Op::Add) + int(Operator::Plus))))
                return false;
            break;
        case Op::StoreDrop:
            if (!allowStore || ins.a <= 0 || top != 1 || pc + 2 >= ops.size() ||
                ops[pc + 1].op != Op::Undefined || ops[pc + 2].op != Op::Return || ops[pc + 2].a)
                return false;
            store = input(ins.a, ins.b);
            result = stack[0];
            return store != None;
        case Op::Return:
            if (top != 1 || ins.a)
                return false;
            result = stack[0];
            return true;
        default:
            return false;
        }
    }
    return false;
}
} // namespace rockjs
