#include "runtime/host_signals.hpp"
#include "runtime/host_io.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#ifndef _WIN32
#include <array>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <mutex>
#include <unistd.h>
#if defined(__APPLE__)
#include <pthread.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#else
#include <thread>
#endif
#endif

namespace rockjs {
#ifndef _WIN32
namespace {
static_assert(std::atomic<int>::is_always_lock_free && std::atomic<uint32_t>::is_always_lock_free);
constexpr int wordBits = 32;
std::array<std::atomic<uint32_t>, HostSignals::limit / wordBits> pending{};
std::atomic<int> wakeWriter{-1};
int wakeReader = -1;
HostSignals *owner = nullptr;
#if !defined(__APPLE__) && !defined(__linux__)
const auto mainThread = std::this_thread::get_id();
#endif

std::mutex &ownerMutex() {
    static std::mutex mutex;
    return mutex;
}

uint32_t signalBit(int signal) { return uint32_t(1) << (signal % wordBits); }

void notifySignal(int signal) noexcept {
    const auto preserved = errno;
    pending[signal / wordBits].fetch_or(signalBit(signal), std::memory_order_relaxed);
    const int descriptor = wakeWriter.load(std::memory_order_relaxed);
    if (descriptor >= 0) {
        const unsigned char byte = 0;
        const auto ignored = write(descriptor, &byte, 1);
        (void)ignored;
    }
    errno = preserved;
}

bool openChannel() {
    if (wakeReader >= 0)
        return true;
    int descriptors[2];
    if (pipe(descriptors) < 0)
        return false;
    for (int descriptor : descriptors) {
        if (fcntl(descriptor, F_SETFD, FD_CLOEXEC) < 0 || fcntl(descriptor, F_SETFL, O_NONBLOCK) < 0) {
            close(descriptors[0]);
            close(descriptors[1]);
            return false;
        }
    }
    // The notification descriptors stay open until process exit so a handler
    // already running in another thread can always finish writing its byte.
    wakeReader = descriptors[0];
    wakeWriter.store(descriptors[1], std::memory_order_relaxed);
    return true;
}
} // namespace
#endif

bool HostSignals::onMainThread() {
#if defined(_WIN32)
    return false;
#elif defined(__APPLE__)
    return pthread_main_np() != 0;
#elif defined(__linux__)
    return syscall(SYS_gettid) == getpid();
#else
    return std::this_thread::get_id() == mainThread;
#endif
}

HostSignals::~HostSignals() {
#ifndef _WIN32
    std::lock_guard lock(ownerMutex());
    if (owner != this)
        return;
    for (const auto &[signal, state] : registrations)
        sigaction(signal, &state.previous, nullptr);
    for (auto &word : pending)
        word.store(0, std::memory_order_relaxed);
    owner = nullptr;
#endif
}

HostSignals::Status HostSignals::set(int signal, Action action, HostTimers::Task task) {
#ifndef _WIN32
    std::lock_guard lock(ownerMutex());
    if (owner && owner != this)
        return Status::InUse;
    if (action == Action::Notify && !openChannel())
        return Status::NoChannel;

    struct sigaction next{}, previous{};
    next.sa_handler = action == Action::Notify ? notifySignal : action == Action::Ignore ? SIG_IGN : SIG_DFL;
    next.sa_flags = SA_RESTART;
    sigemptyset(&next.sa_mask);
    const auto [at, inserted] = registrations.try_emplace(signal);
    if (inserted)
        pending[signal / wordBits].fetch_and(~signalBit(signal), std::memory_order_relaxed);
    if (sigaction(signal, &next, &previous) != 0) {
        if (inserted)
            registrations.erase(at);
        return Status::Ok;
    }
    auto &state = at->second;
    if (inserted)
        state.previous = previous;
    if (state.task.realm)
        --callbackCount;
    state.task = task;
    if (task.realm)
        ++callbackCount;
    owner = this;
    return Status::Ok;
#else
    (void)signal;
    (void)action;
    (void)task;
    return Status::NoChannel;
#endif
}

int HostSignals::wakeDescriptor() const {
#ifndef _WIN32
    if (callbackCount)
        return wakeReader;
#endif
    return -1;
}

std::optional<HostTimers::Task> HostSignals::take() {
#ifndef _WIN32
    if (callbackCount) {
        std::array<unsigned char, 512> notifications;
        const auto ignored = read(wakeReader, notifications.data(), notifications.size());
        (void)ignored;
        for (const auto &[signal, state] : registrations) {
            if (!state.task.realm)
                continue;
            const auto bit = signalBit(signal);
            auto &word = pending[signal / wordBits];
            if ((word.load(std::memory_order_relaxed) & bit) &&
                (word.fetch_and(~bit, std::memory_order_relaxed) & bit))
                return state.task;
        }
    }
#endif
    return {};
}

void HostSignals::trace(Marker &marker) const {
#ifndef _WIN32
    for (const auto &[signal, state] : registrations) {
        marker.mark(state.task.realm);
        marker.mark(state.task.target);
    }
#else
    (void)marker;
#endif
}

Value Machine::hostSignalBuiltin(Value signal, Value callback) {
    if (!HostSignals::onMainThread())
        error("TypeError", "signals must be registered on the main thread");
    const auto id = int32_t(uint32(number(signal)));
    if (id < 0 || id >= HostSignals::limit)
        error("RangeError", "invalid signal number");

    using Action = HostSignals::Action;
    auto action = Action::Notify;
    if (callback.is(Tag::Null))
        action = Action::Default;
    else if (callback.is(Tag::Undefined))
        action = Action::Ignore;
    else if (!callback.is(Tag::Object) || !callback.object()->callable())
        error("TypeError", "signal callback must be a function");

    if (!agent.hostSignals)
        agent.hostSignals = std::make_unique<HostSignals>();
    const auto task = action == Action::Notify ? HostTimers::Task{realmRecord, callback, false} : HostTimers::Task{};
    if (task.realm && !agent.hostIo)
        agent.hostIo = std::make_unique<HostIo>();
    const auto result = agent.hostSignals->set(id, action, task);
    if (result != HostSignals::Status::Ok)
        error("Error", result == HostSignals::Status::InUse ? "signal handlers belong to another runtime"
                                                            : "cannot create the signal notification channel");
    return {};
}
} // namespace rockjs
