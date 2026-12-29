#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>

namespace rockjs {
Value Machine::regexpSpecies(Value source) {
    auto species = get(source, "constructor");
    if (!species.is(Tag::Undefined)) {
        if (!species.is(Tag::Object))
            error("TypeError", "invalid regexp constructor");
        species = get(species, propertyKey(speciesSymbol));
    }
    if (species.nullish())
        return obj(regexpConstructor);
    if (!constructible(species))
        error("TypeError", "invalid regexp species");
    return species;
}

Value Machine::matchAllString(Value self, Value pattern) {
    if (self.nullish())
        error("TypeError", "invalid string receiver");
    if (pattern.is(Tag::Object)) {
        // A matchAll getter can change Symbol.match or the flags getter.
        Value method;
        if (program.quickJSCompatibility)
            method = get(pattern, matchAllKey);
        if (isRegExp(pattern)) {
            auto flags = get(pattern, "flags");
            if (flags.nullish() || toString(flags).find(u'g') == std::u16string::npos)
                error("TypeError", "matchAll requires a global regexp");
        }
        if (!program.quickJSCompatibility)
            method = get(pattern, matchAllKey);
        if (!method.nullish())
            return call(method, pattern, {&self, 1});
    }
    auto input = stringValue(self);
    auto regexp = stringPattern(pattern, true);
    return call(get(regexp, matchAllKey), regexp, {&input, 1});
}

Value Machine::matchAllRegExp(Value self, Value source) {
    if (!self.is(Tag::Object))
        error("TypeError", "expected object receiver");
    auto input = stringValue(source);
    auto species = regexpSpecies(self);
    auto flags = stringValue(get(self, "flags"));
    auto flagsText = flags.string();
    Value args[] = {self, flags};
    auto matcher = call(species, {}, args, true);
    double index = std::trunc(number(get(self, "lastIndex")));
    index = std::isnan(index) ? 0 : std::clamp(index, 0., 9007199254740991.);
    set(matcher, "lastIndex", Value::constant(index), true);
    if (!regexpIteratorProto) {
        ensureIterators();
        regexpIteratorProto = make(Flavor::Plain, iteratorBase);
        deferMethod(regexpIteratorProto, "next", Native::RegIteratorNext);
        regexpIteratorProto->define(propertyKey(tagSymbol), text("RegExp String Iterator"), false,
                                    false);
    }
    auto *iterator = heap.make<RegExpIteratorObject>(regexpIteratorProto);
    iterator->data = {matcher, input, flagsText.find(u'g') != flagsText.npos,
                      flagsText.find_first_of(u"uv") != flagsText.npos};
    return obj(iterator);
}

Value Machine::nextRegExpMatch(Value self) {
    auto *state = self.is(Tag::Object) ? payloadIf<RegExpIteratorObject>(self.object()) : nullptr;
    if (!state)
        error("TypeError", "expected RegExp String Iterator");
    if (state->matcher.is(Tag::Undefined))
        return iteratorResult({}, true);
    auto match = protocolExec(state->matcher, state->input);
    if (match.is(Tag::Null) || !state->global) {
        state->matcher = {};
        state->input = {};
    } else if (stringValue(get(match, "0")).stringCell()->length == 0)
        advanceEmptyMatch(state->matcher, state->input, state->unicode);
    return match.is(Tag::Null) ? iteratorResult({}, true) : iteratorResult(match, false);
}
} // namespace rockjs
