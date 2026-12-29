#include "compiler/bytecode.hpp"
#include <algorithm>

namespace rockjs {
namespace {
// Leaf operands already refer to the receiver or a formal argument. Only
// accept straight-line operations on one field and an optional short circuit
// to the final return. The only possible write must be the last operation.
std::unique_ptr<NumericFieldExpression> numericField(std::span<const Instruction> ops) {
    if (ops.size() < 3 || ops.back().op != Op::Return || ops.back().a)
        return {};
    ops = ops.first(ops.size() - 1);
    // Jump threading can give the short-circuit edge its own return. Its
    // destination still refers to the original instruction sequence.
    const auto end = int(ops.size());
    if (ops.back().op == Op::Return && !ops.back().a)
        ops = ops.first(ops.size() - 1);
    NumericFieldExpression plan{};
    if (ops.front().op == Op::Load && !ops.front().a && ops.front().b == LeafCode::receiver) {
        if (ops.size() < 5 || ops.back().op != Op::Undefined || ops[end - 2].op != Op::SetNamedDrop)
            return {};
        plan.store = true;
        plan.key = ops[end - 2].a;
        ops = ops.subspan(1, ops.size() - 3);
        if (ops.front().op == Op::Dup && ops[1].op == Op::GetNamed && ops[1].a == plan.key)
            ops = ops.subspan(2);
        else if (ops.front().op == Op::LocalGetNamed && ops.front().b == LeafCode::receiver && ops.front().a == plan.key)
            ops = ops.subspan(1);
        else
            return {};
    } else {
        if (ops.front().op != Op::LocalGetNamed || ops.front().b != LeafCode::receiver)
            return {};
        plan.key = ops.front().a;
        ops = ops.subspan(1);
    }
    while (!ops.empty()) {
        if (plan.count == plan.steps.size())
            return {};
        auto &step = plan.steps[plan.count++];
        auto ins = ops.front();
        ops = ops.subspan(1);
        if (ins.op == Op::Global && !ops.empty() && ops.front().op == Op::Binary) {
            step = {Operator(ops.front().a), SourceKind::Global, ins.a};
            ops = ops.subspan(1);
        } else if (ins.op == Op::BinaryConstant)
            step = {Operator(ins.a), SourceKind::Number, ins.b};
        else if (ins.op == Op::BinaryLocal && ins.b >= 0)
            step = {Operator(ins.a), SourceKind::Local, ins.b};
        else
            return {};
        if (step.operation > Operator::Ge)
            return {};
        if (step.operation >= Operator::Eq && !ops.empty()) {
            if (plan.store || plan.branch || ops.size() < 5 || ops[0].op != Op::Dup ||
                (ops[1].op != Op::True && ops[1].op != Op::False) || ops[1].a != end ||
                ops[2].op != Op::Pop || ops[3].op != Op::LocalGetNamed ||
                ops[3].b != LeafCode::receiver || ops[3].a != plan.key)
                return {};
            plan.branch = plan.count;
            plan.stopOnTrue = ops[1].op == Op::True;
            ops = ops.subspan(4);
        }
    }
    return plan.count ? std::make_unique<NumericFieldExpression>(plan) : nullptr;
}

// Both the destination and the assigned value can be reached by calls.
// Recognize their shape here. The VM must still prove the reads are pure.
bool fieldStore(std::span<const Instruction> ops) {
    auto path = [&]() {
        if (ops.empty())
            return false;
        const auto root = ops.front();
        ops = ops.subspan(1);
        if (root.op == Op::LocalGetMethod) {
            if (ops.empty() || ops.front().op != Op::Call || ops.front().a)
                return false;
            ops = ops.subspan(1);
        } else if (root.op != Op::LocalGetNamed && (root.op != Op::Load || root.a))
            return false;
        while (!ops.empty() && ops.front().op == Op::GetNamed)
            ops = ops.subspan(1);
        return true;
    };
    if (!path() || !path() || ops.empty() || ops.back().op != Op::Return)
        return false;
    return (ops.size() == 2 && ops[0].op == Op::SetNamed) ||
           (ops.size() == 3 && ops[0].op == Op::SetNamedDrop && ops[1].op == Op::Undefined);
}

// A scalar product can use one pair of receiver layouts for every term.
// Operands keep their original property keys, including cross products.
uint8_t fieldProducts(std::span<const Instruction> ops) {
    if (ops.size() < 8 || ops.size() % 4 || ops.back().op != Op::Return)
        return 0;
    const auto terms = ops.size() / 4;
    size_t at = 0;
    for (size_t i = 0; i < terms; ++i) {
        const auto &left = ops[at++], &right = ops[at++], &product = ops[at++];
        if (left.op != Op::LocalGetNamed || right.op != Op::LocalGetNamed ||
            left.b != ops[0].b || right.b != ops[1].b ||
            product.op != Op::Binary || Operator(product.a) != Operator::Times)
            return 0;
        if (i) {
            const auto &combine = ops[at++];
            if (combine.op != Op::Binary ||
                (Operator(combine.a) != Operator::Plus && Operator(combine.a) != Operator::Minus))
                return 0;
        }
    }
    return uint8_t(terms);
}

std::unique_ptr<FieldChoice> fieldChoice(std::span<const Instruction> ops) {
    if (ops.size() < 6 || ops.front().op != Op::LocalGetNamed)
        return {};
    FieldChoice plan;
    plan.condition = ops.front();
    size_t pc = 1;
    if (ops[pc].op != Op::False && ops[pc].op != Op::True) {
        plan.right = ops[pc++];
        if (plan.right.op != Op::Global && plan.right.op != Op::LocalGetNamed &&
            plan.right.op != Op::Number)
            return {};
        if (ops[pc].op == Op::GetNamed)
            plan.rightKey = ops[pc++].a;
        if (ops[pc].op != Op::Binary)
            return {};
        plan.comparison = Operator(ops[pc++].a);
        if (plan.comparison < Operator::Eq || plan.comparison > Operator::StrictNe)
            return {};
    }
    if (ops.size() != pc + 5 || (ops[pc].op != Op::False && ops[pc].op != Op::True) ||
        ops[pc].a != int(pc + 3) || ops[pc + 1].op != Op::LocalGetNamed ||
        ops[pc + 2].op != Op::Return || ops[pc + 3].op != Op::LocalGetNamed ||
        ops[pc + 4].op != Op::Return)
        return {};
    bool fallthrough = ops[pc].op == Op::False;
    plan.arms[fallthrough] = ops[pc + 1];
    plan.arms[!fallthrough] = ops[pc + 3];
    return std::make_unique<FieldChoice>(plan);
}
} // namespace
// Stack effects are verified at all reachable entries. Forward branches only, so the
// entry depths are final when visited. Runtime guards defer observable conversions and arbitrary calls
// to the VM.
void compileLeafCode(Code &c) {
    const auto &source = c.instructions;
    if (source.empty() || c.arrow || c.needsArguments || c.reader || c.writer ||
        c.hasNumericLeaf() || c.updatesCapture() || source.size() > 80)
        return;
    std::vector<int> depths(source.size(), -1);
    std::vector<Instruction> result;
    std::vector<int> address(source.size(), -1);
    depths[0] = 0;
    unsigned writes = 0;
    unsigned calls = 0;
    bool literal = false, methods = false, constructs = false;
    bool terminalCall = false, usesLocals = false;
    auto binding = [&](int slot) {
        if (slot == c.thisSlot)
            return LeafCode::receiver;
        auto it = std::find(c.parameterSlots.rbegin(), c.parameterSlots.rend(), slot);
        if (it != c.parameterSlots.rend())
            return int(c.parameterSlots.rend() - it) - 1;
        // A var redeclaration can share a binding initialized by function entry.
        if (slot == c.restSlot || slot == c.argumentsSlot)
            return LeafCode::invalidBinding;
        auto local = std::find(c.varSlots.begin(), c.varSlots.end(), slot);
        if (local == c.varSlots.end() || local - c.varSlots.begin() >= LeafCode::maxLocals)
            return LeafCode::invalidBinding;
        usesLocals = true;
        return LeafCode::firstLocal - int(local - c.varSlots.begin());
    };
    for (int pc = 0; pc < int(source.size()); ++pc) {
        int depth = depths[pc];
        if (depth < 0)
            continue;
        address[pc] = int(result.size());
        auto ins = source[pc];
        int pop = 0, push = 0;
        switch (ins.op) {
        case Op::Load:
            if (!ins.a && (ins.b = binding(ins.b)) == LeafCode::invalidBinding)
                return;
            push = 1;
            break;
        case Op::LocalGetMethod:
            methods = true;
            if ((ins.b = binding(ins.b)) == LeafCode::invalidBinding)
                return;
            push = 2;
            break;
        case Op::GetMethodNamed:
            methods = true;
            pop = 1;
            push = 2;
            break;
        case Op::LocalGetNamed:
            if ((ins.b = binding(ins.b)) == LeafCode::invalidBinding)
                return;
            push = 1;
            break;
        case Op::StoreDrop:
            if (ins.a || (ins.b = binding(ins.b)) > LeafCode::firstLocal)
                return;
            pop = 1;
            break;
        case Op::Undefined:
        case Op::Null:
        case Op::Boolean:
        case Op::Number:
        case Op::String:
        case Op::Global:
            push = 1;
            break;
        case Op::GetNamed:
            pop = push = 1;
            break;
        case Op::BinaryLocal:
            if ((ins.b = binding(ins.b)) == LeafCode::invalidBinding)
                return;
            [[fallthrough]];
        case Op::BinaryConstant:
        case Op::Binary:
            if (Operator(ins.a) > Operator::Ge && Operator(ins.a) != Operator::Instance)
                return;
            pop = ins.op == Op::Binary ? 2 : 1;
            push = 1;
            break;
        case Op::Add:
        case Op::Subtract:
        case Op::Multiply:
        case Op::Divide:
            ins.a = int(Operator::Plus) + int(ins.op) - int(Op::Add);
            ins.op = Op::Binary;
            pop = 2;
            push = 1;
            break;
        case Op::Unary:
            if (Operator(ins.a) != Operator::Typeof && Operator(ins.a) != Operator::Not &&
                Operator(ins.a) != Operator::Neg &&
                Operator(ins.a) != Operator::Invert && Operator(ins.a) != Operator::Pos)
                return;
            pop = push = 1;
            break;
        case Op::UpdateNamedDrop:
        case Op::UpdateNamed:
            if (++writes > LeafCode::maxWrites)
                return;
            pop = 1;
            push = ins.op == Op::UpdateNamed;
            break;
        case Op::SetNamed:
        case Op::SetNamedDrop:
            if (++writes > LeafCode::maxWrites)
                return;
            pop = 2;
            push = ins.op == Op::SetNamed;
            break;
        case Op::False:
        case Op::True:
        case Op::NotNull:
        case Op::Pop:
            pop = 1;
            break;
        case Op::Dup:
            if (ins.a)
                return;
            pop = 1;
            push = 2;
            break;
        case Op::Jump:
            break;
        case Op::TailCall:
            if (depth != ins.a + 2)
                return;
            terminalCall = true;
            pop = ins.a + 2;
            break;
        case Op::CallDrop:
        case Op::Call:
            ++calls;
            pop = ins.a + 2;
            push = ins.op == Op::Call;
            break;
        case Op::Object:
        case Op::Array:
        case Op::ConstantArray:
            literal = true;
            push = 1;
            break;
        case Op::PackedArray:
        case Op::ShapedLiteral:
            literal = true;
            pop = ins.op == Op::PackedArray ? ins.a : ins.b;
            push = 1;
            break;
        case Op::New:
            constructs = true;
            if (writes || pc + 1 >= int(source.size()) || source[pc + 1].op != Op::Return ||
                source[pc + 1].a || ins.a + 2 != depth)
                return;
            pop = ins.a + 2;
            push = 1;
            break;
        case Op::Return:
            if (ins.a || depth != 1)
                return;
            pop = 1;
            break;
        default:
            return;
        }
        if (depth < pop || (depth = depth - pop + push) > LeafCode::maxStack)
            return;
        auto edge = [&](int target) {
            if (target <= pc || target >= int(source.size()))
                return false;
            int &previous = depths[target];
            if (previous >= 0 && previous != depth)
                return false;
            previous = depth;
            return true;
        };
        if (hasBranchTarget(ins.op) && !edge(ins.a))
            return;
        if (ins.op != Op::Return && ins.op != Op::Jump && ins.op != Op::TailCall && !edge(pc + 1))
            return;
        result.push_back(ins);
    }
    if ((usesLocals && !terminalCall) || (terminalCall && (calls || constructs)))
        return;
    if (calls && !methods && (!literal || writes))
        return;
    for (auto &ins : result)
        if (hasBranchTarget(ins.op))
            ins.a = address[ins.a];
    // This subset cannot mutate or duplicate a fresh object. At run time the
    // VM also excludes object arguments, receiver references and outside objects.
    c.leaf = std::make_unique<LeafCode>();
    c.leaf->terminalCall = terminalCall;
    c.leaf->fieldUpdatesOnly = writes && !calls && !constructs && !terminalCall && !literal;
    c.leaf->pureRead = !calls && !writes && !constructs && !terminalCall;
    c.leaf->methodCalls = methods && calls;
    c.leaf->fieldStore = c.leaf->methodCalls && writes == 1 && fieldStore(result);
    c.leaf->freshTrees = !methods && calls >= 2 && literal &&
                        std::none_of(result.begin(), result.end(), [](const Instruction &i) {
                            return i.op == Op::Dup || i.op == Op::GetNamed ||
                                   i.op == Op::LocalGetNamed || i.op == Op::New;
                        });
    if (c.leaf->pureRead || c.leaf->fieldUpdatesOnly)
        c.leaf->numericField = numericField(result);
    if (c.leaf->pureRead) {
        c.leaf->choice = fieldChoice(result);
        c.leaf->fieldProducts = fieldProducts(result);
    }
    c.leaf->instructions = std::move(result);
}
} // namespace rockjs
