#include "vm/machine.hpp"

namespace rockjs {
struct ArrayFromAsyncState final : Cell {
    enum class Wait { IteratorResult, Item, Mapped, Close };
    Value promise, source, result, mapper, receiver;
    Value fulfilled, rejected, failure;
    Object *iterator = nullptr;
    uint64_t index = 0, length = 0;
    bool intrinsic = false;
    Wait waiting = Wait::Item;

    explicit ArrayFromAsyncState(Value promise) : promise(promise) {}
    void trace(Marker &marker) override {
        for (auto value : {promise, source, result, mapper, receiver, fulfilled, rejected, failure})
            marker.mark(value);
        marker.mark(iterator);
    }
    void await(Machine &vm, Value value, Wait next) {
        waiting = next;
        auto awaited = vm.promiseResolve(vm.promiseConstructor, value);
        vm.observePromise(awaited, {fulfilled, rejected, {}});
    }
    void reject(Machine &vm, Value reason, bool close) {
        if (close) {
            // The original throw completion wins after the close settles.
            failure = reason;
            try {
                auto closed = vm.recordCall(iterator, ResumeKind::Return, {}, false);
                if (!closed.is(Tag::Empty)) {
                    await(vm, closed, Wait::Close);
                    return;
                }
            } catch (const Signal &) {
            }
        }
        vm.settlePromise(promise, reason, true);
    }
    void finish(Machine &vm) {
        vm.set(result, "length", Value::number(index), true);
        vm.resolvePromise(promise, result);
    }
    void pull(Machine &vm) {
        if (iterator) {
            if (index == Machine::maxArrayLikeLength) {
                reject(vm, vm.makeError("TypeError", "iterable exceeds the safe integer limit"), true);
                return;
            }
            await(vm, vm.recordCall(iterator, ResumeKind::Next, {}, false), Wait::IteratorResult);
        } else if (index < length) {
            await(vm, vm.getIndex(source, Value::number(index)), Wait::Item);
        } else {
            finish(vm);
        }
    }
    void resume(Machine &vm, Value value, bool didReject) {
        if (waiting == Wait::Close) {
            reject(vm, failure, false);
            return;
        }
        bool closeOnFailure = iterator && waiting == Wait::Mapped;
        try {
            if (didReject)
                throw Signal{value, vm.currentLine()};
            if (waiting == Wait::IteratorResult) {
                if (!value.is(Tag::Object))
                    vm.error("TypeError", "iterator result must be an object");
                if (truth(vm.get(value, "done"))) {
                    finish(vm);
                    return;
                }
                value = vm.get(value, "value");
                closeOnFailure = true;
            }
            if (waiting != Wait::Mapped && !mapper.is(Tag::Undefined)) {
                Value args[] = {value, Value::number(index)};
                await(vm, vm.call(mapper, receiver, args), Wait::Mapped);
                return;
            }
            vm.createElement(result, index++, value, intrinsic);
            closeOnFailure = false;
            pull(vm);
        } catch (const Signal &failure) {
            reject(vm, failure.value, closeOnFailure);
        }
    }
};

Value Machine::arrayFromAsync(Value constructor, std::span<const Value> args) {
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    globalInitializers.load(IntrinsicFamily::Promise);
    auto promise = obj(heap.make<PromiseObject>(promisePrototype));
    auto *state = heap.make<ArrayFromAsyncState>(promise);
    state->source = arg(0);
    state->mapper = arg(1);
    state->receiver = arg(2);
    auto handler = [&](Native method) {
        auto *function = nativeFunction("", method, 1);
        payload<NativeObject>(function).closure = state;
        return obj(function);
    };
    state->fulfilled = handler(Native::ArrayFromAsyncFulfilled);
    state->rejected = handler(Native::ArrayFromAsyncRejected);
    const auto before = pins.size();
    pins.push_back(state->fulfilled);
    struct Roots {
        std::vector<Value> &pins;
        size_t before;
        ~Roots() { pins.resize(before); }
    } roots{pins, before};
    try {
        if (!state->mapper.is(Tag::Undefined) &&
            !(state->mapper.is(Tag::Object) && state->mapper.object()->callable()))
            error("TypeError", "expected callable mapper");
        state->iterator = iteratorRecord(state->source, true, true);
        state->intrinsic = equal(constructor, arrayConstructor) || !constructible(constructor);
        if (state->iterator) {
            state->result = state->intrinsic ? array() : call(constructor, {}, {}, true);
        } else {
            state->source = obj(toObject(state->source));
            state->length = arrayLikeLength(state->source);
            auto len = Value::number(state->length);
            if (state->intrinsic) {
                if (state->length > UINT32_MAX)
                    error("RangeError", "invalid array length");
                state->result = array();
                state->result.object()->length = uint32_t(state->length);
            } else {
                state->result = call(constructor, {}, {&len, 1}, true);
            }
        }
        state->pull(*this);
    } catch (const Signal &failure) {
        state->reject(*this, failure.value, false);
    }
    return promise;
}

void Machine::resumeArrayFromAsync(Cell *state, Value value, bool rejected) {
    static_cast<ArrayFromAsyncState *>(state)->resume(*this, value, rejected);
}
} // namespace rockjs
