#pragma once
#include "runtime/value.hpp"

namespace rockjs {
enum class ModuleType;
struct PromiseCapability {
    Value promise, resolve, reject;
};
struct PromiseReaction {
    Value fulfilled, rejected;
    PromiseCapability child;
    void trace(Marker &) const;
};
class PromiseRejectionObserver {
  protected:
    ~PromiseRejectionObserver() = default;

  public:
    virtual void observeRejection(Value promise, Value reason, bool handled) noexcept = 0;
};
struct PromiseObject final : Object {
    enum class State { Pending, Fulfilled, Rejected };
    State state = State::Pending;
    bool handled = false;
    uint64_t rejectionId = 0;
    Value result;
    std::vector<PromiseReaction> reactions;
    explicit PromiseObject(Object *proto) : Object(Flavor::Promise, proto) {}
    void trace(Marker &) override;
};
struct PromiseJob {
    enum class Kind {
        Adopt, Fulfill, Reject, Resolve, Finalize, ModuleLoad, DeferredModuleLoad, SourceModuleLoad, HostCall
    };
    Kind kind;
    ModuleType moduleType;
    Value value, handler;
    PromiseCapability target;
    Cell *realm = nullptr;
    PromiseJob(Kind kind, Value value, Value handler, PromiseCapability target, ModuleType type = {})
        : kind(kind), moduleType(type), value(value), handler(handler), target(target) {}
    void trace(Marker &) const;
};
} // namespace rockjs
