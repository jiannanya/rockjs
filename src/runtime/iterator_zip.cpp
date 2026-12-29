#include "vm/machine.hpp"
#include <array>
#include <ranges>
#include <utility>

namespace rockjs {
namespace {
enum class ZipMode : uint8_t { Shortest, Longest, Strict };
enum class ZipStatus : uint8_t { Initial, Ready, Running, Complete };

struct ZipState {
    ZipMode mode;
    bool keyed;
    ZipStatus status = ZipStatus::Initial;
    size_t remaining = 0;
    std::vector<DirectIterator> inputs;
    std::vector<std::string> keys;
    std::vector<Value> padding;

    void finish() {
        status = ZipStatus::Complete;
        remaining = 0;
        std::vector<DirectIterator>{}.swap(inputs);
        std::vector<std::string>{}.swap(keys);
        std::vector<Value>{}.swap(padding);
    }
};
void tracePayload(Marker &marker, ZipState &zip) {
    for (auto &input : zip.inputs)
        tracePayload(marker, input);
    for (const auto &key : zip.keys)
        marker.markKey(key);
    marker.markValues(zip.padding);
}
using ZipHelper = ObjectWith<Flavor::ZipHelper, ZipState>;
} // namespace

void Machine::closeZipInputs(std::span<DirectIterator> inputs, bool suppress) {
    std::optional<Signal> failure;
    for (auto &input : std::ranges::reverse_view(inputs)) {
        auto source = std::exchange(input, {}).source;
        if (source.is(Tag::Undefined))
            continue;
        try {
            closeDirect(source, suppress || failure.has_value());
        } catch (Signal &signal) {
            failure = signal;
        }
    }
    if (failure)
        throw *failure;
}

Value Machine::makeIteratorZip(Value input, Value options, bool keyed) {
    if (!input.is(Tag::Object))
        error("TypeError", "zip expects an object");
    if (!options.is(Tag::Undefined) && !options.is(Tag::Object))
        error("TypeError", "zip options must be an object");
    const auto choice = options.is(Tag::Object) ? get(options, "mode") : Value{};
    auto mode = ZipMode::Shortest;
    if (!choice.is(Tag::Undefined)) {
        if (!choice.is(Tag::String))
            error("TypeError", "invalid zip mode");
        auto *name = choice.stringCell();
        if (name->equals("longest"))
            mode = ZipMode::Longest;
        else if (name->equals("strict"))
            mode = ZipMode::Strict;
        else if (!name->equals("shortest"))
            error("TypeError", "invalid zip mode");
    }
    const auto pads = mode == ZipMode::Longest ? get(options, "padding") : Value{};
    if (!pads.is(Tag::Undefined) && !pads.is(Tag::Object))
        error("TypeError", "zip padding must be an object");

    auto iterable = [&](Value value) {
        const auto source = call(get(value, iteratorKeyName), value, {});
        if (!source.is(Tag::Object))
            error("TypeError", "iterator must be an object");
        return DirectIterator{source, get(source, "next")};
    };
    auto addSource = [&](ZipState &state, Value value) {
        const auto source = flattenableIterator(value, false);
        state.inputs.push_back({source, get(source, "next")});
    };

    ZipState state{mode, keyed};
    Value closeAfterInputs;
    try {
        if (keyed) {
            for (auto &key : keys(input.object(), false, true)) {
                auto descriptor = ownDescriptor(input.object(), key);
                if (!descriptor || !descriptor->enumerable)
                    continue;
                const auto value = get(input, key);
                if (value.is(Tag::Undefined))
                    continue;
                addSource(state, value);
                state.keys.push_back(std::move(key));
            }
        } else {
            const auto outer = iterable(input);
            for (;;) {
                const auto value = stepDirect(outer.source, outer.next);
                if (value.is(Tag::Empty))
                    break;
                closeAfterInputs = outer.source;
                addSource(state, value);
                closeAfterInputs = {};
            }
        }
        if (pads.is(Tag::Object)) {
            state.padding.reserve(state.inputs.size());
            if (keyed) {
                for (const auto &key : state.keys)
                    state.padding.push_back(get(pads, key));
            } else {
                const auto pad = iterable(pads);
                bool active = true;
                for (size_t index = 0; index < state.inputs.size(); ++index) {
                    const auto value = active ? stepDirect(pad.source, pad.next) : Value::empty();
                    active = !value.is(Tag::Empty);
                    state.padding.push_back(active ? value : Value{});
                }
                if (active)
                    closeDirect(pad.source);
            }
        }
    } catch (Signal &) {
        closeZipInputs(state.inputs, true);
        if (closeAfterInputs.is(Tag::Object))
            closeDirect(closeAfterInputs, true);
        throw;
    }
    state.remaining = state.inputs.size();
    return obj(heap.make<ZipHelper>(iteratorHelperProto, std::move(state)));
}

Value Machine::resumeIteratorZip(Object *object, bool closing) {
    auto &state = payload<ZipHelper>(object);
    if (state.status == ZipStatus::Running)
        error("TypeError", "iterator helper is running");
    if (state.status == ZipStatus::Complete)
        return iteratorResult({}, true);
    // A helper closed before its first next() is already complete when its
    // input return methods run. Later closes resume a running generator.
    state.status = closing && state.status == ZipStatus::Initial ? ZipStatus::Complete : ZipStatus::Running;

    auto finish = [&] {
        closeZipInputs(state.inputs, false);
        state.finish();
        return iteratorResult({}, true);
    };
    auto disconnect = [&](DirectIterator &input) {
        input = {};
        --state.remaining;
    };
    auto step = [&](DirectIterator &input, bool readValue = true) {
        Value item;
        try {
            item = stepDirect(input.source, input.next, readValue);
        } catch (Signal &) {
            disconnect(input);
            throw;
        }
        if (item.is(Tag::Empty))
            disconnect(input);
        return item;
    };
    auto unequal = [&]() { error("TypeError", "zipped iterators have different lengths"); };

    try {
        if (closing || !state.remaining)
            return finish();
        std::array<Value, 8> inlineRow;
        std::vector<Value> largerRow;
        const auto width = state.inputs.size();
        std::span<Value> row;
        if (width <= inlineRow.size()) {
            row = std::span(inlineRow).first(width);
        } else {
            largerRow.resize(width);
            row = largerRow;
        }
        for (size_t index = 0; index < state.inputs.size(); ++index) {
            auto &input = state.inputs[index];
            if (input.source.is(Tag::Object)) {
                const auto value = step(input);
                if (!value.is(Tag::Empty)) {
                    row[index] = value;
                    continue;
                }
                if (state.mode == ZipMode::Shortest)
                    return finish();
                if (state.mode == ZipMode::Strict) {
                    if (index != 0)
                        unequal();
                    for (auto &remaining : std::span(state.inputs).subspan(1))
                        if (!step(remaining, false).is(Tag::Empty))
                            unequal();
                    return finish();
                }
                if (!state.remaining)
                    return finish();
            }
            if (!state.padding.empty())
                row[index] = state.padding[index];
        }
        Value value;
        if (state.keyed) {
            auto *record = plain(nullptr);
            for (size_t index = 0; index < row.size(); ++index)
                record->define(state.keys[index], row[index]);
            value = obj(record);
        } else {
            value = array(row);
        }
        state.status = ZipStatus::Ready;
        return iteratorResult(value, false);
    } catch (Signal &) {
        closeZipInputs(state.inputs, true);
        state.finish();
        throw;
    } catch (...) {
        state.finish();
        throw;
    }
}
} // namespace rockjs
