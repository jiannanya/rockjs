#include "compiler/bytecode.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "owned_source.hpp"
#include "platform/memory_account.hpp"
#include "runtime/binary_json.hpp"
#include "runtime/calendar.hpp"
#include "runtime/host_callable.hpp"
#include "runtime/host_object.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/value_archive.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include "vm/modules.hpp"
#include "vm/protected_call.hpp"
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <ostream>
#include <type_traits>
#include <unordered_set>
namespace rockjs {
void check(std::string_view source, std::string_view filename) {
    check(source, filename, Backend::Register);
}
void check(std::string_view source, std::string_view filename, Backend backend) {
    check(source, filename, backend, false);
}
void check(std::string_view source, std::string_view filename, Backend backend, bool forceStrict) {
    AccountScope scope(nullptr);
    checkScript(source, filename, backend == Backend::Register, {.strict = forceStrict});
}
void checkModule(std::string_view source, std::string_view filename) {
    RunOptions options;
    options.module = true;
    checkWithOptions(source, filename, options);
}
void checkWithOptions(std::string_view source, std::string_view filename, const RunOptions &options) {
    std::optional<MemoryAccount> account;
    if (options.memoryLimit || options.memoryResource)
        account.emplace(options);
    AccountScope scope(account ? &*account : nullptr);
    if (!options.module) {
        checkScript(source, filename, options.backend == Backend::Register,
                    {.strict = options.forceStrict, .quickJSCompatibility = options.quickJSCompatibility});
        return;
    }
    Program program;
    program.quickJSCompatibility = options.quickJSCompatibility;
    program.useRegisters = false;
    program.keepSource = program.keepSourceLocations = false;
    compileModule(program, source, filename);
}
void run(std::string_view source, std::string_view filename, std::ostream &out,
         std::span<const std::string> arguments, bool standardLibrary) {
    runWithOptions(source, filename, out, arguments, RunOptions{Backend::Register, standardLibrary});
}
namespace {
ScriptOptions scriptOptions(const RunOptions &options) {
    return {.deferFunctions = options.stackSize == 0,
            .strict = options.forceStrict,
            .keepSource = !(options.stripSource || options.stripDebugInfo),
            .keepSourceLocations = !options.stripDebugInfo,
            .quickJSCompatibility = options.quickJSCompatibility};
}
void configureProgram(Program &program, const RunOptions &options) {
    const auto script = scriptOptions(options);
    program.useRegisters = options.backend == Backend::Register;
    program.keepSource = script.keepSource;
    program.keepSourceLocations = script.keepSourceLocations;
    program.quickJSCompatibility = script.quickJSCompatibility;
    program.test262Host = options.test262Host;
}
Output fileOutput(std::FILE *file) {
    return {file, [](void *destination, std::string_view text) {
        std::fwrite(text.data(), 1, text.size(), static_cast<std::FILE *>(destination));
    }};
}
Output streamOutput(std::ostream &stream) {
    return {&stream, [](void *context, std::string_view text) {
        *static_cast<std::ostream *>(context) << text;
    }};
}
void configureAgent(Agent &agent, const RunOptions &options, Output output) {
    agent.legacyRegExpStatics = options.legacyRegExpStatics;
    agent.allowBlockingAtomics = options.allowBlockingAtomics;
    agent.quickJSCompatibility = options.quickJSCompatibility;
    agent.eagerWeakRefs = options.eagerWeakRefs || options.quickJSCompatibility;
    agent.allowHostModules = options.hostModules || options.standardLibrary;
    agent.moduleLoader = options.moduleLoader;
    agent.moduleEntry = options.moduleEntryHasMetadata ? ModuleEntry::Main : ModuleEntry::Anonymous;
    agent.exitProcess = options.exitProcess;
    agent.interruptFlag = options.interruptFlag;
    agent.setStackLimit(options.stackSize);
    if (options.gcThreshold)
        agent.heap.allocationBudget().setGCThreshold(options.gcThreshold);
    if (options.traceAllocations)
        agent.heap.traceAllocations(output);
}
void configureMachine(Machine &vm, const RunOptions &options) {
    if (options.stats)
        *options.stats = {};
    vm.stats = options.stats;
    vm.trackRejections = options.reportUnhandledRejections;
}
void executeProgram(Program &bytecode, Output out, std::span<const std::string> arguments,
                    const RunOptions &options, std::unique_ptr<ModuleGraph> graph = {}, int entry = 0) {
    Agent agent;
    bytecode.test262Host = options.test262Host;
    configureAgent(agent, options, out);
    Machine vm(agent, bytecode, out, arguments, options.standardLibrary, options.test262Host);
    configureMachine(vm, options);
    if (graph)
        vm.runModule(std::move(graph), entry, !options.preload.empty(), options.linkOnly);
    else
        vm.run(entry, !options.preload.empty());
    if (options.dumpMemory)
        vm.dumpMemory();
}
void executeEmptyScript(std::string_view filename, Output out, std::span<const std::string> arguments,
                        const RunOptions &options) {
    Program program;
    configureProgram(program, options);
    program.file = filename;
    executeProgram(program, out, arguments, options, {}, -1);
}
void executePreloadedScript(std::string_view source, std::string_view filename, Output out,
                            std::span<const std::string> arguments, const RunOptions &options) {
    Program program;
    configureProgram(program, options);
    program.file = filename;
    appendScript(program, options.preload, "<preload>", false, false, options.forceStrict);
    int entry = appendScript(program, source, filename, false, false, options.forceStrict);
    executeProgram(program, out, arguments, options, {}, entry);
}
void executeModule(std::string_view source, std::string_view filename, Output out,
                   std::span<const std::string> arguments, const RunOptions &options) {
    Program program;
    configureProgram(program, options);
    program.file = filename;
    if (!options.preload.empty())
        appendScript(program, options.preload, "<preload>", false, false, options.forceStrict);
    auto graph = std::make_unique<ModuleGraph>(program, options.hostModules || options.standardLibrary,
                                               options.moduleLoader);
    int root = graph->loadRoot(source, filename);
    executeProgram(program, out, arguments, options, std::move(graph), root);
}
} // namespace

void runWithOptions(std::string_view source, std::string_view filename, std::ostream &out,
                    std::span<const std::string> arguments, const RunOptions &options) {
    std::optional<MemoryAccount> account;
    if (options.memoryLimit || options.memoryResource)
        account.emplace(options);
    AccountScope scope(account ? &*account : nullptr);
    auto stream = streamOutput(out);
    if (options.module)
        executeModule(source, filename, stream, arguments, options);
    else if (!options.preload.empty())
        executePreloadedScript(source, filename, stream, arguments, options);
    else if (source.empty())
        executeEmptyScript(filename, stream, arguments, options);
    else {
        auto program = compileScript(source, filename, options.backend == Backend::Register, scriptOptions(options));
        executeProgram(program, stream, arguments, options);
    }
}

void runOwnedSource(std::pmr::string &source, std::string_view filename, std::FILE *out,
                    std::span<const std::string> arguments, const RunOptions &options) {
    auto stream = fileOutput(out);
    if (options.module) {
        executeModule(source, filename, stream, arguments, options);
        return;
    }
    if (!options.preload.empty()) {
        executePreloadedScript(source, filename, stream, arguments, options);
        return;
    }
    if (source.empty()) {
        executeEmptyScript(filename, stream, arguments, options);
        return;
    }
    const bool largeCompilation = source.size() >= 32768;
    auto program = compileScript(std::move(source), filename, options.backend == Backend::Register,
                                 scriptOptions(options));
    std::pmr::string(source.get_allocator()).swap(source);
    // A standalone process can return idle compiler allocations before initializing its realm.
    if (largeCompilation)
        releaseUnusedPages();
    executeProgram(program, stream, arguments, options);
}

namespace {
struct ScriptSession {
    Program program;
    Agent agent;
    std::vector<std::string> arguments;
    std::unique_ptr<Machine> machine;
    bool forceStrict;

    ScriptSession(Output output, std::span<const std::string> args, const RunOptions &options)
        : arguments(args.begin(), args.end()), forceStrict(options.forceStrict) {
        configureProgram(program, options);
        configureAgent(agent, options, output);
        machine = std::make_unique<Machine>(agent, program, output, arguments,
                                            options.standardLibrary, options.test262Host);
        configureMachine(*machine, options);
    }
};
} // namespace

struct Context::State : std::enable_shared_from_this<State>, PromiseRejectionObserver, HostRootCache {
    MemoryAccount::StartupStorage startup;
    MemoryAccount account;
    ScriptSession session;
    bool module, linkOnly, reportMemory, drainJobs;
    bool evaluating = false;
    size_t callbackDepth = 0;
    uint32_t lastHostObjectType = 0;
    std::unique_ptr<std::unordered_set<uint32_t>> hostTypesWithNullPrototype;
    std::array<std::shared_ptr<ValueHandle::Root>, 4> primitiveRoots;
    std::array<std::shared_ptr<ValueHandle::Root>, 3> numberRoots;
    // A typical record walk holds the array, the row and one field.
    std::array<std::shared_ptr<ValueHandle::Root>, 3> tracedRoots;
    void discardIdleRoots() noexcept override {
        for (auto &slot : tracedRoots)
            if (slot.use_count() == 1)
                slot.reset();
    }
    // A single small record layout is enough for row-by-row host loops.
    // Cache only immutable name handles, never the object or its fields.
    const Shape *lastKeyShape = nullptr;
    std::vector<ValueHandle> lastKeys;
    void forgetKeys() {
        lastKeys.clear();
        lastKeyShape = nullptr;
    }
    PromiseRejectionTracker rejectionTracker;
    void observeRejection(Value promise, Value reason, bool handled) noexcept override;
    struct Operation {
        AccountScope scope;
        bool &evaluating;
        const bool nested;
        explicit Operation(State &owner, bool allowReentry = false)
            : scope(&owner.account), evaluating(owner.evaluating), nested(evaluating) {
            if (nested && !allowReentry)
                throw Error("context is already evaluating a script");
            evaluating = true;
        }
        ~Operation() { evaluating = nested; }
    };
    struct Arguments {
        // Snapshot and pin the inputs even if a reentrant callback replaces
        // the caller's handles. Keep common calls entirely on the stack.
        static constexpr size_t inlineCount = 4;
        std::array<std::shared_ptr<ValueHandle::Root>, inlineCount> pins;
        std::array<Value, inlineCount> local;
        std::vector<std::shared_ptr<ValueHandle::Root>> roots;
        std::vector<Value> values;
        size_t count;
        Arguments(const std::shared_ptr<State> &, std::span<const ValueHandle>);
        std::span<const Value> view() const {
            return {count <= inlineCount ? local.data() : values.data(), count};
        }
        std::vector<Value> takeValues() {
            if (count <= inlineCount)
                return {local.begin(), local.begin() + count};
            return std::move(values);
        }
    };
    struct NativeBridge final : HostCallable {
        std::weak_ptr<State> owner;
        NativeCallback callback;
        NativeBridge(const std::shared_ptr<State> &owner, NativeCallback callback)
            : owner(owner), callback(std::move(callback)) {}
        Value invoke(Machine &, Value, std::span<const Value>) override;
    };
    struct NativeDataBridge final : HostCallable {
        std::weak_ptr<State> owner;
        NativeDataCallback callback;
        const std::vector<Value> data;
        NativeDataBridge(const std::shared_ptr<State> &owner, NativeDataCallback callback, std::vector<Value> data)
            : owner(owner), callback(std::move(callback)), data(std::move(data)) {}
        void trace(Marker &marker) override { marker.markValues(data); }
        Value invoke(Machine &, Value, std::span<const Value>) override;
    };
    template <class Callback>
    static Value invokeNative(Machine &, const std::weak_ptr<State> &, Value, std::span<const Value>,
                              const Callback &, std::span<const Value> data = {});

