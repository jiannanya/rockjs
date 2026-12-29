#include "frontend/lexer.hpp"
#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>

namespace rockjs {
Value Machine::executeRegExp(Value receiver, Value inputValue, bool captureResult) {
    auto *object = receiver.is(Tag::Object) ? receiver.object() : nullptr;
    auto *statePointer = payloadIf<RegExpObject>(object);
    if (!statePointer)
        error("TypeError", "expected regular expression");
    auto &state = *statePointer;
    if (!inputValue.is(Tag::String))
        inputValue = string(toString(inputValue));
    auto *subject = inputValue.stringCell();
    const auto length = subject->length;
    // ToLength reads the value even on a non-global expression and may
    // execute code that replaces the compiled expression.
    const auto position = object->dictionary() ? number(get(receiver, "lastIndex")) : double(state.lastIndex);
    const auto &pattern = *state.code;
    const bool track = pattern.global || pattern.sticky;
    const auto start = !track || !(position > 0) ? 0
                     : std::trunc(position) > length ? size_t(length) + 1
                                                     : size_t(position);
    auto updateIndex = [&](size_t index) {
        if (object->dictionary())
            set(receiver, "lastIndex", Value::number(index), true);
        else
            state.lastIndex = uint32_t(index);
    };
    auto noMatch = captureResult ? Value::null() : Value::boolean(false);
    if (start > length) {
        updateIndex(0);
        return noMatch;
    }
    auto wideInput = [&](std::u16string &scratch) {
        constexpr size_t maxCachedLength = 32768;
        if (regexSubject.source == subject)
            return std::u16string_view(regexSubject.text);
        auto view = subject->view(scratch);
        if (length <= maxCachedLength && !scratch.empty()) {
            regexSubject = {subject, std::move(scratch)};
            return std::u16string_view(regexSubject.text);
        }
        return view;
    };
    std::u16string wideStorage;
    std::string latinStorage;
    auto latin = subject->latin1View(latinStorage);
    std::optional<std::u16string_view> input;
    std::optional<RegexMatch> m;
    const auto captures = captureResult || legacyRegExp ? RegexCaptures::Scratch : RegexCaptures::Ignore;
    try {
        if (latin)
            m = pattern.matchLatin1(*latin, start, regexScratch, captures);
        else {
            input = wideInput(wideStorage);
            m = pattern.match(*input, start, regexScratch, captures);
        }
    } catch (const RegexLimitError &errorValue) {
        error("RangeError", errorValue.what());
    }
    if (track)
        updateIndex(m ? m->end : 0);
    if (!m)
        return noMatch;
    if (legacyRegExp) [[unlikely]]
        recordRegExpMatch(state, inputValue, *m);
    if (!captureResult)
        return Value::boolean(true);
    // The built-in lastIndex update and result construction do not
    // call JavaScript, so the current scratch captures stay valid.
    auto group = [&](size_t i) {
        return i == 0 ? m->group(0) : pattern.borrowedCapture(*m, regexScratch, i);
    };
    const auto groupCount = pattern.captureCount() + 1;
    const auto names = pattern.namedCaptures();
    auto *details = names.empty() && !pattern.hasIndices
                        ? nullptr : heap.makeDetailedMatchArray(arrayProto, inputValue, m->begin);
    auto *list = details ? static_cast<MatchArray *>(details) : heap.makeMatchArray(arrayProto, inputValue, m->begin);
    auto makeCapture = [&](RegexMatch::Range span) {
        auto [begin, end] = span;
        Value capture;
        if (begin >= 0 && end >= begin) {
            const size_t count = end - begin;
            if (count == length) {
                capture = inputValue;
            } else {
                // Capture extraction needs contiguous code units. Reuse the
                // flattened Latin-1 input for subsequent matches.
                if (!latinStorage.empty())
                    latin = subject->retainLatin1(latinStorage);
                if (latin && count < 32)
                    capture = shortLatinString(latin->substr(begin, count));
                else
                    capture = sliceString(inputValue, begin, count, input.value_or(std::u16string_view{}));
            }
        }
        return capture;
    };
    auto &allocations = heap.allocationBudget();
    list->elements.initialize(allocations, groupCount, [&](size_t i) { return makeCapture(group(i)); });
    list->length = uint32_t(groupCount);
    auto *groupsShape = names.empty() ? nullptr : regexpGroupShape(state.code);
    auto namedProperties = [&](const MatchArray &elements) {
        auto *groups = plain(nullptr);
        auto captured = [&](const Regex::NamedCapture &name) -> Value {
            for (int slot : name.slots)
                if (group(slot).first >= 0)
                    return elements.elements[slot];
            return {};
        };
        if (groupsShape) {
            groups->setShape(groupsShape);
            groups->indexedFields = groupsShape->indexed;
            groups->elements.initialize(allocations, names.size(), [&](size_t i) { return captured(names[i]); });
        } else {
            for (const auto &name : names)
                groups->define(utf8(name.name), captured(name));
        }
        return obj(groups);
    };
    if (!names.empty())
        details->groups = namedProperties(*list);
    if (pattern.hasIndices) {
        auto *indexDetails = names.empty() ? nullptr : heap.makeDetailedMatchArray(arrayProto);
        auto *indices = indexDetails ? static_cast<MatchArray *>(indexDetails) : heap.makeMatchArray(arrayProto);
        indices->elements.initialize(allocations, groupCount, [&](size_t i) {
            auto [a, b] = i == 0 ? m->group(0) : pattern.captureIndices(*m, regexScratch, i);
            if (a < 0)
                return Value{};
            Value range[] = {Value::number(a), Value::number(b)};
            return array(range);
        });
        indices->length = uint32_t(groupCount);
        if (indexDetails)
            indexDetails->groups = namedProperties(*indices);
        details->indices = obj(indices);
    }
    return obj(list);
}
} // namespace rockjs
