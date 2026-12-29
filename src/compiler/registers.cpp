#include "compiler/bytecode.hpp"
#include <optional>

namespace rockjs {
namespace {
using K = SourceKind;
using R = RegisterOp;
using Result = ResultKind;
std::optional<Operand> source(Instruction ins) {
    switch (ins.op) {
    case Op::LocalGetNamed:
        return Operand{K::Field, ins.a, ins.b};
    case Op::Global:
        return Operand{K::Global, ins.a};
    case Op::Load:
        return Operand{K::Local, ins.b, ins.a};
    case Op::Number:
        return Operand{K::Number, ins.a};
    case Op::String:
        return Operand{K::String, ins.a};
    case Op::Undefined:
        return Operand{};
    case Op::Null:
        return Operand{K::Null};
    case Op::Boolean:
        return Operand{K::Boolean, ins.a};
    default:
        return {};
    }
}

class Lowering {
    const Program &program;
    Code &code;
    std::vector<bool> entry;
    std::optional<RegisterInstruction> match(int start, int &position) const {
        auto &ins = code.instructions;
        position = ins[start].line;
        int pc = start;
        auto available = [&] {
            return pc < int(ins.size()) && (pc == start || !entry[pc]) &&
                   program.sameSourceLine(ins[pc].line, ins[start].line);
        };
        // Keep both source evaluations in order when a field chain feeds a store or branch.
        auto following = [&](int offset) {
            int index = start + offset;
            return index < int(ins.size()) && !entry[index] &&
                   program.sameSourceLine(ins[index].line, ins[start].line);
        };
        if (ins[start].op == Op::Load && !ins[start].a && following(1) && following(2) &&
            following(3) && ins[start + 1].op == Op::LocalGetNamed &&
            ins[start + 2].op == Op::GetNamed) {
            RegisterInstruction out;
            out.original = ins[start];
            auto left = *source(ins[start]);
            auto right = *source(ins[start + 1]);
            if (!RegisterOperand::fits(right))
                return {};
            out.inputs[0] = RegisterOperand(left);
            out.inputs[1] = RegisterOperand(right);
            out.inputs[2] = {K::Field, ins[start + 2].a};
            auto last = ins[start + 3];
            out.argument = last.a;
            if (last.op == Op::SetNamedDrop) {
                out.op = R::CopyField;
                out.result = Result::Discard;
                out.next = start + 4;
                return out;
            }
            if (last.op == Op::Binary && Operator(last.a) >= Operator::Lt &&
                Operator(last.a) <= Operator::Ge && following(4)) {
                auto branch = ins[start + 4];
                if (branch.op == Op::True || branch.op == Op::False) {
                    out.op = R::Binary;
                    out.result = branch.op == Op::True ? Result::IfTrue : Result::IfFalse;
                    out.resultIndex = branch.a;
                    out.next = start + 5;
                    return out;
                }
            }
        }
        Operand loads[RegisterInstruction::maxInputs];
        int count = 0, keyAt = -1;
        while (available() && count < RegisterInstruction::maxInputs) {
            if (auto operand = source(ins[pc])) {
                loads[count++] = *operand;
            } else if (ins[pc].op == Op::Key && keyAt < 0) {
                keyAt = count;
            } else
                break;
            ++pc;
        }
        RegisterInstruction out;
        out.original = ins[start];
        int arity = 0;
        bool yieldsValue = true;
        if (available()) {
            auto op = ins[pc++];
            out.argument = op.a;
            switch (op.op) {
            case Op::BinaryLocal:
            case Op::BinaryConstant:
                if (count == RegisterInstruction::maxInputs)
                    return {};
                loads[count++] = {op.op == Op::BinaryLocal ? K::Local : K::Number, op.b};
                [[fallthrough]];
            case Op::Binary:
                if (Operator(op.a) > Operator::Ge && Operator(op.a) != Operator::Instance)
                    return {};
                out.op = R::Binary;
                arity = 2;
                break;
            case Op::Add:
            case Op::Subtract:
            case Op::Multiply:
            case Op::Divide:
                out.op = R::Binary;
                arity = 2;
                out.argument = int(Operator::Plus) + int(op.op) - int(Op::Add);
                break;
            case Op::LocalGetMethod:
            case Op::LocalGetNamed:
                if (count)
                    return {};
                loads[count++] = {K::Local, op.b};
                [[fallthrough]];
            case Op::GetMethodNamed:
            case Op::GetNamed:
                out.op = op.op == Op::LocalGetMethod || op.op == Op::GetMethodNamed ? R::GetMethod
                                                                                    : R::GetNamed;
                arity = 1;
                break;
            case Op::IndexLocals:
                if (count)
                    return {};
                loads[count++] = {K::Local, op.a};
                loads[count++] = {K::Local, op.b};
                [[fallthrough]];
            case Op::Get:
                out.op = R::GetIndex;
                arity = 2;
                break;
            case Op::UpdateNamedDrop:
                out.op = (op.b & 1) ? R::DecrementField : R::IncrementField;
                arity = 1;
                yieldsValue = false;
                break;
            case Op::SetNamedDrop:
                out.op = R::SetNamed;
                arity = 2;
                yieldsValue = false;
                break;
            case Op::SetDrop:
                out.op = R::SetIndex;
                arity = 3;
                yieldsValue = false;
                break;
            case Op::Call:
            case Op::CallDrop:
            case Op::TailCall:
                if (op.op == Op::TailCall)
                    out.result = Result::Tail;
                arity = op.a + 2;
                if (arity > RegisterInstruction::maxInputs)
                    return {};
                out.argc = op.a;
                out.op = R::Call;
                position = op.line;
                yieldsValue = op.op != Op::CallDrop;
                break;
            default:
                --pc;
                arity = 1;
                break;
            }
        } else
            return {};
        if (count > arity)
            return {};
        out.consumed = arity - count;
        // Key may execute JS. Only the numeric-index handlers can absorb it:
        // their guards bail out before any observable effect.
        if (keyAt >= 0 &&
            !((out.op == R::GetIndex || out.op == R::SetIndex) && out.consumed + keyAt == 2))
            return {};
        for (int i = 0; i < arity; ++i) {
            if (i < out.consumed) {
                out.inputs[i] = {K::Stack, out.consumed - i};
            } else {
                const auto operand = loads[i - out.consumed];
                if (!RegisterOperand::fits(operand))
                    return {};
                out.inputs[i] = RegisterOperand(operand);
            }
        }
        if (out.op == R::GetMethod) {
            int end = pc, nargs = 0;
            while (end < int(ins.size()) && !entry[end] &&
                   program.sameSourceLine(ins[end].line, ins[start].line) &&
                   nargs + 2 < RegisterInstruction::maxInputs) {
                auto arg = source(ins[end]);
                if (!arg || !RegisterOperand::fits(*arg))
                    break;
                out.inputs[1 + nargs++] = RegisterOperand(*arg);
                ++end;
            }
            if (end < int(ins.size()) && !entry[end] &&
                program.sameSourceLine(ins[end].line, ins[start].line) &&
                (ins[end].op == Op::Call || ins[end].op == Op::CallDrop ||
                 ins[end].op == Op::TailCall) &&
                ins[end].a == nargs) {
                out.argc = nargs;
                out.op = R::MethodCall;
                position = ins[end].line;
                if (ins[end].op == Op::TailCall)
                    out.result = Result::Tail;
                yieldsValue = ins[end].op != Op::CallDrop;
                pc = end + 1;
            }
        }
        if (out.result != Result::Tail && yieldsValue &&
            (out.op == R::Call || out.op == R::MethodCall) && available() && ins[pc].op == Op::Return &&
            !ins[pc].a) {
            out.result = Result::Return;
            ++pc;
        } else if (!yieldsValue)
            out.result = Result::Discard;
        else if (out.op != R::GetMethod && out.result != Result::Tail && available()) {
            auto sink = ins[pc];
            switch (sink.op) {
            case Op::StoreDrop:
            case Op::InitDrop: {
                Operand destination{K::Local, sink.b, sink.a};
                if (!RegisterOperand::fits(destination))
                    break;
                out.result = sink.op == Op::StoreDrop ? Result::Store : Result::Init;
                out.resultIndex = destination.slot;
                out.destinationDepth = uint16_t(destination.depth);
                ++pc;
                break;
            }
            case Op::False:
            case Op::True:
                out.result = sink.op == Op::True ? Result::IfTrue : Result::IfFalse;
                out.resultIndex = sink.a;
                ++pc;
                break;
            default:
                break;
            }
        }
        if (pc - start < 2)
            return {};
        out.next = pc;
        return out;
    }

