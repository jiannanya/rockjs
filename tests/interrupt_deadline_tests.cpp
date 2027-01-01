#include "rockjs/engine.hpp"
#include "rockjs/interrupt_deadline.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <iostream>
#include <sstream>
#include <thread>

using namespace std::chrono_literals;

namespace {
bool fired(const std::atomic<bool> &flag) {
    const auto limit = std::chrono::steady_clock::now() + 3s;
    while (!flag.load(std::memory_order_relaxed)) {
        if (std::chrono::steady_clock::now() >= limit)
            return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

bool exercise() {
    using rockjs::InterruptDeadline;
    std::atomic<bool> flag{true}, other{true};
    {
        InterruptDeadline zero(flag, 0ms);
        if (!flag)
            return false;
    }
    {
        InterruptDeadline outer(flag, std::chrono::milliseconds::max());
        if (flag)
            return false;
        flag = true;
        InterruptDeadline nested(flag, 30s);
        if (!flag)
            return false;
    }
    {
        InterruptDeadline outer(flag, 20ms);
        {
            InterruptDeadline nested(other, 30s);
            if (!fired(other))
                return false;
        }
        if (!fired(flag))
            return false;
    }
    {
        InterruptDeadline outer(flag, 30s);
        for (int i = 0; i < 256; ++i) {
            InterruptDeadline nested(other, 1ms);
        }
        other = false;
        std::this_thread::sleep_for(10ms);
        if (flag || other)
            return false;
    }
    std::ostringstream output;
    rockjs::RunOptions options;
    options.interruptFlag = &flag;
    rockjs::Context context(output, options);
    try {
        InterruptDeadline deadline(flag, 10ms);
        context.evaluateScript("for (;;) {}");
        return false;
    } catch (const rockjs::HostInterrupt &) {
    }
    InterruptDeadline deadline(flag, 30s);
    return context.evaluateScript("6 * 7").asNumber() == 42;
}
} // namespace

int main() {
    // Exercise concurrent timers, then tear down and join each owner. In
    // particular this must not wait for a second thread during Windows TLS cleanup.
    for (int round = 0; round < 4; ++round) {
        std::atomic<int> passed{};
        std::array<std::thread, 4> workers;
        for (auto &worker : workers)
            worker = std::thread([&] { passed += exercise(); });
        for (auto &worker : workers)
            worker.join();
        if (passed != 4)
            return 1;
    }
    std::cout << "Nested deadlines, interruption, recovery and worker shutdown passed\n";
}
