#include "compiler/numeric_leaf.hpp"
#include <algorithm>
#include <array>
#include <cmath>

namespace rockjs {
namespace {
Code::PropertyComparison propertyComparison(const Code &code, std::span<const Instruction> ops) {
    if (ops.size() < 6 || code.parameterSlots.size() < 2 || code.parameterSlots[0] == code.parameterSlots[1] ||
        code.parameterDefaults)
        return {};
    if (ops[0].op != Op::Load || ops[0].a || ops[1].op != Op::GetNamed ||
        ops[2].op != Op::Load || ops[2].a || ops[3].op != Op::GetNamed || ops[1].a != ops[3].a ||
        ops[4].op != Op::Binary || Operator(ops[4].a) != Operator::Minus ||
        ops[5].op != Op::Return || ops[5].a)
        return {};
    if (ops[0].b == code.parameterSlots[0] && ops[2].b == code.parameterSlots[1])
        return {ops[1].a, true};
    if (ops[0].b == code.parameterSlots[1] && ops[2].b == code.parameterSlots[0])
        return {ops[1].a, false};
    return {};
}
} // namespace

void compileNumericLeaf(Code &code, const Program &program, std::span<const Instruction> ops,
                        std::pmr::memory_resource *memory) {
    if (auto comparison = propertyComparison(code, ops); comparison.key >= 0) {
        code.ensureCallPlan().comparison = comparison;
        return;
    }
    // A raw double stack discards the operand kind used by compatibility
    // comparators. Keep those functions on the tagged bytecode paths.
    if (program.quickJSCompatibility)
        return;
    std::pmr::vector<NumericStep> plan(memory);
    int depth = 0;
    for (size_t i = 0; i < ops.size(); ++i) {
        const auto ins = ops[i];
        if (ins.op == Op::String && i + 1 < ops.size() && ops[i + 1].op == Op::Pop) {
            ++i;
            continue;
        }
        if (plan.empty() && ins.op == Op::UpdateLocal && ins.a > 0) {
            size_t next = i + 1;
            bool drop =
                next + 1 < ops.size() && ops[next].op == Op::Pop && ops[next + 1].op == Op::Undefined;
            if (drop)
                next += 2;
            if (next < ops.size() && ops[next].op == Op::Return && !ops[next].a)
                code.ensureCallPlan().update = {{ins.a - 1, ins.b / 4}, bool(ins.b & 1), bool(ins.b & 2), !drop};
            return;
        }
        if (ins.op == Op::Return) {
            if (depth == 1 && !ins.a && plan.size() <= UINT32_MAX) {
                auto steps = std::make_unique_for_overwrite<NumericStep[]>(plan.size());
                std::copy(plan.begin(), plan.end(), steps.get());
                auto &call = code.ensureCallPlan();
                call.steps = std::move(steps);
                call.stepCount = uint32_t(plan.size());
            }
            return;
        }
        if (ins.op == Op::Load && !ins.a) {
            int index;
            if (ins.b == code.argumentsSlot && i + 3 < ops.size() && ops[i + 1].op == Op::Number &&
                ops[i + 2].op == Op::Key && ops[i + 3].op == Op::Get) {
                double n = program.numbers[ops[i + 1].a];
                if (!(n >= 0 && n <= INT32_MAX && std::trunc(n) == n))
                    return;
                index = int(n);
                i += 3;
            } else {
                auto p = std::find(code.parameterSlots.rbegin(), code.parameterSlots.rend(), ins.b);
                if (p == code.parameterSlots.rend())
                    return;
                index = int(code.parameterSlots.rend() - p) - 1;
            }
            plan.push_back({NumericOp::Argument, index, 0});
            ++depth;
        } else if (ins.op == Op::Number) {
            plan.push_back({NumericOp::Constant, 0, program.numbers[ins.a]});
            ++depth;
        } else if (ins.op == Op::Binary && depth >= 2) {
            NumericOp op;
            switch (Operator(ins.a)) {
            case Operator::Plus:
                op = NumericOp::Add;
                break;
            case Operator::Minus:
                op = NumericOp::Subtract;
                break;
            case Operator::Times:
                op = NumericOp::Multiply;
                break;
            case Operator::Divide:
                op = NumericOp::Divide;
                break;
            default:
                return;
            }
            plan.push_back({op, 0, 0});
            --depth;
        } else
            return;
        if (depth > 32)
            return;
    }
}

std::optional<double> runNumericLeaf(const Code &code, std::span<const Value> args) {
    std::array<double, 32> stack;
    size_t top = 0;
    for (const auto &step : code.numericLeaf()) {
        switch (step.op) {
        case NumericOp::Argument:
            // Absent arguments can observe an inherited indexed getter.
            if (size_t(step.index) >= args.size() || args[step.index].tag() != Tag::Number)
                return {};
            stack[top++] = args[step.index].asNumber();
            break;
        case NumericOp::Constant:
            stack[top++] = step.constant;
            break;
        case NumericOp::Add:
            --top;
            stack[top - 1] += stack[top];
            break;
        case NumericOp::Subtract:
            --top;
            stack[top - 1] -= stack[top];
            break;
        case NumericOp::Multiply:
            --top;
            stack[top - 1] *= stack[top];
            break;
        case NumericOp::Divide:
            --top;
            stack[top - 1] /= stack[top];
            break;
        }
    }
    return stack[0];
}
} // namespace rockjs
