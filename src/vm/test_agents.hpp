#pragma once
#include "runtime/bigint.hpp"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <variant>
#include <vector>

namespace rockjs {

class SharedBufferBytes;
struct AgentMessage {
    std::shared_ptr<SharedBufferBytes> buffer;
    std::variant<int32_t, BigInt> value;
};
struct TestAgentWorker {
    std::deque<AgentMessage> inbox;
    bool online = false, finished = false;
    std::jthread thread;
};

class TestAgents {
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::unique_ptr<TestAgentWorker>> workers;
    std::deque<std::u16string> reports;
    std::optional<std::string> failure;
    std::atomic<bool> stopping = false;
    std::atomic<size_t> active = 0;

    void checkFailure() const;

  public:
    ~TestAgents();
    void start(std::string source);
    void broadcast(const AgentMessage &message);
    AgentMessage receive(TestAgentWorker &worker);
    void report(std::u16string result);
    std::optional<std::u16string> getReport();
    void leave(TestAgentWorker &worker);
    bool stopped() const { return stopping.load(std::memory_order_acquire); }
    const std::atomic<bool> &stopFlag() const { return stopping; }
    const std::atomic<size_t> &activeAgents() const { return active; }
    void sleep(double milliseconds);
};
} // namespace rockjs
