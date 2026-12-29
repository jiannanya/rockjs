#include "frontend/lexer.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/regexp_unicode.hpp"
#include "runtime/substitution.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <array>
#include <cmath>

namespace rockjs {
namespace {
bool isNative(Value method, Native native) {
    return method.is(Tag::Object) && method.object()->flavor == Flavor::Native &&
           method.object()->functionIndex() == int(native);
}
double nonnegativeInteger(double value, double maximum) {
    return std::isnan(value) ? 0 : std::clamp(std::trunc(value), 0., maximum);
}
template<class Char>
size_t nextCodePoint(std::basic_string_view<Char> input, size_t position, bool unicode) {
    if constexpr (sizeof(Char) == 1)
        return position + 1;
    else
        return advanceStringIndex(input, position, unicode);
}

template<class Char>
std::basic_string<Char> replaceEmptyMatches(std::basic_string_view<Char> input,
                                           std::basic_string_view<Char> replacement, bool unicode) {
    size_t gaps = input.size() + 1;
    if constexpr (sizeof(Char) != 1) {
        if (unicode) {
            gaps = 1;
            for (size_t position = 0; position < input.size(); position = nextCodePoint(input, position, true))
                ++gaps;
        }
    }
    if (replacement.size() > (String::maxLength - input.size()) / gaps)
        throw std::length_error("invalid replacement length");
    std::basic_string<Char> output;
    output.reserve(input.size() + gaps * replacement.size());
    output.append(replacement);
    for (size_t position = 0; position < input.size();) {
        const size_t next = nextCodePoint(input, position, unicode);
        output.append(input.substr(position, next - position));
        output.append(replacement);
        position = next;
    }
    return output;
}

template<class Char>
std::optional<std::basic_string<Char>> replaceMatches(RegExpState &state,
        std::basic_string_view<Char> input, std::basic_string_view<Char> format, RegexScratch &scratch) {
    const auto &pattern = *state.code;
    const bool global = pattern.global;
    const bool updatesLastIndex = global || pattern.sticky;
    const bool literalReplacement = format.find(Char('$')) == format.npos;
    const auto captures = literalReplacement ? RegexCaptures::Ignore : RegexCaptures::Scratch;
    if (global && pattern.matchesEmptyLiteral() && literalReplacement) {
        state.lastIndex = 0;
        if (format.empty())
            return std::nullopt;
        return replaceEmptyMatches(input, format, pattern.unicode);
    }
    size_t position = 0;
    if (pattern.sticky && !global && state.lastIndex > 0)
        position = std::min<size_t>(state.lastIndex, input.size() + 1);
    std::basic_string<Char> output;
    size_t copied = 0;
    bool found = false, overflow = false;
    auto append = [&](std::basic_string_view<Char> part) {
        overflow |= part.size() > String::maxLength - output.size();
        if (!overflow)
            output.append(part);
    };
    while (position <= input.size()) {
        auto match = [&] {
            if constexpr (sizeof(Char) == 1)
                return pattern.matchLatin1(input, position, scratch, captures);
            else
                return pattern.match(input, position, scratch, captures);
        }();
        if (!match)
            break;
        if (updatesLastIndex)
            state.lastIndex = match->end;
        if (!found) {
            output.reserve(input.size());
            found = true;
        }
        if (!overflow) {
            append(input.substr(copied, match->begin - copied));
            if (literalReplacement) {
                append(format);
            } else {
                auto capture = [&](size_t id) {
                    auto [first, last] = pattern.borrowedCapture(*match, scratch, id);
                    return first < 0 || last < first ? std::basic_string_view<Char>{}
                                                     : input.substr(first, last - first);
                };
                visitSubstitution<Char>(append, format, input, match->begin,
                    input.substr(match->begin, match->end - match->begin), pattern.captureCount(), capture,
                    false, [](auto) { return std::basic_string_view<Char>{}; });
            }
        }
        copied = match->end;
        if (!global)
            break;
        position = match->begin == match->end ? nextCodePoint(input, copied, pattern.unicode) : copied;
    }
    if (global || (updatesLastIndex && !found))
        state.lastIndex = 0;
    if (!found)
        return std::nullopt;
    append(input.substr(copied));
    if (overflow)
        throw std::length_error("invalid replacement length");
    return output;
}
} // namespace
void Machine::appendReplacement(std::u16string &out, std::u16string_view part) {
    if (part.size() > String::maxLength - out.size())
        error("RangeError", "invalid replacement length");
    out.append(part);
}
bool Machine::plainReplacementRegExp(Value rx) {
    // Legacy accessors must observe the successful executions in order.
    if (legacyRegExp) [[unlikely]]
        return false;
    auto *o = rx.object();
    if (o->flavor != Flavor::Regex || o->dictionary() || o->prototype != regexpProto)
        return false;
    return hasStandardRegExpExec() && payload<RegExpObject>(o).code->namedCaptures().empty();
}
bool Machine::hasStandardRegExpExec() const {
    // The original flag accessors are own properties of this exact prototype.
    // Assignment to the writable exec data property can keep its descriptor address.
    return regexpProto && regexpProto->propertyRevision() == initialRegExpRevision &&
           initialRegExpExec && isNative(initialRegExpExec->value(), Native::RegExec);
}
bool Machine::canSkipLiteralReplacement() {
    if (frames.size() > 256 || protectedDepth > 256 || !hasStandardRegExpExec() ||
        !initialRegExpReplace || !isNative(initialRegExpReplace->value(), Native::RegReplace))
        return false;
    const auto *method = primitivePrototype(Tag::String)->findProperty("replace");
    return method && !method->isAccessor() && isNative(method->value(), Native::StrReplace);
}
Value Machine::replaceWithCompiledRegex(Value rx, Value input, Value replacement) {
    auto &regexp = payload<RegExpObject>(rx.object());
    try {
        std::string latinStorage;
        auto subject = input.stringCell()->latin1View(latinStorage);
        auto *formatString = replacement.stringCell();
        auto format = formatString->length ? formatString->latin1View() : std::optional<std::string_view>("");
        std::array<char, 10> shortFormat;
        if (subject && !format) {
            const auto wide = formatString->flatWide();
            if (wide && wide->size() <= shortFormat.size() &&
                std::all_of(wide->begin(), wide->end(), [](char16_t unit) { return unit <= 255; })) {
                std::copy(wide->begin(), wide->end(), shortFormat.begin());
                format.emplace(shortFormat.data(), wide->size());
            }
        }
        if (subject && format) {
            auto result = replaceMatches(regexp, *subject, *format, regexScratch);
            if (!result)
                return input;
            if (result->size() == 1 && uint8_t(result->front()) >= 128)
                return string(std::u16string(1, uint8_t(result->front())));
            return latin1String(std::move(*result));
        }
        std::u16string inputScratch, replacementScratch;
        auto result = replaceMatches(regexp, input.stringCell()->view(inputScratch),
                                     replacement.stringCell()->view(replacementScratch), regexScratch);
        return result ? string(std::move(*result)) : input;
    } catch (const std::length_error &failure) {
        error("RangeError", failure.what());
    } catch (const RegexLimitError &failure) {
        error("RangeError", failure.what());
    }
}
Value Machine::replaceProtocol(Native n, Value self, std::span<const Value> args) {
    auto search = args.empty() ? Value{} : args[0];
    auto replacement = args.size() < 2 ? Value{} : args[1];
    if (n == Native::RegReplace) {
        if (!self.is(Tag::Object))
            error("TypeError", "expected object receiver");
        return replaceRegExp(self, stringValue(search), replacement);
    }
    if (self.nullish())
        error("TypeError", "expected string receiver");
    if (search.is(Tag::Object)) {
        if (n == Native::StrReplace && self.is(Tag::String) && replacement.is(Tag::String) &&
            frames.size() <= 256 && protectedDepth <= 256 && plainReplacementRegExp(search) &&
            isNative(initialRegExpReplace->value(), Native::RegReplace)) {
            return replaceWithCompiledRegex(search, self, replacement);
        }
        if (n == Native::StrReplaceAll && isRegExp(search)) {
            auto flags = get(search, "flags");
            if (flags.nullish() || toString(flags).find(u'g') == std::u16string::npos)
                error("TypeError", "replaceAll requires a global regexp");
        }
        auto method = get(search, replaceKey);
        if (!method.nullish()) {
            Value actual[] = {self, replacement};
            return call(method, search, actual);
        }
    }
    auto input = stringValue(self);
    Value actual[] = {stringValue(search), replacement};
    return regexBuiltin(n, input, actual, false);
}
Value Machine::replaceRegExp(Value rx, Value input, Value replacement) {
    bool callback = replacement.is(Tag::Object) && replacement.object()->callable();
    if (!callback)
        replacement = stringValue(replacement);
    if (plainReplacementRegExp(rx)) {
        if (!callback)
            return replaceWithCompiledRegex(rx, input, replacement);
        Value actual[] = {rx, replacement};
        return regexBuiltin(Native::StrReplace, input, actual, false);
    }
    auto flags = toString(get(rx, "flags"));
    bool global = flags.find(u'g') != flags.npos;
    bool unicode = flags.find_first_of(u"uv") != flags.npos;
    if (global)
        set(rx, "lastIndex", Value::number(0), true);
    std::vector<Value> results;
    do {
        auto result = protocolExec(rx, input);
        if (result.is(Tag::Null))
            break;
        results.push_back(result);
        if (global && !stringValue(get(result, "0")).stringCell()->length)
            advanceEmptyMatch(rx, input, unicode);
    } while (global);
    if (results.empty())
        return input;

    auto source = input.stringCell()->view();
    auto format = callback ? std::u16string_view{} : replacement.stringCell()->view();
    std::u16string output;
    size_t copied = 0;
    for (Value match : results) {
        uint64_t length = uint64_t(nonnegativeInteger(number(get(match, "length")), 9007199254740991.));
        auto matched = stringValue(get(match, "0"));
        size_t pos = size_t(nonnegativeInteger(number(get(match, "index")), double(source.size())));
        std::vector<Value> values{matched};
        for (uint64_t i = 1; i < length; ++i) {
            auto capture = get(match, std::to_string(i));
            if (!capture.is(Tag::Undefined))
                capture = stringValue(capture);
            if (i <= (callback ? maxApplyArguments : 99))
                values.push_back(capture);
        }
        auto groups = get(match, "groups");
        std::u16string substituted;
        if (callback) {
            values.push_back(Value::number(pos));
            values.push_back(input);
            if (!groups.is(Tag::Undefined))
                values.push_back(groups);
            if (values.size() > maxApplyArguments)
                error("RangeError", "too many arguments in replacement");
            substituted = toString(call(replacement, {}, values));
        } else {
            bool hasNames = !groups.is(Tag::Undefined);
            if (hasNames)
                groups = obj(toObject(groups));
            auto capture = [&](size_t id) -> std::u16string_view {
                return values[id].is(Tag::Undefined) ? std::u16string_view{} : values[id].stringCell()->view();
            };
            auto named = [&](std::u16string_view name) {
                auto v = get(groups, utf8(name));
                return v.is(Tag::Undefined) ? std::u16string{} : toString(v);
            };
            auto append = [&](std::u16string_view part) { appendReplacement(substituted, part); };
            visitSubstitution(append, format, source, pos, matched.stringCell()->view(), values.size() - 1,
                              capture, hasNames, named);
        }
        if (pos >= copied) {
            appendReplacement(output, source.substr(copied, pos - copied));
            appendReplacement(output, substituted);
            copied = pos + matched.stringCell()->length;
        }
    }
    if (copied < source.size())
        appendReplacement(output, source.substr(copied));
    return string(std::move(output));
}
} // namespace rockjs
