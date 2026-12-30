#include "frontend/lexer.hpp"
#include "runtime/string_builder.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <cmath>
#include <cstring>
#include <iterator>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <unordered_set>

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

// The caller provides at least eleven bytes. Emit common short integer
// spellings in pairs and leave longer values to the standard formatter.
char *writeInteger(char *out, int32_t value) {
    if (uint32_t(value) >= 10000)
        return std::to_chars(out, out + 11, value).ptr;
    static constexpr auto pairs = [] {
        std::array<char, 200> digits{};
        for (int i = 0; i < 100; ++i) {
            digits[2 * i] = char('0' + i / 10);
            digits[2 * i + 1] = char('0' + i % 10);
        }
        return digits;
    }();
    if (value < 10) {
        *out++ = char('0' + value);
        return out;
    }
    if (value >= 100) {
        if (value < 1000)
            *out++ = char('0' + value / 100);
        else {
            std::memcpy(out, pairs.data() + 2 * (value / 100), 2);
            out += 2;
        }
        value %= 100;
    }
    std::memcpy(out, pairs.data() + 2 * value, 2);
    return out + 2;
}

void appendJsonNumber(auto &out, double value) {
    if (!std::isfinite(value)) {
        out += "null";
    } else if (value >= INT32_MIN && value <= INT32_MAX && std::trunc(value) == value) {
        char digits[12];
        auto end = writeInteger(digits, int32_t(value));
        out += std::string_view(digits, end);
    } else {
        NumberTextBuffer buffer;
        out += numberText(value, buffer);
    }
}

constexpr size_t numberArrayReserveThreshold = 4096;
void appendJsonNumbers(StringBuilder &out, std::span<const Value> values) {
    if (values.empty())
        return;
    appendJsonNumber(out, values.front().asNumber());
    values = values.subspan(1);
    if (values.size() >= numberArrayReserveThreshold - 1) {
        // Sample throughout the range so a short initial run of integers
        // doesn't cause an extra doubling when later values have more digits.
        constexpr size_t samples = 32, maxHint = 8 * 1024 * 1024;
        size_t total = 0;
        NumberTextBuffer digits;
        for (size_t i = 0; i < samples; ++i) {
            double n = values[(values.size() / samples) * i].asNumber();
            total += 1 + (std::isfinite(n) ? numberText(n, digits).size() : 4);
        }
        const auto average = (total + samples - 1) / samples;
        if (out.size() < maxHint && values.size() <= (maxHint - out.size()) / average)
            out.reserveHint(out.size() + values.size() * average);
    }
    // Batch decimal integers directly into a small byte buffer. The
    // longest signed int32 spelling plus its delimiter needs 12 bytes.
    char chunk[512];
    auto *next = chunk;
    for (auto item : values) {
        const auto number = item.asNumber();
        if (number >= INT32_MIN && number <= INT32_MAX && std::trunc(number) == number) {
            if (std::end(chunk) - next < 12) {
                out += std::string_view(chunk, next);
                next = chunk;
            }
            *next++ = ',';
            next = writeInteger(next, int32_t(number));
        } else {
            if (next != chunk) {
                out += std::string_view(chunk, next);
                next = chunk;
            }
            out += u',';
            appendJsonNumber(out, number);
        }
    }
    if (next != chunk)
        out += std::string_view(chunk, next);
}

template <class Char> void appendQuoted(auto &out, std::basic_string_view<Char> s) {
    out += u'"';
    static constexpr char16_t hex[] = u"0123456789abcdef";
    // Emit whole runs, including valid surrogate pairs, without widening
    // Latin-1 input or checking the output representation on every unit.
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const auto c = char16_t(static_cast<std::make_unsigned_t<Char>>(s[i]));
        if (c >= 32 && c != '"' && c != '\\') {
            if (c < 0xd800 || c > 0xdfff)
                continue;
            if constexpr (sizeof(Char) > 1) {
                if (c <= 0xdbff && i + 1 < s.size() && s[i + 1] >= 0xdc00 && s[i + 1] <= 0xdfff) {
                    ++i;
                    continue;
                }
            }
        }
        if (i != start)
            out += s.substr(start, i - start);
        start = i + 1;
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
            out += "\\u";
            for (int n = 12; n >= 0; n -= 4)
                out += hex[(c >> n) & 15];
        }
    }
    if (start < s.size())
        out += s.substr(start);
    out += u'"';
}

