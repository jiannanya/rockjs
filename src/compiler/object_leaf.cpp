#include "compiler/bytecode.hpp"
#include <algorithm>
#include <optional>

namespace rockjs {
namespace {
std::optional<Operand> input(Instruction ins, const Code &c) {
    switch (ins.op) {
    case Op::Number:
        return Operand{SourceKind::Number, ins.a};
    case Op::String:
        return Operand{SourceKind::String, ins.a};
    case Op::Boolean:
        return Operand{SourceKind::Boolean, ins.a};
    case Op::Null:
        return Operand{SourceKind::Null};
    case Op::Undefined:
        return Operand{};
    case Op::Load: {
        if (ins.a)
            return {};
        if (ins.b == c.thisSlot)
            return Operand{SourceKind::Local, -1};
        auto p = std::find(c.parameterSlots.rbegin(), c.parameterSlots.rend(), ins.b);
        if (p != c.parameterSlots.rend())
            return Operand{SourceKind::Local, int(c.parameterSlots.rend() - p) - 1};
        return {};
    }
    default:
        return {};
    }
}
bool compileFieldPath(Code &c, const Program &program, std::span<const Instruction> ops, size_t pc) {
    using Path = Code::FieldPath;
    if (pc + 2 >= ops.size() || ops[pc].op != Op::Load || ops[pc + 1].op != Op::GetNamed)
        return false;
    auto root = input(ops[pc], c);
    if (!root)
        return false;
    Path path;
    path.base = root->slot;
    path.first = ops[pc + 1].a;
    pc += 2;
    auto parameter = [&] {
        if (pc >= ops.size() || ops[pc].op != Op::Load)
            return -1;
        auto arg = input(ops[pc++], c);
        return arg ? arg->slot : -1;
    };
    while (pc < ops.size()) {
        const auto ins = ops[pc++];
        if (ins.op == Op::Return && !ins.a) {
            c.reader = std::make_unique<Path>(std::move(path));
            return true;
        }
        if (path.steps.size() >= 16)
            return false;
        if (ins.op == Op::GetNamed) {
            auto op = program.strings[ins.a] == "length" ? Path::Op::Length : Path::Op::Named;
            path.steps.push_back({op, ins.a, -1});
        } else if (ins.op == Op::Load && pc + 1 < ops.size() && ops[pc].op == Op::Key &&
                   ops[pc + 1].op == Op::Get) {
            auto key = input(ins, c);
            if (!key || key->slot < 0)
                return false;
            path.steps.push_back({Path::Op::Index, -1, key->slot});
            pc += 2;
        } else if (ins.op == Op::GetMethodNamed && pc < ops.size()) {
            int arg = -1;
            if (ops[pc].op == Op::Load && (arg = parameter()) < 0)
                return false;
            if (pc >= ops.size())
                return false;
            auto call = ops[pc++];
            if ((call.op != Op::Call && call.op != Op::TailCall) || call.a != int(arg >= 0))
                return false;
            path.steps.push_back({Path::Op::Method, ins.a, arg});
            if (call.op == Op::TailCall) {
                c.reader = std::make_unique<Path>(std::move(path));
                return true;
            }
        } else
            return false;
    }
    return false;
}
} // namespace
void compileObjectLeaf(Code &c, Program &program, std::span<const Instruction> ops) {
    size_t pc = 0;
    while (pc + 1 < ops.size() && ops[pc].op == Op::String && ops[pc + 1].op == Op::Pop)
        pc += 2;
    if (c.nameLayout >= 0 && !c.parameterDefaults && !c.needsArguments && c.restSlot < 0 && pc + 1 < ops.size() &&
        ops[pc].op == Op::Load && ops[pc].a == 1 && ops[pc].b == program.layouts[c.nameLayout].functionName &&
        ops[pc + 1].op == Op::Return && !ops[pc + 1].a) {
        c.returnsSelf = true;
        return;
    }
    auto loadSlot = [&](size_t i, int slot) {
        return ops[i].op == Op::Load && ops[i].a == 0 && ops[i].b == slot;
    };
    // Forward an unmodified arguments list only when no other bytecode can observe it.
    if (pc + 9 == ops.size() && loadSlot(pc, c.thisSlot) && ops[pc + 1].op == Op::GetNamed &&
        ops[pc + 2].op == Op::GetMethodNamed && program.strings[ops[pc + 2].a] == "apply" &&
        loadSlot(pc + 3, c.thisSlot) && loadSlot(pc + 4, c.argumentsSlot) &&
        ops[pc + 5].op == Op::Call && ops[pc + 5].a == 2 &&
        (ops[pc + 6].op == Op::Pop || (ops[pc + 6].op == Op::Return && !ops[pc + 6].a)) &&
        ops[pc + 7].op == Op::Undefined && ops[pc + 8].op == Op::Return) {
        auto &plan = c.ensureCallPlan();
        plan.forwardedMethod = ops[pc + 1].a;
        plan.applyKey = ops[pc + 2].a;
        c.returnsForwardedResult = ops[pc + 6].op == Op::Return;
        return;
    }
    if (compileFieldPath(c, program, ops, pc))
        return;
    auto literal = [&](Instruction ins) -> std::optional<Operand> {
        return ins.op == Op::Load ? std::nullopt : input(ins, c);
    };
    std::vector<std::pair<int, Operand>> defaults;
    while (pc + 5 < ops.size() && ops[pc].op == Op::Load && !ops[pc].a && ops[pc + 1].op == Op::Unary &&
           ops[pc + 1].a == int(Operator::Not) && ops[pc + 2].op == Op::False &&
           ops[pc + 2].a == int(pc + 6) && ops[pc + 4].op == Op::Store && !ops[pc + 4].a &&
           ops[pc + 4].b == ops[pc].b && ops[pc + 5].op == Op::Pop) {
        auto param = input(ops[pc], c), fallback = literal(ops[pc + 3]);
        if (!param || param->slot < 0 || !fallback ||
            std::any_of(
                defaults.begin(), defaults.end(), [&](auto &d) { return d.first == param->slot; }))
            return;
        defaults.emplace_back(param->slot, *fallback);
        pc += 6;
    }
    std::vector<int> keys;
    std::vector<Code::FieldWriter::Input> inputs;
    while (pc + 3 < ops.size() && loadSlot(pc, c.thisSlot)) {
        auto value = input(ops[++pc], c);
        if (!value)
            return;
        std::optional<Operand> fallback;
        for (auto &[slot, initial] : defaults)
            if (value->kind == SourceKind::Local && slot == value->slot)
                fallback = initial;
        if (pc + 4 < ops.size() && ops[pc + 1].op == Op::False && ops[pc + 1].a == int(pc + 4) &&
            value->kind == SourceKind::Local && loadSlot(pc + 2, ops[pc].b) &&
            ops[pc + 3].op == Op::Jump && ops[pc + 3].a == int(pc + 5)) {
            if (fallback || !(fallback = literal(ops[pc + 4])))
                return;
            pc += 4;
        }
        if (pc + 2 >= ops.size() || ops[pc + 1].op != Op::SetNamed || ops[pc + 2].op != Op::Pop)
            return;
        int key = ops[pc + 1].a;
        if (keys.size() == 16 || std::find(keys.begin(), keys.end(), key) != keys.end())
            return;
        keys.push_back(key);
        inputs.push_back({*value, fallback});
        pc += 3;
    }
    if (!keys.empty() && pc + 2 == ops.size() && ops[pc].op == Op::Undefined &&
        ops[pc + 1].op == Op::Return && !ops[pc + 1].a) {
        bool consecutive = true;
        for (size_t i = 0; i < inputs.size(); ++i) {
            auto &src = inputs[i];
            if (src.ifFalsy || src.value.kind != SourceKind::Local || src.value.slot != int(i)) {
                consecutive = false;
                break;
            }
        }
        auto writer = std::make_unique<Code::FieldWriter>(int(program.objectLiterals.size()), consecutive,
                                                           std::move(inputs));
        program.objectLiterals.push_back(std::move(keys));
        c.writer = std::move(writer);
    }
}
} // namespace rockjs
