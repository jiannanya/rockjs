#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <utility>

namespace rockjs {
namespace {
using N = Native;

enum class Invocation : uint8_t { Method, Callback, Adopt };

struct DisposableResource {
    Value value;
    Value method;
    Invocation invocation = Invocation::Method;
    bool async = false;
};

enum DisposalSlot { Records, CompletionPromise, PriorError, OnFulfilled, OnRejected, SlotCount };

struct Pins {
    std::vector<Value> &values;
    size_t start;
    explicit Pins(std::vector<Value> &roots) : values(roots), start(roots.size()) {}
    ~Pins() { values.resize(start); }
    void add(Value value) { values.push_back(value); }
};

bool callable(Value value) {
    return value.is(Tag::Object) && value.object()->callable();
}
} // namespace

struct DisposableRecords final : Object {
    std::vector<DisposableResource> items;
    bool needsAwait = false, awaited = false;
    DisposableRecords() : Object(Flavor::Plain, nullptr) {}
    void trace(Marker &marker) override {
        Object::trace(marker);
        for (const auto &item : items) {
            marker.mark(item.value);
            marker.mark(item.method);
        }
    }
};

namespace {
struct DisposableState {
    DisposableRecords *resources = nullptr;
    bool async = false;
    bool disposed = false;
};
void tracePayload(Marker &marker, DisposableState &stack) {
    marker.mark(stack.resources);
}
using Stack = ObjectWith<Flavor::DisposableStack, DisposableState>;

Value invoke(Machine &machine, const DisposableResource &resource) {
    if (resource.invocation == Invocation::Adopt)
        return machine.call(resource.method, {}, {&resource.value, 1});
    return machine.call(resource.method, resource.value, {});
}
} // namespace

void Machine::installDisposableStacks(IntrinsicExports &exports) {
    auto install = [&](const char *name, Object *&prototype, N constructor, N dispose,
                       N disposed, N use, N adopt, N defer, N move, bool async) {
        prototype = plain(objectProto);
        linkConstructor(exportFunction(exports, name, constructor, 0), prototype);
        auto *method = intrinsicMethod(prototype, async ? "disposeAsync" : "dispose", dispose);
        prototype->define(propertyKey(async ? asyncDisposeSymbol : disposeSymbol), obj(method), false);
        prototype->define(propertyKey(tagSymbol), text(name), false, false);
        getter(prototype, "disposed", disposed);
        deferMethod(prototype, "use", use, 1);
        deferMethod(prototype, "adopt", adopt, 2);
        deferMethod(prototype, "defer", defer, 1);
        deferMethod(prototype, "move", move);
    };
    install("DisposableStack", disposableStackPrototype, N::DisposableCtor, N::DisposableDispose,
            N::DisposableDisposed, N::DisposableUse, N::DisposableAdopt, N::DisposableDefer,
            N::DisposableMove, false);
    install("AsyncDisposableStack", asyncDisposableStackPrototype, N::AsyncDisposableCtor,
            N::AsyncDisposableDispose, N::AsyncDisposableDisposed, N::AsyncDisposableUse,
            N::AsyncDisposableAdopt, N::AsyncDisposableDefer, N::AsyncDisposableMove, true);
}

Value Machine::makeSuppressedError(Value errorValue, Value suppressed, Value message, Object *prototype) {
    auto *error = makeErrorObject(prototype ? prototype : intrinsicPrototype(N::SuppressedError));
    Pins roots(pins);
    roots.add(obj(error));
    if (!message.is(Tag::Undefined))
        error->define("message", stringValue(message), false);
    error->define("error", errorValue, false);
    error->define("suppressed", suppressed, false);
    captureErrorStack(error, true);
    return obj(error);
}

Value Machine::combineDisposalErrors(Value error, Value previous) {
    return previous.is(Tag::Empty) ? error : makeSuppressedError(error, previous);
}

void Machine::addDisposableResource(DisposableRecords &records, Value value, bool async) {
    if (value.nullish()) {
        if (async)
            records.items.push_back({{}, {}, Invocation::Method, true});
        return;
    }
    if (!value.is(Tag::Object))
        error("TypeError", "disposable resource must be an object");
    auto method = get(value, propertyKey(async ? asyncDisposeSymbol : disposeSymbol));
    if (async && method.nullish()) {
        method = get(value, propertyKey(disposeSymbol));
        if (callable(method)) {
            auto *context = heap.makeEnvironment(nullptr, -1, 1);
            context->slots[0] = method;
            method = promiseFunction(N::DisposalSyncFallback, context, 0);
        }
    }
    if (!callable(method))
        error("TypeError", "disposable resource has no callable disposal method");
    records.items.push_back({value, method, Invocation::Method, async});
}

void Machine::addScopeResource(Value &slot, Value value, bool async) {
    if (!async && value.nullish())
        return;
    if (!slot.is(Tag::Object))
        slot = obj(heap.make<DisposableRecords>());
    addDisposableResource(*static_cast<DisposableRecords *>(slot.object()), value, async);
}

std::optional<Value> Machine::advanceDisposal(DisposableRecords &records, Value &previous) {
    Pins roots(pins);
    roots.add(obj(&records));
    const size_t completion = pins.size();
    roots.add(previous);
    while (!records.items.empty()) {
        const auto resource = records.items.back();
        if (!resource.async && records.needsAwait && !records.awaited) {
            records.needsAwait = false;
            return Value{};
        }
        Pins resourceRoots(pins);
        resourceRoots.add(resource.value);
        resourceRoots.add(resource.method);
        records.items.pop_back();
        if (resource.method.is(Tag::Undefined)) {
            records.needsAwait = true;
            continue;
        }
        try {
            auto value = invoke(*this, resource);
            if (resource.async) {
                records.awaited = true;
                return value;
            }
        } catch (const Signal &failure) {
            previous = combineDisposalErrors(failure.value, previous);
            pins[completion] = previous;
        }
    }
    if (records.needsAwait && !records.awaited) {
        records.needsAwait = false;
        return Value{};
    }
    return std::nullopt;
}

void Machine::recordDisposalError(Completion &completion, Value reason) {
    auto previous = completion.kind == Transfer::Throw ? completion.result : Value::empty();
    completion = {Transfer::Throw, combineDisposalErrors(reason, previous), currentLine()};
}

std::optional<Value> Machine::disposeScope(Value &slot, Completion &completion) {
    if (!slot.is(Tag::Object))
        return std::nullopt;
    auto previous = completion.kind == Transfer::Throw ? completion.result : Value::empty();
    auto result = advanceDisposal(*static_cast<DisposableRecords *>(slot.object()), previous);
    if (!previous.is(Tag::Empty) && (completion.kind != Transfer::Throw || !sameValue(previous, completion.result)))
        completion = {Transfer::Throw, previous, currentLine()};
    if (!result)
        slot = {};
    return result;
}

void Machine::continueAsyncDisposal(Env *context) {
    auto &state = context->slots;
    auto &records = *static_cast<DisposableRecords *>(state[Records].object());
    while (auto value = advanceDisposal(records, state[PriorError])) {
        Pins roots(pins);
        roots.add(*value);
        try {
            auto promise = promiseResolve(promiseConstructor, *value);
            observePromise(promise, {state[OnFulfilled], state[OnRejected], {}});
            return;
        } catch (const Signal &failure) {
            state[PriorError] = combineDisposalErrors(failure.value, state[PriorError]);
        }
    }
    const bool failed = !state[PriorError].is(Tag::Empty);
    settlePromise(state[CompletionPromise], failed ? state[PriorError] : Value{}, failed);
    state[Records] = {};
}

Value Machine::disposeAsyncIterator(Value iterator) {
    if (!promisePrototype)
        globalInitializers.load(IntrinsicFamily::Promise);
    auto capability = newPromiseCapability(promiseConstructor);
    Pins roots(pins);
    roots.add(capability.promise);
    roots.add(capability.resolve);
    roots.add(capability.reject);
    try {
        auto method = get(iterator, "return");
        if (method.nullish()) {
            settlePromise(capability.promise, {}, false);
        } else {
            auto result = call(method, iterator, {});
            auto promise = promiseResolve(promiseConstructor, result);
            observePromise(promise, {promiseFunction(N::Noop, nullptr, 1), {}, capability});
        }
    } catch (const Signal &failure) {
        settlePromise(capability.promise, failure.value, true);
    }
    return capability.promise;
}

Value Machine::disposalBuiltin(Native native, Value self, std::span<const Value> args,
                               Object *newTarget, Env *context) {
    auto arg = [&](size_t index) { return index < args.size() ? args[index] : Value{}; };
    if (native == N::SuppressedError) {
        auto *prototype = newTarget ? prototypeFromConstructor(newTarget, native) : nullptr;
        return makeSuppressedError(arg(0), arg(1), arg(2), prototype);
    }
    if (native == N::DisposableCtor || native == N::AsyncDisposableCtor) {
        if (!newTarget)
            error("TypeError", "disposable stack constructor requires new");
        auto *prototype = prototypeFromConstructor(newTarget, native);
        return obj(heap.make<Stack>(prototype, DisposableState{nullptr, native == N::AsyncDisposableCtor}));
    }
    if (newTarget)
        error("TypeError", "disposal methods are not constructors");
    if (native == N::AsyncIteratorDispose)
        return disposeAsyncIterator(self);
    if (native == N::DisposalSyncFallback) {
        if (!promisePrototype)
            globalInitializers.load(IntrinsicFamily::Promise);
        auto promise = obj(heap.make<PromiseObject>(promisePrototype));
        Pins roots(pins);
        roots.add(promise);
        try {
            call(context->slots[0], self, {});
            settlePromise(promise, {}, false);
        } catch (const Signal &failure) {
            settlePromise(promise, failure.value, true);
        }
        return promise;
    }
    if (native == N::DisposalFulfilled || native == N::DisposalRejected) {
        if (native == N::DisposalRejected)
            context->slots[PriorError] = combineDisposalErrors(arg(0), context->slots[PriorError]);
        continueAsyncDisposal(context);
        return {};
    }
    const bool async = native >= N::AsyncDisposableDispose;
    const auto operation = async
        ? N(unsigned(native) - unsigned(N::AsyncDisposableDispose) + unsigned(N::DisposableDispose))
        : native;
    auto *stack = self.is(Tag::Object) ? payloadIf<Stack>(self.object()) : nullptr;
    if (native == N::AsyncDisposableDispose) {
        if (!promisePrototype)
            globalInitializers.load(IntrinsicFamily::Promise);
        const auto promise = obj(heap.make<PromiseObject>(promisePrototype));
        Pins roots(pins);
        roots.add(promise);
        try {
            if (!stack || !stack->async)
                error("TypeError", "invalid asynchronous disposable stack receiver");
            if (stack->disposed || !stack->resources || stack->resources->items.empty()) {
                stack->disposed = true;
                stack->resources = nullptr;
                settlePromise(promise, {}, false);
            } else {
                stack->disposed = true;
                auto *records = std::exchange(stack->resources, nullptr);
                roots.add(obj(records));
                auto *state = heap.makeEnvironment(nullptr, -1, SlotCount);
                auto fulfilled = promiseFunction(N::DisposalFulfilled, state, 1);
                auto rejected = promiseFunction(N::DisposalRejected, state, 1);
                roots.add(fulfilled);
                roots.add(rejected);
                state->setSlots({obj(records), promise, Value::empty(), fulfilled, rejected});
                continueAsyncDisposal(state);
            }
        } catch (const Signal &failure) {
            settlePromise(promise, failure.value, true);
        }
        return promise;
    }
    if (!stack || stack->async != async)
        error("TypeError", "invalid disposable stack receiver");
    if (operation == N::DisposableDisposed)
        return Value::boolean(stack->disposed);
    if (operation == N::DisposableDispose) {
        if (stack->disposed)
            return {};
        stack->disposed = true;
        if (auto *records = std::exchange(stack->resources, nullptr)) {
            auto failure = Value::empty();
            auto step = advanceDisposal(*records, failure);
            assert(!step);
            if (!failure.is(Tag::Empty))
                throw Signal{failure, currentLine()};
        }
        return {};
    }
    if (stack->disposed)
        error("ReferenceError", "disposable stack has been disposed");
    if (operation == N::DisposableMove) {
        auto *prototype = async ? asyncDisposableStackPrototype : disposableStackPrototype;
        auto *moved = heap.make<Stack>(prototype, DisposableState{std::exchange(stack->resources, nullptr), async});
        stack->disposed = true;
        return obj(moved);
    }
    const auto value = arg(0);
    if (operation == N::DisposableUse && !async && value.nullish())
        return value;
    if (!stack->resources)
        stack->resources = heap.make<DisposableRecords>();
    auto &records = *stack->resources;
    if (operation == N::DisposableUse) {
        Pins roots(pins);
        roots.add(obj(&records));
        addDisposableResource(records, value, async);
        return value;
    }
    const bool adopt = operation == N::DisposableAdopt;
    const auto callback = adopt ? arg(1) : value;
    if (!callable(callback))
        error("TypeError", "disposal callback is not callable");
    records.items.push_back({adopt ? value : Value{}, callback, adopt ? Invocation::Adopt : Invocation::Callback, async});
    return adopt ? value : Value{};
}
} // namespace rockjs
