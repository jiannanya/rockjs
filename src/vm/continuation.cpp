#include "rockjs/engine.hpp"
#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <cmath>
#include <utility>

namespace rockjs {
namespace {
using N = Native;
struct Pin {
    std::vector<Value> &roots;
    size_t size;
    Pin(std::vector<Value> &r, Value v) : roots(r), size(r.size()) {
        roots.push_back(v);
    }
    ~Pin() {
        roots.resize(size);
    }
};
} // namespace
void Continuation::trace(Marker &m) {
    Object::trace(m);
    m.mark(saved.env);
    m.mark(saved.function);
    m.mark(saved.receiver);
    m.mark(saved.completion);
    for (auto v : saved.stack)
        m.mark(v);
    for (auto &h : saved.handlers) {
        m.mark(h.env);
        m.mark(h.prior);
        m.mark(h.saved.result);
        m.mark(h.saved.dest);
    }
    m.mark(input);
    m.mark(delegate);
    for (auto &r : requests) {
        m.mark(r.value);
        m.mark(r.capability.promise);
        m.mark(r.capability.resolve);
        m.mark(r.capability.reject);
    }
}
void Continuation::suspend(Frame &f, int next, Pause why) {
    pc = next;
    pause = why;
    saved.env = f.env;
    saved.completion = f.completion;
    saved.stack.swap(f.stack);
    saved.handlers.swap(f.handlers);
}
void Continuation::restore(Frame &f) {
    f.env = saved.env;
    f.completion = saved.completion;
    saved.stack.swap(f.stack);
    saved.handlers.swap(f.handlers);
}
void Continuation::finish() {
    pause = Pause::Done;
    range.reset();
    saved = {};
    input = {};
    delegate = nullptr;
}
void Machine::configureResumable(Object *fn, const Code &c) {
    if (!generatorProto)
        installGenerators();
    if (c.async && !promisePrototype)
        globalInitializers.load(IntrinsicFamily::Promise);
    payload<FunctionObject>(fn).constructible = false;
    fn->prototype = c.generator ? (c.async ? asyncGeneratorFnProto : generatorFnProto) : asyncFnProto;
    if (c.generator)
        fn->define("prototype", obj(plain(c.async ? asyncGeneratorProto : generatorProto)), false, true,
                   false);
}
Value Machine::iteratorResult(Value value, bool done) {
    auto *r = plain(objectProto);
    r->define("value", value);
    r->define("done", Value::boolean(done));
    return obj(r);
}
Value Machine::startResumable(Object *fn, Env *env, Value self, bool wrapScriptResult) {
    auto &c = program.functions[fn->functionIndex()];
    Object *prototype = c.async ? asyncGeneratorProto : generatorProto;
    auto *s = heap.make<Continuation>(prototype, bool(c.async), bool(c.generator));
    Pin pin(pins, obj(s));
    s->saved.env = env;
    s->saved.function = obj(fn);
    s->saved.receiver = self;
    s->wrapScriptResult = wrapScriptResult;
    if (!c.generator) {
        auto cap = newPromiseCapability(promiseConstructor);
        s->requests.push_back({ResumeKind::Next, {}, cap});
        s->busy = true;
        runAsync(s, ResumeKind::Next, {});
        return cap.promise;
    }
    // Parameter initializers run before the generator's prototype is selected.
    resumeContinuation(s, ResumeKind::Next, {});
    auto p = get(obj(fn), "prototype");
    if (p.is(Tag::Object))
        s->prototype = p.object();
    if (c.generatorRange) {
        auto &plan = *c.generatorRange;
        auto input = [&](GeneratorRangePlan::Input v) {
            return v.parameter < 0 ? Value::number(v.literal, heap) : env->slots[v.parameter];
        };
        auto valid = [](Value v) {
            return v.is(Tag::Number) && std::abs(v.asNumber()) < 9007199254740991. &&
                   std::trunc(v.asNumber()) == v.asNumber();
        };
        auto start = input(plan.start), bound = input(plan.bound);
        if (valid(start) && valid(bound) && (!program.quickJSCompatibility || start.integerOperand()))
            s->range = Continuation::Range{start.asNumber(),
                                           bound.asNumber() + (plan.inclusive ? plan.direction : 0),
                                           plan.direction};
    }
    return obj(s);
}
Value Machine::resumeContinuation(Continuation *s, ResumeKind kind, Value value) {
    if (s->pause == Pause::Running)
        error("TypeError", "generator is already running");
    if (s->pause == Pause::Done || (s->pause == Pause::Start && kind != ResumeKind::Next)) {
        s->finish();
        if (kind == ResumeKind::Throw)
            throw Signal{value, currentLine()};
        return kind == ResumeKind::Return ? value : Value{};
    }
    if (s->range) {
        auto &r = *s->range;
        if (kind == ResumeKind::Next && r.more()) {
            double current = r.cursor;
            r.cursor += r.direction;
            s->pause = Pause::Yield;
            return Value::number(current, heap);
        }
        s->finish();
        if (kind == ResumeKind::Throw)
            throw Signal{value, currentLine()};
        return kind == ResumeKind::Return ? value : Value{};
    }
    s->resumeKind = kind;
    s->input = value;
    auto &f = s->saved;
    try {
        auto result =
            execute(f.function.object()->functionIndex(), f.env, false, f.function, f.receiver, s->pc, s);
        if (s->pause == Pause::Running)
            s->finish();
        return result;
    } catch (...) {
        s->finish();
        throw;
    }
}
void Machine::observePromise(Value promise, PromiseReaction reaction) {
    auto *p = static_cast<PromiseObject *>(promise.object());
    p->handled = true;
    if (p->rejectionId)
        pendingRejections.erase(p->rejectionId);
    if (p->state == PromiseObject::State::Pending)
        p->reactions.push_back(reaction);
    else
        queueReaction(*p, reaction);
}
void Machine::awaitValue(Continuation *s, Value v, AwaitAction action) {
    auto promise = promiseResolve(promiseConstructor, v);
    auto *ctx = heap.makeEnvironment(nullptr, -1, 2);
    ctx->setSlots({obj(s), Value::number(int(action))});
    observePromise(
        promise,
        {promiseFunction(N::AwaitFulfilled, ctx, 1), promiseFunction(N::AwaitRejected, ctx, 1), {}});
}
void Machine::closeAfterRejection(Value it) {
    // IteratorClose preserves the original throw completion, including when return throws.
    try {
        auto close = get(it, "return");
        if (!close.nullish())
            call(close, it, {});
    } catch (Signal const &) {
    }
}
Value Machine::asyncFromSyncResult(Value result, Value it, bool closeOnRejection) {
    if (!result.is(Tag::Object))
        error("TypeError", "iterator result must be an object");
    auto done = truth(get(result, "done"));
    Value value = get(result, "value");
    Value p;
    try {
        p = promiseResolve(promiseConstructor, value);
    } catch (Signal const &) {
        if (!done && closeOnRejection)
            closeAfterRejection(it);
        throw;
    }
    auto cap = newPromiseCapability(promiseConstructor);
    auto *ctx = heap.makeEnvironment(nullptr, -1, 2);
    ctx->setSlots({Value::boolean(done), it});
    auto reject = !done && closeOnRejection ? promiseFunction(N::AsyncIteratorReject, ctx, 1) : Value{};
    observePromise(p, {promiseFunction(N::AsyncIteratorValue, ctx, 1), reject, cap});
    return cap.promise;
}
Object *Machine::iteratorRecord(Value source, bool async, bool allowMissing) {
    Value method;
    bool fromSync = false;
    if (async)
        method = get(source, propertyKey(asyncIteratorSymbol));
    if (method.nullish()) {
        fromSync = async;
        method = get(source, iteratorKeyName);
    }
    if (allowMissing && method.nullish())
        return nullptr;
    auto it = call(method, source, {});
    if (!it.is(Tag::Object))
        error("TypeError", "iterator method returned a primitive");
    auto next = get(it, "next");
    ensureIterators();
    auto *record = make(Flavor::Iterator, iteratorBase);
    auto &state = payload<IteratorObject>(record);
    state.iteration = fromSync ? IteratorState::AsyncFromSyncRecord
                               : async ? IteratorState::AsynchronousRecord : IteratorState::SynchronousRecord;
    state.next = next;
    state.values = true;
    state.target = it;
    return record;
}
Value Machine::recordCall(Object *record, ResumeKind action, Value v, bool pass) {
    auto &data = payload<IteratorObject>(record);
    auto it = data.target;
    auto invoke = [&] {
        Value method = action == ResumeKind::Next
                           ? data.next
                           : get(it, action == ResumeKind::Return ? "return" : "throw");
        if (action != ResumeKind::Next && method.nullish()) {
            if (action == ResumeKind::Throw && data.iteration != IteratorState::AsynchronousRecord) {
                auto close = get(it, "return");
                if (!close.nullish() && !call(close, it, {}).is(Tag::Object))
                    error("TypeError", "iterator return produced a primitive");
                if (data.iteration == IteratorState::AsyncFromSyncRecord)
                    error("TypeError", "iterator has no throw method");
            }
            return Value::empty();
        }
        return call(method, it, pass ? std::span<const Value>(&v, 1) : std::span<const Value>{});
    };
    if (data.iteration != IteratorState::AsyncFromSyncRecord)
        return invoke();
    try {
        auto result = invoke();
        if (result.is(Tag::Empty))
            return promiseResolve(promiseConstructor, iteratorResult(v, true));
        return asyncFromSyncResult(result, it, action != ResumeKind::Return);
    } catch (Signal e) {
        auto cap = newPromiseCapability(promiseConstructor);
        settlePromise(cap.promise, e.value, true);
        return cap.promise;
    }
}
DelegateStep Machine::advanceDelegate(Continuation *state, Value source) {
    ResumeKind action;
    Value value, result;
    bool first = !state->delegate;
    using Wait = Continuation::DelegateWait;
    const auto pending = std::exchange(state->delegateWait, Wait::None);
    if (pending != Wait::None) {
        if (state->resumeKind == ResumeKind::Throw) {
            state->delegate = nullptr;
            throw Signal{state->input, currentLine()};
        }
        if (pending == Wait::ReturnValue) {
            state->delegate = nullptr;
            return {DelegateStep::Kind::Return, state->input};
        }
        if (pending == Wait::MissingThrowClose) {
            state->delegate = nullptr;
            if (!state->input.is(Tag::Object))
                error("TypeError", "iterator return produced a primitive");
            error("TypeError", "iterator has no throw method");
        }
        result = state->input;
        action = state->delegatedKind;
    } else {
        if (first)
            state->delegate = iteratorRecord(source, state->async);
        action = first ? ResumeKind::Next : state->resumeKind;
        value = first ? Value{} : state->input;
        try {
            result = recordCall(state->delegate, action, value, true);
        } catch (...) {
            state->delegate = nullptr;
            throw;
        }
        if (result.is(Tag::Empty)) {
            if (action == ResumeKind::Return && state->async) {
                state->delegateWait = Wait::ReturnValue;
                return {DelegateStep::Kind::Suspend, value};
            }
            if (action == ResumeKind::Throw && state->async) {
                auto *record = state->delegate;
                state->delegate = nullptr;
                auto close = recordCall(record, ResumeKind::Return, {}, false);
                if (!close.is(Tag::Empty)) {
                    state->delegate = record;
                    state->delegateWait = Wait::MissingThrowClose;
                    return {DelegateStep::Kind::Suspend, close};
                }
            }
            state->delegate = nullptr;
            if (action == ResumeKind::Throw)
                error("TypeError", "iterator has no throw method");
            return {DelegateStep::Kind::Return, value};
        }
        if (state->async) {
            state->delegateWait = Wait::Result;
            state->delegatedKind = action;
            return {DelegateStep::Kind::Suspend, result};
        }
    }
    if (!result.is(Tag::Object)) {
        state->delegate = nullptr;
        error("TypeError", "iterator result must be an object");
    }
    bool done;
    try {
        done = truth(get(result, "done"));
        if (done || state->async)
            value = get(result, "value");
    } catch (...) {
        state->delegate = nullptr;
        throw;
    }
    if (!done) {
        return {DelegateStep::Kind::Suspend, state->async ? value : result};
    }
    if (state->async && action == ResumeKind::Return) {
        // Await the completed iterator's value at the yield* site. A rejection
        // must enter the surrounding catch before any pending finally runs.
        state->delegateWait = Wait::ReturnValue;
        return {DelegateStep::Kind::Suspend, value};
    }
    state->delegate = nullptr;
    return {action == ResumeKind::Return ? DelegateStep::Kind::Return : DelegateStep::Kind::Complete,
            value};
}
void Machine::finishRequest(Continuation *s, Value v, bool rejected, bool done) {
    auto cap = s->requests.front().capability;
    if (rejected)
        settlePromise(cap.promise, v, true);
    else if (s->wrapScriptResult) {
        auto *result = plain(objectProto);
        result->define("value", v);
        Pin resultRoot(pins, obj(result));
        resolvePromise(cap.promise, obj(result));
    } else
        resolvePromise(cap.promise, s->generator ? iteratorResult(v, done) : v);
    s->requests.pop_front();
    s->busy = false;
}
void Machine::runAsync(Continuation *s, ResumeKind kind, Value value) {
    for (;;)
        try {
            auto result = resumeContinuation(s, kind, value);
            Pin pin(pins, result);
            if (s->pause == Pause::Await ||
                (s->pause == Pause::Delegating && s->delegateWait != Continuation::DelegateWait::None)) {
                try {
                    awaitValue(s, result, AwaitAction::Resume);
                    return;
                } catch (Signal e) {
                    kind = ResumeKind::Throw;
                    value = e.value;
                    continue;
                }
            }
            if (s->pause == Pause::Delegating) {
                finishRequest(s, result, false, false);
                return;
            }
            finishRequest(s, result, false, s->pause == Pause::Done);
            return;
        } catch (Signal e) {
            finishRequest(s, e.value, true, true);
            return;
        } catch (const HostInterrupt &) {
            const auto reason = makeError("Error", "async execution interrupted");
            s->finish();
            while (!s->requests.empty()) {
                const auto value = s->requests.front().capability.promise;
                auto *promise = static_cast<PromiseObject *>(value.object());
                if (promise->state == PromiseObject::State::Pending) {
                    promise->handled = true;
                    settlePromise(value, reason, true);
                }
                s->requests.pop_front();
            }
            s->busy = false;
            throw;
        }
}
void Machine::pumpAsync(Continuation *s) {
    while (!s->busy && !s->requests.empty()) {
        auto r = s->requests.front();
        s->busy = true;
        if (r.kind == ResumeKind::Return) {
            try {
                awaitValue(s, r.value, AwaitAction::Return);
            } catch (Signal e) {
                runAsync(s, ResumeKind::Throw, e.value);
            }
        } else
            runAsync(s, r.kind, r.value);
    }
}
Value Machine::generatorBuiltin(N n, Value self, std::span<const Value> args, Env *ctx) {
    Value v = args.empty() ? Value{} : args.front();
    if (n == N::AsyncIteratorReject) {
        closeAfterRejection(ctx->slots[1]);
        throw Signal{v, currentLine()};
    }
    if (n == N::AsyncIteratorValue)
        return iteratorResult(v, ctx->slots[0].asBoolean());
    if (n == N::AwaitFulfilled || n == N::AwaitRejected) {
        auto *s = static_cast<Continuation *>(ctx->slots[0].object());
        if (s->requests.empty())
            return {};
        auto action = AwaitAction(int(ctx->slots[1].asNumber()));
        runAsync(s,
                 n == N::AwaitRejected           ? ResumeKind::Throw
                 : action == AwaitAction::Return ? ResumeKind::Return
                                                 : ResumeKind::Next,
                 v);
        pumpAsync(s);
        return {};
    }
    bool async = n >= N::AsyncGeneratorNext;
    auto kind = ResumeKind(int(n) - int(async ? N::AsyncGeneratorNext : N::GeneratorNext));
    auto *s = self.is(Tag::Object) && self.object()->flavor == Flavor::Continuation
                  ? static_cast<Continuation *>(self.object())
                  : nullptr;
    if (!async) {
        if (!s || s->async || !s->generator)
            error("TypeError", "invalid generator receiver");
        auto result = resumeContinuation(s, kind, v);
        return s->pause == Pause::Delegating ? result : iteratorResult(result, s->pause == Pause::Done);
    }
    auto cap = newPromiseCapability(promiseConstructor);
    if (!s || !s->async || !s->generator) {
        try {
            error("TypeError", "invalid async generator receiver");
        } catch (Signal e) {
            settlePromise(cap.promise, e.value, true);
        }
    } else {
        s->requests.push_back({kind, v, cap});
        pumpAsync(s);
    }
    return cap.promise;
}
} // namespace rockjs