    State(Output output, std::span<const std::string> arguments, const RunOptions &options)
        : account(options, &startup), session([&] {
              AccountScope scope(&account);
              return ScriptSession(output, arguments, options);
          }()), module(options.module), linkOnly(options.linkOnly), reportMemory(options.dumpMemory),
          drainJobs(options.drainJobs) {
        session.agent.hostRootCache = this;
        if (!options.preload.empty()) {
            AccountScope scope(&account);
            session.machine->includeScript(options.preload, "<preload>", session.forceStrict);
        }
    }
    void run(std::string_view source, std::string_view filename, bool isModule) {
        Operation operation(*this);
        session.machine->runSource(source, filename, isModule, isModule && linkOnly, session.forceStrict, drainJobs);
        if (reportMemory)
            session.machine->dumpMemory();
    }
    int compile(std::string_view source, std::string_view filename, bool isModule, Machine &vm) {
        Operation operation(*this);
        return vm.compileSource(source, filename, isModule, session.forceStrict);
    }
    void run(int entry, std::string_view filename, bool isModule, Machine &vm) {
        Operation operation(*this);
        vm.runSourceEntry(entry, filename, isModule, isModule && linkOnly, drainJobs);
        if (reportMemory)
            vm.dumpMemory();
    }
    static Machine &realmMachine(const std::shared_ptr<State> &, const Realm &);
    static Machine &moduleMachine(const std::shared_ptr<State> &, const CompiledCode &);
    template <class Access>
    decltype(auto) accessLinkedModule(const std::shared_ptr<State> &, const CompiledCode &, Access);
    ValueHandle evaluateScript(const std::shared_ptr<State> &, Machine &, std::string_view, std::string_view,
                               const Value *receiver = nullptr);
    void registerNativeModule(const std::shared_ptr<State> &, Machine &, std::string_view,
                              std::span<const ModuleExport>, const ValueHandle *initializer = nullptr);
    void setNativeModuleExport(Machine &, std::string_view, std::u16string_view, Value);
    void setNativeModulePrivateValue(Machine &, std::string_view, Value);
    Value getNativeModulePrivateValue(Machine &, std::string_view);
    ValueHandle importModule(const std::shared_ptr<State> &, Machine &, std::string_view referrer,
                             std::string_view specifier);
    static std::string exceptionMessage(Machine &, const Signal &, std::string_view filename);
    // Only borrow handles when accessing own data cannot run JavaScript
    // and the host boundary has no work. All other cases keep the rooted
    // inputs and the complete script turn in withScriptEffects.
    bool canAccessData() const {
        const auto &vm = *session.machine;
        if (evaluating || reportMemory || vm.heap.due() ||
            (vm.standardLibrary && !vm.installedHostGlobals) || !vm.keptObjects.empty())
            return false;
        // A host that schedules its own jobs polls once on entry. With
        // automatic draining, keep the additional checks in drainPromiseJobs.
        if (vm.stopAgent && (drainJobs || vm.stopAgent->load(std::memory_order_relaxed)))
            return false;
        return !drainJobs || (vm.promiseJobs.empty() && vm.pendingRejections.empty() &&
                              vm.atomicWaiters.empty() && !vm.agent.hostTimers && !vm.agent.hostIo);
    }
    // Reuse a known transition only when no backing store or descriptor
    // needs to be allocated. Recheck Object.prototype on every addition:
    // script can install a setter or a non-writable property at any time.
    static bool appendData(Machine &vm, Object *object, Value input, std::string_view name) {
        auto *shape = object->shape();
        if (!object->extensible || object->dictionary() || !object->elements.hasSpareCapacity() ||
            shape->size != object->elements.size())
            return false;
        const auto *proto = object->prototype;
        if (proto &&
            (proto != vm.objectProto || proto->prototype || proto->shape() || !proto->dictionary()))
            return false;
        // Avoid an unbounded extra search on a polymorphic root shape.
        const auto limit = std::min<size_t>(shape->children.size(), 8);
        for (size_t i = 0; i < limit; ++i) {
            auto *child = shape->children[i].get();
            if (child->key != name || child->indexed || !child->writable(shape->size) ||
                !child->enumerable(shape->size) || !child->configurable(shape->size))
                continue;
            if (proto && proto->dictionary()->fields.contains(child->key))
                return false;
            object->elements.push_back(vm.heap.allocationBudget(), input);
            object->setShape(child);
            return true;
        }
        return false;
    }
    // Called only with a quiescent VM and validated handles. Leave shared
    // literals, holes, inherited setters and shape creation to a full turn.
    bool writeData(Value receiver, Value input, Value key, std::u16string_view name = {}) {
        if (!receiver.is(Tag::Object))
            return false;
        auto *object = receiver.object();
        auto &vm = *session.machine;
        if (object == vm.global || object->elements.borrowed())
            return false;
        if (object->flavor == Flavor::Plain && !object->primitiveWrapper && object->shape()) {
            auto *shape = object->shape();
            auto store = [&](int slot) {
                if (slot < 0 || !shape->writable(slot))
                    return false;
                object->elements.edit(vm.heap.allocationBudget())[slot] = input;
                return true;
            };
            if (key.is(Tag::String))
                return store(vm.computedOffset(shape, key.stringCell()));
            if (!key.is(Tag::Empty))
                return false;
            char bytes[Shape::maxKeyBytes];
            const auto text = utf8Into(name, bytes);
            if (!text)
                return false;
            const int slot = shape->size ? shape->find(*text) : -1;
            return slot < 0 ? appendData(vm, object, input, *text) : store(slot);
        }
        if (object->flavor == Flavor::Array && !object->indexedFields && key.plainNumber()) {
            const double index = key.asNumber();
            if (index >= 0 && index < object->elements.size() && index == std::trunc(index) &&
                !object->elements[uint32_t(index)].is(Tag::Empty)) {
                object->elements.edit(vm.heap.allocationBudget())[uint32_t(index)] = input;
                return true;
            }
        }
        return false;
    }
    static const std::shared_ptr<ValueHandle::Root> &checkedRoot(const ValueHandle &,
                                                                 const std::shared_ptr<State> &);
    static ValueHandle retain(const std::shared_ptr<State> &, Value);
    template <class Evaluate>
    ValueHandle capture(std::shared_ptr<State> owner, std::string_view filename, Evaluate evaluate,
                        bool allowReentry = false);
    template <class Perform>
    void withScriptEffects(const std::shared_ptr<State> &, std::string_view filename, Perform perform,
                           bool allowReentry = false);
    template <class Query>
    auto queryScript(std::shared_ptr<State> owner, Query query) {
        std::invoke_result_t<Query &, Machine &> result{};
        withScriptEffects(owner, {}, [&](Machine &vm) { result = query(vm); }, true);
        return result;
    }
    template <class Key>
    std::optional<PropertyDescriptor> readOwnProperty(std::shared_ptr<State> owner, Value base, Key makeKey) {
        std::optional<PropertyDescriptor> result;
        withScriptEffects(owner, {}, [&](Machine &vm) {
            if (!base.is(Tag::Object))
                vm.error("TypeError", "property descriptor requires an object");
            auto property = vm.ownDescriptor(base.object(), makeKey(vm));
            if (!property)
                return;
            const auto &descriptor = *property;
            if (descriptor.isAccessor()) {
                PropertyDescriptor::Accessor accessor{retain(owner, descriptor.getter()), retain(owner, descriptor.setter())};
                result.emplace(PropertyDescriptor{descriptor.enumerable, descriptor.configurable, std::move(accessor)});
            } else {
                PropertyDescriptor::Data data{retain(owner, descriptor.data()), descriptor.writable};
                result.emplace(PropertyDescriptor{descriptor.enumerable, descriptor.configurable, std::move(data)});
            }
        }, true);
        return result;
    }
    template <class Key>
    bool defineOwnProperty(const std::shared_ptr<State> &owner, Value base, Value descriptor, Key makeKey,
                           bool throwOnFailure) {
        return queryScript(owner, [&](Machine &vm) {
            if (!base.is(Tag::Object))
                vm.error("TypeError", "property definition requires an object");
            // A later getter can request collection while earlier values are still in flight.
            ProtectedCall guard(vm.protectedDepth);
            auto name = makeKey(vm);
            auto request = vm.readDescriptor(descriptor);
            return vm.applyDescriptor(base.object(), name, request, throwOnFailure);
        });
    }
    template <class Build>
    ValueHandle create(std::shared_ptr<State> owner, Build build);
    template <class Key>
    bool defineHostDescriptor(const std::shared_ptr<State> &, Value base, const PropertyDescriptor &,
                              Key makeKey, bool throwOnFailure);
    ValueHandle createNative(std::u16string_view name, int arity, NativeCallback, bool constructor);
    Value hostTypePrototype(const Machine &, uint32_t) const;
    void setHostObjectPrototype(Machine &, uint32_t, Value);
    ValueHandle createHostObject(const std::shared_ptr<State> &, Machine &, uint32_t, std::shared_ptr<void>,
                                 const ValueHandle *);
};

struct Context::ValueHandle::Root {
    std::weak_ptr<State> owner;
    HostValueRoot stored;
    bool traced() const { return stored.value.needsTracing(); }
    Root(const std::shared_ptr<State> &context, Value value) : owner(context), stored{value} {
        if (traced())
            context->session.agent.addHostValue(stored);
    }
    ~Root() {
        if (traced()) {
            if (auto context = owner.lock())
                context->session.agent.removeHostValue(stored);
        }
    }
};

Context::ValueHandle Context::State::retain(const std::shared_ptr<State> &owner, Value value) {
    const auto tag = value.tag();
    if (tag >= Tag::Undefined && tag <= Tag::Boolean) {
        const auto index = std::size_t(tag) - std::size_t(Tag::Undefined) +
                           (tag == Tag::Boolean && value.asBoolean());
        auto &root = owner->primitiveRoots[index];
        if (!root)
            root = std::make_shared<ValueHandle::Root>(owner, value);
        return ValueHandle(root);
    }
    // Reuse a root only when the cache is its sole owner. Never change
    // its membership in the agent's traced list in place. Live handles,
    // including a reentrant call's pinned inputs, keep their own roots.
    const bool traced = value.needsTracing();
    if (tag == Tag::Number || traced) {
        auto &slots = traced ? owner->tracedRoots : owner->numberRoots;
        auto slot = slots.begin();
        while (slot != slots.end() - 1 && slot->use_count() > 1)
            ++slot;
        if (slot->use_count() == 1)
            (*slot)->stored.value = value;
        else
            *slot = std::make_shared<ValueHandle::Root>(owner, value);
        return ValueHandle(*slot);
    }
    return ValueHandle(std::make_shared<ValueHandle::Root>(owner, value));
}
void Context::State::observeRejection(Value promise, Value reason, bool handled) noexcept {
    // A diagnostic observer may hold handles even if a native callback caused
    // the rejection. Prevent it from reentering JavaScript during settlement.
    const auto previousDepth = std::exchange(callbackDepth, 0);
    try {
        const auto owner = shared_from_this();
        rejectionTracker(retain(owner, promise), retain(owner, reason), handled);
    } catch (...) {
        // Observer failures leave promise settlement and its jobs intact.
    }
    callbackDepth = previousDepth;
}
Context::State::Arguments::Arguments(const std::shared_ptr<State> &owner,
                                     std::span<const ValueHandle> arguments)
    : count(arguments.size()) {
    if (count <= inlineCount) {
        for (size_t i = 0; i < count; ++i) {
            const auto &root = checkedRoot(arguments[i], owner);
            local[i] = root->stored.value;
            // Immediate values are complete snapshots. Only heap-backed
            // arguments need a root if a callback releases the originals.
            if (local[i].needsTracing())
                pins[i] = root;
        }
        return;
    }
    values.reserve(arguments.size());
    for (const auto &argument : arguments) {
        const auto &root = checkedRoot(argument, owner);
        values.push_back(root->stored.value);
        if (root->traced()) {
            if (roots.empty())
                roots.reserve(arguments.size());
            roots.push_back(root);
        }
    }
}
Value Context::State::NativeBridge::invoke(Machine &vm, Value receiver, std::span<const Value> arguments) {
    return invokeNative(vm, owner, receiver, arguments, callback);
}
Value Context::State::NativeDataBridge::invoke(Machine &vm, Value receiver, std::span<const Value> arguments) {
    return invokeNative(vm, owner, receiver, arguments, callback, data);
}
template <class Callback>
Value Context::State::invokeNative(Machine &vm, const std::weak_ptr<State> &owner, Value receiver,
                                   std::span<const Value> arguments, const Callback &callback,
                                   std::span<const Value> data) {
    auto context = owner.lock();
    if (!context)
        vm.error("Error", "host callback context is closed");
    struct CallbackScope {
        size_t &depth;
        explicit CallbackScope(size_t &depth) : depth(depth) { ++depth; }
        ~CallbackScope() { --depth; }
    } scope(context->callbackDepth);
    try {
        auto self = retain(context, receiver);
        auto retainValues = [&](std::span<const Value> input) {
            std::vector<ValueHandle> retained;
            retained.reserve(input.size());
            for (auto value : input)
                retained.push_back(retain(context, value));
            return retained;
        };
        auto invoke = [&](std::span<const ValueHandle> values) {
            if constexpr (std::is_same_v<Callback, NativeDataCallback>)
                return callback(self, values, retainValues(data)).requireOwner(context)->stored.value;
            else
                return callback(self, values).requireOwner(context)->stored.value;
        };
        if (arguments.size() <= Arguments::inlineCount) {
            ValueHandle local[] = {ValueHandle(nullptr), ValueHandle(nullptr), ValueHandle(nullptr),
                                   ValueHandle(nullptr)};
            static_assert(std::size(local) == Arguments::inlineCount);
            for (size_t i = 0; i < arguments.size(); ++i)
                local[i] = retain(context, arguments[i]);
            return invoke({local, arguments.size()});
        }
        return invoke(retainValues(arguments));
    } catch (const ScriptException &exception) {
        auto root = exception.value().root;
        if (root && root->owner.lock() == context)
            throw Signal{root->stored.value, exception.line};
        vm.error("TypeError", "host callback threw a value from another context");
    } catch (const HostExit &) {
        throw;
    } catch (const MemoryLimitExceeded &) {
        throw;
    } catch (const HostInterrupt &) {
        throw;
    } catch (const Signal &) {
        throw;
    } catch (const std::bad_alloc &) {
        throw;
    } catch (const std::exception &exception) {
        vm.error("Error", exception.what());
    } catch (...) {
        vm.error("Error", "host callback failed");
    }
}
std::string Context::State::exceptionMessage(Machine &vm, const Signal &signal,
                                             std::string_view filename) {
    auto value = signal.value;
    if (!value.is(Tag::Object))
        return vm.uncaughtMessage(signal, filename);

    std::string message = "JavaScript evaluation threw a value";
    auto *object = value.object();
    if (object->flavor == Flavor::Error) {
        auto readData = [&](const std::string &key) {
            for (auto *current = object; current; current = current->prototype) {
                if (current->flavor == Flavor::Proxy || current->flavor == Flavor::ModuleNamespace)
                    break;
                if (current->shape()) {
                    if (auto *field = current->readShapedField(key))
                        return *field;
                } else if (const auto *storage = current->dictionary()) {
                    auto field = storage->fields.find(key);
                    if (field != storage->fields.end()) {
                        const auto &property = field->second;
                        if (!property.isAccessor() && property.family == IntrinsicFamily::Ready && !property.nativeMethod)
                            return property.data();
                        break;
                    }
                }
            }
            return Value{};
        };
        auto describe = [&](const char *key, const char *fallback) {
            const auto contents = readData(key);
            return contents.is(Tag::Object) || contents.is(Tag::Symbol) || contents.is(Tag::Undefined)
                       ? std::string(fallback) : vm.key(contents);
        };
        message = describe("name", "Error");
        auto detail = describe("message", "");
        if (!detail.empty()) {
            if (!message.empty())
                message += ": ";
            message += detail;
        }
    }
    if (!vm.program.keepSourceLocations)
        return message;
    return std::string(filename.empty() ? vm.program.file : filename) + ":" + std::to_string(signal.line) + ": " + message;
}
template <class Perform>
void Context::State::withScriptEffects(const std::shared_ptr<State> &owner, std::string_view filename,
                                       Perform perform, bool allowReentry) {
    Operation operation(*this, allowReentry && callbackDepth);
    auto &vm = *session.machine;
    try {
        vm.checkAgentStop();
        if (!operation.nested) {
            // The next VM instruction may never arrive in a host-only
            // loop. At this boundary all incoming handles are still rooted.
            if (vm.heap.due()) {
                forgetKeys();
                vm.collect();
            }
            if (vm.standardLibrary && !vm.installedHostGlobals)
                vm.installHostGlobals();
        }
        perform(vm);
        if (!operation.nested) {
            if (drainJobs) {
                vm.drainPromiseJobs();
                vm.reportRejections();
            } else {
                vm.finishScriptTurn();
            }
        }
    } catch (const Signal &signal) {
        auto thrown = retain(owner, signal.value);
        auto message = operation.nested ? std::string("JavaScript evaluation threw a value")
                                        : exceptionMessage(vm, signal, filename);
        if (!operation.nested && !drainJobs)
            vm.keptObjects.clear();
        throw ScriptException(std::move(message), std::move(thrown), signal.line);
    }
    if (reportMemory && !operation.nested)
        vm.dumpMemory();
}
template <class Evaluate>
Context::ValueHandle Context::State::capture(std::shared_ptr<State> owner, std::string_view filename,
                                            Evaluate evaluate, bool allowReentry) {
    ValueHandle result(nullptr);
    withScriptEffects(owner, filename, [&](Machine &vm) {
        result = retain(owner, evaluate(vm));
    }, allowReentry);
    return result;
}
template <class Build>
Context::ValueHandle Context::State::create(std::shared_ptr<State> owner, Build build) {
    Operation operation(*this, callbackDepth != 0);
    auto &vm = *session.machine;
    try {
        if (!operation.nested && vm.heap.due())
            vm.collect();
        return retain(owner, build(vm));
    } catch (const Signal &signal) {
        vm.uncaught(signal, {});
    }
}

Context::ValueHandle::ValueHandle(std::shared_ptr<Root> root) : root(std::move(root)) {}
Context::ScriptException::ScriptException(std::string message, ValueHandle thrown, int line)
    : Error(std::move(message)), thrown(std::move(thrown)), line(line) {}
const Context::ValueHandle::Root &Context::ValueHandle::checked() const {
    if (!root || root->owner.expired())
        throw Error("JavaScript value has no open context");
    return *root;
}
std::shared_ptr<Context::ValueHandle::Root> Context::ValueHandle::requireOwner(const std::shared_ptr<State> &state) const {
    return State::checkedRoot(*this, state);
}
const std::shared_ptr<Context::ValueHandle::Root> &
Context::State::checkedRoot(const ValueHandle &handle, const std::shared_ptr<State> &state) {
    const auto &root = handle.root;
    // The caller already pins its State. Compare control blocks without
    // acquiring a second strong reference to the handle's weak owner.
    if (!root || !state || root->owner.owner_before(state) || state.owner_before(root->owner))
        throw Error("JavaScript value belongs to a different or closed context");
    return root;
}
Context::ValueHandle::Kind Context::ValueHandle::kind() const {
    switch (checked().stored.value.tag()) {
    case Tag::Empty:
    case Tag::Undefined: return Kind::Undefined;
    case Tag::Null: return Kind::Null;
    case Tag::Boolean: return Kind::Boolean;
    case Tag::Number: return Kind::Number;
    case Tag::String: return Kind::String;
    case Tag::BigInt: return Kind::BigInt;
    case Tag::Symbol: return Kind::Symbol;
    case Tag::Object: return Kind::Object;
    }
    throw Error("invalid JavaScript value");
}
bool Context::ValueHandle::asBoolean() const {
    auto value = checked().stored.value;
    if (!value.is(Tag::Boolean))
        throw Error("JavaScript value is not a Boolean");
    return value.asBoolean();
}
double Context::ValueHandle::asNumber() const {
    auto value = checked().stored.value;
    if (!value.is(Tag::Number))
        throw Error("JavaScript value is not a Number");
    return value.asNumber();
}
std::u16string Context::ValueHandle::asString() const {
    auto value = checked().stored.value;
    if (!value.is(Tag::String))
        throw Error("JavaScript value is not a String");
    AccountScope scope(&root->owner.lock()->account);
    return std::u16string(value.string());
}
std::string Context::ValueHandle::asBigIntString() const {
    auto value = checked().stored.value;
    if (!value.is(Tag::BigInt))
        throw Error("JavaScript value is not a BigInt");
    return value.big().format();
}
std::optional<std::u16string> Context::ValueHandle::symbolDescription() const {
    auto value = checked().stored.value;
    if (!value.is(Tag::Symbol))
        throw Error("JavaScript value is not a Symbol");
    auto *symbol = static_cast<Symbol *>(value.cell());
    if (!symbol->defined)
        return {};
    return std::u16string(symbol->description());
}

Context::Context(std::ostream &output, const RunOptions &options, std::span<const std::string> arguments)
    : state(std::make_shared<State>(streamOutput(output), arguments, options)) {}
Context::~Context() = default;
void Context::run(std::string_view source, std::string_view filename) {
    state->run(source, filename, state->module);
}
void Context::runModule(std::string_view source, std::string_view filename) {
    state->run(source, filename, true);
}
Context::CompiledCode::CompiledCode(const std::shared_ptr<State> &context, std::string_view inputName,
                                    int entryPoint, bool isModule, std::optional<Realm> target)
    : owner(context), filename(inputName), entry(entryPoint), module(isModule), realm(std::move(target)) {}
Context::CompiledCode Context::compile(std::string_view source, std::string_view filename) {
    const auto isModule = state->module;
    return CompiledCode(state, filename, state->compile(source, filename, isModule, *state->session.machine), isModule);
}
Context::CompiledCode Context::compileModule(std::string_view source, std::string_view filename) {
    return CompiledCode(state, filename, state->compile(source, filename, true, *state->session.machine), true);
}
Context::CompiledCode Context::compileModule(const Realm &realm, std::string_view source, std::string_view filename) {
    auto target = realm;
    auto &vm = State::realmMachine(state, target);
    const auto entry = state->compile(source, filename, true, vm);
    return CompiledCode(state, filename, entry, true, std::move(target));
}
void Context::State::registerNativeModule(const std::shared_ptr<State> &owner, Machine &vm,
                                          std::string_view specifier, std::span<const ModuleExport> exports,
                                          const ValueHandle *initializer) {
    Operation operation(*this);
    Value callback;
    if (initializer) {
        callback = initializer->requireOwner(owner)->stored.value;
        if (!callback.is(Tag::Object) || !callback.object()->callable())
            throw Error("native module initializer must be callable");
    }
    std::vector<std::pair<std::string, Value>> entries;
    entries.reserve(exports.size());
    for (const auto &entry : exports)
        entries.emplace_back(utf8(entry.name), entry.value.requireOwner(owner)->stored.value);
    if (!vm.modules)
        vm.modules = std::make_unique<ModuleGraph>(vm.program, vm.agent.allowHostModules, vm.agent.moduleLoader);
    vm.modules->registerNativeModule(vm, std::string(specifier), entries, callback);
}
void Context::registerNativeModule(std::string_view specifier, std::span<const ModuleExport> exports) {
    state->registerNativeModule(state, *state->session.machine, specifier, exports);
}
void Context::registerNativeModule(const Realm &realm, std::string_view specifier, std::span<const ModuleExport> exports) {
    state->registerNativeModule(state, State::realmMachine(state, realm), specifier, exports);
}
void Context::registerNativeModule(std::string_view specifier, std::span<const ModuleExport> exports,
                                   const ValueHandle &initializer) {
    state->registerNativeModule(state, *state->session.machine, specifier, exports, &initializer);
}
void Context::registerNativeModule(const Realm &realm, std::string_view specifier,
                                   std::span<const ModuleExport> exports, const ValueHandle &initializer) {
    state->registerNativeModule(state, State::realmMachine(state, realm), specifier, exports, &initializer);
}
void Context::State::setNativeModuleExport(Machine &vm, std::string_view specifier, std::u16string_view name,
                                           Value value) {
    Operation operation(*this, callbackDepth != 0);
    if (!vm.modules)
        throw Error("unknown native module");
    vm.modules->setNativeModuleExport(specifier, utf8(name), value);
}
void Context::setNativeModuleExport(std::string_view specifier, std::u16string_view name, const ValueHandle &value) {
    const auto root = value.requireOwner(state);
    state->setNativeModuleExport(*state->session.machine, specifier, name, root->stored.value);
}
void Context::setNativeModuleExport(const Realm &realm, std::string_view specifier, std::u16string_view name,
                                    const ValueHandle &value) {
    const auto root = value.requireOwner(state);
    state->setNativeModuleExport(State::realmMachine(state, realm), specifier, name, root->stored.value);
}
void Context::State::setNativeModulePrivateValue(Machine &vm, std::string_view specifier, Value value) {
    Operation operation(*this, callbackDepth != 0);
    if (!vm.modules)
        throw Error("unknown native module");
    vm.modules->setNativeModulePrivateValue(specifier, value);
}
Value Context::State::getNativeModulePrivateValue(Machine &vm, std::string_view specifier) {
    Operation operation(*this, callbackDepth != 0);
    if (!vm.modules)
        throw Error("unknown native module");
    return vm.modules->getNativeModulePrivateValue(specifier);
}
void Context::setNativeModulePrivateValue(std::string_view specifier, const ValueHandle &value) {
    state->setNativeModulePrivateValue(*state->session.machine, specifier, value.requireOwner(state)->stored.value);
}
void Context::setNativeModulePrivateValue(const Realm &realm, std::string_view specifier,
                                         const ValueHandle &value) {
    state->setNativeModulePrivateValue(State::realmMachine(state, realm), specifier,
                                      value.requireOwner(state)->stored.value);
}
Context::ValueHandle Context::getNativeModulePrivateValue(std::string_view specifier) {
    return State::retain(state, state->getNativeModulePrivateValue(*state->session.machine, specifier));
}
Context::ValueHandle Context::getNativeModulePrivateValue(const Realm &realm, std::string_view specifier) {
    return State::retain(state, state->getNativeModulePrivateValue(State::realmMachine(state, realm), specifier));
}
void Context::run(const CompiledCode &code) {
    if (code.owner.lock() != state)
        throw Error("compiled code belongs to a different context");
    auto &vm = code.realm ? State::realmMachine(state, *code.realm) : *state->session.machine;
    state->run(code.entry, code.filename, code.module, vm);
}
void Context::collectGarbage() {
    state->forgetKeys();
    auto &vm = *state->session.machine;
    vm.heap.requestCollection();
    if (state->evaluating)
        return;
    State::Operation operation(*state);
    vm.collect();
}
MemoryUsage Context::memoryUsage() const {
    return state->session.machine->memoryUsage();
}
void Context::setMemoryLimit(std::size_t bytes) {
    State::Operation operation(*state);
    state->account.setLimit(bytes);
    state->session.agent.heap.allocationBudget().limitToHeadroom();
}
void Context::setGCThreshold(std::size_t bytes) {
    State::Operation operation(*state);
    state->session.agent.heap.allocationBudget().setGCThreshold(bytes);
}
void Context::setStackSize(std::size_t bytes) {
    State::Operation operation(*state);
    state->session.agent.setStackLimit(bytes);
}
bool Context::hasPendingJobs() const {
    return !state->session.machine->promiseJobs.empty();
}
void Context::enqueueJob(const ValueHandle &function, std::span<const ValueHandle> arguments) {
    auto root = function.requireOwner(state);
    const auto callable = root->stored.value;
    if (!callable.is(Tag::Object) || !callable.object()->callable())
        throw Error("queued job requires a callable");
    State::Arguments input(state, arguments);
    State::Operation operation(*state, state->callbackDepth != 0);
    auto &vm = *state->session.machine;
    const auto values = input.view().empty() ? Value{} : vm.array(input.view());
    vm.enqueueJob({PromiseJob::Kind::HostCall, values, callable, {}});
}
bool Context::executePendingJob() {
    auto owner = state;
    State::Operation operation(*owner);
    auto &vm = *owner->session.machine;
    vm.checkAgentStop();
    try {
        const bool executed = vm.executeQueuedJob();
        if (executed && vm.heap.due())
            vm.collect();
        return executed;
    } catch (const Signal &signal) {
        auto thrown = State::retain(owner, signal.value);
        throw ScriptException(State::exceptionMessage(vm, signal, {}), std::move(thrown), signal.line);
    }
}
void Context::checkUnhandledRejections() {
    State::Operation operation(*state);
    state->session.machine->reportRejections();
}
void Context::setPromiseRejectionTracker(PromiseRejectionTracker callback) {
    State::Operation operation(*state);
    state->rejectionTracker = std::move(callback);
    state->session.agent.promiseRejectionObserver = state->rejectionTracker ? state.get() : nullptr;
}
std::optional<Context::PromiseStatus> Context::promiseStatus(const ValueHandle &handle) const {
    const auto value = handle.requireOwner(state)->stored.value;
    if (!value.is(Tag::Object) || value.object()->flavor != Flavor::Promise)
        return {};
    const auto &promise = *static_cast<const PromiseObject *>(value.object());
    const auto result = State::retain(state, promise.result);
    switch (promise.state) {
    case PromiseObject::State::Pending:
        return PromiseStatus{PromiseState::Pending, result};
    case PromiseObject::State::Fulfilled:
        return PromiseStatus{PromiseState::Fulfilled, result};
    case PromiseObject::State::Rejected:
        return PromiseStatus{PromiseState::Rejected, result};
    }
    return {};
}
Context::PromiseCapability Context::makePromiseCapability() {
    const auto owner = state;
    State::Operation operation(*owner, owner->callbackDepth != 0);
    auto &vm = *owner->session.machine;
    vm.globalInitializers.load(IntrinsicFamily::Promise);
    const auto capability = vm.newPromiseCapability(vm.promiseConstructor);
    return {State::retain(owner, capability.promise), State::retain(owner, capability.resolve),
            State::retain(owner, capability.reject)};
}
Context::ValueHandle Context::globalObject() {
    return state->create(state, [](Machine &vm) { return obj(vm.global); });
}
Context::Realm::Realm(ValueHandle global) : global(std::move(global)) {}
Machine &Context::State::realmMachine(const std::shared_ptr<State> &owner, const Realm &realm) {
    const auto global = realm.global.requireOwner(owner);
    return *global->stored.value.object()->dictionary()->initializers->realm;
}
Context::Realm Context::makeRealm() {
    return Realm(state->create(state, [](Machine &vm) {
        return obj(vm.createChildRealm(Machine::RealmHost::Embedding).global);
    }));
}
Context::ValueHandle Context::globalObject(const Realm &realm) {
    realm.global.requireOwner(state);
    return realm.global;
}
Context::ValueHandle Context::State::evaluateScript(const std::shared_ptr<State> &owner, Machine &vm,
                                                   std::string_view source, std::string_view filename,
                                                   const Value *receiver) {
    return capture(owner, filename, [&](Machine &) {
        return vm.evaluateScriptSource(source, false, filename, false, session.forceStrict, receiver);
    });
}
Context::ValueHandle Context::evaluateScript(std::string_view source, std::string_view filename) {
    return state->evaluateScript(state, *state->session.machine, source, filename);
}
Context::ValueHandle Context::evaluateScript(const Realm &realm, std::string_view source, std::string_view filename) {
    return state->evaluateScript(state, State::realmMachine(state, realm), source, filename);
}
Context::ValueHandle Context::evaluateScriptWithThis(const ValueHandle &receiver, std::string_view source,
                                                    std::string_view filename) {
    const auto root = receiver.requireOwner(state);
    return state->evaluateScript(state, *state->session.machine, source, filename, &root->stored.value);
}
Context::ValueHandle Context::evaluateScriptWithThis(const Realm &realm, const ValueHandle &receiver,
                                                    std::string_view source, std::string_view filename) {
    const auto root = receiver.requireOwner(state);
    return state->evaluateScript(state, State::realmMachine(state, realm), source, filename, &root->stored.value);
}
Context::ValueHandle Context::evaluateModule(const CompiledCode &module) {
    auto &vm = State::moduleMachine(state, module);
    return state->capture(state, module.filename, [&](Machine &) {
        return vm.startModule(module.entry, false, false);
    });
}
Context::ValueHandle Context::State::importModule(const std::shared_ptr<State> &owner, Machine &vm,
                                                 std::string_view referrer, std::string_view specifier) {
    return capture(owner, referrer, [&](Machine &) { return vm.importModuleFromHost(referrer, specifier); }, true);
}
Context::ValueHandle Context::importModule(std::string_view referrer, std::string_view specifier) {
    return state->importModule(state, *state->session.machine, referrer, specifier);
}
Context::ValueHandle Context::importModule(const Realm &realm, std::string_view referrer,
                                           std::string_view specifier) {
    return state->importModule(state, State::realmMachine(state, realm), referrer, specifier);
}
Machine &Context::State::moduleMachine(const std::shared_ptr<State> &owner, const CompiledCode &module) {
    if (!module.module || module.owner.lock() != owner)
        throw Error("expected a compiled module belonging to this context");
    return module.realm ? realmMachine(owner, *module.realm) : *owner->session.machine;
}
template <class Access>
decltype(auto) Context::State::accessLinkedModule(const std::shared_ptr<State> &owner,
                                                  const CompiledCode &module, Access access) {
    auto &vm = moduleMachine(owner, module);
    Operation operation(*this, callbackDepth != 0);
    try {
        vm.modules->link(vm, module.entry);
        return access(vm);
    } catch (const Signal &signal) {
        auto thrown = retain(owner, signal.value);
        throw ScriptException(exceptionMessage(vm, signal, module.filename), std::move(thrown), signal.line);
    }
}
void Context::linkModule(const CompiledCode &module) {
    state->accessLinkedModule(state, module, [](Machine &) {});
}
Context::ValueHandle Context::getModuleNamespace(const CompiledCode &module) {
    return state->accessLinkedModule(state, module, [&](Machine &vm) {
        return State::retain(state, vm.modules->nameSpace(vm, module.entry));
    });
}
Context::ValueHandle Context::getModuleImportMeta(const CompiledCode &module) {
    auto &vm = State::moduleMachine(state, module);
    State::Operation operation(*state, state->callbackDepth != 0);
    vm.modules->selectEntry(module.entry, vm.agent.moduleEntry);
    return State::retain(state, vm.modules->importMeta(vm, module.entry));
}
std::string Context::moduleName(const CompiledCode &module) const {
    return State::moduleMachine(state, module).program.modules[module.entry].file;
}
Context::ValueHandle Context::getProperty(const ValueHandle &base, std::u16string_view name) {
    if (state && state->canAccessData()) {
        const auto receiver = State::checkedRoot(base, state)->stored.value;
        if (receiver.is(Tag::String) && name == u"length")
            return State::retain(state, Value::constant(receiver.stringCell()->length));
        if (receiver.is(Tag::Object)) {
            auto *object = receiver.object();
            if (object->flavor == Flavor::Array && name == u"length")
                return State::retain(state, Value::constant(object->length));
            if (object->flavor == Flavor::Plain && object->shape()) {
                char bytes[Shape::maxKeyBytes];
                if (const auto text = utf8Into(name, bytes))
                    if (const auto *slot = object->readShapedField(*text))
                        return State::retain(state, *slot);
            }
        }
    }
    auto root = base.requireOwner(state);
    return state->capture(state, {}, [&](Machine &vm) {
        return vm.get(root->stored.value, utf8(name));
    }, true);
}
void Context::setProperty(const ValueHandle &base, std::u16string_view name, const ValueHandle &value) {
    if (state && state->canAccessData() &&
        state->writeData(State::checkedRoot(base, state)->stored.value,
                         State::checkedRoot(value, state)->stored.value, Value::empty(), name))
        return;
    auto receiver = base.requireOwner(state);
    auto input = value.requireOwner(state);
    auto owner = state;
    owner->withScriptEffects(owner, {}, [&](Machine &vm) {
        vm.set(receiver->stored.value, utf8(name), input->stored.value, true);
    }, true);
}
Context::ValueHandle Context::getPropertyByKey(const ValueHandle &base, const ValueHandle &key) {
    if (state && state->canAccessData()) {
        auto receiver = State::checkedRoot(base, state)->stored.value;
        auto property = State::checkedRoot(key, state)->stored.value;
        auto field = state->session.machine->indexedData(receiver, property);
        if (!field.is(Tag::Empty))
            return State::retain(state, field);
    }
    auto receiver = base.requireOwner(state);
    auto property = key.requireOwner(state);
    return state->capture(state, {}, [&](Machine &vm) {
        return vm.getIndex(receiver->stored.value, property->stored.value);
    }, true);
}
void Context::setPropertyByKey(const ValueHandle &base, const ValueHandle &key, const ValueHandle &value) {
    if (state && state->canAccessData() &&
        state->writeData(State::checkedRoot(base, state)->stored.value,
                         State::checkedRoot(value, state)->stored.value,
                         State::checkedRoot(key, state)->stored.value))
        return;
    auto receiver = base.requireOwner(state);
    auto property = key.requireOwner(state);
    auto input = value.requireOwner(state);
    auto owner = state;
    owner->withScriptEffects(owner, {}, [&](Machine &vm) {
        vm.setIndex(receiver->stored.value, property->stored.value, input->stored.value, true);
    }, true);
}
Context::ValueHandle Context::getPropertyAtIndex(const ValueHandle &base, std::int64_t index) {
    if (index >= 0 && index < UINT32_MAX && state && state->canAccessData()) {
        auto receiver = State::checkedRoot(base, state)->stored.value;
        auto field = state->session.machine->indexedData(receiver, Value::constant(double(index)));
        if (!field.is(Tag::Empty))
            return State::retain(state, field);
    }
    auto receiver = base.requireOwner(state);
    return state->capture(state, {}, [&](Machine &vm) {
        if (index >= 0 && index < UINT32_MAX)
            return vm.getIndex(receiver->stored.value, Value::constant(double(index)));
        return vm.get(receiver->stored.value, std::to_string(index));
    }, true);
}
void Context::setPropertyAtIndex(const ValueHandle &base, std::int64_t index, const ValueHandle &value) {
    if (index >= 0 && index < UINT32_MAX && state && state->canAccessData() &&
        state->writeData(State::checkedRoot(base, state)->stored.value,
                         State::checkedRoot(value, state)->stored.value, Value::constant(double(index))))
        return;
    auto receiver = base.requireOwner(state);
    auto input = value.requireOwner(state);
    auto owner = state;
    owner->withScriptEffects(owner, {}, [&](Machine &vm) {
        if (index >= 0 && index < UINT32_MAX)
            vm.setIndex(receiver->stored.value, Value::constant(double(index)), input->stored.value, true);
        else
            vm.set(receiver->stored.value, std::to_string(index), input->stored.value, true);
    }, true);
}
std::optional<Context::PropertyDescriptor> Context::getOwnPropertyDescriptor(const ValueHandle &base,
                                                                            std::u16string_view name) {
    auto receiver = base.requireOwner(state);
    return state->readOwnProperty(state, receiver->stored.value, [&](Machine &) { return utf8(name); });
}
std::optional<Context::PropertyDescriptor> Context::getOwnPropertyDescriptorByKey(const ValueHandle &base,
                                                                                 const ValueHandle &key) {
    auto receiver = base.requireOwner(state);
    auto property = key.requireOwner(state);
    return state->readOwnProperty(state, receiver->stored.value,
                                  [&](Machine &vm) { return vm.propertyKey(property->stored.value); });
}
namespace {
// Shared layout keys are in reverse insertion order. Symbols and integer
// indices use the general enumeration path instead.
struct RecordLayout {
    std::array<const Shape *, Shape::maxFields> fields;
    size_t count = 0;

