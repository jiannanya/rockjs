#include "frontend/lexer.hpp"
#include "runtime/object_payload.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"

namespace rockjs {
namespace {
using N = Native;
bool callable(Value v) {
    return v.is(Tag::Object) && v.object()->callable();
}
bool isPromise(Value v) {
    return v.is(Tag::Object) && v.object()->flavor == Flavor::Promise;
}
void markCapability(Marker &m, const PromiseCapability &cap) {
    m.mark(cap.promise);
    m.mark(cap.resolve);
    m.mark(cap.reject);
}
} // namespace
void PromiseReaction::trace(Marker &m) const {
    m.mark(fulfilled);
    m.mark(rejected);
    markCapability(m, child);
}
void PromiseObject::trace(Marker &m) {
    Object::trace(m);
    m.mark(result);
    for (const auto &r : reactions)
        r.trace(m);
}
void PromiseJob::trace(Marker &m) const {
    m.mark(value);
    m.mark(handler);
    markCapability(m, target);
    m.mark(realm);
}
Value Machine::promiseFunction(Native n, Env *context, int length) {
    auto *fn = nativeFunction("", n, length);
    payload<NativeObject>(fn).closure = context;
    return obj(fn);
}
PromiseCapability Machine::resolvingFunctions(Value promise) {
    // Each thenable adoption receives a fresh pair. Both functions in one pair
    // share the already-resolved flag, independently of the promise's final state.
    auto *ctx = heap.makeEnvironment(nullptr, -1, 2);
    ctx->setSlots({promise, Value::boolean(false)});
    return {promise, promiseFunction(N::PromiseResolveFunction, ctx, 1),
            promiseFunction(N::PromiseRejectFunction, ctx, 1)};
}
PromiseCapability Machine::newPromiseCapability(Value ctor) {
    if (equal(ctor, promiseConstructor))
        return resolvingFunctions(obj(heap.make<PromiseObject>(promisePrototype)));
    auto *ctx = heap.makeEnvironment(nullptr, -1, 2);
    ctx->setSlots({Value{}, Value{}});
    auto executor = promiseFunction(N::PromiseCapabilityExecutor, ctx, 2);
    auto result = call(ctor, {}, {&executor, 1}, true);
    if (!callable(ctx->slots[0]) || !callable(ctx->slots[1]))
        error("TypeError", "invalid promise capability");
    return {result, ctx->slots[0], ctx->slots[1]};
}
Value Machine::promiseResolve(Value ctor, Value value) {
    if (isPromise(value) && equal(get(value, "constructor"), ctor))
        return value;
    if (!value.is(Tag::Object) && equal(ctor, promiseConstructor)) {
        auto promise = obj(heap.make<PromiseObject>(promisePrototype));
        settlePromise(promise, value, false);
        return promise;
    }
    auto cap = newPromiseCapability(ctor);
    call(cap.resolve, {}, {&value, 1});
    return cap.promise;
}
void Machine::queueReaction(const PromiseObject &p, const PromiseReaction &r) {
    bool rejected = p.state == PromiseObject::State::Rejected;
    enqueueJob({rejected ? PromiseJob::Kind::Reject : PromiseJob::Kind::Fulfill, p.result,
                rejected ? r.rejected : r.fulfilled, r.child});
}
void Machine::settlePromise(Value promise, Value result, bool reject) {
    auto *p = static_cast<PromiseObject *>(promise.object());
    p->state = reject ? PromiseObject::State::Rejected : PromiseObject::State::Fulfilled;
    p->result = result;
    if (reject && trackRejections && !p->handled) {
        p->rejectionId = ++nextRejection;
        pendingRejections.emplace(p->rejectionId, result);
    }
    for (const auto &r : p->reactions)
        queueReaction(*p, r);
    std::vector<PromiseReaction>().swap(p->reactions);
    if (reject && !p->handled && agent.promiseRejectionObserver) [[unlikely]]
        agent.promiseRejectionObserver->observeRejection(promise, result, false);
}
void Machine::resolvePromise(Value promise, Value value) {
    if (value.is(Tag::Object)) {
        try {
            if (equal(value, promise))
                error("TypeError", "promise resolved to itself");
            auto then = get(value, "then");
            if (callable(then)) {
                enqueueJob({PromiseJob::Kind::Adopt, value, then, {promise, {}, {}}});
                return;
            }
        } catch (Signal s) {
            settlePromise(promise, s.value, true);
            return;
        }
    }
    settlePromise(promise, value, false);
}
void Machine::enqueueJob(PromiseJob job) {
    job.realm = realmRecord;
    promiseJobs.push_back(job);
}
void Machine::runPromiseJob(const PromiseJob &job) {
    using Kind = PromiseJob::Kind;
    // The queue traces the input while the job pins newly produced values.
    struct Roots {
        std::vector<Value> &pins;
        size_t before;
        ~Roots() {
            pins.resize(before);
        }
    } roots{pins, pins.size()};
    if (job.kind == Kind::Finalize) {
        cleanupFinalization(job.value.object());
    } else if (job.kind == Kind::ModuleLoad || job.kind == Kind::DeferredModuleLoad ||
               job.kind == Kind::SourceModuleLoad) {
        finishImport(job);
    } else if (job.kind == Kind::Resolve) {
        resolvePromise(job.target.promise, job.value);
    } else if (job.kind == Kind::Adopt) {
        auto pair = resolvingFunctions(job.target.promise);
        Value args[] = {pair.resolve, pair.reject};
        pins.insert(pins.end(), std::begin(args), std::end(args));
        try {
            call(job.handler, job.value, args);
        } catch (Signal s) {
            pins.push_back(s.value);
            call(pair.reject, {}, {&s.value, 1});
        }
    } else if (job.kind == Kind::HostCall) {
        const auto args = job.value.is(Tag::Object) ? job.value.object()->elements.view() : std::span<const Value>{};
        call(job.handler, {}, args);
    } else {
        Value value = job.value;
        bool reject = job.kind == Kind::Reject;
        if (callable(job.handler)) {
            try {
                value = call(job.handler, {}, {&value, 1});
                reject = false;
            } catch (Signal s) {
                value = s.value;
                reject = true;
            }
        }
        pins.push_back(value);
        if (job.target.promise.is(Tag::Undefined))
            return;
        if (!job.target.resolve.is(Tag::Undefined)) {
            call(reject ? job.target.reject : job.target.resolve, {}, {&value, 1});
        } else if (reject || !value.is(Tag::Object)) {
            settlePromise(job.target.promise, value, reject);
        } else {
            // Resolution can invoke a then getter. Keep the usual resolver
            // path for values that can run JavaScript during resolution.
            auto cap = resolvingFunctions(job.target.promise);
            call(cap.resolve, {}, {&value, 1});
        }
    }
}
void Machine::finishScriptTurn() {
    keptObjects.clear();
    if (heap.collectionRequested())
        collect();
}
bool Machine::executeQueuedJob() {
    if (promiseJobs.empty())
        return false;
    // The queued inputs remain roots until the attempt has finished.
    struct JobScope {
        Machine &vm;
        ~JobScope() {
            vm.promiseJobs.pop_front();
            vm.keptObjects.clear();
        }
    } scope{*this};
    const auto job = promiseJobs.front();
    static_cast<RealmRecord *>(job.realm)->machine.runPromiseJob(job);
    return true;
}
void Machine::drainPromiseJobs() {
    finishScriptTurn();
    for (;;) {
        checkAgentStop();
        if (promiseJobs.empty()) {
            if ((agent.hostTimers || agent.hostIo) && runHostTask()) {
                keptObjects.clear();
                if (heap.due())
                    collect();
                continue;
            }
            if (atomicWaiters.empty() || !waitForAtomicDeadline())
                break;
        }
        if (!executeQueuedJob())
            continue;
        while (!atomicWaiters.empty() && waitForAtomicDeadline(false)) {}
        if (heap.due())
            collect();
    }
}
void Machine::reportRejections() {
    if (pendingRejections.empty())
        return;
    std::string message;
    for (auto [id, reason] : pendingRejections) {
        if (!message.empty())
            message += '\n';
        message += "Possibly unhandled promise rejection: ";
        if (reason.is(Tag::String))
            message += utf8(jsonBuiltin(Native::JsonStringify, {&reason, 1}).string());
        else if (reason.is(Tag::Symbol))
            message += "Symbol(" + utf8(static_cast<Symbol *>(reason.cell())->description()) + ")";
        else if (reason.is(Tag::Object)) {
            if (reason.object()->flavor == Flavor::Error) {
                message += "Error";
                auto field = ownDescriptor(reason.object(), "message");
                if (field && field->value().is(Tag::String))
                    message += ": " + utf8(field->value().string());
            } else
                message += "[object Object]";
        } else {
            message += key(reason);
            if (reason.is(Tag::BigInt))
                message += 'n';
        }
    }
    throw Error(message);
}
Value Machine::promiseBuiltin(Native n, Value self, std::span<const Value> args, bool construct,
                              Env *ctx, Object *newTarget) {
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    if (construct != (n == N::PromiseCtor))
        error("TypeError", "invalid Promise constructor call");
    auto first = arg(0);
    switch (n) {
    case N::PromiseCtor: {
        if (!callable(first))
            error("TypeError", "executor is not callable");
        auto *prototype = newTarget ? prototypeFromConstructor(newTarget, N::PromiseCtor)
                                    : promisePrototype;
        auto cap = resolvingFunctions(obj(heap.make<PromiseObject>(prototype)));
        Value pair[] = {cap.resolve, cap.reject};
        try {
            call(first, {}, pair);
        } catch (Signal s) {
            call(cap.reject, {}, {&s.value, 1});
        }
        return cap.promise;
    }
    case N::PromiseResolveFunction:
    case N::PromiseRejectFunction: {
        if (!ctx->slots[1].asBoolean()) {
            ctx->slots[1] = Value::boolean(true);
            if (n == N::PromiseResolveFunction)
                resolvePromise(ctx->slots[0], first);
            else
                settlePromise(ctx->slots[0], first, true);
        }
        return {};
    }
    case N::PromiseCapabilityExecutor:
        if (!ctx->slots[0].is(Tag::Undefined) || !ctx->slots[1].is(Tag::Undefined))
            error("TypeError", "promise capability already initialized");
        ctx->slots[0] = first;
        ctx->slots[1] = arg(1);
        return {};
    case N::PromiseResolve:
        if (!self.is(Tag::Object))
            error("TypeError", "invalid promise constructor");
        return promiseResolve(self, first);
    case N::PromiseReject:
    case N::PromiseTry:
    case N::PromiseWithResolvers: {
        auto cap = newPromiseCapability(self);
        if (n == N::PromiseWithResolvers) {
            auto *o = plain(objectProto);
            o->define("promise", cap.promise);
            o->define("resolve", cap.resolve);
            o->define("reject", cap.reject);
            return obj(o);
        }
        bool reject = n == N::PromiseReject;
        Value value = first;
        if (!reject) {
            try {
                value = call(first, {}, args.subspan(std::min<size_t>(1, args.size())));
            } catch (Signal s) {
                value = s.value;
                reject = true;
            }
        }
        call(reject ? cap.reject : cap.resolve, {}, {&value, 1});
        return cap.promise;
    }
    case N::PromiseCatch: {
        auto then = get(self, "then");
        Value pair[] = {{}, first};
        return call(then, self, pair);
    }
    case N::PromiseThen:
    case N::PromiseFinally: {
        if (n == N::PromiseThen ? !isPromise(self) : !self.is(Tag::Object))
            error("TypeError", "invalid promise receiver");
        auto ctor = get(self, "constructor");
        if (!ctor.is(Tag::Undefined)) {
            if (!ctor.is(Tag::Object))
                error("TypeError", "invalid promise constructor");
            ctor = get(ctor, propertyKey(speciesSymbol));
        }
        if (ctor.nullish())
            ctor = promiseConstructor;
        if (n == N::PromiseThen) {
            // This reaction settles its child exactly once. A custom species
            // still supplies its own observable resolve and reject functions.
            auto cap = equal(ctor, promiseConstructor)
                           ? PromiseCapability{obj(heap.make<PromiseObject>(promisePrototype)), {}, {}}
                           : newPromiseCapability(ctor);
            PromiseReaction reaction{first, arg(1), cap};
            auto *p = static_cast<PromiseObject *>(self.object());
            const bool alreadyHandled = std::exchange(p->handled, true);
            if (p->rejectionId)
                pendingRejections.erase(p->rejectionId);
            if (p->state == PromiseObject::State::Pending)
                p->reactions.push_back(reaction);
            else {
                queueReaction(*p, reaction);
                if (!alreadyHandled && p->state == PromiseObject::State::Rejected && agent.promiseRejectionObserver)
                    [[unlikely]]
                    agent.promiseRejectionObserver->observeRejection(self, p->result, true);
            }
            return cap.promise;
        }
        if (!callable(ctor))
            error("TypeError", "invalid promise species");
        Value pair[] = {first, first};
        if (callable(first)) {
            auto *capture = heap.makeEnvironment(nullptr, -1, 2);
            capture->setSlots({ctor, first});
            pair[0] = promiseFunction(N::PromiseFinallyFulfill, capture, 1);
            pair[1] = promiseFunction(N::PromiseFinallyReject, capture, 1);
        }
        return call(get(self, "then"), self, pair);
    }
    case N::PromiseFinallyFulfill:
    case N::PromiseFinallyReject: {
        auto value = call(ctx->slots[1], {}, {});
        auto p = promiseResolve(ctx->slots[0], value);
        auto *capture = heap.makeEnvironment(nullptr, -1, 1);
        capture->slots[0] = first;
        auto bounce = promiseFunction(n == N::PromiseFinallyReject ? N::PromiseThrow : N::PromiseReturn,
                                      capture, 0);
        return call(get(p, "then"), p, {&bounce, 1});
    }
    case N::PromiseAll:
    case N::PromiseRace:
    case N::PromiseAny:
    case N::PromiseAllSettled:
        return combinePromises(n, self, first);
    case N::PromiseAllElement:
    case N::PromiseAnyElement:
    case N::PromiseSettledFulfill:
    case N::PromiseSettledReject:
        return combinedElement(n, ctx, first);
    case N::PromiseReturn:
        return ctx->slots[0];
    case N::PromiseThrow:
        throw Signal{ctx->slots[0], currentLine()};
    default:
        error("InternalError", "invalid promise operation");
    }
}
} // namespace rockjs
