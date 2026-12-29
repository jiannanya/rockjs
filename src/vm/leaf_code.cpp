#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <bit>
#include <cmath>

namespace rockjs {
namespace {
struct PreviousTree {
    std::array<Value, 4> args;
    Value receiver, result;
    int argc;
    bool matches(Value self, std::span<const Value> actual) const {
        return actual.size() == size_t(argc) && Value::sameRepresentation(receiver, self) &&
               std::equal(actual.begin(), actual.end(), args.begin(), Value::sameRepresentation);
    }
};
} // namespace
std::optional<Value> Machine::copyFreshTree(Value original, Object *function, unsigned &budget) {
    if (!original.is(Tag::Object) || original.object() == function)
        return original;
    if (budget == 0)
        return {};
    --budget;
    auto *source = original.object();
    if (source->dictionary() ||
        (source->flavor != Flavor::Array && (source->flavor != Flavor::Plain || !source->shape())))
        return {};
    auto *copy = make(source->flavor, source->prototype);
    copy->setShape(source->shape());
    copy->indexedFields = source->indexedFields;
    copy->length = source->length;
    if (source->elements.borrowed()) {
        copy->elements.shareLiteral(source->elements.view(), *source->elements.literalOwner());
    } else {
        auto dest = copy->elements.overwrite(heap.allocationBudget(), source->elements.size());
        for (size_t i = 0; i < dest.size(); ++i) {
            Value field = source->elements[i];
            if (field.is(Tag::Object) && field.object() != function) {
                auto child = copyFreshTree(field, function, budget);
                if (!child)
                    return {};
                field = *child;
            }
            dest[i] = field;
        }
    }
    return obj(copy);
}
std::optional<Value> Machine::runFieldProducts(const LeafCode &code, Value self, std::span<const Value> args) {
    if (heap.due() || program.quickJSCompatibility)
        return {};
    const auto *ip = code.instructions.data();
    auto operand = [&](int index) -> Object * {
        auto v = index < 0 ? self : size_t(index) < args.size() ? args[index] : Value{};
        return v.is(Tag::Object) ? v.object() : nullptr;
    };
    auto *left = operand(ip[0].b), *right = operand(ip[1].b);
    if (!left || !right || !left->shape() || !right->shape())
        return {};
    auto *a = left->shape(), *b = right->shape();
    // Shaped slots are own data properties. If any read would require
    // coercion or prototype lookup, the original function can run untouched.
    double result = 0;
    for (unsigned i = 0; i < code.fieldProducts; ++i) {
        int x = shapedOffset(a, ip[0].a);
        int y = a == b && ip[0].a == ip[1].a ? x : shapedOffset(b, ip[1].a);
        if (x < 0 || y < 0)
            return {};
        auto u = left->elements[x], v = right->elements[y];
        if (!u.plainNumber() || !v.plainNumber())
            return {};
        const double term = u.asNumber() * v.asNumber();
        ip += 3;
        if (!i)
            result = term;
        else
            result = Operator((ip++)->a) == Operator::Plus ? result + term : result - term;
    }
    if (std::isnan(result))
        return {};
    return Value::number(result, heap);
}

std::optional<Value> Machine::runNumericField(const NumericFieldExpression &plan, Value self,
                                                std::span<const Value> args) {
    if (!self.is(Tag::Object) || heap.due() || program.quickJSCompatibility)
        return {};
    auto *object = self.object();
    auto *shape = object->shape();
    if (!shape)
        return {};
    const int slot = fieldOffset(shape, plan.key, plan.site);
    if (slot < 0 || (plan.store && !shape->writable(unsigned(slot))))
        return {};
    const Value initial = object->elements[slot];
    if (!initial.is(Tag::Number))
        return {};
    auto finish = [&](Value value) -> std::optional<Value> {
        if (!plan.store)
            return value;
        object->elements.edit(heap.allocationBudget())[slot] = value;
        return Value{};
    };
    // Every intermediate step is numeric. A comparison either ends the
    // expression or selects a second expression starting at the same field.
    double result = initial.asNumber();
    for (unsigned i = 0; i < plan.count; ++i) {
        const auto &step = plan.steps[i];
        double rhs;
        if (step.source == SourceKind::Number) {
            rhs = program.numbers[step.index];
        } else {
            Value input;
            if (step.source == SourceKind::Local) {
                if (size_t(step.index) >= args.size())
                    return {};
                input = args[step.index];
            } else {
                auto *entry = hasDynamicGlobals ? nullptr : cachedGlobal(step.index);
                if (!entry || entry->isAccessor())
                    return {};
                input = entry->data();
            }
            if (!input.is(Tag::Number))
                return {};
            rhs = input.asNumber();
        }
        const auto op = step.operation;
        if (op >= Operator::Eq) {
            const auto test = op <= Operator::StrictNe
                                  ? (result == rhs) != (op == Operator::Ne || op == Operator::StrictNe)
                                  : numberBinary(op, result, rhs).asBoolean();
            if (i + 1 != plan.branch || test == plan.stopOnTrue)
                return finish(Value::boolean(test));
            result = initial.asNumber();
        } else if (op == Operator::And || op == Operator::Or || op == Operator::Xor) {
            const auto left = uint32(result), right = uint32(rhs);
            const auto bits = op == Operator::And ? left & right : op == Operator::Or ? left | right : left ^ right;
            result = double(std::bit_cast<int32_t>(bits));
        } else {
            result = numberBinary(op, result, rhs).asNumber();
        }
    }
    return finish(Value::number(result, heap));
}

std::optional<Value> Machine::runLeafCode(const LeafCode &code, Object *fn, Value self,
                                          std::span<const Value> args) {
    int budget = 256;
    if (code.terminalCall)
        return runLeaf<false, true>(code, fn, self, args, budget, 0);
    return code.freshTrees ? runLeaf<true>(code, fn, self, args, budget, 0)
                           : runLeaf<false>(code, fn, self, args, budget, 0);
}
template <bool freshTrees, bool terminal>
std::optional<Value> Machine::runLeaf(const LeafCode &code, Object *fn, Value self,
                                      std::span<const Value> args, int &callsLeft, unsigned depth) {
    if constexpr (!freshTrees && !terminal)
        if (code.choice)
            return readFieldChoice(*code.choice, self, args);
    Value stack[LeafCode::maxStack];
    std::optional<PreviousTree> previous;
    auto outsideObject = [&](Value v) { return freshTrees && v.is(Tag::Object) && v.object() != fn; };
    struct Write {
        Value *slot;
        Value value;
    } writes[LeafCode::maxWrites];
    int top = 0, count = 0;
    std::array<Value, terminal ? LeafCode::maxLocals : 0> locals;
    auto arg = [&](int i) {
        if constexpr (terminal)
            if (i <= LeafCode::firstLocal)
                return locals[LeafCode::firstLocal - i];
        return i < 0 ? self : size_t(i) < args.size() ? args[i] : Value{};
    };
    auto field = [&](Value base, int key) {
        auto *slot = base.is(Tag::Object) ? ordinaryDataField(base.object(), key) : nullptr;
        if (!slot)
            return Value::empty();
        for (int i = count; i-- > 0;)
            if (writes[i].slot == slot)
                return writes[i].value;
        return *slot;
    };
    for (int pc = 0;;) {
        const auto &ins = code.instructions[pc++];
        switch (ins.op) {
        case Op::Load:
            if (ins.a) {
                auto *env = functionEnvironment(fn);
                for (int i = 1; i < ins.a; ++i)
                    env = env->parent;
                auto v = env->slots[ins.b];
                if (v.is(Tag::Empty))
                    return {};
                if (outsideObject(v))
                    return {};
                stack[top++] = v;
            } else {
                auto v = arg(ins.b);
                if (outsideObject(v))
                    return {};
                stack[top++] = v;
            }
            break;
        case Op::Global: {
            if (hasDynamicGlobals)
                return {};
            auto *p = cachedGlobal(ins.a);
            if (!p || p->isAccessor())
                return {};
            auto v = p->data();
            for (int i = count; i-- > 0;)
                if (writes[i].slot == &p->data()) {
                    v = writes[i].value;
                    break;
                }
            if (outsideObject(v))
                return {};
            stack[top++] = v;
            break;
        }
        case Op::LocalGetMethod:
        case Op::GetMethodNamed:
        case Op::LocalGetNamed:
        case Op::GetNamed: {
            Value base =
                ins.op == Op::GetNamed || ins.op == Op::GetMethodNamed ? stack[--top] : arg(ins.b);
            auto v = field(base, ins.a);
            if (v.is(Tag::Empty))
                return {};
            if (ins.op == Op::LocalGetMethod || ins.op == Op::GetMethodNamed)
                stack[top++] = base;
            stack[top++] = v;
            break;
        }
        case Op::UpdateNamed:
        case Op::UpdateNamedDrop: {
            auto base = stack[--top];
            auto *slot = base.is(Tag::Object) ? writableDataField(base.object(), ins.a) : nullptr;
            if (!slot)
                return {};
            Value old = *slot;
            for (int i = count; i-- > 0;)
                if (writes[i].slot == slot) {
                    old = writes[i].value;
                    break;
                }
            if (!old.is(Tag::Number))
                return {};
            auto next = stepNumber(old, (ins.b & 1) ? -1 : 1);
            writes[count++] = {slot, next};
            if (ins.op == Op::UpdateNamed)
                stack[top++] = (ins.b & 2) ? old : next;
            break;
        }
        case Op::SetNamed:
        case Op::SetNamedDrop: {
            Value v = stack[--top], base = stack[--top];
            if (!base.is(Tag::Object))
                return {};
            auto *slot = writableDataField(base.object(), ins.a);
            if (!slot)
                return {};
            writes[count++] = {slot, v};
            if (ins.op == Op::SetNamed)
                stack[top++] = v;
            break;
        }
        case Op::Undefined:
            stack[top++] = {};
            break;
        case Op::Null:
            stack[top++] = Value::null();
            break;
        case Op::Boolean:
            stack[top++] = Value::boolean(ins.a);
            break;
        case Op::Number:
            stack[top++] = Value::number(program.numbers[ins.a], heap);
            break;
        case Op::String:
            stack[top++] = literal(ins.a);
            break;
        case Op::StoreDrop:
            if constexpr (terminal) {
                locals[LeafCode::firstLocal - ins.b] = stack[--top];
                break;
            }
            return {};
        case Op::Pop:
            --top;
            break;
        case Op::Dup:
            stack[top] = stack[top - 1];
            ++top;
            break;
        case Op::Binary:
        case Op::BinaryConstant:
        case Op::BinaryLocal: {
            Value b = ins.op == Op::Binary        ? stack[--top]
                      : ins.op == Op::BinaryLocal ? arg(ins.b)
                                                  : Value::number(program.numbers[ins.b], heap);
            auto &a = stack[top - 1];
            auto op = Operator(ins.a);
            if (op == Operator::Instance) {
                if (count)
                    return {};
                auto match = fastInstance(a, b);
                if (!match)
                    return {};
                a = Value::boolean(*match);
            } else if (op >= Operator::Eq && op <= Operator::StrictNe) {
                bool strict = op == Operator::StrictEq || op == Operator::StrictNe;
                if (!strict && a.tag() != b.tag() && !a.nullish() && !b.nullish())
                    return {};
                bool same = !strict && (a.nullish() || b.nullish())
                                ? equalsNullish(a.nullish() ? b : a)
                                : equal(a, b);
                a = Value::boolean(same != (op == Operator::Ne || op == Operator::StrictNe));
            } else if (op == Operator::Plus && a.is(Tag::String) && b.is(Tag::String)) {
                if (a.stringCell()->length > String::maxLength - b.stringCell()->length)
                    return {};
                a = concatenate(a, b);
            } else if (a.is(Tag::Number) && b.is(Tag::Number)) {
                a = numberBinary(op, a, b);
            } else
                return {};
            break;
        }
        case Op::Unary: {
            auto &v = stack[top - 1];
            if (Operator(ins.a) == Operator::Typeof)
                v = typeName(v);
            else if (Operator(ins.a) == Operator::Not)
                v = Value::boolean(!truth(v));
            else if (!v.is(Tag::Number))
                return {};
            else if (Operator(ins.a) == Operator::Neg)
                v = program.quickJSCompatibility ? unary(Operator::Neg, v) : Value::number(-v.asNumber(), heap);
            else if (Operator(ins.a) == Operator::Invert)
                v = unary(Operator::Invert, v);
            break;
        }
        case Op::False:
            if (!truth(stack[--top]))
                pc = ins.a;
            break;
        case Op::True:
            if (truth(stack[--top]))
                pc = ins.a;
            break;
        case Op::NotNull:
            if (!stack[--top].nullish())
                pc = ins.a;
            break;
        case Op::Jump:
            pc = ins.a;
            break;
        case Op::Object:
            stack[top++] = obj(plain(objectProto));
            break;
        case Op::Array:
            stack[top++] = array();
            break;
        case Op::ConstantArray:
            stack[top++] = makeConstantArray(ins.a);
            break;
        case Op::ShapedLiteral:
        case Op::PackedArray: {
            int n = ins.op == Op::PackedArray ? ins.a : ins.b;
            top -= n;
            auto values = std::span<const Value>(stack + top, n);
            stack[top++] = ins.op == Op::PackedArray ? array(values) : makeObjectLiteral(ins.a, values);
            break;
        }
        case Op::CallDrop:
        case Op::Call: {
            int base = top - ins.a - 2;
            Value callee = stack[base + 1], receiver = stack[base];
            if (!callee.is(Tag::Object) || callee.object()->flavor != Flavor::Function ||
                !usesCurrentRealm(callee.object()) || !callsLeft ||
                depth >= 48 || frames.size() + depth >= 255)
                return {};
            auto *target = callee.object();
            auto &nested = scriptBody(target);
            if (!nested.strict && !receiver.is(Tag::Object)) {
                if (!receiver.nullish())
                    return {};
                receiver = obj(global);
            }
            --callsLeft;
            std::span<const Value> actual(stack + base + 2, size_t(ins.a));
            if (target != fn || code.methodCalls) {
                if (!code.methodCalls || count)
                    return {};
                std::optional<Value> value;
                if (nested.reader)
                    value = readFieldPath(nested, receiver, actual);
                else if (nested.leaf && nested.leaf->pureRead)
                    value = runLeaf<false>(*nested.leaf, target, receiver, actual, callsLeft, depth + 1);
                else if (nested.leaf && nested.leaf->fieldUpdatesOnly && ins.op == Op::CallDrop &&
                         pc + 1 < int(code.instructions.size()) && code.instructions[pc].op == Op::LocalGetNamed &&
                         code.instructions[pc + 1].op == Op::Return) {
                    // The callee can only overwrite existing fields. Validate the final
                    // location before the call, then read its value after the writes commit.
                    const auto &load = code.instructions[pc];
                    Value base = arg(load.b);
                    auto *slot = base.is(Tag::Object) ? ordinaryDataField(base.object(), load.a) : nullptr;
                    if (slot && runLeaf<false>(*nested.leaf, target, receiver, actual, callsLeft, depth + 1)) {
                        // A field write can detach the receiver or a prototype
                        // from the literal backing store validated above.
                        return *ordinaryDataField(base.object(), load.a);
                    }
                    return {};
                }
                if (!value)
                    return {};
                top = base;
                if (ins.op == Op::Call)
                    stack[top++] = *value;
                break;
            }
            if (freshTrees &&
                std::any_of(actual.begin(), actual.end(), [](Value v) { return v.is(Tag::Object); }))
                return {};
            std::optional<Value> result;
            if (freshTrees && previous && previous->matches(receiver, actual)) {
                unsigned budget = unsigned(callsLeft);
                result = copyFreshTree(previous->result, fn, budget);
                callsLeft = int(budget);
            }
            if (!result)
                result = runLeaf<freshTrees>(code, fn, receiver, actual, callsLeft, depth + 1);
            if (!result)
                return {};
            if (freshTrees && actual.size() <= 4) {
                auto &record = previous.emplace();
                std::copy(actual.begin(), actual.end(), record.args.begin());
                record.argc = ins.a;
                record.receiver = receiver;
                record.result = *result;
            }
            top = base;
            if (ins.op == Op::Call)
                stack[top++] = *result;
            break;
        }
        case Op::New:
            return constructRecord(stack[1], std::span<const Value>(stack + 2, ins.a));
        case Op::TailCall:
            if constexpr (terminal) {
                tail.fn = stack[1];
                tail.self = stack[0];
                tail.args.assign(stack + 2, stack + top);
                tail.pending = true;
                if (!frames.empty())
                    frames.back()->line = ins.line;
            } else
                return {};
            [[fallthrough]];
        case Op::Return:
            // Every read and conversion succeeded without calling script. Commit in source order.
            for (int i = 0; i < count; ++i)
                *writes[i].slot = writes[i].value;
            return ins.op == Op::TailCall ? Value{} : stack[top - 1];
        default:
            return {};
        }
    }
}
} // namespace rockjs
