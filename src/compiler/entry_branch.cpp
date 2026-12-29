#include "compiler/bytecode.hpp"
#include <algorithm>

namespace rockjs {
namespace {
using K = SourceKind;
std::optional<Operand> parameter(int slot, const Code &c) {
    if (slot == c.thisSlot)
        return Operand{K::Local, -1};
    auto it = std::find(c.parameterSlots.rbegin(), c.parameterSlots.rend(), slot);
    if (it != c.parameterSlots.rend())
        return Operand{K::Local, int(c.parameterSlots.rend() - it) - 1};
    return {};
}
std::optional<Operand> input(Instruction ins, const Code &c) {
    switch (ins.op) {
    case Op::Load:
        return ins.a == 0 ? parameter(ins.b, c) : std::nullopt;
    case Op::LocalGetNamed:
        if (auto arg = parameter(ins.b, c))
            return Operand{K::Field, ins.a, arg->slot};
        return {};
    case Op::Global:
        return Operand{K::Global, ins.a};
    case Op::Boolean:
        return Operand{K::Boolean, ins.a};
    case Op::Number:
        return Operand{K::Number, ins.a};
    case Op::Null:
        return Operand{K::Null};
    case Op::Undefined:
        return Operand{K::Undefined};
    default:
        return {};
    }
}
struct Builder {
    const Code &c;
    EntryBranches plan;
    bool hasReturn = false;
    int visit(int start, unsigned depth) {
        const auto &ops = c.instructions;
        if (depth > 3 || start + 1 >= int(ops.size()))
            return ~start;
        auto left = input(ops[start], c);
        if (!left)
            return ~start;
        int id = int(plan.nodes.size());
        if (ops[start + 1].op == Op::Return && ops[start + 1].a == 0) {
            hasReturn = true;
            plan.nodes.push_back({start, *left});
            return id;
        }
        auto right = input(ops[start + 1], c);
        int pc = start + 2;
        Operator op;
        if (right && pc < int(ops.size()) && ops[pc].op == Op::Binary) {
            op = Operator(ops[pc++].a);
        } else if (ops[start + 1].op == Op::BinaryLocal) {
            right = parameter(ops[start + 1].b, c);
            op = Operator(ops[start + 1].a);
        } else
            return ~start;
        if (!right || (op != Operator::Instance && (op < Operator::Eq || op > Operator::Ge)) ||
            pc >= int(ops.size()))
            return ~start;
        auto branch = ops[pc];
        if ((branch.op != Op::True && branch.op != Op::False) || branch.a <= pc)
            return ~start;
        EntryBranches::Node node{start, *left, *right, op};
        if (op <= Operator::StrictNe) {
            auto nullish = [](Operand operand) { return operand.kind == K::Null || operand.kind == K::Undefined; };
            if (nullish(node.left))
                std::swap(node.left, node.right);
            if (nullish(node.right)) {
                using Comparison = EntryBranches::NullComparison;
                node.nullComparison = (op == Operator::Eq || op == Operator::Ne) ? Comparison::Nullish
                                    : node.right.kind == K::Null              ? Comparison::Null
                                                                               : Comparison::Undefined;
            }
        }
        plan.nodes.push_back(node);
        int next = visit(pc + 1, depth + 1), taken = visit(branch.a, depth + 1);
        plan.nodes[id].yes = branch.op == Op::True ? taken : next;
        plan.nodes[id].no = branch.op == Op::True ? next : taken;
        return id;
    }
};
} // namespace
void compileEntryBranches(Code &code) {
    if (code.leaf || code.arrow || code.needsArguments || code.writer ||
        code.reader || code.hasNumericLeaf() || code.updatesCapture())
        return;
    Builder builder{code};
    int start = 0;
    const auto &ops = code.instructions;
    if (ops.size() > 2 && ops[0].op == Op::UpdateGlobal && ops[1].op == Op::Pop) {
        builder.plan.counterKey = ops[0].a;
        builder.plan.decrement = ops[0].b & 1;
        start = 2;
    }
    if (builder.visit(start, 0) == 0 && builder.hasReturn && builder.plan.nodes.size() > 1)
        code.entryBranches = std::make_unique<EntryBranches>(std::move(builder.plan));
}
} // namespace rockjs
