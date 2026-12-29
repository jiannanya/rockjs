#pragma once
#include "runtime/output.hpp"
#include "runtime/tagged_value.hpp"
#include "runtime/value_graph.hpp"
#include <filesystem>
#include <mutex>

namespace rockjs {
class Marker;
class MemoryAccount;
class WorkerMailbox;
struct Program;
class ModuleGraph;

// Worker heaps and inline caches are private. A compiled host can supply
// immutable bytecode for the child's module graph before loading its root.
struct WorkerModules {
    virtual void restore(Program &, ModuleGraph &) const = 0;
  protected:
    ~WorkerModules() = default;
};

class HostWorkers {
    struct State;
    std::unique_ptr<State> state;

  public:
    struct Options {
        bool registers, standardLibrary, keepSource, keepSourceLocations;
        size_t stackSize = 0;
        bool eagerWeakRefs = false;
        const WorkerModules *modules = nullptr;
        bool legacyRegExpStatics = false;
        bool quickJSCompatibility = false;
        MemoryAccount *account = nullptr;
        size_t gcThreshold = 0;
    };
    struct Task {
        Cell *realm;
        Value handler;
        ValueGraph message;
    };
    HostWorkers();
    HostWorkers(std::shared_ptr<WorkerMailbox> inbox, std::weak_ptr<WorkerMailbox> parent, size_t parentIndex);
    ~HostWorkers();

    size_t start(std::filesystem::path file, Options, Output,
                 std::shared_ptr<std::recursive_mutex> outputLock);
    bool isWorker() const;
    void send(size_t endpoint, ValueGraph);
    Value handler(size_t endpoint) const;
    void setHandler(size_t endpoint, Cell *realm, Value handler);
    std::optional<Task> take();
    bool hasListeners() const;
    int wakeDescriptor() const;
    void trace(Marker &) const;
};
} // namespace rockjs
