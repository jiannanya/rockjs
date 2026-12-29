#include "vm/machine.hpp"

namespace rockjs {
// Every node starts at a bytecode boundary with an empty operand stack and an
// unchanged environment. An empty result resumes normal execution at that boundary.
Value Machine::runEntryBranches(const EntryBranches &plan, Value self, std::span<const Value> args, int &pc) {
    auto arg = [&](int i) { return i < 0 ? self : size_t(i) < args.size() ? args[i] : Value{}; };
    auto read = [&](Operand src, const FieldSite &site) -> Value {
        switch (src.kind) {
        case SourceKind::Local:
            return arg(src.slot);
        case SourceKind::Field: {
            auto base = arg(src.depth);
            auto *slot = base.is(Tag::Object) ? siteDataField(base.object(), src.slot, site) : nullptr;
            return slot ? *slot : Value::empty();
        }
        case SourceKind::Global: {
            auto *p = hasDynamicGlobals ? nullptr : cachedGlobal(src.slot);
            return p && !p->isAccessor() ? p->data() : Value::empty();
        }
        case SourceKind::Number:
            return Value::number(program.numbers[src.slot], heap);
        case SourceKind::Boolean:
            return Value::boolean(src.slot);
        case SourceKind::Null:
            return Value::null();
        default:
            return {};
        }
    };
    if (plan.counterKey >= 0) {
        auto *entry = hasDynamicGlobals ? nullptr : cachedGlobal(plan.counterKey);
        if (!entry || entry->isAccessor() || !entry->writable || !entry->data().is(Tag::Number))
            return Value::empty();
        entry->data() = stepNumber(entry->data(), plan.decrement ? -1 : 1);
    }
    int id = 0;
    while (id >= 0) {
        const auto &node = plan.nodes[id];
        pc = node.pc;
        // A common guard is `parameter instanceof Constructor`. Avoid two
        // generic operand dispatches without looking through global getters.
        if (node.test == Operator::Instance && node.left.kind == SourceKind::Local &&
            node.right.kind == SourceKind::Global && !hasDynamicGlobals) {
            const auto *entry = globalCache[node.right.slot];
            if (entry && !entry->isAccessor()) {
                auto match = fastInstance(arg(node.left.slot), entry->data());
                if (!match)
                    return Value::empty();
                id = *match ? node.yes : node.no;
                continue;
            }
        }
        Value a = read(node.left, node.leftSite);
        if (a.is(Tag::Empty))
            return Value::empty();
        if (!node.test)
            return a;
        auto op = *node.test;
        bool result;
        using NullComparison = EntryBranches::NullComparison;
        if (node.nullComparison != NullComparison::None) {
            const bool same = node.nullComparison == NullComparison::Nullish ? equalsNullish(a)
                            : node.nullComparison == NullComparison::Null    ? a.is(Tag::Null)
                                                                             : a.is(Tag::Undefined);
            result = same != (op == Operator::Ne || op == Operator::StrictNe);
        } else {
            Value b = read(node.right, node.rightSite);
            if (b.is(Tag::Empty))
                return Value::empty();
            if (op == Operator::Instance) {
                auto match = fastInstance(a, b);
                if (!match)
                    return Value::empty();
                result = *match;
            } else if (op <= Operator::StrictNe) {
                bool strict = op == Operator::StrictEq || op == Operator::StrictNe;
                if (!strict && a.tag() != b.tag() && !a.nullish() && !b.nullish())
                    return Value::empty();
                const bool same = !strict && (a.nullish() || b.nullish())
                                ? equalsNullish(a.nullish() ? b : a)
                                : equal(a, b);
                result = same != (op == Operator::Ne || op == Operator::StrictNe);
            } else {
                if (!a.plainNumber() || !b.plainNumber())
                    return Value::empty();
                double x = a.asNumber(), y = b.asNumber();
                result = op == Operator::Lt   ? x < y
                         : op == Operator::Le ? x <= y
                         : op == Operator::Gt ? x > y
                                              : x >= y;
            }
        }
        id = result ? node.yes : node.no;
    }
    pc = ~id;
    return Value::empty();
}
} // namespace rockjs
