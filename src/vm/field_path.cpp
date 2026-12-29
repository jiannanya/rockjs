#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <cmath>

namespace rockjs {
// All steps are reads. An exotic property, an accessor or an unrecognized method
// exits before invoking script. The normal call can then repeat the same reads.
std::optional<Value> Machine::readFieldPath(const Code &c, Value self, std::span<const Value> args,
                                            unsigned depth) {
    using Op = Code::FieldPath::Op;
    const auto *path = c.reader.get();
    auto length = [&](Value base, int key) {
        if (base.is(Tag::String))
            return Value::number(base.stringCell()->length);
        if (!base.is(Tag::Object))
            return Value::empty();
        auto *object = base.object();
        if (object->flavor == Flavor::Array)
            return Value::number(object->length);
        if (auto *view = payloadIf<ViewObject>(object)) {
            if (!view->tracksLength || !payload<BufferObject>(view->buffer).shared())
                return readTypedField(*object, key, fieldLengthSite);
        }
        return Value::empty();
    };
    Value forwarded;
nextPath:
    auto arg = [&](int i) { return i < 0 ? self : size_t(i) < args.size() ? args[i] : Value{}; };
    Value base = arg(path->base);
    Value value = Value::empty();
    if ((!base.is(Tag::Object) || base.object()->flavor != Flavor::Plain) &&
        program.strings[path->first] == "length")
        value = length(base, path->first);
    if (value.is(Tag::Empty)) {
        if (!base.is(Tag::Object))
            return {};
        auto *first = siteDataField(base.object(), path->first, path->root);
        if (!first)
            return {};
        value = *first;
    }
    for (const auto &step : path->steps) {
        if (step.op == Op::Length) {
            if (auto n = length(value, step.key); !n.is(Tag::Empty)) {
                value = n;
                continue;
            }
        }
        if (!value.is(Tag::Object))
            return {};
        auto *object = value.object();
        if (step.op == Op::Index) {
            auto key = arg(step.argument);
            if (object->flavor != Flavor::Array || !key.is(Tag::Number) ||
                !(key.asNumber() >= 0 && key.asNumber() < object->elements.size()) || std::trunc(key.asNumber()) != key.asNumber())
                return {};
            value = object->elements[size_t(key.asNumber())];
            if (value.is(Tag::Empty))
                return {};
        } else {
            auto *field = siteDataField(object, step.key, step.field);
            if (!field)
                return {};
            if (step.op != Op::Method) {
                value = *field;
                continue;
            }
            if (!field->is(Tag::Object) || field->object()->flavor != Flavor::Function ||
                !usesCurrentRealm(field->object()) || depth >= 8 ||
                frames.size() + depth >= 255)
                return {};
            auto &target = scriptBody(field->object());
            if (!target.reader)
                return {};
            if (&step == &path->steps.back()) {
                // The outer path has no remaining reads. Reuse its frame,
                // including the limit on nested method lookups.
                forwarded = arg(step.argument);
                args = {&forwarded, size_t(step.argument >= 0)};
                self = value;
                path = target.reader.get();
                ++depth;
                goto nextPath;
            }
            Value argument = arg(step.argument);
            auto result =
                readFieldPath(target, value, {&argument, size_t(step.argument >= 0)}, depth + 1);
            if (!result)
                return {};
            value = *result;
        }
    }
    return value;
}
// A miss can restart the original call. Resolve both paths without
// invoking script, then commit a single write to an existing data property.
std::optional<Value> Machine::runFieldStore(const LeafCode &code, Value self, std::span<const Value> args) {
    auto *ip = code.instructions.data();
    auto read = [&]() -> Value {
        const auto &root = *ip++;
        Value value = root.b < 0 ? self : size_t(root.b) < args.size() ? args[root.b] : Value{};
        if (root.op != Op::Load) {
            auto *entry = value.is(Tag::Object) ? ordinaryDataField(value.object(), root.a) : nullptr;
            if (!entry)
                return Value::empty();
            if (root.op == Op::LocalGetMethod) {
                ++ip; // Verified zero-argument call.
                if (!entry->is(Tag::Object) || entry->object()->flavor != Flavor::Function ||
                    !usesCurrentRealm(entry->object()))
                    return Value::empty();
                const auto &callee = scriptBody(entry->object());
                if (callee.reader)
                    value = readFieldPath(callee, value, {}, 1).value_or(Value::empty());
                else if (callee.leaf && callee.leaf->choice)
                    value = readFieldChoice(*callee.leaf->choice, value, {}).value_or(Value::empty());
                else
                    return Value::empty();
            } else
                value = *entry;
        }
        while (ip->op == Op::GetNamed) {
            const auto *field = value.is(Tag::Object) ? ordinaryDataField(value.object(), ip->a) : nullptr;
            if (!field)
                return Value::empty();
            value = *field;
            ++ip;
        }
        return value;
    };
    Value base = read();
    if (!base.is(Tag::Object))
        return {};
    Value value = read();
    if (value.is(Tag::Empty))
        return {};
    auto *slot = writableDataField(base.object(), ip->a);
    if (!slot)
        return {};
    *slot = value;
    return ip->op == Op::SetNamed ? value : Value{};
}
std::optional<Value> Machine::readFieldChoice(const FieldChoice &plan, Value self,
                                              std::span<const Value> args) {
    auto field = [&](Value base, int key, const FieldSite &site) {
        auto *slot = base.is(Tag::Object) ? siteDataField(base.object(), key, site) : nullptr;
        return slot ? *slot : Value::empty();
    };
    auto localField = [&](Instruction ins, const FieldSite &site) {
        auto base = ins.b < 0 ? self : size_t(ins.b) < args.size() ? args[ins.b] : Value{};
        return field(base, ins.a, site);
    };
    Value left = localField(plan.condition, plan.conditionSite);
    if (left.is(Tag::Empty))
        return {};
    bool take;
    if (plan.comparison == Operator::Void) {
        take = truth(left);
    } else {
        Value right;
        if (plan.right.op == Op::Global) {
            auto *p = hasDynamicGlobals ? nullptr : cachedGlobal(plan.right.a);
            if (!p || p->isAccessor())
                return {};
            right = p->data();
        } else if (plan.right.op == Op::Number)
            right = Value::number(program.numbers[plan.right.a], heap);
        else
            right = localField(plan.right, plan.rightSite);
        if (plan.rightKey >= 0)
            right = field(right, plan.rightKey, plan.nestedSite);
        if (right.is(Tag::Empty))
            return {};
        auto op = plan.comparison;
        const bool strict = op == Operator::StrictEq || op == Operator::StrictNe;
        if (!strict && left.tag() != right.tag() && !(left.nullish() && right.nullish()))
            return {};
        bool same;
        if (left.is(Tag::Object) && right.is(Tag::Object))
            same = left.object() == right.object();
        else if (left.is(Tag::Number) && right.is(Tag::Number))
            same = left.asNumber() == right.asNumber();
        else
            same = left.tag() == right.tag() ? equal(left, right) : !strict && left.nullish() && right.nullish();
        take = same != (op == Operator::Ne || op == Operator::StrictNe);
    }
    auto value = localField(plan.arms[take], plan.armSites[take]);
    return value.is(Tag::Empty) ? std::nullopt : std::optional(value);
}
} // namespace rockjs
