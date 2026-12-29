#include "compiler/numeric_loop.hpp"
#include <algorithm>
#include <array>
namespace rockjs {
// Bound each local's degree as a function of the iteration count. Accumulating
// a polynomial raises its degree by one. Cyclic or exponential dependencies
// never stabilize and are left to the interpreter.
unsigned bigIntPolynomialDegree(const NumericLoop &plan) {
    using Op = NumericLoop::Op;
    using Source = NumericLoop::Source;
    for (auto &p : plan.operands)
        if (p.source != Source::Local && p.source != Source::Temporary && p.source != Source::Constant)
            return 0;
    if (!plan.calls.empty() || !plan.conversions.empty())
        return 0;
    std::array<unsigned, NumericLoop::maxRegisters> degree{};
    for (unsigned pass = 0; pass <= plan.operands.size() * 5; ++pass) {
        bool changed = false;
        for (auto &s : plan.steps) {
            if (s.left == plan.index || s.right == plan.index || s.left == plan.limit ||
                s.right == plan.limit || plan.operands[s.left].source == Source::Constant ||
                plan.operands[s.right].source == Source::Constant)
                return 0;
            unsigned d;
            if (plan.operands[s.out].source == Source::Temporary) {
                if (s.op == Op::Multiply)
                    d = degree[s.left] + degree[s.right];
                else if (s.op == Op::Add || s.op == Op::Subtract)
                    d = std::max(degree[s.left], degree[s.right]);
                else
                    return 0;
            } else if ((s.op == Op::Add || s.op == Op::Subtract) && s.left == s.out)
                d = degree[s.right] + 1;
            else
                return 0;
            if (d > 4)
                return 0;
            if (d > degree[s.out]) {
                degree[s.out] = d;
                changed = true;
            }
        }
        if (!changed)
            return *std::max_element(degree.begin(), degree.end());
    }
    return 0;
}
} // namespace rockjs
