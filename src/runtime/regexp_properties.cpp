#include "runtime/regexp_properties.hpp"
#include <algorithm>

namespace rockjs {
namespace {
struct RangeSlice { uint16_t start, count; };
struct Alias { std::u16string_view name; uint16_t property; };
struct ScriptAlias { std::u16string_view name; uint16_t script, extensions; };
struct StringProperty { std::u16string_view name; uint16_t points, start, words; };
#include "runtime/regexp_property_table.inc"

template<class AliasType, size_t Count>
const AliasType *lookup(const AliasType (&entries)[Count], std::u16string_view name) {
    auto it = std::lower_bound(std::begin(entries), std::end(entries), name,
                               [](const AliasType &alias, auto key) { return alias.name < key; });
    return it != std::end(entries) && it->name == name ? it : nullptr;
}

uint32_t readDelta(const uint8_t *&cursor) {
    uint32_t result = 0;
    for (unsigned shift = 0;; shift += 7) {
        uint8_t byte = *cursor++;
        result |= uint32_t(byte & 127) << shift;
        if (byte < 128)
            return result;
    }
}

std::vector<Regex::Range> rangesFor(uint16_t property) {
    auto [start, count] = propertySlices[property];
    auto *cursor = propertyRanges + start;
    std::vector<Regex::Range> ranges;
    ranges.reserve(count);
    char32_t previous = 0;
    for (unsigned i = 0; i < count; ++i) {
        auto first = previous + readDelta(cursor);
        auto last = first + readDelta(cursor);
        ranges.push_back({first, last});
        previous = last + 1;
    }
    return ranges;
}

void appendStringProperty(UnicodeStringProperty &result, const StringProperty &property) {
    auto points = rangesFor(property.points);
    result.ranges.insert(result.ranges.end(), points.begin(), points.end());
    auto *cursor = emojiSequences + property.start;
    result.sequences.reserve(result.sequences.size() + property.words);
    for (unsigned i = 0; i < property.words; ++i) {
        auto length = readDelta(cursor);
        std::u32string word(length, U'\0');
        for (auto &point : word)
            point = char32_t(readDelta(cursor));
        result.sequences.push_back(std::move(word));
    }
}
} // namespace

std::optional<std::vector<Regex::Range>> unicodeProperty(std::u16string_view specifier) {
    auto separator = specifier.find(u'=');
    if (separator == specifier.npos) {
        if (auto *entry = lookup(generalCategoryAliases, specifier))
            return rangesFor(entry->property);
        if (auto *entry = lookup(binaryPropertyAliases, specifier))
            return rangesFor(entry->property);
        return {};
    }
    auto name = specifier.substr(0, separator), value = specifier.substr(separator + 1);
    if (name == u"General_Category" || name == u"gc") {
        if (auto *entry = lookup(generalCategoryAliases, value))
            return rangesFor(entry->property);
        return {};
    }
    bool extensions = name == u"Script_Extensions" || name == u"scx";
    if (extensions || name == u"Script" || name == u"sc")
        if (auto *entry = lookup(scriptAliases, value))
            return rangesFor(extensions ? entry->extensions : entry->script);
    return {};
}

std::optional<UnicodeStringProperty> unicodeStringProperty(std::u16string_view name) {
    UnicodeStringProperty result;
    if (name == u"RGI_Emoji") {
        for (const auto &entry : emojiProperties)
            appendStringProperty(result, entry);
    } else if (const auto *entry = lookup(emojiProperties, name)) {
        appendStringProperty(result, *entry);
    } else
        return {};
    return result;
}
} // namespace rockjs
