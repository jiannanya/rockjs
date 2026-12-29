#include "runtime/object_payload.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include <cmath>

namespace rockjs {
using N = Native;

Value Machine::flattenableIterator(Value input, bool strings) {
    if (!input.is(Tag::Object) && !(strings && input.is(Tag::String)))
        error("TypeError", "expected iterable object");
    auto method = get(input, iteratorKeyName);
    auto source = method.nullish() ? input : call(method, input, {});
    if (!source.is(Tag::Object))
        error("TypeError", "iterator must be an object");
    return source;
}

// Empty represents exhaustion. JS iterators can legitimately yield undefined.
Value Machine::stepDirect(Value source, Value next, bool readValue) {
    auto result = call(next, source, {});
    if (!result.is(Tag::Object))
        error("TypeError", "iterator result must be an object");
    if (truth(get(result, "done")))
        return Value::empty();
    return readValue ? get(result, "value") : Value{};
}

void Machine::closeDirect(Value source, bool suppress) {
    try {
        auto method = get(source, "return");
        if (!method.nullish() && !call(method, source, {}).is(Tag::Object))
            error("TypeError", "iterator return must produce an object");
    } catch (Signal &) {
        if (!suppress)
            throw;
    }
}

Value Machine::nextOrClose(Value source) {
    try {
        return get(source, "next");
    } catch (Signal &) {
        closeDirect(source, true);
        throw;
    }
}

// QuickJS steps an explicit return like a next operation, even if the
// underlying iterator has no return method. A take at its limit uses
// IteratorClose instead. Concat forwards the underlying result unchanged.
Value Machine::returnHelperCompat(HelperState &h) {
    if (h.kind == HelperKind::Concat) {
        auto source = h.inner.source;
        if (source.nullish())
            return {};
        auto method = get(source, "return");
        h.done = true;
        return call(method, source, {});
    }
    h.done = true;
    if (h.kind == HelperKind::Take && h.remaining == 0) {
        closeDirect(h.outer.source);
        return iteratorResult({}, true);
    }
    if (!h.inner.source.nullish()) {
        auto source = h.inner.source;
        try {
            auto method = get(source, "return");
            if (!method.nullish()) {
                auto value = stepDirect(source, method);
                if (!value.is(Tag::Empty))
                    return iteratorResult(value, false);
            }
        } catch (Signal &) {
            closeDirect(source, true);
            closeDirect(h.outer.source, true);
            throw;
        }
        closeDirect(source, true);
    }
    Value method;
    try {
        method = get(h.outer.source, "return");
    } catch (Signal &) {
        closeDirect(h.outer.source, true);
        throw;
    }
    auto value = stepDirect(h.outer.source, method);
    if (value.is(Tag::Empty) || (h.kind == HelperKind::Drop && h.remaining > 0))
        return iteratorResult({}, true);
    return iteratorResult(value, false);
}

Value Machine::resumeHelper(Object *o, bool closing) {
    auto &h = payload<HelperObject>(o);
    if (h.running)
        error("TypeError", "iterator helper is running");
    const bool compat = agent.quickJSCompatibility;
    if (h.done) {
        if (compat && closing && h.kind == HelperKind::Concat)
            return {};
        return iteratorResult({}, true);
    }
    h.running = true;
    auto finish = [&] {
        h.done = true;
        h.running = false;
        h.outer = h.inner = {};
        h.callback = {};
        std::vector<std::pair<Value, Value>>{}.swap(h.inputs);
    };
    try {
        if (compat && closing) {
            auto result = returnHelperCompat(h);
            finish();
            return result;
        }
        Value item = Value::empty();
        while (!closing) {
            if (h.kind == HelperKind::Concat) {
                if (h.inner.source.nullish()) {
                    if (h.cursor == h.inputs.size())
                        break;
                    auto [input, method] = h.inputs[h.cursor];
                    auto source = call(method, input, {});
                    if (!source.is(Tag::Object))
                        error("TypeError", "iterator must be an object");
                    h.inner = {source, Value::empty()};
                    ++h.cursor;
                }
                // If a getter threw in compatibility mode, retry only the
                // getter. The factory already supplied an active source.
                if (h.inner.next.is(Tag::Empty))
                    h.inner.next = get(h.inner.source, "next");
                item = stepDirect(h.inner.source, h.inner.next);
                if (!item.is(Tag::Empty))
                    break;
                h.inner = {};
                continue;
            }
            if (!h.inner.source.nullish()) {
                try {
                    auto method = compat ? get(h.inner.source, "next") : h.inner.next;
                    item = stepDirect(h.inner.source, method);
                } catch (Signal &) {
                    if (compat) {
                        closeDirect(h.inner.source, true);
                        h.inner = {};
                    }
                    closeDirect(h.outer.source, true);
                    throw;
                }
                if (!item.is(Tag::Empty))
                    break;
                if (compat)
                    closeDirect(h.inner.source, true);
                h.inner = {};
            }
            if (h.kind == HelperKind::Take && h.remaining == 0) {
                closing = true;
                h.done = true;
                break;
            }
            bool skip = h.kind == HelperKind::Drop && h.remaining > 0;
            if (skip || h.kind == HelperKind::Take)
                --h.remaining;
            item = stepDirect(h.outer.source, h.outer.next, compat || !skip);
            if (item.is(Tag::Empty))
                break;
            if (skip)
                continue;
            if (h.kind == HelperKind::Take || h.kind == HelperKind::Drop)
                break;
            try {
                Value args[] = {item, Value::constant(h.index++)};
                auto mapped = call(h.callback, {}, args);
                if (h.kind == HelperKind::Map) {
                    item = mapped;
                    break;
                }
                if (h.kind == HelperKind::Filter) {
                    if (truth(mapped))
                        break;
                } else {
                    auto inner = flattenableIterator(mapped, false);
                    h.inner = {inner, compat ? Value{} : get(inner, "next")};
                }
            } catch (Signal &) {
                closeDirect(h.outer.source, true);
                throw;
            }
        }
        if (closing) {
            try {
                if (!h.inner.source.nullish())
                    closeDirect(h.inner.source);
            } catch (Signal &) {
                if (!h.outer.source.nullish())
                    closeDirect(h.outer.source, true);
                throw;
            }
            if (!h.outer.source.nullish())
                closeDirect(h.outer.source);
        }
        if (closing || item.is(Tag::Empty)) {
            finish();
            return iteratorResult({}, true);
        }
        h.running = false;
        return iteratorResult(item, false);
    } catch (Signal &) {
        if (compat && !h.done)
            h.running = false;
        else
            finish();
        throw;
    }
}

Value Machine::iteratorBuiltin(N n, Value self, std::span<const Value> args, Object *newTarget) {
    if (n == N::IteratorCtor) {
        if (!newTarget || newTarget == iteratorCtor)
            error("TypeError", "Iterator requires a derived constructor");
        return obj(plain(prototypeFromConstructor(newTarget, N::IteratorCtor)));
    }
    if (newTarget)
        error("TypeError", "iterator method is not a constructor");
    Value first = args.empty() ? Value{} : args.front();
    if (n == N::IteratorFrom) {
        auto it = flattenableIterator(first, true);
        auto next = get(it, "next");
        if (inheritsFrom(it.object(), iteratorBase))
            return it;
        return obj(heap.make<WrapperObject>(iteratorWrapperProto, DirectIterator{it, next}));
    }
    if (n == N::IteratorConcat) {
        auto *o = heap.make<HelperObject>(iteratorHelperProto, HelperState{HelperKind::Concat});
        auto &inputs = o->data.inputs;
        inputs.reserve(args.size());
        for (Value input : args) {
            if (!input.is(Tag::Object))
                error("TypeError", "concat expects iterable objects");
            auto method = get(input, iteratorKeyName);
            if (!method.is(Tag::Object) || !method.object()->callable())
                error("TypeError", "missing iterator method");
            inputs.emplace_back(input, method);
        }
        return obj(o);
    }
    if (n == N::IteratorZip || n == N::IteratorZipKeyed)
        return makeIteratorZip(first, args.size() > 1 ? args[1] : Value{}, n == N::IteratorZipKeyed);
    if (n == N::IteratorCtorGet)
        return obj(iteratorCtor);
    if (n == N::IteratorTagGet)
        return text("Iterator");
    if (n == N::IteratorDispose) {
        auto method = get(self, "return");
        if (!method.nullish())
            call(method, self, {});
        return {};
    }
    if (!self.is(Tag::Object))
        error("TypeError", "expected iterator object");
    if (n == N::IteratorCtorSet && agent.quickJSCompatibility) {
        if (!first.is(Tag::Object))
            error("TypeError", "not an object");
        const auto yes = Value::boolean(true);
        applyDescriptor(self.object(), "constructor",
                        {Value::boolean(false), yes, first, yes, Value::empty(), Value::empty()}, false);
        return {};
    }
    if (n == N::IteratorCtorSet || n == N::IteratorTagSet) {
        if (self.object() == iteratorBase)
            error("TypeError", "cannot overwrite intrinsic iterator property");
        auto key = n == N::IteratorCtorSet ? "constructor" : propertyKey(tagSymbol);
        if (ownDescriptor(self.object(), key))
            set(self, key, first);
        else {
            auto yes = Value::boolean(true);
            applyDescriptor(self.object(), key, {yes, yes, first, yes, Value::empty(), Value::empty()});
        }
        return {};
    }
    if (n == N::IteratorWrapperNext || n == N::IteratorWrapperReturn) {
        auto *it = payloadIf<WrapperObject>(self.object());
        if (!it)
            error("TypeError", "expected wrapped iterator");
        if (n == N::IteratorWrapperNext && agent.quickJSCompatibility) {
            auto value = stepDirect(it->source, it->next);
            return value.is(Tag::Empty) ? iteratorResult({}, true) : iteratorResult(value, false);
        }
        if (n == N::IteratorWrapperNext)
            return call(it->next, it->source, {});
        auto close = get(it->source, "return");
        if (close.nullish())
            return iteratorResult({}, true);
        auto result = call(close, it->source, {});
        if (agent.quickJSCompatibility && !result.is(Tag::Object))
            error("TypeError", "iterator return must produce an object");
        return result;
    }
    if (n == N::IteratorHelperNext || n == N::IteratorHelperReturn) {
        if (self.object()->flavor == Flavor::ZipHelper)
            return resumeIteratorZip(self.object(), n == N::IteratorHelperReturn);
        if (self.object()->flavor != Flavor::IteratorHelper)
            error("TypeError", "expected iterator helper");
        return resumeHelper(self.object(), n == N::IteratorHelperReturn);
    }

    double limit = 0;
    try {
        if (n == N::IteratorDrop || n == N::IteratorTake) {
            limit = std::trunc(number(first));
            if (std::isnan(limit) || limit < 0)
                error("RangeError", "invalid iterator limit");
        } else if (n != N::IteratorToArray && !(first.is(Tag::Object) && first.object()->callable()))
            error("TypeError", "expected iterator callback");
    } catch (Signal &) {
        closeDirect(self, true);
        throw;
    }
    const bool lazy = n >= N::IteratorMap && n <= N::IteratorTake;
    auto next = agent.quickJSCompatibility && (lazy || n == N::IteratorReduce)
                    ? nextOrClose(self)
                    : get(self, "next");
    if (lazy) {
        HelperKind kind = n == N::IteratorMap       ? HelperKind::Map
                          : n == N::IteratorFilter  ? HelperKind::Filter
                          : n == N::IteratorFlatMap ? HelperKind::FlatMap
                          : n == N::IteratorDrop    ? HelperKind::Drop
                                                    : HelperKind::Take;
        auto *o = heap.make<HelperObject>(iteratorHelperProto,
                                          HelperState{kind, {self, next}, {}, first, limit});
        return obj(o);
    }
    Value accumulator = n == N::IteratorToArray ? array() : args.size() > 1 ? args[1] : Value::empty();
    double index = 0;
    for (;;) {
        auto item = stepDirect(self, next);
        if (item.is(Tag::Empty))
            break;
        bool stop = false;
        try {
            if (n == N::IteratorToArray)
                element(accumulator.object(), accumulator.object()->length, item);
            else if (n == N::IteratorReduce) {
                if (accumulator.is(Tag::Empty))
                    accumulator = item;
                else {
                    Value values[] = {accumulator, item, Value::constant(index)};
                    accumulator = call(first, {}, values);
                }
            } else {
                Value values[] = {item, Value::constant(index)};
                bool selected = truth(call(first, {}, values));
                stop = n == N::IteratorEvery ? !selected : n != N::IteratorForEach && selected;
            }
        } catch (Signal &) {
            closeDirect(self, true);
            throw;
        }
        if (stop) {
            closeDirect(self);
            return n == N::IteratorFind ? item : Value::boolean(n == N::IteratorSome);
        }
        ++index;
    }
    if (n == N::IteratorReduce && accumulator.is(Tag::Empty))
        error("TypeError", "reduce of empty iterator without an initial value");
    if (n == N::IteratorReduce || n == N::IteratorToArray)
        return accumulator;
    if (n == N::IteratorSome || n == N::IteratorEvery)
        return Value::boolean(n == N::IteratorEvery);
    return {};
}
} // namespace rockjs
