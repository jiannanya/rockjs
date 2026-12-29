#pragma once
#include "runtime/host_timers.hpp"
#include <optional>
#ifndef _WIN32
#include <signal.h>
#endif

namespace rockjs {
class HostSignals {
#ifndef _WIN32
    struct Registration {
        struct sigaction previous{};
        HostTimers::Task task{};
    };
    std::map<int, Registration> registrations;
    size_t callbackCount = 0;
#endif

  public:
    static constexpr int limit = 64;
    enum class Action { Default, Ignore, Notify };
    enum class Status { Ok, InUse, NoChannel };

    ~HostSignals();
    static bool onMainThread();
    Status set(int signal, Action, HostTimers::Task);
    int wakeDescriptor() const;
    std::optional<HostTimers::Task> take();
    void trace(Marker &) const;
};
} // namespace rockjs