  public:
    Lowering(const Program &program, Code &code)
        : program(program), code(code), entry(code.instructions.size() + 1) {
        for (auto ins : code.instructions)
            if (hasBranchTarget(ins.op))
                entry[ins.a] = true;
    }
    void run() {
        struct Fusion {
            RegisterInstruction operation;
            int pc, path, position;
        };
        std::pmr::vector<Fusion> fusions(transientMemory());
        // In a large body short fusions can cost more decoded instruction storage
        // than the dispatches they remove. Keep those operations in the base stream.
        int minimumSpan = code.instructions.size() >= 512 ? 4 : 2;
        for (int pc = 0; pc < int(code.instructions.size());) {
            int position;
            if (auto op = match(pc, position); op && op->next - pc >= minimumSpan) {
                auto path = RegisterPath::General;
                auto left = op->inputs[0];
                if (op->op == R::Binary &&
                    (op->result == Result::IfTrue || op->result == Result::IfFalse) && !op->consumed &&
                    op->inputs[1].kind == K::Null &&
                    (left.kind == K::Field || (left.kind == K::Local && !left.depth)) &&
                    Operator(op->argument) >= Operator::Eq &&
                    Operator(op->argument) <= Operator::StrictNe)
                    path = RegisterPath::NullTest;
                auto right = op->inputs[1];
                if (op->op == R::SetNamed && !op->consumed && op->result == Result::Discard &&
                    left.kind == K::Local && !left.depth &&
                    ((right.kind == K::Local && !right.depth) || right.kind == K::Field))
                    path = RegisterPath::WriteField;
                bool branch = op->result == Result::IfTrue || op->result == Result::IfFalse;
                if (branch && op->op == R::Binary && !op->consumed && left.kind == K::Local &&
                    !left.depth && op->inputs[1].kind == K::Field &&
                    Operator(op->argument) >= Operator::Lt && Operator(op->argument) <= Operator::Ge)
                    path = RegisterPath::NumericFieldTest;
                if (branch && op->op == R::Move && left.kind == K::Field && !op->consumed)
                    path = RegisterPath::TruthTest;
                if (branch && op->op == R::Binary && Operator(op->argument) == Operator::Instance &&
                    !op->consumed && left.kind == K::Local && !left.depth &&
                    op->inputs[1].kind == K::Global)
                    path = RegisterPath::InstanceTest;
                if (op->op == R::Move && left.kind == K::Field && !op->consumed &&
                    (op->result == Result::Store || op->result == Result::Init) &&
                    !op->destinationDepth)
                    path = RegisterPath::FieldStore;
                fusions.push_back({*op, pc, int(path), position});
                pc = op->next;
            } else
                ++pc;
        }
        if (fusions.empty())
            return;
        auto compact = std::make_unique_for_overwrite<RegisterInstruction[]>(fusions.size());
        for (size_t i = 0; i < fusions.size(); ++i) {
            const auto &fusion = fusions[i];
            compact[i] = fusion.operation;
            code.instructions[fusion.pc] = {Op::Register, int(i), fusion.path, fusion.position};
        }
        code.registers = std::move(compact);
    }
};
} // namespace
void prepareRegisters(const Program &program, Code &code) {
    // For large initializers a single linear pass seldom recovers the cost of a
    // second instruction representation. Build it after a few calls or loop trips.
    if (code.instructions.size() >= 1024) {
        code.registerWarmup = 8;
        return;
    }
    // Start looping scripts in the register backend. A function or linear
    // script can run once without a second representation. Promote on its
    // first back edge or second invocation, whichever comes first.
    if (code.script)
        for (size_t pc = 0; pc < code.instructions.size(); ++pc) {
            const auto &instruction = code.instructions[pc];
            if (instruction.a <= int(pc) && hasBranchTarget(instruction.op)) {
                lowerRegisters(program, code);
                return;
            }
        }
    code.registerWarmup = 2;
}
void lowerRegisters(const Program &program, Code &code) {
    if (!code.registers)
        Lowering(program, code).run();
}
} // namespace rockjs
