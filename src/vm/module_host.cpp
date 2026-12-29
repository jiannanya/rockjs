#include "vm/modules.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"

namespace rockjs {
void Machine::installHostGlobals() {
    if (!standardLibrary || installedHostGlobals)
        return;
    if (!modules)
        modules = std::make_unique<ModuleGraph>(program, true, agent.moduleLoader);
    const int stdModule = modules->loadHostModule(HostModule::Std);
    const int osModule = modules->loadHostModule(HostModule::Os);
    modules->link(*this, stdModule);
    modules->link(*this, osModule);
    global->define("std", modules->nameSpace(*this, stdModule), true);
    global->define("os", modules->nameSpace(*this, osModule), true);
    installedHostGlobals = true;
}

Value Machine::importModule(Value specifier, Value options, int referrer, ModulePhase phase) {
    if (promiseConstructor.is(Tag::Undefined))
        globalInitializers.load(IntrinsicFamily::Promise);
    auto capability = newPromiseCapability(promiseConstructor);
    struct Roots {
        std::vector<Value> &pins;
        size_t count = pins.size();
        ~Roots() { pins.resize(count); }
    } roots{pins};
    pins.push_back(capability.promise);
    pins.push_back(capability.resolve);
    pins.push_back(capability.reject);
    try {
        auto requested = stringValue(specifier);
        pins.push_back(requested);
        auto type = ModuleType::JavaScript;
        if (!options.is(Tag::Undefined)) {
            if (!options.is(Tag::Object))
                error("TypeError", "invalid import options");
            auto attributes = get(options, "with");
            if (!attributes.is(Tag::Undefined)) {
                if (!attributes.is(Tag::Object))
                    error("TypeError", "invalid import attributes");
                pins.push_back(attributes);
                const auto policy = moduleAttributes(program, agent.moduleLoader);
                bool unknown = false;
                auto names = keys(attributes.object(), false);
                for (const auto &name : names) {
                    if (!enumerableOwn(attributes.object(), name))
                        continue;
                    auto value = get(attributes, name);
                    if (!value.is(Tag::String))
                        error("TypeError", "an import attribute must be a string");
                    if (name != "type" && policy == ModuleAttributes::QuickJSTest262)
                        continue;
                    auto candidate = name == "type" ? dataModuleType(key(value), policy) : std::nullopt;
                    if (candidate)
                        type = *candidate;
                    else
                        unknown = true;
                }
                if (unknown)
                    error("TypeError", "unsupported import attribute");
            }
        }
        if (referrer == indirectEvalOrigin)
            error("TypeError", "no function filename for import()");
        using Kind = PromiseJob::Kind;
        const auto mode = phase == ModulePhase::Source ? Kind::SourceModuleLoad
                         : phase == ModulePhase::Deferred ? Kind::DeferredModuleLoad
                                                         : Kind::ModuleLoad;
        enqueueJob({mode, requested, Value::number(referrer), capability, type});
    } catch (const Signal &failure) {
        call(capability.reject, {}, {&failure.value, 1});
    }
    return capability.promise;
}
void Machine::completeDeferredImport(int id, Value resolve) {
    auto space = modules->nameSpace(*this, id, ModulePhase::Deferred);
    call(resolve, {}, {&space, 1});
}
Value Machine::importModuleFromHost(std::string_view referrer, std::string_view specifier) {
    if (promiseConstructor.is(Tag::Undefined))
        globalInitializers.load(IntrinsicFamily::Promise);
    const auto capability = newPromiseCapability(promiseConstructor);
    struct Roots {
        std::vector<Value> &pins;
        size_t count = pins.size();
        ~Roots() { pins.resize(count); }
    } roots{pins};
    pins.insert(pins.end(), {capability.promise, capability.resolve, capability.reject});
    finishImport(capability, referrer, std::string(specifier), ModuleType::JavaScript, ModulePhase::Evaluation);
    return capability.promise;
}
void Machine::finishImport(const PromiseJob &job) {
    using Kind = PromiseJob::Kind;
    const auto phase = job.kind == Kind::SourceModuleLoad ? ModulePhase::Source
                     : job.kind == Kind::DeferredModuleLoad ? ModulePhase::Deferred
                                                            : ModulePhase::Evaluation;
    finishImport(job.target, program.sourceFile(int(job.handler.asNumber())), key(job.value), job.moduleType, phase);
}
void Machine::finishImport(PromiseCapability target, std::string_view referrer, const std::string &specifier,
                           ModuleType type, ModulePhase phase) {
    auto load = [&] {
        try {
            if (!modules)
                modules = std::make_unique<ModuleGraph>(program, agent.allowHostModules, agent.moduleLoader);
            return modules->loadRelative(*this, referrer, specifier, type,
                                         phase == ModulePhase::Source ? phase : ModulePhase::Evaluation);
        } catch (const ModuleLoadError &failure) {
            error(failure.name(), failure.what());
        } catch (const std::filesystem::filesystem_error &failure) {
            error("ReferenceError", failure.what());
        }
    };
    try {
        int id = load();
        synchronizeProgramCaches();
        modules->link(*this, id);
        if (phase == ModulePhase::Deferred) {
            const auto dependencies = modules->asyncDependencies(id);
            if (dependencies.empty()) {
                completeDeferredImport(id, target.resolve);
                return;
            }
            auto *scope = heap.makeEnvironment(nullptr, -1, 3);
            scope->setSlots({Value::number(id), Value::number(dependencies.size()), target.resolve});
            auto fulfilled = promiseFunction(Native::ModuleDeferredDependency, scope, 0);
            const size_t before = pins.size();
            pins.push_back(fulfilled);
            struct ImportRoots {
                std::vector<Value> &pins;
                size_t before;
                ~ImportRoots() { pins.resize(before); }
            } roots{pins, before};
            for (int dependency : dependencies)
                observePromise(modules->evaluate(*this, dependency), {fulfilled, target.reject, {}});
            return;
        }
        auto evaluated = modules->evaluate(*this, id);
        if (program.quickJSCompatibility) {
            // QuickJS forwards an already rejected module completion in a
            // job, leaving that completion visible to the rejection tracker.
            // A pending evaluation instead installs a normal observer.
            const auto &completion = *static_cast<PromiseObject *>(evaluated.object());
            if (completion.state == PromiseObject::State::Rejected) {
                queueReaction(completion, {{}, {}, target});
                return;
            }
        }
        auto *scope = heap.makeEnvironment(nullptr, -1, 1);
        scope->slots[0] = Value::number(id);
        observePromise(evaluated, {promiseFunction(Native::ModuleImported, scope, 0), {}, target});
    } catch (const Signal &failure) {
        call(target.reject, {}, {&failure.value, 1});
    }
}
} // namespace rockjs