    void reset(const Shape *shape, bool enumerableOnly) {
        count = 0;
        for (auto *field = shape; field->parent; field = field->parent)
            if (!enumerableOnly || shape->enumerable(field->size - 1))
                fields[count++] = field;
    }
    const Shape &operator[](size_t i) const { return *fields[count - 1 - i]; }
};

std::string encodeString(Value value, StringEncoding encoding = StringEncoding::Utf8) {
    auto *cell = value.stringCell();
    if (const auto bytes = cell->latin1View())
        return utf8FromLatin1(*bytes);
    if (auto *unit = cell->repeatUnit()) {
        // Encode one period without retaining an expanded UTF-16 backing.
        // A surrogate pair may straddle two copies in UTF-8.
        const bool joined = encoding == StringEncoding::Utf8 &&
                            (unit->codeUnitAt(0) & 0xfc00) == 0xdc00 &&
                            (unit->codeUnitAt(unit->length - 1) & 0xfc00) == 0xd800;
        if (!joined) {
            auto result = encodeString(Value::stringReference(unit), encoding);
            const size_t size = result.size() * (cell->length / unit->length);
            if (activeAccount)
                activeAccount->checkAvailable(size);
            result.reserve(size);
            while (result.size() < size)
                result.append(result, 0, std::min(result.size(), size - result.size()));
            return result;
        }
    }
    std::u16string scratch;
    auto text = cell->view(scratch);
    return encoding == StringEncoding::Cesu8 ? cesu8(text) : utf8(text);
}
} // namespace

bool Context::visitDataRecords(const ValueHandle &handle, const RecordVisitor &visitor) {
    auto owner = state;
    const auto root = handle.requireOwner(owner);
    auto value = root->stored.value;
    if (!value.is(Tag::Object) || value.object()->flavor != Flavor::Array)
        return false;
    const auto *array = value.object();
    if (array->indexedFields || array->length != array->elements.size())
        return false;

    State::Operation operation(*owner, owner->callbackDepth != 0);
    auto &vm = *owner->session.machine;
    vm.checkAgentStop();
    const auto rows = array->elements.view();
    // Validate before emitting any rows. A host can always fall back to
    // ordinary access without repeating a getter, trap or visitor effect.
    for (auto row : rows) {
        vm.checkAgentStop();
        if (!row.is(Tag::Object) || row.object()->flavor != Flavor::Plain)
            return false;
        const auto *object = row.object();
        const auto *shape = object->shape();
        if (!shape || shape->indexed || object->primitiveWrapper)
            return false;
        const auto fields = object->elements.view();
        for (unsigned i = 0; i < shape->size; ++i) {
            const auto tag = fields[i].tag();
            if ((tag < Tag::Undefined || tag > Tag::String) && shape->enumerable(i))
                return false;
        }
    }

    // A visit can itself start in a native JS callback. While borrowing
    // elements, disable its re-entry privilege so the rows cannot be mutated.
    struct ReadScope {
        size_t &depth;
        size_t previous;
        ~ReadScope() { depth = previous; }
    } scope{owner->callbackDepth, std::exchange(owner->callbackDepth, 0)};
    RecordLayout layout;
    const Shape *last = nullptr;
    std::vector<RecordField> fields;
    // Keep a small, visit-local copy of repeated short labels. The
    // visitor is free to move or modify every published string.
    struct Label {
        const String *source = nullptr;
        std::string text;
    };
    std::array<Label, 8> labels;
    for (auto row : rows) {
        vm.checkAgentStop();
        const auto *object = row.object();
        if (last != object->shape()) {
            last = object->shape();
            layout.reset(last, true);
            fields.resize(layout.count);
        }
        const auto values = object->elements.view();
        for (size_t i = 0; i < layout.count; ++i) {
            const auto &key = layout[i];
            const auto field = values[key.size - 1];
            auto &out = fields[i];
            out.name = key.key;
            if (field.is(Tag::String)) {
                auto *source = field.stringCell();
                const auto address = reinterpret_cast<uintptr_t>(source);
                auto &label = labels[((address >> 4) ^ (address >> 10)) % labels.size()];
                if (label.source == source) {
                    if (label.text.empty() && source->length)
                        label.text = encodeString(field);
                    out.value = label.text;
                } else {
                    label.source = source->length <= 64 ? source : nullptr;
                    label.text.clear();
                    out.value = encodeString(field);
                }
            } else if (field.is(Tag::Number))
                out.value = field.asNumber();
            else if (field.is(Tag::Boolean))
                out.value = truth(field);
            else if (field.is(Tag::Null))
                out.value = nullptr;
            else
                out.value = std::monostate{};
        }
        visitor(fields);
    }
    return true;
}

std::vector<Context::ValueHandle> Context::ownPropertyKeys(const ValueHandle &handle, PropertyKeyKind kind,
                                                          bool enumerableOnly) {
    if (state && !state->lastKeys.empty() && state->canAccessData()) {
        const auto value = State::checkedRoot(handle, state)->stored.value;
        if (value.is(Tag::Object) && value.object()->flavor == Flavor::Plain &&
            !value.object()->primitiveWrapper && value.object()->shape() == state->lastKeyShape) {
            if (kind == PropertyKeyKind::Symbol)
                return {};
            return state->lastKeys;
        }
    }
    auto root = handle.requireOwner(state);
    auto owner = state;
    std::vector<ValueHandle> result;
    owner->withScriptEffects(owner, {}, [&](Machine &vm) {
        auto value = root->stored.value;
        if (!value.is(Tag::Object))
            vm.error("TypeError", "property keys require an object");
        auto *object = value.object();
        if (const auto *shape = object->shape(); shape && !shape->indexed &&
            object->flavor == Flavor::Plain && !object->primitiveWrapper) {
            if (kind == PropertyKeyKind::Symbol)
                return;
            if (owner->lastKeyShape == shape && !owner->lastKeys.empty()) {
                result = owner->lastKeys;
                return;
            }
            // Shape keys are ordinary strings in insertion order. Avoid
            // constructing intermediate names and re-reading descriptors.
            RecordLayout layout;
            layout.reset(shape, enumerableOnly);
            result.reserve(layout.count);
            bool cacheable = shape->size <= 8 && !shape->nonEnumerable;
            for (size_t i = 0; i < layout.count; ++i) {
                const auto &name = layout[i].key;
                cacheable &= name.size() < 32;
                result.push_back(State::retain(owner, vm.keyValue(name)));
            }
            // Wait for a repeat before retaining handles. Hidden fields
            // require distinct filtered and unfiltered key lists.
            if (cacheable) {
                if (owner->lastKeyShape == shape)
                    owner->lastKeys = result;
                else {
                    owner->lastKeys.clear();
                    owner->lastKeyShape = shape;
                }
            }
            return;
        }
        auto names = vm.keys(object, false, kind != PropertyKeyKind::String);
        if (kind == PropertyKeyKind::Symbol) {
            std::erase_if(names, [](const std::string &key) {
                return key.empty() || uint8_t(key.front()) != 255;
            });
        }
        // Descriptor traps can run JavaScript. Protect symbols returned by ownKeys
        // until their descriptors have been checked and the selected keys retained.
        ProtectedCall guard(vm.protectedDepth);
        if (!enumerableOnly)
            result.reserve(names.size());
        for (const auto &name : names)
            if (!enumerableOnly || vm.enumerableOwn(object, name))
                result.push_back(State::retain(owner, vm.keyValue(name)));
    }, true);
    return result;
}
bool Context::defineProperty(const ValueHandle &base, std::u16string_view name, const ValueHandle &descriptor,
                             bool throwOnFailure) {
    auto receiver = base.requireOwner(state);
    auto input = descriptor.requireOwner(state);
    return state->defineOwnProperty(state, receiver->stored.value, input->stored.value,
                                    [&](Machine &) { return utf8(name); }, throwOnFailure);
}
bool Context::definePropertyByKey(const ValueHandle &base, const ValueHandle &key, const ValueHandle &descriptor,
                                  bool throwOnFailure) {
    auto receiver = base.requireOwner(state);
    auto property = key.requireOwner(state);
    auto input = descriptor.requireOwner(state);
    return state->defineOwnProperty(state, receiver->stored.value, input->stored.value,
        [&](Machine &vm) { return vm.propertyKey(property->stored.value); }, throwOnFailure);
}
template <class Key>
bool Context::State::defineHostDescriptor(const std::shared_ptr<State> &owner, Value base,
                                          const PropertyDescriptor &descriptor, Key makeKey, bool throwOnFailure) {
    Machine::PropertyRequest request{Value::boolean(descriptor.enumerable), Value::boolean(descriptor.configurable),
                                     Value::empty(), Value::empty(), Value::empty(), Value::empty()};
    std::shared_ptr<ValueHandle::Root> first, second;
    if (const auto *data = std::get_if<PropertyDescriptor::Data>(&descriptor.property)) {
        first = data->value.requireOwner(owner);
        request.value = first->stored.value;
        request.writable = Value::boolean(data->writable);
    } else {
        const auto &accessor = std::get<PropertyDescriptor::Accessor>(descriptor.property);
        first = accessor.getter.requireOwner(owner);
        second = accessor.setter.requireOwner(owner);
        request.getter = first->stored.value;
        request.setter = second->stored.value;
    }
    return queryScript(owner, [&](Machine &vm) {
        if (!base.is(Tag::Object))
            vm.error("TypeError", "property definition requires an object");
        ProtectedCall guard(vm.protectedDepth);
        const auto name = makeKey(vm);
        auto validAccessor = [](Value value) {
            return value.is(Tag::Empty) || value.is(Tag::Undefined) ||
                   (value.is(Tag::Object) && value.object()->callable());
        };
        if (!validAccessor(request.getter) || !validAccessor(request.setter))
            vm.error("TypeError", "invalid accessor");
        return vm.applyDescriptor(base.object(), name, request, throwOnFailure);
    });
}
bool Context::defineOwnProperty(const ValueHandle &base, std::u16string_view name,
                                const PropertyDescriptor &descriptor, bool throwOnFailure) {
    const auto receiver = base.requireOwner(state);
    return state->defineHostDescriptor(state, receiver->stored.value, descriptor,
                                       [&](Machine &) { return utf8(name); }, throwOnFailure);
}
bool Context::defineOwnPropertyByKey(const ValueHandle &base, const ValueHandle &key,
                                     const PropertyDescriptor &descriptor, bool throwOnFailure) {
    const auto receiver = base.requireOwner(state);
    const auto property = key.requireOwner(state);
    return state->defineHostDescriptor(state, receiver->stored.value, descriptor,
        [&](Machine &vm) { return vm.propertyKey(property->stored.value); }, throwOnFailure);
}
bool Context::hasProperty(const ValueHandle &base, std::u16string_view name) {
    auto receiver = base.requireOwner(state);
    return state->queryScript(state, [&](Machine &vm) {
        auto value = receiver->stored.value;
        return value.is(Tag::Object) && vm.has(value.object(), utf8(name));
    });
}
bool Context::hasPropertyByKey(const ValueHandle &base, const ValueHandle &key) {
    auto receiver = base.requireOwner(state);
    auto property = key.requireOwner(state);
    return state->queryScript(state, [&](Machine &vm) {
        auto value = receiver->stored.value;
        auto keyValue = property->stored.value;
        if (value.is(Tag::Object))
            return vm.has(value.object(), keyValue);
        (void)vm.propertyKey(keyValue);
        return false;
    });
}
bool Context::deleteProperty(const ValueHandle &base, std::u16string_view name, bool throwOnFailure) {
    auto receiver = base.requireOwner(state);
    return state->queryScript(state, [&](Machine &vm) {
        return vm.erase(receiver->stored.value, utf8(name), throwOnFailure);
    });
}
bool Context::deletePropertyByKey(const ValueHandle &base, const ValueHandle &key, bool throwOnFailure) {
    auto receiver = base.requireOwner(state);
    auto property = key.requireOwner(state);
    return state->queryScript(state, [&](Machine &vm) {
        return vm.eraseIndex(receiver->stored.value, property->stored.value, throwOnFailure);
    });
}
bool Context::isExtensible(const ValueHandle &handle) {
    auto root = handle.requireOwner(state);
    return state->queryScript(state, [&](Machine &vm) {
        auto value = root->stored.value;
        return value.is(Tag::Object) && vm.isExtensible(value.object());
    });
}
bool Context::preventExtensions(const ValueHandle &handle) {
    auto root = handle.requireOwner(state);
    return state->queryScript(state, [&](Machine &vm) {
        auto value = root->stored.value;
        return value.is(Tag::Object) && vm.preventExtensions(value.object());
    });
}
Context::ValueHandle Context::getPrototype(const ValueHandle &handle) {
    auto root = handle.requireOwner(state);
    return state->capture(state, {}, [&](Machine &vm) {
        auto value = root->stored.value;
        if (value.nullish())
            return Value::null();
        Object *prototype = value.is(Tag::Object) ? vm.getPrototype(value.object())
                          : value.is(Tag::BigInt) || value.is(Tag::Symbol) ? vm.symbolOrBigIntPrototype(value.tag())
                                                                         : vm.primitivePrototype(value.tag());
        return prototype ? obj(prototype) : Value::null();
    }, true);
}
void Context::setPrototype(const ValueHandle &handle, const ValueHandle &prototype) {
    auto root = handle.requireOwner(state);
    auto parent = prototype.requireOwner(state);
    auto owner = state;
    owner->withScriptEffects(owner, {}, [&](Machine &vm) {
        auto value = root->stored.value;
        auto next = parent->stored.value;
        if (value.nullish())
            vm.error("TypeError", "prototype assignment requires a non-null value");
        if (!next.is(Tag::Object) && !next.is(Tag::Null))
            vm.error("TypeError", "prototype must be an object or null");
        if (value.is(Tag::Object) && !vm.setPrototype(value.object(), next.is(Tag::Null) ? nullptr : next.object()))
            vm.error("TypeError", "cannot set prototype");
    }, true);
}
bool Context::strictEqual(const ValueHandle &left, const ValueHandle &right) const {
    AccountScope scope(&state->account);
    return equal(left.requireOwner(state)->stored.value, right.requireOwner(state)->stored.value);
}
bool Context::sameValue(const ValueHandle &left, const ValueHandle &right) const {
    AccountScope scope(&state->account);
    return rockjs::sameValue(left.requireOwner(state)->stored.value, right.requireOwner(state)->stored.value);
}
bool Context::sameValueZero(const ValueHandle &left, const ValueHandle &right) const {
    AccountScope scope(&state->account);
    const auto a = left.requireOwner(state)->stored.value;
    const auto b = right.requireOwner(state)->stored.value;
    return equal(a, b) || (a.is(Tag::Number) && b.is(Tag::Number) &&
                           std::isnan(a.asNumber()) && std::isnan(b.asNumber()));
}
bool Context::toBoolean(const ValueHandle &handle) const {
    return truth(handle.requireOwner(state)->stored.value);
}
double Context::toNumber(const ValueHandle &handle) {
    auto root = handle.requireOwner(state);
    return state->queryScript(state, [&](Machine &vm) {
        return vm.number(root->stored.value);
    });
}
int32_t Context::toInt32(const ValueHandle &handle) {
    return std::bit_cast<int32_t>(toUint32(handle));
}
uint32_t Context::toUint32(const ValueHandle &handle) {
    return uint32(toNumber(handle));
}
int64_t Context::toInt64(const ValueHandle &handle, bool allowBigInt) {
    if (allowBigInt) {
        const auto value = handle.requireOwner(state)->stored.value;
        if (value.is(Tag::BigInt))
            return std::bit_cast<int64_t>(value.big().low64());
    }
    const double n = toNumber(handle);
    if (n >= -0x1p63 && n < 0x1p63)
        return int64_t(n);
    if (!std::isfinite(n))
        return 0;
    const auto magnitude = uint64_t(std::fmod(std::abs(n), 0x1p64));
    return std::bit_cast<int64_t>(n < 0 ? -magnitude : magnitude);
}
int64_t Context::toBigInt64(const ValueHandle &handle) {
    const auto root = handle.requireOwner(state);
    return state->queryScript(state, [&](Machine &vm) {
        return std::bit_cast<int64_t>(vm.toBigInt(root->stored.value).big().low64());
    });
}
uint64_t Context::toIndex(const ValueHandle &handle) {
    const auto root = handle.requireOwner(state);
    return state->queryScript(state, [&](Machine &vm) {
        return vm.toIndex(root->stored.value);
    });
}
Context::ValueHandle Context::toString(const ValueHandle &handle) {
    auto root = handle.requireOwner(state);
    return state->capture(state, {}, [&](Machine &vm) {
        return vm.stringValue(root->stored.value);
    }, true);
}
std::string Context::toUtf8(const ValueHandle &handle, StringEncoding encoding) {
    if (state && state->canAccessData()) {
        const auto value = State::checkedRoot(handle, state)->stored.value;
        if (value.is(Tag::String)) {
            // Both encodings preserve ASCII. A direct copy neither
            // changes the backing nor needs a VM allocation scope.
            if (auto bytes = value.stringCell()->asciiView())
                return std::string(*bytes);
            State::Operation operation(*state);
            return encodeString(value, encoding);
        }
    }
    const auto root = handle.requireOwner(state);
    return state->queryScript(state, [&](Machine &vm) {
        return encodeString(vm.stringValue(root->stored.value), encoding);
    });
}
Context::ValueHandle Context::toPropertyKey(const ValueHandle &handle) {
    auto root = handle.requireOwner(state);
    return state->capture(state, {}, [&](Machine &vm) {
        auto primitive = vm.primitive(root->stored.value, "string");
        return primitive.is(Tag::Symbol) ? primitive : vm.stringValue(primitive);
    }, true);
}
bool Context::isArray(const ValueHandle &handle) const {
    const auto value = handle.requireOwner(state)->stored.value;
    try {
        return state->session.machine->isArray(value);
    } catch (const Signal &signal) {
        throw ScriptException("Cannot inspect a revoked array proxy", State::retain(state, signal.value), signal.line);
    }
}
bool Context::isError(const ValueHandle &handle) const {
    const auto value = handle.requireOwner(state)->stored.value;
    return value.is(Tag::Object) && value.object()->flavor == Flavor::Error;
}
bool Context::isInstanceOf(const ValueHandle &value, const ValueHandle &constructor) {
    auto candidate = value.requireOwner(state);
    auto target = constructor.requireOwner(state);
    return state->queryScript(state, [&](Machine &vm) {
        return truth(vm.binary(Operator::Instance, candidate->stored.value, target->stored.value));
    });
}
bool Context::isCallable(const ValueHandle &handle) const {
    const auto value = handle.requireOwner(state)->stored.value;
    return value.is(Tag::Object) && value.object()->callable();
}
bool Context::isConstructor(const ValueHandle &handle) const {
    const auto value = handle.requireOwner(state)->stored.value;
    return state->session.machine->constructible(value);
}
Context::ValueHandle Context::call(const ValueHandle &function, std::span<const ValueHandle> arguments,
                                   const ValueHandle *receiver) {
    auto callee = function.requireOwner(state);
    auto self = receiver ? receiver->requireOwner(state) : nullptr;
    State::Arguments input(state, arguments);
    return state->capture(
        state, {},
        [&](Machine &vm) {
            return vm.call(callee->stored.value, self ? self->stored.value : Value{}, input.view());
        },
        true);
}
Context::ValueHandle Context::construct(const ValueHandle &function, std::span<const ValueHandle> arguments,
                                        const ValueHandle *newTarget) {
    auto callee = function.requireOwner(state);
    auto target = newTarget ? newTarget->requireOwner(state) : callee;
    State::Arguments input(state, arguments);
    return state->capture(state, {}, [&](Machine &vm) {
        if (!vm.constructible(callee->stored.value) || !vm.constructible(target->stored.value))
            vm.error("TypeError", "value is not a constructor");
        return vm.constructWithTarget(callee->stored.value, target->stored.value.object(), input.view());
    }, true);
}
Context::ValueHandle Context::State::createNative(std::u16string_view name, int arity, NativeCallback callback,
                                                  bool constructor) {
    if (arity < 0 || !callback)
        throw Error("native function requires a callback and nonnegative arity");
    const auto owner = shared_from_this();
    return create(owner, [&](Machine &vm) {
        auto *bridge = vm.heap.make<NativeBridge>(owner, std::move(callback));
        return vm.makeHostFunction(utf8(name), arity, bridge, constructor);
    });
}
Context::ValueHandle Context::makeFunction(std::u16string_view name, int arity, NativeCallback callback) {
    return state->createNative(name, arity, std::move(callback), false);
}
Context::ValueHandle Context::makeFunction(std::u16string_view name, int arity, std::span<const ValueHandle> data,
                                          NativeDataCallback callback) {
    if (arity < 0 || !callback)
        throw Error("native function requires a callback and nonnegative arity");
    State::Arguments held(state, data);
    return state->create(state, [&](Machine &vm) {
        auto *bridge =
            vm.heap.make<State::NativeDataBridge>(state, std::move(callback), held.takeValues());
        vm.heap.chargeStorage(bridge->data.capacity() * sizeof(Value));
        return vm.makeHostFunction(utf8(name), arity, bridge);
    });
}
Context::ValueHandle Context::makeConstructor(std::u16string_view name, int arity, NativeCallback callback) {
    return state->createNative(name, arity, std::move(callback), true);
}
[[noreturn]] void Context::throwValue(const ValueHandle &value) {
    value.requireOwner(state);
    throw ScriptException("JavaScript evaluation threw a value", value, state->session.machine->currentLine());
}
Context::ValueHandle Context::makeUndefined() {
    return state->create(state, [](Machine &) { return Value{}; });
}
Context::ValueHandle Context::makeNull() {
    return state->create(state, [](Machine &) { return Value::null(); });
}
Context::ValueHandle Context::makeArray(std::span<const ValueHandle> items) {
    if (items.size() > UINT32_MAX)
        throw Error("invalid array length");
    State::Arguments input(state, items);
    return state->create(state, [&](Machine &vm) { return vm.array(input.view()); });
}
Context::ValueHandle Context::makeObject() {
    return state->create(state, [](Machine &vm) { return obj(vm.plain(vm.objectProto)); });
}
namespace {
Object *checkedPrototype(Value value) {
    if (value.is(Tag::Object))
        return value.object();
    if (value.is(Tag::Null))
        return nullptr;
    throw Error("object prototype must be an object or null");
}
HostObjectSlots *hostSlots(Value value, uint32_t type) {
    auto *slots = value.is(Tag::Object) ? payloadIf<HostObject>(value.object()) : nullptr;
    return slots && slots->type == type ? slots : nullptr;
}
HostObjectSlots &checkedHostSlots(Value value, uint32_t type) {
    if (auto *slots = hostSlots(value, type))
        return *slots;
    throw Error("object is not an instance of the host type");
}
} // namespace
Value Context::State::hostTypePrototype(const Machine &vm, uint32_t id) const {
    const auto &realm = static_cast<const RealmRecord &>(*vm.realmRecord);
    if (const auto &prototypes = realm.hostObjectPrototypes) {
        const auto it = prototypes->find(id);
        if (it != prototypes->end())
            return it->second;
    }
    if (hostTypesWithNullPrototype && hostTypesWithNullPrototype->contains(id))
        return Value::null();
    return obj(vm.objectProto);
}
Context::ValueHandle Context::makeObject(const ValueHandle &prototype) {
    const auto root = prototype.requireOwner(state);
    auto *object = checkedPrototype(root->stored.value);
    return state->create(state, [&](Machine &vm) { return obj(vm.plain(object)); });
}
Context::HostObjectType::HostObjectType(const std::shared_ptr<State> &state, uint32_t id) : owner(state), id(id) {}
uint32_t Context::HostObjectType::requireOwner(const std::shared_ptr<State> &state) const {
    if (owner.lock() != state)
        throw Error("host object type belongs to a different or closed context");
    return id;
}
Context::HostObjectType Context::registerHostObjectType() {
    return registerHostObjectType(HostObjectPrototype::Object);
}
Context::HostObjectType Context::registerHostObjectType(HostObjectPrototype defaultPrototype) {
    if (state->lastHostObjectType == std::numeric_limits<uint32_t>::max())
        throw Error("too many host object types");
    const auto id = state->lastHostObjectType + 1;
    if (defaultPrototype == HostObjectPrototype::Null) {
        auto &types = state->hostTypesWithNullPrototype;
        if (!types)
            types = std::make_unique<std::unordered_set<uint32_t>>();
        types->insert(id);
    }
    state->lastHostObjectType = id;
    return {state, id};
}
Context::ValueHandle Context::hostObjectPrototype(const HostObjectType &type) const {
    const auto id = type.requireOwner(state);
    return State::retain(state, state->hostTypePrototype(*state->session.machine, id));
}
Context::ValueHandle Context::hostObjectPrototype(const Realm &realm, const HostObjectType &type) const {
    const auto id = type.requireOwner(state);
    auto &vm = State::realmMachine(state, realm);
    return State::retain(state, state->hostTypePrototype(vm, id));
}
void Context::State::setHostObjectPrototype(Machine &vm, uint32_t id, Value prototype) {
    Operation operation(*this, callbackDepth != 0);
    auto &prototypes = static_cast<RealmRecord &>(*vm.realmRecord).hostObjectPrototypes;
    if (!prototypes)
        prototypes = std::make_unique<RealmRecord::HostPrototypes>();
    prototypes->insert_or_assign(id, prototype);
}
void Context::setHostObjectPrototype(const HostObjectType &type, const ValueHandle &prototype) {
    const auto id = type.requireOwner(state);
    const auto root = prototype.requireOwner(state);
    state->setHostObjectPrototype(*state->session.machine, id, root->stored.value);
}
void Context::setHostObjectPrototype(const Realm &realm, const HostObjectType &type, const ValueHandle &prototype) {
    const auto id = type.requireOwner(state);
    const auto root = prototype.requireOwner(state);
    state->setHostObjectPrototype(State::realmMachine(state, realm), id, root->stored.value);
}
Context::ValueHandle Context::State::createHostObject(const std::shared_ptr<State> &owner, Machine &vm,
                                                     uint32_t id, std::shared_ptr<void> data,
                                                     const ValueHandle *prototype) {
    const auto root = prototype ? prototype->requireOwner(owner) : nullptr;
    return create(owner, [&](Machine &) {
        auto prototypeValue = root ? root->stored.value : hostTypePrototype(vm, id);
        if (!root && !prototypeValue.is(Tag::Object))
            prototypeValue = Value::null();
        auto *base = checkedPrototype(prototypeValue);
        auto *object = vm.heap.make<HostObject>(base, HostObjectSlots{id, std::move(data), {}});
        object->setShape(&vm.emptyShape);
        return obj(object);
    });
}
Context::ValueHandle Context::makeHostObject(const HostObjectType &type, std::shared_ptr<void> data,
                                            const ValueHandle *prototype) {
    const auto id = type.requireOwner(state);
    return state->createHostObject(state, *state->session.machine, id, std::move(data), prototype);
}
Context::ValueHandle Context::makeHostObject(const Realm &realm, const HostObjectType &type,
                                            std::shared_ptr<void> data, const ValueHandle *prototype) {
    const auto id = type.requireOwner(state);
    return state->createHostObject(state, State::realmMachine(state, realm), id, std::move(data), prototype);
}
std::optional<std::shared_ptr<void>> Context::hostObjectData(const HostObjectType &type,
                                                            const ValueHandle &handle) const {
    const auto id = type.requireOwner(state);
    const auto root = handle.requireOwner(state);
    if (const auto *slots = hostSlots(root->stored.value, id))
        return slots->data;
    return std::nullopt;
}
void Context::setHostObjectReferences(const HostObjectType &type, const ValueHandle &object,
                                      std::span<const ValueHandle> references) {
    const auto id = type.requireOwner(state);
    const auto root = object.requireOwner(state);
    State::Operation operation(*state, state->callbackDepth != 0);
    auto &slots = checkedHostSlots(root->stored.value, id);
    State::Arguments held(state, references);
    auto values = held.takeValues();
    state->session.agent.heap.chargeStorage(values.capacity() * sizeof(Value));
    slots.references = std::move(values);
}
Context::ValueHandle Context::hostObjectReference(const HostObjectType &type, const ValueHandle &object,
                                                std::size_t index) const {
    const auto id = type.requireOwner(state);
    const auto root = object.requireOwner(state);
    const auto &slots = checkedHostSlots(root->stored.value, id);
    if (index >= slots.references.size())
        throw Error("host object reference index is out of range");
    return State::retain(state, slots.references[index]);
}
Context::ValueHandle Context::makeBoolean(bool value) {
    return state->create(state, [value](Machine &) { return Value::boolean(value); });
}
Context::ValueHandle Context::makeNumber(double value) {
    // A cached finite number requires neither an allocation nor an account
    // switch. Preserve the host collection point and reentry checks.
    if (state && !state->evaluating && !state->session.machine->heap.due() && std::isfinite(value)) {
        for (auto &slot : state->numberRoots) {
            if (slot.use_count() == 1) {
                slot->stored.value = Value::constant(value);
                return ValueHandle(slot);
            }
        }
    }
    return state->create(state, [value](Machine &vm) { return Value::number(value, vm.heap); });
}
Context::ValueHandle Context::makeDate(double epochMilliseconds) {
    return state->create(state, [epochMilliseconds](Machine &vm) {
        auto *prototype = vm.intrinsicPrototype(Native::Date);
        return obj(vm.heap.makeDateObject(prototype, clipDate(epochMilliseconds)));
    });
}
Context::ValueHandle Context::makeString(std::u16string_view value) {
    return state->create(state, [value](Machine &vm) { return vm.copyString(value); });
}
Context::ValueHandle Context::makeUtf8String(std::string_view value) {
    return state->create(state, [value](Machine &vm) { return vm.hostText(value); });
}
Context::ValueHandle Context::makeBigInt(std::u16string_view value) {
    return state->create(state, [value](Machine &vm) { return vm.parseBigInt(value); });
}
Context::ValueHandle Context::makeBigInt64(std::int64_t value) {
    return state->create(state, [value](Machine &vm) { return vm.bigWord(value); });
}
Context::ValueHandle Context::makeBigUint64(std::uint64_t value) {
    return state->create(state, [value](Machine &vm) {
        if (value <= INT64_MAX)
            return vm.bigWord(static_cast<std::int64_t>(value));
        return vm.heap.makeInteger(BigInt(value));
    });
}
Context::ValueHandle Context::makeSymbol(std::optional<std::u16string_view> description) {
    return state->create(state, [description](Machine &vm) {
        auto value = vm.symbol(std::u16string(description.value_or(u"")));
        static_cast<Symbol *>(value.cell())->defined = description.has_value();
        return value;
    });
}
Context::ValueHandle Context::makeArrayBuffer(std::vector<std::byte> bytes) {
    return state->create(state, [&](Machine &vm) {
        vm.globalInitializers.load(IntrinsicFamily::Binary);
        return obj(vm.createBuffer(std::move(bytes)));
    });
}
Context::ValueHandle Context::adoptArrayBuffer(ArrayBufferStorage bytes, std::size_t byteLength) {
    if (byteLength && !bytes)
        throw Error("nonempty ArrayBuffer requires backing storage");
    return state->create(state, [&](Machine &vm) {
        if (byteLength > maxBufferBytes)
            vm.error("RangeError", "invalid array buffer length");
        vm.globalInitializers.load(IntrinsicFamily::Binary);
        return obj(vm.adoptBufferStorage(BufferBytes(std::move(bytes), uint32_t(byteLength))));
    });
}
Context::ValueHandle Context::allocateArrayBuffer(std::size_t byteLength, std::optional<std::size_t> maxByteLength) {
    return state->create(state, [&](Machine &vm) {
        vm.globalInitializers.load(IntrinsicFamily::Binary);
        return obj(vm.createBuffer(byteLength, false, maxByteLength));
    });
}
Context::ValueHandle Context::adoptSharedArrayBuffer(ArrayBufferStorage bytes, std::size_t byteLength) {
    if (byteLength && !bytes)
        throw Error("nonempty SharedArrayBuffer requires backing storage");
    return state->create(state, [&](Machine &vm) {
        if (byteLength > maxBufferBytes)
            vm.error("RangeError", "invalid array buffer length");
        vm.globalInitializers.load(IntrinsicFamily::SharedBuffers);
        return obj(vm.adoptSharedBufferStorage(BufferBytes(std::move(bytes), uint32_t(byteLength))));
    });
}
Context::ValueHandle Context::allocateSharedArrayBuffer(std::size_t byteLength, std::optional<std::size_t> maxByteLength) {
    return state->create(state, [&](Machine &vm) {
        vm.globalInitializers.load(IntrinsicFamily::SharedBuffers);
        return obj(vm.createBuffer(byteLength, true, maxByteLength));
    });
}
Context::ValueHandle Context::makeTypedArray(TypedArrayKind kind, std::span<const ValueHandle> arguments) {
    constexpr std::array types{
        ElementType::I8, ElementType::U8, ElementType::Clamped, ElementType::I16,
        ElementType::U16, ElementType::I32, ElementType::U32, ElementType::F16,
        ElementType::F32, ElementType::F64, ElementType::BigI64, ElementType::BigU64
    };
    const auto index = static_cast<std::size_t>(kind);
    if (index >= types.size())
        throw Error("unknown typed array kind");
    const auto type = static_cast<unsigned>(types[index]);
    State::Arguments input(state, arguments);
    return state->capture(state, {}, [&](Machine &vm) {
        vm.globalInitializers.load(IntrinsicFamily(unsigned(IntrinsicFamily::TypedI8) + type));
        auto *constructor = vm.typedConstructors[type];
        return vm.constructWithTarget(obj(constructor), constructor, input.view());
    }, true);
}

namespace {
BufferStorage &checkedBuffer(Value value, bool allowDetached = false) {
    auto *buffer = value.is(Tag::Object) ? payloadIf<BufferObject>(value.object()) : nullptr;
    if (!buffer)
        throw Error("expected an ArrayBuffer or SharedArrayBuffer");
    if (buffer->detached && !allowDetached)
        throw Error("cannot access a detached ArrayBuffer");
    return *buffer;
}
} // namespace

Context::TypedArrayBuffer Context::typedArrayBuffer(const ValueHandle &handle) const {
    const auto root = handle.requireOwner(state);
    State::Operation operation(*state, state->callbackDepth != 0);
    const auto value = root->stored.value;
    const auto *view = value.is(Tag::Object) ? payloadIf<ViewObject>(value.object()) : nullptr;
    if (!view)
        throw Error("expected a TypedArray");
    if (view->outOfBounds())
        throw Error("cannot access a detached or out-of-bounds TypedArray");
    const auto width = elementSize(view->type);
    return {State::retain(state, obj(view->buffer)), view->offset, size_t(view->length()) * width, width,
            size_t(view->fixedLength) * width};
}

void Context::detachArrayBuffer(const ValueHandle &buffer) {
    const auto root = buffer.requireOwner(state);
    State::Operation operation(*state, state->callbackDepth != 0);
    const auto value = root->stored.value;
    auto &storage = checkedBuffer(value, true);
    if (storage.shared() || storage.isImmutable())
        throw Error("expected a detachable ArrayBuffer");
    if (!storage.detached) {
        state->session.machine->detachBuffer(storage);
        value.object()->length = 0;
    }
}
std::span<const std::byte> Context::viewArrayBuffer(const ValueHandle &buffer) const {
    const auto root = buffer.requireOwner(state);
    State::Operation operation(*state, state->callbackDepth != 0);
    auto &storage = checkedBuffer(root->stored.value);
    if (storage.shared())
        throw Error("expected an ordinary ArrayBuffer");
    storage.pinLocal();
    return storage.local().view();
}
std::span<std::byte> Context::editArrayBuffer(const ValueHandle &buffer) {
    const auto root = buffer.requireOwner(state);
    State::Operation operation(*state, state->callbackDepth != 0);
    auto &storage = checkedBuffer(root->stored.value);
    if (storage.shared() || storage.isImmutable())
        throw Error("expected an ordinary mutable ArrayBuffer");
    storage.pinLocal();
    return storage.editLocal().view();
}
std::vector<std::byte> Context::copyArrayBuffer(const ValueHandle &buffer) {
    auto root = buffer.requireOwner(state);
    State::Operation operation(*state, state->callbackDepth != 0);
    const auto &storage = checkedBuffer(root->stored.value);
    return storage.withBytes([](auto bytes) {
        return std::vector<std::byte>(bytes.begin(), bytes.end());
    });
}
void Context::writeArrayBuffer(const ValueHandle &buffer, std::size_t offset, std::span<const std::byte> bytes) {
    auto root = buffer.requireOwner(state);
    State::Operation operation(*state, state->callbackDepth != 0);
    auto &storage = checkedBuffer(root->stored.value);
    if (storage.isImmutable())
        throw Error("cannot write to an immutable ArrayBuffer");
    storage.editBytes([&](auto output) {
        if (offset > output.size() || bytes.size() > output.size() - offset)
            throw Error("ArrayBuffer write is out of bounds");
        if (!bytes.empty())
            std::memmove(output.data() + offset, bytes.data(), bytes.size());
    });
}
namespace {
bool asciiJson(std::string_view bytes) {
    while (bytes.size() >= sizeof(uint64_t)) {
        uint64_t word;
        std::memcpy(&word, bytes.data(), sizeof(word));
        if (word & UINT64_C(0x8080808080808080))
            return false;
        bytes.remove_prefix(sizeof(word));
    }
    return std::ranges::all_of(bytes, [](unsigned char c) { return c < 128; });
}
} // namespace
Context::ValueHandle Context::parseJson(std::string_view input, std::string_view filename, JsonSyntax syntax) {
    return state->capture(state, filename, [&](Machine &vm) {
        if (syntax == JsonSyntax::Extended)
            return vm.parseJson(vm.text(input), {}, true);
        if (asciiJson(input))
            return vm.parseLatinJson(input);
        return vm.parseJsonText(utf16(input));
    }, true);
}
Context::ValueHandle Context::stringifyJson(const ValueHandle &handle, const ValueHandle *replacer,
                                            const ValueHandle *space) {
    auto root = handle.requireOwner(state);
    auto transformation = replacer ? replacer->requireOwner(state) : nullptr;
    auto padding = space ? space->requireOwner(state) : nullptr;
    return state->capture(state, {}, [&](Machine &vm) {
        Value args[] = {root->stored.value, transformation ? transformation->stored.value : Value{},
                        padding ? padding->stored.value : Value{}};
        // Keep recursive serialization state alive through replacer and toJSON calls.
        ProtectedCall guard(vm.protectedDepth);
        return vm.jsonBuiltin(Native::JsonStringify, args);
    }, true);
}
std::vector<std::byte> Context::serializeValue(const ValueHandle &value) {
    auto root = value.requireOwner(state);
    State::Operation operation(*state, state->callbackDepth != 0);
    auto &vm = *state->session.machine;
    try {
        return vm.writeValueArchive(root->stored.value);
    } catch (const Signal &signal) {
        vm.uncaught(signal, {});
    }
}
Context::ValueHandle Context::deserializeValue(std::span<const std::byte> bytes) {
    return state->create(state, [&](Machine &vm) {
        return readValueArchive(vm, bytes);
    });
}

std::vector<std::byte> Context::serializeValue(const ValueHandle &value, ValueArchiveFormat format) {
    if (format == ValueArchiveFormat::Rockjs)
        return serializeValue(value);
    if (format != ValueArchiveFormat::QuickJSBinaryJsonV5)
        throw Error("unknown value archive format");
    auto root = value.requireOwner(state);
    State::Operation operation(*state, state->callbackDepth != 0);
    auto &vm = *state->session.machine;
    try {
        return writeBinaryJson(vm, root->stored.value);
    } catch (const Signal &signal) {
        vm.uncaught(signal, {});
    }
}
Context::ValueHandle Context::deserializeValue(std::span<const std::byte> bytes, ValueArchiveFormat format) {
    if (format == ValueArchiveFormat::Rockjs)
        return deserializeValue(bytes);
    if (format != ValueArchiveFormat::QuickJSBinaryJsonV5)
        throw Error("unknown value archive format");
    return state->create(state, [&](Machine &vm) {
        return readBinaryJson(vm, bytes);
    });
}

struct IncludedScripts::State : ScriptSession {
    using ScriptSession::ScriptSession;
};

IncludedScripts::IncludedScripts(std::FILE *output, std::span<const std::string> arguments, const RunOptions &options)
    : state(std::make_unique<State>(fileOutput(output), arguments, options)) {}
IncludedScripts::~IncludedScripts() = default;
void IncludedScripts::include(std::string_view source, std::string_view filename) {
    state->machine->includeScript(source, filename, state->forceStrict);
}
void IncludedScripts::run(std::string_view source, std::string_view filename, bool module, bool linkOnly) {
    state->machine->runSource(source, filename, module, linkOnly, state->forceStrict);
}
void IncludedScripts::evaluateInteractive(std::string_view source, std::FILE *diagnostics,
                                          bool hexadecimal, bool timing) {
    state->machine->evaluateInteractive(source, fileOutput(diagnostics), state->forceStrict, hexadecimal, timing);
}
std::vector<std::string> IncludedScripts::completeInteractive(std::string_view object, std::string_view prefix) {
    return state->machine->completeInteractive(object, prefix);
}
void IncludedScripts::dumpMemory() const { state->machine->dumpMemory(); }
} // namespace rockjs
