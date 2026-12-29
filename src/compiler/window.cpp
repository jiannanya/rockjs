#include "compiler/window_bindings.hpp"
#include <algorithm>
#include <span>

namespace rockjs {
namespace {
using W = WindowOp;

bool usesPropertySite(Op op) {
    switch (op) {
    case Op::StackInvoke:
    case Op::StackInvokeNested:
    case Op::StackInvokeLocal:
    case Op::StackFieldNullBranch:
    case Op::StackFieldArithmetic:
    case Op::StackFieldStore:
    case Op::StackFieldReturn:
    case Op::StackFields:
    case Op::StackFieldMethod:
    case Op::StackFieldGlobal:
    case Op::LocalGetMethod:
    case Op::LocalGetNamed:
    case Op::GetMethodNamed:
    case Op::GetNamed:
    case Op::SetNamed:
    case Op::SetNamedDrop:
    case Op::UpdateNamed:
    case Op::UpdateNamedDrop:
        return true;
    default:
        return false;
    }
}
bool usesPropertySite(W op) {
    return op == W::GetField || op == W::SetField || op == W::UpdateField;
}
template <class Plan> bool reservePropertySites(Plan &plan) {
    auto property = [](const auto &instruction) { return usesPropertySite(instruction.op); };
    const auto count = std::count_if(plan.instructions.begin(), plan.instructions.end(), property);
    if (count > UINT16_MAX)
        return false;
    plan.sites.resize(count);
    size_t index = 0;
    for (auto &instruction : plan.instructions)
        if (property(instruction))
            instruction.site = uint16_t(index++);
    return true;
}

// Only replace the leading opcode. Branches and entry guards can still
// resume at any suffix, including another fused sequence.
Op stackSequence(std::span<const Instruction> ops) {
    const auto current = ops[0].op, next = ops[1].op;
    auto branch = [](Op op) { return op == Op::True || op == Op::False; };
    auto call = [](Op op) { return op == Op::Call || op == Op::CallDrop || op == Op::TailCall; };
    if ((current == Op::Binary || current == Op::BinaryLocal || current == Op::BinaryConstant) &&
        branch(next) && Operator(ops[0].a) >= Operator::Eq && Operator(ops[0].a) <= Operator::Ge)
        return current == Op::Binary        ? Op::StackCompareBranch
               : current == Op::BinaryLocal ? Op::StackCompareLocalBranch
                                            : Op::StackCompareConstantBranch;
    if (current == Op::Boolean && next == Op::Binary && ops.size() >= 3 && branch(ops[2].op) &&
        (Operator(ops[1].a) == Operator::StrictEq || Operator(ops[1].a) == Operator::StrictNe))
        return Op::StackBooleanBranch;
    if (current == Op::UpdateLocalDrop && next == Op::Jump)
        return Op::StackUpdateJump;
    if (current == Op::Undefined) {
        if (next == Op::Return && !ops[1].a)
            return Op::StackUndefinedReturn;
        if (next == Op::Global) {
            size_t end = 2;
            while (end < ops.size() && ops[end].op == Op::LocalGetNamed)
                ++end;
            if (end > 2 && end < ops.size() && call(ops[end].op) && ops[end].a == int(end - 2))
                return Op::StackGlobalFieldCall;
            return Op::StackUndefinedGlobal;
        }
    }
    const bool field = current == Op::LocalGetNamed;
    const bool local = current == Op::Load && ops[0].a == 0;
    if (current == Op::LocalGetMethod) {
        if (call(next))
            return Op::StackInvoke;
        if (next == Op::Load && !ops[1].a && ops.size() >= 3 && call(ops[2].op))
            return Op::StackInvokeLocal;
    }
    if (field && next == Op::GetMethodNamed && ops.size() >= 3 && call(ops[2].op))
        return Op::StackInvokeNested;
    if (local && call(next))
        return Op::StackLoadCall;
    if (local && next == Op::Load && !ops[1].a)
        return Op::StackLoadPair;
    if (local && ops.size() >= 4 && next == Op::LocalGetNamed && ops[2].op == Op::GetNamed &&
        ops[3].op == Op::SetNamedDrop)
        return Op::StackCopyFields;
    if ((field || local) && ops.size() >= 4 && next == Op::Null && ops[2].op == Op::Binary &&
        Operator(ops[2].a) >= Operator::Eq && Operator(ops[2].a) <= Operator::StrictNe && branch(ops[3].op))
        return field ? Op::StackFieldNullBranch : Op::StackLocalNullBranch;
    if (!field)
        return current;
    if (next == Op::LocalGetNamed && ops.size() >= 3 &&
        (ops[2].op == Op::Add || ops[2].op == Op::Subtract ||
         ops[2].op == Op::Multiply || ops[2].op == Op::Divide))
        return Op::StackFieldArithmetic;
    if (next == Op::Return && !ops[1].a)
        return Op::StackFieldReturn;
    if (next == Op::StoreDrop && !ops[1].a)
        return Op::StackFieldStore;
    if (next == Op::GetNamed)
        return Op::StackFields;
    if (next == Op::GetMethodNamed)
        return Op::StackFieldMethod;
    if (next == Op::Global)
        return Op::StackFieldGlobal;
    return current;
}

// Property sites and branch targets already refer to the original indices.
// Fuse adjacent dispatches without removing or relocating instructions.
void fuseWindowReads(std::span<WindowInstruction> ops) {
    auto call = [](W op) { return op == W::Call || op == W::Tail; };
    for (size_t pc = 0; pc + 1 < ops.size(); ++pc) {
        auto &first = ops[pc];
        if (first.op != W::GetField)
            continue;
        const auto &next = ops[pc + 1];
        if (next.op == W::GetField) {
            if (pc + 2 < ops.size() && call(ops[pc + 2].op)) {
                first.op = W::PairInvoke;
                pc += 2;
                continue;
            }
            const bool store = pc + 2 < ops.size() && ops[pc + 2].op == W::SetField &&
                               next.x == first.out && ops[pc + 2].y == next.out &&
                               ops[pc + 2].x != next.out && ops[pc + 2].x != first.out;
            first.op = store ? W::CopyFields : W::GetFieldPair;
        } else if (call(next.op))
            first.op = W::ReadInvoke;
        else if (next.op == W::CompareTrue || next.op == W::CompareFalse)
            first.op = W::ReadBranch;
        else
            continue;
        ++pc;
    }
}

struct Effect {
    int pop, push;
};
Effect effect(Instruction i) {
    switch (i.op) {
    case Op::Undefined:
    case Op::Null:
    case Op::Boolean:
    case Op::Number:
    case Op::String:
    case Op::Load:
    case Op::Global:
    case Op::LocalGetNamed:
    case Op::IndexLocals:
    case Op::UpdateLocal:
    case Op::UpdateGlobal:
        return {0, 1};
    case Op::LocalGetMethod:
        return {0, 2};
    case Op::ResolveBinding:
        return i.b == int(BindingResolution::Global) ? Effect{0, 1} : Effect{-1, 0};
    case Op::GetMethodNamed:
        return {1, 2};
    case Op::Dup:
        return i.a ? Effect{-1, 0} : Effect{1, 2};
    case Op::Slide:
        return {i.a + 1, 1};
    case Op::Pop:
    case Op::StoreDrop:
    case Op::PutGlobalDrop:
    case Op::InitDrop:
    case Op::UpdateNamedDrop:
    case Op::True:
    case Op::False:
    case Op::NotNull:
    case Op::Return:
        return {1, 0};
    case Op::Store:
    case Op::Init:
    case Op::PutGlobal:
    case Op::ReadBinding:
    case Op::Key:
    case Op::Unary:
    case Op::GetNamed:
    case Op::BinaryLocal:
    case Op::BinaryConstant:
    case Op::UpdateNamed:
        return {1, 1};
    case Op::SetNamed:
    case Op::Get:
    case Op::Binary:
    case Op::Add:
    case Op::Subtract:
    case Op::Multiply:
    case Op::Divide:
    case Op::WriteBinding:
        return {2, 1};
    case Op::SetNamedDrop:
        return {2, 0};
    case Op::Set:
        return {3, 1};
    case Op::SetDrop:
        return {3, 0};
    case Op::New:
    case Op::Call:
        return {i.a + 2, 1};
    case Op::CallDrop:
    case Op::TailCall:
        return {i.a + 2, 0};
    case Op::Enter:
    case Op::Leave:
    case Op::CloneScope:
    case Op::UpdateLocalDrop:
    case Op::Jump:
    case Op::CompareLocalsFalse:
        return {0, 0};
    default:
        return {-1, 0};
    }
}
class Lower {
    Code &c;
    const Program &p;
    int base;
    WindowCode result;
    std::span<const Instruction> input;
    std::vector<int> depth, address, stack;
    std::vector<bool> entry;
    int line = 0, block = 0;
    auto &emit(W op, int dst = 0, int x = 0, int y = 0, int arg = 0, int z = 0) {
        return result.instructions.emplace_back(
            WindowInstruction{op, uint8_t(dst), uint8_t(x), uint8_t(y), uint8_t(z), arg, line});
    }
    int temp() const {
        return base + int(stack.size());
    }
    int pop() {
        int x = stack.back();
        stack.pop_back();
        return x;
    }
    void move(int dst, int value) {
        if (dst != value)
            emit(W::Move, dst, value);
    }
    int argumentWindow(int first, int count) {
        // A contiguous range of constants or locals can be borrowed until
        // the call returns. Stores already flush earlier aliases to temps.
        if (count && !c.needsArguments && stack[first] + count <= base) {
            int i = 1;
            while (i < count && stack[first + i] == stack[first] + i)
                ++i;
            if (i == count)
                return stack[first];
        }
        for (int j = first; j < int(stack.size()); ++j)
            move(base + j, stack[j]);
        return base + first;
    }
    void flush(int source = -1) {
        for (size_t k = 0; k < stack.size(); ++k) {
            int dest = base + int(k);
            if (stack[k] != dest && (source < 0 || stack[k] == source)) {
                move(dest, stack[k]);
                stack[k] = dest;
            }
        }
    }
    void push(W op, int x = 0, int y = 0, int arg = 0, int z = 0) {
        int out = temp();
        emit(op, out, x, y, arg, z);
        stack.push_back(out);
    }
    int local(int slot) const {
        return 4 + slot;
    }
    bool flow() {
        std::vector<int> work{0};
        depth[0] = 0;
        while (!work.empty()) {
            int pc = work.back();
            work.pop_back();
            Instruction i = input[pc];
            if (i.op == Op::Enter || i.op == Op::Leave || i.op == Op::CloneScope)
                result.clearLocals = true;
            auto fx = effect(i);
            if (fx.pop < 0 || depth[pc] < fx.pop || (i.op == Op::Return && i.a))
                return false;
            int n = depth[pc] - fx.pop + fx.push;
            if (base + n + 1 > int(WindowCode::limit))
                return false;
            result.slots = std::max(result.slots, unsigned(base + n + 1));
            auto edge = [&](int to) {
                if (to < 0 || to >= int(depth.size()))
                    return false;
                if (depth[to] < 0) {
                    depth[to] = n;
                    work.push_back(to);
                }
                return depth[to] == n;
            };
            if (windowBranch(i.op)) {
                if (!edge(i.a))
                    return false;
                entry[i.a] = true;
            }
            if (i.op != Op::Jump && i.op != Op::Return && i.op != Op::TailCall && !edge(pc + 1))
                return false;
        }
        return true;
    }
    bool lower(int pc) {
        auto i = input[pc];
        line = i.line;
        auto &ops = result.instructions;
        if (entry[pc] || (pc > 0 && depth[pc - 1] < 0)) {
            stack.resize(depth[pc]);
            for (int j = 0; j < depth[pc]; ++j)
                stack[j] = base + j;
            block = int(ops.size());
        }
        address[pc] = int(ops.size());
        int a = i.a, b = i.b;
        auto store = [&](int dst, int value) {
            size_t before = ops.size();
            flush(dst);
            if (value >= base && before == ops.size() && int(ops.size()) > block &&
                ops.back().out == value && std::find(stack.begin(), stack.end(), value) == stack.end()) {
                // Only instructions that actually produce a register have nonzero out.
                ops.back().out = uint8_t(dst);
            } else
                move(dst, value);
        };
        switch (i.op) {
        case Op::StackClear:
            for (int j = 0; j < b; ++j) {
                const int slot = local(a + j);
                flush(slot);
                move(slot, 0);
            }
            break;
        case Op::Undefined:
            stack.push_back(0);
            break;
        case Op::Null:
            stack.push_back(1);
            break;
        case Op::Boolean:
            stack.push_back(a ? 3 : 2);
            break;
        case Op::Number:
            push(W::Number, 0, 0, a);
            break;
        case Op::String:
            push(W::String, 0, 0, a);
            break;
        case Op::Load:
            if (!a)
                stack.push_back(local(b));
            else
                push(W::Capture, 0, 0, b, a);
            if (a > 255)
                return false;
            break;
        case Op::Global:
            push(W::Global, 0, 0, a);
            break;
        case Op::ResolveBinding:
            push(W::ResolveGlobal, 0, 0, a);
            break;
        case Op::ReadBinding: {
            int reference = pop();
            push(W::ReadBinding, reference, 0, a);
            break;
        }
        case Op::WriteBinding: {
            int value = pop(), reference = pop();
            push(W::WriteBinding, reference, value, a);
            break;
        }
        case Op::PutGlobal:
        case Op::PutGlobalDrop: {
            int v = i.op == Op::PutGlobal ? stack.back() : pop();
            emit(W::PutGlobal, 0, v, 0, a);
            break;
        }
        case Op::Init:
        case Op::Store:
        case Op::StoreDrop:
        case Op::InitDrop: {
            if (a || (!result.clearLocals && p.layouts[c.layout].isConstant(b)))
                return false;
            int v = pop();
            store(local(b), v);
            if (i.op == Op::Init || i.op == Op::Store)
                stack.push_back(local(b));
            break;
        }
        case Op::Pop:
            pop();
            break;
        case Op::Dup: {
            int v = stack.back();
            if (v >= base)
                push(W::Move, v);
            else
                stack.push_back(v);
            break;
        }
        case Op::Slide: {
            int value = pop();
            stack.resize(stack.size() - a);
            if (value >= base) {
                move(temp(), value);
                stack.push_back(temp());
            } else {
                stack.push_back(value);
            }
            break;
        }
        case Op::LocalGetMethod:
        case Op::GetMethodNamed:
        case Op::LocalGetNamed:
        case Op::GetNamed: {
            int v = (i.op == Op::LocalGetMethod || i.op == Op::LocalGetNamed) ? local(b) : pop();
            if (i.op == Op::LocalGetMethod || i.op == Op::GetMethodNamed)
                stack.push_back(v);
            push(W::GetField, v, 0, a);
            break;
        }
        case Op::SetNamedDrop:
        case Op::SetNamed: {
            int v = pop(), o = pop();
            emit(W::SetField, 0, o, v, a);
            if (i.op == Op::SetNamed)
                push(W::Move, v);
            break;
        }
        case Op::Key: {
            int v = pop();
            // Carry the base of a computed reference through lowering.
            // A standalone ToPropertyKey has no receiver to validate.
            push(W::Key, v, a ? stack.back() : 0, a);
            break;
        }
        case Op::IndexLocals:
            push(W::GetIndex, local(a), local(b));
            break;
        case Op::Get: {
            int k = pop(), o = pop();
            push(W::GetIndex, o, k);
            break;
        }
        case Op::Set:
        case Op::SetDrop: {
            int v = pop(), k = pop(), o = pop();
            emit(W::SetIndex, 0, o, k, 0, v);
            if (i.op == Op::Set)
                push(W::Move, v);
            break;
        }
        case Op::Unary: {
            int v = pop();
            push(W::Unary, v, 0, a);
            break;
        }
        case Op::BinaryLocal:
        case Op::BinaryConstant:
        case Op::Add:
        case Op::Subtract:
        case Op::Multiply:
        case Op::Divide:
        case Op::Binary: {
            int rhs;
            if (i.op == Op::BinaryLocal)
                rhs = local(b);
            else if (i.op == Op::BinaryConstant) {
                rhs = temp();
                emit(W::Number, rhs, 0, 0, b);
            } else
                rhs = pop();
            int lhs = pop();
            if (i.op >= Op::Add && i.op <= Op::Divide)
                a = int(Operator::Plus) + int(i.op) - int(Op::Add);
            push(W::Binary, lhs, rhs, a);
            break;
        }
        case Op::CompareLocalsFalse: {
            auto t = c.localTests[b];
            const int offset = i.site == UINT16_MAX ? 0 : i.site;
            flush();
            int rhs = t.constant ? temp() : local(offset + t.right);
            if (t.constant)
                emit(W::Number, rhs, 0, 0, t.right);
            emit(W::CompareFalse, 0, local(offset + t.left), rhs, a, int(t.op));
            break;
        }
        case Op::False:
        case Op::True:
        case Op::NotNull: {
            int cond = pop();
            flush();
            if (i.op != Op::NotNull && int(ops.size()) > block && ops.back().op == W::Binary &&
                ops.back().out == cond && cond >= base) {
                ops.back().op = i.op == Op::True ? W::CompareTrue : W::CompareFalse;
                ops.back().out = 0;
                ops.back().z = uint8_t(ops.back().argument);
                ops.back().argument = a;
            } else
                emit(i.op == Op::True    ? W::IfTrue
                     : i.op == Op::False ? W::IfFalse
                                         : W::IfNotNull,
                    0, cond, 0, a);
            break;
        }
        case Op::Jump:
            flush();
            emit(W::Jump, 0, 0, 0, a);
            break;
        case Op::UpdateNamed:
        case Op::UpdateNamedDrop: {
            int v = pop(), out = i.op == Op::UpdateNamed ? temp() : 0;
            emit(W::UpdateField, out, v, b, a);
            if (out)
                stack.push_back(out);
            break;
        }
        case Op::UpdateLocal:
        case Op::UpdateLocalDrop: {
            if (a || (!result.clearLocals && p.layouts[c.layout].isConstant(b / 4)))
                return false;
            int loc = local(b / 4);
            flush(loc);
            int out = i.op == Op::UpdateLocal ? temp() : 0;
            emit(W::UpdateLocal, out, loc, b & 3);
            if (out)
                stack.push_back(out);
            break;
        }
        case Op::UpdateGlobal:
            push(W::UpdateGlobal, 0, b, a);
            break;
        case Op::Call:
        case Op::New:
        case Op::TailCall:
        case Op::CallDrop: {
            int first = int(stack.size()) - a, fn = stack[first - 1], receiver = stack[first - 2];
            const int arguments = argumentWindow(first, a);
            // Keep receiver and target slots above the locals even for a
            // borrowed range. Weak-ref cleanup can retire a copied suffix,
            // but must never overwrite the caller's live local bindings.
            int traceSlots = std::max(base + first, arguments + a);
            for (int reg : stack)
                traceSlots = std::max(traceSlots, reg + 1);
            stack.resize(first - 2);
            int out = (i.op == Op::New || i.op == Op::Call) ? temp() : 0;
            auto &call = emit(i.op == Op::New        ? W::Construct
                              : i.op == Op::TailCall ? W::Tail
                                                     : W::Call,
                              out, receiver, fn, a, arguments);
            call.traceSlots = uint8_t(traceSlots);
            if (out)
                stack.push_back(out);
            break;
        }
        case Op::Return:
            emit(W::Return, 0, pop());
            break;
        default:
            return false;
        }
        if (pc + 1 < int(depth.size()) && entry[pc + 1] && i.op != Op::Jump && i.op != Op::Return &&
            i.op != Op::TailCall)
            flush();
        return true;
    }

