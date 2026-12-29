#include "runtime/atomic_wait.hpp"
#include <algorithm>
#include <cassert>

namespace rockjs {
namespace {
constexpr auto stopPollInterval = std::chrono::milliseconds(10);
}

AtomicWaitQueue &AtomicWaitQueue::shared() {
    static AtomicWaitQueue queue;
    return queue;
}

AtomicWaitQueue::Ticket AtomicWaitQueue::enqueue(std::shared_ptr<SharedBufferBytes> backing, size_t offset,
                                                AtomicClock::time_point deadline, const Lock &lock) {
    assert(lock.owns_lock() && lock.mutex() == &BufferStorage::sharedAccess());
    auto ticket = std::make_shared<AtomicWaitTicket>(AtomicWaitTicket{std::move(backing), offset, deadline});
    waiting.push_back(ticket);
    return ticket;
}

void AtomicWaitQueue::finish(const Ticket &ticket, AtomicWake result) {
    ticket->result = result;
    ticket->order = ++nextOrder;
}

AtomicWake AtomicWaitQueue::wait(const Ticket &ticket, Lock &lock, const std::atomic<bool> *stop) {
    const auto ready = [&] { return ticket->result != AtomicWake::Pending || (stop && stop->load()); };
    if (stop) {
        for (auto now = AtomicClock::now(); !ready() && now < ticket->deadline; now = AtomicClock::now())
            changed.wait_until(lock, std::min(ticket->deadline, now + stopPollInterval), ready);
    } else if (ticket->deadline == AtomicClock::time_point::max())
        changed.wait(lock, ready);
    else
        changed.wait_until(lock, ticket->deadline, ready);
    if (ticket->result == AtomicWake::Pending) {
        finish(ticket, stop && stop->load() ? AtomicWake::Interrupted : AtomicWake::TimedOut);
        std::erase(waiting, ticket);
    }
    return ticket->result;
}

std::optional<std::pair<size_t, AtomicWake>> AtomicWaitQueue::waitAny(std::span<const Ticket> tickets,
        const std::atomic<size_t> *active, const std::atomic<bool> *stop, bool block, AtomicClock::time_point until) {
    Lock lock(BufferStorage::sharedAccess());
    while (!(stop && stop->load())) {
        const auto now = AtomicClock::now();
        auto deadline = until;
        size_t first = tickets.size();
        for (size_t i = 0; i < tickets.size(); ++i) {
            const auto &ticket = tickets[i];
            if (ticket->result == AtomicWake::Pending && ticket->deadline <= now) {
                finish(ticket, AtomicWake::TimedOut);
                std::erase(waiting, ticket);
            }
            if (ticket->result == AtomicWake::Pending)
                deadline = std::min(deadline, ticket->deadline);
            else if (first == tickets.size() || ticket->order < tickets[first]->order)
                first = i;
        }
        if (first != tickets.size())
            return std::pair(first, tickets[first]->result);
        if (!block || now >= until)
            return std::nullopt;
        if (deadline == AtomicClock::time_point::max() && (!active || !active->load()))
            break;
        if (stop)
            deadline = std::min(deadline, now + stopPollInterval);
        if (deadline != AtomicClock::time_point::max())
            changed.wait_until(lock, deadline);
        else
            changed.wait(lock);
    }
    return std::nullopt;
}

size_t AtomicWaitQueue::notify(const std::shared_ptr<SharedBufferBytes> &backing, size_t offset, double limit) {
    Lock lock(BufferStorage::sharedAccess());
    const auto now = AtomicClock::now();
    size_t woken = 0;
    std::erase_if(waiting, [&](const auto &ticket) {
        if (ticket->backing != backing || ticket->offset != offset)
            return false;
        if (ticket->deadline <= now) {
            finish(ticket, AtomicWake::TimedOut);
            return true;
        }
        if (woken >= limit)
            return false;
        finish(ticket, AtomicWake::Notified);
        ++woken;
        return true;
    });
    if (woken)
        changed.notify_all();
    return woken;
}

void AtomicWaitQueue::cancel(const Ticket &ticket) {
    Lock lock(BufferStorage::sharedAccess());
    if (ticket->result == AtomicWake::Pending) {
        finish(ticket, AtomicWake::Interrupted);
        std::erase(waiting, ticket);
    }
}

void AtomicWaitQueue::wakePollers() {
    Lock lock(BufferStorage::sharedAccess());
    changed.notify_all();
}
} // namespace rockjs
