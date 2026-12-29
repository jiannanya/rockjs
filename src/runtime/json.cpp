#include "frontend/lexer.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <unordered_set>
#include <variant>

namespace rockjs {
namespace {
bool rawJson(Value value) {
    return value.is(Tag::Object) && value.object()->flavor == Flavor::RawJson;
}
Tag boxedType(Value value) {
    return value.is(Tag::Object) && value.object()->flavor == Flavor::Plain
               ? value.object()->primitiveValue().tag()
               : Tag::Empty;
}

class JsonOutput {
    // Keep Latin-1 JSON in its final storage and widen only for larger code units.
    std::variant<std::string, std::u16string> text;

    template<class To, class From>
    static void appendConverted(std::basic_string<To> &output, std::basic_string_view<From> input) {
        const auto start = output.size();
        if (input.size() > output.max_size() - start)
            throw std::length_error("invalid JSON string length");
        output.resize(start + input.size());
        std::ranges::transform(input, output.data() + start, [](From unit) {
            return To(static_cast<std::make_unsigned_t<From>>(unit));
        });
    }

    std::u16string &widen() {
        std::u16string result;
        appendConverted(result, std::string_view(std::get<std::string>(text)));
        return text.emplace<std::u16string>(std::move(result));
    }

  public:
    size_t size() const { return std::visit([](const auto &buffer) { return buffer.size(); }, text); }
    void reserveHint(size_t expected) {
        try {
            std::visit([&](auto &buffer) { buffer.reserve(expected); }, text);
        } catch (const std::bad_alloc &) {
            // Continue with incremental growth when the estimated capacity is unavailable.
        }
    }
    JsonOutput &operator+=(char16_t unit) {
        if (auto *wide = std::get_if<std::u16string>(&text))
            wide->push_back(unit);
        else if (unit <= UINT8_MAX)
            std::get<std::string>(text).push_back(char(unit));
        else
            widen().push_back(unit);
        return *this;
    }
    JsonOutput &operator+=(std::string_view latin1) {
        if (auto *bytes = std::get_if<std::string>(&text))
            bytes->append(latin1);
        else
            appendConverted(std::get<std::u16string>(text), latin1);
        return *this;
    }
    JsonOutput &operator+=(std::u16string_view units) {
        if (auto *wide = std::get_if<std::u16string>(&text))
            wide->append(units);
        else if (std::ranges::all_of(units, [](char16_t unit) { return unit <= UINT8_MAX; }))
            appendConverted(std::get<std::string>(text), units);
        else
            widen().append(units);
        return *this;
    }
    Value finish(Machine &machine) && {
        if (auto *bytes = std::get_if<std::string>(&text))
            return machine.latin1String(std::move(*bytes));
        return machine.string(std::move(std::get<std::u16string>(text)));
    }
};

void appendJsonNumber(JsonOutput &out, double value) {
    if (!std::isfinite(value)) {
        out += "null";
    } else if (value >= INT32_MIN && value <= INT32_MAX && std::trunc(value) == value) {
        char digits[12];
        auto end = std::to_chars(digits, digits + sizeof(digits), int32_t(value)).ptr;
        out += std::string_view(digits, end);
    } else {
        NumberTextBuffer buffer;
        out += numberText(value, buffer);
    }
}

constexpr size_t numberArrayReserveThreshold = 4096;
void appendJsonNumbers(JsonOutput &out, std::span<const Value> values) {
    if (values.empty())
        return;
    const auto appendAfterFirst = [&](std::span<const Value> items) {
        for (auto item : items) {
            out += u',';
            appendJsonNumber(out, item.asNumber());
        }
    };
    appendJsonNumber(out, values.front().asNumber());
    values = values.subspan(1);
    if (values.size() >= numberArrayReserveThreshold - 1) {
        constexpr size_t sample = 128, maxHint = 8 * 1024 * 1024;
        const auto start = out.size();
        appendAfterFirst(values.first(sample));
        values = values.subspan(sample);
        const auto size = out.size();
        const auto average = (size - start + sample - 1) / sample;
        if (size < maxHint && values.size() <= (maxHint - size) / average)
            out.reserveHint(size + values.size() * average);
    }
    appendAfterFirst(values);
}

void appendQuoted(JsonOutput &out, std::u16string_view s) {
    out += u'"';
    static constexpr char16_t hex[] = u"0123456789abcdef";
    for (size_t i = 0; i < s.size(); i++) {
        auto c = s[i];
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c >= 0xd800 && c <= 0xdbff && i + 1 < s.size() && s[i + 1] >= 0xdc00 &&
                s[i + 1] <= 0xdfff) {
                out += c;
                out += s[++i];
            } else if (c < 32 || (c >= 0xd800 && c <= 0xdfff)) {
                out += "\\u";
                for (int n = 12; n >= 0; n -= 4)
                    out += hex[(c >> n) & 15];
            } else
                out += c;
        }
    }
    out += u'"';
}

