#include "frontend/lexer.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/regexp_unicode.hpp"
#include "runtime/substitution.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>
namespace rockjs {
Shape *Machine::regexpGroupShape(const std::shared_ptr<const Regex> &pattern) {
    if (regexGroupsPattern.owner_before(pattern) || pattern.owner_before(regexGroupsPattern)) {
        auto *shape = &emptyShape;
        if (pattern->namedCaptures().size() <= Shape::maxFields) {
            for (const auto &name : pattern->namedCaptures()) {
                shape = shape->extend(utf8(name.name));
                if (!shape)
                    break;
            }
        } else {
            shape = nullptr;
        }
        regexGroupsPattern = pattern;
        regexGroupsShape = shape;
    }
    return regexGroupsShape;
}
namespace {
std::u16string escapePattern(std::u16string_view input) {
    constexpr std::u16string_view syntax = u"^$\\.*+?()[]{}|/";
    constexpr std::u16string_view punctuators = u",-=<>#&!%:;@~'`\"";
    constexpr char16_t hex[] = u"0123456789abcdef";
    std::u16string result;
    result.reserve(input.size());
    auto escapeCodeUnit = [&](char16_t ch) {
        if (ch <= 0xff) {
            result += u"\\x";
        } else {
            result += u"\\u";
            result += hex[ch >> 12];
            result += hex[(ch >> 8) & 15];
        }
        result += hex[(ch >> 4) & 15];
        result += hex[ch & 15];
    };
    for (size_t i = 0; i < input.size(); ++i) {
        auto ch = input[i];
        bool asciiWordStart = (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
                              (ch >= 'a' && ch <= 'z');
        if (i == 0 && asciiWordStart) {
            escapeCodeUnit(ch);
        } else if (syntax.find(ch) != syntax.npos) {
            result += u'\\';
            result += ch;
        } else if (ch >= 9 && ch <= 13) {
            result += u'\\';
            result += u"tnvfr"[ch - 9];
        } else if (ch >= 0xd800 && ch <= 0xdbff && i + 1 < input.size() &&
                   input[i + 1] >= 0xdc00 && input[i + 1] <= 0xdfff) {
            result += ch;
            result += input[++i];
        } else if ((ch >= 0xd800 && ch <= 0xdfff) || jsWhitespace(ch) ||
                   punctuators.find(ch) != punctuators.npos) {
            escapeCodeUnit(ch);
        } else {
            result += ch;
        }
    }
    return result;
}
} // namespace
Value Machine::regexObject(std::shared_ptr<const Regex> code, Object *proto) {
    if (!regexpProto)
        globalInitializers.load(IntrinsicFamily::RegExp);
    auto *re = make(Flavor::Regex, proto ? proto : regexpProto);
    auto &state = payload<RegExpObject>(re);
    state.code = std::move(code);
    state.legacyRealm = realmIdentity;
    return obj(re);
}
Value Machine::regexBuiltin(Native n, Value self, std::span<const Value> args, bool construct,
                            Object *newTarget) {
    using N = Native;
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto isRegex = [](Value v) { return v.is(Tag::Object) && v.object()->flavor == Flavor::Regex; };
    if (n == N::RegEscape) {
        if (!arg(0).is(Tag::String))
            error("TypeError", "RegExp.escape requires a string");
        return string(escapePattern(arg(0).stringCell()->view()));
    }
    if (n == N::RegExp || n == N::RegCompile) {
        if (!regexpProto)
            globalInitializers.load(IntrinsicFamily::RegExp);
        auto pattern = arg(0), flags = arg(1);
        const bool compile = n == N::RegCompile;
        if (compile && (!isRegex(self) || !payload<RegExpObject>(self.object()).legacyEnabled ||
                        payload<RegExpObject>(self.object()).legacyRealm != realmIdentity))
            error("TypeError", "invalid receiver for RegExp.prototype.compile");
        const bool likeRegExp = !compile && isRegExp(pattern);
        if (likeRegExp && !construct && flags.is(Tag::Undefined) &&
            equal(get(pattern, "constructor"), obj(regexpConstructor)))
            return pattern;
        std::shared_ptr<const Regex> code;
        if (isRegex(pattern)) {
            if (compile && !flags.is(Tag::Undefined))
                error("TypeError", "flags supplied with a regexp");
            code = payload<RegExpObject>(pattern.object()).code;
        } else if (likeRegExp) {
            auto source = get(pattern, "source");
            if (flags.is(Tag::Undefined))
                flags = get(pattern, "flags");
            pattern = source;
        }
        auto *prototype = newTarget ? prototypeFromConstructor(newTarget, N::RegExp) : nullptr;
        if (!code || !flags.is(Tag::Undefined)) {
            auto original = code ? code->original() : std::u16string{};
            auto source = code || pattern.is(Tag::Undefined) ? Value{} : stringValue(pattern);
            auto flagString = flags.is(Tag::Undefined) ? std::string{} : key(flags);
            try {
                if (source.is(Tag::Undefined))
                    code = std::make_shared<Regex>(std::move(original), flagString, agent.quickJSCompatibility);
                else if (auto ascii = source.stringCell()->asciiView())
                    code = std::make_shared<Regex>(*ascii, flagString, agent.quickJSCompatibility);
                else
                    code = std::make_shared<Regex>(std::u16string(source.stringCell()->view()), flagString,
                                                   agent.quickJSCompatibility);
            } catch (const std::invalid_argument &e) {
                error("SyntaxError", e.what());
            }
        }
        if (compile) {
            payload<RegExpObject>(self.object()).code = std::move(code);
            set(self, "lastIndex", Value::number(0), true);
            return self;
        }
        auto result = regexObject(std::move(code), prototype);
        if (newTarget && newTarget != regexpConstructor)
            payload<RegExpObject>(result.object()).legacyEnabled = false;
        return result;
    }
    if (n >= N::RegSource && n <= N::RegSticky) {
        if (!self.is(Tag::Object))
            error("TypeError", "expected object");
        if (n == N::RegFlags) {
            std::string flags;
            for (auto [name, c] : {std::pair{"hasIndices", 'd'},
                                   {"global", 'g'},
                                   {"ignoreCase", 'i'},
                                   {"multiline", 'm'},
                                   {"dotAll", 's'},
                                   {"unicode", 'u'},
                                   {"unicodeSets", 'v'},
                                   {"sticky", 'y'}})
                if (truth(get(self, name)))
                    flags += c;
            return text(flags);
        }
        if (self.object() == regexpProto)
            return n == N::RegSource ? text("(?:)") : Value{};
        if (!isRegex(self))
            error("TypeError", "expected regular expression");
        auto &re = *payload<RegExpObject>(self.object()).code;
        if (n == N::RegSource) {
            if (auto ascii = re.asciiSource())
                return latin1String(std::string(*ascii));
            return string(re.source());
        }
        return Value::boolean(n == N::RegIndices      ? re.hasIndices
                              : n == N::RegGlobal     ? re.global
                              : n == N::RegIgnoreCase ? re.ignoreCase()
                              : n == N::RegMultiline  ? re.multiLine()
                              : n == N::RegDotAll     ? re.matchesDotAll()
                              : n == N::RegUnicode    ? re.unicode && !re.unicodeSets
                              : n == N::RegUnicodeSets ? re.unicodeSets
                              : n == N::RegSticky     ? re.sticky
                                                      : false);
    }
    if (n == N::RegText) {
        if (!self.is(Tag::Object))
            error("TypeError", "expected object");
        auto source = key(get(self, "source"));
        auto flags = key(get(self, "flags"));
        return text("/" + source + "/" + flags);
    }
    if (n == N::RegExec)
        return executeRegExp(self, arg(0), true);
    if (n == N::RegTest) {
        if (!self.is(Tag::Object))
            error("TypeError", "expected regular expression");
        auto input = stringValue(arg(0));
        auto exec = get(self, "exec");
        if (exec.is(Tag::Object) && exec.object()->callable() &&
            (exec.object()->flavor != Flavor::Native || exec.object()->functionIndex() != int(N::RegExec) ||
             !usesCurrentRealm(exec.object()))) {
            auto result = call(exec, self, {&input, 1});
            if (!result.is(Tag::Object) && !result.is(Tag::Null))
                error("TypeError", "exec must return an object or null");
            return Value::boolean(result.is(Tag::Object));
        }
        return executeRegExp(self, input, false);
    }
    if (self.nullish())
        error("TypeError", "expected string");
    auto target = arg(0);
    const bool re = isRegex(target);
    Value inputValue = self;
    if (!inputValue.is(Tag::String))
        inputValue = string(toString(inputValue));
    auto *subject = inputValue.stringCell();
    const auto length = subject->length;
    std::u16string inputStorage;
    std::optional<std::u16string_view> input;
    auto wideInput = [&] {
        if (input)
            return *input;
        input = subject->view(inputStorage);
        return *input;
    };
    bool all = (re && payload<RegExpObject>(target.object()).code->global) ||
               n == N::StrReplaceAll;
    if (n == N::StrReplaceAll && re && !payload<RegExpObject>(target.object()).code->global)
        error("TypeError", "replaceAll requires a global regexp");
    size_t at = 0, copied = 0;
    auto needle = !re ? toString(target) : std::u16string{};
    auto tracksIndex = [&] {
        if (!re)
            return false;
        const auto &compiled = *payload<RegExpObject>(target.object()).code;
        return compiled.global || compiled.sticky;
    };
    bool track = tracksIndex();
    if (!all && track) {
        double pos;
        if (target.object()->dictionary()) {
            auto lastIndex = get(target, "lastIndex");
            pos = number(lastIndex);
            if (lastIndex.is(Tag::Object))
                track = tracksIndex();
        } else
            pos = payload<RegExpObject>(target.object()).lastIndex;
        if (!track)
            pos = 0;
        if (std::trunc(pos) > length)
            at = length + 1;
        else if (pos > 0)
            at = size_t(pos);
    }
    std::u16string outputString;
    auto replacement = arg(1);
    bool callback = replacement.is(Tag::Object) && replacement.object()->callable();
    std::u16string format;
    if (!callback)
        format = toString(replacement);
    auto updateIndex = [&](uint32_t at) {
        if (target.object()->dictionary())
            set(target, "lastIndex", Value::number(at), true);
        else
            payload<RegExpObject>(target.object()).lastIndex = at;
    };
    const bool plainReplacement = !callback && format.find(u'$') == format.npos;
    const auto captures = plainReplacement ? RegexCaptures::Ignore : RegexCaptures::Scratch;
    bool found = false;
    const auto *compiled = re ? &payload<RegExpObject>(target.object()).code : nullptr;
    const auto *pattern = compiled ? compiled->get() : nullptr;
    std::string latinStorage;
    auto latin = pattern ? subject->latin1View(latinStorage) : std::nullopt;
    const size_t groupCount = pattern ? pattern->captureCount() + 1 : 1;
    // Record a dense row of ranges per match. A replacement callback can run
    // another regexp, so the matching scratch storage cannot survive the call.
    std::vector<RegexMatch::Range> matches;
    while (at <= length) {
        std::optional<RegexMatch> m;
        if (re) {
            try {
                m = latin ? pattern->matchLatin1(*latin, at, regexScratch, captures)
                          : pattern->match(wideInput(), at, regexScratch, captures);
            } catch (const RegexLimitError &e) {
                error("RangeError", e.what());
            }
        } else {
            auto pos = wideInput().find(needle, at);
            if (pos != std::u16string_view::npos)
                m = RegexMatch{pos, pos + needle.size(), {}};
        }
        if (!m)
            break;
        found = true;
        if (track)
            updateIndex(m->end);
        if (plainReplacement) {
            if (m->begin - copied + format.size() > String::maxLength - outputString.size()) {
                if (track && all)
                    updateIndex(0);
                error("RangeError", "invalid replacement length");
            }
            if (!copied)
                outputString.reserve(length);
            outputString.append(wideInput(), copied, m->begin - copied);
            outputString += format;
            copied = m->end;
        } else {
            matches.push_back(m->group(0));
            for (size_t i = 1; i < groupCount; ++i)
                matches.push_back(pattern->borrowedCapture(*m, regexScratch, i));
        }
        if (!all)
            break;
        at = m->end;
        if (m->end == m->begin)
            at = pattern && pattern->unicode ? advanceStringIndex(wideInput(), at, true) : at + 1;
    }
    if (track && (all || !found))
        updateIndex(0);
    if (!found)
        return inputValue;
    std::vector<Value> values;
    if (callback)
        values.reserve(groupCount + 2);
    for (size_t start = 0; start < matches.size(); start += groupCount) {
        const auto groups = std::span(matches).subspan(start, groupCount);
        const auto [first, last] = groups.front();
        appendReplacement(outputString, wideInput().substr(copied, first - copied));
        copied = last;
        auto capture = [&](size_t i) {
            const auto [begin, end] = groups[i];
            return begin < 0 || end < begin ? std::u16string_view{} : wideInput().substr(begin, end - begin);
        };
        if (callback) {
            values.clear();
            for (const auto [begin, end] : groups)
                values.push_back(begin < 0 ? Value{} : sliceString(inputValue, begin, end - begin, wideInput()));
            values.push_back(Value::number(first));
            values.push_back(inputValue);
            appendReplacement(outputString, toString(call(replacement, {}, values)));
            continue;
        }
        auto substitute = [&](auto emit) {
            visitSubstitution(emit, format, wideInput(), first, capture(0), groupCount - 1,
                              capture, false, [](auto) { return std::u16string_view{}; });
        };
        const auto available = String::maxLength - outputString.size();
        if (format.size() > available / (length + 1)) {
            // Expansion may exceed the string limit even when neither input is large.
            size_t required = 0;
            substitute([&](std::u16string_view part) {
                if (part.size() > available - required)
                    error("RangeError", "invalid replacement length");
                required += part.size();
            });
            outputString.reserve(outputString.size() + required);
        }
        substitute([&](std::u16string_view part) { appendReplacement(outputString, part); });
    }
    appendReplacement(outputString, wideInput().substr(copied));
    return string(std::move(outputString));
}
} // namespace rockjs
