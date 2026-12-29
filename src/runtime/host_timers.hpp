#pragma once
#include "runtime/tagged_value.hpp"
#include <chrono>
#include <map>
#include <unordered_map>

namespace rockjs {
class Marker;

class HostTimers {
  public:
    using Clock = std::chrono::steady_clock;
    struct Task {
        Cell *realm;
        Value target;
        bool resolve;
    };

  private:
    using Schedule = std::map<std::pair<Clock::time_point, uint32_t>, Task>;
    Schedule scheduled;
    std::unordered_map<uint32_t, Schedule::iterator> handles;
    uint32_t lastHandle = 0;

  public:
    bool empty() const { return scheduled.empty(); }
    Clock::time_point nextDeadline() const { return scheduled.begin()->first.first; }
    uint32_t schedule(Clock::time_point, Task);
    void cancel(uint32_t);
    Task takeNext();
    void trace(Marker &) const;
};
} // namespace rockjs
