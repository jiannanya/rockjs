#include "runtime/object_payload.hpp"
#include "runtime/atomic_wait.hpp"
#include "runtime/typed_array.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include "vm/test_agents.hpp"
#include "rockjs/engine.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <thread>
#include <type_traits>

namespace rockjs {
namespace {
using N = Native;
using Clock = std::chrono::steady_clock;
static constexpr MethodDeclaration methods[] = {
    {"add", N::AtomicAdd, 3},
    {"and", N::AtomicAnd, 3},
    {"or", N::AtomicOr, 3},
    {"sub", N::AtomicSub, 3},
    {"xor", N::AtomicXor, 3},
    {"exchange", N::AtomicExchange, 3},
    {"compareExchange", N::AtomicCompareExchange, 4},
    {"load", N::AtomicLoad, 2},
    {"store", N::AtomicStore, 3},
    {"isLockFree", N::AtomicIsLockFree, 1},
    {"pause", N::AtomicPause},
    {"wait", N::AtomicWait, 4},
    {"notify", N::AtomicNotify, 3},
    {"waitAsync", N::AtomicWaitAsync, 4},
};

bool integerLane(ElementType type) {
    switch (type) {
    case ElementType::Clamped:
    case ElementType::F16:
    case ElementType::F32:
    case ElementType::F64:
        return false;
    default:
        return true;
    }
}
double integerOrInfinity(double value) {
    double whole = std::trunc(value);
    return std::isnan(whole) || whole == 0 ? 0. : whole;
}
Clock::time_point deadlineFor(double timeout) {
    if (std::isnan(timeout) || timeout == INFINITY)
        return Clock::time_point::max();
    auto start = Clock::now();
    const std::chrono::duration<double, std::milli> span{std::max(0., timeout)};
    if (span >= Clock::time_point::max() - start)
        return Clock::time_point::max();
    return start + std::chrono::ceil<Clock::duration>(span);
}

// The caller holds the shared backing lock when operating on a shared lane.
template <class Word>
uint64_t accessLane(N method, std::byte *lane, uint64_t operand, uint64_t replacement) {
    Word old, value = Word(operand);
    std::memcpy(&old, lane, sizeof old);
    Word next;
    switch (method) {
    case N::AtomicAdd:
        next = Word(uint64_t(old) + value);
        break;
    case N::AtomicSub:
        next = Word(uint64_t(old) - value);
        break;
    case N::AtomicAnd:
        next = old & value;
        break;
    case N::AtomicOr:
        next = old | value;
        break;
    case N::AtomicXor:
        next = old ^ value;
        break;
    case N::AtomicCompareExchange:
        if (old != value)
            return old;
        next = Word(replacement);
        break;
    case N::AtomicStore:
    case N::AtomicExchange:
        next = value;
        break;
    default:
        return old;
    }
    std::memcpy(lane, &next, sizeof next);
    return old;
}

template <class Signed> Value signedNumber(uint64_t bits) {
    return Value::number(std::bit_cast<Signed>(std::make_unsigned_t<Signed>(bits)));
}
} // namespace

void Machine::installAtomics(IntrinsicExports &exports) {
    auto *atomics = make(Flavor::Plain, objectProto);
    exports.emplace_back("Atomics", obj(atomics));
    deferMethods(atomics, methods);
    atomics->define(propertyKey(tagSymbol), text("Atomics"), false, false, true);
}

Value Machine::atomicsBuiltin(Native method, std::span<const Value> args) {
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    if (method == N::AtomicIsLockFree) {
        auto size = integerOrInfinity(number(arg(0)));
        return Value::boolean(size == 4 || (size == 1 && std::atomic<uint8_t>::is_always_lock_free) ||
                              (size == 2 && std::atomic<uint16_t>::is_always_lock_free) ||
                              (size == 8 && std::atomic<uint64_t>::is_always_lock_free));
    }
    if (method == N::AtomicPause) {
        auto count = arg(0);
        if (!count.is(Tag::Undefined) && (!count.is(Tag::Number) || !std::isfinite(count.asNumber()) ||
                                          std::trunc(count.asNumber()) != count.asNumber()))
            error("TypeError", "pause count is not an integer");
#if defined(__GNUC__) && defined(__aarch64__)
        asm volatile("yield");
#elif defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
        asm volatile("pause");
#endif
        return {};
    }

    auto target = arg(0);
    auto *view = target.is(Tag::Object) ? payloadIf<ViewObject>(target.object()) : nullptr;
    if (!view || view->outOfBounds())
        error("TypeError", "expected an in-bounds integer typed array");
    auto &buffer = payload<BufferObject>(view->buffer);
    bool waiting = method == N::AtomicWait || method == N::AtomicWaitAsync;
    if (waiting || method == N::AtomicNotify) {
        if (view->type != ElementType::I32 && view->type != ElementType::BigI64)
            error("TypeError", "expected Int32Array or BigInt64Array");
        if (waiting && !buffer.shared())
            error("TypeError", "expected a shared array buffer");
    } else if (!integerLane(view->type))
        error("TypeError", "expected integer elements");
    else if (method != N::AtomicLoad && buffer.isImmutable())
        error("TypeError", "cannot write to an immutable buffer");

    // Keep the length read before calling a user-defined index conversion.
    uint32_t length = view->length();
    auto index = toIndex(arg(1));
    if (index >= length)
        error("RangeError", "atomic index outside the view");
    auto width = elementSize(view->type);
    auto offset = view->offset + uint32_t(index) * width;
    if (method == N::AtomicNotify) {
        double count = arg(2).is(Tag::Undefined) ? INFINITY : integerOrInfinity(number(arg(2)));
        if (!buffer.shared() || count <= 0)
            return Value::number(0);
        auto woken = AtomicWaitQueue::shared().notify(buffer.sharedBacking(), offset, count);
        while (!atomicWaiters.empty() && waitForAtomicDeadline(false)) {}
        return Value::number(woken);
    }

    auto coerce = [&](size_t i) {
        return view->bigElements() ? toBigInt(arg(i)) : Value::constant(integerOrInfinity(number(arg(i))));
    };
    auto bits = [&](Value value) {
        return view->bigElements() ? value.big().low64() : uint64_t(uint32(value.asNumber()));
    };
    Value operand;
    uint64_t raw = 0, replacement = 0;
    if (method != N::AtomicLoad) {
        operand = coerce(2);
        raw = bits(operand);
        if (method == N::AtomicCompareExchange)
            replacement = bits(coerce(3));
    }

    if (waiting) {
        double timeout = number(arg(3));
        const bool synchronous = method == N::AtomicWait;
        if (synchronous && !agent.allowBlockingAtomics)
            error("TypeError", "the current agent cannot block");
        auto &queue = AtomicWaitQueue::shared();
        auto backing = buffer.sharedBacking();
        std::shared_ptr<AtomicWaitTicket> ticket;
        const char *status = buffer.withSharedBytes([&](auto bytes, auto &lock) -> const char * {
            auto *lane = bytes.data() + offset;
            auto old = width == 4 ? accessLane<uint32_t>(N::AtomicLoad, lane, 0, 0)
                                  : accessLane<uint64_t>(N::AtomicLoad, lane, 0, 0);
            if (old != raw)
                return "not-equal";
            if (timeout <= 0)
                return "timed-out";
            ticket = queue.enqueue(std::move(backing), offset, deadlineFor(timeout), lock);
            if (!synchronous)
                return nullptr;
            auto result = queue.wait(ticket, lock, stopAgent);
            if (result == AtomicWake::Interrupted)
                interruptAgent();
            return result == AtomicWake::Notified ? "ok" : "timed-out";
        });
        if (synchronous)
            return text(status);
        bool pending = status == nullptr;
        Value value;
        if (pending) {
            try {
                if (!promisePrototype)
                    globalInitializers.load(IntrinsicFamily::Promise);
                value = obj(heap.make<PromiseObject>(promisePrototype));
                atomicWaiters.push_back({ticket, value});
            } catch (...) {
                queue.cancel(ticket);
                throw;
            }
        } else
            value = text(status);
        auto *result = plain(objectProto);
        result->define("async", Value::boolean(pending));
        result->define("value", value);
        return obj(result);
    }

    if (view->outOfBounds())
        error("TypeError", "atomic buffer was detached or the view is out of bounds");
    if (offset + width > buffer.size())
        error("RangeError", "atomic index outside the backing buffer");
    if (method == N::AtomicLoad)
        return typedElement(*view, uint32_t(index));
    auto old = buffer.editBytes([&](auto bytes) {
        auto *lane = bytes.data() + offset;
        switch (width) {
        case 1: return accessLane<uint8_t>(method, lane, raw, replacement);
        case 2: return accessLane<uint16_t>(method, lane, raw, replacement);
        case 4: return accessLane<uint32_t>(method, lane, raw, replacement);
        default: return accessLane<uint64_t>(method, lane, raw, replacement);
        }
    });
    if (method == N::AtomicStore)
        return operand;
    switch (view->type) {
    case ElementType::I8:
        return signedNumber<int8_t>(old);
    case ElementType::I16:
        return signedNumber<int16_t>(old);
    case ElementType::I32:
        return signedNumber<int32_t>(old);
    case ElementType::BigI64:
        return big(old >> 63 ? BigInt(0 - old).minus() : BigInt(old));
    case ElementType::BigU64:
        return big(BigInt(old));
    default:
        return Value::number(old);
    }
}

void Machine::queueAtomicWake(Value promise, bool timedOut) {
    enqueueJob(
        {PromiseJob::Kind::Resolve, text(timedOut ? "timed-out" : "ok"), {}, {promise, {}, {}}});
}

bool Machine::waitForAtomicDeadline(bool block, std::chrono::steady_clock::time_point until) {
    std::vector<std::shared_ptr<AtomicWaitTicket>> tickets;
    tickets.reserve(atomicWaiters.size());
    for (const auto &waiter : atomicWaiters)
        tickets.push_back(waiter.ticket);
    auto *active = agent.testAgents ? &agent.testAgents->activeAgents() : nullptr;
    auto ready = AtomicWaitQueue::shared().waitAny(tickets, active, stopAgent, block, until);
    checkAgentStop();
    if (!ready)
        return false;
    auto [index, wake] = *ready;
    queueAtomicWake(atomicWaiters[index].promise, wake != AtomicWake::Notified);
    atomicWaiters.erase(atomicWaiters.begin() + index);
    return true;
}
} // namespace rockjs
