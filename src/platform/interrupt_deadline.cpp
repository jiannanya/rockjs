#include "rockjs/interrupt_deadline.hpp"
#include <algorithm>
#include <mutex>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <system_error>
#else
#include <condition_variable>
#include <thread>
#endif

namespace rockjs {
// Reuse one timer across all contexts on a thread. The bytecode dispatch,
// native loops, parser and regex engine still poll the same atomic flag.
struct InterruptDeadline::Monitor {
    std::mutex mutex;
    InterruptDeadline *active{};

    bool pending() const noexcept {
        return active && !active->expired && active->until != Clock::time_point::max();
    }
    void poll() noexcept {
        if (active && !active->expired && Clock::now() >= active->until) {
            active->flag.store(true, std::memory_order_relaxed);
            active->expired = true;
        }
    }

#ifdef _WIN32
    // Windows can destroy thread locals under the loader lock. Joining
    // another thread there can deadlock on DLL_THREAD_DETACH. Drain the
    // OS timer at the end of the last evaluation, before thread teardown.
    static void CALLBACK elapsed(PTP_CALLBACK_INSTANCE, void *context, PTP_TIMER) {
        auto &self = *static_cast<Monitor *>(context);
        std::lock_guard lock(self.mutex);
        self.poll();
        // A callback for an earlier deadline can arrive after a rearm.
        if (self.pending())
            self.changed();
    }
    PTP_TIMER timer = CreateThreadpoolTimer(elapsed, this, nullptr);
    Monitor() {
        if (!timer)
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category());
    }
    void changed() noexcept {
        if (!pending()) {
            SetThreadpoolTimer(timer, nullptr, 0, 0);
            return;
        }
        using Ticks = std::chrono::duration<long long, std::ratio<1, 10000000>>;
        const auto ticks = std::chrono::ceil<Ticks>(active->until - Clock::now()).count();
        LARGE_INTEGER due;
        due.QuadPart = -std::max(1LL, ticks);
        FILETIME time{due.LowPart, static_cast<DWORD>(due.HighPart)};
        SetThreadpoolTimer(timer, &time, 0, 0);
    }
    void drain() noexcept { WaitForThreadpoolTimerCallbacks(timer, TRUE); }
    ~Monitor() { CloseThreadpoolTimer(timer); }
#else
    std::condition_variable event;
    bool stopping{};
    std::thread worker{[this] {
        std::unique_lock lock(mutex);
        while (!stopping) {
            if (!pending()) {
                event.wait(lock);
                continue;
            }
            // The deadline object can go away while wait_until releases the lock.
            const auto next = active->until;
            if (event.wait_until(lock, next) == std::cv_status::timeout)
                poll();
        }
    }};
    void changed() noexcept { event.notify_one(); }
    void drain() noexcept {}
    ~Monitor() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        changed();
        worker.join();
    }
#endif
};

InterruptDeadline::Monitor &InterruptDeadline::monitor() {
    thread_local Monitor instance;
    return instance;
}

InterruptDeadline::InterruptDeadline(std::atomic<bool> &interrupt, std::chrono::milliseconds duration)
    : flag(interrupt) {
    const auto now = Clock::now();
    const auto room = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - now);
    until = duration >= room ? Clock::time_point::max() : now + std::max(duration, std::chrono::milliseconds::zero());
    auto &timer = monitor();
    std::lock_guard lock(timer.mutex);
    previous = timer.active;
    if (!previous || &previous->flag != &flag)
        flag.store(false, std::memory_order_relaxed);
    if (previous)
        until = std::min(until, previous->until);
    timer.active = this;
    if (until <= now)
        timer.poll();
    timer.changed();
}

InterruptDeadline::~InterruptDeadline() {
    auto &timer = monitor();
    {
        std::lock_guard lock(timer.mutex);
        timer.active = previous;
        timer.changed();
    }
    if (!previous)
        timer.drain();
}
} // namespace rockjs
