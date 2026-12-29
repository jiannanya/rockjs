#include "compiler/bytecode.hpp"

namespace rockjs {
int Code::fusedReadPosition(int instruction, unsigned operand, int fallback) const {
    if (!fusedReadPositions)
        return fallback;
    const auto &positions = *fusedReadPositions;
    auto found = std::lower_bound(positions.begin(), positions.end(), instruction,
                                  [](const FusedReadPositions &entry, int pc) { return entry.instruction < pc; });
    if (found == positions.end() || found->instruction != instruction || !found->operands[operand])
        return fallback;
    return found->operands[operand];
}
bool hasBranchTarget(Op op) {
    switch (op) {
    case Op::Jump:
    case Op::False:
    case Op::True:
    case Op::NotNull:
    case Op::OptionalGuard:
    case Op::JumpOut:
    case Op::Defined:
    case Op::CloseIterator:
    case Op::IteratorResult:
    case Op::Next:
    case Op::Finally:
    case Op::DisposeNext:
    case Op::Handler:
    case Op::Pattern:
    case Op::InitializeFields:
    case Op::CollectionLoop:
    case Op::IndexedLoop:
    case Op::IndexedPresence:
    case Op::OrderedScan:
    case Op::NumericLoop:
    case Op::RangeSum:
    case Op::GeneratorSum:
    case Op::EnumerableSum:
    case Op::CountLoop:
    case Op::StringRepeatLoop:
    case Op::CompareLocalsFalse:
        return true;
    default:
        return false;
    }
}
// Fuse only within one basic block and one source line. All jumps and exception
// handlers keep their original entry points and diagnostic locations.
void fuseInstructions(const Program &program, Code &code, std::pmr::vector<Instruction> &ins) {
    auto *memory = ins.get_allocator().resource();
    std::pmr::vector<int> addresses(memory);
    std::pmr::vector<Code::LocalTest> localTests(memory);
    for (auto i : ins) {
        if (!hasBranchTarget(i.op))
            continue;
        if (addresses.empty())
            addresses.resize(ins.size() + 1, -1);
        addresses[i.a] = 0;
    }
    const bool hasBranches = !addresses.empty();
    size_t written = 0;
    for (size_t p = 0; p < ins.size();) {
        auto first = ins[p];
        if (hasBranches && addresses[p] >= 0)
            addresses[p] = int(written);
        auto within = [&](size_t n) {
            return p + n < ins.size() && (!hasBranches || addresses[p + n] < 0) &&
                   program.sameSourceLine(ins[p + n].line, first.line);
        };
        auto saveReads = [&](int operation, int left, int right = 0) {
            left = left < 0 && left != operation ? left : 0;
            right = right < 0 && right != operation ? right : 0;
            if (!left && !right)
                return;
            if (!code.fusedReadPositions)
                code.fusedReadPositions = std::make_unique<std::vector<Code::FusedReadPositions>>();
            code.fusedReadPositions->push_back({int(written), {left, right}});
        };
        size_t used = 1;
        if (within(1)) {
            auto second = ins[p + 1];
            if (first.op == Op::Boolean && (second.op == Op::True || second.op == Op::False)) {
                if (bool(first.a) != (second.op == Op::True)) {
                    p += 2;
                    continue;
                }
                first = {Op::Jump, second.a, 0, first.line};
                used = 2;
            }
            if (first.op == Op::Load && first.a == 0 &&
                (second.op == Op::Number || (second.op == Op::Load && second.a == 0)) && within(2) &&
                within(3) && ins[p + 2].op == Op::Binary && ins[p + 3].op == Op::False) {
                auto op = Operator(ins[p + 2].a);
                if (op == Operator::Lt || op == Operator::Le || op == Operator::Gt ||
                    op == Operator::Ge) {
                    int id = int(localTests.size());
                    localTests.push_back({first.b, second.op == Op::Load ? second.b : second.a,
                                          second.op == Op::Number, op});
                    const auto operation = ins[p + 2].line;
                    saveReads(operation, first.line, second.op == Op::Load ? second.line : 0);
                    first = {Op::CompareLocalsFalse, ins[p + 3].a, id, operation};
                    used = 4;
                }
            }
            if (used == 1 && first.op == Op::Unary && Operator(first.a) == Operator::Not &&
                (second.op == Op::False || second.op == Op::True)) {
                first = {second.op == Op::False ? Op::True : Op::False, second.a, 0, first.line};
                used = 2;
            }
            if (used == 1 && first.op == Op::Load && first.a == 0 &&
                (second.op == Op::GetNamed || second.op == Op::GetMethodNamed)) {
                saveReads(second.line, first.line);
                first = {second.op == Op::GetNamed ? Op::LocalGetNamed : Op::LocalGetMethod, second.a,
                         first.b, second.line};
                used = 2;
            }
            if (used == 1 && first.op == Op::Load && first.a == 0 && second.op == Op::Load &&
                second.a == 0 && within(2) && within(3) && ins[p + 2].op == Op::Key &&
                ins[p + 3].op == Op::Get) {
                const auto operation = ins[p + 3].line;
                saveReads(operation, first.line, second.line);
                first = {Op::IndexLocals, first.b, second.b, operation};
                used = 4;
            }
            if (used == 1 && second.op == Op::Binary &&
                ((first.op == Op::Load && first.a == 0) || first.op == Op::Number)) {
                bool local = first.op == Op::Load;
                if (local)
                    saveReads(second.line, first.line);
                first = {local ? Op::BinaryLocal : Op::BinaryConstant, second.a,
                         local ? first.b : first.a, second.line};
                used = 2;
            } else if (used == 1 && second.op == Op::Pop) {
                switch (first.op) {
                case Op::Call:
                    first.op = Op::CallDrop;
                    used = 2;
                    break;
                case Op::Set:
                    first.op = Op::SetDrop;
                    used = 2;
                    break;
                case Op::SetNamed:
                    first.op = Op::SetNamedDrop;
                    used = 2;
                    break;
                case Op::DeleteNamed:
                    first.op = Op::DeleteNamedDrop;
                    used = 2;
                    break;
                case Op::Delete:
                    first.op = Op::DeleteDrop;
                    used = 2;
                    break;
                case Op::Store:
                    first.op = Op::StoreDrop;
                    used = 2;
                    break;
                case Op::Init:
                    first.op = Op::InitDrop;
                    used = 2;
                    break;
                case Op::UpdateLocal:
                    first.op = Op::UpdateLocalDrop;
                    used = 2;
                    break;
                case Op::UpdateNamed:
                    first.op = Op::UpdateNamedDrop;
                    used = 2;
                    break;
                case Op::PutGlobal:
                    first.op = Op::PutGlobalDrop;
                    used = 2;
                    break;
                default:
                    break;
                }
            }
        }
        if (first.op == Op::Binary) {
            switch (Operator(first.a)) {
            case Operator::Plus:
                first.op = Op::Add;
                break;
            case Operator::Minus:
                first.op = Op::Subtract;
                break;
            case Operator::Times:
                first.op = Op::Multiply;
                break;
            case Operator::Divide:
                first.op = Op::Divide;
                break;
            default:
                break;
            }
        }
        ins[written++] = first;
        p += used;
    }
    if (hasBranches)
        addresses[ins.size()] = int(written);
    ins.resize(written);
    if (hasBranches)
        for (auto &i : ins)
            if (hasBranchTarget(i.op))
                i.a = addresses[i.a];
    if (!localTests.empty()) {
        auto compact = std::make_unique_for_overwrite<Code::LocalTest[]>(localTests.size());
        std::copy(localTests.begin(), localTests.end(), compact.get());
        code.localTests = std::move(compact);
    }
}
} // namespace rockjs
