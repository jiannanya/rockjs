#pragma once
#include <cstddef>
#include <memory_resource>
#include <mutex>
#include <utility>

namespace rockjs {
struct MemoryUsage;
struct RunOptions;

// A context owns its account for longer than its program, heaps and workers.
// Only construction of engine storage uses the thread-local selector. PMR
// containers and long-lived backing stores retain their original owner.
class MemoryAccount final : public std::pmr::memory_resource {
  public:
    // Reuse a single block for the small, long-lived intrinsic descriptors
    // built at startup. Custom resources always receive every PMR request.
    static constexpr size_t initialSize = 8192;
    struct StartupStorage {
        alignas(std::max_align_t) std::byte bytes[initialSize];
    };

  private:
    std::pmr::memory_resource *upstream;
    std::byte *initial = nullptr;
    size_t available = 0;
    mutable std::mutex mutex;
    bool shared = false;
    std::unique_lock<std::mutex> guard() const {
        std::unique_lock lock(mutex, std::defer_lock);
        if (shared) [[unlikely]]
            lock.lock();
        return lock;
    }
    size_t limit, used = 0, peak = 0;
    bool add(size_t);
    void *do_allocate(size_t, size_t) override;
    void do_deallocate(void *, size_t, size_t) override;
    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }

  public:
    explicit MemoryAccount(const RunOptions &, StartupStorage *startup = nullptr);
    ~MemoryAccount() override;
    // The owner thread enables locking before publishing the first Worker.
    void prepareForWorker() noexcept {
        if (!shared)
            shared = true;
    }
    bool tryReserve(size_t);
    void checkAvailable(size_t) const;
    size_t headroom() const {
        auto lock = guard();
        return (limit ? limit : ~size_t{0}) - used;
    }
    void setLimit(size_t);
    void reserve(size_t);
    void release(size_t) noexcept;
    void report(MemoryUsage &) const;
};

extern constinit thread_local MemoryAccount *activeAccount;
class AccountScope {
    MemoryAccount *previous = activeAccount;

  public:
    explicit AccountScope(MemoryAccount *account) noexcept { activeAccount = account; }
    ~AccountScope() { activeAccount = previous; }
    AccountScope(const AccountScope &) = delete;
};

// Commit only after the allocation succeeds. On a failed resize the old
// storage and its charge are still owned by the caller.
class Reservation {
    MemoryAccount *account;
    size_t bytes;

  public:
    Reservation(MemoryAccount *owner, size_t amount) : account(owner), bytes(amount) {
        if (account) [[unlikely]]
            account->reserve(bytes);
    }
    Reservation(const Reservation &) = delete;
    Reservation(Reservation &&other) noexcept
        : account(std::exchange(other.account, nullptr)), bytes(other.bytes) {}
    Reservation &operator=(Reservation &&other) noexcept {
        std::swap(account, other.account);
        std::swap(bytes, other.bytes);
        return *this;
    }
    void extend(size_t amount) {
        if (account)
            account->reserve(amount);
        bytes += amount;
    }
    void refund() noexcept {
        if (account)
            account->release(bytes);
        account = nullptr;
    }
    bool tryExtend(size_t extra) {
        if (account && !account->tryReserve(extra))
            return false;
        bytes += extra;
        return true;
    }
    ~Reservation() { refund(); }
    void commit() noexcept { account = nullptr; }
};
} // namespace rockjs