  public:
    Lower(Code &code, const Program &prog)
        : c(code), p(prog), base(4 + int(p.layouts[c.layout].bindingCount())),
          input(c.instructions), depth(input.size(), -1), address(depth.size()), entry(depth.size()) {}
    void run() {
        result.clearLocals = !c.lexicalSlots.empty();
        if (!flow())
            return;
        WindowBindings bindings;
        if (result.clearLocals) {
            if (!bindings.prepare(c, p))
                return;
            result.slots += bindings.locals + 4 - unsigned(base);
            if (result.slots > WindowCode::limit)
                return;
            base = 4 + int(bindings.locals);
            input = bindings.instructions;
        }
        result.locals = uint16_t(base - 4);
        if (!p.useRegisters) {
            for (size_t pc = 0; !result.clearLocals && pc < depth.size(); ++pc) {
                if (depth[pc] < 0)
                    continue;
                auto i = input[pc];
                switch (i.op) {
                case Op::Store:
                case Op::StoreDrop:
                case Op::Init:
                case Op::InitDrop:
                    if (i.a || p.layouts[c.layout].isConstant(i.b))
                        return;
                    break;
                case Op::UpdateLocal:
                case Op::UpdateLocalDrop:
                    if (i.a || p.layouts[c.layout].isConstant(i.b / 4))
                        return;
                    break;
                default:
                    break;
                }
            }
            auto plan = std::make_unique<StackFramePlan>();
            plan->slots = result.slots - 4;
            plan->locals = result.locals;
            plan->clearLocals = result.clearLocals;
            if (result.clearLocals)
                plan->instructions = std::move(bindings.instructions);
            else
                plan->instructions.assign(input.begin(), input.end());
            // Arguments can carry a lazy sentinel and must retain each observation point.
            if (!c.needsArguments)
                for (size_t pc = 0; pc + 1 < depth.size(); ++pc)
                    plan->instructions[pc].op = stackSequence(input.subspan(pc));
            if (reservePropertySites(*plan))
                c.stackFrame = std::move(plan);
            return;
        }
        for (int pc = 0; pc < int(depth.size()); ++pc)
            if (depth[pc] >= 0 && !lower(pc))
                return;
        for (auto &ins : result.instructions) {
            switch (ins.op) {
            case W::Jump:
            case W::CompareFalse:
            case W::CompareTrue:
            case W::IfTrue:
            case W::IfFalse:
            case W::IfNotNull:
                ins.argument = address[ins.argument];
                break;
            default:
                break;
            }
        }
        if (!reservePropertySites(result))
            return;
        // Preserve every suffix instruction so a branch can still enter
        // inside a sequence. Lazy arguments require individual observations.
        if (!c.needsArguments)
            fuseWindowReads(result.instructions);
        c.window = std::make_unique<WindowCode>(std::move(result));
        // Each exit from the entry decision tree has an empty operand stack.
        // Once lowering succeeds, use the same mapping as ordinary branches.
        if (c.entryBranches) {
            auto resume = [&](int edge) { return edge < 0 ? ~address[~edge] : edge; };
            for (auto &node : c.entryBranches->nodes) {
                node.pc = address[node.pc];
                node.yes = resume(node.yes);
                node.no = resume(node.no);
            }
        }
    }
};
} // namespace
void compileWindow(Code &c, const Program &p) {
    if (c.functionKind == FunctionKind::BaseConstructor ||
        c.functionKind == FunctionKind::DerivedConstructor ||
        c.functionKind == FunctionKind::DefaultDerived || c.newTargetSlot >= 0 || c.generator || c.async)
        return;
    if ((c.escapes && !c.needsArguments) ||
        (c.needsArguments && !c.strict && !c.parameterSlots.empty()) || c.arrow || c.restSlot >= 0 ||
        c.writer || c.reader || c.forwardsMethod() ||
        c.updatesCapture() || c.hasNumericLeaf() || (c.leaf && c.leaf->freshTrees) ||
        c.instructions.empty() || c.instructions.size() > 512)
        return;
    Lower(c, p).run();
}
} // namespace rockjs
