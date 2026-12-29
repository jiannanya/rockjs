#include "vm/agent.hpp"
#include "vm/modules.hpp"
#include "vm/machine.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/atomic_wait.hpp"
#include "runtime/host_timers.hpp"
#include "runtime/host_io.hpp"
#include "runtime/host_signals.hpp"
#include "runtime/host_workers.hpp"
#include "vm/test_agents.hpp"
#include <stdexcept>

namespace rockjs {

Agent::Agent() : moduleEntry(ModuleEntry::Main) { emptyShape.budget = &shapeBudget; }
Agent::~Agent() {
    hostWorkers.reset();
    for (const auto &waiter : atomicWaiters)
        AtomicWaitQueue::shared().cancel(waiter.ticket);
}
void Agent::setStackLimit(std::size_t bytes) {
    stackBudget.setLimit(bytes);
    auto *limit = bytes ? &stackBudget : nullptr;
    if (root)
        root->stackBudget = limit;
    for (auto &realm : realms)
        realm->stackBudget = limit;
}
uint32_t Agent::allocateRealmIdentity() {
    if (!nextRealmIdentity)
        throw std::length_error("realm identity limit exceeded");
    return nextRealmIdentity++;
}
void Agent::addHostValue(HostValueRoot &value) noexcept {
    value.next = hostValues;
    if (hostValues)
        hostValues->previous = &value;
    hostValues = &value;
}
void Agent::removeHostValue(HostValueRoot &value) noexcept {
    if (value.previous)
        value.previous->next = value.next;
    else
        hostValues = value.next;
    if (value.next)
        value.next->previous = value.previous;
}

void RealmRecord::trace(Marker &marker) {
    machine.traceRoots(marker);
    if (hostObjectPrototypes)
        for (const auto &[id, prototype] : *hostObjectPrototypes)
            marker.mark(prototype);
}
RealmCell::FunctionMetadata RealmRecord::functionMetadata(int index) const {
    const auto &code = machine.program.functions[index];
    return {machine.program.functionName(code), code.params};
}

Machine &Machine::createChildRealm(RealmHost host) {
    if (agent.emptyScript < 0)
        agent.emptyScript = appendScript(program, "", "<realm>", false);
    auto child = std::make_unique<Machine>(agent, program, output, std::span<const std::string>{},
                                           host != RealmHost::None && standardLibrary, host == RealmHost::Test262);
    child->installHostGlobals();
    child->instantiateScript(agent.emptyScript);
    child->trackRejections = trackRejections;
    child->stats = stats;
    agent.realms.push_back(std::move(child));
    agent.hasMultipleRealms = true;
    return *agent.realms.back();
}
Value Machine::createRealm() {
    return createChildRealm(RealmHost::Test262).global->findProperty("$262")->data();
}

Machine *Machine::functionRealm(Object *fn) const {
    Cell *record = nullptr;
    if (auto *data = payloadIf<FunctionObject>(fn))
        record = data->realm;
    else if (auto *data = payloadIf<NativeObject>(fn))
        record = data->realm;
    return record ? &static_cast<RealmRecord *>(record)->machine : nullptr;
}

Value Machine::callInRealm(Machine &target, Value fn, Value self, std::span<const Value> args,
                           bool construct, Object *newTarget) {
    if (agent.activeRealms.size() >= stackProbeDepth)
        checkDeepStack(agent.activeRealms.size());
    agent.activeRealms.push_back(&target);
    struct ActiveCall {
        std::vector<Machine *> &active;
        std::vector<Value> &pins;
        size_t originalSize;
        ~ActiveCall() {
            pins.resize(originalSize);
            active.pop_back();
        }
    } active{agent.activeRealms, target.pins, target.pins.size()};
    const std::vector<Value> arguments(args.begin(), args.end());
    target.pins.push_back(fn);
    target.pins.push_back(self);
    if (newTarget)
        target.pins.push_back(obj(newTarget));
    target.pins.insert(target.pins.end(), arguments.begin(), arguments.end());
    return construct ? target.callOne(fn, self, arguments, true, newTarget, this)
                     : target.call(fn, self, arguments);
}

} // namespace rockjs
