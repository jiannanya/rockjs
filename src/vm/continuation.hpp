#pragma once
#include "runtime/promise.hpp"
#include "vm/frame.hpp"
#include <deque>
namespace rockjs {
enum class ResumeKind { Next, Return, Throw };
enum class Pause { Initial, Running, Start, Yield, Await, Delegating, Done };
enum class AwaitAction { Resume, Return };
struct DelegateStep {
    enum class Kind { Suspend, Complete, Return };
    Kind kind;
    Value value;
};
struct GeneratorRequest {
    ResumeKind kind;
    Value value;
    PromiseCapability capability;
};
struct Continuation final : Object {
    Frame saved{};
    struct Range {
        double cursor, stop;
        int direction;
        bool more() const {
            return direction > 0 ? cursor < stop : cursor > stop;
        }
    };
    std::optional<Range> range;
    int pc = 0;
    Pause pause = Pause::Initial;
    ResumeKind resumeKind = ResumeKind::Next;
    Value input;
    Object *delegate = nullptr;
    bool async, generator, busy = false, wrapScriptResult = false;
    enum class DelegateWait { None, Result, MissingThrowClose, ReturnValue };
    DelegateWait delegateWait = DelegateWait::None;
    ResumeKind delegatedKind = ResumeKind::Next;
    std::deque<GeneratorRequest> requests;
    Continuation(Object *proto, bool async, bool generator)
        : Object(Flavor::Continuation, proto), async(async), generator(generator) {}
    void trace(Marker &) override;
    void suspend(Frame &, int, Pause);
    void restore(Frame &);
    void finish();
};
} // namespace rockjs
