#include "runtime/object_payload.hpp"
#include "runtime/property_access.hpp"
#include "vm/agent.hpp"
#include "vm/plain_binary.hpp"
#include "vm/property_site.hpp"
#include "vm/primitive_call.hpp"
#include <cmath>

namespace rockjs {
Value Machine::runWindow(Object *function, Value self, std::span<const Value> args,
                         std::optional<Signal> *escape) {
    if (!checkNativeStack(escape)) [[unlikely]]
        return {};
    using W = WindowOp;
    size_t level = frames.size();
    if (level == frameStorage.size())
        frameStorage.emplace_back();
    Frame &frame = frameStorage[level];
    frames.push_back(&frame);
    struct Pop {
        std::vector<Frame *> &frames;
        ~Pop() {
            frames.pop_back();
        }
    } pop{frames};
    std::array<Value, 4> forwarded;
    for (;;) {
        checkAgentStop();
        auto &code = scriptBody(function);
        const auto &plan = *code.window;
        frame.code = function->functionIndex();
        frame.line = 1;
        frame.env = functionEnvironment(function);
        frame.function = obj(function);
        if (!code.strict && !self.is(Tag::Object))
            self = self.nullish() ? obj(global) : obj(toObject(self));
        frame.receiver = self;
        frame.handlers.clear();
        bool borrowed = code.needsArguments;
        frame.callRoots = borrowed ? args : std::span<const Value>{};
        frame.completion = {};
        int entry = 0;
        if (code.entryBranches)
            if (auto value = runEntryBranches(*code.entryBranches, self, args, entry); !value.is(Tag::Empty))
                return value;

        const auto window = frame.prepareFixedStack(plan.slots);
        Value *r = window.data();
        r[0] = {};
        if (plan.clearLocals)
            std::fill_n(r + 4, plan.locals, Value{});
        else
            for (int slot : code.varSlots)
                r[4 + slot] = {};
        if (code.argumentsSlot >= 0)
            r[4 + code.argumentsSlot] = {};
        r[1] = Value::null();
        r[2] = Value::boolean(false);
        r[3] = Value::boolean(true);
        for (size_t i = 0; i < std::min(args.size(), code.parameterSlots.size()); ++i)
            r[4 + code.parameterSlots[i]] = args[i];
        // A missing later formal may shadow an earlier actual of the same name.
        for (size_t i = args.size(); i < code.parameterSlots.size(); ++i)
            r[4 + code.parameterSlots[i]] = {};
        if (code.thisSlot >= 0)
            r[4 + code.thisSlot] = self;
        if (code.homeSlot >= 0)
            r[4 + code.homeSlot] = obj(payload<FunctionObject>(function).classState->home);
        if (borrowed)
            r[4 + code.argumentsSlot] = Value::empty();
        if (agent.eagerWeakRefs && !borrowed) [[unlikely]]
            releaseCopiedArguments(level, args);
        if (heap.due() && !protectedDepth)
            collect();

        auto fieldOffset = [&](Object *object, int key, const WindowSite &site) {
            auto *shape = object->shape();
            if (!shape)
                return -1;
            if (site.layout() != shape)
                site.rememberReceiver(shape, shapedOffset(shape, key));
            return int(site.offset);
        };
        auto writableField = [&](Value base, int key, const WindowSite &site) -> Value * {
            if (!base.is(Tag::Object))
                return nullptr;
            auto *object = base.object();
            const auto offset = fieldOffset(object, key, site);
            return offset >= 0 && object->shape()->writable(unsigned(offset))
                       ? &object->elements.edit(heap.allocationBudget())[offset] : nullptr;
        };
        auto compare = [&](Operator op, Value a, Value b, int position) {
            if (op == Operator::Instance)
                if (auto match = fastInstance(a, b))
                    return *match;
            if (op == Operator::StrictEq || op == Operator::StrictNe)
                return equal(a, b) != (op == Operator::StrictNe);
            if (op == Operator::Eq || op == Operator::Ne) {
                if (a.nullish() || b.nullish())
                    return equalsNullish(a.nullish() ? b : a) != (op == Operator::Ne);
                if (a.tag() == b.tag())
                    return equal(a, b) != (op == Operator::Ne);
            }
            if (a.plainNumber() && b.plainNumber()) {
                double x = a.asNumber(), y = b.asNumber();
                switch (op) {
                case Operator::Lt:
                    return x < y;
                case Operator::Gt:
                    return x > y;
                case Operator::Le:
                    return x <= y;
                case Operator::Ge:
                    return x >= y;
                default:
                    break;
                }
            }
            frame.line = position;
            return truth(binary(op, a, b));
        };
        auto increment = [&](Value input, int mode, int position) {
            Value old = input;
            if (!old.is(Tag::Number)) {
                frame.line = position;
                old = numeric(input);
            }
            Value next = old.is(Tag::BigInt)
                             ? stepBigInt(old, mode & 1)
                             : stepNumber(old, (mode & 1) ? -1 : 1);
            return std::pair{(mode & 2) ? old : next, next};
        };
        const auto *begin = plan.instructions.data(), *ip = begin + entry;
        auto branch = [&](int destination, const WindowInstruction &current) {
            if (destination <= &current - begin) {
                checkAgentStop();
                if (heap.due() && !protectedDepth)
                    collect();
            }
            ip = begin + destination;
        };
        // Publish instruction positions when execution can call script or raise an error.
        for (;;) {
            const auto &i = *ip++;
            if (stats) [[unlikely]] {
                ++stats->instructions;
                ++stats->registerInstructions;
            }
            // Empty is private to this frame: lexical TDZ slots are never lowered.
            // Moves may copy it. On first observable use replace every alias with
            // the same ordinary arguments object, before executing user code.
            if (borrowed) [[unlikely]] {
                auto virtualAt = [&](unsigned reg) { return r[reg].is(Tag::Empty); };
                if (i.op == W::GetField && virtualAt(i.x) && program.strings[i.argument] == "length") {
                    r[i.out] = Value::number(args.size());
                    continue;
                }
                if (i.op == W::GetIndex && virtualAt(i.x) && r[i.y].plainNumber()) {
                    double n = r[i.y].asNumber();
                    if (n >= 0 && n < double(args.size()) && std::trunc(n) == n) {
                        r[i.out] = args[size_t(n)];
                        continue;
                    }
                }
                bool observes = false;
                switch (i.op) {
                case W::Call:
                case W::Tail:
                case W::Construct:
                    observes = virtualAt(i.x) || virtualAt(i.y);
                    for (int j = 0; !observes && j < i.argument; ++j)
                        observes = virtualAt(i.z + j);
                    break;
                case W::SetIndex:
                    observes = virtualAt(i.z);
                    [[fallthrough]];
                case W::SetField:
                case W::GetIndex:
                case W::Binary:
                case W::CompareTrue:
                case W::CompareFalse:
                case W::WriteBinding:
                    observes |= virtualAt(i.y);
                    [[fallthrough]];
                case W::PutGlobal:
                case W::GetField:
                case W::Key:
                case W::Unary:
                case W::IfTrue:
                case W::IfFalse:
                case W::IfNotNull:
                case W::Return:
                case W::UpdateField:
                case W::UpdateLocal:
                    observes |= virtualAt(i.x);
                    break;
                default:
                    break;
                }
                if (observes) {
                    frame.line = i.line;
                    Value materialized = makeArguments(code, obj(function), nullptr, args);
                    for (auto &v : window)
                        if (v.is(Tag::Empty))
                            v = materialized;
                    borrowed = false;
                }
            }
            switch (i.op) {
            case W::Move:
                r[i.out] = r[i.x];
                break;
            case W::Number:
                r[i.out] = Value::number(program.numbers[i.argument], heap);
                break;
            case W::String:
                frame.line = i.line;
                r[i.out] = literal(i.argument);
                break;
            case W::Capture: {
                auto *e = frame.env;
                for (int d = 1; d < i.z; ++d)
                    e = e->parent;
                Value v = e->slots[i.argument];
                if (v.is(Tag::Empty)) {
                    frame.line = i.line;
                    uninitializedRead(e, i.argument);
                }
                r[i.out] = v;
                break;
            }
            case W::Global:
                if (!hasDynamicGlobals) {
                    if (const auto *entry = globalCache[i.argument]; entry && !entry->isAccessor()) {
                        r[i.out] = entry->data();
                        break;
                    }
                }
                frame.line = i.line;
                r[i.out] = readGlobalName(frame.env, i.argument);
                break;
            case W::ResolveGlobal:
                frame.line = i.line;
                r[i.out] = resolveGlobalReference(frame.env, i.argument);
                break;
            case W::ReadBinding:
                frame.line = i.line;
                r[i.out] = readAssignmentReference(r[i.x], i.argument, code.strict);
                break;
            case W::WriteBinding: {
                frame.line = i.line;
                auto value = r[i.y];
                writeAssignmentReference(r[i.x], i.argument, value, code.strict);
                r[i.out] = value;
                break;
            }
            case W::PutGlobal:
                frame.line = i.line;
                writeGlobalName(frame.env, i.argument, r[i.x], code.strict);
                break;
            case W::CopyFields: {
                const auto &next = ip[0], &store = ip[1];
                if (copyCachedFields(r[store.x], r[i.x], plan.sites[i.site], plan.sites[next.site],
                                     plan.sites[store.site], heap.allocationBudget(), r[i.out], r[next.out])) {
                    ip += 2;
                    break;
                }
                [[fallthrough]];
            }
            case W::GetFieldPair:
                if (!siteGet(r[i.x], i.argument, plan.sites[i.site], frame, i.line, r[i.out], escape)) [[unlikely]]
                    return {};
                {
                    const auto &next = *ip++;
                    if (!siteGet(r[next.x], next.argument, plan.sites[next.site], frame, next.line, r[next.out], escape))
                        return {};
                }
                break;
            case W::GetField: {
                if (!siteGet(r[i.x], i.argument, plan.sites[i.site], frame, i.line, r[i.out], escape)) [[unlikely]]
                    return {};
                break;
            }
            case W::SetField: {
                auto a = r[i.x], v = r[i.y];
                auto *slot = writableField(a, i.argument, plan.sites[i.site]);
                if (slot)
                    *slot = v;
                else {
                    frame.line = i.line;
                    setNamed(a, i.argument, v, code.strict);
                }
                break;
            }
            case W::Key: {
                frame.line = i.line;
                if (i.argument && r[i.y].nullish())
                    return typeError(rejectedIndex(r[i.y], r[i.x], KeyAccess(i.argument),
                                                   program.quickJSCompatibility), escape);
                auto v = r[i.x];
                if (v.is(Tag::Object))
                    v = primitive(v, "string");
                if (!v.is(Tag::Symbol) && !v.is(Tag::String) && !v.is(Tag::Number))
                    v = string(toString(v));
                r[i.out] = v;
                break;
            }
            case W::GetIndex: {
                frame.line = i.line;
                auto value = indexedData(r[i.x], r[i.y]);
                if (value.is(Tag::Empty))
                    value = getIndex(r[i.x], r[i.y], escape);
                if (escape && *escape) [[unlikely]]
                    return {};
                r[i.out] = value;
                break;
            }
            case W::SetIndex:
                frame.line = i.line;
                setIndex(r[i.x], r[i.y], r[i.z], code.strict);
                break;
            case W::Unary:
                frame.line = i.line;
                r[i.out] = unary(Operator(i.argument), r[i.x]);
                break;
            case W::Binary: {
                auto a = r[i.x], b = r[i.y];
                if (i.argument >= int(Operator::Eq) && i.argument <= int(Operator::Ge))
                    r[i.out] = Value::boolean(compare(Operator(i.argument), a, b, i.line));
                else if (i.argument < int(Operator::Eq) && a.plainNumber() && b.plainNumber())
                    r[i.out] = plainBinary(Operator(i.argument), a, b);
                else {
                    frame.line = i.line;
                    r[i.out] = binary(Operator(i.argument), a, b);
                }
                break;
            }
            // Advance ip after each successful read. ip[-1] then names
            // the operation whose source position and operands apply.
            case W::ReadBranch:
                if (!siteGet(r[i.x], i.argument, plan.sites[i.site], frame, i.line, r[i.out], escape)) [[unlikely]]
                    return {};
                ++ip;
                [[fallthrough]];
            case W::CompareTrue:
            case W::CompareFalse: {
                const auto &test = ip[-1];
                if (compare(Operator(test.z), r[test.x], r[test.y], test.line) != (test.op == W::CompareTrue))
                    break;
                [[fallthrough]];
            }
            case W::Jump:
                branch(ip[-1].argument, ip[-1]);
                break;
            case W::IfTrue:
            case W::IfFalse:
            case W::IfNotNull: {
                bool taken =
                    i.op == W::IfNotNull ? !r[i.x].nullish() : truth(r[i.x]) == (i.op == W::IfTrue);
                if (taken)
                    branch(i.argument, i);
                break;
            }
            case W::UpdateLocal:
            case W::UpdateGlobal:
            case W::UpdateField: {
                Value base = r[i.x];
                Value *slot = nullptr;
                if (i.op == W::UpdateLocal)
                    slot = &r[i.x];
                else if (i.op == W::UpdateField)
                    slot = writableField(base, i.argument, plan.sites[i.site]);
                if (!slot)
                    frame.line = i.line;
                auto current = slot                      ? *slot
                             : i.op == W::UpdateGlobal ? readGlobalName(frame.env, i.argument)
                                                       : getNamed(base, i.argument);
                auto [result, next] = increment(current, i.y, i.line);
                // Numeric conversion can invoke user code and replace the shape or descriptor.
                if (slot && i.op == W::UpdateField)
                    slot = writableField(base, i.argument, plan.sites[i.site]);
                if (slot)
                    *slot = next;
                else {
                    frame.line = i.line;
                    struct Pins {
                        std::vector<Value> &p;
                        size_t size;
                        ~Pins() {
                            p.resize(size);
                        }
                    } keep{pins, pins.size()};
                    pins.push_back(result);
                    pins.push_back(next);
                    if (i.op == W::UpdateGlobal)
                        writeGlobalName(frame.env, i.argument, next, code.strict);
                    else
                        setNamed(base, i.argument, next, code.strict);
                }
                if (i.out)
                    r[i.out] = result;
                break;
            }
            case W::PairInvoke:
                if (!siteGet(r[i.x], i.argument, plan.sites[i.site], frame, i.line, r[i.out], escape)) [[unlikely]]
                    return {};
                ++ip;
                [[fallthrough]];
            case W::ReadInvoke: {
                const auto &read = ip[-1];
                if (!siteGet(r[read.x], read.argument, plan.sites[read.site], frame, read.line, r[read.out], escape))
                    return {};
                ++ip;
                [[fallthrough]];
            }
            case W::Call:
            case W::Tail:
            case W::Construct: {
                // The call instruction owns the live register count, even
                // when a branch entered after one of the reads.
                const auto &invoke = ip[-1];
                frame.line = invoke.line;
                auto target = r[invoke.y], receiver = r[invoke.x];
                std::span<const Value> actual(r + invoke.z, size_t(invoke.argument));
                if (invoke.op == W::Call) {
                    if (auto value = primitiveCall(target, receiver, actual); !value.is(Tag::Empty)) {
                        if (invoke.out)
                            r[invoke.out] = value;
                        break;
                    }
                    if (!invoke.out && discardNativeCall(target, receiver, actual))
                        break;
                }
                const Code *callee = nullptr;
                if (invoke.op != W::Construct && target.is(Tag::Object) &&
                    target.object()->flavor == Flavor::Function && usesCurrentRealm(target.object()))
                    callee = &scriptBody(target.object());
                auto *direct = callee && callee->window ? target.object() : nullptr;
                if (invoke.op == W::Tail) {
                    if (direct && actual.size() <= forwarded.size()) {
                        std::copy(actual.begin(), actual.end(), forwarded.begin());
                        args = std::span<const Value>(forwarded).first(actual.size());
                        self = receiver;
                        function = direct;
                        goto nextFunction;
                    }
                    tail.fn = target;
                    tail.self = receiver;
                    tail.args.assign(actual.begin(), actual.end());
                    tail.pending = true;
                    return {};
                }
                struct CallRoots {
                    Frame &frame;
                    CallRoots(Frame &frame, uint8_t slots) : frame(frame) { frame.windowCallSlots = slots; }
                    ~CallRoots() { frame.windowCallSlots = 0; }
                } callRoots{frame, invoke.traceSlots};
                Value v;
                if (direct && frames.size() <= 256 && protectedDepth <= 256) {
                    if (auto value = tryFieldMethod(*callee, receiver, actual))
                        v = *value;
                    else
                        v = runWindow(direct, receiver, actual, escape);
                    if (tail.pending) {
                        // A direct child can tail-call a bound function, a native, or a
                        // script outside this tier. Finish its trampoline before resuming.
                        tail.pending = false;
                        auto callee = tail.fn, that = tail.self;
                        std::vector<Value> rest;
                        rest.swap(tail.args);
                        v = call(callee, that, rest, false, escape);
                    }
                } else if (callee && callee->reader) {
                    auto value = tryFieldReader(*callee, receiver, actual);
                    v = value ? *value : call(target, receiver, actual, false, escape);
                } else if (invoke.op == W::Construct) {
                    auto record = constructRecord(target, actual);
                    v = record ? *record : call(target, receiver, actual, true, escape);
                } else
                    v = call(target, receiver, actual, false, escape);
                if (escape && *escape) [[unlikely]]
                    return {};
                if (invoke.out)
                    r[invoke.out] = v;
                if (heap.collectionRequested() && !protectedDepth) [[unlikely]]
                    collect();
                break;
            }
            case W::Return:
                return r[i.x];
            }
        }
    nextFunction:;
    }
}
} // namespace rockjs
