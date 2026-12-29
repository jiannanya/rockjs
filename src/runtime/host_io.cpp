#include "runtime/host_io.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <system_error>

namespace rockjs {
void HostIo::set(int descriptor, bool write, HostTimers::Task task) {
    if (task.realm) {
        watched[descriptor][write] = task;
        return;
    }
    const auto found = watched.find(descriptor);
    if (found == watched.end())
        return;
    found->second[write] = {};
    if (!found->second[!write].realm)
        watched.erase(found);
}

void HostIo::trace(Marker &marker) const {
    for (const auto &entry : watched)
        for (const auto &callback : entry.second) {
            marker.mark(callback.realm);
            marker.mark(callback.target);
        }
}

std::optional<HostTimers::Task> HostIo::wait(HostTimers::Clock::time_point deadline,
                                           int signalDescriptor, int workerDescriptor) {
#ifndef _WIN32
    using Clock = HostTimers::Clock;
    interests.clear();
    if (signalDescriptor >= 0)
        interests.push_back({signalDescriptor, POLLIN, 0});
    if (workerDescriptor >= 0)
        interests.push_back({workerDescriptor, POLLIN, 0});
    auto waitFor = [&](const auto &entry) {
        const auto &[fd, callbacks] = entry;
        const auto events = short((callbacks[0].realm ? POLLIN : 0) | (callbacks[1].realm ? POLLOUT : 0));
        interests.push_back({fd, events, 0});
    };
    const auto afterLast = watched.upper_bound(lastDescriptor);
    std::for_each(afterLast, watched.end(), waitFor);
    std::for_each(watched.begin(), afterLast, waitFor);
    int timeout = -1;
    if (deadline != Clock::time_point::max()) {
        const auto now = Clock::now();
        timeout = deadline <= now ? 0 : int(std::min<int64_t>(INT_MAX,
            std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count()));
    }
    const int count = ::poll(interests.data(), nfds_t(interests.size()), timeout);
    if (count < 0 && errno != EINTR)
        throw std::system_error(errno, std::generic_category(), "poll");
    if (count <= 0)
        return {};
    for (auto event : interests) {
        if (event.fd == signalDescriptor || event.fd == workerDescriptor) {
            if (event.revents)
                return {};
            continue;
        }
        if (event.revents & POLLNVAL) {
            watched.erase(event.fd);
            continue;
        }
        if (!event.revents)
            continue;
        const auto &callbacks = watched.at(event.fd);
        const bool read = callbacks[0].realm && (event.revents & (POLLIN | POLLHUP | POLLERR));
        const bool write = callbacks[1].realm && (event.revents & (POLLOUT | POLLHUP | POLLERR));
        if (read || write) {
            const bool useWriter = write && (!read || (event.fd == lastDescriptor && !lastWrite));
            lastDescriptor = event.fd;
            lastWrite = useWriter;
            return callbacks[useWriter];
        }
    }
#else
    (void)deadline;
    (void)signalDescriptor;
    (void)workerDescriptor;
#endif
    return {};
}

Value Machine::hostIoBuiltin(Native method, Value descriptor, Value callback) {
    const auto fd = int32_t(uint32(number(descriptor)));
    const bool remove = callback.is(Tag::Null);
    if (fd < 0 && !remove)
        error("RangeError", "invalid file descriptor");
    if (!remove && (!callback.is(Tag::Object) || !callback.object()->callable()))
        error("TypeError", "file descriptor callback must be a function");
    if (!agent.hostIo && !remove)
        agent.hostIo = std::make_unique<HostIo>();
    if (agent.hostIo) {
        const auto task = remove ? HostTimers::Task{} : HostTimers::Task{realmRecord, callback, false};
        agent.hostIo->set(fd, method == Native::OsSetWriteHandler, task);
    }
    return {};
}
} // namespace rockjs
