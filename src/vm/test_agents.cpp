#include "vm/test_agents.hpp"
#include "rockjs/engine.hpp"
#include "frontend/lexer.hpp"
#include "runtime/atomic_wait.hpp"
#include "runtime/object_payload.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <bit>
#include <cmath>

namespace rockjs {

TestAgents::~TestAgents() {
    {
        std::lock_guard lock(mutex);
        stopping.store(true, std::memory_order_release);
    }
    changed.notify_all();
    AtomicWaitQueue::shared().wakePollers();
    for (auto &worker : workers)
        if (worker->thread.joinable())
            worker->thread.join();
}

void TestAgents::checkFailure() const {
    if (failure)
        throw Error(*failure);
    if (stopped())
        throw Error("agent has been stopped");
}

void TestAgents::start(std::string source) {
    std::unique_lock lock(mutex);
    checkFailure();
    if (activeAccount)
        activeAccount->prepareForWorker();
    auto next = std::make_unique<TestAgentWorker>();
    auto &worker = *next;
    workers.push_back(std::move(next));
    ++active;
    try {
        worker.thread = std::jthread([this, &worker, input = std::move(source), account = activeAccount] {
            AccountScope scope(account);
            try {
                auto program = compileScript(input, "<agent>", false);
                Agent agent;
                agent.testAgents = this;
                agent.testWorker = &worker;
                agent.allowBlockingAtomics = true;
                std::string output;
                Output log{&output, [](void *destination, std::string_view text) {
                    static_cast<std::string *>(destination)->append(text);
                }};
                Machine machine(agent, program, log, {}, false, true);
                {
                    std::lock_guard started(mutex);
                    worker.online = true;
                }
                changed.notify_all();
                machine.run();
            } catch (const std::exception &error) {
                std::lock_guard failed(mutex);
                if (!stopped() && !failure)
                    failure = error.what();
            }
            leave(worker);
        });
    } catch (...) {
        --active;
        workers.pop_back();
        throw;
    }
    changed.wait(lock, [&] { return worker.online || worker.finished; });
    checkFailure();
}

void TestAgents::broadcast(const AgentMessage &message) {
    std::unique_lock lock(mutex);
    checkFailure();
    for (auto &worker : workers)
        if (!worker->finished)
            worker->inbox.push_back(message);
    changed.notify_all();
    changed.wait(lock, [&] {
        return stopped() || failure || std::ranges::all_of(workers, [](const auto &worker) {
            return worker->finished || worker->inbox.empty();
        });
    });
    checkFailure();
}

AgentMessage TestAgents::receive(TestAgentWorker &worker) {
    std::unique_lock lock(mutex);
    changed.wait(lock, [&] { return stopped() || failure || !worker.inbox.empty(); });
    checkFailure();
    auto value = std::move(worker.inbox.front());
    worker.inbox.pop_front();
    changed.notify_all();
    return value;
}

void TestAgents::report(std::u16string result) {
    std::lock_guard lock(mutex);
    reports.push_back(std::move(result));
    changed.notify_all();
}

std::optional<std::u16string> TestAgents::getReport() {
    std::lock_guard lock(mutex);
    checkFailure();
    if (reports.empty())
        return std::nullopt;
    auto message = std::move(reports.front());
    reports.pop_front();
    return message;
}

void TestAgents::leave(TestAgentWorker &worker) {
    {
        std::lock_guard lock(mutex);
        if (worker.finished)
            return;
        worker.finished = true;
        worker.inbox.clear();
        --active;
    }
    changed.notify_all();
    AtomicWaitQueue::shared().wakePollers();
}

void TestAgents::sleep(double milliseconds) {
    if (!(milliseconds > 0))
        return;
    std::unique_lock lock(mutex);
    using Clock = std::chrono::steady_clock;
    const std::chrono::duration<double, std::milli> duration{milliseconds};
    if (duration < Clock::time_point::max() - Clock::now())
        changed.wait_for(lock, duration, [&] { return stopped(); });
    else
        changed.wait(lock, [&] { return stopped(); });
}

void Machine::installTestAgent(Object *host) {
    using N = Native;
    auto *controller = make(Flavor::Plain, objectProto);
    host->define("agent", obj(controller));
    deferMethod(controller, "sleep", N::HostAgentSleep, 1);
    deferMethod(controller, "monotonicNow", N::Clock);
    if (agent.testWorker) {
        deferMethod(controller, "receiveBroadcast", N::HostAgentReceive, 1);
        deferMethod(controller, "report", N::HostAgentReport, 1);
        deferMethod(controller, "leaving", N::HostAgentLeaving);
    } else {
        deferMethod(controller, "start", N::HostAgentStart, 1);
        deferMethod(controller, "broadcast", N::HostAgentBroadcast, 2);
        deferMethod(controller, "getReport", N::HostAgentGetReport);
    }
}

Value Machine::testAgentBuiltin(Native method, std::span<const Value> args) {
    using N = Native;
    auto argument = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    if (!agent.testAgents) {
        agent.ownedTestAgents = std::make_unique<TestAgents>();
        agent.testAgents = agent.ownedTestAgents.get();
    }
    auto &group = *agent.testAgents;
    try {
        switch (method) {
        case N::HostAgentStart:
            group.start(utf8(toString(argument(0))));
            return {};
        case N::HostAgentBroadcast: {
            auto value = argument(0);
            auto *storage = value.is(Tag::Object) ? payloadIf<BufferObject>(value.object()) : nullptr;
            if (!storage || !storage->shared())
                error("TypeError", "broadcast requires a SharedArrayBuffer");
            auto argumentValue = argument(1);
            std::variant<int32_t, BigInt> word;
            if (argumentValue.is(Tag::BigInt))
                word = argumentValue.big().copy();
            else
                word = std::bit_cast<int32_t>(uint32(number(argumentValue)));
            group.broadcast({storage->sharedBacking(), std::move(word)});
            return {};
        }
        case N::HostAgentGetReport:
            if (auto message = group.getReport())
                return string(std::move(*message));
            return Value::null();
        case N::HostAgentReceive: {
            auto callback = argument(0);
            if (!callback.is(Tag::Object) || !callback.object()->callable())
                error("TypeError", "receiveBroadcast requires a callback");
            auto delivered = group.receive(*agent.testWorker);
            if (!sharedBufferProto)
                globalInitializers.load(IntrinsicFamily::SharedBuffers);
            auto *buffer = make(Flavor::Buffer, sharedBufferProto);
            auto &storage = payload<BufferObject>(buffer);
            storage.attach(std::move(delivered.buffer));
            buffer->length = uint32_t(storage.size());
            auto payload = std::holds_alternative<BigInt>(delivered.value)
                ? big(std::get<BigInt>(std::move(delivered.value)))
                : Value::number(std::get<int32_t>(delivered.value));
            Value parameters[] = {obj(buffer), payload};
            call(callback, {}, parameters);
            return {};
        }
        case N::HostAgentReport:
            group.report(toString(argument(0)));
            return {};
        case N::HostAgentLeaving:
            group.leave(*agent.testWorker);
            return {};
        case N::HostAgentSleep:
            group.sleep(number(argument(0)));
            return {};
        default:
            throw Error("invalid agent method");
        }
    } catch (const MemoryLimitExceeded &) {
        throw;
    } catch (const Error &failure) {
        if (stopAgent && group.stopped())
            throw;
        error("Error", failure.what());
    }
}
} // namespace rockjs