void appendQuoted(auto &out, const std::u16string &text) {
    appendQuoted(out, std::u16string_view(text));
}

bool appendPrimitive(auto &out, Value value) {
    switch (value.tag()) {
    case Tag::String: {
        auto *string = value.stringCell();
        if (const auto bytes = string->latin1View())
            appendQuoted(out, *bytes);
        else {
            std::u16string scratch;
            appendQuoted(out, string->view(scratch));
        }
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

void appendRaw(auto &out, Value value) {
    std::u16string scratch;
    const auto &source = value.object()->findProperty("rawJSON")->data();
    out += source.stringCell()->view(scratch);
}

bool omitted(Value value) {
    return value.is(Tag::Undefined) || value.is(Tag::Empty) || value.is(Tag::Symbol);
}

// Group the many short fragments of a record before growing the result.
// The scratch space belongs to the traversal, not to each recursive call.
// Large spans and blocks of formatted numbers go straight to the builder.
class JsonBuffer {
    StringBuilder text;
    std::array<char16_t, 256> chunk;
    size_t used = 0;

  public:
    size_t size() const {
        return text.size() + used;
    }
    StringBuilder &flush() {
        if (used) {
            text += std::u16string_view(chunk.data(), used);
            used = 0;
        }
        return text;
    }
    void operator+=(char16_t c) {
        if (used == chunk.size())
            flush();
        chunk[used++] = c;
    }
    void operator+=(std::string_view bytes) {
        if (bytes.size() > chunk.size() - used) {
            flush() += bytes;
            return;
        }
        std::transform(bytes.begin(), bytes.end(), chunk.data() + used,
                       [](unsigned char c) { return char16_t(c); });
        used += bytes.size();
    }
    void operator+=(std::u16string_view units) {
        if (units.size() > chunk.size() - used) {
            flush() += units;
            return;
        }
        std::copy(units.begin(), units.end(), chunk.data() + used);
        used += units.size();
    }
    void appendPrevious(size_t offset, size_t length) {
        if (offset >= text.size() && length <= chunk.size() - used) {
            const auto start = offset - text.size();
            assert(start + length <= used);
            std::copy_n(chunk.data() + start, length, chunk.data() + used);
            used += length;
        } else {
            flush().appendPrevious(offset, length);
        }
    }
};

// A quick traversal can read shape slots and packed arrays directly. All
// failed guards return to the full serializer before any script runs.
class PlainJsonWriter {
    Object *objectPrototype, *arrayPrototype;
    std::array<Object *, 32> ancestors;
    JsonBuffer output;

    // Compile one repeated set of simple keys for this traversal. The
    // plan is immutable once published, even across recursive calls.
    const Shape *layout = nullptr;
    std::array<char, 256> prefixes;
    std::array<uint16_t, Shape::maxFields + 1> offsets;
    void prepare(const Shape *shape) {
        if (!shape || shape->size > Shape::maxFields || shape->indexed || shape->nonEnumerable)
            return;
        size_t at = prefixes.size();
        offsets[shape->size] = at;
        for (auto *field = shape; field->parent; field = field->parent) {
            const auto &key = field->key;
            if (!field->simpleJsonKey || key == "toJSON" || key.size() + 4 > at)
                return;
            prefixes[--at] = ':';
            prefixes[--at] = '"';
            at -= key.size();
            std::copy(key.begin(), key.end(), prefixes.begin() + at);
            prefixes[--at] = '"';
            prefixes[--at] = ',';
            offsets[field->size - 1] = at;
        }
        layout = shape;
    }
    // The fast writer neither calls script nor collects. Cache the quoted
    // spelling by identity for this traversal. Code unit offsets survive
    // reallocations and a switch from Latin-1 to UTF-16.
    struct Quoted {
        const String *cell;
        size_t offset, length;
    };
    std::array<Quoted, 8> quoted{};
    bool write(Value value, size_t depth) {
        if (value.is(Tag::String) && value.stringCell()->length >= 12) {
            const auto *cell = value.stringCell();
            const auto bits = reinterpret_cast<uintptr_t>(cell);
            auto &entry = quoted[((bits >> 4) ^ (bits >> 10)) % quoted.size()];
            if (entry.cell == cell) {
                output.appendPrevious(entry.offset, entry.length);
            } else {
                const auto start = output.size();
                appendPrimitive(output, value);
                entry = {cell, start, output.size() - start};
            }
            return true;
        }
        return appendPrimitive(output, value) || (value.is(Tag::Object) && writeObject(value, depth));
    }
    bool writeObject(Value value, size_t depth) {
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
                appendJsonNumbers(output.flush(), elements);
                output += u']';
                return true;
            }
            if (!layout && elements.size() >= 8 && elements[0].is(Tag::Object) &&
                elements[1].is(Tag::Object) &&
                elements[0].object()->shape() == elements[1].object()->shape())
                prepare(elements[0].object()->shape());
            size_t written = 0;
            for (const auto item : elements) {
                if (item.is(Tag::Empty))
                    return false;
                if (written++)
                    output += u',';
                if (omitted(item))
                    output += "null";
                else if (!write(item, depth + 1))
                    return false;
                // Estimate from the first records only for a large root
                // array. Leave room for growing numeric IDs, with a hard
                // cap on speculative capacity.
                if (written == 64 && !depth && elements.size() >= 256) {
                    constexpr size_t maxHint = 1024 * 1024;
                    const auto sample = elements.first(written);
                    if (item.is(Tag::Object) && item.object()->shape()) {
                        const size_t average = output.size() / written + 4;
                        if (elements.size() <= maxHint / average &&
                            std::ranges::all_of(sample, [shape = item.object()->shape()](Value v) {
                                return v.is(Tag::Object) && v.object()->shape() == shape;
                            }))
                            output.flush().reserveHint(elements.size() * average);
                    } else if (std::ranges::all_of(sample, [](Value v) {
                                   return !v.is(Tag::Object) && !v.is(Tag::Number);
                               })) {
                        const size_t blocks = 1 + (elements.size() - 1) / written;
                        if (output.size() < maxHint / blocks)
                            output.flush().reserveHint(output.size() * blocks + 1);
                    }
                }
            }
            output += u']';
            return true;
        }
        if (object->flavor != Flavor::Plain || object->primitiveWrapper ||
            (object->prototype && object->prototype != objectPrototype) || !object->shape() ||
            object->shape()->indexed || object->shape()->nonEnumerable)
            return false;
        if (object->shape() == layout) {
            output += u'{';
            bool first = true;
            for (size_t i = 0; i < layout->size; ++i) {
                const auto item = object->elements[i];
                if (omitted(item))
                    continue;
                const size_t begin = offsets[i] + size_t(first);
                output += std::string_view(prefixes.data() + begin, offsets[i + 1] - begin);
                first = false;
                if (!write(item, depth + 1))
                    return false;
            }
            output += u'}';
            return true;
        }
        std::array<const Shape *, Shape::maxFields> fields;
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
            if (fields[i]->simpleJsonKey) {
                output += u'"';
                output += fields[i]->key;
                output += "\":";
            } else {
                appendQuoted(output, utf16(fields[i]->key));
                output += u':';
            }
            if (!write(item, depth + 1))
                return false;
        }
        output += u'}';
        return true;
    }

  public:
    PlainJsonWriter(Object *objectPrototype, Object *arrayPrototype)
        : objectPrototype(objectPrototype), arrayPrototype(arrayPrototype) {}
    std::optional<StringBuilder> run(Value root) {
        if (!write(root, 0))
            return {};
        return std::move(output.flush());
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
    StringBuilder output;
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
