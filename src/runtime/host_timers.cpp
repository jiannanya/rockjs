#include "runtime/host_timers.hpp"
#include "runtime/host_io.hpp"
#include "runtime/host_signals.hpp"
#include "runtime/host_workers.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <thread>

namespace rockjs {
uint32_t HostTimers::schedule(Clock::time_point due, Task task) {
    do {
        ++lastHandle;
    } while (lastHandle == 0 || handles.contains(lastHandle));
    const auto position = scheduled.emplace(std::pair(due, lastHandle), task).first;
    try {
        handles.emplace(lastHandle, position);
    } catch (...) {
        scheduled.erase(position);
        throw;
    }
    return lastHandle;
}

void HostTimers::cancel(uint32_t handle) {
    auto found = handles.find(handle);
    if (found == handles.end())
        return;
    scheduled.erase(found->second);
    handles.erase(found);
}

HostTimers::Task HostTimers::takeNext() {
    const auto first = scheduled.begin();
    const auto task = first->second;
    handles.erase(first->first.second);
    scheduled.erase(first);
    return task;
}

void HostTimers::trace(Marker &marker) const {
    for (const auto &[key, task] : scheduled) {
        marker.mark(task.realm);
        marker.mark(task.target);
    }
}

namespace {
HostTimers::Clock::time_point delayDeadline(double delay) {
    using Clock = HostTimers::Clock;
    using Milliseconds = std::chrono::duration<long double, std::milli>;
    const auto now = Clock::now();
    if (!(delay > 0) || !std::isfinite(delay))
        return now;
    const double integral = std::trunc(delay);
    if (integral >= Milliseconds(Clock::duration::max()).count())
        return Clock::time_point::max();
    const auto wait = std::chrono::duration_cast<Clock::duration>(Milliseconds(integral));
    return now > Clock::time_point::max() - wait ? Clock::time_point::max() : now + wait;
}
constexpr auto stopPollInterval = std::chrono::milliseconds(10);
} // namespace

Value Machine::hostTimerBuiltin(Native method, Value first, Value second) {
    if (method == Native::OsClearTimeout) {
        const auto handle = uint32(number(first));
        if (agent.hostTimers)
            agent.hostTimers->cancel(handle);
        return {};
    }
    const bool callback = method == Native::OsSetTimeout;
    if (callback && (!first.is(Tag::Object) || !first.object()->callable()))
        error("TypeError", "timer callback must be a function");
    const auto due = delayDeadline(number(callback ? second : first));
    if (method == Native::OsSleep) {
        if (stopAgent) {
            using Clock = HostTimers::Clock;
            for (auto now = Clock::now(); now < due; now = Clock::now()) {
                checkAgentStop();
                std::this_thread::sleep_until(std::min(due, now + stopPollInterval));
            }
            checkAgentStop();
        } else
            std::this_thread::sleep_until(due);
        return Value::number(0);
    }
    if (!agent.hostTimers)
        agent.hostTimers = std::make_unique<HostTimers>();
    if (callback)
        return Value::number(agent.hostTimers->schedule(due, {realmRecord, first, false}));
    if (!promisePrototype)
        globalInitializers.load(IntrinsicFamily::Promise);
    const auto promise = obj(heap.make<PromiseObject>(promisePrototype));
    agent.hostTimers->schedule(due, {realmRecord, promise, true});
    return promise;
}

bool Machine::runHostTask() {
    checkAgentStop();
    auto messageReady = [&]() {
        if (agent.hostWorkers) {
            if (auto task = agent.hostWorkers->take()) {
                auto &origin = static_cast<RealmRecord *>(task->realm)->machine;
                auto *event = origin.plain(origin.objectProto);
                event->define("data", origin.restoreValue(std::move(task->message)));
                Value argument = obj(event);
                origin.invokeHostCallback(task->handler, "uncaught worker exception", {&argument, 1});
                return true;
            }
        }
        return false;
    };
    auto signalReady = [&]() {
        if (agent.hostSignals) {
            if (auto signal = agent.hostSignals->take()) {
                invokeHostCallback(signal->target, "uncaught signal exception");
                return true;
            }
        }
        return false;
    };
    if (signalReady() || messageReady())
        return true;
    const bool timers = agent.hostTimers && !agent.hostTimers->empty();
    const bool descriptors = agent.hostIo && !agent.hostIo->empty();
    const int signalDescriptor = agent.hostSignals ? agent.hostSignals->wakeDescriptor() : -1;
    const int workerDescriptor = agent.hostWorkers ? agent.hostWorkers->wakeDescriptor() : -1;
    const bool workerListeners = agent.hostWorkers && agent.hostWorkers->hasListeners();
    const bool signalWaitsForAtomics = signalDescriptor >= 0 && !atomicWaiters.empty();
    if (!timers && !descriptors && !signalWaitsForAtomics && !workerListeners)
        return false;
    using Clock = HostTimers::Clock;
    const auto due = timers ? agent.hostTimers->nextDeadline() : Clock::time_point::max();
    if (descriptors || signalDescriptor >= 0 || workerDescriptor >= 0) {
        if (!atomicWaiters.empty() && waitForAtomicDeadline(false))
            return true;
        const auto now = Clock::now();
        if (now < due) {
            // The atomic wait queue can wake independently of a descriptor.
            const auto deadline = atomicWaiters.empty() && !stopAgent
                                      ? due : std::min(due, now + stopPollInterval);
            if (auto task = agent.hostIo->wait(deadline, signalDescriptor, workerDescriptor)) {
                checkAgentStop();
                invokeHostCallback(task->target, "uncaught I/O exception");
                return true;
            }
            checkAgentStop();
            if (signalReady() || messageReady())
                return true;
            if (!timers || Clock::now() < due)
                return timers || !agent.hostIo->empty() || signalWaitsForAtomics ||
                       (agent.hostWorkers && agent.hostWorkers->hasListeners());
        }
    } else {
        if (!atomicWaiters.empty() && waitForAtomicDeadline(true, due))
            return true;
        const auto wake = stopAgent ? std::min(due, Clock::now() + stopPollInterval) : due;
        std::this_thread::sleep_until(wake);
        checkAgentStop();
        if (wake < due)
            return true;
    }
    const auto task = agent.hostTimers->takeNext();
    if (task.resolve) {
        auto &origin = static_cast<RealmRecord *>(task.realm)->machine;
        origin.enqueueJob({PromiseJob::Kind::Resolve, {}, {}, {task.target, {}, {}}});
    } else {
        invokeHostCallback(task.target, "uncaught timer exception");
    }
    return true;
}

void Machine::invokeHostCallback(Value target, const char *fallback, std::span<const Value> arguments) {
    const size_t prefix = pins.size();
    pins.push_back(target);
    struct TaskRoot {
        std::vector<Value> &pins;
        size_t prefix;
        ~TaskRoot() { pins.resize(prefix); }
    } root{pins, prefix};
    pins.insert(pins.end(), arguments.begin(), arguments.end());
    try {
        call(target, {}, arguments);
    } catch (const Signal &failure) {
        std::string message;
        try {
            pins.push_back(failure.value);
            message = key(failure.value);
        } catch (const Signal &) {
            message = fallback;
        }
        message += '\n';
        std::fwrite(message.data(), 1, message.size(), stderr);
    }
}
} // namespace rockjs
