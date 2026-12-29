#include "vm/machine.hpp"
#include <algorithm>
#include <string>

namespace rockjs {
void Machine::installLegacyRegExp() {
    using N = Native;
    legacyRegExp = std::make_unique<LegacyRegExp>();
    legacyRegExp->subject = legacyRegExp->input = string({});
    auto accessor = [&](const char *name, N get) {
        getter(regexpConstructor, name, get);
        if (get == N::RegLegacyInput) {
            const auto label = std::string("set ") + name;
            auto *set = nativeFunction(label.c_str(), N::RegLegacySetInput, 1);
            regexpConstructor->findProperty(name)->setter() = obj(set);
        }
    };
    accessor("input", N::RegLegacyInput);
    accessor("$_", N::RegLegacyInput);
    accessor("lastMatch", N::RegLegacyMatch);
    accessor("$&", N::RegLegacyMatch);
    accessor("lastParen", N::RegLegacyParen);
    accessor("$+", N::RegLegacyParen);
    accessor("leftContext", N::RegLegacyLeft);
    accessor("$`", N::RegLegacyLeft);
    accessor("rightContext", N::RegLegacyRight);
    accessor("$'", N::RegLegacyRight);
    for (int i = 0; i < 9; ++i) {
        const char name[] = {'$', char('1' + i), 0};
        accessor(name, N(int(N::RegLegacyCapture1) + i));
    }
}

void Machine::recordRegExpMatch(const RegExpState &re, Value input, const RegexMatch &match) {
    if (re.legacyRealm != realmIdentity)
        return;
    auto &state = *legacyRegExp;
    if (!re.legacyEnabled) {
        // A successful subclass match invalidates all slots in its own realm.
        // Setting RegExp.input later restores only that individual slot.
        state = {};
        return;
    }
    state.subject = state.input = input;
    state.match = match.group(0);
    const auto count = re.code->captureCount();
    auto capture = [&](size_t id) {
        auto range = re.code->borrowedCapture(match, regexScratch, id);
        return range.first < 0 ? RegexMatch::Range{} : range;
    };
    for (size_t i = 0; i < state.captures.size(); ++i)
        state.captures[i] = i < count ? capture(i + 1) : RegexMatch::Range{};
    state.lastParen = count ? capture(count) : RegexMatch::Range{};
}

Value Machine::legacyRegExpProperty(Native n, Value self, Value value) {
    using N = Native;
    if (!self.is(Tag::Object) || self.object() != regexpConstructor || !legacyRegExp)
        error("TypeError", "invalid receiver for RegExp static property");
    auto &state = *legacyRegExp;
    if (n == N::RegLegacySetInput) {
        state.input = stringValue(value);
        return {};
    }
    if (n == N::RegLegacyInput && state.input.is(Tag::String))
        return state.input;
    if (!state.subject.is(Tag::String))
        error("TypeError", "RegExp static property is unavailable");
    auto slice = [&](RegexMatch::Range range) {
        const auto [begin, end] = range;
        return sliceString(state.subject, size_t(begin), size_t(end - begin));
    };
    switch (n) {
    case N::RegLegacyMatch:
        return slice(state.match);
    case N::RegLegacyParen:
        return slice(state.lastParen);
    case N::RegLegacyLeft:
        return slice({0, state.match.first});
    case N::RegLegacyRight:
        return slice({state.match.second, int(state.subject.stringCell()->length)});
    default:
        return slice(state.captures.at(size_t(int(n) - int(N::RegLegacyCapture1))));
    }
}
} // namespace rockjs
