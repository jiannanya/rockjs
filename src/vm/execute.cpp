#include "rockjs/engine.hpp"
#include "frontend/lexer.hpp"
#include "runtime/property_access.hpp"
#include "vm/agent.hpp"
#include "vm/dispatch.hpp"
#include "vm/machine.hpp"
#include "vm/modules.hpp"
#include "vm/protected_call.hpp"
#include <algorithm>
#include <cmath>
#include <tuple>
#include <unordered_set>

namespace rockjs {
// Optimized builds keep one switch. At -O0 each case's temporaries and ASan
// red zones otherwise occupy every active JS frame. Keep frequent operations
// inline and run other groups in short-lived native frames on a second pass.
// A break completes this instruction. A return, including JS undefined, must
// exit the interpreter. A miss proceeds to the next switch.
#if ROCKJS_SPLIT_DISPATCH
#define ROCKJS_OUTLINE(name)                                                           \
    default: goto try_##name;                                                          \
    }                                                                                  \
    continue;                                                                          \
    try_##name:                                                                        \
    if (outlined) {                                                                    \
        auto outcome = Outcome::Return;                                                \
        auto value = [&]() -> Value {                                                  \
            switch (ins.op) {
#define ROCKJS_END_OUTLINE                                                             \
            default:                                                                   \
                outcome = Outcome::Miss;                                               \
                return {};                                                             \
            }                                                                          \
            outcome = Outcome::Next;                                                   \
            return {};                                                                 \
        }();                                                                           \
        if (outcome == Outcome::Return)                                                \
            return value;                                                              \
        if (outcome == Outcome::Next)                                                  \
            continue;                                                                  \
    }                                                                                  \
    switch (ins.op) {
#else
#define ROCKJS_OUTLINE(name)
#define ROCKJS_END_OUTLINE
#endif

Value Machine::execute(int id, Env *env, bool construct, Value function, Value receiver, int ip,
                       Continuation *state, std::optional<Signal> *escape) {
    checkAgentStop();
    // Check before entering the large dispatch frame. With instrumentation
    // its locals alone can consume the space reserved for exception handling.
    if ((frames.size() >= stackProbeDepth || protectedDepth >= int(stackProbeDepth)) &&
        agent.stackBudget.threadHeadroom(StackBudget::Probe::BeforeDispatch) == StackBudget::Headroom::Exhausted) [[unlikely]] {
        stackOverflow(escape);
        return {};
    }
    return executeInstructions(id, env, construct, function, receiver, ip, state, escape);
}

[[gnu::noinline]]
Value Machine::executeInstructions(int id, Env *env, bool construct, Value function, Value receiver,
                                   int ip, Continuation *state, std::optional<Signal> *escape) {
    // Account for the actual frame when enforcing the embedder's stack budget.
    if (!checkNativeStack(escape)) [[unlikely]]
        return {};
    auto &c = program.functions[id];
    // An encoding alongside executable instructions belongs to a first
    // invocation. Pin it in this frame so recursive calls use the active
    // instructions. The next independent call unpacks permanently.
    std::unique_ptr<uint8_t[]> cold;
    if (c.packedInstructions) {
        if (c.instructions.empty())
            unpackInstructions(c);
        else
            cold = std::move(c.packedInstructions);
    }
    if (c.genericRegistersPending) {
        prepareRegisters(program, c);
        c.genericRegistersPending = false;
    }
    if (c.registerWarmup && !--c.registerWarmup)
        lowerRegisters(program, c);
    size_t level = frames.size();
    if (frameStorage.size() == level)
        frameStorage.emplace_back();
    auto &frame = frameStorage[level];
    frame.code = id;
    frame.line = 1;
    frame.env = env;
    frame.callRoots = {};
    frame.function = function;
    frame.receiver = receiver;
    frame.resetStack();
    frame.stack.reserve(32);
    frame.completion = {};
    frame.handlers.clear();
    Pause prior = Pause::Initial;
    if (state) {
        prior = state->pause;
        if (prior != Pause::Initial)
            state->restore(frame);
        state->pause = Pause::Running;
    }
    frames.push_back(&frame);
    struct Guard {
        std::vector<Frame *> &f;
        Frame &frame;
        Code &code;
        std::unique_ptr<uint8_t[]> &cold;
        ~Guard() {
            // Recursive entry can install register instructions. Never
            // restore old packed opcodes on top of a newly lowered plan.
            if (cold && !code.registers) {
                code.packedInstructions = std::move(cold);
                packInstructions(code);
            }
            frame.reusableBlock = nullptr;
            f.pop_back();
        }
    } guard{frames, frame, c, cold};
    auto &stack = frame.stack;
    auto &handlers = frame.handlers;
    auto &line = frame.line;
    auto pop = [&]() {
        auto v = stack.back();
        stack.pop_back();
        return v;
    };
    auto scope = [&](int depth) {
        auto *e = frame.env;
        while (depth-- > 0)
            e = e->parent;
        return e;
    };
    auto bump = [&](Value v, int flags) {
        Value old = numeric(v);
        auto next = old.is(Tag::BigInt) ? stepBigInt(old, flags & 1)
                                        : stepNumber(old, (flags & 1) ? -1 : 1);
        return std::pair{flags & 2 ? old : next, next};
    };
    auto prepareKey = [&](Value key) {
        if (key.is(Tag::Object))
            key = primitive(key, "string");
        if (!key.is(Tag::Symbol) && !key.is(Tag::String) && !key.is(Tag::Number))
            key = string(toString(key));
        return key;
    };
    auto transfer = [&](Completion action) -> std::optional<Value> {
        while (int(handlers.size()) > action.limit) {
            auto h = handlers.back();
            handlers.pop_back();
            if (h.op == Op::IteratorGuard) {
                auto *it = stack[h.height - 1].object();
                stack.push_back(action.result);
                try {
                    finishIterator(it);
                } catch (Signal reason) {
                    if (action.kind != Transfer::Throw)
                        action = {Transfer::Throw, reason.value, reason.line};
                }
                stack.pop_back();
                continue;
            }
            if (h.op == Op::Resume)
                continue;
            if (h.op == Op::Handler && action.kind != Transfer::Throw)
                continue;
            frame.env = h.env;
            stack.resize(h.height);
            ip = h.ip;
            if (h.op == Op::Finally) {
                h.op = Op::Resume;
                h.saved = action;
                h.prior = frame.completion;
                handlers.push_back(h);
            } else
                stack.push_back(action.result);
            return {};
        }
        if (action.kind == Transfer::Throw) {
            Signal exception{action.result, action.line};
            if (escape) {
                *escape = exception;
                return Value{};
            }
            throw exception;
        }
        if (action.kind == Transfer::Return)
            return action.result;
        ip = action.ip;
        frame.env = action.dest;
        return {};
    };
    // Publish abrupt outcomes directly when a bytecode caller can handle them.
    // Calls through runtime helpers continue to unwind through their C++ scopes.
    auto exceptionTarget = [&](std::optional<Signal> &reported) {
        return escape || !handlers.empty() || !stackProbeDepth ? &reported : nullptr;
    };
    if (state && prior != Pause::Initial && prior != Pause::Delegating) {
        if (state->resumeKind != ResumeKind::Next) {
            auto kind = state->resumeKind == ResumeKind::Throw ? Transfer::Throw : Transfer::Return;
            if (auto result = transfer({kind, state->input, currentLine()}))
                return *result;
        } else if (prior != Pause::Start)
            stack.push_back(state->input);
    }
    for (;;) {
        try {
            while (true) {
                checkAgentStop();
                if (heap.due() && !protectedDepth) [[unlikely]] {
                    // Let a local assignment replace the old value before
                    // tracing it. Otherwise refreshing a large dataset keeps
                    // two generations alive until the following collection.
                    auto discardsRoot = [&] {
                        const auto &next = c.instructions[ip];
                        if (next.op == Op::Pop)
                            return true;
                        if (next.op != Op::StoreDrop && next.op != Op::Store)
                            return false;
                        auto *env = scope(next.a);
                        return !env->slots[next.b].is(Tag::Empty) &&
                               !program.layouts[env->layout].isConstant(next.b);
                    };
                    if (heap.collectionRequested() || heap.allocationBudget().gcThreshold() ||
                        !discardsRoot())
                        collect();
                }
                auto ins = c.instructions[ip++];
                if (stats) [[unlikely]]
                    ++stats->instructions;
                line = ins.line;
                if (ins.op == Op::Register) {
                    auto &reg = c.registers[ins.a];
                    if (stats) [[unlikely]]
                        ++stats->registerInstructions;
                    if (ins.b) {
                        const auto left = reg.inputs[0];
                        Value v;
                        if (left.kind == SourceKind::Local)
                            v = frame.env->slots[left.slot];
                        else {
                            auto receiver = frame.env->slots[left.depth];
                            auto *field = receiver.is(Tag::Object)
                                              ? siteDataField(receiver.object(), left.slot, reg.field)
                                              : nullptr;
                            v = field ? *field : Value::empty();
                        }
                        if (!v.is(Tag::Empty)) {
                            auto path = RegisterPath(ins.b);
                            if (path == RegisterPath::WriteField) {
                                if (writeRegisterField(reg, frame.env, v)) {
                                    ip = reg.next;
                                    continue;
                                }
                            } else if (path == RegisterPath::FieldStore) {
                                int slot = reg.resultIndex;
                                if (reg.result == ResultKind::Init ||
                                    (!frame.env->slots[slot].is(Tag::Empty) &&
                                     !program.layouts[frame.env->layout].isConstant(slot))) {
                                    frame.env->slots[slot] = v;
                                    ip = reg.next;
                                    continue;
                                }
                            } else if (path == RegisterPath::NumericFieldTest) {
                                if (auto match = compareRegisterField(reg, frame.env, v)) {
                                    ip = *match == (reg.result == ResultKind::IfTrue) ? reg.resultIndex
                                                                                      : reg.next;
                                    continue;
                                }
                            } else if (path == RegisterPath::InstanceTest) {
                                auto *ctor =
                                    hasDynamicGlobals ? nullptr : cachedGlobal(reg.inputs[1].slot);
                                if (ctor && !ctor->isAccessor()) {
                                    if (auto test = fastInstance(v, ctor->data())) {
                                        ip = *test == (reg.result == ResultKind::IfTrue) ? reg.resultIndex
                                                                                         : reg.next;
                                        continue;
                                    }
                                }
                            } else {
                                bool match;
                                if (path == RegisterPath::NullTest) {
                                    auto op = Operator(reg.argument);
                                    match = op == Operator::Eq || op == Operator::Ne ? equalsNullish(v)
                                                                                     : v.is(Tag::Null);
                                    if (op == Operator::Ne || op == Operator::StrictNe)
                                        match = !match;
                                } else
                                    match = truth(v);
                                ip = match == (reg.result == ResultKind::IfTrue) ? reg.resultIndex : reg.next;
                                continue;
                            }
                        }
                    } else {
                        std::optional<Signal> reported;
                        if (executeRegister(reg, frame, ip, construct, exceptionTarget(reported))) {
                            if (reported) [[unlikely]] {
                                if (auto result = transfer({Transfer::Throw, reported->value, reported->line}))
                                    return *result;
                            } else if (ip < 0)
                                return frame.completion;
                            continue;
                        }
                    }
                    if (stats) [[unlikely]]
                        ++stats->guardMisses;
                    ins = reg.original;
                    line = ins.line;
                    if (++reg.misses == 8)
                        c.instructions[ip - 1] = ins;
                }
                int a = ins.a, b = ins.b;
#if ROCKJS_SPLIT_DISPATCH
                enum class Outcome { Miss, Next, Return };
                bool outlined = false;
            dispatch:
#endif
                switch (ins.op) {
                case Op::Register:
                    error("InternalError", "nested register instruction");
                case Op::Undefined:
                    stack.emplace_back();
                    break;
                case Op::Null:
                    stack.push_back(Value::null());
                    break;
                case Op::Boolean:
                    stack.push_back(Value::boolean(a));
                    break;
                case Op::Number:
                    stack.push_back(Value::number(program.numbers[a], heap));
                    break;
                case Op::Regex: {
                    auto &literal = program.patterns[a];
                    if (!literal.code) [[unlikely]] {
                        literal.code = std::make_shared<Regex>(literal.pattern, literal.flags,
                                                               agent.quickJSCompatibility);
                        std::u16string().swap(literal.pattern);
                        literal.flags.clear();
                    }
                    stack.push_back(regexObject(literal.code));
                    break;
                }
                case Op::BigInt: {
                    auto [it, fresh] = bigConstants.try_emplace(a);
                    if (fresh)
                        it->second = big(*BigInt::parse(program.strings[a]));
                    stack.push_back(it->second);
                    break;
                }
                case Op::BigIntBitSlice: {
                    auto input = stack.back();
                    if (!input.is(Tag::BigInt))
                        input = numeric(input);
                    if (!input.is(Tag::BigInt))
                        error("TypeError", "mixed BigInt and Number operands");
                    stack.back() = bigWord(input.big().shiftedWord(unsigned(a)) & uint32_t(b));
                    break;
                }
                case Op::String:
                    stack.push_back(literal(a));
                    break;
                case Op::Pop:
                    pop();
                    break;
                case Op::Dup:
                    stack.push_back(stack[stack.size() - 1 - a]);
                    break;
                case Op::Dup2: {
                    auto x = stack[stack.size() - 2], y = stack.back();
                    stack.push_back(x);
                    stack.push_back(y);
                    break;
                }
                case Op::Slide: {
                    auto v = pop();
                    stack.resize(stack.size() - a);
                    stack.push_back(v);
                    break;
                }
                case Op::Load: {
                    auto *e = scope(a);
                    auto v = e->slots[b];
                    if (v.is(Tag::Empty))
                        uninitializedRead(e, b);
                    stack.push_back(v);
                    break;
                }
                case Op::StoreDrop:
                case Op::InitDrop:
                case Op::Store:
                case Op::Init: {
                    auto *e = scope(a);
                    auto &slot = e->slots[b];
                    if (ins.op == Op::Store || ins.op == Op::StoreDrop) {
                        auto &layout = program.layouts[e->layout];
                        if (slot.is(Tag::Empty))
                            uninitializedWrite(layout, b);
                        if (layout.isConstant(b) && (c.strict || b != layout.functionName))
                            bindingError(BindingFailure::ReadOnly, layout.nameAt(b));
                        if (!layout.isConstant(b))
                            slot = stack.back();
                    } else
                        slot = stack.back();
                    if (ins.op == Op::StoreDrop || ins.op == Op::InitDrop)
                        pop();
                    break;
                }
                ROCKJS_OUTLINE(bindings)
                case Op::Global:
                    stack.push_back(readGlobalName(frame.env, a));
                    break;
                case Op::TypeGlobal: {
                    auto &name = program.strings[a];
                    auto v = hasDynamicGlobals ? readRuntimeBinding(frame.env, a) : std::nullopt;
                    stack.push_back(unary(Operator::Typeof, v ? *v : get(obj(global), name)));
                    break;
                }
                case Op::PutGlobalDrop:
                    writeGlobalName(frame.env, a, stack.back(), c.strict);
                    pop();
                    break;
                case Op::PutGlobal:
                    writeGlobalName(frame.env, a, stack.back(), c.strict);
                    break;
                case Op::DeclareAnnexVar: {
                    auto &name = program.strings[a];
                    auto *env = c.evalCode ? frame.env->parent : frame.env;
                    bool allowed = true;
                    for (; env; env = env->parent) {
                        const auto &layout = program.layouts[env->layout];
                        for (int slot : layout.lexicalDeclarations)
                            if (layout.nameAt(slot) == a)
                                allowed = false;
                        if (env->varScope)
                            break;
                    }
                    if (c.evalCode && program.quickJSCompatibility)
                        env = variableEnvironment(frame.env->parent, a);
                    if (allowed && env && !env->globalScope) {
                        if (evalDeclarationSlot(env, a) < 0) {
                            auto &binding = env->dynamicBinding(name);
                            if (c.evalCode && program.quickJSCompatibility)
                                binding = {};
                            hasDynamicGlobals = true;
                        }
                    } else if (allowed && findScriptBinding(a).env)
                        allowed = false;
                    else if (allowed && !global->dictionary()->fields.contains(name)) {
                        allowed = global->extensible;
                        if (allowed)
                            global->define(name, {}, true, true, c.evalCode);
                    }
                    stack.push_back(Value::boolean(allowed));
                    break;
                }
                case Op::StoreAnnexVar: {
                    auto value = pop();
                    auto *env = variableEnvironment(scope(b), c.evalCode ? a : -1);
                    if (env && !env->globalScope) {
                        const int slot = evalDeclarationSlot(env, a);
                        if (slot >= 0)
                            env->slots[slot] = value;
                        else
                            env->dynamicBinding(program.strings[a]) = value;
                    } else
                        set(obj(global), program.strings[a], value, false);
                    break;
                }
                case Op::DeclareEval:
                    declareEvalBinding(frame.env->parent, a, b != 0);
                    break;
                case Op::InitializeEvalFunction:
                    initializeEvalFunction(frame.env->parent, a, stack.back(), b != 0);
                    break;
                case Op::Swap:
                    std::iter_swap(stack.end() - 1, stack.end() - 2);
                    break;
                case Op::EnterWith: {
                    auto *object = toObject(pop());
                    frame.env = heap.make<ObjectEnv>(frame.env, a, object);
                    break;
                }
                case Op::ResolveBinding:
                    stack.push_back(b == int(BindingResolution::Global)
                                        ? resolveGlobalReference(frame.env, a)
                                        : resolveBinding(frame.env, a, b == int(BindingResolution::WithWrite), c.strict));
                    break;
                case Op::ReadBinding:
                    stack.back() = readAssignmentReference(stack.back(), a, c.strict);
                    break;
                case Op::MethodBinding:
                case Op::TypeBinding: {
                    auto &ref = payload<ReferenceObject>(stack.back().object());
                    auto value = readBinding(ref, c.strict, ins.op == Op::TypeBinding);
                    if (ins.op == Op::MethodBinding) {
                        stack.back() =
                            ref.kind == BindingReference::Kind::With ? obj(ref.base) : Value{};
                        stack.push_back(value);
                    } else
                        stack.back() =
                            ins.op == Op::TypeBinding ? unary(Operator::Typeof, value) : value;
                    break;
                }
                case Op::WriteBinding: {
                    const auto value = stack.back();
                    writeAssignmentReference(stack[stack.size() - 2], a, value, c.strict);
                    stack.pop_back();
                    stack.back() = value;
                    break;
                }
                case Op::UpdateBinding: {
                    auto &ref = payload<ReferenceObject>(stack.back().object());
                    auto [result, next] = bump(readBinding(ref, c.strict), a);
                    // A second lookup or a setter may enter JS and collect.
                    // Keep both numbers alive through that call.
                    const auto at = stack.size() - 1;
                    stack.push_back(result);
                    stack.push_back(next);
                    if (b)
                        stack[at] = resolveBinding(frame.env, ref.name, false, c.strict);
                    writeBinding(payload<ReferenceObject>(stack[at].object()), next, c.strict);
                    stack.resize(at + 1);
                    stack.back() = result;
                    break;
                }
                case Op::DeleteBinding:
                    stack.back() =
                        Value::boolean(deleteBinding(payload<ReferenceObject>(stack.back().object())));
                    break;
                ROCKJS_END_OUTLINE
                case Op::Enter: {
                    const auto entry = ScopeEntry(b);
                    if (entry == ScopeEntry::ReusableBlock && frame.reusableBlock && frame.reusableBlock->layout == a) {
                        auto *block = std::exchange(frame.reusableBlock, nullptr);
                        block->parent = frame.env;
                        frame.env = block;
                    } else {
                        frame.env = heap.makeEnvironment(frame.env, a, program.layouts[a].bindingCount());
                        frame.env->varScope = entry == ScopeEntry::Variable;
                    }
                    break;
                }
                case Op::Leave: {
                    auto *block = frame.env;
                    frame.env = block->parent;
                    if (a && !block->retainedByClosure && !block->dynamic) {
                        // A completed block no longer roots the values of that execution.
                        std::ranges::fill(block->slots, Value::empty());
                        block->parent = nullptr;
                        frame.reusableBlock = block;
                    }
                    break;
                }
                case Op::CloneScope: {
                    auto *old = frame.env;
                    // The active frame can reuse an iteration scope until a closure retains it.
                    if (!old->retainedByClosure)
                        break;
                    frame.env = heap.makeEnvironment(old->parent, old->layout, old->slots.size());
                    std::copy(old->slots.begin(), old->slots.end(), frame.env->slots.begin());
                    break;
                }
                ROCKJS_OUTLINE(classes)
                case Op::Function: {
                    auto value = closure(a, frame.env);
                    if (b) {
                        value.object()->define("name", functionNameFromKey(stack.back()), false, false, true);
                        stack.back() = value;
                    } else
                        stack.push_back(value);
                    break;
                }
                case Op::ImportLoad: {
                    int module = program.layouts[scope(a)->layout].module;
                    stack.push_back(modules->read(*this, *modules->imported(module, b)));
                    break;
                }
                case Op::ImportMeta:
                    stack.push_back(modules->importMeta(*this, c.origin));
                    break;
                case Op::ImportCall: {
                    const int argc = a & importArgumentMask;
                    auto start = stack.size() - argc;
                    const auto phase = a & sourceImportFlag ? ModulePhase::Source
                                     : a & deferredImportFlag ? ModulePhase::Deferred
                                                               : ModulePhase::Evaluation;
                    auto result = importModule(stack[start], argc == 2 ? stack[start + 1] : Value{}, b,
                                               phase);
                    stack.resize(start);
                    stack.push_back(result);
                    break;
                }
                case Op::GeneratorStart:
                case Op::Yield:
                case Op::Await: {
                    auto result = ins.op == Op::GeneratorStart ? Value{} : pop();
                    state->suspend(frame, ip,
                                   ins.op == Op::GeneratorStart ? Pause::Start
                                   : ins.op == Op::Yield        ? Pause::Yield
                                                                : Pause::Await);
                    return result;
                }
                case Op::Delegate: {
                    ProtectedCall guard(protectedDepth);
                    auto step = advanceDelegate(state, state->delegate ? Value{} : pop());
                    if (step.kind == DelegateStep::Kind::Suspend) {
                        state->suspend(frame, ip - 1, Pause::Delegating);
                        return step.value;
                    }
                    if (step.kind == DelegateStep::Kind::Return) {
                        if (auto result = transfer({Transfer::Return, step.value, line}))
                            return *result;
                    } else
                        stack.push_back(step.value);
                    break;
                }
                case Op::CloseIterator: {
                    ProtectedCall guard(protectedDepth);
                    auto result = recordCall(pop().object(), ResumeKind::Return, {}, false);
                    if (result.is(Tag::Empty))
                        ip = a;
                    else
                        stack.push_back(result);
                    break;
                }
                case Op::CheckIterResult:
                    if (!pop().is(Tag::Object))
                        error("TypeError", "iterator return produced a primitive");
                    break;
                case Op::RethrowClose: {
                    auto reason = pop();
                    if (handlers.empty() || handlers.back().saved.kind != Transfer::Throw)
                        throw Signal{reason, currentLine()};
                    break;
                }
                case Op::AsyncNext: {
                    ProtectedCall guard(protectedDepth);
                    stack.back() = recordCall(stack.back().object(), ResumeKind::Next, {}, false);
                    break;
                }
                case Op::IteratorResult: {
                    auto r = stack.back();
                    if (!r.is(Tag::Object))
                        error("TypeError", "iterator result must be an object");
                    if (truth(get(r, "done"))) {
                        // In QuickJS mode the terminal value getter runs
                        // before control reaches the normal close site.
                        if (program.quickJSCompatibility)
                            get(r, "value");
                        pop();
                        ip = a;
                    } else
                        stack.back() = get(r, "value");
                    break;
                }
                case Op::PrivateSymbol: {
                    Value v = symbol(utf16(program.strings[a]));
                    static_cast<Symbol *>(v.cell())->privateName = true;
                    stack.push_back(v);
                    break;
                }
                case Op::ClassStart: {
                    ProtectedCall guard(protectedDepth);
                    Value ctor = pop();
                    Value parent = pop();
                    createClass(parent, ctor, a, b, b < 0 ? stack.back() : Value{});
                    stack.push_back(ctor);
                    break;
                }
                case Op::ClassMember: {
                    ProtectedCall guard(protectedDepth);
                    auto fn = pop();
                    auto key = pop();
                    addClassMember(stack.back(), key, fn, ClassMemberKind(a), ins.b);
                    break;
                }
                case Op::ClassFinish: {
                    ProtectedCall guard(protectedDepth);
                    initializeClass(stack.back(), stack.back(), true);
                    break;
                }
                case Op::SuperBase: {
                    auto &home = stack[stack.size() - 2];
                    auto *base = home.object()->prototype;
                    home = base ? obj(base) : Value::null();
                    break;
                }
                case Op::SuperGet:
                case Op::SuperUpdate:
                case Op::SuperSet: {
                    ProtectedCall guard(protectedDepth);
                    bool read = ins.op == Op::SuperGet;
                    Value value = ins.op == Op::SuperSet ? pop() : Value{};
                    auto size = stack.size();
                    auto base = stack[size - 2], receiver = stack[size - 3];
                    if (read && ins.b == 1)
                        error("ReferenceError", "cannot delete super property");
                    if (!base.is(Tag::Object))
                        error("TypeError", "null super prototype");
                    if (read && ins.b == 2)
                        stack.back() = prepareKey(stack.back());
                    auto key = propertyKey(stack.back());
                    if (!(read && ins.b == 2))
                        stack.resize(size - 3);
                    if (ins.op != Op::SuperSet)
                        value = getFrom(base.object(), key, receiver);
                    if (!read) {
                        Value result = value;
                        if (ins.op == Op::SuperUpdate)
                            std::tie(result, value) = bump(value, a);
                        if (!setFrom(base.object(), key, value, receiver) && c.strict)
                            error("TypeError", "super assignment failed");
                        value = result;
                    } else if (a)
                        stack.push_back(receiver);
                    stack.push_back(value);
                    break;
                }
                case Op::SuperConstructor: {
                    auto *parent = stack.back().object()->prototype;
                    stack.back() = parent ? obj(parent) : Value{};
                    break;
                }
                case Op::SuperConstruct: {
                    ProtectedCall guard(protectedDepth);
                    auto args = pop();
                    auto target = pop();
                    auto parent = pop();
                    auto ctor = pop();
                    if (!constructible(parent))
                        error("TypeError", "invalid super constructor");
                    Value instance =
                        constructWithTarget(parent, target.object(), args.object()->elements.view());
                    auto *scope = frame.env;
                    for (int depth = a; depth; --depth)
                        scope = scope->parent;
                    if (!scope->slots[ins.b].is(Tag::Empty))
                        error("ReferenceError", "super constructor already called");
                    scope->slots[ins.b] = instance;
                    initializeClass(ctor, instance, false);
                    stack.push_back(instance);
                    break;
                }
                ROCKJS_END_OUTLINE
                case Op::Array:
                    stack.push_back(array());
                    break;
                case Op::TemplateObject:
                    stack.push_back(templateObject(a));
                    break;
                case Op::ConstantArray:
                    stack.push_back(makeConstantArray(a));
                    break;
                case Op::PackedArray:
                case Op::ShapedLiteral: {
                    size_t count = ins.op == Op::PackedArray ? a : b;
                    auto values = std::span<const Value>(stack).last(count);
                    auto result =
                        ins.op == Op::PackedArray ? array(values) : makeObjectLiteral(a, values);
                    stack.resize(stack.size() - count);
                    stack.push_back(result);
                    break;
                }
                ROCKJS_OUTLINE(iteration)
                case Op::Object:
                    stack.push_back(obj(plain(objectProto)));
                    break;
                case Op::Hole:
                    ++stack.back().object()->length;
                    break;
                case Op::Append: {
                    auto v = pop();
                    auto *o = stack.back().object();
                    element(o, o->length, v);
                    break;
                }
                case Op::ToString:
                    stack.back() = stringValue(stack.back());
                    break;
                case Op::Iterate: {
                    Value target = stack.back();
                    if (a) {
                        stack.back() = obj(a == 2 ? iteratorRecord(target, true)
                                                 : b ? spreadIterator(target) : iterator(target));
                        break;
                    }
                    pop();
                    auto *it = make(Flavor::Iterator, objectProto);
                    auto &state = payload<IteratorObject>(it);
                    state.enumeration = std::make_unique<PropertyEnumeration>();
                    auto &enumeration = *state.enumeration;
                    enumeration.snapshot = true;
                    state.target = target;
                    if (target.is(Tag::String))
                        for (size_t j = 0; j < target.stringCell()->length; ++j)
                            enumeration.names.push_back(std::to_string(j));
                    else if (target.is(Tag::Object)) {
                        for (auto *o = target.object(); o; o = o->prototype) {
                            if (program.quickJSCompatibility || o->flavor == Flavor::Proxy ||
                                (o->shape() && o->shape()->nonEnumerable)) {
                                enumeration.current = target.object();
                                enumeration.snapshot = false;
                                break;
                            }
                        }
                        if (!enumeration.snapshot) {
                            stack.push_back(obj(it));
                            break;
                        }
                        std::unordered_set<std::string> visited;
                        for (auto *o = target.object(); o; o = o->prototype) {
                            for (auto &k : keys(o))
                                if (visited.insert(k).second)
                                    enumeration.names.push_back(std::move(k));
                            for (auto *entry : o->properties().order)
                                visited.insert(entry->first);
                            if (o->flavor == Flavor::Array)
                                visited.insert("length");
                        }
                    }
                    stack.push_back(obj(it));
                    break;
                }
                ROCKJS_END_OUTLINE
                case Op::Next:
                case Op::NextValue: {
                    auto *it = stack.back().object();
                    Value v;
                    bool more;
                    try {
                        more = advance(it, v);
                    } catch (Signal &) {
                        // A failed iterator step marks this pattern's iterator record done.
                        if (ins.op == Op::NextValue)
                            handlers.pop_back();
                        throw;
                    }
                    pop();
                    if (!more && ins.op == Op::Next)
                        ip = a;
                    else
                        stack.push_back(v);
                    break;
                }
                ROCKJS_OUTLINE(spread)
                case Op::RestValues:
                case Op::ArraySpread: {
                    auto *it = pop().object();
                    auto out = ins.op == Op::RestValues ? array() : stack.back();
                    Value v;
                    ProtectedCall guard(protectedDepth);
                    try {
                        while (advance(it, v))
                            element(out.object(), out.object()->length, v);
                    } catch (...) {
                        if (ins.op == Op::RestValues)
                            handlers.pop_back();
                        else if (agent.quickJSCompatibility)
                            closeAfterThrow(it);
                        throw;
                    }
                    if (ins.op == Op::RestValues)
                        stack.push_back(out);
                    break;
                }
                case Op::ObjectSpread:
                    copyProperties(stack[stack.size() - 2].object(), stack.back(), {});
                    pop();
                    break;
                case Op::RestObject: {
                    auto index = stack.size() - a - b - 1;
                    auto *dest = plain(objectProto);
                    stack.push_back(obj(dest));
                    copyProperties(dest, stack[index],
                                   std::span<const Value>(stack).subspan(index + 1, a));
                    break;
                }
                case Op::Rotate: {
                    auto k = pop(), base = pop(), v = pop();
                    stack.push_back(base);
                    stack.push_back(k);
                    stack.push_back(v);
                    break;
                }
                case Op::Defined:
                    if (pop().tag() != Tag::Undefined)
                        ip = a;
                    break;
                case Op::RequireObject:
                    if (stack.back().nullish())
                        error("TypeError", "cannot destructure null or undefined");
                    break;
                case Op::Key: {
                    if (a && stack[stack.size() - 2].nullish())
                        error("TypeError", rejectedIndex(stack[stack.size() - 2], stack.back(), KeyAccess(a),
                                                         program.quickJSCompatibility));
                    stack.back() = prepareKey(stack.back());
                    break;
                }
                ROCKJS_END_OUTLINE
                case Op::LocalGetNamed:
                case Op::LocalGetMethod: {
                    auto receiver = frame.env->slots[b];
                    if (receiver.is(Tag::Empty)) {
                        line = c.fusedReadPosition(ip - 1, 0, line);
                        uninitializedRead(frame.env, b);
                    }
                    stack.push_back(receiver);
                    std::optional<Signal> reported;
                    auto val = getNamed(receiver, a, exceptionTarget(reported));
                    if (reported) [[unlikely]] {
                        if (auto result = transfer({Transfer::Throw, reported->value, reported->line}))
                            return *result;
                        break;
                    }
                    if (ins.op == Op::LocalGetNamed)
                        stack.back() = val;
                    else
                        stack.push_back(val);
                    break;
                }
                ROCKJS_OUTLINE(properties)
                case Op::GetNamed:
                case Op::GetMethodNamed: {
                    std::optional<Signal> reported;
                    auto v = getNamed(stack.back(), a, exceptionTarget(reported));
                    if (reported) [[unlikely]] {
                        if (auto result = transfer({Transfer::Throw, reported->value, reported->line}))
                            return *result;
                        break;
                    }
                    if (ins.op == Op::GetNamed)
                        stack.back() = v;
                    else
                        stack.push_back(v);
                    break;
                }
                case Op::SetNamedDrop:
                case Op::SetNamed: {
                    auto v = stack.back();
                    setNamed(stack[stack.size() - 2], a, v, c.strict);
                    pop();
                    if (ins.op == Op::SetNamedDrop)
                        pop();
                    else
                        stack.back() = v;
                    break;
                }
                case Op::IndexLocals: {
                    auto receiver = frame.env->slots[a], key = frame.env->slots[b];
                    if (receiver.is(Tag::Empty) || key.is(Tag::Empty)) {
                        line = c.fusedReadPosition(ip - 1, receiver.is(Tag::Empty) ? 0 : 1, line);
                        uninitializedRead(frame.env, receiver.is(Tag::Empty) ? a : b);
                    }
                    if (auto value = indexedData(receiver, key); !value.is(Tag::Empty)) {
                        stack.push_back(value);
                        break;
                    }
                    stack.push_back(receiver);
                    stack.push_back(key);
                    std::optional<Signal> reported;
                    auto value = getIndex(receiver, key, exceptionTarget(reported));
                    if (reported) [[unlikely]] {
                        if (auto result = transfer({Transfer::Throw, reported->value, reported->line}))
                            return *result;
                        break;
                    }
                    pop();
                    stack.back() = value;
                    break;
                }
                case Op::Get:
                case Op::GetMethod: {
                    auto receiver = stack[stack.size() - 2];
                    if (auto value = indexedData(receiver, stack.back()); !value.is(Tag::Empty)) {
                        if (ins.op == Op::Get)
                            pop();
                        stack.back() = value;
                        break;
                    }
                    std::optional<Signal> reported;
                    auto v = getIndex(receiver, stack.back(), exceptionTarget(reported));
                    if (reported) [[unlikely]] {
                        if (auto result = transfer({Transfer::Throw, reported->value, reported->line}))
                            return *result;
                        break;
                    }
                    stack.resize(stack.size() - 2);
                    if (ins.op == Op::GetMethod)
                        stack.push_back(receiver);
                    stack.push_back(v);
                    break;
                }
                case Op::LiteralPrototype: {
                    auto proto = pop();
                    if (proto.is(Tag::Null) || proto.is(Tag::Object))
                        stack.back().object()->prototype =
                            proto.is(Tag::Null) ? nullptr : proto.object();
                    break;
                }
                case Op::DefineNamed: {
                    auto value = pop();
                    defineNamed(stack.back().object(), a, value);
                    break;
                }
                case Op::Define: {
                    auto v = pop();
                    auto key = pop();
                    auto k = propertyKey(key);
                    auto *o = stack.back().object();
                    auto function = ObjectLiteralFunction(b);
                    if (function == ObjectLiteralFunction::Method)
                        installHome(o, key, v,
                                    a == 1   ? ClassMemberKind::Getter
                                    : a == 2 ? ClassMemberKind::Setter
                                             : ClassMemberKind::Method);
                    else if (function == ObjectLiteralFunction::InferName)
                        v.object()->define("name", functionNameFromKey(key), false, false, true);
                    if (!a)
                        o->define(k, v);
                    else {
                        o->materializeProperties();
                        if (!o->properties().fields.contains(k) ||
                            !o->ensureProperties().fields[k].isAccessor())
                            o->define(k, {});
                        auto &d = o->ensureProperties().fields[k];
                        d.setAccessor(true);
                        d.writable = false;
                        (a == 1 ? d.getter() : d.setter()) = v;
                    }
                    break;
                }
                case Op::SetDrop:
                case Op::Set: {
                    auto v = stack.back();
                    auto base = stack[stack.size() - 3];
                    setIndex(base, stack[stack.size() - 2], v, c.strict);
                    stack.resize(stack.size() - 2);
                    if (ins.op == Op::SetDrop)
                        pop();
                    else
                        stack.back() = v;
                    break;
                }
                case Op::Delete:
                case Op::DeleteDrop: {
                    const auto deleted = eraseIndex(stack[stack.size() - 2], stack.back(), c.strict);
                    stack.resize(stack.size() - 2);
                    if (ins.op == Op::Delete)
                        stack.push_back(Value::boolean(deleted));
                    break;
                }
                case Op::DeleteNamed:
                case Op::DeleteNamedDrop: {
                    auto base = stack.back();
                    if (base.nullish())
                        error("TypeError", program.quickJSCompatibility ? "cannot convert to object"
                                                                       : "cannot access property of null or undefined");
                    if (ins.op == Op::DeleteNamedDrop && size_t(ip + 1) < c.instructions.size() &&
                        c.instructions[ip + 1].op == Op::DeleteNamedDrop) {
                        if (int consumed = eraseFieldRun(base, a, c, ip, frame.env)) {
                            ip += consumed;
                            pop();
                            break;
                        }
                    }
                    const bool deleted = erase(base, program.strings[a], c.strict, a);
                    if (ins.op == Op::DeleteNamed)
                        stack.back() = Value::boolean(deleted);
                    else
                        pop();
                    break;
                }
                case Op::DateRoundTrip: {
                    const auto first = stack.size() - 4;
                    auto fast = dateRoundTrip(stack[first + 1], stack[first + 3], stack[first + 2]);
                    Value value;
                    if (fast) {
                        value = *fast;
                    } else {
                        line = a;
                        stack[first + 2] = call(stack[first + 3], stack[first + 2], {});
                        line = ins.line;
                        if (b && !construct) {
                            tail.fn = stack[first + 1];
                            tail.self = stack[first];
                            tail.args.assign(1, stack[first + 2]);
                            tail.pending = true;
                            return {};
                        }
                        value = call(stack[first + 1], stack[first],
                                     std::span<const Value>(stack).subspan(first + 2, 1));
                    }
                    if (b)
                        return value;
                    stack.resize(first);
                    stack.push_back(value);
                    break;
                }
                case Op::BigIntWidthNumber: {
                    const auto first = stack.size() - 6;
                    auto fast = bigIntWidthNumber(stack[first + 1], stack[first + 3],
                                                  stack[first + 4], stack[first + 5]);
                    Value value;
                    if (fast)
                        value = *fast;
                    else {
                        stack[first + 2] = call(stack[first + 3], stack[first + 2],
                                                std::span<const Value>(stack).subspan(first + 4, 2));
                        if (a && !construct) {
                            tail.fn = stack[first + 1];
                            tail.self = stack[first];
                            tail.args.assign(1, stack[first + 2]);
                            tail.pending = true;
                            return {};
                        }
                        value = call(stack[first + 1], stack[first],
                                     std::span<const Value>(stack).subspan(first + 2, 1));
                    }
                    if (a)
                        return value;
                    stack.resize(first);
                    stack.push_back(value);
                    break;
                }
                ROCKJS_END_OUTLINE
                case Op::CallList:
                case Op::TailCall:
                case Op::EvalCall:
                case Op::CallDrop:
                case Op::Call:
                case Op::New: {
                    bool list = ins.op == Op::CallList;
                    Op operation = list ? Op(a) : ins.op;
                    size_t first = stack.size() - (list ? 1 : a) - 2;
                    auto args = list ? stack.back().object()->elements.view()
                                     : std::span<const Value>(stack).subspan(first + 2);
                    if (list && args.size() > maxApplyArguments)
                        error("RangeError", "too many arguments in function call");
                    auto target = stack[first + 1];
                    if (operation == Op::CallDrop && discardNativeCall(target, stack[first], args)) {
                        stack.resize(first);
                        break;
                    }
                    auto *callee = operation == Op::EvalCall && target.is(Tag::Object) ? target.object() : nullptr;
                    const bool direct = callee && callee->flavor == Flavor::Native &&
                                        callee->functionIndex() == int(Native::Eval) && usesCurrentRealm(callee);
                    if (operation == Op::EvalCall && b && !direct)
                        operation = Op::TailCall;
                    if (operation == Op::TailCall && !construct) {
                        tail.fn = stack[first + 1];
                        tail.self = stack[first];
                        tail.args.assign(args.begin(), args.end());
                        tail.pending = true;
                        return {};
                    }
                    std::optional<Signal> reported;
                    auto v = direct
                                 ? evaluate(args.empty() ? Value{} : args[0], frame.env, c.strict, c.origin)
                                 : call(stack[first + 1], stack[first], args, operation == Op::New,
                                        exceptionTarget(reported));
                    if (reported) [[unlikely]] {
                        if (auto result = transfer({Transfer::Throw, reported->value, reported->line}))
                            return *result;
                        break;
                    }
                    if (operation == Op::TailCall)
                        return v;
                    stack.resize(first);
                    if (operation != Op::CallDrop)
                        stack.push_back(v);
                    break;
                }
                ROCKJS_OUTLINE(completion)
                case Op::ResetCompletion:
                    frame.completion = {};
                    break;
                case Op::Completion:
                    frame.completion = pop();
                    break;
                case Op::Return: {
                    auto v = a ? frame.completion : pop();
                    if (handlers.empty())
                        return v;
                    if (auto result = transfer({Transfer::Return, v, line}))
                        return *result;
                    break;
                }
                case Op::Throw:
                    if (auto result = transfer({Transfer::Throw, pop(), currentLine()}))
                        return *result;
                    break;
                case Op::JumpOut: {
                    auto plan = program.exits[b];
                    transfer({Transfer::Jump, {}, line, a, plan.handlers, scope(plan.environments)});
                    break;
                }
                case Op::Resume: {
                    auto h = handlers.back();
                    handlers.pop_back();
                    frame.completion = h.prior;
                    if (auto v = transfer(h.saved))
                        return *v;
                    break;
                }
                case Op::AddResource:
                    addScopeResource(frame.env->slots[a], stack.back(), b);
                    break;
                case Op::DisposeResources:
                    disposeScope(frame.env->slots[a], handlers.back().saved);
                    break;
                case Op::DisposeNext:
                    if (auto await = disposeScope(frame.env->slots[b], handlers.back().saved))
                        stack.push_back(*await);
                    else
                        ip = a;
                    break;
                case Op::DisposalError:
                    recordDisposalError(handlers.back().saved, pop());
                    break;
                case Op::IteratorGuard:
                ROCKJS_END_OUTLINE
                case Op::Finally:
                case Op::Handler:
                    handlers.push_back({ins.op, a, frame.env, stack.size() - size_t(b)});
                    break;
                case Op::EndHandler:
                    handlers.pop_back();
                    break;
                case Op::GeneratorSum:
                    if (runGeneratorSum(program.enumerableSums[b], frame.env, stack.back().object())) {
                        pop();
                        ip = a;
                    }
                    break;
                case Op::EnumerableSum:
                    if (runEnumerableSum(program.enumerableSums[b], frame.env, stack.back())) {
                        pop();
                        ip = a;
                    }
                    break;
                case Op::FinishIterator: {
                    finishIterator(stack.back().object());
                    pop();
                    break;
                }
                case Op::Pattern:
                    if (applyPattern(program.bindingPatterns[b], frame.env, stack.back())) {
                        pop();
                        ip = a;
                    }
                    break;
                ROCKJS_OUTLINE(loops)
                case Op::InitializeFields:
                    if (initializeLiteralFields(program.fieldInitializations[b], frame.env))
                        ip = a;
                    break;
                case Op::CollectionLoop:
                    if (!stopAgent && runCollectionLoop(program.collectionLoops[b], frame.env))
                        ip = a;
                    break;
                case Op::IndexedLoop:
                    if (!stopAgent && runIndexedLoop(program.indexedLoops[b], frame.env))
                        ip = a;
                    break;
                case Op::IndexedPresence:
                    if (!stopAgent && runIndexedPresence(program.indexedPresence[b], frame.env))
                        ip = a;
                    break;
                case Op::OrderedScan:
                    if (runOrderedScan(program.orderedScans[b], frame.env))
                        ip = a;
                    break;
                case Op::NumericLoop:
                    if (!stopAgent && runNumericLoop(program.numericLoops[b], frame.env))
                        ip = a;
                    break;
                case Op::CountLoop: {
                    const auto &plan = program.counts[b];
                    auto &index = scope(plan.index.depth)->slots[plan.index.slot];
                    auto bound = plan.limit.depth < 0 ? Value::constant(plan.fixedLimit)
                                                      : scope(plan.limit.depth)->slots[plan.limit.slot];
                    if (!index.is(Tag::Number) || !bound.is(Tag::Number) ||
                        !(std::abs(index.asNumber()) <= 0x1p52) ||
                        index.asNumber() != std::trunc(index.asNumber()) ||
                        !(std::abs(bound.asNumber()) <= 0x1p52))
                        break;
                    double pos = plan.direction * index.asNumber(),
                           limit = plan.direction * bound.asNumber();
                    double stop = plan.inclusive ? std::floor(limit) + 1 : std::ceil(limit);
                    if (pos < stop && plan.discardedMethod >= 0 &&
                        !canSkipDiscardedMethod(frame.env, plan.callReceiver, plan.discardedMethod))
                        break;
                    if (plan.truncateArray.slot >= 0 && pos < stop) {
                        auto *slot = loopBinding(frame.env, plan.truncateArray);
                        double last = -stop;
                        if (!slot || !slot->is(Tag::Object) || slot->object()->flavor != Flavor::Array ||
                            last < 0 || index.asNumber() - 1 > UINT32_MAX)
                            break;
                        auto *o = slot->object();
                        if (o->indexedFields || o->dictionary())
                            break;
                        auto len = uint32_t(last);
                        if (o->elements.size() > len)
                            o->elements.resize(heap.allocationBudget(), len);
                        o->length = len;
                    }
                    if (plan.stepInTest) {
                        double tested = pos + (plan.postfix ? 0 : 1);
                        double finalIndex = tested < stop
                                                ? plan.direction * (stop + (plan.postfix ? 1 : 0))
                                                : index.asNumber() + plan.direction;
                        index = steppedNumber(index, finalIndex == 0 ? 0 : finalIndex);
                    } else if (pos < stop)
                        index = steppedNumber(index, stop == 0 ? 0 : plan.direction * stop);
                    ip = a;
                    break;
                }
                case Op::StringRepeatLoop:
                case Op::RangeSum: {
                    const auto &plan = program.reductions[b];
                    auto slot = [&](Location loc) -> Value & {
                        return scope(loc.depth)->slots[loc.slot];
                    };
                    auto &index = slot(plan.index);
                    auto &total = slot(plan.total);
                    auto bound =
                        plan.limit.depth < 0 ? Value::constant(plan.fixedLimit) : slot(plan.limit);
                    if (!index.is(Tag::Number) || !bound.is(Tag::Number))
                        break;
                    const double first = index.asNumber(), end = plan.inclusive
                                                                     ? std::floor(bound.asNumber()) + 1
                                                                     : std::ceil(bound.asNumber());
                    if (ins.op == Op::StringRepeatLoop) {
                        if (!total.is(Tag::String) ||
                            !(std::abs(first) <= INT32_MAX && std::abs(end) <= INT32_MAX) ||
                            std::trunc(first) != first)
                            break;
                        if (first >= end) {
                            ip = a;
                            break;
                        }
                        auto piece = plan.piece.depth < 0 ? literal(plan.piece.slot) : slot(plan.piece);
                        if (!piece.is(Tag::String))
                            break;
                        auto count = uint64_t(end - first);
                        if (total.stringCell()->length > String::maxLength ||
                            count * piece.stringCell()->length >
                                String::maxLength - total.stringCell()->length)
                            break;
                        Value *previous = plan.previous.depth >= 0 ? &slot(plan.previous) : nullptr;
                        if (previous && previous->is(Tag::Empty))
                            break;
                        auto unit = piece;
                        if (previous)
                            --count;
                        while (count) {
                            if (count & 1)
                                total =
                                    plan.prepend ? concatenate(piece, total) : concatenate(total, piece);
                            count >>= 1;
                            if (count)
                                piece = concatenate(piece, piece);
                        }
                        if (previous) {
                            *previous = total;
                            total = plan.prepend ? concatenate(unit, total) : concatenate(total, unit);
                        }
                        index = steppedNumber(index, end == 0 ? 0 : end);
                        ip = a;
                        break;
                    }
                    if (!total.is(Tag::Number))
                        break;
                    if (!(first >= INT32_MIN && first <= INT32_MAX && end >= INT32_MIN &&
                          end <= INT32_MAX) ||
                        first != std::trunc(first) ||
                        !(total.asNumber() >= -9007199254740991. &&
                          total.asNumber() <= 9007199254740991.) ||
                        total.asNumber() != std::trunc(total.asNumber()) ||
                        (total.asNumber() == 0 && std::signbit(total.asNumber())) ||
                        (first == 0 && std::signbit(first)))
                        break;
                    if (first >= end) {
                        ip = a;
                        break;
                    }
                    const int64_t count = int64_t(end - first);
                    // This bound covers every individual addition, including a run crossing zero.
                    if (count * std::max(std::abs(first), std::abs(end - 1)) >
                        9007199254740991. - std::abs(total.asNumber()))
                        break;
                    const int64_t delta = count * (int64_t(first) + int64_t(end) - 1) / 2;
                    const double sum = total.asNumber() + double(delta);
                    // In a run crossing zero, the sum can leave int32 range
                    // and then return. Its minimum occurs just before zero.
                    if (program.quickJSCompatibility &&
                        (!total.integerOperand() || !index.integerOperand() ||
                         (first < 0 && end > 0 && total.asNumber() + first * (1 - first) / 2 < INT32_MIN)))
                        total = Value::floating(sum, heap);
                    else
                        total = Value::number(sum, heap);
                    index = steppedNumber(index, end);
                    ip = a;
                    break;
                }
                ROCKJS_END_OUTLINE
                case Op::Jump:
                    if (c.registerWarmup && a < ip && !--c.registerWarmup)
                        lowerRegisters(program, c);
                    ip = a;
                    break;
                ROCKJS_OUTLINE(branches)
                case Op::False:
                    if (!truth(pop()))
                        ip = a;
                    break;
                case Op::True:
                    if (truth(pop()))
                        ip = a;
                    break;
                case Op::OptionalGuard:
                    if (stack.back().nullish()) {
                        stack.resize(stack.size() - b);
                        ip = a;
                    }
                    break;
                case Op::NotNull:
                    if (!pop().nullish())
                        ip = a;
                    break;
                case Op::Unary:
                    stack.back() = unary(Operator(a), stack.back());
                    break;
                ROCKJS_END_OUTLINE
                case Op::CompareLocalsFalse: {
                    auto t = c.localTests[b];
                    auto x = frame.env->slots[t.left];
                    auto y =
                        t.constant ? Value::number(program.numbers[t.right], heap) : frame.env->slots[t.right];
                    if (x.is(Tag::Empty) || y.is(Tag::Empty)) {
                        line = c.fusedReadPosition(ip - 1, x.is(Tag::Empty) ? 0 : 1, line);
                        uninitializedRead(frame.env, x.is(Tag::Empty) ? t.left : t.right);
                    }
                    bool match;
                    if (x.plainNumber() && y.plainNumber())
                        match = t.op == Operator::Lt   ? x.asNumber() < y.asNumber()
                                : t.op == Operator::Le ? x.asNumber() <= y.asNumber()
                                : t.op == Operator::Gt ? x.asNumber() > y.asNumber()
                                                       : x.asNumber() >= y.asNumber();
                    else {
                        stack.push_back(x);
                        stack.push_back(y);
                        match = truth(binary(t.op, x, y));
                        pop();
                        pop();
                    }
                    if (!match)
                        ip = a;
                    break;
                }
                ROCKJS_OUTLINE(arithmetic)
                case Op::BinaryLocal:
                case Op::BinaryConstant: {
                    auto right = ins.op == Op::BinaryLocal ? frame.env->slots[b]
                                                           : Value::number(program.numbers[b], heap);
                    if (right.is(Tag::Empty)) {
                        line = c.fusedReadPosition(ip - 1, 0, line);
                        uninitializedRead(frame.env, b);
                    }
                    auto left = stack.back();
                    if (left.plainNumber() && right.plainNumber() && Operator(a) <= Operator::Ushr)
                        stack.back() = numberBinary(Operator(a), left, right);
                    else if (Operator(a) == Operator::Plus && left.is(Tag::String) &&
                             (right.is(Tag::String) || right.is(Tag::Number)))
                        stack.back() = addString(left, right, c, ip);
                    else {
                        stack.push_back(right);
                        auto result = binary(Operator(a), left, right);
                        pop();
                        stack.back() = result;
                    }
                    break;
                }
                ROCKJS_END_OUTLINE
                case Op::Add:
                case Op::Subtract:
                case Op::Multiply:
                case Op::Divide: {
                    auto &left = stack[stack.size() - 2];
                    auto right = stack.back();
                    if (!program.quickJSCompatibility && left.plainNumber() && right.plainNumber()) {
                        switch (ins.op) {
                        case Op::Add:
                            left = Value::number(left.asNumber() + (right.asNumber()), heap);
                            break;
                        case Op::Subtract:
                            left = Value::number(left.asNumber() - (right.asNumber()), heap);
                            break;
                        case Op::Multiply:
                            left = Value::number(left.asNumber() * (right.asNumber()), heap);
                            break;
                        default:
                            left = Value::number(left.asNumber() / (right.asNumber()), heap);
                            break;
                        }
                        pop();
                        break;
                    }
                    auto value = ins.op == Op::Add && left.is(Tag::String) &&
                                         (right.is(Tag::String) || right.is(Tag::Number))
                                     ? addString(left, right, c, ip)
                                     : binary(Operator(a), left, right);
                    pop();
                    stack.back() = value;
                    break;
                }
                ROCKJS_OUTLINE(updates)
                case Op::Binary: {
                    auto v = binary(Operator(a), stack[stack.size() - 2], stack.back());
                    pop();
                    stack.back() = v;
                    break;
                }
                case Op::Bump: {
                    auto [result, next] = bump(pop(), a);
                    stack.push_back(result);
                    stack.push_back(next);
                    break;
                }
                case Op::UpdateLocalDrop:
                case Op::UpdateLocal: {
                    auto *e = scope(a);
                    int index = b / 4;
                    auto &slot = e->slots[index];
                    if (slot.is(Tag::Empty))
                        uninitializedRead(e, index);
                    Value result, next;
                    if (slot.is(Tag::Number)) {
                        next = stepNumber(slot, (b & 1) ? -1 : 1);
                        result = b & 2 ? slot : next;
                    } else {
                        auto updated = bump(slot, b);
                        result = updated.first;
                        next = updated.second;
                    }
                    auto &layout = program.layouts[e->layout];
                    if (layout.isConstant(index) && (c.strict || index != layout.functionName))
                        bindingError(BindingFailure::ReadOnly, layout.nameAt(index));
                    if (!layout.isConstant(index))
                        slot = next;
                    if (ins.op == Op::UpdateLocal)
                        stack.push_back(result);
                    break;
                }
                case Op::UpdateGlobal: {
                    auto [result, next] = bump(readGlobalName(frame.env, a), b);
                    writeGlobalName(frame.env, a, next, c.strict);
                    stack.push_back(result);
                    break;
                }
                case Op::UpdateNamed:
                case Op::UpdateNamedDrop: {
                    Value base = stack.back();
                    auto *slot =
                        base.is(Tag::Object) ? writableDataField(base.object(), a) : nullptr;
                    Value result;
                    if (slot && slot->is(Tag::Number)) {
                        Value old = *slot;
                        *slot = stepNumber(*slot, (b & 1) ? -1 : 1);
                        result = b & 2 ? old : *slot;
                    } else {
                        auto [converted, next] = bump(getNamed(base, a), b);
                        stack.push_back(converted);
                        setNamed(base, a, next, c.strict);
                        result = pop();
                    }
                    if (ins.op == Op::UpdateNamedDrop)
                        pop();
                    else
                        stack.back() = result;
                    break;
                }
                case Op::UpdateMember: {
                    auto k = propertyKey(stack.back());
                    auto base = stack[stack.size() - 2];
                    auto [result, next] = bump(get(base, k), a);
                    stack.back() = result;
                    set(base, k, next, c.strict);
                    pop();
                    stack.back() = result;
                    break;
                }
                ROCKJS_END_OUTLINE
                default:
#if ROCKJS_SPLIT_DISPATCH
                    if (!outlined) {
                        outlined = true;
                        goto dispatch;
                    }
#endif
                    throw Error("invalid internal opcode");
                }
            }
        } catch (Signal &s) {
            if (handlers.empty() && !escape)
                throw;
            if (auto result = transfer({Transfer::Throw, s.value, s.line}))
                return *result;
        }
    }
}
} // namespace rockjs
