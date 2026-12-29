#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>
#include <iterator>

namespace rockjs {
Value Machine::rawString(std::span<const Value> args) {
    auto tags = obj(toObject(args.empty() ? Value{} : args.front()));
    auto raw = obj(toObject(get(tags, "raw")));
    auto length = number(get(raw, "length"));
    uint64_t count =
        std::isnan(length) ? 0 : uint64_t(std::clamp(std::trunc(length), 0., 9007199254740991.));
    auto result = text("");
    for (uint64_t i = 0; i < count; ++i) {
        if (i && i < args.size())
            result = concatenate(result, stringValue(args[size_t(i)]));
        result = concatenate(result, stringValue(get(raw, std::to_string(i))));
    }
    return result;
}

Value Machine::htmlString(Native method, Value self, std::span<const Value> args) {
    if (self.nullish())
        error("TypeError", "invalid string receiver");
    struct Markup {
        std::u16string_view tag, attribute;
    };
    static constexpr Markup markup[] = {
        {u"a", u"name"},     {u"big", {}},       {u"blink", {}}, {u"b", {}},      {u"tt", {}},
        {u"font", u"color"}, {u"font", u"size"}, {u"i", {}},     {u"a", u"href"}, {u"small", {}},
        {u"strike", {}},     {u"sub", {}},       {u"sup", {}}};
    static_assert(std::size(markup) == int(Native::StrSup) - int(Native::StrAnchor) + 1);
    const auto [tag, attribute] = markup[int(method) - int(Native::StrAnchor)];
    auto body = stringValue(self);
    std::u16string start = u"<";
    start += tag;
    if (!attribute.empty()) {
        auto value = toString(args.empty() ? Value{} : args.front());
        start += u" ";
        start += attribute;
        start += u"=\"";
        for (char16_t c : value) {
            if (c == u'"')
                start += u"&quot;";
            else
                start += c;
        }
        start += u'"';
    }
    start += u'>';
    std::u16string end = u"</";
    end += tag;
    end += u'>';
    return concatenate(concatenate(string(std::move(start)), body), string(std::move(end)));
}
} // namespace rockjs
