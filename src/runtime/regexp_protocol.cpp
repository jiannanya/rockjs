#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"

#include <algorithm>
#include <cmath>

namespace rockjs {
bool Machine::isRegExp(Value input) {
    if (!input.is(Tag::Object))
        return false;
    auto matcher = get(input, matchKey);
    return matcher.is(Tag::Undefined) ? input.object()->flavor == Flavor::Regex : truth(matcher);
}

Value Machine::protocolExec(Value rx, Value input) {
    auto exec = get(rx, "exec");
    if (exec.is(Tag::Object) && exec.object()->callable()) {
        auto match = call(exec, rx, {&input, 1});
        if (match.is(Tag::Object) || match.is(Tag::Null))
            return match;
        error("TypeError", "exec must return an object or null");
    }
    return regexBuiltin(Native::RegExec, rx, {&input, 1}, false);
}

void Machine::advanceEmptyMatch(Value self, Value input, bool unicode) {
    double index = std::trunc(number(get(self, "lastIndex")));
    index = std::isnan(index) ? 0 : std::clamp(index, 0., 9007199254740991.);
    unsigned width = 1;
    if (unicode && index + 1 < input.stringCell()->length) {
        auto s = input.stringCell()->view();
        auto at = size_t(index);
        if (s[at] >= 0xd800 && s[at] <= 0xdbff && s[at + 1] >= 0xdc00 && s[at + 1] <= 0xdfff)
            width = 2;
    }
    set(self, "lastIndex", Value::constant(index + width), true);
}

// After protocol dispatch fails, standard RegExpCreate takes a pattern
// string. QuickJS passes the original argument to the intrinsic constructor,
// making a second Symbol.match lookup and source/flags access observable.
Value Machine::stringPattern(Value pattern, bool forceGlobal) {
    if (!program.quickJSCompatibility && !pattern.is(Tag::Undefined))
        pattern = stringValue(pattern);
    Value args[] = {pattern, forceGlobal ? text("g") : Value{}};
    return regexBuiltin(Native::RegExp, {}, args, true);
}

Value Machine::regexProtocol(Native native, Value self, std::span<const Value> args) {
    auto arg = args.empty() ? Value{} : args.front();
    if (native == Native::StrMatch || native == Native::StrSearch) {
        if (self.nullish())
            error("TypeError", "expected string receiver");
        const auto &key = native == Native::StrMatch ? matchKey : searchKey;
        if (arg.is(Tag::Object)) {
            auto method = get(arg, key);
            if (!method.nullish())
                return call(method, arg, {&self, 1});
        }
        auto input = stringValue(self);
        auto rx = stringPattern(arg, false);
        return call(get(rx, key), rx, {&input, 1});
    }
    if (!self.is(Tag::Object))
        error("TypeError", "expected object receiver");
    auto input = stringValue(arg);
    if (native == Native::RegSearch) {
        auto previous = get(self, "lastIndex");
        auto zero = Value::number(0);
        if (!sameValue(previous, zero))
            set(self, "lastIndex", zero, true);
        auto result = protocolExec(self, input);
        if (!sameValue(get(self, "lastIndex"), previous))
            set(self, "lastIndex", previous, true);
        return result.is(Tag::Null) ? Value::number(-1) : get(result, "index");
    }
    auto flags = toString(get(self, "flags"));
    if (flags.find('g') == flags.npos)
        return protocolExec(self, input);
    const bool unicode = flags.find_first_of(u"uv") != flags.npos;
    set(self, "lastIndex", Value::number(0), true);
    Value matches;
    for (;;) {
        auto result = protocolExec(self, input);
        if (result.is(Tag::Null))
            return matches.is(Tag::Undefined) ? Value::null() : matches;
        auto text = stringValue(get(result, "0"));
        if (matches.is(Tag::Undefined))
            matches = array();
        element(matches.object(), matches.object()->length, text);
        if (!text.stringCell()->length) {
            advanceEmptyMatch(self, input, unicode);
        }
    }
}
} // namespace rockjs
