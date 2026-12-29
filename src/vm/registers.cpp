#include "runtime/object_payload.hpp"
#include "runtime/typed_array.hpp"
#include "vm/machine.hpp"
#include <cmath>

namespace rockjs {
std::optional<bool> Machine::compareRegisterField(const RegisterInstruction &ins, Env *env, Value left) {
    if (!left.plainNumber())
        return {};
    auto rhs = ins.inputs[1];
    auto base = env->slots[rhs.depth];
    if (!base.is(Tag::Object))
        return {};
    auto *right = siteDataField(base.object(), rhs.slot, ins.field);
    if (right && ins.inputs[2].kind == SourceKind::Field)
        right = right->is(Tag::Object) ? ordinaryDataField(right->object(), ins.inputs[2].slot) : nullptr;
    if (!right || !right->plainNumber())
        return {};
    switch (Operator(ins.argument)) {
    case Operator::Lt:
        return left.asNumber() < right->asNumber();
    case Operator::Le:
        return left.asNumber() <= right->asNumber();
    case Operator::Gt:
        return left.asNumber() > right->asNumber();
    case Operator::Ge:
        return left.asNumber() >= right->asNumber();
    default:
        return {};
    }
}
bool Machine::writeRegisterField(const RegisterInstruction &ins, Env *env, Value dst) {
    if (!dst.is(Tag::Object))
        return false;
    auto src = ins.inputs[1];
    Value v;
    if (src.kind == SourceKind::Field) {
        auto base = env->slots[src.depth];
        auto *slot = base.is(Tag::Object) ? ordinaryDataField(base.object(), src.slot) : nullptr;
        if (!slot)
            return false;
        v = *slot;
    } else
        v = env->slots[src.slot];
    if (v.is(Tag::Empty))
        return false;
    auto *o = dst.object();
    if (auto *slot = writableSiteField(o, ins.argument, ins.field)) {
        *slot = v;
        return true;
    }
    return o->shape() && extendField(o, ins.argument, v);
}
// No allocation or user code before the last guard. On a miss the caller executes
// the original instruction at the same PC with the original stack and environment.
bool Machine::executeRegister(const RegisterInstruction &ins, Frame &frame, int &ip, bool constructing,
                              std::optional<Signal> *escape) {
    using K = SourceKind;
    using R = RegisterOp;
    using Result = ResultKind;
    if (ins.result == Result::Return && !frame.handlers.empty())
        return false;
    auto &stack = frame.stack;
    auto local = [&](RegisterOperand src) {
        auto *env = frame.env;
        for (int depth = src.depth; depth; --depth)
            env = env->parent;
        return env;
    };
    auto readOther = [&](RegisterOperand src) -> Value {
        switch (src.kind) {
        case K::Local:
            return local(src)->slots[src.slot];
        case K::Field: {
            auto base = frame.env->slots[src.depth];
            if (base.is(Tag::Object) && base.object()->shape()) {
                auto *o = base.object();
                int slot = shapedOffset(o->shape(), src.slot);
                if (slot >= 0)
                    return o->elements[slot];
            }
            return Value::empty();
        }
        case K::Global: {
            if (hasDynamicGlobals)
                return Value::empty();
            auto *field = cachedGlobal(src.slot);
            return !field || field->isAccessor() ? Value::empty() : field->data();
        }
        case K::Number:
            return Value::number(program.numbers[src.slot], heap);
        case K::String:
            return literal(src.slot);
        case K::Null:
            return Value::null();
        case K::Boolean:
            return Value::boolean(src.slot);
        default:
            return {};
        }
    };
    auto read = [&](RegisterOperand src) {
        if (src.kind == K::Local && src.depth == 0)
            return frame.env->slots[src.slot];
        if (src.kind == K::Stack)
            return stack[stack.size() - src.slot];
        return readOther(src);
    };
    Value a = read(ins.inputs[0]);
    if (a.is(Tag::Empty))
        return false;
    Value value = a;
    auto invoke = [&](Value fn, int firstArg) {
        if (fn.is(Tag::Empty))
            return false;
        Value values[RegisterInstruction::maxInputs + 1];
        auto args = std::span(values).subspan(2, ins.argc);
        for (int i = 0; i < ins.argc; ++i) {
            args[i] = read(ins.inputs[firstArg + i]);
            if (args[i].is(Tag::Empty))
                return false;
        }
        if (ins.result == Result::Tail && !constructing) {
            tail.fn = fn;
            tail.self = a;
            tail.args.assign(args.begin(), args.end());
            tail.pending = true;
            frame.completion = {};
            ip = -1;
            return true;
        }
        size_t first = stack.size() - ins.consumed;
        if (fn.is(Tag::Object) && fn.object()->flavor == Flavor::Native) {
            if (ins.result == Result::Discard && discardNativeCall(fn, a, args)) {
                stack.resize(first);
                ip = ins.next;
                return true;
            }
            // The native call guard prevents collection across nested callbacks.
            value = callOne(fn, a, args, false, nullptr, nullptr, escape);
        } else if (fn.is(Tag::Object) && fn.object()->flavor == Flavor::Function && usesCurrentRealm(fn.object()) &&
                   a.is(Tag::Object) && frames.size() <= 256 && protectedDepth <= 256 &&
                   scriptBody(fn.object()).reader) {
            if (auto result = readFieldPath(scriptBody(fn.object()), a, args))
                value = *result;
            else
                return false;
        } else if (fn.is(Tag::Object) && fn.object()->flavor == Flavor::Function && usesCurrentRealm(fn.object()) &&
                   frames.size() <= 256 && protectedDepth <= 256 &&
                   updateCaptured(fn.object(), scriptBody(fn.object()), value)) {
            // The closure only updates its numeric binding and does not need a rooted frame.
        } else {
            // Reentrant script can replace any source binding. Keep the evaluated
            // call operands visible to the collector without copying them onto the VM stack.
            values[0] = a;
            values[1] = fn;
            frame.callRoots = std::span(values).first(2 + ins.argc);
            struct ClearRoots {
                Frame &frame;
                ~ClearRoots() {
                    frame.callRoots = {};
                }
            } guard{frame};
            value = call(fn, a, args, false, escape);
        }
        if (escape && *escape) [[unlikely]]
            return true;
        stack.resize(first);
        if (ins.result == Result::Push)
            stack.push_back(value);
        if (ins.result == Result::Return || ins.result == Result::Tail) {
            frame.completion = value;
            ip = -1;
        } else if (ins.result == Result::IfTrue || ins.result == Result::IfFalse) {
            ip = truth(value) == (ins.result == Result::IfTrue) ? ins.resultIndex : ins.next;
        } else {
            ip = ins.next;
            if (ins.result == Result::Init || ins.result == Result::Store) {
                auto dst = ins.destination();
                auto *env = local(dst);
                if (ins.result == Result::Store &&
                    (env->slots[dst.slot].is(Tag::Empty) || program.layouts[env->layout].isConstant(dst.slot))) {
                    // The call has completed. Resume at the original store to report
                    // any assignment error without evaluating the callee a second time.
                    stack.push_back(value);
                    --ip;
                } else
                    env->slots[dst.slot] = value;
            }
        }
        return true;
    };
    switch (ins.op) {
    case R::Move:
        break;
    case R::Binary: {
        auto b = read(ins.inputs[1]);
        if (Operator(ins.argument) == Operator::Instance) {
            auto match = fastInstance(a, b);
            if (!match || b.is(Tag::Empty))
                return false;
            value = Value::boolean(*match);
            break;
        }
        if (!a.plainNumber() || !b.plainNumber()) {
            auto op = Operator(ins.argument);
            if (b.is(Tag::Empty))
                return false;
            if (op == Operator::StrictEq || op == Operator::StrictNe ||
                ((op == Operator::Eq || op == Operator::Ne) && a.tag() == b.tag())) {
                value = Value::boolean(equal(a, b) != (op == Operator::Ne || op == Operator::StrictNe));
                break;
            }
            if ((op == Operator::Eq || op == Operator::Ne) && (a.nullish() || b.nullish())) {
                value = Value::boolean(equalsNullish(a.nullish() ? b : a) != (op == Operator::Ne));
                break;
            }
            return false;
        }
        if (program.quickJSCompatibility && Operator(ins.argument) <= Operator::Power) [[unlikely]] {
            value = numberBinary(Operator(ins.argument), a, b);
            break;
        }
        switch (auto op = Operator(ins.argument); op) {
        case Operator::Plus:
            value = Value::number(value.asNumber() + (b.asNumber()), heap);
            break;
        case Operator::Minus:
            value = Value::number(value.asNumber() - (b.asNumber()), heap);
            break;
        case Operator::Times:
            value = Value::number(value.asNumber() * (b.asNumber()), heap);
            break;
        case Operator::Divide:
            value = Value::number(value.asNumber() / (b.asNumber()), heap);
            break;
        case Operator::StrictEq:
        case Operator::Eq:
            value = Value::boolean(a.asNumber() == b.asNumber());
            break;
        case Operator::StrictNe:
        case Operator::Ne:
            value = Value::boolean(a.asNumber() != b.asNumber());
            break;
        default:
            value = numberBinary(op, a, b);
        }
        break;
    }
    case R::CopyField: {
        auto source = read(ins.inputs[1]);
        if (!a.is(Tag::Object) || !source.is(Tag::Object))
            return false;
        auto *right = ordinaryDataField(source.object(), ins.inputs[2].slot);
        auto *left = writableSiteField(a.object(), ins.argument, ins.field);
        if (!right || !left)
            return false;
        *left = *right;
        break;
    }
    case R::IncrementField:
    case R::DecrementField: {
        auto *slot = a.is(Tag::Object) ? writableSiteField(a.object(), ins.argument, ins.field) : nullptr;
        if (!slot || !slot->is(Tag::Number))
            return false;
        *slot = stepNumber(*slot, ins.op == R::IncrementField ? 1 : -1);
        break;
    }
    case R::GetNamed:
    case R::GetMethod:
    case R::MethodCall:
    case R::SetNamed: {
        if (!a.is(Tag::Object))
            return false;
        bool writing = ins.op == R::SetNamed;
        auto *object = a.object();
        if (object->deferredArrayFields || object->flavor == Flavor::Regex) [[unlikely]] {
            const auto &key = program.strings[ins.argument];
            if (auto own = readInlineOwnField(*object, key); !own.is(Tag::Empty)) {
                if (writing) {
                    value = read(ins.inputs[1]);
                    if (!trySetInlineRegExpIndex(*object, key, value))
                        return false;
                } else {
                    value = own;
                }
                if (ins.op == R::MethodCall)
                    return invoke(value, 1);
                break;
            }
        }
        if (writing) {
            auto *field = writableSiteField(object, ins.argument, ins.field);
            if (!field)
                return false;
            value = read(ins.inputs[1]);
            if (value.is(Tag::Empty))
                return false;
            *field = value;
        } else {
            auto *field = siteDataField(object, ins.argument, ins.field);
            if (!field)
                return false;
            value = *field;
        }
        if (ins.op == R::MethodCall)
            return invoke(value, 1);
        break;
    }
    case R::GetIndex:
    case R::SetIndex: {
        auto k = read(ins.inputs[1]);
        if (!a.is(Tag::Object) || !k.plainNumber() || !(k.asNumber() >= 0 && k.asNumber() < UINT32_MAX) ||
            std::trunc(k.asNumber()) != k.asNumber())
            return false;
        auto *o = a.object();
        auto i = uint32_t(k.asNumber());
        bool write = ins.op == R::SetIndex;
        if (write) {
            value = read(ins.inputs[2]);
            if (value.is(Tag::Empty))
                return false;
        }
        if (auto *view = payloadIf<ViewObject>(o)) {
            if (view->bigElements() || i >= view->length() ||
                (write && (view->immutable() || !value.is(Tag::Number))))
                return false;
            if (write)
                writeElement(*view, i, value.asNumber());
            else
                value = program.quickJSCompatibility ? typedElement(*view, i)
                                                     : Value::number(readElement(*view, i), heap);
        } else {
            if (o->flavor != Flavor::Array || i >= o->elements.size() ||
                o->elements[i].is(Tag::Empty))
                return false;
            if (write)
                o->elements.edit(heap.allocationBudget())[i] = value;
            else
                value = o->elements[i];
        }
        break;
    }
    case R::Call:
        return invoke(read(ins.inputs[1]), 2);
    }
    if (ins.result == Result::Store || ins.result == Result::Init) {
        auto dst = ins.destination();
        auto *env = local(dst);
        if (ins.result == Result::Store &&
            (env->slots[dst.slot].is(Tag::Empty) || program.layouts[env->layout].isConstant(dst.slot)))
            return false;
        env->slots[dst.slot] = value;
    }
    stack.resize(stack.size() - ins.consumed);
    ip = ins.next;
    if (ins.result == Result::Push) {
        if (ins.op == R::GetMethod)
            stack.push_back(a);
        stack.push_back(value);
    } else if ((ins.result == Result::IfTrue && truth(value)) ||
               (ins.result == Result::IfFalse && !truth(value)))
        ip = ins.resultIndex;
    return true;
}
} // namespace rockjs