bool appendPrimitive(JsonOutput &out, Value value) {
    switch (value.tag()) {
    case Tag::String: {
        std::u16string scratch;
        appendQuoted(out, value.stringCell()->view(scratch));
        return true;
    }
    case Tag::Boolean:
        out += value.asBoolean() ? "true" : "false";
        return true;
    case Tag::Null:
        out += "null";
        return true;
    case Tag::Number:
        appendJsonNumber(out, value.asNumber());
        return true;
    default:
        return false;
    }
}

void appendRaw(JsonOutput &out, Value value) {
    std::u16string scratch;
    const auto &source = value.object()->findProperty("rawJSON")->data();
    out += source.stringCell()->view(scratch);
}

bool omitted(Value value) {
    return value.is(Tag::Undefined) || value.is(Tag::Empty) || value.is(Tag::Symbol);
}

// A quick traversal can read shape slots and packed arrays directly. All
// failed guards return to the full serializer before any script runs.
class PlainJsonWriter {
    Object *objectPrototype, *arrayPrototype;
    std::array<Object *, 32> ancestors;
    JsonOutput output;

    bool write(Value value, size_t depth) {
        if (appendPrimitive(output, value))
            return true;
        if (!value.is(Tag::Object))
            return false;
        if (rawJson(value)) {
            appendRaw(output, value);
            return true;
        }
        auto *object = value.object();
        if (depth == ancestors.size() || object->dictionary() ||
            std::find(ancestors.begin(), ancestors.begin() + depth, object) != ancestors.begin() + depth)
            return false;
        ancestors[depth] = object;
        if (object->flavor == Flavor::Array && object->prototype == arrayPrototype &&
            object->elements.size() == object->length) {
            output += u'[';
            const auto elements = object->elements.view();
            if (elements.size() >= numberArrayReserveThreshold &&
                std::ranges::all_of(elements, [](Value item) { return item.is(Tag::Number); })) {
                appendJsonNumbers(output, elements);
                output += u']';
                return true;
            }
            bool first = true;
            for (const auto item : elements) {
                if (item.is(Tag::Empty))
                    return false;
                if (!first)
                    output += u',';
                first = false;
                if (omitted(item))
                    output += "null";
                else if (!write(item, depth + 1))
                    return false;
            }
            output += u']';
            return true;
        }
        if (object->flavor != Flavor::Plain || object->primitiveWrapper ||
            (object->prototype && object->prototype != objectPrototype) || !object->shape() ||
            object->shape()->indexed || object->shape()->nonEnumerable)
            return false;
        std::array<const Shape *, 32> fields;
        if (object->shape()->size > fields.size())
            return false;
        for (auto *shape = object->shape(); shape->parent; shape = shape->parent) {
            if (shape->key == "toJSON")
                return false;
            fields[shape->size - 1] = shape;
        }
        output += u'{';
        bool first = true;
        for (size_t i = 0; i < object->shape()->size; ++i) {
            auto item = object->elements[i];
            if (omitted(item))
                continue;
            if (!first)
                output += u',';
            first = false;
            appendQuoted(output, utf16(fields[i]->key));
            output += u':';
            if (!write(item, depth + 1))
                return false;
        }
        output += u'}';
        return true;
    }

