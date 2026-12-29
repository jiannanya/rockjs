#include "runtime/host_workers.hpp"
#include "runtime/atomic_wait.hpp"
#include "runtime/host_io.hpp"
#include "runtime/object_payload.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include "vm/modules.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <deque>
#include <map>
#include <new>
#include <system_error>
#include <thread>
#include <utility>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace rockjs {
#ifndef _WIN32
class WorkerMailbox {
  public:
    struct Delivery {
        size_t endpoint;
        ValueGraph message;
    };

  private:
    int descriptors[2];
    std::mutex mutex;
    std::deque<Delivery> messages;

  public:
    WorkerMailbox() {
        if (pipe(descriptors) != 0)
            throw std::system_error(errno, std::generic_category(), "worker pipe");
        for (int fd : descriptors) {
            if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
                const auto failure = errno;
                close(descriptors[0]);
                close(descriptors[1]);
                throw std::system_error(failure, std::generic_category(), "worker pipe configuration");
            }
        }
    }
    ~WorkerMailbox() {
        close(descriptors[0]);
        close(descriptors[1]);
    }

    int readDescriptor() const { return descriptors[0]; }

    void wake() const {
        const char byte = 0;
        while (write(descriptors[1], &byte, 1) < 0 && errno == EINTR) {}
    }

    void send(Delivery delivery) {
        {
            std::lock_guard guard(mutex);
            messages.push_back(std::move(delivery));
        }
        wake();
    }

    void acknowledge() const {
        std::array<char, 512> bytes;
        while (read(descriptors[0], bytes.data(), bytes.size()) < 0 && errno == EINTR) {}
    }

    template<class Ready> std::optional<Delivery> take(Ready ready) {
        std::lock_guard guard(mutex);
        auto at = std::find_if(messages.begin(), messages.end(), ready);
        if (at == messages.end())
            return {};
        auto delivery = std::move(*at);
        messages.erase(at);
        return delivery;
    }
};

namespace {
constexpr size_t parentEndpoint = 0;

struct WorkerControl {
    std::shared_ptr<WorkerMailbox> mailbox = std::make_shared<WorkerMailbox>();
    std::atomic<bool> stop{false};
    std::atomic<bool> finished{false};
    // Published by finished, read only after the worker reports completion.
    bool allocationFailed = false;
    bool limitExceeded = false;
};

struct WorkerEndpoint {
    std::weak_ptr<WorkerMailbox> peer;
    size_t address;
    Cell *realm = nullptr;
    Value callback = Value::null();
};

struct WorkerThread {
    std::shared_ptr<WorkerControl> control;
    std::jthread thread;
};

void runWorker(const std::shared_ptr<WorkerControl> &control, const std::weak_ptr<WorkerMailbox> &parent,
               size_t parentIndex, const std::filesystem::path &file, HostWorkers::Options options,
               Output output, std::shared_ptr<std::recursive_mutex> lock) {
    try {
        AccountScope scope(options.account);
        Program program;
        program.useRegisters = options.registers;
        program.keepSource = options.keepSource;
        program.keepSourceLocations = options.keepSourceLocations;
        program.quickJSCompatibility = options.quickJSCompatibility;
        auto graph = std::make_unique<ModuleGraph>(program, true);
        if (options.modules)
            options.modules->restore(program, *graph);
        program.file = file.string();
        const int module = graph->loadRootFile(file);
        Agent agent;
        if (options.gcThreshold)
            agent.heap.allocationBudget().setGCThreshold(options.gcThreshold);
        agent.allowBlockingAtomics = agent.allowHostModules = true;
        agent.eagerWeakRefs = options.eagerWeakRefs;
        agent.quickJSCompatibility = options.quickJSCompatibility;
        agent.moduleEntry = ModuleEntry::Imported;
        agent.stackBudget.setLimit(options.stackSize);
        agent.legacyRegExpStatics = options.legacyRegExpStatics;
        agent.workerStop = &control->stop;
        agent.workerOutput = std::move(lock);
        agent.hostWorkers = std::make_unique<HostWorkers>(control->mailbox, parent, parentIndex);
        agent.hostIo = std::make_unique<HostIo>();
        const std::array arguments{program.file};
        Machine machine(agent, program, output, arguments, options.standardLibrary, false);
        machine.runModule(std::move(graph), module, false, false);
    } catch (const HostExit &) {
    } catch (const MemoryLimitExceeded &) {
        control->limitExceeded = true;
    } catch (const std::bad_alloc &) {
        // The CLI allocation policy is shared. The owner may be blocked on
        // a reply which a failed worker could never send.
        control->allocationFailed = true;
    } catch (const std::exception &failure) {
        if (!control->stop.load())
            std::fprintf(stderr, "%s\n", failure.what());
    }
    control->finished.store(true);
    if (auto owner = parent.lock())
        owner->wake();
}
} // namespace

