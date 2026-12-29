#include "vm/machine.hpp"
namespace rockjs {
namespace {
using N = Native;
enum CommonSlot { Resolve, Reject, Values, Remaining };
enum ElementSlot { Index, CalledMask };
} // namespace
void Machine::finishCombined(Env *common, bool reject) {
    auto &count = common->slots[Remaining];
    count = Value::constant(count.asNumber() - 1);
    if (count.asNumber() != 0)
        return;
    Value value = common->slots[Values];
    if (reject) {
        auto *error = makeErrorObject(errorPrototype(N::AggregateError));
        error->define("errors", value, false);
        value = obj(error);
    }
    call(common->slots[reject ? Reject : Resolve], {}, {&value, 1});
}
Value Machine::combinedElement(Native n, Env *ctx, Value value) {
    // Standard allSettled reactions share one AlreadyCalled record. The
    // QuickJS dialect guards each reaction independently, including when a
    // custom resolve method returns a thenable that invokes both handlers.
    auto &slot = ctx->slots[CalledMask];
    const unsigned called = unsigned(slot.asNumber());
    const unsigned bit = n == N::PromiseSettledReject && program.quickJSCompatibility ? 2 : 1;
    if (called & bit)
        return {};
    slot = Value::number(called | bit);
    auto *common = ctx->parent;
    if (n == N::PromiseSettledFulfill || n == N::PromiseSettledReject) {
        bool ok = n == N::PromiseSettledFulfill;
        auto *record = plain(objectProto);
        record->define("status", text(ok ? "fulfilled" : "rejected"));
        record->define(ok ? "value" : "reason", value);
        value = obj(record);
    }
    auto *list = common->slots[Values].object();
    const auto index = uint32_t(ctx->slots[Index].asNumber());
    // A custom allSettled capability in the QuickJS dialect can receive
    // the array before the last reaction. A callback may then freeze it
    // or replace an element with an accessor. A refused definition leaves
    // the existing property intact and still advances the remaining count.
    if (!list->extensible || list->dictionary()) {
        const auto yes = Value::boolean(true);
        applyDescriptor(list, std::to_string(index), {yes, yes, value, yes, Value::empty(), Value::empty()}, false);
    } else
        element(list, index, value);
    finishCombined(common, n == N::PromiseAnyElement);
    return {};
}
Value Machine::combinePromises(Native n, Value ctor, Value iterable) {
    auto cap = newPromiseCapability(ctor);
    try {
        Value resolve = get(ctor, "resolve");
        if (!resolve.is(Tag::Object) || !resolve.object()->callable())
            error("TypeError", "promise resolve is not callable");
        auto *it = iterator(iterable);
        Env *common = nullptr;
        if (n != N::PromiseRace) {
            common = heap.makeEnvironment(nullptr, -1, 4);
            common->setSlots({cap.resolve, cap.reject, array(), Value::number(1)});
        }
        // Positions are assigned in iteration order, regardless of when
        // reactions run or what a callback does to the result array.
        uint32_t index = 0;
        Value item;
        while (advance(it, item)) {
            try {
                Value pair[] = {cap.resolve, cap.reject};
                if (common) {
                    if (index == UINT32_MAX)
                        error("RangeError", "too many promise results");
                    auto *ctx = heap.makeEnvironment(common, -1, 2);
                    ctx->setSlots({Value::number(index), Value::number(0)});
                    // Reserve consecutive slots for out-of-order reactions.
                    // A QuickJS allSettled list can be observed mid-iteration.
                    if (n != N::PromiseAllSettled || !program.quickJSCompatibility)
                        element(common->slots[Values].object(), index, {});
                    ++index;
                    auto &count = common->slots[Remaining];
                    count = Value::constant(count.asNumber() + 1);
                    if (n == N::PromiseAll)
                        pair[0] = promiseFunction(N::PromiseAllElement, ctx, 1);
                    else if (n == N::PromiseAny)
                        pair[1] = promiseFunction(N::PromiseAnyElement, ctx, 1);
                    else {
                        pair[0] = promiseFunction(N::PromiseSettledFulfill, ctx, 1);
                        pair[1] = promiseFunction(N::PromiseSettledReject, ctx, 1);
                    }
                }
                auto p = call(resolve, ctor, {&item, 1});
                call(get(p, "then"), p, pair);
            } catch (Signal &) {
                closeAfterThrow(it);
                throw;
            }
        }
        if (common)
            finishCombined(common, n == N::PromiseAny);
    } catch (Signal s) {
        call(cap.reject, {}, {&s.value, 1});
    }
    return cap.promise;
}
} // namespace rockjs