  public:
    PlainJsonWriter(Object *objectPrototype, Object *arrayPrototype)
        : objectPrototype(objectPrototype), arrayPrototype(arrayPrototype) {}
    std::optional<JsonOutput> run(Value root) {
        if (!write(root, 0))
            return {};
        return std::move(output);
    }
};
} // namespace
Value Machine::jsonBuiltin(Native n, std::span<const Value> args) {
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    if (n == Native::JsonParse || n == Native::StdParseExtJson)
        return parseJson(arg(0), arg(1), n == Native::StdParseExtJson);
    if (n == Native::JsonRaw)
        return makeRawJson(arg(0));
    if (n == Native::JsonIsRaw)
        return Value::boolean(rawJson(arg(0)));
    const auto transform = arg(1);
    const bool callback = transform.is(Tag::Object) && transform.object()->callable();
    if (transform.is(Tag::Undefined) && arg(2).is(Tag::Undefined) && !objectProto->prototype &&
        arrayProto->prototype == objectProto && !has(objectProto, "toJSON") && !has(arrayProto, "toJSON"))
        if (auto fast = PlainJsonWriter(objectProto, arrayProto).run(arg(0)))
            return std::move(*fast).finish(*this);
    auto holder = obj(plain(objectProto));
    holder.object()->define("", arg(0));
    std::u16string gap;
    std::vector<std::string> selected;
    bool select = !callback && isArray(transform);
    if (select) {
        for (uint64_t i = 0, count = arrayLikeLength(transform); i < count; ++i) {
            auto k = get(transform, std::to_string(i));
            auto boxed = boxedType(k);
            if (!k.is(Tag::String) && !k.is(Tag::Number) && boxed != Tag::String && boxed != Tag::Number)
                continue;
            auto name = key(k);
            if (std::find(selected.begin(), selected.end(), name) == selected.end())
                selected.push_back(std::move(name));
        }
    }
    auto indent = arg(2);
    if (boxedType(indent) == Tag::Number)
        indent = Value::number(number(indent), heap);
    else if (boxedType(indent) == Tag::String)
        indent = stringValue(indent);
    if (indent.is(Tag::Number) && indent.asNumber() >= 1)
        gap.assign(size_t(std::min(indent.asNumber(), 10.)), u' ');
    else if (indent.is(Tag::String))
        gap = indent.string().substr(0, 10);
    auto prepare = [&](Value parent, const std::string &name) {
        auto value = get(parent, name);
        Value key;
        if (value.is(Tag::Object) || value.is(Tag::BigInt)) {
            auto method = get(value, "toJSON");
            if (method.is(Tag::Object) && method.object()->callable()) {
                key = text(name);
                value = call(method, value, {&key, 1});
            }
        }
        if (callback) {
            Value input[] = {key.is(Tag::String) ? key : text(name), value};
            value = call(transform, parent, input);
        }
        auto boxed = boxedType(value);
        if (boxed == Tag::Number)
            return Value::number(number(value), heap);
        if (boxed == Tag::String)
            return stringValue(value);
        if (boxed == Tag::Boolean || boxed == Tag::BigInt)
            return value.object()->primitiveValue();
        return value;
    };
    auto serializable = [](Value value) {
        return !omitted(value) &&
               (!value.is(Tag::Object) || !value.object()->callable());
    };
    auto root = prepare(holder, "");
    if (!serializable(root))
        return {};
    struct WriteVisit {
        Value value;
        bool array;
        bool hasFields = false;
        uint64_t next = 0, count;
        std::vector<std::string> fields;
    };
    std::vector<WriteVisit> visits;
    std::unordered_set<Object *> deepAncestors;
    JsonOutput output;
    auto newline = [&](size_t depth) {
        if (!gap.empty()) {
            output += u'\n';
            for (size_t i = 0; i < depth; ++i)
                output += gap;
        }
    };
    auto begin = [&](Value value) {
        if (appendPrimitive(output, value))
            return;
        if (value.is(Tag::BigInt))
            error("TypeError", "cannot serialize BigInt");
        if (rawJson(value)) {
            appendRaw(output, value);
            return;
        }
        auto *object = value.object();
        if (deepAncestors.empty() && visits.size() < 16) {
            if (std::any_of(visits.begin(), visits.end(), [&](const auto &parent) {
                    return parent.value.object() == object;
                }))
                error("TypeError", "cyclic JSON");
        } else {
            if (deepAncestors.empty())
                for (const auto &parent : visits)
                    deepAncestors.insert(parent.value.object());
            if (!deepAncestors.insert(object).second)
                error("TypeError", "cyclic JSON");
        }
        bool array = isArray(value);
        output += array ? u'[' : u'{';
        if (!callback && gap.empty() && object->flavor == Flavor::Array && !object->dictionary() &&
            object->elements.size() == object->length &&
            std::all_of(object->elements.begin(), object->elements.end(), [](Value x) { return x.is(Tag::Number); })) {
            appendJsonNumbers(output, object->elements.view());
            output += u']';
            if (!deepAncestors.empty())
                deepAncestors.erase(object);
            return;
        }
        auto fields = array || select ? std::vector<std::string>{} : keys(object);
        const auto count = array ? arrayLikeLength(value) : select ? selected.size() : fields.size();
        visits.push_back({value, array, false, 0, count, std::move(fields)});
    };
    begin(root);
    while (!visits.empty()) {
        auto &visit = visits.back();
        if (visit.next == visit.count) {
            if (visit.hasFields)
                newline(visits.size() - 1);
            output += visit.array ? u']' : u'}';
            if (!deepAncestors.empty())
                deepAncestors.erase(visit.value.object());
            visits.pop_back();
            continue;
        }
        const auto index = visit.next++;
        auto name = visit.array ? std::to_string(index) : (select ? selected : visit.fields)[index];
        const auto child = prepare(visit.value, name);
        const bool emitValue = serializable(child);
        if (!emitValue && !visit.array)
            continue;
        if (visit.hasFields)
            output += u',';
        visit.hasFields = true;
        newline(visits.size());
        if (!visit.array) {
            appendQuoted(output, utf16(name));
            output += gap.empty() ? ":" : ": ";
        }
        if (emitValue)
            begin(child);
        else
            output += "null";
    }
    return std::move(output).finish(*this);
}
} // namespace rockjs