struct HostWorkers::State {
    std::shared_ptr<WorkerMailbox> inbox;
    std::map<size_t, WorkerEndpoint> endpoints;
    std::vector<WorkerThread> children;
    size_t next = 1;
    bool child = false;

    bool allocationFailed = false;
    bool limitExceeded = false;
    void reap() {
        std::erase_if(children, [&](const WorkerThread &child) {
            if (!child.control->finished.load())
                return false;
            limitExceeded |= child.control->limitExceeded;
            allocationFailed |= child.control->allocationFailed;
            return true;
        });
    }
};

HostWorkers::HostWorkers() : state(std::make_unique<State>()) {
    state->inbox = std::make_shared<WorkerMailbox>();
}

HostWorkers::HostWorkers(std::shared_ptr<WorkerMailbox> inbox, std::weak_ptr<WorkerMailbox> parent, size_t address)
    : state(std::make_unique<State>()) {
    state->inbox = std::move(inbox);
    state->child = true;
    state->endpoints.emplace(parentEndpoint, WorkerEndpoint{std::move(parent), address});
}

HostWorkers::~HostWorkers() {
    for (const auto &child : state->children) {
        child.control->stop.store(true);
        child.control->mailbox->wake();
    }
    if (!state->children.empty())
        AtomicWaitQueue::shared().wakePollers();
}

size_t HostWorkers::start(std::filesystem::path file, Options options,
                          Output output, std::shared_ptr<std::recursive_mutex> outputLock) {
    state->reap();
    const size_t address = state->next++;
    if (options.account)
        options.account->prepareForWorker();
    auto control = std::make_shared<WorkerControl>();
    state->endpoints.emplace(address, WorkerEndpoint{control->mailbox, parentEndpoint});
    try {
        state->children.push_back({control, {}});
        try {
            state->children.back().thread = std::jthread(
                [control, parent = std::weak_ptr(state->inbox), address, resolved = std::move(file),
                 options, output, lock = std::move(outputLock)] {
                    runWorker(control, parent, address, resolved, options, output, lock);
                });
        } catch (...) {
            state->children.pop_back();
            throw;
        }
    } catch (...) {
        state->endpoints.erase(address);
        throw;
    }
    return address;
}

bool HostWorkers::isWorker() const { return state->child; }

void HostWorkers::send(size_t endpoint, ValueGraph message) {
    auto &target = state->endpoints.at(endpoint);
    if (auto peer = target.peer.lock())
        peer->send({target.address, std::move(message)});
}

Value HostWorkers::handler(size_t endpoint) const { return state->endpoints.at(endpoint).callback; }

void HostWorkers::setHandler(size_t endpoint, Cell *realm, Value handler) {
    auto &target = state->endpoints.at(endpoint);
    target.realm = handler.is(Tag::Null) ? nullptr : realm;
    target.callback = handler;
}

std::optional<HostWorkers::Task> HostWorkers::take() {
    state->inbox->acknowledge();
    state->reap();
    auto delivery = state->inbox->take([&](const WorkerMailbox::Delivery &candidate) {
        return state->endpoints.at(candidate.endpoint).realm != nullptr;
    });
    if (!delivery) {
        // Drain deliveries already queued before surfacing a host allocation failure.
        if (std::exchange(state->limitExceeded, false))
            throw MemoryLimitExceeded();
        if (std::exchange(state->allocationFailed, false))
            throw std::bad_alloc();
        return {};
    }
    auto &endpoint = state->endpoints.at(delivery->endpoint);
    return Task{endpoint.realm, endpoint.callback, std::move(delivery->message)};
}

bool HostWorkers::hasListeners() const {
    for (const auto &[id, endpoint] : state->endpoints)
        if (endpoint.realm)
            return true;
    return false;
}

int HostWorkers::wakeDescriptor() const { return state->inbox->readDescriptor(); }

