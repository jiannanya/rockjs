#include "compiler/window_bindings.hpp"
#include <algorithm>

namespace rockjs {
namespace {
struct Scope {
    int parent, layout;
    unsigned base, end;
};

struct State {
    int scope = -1;
    uint64_t initialized = 0;
};

constexpr uint64_t prefix(unsigned count) {
    return (uint64_t{1} << count) - 1;
}
} // namespace

bool WindowBindings::prepare(const Code &code, const Program &program) {
    if (code.escapes || code.needsArguments || code.parameterDefaults)
        return false;
    constexpr unsigned maximum = WindowCode::limit - 4;
    static_assert(maximum < 64);
    locals = unsigned(program.layouts[code.layout].bindingCount());
    if (locals > maximum)
        return false;
    instructions.assign(code.instructions.begin(), code.instructions.end());
    // Scope zero is the function. A reachable Enter at pc owns scope pc+1.
    std::vector<Scope> scopes(instructions.size() + 1);
    scopes[0] = {-1, code.layout, 0, locals};
    std::vector<State> states(instructions.size());
    states[0] = {0, prefix(locals)};
    for (int slot : code.lexicalSlots)
        states[0].initialized &= ~(uint64_t{1} << slot);
    std::vector<int> work{0};
    while (!work.empty()) {
        const int pc = work.back();
        work.pop_back();
        auto state = states[pc];
        const auto &scope = scopes[state.scope];
        // An incoming path may remove an initialization fact. Always restart
        // from the original operands when rechecking that instruction.
        auto &i = instructions[pc];
        i = code.instructions[pc];
        auto address = [&](int &depth, int &slot, bool write, bool init = false) {
            int index = state.scope;
            while (depth && index) {
                index = scopes[index].parent;
                --depth;
            }
            if (depth)
                return !write; // Captured reads still check the outer environment at run time.
            const auto &target = scopes[index];
            if (unsigned(slot) >= target.end - target.base ||
                (write && !init && program.layouts[target.layout].isConstant(slot)))
                return false;
            slot += int(target.base);
            const auto mask = uint64_t{1} << slot;
            if (init)
                state.initialized |= mask;
            return (state.initialized & mask) != 0;
        };
        auto read = [&](int &slot) {
            int depth = 0;
            return address(depth, slot, false);
        };
        switch (i.op) {
        case Op::Enter: {
            const auto &layout = program.layouts[i.a];
            if (ScopeEntry(i.b) == ScopeEntry::Variable || layout.kind != Layout::Kind::Ordinary ||
                layout.evalBindings || layout.bindingCount() > maximum - scope.end)
                return false;
            const unsigned end = scope.end + unsigned(layout.bindingCount());
            scopes[pc + 1] = {state.scope, i.a, scope.end, end};
            locals = std::max(locals, end);
            state.scope = pc + 1;
            state.initialized &= prefix(scope.end);
            i = {Op::StackClear, 0, 0, i.line};
            break;
        }
        case Op::Leave:
            if (!state.scope)
                return false;
            i = {Op::StackClear, int(scope.base), int(scope.end - scope.base), i.line};
            state.scope = scope.parent;
            state.initialized &= prefix(scope.base);
            break;
        case Op::CloneScope:
            if (!state.scope)
                return false;
            i = {Op::StackClear, 0, 0, i.line};
            break;
        case Op::Load:
        case Op::Init:
        case Op::InitDrop:
        case Op::Store:
        case Op::StoreDrop:
            if (!address(i.a, i.b, i.op != Op::Load, i.op == Op::Init || i.op == Op::InitDrop))
                return false;
            break;
        case Op::UpdateLocal:
        case Op::UpdateLocalDrop: {
            int slot = i.b / 4;
            if (!address(i.a, slot, true))
                return false;
            i.b = 4 * slot + (i.b & 3);
            break;
        }
        case Op::IndexLocals:
            if (!read(i.a))
                return false;
            [[fallthrough]];
        case Op::LocalGetNamed:
        case Op::LocalGetMethod:
        case Op::BinaryLocal:
            if (!read(i.b))
                return false;
            break;
        case Op::CompareLocalsFalse: {
            auto test = code.localTests[i.b];
            if (!read(test.left) || (!test.constant && !read(test.right)))
                return false;
            // This instruction has no property cache. Keep its table index
            // unchanged and address the original pair relative to the block.
            i.site = uint16_t(scope.base);
            break;
        }
        default:
            break;
        }
        // The operand-depth pass has already validated both successors.
        auto edge = [&](int to) {
            auto &previous = states[to];
            if (previous.scope < 0) {
                previous = state;
                work.push_back(to);
            } else {
                if (previous.scope != state.scope)
                    return false;
                const auto common = previous.initialized & state.initialized;
                if (previous.initialized != common) {
                    previous.initialized = common;
                    work.push_back(to);
                }
            }
            return true;
        };
        if (windowBranch(i.op) && !edge(i.a))
            return false;
        if (i.op != Op::Jump && i.op != Op::Return && i.op != Op::TailCall && !edge(pc + 1))
            return false;
    }
    return true;
}
} // namespace rockjs
