#pragma once
#include <atomic>
#include <chrono>

namespace rockjs {
// Place this scope around evaluation on the owning thread. Use the same
// flag for RunOptions::interruptFlag and, if installed, the AST functions.
// A new outermost scope resets the flag. Nested scopes inherit the earlier
// deadline and do not clear a pending interrupt on the same flag. The flag
// must outlive the scope. Expiry requests cooperative interruption.
class InterruptDeadline final {
    using Clock = std::chrono::steady_clock;
    struct Monitor;
    static Monitor &monitor();
    std::atomic<bool> &flag;
    Clock::time_point until;
    InterruptDeadline *previous{};
    bool expired{};

public:
    InterruptDeadline(std::atomic<bool> &, std::chrono::milliseconds);
    ~InterruptDeadline();
    InterruptDeadline(const InterruptDeadline &) = delete;
    InterruptDeadline &operator=(const InterruptDeadline &) = delete;
};
} // namespace rockjs
