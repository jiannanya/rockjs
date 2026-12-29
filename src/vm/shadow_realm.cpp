#include "frontend/lexer.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include "vm/modules.hpp"
#include <cmath>

namespace rockjs {
namespace {
using N = Native;
struct ShadowRealmState {
    RealmRecord *realm;
    int referrer;
};
void tracePayload(Marker &marker, ShadowRealmState &state) { marker.mark(state.realm); }
using ShadowRealmObject = ObjectWith<Flavor::ShadowRealm, ShadowRealmState>;

struct WrappedTarget final : Cell {
    Value callable;
    explicit WrappedTarget(Value callable) : callable(callable) {}
    void trace(Marker &marker) override { marker.mark(callable); }
};
struct ActiveRealm {
    std::vector<Machine *> &realms;
    ActiveRealm(Agent &agent, Machine &realm) : realms(agent.activeRealms) { realms.push_back(&realm); }
    ~ActiveRealm() { realms.pop_back(); }
};
struct Pins {
    std::vector<Value> &values;
    size_t begin = values.size();
    ~Pins() { values.resize(begin); }
    void add(Value value) { values.push_back(value); }
};
} // namespace

void Machine::installShadowRealm(IntrinsicExports &exports) {
    shadowRealmPrototype = make(Flavor::Plain, objectProto);
    linkConstructor(exportFunction(exports, "ShadowRealm", N::ShadowRealmCtor, 0), shadowRealmPrototype);
    deferMethod(shadowRealmPrototype, "evaluate", N::ShadowRealmEvaluate, 1);
    deferMethod(shadowRealmPrototype, "importValue", N::ShadowRealmImport, 2);
    shadowRealmPrototype->define(propertyKey(tagSymbol), text("ShadowRealm"), false, false, true);
}

Value Machine::wrapRealmValue(Value value, Machine &destination) {
    if (!value.is(Tag::Object))
        return value;
    auto *target = value.object();
    if (!target->callable())
        error("TypeError", "a value crossing a ShadowRealm must be primitive or callable");

    Pins roots{pins};
    roots.add(value);
    Value name;
    double length = 0;
    try {
        if (ownDescriptor(target, "length")) {
            auto actual = get(value, "length");
            if (actual.is(Tag::Number))
                length = std::max(0., std::trunc(actual.asNumber()));
        }
        name = get(value, "name");
    } catch (const Signal &) {
        error("TypeError", "cannot read the wrapped function metadata");
    }
    if (!name.is(Tag::String))
        name = text("");
    roots.add(name);
    auto *wrapper = destination.nativeFunction("", N::ShadowRealmWrappedCall, 0);
    payload<NativeObject>(wrapper).closure = heap.make<WrappedTarget>(value);
    wrapper->define("length", Value::constant(length), false, false);
    wrapper->define("name", name, false, false);
    return obj(wrapper);
}

Value Machine::callWrappedRealmFunction(Value target, Value receiver, std::span<const Value> args) {
    auto &destination = constructorRealm(target.object());
    Pins roots{pins};
    std::vector<Value> wrapped;
    wrapped.reserve(args.size());
    for (auto argument : args) {
        auto translated = wrapRealmValue(argument, destination);
        roots.add(translated);
        wrapped.push_back(translated);
    }
    auto translatedReceiver = wrapRealmValue(receiver, destination);
    Value result;
    try {
        result = call(target, translatedReceiver, wrapped);
    } catch (const Signal &) {
        error("TypeError", "wrapped function threw an exception");
    }
    return wrapRealmValue(result, *this);
}

Value Machine::shadowRealmBuiltin(Native method, Value self, std::span<const Value> args, Object *newTarget,
                                  Cell *closure) {
    auto arg = [&](size_t index) { return index < args.size() ? args[index] : Value{}; };
    if (method == N::ShadowRealmCtor) {
        if (!newTarget)
            error("TypeError", "ShadowRealm requires new");
        auto *prototype = prototypeFromConstructor(newTarget, method);
        const int referrer = frames.empty() ? rootSourceOrigin : program.functions[frames.back()->code].origin;
        auto &child = createChildRealm(RealmHost::None);
        child.modules = std::make_unique<ModuleGraph>(program, false, agent.moduleLoader);
        return obj(heap.make<ShadowRealmObject>(prototype,
                                               ShadowRealmState{static_cast<RealmRecord *>(child.realmRecord),
                                                                referrer}));
    }
    if (method == N::ShadowRealmWrappedCall)
        return callWrappedRealmFunction(static_cast<WrappedTarget *>(closure)->callable, self, args);
    if (method == N::ShadowRealmImportReject)
        error("TypeError", "import in a ShadowRealm failed");
    if (method == N::ShadowRealmImportGet) {
        const auto exports = arg(0);
        const auto name = key(static_cast<Env *>(closure)->slots[0]);
        if (!ownDescriptor(exports.object(), name))
            error("TypeError", "missing export in a ShadowRealm");
        return wrapRealmValue(get(exports, name), *this);
    }
    auto *state = self.is(Tag::Object) ? payloadIf<ShadowRealmObject>(self.object()) : nullptr;
    if (!state)
        error("TypeError", "invalid ShadowRealm receiver");
    auto &child = state->realm->machine;
    if (method == N::ShadowRealmEvaluate) {
        const auto source = arg(0);
        if (!source.is(Tag::String))
            error("TypeError", "ShadowRealm evaluation requires a string");
        ActiveRealm active(agent, child);
        const auto ascii = source.stringCell()->asciiView();
        int compiled;
        try {
            compiled = ascii ? child.compileEvaluation(*ascii, child.globalEnv, false, state->referrer)
                             : child.compileEvaluation(utf8(source.string()), child.globalEnv, false, state->referrer);
        } catch (const Signal &failure) {
            if (failure.value.is(Tag::Object) &&
                failure.value.object()->prototype == child.errorPrototype(N::SyntaxError))
                error("SyntaxError", "invalid ShadowRealm source text");
            error("TypeError", "compilation in a ShadowRealm failed");
        }
        Value result;
        try {
            result = child.executeEvaluation(compiled, child.globalEnv);
        } catch (const Signal &) {
            error("TypeError", "evaluation in a ShadowRealm failed");
        }
        return wrapRealmValue(result, *this);
    }

    auto specifier = stringValue(arg(0));
    auto exportName = arg(1);
    if (!exportName.is(Tag::String))
        error("TypeError", "expected a string export name");
    globalInitializers.load(IntrinsicFamily::Promise);
    Pins roots{pins};
    roots.add(specifier);
    roots.add(exportName);
    auto capability = newPromiseCapability(promiseConstructor);
    roots.add(capability.promise);
    roots.add(capability.resolve);
    roots.add(capability.reject);
    auto *scope = heap.makeEnvironment(nullptr, -1, 1);
    scope->slots[0] = exportName;
    auto fulfilled = promiseFunction(N::ShadowRealmImportGet, scope, 1);
    auto rejected = promiseFunction(N::ShadowRealmImportReject, nullptr, 1);
    roots.add(fulfilled);
    roots.add(rejected);
    ActiveRealm active(agent, child);
    auto promise = child.importModule(specifier, {}, state->referrer, ModulePhase::Evaluation);
    observePromise(promise, {fulfilled, rejected, capability});
    return capability.promise;
}
} // namespace rockjs
