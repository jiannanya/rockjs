#include "runtime/collection.hpp"
#include "vm/machine.hpp"
#include <algorithm>

namespace rockjs {
struct FinalizationRegistry final : Object {
    struct Registration {
        Value target, held, token;
    };
    struct ClearedRegistration {
        Value held, token;
    };
    Value callback;
    std::vector<Registration> registrations;
    std::vector<ClearedRegistration> cleared;
    bool scheduled = false;

    FinalizationRegistry(Object *prototype, Value callback)
        : Object(Flavor::FinalizationRegistry, prototype), callback(callback) {}

    void trace(Marker &marker) override {
        Object::trace(marker);
        marker.mark(callback);
        for (const auto &cell : registrations)
            marker.mark(cell.held);
        for (const auto &cell : cleared)
            marker.mark(cell.held);
        if (!registrations.empty() || !cleared.empty())
            marker.weakRegistry(this);
    }
};

void Machine::installFinalization(IntrinsicExports &exports) {
    finalizationProto = make(Flavor::Plain, objectProto);
    deferMethod(finalizationProto, "register", Native::FinalizationRegister, 2);
    deferMethod(finalizationProto, "unregister", Native::FinalizationUnregister, 1);
    linkConstructor(exportFunction(exports, "FinalizationRegistry", Native::FinalizationCtor, 1), finalizationProto);
    finalizationProto->define(propertyKey(tagSymbol), text("FinalizationRegistry"), false, false);
}

Value Machine::finalizationBuiltin(Native native, Value receiver, std::span<const Value> args,
                                   Object *newTarget) {
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    const auto first = arg(0);
    if (native == Native::FinalizationCtor) {
        if (!newTarget || !first.is(Tag::Object) || !first.object()->callable())
            error("TypeError", "FinalizationRegistry requires new and a callable callback");
        auto *prototype = prototypeFromConstructor(newTarget, Native::FinalizationCtor);
        return obj(heap.make<FinalizationRegistry>(prototype, first));
    }
    if (!receiver.is(Tag::Object) || receiver.object()->flavor != Flavor::FinalizationRegistry)
        error("TypeError", "expected a FinalizationRegistry receiver");
    auto &registry = *static_cast<FinalizationRegistry *>(receiver.object());
    if (!Collection::weakKey(first))
        error("TypeError", "expected a weakly holdable finalization target or token");
    if (native == Native::FinalizationUnregister) {
        auto matches = [&](const auto &cell) { return sameValue(cell.token, first); };
        auto live = std::erase_if(registry.registrations, matches);
        auto cleared = std::erase_if(registry.cleared, matches);
        return Value::boolean(live != 0 || cleared != 0);
    }
    auto held = arg(1), token = arg(2);
    if (sameValue(first, held))
        error("TypeError", "target and held value must differ");
    if (!token.is(Tag::Undefined) && !Collection::weakKey(token))
        error("TypeError", "expected a weakly holdable finalization token");
    auto &cells = registry.registrations;
    const auto capacity = cells.capacity();
    cells.push_back({first, held, token});
    if (cells.capacity() != capacity)
        heap.chargeStorage((cells.capacity() - capacity) * sizeof(FinalizationRegistry::Registration));
    return {};
}

void Machine::queueFinalizations(std::span<FinalizationRegistry *const> registries) {
    auto clearToken = [](Value &token) {
        if (!token.is(Tag::Undefined) && !token.cell()->marked)
            token = {};
    };
    for (auto *registry : registries) {
        auto &live = registry->registrations;
        auto &cleared = registry->cleared;
        for (auto &cell : cleared)
            clearToken(cell.token);
        size_t retained = 0;
        for (auto cell : live) {
            clearToken(cell.token);
            if (cell.target.cell()->marked)
                live[retained++] = cell;
            else
                cleared.push_back({cell.held, cell.token});
        }
        live.resize(retained);
        if (!cleared.empty() && !registry->scheduled) {
            enqueueJob({PromiseJob::Kind::Finalize, obj(registry), {}, {}});
            registry->scheduled = true;
        }
    }
}

void Machine::cleanupFinalization(Object *object) {
    auto &registry = *static_cast<FinalizationRegistry *>(object);
    registry.scheduled = false;
    while (!registry.cleared.empty()) {
        auto held = registry.cleared.back().held;
        pins.push_back(held);
        registry.cleared.pop_back();
        call(registry.callback, {}, {&held, 1});
        pins.pop_back();
    }
}
} // namespace rockjs
