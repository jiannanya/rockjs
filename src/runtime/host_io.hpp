#pragma once
#include "runtime/host_timers.hpp"
#include <array>
#include <optional>
#ifndef _WIN32
#include <poll.h>
#include <vector>
#endif

namespace rockjs {
class HostIo {
    std::map<int, std::array<HostTimers::Task, 2>> watched;
#ifndef _WIN32
    std::vector<pollfd> interests;
#endif
    int lastDescriptor = -1;
    bool lastWrite = false;

  public:
    bool empty() const { return watched.empty(); }
    void set(int descriptor, bool write, HostTimers::Task);
    std::optional<HostTimers::Task> wait(HostTimers::Clock::time_point deadline,
                                        int signalDescriptor, int workerDescriptor);
    void trace(Marker &) const;
};
} // namespace rockjs
