#include "rockjs/engine.hpp"
#include "vm/modules.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include <algorithm>

namespace rockjs {
Value ModuleGraph::evaluate(Machine &machine, int id) {
    using State = Instance::State;
    if (instances.at(id).cycleRoot != -1)
        id = instances.at(id).cycleRoot;
    auto &item = instances.at(id);
    if (!item.completion.promise.is(Tag::Undefined))
        return item.completion.promise;
    if (machine.promiseConstructor.is(Tag::Undefined))
        machine.globalInitializers.load(IntrinsicFamily::Promise);
    item.completion = machine.newPromiseCapability(machine.promiseConstructor);
    std::vector<int> unfinished;
    int index = 0;
    auto failEvaluation = [&](Value reason) {
        for (int pending : unfinished) {
            auto &aborted = instances.at(pending);
            aborted.state = State::Evaluated;
            aborted.failure = reason;
            aborted.cycleRoot = id;
            aborted.asyncOrder = -1;
        }
    };
    try {
        evaluate(machine, id, unfinished, index);
        if (item.state == State::Evaluated)
            machine.call(item.completion.resolve, {}, {});
    } catch (const Signal &failure) {
        failEvaluation(failure.value);
        machine.call(item.completion.reject, {}, {&failure.value, 1});
    } catch (const HostInterrupt &) {
        const auto reason = machine.makeError("Error", "module evaluation interrupted");
        failEvaluation(reason);
        item.state = State::Evaluated;
        item.failure = reason;
        item.asyncOrder = -1;
        static_cast<PromiseObject *>(item.completion.promise.object())->handled = true;
        machine.settlePromise(item.completion.promise, reason, true);
        throw;
    }
    return item.completion.promise;
}
bool ModuleGraph::evaluationComplete(const Instance &item) const {
    return (item.cycleRoot < 0 ? item : instances.at(item.cycleRoot)).state == Instance::State::Evaluated;
}
bool ModuleGraph::readyForSyncExecution(int id, std::unordered_set<int> &seen) const {
    using State = Instance::State;
    if (!seen.insert(id).second)
        return true;
    const auto &item = instances.at(id);
    if (evaluationComplete(item))
        return true;
    if (item.state != State::Linked || program.modules[id].topLevelAwait)
        return false;
    return std::all_of(item.dependencies.begin(), item.dependencies.end(), [&](int dependency) {
        return readyForSyncExecution(dependency, seen);
    });
}
void ModuleGraph::evaluateSync(Machine &caller, int id) {
    const auto &item = instances.at(id);
    if (evaluationComplete(item)) {
        const auto &root = item.cycleRoot < 0 ? item : instances.at(item.cycleRoot);
        if (!root.failure.is(Tag::Empty))
            throw Signal{root.failure, caller.currentLine()};
        return;
    }
    std::unordered_set<int> seen;
    if (!readyForSyncExecution(id, seen))
        caller.error("TypeError", "deferred module cannot yet be evaluated synchronously");
    auto &owner = static_cast<RealmRecord *>(realm)->machine;
    if (owner.agent.activeRealms.size() >= owner.stackProbeDepth)
        caller.checkDeepStack(owner.agent.activeRealms.size());
    auto &active = owner.agent.activeRealms;
    active.push_back(&owner);
    struct RealmRoot {
        std::vector<Machine *> &active;
        ~RealmRoot() { active.pop_back(); }
    } root{active};
    auto result = evaluate(owner, id);
    auto &promise = *static_cast<PromiseObject *>(result.object());
    if (promise.state == PromiseObject::State::Pending)
        caller.error("TypeError", "deferred module cannot yet be evaluated synchronously");
    if (promise.state == PromiseObject::State::Rejected) {
        promise.handled = true;
        owner.pendingRejections.erase(promise.rejectionId);
        throw Signal{promise.result, caller.currentLine()};
    }
}
void ModuleGraph::gatherAsyncDependencies(int id, std::unordered_set<int> &seen,
                                          std::vector<int> &result) const {
    if (!seen.insert(id).second)
        return;
    const auto &item = instances.at(id);
    const bool async = program.modules[id].topLevelAwait;
    if (evaluationComplete(item) && (!async || item.failure.is(Tag::Empty)))
        return;
    if (item.state != Instance::State::Linked || async) {
        if (std::find(result.begin(), result.end(), id) == result.end())
            result.push_back(id);
        return;
    }
    for (int dependency : item.dependencies)
        gatherAsyncDependencies(dependency, seen, result);
}
std::vector<int> ModuleGraph::asyncDependencies(int id) const {
    std::vector<int> result;
    std::unordered_set<int> seen;
    gatherAsyncDependencies(id, seen, result);
    return result;
}
void ModuleGraph::evaluate(Machine &machine, int id, std::vector<int> &stack, int &index) {
    using State = Instance::State;
    auto &item = instances.at(id);
    if (!item.failure.is(Tag::Empty))
        throw Signal{item.failure, 1};
    if (item.state != State::Linked)
        return;
    item.state = State::Evaluating;
    item.index = item.ancestor = index++;
    stack.push_back(id);
    const auto &record = program.modules[id];
    std::vector<int> dependencies;
    for (size_t i = 0; i < record.requests.size(); ++i) {
        const int dependency = item.dependencies[i];
        if (record.requests[i].phase == ModulePhase::Deferred) {
            std::unordered_set<int> seen;
            gatherAsyncDependencies(dependency, seen, dependencies);
        } else if (std::find(dependencies.begin(), dependencies.end(), dependency) == dependencies.end()) {
            dependencies.push_back(dependency);
        }
    }
    for (int dependency : dependencies) {
        evaluate(machine, dependency, stack, index);
        auto &next = instances.at(dependency);
        if (next.state == State::Evaluating)
            item.ancestor = std::min(item.ancestor, next.ancestor);
        else
            dependency = next.cycleRoot;
        auto &required = instances.at(dependency);
        if (!required.failure.is(Tag::Empty))
            throw Signal{required.failure, 1};
        if (required.asyncOrder >= 0) {
            ++item.pendingDependencies;
            required.asyncParents.push_back(id);
        }
    }
    if (record.topLevelAwait || item.pendingDependencies) {
        item.asyncOrder = nextAsyncOrder++;
        if (!item.pendingDependencies)
            startAsync(machine, id);
    } else if (record.code >= 0) {
        machine.execute(record.code, item.environment);
    } else if (item.native && nativeData) {
        const auto data = nativeData->find(id);
        if (data != nativeData->end() && !data->second.initializer.is(Tag::Undefined)) {
            auto &initializer = data->second.initializer;
            struct ReleaseInitializer {
                Value &value;
                ~ReleaseInitializer() { value = {}; }
            } release{initializer};
            machine.call(initializer, {}, {});
        }
    }
    if (item.ancestor != item.index)
        return;
    int member;
    do {
        member = stack.back();
        stack.pop_back();
        auto &done = instances.at(member);
        done.cycleRoot = id;
        done.state = done.asyncOrder < 0 ? State::Evaluated : State::Awaiting;
    } while (id != member);
}
void ModuleGraph::startAsync(Machine &machine, int id) {
    auto &item = instances.at(id);
    const auto &record = program.modules[id];
    auto *context = machine.heap.makeEnvironment(nullptr, -1, 1);
    context->slots[0] = Value::number(id);
    auto fulfilled = machine.promiseFunction(Native::ModuleFulfilled, context, 0);
    auto rejected = machine.promiseFunction(Native::ModuleRejected, context, 1);
    struct TemporaryRoots {
        std::vector<Value> &pins;
        size_t begin = pins.size();
        ~TemporaryRoots() { pins.resize(begin); }
    } roots{machine.pins};
    machine.pins.push_back(fulfilled);
    machine.pins.push_back(rejected);
    auto function = machine.closure(record.code, item.environment);
    auto promise = machine.startResumable(function.object(), item.environment, {});
    machine.observePromise(promise, {fulfilled, rejected, {}});
}
void ModuleGraph::ancestors(int id, std::vector<int> &ready) {
    using State = Instance::State;
    const auto &item = instances.at(id);
    for (int parent : item.asyncParents) {
        auto &candidate = instances.at(parent);
        if (candidate.state != State::Awaiting || !candidate.pendingDependencies ||
            !instances.at(candidate.cycleRoot).failure.is(Tag::Empty))
            continue;
        if (!--candidate.pendingDependencies) {
            ready.push_back(parent);
            if (!program.modules[parent].topLevelAwait)
                ancestors(parent, ready);
        }
    }
}
void ModuleGraph::reject(Machine &machine, int id, Value error) {
    using State = Instance::State;
    auto &item = instances.at(id);
    if (item.state == State::Evaluated)
        return;
    item.state = State::Evaluated;
    item.asyncOrder = -1;
    item.failure = error;
    if (!item.completion.promise.is(Tag::Undefined))
        machine.call(item.completion.reject, {}, {&error, 1});
    for (int parent : item.asyncParents)
        reject(machine, parent, error);
}
void ModuleGraph::completeAsync(Machine &machine, int id, Value result, bool rejected) {
    using State = Instance::State;
    if (rejected) {
        reject(machine, id, result);
        return;
    }
    auto finish = [&](Instance &item) {
        item.state = State::Evaluated;
        item.asyncOrder = -1;
        if (!item.completion.promise.is(Tag::Undefined))
            machine.call(item.completion.resolve, {}, {});
    };
    auto &item = instances.at(id);
    if (item.state == State::Evaluated)
        return;
    finish(item);
    std::vector<int> ready;
    ancestors(id, ready);
    std::sort(ready.begin(), ready.end(), [&](int a, int b) {
        return instances.at(a).asyncOrder < instances.at(b).asyncOrder;
    });
    for (int ancestor : ready) {
        auto &parent = instances.at(ancestor);
        if (parent.state == State::Evaluated)
            continue;
        const auto &record = program.modules[ancestor];
        try {
            if (record.topLevelAwait)
                startAsync(machine, ancestor);
            else {
                machine.execute(record.code, parent.environment);
                finish(parent);
            }
        } catch (const Signal &failure) {
            reject(machine, ancestor, failure.value);
        } catch (const HostInterrupt &) {
            const auto reason = machine.makeError("Error", "module evaluation interrupted");
            for (int pending : ready)
                reject(machine, pending, reason);
            throw;
        }
    }
}
} // namespace rockjs
