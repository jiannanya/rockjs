#pragma once
#include "runtime/buffer_storage.hpp"
#include <chrono>
#include <condition_variable>
#include <deque>

namespace rockjs {

enum class AtomicWake { Pending, Notified, TimedOut, Interrupted };
using AtomicClock = std::chrono::steady_clock;

struct AtomicWaitTicket {
    std::shared_ptr<SharedBufferBytes> backing;
    size_t offset;
    AtomicClock::time_point deadline;
    AtomicWake result = AtomicWake::Pending;
    uint64_t order = 0;
};

class AtomicWaitQueue {
    using Ticket = std::shared_ptr<AtomicWaitTicket>;
    std::condition_variable changed;
    std::deque<Ticket> waiting;
    uint64_t nextOrder = 0;

    void finish(const Ticket &ticket, AtomicWake result);

  public:
    using Lock = std::unique_lock<std::mutex>;
    static AtomicWaitQueue &shared();
    Ticket enqueue(std::shared_ptr<SharedBufferBytes> backing, size_t offset, AtomicClock::time_point deadline,
                   const Lock &);
    AtomicWake wait(const Ticket &, Lock &, const std::atomic<bool> *stop);
    std::optional<std::pair<size_t, AtomicWake>> waitAny(std::span<const Ticket>, const std::atomic<size_t> *active,
        const std::atomic<bool> *stop, bool block, AtomicClock::time_point until = AtomicClock::time_point::max());
    size_t notify(const std::shared_ptr<SharedBufferBytes> &, size_t offset, double limit);
    void cancel(const Ticket &);
    void wakePollers();
};
} // namespace rockjs
