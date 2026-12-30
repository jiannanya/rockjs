#include "rockjs/engine.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/property_access.hpp"
#include "vm/agent.hpp"
#include "vm/plain_binary.hpp"
#include "vm/property_site.hpp"
#include "vm/primitive_call.hpp"
#include <bit>
#include <cmath>

namespace rockjs {
Value Machine::runStackFrame(Object *fn, Value self, std::span<const Value> args, std::optional<Signal> *escape) {
    if (!checkNativeStack(escape)) [[unlikely]]
        return {};
    int preparedEntry = -1;
    const auto &initial = scriptBody(fn);
    if (initial.entryBranches && initial.entryBranches->counterKey < 0 &&
        (initial.strict || self.is(Tag::Object) || self.nullish())) {
        // The entry plan reads slots and ordinary data fields. It leaves calls
        // and prototype traps at their original bytecode offsets.
        checkAgentStop();
        if (!initial.strict && self.nullish())
            self = obj(global);
        preparedEntry = 0;
        auto result = runEntryBranches(*initial.entryBranches, self, args, preparedEntry);
        if (!result.is(Tag::Empty))
            return result;
    }
    if (frameStorage.size() == frames.size())
        frameStorage.emplace_back();
    auto &frame = frameStorage[frames.size()];
    frames.push_back(&frame);
    struct Guard {
        std::vector<Frame *> &frames;
        ~Guard() {
            frames.pop_back();
        }
    } guard{frames};
    std::array<Value, 4> forwarded;
    for (;;) {
        checkAgentStop();
        const int codeIndex = payload<FunctionObject>(fn).code;
        auto &code = scriptBody(fn);
        auto &plan = *code.stackFrame;
        const bool usesArguments = code.needsArguments;
        frame.code = codeIndex;
        frame.line = 1;
        frame.function = obj(fn);
        frame.env = functionEnvironment(fn);
        frame.handlers.clear();
        frame.completion = {};
        if (!code.strict && !self.is(Tag::Object))
            self = self.nullish() ? obj(global) : obj(toObject(self));
        int entry = preparedEntry;
        if (entry < 0) {
            entry = 0;
            if (code.entryBranches)
                if (auto result = runEntryBranches(*code.entryBranches, self, args, entry); !result.is(Tag::Empty))
                    return result;
        }
        preparedEntry = -1;
        frame.receiver = self;
        frame.callRoots = usesArguments ? args : std::span<const Value>{};
        auto *local = frame.prepareFixedStack(plan.slots).data();
        if (plan.clearLocals)
            std::fill_n(local, plan.locals, Value{});
        else
            for (int slot : code.varSlots)
                local[slot] = {};
        for (size_t i = 0; i < code.parameterSlots.size(); ++i)
            local[code.parameterSlots[i]] = i < args.size() ? args[i] : Value{};
        if (code.thisSlot >= 0)
            local[code.thisSlot] = self;
        if (code.homeSlot >= 0)
            local[code.homeSlot] = obj(payload<FunctionObject>(fn).classState->home);
        if (code.argumentsSlot >= 0)
            local[code.argumentsSlot] = usesArguments ? Value::empty() : Value{};
        Value *sp = local + plan.locals;
        if (agent.eagerWeakRefs && !usesArguments) [[unlikely]]
            releaseCopiedArguments(frames.size() - 1, args);
        struct OperandRoots {
            Frame &frame;
            OperandRoots(Frame &frame, Value *&top) : frame(frame) { frame.operandTop = &top; }
            ~OperandRoots() { frame.operandTop = nullptr; }
        } operandRoots{frame, sp};
        const Instruction *start = plan.instructions.data(), *ip = start + entry;
        auto materialize = [&]() {
            Value v = makeArguments(code, obj(fn), nullptr, args);
            for (auto *p = local; p < sp; ++p)
                if (p->is(Tag::Empty))
                    *p = v;
            return v;
        };
        auto read = [&](int slot) {
            if (usesArguments && local[slot].is(Tag::Empty))
                return materialize();
            return local[slot];
        };
        auto globalValue = [&](int name, int position) {
            frame.line = position;
            if (!hasDynamicGlobals)
                if (const auto *entry = globalCache[name]; entry && !entry->isAccessor())
                    return entry->data();
            return readGlobalName(frame.env, name);
        };
        auto arithmetic = [&](Operator op, Value x, Value y, int position) {
            if (x.plainNumber() && y.plainNumber() && op <= Operator::Ge)
                return plainBinary(op, x, y);
            if (op == Operator::StrictEq || op == Operator::StrictNe)
                return Value::boolean(equal(x, y) != (op == Operator::StrictNe));
            if (op == Operator::Eq || op == Operator::Ne) {
                if (x.nullish() || y.nullish())
                    return Value::boolean(equalsNullish(x.nullish() ? y : x) != (op == Operator::Ne));
                if (x.tag() == y.tag())
                    return Value::boolean(equal(x, y) != (op == Operator::Ne));
            }
            frame.line = position;
            return binary(op, x, y);
        };
        auto branch = [&](int to) {
            if (start + to < ip) {
                checkAgentStop();
                if (heap.due() && !protectedDepth)
                    collect();
            }
            ip = start + to;
        };
        if (heap.due() && !protectedDepth)
            collect();
        for (;;) {
            const auto &i = *ip++;
            int a = i.a, b = i.b;
            if (stats) [[unlikely]]
                ++stats->instructions;
            if (usesArguments) [[unlikely]] {
                // Copies may carry an unmaterialized arguments object. Materialize it
                // before it can escape to script or participate in coercion.
                size_t observe = 0;
                switch (i.op) {
                case Op::PutGlobal:
                case Op::PutGlobalDrop:
                case Op::WriteBinding:
                case Op::Key:
                case Op::Unary:
                case Op::BinaryLocal:
                case Op::BinaryConstant:
                case Op::UpdateNamed:
                case Op::UpdateNamedDrop:
                case Op::True:
                case Op::False:
                case Op::NotNull:
                case Op::Return:
                    observe = 1;
                    break;
                case Op::SetNamed:
                case Op::SetNamedDrop:
                case Op::Binary:
                case Op::Add:
                case Op::Subtract:
                case Op::Multiply:
                case Op::Divide:
                    observe = 2;
                    break;
                case Op::Set:
                case Op::SetDrop:
                    observe = 3;
                    break;
                case Op::New:
                case Op::Call:
                case Op::CallDrop:
                case Op::TailCall:
                    observe = a + 2;
                    break;
                default:
                    break;
                }
                for (size_t k = 1; k <= observe; ++k)
                    if (sp[-ptrdiff_t(k)].is(Tag::Empty)) {
                        materialize();
                        break;
                    }
            }
            switch (i.op) {
            case Op::StackCompareBranch:
            case Op::StackCompareLocalBranch:
            case Op::StackCompareConstantBranch: {
                const int consumed = i.op == Op::StackCompareBranch ? 2 : 1;
                const auto x = sp[-consumed];
                const auto y = i.op == Op::StackCompareBranch ? sp[-1]
                               : i.op == Op::StackCompareLocalBranch ? read(b)
                                                                    : Value::number(program.numbers[b], heap);
                const bool match = arithmetic(Operator(a), x, y, i.line).asBoolean();
                sp -= consumed;
                const auto &decision = *ip++;
                if (match == (decision.op == Op::True))
                    branch(decision.a);
                break;
            }
            case Op::StackBooleanBranch: {
                const auto value = *--sp;
                const bool equal = value.is(Tag::Boolean) && value.asBoolean() == bool(a);
                const bool jumpIfEqual = (Operator(ip[0].a) == Operator::StrictEq) == (ip[1].op == Op::True);
                const int target = ip[1].a;
                ip += 2;
                if (equal == jumpIfEqual)
                    branch(target);
                break;
            }
            case Op::StackLocalNullBranch:
            case Op::StackFieldNullBranch: {
                auto value = local[b];
                if (i.op == Op::StackFieldNullBranch &&
                    !siteGet(value, a, plan.sites[i.site], frame, i.line, value, escape)) [[unlikely]]
                    return {};
                const auto test = Operator(ip[1].a);
                const bool strict = test == Operator::StrictEq || test == Operator::StrictNe;
                const bool equal = test == Operator::Eq || test == Operator::StrictEq;
                const bool jumpOnNull = equal == (ip[2].op == Op::True);
                int target = ip[2].a;
                ip += 3;
                if ((strict ? value.is(Tag::Null) : equalsNullish(value)) == jumpOnNull)
                    branch(target);
                break;
            }
            case Op::StackFieldStore: {
                const auto &store = *ip++;
                if (!siteGet(local[b], a, plan.sites[i.site], frame, i.line, local[store.b], escape))
                    return {};
                break;
            }
            case Op::StackFieldReturn: {
                Value value;
                return siteGet(local[b], a, plan.sites[i.site], frame, i.line, value, escape) ? value : Value{};
            }
            case Op::StackCopyFields: {
                const auto base = local[b];
                Value first, value;
                if (copyCachedFields(base, local[ip[0].b], plan.sites[ip[0].site], plan.sites[ip[1].site],
                                     plan.sites[ip[2].site], heap.allocationBudget(), first, value))
                    ip += 3;
                else
                    *sp++ = base;
                break;
            }
            case Op::StackFields:
            case Op::StackFieldMethod: {
                const auto &next = *ip++;
                if (!siteGet(local[b], a, plan.sites[i.site], frame, i.line, *sp, escape)) [[unlikely]]
                    return {};
                ++sp;
                auto *output = i.op == Op::StackFieldMethod ? sp : sp - 1;
                if (!siteGet(sp[-1], next.a, plan.sites[next.site], frame, next.line, *output, escape)) [[unlikely]]
                    return {};
                sp = output + 1;
                break;
            }
            case Op::StackFieldGlobal: {
                const auto &next = *ip++;
                if (!siteGet(local[b], a, plan.sites[i.site], frame, i.line, *sp, escape)) [[unlikely]]
                    return {};
                ++sp;
                *sp++ = globalValue(next.a, next.line);
                break;
            }
            case Op::StackGlobalFieldCall:
            case Op::StackUndefinedGlobal: {
                const auto &next = *ip++;
                *sp++ = {};
                *sp++ = globalValue(next.a, next.line);
                if (i.op == Op::StackUndefinedGlobal)
                    break;
                // Each getter can change the global or a later argument.
                // Root prior values on the operand stack before reading on.
                do {
                    const auto &field = *ip++;
                    if (!siteGet(local[field.b], field.a, plan.sites[field.site], frame, field.line, *sp, escape))
                        return {};
                    ++sp;
                } while (ip->op == Op::LocalGetNamed);
                ++ip;
                goto dispatchCall;
            }
            case Op::StackUndefinedReturn:
                return {};
            case Op::Undefined:
                *sp++ = {};
                break;
            case Op::Null:
                *sp++ = Value::null();
                break;
            case Op::Boolean:
                *sp++ = Value::boolean(a);
                break;
            case Op::Number:
                *sp++ = Value::number(program.numbers[a], heap);
                break;
            case Op::String:
                *sp++ = literal(a);
                break;
            case Op::Global:
                *sp++ = globalValue(a, i.line);
                break;
            case Op::ResolveBinding:
                frame.line = i.line;
                *sp++ = resolveGlobalReference(frame.env, a);
                break;
            case Op::ReadBinding:
                frame.line = i.line;
                sp[-1] = readAssignmentReference(sp[-1], a, code.strict);
                break;
            case Op::WriteBinding:
                frame.line = i.line;
                writeAssignmentReference(sp[-2], a, sp[-1], code.strict);
                sp[-2] = sp[-1];
                --sp;
                break;
            case Op::PutGlobal:
            case Op::PutGlobalDrop:
                frame.line = i.line;
                writeGlobalName(frame.env, a, sp[-1], code.strict);
                if (i.op == Op::PutGlobalDrop)
                    --sp;
                break;
            case Op::StackClear:
                std::fill_n(local + a, b, Value{});
                break;
            case Op::StackLoadPair:
                *sp++ = local[b];
                *sp++ = local[(ip++)->b];
                break;
            case Op::Load:
                if (!a)
                    *sp++ = local[b];
                else {
                    auto *e = frame.env;
                    for (int d = 1; d < a; ++d)
                        e = e->parent;
                    auto v = e->slots[b];
                    if (v.is(Tag::Empty)) {
                        frame.line = i.line;
                        uninitializedRead(e, b);
                    }
                    *sp++ = v;
                }
                break;
            case Op::Init:
            case Op::Store:
                local[b] = sp[-1];
                break;
            case Op::InitDrop:
            case Op::StoreDrop:
                local[b] = *--sp;
                break;
            case Op::Pop:
                --sp;
                break;
            case Op::Dup:
                *sp = sp[-1];
                ++sp;
                break;
            case Op::Slide:
                sp[-a - 1] = sp[-1];
                sp -= a;
                break;
            case Op::LocalGetMethod:
            case Op::LocalGetNamed:
            case Op::GetNamed:
            case Op::GetMethodNamed: {
                bool direct = i.op == Op::LocalGetNamed || i.op == Op::LocalGetMethod;
                auto receiver = direct ? local[b] : sp[-1];
                if (usesArguments && receiver.is(Tag::Empty)) {
                    if ((i.op == Op::LocalGetNamed || i.op == Op::GetNamed) &&
                        program.strings[a] == "length") {
                        if (!direct)
                            --sp;
                        *sp++ = Value::number(args.size());
                        break;
                    }
                    receiver = materialize();
                }
                auto *output = direct ? sp : sp - 1;
                if (i.op == Op::GetMethodNamed || i.op == Op::LocalGetMethod)
                    *output++ = receiver;
                if (!siteGet(receiver, a, plan.sites[i.site], frame, i.line, *output, escape)) [[unlikely]]
                    return {};
                sp = output + 1;
                break;
            }
            case Op::SetNamed:
            case Op::SetNamedDrop: {
                auto value = sp[-1], base = sp[-2];
                auto &site = plan.sites[i.site];
                Value *slot = nullptr;
                if (base.is(Tag::Object) && base.object()->shape()) {
                    auto *o = base.object();
                    if (site.layout() != o->shape())
                        site.rememberReceiver(o->shape(), shapedOffset(o->shape(), a));
                    if (site.offset >= 0 && o->shape()->writable(unsigned(site.offset)))
                        slot = &o->elements.edit(heap.allocationBudget())[site.offset];
                }
                if (slot)
                    *slot = value;
                else {
                    frame.line = i.line;
                    setNamed(base, a, value, code.strict);
                }
                sp -= 2;
                if (i.op == Op::SetNamed)
                    *sp++ = value;
                break;
            }
            case Op::Key:
                if (a && sp[-2].nullish()) {
                    frame.line = i.line;
                    return typeError(rejectedIndex(sp[-2], sp[-1], KeyAccess(a), program.quickJSCompatibility),
                                     escape);
                }
                if (sp[-1].is(Tag::Object)) {
                    frame.line = i.line;
                    sp[-1] = primitive(sp[-1], "string");
                }
                break;
            case Op::IndexLocals: {
                Value k = read(b);
                if (usesArguments && local[a].is(Tag::Empty) && k.plainNumber()) {
                    double n = k.asNumber();
                    if (n >= 0 && n < double(args.size()) && n == std::trunc(n)) {
                        *sp++ = args[size_t(n)];
                        break;
                    }
                }
                frame.line = i.line;
                auto base = read(a);
                auto value = indexedData(base, k);
                if (value.is(Tag::Empty))
                    value = getIndex(base, k, escape);
                if (escape && *escape) [[unlikely]]
                    return {};
                *sp++ = value;
                break;
            }
            case Op::Get: {
                if (usesArguments && sp[-2].is(Tag::Empty) && sp[-1].plainNumber()) {
                    double n = sp[-1].asNumber();
                    if (n >= 0 && n < double(args.size()) && n == std::trunc(n)) {
                        sp[-2] = args[size_t(n)];
                        --sp;
                        break;
                    }
                }
                if (usesArguments && (sp[-1].is(Tag::Empty) || sp[-2].is(Tag::Empty)))
                    materialize();
                frame.line = i.line;
                auto value = indexedData(sp[-2], sp[-1]);
                if (value.is(Tag::Empty))
                    value = getIndex(sp[-2], sp[-1], escape);
                if (escape && *escape) [[unlikely]]
                    return {};
                sp[-2] = value;
                --sp;
                break;
            }
            case Op::Set:
            case Op::SetDrop: {
                auto v = sp[-1];
                frame.line = i.line;
                setIndex(sp[-3], sp[-2], v, code.strict);
                sp -= 3;
                if (i.op == Op::Set)
                    *sp++ = v;
                break;
            }
            case Op::Unary:
                frame.line = i.line;
                sp[-1] = unary(Operator(a), sp[-1]);
                break;
            case Op::BinaryLocal:
            case Op::BinaryConstant:
                sp[-1] =
                    arithmetic(Operator(a), sp[-1],
                               i.op == Op::BinaryLocal ? read(b) : Value::number(program.numbers[b], heap), i.line);
                break;
            case Op::StackFieldArithmetic: {
                // A getter can change either operand. Publish the first value
                // before reading the second and only then perform coercions.
                const auto &right = *ip++;
                if (!siteGet(local[b], a, plan.sites[i.site], frame, i.line, *sp, escape))
                    return {};
                ++sp;
                if (!siteGet(local[right.b], right.a, plan.sites[right.site], frame, right.line, *sp, escape))
                    return {};
                ++sp;
                ++ip;
                [[fallthrough]];
            }
            case Op::Add:
            case Op::Subtract:
            case Op::Multiply:
            case Op::Divide:
            case Op::Binary: {
                const auto &ins = ip[-1];
                auto op = ins.op == Op::Binary     ? Operator(ins.a)
                          : ins.op == Op::Add      ? Operator::Plus
                          : ins.op == Op::Subtract ? Operator::Minus
                          : ins.op == Op::Multiply ? Operator::Times
                                                   : Operator::Divide;
                sp[-2] = arithmetic(op, sp[-2], sp[-1], ins.line);
                --sp;
                break;
            }
            case Op::Jump:
                branch(a);
                break;
            case Op::True:
            case Op::False:
            case Op::NotNull: {
                auto v = *--sp;
                if (i.op == Op::NotNull
                        ? !v.nullish()
                        : (v.is(Tag::Boolean) ? v.asBoolean() : truth(v)) == (i.op == Op::True))
                    branch(a);
                break;
            }
            case Op::CompareLocalsFalse: {
                auto t = code.localTests[b];
                const int offset = i.site == UINT16_MAX ? 0 : i.site;
                auto x = read(offset + t.left),
                     y = t.constant ? Value::number(program.numbers[t.right], heap) : read(offset + t.right);
                if (!truth(arithmetic(t.op, x, y, i.line)))
                    branch(a);
                break;
            }
            case Op::UpdateLocal:
            case Op::UpdateLocalDrop:
            case Op::UpdateGlobal:
            case Op::UpdateNamed:
            case Op::UpdateNamedDrop: {
                bool field = i.op == Op::UpdateNamed || i.op == Op::UpdateNamedDrop;
                auto base = field ? sp[-1] : Value{};
                auto delta = (b & 1) ? -1 : 1;
                if (field && base.is(Tag::Object) && base.object()->shape()) {
                    auto *o = base.object();
                    auto &site = plan.sites[i.site];
                    if (site.layout() != o->shape())
                        site.rememberReceiver(o->shape(), shapedOffset(o->shape(), a));
                    if (site.offset >= 0 && o->shape()->writable(unsigned(site.offset)) &&
                        o->elements[site.offset].is(Tag::Number)) {
                        auto old = o->elements[site.offset],
                             next = stepNumber(old, delta);
                        o->elements.edit(heap.allocationBudget())[site.offset] = next;
                        --sp;
                        if (i.op != Op::UpdateNamedDrop)
                            *sp++ = (b & 2) ? old : next;
                        break;
                    }
                }
                frame.line = i.line;
                Value v;
                if (field)
                    siteGet(base, a, plan.sites[i.site], frame, i.line, v);
                else
                    v = i.op == Op::UpdateGlobal ? readGlobalName(frame.env, a) : read(b / 4);
                auto old = v.is(Tag::Number) ? v : numeric(v);
                auto next = old.is(Tag::Number)
                                ? stepNumber(old, (b & 1) ? -1 : 1)
                                : stepBigInt(old, b & 1);
                if (field || i.op == Op::UpdateGlobal) {
                    struct Roots {
                        std::vector<Value> &pins;
                        size_t begin;
                        ~Roots() {
                            pins.resize(begin);
                        }
                    } roots{pins, pins.size()};
                    pins.push_back(old);
                    pins.push_back(next);
                    if (field) {
                        setNamed(base, a, next, code.strict);
                        --sp;
                    } else
                        writeGlobalName(frame.env, a, next, code.strict);
                } else
                    local[b / 4] = next;
                if (i.op != Op::UpdateNamedDrop && i.op != Op::UpdateLocalDrop)
                    *sp++ = (b & 2) ? old : next;
                break;
            }
            // Push the receiver before requesting its method. A getter can
            // re-enter the VM and replace the original local or property.
            case Op::StackInvokeLocal:
            case Op::StackInvokeNested:
            case Op::StackInvoke: {
                if (i.op == Op::StackInvokeNested) {
                    if (!siteGet(local[b], a, plan.sites[i.site], frame, i.line, *sp, escape))
                        return {};
                    ++ip;
                } else
                    *sp = local[b];
                ++sp;
                const auto &method = ip[-1];
                if (!siteGet(sp[-1], method.a, plan.sites[method.site], frame, method.line, *sp, escape))
                    return {};
                ++sp;
                if (i.op == Op::StackInvokeLocal)
                    *sp++ = local[(ip++)->b];
                ++ip;
                goto dispatchCall;
            }
            case Op::StackUpdateJump: {
                auto &slot = local[b / 4];
                if (!slot.is(Tag::Number))
                    frame.line = i.line;
                const auto value = slot.is(Tag::Number) ? slot : numeric(slot);
                slot = value.is(Tag::Number) ? stepNumber(value, (b & 1) ? -1 : 1) : stepBigInt(value, b & 1);
                branch((ip++)->a);
                break;
            }
            case Op::StackLoadCall:
                *sp++ = local[b];
                ++ip;
                [[fallthrough]];
            case Op::New:
            case Op::Call:
            case Op::CallDrop:
            case Op::TailCall: {
            dispatchCall:
                const auto &invoke = ip[-1];
                frame.line = invoke.line;
                auto *first = sp - invoke.a;
                auto target = first[-1], receiver = first[-2];
                std::span<const Value> actual(first, size_t(invoke.a));
                if (invoke.op == Op::Call || invoke.op == Op::CallDrop) {
                    if (auto value = primitiveCall(target, receiver, actual); !value.is(Tag::Empty)) {
                        sp = first - 2;
                        if (invoke.op == Op::Call)
                            *sp++ = value;
                        break;
                    }
                    if (invoke.op == Op::CallDrop && discardNativeCall(target, receiver, actual)) {
                        sp = first - 2;
                        break;
                    }
                }
                const Code *callee = nullptr;
                if (invoke.op != Op::New && target.is(Tag::Object) &&
                    target.object()->flavor == Flavor::Function && usesCurrentRealm(target.object()))
                    callee = &scriptBody(target.object());
                auto *direct = callee && callee->stackFrame ? target.object() : nullptr;
                if (invoke.op == Op::TailCall && direct && invoke.a <= int(forwarded.size())) {
                    std::copy(actual.begin(), actual.end(), forwarded.begin());
                    args = {forwarded.data(), size_t(invoke.a)};
                    fn = direct;
                    self = receiver;
                    goto nextFrame;
                }
                if (invoke.op == Op::TailCall) {
                    tail.fn = target;
                    tail.self = receiver;
                    tail.args.assign(actual.begin(), actual.end());
                    tail.pending = true;
                    return {};
                }
                Value result;
                if (invoke.op == Op::New) {
                    auto record = constructRecord(target, actual);
                    result = record ? *record : call(target, receiver, actual, true, escape);
                } else if (direct && protectedDepth <= 256) {
                    if (auto value = tryFieldMethod(*callee, receiver, actual))
                        result = *value;
                    else
                        result = runStackFrame(direct, receiver, actual, escape);
                    if (tail.pending) {
                        tail.pending = false;
                        auto f = tail.fn, that = tail.self;
                        std::vector<Value> rest;
                        rest.swap(tail.args);
                        result = call(f, that, rest, false, escape);
                    }
                } else if (callee && callee->reader) {
                    auto value = tryFieldReader(*callee, receiver, actual);
                    result = value ? *value : call(target, receiver, actual, false, escape);
                } else
                    result = call(target, receiver, actual, false, escape);
                if (escape && *escape) [[unlikely]]
                    return {};
                sp = first - 2;
                if (invoke.op != Op::CallDrop)
                    *sp++ = result;
                if (heap.collectionRequested() && !protectedDepth) [[unlikely]]
                    collect();
                break;
            }
            case Op::Return:
                return sp[-1];
            default:
                throw Error("invalid stack frame instruction");
            }
        }
    nextFrame:;
    }
}
} // namespace rockjs