void HostWorkers::trace(Marker &marker) const {
    for (const auto &[id, endpoint] : state->endpoints) {
        marker.mark(endpoint.realm);
        marker.mark(endpoint.callback);
    }
}
#else
struct HostWorkers::State {};
HostWorkers::~HostWorkers() = default;
std::optional<HostWorkers::Task> HostWorkers::take() { return {}; }
bool HostWorkers::hasListeners() const { return false; }
int HostWorkers::wakeDescriptor() const { return -1; }
void HostWorkers::trace(Marker &) const {}
#endif

void Machine::writeOutput(std::string_view text) {
    if (agent.workerOutput) [[unlikely]] {
        std::lock_guard guard(*agent.workerOutput);
        output(text);
    } else
        output(text);
}

Value Machine::hostWorkerConstructor() {
#ifndef _WIN32
    if (!workerConstructor) {
        workerPrototype = plain(objectProto);
        workerConstructor = nativeFunction("Worker", Native::WorkerCtor, 1);
        workerConstructor->define("prototype", obj(workerPrototype), false, false, false);
        deferMethod(workerPrototype, "postMessage", Native::WorkerPost, 1);
        getter(workerPrototype, "onmessage", Native::WorkerGetMessage);
        auto *setter = nativeFunction("set onmessage", Native::WorkerSetMessage, 1);
        workerPrototype->findProperty("onmessage")->setter() = obj(setter);
        workerPrototype->define("constructor", obj(workerConstructor), false);
        if (agent.hostWorkers && agent.hostWorkers->isWorker()) {
            auto *parent = heap.make<HostWorkerObject>(workerPrototype, WorkerHandle{parentEndpoint, realmRecord});
            workerConstructor->define("parent", obj(parent), false);
        }
    }
    return obj(workerConstructor);
#else
    error("TypeError", "workers are unavailable");
#endif
}

Value Machine::hostWorkerBuiltin(Native method, Value receiver, std::span<const Value> args, Object *newTarget) {
#ifndef _WIN32
    using N = Native;
    const Value argument = args.empty() ? Value{} : args.front();
    if (method == N::WorkerCtor) {
        if (!newTarget)
            error("TypeError", "worker constructor requires new");
        if (agent.hostWorkers && agent.hostWorkers->isWorker())
            error("TypeError", "nested workers are unavailable");
        const auto filename = key(argument);
        const auto &origin = currentFile();
        auto *prototype = prototypeFromConstructor(newTarget, N::WorkerCtor);
        try {
            if (!agent.hostWorkers)
                agent.hostWorkers = std::make_unique<HostWorkers>();
            if (!agent.hostIo)
                agent.hostIo = std::make_unique<HostIo>();
            if (!agent.workerOutput)
                agent.workerOutput = std::make_shared<std::recursive_mutex>();
            const auto directory = std::filesystem::absolute(std::filesystem::path(origin)).parent_path();
            auto *object = heap.make<HostWorkerObject>(prototype, WorkerHandle{0, realmRecord});
            const auto id = agent.hostWorkers->start((directory / filename).lexically_normal(),
                {program.useRegisters, standardLibrary, program.keepSource, program.keepSourceLocations,
                 agent.stackBudget.bytes(), agent.eagerWeakRefs, agent.workerModules, agent.legacyRegExpStatics,
                 agent.quickJSCompatibility, heap.allocationBudget().account(), heap.allocationBudget().gcThreshold()},
                output, agent.workerOutput);
            payload<HostWorkerObject>(object).endpoint = id;
            return obj(object);
        } catch (const std::system_error &failure) {
            error("Error", failure.what());
        }
    }
    if (newTarget)
        error("TypeError", "worker method is not a constructor");
    const auto *worker = receiver.is(Tag::Object) ? payloadIf<HostWorkerObject>(receiver.object()) : nullptr;
    if (!worker || !agent.hostWorkers)
        error("TypeError", "invalid worker receiver");
    if (method == N::WorkerGetMessage)
        return agent.hostWorkers->handler(worker->endpoint);
    if (method == N::WorkerSetMessage) {
        if (!argument.is(Tag::Null) && (!argument.is(Tag::Object) || !argument.object()->callable()))
            error("TypeError", "not a function");
        agent.hostWorkers->setHandler(worker->endpoint, realmRecord, argument);
    } else
        agent.hostWorkers->send(worker->endpoint, snapshotValue(argument));
    return {};
#else
    (void)method;
    (void)receiver;
    (void)args;
    (void)newTarget;
    error("TypeError", "workers are unavailable");
#endif
}
} // namespace rockjs
