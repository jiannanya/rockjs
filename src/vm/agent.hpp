#pragma once
#include "platform/stack_budget.hpp"
#include "runtime/promise.hpp"
#include "vm/dynamic_code.hpp"
#include <chrono>
#include <deque>
#include <map>
#include <mutex>
#include <unordered_set>

namespace rockjs {
class Machine;
class ModuleLoader;
enum class ModuleEntry : uint8_t;
class TestAgents;
class HostTimers;
class HostIo;
class HostWorkers;
struct WorkerModules;
struct TestAgentWorker;
struct AtomicWaitTicket;

struct RealmRecord final : RealmCell {
    Machine &machine;
    using HostPrototypes = std::unordered_map<uint32_t, Value>;
    std::unique_ptr<HostPrototypes> hostObjectPrototypes;
    RealmRecord(Machine &vm, Heap &heap) : RealmCell(heap), machine(vm) {}
    void trace(Marker &) override;
    FunctionMetadata functionMetadata(int code) const override;
};
struct AtomicWaiter {
    std::shared_ptr<AtomicWaitTicket> ticket;
    Value promise;
};
struct HostValueRoot {
    Value value;
    HostValueRoot *previous = nullptr, *next = nullptr;
};

// The embedding API may reuse released handle storage between collections.
// Discard any such roots before tracing, including collections in other realms.
struct HostRootCache {
    virtual void discardIdleRoots() noexcept = 0;

  protected:
    ~HostRootCache() = default;
};

// All realms on one execution thread share values and the job queue.
struct Agent {
    Heap heap;
    DynamicCodePool dynamicCode;
    StackBudget stackBudget;
    ShapeBudget shapeBudget{heap.allocationBudget()};
    Shape emptyShape;
    size_t symbolCount = 0;
    std::unordered_map<std::string, Value> symbolKeys;
    std::unordered_map<std::u16string, Value> registeredSymbols;
    std::unordered_set<Cell *> keptObjects;
    std::deque<PromiseJob> promiseJobs;
    std::vector<AtomicWaiter> atomicWaiters;
    std::unique_ptr<HostTimers> hostTimers;
    std::unique_ptr<HostIo> hostIo;
    std::unique_ptr<class HostSignals> hostSignals;
    const WorkerModules *workerModules = nullptr;
    std::unique_ptr<HostWorkers> hostWorkers;
    std::shared_ptr<std::recursive_mutex> workerOutput;
    const std::atomic<bool> *workerStop = nullptr;
    const std::atomic<bool> *interruptFlag = nullptr;
    std::map<uint64_t, Value> pendingRejections;
    uint64_t nextRejection = 0;
    PromiseRejectionObserver *promiseRejectionObserver = nullptr;
    int protectedDepth = 0;
    Machine *root = nullptr;
    int emptyScript = -1;
    uint32_t nextRealmIdentity = 1;
    bool hasMultipleRealms = false;
    bool eagerWeakRefs = false;
    bool legacyRegExpStatics = false;
    bool quickJSCompatibility = false;
    bool allowBlockingAtomics = false;
    bool allowHostModules = false;
    ModuleEntry moduleEntry;
    ModuleLoader *moduleLoader = nullptr;
    void (*exitProcess)(int) = nullptr;
    std::vector<Machine *> activeRealms;
    std::vector<std::unique_ptr<Machine>> realms;
    std::unique_ptr<TestAgents> ownedTestAgents;
    TestAgents *testAgents = nullptr;
    TestAgentWorker *testWorker = nullptr;
    HostValueRoot *hostValues = nullptr;
    HostRootCache *hostRootCache = nullptr;
    Agent();
    ~Agent();
    void setStackLimit(std::size_t bytes);
    uint32_t allocateRealmIdentity();
    void addHostValue(HostValueRoot &) noexcept;
    void removeHostValue(HostValueRoot &) noexcept;
};
} // namespace rockjs
